/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Minimal LZMA-alone decoder for the DDR retrain stage (#393): decodes straight
 * into the output buffer (no separate dictionary), work area supplied by the caller.
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */
#ifndef DDRTRAIN_LZMA_DEC_H
#define DDRTRAIN_LZMA_DEC_H

#include <stddef.h>
#include <stdint.h>

/* lc=3 lp=0 pb=2 only (scripts/ddrtrain_stage.py compresses with these). */
#define LZMA_WORK_BYTES		(20 * 1024)

/* src = 13-byte .lzma header + stream. Returns 0 and fills dst[0..dstlen), or -1.
 * pet (optional) runs every 64 KiB of output. */
int lzma_decode(uint8_t *dst, size_t dstlen, const uint8_t *src, size_t srclen, void *work,
		void (*pet)(void));

#endif
