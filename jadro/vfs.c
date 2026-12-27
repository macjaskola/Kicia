/* Kicia - wspólna warstwa plików: ścieżki, montowanie, deskryptory i wywołania systemowe. */
#include "vfs.h"
#include "blk.h"

#define PATH_MAX 4096
#define NAME_MAX 255
#define MAX_LINKS 40
#define IO_CHUNK 65536UL
#define IO_MAX 0x7ffff000UL
#define W_FOLLOW 1		/* rozwiń też ostatnie dowiązanie */
#define W_EMPTY 2		/* pusta ścieżka = sam deskryptor (AT_EMPTY_PATH) */

static LIST_HEAD(mounts);
static struct mount *root_mnt, *anon_mnt, *shm_mnt;
static struct super anon_sb = { .refs = 1, .type = "pipefs" };

/* ---- i-węzły ---- */
struct timespec now_ts(void) { u64 n = realtime_ns(); return (struct timespec){ n / NSEC_PER_SEC, n % NSEC_PER_SEC }; }
u64 new_dev(void) { static u32 n; n++; return MKDEV(0, n); }
void inode_init(struct inode *i, u32 mode, u64 dev)
{
	static u64 ino;
	i->refs = 1; i->ino = ++ino; i->dev = dev; i->mode = mode; i->nlink = 1;
	i->uid = current->euid; i->gid = current->egid;
	i->atime = i->mtime = i->ctime = now_ts();
}
void iput(struct inode *i)
{
	if (!i || --i->refs) return;
	if (i->pipe) fifo_free(i);
	if (i->iops && i->iops->destroy) i->iops->destroy(i); else kfree(i);
}
static int may_as(struct inode *i, int mask, u32 uid)
{
	if (!uid) return (mask & MAY_X) && !S_ISDIR(i->mode) && !(i->mode & 0111) ? -EACCES : 0;
	u32 m = uid == i->uid ? i->mode >> 6 : in_group(i->gid) ? i->mode >> 3 : i->mode;
	return (m & mask) == mask ? 0 : -EACCES;
}
int inode_may(struct inode *i, int mask) { return may_as(i, mask, current->euid); }
static bool owner_or_root(struct inode *i) { return !current->euid || current->euid == i->uid; }

/* ---- dentry i punkty montowania ---- */
static void mnt_put(struct mount *m)
{
	if (--m->refs) return;
	if (!--m->sb->refs && m->sb->kill) m->sb->kill(m->sb);
	kfree(m->source); kfree(m);
}
static struct dentry *dnew(struct dentry *parent, struct mount *m, const char *name, size_t len, struct inode *i)	/* przejmuje i */
{
	struct dentry *d = kzalloc(sizeof(*d));
	if (!d || !(d->name = kstrndup(name, len))) { kfree(d); iput(i); return ERR_PTR(-ENOMEM); }
	d->refs = 1; d->len = len; d->inode = i; d->mnt = m; m->refs++;
	list_init(&d->children); list_init(&d->sibling);
	if (parent) { d->parent = dget(parent); list_add(&d->sibling, &parent->children); }
	return d;
}
void dput(struct dentry *d)
{
	while (d && !--d->refs) {
		struct dentry *p = d->parent; struct mount *m = d->mnt; struct file *f = d->file;
		list_del(&d->sibling); iput(d->inode); kfree(d->name); kfree(d);
		if (f) fput(f);
		mnt_put(m);
		d = p;
	}
}
struct dentry *file_dentry(struct file *f)
{
	if (f->dentry) return dget(f->dentry);
	char name[40]; u32 m = f->inode->mode;
	int l = snprintf(name, sizeof(name), "%s:[%lu]", S_ISFIFO(m) ? "pipe" : S_ISSOCK(m) ? "socket" : "anon_inode", f->inode->ino);
	struct dentry *d = dnew(NULL, anon_mnt, name, l, igrab(f->inode));
	if (!IS_ERR(d)) d->file = get_file(f);
	return d;
}
static struct dentry *cur_root(void) { return current->fs ? current->fs->root : root_mnt->root; }
static struct dentry *cur_dir(void) { return current->fs ? current->fs->cwd : root_mnt->root; }
static struct dentry *cross_down(struct dentry *d)	/* wchodzi do tego, co zamontowano na d */
{
	while (d->mounted) { struct dentry *r = dget(d->mounted->root); dput(d); d = r; }
	return d;
}
static struct dentry *dotdot(struct dentry *d)
{
	struct dentry *root = cur_root();
	while (d != root && !d->parent && d->mnt->at) d = d->mnt->at;
	return cross_down(dget(d == root || !d->parent ? d : d->parent));
}
static struct dentry *child(struct dentry *dir, const char *name, size_t len)
{
	struct inode *di = dir->inode, *i; struct dentry *d;
	if (!S_ISDIR(di->mode) || !di->iops || !di->iops->lookup) return ERR_PTR(-ENOTDIR);
	int e = inode_may(di, MAY_X);
	if (e) return ERR_PTR(e);
	if (IS_ERR(i = di->iops->lookup(di, name, len))) return (void *)i;
	list_for_each(d, &dir->children, sibling) if (!d->gone && d->len == len && !memcmp(d->name, name, len)) {
		if (d->inode == i || (d->inode->ino == i->ino && d->inode->dev == i->dev)) { iput(i); return cross_down(dget(d)); }
		d->gone = true;		/* pod tą nazwą jest już coś innego */
		break;
	}
	return dnew(dir, dir->mnt, name, len, i);
}
/* Ścieżka od katalogu głównego bieżącego programu. Zwraca miejsce wewnątrz buf albo NULL. */
char *dentry_path(struct dentry *d, char *buf, size_t n)
{
	struct dentry *root = cur_root(); char *p = buf + n; bool any = false;
#define PREPEND(s, l) do { if (p - buf < (l)) return NULL; p -= (l); memcpy(p, (s), (l)); } while (0)
	PREPEND("", 1);
	if (d->gone) PREPEND(" (deleted)", 10);
	while (d != root) {
		if (!d->parent) {
			if (d->mnt->at) { d = d->mnt->at; continue; }
			if (d->len) { PREPEND(d->name, d->len); any = true; }
			break;
		}
		PREPEND(d->name, d->len); PREPEND("/", 1); any = true;
		d = d->parent;
	}
	if (!any) PREPEND("/", 1);
	return p;
}
char *file_path(struct file *f, char *buf, size_t n)
{
	struct dentry *d = file_dentry(f); char *p = IS_ERR(d) ? NULL : dentry_path(d, buf, n);
	if (!IS_ERR(d)) dput(d);
	if (!p) { strlcpy(buf, "?", n); p = buf; }
	return p;
}

/* Montuje sb (przejmuje jego referencję) z korzeniem w ri. at=NULL: bez miejsca w drzewie. */
static struct mount *mount_new(struct dentry *at, struct super *sb, struct inode *ri, const char *type, const char *source, u32 flags)
{
	static int ids = 20;
	struct mount *m = kzalloc(sizeof(*m));
	if (m) { m->refs = 1; m->sb = sb; m->type = type; m->flags = flags; m->id = ids++; m->source = kstrdup(source); }
	if (!m || !m->source) { kfree(m); if (!--sb->refs && sb->kill) sb->kill(sb); return ERR_PTR(-ENOMEM); }
	if (ri) {
		struct dentry *r = dnew(NULL, m, "", 0, igrab(ri));
		if (IS_ERR(r)) { mnt_put(m); return (void *)r; }
		m->root = r;
	}
	list_init(&m->list);
	if (at) { m->at = dget(at); at->mounted = m; }
	if (at || !root_mnt) list_add_tail(&m->list, &mounts);
	return m;
}
static void detach(struct mount *m)
{
	struct mount *x;
again:	list_for_each(x, &mounts, list) if (x->at && x->at->mnt == m) { detach(x); goto again; }
	struct dentry *at = m->at, *r = m->root;
	at->mounted = NULL; m->at = NULL; m->root = NULL; list_del(&m->list);
	dput(r); dput(at); mnt_put(m);
}
void mounts_show(struct seq *s, bool info)
{
	static const struct { u32 f; const char *n; } fl[] = { { MS_NOSUID, ",nosuid" }, { MS_NODEV, ",nodev" }, { MS_NOEXEC, ",noexec" }, { MS_NOATIME, ",noatime" } };
	char *buf = kmalloc(PATH_MAX), *esc = kmalloc(PATH_MAX * 2), opt[96]; struct mount *m;
	if (!buf || !esc) goto out;
	list_for_each(m, &mounts, list) {
		char *p = dentry_path(m->root, buf, PATH_MAX), *q = esc;
		if (!p) continue;
		for (; *p && q < esc + PATH_MAX * 2 - 5; p++) if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\\') q += snprintf(q, 5, "\\%03o", (u8)*p); else *q++ = *p;
		*q = 0;
		if (info) seq_printf(s, "%d %d %lu:%lu / ", m->id, m->at ? m->at->mnt->id : m->id, MAJOR(m->sb->dev), MINOR(m->sb->dev));
		else seq_printf(s, "%s ", m->source);
		seq_printf(s, "%s %s%s%s", esc, info ? "" : m->type, info ? "" : " ", (m->flags & MS_RDONLY) || m->sb->ro ? "ro" : "rw");
		for (u32 i = 0; i < ARRAY_SIZE(fl); i++) if (m->flags & fl[i].f) seq_printf(s, "%s", fl[i].n);
		if (!(m->flags & MS_NOATIME)) seq_printf(s, ",relatime");
		opt[0] = 0; if (m->sb->show) m->sb->show(m->sb, opt, sizeof(opt));
		if (info) seq_printf(s, " - %s %s rw%s\n", m->type, m->source, opt);
		else seq_printf(s, "%s 0 0\n", opt);
	}
out:	kfree(buf); kfree(esc);
}

/* ---- chodzenie po ścieżkach ---- */
struct walk {
	struct dentry *dir;		/* dotąd doszliśmy */
	char *buf, *rest;		/* cała ścieżka (kmalloc) i to, co zostało */
	char *name; size_t len;		/* ostatni składnik */
	enum { NORM, NONE, DOT, DOTDOT } type;
	bool slash;			/* ścieżka kończy się na "/": ma to być katalog */
	int links;
};
static void walk_end(struct walk *w) { if (w->dir) dput(w->dir); kfree(w->buf); w->dir = NULL; w->buf = NULL; }
static int walk_start(struct walk *w, int dfd, char *path)	/* przejmuje path */
{
	memset(w, 0, sizeof(*w));
	if (IS_ERR(path)) return PTR_ERR(path);
	w->buf = w->rest = path;
	if (!*path) { walk_end(w); return -ENOENT; }
	if (*path == '/') w->dir = dget(cur_root());
	else if (dfd == AT_FDCWD) w->dir = dget(cur_dir());
	else {
		struct file *f = fget(dfd); int e = 0;
		if (!f) e = -EBADF; else if (!f->dentry || !S_ISDIR(f->inode->mode)) e = -ENOTDIR; else w->dir = dget(f->dentry);
		if (f) fput(f);
		if (e) { walk_end(w); return e; }
	}
	return 0;
}
static char *getname(const char *upath)
{
	char *k = kmalloc(PATH_MAX);
	if (!k) return ERR_PTR(-ENOMEM);
	long r = strncpy_from_user(k, upath, PATH_MAX);
	if (r < 0) { kfree(k); return ERR_PTR(r); }
	return k;
}
static int walk_user(struct walk *w, int dfd, const char *upath) { return walk_start(w, dfd, getname(upath)); }

/* Dowiązanie d (przejmowane) wstawia na początek pozostałej ścieżki. */
static int walk_link(struct walk *w, struct dentry *d, char *rest)
{
	const struct inode_ops *op = d->inode->iops; int e = 0;
	if (++w->links > MAX_LINKS) { dput(d); return -ELOOP; }
	if (op->follow) {
		struct dentry *t = op->follow(d->inode);
		dput(d);
		if (IS_ERR(t)) return PTR_ERR(t);
		dput(w->dir); w->dir = t; w->rest = rest;
		return 0;
	}
	char *t = op->readlink(d->inode), *nb;
	dput(d);
	if (IS_ERR(t)) return PTR_ERR(t);
	size_t a = strlen(t), b = strlen(rest);
	if (!a) e = -ENOENT; else if (a + b >= PATH_MAX) e = -ENAMETOOLONG;
	else if (!(nb = kmalloc(a + b + 1))) e = -ENOMEM;
	else {
		memcpy(nb, t, a); memcpy(nb + a, rest, b + 1);
		kfree(w->buf); w->buf = w->rest = nb;
		if (*nb == '/') { dput(w->dir); w->dir = dget(cur_root()); }
	}
	kfree(t);
	return e;
}
static struct dentry *walk_last(struct walk *w)
{
	if (w->type == DOTDOT) return dotdot(w->dir);
	if (w->type != NORM) return S_ISDIR(w->dir->inode->mode) || (w->type == NONE && !w->slash) ? dget(w->dir) : ERR_PTR(-ENOTDIR);
	return child(w->dir, w->name, w->len);
}
/* Dochodzi do katalogu, w którym leży ostatni składnik ścieżki. */
static int walk_parent(struct walk *w)
{
	for (w->slash = false;;) {
		char *s = w->rest, *e;
		while (*s == '/') { s++; w->slash = true; }
		if (!*s) { w->type = NONE; w->name = s; w->len = 0; return 0; }
		for (e = s; *e && *e != '/';) e++;
		w->name = s; w->len = e - s;
		if (w->len > NAME_MAX) return -ENAMETOOLONG;
		w->type = *s != '.' ? NORM : w->len == 1 ? DOT : w->len == 2 && s[1] == '.' ? DOTDOT : NORM;
		w->slash = *e == '/';
		char *after = e; while (*after == '/') after++;
		if (!*after) return 0;
		struct dentry *d = walk_last(w);
		if (IS_ERR(d)) return PTR_ERR(d);
		if (S_ISLNK(d->inode->mode)) { int r = walk_link(w, d, e); if (r) return r; continue; }
		dput(w->dir); w->dir = d; w->rest = after;
		if (!S_ISDIR(d->inode->mode)) return -ENOTDIR;
	}
}
static struct dentry *walk_all(struct walk *w, int flags)
{
	for (;;) {
		int e = walk_parent(w);
		if (e) return ERR_PTR(e);
		struct dentry *d = walk_last(w);
		if (IS_ERR(d)) return d;
		if (S_ISLNK(d->inode->mode) && ((flags & W_FOLLOW) || w->slash) && w->type == NORM) {
			char *r = w->name + w->len;
			if ((e = walk_link(w, d, r))) return ERR_PTR(e);
			continue;
		}
		if (w->slash && !S_ISDIR(d->inode->mode)) { dput(d); return ERR_PTR(-ENOTDIR); }
		return d;
	}
}
static struct dentry *user_path(int dfd, const char *upath, int flags)
{
	char *k = upath || !(flags & W_EMPTY) ? getname(upath) : NULL; struct walk w;
	if (IS_ERR(k)) return (void *)k;
	if ((flags & W_EMPTY) && (!k || !*k)) {
		kfree(k);
		if (dfd == AT_FDCWD) return dget(cur_dir());
		struct file *f = fget(dfd);
		if (!f) return ERR_PTR(-EBADF);
		struct dentry *d = file_dentry(f);
		fput(f); return d;
	}
	int e = walk_start(&w, dfd, k);
	if (e) return ERR_PTR(e);
	struct dentry *d = walk_all(&w, flags);
	walk_end(&w);
	return d;
}
static struct dentry *kern_path(const char *path, int flags)
{
	char *k = kstrdup(path); struct walk w;
	int e = walk_start(&w, AT_FDCWD, k ? k : ERR_PTR(-ENOMEM));
	if (e) return ERR_PTR(e);
	struct dentry *d = walk_all(&w, flags);
	walk_end(&w);
	return d;
}
static bool ro(struct dentry *d) { return (d->mnt->flags & MS_RDONLY) || d->mnt->sb->ro; }

/* Tworzy wpis opisany przez w (po walk_parent). what!=NULL: twarde dowiązanie. */
static int make(struct walk *w, u32 mode, u64 rdev, const char *target, struct inode *what)
{
	struct inode *dir = w->dir->inode; int e;
	if (!S_ISDIR(dir->mode)) return -ENOTDIR;
	if (w->type != NORM) return -EEXIST;
	struct dentry *d = walk_last(w);
	if (!IS_ERR(d)) { dput(d); return -EEXIST; }
	if (PTR_ERR(d) != -ENOENT) return PTR_ERR(d);
	if (w->slash && !S_ISDIR(mode)) return -ENOENT;
	if (ro(w->dir)) return -EROFS;
	if ((e = inode_may(dir, MAY_W | MAY_X))) return e;
	if (what ? !dir->iops->link : !dir->iops->create) return -EPERM;
	return what ? dir->iops->link(dir, w->name, w->len, what) : dir->iops->create(dir, w->name, w->len, mode, rdev, target);
}
static u32 cur_umask(void) { return current->fs ? current->fs->umask : 0; }
static int make_at(int dfd, char *path, u32 mode, u64 rdev, const char *target, struct inode *what)
{
	struct walk w; int e = walk_start(&w, dfd, path);
	if (e) return e;
	if (!(e = walk_parent(&w))) e = make(&w, mode, rdev, target, what);
	walk_end(&w);
	return e;
}
int kern_mknod(const char *path, u32 mode, u64 rdev, const char *target)
{
	char *k = kstrdup(path);
	return make_at(AT_FDCWD, k ? k : ERR_PTR(-ENOMEM), mode, rdev, target, NULL);
}
int kern_link(const char *path, struct inode *what)
{
	char *k = kstrdup(path);
	return make_at(AT_FDCWD, k ? k : ERR_PTR(-ENOMEM), what->mode, 0, NULL, what);
}
struct inode *kern_inode(const char *path, bool follow)
{
	struct dentry *d = kern_path(path, follow ? W_FOLLOW : 0);
	if (IS_ERR(d)) return (void *)d;
	struct inode *i = igrab(d->inode);
	dput(d); return i;
}
int kern_mount(const char *path, struct super *sb, const char *source)
{
	struct dentry *d = kern_path(path, W_FOLLOW);
	if (IS_ERR(d)) return PTR_ERR(d);
	struct mount *m = mount_new(d, sb, sb->root, sb->type, source, 0);
	dput(d);
	return IS_ERR(m) ? PTR_ERR(m) : 0;
}

/* ---- struct file ---- */
static const struct file_ops path_ops;		/* O_PATH: sam uchwyt, bez czytania i pisania */
struct file *file_alloc(const struct file_ops *ops, u32 flags, void *priv, u32 imode)
{
	struct file *f = kzalloc(sizeof(*f)); struct inode *i = kzalloc(sizeof(*i));
	if (!f || !i) { kfree(f); kfree(i); return ERR_PTR(-ENOMEM); }
	inode_init(i, imode, anon_sb.dev);
	f->refs = 1; f->flags = flags & ~O_CLOEXEC; f->ops = ops; f->priv = priv; f->inode = i; i->fops = ops;
	list_init(&f->epoll);
	return f;
}
void fput(struct file *f)
{
	if (--f->refs) return;
	epoll_file_closed(f); locks_file_released(f);
	if (f->ops && f->ops->release) f->ops->release(f);
	iput(f->inode); dput(f->dentry); kfree(f);
}
static bool is_running(struct inode *i)		/* czy to plik działającego programu */
{
	struct task *t;
	list_for_each(t, &all_tasks, all) if (t->mm && t->mm->exe && t->mm->exe->inode == i) return true;
	return false;
}
static struct file *open_dentry(struct dentry *d, int flags)	/* przejmuje d */
{
	struct inode *i = d->inode; struct file *f; int e = 0;
	if (d->file && !(flags & O_PATH)) { f = get_file(d->file); dput(d); return f; }
	if (!(f = kzalloc(sizeof(*f)))) { dput(d); return ERR_PTR(-ENOMEM); }
	f->refs = 1; f->flags = (flags & ~(O_CREAT | O_EXCL | O_TRUNC | O_CLOEXEC)) | O_LARGEFILE;
	f->inode = igrab(i); f->dentry = d; f->ops = &path_ops; list_init(&f->epoll);
	if (flags & O_PATH) { f->flags &= ~O_LARGEFILE; return f; }
	switch (i->mode & S_IFMT) {
	case S_IFREG: case S_IFDIR:
		f->ops = i->fops;
		if (f->ops->open) e = f->ops->open(i, f);
		break;
	case S_IFIFO: e = fifo_open(i, f); break;
	case S_IFCHR: {
		const struct file_ops *op = chrdev_find(i->rdev, &f->priv);
		if (!op || (d->mnt->flags & MS_NODEV)) { e = op ? -EACCES : -ENXIO; break; }
		f->ops = op;
		if (op->open) e = op->open(i, f);
		break; }
	case S_IFBLK:
		if (d->mnt->flags & MS_NODEV) { e = -EACCES; break; }
		f->ops = &blkdev_ops; e = blkdev_ops.open(i, f); break;
	default: e = -ENXIO;
	}
	f->flags &= ~O_NOCTTY;
	if (!e) return f;
	iput(i); dput(d); kfree(f);
	return ERR_PTR(e);
}
static struct file *do_open(int dfd, char *path, int flags, u32 mode)	/* przejmuje path */
{
	struct walk w; struct dentry *d; bool made = false; struct file *f = NULL;
	if (flags & O_PATH) flags &= O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
	int acc = flags & O_ACCMODE, want = acc == O_RDONLY ? MAY_R : acc == O_WRONLY ? MAY_W : MAY_R | MAY_W;
	int e = walk_start(&w, dfd, path);
	if (e) return ERR_PTR(e);
	if ((e = (flags & (O_CREAT | O_DIRECTORY)) == (O_CREAT | O_DIRECTORY) ? -EINVAL : (flags & __O_TMPFILE) ? -EOPNOTSUPP : 0)) goto out;
	if (!(flags & O_CREAT)) d = walk_all(&w, (flags & O_NOFOLLOW) ? 0 : W_FOLLOW);
	else for (;;) {
		if ((e = walk_parent(&w))) goto out;
		d = walk_last(&w);
		if (IS_ERR(d)) {
			if (PTR_ERR(d) != -ENOENT) break;
			if (w.slash) { e = -EISDIR; goto out; }
			if ((e = make(&w, S_IFREG | (mode & 07777 & ~cur_umask()), 0, NULL, NULL))) goto out;
			d = walk_last(&w); made = true;
			break;
		}
		if (flags & O_EXCL) { dput(d); e = -EEXIST; goto out; }
		if (!S_ISLNK(d->inode->mode) || (flags & O_NOFOLLOW) || w.type != NORM) break;
		char *r = w.name + w.len;
		if ((e = walk_link(&w, d, r))) goto out;
	}
	if (IS_ERR(d)) { e = PTR_ERR(d); goto out; }
	struct inode *i = d->inode;
	if (S_ISLNK(i->mode) && !(flags & O_PATH)) e = -ELOOP;
	else if (S_ISDIR(i->mode) ? acc != O_RDONLY || (flags & O_CREAT) : false) e = -EISDIR;
	else if (!S_ISDIR(i->mode) && ((flags & O_DIRECTORY) || w.slash)) e = -ENOTDIR;
	else if (!(flags & O_PATH) && !made) {
		if (!d->file) e = inode_may(i, want | ((flags & O_TRUNC) ? MAY_W : 0));
		if (!e && S_ISREG(i->mode) && ((want & MAY_W) || (flags & O_TRUNC)))
			e = ro(d) ? -EROFS : (i->mode & 0111) && is_running(i) ? -ETXTBSY : 0;
		if (!e && (flags & O_TRUNC) && S_ISREG(i->mode) && i->iops->truncate) e = i->iops->truncate(i, 0);
	}
	if (e) dput(d);
	else if (IS_ERR(f = open_dentry(d, flags))) e = PTR_ERR(f);
out:	walk_end(&w);
	return e ? ERR_PTR(e) : f;
}
struct file *file_open(const char *kpath, int flags, u32 mode)
{
	char *k = kstrdup(kpath);
	return do_open(AT_FDCWD, k ? k : ERR_PTR(-ENOMEM), flags, mode);
}
ssize_t kernel_read(struct file *f, void *buf, size_t n, loff_t pos)
{
	size_t o = 0;
	if (!f->ops->read) return -EINVAL;
	while (o < n) {
		ssize_t r = f->ops->read(f, (char *)buf + o, n - o, &pos);
		if (r < 0) return o ? (ssize_t)o : r;
		if (!r) break;
		o += r;
	}
	return o;
}
int file_check_exec(struct file *f)
{
	if (!S_ISREG(f->inode->mode) || (f->dentry && (f->dentry->mnt->flags & MS_NOEXEC))) return -EACCES;
	return inode_may(f->inode, MAY_X);
}
struct file *shmem_file_create(u64 size, const char *name)
{
	extern struct inode *tmpfs_inode(struct super *sb, u32 mode, u64 size);
	char nm[NAME_MAX + 16]; struct dentry *d;
	int l = snprintf(nm, sizeof(nm), "/%s%s", strcmp(name, "zero") ? "" : "dev/", name);
	struct inode *i = tmpfs_inode(shm_mnt->sb, S_IFREG | 0600, size);
	if (IS_ERR(i)) return (void *)i;
	if (IS_ERR(d = dnew(NULL, shm_mnt, nm, min((size_t)l, sizeof(nm) - 1), i))) return (void *)d;
	d->gone = true;
	return open_dentry(d, O_RDWR);
}

/* ---- tablice deskryptorów ---- */
struct files *files_new(void) { struct files *t = kzalloc(sizeof(*t)); if (t) t->refs = 1; return t; }
struct files *files_dup(struct files *o)
{
	struct files *t = kmalloc(sizeof(*t));
	if (!t) return NULL;
	*t = *o; t->refs = 1;
	for (int i = 0; i < NR_OFILE; i++) if (t->fd[i]) t->fd[i]->refs++;
	return t;
}
static void fd_close(struct files *t, int i) { struct file *f = t->fd[i]; t->fd[i] = NULL; t->cloexec[i] = 0; if (f) { locks_fd_closed(t, f); fput(f); } }
void files_put(struct files *t)
{
	if (!t || --t->refs) return;
	for (int i = 0; i < NR_OFILE; i++) if (t->fd[i]) fd_close(t, i);
	kfree(t);
}
void files_close_on_exec(struct files *t) { for (int i = 0; i < NR_OFILE; i++) if (t->cloexec[i]) fd_close(t, i); }
struct fs_ctx *fs_new(void)
{
	struct fs_ctx *c = kzalloc(sizeof(*c));
	if (c) { c->refs = 1; c->root = dget(root_mnt->root); c->cwd = dget(root_mnt->root); c->umask = 022; }
	return c;
}
struct fs_ctx *fs_dup(struct fs_ctx *o)
{
	struct fs_ctx *c = kmalloc(sizeof(*c));
	if (c) { *c = *o; c->refs = 1; dget(c->root); dget(c->cwd); }
	return c;
}
void fs_put(struct fs_ctx *c) { if (!c || --c->refs) return; dput(c->cwd); dput(c->root); kfree(c); }

struct file *fget(int fd)
{
	struct files *t = current->files;
	return t && (u32)fd < NR_OFILE && t->fd[fd] ? get_file(t->fd[fd]) : NULL;
}
static struct file *fget_io(int fd)	/* jak fget, ale bez uchwytów O_PATH */
{
	struct file *f = fget(fd);
	if (f && (f->flags & O_PATH)) { fput(f); f = NULL; }
	return f;
}
static u32 fd_limit(void) { return min(current->proc->rlim[RLIMIT_NOFILE].rlim_cur, (u64)NR_OFILE); }
static int fd_put_at(struct file *f, u32 from, bool cloexec)
{
	struct files *t = current->files;
	for (u32 i = from, n = fd_limit(); i < n; i++) if (!t->fd[i]) { t->fd[i] = f; t->cloexec[i] = cloexec; return i; }
	return -EMFILE;
}
int fd_install(struct file *f, bool cloexec) { return fd_put_at(f, 0, cloexec); }

/* ---- czytanie i pisanie ---- */
struct iter { struct iovec *v; u32 n; size_t off; };
static size_t iter_copy(struct iter *it, char *k, size_t n, bool to_user)	/* ile się udało */
{
	size_t done = 0;
	while (done < n && it->n) {
		size_t l = min(n - done, it->v->iov_len - it->off); char *u = (char *)it->v->iov_base + it->off;
		if (l && (to_user ? copy_to_user(u, k + done, l) : copy_from_user(k + done, u, l))) break;
		done += l; it->off += l;
		if (it->off == it->v->iov_len) { it->v++; it->n--; it->off = 0; }
	}
	return done;
}
/* Długie kopiowanie wpuszcza co kilka milisekund przerwania i innych. */
static void breathe(u64 *since)
{
	if (ktime_ns() - *since < 5 * NSEC_PER_MSEC) return;
	__asm__ volatile("msr daifclr, #2; isb; msr daifset, #2" ::: "memory");
	if (current->need_resched && current->mm) schedule();
	*since = ktime_ns();
}
static char *io_buf(size_t want, size_t *got)
{
	char *b = kmalloc(*got = min(want, IO_CHUNK));
	if (!b && *got > PAGE_SIZE) b = kmalloc(*got = PAGE_SIZE);
	return b;
}
static ssize_t do_io(struct file *f, struct iter *it, size_t total, loff_t *pos, bool write)
{
	const struct file_ops *op = f->ops; struct inode *i = f->inode; u32 m = i->mode;
	if (write ? !file_writable(f) : !file_readable(f)) return -EBADF;
	if (S_ISDIR(m)) return -EISDIR;
	if (write ? !op->write : !op->read) return -EINVAL;
	if (!total) return 0;
	total = min(total, IO_MAX);
	/* Pliki i /dev/zero czytamy do skutku. Terminal i potok: jeden odczyt, bo drugi mógłby czekać. */
	bool reg = S_ISREG(m), again = reg || (S_ISCHR(m) && (write || MAJOR(i->rdev) == 1)) || (write && S_ISFIFO(m));
	size_t cap, done = 0; ssize_t r = 0; u64 t0 = ktime_ns(); char *buf = io_buf(total, &cap);
	if (!buf) return -ENOMEM;
	while (done < total && !current->killed) {
		size_t n = min(total - done, cap), c;
		if (write) {
			if (!(c = iter_copy(it, buf, n, false))) { r = -EFAULT; break; }
			if (reg && (f->flags & O_APPEND)) *pos = i->size;
			while ((r = op->write(f, buf, c, pos)) == -ENOSPC && reg && disk_settle(i)) ;
			if (r < 0) break;
			done += r;
			if ((size_t)r < n || !again) break;
		} else {
			if ((r = op->read(f, buf, n, pos)) <= 0) break;
			c = iter_copy(it, buf, r, true); done += c;
			if (c < (size_t)r) { if (reg) *pos -= r - c; r = -EFAULT; break; }
			if ((size_t)r < n || !again) break;
		}
		breathe(&t0);
		if (write && reg) disk_throttle();
		disk_relax();
	}
	kfree(buf);
	if (reg && !write && done && !(f->flags & O_NOATIME) && f->dentry && !(f->dentry->mnt->flags & (MS_NOATIME | MS_RDONLY)) &&
	    (i->atime.tv_sec < i->mtime.tv_sec || (i->atime.tv_sec == i->mtime.tv_sec && i->atime.tv_nsec <= i->mtime.tv_nsec))) i->atime = now_ts();
	return done ? (ssize_t)done : r;
}
static ssize_t io_one(int fd, void *u, size_t n, loff_t *at, bool write)
{
	struct file *f = fget_io(fd);
	if (!f) return -EBADF;
	struct iovec v = { u, n }; struct iter it = { &v, 1, 0 };
	ssize_t r = at && !f->ops->llseek ? -ESPIPE : at && *at < 0 ? -EINVAL : do_io(f, &it, n, at ? at : &f->pos, write);
	fput(f);
	return r;
}
static ssize_t io_vec(int fd, const struct iovec *uv, u32 cnt, loff_t *at, bool write)
{
	struct iovec fast[8], *v = fast; ssize_t r = -EFAULT; size_t total = 0; struct file *f;
	if (cnt > 1024) return -EINVAL;
	if (!(f = fget_io(fd))) return -EBADF;
	if (cnt > 8 && !(v = kmalloc(cnt * sizeof(*v)))) { fput(f); return -ENOMEM; }
	if (copy_from_user(v, uv, cnt * sizeof(*v))) goto out;
	for (u32 i = 0; i < cnt; i++) if (v[i].iov_len > IO_MAX) { r = -EINVAL; goto out; } else total += v[i].iov_len;
	struct iter it = { v, cnt, 0 };
	r = at && !f->ops->llseek ? -ESPIPE : at && *at < 0 ? -EINVAL : do_io(f, &it, total, at ? at : &f->pos, write);
out:	if (v != fast) kfree(v);
	fput(f);
	return r;
}
long sys_read(int fd, void *u, size_t n) { return io_one(fd, u, n, NULL, false); }
long sys_write(int fd, void *u, size_t n) { return io_one(fd, u, n, NULL, true); }
long sys_pread64(int fd, void *u, size_t n, loff_t p) { return io_one(fd, u, n, &p, false); }
long sys_pwrite64(int fd, void *u, size_t n, loff_t p) { return io_one(fd, u, n, &p, true); }
long sys_readv(int fd, const struct iovec *v, u64 n) { return io_vec(fd, v, n, NULL, false); }
long sys_writev(int fd, const struct iovec *v, u64 n) { return io_vec(fd, v, n, NULL, true); }
long sys_preadv(int fd, const struct iovec *v, u64 n, loff_t p) { return io_vec(fd, v, n, &p, false); }
long sys_pwritev(int fd, const struct iovec *v, u64 n, loff_t p) { return io_vec(fd, v, n, &p, true); }

long sys_sendfile(int ofd, int ifd, loff_t *uoff, size_t n)
{
	struct file *o = fget_io(ofd), *in = fget_io(ifd); long r = -EBADF; loff_t off; size_t done = 0, cap; char *buf = NULL;
	if (!o || !in || !file_writable(o) || !file_readable(in)) goto out;
	r = -EINVAL;
	if (!S_ISREG(in->inode->mode) || !in->ops->read || !o->ops->write || (o->flags & O_APPEND)) goto out;
	r = -EFAULT;
	if (uoff && get_user(off, uoff)) goto out;
	loff_t *ip = uoff ? &off : &in->pos; u64 t0 = ktime_ns();
	r = off < 0 && uoff ? -EINVAL : 0;
	n = min(n, IO_MAX);
	if (r || !n) goto out;
	if (!(buf = io_buf(n, &cap))) { r = -ENOMEM; goto out; }
	while (done < n && !current->killed) {
		if ((r = in->ops->read(in, buf, min(n - done, cap), ip)) <= 0) break;
		ssize_t w;
		while ((w = o->ops->write(o, buf, r, &o->pos)) == -ENOSPC && disk_settle(o->inode)) ;
		*ip -= r - max(w, 0L);
		if (w < 0) { r = w; break; }
		done += w;
		if (w < r) break;
		breathe(&t0);
		disk_throttle(); disk_relax();
	}
	if (done) r = done;
	if (uoff && put_user(off, uoff)) r = -EFAULT;
out:	kfree(buf);
	if (o) fput(o);
	if (in) fput(in);
	return r;
}
loff_t generic_llseek(struct file *f, loff_t off, int wh)
{
	s64 size = f->inode->size;
	switch (wh) {
	case 0: break;
	case 1: off += f->pos; break;
	case 2: off += size; break;
	case 3: if (off < 0 || off >= size) return -ENXIO; break;		/* SEEK_DATA */
	case 4: if (off < 0 || off >= size) return -ENXIO; off = size; break;	/* SEEK_HOLE */
	default: return -EINVAL;
	}
	return off < 0 ? -EINVAL : (f->pos = off);
}
long sys_lseek(int fd, loff_t off, int wh)
{
	struct file *f = fget_io(fd);
	if (!f) return -EBADF;
	long r = f->ops->llseek ? f->ops->llseek(f, off, wh) : -ESPIPE;
	fput(f);
	return r;
}

/* ---- katalogi ---- */
bool dir_emit_dots(struct file *f, struct dir_context *c)
{
	if (c->pos == 0) { if (!c->emit(c, ".", 1, f->inode->ino, S_IFDIR)) return false; c->pos = 1; }
	if (c->pos == 1) {
		struct dentry *up = dotdot(f->dentry); bool ok = c->emit(c, "..", 2, up->inode->ino, S_IFDIR);
		dput(up);
		if (!ok) return false;
		c->pos = 2;
	}
	return true;
}
struct dents { struct dir_context c; char *buf; size_t len, cap; struct linux_dirent64 *last; bool full; };
static bool dents_emit(struct dir_context *c, const char *name, size_t len, u64 ino, u32 mode)
{
	struct dents *s = (struct dents *)c; size_t rl = ALIGN_UP(offsetof(struct linux_dirent64, d_name) + len + 1, 8);
	if (s->last) s->last->d_off = c->pos;
	if (s->len + rl > s->cap) { s->full = true; return false; }
	struct linux_dirent64 *e = (void *)(s->buf + s->len);
	memset(e, 0, rl);
	e->d_ino = ino; e->d_reclen = rl; e->d_type = (mode & S_IFMT) >> 12; memcpy(e->d_name, name, len);
	s->len += rl; s->last = e;
	return true;
}
long sys_getdents64(int fd, void *u, u32 n)
{
	struct file *f = fget_io(fd); long r;
	if (!f) return -EBADF;
	if (!S_ISDIR(f->inode->mode) || !f->ops->readdir) { fput(f); return -ENOTDIR; }
	struct dents s = { .c = { f->pos, dents_emit }, .cap = min(n, 32768u) };
	if (!(s.buf = kmalloc(s.cap))) { fput(f); return -ENOMEM; }
	r = f->ops->readdir(f, &s.c);
	if (s.last) s.last->d_off = s.c.pos;
	if (!r) r = s.len ? (copy_to_user(u, s.buf, s.len) ? -EFAULT : (long)s.len) : s.full ? -EINVAL : 0;
	if (r >= 0) f->pos = s.c.pos;
	kfree(s.buf); fput(f);
	return r;
}
long sys_getcwd(char *u, size_t n)
{
	char *b = kmalloc(PATH_MAX), *p; struct dentry *d = current->fs->cwd; long r;
	if (!b) return -ENOMEM;
	if (d->gone) r = -ENOENT;
	else if (!(p = dentry_path(d, b, PATH_MAX))) r = -ENAMETOOLONG;
	else { r = strlen(p) + 1; r = (size_t)r > n ? -ERANGE : copy_to_user(u, p, r) ? -EFAULT : r; }
	kfree(b);
	return r;
}
static long set_dir(struct dentry **where, struct dentry *d)	/* przejmuje d */
{
	if (IS_ERR(d)) return PTR_ERR(d);
	int e = !S_ISDIR(d->inode->mode) ? -ENOTDIR : inode_may(d->inode, MAY_X);
	if (e) { dput(d); return e; }
	struct dentry *o = *where; *where = d; dput(o);
	return 0;
}
long sys_chdir(const char *u) { return set_dir(&current->fs->cwd, user_path(AT_FDCWD, u, W_FOLLOW)); }
long sys_fchdir(int fd) { struct file *f = fget(fd); if (!f) return -EBADF; long r = set_dir(&current->fs->cwd, file_dentry(f)); fput(f); return r; }
long sys_chroot(const char *u) { return current->euid ? -EPERM : set_dir(&current->fs->root, user_path(AT_FDCWD, u, W_FOLLOW)); }
long sys_umask(u32 m) { u32 o = current->fs->umask; current->fs->umask = m & 0777; return o; }

/* ---- otwieranie, zamykanie, deskryptory ---- */
long sys_openat(int dfd, const char *u, int flags, u32 mode)
{
	struct file *f = do_open(dfd, getname(u), flags, mode);
	if (IS_ERR(f)) return PTR_ERR(f);
	int fd = fd_install(f, flags & O_CLOEXEC);
	if (fd < 0) fput(f);
	return fd;
}
long sys_close(u32 fd)
{
	struct files *t = current->files;
	if (fd >= NR_OFILE || !t->fd[fd]) return -EBADF;
	fd_close(t, fd);
	return 0;
}
long sys_close_range(u32 a, u32 b, u32 fl)
{
	if (a > b || (fl & ~6u)) return -EINVAL;
	if ((fl & 2) && current->files->refs > 1) {
		struct files *n = files_dup(current->files);
		if (!n) return -ENOMEM;
		files_put(current->files); current->files = n;
	}
	for (u32 i = a; i <= b && i < NR_OFILE; i++) if (current->files->fd[i]) { if (fl & 4) current->files->cloexec[i] = 1; else fd_close(current->files, i); }
	return 0;
}
long sys_dup(int fd)
{
	struct file *f = fget(fd);
	if (!f) return -EBADF;
	int r = fd_install(f, false);
	if (r < 0) fput(f);
	return r;
}
long sys_dup3(int old, u32 new, int fl)
{
	if (old == (int)new || (fl & ~O_CLOEXEC)) return -EINVAL;
	struct file *f = fget(old);
	if (!f) return -EBADF;
	if (new >= fd_limit()) { fput(f); return -EBADF; }
	struct files *t = current->files; struct file *o = t->fd[new];
	t->fd[new] = f; t->cloexec[new] = !!(fl & O_CLOEXEC);
	if (o) { locks_fd_closed(t, o); fput(o); }
	return new;
}
long sys_fcntl(int fd, int cmd, u64 arg)
{
	struct file *f = fget(fd); long r = 0;
	if (!f) return -EBADF;
	if ((f->flags & O_PATH) && cmd != F_DUPFD && cmd != F_DUPFD_CLOEXEC && cmd != F_GETFD && cmd != F_SETFD && cmd != F_GETFL) { fput(f); return -EBADF; }
	switch (cmd) {
	case F_DUPFD: case F_DUPFD_CLOEXEC:
		r = arg >= fd_limit() ? -EINVAL : fd_put_at(f, arg, cmd == F_DUPFD_CLOEXEC);
		if (r >= 0) return r;		/* referencja przeszła do tablicy */
		break;
	case F_GETFD: r = current->files->cloexec[fd] ? FD_CLOEXEC : 0; break;
	case F_SETFD: current->files->cloexec[fd] = arg & FD_CLOEXEC; break;
	case F_GETFL: r = f->flags; break;
	case F_SETFL: {
		u32 can = O_APPEND | O_NONBLOCK | O_DIRECT | O_NOATIME;
		f->flags = (f->flags & ~can) | (arg & can); break; }
	case F_GETLK: case F_OFD_GETLK: case F_SETLK: case F_SETLKW: case F_OFD_SETLK: case F_OFD_SETLKW: r = file_setlk(f, fd, cmd, arg); break;
	case F_SETOWN: case F_GETOWN: break;
	case F_GETPIPE_SZ: case F_SETPIPE_SZ: r = S_ISFIFO(f->inode->mode) ? 65536 : -EBADF; break;
	default: r = -EINVAL;
	}
	fput(f);
	return r;
}
long sys_flock(int fd, int op) { struct file *f = fget_io(fd); if (!f) return -EBADF; long r = file_flock(f, op); fput(f); return r; }
long sys_ioctl(int fd, u32 cmd, u64 arg)
{
	struct file *f = fget_io(fd); long r = 0; s32 v;
	if (!f) return -EBADF;
	switch (cmd) {
	case FIOCLEX: current->files->cloexec[fd] = 1; break;
	case FIONCLEX: current->files->cloexec[fd] = 0; break;
	case FIONBIO:
		if (get_user(v, (s32 *)arg)) r = -EFAULT;
		else if (v) f->flags |= O_NONBLOCK; else f->flags &= ~O_NONBLOCK;
		break;
	case FIONREAD:
		if (S_ISREG(f->inode->mode)) { r = put_user((s32)max(f->inode->size - f->pos, 0L), (s32 *)arg); break; }
		__attribute__((fallthrough));
	default: r = f->ops->ioctl ? f->ops->ioctl(f, cmd, arg) : -ENOTTY;
	}
	fput(f);
	return r;
}
long sys_memfd_create(const char *u, u32 fl)
{
	char nm[NAME_MAX]; struct file *f;
	if (fl & ~0x1fu || fl & 4) return -EINVAL;
	memcpy(nm, "memfd:", 6);
	long r = strncpy_from_user(nm + 6, u, sizeof(nm) - 6);
	if (r < 0) return r == -ENAMETOOLONG ? -EINVAL : r;
	if (IS_ERR(f = shmem_file_create(0, nm))) return PTR_ERR(f);
	f->inode->mode |= 0777;
	if ((r = fd_install(f, fl & 1)) < 0) fput(f);
	return r;
}

/* ---- tworzenie, usuwanie, zmiana nazwy ---- */
long sys_mknodat(int dfd, const char *u, u32 mode, u32 dev)
{
	u32 t = mode & S_IFMT;
	if (!t) t = S_IFREG;
	if (t == S_IFDIR) return -EPERM;
	if (t != S_IFREG && t != S_IFIFO && t != S_IFSOCK && t != S_IFCHR && t != S_IFBLK) return -EINVAL;
	if ((t == S_IFCHR || t == S_IFBLK) && current->euid) return -EPERM;
	return make_at(dfd, getname(u), t | (mode & 07777 & ~cur_umask()), t == S_IFCHR || t == S_IFBLK ? dev : 0, NULL, NULL);
}
long sys_mkdirat(int dfd, const char *u, u32 mode) { return make_at(dfd, getname(u), S_IFDIR | (mode & 01777 & ~cur_umask()), 0, NULL, NULL); }
long sys_symlinkat(const char *utarget, int dfd, const char *u)
{
	char *t = getname(utarget);
	if (IS_ERR(t)) return PTR_ERR(t);
	long r = *t ? make_at(dfd, getname(u), S_IFLNK | 0777, 0, t, NULL) : -ENOENT;
	kfree(t);
	return r;
}
long sys_linkat(int od, const char *uo, int nd, const char *un, int fl)
{
	if (fl & ~(AT_SYMLINK_FOLLOW | AT_EMPTY_PATH)) return -EINVAL;
	struct dentry *d = user_path(od, uo, ((fl & AT_SYMLINK_FOLLOW) ? W_FOLLOW : 0) | ((fl & AT_EMPTY_PATH) ? W_EMPTY : 0));
	if (IS_ERR(d)) return PTR_ERR(d);
	struct walk w; long r = walk_user(&w, nd, un);
	if (!r) {
		if (!(r = walk_parent(&w)))
			r = w.dir->mnt != d->mnt ? -EXDEV : S_ISDIR(d->inode->mode) ? -EPERM : !d->inode->nlink ? -ENOENT : make(&w, d->inode->mode, 0, NULL, d->inode);
		walk_end(&w);
	}
	dput(d);
	return r;
}
/* Czy wolno usunąć d z katalogu dir (także przy zmianie nazwy). */
static int may_remove(struct dentry *dir, struct dentry *d)
{
	struct inode *di = dir->inode;
	if (d->parent != dir || d->mounted) return -EBUSY;		/* coś tu zamontowano */
	if (ro(dir)) return -EROFS;
	int e = inode_may(di, MAY_W | MAY_X);
	if (e) return e;
	if ((di->mode & S_ISVTX) && current->euid && current->euid != di->uid && current->euid != d->inode->uid) return -EPERM;
	return di->iops->unlink ? 0 : -EPERM;
}
long sys_unlinkat(int dfd, const char *u, int fl)
{
	struct walk w; struct dentry *d; bool rmdir = fl & AT_REMOVEDIR;
	if (fl & ~AT_REMOVEDIR) return -EINVAL;
	long r = walk_user(&w, dfd, u);
	if (r) return r;
	if ((r = walk_parent(&w))) goto out;
	if (w.type != NORM) { r = !rmdir ? -EISDIR : w.type == DOT ? -EINVAL : w.type == DOTDOT ? -ENOTEMPTY : -EBUSY; goto out; }
	if (IS_ERR(d = walk_last(&w))) { r = PTR_ERR(d); goto out; }
	bool isdir = S_ISDIR(d->inode->mode);
	if (!(r = may_remove(w.dir, d))) {
		if (rmdir ? !isdir : !isdir && w.slash) r = -ENOTDIR;
		else if (!rmdir && isdir) r = -EISDIR;
		else if (!(r = w.dir->inode->iops->unlink(w.dir->inode, w.name, w.len))) d->gone = true;
	}
	dput(d);
out:	walk_end(&w);
	return r;
}
static bool is_above(struct dentry *a, struct dentry *d)	/* czy katalog a zawiera d */
{
	for (; d; d = d->parent) if (d->inode == a->inode) return true;
	return false;
}
static void dmove(struct dentry *d, struct dentry *parent, char *name)	/* przejmuje name */
{
	struct dentry *old = d->parent;
	kfree(d->name); d->name = name; d->len = strlen(name);
	list_del(&d->sibling); list_add(&d->sibling, &parent->children);
	d->parent = dget(parent); dput(old);
}
long sys_renameat2(int od, const char *uo, int nd, const char *un, u32 fl)
{
	struct walk a, b; struct dentry *o = NULL, *n = NULL; bool swap = fl & 2; char *nn = NULL, *on = NULL;
	if ((fl & ~3u) || fl == 3) return -EINVAL;
	long r = walk_user(&a, od, uo);
	if (r) return r;
	if ((r = walk_user(&b, nd, un))) { walk_end(&a); return r; }
	if ((r = walk_parent(&a)) || (r = walk_parent(&b))) goto out;
	r = -EXDEV; if (a.dir->mnt != b.dir->mnt) goto out;
	r = -EBUSY; if (a.type != NORM || b.type != NORM) goto out;
	if (IS_ERR(o = walk_last(&a))) { r = PTR_ERR(o); o = NULL; goto out; }
	if (IS_ERR(n = walk_last(&b))) { r = PTR_ERR(n); n = NULL; if (r != -ENOENT) goto out; }
	bool dir = S_ISDIR(o->inode->mode), ndir = n && S_ISDIR(n->inode->mode); struct inode *di = b.dir->inode;
	r = -EEXIST; if (n && (fl & 1)) goto out;
	r = -ENOENT; if (!n && swap) goto out;
	r = -ENOTDIR; if ((!dir && (a.slash || (b.slash && !swap))) || (swap && !ndir && b.slash)) goto out;
	r = -EINVAL; if (dir && is_above(o, b.dir)) goto out;
	r = swap ? -EINVAL : -ENOTEMPTY; if (ndir && is_above(n, a.dir)) goto out;
	if ((r = may_remove(a.dir, o))) goto out;
	if (n ? (r = may_remove(b.dir, n)) : (r = inode_may(di, MAY_W | MAY_X))) goto out;
	if (n && n->inode == o->inode) goto out;	/* dwa dowiązania do tego samego pliku */
	if (n && !swap) { r = dir && !ndir ? -ENOTDIR : !dir && ndir ? -EISDIR : 0; if (r) goto out; }
	r = -EPERM; if (!di->iops->rename) goto out;
	r = -ENOMEM; if (!(nn = kstrndup(b.name, b.len)) || !(on = kstrndup(a.name, a.len))) goto out;
	if ((r = di->iops->rename(a.dir->inode, a.name, a.len, di, b.name, b.len, swap))) goto out;
	if (n && !swap) n->gone = true;
	dmove(o, b.dir, nn); nn = NULL;
	if (swap) { dmove(n, a.dir, on); on = NULL; }
out:	kfree(nn); kfree(on);
	dput(o); dput(n); walk_end(&a); walk_end(&b);
	return r;
}
long sys_renameat(int od, const char *uo, int nd, const char *un) { return sys_renameat2(od, uo, nd, un, 0); }
long sys_readlinkat(int dfd, const char *u, char *ubuf, int n)
{
	if (n <= 0) return -EINVAL;
	struct dentry *d = user_path(dfd, u, W_EMPTY);
	if (IS_ERR(d)) return PTR_ERR(d);
	long r = -EINVAL;
	if (S_ISLNK(d->inode->mode)) {
		char *t = d->inode->iops->readlink(d->inode);
		if (IS_ERR(t)) r = PTR_ERR(t);
		else { r = min(strlen(t), (size_t)n); if (copy_to_user(ubuf, t, r)) r = -EFAULT; kfree(t); }
	}
	dput(d);
	return r;
}

/* ---- atrybuty ---- */
static u64 blocks(struct inode *i) { return i->iops && i->iops->blocks ? i->iops->blocks(i) : 0; }
static long give_stat(struct inode *i, struct ustat *u)
{
	struct ustat s; memset(&s, 0, sizeof(s));
	s.st_dev = i->dev; s.st_ino = i->ino; s.st_mode = i->mode; s.st_nlink = i->nlink; s.st_uid = i->uid; s.st_gid = i->gid;
	s.st_rdev = i->rdev; s.st_size = i->size; s.st_blksize = 4096; s.st_blocks = blocks(i);
	s.st_atime_ = i->atime.tv_sec; s.st_atime_nsec = i->atime.tv_nsec;
	s.st_mtime_ = i->mtime.tv_sec; s.st_mtime_nsec = i->mtime.tv_nsec;
	s.st_ctime_ = i->ctime.tv_sec; s.st_ctime_nsec = i->ctime.tv_nsec;
	return copy_to_user(u, &s, sizeof(s));
}
static int at_flags(int fl) { return ((fl & AT_SYMLINK_NOFOLLOW) ? 0 : W_FOLLOW) | ((fl & AT_EMPTY_PATH) ? W_EMPTY : 0); }
long sys_newfstatat(int dfd, const char *u, struct ustat *us, int fl)
{
	if (fl & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | 0x800)) return -EINVAL;
	struct dentry *d = user_path(dfd, u, at_flags(fl));
	if (IS_ERR(d)) return PTR_ERR(d);
	long r = give_stat(d->inode, us);
	dput(d);
	return r;
}
long sys_fstat(int fd, struct ustat *us)
{
	struct file *f = fget(fd);
	if (!f) return -EBADF;
	long r = give_stat(f->inode, us);
	fput(f);
	return r;
}
long sys_statx(int dfd, const char *u, int fl, u32 mask, struct ustatx *us)
{
	struct dentry *d = user_path(dfd, u, at_flags(fl));
	if (IS_ERR(d)) return PTR_ERR(d);
	struct inode *i = d->inode; struct ustatx s; memset(&s, 0, sizeof(s));
	s.mask = 0x17ff; s.blksize = 4096; s.nlink = i->nlink; s.uid = i->uid; s.gid = i->gid; s.mode = i->mode;
	s.ino = i->ino; s.size = i->size; s.blocks = blocks(i);
	s.attributes_mask = 0x2000; if (!d->parent && d->mnt->root == d) s.attributes = 0x2000;	/* korzeń montowania */
	s.atime = (struct statx_ts){ i->atime.tv_sec, i->atime.tv_nsec, 0 };
	s.mtime = (struct statx_ts){ i->mtime.tv_sec, i->mtime.tv_nsec, 0 };
	s.ctime = (struct statx_ts){ i->ctime.tv_sec, i->ctime.tv_nsec, 0 };
	s.rdev_major = MAJOR(i->rdev); s.rdev_minor = MINOR(i->rdev); s.dev_major = MAJOR(i->dev); s.dev_minor = MINOR(i->dev);
	s.mnt_id = d->mnt->id;
	long r = copy_to_user(us, &s, sizeof(s));
	dput(d);
	return r;
}
static long do_statfs(struct dentry *d, struct ustatfs *us)	/* przejmuje d */
{
	if (IS_ERR(d)) return PTR_ERR(d);
	struct ustatfs s; struct super *sb = d->mnt->sb; memset(&s, 0, sizeof(s));
	s.f_type = 0x50495045; s.f_bsize = s.f_frsize = 4096; s.f_namelen = NAME_MAX; s.f_fsid[0] = sb->dev;
	s.f_flags = 0x20 | (d->mnt->flags & 0x40f);
	if (sb->statfs) sb->statfs(sb, &s);
	dput(d);
	return copy_to_user(us, &s, sizeof(s));
}
long sys_statfs(const char *u, struct ustatfs *us) { return do_statfs(user_path(AT_FDCWD, u, W_FOLLOW), us); }
long sys_fstatfs(int fd, struct ustatfs *us)
{
	struct file *f = fget(fd);
	if (!f) return -EBADF;
	struct dentry *d = file_dentry(f);
	fput(f);
	return do_statfs(d, us);
}
static long do_access(int dfd, const char *u, int mode, int fl)
{
	if ((mode & ~7) || (fl & ~(AT_EACCESS | AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))) return -EINVAL;
	/* access() pyta o prawa prawdziwego użytkownika, nie efektywnego */
	struct task *t = current; u32 eu = t->euid, eg = t->egid;
	if (!(fl & AT_EACCESS)) { t->euid = t->uid; t->egid = t->gid; }
	struct dentry *d = user_path(dfd, u, at_flags(fl)); long r = PTR_ERR(d);
	if (!IS_ERR(d)) {
		r = inode_may(d->inode, mode);
		if (!r && (mode & MAY_W) && ro(d) && !S_ISCHR(d->inode->mode) && !S_ISFIFO(d->inode->mode)) r = -EROFS;
		dput(d);
	}
	t->euid = eu; t->egid = eg;
	return r;
}
long sys_faccessat(int dfd, const char *u, int mode) { return do_access(dfd, u, mode, 0); }
long sys_faccessat2(int dfd, const char *u, int mode, int fl) { return do_access(dfd, u, mode, fl); }

static long set_mode(struct dentry *d, u32 mode)	/* set_*: przejmują d */
{
	if (IS_ERR(d)) return PTR_ERR(d);
	struct inode *i = d->inode; long r = 0;
	if (ro(d)) r = -EROFS; else if (!owner_or_root(i) || (i->iops && i->iops->fixed)) r = -EPERM;
	else {
		if (current->euid && !in_group(i->gid)) mode &= ~S_ISGID;	/* nie wolno rozdawać praw grupy, do której się nie należy */
		i->mode = (i->mode & S_IFMT) | (mode & 07777); i->ctime = now_ts();
	}
	dput(d);
	return r;
}
static long set_owner(struct dentry *d, u32 uid, u32 gid)
{
	if (IS_ERR(d)) return PTR_ERR(d);
	struct inode *i = d->inode; long r = 0;
	if (ro(d)) r = -EROFS;
	else if ((i->iops && i->iops->fixed) || (current->euid && ((uid != ~0u && uid != i->uid) || current->euid != i->uid || (gid != ~0u && !in_group(gid))))) r = -EPERM;
	else {
		if (uid != ~0u) i->uid = uid;
		if (gid != ~0u) i->gid = gid;
		if (S_ISREG(i->mode)) i->mode &= ~(S_ISUID | ((i->mode & 010) ? S_ISGID : 0));
		i->ctime = now_ts();
	}
	dput(d);
	return r;
}
static struct dentry *fd_path(int fd)
{
	struct file *f = fget_io(fd);
	if (!f) return ERR_PTR(-EBADF);
	struct dentry *d = file_dentry(f);
	fput(f);
	return d;
}
long sys_fchmod(int fd, u32 mode) { return set_mode(fd_path(fd), mode); }
long sys_fchmodat(int dfd, const char *u, u32 mode) { return set_mode(user_path(dfd, u, W_FOLLOW), mode); }
long sys_fchown(int fd, u32 uid, u32 gid) { return set_owner(fd_path(fd), uid, gid); }
long sys_fchownat(int dfd, const char *u, u32 uid, u32 gid, int fl)
{
	return fl & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH) ? -EINVAL : set_owner(user_path(dfd, u, at_flags(fl)), uid, gid);
}
#define UTIME_NOW 0x3fffffff
#define UTIME_OMIT 0x3ffffffe
long sys_utimensat(int dfd, const char *u, const struct timespec *ut, int fl)
{
	struct timespec t[2] = { { 0, UTIME_NOW }, { 0, UTIME_NOW } }, now = now_ts();
	if (fl & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
	if (ut && copy_from_user(t, ut, sizeof(t))) return -EFAULT;
	for (int i = 0; i < 2; i++) if (t[i].tv_nsec != UTIME_NOW && t[i].tv_nsec != UTIME_OMIT && (u64)t[i].tv_nsec >= NSEC_PER_SEC) return -EINVAL;
	bool both_now = t[0].tv_nsec == UTIME_NOW && t[1].tv_nsec == UTIME_NOW;
	struct dentry *d = !u && dfd != AT_FDCWD ? fd_path(dfd) : user_path(dfd, u, at_flags(fl));
	if (IS_ERR(d)) return PTR_ERR(d);
	struct inode *i = d->inode; long r = 0;
	if (t[0].tv_nsec == UTIME_OMIT && t[1].tv_nsec == UTIME_OMIT) ;
	else if (ro(d)) r = -EROFS;
	else if (!owner_or_root(i) && !(both_now && !inode_may(i, MAY_W))) r = both_now ? -EACCES : -EPERM;
	else {
		if (t[0].tv_nsec != UTIME_OMIT) i->atime = t[0].tv_nsec == UTIME_NOW ? now : t[0];
		if (t[1].tv_nsec != UTIME_OMIT) i->mtime = t[1].tv_nsec == UTIME_NOW ? now : t[1];
		i->ctime = now;
	}
	dput(d);
	return r;
}
static long do_truncate(struct dentry *d, s64 len, bool by_path)	/* przejmuje d */
{
	if (IS_ERR(d)) return PTR_ERR(d);
	struct inode *i = d->inode; long r;
	if (len < 0 || (!S_ISREG(i->mode) && !S_ISDIR(i->mode))) r = -EINVAL;
	else if (S_ISDIR(i->mode)) r = -EISDIR;
	else if (by_path && ((r = inode_may(i, MAY_W)) || (r = (i->mode & 0111) && is_running(i) ? -ETXTBSY : 0))) ;
	else r = ro(d) ? -EROFS : i->iops->truncate ? i->iops->truncate(i, len) : -EINVAL;
	dput(d);
	return r;
}
long sys_truncate(const char *u, s64 len) { return do_truncate(user_path(AT_FDCWD, u, W_FOLLOW), len, true); }
long sys_ftruncate(int fd, s64 len)
{
	struct file *f = fget_io(fd);
	if (!f) return -EBADF;
	long r = file_writable(f) ? do_truncate(file_dentry(f), len, false) : -EINVAL;
	fput(f);
	return r;
}
static bool no_room(struct file *f, u64 len)	/* z góry wiadomo, że się nie zmieści: lepiej odmówić, zanim plik urośnie do połowy */
{
	struct ustatfs s = { 0 }; struct super *sb = f->dentry ? f->dentry->mnt->sb : NULL;
	if (!sb || !sb->statfs || !f->inode->iops->blocks) return false;
	sb->statfs(sb, &s);
	return DIV_ROUND_UP(len, PAGE_SIZE) > s.f_bfree + f->inode->iops->blocks(f->inode) / 8;
}
long sys_fallocate(int fd, int mode, s64 off, s64 len)
{
	struct file *f = fget_io(fd); long r;
	if (!f) return -EBADF;
	struct inode *i = f->inode;
	if (off < 0 || len <= 0) r = -EINVAL;
	else if (!file_writable(f)) r = -EBADF;
	else if (!S_ISREG(i->mode)) r = S_ISFIFO(i->mode) ? -ESPIPE : -ENODEV;
	else if ((mode & ~1) || !i->iops->allocate) r = -EOPNOTSUPP;
	else if (off + len < 0) r = -EFBIG;
	else if ((mode & 1) && i->fops->dirty && off + len > i->size) r = -EOPNOTSUPP;	/* ext3 nie zna bloków za końcem pliku */
	else if (i->fops->dirty && no_room(f, len)) r = -ENOSPC;
	else for (s64 a = off, b; a < off + len; a = b) {	/* na dysku po kawałku, żeby zmiany mieściły się w pamięci */
		b = i->fops->dirty ? min(off + len, a + (16L << 20)) : off + len;
		if ((r = i->iops->allocate(i, a, b)) == -ENOSPC && disk_settle(i)) r = i->iops->allocate(i, a, b);
		if (r || (!(mode & 1) && b > i->size && (r = i->iops->truncate(i, b)))) break;
		disk_throttle();
	}
	fput(f);
	return r;
}
long sys_sync(void) { disk_sync(NULL); return 0; }
long sys_fsync(int fd) { struct file *f = fget_io(fd); if (!f) return -EBADF; long r = S_ISREG(f->inode->mode) || S_ISDIR(f->inode->mode) ? disk_sync(f->inode) : S_ISBLK(f->inode->mode) ? f->ops->ioctl(f, BLKFLSBUF, 0) : -EINVAL; fput(f); return r; }
long sys_fdatasync(int fd) { return sys_fsync(fd); }

/* ---- mount / umount ---- */
static struct super *devfs;
static struct mount *mount_type(struct dentry *at, const char *type, const char *source, u32 fl, const char *opts)
{
	struct super *sb; struct inode *ri = NULL; const char *name = "tmpfs";
	if (!strcmp(type, "tmpfs") || !strcmp(type, "ramfs")) {
		if (*type == 'r') name = "ramfs";
		sb = tmpfs_new(name, 01777, *type == 'r' ? ~0UL : usable_pages / 2);
		int e = IS_ERR(sb) ? 0 : sb->remount(sb, opts);
		if (e) { sb->refs = 0; sb->kill(sb); return ERR_PTR(e); }
	} else if (!strcmp(type, "proc")) { name = "proc"; sb = proc_new(); }
	else if (!strcmp(type, "devtmpfs")) { name = "devtmpfs"; sb = devfs; sb->refs++; }
	else if (!strcmp(type, "devpts")) {		/* terminale są zwykłym katalogiem w /dev */
		name = "devpts"; sb = devfs;
		ri = sb->root->iops->lookup(sb->root, "pts", 3);
		if (IS_ERR(ri)) return (void *)ri;
		sb->refs++;
	} else if (!strcmp(type, "ext3") || !strcmp(type, "ext2")) {
		struct inode *bi = kern_inode(source, true); name = type[3] == '3' ? "ext3" : "ext2";
		if (IS_ERR(bi)) return (void *)bi;
		struct blkdev *b = S_ISBLK(bi->mode) ? blk_find(bi->rdev) : NULL; bool blk = S_ISBLK(bi->mode);
		iput(bi);
		if (!b) return ERR_PTR(blk ? -ENXIO : -ENOTBLK);
		sb = ext_mount(b, name);
	} else return ERR_PTR(-ENODEV);
	if (IS_ERR(sb)) return (void *)sb;
	struct mount *m = mount_new(at, sb, ri ? ri : sb->root, name, source, fl);
	iput(ri);
	return m;
}
long sys_mount(const char *usrc, const char *udir, const char *utype, u64 fl, const char *udata)
{
	const u32 keep = MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME;
	char *src = NULL, *type = NULL, *data = NULL; long r = 0; struct mount *m = NULL;
	if (current->euid) return -EPERM;
	if ((fl & 0xffff0000) == 0xc0ed0000) fl &= 0xffff;
	struct dentry *at = user_path(AT_FDCWD, udir, W_FOLLOW), *s = NULL;
	if (IS_ERR(at)) return PTR_ERR(at);
#define ARG(k, u) do { if (u) { char *_p = getname(u); if (IS_ERR(_p)) { r = PTR_ERR(_p); goto out; } k = _p; } } while (0)
	ARG(src, usrc); ARG(type, utype); ARG(data, udata);
	if (at->gone) { r = -ENOENT; goto out; }
	bool top = !at->parent && at->mnt->root == at;
	if (fl & MS_REMOUNT) {
		if (!top) { r = -EINVAL; goto out; }
		if (!(fl & MS_BIND) && at->mnt->sb->remount && data) r = at->mnt->sb->remount(at->mnt->sb, data);
		if (!r) at->mnt->flags = fl & keep;
	} else if (fl & MS_PROPAGATION) r = top ? 0 : -EINVAL;
	else if (fl & (MS_BIND | MS_MOVE)) {
		if (IS_ERR(s = user_path(AT_FDCWD, usrc, W_FOLLOW))) { r = PTR_ERR(s); s = NULL; goto out; }
		if (S_ISDIR(s->inode->mode) != S_ISDIR(at->inode->mode)) { r = -ENOTDIR; goto out; }
		struct mount *o = s->mnt;
		if (fl & MS_MOVE) {
			if (s->parent || o->root != s || !o->at) { r = -EINVAL; goto out; }
			for (struct dentry *x = at; x; x = x->parent ? x->parent : x->mnt->at) if (x == s) { r = -ELOOP; goto out; }
			struct dentry *was = o->at; was->mounted = NULL; o->at = dget(at); at->mounted = o; dput(was);
		} else { o->sb->refs++; m = mount_new(at, o->sb, s->inode, o->type, o->source, o->flags); }
	} else if (!type) r = -EINVAL;
	else if (!S_ISDIR(at->inode->mode)) r = -ENOTDIR;
	else m = mount_type(at, type, src && *src ? src : "none", fl & keep, data ? data : "");
	if (IS_ERR(m)) r = PTR_ERR(m);
out:	kfree(src); kfree(type); kfree(data);
	dput(at); dput(s);
	return r;
}
long sys_umount2(const char *u, int fl)
{
	if (current->euid) return -EPERM;
	struct dentry *d = user_path(AT_FDCWD, u, (fl & 8) ? 0 : W_FOLLOW);
	if (IS_ERR(d)) return PTR_ERR(d);
	struct mount *m = d->mnt; long r = 0;
	if (d->parent || m->root != d || !m->at) r = -EINVAL;
	else if (!(fl & 2) && (d->refs > 2 || d->mounted)) r = -EBUSY;
	dput(d);
	if (!r) { detach(m); disk_umount_wait(); }
	return r;
}

void vfs_init(void)
{
	anon_sb.dev = new_dev();
	struct super *sb = tmpfs_new("tmpfs", 0755, ~0UL), *shm = tmpfs_new("tmpfs", 0777, ~0UL);
	BUG_ON(IS_ERR(sb) || IS_ERR(shm));
	root_mnt = mount_new(NULL, sb, sb->root, "tmpfs", "root", 0);
	anon_mnt = mount_new(NULL, &anon_sb, NULL, "pipefs", "none", 0);
	shm_mnt = mount_new(NULL, shm, NULL, "tmpfs", "none", 0);
	BUG_ON(IS_ERR(root_mnt) || IS_ERR(anon_mnt) || IS_ERR(shm_mnt));
	initramfs_unpack();
	static const char *dirs[] = { "/dev", "/proc", "/tmp" };
	for (u32 i = 0; i < ARRAY_SIZE(dirs); i++) kern_mknod(dirs[i], S_IFDIR | (i == 2 ? 01777 : 0755), 0, NULL);
	devfs = devfs_init(); devfs->refs++;		/* zostaje na zawsze, nawet po umount /dev */
	proc_init();
	blk_init();
	struct super *ps = proc_new();
	BUG_ON(IS_ERR(ps) || kern_mount("/dev", devfs, "devtmpfs") || kern_mount("/proc", ps, "proc"));
}
