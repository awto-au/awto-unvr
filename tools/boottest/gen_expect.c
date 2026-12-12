/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Awto / Daniel Tyrrell */
/* Host program: prints expect.h (known answers for the build's params.h). */
#define KERNELS_FP
#include <stdio.h>
#include "kernels.h"
#include "params.h"

int main(void)
{
	u64 x, y, fp[3];
	u32 vec[8];
	static v4u buf[VEC_SLOTS];

	s1_run(0, S1_ITERS, &x, &y);
	printf("static const u64 exp_s1[2] = { 0x%llxULL, 0x%llxULL };\n",
	       (unsigned long long)x, (unsigned long long)y);
	s1_run(0, S1N_ITERS, &x, &y);
	printf("static const u64 exp_s1n[2] = { 0x%llxULL, 0x%llxULL };\n",
	       (unsigned long long)x, (unsigned long long)y);
	printf("static const u64 exp_s6[4][2] = {\n");
	for (int c = 0; c < 4; c++) {
		s1_run(c, S6_S1_ITERS, &x, &y);
		printf("\t{ 0x%llxULL, 0x%llxULL },\n", (unsigned long long)x,
		       (unsigned long long)y);
	}
	printf("};\n");
	s4_fp_run(S4_FP_ITERS, fp);
	printf("static const u64 exp_fp[3] = { 0x%llxULL, 0x%llxULL, 0x%llxULL };\n",
	       (unsigned long long)fp[0], (unsigned long long)fp[1],
	       (unsigned long long)fp[2]);
	s4_vec_run(S4_VEC_ITERS, buf, vec);
	printf("static const u32 exp_vec[8] = {");
	for (int i = 0; i < 8; i++)
		printf(" 0x%x,", vec[i]);
	printf(" };\n");
	return 0;
}
