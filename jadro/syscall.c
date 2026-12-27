/* Kicia - wejście z programu do jądra: wywołania systemowe i błędy programów. */
#include "fs.h"
typedef long (*syscall_fn)(u64, u64, u64, u64, u64, u64);
/* Słabe symbole: brakująca funkcja ma adres 0 i program dostaje -ENOSYS. */
#define SC(nr, fn) extern long fn() __weak;
#include "syscalls.def"
#undef SC
#define SC(nr, fn) [nr] = (syscall_fn)fn,
#define NR_SYSCALLS 460
static const syscall_fn table[NR_SYSCALLS] = {
#include "syscalls.def"
};
static u8 warned[NR_SYSCALLS];
/* Wywołania zmieniające pliki: gdy dysk nie nadąża, czekają na początku, zanim cokolwiek zaczną. */
static const bool changes_files[NR_SYSCALLS] = { [33 ... 38] = 1, [45 ... 47] = 1, [52 ... 56] = 1, [64] = 1, [66] = 1, [68] = 1, [70 ... 71] = 1, [88] = 1, [276] = 1, [437] = 1 };
u64 nr_syscalls_done;

static void user_fault(struct pt_regs *r, u64 far, int what)
{
	disk_relax();
	int e = far >= USER_TOP ? -EFAULT : handle_fault(current->mm, far, what);
	switch (e) {
	case 0: return;
	case -ENOMEM: if (!disk_shrink(true)) oom_kill(); return;
	case -EACCES: force_signal(SIGSEGV, SEGV_ACCERR, far); return;
	case -ENOSPC: if (disk_settle(find_vma(current->mm, far)->file->inode)) return;	/* miejsce zwolni się po zapisie */
		__attribute__((fallthrough));
	case -EIO: force_signal(SIGBUS, BUS_ADRERR, far); return;
	default: force_signal(SIGSEGV, SEGV_MAPERR, far);
	}
}
void user_sync(struct pt_regs *r, u64 esr, u64 far)
{
	account_user();
	far = (u64)((s64)(far << 8) >> 8);	/* górny bajt adresu to znacznik programu */
	u32 ec = esr >> 26 & 63, fsc = esr & 63;
	switch (ec) {
	case 0x15: {
		u64 nr = r->regs[8];
		r->syscallno = nr & 0x7fffffff;
		nr_syscalls_done++;
		long ret = -ENOSYS;
		disk_relax();
		if (nr < NR_SYSCALLS && changes_files[nr]) disk_throttle();
		if (nr < NR_SYSCALLS && table[nr]) ret = table[nr](r->regs[0], r->regs[1], r->regs[2], r->regs[3], r->regs[4], r->regs[5]);
		else if (nr >= NR_SYSCALLS || !warned[nr]) {
			char v[4];
			if (nr < NR_SYSCALLS) warned[nr] = 1;
			if (cmdline_get("strace", v, sizeof(v))) printk("%s[%d]: brak wywołania %lu\n", current->comm, current->tid, nr);
		}
		if (r->syscallno >= 0) r->regs[0] = ret;	/* exec i sigreturn ustawiają rejestry same */
		return; }
	case 0x24:
		if (fsc == 0x21) { force_signal(SIGBUS, 1, far); return; }
		user_fault(r, far, (esr & 0x40) && !(esr & 0x100) ? FAULT_WRITE : 0); return;
	case 0x20: user_fault(r, far, FAULT_EXEC); return;
	case 0x3c: force_signal(SIGTRAP, TRAP_BRKPT, r->pc); return;
	case 0x22: case 0x26: force_signal(SIGBUS, 1, r->pc); return;
	case 0x2c: force_signal(SIGFPE, 0, r->pc); return;
	default: force_signal(SIGILL, ILL_ILLOPC, r->pc);
	}
}
void user_irq(void) { account_user(); irq_dispatch(); }
void user_bad(struct pt_regs *r) { account_user(); force_signal(SIGILL, ILL_ILLOPC, r->pc); }
void exit_to_user(struct pt_regs *r)
{
	for (;;) {
		if (current->need_resched) schedule();
		if (signal_pending() || r->syscallno >= 0) { do_signal(r); if (current->need_resched || signal_pending()) continue; }
		break;
	}
	account_kernel();
}
