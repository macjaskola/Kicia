/* Kicia - sygnały: wysyłanie, domyślne działania, wywoływanie obsługi w programie. */
#include "fs.h"
#define M(s) sigmask(s)
#define SIG_STOPS (M(SIGSTOP) | M(SIGTSTP) | M(SIGTTIN) | M(SIGTTOU))
#define SIG_IGNORED (M(SIGCHLD) | M(SIGCONT) | M(SIGURG) | M(SIGWINCH))
#define SIG_UNBLOCKABLE (M(SIGKILL) | M(SIGSTOP))
void notify_parent_stop(struct process *p, bool cont);

static int all_queued;		/* we wszystkich kolejkach razem: limit na kolejkę nie wystarczy, bo każdy wątek ma swoją */
void sigpending_init(struct sigpending *p) { p->set = 0; p->count = 0; list_init(&p->queue); }
void sigpending_flush(struct sigpending *p)
{
	struct sigqueue *q, *n;
	list_for_each_safe(q, n, &p->queue, list) { list_del(&q->list); kfree(q); }
	all_queued -= p->count; p->set = 0; p->count = 0;
}
static void drop(struct sigpending *p, u64 mask)
{
	struct sigqueue *q, *n;
	list_for_each_safe(q, n, &p->queue, list) if (M(q->info.si_signo) & mask) { list_del(&q->list); kfree(q); p->count--; all_queued--; }
	p->set &= ~mask;
}
static void drop_all(struct process *p, u64 mask)
{ struct task *t; drop(&p->pending, mask); list_for_each(t, &p->threads, thread_node) drop(&t->pending, mask); }

bool signal_pending(void)
{
	struct task *t = current;
	return t->killed || t->proc->exiting || t->proc->stop_sig || ((t->pending.set | t->proc->pending.set) & ~t->blocked);
}
static bool ignored(struct process *p, int sig)
{
	struct ksigaction *a = &p->leader->sighand->action[sig];
	struct task *t;
	if (p->leader->state == TASK_ZOMBIE) list_for_each(t, &p->threads, thread_node) if (t->state != TASK_ZOMBIE) { a = &t->sighand->action[sig]; break; }
	if (a->handler == SIG_IGN) return true;
	if (a->handler != SIG_DFL) return false;
	return (M(sig) & SIG_IGNORED) || p->tgid == 1;		/* procesu 1 nie da się zabić przypadkiem */
}
bool signal_ignored(struct task *t, int sig) { return (t->blocked & M(sig)) || t->sighand->action[sig].handler == SIG_IGN; }

static void wake_for_signal(struct task *t, bool kill)
{
	if (kill && t->state == TASK_STOPPED) t->state = TASK_INTERRUPTIBLE;
	if (t->state == TASK_INTERRUPTIBLE) wake_task(t);
	else if (t == current) t->need_resched = true;
}
static int queue_signal(struct sigpending *p, int sig, const struct siginfo *info)
{
	if (sig < 32 && (p->set & M(sig))) return 0;
	if (sig >= 32 && (p->count >= MAX_SIGQUEUE || all_queued >= 16 * MAX_SIGQUEUE)) return -EAGAIN;	/* inaczej program zapcha pamięć jądra */
	struct sigqueue *q = kmalloc(sizeof(*q));
	if (!q) { if (sig >= 32) return -EAGAIN; p->set |= M(sig); return 0; }	/* zwykły sygnał dojdzie, tylko bez szczegółów */
	p->count++; all_queued++;
	if (info) q->info = *info; else { memset(&q->info, 0, sizeof(q->info)); q->info.si_code = SI_KERNEL; }
	q->info.si_signo = sig;
	list_add_tail(&q->list, &p->queue); p->set |= M(sig);
	return 0;
}
static int do_send(struct process *p, struct task *only, int sig, const struct siginfo *info)
{
	struct task *t;
	if (sig == 0 || p->nr_threads == 0 || (only && only->state == TASK_ZOMBIE)) return 0;
	if (sig == SIGKILL) {
		if (p->tgid == 1) return 0;
		if (!p->exiting) { p->exiting = true; p->exit_code = SIGKILL; p->stop_sig = 0; }
		list_for_each(t, &p->threads, thread_node) if (t->state != TASK_ZOMBIE) { t->killed = true; wake_for_signal(t, true); }
		return 0;
	}
	if (sig == SIGCONT) {
		drop_all(p, SIG_STOPS);
		if (p->stop_sig) {
			p->stop_sig = 0; p->stop_reported = false; p->cont_pending = true;
			list_for_each(t, &p->threads, thread_node) if (t->state == TASK_STOPPED) { t->state = TASK_INTERRUPTIBLE; wake_task(t); }
			notify_parent_stop(p, true);
		}
	} else if (M(sig) & SIG_STOPS) drop_all(p, M(SIGCONT));
	u64 blocked = ~0UL; struct task *target = NULL;
	list_for_each(t, &p->threads, thread_node) {
		if (t->state == TASK_ZOMBIE || (only && t != only)) continue;
		blocked &= t->blocked;
		if (t->sigwait & M(sig)) { blocked |= M(sig); target = t; break; }
		if (!target && !(t->blocked & M(sig))) target = t;
	}
	if (!(blocked & M(sig)) && ignored(p, sig)) return 0;
	int r = queue_signal(only ? &only->pending : &p->pending, sig, info);
	if (r) return r;
	if (target) wake_for_signal(target, false);
	return 0;
}
int send_signal(struct process *p, int sig, const struct siginfo *info) { return do_send(p, NULL, sig, info); }
int send_signal_task(struct task *t, int sig, const struct siginfo *info) { return do_send(t->proc, t, sig, info); }
int kill_pgrp(s32 pgid, int sig, const struct siginfo *info)
{
	struct task *t, *n; int r = -ESRCH;
	list_for_each_safe(t, n, &all_tasks, all) if (t == t->proc->leader && t->proc->pgid == pgid && t->proc->nr_threads) { do_send(t->proc, NULL, sig, info); r = 0; }
	return r;
}
void force_signal(int sig, int code, u64 addr)
{
	struct siginfo si = { .si_signo = sig, .si_code = code }; si.fault.addr = addr;
	struct ksigaction *a = &current->sighand->action[sig];
	if (a->handler == SIG_IGN || (current->blocked & M(sig)) || (a->handler == SIG_DFL)) {
		a->handler = SIG_DFL; current->blocked &= ~M(sig);
		if (current->proc->tgid == 1) panic("program startowy zrobił błąd (sygnał %d, adres %lx, kod pod %lx)", sig, addr, task_regs(current)->pc);
	}
	queue_signal(&current->pending, sig, &si);
}
void flush_signal_handlers(struct task *t)
{
	if (t->sighand->refs > 1) {
		struct sighand *n = kmalloc(sizeof(*n));
		if (n) { memcpy(n, t->sighand, sizeof(*n)); n->refs = 1; t->sighand->refs--; t->sighand = n; }
	}
	for (int i = 1; i <= NSIG; i++) {
		struct ksigaction *a = &t->sighand->action[i];
		if (a->handler != SIG_IGN) a->handler = SIG_DFL;
		a->flags = a->mask = 0;
	}
	t->altstack_sp = t->altstack_size = 0; t->altstack_flags = 0;
}

/* ---- wywołanie obsługi w programie ---- */
struct sigcontext { u64 fault_address, regs[31], sp, pc, pstate; u8 reserved[4096] __aligned(16); };
struct ucontext { u64 flags, link; struct stack_t stack; u64 sigmask; u8 unused[120]; struct sigcontext mc __aligned(16); };
struct rt_sigframe { struct siginfo info; struct ucontext uc; u64 fp, lr; };
struct fpsimd_context { u32 magic, size, fpsr, fpcr; u64 v[64]; };
#define FPSIMD_MAGIC 0x46508001
_Static_assert(offsetof(struct ucontext, mc) == 176 && offsetof(struct sigcontext, reserved) == 288, "ucontext");
extern void fp_save(struct fp_state *), fp_load(struct fp_state *);

static int setup_frame(struct pt_regs *r, int sig, struct ksigaction *a, struct siginfo *si, u64 oldmask)
{
	struct task *t = current;
	u64 sp = r->sp;
	bool on = t->altstack_size && sp > t->altstack_sp && sp <= t->altstack_sp + t->altstack_size;
	if ((a->flags & SA_ONSTACK) && t->altstack_size && !on) sp = t->altstack_sp + t->altstack_size;
	sp = ((sp - sizeof(struct rt_sigframe)) & ~15UL);
	struct rt_sigframe *uf = (void *)sp, *f = kzalloc(sizeof(*f));
	if (!f) return -ENOMEM;
	f->info = *si;
	f->uc.stack.ss_sp = t->altstack_sp; f->uc.stack.ss_size = t->altstack_size;
	f->uc.stack.ss_flags = t->altstack_size ? (on ? SS_ONSTACK : 0) : SS_DISABLE;
	f->uc.sigmask = oldmask;
	memcpy(f->uc.mc.regs, r->regs, sizeof(r->regs));
	f->uc.mc.sp = r->sp; f->uc.mc.pc = r->pc; f->uc.mc.pstate = r->pstate;
	f->uc.mc.fault_address = si->si_code > 0 && si->si_code != SI_KERNEL ? si->fault.addr : 0;
	struct fpsimd_context *fc = (void *)f->uc.mc.reserved;
	fp_save(&t->fp);
	fc->magic = FPSIMD_MAGIC; fc->size = sizeof(*fc); fc->fpsr = t->fp.fpsr; fc->fpcr = t->fp.fpcr;
	memcpy(fc->v, t->fp.v, sizeof(fc->v));
	f->fp = r->regs[29]; f->lr = r->regs[30];
	int e = copy_to_user(uf, f, sizeof(*f));
	kfree(f);
	if (e) return e;
	r->regs[0] = sig; r->regs[1] = (u64)&uf->info; r->regs[2] = (u64)&uf->uc;
	r->regs[29] = (u64)&uf->fp;
	r->regs[30] = (a->flags & SA_RESTORER) ? a->restorer : SIGPAGE_ADDR;
	r->sp = sp; r->pc = a->handler; r->pstate &= ~(3UL << 10);
	return 0;
}
long sys_rt_sigreturn(void)
{
	struct pt_regs *r = task_regs(current);
	struct rt_sigframe *uf = (void *)r->sp, *f = kmalloc(sizeof(*f));
	if (!f) do_group_exit(SIGSEGV);
	if ((r->sp & 15) || copy_from_user(f, uf, sizeof(*f))) { kfree(f); r->syscallno = -1; force_signal(SIGSEGV, SEGV_MAPERR, r->sp); return 0; }
	current->blocked = f->uc.sigmask & ~SIG_UNBLOCKABLE;
	memcpy(r->regs, f->uc.mc.regs, sizeof(r->regs));
	r->sp = f->uc.mc.sp; r->pc = f->uc.mc.pc;
	r->pstate = f->uc.mc.pstate & 0xf0000000;	/* tylko flagi; trybu jądra program sobie nie nada */
	struct fpsimd_context *fc = (void *)f->uc.mc.reserved;
	if (fc->magic == FPSIMD_MAGIC) {
		current->fp.fpsr = fc->fpsr; current->fp.fpcr = fc->fpcr;
		memcpy(current->fp.v, fc->v, sizeof(fc->v)); fp_load(&current->fp);
	}
	current->altstack_sp = f->uc.stack.ss_sp;
	current->altstack_size = (f->uc.stack.ss_flags & SS_DISABLE) ? 0 : f->uc.stack.ss_size;
	kfree(f);
	r->syscallno = -1;
	return r->regs[0];
}
static void do_stop(int sig)
{
	struct process *p = current->proc;
	if (!p->stop_sig) { p->stop_sig = sig; p->stop_reported = p->cont_pending = false; notify_parent_stop(p, false); }
	while (p->stop_sig && !current->killed) { current->state = TASK_STOPPED; schedule(); }
}
static int dequeue(struct sigpending *p, u64 blocked, struct siginfo *si)
{
	u64 rdy = p->set & ~blocked;
	if (!rdy) return 0;
	u64 sync = rdy & (M(SIGSEGV) | M(SIGBUS) | M(SIGILL) | M(SIGTRAP) | M(SIGFPE));
	int sig = __builtin_ctzl(sync ? sync : rdy) + 1; bool more = false;
	struct sigqueue *q, *n, *hit = NULL;
	list_for_each_safe(q, n, &p->queue, list) if (q->info.si_signo == sig) { if (hit) more = true; else hit = q; }
	if (!more) p->set &= ~M(sig);
	if (hit) { *si = hit->info; list_del(&hit->list); kfree(hit); p->count--; all_queued--; }
	si->si_signo = sig;
	return sig;
}
void do_signal(struct pt_regs *r)
{
	struct task *t = current; struct process *p = t->proc;
	for (;;) {
		if (t->killed || p->exiting) do_exit(p->exit_code);
		if (p->stop_sig) { do_stop(0); continue; }
		struct siginfo si = { 0 };
		int sig = dequeue(&t->pending, t->blocked, &si);
		if (!sig) sig = dequeue(&p->pending, t->blocked, &si);
		if (!sig) break;
		struct ksigaction *sa = &t->sighand->action[sig], a = *sa;
		if (a.handler == SIG_IGN) continue;
		if (a.handler == SIG_DFL) {
			if ((M(sig) & SIG_IGNORED) || p->tgid == 1) continue;
			if (M(sig) & SIG_STOPS) { if (sig == SIGSTOP || !is_orphaned_pgrp(p->pgid)) do_stop(sig); continue; }
			if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL)
				printk("%s[%d]: sygnał %d, adres %lx, kod pod %lx - zamykam program\n", t->comm, t->tid, sig, si.si_code > 0 && si.si_code != SI_KERNEL ? si.fault.addr : 0, r->pc);
			do_group_exit(sig);
		}
		s64 ret = r->regs[0];
		if (r->syscallno >= 0) {
			if (ret == -ERESTARTNOHAND || ret == -ERESTART_RESTARTBLOCK || (ret == -ERESTARTSYS && !(a.flags & SA_RESTART))) r->regs[0] = -EINTR;
			else if (ret == -ERESTARTSYS) { r->regs[0] = r->orig_x0; r->pc -= 4; }
			r->syscallno = -1;
		}
		u64 old = t->restore_blocked ? t->saved_blocked : t->blocked;
		t->restore_blocked = false;
		if (a.flags & SA_RESETHAND) sa->handler = SIG_DFL;
		if (setup_frame(r, sig, &a, &si, old)) do_group_exit(SIGSEGV);
		t->blocked |= a.mask; if (!(a.flags & SA_NODEFER)) t->blocked |= M(sig);
		t->blocked &= ~SIG_UNBLOCKABLE;
		return;
	}
	if (r->syscallno >= 0) {
		s64 ret = r->regs[0];
		if (ret == -ERESTARTSYS || ret == -ERESTARTNOHAND) { r->regs[0] = r->orig_x0; r->pc -= 4; }
		else if (ret == -ERESTART_RESTARTBLOCK) { r->regs[8] = 128; r->pc -= 4; }
		r->syscallno = -1;
	}
	if (t->restore_blocked) { t->restore_blocked = false; t->blocked = t->saved_blocked; }
}

/* ---- wywołania systemowe ---- */
static struct siginfo from_user(int code)
{ struct siginfo si = { .si_code = code }; si.rt.pid = current->proc->tgid; si.rt.uid = current->uid; return si; }
static bool may_kill(struct process *p) { return p->leader->kfn ? false : !current->euid || current->euid == p->leader->uid || current->uid == p->leader->uid; }
long sys_kill(s32 pid, int sig)
{
	if (sig < 0 || sig > NSIG) return -EINVAL;
	struct siginfo si = from_user(SI_USER);
	if (pid > 0) {
		struct process *p = find_process(pid);
		return !p ? -ESRCH : !may_kill(p) ? -EPERM : send_signal(p, sig, &si);
	}
	struct task *t, *n; int r = -ESRCH;
	if (pid != -1) {	/* kill_pgrp() jest dla jądra i nie pyta o prawa, więc grupę obchodzimy tutaj */
		s32 pg = pid ? -pid : current->proc->pgid;
		list_for_each_safe(t, n, &all_tasks, all) {
			if (t != t->proc->leader || t->proc->pgid != pg) continue;
			if (may_kill(t->proc)) { send_signal(t->proc, sig, &si); r = 0; } else if (r) r = -EPERM;
		}
		return r;
	}
	list_for_each_safe(t, n, &all_tasks, all)
		if (t == t->proc->leader && t->proc->tgid > 1 && t->mm && t->proc != current->proc && may_kill(t->proc)) { send_signal(t->proc, sig, &si); r = 0; }
	return r;
}
static long do_tkill(s32 tgid, s32 tid, int sig)
{
	if (sig < 0 || sig > NSIG || tid <= 0) return -EINVAL;
	struct task *t = find_task(tid);
	if (!t || (tgid > 0 && t->proc->tgid != tgid)) return -ESRCH;
	if (!may_kill(t->proc)) return -EPERM;
	struct siginfo si = from_user(SI_TKILL);
	return send_signal_task(t, sig, &si);
}
long sys_tgkill(s32 tgid, s32 tid, int sig) { return tgid <= 0 ? -EINVAL : do_tkill(tgid, tid, sig); }
long sys_tkill(s32 tid, int sig) { return do_tkill(-1, tid, sig); }
long sys_rt_sigqueueinfo(s32 pid, int sig, struct siginfo *u)
{
	struct siginfo si; struct process *p = find_process(pid);
	if (sig < 0 || sig > NSIG) return -EINVAL;
	if (copy_from_user(&si, u, sizeof(si))) return -EFAULT;
	if (p && p != current->proc && (si.si_code >= 0 || si.si_code == SI_TKILL)) return -EPERM;	/* nie wolno udawać jądra ani kill() */
	return !p ? -ESRCH : !may_kill(p) ? -EPERM : send_signal(p, sig, &si);
}
long sys_rt_sigaction(int sig, const struct ksigaction *un, struct ksigaction *uo, size_t sz)
{
	struct ksigaction n;
	if (sig < 1 || sig > NSIG || sz != 8) return -EINVAL;
	if (un && copy_from_user(&n, un, sizeof(n))) return -EFAULT;
	if (un && (M(sig) & SIG_UNBLOCKABLE)) return -EINVAL;
	struct ksigaction *a = &current->sighand->action[sig];
	if (uo && copy_to_user(uo, a, sizeof(*a))) return -EFAULT;
	if (un) {
		n.mask &= ~SIG_UNBLOCKABLE; *a = n;
		if (n.handler == SIG_IGN || (n.handler == SIG_DFL && (M(sig) & SIG_IGNORED))) drop_all(current->proc, M(sig));
	}
	return 0;
}
long sys_rt_sigprocmask(int how, const u64 *un, u64 *uo, size_t sz)
{
	u64 n, o = current->blocked;
	if (sz != 8) return -EINVAL;
	if (un) {
		if (get_user(n, un)) return -EFAULT;
		n &= ~SIG_UNBLOCKABLE;
		if (how == SIG_BLOCK) current->blocked |= n; else if (how == SIG_UNBLOCK) current->blocked &= ~n;
		else if (how == SIG_SETMASK) current->blocked = n; else return -EINVAL;
	}
	return uo ? put_user(o, uo) : 0;
}
long sys_rt_sigpending(u64 *u, size_t sz) { return put_user((current->pending.set | current->proc->pending.set) & current->blocked, u); }
long sys_rt_sigsuspend(const u64 *um, size_t sz)
{
	u64 m;
	if (sz != 8) return -EINVAL;
	if (get_user(m, um)) return -EFAULT;
	current->saved_blocked = current->blocked; current->restore_blocked = true;
	current->blocked = m & ~SIG_UNBLOCKABLE;
	while (!signal_pending()) { current->state = TASK_INTERRUPTIBLE; schedule(); }
	return -ERESTARTNOHAND;
}
long sys_rt_sigtimedwait(const u64 *uset, struct siginfo *usi, const struct timespec *uts, size_t sz)
{
	u64 set, dl = ~0UL; struct timespec ts; struct siginfo si = { 0 };
	if (sz != 8 || get_user(set, uset)) return sz != 8 ? -EINVAL : -EFAULT;
	if (uts) { if (get_user(ts, uts)) return -EFAULT; if (ts.tv_sec < 0 || (u64)ts.tv_nsec >= NSEC_PER_SEC) return -EINVAL; if (ts.tv_sec < 4000000000L) dl = ktime_ns() + ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec; }
	set &= ~SIG_UNBLOCKABLE;
	for (;;) {
		int s = dequeue(&current->pending, ~set, &si);
		if (!s) s = dequeue(&current->proc->pending, ~set, &si);
		if (s) { si.si_signo = s; return usi && copy_to_user(usi, &si, sizeof(si)) ? -EFAULT : s; }
		if (signal_pending()) return -EINTR;
		if (ktime_ns() >= dl) return -EAGAIN;
		current->sigwait = set;
		sleep_until(dl);
		current->sigwait = 0;
	}
}
long sys_sigaltstack(const struct stack_t *un, struct stack_t *uo)
{
	struct task *t = current; struct stack_t n, o; u64 sp = task_regs(t)->sp;
	bool on = t->altstack_size && sp > t->altstack_sp && sp <= t->altstack_sp + t->altstack_size;
	if (un && get_user(n, un)) return -EFAULT;
	memset(&o, 0, sizeof(o)); o.ss_sp = t->altstack_sp; o.ss_size = t->altstack_size; o.ss_flags = !t->altstack_size ? SS_DISABLE : on ? SS_ONSTACK : 0;
	if (un) {
		if (on) return -EPERM;
		if (n.ss_flags & SS_DISABLE) t->altstack_sp = t->altstack_size = 0;
		else { if (n.ss_size < 2048) return -ENOMEM; t->altstack_sp = n.ss_sp; t->altstack_size = n.ss_size; }
	}
	return uo ? put_user(o, uo) : 0;
}
