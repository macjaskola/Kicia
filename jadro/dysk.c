/* Kicia - dysk (virtio-blk), partycje i urządzenia /dev/vda*. */
#include "vfs.h"
#include "virtio.h"
#include "blk.h"
#define QN 128
#define MAX_DEVS 32
#define MAJOR_BLK 254
struct vq {
	struct { u64 addr; u32 len; u16 flags, next; } desc[QN];
	struct { u16 flags, idx, ring[QN], pad; } avail;
	struct { u16 flags, idx; struct { u32 id, len; } ring[QN]; } used __aligned(4096);
};
struct disk {
	char *base; struct vq *q; u16 seen, nfree, free;	/* free: początek listy wolnych opisów */
	struct breq *req[QN]; struct wait_queue wq;
	bool ro, flush, trim; u64 nread, nwrite, sread, swrite;
};
enum { F_RO = 1 << 5, F_FLUSH = 1 << 9, F_DISCARD = 1 << 13 };
static struct blkdev *devs[MAX_DEVS]; static u32 ndevs;

bool blk_can_trim(struct blkdev *b) { return b->d->trim; }
bool blk_readonly(struct blkdev *b) { return b->d->ro; }
struct blkdev *blk_find(u64 rdev) { u32 m = MINOR(rdev); return MAJOR(rdev) == MAJOR_BLK && m < ndevs ? devs[m] : NULL; }

/* ---- kolejka ---- */
void breq_init(struct breq *r, struct blkdev *b, int type, u64 sector)
{
	r->h.type = type; r->h.prio = 0; r->h.sector = type == BLK_FLUSH || type == BLK_DISCARD ? 0 : sector + b->start;
	r->nseg = 0; r->status = 255; r->done = false;
}
static void reap(struct disk *d)	/* odbiera skończone */
{
	struct vq *q = d->q; bool any = false;
	while (d->seen != *(volatile u16 *)&q->used.idx) {
		dmb(ish);
		u32 id = q->used.ring[d->seen++ % QN].id; struct breq *r = id < QN ? d->req[id] : NULL;
		if (!r) continue;
		d->req[id] = NULL;
		u32 e = id, n = 1; for (; q->desc[e].flags & 1; e = q->desc[e].next) n++;
		q->desc[e].next = d->free; d->free = id; d->nfree += n;
		r->done = any = true;
	}
	if (any) wake_up(&d->wq);
}
static void disk_irq(void *arg) { struct disk *d = arg; writel(readl(d->base + R_IRQ_STATUS), d->base + R_IRQ_ACK); reap(d); }
static u16 put(struct disk *d, void *p, u32 len, bool to_us, bool more)
{
	u16 i = d->free; struct vq *q = d->q;
	q->desc[i].addr = __pa(p); q->desc[i].len = len; q->desc[i].flags = (to_us ? 2 : 0) | (more ? 1 : 0);
	d->free = q->desc[i].next; d->nfree--;
	return i;
}
void blk_submit(struct blkdev *b, struct breq *r)
{
	struct disk *d = b->d; struct vq *q = d->q; u64 sectors = 0;
	if (r->h.type == BLK_FLUSH && !d->flush) { r->status = 0; r->done = true; return; }
	while (d->nfree < r->nseg + 2) { reap(d); __asm__ volatile("yield"); }
	u16 head = put(d, &r->h, 16, false, true);
	for (int i = 0; i < r->nseg; i++) { put(d, r->seg[i].p, r->seg[i].len, r->h.type == BLK_READ, true); sectors += r->seg[i].len / SECTOR; }
	put(d, &r->status, 1, true, false);
	d->req[head] = r;
	if (r->h.type == BLK_READ) { d->nread++; d->sread += sectors; } else if (r->h.type == BLK_WRITE) { d->nwrite++; d->swrite += sectors; }
	q->avail.ring[q->avail.idx % QN] = head;
	dmb(ish);
	*(volatile u16 *)&q->avail.idx = q->avail.idx + 1;
	dsb(sy);
	writel(0, d->base + R_NOTIFY);
}
static int result(struct breq *r) { return r->status ? -EIO : 0; }
int blk_poll(struct blkdev *b, struct breq *r)
{
	while (!*(volatile bool *)&r->done) { reap(b->d); __asm__ volatile("yield"); }
	return result(r);
}
int blk_wait(struct blkdev *b, struct breq *r)
{
	struct wait_entry e = { .task = current };
	wait_add(&b->d->wq, &e);
	while (!r->done) { current->state = TASK_UNINTERRUPTIBLE; schedule(); }
	wait_del(&e);
	return result(r);
}
int blk_rw(struct blkdev *b, int type, u64 sector, void *p, size_t len)
{
	struct breq r;
	if (type != BLK_FLUSH && (sector > b->sectors || len / SECTOR > b->sectors - sector)) return -EIO;
	breq_init(&r, b, type, sector);
	if (len) breq_add(&r, p, len);
	blk_submit(b, &r);
	return blk_poll(b, &r);
}

/* ---- /dev/vda, /dev/vda1... ---- */
static int dev_open(struct inode *i, struct file *f)
{
	struct blkdev *b = blk_find(i->rdev);
	if (!b) return -ENXIO;
	if (file_writable(f) && b->d->ro) return -EROFS;
	f->priv = b;
	return 0;
}
static bool in_use(struct blkdev *b)	/* zapis obok działającego systemu plików zniszczyłby go */
{
	for (u32 i = 0; i < ndevs; i++) if (devs[i]->d == b->d && devs[i]->mounted && devs[i]->start < b->start + b->sectors && b->start < devs[i]->start + devs[i]->sectors) return true;
	return false;
}
static ssize_t dev_io(struct file *f, char *buf, size_t n, loff_t *pos, bool write)
{
	struct blkdev *b = f->priv; u64 size = b->sectors * SECTOR; size_t done = 0;
	if (write && in_use(b)) return -EBUSY;
	if ((u64)*pos >= size) return write ? -ENOSPC : 0;
	n = min(n, (size_t)(size - *pos));
	char *t = kmalloc(PAGE_SIZE);
	if (!t) return -ENOMEM;
	while (done < n) {
		u64 o = *pos % SECTOR; size_t l = min(n - done, PAGE_SIZE - o), len = (o + l + SECTOR - 1) & ~(SECTOR - 1); int e = 0;
		if (!write || len != l) e = blk_rw(b, BLK_READ, *pos / SECTOR, t, len);
		if (!e && write) { memcpy(t + o, buf + done, l); e = blk_rw(b, BLK_WRITE, *pos / SECTOR, t, len); }
		else if (!e) memcpy(buf + done, t + o, l);
		if (e) { kfree(t); return done ? (ssize_t)done : e; }
		done += l; *pos += l;
	}
	kfree(t);
	return done;
}
static ssize_t dev_read(struct file *f, void *b, size_t n, loff_t *p) { return dev_io(f, b, n, p, false); }
static ssize_t dev_write(struct file *f, const void *b, size_t n, loff_t *p) { return dev_io(f, (char *)b, n, p, true); }
static loff_t dev_llseek(struct file *f, loff_t o, int wh)
{
	struct blkdev *b = f->priv;
	if (wh == 1) o += f->pos; else if (wh == 2) o += b->sectors * SECTOR; else if (wh) return -EINVAL;
	return o < 0 ? -EINVAL : (f->pos = o);
}
static void read_partitions(struct blkdev *b);
static long dev_ioctl(struct file *f, u32 cmd, u64 arg)
{
	struct blkdev *b = f->priv;
	switch (cmd) {
	case BLKGETSIZE64: return put_user(b->sectors * SECTOR, (u64 *)arg);
	case BLKGETSIZE: return put_user((u64)b->sectors, (u64 *)arg);
	case BLKSSZGET: return put_user((u32)SECTOR, (u32 *)arg);
	case 0x1270: return put_user((u32)PAGE_SIZE, (u32 *)arg);	/* BLKBSZGET */
	case BLKROGET: return put_user((u32)b->d->ro, (u32 *)arg);
	case BLKFLSBUF: return blk_rw(b, BLK_FLUSH, 0, NULL, 0);
	case 0x125f:			/* BLKRRPART: tablica partycji się zmieniła */
		if (current->euid) return -EACCES;
		if (b->start || in_use(b)) return -EBUSY;
		read_partitions(b); return 0;
	case 0x0301: {			/* HDIO_GETGEO: wymyślona geometria, fdisk o nią pyta */
		struct { u8 heads, sect; u16 cyl; u64 start; } g = { 16, 63, min(b->sectors / (16 * 63), 65535UL), b->start };
		return copy_to_user((void *)arg, &g, sizeof(g)) ? -EFAULT : 0; }
	default: return -ENOTTY;
	}
}
const struct file_ops blkdev_ops = { .open = dev_open, .read = dev_read, .write = dev_write, .llseek = dev_llseek, .ioctl = dev_ioctl };

/* ---- wykrywanie ---- */
int dev_node(const char *path, u32 mode, u64 rdev, const char *target);
static struct blkdev *dev_add(struct disk *d, const char *name, u64 start, u64 n)
{
	for (u32 i = 0; i < ndevs; i++) if (!strcmp(devs[i]->name, name)) { devs[i]->start = start; devs[i]->sectors = n; return devs[i]; }
	struct blkdev *b = ndevs < MAX_DEVS ? kzalloc(sizeof(*b)) : NULL;
	if (!b) return NULL;
	b->d = d; b->start = start; b->sectors = n; b->minor = ndevs; strlcpy(b->name, name, sizeof(b->name));
	devs[ndevs++] = b;
	dev_node(name, S_IFBLK | 0660, MKDEV(MAJOR_BLK, b->minor), NULL);
	return b;
}
static void read_partitions(struct blkdev *b)	/* tablica MBR: cztery wpisy na końcu pierwszego sektora */
{
	u8 *s = kmalloc(SECTOR); char name[12];
	for (u32 i = 0; i < ndevs; i++) if (devs[i]->d == b->d && devs[i] != b) devs[i]->sectors = 0;
	if (s && !blk_rw(b, BLK_READ, 0, s, SECTOR) && s[510] == 0x55 && s[511] == 0xaa) for (int i = 0; i < 4; i++) {
		struct { u8 boot, chs[3], type, chs2[3]; u32 start, n; } p; memcpy(&p, s + 446 + i * 16, 16);
		if (!p.type || (p.boot & 0x7f) || !p.start || p.start >= b->sectors || p.n > b->sectors - p.start) continue;
		snprintf(name, sizeof(name), "%s%d", b->name, i + 1);
		dev_add(b->d, name, p.start, p.n);
	}
	kfree(s);
}
static void parts_show(struct seq *s)
{
	seq_printf(s, "major minor  #blocks  name\n\n");
	for (u32 i = 0; i < ndevs; i++) if (devs[i]->sectors) seq_printf(s, "%4d  %7d %10lu %s\n", MAJOR_BLK, devs[i]->minor, devs[i]->sectors / 2, devs[i]->name);
}
static void stats_show(struct seq *s)
{
	for (u32 i = 0; i < ndevs; i++) if (!devs[i]->start) {
		struct disk *d = devs[i]->d;
		seq_printf(s, "%4d %7d %s %lu 0 %lu 0 %lu 0 %lu 0 0 0 0\n", MAJOR_BLK, devs[i]->minor, devs[i]->name, d->nread, d->sread, d->nwrite, d->swrite);
	}
}
static bool disk_start(char *b, int irq, char letter)
{
	struct disk *d = kzalloc(sizeof(*d)); char name[4] = { 'v', 'd', letter, 0 };
	_Static_assert(sizeof(struct vq) == 2 * PAGE_SIZE, "vq");
	struct page *pg = alloc_pages(1);
	if (!d || !pg) return false;
	writel(0, b + R_STATUS); writel(1 | 2, b + R_STATUS);
	s64 f = virtio_hello(b, F_RO | F_FLUSH | F_DISCARD);
	writel(0, b + R_QUEUE_SEL);
	if (f < 0 || readl(b + R_QUEUE_MAX) < QN) { writel(128, b + R_STATUS); return false; }
	d->base = b; d->q = page_address(pg); memset(d->q, 0, sizeof(*d->q)); wait_queue_init(&d->wq);
	d->ro = f & F_RO; d->flush = f & F_FLUSH; d->trim = f & F_DISCARD;
	d->nfree = QN; for (int i = 0; i < QN; i++) d->q->desc[i].next = i + 1;
	virtio_queue(b, QN, d->q->desc, &d->q->avail, &d->q->used);
	irq_register(irq, disk_irq, d, "dysk");
	writel(1 | 2 | 4 | (readl(b + R_VERSION) >= 2 ? 8 : 0), b + R_STATUS);
	u64 n = readl(b + R_CONFIG) | (u64)readl(b + R_CONFIG + 4) << 32;
	struct blkdev *dev = dev_add(d, name, 0, n);
	if (dev) read_partitions(dev);
	return true;
}
void blk_init(void)
{
	char letter = 'a';
	for (int i = VIRTIO_SLOTS - 1; i >= 0; i--) {	/* QEMU daje pierwszemu urządzeniu ostatnie miejsce */
		char *b = VIRTIO_SLOT(i);
		if (readl(b + R_MAGIC) == 0x74726976 && readl(b + R_DEVICE) == 2 && letter <= 'd' && disk_start(b, VIRTIO_IRQ + i, letter)) letter++;
	}
	proc_file("partitions", 0444, parts_show, NULL);
	proc_file("diskstats", 0444, stats_show, NULL);
}
