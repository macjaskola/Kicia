/* Kicia - pamięć: strony, tablice stron, przestrzenie adresowe procesów. */
#pragma once
#include "kernel.h"

#define PAGE_SHIFT 12
#define PAGE_SIZE 4096UL
#define PAGE_MASK (~(PAGE_SIZE - 1))
#define PAGE_ALIGN_UP(x) (((u64)(x) + PAGE_SIZE - 1) & PAGE_MASK)
/* Jądro widzi całą pamięć fizyczną pod stałym przesunięciem. */
#define PAGE_OFFSET 0xffffff8000000000UL
#define __va(pa) ((void *)((u64)(pa) + PAGE_OFFSET))
#define __pa(va) ((u64)(va) - PAGE_OFFSET)
#define USER_TOP 0x8000000000UL		/* 39 bitów */
#define SIGPAGE_ADDR 0x7ffffff000UL	/* strona z kodem powrotu z obsługi sygnału */
#define STACK_TOP 0x7fffffe000UL
#define STACK_SIZE (8UL << 20)
#define MMAP_TOP 0x7ff0000000UL
#define TASK_MIN_ADDR 0x10000UL		/* niżej nic nie mapujemy, żeby łapać NULL */

struct page {
	u32 refs;
	u8 order;		/* rozmiar bloku (gdy wolny albo wielostronicowy) */
	u8 free;		/* 1 = na liście wolnych */
	u16 slab_size;		/* rozmiar obiektu, gdy strona należy do kmalloc */
	u32 inuse;
	u32 index : 31, dirty : 1;	/* dla pamięci podręcznej dysku (ext.c) */
	void *freelist;
	struct list_head list;
};
extern struct page *mem_map;
extern u64 total_pages, usable_pages, free_pages_count, kmalloc_bytes;
void pmm_free_initrd(void);

void pmm_init(void);
struct page *alloc_pages(int order);		/* refs=1, NIE wyzerowane; NULL gdy brak */
struct page *alloc_page(void);
struct page *alloc_zeroed_page(void);
extern u64 user_page_reserve;
/* Rezerwy pamięci podajemy dla komputera, który ma co najmniej 64 MB. Mniejszy dostaje je proporcjonalnie mniejsze. */
static inline u64 mem_part(u64 pages) { return usable_pages >= 16384 ? pages : pages * usable_pages / 16384; }
struct page *alloc_user_page(void);		/* jak wyżej, ale zostawia rezerwę dla jądra */
void free_pages(struct page *p, int order);
static inline struct page *pa_to_page(u64 pa) { return &mem_map[(pa - ram_base) >> PAGE_SHIFT]; }
static inline u64 page_to_pa(const struct page *p) { return ram_base + ((u64)(p - mem_map) << PAGE_SHIFT); }
static inline void *page_address(const struct page *p) { return __va(page_to_pa(p)); }
static inline struct page *virt_to_page(const void *v) { return pa_to_page(__pa(v)); }
static inline void get_page(struct page *p) { p->refs++; }
void put_page(struct page *p);			/* zwalnia stronę, gdy refs spadnie do zera */

/* ---- przestrzeń adresowa procesu ---- */
struct file;
struct vma {
	struct list_head list;	/* mm->vmas, rosnąco po adresach */
	u64 start, end;
	u32 prot, flags;	/* PROT_*, MAP_* */
	struct file *file;	/* NULL = pamięć anonimowa */
	u64 pgoff;		/* w stronach */
	const char *name;	/* "[stack]", "[heap]", ... albo NULL */
};
struct mm {
	int refs;
	u64 *pgd;
	struct list_head vmas;
	u64 brk_start, brk;
	u64 arg_start, arg_end, env_start, env_end, start_stack;
	u64 rss;		/* w stronach */
	struct file *exe;
};
void paging_init(void);
struct mm *mm_alloc(void);
struct mm *mm_dup(struct mm *old);
void mm_put(struct mm *mm);
void mm_switch(struct mm *mm);			/* NULL = pusta mapa */
struct vma *find_vma(struct mm *mm, u64 addr);	/* vma zawierające addr albo NULL */
long do_mmap(struct mm *mm, u64 addr, u64 len, u32 prot, u32 flags, struct file *f, u64 pgoff);
struct inode;
void mm_collect_dirty(void (*fn)(struct page *));	/* strony plików zmienione przez mmap */
void mm_unmap_clean(bool (*cached)(struct page *));	/* odpina strony plików, które da się wczytać ponownie */
void mm_file_truncated(struct inode *i, u64 size);
void mm_hole_filled(struct inode *i, u64 idx);
int do_munmap(struct mm *mm, u64 addr, u64 len);
u64 mm_total_pages(struct mm *mm);
u64 mm_table_pages(struct mm *mm);
int mm_map_sigpage(struct mm *mm);
u64 *user_word(u64 addr);	/* adres w jądrze zapisywalnego słowa programu albo NULL */
#define FAULT_WRITE 1
#define FAULT_EXEC 2
int handle_fault(struct mm *mm, u64 addr, int what);	/* 0, -EFAULT, -EACCES, -EIO (SIGBUS), -ENOMEM */

/* ---- dostęp do pamięci programu ----
 * Zawsze przez te funkcje, nigdy przez bezpośrednie *ptr.
 * Zwracają 0 albo -EFAULT. */
int copy_from_user(void *dst, const void *usrc, size_t n);
int copy_to_user(void *udst, const void *src, size_t n);
int clear_user(void *udst, size_t n);
long strncpy_from_user(char *dst, const char *usrc, size_t n);	/* długość; -EFAULT; -ENAMETOOLONG gdy brak \0 w n bajtach */
#define get_user(x, up) copy_from_user(&(x), (up), sizeof(x))
#define put_user(x, up) ({ __typeof__(*(up)) _x = (x); copy_to_user((up), &_x, sizeof(_x)); })
/* To samo dla cudzego procesu (np. /proc/<pid>/cmdline). Zwraca liczbę odczytanych bajtów. */
size_t read_remote_mm(struct mm *mm, u64 addr, void *dst, size_t n);
