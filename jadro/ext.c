/* Kicia - system plików na dysku, zgodny z linuksowym ext2/ext3 (bloki po 4 KB).
 *
 * Czytanie: brakujący blok wczytujemy od razu, nie oddając procesora (trwa ułamek milisekundy). Dzięki temu
 * reszta jądra może uważać, że operacje na plikach nigdy nie śpią, i nie potrzebuje blokad.
 * Pisanie: zmiany zostają w pamięci, a zadanie jądra "zapis" co sekundę (albo na żądanie: sync, fsync, umount)
 * robi z nich jedną niepodzielną całość:
 *   1. w jednej chwili zbiera zmienione dane i robi kopie zmienionych opisów (i-węzły, katalogi, mapy bitowe),
 *   2. zapisuje dane na miejsce, a kopie opisów do dziennika, na końcu znacznik "całość jest w dzienniku",
 *   3. zapisuje opisy na miejsce i czyści dziennik.
 * Przerwane przed znacznikiem: jakby zmian nie było. Przerwane później: przy montowaniu przepisujemy je z dziennika. */
#include "vfs.h"
#include "blk.h"
#define BS PAGE_SIZE
#define PTRS 1024U			/* numerów w bloku pośrednim */
#define MAX_PAGES (12UL + PTRS + PTRS * PTRS)
#define JMAGIC 0xc03b3998U
#define NTAGS 508U			/* tyle bloków opisuje jeden wpis dziennika */
#define MAX_DB 400			/* tyle zmienionych opisów, zanim każemy programom poczekać na zapis */
#define be32(x) __builtin_bswap32(x)

struct dsuper {
	u32 inodes, blocks, rsvd, free_blocks, free_inodes, first_data, log_bs, log_fs, bpg, fpg, ipg, mtime, wtime;
	u16 mnt_count, max_mnt, magic, state, errors, minor; u32 lastcheck, interval, os, rev; u16 resuid, resgid;
	u32 first_ino; u16 isize, group_nr; u32 compat, incompat, ro_compat; u8 uuid[16]; char label[16], last_mnt[64];
	u32 algo; u8 pre, pre_dir; u16 rsv_gdt; u8 juuid[16]; u32 jinum, jdev, last_orphan;
};
struct dgroup { u32 bbm, ibm, itab; u16 free_blocks, free_inodes, dirs, flags; u32 rsv[3]; };
struct dinode {
	u16 mode, uid; u32 size, atime, ctime, mtime, dtime; u16 gid, links; u32 nblk, flags, osd1, block[15], gen, acl, size_hi, faddr;
	u16 frag, pad; u16 uid_hi, gid_hi; u32 rsv; u16 extra, csum; u32 ctime_x, mtime_x, atime_x;
};
struct dirent { u32 ino; u16 rec; u8 len, type; char name[]; };
struct jhead { u32 magic, type, seq; };
struct jsuper { struct jhead h; u32 bs, maxlen, first, seq, start, err, compat, incompat, ro_compat; u8 uuid[16]; };
struct jtag { u32 nr, flags; };

struct buf { struct buf *hnext; struct list_head list; u32 nr; bool dirty, keep, io, busy; void *data; };	/* io: właśnie w drodze na dysk; busy: free_tree() po nim chodzi */
struct enode {
	struct inode i;			/* musi być pierwsze */
	struct esb *s; struct list_head all, orphan;	/* all: od najdawniej używanych */
	u32 block[15], flags, dtime, acl, nblk, npages, ndirty, hint; bool idle, holes;	/* holes: ktoś ma w mmap zera zamiast dziury */
	struct page ***top; u32 ntop;	/* strony w pamięci: tablica liści po 512 */
};
struct esb {
	struct super sb; struct list_head list; struct blkdev *dev;
	struct buf *sbuf, **gbuf; struct dsuper *d; u32 groups, nblocks, isize;
	struct buf *hash[256]; struct list_head bufs, dbufs, inodes, orphans, dirty; u32 nbufs, ndb, nidle, ndirty;
	u64 *pend[2]; u32 npend[2]; int cur;	/* bloki zwolnione, ale jeszcze nie do użytku: wróciłyby po awarii */
	u32 *jmap, jlen, jseq; u32 goal;
	u64 gen, done, want; struct wait_queue wq; bool dead, dying, cleaning; int users;	/* users: ilu czeka w esb_sync() */
};
static LIST_HEAD(supers);
static LIST_HEAD(clean);		/* strony bez zmian, od najdawniej używanych */
static struct wait_queue work = WAIT_QUEUE_INIT(work);
static bool writing;			/* commit() w toku */
static bool closing;			/* wyłączanie komputera: "zapis" już niczego nie zaczyna */
static int depth;			/* >0: ktoś w środku operacji trzyma wskaźniki do buforów */
u64 ext_pages, ext_bufs, ext_dirty;
static inline struct enode *E(struct inode *i) { return (struct enode *)i; }
static const struct inode_ops ext_iops;
static const struct file_ops ext_file_ops, ext_dir_ops;
static void trim(void);
static bool trim_pages(u64 n);
static void enter(void) { depth++; }
static long leave(long r) { if (!--depth) trim(); return r; }

static void fail(struct esb *s, const char *why)	/* od tej pory tylko do odczytu */
{
	if (s->dead) return;
	s->dead = s->sb.ro = true;
	extern bool console_quiet; bool q = console_quiet; console_quiet = false;	/* o tym trzeba powiedzieć na ekranie */
	printk("Dysk %s: %s. Od teraz tylko do odczytu.\n", s->dev->name, why);
	console_quiet = q;
	wake_up(&s->wq);
}
static int corrupt(struct esb *s, const char *what) { fail(s, what); return -EIO; }

/* ---- bufory opisów ---- */
static struct buf *buf_find(struct esb *s, u32 nr) { struct buf *b = s->hash[nr % 256]; while (b && b->nr != nr) b = b->hnext; return b; }
static struct buf *buf_get(struct esb *s, u32 nr, bool read)
{
	struct buf *b = buf_find(s, nr); struct page *p;
	if (b) { if (!read) memset(b->data, 0, BS); return b; }
	if (nr >= s->nblocks) return ERR_PTR(corrupt(s, "zły numer bloku"));
	if (free_pages_count < mem_part(700)) trim_pages(32);
	if (!(b = kzalloc(sizeof(*b))) || !(p = alloc_zeroed_page())) { kfree(b); return ERR_PTR(-ENOMEM); }
	b->nr = nr; b->data = page_address(p);
	if (read && blk_rw(s->dev, BLK_READ, nr * 8UL, b->data, BS)) { put_page(p); kfree(b); return ERR_PTR(-EIO); }
	b->hnext = s->hash[nr % 256]; s->hash[nr % 256] = b; list_add_tail(&b->list, &s->bufs); s->nbufs++; ext_bufs++;
	return b;
}
static void buf_dirty(struct esb *s, struct buf *b)
{
	if (b->dirty) return;
	b->dirty = true; list_del(&b->list); list_add_tail(&b->list, &s->dbufs); s->ndb++;
}
static void buf_drop(struct esb *s, struct buf *b)
{
	struct buf **p = &s->hash[b->nr % 256]; while (*p != b) p = &(*p)->hnext;
	*p = b->hnext; list_del(&b->list); if (b->dirty) s->ndb--;
	s->nbufs--; ext_bufs--; put_page(virt_to_page(b->data)); kfree(b);
}
static struct dgroup *group(struct esb *s, u32 g) { return (struct dgroup *)s->gbuf[g / 128]->data + g % 128; }
static void group_dirty(struct esb *s, u32 g) { buf_dirty(s, s->gbuf[g / 128]); buf_dirty(s, s->sbuf); }

/* ---- wolne miejsce ---- */
static bool sys_block(struct esb *s, u32 nr)	/* superblok, mapy, tablica i-węzłów */
{
	u32 g = nr / s->d->bpg, n = s->d->ipg * s->isize / BS; struct dgroup *d = group(s, g);
	return nr <= 1 + (s->groups - 1) / 128 || nr == d->bbm || nr == d->ibm || (nr >= d->itab && nr < d->itab + n);
}
static bool valid(struct esb *s, u32 nr) { return nr && nr < s->nblocks && !sys_block(s, nr); }
static u32 balloc(struct esb *s, int *err)
{
	u32 bpg = s->d->bpg, start = s->goal < s->nblocks ? s->goal : 0;
	*err = -ENOSPC;
	if (s->d->free_blocks <= s->npend[0] + s->npend[1]) return 0;
	for (u32 k = 0; k <= s->groups; k++) {
		u32 g = (start / bpg + k) % s->groups, base = g * bpg, n = min(bpg, s->nblocks - base);
		if (!group(s, g)->free_blocks) continue;
		struct buf *b = buf_get(s, group(s, g)->bbm, true);
		if (IS_ERR(b)) { *err = PTR_ERR(b); return 0; }
		u64 *m = b->data, *x = s->pend[0] + base / 64, *y = s->pend[1] + base / 64;
		for (u32 w = k ? 0 : (start - base) / 64; w * 64 < n; w++) {
			u64 fr = ~(m[w] | x[w] | y[w]);
			if (!k && w == (start - base) / 64) fr &= ~0UL << (start - base) % 64;
			if (!fr) continue;
			u32 bit = w * 64 + __builtin_ctzl(fr);
			if (bit >= n) break;
			if (!valid(s, base + bit)) { corrupt(s, "uszkodzona mapa wolnych bloków"); *err = -EIO; return 0; }
			m[w] |= 1UL << bit % 64; buf_dirty(s, b);
			group(s, g)->free_blocks--; s->d->free_blocks--; group_dirty(s, g);
			s->goal = base + bit + 1; *err = 0;
			return base + bit;
		}
	}
	return 0;
}
static void bfree(struct esb *s, u32 nr)
{
	if (!valid(s, nr)) { corrupt(s, "zły numer bloku w pliku"); return; }
	u32 g = nr / s->d->bpg, bit = nr % s->d->bpg; struct buf *b = buf_get(s, group(s, g)->bbm, true), *o = buf_find(s, nr);
	if (IS_ERR(b)) { fail(s, "nie mogę odczytać mapy bloków"); return; }
	if (o && o->busy) { corrupt(s, "blok pośredni wskazuje sam siebie"); return; }
	u64 *m = b->data;
	if (!(m[bit / 64] & 1UL << bit % 64)) { corrupt(s, "blok zwolniony dwa razy"); return; }
	m[bit / 64] &= ~(1UL << bit % 64); buf_dirty(s, b);
	group(s, g)->free_blocks++; s->d->free_blocks++; group_dirty(s, g);
	s->pend[s->cur][nr / 64] |= 1UL << nr % 64; s->npend[s->cur]++;
	if (o) buf_drop(s, o);
}
static u32 ialloc(struct esb *s, u32 parent, bool dir, int *err)
{
	u32 ipg = s->d->ipg;
	for (u32 k = 0; k < s->groups; k++) {
		u32 g = ((parent - 1) / ipg + k) % s->groups;
		if (!group(s, g)->free_inodes) continue;
		struct buf *b = buf_get(s, group(s, g)->ibm, true);
		if (IS_ERR(b)) { *err = PTR_ERR(b); return 0; }
		u8 *m = b->data;
		for (u32 i = g ? 0 : s->d->first_ino - 1; i < ipg; i++) {
			if (m[i / 8] == 255) { i |= 7; continue; }
			if (m[i / 8] & 1 << i % 8) continue;
			m[i / 8] |= 1 << i % 8; buf_dirty(s, b);
			group(s, g)->free_inodes--; s->d->free_inodes--; if (dir) group(s, g)->dirs++;
			group_dirty(s, g);
			return g * ipg + i + 1;
		}
	}
	*err = -ENOSPC;
	return 0;
}
static void ifree(struct esb *s, u32 ino, bool dir)
{
	u32 g = (ino - 1) / s->d->ipg, i = (ino - 1) % s->d->ipg; struct buf *b = buf_get(s, group(s, g)->ibm, true);
	if (IS_ERR(b)) { fail(s, "nie mogę odczytać mapy plików"); return; }
	((u8 *)b->data)[i / 8] &= ~(1 << i % 8); buf_dirty(s, b);
	group(s, g)->free_inodes++; s->d->free_inodes++; if (dir) group(s, g)->dirs--;
	group_dirty(s, g);
}

/* ---- numery bloków pliku ---- */
static struct buf *level(struct enode *e, u32 *p, struct buf *holder, bool alloc, int *err)	/* blok pośredni wskazany przez *p */
{
	struct esb *s = e->s; struct buf *b; bool made = false;
	if (!*p) {
		if (!alloc) return NULL;
		u32 nr = balloc(s, err);
		if (!nr) return NULL;
		*p = nr; e->nblk += BS / 512; made = true; if (holder) buf_dirty(s, holder);
	} else if (!valid(s, *p)) { *err = corrupt(s, "zły numer bloku pośredniego"); return NULL; }
	if (IS_ERR(b = buf_get(s, *p, !made))) { *err = PTR_ERR(b); if (made) { bfree(s, *p); *p = 0; e->nblk -= BS / 512; } return NULL; }
	if (made) buf_dirty(s, b);
	return b;
}
static u32 bmap(struct enode *e, u32 n, bool alloc, bool *made, int *err)	/* 0 = dziura albo błąd */
{
	struct buf *b = NULL; u32 *p; struct esb *s = e->s;
	if (n < 12) p = &e->block[n];
	else if ((n -= 12) < PTRS) { if (!(b = level(e, &e->block[12], NULL, alloc, err))) return 0; p = (u32 *)b->data + n; }
	else if ((n -= PTRS) < PTRS * PTRS) {
		if (!(b = level(e, &e->block[13], NULL, alloc, err)) || !(b = level(e, (u32 *)b->data + n / PTRS, b, alloc, err))) return 0;
		p = (u32 *)b->data + n % PTRS;
	} else { *err = -EFBIG; return 0; }
	if (!*p && alloc) {
		u32 nr = balloc(s, err);
		if (!nr) return 0;
		*p = nr; e->nblk += BS / 512; if (b) buf_dirty(s, b);
		if (made) *made = true;
	}
	if (*p && !valid(s, *p)) { *err = corrupt(s, "zły numer bloku w pliku"); return 0; }
	return *p;
}
static void free_tree(struct enode *e, u32 *p, int lvl, u32 from)	/* zwalnia wszystko od bloku nr from w tym poddrzewie */
{
	struct esb *s = e->s;
	if (!*p) return;
	if (lvl) {
		struct buf *b = valid(s, *p) ? buf_get(s, *p, true) : ERR_PTR(corrupt(s, "zły numer bloku pośredniego")); u32 span = lvl == 1 ? 1 : PTRS;
		if (IS_ERR(b) || b->busy) { fail(s, "nie mogę odczytać bloku pośredniego"); return; }	/* zwolnienie połowy pliku zepsułoby dysk */
		u32 *t = b->data; b->busy = true;
		for (u32 j = from / span; j < PTRS; j++) free_tree(e, &t[j], lvl - 1, j == from / span ? from % span : 0);
		b->busy = false;
		if (from) buf_dirty(s, b);
	}
	if (!from) { bfree(s, *p); *p = 0; e->nblk -= BS / 512; }
}
static void free_blocks(struct enode *e, u64 from)
{
	for (u32 i = from; i < 12; i++) free_tree(e, &e->block[i], 0, 0);
	if (from < 12 + PTRS) free_tree(e, &e->block[12], 1, from > 12 ? from - 12 : 0);
	if (from < MAX_PAGES) free_tree(e, &e->block[13], 2, from > 12 + PTRS ? from - 12 - PTRS : 0);
}

/* ---- strony z danymi ----
 * Strona w pamięci zawsze ma już swój blok na dysku; dziur nie trzymamy.
 * W struct page: freelist = właściciel, index = numer w pliku, dirty = czeka na zapis. */
static struct page **slot(struct enode *e, u32 idx, bool alloc)
{
	u32 hi = idx / 512;
	if (hi >= e->ntop) {
		if (!alloc) return NULL;
		u32 n = max(e->ntop * 2, hi + 1); struct page ***t = kzalloc(n * sizeof(*t));
		if (!t) return NULL;
		memcpy(t, e->top, e->ntop * sizeof(*t)); kfree(e->top); e->top = t; e->ntop = n;
	}
	if (!e->top[hi]) { struct page *p = alloc ? alloc_zeroed_page() : NULL; if (!p) return NULL; e->top[hi] = page_address(p); }
	return &e->top[hi][idx % 512];
}
static void page_dirty(struct page *p)
{
	struct enode *e = p->freelist;
	if (!e || p->dirty) return;
	p->dirty = 1; list_del(&p->list); list_add_tail(&p->list, &e->s->dirty); e->ndirty++; e->s->ndirty++; ext_dirty++;
}
static void mmap_dirty(struct page *p) { struct enode *e = p->freelist; if (e) e->i.mtime = e->i.ctime = now_ts(); page_dirty(p); }
static void page_undirty(struct page *p)
{
	if (!p->dirty) return;
	struct enode *e = p->freelist;
	p->dirty = 0; list_del(&p->list); list_add_tail(&p->list, &clean); e->ndirty--; e->s->ndirty--; ext_dirty--;
}
static void page_drop(struct page *p)	/* wyrzuca z pamięci podręcznej */
{
	struct enode *e = p->freelist;
	page_undirty(p); list_del(&p->list); *slot(e, p->index, false) = NULL; p->freelist = NULL; e->npages--; ext_pages--;
	put_page(p);
}
static struct page *page_new(void)
{
	if (free_pages_count < mem_part(700)) trim_pages(32);
	struct page *p = free_pages_count < mem_part(300) ? NULL : alloc_page();
	if (p) { p->freelist = NULL; p->dirty = 0; }
	return p;
}
static void page_put(struct enode *e, struct page **sl, struct page *p, u32 idx)
{
	*sl = p; p->freelist = e; p->index = idx; list_add_tail(&p->list, &clean); e->npages++; ext_pages++;
}
/* Strona pliku. alloc: dziurę zapełnia; whole: zaraz będzie cała nadpisana, nie trzeba czytać. NULL i *err=0: dziura. */
static struct page *cget(struct enode *e, u32 idx, bool alloc, bool whole, int *err)
{
	struct page **sl, *p; struct esb *s = e->s; bool made = false;
	*err = idx >= MAX_PAGES ? -EFBIG : 0;
	if (*err) return NULL;
	if ((sl = slot(e, idx, false)) && *sl) { p = *sl; if (!p->dirty) { list_del(&p->list); list_add_tail(&p->list, &clean); } return p; }
	if (!alloc) { u32 nr = bmap(e, idx, false, NULL, err); if (!nr) return NULL; }
	if (!(sl = slot(e, idx, true)) || !(p = page_new())) { *err = -ENOMEM; return NULL; }
	u32 nr = bmap(e, idx, true, &made, err);
	if (!nr) { put_page(p); return NULL; }
	if (made || whole) memset(page_address(p), 0, BS);
	else {
		struct breq r; struct page *pg[BREQ_SEGS], **q; u32 n = 1, end = DIV_ROUND_UP((u64)e->i.size, BS); int e2 = 0;
		breq_init(&r, s->dev, BLK_READ, nr * 8UL); breq_add(&r, page_address(p), BS); pg[0] = p;
		/* przy okazji następne strony, jeśli leżą obok */
		for (; n < BREQ_SEGS && idx + n < end && free_pages_count > mem_part(3000); n++) {
			if (!(q = slot(e, idx + n, true)) || *q || bmap(e, idx + n, false, NULL, &e2) != nr + n || !(pg[n] = page_new())) break;
			breq_add(&r, page_address(pg[n]), BS);
		}
		blk_submit(s->dev, &r); *err = blk_poll(s->dev, &r);
		for (u32 k = 1; k < n; k++) if (*err) put_page(pg[k]); else page_put(e, slot(e, idx + k, false), pg[k], idx + k);
		if (*err) { put_page(p); return NULL; }
		if (n > 1 && idx + n == end && e->i.size % BS) memset((char *)page_address(pg[n - 1]) + e->i.size % BS, 0, BS - e->i.size % BS);
		if ((s64)(idx + 1UL) * (s64)BS > e->i.size) { u64 o = e->i.size > (s64)(idx * BS) ? e->i.size % BS : 0; memset((char *)page_address(p) + o, 0, BS - o); }
	}
	page_put(e, sl, p, idx);
	if (made) { page_dirty(p); if (e->holes) mm_hole_filled(&e->i, idx); }	/* świeży blok ma na dysku cudze stare dane */
	return p;
}
static void drop_pages(struct enode *e, u64 from)
{
	for (u64 hi = from / 512; hi < e->ntop; hi++) {
		struct page **l = e->top[hi]; u32 lo = hi == from / 512 ? from % 512 : 0;
		if (!l) continue;
		for (u32 i = lo; i < 512; i++) if (l[i]) page_drop(l[i]);
		if (!lo) { put_page(virt_to_page(l)); e->top[hi] = NULL; }
	}
	if (!from) { kfree(e->top); e->top = NULL; e->ntop = 0; }
}
static bool trim_scan(u64 n, u64 look)	/* oddaje do n najdawniej używanych stron, których nikt nie potrzebuje; ogląda najwyżej look */
{
	u64 got = 0;
	for (u64 k = min(ext_pages - ext_dirty, look); k && got < n && !list_empty(&clean); k--) {
		struct page *p = list_first(&clean, struct page, list);
		if (p->refs == 1) { page_drop(p); got++; } else { list_del(&p->list); list_add_tail(&p->list, &clean); }
	}
	return got;
}
static bool trim_pages(u64 n) { return trim_scan(n, ~0UL); }

/* ---- i-węzły ---- */
static struct dinode *raw(struct esb *s, u32 ino, struct buf **b)
{
	u32 i = (ino - 1) % s->d->ipg, off = i * s->isize;
	*b = buf_get(s, group(s, (ino - 1) / s->d->ipg)->itab + off / BS, true);
	return IS_ERR(*b) ? NULL : (*b)->data + off % BS;
}
static void put_time(struct timespec t, u32 *a, u32 *x) { *a = t.tv_sec; if (x) *x = (t.tv_sec - (s32)t.tv_sec) >> 32 << 0 | (u32)t.tv_nsec << 2; }
static struct timespec get_time(u32 a, const u32 *x) { return (struct timespec){ (s32)a + (x ? (s64)(*x & 3) << 32 : 0), x ? *x >> 2 : 0 }; }
static int store(struct enode *e)	/* przepisuje i-węzeł do bufora, jeśli coś się zmieniło */
{
	struct buf *b; struct inode *i = &e->i; struct dinode *r = raw(e->s, i->ino, &b), n;
	if (!r) return PTR_ERR(b);
	size_t len = e->s->isize >= 256 ? sizeof(n) : 128;
	memset(&n, 0, sizeof(n)); memcpy(&n, r, len);
	bool x = len > 128 && (n.extra >= 32 || !n.mode); if (x && n.extra < 32) n.extra = 32;
	n.mode = i->mode; n.uid = i->uid; n.uid_hi = i->uid >> 16; n.gid = i->gid; n.gid_hi = i->gid >> 16; n.links = i->nlink;
	n.size = i->size; if (S_ISREG(i->mode)) n.size_hi = (u64)i->size >> 32;
	put_time(i->atime, &n.atime, x ? &n.atime_x : NULL); put_time(i->mtime, &n.mtime, x ? &n.mtime_x : NULL); put_time(i->ctime, &n.ctime, x ? &n.ctime_x : NULL);
	n.dtime = e->dtime; n.nblk = e->nblk; n.flags = e->flags; n.acl = e->acl; memcpy(n.block, e->block, sizeof(n.block));
	if (memcmp(&n, r, len)) { memcpy(r, &n, len); buf_dirty(e->s, b); }
	return 0;
}
static struct enode *enode_new(struct esb *s, u32 ino, u32 mode)
{
	struct enode *e = kzalloc(sizeof(*e));
	if (!e) return NULL;
	inode_init(&e->i, mode, s->sb.dev);
	e->i.ino = ino; e->i.iops = &ext_iops; e->s = s; list_init(&e->orphan);
	e->i.fops = S_ISDIR(mode) ? &ext_dir_ops : S_ISREG(mode) ? &ext_file_ops : NULL;
	list_add_tail(&e->all, &s->inodes);
	return e;
}
static struct inode *iget(struct esb *s, u32 ino)
{
	struct enode *e; struct buf *b;
	list_for_each(e, &s->inodes, all) if (e->i.ino == ino) {
		if (!e->i.nlink) return ERR_PTR(corrupt(s, "wpis w katalogu prowadzi do skasowanego pliku"));
		if (e->idle) { e->idle = false; s->nidle--; }
		return igrab(&e->i);
	}
	if (!ino || ino > s->d->inodes || (ino != 2 && ino < s->d->first_ino)) return ERR_PTR(corrupt(s, "zły numer pliku"));
	struct dinode *r = raw(s, ino, &b);
	if (!r) return ERR_PTR(PTR_ERR(b));
	if (!r->mode || (!r->links && !s->cleaning)) return ERR_PTR(corrupt(s, "wpis w katalogu prowadzi do skasowanego pliku"));
	if (!(e = enode_new(s, ino, r->mode))) return ERR_PTR(-ENOMEM);
	struct inode *i = &e->i; bool x = s->isize >= 256 && r->extra >= 32;
	i->uid = r->uid | (u32)r->uid_hi << 16; i->gid = r->gid | (u32)r->gid_hi << 16; i->nlink = r->links;
	i->size = r->size | (S_ISREG(r->mode) ? (u64)r->size_hi << 32 : 0);
	i->atime = get_time(r->atime, x ? &r->atime_x : NULL); i->mtime = get_time(r->mtime, x ? &r->mtime_x : NULL); i->ctime = get_time(r->ctime, x ? &r->ctime_x : NULL);
	e->dtime = r->dtime; e->nblk = r->nblk; e->flags = r->flags; e->acl = r->acl; memcpy(e->block, r->block, sizeof(e->block));
	if (S_ISCHR(i->mode) || S_ISBLK(i->mode)) i->rdev = r->block[0] ? MKDEV(r->block[0] >> 8 & 255, r->block[0] & 255) : MKDEV(r->block[1] >> 8 & 0xfff, (r->block[1] & 0xff) | (r->block[1] >> 12 & 0xfff00));
	if (i->size < 0 || (S_ISDIR(i->mode) && (i->size % BS || !i->size)) || (e->flags & 0x80000)) { i->refs = 0; list_del(&e->all); kfree(e); return ERR_PTR(corrupt(s, "uszkodzony opis pliku")); }
	return i;
}
/* Plik bez nazwy, ale jeszcze otwarty: lista na dysku pozwala po awarii odzyskać jego miejsce. */
static void orphan_add(struct enode *e)
{
	e->dtime = e->s->d->last_orphan; e->s->d->last_orphan = e->i.ino; buf_dirty(e->s, e->s->sbuf);
	list_add(&e->orphan, &e->s->orphans);
}
static void orphan_del(struct enode *e)
{
	if (list_empty(&e->orphan)) return;
	if (e->orphan.prev == &e->s->orphans) { e->s->d->last_orphan = e->dtime; buf_dirty(e->s, e->s->sbuf); }
	else list_entry(e->orphan.prev, struct enode, orphan)->dtime = e->dtime;
	list_del(&e->orphan); list_init(&e->orphan); e->dtime = 0;
}
static void drop_link(struct enode *e, u32 n)
{
	e->i.nlink -= n; e->i.ctime = now_ts();
	if (!e->i.nlink) orphan_add(e);
}
static void enode_free(struct enode *e) { drop_pages(e, 0); if (e->idle) e->s->nidle--; list_del(&e->all); list_del(&e->orphan); kfree(e); }
static bool short_link(struct enode *e) { return S_ISLNK(e->i.mode) && e->nblk == (e->acl ? BS / 512 : 0); }	/* cel stoi w samym opisie */
static bool has_blocks(struct enode *e) { return S_ISREG(e->i.mode) || S_ISDIR(e->i.mode) || (S_ISLNK(e->i.mode) && !short_link(e)); }
static void free_acl(struct enode *e)	/* blok z dodatkowymi atrybutami od Linuksa; może być wspólny dla wielu plików */
{
	struct esb *s = e->s; struct buf *b = valid(s, e->acl) ? buf_get(s, e->acl, true) : ERR_PTR(-EIO); u32 *h = IS_ERR(b) ? NULL : b->data;
	if (!h || h[0] != 0xEA020000) { corrupt(s, "uszkodzony blok atrybutów"); return; }
	if (h[1] > 1) { h[1]--; buf_dirty(s, b); } else bfree(s, e->acl);
	e->acl = 0; e->nblk -= BS / 512;
}
static void ext_destroy(struct inode *i)	/* nikt już nie używa: kasujemy albo zostaje w pamięci na później */
{
	struct enode *e = E(i); struct esb *s = e->s;
	i->pipe = NULL;
	if (i->nlink) { e->idle = true; s->nidle++; list_del(&e->all); list_add_tail(&e->all, &s->inodes); if (!depth) trim(); return; }
	enter();
	if (!s->dead) {
		drop_pages(e, 0);
		if (has_blocks(e)) free_blocks(e, 0);
		if (e->acl) free_acl(e);
		orphan_del(e); i->size = 0; e->dtime = now_ts().tv_sec;
		store(e); ifree(s, i->ino, S_ISDIR(i->mode));
	}
	enode_free(e);
	leave(0);
}

/* ---- katalogi ---- */
static struct buf *dir_block(struct enode *d, u32 n, int *err)
{
	u32 nr = bmap(d, n, false, NULL, err); struct buf *b;
	if (!nr) { if (!*err) *err = corrupt(d->s, "dziura w katalogu"); return NULL; }
	if (IS_ERR(b = buf_get(d->s, nr, true))) { *err = PTR_ERR(b); return NULL; }
	return b;
}
#define REC(len) (((len) + 8 + 3) & ~3U)
static bool bad_ent(struct esb *s, struct buf *b, u32 o)
{
	struct dirent *x = b->data + o;
	if (o + 8 <= BS && !(x->rec & 3) && x->rec >= REC(x->ino ? x->len : 0) && o + x->rec <= BS && x->ino <= s->d->inodes) return false;
	corrupt(s, "uszkodzony katalog");
	return true;
}
static struct dirent *dir_find(struct enode *d, const char *name, size_t len, struct buf **ob, int *err)
{
	*err = 0;
	for (u32 n = 0; n < d->i.size / BS; n++) {
		struct buf *b = dir_block(d, n, err);
		if (!b) return NULL;
		for (u32 o = 0; o < BS; o += ((struct dirent *)(b->data + o))->rec) {
			struct dirent *x = b->data + o;
			if (bad_ent(d->s, b, o)) { *err = -EIO; return NULL; }
			if (x->ino && x->len == len && !memcmp(x->name, name, len)) { *ob = b; return x; }
		}
	}
	*err = -ENOENT;
	return NULL;
}
static void ent_set(struct dirent *x, const char *name, size_t len, struct enode *t)
{
	static const u8 ty[16] = { [1] = 5, [2] = 3, [4] = 2, [6] = 4, [8] = 1, [10] = 7, [12] = 6 };
	x->ino = t->i.ino; x->len = len; x->type = ty[t->i.mode >> 12 & 15]; memcpy(x->name, name, len);
}
static int dir_add(struct enode *d, const char *name, size_t len, struct enode *t)
{
	struct buf *b; int err = 0; u32 need = REC(len), blocks = d->i.size / BS; struct esb *s = d->s;
	if (len > 255) return -ENAMETOOLONG;
	d->flags &= ~0x1000;		/* indeks katalogu, którego nie utrzymujemy */
	for (u32 k = 0; k < blocks; k++) {
		u32 n = (d->hint + k) % blocks;
		if (!(b = dir_block(d, n, &err))) return err;
		for (u32 o = 0; o < BS; o += ((struct dirent *)(b->data + o))->rec) {
			struct dirent *x = b->data + o; if (bad_ent(s, b, o)) return -EIO;
			u32 used = x->ino ? REC(x->len) : 0;
			if (x->rec < used + need) continue;
			if (used) { struct dirent *y = b->data + o + used; y->rec = x->rec - used; x->rec = used; x = y; }
			ent_set(x, name, len, t); buf_dirty(s, b); d->hint = n;
			goto ok;
		}
	}
	bool made = false; u32 nr = bmap(d, blocks, true, &made, &err);
	if (!nr) return err;
	if (IS_ERR(b = buf_get(s, nr, false))) { free_blocks(d, blocks); return PTR_ERR(b); }
	struct dirent *x = b->data; x->rec = BS; ent_set(x, name, len, t); buf_dirty(s, b);
	d->i.size += BS; d->hint = blocks;
ok:	d->i.mtime = d->i.ctime = now_ts();
	return 0;
}
static void dir_del(struct enode *d, struct buf *b, struct dirent *x)
{
	struct dirent *p = NULL;
	for (struct dirent *y = b->data; y < x; y = (void *)y + y->rec) p = y;
	if (p) p->rec += x->rec; else x->ino = 0;
	buf_dirty(d->s, b); d->hint = 0; d->i.mtime = d->i.ctime = now_ts();
}
static int dir_empty(struct enode *d)	/* 1, 0 albo błąd */
{
	int err = 0;
	for (u32 n = 0; n < d->i.size / BS; n++) {
		struct buf *b = dir_block(d, n, &err); if (!b) return err;
		for (u32 o = 0; o < BS; o += ((struct dirent *)(b->data + o))->rec) {
			struct dirent *x = b->data + o; if (bad_ent(d->s, b, o)) return -EIO;
			if (x->ino && !(x->len == 1 && x->name[0] == '.') && !(x->len == 2 && x->name[0] == '.' && x->name[1] == '.')) return 0;
		}
	}
	return 1;
}
static int ext_readdir(struct file *f, struct dir_context *c)
{
	static const u8 ty[8] = { 0, 8, 4, 2, 6, 1, 12, 10 }; struct enode *d = E(f->inode); int err = 0;
	if (!d->i.nlink) return -ENOENT;
	if (!dir_emit_dots(f, c)) return 0;
	enter();
	for (u64 n = (c->pos - 2) / BS; n < d->i.size / BS; n++) {	/* pozycja = miejsce w katalogu + 2 */
		struct buf *b = dir_block(d, n, &err); if (!b) break;
		for (u32 o = 0; o < BS; o += ((struct dirent *)(b->data + o))->rec) {
			struct dirent *x = b->data + o;
			if (bad_ent(d->s, b, o)) return leave(-EIO);
			if (!x->ino || n * BS + o + 2 < (u64)c->pos || (x->name[0] == '.' && (x->len == 1 || (x->len == 2 && x->name[1] == '.')))) continue;
			c->pos = n * BS + o + 2;
			if (!c->emit(c, x->name, x->len, x->ino, (u32)ty[x->type & 7] << 12)) return leave(0);
			c->pos++;
		}
	}
	return leave(err);
}
static loff_t ext_dir_llseek(struct file *f, loff_t off, int wh)
{
	if (wh == 1) off += f->pos; else if (wh) return -EINVAL;
	return off < 0 ? -EINVAL : (f->pos = off);
}

/* ---- operacje na nazwach ---- */
static struct inode *ext_lookup(struct inode *dir, const char *name, size_t len)
{
	struct buf *b; int err; enter();
	struct dirent *x = dir_find(E(dir), name, len, &b, &err); struct inode *i = x ? iget(E(dir)->s, x->ino) : ERR_PTR(err);
	leave(0);
	return i;
}
static ssize_t put_data(struct enode *e, const void *buf, size_t n, loff_t pos);
static int make_dots(struct enode *e, struct enode *parent)
{
	int err = 0; u32 nr = bmap(e, 0, true, NULL, &err); struct buf *b;
	if (!nr) return err;
	if (IS_ERR(b = buf_get(e->s, nr, false))) return PTR_ERR(b);
	struct dirent *x = b->data; x->rec = 12; ent_set(x, ".", 1, e);
	x = b->data + 12; x->rec = BS - 12; ent_set(x, "..", 2, parent);
	buf_dirty(e->s, b); e->i.size = BS;
	return 0;
}
static int ext_create(struct inode *dir, const char *name, size_t len, u32 mode, u64 rdev, const char *target)
{
	struct enode *d = E(dir), *e; struct esb *s = d->s; int err = 0; size_t tl = target ? strlen(target) : 0;
	if (s->dead) return -EROFS;
	if (!dir->nlink) return -ENOENT;
	if (S_ISDIR(mode) && dir->nlink >= 32000) return -EMLINK;
	enter();
	u32 ino = ialloc(s, dir->ino, S_ISDIR(mode), &err);
	if (!ino) return leave(err);
	struct buf *b; struct dinode *r = raw(s, ino, &b);
	if (!r || !(e = enode_new(s, ino, mode))) { ifree(s, ino, S_ISDIR(mode)); return leave(r ? -ENOMEM : PTR_ERR(b)); }
	u32 gen = r->gen; memset(r, 0, s->isize); r->gen = gen + 1; buf_dirty(s, b);
	if (dir->mode & S_ISGID) {
		e->i.gid = dir->gid;
		if (S_ISDIR(mode)) e->i.mode |= S_ISGID; else if (current->euid && !in_group(dir->gid)) e->i.mode &= ~S_ISGID;
	}
	if (S_ISCHR(mode) || S_ISBLK(mode)) { e->i.rdev = rdev; e->block[1] = (MINOR(rdev) & 0xff) | MAJOR(rdev) << 8 | (MINOR(rdev) & ~0xffU) << 12; }
	if (target && tl < 60) { memcpy(e->block, target, tl); e->i.size = tl; }
	else if (target) { ssize_t w = put_data(e, target, tl, 0); if (w != (ssize_t)tl) err = w < 0 ? w : -ENOSPC; }
	if (S_ISDIR(mode)) { e->i.nlink = 2; err = make_dots(e, d); }
	if (!err) err = dir_add(d, name, len, e);
	if (err) drop_link(e, e->i.nlink); else if (S_ISDIR(mode)) dir->nlink++;
	iput(&e->i);
	return leave(err);
}
static int ext_link(struct inode *dir, const char *name, size_t len, struct inode *what)
{
	struct esb *s = E(dir)->s;
	if (s->dead) return -EROFS;
	if (!dir->nlink || !what->nlink) return -ENOENT;
	if (what->nlink >= 32000) return -EMLINK;
	enter(); int err = dir_add(E(dir), name, len, E(what));
	if (!err) { what->nlink++; what->ctime = now_ts(); }
	return leave(err);
}
static int ext_unlink(struct inode *dir, const char *name, size_t len)
{
	struct enode *d = E(dir); struct buf *b; int err; struct dirent *x;
	if (d->s->dead) return -EROFS;
	enter();
	if (!(x = dir_find(d, name, len, &b, &err))) return leave(err);
	struct inode *i = iget(d->s, x->ino);
	if (IS_ERR(i)) return leave(PTR_ERR(i));
	bool isdir = S_ISDIR(i->mode);
	if (isdir && (err = dir_empty(E(i))) != 1) { iput(i); return leave(err ? err : -ENOTEMPTY); }
	/* czytanie katalogu mogło tylko dołożyć bufory, więc b i x są nadal dobre */
	dir_del(d, b, x);
	if (isdir) dir->nlink--;
	drop_link(E(i), isdir ? i->nlink : 1);
	iput(i);
	return leave(0);
}
static int set_parent(struct enode *e, struct enode *parent)
{
	struct buf *b; int err; struct dirent *x = dir_find(e, "..", 2, &b, &err);
	if (x) { x->ino = parent->i.ino; buf_dirty(e->s, b); }
	return err;
}
static int ext_rename(struct inode *od, const char *on, size_t ol, struct inode *nd, const char *nn, size_t nl, bool swap)
{
	struct enode *o = E(od), *n = E(nd); struct esb *s = o->s; struct buf *ab, *bb; int err, e2; struct inode *a, *b = NULL; struct dirent *x, *y;
	if (s->dead) return -EROFS;
	if (!nd->nlink) return -ENOENT;
	enter();
	if (!(x = dir_find(o, on, ol, &ab, &err))) return leave(err);
	if (IS_ERR(a = iget(s, x->ino))) return leave(PTR_ERR(a));
	y = dir_find(n, nn, nl, &bb, &e2);
	if (!y && (swap || e2 != -ENOENT)) { err = e2; goto out; }
	if (y && IS_ERR(b = iget(s, y->ino))) { err = PTR_ERR(b); b = NULL; goto out; }
	bool ad = S_ISDIR(a->mode), bd = b && S_ISDIR(b->mode);
	if (swap) {
		ent_set(y, nn, nl, E(a)); buf_dirty(s, bb); ent_set(x, on, ol, E(b)); buf_dirty(s, ab);
		if (od != nd) { if (ad) set_parent(E(a), n); if (bd) set_parent(E(b), o); od->nlink += bd - ad; nd->nlink += ad - bd; }
		b->ctime = od->mtime = od->ctime = nd->mtime = nd->ctime = now_ts();
	} else {
		if (bd && (err = dir_empty(E(b))) != 1) { err = err ? err : -ENOTEMPTY; goto out; }
		if (!y && ad && od != nd && nd->nlink >= 32000) { err = -EMLINK; goto out; }
		if (y) { ent_set(y, nn, nl, E(a)); buf_dirty(s, bb); n->i.mtime = n->i.ctime = now_ts(); }
		else if ((err = dir_add(n, nn, nl, E(a)))) goto out;
		/* dir_add mogło podzielić wpis w tym samym bloku, ale początku naszego nie rusza */
		dir_del(o, ab, x);
		if (ad) { od->nlink--; nd->nlink++; if (od != nd) set_parent(E(a), n); }
		if (b) { if (bd) nd->nlink--; drop_link(E(b), bd ? b->nlink : 1); }
	}
	a->ctime = now_ts(); err = 0;
out:	iput(a); iput(b);
	return leave(err);
}

/* ---- dane ---- */
static void zero_tail(struct enode *e)	/* za końcem pliku mogą być śmieci wpisane przez mmap */
{
	struct page **sl = e->i.size % BS ? slot(e, e->i.size / BS, false) : NULL;
	if (sl && *sl) memset((char *)page_address(*sl) + e->i.size % BS, 0, BS - e->i.size % BS);
}
static ssize_t put_data(struct enode *e, const void *buf, size_t n, loff_t pos)
{
	size_t done = 0; int err = 0;
	if ((u64)pos >= MAX_PAGES * BS) return -EFBIG;
	if (pos > e->i.size) zero_tail(e);
	while (done < n) {
		size_t o = pos % BS, l = min(n - done, BS - o); struct page *p = cget(e, pos / BS, true, l == BS, &err);
		if (!p) break;
		memcpy((char *)page_address(p) + o, (const char *)buf + done, l); page_dirty(p);
		done += l; pos += l; if (pos > e->i.size) e->i.size = pos;
	}
	if (done) e->i.mtime = e->i.ctime = now_ts();
	return done ? (ssize_t)done : err;
}
static ssize_t ext_write(struct file *f, const void *buf, size_t n, loff_t *pos)
{
	struct inode *i = f->inode;
	if (E(i)->s->dead) return -EROFS;
	enter(); ssize_t r = put_data(E(i), buf, n, *pos);
	if (r > 0) { *pos += r; if (current->euid) i->mode &= ~(S_ISUID | ((i->mode & 010) ? S_ISGID : 0)); }
	return leave(r);
}
static ssize_t ext_read(struct file *f, void *buf, size_t n, loff_t *pos)
{
	struct inode *i = f->inode; size_t done = 0; int err = 0;
	if (*pos >= i->size) return 0;
	n = min(n, (size_t)(i->size - *pos)); enter();
	while (done < n) {
		size_t o = *pos % BS, l = min(n - done, BS - o); struct page *p = cget(E(i), *pos / BS, false, false, &err);
		if (err) break;
		if (p) memcpy((char *)buf + done, (char *)page_address(p) + o, l); else memset((char *)buf + done, 0, l);
		done += l; *pos += l;
	}
	return leave(done ? (ssize_t)done : err);
}
static struct page *ext_page(struct file *f, u64 idx)
{
	struct enode *e = E(f->inode); int err; bool w = file_writable(f) && !e->s->dead;
	if (idx >= DIV_ROUND_UP((u64)e->i.size, BS)) return ERR_PTR(-EIO);
	enter(); struct page *p = cget(e, idx, w, false, &err);
	if (p) get_page(p);
	else if (!err) { if ((p = alloc_user_page())) { memset(page_address(p), 0, BS); p->dirty = 1; e->holes = true; } else err = -ENOMEM; }	/* dziura w pliku tylko do odczytu */
	leave(0);
	return p ? p : ERR_PTR(err == -ENOMEM || err == -ENOSPC ? err : -EIO);
}
static int ext_truncate(struct inode *i, s64 size)
{
	struct enode *e = E(i); int err = 0;
	if (e->s->dead) return -EROFS;
	if ((u64)size > MAX_PAGES * BS) return -EFBIG;
	enter();
	if (size < i->size) {
		if (size % BS) { struct page *p = cget(e, size / BS, false, false, &err); if (err) return leave(err); if (p) { memset((char *)page_address(p) + size % BS, 0, BS - size % BS); page_dirty(p); } }
		u64 keep = DIV_ROUND_UP((u64)size, BS);
		mm_file_truncated(i, size); drop_pages(e, keep); free_blocks(e, keep);
	} else zero_tail(e);
	i->size = size; i->mtime = i->ctime = now_ts();
	return leave(0);
}
static int ext_allocate(struct inode *i, s64 from, s64 to)
{
	int err = 0; struct enode *e = E(i);
	if (e->s->dead) return -EROFS;
	if ((u64)to > MAX_PAGES * BS) return -EFBIG;
	if (DIV_ROUND_UP((u64)to, BS) - from / BS > e->s->d->free_blocks + e->nblk / 8) return -ENOSPC;
	enter();
	for (u64 p = from / BS; p < DIV_ROUND_UP((u64)to, BS); p++) if (!cget(e, p, true, false, &err)) {
		u64 keep = DIV_ROUND_UP((u64)i->size, BS); drop_pages(e, keep); free_blocks(e, keep);	/* bloków za końcem pliku ext3 nie zna */
		return leave(err == -ENOMEM ? -ENOSPC : err);
	}
	return leave(0);
}
static char *ext_readlink(struct inode *i)
{
	struct enode *e = E(i); int err = 0; char *t;
	if (i->size <= 0 || i->size >= (s64)BS) return ERR_PTR(-EIO);
	if (short_link(e)) { t = kstrndup((char *)e->block, min(i->size, 59L)); return t ? t : ERR_PTR(-ENOMEM); }
	enter(); struct page *p = cget(e, 0, false, false, &err); t = p ? kstrndup(page_address(p), i->size) : NULL; leave(0);
	return t ? t : ERR_PTR(err ? err : -EIO);
}
static u64 ext_blocks(struct inode *i) { return E(i)->nblk; }
static void ext_statfs(struct super *sb, struct ustatfs *u)
{
	struct esb *s = (struct esb *)sb; u32 over = s->jlen + s->groups * (2 + s->d->ipg * s->isize / BS) + 2;
	u->f_type = 0xEF53; u->f_blocks = s->nblocks - over; u->f_bfree = u->f_bavail = s->d->free_blocks; u->f_files = s->d->inodes; u->f_ffree = s->d->free_inodes;
}

/* ---- sprzątanie pamięci ---- */
static void trim(void)
{
	struct esb *s; struct enode *e, *n; struct buf *b, *m; u64 low = mem_part(3072) + usable_pages / 16; bool tight = free_pages_count < low;
	/* Po trochu: gdy prawie wszystko jest w mmap, przeglądanie całości co błąd strony wyrzucałoby strony wczytane przed chwilą na zapas. */
	if (tight) trim_scan(low - free_pages_count, 512);
	else if (ext_pages > usable_pages / 2) trim_scan(ext_pages - usable_pages / 2, 512);
	if (depth) return;
	list_for_each(s, &supers, list) {
		if (s->nidle > 512 || (tight && s->nidle > 16)) list_for_each_safe(e, n, &s->inodes, all) {
			if (s->nidle <= 256 && !(tight && s->nidle > 16)) break;
			if (!e->idle || e->ndirty || (writing && e->npages)) continue;	/* strona w drodze na dysk: czytanie mogłoby ją wyprzedzić */
			depth++; int bad = store(e); depth--;
			if (!bad) enode_free(e);
		}
		if (s->nbufs - s->ndb > (tight ? 32 : 2048)) list_for_each_safe(b, m, &s->bufs, list) if (!b->keep && !b->dirty && !b->io) buf_drop(s, b);
	}
}
static bool still_cached(struct page *p) { struct enode *e = p->freelist; return e && !p->dirty; }
static void unmap_and_trim(void)	/* strony zmienione zapisujemy, używane przez mmap odpinamy: program wczyta je ponownie */
{
	mm_collect_dirty(mmap_dirty);
	if (ext_dirty) disk_sync(NULL);
	mm_unmap_clean(still_cached); trim_pages(2048);
}
/* Brakuje pamięci: oddajemy, co się da. top: wołający nie trzyma żadnych wskaźników i może spać. */
bool disk_shrink(bool top)
{
	u64 was = free_pages_count;
	if (depth || !ext_pages) return false;
	trim_pages(256); trim();
	if (top && free_pages_count <= user_page_reserve + 8) unmap_and_trim();
	return free_pages_count > was && free_pages_count > user_page_reserve + 8;	/* mniej nie wystarczy na ani jedną stronę programu */
}
/* Pamięć podręczna ma ustępować programom: wołane w bezpiecznych chwilach (początek wywołania, błąd strony). */
void disk_relax(void)
{
	static u64 pause;
	u64 want = mem_part(2560);
	if (free_pages_count >= want || !ext_pages || depth) return;
	trim_pages(want - free_pages_count);
	if (free_pages_count >= want || ext_pages < mem_part(256) || ktime_ns() < pause) return;
	unmap_and_trim();
	/* Nie dało się: bez przerwy programy traciłyby strony szybciej, niż zdążą ich użyć. */
	if (free_pages_count < want + mem_part(256)) pause = ktime_ns() + 100 * NSEC_PER_MSEC;
}

/* ---- zapis ---- */
/* Seria zapisów: sąsiednie bloki łączy w jedno żądanie. */
struct batch { struct esb *s; struct breq *last; struct list_head sent; u32 next; bool poll, pages; int err; };
static void batch_init(struct batch *w, struct esb *s, bool poll, bool pages) { *w = (struct batch){ .s = s, .poll = poll, .pages = pages }; list_init(&w->sent); }
static void batch_send(struct batch *w) { if (w->last) { list_add_tail(&w->last->list, &w->sent); blk_submit(w->s->dev, w->last); w->last = NULL; } }
static void batch_add(struct batch *w, u32 nr, void *data)
{
	if (w->last && nr == w->next && breq_add(w->last, data, BS)) { w->next++; return; }
	batch_send(w);
	struct breq *r = free_pages_count < mem_part(64) ? NULL : kmalloc(sizeof(*r));
	if (!r) { if (blk_rw(w->s->dev, BLK_WRITE, nr * 8UL, data, BS)) w->err = -EIO; if (w->pages) put_page(virt_to_page(data)); return; }
	breq_init(r, w->s->dev, BLK_WRITE, nr * 8UL); breq_add(r, data, BS); w->last = r; w->next = nr + 1;
}
static int batch_end(struct batch *w)
{
	struct breq *r, *n; batch_send(w);
	list_for_each_safe(r, n, &w->sent, list) {
		if (w->poll ? blk_poll(w->s->dev, r) : blk_wait(w->s->dev, r)) w->err = -EIO;
		if (w->pages) for (int k = 0; k < r->nseg; k++) put_page(virt_to_page(r->seg[k].p));
		list_del(&r->list); kfree(r);
	}
	return w->err;
}
static int flush(struct esb *s, bool poll)
{
	struct breq r; breq_init(&r, s->dev, BLK_FLUSH, 0); blk_submit(s->dev, &r);
	return poll ? blk_poll(s->dev, &r) : blk_wait(s->dev, &r);
}
struct snap { u32 nr; void *data; };
static u32 *jblock(struct page *p, u32 type, u32 seq) { struct jhead *h = page_address(p); memset(h, 0, BS); *h = (struct jhead){ be32(JMAGIC), be32(type), be32(seq) }; return (u32 *)(h + 1); }
static void jsuper(struct esb *s, void *copy, u32 start) { struct jsuper *j = copy; j->seq = be32(s->jseq); j->start = be32(start); j->err = 0; }
static int to_journal(struct esb *s, struct snap *m, u32 n, struct batch *w, struct page **jp)
{
	u32 pos = 1, k = 0; void *js = page_address(jp[0]);
	jsuper(s, js, 1); batch_add(w, s->jmap[0], js);
	for (u32 d = 1; k < n; d++) {
		struct jtag *t = (struct jtag *)jblock(jp[d], 1, s->jseq); void *desc = page_address(jp[d]); u32 at = pos++, c = 0;
		for (; c < NTAGS && k < n; c++, k++) {
			t->nr = be32(m[k].nr); t->flags = be32((c ? 2 : 0) | (c == NTAGS - 1 || k == n - 1 ? 8 : 0));
			bool esc = *(u32 *)m[k].data == be32(JMAGIC); if (esc) t->flags |= be32(1);
			if (!c) t = (struct jtag *)((char *)t + 16);	/* po pierwszym wpisie stoi identyfikator */
			t++;
			if (!esc) { batch_add(w, s->jmap[pos++], m[k].data); continue; }
			/* przypadkiem wygląda jak wpis dziennika: zapisujemy z wyzerowanym początkiem */
			u32 *tmp = kmalloc(BS); if (!tmp) return -ENOMEM;
			memcpy(tmp, m[k].data, BS); *tmp = 0; int e = blk_rw(s->dev, BLK_WRITE, s->jmap[pos++] * 8UL, tmp, BS); kfree(tmp);
			if (e) return e;
		}
		batch_add(w, s->jmap[at], desc);
	}
	return pos;
}
static int trim_freed(struct esb *s, int which, bool poll)	/* mówi dyskowi, które bloki są już niepotrzebne: plik obrazu może się skurczyć */
{
	u64 *m = s->pend[which]; int sent = 0;
	if (blk_can_trim(s->dev)) for (u32 i = 0; i < s->nblocks && sent < 256;) {
		if (!m[i / 64]) { i = (i | 63) + 1; continue; }
		if (!(m[i / 64] & 1UL << i % 64)) { i++; continue; }
		u32 a = i; while (i < s->nblocks && (m[i / 64] & 1UL << i % 64)) i++;
		if (i - a < 4) continue;
		struct breq r; breq_init(&r, s->dev, BLK_DISCARD, 0);
		r.trim.sector = a * 8UL + s->dev->start; r.trim.n = (i - a) * 8; r.trim.flags = 0;
		breq_add(&r, &r.trim, 16); blk_submit(s->dev, &r); if (poll) blk_poll(s->dev, &r); else blk_wait(s->dev, &r);
		sent++;
	}
	memset(m, 0, DIV_ROUND_UP(s->nblocks, 64) * 8); s->npend[which] = 0;
	return 0;
}
static int commit(struct esb *s, bool poll)
{
	struct enode *e; struct buf *b, *bn; struct page *p, *pn; struct batch data, meta; int err = 0; u32 n = 0;
	/* 1. Jedna chwila: nikt inny teraz nie działa. */
	depth++;
	mm_collect_dirty(mmap_dirty);
	list_for_each(e, &s->inodes, all) { int e2 = store(e); if (e2) err = e2; }
	if (s->ndirty || s->ndb) { s->d->wtime = now_ts().tv_sec; buf_dirty(s, s->sbuf); }
	if (err || (!s->ndirty && !s->ndb)) { depth--; if (err && err != -ENOMEM) fail(s, "nie mogę odczytać opisów plików"); return err; }
	u32 njp = 2 + DIV_ROUND_UP(s->ndb, NTAGS), nm = s->ndb;
	bool journal = s->jlen && nm + njp < s->jlen;
	if (s->jlen && !journal) printk("Dysk %s: za dużo zmian naraz, zapisuję bez dziennika.\n", s->dev->name);
	struct snap *m = kmalloc(nm * sizeof(*m)); struct page **jp = kzalloc(njp * sizeof(*jp));
	if (free_pages_count < nm + njp + mem_part(256)) poll = true;	/* bez kopii: nikogo nie wpuszczamy, aż skończymy */
	bool ok = m && jp; for (u32 k = 0; ok && k < njp; k++) if (!(jp[k] = alloc_page())) ok = false;
	if (!ok) { for (u32 k = 0; jp && k < njp; k++) if (jp[k]) put_page(jp[k]); kfree(m); kfree(jp); depth--; return -ENOMEM; }
	batch_init(&data, s, poll, true);
	list_for_each_safe(p, pn, &s->dirty, list) {
		int e2 = 0; u32 nr = bmap(p->freelist, p->index, false, NULL, &e2);
		page_undirty(p);
		s64 end = ((struct enode *)p->freelist)->i.size;	/* śmieci wpisane przez mmap za końcem pliku nie idą na dysk */
		if (end % BS && p->index == end / BS) memset((char *)page_address(p) + end % BS, 0, BS - end % BS);
		if (nr) { get_page(p); batch_add(&data, nr, page_address(p)); } else err = -EIO;
	}
	list_for_each_safe(b, bn, &s->dbufs, list) {
		m[n].nr = b->nr; m[n].data = b->data;
		if (!poll) { struct page *c = alloc_page(); if (c) m[n].data = memcpy(page_address(c), b->data, BS); else poll = data.poll = true; }
		b->dirty = false; b->io = true; list_del(&b->list); list_add_tail(&b->list, &s->bufs); n++;
	}
	s->ndb = 0; s->gen++; int old = s->cur; s->cur ^= 1;
	depth--;
	/* 2. Dane na miejsce, opisy do dziennika. Od tej chwili wolno spać. */
	batch_init(&meta, s, poll, false);
	if (journal) {
		if (blk_rw(s->dev, BLK_READ, s->jmap[0] * 8UL, page_address(jp[0]), BS)) err = -EIO;
		int pos = err ? err : to_journal(s, m, n, &meta, jp);
		if (batch_end(&data) | batch_end(&meta)) err = -EIO;
		if (pos < 0) err = -EIO;
		if (!err) err = flush(s, poll);
		if (!err) {
			jblock(jp[njp - 1], 2, s->jseq); batch_init(&meta, s, poll, false); batch_add(&meta, s->jmap[pos], page_address(jp[njp - 1]));
			err = batch_end(&meta) ? -EIO : flush(s, poll);
		}
	} else if (batch_end(&data) || flush(s, poll)) err = -EIO;
	/* 3. Opisy na miejsce. */
	if (!err) {
		batch_init(&meta, s, poll, false);
		for (u32 k = 0; k < n; k++) batch_add(&meta, m[k].nr, m[k].data);
		err = batch_end(&meta) ? -EIO : flush(s, poll);
	}
	if (!err && journal) { s->jseq++; jsuper(s, page_address(jp[0]), 0); err = blk_rw(s->dev, BLK_WRITE, s->jmap[0] * 8UL, page_address(jp[0]), BS); if (!err) err = flush(s, poll); }
	for (u32 k = 0; k < n; k++) { struct buf *o = buf_find(s, m[k].nr); if (o) o->io = false; if (!o || o->data != m[k].data) put_page(virt_to_page(m[k].data)); }	/* kopie */
	for (u32 k = 0; k < njp; k++) put_page(jp[k]);
	kfree(m); kfree(jp);
	if (err) { fail(s, "błąd zapisu"); return err; }
	return trim_freed(s, old, poll);
}
static void mark(struct esb *s, bool mounted)	/* znacznik "w użyciu" w superbloku, zapisywany od ręki */
{
	if (s->jlen) { if (mounted) s->d->incompat |= 4; else s->d->incompat &= ~4; }
	else if (mounted) s->d->state &= ~1; else s->d->state |= 1;
	if (blk_rw(s->dev, BLK_WRITE, 0, s->sbuf->data, BS) || flush(s, true)) fail(s, "błąd zapisu");
}
static void esb_free(struct esb *s)
{
	struct enode *e, *en; struct buf *b, *bn;
	list_for_each_safe(e, en, &s->inodes, all) enode_free(e);
	list_for_each_safe(b, bn, &s->bufs, list) buf_drop(s, b);
	list_for_each_safe(b, bn, &s->dbufs, list) buf_drop(s, b);
	s->dev->mounted--;
	kfree(s->pend[0]); kfree(s->pend[1]); kfree(s->jmap); kfree(s->gbuf); kfree(s);
}
static bool todo(void) { struct esb *s; list_for_each(s, &supers, list) if ((s->dying && !s->users) || (s->want > s->done && !s->dead)) return true; return false; }
static void writer(void *arg)
{
	for (;;) {
		struct esb *s, *n;
		wait_event_deadline(work, todo(), ktime_ns() + NSEC_PER_SEC);
		list_for_each_safe(s, n, &supers, list) {
			int e = 0;
			if (closing) { sleep_until(ktime_ns() + NSEC_PER_SEC); break; }
			if (!s->dead) { u64 g = s->gen + 1; writing = true; e = commit(s, false); writing = false; if (closing) wake_up(&work); if (s->gen < g) s->gen = g; }	/* gdy nie było czego zapisać */
			if (e == -ENOMEM) { trim(); sleep_until(ktime_ns() + 10 * NSEC_PER_MSEC); continue; }
			if (s->dying && !s->users) {
				if (!s->dead && (s->ndb || s->ndirty)) { n = s; continue; }
				if (!s->dead) mark(s, false);
				list_del(&s->list); esb_free(s); wake_up(&work);
				continue;
			}
			s->done = s->gen; wake_up(&s->wq);
		}
	}
}
static int esb_sync(struct esb *s)	/* śpi, aż wszystko, co było do tej pory, znajdzie się na dysku */
{
	u64 want = s->gen + 1; struct wait_entry w = { .task = current };
	s->want = max(s->want, want); s->users++; wake_up(&work); wait_add(&s->wq, &w);
	while (s->done < want && !s->dead) { current->state = TASK_UNINTERRUPTIBLE; schedule(); }
	wait_del(&w); int r = s->dead ? -EIO : 0;
	if (!--s->users && s->dying) wake_up(&work);	/* umount czekał tylko na nas */
	return r;
}
int disk_sync(struct inode *i)	/* i = NULL: wszystkie dyski */
{
	struct esb *s; int r = 0; u64 mark_ = 0;
	if (i) return i->iops == &ext_iops ? esb_sync(E(i)->s) : 0;
again:	list_for_each(s, &supers, list) if (!s->dying && !s->dead && s->sb.dev > mark_) { mark_ = s->sb.dev; if (esb_sync(s)) r = -EIO; goto again; }
	return r;
}
static bool crowded(struct esb *s)
{
	return !s->dead && !s->dying && (s->ndirty > min(usable_pages / 16, 2048UL) || s->ndb > MAX_DB || (s->npend[0] + s->npend[1] && s->d->free_blocks - s->npend[0] - s->npend[1] < 64));
}
void disk_throttle(void)	/* na początku wywołań, które zmieniają pliki: nie pozwala uzbierać zbyt wiele */
{
	struct esb *s;
again:	list_for_each(s, &supers, list) if (crowded(s)) { if (esb_sync(s)) return; if (!current->killed) goto again; return; }
}
bool disk_settle(struct inode *i)	/* brak miejsca: czy po zapisaniu zmian coś się zwolni */
{
	struct esb *s = i->iops == &ext_iops ? E(i)->s : NULL;
	return s && !s->dead && s->npend[0] + s->npend[1] && !esb_sync(s);
}
void disk_shutdown(void)	/* wyłączanie komputera: po powrocie nic już nie działa, więc zapisujemy od ręki */
{
	struct esb *s;
	closing = true;		/* bez tego programy, które ciągle każą zapisywać, nie dałyby się tu doczekać końca */
	struct wait_entry w = { .task = current }; wait_add(&work, &w);
	while (writing) { current->state = TASK_UNINTERRUPTIBLE; schedule(); }
	wait_del(&w);
	list_for_each(s, &supers, list) if (!s->dead) {
		int e; while ((e = commit(s, true)) == -ENOMEM && trim_pages(64)) ;
		if (!e && !s->dead) mark(s, false);
	}
}
void ext_report(void (*say)(const char *f, ...))	/* dla konsoli ratunkowej */
{
	struct esb *s;
	if (list_empty(&supers)) say("Żaden pendrive nie jest podłączony.\n");
	list_for_each(s, &supers, list) {
		struct ustatfs u = { 0 }; ext_statfs(&s->sb, &u);
		say("%s: zajęte %lu MB z %lu MB, %s.\n", s->dev->name, (u.f_blocks - u.f_bfree) * BS >> 20, u.f_blocks * BS >> 20,
			s->dead ? "uszkodzony, tylko do odczytu" : s->sb.ro ? "tylko do odczytu" : "można zapisywać");
		say("Zmiany, które jeszcze nie trafiły na pendrive: %s.\n", s->want > s->done || s->ndirty || s->ndb || writing ? "są, zapiszą się po powrocie do systemu" : "nie ma");
	}
}
void disk_umount_wait(void)
{
	struct esb *s; struct wait_entry w = { .task = current }; bool any;
	wait_add(&work, &w);
	do { any = false; list_for_each(s, &supers, list) any |= s->dying; if (any) { current->state = TASK_UNINTERRUPTIBLE; schedule(); } } while (any);
	wait_del(&w);
}
static void ext_kill(struct super *sb) { ((struct esb *)sb)->dying = true; wake_up(&work); }

/* ---- montowanie ---- */
/* Przepisuje na miejsce to, co przed awarią zdążyło trafić do dziennika. Przebieg 0: szuka końca, 1: spisuje odwołane, 2: przepisuje. */
struct revoked { struct revoked *next; u32 nr, seq; };
static int replay(struct esb *s, struct jsuper *j)
{
	u32 first = be32(j->first), len = min(be32(j->maxlen), s->jlen), end = 0, count = 0; int err = 0; struct revoked *rv = NULL, *r;
	char *h = kmalloc(BS), *d = kmalloc(BS);
	if (!h || !d) { err = -ENOMEM; goto out; }
	if (!first || first >= len || be32(j->start) >= len) { err = -EIO; goto out; }
	for (int pass = 0; pass < 3 && !err; pass++) {
		u32 pos = be32(j->start), seq = be32(j->seq), steps = 0;
#define NEXT(p) ((p) + 1 >= len ? first : (p) + 1)
		while (!err && (!pass || seq != end) && steps++ < len) {
			if (blk_rw(s->dev, BLK_READ, s->jmap[pos] * 8UL, h, BS)) { err = -EIO; break; }
			struct jhead *x = (void *)h; u32 ty = be32(x->type);
			if (x->magic != be32(JMAGIC) || be32(x->seq) != seq) break;
			pos = NEXT(pos);
			if (ty == 2) { seq++; if (!pass) end = seq; continue; }
			if (ty == 5) {
				u32 n = min(be32(*(u32 *)(h + 12)), (u32)BS);
				for (u32 o = 16; pass == 1 && o + 4 <= n; o += 4) {
					if (!(r = kmalloc(sizeof(*r)))) { err = -ENOMEM; break; }
					r->nr = be32(*(u32 *)(h + o)); r->seq = seq; r->next = rv; rv = r;
				}
				continue;
			}
			if (ty != 1) break;
			for (char *t = h + 12; t + 8 <= h + BS;) {
				struct jtag g = { be32(((struct jtag *)t)->nr), be32(((struct jtag *)t)->flags) & 0xffff }; u32 at = pos; pos = NEXT(pos); steps++;
				if (pass == 2) {
					for (r = rv; r && !(r->nr == g.nr && (s32)(r->seq - seq) >= 0); r = r->next) ;
					if (!r) {
						if (g.nr >= s->nblocks || blk_rw(s->dev, BLK_READ, s->jmap[at] * 8UL, d, BS)) { err = -EIO; break; }
						if (g.flags & 1) *(u32 *)d = be32(JMAGIC);
						if (blk_rw(s->dev, BLK_WRITE, g.nr * 8UL, d, BS)) { err = -EIO; break; }
						count++;
					}
				}
				if (g.flags & 8) break;
				t += (g.flags & 2) ? 8 : 24;
			}
		}
		if (!pass && !end) end = seq = be32(j->seq);
		s->jseq = end + 1;
	}
	if (!err) err = flush(s, true);
	if (count) printk("Dysk %s: komputer wyłączono w trakcie zapisu, dokończone z dziennika (%u bloków).\n", s->dev->name, count);
out:	while ((r = rv)) { rv = r->next; kfree(r); }
	kfree(h); kfree(d);
	return err;
}
static int journal_open(struct esb *s)
{
	if (s->d->jinum > s->d->inodes) return -EINVAL;
	struct buf *b; struct dinode *r = raw(s, s->d->jinum, &b); int err = 0;
	if (!r) return PTR_ERR(b);
	u32 n = r->size / BS; struct enode t = { .s = s };	/* tylko po to, żeby odczytać numery bloków */
	if (n < 16 || n > 32768 || r->mode >> 12 != 8 || !(s->jmap = kmalloc(n * 4))) return -EINVAL;
	memcpy(t.block, r->block, sizeof(t.block));
	for (u32 i = 0; i < n; i++) if (!(s->jmap[i] = bmap(&t, i, false, NULL, &err))) return -EIO;
	s->jlen = n;
	struct jsuper *j = kmalloc(BS);
	if (!j) return -ENOMEM;
	err = blk_rw(s->dev, BLK_READ, s->jmap[0] * 8UL, j, BS);
	if (!err && (j->h.magic != be32(JMAGIC) || be32(j->bs) != BS || (be32(j->h.type) & ~7) || be32(j->first) != 1 || (j->incompat & ~be32(1)))) err = -EINVAL;
	s->jseq = be32(j->seq);
	if (!err && j->start) {
		err = blk_readonly(s->dev) ? -EROFS : replay(s, j);
		if (!err) { j->start = 0; j->seq = be32(s->jseq); err = blk_rw(s->dev, BLK_WRITE, s->jmap[0] * 8UL, j, BS); if (!err) err = flush(s, true); }
		if (!err) err = 1;		/* wszystko trzeba wczytać od nowa */
	}
	kfree(j);
	return err;
}
static int load(struct esb *s)		/* superblok i opisy grup */
{
	struct buf *b;
	s->nblocks = 1;			/* na razie wolno czytać tylko blok 0 */
	if (IS_ERR(s->sbuf = buf_get(s, 0, true))) return PTR_ERR(s->sbuf);
	struct dsuper *d = s->d = s->sbuf->data + 1024;
	if (d->magic != 0xEF53) return -EINVAL;
	s->isize = d->rev ? d->isize : 128;
	if (d->log_bs != 2 || d->first_data || d->blocks < 16 || d->blocks > (1U << 18) || d->blocks > s->dev->sectors / 8 || (d->incompat & ~6U) || !(d->incompat & 2) || (d->ro_compat & ~0x43U) ||
	    !d->bpg || d->bpg > BS * 8 || d->bpg % 64 || !d->ipg || d->ipg > BS * 8 || (s->isize != 128 && s->isize != 256) || !d->rev) {
		printk("Dysk %s: tego rodzaju systemu plików nie znam.\n", s->dev->name); return -EINVAL;
	}
	s->nblocks = d->blocks; s->groups = DIV_ROUND_UP(d->blocks, d->bpg); u32 gb = DIV_ROUND_UP(s->groups, 128);
	if (d->inodes != s->groups * d->ipg || d->first_ino < 11) return -EINVAL;
	kfree(s->gbuf);
	if (!(s->gbuf = kzalloc(gb * sizeof(*s->gbuf)))) return -ENOMEM;
	for (u32 i = 0; i < gb; i++) { if (IS_ERR(b = buf_get(s, 1 + i, true))) return PTR_ERR(b); s->gbuf[i] = b; b->keep = true; }
	s->sbuf->keep = true;
	for (u32 g = 0; g < s->groups; g++) {	/* mapy i i-węzły każdej grupy leżą w niej samej, za opisami grup */
		struct dgroup *x = group(s, g); u64 lo = max(g * d->bpg, gb + 1), hi = min((g + 1) * d->bpg, s->nblocks);
		if (x->bbm < lo || x->bbm >= hi || x->ibm < lo || x->ibm >= hi || x->itab < lo || (u64)x->itab + d->ipg * s->isize / BS > hi) return -EINVAL;
	}
	return 0;
}
static int orphans_clean(struct esb *s)	/* pliki skasowane, ale otwarte w chwili awarii */
{
	int n = 0;
	for (u32 ino = s->d->last_orphan; ino && n < 100000; n++) {
		s->cleaning = true; struct inode *i = iget(s, ino); s->cleaning = false;
		if (IS_ERR(i)) return PTR_ERR(i);
		struct enode *e = E(i);
		ino = e->dtime; s->d->last_orphan = ino; buf_dirty(s, s->sbuf); e->dtime = 0;
		iput(i);
	}
	return 0;
}
struct super *ext_mount(struct blkdev *b, const char *type)
{
	static struct task *thread; int err; struct buf *x, *n;
	if (b->mounted) return ERR_PTR(-EBUSY);
	struct esb *s = kzalloc(sizeof(*s));
	if (!s) return ERR_PTR(-ENOMEM);
	s->sb = (struct super){ .refs = 1, .type = type, .dev = new_dev(), .statfs = ext_statfs, .kill = ext_kill };
	s->dev = b; b->mounted++; wait_queue_init(&s->wq);
	list_init(&s->bufs); list_init(&s->dbufs); list_init(&s->inodes); list_init(&s->orphans); list_init(&s->dirty);
	enter();
	if ((err = load(s))) goto bad;
	if ((s->d->compat & 4) && s->d->jinum) {
		if ((err = journal_open(s)) < 0) { printk("Dysk %s: nie mogę otworzyć dziennika (błąd %d).\n", b->name, -err); goto bad; }
		if (err) { list_for_each_safe(x, n, &s->bufs, list) buf_drop(s, x); if ((err = load(s))) goto bad; }
	} else if (!(s->d->state & 1)) printk("Dysk %s nie był poprawnie odłączony i nie ma dziennika. Warto go sprawdzić.\n", b->name);
	size_t bm = DIV_ROUND_UP(s->nblocks, 64) * 8;
	err = -ENOMEM; if (!(s->pend[0] = kzalloc(bm)) || !(s->pend[1] = kzalloc(bm))) goto bad;
	struct inode *root = iget(s, 2);
	if (IS_ERR(root) || !S_ISDIR(root->mode)) { err = -EIO; goto bad; }
	s->sb.root = root;
	if (blk_readonly(b)) s->dead = s->sb.ro = true;
	else if (s->d->state & 2) fail(s, "zapisano na nim wcześniej błąd");
	else {
		s->d->mnt_count++; s->d->mtime = now_ts().tv_sec; buf_dirty(s, s->sbuf);
		mark(s, true);
		if ((err = orphans_clean(s))) goto bad;
	}
	if (!thread && !(thread = kthread_create(writer, NULL, "zapis"))) { err = -ENOMEM; goto bad; }
	list_add_tail(&s->list, &supers);
	leave(0);
	return &s->sb;
bad:	leave(0); esb_free(s);
	return ERR_PTR(err);
}
static const struct inode_ops ext_iops = {
	.lookup = ext_lookup, .create = ext_create, .link = ext_link, .unlink = ext_unlink, .rename = ext_rename, .readlink = ext_readlink,
	.truncate = ext_truncate, .allocate = ext_allocate, .blocks = ext_blocks, .destroy = ext_destroy,
};
static const struct file_ops ext_file_ops = { .read = ext_read, .write = ext_write, .llseek = generic_llseek, .get_page = ext_page, .dirty = mmap_dirty };
static const struct file_ops ext_dir_ops = { .readdir = ext_readdir, .llseek = ext_dir_llseek };
