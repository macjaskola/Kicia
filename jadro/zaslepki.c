/* Kicia - puste wersje części, które mogą być wyłączone (np. jądro bez ekranu).
 * Każdą z nich przesłania prawdziwa funkcja z właściwego pliku. */
#include "fs.h"
__weak bool screen_init(void) { return false; }
__weak void screen_console_init(void) { }
__weak void screen_dev_init(void) { }
__weak void screen_write(int vt, const char *s, size_t n) { }
__weak bool screen_show(int vt, bool g) { return false; }
__weak void screen_rescue(bool on) { }
__weak void screen_log(const char *s, size_t n) { }
__weak void screen_panic(const char *m) { }
__weak void keyboard_init(void) { }
__weak void keyboard_poll(void) { }
__weak u16 screen_rows, screen_cols, screen_width, screen_height;
__weak struct tty *tty_serial, *tty_screen;
__weak void tty_init(void) { }
__weak void tty_input(struct tty *t, const char *b, size_t n) { }
__weak void tty_set_size(struct tty *t, u16 r, u16 c, u16 x, u16 y) { }
__weak void tty_hangup_session(struct process *l) { }
__weak u64 tty_devnum(struct tty *t) { return 0; }
__weak s32 tty_fg_pgrp(struct tty *t) { return -1; }
__weak int fifo_open(struct inode *i, struct file *f) { return -ENXIO; }
__weak void fifo_free(struct inode *i) { }
__weak void epoll_file_closed(struct file *f) { }
__weak void vfs_init(void) { panic("brak systemu plików"); }
__weak struct file *file_open(const char *p, int fl, u32 m) { return ERR_PTR(-ENOENT); }
__weak void fput(struct file *f) { }
__weak struct file *fget(int fd) { return NULL; }
__weak int fd_install(struct file *f, bool c) { return -EMFILE; }
__weak ssize_t kernel_read(struct file *f, void *b, size_t n, loff_t p) { return -EIO; }
__weak int file_check_exec(struct file *f) { return -EACCES; }
__weak struct file *shmem_file_create(u64 s, const char *n) { return ERR_PTR(-ENOMEM); }
__weak struct files *files_new(void) { return NULL; }
__weak struct fs_ctx *fs_new(void) { return NULL; }
__weak struct files *files_dup(struct files *f) { return NULL; }
__weak void files_put(struct files *f) { }
__weak void files_close_on_exec(struct files *f) { }
__weak struct fs_ctx *fs_dup(struct fs_ctx *f) { return NULL; }
__weak void fs_put(struct fs_ctx *f) { }
