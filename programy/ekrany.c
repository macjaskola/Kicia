/* Kicia - pilnuje ekranów 2-4. Wiersz poleceń na ekranie włącza dopiero, gdy ktoś go pierwszy raz
 * pokaże, żeby nieużywane ekrany nie zajmowały pamięci. */
#include "mini.h"
#define VT_WAITEVENT 0x560E
#define VT_GETSTATE 0x5603
#define ILE_EKR 4

static void pilnuj(int n)	/* wiersz poleceń na jednym ekranie; po zakończeniu włącza nowy */
{
	char t[16]; snprintf(t, sizeof(t), "/dev/tty%d", n);
	for (;;) {
		long p = fork();
		if (!p) {
			char *argv[] = { "sh", NULL };
			sc(SYS_setsid);
			for (int i = 0; i < 3; i++) close(i);
			if (open(t, O_RDWR, 0) != 0) exit(1);
			sc(SYS_dup3, 0, 1, 0); sc(SYS_dup3, 0, 2, 0);
			exit(sc(SYS_execve, "/bin/sh", argv, srodowisko) ? 127 : 0);
		}
		u64 start = teraz();
		if (p < 0 || czekaj(p) < 0 || teraz() - start < 1000000000UL) spij_ms(1000);	/* brak pamięci: nie próbujemy bez przerwy */
	}
}
int main(int argc, char **argv, char **envp)
{
	int ma[ILE_EKR + 1] = { 0, 1 };		/* ekran 1 obsługuje /init */
	long f = open("/dev/tty0", O_RDWR | 0400, 0);	/* O_NOCTTY */
	if (f < 0) return 1;
	for (;;) {
		u32 e[7] = { 1 };
		if (sc(SYS_ioctl, f, VT_WAITEVENT, e) < 0) { spij_ms(1000); continue; }
		u32 n = e[2];
		if (n > ILE_EKR || ma[n]) continue;
		long p = fork();
		if (!p) { close(f); pilnuj(n); }
		if (p > 0) ma[n] = 1;
	}
}
