/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * DDR retrain SRAM stage entry (#393). Entered from awto-uboot with MMU and
 * D-cache off, at the link address. Header layout: ddrtrain_params.h.
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */

	.section .text.head, "ax"
	.globl	_head
_head:
	b	_start
	.balign	8
	.word	0x54445741		/* +0x08 DDRTRAIN_HDR_MAGIC */
	.word	0
	.quad	_head			/* +0x10 link base */
	.quad	__image_end - _head	/* +0x18 bytes to copy */
	.quad	__mem_end - _head	/* +0x20 footprint incl. bss + stack */
	.balign	0x40
	.globl	stage_params
stage_params:				/* +0x40, written by U-Boot after the copy */
	.space	0x80

_start:
	msr	daifset, #0xf
	adr	x0, stage_vectors
	mrs	x1, CurrentEL
	cmp	x1, #(2 << 2)
	b.ne	1f
	msr	vbar_el2, x0
	ic	iallu
	dsb	sy
	isb
	mrs	x2, sctlr_el2
	orr	x2, x2, #(1 << 12)	/* I-cache on; MMU off bounds speculation to the page */
	msr	sctlr_el2, x2
	b	2f
1:	msr	vbar_el1, x0
	ic	iallu
	dsb	sy
	isb
	mrs	x2, sctlr_el1
	orr	x2, x2, #(1 << 12)
	msr	sctlr_el1, x2
2:	isb
	ldr	x0, =__bss_start
	ldr	x1, =__bss_end
3:	cmp	x0, x1
	b.hs	4f
	str	xzr, [x0], #8
	b	3b
4:	ldr	x0, =__stack_top
	mov	sp, x0
	bl	stage_main
5:	wfi
	b	5b

/* Any exception: report it, then the watchdog resets (DRAM-resident handlers are gone). */
	.balign	2048
stage_vectors:
	.irp	n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
	.balign	0x80
	mov	x0, #\n
	b	vec_common
	.endr

vec_common:
	ldr	x1, =__stack_top
	mov	sp, x1
	bl	stage_exception
6:	wfi
	b	6b
