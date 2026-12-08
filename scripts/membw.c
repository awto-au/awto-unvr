// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Awto / Daniel Tyrrell
// STREAM-like DRAM bandwidth: read / write / copy, N threads. Built on the box by clock-bench.py --mem (#393).
// usage: membw THREADS  -> "membw threads=N read=MB/s write=MB/s copy=MB/s" (best of ITER, MB = 1e6 B; copy counts read+write)
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define ARR_BYTES (32UL << 20)	/* per array per thread: far above the 2 MiB L2 */
#define ITER 6

static uint64_t sink;
static pthread_barrier_t bar;

struct job {
	uint64_t *a, *b;
	double best[3];
};

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static void *run(void *p)
{
	struct job *j = p;
	size_t n = ARR_BYTES / 8, i;
	int it, k;

	for (i = 0; i < n; i++) {
		j->a[i] = i;
		j->b[i] = 0;
	}
	for (it = 0; it < ITER; it++) {
		for (k = 0; k < 3; k++) {
			double t0, dt;
			uint64_t s = 0;

			pthread_barrier_wait(&bar);
			t0 = now();
			if (k == 0)
				for (i = 0; i < n; i++)
					s += j->a[i];
			else if (k == 1)
				for (i = 0; i < n; i++)
					j->b[i] = i + it;
			else
				for (i = 0; i < n; i++)
					j->b[i] = j->a[i];
			dt = now() - t0;
			__atomic_fetch_add(&sink, s, __ATOMIC_RELAXED);
			if (it && (j->best[k] == 0 || dt < j->best[k]))
				j->best[k] = dt;	/* iteration 0 = warm-up */
		}
	}
	return NULL;
}

int main(int argc, char **argv)
{
	int nt = argc > 1 ? atoi(argv[1]) : 1, t, k;
	pthread_t th[16];
	struct job jb[16] = { 0 };
	double mb[3] = { 0 };

	if (nt < 1 || nt > 16)
		return 2;
	pthread_barrier_init(&bar, NULL, nt);
	for (t = 0; t < nt; t++) {
		jb[t].a = aligned_alloc(4096, ARR_BYTES);
		jb[t].b = aligned_alloc(4096, ARR_BYTES);
		pthread_create(&th[t], NULL, run, &jb[t]);
	}
	for (t = 0; t < nt; t++)
		pthread_join(th[t], NULL);
	for (t = 0; t < nt; t++)
		for (k = 0; k < 3; k++)
			mb[k] += (k == 2 ? 2.0 : 1.0) * ARR_BYTES / jb[t].best[k] / 1e6;
	printf("membw threads=%d read=%.0f write=%.0f copy=%.0f sink=%llu\n", nt, mb[0], mb[1], mb[2],
	       (unsigned long long)(sink & 1));
	return 0;
}
