/* Linked at 0 and run wherever ABL loads the image (PC-relative code only). */
ENTRY(_head)
SECTIONS
{
	. = 0;
	.text : { KEEP(*(.text.head)) *(.text .text.*) }
	.rodata : ALIGN(16) { *(.rodata .rodata.*) }
	.data : ALIGN(16) { *(.data .data.*) }
	. = ALIGN(16);
	__bss_start = .;
	.bss : { *(.bss .bss.*) *(COMMON) }
	. = ALIGN(4096);
	__bss_end = .;
	_end = .;
	_image_size = _end;
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
