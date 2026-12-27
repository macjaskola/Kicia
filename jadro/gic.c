/* Kicia - kontroler przerwań GICv3 i wyłączanie maszyny. */
#include "mm.h"
#define GICD ((char *)__va(0x08000000))
#define GICR ((char *)__va(0x080a0000))
#define SGI (GICR + 0x10000)
#define NR_IRQ 288
static struct { irq_handler_t fn; void *arg; const char *name; u64 count; bool input; } irqs[NR_IRQ];

void irq_init(void)
{
	writel(0, GICD);
	while (readl(GICD) & (1u << 31)) ;
	writel(0x12, GICD);					/* ARE_NS + grupa 1 */
	for (int i = 1; i < NR_IRQ / 32; i++) {
		writel(~0u, GICD + 0x180 + i * 4);		/* wszystko wyłączone */
		writel(~0u, GICD + 0x080 + i * 4);		/* grupa 1 */
	}
	for (int i = 8; i < NR_IRQ / 4; i++) writel(0xa0a0a0a0, GICD + 0x400 + i * 4);
	/* obudź część kontrolera przypisaną do procesora */
	writel(readl(GICR + 0x14) & ~2u, GICR + 0x14);
	while (readl(GICR + 0x14) & 4) ;
	writel(~0u, SGI + 0x180);
	writel(~0u, SGI + 0x080);
	for (int i = 0; i < 8; i++) writel(0xa0a0a0a0, SGI + 0x400 + i * 4);
	write_sysreg(read_sysreg(S3_0_C12_C12_5) | 1, S3_0_C12_C12_5);	/* ICC_SRE_EL1 */
	isb();
	write_sysreg(0xff, S3_0_C4_C6_0);			/* ICC_PMR_EL1 */
	write_sysreg(0, S3_0_C12_C12_4);			/* ICC_CTLR_EL1 */
	write_sysreg(1, S3_0_C12_C12_7);			/* ICC_IGRPEN1_EL1 */
	isb();
}
void irq_register(u32 irq, irq_handler_t fn, void *arg, const char *name)
{
	BUG_ON(irq >= NR_IRQ);
	irqs[irq].fn = fn; irqs[irq].arg = arg; irqs[irq].name = name;
	if (irq < 32) writel(1u << irq, SGI + 0x100);
	else {
		writeq(read_sysreg(mpidr_el1) & 0xff00ffffffUL, GICD + 0x6000 + irq * 8);
		writel(1u << (irq % 32), GICD + 0x100 + irq / 32 * 4);
	}
}
/* Konsola ratunkowa: tylko klawiatura i port szeregowy mogą budzić procesor. */
void irq_is_input(u32 irq) { irqs[irq].input = true; }
void irq_input_only(bool on)
{
	for (u32 i = 0; i < NR_IRQ; i++) if (irqs[i].fn && !irqs[i].input)
		writel(1u << (i % 32), i < 32 ? SGI + (on ? 0x180 : 0x100) : GICD + (on ? 0x180 : 0x100) + i / 32 * 4);
	dsb(sy);
}
void irq_dispatch(void)
{
	extern bool rescue_wanted; extern void rescue(void);
	for (;;) {
		u32 id = read_sysreg(S3_0_C12_C12_0) & 0xffffff;	/* ICC_IAR1_EL1 */
		if (id >= 1020) { if (rescue_wanted) rescue(); return; }
		dsb(sy);
		if (id < NR_IRQ && irqs[id].fn) { irqs[id].count++; irqs[id].fn(irqs[id].arg); }
		write_sysreg(id, S3_0_C12_C12_1);			/* ICC_EOIR1_EL1 */
		isb();
	}
}
u64 irq_count(u32 irq, const char **name)
{
	if (irq >= NR_IRQ || !irqs[irq].fn) return 0;
	*name = irqs[irq].name; return irqs[irq].count;
}
static void psci(u32 fn)
{
	register u64 x0 __asm__("x0") = fn;
	__asm__ volatile("hvc #0" : "+r"(x0) : : "x1", "x2", "x3", "memory");
}
void machine_power_off(void) { psci(0x84000008); for (;;) __asm__ volatile("wfi"); }
void machine_restart(void) { psci(0x84000009); for (;;) __asm__ volatile("wfi"); }
