/* Kicia - dziennik jądra i ekran błędu krytycznego. */
#include "fs.h"

#define KLOG_SIZE 65536
static char klog[KLOG_SIZE];
static size_t klog_head;	/* ile znaków zapisano od początku */
bool console_on_screen, console_quiet, in_panic;

static void emit(const char *s, size_t n)
{
	for (size_t i = 0; i < n; i++) klog[klog_head++ % KLOG_SIZE] = s[i];
	if (console_quiet && !in_panic) return;
	for (size_t i = 0; i < n; i++) { if (s[i] == '\n') uart_putc('\r'); uart_putc(s[i]); }
	if (console_on_screen && !in_panic) screen_log(s, n);
}
void printk(const char *fmt, ...)
{
	static bool line_start = true;
	char buf[512], ts[32];
	va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
	u64 us = ktime_ns() / 1000;
	int tl = snprintf(ts, sizeof(ts), "[%5lu.%06lu] ", us / 1000000, us % 1000000);
	for (char *p = buf; *p;) {
		char *nl = strchr(p, '\n');
		size_t l = nl ? (size_t)(nl - p + 1) : strlen(p);
		if (line_start) emit(ts, tl);
		emit(p, l);
		line_start = nl != NULL;
		p += l;
	}
}
size_t klog_size(void) { return klog_head < KLOG_SIZE ? klog_head : KLOG_SIZE; }
/* Kopiuje n znaków zaczynając from_end znaków przed końcem dziennika. */
size_t klog_read(char *dst, size_t n, size_t from_end)
{
	if (from_end > klog_size()) from_end = klog_size();
	if (n > from_end) n = from_end;
	size_t pos = klog_head - from_end;
	for (size_t i = 0; i < n; i++) dst[i] = klog[(pos + i) % KLOG_SIZE];
	return n;
}

static void backtrace(void)
{
	extern char _image_start[], _text_end[];
	u64 *fp = __builtin_frame_address(0);
	printk("Ślad wywołań (numer linii kodu pokaże: ./zbuduj.sh gdzie ADRES):\n");
	for (int i = 0; i < 16 && (u64)fp > PAGE_OFFSET && !((u64)fp & 7); i++) {
		u64 lr = fp[1];
		if (lr < (u64)_image_start || lr >= (u64)_text_end) break;
		u64 off = 0; const char *nm = ksym_find(lr, &off);
		printk("  %016lx %s+%lu\n", lr, nm ? nm : "?", off);
		u64 *nx = (u64 *)fp[0];
		if (nx <= fp) break;
		fp = nx;
	}
}
void panic(const char *fmt, ...)
{
	char buf[400];
	va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
	__asm__ volatile("msr daifset, #0xf");
	rescue_catch();
	if (!in_panic) {
		in_panic = true;
		printk("KICIA: BŁĄD JĄDRA: %s\n", buf);
		if (current) printk("Działał program: %s (pid %d)\n", current->comm, current->tid);
		backtrace();
		if (screen_width) screen_panic(buf);
	}
	char v[8];
	if (cmdline_get("panic", v, sizeof(v)) && !strcmp(v, "off")) machine_power_off();
	rescue_after_panic();
	for (;;) __asm__ volatile("wfi");
}

static const char *ec_name(u32 ec)
{
	switch (ec) {
	case 0x00: return "nieznana instrukcja";
	case 0x0e: return "niedozwolony stan procesora";
	case 0x20: case 0x21: return "skok pod zły adres";
	case 0x22: return "nierówny adres kodu";
	case 0x24: case 0x25: return "zły adres pamięci";
	case 0x26: return "nierówny stos";
	case 0x3c: return "pułapka (brk)";
	default: return "wyjątek procesora";
	}
}
void __noreturn kernel_fault(struct pt_regs *r, int kind)
{
	u64 esr = read_sysreg(esr_el1), far = read_sysreg(far_el1);
	rescue_catch();
	in_panic = false;
	if (kind == 2) printk("Skończył się stos jądra.\n");
	printk("pc=%016lx lr=%016lx sp=%016lx\nesr=%08lx far=%016lx pstate=%lx\n", r->pc, r->regs[30], r->sp, esr, far, r->pstate);
	for (int i = 0; i < 30; i += 3)
		printk("x%-2d=%016lx x%-2d=%016lx x%-2d=%016lx\n", i, r->regs[i], i + 1, r->regs[i + 1], i + 2, r->regs[i + 2]);
	u64 off = 0; const char *nm = ksym_find(r->pc, &off);
	panic("%s (adres %lx, kod %lx, funkcja %s+%lu)", kind == 2 ? "przepełniony stos jądra" : kind == 3 ? "błąd sprzętu (SError)" : ec_name(esr >> 26), far, r->pc, nm ? nm : "?", off);
}
