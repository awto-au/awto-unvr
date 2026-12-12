/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Awto / Daniel Tyrrell */
/* S4 kernels: the only file built without -mgeneral-regs-only. */
#define KERNELS_FP
#include "kernels.h"

void s4_fp(u64 iters, u64 out[3])
{
	s4_fp_run(iters, out);
}

void s4_vec(u64 iters, void *buf, u32 out[8])
{
	s4_vec_run(iters, (v4u *)buf, out);
}
