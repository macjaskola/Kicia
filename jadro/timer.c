/* Kicia - zegar: czas od startu, data i budziki. */
#include "sched.h"
static u64 freq, boot_cnt, real_off;
static LIST_HEAD(timers);
static u64 tick_at;
static inline u64 cnt(void) { isb(); return read_sysreg(cntvct_el0); }
static u64 cnt_to_ns(u64 c) { return c / freq * NSEC_PER_SEC + c % freq * NSEC_PER_SEC / freq; }
u64 ktime_ns(void) { return freq ? cnt_to_ns(cnt() - boot_cnt) : 0; }
u64 realtime_ns(void) { return ktime_ns() + real_off; }
void set_realtime_ns(u64 ns) { real_off = ns - ktime_ns(); }
void udelay(u64 us) { u64 e = ktime_ns() + us * 1000; while (ktime_ns() < e) ; }

void timer_setup(struct timer *t, void (*fn)(struct timer *), void *arg)
{ list_init(&t->list); t->fn = fn; t->arg = arg; t->active = false; }
bool timer_cancel(struct timer *t)
{
	bool was = t->active;
	if (was) { list_del(&t->list); t->active = false; }
	return was;
}
void timer_mod(struct timer *t, u64 expires)
{
	struct timer *p;
	timer_cancel(t);
	t->expires = expires; t->active = true;
	list_for_each(p, &timers, list) if (p->expires > expires) break;
	list_add_tail(&t->list, &p->list);	/* gdy pętla doszła do końca, &p->list to głowa */
	timer_program();
}
/* Ustawia sprzętowy budzik na najbliższe zdarzenie. Bezczynny procesor nie tyka. */
void timer_program(void)
{
	u64 next = ~0UL, now = ktime_ns();
	if (!list_empty(&timers)) next = list_first(&timers, struct timer, list)->expires;
	if (current && current->mm) {
		if (tick_at <= now) tick_at = now + TICK_NS;
		if (tick_at < next) next = tick_at;
	}
	if (next == ~0UL) { write_sysreg(0, cntv_ctl_el0); isb(); return; }
	u64 d = next > now ? next - now : 0;
	if (d > 10 * NSEC_PER_SEC) d = 10 * NSEC_PER_SEC;
	write_sysreg(read_sysreg(cntvct_el0) + d * freq / NSEC_PER_SEC + 1, cntv_cval_el0);
	write_sysreg(1, cntv_ctl_el0);
	isb();
}
static void timer_irq(void *arg)
{
	u64 now = ktime_ns();
	while (!list_empty(&timers)) {
		struct timer *t = list_first(&timers, struct timer, list);
		if (t->expires > now) break;
		list_del(&t->list); t->active = false;
		t->fn(t);
	}
	if (now >= tick_at) { tick_at = now + TICK_NS; sched_tick(); }
	timer_program();
}
void timer_init(void)
{
	freq = read_sysreg(cntfrq_el0);
	boot_cnt = cnt();
	real_off = (u64)readl(__va(0x09010000)) * NSEC_PER_SEC;	/* zegar PL031 */
}
void timer_start(void) { irq_register(27, timer_irq, NULL, "zegar"); timer_program(); }
