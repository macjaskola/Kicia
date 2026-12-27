/* Układ małych programów: nagłówki ELF są w pierwszym segmencie, więc AT_PHDR na coś wskazuje. */
ENTRY(_start)
PHDRS { kod PT_LOAD FILEHDR PHDRS FLAGS(5); dane PT_LOAD FLAGS(6); stos PT_GNU_STACK FLAGS(6); }
SECTIONS
{
	. = 0x400000 + SIZEOF_HEADERS;
	.text : { *(.text .text.*) } :kod
	.rodata : { *(.rodata .rodata.*) } :kod
	. = ALIGN(4096);
	.data : { *(.data .data.*) } :dane
	.bss : { *(.bss .bss.*) *(COMMON) } :dane
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
