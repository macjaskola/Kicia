/* Łączy Dooma z Kicią. Gra rysuje obraz 320x200, a my powiększamy go na cały ekran przez /dev/fb0.
 * Klawisze przychodzą z /dev/input/event0: gra musi wiedzieć, kiedy klawisz został puszczony. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "doomgeneric.h"
/* Numery z interfejsu Linuksa (linux/fb.h, linux/kd.h, linux/input.h). */
struct fb_var_screeninfo { uint32_t xres, yres, reszta[38]; };
struct fb_fix_screeninfo { char id[16]; unsigned long smem_start; uint32_t smem_len, type, type_aux, visual; uint16_t krok[3]; uint32_t line_length; unsigned long mmio; uint32_t mmio_len, accel; uint16_t rez[3]; };
struct input_event { struct timeval time; uint16_t type, code; int32_t value; };
enum { FBIOGET_VSCREENINFO = 0x4600, FBIOGET_FSCREENINFO = 0x4602, KDSETMODE = 0x4B3A, KD_GRAPHICS = 1, EVIOCGRAB = 0x40044590, EV_KEY = 1, KEY_CNT = 256 };
enum { KEY_LEFTCTRL = 29, KEY_LEFTSHIFT = 42, KEY_Z = 44, KEY_RIGHTSHIFT = 54, KEY_LEFTALT = 56, KEY_SPACE = 57, KEY_F1 = 59, KEY_F10 = 68, KEY_F11 = 87, KEY_F12 = 88,
	KEY_KPENTER = 96, KEY_RIGHTCTRL = 97, KEY_RIGHTALT = 100, KEY_UP = 103, KEY_LEFT = 105, KEY_RIGHT = 106, KEY_DOWN = 108, KEY_PAUSE = 119 };
void I_AtExit(void (*fn)(void), int run_on_error);
extern int saveStringEnter;		/* gracz wpisuje nazwę zapisu */
extern int key_fire, key_use;		/* m_controls.c */

static uint32_t *obraz; static unsigned szer, wys, skok, k, lewy, gora;
static uint32_t pokazane[DOOMGENERIC_RESY][DOOMGENERIC_RESX];
static int klawisze = -1, terminal = -1;

static void blad(const char *co)
{
	if (errno == EACCES) { fputs("Dooma może uruchomić tylko administrator (root). Do niego wracasz poleceniem: exit\n", stderr); exit(1); }
	fprintf(stderr, "Doom nie może działać: %s (%s).\n", co, strerror(errno)); exit(1);
}
/* Przy wyjściu z menu gra tylko woła funkcje zgłoszone przez I_AtExit, od ostatniej do pierwszej. Tę zgłaszamy
 * najwcześniej, żeby skończyła program dopiero po zapisaniu ustawień. Grafikę i klawiaturę
 * jądro oddaje samo przy zamknięciu plików, także gdy gra się zepsuje. */
static void koniec(void) { exit(0); }

void DG_Init(void)
{
	struct fb_var_screeninfo v; struct fb_fix_screeninfo f; int fd;
	if ((fd = open("/dev/fb0", O_RDWR | O_CLOEXEC)) < 0) blad("nie ma ekranu");
	if (ioctl(fd, FBIOGET_VSCREENINFO, &v) || ioctl(fd, FBIOGET_FSCREENINFO, &f)) blad("nie znam rozmiaru ekranu");
	szer = v.xres; wys = v.yres; skok = f.line_length / 4;
	k = szer / DOOMGENERIC_RESX < wys / DOOMGENERIC_RESY ? szer / DOOMGENERIC_RESX : wys / DOOMGENERIC_RESY;
	if (!k) { errno = EINVAL; blad("za mały ekran"); }
	lewy = (szer - k * DOOMGENERIC_RESX) / 2; gora = (wys - k * DOOMGENERIC_RESY) / 2;
	obraz = mmap(0, f.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (obraz == MAP_FAILED) blad("nie mogę rysować po ekranie");
	close(fd);
	if ((klawisze = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0) blad("nie ma klawiatury");
	if ((terminal = open("/dev/tty", O_RDWR | O_CLOEXEC)) < 0 || ioctl(terminal, KDSETMODE, KD_GRAPHICS)) blad("grę trzeba uruchomić w oknie Kicii");
	if (ioctl(klawisze, EVIOCGRAB, 1)) blad("klawiatury używa inny program");
	for (unsigned y = 0; y < wys; y++) memset(obraz + y * skok, 0, szer * 4);
}
void DG_DrawFrame(void)
{
	static unsigned nr; static uint32_t linia[8192] __attribute__((aligned(64)));
	int wszystko = nr++ % 35 == 0;		/* raz na sekundę całość, bo konsola ratunkowa mogła zamazać obraz */
	for (int y = 0; y < DOOMGENERIC_RESY; y++) {
		uint32_t *z = DG_ScreenBuffer + y * DOOMGENERIC_RESX, *l = linia;
		if (!wszystko && !memcmp(z, pokazane[y], sizeof(pokazane[y]))) continue;
		memcpy(pokazane[y], z, sizeof(pokazane[y]));
		for (int x = 0; x < DOOMGENERIC_RESX; x++) for (unsigned i = 0; i < k; i++) *l++ = z[x];
		uint32_t *d = obraz + (gora + y * k) * skok + lewy;
		for (unsigned i = 0; i < k; i++, d += skok) memcpy(d, linia, DOOMGENERIC_RESX * k * 4);
	}
}
static uint64_t ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000ull + t.tv_nsec / 1000000; }
uint32_t DG_GetTicksMs(void) { static uint64_t start; if (!start) start = ms(); return ms() - start; }
void DG_SleepMs(uint32_t n) { struct timespec t = { n / 1000, n % 1000 * 1000000 }; nanosleep(&t, 0); }
void DG_SetWindowTitle(const char *t) { }

/* Numery klawiszy w Doomie (doomkeys.h, gdzie te same nazwy znaczą co innego). */
enum { D_PRAWO = 0xae, D_LEWO = 0xac, D_GORA = 0xad, D_DOL = 0xaf, D_OGIEN = 0x9d, D_SHIFT = 0xb6, D_ALT = 0xb8, D_F1 = 0xbb, D_F11 = 0xd7, D_F12 = 0xd8, D_PAUZA = 0xff };
static unsigned char na_doom(unsigned kod)
{
	static const char znaki[] = "\0\0331234567890-=\177\tqwertyuiop[]\r\0asdfghjkl;'`\0\\zxcvbnm,./\0*\0 ";
	switch (kod) {
	case KEY_UP: return D_GORA; case KEY_DOWN: return D_DOL; case KEY_LEFT: return D_LEWO; case KEY_RIGHT: return D_PRAWO;
	case KEY_LEFTCTRL: case KEY_RIGHTCTRL: return D_OGIEN;
	case KEY_Z: return saveStringEnter ? 'z' : D_OGIEN;	/* macOS zabiera Ctrl ze strzałkami, więc strzela też Z */
	case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT: return D_SHIFT;
	case KEY_LEFTALT: case KEY_RIGHTALT: return D_ALT;
	case KEY_KPENTER: return '\r'; case KEY_PAUSE: return D_PAUZA; case KEY_F11: return D_F11; case KEY_F12: return D_F12;
	}
	if (kod >= KEY_F1 && kod <= KEY_F10) return D_F1 + kod - KEY_F1;
	return kod < sizeof(znaki) - 1 ? znaki[kod] : 0;
}
int DG_GetKey(int *wcisniety, unsigned char *klawisz)
{
	static unsigned char trzymany[KEY_CNT];		/* co powiedzieliśmy grze przy wciśnięciu; puszczenie musi pasować */
	struct input_event e;
	while (read(klawisze, &e, sizeof(e)) == sizeof(e)) {
		if (e.type != EV_KEY || e.value > 1 || e.code >= KEY_CNT) continue;
		unsigned char d = e.value ? na_doom(e.code) : trzymany[e.code];
		trzymany[e.code] = e.value ? d : 0;
		if (!d) continue;
		*wcisniety = e.value; *klawisz = d;
		return 1;
	}
	return 0;
}
static const char pomoc[] =
	"\nDoom z 1993 roku, pierwszy odcinek (ten rozdawany za darmo).\n\n"
	"  strzałki        chodzenie i obracanie się\n"
	"  Z albo Ctrl     strzał (na Macu lepiej Z)\n"
	"  spacja          otwieranie drzwi, przyciski\n"
	"  Shift           bieganie\n"
	"  Option          ze strzałkami: chodzenie bokiem\n"
	"  1-7             wybór broni\n"
	"  Tab             mapa\n"
	"  Esc             menu: nowa gra, zapis, wczytanie, wyjście\n\n"
	"  Zapisane gry zostają na pendrivie.\n\n";
int main(int argc, char **argv)
{
	static char *a[64]; int n = 0; const char *dom = getenv("HOME"); char kat[512];
	if (argc > 1 && !strcmp(argv[1], "-h")) { fputs(pomoc, stdout); return 0; }
	if (access("/dev/fb0", R_OK | W_OK)) blad("nie ma ekranu");
	snprintf(kat, sizeof(kat), "%s/.doom", dom ? dom : "/root");
	if (!mkdir(kat, 0755)) {		/* pierwsze uruchomienie */
		fputs(pomoc, stdout); fputs("Enter zaczyna grę. Tę listę pokaże później: doom -h\n", stdout); fflush(stdout);
		int c; while ((c = getchar()) != '\n' && c != EOF) ;
	}
	if (chdir(kat)) { perror(kat); return 1; }		/* tu gra trzyma ustawienia i zapisy */
	freopen("/tmp/doom.txt", "w", stdout);
	a[n++] = "doom"; a[n++] = "-iwad"; a[n++] = "/usr/share/doom1.wad"; a[n++] = "-nogui";
	a[n++] = "-config"; a[n++] = "ustawienia.cfg"; a[n++] = "-extraconfig"; a[n++] = "ustawienia2.cfg";
	key_fire = D_OGIEN; key_use = ' ';	/* zwykłe klawisze, bo tylko takie umie zapisać w ustawieniach */
	for (int i = 1; i < argc && n < 62; i++) a[n++] = argv[i];
	I_AtExit(koniec, 0);
	doomgeneric_Create(n, a);
	for (;;) doomgeneric_Tick();
}
