/* Kicia - blokady plików: flock() na cały plik oraz fcntl() na fragment (POSIX i OFD).
 * Każdy plik ma listę założonych blokad. Właścicielem jest tablica plików procesu (POSIX) albo
 * otwarty plik (OFD, flock). Jądra nic nie wywłaszcza, więc lista nie potrzebuje własnej ochrony. */
#include "fs.h"
#include "sched.h"
#define END_MAX 0x7fffffffffffffffL
enum { POSIX, OFD, FLOCK };
struct lock { struct lock *next; void *owner; int kind, type; s32 pid; s64 start, end; };	/* end należy do blokady */
struct waiter { struct list_head list; void *owner, *blocker; };
static LIST_HEAD(waiters);
static struct wait_queue lockq = { { &lockq.waiters, &lockq.waiters } };
static int nr_locks;

static struct lock *lock_new(void)	/* limit, żeby program nie zapchał blokadami pamięci jądra */
{
	struct lock *l = nr_locks >= (current->euid ? 16384 : 65536) ? NULL : kmalloc(sizeof(*l));
	if (l) nr_locks++;
	return l;
}
static void lock_free(struct lock *l) { if (l) { nr_locks--; kfree(l); } }
static void changed(void)	/* czekający sprawdzą od nowa, czy już mogą */
{
	struct waiter *w;
	if (list_empty(&waiters)) return;
	list_for_each(w, &waiters, list) w->blocker = NULL;
	wake_up(&lockq);
}
static struct lock *conflict(struct inode *i, int kind, void *owner, int type, s64 s, s64 e)
{
	for (struct lock *l = i->locks; l; l = l->next)
		if ((l->kind == FLOCK) == (kind == FLOCK) && l->owner != owner && l->start <= e && l->end >= s && (type == F_WRLCK || l->type == F_WRLCK)) return l;
	return NULL;
}
static bool deadlock(void *me, void *blocker)	/* czy ten, na kogo czekamy, sam czeka na nas */
{
	struct waiter *w;
	for (int n = 0; n < 64 && blocker; n++) {
		if (blocker == me) return true;
		void *next = NULL;
		list_for_each(w, &waiters, list) if (w->owner == blocker && w->blocker) { next = w->blocker; break; }
		blocker = next;
	}
	return false;
}
static long wait_free(struct inode *i, int kind, void *owner, int type, s64 s, s64 e, bool wait)
{
	struct lock *c;
	while ((c = conflict(i, kind, owner, type, s, e))) {
		if (!wait) return -EAGAIN;
		if (kind == POSIX && deadlock(owner, c->owner)) return -EDEADLK;
		struct waiter w = { .owner = owner, .blocker = c->owner };
		list_add_tail(&w.list, &waiters);
		int r = wait_event_interruptible(lockq, !w.blocker);
		list_del(&w.list);
		if (r) return r;
	}
	return 0;
}
/* Ustawia fragment s..e na podany rodzaj (F_UNLCK = zdejmuje), łącząc i dzieląc to, co właściciel już ma. */
static long apply(struct inode *i, int kind, void *owner, int type, s64 s, s64 e)
{
	struct lock *l, **p, *add = NULL, *split = NULL;
	for (l = i->locks; l; l = l->next)
		if (l->owner == owner && l->kind == kind && l->type != type && l->start < s && l->end > e && !(split = lock_new())) return -ENOLCK;
	if (type != F_UNLCK && !(add = lock_new())) { lock_free(split); return -ENOLCK; }
	for (p = (struct lock **)&i->locks; (l = *p); ) {
		if (l->owner != owner || l->kind != kind) { p = &l->next; continue; }
		if (l->type == type && l->start <= (e == END_MAX ? e : e + 1) && (l->end == END_MAX ? l->end : l->end + 1) >= s) {
			s = min(s, l->start); e = max(e, l->end);
			*p = l->next; lock_free(l); continue;
		}
		if (l->start > e || l->end < s) { p = &l->next; continue; }
		if (l->start < s && l->end > e) {
			*split = *l; split->start = e + 1; l->end = s - 1;
			l->next = split; p = &split->next; split = NULL; continue;
		}
		if (l->start < s) l->end = s - 1;
		else if (l->end > e) l->start = e + 1;
		else { *p = l->next; lock_free(l); continue; }
		p = &l->next;
	}
	if (add) { *add = (struct lock){ .next = i->locks, .owner = owner, .kind = kind, .type = type, .pid = kind == OFD ? -1 : current->proc->tgid, .start = s, .end = e }; i->locks = add; }
	changed();
	return 0;
}
static void drop_owner(struct inode *i, void *owner)
{
	bool any = false;
	if (!i) return;
	for (struct lock **p = (struct lock **)&i->locks, *l; (l = *p); )
		if (l->owner == owner) { *p = l->next; lock_free(l); any = true; } else p = &l->next;
	if (any) changed();
}
void locks_fd_closed(struct files *t, struct file *f) { drop_owner(f->inode, t); }	/* POSIX: znikają po zamknięciu dowolnego fd tego pliku */
void locks_file_released(struct file *f) { drop_owner(f->inode, f); }

long file_setlk(struct file *f, int fd, int cmd, u64 arg)
{
	struct flock l; struct inode *i = f->inode; bool ofd = cmd >= F_OFD_GETLK, get = cmd == F_GETLK || cmd == F_OFD_GETLK;
	void *owner = ofd ? (void *)f : current->files; int kind = ofd ? OFD : POSIX;
	if (get_user(l, (struct flock *)arg)) return -EFAULT;
	if (!i || (ofd && l.l_pid) || l.l_type < F_RDLCK || l.l_type > F_UNLCK || (get && l.l_type == F_UNLCK)) return -EINVAL;
	s64 s, e, base = l.l_whence == 0 ? 0 : l.l_whence == 1 ? f->pos : l.l_whence == 2 ? i->size : -1;
	if (base < 0) return -EINVAL;
	if (__builtin_add_overflow(base, l.l_start, &s)) return -EOVERFLOW;
	if (l.l_len > 0) { if (__builtin_add_overflow(s, l.l_len - 1, &e)) return -EOVERFLOW; }
	else if (l.l_len < 0) { e = s - 1; if (s < 0 || __builtin_add_overflow(s, l.l_len, &s)) return -EINVAL; }
	else e = END_MAX;
	if (s < 0) return -EINVAL;
	if (get) {
		struct lock *c = conflict(i, kind, owner, l.l_type, s, e);
		if (!c) l.l_type = F_UNLCK;
		else { l.l_type = c->type; l.l_whence = 0; l.l_start = c->start; l.l_len = c->end == END_MAX ? 0 : c->end - c->start + 1; l.l_pid = c->pid; }
		return put_user(l, (struct flock *)arg);
	}
	if ((l.l_type == F_RDLCK && !file_readable(f)) || (l.l_type == F_WRLCK && !file_writable(f))) return -EBADF;
	long r = l.l_type == F_UNLCK ? 0 : wait_free(i, kind, owner, l.l_type, s, e, cmd == F_SETLKW || cmd == F_OFD_SETLKW);
	if (!r) r = apply(i, kind, owner, l.l_type, s, e);
	/* Czekaliśmy, a inny wątek zamknął w tym czasie plik: blokady nikt by już nie zdjął. */
	if (!r && !ofd && current->files->fd[fd] != f) { drop_owner(i, owner); r = -EBADF; }
	return r;
}
long file_flock(struct file *f, int op)
{
	int k = op & ~4, type = k == 1 ? F_RDLCK : k == 2 ? F_WRLCK : F_UNLCK; struct inode *i = f->inode;
	if (!i || (k != 1 && k != 2 && k != 8)) return -EINVAL;
	for (struct lock *l = i->locks; l; l = l->next) if (l->owner == f && l->kind == FLOCK && l->type == type) return 0;
	long r = apply(i, FLOCK, f, F_UNLCK, 0, END_MAX);	/* zmiana rodzaju: najpierw oddajemy starą, jak w Linuksie */
	if (r || type == F_UNLCK) return r;
	if ((r = wait_free(i, FLOCK, f, type, 0, END_MAX, !(op & 4)))) return r;
	return apply(i, FLOCK, f, type, 0, END_MAX);
}
