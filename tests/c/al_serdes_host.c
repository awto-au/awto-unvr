// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Awto / Daniel Tyrrell
/* Host harness for modules/al_serdes_phy SerDes glue (built by tests/test_al_serdes.py).
 *
 * The REAL alpine_serdes.c is #included and linked with the REAL al_serdes.c and
 * al_hal_serdes_hssp.c. Fake: the kernel (tests/c/kshim/kshim_serdes.h) and the
 * HSSP indirect register file (gen.reg_addr / gen.reg_data -> a per-group
 * page/type/offset map, every write logged with its lane page).
 * Same bug class as st1008f 0449e61: a lane the shared code can reach (odd
 * lanes, groups 1-3) must have full ops/state, not only the one being worked on.
 * Cases are selected by argv[1]; each prints PASS/FAIL lines, exit 1 on FAIL.
 */
#include <stdio.h>
#include "alpine_serdes.c"
#include "al_hal_serdes_hssp.h"

int k_warn_count;
void *k_serdes_mem;
int k_dt_present = 1;

#define GRP_STRIDE	0x400
#define MEM_SIZE	(AL_SRDS_NUM_GROUPS * GRP_STRIDE)
#define MAP_SIZE	(1 << 16)

static uint8_t reg_map[AL_SRDS_NUM_GROUPS][MAP_SIZE];
static uint32_t cur_addr[AL_SRDS_NUM_GROUPS];
static unsigned int page_writes[AL_SRDS_NUM_GROUPS][8];
static int failures;

static int grp_of(volatile void *a)
{
	long off = (char *)a - (char *)k_serdes_mem;

	if (off < 0 || off >= MEM_SIZE) {
		fprintf(stderr, "access outside the serdes window: %p\n", (void *)a);
		abort();
	}
	return off / GRP_STRIDE;
}

uint32_t serdes_rd32(volatile void *a)
{
	struct al_serdes_regs *r = (struct al_serdes_regs *)((char *)k_serdes_mem + grp_of(a) * GRP_STRIDE);
	int g = grp_of(a);

	if (a == (volatile void *)&r->gen.reg_data)
		return reg_map[g][cur_addr[g] & (MAP_SIZE - 1)];
	return *(volatile uint32_t *)a;
}

void serdes_wr32(volatile void *a, uint32_t v)
{
	int g = grp_of(a);
	struct al_serdes_regs *r = (struct al_serdes_regs *)((char *)k_serdes_mem + g * GRP_STRIDE);

	if (a == (volatile void *)&r->gen.reg_addr) {
		cur_addr[g] = v;
	} else if (a == (volatile void *)&r->gen.reg_data) {
		reg_map[g][cur_addr[g] & (MAP_SIZE - 1)] = v;
		page_writes[g][(cur_addr[g] >> 13) & 7]++;
	} else {
		*(volatile uint32_t *)a = v;
	}
}

#define CHECK(c, ...) do { if (c) { printf("PASS %s\n", #c); } else { \
	printf("FAIL %s: ", #c); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

static void setup(int dt)
{
	k_dt_present = dt;
	if (!k_serdes_mem)
		k_serdes_mem = calloc(1, MEM_SIZE);
	memset(reg_map, 0, sizeof(reg_map));
	memset(page_writes, 0, sizeof(page_writes));
	k_warn_count = 0;
	alpine_serdes_grp_objs_init();
}

/* every op the al_eth glue or the HAL's own flows call through the vtable */
static int ops_complete(struct al_serdes_grp_obj *o)
{
	return o->reg_read && o->reg_write && o->tx_advanced_params_set &&
	       o->tx_advanced_params_get && o->rx_advanced_params_set &&
	       o->rx_advanced_params_get && o->mode_set_kr && o->mode_set_sgmii &&
	       o->serdes_mode_get && o->rx_equalization && o->signal_is_detected &&
	       o->tx_deemph_preset && o->tx_deemph_inc && o->tx_deemph_dec &&
	       o->lane_rx_soft_reset && o->lane_ready && o->pma_hard_reset_lane &&
	       o->lane_pm_set && o->group_pm_set && o->udelay_cb && o->msleep_cb &&
	       o->rx_rate_change_sw_flow_en && o->rx_rate_change_sw_flow_dis;
}

static void t_all_groups_have_ops(void)
{
	u32 g;

	setup(1);
	for (g = 0; g < AL_SRDS_NUM_GROUPS; g++) {
		struct al_serdes_grp_obj *o = alpine_serdes_grp_obj_get(g);

		CHECK(o != NULL, "group %u obj NULL", g);
		if (!o)
			continue;
		CHECK(ops_complete(o), "group %u has a NULL op", g);
		CHECK((char *)o->regs_base == (char *)k_serdes_mem + g * GRP_STRIDE,
		      "group %u regs_base %p", g, (void *)o->regs_base);
	}
	CHECK(alpine_serdes_grp_obj_get(AL_SRDS_NUM_GROUPS) == NULL, "group 4 handed out");
}

static void t_no_dt_hands_out_nothing(void)
{
	u32 g;

	setup(0);
	for (g = 0; g < AL_SRDS_NUM_GROUPS; g++) {
		CHECK(alpine_serdes_grp_obj_get(g) == NULL, "group %u obj with no DT base", g);
		CHECK(alpine_serdes_resource_get(g) == NULL, "group %u resource with no DT base", g);
	}
	CHECK(alpine_serdes_eth_mode_set(0, ALPINE_SERDES_ETH_MODE_KR) == -EINVAL, "mode_set without base");
}

static void t_bad_group_rejected(void)
{
	setup(1);
	CHECK(alpine_serdes_eth_mode_set(AL_SRDS_NUM_GROUPS, ALPINE_SERDES_ETH_MODE_KR) == -EINVAL,
	      "mode_set group 4");
	alpine_serdes_eth_group_lock(AL_SRDS_NUM_GROUPS);
	CHECK(k_warn_count == 1, "lock(4) warn_count %d", k_warn_count);
	CHECK(alpine_serdes_eth_group_trylock(AL_SRDS_NUM_GROUPS) == 0, "trylock(4) succeeded");
	alpine_serdes_eth_group_unlock(AL_SRDS_NUM_GROUPS);
	CHECK(k_warn_count == 3, "warn_count %d", k_warn_count);
	CHECK(al_serdes_handle_grp_init(k_serdes_mem, AL_SRDS_NUM_GROUPS, &serdes_grp_obj[0]) == -EINVAL,
	      "handle_grp_init group 4");
	/* valid groups still lock/unlock */
	CHECK(alpine_serdes_eth_group_trylock(3) == 1, "trylock(3)");
	alpine_serdes_eth_group_unlock(3);
	CHECK(k_warn_count == 3, "valid group warned");
}

/* Run TX/RX advanced params through every lane of every group, odd lanes
 * included: the readback must equal what was set, and only that lane's
 * register page may be written. */
static void t_every_lane_tx_rx_params(void)
{
	u32 g;
	int lane;

	setup(1);
	for (g = 0; g < AL_SRDS_NUM_GROUPS; g++) {
		struct al_serdes_grp_obj *o = alpine_serdes_grp_obj_get(g);

		for (lane = AL_SRDS_LANE_0; lane < AL_SRDS_NUM_LANES; lane++) {
			struct al_serdes_adv_tx_params tx = { .override = AL_TRUE, .amp = 1,
				.total_driver_units = 0x13, .c_plus_1 = 5 }, txr;
			struct al_serdes_adv_rx_params rx = { .override = AL_TRUE, .dcgain = 1,
				.dfe_3db_freq = 7, .dfe_gain = 1, .dfe_first_tap_ctrl = 2,
				.dfe_secound_tap_ctrl = 8, .dfe_third_tap_ctrl = 1,
				.dfe_fourth_tap_ctrl = 8, .low_freq_agc_gain = 7,
				.high_freq_agc_boost = 4 }, rxr;
			int p;

			memset(page_writes, 0, sizeof(page_writes));
			memset(&txr, 0, sizeof(txr));
			memset(&rxr, 0, sizeof(rxr));
			o->tx_advanced_params_set(o, lane, &tx);
			o->rx_advanced_params_set(o, lane, &rx);
			o->tx_advanced_params_get(o, lane, &txr);
			o->rx_advanced_params_get(o, lane, &rxr);
			CHECK(txr.amp == tx.amp && txr.c_plus_1 == tx.c_plus_1 &&
			      txr.total_driver_units == tx.total_driver_units,
			      "g%u lane %d tx readback amp=%u c1=%u tdu=%u", g, lane,
			      txr.amp, txr.c_plus_1, txr.total_driver_units);
			CHECK(rxr.dcgain == rx.dcgain && rxr.dfe_3db_freq == rx.dfe_3db_freq &&
			      rxr.low_freq_agc_gain == rx.low_freq_agc_gain,
			      "g%u lane %d rx readback", g, lane);
			for (p = 0; p < 8; p++)
				CHECK(p == lane || !page_writes[g][p],
				      "g%u lane %d wrote page %d (%u writes)", g, lane, p,
				      page_writes[g][p]);
			CHECK(page_writes[g][lane] > 0, "g%u lane %d wrote nothing", g, lane);
		}
	}
}

int main(int argc, char **argv)
{
	static const struct { const char *n; void (*f)(void); } cases[] = {
		{ "all_groups_have_ops", t_all_groups_have_ops },
		{ "no_dt_hands_out_nothing", t_no_dt_hands_out_nothing },
		{ "bad_group_rejected", t_bad_group_rejected },
		{ "every_lane_tx_rx_params", t_every_lane_tx_rx_params },
	};
	size_t i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
		if (argc > 1 && !strcmp(argv[1], cases[i].n)) {
			cases[i].f();
			return failures ? 1 : 0;
		}
	fprintf(stderr, "unknown case\n");
	return 2;
}
