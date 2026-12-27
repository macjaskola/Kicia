/* Kicia - port szeregowy PL011. Testy rozmawiają z jądrem przez niego. */
#include "fs.h"
#define UART ((char *)__va(0x09000000))
#define DR 0x00
#define FR 0x18
#define IMSC 0x38
#define ICR 0x44
#define UART_IRQ 33
static void input(const char *b, size_t n) { if (rescue_active) rescue_input(b, n); else tty_input(tty_serial, b, n); }

void uart_putc(char c)
{
	while (readl(UART + FR) & (1 << 5)) ;
	writel((u8)c, UART + DR);
}
void uart_early_puts(const char *s) { while (*s) uart_putc(*s++); }
void uart_init(void)
{
	writel(0, UART + 0x30);
	writel(0x7ff, UART + ICR);
	writel((3 << 5) | (1 << 4), UART + 0x2c);	/* 8 bitów, kolejka włączona */
	writel(0x301, UART + 0x30);
}
void uart_poll(void)
{
	char buf[64]; size_t n = 0;
	writel(0x7ff, UART + ICR);
	while (!(readl(UART + FR) & (1 << 4))) {
		buf[n++] = readl(UART + DR);
		if (n == sizeof(buf)) { input(buf, n); n = 0; }
	}
	if (n) input(buf, n);
}
static void uart_irq(void *arg) { uart_poll(); }
void uart_irq_enable(void)
{
	writel(1, UART + 0x34);				/* przerwanie już przy 1/8 kolejki */
	irq_register(UART_IRQ, uart_irq, NULL, "port szeregowy"); irq_is_input(UART_IRQ);
	writel((1 << 4) | (1 << 6), UART + IMSC);	/* odbiór + przerwa w odbiorze */
}
