/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * HAL platform types for the freestanding DDR retrain SRAM stage (#393).
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */
#ifndef __PLAT_TYPES_H__
#define __PLAT_TYPES_H__

#include <stddef.h>
#include <stdint.h>

typedef int al_bool;
#define AL_TRUE		1
#define AL_FALSE	0

typedef uint64_t al_phys_addr_t;

#define PLAT_ARCH_IS_LITTLE()	AL_TRUE

#endif /* __PLAT_TYPES_H__ */
