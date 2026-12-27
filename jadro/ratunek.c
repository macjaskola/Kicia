/* Kicia - konsola ratunkowa: mały wiersz poleceń w samym jądrze.
 *
 * Nie potrzebuje żadnego programu ani dysku, dlatego działa także po awarii jądra i gdy zabrakło
 * pamięci. Dopóki jest otwarta, cały system stoi: przerwania są wyłączone, a klawiaturę i port
 * szeregowy sprawdzamy sami w pętli. Gdy polecenie trafi na zły adres, kernel_fault() oddaje
 * sterowanie z powrotem tutaj. */
#include "blk.h"
#include "sched.h"

extern bool in_panic, have_screen;
extern void *kstack_low;
int rescue_save(u64 *buf) __attribute__((returns_twice));	/* entry.S: jak setjmp i longjmp */
void rescue_jump(u64 *buf) __noreturn;
bool rescue_active, rescue_wanted, rescue_ready;
static u64 back[13];
static bool catching;
static char keys[64]; static u32 nkeys;		/* co wpisano, a jeszcze nie przeczytaliśmy */
static int lines; static bool skip;		/* ile wierszy od ostatniego postoju; q = pomiń resztę */

/* ---- wejście i wyjście ---- */
static void out(const char *t, size_t n)
{
	for (size_t i = 0; i < n; i++) { if (t[i] == '\n') uart_putc('\r'); uart_putc(t[i]); }
	if (!have_screen) return;
	for (const char *e = t + n; t < e;) {
		const char *l = memchr(t, '\n', e - t);
		screen_write(NR_VT, t, (l ? l : e) - t);
		if (!l) break;
		screen_write(NR_VT, "\r\n", 2); t = l + 1;
	}
}
static void put(const char *t) { out(t, strlen(t)); }
void rescue_input(const char *t, size_t n) { while (n-- && nkeys < sizeof(keys)) keys[nkeys++] = *t++; }
static char get_key(void)
{
	while (!nkeys) { uart_poll(); if (have_screen) keyboard_poll(); if (!nkeys) __asm__ volatile("dsb sy; wfi"); }
	char c = keys[0]; memmove(keys, keys + 1, --nkeys);
	return c;
}
/* Wypisuje i zatrzymuje się, gdy ekran jest pełny. */
static void __attribute__((format(printf, 1, 2))) say(const char *f, ...)
{
	char b[400];
	if (skip) return;
	va_list ap; va_start(ap, f); vsnprintf(b, sizeof(b), f, ap); va_end(ap);
	put(b);
	for (const char *p = b; *p; p++) lines += *p == '\n';
	if (!have_screen || lines < screen_rows - 2) return;
	put("\033[90m-- spacja: dalej, q: wystarczy --\033[0m");
	char c = get_key(); skip = c == 'q' || c == 3 || c == 27; nkeys = 0; lines = 0;
	put("\r\033[K");
}
/* ---- nazwy funkcji jądra (tabelę wpisuje zbuduj.sh) ---- */
struct ksym { u32 off, name; };
extern const struct ksym ksyms[]; extern const u32 nksyms; extern const char ksym_names[];
extern char _image_start[], _text_end[], _image_end[];
const char *ksym_find(u64 a, u64 *off)
{
	u32 lo = 0, hi = nksyms; u64 d = a - (u64)_image_start;
	if (a < (u64)_image_start || a >= (u64)_text_end || !hi) return NULL;
	while (hi - lo > 1) { u32 m = (lo + hi) / 2; if (ksyms[m].off <= d) lo = m; else hi = m; }
	if (off) *off = d - ksyms[lo].off;
	return ksym_names + ksyms[lo].name;
}
/* ---- polecenia ---- */
static u64 number(const char *t, bool *ok)
{
	char *e; u64 v = strtoul(t, &e, 0);
	*ok = *t && !*e;
	return v;
}
static struct task *task_by(const char *t)
{
	bool ok; u64 n = number(t, &ok);
	struct task *k = ok ? find_task(n) : NULL;
	if (!k) say(*t ? "Nie ma programu o numerze %s.\n" : "Podaj numer programu z listy „programy”.%s\n", t);
	return k;
}
static void c_stan(char *a, char *b)
{
	u64 up = ktime_ns() / NSEC_PER_SEC; extern u64 ext_pages;
	say("Jądro:        %s „%s”, wersja %s\n", KERNEL_NAME, KERNEL_CODENAME, VERSION_NAME);
	say("Działa od:    %lu godz. %lu min %lu s\n", up / 3600, up / 60 % 60, up % 60);
	say("Pamięć:       %lu MB, wolne %lu MB, pliki z dysku trzymane na zapas %lu MB\n", ram_size >> 20, free_pages_count >> 8, ext_pages >> 8);
	say("Programy:     %d, przełączeń między nimi: %lu\n", nr_tasks, nr_switches);
	if (current->tid) say("Działał:      %s (numer %d)\n", current->comm, current->tid); else say("Działał:      nikt, procesor czekał\n");
}
static void c_programy(char *a, char *b)
{
	struct task *t;
	say("\033[1mNumer  Stan      Pamięć  Procesor  Nazwa\033[0m\n");
	list_for_each(t, &all_tasks, all) {
		char s = *task_state_letter(t); u64 ms = (t->utime + t->stime) / NSEC_PER_MSEC;
		say("%5d  %s %6lu kB %6lu.%02lu s  %s%s\n", t->tid, s == 'R' ? "działa " : s == 'S' ? "czeka  " : s == 'D' ? "dysk   " : s == 'T' ? "wstrzym" : "koniec ",
			t->mm ? t->mm->rss * 4 : 0, ms / 1000, ms / 10 % 100, t->comm, t->mm ? "" : "  (część jądra)");
	}
}
static void c_zabij(char *a, char *b)
{
	struct task *t = task_by(a);
	if (!t) return;
	if (!t->mm) { say("To część jądra, nie da się jej zamknąć.\n"); return; }
	if (t->proc->tgid == 1) { say("To program startowy. Bez niego system nie może działać.\n"); return; }
	send_signal(t->proc, SIGKILL, NULL);
	say("Program %s zniknie, gdy wrócisz do systemu.\n", t->comm);
}
static void c_dziennik(char *a, char *b)
{
	static char buf[65536];
	bool ok; u64 want = number(a, &ok);
	size_t n = klog_read(buf, sizeof(buf), sizeof(buf)), i = n;
	for (u64 left = ok ? want : 30; i && left; ) { i--; if (i && buf[i - 1] == '\n') left--; }
	while (i < n && !skip) { size_t e = i; while (e < n && buf[e] != '\n') e++; say("%.*s\n", (int)min(e - i, 380UL), buf + i); i = e + 1; }
}
static void print_addr(u64 pc)
{
	u64 off; const char *nm = ksym_find(pc, &off);
	if (nm) say("  %016lx  %s+%lu\n", pc, nm, off); else say("  %016lx\n", pc);
}
static void c_slad(char *a, char *b)
{
	u64 *fp = __builtin_frame_address(0);
	if (*a) {
		struct task *t = task_by(a);
		if (!t) return;
		if (t != current) { say("%s czeka w jądrze w tym miejscu:\n", t->comm); print_addr(t->ctx.lr); fp = (u64 *)t->ctx.fp; }
	}
	for (int i = 0; i < 24 && (u64)fp > PAGE_OFFSET && !((u64)fp & 7); i++) {
		if (!ksym_find(fp[1], NULL)) break;
		print_addr(fp[1]);
		u64 *nx = (u64 *)fp[0];
		if (nx <= fp) break;
		fp = nx;
	}
}
static void dump(const u8 *p, u64 shown_at, u64 n)
{
	for (u64 i = 0; i < n && !skip; i += 16) {
		char l[100]; int k = snprintf(l, sizeof(l), "%lx  ", shown_at + i);
		for (int j = 0; j < 16; j++) k += snprintf(l + k, sizeof(l) - k, "%02x%s", p[i + j], j == 7 ? "  " : " ");
		l[k++] = ' ';
		for (int j = 0; j < 16; j++) l[k++] = p[i + j] >= 32 && p[i + j] < 127 ? p[i + j] : '.';
		l[k] = 0; say("%s\n", l);
	}
}
static void c_pamiec(char *a, char *b)
{
	bool ok, ok2; u64 at = number(a, &ok) & ~15UL, n = number(b, &ok2);
	if (!ok) { say("Podaj adres, na przykład: pamiec 0x%lx\n", (u64)_image_start); return; }
	dump((u8 *)at, at, ok2 ? min(n, 1UL << 20) : 128);
}
static void c_gdzie(char *a, char *b)
{
	bool ok; u64 at = number(a, &ok);
	if (ok && ksym_find(at, NULL)) print_addr(at); else say("Pod tym adresem nie ma kodu jądra.\n");
}
static void c_przerwania(char *a, char *b)
{
	const char *n; u64 c;
	say("\033[1mUrządzenie        Ile razy wołało procesor\033[0m\n");
	for (u32 i = 0; i < 288; i++) { n = NULL; c = irq_count(i, &n); if (n) say("%-16s  %lu\n", n, c); }
}
static void c_dysk(char *a, char *b) { ext_report(say); }
static void c_sektor(char *a, char *b)
{
	static u8 buf[SECTOR] __aligned(16);
	bool ok; u64 n = number(a, &ok); struct blkdev *d = blk_find(MKDEV(254, 0));
	if (!d) { say("Nie ma pendrive’a.\n"); return; }
	if (!ok || n >= d->sectors) { say("Podaj numer od 0 do %lu.\n", d->sectors - 1); return; }
	if (blk_rw(d, BLK_READ, n, buf, SECTOR)) { say("Nie udało się go odczytać.\n"); return; }
	dump(buf, n * SECTOR, SECTOR);
}
static void c_awaria(char *a, char *b)
{
	if (in_panic) { say("Jądro już się zepsuło.\n"); return; }
	if (strcmp(a, "tak")) { say("To naprawdę zepsuje jądro i zatrzyma system. Jeśli na pewno, wpisz: awaria tak\n"); return; }
	catching = rescue_active = false;
	*(volatile int *)0xdead0000UL = 1;
}
enum { STAY, BACK, OFF, RESTART };
static int leave;
static void c_wroc(char *a, char *b) { if (in_panic) say("Nie ma do czego wracać: jądro się zepsuło. Wpisz: restart albo wylacz\n"); else leave = BACK; }
static void c_wylacz(char *a, char *b) { leave = OFF; }
static void c_restart(char *a, char *b) { leave = RESTART; }
static void c_pomoc(char *a, char *b);
static const struct { const char *name, *arg, *what; void (*fn)(char *, char *); } cmds[] = {
	{ "stan", "", "pamięć, czas pracy, liczba programów", c_stan },
	{ "programy", "", "lista programów", c_programy },
	{ "zabij", " NUMER", "zamyka program", c_zabij },
	{ "dysk", "", "stan pendrive’a", c_dysk },
	{ "dziennik", " [ILE]", "ostatnie komunikaty jądra", c_dziennik },
	{ "przerwania", "", "jak często urządzenia wołały procesor", c_przerwania },
	{ "slad", " [NUMER]", "przez jakie funkcje jądra doszedł tu program", c_slad },
	{ "gdzie", " ADRES", "do której funkcji jądra należy adres", c_gdzie },
	{ "pamiec", " ADRES [ILE]", "zawartość pamięci", c_pamiec },
	{ "sektor", " NUMER", "zawartość kawałka pendrive’a", c_sektor },
	{ "awaria", "", "celowo psuje jądro, żeby zobaczyć, co się stanie", c_awaria },
	{ "wroc", "", "wraca do systemu", c_wroc },
	{ "restart", "", "uruchamia system od nowa", c_restart },
	{ "wylacz", "", "wyłącza system", c_wylacz },
	{ "pomoc", "", "ta lista", c_pomoc },
};
static void c_pomoc(char *a, char *b)
{
	for (u32 i = 0; i < ARRAY_SIZE(cmds); i++) {
		int w = strlen(cmds[i].name) + strlen(cmds[i].arg);
		say("  \033[1m%s\033[0m%s%*s%s\n", cmds[i].name, cmds[i].arg, 22 - w, "", cmds[i].what);
	}
}
static void run(char *l)
{
	char *w[3] = { "", "", "" }; int n = 0;
	while (n < 3) {
		while (*l == ' ') l++;
		if (!*l) break;
		w[n++] = l;
		while (*l && *l != ' ') l++;
		if (*l) *l++ = 0;
	}
	if (!n) return;
	lines = 0; skip = false;
	for (u32 i = 0; i < ARRAY_SIZE(cmds); i++) if (!strcmp(w[0], cmds[i].name)) {
		if (!rescue_save(back)) { catching = true; cmds[i].fn(w[1], w[2]); }
		else { skip = false; say("Tego nie da się odczytać: nic tam nie ma.\n"); }
		catching = false; return;
	}
	say("Nie znam polecenia „%s”. Lista: pomoc\n", w[0]);
}
/* Woła to panic() i kernel_fault(): jeśli zepsuło się polecenie konsoli, wracamy do niej. */
void rescue_catch(void) { if (rescue_active && catching) { catching = false; rescue_jump(back); } }

static void read_line(char *b, size_t size)
{
	static char hist[8][100]; static int nh;
	size_t n = 0; int at = nh; b[0] = 0;
	put("\033[1;31mratunek\033[0m> ");
	for (;;) {
		char c = get_key();
		if (c == '\r' || c == '\n') break;
		if (c == 3) { put("^C\n"); b[0] = 0; return; }
		if (c == 127 || c == 8) {
			if (!n) continue;
			while (n && (b[--n] & 0xc0) == 0x80) ;
			b[n] = 0; put("\b \b");
		} else if (c == 27) {		/* strzałki: ESC [ A albo ESC O A */
			if (!nkeys) continue;
			c = get_key(); if (c != '[' && c != 'O') continue;
			do c = get_key(); while (c == '[' || (c >= '0' && c <= ';'));
			if (c == 'A' && at > 0 && nh - at < 8) at--; else if (c == 'B' && at < nh) at++; else continue;
			strlcpy(b, at < nh ? hist[at % 8] : "", size); n = strlen(b);
			put("\r\033[K\033[1;31mratunek\033[0m> "); put(b);
		} else if ((u8)c >= 32 && n < size - 1) { b[n++] = c; b[n] = 0; out(&c, 1); }
	}
	put("\n");
	if (n && (!nh || strcmp(hist[(nh - 1) % 8], b))) strlcpy(hist[nh++ % 8], b, 100);
}
static void off_thread(void *arg) { disk_shutdown(); if (arg) machine_restart(); machine_power_off(); }

/* Po awarii: ekran z opisem błędu zostaje, dopóki ktoś nie naciśnie Entera. */
void rescue_after_panic(void)
{
	void *low = kstack_low;
	if (!rescue_ready) return;
	kstack_low = (void *)PAGE_OFFSET; rescue_active = true; nkeys = 0; irq_input_only(true);
	uart_early_puts("Enter otwiera konsolę ratunkową.\r\n");
	for (char c = 0; c != '\r' && c != '\n';) c = get_key();
	rescue_active = false; kstack_low = low;
	rescue();
}
void rescue(void)
{
	char l[100]; void *low = kstack_low;
	if (rescue_active || !rescue_ready) return;
	rescue_active = true; rescue_wanted = false; leave = STAY; nkeys = 0;
	kstack_low = (void *)PAGE_OFFSET;	/* entry.S pilnuje stosu zadania, a my możemy być na awaryjnym */
	irq_input_only(true); screen_rescue(true);
	put("\n\033[1mKonsola ratunkowa jądra\033[0m\n");
	put(in_panic ? "Jądro się zepsuło, ale można jeszcze sprawdzić dlaczego.\n" : "System stoi i czeka. Żeby do niego wrócić, wpisz: wroc\n");
	put("Lista poleceń: pomoc\n\n");
	while (!leave) { read_line(l, sizeof(l)); run(l); }
	if (in_panic) { if (leave == RESTART) machine_restart(); machine_power_off(); }
	if (leave != BACK && !kthread_create(off_thread, leave == RESTART ? current : NULL, "wylacz")) { put("Brakuje pamięci, żeby zapisać pliki. Zamknij najpierw jakiś program.\n"); leave = STAY; }
	put("\n"); screen_rescue(false); irq_input_only(false);
	kstack_low = low; current->acct_stamp = ktime_ns(); rescue_active = false;
}
