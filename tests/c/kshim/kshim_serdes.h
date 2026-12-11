/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Awto / Daniel Tyrrell */
/* Host stand-ins for the kernel APIs modules/al_serdes_phy/alpine_serdes.c uses
 * (tests only). Every <linux/...> header it names forwards here (written by
 * tests/test_al_serdes.py). */
#ifndef KSHIM_SERDES_H
#define KSHIM_SERDES_H
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#ifndef __iomem
#define __iomem
#endif
#define BUG_ON(c) do { if (c) { fprintf(stderr, "BUG_ON: %s\n", #c); abort(); } } while (0)

/* WARN_ON counts: a test asserts that a bad group is reported, not used */
extern int k_warn_count;
#define WARN_ON(c) ({ int __c = !!(c); if (__c) k_warn_count++; __c; })

struct mutex { int locked; };
#define __MUTEX_INITIALIZER(n) { 0 }
static inline void mutex_lock(struct mutex *m) { BUG_ON(m->locked); m->locked = 1; }
static inline void mutex_unlock(struct mutex *m) { m->locked = 0; }
static inline int mutex_trylock(struct mutex *m)
{
	if (m->locked)
		return 0;
	m->locked = 1;
	return 1;
}

/* DT: one available node whose reg 0 maps to k_serdes_mem (k_dt_present = 0: no node) */
struct device_node { int unused; };
extern void *k_serdes_mem;
extern int k_dt_present;
static inline struct device_node *of_find_compatible_node(void *a, const char *b, const char *c)
{
	static struct device_node n;
	return k_dt_present ? &n : NULL;
}
static inline bool of_device_is_available(struct device_node *n) { return true; }
static inline void __iomem *of_iomap(struct device_node *n, int i) { return k_serdes_mem; }
static inline void iounmap(void __iomem *p) { (void)p; }

struct thermal_zone_device { int unused; };
#define IS_ERR(p) ((unsigned long)(p) >= (unsigned long)-4095)
static inline struct thermal_zone_device *thermal_zone_get_zone_by_name(const char *n)
{
	return (struct thermal_zone_device *)(long)-ENODEV;
}
static inline int thermal_zone_get_temp(struct thermal_zone_device *t, int *temp) { return -ENODEV; }
#define pr_warn_once(...) ((void)0)
#endif
