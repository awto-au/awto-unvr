// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Awto / Daniel Tyrrell
// crc32c speed with the ARMv8 CRC32 instruction: 1-lane (latency bound) and 3-lane (throughput ceiling, lanes not combined).
// Built on the box: gcc -O3 -march=armv8-a+crc -o /root/crc32c-bench crc32c-bench.c; usage: crc32c-bench [BYTES] (default 256 KiB, L2-resident)
#include <arm_acle.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static uint32_t crc1(const uint64_t *p, size_t n)
{
	uint32_t c = ~0u;

	for (size_t i = 0; i < n; i++)
		c = __crc32cd(c, p[i]);
	return c;
}

static uint32_t crc3(const uint64_t *p, size_t n)
{
	uint32_t a = ~0u, b = ~0u, c = ~0u;
	size_t k = n / 3;

	for (size_t i = 0; i < k; i++) {
		a = __crc32cd(a, p[i]);
		b = __crc32cd(b, p[k + i]);
		c = __crc32cd(c, p[2 * k + i]);
	}
	return a ^ b ^ c;
}

int main(int argc, char **argv)
{
	size_t bytes = argc > 1 ? strtoul(argv[1], 0, 0) : 256 << 10;
	size_t n = bytes / 8;
	uint64_t *buf = aligned_alloc(64, bytes);
	volatile uint32_t sink = 0;
	double best1 = 0, best3 = 0;

	for (size_t i = 0; i < n; i++)
		buf[i] = i * 0x9e3779b97f4a7c15ull;
	for (int it = 0; it < 6; it++) {	/* ~0.2 s each at these sizes: 1.2 s total per variant */
		double t = now();
		int reps = (int)((64UL << 20) / bytes) + 1;

		for (int r = 0; r < reps; r++)
			sink = crc1(buf, n);
		double m1 = (double)bytes * reps / (now() - t) / 1e6;

		t = now();
		for (int r = 0; r < reps; r++)
			sink = crc3(buf, n);
		double m3 = (double)bytes * reps / (now() - t) / 1e6;

		if (m1 > best1)
			best1 = m1;
		if (m3 > best3)
			best3 = m3;
	}
	printf("crc32c bytes=%zu 1lane=%.0f MB/s 3lane=%.0f MB/s\n", bytes, best1, best3);
	return 0;
}
