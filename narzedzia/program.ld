/* Układ programu z biblioteką musl. Zwykły układ tego konsolidatora jest dla urządzeń bez systemu i pomija
 * w pamięci nagłówki programu, a musl szuka ich przy starcie. */
ENTRY(_start)
PHDRS { naglowki PT_PHDR PHDRS; kod PT_LOAD FILEHDR PHDRS FLAGS(5); dane PT_LOAD FLAGS(6); tls PT_TLS; stos PT_GNU_STACK FLAGS(6); }
SECTIONS
{
	. = 0x400000 + SIZEOF_HEADERS;
	.init : { KEEP(*(SORT_NONE(.init))) } :kod
	.text : { *(.text .text.*) }
	.fini : { KEEP(*(SORT_NONE(.fini))) }
	.rodata : { *(.rodata .rodata.*) }
	.eh_frame : { KEEP(*(.eh_frame)) }
	. = ALIGN(4096);
	.tdata : { *(.tdata .tdata.*) } :dane :tls
	.tbss : { *(.tbss .tbss.*) } :dane :tls
	.init_array : { PROVIDE_HIDDEN(__init_array_start = .); KEEP(*(SORT(.init_array.*) .init_array)) PROVIDE_HIDDEN(__init_array_end = .); } :dane
	.fini_array : { PROVIDE_HIDDEN(__fini_array_start = .); KEEP(*(SORT(.fini_array.*) .fini_array)) PROVIDE_HIDDEN(__fini_array_end = .); }
	.data : { *(.data.rel.ro .data.rel.ro.*) *(.got) *(.got.plt) *(.data .data.*) }
	.bss : { *(.bss .bss.*) *(COMMON) }
	_end = .; PROVIDE(end = .);
	/DISCARD/ : { *(.comment) *(.note*) }
}
