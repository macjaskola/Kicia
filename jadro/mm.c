/* Kicia - tablice stron i przestrzenie adresowe programów.
 *
 * Program dostaje pamięć dopiero wtedy, gdy jej dotknie (handle_fault). Po fork()
 * rodzic i dziecko mają wspólne strony tylko do odczytu; kopia powstaje przy zapisie. */
#include "fs.h"

#define PTE_VALID 1UL
#define PTE_PAGE 3UL
#define PTE_NORMAL (1UL << 2)
#define PTE_USER (1UL << 6)
#define PTE_RO (1UL << 7)
#define PTE_SH (3UL << 8)
#define PTE_AF (1UL << 10)
#define PTE_NG (1UL << 11)
#define PTE_PXN (1UL << 53)
#define PTE_UXN (1UL << 54)
#define PTE_ADDR 0x0000fffffffff000UL

static u64 *empty_pgd;
struct page *sigpage;
extern char _image_start[], _text_end[], _rodata_end[], _image_end[], sigtramp_start[], sigtramp_end[];

static u64 *new_table(void)
{
	struct page *p = alloc_zeroed_page();
	return p ? page_address(p) : NULL;
}
/* Docelowa mapa jądra: kod tylko do odczytu, dane bez prawa wykonywania. */
void paging_init(void)
{
	u64 *pgd = new_table(), *l2 = new_table(), *l3 = new_table();
	u64 norm = PTE_NORMAL | PTE_SH | PTE_AF | PTE_UXN;
	pgd[0] = 1 | PTE_AF | PTE_PXN | PTE_UXN;			/* urządzenia */
	for (u64 g = 2; g < 4; g++) pgd[g] = (g << 30) | 1 | norm | PTE_PXN;
	pgd[1] = __pa(l2) | 3;
	u64 ks = __pa(_image_start) & ~((2UL << 20) - 1);
	for (u64 i = 0; i < 512; i++) {
		u64 pa = (1UL << 30) + (i << 21);
		l2[i] = pa == ks ? (__pa(l3) | 3) : (pa | 1 | norm | PTE_PXN);
	}
	BUG_ON(__pa(_rodata_end) > ks + (2UL << 20));
	for (u64 i = 0; i < 512; i++) {
		u64 pa = ks + (i << 12), va = (u64)__va(pa);
		u64 prot = va >= (u64)_image_start && va < (u64)_text_end ? PTE_RO : va >= (u64)_text_end && va < (u64)_rodata_end ? PTE_RO | PTE_PXN : PTE_PXN;
		l3[i] = pa | PTE_PAGE | norm | prot;
	}
	empty_pgd = new_table();
	dsb(ishst);
	write_sysreg(__pa(pgd), ttbr1_el1);
	write_sysreg(__pa(empty_pgd), ttbr0_el1);
	isb();
	__asm__ volatile("tlbi vmalle1; dsb nsh; isb; ic iallu; dsb nsh; isb");
	sigpage = alloc_zeroed_page();
	memcpy(page_address(sigpage), sigtramp_start, sigtramp_end - sigtramp_start);
}

static u64 *walk(u64 *pgd, u64 va, bool alloc)
{
	u64 *t = pgd;
	for (int sh = 30; sh > 12; sh -= 9) {
		u64 *e = &t[(va >> sh) & 511];
		if (!(*e & PTE_VALID)) {
			if (!alloc) return NULL;
			u64 *n = free_pages_count < user_page_reserve / 2 ? NULL : new_table();	/* jądro ma swoją rezerwę */
			if (!n) return NULL;
			dsb(ishst);		/* procesor nie może zobaczyć tablicy przed jej wyzerowaniem */
			*e = __pa(n) | 3;
		}
		t = __va(*e & PTE_ADDR);
	}
	return &t[(va >> 12) & 511];
}
static void flush_tlb_page(u64 va)
{
	__asm__ volatile("dsb ishst; tlbi vaae1, %0; dsb nsh; isb" : : "r"(va >> 12) : "memory");
}
static void flush_tlb_all(void) { __asm__ volatile("dsb ishst; tlbi vmalle1; dsb nsh; isb" ::: "memory"); }
static void sync_icache(void *a)
{
	u64 ctr = read_sysreg(ctr_el0), d = 4UL << ((ctr >> 16) & 15), i = 4UL << (ctr & 15);
	for (u64 p = (u64)a; p < (u64)a + PAGE_SIZE; p += d) __asm__ volatile("dc cvau, %0" : : "r"(p));
	dsb(ish);
	for (u64 p = (u64)a; p < (u64)a + PAGE_SIZE; p += i) __asm__ volatile("ic ivau, %0" : : "r"(p));
	dsb(ish); isb();
}
static void set_pte(u64 *pte, u64 va, struct page *p, u32 prot, bool writable)
{
	u64 v = page_to_pa(p) | PTE_PAGE | PTE_NORMAL | PTE_SH | PTE_AF | PTE_NG | PTE_PXN;
	if (prot & (PROT_READ | PROT_WRITE | PROT_EXEC)) v |= PTE_USER;
	if (!writable) v |= PTE_RO;
	if (!(prot & PROT_EXEC)) v |= PTE_UXN; else sync_icache(page_address(p));
	bool was = *pte & PTE_VALID;
	if (was) { *pte = 0; flush_tlb_page(va); }	/* wymagane przy podmianie strony */
	*pte = v;
	dsb(ishst); isb();
}

struct mm *mm_alloc(void)
{
	struct mm *mm = kzalloc(sizeof(*mm));
	if (!mm) return NULL;
	mm->refs = 1; list_init(&mm->vmas);
	mm->pgd = new_table();
	if (!mm->pgd) { kfree(mm); return NULL; }
	return mm;
}
void mm_switch(struct mm *mm)
{
	write_sysreg(__pa(mm ? mm->pgd : empty_pgd), ttbr0_el1);
	isb();
	__asm__ volatile("tlbi vmalle1; dsb nsh; isb" ::: "memory");
}
static void unmap_range(struct mm *mm, u64 start, u64 end)
{
	for (u64 a = start; a < end;) {
		u64 *t = mm->pgd, *e = &t[a >> 30];
		if (!(*e & 1)) { a = (a | ((1UL << 30) - 1)) + 1; continue; }
		t = __va(*e & PTE_ADDR); e = &t[(a >> 21) & 511];
		if (!(*e & 1)) { a = (a | ((1UL << 21) - 1)) + 1; continue; }
		t = __va(*e & PTE_ADDR); e = &t[(a >> 12) & 511];
		if (*e & 1) {
			struct page *p = pa_to_page(*e & PTE_ADDR);
			*e = 0; mm->rss--;
			if (p->refs == 1) flush_tlb_page(a);	/* zanim strona trafi do kogoś innego */
			put_page(p);
		}
		a += PAGE_SIZE;
	}
	flush_tlb_all();
}
/* Strony pliku, do których program pisał przez wspólne mmap. Zgłaszamy je i zamykamy do zapisu: następny zapis
 * znów da o sobie znać błędem strony. */
static void vma_dirty(struct mm *mm, struct vma *v, u64 start, u64 end, void (*fn)(struct page *))
{
	if (!v->file || !(v->flags & MAP_SHARED) || !v->file->ops->dirty) return;
	bool any = false;
	for (u64 a = start; a < end; a += PAGE_SIZE) {
		u64 *pte = walk(mm->pgd, a, false);
		if (!pte) { a = (a | ((1UL << 21) - 1)) + 1 - PAGE_SIZE; continue; }
		if (!(*pte & PTE_VALID) || (*pte & PTE_RO)) continue;
		if (!fn) fn = v->file->ops->dirty;
		fn(pa_to_page(*pte & PTE_ADDR)); *pte |= PTE_RO; any = true;
	}
	if (any) flush_tlb_all();
}
void mm_collect_dirty(void (*fn)(struct page *))
{
	struct task *t; struct vma *v;
	list_for_each(t, &all_tasks, all) if (t->mm) list_for_each(v, &t->mm->vmas, list) vma_dirty(t->mm, v, v->start, v->end, fn);
}
void mm_unmap_clean(bool (*cached)(struct page *))
{
	struct task *t; struct vma *v;
	list_for_each(t, &all_tasks, all) if (t->mm) list_for_each(v, &t->mm->vmas, list) {
		if (!v->file || !v->file->ops->dirty) continue;
		for (u64 a = v->start; a < v->end; a += PAGE_SIZE) {
			u64 *pte = walk(t->mm->pgd, a, false);
			if (!pte) { a = (a | ((1UL << 21) - 1)) + 1 - PAGE_SIZE; continue; }
			if (!(*pte & PTE_VALID) || !(*pte & PTE_RO) || !cached(pa_to_page(*pte & PTE_ADDR))) continue;
			struct page *p = pa_to_page(*pte & PTE_ADDR);
			*pte = 0; t->mm->rss--; put_page(p);
		}
	}
	flush_tlb_all();
}
static void free_tables(u64 *pgd)
{
	for (int i = 0; i < 512; i++) if (pgd[i] & 1) {
		u64 *l2 = __va(pgd[i] & PTE_ADDR);
		for (int j = 0; j < 512; j++) if (l2[j] & 1) put_page(pa_to_page(l2[j] & PTE_ADDR));
		put_page(virt_to_page(l2));
	}
	put_page(virt_to_page(pgd));
}
static void free_vma(struct vma *v) { list_del(&v->list); if (v->file) fput(v->file); kfree(v); }
void mm_put(struct mm *mm)
{
	if (!mm || --mm->refs) return;
	struct vma *v, *n;
	list_for_each_safe(v, n, &mm->vmas, list) { vma_dirty(mm, v, v->start, v->end, NULL); unmap_range(mm, v->start, v->end); free_vma(v); }
	if (mm->exe) fput(mm->exe);
	free_tables(mm->pgd);
	kfree(mm);
}
struct mm *mm_dup(struct mm *old)
{
	struct mm *mm = mm_alloc();
	if (!mm) return NULL;
	mm->brk_start = old->brk_start; mm->brk = old->brk;
	mm->arg_start = old->arg_start; mm->arg_end = old->arg_end;
	mm->env_start = old->env_start; mm->env_end = old->env_end; mm->start_stack = old->start_stack;
	if (old->exe) mm->exe = get_file(old->exe);
	struct vma *v;
	list_for_each(v, &old->vmas, list) {
		struct vma *n = kmalloc(sizeof(*n));
		if (!n) goto fail;
		*n = *v; if (n->file) get_file(n->file);
		list_add_tail(&n->list, &mm->vmas);
		for (u64 a = v->start; a < v->end;) {
			u64 *l2e = &old->pgd[a >> 30];
			if (!(*l2e & 1)) { a = (a | ((1UL << 30) - 1)) + 1; continue; }
			u64 *l3e = &((u64 *)__va(*l2e & PTE_ADDR))[(a >> 21) & 511];
			if (!(*l3e & 1)) { a = (a | ((1UL << 21) - 1)) + 1; continue; }
			u64 *pte = &((u64 *)__va(*l3e & PTE_ADDR))[(a >> 12) & 511];
			if (*pte & 1) {
				u64 *np = walk(mm->pgd, a, true);
				if (!np) goto fail;
				if (!(v->flags & MAP_SHARED)) *pte |= PTE_RO;
				*np = *pte;
				get_page(pa_to_page(*pte & PTE_ADDR)); mm->rss++;
			}
			a += PAGE_SIZE;
		}
	}
	flush_tlb_all();
	return mm;
fail:
	flush_tlb_all(); mm_put(mm); return NULL;
}

int mm_map_sigpage(struct mm *mm)
{
	struct vma *v = kzalloc(sizeof(*v));
	u64 *pte = walk(mm->pgd, SIGPAGE_ADDR, true);
	if (!v || !pte) { kfree(v); return -ENOMEM; }
	v->start = SIGPAGE_ADDR; v->end = SIGPAGE_ADDR + PAGE_SIZE;
	v->prot = PROT_READ | PROT_EXEC; v->flags = MAP_PRIVATE; v->name = "[sigpage]";
	list_add_tail(&v->list, &mm->vmas);
	get_page(sigpage); mm->rss++;
	set_pte(pte, SIGPAGE_ADDR, sigpage, v->prot, false);
	return 0;
}

/* Plik został skrócony: strony za nowym końcem znikają ze wszystkich programów, które go mapują,
 * a następne dotknięcie daje SIGBUS. */
void mm_file_truncated(struct inode *i, u64 size)
{
	struct task *t; struct vma *v; u64 first = PAGE_ALIGN_UP(size) >> PAGE_SHIFT;
	list_for_each(t, &all_tasks, all) {
		if (!t->mm) continue;
		list_for_each(v, &t->mm->vmas, list) {
			if (!v->file || v->file->inode != i || v->pgoff + ((v->end - v->start) >> PAGE_SHIFT) <= first) continue;
			unmap_range(t->mm, first > v->pgoff ? v->start + ((first - v->pgoff) << PAGE_SHIFT) : v->start, v->end);
		}
	}
}
/* Dziura w pliku dostała blok: kto miał zamiast niej stronę zer (ext_page: dirty bez właściciela), zobaczy teraz plik. */
void mm_hole_filled(struct inode *i, u64 idx)
{
	struct task *t; struct vma *v;
	list_for_each(t, &all_tasks, all) if (t->mm) list_for_each(v, &t->mm->vmas, list) {
		if (!v->file || v->file->inode != i || idx < v->pgoff || idx - v->pgoff >= (v->end - v->start) >> PAGE_SHIFT) continue;
		u64 a = v->start + ((idx - v->pgoff) << PAGE_SHIFT), *pte = walk(t->mm->pgd, a, false);
		struct page *p = pte && (*pte & PTE_VALID) ? pa_to_page(*pte & PTE_ADDR) : NULL;
		if (p && p->dirty && !p->freelist) unmap_range(t->mm, a, a + PAGE_SIZE);
	}
}
/* Ile stron zajmują same tablice; liczy się przy szukaniu winnego braku pamięci. */
u64 mm_table_pages(struct mm *mm)
{
	u64 n = 1;
	for (int i = 0; i < 512; i++) if (mm->pgd[i] & 1) {
		u64 *l2 = __va(mm->pgd[i] & PTE_ADDR);
		n++; for (int j = 0; j < 512; j++) n += l2[j] & 1;
	}
	return n;
}
struct vma *find_vma(struct mm *mm, u64 addr)
{
	struct vma *v;
	list_for_each(v, &mm->vmas, list) {
		if (addr < v->start) return NULL;
		if (addr < v->end) return v;
	}
	return NULL;
}
u64 mm_total_pages(struct mm *mm)
{
	u64 n = 0; struct vma *v;
	list_for_each(v, &mm->vmas, list) n += (v->end - v->start) >> PAGE_SHIFT;
	return n;
}

int handle_fault(struct mm *mm, u64 addr, int what)
{
	addr &= PAGE_MASK;
	struct vma *v = find_vma(mm, addr);
	if (!v) return -EFAULT;
	bool write = what & FAULT_WRITE, shared = v->flags & MAP_SHARED;
	if (write ? !(v->prot & PROT_WRITE) : (what & FAULT_EXEC) ? !(v->prot & PROT_EXEC) : !(v->prot & (PROT_READ | PROT_WRITE | PROT_EXEC)))
		return -EACCES;
	u64 *pte = walk(mm->pgd, addr, true);
	if (!pte) return -ENOMEM;
	if (*pte & PTE_VALID) {
		struct page *old = pa_to_page(*pte & PTE_ADDR);
		if (!write || !(*pte & PTE_RO)) { set_pte(pte, addr, old, v->prot, !(*pte & PTE_RO)); return 0; }
		if (shared || old->refs == 1) { if (!shared) old->dirty = 0; set_pte(pte, addr, old, v->prot, true); return 0; }
		struct page *p = alloc_user_page();
		if (!p) return -ENOMEM;
		memcpy(page_address(p), page_address(old), PAGE_SIZE);
		set_pte(pte, addr, p, v->prot, true);
		put_page(old);
		return 0;
	}
	struct page *p;
	bool writable = v->prot & PROT_WRITE;
	if (v->file) {
		if (!v->file->ops->get_page) return -EIO;
		p = v->file->ops->get_page(v->file, v->pgoff + ((addr - v->start) >> PAGE_SHIFT));
		if (IS_ERR(p)) return PTR_ERR(p) == -ENOMEM || PTR_ERR(p) == -ENOSPC ? PTR_ERR(p) : -EIO;
		if (!shared && write) {
			struct page *c = alloc_user_page();
			if (!c) { put_page(p); return -ENOMEM; }
			memcpy(page_address(c), page_address(p), PAGE_SIZE);
			put_page(p); p = c;
		} else if (!shared || (!write && v->file->ops->dirty)) writable = false;	/* pierwszy zapis ma dać o sobie znać */
	} else {
		p = alloc_user_page();
		if (!p) return -ENOMEM;
		memset(page_address(p), 0, PAGE_SIZE);
	}
	set_pte(pte, addr, p, v->prot, writable);
	mm->rss++;
	return 0;
}

/* ---- mmap i spółka ---- */
static struct vma *split_vma(struct vma *v, u64 at)	/* zwraca górną część */
{
	struct vma *n = kmalloc(sizeof(*n));
	if (!n) return NULL;
	*n = *v; n->start = at; if (n->file) { n->pgoff += (at - v->start) >> PAGE_SHIFT; get_file(n->file); }
	v->end = at;
	list_add(&n->list, &v->list);
	return n;
}
/* Przecina obszary tak, żeby granice wypadały dokładnie na start i end. */
static int split_at(struct mm *mm, u64 start, u64 end)
{
	struct vma *v = find_vma(mm, start);
	if (v && v->start < start && !split_vma(v, start)) return -ENOMEM;
	v = find_vma(mm, end);
	if (v && v->start < end && !split_vma(v, end)) return -ENOMEM;
	return 0;
}
static bool mergeable(struct vma *a, struct vma *b)
{
	return a->end == b->start && !a->file && !b->file && a->prot == b->prot && a->flags == b->flags && a->name == b->name;
}
static void try_merge(struct mm *mm, struct vma *v)
{
	if (v->list.next != &mm->vmas) {
		struct vma *n = list_entry(v->list.next, struct vma, list);
		if (mergeable(v, n)) { v->end = n->end; free_vma(n); }
	}
	if (v->list.prev != &mm->vmas) {
		struct vma *p = list_entry(v->list.prev, struct vma, list);
		if (mergeable(p, v)) { p->end = v->end; free_vma(v); }
	}
}
int do_munmap(struct mm *mm, u64 addr, u64 len)
{
	if ((addr & ~PAGE_MASK) || !len || addr >= USER_TOP || len > USER_TOP - addr) return -EINVAL;
	u64 end = addr + PAGE_ALIGN_UP(len);
	int r = split_at(mm, addr, end);
	if (r) return r;
	struct vma *v, *n;
	list_for_each_safe(v, n, &mm->vmas, list) {
		if (v->start >= end) break;
		if (v->start >= addr) { vma_dirty(mm, v, v->start, v->end, NULL); unmap_range(mm, v->start, v->end); free_vma(v); }
	}
	return 0;
}
static u64 find_gap(struct mm *mm, u64 len)
{
	u64 top = MMAP_TOP;	/* szukamy od góry w dół */
	struct vma *v;
	for (struct list_head *l = mm->vmas.prev; l != &mm->vmas; l = l->prev) {
		v = list_entry(l, struct vma, list);
		if (v->end <= top) { if (top - v->end >= len) return top - len; }
		if (v->start < top) top = v->start;
	}
	return top >= len + TASK_MIN_ADDR ? top - len : 0;
}
static bool range_free(struct mm *mm, u64 a, u64 len)
{
	struct vma *v;
	list_for_each(v, &mm->vmas, list) { if (v->start >= a + len) break; if (v->end > a) return false; }
	return true;
}
long do_mmap(struct mm *mm, u64 addr, u64 len, u32 prot, u32 flags, struct file *f, u64 pgoff)
{
	if (!len) return -EINVAL;
	if (len > MMAP_TOP) return -ENOMEM;
	len = PAGE_ALIGN_UP(len);
	if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
		if (addr & ~PAGE_MASK) return -EINVAL;
		if (addr < TASK_MIN_ADDR) return -EPERM;
		if (addr > USER_TOP - PAGE_SIZE - len) return -ENOMEM;
		if (flags & MAP_FIXED_NOREPLACE) { if (!range_free(mm, addr, len)) return -EEXIST; }
		else { int r = do_munmap(mm, addr, len); if (r) return r; }
	} else {
		addr = PAGE_ALIGN_UP(addr);
		if (addr < TASK_MIN_ADDR || addr > MMAP_TOP - len || !range_free(mm, addr, len)) addr = find_gap(mm, len);
		if (!addr) return -ENOMEM;
	}
	/* Nie obiecujemy pamięci, której na pewno nie mamy. */
	if ((prot & PROT_WRITE) && !(flags & MAP_SHARED) && !(flags & 0x4000) && (len >> PAGE_SHIFT) > usable_pages) return -ENOMEM;
	struct vma *v = kzalloc(sizeof(*v)), *p;
	if (!v) return -ENOMEM;
	v->start = addr; v->end = addr + len; v->prot = prot;
	v->flags = flags & (MAP_SHARED | MAP_PRIVATE);
	v->pgoff = pgoff; v->file = f ? get_file(f) : NULL;
	if (!f && (flags & MAP_SHARED)) {
		v->file = shmem_file_create(len, "zero");
		if (IS_ERR(v->file)) { long e = PTR_ERR(v->file); kfree(v); return e; }
		v->pgoff = 0;
	}
	list_for_each(p, &mm->vmas, list) if (p->start > addr) break;
	list_add_tail(&v->list, &p->list);
	try_merge(mm, v);
	return addr;
}
long sys_mmap(u64 addr, u64 len, u64 prot, u64 flags, int fd, u64 off)
{
	if ((off & ~PAGE_MASK) || !(flags & 3)) return -EINVAL;
	if ((flags & 3) == 3) flags &= ~2UL;
	struct file *f = NULL;
	if (!(flags & MAP_ANONYMOUS)) {
		f = fget(fd);
		if (!f) return -EBADF;
		int e = 0;
		if (!f->ops->get_page) e = -ENODEV;
		else if (!file_readable(f) || ((flags & MAP_SHARED) && (prot & PROT_WRITE) && !file_writable(f))) e = -EACCES;
		if (e) { fput(f); return e; }
	}
	long r = do_mmap(current->mm, addr, len, prot & 7, flags, f, off >> PAGE_SHIFT);
	if (f) fput(f);
	return r;
}
long sys_munmap(u64 addr, u64 len) { return do_munmap(current->mm, addr, len); }
long sys_mprotect(u64 addr, u64 len, u64 prot)
{
	struct mm *mm = current->mm;
	if (addr & ~PAGE_MASK) return -EINVAL;
	if (!len) return 0;
	if (addr >= USER_TOP || len > USER_TOP - addr) return -ENOMEM;
	u64 end = addr + PAGE_ALIGN_UP(len), at = addr;
	struct vma *v;
	list_for_each(v, &mm->vmas, list) { if (v->start <= at && v->end > at) at = v->end; }
	if (at < end) return -ENOMEM;
	list_for_each(v, &mm->vmas, list)
		if (v->end > addr && v->start < end && v->file && (v->flags & MAP_SHARED) && (prot & PROT_WRITE) && !file_writable(v->file)) return -EACCES;
	int r = split_at(mm, addr, end);
	if (r) return r;
	list_for_each(v, &mm->vmas, list) {
		if (v->start < addr || v->start >= end) continue;
		vma_dirty(mm, v, v->start, v->end, NULL);
		v->prot = prot & 7;
		for (u64 a = v->start; a < v->end; a += PAGE_SIZE) {
			u64 *pte = walk(mm->pgd, a, false);
			if (!pte) { a = (a | ((1UL << 21) - 1)) + 1 - PAGE_SIZE; continue; }
			if (*pte & 1) {
				struct page *p = pa_to_page(*pte & PTE_ADDR);
				set_pte(pte, a, p, v->prot, (prot & PROT_WRITE) && ((v->flags & MAP_SHARED) ? !v->file || !v->file->ops->dirty : !v->file && p->refs == 1));
			}
		}
	}
	return 0;
}
long sys_brk(u64 brk)
{
	struct mm *mm = current->mm;
	if (brk < mm->brk_start || brk > MMAP_TOP) return mm->brk;
	u64 o = PAGE_ALIGN_UP(mm->brk), n = PAGE_ALIGN_UP(brk);
	if (n > o) {
		if (n > MMAP_TOP || !range_free(mm, o, n - o) || (n - o) >> PAGE_SHIFT > usable_pages) return mm->brk;
		struct vma *v = o > PAGE_ALIGN_UP(mm->brk_start) ? find_vma(mm, o - 1) : NULL;
		if (v && v->end == o && !v->file && v->prot == (PROT_READ | PROT_WRITE)) v->end = n;
		else {
			if (do_mmap(mm, o, n - o, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, NULL, 0) < 0) return mm->brk;
			if ((v = find_vma(mm, o)) && v->start == o) v->name = "[heap]";
		}
	} else if (n < o) do_munmap(mm, n, o - n);
	return mm->brk = brk;
}
long sys_mremap(u64 old, u64 olen, u64 nlen, u64 flags, u64 naddr)
{
	struct mm *mm = current->mm;
	if (olen > MMAP_TOP || nlen > MMAP_TOP) return -EINVAL;	/* dalej dodajemy je do adresów */
	olen = PAGE_ALIGN_UP(olen); nlen = PAGE_ALIGN_UP(nlen);
	if ((old & ~PAGE_MASK) || !nlen || !olen) return -EINVAL;
	struct vma *v = find_vma(mm, old);
	if (!v || v->end - old < olen) return -EFAULT;
	if (!(flags & MREMAP_FIXED)) {
		if (nlen <= olen) { if (nlen < olen) do_munmap(mm, old + nlen, olen - nlen); return old; }
		if (v->end == old + olen && old + nlen < MMAP_TOP && range_free(mm, old + olen, nlen - olen)) { v->end = old + nlen; return old; }
		if (!(flags & MREMAP_MAYMOVE)) return -ENOMEM;
		naddr = 0;
	} else if (!(flags & MREMAP_MAYMOVE) || (naddr & ~PAGE_MASK) || (naddr < old + olen && old < naddr + nlen)) return -EINVAL;
	u32 prot = v->prot; const char *name = v->name;
	struct file *f = v->file ? get_file(v->file) : NULL;
	u64 pgoff = v->pgoff + ((old - v->start) >> PAGE_SHIFT);
	long to = do_mmap(mm, naddr, nlen, prot, v->flags | ((flags & MREMAP_FIXED) ? MAP_FIXED : 0) | (f ? 0 : MAP_ANONYMOUS), f, pgoff);
	if (f) fput(f);
	if (to < 0) return to;
	struct vma *nv = find_vma(mm, to); if (nv && nv->start == (u64)to) nv->name = name;
	u64 mv = olen < nlen ? olen : nlen;
	/* Najpierw tablice, bo w połowie przenoszenia nie ma już jak się wycofać. */
	for (int move = 0; move < 2; move++) for (u64 o = 0; o < mv; o += PAGE_SIZE) {	/* przenosimy strony bez kopiowania */
		u64 *a = walk(mm->pgd, old + o, false);
		if (!a) { o = ((old + o) | ((1UL << 21) - 1)) + 1 - PAGE_SIZE - old; continue; }
		if (!(*a & 1)) continue;
		u64 *b = walk(mm->pgd, to + o, true);
		if (!b) { do_munmap(mm, to, nlen); return -ENOMEM; }
		if (move) { *b = *a; *a = 0; }
	}
	flush_tlb_all();
	do_munmap(mm, old, olen);
	return to;
}
long sys_madvise(u64 addr, u64 len, int adv)
{
	if (addr & ~PAGE_MASK) return -EINVAL;
	if (addr >= USER_TOP || len > USER_TOP - addr) return -ENOMEM;
	if (adv == MADV_DONTNEED) {
		u64 end = addr + PAGE_ALIGN_UP(len); struct vma *v;
		list_for_each(v, &current->mm->vmas, list) {
			u64 s = max(v->start, addr), e = min(v->end, end);
			if (s < e) { vma_dirty(current->mm, v, s, e, NULL); unmap_range(current->mm, s, e); }
		}
	}
	return 0;
}
long sys_msync(u64 addr, u64 len, int flags)
{
	struct vma *v; u64 end = addr + PAGE_ALIGN_UP(len), at = addr;
	if ((addr & ~PAGE_MASK) || (flags & ~7) || (flags & 5) == 5) return -EINVAL;
	if (end < addr) return -ENOMEM;
	list_for_each(v, &current->mm->vmas, list) if (v->start <= at && v->end > at) at = v->end;
	if (at < end) return -ENOMEM;
	if (flags & 4) list_for_each(v, &current->mm->vmas, list) if (v->end > addr && v->start < end && v->file && v->file->ops->dirty) {
		struct file *f = get_file(v->file); int r = disk_sync(f->inode);	/* jeden zapis obejmuje cały dysk */
		fput(f); return r;
	}
	return 0;
}
long sys_mlock(void) { return 0; }
long sys_mincore(u64 addr, u64 len, u8 *vec)
{
	if (addr & ~PAGE_MASK) return -EINVAL;
	for (u64 a = addr; a < addr + len; a += PAGE_SIZE, vec++) {
		if (!find_vma(current->mm, a)) return -ENOMEM;
		u64 *pte = walk(current->mm->pgd, a, false);
		u8 b = pte && (*pte & 1);
		if (put_user(b, vec)) return -EFAULT;
	}
	return 0;
}

/* ---- dostęp jądra do pamięci programu ----
 * Idziemy przez tablice stron programu i jego uprawnienia, więc zły adres
 * daje -EFAULT, a nie awarię jądra. */
static void *user_ptr(struct mm *mm, u64 addr, bool write)
{
	if (addr >= USER_TOP) return NULL;
	for (int i = 0; i < 3; i++) {
		u64 *pte = walk(mm->pgd, addr, false);
		if (pte && (*pte & PTE_VALID) && (*pte & PTE_USER) && !(write && (*pte & PTE_RO)))
			return (char *)__va(*pte & PTE_ADDR) + (addr & ~PAGE_MASK);
		int e = handle_fault(mm, addr, write ? FAULT_WRITE : 0);
		if (e == -ENOMEM && disk_shrink(false)) e = handle_fault(mm, addr, write ? FAULT_WRITE : 0);
		if (e == -ENOMEM && mm == current->mm) {
			/* Zabity program odda pamięć dopiero, gdy dostanie procesor, a my jesteśmy w środku wywołania: bierzemy z rezerwy. */
			u64 was = user_page_reserve;
			oom_kill(); user_page_reserve = mem_part(64); e = handle_fault(mm, addr, write ? FAULT_WRITE : 0); user_page_reserve = was;
		}
		if (e) return NULL;
	}
	return NULL;
}
static size_t copy_mm(struct mm *mm, u64 addr, void *buf, size_t n, bool write)
{
	size_t done = 0;
	while (done < n) {
		size_t l = min(n - done, PAGE_SIZE - ((addr + done) & ~PAGE_MASK));
		char *p = addr + done < addr ? NULL : user_ptr(mm, addr + done, write);
		if (!p) break;
		if (!write) memcpy((char *)buf + done, p, l);
		else if (buf) memcpy(p, (char *)buf + done, l);
		else memset(p, 0, l);
		done += l;
	}
	return done;
}
int copy_from_user(void *d, const void *s, size_t n) { return !current->mm || copy_mm(current->mm, (u64)s, d, n, false) != n ? -EFAULT : 0; }
int copy_to_user(void *d, const void *s, size_t n) { return !current->mm || copy_mm(current->mm, (u64)d, (void *)s, n, true) != n ? -EFAULT : 0; }
int clear_user(void *d, size_t n) { return copy_to_user(d, NULL, n); }
size_t read_remote_mm(struct mm *mm, u64 addr, void *dst, size_t n) { return copy_mm(mm, addr, dst, n, false); }
long strncpy_from_user(char *dst, const char *us, size_t n)
{
	u64 a = (u64)us; size_t o = 0;
	while (o < n) {
		char *p = user_ptr(current->mm, a + o, false);
		if (!p) return -EFAULT;
		for (size_t l = PAGE_SIZE - ((a + o) & ~PAGE_MASK); l && o < n; l--, o++) if (!(dst[o] = *p++)) return o;
	}
	return -ENAMETOOLONG;
}
u64 *user_word(u64 addr) { return (addr & 3) ? NULL : user_ptr(current->mm, addr, true); }
