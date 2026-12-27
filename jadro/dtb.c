/* Kicia - czytanie opisu sprzętu (DTB): ile jest RAM-u, gdzie leży initramfs, parametry startu. */
#include "mm.h"
char boot_cmdline[1024];
u64 initrd_start, initrd_end, ram_base, ram_size;
u64 dtb_pa, dtb_len;
static u32 be32(const void *p) { return __builtin_bswap32(*(const u32 *)p); }
static u64 be_n(const u8 *p, u32 len) { return len >= 8 ? (u64)be32(p) << 32 | be32(p + 4) : be32(p); }

void dtb_parse(void *dtb)
{
	const u8 *b = dtb;
	if (be32(b) != 0xd00dfeed) panic("brak opisu sprzętu (DTB)");
	dtb_pa = __pa(dtb); dtb_len = be32(b + 4);
	const u8 *p = b + be32(b + 8); const char *str = dtb + be32(b + 12);
	char node[64] = ""; int depth = 0;
	for (;;) {
		u32 tok = be32(p); p += 4;
		if (tok == 1) {
			if (++depth == 2) strlcpy(node, (const char *)p, sizeof(node));
			p += ALIGN_UP(strlen((const char *)p) + 1, 4);
		} else if (tok == 2) { if (--depth < 2) node[0] = 0; }
		else if (tok == 3) {
			u32 len = be32(p); const char *name = str + be32(p + 4); const u8 *v = p + 8;
			p = v + ALIGN_UP(len, 4);
			if (depth != 2) continue;
			if (!strncmp(node, "memory", 6) && !strcmp(name, "reg")) { ram_base = be_n(v, 8); ram_size = be_n(v + 8, 8); }
			else if (!strcmp(node, "chosen")) {
				if (!strcmp(name, "bootargs")) strlcpy(boot_cmdline, (const char *)v, sizeof(boot_cmdline));
				else if (!strcmp(name, "linux,initrd-start")) initrd_start = be_n(v, len);
				else if (!strcmp(name, "linux,initrd-end")) initrd_end = be_n(v, len);
				else if (!strcmp(name, "rng-seed")) for (u32 i = 0; i + 8 <= len; i += 8) random_mix(be_n(v + i, 8));
			}
		} else if (tok == 9) break;
	}
	if (ram_size > 3UL << 30) ram_size = 3UL << 30;	/* tyle obejmuje nasza mapa */
}
/* Szuka "klucz=wartość" (albo samego "klucz") w parametrach startu. */
bool cmdline_get(const char *key, char *out, size_t n)
{
	size_t kl = strlen(key);
	for (const char *p = boot_cmdline; *p;) {
		while (*p == ' ') p++;
		size_t l = 0; while (p[l] && p[l] != ' ') l++;
		if (l >= kl && !strncmp(p, key, kl) && (l == kl || p[kl] == '=')) {
			size_t vl = l > kl ? l - kl - 1 : 0;
			if (n) { if (vl > n - 1) vl = n - 1; memcpy(out, p + kl + 1, vl); out[vl] = 0; }
			return true;
		}
		p += l;
	}
	return false;
}
