/* Kicia - terminal: składanie linii, echo, klawisze sterujące, grupy pierwszoplanowe.
 *
 * Droga znaku: klawiatura albo port szeregowy -> tty_input -> rx -> bufor ib -> tty_read.
 * W trybie kanonicznym program dostaje całe linie; "line" pokazuje, dokąd sięgają gotowe.
 * tty_input działa w przerwaniu, więc nic tu nie zasypia poza tty_read, tty_write i ioctl. */
#include "fs.h"

/* Rzadsze stałe, których nie ma w uapi.h. */
#define IUTF8 0040000
#define IMAXBEL 0020000
#define OLCUC 0002
#define ONOCR 0020
#define ONLRET 0040
#define XTABS 0014000
#define CBAUD 0010017
#define B38400 0000017
#define B115200 0010002
#define CS8 0000060
#define CREAD 0000200
#define HUPCL 0002000
#define CLOCAL 0004000
#define VDISCARD 13
#define TCSBRKP 0x5425
#define TIOCEXCL 0x540C
#define TIOCNXCL 0x540D
#define TIOCSTI 0x5412
#define TIOCMGET 0x5415
#define TIOCMBIS 0x5416
#define TIOCMBIC 0x5417
#define TIOCMSET 0x5418
#define TIOCGSOFTCAR 0x5419
#define TIOCSSOFTCAR 0x541A
#define TIOCGSERIAL 0x541E
#define TIOCSSERIAL 0x541F
#define TIOCSETD 0x5423
#define TIOCGETD 0x5424
#define TIOCGDEV 0x80045432
#define TCGETS2 0x802C542A
#define TCSETS2 0x402C542B
#define TCSETSW2 0x402C542C
#define TCSETSF2 0x402C542D
struct termios2 { struct termios t; u32 ispeed, ospeed; };
_Static_assert(sizeof(struct termios) == 36 && sizeof(struct termios2) == 44, "termios");

#define IBUF 4096		/* potęga dwójki */
#define C_EOL 0x100		/* ten znak kończy linię */
#define C_EOF 0x200		/* ^D: koniec bez znaku */

struct tty {
	struct termios tio;
	struct winsize ws;
	void (*out)(struct tty *t, const char *s, size_t n);
	u32 dev; bool vt;		/* numer urządzenia; czy to ekran */
	s32 sid, pgrp;			/* sesja i grupa pierwszoplanowa, 0 = brak */
	u32 gen;			/* ile razy terminal się rozłączył */
	u16 ib[IBUF];			/* wejście: znak + C_EOL/C_EOF */
	u32 rd, wr;			/* liczniki, które tylko rosną */
	u32 line, lstart;		/* koniec gotowych linii; początek linii, którą czyta program */
	bool lnext;			/* było ^V: następny znak dosłownie */
	bool stopped;			/* ^S */
	bool busy;			/* ktoś jest w trakcie pisania */
	u32 col, ccol;			/* kolumna kursora; kolumna, w której zaczęło się wpisywanie */
	char ob[512]; u32 on;		/* wyjście czekające na wysłanie (przy ^S także echo) */
	struct wait_queue rq, wq;
	int kdmode, kbmode;
	struct tty_file *holder;	/* kto włączył grafikę; gdy zniknie, wraca tekst */
	struct pty *pty;		/* pseudoterminal, NULL = prawdziwy */
};
static void text_mode(struct tty *t);
static struct tty serial, vts[NR_VT];

/* Pseudoterminal: terminal, którego "ekranem i klawiaturą" jest inny program, np. script albo tmux.
 * Ten program trzyma /dev/ptmx, a uruchomione w środku polecenia widzą zwykły terminal /dev/pts/N. */
struct pty {
	struct tty t;
	int n, slaves;			/* numer; ile otwartych plików /dev/pts/N */
	bool master, locked, closed;	/* /dev/ptmx otwarte; przed unlockpt; ostatni plik /dev/pts/N zamknięty */
	u32 mrd, mwr; struct wait_queue mrq, mwq;	/* kto czeka na czytanie i pisanie w /dev/ptmx */
	char mb[4096];			/* co polecenia wypisały; potęga dwójki */
};
#define PTY_ROOM 2560			/* tyle zajmie najwyżej 256 znaków po przeróbkach i zaległe echo */
static u32 pty_room(struct pty *p) { return sizeof(p->mb) - (p->mwr - p->mrd); }
struct tty *tty_serial = &serial, *tty_screen = vts;
struct tty *tty_vt(int n) { return &vts[n]; }
/* Program, który sam rysuje na ekranie (KD_GRAPHICS), trzyma go, dopóki nie skończy. */
static u32 switches; static struct wait_queue switched = WAIT_QUEUE_INIT(switched);
void vt_switch(int n)
{
	if (n < 0 || n >= NR_VT || tty_screen == &vts[n] || tty_screen->kdmode == 1) return;
	if (!screen_show(n, vts[n].kdmode == 1)) return;
	tty_screen = &vts[n]; switches++; wake_up(&switched);
}

/* Otwarty plik terminala. Po rozłączeniu sesji stare pliki przestają działać;
 * wyjątkiem jest /dev/console, bo trzyma go program startowy. */
struct tty_file { struct tty *t; u32 gen; bool console; u32 seen; };	/* seen: ile zmian ekranu ten plik już widział */
static bool hung(struct tty_file *f) { return !f->console && f->gen != f->t->gen; }

/* ---- wyjście ---- */
static void serial_out(struct tty *t, const char *s, size_t n) { while (n--) uart_putc(*s++); }
static void vt_out(struct tty *t, const char *s, size_t n) { screen_write(t - vts, s, n); }
static void pty_out(struct tty *t, const char *s, size_t n)
{
	struct pty *p = t->pty;
	while (n-- && pty_room(p)) p->mb[p->mwr++ % sizeof(p->mb)] = *s++;	/* zabraknąć miejsca może tylko dla echa */
	wake_up(&p->mrq);
}
static bool out_ready(struct tty *t) { return !t->stopped && (!t->pty || pty_room(t->pty) >= PTY_ROOM); }

static void flush_out(struct tty *t)
{
	if (t->stopped || !t->on) return;
	u32 n = t->on; t->on = 0;
	t->out(t, t->ob, n);
}
static void put(struct tty *t, char c)
{
	if (t->on == sizeof(t->ob)) { if (t->stopped) return; flush_out(t); }
	t->ob[t->on++] = c;
}
static bool is_ctl(u8 c) { return c < 32 || c == 127; }
static bool is_cont(struct tty *t, u8 c) { return (t->tio.c_iflag & IUTF8) && (c & 0xc0) == 0x80; }

/* Znak na wyjście po przeróbkach z c_oflag. Pilnuje kolumny, bez niej nie da się skasować tabulatora. */
static void out_char(struct tty *t, u8 c)
{
	u32 o = t->tio.c_oflag;
	if (!(o & OPOST)) { put(t, c); return; }
	switch (c) {
	case '\n':
		if (o & (ONLCR | ONLRET)) t->col = 0;
		if (o & ONLCR) put(t, '\r');
		t->ccol = t->col; break;
	case '\r':
		if ((o & ONOCR) && !t->col) return;
		if (o & OCRNL) { c = '\n'; if (!(o & ONLRET)) break; }
		t->col = t->ccol = 0; break;
	case '\t': {
		u32 s = 8 - (t->col & 7);
		t->col += s;
		if ((o & XTABS) == XTABS) { while (s--) put(t, ' '); return; }
		break; }
	case '\b': if (t->col) t->col--; break;
	default:
		if (is_ctl(c)) break;
		if ((o & OLCUC) && c >= 'a' && c <= 'z') c -= 32;
		if (!is_cont(t, c)) t->col++;
	}
	put(t, c);
}
static void echo(struct tty *t, u8 c)
{
	if ((t->tio.c_lflag & ECHOCTL) && is_ctl(c) && c != '\t') { out_char(t, '^'); out_char(t, c ^ 64); }
	else out_char(t, c);
}
static void rub_out(struct tty *t, u32 n) { while (n--) { out_char(t, '\b'); out_char(t, ' '); out_char(t, '\b'); } }
static void output_start(struct tty *t)
{
	if (!t->stopped) return;
	t->stopped = false;
	flush_out(t);
	wake_up(&t->wq);
}

/* ---- wejście ---- */
static bool canon(struct tty *t) { return t->tio.c_lflag & ICANON; }
static bool readable(struct tty *t) { return t->rd != (canon(t) ? t->line : t->wr); }
static bool is_key(struct tty *t, int which, u8 c) { return c && t->tio.c_cc[which] == c; }
static void flush_in(struct tty *t) { t->rd = t->line = t->lstart = t->wr; t->lnext = false; }

/* Ostatnie miejsce w buforze jest dla końca linii, żeby za długą linię dało się zatwierdzić. */
static bool room(struct tty *t, bool eol)
{
	if (t->wr - t->rd < IBUF - 1 + eol) return true;
	if (t->tio.c_iflag & IMAXBEL) put(t, '\a');
	return false;
}
static void store(struct tty *t, u16 c) { t->ib[t->wr++ % IBUF] = c; }
static void echo_start(struct tty *t) { if (t->wr == t->line) t->ccol = t->col; }

/* ^C, ^\ i ^Z */
static void signal_key(struct tty *t, int sig, u8 c)
{
	if (!(t->tio.c_lflag & NOFLSH)) { flush_in(t); if (t->stopped) t->on = 0; }
	if (t->pgrp) kill_pgrp(t->pgrp, sig, NULL);
	if (t->tio.c_iflag & IXON) output_start(t);
	if (t->tio.c_lflag & ECHO) echo(t, c);
}

/* Kasowanie tabulatora: cofamy się tam, gdzie kursor był przed nim. */
static void erase_tab(struct tty *t)
{
	u32 col = 0; bool after_tab = false;
	for (u32 i = t->wr; i != t->line;) {
		u8 c = t->ib[--i % IBUF];
		if (c == '\t') { after_tab = true; break; }
		if (is_ctl(c)) { if (t->tio.c_lflag & ECHOCTL) col += 2; } else if (!is_cont(t, c)) col++;
	}
	if (!after_tab) col += t->ccol;
	for (u32 n = 8 - (col & 7); n; n--) out_char(t, '\b');
}
static void erase(struct tty *t, int key, u8 key_char)
{
	u32 l = t->tio.c_lflag; bool word = false;
	if (t->wr == t->line) return;
	if (key == VKILL && (l & (ECHO | ECHOE | ECHOK | ECHOKE)) != (ECHO | ECHOE | ECHOK | ECHOKE)) {
		t->wr = t->line;
		if (l & ECHO) { echo(t, key_char); if (l & ECHOK) out_char(t, '\n'); }
		return;
	}
	while (t->wr != t->line) {
		u32 h = t->wr; u8 c;
		do c = t->ib[--h % IBUF]; while (is_cont(t, c) && h != t->line);	/* cały znak UTF-8 */
		if (key == VWERASE) {
			bool alnum = (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z') || c == '_' || c >= 0x80;
			if (alnum) word = true; else if (word) break;
		}
		t->wr = h;
		if (l & ECHO) {
			if (key == VERASE && !(l & ECHOE)) echo(t, key_char);
			else if (c == '\t') erase_tab(t);
			else rub_out(t, !is_ctl(c) ? 1 : (l & ECHOCTL) ? 2 : 0);
		}
		if (key == VERASE) break;
	}
}

static void rx(struct tty *t, u8 c)
{
	u32 l = t->tio.c_lflag, i = t->tio.c_iflag;
	bool ext = l & IEXTEN, literal = t->lnext;
	if (i & ISTRIP) c &= 0x7f;
	t->lnext = false;
	if (!literal) {
		if (i & IXON) {
			if (is_key(t, VSTART, c) && (t->stopped || !is_key(t, VSTOP, c))) { output_start(t); return; }
			if (is_key(t, VSTOP, c)) { t->stopped = true; return; }
		}
		if (l & ISIG) {
			int s = is_key(t, VINTR, c) ? SIGINT : is_key(t, VQUIT, c) ? SIGQUIT : is_key(t, VSUSP, c) ? SIGTSTP : 0;
			if (s) { signal_key(t, s, c); return; }
		}
		if ((i & (IXON | IXANY)) == (IXON | IXANY)) output_start(t);
		if (c == '\r') { if (i & IGNCR) return; if (i & ICRNL) c = '\n'; }
		else if (c == '\n' && (i & INLCR)) c = '\r';
	}
	if ((l & ICANON) && !literal) {
		if (is_key(t, VERASE, c)) { erase(t, VERASE, c); return; }
		if (is_key(t, VKILL, c)) { erase(t, VKILL, c); return; }
		if (ext && is_key(t, VWERASE, c)) { erase(t, VWERASE, c); return; }
		if (ext && is_key(t, VLNEXT, c)) {
			t->lnext = true;
			if ((l & (ECHO | ECHOCTL)) == (ECHO | ECHOCTL)) { echo_start(t); out_char(t, '^'); out_char(t, '\b'); }
			return;
		}
		if (ext && (l & ECHO) && is_key(t, VREPRINT, c)) {
			echo(t, c); out_char(t, '\n');
			for (u32 k = t->line; k != t->wr; k++) echo(t, t->ib[k % IBUF]);
			return;
		}
		bool eof = c != '\n' && is_key(t, VEOF, c);
		if (c == '\n' || eof || is_key(t, VEOL, c) || (ext && is_key(t, VEOL2, c))) {
			if (!room(t, true)) return;
			if (c == '\n') { if (l & (ECHO | ECHONL)) out_char(t, c); }
			else if (!eof && (l & ECHO)) { echo_start(t); echo(t, c); }
			store(t, eof ? C_EOF : c | C_EOL);
			t->line = t->wr;
			return;
		}
	}
	if (!room(t, false)) return;
	if (l & ECHO) {
		if (c == '\n') out_char(t, c); else { echo_start(t); echo(t, c); }
	}
	store(t, c);
}
void tty_input(struct tty *t, const char *b, size_t n)
{
	if (!t || !t->out) return;
	while (n--) rx(t, *b++);
	flush_out(t);
	if (readable(t)) wake_up(&t->rq);
}

/* ---- sesje i grupy ---- */
static bool leader(void) { return current->proc->sid == current->proc->tgid; }
static void take_ctty(struct tty *t) { t->sid = current->proc->sid; t->pgrp = current->proc->pgid; current->proc->tty = t; }
static void detach_session(struct tty *t)
{
	struct task *k;
	if (t->sid) list_for_each(k, &all_tasks, all) if (k->proc->sid == t->sid && k->proc->tty == t) k->proc->tty = NULL;
	t->sid = t->pgrp = 0;
}
/* 0 = bieżący program może używać terminala. Program w tle dostaje sygnał i błąd. */
static int bg_check(struct tty *t, int sig)
{
	struct process *p = current->proc;
	if (p->tty != t || !t->pgrp || p->pgid == t->pgrp) return 0;
	if (signal_ignored(current, sig)) return sig == SIGTTIN ? -EIO : 0;
	if (is_orphaned_pgrp(p->pgid)) return -EIO;
	kill_pgrp(p->pgid, sig, NULL);
	return -ERESTARTSYS;
}
static void hangup(struct tty *t)
{
	s32 fg = t->pgrp;
	t->gen++;
	detach_session(t);
	flush_in(t); t->on = 0; t->stopped = false;
	if (fg) { kill_pgrp(fg, SIGHUP, NULL); kill_pgrp(fg, SIGCONT, NULL); }
	wake_up(&t->rq); wake_up(&t->wq);
}
void tty_hangup_session(struct process *p)
{
	struct tty *t = p->tty;
	if (t && t->sid == p->sid) {
		if (!t->pty) hangup(t);
		else { if (t->pgrp) kill_pgrp(t->pgrp, SIGHUP, NULL); detach_session(t); }	/* pseudoterminal działa dalej */
	}
	p->tty = NULL;
}
void tty_set_size(struct tty *t, u16 rows, u16 cols, u16 xpix, u16 ypix)
{
	struct winsize w = { rows, cols, xpix, ypix };
	if (!memcmp(&w, &t->ws, sizeof(w))) return;
	t->ws = w;
	if (t->pgrp) kill_pgrp(t->pgrp, SIGWINCH, NULL);
}
u64 tty_devnum(struct tty *t) { return t ? t->dev : 0; }
s32 tty_fg_pgrp(struct tty *t) { return t && t->pgrp ? t->pgrp : -1; }

/* ---- czytanie i pisanie ---- */
/* Przepisuje najwyżej jedną linię. false = było tylko ^D po już przeczytanym tekście. */
static bool take_line(struct tty *t, u8 *d, size_t n, size_t *got)
{
	size_t k = 0; bool ok = true;
	while (t->rd != t->line && k < n) {
		bool start = t->rd == t->lstart;
		u16 c = t->ib[t->rd++ % IBUF];
		if (c & C_EOF) { t->lstart = t->rd; ok = k || start; break; }
		d[k++] = c;
		if (c & C_EOL) { t->lstart = t->rd; break; }
	}
	if (t->rd == t->line) t->lstart = t->rd;
	*got = k;
	return ok;
}
static ssize_t tty_read(struct file *f, void *buf, size_t n, loff_t *pos)
{
	struct tty_file *tf = f->priv; struct tty *t = tf->t;
	struct wait_entry e = { .task = current };
	size_t got = 0; int r = 0; u64 dl = ~0UL; bool armed = false;
	while (n) {
		if (hung(tf)) break;
		if (!tf->console && (r = bg_check(t, SIGTTIN))) break;
		u8 vmin = t->tio.c_cc[VMIN]; u64 vtime = t->tio.c_cc[VTIME] * 100 * NSEC_PER_MSEC;
		if (readable(t)) {
			if (canon(t)) {
				size_t k;
				if (!take_line(t, (u8 *)buf + got, n - got, &k)) continue;
				got += k; break;
			}
			while (t->rd != t->wr && got < n) ((u8 *)buf)[got++] = t->ib[t->rd++ % IBUF];
			if (got == n || got >= vmin) break;
			dl = vtime ? ktime_ns() + vtime : ~0UL;
			continue;
		}
		if (!canon(t)) {
			if (!vmin && !vtime) break;
			if (!vmin && !armed) { armed = true; dl = ktime_ns() + vtime; }
			if (ktime_ns() >= dl) break;
		}
		if (f->flags & O_NONBLOCK) { r = -EAGAIN; break; }
		if (signal_pending()) { r = -ERESTARTSYS; break; }
		wait_add(&t->rq, &e);
		sleep_until(dl);
		wait_del(&e);
	}
	if (got && t->pty) wake_up(&t->pty->mwq);
	return got ? got : r;
}

/* Pisanie na port szeregowy bywa powolne, a jądro nie przyjmuje w tym czasie przerwań.
 * Dlatego co kilka milisekund robimy krótką przerwę, żeby zadziałało np. ^C. */
static ssize_t tty_write(struct file *f, const void *buf, size_t n, loff_t *pos)
{
	struct tty_file *tf = f->priv; struct tty *t = tf->t; const u8 *s = buf;
	size_t i = 0; int r = 0; u64 since = ktime_ns();
	if (hung(tf)) return -EIO;
	if (!tf->console && (t->tio.c_lflag & TOSTOP) && (r = bg_check(t, SIGTTOU))) return r;
	if ((t->busy || !out_ready(t)) && (f->flags & O_NONBLOCK)) return -EAGAIN;
	if ((r = wait_event_interruptible(t->wq, !t->busy))) return r;
	t->busy = true;
	while (i < n) {
		if (!out_ready(t)) {
			if (f->flags & O_NONBLOCK) { r = -EAGAIN; break; }
			if ((r = wait_event_interruptible(t->wq, out_ready(t) || hung(tf)))) break;
		}
		if (hung(tf)) { r = -EIO; break; }
		size_t e = min(n, i + 256);
		if (t->tio.c_oflag & OPOST) while (i < e) out_char(t, s[i++]);
		else while (i < e) put(t, s[i++]);
		flush_out(t);
		if (i < n && ktime_ns() - since > 5 * NSEC_PER_MSEC) {
			if (signal_pending()) { r = -ERESTARTSYS; break; }
			sleep_until(ktime_ns() + 20 * NSEC_PER_USEC);
			since = ktime_ns();
		}
	}
	t->busy = false;
	if (!list_empty(&t->wq.waiters) && out_ready(t)) wake_up(&t->wq);
	return i ? i : r;
}
static u32 tty_poll(struct file *f, struct poll_table *pt)
{
	struct tty_file *tf = f->priv; struct tty *t = tf->t; u32 m = 0;
	poll_wait(&t->rq, pt); poll_wait(&t->wq, pt);
	if (hung(tf)) return POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM | POLLERR | POLLHUP;
	u32 need = !canon(t) && !t->tio.c_cc[VTIME] ? max(t->tio.c_cc[VMIN], (u8)1) : 1;
	if (canon(t) ? readable(t) : t->wr - t->rd >= need) m |= POLLIN | POLLRDNORM;
	if (out_ready(t) && !t->busy) m |= POLLOUT | POLLWRNORM;
	return m;
}

/* ---- ioctl ---- */
static void set_termios(struct tty *t, const struct termios *n, bool flush)
{
	bool was = canon(t);
	if (flush) flush_in(t);
	t->tio = *n;
	if (was != canon(t)) {
		/* Znaki wpisane na zapas zostają: w trybie kanonicznym jako gotowa linia. */
		for (u32 i = t->rd; i != t->wr; i++) t->ib[i % IBUF] &= 0xff;
		t->line = was ? t->rd : t->wr; t->lstart = t->rd; t->lnext = false;
	}
	if (!(n->c_iflag & IXON)) output_start(t);
	wake_up(&t->rq);
}
static u32 speed(u32 cflag)
{
	static const u32 lo[16] = { 0, 50, 75, 110, 134, 150, 200, 300, 600, 1200, 1800, 2400, 4800, 9600, 19200, 38400 };
	static const u32 hi[16] = { 38400, 57600, 115200, 230400, 460800, 500000, 576000, 921600, 1000000, 1152000, 1500000, 2000000, 2500000, 3000000, 3500000, 4000000 };
	return (cflag & 0010000) ? hi[cflag & 15] : lo[cflag & 15];
}
static long ctty_ioctl(struct tty *t, struct file *f, u32 cmd, u64 arg)
{
	struct process *p = current->proc; s32 pg; long r;
	switch (cmd) {
	case TIOCSCTTY:
		if (leader() && p->tty == t && t->sid == p->sid) return 0;
		if (!leader() || p->tty) return -EPERM;
		if (t->sid) { if (arg != 1 || current->euid) return -EPERM; detach_session(t); }
		take_ctty(t); return 0;
	case TIOCNOTTY:
		if (p->tty != t) return -ENOTTY;
		if (!leader()) { p->tty = NULL; return 0; }
		pg = t->pgrp; detach_session(t);
		if (pg) { kill_pgrp(pg, SIGHUP, NULL); kill_pgrp(pg, SIGCONT, NULL); }
		return 0;
	case TIOCGPGRP: return p->tty != t ? -ENOTTY : put_user(t->pgrp, (s32 *)arg);
	case TIOCGSID: return p->tty != t || !t->sid ? -ENOTTY : put_user(t->sid, (s32 *)arg);
	case TIOCSPGRP: {
		struct task *k; bool any = false, mine = false;
		if ((r = bg_check(t, SIGTTOU))) return r == -EIO ? -ENOTTY : r;
		if (p->tty != t || t->sid != p->sid) return -ENOTTY;
		if (get_user(pg, (s32 *)arg)) return -EFAULT;
		if (pg < 0) return -EINVAL;
		list_for_each(k, &all_tasks, all) if (k->proc->pgid == pg) { any = true; mine |= k->proc->sid == p->sid; }
		if (!mine) return any ? -EPERM : -ESRCH;
		t->pgrp = pg; return 0; }
	}
	return -ENOTTY;
}
/* Polecenia konsoli tekstowej Linuksa. Numery ekranów programy liczą od 1. */
static void text_mode(struct tty *t)
{
	bool was = t->kdmode == 1;
	t->holder = NULL; t->kdmode = 0; t->kbmode = 3;
	if (was && t == tty_screen) screen_show(t - vts, false);
}
static long vt_ioctl(struct tty_file *tf, u32 cmd, u64 arg)
{
	struct tty *t = tf->t;
	static const u8 mode[8]; u16 state[3] = { tty_screen - vts + 1, 0, 1 }; int i;
	switch (cmd) {
	case 0x4B33: return put_user((u8)2, (u8 *)arg);		/* KDGKBTYPE: KB_101 */
	case 0x4B3B: return put_user(t->kdmode, (int *)arg);	/* KDGETMODE */
	case 0x4B3A:						/* KDSETMODE: 1 = rysuje program */
		if (arg > 3) return -EINVAL;
		if (t == tty_screen && (t->kdmode == 1) != (arg == 1)) screen_show(t - vts, arg == 1);
		t->kdmode = arg; t->holder = arg == 1 ? tf : NULL; return 0;
	case 0x4B44: return put_user(t->kbmode, (int *)arg);	/* KDGKBMODE */
	case 0x4B45: if (arg > 4) return -EINVAL; t->kbmode = arg; return 0;
	case 0x4B31: case 0x4B64: return put_user((u8)0, (u8 *)arg);	/* KDGETLED, KDGKBLED */
	case 0x4B32: case 0x4B65: case 0x4B2F: case 0x4B30: return 0;	/* diody, dźwięk */
	case 0x5600:						/* VT_OPENQRY: pierwszy wolny */
		for (i = 0; i < NR_VT && vts[i].sid; i++) ;
		return put_user(i < NR_VT ? i + 1 : -1, (int *)arg);
	case 0x5601: return copy_to_user((void *)arg, mode, sizeof(mode));
	case 0x5602: case 0x5605: case 0x560B: case 0x560C: return 0;
	case 0x5603:						/* VT_GETSTATE */
		for (i = 0; i < NR_VT; i++) if (vts[i].sid) state[2] |= 2 << i;
		return copy_to_user((void *)arg, state, sizeof(state));
	case 0x5606: case 0x5607:				/* VT_ACTIVATE, VT_WAITACTIVE */
		if (!arg || arg > NR_VT) return -ENXIO;
		if (cmd == 0x5606) vt_switch(arg - 1);
		return 0;
	case 0x5608:						/* VT_DISALLOCATE */
		if (arg > NR_VT) return -ENXIO;
		return arg && (vts[arg - 1].sid || &vts[arg - 1] == tty_screen) ? -EBUSY : 0;
	}
	return -ENOTTY;
}
/* VT_WAITEVENT: czeka na zmianę ekranu. Zmiana, która zdarzyła się między dwoma wywołaniami, nie ginie. */
static long wait_switch(struct tty_file *tf, u32 *u)
{
	u32 e[7] = { 0 }; long r;
	if (get_user(e[0], u)) return -EFAULT;
	if (!(e[0] & 1)) return -EINVAL;			/* znamy tylko VT_EVENT_SWITCH */
	if ((r = wait_event_interruptible(switched, tf->seen != switches))) return r;
	tf->seen = switches; e[0] = 1; e[2] = tty_screen - vts + 1;
	return copy_to_user(u, e, sizeof(e));
}
static long serial_ioctl(struct tty *t, u32 cmd, u64 arg)
{
	u32 ss[18] = { 0 };	/* struct serial_struct, 72 bajty */
	switch (cmd) {
	case TIOCMGET: return put_user(0x002 | 0x004 | 0x020 | 0x040 | 0x100, (int *)arg);	/* linia zawsze podłączona */
	case TIOCMSET: case TIOCMBIS: case TIOCMBIC: case TIOCSSERIAL: return 0;
	case TIOCGSERIAL: ss[0] = 32; ss[3] = 33; ss[5] = 16; ss[7] = 1500000; return copy_to_user((void *)arg, ss, sizeof(ss));
	}
	return -ENOTTY;
}
static long tty_ioctl(struct file *f, u32 cmd, u64 arg)
{
	struct tty_file *tf = f->priv; struct tty *t = tf->t; void *u = (void *)arg; long r;
	struct termios2 k; struct winsize w;
	if (hung(tf)) return cmd == TIOCSPGRP ? -ENOTTY : -EIO;
	switch (cmd) {
	case TCSETS: case TCSETSW: case TCSETSF: case TCSETS2: case TCSETSW2: case TCSETSF2:
	case TCSBRK: case TCSBRKP: case TCXONC: case TCFLSH: case TIOCSETD:
		if ((r = bg_check(t, SIGTTOU))) return r;
	}
	switch (cmd) {
	case TCGETS: return copy_to_user(u, &t->tio, sizeof(t->tio));
	case TCGETS2: k.t = t->tio; k.ispeed = k.ospeed = speed(k.t.c_cflag); return copy_to_user(u, &k, sizeof(k));
	case TCSETS: case TCSETSW: case TCSETSF: case TCSETS2: case TCSETSW2: case TCSETSF2:
		if (copy_from_user(&k, u, cmd < 0x10000 ? sizeof(k.t) : sizeof(k))) return -EFAULT;
		set_termios(t, &k.t, cmd == TCSETSF || cmd == TCSETSF2);
		return 0;
	case TIOCGWINSZ: return copy_to_user(u, &t->ws, sizeof(t->ws));
	case TIOCSWINSZ:
		if (get_user(w, (struct winsize *)u)) return -EFAULT;
		tty_set_size(t, w.ws_row, w.ws_col, w.ws_xpixel, w.ws_ypixel); return 0;
	case FIONREAD: {
		int n = 0;
		if (!canon(t)) n = t->wr - t->rd;
		else for (u32 i = t->rd; i != t->line; i++) n += !(t->ib[i % IBUF] & C_EOF);
		return put_user(n, (int *)u); }
	case TIOCOUTQ: return put_user((int)t->on, (int *)u);
	case TCSBRK: case TCSBRKP: case TIOCEXCL: case TIOCNXCL: return 0;
	case TCXONC:
		if (arg == 0) { t->stopped = true; return 0; }
		if (arg == 1) { output_start(t); return 0; }
		if (arg > 3) return -EINVAL;
		put(t, t->tio.c_cc[arg == 2 ? VSTOP : VSTART]); flush_out(t); return 0;
	case TCFLSH:
		if (arg > 2) return -EINVAL;
		if (arg != 1) flush_in(t);
		if (arg != 0) t->on = 0;
		return 0;
	case TIOCSTI: return -EIO;
	case TIOCGETD: return put_user(0, (int *)u);
	case TIOCSETD: { int d; return get_user(d, (int *)u) ? -EFAULT : d ? -EINVAL : 0; }
	case TIOCGDEV: return put_user(t->dev, (u32 *)u);
	case TIOCGSOFTCAR: return put_user((int)!!(t->tio.c_cflag & CLOCAL), (int *)u);
	case TIOCSSOFTCAR: { int d; if (get_user(d, (int *)u)) return -EFAULT; t->tio.c_cflag = (t->tio.c_cflag & ~CLOCAL) | (d ? CLOCAL : 0); return 0; }
	case 0x560E: return t->vt ? wait_switch(tf, u) : -ENOTTY;
	case TIOCSCTTY: case TIOCNOTTY: case TIOCGPGRP: case TIOCSPGRP: case TIOCGSID: return ctty_ioctl(t, f, cmd, arg);
	}
	return t->vt ? vt_ioctl(tf, cmd, arg) : t->pty ? -ENOTTY : serial_ioctl(t, cmd, arg);
}

/* ---- urządzenia ---- */
enum { N_TTY, N_CONSOLE, N_CTTY, N_ACTIVE };	/* N_ACTIVE: /dev/tty0, czyli ten, który teraz widać */
struct node { struct tty *t; int kind; };

static int attach(struct tty *t, struct file *f, int kind)
{
	struct tty_file *tf = kmalloc(sizeof(*tf));
	if (!tf) return -ENOMEM;
	tf->t = t; tf->gen = t->gen; tf->seen = switches; tf->console = kind == N_CONSOLE || kind == N_ACTIVE;
	f->priv = tf;
	if (t->pty) { t->pty->slaves++; t->pty->closed = false; }
	if (kind == N_TTY && !(f->flags & O_NOCTTY) && file_readable(f) && leader() && !current->proc->tty && !t->sid) take_ctty(t);
	return 0;
}
static int tty_open(struct inode *in, struct file *f)
{
	struct node *nd = f->priv; struct process *p = current->proc;
	struct tty *t = nd->kind == N_CTTY ? p->tty : nd->kind == N_ACTIVE ? tty_screen : nd->t;
	f->priv = NULL;
	if (!t) return -ENXIO;
	return attach(t, f, nd->kind);
}
static void pty_put(struct pty *p);
static void tty_release(struct file *f)
{
	struct tty_file *tf = f->priv; struct pty *p = tf ? tf->t->pty : NULL;
	if (tf && tf->t->holder == tf) text_mode(tf->t);
	kfree(tf); f->priv = NULL;
	if (!p) return;
	if (!--p->slaves) { p->closed = true; wake_up(&p->mrq); wake_up(&p->mwq); }
	pty_put(p);
}
static const struct file_ops tty_ops = {
	.open = tty_open, .release = tty_release, .read = tty_read, .write = tty_write, .ioctl = tty_ioctl, .poll = tty_poll,
};

static void setup(struct tty *t, u32 dev, u32 cflag, void (*out)(struct tty *, const char *, size_t))
{
	static const u8 cc[19] = { [VINTR] = 3, [VQUIT] = 28, [VERASE] = 127, [VKILL] = 21, [VEOF] = 4, [VMIN] = 1, [VSTART] = 17,
		[VSTOP] = 19, [VSUSP] = 26, [VREPRINT] = 18, [VDISCARD] = 15, [VWERASE] = 23, [VLNEXT] = 22 };
	t->tio = (struct termios){ .c_iflag = ICRNL | IXON | IUTF8, .c_oflag = OPOST | ONLCR, .c_cflag = cflag | CS8 | CREAD | HUPCL,
		.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN };
	memcpy(t->tio.c_cc, cc, sizeof(cc));
	t->ws = (struct winsize){ 24, 80, 0, 0 };
	t->dev = dev; t->vt = out == vt_out; t->kbmode = 3;	/* K_UNICODE */
	wait_queue_init(&t->rq); wait_queue_init(&t->wq);
	t->out = out;
}

/* ---- pseudoterminale ---- */
static struct pty *ptys[64];
static void pts_name(char *b, int n) { snprintf(b, 16, "pts/%d", n); }
static void pty_put(struct pty *p) { if (!p->master && !p->slaves) { ptys[p->n] = NULL; kfree(p); } }
static int pts_open(struct inode *in, struct file *f)
{
	struct pty *p = MINOR(in->rdev) < ARRAY_SIZE(ptys) ? ptys[MINOR(in->rdev)] : NULL;
	f->priv = NULL;
	return !p || !p->master || p->locked ? -EIO : attach(&p->t, f, N_TTY);
}
const struct file_ops pts_ops = {
	.open = pts_open, .release = tty_release, .read = tty_read, .write = tty_write, .ioctl = tty_ioctl, .poll = tty_poll,
};
static int ptm_open(struct inode *in, struct file *f)
{
	char b[16]; u32 n = 0; int e;
	f->priv = NULL;
	while (n < ARRAY_SIZE(ptys) && ptys[n]) n++;
	if (n == ARRAY_SIZE(ptys)) return -ENOSPC;
	struct pty *p = kzalloc(sizeof(*p));
	if (!p) return -ENOMEM;
	setup(&p->t, MKDEV(136, n), B38400, pty_out);
	p->t.pty = p; p->t.ws = (struct winsize){ 0 }; p->n = n; p->master = p->locked = true;
	wait_queue_init(&p->mrq); wait_queue_init(&p->mwq);
	pts_name(b, n);
	if ((e = dev_node(b, S_IFCHR | 0600, p->t.dev, NULL))) { kfree(p); return e; }
	ptys[n] = p; f->priv = p;
	return 0;
}
/* Program od "ekranu" zniknął: polecenia w środku dostają SIGHUP, jak po odłączeniu prawdziwego terminala. */
static void ptm_release(struct file *f)
{
	struct pty *p = f->priv; char b[16]; struct task *k, *x;
	if (!p) return;
	pts_name(b, p->n); dev_remove(b); p->master = false;
	list_for_each_safe(k, x, &all_tasks, all) if (p->t.sid && k == k->proc->leader && k->proc->tgid == p->t.sid && k->proc->nr_threads) { send_signal(k->proc, SIGHUP, NULL); send_signal(k->proc, SIGCONT, NULL); }
	hangup(&p->t); pty_put(p);
}
static ssize_t ptm_read(struct file *f, void *buf, size_t n, loff_t *pos)
{
	struct pty *p = f->priv; char *d = buf; size_t i = 0; int r;
	if (!n) return 0;
	while (p->mrd == p->mwr) {
		if (p->closed) return -EIO;
		if (f->flags & O_NONBLOCK) return -EAGAIN;
		if ((r = wait_event_interruptible(p->mrq, p->mrd != p->mwr || p->closed))) return r;
	}
	while (i < n && p->mrd != p->mwr) d[i++] = p->mb[p->mrd++ % sizeof(p->mb)];
	if (out_ready(&p->t)) wake_up(&p->t.wq);
	return i;
}
/* Pełny bufor linii wstrzymuje piszącego, chyba że nie ma w nim ani jednej gotowej: wtedy tylko Enter może pomóc. */
static bool ptm_can_write(struct pty *p) { struct tty *t = &p->t; return t->wr - t->rd < IBUF - 1 || (canon(t) && t->rd == t->line); }
static ssize_t ptm_write(struct file *f, const void *buf, size_t n, loff_t *pos)
{
	struct pty *p = f->priv; struct tty *t = &p->t; const char *s = buf; size_t i = 0; int r = 0;
	while (i < n) {
		if (!ptm_can_write(p)) {
			if (p->closed) { flush_in(t); continue; }		/* nikt już tego nie przeczyta */
			if (f->flags & O_NONBLOCK) { r = -EAGAIN; break; }
			if ((r = wait_event_interruptible(p->mwq, ptm_can_write(p) || p->closed))) break;
			continue;
		}
		u32 free = IBUF - 1 - (t->wr - t->rd); size_t k = min(n - i, (size_t)max(1u, min(free, 256u)));
		tty_input(t, s + i, k); i += k;
	}
	return i ? i : r;
}
static u32 ptm_poll(struct file *f, struct poll_table *pt)
{
	struct pty *p = f->priv;
	poll_wait(&p->mrq, pt); poll_wait(&p->mwq, pt);
	return (p->mrd != p->mwr ? POLLIN | POLLRDNORM : 0) | (p->closed ? POLLHUP : 0) | (ptm_can_write(p) ? POLLOUT | POLLWRNORM : 0);
}
static long ptm_ioctl(struct file *f, u32 cmd, u64 arg)
{
	struct pty *p = f->priv; struct tty *t = &p->t; int v = 0;
	switch (cmd) {
	case 0x80045430: return put_user(p->n, (int *)arg);		/* TIOCGPTN */
	case 0x80045439: return put_user((int)p->locked, (int *)arg);	/* TIOCGPTLCK */
	case 0x40045431: if (get_user(v, (int *)arg)) return -EFAULT; p->locked = v; return 0;	/* TIOCSPTLCK */
	case 0x40045436: if (arg < 1 || arg > 64) return -EINVAL; if (t->pgrp) kill_pgrp(t->pgrp, arg, NULL); return 0;	/* TIOCSIG */
	case FIONREAD: return put_user((int)(p->mwr - p->mrd), (int *)arg);
	case TIOCGPGRP: return put_user(t->pgrp, (s32 *)arg);
	case TIOCGSID: return t->sid ? put_user(t->sid, (s32 *)arg) : -ENOTTY;
	case TCGETS: case TCGETS2: case TCSETS: case TCSETSW: case TCSETSF: case TCSETS2: case TCSETSW2: case TCSETSF2: case TIOCGWINSZ: case TIOCSWINSZ: {
		struct tty_file tf = { .t = t, .gen = t->gen, .console = true }; struct file g = *f;	/* ustawienia są wspólne z drugą stroną */
		g.priv = &tf;
		return tty_ioctl(&g, cmd, arg); }
	}
	return -ENOTTY;
}
static const struct file_ops ptm_ops = { .open = ptm_open, .release = ptm_release, .read = ptm_read, .write = ptm_write, .ioctl = ptm_ioctl, .poll = ptm_poll };

void tty_init(void)
{
	static struct node ser = { &serial, N_TTY }, scr[NR_VT], con = { &serial, N_CONSOLE }, scr0 = { NULL, N_ACTIVE }, own = { NULL, N_CTTY };
	setup(&serial, MKDEV(204, 64), B115200 | CLOCAL, serial_out);
	for (int i = 0; i < NR_VT; i++) { setup(&vts[i], MKDEV(4, i + 1), B38400, vt_out); scr[i] = (struct node){ &vts[i], N_TTY }; }
	if (screen_width && !strstr(boot_cmdline, "console=ttyAMA0")) con.t = vts;
	register_chrdev("console", 5, 1, 0600, &tty_ops, &con);
	register_chrdev("tty", 5, 0, 0666, &tty_ops, &own);
	register_chrdev("ptmx", 5, 2, 0666, &ptm_ops, NULL);
	register_chrdev("ttyAMA0", 204, 64, 0600, &tty_ops, &ser);
	register_chrdev("ttyS0", 4, 64, 0600, &tty_ops, &ser);	/* pod tą nazwą szuka portu cttyhack z BusyBoksa */
	if (screen_width) {
		for (int i = 0; i < NR_VT; i++) { char n[8]; snprintf(n, sizeof(n), "tty%d", i + 1); register_chrdev(n, 4, i + 1, 0600, &tty_ops, &scr[i]); }
		register_chrdev("tty0", 4, 0, 0600, &tty_ops, &scr0);
	}
}
