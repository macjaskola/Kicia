/* Kicia - program startowy dla UEFI (EFI/BOOT/BOOTAA64.EFI na pierwszej partycji pendrive'a).
 *
 * Po włączeniu komputera działa UEFI, czyli program zaszyty na płycie głównej. Umie czytać partycję FAT
 * i uruchamia z niej ten plik. My wczytujemy jądro i pliki startowe, opisujemy jądru sprzęt, każemy UEFI
 * skończyć pracę i skaczemy do jądra. Od tej chwili komputer należy do Kicii. */
typedef unsigned char u8; typedef unsigned short u16; typedef unsigned int u32; typedef unsigned long u64;
#define NULL ((void *)0)
#define JADRO 0x40200000UL			/* tu jądro musi leżeć (jadro/link.ld) */
#define RAM 0x40000000UL
#define STRONY(n) (((n) + 4095) >> 12)
struct guid { u32 a; u16 b, c; u8 d[8]; };

/* Tylko te części tablic UEFI, których używamy; reszta to wypełniacze o właściwej długości. */
struct tekst { void *reset; u64 (*pisz)(struct tekst *, const u16 *); void *r[4]; u64 (*czysc)(struct tekst *); };
struct klawisze { void *reset; u64 (*czytaj)(struct klawisze *, u32 *); void *czekaj; };
struct uslugi {
	u8 naglowek[24]; void *tpl[2];
	u64 (*strony)(u32 jak, u32 typ, u64 ile, u64 *adres); void *zwolnij;
	u64 (*mapa)(u64 *rozmiar, void *mapa, u64 *klucz, u64 *opis, u32 *wersja); void *r1[4];
	u64 (*czekaj)(u64 ile, void **zdarzenia, u64 *ktore); void *r2[6];
	u64 (*protokol)(void *uchwyt, const struct guid *, void **); void *r3[9];
	u64 (*zakoncz)(void *uchwyt, u64 klucz); void *r4; u64 (*pauza)(u64 us); u64 (*straznik)(u64 s, u64 k, u64 n, void *d);
};
_Static_assert(__builtin_offsetof(struct uslugi, protokol) == 152 && __builtin_offsetof(struct uslugi, zakoncz) == 232 && __builtin_offsetof(struct uslugi, straznik) == 256, "tablica");
struct tabela { struct guid g; void *dane; };
struct system { u8 naglowek[24]; void *producent; u64 wersja; void *h1; struct klawisze *klaw; void *h2; struct tekst *ekran; void *r[3]; struct uslugi *bs; u64 n; struct tabela *tab; };
_Static_assert(__builtin_offsetof(struct system, bs) == 96 && __builtin_offsetof(struct system, tab) == 112, "system");
struct obraz { u32 wersja; void *rodzic, *system, *dysk, *r[4]; u8 *od; u64 ile; };
struct plik { u64 wersja; u64 (*otworz)(struct plik *, struct plik **, const u16 *, u64 tryb, u64 atr); void *zamknij, *usun; u64 (*czytaj)(struct plik *, u64 *, void *); void *r; u64 (*gdzie)(struct plik *, u64 *); u64 (*ustaw)(struct plik *, u64); };
struct dysk { u64 wersja; u64 (*otworz)(struct dysk *, struct plik **); };
struct opis { u32 typ; u64 od, wirt, stron, atr; };	/* kawałek pamięci na mapie */

static struct system *sys; static struct uslugi *bs; static void *ja;
static u8 mapa[65536] __attribute__((aligned(8)));

void *memcpy(void *d, const void *s, u64 n) { u8 *a = d; const u8 *b = s; while (n--) *a++ = *b++; return d; }
void *memset(void *d, int c, u64 n) { u8 *a = d; while (n--) *a++ = c; return d; }
static int rowne(const void *a, const void *b, u64 n) { const u8 *x = a, *y = b; while (n--) if (*x++ != *y++) return 0; return 1; }
static void pisz(const char *s)
{
	u16 b[2] = { 0, 0 };
	for (; *s; s++) { if (*s == '\n') { b[0] = '\r'; sys->ekran->pisz(sys->ekran, b); } b[0] = *s; sys->ekran->pisz(sys->ekran, b); }
}
/* Czcionka UEFI zwykle nie ma polskich liter, dlatego tutaj ich nie używamy. */
static u64 blad(const char *co)
{
	u64 i; u32 k; void *z = sys->klaw->czekaj;
	pisz("\nKicia nie moze sie uruchomic: "); pisz(co); pisz(".\nNacisnij dowolny klawisz.\n");
	sys->klaw->czytaj(sys->klaw, &k); bs->czekaj(1, &z, &i);
	return 1UL << 63 | 1;
}

/* Pamięć na dane. Nie może leżeć tam, gdzie za chwilę skopiujemy jądro. */
static u64 kon_jadra = JADRO;
static u8 *pamiec(u64 n)
{
	for (int i = 0; i < 64; i++) {
		u64 a = 0;
		if (bs->strony(0, 2, STRONY(n), &a)) return NULL;
		if (a >= kon_jadra || a + STRONY(n) * 4096 <= RAM) return (u8 *)a;	/* zajęte, ale złe miejsce zostaje: następne będzie inne */
	}
	return NULL;
}
static u8 *wczytaj(struct plik *kat, const u16 *nazwa, u64 *ile)
{
	struct plik *p; u8 *b; u64 n = 0, i = 0;
	if (kat->otworz(kat, &p, nazwa, 1, 0) || p->ustaw(p, ~0UL) || p->gdzie(p, &n) || p->ustaw(p, 0)) return NULL;
	if (!(b = pamiec(n + 1))) return NULL;
	while (i < n) { u64 k = n - i; if (k > 1 << 20) k = 1 << 20; if (p->czytaj(p, &k, b + i) || !k) return NULL; i += k; }
	b[n] = 0; *ile = n;
	return b;
}

/* ---- opis sprzętu (DTB): jądro bierze z niego ilość pamięci, parametry i miejsce plików startowych ---- */
static u8 *dt; static u32 dl; static char nazwy[128]; static u32 nl;
static void slowo(u32 v) { v = __builtin_bswap32(v); memcpy(dt + dl, &v, 4); dl += 4; }
static void wezel(const char *n) { slowo(1); do dt[dl++] = *n; while (*n++); while (dl & 3) dt[dl++] = 0; }
static void cecha(const char *n, const void *v, u32 len)
{
	slowo(3); slowo(len); slowo(nl);
	do nazwy[nl++] = *n; while (*n++);
	memcpy(dt + dl, v, len); dl += len; while (dl & 3) dt[dl++] = 0;
}
static void cecha64(const char *n, u64 a, u64 b, int ile) { u64 v[2] = { __builtin_bswap64(a), __builtin_bswap64(b) }; cecha(n, v, 8 * ile); }
static void opis_sprzetu(u64 ram, const char *param, u32 plen, u64 od, u64 kon)
{
	u32 st = 40 + 16;
	dl = st;
	wezel(""); wezel("memory@40000000"); cecha64("reg", RAM, ram, 2); slowo(2);
	wezel("chosen"); cecha("bootargs", param, plen + 1); cecha64("linux,initrd-start", od, 0, 1); cecha64("linux,initrd-end", kon, 0, 1); slowo(2);
	slowo(2); slowo(9);
	u32 en = dl; memcpy(dt + dl, nazwy, nl); u32 razem = en + nl;
	dl = 0; slowo(0xd00dfeed); slowo(razem); slowo(st); slowo(en); slowo(40); slowo(17); slowo(16); slowo(0); slowo(nl); slowo(en - st);
	memset(dt + 40, 0, 16);
}

static void wypchnij(const void *od, u64 n)	/* z pamięci podręcznej do zwykłej, bo jądro startuje z wyłączoną podręczną */
{
	u64 l; __asm__("mrs %0, ctr_el0" : "=r"(l)); l = 4UL << (l >> 16 & 15);
	for (u64 a = (u64)od & ~(l - 1); a < (u64)od + n; a += l) __asm__ volatile("dc civac, %0" : : "r"(a));
	__asm__ volatile("dsb sy");
}
void skok(void *opis, u64 jadro) __attribute__((noreturn));

/* Czy to maszyna, którą jądro zna (QEMU "virt")? Poznajemy po opisie sprzętu: ACPI albo DTB. */
static int znana_maszyna(void)
{
	static const struct guid acpi = { 0x8868e871, 0xe4f1, 0x11d3, { 0xbc, 0x22, 0, 0x80, 0xc7, 0x3c, 0x88, 0x81 } }, dtb = { 0xb1b621d5, 0xf19c, 0x41a5, { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 } };
	for (u64 i = 0; i < sys->n; i++) {
		const u8 *t = sys->tab[i].dane;
		if (rowne(&sys->tab[i].g, &acpi, 16) && rowne(t + 9, "BOCHS ", 6)) return 1;
		if (rowne(&sys->tab[i].g, &dtb, 16)) { u32 n = __builtin_bswap32(*(u32 *)(t + 4)); for (u32 k = 0; k + 10 < n; k++) if (rowne(t + k, "dummy-virt", 10)) return 1; }
	}
	return 0;
}
/* Ile pamięci jest od początku RAM-u bez dziur. rozmiar, klucz i dlugosc opisują mapę w tablicy "mapa". */
static u64 klucz, dlugosc, rozmiar;
static int wez_mape(void) { u32 w; rozmiar = sizeof(mapa); return !bs->mapa(&rozmiar, mapa, &klucz, &dlugosc, &w); }
static u64 ile_pamieci(void)
{
	u64 kon = RAM; int ruch = 1;
	while (ruch) {
		ruch = 0;
		for (u64 i = 0; i + dlugosc <= rozmiar; i += dlugosc) {
			struct opis *o = (void *)(mapa + i);
			if (o->typ == 11 || o->typ == 12 || o->typ == 8) continue;	/* urządzenia i uszkodzona pamięć */
			if (o->od <= kon && o->od + o->stron * 4096 > kon) { kon = o->od + o->stron * 4096; ruch = 1; }
		}
	}
	return kon - RAM;
}

u64 efi_main(void *uchwyt, struct system *s)
{
	static const struct guid g_obraz = { 0x5b1b31a1, 0x9562, 0x11d2, { 0x8e, 0x3f, 0, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }, g_dysk = { 0x964e5b22, 0x6459, 0x11d2, { 0x8e, 0x39, 0, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
	struct obraz *o; struct dysk *d; struct plik *kat; u8 *jadro, *start, *op; u64 jn, sn, on = 0, ram;
	sys = s; bs = s->bs; ja = uchwyt;
	bs->straznik(0, 0, 0, NULL);
	if (!znana_maszyna()) return blad("ten komputer nie jest jeszcze obslugiwany. Na razie dziala tylko w emulatorze QEMU");
	if (bs->protokol(ja, &g_obraz, (void **)&o) || bs->protokol(o->dysk, &g_dysk, (void **)&d) || d->otworz(d, &kat)) return blad("nie moge czytac pendrive'a");
	kon_jadra = JADRO + (16 << 20);			/* na razie z zapasem, prawdziwą długość zna dopiero wczytane jądro */
	if (!(jadro = wczytaj(kat, u"\\KICIA.IMG", &jn)) || jn < 64 || *(u32 *)(jadro + 56) != 0x644d5241) return blad("brak pliku KICIA.IMG albo za malo pamieci");
	if (!(start = wczytaj(kat, u"\\START.IMG", &sn))) return blad("brak pliku START.IMG albo za malo pamieci");
	u64 cale = *(u64 *)(jadro + 16);		/* z miejscem na dane zerowane przy starcie */
	if (cale > 16 << 20 || (u64)o->od < JADRO + cale) return blad("za malo pamieci");
	op = wczytaj(kat, u"\\OPCJE.TXT", &on);		/* parametry jądra; plik może nie istnieć */
	if (!op) { op = (u8 *)"cicho"; on = 5; }
	for (u64 i = 0; i < on; i++) if (op[i] < 32) on = i;	/* tylko pierwszy wiersz */
	if (on > 900) on = 900;
	char param[901]; memcpy(param, op, on); param[on] = 0;
	if (!(dt = pamiec(8192)) || !wez_mape()) return blad("za malo pamieci");
	ram = ile_pamieci();
	opis_sprzetu(ram, param, on, (u64)start, (u64)start + sn);
	/* Koniec UEFI. Jeśli mapa pamięci zdążyła się zmienić, trzeba ją pobrać jeszcze raz. */
	if (!wez_mape() || (bs->zakoncz(ja, klucz) && (!wez_mape() || bs->zakoncz(ja, klucz)))) return blad("UEFI nie chce skonczyc pracy");
	__asm__ volatile("msr daifset, #15");
	memcpy((void *)JADRO, jadro, jn);
	wypchnij((void *)JADRO, cale); wypchnij(start, sn); wypchnij(dt, 8192); wypchnij(o->od, o->ile);
	skok(dt, JADRO);
}
