/* Kicia - potoki (a | b) i kolejki FIFO z nazwą (mkfifo).
 *
 * Bufor to 64 KB podzielone na 16 stron. Strony przydzielamy dopiero przy zapisie
 * i oddajemy po przeczytaniu, więc setki bezczynnych potoków prawie nic nie kosztują.
 * rd i wr to liczniki bajtów, które tylko rosną; miejsce w buforze to reszta z PIPE_SIZE. */
#include "fs.h"
#define PIPE_PAGES 16
#define PIPE_SIZE (PIPE_PAGES * PAGE_SIZE)
/* Strony potoków nie należą do żadnego programu, więc oom_kill() ich nie widzi. Dlatego, jak w Linuksie,
 * gdy zwykłe programy mają już ponad 1024 pełnowymiarowe potoki, kolejne dostają tylko po 2 strony. */
#define PIPE_PAGES_SOFT 16384
static u64 pledged;
#define PIPE_BUF 4096UL		/* tyle bajtów zapisujemy niepodzielnie */

struct pipe {
	struct page *pg[PIPE_PAGES];
	u64 rd, wr, size;
	int readers, writers;		/* otwarte końce */
	u32 rseq, wseq;			/* ile razy otwarto do czytania i do zapisu (FIFO) */
	struct wait_queue rq, wq;
	struct inode *inode;		/* tylko FIFO */
};
static inline u64 used(struct pipe *p) { return p->wr - p->rd; }
static inline u64 space(struct pipe *p) { return p->size - used(p); }

/* Budzi drugą stronę, ale nie oddaje jej od razu procesora: lepiej najpierw
 * napełnić (albo opróżnić) cały bufor niż przełączać się po każdym kawałku. */
static void wake_later(struct wait_queue *q)
{
	bool r = current->need_resched;
	wake_up(q);
	current->need_resched = r;
}
static struct pipe *pipe_new(void)
{
	struct pipe *p = kzalloc(sizeof(*p));
	if (!p) return NULL;
	wait_queue_init(&p->rq); wait_queue_init(&p->wq);
	p->size = current->euid && pledged >= PIPE_PAGES_SOFT ? 2 * PAGE_SIZE : PIPE_SIZE; pledged += p->size >> PAGE_SHIFT;
	return p;
}
static void pipe_free(struct pipe *p)
{
	for (int i = 0; i < PIPE_PAGES; i++) if (p->pg[i]) put_page(p->pg[i]);
	pledged -= p->size >> PAGE_SHIFT;
	kfree(p);
}

static ssize_t pipe_read(struct file *f, void *buf, size_t n, loff_t *pos)
{
	struct pipe *p = f->priv; size_t got = 0;
	if (!n) return 0;
	while (!used(p)) {
		if (!p->writers) return 0;
		if (f->flags & O_NONBLOCK) return -EAGAIN;
		int r = wait_event_interruptible(p->rq, used(p) || !p->writers);
		if (r) return r;
	}
	bool full = space(p) < PIPE_BUF;
	n = min(n, used(p));
	while (got < n) {
		u32 i = p->rd / PAGE_SIZE % PIPE_PAGES, o = p->rd % PAGE_SIZE;
		size_t l = min(n - got, PAGE_SIZE - o);
		memcpy((char *)buf + got, (char *)page_address(p->pg[i]) + o, l);
		got += l; p->rd += l;
		/* Strona przeczytana do końca wraca do puli, chyba że zapis już do niej zawinął. */
		if (o + l == PAGE_SIZE && used(p) && used(p) <= PIPE_SIZE - PAGE_SIZE) { put_page(p->pg[i]); p->pg[i] = NULL; }
	}
	if (!used(p)) {		/* pusty: zostaje najwyżej jedna strona, i to na początku */
		struct page *keep = NULL;
		for (int i = 0; i < PIPE_PAGES; i++) {
			if (!keep) keep = p->pg[i]; else if (p->pg[i]) put_page(p->pg[i]);
			p->pg[i] = NULL;
		}
		p->pg[0] = keep; p->rd = p->wr = 0;
	}
	if (full && space(p) >= PIPE_BUF) wake_later(&p->wq);
	return got;
}

static ssize_t pipe_write(struct file *f, const void *buf, size_t n, loff_t *pos)
{
	struct pipe *p = f->priv; size_t done = 0; int r = 0;
	while (done < n) {
		size_t need = n <= PIPE_BUF ? n - done : 1;	/* mały zapis wchodzi cały albo wcale */
		if (!p->readers) { send_signal_task(current, SIGPIPE, NULL); r = -EPIPE; break; }
		if (space(p) < need) {
			if (f->flags & O_NONBLOCK) { r = -EAGAIN; break; }
			wake_later(&p->rq);
			r = wait_event_interruptible(p->wq, space(p) >= need || !p->readers);
			if (r) break;
			continue;
		}
		u32 i = p->wr / PAGE_SIZE % PIPE_PAGES, o = p->wr % PAGE_SIZE;
		size_t l = min(min(n - done, PAGE_SIZE - o), space(p));
		if (!p->pg[i] && !(p->pg[i] = alloc_user_page())) { r = -ENOMEM; break; }
		memcpy((char *)page_address(p->pg[i]) + o, (const char *)buf + done, l);
		p->wr += l; done += l;
	}
	if (done) wake_later(&p->rq);
	return done ? done : r;
}

static u32 pipe_poll(struct file *f, struct poll_table *pt)
{
	struct pipe *p = f->priv; u32 m = 0;
	if (file_readable(f)) {
		poll_wait(&p->rq, pt);
		if (used(p)) m |= POLLIN | POLLRDNORM;
		if (!p->writers && f->pos != p->wseq) m |= POLLHUP;	/* pisarz był i odszedł */
	}
	if (file_writable(f)) {
		poll_wait(&p->wq, pt);
		if (space(p) >= PIPE_BUF) m |= POLLOUT | POLLWRNORM;
		if (!p->readers) m |= POLLERR;
	}
	return m;
}
static long pipe_ioctl(struct file *f, u32 cmd, u64 arg)
{
	struct pipe *p = f->priv;
	return cmd == FIONREAD ? put_user((int)used(p), (int *)arg) : -ENOTTY;
}
static void pipe_put(struct pipe *p, bool r, bool w)
{
	p->readers -= r; p->writers -= w;
	if (p->readers || p->writers) { wake_up(&p->rq); wake_up(&p->wq); return; }
	if (p->inode) p->inode->pipe = NULL;
	pipe_free(p);
}
static void pipe_release(struct file *f) { if (f->priv) pipe_put(f->priv, file_readable(f), file_writable(f)); }

static const struct file_ops pipe_ops = {
	.read = pipe_read, .write = pipe_write, .poll = pipe_poll, .ioctl = pipe_ioctl, .release = pipe_release,
};

static void drop_fd(int fd) { struct file *f = current->files->fd[fd]; current->files->fd[fd] = NULL; fput(f); }
long sys_pipe2(int *ufd, int flags)
{
	int fd[2]; long e = -ENOMEM;
	struct file *r, *w;
	if (flags & ~(O_CLOEXEC | O_NONBLOCK | O_DIRECT)) return -EINVAL;
	/* sprawdzamy adres, zanim cokolwiek powstanie */
	if (copy_from_user(fd, ufd, sizeof(fd)) || copy_to_user(ufd, fd, sizeof(fd))) return -EFAULT;
	struct pipe *p = pipe_new();
	if (!p) return -ENOMEM;
	p->readers = p->writers = 1;
	r = file_alloc(&pipe_ops, O_RDONLY | (flags & O_NONBLOCK), p, S_IFIFO | 0600);
	if (!r || IS_ERR(r)) { pipe_free(p); return r ? PTR_ERR(r) : -ENOMEM; }
	w = file_alloc(&pipe_ops, O_WRONLY | (flags & O_NONBLOCK), p, S_IFIFO | 0600);
	if (!w || IS_ERR(w)) { e = w ? PTR_ERR(w) : -ENOMEM; p->writers = 0; fput(r); return e; }
	r->pos = -1;
	if ((e = fd[0] = fd_install(r, flags & O_CLOEXEC)) < 0) { fput(r); fput(w); return e; }
	if ((e = fd[1] = fd_install(w, flags & O_CLOEXEC)) < 0) { drop_fd(fd[0]); fput(w); return e; }
	if (copy_to_user(ufd, fd, sizeof(fd))) { drop_fd(fd[0]); drop_fd(fd[1]); return -EFAULT; }
	return 0;
}

/* ---- FIFO: potok, który ma nazwę ---- */
int fifo_open(struct inode *in, struct file *f)
{
	struct pipe *p = in->pipe; bool r = file_readable(f), w = file_writable(f); int e = 0;
	if (!p) {
		if (!(p = pipe_new())) return -ENOMEM;
		p->inode = in; in->pipe = p;
	}
	if (w && !r && !p->readers && (f->flags & O_NONBLOCK)) {
		if (!p->writers) pipe_put(p, false, false);
		return -ENXIO;
	}
	p->readers += r; p->rseq += r; p->writers += w; p->wseq += w;
	u32 rs = p->rseq, ws = p->wseq;
	if (r) wake_up(&p->wq);
	if (w) wake_up(&p->rq);
	/* Otwarcie jednego końca czeka na kogoś z drugiej strony. */
	if (r && !w && !p->writers && !(f->flags & O_NONBLOCK)) e = wait_event_interruptible(p->rq, p->wseq != ws);
	else if (w && !r && !p->readers) e = wait_event_interruptible(p->wq, p->rseq != rs);
	if (e) { pipe_put(p, r, w); return e; }
	f->ops = &pipe_ops; f->priv = p;
	f->pos = r && !w && !p->writers && p->wseq == ws ? (loff_t)ws : -1;
	return 0;
}
void fifo_free(struct inode *in)
{
	if (in->pipe) { pipe_free(in->pipe); in->pipe = NULL; }
}
