/* Kicia - /dev: katalog urządzeń (tmpfs, do którego jądro samo dokłada węzły) i /dev/null z rodziną. */
#include "vfs.h"

struct chrdev { struct chrdev *next; char *name; u64 rdev; u32 mode; const struct file_ops *ops; void *priv; };
static struct chrdev *devs;
static struct super *dev_sb;

/* Dokłada wpis pod ścieżką względem korzenia /dev, np. "null" albo "pts/0". */
int dev_node(const char *path, u32 mode, u64 rdev, const char *target)
{
	struct inode *dir = igrab(dev_sb->root), *n; const char *s; int e;
	while ((s = strchr(path, '/'))) {
		n = dir->iops->lookup(dir, path, s - path);
		if (IS_ERR(n) && !(e = dir->iops->create(dir, path, s - path, S_IFDIR | 0755, 0, NULL))) n = dir->iops->lookup(dir, path, s - path);
		iput(dir);
		if (IS_ERR(n)) return PTR_ERR(n);
		dir = n; path = s + 1;
	}
	n = dir->iops->lookup(dir, path, strlen(path));
	if (!IS_ERR(n)) { iput(n); e = -EEXIST; } else e = dir->iops->create(dir, path, strlen(path), mode, rdev, target);
	iput(dir);
	return e;
}
int dev_remove(const char *path)
{
	struct inode *dir = igrab(dev_sb->root), *n; const char *s;
	while ((s = strchr(path, '/'))) {
		n = dir->iops->lookup(dir, path, s - path); iput(dir);
		if (IS_ERR(n)) return PTR_ERR(n);
		dir = n; path = s + 1;
	}
	int e = dir->iops->unlink(dir, path, strlen(path));
	iput(dir);
	return e;
}
int register_chrdev(const char *name, u32 major, u32 minor, u32 mode, const struct file_ops *ops, void *priv)
{
	struct chrdev *c = kzalloc(sizeof(*c));
	if (!c || !(c->name = kstrdup(name))) { kfree(c); return -ENOMEM; }
	c->rdev = MKDEV(major, minor); c->mode = S_IFCHR | (mode & 07777); c->ops = ops; c->priv = priv;
	c->next = devs; devs = c;
	return dev_sb ? dev_node(name, c->mode, c->rdev, NULL) : 0;
}
const struct file_ops *chrdev_find(u64 rdev, void **priv)
{
	if (MAJOR(rdev) == 136) return &pts_ops;	/* /dev/pts/N: numer jest w i-węźle */
	for (struct chrdev *c = devs; c; c = c->next) if (c->rdev == rdev) { *priv = c->priv; return c->ops; }
	return NULL;
}

/* ---- urządzenia pamięci (numer główny 1) ---- */
static ssize_t null_read(struct file *f, void *b, size_t n, loff_t *p) { return 0; }
static ssize_t null_write(struct file *f, const void *b, size_t n, loff_t *p) { return n; }
static ssize_t full_write(struct file *f, const void *b, size_t n, loff_t *p) { return -ENOSPC; }
static ssize_t zero_read(struct file *f, void *b, size_t n, loff_t *p) { memset(b, 0, n); return n; }
static ssize_t rand_read(struct file *f, void *b, size_t n, loff_t *p) { get_random_bytes(b, n); return n; }
static ssize_t rand_write(struct file *f, const void *b, size_t n, loff_t *p)
{
	const u8 *s = b;
	for (size_t i = 0; i < n; i += 8) { u64 v = 0; memcpy(&v, s + i, min(n - i, 8UL)); random_mix(v); }
	return n;
}
static loff_t null_seek(struct file *f, loff_t o, int wh) { return f->pos = 0; }
static struct page *zero_page(struct file *f, u64 idx) { struct page *p = alloc_user_page(); if (p) memset(page_address(p), 0, PAGE_SIZE); return p ? p : ERR_PTR(-ENOMEM); }
/* Dziennik jądra: od początku do końca, tak jak pokazuje go dmesg. */
static ssize_t kmsg_read(struct file *f, void *b, size_t n, loff_t *p)
{
	size_t all = klog_size();
	if (*p >= (loff_t)all) return 0;
	n = klog_read(b, n, all - *p); *p += n;
	return n;
}
static ssize_t kmsg_write(struct file *f, const void *b, size_t n, loff_t *p)
{
	const char *s = b; int l = min(n, 400UL);
	if (l > 3 && s[0] == '<') { char *e = memchr(s, '>', min(l, 5)); if (e) { l -= e + 1 - s; s = e + 1; } }	/* "<6>" to ważność wpisu */
	while (l && s[l - 1] == '\n') l--;
	printk("%.*s\n", l, s);
	return n;
}
/* Zegar sprzętowy PL031 (hwclock). Data w nim jest według czasu uniwersalnego. */
#define PL031 ((char *)__va(0x09010000))
static s64 days_from(s64 y, u32 m, u32 d)	/* dni od 1970-01-01 */
{
	y -= m <= 2; s64 era = y / 400; u32 yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}
static long rtc_ioctl(struct file *f, u32 cmd, u64 arg)
{
	s32 t[9] = { 0 };			/* sek, min, godz, dzień, miesiąc od 0, rok od 1900, dzień tygodnia, dzień roku, czas letni */
	if (cmd == 0x80247009) {		/* RTC_RD_TIME */
		u32 now = readl(PL031), day = now / 86400, sec = now % 86400;
		u32 z = day + 719468, era = z / 146097, doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
		u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153, m = mp < 10 ? mp + 3 : mp - 9, y = yoe + era * 400 + (m <= 2);
		t[0] = sec % 60; t[1] = sec / 60 % 60; t[2] = sec / 3600; t[3] = doy - (153 * mp + 2) / 5 + 1; t[4] = m - 1; t[5] = y - 1900;
		t[6] = (day + 4) % 7; t[7] = day - days_from(y, 1, 1);
		return copy_to_user((void *)arg, t, sizeof(t));
	}
	if (cmd == 0x4024700a) {		/* RTC_SET_TIME */
		if (current->euid) return -EPERM;
		if (copy_from_user(t, (void *)arg, sizeof(t))) return -EFAULT;
		if (t[0] < 0 || t[0] > 59 || t[1] < 0 || t[1] > 59 || t[2] < 0 || t[2] > 23 || t[3] < 1 || t[3] > 31 || t[4] < 0 || t[4] > 11 || t[5] < 70 || t[5] > 205) return -EINVAL;
		writel(days_from(t[5] + 1900, t[4] + 1, t[3]) * 86400 + t[2] * 3600 + t[1] * 60 + t[0], PL031 + 8);
		return 0;
	}
	return -ENOTTY;
}
static const struct file_ops rtc_ops = { .ioctl = rtc_ioctl };
static const struct file_ops null_ops = { .read = null_read, .write = null_write, .llseek = null_seek };
static const struct file_ops zero_ops = { .read = zero_read, .write = null_write, .llseek = null_seek, .get_page = zero_page };
static const struct file_ops full_ops = { .read = zero_read, .write = full_write, .llseek = null_seek };
static const struct file_ops rand_ops = { .read = rand_read, .write = rand_write, .llseek = null_seek };
static const struct file_ops kmsg_ops = { .read = kmsg_read, .write = kmsg_write, .llseek = null_seek };

struct super *devfs_init(void)
{
	static const struct { const char *name, *to; } links[] = {
		{ "fd", "/proc/self/fd" }, { "stdin", "/proc/self/fd/0" }, { "stdout", "/proc/self/fd/1" }, { "stderr", "/proc/self/fd/2" },
	};
	register_chrdev("rtc0", 253, 0, 0600, &rtc_ops, NULL);
	register_chrdev("rtc", 253, 0, 0600, &rtc_ops, NULL);
	register_chrdev("null", 1, 3, 0666, &null_ops, NULL);
	register_chrdev("zero", 1, 5, 0666, &zero_ops, NULL);
	register_chrdev("full", 1, 7, 0666, &full_ops, NULL);
	register_chrdev("random", 1, 8, 0666, &rand_ops, NULL);
	register_chrdev("urandom", 1, 9, 0666, &rand_ops, NULL);
	register_chrdev("kmsg", 1, 11, 0644, &kmsg_ops, NULL);
	dev_sb = tmpfs_new("devtmpfs", 0755, ~0UL);
	BUG_ON(IS_ERR(dev_sb));
	dev_node("shm", S_IFDIR | 01777, 0, NULL);
	dev_node("pts", S_IFDIR | 0755, 0, NULL);
	for (u32 i = 0; i < ARRAY_SIZE(links); i++) dev_node(links[i].name, S_IFLNK | 0777, 0, links[i].to);
	for (struct chrdev *c = devs; c; c = c->next) dev_node(c->name, c->mode, c->rdev, NULL);	/* te sprzed vfs_init */
	return dev_sb;
}
