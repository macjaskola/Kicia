/* Kicia - pliki. Wspólny interfejs dla jądra, plików, terminala i ekranu. */
#pragma once
#include "sched.h"

struct inode; struct dentry; struct file; struct poll_table; struct dir_context;

struct inode {
	int refs;
	u64 ino, dev, rdev;
	u32 mode, nlink, uid, gid;
	s64 size;
	struct timespec atime, mtime, ctime;
	const struct inode_ops *iops;	/* szczegóły: vfs.c */
	const struct file_ops *fops;
	void *priv;			/* dane systemu plików */
	void *pipe;			/* bufor FIFO (pipe.c) */
	void *locks;			/* założone blokady (blokady.c) */
};

/* Bufory są zawsze w pamięci JĄDRA; kopiowaniem do programu zajmuje się vfs.c.
 * Wyjątek: ioctl dostaje w arg surową wartość od programu (zwykle adres użytkownika). */
struct file_ops {
	int (*open)(struct inode *, struct file *);		/* po utworzeniu struct file; może podmienić f->ops/priv */
	void (*release)(struct file *);				/* przy ostatnim zamknięciu */
	ssize_t (*read)(struct file *, void *buf, size_t n, loff_t *pos);
	ssize_t (*write)(struct file *, const void *buf, size_t n, loff_t *pos);
	loff_t (*llseek)(struct file *, loff_t off, int whence);	/* NULL = -ESPIPE */
	long (*ioctl)(struct file *, u32 cmd, u64 arg);		/* NULL = -ENOTTY */
	u32 (*poll)(struct file *, struct poll_table *);	/* maska POLL*; NULL = zawsze gotowy */
	/* Strona pliku o danym numerze, z dodatkową referencją (get_page). ERR_PTR(-EIO) poza końcem. */
	struct page *(*get_page)(struct file *, u64 index);
	int (*readdir)(struct file *, struct dir_context *);
	void (*dirty)(struct page *);				/* ktoś pisał do strony przez mmap; NULL = nie trzeba wiedzieć */
};

struct file {
	int refs;
	u32 flags;			/* O_* */
	loff_t pos;
	struct inode *inode;
	struct dentry *dentry;		/* NULL dla potoków itp. */
	const struct file_ops *ops;
	void *priv;
	struct list_head epoll;		/* dla poll.c */
};
static inline bool file_readable(struct file *f) { return (f->flags & O_ACCMODE) != O_WRONLY; }
static inline bool file_writable(struct file *f) { return (f->flags & O_ACCMODE) != O_RDONLY; }

#define NR_OFILE 1024
struct files { int refs; struct file *fd[NR_OFILE]; u8 cloexec[NR_OFILE]; };
/* dysk (ext.c) */
int disk_sync(struct inode *i);			/* śpi, aż zmiany będą na dysku; NULL = wszystkie dyski */
void disk_throttle(void);
bool disk_settle(struct inode *i);
bool disk_shrink(bool top);			/* oddaje pamięć podręczną; true = coś się zwolniło */
void disk_relax(void);
void disk_shutdown(void);
extern u64 ext_pages, ext_bufs, ext_dirty;
void locks_fd_closed(struct files *t, struct file *f);
void locks_file_released(struct file *f);
long file_setlk(struct file *f, int fd, int cmd, u64 arg);
long file_flock(struct file *f, int op);
struct fs_ctx { int refs; struct dentry *cwd, *root; u32 umask; };

/* ---- vfs.c: dla reszty jądra ---- */
void vfs_init(void);				/* montuje /, wypakowuje initramfs, montuje /dev i /proc */
struct file *file_open(const char *kpath, int flags, u32 mode);		/* ERR_PTR */
struct file *file_alloc(const struct file_ops *ops, u32 flags, void *priv, u32 imode);	/* plik bez nazwy (potok itp.) */
static inline struct file *get_file(struct file *f) { f->refs++; return f; }
void fput(struct file *f);
struct file *fget(int fd);			/* z referencją (oddać przez fput) albo NULL */
int fd_install(struct file *f, bool cloexec);	/* najniższy wolny numer; przejmuje referencję TYLKO przy sukcesie; -EMFILE */
ssize_t kernel_read(struct file *f, void *buf, size_t n, loff_t pos);
char *file_path(struct file *f, char *buf, size_t n);	/* wskaźnik wewnątrz buf */
int file_check_exec(struct file *f);		/* 0 albo -EACCES (nie plik zwykły / brak x) */
struct file *shmem_file_create(u64 size, const char *name);	/* pamięć współdzielona bez nazwy w drzewie */
struct files *files_new(void);
struct fs_ctx *fs_new(void);			/* katalog główny jako / i bieżący, umask 022 */
struct files *files_dup(struct files *);
void files_put(struct files *);
void files_close_on_exec(struct files *);
struct fs_ctx *fs_dup(struct fs_ctx *);
void fs_put(struct fs_ctx *);
int register_chrdev(const char *name, u32 major, u32 minor, u32 mode, const struct file_ops *ops, void *priv);
		/* pojawia się jako /dev/<name>; przy otwarciu f->priv = priv, potem ops->open */
int dev_node(const char *path, u32 mode, u64 rdev, const char *target);	/* wpis w /dev bez rejestrowania sterownika */
int dev_remove(const char *path);
extern const struct file_ops pts_ops;		/* /dev/pts/N (tty.c) */
#define MKDEV(ma, mi) ((((u64)(ma) & 0xfff) << 8) | ((mi) & 0xff) | (((u64)(mi) & ~0xffUL) << 12))
#define MAJOR(d) (((d) >> 8) & 0xfff)
#define MINOR(d) (((d) & 0xff) | (((d) >> 12) & ~0xffUL))

/* ---- pipe.c ---- */
int fifo_open(struct inode *, struct file *);	/* mkfifo: vfs woła przy otwarciu S_ISFIFO; ustawia f->ops */
void fifo_free(struct inode *);			/* przy niszczeniu i-węzła z inode->pipe != NULL */

/* ---- poll.c ---- */
struct poll_table { void (*add)(struct poll_table *, struct wait_queue *); };
static inline void poll_wait(struct wait_queue *q, struct poll_table *pt) { if (pt && pt->add) pt->add(pt, q); }
void epoll_file_closed(struct file *f);		/* vfs woła w fput przy refs==0 */

/* ---- tty.c ---- */
struct tty;
#define NR_VT 4					/* ile ekranów z wierszem poleceń (Option+1..4) */
extern struct tty *tty_serial, *tty_screen;	/* /dev/ttyAMA0 i ten z /dev/tty1..4, który teraz widać */
struct tty *tty_vt(int n);			/* n od 0 */
void vt_switch(int n);
void tty_init(void);				/* rejestruje też /dev/console i /dev/tty */
void tty_input(struct tty *t, const char *buf, size_t n);	/* znaki od użytkownika; wolno z przerwania */
void tty_set_size(struct tty *t, u16 rows, u16 cols, u16 xpix, u16 ypix);	/* +SIGWINCH */
void tty_hangup_session(struct process *leader);	/* woła do_exit lidera sesji */
u64 tty_devnum(struct tty *t);			/* do /proc/<pid>/stat */
s32 tty_fg_pgrp(struct tty *t);

/* ---- ekran i klawiatura: ekran.c, konsola.c, klawiatura.c ---- */
bool screen_init(void);				/* false = nie ma ekranu (testy tekstowe) */
void screen_dev_init(void);			/* /dev/fb0 */
void screen_console_init(void);			/* konsola tekstowa + logo; ustawia rozmiar przez screen_rows/cols */
extern u16 screen_rows, screen_cols, screen_width, screen_height;
void screen_write(int vt, const char *s, size_t n);	/* vt od 0, NR_VT = konsola ratunkowa; UTF-8 + sekwencje ESC; wolno z każdego miejsca */
void screen_log(const char *s, size_t n);	/* komunikaty jądra: osobne wiersze, szary czas */
bool screen_show(int vt, bool graphics);	/* pokazuje inny ekran; graphics: rysuje program; false = brak pamięci */
void screen_scrollback(int pages);
bool screen_app_cursor(void);
void screen_rescue(bool on);
void screen_panic(const char *msg);		/* czerwony/ciemny ekran błędu jądra */
void keyboard_init(void);			/* virtio-input; woła tty_input(tty_screen, ...) */
void keyboard_poll(void);

/* ---- ratunek.c: konsola ratunkowa w jądrze ---- */
extern bool rescue_active, rescue_wanted, rescue_ready;	/* wanted: otworzy się na końcu obsługi przerwania */
void rescue(void);				/* wraca, gdy ktoś wpisze "wroc" */
void rescue_after_panic(void);
void rescue_catch(void);
void rescue_input(const char *t, size_t n);
const char *ksym_find(u64 addr, u64 *off);	/* nazwa funkcji jądra albo NULL */
void ext_report(void (*say)(const char *f, ...));
