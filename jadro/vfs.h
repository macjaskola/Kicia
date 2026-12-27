/* Kicia - wewnętrzny interfejs systemów plików (vfs.c, tmpfs.c, devfs.c, procfs.c, initramfs.c).
 *
 * Prawdą o zawartości katalogu jest zawsze sam system plików (inode_ops.lookup).
 * struct dentry istnieje tylko tak długo, jak ktoś jej używa (otwarty plik, katalog
 * bieżący, punkt montowania, dziecko) i mówi, pod jaką ścieżką znaleziono i-węzeł. */
#pragma once
#include "fs.h"

struct super; struct mount; struct seq;

struct inode_ops {
	struct inode *(*lookup)(struct inode *dir, const char *name, size_t len);	/* nowa referencja albo ERR_PTR */
	int (*create)(struct inode *dir, const char *name, size_t len, u32 mode, u64 rdev, const char *target);
	int (*link)(struct inode *dir, const char *name, size_t len, struct inode *what);
	int (*unlink)(struct inode *dir, const char *name, size_t len);		/* plik albo pusty katalog */
	int (*rename)(struct inode *od, const char *on, size_t ol, struct inode *nd, const char *nn, size_t nl, bool exchange);
	char *(*readlink)(struct inode *);			/* napis z kmalloc albo ERR_PTR */
	struct dentry *(*follow)(struct inode *);		/* /proc/<pid>/exe itp.: przeskok prosto do celu */
	int (*truncate)(struct inode *, s64 size);
	int (*allocate)(struct inode *, s64 from, s64 to);	/* fallocate: rezerwuje miejsce */
	u64 (*blocks)(struct inode *);				/* zajęte miejsce w blokach po 512 B */
	void (*destroy)(struct inode *);			/* NULL = kfree */
	bool fixed;						/* praw i właściciela nie da się zmienić (procfs) */
};

/* Jeden system plików; może być widoczny w kilku miejscach (mount --bind). */
struct super {
	int refs;
	const char *type;
	u64 dev;
	struct inode *root;
	void (*statfs)(struct super *, struct ustatfs *);
	int (*remount)(struct super *, const char *opts);
	void (*show)(struct super *, char *buf, size_t n);	/* dodatkowe opcje do /proc/mounts */
	void (*kill)(struct super *);
	bool ro;			/* cały system plików tylko do odczytu, np. po błędzie dysku */
	void *priv;
};
struct mount {
	struct list_head list;
	int refs;			/* 1 gdy zamontowany + po jednej na każdą dentry */
	int id;
	struct super *sb;
	const char *type;
	char *source;
	u32 flags;			/* MS_* */
	struct dentry *root, *at;	/* at = NULL dla głównego i dla wewnętrznych */
};
struct dentry {
	int refs;
	struct dentry *parent;		/* NULL w korzeniu montowania */
	struct list_head children, sibling;
	struct inode *inode;
	struct mount *mnt;
	struct mount *mounted;		/* co tu zamontowano */
	struct file *file;		/* plik bez nazwy (potok) otwierany przez /proc/<pid>/fd */
	bool gone;			/* usunięty z drzewa */
	u32 len;
	char *name;
};
#define MS_RDONLY 1
#define MS_NOSUID 2
#define MS_NODEV 4
#define MS_NOEXEC 8
#define MS_REMOUNT 32
#define MS_NOATIME 1024
#define MS_BIND 4096
#define MS_MOVE 8192
#define MS_REC 16384
#define MS_SILENT 32768
#define MS_PROPAGATION (0xfu << 17)	/* unbindable, private, slave, shared */
#define MAY_X 1
#define MAY_W 2
#define MAY_R 4

struct dir_context {
	loff_t pos;			/* readdir ustawia numer NASTĘPNEGO wpisu */
	bool (*emit)(struct dir_context *, const char *name, size_t len, u64 ino, u32 mode);	/* false = brak miejsca */
};
bool dir_emit_dots(struct file *f, struct dir_context *c);	/* pozycje 0 i 1 */

static inline struct inode *igrab(struct inode *i) { i->refs++; return i; }
void iput(struct inode *i);
void inode_init(struct inode *i, u32 mode, u64 dev);	/* refs=1, właściciel = current, czasy = teraz */
struct timespec now_ts(void);
static inline struct dentry *dget(struct dentry *d) { d->refs++; return d; }
void dput(struct dentry *d);
struct dentry *file_dentry(struct file *f);		/* nowa referencja; dla potoków tworzy zastępczą */
char *dentry_path(struct dentry *d, char *buf, size_t n);
u64 new_dev(void);
loff_t generic_llseek(struct file *f, loff_t off, int whence);
int inode_may(struct inode *i, int mask);
void mounts_show(struct seq *s, bool info);

/* Operacje na ścieżkach z wnętrza jądra (np. gniazda AF_UNIX). 0 albo -errno. */
int kern_mknod(const char *path, u32 mode, u64 rdev, const char *target);
int kern_link(const char *path, struct inode *what);
struct inode *kern_inode(const char *path, bool follow);	/* nowa referencja albo ERR_PTR */
int kern_mount(const char *path, struct super *sb, const char *source);

/* tmpfs.c */
struct super *tmpfs_new(const char *type, u32 mode, u64 max_pages);
ssize_t tmpfs_write(struct inode *i, const void *buf, size_t n, loff_t pos);
extern u64 tmpfs_pages;
/* initramfs.c, devfs.c, procfs.c */
void initramfs_unpack(void);
struct super *devfs_init(void);
struct super *proc_new(void);
void proc_init(void);
const struct file_ops *chrdev_find(u64 rdev, void **priv);

/* Rosnący napis - treść plików w /proc. */
struct seq { char *p; size_t len, cap; bool nomem; };
void seq_printf(struct seq *s, const char *fmt, ...) __printf(2, 3);
void seq_write(struct seq *s, const void *b, size_t n);
/* Dodaje plik do /proc, np. proc_file("net/dev", 0444, pokaz, NULL). Katalogi powstają same. */
void proc_file(const char *path, u32 mode, void (*show)(struct seq *), int (*store)(char *));
