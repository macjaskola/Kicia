/* pisz - prosty edytor tekstu na cały ekran: pisz plik
 *
 * Tekst leży w jednym buforze z luką w miejscu ostatniej zmiany. Bajty zostają dokładnie takie,
 * jakie były w pliku; UTF-8 rozpoznajemy tylko przy chodzeniu kursorem i rysowaniu. */
#include "mini.h"

#define ZLY 0xffffffffu			/* bajt, który nie jest częścią poprawnego znaku */
#define MAKS_PLIK (64UL << 20)
#define SCIEZKA 4096

/* ---- terminal ---- */
struct termios { u32 iflag, oflag, cflag, lflag; u8 line, cc[19]; };
enum { TCGETS = 0x5401, TCSETSW = 0x5403, TIOCGWINSZ = 0x5413 };
static struct termios stare;
static int wiersze = 24, kolumny = 80;
static volatile int nowy_rozmiar, wznowiony;

/* ---- tekst ---- */
static char *B;				/* bufor; luka to [gs, ge) */
static size_t cap, gs, ge;
static size_t kursor;
static long linia, linii;		/* numer linii kursora (od 0) i liczba znaków nowej linii */
static int crlf;			/* plik z Windows: Enter wstawia \r\n */

/* ---- cofanie: stos zmian i osobny stos usuniętych bajtów ---- */
struct zmiana { size_t poz, wst, us, kursor; u64 stan; int rodzaj; };
static struct zmiana *zm; static size_t zm_cap, zm_n;
static char *us; static size_t us_cap, us_n;
static u64 stan, zapisany, licznik;	/* różne = są niezapisane zmiany */
enum { INNA, PISANIE, KASOWANIE };

/* ---- widok ---- */
static const char *nazwa;
static char cel[SCIEZKA];		/* nazwa do zapisu, może się zmienić przez Ctrl+O */
static int jest_na_dysku;
static long gora;			/* pierwsza widoczna linia */
static size_t lewo, chce_kol = (size_t)-1;
static size_t zazn_od, zazn_do;		/* znaleziony fragment */
static char komunikat[400];
static const char *pytanie; static char *odpowiedz;
static char szukane[256];

/* ================= wyjście ================= */
static char wyj[65536]; static size_t wyj_n;
static void wyslij(const char *p, size_t n)
{
	while (n) {
		long r = write(1, p, n);
		if (r == -EINTR) continue;
		if (r <= 0) return;
		p += r; n -= r;
	}
}
static void oproznij(void) { wyslij(wyj, wyj_n); wyj_n = 0; }
static void wy(const char *p, size_t n)
{
	if (wyj_n + n > sizeof(wyj)) oproznij();
	if (n > sizeof(wyj)) { wyslij(p, n); return; }
	memcpy(wyj + wyj_n, p, n); wyj_n += n;
}
static void ws(const char *s) { wy(s, strlen(s)); }
static void idz(int w, int k) { char t[24]; wy(t, snprintf(t, sizeof(t), "\033[%d;%dH", w, k)); }

static void surowy(void)
{
	struct termios t = stare;
	t.iflag &= ~(02u | 020 | 040 | 0100 | 0200 | 0400 | 02000);	/* bez przeróbek i bez Ctrl+S/Q */
	t.oflag &= ~1u;
	t.lflag &= ~(01u | 02 | 010 | 0100000);				/* bez sygnałów z klawiszy, linii i echa */
	t.cc[5] = 0; t.cc[6] = 1;
	sc(SYS_ioctl, 0, TCSETSW, &t);
	ws("\033[?1049h\033[0m\033[?7l\033[2J"); oproznij();
}
static void przywroc(void)
{
	static const char k[] = "\033[0m\033[2J\033[H\033[?7h\033[?25h\033[?1049l";
	wyslij(k, sizeof(k) - 1);
	sc(SYS_ioctl, 0, TCSETSW, &stare);
}
static void zakoncz(int s) { przywroc(); exit(128 + s); }
static void na_winch(int s) { nowy_rozmiar = 1; }
static void na_cont(int s) { wznowiony = 1; }
static void rozmiar(void)
{
	struct { u16 w, k, x, y; } r = { 0 };
	sc(SYS_ioctl, 1, TIOCGWINSZ, &r);
	wiersze = r.w ? r.w : 24; kolumny = r.k ? r.k : 80;
	if (wiersze < 3) wiersze = 3;
	if (kolumny < 20) kolumny = 20;
}

/* ================= pamięć i tekst ================= */
/* Powiększa obszar z mmap. 0 = brak pamięci, stary obszar zostaje bez zmian. */
static int rosnij(void **p, size_t *pojemnosc, size_t potrzeba)
{
	if (potrzeba <= *pojemnosc) return 1;
	for (int proba = 0; proba < 2; proba++) {
		size_t n = proba ? potrzeba : potrzeba + *pojemnosc / 2 + 65536;
		n = (n + PG - 1) & ~(PG - 1);
		void *q = *p ? (void *)sc(SYS_mremap, *p, *pojemnosc, n, 1) : mmap(0, n, RW, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (!ZLY_ADR(q)) { *p = q; *pojemnosc = n; return 1; }
	}
	return 0;
}
static size_t dlugosc(void) { return cap - (ge - gs); }
static inline u8 bajt(size_t i) { return B[i < gs ? i : i + (ge - gs)]; }
static int miejsce(size_t n)
{
	if (ge - gs >= n) return 1;
	size_t stara = cap, ogon = cap - ge;
	if (!rosnij((void **)&B, &cap, dlugosc() + n)) return 0;
	memmove(B + cap - ogon, B + stara - ogon, ogon);
	ge = cap - ogon;
	return 1;
}
static void przesun_luke(size_t p)
{
	if (p < gs) { size_t n = gs - p; memmove(B + ge - n, B + p, n); ge -= n; gs = p; }
	else if (p > gs) { size_t n = p - gs; memmove(B + gs, B + ge, n); ge += n; gs = p; }
}
/* Długość znaku od pozycji p i jego numer. \r\n liczy się jako jeden znak nowej linii. */
static int znak(size_t p, u32 *cp)
{
	size_t n = dlugosc(); u32 c = bajt(p), min; int ile;
	if (c < 0x80) {
		if (c == '\r' && p + 1 < n && bajt(p + 1) == '\n') { *cp = '\n'; return 2; }
		*cp = c; return 1;
	}
	if (c >= 0xc2 && c < 0xe0) ile = 2, c &= 0x1f, min = 0x80;
	else if ((c & 0xf0) == 0xe0) ile = 3, c &= 0x0f, min = 0x800;
	else if (c >= 0xf0 && c < 0xf5) ile = 4, c &= 7, min = 0x10000;
	else goto zly;
	if (p + ile > n) goto zly;
	for (int i = 1; i < ile; i++) {
		u8 d = bajt(p + i);
		if ((d & 0xc0) != 0x80) goto zly;
		c = c << 6 | (d & 0x3f);
	}
	if (c < min || c > 0x10ffff || (c >= 0xd800 && c < 0xe000)) goto zly;
	*cp = c; return ile;
zly:
	*cp = ZLY; return 1;
}
static size_t wstecz(size_t p)		/* początek znaku przed p */
{
	u32 cp;
	if (!p) return 0;
	if (bajt(p - 1) == '\n') return p >= 2 && bajt(p - 2) == '\r' ? p - 2 : p - 1;
	for (size_t k = 2; k <= 4 && k <= p; k++)
		if ((bajt(p - k) & 0xc0) != 0x80) return znak(p - k, &cp) == k ? p - k : p - 1;
	return p - 1;
}
static size_t poczatek(size_t p) { while (p && bajt(p - 1) != '\n') p--; return p; }
static size_t koniec(size_t p)		/* miejsce przed znakiem nowej linii */
{
	size_t n = dlugosc();
	while (p < n && bajt(p) != '\n') p++;
	if (p < n && p && bajt(p - 1) == '\r') p--;
	return p;
}
static size_t nastepna(size_t p)	/* początek następnej linii albo koniec tekstu */
{
	size_t n = dlugosc();
	while (p < n && bajt(p) != '\n') p++;
	return p < n ? p + 1 : n;
}
static void skocz(size_t p)
{
	while (kursor < p) linia += bajt(kursor++) == '\n';
	while (kursor > p) linia -= bajt(--kursor) == '\n';
}
/* Jedyne miejsce, w którym tekst się zmienia. Wcześniej trzeba zapewnić miejsce(n). */
static void zamien(size_t p, size_t usun, const char *s, size_t n)
{
	skocz(p); przesun_luke(p);
	for (size_t i = 0; i < usun; i++) linii -= B[ge + i] == '\n';
	ge += usun;
	memcpy(B + gs, s, n); gs += n;
	for (size_t i = 0; i < n; i++) linii += s[i] == '\n';
	skocz(p + n);
}
static void zapomnij_stare(void)	/* żeby cofanie nie rosło bez końca */
{
	size_t ile = zm_n / 2 + 1, bajty = 0;
	for (size_t i = 0; i < ile; i++) bajty += zm[i].us;
	memmove(zm, zm + ile, (zm_n - ile) * sizeof(*zm)); zm_n -= ile;
	memmove(us, us + bajty, us_n - bajty); us_n -= bajty;
}
static void brak_pamieci(void) { snprintf(komunikat, sizeof(komunikat), "Brak pamięci. Tekst jest cały, można go zapisać (Ctrl+S)."); }
/* Wpis dla cofania, robiony przed zmianą. Kolejne litery i kasowania łączą się w jedno cofnięcie. */
static void zapamietaj(size_t p, size_t usun, const char *s, size_t n, int rodzaj)
{
	while (zm_n > 1 && (zm_n >= 100000 || us_n + usun > (32UL << 20))) zapomnij_stare();
	struct zmiana *o = zm_n ? &zm[zm_n - 1] : 0;
	int dopisz = o && rodzaj && o->rodzaj == rodzaj && stan != zapisany &&
		(rodzaj == PISANIE ? p == o->poz + o->wst && !(n == 1 && (*s == ' ' || *s == '\n' || *s == '\t'))
				   : !o->wst && (p + usun == o->poz || p == o->poz));
	void *a = zm, *b = us; size_t ac = zm_cap, bc = us_cap;
	int ok = rosnij(&a, &ac, (zm_n + 1) * sizeof(*zm));
	zm = a; zm_cap = ac;
	if (ok) ok = rosnij(&b, &bc, us_n + usun + 1);
	us = b; us_cap = bc;
	if (!ok) { zm_n = us_n = 0; return; }	/* bez pamięci na cofanie zmiana i tak wchodzi */
	przesun_luke(p);			/* usuwane bajty są teraz od B + ge */
	if (!dopisz) {
		zm[zm_n++] = (struct zmiana){ p, n, usun, kursor, stan, rodzaj };
		memcpy(us + us_n, B + ge, usun); us_n += usun;
		return;
	}
	o = &zm[zm_n - 1];
	if (rodzaj == PISANIE) { o->wst += n; return; }
	if (p + usun == o->poz) {		/* Backspace: nowe bajty idą przed poprzednie */
		char *od = us + us_n - o->us;
		memmove(od + usun, od, o->us); memcpy(od, B + ge, usun); o->poz = p;
	} else memcpy(us + us_n, B + ge, usun);	/* Delete: za poprzednimi */
	o->us += usun; us_n += usun;
}
static int zmien(size_t p, size_t usun, const char *s, size_t n, int rodzaj)
{
	if (!usun && !n) return 1;
	if (!miejsce(n)) { brak_pamieci(); return 0; }
	zapamietaj(p, usun, s, n, rodzaj);
	zamien(p, usun, s, n);
	stan = ++licznik;
	return 1;
}
static void cofnij(void)
{
	if (!zm_n) { snprintf(komunikat, sizeof(komunikat), "Nie ma czego cofnąć."); return; }
	struct zmiana z = zm[zm_n - 1];
	if (!miejsce(z.us)) { brak_pamieci(); return; }
	zm_n--; us_n -= z.us;
	zamien(z.poz, z.wst, us + us_n, z.us);
	skocz(z.kursor); stan = z.stan;
}

/* ================= szerokości i rysowanie ================= */
/* Tak samo liczy konsola jądra; znaki bez szerokości pokazujemy jako znak zastępczy. */
static int niewidoczny(u32 c)
{
	return c < 0x20 || (c >= 0x7f && c < 0xa0) || c == 0xad || (c >= 0x300 && (c <= 0x36f || (c >= 0x200b && c <= 0x200f) ||
		(c >= 0x202a && c <= 0x202e) || (c >= 0x2060 && c <= 0x2064) || (c >= 0x20d0 && c <= 0x20f0) || (c >= 0xfe00 && c <= 0xfe0f) ||
		c == 0xfeff || (c >= 0xe0000 && c <= 0xe0fff)));
}
static int szer(u32 c, size_t kol)
{
	if (c == '\t') return 8 - kol % 8;
	if (c < 0x1100 || c == ZLY) return 1;
	if (c <= 0x115f || (c >= 0x2e80 && c <= 0xa4cf && c != 0x303f) || (c >= 0xac00 && c <= 0xd7a3) || (c >= 0xf900 && c <= 0xfaff) ||
	    (c >= 0xfe30 && c <= 0xfe6f) || (c >= 0xff00 && c <= 0xff60) || (c >= 0xffe0 && c <= 0xffe6) || (c >= 0x1f300 && c <= 0x1f64f) ||
	    (c >= 0x1f680 && c <= 0x1f6ff) || (c >= 0x1f900 && c <= 0x1f9ff) || (c >= 0x20000 && c <= 0x3fffd)) return 2;
	return 1;
}
static size_t kolumna(size_t od, size_t p)
{
	size_t k = 0; u32 cp;
	while (od < p) { od += znak(od, &cp); k += szer(cp, k); }
	return k;
}
static size_t w_kolumnie(size_t p, size_t chce)		/* pozycja w linii najbliżej kolumny */
{
	size_t k = 0, n = dlugosc(); u32 cp;
	while (p < n) {
		int l = znak(p, &cp);
		if (cp == '\n' || k + szer(cp, k) > chce) break;
		k += szer(cp, k); p += l;
	}
	return p;
}
/* Wypisuje napis, najwyżej ile kolumn; zwraca, ile zajął. Sterujące i błędne bajty zastępuje. */
static int napis(const char *s, int ile)
{
	int k = 0;
	while (*s && k < ile) {
		u8 c = *s; int l = c < 0x80 ? 1 : c < 0xc0 ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4, i = 1;
		while (i < l && ((u8)s[i] & 0xc0) == 0x80) i++;
		if (!l || i < l) { ws("?"); s++; }
		else if (c < 0x20 || c == 0x7f) { ws("?"); s++; }
		else { wy(s, l); s += l; }
		k++;
	}
	return k;
}
static int ile_znakow(const char *s) { int k = 0; for (; *s; s++) k += ((u8)*s & 0xc0) != 0x80; return k; }
/* Jedna linia tekstu od p; zwraca początek następnej. */
static size_t rysuj_linie(size_t p)
{
	size_t n = dlugosc(), k = 0, widac = kolumny; u32 cp;
	int odwrotnie = 0, dalej = 0;
	if (lewo && p < n && znak(p, &cp) && cp != '\n') ws("\033[7m<\033[0m");
	else if (lewo) ws(" ");
	while (p < n) {
		int l = znak(p, &cp), w;
		if (cp == '\n') break;
		w = szer(cp, k);
		if (k + w > lewo + widac) { dalej = 1; break; }
		if (k + w > lewo) {
			size_t od = k < lewo + (lewo != 0) ? lewo + (lewo != 0) : k;	/* kolumna 0 to znacznik < */
			int z = p >= zazn_od && p < zazn_do;
			if (z != odwrotnie) { ws(z ? "\033[7m" : "\033[0m"); odwrotnie = z; }
			if (od != k || cp == '\t') while (od++ < k + w) ws(" ");
			else if (cp == ZLY || niewidoczny(cp)) { ws("\033[31m\xef\xbf\xbd\033[39m"); }
			else for (int i = 0; i < l; i++) { char c = bajt(p + i); wy(&c, 1); }
		}
		k += w; p += l;
	}
	if (odwrotnie) ws("\033[0m");
	size_t widoczne = k > lewo ? k - lewo : (lewo != 0);
	if (!dalej && widoczne < widac) ws("\033[K");
	if (dalej) {
		while (widoczne++ < widac) ws(" ");
		char t[24]; wy(t, snprintf(t, sizeof(t), "\033[%dG\033[7m>\033[0m", kolumny));
	}
	return nastepna(p);
}
static void rysuj(void)
{
	int h = wiersze - 2, kx;
	if (linia < gora) gora = linia;
	if (linia >= gora + h) gora = linia - h + 1;
	size_t ls = poczatek(kursor), kk = kolumna(ls, kursor);
	if (kk >= lewo + kolumny - 1 || (lewo && kk <= lewo)) lewo = kk >= (size_t)kolumny - 1 ? kk - kolumny / 2 : 0;
	size_t p = ls, n = dlugosc();
	for (long i = gora; i < linia; i++) p = poczatek(p - 1);
	ws("\033[?25l\033[0m");
	int jest = 1;
	for (int r = 0; r < h; r++) {
		idz(r + 1, 1);
		if (!jest) { ws("\033[K"); continue; }
		size_t q = rysuj_linie(p);
		jest = q < n || (q > p && bajt(q - 1) == '\n');
		p = q;
	}
	/* pasek: nazwa i stan po lewej, pozycja po prawej */
	char prawy[80];
	snprintf(prawy, sizeof(prawy), "linia %ld z %ld, kolumna %lu ", linia + 1, linii + 1, kk + 1);
	const char *znacznik = stan != zapisany ? "  [niezapisane zmiany]" : "";
	int wolne = kolumny - ile_znakow(prawy) - ile_znakow(znacznik) - 2;
	idz(h + 1, 1); ws("\033[7m ");
	const char *s = cel; int k = 1;
	if (ile_znakow(s) > wolne && wolne > 4) {	/* długa nazwa: zostaje koniec */
		int pomin = ile_znakow(s) - wolne + 3;
		while (*s && pomin) { s++; while (((u8)*s & 0xc0) == 0x80) s++; pomin--; }
		ws("..."); k += 3;
	}
	k += napis(s, kolumny - 1 - k);
	k += napis(znacznik, kolumny - k);
	while (k < kolumny - ile_znakow(prawy)) ws(" "), k++;
	napis(prawy, kolumny - k);
	ws("\033[0m");
	/* dolna linia: pytanie, komunikat albo podpowiedź */
	idz(wiersze, 1);
	if (pytanie) {
		ws("\033[1;33m"); k = napis(pytanie, kolumny - 2); ws("\033[0m ");
		kx = k + 1;
		if (odpowiedz) {
			const char *o = odpowiedz;	/* gdy się nie mieści, widać koniec */
			for (int za = ile_znakow(o) - (kolumny - 2 - kx); za > 0; za--)
				do o++; while (((u8)*o & 0xc0) == 0x80);
			kx += napis(o, kolumny - 2 - kx);
		}
	} else if (*komunikat) { ws("\033[1;33m"); napis(komunikat, kolumny - 1); ws("\033[0m"); }
	else {
		static const char *t[] = { "Ctrl+S", " zapisz  ", "Ctrl+Q", " wyjdź  ", "Ctrl+F", " szukaj  ", "Ctrl+Z", " cofnij  ", "Ctrl+K", " usuń linię" };
		k = 1; ws(" ");
		for (int i = 0; i < ILE(t); i++) { ws(i & 1 ? "\033[0m" : "\033[1;33m"); k += napis(t[i], kolumny - 1 - k); }
		ws("\033[0m");
	}
	ws("\033[K");
	if (pytanie) idz(wiersze, kx + 1);
	else idz(linia - gora + 1, kk - lewo + 1);
	ws("\033[?25h"); oproznij();
}

/* ================= klawiatura ================= */
enum { K_NIC = 0x100, K_TEKST, K_ESC, K_ROZMIAR, K_GORA, K_DOL, K_LEWO, K_PRAWO, K_SLOWO_L, K_SLOWO_P, K_HOME, K_END, K_PGUP, K_PGDN, K_DEL };
static u8 we[4096]; static int we_od, we_do;
static char tekst[8];			/* znak do wstawienia przy K_TEKST */
static int czekaja(long ms)
{
	if (we_od < we_do) return 1;
	struct pollfd p = { 0, POLLIN, 0 }; struct timespec t = { ms / 1000, ms % 1000 * 1000000 }; u64 zadne = 0;
	return sc(SYS_ppoll, &p, 1, ms < 0 ? 0 : &t, &zadne, 8) > 0;
}
/* Następny bajt; -1 = nic w czasie ms, -2 = zmienił się rozmiar albo program wznowiono. */
static int nast_bajt(long ms)
{
	for (;;) {
		if (we_od < we_do) return we[we_od++];
		if (ms < 0 && (nowy_rozmiar || wznowiony)) return -2;
		if (!czekaja(ms)) { if (ms >= 0) return -1; continue; }
		long r = read(0, we, sizeof(we));
		if (r == -EINTR || r == -EAGAIN) continue;
		if (r <= 0) zakoncz(SIGHUP);	/* terminal zniknął */
		we_od = 0; we_do = r;
	}
}
static int klawisz(void)
{
	int c = nast_bajt(-1);
	if (c == -2) return K_ROZMIAR;
	if (c >= 0x80) {
		int ile = c >= 0xc2 && c < 0xe0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : c >= 0xf0 && c < 0xf5 ? 4 : 0;
		if (!ile) return K_NIC;
		tekst[0] = c;
		for (int i = 1; i < ile; i++) {
			int d = nast_bajt(200);
			if (d < 0 || (d & 0xc0) != 0x80) return K_NIC;
			tekst[i] = d;
		}
		tekst[ile] = 0; return K_TEKST;
	}
	if (c >= 32 && c < 127) { tekst[0] = c; tekst[1] = 0; return K_TEKST; }
	if (c != 27) return c;
	c = nast_bajt(100);
	if (c < 0 || c == 27) return K_ESC;
	if (c != '[' && c != 'O') return K_NIC;
	int par[2] = { 0, 0 }, np = 0;
	for (;;) {
		c = nast_bajt(100);
		if (c < 0) return K_NIC;
		if (c >= '0' && c <= '9') par[np] = par[np] * 10 + c - '0';
		else if (c == ';') np = 1;
		else if (c == '[') { nast_bajt(100); return K_NIC; }	/* F1-F5 */
		else break;
	}
	int ctrl = par[1] == 5;
	switch (c) {
	case 'A': return K_GORA;
	case 'B': return K_DOL;
	case 'C': return ctrl ? K_SLOWO_P : K_PRAWO;
	case 'D': return ctrl ? K_SLOWO_L : K_LEWO;
	case 'H': return K_HOME;
	case 'F': return K_END;
	case '~': switch (par[0]) {
		case 1: case 7: return K_HOME;
		case 4: case 8: return K_END;
		case 3: return K_DEL;
		case 5: return K_PGUP;
		case 6: return K_PGDN;
		}
	}
	return K_NIC;
}
static void odswiez_rozmiar(void)
{
	if (wznowiony) { wznowiony = 0; surowy(); }
	nowy_rozmiar = 0; rozmiar(); ws("\033[0m\033[2J");
}
/* Pytanie w dolnej linii o napis. 1 = Enter, 0 = Esc. */
static int zapytaj(const char *co, char *buf, int max)
{
	int n = strlen(buf), k;
	pytanie = co; odpowiedz = buf;
	for (;;) {
		if (!czekaja(0)) rysuj();
		k = klawisz();
		if (k == K_ROZMIAR) odswiez_rozmiar();
		else if (k == K_ESC || k == 3 || k == 17 || k == '\r' || k == '\n') break;
		else if (k == 127 || k == 8) { while (n && ((u8)buf[--n] & 0xc0) == 0x80) { } buf[n] = 0; }
		else if (k == K_TEKST && n + (int)strlen(tekst) < max) { strcpy(buf + n, tekst); n += strlen(tekst); }
	}
	pytanie = 0; odpowiedz = 0;
	return k == '\r' || k == '\n';
}
static int tak_nie(const char *co)	/* 't', 'n' albo 0 = wróć */
{
	int k, w = -1;
	pytanie = co;
	while (w < 0) {
		rysuj();
		k = klawisz();
		if (k == K_ROZMIAR) odswiez_rozmiar();
		else if (k == K_ESC || k == 3) w = 0;
		else if (k == K_TEKST && (*tekst | 32) == 't') w = 't';
		else if (k == K_TEKST && (*tekst | 32) == 'n') w = 'n';
	}
	pytanie = 0;
	return w;
}

/* ================= pliki ================= */
static const char *powod(long e)
{
	static char t[24];
	switch (-e) {
	case ENOSPC: return "brak miejsca na dysku";
	case EROFS: return "dysk jest tylko do odczytu";
	case EACCES: case EPERM: return "brak uprawnień";
	case ENOENT: return "nie ma takiego katalogu";
	case ENOTDIR: return "część ścieżki nie jest katalogiem";
	case EISDIR: return "to jest katalog";
	case ENAMETOOLONG: return "za długa nazwa";
	case ELOOP: return "dowiązania wskazują w kółko";
	case EIO: return "błąd dysku";
	case ENOMEM: return "brak pamięci";
	case EFBIG: return "plik jest za duży";
	}
	snprintf(t, sizeof(t), "błąd numer %ld", -e);
	return t;
}
static long stan_pliku(const char *p, struct stat *s, int flagi) { return sc(SYS_newfstatat, AT_FDCWD, p, s, flagi); }
/* Katalog, w którym leży plik (z ukośnikiem na końcu), albo pusty napis. */
static int dlugosc_katalogu(const char *p) { int n = strlen(p); while (n && p[n - 1] != '/') n--; return n; }
/* Idzie za dowiązaniami, żeby zapis zmienił plik docelowy, a dowiązanie zostało dowiązaniem. */
static long rozwin(const char *p, char *w)
{
	static char d[SCIEZKA];
	if (strlen(p) >= SCIEZKA) return -ENAMETOOLONG;
	strcpy(w, p);
	for (int i = 0; i < 40; i++) {
		long n = sc(SYS_readlinkat, AT_FDCWD, w, d, SCIEZKA - 1);
		if (n < 0) return n == -EINVAL || n == -ENOENT ? 0 : n;
		int k = d[0] == '/' ? 0 : dlugosc_katalogu(w);
		if (k + n >= SCIEZKA) return -ENAMETOOLONG;
		memcpy(w + k, d, n); w[k + n] = 0;
	}
	return -ELOOP;
}
static long pisz_wszystko(int f, const char *p, size_t n)
{
	while (n) {
		long r = write(f, p, n);
		if (r == -EINTR) continue;
		if (r <= 0) return r ? r : -ENOSPC;
		p += r; n -= r;
	}
	return 0;
}
/* Najpierw plik tymczasowy obok, potem zamiana nazw: przerwany zapis nie psuje starej wersji. */
static long zapisz_do(const char *p)
{
	static char w[SCIEZKA], tmp[SCIEZKA], kat[SCIEZKA];
	struct stat s;
	long r = rozwin(p, w);
	if (r < 0) return r;
	int byl = !stan_pliku(w, &s, 0);
	if (byl && (s.mode & S_IFMT) == S_IFDIR) return -EISDIR;
	if (byl && (s.mode & S_IFMT) != S_IFREG) return -EPERM;
	int k = dlugosc_katalogu(w);
	if (k + 32 >= SCIEZKA) return -ENAMETOOLONG;
	memcpy(tmp, w, k); snprintf(tmp + k, 32, ".pisz-%ld.tmp", getpid());
	memcpy(kat, w, k); strcpy(kat + k, ".");
	long f = open(tmp, O_WRONLY | O_CREAT | O_EXCL, byl ? 0600 : 0666);
	if (f < 0) return f;
	r = pisz_wszystko(f, B, gs);
	if (!r) r = pisz_wszystko(f, B + ge, cap - ge);
	if (!r && byl) { sc(55 /* fchown */, f, s.uid, s.gid); r = sc(SYS_fchmod, f, s.mode & 07777); }
	if (!r) r = sc(SYS_fsync, f);
	long z = close(f); if (!r) r = z;
	if (!r) r = sc(SYS_renameat, AT_FDCWD, tmp, AT_FDCWD, w);
	if (r) { sc(SYS_unlinkat, AT_FDCWD, tmp, 0); return r; }
	f = open(kat, O_RDONLY | O_DIRECTORY, 0);
	if (f >= 0) { r = sc(SYS_fsync, f); close(f); }
	return r;
}
static int tylko_do_odczytu(const char *p) { struct stat s; return !stan_pliku(p, &s, 0) && !(s.mode & 0222); }
static int zapisz(const char *p)
{
	if (tylko_do_odczytu(p)) {
		snprintf(komunikat, sizeof(komunikat), "Nie zapisano: plik jest tylko do odczytu. Ctrl+O: zapisz pod inną nazwą.");
		return 0;
	}
	snprintf(komunikat, sizeof(komunikat), "Zapisuję..."); rysuj();
	u64 m = M(SIGHUP) | M(SIGINT) | M(SIGQUIT) | M(SIGTERM), stara = maska(SIG_BLOCK, m);
	long r = zapisz_do(p);
	maska(SIG_SETMASK, stara);
	if (r) { snprintf(komunikat, sizeof(komunikat), "Nie zapisano: %s. Ctrl+O: zapisz gdzie indziej.", powod(r)); return 0; }
	snprintf(komunikat, sizeof(komunikat), "Zapisano.");
	zapisany = stan; jest_na_dysku = 1;
	return 1;
}
static void zapisz_jako(void)
{
	static char n[SCIEZKA]; struct stat s;
	strcpy(n, cel);
	int ok = zapytaj("Zapisz jako (Esc: anuluj):", n, SCIEZKA - 1);
	komunikat[0] = 0;
	if (!ok || !*n) return;
	if (strcmp(n, cel) && !stan_pliku(n, &s, 0) && (s.mode & S_IFMT) == S_IFREG && tak_nie("Taki plik już jest. Zastąpić? t = tak, n = nie") != 't') return;
	if (zapisz(n)) strcpy(cel, n);
}
/* Wczytuje plik. Kończy program z wyjaśnieniem, gdy nie da się go otworzyć. */
static void wczytaj(void)
{
	static char w[SCIEZKA];
	struct stat s; long r, f;
	size_t n = 0;
	if (strlen(nazwa) >= SCIEZKA) { r = -ENAMETOOLONG; goto blad; }
	strcpy(cel, nazwa);
	f = open(nazwa, O_RDONLY | O_NONBLOCK, 0);
	if (f == -ENOENT) {
		if ((r = rozwin(nazwa, w))) goto blad;
		int k = dlugosc_katalogu(w);
		strcpy(w + k, ".");
		if (!*nazwa || nazwa[strlen(nazwa) - 1] == '/' || stan_pliku(w, &s, 0)) { r = -ENOENT; goto blad; }
		if (!rosnij((void **)&B, &cap, 65536)) { r = -ENOMEM; goto blad; }
		ge = cap;
		snprintf(komunikat, sizeof(komunikat), "Nowy plik. Powstanie po naciśnięciu Ctrl+S.");
		return;
	}
	if (f < 0) { r = f; goto blad; }
	if ((r = sc(SYS_fstat, f, &s))) goto blad;
	if ((s.mode & S_IFMT) == S_IFDIR) { printf("pisz: %s to katalog, a nie plik.\n", nazwa); exit(1); }
	if ((s.mode & S_IFMT) != S_IFREG) { printf("pisz: %s nie jest zwykłym plikiem.\n", nazwa); exit(1); }
	if ((u64)s.size > MAKS_PLIK) goto duzy;
	if (!rosnij((void **)&B, &cap, s.size + 1)) { r = -ENOMEM; goto blad; }
	for (;;) {
		if (n == cap) {
			if (n > MAKS_PLIK) goto duzy;
			if (!rosnij((void **)&B, &cap, n + 1)) { r = -ENOMEM; goto blad; }
		}
		r = read(f, B + n, cap - n);
		if (r == -EINTR) continue;
		if (r < 0) goto blad;
		if (!r) break;
		n += r;
	}
	close(f);
	gs = n; ge = cap; jest_na_dysku = 1;
	for (size_t i = 0; i < n; i++)
		if (B[i] == '\n') { if (!linii) crlf = i && B[i - 1] == '\r'; linii++; }
	if (!(s.mode & 0222)) snprintf(komunikat, sizeof(komunikat), "Ten plik jest tylko do odczytu.");
	return;
duzy:
	printf("pisz: %s jest za duży. Największy plik to 64 MB.\n", nazwa); exit(1);
blad:
	printf("pisz: nie można otworzyć %s: %s.\n", nazwa, powod(r)); exit(1);
}

/* ================= szukanie i ruch ================= */
static u32 male(u32 c)
{
	if ((c >= 'A' && c <= 'Z') || c == 0xd3) return c + 32;
	if (c == 0x104 || c == 0x106 || c == 0x118 || c == 0x141 || c == 0x143 || c == 0x15a || c == 0x179 || c == 0x17b) return c + 1;
	return c;
}
static size_t pasuje(size_t p, const u32 *w, int ile)	/* koniec dopasowania albo 0 */
{
	u32 cp; size_t n = dlugosc();
	for (int i = 0; i < ile; i++) {
		if (p >= n) return 0;
		p += znak(p, &cp);
		if (male(cp) != w[i]) return 0;
	}
	return p;
}
static void szukaj(void)
{
	static char co[256]; static char etykieta[320];
	static u32 w[256];
	co[0] = 0;
	if (*szukane) snprintf(etykieta, sizeof(etykieta), "Szukaj (sam Enter: %s):", szukane);
	else snprintf(etykieta, sizeof(etykieta), "Szukaj:");
	int ok = zapytaj(etykieta, co, sizeof(co) - 1);
	komunikat[0] = 0;
	if (!ok) return;
	if (*co) strcpy(szukane, co);
	if (!*szukane) return;
	/* szukane rozkładamy na znaki tymi samymi regułami co tekst */
	int ile = 0;
	for (const u8 *s = (const u8 *)szukane; *s;) {
		u32 c = *s++; int d = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
		if (d) c &= 0x3f >> d;
		while (d-- && *s) c = c << 6 | (*s++ & 0x3f);
		w[ile++] = male(c);
	}
	size_t n = dlugosc(), p = kursor, k; u32 cp; int od_nowa = 0;
	if (p < n) p += znak(p, &cp);
	for (;;) {
		if (p >= n) {
			if (od_nowa) break;
			od_nowa = 1; p = 0; continue;
		}
		if ((k = pasuje(p, w, ile))) {
			skocz(p); zazn_od = p; zazn_do = k;
			if (linia < gora || linia >= gora + wiersze - 2) gora = linia > (wiersze - 2) / 2 ? linia - (wiersze - 2) / 2 : 0;
			if (od_nowa) snprintf(komunikat, sizeof(komunikat), "Dalej szukam od początku pliku.");
			return;
		}
		if (od_nowa && p >= kursor) break;
		p += znak(p, &cp);
	}
	snprintf(komunikat, sizeof(komunikat), "Nie znaleziono: %s", szukane);
}
static int w_slowie(u32 c) { return (c >= '0' && c <= '9') || (c | 32) - 'a' < 26 || c == '_' || (c >= 0x80 && c != ZLY && c != 0xa0); }
static void slowo(int naprzod)
{
	size_t p = kursor, n = dlugosc(); u32 cp;
	for (int chce = 0; chce < 2; chce++)	/* najpierw przez odstępy, potem przez słowo */
		while (naprzod ? p < n : p > 0) {
			size_t q = naprzod ? p : wstecz(p); int l = znak(q, &cp);
			if (w_slowie(cp) != chce) break;
			p = naprzod ? p + l : q;
		}
	skocz(p);
}
static void pionowo(long ile)
{
	size_t p = poczatek(kursor), n = dlugosc();
	if (chce_kol == (size_t)-1) chce_kol = kolumna(p, kursor);
	for (; ile < 0 && p; ile++) p = poczatek(p - 1);
	for (; ile > 0; ile--) {
		size_t q = nastepna(p);
		if (q == n && !(q && bajt(q - 1) == '\n')) break;
		if (q == p) break;
		p = q;
	}
	skocz(w_kolumnie(p, chce_kol));
}
static void usun_linie(void)
{
	size_t od = poczatek(kursor), do_ = nastepna(od);
	/* ostatnia linia bez końca: znika razem z poprzednim znakiem nowej linii */
	if (od && do_ == dlugosc() && (do_ == od || bajt(do_ - 1) != '\n')) od = wstecz(od);
	if (zmien(od, do_ - od, "", 0, INNA)) skocz(poczatek(kursor));
}

/* ================= program ================= */
static void pomoc(void)
{
	printf("pisz to prosty edytor tekstu. Użycie: pisz nazwa-pliku\n"
	       "Klawisze: Ctrl+S zapisz, Ctrl+O zapisz pod inną nazwą, Ctrl+Q wyjdź.\n");
}
static int wyjscie(void)		/* 1 = można wyjść */
{
	if (stan == zapisany) return 1;
	komunikat[0] = 0;
	int w = tak_nie("Zapisać zmiany? t = tak, n = nie, Esc = wróć do pisania");
	return w == 'n' || (w == 't' && zapisz(cel));
}
int main(int argc, char **argv, char **envp)
{
	if (argc == 2 && !strcmp(argv[1], "-h")) { pomoc(); return 0; }
	if (argc < 2) { pomoc(); return 1; }
	if (argc > 2) { printf("pisz otwiera jeden plik naraz. Nazwę ze spacjami trzeba wziąć w cudzysłów.\n"); return 1; }
	if (sc(SYS_ioctl, 0, TCGETS, &stare) || sc(SYS_ioctl, 1, TIOCGWINSZ, &(u64){ 0 })) {
		printf("pisz działa tylko na ekranie, z klawiaturą.\n"); return 1;
	}
	nazwa = argv[1];
	wczytaj();
	maska(SIG_BLOCK, M(SIGWINCH) | M(SIGCONT));	/* dochodzą tylko w czasie czekania na klawisz */
	sygnal(SIGWINCH, na_winch, 0); sygnal(SIGCONT, na_cont, 0);
	static const u8 konczace[] = { SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGABRT, SIGBUS, SIGFPE, SIGSEGV, SIGILL, SIGPIPE };
	for (int i = 0; i < ILE(konczace); i++) sygnal(konczace[i], zakoncz, SA_RESETHAND);
	sygnal(SIGTTOU, SIG_IGN, 0);
	rozmiar(); surowy();
	for (;;) {
		if (!czekaja(0)) rysuj();	/* przy wklejaniu nie rysujemy po każdej literze */
		int k = klawisz(), pion = 0;
		if (k == K_ROZMIAR) { odswiez_rozmiar(); continue; }
		if (k == K_NIC) continue;
		komunikat[0] = 0; zazn_od = zazn_do = 0;
		size_t n = dlugosc(); u32 cp;
		switch (k) {
		case K_TEKST: zmien(kursor, 0, tekst, strlen(tekst), PISANIE); break;
		case '\t': zmien(kursor, 0, "\t", 1, PISANIE); break;
		case '\r': case '\n': zmien(kursor, 0, crlf ? "\r\n" : "\n", crlf ? 2 : 1, PISANIE); break;
		case 127: case 8: if (kursor) { size_t p = wstecz(kursor); zmien(p, kursor - p, "", 0, KASOWANIE); } break;
		case K_DEL: if (kursor < n) zmien(kursor, znak(kursor, &cp), "", 0, KASOWANIE); break;
		case K_LEWO: skocz(wstecz(kursor)); break;
		case K_PRAWO: if (kursor < n) skocz(kursor + znak(kursor, &cp)); break;
		case K_SLOWO_L: slowo(0); break;
		case K_SLOWO_P: slowo(1); break;
		case K_HOME: skocz(poczatek(kursor)); break;
		case K_END: skocz(koniec(kursor)); break;
		case K_GORA: pionowo(-1); pion = 1; break;
		case K_DOL: pionowo(1); pion = 1; break;
		case K_PGUP: case K_PGDN: {
			long h = k == K_PGUP ? -(wiersze - 2) : wiersze - 2;
			gora += h;
			if (gora > linii - (wiersze - 3)) gora = linii - (wiersze - 3);
			if (gora < 0) gora = 0;
			pionowo(h); pion = 1; break;
		}
		case 19:	/* Ctrl+S */
			if (stan != zapisany || !jest_na_dysku) zapisz(cel);
			else snprintf(komunikat, sizeof(komunikat), "Nie ma zmian do zapisania.");
			break;
		case 15: zapisz_jako(); break;		/* Ctrl+O */
		case 17: if (wyjscie()) { przywroc(); return 0; } break;
		case 6: szukaj(); break;
		case 26: cofnij(); break;
		case 11: usun_linie(); break;
		case 3: snprintf(komunikat, sizeof(komunikat), "Aby wyjść, naciśnij Ctrl+Q."); break;
		}
		if (!pion) chce_kol = (size_t)-1;
	}
}
