/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Handoff between the awto-uboot `ddrtrain` command and the SRAM stage (#393).
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 * Plain C types only: included by U-Boot and by the freestanding stage.
 */
#ifndef DDRTRAIN_PARAMS_H
#define DDRTRAIN_PARAMS_H

/* Image header (start.S): +0x08 magic, +0x10 link base, +0x18 image bytes, +0x20 footprint. */
#define DDRTRAIN_HDR_MAGIC	0x54445741U	/* "AWDT" */
#define DDRTRAIN_HDR_MAGIC_OFF	0x08
#define DDRTRAIN_HDR_BASE_OFF	0x10
#define DDRTRAIN_HDR_IMAGE_OFF	0x18
#define DDRTRAIN_HDR_MEM_OFF	0x20
#define DDRTRAIN_PARAMS_OFF	0x40

#define DDRTRAIN_PARAMS_MAGIC	0x44445254U	/* "DDRT" */
#define DDRTRAIN_FLAG_HOLD	0x1		/* end: stop the SP805 and spin, no reset */

struct ddrtrain_params {
	unsigned int magic;
	unsigned int rate;		/* 1866 / 2133 / 2400 */
	unsigned int flags;
	unsigned int wdt_hz;		/* SP805 WDOGCLK, measured by U-Boot */
	unsigned int wdt_stall_ms;	/* reset after this long without a pet */
	unsigned int memtest_mib;
	unsigned long long memtest_base;
};

#endif
