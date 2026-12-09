// SPDX-License-Identifier: GPL-2.0-or-later
/* SFP+ module EEPROM read + media decode (#108). SFF-8472 base ID, i2c 0x50.
 *
 * Copyright (C) 2026 Awto / Daniel Tyrrell <dan@awto.au>
 * Co-authored with Claude (Anthropic).
 *
 * Bus = port2's "sfp-i2c-bus" phandle -> PCA9546 mux ch1 (never ch0, the RTC).
 * Phandle, not a bus number: numbers shift when a bus is added (#98).
 */

#include <dm.h>
#include <errno.h>
#include <i2c.h>
#include <linux/string.h>

#include "alu_eth_sfp.h"
#include "sfp_core.h"

#define SFP_EEPROM_ADDR		0x50
#define SFP_ATTEMPTS		2	/* one retry, for a mux-select glitch */
#define SFP_PORT_NODE		"/soc/board-cfg/ethernet/port2"


/* Waits for: one 96-byte random read on the mux child bus.
 * Expected: 400 kHz, 9 clocks per byte. Mux select + deselect 2 x 2 bytes,
 * read = addr+W, offset, addr+R, 96 data = 99 bytes: 103 x 9 = 927 clocks
 * = 2.3 ms. Bound is the DW driver's own per-byte limit (CONFIG_SYS_HZ/500
 * = 2 ms per byte), so no extra timer here; SFP_ATTEMPTS caps the total.
 * On expiry: driver returns an error, retry once, then media = NONE and the
 * caller keeps the fixed 10GBASE-R path. */
static int sfp_xfer(u8 addr, int off, u8 *buf, int len, bool write)
{
	struct udevice *bus, *chip;
	ofnode port, bus_node;
	u32 ph;
	int rc = -ENODEV, i;

	port = ofnode_path(SFP_PORT_NODE);
	if (!ofnode_valid(port) || ofnode_read_u32(port, "sfp-i2c-bus", &ph))
		return -ENODEV;
	bus_node = ofnode_get_by_phandle(ph);
	if (!ofnode_valid(bus_node))
		return -ENODEV;
	rc = uclass_get_device_by_ofnode(UCLASS_I2C, bus_node, &bus);
	if (rc)
		return rc;

	for (i = 0; i < SFP_ATTEMPTS; i++) {
		rc = i2c_get_chip(bus, addr, 1, &chip);
		if (!rc)
			rc = write ? dm_i2c_write(chip, off, buf, len)
				   : dm_i2c_read(chip, off, buf, len);
		if (!rc)
			return 0;
	}
	return rc;
}

static int sfp_read_id(u8 *buf, int len, int off)
{
	return sfp_xfer(SFP_EEPROM_ADDR, off, buf, len, false);
}

/* SFF-8472 A2h (0x51): byte 110 status/control, 102-103 measured TX power. */
#define SFP_DDM_ADDR		0x51
#define SFP_A2_STATUS		SFP_A2_STATUS_CTRL
#define SFP_A2_TX_POWER		102

int alu_eth_sfp_tx_enable(struct alu_eth_sfp_tx *st)
{
	u8 v, pw[2];
	int rc;

	memset(st, 0, sizeof(*st));
	rc = sfp_xfer(SFP_DDM_ADDR, SFP_A2_STATUS, &v, 1, false);
	if (rc)
		return rc;
	st->status_before = v;
	if (!sfp_xfer(SFP_DDM_ADDR, SFP_A2_TX_POWER, pw, 2, false))
		st->tx_power_before = (pw[0] << 8) | pw[1];

	/* Linux's sfp.c sets soft TX_DISABLE on driver remove (every shutdown)
	 * and the module keeps it across a warm reboot: laser off, partner sees
	 * no light, our RX-side indicators all stay green. Clear it here, every
	 * start, so no previous stage can leave the transmitter dark. #345 */
	if (sfp_soft_tx_disable_set(v)) {
		v = sfp_soft_tx_disable_value(v);
		rc = sfp_xfer(SFP_DDM_ADDR, SFP_A2_STATUS, &v, 1, true);
		if (rc)
			return rc;
		st->cleared = true;
	}
	if (!sfp_xfer(SFP_DDM_ADDR, SFP_A2_STATUS, &v, 1, false))
		st->status_after = v;
	return 0;
}

int alu_eth_sfp_probe(struct alu_eth_sfp_info *info)
{
	u8 a0[ALU_SFP_A0_LEN];
	int rc;

	memset(info, 0, sizeof(*info));
	alu_eth_sfp_cfg_fallback(&info->cfg);

	rc = sfp_read_id(a0, sizeof(a0), 0);
	if (rc)
		return rc;
	/* Vendor/part before derive: derive repairs the buffer in place. */
	sfp_field(a0, sizeof(a0), 20, 16, info->vendor);
	sfp_field(a0, sizeof(a0), 40, 16, info->part);
	alu_eth_sfp_derive(a0, sizeof(a0), &info->cfg);
	return 0;
}
