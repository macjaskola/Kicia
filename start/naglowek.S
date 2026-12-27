/* Nagłówek pliku .EFI pisany ręcznie: konsolidator, którego używamy, robi tylko pliki linuksowe.
 * UEFI rozumie format PE, ten sam co programy .exe. Plik na dysku wygląda dokładnie tak jak w pamięci. */
.section .head, "ax"
.globl _pe
_pe:	.ascii	"MZ"
	.zero	58
	.long	pe - _pe
pe:	.ascii	"PE\0\0"
	.short	0xaa64, 2			/* ARM64, dwie części: kod i dane */
	.long	0, 0, 0
	.short	opt_end - opt, 0x0206		/* program, bez informacji dla debuggera */
opt:	.short	0x20b, 0
	.long	_text_size, _data_file, 0
	.long	wejscie - _pe, _text - _pe
	.quad	0				/* adres startowy: dowolny, kod nie zależy od miejsca */
	.long	4096, 512
	.short	0, 0, 0, 0, 0, 0
	.long	0, _koniec - _pe, _text - _pe, 0
	.short	10, 0				/* 10 = program uruchamiany przez UEFI */
	.quad	0, 0, 0, 0
	.long	0, 6
	.quad	0, 0, 0, 0, 0, 0
opt_end:
	.ascii	".text\0\0\0"
	.long	_text_size, _text - _pe, _text_size, _text - _pe, 0, 0, 0, 0x60000020
	.ascii	".data\0\0\0"
	.long	_data_size, _dane - _pe, _data_file, _dane - _pe, 0, 0, 0, 0xc0000040

.text
.globl wejscie, skok
wejscie:
	b	efi_main

/* skok(opis sprzętu, adres jądra): wyłącza pamięć wirtualną i podręczną, potem oddaje sterowanie jądru.
 * Od wyłączenia pamięci podręcznej nie wolno używać stosu. */
	.balign	64
skok:
	mov	x19, x0
	mov	x20, x1
	mrs	x2, CurrentEL
	cmp	x2, #8
	b.eq	2f
	mrs	x3, sctlr_el1
	bic	x3, x3, #1			/* pamięć wirtualna */
	bic	x3, x3, #4			/* pamięć podręczna danych */
	bic	x3, x3, #0x1000			/* i kodu */
	msr	sctlr_el1, x3
	b	3f
2:	mrs	x3, sctlr_el2
	bic	x3, x3, #1			/* pamięć wirtualna */
	bic	x3, x3, #4			/* pamięć podręczna danych */
	bic	x3, x3, #0x1000			/* i kodu */
	msr	sctlr_el2, x3
3:	isb
	ic	iallu
	dsb	sy
	isb
	mov	x0, x19
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x20
