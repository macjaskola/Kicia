/* mini - część wykonywalna biblioteki z mini.h. */
#include "mini.h"

__asm__(".text\n.globl _start\n_start:\n"
	"	mov x29, xzr\n	mov x30, xzr\n	mov x0, sp\n	and x1, x0, #~15\n	mov sp, x1\n	b mini_start\n"
	/* klonuj(fl, stos, ptid, tls, ctid, fn, arg) */
	".globl klonuj\nklonuj:\n	and x1, x1, #~15\n	stp x5, x6, [x1, #-16]!\n	mov x8, #220\n	svc #0\n	cbz x0, 1f\n	ret\n"
	"1:	mov x29, xzr\n	mov x30, xzr\n	ldp x1, x0, [sp], #16\n	blr x1\n	mov x8, #93\n	svc #0\n	brk #1\n"
	/* vfork: nie dotyka stosu, bo dziecko dzieli go z rodzicem */
	".globl vfork_\nvfork_:\n	mov x0, #0x4111\n	mov x1, #0\n	mov x8, #220\n	svc #0\n	ret\n"
	".globl zapisz_stan\nzapisz_stan:\n	stp x19, x20, [x0]\n	stp x21, x22, [x0, #16]\n	stp x23, x24, [x0, #32]\n	stp x25, x26, [x0, #48]\n"
	"	stp x27, x28, [x0, #64]\n	mov x1, sp\n	stp x29, x30, [x0, #80]\n	str x1, [x0, #96]\n	stp d8, d9, [x0, #104]\n	stp d10, d11, [x0, #120]\n"
	"	stp d12, d13, [x0, #136]\n	stp d14, d15, [x0, #152]\n	mov w0, #0\n	ret\n"
	".globl wroc\nwroc:\n	ldp x19, x20, [x0]\n	ldp x21, x22, [x0, #16]\n	ldp x23, x24, [x0, #32]\n	ldp x25, x26, [x0, #48]\n"
	"	ldp x27, x28, [x0, #64]\n	ldp x29, x30, [x0, #80]\n	ldr x2, [x0, #96]\n	mov sp, x2\n	ldp d8, d9, [x0, #104]\n	ldp d10, d11, [x0, #120]\n"
	"	ldp d12, d13, [x0, #136]\n	ldp d14, d15, [x0, #152]\n	mov w0, w1\n	ret\n");

char **srodowisko; u64 *auxv; u64 stos_startowy;
int emulacja(void) { for (char **e = srodowisko; *e; e++) if (!strcmp(*e, "EMULACJA=1")) return 1; return 0; }
__attribute__((used, noreturn)) void mini_start(u64 *sp)
{
	int argc = sp[0]; char **argv = (char **)(sp + 1);
	stos_startowy = (u64)sp; srodowisko = argv + argc + 1;
	char **e = srodowisko; while (*e) e++;
	auxv = (u64 *)(e + 1);
	exit(main(argc, argv, srodowisko));
}
u64 aux(u64 typ) { for (u64 *a = auxv; a[0]; a += 2) if (a[0] == typ) return a[1]; return ~0UL; }

/* ---- pamięć i napisy (bez wbudowanych zamienników, żeby się nie zapętlić) ---- */
void *memcpy(void *d, const void *s, size_t n)
{
	u8 *a = d; const u8 *b = s;
	for (; n >= 8; n -= 8, a += 8, b += 8) { u64 v; __asm__ volatile("ldr %0, [%1]\n str %0, [%2]" : "=&r"(v) : "r"(b), "r"(a) : "memory"); }
	while (n--) { *a++ = *b++; BAR(); }
	return d;
}
void *memmove(void *d, const void *s, size_t n)
{
	u8 *a = d; const u8 *b = s;
	if (a < b) for (size_t i = 0; i < n; i++) { a[i] = b[i]; BAR(); }
	else while (n--) { a[n] = b[n]; BAR(); }
	return d;
}
void *memset(void *d, int c, size_t n)
{
	u8 *a = d; u64 w = (u8)c * 0x0101010101010101UL;
	for (; n >= 8; n -= 8, a += 8) __asm__ volatile("str %0, [%1]" : : "r"(w), "r"(a) : "memory");
	while (n--) { *a++ = c; BAR(); }
	return d;
}
int memcmp(const void *a, const void *b, size_t n) { const u8 *x = a, *y = b; for (; n; n--, x++, y++) if (*x != *y) return *x - *y; return 0; }
size_t strlen(const char *s) { size_t n = 0; while (s[n]) { n++; BAR(); } return n; }
int strcmp(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return (u8)*a - (u8)*b; }
int strncmp(const char *a, const char *b, size_t n) { while (n && *a && *a == *b) a++, b++, n--; return n ? (u8)*a - (u8)*b : 0; }
char *strchr(const char *s, int c) { for (;; s++) { if (*s == (char)c) return (char *)s; if (!*s) return NULL; } }
char *strstr(const char *h, const char *n) { size_t l = strlen(n); for (; *h; h++) if (!strncmp(h, n, l)) return (char *)h; return l ? NULL : (char *)h; }
char *strcpy(char *d, const char *s) { memcpy(d, s, strlen(s) + 1); return d; }
long atol(const char *s) { long v = 0; int m = *s == '-'; if (m) s++; while (*s >= '0' && *s <= '9') v = v * 10 + *s++ - '0'; return m ? -v : v; }

int vsnprintf(char *b, size_t max, const char *f, va_list ap)
{
	size_t o = 0;
#define WY(c) do { char _c = (c); if (o + 1 < max) b[o] = _c; o++; } while (0)
	for (; *f; f++) {
		if (*f != '%') { WY(*f); continue; }
		int lewo = 0, zero = 0, szer = 0, prec = -1, dl = 0; char t[32]; const char *s; int n;
		for (f++; *f == '-' || *f == '0'; f++) { if (*f == '-') lewo = 1; else zero = 1; }
		while (*f >= '0' && *f <= '9') szer = szer * 10 + *f++ - '0';
		if (*f == '.') { f++; prec = 0; if (*f == '*') { prec = va_arg(ap, int); f++; } else while (*f >= '0' && *f <= '9') prec = prec * 10 + *f++ - '0'; }
		while (*f == 'l' || *f == 'z') { dl = 1; f++; }
		if (*f == '%') { WY('%'); continue; }
		if (*f == 's') { s = va_arg(ap, char *); if (!s) s = "(null)"; for (n = 0; (prec < 0 || n < prec) && s[n]; ) n++; zero = 0; }
		else if (*f == 'c') { t[0] = va_arg(ap, int); s = t; n = 1; zero = 0; }
		else {
			u64 v; int baza = *f == 'x' || *f == 'p' ? 16 : *f == 'o' ? 8 : 10, minus = 0; char *e = t + 32;
			if (*f == 'p') dl = 1;
			if (*f == 'd') { s64 x = dl ? va_arg(ap, s64) : va_arg(ap, s32); minus = x < 0; v = minus ? -(u64)x : (u64)x; }
			else v = dl ? va_arg(ap, u64) : va_arg(ap, u32);
			n = 0; do { *--e = "0123456789abcdef"[v % baza]; v /= baza; n++; } while (v);
			if (minus) { if (zero && !lewo) { WY('-'); szer--; } else { *--e = '-'; n++; } }
			s = e;
		}
		for (int i = n; !lewo && i < szer; i++) WY(zero ? '0' : ' ');
		for (int i = 0; i < n; i++) WY(s[i]);
		for (int i = n; lewo && i < szer; i++) WY(' ');
	}
	if (max) b[o < max ? o : max - 1] = 0;
	return o;
}
int snprintf(char *b, size_t n, const char *f, ...) { va_list ap; va_start(ap, f); int r = vsnprintf(b, n, f, ap); va_end(ap); return r; }
void printf(const char *f, ...)
{
	char b[700]; va_list ap; va_start(ap, f); int n = vsnprintf(b, sizeof(b), f, ap); va_end(ap);
	write(1, b, n < (int)sizeof(b) ? n : (int)sizeof(b) - 1);
}

/* ---- procesy ---- */
void exit(int k) { sc(SYS_exit_group, k); __builtin_trap(); }
long fork(void) { return sc(SYS_clone, SIGCHLD); }
long sygnal_m(int s, void *fn, u64 fl, u64 m) { struct ksigaction a = { fn, fl, NULL, m }; return sc(SYS_rt_sigaction, s, &a, NULL, 8); }
long sygnal(int s, void *fn, u64 fl) { return sygnal_m(s, fn, fl, 0); }
u64 maska(int jak, u64 m) { u64 o = 0; sc(SYS_rt_sigprocmask, jak, &m, &o, 8); return o; }
u64 teraz(void) { struct timespec t; sc(SYS_clock_gettime, 1, &t); return t.s * 1000000000UL + t.ns; }
void spij_ms(long ms) { struct timespec t = { ms / 1000, ms % 1000 * 1000000 }; while (sc(SYS_nanosleep, &t, &t) == -EINTR) ; }
long czekaj(long pid) { int st = 0; long r; while ((r = sc(SYS_wait4, pid, &st, 0, 0)) == -EINTR) { } return r < 0 ? r : st; }
long czekaj_do(long pid, long ms)
{
	u64 kon = teraz() + ms * 1000000UL; int st = 0;
	for (int i = 0;; i++) {
		long r = sc(SYS_wait4, pid, &st, WNOHANG, 0);
		if (r > 0) return st;
		if (r < 0) return r;
		if (teraz() > kon) return -ETIMEDOUT;
		struct timespec t = { 0, i < 20 ? 300000 : 3000000 }; sc(SYS_nanosleep, &t, 0);
	}
}
long uruchom_prog(const char *p, char *const *argv, char *const *env, char *wyj, int n)
{
	int f[2]; if (sc(SYS_pipe2, f, 0) < 0) return -EMFILE;
	long pid = fork();
	if (!pid) { sc(SYS_dup3, f[1], 1, 0); close(f[0]); close(f[1]); exit(sc(SYS_execve, p, argv, env ? env : srodowisko) == 0 ? 0 : 127); }
	close(f[1]);
	int o = 0; long r; while (o < n - 1 && (r = read(f[0], wyj + o, n - 1 - o)) > 0) o += r;
	wyj[o] = 0; close(f[0]);
	return czekaj(pid);
}
void *pamiec(size_t n)
{ void *p = mmap(0, n, RW, MAP_PRIVATE | MAP_ANON, -1, 0); if (ZLY_ADR(p)) { wynik(0, "przydzial_pamieci", "mmap %lu: %ld", n, (long)p); exit(1); } return p; }
void *wspolna(size_t n)
{ void *p = mmap(0, n, RW, MAP_SHARED | MAP_ANON, -1, 0); if (ZLY_ADR(p)) { wynik(0, "pamiec_wspolna", "mmap %lu: %ld", n, (long)p); exit(1); } return p; }
long plik(const char *p, const void *d, size_t n, int tryb)
{
	long f = open(p, O_WRONLY | O_CREAT | O_TRUNC, tryb); if (f < 0) return f;
	long r = write(f, d, n); sc(SYS_fchmod, f, tryb); close(f); return r == (long)n ? 0 : r < 0 ? r : -EIO;
}
u64 wolna_pamiec(void) { struct sysinfo s; sc(SYS_sysinfo, &s); return s.free * s.unit; }

/* ---- wątki ---- */
#define STOS_W 65536
static int watek_wejscie(void *a) { struct watek *w = a; return w->fn(w->arg); }
long watek_start(struct watek *w, int (*fn)(void *), void *arg)
{
	w->stos = mmap(0, STOS_W, RW, MAP_PRIVATE | MAP_ANON, -1, 0); if (ZLY_ADR(w->stos)) return (long)w->stos;
	w->fn = fn; w->arg = arg; w->tid = -1; w->tls[0] = (u64)w;
	long r = klonuj(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID,
		(char *)w->stos + STOS_W, (int *)&w->tid, w->tls, (int *)&w->tid, watek_wejscie, w);
	if (r < 0) sc(SYS_munmap, w->stos, STOS_W);
	return r;
}
long watek_czekaj(struct watek *w, long ms)
{
	u64 kon = teraz() + ms * 1000000UL; int t;
	while ((t = w->tid)) {
		if (teraz() > kon) return -ETIMEDOUT;
		struct timespec ts = { 0, 20000000 }; futex(&w->tid, F_WAIT, t, &ts, 0, 0);
	}
	sc(SYS_munmap, w->stos, STOS_W); return 0;
}

/* ---- testy ---- */
int bledy;
void wynik(int ok, const char *nazwa, const char *f, ...)
{
	if (ok) { printf("OK  %s\n", nazwa); return; }
	char b[400]; va_list ap; va_start(ap, f); vsnprintf(b, sizeof(b), f, ap); va_end(ap);
	bledy++; printf("ZLE %s: %s\n", nazwa, b);
}
/* Każdy test działa w osobnym procesie, więc jego awaria nie zatrzymuje reszty. */
int uruchom(const char *grupa, const struct test *t, int n, int argc, char **argv)
{
	int zle = 0, ile = 0;
	for (int i = 0; i < n; i++) {
		if (argc > 1) { int jest = 0; for (int k = 1; k < argc; k++) if (!strcmp(argv[k], t[i].nazwa)) jest = 1; if (!jest) continue; }
		ile++;
		long pid = fork();
		if (pid < 0) { printf("ZLE %s: fork zwrocil %ld\n", t[i].nazwa, pid); zle++; continue; }
		if (!pid) { sc(SYS_setpgid, 0, 0); t[i].fn(); exit(bledy > 200 ? 200 : bledy); }
		sc(SYS_setpgid, pid, pid);
		int lim = t[i].limit_ms ? t[i].limit_ms : 5000; long st = czekaj_do(pid, lim);
		if (st == -ETIMEDOUT) { printf("ZLE %s: nie skonczyl sie w %d ms\n", t[i].nazwa, lim); zle++; kill(-pid, SIGKILL); kill(pid, SIGKILL); czekaj_do(pid, 2000); }
		else if (st < 0) { printf("ZLE %s: wait4 zwrocil %ld\n", t[i].nazwa, st); zle++; }
		else if (SYG(st)) { printf("ZLE %s: test zginal od sygnalu %ld\n", t[i].nazwa, SYG(st)); zle++; }
		else zle += KOD(st);
		kill(-pid, SIGKILL);	/* sprząta po teście */
	}
	printf("KONIEC %s: testow %d, bledow %d\n", grupa, ile, zle);
	return zle ? 1 : 0;
}

/* ---- rejestry ---- */
__asm__(".globl rej_petla\nrej_petla:\n"	/* x0=flaga, x1=we, x2=wy */
	"	stp x29, x30, [sp, #-176]!\n	stp x19, x20, [sp, #16]\n	stp x21, x22, [sp, #32]\n	stp x23, x24, [sp, #48]\n	stp x25, x26, [sp, #64]\n	stp x27, x28, [sp, #80]\n"
	"	stp d8, d9, [sp, #96]\n	stp d10, d11, [sp, #112]\n	stp d12, d13, [sp, #128]\n	stp d14, d15, [sp, #144]\n	str x2, [sp, #160]\n"
	"	mov x29, x0\n	mov x30, x1\n"
	"	ldr x0, [x30, #232]\n	msr nzcv, x0\n	ldr x0, [x30, #752]\n	msr fpcr, x0\n	ldr x0, [x30, #760]\n	msr fpsr, x0\n	add x0, x30, #240\n"
	"	ldp q0, q1, [x0]\n	ldp q2, q3, [x0, #32]\n	ldp q4, q5, [x0, #64]\n	ldp q6, q7, [x0, #96]\n	ldp q8, q9, [x0, #128]\n	ldp q10, q11, [x0, #160]\n	ldp q12, q13, [x0, #192]\n	ldp q14, q15, [x0, #224]\n"
	"	ldp q16, q17, [x0, #256]\n	ldp q18, q19, [x0, #288]\n	ldp q20, q21, [x0, #320]\n	ldp q22, q23, [x0, #352]\n	ldp q24, q25, [x0, #384]\n	ldp q26, q27, [x0, #416]\n	ldp q28, q29, [x0, #448]\n	ldp q30, q31, [x0, #480]\n"
	"	ldp x0, x1, [x30]\n	ldp x2, x3, [x30, #16]\n	ldp x4, x5, [x30, #32]\n	ldp x6, x7, [x30, #48]\n	ldp x8, x9, [x30, #64]\n	ldp x10, x11, [x30, #80]\n	ldp x12, x13, [x30, #96]\n	ldp x14, x15, [x30, #112]\n"
	"	ldp x16, x17, [x30, #128]\n	ldp x18, x19, [x30, #144]\n	ldp x20, x21, [x30, #160]\n	ldp x22, x23, [x30, #176]\n	ldp x24, x25, [x30, #192]\n	ldp x26, x27, [x30, #208]\n	ldr x28, [x30, #224]\n"
	"1:	ldr w30, [x29]\n	cbz w30, 1b\n"
	"	ldr x30, [sp, #160]\n"
	"	stp x0, x1, [x30]\n	stp x2, x3, [x30, #16]\n	stp x4, x5, [x30, #32]\n	stp x6, x7, [x30, #48]\n	stp x8, x9, [x30, #64]\n	stp x10, x11, [x30, #80]\n	stp x12, x13, [x30, #96]\n	stp x14, x15, [x30, #112]\n"
	"	stp x16, x17, [x30, #128]\n	stp x18, x19, [x30, #144]\n	stp x20, x21, [x30, #160]\n	stp x22, x23, [x30, #176]\n	stp x24, x25, [x30, #192]\n	stp x26, x27, [x30, #208]\n	str x28, [x30, #224]\n"
	"	mrs x0, nzcv\n	str x0, [x30, #232]\n	mrs x0, fpcr\n	str x0, [x30, #752]\n	mrs x0, fpsr\n	str x0, [x30, #760]\n	add x0, x30, #240\n"
	"	stp q0, q1, [x0]\n	stp q2, q3, [x0, #32]\n	stp q4, q5, [x0, #64]\n	stp q6, q7, [x0, #96]\n	stp q8, q9, [x0, #128]\n	stp q10, q11, [x0, #160]\n	stp q12, q13, [x0, #192]\n	stp q14, q15, [x0, #224]\n"
	"	stp q16, q17, [x0, #256]\n	stp q18, q19, [x0, #288]\n	stp q20, q21, [x0, #320]\n	stp q22, q23, [x0, #352]\n	stp q24, q25, [x0, #384]\n	stp q26, q27, [x0, #416]\n	stp q28, q29, [x0, #448]\n	stp q30, q31, [x0, #480]\n"
	"	msr fpcr, xzr\n	ldp d8, d9, [sp, #96]\n	ldp d10, d11, [sp, #112]\n	ldp d12, d13, [sp, #128]\n	ldp d14, d15, [sp, #144]\n"
	"	ldp x19, x20, [sp, #16]\n	ldp x21, x22, [sp, #32]\n	ldp x23, x24, [sp, #48]\n	ldp x25, x26, [sp, #64]\n	ldp x27, x28, [sp, #80]\n	ldp x29, x30, [sp], #176\n	ret\n");
_Static_assert(__builtin_offsetof(struct rej, nzcv) == 232 && __builtin_offsetof(struct rej, v) == 240 && __builtin_offsetof(struct rej, fpcr) == 752, "rej");
void rej_losowe(struct rej *r, u64 z)
{
	u64 *p = (u64 *)r; for (int i = 0; i < (int)(sizeof(*r) / 8); i++) p[i] = los(&z);
	r->nzcv &= 0xf0000000; r->fpcr = (los(&z) & 3) << 22; r->fpsr = los(&z) & 0x1f;	/* tryb zaokrąglania; flagi wyjątków */
}
const char *rej_porownaj(const struct rej *a, const struct rej *b)
{
	static char n[8];
	for (int i = 0; i < 29; i++) if (a->x[i] != b->x[i]) { snprintf(n, 8, "x%d", i); return n; }
	for (int i = 0; i < 64; i++) if (a->v[i] != b->v[i]) { snprintf(n, 8, "v%d", i / 2); return n; }
	return a->nzcv != b->nzcv ? "nzcv" : a->fpcr != b->fpcr ? "fpcr" : a->fpsr != b->fpsr ? "fpsr" : NULL;
}
