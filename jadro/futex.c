/* Kicia - futex: czekanie na zmianę słowa w pamięci programu (podstawa blokad i wątków). */
#include "sched.h"
struct fkey { struct mm *mm; u64 addr; };
struct fwait { struct list_head list; struct fkey key; struct task *task; u32 bits; bool woken; };
static LIST_HEAD(waiting);

static bool same(struct fkey a, struct fkey b) { return a.mm == b.mm && a.addr == b.addr; }
/* Pamięć wspólna: klucz = adres fizyczny (działa między procesami). Prywatna: program i adres w nim,
 * bo po fork() pierwszy zapis przenosi słowo na inną stronę i adres fizyczny się zmienia. */
static int fkey(u64 uaddr, struct fkey *key, u32 *val)
{
	u32 *p = (u32 *)user_word(uaddr);
	if (!p) return (uaddr & 3) ? -EINVAL : -EFAULT;
	struct vma *v = find_vma(current->mm, uaddr);
	if (v && (v->flags & MAP_SHARED)) { key->mm = NULL; key->addr = __pa(p); } else { key->mm = current->mm; key->addr = uaddr; }
	if (val) *val = *(volatile u32 *)p;
	return 0;
}
static long wake(struct fkey key, int n, u32 bits)
{
	struct fwait *w, *x; long c = 0;
	list_for_each_safe(w, x, &waiting, list) {
		if (c >= n) break;
		if (same(w->key, key) && (w->bits & bits)) { list_del(&w->list); w->woken = true; wake_task(w->task); c++; }
	}
	return c;
}
long futex_wake_addr(u64 uaddr, int n) { struct fkey k; int e = fkey(uaddr, &k, NULL); return e ? e : wake(k, n, ~0u); }
static long futex_wait(u64 uaddr, u32 val, u32 bits, u64 dl)
{
	struct fkey key; u32 cur; int e = fkey(uaddr, &key, &cur);
	if (e) return e;
	if (cur != val) return -EAGAIN;
	struct fwait w = { .key = key, .task = current, .bits = bits };
	list_add_tail(&w.list, &waiting);
	for (;;) {
		bool late = sleep_until(dl);
		if (w.woken) return 0;
		if (late && dl != ~0UL) { list_del(&w.list); return -ETIMEDOUT; }
		if (!signal_pending()) continue;
		list_del(&w.list);
		if (dl == ~0UL) return -ERESTARTSYS;
		/* SIGSTOP i SIGCONT nie mogą skrócić ani wydłużyć czekania: wznawiamy z tym samym końcem */
		current->restart_futex = uaddr; current->restart_val = val; current->restart_bits = bits; current->restart_deadline = dl;
		return -ERESTART_RESTARTBLOCK;
	}
}
long futex_restart(void) { return futex_wait(current->restart_futex, current->restart_val, current->restart_bits, current->restart_deadline); }
long sys_futex(u64 uaddr, int op, u32 val, u64 uts, u64 uaddr2, u32 val3)
{
	int cmd = op & 127; struct fkey key, key2; u64 dl = ~0UL; u32 cur; int e; struct timespec ts;
	switch (cmd) {
	case 0: case 9:			/* WAIT, WAIT_BITSET */
		if (cmd == 9 && !val3) return -EINVAL;
		if (uts) {
			if (get_user(ts, (struct timespec *)uts)) return -EFAULT;
			if (ts.tv_sec < 0 || (u64)ts.tv_nsec >= NSEC_PER_SEC) return -EINVAL;
			if (ts.tv_sec > 4000000000L) ts.tv_sec = 4000000000L;	/* inaczej mnożenie się przepełni */
			dl = ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
			if (cmd == 0) dl += ktime_ns();
			else if (op & 256) { u64 off = realtime_ns() - ktime_ns(); dl = dl > off ? dl - off : 0; }
		}
		return futex_wait(uaddr, val, cmd == 9 ? val3 : ~0u, dl);
	case 1: case 10:		/* WAKE, WAKE_BITSET */
		if (cmd == 10 && !val3) return -EINVAL;
		return (e = fkey(uaddr, &key, NULL)) ? e : wake(key, val, cmd == 10 ? val3 : ~0u);
	case 3: case 4: {		/* REQUEUE, CMP_REQUEUE */
		if ((e = fkey(uaddr, &key, &cur)) || (e = fkey(uaddr2, &key2, NULL))) return e;
		if (cmd == 4 && cur != val3) return -EAGAIN;
		long c = wake(key, val, ~0u); struct fwait *q; int left = uts;
		list_for_each(q, &waiting, list) if (left > 0 && same(q->key, key)) { q->key = key2; left--; c++; }
		return c; }
	default: return -ENOSYS;
	}
}
long sys_set_robust_list(u64 head, size_t len) { if (len != 24) return -EINVAL; current->robust_list = head; return 0; }
/* Wątek ginie: oznaczamy blokady z jego listy, żeby następny chętny dostał EOWNERDEAD, a nie czekał wiecznie. */
static void owner_died(u64 a, bool pending)
{
	u32 v;
	if ((a & 3) || get_user(v, (u32 *)a)) return;
	if (pending && !v) { futex_wake_addr(a, 1); return; }
	if ((v & 0x3fffffff) != (u32)current->tid) return;
	if (!put_user((v & 0x80000000) | 0x40000000, (u32 *)a) && (v & 0x80000000)) futex_wake_addr(a, 1);
}
void exit_robust_list(void)
{
	struct { u64 next; s64 off; u64 pending; } h; u64 head = current->robust_list, e, n;
	if (!head || !current->mm) return;
	current->robust_list = 0;
	if (copy_from_user(&h, (void *)head, sizeof(h))) return;
	e = h.next & ~1UL; h.pending &= ~1UL;
	for (int i = 0; i < 2048 && e != head; i++, e = n & ~1UL) {	/* listę pisze program, więc może być zapętlona */
		int bad = get_user(n, (u64 *)e);
		if (e != h.pending) owner_died(e + h.off, false);
		if (bad) break;
	}
	if (h.pending) owner_died(h.pending + h.off, true);
}
