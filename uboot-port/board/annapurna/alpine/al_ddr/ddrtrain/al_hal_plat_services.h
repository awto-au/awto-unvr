/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * HAL platform shim for the freestanding DDR retrain SRAM stage (#393).
 * Same contract as the U-Boot shim (hal/al_hal_plat_contract.h); backed by
 * stage_lib (UART printf, arch-counter delays). MMU is off: plain volatile
 * accesses are Device-nGnRnE, so no explicit barriers are needed per access.
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */
#ifndef __PLAT_SERVICES_H__
#define __PLAT_SERVICES_H__

#include <stddef.h>
#include <stdint.h>
#include "stage_lib.h"

#ifndef EIO
#define EIO		5
#define ENOMEM		12
#define EINVAL		22
#define ETIME		62
#define ETIMEDOUT	110
#endif

#define al_reg_read8(l)		(*(volatile uint8_t *)(l))
#define al_reg_read16(l)	(*(volatile uint16_t *)(l))
#define al_reg_read32(l)	(*(volatile uint32_t *)(l))
#define al_reg_read64(l)	(*(volatile uint64_t *)(l))
#define al_reg_read32_relaxed(l)	al_reg_read32(l)

#define al_reg_write8(l, v)	(*(volatile uint8_t *)(l) = (v))
#define al_reg_write16(l, v)	(*(volatile uint16_t *)(l) = (v))
#define al_reg_write32(l, v)	(*(volatile uint32_t *)(l) = (v))
#define al_reg_write64(l, v)	(*(volatile uint64_t *)(l) = (v))
#define al_reg_write32_relaxed(l, v)	al_reg_write32(l, v)

#define al_print(...)		st_printf(__VA_ARGS__)
#define al_err(...)		st_printf(__VA_ARGS__)
#define al_warn(...)		st_printf(__VA_ARGS__)
#define al_info(...)		st_printf(__VA_ARGS__)
#define al_dbg(...)		do { } while (0)
#define al_sprintf(...)		st_sprintf(__VA_ARGS__)

#define al_assert(COND)							\
	do {								\
		if (!(COND))						\
			st_printf("%s:%d:%s: assert failed: (%s)\n",	\
				  __FILE__, __LINE__, __func__, #COND);	\
	} while (0)

#define al_assert_msg(COND, ...)					\
	do {								\
		if (!(COND)) {						\
			st_printf("%s:%d:%s: assert failed: (%s)\n",	\
				  __FILE__, __LINE__, __func__, #COND);	\
			st_printf(__VA_ARGS__);				\
		}							\
	} while (0)

#define al_assert_fatal(COND)						\
	do {								\
		if (!(COND)) {						\
			st_printf("%s:%d:%s: FATAL assert: (%s)\n",	\
				  __FILE__, __LINE__, __func__, #COND);	\
			st_hang();					\
		}							\
	} while (0)

#define AL_PLAT_BARRIERS_PROVIDED
static inline void al_data_memory_barrier(void)
{
	asm volatile("dsb sy" : : : "memory");
}

static inline void al_local_data_memory_barrier(void)
{
	asm volatile("dmb ish" : : : "memory");
}

static inline void al_smp_data_memory_barrier(void)
{
	asm volatile("dmb ish" : : : "memory");
}

static inline void al_smp_write_data_memory_barrier(void)
{
	asm volatile("dmb ishst" : : : "memory");
}

#define al_udelay(u)		st_udelay(u)
#define al_msleep(m)		st_udelay((m) * 1000)

#define swap16_to_le(x)		(x)
#define swap32_to_le(x)		(x)
#define swap64_to_le(x)		(x)
#define swap16_from_le(x)	(x)
#define swap32_from_le(x)	(x)
#define swap64_from_le(x)	(x)
#define swap16_to_be(x)		__builtin_bswap16(x)
#define swap32_to_be(x)		__builtin_bswap32(x)
#define swap64_to_be(x)		__builtin_bswap64(x)
#define swap16_from_be(x)	__builtin_bswap16(x)
#define swap32_from_be(x)	__builtin_bswap32(x)
#define swap64_from_be(x)	__builtin_bswap64(x)

#define al_memset(p, val, cnt)	memset(p, val, cnt)
#define al_memcpy(d, s, cnt)	memcpy(d, s, cnt)
#define al_memcmp(p1, p2, cnt)	memcmp(p1, p2, cnt)
#define al_strcmp(s1, s2)	strcmp(s1, s2)
#define al_popcount(x)		__builtin_popcount(x)

#define al_get_cpu_id()		0
#define al_get_cluster_id()	0

/* Linux idioms the shared HAL uses outside the contract (required by it). */
#define pr_err(...)	st_printf(__VA_ARGS__)
#define pr_warn(...)	st_printf(__VA_ARGS__)
#define pr_info(...)	st_printf(__VA_ARGS__)
#define pr_debug(...)	do { } while (0)
#ifndef fallthrough
#define fallthrough	__attribute__((__fallthrough__))
#endif
#ifndef __must_check
#define __must_check	__attribute__((warn_unused_result))
#endif

#include "al_hal_plat_contract.h"

#endif /* __PLAT_SERVICES_H__ */
