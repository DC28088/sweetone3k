/* Linked at 0 and run wherever ABL loads the image (PC-relative code only). */
ENTRY(_head)
SECTIONS
{
	. = 0;
	.text : { KEEP(*(.text.head)) *(.text .text.*) }
	.rodata : ALIGN(16) { *(.rodata .rodata.*) }
	.data : ALIGN(16) { *(.data .data.*) }
	/* PIE link: R_AARCH64_RELATIVE fixups, applied by boot/start.S before any C code runs. */
	.rela.dyn : ALIGN(8) { __rela_start = .; *(.rela.dyn) *(.rela.*) __rela_end = .; }
	.dynamic : ALIGN(8) { *(.dynamic) }
	.dynsym : { *(.dynsym) }
	.dynstr : { *(.dynstr) }
	.hash : { *(.hash) *(.gnu.hash) }
	. = ALIGN(16);
	__bss_start = .;
	.bss : { *(.bss .bss.*) *(COMMON) }
	. = ALIGN(4096);
	__bss_end = .;
	_end = .;
	_image_size = ABSOLUTE(_end);	/* not relocated: the header field ABL reads */
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.interp) }
}
