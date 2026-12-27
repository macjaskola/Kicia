/* Jądro leży fizycznie pod 0x40200000, a widzi siebie w górnej połowie adresów. */
ENTRY(_start)
PHDRS { text PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); }
SECTIONS
{
	. = 0xffffff8040200000;
	_image_start = .;
	.text : { KEEP(*(.head.text)) *(.text .text.*) } :text
	. = ALIGN(4096);
	_text_end = .;
	.rodata : { *(.rodata .rodata.*) . = ALIGN(8); } :data
	. = ALIGN(4096);
	_rodata_end = .;
	.data : { *(.data .data.*) } :data
	.nazwy : { *(.nazwy) } :data	/* musi być za kodem: dokłada się przy drugim łączeniu i nie może go przesunąć */
	. = ALIGN(16);
	_file_end = .;
	.bss (NOLOAD) : { _bss_start = .; *(.bss .bss.*) *(COMMON) . = ALIGN(4096);
		_boot_stack = .; . += 16384; _boot_stack_top = .; _boot_pgd = .; . += 4096; } :data
	. = ALIGN(4096);
	_bss_end = .;
	_image_end = .;
	_image_size = ABSOLUTE(_image_end - _image_start);
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.ARM.*) }
}
