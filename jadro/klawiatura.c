/* Kicia - klawiatura (virtio-input). Zamienia naciśnięcia klawiszy na znaki dla terminala. */
#include "virtio.h"
#define QN 64
struct event { u16 type, code; u32 value; };
/* Kolejka zdarzeń: my podajemy puste miejsca (avail), urządzenie oddaje wypełnione (used).
 * Układ pasuje i do nowej, i do starej wersji virtio-mmio (used od nowej strony). */
struct queue {
	struct { u64 addr; u32 len; u16 flags, next; } desc[QN];
	struct { u16 flags, idx, ring[QN], pad; } avail;
	struct event ev[QN];
	struct { u16 flags, idx; struct { u32 id, len; } ring[QN]; } used __aligned(4096);
};
struct keyboard { char *base; struct queue *q; u16 seen; };

/* Kody klawiszy (evdev): 1-57 litery i cyfry w układzie amerykańskim, bez Shifta i z nim. */
static const char plain[] = "\0\0331234567890-=\177\tqwertyuiop[]\r\0asdfghjkl;'`\0\\zxcvbnm,./\0*\0 ";
static const char shifted[] = "\0\033!@#$%^&*()_+\177\tQWERTYUIOP{}\r\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0*\0 ";
enum { K_LCTRL = 29, K_LSHIFT = 42, K_RSHIFT = 54, K_LALT = 56, K_CAPS = 58, K_F1 = 59, K_F10 = 68, K_KP7 = 71, K_KPDOT = 83, K_102 = 86, K_F11 = 87, K_F12 = 88,
	K_KPENTER = 96, K_RCTRL = 97, K_KPSLASH = 98, K_RALT = 100, K_HOME = 102, K_UP, K_PGUP, K_LEFT, K_RIGHT, K_END, K_DOWN, K_PGDN, K_INS, K_DEL,
	K_LMETA = 125, K_RMETA = 126 };
static bool down[256], caps;
static u16 held;			/* klawisz, który się powtarza */
static struct timer repeat;

static void send(const char *s, size_t n) { if (rescue_active) rescue_input(s, n); else if (tty_screen && n) tty_input(tty_screen, s, n); }
static size_t utf8_put(char *o, u32 c)
{
	if (c < 0x80) { o[0] = c; return 1; }
	if (c < 0x800) { o[0] = 0xc0 | c >> 6; o[1] = 0x80 | (c & 63); return 2; }
	o[0] = 0xe0 | c >> 12; o[1] = 0x80 | (c >> 6 & 63); o[2] = 0x80 | (c & 63); return 3;
}
/* Prawy Alt: układ polski programisty. */
static u32 polish(char c, bool upper)
{
	static const struct { char key; u16 lo, up; } t[] = { { 'a', 0x105, 0x104 }, { 'c', 0x107, 0x106 }, { 'e', 0x119, 0x118 }, { 'l', 0x142, 0x141 },
		{ 'n', 0x144, 0x143 }, { 'o', 0xf3, 0xd3 }, { 's', 0x15b, 0x15a }, { 'x', 0x17a, 0x179 }, { 'z', 0x17c, 0x17b }, { 'u', 0x20ac, 0x20ac } };
	for (u32 i = 0; i < ARRAY_SIZE(t); i++) if (t[i].key == c) return upper ? t[i].up : t[i].lo;
	return 0;
}
static void key_press(u32 k)
{
	bool shift = down[K_LSHIFT] || down[K_RSHIFT], ctrl = down[K_LCTRL] || down[K_RCTRL];
	char o[16]; size_t n = 0;
	if (down[K_LMETA] || down[K_RMETA]) return;	/* skróty Maca, nie nasze */
	if ((down[K_LALT] || down[K_RALT]) && !ctrl && !rescue_active) {	/* Option+1..4: inny ekran, Option+0: konsola ratunkowa */
		if (k >= 2 && k < 2 + NR_VT) { vt_switch(k - 2); return; }
		if (k == 11) { rescue_wanted = true; return; }
	}
	if (shift && (k == K_PGUP || k == K_PGDN)) { screen_scrollback(k == K_PGUP ? -1 : 1); return; }
	if (down[K_LALT]) o[n++] = 27;
	if (k < sizeof(plain) - 1 || k == K_102) {
		char c = k == K_102 ? (shift ? '|' : '\\') : (shift ? shifted : plain)[k], low = k == K_102 ? 0 : plain[k];
		bool letter = low >= 'a' && low <= 'z', upper = letter && shift != caps;
		u32 pl;
		if (!c) return;
		if (letter) c = upper ? low - 32 : low;
		if (down[K_RALT] && !ctrl && (pl = polish(low, upper))) n += utf8_put(o + n, pl);
		else if (low == '\t' && shift) { memcpy(o + n, "\033[Z", 3); n += 3; }
		else {
			if (ctrl) {
				if (c == '\177') c = 8;
				else if (c == ' ' || low == '2') c = 0;
				else if (low == '/' || low == '-') c = 31;
				else if (low == '6') c = 30;
				else if (letter || (low >= '[' && low <= ']')) c = low & 31;
			}
			o[n++] = c;
		}
	} else if (k >= K_KP7 && k <= K_KPDOT) o[n++] = "789-456+1230."[k - K_KP7];
	else if (k == K_KPENTER) o[n++] = '\r';
	else if (k == K_KPSLASH) o[n++] = '/';
	else {
		int num = 0; char arrow = 0;
		switch (k) {
		case K_UP: arrow = 'A'; break; case K_DOWN: arrow = 'B'; break;
		case K_RIGHT: arrow = 'C'; break; case K_LEFT: arrow = 'D'; break;
		case K_HOME: num = 1; break; case K_INS: num = 2; break; case K_DEL: num = 3; break;
		case K_END: num = 4; break; case K_PGUP: num = 5; break; case K_PGDN: num = 6; break;
		case K_F11: num = 23; break; case K_F12: num = 24; break;
		default:
			if (k < K_F1 || k > K_F10) return;
			if (k < K_F1 + 5) { n += snprintf(o + n, 8, "\033[[%c", 'A' + k - K_F1); goto out; }
			num = 17 + k - K_F1 - 5;
		}
		if (arrow && ctrl) n += snprintf(o + n, 8, "\033[1;5%c", arrow);	/* skok o słowo */
		else if (arrow) n += snprintf(o + n, 8, "\033%c%c", screen_app_cursor() ? 'O' : '[', arrow);
		else n += snprintf(o + n, 8, "\033[%d~", num);
	}
out:
	screen_scrollback(0);
	send(o, n);
}
/* ---- /dev/input/event0: osobno wciśnięcie i puszczenie klawisza, dla gier ----
 * Program może zabrać klawiaturę dla siebie (EVIOCGRAB); oddaje ją najpóźniej przy zamknięciu pliku. */
struct input_event { s64 sec, usec; u16 type, code; s32 value; };
struct client { struct list_head list; struct input_event ev[128]; u32 rd, wr; struct wait_queue wq; };
static LIST_HEAD(clients); static struct client *grab;
static void client_put(struct client *c, u16 type, u16 code, s32 value)
{
	u64 t = realtime_ns();
	c->ev[c->wr++ % ARRAY_SIZE(c->ev)] = (struct input_event){ t / NSEC_PER_SEC, t % NSEC_PER_SEC / 1000, type, code, value };
}
static void clients_key(u32 k, u32 value)
{
	struct client *c;
	list_for_each(c, &clients, list) {
		if (grab && c != grab) continue;
		if (c->wr - c->rd > ARRAY_SIZE(c->ev) - 3) { c->rd = c->wr; client_put(c, 0, 3, 0); }	/* SYN_DROPPED: nikt nie czyta */
		client_put(c, 1, k, value); client_put(c, 0, 0, 0); wake_up(&c->wq);
	}
}
static int ev_open(struct inode *i, struct file *f)
{
	struct client *c = kzalloc(sizeof(*c));
	if (!c) return -ENOMEM;
	wait_queue_init(&c->wq); list_add_tail(&c->list, &clients); f->priv = c;
	return 0;
}
static void ev_release(struct file *f) { struct client *c = f->priv; if (grab == c) grab = NULL; list_del(&c->list); kfree(c); }
static ssize_t ev_read(struct file *f, void *b, size_t n, loff_t *p)
{
	struct client *c = f->priv; size_t o = 0; long r;
	if (n < sizeof(c->ev[0])) return -EINVAL;
	if (c->rd == c->wr) {
		if (f->flags & O_NONBLOCK) return -EAGAIN;
		if ((r = wait_event_interruptible(c->wq, c->rd != c->wr))) return r;
	}
	for (; c->rd != c->wr && o + sizeof(c->ev[0]) <= n; o += sizeof(c->ev[0])) memcpy((char *)b + o, &c->ev[c->rd++ % ARRAY_SIZE(c->ev)], sizeof(c->ev[0]));
	return o;
}
static u32 ev_poll(struct file *f, struct poll_table *pt) { struct client *c = f->priv; poll_wait(&c->wq, pt); return c->rd != c->wr ? POLLIN | POLLRDNORM : 0; }
static long ev_ioctl(struct file *f, u32 cmd, u64 arg)
{
	struct client *c = f->priv; u32 nr = cmd & 0xffff, len = min((u32)(cmd >> 16 & 0x3fff), 96u); u8 bits[96] = { 0 };
	switch (nr) {
	case 0x4501: return put_user(0x010001, (int *)arg);			/* EVIOCGVERSION */
	case 0x4502: { u16 id[4] = { 6, 0, 0, 1 }; return copy_to_user((void *)arg, id, sizeof(id)); }	/* EVIOCGID */
	case 0x4506: strlcpy((char *)bits, "klawiatura", sizeof(bits)); len = min(len, 11u); break;	/* EVIOCGNAME */
	case 0x4518: for (u32 k = 0; k < ARRAY_SIZE(down); k++) if (down[k]) bits[k / 8] |= 1 << k % 8; break;	/* EVIOCGKEY: co jest teraz wciśnięte */
	case 0x4520: bits[0] = 3; break;					/* EVIOCGBIT(0): SYN i KEY */
	case 0x4521: for (u32 k = 1; k <= K_RMETA; k++) bits[k / 8] |= 1 << k % 8; break;	/* EVIOCGBIT(EV_KEY) */
	case 0x4590:								/* EVIOCGRAB */
		if (arg) { if (grab) return -EBUSY; grab = c; held = 0; timer_cancel(&repeat); }
		else { if (grab != c) return -EINVAL; grab = NULL; }
		return 0;
	default: if (nr >= 0x4522 && nr < 0x4540) break; return -ENOTTY;	/* innych zdarzeń nie ma */
	}
	return copy_to_user((void *)arg, bits, len) ? -EFAULT : (long)len;
}
static const struct file_ops ev_ops = { .open = ev_open, .release = ev_release, .read = ev_read, .poll = ev_poll, .ioctl = ev_ioctl };

static void repeat_fn(struct timer *t)
{
	if (!held || !down[held]) return;
	key_press(held);
	timer_mod(t, ktime_ns() + NSEC_PER_SEC / 30);
}
static void key_event(u32 k, u32 value)
{
	/* value: 0 puszczony, 1 naciśnięty, 2 powtórzenie (pomijamy, powtarzamy sami) */
	if (k >= ARRAY_SIZE(down) || value > 1 || down[k] == value) return;
	down[k] = value;
	random_mix(ktime_ns() ^ (u64)k << 56);
	/* Puszczenie dochodzi do gry nawet podczas przerwy w konsoli ratunkowej, żeby klawisz się nie zaciął. */
	if ((!rescue_active || !value) && !list_empty(&clients)) clients_key(k, value);
	if (grab && !rescue_active) {
		if (value && k == 11 && (down[K_LALT] || down[K_RALT]) && !down[K_LCTRL] && !down[K_RCTRL]) rescue_wanted = true;
		if (k == K_CAPS && value) caps = !caps;
		return;
	}
	if (!value) { if (held == k) { held = 0; timer_cancel(&repeat); } return; }
	switch (k) {
	case K_CAPS: caps = !caps; return;
	case K_LSHIFT: case K_RSHIFT: case K_LCTRL: case K_RCTRL: case K_LALT: case K_RALT: case K_LMETA: case K_RMETA: return;
	}
	key_press(k);
	if (rescue_active) return;			/* zegar wtedy stoi */
	held = k; timer_mod(&repeat, ktime_ns() + 400 * NSEC_PER_MSEC);
}
static void keyboard_irq(void *arg)
{
	struct keyboard *kb = arg; struct queue *q = kb->q;
	writel(readl(kb->base + R_IRQ_STATUS), kb->base + R_IRQ_ACK);
	bool any = false;
	while (kb->seen != *(volatile u16 *)&q->used.idx) {
		dmb(ish);
		u32 id = q->used.ring[kb->seen++ % QN].id % QN;
		struct event e = q->ev[id];
		if (e.type == 1) key_event(e.code, e.value);
		q->avail.ring[q->avail.idx % QN] = id;
		dmb(ish);
		*(volatile u16 *)&q->avail.idx = q->avail.idx + 1;
		any = true;
	}
	if (any) { dsb(sy); writel(0, kb->base + R_NOTIFY); }
}
static struct keyboard *kbs[4]; static int nkbs;
void keyboard_poll(void) { for (int i = 0; i < nkbs; i++) keyboard_irq(kbs[i]); }
/* Czy urządzenie ma zwykłe klawisze (np. A)? Tablet i mysz też są "input", ale ich nie ma. */
static bool has_letters(char *b)
{
	writeb(0x11, b + R_CONFIG); writeb(1, b + R_CONFIG + 1);	/* spis kodów zdarzeń typu "klawisz" */
	return readb(b + R_CONFIG + 2) > 3 && readb(b + R_CONFIG + 8 + 30 / 8) & 1 << 30 % 8;
}
static bool keyboard_start(char *b, int irq)
{
	u32 ver = readl(b + R_VERSION);
	struct page *pg;
	struct keyboard *kb;
	writel(0, b + R_STATUS);
	writel(1 | 2, b + R_STATUS);				/* widzę urządzenie, umiem je obsłużyć */
	if (!has_letters(b)) { writel(0, b + R_STATUS); return false; }
	if (virtio_hello(b, 0) < 0) goto bad;
	writel(0, b + R_QUEUE_SEL);
	if (readl(b + R_QUEUE_MAX) < QN) goto bad;
	_Static_assert(sizeof(struct queue) == 2 * PAGE_SIZE, "queue");
	pg = alloc_pages(1); kb = kzalloc(sizeof(*kb));
	if (!pg || !kb) goto bad;
	struct queue *q = page_address(pg);
	memset(q, 0, sizeof(*q));
	for (int i = 0; i < QN; i++) {
		q->desc[i].addr = __pa(&q->ev[i]); q->desc[i].len = sizeof(struct event); q->desc[i].flags = 2;	/* pisze urządzenie */
		q->avail.ring[i] = i;
	}
	q->avail.idx = QN;
	kb->base = b; kb->q = q;
	dsb(sy);
	virtio_queue(b, QN, q->desc, &q->avail, &q->used);
	irq_register(irq, keyboard_irq, kb, "klawiatura"); irq_is_input(irq);
	if (nkbs < ARRAY_SIZE(kbs)) kbs[nkbs++] = kb;
	writel(1 | 2 | 4 | (ver >= 2 ? 8 : 0), b + R_STATUS);	/* gotowe do pracy */
	writel(0, b + R_NOTIFY);
	return true;
bad:
	writel(128, b + R_STATUS);
	return false;
}
void keyboard_init(void)
{
	bool found = false;
	timer_setup(&repeat, repeat_fn, NULL);
	for (int i = 0; i < VIRTIO_SLOTS; i++) {
		char *b = VIRTIO_SLOT(i);
		if (readl(b + R_MAGIC) == 0x74726976 && readl(b + R_DEVICE) == 18) found |= keyboard_start(b, VIRTIO_IRQ + i);
	}
	if (found) register_chrdev("input/event0", 13, 64, 0600, &ev_ops, NULL); else printk("Nie widzę klawiatury.\n");
}
