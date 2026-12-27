/* Kicia - wypakowuje pliki startowe (archiwum cpio "newc") do katalogu głównego w pamięci. */
#include "vfs.h"

struct cpio { u32 ino, mode, uid, gid, nlink, mtime, size, devma, devmi, rdevma, rdevmi, namesize, check; };
struct seen { struct seen *next; u32 ino, dev; struct inode *i; };	/* pliki o kilku nazwach */

static bool parse(const char *p, struct cpio *c)
{
	u32 *v = (u32 *)c;
	if (memcmp(p, "070701", 6) && memcmp(p, "070702", 6)) return false;
	for (int i = 0; i < 13; i++) {
		char h[9]; memcpy(h, p + 6 + i * 8, 8); h[8] = 0;
		v[i] = strtoul(h, NULL, 16);
	}
	return true;
}
/* Tworzy wpis i zwraca jego i-węzeł. Brakujące katalogi po drodze powstają same. */
static struct inode *put(char *path, struct cpio *c, const char *target)
{
	int e = kern_mknod(path, c->mode, MKDEV(c->rdevma, c->rdevmi), target);
	if (e == -ENOENT)
		for (char *s = strchr(path + 1, '/'); s; s = strchr(s + 1, '/')) { *s = 0; kern_mknod(path, S_IFDIR | 0755, 0, NULL); *s = '/'; }
	if (e == -ENOENT) e = kern_mknod(path, c->mode, MKDEV(c->rdevma, c->rdevmi), target);
	if (e && !(e == -EEXIST && S_ISDIR(c->mode))) return ERR_PTR(e);
	struct inode *i = kern_inode(path, false);
	if (IS_ERR(i)) return i;
	i->mode = c->mode; i->uid = c->uid; i->gid = c->gid;
	i->mtime = i->atime = i->ctime = (struct timespec){ c->mtime, 0 };
	return i;
}
/* Następny plik z archiwum: nagłówek do c, nazwa bez "/" z przodu, dane. NULL = koniec albo błąd. */
static const char *next(const char *p, const char *end, struct cpio *c, const char **name, const char **data, bool loud)
{
	while (p + 110 <= end) {
		if (!*p) { p += 4; continue; }		/* wyrównanie między sklejonymi archiwami */
		if (!parse(p, c)) { if (loud) printk("Pliki startowe: zły nagłówek%s\n", (u8)*p == 0x1f ? " (archiwum jest spakowane, a ma nie być)" : ""); break; }
		*name = p + 110; *data = p + ALIGN_UP(110UL + c->namesize, 4);
		if (!c->namesize || c->namesize > 4000 || *data > end || c->size > (u64)(end - *data)) { if (loud) printk("Pliki startowe: archiwum jest ucięte.\n"); break; }
		p = *data + ALIGN_UP((u64)c->size, 4);
		if (!strcmp(*name, "TRAILER!!!")) continue;
		while (**name == '/' || (**name == '.' && (*name)[1] == '/')) ++*name;
		if (**name && strcmp(*name, ".")) return p;
	}
	return NULL;
}
void initramfs_unpack(void)
{
	const char *start = __va(initrd_start), *end = __va(initrd_end), *p, *name, *data; int files = 0; struct seen *seen = NULL, *s;
	if (!initrd_start || initrd_end <= initrd_start) { printk("Brak plików startowych (initramfs).\n"); return; }
	char *path = kmalloc(4096), *link = kmalloc(4096); struct cpio c; struct inode *i;
	BUG_ON(!path || !link);
	path[0] = '/';
	for (p = start; (p = next(p, end, &c, &name, &data, true));) {
		strlcpy(path + 1, name, 4095);
		if (S_ISLNK(c.mode)) { size_t l = min((size_t)c.size, 4095UL); memcpy(link, data, l); link[l] = 0; }
		bool multi = S_ISREG(c.mode) && c.nlink > 1;
		for (s = multi ? seen : NULL; s; s = s->next) if (s->ino == c.ino && s->dev == (c.devma << 20 | c.devmi)) break;
		if (s) { int e = kern_link(path, s->i); i = e ? ERR_PTR(e) : igrab(s->i); }
		else i = put(path, &c, S_ISLNK(c.mode) ? link : NULL);
		if (IS_ERR(i)) { printk("Pliki startowe: %s: błąd %ld\n", path, -PTR_ERR(i)); continue; }
		if (S_ISREG(c.mode) && c.size) {
			if (tmpfs_write(i, data, c.size, 0) != (ssize_t)c.size) printk("Pliki startowe: za mało pamięci na %s\n", path);
			i->mtime = i->ctime = (struct timespec){ c.mtime, 0 };
		}
		files++;
		if (multi && !s && (s = kmalloc(sizeof(*s)))) { *s = (struct seen){ seen, c.ino, c.devma << 20 | c.devmi, i }; seen = s; }
		else iput(i);
	}
	while (seen) { s = seen; seen = s->next; iput(s->i); kfree(s); }
	/* Dokładanie plików zmieniło daty katalogów, więc ustawiamy je na końcu. */
	for (p = start; (p = next(p, end, &c, &name, &data, false));) if (S_ISDIR(c.mode)) {
		strlcpy(path + 1, name, 4095);
		if (!IS_ERR(i = kern_inode(path, false))) { i->mtime = (struct timespec){ c.mtime, 0 }; iput(i); }
	}
	kfree(path); kfree(link);
	printk("Pliki startowe: %d, razem %lu KB\n", files, tmpfs_pages << (PAGE_SHIFT - 10));
}
