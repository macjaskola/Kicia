/* Kicia - ekran graficzny: zwykły kawałek pamięci, który emulator pokazuje w oknie (urządzenie ramfb). */
#include "fs.h"
#define FW_CFG 0x09020000UL
#define FW_DIR 0x19
enum { DMA_ERROR = 1, DMA_READ = 2, DMA_SELECT = 8, DMA_WRITE = 16 };
#define be16(x) __builtin_bswap16(x)
#define be32(x) __builtin_bswap32(x)
#define be64(x) __builtin_bswap64(x)

u16 screen_width, screen_height;
u32 *screen_fb;			/* piksele 0x00RRGGBB, wiersz po wierszu bez odstępów */

/* fw_cfg to skrytka, przez którą emulator podaje jądru ustawienia. Czytamy i piszemy ją
 * przez DMA: opis operacji leży w pamięci, a urządzenie dostaje tylko jego adres. */
static bool fw_dma(u32 ctl, void *buf, u32 len)
{
	static volatile struct { u32 ctl, len; u64 addr; } __aligned(16) d;
	d.len = be32(len); d.addr = be64(__pa(buf)); d.ctl = be32(ctl);
	dsb(sy);
	writeq(be64(__pa(&d)), (char *)__va(FW_CFG) + 16);
	for (u64 end = ktime_ns() + NSEC_PER_SEC; ktime_ns() < end;) {
		u32 c = be32(d.ctl);
		dmb(sy);
		if (c & DMA_ERROR) return false;
		if (!c) return true;
	}
	return false;
}
static int fw_find(const char *name)
{
	static struct { u32 size; u16 key, pad; char name[56]; } e;
	static u32 cnt;
	if (!fw_dma(FW_DIR << 16 | DMA_SELECT | DMA_READ, &cnt, 4)) return -1;
	for (u32 i = 0, n = be32(cnt); i < n && i < 1024; i++) {
		if (!fw_dma(DMA_READ, &e, sizeof(e))) return -1;
		if (!strncmp(e.name, name, sizeof(e.name))) return be16(e.key);
	}
	return -1;
}
/* Przydział daje najwyżej 4 MB w jednym kawałku, a duży ekran potrzebuje 16. Przy starcie
 * pamięć jest jeszcze prawie pusta, więc zbieramy bloki po 4 MB, aż kilka będzie leżało obok siebie. */
static struct page *alloc_big(size_t size)
{
	enum { ORDER = 10, STEP = 1 << ORDER, MAX = 32 };
	struct page *got[MAX], *base = NULL;
	int n = 0, need = DIV_ROUND_UP(size, PAGE_SIZE << ORDER);
	while (!base && n < MAX && (got[n] = alloc_pages(ORDER))) {
		n++;
		for (int i = 0; i < n && !base; i++) {
			int run = 0;
			for (int j = 0; j < n; j++) if (got[j] >= got[i] && got[j] < got[i] + need * STEP) run++;
			if (run == need) base = got[i];
		}
	}
	for (int i = 0; i < n; i++) if (!base || got[i] < base || got[i] >= base + need * STEP) free_pages(got[i], ORDER);
	return base;
}
static bool set_mode(int key, u32 w, u32 h)
{
	static struct { u64 addr; u32 fourcc, flags, width, height, stride; } __packed __aligned(8) cfg;
	struct page *p = alloc_big(w * h * 4UL);
	if (!p) return false;
	u32 *fb = page_address(p);
	memset(fb, 0, w * h * 4UL);
	cfg.addr = be64(page_to_pa(p));
	cfg.fourcc = be32(0x34325258);		/* "XR24": 32 bity na piksel */
	cfg.flags = 0; cfg.width = be32(w); cfg.height = be32(h); cfg.stride = be32(w * 4);
	if (!fw_dma((u32)key << 16 | DMA_SELECT | DMA_WRITE, &cfg, 28)) return false;
	screen_fb = fb; screen_width = w; screen_height = h;
	return true;
}
/* Okno emulatora na ekranie Retina pokazuje jeden piksel jądra jako jeden piksel ekranu,
 * więc 2560x1600 to ostre okno wielkości 1280x800 punktów. Zwykły monitor: ekran=1280x800. */
bool screen_init(void)
{
	char v[16], *e;
	u32 w = 2560, h = 1600;
	int key = fw_find("etc/ramfb");
	if (key < 0) return false;
	if (cmdline_get("ekran", v, sizeof(v))) {
		u32 a = strtoul(v, &e, 10), b = *e == 'x' ? strtoul(e + 1, NULL, 10) : 0;
		if (a >= 640 && a <= 3840 && b >= 480 && b <= 2160) { w = a & ~7u; h = b; }
	}
	if (set_mode(key, w, h) || set_mode(key, 1280, 800)) return true;
	printk("Ekran nie działa albo jest za mało pamięci.\n");
	return false;
}

/* ---- /dev/fb0: program rysuje wprost po pamięci obrazu ---- */
static size_t fb_size(void) { return screen_width * 4UL * screen_height; }
static struct page *fb_page(struct file *f, u64 i)
{
	if (i >= DIV_ROUND_UP(fb_size(), PAGE_SIZE)) return ERR_PTR(-EIO);
	struct page *p = virt_to_page(screen_fb) + i;
	get_page(p); return p;
}
static ssize_t fb_read(struct file *f, void *b, size_t n, loff_t *p)
{
	if (*p >= (loff_t)fb_size()) return 0;
	n = min(n, fb_size() - *p); memcpy(b, (char *)screen_fb + *p, n); *p += n; return n;
}
static ssize_t fb_write(struct file *f, const void *b, size_t n, loff_t *p)
{
	if (*p >= (loff_t)fb_size()) return n ? -ENOSPC : 0;
	n = min(n, fb_size() - *p); memcpy((char *)screen_fb + *p, b, n); *p += n; return n;
}
static loff_t fb_seek(struct file *f, loff_t o, int wh)
{
	if (wh == 1) o += f->pos; else if (wh == 2) o += fb_size(); else if (wh) return -EINVAL;
	return o < 0 ? -EINVAL : (f->pos = o);
}
static long fb_ioctl(struct file *f, u32 cmd, u64 arg)
{
	struct { u32 xres, yres, xvirt, yvirt, xoff, yoff, bpp, gray, color[4][3], nonstd, activate, height, width, rest[16]; } v = { 0 };
	struct { char id[16]; u64 start; u32 len, type, aux, visual; u16 step[3]; u32 line; u64 mmio; u32 mmio_len, accel; u16 cap, rez[2]; } x = { 0 };
	_Static_assert(sizeof(v) == 160 && sizeof(x) == 80, "fb");
	switch (cmd) {
	case 0x4600:					/* FBIOGET_VSCREENINFO */
		v.xres = v.xvirt = screen_width; v.yres = v.yvirt = screen_height; v.bpp = 32;
		for (int i = 0; i < 3; i++) { v.color[i][0] = 16 - 8 * i; v.color[i][1] = 8; }	/* 0x00RRGGBB */
		v.height = v.width = ~0u;
		return copy_to_user((void *)arg, &v, sizeof(v));
	case 0x4601: {					/* FBIOPUT_VSCREENINFO: rozmiaru nie zmieniamy */
		if (copy_from_user(&v, (void *)arg, sizeof(v))) return -EFAULT;
		return v.xres == screen_width && v.yres == screen_height && v.bpp == 32 ? 0 : -EINVAL; }
	case 0x4602:					/* FBIOGET_FSCREENINFO */
		strlcpy(x.id, "ramfb", sizeof(x.id)); x.start = __pa(screen_fb); x.len = fb_size(); x.visual = 2; x.line = screen_width * 4;
		return copy_to_user((void *)arg, &x, sizeof(x));
	case 0x4606: case 0x4611: return 0;		/* FBIOPAN_DISPLAY, FBIOBLANK */
	}
	return -ENOTTY;
}
void screen_dev_init(void)
{
	static const struct file_ops ops = { .read = fb_read, .write = fb_write, .llseek = fb_seek, .ioctl = fb_ioctl, .get_page = fb_page };
	/* Każda strona dostaje własny licznik, żeby odpięcie jej przez program nie zwolniło pamięci obrazu. */
	struct page *p = virt_to_page(screen_fb);
	for (size_t i = 0; i < DIV_ROUND_UP(fb_size(), PAGE_SIZE); i++) { p[i].refs = 1; p[i].freelist = NULL; p[i].dirty = 0; p[i].slab_size = 0; p[i].order = 0; }
	register_chrdev("fb0", 29, 0, 0600, &ops, NULL);
}
