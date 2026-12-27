/* mini - malutka biblioteka dla programów linuksowych arm64 bez libc.
 * Wszystkie wywołania zwracają surowy wynik jądra: liczbę albo -errno.
 * Stałe są spisane niezależnie od jadro/uapi.h, żeby testy wykryły w nim pomyłkę. */
#pragma once
#include <stdarg.h>
typedef unsigned char u8; typedef unsigned short u16; typedef unsigned int u32; typedef unsigned long u64;
typedef signed char s8; typedef short s16; typedef int s32; typedef long s64;
typedef unsigned long size_t; typedef long ssize_t;
#define NULL ((void *)0)
#define ILE(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define BAR() __asm__ volatile("" ::: "memory")

/* ---- numery wywołań ---- */
enum {
	SYS_getcwd = 17, SYS_eventfd2 = 19, SYS_epoll_create1 = 20, SYS_epoll_ctl = 21, SYS_epoll_pwait = 22, SYS_dup = 23, SYS_dup3 = 24,
	SYS_fcntl = 25, SYS_ioctl = 29, SYS_flock = 32, SYS_mknodat = 33, SYS_mkdirat = 34, SYS_unlinkat = 35, SYS_symlinkat = 36, SYS_linkat = 37,
	SYS_renameat = 38, SYS_umount2 = 39, SYS_mount = 40, SYS_statfs = 43, SYS_truncate = 45, SYS_ftruncate = 46, SYS_fallocate = 47,
	SYS_faccessat = 48, SYS_chdir = 49, SYS_fchdir = 50, SYS_chroot = 51, SYS_fchmod = 52, SYS_fchmodat = 53, SYS_fchownat = 54, SYS_openat = 56,
	SYS_close = 57, SYS_pipe2 = 59, SYS_getdents64 = 61, SYS_lseek = 62, SYS_read = 63, SYS_write = 64, SYS_readv = 65, SYS_writev = 66,
	SYS_pread64 = 67, SYS_pwrite64 = 68, SYS_sendfile = 71, SYS_pselect6 = 72, SYS_ppoll = 73, SYS_readlinkat = 78, SYS_newfstatat = 79,
	SYS_fstat = 80, SYS_fsync = 82, SYS_utimensat = 88, SYS_exit = 93, SYS_exit_group = 94, SYS_waitid = 95, SYS_set_tid_address = 96,
	SYS_futex = 98, SYS_set_robust_list = 99, SYS_nanosleep = 101, SYS_getitimer = 102, SYS_setitimer = 103, SYS_clock_settime = 112,
	SYS_clock_gettime = 113, SYS_clock_getres = 114, SYS_clock_nanosleep = 115, SYS_sched_yield = 124, SYS_kill = 129, SYS_tkill = 130,
	SYS_tgkill = 131, SYS_sigaltstack = 132, SYS_rt_sigsuspend = 133, SYS_rt_sigaction = 134, SYS_rt_sigprocmask = 135, SYS_rt_sigpending = 136,
	SYS_rt_sigtimedwait = 137, SYS_rt_sigqueueinfo = 138, SYS_rt_sigreturn = 139, SYS_setpriority = 140, SYS_getpriority = 141, SYS_reboot = 142,
	SYS_setregid = 143, SYS_setgid = 144, SYS_setreuid = 145, SYS_setuid = 146, SYS_setresuid = 147, SYS_getresuid = 148, SYS_setresgid = 149,
	SYS_times = 153, SYS_setpgid = 154, SYS_getpgid = 155, SYS_getsid = 156, SYS_setsid = 157, SYS_getgroups = 158, SYS_setgroups = 159,
	SYS_uname = 160, SYS_sethostname = 161, SYS_getrusage = 165, SYS_umask = 166, SYS_prctl = 167, SYS_gettimeofday = 169, SYS_getpid = 172,
	SYS_getppid = 173, SYS_getuid = 174, SYS_geteuid = 175, SYS_getgid = 176, SYS_gettid = 178, SYS_sysinfo = 179, SYS_brk = 214, SYS_munmap = 215,
	SYS_mremap = 216, SYS_clone = 220, SYS_execve = 221, SYS_mmap = 222, SYS_mprotect = 226, SYS_msync = 227, SYS_mincore = 232, SYS_madvise = 233,
	SYS_wait4 = 260, SYS_prlimit64 = 261, SYS_renameat2 = 276, SYS_getrandom = 278, SYS_memfd_create = 279, SYS_statx = 291, SYS_close_range = 436,
};
static inline long sc6(long n, long a, long b, long c, long d, long e, long f)
{
	register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d,
		x4 __asm__("x4") = e, x5 __asm__("x5") = f;
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory", "cc");
	return x0;
}
#define SC_(n, a, b, c, d, e, f, ...) sc6((long)(n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define sc(...) SC_(__VA_ARGS__, 0, 0, 0, 0, 0, 0, 0)	/* sc(SYS_x, arg...) */

/* ---- errno ---- */
enum { EPERM = 1, ENOENT, ESRCH, EINTR, EIO, ENXIO, E2BIG, ENOEXEC, EBADF, ECHILD, EAGAIN, ENOMEM, EACCES, EFAULT, EBUSY = 16, EEXIST, EXDEV,
	ENODEV, ENOTDIR, EISDIR, EINVAL, ENFILE, EMFILE, ENOTTY, ETXTBSY, EFBIG, ENOSPC, ESPIPE, EROFS, EMLINK, EPIPE, ENAMETOOLONG = 36,
	ENOSYS = 38, ENOTEMPTY, ELOOP, ETIMEDOUT = 110 };

/* ---- stałe ---- */
enum { O_RDONLY = 0, O_WRONLY = 1, O_RDWR = 2, O_CREAT = 0100, O_EXCL = 0200, O_TRUNC = 01000, O_APPEND = 02000, O_NONBLOCK = 04000,
	O_DIRECTORY = 040000, O_NOFOLLOW = 0100000, O_CLOEXEC = 02000000, O_PATH = 010000000 };
#define AT_FDCWD (-100)
enum { AT_SYMLINK_NOFOLLOW = 0x100, AT_REMOVEDIR = 0x200, AT_SYMLINK_FOLLOW = 0x400, AT_EMPTY_PATH = 0x1000 };
enum { S_IFMT = 0170000, S_IFSOCK = 0140000, S_IFLNK = 0120000, S_IFREG = 0100000, S_IFBLK = 060000, S_IFDIR = 040000, S_IFCHR = 020000, S_IFIFO = 010000 };
enum { PROT_NONE = 0, PROT_READ = 1, PROT_WRITE = 2, PROT_EXEC = 4, RW = 3 };
enum { MAP_SHARED = 1, MAP_PRIVATE = 2, MAP_FIXED = 0x10, MAP_ANON = 0x20, MAP_NORESERVE = 0x4000, MAP_FIXED_NOREPLACE = 0x100000 };
enum { SIGHUP = 1, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGKILL, SIGUSR1, SIGSEGV, SIGUSR2, SIGPIPE, SIGALRM, SIGTERM,
	SIGCHLD = 17, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGURG, SIGWINCH = 28, SIGRT = 34 };
#define SIG_DFL ((void *)0)
#define SIG_IGN ((void *)1)
#define SA_NOCLDSTOP 1UL
#define SA_NOCLDWAIT 2UL
#define SA_SIGINFO 4UL
#define SA_ONSTACK 0x08000000UL
#define SA_RESTART 0x10000000UL
#define SA_NODEFER 0x40000000UL
#define SA_RESETHAND 0x80000000UL
enum { SIG_BLOCK, SIG_UNBLOCK, SIG_SETMASK };
enum { WNOHANG = 1, WUNTRACED = 2, WEXITED = 4, WCONTINUED = 8, WNOWAIT = 0x1000000 };
enum { CLONE_VM = 0x100, CLONE_FS = 0x200, CLONE_FILES = 0x400, CLONE_SIGHAND = 0x800, CLONE_VFORK = 0x4000, CLONE_THREAD = 0x10000,
	CLONE_SYSVSEM = 0x40000, CLONE_SETTLS = 0x80000, CLONE_PARENT_SETTID = 0x100000, CLONE_CHILD_CLEARTID = 0x200000, CLONE_CHILD_SETTID = 0x1000000 };
enum { POLLIN = 1, POLLOUT = 4, POLLERR = 8, POLLHUP = 16, POLLNVAL = 32 };
#define M(s) (1UL << ((s) - 1))
#define PG 4096UL

/* ---- struktury ---- */
struct timespec { s64 s, ns; };
struct timeval { s64 s, us; };
struct itimerval { struct timeval co, za; };	/* powtarzaj co, pierwszy raz za */
struct stat { u64 dev, ino; u32 mode, nlink, uid, gid; u64 rdev, p1; s64 size; s32 blksize, p2; s64 blocks, atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns; u32 p3[2]; };
struct siginfo {
	s32 signo, err, code, p;
	union { struct { s32 pid; u32 uid; u64 value; } rt; struct { s32 pid; u32 uid; s32 status, p; s64 ut, st; } chld; u64 addr; u8 raw[112]; };
};
struct ksigaction { void *handler; u64 flags; void *restorer; u64 mask; };
struct stack { void *sp; s32 flags, p; u64 size; };
struct sigctx { u64 fault, x[31], sp, pc, pstate; u8 rez[4096] __attribute__((aligned(16))); };
struct uctx { u64 flags, link; struct stack stack; u64 mask; u8 un[120]; struct sigctx mc __attribute__((aligned(16))); };
_Static_assert(sizeof(struct stat) == 128 && sizeof(struct siginfo) == 128 && __builtin_offsetof(struct uctx, mc) == 176, "ABI");
struct sysinfo { s64 uptime; u64 load[3], total, free, shared, buffer, tswap, fswap; u16 procs, p1; u32 p2; u64 thigh, fhigh; u32 unit, p3; };
struct pollfd { s32 fd; s16 events, revents; };
struct epoll_event { u32 events, p; u64 data; };
struct iovec { void *base; size_t len; };
struct rlimit { u64 cur, max; };
struct rusage { struct timeval ut, st; s64 r[14]; };

/* ---- napisy i pamięć ---- */
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
size_t strlen(const char *);
int strcmp(const char *, const char *);
int strncmp(const char *, const char *, size_t);
char *strchr(const char *, int);
char *strstr(const char *, const char *);
char *strcpy(char *, const char *);
long atol(const char *);
int vsnprintf(char *, size_t, const char *, va_list);	/* %d %u %x %o %c %s %p, l, szerokość, 0, -, .n */
int snprintf(char *, size_t, const char *, ...) __attribute__((format(printf, 3, 4)));
void printf(const char *, ...) __attribute__((format(printf, 1, 2)));	/* jedna linia = jeden write */

/* ---- procesy, sygnały, czas ---- */
int emulacja(void);	/* 1 = wolna emulacja (testuj.sh -t): czasy bez sensu, brak wyrównania stosu */
extern char **srodowisko; extern u64 *auxv; extern u64 stos_startowy;
u64 aux(u64 typ);
void exit(int kod) __attribute__((noreturn));
long fork(void);
long vfork_(void) __attribute__((returns_twice));
long klonuj(u64 fl, void *stos, int *ptid, void *tls, int *ctid, int (*fn)(void *), void *arg);
long sygnal(int s, void *fn, u64 flagi);	/* sigaction z pustą maską */
long sygnal_m(int s, void *fn, u64 flagi, u64 maska);
u64 maska(int jak, u64 m);			/* zwraca starą maskę */
u64 teraz(void);				/* ns, zegar monotoniczny */
void spij_ms(long ms);				/* odporne na przerwanie sygnałem */
long czekaj(long pid);				/* wait4; zwraca status albo -errno */
long czekaj_do(long pid, long ms);		/* jak wyżej z limitem; po limicie -ETIMEDOUT */
long uruchom_prog(const char *p, char *const *argv, char *const *env, char *wyj, int n);	/* fork+exec, zbiera wyjście, zwraca status */
int zapisz_stan(void *) __attribute__((returns_twice));	/* setjmp */
void wroc(void *, int) __attribute__((noreturn));		/* longjmp */
typedef u64 stan_t[24];
#define WYSZEDL(st) (((st) & 0x7f) == 0)
#define KOD(st) (((st) >> 8) & 255)
#define SYG(st) ((st) & 0x7f)
static inline void *mmap(void *a, size_t l, int p, int f, int fd, long o) { return (void *)sc(SYS_mmap, a, l, p, f, fd, o); }
#define ZLY_ADR(p) ((u64)(p) >= (u64)-4095L)
void *pamiec(size_t n);				/* prywatna, anonimowa; przerywa test, gdy brak */
void *wspolna(size_t n);			/* współdzielona z dziećmi */
static inline long open(const char *p, int f, int m) { return sc(SYS_openat, AT_FDCWD, p, f, m); }
#define close(f) sc(SYS_close, f)
#define read(f, b, n) sc(SYS_read, f, b, n)
#define write(f, b, n) sc(SYS_write, f, b, n)
#define getpid() sc(SYS_getpid)
#define kill(p, s) sc(SYS_kill, p, s)
long plik(const char *p, const void *dane, size_t n, int tryb);	/* tworzy plik z zawartością */
u64 wolna_pamiec(void);

/* ---- wątki ---- */
struct watek { volatile int tid; int p; void *stos; u64 tls[8]; int (*fn)(void *); void *arg; };
long watek_start(struct watek *w, int (*fn)(void *), void *arg);	/* tid albo -errno */
long watek_czekaj(struct watek *w, long ms);				/* 0 albo -ETIMEDOUT; zwalnia stos */
static inline u64 *tls(void) { u64 *t; __asm__("mrs %0, tpidr_el0" : "=r"(t)); return t; }
static inline long futex(volatile int *a, int op, u32 v, const struct timespec *ts, volatile int *b, u32 v3) { return sc(SYS_futex, a, op, v, ts, b, v3); }
enum { F_WAIT, F_WAKE, F_REQUEUE = 3, F_CMP_REQUEUE = 4, F_WAIT_BITSET = 9, F_WAKE_BITSET = 10, F_PRIV = 128, F_REAL = 256 };

/* ---- testy ---- */
extern int bledy;
void wynik(int ok, const char *nazwa, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#define SPR(nazwa, war, ...) wynik(!!(war), nazwa, __VA_ARGS__)
#define ROWNE(nazwa, jest, ma) ({ long _j = (long)(jest), _m = (long)(ma); wynik(_j == _m, nazwa, "jest %ld, powinno byc %ld", _j, _m); _j == _m; })
struct test { const char *nazwa; void (*fn)(void); int limit_ms; };	/* limit 0 = 5 s */
int uruchom(const char *grupa, const struct test *t, int n, int argc, char **argv);
#define TESTY(grupa, ...) int main(int argc, char **argv, char **envp) \
	{ static const struct test t[] = { __VA_ARGS__ }; return uruchom(grupa, t, ILE(t), argc, argv); }
int main(int argc, char **argv, char **envp);

/* Stan rejestrów do sprawdzania, czy przerwanie albo sygnał czegoś nie popsuły. */
struct rej { u64 x[29]; u64 nzcv; u64 v[64] __attribute__((aligned(16))); u64 fpcr, fpsr; };
void rej_petla(volatile int *flaga, const struct rej *we, struct rej *wy);	/* ładuje we, kręci się aż *flaga!=0, zapisuje wy */
void rej_losowe(struct rej *r, u64 ziarno);
const char *rej_porownaj(const struct rej *a, const struct rej *b);	/* NULL = równe, inaczej nazwa rejestru */
static inline u64 los(u64 *z) { u64 x = (*z += 0x9e3779b97f4a7c15UL); x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9UL; x = (x ^ (x >> 27)) * 0x94d049bb133111ebUL; return x ^ (x >> 31); }
