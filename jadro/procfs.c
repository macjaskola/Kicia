/* Kicia - /proc: pliki tworzone w chwili czytania, opisujące procesy i stan jądra.
 *
 * I-węzeł procesu pamięta tylko numer i chwilę startu; zadanie szukamy na nowo przy
 * każdym użyciu, bo między otwarciem a czytaniem proces mógł się skończyć. */
#include "vfs.h"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"	/* tabele wpisów pomijają puste pola */
#define TICK 10000000UL			/* ns w 1/100 s - jednostka czasu w /proc */
#define P_NODES 2			/* pozycje w readdir: stałe wpisy, potem procesy */
#define P_PIDS 1000

/* ---- rosnący napis ---- */
static bool seq_room(struct seq *s, size_t n)
{
	if (s->nomem) return false;
	if (s->len + n + 1 <= s->cap) return true;
	size_t c = s->cap ? s->cap * 2 : 1024;
	while (c < s->len + n + 1) c *= 2;
	char *p = kmalloc(c);
	if (!p) { s->nomem = true; return false; }
	memcpy(p, s->p, s->len); kfree(s->p); s->p = p; s->cap = c;
	return true;
}
void seq_write(struct seq *s, const void *b, size_t n) { if (seq_room(s, n)) { memcpy(s->p + s->len, b, n); s->len += n; } }
void seq_printf(struct seq *s, const char *fmt, ...)
{
	if (!seq_room(s, 128)) return;
	va_list ap; va_start(ap, fmt); size_t l = vsnprintf(s->p + s->len, s->cap - s->len, fmt, ap); va_end(ap);
	if (l >= s->cap - s->len) {
		if (!seq_room(s, l)) return;
		va_start(ap, fmt); vsnprintf(s->p + s->len, s->cap - s->len, fmt, ap); va_end(ap);
	}
	s->len += l;
}

/* ---- drzewo stałych plików ---- */
struct node {
	struct node *next, *kids; char *name; u32 mode, id;
	void (*show)(struct seq *); int (*store)(char *); char *(*link)(void);
};
static struct node top = { .name = "", .mode = S_IFDIR | 0555, .id = 1 };
static struct node *node_find(struct node *d, const char *name, size_t len)
{
	for (struct node *n = d->kids; n; n = n->next) if (strlen(n->name) == len && !memcmp(n->name, name, len)) return n;
	return NULL;
}
static struct node *node_add(const char *path, u32 mode)
{
	static u32 ids = 1; struct node *d = &top, *n, **p;
	for (const char *e;; path = e + 1) {
		e = strchr(path, '/');
		size_t l = e ? (size_t)(e - path) : strlen(path);
		if (!(n = node_find(d, path, l))) {
			if (!(n = kzalloc(sizeof(*n))) || !(n->name = kstrndup(path, l))) { kfree(n); return NULL; }
			n->mode = e ? S_IFDIR | 0555 : mode; n->id = ++ids;
			for (p = &d->kids; *p; p = &(*p)->next) ;
			*p = n;
		}
		if (!e) return n;
		d = n;
	}
}
void proc_file(const char *path, u32 mode, void (*show)(struct seq *), int (*store)(char *))
{
	struct node *n = node_add(path, S_IFREG | mode);
	if (n) { n->show = show; n->store = store; }
}
static void proc_link(const char *path, char *(*link)(void)) { struct node *n = node_add(path, S_IFLNK | 0777); if (n) n->link = link; }

/* ---- i-węzły ---- */
struct pinode; struct pent;
enum kind { K_NODE, K_PID, K_ENT, K_FDLINK, K_FDINFO };
struct pinode { struct inode i; enum kind kind; struct node *n; const struct pent *e; s32 pid; u64 start; int fd; bool thread; };
struct pent {
	const char *name; u32 mode;
	void (*show)(struct seq *, struct task *);
	int (*store)(struct task *, char *);
	struct dentry *(*follow)(struct task *);
};
static const struct inode_ops proc_iops, magic_iops;
static const struct file_ops proc_file_ops, proc_dir_ops;
static inline struct pinode *P(struct inode *i) { return (struct pinode *)i; }

static u64 pid_ino(struct task *t, u32 what) { return (u64)t->tid << 40 | (t->start_time / NSEC_PER_MSEC & 0xfffff) << 20 | (what & 0xfffff); }
static struct pinode *pi_new(u64 dev, enum kind k, u32 mode, u64 ino, struct task *t)
{
	struct pinode *p = kzalloc(sizeof(*p));
	if (!p) return NULL;
	inode_init(&p->i, mode, dev);
	p->i.ino = ino; p->i.iops = t && S_ISLNK(mode) ? &magic_iops : &proc_iops; p->i.fops = S_ISDIR(mode) ? &proc_dir_ops : &proc_file_ops;
	p->i.uid = t ? t->euid : 0; p->i.gid = t ? t->egid : 0; p->kind = k;
	if (S_ISDIR(mode)) p->i.nlink = 2;
	if (t) { p->pid = t->tid; p->start = t->start_time; }
	return p;
}
static struct task *ptask(struct pinode *p)
{
	struct task *t = find_task(p->pid);
	return t && t->start_time == p->start ? t : NULL;
}
/* Zadanie, przez które widać pamięć i pliki procesu (lider mógł się już skończyć). */
static struct task *live(struct task *t)
{
	struct task *o;
	if (!t->mm) list_for_each(o, &t->proc->threads, thread_node) if (o->mm) return o;
	return t;
}
static bool may_peek(struct task *t) { return !current->euid || current->euid == t->euid; }

/* ---- pliki procesu ---- */
static const char *state_name(struct task *t)
{
	switch (task_state_letter(t)[0]) {
	case 'R': return "R (running)"; case 'S': return "S (sleeping)"; case 'D': return "D (disk sleep)";
	case 'T': return "T (stopped)"; default: return "Z (zombie)";
	}
}
static s32 ppid(struct process *p) { return p->parent ? p->parent->proc->tgid : 0; }
static void sig_sets(struct task *t, u64 *ign, u64 *cat)
{
	*ign = *cat = 0;
	for (int i = 1; i <= NSIG; i++) {
		u64 h = t->sighand->action[i].handler;
		if (h == SIG_IGN) *ign |= sigmask(i); else if (h != SIG_DFL) *cat |= sigmask(i);
	}
}
struct mmsum { u64 total, text, data, stack, lib; };
static struct mmsum mm_sum(struct mm *mm)
{
	struct mmsum r = { 0 }; struct vma *v;
	if (mm) list_for_each(v, &mm->vmas, list) {
		u64 n = (v->end - v->start) >> PAGE_SHIFT;
		r.total += n;
		if (v->name && !strcmp(v->name, "[stack]")) r.stack += n;
		else if (v->prot & PROT_WRITE) r.data += n;
		else if (v->file && mm->exe && v->file->inode == mm->exe->inode) { if (v->prot & PROT_EXEC) r.text += n; }
		else if (v->prot & PROT_EXEC) r.lib += n;
	}
	return r;
}
static void s_stat(struct seq *s, struct task *t)
{
	struct process *p = t->proc; struct mm *mm = live(t)->mm; bool all = t == p->leader; u64 ign, cat, sc = 0, ec = 0;
	sig_sets(t, &ign, &cat);
	if (mm) { struct vma *v; list_for_each(v, &mm->vmas, list) if ((v->prot & PROT_EXEC) && v->file) { if (!sc) sc = v->start; if (v->file->inode == (mm->exe ? mm->exe->inode : NULL)) ec = v->end; } }
	seq_printf(s, "%d (%s) %s %d %d %d %lu %d %u 0 0 0 0 ", t->tid, t->comm, task_state_letter(p->nr_threads ? live(t) : t), ppid(p), p->pgid, p->sid,
		p->tty ? tty_devnum(p->tty) : 0, p->tty ? tty_fg_pgrp(p->tty) : -1, p->did_exec ? 0x400000 : 0x400040);
	seq_printf(s, "%lu %lu %lu %lu %d %d %d 0 %lu ", (all ? process_utime(p) : t->utime) / TICK, (all ? process_stime(p) : t->stime) / TICK, p->cutime / TICK, p->cstime / TICK,
		20 + t->nice, t->nice, max(p->nr_threads, 1), t->start_time / TICK);
	seq_printf(s, "%lu %lu %lu %lu %lu %lu 0 0 ", mm ? mm_total_pages(mm) << PAGE_SHIFT : 0, mm ? mm->rss : 0, RLIM_INFINITY, sc, ec, mm ? mm->start_stack : 0);
	seq_printf(s, "%lu %lu %lu %lu %d 0 0 %d 0 0 0 0 0 0 ", (t->pending.set | p->pending.set) & 0x7fffffff, t->blocked & 0x7fffffff, ign & 0x7fffffff, cat & 0x7fffffff, t->state != TASK_RUNNING, p->exit_signal);
	if (mm) seq_printf(s, "0 0 %lu %lu %lu %lu %lu ", mm->brk_start, mm->arg_start, mm->arg_end, mm->env_start, mm->env_end);
	else seq_printf(s, "0 0 0 0 0 0 0 ");
	seq_printf(s, "%d\n", p->exit_code);
}
static void s_statm(struct seq *s, struct task *t)
{
	struct mm *mm = live(t)->mm; struct mmsum m = mm_sum(mm);
	seq_printf(s, "%lu %lu %lu %lu 0 %lu 0\n", m.total, mm ? mm->rss : 0, mm ? min(mm->rss, m.text) : 0, m.text, m.data + m.stack);
}
static void s_status(struct seq *s, struct task *t)
{
	struct process *p = t->proc; struct task *l = live(t); u64 ign, cat;
	seq_printf(s, "Name:\t%s\n", t->comm);
	if (l->fs) seq_printf(s, "Umask:\t%04o\n", l->fs->umask);
	seq_printf(s, "State:\t%s\nTgid:\t%d\nNgid:\t0\nPid:\t%d\nPPid:\t%d\nTracerPid:\t0\n", state_name(p->nr_threads ? l : t), p->tgid, t->tid, ppid(p));
	seq_printf(s, "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nFDSize:\t%d\nGroups:\t", t->uid, t->euid, t->suid, t->euid, t->gid, t->egid, t->sgid, t->egid, l->files ? NR_OFILE : 0);
	for (int i = 0; i < t->ngroups; i++) seq_printf(s, "%u ", t->groups[i]);
	seq_printf(s, "\n");
	if (l->mm) {
		struct mmsum m = mm_sum(l->mm); u64 kb = PAGE_SIZE / 1024;
		seq_printf(s, "VmPeak:\t%8lu kB\nVmSize:\t%8lu kB\nVmLck:\t%8lu kB\nVmPin:\t%8lu kB\nVmHWM:\t%8lu kB\nVmRSS:\t%8lu kB\n", m.total * kb, m.total * kb, 0UL, 0UL, l->mm->rss * kb, l->mm->rss * kb);
		seq_printf(s, "VmData:\t%8lu kB\nVmStk:\t%8lu kB\nVmExe:\t%8lu kB\nVmLib:\t%8lu kB\nVmSwap:\t%8lu kB\n", m.data * kb, m.stack * kb, m.text * kb, m.lib * kb, 0UL);
	}
	sig_sets(t, &ign, &cat);
	seq_printf(s, "Threads:\t%d\nSigQ:\t0/%lu\nSigPnd:\t%016lx\nShdPnd:\t%016lx\nSigBlk:\t%016lx\nSigIgn:\t%016lx\nSigCgt:\t%016lx\n", max(p->nr_threads, 1), p->rlim[RLIMIT_NPROC].rlim_cur,
		t->pending.set, p->pending.set, t->blocked, ign, cat);
	u64 cap = t->euid ? 0 : 0x1ffffffffffUL;
	seq_printf(s, "CapInh:\t%016lx\nCapPrm:\t%016lx\nCapEff:\t%016lx\nCapBnd:\t%016lx\nCapAmb:\t%016lx\nNoNewPrivs:\t0\nSeccomp:\t0\n", 0UL, cap, cap, 0x1ffffffffffUL, 0UL);
	seq_printf(s, "Cpus_allowed:\t1\nCpus_allowed_list:\t0\nvoluntary_ctxt_switches:\t0\nnonvoluntary_ctxt_switches:\t0\n");
}
static void remote(struct seq *s, struct mm *mm, u64 a, u64 e)
{
	if (!mm || e <= a || e - a > (1UL << 20) || !seq_room(s, e - a)) return;
	s->len += read_remote_mm(mm, a, s->p + s->len, e - a);
}
static void s_cmdline(struct seq *s, struct task *t) { struct mm *mm = live(t)->mm; if (mm) remote(s, mm, mm->arg_start, mm->arg_end); }
static void s_environ(struct seq *s, struct task *t) { struct mm *mm = live(t)->mm; if (mm && may_peek(t)) remote(s, mm, mm->env_start, mm->env_end); }
static void s_comm(struct seq *s, struct task *t) { seq_printf(s, "%s\n", t->comm); }
static int w_comm(struct task *t, char *b) { if (!may_peek(t)) return -EPERM; strlcpy(t->comm, b, sizeof(t->comm)); return 0; }
static void s_maps(struct seq *s, struct task *t)
{
	struct mm *mm = live(t)->mm; struct vma *v; char *buf = mm && may_peek(t) ? kmalloc(4096) : NULL;
	if (!buf) return;
	list_for_each(v, &mm->vmas, list) {
		struct inode *i = v->file ? v->file->inode : NULL; size_t was = s->len;
		seq_printf(s, "%08lx-%08lx %c%c%c%c %08lx %02lx:%02lx %lu ", v->start, v->end, v->prot & PROT_READ ? 'r' : '-', v->prot & PROT_WRITE ? 'w' : '-',
			v->prot & PROT_EXEC ? 'x' : '-', v->flags & MAP_SHARED ? 's' : 'p', i ? v->pgoff << PAGE_SHIFT : 0, i ? MAJOR(i->dev) : 0, i ? MINOR(i->dev) : 0, i ? i->ino : 0);
		const char *nm = v->file ? file_path(v->file, buf, 4096) : v->name;
		if (nm) seq_printf(s, "%*s%s", max(73 - (int)(s->len - was), 0), "", nm);
		seq_printf(s, "\n");
	}
	kfree(buf);
}
static void s_mounts(struct seq *s, struct task *t) { mounts_show(s, false); }
static void s_mountinfo(struct seq *s, struct task *t) { mounts_show(s, true); }
static void s_limits(struct seq *s, struct task *t)
{
	static const struct { const char *n, *u; } l[RLIM_NLIMITS] = {
		{ "Max cpu time", "seconds" }, { "Max file size", "bytes" }, { "Max data size", "bytes" }, { "Max stack size", "bytes" },
		{ "Max core file size", "bytes" }, { "Max resident set", "bytes" }, { "Max processes", "processes" }, { "Max open files", "files" },
		{ "Max locked memory", "bytes" }, { "Max address space", "bytes" }, { "Max file locks", "locks" }, { "Max pending signals", "signals" },
		{ "Max msgqueue size", "bytes" }, { "Max nice priority", "" }, { "Max realtime priority", "" }, { "Max realtime timeout", "us" } };
	seq_printf(s, "%-25s %-20s %-20s %-10s\n", "Limit", "Soft Limit", "Hard Limit", "Units");
	for (int i = 0; i < RLIM_NLIMITS; i++) {
		seq_printf(s, "%-25s ", l[i].n);
		for (int h = 0; h < 2; h++) {
			u64 v = h ? t->proc->rlim[i].rlim_max : t->proc->rlim[i].rlim_cur;
			if (v == RLIM_INFINITY) seq_printf(s, "%-20s ", "unlimited"); else seq_printf(s, "%-20lu ", v);
		}
		seq_printf(s, "%-10s\n", l[i].u);
	}
}
static void s_zero(struct seq *s, struct task *t) { seq_printf(s, "0\n"); }
static int w_ignore(struct task *t, char *b) { return may_peek(t) ? 0 : -EPERM; }
static void s_cgroup(struct seq *s, struct task *t) { seq_printf(s, "0::/\n"); }
static struct dentry *l_exe(struct task *t) { struct mm *mm = live(t)->mm; return mm && mm->exe ? file_dentry(mm->exe) : ERR_PTR(-ENOENT); }
static struct dentry *l_cwd(struct task *t) { t = live(t); return t->fs ? dget(t->fs->cwd) : ERR_PTR(-ENOENT); }
static struct dentry *l_root(struct task *t) { t = live(t); return t->fs ? dget(t->fs->root) : ERR_PTR(-ENOENT); }

static const struct pent ents[] = {
	{ "fd", S_IFDIR | 0500 }, { "fdinfo", S_IFDIR | 0500 }, { "task", S_IFDIR | 0555 },		/* te trzy na początku */
	{ "stat", S_IFREG | 0444, s_stat }, { "statm", S_IFREG | 0444, s_statm }, { "status", S_IFREG | 0444, s_status },
	{ "cmdline", S_IFREG | 0444, s_cmdline }, { "environ", S_IFREG | 0400, s_environ }, { "comm", S_IFREG | 0644, s_comm, w_comm },
	{ "maps", S_IFREG | 0444, s_maps }, { "mounts", S_IFREG | 0444, s_mounts }, { "mountinfo", S_IFREG | 0444, s_mountinfo },
	{ "limits", S_IFREG | 0444, s_limits }, { "oom_score", S_IFREG | 0444, s_zero }, { "oom_score_adj", S_IFREG | 0644, s_zero, w_ignore },
	{ "wchan", S_IFREG | 0444, s_zero }, { "cgroup", S_IFREG | 0444, s_cgroup },
	{ "exe", S_IFLNK | 0777, .follow = l_exe }, { "cwd", S_IFLNK | 0777, .follow = l_cwd }, { "root", S_IFLNK | 0777, .follow = l_root },
};
#define E_FD (&ents[0])
#define E_FDINFO (&ents[1])
#define E_TASK (&ents[2])

/* ---- katalogi ---- */
static bool to_num(const char *s, size_t n, s32 *v)
{
	if (!n || n > 9 || (n > 1 && *s == '0')) return false;
	for (*v = 0; n; n--, s++) { if (*s < '0' || *s > '9') return false; *v = *v * 10 + *s - '0'; }
	return true;
}
static u32 fd_mode(struct file *f) { return S_IFLNK | (file_readable(f) || (f->flags & O_PATH) ? 0500 : 0) | (file_writable(f) ? 0300 : 0); }
static struct inode *p_lookup(struct inode *dir, const char *name, size_t len)
{
	struct pinode *d = P(dir), *r = NULL; struct task *t; s32 v; struct node *n;
	if (d->kind == K_NODE) {
		if ((n = node_find(d->n, name, len))) {
			if ((r = pi_new(dir->dev, K_NODE, n->mode, n->id, NULL))) r->n = n;
		} else if (d->n == &top && to_num(name, len, &v) && (t = find_task(v))) r = pi_new(dir->dev, K_PID, S_IFDIR | 0555, pid_ino(t, 1), t);
		else return ERR_PTR(-ENOENT);
		return r ? &r->i : ERR_PTR(-ENOMEM);
	}
	if (!(t = ptask(d))) return ERR_PTR(-ENOENT);
	if (d->kind == K_PID) {
		for (u32 i = 0; i < ARRAY_SIZE(ents); i++) if (strlen(ents[i].name) == len && !memcmp(ents[i].name, name, len) && !(d->thread && &ents[i] == E_TASK)) {
			if ((r = pi_new(dir->dev, K_ENT, ents[i].mode, pid_ino(t, i + 2), t))) r->e = &ents[i];
			return r ? &r->i : ERR_PTR(-ENOMEM);
		}
		return ERR_PTR(-ENOENT);
	}
	if (!to_num(name, len, &v)) return ERR_PTR(-ENOENT);
	if (d->e == E_TASK) {
		struct task *o = find_task(v);
		if (!o || o->proc != t->proc) return ERR_PTR(-ENOENT);
		if ((r = pi_new(dir->dev, K_PID, S_IFDIR | 0555, pid_ino(o, 1) | 0x80000, o))) r->thread = true;	/* /proc/<pid>/task/<tid> nie ma już "task" */
	} else {
		struct files *fl = live(t)->files;
		if (!fl || v >= NR_OFILE || !fl->fd[v]) return ERR_PTR(-ENOENT);
		bool info = d->e == E_FDINFO;
		if ((r = pi_new(dir->dev, info ? K_FDINFO : K_FDLINK, info ? S_IFREG | 0400 : fd_mode(fl->fd[v]), pid_ino(t, (info ? 2000 : 100) + v), t))) { r->fd = v; r->i.size = info ? 0 : 64; }
	}
	return r ? &r->i : ERR_PTR(-ENOMEM);
}
static bool emit_num(struct dir_context *c, s32 v, u64 ino, u32 mode) { char b[12]; int l = snprintf(b, sizeof(b), "%d", v); return c->emit(c, b, l, ino, mode); }
static int p_readdir(struct file *f, struct dir_context *c)
{
	struct pinode *d = P(f->inode); struct task *t, *o;
	if (!dir_emit_dots(f, c)) return 0;
	if (d->kind == K_NODE) {
		loff_t at = P_NODES;
		for (struct node *n = d->n->kids; n; n = n->next, at++) if (at >= c->pos) { c->pos = at; if (!c->emit(c, n->name, strlen(n->name), n->id, n->mode)) return 0; c->pos++; }
		if (d->n != &top) return 0;
		if (c->pos < P_PIDS) c->pos = P_PIDS;
		for (;;) {	/* kolejny numer większy od ostatnio pokazanego */
			struct task *best = NULL;
			list_for_each(o, &all_tasks, all) if (o == o->proc->leader && o->tid + P_PIDS >= c->pos && (!best || o->tid < best->tid)) best = o;
			if (!best) return 0;
			c->pos = best->tid + P_PIDS;
			if (!emit_num(c, best->tid, pid_ino(best, 1), S_IFDIR)) return 0;
			c->pos++;
		}
	}
	if (!(t = ptask(d))) return -ENOENT;
	if (d->kind == K_PID) {
		for (u64 i = c->pos - P_NODES; i < ARRAY_SIZE(ents); i++) {
			if (d->thread && &ents[i] == E_TASK) continue;
			c->pos = i + P_NODES;
			if (!c->emit(c, ents[i].name, strlen(ents[i].name), pid_ino(t, i + 2), ents[i].mode)) return 0;
			c->pos++;
		}
		return 0;
	}
	if (d->e == E_TASK) {
		for (;;) {
			struct task *best = NULL;
			list_for_each(o, &t->proc->threads, thread_node) if (o->tid + P_NODES >= c->pos && (!best || o->tid < best->tid)) best = o;
			if (!best) return 0;
			c->pos = best->tid + P_NODES;
			if (!emit_num(c, best->tid, pid_ino(best, 1) | 0x80000, S_IFDIR)) return 0;
			c->pos++;
		}
	}
	struct files *fl = live(t)->files; bool info = d->e == E_FDINFO;
	for (loff_t i = c->pos - P_NODES; fl && i < NR_OFILE; i++) if (fl->fd[i]) {
		c->pos = i + P_NODES;
		if (!emit_num(c, i, pid_ino(t, (info ? 2000 : 100) + i), info ? S_IFREG : S_IFLNK)) return 0;
		c->pos++;
	}
	return 0;
}
static loff_t p_seek(struct file *f, loff_t off, int wh)
{
	if (wh == 1) off += f->pos; else if (wh) return -EINVAL;
	return off < 0 ? -EINVAL : (f->pos = off);
}

/* ---- dowiązania ---- */
static struct dentry *p_follow(struct inode *i)
{
	struct pinode *p = P(i); struct task *t = ptask(p);
	if (!t) return ERR_PTR(-ENOENT);
	if (!may_peek(t)) return ERR_PTR(-EACCES);
	if (p->kind == K_ENT) return p->e->follow ? p->e->follow(t) : ERR_PTR(-EINVAL);
	struct files *fl = live(t)->files;
	return fl && fl->fd[p->fd] ? file_dentry(fl->fd[p->fd]) : ERR_PTR(-ENOENT);
}
static char *p_readlink(struct inode *i)
{
	struct pinode *p = P(i); char *b, *s;
	if (p->kind == K_NODE) { s = p->n->link(); return s ? s : ERR_PTR(-ENOMEM); }
	struct dentry *d = p_follow(i);
	if (IS_ERR(d)) return (void *)d;
	b = kmalloc(4096); s = b ? dentry_path(d, b, 4096) : NULL;
	s = s ? kstrdup(s) : ERR_PTR(b ? -ENAMETOOLONG : -ENOMEM);
	kfree(b); dput(d);
	return s ? s : ERR_PTR(-ENOMEM);
}
static char *link_self(void) { char b[16]; snprintf(b, sizeof(b), "%d", current->proc->tgid); return kstrdup(b); }
static char *link_thread(void) { char b[40]; snprintf(b, sizeof(b), "%d/task/%d", current->proc->tgid, current->tid); return kstrdup(b); }
static char *link_mounts(void) { return kstrdup("self/mounts"); }

/* ---- czytanie i pisanie ---- */
static int fill(struct pinode *p, struct seq *s)
{
	if (p->kind == K_NODE) { if (p->n->show) p->n->show(s); return 0; }
	struct task *t = ptask(p);
	if (!t) return -ESRCH;
	if (p->kind == K_FDINFO) {
		struct files *fl = live(t)->files; struct file *f = fl ? fl->fd[p->fd] : NULL;
		if (!f) return -ENOENT;
		seq_printf(s, "pos:\t%ld\nflags:\t0%o\nmnt_id:\t%d\nino:\t%lu\n", f->pos, f->flags | (fl->cloexec[p->fd] ? O_CLOEXEC : 0), f->dentry ? f->dentry->mnt->id : 0, f->inode->ino);
	} else if (p->e->show) p->e->show(s, t);
	return 0;
}
static ssize_t p_read(struct file *f, void *buf, size_t n, loff_t *pos)
{
	struct seq *s = f->priv;
	if (!s && !(s = f->priv = kzalloc(sizeof(*s)))) return -ENOMEM;
	if (*pos == 0 || !s->p) {		/* od początku = świeża treść */
		s->len = 0; s->nomem = false;
		int e = fill(P(f->inode), s);
		if (e) return e;
		if (s->nomem) return -ENOMEM;
	}
	if (*pos >= (loff_t)s->len) return 0;
	n = min(n, s->len - (size_t)*pos);
	memcpy(buf, s->p + *pos, n); *pos += n;
	return n;
}
static ssize_t p_write(struct file *f, const void *buf, size_t n, loff_t *pos)
{
	struct pinode *p = P(f->inode); int e = -EIO;
	if (n > 4095) return -EINVAL;
	char *b = kstrndup(buf, n);
	if (!b) return -ENOMEM;
	for (size_t l = strlen(b); l && (b[l - 1] == '\n' || b[l - 1] == ' ');) b[--l] = 0;
	if (p->kind == K_NODE) { if (p->n->store) e = p->n->store(b); }
	else if (p->kind == K_ENT && p->e->store) { struct task *t = ptask(p); e = t ? p->e->store(t, b) : -ESRCH; }
	kfree(b);
	if (e) return e;
	*pos += n;
	return n;
}
static void p_release(struct file *f) { struct seq *s = f->priv; if (s) { kfree(s->p); kfree(s); } }
static const struct file_ops proc_file_ops = { .read = p_read, .write = p_write, .llseek = generic_llseek, .release = p_release };
static const struct file_ops proc_dir_ops = { .readdir = p_readdir, .llseek = p_seek };

/* ---- pliki systemowe ---- */
static void s_meminfo(struct seq *s)
{
	u64 kb = PAGE_SIZE / 1024, fr = free_pages_count, clean = ext_pages + ext_bufs - ext_dirty, av = (fr > user_page_reserve ? fr - user_page_reserve : 0) + clean, cached = tmpfs_pages + ext_pages, used = usable_pages - min(fr, usable_pages), slab = kmalloc_bytes / 1024;
	const struct { const char *n; u64 v; } l[] = {
		{ "MemTotal", usable_pages * kb }, { "MemFree", fr * kb }, { "MemAvailable", av * kb }, { "Buffers", ext_bufs * kb }, { "Cached", cached * kb }, { "SwapCached", 0 },
		{ "Active", used * kb }, { "Inactive", 0 }, { "SwapTotal", 0 }, { "SwapFree", 0 }, { "Dirty", ext_dirty * kb }, { "Writeback", 0 },
		{ "AnonPages", used * kb - min(used * kb, (cached + ext_bufs) * kb + slab) }, { "Mapped", 0 }, { "Shmem", tmpfs_pages * kb }, { "KReclaimable", 0 },
		{ "Slab", slab }, { "SReclaimable", 0 }, { "SUnreclaim", slab }, { "KernelStack", nr_tasks * KSTACK_SIZE / 1024 }, { "CommitLimit", usable_pages * kb }, { "Committed_AS", used * kb } };
	for (u32 i = 0; i < ARRAY_SIZE(l); i++) {
		char k[24]; snprintf(k, sizeof(k), "%s:", l[i].n);
		seq_printf(s, "%-15s %8lu kB\n", k, l[i].v);
	}
}
static void cpu_times(u64 *user, u64 *sys, u64 *idle)		/* ns */
{
	static u64 max_user; struct task *t; u64 u = 0, all = ktime_ns();
	list_for_each(t, &all_tasks, all) { u += t->utime; if (t == t->proc->leader) u += t->proc->dead_utime + t->proc->cutime; }
	if (u < max_user) u = max_user;		/* licznik nie może się cofać */
	max_user = u;
	*user = u; *idle = min(idle_ns, all); *sys = all > *idle + u ? all - *idle - u : 0;
}
extern u64 irq_count(u32 irq, const char **name);
static void s_kstat(struct seq *s)
{
	u64 u, y, i, n = 0; const char *nm; struct task *t; int run = 0;
	cpu_times(&u, &y, &i);
	seq_printf(s, "cpu  %lu 0 %lu %lu 0 0 0 0 0 0\ncpu0 %lu 0 %lu %lu 0 0 0 0 0 0\n", u / TICK, y / TICK, i / TICK, u / TICK, y / TICK, i / TICK);
	for (u32 q = 0; q < 288; q++) n += irq_count(q, &nm);
	list_for_each(t, &all_tasks, all) run += t->state == TASK_RUNNING;
	seq_printf(s, "intr %lu\nctxt %lu\nbtime %lu\nprocesses %lu\nprocs_running %d\nprocs_blocked 0\n", n, nr_switches, (realtime_ns() - ktime_ns()) / NSEC_PER_SEC, nr_forks, run);
}
static void s_uptime(struct seq *s) { u64 a = ktime_ns() / TICK, b = idle_ns / TICK; seq_printf(s, "%lu.%02lu %lu.%02lu\n", a / 100, a % 100, b / 100, b % 100); }
static void s_loadavg(struct seq *s)
{
	extern void load_average(u64 out[3]);
	u64 l[3]; struct task *t; int run = 0; s32 last = 0;
	load_average(l);
	list_for_each(t, &all_tasks, all) { run += t->state == TASK_RUNNING; last = t->tid; }
	for (int i = 0; i < 3; i++) seq_printf(s, "%lu.%02lu ", l[i] >> 16, (l[i] & 0xffff) * 100 >> 16);
	seq_printf(s, "%d/%d %d\n", run, nr_tasks, last);
}
static void s_cpuinfo(struct seq *s)
{
	static const char *f[] = { "fp", "asimd", "evtstrm", "aes", "pmull", "sha1", "sha2", "crc32", "atomics" };
	u64 m = read_sysreg(midr_el1), fq = read_sysreg(cntfrq_el0) * 2 / 10000;
	seq_printf(s, "processor\t: 0\nBogoMIPS\t: %lu.%02lu\nFeatures\t:", fq / 100, fq % 100);
	for (u32 i = 0; i < ARRAY_SIZE(f); i++) if (elf_hwcap >> i & 1) seq_printf(s, " %s", f[i]);
	seq_printf(s, "\nCPU implementer\t: 0x%02lx\nCPU architecture: 8\nCPU variant\t: 0x%lx\nCPU part\t: 0x%03lx\nCPU revision\t: %lu\n\n", m >> 24 & 255, m >> 20 & 15, m >> 4 & 0xfff, m & 15);
}
static void s_version(struct seq *s) { seq_printf(s, "%s version %s (%s) %s\n", KERNEL_NAME, KERNEL_RELEASE, KERNEL_CODENAME, KERNEL_VERSION); }
static void s_filesystems(struct seq *s) { seq_printf(s, "nodev\ttmpfs\nnodev\tramfs\nnodev\tproc\nnodev\tdevtmpfs\nnodev\tdevpts\n\text3\n\text2\n"); }
static void s_bootline(struct seq *s) { seq_printf(s, "%s\n", boot_cmdline); }
static void s_interrupts(struct seq *s)
{
	const char *n; u64 c;
	seq_printf(s, "           CPU0\n");
	for (u32 i = 0; i < 288; i++) { n = NULL; c = irq_count(i, &n); if (n) seq_printf(s, "%3u: %10lu     GICv3 %3u  %s\n", i, c, i, n); }
}
static void s_swaps(struct seq *s) { seq_printf(s, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n"); }
static void s_empty(struct seq *s) { }
static void s_host(struct seq *s) { seq_printf(s, "%s\n", utsname_node); }
static void s_domain(struct seq *s) { seq_printf(s, "%s\n", utsname_domain); }
static int w_host(char *b) { if (current->euid) return -EPERM; if (strlen(b) > 64) return -EINVAL; strlcpy(utsname_node, b, 65); return 0; }
static int w_domain(char *b) { if (current->euid) return -EPERM; if (strlen(b) > 64) return -EINVAL; strlcpy(utsname_domain, b, 65); return 0; }
static void s_ostype(struct seq *s) { seq_printf(s, "%s\n", KERNEL_NAME); }
static void s_osrelease(struct seq *s) { seq_printf(s, "%s\n", KERNEL_RELEASE); }
static void s_osversion(struct seq *s) { seq_printf(s, "%s\n", KERNEL_VERSION); }
static void s_pidmax(struct seq *s) { seq_printf(s, "32768\n"); }
static void s_nropen(struct seq *s) { seq_printf(s, "%d\n", NR_OFILE); }
static void s_uuid(struct seq *s)
{
	u8 b[16]; get_random_bytes(b, 16); b[6] = (b[6] & 15) | 0x40; b[8] = (b[8] & 63) | 0x80;
	for (int i = 0; i < 16; i++) seq_printf(s, "%s%02x", i == 4 || i == 6 || i == 8 || i == 10 ? "-" : "", b[i]);
	seq_printf(s, "\n");
}
static void s_entropy(struct seq *s) { seq_printf(s, "256\n"); }
static void s_overcommit(struct seq *s) { seq_printf(s, "0\n"); }

static int w_rescue(char *b) { if (current->euid) return -EPERM; rescue(); return 0; }

static const struct inode_ops proc_iops = { .lookup = p_lookup, .readlink = p_readlink, .fixed = true };
static const struct inode_ops magic_iops = { .readlink = p_readlink, .follow = p_follow, .fixed = true };

void proc_init(void)
{
	static const struct { const char *path; u32 mode; void (*show)(struct seq *); int (*store)(char *); } l[] = {
		{ "meminfo", 0444, s_meminfo }, { "uptime", 0444, s_uptime }, { "loadavg", 0444, s_loadavg }, { "stat", 0444, s_kstat },
		{ "cpuinfo", 0444, s_cpuinfo }, { "version", 0444, s_version }, { "filesystems", 0444, s_filesystems }, { "cmdline", 0444, s_bootline },
		{ "interrupts", 0444, s_interrupts }, { "swaps", 0444, s_swaps }, { "modules", 0444, s_empty },
		{ "sys/kernel/hostname", 0644, s_host, w_host }, { "sys/kernel/domainname", 0644, s_domain, w_domain }, { "sys/kernel/ostype", 0444, s_ostype },
		{ "sys/kernel/osrelease", 0444, s_osrelease }, { "sys/kernel/version", 0444, s_osversion }, { "sys/kernel/pid_max", 0444, s_pidmax },
		{ "sys/kernel/random/uuid", 0444, s_uuid }, { "sys/kernel/random/entropy_avail", 0444, s_entropy },
		{ "sys/vm/overcommit_memory", 0444, s_overcommit }, { "sys/fs/nr_open", 0444, s_nropen }, { "ratunek", 0200, s_empty, w_rescue },
	};
	for (u32 i = 0; i < ARRAY_SIZE(l); i++) proc_file(l[i].path, l[i].mode, l[i].show, l[i].store);
	proc_link("self", link_self); proc_link("thread-self", link_thread); proc_link("mounts", link_mounts);
}
static void p_statfs(struct super *sb, struct ustatfs *s) { s->f_type = 0x9fa0; }
static void p_kill(struct super *sb) { iput(sb->root); kfree(sb); }
struct super *proc_new(void)
{
	struct super *sb = kzalloc(sizeof(*sb));
	if (!sb) return ERR_PTR(-ENOMEM);
	*sb = (struct super){ .refs = 1, .type = "proc", .dev = new_dev(), .statfs = p_statfs, .kill = p_kill };
	struct pinode *r = pi_new(sb->dev, K_NODE, top.mode, top.id, NULL);
	if (!r) { kfree(sb); return ERR_PTR(-ENOMEM); }
	r->n = &top; sb->root = &r->i;
	return sb;
}
