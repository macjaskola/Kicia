/* Kicia - przydział pamięci fizycznej (bloki 2^n stron) i kmalloc. */
#include "mm.h"
#define MAX_ORDER 11
struct page *mem_map;
u64 total_pages, free_pages_count, usable_pages;
static struct list_head free_area[MAX_ORDER];
extern u64 dtb_pa, dtb_len;

static void free_block(u64 idx, int order)
{
	free_pages_count += 1UL << order;
	while (order < MAX_ORDER - 1) {
		u64 b = idx ^ (1UL << order);
		if (b + (1UL << order) > total_pages || !mem_map[b].free || mem_map[b].order != order) break;
		list_del(&mem_map[b].list); mem_map[b].free = 0;
		if (b < idx) idx = b;
		order++;
	}
	struct page *p = &mem_map[idx];
	p->free = 1; p->order = order; p->refs = 0; p->slab_size = 0;
	list_add(&p->list, &free_area[order]);
}
struct page *alloc_pages(int order)
{
	int o = order;
	while (o < MAX_ORDER && list_empty(&free_area[o])) o++;
	if (o >= MAX_ORDER) return NULL;
	struct page *p = list_first(&free_area[o], struct page, list);
	list_del(&p->list); p->free = 0;
	while (o > order) {
		o--;
		struct page *b = p + (1UL << o);
		b->free = 1; b->order = o; b->refs = 0;
		list_add(&b->list, &free_area[o]);
	}
	p->order = order; p->refs = 1; p->slab_size = 0;
	p->freelist = NULL; p->dirty = 0;	/* ślad po poprzednim właścicielu udawałby stronę pamięci podręcznej dysku */
	free_pages_count -= 1UL << order;
	return p;
}
struct page *alloc_page(void) { return alloc_pages(0); }
u64 user_page_reserve;
struct page *alloc_user_page(void) { return free_pages_count < user_page_reserve ? NULL : alloc_pages(0); }
struct page *alloc_zeroed_page(void)
{
	struct page *p = alloc_pages(0);
	if (p) memset(page_address(p), 0, PAGE_SIZE);
	return p;
}
void free_pages(struct page *p, int order)
{
	BUG_ON(p->free);
	free_block(p - mem_map, order);
}
void put_page(struct page *p)
{
	BUG_ON(p->refs == 0);
	if (--p->refs == 0) free_pages(p, p->order);
}

static bool reserved(u64 a, u64 e, u64 rs, u64 re) { return rs < re && a < PAGE_ALIGN_UP(re) && e > (rs & PAGE_MASK); }
void pmm_init(void)
{
	extern char _image_end[];
	for (int i = 0; i < MAX_ORDER; i++) list_init(&free_area[i]);
	total_pages = ram_size >> PAGE_SHIFT;
	u64 sz = ALIGN_UP(total_pages * sizeof(struct page), PAGE_SIZE);
	/* Tablicę stron kładziemy za jądrem; gdyby nachodziła na initramfs albo DTB, to za nimi. */
	u64 at = ALIGN_UP(__pa(_image_end), PAGE_SIZE);
	for (int again = 1; again;) {
		again = 0;
		if (reserved(at, at + sz, initrd_start, initrd_end)) { at = PAGE_ALIGN_UP(initrd_end); again = 1; }
		if (reserved(at, at + sz, dtb_pa, dtb_pa + dtb_len)) { at = PAGE_ALIGN_UP(dtb_pa + dtb_len); again = 1; }
	}
	mem_map = __va(at);
	memset(mem_map, 0, sz);
	for (u64 i = 0; i < total_pages; i++) {
		u64 a = ram_base + (i << PAGE_SHIFT), e = a + PAGE_SIZE;
		if (reserved(a, e, ram_base, __pa(_image_end)) || reserved(a, e, at, at + sz) ||
		    reserved(a, e, initrd_start, initrd_end) || reserved(a, e, dtb_pa, dtb_pa + dtb_len)) {
			mem_map[i].refs = 1; continue;
		}
		free_block(i, 0); usable_pages++;
	}
	user_page_reserve = mem_part(1024);
}
/* Po wypakowaniu initramfs jego miejsce wraca do puli. */
void pmm_free_initrd(void)
{
	for (u64 a = PAGE_ALIGN_UP(initrd_start); a + PAGE_SIZE <= initrd_end; a += PAGE_SIZE) { put_page(pa_to_page(a)); usable_pages++; }
	initrd_start = initrd_end = 0;
	user_page_reserve = mem_part(1024);
}

/* ---- kmalloc: małe obiekty dzielą stronę, duże dostają całe strony ---- */
static const u16 sizes[] = { 32, 64, 96, 128, 192, 256, 512, 1024, 2048 };
static struct list_head slabs[ARRAY_SIZE(sizes)];
u64 kmalloc_bytes;
void *kmalloc(size_t n)
{
	if (n > 2048) {
		int o = 0;
		while ((PAGE_SIZE << o) < n) o++;
		if (o >= MAX_ORDER) return NULL;
		struct page *p = alloc_pages(o);
		if (p) kmalloc_bytes += PAGE_SIZE << o;
		return p ? page_address(p) : NULL;
	}
	u32 c = 0;
	while (sizes[c] < n) c++;
	if (!slabs[c].next) list_init(&slabs[c]);
	if (list_empty(&slabs[c])) {
		struct page *p = alloc_page();
		if (!p) return NULL;
		p->slab_size = sizes[c]; p->inuse = 0; p->freelist = NULL;
		for (char *a = page_address(p), *q = a; q + sizes[c] <= a + PAGE_SIZE; q += sizes[c]) { *(void **)q = p->freelist; p->freelist = q; }
		list_add(&p->list, &slabs[c]);
	}
	struct page *p = list_first(&slabs[c], struct page, list);
	void *r = p->freelist;
	p->freelist = *(void **)r; p->inuse++;
	if (!p->freelist) list_del(&p->list);
	kmalloc_bytes += sizes[c];
	return r;
}
void *kzalloc(size_t n) { void *p = kmalloc(n); if (p) memset(p, 0, n); return p; }
void kfree(const void *v)
{
	if (!v) return;
	struct page *p = virt_to_page((void *)((u64)v & PAGE_MASK));
	BUG_ON(p->free || !p->refs);
	if (!p->slab_size) { kmalloc_bytes -= PAGE_SIZE << p->order; free_pages(p, p->order); return; }
	u32 c = 0;
	while (sizes[c] != p->slab_size) c++;
	BUG_ON(((u64)v & ~PAGE_MASK) % p->slab_size);
	memset((void *)v, 0x6b, p->slab_size);		/* użycie po zwolnieniu ma od razu boleć */
	bool full = !p->freelist;
	*(void **)v = p->freelist; p->freelist = (void *)v; p->inuse--;
	kmalloc_bytes -= sizes[c];
	if (!p->inuse) { if (!full) list_del(&p->list); free_pages(p, 0); }
	else if (full) list_add(&p->list, &slabs[c]);
}
