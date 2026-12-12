/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Awto / Daniel Tyrrell */
/*
 * Known-answer kernels, built for the target AND the host (gen_expect.c).
 * Host run produces the expected values; no FP contraction anywhere.
 */
#ifndef KERNELS_H
#define KERNELS_H
#include <stdint.h>

typedef uint64_t u64;
typedef uint32_t u32;

#define VEC_SLOTS 256
#define BARRIER(v) __asm__ volatile("" : "+r"(v))

static inline void s1_run(u64 seed, u64 iters, u64 *ox, u64 *oy)
{
	u64 x = 0x123456789abcdef1ULL ^ seed, y = 0xfedcba9876543210ULL + seed;

	for (u64 i = 0; i < iters; i++) {
		x = x * 0x9E3779B97F4A7C15ULL + i;
		y ^= x >> 17;
		y = y * 0xBF58476D1CE4E5B9ULL + (y << 5);
		y += x / ((u32)y | 1);
		x ^= (x << 13) | (x >> 51);
		x += (u64)((u32)x * (u32)y);
		x ^= (u64)__builtin_clzll(y | 1) * 0x0101010101010101ULL;
		y = __builtin_bswap64(y) ^ x;
		BARRIER(x);
		BARRIER(y);
	}
	*ox = x;
	*oy = y;
}

#ifdef KERNELS_FP
#ifdef __aarch64__
#define FBARRIER(v) __asm__ volatile("" : "+w"(v))
#else
#define FBARRIER(v) __asm__ volatile("" : "+x"(v))
#endif

/* out[0..1] = bits of the two doubles, out[2] = float bits packed (f | g << 32) */
static inline void s4_fp_run(u64 iters, u64 out[3])
{
	double a = 1.0, b = 0.5;
	float f = 1.0f, g = 0.25f;

	for (u64 i = 0; i < iters; i++) {
		a = a * 1.0000001 + b;
		a = a / 1.0000002;
		b = __builtin_sqrt(b * b + 1.0);
		f = f * 1.0001f + g;
		f = f / 1.0002f;
		g = __builtin_sqrtf(g * g * 0.5f + 1.0f);
		FBARRIER(a);
		FBARRIER(b);
		FBARRIER(f);
		FBARRIER(g);
	}
	union { double d; u64 u; } ua = { a }, ub = { b };
	union { float f; u32 u; } uf = { f }, ug = { g };

	out[0] = ua.u;
	out[1] = ub.u;
	out[2] = (u64)uf.u | ((u64)ug.u << 32);
}

typedef u32 v4u __attribute__((vector_size(16)));

/* buf: VEC_SLOTS * 16 bytes, 16-aligned, zeroed. out[0..3] acc, out[4..7] checksum */
static inline void s4_vec_run(u64 iters, v4u *buf, u32 out[8])
{
	v4u acc = { 1, 2, 3, 4 };
	v4u sum = { 0, 0, 0, 0 };
	const v4u m = { 0x01000193, 0x9e3779b1, 0x85ebca6b, 0xc2b2ae35 };
	const v4u k = { 0x27d4eb2f, 0x165667b1, 0xd3a2646c, 0xfd7046c5 };

	for (u64 i = 0; i < iters; i++) {
		v4u t = acc * m + k;

		t ^= t >> 15;
		*(volatile v4u *)&buf[i & (VEC_SLOTS - 1)] = t;
		acc = t + *(volatile v4u *)&buf[(i + 1) & (VEC_SLOTS - 1)];
		sum ^= acc;
	}
	for (int j = 0; j < 4; j++) {
		out[j] = acc[j];
		out[4 + j] = sum[j];
	}
}
#endif /* KERNELS_FP */
#endif
