/* Wejścia do jądra (przerwania, wywołania systemowe, błędy) i przełączanie zadań. */
.macro save_regs el
	sub	sp, sp, #288
	stp	x0, x1, [sp, #0]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x19, [sp, #144]
	stp	x20, x21, [sp, #160]
	stp	x22, x23, [sp, #176]
	stp	x24, x25, [sp, #192]
	stp	x26, x27, [sp, #208]
	stp	x28, x29, [sp, #224]
	.if \el == 0
	mrs	x21, sp_el0
	.else
	add	x21, sp, #288
	.endif
	stp	x30, x21, [sp, #240]
	mrs	x22, elr_el1
	mrs	x23, spsr_el1
	stp	x22, x23, [sp, #256]
	mov	x24, #-1
	stp	x0, x24, [sp, #272]
.endm

.macro load_regs el
	ldp	x22, x23, [sp, #256]
	msr	elr_el1, x22
	msr	spsr_el1, x23
	ldp	x30, x21, [sp, #240]
	.if \el == 0
	msr	sp_el0, x21
	.endif
	ldp	x0, x1, [sp, #0]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x19, [sp, #144]
	ldp	x20, x21, [sp, #160]
	ldp	x22, x23, [sp, #176]
	ldp	x24, x25, [sp, #192]
	ldp	x26, x27, [sp, #208]
	ldp	x28, x29, [sp, #224]
	add	sp, sp, #288
	eret
.endm

.macro vec name
	.balign 128
	b	\name
.endm

.text
.balign 2048
.globl vectors
vectors:
	vec bad_entry		/* EL1 ze stosem EL0: nie używamy */
	vec bad_entry
	vec bad_entry
	vec bad_entry
	vec el1_sync		/* błąd w samym jądrze */
	vec el1_irq
	vec bad_entry
	vec el1_serror
	vec el0_sync		/* wywołanie systemowe albo błąd programu */
	vec el0_irq
	vec bad_entry
	vec el0_serror
	vec el0_aarch32		/* programy 32-bitowe */
	vec el0_aarch32
	vec el0_aarch32
	vec el0_aarch32

bad_entry:
	ldr	x9, =_boot_stack_top
	mov	sp, x9
	save_regs 1
	mov	x0, sp
	mov	x1, #1
	b	kernel_fault

el1_sync:
	/* Gdy skończył się stos jądra, zapis rejestrów wywołałby błąd bez końca.
	 * Dlatego sprawdzamy to najpierw i w razie czego bierzemy stos awaryjny. */
	msr	tpidrro_el0, x0
	mov	x0, sp
	msr	tpidr_el1, x1
	ldr	x1, =kstack_low
	ldr	x1, [x1]
	sub	x0, x0, x1
	cmp	x0, #512
	mrs	x1, tpidr_el1
	mrs	x0, tpidrro_el0
	b.ge	1f
	ldr	x9, =_boot_stack_top
	mov	sp, x9
	save_regs 1
	mov	x0, sp
	mov	x1, #2
	b	kernel_fault
1:	save_regs 1
	mov	x0, sp
	mov	x1, #0
	b	kernel_fault

el1_serror:
	save_regs 1
	mov	x0, sp
	mov	x1, #3
	b	kernel_fault

el1_irq:
	save_regs 1
	bl	irq_dispatch
	load_regs 1

el0_sync:
	save_regs 0
	mov	x29, xzr
	mov	x0, sp
	mrs	x1, esr_el1
	mrs	x2, far_el1
	bl	user_sync
	b	ret_to_user

el0_irq:
	save_regs 0
	mov	x29, xzr
	bl	user_irq
	b	ret_to_user

el0_serror:
el0_aarch32:
	save_regs 0
	mov	x29, xzr
	mov	x0, sp
	bl	user_bad
	b	ret_to_user

.globl ret_to_user
ret_to_user:
	mov	x0, sp
	bl	exit_to_user
	load_regs 0

/* Pierwsze uruchomienie nowego zadania: x19 = funkcja jądra albo 0, x20 = argument. */
.globl ret_from_fork
ret_from_fork:
	bl	schedule_tail
	cbz	x19, ret_to_user
	mov	x0, x20
	blr	x19
	b	ret_to_user

/* Konsola ratunkowa: zapamiętuje miejsce (0) i wraca do niego (1). */
.globl rescue_save
rescue_save:
	stp	x19, x20, [x0, #0]
	stp	x21, x22, [x0, #16]
	stp	x23, x24, [x0, #32]
	stp	x25, x26, [x0, #48]
	stp	x27, x28, [x0, #64]
	mov	x9, sp
	stp	x29, x30, [x0, #80]
	str	x9, [x0, #96]
	mov	x0, #0
	ret
.globl rescue_jump
rescue_jump:
	ldp	x19, x20, [x0, #0]
	ldp	x21, x22, [x0, #16]
	ldp	x23, x24, [x0, #32]
	ldp	x25, x26, [x0, #48]
	ldp	x27, x28, [x0, #64]
	ldp	x29, x30, [x0, #80]
	ldr	x9, [x0, #96]
	mov	sp, x9
	mov	x0, #1
	ret

/* cpu_switch(struct cpu_context *prev, struct cpu_context *next) */
.globl cpu_switch
cpu_switch:
	stp	x19, x20, [x0, #0]
	stp	x21, x22, [x0, #16]
	stp	x23, x24, [x0, #32]
	stp	x25, x26, [x0, #48]
	stp	x27, x28, [x0, #64]
	mov	x9, sp
	stp	x29, x30, [x0, #80]
	str	x9, [x0, #96]
	ldp	x19, x20, [x1, #0]
	ldp	x21, x22, [x1, #16]
	ldp	x23, x24, [x1, #32]
	ldp	x25, x26, [x1, #48]
	ldp	x27, x28, [x1, #64]
	ldp	x29, x30, [x1, #80]
	ldr	x9, [x1, #96]
	mov	sp, x9
	ret

.arch_extension fp
.arch_extension simd
.globl fp_save
fp_save:
	stp	q0, q1, [x0, #0]
	stp	q2, q3, [x0, #32]
	stp	q4, q5, [x0, #64]
	stp	q6, q7, [x0, #96]
	stp	q8, q9, [x0, #128]
	stp	q10, q11, [x0, #160]
	stp	q12, q13, [x0, #192]
	stp	q14, q15, [x0, #224]
	stp	q16, q17, [x0, #256]
	stp	q18, q19, [x0, #288]
	stp	q20, q21, [x0, #320]
	stp	q22, q23, [x0, #352]
	stp	q24, q25, [x0, #384]
	stp	q26, q27, [x0, #416]
	stp	q28, q29, [x0, #448]
	stp	q30, q31, [x0, #480]
	mrs	x1, fpsr
	mrs	x2, fpcr
	add	x0, x0, #512
	stp	w1, w2, [x0]
	ret
.globl fp_load
fp_load:
	ldp	q0, q1, [x0, #0]
	ldp	q2, q3, [x0, #32]
	ldp	q4, q5, [x0, #64]
	ldp	q6, q7, [x0, #96]
	ldp	q8, q9, [x0, #128]
	ldp	q10, q11, [x0, #160]
	ldp	q12, q13, [x0, #192]
	ldp	q14, q15, [x0, #224]
	ldp	q16, q17, [x0, #256]
	ldp	q18, q19, [x0, #288]
	ldp	q20, q21, [x0, #320]
	ldp	q22, q23, [x0, #352]
	ldp	q24, q25, [x0, #384]
	ldp	q26, q27, [x0, #416]
	ldp	q28, q29, [x0, #448]
	ldp	q30, q31, [x0, #480]
	add	x0, x0, #512
	ldp	w1, w2, [x0]
	msr	fpsr, x1
	msr	fpcr, x2
	ret

/* Kopiowanie pamięci. memcpy(d, s, n), memset(d, c, n), clear_page(d) */
.globl memcpy
memcpy:
	mov	x3, x0
	subs	x2, x2, #64
	b.lo	2f
1:	ldp	x4, x5, [x1]
	ldp	x6, x7, [x1, #16]
	ldp	x8, x9, [x1, #32]
	ldp	x10, x11, [x1, #48]
	add	x1, x1, #64
	stp	x4, x5, [x3]
	stp	x6, x7, [x3, #16]
	stp	x8, x9, [x3, #32]
	stp	x10, x11, [x3, #48]
	add	x3, x3, #64
	subs	x2, x2, #64
	b.hs	1b
2:	add	x2, x2, #64
	cmp	x2, #8
	b.lo	4f
3:	ldr	x4, [x1], #8
	str	x4, [x3], #8
	sub	x2, x2, #8
	cmp	x2, #8
	b.hs	3b
4:	cbz	x2, 6f
5:	ldrb	w4, [x1], #1
	strb	w4, [x3], #1
	subs	x2, x2, #1
	b.ne	5b
6:	ret

.globl memset
memset:
	mov	x3, x0
	and	x1, x1, #0xff
	mov	x4, #0x0101010101010101
	mul	x1, x1, x4
1:	cmp	x2, #16
	b.lo	2f
	stp	x1, x1, [x3], #16
	sub	x2, x2, #16
	b	1b
2:	cbz	x2, 4f
3:	strb	w1, [x3], #1
	subs	x2, x2, #1
	b.ne	3b
4:	ret

/* Kod, który program wykonuje po powrocie z obsługi sygnału (rt_sigreturn). */
.balign 16
.globl sigtramp_start, sigtramp_end
sigtramp_start:
	mov	x8, #139
	svc	#0
sigtramp_end:
