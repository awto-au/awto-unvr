/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Awto / Daniel Tyrrell */
	.section .text.start, "ax"
	.global _start
_start:
	/* arm64 Image header so bootm/booti accepts it (image_size patched below) */
	b	_start_real
	.word	0
	.quad	0x02100000		/* text_offset: dram base 0 + 0x2100000 */
	.quad	__image_end - _start	/* image_size */
	.quad	0			/* flags: bit3 clear -> relocate to dram base + text_offset */
	.quad	0, 0, 0
	.word	0x644d5241		/* "ARM\x64" */
	.word	0
_start_real:
	mov	x19, x0
	ldr	x1, =__bss_start
	ldr	x2, =__bss_end
1:	cmp	x1, x2
	b.hs	2f
	str	xzr, [x1], #8
	b	1b
2:	ldr	x1, =core_stack
	add	x1, x1, #0x10000
	mov	sp, x1
	mov	x0, x19
	bl	boottest_main
	.global park
park:	wfe
	b	park

/* PSCI CPU_ON entry: MMU/caches off, x0 = &mbox[n].ctl; ctl[2] = stack top */
	.global sec_entry
sec_entry:
	mov	x19, x0
	ldr	x1, [x0, #16]
	mov	sp, x1
	mov	x0, x19
	bl	sec_main
	b	park

/* u64 smc_call(fn, a1, a2, a3) */
	.global smc_call
smc_call:
	smc	#0
	ret

/* void exc_vectors: 16 entries, index passed in x0 */
	.macro	vec idx
	.balign	0x80
	mov	x0, #\idx
	b	exc_common
	.endm
	.balign	0x800
	.global exc_vectors
exc_vectors:
	vec 0
	vec 1
	vec 2
	vec 3
	vec 4
	.balign	0x80
	b	irq_handler	/* 5: current EL SPx IRQ */
	.balign	0x80
	b	irq_handler	/* 6: current EL SPx FIQ (group 0 case) */
	vec 7
	vec 8
	vec 9
	vec 10
	vec 11
	vec 12
	vec 13
	vec 14
	vec 15
exc_common:
	mrs	x1, mpidr_el1
	and	x1, x1, #3
	ldr	x2, =exc_stack
	add	x2, x2, #0x4000
	sub	x2, x2, x1, lsl #12
	mov	sp, x2
	bl	exc_c
	b	park

/*
 * S8 timer IRQ handler (EL2h): disable CNTV, ack + EOI via ICC (group 1, else group 0),
 * count in irq_count[core] (INTID 27) or irq_count[4+core] (anything else). Uses x0-x2 only.
 */
	.macro	dbg ch
	ldr	x2, =0xfd883000
99:	ldr	w1, [x2, #0x14]
	tbz	w1, #5, 99b
	mov	w1, #\ch
	str	w1, [x2]
	.endm
irq_handler:
	stp	x0, x1, [sp, #-32]!
	str	x2, [sp, #16]
	dbg	'I'
	msr	cntv_ctl_el0, xzr
	isb
	mrs	x0, S3_0_C12_C12_0	/* ICC_IAR1_EL1 */
	dbg	'A'
	cmp	x0, #1020
	b.lo	1f
	dbg	'S'
	mrs	x0, S3_0_C12_C8_0	/* ICC_IAR0_EL1 */
	cmp	x0, #1020
	b.hs	3f
	msr	S3_0_C12_C8_1, x0	/* ICC_EOIR0_EL1 */
	b	2f
1:	msr	S3_0_C12_C12_1, x0	/* ICC_EOIR1_EL1 */
	dbg	'E'
2:	mrs	x1, mpidr_el1
	and	x1, x1, #3
	cmp	x0, #27
	mov	x2, #4
	csel	x2, xzr, x2, eq
	add	x1, x1, x2
	ldr	x2, =irq_count
	add	x2, x2, x1, lsl #3
	ldr	x0, [x2]
	add	x0, x0, #1
	str	x0, [x2]
3:	ldr	x2, [sp, #16]
	ldp	x0, x1, [sp], #32
	eret

/*
 * u64 wfi_test(iters, settle_ticks, seed, timer_ticks, taken)
 * wake_test shaped, but sleep = arm CNTV (tval) + WFI with DAIF.IF masked (cpu_do_idle).
 * Checks right after WFI (after the optional cntvct spin); taken != 0 then unmasks, takes
 * the IRQ in irq_handler, re-masks and checks again. Returns mismatching checks.
 */
	.macro	chk
	mov	x14, #0
	ror	x13, x11, #3
	eor	x13, x13, x19
	orr	x14, x14, x13
	ror	x13, x11, #7
	eor	x13, x13, x20
	orr	x14, x14, x13
	ror	x13, x11, #11
	eor	x13, x13, x21
	orr	x14, x14, x13
	ror	x13, x11, #17
	eor	x13, x13, x22
	orr	x14, x14, x13
	ror	x13, x11, #19
	eor	x13, x13, x23
	orr	x14, x14, x13
	ror	x13, x11, #23
	eor	x13, x13, x24
	orr	x14, x14, x13
	ror	x13, x11, #29
	eor	x13, x13, x25
	orr	x14, x14, x13
	ror	x13, x11, #31
	eor	x13, x13, x26
	orr	x14, x14, x13
	ror	x13, x11, #37
	eor	x13, x13, x27
	orr	x14, x14, x13
	ror	x13, x11, #41
	eor	x13, x13, x28
	orr	x14, x14, x13
	ror	x13, x11, #43
	eor	x13, x13, x29
	orr	x14, x14, x13
	ror	x13, x11, #47
	eor	x13, x13, x30
	orr	x14, x14, x13
	mov	x13, sp
	eor	x13, x13, x15
	orr	x14, x14, x13
	ldr	x13, [sp, #96]
	mvn	x16, x11
	eor	x13, x13, x16
	orr	x14, x14, x13
	cmp	x14, #0
	cinc	x10, x10, ne
	.endm

/* leaf like cpu_do_idle: dsb sy; wfi; ret (x30 from the caller's bl) */
idle_ret:
	dsb	sy
	wfi
	ret

	.global wfi_test
wfi_test:
	sub	sp, sp, #128
	stp	x29, x30, [sp, #0]
	stp	x19, x20, [sp, #16]
	stp	x21, x22, [sp, #32]
	stp	x23, x24, [sp, #48]
	stp	x25, x26, [sp, #64]
	stp	x27, x28, [sp, #80]
	mov	x9, x0
	mov	x10, #0
	mov	x11, x2
	mov	x12, x1
	mov	x8, x3
	mov	x17, x4
	movz	x18, #0x7c15
	movk	x18, #0x7f4a, lsl #16
	movk	x18, #0x79b9, lsl #32
	movk	x18, #0x9e37, lsl #48
	msr	daifset, #3
1:	cbz	x9, 9f
	sub	x9, x9, #1
	add	x11, x11, x18
	ror	x19, x11, #3
	ror	x20, x11, #7
	ror	x21, x11, #11
	ror	x22, x11, #17
	ror	x23, x11, #19
	ror	x24, x11, #23
	ror	x25, x11, #29
	ror	x26, x11, #31
	ror	x27, x11, #37
	ror	x28, x11, #41
	ror	x29, x11, #43
	ror	x30, x11, #47
	mvn	x13, x11
	str	x13, [sp, #96]
	mov	x15, sp
	msr	cntv_tval_el0, x8
	mov	x13, #1
	msr	cntv_ctl_el0, x13
	dsb	sy
	cmp	x17, #2
	b.eq	5f
	wfi
	b	6f
5:	bl	idle_ret
	ror	x30, x11, #47		/* bl clobbered x30; the ret after wfi is what is under test */
6:	cbz	x12, 3f
	isb
	mrs	x13, cntvct_el0
2:	isb
	mrs	x14, cntvct_el0
	sub	x14, x14, x13
	cmp	x14, x12
	b.lo	2b
3:	chk
	cmp	x17, #1
	b.ne	4f
	msr	daifclr, #3
	isb
	msr	daifset, #3
	chk
4:	msr	cntv_ctl_el0, xzr
	isb
	b	1b
9:	ldp	x29, x30, [sp, #0]
	ldp	x19, x20, [sp, #16]
	ldp	x21, x22, [sp, #32]
	ldp	x23, x24, [sp, #48]
	ldp	x25, x26, [sp, #64]
	ldp	x27, x28, [sp, #80]
	add	sp, sp, #128
	mov	x0, x10
	ret

/*
 * u64 wake_test(iters, settle_ticks, seed, sev)
 * Per iteration: known values in x19-x30 + canary at [sp+96], WFE sleep, then
 * every register, SP and the canary are checked. Returns mismatching iterations.
 */
	.global wake_test
wake_test:
	sub	sp, sp, #128
	stp	x29, x30, [sp, #0]
	stp	x19, x20, [sp, #16]
	stp	x21, x22, [sp, #32]
	stp	x23, x24, [sp, #48]
	stp	x25, x26, [sp, #64]
	stp	x27, x28, [sp, #80]
	mov	x9, x0
	mov	x10, #0
	mov	x11, x2
	mov	x12, x1
	mov	x17, x3
	movz	x18, #0x7c15
	movk	x18, #0x7f4a, lsl #16
	movk	x18, #0x79b9, lsl #32
	movk	x18, #0x9e37, lsl #48
1:	cbz	x9, 9f
	sub	x9, x9, #1
	add	x11, x11, x18
	ror	x19, x11, #3
	ror	x20, x11, #7
	ror	x21, x11, #11
	ror	x22, x11, #17
	ror	x23, x11, #19
	ror	x24, x11, #23
	ror	x25, x11, #29
	ror	x26, x11, #31
	ror	x27, x11, #37
	ror	x28, x11, #41
	ror	x29, x11, #43
	ror	x30, x11, #47
	mvn	x13, x11
	str	x13, [sp, #96]
	mov	x15, sp
	dsb	sy
	sevl
	wfe
	wfe
	cbz	x12, 3f
	isb
	mrs	x13, cntvct_el0
2:	isb
	mrs	x14, cntvct_el0
	sub	x14, x14, x13
	cmp	x14, x12
	b.lo	2b
3:	mov	x14, #0
	ror	x13, x11, #3
	eor	x13, x13, x19
	orr	x14, x14, x13
	ror	x13, x11, #7
	eor	x13, x13, x20
	orr	x14, x14, x13
	ror	x13, x11, #11
	eor	x13, x13, x21
	orr	x14, x14, x13
	ror	x13, x11, #17
	eor	x13, x13, x22
	orr	x14, x14, x13
	ror	x13, x11, #19
	eor	x13, x13, x23
	orr	x14, x14, x13
	ror	x13, x11, #23
	eor	x13, x13, x24
	orr	x14, x14, x13
	ror	x13, x11, #29
	eor	x13, x13, x25
	orr	x14, x14, x13
	ror	x13, x11, #31
	eor	x13, x13, x26
	orr	x14, x14, x13
	ror	x13, x11, #37
	eor	x13, x13, x27
	orr	x14, x14, x13
	ror	x13, x11, #41
	eor	x13, x13, x28
	orr	x14, x14, x13
	ror	x13, x11, #43
	eor	x13, x13, x29
	orr	x14, x14, x13
	ror	x13, x11, #47
	eor	x13, x13, x30
	orr	x14, x14, x13
	mov	x13, sp
	eor	x13, x13, x15
	orr	x14, x14, x13
	ldr	x13, [sp, #96]
	mvn	x16, x11
	eor	x13, x13, x16
	orr	x14, x14, x13
	cmp	x14, #0
	cinc	x10, x10, ne
	cbz	x17, 1b
	sev
	b	1b
9:	ldp	x29, x30, [sp, #0]
	ldp	x19, x20, [sp, #16]
	ldp	x21, x22, [sp, #32]
	ldp	x23, x24, [sp, #48]
	ldp	x25, x26, [sp, #64]
	ldp	x27, x28, [sp, #80]
	add	sp, sp, #128
	mov	x0, x10
	ret

/* void enter_el1(entry, sp_el1): EL2 -> EL1h, MMU state set up by the caller */
	.global enter_el1
enter_el1:
	msr	sp_el1, x1
	msr	elr_el2, x0
	mov	x2, #0x3c5
	msr	spsr_el2, x2
	isb
	eret
