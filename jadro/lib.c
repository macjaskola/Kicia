/* Kicia - podstawowe funkcje na napisach i formatowanie. */
#include "kernel.h"

void *memmove(void *d, const void *s, size_t n)
{
	u8 *dp = d; const u8 *sp = s;
	if (dp == sp || !n) return d;
	if (dp < sp || dp >= sp + n) {
		/* memcpy czyta blok przed zapisaniem, więc kopiowanie w dół jest bezpieczne
		 * tylko przy odstępie co najmniej 64 bajtów. */
		if (dp >= sp + n || sp - dp >= 64) return memcpy(d, s, n);
		while (n--) *dp++ = *sp++;
		return d;
	}
	while (n && ((u64)(dp + n) & 7)) { n--; dp[n] = sp[n]; }
	if ((size_t)(dp - sp) >= 8)
		while (n >= 8) { n -= 8; *(u64 *)(dp + n) = *(const u64 *)(sp + n); }
	while (n--) dp[n] = sp[n];
	return d;
}
int memcmp(const void *a, const void *b, size_t n)
{
	const u8 *x = a, *y = b;
	for (; n; n--, x++, y++) if (*x != *y) return *x - *y;
	return 0;
}
void *memchr(const void *s, int c, size_t n)
{
	for (const u8 *p = s; n; n--, p++) if (*p == (u8)c) return (void *)p;
	return NULL;
}
size_t strlen(const char *s) { const char *p = s; while (*p) p++; return p - s; }
size_t strnlen(const char *s, size_t n) { size_t i = 0; while (i < n && s[i]) i++; return i; }
int strcmp(const char *a, const char *b)
{ while (*a && *a == *b) a++, b++; return (u8)*a - (u8)*b; }
int strncmp(const char *a, const char *b, size_t n)
{ while (n && *a && *a == *b) a++, b++, n--; return n ? (u8)*a - (u8)*b : 0; }
char *strchr(const char *s, int c)
{ for (;; s++) { if (*s == (char)c) return (char *)s; if (!*s) return NULL; } }
char *strrchr(const char *s, int c)
{ char *r = NULL; for (;; s++) { if (*s == (char)c) r = (char *)s; if (!*s) return r; } }
char *strstr(const char *h, const char *n)
{ size_t l = strlen(n); for (; *h; h++) if (!strncmp(h, n, l)) return (char *)h; return l ? NULL : (char *)h; }
size_t strlcpy(char *d, const char *s, size_t n)
{
	size_t l = strlen(s);
	if (n) { size_t c = l < n - 1 ? l : n - 1; memcpy(d, s, c); d[c] = 0; }
	return l;
}
u64 strtoul(const char *s, char **end, int base)
{
	u64 v = 0;
	if ((base == 0 || base == 16) && s[0] == '0' && (s[1] | 32) == 'x') { s += 2; base = 16; }
	else if (base == 0) base = s[0] == '0' ? 8 : 10;
	for (;; s++) {
		int d = *s >= '0' && *s <= '9' ? *s - '0' : (*s | 32) >= 'a' && (*s | 32) <= 'z' ? (*s | 32) - 'a' + 10 : 99;
		if (d >= base) break;
		v = v * base + d;
	}
	if (end) *end = (char *)s;
	return v;
}
char *kstrndup(const char *s, size_t n)
{
	n = strnlen(s, n);
	char *d = kmalloc(n + 1);
	if (d) { memcpy(d, s, n); d[n] = 0; }
	return d;
}
char *kstrdup(const char *s) { return kstrndup(s, (size_t)-1 >> 1); }

/* Obsługuje: %d %i %u %x %X %o %c %s %p %%, długości h l ll z, szerokość, precyzję, flagi - 0 + spacja #. */
int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
	size_t o = 0;
#define OUT(c) do { char _c = (c); if (o + 1 < size) buf[o] = _c; o++; } while (0)
	for (; *fmt; fmt++) {
		if (*fmt != '%') { OUT(*fmt); continue; }
		bool left = false, zero = false, plus = false, space = false, alt = false;
		for (fmt++;; fmt++) {
			if (*fmt == '-') left = true; else if (*fmt == '0') zero = true;
			else if (*fmt == '+') plus = true; else if (*fmt == ' ') space = true;
			else if (*fmt == '#') alt = true; else break;
		}
		int width = 0, prec = -1, lng = 0;
		if (*fmt == '*') { width = va_arg(ap, int); fmt++; if (width < 0) { left = true; width = -width; } }
		else while (*fmt >= '0' && *fmt <= '9') width = width * 10 + *fmt++ - '0';
		if (*fmt == '.') {
			prec = 0; fmt++;
			if (*fmt == '*') { prec = va_arg(ap, int); fmt++; }
			else while (*fmt >= '0' && *fmt <= '9') prec = prec * 10 + *fmt++ - '0';
		}
		while (*fmt == 'l' || *fmt == 'z') { lng = 1; fmt++; }
		while (*fmt == 'h') fmt++;
		char tmp[72]; const char *s = tmp; int n = 0; char sign = 0; const char *pre = "";
		u64 v; int base = 10; bool up = false;
		switch (*fmt) {
		case 'c': tmp[0] = va_arg(ap, int); n = 1; zero = false; goto str;
		case 's':
			s = va_arg(ap, const char *); if (!s) s = "(null)";
			n = prec >= 0 ? strnlen(s, prec) : strlen(s); zero = false;
		str:
			for (int i = n; !left && i < width; i++) OUT(' ');
			for (int i = 0; i < n; i++) OUT(s[i]);
			for (int i = n; left && i < width; i++) OUT(' ');
			continue;
		case '%': OUT('%'); continue;
		case 'd': case 'i': {
			s64 x = lng ? va_arg(ap, s64) : va_arg(ap, s32);
			if (x < 0) { sign = '-'; v = -(u64)x; } else { v = x; sign = plus ? '+' : space ? ' ' : 0; }
			break; }
		case 'p': v = (u64)va_arg(ap, void *); base = 16; pre = "0x"; break;
		case 'X': up = true; __attribute__((fallthrough));
		case 'x': base = 16; v = lng ? va_arg(ap, u64) : va_arg(ap, u32); if (alt && v) pre = up ? "0X" : "0x"; break;
		case 'o': base = 8; v = lng ? va_arg(ap, u64) : va_arg(ap, u32); if (alt) pre = "0"; break;
		case 'u': v = lng ? va_arg(ap, u64) : va_arg(ap, u32); break;
		default: OUT('%'); if (!*fmt) goto done; OUT(*fmt); continue;
		}
		char *e = tmp + sizeof(tmp), *p = e;
		const char *dig = up ? "0123456789ABCDEF" : "0123456789abcdef";
		do { *--p = dig[v % base]; v /= base; } while (v);
		n = e - p;
		int zeros = prec > n ? prec - n : 0, plen = strlen(pre) + (sign ? 1 : 0);
		if (prec < 0 && zero && !left && width > n + plen) zeros = width - n - plen;
		int pad = width - n - zeros - plen;
		for (int i = 0; !left && i < pad; i++) OUT(' ');
		if (sign) OUT(sign);
		while (*pre) OUT(*pre++);
		while (zeros-- > 0) OUT('0');
		while (p < e) OUT(*p++);
		for (int i = 0; left && i < pad; i++) OUT(' ');
	}
done:
	if (size) buf[o < size ? o : size - 1] = 0;
	return o;
}
int snprintf(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap; va_start(ap, fmt); int r = vsnprintf(buf, size, fmt, ap); va_end(ap); return r;
}
