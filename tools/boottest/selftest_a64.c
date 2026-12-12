/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Awto / Daniel Tyrrell */
/* Linux-user aarch64 (qemu-user) check: kernels vs expect.h. Exit code = failing check count. */
#define KERNELS_FP
#include "kernels.h"
#include "params.h"
#include "expect.h"

static int run(void)
{
	u64 x, y, fp[3];
	u32 vec[8];
	static v4u buf[VEC_SLOTS] __attribute__((aligned(16)));
	int bad = 0;

	s1_run(0, S1_ITERS, &x, &y);
	bad += x != exp_s1[0] || y != exp_s1[1];
	s1_run(0, S1N_ITERS, &x, &y);
	bad += x != exp_s1n[0] || y != exp_s1n[1];
	for (int c = 0; c < 4; c++) {
		s1_run(c, S6_S1_ITERS, &x, &y);
		bad += x != exp_s6[c][0] || y != exp_s6[c][1];
	}
	s4_fp_run(S4_FP_ITERS, fp);
	for (int i = 0; i < 3; i++)
		bad += fp[i] != exp_fp[i];
	s4_vec_run(S4_VEC_ITERS, buf, vec);
	for (int i = 0; i < 8; i++)
		bad += vec[i] != exp_vec[i];
	return bad;
}

void _start(void)
{
	register long x0 __asm__("x0") = run();
	register long x8 __asm__("x8") = 93;

	__asm__ volatile("svc 0" ::"r"(x0), "r"(x8));
	for (;;)
		;
}
