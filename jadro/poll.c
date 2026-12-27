/* Kicia - czekanie na wiele plików naraz: poll, select, epoll oraz eventfd. */
#include "fs.h"
#define ALWAYS_READY (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM)
#define SIG_UNBLOCKABLE (sigmask(SIGKILL) | sigmask(SIGSTOP))

static u32 file_poll(struct file *f, struct poll_table *pt) { return f->ops->poll ? f->ops->poll(f, pt) : ALWAYS_READY; }

/* ---- wspólne dla poll i select ----
 * Każdy wpis trzyma referencję do pliku, bo inny wątek może go w tym czasie zamknąć,
 * a kolejka, w której stoimy, zniknęłaby razem z plikiem. */
struct pent { struct wait_entry w; struct file *f; };
struct pchunk { struct pchunk *next; u32 n; struct pent e[]; };
#define CHUNK_ENTS ((PAGE_SIZE - sizeof(struct pchunk)) / sizeof(struct pent))
struct pwait { struct poll_table pt; struct file *cur; struct pchunk *more; u32 n; bool nomem; struct pent e[8]; };

static void pw_add(struct poll_table *pt, struct wait_queue *q)
{
	struct pwait *w = container_of(pt, struct pwait, pt); struct pent *e;
	if (w->n < ARRAY_SIZE(w->e)) e = &w->e[w->n++];
	else {
		if (!w->more || w->more->n == CHUNK_ENTS) {
			struct pchunk *c = kmalloc(PAGE_SIZE);
			if (!c) { w->nomem = true; return; }
			c->next = w->more; c->n = 0; w->more = c;
		}
		e = &w->more->e[w->more->n++];
	}
	e->w = (struct wait_entry){ .task = current };
	e->f = get_file(w->cur);
	wait_add(q, &e->w);
}
static void pw_init(struct pwait *w) { w->pt.add = pw_add; w->cur = NULL; w->more = NULL; w->n = 0; w->nomem = false; }
static void pw_drop(struct pent *e) { wait_del(&e->w); fput(e->f); }
static void pw_free(struct pwait *w)
{
	for (u32 i = 0; i < w->n; i++) pw_drop(&w->e[i]);
	for (struct pchunk *c = w->more, *n; c; c = n) {
		n = c->next;
		for (u32 i = 0; i < c->n; i++) pw_drop(&c->e[i]);
		kfree(c);
	}
}
/* Stan jednego deskryptora; -EBADF, gdy taki nie jest otwarty. */
static int pw_check(struct pwait *w, int fd, bool reg)
{
	struct file *f = fget(fd);
	if (!f) return -EBADF;
	w->cur = f;
	u32 m = file_poll(f, reg ? &w->pt : NULL);
	fput(f);
	return m;
}
/* Po przejrzeniu wszystkich plików: 1 = patrz jeszcze raz, 0 = minął czas, <0 = błąd. */
static int pw_sleep(struct pwait *w, u64 dl)
{
	if (ktime_ns() >= dl) return 0;
	if (w->nomem) return -ENOMEM;
	if (signal_pending()) return -ERESTARTNOHAND;
	sleep_until(dl);
	return 1;
}

static int get_deadline(const struct timespec *u, u64 *dl)
{
	struct timespec t;
	*dl = ~0UL;
	if (!u) return 0;
	if (get_user(t, u)) return -EFAULT;
	if (t.tv_sec < 0 || (u64)t.tv_nsec >= NSEC_PER_SEC) return -EINVAL;
	if (t.tv_sec < 4000000000L) *dl = ktime_ns() + t.tv_sec * NSEC_PER_SEC + t.tv_nsec;
	return 0;
}
/* Linux oddaje pozostały czas; dzięki temu wznowione wywołanie nie czeka od nowa. */
static void put_left(struct timespec *u, u64 dl)
{
	if (!u || dl == ~0UL) return;
	u64 now = ktime_ns(), l = dl > now ? dl - now : 0;
	put_user(((struct timespec){ l / NSEC_PER_SEC, l % NSEC_PER_SEC }), u);
}
/* Maska sygnałów na czas czekania. Gdy przyszedł sygnał, starą przywraca do_signal. */
static int mask_set(const u64 *um, size_t sz)
{
	u64 m;
	if (!um) return 0;
	if (sz != 8) return -EINVAL;
	if (get_user(m, um)) return -EFAULT;
	current->saved_blocked = current->blocked; current->restore_blocked = true;
	current->blocked = m & ~SIG_UNBLOCKABLE;
	return 0;
}
static void mask_restore(const u64 *um)
{
	if (um && current->restore_blocked) { current->restore_blocked = false; current->blocked = current->saved_blocked; }
}

long sys_ppoll(struct pollfd *ufds, u32 nfds, struct timespec *uts, const u64 *um, size_t sz)
{
	u64 dl; struct pollfd *p = NULL; struct pwait w; int r, cnt;
	if ((r = get_deadline(uts, &dl))) return r;
	if (nfds > 65536 || nfds > max(current->proc->rlim[RLIMIT_NOFILE].rlim_cur, 256UL)) return -EINVAL;
	if (nfds && !(p = kmalloc(nfds * sizeof(*p)))) return -ENOMEM;
	if (nfds && copy_from_user(p, ufds, nfds * sizeof(*p))) { kfree(p); return -EFAULT; }
	if ((r = mask_set(um, sz))) { kfree(p); return r; }
	pw_init(&w);
	bool reg = dl > ktime_ns();	/* bez czekania nie ma po co stawać w kolejkach */
	do {
		cnt = 0;
		for (u32 i = 0; i < nfds; i++) {
			p[i].revents = 0;
			if (p[i].fd < 0) continue;
			int m = pw_check(&w, p[i].fd, reg && !cnt);
			p[i].revents = m < 0 ? POLLNVAL : m & ((u16)p[i].events | POLLERR | POLLHUP);
			if (p[i].revents) cnt++;
		}
		reg = false;
	} while (!cnt && (r = pw_sleep(&w, dl)) > 0);
	pw_free(&w);
	if (cnt) r = cnt;
	if (r != -ENOMEM) for (u32 i = 0; i < nfds; i++) if (put_user(p[i].revents, &ufds[i].revents)) { r = -EFAULT; break; }
	kfree(p);
	put_left(uts, dl);
	if (r != -ERESTARTNOHAND) mask_restore(um);
	return r;
}

long sys_pselect6(int n, u64 *ur, u64 *uw, u64 *ue, struct timespec *uts, const u64 *usig)
{
	static const u32 want[3] = { POLLIN | POLLRDNORM | POLLRDBAND | POLLHUP | POLLERR, POLLOUT | POLLWRNORM | POLLWRBAND | POLLERR, POLLPRI };
	u64 dl, sig[2] = { 0, 0 }, *u[3] = { ur, uw, ue }, *in[3], *out[3]; struct pwait w; int r, cnt;
	if (n < 0) return -EINVAL;
	if (n > NR_OFILE) n = NR_OFILE;
	if (usig && copy_from_user(sig, usig, sizeof(sig))) return -EFAULT;
	if ((r = get_deadline(uts, &dl))) return r;
	u32 words = DIV_ROUND_UP(n, 64);
	u64 *b = kzalloc(6 * NR_OFILE / 8);
	if (!b) return -ENOMEM;
	for (int k = 0; k < 3; k++) {
		in[k] = b + k * (NR_OFILE / 64); out[k] = in[k] + 3 * (NR_OFILE / 64);
		if (u[k] && copy_from_user(in[k], u[k], words * 8)) { kfree(b); return -EFAULT; }
	}
	if ((r = mask_set((u64 *)sig[0], sig[1]))) { kfree(b); return r; }
	pw_init(&w);
	bool reg = dl > ktime_ns(), bad = false;
	do {
		cnt = 0;
		for (int fd = 0; fd < n && !bad; fd++) {
			u64 bit = 1UL << (fd % 64); u32 i = fd / 64;
			if (!((in[0][i] | in[1][i] | in[2][i]) >> (fd % 64))) { fd |= 63; continue; }	/* dalej w tym słowie pusto */
			if (!((in[0][i] | in[1][i] | in[2][i]) & bit)) continue;
			int m = pw_check(&w, fd, reg && !cnt);
			if (m < 0) { bad = true; break; }
			for (int k = 0; k < 3; k++) if ((in[k][i] & bit) && (m & want[k])) { out[k][i] |= bit; cnt++; }
		}
		reg = false;
	} while (!bad && !cnt && (r = pw_sleep(&w, dl)) > 0);
	pw_free(&w);
	if (bad) r = -EBADF; else if (cnt) r = cnt;
	if (r >= 0) for (int k = 0; k < 3; k++) if (u[k] && copy_to_user(u[k], out[k], words * 8)) r = -EFAULT;
	kfree(b);
	put_left(uts, dl);
	if (r != -ERESTARTNOHAND) mask_restore((u64 *)sig[0]);
	return r;
}

/* ---- epoll ----
 * Każdy obserwowany plik ma swój wpis (epitem) stojący w kolejkach pliku. Obudzenie
 * kolejki tylko dopisuje wpis do listy "ready"; prawdziwy stan sprawdza epoll_wait.
 * Wpis nie trzyma referencji do pliku: przy zamknięciu pliku usuwa go epoll_file_closed. */
#define EP_FLAGS (EPOLLET | EPOLLONESHOT | (1u << 28) | (1u << 29))
struct epoll { struct list_head items, ready; struct wait_queue q; int nested; };
struct epwait { struct wait_entry w; struct epwait *next; };
struct epitem {
	struct list_head all, byfile, rdy;
	struct epoll *ep; struct file *f; int fd;
	u32 ev; u64 data; struct epwait *ws;
};
struct eptable { struct poll_table pt; struct epitem *it; bool nomem; };
static const struct file_ops ep_ops;

static void ep_mark(struct epitem *it)
{
	if (!(it->ev & ~EP_FLAGS)) return;	/* EPOLLONESHOT już zadziałał */
	if (list_empty(&it->rdy)) list_add_tail(&it->rdy, &it->ep->ready);
	wake_up(&it->ep->q);
}
static void ep_wake(struct wait_entry *w) { ep_mark(w->arg); }
static void ep_add(struct poll_table *pt, struct wait_queue *q)
{
	struct eptable *t = container_of(pt, struct eptable, pt); struct epwait *w = kmalloc(sizeof(*w));
	if (!w) { t->nomem = true; return; }
	w->w = (struct wait_entry){ .task = current, .fn = ep_wake, .arg = t->it };
	w->next = t->it->ws; t->it->ws = w;
	wait_add(q, &w->w);
}
static void ep_remove(struct epitem *it)
{
	for (struct epwait *w = it->ws, *n; w; w = n) { n = w->next; wait_del(&w->w); kfree(w); }
	list_del(&it->all); list_del(&it->byfile); list_del(&it->rdy);
	if (it->f->ops == &ep_ops) it->ep->nested--;
	kfree(it);
}
void epoll_file_closed(struct file *f)
{
	struct epitem *it, *n;
	if (!f->epoll.next) return;
	list_for_each_safe(it, n, &f->epoll, byfile) ep_remove(it);
}
static void ep_release(struct file *f)
{
	struct epoll *ep = f->priv; struct epitem *it, *n;
	list_for_each_safe(it, n, &ep->items, all) ep_remove(it);
	kfree(ep);
}
/* Zbiera do max zdarzeń. Wpis bez EPOLLET zostaje na liście, dopóki plik jest gotowy. */
static int ep_harvest(struct epoll *ep, struct epoll_event *ev, int max)
{
	struct epitem *it; int n = 0, left = 0;
	list_for_each(it, &ep->ready, rdy) left++;
	while (left-- && n < max) {
		it = list_first(&ep->ready, struct epitem, rdy);
		list_del(&it->rdy);
		u32 m = file_poll(it->f, NULL) & it->ev & ~EP_FLAGS;
		if (!m) continue;
		ev[n++] = (struct epoll_event){ .events = m, .data = it->data };
		if (it->ev & EPOLLONESHOT) it->ev &= EP_FLAGS;
		else if (!(it->ev & EPOLLET)) list_add_tail(&it->rdy, &ep->ready);
	}
	return n;
}
static u32 ep_poll(struct file *f, struct poll_table *pt)
{
	struct epoll *ep = f->priv; struct epitem *it, *n;
	poll_wait(&ep->q, pt);
	list_for_each_safe(it, n, &ep->ready, rdy) {
		if (file_poll(it->f, NULL) & it->ev & ~EP_FLAGS) return POLLIN | POLLRDNORM;
		list_del(&it->rdy);
	}
	return 0;
}
static const struct file_ops ep_ops = { .poll = ep_poll, .release = ep_release };

static long anon_fd(const struct file_ops *ops, u32 flags, void *priv, bool cloexec)
{
	struct file *f = file_alloc(ops, flags, priv, 0600);
	if (!f || IS_ERR(f)) { kfree(priv); return f ? PTR_ERR(f) : -ENOMEM; }
	int fd = fd_install(f, cloexec);
	if (fd < 0) fput(f);
	return fd;
}
long sys_epoll_create1(int flags)
{
	if (flags & ~O_CLOEXEC) return -EINVAL;
	struct epoll *ep = kzalloc(sizeof(*ep));
	if (!ep) return -ENOMEM;
	list_init(&ep->items); list_init(&ep->ready); wait_queue_init(&ep->q);
	return anon_fd(&ep_ops, O_RDWR, ep, flags & O_CLOEXEC);
}
static long ep_insert(struct file *ef, struct file *f, int fd, const struct epoll_event *ev)
{
	struct epoll *ep = ef->priv;
	bool nest = f->ops == &ep_ops;
	/* Epoll w epollu działa, ale tylko na jednym poziomie, żeby nie dało się zrobić pętli. */
	if (nest && (((struct epoll *)f->priv)->nested || !list_empty(&ef->epoll))) return -ELOOP;
	struct epitem *it = kzalloc(sizeof(*it));
	if (!it) return -ENOMEM;
	it->ep = ep; it->f = f; it->fd = fd; it->ev = ev->events | POLLERR | POLLHUP; it->data = ev->data;
	list_add_tail(&it->all, &ep->items); list_add_tail(&it->byfile, &f->epoll); list_init(&it->rdy);
	if (nest) ep->nested++;
	struct eptable t = { .pt.add = ep_add, .it = it };
	u32 m = file_poll(f, &t.pt);
	if (t.nomem) { ep_remove(it); return -ENOMEM; }
	if (m & it->ev & ~EP_FLAGS) ep_mark(it);
	return 0;
}
static long ep_ctl(struct file *ef, struct file *f, int op, int fd, const struct epoll_event *ev)
{
	struct epitem *it, *hit = NULL;
	if (ef->ops != &ep_ops || ef == f) return -EINVAL;
	if (!f->ops->poll) return -EPERM;	/* zwykły plik jest zawsze gotowy, nie ma na co czekać */
	if (!f->epoll.next) list_init(&f->epoll);
	if (!ef->epoll.next) list_init(&ef->epoll);
	list_for_each(it, &f->epoll, byfile) if (it->ep == ef->priv && it->fd == fd) { hit = it; break; }
	switch (op) {
	case EPOLL_CTL_ADD: return hit ? -EEXIST : ep_insert(ef, f, fd, ev);
	case EPOLL_CTL_DEL: if (!hit) return -ENOENT; ep_remove(hit); return 0;
	case EPOLL_CTL_MOD:
		if (!hit) return -ENOENT;
		hit->ev = ev->events | POLLERR | POLLHUP; hit->data = ev->data;
		if (file_poll(f, NULL) & hit->ev & ~EP_FLAGS) ep_mark(hit);
		return 0;
	default: return -EINVAL;
	}
}
long sys_epoll_ctl(int epfd, int op, int fd, const struct epoll_event *uev)
{
	struct epoll_event ev = { 0 };
	if (op != EPOLL_CTL_DEL && get_user(ev, uev)) return -EFAULT;
	struct file *ef = fget(epfd), *f = fget(fd);
	long r = ef && f ? ep_ctl(ef, f, op, fd, &ev) : -EBADF;
	if (f) fput(f);
	if (ef) fput(ef);
	return r;
}
long sys_epoll_pwait(int epfd, struct epoll_event *uev, int max, int ms, const u64 *um, size_t sz)
{
	u64 dl = ms < 0 ? ~0UL : ktime_ns() + ms * NSEC_PER_MSEC; long r;
	if (max <= 0) return -EINVAL;
	if (max > 128) max = 128;	/* więcej odda następne wywołanie */
	struct file *ef = fget(epfd);
	if (!ef) return -EBADF;
	struct epoll_event *ev = NULL;
	if (ef->ops != &ep_ops) r = -EINVAL;
	else if (!(ev = kmalloc(max * sizeof(*ev)))) r = -ENOMEM;
	else if (!(r = mask_set(um, sz))) {
		struct epoll *ep = ef->priv;
		while (!(r = ep_harvest(ep, ev, max))) {
			if (ms == 0) break;
			r = wait_event_deadline(ep->q, !list_empty(&ep->ready), dl);
			if (r == -ETIME) { r = 0; break; }
			if (r) { r = -EINTR; break; }
		}
		if (r > 0 && copy_to_user(uev, ev, r * sizeof(*ev))) r = -EFAULT;
		if (r != -EINTR) mask_restore(um);
	}
	kfree(ev); fput(ef);
	return r;
}

/* ---- eventfd: licznik, na który można czekać ---- */
#define EFD_SEMAPHORE 1
struct eventfd { u64 cnt; bool sem; struct wait_queue q; };
#define EFD_MAX (~0UL - 1)
static ssize_t efd_read(struct file *f, void *buf, size_t n, loff_t *pos)
{
	struct eventfd *e = f->priv; int r;
	if (n < 8) return -EINVAL;
	if (!e->cnt && (f->flags & O_NONBLOCK)) return -EAGAIN;
	if ((r = wait_event_interruptible(e->q, e->cnt))) return r;
	u64 v = e->sem ? 1 : e->cnt;
	e->cnt -= v; memcpy(buf, &v, 8);
	wake_up(&e->q);
	return 8;
}
static ssize_t efd_write(struct file *f, const void *buf, size_t n, loff_t *pos)
{
	struct eventfd *e = f->priv; u64 v; int r;
	if (n < 8) return -EINVAL;
	memcpy(&v, buf, 8);
	if (v == ~0UL) return -EINVAL;
	if (v > EFD_MAX - e->cnt && (f->flags & O_NONBLOCK)) return -EAGAIN;
	if ((r = wait_event_interruptible(e->q, v <= EFD_MAX - e->cnt))) return r;
	e->cnt += v;
	wake_up(&e->q);
	return 8;
}
static u32 efd_poll(struct file *f, struct poll_table *pt)
{
	struct eventfd *e = f->priv;
	poll_wait(&e->q, pt);
	return (e->cnt ? POLLIN | POLLRDNORM : 0) | (e->cnt < EFD_MAX ? POLLOUT | POLLWRNORM : 0);
}
static void efd_release(struct file *f) { kfree(f->priv); }
static const struct file_ops efd_ops = { .read = efd_read, .write = efd_write, .poll = efd_poll, .release = efd_release };
long sys_eventfd2(u32 init, int flags)
{
	if (flags & ~(EFD_SEMAPHORE | O_CLOEXEC | O_NONBLOCK)) return -EINVAL;
	struct eventfd *e = kzalloc(sizeof(*e));
	if (!e) return -ENOMEM;
	e->cnt = init; e->sem = flags & EFD_SEMAPHORE; wait_queue_init(&e->q);
	return anon_fd(&efd_ops, O_RDWR | (flags & O_NONBLOCK), e, flags & O_CLOEXEC);
}
