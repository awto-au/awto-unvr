/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Awto / Daniel Tyrrell */
/* Completion re-check after a NAPI poll unmasks its vector (#418).
 * Header-only so tests/c/al_eth_recheck_host.c can build it without the driver.
 */
#ifndef AL_ETH_RECHECK_H
#define AL_ETH_RECHECK_H

#include "al_hal_udma.h"

/* RX: next completion descriptor already written by the engine (memory read) */
static inline bool al_eth_rx_comp_pending(struct al_udma_q *q)
{
	volatile union al_udma_cdesc *c = q->comp_head_ptr;

	return al_udma_new_cdesc(q, swap32_from_le(c->al_desc_comp_tx.ctrl_meta)) == AL_TRUE;
}

/* TX: crhp is a register, so only read it while descriptors are in flight */
static inline bool al_eth_tx_comp_pending(struct al_udma_q *q, bool inflight)
{
	return inflight && al_udma_cdesc_get_all(q, NULL) != 0;
}

/* Called after napi_complete() + unmask; schedule is a no-op if already SCHED */
static inline bool al_eth_vector_recheck(struct napi_struct *napi, bool pending,
					 u64 *repolls)
{
	if (!pending)
		return false;
	(*repolls)++;
	napi_schedule(napi);
	return true;
}

#endif
