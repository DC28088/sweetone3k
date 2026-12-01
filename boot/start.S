/*
 * SweetOne3K entry. Qualcomm ABL accepts an arm64 Image header and enters at EL1 with the MMU and D-cache off,
 * x0 = physical address of the live FDT. The image runs wherever ABL places it: all addressing is PC-relative.
 */
	.section .text.head, "ax"
	.globl	_head
_head:
	b	_start			/* code0 */
	.long	0			/* code1 */
	.quad	0			/* text_offset */
	.quad	_image_size		/* image_size: linked at 0, so this is the size including .bss */
	.quad	0xa			/* flags: little endian, 4K pages, place anywhere */
	.quad	0
	.quad	0
	.quad	0
	.ascii	"ARM\x64"		/* magic */
	.long	0

	.text
	.globl	_start
_start:
	msr	daifset, #0xf
	mov	x19, x0
	adr	x1, vectors
	msr	vbar_el1, x1
	isb
	adrp	x1, boot_stack_top
	add	x1, x1, :lo12:boot_stack_top
	mov	sp, x1
	adrp	x1, __bss_start
	add	x1, x1, :lo12:__bss_start
	adrp	x2, __bss_end
	add	x2, x2, :lo12:__bss_end
1:	cmp	x1, x2
	b.hs	2f
	str	xzr, [x1], #8
	b	1b
2:	mov	x0, x19
	bl	main
3:	wfe
	b	3b

/* PSCI CPU_ON target: x0 = context id = cpu index 0..7. */
	.globl	secondary_entry
secondary_entry:
	msr	daifset, #0xf
	adr	x1, vectors
	msr	vbar_el1, x1
	isb
	adrp	x1, sec_stacks
	add	x1, x1, :lo12:sec_stacks
	and	x0, x0, #7
	add	x2, x0, #1
	lsl	x2, x2, #12
	add	sp, x1, x2
	bl	secondary_main
4:	wfe
	b	4b

.macro	vent n
	.align	7
	mov	x0, #\n
	b	exc_common
.endm

	.align	11
	.globl	vectors
vectors:
	vent 0
	vent 1
	vent 2
	vent 3
	vent 4
	vent 5
	vent 6
	vent 7
	vent 8
	vent 9
	vent 10
	vent 11
	vent 12
	vent 13
	vent 14
	vent 15

exc_common:
	mrs	x1, esr_el1
	mrs	x2, elr_el1
	mrs	x3, far_el1
	mrs	x4, spsr_el1
	mrs	x5, mpidr_el1
	bl	exception
5:	wfe
	b	5b

	.bss
	.align	12
boot_stack:
	.space	16384
	.globl	boot_stack_top
boot_stack_top:
	.globl	sec_stacks
sec_stacks:
	.space	4096 * 8
