/* Kicia - procesy, wątki, czekanie i sygnały.
 *
 * NAJWAŻNIEJSZA ZASADA: jest jeden procesor, a kod jądra działa zawsze z
 * wyłączonymi przerwaniami. Nic nam nie przerwie pracy, dopóki sami nie zaśniemy
 * (wait_event*, schedule, sleep_until). Blokady są więc niepotrzebne; trzeba tylko
 * pamiętać, że po każdym zaśnięciu świat mógł się zmienić. Procedury obsługi
 * przerwań (irq_handler_t, timer.fn) nie mogą zasypiać. */
#pragma once
#include "kernel.h"
#include "uapi.h"
#include "mm.h"

struct files; struct fs_ctx; struct tty; struct file;

enum { TASK_RUNNING, TASK_INTERRUPTIBLE, TASK_UNINTERRUPTIBLE, TASK_STOPPED, TASK_ZOMBIE, TASK_DEAD };

struct cpu_context { u64 x19, x20, x21, x22, x23, x24, x25, x26, x27, x28, fp, lr, sp; };
struct fp_state { u64 v[64]; u32 fpsr, fpcr; u64 pad; } __aligned(16);

struct sigqueue { struct list_head list; struct siginfo info; };
struct sigpending { u64 set; struct list_head queue; int count; };
#define MAX_SIGQUEUE 2048	/* ile sygnałów czasu rzeczywistego może czekać w jednej kolejce */
#define MAX_GROUPS 32

/* Wspólne dla wszystkich wątków procesu. */
struct process {
	int refs;		/* liczba wątków + zombie lidera */
	int nr_threads;
	s32 tgid, pgid, sid;
	struct task *leader;
	struct task *parent;	/* lider procesu rodzica */
	struct list_head children;	/* struct process.sibling */
	struct list_head sibling;
	struct list_head threads;	/* struct task.thread_node */
	struct sigpending pending;
	struct tty *tty;	/* terminal sterujący */
	bool exiting, did_exec;
	int exit_code;		/* w formacie wait(): kod<<8 albo sygnał */
	int stop_sig;		/* !=0: zatrzymany tym sygnałem */
	bool stop_reported, cont_pending;
	u64 cutime, cstime;	/* ns, po odebranych dzieciach */
	u64 dead_utime, dead_stime;	/* po zakończonych wątkach */
	struct timer itimer; u64 itimer_interval;
	struct rlimit rlim[RLIM_NLIMITS];
	s32 exit_signal, pdeathsig;
	struct list_head wait_child;	/* struct wait_entry: kto czeka w wait4 */
};
struct sighand { int refs; struct ksigaction action[NSIG + 1]; };

struct task {
	struct cpu_context ctx;		/* musi być pierwsze (switch.S) */
	struct fp_state fp;
	u64 tpidr;
	void *kstack;
	int state;
	s32 tid;
	char comm[16];
	struct list_head run;		/* kolejka gotowych */
	struct list_head all;		/* wszystkie wątki w systemie */
	struct list_head thread_node;
	struct process *proc;
	struct mm *mm;			/* NULL = wątek jądra */
	struct files *files;
	struct fs_ctx *fs;
	struct sighand *sighand;
	struct sigpending pending;
	u64 blocked, saved_blocked, sigwait;	/* sigwait: na co czeka sigtimedwait */
	bool restore_blocked;
	u64 altstack_sp, altstack_size; u32 altstack_flags;
	u64 utime, stime, start_time;	/* ns */
	u64 acct_stamp;
	bool need_resched, killed;
	u64 clear_child_tid;
	struct task *vfork_waiter;
	u32 uid, euid, suid, gid, egid, sgid;
	int ngroups; u32 groups[MAX_GROUPS];	/* grupy dodatkowe */
	int slice;
	u64 restart_deadline; void *restart_rem;	/* wznawianie nanosleep po zatrzymaniu */
	u64 restart_futex; u32 restart_val, restart_bits;	/* to samo dla futex z limitem czasu; 0 = nanosleep */
	s32 nice, passed;
	void (*kfn)(void *); void *karg;
	u32 robust_len; u64 robust_list;
};
extern struct task *current;
extern struct list_head all_tasks;
extern int nr_tasks;
extern u64 idle_ns, nr_switches, nr_forks;

#define KSTACK_SIZE 16384UL
#define task_regs(t) ((struct pt_regs *)((char *)(t)->kstack + KSTACK_SIZE) - 1)

void sched_init(void);
void __noreturn idle_loop(void);
struct task *task_new(void);
void task_free(struct task *t);
s32 alloc_tid(void);
void process_put(struct process *p);
void account_user(void);	/* wejście z programu do jądra */
void account_kernel(void);	/* powrót do programu */
void oom_kill(void);
long futex_wake_addr(u64 uaddr, int n);
long futex_restart(void);
void exit_robust_list(void);
bool in_group(u32 gid);
void schedule(void);
void wake_task(struct task *t);
void sched_tick(void);
struct task *find_task(s32 tid);
struct process *find_process(s32 tgid);
struct task *kthread_create(void (*fn)(void *), void *arg, const char *name);
void __noreturn do_exit(int code);		/* kod w formacie wait() */
void __noreturn do_group_exit(int code);
int do_execve(const char *path, char **argv, char **envp);	/* argv/envp w pamięci jądra */
extern const char *task_state_letter(struct task *t);	/* "R","S","D","T","Z" */

/* ---- czekanie ---- */
struct wait_queue { struct list_head waiters; };
struct wait_entry {
	struct list_head list;
	struct task *task;
	void (*fn)(struct wait_entry *);	/* NULL = obudź task */
	void *arg;
};
#define WAIT_QUEUE_INIT(n) { LIST_HEAD_INIT((n).waiters) }
static inline void wait_queue_init(struct wait_queue *q) { list_init(&q->waiters); }
static inline void wait_add(struct wait_queue *q, struct wait_entry *e) { list_add_tail(&e->list, &q->waiters); }
static inline void wait_del(struct wait_entry *e) { list_del(&e->list); }
void wake_up(struct wait_queue *q);		/* budzi wszystkich; wolno wołać z przerwania */
bool signal_pending(void);			/* czy current ma sygnał do obsłużenia */

/* Czeka, aż cond będzie prawdą. Zwraca 0 albo -ERESTARTSYS, gdy przyszedł sygnał. */
#define wait_event_interruptible(q, cond) ({ \
	int _r = 0; struct wait_entry _e = { .task = current }; \
	wait_add(&(q), &_e); \
	for (;;) { \
		if (cond) break; \
		if (signal_pending()) { _r = -ERESTARTSYS; break; } \
		current->state = TASK_INTERRUPTIBLE; schedule(); \
	} \
	wait_del(&_e); _r; })
/* Śpi do podanej chwili (ktime_ns) albo do obudzenia. deadline ~0UL = bez limitu.
 * Zwraca true, gdy minął czas. Stan na wejściu ustawia sama. */
bool sleep_until(u64 deadline);
/* Jak wait_event_interruptible, ale z limitem: 0 = warunek spełniony, -ETIME, -ERESTARTSYS. */
#define wait_event_deadline(q, cond, deadline) ({ \
	int _r = 0; u64 _d = (deadline);	/* raz, bo termin bywa liczony od teraz */ \
	struct wait_entry _e = { .task = current }; \
	wait_add(&(q), &_e); \
	for (;;) { \
		if (cond) break; \
		if (signal_pending()) { _r = -ERESTARTSYS; break; } \
		if (ktime_ns() >= _d) { _r = -ETIME; break; } \
		sleep_until(_d); \
	} \
	wait_del(&_e); _r; })

/* ---- sygnały ---- */
#define sigmask(s) (1UL << ((s) - 1))
void sigpending_init(struct sigpending *p);
void sigpending_flush(struct sigpending *p);
int send_signal(struct process *p, int sig, const struct siginfo *info);	/* info NULL = od jądra */
int send_signal_task(struct task *t, int sig, const struct siginfo *info);
int kill_pgrp(s32 pgid, int sig, const struct siginfo *info);	/* -ESRCH gdy pusta */
void force_signal(int sig, int code, u64 addr);	/* błąd bieżącego programu */
bool signal_ignored(struct task *t, int sig);	/* SIG_IGN albo zablokowany - dla SIGTTIN/SIGTTOU */
bool is_orphaned_pgrp(s32 pgid);
void do_signal(struct pt_regs *regs);
void flush_signal_handlers(struct task *t);	/* przy exec */
u64 process_utime(struct process *p);		/* ns */
u64 process_stime(struct process *p);
