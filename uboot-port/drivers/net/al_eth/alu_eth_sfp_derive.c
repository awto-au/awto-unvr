// SPDX-License-Identifier: GPL-2.0-or-later
/* Board-params fields from an SFF-8472 A0h image, via the vendored awto-sfp-core
 * (sfp_core.c; never edited here, scripts/sync_sfp_core.py). Pure: no I/O, so
 * tests/test_alu_eth_sfp.py builds it on the host. #237.
 *
 * Copyright (C) 2026 Awto / Daniel Tyrrell <dan@awto.au>
 * Co-authored with Claude (Anthropic).
 */

#include <linux/types.h>

#include "alu_eth_sfp.h"
#include "sfp_core.h"

#define SFP_ID_SFP		0x03
#define SFP_DAC_LEN_DEFAULT	3	/* stock default for an unknown length */
#define SFP_DAC_LEN_MAX		15	/* board-params dac_len is 4 bits */

void alu_eth_sfp_cfg_fallback(struct alu_eth_sfp_cfg *cfg)
{
	cfg->media = "none/unreadable";
	cfg->dac = false;
	cfg->dac_len = SFP_DAC_LEN_DEFAULT;
	cfg->force_1000x = false;
}

/* buf is repaired in place (unpad + vendor fixups), as the core requires. */
void alu_eth_sfp_derive(u8 *buf, size_t len, struct alu_eth_sfp_cfg *cfg)
{
	const char *name, *why;
	int active, dl, phy;
	unsigned int mask;

	alu_eth_sfp_cfg_fallback(cfg);
	if (len < ALU_SFP_A0_LEN || buf[0] != SFP_ID_SFP) {
		cfg->media = "unrecognised";
		return;
	}
	sfp_unpad(buf, len);
	sfp_fixup(buf, len);

	name = sfp_media_name(buf, len);
	cfg->media = name ? name : "unrecognised";

	dl = sfp_dac_info(buf, len, &active);
	if (dl >= 0) {
		cfg->dac = true;
		if (dl > 0)
			cfg->dac_len = dl > SFP_DAC_LEN_MAX ? SFP_DAC_LEN_MAX : dl;
	}

	/* A module that cannot run 10GBASE-R but can run 1000BASE-X/SGMII. */
	mask = sfp_support_mask(buf, len, &phy);
	mask = sfp_quirk_mask(buf, len, mask, &why);
	cfg->force_1000x = mask && !(mask & SFP_IFBIT(SFP_IF_10GR));
}
