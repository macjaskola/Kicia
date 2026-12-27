/* Kicia - program, który celowo robi złe rzeczy. Używa go polecenie "zepsuj". */
#include "mini.h"
#define JADRO 0xffffff8040200000UL	/* tu leży kod jądra */

static __attribute__((noinline)) u64 glebiej(volatile u64 n)
{ volatile char b[4096]; b[0] = n; return glebiej(n + 1) + b[0]; }

static void zwolnij_wszystko(void)	/* rozmnaża się bez końca */
{ for (;;) if (fork() < 0) spij_ms(5); }

int main(int argc, char **argv, char **envp)
{
	const char *co = argc > 1 ? argv[1] : "";
	if (!strcmp(co, "zapis")) *(volatile u64 *)JADRO = 0;
	else if (!strcmp(co, "odczyt")) printf("%lx\n", *(volatile u64 *)JADRO);
	else if (!strcmp(co, "skok")) ((void (*)(void))JADRO)();
	else if (!strcmp(co, "przerwania")) __asm__ volatile("msr daifset, #15");
	else if (!strcmp(co, "stos")) glebiej(0);
	else if (!strcmp(co, "syscall")) {
		/* prosi jądro, żeby samo zapisało coś w swojej pamięci */
		long r = sc(SYS_getrandom, JADRO, 64, 0);
		exit(r == -14 ? 42 : 1);
	} else if (!strcmp(co, "pamiec")) {
		for (;;) { char *p = mmap(NULL, 16 << 20, 3, 0x22, -1, 0); if (ZLY_ADR(p)) { spij_ms(1); continue; } for (long i = 0; i < 16 << 20; i += 4096) p[i] = 1; }
	} else if (!strcmp(co, "mnozenie")) {
		long p = fork();
		if (!p) { sc(SYS_setpgid, 0, 0); zwolnij_wszystko(); }
		spij_ms(1500);
		struct sysinfo si; sc(SYS_sysinfo, &si);
		printf("%d\n", si.procs);
		for (int i = 0; i < 50; i++) { kill(-p, 9); spij_ms(20); }
		while (sc(SYS_wait4, -1, 0, 1, 0) > 0) ;
	} else { printf("psuj zapis|odczyt|skok|przerwania|stos|syscall|pamiec|mnozenie\n"); return 2; }
	return 0;
}
