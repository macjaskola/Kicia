/* Kicia - konsola tekstowa na ekranie. Rozumie to samo co konsola Linuksa (TERM=linux).
 *
 * Programy zmieniają tylko siatkę znaków w pamięci. Rysuje flush(): porównuje siatkę z tym,
 * co już widać, i poprawia różnice, najwyżej 60 razy na sekundę. Dzięki temu nawet bardzo
 * szybkie wypisywanie nie czeka na ekran. */
#include "fs.h"
#include "czcionka.h"
#include "logo.h"
#define MAXR 80
#define MAXC 256
#define FRAME_NS (16 * NSEC_PER_MSEC)
#define SETTLE_NS (3 * NSEC_PER_MSEC)	/* chwila na dokończenie rysowania przez program */

extern u32 *screen_fb;
u16 screen_rows, screen_cols;

/* Komórka: bity 0-12 numer obrazka, 13 przekreślenie, 14 podkreślenie, 15 kafelek logo,
 * 16-39 kolor znaku, 40-63 kolor tła. */
typedef u64 cell_t;
#define C_STRIKE 0x2000
#define C_UNDER 0x4000
#define C_LOGO 0x8000
#define CELL(g, fg, bg) ((u64)(g) | (u64)(fg) << 16 | (u64)(bg) << 40)

#define COL_BG LOGO_BG
#define COL_FG 0xd9dbde
#define COL_RESCUE 0x2b1520		/* tło konsoli ratunkowej: od razu widać, że to nie zwykły ekran */
#define COL_CURSOR 0xffb52e
#define COL_DEFAULT -1
#define COL_RGB 0x1000000
static const u32 pal_std[16] = {
	0x2e323c, 0xe0666f, 0x8fc36b, 0xe5b454, 0x6aa0e8, 0xc38be0, 0x52c1b9, 0xc8ccd2,
	0x7d8592, 0xff8a92, 0xb1e08c, 0xffd37a, 0x93bdff, 0xdfb0f7, 0x84e6dd, 0xffffff,
};
/* Tła są ciemniejsze niż litery tego samego koloru, żeby jasny tekst był na nich czytelny. */
static const u32 pal_std_bg[8] = { COL_BG, 0xa3323d, 0x3c7a38, 0x8f6618, 0x2d5ca3, 0x7a4899, 0x1c7873, 0xc8ccd2 };

struct screen {
	cell_t *line[MAXR];
	int x, y, top, bot;		/* kursor i przewijany obszar (włącznie) */
	bool wrap;			/* znak w ostatniej kolumnie; następny przejdzie do nowego wiersza */
};
/* Ustawienia zmieniane przez programy sekwencjami ESC. */
struct attrs { s32 fg, bg; bool bold, dim, under, reverse, hidden, strike; u8 g[2], gl; };
struct state {
	struct attrs a;
	bool no_wrap, insert, origin, hide_cursor;
	bool app_cursor;		/* strzałki wysyłają ESC O zamiast ESC [ */
	u8 esc;				/* gdzie jesteśmy w sekwencji */
	char priv, inter;
	u8 np; bool colon[16]; u32 par[16];
	u32 uc, umin; u8 uleft;		/* niedokończony znak UTF-8 */
};
enum { NORMAL, ESC, CSI, CSI_LINUX, CHARSET0, CHARSET1, SKIP1, HASH, OSC, OSC_PAL, STRING };
struct saved_cursor { int x, y; struct attrs a; bool origin; };

/* Jeden ekran: cztery dla programów (Option+1..4) i jeden dla konsoli ratunkowej. */
struct con {
	struct state state; struct saved_cursor saved[2];
	struct screen scr[2], *s;	/* zwykły i zapasowy (vi, less); s: ten, na którym piszemy */
	cell_t pen, blank;		/* wygląd nowego znaku i pustego miejsca */
	u8 tabs[MAXC]; u32 last_cp, pal[16], pal_bg[8], bg;
	cell_t **hist, *spare, *spare_end; int hmax, hpos, hlen, view;
	char reply[64]; u32 nreply;
};
static struct con cons[NR_VT + 1], *C = cons, *fg_con = cons;	/* C: na którym teraz pracujemy; fg_con: ten, który widać */
/* Skróty: pola ekranu, na którym teraz pracujemy. */
#define st (C->state)
#define saved (C->saved)
#define scr (C->scr)
#define s (C->s)
#define pen (C->pen)
#define blank (C->blank)
#define tabs (C->tabs)
#define last_cp (C->last_cp)
#define pal (C->pal)
#define pal_bg (C->pal_bg)
#define hist (C->hist)
#define spare (C->spare)
#define spare_end (C->spare_end)
#define hmax (C->hmax)
#define hpos (C->hpos)
#define hlen (C->hlen)
#define view (C->view)
#define reply (C->reply)
#define nreply (C->nreply)

static cell_t shown[MAXR][MAXC];
static int rows, cols, cw, ch, offx, offy;
static bool ready, live, booting, log_mid, graphics;	/* graphics: ekranem rządzi program */
static struct timer tm;
static u64 last_flush;

/* ---- rysowanie ---- */
static int glyph_of(u32 cp)
{
	if (cp - 0x20 < 0x5f) return cp - 0x20;
	int lo = 0, hi = ARRAY_SIZE(font_ranges) - 1;
	while (lo <= hi) {
		int m = (lo + hi) / 2;
		if (cp < font_ranges[m].from) hi = m - 1;
		else if (cp > font_ranges[m].to) lo = m + 1;
		else return font_ranges[m].first + cp - font_ranges[m].from;
	}
	return FONT_MISSING;
}
static u32 isqrt(u32 v)
{
	u32 r = 0;
	for (u32 b = 128; b; b >>= 1) if ((r + b) * (r + b) <= v) r += b;
	return r;
}
/* Kolory pośrednie między tłem a znakiem. Mieszamy ilości światła, a nie numery kolorów
 * (stąd kwadraty i pierwiastek); inaczej brzegi liter są za ciemne. */
static const u32 *blend(u32 fg, u32 bg)
{
	static struct { u64 key; u32 c[16]; } cache[64];
	u64 key = 1UL << 48 | (u64)bg << 24 | fg;
	u32 h = (fg * 0x9e3779b1u ^ bg * 0x85ebca6bu) >> 26;
	if (cache[h].key == key) return cache[h].c;
	cache[h].key = key;
	for (u32 i = 0; i < 16; i++) {
		u32 v = 0;
		for (int sh = 0; sh < 24; sh += 8) {
			u32 f = fg >> sh & 255, b = bg >> sh & 255;
			v |= isqrt((f * f * i + b * b * (15 - i) + 7) / 15) << sh;
		}
		cache[h].c[i] = v;
	}
	return cache[h].c;
}
static void fill(int x, int y, int w, int h, u32 c)
{
	for (u32 *p = screen_fb + y * screen_width + x; h--; p += screen_width) for (int i = 0; i < w; i++) p[i] = c;
}
/* Duży ekran (Retina) dostaje obrazki 20x40 wprost, mały zmniejszone o połowę. */
static void draw_glyph(u32 *p, int g, const u32 *c)
{
	const u8 *d = font_data[g];
	if (cw == FONT_W)
		for (int y = 0; y < FONT_H; y++, p += screen_width)
			for (int x = 0; x < FONT_W / 2; x++) { u8 b = *d++; ((u64 *)p)[x] = c[b & 15] | (u64)c[b >> 4] << 32; }
	else
		for (int y = 0; y < FONT_H / 2; y++, p += screen_width, d += FONT_W / 2)
			for (int x = 0; x < FONT_W / 2; x++, d++) {
				u8 a = d[0], b = d[FONT_W / 2];
				p[x] = c[((a & 15) + (a >> 4) + (b & 15) + (b >> 4) + 2) >> 2];
			}
}
static void draw_logo(u32 *p, int t)
{
	const u8 *d = logo_data[t];
	int k = FONT_W / cw;
	for (int y = 0; y < ch; y++, p += screen_width, d += FONT_W * k)
		for (int x = 0; x < cw; x++) {
			u32 a = logo_palette[d[x * k]];
			if (k == 2) {
				u32 b = logo_palette[d[x * 2 + 1]], e = logo_palette[d[x * 2 + FONT_W]], f = logo_palette[d[x * 2 + FONT_W + 1]], v = 0;
				for (int sh = 0; sh < 24; sh += 8) v |= ((a >> sh & 255) + (b >> sh & 255) + (e >> sh & 255) + (f >> sh & 255)) / 4 << sh;
				a = v;
			}
			p[x] = a;
		}
}
static void draw_cell(int r, int c, cell_t v)
{
	int x = offx + c * cw, y = offy + r * ch, g = v & 0x1fff;
	u32 fg = v >> 16 & 0xffffff, bg = v >> 40;
	u32 *p = screen_fb + y * screen_width + x;
	if (v & C_LOGO) { draw_logo(p, g); return; }
	if (g) draw_glyph(p, g, blend(fg, bg)); else fill(x, y, cw, ch, bg);
	if (v & C_UNDER) fill(x, y + ch * 35 / 40, cw, ch / 20, fg);
	if (v & C_STRIKE) fill(x, y + ch * 21 / 40, cw, ch / 20, fg);
}
static void flush(void)
{
	if (graphics) return;
	C = fg_con;
	int cy = st.hide_cursor ? -1 : s->y + view;
	last_flush = ktime_ns();
	for (int r = 0; r < rows; r++) {
		const cell_t *l = r < view ? hist[(hpos - (view - r) + hmax) % hmax] : s->line[r - view];
		for (int c = 0; c < cols; c++) {
			cell_t v = l[c];
			if (r == cy && c == s->x) v = CELL(v & C_LOGO ? 0 : v & 0xffff, COL_BG, COL_CURSOR);
			if (v != shown[r][c]) { shown[r][c] = v; draw_cell(r, c, v); }
		}
	}
}
static void flush_timer(struct timer *t) { live = true; flush(); }
/* Dopóki zegar nie zaczął działać (start jądra), rysujemy od razu. */
static void changed(void)
{
	if (C != fg_con) return;
	if (!live) flush();
	else if (!tm.active) timer_mod(&tm, max(ktime_ns() + SETTLE_NS, last_flush + FRAME_NS));
}

/* ---- siatka znaków ---- */
static u32 color(s32 c, bool bg)
{
	if (c == COL_DEFAULT) return bg ? C->bg : COL_FG;
	if (c & COL_RGB) return c & 0xffffff;
	if (c < 16) return bg && c < 8 ? pal_bg[c] : pal[c];
	if (c >= 232) return (8 + 10 * (c - 232)) * 0x10101;
	static const u8 lev[6] = { 0, 95, 135, 175, 215, 255 };
	c -= 16;
	return lev[c / 36] << 16 | lev[c / 6 % 6] << 8 | lev[c % 6];
}
static void set_pen(void)
{
	struct attrs *a = &st.a;
	u32 bg = color(a->bg, true), fg = a->bold && a->fg == COL_DEFAULT ? 0xffffff : color(a->bold && a->fg >= 0 && a->fg < 8 ? a->fg + 8 : a->fg, false);
	blank = CELL(0, 0, bg);
	if (a->dim) fg = blend(fg, bg)[6];
	if (a->reverse) { u32 t = fg; fg = bg; bg = t; }
	if (a->hidden) fg = bg;
	pen = CELL((a->under ? C_UNDER : 0) | (a->strike ? C_STRIKE : 0), fg, bg);
}
static void reset_attrs(void) { u8 g0 = st.a.g[0], g1 = st.a.g[1], gl = st.a.gl; st.a = (struct attrs){ .fg = COL_DEFAULT, .bg = COL_DEFAULT, .g = { g0, g1 }, .gl = gl }; }
static void clear_cells(cell_t *p, int n) { for (int i = 0; i < n; i++) p[i] = blank; }
/* Odkłada wiersz do historii i daje w zamian nieużywany. */
static cell_t *to_history(cell_t *l)
{
	cell_t *o = hist[hpos];
	if (!o) { if (spare + cols > spare_end) return l; o = spare; spare += cols; }
	hist[hpos] = l; hpos = (hpos + 1) % hmax;
	if (hlen < hmax) hlen++;
	if (view) view = min(view + 1, hlen);	/* kto czyta historię, temu obraz nie ucieka */
	return o;
}
static void scroll_up(int top, int bot, int n, bool keep)	/* keep: znikające wiersze idą do historii */
{
	int h = bot - top + 1;
	if (n > h) n = h;
	cell_t *tmp[MAXR];
	for (int i = 0; i < n; i++) {
		cell_t *l = s->line[top + i];
		if (keep && s == &scr[0] && top == 0) l = to_history(l);
		clear_cells(l, cols); tmp[i] = l;
	}
	memmove(&s->line[top], &s->line[top + n], (h - n) * sizeof(cell_t *));
	memcpy(&s->line[bot + 1 - n], tmp, n * sizeof(cell_t *));
}
static void scroll_down(int top, int bot, int n)
{
	int h = bot - top + 1;
	if (n > h) n = h;
	cell_t *tmp[MAXR];
	for (int i = 0; i < n; i++) { tmp[i] = s->line[bot - i]; clear_cells(tmp[i], cols); }
	memmove(&s->line[top + n], &s->line[top], (h - n) * sizeof(cell_t *));
	memcpy(&s->line[top], tmp, n * sizeof(cell_t *));
}
static void line_down(void)
{
	s->wrap = false;
	if (s->y == s->bot) scroll_up(s->top, s->bot, 1, true);
	else if (s->y < rows - 1) s->y++;
}
static void line_up(void)
{
	s->wrap = false;
	if (s->y == s->top) scroll_down(s->top, s->bot, 1);
	else if (s->y > 0) s->y--;
}
static void go(int x, int y)
{
	int lo = st.origin ? s->top : 0, hi = st.origin ? s->bot : rows - 1;
	s->x = x < 0 ? 0 : x >= cols ? cols - 1 : x;
	s->y = y < lo ? lo : y > hi ? hi : y;
	s->wrap = false;
}
/* Ruch w pionie zatrzymuje się na brzegu przewijanego obszaru, jeśli zaczął się w środku. */
static void move_y(int d)
{
	int lo = s->y >= s->top ? s->top : 0, hi = s->y <= s->bot ? s->bot : rows - 1, y = s->y + d;
	s->y = y < lo ? lo : y > hi ? hi : y; s->wrap = false;
}
static void shift_cells(int n)		/* n > 0: rozsuń wiersz od kursora, n < 0: zsuń */
{
	cell_t *l = s->line[s->y] + s->x; int w = cols - s->x, k = min(n < 0 ? -n : n, w);
	if (n > 0) { memmove(l + k, l, (w - k) * sizeof(*l)); clear_cells(l, k); }
	else { memmove(l, l + k, (w - k) * sizeof(*l)); clear_cells(l + w - k, k); }
	s->wrap = false;
}
/* Ile kolumn zajmuje znak: 0 = dokładany do poprzedniego, 2 = szeroki (pismo azjatyckie, emoji). */
static int width_of(u32 c)
{
	if (c < 0x300) return c >= 0x80 && c < 0xa0 ? 0 : c == 0xad ? 0 : 1;
	if (c <= 0x36f || (c >= 0x200b && c <= 0x200f) || (c >= 0x202a && c <= 0x202e) || (c >= 0x2060 && c <= 0x2064) ||
	    (c >= 0x20d0 && c <= 0x20f0) || (c >= 0xfe00 && c <= 0xfe0f) || c == 0xfeff || (c >= 0xe0000 && c <= 0xe0fff)) return 0;
	if ((c >= 0x1100 && c <= 0x115f) || (c >= 0x2e80 && c <= 0xa4cf && c != 0x303f) || (c >= 0xac00 && c <= 0xd7a3) ||
	    (c >= 0xf900 && c <= 0xfaff) || (c >= 0xfe30 && c <= 0xfe6f) || (c >= 0xff00 && c <= 0xff60) || (c >= 0xffe0 && c <= 0xffe6) ||
	    (c >= 0x1f300 && c <= 0x1f64f) || (c >= 0x1f680 && c <= 0x1f6ff) || (c >= 0x1f900 && c <= 0x1f9ff) || (c >= 0x20000 && c <= 0x3fffd)) return 2;
	return 1;
}
static void put(u32 cp)
{
	/* zestaw "0" z terminali VT100: ramki pod małymi literami */
	static const u16 line_drawing[] = { 0x25c6, 0x2592, 0x2409, 0x240c, 0x240d, 0x240a, 0xb0, 0xb1, 0x2424, 0x240b, 0x2518, 0x2510, 0x250c, 0x2514, 0x253c,
		0x2500, 0x2500, 0x2500, 0x2500, 0x2500, 0x251c, 0x2524, 0x2534, 0x252c, 0x2502, 0x2264, 0x2265, 0x3c0, 0x2260, 0xa3, 0xb7 };
	if (cp - 0x60 < ARRAY_SIZE(line_drawing) && st.a.g[st.a.gl] == '0') cp = line_drawing[cp - 0x60];
	int w = cp < 0x80 ? 1 : width_of(cp);
	if (!w) return;
	if ((s->wrap || s->x + w > cols) && !st.no_wrap) { s->x = 0; line_down(); }
	if (s->x + w > cols) s->x = cols - w;
	if (st.insert) shift_cells(w);
	int g = glyph_of(cp);
	if (st.a.bold && g < FONT_BOLD) g += FONT_BOLD;
	if (g == FONT_BOLD) g = 0;
	cell_t *l = s->line[s->y] + s->x;
	l[0] = g || (pen & 0xffff) ? pen | g : CELL(0, 0, pen >> 40);
	if (w == 2) l[1] = CELL(0, 0, pen >> 40);
	s->x += w;
	if (s->x >= cols) { s->x = cols - 1; s->wrap = true; }
	last_cp = cp;
}
static void answer(const char *t) { size_t n = strlen(t); if (nreply + n <= sizeof(reply)) { memcpy(reply + nreply, t, n); nreply += n; } }

/* ---- sekwencje sterujące ---- */
static void save_cursor(void) { saved[s - scr] = (struct saved_cursor){ s->x, s->y, st.a, st.origin }; }
static void restore_cursor(void)
{
	struct saved_cursor *v = &saved[s - scr];
	st.a = v->a; st.origin = v->origin; set_pen(); go(v->x, v->y);
}
static void erase_all(void) { for (int i = 0; i < rows; i++) clear_cells(s->line[i], cols); }
static void use_screen(int n)
{
	if (s == &scr[n]) return;
	view = 0;
	int x = s->x, y = s->y;
	s = &scr[n]; s->top = 0; s->bot = rows - 1;
	if (n) { erase_all(); go(x, y); }
}
static void defaults(void)
{
	memset(&st, 0, sizeof(st));
	st.a.fg = st.a.bg = COL_DEFAULT; st.a.g[0] = st.a.g[1] = 'B';
	set_pen();
}
static void reset_colors(void) { memcpy(pal, pal_std, sizeof(pal)); memcpy(pal_bg, pal_std_bg, sizeof(pal_bg)); }
static void full_reset(void)
{
	use_screen(0); defaults(); reset_colors();
	s->top = 0; s->bot = rows - 1; go(0, 0); erase_all(); save_cursor();
	for (int i = 0; i < cols; i++) tabs[i] = i % 8 == 0;
}
static int sgr_color(int *i, s32 *out)		/* 38;5;N, 38;2;R;G;B oraz to samo z dwukropkami */
{
	int k = *i + 1, n = st.np;
	bool colon = k < n && st.colon[k];
	if (k >= n) return 0;
	if (st.par[k] == 5 && k + 1 < n) { *out = st.par[k + 1] & 255; *i = k + 1; return 1; }
	if (st.par[k] == 2 && k + 3 < n) {
		if (colon && k + 4 < n && st.colon[k + 4]) k++;		/* 38:2:przestrzeń:R:G:B */
		*out = COL_RGB | (st.par[k + 1] & 255) << 16 | (st.par[k + 2] & 255) << 8 | (st.par[k + 3] & 255); *i = k + 3; return 1;
	}
	*i = n; return 0;
}
static void sgr(void)
{
	struct attrs *a = &st.a;
	for (int i = 0; i < st.np; i++) {
		u32 p = st.par[i];
		switch (p) {
		case 0: reset_attrs(); break;
		case 1: a->bold = true; break;
		case 2: a->dim = true; break;
		case 4: a->under = !(i + 1 < st.np && st.colon[i + 1] && !st.par[i + 1]); break;
		case 21: a->under = true; break;
		case 7: a->reverse = true; break;
		case 8: a->hidden = true; break;
		case 9: a->strike = true; break;
		case 22: a->bold = a->dim = false; break;
		case 24: a->under = false; break;
		case 27: a->reverse = false; break;
		case 28: a->hidden = false; break;
		case 29: a->strike = false; break;
		case 38: sgr_color(&i, &a->fg); break;
		case 48: sgr_color(&i, &a->bg); break;
		case 39: a->fg = COL_DEFAULT; break;
		case 49: a->bg = COL_DEFAULT; break;
		default:
			if (p - 30 < 8) a->fg = p - 30; else if (p - 40 < 8) a->bg = p - 40;
			else if (p - 90 < 8) a->fg = p - 82; else if (p - 100 < 8) a->bg = p - 92;
		}
		while (i + 1 < st.np && st.colon[i + 1]) i++;
	}
	set_pen();
}
static void set_mode(bool on)
{
	for (int i = 0; i < st.np; i++) {
		if (st.priv == '?') switch (st.par[i]) {
		case 1: st.app_cursor = on; break;
		case 6: st.origin = on; go(0, on ? s->top : 0); break;
		case 7: st.no_wrap = !on; if (!on) s->wrap = false; break;
		case 25: st.hide_cursor = !on; break;
		case 47: case 1047: use_screen(on); break;
		case 1048: if (on) save_cursor(); else restore_cursor(); break;
		case 1049:
			if (on) { if (s != &scr[0]) break; save_cursor(); use_screen(1); }
			else if (s != &scr[0]) { use_screen(0); restore_cursor(); }
			break;
		} else if (!st.priv && st.par[i] == 4) st.insert = on;
	}
}
static void csi(char c)
{
	u32 p0 = min(st.par[0], 9999u), p1 = min(st.par[1], 9999u); int n = p0 ? p0 : 1, m = p1 ? p1 : 1;
	int base = st.origin ? s->top : 0;
	cell_t *l = s->line[s->y];
	if (st.inter) return;
	if (c == 'h' || c == 'l') { set_mode(c == 'h'); return; }
	if (st.priv) {
		if (c == 'n' && st.priv == '?' && p0 == 6) goto position;
		if (c == 'J' || c == 'K') st.priv = 0; else return;
	}
	switch (c) {
	case '@': shift_cells(n); break;
	case 'A': move_y(-n); break;
	case 'B': case 'e': move_y(n); break;
	case 'C': case 'a': go(s->x + n, s->y); break;
	case 'D': go(s->x - n, s->y); break;
	case 'E': move_y(n); s->x = 0; break;
	case 'F': move_y(-n); s->x = 0; break;
	case 'G': case '`': go(n - 1, s->y); break;
	case 'H': case 'f': go(m - 1, base + n - 1); break;
	case 'I': while (n-- && s->x < cols - 1) do s->x++; while (s->x < cols - 1 && !tabs[s->x]); break;
	case 'Z': while (n-- && s->x) do s->x--; while (s->x && !tabs[s->x]); s->wrap = false; break;
	case 'J':
		if (p0 == 0) { clear_cells(l + s->x, cols - s->x); for (int i = s->y + 1; i < rows; i++) clear_cells(s->line[i], cols); }
		else if (p0 == 1) { clear_cells(l, s->x + 1); for (int i = 0; i < s->y; i++) clear_cells(s->line[i], cols); }
		else if (p0 <= 3) { erase_all(); if (p0 == 3) hlen = view = 0; }
		s->wrap = false; break;
	case 'K':
		if (p0 == 0) clear_cells(l + s->x, cols - s->x);
		else if (p0 == 1) clear_cells(l, s->x + 1);
		else if (p0 == 2) clear_cells(l, cols);
		s->wrap = false; break;
	case 'L': if (s->y >= s->top && s->y <= s->bot) scroll_down(s->y, s->bot, n); s->wrap = false; break;
	case 'M': if (s->y >= s->top && s->y <= s->bot) scroll_up(s->y, s->bot, n, false); s->wrap = false; break;
	case 'P': shift_cells(-n); break;
	case 'S': scroll_up(s->top, s->bot, n, true); break;
	case 'T': scroll_down(s->top, s->bot, n); break;
	case 'X': clear_cells(l + s->x, min(n, cols - s->x)); s->wrap = false; break;
	case 'b': for (n = min(n, rows * cols); n--;) put(last_cp ? last_cp : ' '); break;
	case 'c': if (!p0) answer("\033[?6c"); break;
	case 'd': go(s->x, base + n - 1); break;
	case 'g': if (p0 == 0) tabs[s->x] = 0; else if (p0 == 3) memset(tabs, 0, sizeof(tabs)); break;
	case 'm': sgr(); break;
	case 'n':
		if (p0 == 5) answer("\033[0n");
		else if (p0 == 6) { position:; char b[24]; snprintf(b, sizeof(b), "\033[%d;%dR", s->y + 1 - base, s->x + 1); answer(b); }
		break;
	case 'r': {
		int t = n - 1, b = p1 && p1 <= rows ? p1 - 1 : rows - 1;
		if (t < b) { s->top = t; s->bot = b; go(0, st.origin ? t : 0); }
		break; }
	case 's': save_cursor(); break;
	case 'u': restore_cursor(); break;
	}
}
static void control(u8 b)
{
	switch (b) {
	case '\b': if (s->x) s->x--; s->wrap = false; break;
	case '\t': if (s->x < cols - 1) do s->x++; while (s->x < cols - 1 && !tabs[s->x]); break;
	case '\n': case 11: case 12: line_down(); break;
	case '\r': s->x = 0; s->wrap = false; break;
	case 14: st.a.gl = 1; break;
	case 15: st.a.gl = 0; break;
	case 24: case 26: st.esc = NORMAL; break;
	}
}
static void escape(u8 b)		/* znak po ESC */
{
	st.esc = NORMAL;
	switch (b) {
	case '[': st.esc = CSI; st.np = 1; st.priv = st.inter = 0; memset(st.par, 0, sizeof(st.par)); memset(st.colon, 0, sizeof(st.colon)); break;
	case ']': st.esc = OSC; st.np = 0; break;
	case 'P': case 'X': case '^': case '_': st.esc = STRING; break;
	case '(': st.esc = CHARSET0; break;
	case ')': st.esc = CHARSET1; break;
	case '*': case '+': case '-': case '.': case '/': case '%': case ' ': st.esc = SKIP1; break;
	case '#': st.esc = HASH; break;
	case '7': save_cursor(); break;
	case '8': restore_cursor(); break;
	case 'D': line_down(); break;
	case 'E': s->x = 0; line_down(); break;
	case 'M': line_up(); break;
	case 'H': tabs[s->x] = 1; break;
	case 'Z': answer("\033[?6c"); break;
	case 'c': full_reset(); break;
	}
}
static void set_color(void)		/* ESC ] P nrrggbb - program zmienia paletę */
{
	u32 v = 0;
	for (int i = 1; i < 7; i++) v = v << 4 | st.par[i];
	pal[st.par[0]] = v;
	if (st.par[0] < 8) pal_bg[st.par[0]] = v;
	set_pen();
}
static void sequence(u8 b)
{
	switch (st.esc) {
	case ESC: escape(b); break;
	case CSI:
		if (b >= '0' && b <= '9') { u32 *p = &st.par[st.np - 1]; if (*p < 100000) *p = *p * 10 + b - '0'; }
		else if (b == ';' || b == ':') { if (st.np < ARRAY_SIZE(st.par)) { st.colon[st.np] = b == ':'; st.np++; } }
		else if (b == '[' && st.np == 1 && !st.par[0]) st.esc = CSI_LINUX;
		else if (b >= '<' && b <= '?') st.priv = b;
		else if (b < '0') st.inter = b;
		else { st.esc = NORMAL; if (b < 0x7f) csi(b); }
		break;
	case CHARSET0: st.a.g[0] = b; st.esc = NORMAL; break;
	case CHARSET1: st.a.g[1] = b; st.esc = NORMAL; break;
	case HASH:
		if (b == '8') for (int r = 0; r < rows; r++) for (int c = 0; c < cols; c++) s->line[r][c] = CELL(glyph_of('E'), COL_FG, COL_BG);
		st.esc = NORMAL; break;
	case OSC:
		if (!st.np && b == 'R') { reset_colors(); set_pen(); st.esc = NORMAL; }
		else if (!st.np && b == 'P') st.esc = OSC_PAL;
		else st.esc = STRING;
		break;
	case OSC_PAL: {
		int d = b >= '0' && b <= '9' ? b - '0' : (b | 32) >= 'a' && (b | 32) <= 'f' ? (b | 32) - 'a' + 10 : -1;
		if (d < 0) { st.esc = NORMAL; break; }
		st.par[st.np++] = d;
		if (st.np == 7) { set_color(); st.esc = NORMAL; }
		break; }
	case STRING: break;		/* np. tytuł okna; kończy go BEL albo ESC */
	default: st.esc = NORMAL;
	}
}
static void utf8(u8 b)
{
	if (st.uleft) {
		if ((b & 0xc0) == 0x80) {
			st.uc = st.uc << 6 | (b & 0x3f);
			if (!--st.uleft) put(st.uc < st.umin || st.uc > 0x10ffff || (st.uc >= 0xd800 && st.uc < 0xe000) ? 0xfffd : st.uc);
			return;
		}
		st.uleft = 0;
		/* vi z BusyBoxa zamienia bajt 9b na kropkę i psuje tym "ś" (c5 9b); odgadujemy, co tam było. */
		if (b == '.' && st.umin == 0x80) { put(st.uc << 6 | 0x1b); return; }
		put(0xfffd);
	}
	if (b < 0x80) put(b);
	else if (b >= 0xc2 && b < 0xe0) { st.uc = b & 0x1f; st.uleft = 1; st.umin = 0x80; }
	else if ((b & 0xf0) == 0xe0) { st.uc = b & 0x0f; st.uleft = 2; st.umin = 0x800; }
	else if (b >= 0xf0 && b < 0xf5) { st.uc = b & 7; st.uleft = 3; st.umin = 0x10000; }
	else put(0xfffd);
}
static void feed(const u8 *p, size_t n)
{
	for (; n; n--, p++) {
		u8 b = *p;
		if (b < 0x20) {
			st.uleft = 0;
			if (b == 27) st.esc = ESC;
			else if (b == 7) { if (st.esc >= OSC) st.esc = NORMAL; }
			else if (st.esc < OSC || b == 24 || b == 26) control(b);
		} else if (st.esc) sequence(b);
		else if (b != 0x7f) utf8(b);
	}
}

/* ---- dla reszty jądra ---- */
static bool con_init(struct con *c, size_t size, u32 bg);
/* Ekrany 2-4 dostają pamięć dopiero, gdy ktoś ich użyje. */
static bool con_ready(int vt) { C = &cons[vt]; return hist || con_init(C, 0, COL_BG); }
void screen_write(int vt, const char *str, size_t n)
{
	if (!ready || !con_ready(vt)) return;
	C = &cons[vt];
	if (booting && !vt) { booting = false; scr[0].top = 0; }	/* odtąd logo przewija się razem z tekstem */
	feed((const u8 *)str, n);
	changed();
	if (nreply) {
		char r[sizeof(reply)]; u32 k = nreply;
		memcpy(r, reply, k); nreply = 0;		/* tty_input może wrócić tu przez echo */
		if (vt < NR_VT) tty_input(tty_vt(vt), r, k);
	}
}
/* Komunikaty jądra. Idą na zwykły ekran (nie psują obrazu vi), od nowego wiersza i własnym
 * kolorem, bez względu na to, w połowie czego przerwały programowi. */
void screen_log(const char *str, size_t n)
{
	if (!ready || !n) return;
	C = cons;
	struct state keep = st; struct screen *cur = s;
	s = &scr[0]; defaults();
	for (const u8 *p = (const u8 *)str, *end = p + n; p < end;) {
		const u8 *e = memchr(p, '\n', end - p), *t = e ? e : end;
		if (!log_mid) {
			if (s->x) feed((const u8 *)"\r\n", 2);
			const u8 *b = *p == '[' ? memchr(p, ']', t - p) : NULL;
			if (b) { st.a.fg = 8; set_pen(); feed(p, b + 1 - p); defaults(); p = b + 1; }	/* czas na szaro */
		}
		feed(p, t - p);
		if (e) { feed((const u8 *)"\r\n", 2); t++; }
		log_mid = !e; p = t;
	}
	s = cur; st = keep; set_pen();
	changed();
}
/* Przewijanie historii (Shift+PgUp/PgDn): pages < 0 wstecz, > 0 naprzód, 0 = wróć na koniec. */
void screen_scrollback(int pages)
{
	C = fg_con;
	if (!ready || s != &scr[0]) return;
	int v = pages ? view - pages * (rows / 2) : 0;
	v = v < 0 ? 0 : v > hlen ? hlen : v;
	if (v != view) { view = v; changed(); }
}
/* Zaczyna rysowanie od zera: po zmianie ekranu albo gdy program oddał grafikę. */
static void repaint(void)
{
	C = fg_con;
	fill(0, 0, screen_width, screen_height, C->bg);
	for (int r = 0; r < rows; r++) for (int c = 0; c < cols; c++) shown[r][c] = CELL(0, 0, C->bg);
	changed();
}
bool screen_app_cursor(void) { return fg_con->state.app_cursor; }
bool screen_show(int vt, bool gfx)
{
	if (!ready || !con_ready(vt)) return false;
	graphics = gfx; fg_con = &cons[vt];
	if (!gfx) repaint();
	return true;
}
/* Konsola ratunkowa rysuje od razu, bo zegar wtedy stoi. */
void screen_rescue(bool on)
{
	static struct con *was; static bool gfx, lv;
	if (!ready) return;
	if (on) { was = fg_con; gfx = graphics; lv = live; graphics = live = false; fg_con = C = &cons[NR_VT]; full_reset(); repaint(); }
	else { fg_con = was; graphics = gfx; live = lv; if (!gfx) repaint(); }
}
static bool con_init(struct con *c, size_t size, u32 bg)
{
	C = c; c->bg = bg; s = &scr[0];
	size = max(size, (2UL * rows + 128) * (cols + 1) * sizeof(cell_t));
	/* Jeden blok na oba ekrany i historię; wskaźniki wierszy historii na jego początku. */
	char *m = kzalloc(size);
	if (!m) return false;
	hmax = size / (cols * sizeof(cell_t) + sizeof(cell_t *)) - 2 * rows;
	hist = (cell_t **)m;
	cell_t *l = (cell_t *)(m + hmax * sizeof(cell_t *));
	for (int i = 0; i < 2; i++) for (int r = 0; r < rows; r++, l += cols) scr[i].line[r] = l;
	spare = l; spare_end = (cell_t *)(m + size);
	full_reset();
	return true;
}
void screen_console_init(void)
{
	cw = screen_width >= 1920 ? FONT_W : FONT_W / 2; ch = cw * FONT_H / FONT_W;
	cols = min((screen_width - 4 * cw) / cw, MAXC); rows = min((screen_height - 2 * ch) / ch, MAXR);
	offx = (screen_width - cols * cw) / 2 & ~1; offy = (screen_height - rows * ch) / 2;
	if (!con_init(&cons[NR_VT], 0, COL_RESCUE) || !con_init(&cons[0], 2UL << 20, COL_BG)) { printk("Za mało pamięci na konsolę.\n"); return; }
	repaint();
	for (int r = 0; r < LOGO_ROWS; r++) for (int c = 0; c < LOGO_COLS; c++)
		if (logo_map[r][c]) s->line[r][c] = CELL(C_LOGO | (logo_map[r][c] - 1), 0, COL_BG);
	go(LOGO_TEXT_COL, 6);
	static const char ver[] = "wersja " VERSION_NAME " „" KERNEL_CODENAME "”";
	feed((const u8 *)ver, sizeof(ver) - 1);
	s->top = LOGO_ROWS + 1; go(0, s->top);
	screen_rows = rows; screen_cols = cols;
	ready = booting = true;
	static char early[2048];		/* co jądro powiedziało, zanim był ekran */
	screen_log(early, klog_read(early, sizeof(early), sizeof(early)));
	timer_setup(&tm, flush_timer, NULL);
	timer_mod(&tm, ktime_ns() + SETTLE_NS);
}

/* ---- błąd jądra ---- */
#define PANIC_BG 0x3a141b
static int panic_text(int r, const char *t, size_t n, u32 fg, bool bold, int zoom)
{
	int left = 6, c = left, max_c = cols - 6;
	const u32 *lut = blend(fg, PANIC_BG);
	for (size_t i = 0; i < n;) {
		u8 b = t[i++]; u32 cp = b;
		for (int k = b >= 0xf0 ? 3 : b >= 0xe0 ? 2 : b >= 0xc0 ? 1 : 0, first = 1; k && i < n; k--, first = 0)
			cp = (first ? b & (0x3f >> k) : cp) << 6 | (t[i++] & 0x3f);
		if (cp < 0x20) cp = ' ';
		if (c + zoom > max_c) { c = left; r += zoom; }
		if (r + zoom > rows) return r;
		int g = glyph_of(cp);
		if (bold && g < FONT_BOLD) g += FONT_BOLD;
		u32 *p = screen_fb + (offy + r * ch) * screen_width + offx + c * cw;
		if (zoom == 1) draw_glyph(p, g, lut);
		else for (int y = 0; y < ch * 2; y++) for (int x = 0; x < cw * 2; x++) {
			int sx = x * FONT_W / (cw * 2), sy = y * FONT_H / (ch * 2);
			p[y * screen_width + x] = lut[font_data[g][sy * FONT_W / 2 + sx / 2] >> (sx & 1) * 4 & 15];
		}
		c += zoom;
	}
	return r + zoom;
}
#define PT(r, t, fg, bold, zoom) panic_text(r, t, strlen(t), fg, bold, zoom)
void screen_panic(const char *msg)
{
	static bool once;
	static char log[6000];
	if (once || !screen_fb || !cols) return;	/* awaria w trakcie rysowania tego ekranu: nie próbujemy drugi raz */
	once = true;
	fill(0, 0, screen_width, screen_height, PANIC_BG);
	int r = PT(3, "Kicia przestała działać", 0xffffff, true, 2) + 1;
	r = PT(r, "W jądrze systemu wystąpił błąd i nie da się pracować dalej.", 0xf3dfe1, false, 1);
	r = PT(r, "Przepadło tylko to, czego system nie zdążył zapisać na pendrivie.", 0xf3dfe1, false, 1);
	r = PT(r, "Enter otwiera konsolę ratunkową: można w niej sprawdzić, co się stało, albo wpisać restart.", 0xf3dfe1, false, 1) + 1;
	r = PT(r, "Co się stało:", 0xd29aa1, false, 1);
	r = PT(r, msg, 0xffd37a, true, 1) + 1;
	r = PT(r, "Ostatnie komunikaty jądra (przydadzą się przy szukaniu przyczyny):", 0xd29aa1, false, 1);
	/* tyle ostatnich wierszy dziennika, ile się zmieści */
	size_t n = klog_read(log, sizeof(log), sizeof(log)), from = n;
	for (int left = rows - 1 - r; from && left > 0;) { from--; if (from && log[from - 1] == '\n') left--; }
	while (from < n && r < rows) {
		size_t e = from;
		while (e < n && log[e] != '\n') e++;
		r = panic_text(r, log + from, min(e - from, (size_t)cols - 12), 0xd9b8bc, false, 1);
		from = e + 1;
	}
	dsb(sy);
}
