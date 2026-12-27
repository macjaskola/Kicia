/* Kicia - podstawowe typy i narzędzia używane w całym jądrze. */
#pragma once
#include <stdarg.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;
typedef signed char s8;
typedef short s16;
typedef int s32;
typedef long s64;
typedef unsigned long size_t;
typedef long ssize_t;
typedef long loff_t;
typedef unsigned long uintptr_t;
typedef _Bool bool;
#define true 1
#define false 0
#define NULL ((void *)0)

#define __packed __attribute__((packed))
#define __aligned(n) __attribute__((aligned(n)))
#define __noreturn __attribute__((noreturn))
#define __printf(a, b) __attribute__((format(printf, a, b)))
#define __unused __attribute__((unused))
#define __weak __attribute__((weak))
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define barrier() __asm__ volatile("" ::: "memory")

#define offsetof(t, m) __builtin_offsetof(t, m)
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~((__typeof__(x))(a) - 1))
#define ALIGN_DOWN(x, a) ((x) & ~((__typeof__(x))(a) - 1))
#define min(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a < _b ? _a : _b; })
#define max(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a > _b ? _a : _b; })
#define DIV_ROUND_UP(a, b) (((a) + (b) - 1) / (b))

#define MAX_ERRNO 4095
#define ERR_PTR(e) ((void *)(long)(e))
#define PTR_ERR(p) ((long)(p))
#define IS_ERR(p) ((unsigned long)(p) >= (unsigned long)-MAX_ERRNO)

/* ---- wypisywanie i diagnostyka ---- */
int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
int snprintf(char *buf, size_t size, const char *fmt, ...) __printf(3, 4);
void printk(const char *fmt, ...) __printf(1, 2);
void panic(const char *fmt, ...) __printf(1, 2) __noreturn;
size_t klog_read(char *dst, size_t n, size_t from_end);
size_t klog_size(void);
#define BUG_ON(c) do { if (unlikely(c)) panic("BUG: %s:%d: %s", __FILE__, __LINE__, #c); } while (0)
#define BUG() panic("BUG: %s:%d", __FILE__, __LINE__)

/* ---- string.h ---- */
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
void *memchr(const void *s, int c, size_t n);
size_t strlen(const char *s);
size_t strnlen(const char *s, size_t n);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strchr(const char *s, int c);
char *strrchr(const char *s, int c);
char *strstr(const char *h, const char *n);
size_t strlcpy(char *d, const char *s, size_t n);
u64 strtoul(const char *s, char **end, int base);

/* ---- kmalloc ---- */
void *kmalloc(size_t n);
void *kzalloc(size_t n);
void kfree(const void *p);
char *kstrdup(const char *s);
char *kstrndup(const char *s, size_t n);

/* ---- listy dwukierunkowe ---- */
struct list_head { struct list_head *next, *prev; };
#define LIST_HEAD_INIT(n) { &(n), &(n) }
#define LIST_HEAD(n) struct list_head n = LIST_HEAD_INIT(n)
static inline void list_init(struct list_head *h) { h->next = h->prev = h; }
static inline void __list_add(struct list_head *n, struct list_head *p, struct list_head *x)
{ x->prev = n; n->next = x; n->prev = p; p->next = n; }
static inline void list_add(struct list_head *n, struct list_head *h) { __list_add(n, h, h->next); }
static inline void list_add_tail(struct list_head *n, struct list_head *h) { __list_add(n, h->prev, h); }
static inline void list_del(struct list_head *e)
{ e->next->prev = e->prev; e->prev->next = e->next; e->next = e->prev = e; }
static inline bool list_empty(const struct list_head *h) { return h->next == h; }
#define list_entry(p, t, m) container_of(p, t, m)
#define list_first(h, t, m) list_entry((h)->next, t, m)
#define list_last(h, t, m) list_entry((h)->prev, t, m)
#define list_for_each(p, h, m) \
	for (p = list_entry((h)->next, __typeof__(*p), m); &p->m != (h); p = list_entry(p->m.next, __typeof__(*p), m))
#define list_for_each_safe(p, n, h, m) \
	for (p = list_entry((h)->next, __typeof__(*p), m), n = list_entry(p->m.next, __typeof__(*p), m); \
	     &p->m != (h); p = n, n = list_entry(n->m.next, __typeof__(*n), m))

/* ---- arch ---- */
#define read_sysreg(r) ({ u64 _v; __asm__ volatile("mrs %0, " #r : "=r"(_v)); _v; })
#define write_sysreg(v, r) do { u64 _v = (u64)(v); __asm__ volatile("msr " #r ", %x0" : : "rZ"(_v)); } while (0)
#define isb() __asm__ volatile("isb" ::: "memory")
#define dsb(o) __asm__ volatile("dsb " #o ::: "memory")
#define dmb(o) __asm__ volatile("dmb " #o ::: "memory")

/* MMIO: tylko proste ldr/str, bo pod hypervisorem (HVF/KVM) inne tryby
 * adresowania nie dają poprawnego syndromu i nie da się ich zemulować. */
static inline u32 readl(const volatile void *a)
{ u32 v; __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a)); dmb(ld); return v; }
static inline void writel(u32 v, volatile void *a)
{ dmb(st); __asm__ volatile("str %w0, [%1]" : : "rZ"(v), "r"(a)); }
static inline u8 readb(const volatile void *a)
{ u8 v; __asm__ volatile("ldrb %w0, [%1]" : "=r"(v) : "r"(a)); dmb(ld); return v; }
static inline void writeb(u8 v, volatile void *a)
{ dmb(st); __asm__ volatile("strb %w0, [%1]" : : "rZ"(v), "r"(a)); }
static inline void writeq(u64 v, volatile void *a)
{ dmb(st); __asm__ volatile("str %x0, [%1]" : : "rZ"(v), "r"(a)); }
static inline u64 readq(const volatile void *a)
{ u64 v; __asm__ volatile("ldr %x0, [%1]" : "=r"(v) : "r"(a)); dmb(ld); return v; }

/* Stan rejestrów zapisywany przy wejściu do jądra (układ zna entry.S). */
struct pt_regs {
	u64 regs[31];
	u64 sp;
	u64 pc;
	u64 pstate;
	u64 orig_x0;
	s64 syscallno;	/* -1 gdy to nie syscall */
};
_Static_assert(sizeof(struct pt_regs) == 288, "pt_regs");
#define user_mode(r) (((r)->pstate & 0xf) == 0)

/* ---- czas ---- */
#define NSEC_PER_SEC 1000000000UL
#define NSEC_PER_MSEC 1000000UL
#define NSEC_PER_USEC 1000UL
#define HZ 100
#define TICK_NS (NSEC_PER_SEC / HZ)
u64 ktime_ns(void);		/* monotoniczny, od startu */
u64 realtime_ns(void);		/* od 1970 */
void set_realtime_ns(u64 ns);
struct timer {
	struct list_head list;
	u64 expires;
	void (*fn)(struct timer *);
	void *arg;
	bool active;
};
void timer_setup(struct timer *t, void (*fn)(struct timer *), void *arg);
void timer_mod(struct timer *t, u64 expires_ns);
bool timer_cancel(struct timer *t);
void timer_init(void);
void timer_program(void);
void udelay(u64 us);

/* ---- przerwania ---- */
typedef void (*irq_handler_t)(void *arg);
void irq_init(void);
void irq_register(u32 irq, irq_handler_t fn, void *arg, const char *name);
void irq_dispatch(void);
void irq_is_input(u32 irq);
void irq_input_only(bool on);
u64 irq_count(u32 irq, const char **name);

/* ---- losowość ---- */
void random_init(void);
void random_mix(u64 v);
void get_random_bytes(void *p, size_t n);

/* ---- platforma ---- */
extern char boot_cmdline[1024];
extern u64 initrd_start, initrd_end;
extern u64 ram_base, ram_size;
bool cmdline_get(const char *key, char *out, size_t n);
void dtb_parse(void *dtb);
void uart_init(void);
void uart_putc(char c);
void uart_early_puts(const char *s);
void uart_irq_enable(void);
void uart_poll(void);
void machine_power_off(void) __noreturn;
void machine_restart(void) __noreturn;
extern u64 elf_hwcap, elf_hwcap2;

#define KERNEL_NAME "Kicia"
#define KERNEL_CODENAME "szajba"
/* Numer 6.12 mówi programom, z którym Linuksem jesteśmy zgodni. */
#define KERNEL_RELEASE "6.12.0-kicia"
#define VERSION_NAME "0.2"
#define KERNEL_VERSION "#1 Kicia " VERSION_NAME " (szajba)"
extern char utsname_node[65], utsname_domain[65];
