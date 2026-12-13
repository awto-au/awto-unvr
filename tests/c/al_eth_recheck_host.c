// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Awto / Daniel Tyrrell
/* Host harness for modules/al_eth/al_eth_recheck.h (built by tests/test_al_eth_recheck.py).
 * Real HAL inline accessors; fake napi and a fake crhp register. argv[1] = case. */
#include <string.h>

struct napi_struct { int scheduled; };
static void napi_schedule(struct napi_struct *n) { n->scheduled++; }

#include "al_eth_recheck.h"

static uint32_t fake_crhp;
uint32_t host_dma_rd32(const volatile void *a) { (void)a; return fake_crhp; }
void host_dma_wr32(volatile void *a, uint32_t v) { (void)a; (void)v; }

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

#define RING 8
static union al_udma_cdesc cring[RING];
static struct al_udma_q q;

static void setup(void)
{
	memset(cring, 0, sizeof(cring));
	memset(&q, 0, sizeof(q));
	q.comp_ring_id = 1;
	q.size_mask = RING - 1;
	q.comp_head_ptr = &cring[3];
	q.next_cdesc_idx = 3;
	fake_crhp = 3;
}

static void rx_cases(void)
{
	struct napi_struct n = { 0 };
	u64 repolls = 0;

	setup();
	/* ring id of the next slot is stale (0 != 1): nothing pending */
	CHECK(!al_eth_rx_comp_pending(&q));
	CHECK(!al_eth_vector_recheck(&n, al_eth_rx_comp_pending(&q), &repolls));
	CHECK(n.scheduled == 0 && repolls == 0);

	/* engine wrote a completion with the current ring id: pending */
	cring[3].al_desc_comp_tx.ctrl_meta = 1u << AL_M2S_DESC_RING_ID_SHIFT;
	CHECK(al_eth_rx_comp_pending(&q));
	CHECK(al_eth_vector_recheck(&n, al_eth_rx_comp_pending(&q), &repolls));
	CHECK(n.scheduled == 1 && repolls == 1);
}

static void tx_cases(void)
{
	struct napi_struct n = { 0 };
	u64 repolls = 0;

	setup();
	/* in flight but crhp has not moved: no re-poll */
	CHECK(!al_eth_vector_recheck(&n, al_eth_tx_comp_pending(&q, true), &repolls));
	CHECK(n.scheduled == 0 && repolls == 0);

	/* crhp advanced past next_cdesc_idx: completions pending */
	fake_crhp = 5;
	CHECK(al_eth_vector_recheck(&n, al_eth_tx_comp_pending(&q, true), &repolls));
	CHECK(n.scheduled == 1 && repolls == 1);

	/* nothing in flight: crhp must not even be read */
	fake_crhp = 6;
	CHECK(!al_eth_tx_comp_pending(&q, false));
}

int main(int argc, char **argv)
{
	if (argc < 2)
		return 2;
	if (!strcmp(argv[1], "rx"))
		rx_cases();
	else if (!strcmp(argv[1], "tx"))
		tx_cases();
	else
		return 2;
	printf(fails ? "FAIL\n" : "PASS\n");
	return fails ? 1 : 0;
}
