/* Kicia - tmpfs: system plików w pamięci. Trzyma katalog główny, /tmp i pamięć współdzieloną. */
#include "vfs.h"

#define LEAF 512UL				/* tyle stron opisuje jeden liść tablicy */
#define MAX_TOP 524288UL			/* liści na plik, czyli do 1 TB */
/* Pliki nie mogą zająć całej pamięci: tyle stron zostaje na uruchamianie programów. */
#define RESERVE (mem_part(2048) + usable_pages / 32)
u64 tmpfs_pages;				/* wszystkie strony z danymi (Cached w /proc/meminfo) */

struct tsuper { struct super sb; u64 max, used, inodes; };
struct tnode;
struct tent { struct list_head list; struct tent *hnext; struct tnode *node; u64 cookie; u32 hash, len; char name[]; };
struct tnode {
	struct inode i;				/* musi być pierwsze */
	struct tsuper *ts;
	/* plik: tablica liści, każdy liść to strona ze wskaźnikami na 512 stron danych */
	struct page ***top; u64 ntop, npages;
	/* katalog: lista w kolejności dodawania + tablica mieszająca */
	struct list_head ents; struct tent **hash; u32 nhash, count; u64 cookie;
	/* dowiązanie */
	char *target;
	struct list_head dying;
};
static inline struct tnode *T(struct inode *i) { return (struct tnode *)i; }
static const struct inode_ops tmpfs_iops;
static const struct file_ops tmpfs_file_ops, tmpfs_dir_ops;

/* ---- dane pliku ---- */
/* keep = ile stron ma zostać wolnych po dołożeniu brakującej; 0 = niczego nie dokładaj. */
static struct page **slot(struct tnode *t, u64 idx, u64 keep)
{
	u64 hi = idx / LEAF;
	if (hi >= t->ntop) {
		if (!keep || hi >= MAX_TOP) return NULL;
		u64 n = t->ntop ? t->ntop * 2 : 4;
		while (n <= hi) n *= 2;
		if (free_pages_count <= keep + n * sizeof(struct page **) / PAGE_SIZE) return NULL;
		struct page ***nt = kzalloc(n * sizeof(*nt));
		if (!nt) return NULL;
		memcpy(nt, t->top, t->ntop * sizeof(*nt));
		kfree(t->top); t->top = nt; t->ntop = n;
	}
	if (!t->top[hi]) {
		struct page *p = keep && free_pages_count > keep ? alloc_zeroed_page() : NULL;
		if (!p) return NULL;
		t->top[hi] = page_address(p);
	}
	return &t->top[hi][idx % LEAF];
}
/* Strona pliku do zapisu; brakującą dokłada (wyzerowaną, chyba że zaraz będzie cała nadpisana). */
static struct page *grab(struct tnode *t, u64 idx, bool zero, u64 keep)
{
	struct page **s = slot(t, idx, keep);
	if (!s) return NULL;
	if (*s) return *s;
	if (t->ts->used >= t->ts->max || free_pages_count <= keep) return NULL;
	struct page *p = alloc_user_page();
	if (!p) return NULL;
	if (zero) memset(page_address(p), 0, PAGE_SIZE);
	t->ts->used++; t->npages++; tmpfs_pages++;
	return *s = p;
}
static void drop_pages(struct tnode *t, u64 from)	/* zwalnia strony od numeru from */
{
	for (u64 hi = from / LEAF; hi < t->ntop; hi++) {
		struct page **l = t->top[hi];
		if (!l) continue;
		u64 lo = hi == from / LEAF ? from % LEAF : 0;
		for (u64 i = lo; i < LEAF; i++) if (l[i]) { put_page(l[i]); l[i] = NULL; t->ts->used--; t->npages--; tmpfs_pages--; }
		if (!lo) { put_page(virt_to_page(l)); t->top[hi] = NULL; }
	}
	if (!from) { kfree(t->top); t->top = NULL; t->ntop = 0; }
}
static int tmpfs_truncate(struct inode *i, s64 size)
{
	if ((u64)size > MAX_TOP * LEAF * PAGE_SIZE) return -EFBIG;
	if (size < i->size) {
		mm_file_truncated(i, size);
		drop_pages(T(i), DIV_ROUND_UP((u64)size, PAGE_SIZE));
		struct page **s = (size & ~PAGE_MASK) ? slot(T(i), size >> PAGE_SHIFT, 0) : NULL;
		if (s && *s) memset((char *)page_address(*s) + (size & ~PAGE_MASK), 0, PAGE_SIZE - (size & ~PAGE_MASK));
	}
	i->size = size; i->mtime = i->ctime = now_ts();
	return 0;
}
static int tmpfs_allocate(struct inode *i, s64 from, s64 to)
{
	if ((u64)to > MAX_TOP * LEAF * PAGE_SIZE) return -EFBIG;
	if (DIV_ROUND_UP((u64)to, PAGE_SIZE) - (from >> PAGE_SHIFT) > free_pages_count + T(i)->npages) return -ENOSPC;
	for (u64 p = from >> PAGE_SHIFT; p < DIV_ROUND_UP((u64)to, PAGE_SIZE); p++) if (!grab(T(i), p, true, RESERVE)) return -ENOSPC;
	return 0;
}
ssize_t tmpfs_write(struct inode *i, const void *buf, size_t n, loff_t pos)
{
	size_t done = 0;
	if ((u64)pos >= MAX_TOP * LEAF * PAGE_SIZE) return -EFBIG;
	while (done < n) {
		size_t o = pos & ~PAGE_MASK, l = min(n - done, PAGE_SIZE - o);
		struct page *p = grab(T(i), pos >> PAGE_SHIFT, l != PAGE_SIZE, RESERVE);
		if (!p) break;
		memcpy((char *)page_address(p) + o, (const char *)buf + done, l);
		done += l; pos += l;
		if (pos > i->size) i->size = pos;
	}
	if (done && current->euid) i->mode &= ~(S_ISUID | ((i->mode & 010) ? S_ISGID : 0));	/* zmieniony program traci prawa właściciela */
	if (done) i->mtime = i->ctime = now_ts();
	return done || !n ? (ssize_t)done : -ENOSPC;
}
static ssize_t file_write(struct file *f, const void *buf, size_t n, loff_t *pos)
{
	ssize_t r = tmpfs_write(f->inode, buf, n, *pos);
	if (r > 0) *pos += r;
	return r;
}
static ssize_t file_read(struct file *f, void *buf, size_t n, loff_t *pos)
{
	struct inode *i = f->inode; size_t done = 0;
	if (*pos >= i->size) return 0;
	n = min(n, (size_t)(i->size - *pos));
	while (done < n) {
		size_t o = *pos & ~PAGE_MASK, l = min(n - done, PAGE_SIZE - o);
		struct page **s = slot(T(i), *pos >> PAGE_SHIFT, 0);
		if (s && *s) memcpy((char *)buf + done, (char *)page_address(*s) + o, l);
		else memset((char *)buf + done, 0, l);		/* dziura w pliku */
		done += l; *pos += l;
	}
	return done;
}
static struct page *file_page(struct file *f, u64 index)
{
	if (index >= DIV_ROUND_UP((u64)f->inode->size, PAGE_SIZE)) return ERR_PTR(-EIO);
	/* Pamięć współdzielona bez nazwy to nie dysk: może sięgnąć do rezerwy, a gdy i tej brak, trzeba kogoś
	 * zamknąć. Pełny dysk to kłopot tylko tego, kto pisze do pliku (SIGBUS). */
	struct tsuper *ts = T(f->inode)->ts; bool named = f->inode->nlink;
	struct page *p = grab(T(f->inode), index, true, named ? RESERVE : mem_part(1024));
	if (!p) return ERR_PTR(named || ts->used >= ts->max ? -EIO : -ENOMEM);
	get_page(p);
	return p;
}

/* ---- katalogi ---- */
static u32 name_hash(const char *s, size_t n) { u32 h = 2166136261u; while (n--) h = (h ^ (u8)*s++) * 16777619u; return h; }
static struct tent *find(struct tnode *d, const char *name, size_t len)
{
	if (!d->nhash) return NULL;
	u32 h = name_hash(name, len);
	for (struct tent *e = d->hash[h % d->nhash]; e; e = e->hnext) if (e->hash == h && e->len == len && !memcmp(e->name, name, len)) return e;
	return NULL;
}
static struct tent *ent_new(const char *name, size_t len)
{
	struct tent *e = kzalloc(sizeof(*e) + len + 1);
	if (e) { memcpy(e->name, name, len); e->len = len; e->hash = name_hash(name, len); }
	return e;
}
static int ent_room(struct tnode *d)		/* po sukcesie ent_add nie może się nie udać */
{
	if (d->nhash && d->count < d->nhash * 2) return 0;
	u32 n = d->nhash ? d->nhash * 4 : 8; struct tent **h = kzalloc(n * sizeof(*h)), *e;
	if (!h) return d->nhash ? 0 : -ENOSPC;
	list_for_each(e, &d->ents, list) { e->hnext = h[e->hash % n]; h[e->hash % n] = e; }
	kfree(d->hash); d->hash = h; d->nhash = n;
	return 0;
}
static void ent_add(struct tnode *d, struct tent *e, struct tnode *node)
{
	e->node = node; e->cookie = d->cookie++;
	e->hnext = d->hash[e->hash % d->nhash]; d->hash[e->hash % d->nhash] = e;
	list_add_tail(&e->list, &d->ents); d->count++;
	d->i.size += 20; d->i.mtime = d->i.ctime = now_ts();
	if (S_ISDIR(node->i.mode)) d->i.nlink++;	/* ".." w podkatalogu */
}
static void ent_del(struct tnode *d, struct tent *e)
{
	struct tent **p = &d->hash[e->hash % d->nhash];
	while (*p != e) p = &(*p)->hnext;
	*p = e->hnext;
	list_del(&e->list); d->count--;
	d->i.size -= 20; d->i.mtime = d->i.ctime = now_ts();
	if (S_ISDIR(e->node->i.mode)) d->i.nlink--;
	kfree(e);
}
static struct tnode *node_new(struct tsuper *ts, u32 mode)
{
	struct tnode *t = kzalloc(sizeof(*t));
	if (!t) return NULL;
	inode_init(&t->i, mode, ts->sb.dev);
	t->i.iops = &tmpfs_iops; t->ts = ts; t->cookie = 2; ts->inodes++;
	t->i.fops = S_ISDIR(mode) ? &tmpfs_dir_ops : S_ISREG(mode) ? &tmpfs_file_ops : NULL;
	if (S_ISDIR(mode)) t->i.nlink = 2;
	list_init(&t->ents); list_init(&t->dying);
	return t;
}
struct inode *tmpfs_inode(struct super *sb, u32 mode, u64 size)		/* plik bez nazwy */
{
	struct tnode *t = node_new((struct tsuper *)sb, mode);
	if (!t) return ERR_PTR(-ENOMEM);
	t->i.nlink = 0; t->i.size = size;
	return &t->i;
}
static struct inode *t_lookup(struct inode *dir, const char *name, size_t len)
{
	struct tent *e = find(T(dir), name, len);
	return e ? igrab(&e->node->i) : ERR_PTR(-ENOENT);
}
static int t_create(struct inode *dir, const char *name, size_t len, u32 mode, u64 rdev, const char *target)
{
	struct tnode *d = T(dir);
	if (!dir->nlink) return -ENOENT;		/* katalog już usunięty */
	if (free_pages_count <= RESERVE) return -ENOSPC;
	struct tent *e = ent_new(name, len); struct tnode *t = node_new(d->ts, mode);
	if (!e || !t || ent_room(d) || (target && !(t->target = kstrdup(target)))) { kfree(e); if (t) iput(&t->i); return -ENOSPC; }
	t->i.rdev = rdev;
	if (target) t->i.size = strlen(target);
	if (dir->mode & S_ISGID) {
		t->i.gid = dir->gid;
		if (S_ISDIR(mode)) t->i.mode |= S_ISGID; else if (current->euid && !in_group(dir->gid)) t->i.mode &= ~S_ISGID;
	}
	ent_add(d, e, t);
	return 0;
}
static int t_link(struct inode *dir, const char *name, size_t len, struct inode *what)
{
	if (!dir->nlink) return -ENOENT;
	struct tent *e = ent_new(name, len);
	if (!e || ent_room(T(dir))) { kfree(e); return -ENOSPC; }
	ent_add(T(dir), e, T(igrab(what)));
	what->nlink++; what->ctime = now_ts();
	return 0;
}
/* Kasuje wpis i odbiera i-węzłowi jedno dowiązanie (katalog traci oba: nazwę i "."). */
static void kill_ent(struct tnode *d, struct tent *e)
{
	struct inode *i = &e->node->i;
	ent_del(d, e);
	i->nlink = S_ISDIR(i->mode) ? 0 : i->nlink - 1; i->ctime = now_ts();
	iput(i);
}
static int t_unlink(struct inode *dir, const char *name, size_t len)
{
	struct tent *e = find(T(dir), name, len);
	if (!e) return -ENOENT;
	if (S_ISDIR(e->node->i.mode) && e->node->count) return -ENOTEMPTY;
	kill_ent(T(dir), e);
	return 0;
}
static int t_rename(struct inode *od, const char *on, size_t ol, struct inode *nd, const char *nn, size_t nl, bool swap)
{
	struct tnode *o = T(od), *n = T(nd); struct tent *a = find(o, on, ol), *b = find(n, nn, nl);
	if (!a || (swap && !b) || !nd->nlink) return -ENOENT;
	struct tnode *x = a->node, *y = b ? b->node : NULL;
	if (swap) {
		o->i.nlink += S_ISDIR(y->i.mode) - S_ISDIR(x->i.mode);
		n->i.nlink += S_ISDIR(x->i.mode) - S_ISDIR(y->i.mode);
		a->node = y; b->node = x; y->i.ctime = now_ts();
	} else {
		if (b && S_ISDIR(y->i.mode) && y->count) return -ENOTEMPTY;
		struct tent *e = ent_new(nn, nl);
		if (!e || ent_room(n)) { kfree(e); return -ENOSPC; }
		if (b) kill_ent(n, b);
		ent_del(o, a); ent_add(n, e, x);
	}
	x->i.ctime = now_ts();
	return 0;
}
static int dir_read(struct file *f, struct dir_context *c)
{
	struct tnode *d = T(f->inode); struct tent *e;
	if (!d->i.nlink) return -ENOENT;
	if (!dir_emit_dots(f, c)) return 0;
	list_for_each(e, &d->ents, list) {
		if (e->cookie < (u64)c->pos) continue;
		c->pos = e->cookie;
		if (!c->emit(c, e->name, e->len, e->node->i.ino, e->node->i.mode)) return 0;
		c->pos++;
	}
	return 0;
}
static loff_t dir_llseek(struct file *f, loff_t off, int wh)
{
	if (wh == 1) off += f->pos; else if (wh) return -EINVAL;
	return off < 0 ? -EINVAL : (f->pos = off);
}

/* ---- reszta ---- */
static char *t_readlink(struct inode *i) { char *s = kstrdup(T(i)->target); return s ? s : ERR_PTR(-ENOMEM); }
static u64 t_blocks(struct inode *i) { return T(i)->npages * (PAGE_SIZE / 512); }
static void t_destroy(struct inode *i)
{
	struct tnode *t = T(i);
	drop_pages(t, 0);
	t->ts->inodes--;
	kfree(t->hash); kfree(t->target); kfree(t);
}
/* Kasuje całe drzewo. Bez rekurencji, bo stos jądra jest mały, a katalogi bywają głębokie. */
static void t_kill(struct super *sb)
{
	LIST_HEAD(dirs); struct tent *e, *n;
	list_add(&T(sb->root)->dying, &dirs);
	while (!list_empty(&dirs)) {
		struct tnode *d = list_first(&dirs, struct tnode, dying);
		list_del(&d->dying);
		list_for_each_safe(e, n, &d->ents, list) {
			list_del(&e->list);
			if (S_ISDIR(e->node->i.mode)) list_add(&e->node->dying, &dirs); else iput(&e->node->i);
			kfree(e);
		}
		iput(&d->i);
	}
	kfree(sb);
}
static void t_statfs(struct super *sb, struct ustatfs *s)
{
	struct tsuper *t = (struct tsuper *)sb; u64 avail = free_pages_count > RESERVE ? free_pages_count - RESERVE : 0;
	s->f_type = 0x01021994;
	s->f_bfree = s->f_bavail = t->max > t->used ? min(t->max - t->used, avail) : 0;
	s->f_blocks = t->max == ~0UL ? t->used + avail : t->max;
	s->f_files = usable_pages; s->f_ffree = usable_pages - min(t->inodes, usable_pages);
}
static int t_remount(struct super *sb, const char *o)	/* size=10M, size=50%, mode=755; resztę pomijamy */
{
	struct tsuper *t = (struct tsuper *)sb;
	for (; o && *o; o = strchr(o, ',') ? strchr(o, ',') + 1 : "") {
		char *e; u64 v;
		if (!strncmp(o, "size=", 5)) {
			v = strtoul(o + 5, &e, 0); int sh = 0;
			if (e == o + 5) return -EINVAL;
			if (*e == '%') { t->max = usable_pages * v / 100; continue; }
			switch (*e | 32) { case 'g': sh = 30; break; case 'm': sh = 20; break; case 'k': sh = 10; break; case ' ': case ',': break; default: return -EINVAL; }
			t->max = v ? PAGE_ALIGN_UP(v << sh) >> PAGE_SHIFT : ~0UL;
		} else if (!strncmp(o, "mode=", 5)) sb->root->mode = S_IFDIR | (strtoul(o + 5, &e, 8) & 07777);
	}
	return 0;
}
static void t_show(struct super *sb, char *b, size_t n)
{
	struct tsuper *t = (struct tsuper *)sb;
	if (t->max != ~0UL) snprintf(b, n, ",size=%luk", t->max << (PAGE_SHIFT - 10));
}
struct super *tmpfs_new(const char *type, u32 mode, u64 max)
{
	struct tsuper *t = kzalloc(sizeof(*t)); struct tnode *r;
	if (!t) return ERR_PTR(-ENOMEM);
	t->sb = (struct super){ .refs = 1, .type = type, .dev = new_dev(), .statfs = t_statfs, .remount = t_remount, .show = t_show, .kill = t_kill };
	t->max = max;
	if (!(r = node_new(t, S_IFDIR | mode))) { kfree(t); return ERR_PTR(-ENOMEM); }
	t->sb.root = &r->i;
	return &t->sb;
}
static const struct inode_ops tmpfs_iops = {
	.lookup = t_lookup, .create = t_create, .link = t_link, .unlink = t_unlink, .rename = t_rename, .readlink = t_readlink,
	.truncate = tmpfs_truncate, .allocate = tmpfs_allocate, .blocks = t_blocks, .destroy = t_destroy,
};
static const struct file_ops tmpfs_file_ops = { .read = file_read, .write = file_write, .llseek = generic_llseek, .get_page = file_page };
static const struct file_ops tmpfs_dir_ops = { .readdir = dir_read, .llseek = dir_llseek };
