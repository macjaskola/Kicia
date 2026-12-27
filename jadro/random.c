/* Kicia - liczby losowe: ChaCha20 zasilany ziarnem z maszyny i drobnymi różnicami czasu. */
#include "kernel.h"
static u32 key[8]; static u64 ctr; static u32 mixpos;
void random_mix(u64 v) { key[mixpos++ % 8] ^= (u32)v; key[mixpos++ % 8] ^= v >> 32; ctr += v | 1; }
#define R(a, n) (((a) << (n)) | ((a) >> (32 - (n))))
#define Q(a, b, c, d) (a += b, d = R(d ^ a, 16), c += d, b = R(b ^ c, 12), a += b, d = R(d ^ a, 8), c += d, b = R(b ^ c, 7))
static void block(u32 out[16])
{
	u32 s[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574 };
	memcpy(s + 4, key, 32); s[12] = ctr; s[13] = ctr >> 32; ctr++;
	memcpy(out, s, 64); u32 *x = out;
	for (int i = 0; i < 10; i++) {
		Q(x[0], x[4], x[8], x[12]); Q(x[1], x[5], x[9], x[13]); Q(x[2], x[6], x[10], x[14]); Q(x[3], x[7], x[11], x[15]);
		Q(x[0], x[5], x[10], x[15]); Q(x[1], x[6], x[11], x[12]); Q(x[2], x[7], x[8], x[13]); Q(x[3], x[4], x[9], x[14]);
	}
	for (int i = 0; i < 16; i++) x[i] += s[i];
}
void get_random_bytes(void *p, size_t n)
{
	u32 b[16]; u8 *d = p;
	key[mixpos++ % 8] ^= (u32)read_sysreg(cntvct_el0);
	while (n) { size_t l = min(n, (size_t)64); block(b); memcpy(d, b, l); d += l; n -= l; }
	block(b); memcpy(key, b, 32);		/* poprzednich liczb nie da się odtworzyć */
}
void random_init(void) { for (int i = 0; i < 16; i++) { random_mix(read_sysreg(cntvct_el0) * 0x9e3779b97f4a7c15UL); udelay(1); } random_mix(realtime_ns()); }
