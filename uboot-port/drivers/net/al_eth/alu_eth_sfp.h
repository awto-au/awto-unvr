/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SFP+ module EEPROM (SFF-8472 base ID page, i2c 0x50). #108.
 *
 * Copyright (C) 2026 Awto / Daniel Tyrrell <dan@awto.au>
 * Co-authored with Claude (Anthropic).
 */
#ifndef ALU_ETH_SFP_H
#define ALU_ETH_SFP_H

#include <linux/types.h>

/* A0h bytes 0-95: ID, compliance, vendor/PN, power class (all the core needs). */
#define ALU_SFP_A0_LEN		96

/* What the module says about the board-params fields the DT used to force. */
struct alu_eth_sfp_cfg {
	const char	*media;		/* sfp_core media name, or "unrecognised" */
	bool		dac;
	u8		dac_len;	/* 1-15 m; 3 when unknown / not a DAC */
	bool		force_1000x;	/* cannot run 10GBASE-R, can run 1000BASE-X/SGMII */
};

struct alu_eth_sfp_info {
	struct alu_eth_sfp_cfg	cfg;
	char			vendor[17];
	char			part[17];
};

/* Pure: derive from the A0h image (repaired in place by the vendored core). */
void alu_eth_sfp_derive(u8 *buf, size_t len, struct alu_eth_sfp_cfg *cfg);
/* No module / unreadable EEPROM: not a DAC, no forced 1000BASE-X, len 3. */
void alu_eth_sfp_cfg_fallback(struct alu_eth_sfp_cfg *cfg);

/* Reads the module over the DT-referenced SFP bus (never the RTC's).
 * Returns 0 and fills *info; on failure info->cfg is the fallback and the
 * error is returned. */
int alu_eth_sfp_probe(struct alu_eth_sfp_info *info);

/* A2h byte 110 before/after, soft TX_DISABLE cleared if set (#345).
 * tx_power_before: A2h 102-103, 0.1 uW units (0 = laser dark). */
struct alu_eth_sfp_tx {
	u8	status_before;
	u8	status_after;
	u16	tx_power_before;
	bool	cleared;
};
int alu_eth_sfp_tx_enable(struct alu_eth_sfp_tx *st);

#endif
