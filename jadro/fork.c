/* Kicia - tworzenie, kończenie i odbieranie procesów. */
#include "fs.h"
extern void ret_from_fork(void), fp_save(struct fp_state *);
#define MAX_TASKS 2000

s32 alloc_tid(void)
{
	static s32 last;	/* pierwszy numer to 1 */
	struct task *t;
again:	/* numer nie może też być numerem żyjącej grupy ani sesji, której lider już się skończył */
	if (++last > 32767) last = 2;
	list_for_each(t, &all_tasks, all) if (t->tid == last || t->proc->pgid == last || t->proc->sid == last) goto again;
	return last;
}
void process_put(struct process *p) { if (!--p->refs) kfree(p); }

static struct process *process_new(struct task *leader, struct task *parent)
{
	struct process *p = kzalloc(sizeof(*p));
	if (!p) return NULL;
	p->refs = 1; p->tgid = leader->tid; p->leader = leader; p->parent = parent;
	list_init(&p->children); list_init(&p->sibling); list_init(&p->threads); list_init(&p->wait_child);
	sigpending_init(&p->pending);
	p->exit_signal = SIGCHLD;
	for (int i = 0; i < RLIM_NLIMITS; i++) p->rlim[i].rlim_cur = p->rlim[i].rlim_max = RLIM_INFINITY;
	p->rlim[RLIMIT_STACK].rlim_cur = STACK_SIZE;
	p->rlim[RLIMIT_NOFILE] = (struct rlimit){ NR_OFILE, NR_OFILE };
	p->rlim[RLIMIT_CORE].rlim_cur = 0;
	p->rlim[RLIMIT_NPROC] = (struct rlimit){ MAX_TASKS, MAX_TASKS };
	return p;
}
static void itimer_fire(struct timer *t)
{
	struct process *p = t->arg;
	send_signal(p, SIGALRM, NULL);
	/* Spóźnione tyknięcia pomijamy, a między kolejnymi zostawiamy programom co najmniej 100 us. Inaczej budzik
	 * co 1 us zajmuje na wolnym procesorze cały czas samymi przerwaniami i system stoi. */
	if (p->itimer_interval) timer_mod(t, max(t->expires + p->itimer_interval, ktime_ns() + 100000));
}
static void link_task(struct task *t)
{
	list_add_tail(&t->all, &all_tasks);
	list_add_tail(&t->thread_node, &t->proc->threads);
	t->proc->nr_threads++; nr_tasks++; nr_forks++;
}
struct task *kthread_create(void (*fn)(void *), void *arg, const char *name)
{
	struct task *t = task_new();
	if (!t) return NULL;
	t->tid = alloc_tid();
	t->proc = process_new(t, NULL);
	timer_setup(&t->proc->itimer, itimer_fire, t->proc);
	t->proc->pgid = t->proc->sid = t->tid;
	t->sighand = kzalloc(sizeof(struct sighand)); t->sighand->refs = 1;
	strlcpy(t->comm, name, sizeof(t->comm));
	t->kfn = fn; t->ctx.x19 = (u64)fn; t->ctx.x20 = (u64)arg;
	t->ctx.lr = (u64)ret_from_fork; t->ctx.sp = (u64)task_regs(t);
	link_task(t);
	wake_task(t);
	return t;
}

long sys_clone(u64 flags, u64 newsp, u32 *ptid, u64 tls, u32 *ctid)
{
	if ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND)) return -EINVAL;
	if ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM)) return -EINVAL;
	if (flags & (CLONE_NSMASK | CLONE_PIDFD)) return -EINVAL;
	/* Program startowy musi móc działać nawet wtedy, gdy inni zajęli wszystko: jego koniec to awaria systemu. */
	bool init = current->proc->tgid == 1;
	if (init ? nr_tasks >= MAX_TASKS + 20 : nr_tasks >= MAX_TASKS || (u64)nr_tasks >= current->proc->rlim[RLIMIT_NPROC].rlim_cur) return -EAGAIN;
	if (free_pages_count < mem_part(2048) && !init) disk_shrink(true);
	if (free_pages_count < mem_part(init ? 600 : 2048)) return -ENOMEM;
	struct task *t = task_new();
	if (!t) return -ENOMEM;
	int err = -ENOMEM;
	t->tid = alloc_tid();
	strlcpy(t->comm, current->comm, sizeof(t->comm));
	t->blocked = current->blocked; t->nice = current->nice;
	t->uid = current->uid; t->euid = current->euid; t->suid = current->suid;
	t->gid = current->gid; t->egid = current->egid; t->sgid = current->sgid;
	t->ngroups = current->ngroups; memcpy(t->groups, current->groups, sizeof(t->groups));
	if (!(flags & CLONE_VM)) { t->altstack_sp = current->altstack_sp; t->altstack_size = current->altstack_size; t->altstack_flags = current->altstack_flags; }

	if (flags & CLONE_VM) { t->mm = current->mm; t->mm->refs++; }
	else if (!(t->mm = mm_dup(current->mm))) goto fail;
	if (flags & CLONE_FILES) { t->files = current->files; t->files->refs++; }
	else if (!(t->files = files_dup(current->files))) goto fail;
	if (flags & CLONE_FS) { t->fs = current->fs; t->fs->refs++; }
	else if (!(t->fs = fs_dup(current->fs))) goto fail;
	if (flags & CLONE_SIGHAND) { t->sighand = current->sighand; t->sighand->refs++; }
	else {
		if (!(t->sighand = kmalloc(sizeof(struct sighand)))) goto fail;
		memcpy(t->sighand, current->sighand, sizeof(struct sighand)); t->sighand->refs = 1;
	}
	if (flags & CLONE_THREAD) { t->proc = current->proc; t->proc->refs++; }
	else {
		struct process *c = current->proc, *p;
		struct task *par = (flags & CLONE_PARENT) && c->parent ? c->parent : c->leader;
		if (!(p = process_new(t, par))) goto fail;
		t->proc = p;
		p->pgid = c->pgid; p->sid = c->sid; p->tty = c->tty;
		memcpy(p->rlim, c->rlim, sizeof(p->rlim));
		p->exit_signal = (flags & CLONE_PARENT) ? c->exit_signal : (flags & 0xff) <= NSIG ? (s32)(flags & 0xff) : 0;
		timer_setup(&p->itimer, itimer_fire, p);
		list_add_tail(&p->sibling, &par->proc->children);
	}
	struct pt_regs *r = task_regs(t);
	*r = *task_regs(current);
	r->regs[0] = 0; r->syscallno = -1;
	if (newsp) r->sp = newsp;
	fp_save(&current->fp); t->fp = current->fp;
	t->tpidr = (flags & CLONE_SETTLS) ? tls : read_sysreg(tpidr_el0);
	t->ctx.lr = (u64)ret_from_fork; t->ctx.sp = (u64)r;
	s32 tid = t->tid;
	if (flags & CLONE_PARENT_SETTID) put_user((u32)tid, ptid);
	if (flags & CLONE_CHILD_CLEARTID) t->clear_child_tid = (u64)ctid;
	if (flags & CLONE_CHILD_SETTID) {
		u64 a = (u64)ctid; struct mm *save = current->mm;
		current->mm = t->mm; put_user((u32)tid, (u32 *)a); current->mm = save;
	}
	link_task(t);
	if (flags & CLONE_VFORK) t->vfork_waiter = current;
	/* Nowy program poczeka, aż ten skończy swoją kolej albo zaśnie. Inaczej powłoka po każdym uruchomieniu
	 * czegokolwiek szłaby na koniec kolejki: przy 10 zapracowanych programach to 0,3 s na polecenie. */
	bool was = current->need_resched;
	wake_task(t);
	current->need_resched = was;
	if (flags & CLONE_VFORK) {
		/* Rodzic czeka, aż dziecko zrobi exec albo się skończy. */
		for (;;) {
			struct task *c = find_task(tid);
			if (!c || c->vfork_waiter != current) break;
			if (current->killed || current->proc->exiting) { c->vfork_waiter = NULL; break; }	/* SIGKILL ma działać także tutaj */
			current->state = TASK_INTERRUPTIBLE; schedule();
		}
	}
	return tid;
fail:
	if (t->mm) mm_put(t->mm);
	if (t->files) files_put(t->files);
	if (t->fs) fs_put(t->fs);
	if (t->sighand && !--t->sighand->refs) kfree(t->sighand);
	task_free(t);
	return err;
}

static struct task *init_task(void) { return find_task(1); }
bool is_orphaned_pgrp(s32 pgid)
{
	struct task *t;
	list_for_each(t, &all_tasks, all) {
		struct process *p = t->proc;
		if (t != p->leader || p->pgid != pgid || p->exiting || !p->parent) continue;
		struct process *pp = p->parent->proc;
		if (pp->tgid != 1 && pp->pgid != pgid && pp->sid == p->sid) return false;
	}
	return true;
}
static bool pgrp_has_stopped(s32 pgid)
{
	struct task *t;
	list_for_each(t, &all_tasks, all) if (t->proc->pgid == pgid && t->proc->stop_sig) return true;
	return false;
}
static void reap(struct process *p)
{
	struct task *l = p->leader;
	list_del(&p->sibling); list_del(&l->all); list_del(&l->thread_node);
	nr_tasks--;
	p->refs--;
	if (l == current) l->state = TASK_DEAD;		/* pamięć zwolni schedule_tail następnego zadania */
	else task_free(l);
	timer_cancel(&p->itimer);
	sigpending_flush(&p->pending);
	kfree(p);
}
static void notify_parent(struct process *p, int code, int status)
{
	struct process *pp = p->parent->proc;
	struct siginfo si = { .si_signo = SIGCHLD, .si_code = code };
	si.chld.pid = p->tgid; si.chld.uid = p->leader->uid; si.chld.status = status;
	si.chld.utime = process_utime(p) / 10000000; si.chld.stime = process_stime(p) / 10000000;
	struct ksigaction *a = &p->parent->sighand->action[SIGCHLD];
	bool exited = code <= CLD_DUMPED;
	if (exited ? p->exit_signal > 0 : !(a->flags & SA_NOCLDSTOP)) send_signal(pp, exited ? p->exit_signal : SIGCHLD, &si);
	struct wait_entry *e, *n;
	list_for_each_safe(e, n, &pp->wait_child, list) wake_task(e->task);
}
void notify_parent_stop(struct process *p, bool cont) { if (p->parent) notify_parent(p, cont ? CLD_CONTINUED : CLD_STOPPED, cont ? SIGCONT : p->stop_sig); }

void do_exit(int code)
{
	struct task *t = current; struct process *p = t->proc;
	if (p->tgid == 1 && p->nr_threads == 1) panic("program startowy zakończył się (kod %d, sygnał %d)", code >> 8, code & 127);
	if (!p->exiting && p->nr_threads == 1) p->exit_code = code;
	if (p->nr_threads == 1) p->exiting = true;
	exit_robust_list();
	if (t->clear_child_tid && t->mm->refs > 1) {
		put_user((u32)0, (u32 *)t->clear_child_tid);
		futex_wake_addr(t->clear_child_tid, 1);
	}
	if (p->nr_threads == 1 && p->sid == p->tgid && p->tty) tty_hangup_session(p);
	struct files *fl = t->files; t->files = NULL; files_put(fl);
	struct fs_ctx *fs = t->fs; t->fs = NULL; fs_put(fs);
	struct mm *mm = t->mm; t->mm = NULL; mm_switch(NULL); mm_put(mm);
	if (t->vfork_waiter) { struct task *w = t->vfork_waiter; t->vfork_waiter = NULL; wake_task(w); }
	if (!--t->sighand->refs) { kfree(t->sighand); }
	static struct sighand none = { .refs = 1 << 30 };
	t->sighand = &none;
	sigpending_flush(&t->pending);
	account_kernel();
	p->dead_utime += t->utime; p->dead_stime += t->stime; t->utime = t->stime = 0;
	p->nr_threads--;
	if (t != p->leader) {
		list_del(&t->all); list_del(&t->thread_node); nr_tasks--;
		p->refs--;
		t->state = TASK_DEAD;
	} else t->state = TASK_ZOMBIE;
	if (p->nr_threads == 0) {
		timer_cancel(&p->itimer);
		/* Dzieci przechodzą pod opiekę procesu 1. */
		struct process *init = init_task()->proc, *c, *n;
		list_for_each_safe(c, n, &p->children, sibling) {
			list_del(&c->sibling); c->parent = init->leader; list_add_tail(&c->sibling, &init->children);
			c->exit_signal = SIGCHLD;
			if (c->pdeathsig && c->nr_threads) send_signal(c, c->pdeathsig, NULL);
			if (c->nr_threads == 0) { notify_parent(c, (c->exit_code & 127) ? CLD_KILLED : CLD_EXITED, 0); continue; }
			if (c->pgid != p->pgid && pgrp_has_stopped(c->pgid) && is_orphaned_pgrp(c->pgid)) { kill_pgrp(c->pgid, SIGHUP, NULL); kill_pgrp(c->pgid, SIGCONT, NULL); }
		}
		int ec = p->exit_code, sig = ec & 127;
		struct ksigaction *a = &p->parent->sighand->action[SIGCHLD];
		bool autoreap = p->exit_signal == SIGCHLD && (a->handler == SIG_IGN || (a->flags & SA_NOCLDWAIT));
		notify_parent(p, sig ? CLD_KILLED : CLD_EXITED, sig ? sig : (ec >> 8) & 255);
		if (autoreap) reap(p);
	}
	schedule();
	panic("martwe zadanie znów działa");
}
void do_group_exit(int code)
{
	struct process *p = current->proc; struct task *t;
	if (p->exiting) code = p->exit_code;
	else {
		p->exiting = true; p->exit_code = code; p->stop_sig = 0;
		list_for_each(t, &p->threads, thread_node) if (t != current && t->state != TASK_ZOMBIE) {
			t->killed = true;
			if (t->state == TASK_STOPPED) t->state = TASK_INTERRUPTIBLE;
			if (t->state == TASK_INTERRUPTIBLE) wake_task(t);
		}
	}
	do_exit(code);
}
long sys_exit(int code) { do_exit((code & 255) << 8); }
long sys_exit_group(int code) { do_group_exit((code & 255) << 8); }

/* ---- wait4 / waitid ---- */
static bool wait_match(struct process *c, int type, s32 id)
{ return type == 0 || (type == 1 && c->tgid == id) || (type == 2 && c->pgid == id); }
static void fill_rusage(struct rusage *ru, u64 ut, u64 st)
{
	memset(ru, 0, sizeof(*ru));
	ru->ru_utime = (struct timeval){ ut / NSEC_PER_SEC, ut % NSEC_PER_SEC / 1000 };
	ru->ru_stime = (struct timeval){ st / NSEC_PER_SEC, st % NSEC_PER_SEC / 1000 };
}
/* Zwraca pid, 0 (nic gotowego) albo -ECHILD. */
static s32 wait_scan(int type, s32 id, int opt, int *code, int *status, struct rusage *ru)
{
	struct process *me = current->proc, *c; bool any = false;
	list_for_each(c, &me->children, sibling) {
		if (!wait_match(c, type, id)) continue;
		any = true;
		s32 pid = c->tgid;
		if (c->nr_threads == 0 && (opt & WEXITED)) {
			int sig = c->exit_code & 127;
			*code = sig ? CLD_KILLED : CLD_EXITED; *status = c->exit_code;
			u64 ut = process_utime(c), st = process_stime(c);
			fill_rusage(ru, ut, st);
			if (!(opt & WNOWAIT)) { me->cutime += ut + c->cutime; me->cstime += st + c->cstime; reap(c); }
			return pid;
		}
		fill_rusage(ru, process_utime(c), process_stime(c));
		if (c->stop_sig && !c->stop_reported && (opt & WUNTRACED)) {
			if (!(opt & WNOWAIT)) c->stop_reported = true;
			*code = CLD_STOPPED; *status = c->stop_sig << 8 | 0x7f; return pid;
		}
		if (c->cont_pending && (opt & WCONTINUED)) {
			if (!(opt & WNOWAIT)) c->cont_pending = false;
			*code = CLD_CONTINUED; *status = 0xffff; return pid;
		}
	}
	return any ? 0 : -ECHILD;
}
static s32 do_wait(int type, s32 id, int opt, int *code, int *status, struct rusage *ru)
{
	struct wait_entry e = { .task = current };
	struct process *me = current->proc; s32 r;
	list_add_tail(&e.list, &me->wait_child);
	for (;;) {
		r = wait_scan(type, id, opt, code, status, ru);
		if (r || (opt & WNOHANG)) break;
		if (signal_pending()) { r = -ERESTARTSYS; break; }
		current->state = TASK_INTERRUPTIBLE; schedule();
	}
	list_del(&e.list);
	return r;
}
long sys_wait4(s32 pid, int *ustatus, int opt, struct rusage *uru)
{
	int code, status; struct rusage ru;
	if (opt & ~(WNOHANG | WUNTRACED | WCONTINUED | 0xe0000000)) return -EINVAL;
	int type = pid == -1 ? 0 : pid > 0 ? 1 : 2;
	s32 id = pid > 0 ? pid : pid == 0 ? current->proc->pgid : -pid;
	s32 r = do_wait(type, id, (opt & 11) | WEXITED, &code, &status, &ru);
	if (r <= 0) return r;
	if (ustatus && put_user(status, ustatus)) return -EFAULT;
	if (uru && copy_to_user(uru, &ru, sizeof(ru))) return -EFAULT;
	return r;
}
long sys_waitid(int type, s32 id, struct siginfo *usi, int opt, struct rusage *uru)
{
	int code = 0, status = 0; struct rusage ru;
	if (type < 0 || type > 2 || !(opt & (WEXITED | WUNTRACED | WCONTINUED))) return -EINVAL;
	s32 r = do_wait(type, type == 2 && !id ? current->proc->pgid : id, opt, &code, &status, &ru);
	if (r < 0) return r;
	struct siginfo si = { 0 };
	if (r) {
		si.si_signo = SIGCHLD; si.si_code = code; si.chld.pid = r;
		si.chld.status = code == CLD_EXITED ? status >> 8 & 255 : code == CLD_KILLED ? status & 127 : code == CLD_STOPPED ? status >> 8 : SIGCONT;
	}
	if (usi && copy_to_user(usi, &si, sizeof(si))) return -EFAULT;
	if (uru && copy_to_user(uru, &ru, sizeof(ru))) return -EFAULT;
	return 0;
}
long sys_getrusage(int who, struct rusage *u)
{
	struct rusage ru; struct process *p = current->proc;
	if (who == 0) fill_rusage(&ru, process_utime(p), process_stime(p));
	else if (who == -1) fill_rusage(&ru, p->cutime, p->cstime);
	else if (who == 1) fill_rusage(&ru, current->utime, current->stime);
	else return -EINVAL;
	if (who >= 0) ru.ru_maxrss = current->mm->rss * 4;
	return copy_to_user(u, &ru, sizeof(ru));
}
u64 process_utime(struct process *p)
{ u64 s = p->dead_utime; struct task *t; list_for_each(t, &p->threads, thread_node) s += t->utime; return s; }
u64 process_stime(struct process *p)
{ u64 s = p->dead_stime; struct task *t; list_for_each(t, &p->threads, thread_node) s += t->stime; return s; }

/* ---- grupy procesów i sesje ---- */
long sys_setpgid(s32 pid, s32 pgid)
{
	struct process *me = current->proc, *p = pid ? find_process(pid) : me;
	if (pgid < 0) return -EINVAL;
	if (!p || (p != me && (!p->parent || p->parent->proc != me))) return -ESRCH;
	if (p != me && p->did_exec) return -EACCES;
	if (p->sid != me->sid || p->sid == p->tgid) return -EPERM;
	if (!pgid) pgid = p->tgid;
	if (pgid != p->tgid) {
		struct task *t; bool ok = false;
		list_for_each(t, &all_tasks, all) if (t->proc->pgid == pgid && t->proc->sid == me->sid) ok = true;
		if (!ok) return -EPERM;
	}
	p->pgid = pgid;
	return 0;
}
long sys_getpgid(s32 pid) { struct process *p = pid ? find_process(pid) : current->proc; return p ? p->pgid : -ESRCH; }
long sys_getsid(s32 pid) { struct process *p = pid ? find_process(pid) : current->proc; return p ? p->sid : -ESRCH; }
long sys_setsid(void)
{
	struct process *p = current->proc; struct task *t;
	list_for_each(t, &all_tasks, all) if (t->proc->pgid == p->tgid) return -EPERM;
	p->sid = p->pgid = p->tgid; p->tty = NULL;
	return p->sid;
}
