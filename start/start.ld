/* Program startowy UEFI: układ w pamięci taki sam jak w pliku. */
ENTRY(wejscie)
SECTIONS
{
	. = 0;
	.head : { KEEP(*(.head)) }
	. = ALIGN(4096); _text = .;
	.text : { *(.text .text.*) *(.rodata .rodata.*) . = ALIGN(4096); }
	_dane = .; _text_size = ABSOLUTE(_dane - _text);
	.data : { *(.data .data.*) . = ALIGN(512); }
	_dane_koniec = .; _data_file = ABSOLUTE(_dane_koniec - _dane);
	.bss : { *(.bss .bss.*) *(COMMON) . = ALIGN(4096); }
	_koniec = .; _data_size = ABSOLUTE(_koniec - _dane);
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.ARM.*) }
}
