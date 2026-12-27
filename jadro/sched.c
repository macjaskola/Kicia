/* Kicia - wybór zadania do uruchomienia, usypianie i budzenie. */
#include "fs.h"

static struct task idle_task;
struct task *current;
LIST_HEAD(all_tasks);
static LIST_HEAD(runq);
static LIST_HEAD(wokenq);		/* obudzeni przed chwilą, idą przed runq */
int nr_tasks;
u64 idle_ns, nr_switches, nr_forks;
void *kstack_low;			/* dół stosu bieżącego zadania, sprawdza go entry.S */
static struct task *dead_task;
#define SLICE 3				/* ile 10-milisekundowych tyknięć z rzędu */
#define STACK_MAGIC 0x6b69636961UL	/* "kicia" */
extern void cpu_switch(struct cpu_context *, struct cpu_context *);
extern void fp_save(struct fp_state *), fp_load(struct fp_state *);
extern char _boot_stack[];

void sched_init(void)
{
	current = &idle_task;
	strlcpy(idle_task.comm, "idle", 16);
	idle_task.kstack = _boot_stack; kstack_low = _boot_stack;
	*(u64 *)_boot_stack = STACK_MAGIC;
	list_init(&idle_task.run);
}
struct task *task_new(void)
{
	struct task *t = kzalloc(sizeof(*t));
	struct page *s = alloc_pages(2);
	if (!t || !s) { kfree(t); if (s) put_page(s); return NULL; }
	t->kstack = page_address(s);
	memset(t->kstack, 0, KSTACK_SIZE);
	*(u64 *)t->kstack = STACK_MAGIC;
	list_init(&t->run); list_init(&t->all); list_init(&t->thread_node);
	sigpending_init(&t->pending);
	t->state = TASK_UNINTERRUPTIBLE; t->slice = SLICE;
	t->start_time = ktime_ns();
	return t;
}
void task_free(struct task *t) { put_page(virt_to_page(t->kstack)); kfree(t); }

static void account(u64 *where)
{
	u64 now = ktime_ns();
	*where += now - current->acct_stamp;
	current->acct_stamp = now;
}
void account_user(void) { account(&current->utime); }
void account_kernel(void) { account(&current->stime); }

void schedule_tail(void)
{
	if (dead_task) { task_free(dead_task); dead_task = NULL; }
}
void schedule(void)
{
	struct task *prev = current, *next;
	BUG_ON(*(u64 *)prev->kstack != STACK_MAGIC);
	account(prev == &idle_task ? &idle_ns : &prev->stime);
	prev->need_resched = false;
	if (prev != &idle_task && prev->state == TASK_RUNNING && list_empty(&prev->run)) list_add_tail(&prev->run, &runq);
	/* Obudzeni mają pierwszeństwo, ale co szesnasty raz ktoś z kolejki: tłum drzemiących nie może zagłodzić reszty. */
	static u32 turn;
	struct list_head *q = !list_empty(&wokenq) && (list_empty(&runq) || ++turn % 16) ? &wokenq : &runq;
	if (list_empty(q)) next = &idle_task;
	else {
		next = list_first(q, struct task, run);
		/* nice N: program przepuszcza N razy tych, którzy są w kolejce za nim */
		for (int i = 0; q == &runq && next->nice > next->passed && next->run.next != q && i < 64; i++) {
			next->passed++; list_del(&next->run); list_add_tail(&next->run, q);
			next = list_first(q, struct task, run);
		}
		next->passed = 0; list_del(&next->run);
	}
	if (next == prev) return;
	nr_switches++;
	if (prev->state == TASK_DEAD) dead_task = prev;
	if (prev->mm) { fp_save(&prev->fp); prev->tpidr = read_sysreg(tpidr_el0); }
	next->acct_stamp = prev->acct_stamp;
	current = next; kstack_low = next->kstack;
	if (next->mm != prev->mm || prev->state == TASK_DEAD) mm_switch(next->mm);
	if (next->mm) { fp_load(&next->fp); write_sysreg(next->tpidr, tpidr_el0); timer_program(); }
	cpu_switch(&prev->ctx, &next->ctx);
	schedule_tail();
}
void idle_loop(void)
{
	for (;;) {
		while (list_empty(&runq) && list_empty(&wokenq)) __asm__ volatile("dsb sy; wfi; msr daifclr, #2; isb; msr daifset, #2");
		schedule();
	}
}
void wake_task(struct task *t)
{
	if (t->state != TASK_INTERRUPTIBLE && t->state != TASK_UNINTERRUPTIBLE) return;
	t->state = TASK_RUNNING;
	if (!list_empty(&t->run) || t == current) return;
	/* Kto spał i nie zużył swojego przydziału, wchodzi bez kolejki (np. terminal). */
	if (t->slice > 0) { list_add_tail(&t->run, &wokenq); current->need_resched = true; }
	else { t->slice = SLICE; list_add_tail(&t->run, &runq); }
}
void sched_tick(void)
{
	if (current == &idle_task) return;
	if (--current->slice <= 0) {
		current->slice = SLICE;
		if (!list_empty(&runq) || !list_empty(&wokenq)) current->need_resched = true;
	}
}
void wake_up(struct wait_queue *q)
{
	struct wait_entry *e, *n;
	list_for_each_safe(e, n, &q->waiters, list) { if (e->fn) e->fn(e); else wake_task(e->task); }
}
static void sleep_timeout(struct timer *t) { wake_task(t->arg); }
bool sleep_until(u64 deadline)
{
	struct timer t;
	if (deadline == ~0UL) { current->state = TASK_INTERRUPTIBLE; schedule(); return false; }
	if (ktime_ns() >= deadline) return true;
	timer_setup(&t, sleep_timeout, current);
	current->state = TASK_INTERRUPTIBLE;
	timer_mod(&t, deadline);
	schedule();
	timer_cancel(&t);
	return ktime_ns() >= deadline;
}
struct task *find_task(s32 tid)
{
	struct task *t;
	list_for_each(t, &all_tasks, all) if (t->tid == tid) return t;
	return NULL;
}
struct process *find_process(s32 tgid)
{
	struct task *t = find_task(tgid);
	return t && t->proc->tgid == tgid ? t->proc : NULL;
}
const char *task_state_letter(struct task *t)
{
	switch (t->state) {
	case TASK_RUNNING: return "R"; case TASK_INTERRUPTIBLE: return "S"; case TASK_UNINTERRUPTIBLE: return "D";
	case TASK_STOPPED: return "T"; default: return "Z";
	}
}
/* Skończyła się pamięć: kończymy program, który zajął jej najwięcej. */
void oom_kill(void)
{
	struct task *t; struct process *worst = NULL; u64 rss = 0, n;
	/* patrzymy na wszystkie wątki, bo lider mógł się już skończyć */
	list_for_each(t, &all_tasks, all)
		if (t->mm && t->proc->tgid != 1 && t->proc != worst && (n = t->mm->rss + mm_table_pages(t->mm)) > rss) { rss = n; worst = t->proc; }
	current->need_resched = true;
	if (!worst) panic("skończyła się pamięć i nie ma czego zamknąć");
	if (!worst->exiting && !worst->leader->killed)
		printk("Brak pamięci: zamykam %s (pid %d, zajmuje %lu MB)\n", worst->leader->comm, worst->tgid, rss >> 8);
	send_signal(worst, SIGKILL, NULL);
}
