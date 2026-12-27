/* Pierwsze instrukcje jądra. Nagłówek jest taki jak w linuksowym pliku Image,
 * dzięki czemu program startowy wie, gdzie nas wczytać, i podaje opis sprzętu w x0. */
.section .head.text, "ax"
.globl _start
_start:
	b	begin
	.long	0
	.quad	0x200000			/* przesunięcie względem początku RAM */
	.quad	_image_size
	.quad	0xa				/* little endian, strony 4K */
	.quad	0, 0, 0
	.ascii	"ARM\x64"
	.long	0

#define PHYS(reg, sym) adrp reg, sym; add reg, reg, :lo12:sym

begin:
	msr	daifset, #0xf
	mov	x20, x0				/* adres opisu sprzętu (DTB) */
	mrs	x0, CurrentEL
	cmp	x0, #8
	b.ne	1f
	/* Uruchomiono nas w trybie hipernadzorcy: schodzimy poziom niżej. */
	mov	x0, #(1 << 31)
	msr	hcr_el2, x0
	mov	x0, #3
	msr	cnthctl_el2, x0
	msr	cntvoff_el2, xzr
	mov	x0, #0x33ff
	msr	cptr_el2, x0
	ldr	x0, =0x30d00800
	msr	sctlr_el1, x0
	mov	x0, #0x3c5
	msr	spsr_el2, x0
	adr	x0, 1f
	msr	elr_el2, x0
	eret
1:
	/* zerujemy .bss */
	PHYS(x0, _bss_start)
	PHYS(x1, _bss_end)
2:	stp	xzr, xzr, [x0], #16
	cmp	x0, x1
	b.lo	2b

	/* Tymczasowa mapa: pierwszy GB to urządzenia, następne trzy to RAM.
	 * Ta sama tablica obsługuje adresy niskie i wysokie. */
	PHYS(x0, _boot_pgd)
	ldr	x1, =0x0060000000000401		/* blok, AF, atrybut 0 (urządzenie), bez wykonywania */
	str	x1, [x0]
	ldr	x1, =0x40000705			/* blok, AF, współdzielony, atrybut 1 (zwykła pamięć) */
	str	x1, [x0, #8]
	ldr	x1, =0x80000705
	str	x1, [x0, #16]
	ldr	x1, =0xc0000705
	str	x1, [x0, #24]
	dsb	ish

	ldr	x1, =0x44ff04			/* 0: urządzenie, 1: pamięć, 2: bez pamięci podręcznej */
	msr	mair_el1, x1
	ldr	x1, =0x00000020b5193519		/* TCR: po 39 bitów, strony 4K, cache WBWA, inner shareable; górny bajt adresu programu bez znaczenia */
	mrs	x2, id_aa64mmfr0_el1
	and	x2, x2, #0xf
	cmp	x2, #5
	mov	x3, #5
	csel	x2, x2, x3, ls
	bfi	x1, x2, #32, #3
	msr	tcr_el1, x1
	msr	ttbr0_el1, x0
	msr	ttbr1_el1, x0
	isb
	tlbi	vmalle1
	dsb	nsh
	isb
	mov	x0, #(3 << 20)			/* pozwalamy używać FPU */
	msr	cpacr_el1, x0
	mov	x0, #3				/* programy mogą czytać licznik czasu */
	msr	cntkctl_el1, x0
	ldr	x0, =0x34d5d81d
	msr	sctlr_el1, x0
	isb
	ldr	x1, =high
	br	x1
high:
	ldr	x0, =_boot_stack_top
	mov	sp, x0
	msr	spsel, #1
	mov	sp, x0
	ldr	x0, =vectors
	msr	vbar_el1, x0
	isb
	mov	x0, x20
	mov	x29, xzr
	mov	x30, xzr
	bl	kmain
3:	wfi
	b	3b
