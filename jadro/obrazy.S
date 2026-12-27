/* Kicia - gotowe dane w obrazie jądra: znaki konsoli i logo (opis w czcionka.h i logo.h). */
.section .rodata
.balign 8
.globl font_data
font_data:
	.incbin "czcionka.bin"
.balign 8
.globl logo_data
logo_data:
	.incbin "logo.bin"
