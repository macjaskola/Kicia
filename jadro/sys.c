/* Kicia - drobne wywołania systemowe: czas, tożsamość, informacje o systemie. */
#include "fs.h"
char utsname_node[65] = "kicia", utsname_domain[65] = "(none)";

long sys_getpid(void) { return current->proc->tgid; }
long sys_gettid(void) { return current->tid; }
long sys_getppid(void) { return current->proc->parent ? current->proc->parent->proc->tgid : 0; }
long sys_getuid(void) { return current->uid; }
long sys_geteuid(void) { return current->euid; }
long sys_getgid(void) { return current->gid; }
long sys_getegid(void) { return current->egid; }
long sys_setresuid(u32 r, u32 e, u32 s)
{
	struct task *t = current;
#define OKID(x) ((x) == ~0u || !t->euid || (x) == t->uid || (x) == t->euid || (x) == t->suid)
	if (!OKID(r) || !OKID(e) || !OKID(s)) return -EPERM;
	if (r != ~0u) t->uid = r;
	if (e != ~0u) t->euid = e;
	if (s != ~0u) t->suid = s;
	return 0;
}
long sys_setresgid(u32 r, u32 e, u32 s)
{
	struct task *t = current;
#define OKGID(x) ((x) == ~0u || !t->euid || (x) == t->gid || (x) == t->egid || (x) == t->sgid)
	if (!OKGID(r) || !OKGID(e) || !OKGID(s)) return -EPERM;
	if (r != ~0u) t->gid = r;
	if (e != ~0u) t->egid = e;
	if (s != ~0u) t->sgid = s;
	return 0;
}
long sys_setuid(u32 u) { return current->euid ? sys_setresuid(~0u, u, ~0u) : sys_setresuid(u, u, u); }
long sys_setgid(u32 g) { return current->euid ? sys_setresgid(~0u, g, ~0u) : sys_setresgid(g, g, g); }
long sys_setreuid(u32 r, u32 e) { return sys_setresuid(r, e, e); }
long sys_setregid(u32 r, u32 e) { return sys_setresgid(r, e, e); }
long sys_getresuid(u32 *r, u32 *e, u32 *s) { return put_user(current->uid, r) || put_user(current->euid, e) || put_user(current->suid, s) ? -EFAULT : 0; }
long sys_getresgid(u32 *r, u32 *e, u32 *s) { return put_user(current->gid, r) || put_user(current->egid, e) || put_user(current->sgid, s) ? -EFAULT : 0; }
bool in_group(u32 gid)
{
	if (gid == current->egid) return true;
	for (int i = 0; i < current->ngroups; i++) if (current->groups[i] == gid) return true;
	return false;
}
long sys_getgroups(int n, u32 *l)
{
	struct task *t = current;
	if (n < 0 || (n && n < t->ngroups)) return -EINVAL;
	return n && copy_to_user(l, t->groups, t->ngroups * 4) ? -EFAULT : t->ngroups;
}
long sys_setgroups(int n, u32 *l)
{
	u32 g[MAX_GROUPS];
	if (current->euid) return -EPERM;
	if (n < 0 || n > MAX_GROUPS) return -EINVAL;
	if (copy_from_user(g, l, n * 4)) return -EFAULT;
	memcpy(current->groups, g, n * 4); current->ngroups = n;
	return 0;
}

long sys_uname(char *u)
{
	char b[6][65]; memset(b, 0, sizeof(b));
	strlcpy(b[0], KERNEL_NAME, 65); strlcpy(b[1], utsname_node, 65); strlcpy(b[2], KERNEL_RELEASE, 65);
	strlcpy(b[3], KERNEL_VERSION, 65); strlcpy(b[4], "aarch64", 65); strlcpy(b[5], utsname_domain, 65);
	return copy_to_user(u, b, sizeof(b));
}
static long setname(char *dst, const char *u, size_t n)
{
	char b[65] = { 0 };
	if (current->euid) return -EPERM;
	if (n > 64) return -EINVAL;
	if (copy_from_user(b, u, n)) return -EFAULT;
	memcpy(dst, b, 65); return 0;
}
long sys_sethostname(const char *u, size_t n) { return setname(utsname_node, u, n); }
long sys_setdomainname(const char *u, size_t n) { return setname(utsname_domain, u, n); }

static int clock_read(int id, u64 *ns)
{
	switch (id) {
	case CLOCK_REALTIME: case CLOCK_REALTIME_COARSE: *ns = realtime_ns(); return 0;
	case CLOCK_MONOTONIC: case CLOCK_MONOTONIC_RAW: case CLOCK_MONOTONIC_COARSE: case CLOCK_BOOTTIME: *ns = ktime_ns(); return 0;
	case CLOCK_PROCESS_CPUTIME_ID: account_kernel(); *ns = process_utime(current->proc) + process_stime(current->proc); return 0;
	case CLOCK_THREAD_CPUTIME_ID: account_kernel(); *ns = current->utime + current->stime; return 0;
	default: return -EINVAL;
	}
}
static struct timespec to_ts(u64 ns) { return (struct timespec){ ns / NSEC_PER_SEC, ns % NSEC_PER_SEC }; }
static int ts_ns(const struct timespec *u, u64 *ns)
{
	struct timespec t;
	if (copy_from_user(&t, u, sizeof(t))) return -EFAULT;
	if (t.tv_sec < 0 || (u64)t.tv_nsec >= NSEC_PER_SEC) return -EINVAL;
	*ns = (u64)t.tv_sec > 9000000000UL ? 9000000000UL * NSEC_PER_SEC : t.tv_sec * NSEC_PER_SEC + t.tv_nsec;
	return 0;
}
long sys_clock_gettime(int id, struct timespec *u) { u64 ns; int e = clock_read(id, &ns); return e ? e : put_user(to_ts(ns), u); }
long sys_clock_getres(int id, struct timespec *u) { u64 ns; int e = clock_read(id, &ns); return e || !u ? e : put_user(to_ts(1), u); }
long sys_clock_settime(int id, const struct timespec *u)
{ u64 ns; int e; if (id != CLOCK_REALTIME) return -EINVAL; if (current->euid) return -EPERM; if ((e = ts_ns(u, &ns))) return e; set_realtime_ns(ns); return 0; }
long sys_gettimeofday(struct timeval *u, u32 *tz)
{
	u64 ns = realtime_ns(); struct timeval tv = { ns / NSEC_PER_SEC, ns % NSEC_PER_SEC / 1000 };
	if (u && copy_to_user(u, &tv, sizeof(tv))) return -EFAULT;
	return tz ? clear_user(tz, 8) : 0;
}
long sys_settimeofday(const struct timeval *u, void *tz)
{ struct timeval tv; if (current->euid) return -EPERM; if (!u) return 0; if (get_user(tv, u)) return -EFAULT; set_realtime_ns(tv.tv_sec * NSEC_PER_SEC + tv.tv_usec * 1000); return 0; }
static long nap(u64 dl, void *rem, bool abs)
{
	while (ktime_ns() < dl) {
		if (signal_pending()) {
			if (abs) return -ERESTARTNOHAND;
			u64 now = ktime_ns(); struct timespec left = to_ts(dl > now ? dl - now : 0);
			if (rem && copy_to_user(rem, &left, sizeof(left))) return -EFAULT;
			current->restart_deadline = dl; current->restart_rem = rem; current->restart_futex = 0;
			return -ERESTART_RESTARTBLOCK;
		}
		sleep_until(dl);
	}
	return 0;
}
long sys_restart_syscall(void) { return current->restart_futex ? futex_restart() : nap(current->restart_deadline, current->restart_rem, false); }
long sys_clock_nanosleep(int id, int flags, const struct timespec *u, void *rem)
{
	u64 ns, now; int e;
	if (id == CLOCK_THREAD_CPUTIME_ID || (e = clock_read(id, &now))) return -EINVAL;
	if ((e = ts_ns(u, &ns))) return e;
	if (!(flags & TIMER_ABSTIME)) return nap(ktime_ns() + ns, rem, false);
	return ns <= now ? 0 : nap(ktime_ns() + (ns - now), NULL, true);
}
long sys_nanosleep(const struct timespec *u, void *rem) { return sys_clock_nanosleep(CLOCK_MONOTONIC, 0, u, rem); }
long sys_times(u64 *u)
{
	struct process *p = current->proc; account_kernel();
	u64 b[4] = { process_utime(p) / 10000000, process_stime(p) / 10000000, p->cutime / 10000000, p->cstime / 10000000 };
	return u && copy_to_user(u, b, sizeof(b)) ? -EFAULT : (long)(ktime_ns() / 10000000);
}
static struct timeval to_tv(u64 ns) { return (struct timeval){ ns / NSEC_PER_SEC, ns % NSEC_PER_SEC / 1000 }; }
long sys_getitimer(int which, struct itimerval *u)
{
	struct process *p = current->proc; if (which) return -EINVAL;
	u64 now = ktime_ns();
	struct itimerval v = { to_tv(p->itimer_interval), to_tv(p->itimer.active && p->itimer.expires > now ? p->itimer.expires - now : 0) };
	return copy_to_user(u, &v, sizeof(v));
}
long sys_setitimer(int which, const struct itimerval *un, struct itimerval *uo)
{
	struct process *p = current->proc; struct itimerval v; memset(&v, 0, sizeof(v));
	if (which) return -EINVAL;
	if (un && get_user(v, un)) return -EFAULT;
	if (v.it_value.tv_sec < 0 || v.it_interval.tv_sec < 0 || (u64)v.it_value.tv_usec >= 1000000 || (u64)v.it_interval.tv_usec >= 1000000) return -EINVAL;
	if (v.it_value.tv_sec > 1L << 32) v.it_value.tv_sec = 1L << 32;
	if (v.it_interval.tv_sec > 1L << 32) v.it_interval.tv_sec = 1L << 32;
	if (uo && sys_getitimer(0, uo)) return -EFAULT;
	timer_cancel(&p->itimer);
	p->itimer_interval = v.it_interval.tv_sec * NSEC_PER_SEC + v.it_interval.tv_usec * 1000;
	u64 ns = v.it_value.tv_sec * NSEC_PER_SEC + v.it_value.tv_usec * 1000;
	if (ns) timer_mod(&p->itimer, ktime_ns() + ns);
	return 0;
}
void load_average(u64 out[3])	/* uproszczone: liczba gotowych programów, w formacie *65536 */
{
	struct task *t; u64 n = 0;
	list_for_each(t, &all_tasks, all) if (t->state == TASK_RUNNING) n++;
	out[0] = out[1] = out[2] = n << 16;
}
long sys_sysinfo(void *u)
{
	struct { s64 up; u64 load[3], total, free, shared, buffer, tswap, fswap; u16 procs, pad; u32 pad2; u64 thigh, fhigh; u32 unit, pad3; } s;
	memset(&s, 0, sizeof(s));
	s.up = ktime_ns() / NSEC_PER_SEC; load_average(s.load);
	s.total = usable_pages << PAGE_SHIFT; s.free = free_pages_count << PAGE_SHIFT; s.procs = nr_tasks; s.unit = 1;
	return copy_to_user(u, &s, sizeof(s));
}
long sys_prlimit64(s32 pid, u32 res, const struct rlimit *un, struct rlimit *uo)
{
	struct process *p = pid ? find_process(pid) : current->proc; struct rlimit n;
	if (!p) return -ESRCH;
	if (p != current->proc && current->euid) {
		struct task *l = p->leader, *c = current;
		if (c->uid != l->uid || c->uid != l->euid || c->uid != l->suid || c->gid != l->gid || c->gid != l->egid || c->gid != l->sgid) return -EPERM;
	}
	if (res >= RLIM_NLIMITS) return -EINVAL;
	if (un && get_user(n, un)) return -EFAULT;
	if (uo && put_user(p->rlim[res], uo)) return -EFAULT;
	if (un) {
		if (n.rlim_cur > n.rlim_max) return -EINVAL;
		if (n.rlim_max > p->rlim[res].rlim_max && current->euid) return -EPERM;
		p->rlim[res] = n;
	}
	return 0;
}
long sys_getrlimit(u32 r, struct rlimit *u) { return sys_prlimit64(0, r, NULL, u); }
long sys_setrlimit(u32 r, const struct rlimit *u) { return sys_prlimit64(0, r, u, NULL); }
long sys_sched_yield(void) { current->slice = 0; current->need_resched = true; return 0; }
long sys_sched_getaffinity(s32 pid, size_t len, u64 *u) { if (len < 8) return -EINVAL; return put_user(1UL, u) ? -EFAULT : 8; }
long sys_sched_setaffinity(void) { return 0; }
long sys_sched_getscheduler(void) { return 0; }
long sys_sched_getparam(s32 pid, u32 *u) { return put_user(0u, u); }
long sys_sched_setscheduler(void) { return 0; }
/* which: 0 = jeden wątek, 1 = grupa procesów, 2 = wszystko, co należy do użytkownika */
static bool prio_match(struct task *t, int which, s32 who)
{ return which == 0 ? t == (who ? find_task(who) : current) : which == 1 ? t->proc->pgid == (who ? who : current->proc->pgid) : t->uid == (who ? (u32)who : current->uid); }
long sys_getpriority(int which, s32 who)
{
	struct task *t; long r = -ESRCH;
	if (which < 0 || which > 2) return -EINVAL;
	list_for_each(t, &all_tasks, all) if (t->mm && prio_match(t, which, who) && 20 - t->nice > r) r = 20 - t->nice;
	return r;
}
long sys_setpriority(int which, s32 who, int nice)
{
	struct task *t; long r = -ESRCH;
	if (which < 0 || which > 2) return -EINVAL;
	nice = nice < -20 ? -20 : nice > 19 ? 19 : nice;
	list_for_each(t, &all_tasks, all) {
		if (!t->mm || !prio_match(t, which, who)) continue;
		if (current->euid && current->euid != t->uid && current->euid != t->euid) r = -EPERM;
		else if (nice < t->nice && current->euid) r = -EACCES;
		else { t->nice = nice; if (r == -ESRCH) r = 0; }
	}
	return r;
}
long sys_getrandom(void *u, size_t n, u32 fl)
{
	u8 b[256]; size_t o = 0;
	while (o < n) { size_t l = min(n - o, sizeof(b)); get_random_bytes(b, l); if (copy_to_user((char *)u + o, b, l)) return -EFAULT; o += l; }
	return n;
}
long sys_getcpu(u32 *c, u32 *n) { return (c && put_user(0u, c)) || (n && put_user(0u, n)) ? -EFAULT : 0; }
long sys_set_tid_address(u64 a) { current->clear_child_tid = a; return current->tid; }
long sys_personality(u32 p) { return 0; }
long sys_membarrier(int cmd) { return cmd == 0 ? 0 : -EINVAL; }
long sys_prctl(int op, u64 a, u64 b, u64 c, u64 d)
{
	char nm[16];
	switch (op) {
	case 15: if (strncpy_from_user(nm, (char *)a, 16) == -EFAULT) return -EFAULT; nm[15] = 0; strlcpy(current->comm, nm, 16); return 0;
	case 16: memset(nm, 0, 16); strlcpy(nm, current->comm, 16); return copy_to_user((void *)a, nm, 16);
	case 1: if (a > NSIG) return -EINVAL; current->proc->pdeathsig = a; return 0;
	case 2: return put_user((u32)current->proc->pdeathsig, (u32 *)a);
	case 4: case 38: case 36: return 0;
	case 3: return 1;
	default: return -EINVAL;
	}
}
long sys_capget(u32 *h, u32 *d)
{ u32 v; if (get_user(v, h)) return -EFAULT; if (v != 0x20080522) { v = 0x20080522; put_user(v, h); return d ? -EINVAL : 0; } if (!d) return 0; u32 c[6]; memset(c, 0, 24); if (!current->euid) { c[0] = c[1] = ~0u; c[3] = c[4] = 0x1ff; } return copy_to_user(d, c, 24); }
long sys_capset(void) { return current->euid ? -EPERM : 0; }
long sys_syslog(int type, char *u, int len)
{
	extern bool console_quiet;
	if (type == 10) return klog_size();
	if (type == 6 || type == 7 || type == 8) { if (current->euid) return -EPERM; console_quiet = type == 6; return 0; }
	if (type != 2 && type != 3 && type != 4) return type == 0 || type == 1 || type == 5 ? 0 : -EINVAL;
	size_t n = min((size_t)(len < 0 ? 0 : len), klog_size()), o = 0; char b[256];
	while (o < n) { size_t l = min(n - o, sizeof(b)); klog_read(b, l, n - o); if (copy_to_user(u + o, b, l)) return -EFAULT; o += l; }
	return n;
}
long sys_reboot(u32 m1, u32 m2, u32 cmd, void *arg)
{
	if (current->euid) return -EPERM;
	if (m1 != 0xfee1dead) return -EINVAL;
	if (cmd == 0x4321fedc || cmd == 0xcdef0123 || cmd == 0x01234567 || cmd == 0xa1b2c3d4) disk_shutdown();	/* po tym nie ma powrotu */
	switch (cmd) {
	case 0x4321fedc: case 0xcdef0123: printk("Wyłączam komputer.\n"); machine_power_off();
	case 0x01234567: case 0xa1b2c3d4: printk("Uruchamiam ponownie.\n"); machine_restart();
	case 0: case 0x89abcdef: return 0;
	default: return -EINVAL;
	}
}
