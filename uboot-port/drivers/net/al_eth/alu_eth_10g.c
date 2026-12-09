// SPDX-License-Identifier: GPL-2.0-or-later
/* alu_eth 10G SFP+ (eth2, PCI 1c36:0002) - DM_ETH front end.
 *
 * Copyright (C) 2026 Awto / Daniel Tyrrell <dan@awto.au>
 * Co-authored with Claude (Anthropic).
 *
 * 10G-specific half only: the SerDes lane, MAC mode 10GbE_Serial and the
 * no-PHY link gate (10GBASE-R PCS block lock). Rings, adapter init, send and
 * recv are in alu_eth_core.c.
 *
 * Fixed 10.3125 Gbps with KR AN and LT off, so no link-management FSM: the
 * mode is served by the shared HAL's rev-2 MAC path.
 */

#include <dm.h>
#include <errno.h>
#include <net.h>
#include <pci.h>
#include <linux/delay.h>
#include <linux/string.h>
#include <dm/device_compat.h>

#include <al_hal_eth.h>

#include "alu_eth.h"
#include "alu_eth_core.h"
#include "alu_eth_sfp.h"

/* PCS block lock after lane bring-up: 1ms per iteration. Matches stock's link
 * budget (~30 x 100ms) against a partner already up. On expiry start() warns
 * and continues (#227): eth_ops.start has no "ok but no link" return, and
 * -errno makes eth_init() rotate to the next ethact (#254). */
#define ALU_ETH_10G_LINK_POLL_MAX	3000

/* SerDes lane bring-up lives in drivers/phy/al_serdes (CONFIG_AL_SERDES),
 * reached by extern prototype so no cross-directory -I is needed. */
#if IS_ENABLED(CONFIG_AL_SERDES)
int al_serdes_10g_init(void);
void al_serdes_10g_status(void);
#else
static inline int al_serdes_10g_init(void) { return -ENOSYS; }
static inline void al_serdes_10g_status(void) { }
#endif

struct alu_eth_10g_priv {
	struct alu_eth_priv	core;		/* MUST be first: dev_get_priv() */
};

/* Link = PCS block lock, reported through the HAL's link_status. No MDIO: the
 * SFP optic drives the line. */
static int alu_eth_10g_wait_link(struct udevice *dev)
{
	struct alu_eth_10g_priv *p = dev_get_priv(dev);
	struct al_eth_link_status status;
	int poll = 0;

	do {
		memset(&status, 0, sizeof(status));
		if (!al_eth_link_status_get(&p->core.adapter, &status) &&
		    status.link_up)
			return 0;
		udelay(1000);
	} while (++poll < ALU_ETH_10G_LINK_POLL_MAX);

	return -ETIMEDOUT;
}

/* The lane stays fixed 10GBASE-R whatever is read (#108); media/DAC length go
 * into the board params via alu_eth_bp_seed (#237). A failed read only logs. */
static void alu_eth_10g_sfp_check(struct udevice *dev)
{
	struct alu_eth_sfp_info sfp;
	int rc = alu_eth_sfp_probe(&sfp);

	if (rc) {
		dev_warn(dev, "SFP EEPROM unreadable (%d): no module? assuming 10GBASE-R\n",
			 rc);
		return;
	}
	dev_info(dev, "SFP module: %s %s -> %s\n", sfp.vendor, sfp.part,
		 sfp.cfg.media);
	{
		struct alu_eth_sfp_tx tx;

		if (!alu_eth_sfp_tx_enable(&tx))
			dev_info(dev, "SFP A2 status %02x -> %02x%s, TX power %u.%u uW%s (#345)\n",
				 tx.status_before, tx.status_after,
				 tx.cleared ? " (soft TX_DISABLE cleared)" : "",
				 tx.tx_power_before / 10, tx.tx_power_before % 10,
				 (tx.status_before & 0x80) ? ", TX_DISABLE PIN asserted" : "");
		else
			dev_warn(dev, "SFP A2 page unreadable - cannot check TX_DISABLE\n");
	}
	if (sfp.cfg.force_1000x)
		dev_warn(dev, "1G-only module cannot link at 10G\n");
	else if (!strcmp(sfp.cfg.media, "unrecognised"))
		dev_warn(dev, "unrecognised module, assuming 10GBASE-R\n");
	else if (sfp.cfg.dac)
		dev_info(dev, "DAC %u m (SFF-8472 byte 18)\n", sfp.cfg.dac_len);
}

/* ---- eth_ops ----------------------------------------------------------- */

static int alu_eth_10g_do_start(struct udevice *dev)
{
	struct alu_eth_10g_priv *p = dev_get_priv(dev);
	int rc;

	if (p->core.started)
		return 0;

	/* SerDes lane before the core's MAC config, so the electrical lane is
	 * live when the MAC selects the KR mux - stock's order. The PCS has a
	 * single owner (al_eth_mac_config); this call does the lane only. */
	if (!p->core.hw_cfg_done) {
		alu_eth_10g_sfp_check(dev);

		rc = al_serdes_10g_init();
		if (rc)
			dev_warn(dev, "al_serdes_10g_init failed: %d (continuing)\n", rc);
	}

	rc = alu_eth_core_init(dev, &p->core);
	if (rc)
		return rc;

	if (alu_eth_10g_wait_link(dev))
		dev_warn(dev, "NO LINK: 10G PCS block lock not set after %d ms; "
			 "port is up but nothing will transfer. Check SFP+ seated, "
			 "cable/partner powered, partner at 10GBASE-R\n",
			 ALU_ETH_10G_LINK_POLL_MAX);
	else if (IS_ENABLED(CONFIG_AL_SERDES))
		al_serdes_10g_status();

	p->core.link_mbps = 10000;	/* fixed 10GBASE-R */
	p->core.started = true;
	return 0;
}

static int alu_eth_10g_start(struct udevice *dev)
{
	return alu_eth_start_result(dev, alu_eth_10g_do_start(dev));
}

static const struct eth_ops alu_eth_10g_ops = {
	.start		= alu_eth_10g_start,
	.send		= alu_eth_core_send,
	.recv		= alu_eth_core_recv,
	.free_pkt	= alu_eth_core_free_pkt,
	.stop		= alu_eth_core_stop,
	.write_hwaddr	= alu_eth_core_write_hwaddr,
	.read_rom_hwaddr = alu_eth_core_read_rom_hwaddr,
};

/* ---- probe ------------------------------------------------------------- */

static int alu_eth_10g_probe(struct udevice *dev)
{
	struct alu_eth_10g_priv *p = dev_get_priv(dev);
	struct alu_eth_regs regs;
	int rc;

	strlcpy(p->core.name, dev->name, sizeof(p->core.name));
	p->core.port = ALU_ETH_PORT_10G;
	p->core.mac_mode = AL_ETH_MAC_MODE_10GbE_Serial;
	/* FLR before adapter init: the previous stage may leave the 10G function
	 * mid-configuration, and U-Boot never activates this port otherwise. */
	p->core.want_flr = true;

	rc = alu_eth_port_regs_get(ALU_ETH_PORT_10G, &regs);
	if (rc)
		return rc;
	p->core.udma_regs = regs.udma;
	p->core.ec_regs = regs.ec;
	p->core.mac_regs = regs.mac;

	dm_pci_clrset_config16(dev, PCI_COMMAND, 0,
			       PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);

	/* At PROBE, so Linux inherits the right values even though U-Boot
	 * normally never activates this port (#222). */
	alu_eth_bp_seed(ALU_ETH_PORT_10G, p->core.mac_regs);
	alu_eth_hwaddr_commit(ALU_ETH_PORT_10G, p->core.ec_regs);

	return alu_eth_bufs_alloc(&p->core);
}

U_BOOT_DRIVER(alu_eth_10g) = {
	.name		= "alu_eth_10g",
	.id		= UCLASS_ETH,
	.probe		= alu_eth_10g_probe,
	.ops		= &alu_eth_10g_ops,
	.priv_auto	= sizeof(struct alu_eth_10g_priv),
	.plat_auto	= sizeof(struct eth_pdata),
};

static struct pci_device_id alu_eth_10g_pci_ids[] = {
	{ PCI_DEVICE(ALU_ETH_PCI_VENDOR, ALU_ETH_PCI_DEV_10G) },
	{ }
};

U_BOOT_PCI_DEVICE(alu_eth_10g, alu_eth_10g_pci_ids);
