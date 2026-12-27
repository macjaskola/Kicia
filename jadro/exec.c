/* Kicia - uruchamianie programów w formacie ELF i skryptów "#!". */
#include "vfs.h"
struct ehdr { u8 ident[16]; u16 type, machine; u32 version; u64 entry, phoff, shoff; u32 flags; u16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx; };
struct phdr { u32 type, flags; u64 offset, vaddr, paddr, filesz, memsz, align; };
#define PT_LOAD 1
#define PT_INTERP 3
#define MAX_ARG_BYTES (2UL << 20)	/* jak w Linuksie: 1/4 stosu */
u64 elf_hwcap, elf_hwcap2;

void hwcap_init(void)
{
	u64 i = read_sysreg(id_aa64isar0_el1);
	elf_hwcap = 3;						/* FP, ASIMD */
	if ((i >> 4 & 15) >= 1) elf_hwcap |= 1 << 3;		/* AES */
	if ((i >> 4 & 15) >= 2) elf_hwcap |= 1 << 4;		/* PMULL */
	if (i >> 8 & 15) elf_hwcap |= 1 << 5;			/* SHA1 */
	if (i >> 12 & 15) elf_hwcap |= 1 << 6;			/* SHA2 */
	if (i >> 16 & 15) elf_hwcap |= 1 << 7;			/* CRC32 */
	if ((i >> 20 & 15) >= 2) elf_hwcap |= 1 << 8;		/* ATOMICS */
}
static int elf_check(struct ehdr *h)
{
	if (memcmp(h->ident, "\177ELF\2\1", 6) || h->machine != 183 || (h->type != 2 && h->type != 3)) return -ENOEXEC;
	if (h->phentsize != sizeof(struct phdr) || !h->phnum || h->phnum > 64) return -ENOEXEC;
	return 0;
}
/* Mapuje segmenty pliku. Dla ET_DYN base wybiera jądro (base=0 oznacza: znajdź miejsce). */
static int elf_map(struct mm *mm, struct file *f, struct ehdr *h, struct phdr *ph, u64 want, u64 *bias, u64 *end)
{
	u64 lo = ~0UL, hi = 0;
	for (int i = 0; i < h->phnum; i++) if (ph[i].type == PT_LOAD) {
		if (ph[i].filesz > ph[i].memsz || ph[i].vaddr + ph[i].memsz < ph[i].vaddr || ph[i].vaddr + ph[i].memsz > MMAP_TOP) return -ENOEXEC;
		if ((ph[i].vaddr ^ ph[i].offset) & ~PAGE_MASK) return -ENOEXEC;
		lo = min(lo, ph[i].vaddr & PAGE_MASK); hi = max(hi, PAGE_ALIGN_UP(ph[i].vaddr + ph[i].memsz));
	}
	if (!hi) return -ENOEXEC;
	*bias = 0;
	if (h->type == 3) {
		long a = do_mmap(mm, want, hi - lo, 0, MAP_PRIVATE | MAP_ANONYMOUS, NULL, 0);
		if (a < 0) return a;
		do_munmap(mm, a, hi - lo);
		*bias = a - lo;
	}
	for (int i = 0; i < h->phnum; i++) if (ph[i].type == PT_LOAD && ph[i].memsz) {
		u32 prot = ((ph[i].flags & 4) ? PROT_READ : 0) | ((ph[i].flags & 2) ? PROT_WRITE : 0) | ((ph[i].flags & 1) ? PROT_EXEC : 0);
		u64 va = ph[i].vaddr + *bias, s = va & PAGE_MASK, fe = va + ph[i].filesz, me = va + ph[i].memsz;
		long r;
		if (ph[i].filesz) {
			r = do_mmap(mm, s, fe - s, prot, MAP_PRIVATE | MAP_FIXED, f, ph[i].offset >> PAGE_SHIFT);
			if (r < 0) return r;
		} else fe = s;
		if (PAGE_ALIGN_UP(me) > PAGE_ALIGN_UP(fe)) {
			r = do_mmap(mm, PAGE_ALIGN_UP(fe), PAGE_ALIGN_UP(me) - PAGE_ALIGN_UP(fe), prot, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, NULL, 0);
			if (r < 0) return r;
		}
		if (me > fe && (fe & ~PAGE_MASK) && (prot & PROT_WRITE))	/* reszta ostatniej strony ma być zerem */
			if (clear_user((void *)fe, min(me, PAGE_ALIGN_UP(fe)) - fe)) return -EFAULT;
	}
	*end = hi + *bias;
	return 0;
}
static struct phdr *read_phdrs(struct file *f, struct ehdr *h)
{
	size_t n = h->phnum * sizeof(struct phdr);
	struct phdr *p = kmalloc(n);
	if (p && kernel_read(f, p, n, h->phoff) != (ssize_t)n) { kfree(p); return NULL; }
	return p;
}

int do_execve(const char *path, char **argv, char **envp)
{
	struct task *t = current; struct file *f = NULL, *interp = NULL;
	struct phdr *ph = NULL, *iph = NULL; struct ehdr h, ih;
	char *hdr = kzalloc(260), *cur = kstrdup(path); int err, depth = 0;
	char *sargs[12]; int ns = 0;		/* argumenty dodane przez skrypty */
	const char *exec_name = cur;
	int skip0 = 0;
	if (!hdr || !cur) { err = -ENOMEM; goto out; }
again:
	f = file_open(cur, O_RDONLY, 0);
	if (IS_ERR(f)) { err = PTR_ERR(f); f = NULL; goto out; }
	if ((err = file_check_exec(f))) goto out;
	memset(hdr, 0, 260);
	ssize_t n = kernel_read(f, hdr, 256, 0);
	if (n < 0) { err = n; goto out; }
	if (n > 2 && hdr[0] == '#' && hdr[1] == '!') {
		if (++depth > 4) { err = -ELOOP; goto out; }
		char *e = strchr(hdr, '\n'); if (e) *e = 0;
		char *p = hdr + 2; while (*p == ' ' || *p == '\t') p++;
		char *arg = p; while (*arg && *arg != ' ' && *arg != '\t') arg++;
		if (*arg) { *arg++ = 0; while (*arg == ' ' || *arg == '\t') arg++; }
		for (char *q = arg + strlen(arg); q > arg && (q[-1] == ' ' || q[-1] == '\t' || q[-1] == '\r');) *--q = 0;
		if (!*p) { err = -ENOEXEC; goto out; }
		/* interpreter [argument] skrypt reszta... (zapisujemy od końca) */
		if (!skip0) skip0 = 1;
		else ns--, kfree(sargs[ns]);		/* interpreter poprzedniego poziomu staje się skryptem */
		sargs[ns++] = kstrdup(cur);
		if (*arg) sargs[ns++] = kstrdup(arg);
		sargs[ns++] = kstrdup(p);
		for (int i = 0; i < ns; i++) if (!sargs[i]) { err = -ENOMEM; goto out; }
		char *nc = kstrdup(p); if (!nc) { err = -ENOMEM; goto out; }
		kfree(cur); cur = nc; exec_name = cur;
		fput(f); f = NULL;
		goto again;
	}
	memcpy(&h, hdr, sizeof(h));
	if (n < (ssize_t)sizeof(h) || (err = elf_check(&h))) { err = -ENOEXEC; goto out; }
	if (!(ph = read_phdrs(f, &h))) { err = -ENOEXEC; goto out; }
	for (int i = 0; i < h.phnum; i++) if (ph[i].type == PT_INTERP) {
		char ip[256];
		if (ph[i].filesz >= sizeof(ip) || kernel_read(f, ip, ph[i].filesz, ph[i].offset) != (ssize_t)ph[i].filesz) { err = -ENOEXEC; goto out; }
		ip[ph[i].filesz] = 0;
		interp = file_open(ip, O_RDONLY, 0);
		if (IS_ERR(interp)) { err = PTR_ERR(interp); interp = NULL; goto out; }
		if ((err = file_check_exec(interp))) goto out;
		if (kernel_read(interp, &ih, sizeof(ih), 0) != sizeof(ih) || elf_check(&ih) || !(iph = read_phdrs(interp, &ih))) { err = -ENOEXEC; goto out; }
		break;
	}
	/* programy z bitem setuid/setgid działają z prawami właściciela pliku */
	u32 euid = t->euid, egid = t->egid;
	if (!(f->dentry && (f->dentry->mnt->flags & MS_NOSUID))) {
		if (f->inode->mode & S_ISUID) euid = f->inode->uid;
		if ((f->inode->mode & (S_ISGID | 010)) == (S_ISGID | 010)) egid = f->inode->gid;
	}
	size_t bytes = strlen(exec_name) + 1; int argc = 0, envc = 0;
	for (int i = 0; i < ns; i++) { bytes += strlen(sargs[i]) + 1; argc++; }
	for (char **a = argv + (skip0 && argv[0] ? 1 : 0); *a; a++) { bytes += strlen(*a) + 1; argc++; }
	for (char **e = envp; *e; e++) { bytes += strlen(*e) + 1; envc++; }
	if (bytes > MAX_ARG_BYTES) { err = -E2BIG; goto out; }

	struct mm *mm = mm_alloc(), *old = t->mm;
	if (!mm) { err = -ENOMEM; goto out; }
	t->mm = mm;		/* od teraz copy_to_user pisze do nowego programu */
	u64 bias, end, ibias = 0, iend, entry;
	if ((err = elf_map(mm, f, &h, ph, 0x5550000000UL, &bias, &end))) goto undo;
	entry = h.entry + bias;
	if (interp) { if ((err = elf_map(mm, interp, &ih, iph, 0, &ibias, &iend))) goto undo; entry = ih.entry + ibias; }
	mm->brk_start = mm->brk = PAGE_ALIGN_UP(end);
	/* 0x4000 (MAP_NORESERVE): stos może mieć 8 MB, ale zwykle zajmuje kilka stron. Bez tego komputer z 12 MB nie uruchomiłby niczego. */
	long sr = do_mmap(mm, STACK_TOP - STACK_SIZE, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS | 0x4000, NULL, 0);
	if (sr < 0) { err = sr; goto undo; }
	find_vma(mm, STACK_TOP - 1)->name = "[stack]";
	if ((err = mm_map_sigpage(mm))) goto undo;

	/* Stos startowy: argc, argv, envp, auxv, a na samej górze napisy. */
	u8 rnd[16]; get_random_bytes(rnd, 16);
	u64 sp = STACK_TOP - 16, u_exec, u_rnd, u_plat;
	err = -EFAULT;
#define PUSH(src, len) ({ sp -= (len); if (copy_to_user((void *)sp, (src), (len))) goto undo; sp; })
	u_exec = PUSH(exec_name, strlen(exec_name) + 1);
	u_plat = PUSH("aarch64", 8);
	u_rnd = PUSH(rnd, 16);
	int nptr = argc + envc + 3; u64 *v = kmalloc((nptr + 40) * 8);
	if (!v) { err = -ENOMEM; goto undo; }
	u64 str = sp - bytes - 16; sp = str; int k = 0;
	v[k++] = argc; mm->arg_start = str;
#define STR(s) do { size_t _l = strlen(s) + 1; if (copy_to_user((void *)str, (s), _l)) { kfree(v); goto undo; } v[k++] = str; str += _l; } while (0)
	for (int i = ns - 1; i >= 0; i--) STR(sargs[i]);
	for (char **a = argv + (skip0 && argv[0] ? 1 : 0); *a; a++) STR(*a);
	v[k++] = 0; mm->arg_end = mm->env_start = str;
	for (char **e = envp; *e; e++) STR(*e);
	v[k++] = 0; mm->env_end = str;
	u64 phva = 0;
	for (int i = 0; i < h.phnum; i++) if (ph[i].type == PT_LOAD && h.phoff >= ph[i].offset && h.phoff < ph[i].offset + ph[i].filesz) phva = h.phoff - ph[i].offset + ph[i].vaddr + bias;
	u64 aux[][2] = { { AT_PHDR, phva }, { AT_PHENT, sizeof(struct phdr) }, { AT_PHNUM, h.phnum }, { AT_PAGESZ, PAGE_SIZE }, { AT_BASE, ibias },
		{ AT_FLAGS, 0 }, { AT_ENTRY, h.entry + bias }, { AT_UID, t->uid }, { AT_EUID, euid }, { AT_GID, t->gid }, { AT_EGID, egid },
		{ AT_SECURE, euid != t->uid || egid != t->gid }, { AT_HWCAP, elf_hwcap }, { AT_HWCAP2, elf_hwcap2 }, { AT_CLKTCK, 100 }, { AT_PLATFORM, u_plat }, { AT_RANDOM, u_rnd }, { AT_EXECFN, u_exec }, { 0, 0 } };
	memcpy(&v[k], aux, sizeof(aux)); k += sizeof(aux) / 8;
	sp = (sp - k * 8) & ~15UL;
	int ce = copy_to_user((void *)sp, v, k * 8);
	kfree(v);
	if (ce) goto undo;

	/* Udało się - od tego miejsca nie ma odwrotu. */
	struct task *o;
	list_for_each(o, &t->proc->threads, thread_node) if (o != t && o->state != TASK_ZOMBIE) { o->killed = true; if (o->state == TASK_STOPPED) o->state = TASK_INTERRUPTIBLE; wake_task(o); }
	while (t->proc->nr_threads > 1) schedule();	/* oddajemy procesor, aż pozostałe wątki się skończą */
	t->mm = old; exit_robust_list(); t->mm = mm;	/* lista blokad leży w pamięci starego programu i zna stary numer wątku */
	struct process *pr = t->proc; struct task *l = pr->leader; struct process *ch;
	if (l != t) {	/* exec z pobocznego wątku: przejmujemy numer i miejsce lidera, który już się skończył */
		t->tid = l->tid; t->start_time = l->start_time; pr->leader = t;
		list_for_each(ch, &pr->children, sibling) if (ch->parent == l) ch->parent = t;
		list_del(&l->all); list_del(&l->thread_node); nr_tasks--; pr->refs--; task_free(l);
	}
	pr->exit_signal = SIGCHLD;
	list_for_each(ch, &pr->children, sibling) if (ch->exit_signal) ch->exit_signal = SIGCHLD;	/* wybrane dla starego programu */
	if (euid != t->euid || egid != t->egid) pr->pdeathsig = 0;
	t->euid = t->suid = euid; t->egid = t->sgid = egid;
	mm->exe = get_file(f); mm->start_stack = sp;
	mm_switch(mm);
	if (old) mm_put(old);
	if (t->files->refs > 1) { struct files *nf = files_dup(t->files); if (nf) { files_put(t->files); t->files = nf; } }
	files_close_on_exec(t->files);
	flush_signal_handlers(t);
	const char *b = strrchr(exec_name, '/'); strlcpy(t->comm, b ? b + 1 : exec_name, sizeof(t->comm));
	if (ns) { b = strrchr(sargs[0], '/'); strlcpy(t->comm, b ? b + 1 : sargs[0], sizeof(t->comm)); }
	t->proc->did_exec = true; t->clear_child_tid = 0; t->robust_list = 0;
	if (t->vfork_waiter) { struct task *w = t->vfork_waiter; t->vfork_waiter = NULL; wake_task(w); }
	struct pt_regs *r = task_regs(t);
	memset(r, 0, sizeof(*r));
	r->pc = entry; r->sp = sp; r->syscallno = -1;
	timer_program();	/* pierwszy program: od teraz procesor ma tykać */
	memset(&t->fp, 0, sizeof(t->fp)); t->tpidr = 0;
	extern void fp_load(struct fp_state *); fp_load(&t->fp); write_sysreg(0, tpidr_el0);
	err = 0;
	goto out;
undo:
	t->mm = old; mm_switch(old); mm_put(mm);
out:
	if (f) fput(f);
	if (interp) fput(interp);
	for (int i = 0; i < ns; i++) kfree(sargs[i]);
	kfree(ph); kfree(iph); kfree(hdr); kfree(cur);
	return err;
}

static int copy_strings(char *const *uv, char ***out, size_t *total)
{
	int cap = 32, n = 0; char **v = kmalloc(cap * 8), *tmp = kmalloc(131072); int err = -ENOMEM;
	if (!v || !tmp) goto fail;
	for (;; n++) {
		u64 p = 0;
		if (uv && get_user(p, (u64 *)uv + n)) { err = -EFAULT; goto fail; }
		if (n == cap - 1) { char **nv = kmalloc(cap * 16); if (!nv) goto fail; memcpy(nv, v, n * 8); kfree(v); v = nv; cap *= 2; }
		if (!p) break;
		if (n >= 0x7ffff) { err = -E2BIG; goto fail; }
		long l = strncpy_from_user(tmp, (char *)p, 131072);
		if (l < 0) { err = l == -EFAULT ? -EFAULT : -E2BIG; goto fail; }
		if ((*total += l + 9) > MAX_ARG_BYTES) { err = -E2BIG; goto fail; }
		if (!(v[n] = kstrndup(tmp, l))) goto fail;
	}
	v[n] = NULL; kfree(tmp); *out = v;
	return 0;
fail:
	while (v && --n >= 0) kfree(v[n]);
	kfree(v); kfree(tmp);
	return err;
}
static void free_strings(char **v) { for (int i = 0; v[i]; i++) kfree(v[i]); kfree(v); }
long sys_execve(const char *upath, char *const *uargv, char *const *uenvp)
{
	char *path = kmalloc(4096), **av, **ev; size_t total = 0;
	if (!path) return -ENOMEM;
	long r = strncpy_from_user(path, upath, 4096);
	if (r < 0) goto o1;
	if (!r) { r = -ENOENT; goto o1; }
	if ((r = copy_strings(uargv, &av, &total))) goto o1;
	if (!av[0]) { if (!(av[0] = kstrdup(""))) { r = -ENOMEM; goto o2; } av[1] = NULL; }	/* program zawsze dostaje argv[0] */
	if ((r = copy_strings(uenvp, &ev, &total))) goto o2;
	r = do_execve(path, av, ev);
	free_strings(ev);
o2:	free_strings(av);
o1:	kfree(path);
	return r;
}
