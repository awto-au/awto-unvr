/* al_eth.c: AnnapurnaLabs Unified 1GbE and 10GbE ethernet driver.
 *
 * Copyright (c) 2012 AnnapurnaLabs
 * Modified (C) 2026 Awto / Daniel Tyrrell
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/moduleparam.h>

#include <linux/stringify.h>
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/timer.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <linux/pci.h>
#include <linux/init.h>
#include <linux/mdio.h>
#include <linux/mii.h>
#include <linux/phy.h>
#ifndef CONFIG_PHYLIB
#error "al_eth requires CONFIG_PHYLIB - the 1G port's PHY (Qualcomm AR8031/AR8033) needs it unconditionally, not an optional fallback"
#endif
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/skbuff.h>
#include <linux/dma-mapping.h>
#include <linux/delay.h>
#include <linux/time.h>
#include <linux/ethtool.h>
#include <linux/if.h>
#include <linux/if_vlan.h>
#include <linux/cpu_rmap.h>
#include <net/ip.h>
#include <net/tcp.h>
#include <net/checksum.h>
#include <linux/prefetch.h>
#include <linux/cache.h>
#include <linux/i2c.h>
#include <linux/u64_stats_sync.h>
#include <linux/gpio.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/nvmem-consumer.h>
#include <linux/unaligned.h>

#include "al_hal_eth.h"
#include "al_init_eth_lm.h"

#include "al_eth.h"
#include "al_eth_recheck.h"
#include "al_eth_phylink.h"
#include "al_hal_udma_iofic.h"
#include "al_hal_udma_debug.h"
#include "al_hal_udma_config.h"
#include "al_eth_sysfs.h"
#include "al_hal_unit_adapter_regs.h"
#include "al_hal_eth_ec_regs.h"
#include "al_hal_eth_mac_regs.h"

/* #131 split: pci_driver.name (DRV_MODULE_NAME) is a driver-core registration
 * key, separate from the .ko filename - two modules both registering "al_eth"
 * fail insmod on the second ("Driver 'al_eth' is already registered"), same
 * failure class as the EXPORT_SYMBOL collision above but at a different
 * layer (runtime driver-core, not link-time symbol table - readelf doesn't
 * catch this one). Must track AL_ETH_BUILD_1G_ONLY/_10G_ONLY same as the
 * PCI ID table below. */
#if defined(AL_ETH_BUILD_1G_ONLY)
#define DRV_MODULE_NAME	 "al_eth_1g"
#elif defined(AL_ETH_BUILD_10G_ONLY)
#define DRV_MODULE_NAME	 "al_eth_10g"
#else
#define DRV_MODULE_NAME	 "al_eth"
#endif
#ifndef DRV_MODULE_VERSION
#define DRV_MODULE_VERSION      "0.2"
#endif
#define DRV_MODULE_RELDATE      "Mar 29, 2016"

static char version[] =
	"AnnapurnaLabs unified 1GbE and 10GbE Ethernet Driver " DRV_MODULE_NAME " v" DRV_MODULE_VERSION " (" DRV_MODULE_RELDATE ")\n";

MODULE_AUTHOR("Saeed Bishara <saeed@annapurnaLabs.com>");
MODULE_DESCRIPTION("AnnapurnaLabs unified 1GbE and 10GbE Ethernet driver");
MODULE_LICENSE("GPL");
MODULE_VERSION(DRV_MODULE_VERSION);

/* Time in jiffies before concluding the transmitter is hung. */
#define TX_TIMEOUT  (30*HZ)

/* Time in mSec to keep trying to read / write from MDIO in case of error */
#define MDIO_TIMEOUT_MSEC	5000

/* Time in mSec to switch auto-FEC on init */
#define AUTO_FEC_INITIAL_TIMEOUT	1000

/* Time in mSec to switch auto-FEC on toggle */
#define AUTO_FEC_TOGGLE_TIMEOUT		500

/*
 * Shared MDIO bus — on Alpine V2, all Ethernet ports share one physical
 * MDIO bus. The first port with phy_exist registers the bus, others reuse it.
 * This replaces the stock "alpine_mdio_shared" platform driver.
 *
 * static, not EXPORT_SYMBOL: with al_eth split into al_eth_1g.ko/al_eth_10g.ko
 * (#131), two loaded modules each defining the same exported symbol name
 * would fail to insmod ("exports duplicate symbol"). Nothing in this tree
 * ever consumed the export (grep confirms no extern user), and on this board
 * only the 1G/RGMII port has phy_exist=true (the 10G port is phylink/SFP+,
 * see al_eth_open()) so the bus is only ever touched from al_eth_1g.ko.
 */
static struct mii_bus *alpine_shared_mdio_bus;
static struct al_eth_adapter *al_shared_mdio_adapter;
static DEFINE_MUTEX(al_shared_mdio_lock);
/* Count of adapters currently attached to alpine_shared_mdio_bus.
 * Protected by al_shared_mdio_lock. Bus is unregistered only when
 * this drops to 0 (see al_eth_mdiobus_teardown). */
static int al_shared_mdio_refcount;

static int disable_msi;

module_param(disable_msi, int, 0);
MODULE_PARM_DESC(disable_msi, "Disable Message Signaled Interrupt (MSI)");

/** Default NIC mode port & udma numbers */
/** Linux kernel driver always uses port 0. On host driver it can be changes with loading of module in load.sh */
#define AL_ETH_DEFAULT_PORT  0

/** Linux kernel driver uses udma 0 always */
#define AL_ETH_DEFAULT_UDMA  0

static int port_num = AL_ETH_DEFAULT_PORT;
static int udma_num = AL_ETH_DEFAULT_UDMA;
module_param(port_num, int, 0);
MODULE_PARM_DESC(port_num, "eth port to use in NIC mode");

module_param(udma_num, int, 0);
MODULE_PARM_DESC(udma_num, "udma number to use in NIC mode");


#define DEFAULT_MSG_ENABLE (NETIF_MSG_DRV|NETIF_MSG_PROBE|NETIF_MSG_LINK)
static int debug = -1;
module_param(debug, int, 0);
MODULE_PARM_DESC(debug, "Debug level (0=none,...,16=all)");

#define IS_NIC(board_type) (((board_type) == ALPINE_NIC)  || \
		((board_type) == ALPINE_NIC_V2_10) || ((board_type) == ALPINE_NIC_V2_25) || \
		((board_type) == ALPINE_NIC_V2_25_DUAL))

/* indexed by board_t */
static struct {
	char *name;
	unsigned int bar; /* needed for NIC modes */
} board_info[] = {
	{
		.name = "AnnapurnaLabs unified 1Gbe/10Gbe" },
	{
		.name = "AnnapurnaLabs unified 1Gbe/10Gbe pcie NIC",
		.bar = 5,
	},
	{
		.name = "AnnapurnaLabs unified 1Gbe/10Gbe pcie NIC",
		.bar = 5,
	},
	{
		.name = "AnnapurnaLabs unified 10Gbe/25Gbe pcie NIC",
		.bar = 5,
	},
	{
		.name = "AnnapurnaLabs unified dual port 10Gbe/25Gbe pcie NIC",
		.bar = 5,
	},
};

#if defined(AL_ETH_BUILD_1G_ONLY) && defined(AL_ETH_BUILD_10G_ONLY)
#error "AL_ETH_BUILD_1G_ONLY and AL_ETH_BUILD_10G_ONLY are mutually exclusive"
#endif

/*
 * #131: this table drives which PCI device(s) THIS .ko binds to, so udev's
 * per-device modprobe never targets a module shared with another live probe.
 * AL_ETH_BUILD_1G_ONLY / AL_ETH_BUILD_10G_ONLY restrict it to one ID for the
 * split al_eth_1g.ko / al_eth_10g.ko builds; undefined (neither macro) keeps
 * the original combined table.
 */
static const struct pci_device_id al_eth_pci_tbl[] = {
#if !defined(AL_ETH_BUILD_10G_ONLY) && defined(PCI_DEVICE_ID_AL_ETH)
	{ PCI_VENDOR_ID_ANNAPURNA_LABS, PCI_DEVICE_ID_AL_ETH,
	  PCI_ANY_ID, PCI_ANY_ID, 0, 0, ALPINE_INTEGRATED},
#endif
#if !defined(AL_ETH_BUILD_1G_ONLY) && defined(PCI_DEVICE_ID_AL_ETH_ADVANCED)
	{ PCI_VENDOR_ID_ANNAPURNA_LABS, PCI_DEVICE_ID_AL_ETH_ADVANCED,
	  PCI_ANY_ID, PCI_ANY_ID, 0, 0, ALPINE_INTEGRATED},
#endif
#if !defined(AL_ETH_BUILD_1G_ONLY) && !defined(AL_ETH_BUILD_10G_ONLY)
#ifdef PCI_DEVICE_ID_AL_ETH_NIC
	{ PCI_VENDOR_ID_ANNAPURNA_LABS, PCI_DEVICE_ID_AL_ETH_NIC,
	  PCI_ANY_ID, PCI_ANY_ID, 0, 0, ALPINE_NIC},
#endif
#ifdef PCI_DEVICE_ID_AL_ETH_NIC_V2_10
	{ PCI_VENDOR_ID_ANNAPURNA_LABS, PCI_DEVICE_ID_AL_ETH_NIC_V2_10,
	  PCI_ANY_ID, PCI_ANY_ID, 0, 0, ALPINE_NIC_V2_10},
#endif
#ifdef PCI_DEVICE_ID_AL_ETH_NIC_V2_25_R0A
	{ PCI_VENDOR_ID_ANNAPURNA_LABS, PCI_DEVICE_ID_AL_ETH_NIC_V2_25_R0A,
	  PCI_ANY_ID, PCI_ANY_ID, 0, 0, ALPINE_NIC_V2_25},
#endif
#ifdef PCI_DEVICE_ID_AL_ETH_NIC_V2_25_R0A1
	{ PCI_VENDOR_ID_ANNAPURNA_LABS, PCI_DEVICE_ID_AL_ETH_NIC_V2_25_R0A1,
	  PCI_ANY_ID, PCI_ANY_ID, 0, 0, ALPINE_NIC_V2_25},
#endif
#ifdef PCI_DEVICE_ID_AL_ETH_NIC_V2_K2C
	{ PCI_VENDOR_ID_ANNAPURNA_LABS, PCI_DEVICE_ID_AL_ETH_NIC_V2_K2C,
	  PCI_ANY_ID, PCI_ANY_ID, 0, 0, ALPINE_NIC_V2_25_DUAL},
#endif
#endif /* !AL_ETH_BUILD_1G_ONLY && !AL_ETH_BUILD_10G_ONLY */
	{ 0, }
};

MODULE_DEVICE_TABLE(pci, al_eth_pci_tbl);

/* the following defines should be moved to hal */
#define AL_ETH_CTRL_TABLE_PRIO_SEL_SHIFT	0
#define AL_ETH_CTRL_TABLE_PRIO_SEL_MASK		(0xF << AL_ETH_CTRL_TABLE_PRIO_SEL_SHIFT)
#define AL_ETH_CTRL_TABLE_PRIO_SEL_0		(12 << AL_ETH_CTRL_TABLE_PRIO_SEL_SHIFT)

#define AL_ETH_CTRL_TABLE_Q_SEL_SHIFT	4
#define AL_ETH_CTRL_TABLE_Q_SEL_MASK	(0xF << AL_ETH_CTRL_TABLE_Q_SEL_SHIFT)
#define AL_ETH_CTRL_TABLE_Q_SEL_THASH	(1 << AL_ETH_CTRL_TABLE_Q_SEL_SHIFT)

#define AL_ETH_CTRL_TABLE_Q_PRIO_SEL_SHIFT	8
#define AL_ETH_CTRL_TABLE_Q_PRIO_SEL_MASK	(0x3 << AL_ETH_CTRL_TABLE_Q_PRIO_SEL_SHIFT)
/* selected queue is hash output table */
#define AL_ETH_CTRL_TABLE_Q_PRIO_SEL_Q		(3 << AL_ETH_CTRL_TABLE_Q_PRIO_SEL_SHIFT)

#define AL_ETH_CTRL_TABLE_UDMA_SEL_SHIFT	10
#define AL_ETH_CTRL_TABLE_UDMA_SEL_MASK	(0xF << AL_ETH_CTRL_TABLE_UDMA_SEL_SHIFT)
/* select UDMA from rfw_default opt1 register */
#define AL_ETH_CTRL_TABLE_UDMA_SEL_DEF_1	(7 << AL_ETH_CTRL_TABLE_UDMA_SEL_SHIFT)
#define AL_ETH_CTRL_TABLE_UDMA_SEL_0	(15 << AL_ETH_CTRL_TABLE_UDMA_SEL_SHIFT)

#define AL_ETH_CTRL_TABLE_UDMA_SEL_MASK_INPUT	(1 << 14)

#define AL_ETH_CTRL_TABLE_USE_TABLE	(1 << 20)

#define AL_ETH_MAC_TABLE_UNICAST_IDX_BASE	0
#define AL_ETH_MAC_TABLE_UNICAST_MAX_COUNT	4
#define AL_ETH_MAC_TABLE_ALL_MULTICAST_IDX	(AL_ETH_MAC_TABLE_UNICAST_IDX_BASE + \
						AL_ETH_MAC_TABLE_UNICAST_MAX_COUNT)

#define AL_ETH_MAC_TABLE_DROP_IDX		(AL_ETH_FWD_MAC_NUM - 1)
#define AL_ETH_MAC_TABLE_BROADCAST_IDX		(AL_ETH_MAC_TABLE_DROP_IDX - 1)

#define MAC_ADDR_STR "%02x:%02x:%02x:%02x:%02x:%02x"
#define MAC_ADDR(addr) addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]

#define  AL_ETH_REF_CLK_FREQ_TO_HZ(ref_clk_freq)   \
	( ((ref_clk_freq) == AL_ETH_REF_FREQ_375_MHZ) ? 375000000 : (   \
	((ref_clk_freq) == AL_ETH_REF_FREQ_500_MHZ) ? 500000000 : (   \
	((ref_clk_freq) == AL_ETH_REF_FREQ_187_5_MHZ) ? 187500000 : ( \
	((ref_clk_freq) == AL_ETH_REF_FREQ_250_MHZ) ? 250000000 : (   \
	((ref_clk_freq) == AL_ETH_REF_FREQ_428_MHZ) ? 428000000 : 500000000)))))

/**
 * Interrupt moderation
 */

/* The interrupt coalescing resolution is (N+1) x 256 clock cycles of the IO Fabric (SB),
 * where N is the value of the mod_res field in the iofic register. sb_clk_freq is in KHz.
 * NOTICE: We use nsecs (instead of usecs) to avoid floating point arithmetic in the kernel.
 */
#define AL_ETH_INTR_MODERATION_RESOLUTION_NSECS(sb_clk_freq)	\
	((uint) (((AL_ETH_INTR_MODERATION_RESOLUTION + 1) * 256 * 1000000)	\
		/ (sb_clk_freq)))

#define AL_ETH_INTR_LOWEST_VALUE(sb_clk_freq)		((uint) (1000 * AL_ETH_INTR_LOWEST_USECS / \
	AL_ETH_INTR_MODERATION_RESOLUTION_NSECS(sb_clk_freq)))

#define AL_ETH_INTR_LOW_VALUE(sb_clk_freq)		((uint)(1000 * AL_ETH_INTR_LOW_USECS /	   \
	AL_ETH_INTR_MODERATION_RESOLUTION_NSECS(sb_clk_freq)))

#define AL_ETH_INTR_MID_VALUE(sb_clk_freq)		((uint)(1000 * AL_ETH_INTR_MID_USECS /	   \
	AL_ETH_INTR_MODERATION_RESOLUTION_NSECS(sb_clk_freq)))

#define AL_ETH_INTR_HIGH_VALUE(sb_clk_freq)		((uint)(1000 * AL_ETH_INTR_HIGH_USECS /	   \
	AL_ETH_INTR_MODERATION_RESOLUTION_NSECS(sb_clk_freq)))

#define AL_ETH_INTR_HIGHEST_VALUE(sb_clk_freq)		((uint)(1000 * AL_ETH_INTR_HIGHEST_USECS / \
	AL_ETH_INTR_MODERATION_RESOLUTION_NSECS(sb_clk_freq)))

/* Adaptive moderation default: OFF on Alpine (vendor al_eth.c:274-278, the
 * CONFIG_ARCH_ALPINE arm). Unconditional: this module only drives Alpine, and
 * a bare #ifdef falls back to AL_TRUE if the symbol is ever absent. #304 */
#define AL_ETH_DEFAULT_ADAPTIVE_INT_MODERATION	AL_FALSE

static int adaptive_int_moderation = AL_ETH_DEFAULT_ADAPTIVE_INT_MODERATION;
module_param(adaptive_int_moderation, int, 0);
MODULE_PARM_DESC(adaptive_int_moderation,
	"Adaptive interrupt moderation Enable/Disable. 0 = Disable, 1 = Enable");

static struct al_eth_intr_moderation_entry
default_moderation_table[AL_ETH_INTR_MAX_NUM_OF_LEVELS] = {
	{
		.packets_per_interval = AL_ETH_INTR_LOWEST_PKTS,
		.bytes_per_interval = AL_ETH_INTR_LOWEST_BYTES,
	},
	{
		.packets_per_interval =  AL_ETH_INTR_LOW_PKTS,
		.bytes_per_interval = AL_ETH_INTR_LOW_BYTES,
	},
	{
		.packets_per_interval = AL_ETH_INTR_MID_PKTS,
		.bytes_per_interval = AL_ETH_INTR_MID_BYTES,
	},
	{
		.packets_per_interval = AL_ETH_INTR_HIGH_PKTS,
		.bytes_per_interval = AL_ETH_INTR_HIGH_BYTES,
	},
	{
		.packets_per_interval = AL_ETH_INTR_HIGHEST_PKTS,
		.bytes_per_interval = AL_ETH_INTR_HIGHEST_BYTES,
	},
};

static struct al_eth_intr_moderation_entry
initial_moderation_table[AL_ETH_INTR_MAX_NUM_OF_LEVELS] = {
	{
		.packets_per_interval = AL_ETH_INTR_LOWEST_PKTS,
		.bytes_per_interval = AL_ETH_INTR_LOWEST_BYTES,
	},
	{
		.packets_per_interval =  AL_ETH_INTR_LOW_PKTS,
		.bytes_per_interval = AL_ETH_INTR_LOW_BYTES,
	},
	{
		.packets_per_interval = AL_ETH_INTR_MID_PKTS,
		.bytes_per_interval = AL_ETH_INTR_MID_BYTES,
	},
	{
		.packets_per_interval = AL_ETH_INTR_HIGH_PKTS,
		.bytes_per_interval = AL_ETH_INTR_HIGH_BYTES,
	},
	{
		.packets_per_interval = AL_ETH_INTR_HIGHEST_PKTS,
		.bytes_per_interval = AL_ETH_INTR_HIGHEST_BYTES,
	},
};

/** Forward declarations */
static void al_eth_serdes_mode_set(struct al_eth_adapter *adapter);
static void al_eth_down(struct al_eth_adapter *adapter);
static int al_eth_up(struct al_eth_adapter *adapter);
static int al_eth_aq_phy_fixup(struct phy_device *phydev);
#define AQUANTIA_AQR105_ID			0x3a1b4a2

struct al_udma *al_eth_udma_get(struct al_eth_adapter *adapter, int tx)
{
	if (tx)
		return &adapter->hal_adapter.tx_udma;
	return &adapter->hal_adapter.rx_udma;
}

static int
al_eth_udma_queue_enable(struct al_eth_adapter *adapter, enum al_udma_type type,
	int qid)
{
	int rc = 0;
	char *name = (type == UDMA_TX) ? "Tx" : "Rx";
	struct al_udma_q_params *q_params;

	if (type == UDMA_TX)
		q_params = &adapter->tx_ring[qid].q_params;
	else
		q_params = &adapter->rx_ring[qid].q_params;

	rc = al_eth_queue_config(&adapter->hal_adapter, type, qid, q_params);
	if (rc < 0) {
		netdev_err(adapter->netdev, "config %s queue %u failed\n", name, qid);
		return rc;
	}
#if 0 /* queue enable not implemented yet */
	rc = al_eth_queue_enable(&adapter->hal_adapter, type, qid);

	if (rc < 0)
		netdev_err(adapter->netdev, "enable %s queue %u failed\n", name,
			   qid);
#endif
	return rc;
}

static int al_eth_udma_queues_enable_all(struct al_eth_adapter *adapter)
{
	int i;

	for (i = 0; i < adapter->num_tx_queues; i++)
		al_eth_udma_queue_enable(adapter, UDMA_TX, i);

	for (i = 0; i < adapter->num_rx_queues; i++)
		al_eth_udma_queue_enable(adapter, UDMA_RX, i);
	return 0;
}

/* Resets every queue even after a failure; returns the last error. */
static int al_eth_udma_queues_reset_all(struct al_eth_adapter *adapter)
{
	int i, err, rc = 0;

	for (i = 0; i < adapter->num_tx_queues; i++) {
		if (!adapter->tx_ring[i].dma_q || !adapter->tx_ring[i].dma_q->q_regs)
			continue;
		err = al_udma_q_reset(adapter->tx_ring[i].dma_q);
		if (err) {
			netdev_err(adapter->netdev, "%s: tx queue %d reset failed (rc %d)\n",
				   __func__, i, err);
			rc = err;
		}
	}

	for (i = 0; i < adapter->num_rx_queues; i++) {
		if (!adapter->rx_ring[i].dma_q || !adapter->rx_ring[i].dma_q->q_regs)
			continue;
		err = al_udma_q_reset(adapter->rx_ring[i].dma_q);
		if (err) {
			netdev_err(adapter->netdev, "%s: rx queue %d reset failed (rc %d)\n",
				   __func__, i, err);
			rc = err;
		}
	}
	return rc;
}

/* init FSM, no tunneling supported yet, if packet is tcp/udp over ipv4/ipv6, use 4 tuple hash */
static void
al_eth_fsm_table_init(struct al_eth_adapter *adapter)
{
	uint32_t val;
	int i;

	for (i = 0; i < AL_ETH_RX_FSM_TABLE_SIZE; i++) {
		uint8_t outer_type = AL_ETH_FSM_ENTRY_OUTER(i);
		switch (outer_type) {
		case AL_ETH_FSM_ENTRY_IPV4_TCP:
		case AL_ETH_FSM_ENTRY_IPV4_UDP:
		case AL_ETH_FSM_ENTRY_IPV6_TCP:
		case AL_ETH_FSM_ENTRY_IPV6_UDP:
			val = AL_ETH_FSM_DATA_OUTER_4_TUPLE | AL_ETH_FSM_DATA_HASH_SEL;
			break;
		case AL_ETH_FSM_ENTRY_IPV6_NO_UDP_TCP:
		case AL_ETH_FSM_ENTRY_IPV4_NO_UDP_TCP:
			val = AL_ETH_FSM_DATA_OUTER_2_TUPLE | AL_ETH_FSM_DATA_HASH_SEL;
			break;
		default:
			val = (0 << AL_ETH_FSM_DATA_DEFAULT_Q_SHIFT |
				((1 << adapter->udma_num) << AL_ETH_FSM_DATA_DEFAULT_UDMA_SHIFT));
		}
		if (al_eth_fsm_table_set(&adapter->hal_adapter, i, val))
			netdev_err(adapter->netdev, "%s: failed to set fsm table entry %d\n",
				   __func__, i);
	}
}

/**
 * MAC tables
 */

static int al_eth_mac_table_unicast_add(
	struct al_eth_adapter *adapter,
	uint8_t idx,
	uint8_t *addr,
	uint8_t udma_mask)
{
	struct al_eth_fwd_mac_table_entry entry = { { 0 } };
	int rc;

	memcpy(entry.addr, adapter->mac_addr, sizeof(adapter->mac_addr));

	memset(entry.mask, 0xff, sizeof(entry.mask));
	entry.rx_valid = true;
	entry.tx_valid = false;
	entry.udma_mask = udma_mask;
	entry.filter = false;

	netdev_dbg(adapter->netdev, "%s: [%d]: addr "MAC_ADDR_STR" mask "MAC_ADDR_STR"\n",
		__func__, idx, MAC_ADDR(entry.addr), MAC_ADDR(entry.mask));

	rc = al_eth_fwd_mac_table_set(&adapter->hal_adapter, idx, &entry);
	if (rc)
		netdev_err(adapter->netdev, "%s: failed to set mac table entry %d (rc %d)\n",
			   __func__, idx, rc);
	return rc;
}

static int al_eth_mac_table_broadcast_add(
	struct al_eth_adapter	*adapter,
	uint8_t idx,
	uint8_t udma_mask)
{
	struct al_eth_fwd_mac_table_entry entry = { { 0 } };
	int rc;

	memset(entry.addr, 0xff, sizeof(entry.addr));
	memset(entry.mask, 0xff, sizeof(entry.mask));

	entry.rx_valid = true;
	entry.tx_valid = false;
	entry.udma_mask = udma_mask;
	entry.filter = false;

	netdev_dbg(adapter->netdev, "%s: [%d]: addr "MAC_ADDR_STR" mask "MAC_ADDR_STR"\n",
		__func__, idx, MAC_ADDR(entry.addr), MAC_ADDR(entry.mask));

	rc = al_eth_fwd_mac_table_set(&adapter->hal_adapter, idx, &entry);
	if (rc)
		netdev_err(adapter->netdev, "%s: failed to set mac table entry %d (rc %d)\n",
			   __func__, idx, rc);
	return rc;
}

static int al_eth_mac_table_all_multicast_add(
	struct al_eth_adapter *adapter,
	uint8_t idx,
	uint8_t udma_mask)
{
	struct al_eth_fwd_mac_table_entry entry = { { 0 } };
	int rc;

	memset(entry.addr, 0x00, sizeof(entry.addr));
	memset(entry.mask, 0x00, sizeof(entry.mask));
	entry.mask[0] |= BIT(0);
	entry.addr[0] |= BIT(0);

	entry.rx_valid = true;
	entry.tx_valid = false;
	entry.udma_mask = udma_mask;
	entry.filter = false;

	netdev_dbg(adapter->netdev, "%s: [%d]: addr "MAC_ADDR_STR" mask "MAC_ADDR_STR"\n",
		__func__, idx, MAC_ADDR(entry.addr), MAC_ADDR(entry.mask));

	rc = al_eth_fwd_mac_table_set(&adapter->hal_adapter, idx, &entry);
	if (rc)
		netdev_err(adapter->netdev, "%s: failed to set mac table entry %d (rc %d)\n",
			   __func__, idx, rc);
	return rc;
}

static int al_eth_mac_table_promiscuous_set(
	struct al_eth_adapter *adapter,
	al_bool promiscuous,
	uint8_t udma_mask)
{
	struct al_eth_fwd_mac_table_entry entry = { { 0 } };
	int rc;

	memset(entry.addr, 0x00, sizeof(entry.addr));
	memset(entry.mask, 0x00, sizeof(entry.mask));

	entry.rx_valid = true;
	entry.tx_valid = false;
	entry.udma_mask = (promiscuous) ? udma_mask : 0;
	entry.filter = (promiscuous) ? false : true;

	netdev_dbg(adapter->netdev, "%s: %s promiscuous mode\n",
		__func__, (promiscuous) ? "enter" : "exit");

	rc = al_eth_fwd_mac_table_set(&adapter->hal_adapter,
		 AL_ETH_MAC_TABLE_DROP_IDX,
		 &entry);
	if (rc)
		netdev_err(adapter->netdev, "%s: failed to set mac table drop entry (rc %d)\n",
			   __func__, rc);
	return rc;
}

static int al_eth_mac_table_entry_clear(
	struct al_eth_adapter *adapter,
	uint8_t idx)
{
	struct al_eth_fwd_mac_table_entry entry = { { 0 } };
	int rc;

	netdev_dbg(adapter->netdev, "%s: clear entry %d\n", __func__, idx);

	rc = al_eth_fwd_mac_table_set(&adapter->hal_adapter, idx, &entry);
	if (rc)
		netdev_err(adapter->netdev, "%s: failed to clear mac table entry %d (rc %d)\n",
			   __func__, idx, rc);
	return rc;
}

static int al_eth_get_serdes_25g_speed(struct al_eth_adapter *adapter, uint *speed)
{
	struct al_serdes_grp_obj	*serdes_obj;
	enum al_serdes_group_mode serdes_group_mode;
	uint32_t serdes_25g_gen_ctrl;

	if (unlikely(!adapter->serdes_base)) {
		netdev_err(adapter->netdev, "%s: serdes base isn't initialized\n", __func__);
		return -EINVAL;
	}

	if (unlikely(!adapter->serdes_obj)) {
		netdev_err(adapter->netdev, "%s: Not a valid serdes obj\n", __func__);
		return -EINVAL;
	}

	serdes_obj =  adapter->serdes_obj;

	serdes_25g_gen_ctrl = serdes_obj->serdes_mode_get(adapter->serdes_obj, &serdes_group_mode);

	if (serdes_group_mode == AL_SRDS_CFG_ETH_25G)
		*speed = 25000;
	else if (serdes_group_mode == AL_SRDS_CFG_KR)
		*speed = 10000;
	else
		return -EIO;

	return 0;
}

/*
 * al_eth binds by PCI ID, so the PCI core leaves of_node NULL. Match the DT
 * node on port-id == PCI slot, same rule as al_eth_phylink.c (which is
 * compiled out without CONFIG_PHYLINK, hence the second copy).
 */
struct device_node *al_eth_mac_of_node(struct pci_dev *pdev)
{
	struct device_node *np = NULL;
	u32 port_id;

	for_each_compatible_node(np, NULL, "annapurna-labs,al-eth") {
		if (!of_device_is_available(np))
			continue;
		if (of_property_read_u32(np, "port-id", &port_id))
			continue;
		if (port_id == PCI_SLOT(pdev->devfn))
			return np;
	}

	return NULL;
}

/*
 * The base MAC nvmem cell lives on the 1G port's node (only that port uses NOR
 * directly). The 10G port derives from it, so find the node carrying the cell.
 */
static struct device_node *al_eth_mac_base_of_node(void)
{
	struct device_node *np = NULL;

	for_each_compatible_node(np, NULL, "annapurna-labs,al-eth") {
		if (!of_device_is_available(np))
			continue;
		if (of_property_match_string(np, "nvmem-cell-names",
					     "mac-address") >= 0)
			return np;
	}

	return NULL;
}

/* Read the NOR "EEPROM" base MAC (nvmem cell "mac-address"). */
static int al_eth_mac_addr_nor_base(u8 *addr)
{
	struct device_node *np;
	struct nvmem_cell *cell;
	size_t len;
	void *buf;

	np = al_eth_mac_base_of_node();
	if (!np)
		return -ENODEV;

	cell = of_nvmem_cell_get(np, "mac-address");
	of_node_put(np);
	if (IS_ERR(cell))
		return PTR_ERR(cell);

	buf = nvmem_cell_read(cell, &len);
	nvmem_cell_put(cell);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	if (len != ETH_ALEN) {
		kfree(buf);
		return -EINVAL;
	}

	ether_addr_copy(addr, buf);
	kfree(buf);

	return is_valid_ether_addr(addr) ? 0 : -EINVAL;
}

/*
 * Stock U-Boot prints "mac: [<base>] + [n]" and programs base+n. Carry runs
 * through the 24-bit NIC part only, so the result stays inside the OUI.
 */
static void al_eth_mac_addr_derive(const u8 *base, u8 *out, u32 n)
{
	u32 nic = (base[3] << 16) | (base[4] << 8) | base[5];

	ether_addr_copy(out, base);
	nic = (nic + n) & 0xffffff;
	out[3] = nic >> 16;
	out[4] = nic >> 8;
	out[5] = nic;
}

/*
 * Per-port MAC from NOR only, never the DT: this is the independent authority
 * al_eth_mac_verify() checks the DT and EC against (#344).
 * 1G port = NOR base, 10G port = base+1 (the bytes at NOR +0x6 are
 * unverified and locally administered, so unused, #89).
 */
static int al_eth_mac_addr_nor(unsigned int port_id, u8 *addr, u8 *base,
			       bool *derived, const char **src)
{
	int rc;

	*derived = false;

	rc = al_eth_mac_addr_nor_base(base);
	if (rc)
		return rc;

	if (port_id == AL_ETH_10G_PORT_ID) {
		al_eth_mac_addr_derive(base, addr, AL_ETH_10G_MAC_OFFSET);
		*derived = true;
		*src = "NOR EEPROM 0x1f0000 base + 1";
	} else {
		ether_addr_copy(addr, base);
		*src = "NOR EEPROM 0x1f0000 base";
	}

	return is_valid_ether_addr(addr) ? 0 : -EINVAL;
}

static int al_eth_mac_addr_dt(struct al_eth_adapter *adapter, u8 *addr);

/*
 * Out-of-band MAC cross-check (#222). Never called from probe: a NOR read
 * needs MTD, and a PCI probe is not retried on -EPROBE_DEFER, so depending on
 * it there took both ports down permanently. NOR unreadable is a reported
 * state, not an error.
 */
int al_eth_mac_verify(struct al_eth_adapter *adapter,
		      struct al_eth_mac_check *out)
{
	unsigned int port_id = PCI_SLOT(adapter->pdev->devfn);
	int rc;

	memset(out, 0, sizeof(*out));
	out->port_id = port_id;
	out->nor_src = "unavailable";

	rc = al_eth_mac_addr_read(adapter->ec_base, 0, out->ec);
	if (!rc && is_valid_ether_addr(out->ec)) {
		out->have_ec = true;
		out->ec_src = "EC forwarding table (bootloader)";
	} else {
		out->ec_src = (rc == -ENOENT) ? "never programmed" :
			      (rc ? "unbacked read" : "invalid address");
	}

	if (!al_eth_mac_addr_dt(adapter, out->dt)) {
		out->have_dt = true;
		out->dt_src = "DT mac-address/local-mac-address";
	} else {
		out->dt_src = "not set in DT";
	}

	rc = al_eth_mac_addr_nor(port_id, out->nor, out->nor_base,
				 &out->derived, &out->nor_src);
	if (rc) {
		/* MTD is a module - the cell can simply be absent. */
		out->nor_rc = rc;
		out->nor_src = (rc == -EPROBE_DEFER || rc == -ENODEV) ?
			       "NOR nvmem cell not available (MTD not up?)" :
			       "NOR read failed";
	} else {
		out->have_nor = true;
	}

	out->ec_match = out->have_ec && out->have_nor &&
			ether_addr_equal(out->ec, out->nor);
	out->dt_match = out->have_dt && out->have_nor &&
			ether_addr_equal(out->dt, out->nor);
	/* Every source that is present agrees with NOR. */
	out->match = out->have_ec && out->have_nor && out->ec_match &&
		     (!out->have_dt || out->dt_match);

	return 0;
}

/* DT mac-address/local-mac-address, if present. No MTD dependency, so unlike
 * the nvmem cell this is readable at probe (#340). */
static int al_eth_mac_addr_dt(struct al_eth_adapter *adapter, u8 *addr)
{
	static const char * const props[] = {
		"mac-address", "local-mac-address",
	};
	struct device_node *np;
	int i, rc = -ENOENT;

	np = al_eth_mac_of_node(adapter->pdev);
	if (!np)
		return -ENODEV;

	for (i = 0; i < ARRAY_SIZE(props); i++) {
		if (of_property_read_u8_array(np, props[i], addr, ETH_ALEN))
			continue;
		if (!is_valid_ether_addr(addr))
			continue;
		rc = 0;
		break;
	}

	of_node_put(np);
	return rc;
}

/*
 * DT first, then the EC registers the bootloader programmed from NOR.
 *
 * The EC alone is not a dependable handoff: U-Boot's FLR path zeroes the
 * forwarding table when a stop/init fails, and probe is too early to read the
 * NOR nvmem cell (al_eth binds ~2 s before spi-nor, and a PCI probe is not
 * retried on -EPROBE_DEFER). DT has neither problem. #340.
 *
 * Verification against NOR is out of band - al_eth_mac_verify().
 */
static int al_eth_mac_addr_resolve(struct al_eth_adapter *adapter)
{
	struct device *dev = &adapter->pdev->dev;
	u8 ec_addr[ETH_ALEN];
	int rc;

	rc = al_eth_mac_addr_dt(adapter, adapter->mac_addr);
	if (!rc) {
		dev_info(dev, "MAC from DT: %pM\n", adapter->mac_addr);
		return 0;
	}

	rc = al_eth_mac_addr_read(adapter->ec_base, 0, ec_addr);
	if (rc) {
		dev_err(dev, "no MAC in DT, and bootloader programmed none into the EC forwarding table (rc %d)\n",
			rc);
		eth_zero_addr(adapter->mac_addr);
		return 0;
	}
	if (!is_valid_ether_addr(ec_addr)) {
		dev_err(dev, "bootloader programmed an invalid MAC %pM into the EC\n",
			ec_addr);
		eth_zero_addr(adapter->mac_addr);
		return 0;
	}

	dev_info(dev, "MAC from EC forwarding table (bootloader): %pM\n", ec_addr);
	ether_addr_copy(adapter->mac_addr, ec_addr);
	return 0;
}

static int al_eth_board_params_init(struct al_eth_adapter *adapter)
{
	if (adapter->board_type == ALPINE_NIC) {
		adapter->mac_mode = AL_ETH_MAC_MODE_10GbE_Serial;
		adapter->sfp_detection_needed = false;
		adapter->phy_exist = false;
		adapter->an_en = false;
		adapter->lt_en = false;
		adapter->ref_clk_freq = AL_ETH_REF_FREQ_375_MHZ;
		adapter->mdio_freq = AL_ETH_DEFAULT_MDIO_FREQ_KHZ;
	} else if (adapter->board_type == ALPINE_NIC_V2_10) {
		adapter->mac_mode = AL_ETH_MAC_MODE_10GbE_Serial;
		adapter->sfp_detection_needed = false;
		adapter->phy_exist = false;
		adapter->an_en = false;
		adapter->lt_en = false;
		adapter->ref_clk_freq = AL_ETH_REF_FREQ_500_MHZ;
		adapter->mdio_freq = AL_ETH_DEFAULT_MDIO_FREQ_KHZ;
		adapter->link_config.active_duplex = DUPLEX_FULL;
		adapter->link_config.autoneg = AUTONEG_DISABLE;
		adapter->link_config.active_speed = 10000;
	} else if ((adapter->board_type == ALPINE_NIC_V2_25) ||
			(adapter->board_type == ALPINE_NIC_V2_25_DUAL)) {
		struct al_eth_board_params params;
		int rc;

		adapter->mac_mode = AL_ETH_MAC_MODE_KR_LL_25G;
		adapter->sfp_detection_needed = false;
		adapter->phy_exist = false;
		adapter->an_en = false;
		adapter->lt_en = false;
		adapter->ref_clk_freq = AL_ETH_REF_FREQ_500_MHZ;
		adapter->mdio_freq = AL_ETH_DEFAULT_MDIO_FREQ_KHZ;
		adapter->link_config.active_duplex = DUPLEX_FULL;
		adapter->link_config.autoneg = AUTONEG_DISABLE;

		/* Absent/invalid regs are seeded from DT (#221). */
		rc = al_eth_board_params_load(adapter, &params);
		if (rc)
			return rc;

		adapter->phy_if = params.phy_if;

		switch (params.media_type) {
		case AL_ETH_BOARD_MEDIA_TYPE_25G_10G_AUTO:
			al_eth_get_serdes_25g_speed(adapter, &adapter->link_config.active_speed);
			if (rc) {
				netdev_err(adapter->netdev, "Invalid speed read from 25G serdes\n");
				return rc;
			}
			break;
		case AL_ETH_BOARD_MEDIA_TYPE_25G:
			adapter->link_config.active_speed = 25000;
			break;
		case AL_ETH_BOARD_MEDIA_TYPE_10GBASE_SR:
		default:
			adapter->link_config.active_speed = 10000;
			break;
		}
	} else if (adapter->board_type == ALPINE_INTEGRATED) {
		struct al_eth_board_params params;
		int rc;

		adapter->auto_speed = false;

		/* Absent/invalid regs are seeded from DT (#221). */
		rc = al_eth_board_params_load(adapter, &params);
		if (rc)
			return rc;

		adapter->phy_exist = params.phy_exist == AL_TRUE;
		adapter->phy_addr = params.phy_mdio_addr;
		adapter->an_en = params.autoneg_enable;
		adapter->lt_en = params.kr_lt_enable;
		adapter->serdes_grp = params.serdes_grp;
		adapter->serdes_lane = params.serdes_lane;
		adapter->sfp_detection_needed = params.sfp_plus_module_exist;
		adapter->i2c_adapter_id = params.i2c_adapter_id;
		adapter->ref_clk_freq = params.ref_clk_freq;
		adapter->dont_override_serdes = params.dont_override_serdes;
		adapter->link_config.active_duplex = !params.half_duplex;
		adapter->link_config.autoneg = (adapter->phy_exist) ?
			(params.an_mode == AL_ETH_BOARD_AUTONEG_IN_BAND) :
			(!params.an_disable);
		adapter->link_config.force_1000_base_x = params.force_1000_base_x;
		adapter->retimer.exist = params.retimer_exist;
		adapter->retimer.type = params.retimer_type;
		adapter->retimer.bus_id = params.retimer_bus_id;
		adapter->retimer.i2c_addr = params.retimer_i2c_addr;
		adapter->retimer.channel = params.retimer_channel;
		adapter->retimer.tx_channel = params.retimer_tx_channel;
		adapter->phy_if = params.phy_if;
		adapter->kr_fec_enable = params.kr_fec_enable;
		adapter->auto_fec_enable = params.auto_fec_enable;
		adapter->gpio_spd_1g_10g = params.gpio_spd_1g_10g;
		adapter->gpio_spd_25g = params.gpio_spd_25g;
		adapter->gpio_sfp_present = params.gpio_sfp_present;

		switch (params.speed) {
		default:
			dev_warn(&adapter->pdev->dev,
				"%s: invalid speed (%d)\n", __func__,
				params.speed);
			adapter->link_config.active_speed = 1000;
			break;
		case AL_ETH_BOARD_1G_SPEED_1000M:
			adapter->link_config.active_speed = 1000;
			break;
		case AL_ETH_BOARD_1G_SPEED_100M:
			adapter->link_config.active_speed = 100;
			break;
		case AL_ETH_BOARD_1G_SPEED_10M:
			adapter->link_config.active_speed = 10;
			break;
		}

		switch (params.mdio_freq) {
		default:
			dev_warn(&adapter->pdev->dev,
			"%s: invalid mdio freq (%d)\n", __func__,
			params.mdio_freq);
			adapter->mdio_freq = 2500;
			break;
		case AL_ETH_BOARD_MDIO_FREQ_2_5_MHZ:
			adapter->mdio_freq = 2500;
			break;
		case AL_ETH_BOARD_MDIO_FREQ_1_MHZ:
			adapter->mdio_freq = 1000;
			break;
		}

		switch (params.media_type) {
		case AL_ETH_BOARD_MEDIA_TYPE_RGMII:
			if (params.sfp_plus_module_exist == AL_TRUE) {
				/* Backward compatibility */
				adapter->mac_mode = AL_ETH_MAC_MODE_SGMII;
			} else if (params.phy_mdio_addr == 0x11) {
				/* UDM Pro port 3 (switch uplink): RGMII, no standard PHY.
				 * Set phy_exist=false so al_eth_up calls link_config
				 * directly instead of waiting for a PHY driver.
				 * Stock kernel has a PHY driver for this; we don't.
				 */
				adapter->mac_mode = AL_ETH_MAC_MODE_RGMII;
				adapter->phy_exist = false;
				adapter->link_config.active_speed = 1000;
				adapter->link_config.active_duplex = 1;
			} else {
				adapter->mac_mode = AL_ETH_MAC_MODE_RGMII;
			}

			adapter->use_lm = false;
			break;
		case AL_ETH_BOARD_MEDIA_TYPE_SGMII:
			adapter->mac_mode = AL_ETH_MAC_MODE_SGMII;
			adapter->max_speed = AL_ETH_LM_MAX_SPEED_1G;
			adapter->use_lm = true;
			break;
		case AL_ETH_BOARD_MEDIA_TYPE_SGMII_2_5G:
			adapter->mac_mode = AL_ETH_MAC_MODE_SGMII_2_5G;
			adapter->use_lm = false;
			break;
		case AL_ETH_BOARD_MEDIA_TYPE_10GBASE_SR:
			adapter->mac_mode = AL_ETH_MAC_MODE_10GbE_Serial;
			adapter->max_speed = AL_ETH_LM_MAX_SPEED_10G;
			adapter->use_lm = true;
			break;
		case AL_ETH_BOARD_MEDIA_TYPE_AUTO_DETECT:
			adapter->sfp_detection_needed = AL_TRUE;
			adapter->max_speed = AL_ETH_LM_MAX_SPEED_10G;
			adapter->auto_speed = false;
			adapter->use_lm = true;
			break;
		case AL_ETH_BOARD_MEDIA_TYPE_AUTO_DETECT_AUTO_SPEED:
			adapter->sfp_detection_needed = AL_TRUE;
			adapter->max_speed = AL_ETH_LM_MAX_SPEED_10G;
			adapter->auto_speed = true;
			adapter->mac_mode_set = false;
			adapter->use_lm = true;
			break;
		case AL_ETH_BOARD_MEDIA_TYPE_NBASE_T:
			adapter->mac_mode = AL_ETH_MAC_MODE_10GbE_Serial;
			adapter->max_speed = AL_ETH_LM_MAX_SPEED_10G;
			adapter->phy_fixup_needed = true;
			break;
		case AL_ETH_BOARD_MEDIA_TYPE_25G:
			adapter->sfp_detection_needed = AL_TRUE;
			adapter->mac_mode = AL_ETH_MAC_MODE_KR_LL_25G;
			adapter->use_lm = true;
			adapter->max_speed = AL_ETH_LM_MAX_SPEED_25G;
			break;
		case AL_ETH_BOARD_MEDIA_TYPE_25G_10G_AUTO:
			adapter->sfp_detection_needed = AL_TRUE;
			adapter->mac_mode = AL_ETH_MAC_MODE_KR_LL_25G;
			adapter->use_lm = true;
			adapter->max_speed = AL_ETH_LM_MAX_SPEED_25G;
			adapter->speed_detection = true;
			adapter->auto_speed = true;
			break;
		default:
			dev_err(&adapter->pdev->dev,
				"%s: unsupported media type %d\n",
				__func__, params.media_type);
			return -1;
		}
		dev_info(&adapter->pdev->dev,
			"Board info: phy exist %s. phy addr %d. mdio freq %u Khz. SFP connected %s. media %d\n",
			params.phy_exist == AL_TRUE ? "Yes" : "No",
			params.phy_mdio_addr,
			adapter->mdio_freq,
			params.sfp_plus_module_exist == AL_TRUE ? "Yes" : "No",
			params.media_type);
	} else {
			dev_err(&adapter->pdev->dev,
				"%s: unsupported board type %d\n",
				__func__, adapter->board_type);
			return -EPERM;
	}

	return al_eth_mac_addr_resolve(adapter);
}

static inline void
al_eth_flow_ctrl_init(struct al_eth_adapter *adapter)
{
	uint8_t default_flow_ctrl;

	default_flow_ctrl = AL_ETH_FLOW_CTRL_TX_PAUSE;
	default_flow_ctrl |= AL_ETH_FLOW_CTRL_RX_PAUSE;

	adapter->link_config.flow_ctrl_supported = default_flow_ctrl;
}

static int
al_eth_flow_ctrl_config(struct al_eth_adapter *adapter)
{
	struct al_eth_flow_control_params *flow_ctrl_params;
	uint8_t active = adapter->link_config.flow_ctrl_active;
	int i;
	int rc;

	flow_ctrl_params = &adapter->flow_ctrl_params;
	memset(flow_ctrl_params, 0, sizeof(*flow_ctrl_params));

	flow_ctrl_params->type = AL_ETH_FLOW_CONTROL_TYPE_LINK_PAUSE;
	flow_ctrl_params->obay_enable =
		((active & AL_ETH_FLOW_CTRL_RX_PAUSE) != 0);
	flow_ctrl_params->gen_enable =
		((active & AL_ETH_FLOW_CTRL_TX_PAUSE) != 0);

	flow_ctrl_params->rx_fifo_th_high = AL_ETH_FLOW_CTRL_RX_FIFO_TH_HIGH;
	flow_ctrl_params->rx_fifo_th_low = AL_ETH_FLOW_CTRL_RX_FIFO_TH_LOW;
	flow_ctrl_params->quanta = AL_ETH_FLOW_CTRL_QUANTA;
	flow_ctrl_params->quanta_th = AL_ETH_FLOW_CTRL_QUANTA_TH;

	/* map priority to queue index, queue id = priority/2 */
	for (i = 0; i < AL_ETH_FWD_PRIO_TABLE_NUM; i++)
		flow_ctrl_params->prio_q_map[adapter->udma_num][i] =  1 << (i >> 1);

	rc = al_eth_flow_control_config(&adapter->hal_adapter, flow_ctrl_params);
	if (rc)
		netdev_err(adapter->netdev, "%s: failed to configure flow control (rc %d)\n",
			   __func__, rc);

	return rc;
}

static void
al_eth_flow_ctrl_enable(struct al_eth_adapter *adapter)
{
	/* change the active configuration to the default / force by ethtool
	 * and call to configure */
	adapter->link_config.flow_ctrl_active =
		adapter->link_config.flow_ctrl_supported;

	al_eth_flow_ctrl_config(adapter);
}

static void
al_eth_flow_ctrl_disable(struct al_eth_adapter *adapter)
{
	adapter->link_config.flow_ctrl_active = 0;
	al_eth_flow_ctrl_config(adapter);
}

static uint8_t al_eth_flow_ctrl_mutual_cap_get(struct al_eth_adapter *adapter)
{
	struct phy_device *phydev = adapter->phydev;

	struct al_eth_link_config *link_config = &adapter->link_config;
	uint8_t peer_flow_ctrl = AL_ETH_FLOW_CTRL_AUTONEG;
	uint8_t new_flow_ctrl = AL_ETH_FLOW_CTRL_AUTONEG;

	if (phydev->pause)
		peer_flow_ctrl |= (AL_ETH_FLOW_CTRL_TX_PAUSE | AL_ETH_FLOW_CTRL_RX_PAUSE);
	if (phydev->asym_pause)
		peer_flow_ctrl ^= (AL_ETH_FLOW_CTRL_RX_PAUSE);

	/*
	 * in autoneg mode, supported flow ctrl is also
	 * the current advertising
	 */
	if ((peer_flow_ctrl & AL_ETH_FLOW_CTRL_TX_PAUSE) ==
	    (link_config->flow_ctrl_supported & AL_ETH_FLOW_CTRL_TX_PAUSE))
		new_flow_ctrl |= AL_ETH_FLOW_CTRL_TX_PAUSE;
	if ((peer_flow_ctrl & AL_ETH_FLOW_CTRL_RX_PAUSE) ==
		(link_config->flow_ctrl_supported & AL_ETH_FLOW_CTRL_RX_PAUSE))
		new_flow_ctrl |= AL_ETH_FLOW_CTRL_RX_PAUSE;

	return new_flow_ctrl;
}


static int al_eth_hw_init_adapter(struct al_eth_adapter *adapter)
{
	struct al_eth_adapter_params *params = &adapter->eth_hal_params;
	struct al_udma_gen_tgtid_conf	conf;
	struct al_udma_gen_tgtid_msix_conf msix_conf;
	struct unit_regs __iomem	*unit_regs;

	int rc;
	int i;
	int tgtid;

	params->rev_id = adapter->rev_id;
	params->udma_id = adapter->udma_num;
	params->enable_rx_parser = 1; /* enable rx epe parser*/
	params->udma_regs_base = adapter->udma_base; /* UDMA register base address */
	params->ec_regs_base = adapter->ec_base; /* Ethernet controller registers base address */
	params->mac_regs_base = adapter->mac_base; /* Ethernet MAC registers base address */
	params->name = adapter->name;
	params->serdes_lane = adapter->serdes_lane;

	rc = al_eth_adapter_init(&adapter->hal_adapter, params);
	if (rc)
		netdev_err(adapter->netdev, "%s failed at hal init! (rc %d)\n", __func__, rc);

	/* Verified, not assumed: the PCI quirk this used to name doesn't
	 * exist in this kernel tree. Actually set via DTS `dma-coherent`;
	 * this reads the real per-device flag back. See #188. */
	netdev_info(adapter->netdev, "%s: DMA coherent: %s\n", __func__,
		    dev_dma_coherent(&adapter->pdev->dev) ? "yes" : "no");

	if (IS_NIC(adapter->board_type)) {
		/* in pcie NIC mode, force eth UDMA to access PCIE0 using the tgtid */
		if (adapter->rev_id >= AL_ETH_REV_ID_1) {

			if (adapter->rev_id < AL_ETH_REV_ID_3)
				tgtid = 0x100;
			else {
				if ((adapter->board_type == ALPINE_NIC_V2_25_DUAL) &&
						(PCI_FUNC(adapter->pdev->devfn) == 1))
					tgtid = 0x8001;
				else
					tgtid = 0x8000;
			}

#ifdef CONFIG_AL_ETH_SRIOV
			if (!(adapter->pdev->is_physfn)) {
				netdev_err(adapter->netdev, "setting tgtid to 0x1\n");
				if (adapter->rev_id < AL_ETH_REV_ID_3)
					tgtid = 0x101;
				else
					tgtid = 0x8010;
			}
#endif
			for (i = 0; i < DMA_MAX_Q; i++) {
				conf.tx_q_conf[i].queue_en = AL_TRUE;
				conf.tx_q_conf[i].desc_en = AL_FALSE;
				conf.tx_q_conf[i].tgtid = tgtid; /* for access from PCIE0 */
				conf.rx_q_conf[i].queue_en = AL_TRUE;
				conf.rx_q_conf[i].desc_en = AL_FALSE;
				conf.rx_q_conf[i].tgtid = tgtid; /* for access from PCIE0 */
			}
			al_udma_gen_tgtid_conf_set(adapter->udma_base, &conf);

			/* force MSIX to access PCIE 0 using the tgtid */
			msix_conf.access_en = AL_TRUE;
			msix_conf.sel = AL_TRUE;
			al_udma_gen_tgtid_msix_conf_set(adapter->udma_base, &msix_conf);

			unit_regs = (struct unit_regs __iomem *)params->udma_regs_base;
			WARN_ON_ONCE(al_iofic_msix_tgtid_attributes_config(
				&unit_regs->gen.interrupt_regs.main_iofic,
				AL_INT_GROUP_A, 0, tgtid, AL_TRUE));
			for (i = 0; i < DMA_MAX_Q; i++) {
				WARN_ON_ONCE(al_iofic_msix_tgtid_attributes_config(
					&unit_regs->gen.interrupt_regs.main_iofic,
					AL_INT_GROUP_B, i, tgtid, AL_TRUE));
				WARN_ON_ONCE(al_iofic_msix_tgtid_attributes_config(
					&unit_regs->gen.interrupt_regs.main_iofic,
					AL_INT_GROUP_C, i, tgtid, AL_TRUE));
			}
		}
	}
	return rc;
}

/* Serialise the KR PCS addr/data pair with the phylink poll (#310). RGMII has no SerDes group. */
static void al_eth_pcs_lock(struct al_eth_adapter *adapter)
{
	if (adapter->mac_mode != AL_ETH_MAC_MODE_RGMII && adapter->serdes_phy)
		al_serdes_phy_group_lock(adapter->serdes_phy);
}

static void al_eth_pcs_unlock(struct al_eth_adapter *adapter)
{
	if (adapter->mac_mode != AL_ETH_MAC_MODE_RGMII && adapter->serdes_phy)
		al_serdes_phy_group_unlock(adapter->serdes_phy);
}

static int al_eth_hw_init(struct al_eth_adapter *adapter)
{
	int rc;
	enum al_eth_mdio_type mdio_type;

	netdev_dbg(adapter->netdev, "Init adapter\n");
	rc = al_eth_hw_init_adapter(adapter);
	if (rc)
		return rc;

	/**
	 * In NIC mode, dont do mac_config to prevent reset of FEC settings
	 * (the device should do mac_config once on init)
	 **/
	if (!IS_NIC(adapter->board_type)) {
		netdev_dbg(adapter->netdev, "mac config\n");

		al_eth_pcs_lock(adapter);
		rc = al_eth_mac_config(&adapter->hal_adapter, adapter->mac_mode);
		al_eth_pcs_unlock(adapter);
		if (rc < 0) {
			netdev_err(adapter->netdev, "%s failed to configure mac! (rc %d)\n",
				   __func__, rc);
			return rc;
		}
	} else
		adapter->hal_adapter.mac_mode = adapter->mac_mode;

	if ((adapter->mac_mode == AL_ETH_MAC_MODE_SGMII) ||
		(adapter->mac_mode == AL_ETH_MAC_MODE_RGMII && adapter->phy_exist == AL_FALSE)) {
		netdev_err(adapter->netdev, "link config (0x%x)\n", adapter->mac_mode);

		rc = al_eth_mac_link_config(&adapter->hal_adapter,
			adapter->link_config.force_1000_base_x,
			adapter->link_config.autoneg,
			adapter->link_config.active_speed,
			adapter->link_config.active_duplex);
		if (rc) {
			netdev_err(adapter->netdev,
				"%s failed to configure link parameters!\n", __func__);
			return rc;
		}
	}


	netdev_dbg(adapter->netdev, "mdio config\n");
	if (adapter->phy_if == AL_ETH_BOARD_PHY_IF_XMDIO) {
		mdio_type = AL_ETH_MDIO_TYPE_CLAUSE_45;
	} else
		mdio_type = AL_ETH_MDIO_TYPE_CLAUSE_22;

	rc = al_eth_mdio_config(&adapter->hal_adapter, mdio_type,
		AL_TRUE/*shared_mdio_if*/,
		adapter->ref_clk_freq, adapter->mdio_freq);
	if (rc) {
		netdev_err(adapter->netdev, "%s failed at mdio config! (rc %d)\n", __func__, rc);
		return rc;
	}

	netdev_dbg(adapter->netdev, "flow ctrl config\n");
	al_eth_flow_ctrl_init(adapter);

	return rc;
}

static int al_eth_hw_stop(struct al_eth_adapter *adapter)
{
	/* Best-effort teardown - a table-set failure here shouldn't abort
	 * hw_stop (we're shutting down regardless), but the caller should
	 * still be able to tell something didn't go cleanly. Each helper
	 * already logs its own failure via netdev_err, so this only
	 * aggregates - no double-logging. */
	int rc = 0;
	int sub_rc;

	sub_rc = al_eth_mac_stop(&adapter->hal_adapter);
	if (sub_rc) {
		netdev_err(adapter->netdev, "%s: failed to stop mac (rc %d)\n", __func__, sub_rc);
		rc = -EIO;
	}

	if (adapter->udma_num != 0) {
		/* if NIC mode, steer all packets to udma 0*/
		if (al_eth_mac_table_unicast_add(adapter, AL_ETH_MAC_TABLE_UNICAST_IDX_BASE,
			adapter->mac_addr, 1))
			rc = -EIO;
		if (al_eth_mac_table_broadcast_add(adapter, AL_ETH_MAC_TABLE_BROADCAST_IDX, 1))
			rc = -EIO;
		if (al_eth_mac_table_promiscuous_set(adapter, true, 1))
			rc = -EIO;
	}

	/* wait till pending rx packets written and UDMA becomes idle,
	 * the MAC has ~10KB fifo, 10us should be enought time for the
	 * UDMA to write to the memory
	 */
	udelay(100);
	/* a queue that would not reset is reported by the call itself */
	if (al_eth_udma_queues_reset_all(adapter))
		rc = -EIO;
	sub_rc = al_eth_adapter_stop(&adapter->hal_adapter);
	if (sub_rc) {
		netdev_err(adapter->netdev, "%s: failed to stop adapter (rc %d)\n", __func__, sub_rc);
		rc = -EIO;
	}
	adapter->flags |= AL_ETH_FLAG_RESET_REQUESTED;

	/* disable flow ctrl to avoid pause packets*/
	al_eth_flow_ctrl_disable(adapter);

	return rc;
}

static int al_eth_change_mtu(struct net_device *dev, int new_mtu)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	int max_frame = new_mtu + ETH_HLEN + ETH_FCS_LEN + VLAN_HLEN;
	int rc;

	if ((new_mtu < AL_ETH_MIN_MTU) || (new_mtu > AL_ETH_MAX_MTU)) {
		netdev_err(dev, "Invalid MTU setting\n");
		return -EINVAL;
	}

	netdev_dbg(adapter->netdev, "changing MTU from %d to %d\n", dev->mtu, new_mtu);
	rc = al_eth_rx_pkt_limit_config(&adapter->hal_adapter,
		AL_ETH_MIN_FRAME_LEN, max_frame);
	if (rc) {
		netdev_err(adapter->netdev, "%s: failed to configure rx pkt limits (rc %d)\n",
			   __func__, rc);
		return rc;
	}

	/* dev->mtu is set by the network stack after ndo_change_mtu returns 0 */
	WRITE_ONCE(dev->mtu, new_mtu);

	return 0;
}

/**
 * al_eth_intr_msix_all - MSIX Interrupt Handler for all interrupts
 * @irq: interrupt number
 * @data: pointer to a network interface device structure
 **/
static irqreturn_t al_eth_intr_msix_all(int irq, void *data)
{
	return IRQ_HANDLED;
}

/**
 * al_eth_intr_msix_mgmt - MSIX Interrupt Handler for Management interrupts
 * @irq: interrupt number
 * @data: pointer to a network interface device structure
 **/
static irqreturn_t al_eth_intr_msix_mgmt(int irq, void *data)
{
	/* Secondary group A/B aggregate the UDMA M2S/S2M causes. The HAL's
	 * *_ERROR_INTS masks pick out the parity/AXI faults that risk data
	 * corruption; everything else in these groups is a back-pressure hint
	 * (no-desc, prefetch promotion, header split) and is not fatal (#175). */
	struct al_eth_adapter *adapter = data;
	struct unit_regs __iomem *regs_base = (struct unit_regs __iomem *)adapter->udma_base;
	uint32_t cause_d, cause_a, cause_b, err_a, err_b, hints;
	uint32_t a, b;
	int i;

	/* Group D latches the secondary summary on its rising edge only: clear D
	 * first, then drain A and B until both read zero in one pass. A cause left
	 * set keeps the summary high with no new edge, and the handler goes deaf
	 * (#379). A cause landing after the zero pass is a fresh edge. */
	cause_d = al_udma_iofic_read_and_clear_cause(regs_base,
					   AL_UDMA_IOFIC_LEVEL_PRIMARY,
					   AL_INT_GROUP_D);
	cause_a = 0;
	cause_b = 0;
	for (i = 0; i < AL_ETH_MGMT_DRAIN_PASSES; i++) {
		a = al_udma_iofic_read_and_clear_cause(regs_base,
					   AL_UDMA_IOFIC_LEVEL_SECONDARY,
					   AL_INT_GROUP_A);
		b = al_udma_iofic_read_and_clear_cause(regs_base,
					   AL_UDMA_IOFIC_LEVEL_SECONDARY,
					   AL_INT_GROUP_B);
		if (!a && !b)
			break;
		cause_a |= a;
		cause_b |= b;
	}

	err_a = cause_a & AL_UDMA_IOFIC_2ND_GROUP_A_ERROR_INTS;
	err_b = cause_b & AL_UDMA_IOFIC_2ND_GROUP_B_ERROR_INTS;
	hints = (cause_a & ~AL_UDMA_IOFIC_2ND_GROUP_A_ERROR_INTS) |
		(cause_b & ~AL_UDMA_IOFIC_2ND_GROUP_B_ERROR_INTS);

	u64_stats_update_begin(&adapter->syncp);
	if (err_a)
		adapter->dev_stats.udma_m2s_errors++;
	if (err_b)
		adapter->dev_stats.udma_s2m_errors++;
	if (hints)
		adapter->dev_stats.udma_hints++;
	u64_stats_update_end(&adapter->syncp);

	if (err_a || err_b) {
		netdev_err(adapter->netdev,
			   "UDMA error: grpD 0x%x, M2S 0x%x, S2M 0x%x - resetting interface\n",
			   cause_d, err_a, err_b);
		u64_stats_update_begin(&adapter->syncp);
		adapter->dev_stats.udma_resets++;
		u64_stats_update_end(&adapter->syncp);
		schedule_work(&adapter->reset_task);
	} else if (cause_d || hints) {
		net_warn_ratelimited("%s: UDMA hint: grpD 0x%x, M2S 0x%x, S2M 0x%x\n",
				     netdev_name(adapter->netdev), cause_d,
				     cause_a, cause_b);
	}

	/* Group A auto-masks when it fires, so without this the mgmt interrupt
	 * is delivered exactly ONCE per up() and every later UDMA error is
	 * silent - which makes "no errors were logged" meaningless (#175). */
	al_udma_iofic_unmask(regs_base, AL_UDMA_IOFIC_LEVEL_PRIMARY,
			     AL_INT_GROUP_A, AL_INT_GROUP_A_GROUP_D_SUM);

	return IRQ_HANDLED;
}

/**
 * al_eth_intr_msix_tx - MSIX Interrupt Handler for Tx
 * @irq: interrupt number
 * @data: pointer to a network interface private napi device structure
 **/
static irqreturn_t al_eth_intr_msix_tx(int irq, void *data)
{
	struct al_eth_napi *al_napi = data;

	pr_debug("%s\n", __func__);
	napi_schedule(&al_napi->napi);

	return IRQ_HANDLED;
}

/**
 * al_eth_intr_msix_rx - MSIX Interrupt Handler for Rx
 * @irq: interrupt number
 * @data: pointer to a network interface private napi device structure
 **/
static irqreturn_t al_eth_intr_msix_rx(int irq, void *data)
{
	struct al_eth_napi *al_napi = data;

	pr_debug("%s\n", __func__);
	napi_schedule(&al_napi->napi);
	return IRQ_HANDLED;
}

static int al_init_rx_cpu_rmap(struct al_eth_adapter *adapter)
{
#ifdef CONFIG_RFS_ACCEL
	unsigned int i;
	int rc;

	adapter->netdev->rx_cpu_rmap = alloc_irq_cpu_rmap(adapter->num_rx_queues);
	if (!adapter->netdev->rx_cpu_rmap)
		return -ENOMEM;
	for (i = 0; i < adapter->num_rx_queues; i++) {
		int	irq_idx = AL_ETH_RXQ_IRQ_IDX(adapter, i);

		rc = irq_cpu_rmap_add(adapter->netdev->rx_cpu_rmap,
				      adapter->msix_entries[irq_idx].vector);
		if (rc) {
			free_irq_cpu_rmap(adapter->netdev->rx_cpu_rmap);
			adapter->netdev->rx_cpu_rmap = NULL;
			return rc;
		}
	}
#endif
	return 0;
}

/* pci_enable_msix_exact(), not pci_alloc_irq_vectors(): the UDMA IOFIC hard-wires
 * each cause to a fixed MSI-X table entry (mgmt 2, rx 3..6, tx 7..10), and only
 * this API lets us name a sparse .entry set. pci_alloc_irq_vectors() always takes
 * 0..n-1 and its affinity spreading would fight the fixed queue->entry map (#177). */
static void al_eth_enable_msix(struct al_eth_adapter *adapter)
{
	int i, msix_vecs, rc;

	msix_vecs  = 1 + adapter->num_rx_queues + adapter->num_tx_queues;

	dev_dbg(&adapter->pdev->dev, "Try to enable MSIX, vectors %d\n",
			msix_vecs);

	adapter->msix_entries = kcalloc(msix_vecs,
					sizeof(struct msix_entry), GFP_KERNEL);

	if (!adapter->msix_entries) {
		dev_err(&adapter->pdev->dev, "failed to allocate msix_entries, vectors %d\n",
			msix_vecs);

		return;
	}

	/* management vector (GROUP_A) @2*/
	adapter->msix_entries[AL_ETH_MGMT_IRQ_IDX].entry = 2;
	adapter->msix_entries[AL_ETH_MGMT_IRQ_IDX].vector = 0;

	/* rx queues start @3 */
	for (i = 0; i < adapter->num_rx_queues; i++) {
		int	irq_idx = AL_ETH_RXQ_IRQ_IDX(adapter, i);

		adapter->msix_entries[irq_idx].entry = 3 + i;
		adapter->msix_entries[irq_idx].vector = 0;
	}
	/* tx queues start @7 */
	for (i = 0; i < adapter->num_tx_queues; i++) {
		int	irq_idx = AL_ETH_TXQ_IRQ_IDX(adapter, i);

		adapter->msix_entries[irq_idx].entry = 3 + AL_ETH_MAX_HW_QUEUES + i;
		adapter->msix_entries[irq_idx].vector = 0;
	}

	rc = -ENOSPC;
	while (msix_vecs >= 1) {
		rc = pci_enable_msix_exact(adapter->pdev, adapter->msix_entries, msix_vecs);
		if (rc <= 0)
			break;
		if (rc > 0)
			msix_vecs = 1; /* if we can't allocate all, then try only 1; */
	}

	if (rc != 0) {
		dev_dbg(&adapter->pdev->dev, "failed to enable MSIX, vectors %d\n",
			   msix_vecs);
		adapter->msix_vecs = 0;
		kfree(adapter->msix_entries);
		adapter->msix_entries = NULL;
		dev_dbg(&adapter->pdev->dev, "%s %d\n", __func__, __LINE__);

		return;
	}
	dev_dbg(&adapter->pdev->dev, "enable MSIX, vectors %d\n", msix_vecs);

	/* enable MSIX in the msix capability of the eth controller
	 * as the pci_enable_msix enables it in the pcie unit capability
	 */
	if (IS_NIC(adapter->board_type))
		writew(PCI_MSIX_FLAGS_ENABLE,
			adapter->internal_pcie_base + 0x1000 * adapter->udma_num + 0x92);

	if (msix_vecs >= 1) {
		if (al_init_rx_cpu_rmap(adapter))
			dev_warn(&adapter->pdev->dev, "failed to map irqs to cpus\n");
	}

	adapter->msix_vecs = msix_vecs;
	adapter->flags |= AL_ETH_FLAG_MSIX_ENABLED;
}

/* This function initializes the initial interrupt moderation table (which can be changed through a
 * sysfs exposed interace (as opposed to the default interrtupt moderation table which cannot).
 */
static void al_eth_configure_intr_moderation_table(struct al_eth_intr_moderation_entry
						*intr_moderation_table)
{
	unsigned int i;

	for (i = 0; i < AL_ETH_INTR_MAX_NUM_OF_LEVELS; i++) {
		intr_moderation_table[i].intr_moderation_interval =
			initial_moderation_table[i].intr_moderation_interval;
		intr_moderation_table[i].packets_per_interval =
			initial_moderation_table[i].packets_per_interval;
		intr_moderation_table[i].bytes_per_interval =
			initial_moderation_table[i].bytes_per_interval;
	}
}


/* This function initializes the static default_moderation_table interval values according to the
 * actual SB clock of the chip we are running on
 */
static void al_eth_init_intr_default_moderation_table_intervals(struct al_eth_adapter *adapter)
{
	uint sb_clk_freq = AL_ETH_REF_CLK_FREQ_TO_HZ(adapter->ref_clk_freq) / 1000;

	default_moderation_table[AL_ETH_INTR_MODERATION_LOWEST].intr_moderation_interval =
		AL_ETH_INTR_LOWEST_VALUE(sb_clk_freq);
	default_moderation_table[AL_ETH_INTR_MODERATION_LOW].intr_moderation_interval =
		AL_ETH_INTR_LOW_VALUE(sb_clk_freq);
	default_moderation_table[AL_ETH_INTR_MODERATION_MID].intr_moderation_interval =
		AL_ETH_INTR_MID_VALUE(sb_clk_freq);
	default_moderation_table[AL_ETH_INTR_MODERATION_HIGH].intr_moderation_interval =
		AL_ETH_INTR_HIGH_VALUE(sb_clk_freq);
	default_moderation_table[AL_ETH_INTR_MODERATION_HIGHEST].intr_moderation_interval =
		AL_ETH_INTR_HIGHEST_VALUE(sb_clk_freq);
}


void al_eth_initial_moderation_table_restore_default(void)
{
	int i;

	for (i = 0; i < AL_ETH_INTR_MAX_NUM_OF_LEVELS; i++)
		initial_moderation_table[i] = default_moderation_table[i];
}


void al_eth_init_intr_moderation_entry(enum al_eth_intr_moderation_level level,
		struct al_eth_intr_moderation_entry *entry)
{
	if (level >= AL_ETH_INTR_MAX_NUM_OF_LEVELS)
		return;

	initial_moderation_table[level].intr_moderation_interval =
			entry->intr_moderation_interval;
	initial_moderation_table[level].packets_per_interval =
			entry->packets_per_interval;
	initial_moderation_table[level].bytes_per_interval =
			entry->bytes_per_interval;
}

void al_eth_get_intr_moderation_entry(enum al_eth_intr_moderation_level level,
	struct al_eth_intr_moderation_entry *entry)
{
	if (level >= AL_ETH_INTR_MAX_NUM_OF_LEVELS)
		return;

	entry->intr_moderation_interval =
			initial_moderation_table[level].intr_moderation_interval;
	entry->packets_per_interval =
			initial_moderation_table[level].packets_per_interval;
	entry->bytes_per_interval =
			initial_moderation_table[level].bytes_per_interval;
}

static void al_eth_update_intr_moderation(struct al_eth_adapter *adapter, unsigned int qid,
		enum al_eth_direction direction)
{
	struct al_eth_ring *ring;
	unsigned int packets, bytes;
	unsigned int smoothed_interval;
	enum al_eth_intr_moderation_level current_moderation_indx, new_moderation_indx;
	struct al_eth_intr_moderation_entry *intr_moderation_table = adapter->intr_moderation_table;
	struct al_eth_intr_moderation_entry current_moderation_entry;
	struct al_eth_intr_moderation_entry preceding_moderation_entry;
	struct al_eth_intr_moderation_entry new_moderation_entry;
	struct unit_regs *udma_base = (struct unit_regs *)(adapter->udma_base);

	if (direction == AL_ETH_TX)
		ring = &adapter->tx_ring[qid];
	else
		ring = &adapter->rx_ring[qid];
	pr_debug("qid=%d\n", qid);

	packets = ring->packets;
	bytes = ring->bytes;

	if (!packets || !bytes)
		return;

	current_moderation_indx = ring->moderation_table_indx;
	if (current_moderation_indx >=  AL_ETH_INTR_MAX_NUM_OF_LEVELS) {
		netdev_dbg(adapter->netdev, "Wrong moderation index\n");
		return;
	}
	current_moderation_entry = intr_moderation_table[current_moderation_indx];

	new_moderation_indx = current_moderation_indx;

	if (current_moderation_indx == AL_ETH_INTR_MODERATION_LOWEST) {
		if ((packets > current_moderation_entry.packets_per_interval) ||
				(bytes > current_moderation_entry.bytes_per_interval))
			new_moderation_indx = current_moderation_indx + 1;
	} else {
		preceding_moderation_entry = intr_moderation_table[current_moderation_indx - 1];

		if ((packets <= preceding_moderation_entry.packets_per_interval) ||
				(bytes <= preceding_moderation_entry.bytes_per_interval))
			new_moderation_indx = current_moderation_indx - 1;

		else if ((packets > current_moderation_entry.packets_per_interval) ||
				(bytes > current_moderation_entry.bytes_per_interval)) {
			if (current_moderation_indx != AL_ETH_INTR_MODERATION_HIGHEST)
				new_moderation_indx = current_moderation_indx + 1;
		}
	}
	new_moderation_entry = intr_moderation_table[new_moderation_indx];

	ring->packets = 0;
	ring->bytes = 0;

	smoothed_interval = ((new_moderation_entry.intr_moderation_interval * 4 +
			6 * ring->smoothed_interval) + 5) / 10;
	ring->smoothed_interval = smoothed_interval;
	ring->moderation_table_indx = new_moderation_indx;

	if (direction == AL_ETH_TX) {
		pr_debug("new tx interval:%d\n", smoothed_interval);
		WARN_ON_ONCE(al_iofic_msix_moder_interval_config(
				&udma_base->gen.interrupt_regs.main_iofic,
				AL_INT_GROUP_C, qid, smoothed_interval));
	} else { /* RX */
		pr_debug("interval:%d\n", smoothed_interval);
		WARN_ON_ONCE(al_iofic_msix_moder_interval_config(
				&udma_base->gen.interrupt_regs.main_iofic,
				AL_INT_GROUP_B, qid, smoothed_interval));
	}
	return;
}

static int al_eth_get_coalesce(struct net_device *net_dev,
				    struct ethtool_coalesce *coalesce,
				    struct kernel_ethtool_coalesce *kernel_coal,
				    struct netlink_ext_ack *extack)
{
	struct al_eth_adapter *adapter = netdev_priv(net_dev);

	coalesce->tx_coalesce_usecs = adapter->tx_usecs;
	coalesce->tx_coalesce_usecs_irq = adapter->tx_usecs;
	coalesce->rx_coalesce_usecs = adapter->rx_usecs;
	coalesce->rx_coalesce_usecs_irq = adapter->rx_usecs;
	coalesce->use_adaptive_rx_coalesce = adapter->adaptive_intr_rate;

	return 0;
}

static void al_eth_set_coalesce(
	struct al_eth_adapter *adapter,
	unsigned int tx_usecs,
	unsigned int rx_usecs)
{
	uint sb_clk_freq;
	uint interval;
	struct unit_regs *udma_base;
	sb_clk_freq = AL_ETH_REF_CLK_FREQ_TO_HZ(adapter->ref_clk_freq) / 1000;

	udma_base = (struct unit_regs *)(adapter->udma_base);

	if (adapter->tx_usecs != tx_usecs) {
		int qid;
		interval =
			(uint) (1000 * tx_usecs / AL_ETH_INTR_MODERATION_RESOLUTION_NSECS(
				sb_clk_freq));
		BUG_ON(interval > 255);
		adapter->tx_usecs =
			interval * AL_ETH_INTR_MODERATION_RESOLUTION_NSECS(
				sb_clk_freq) / 1000;

		for (qid = 0; qid < adapter->num_tx_queues; qid++)
			WARN_ON_ONCE(al_iofic_msix_moder_interval_config(
				&udma_base->gen.interrupt_regs.main_iofic,
				AL_INT_GROUP_C, qid, interval));
	}
	if (adapter->rx_usecs != rx_usecs) {
		int qid;
		interval =
			(uint) (1000 * rx_usecs / AL_ETH_INTR_MODERATION_RESOLUTION_NSECS(
				sb_clk_freq));
		BUG_ON(interval > 255);
		adapter->rx_usecs =
			interval * AL_ETH_INTR_MODERATION_RESOLUTION_NSECS(
				sb_clk_freq) / 1000;

		for (qid = 0; qid < adapter->num_rx_queues; qid++)
			WARN_ON_ONCE(al_iofic_msix_moder_interval_config(
				&udma_base->gen.interrupt_regs.main_iofic,
				AL_INT_GROUP_B, qid, interval));
	}
}

static int al_eth_configure_int_mode(struct al_eth_adapter *adapter)
{
	enum al_iofic_mode int_mode;
	uint32_t	m2s_errors_disable = 0x480;
	uint32_t	m2s_aborts_disable = 0x480;
	uint32_t	s2m_errors_disable = 0x1E0;
	uint32_t	s2m_aborts_disable = 0x1E0;
	uint32_t	intr_mod_res;

	/* single INTX mode */
	if (adapter->msix_vecs == 0)
		int_mode = AL_IOFIC_MODE_LEGACY;
	else if (adapter->msix_vecs > 1)
		int_mode = AL_IOFIC_MODE_MSIX_PER_Q;
	else {
		netdev_err(adapter->netdev, "udma doesn't support single MSI-X mode yet.\n");
		return -EIO;
	}

	if (adapter->board_type != ALPINE_INTEGRATED) {
		/* was m2s_errors/s2m_aborts twice, leaving m2s_aborts and
		 * s2m_errors unset - copy-paste, fixed per vendor v3.5.3 (#204).
		 * Dead code on this board: both ports are ALPINE_INTEGRATED. */
		m2s_errors_disable |= 0x3f << 25;
		m2s_aborts_disable |= 0x3f << 25;
		s2m_errors_disable |= 0x3f << 25;
		s2m_aborts_disable |= 0x3f << 25;
	}

	if (al_udma_iofic_config((struct unit_regs __iomem *)adapter->udma_base,
		int_mode, m2s_errors_disable, m2s_aborts_disable,
		s2m_errors_disable, s2m_aborts_disable)) {
			netdev_err(adapter->netdev, "al_udma_unit_int_config failed!.\n");
			return -EIO;
	}
	adapter->int_mode = int_mode;
	netdev_info(adapter->netdev, "using %s interrupt mode",
		int_mode == AL_IOFIC_MODE_LEGACY ? "INTx" :
		int_mode == AL_IOFIC_MODE_MSIX_PER_Q ? "MSI-X per Queue" :
		"Unknown");
	/* set interrupt moderation resolution */
	intr_mod_res = AL_ETH_INTR_MODERATION_RESOLUTION;

	if (al_iofic_moder_res_config(
		&((struct unit_regs *)(adapter->udma_base))->gen.interrupt_regs.main_iofic,
			AL_INT_GROUP_B, intr_mod_res) ||
	    al_iofic_moder_res_config(
		&((struct unit_regs *)(adapter->udma_base))->gen.interrupt_regs.main_iofic,
		AL_INT_GROUP_C, intr_mod_res)) {
		netdev_err(adapter->netdev, "al_iofic_moder_res_config failed!\n");
		return -EIO;
	}

	if (adapter->adaptive_intr_rate) {
		/* set initial moderation settings */
		al_eth_set_coalesce(adapter, AL_ETH_INTR_INITIAL_TX_INTERVAL_USECS,
				AL_ETH_INTR_INITIAL_RX_INTERVAL_USECS);
		al_eth_configure_intr_moderation_table(adapter->intr_moderation_table);
	}

	return 0;
}

static void al_eth_interrupts_unmask(struct al_eth_adapter *adapter)
{
	u32 group_a_mask = AL_INT_GROUP_A_GROUP_D_SUM; /* enable group D summery */
	u32 group_b_mask = (1 << adapter->num_rx_queues) - 1;/* bit per Rx q*/
	u32 group_c_mask = (1 << adapter->num_tx_queues) - 1;/* bit per Tx q*/
	u32 group_d_mask = 3 << 8;
	struct unit_regs __iomem *regs_base = (struct unit_regs __iomem *)adapter->udma_base;

	if (adapter->int_mode == AL_IOFIC_MODE_LEGACY)
		group_a_mask |= AL_INT_GROUP_A_GROUP_B_SUM |
				AL_INT_GROUP_A_GROUP_C_SUM |
				AL_INT_GROUP_A_GROUP_D_SUM;

	al_udma_iofic_unmask(regs_base, AL_UDMA_IOFIC_LEVEL_PRIMARY, AL_INT_GROUP_A, group_a_mask);
	al_udma_iofic_unmask(regs_base, AL_UDMA_IOFIC_LEVEL_PRIMARY, AL_INT_GROUP_B, group_b_mask);
	al_udma_iofic_unmask(regs_base, AL_UDMA_IOFIC_LEVEL_PRIMARY, AL_INT_GROUP_C, group_c_mask);
	al_udma_iofic_unmask(regs_base, AL_UDMA_IOFIC_LEVEL_PRIMARY, AL_INT_GROUP_D, group_d_mask);
}

static void al_eth_interrupts_mask(struct al_eth_adapter *adapter)
{
	struct unit_regs __iomem *regs_base = (struct unit_regs __iomem *)adapter->udma_base;

	/* mask all interrupts */
	al_udma_iofic_mask(regs_base, AL_UDMA_IOFIC_LEVEL_PRIMARY, AL_INT_GROUP_A, 0x7);
	al_udma_iofic_mask(regs_base, AL_UDMA_IOFIC_LEVEL_PRIMARY, AL_INT_GROUP_B, 0xF);
	al_udma_iofic_mask(regs_base, AL_UDMA_IOFIC_LEVEL_PRIMARY, AL_INT_GROUP_C, 0xF);
	al_udma_iofic_mask(regs_base, AL_UDMA_IOFIC_LEVEL_PRIMARY, AL_INT_GROUP_D, 0xFFFFFFFF);
}

static void al_eth_disable_int_sync(struct al_eth_adapter *adapter)
{
	int i;

	if (!netif_running(adapter->netdev))
		return;

	/* Disable forwarding interrupts from eth through pci end point*/
	if (IS_NIC(adapter->board_type)) {
		netdev_dbg(adapter->netdev, "disable int forwarding\n");
		writel(0, adapter->internal_pcie_base + 0x1800000 + 0x1210);
	}

	/* Mask hw interrupts */
	al_eth_interrupts_mask(adapter);

	for (i = 0; i < adapter->irq_vecs; i++)
		synchronize_irq(adapter->irq_tbl[i].vector);
}

/**
 * al_eth_intr_intx_all - Legacy Interrupt Handler for all interrupts
 * @irq: interrupt number
 * @data: pointer to a network interface device structure
 **/
static irqreturn_t al_eth_intr_intx_all(int irq, void *data)
{
	struct al_eth_adapter *adapter = data;
	struct unit_regs __iomem *regs_base = (struct unit_regs __iomem *)adapter->udma_base;
	uint32_t reg;

	reg = al_udma_iofic_read_and_clear_cause(regs_base, AL_UDMA_IOFIC_LEVEL_PRIMARY, AL_INT_GROUP_A);
	if (likely(reg))
		pr_debug("%s group A cause %x\n", __func__, reg);

	if (unlikely(reg & AL_INT_GROUP_A_GROUP_D_SUM)) {
		struct al_iofic_grp_ctrl __iomem *sec_ints_base;
		uint32_t cause_d =  al_udma_iofic_read_and_clear_cause(regs_base,
							     AL_UDMA_IOFIC_LEVEL_PRIMARY,
							     AL_INT_GROUP_D);

		sec_ints_base = &regs_base->gen.interrupt_regs.secondary_iofic_ctrl[0];
		if (cause_d) {
			pr_debug("got interrupt from group D. cause %x\n", cause_d);

			cause_d = al_iofic_read_cause(sec_ints_base, AL_INT_GROUP_A);
			pr_debug("secondary A cause %x\n", cause_d);

			cause_d = al_iofic_read_cause(sec_ints_base, AL_INT_GROUP_B);

			pr_debug("secondary B cause %x\n", cause_d);
		}
	}
	if (reg & AL_INT_GROUP_A_GROUP_B_SUM) {
		uint32_t cause_b = al_udma_iofic_read_and_clear_cause(regs_base,
							    AL_UDMA_IOFIC_LEVEL_PRIMARY,
							    AL_INT_GROUP_B);
		int qid;
		for (qid = 0; qid < adapter->num_rx_queues; qid++) {
			if (cause_b & (1 << qid)) {
				/* mask */
				al_udma_iofic_mask(
					(struct unit_regs __iomem *)adapter->udma_base,
					AL_UDMA_IOFIC_LEVEL_PRIMARY,
					AL_INT_GROUP_B, 1 << qid);

				napi_schedule(
					&adapter->al_napi[AL_ETH_RXQ_NAPI_IDX(adapter, qid)].napi);
			}
		}
	}
	if (reg & AL_INT_GROUP_A_GROUP_C_SUM) {
		uint32_t cause_c = al_udma_iofic_read_and_clear_cause(regs_base,
							    AL_UDMA_IOFIC_LEVEL_PRIMARY,
							    AL_INT_GROUP_C);
		int qid;
		for (qid = 0; qid < adapter->num_tx_queues; qid++) {
			if (cause_c & (1 << qid)) {
				/* mask */
				al_udma_iofic_mask(
					(struct unit_regs __iomem *)adapter->udma_base,
					AL_UDMA_IOFIC_LEVEL_PRIMARY,
					AL_INT_GROUP_C, 1 << qid);

				napi_schedule(
					&adapter->al_napi[AL_ETH_TXQ_NAPI_IDX(adapter, qid)].napi);
			}
		}
	}

	return IRQ_HANDLED;
}

static int al_eth_setup_int_mode(struct al_eth_adapter *adapter, int dis_msi)
{
	int i;
	unsigned int cpu;

	netdev_dbg(adapter->netdev, " setup int %d %d %d\n",
		dis_msi, adapter->msix_vecs, adapter->pdev->irq);

	if (!dis_msi)
		al_eth_enable_msix(adapter);

	adapter->irq_vecs = max(1, adapter->msix_vecs);

	/* single INTX mode */
	if (adapter->msix_vecs == 0) {
		snprintf(adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].name, AL_ETH_IRQNAME_SIZE,
			 "al-eth-intx-all@pci:%s", pci_name(adapter->pdev));
		adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].handler = al_eth_intr_intx_all;
		adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].vector = adapter->pdev->irq;
		adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].data = adapter;

		cpu = cpumask_first(cpu_online_mask);
		cpumask_set_cpu(cpu, &adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].affinity_hint_mask);

		return 0;
	}

	/* single MSI-X mode */
	if (adapter->msix_vecs == 1) {
		snprintf(adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].name, AL_ETH_IRQNAME_SIZE,
			 "al-eth-msix-all@pci:%s", pci_name(adapter->pdev));
		adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].handler = al_eth_intr_msix_all;
		adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].vector =
			adapter->msix_entries[AL_ETH_MGMT_IRQ_IDX].vector;
		adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].data = adapter;

		cpu = cpumask_first(cpu_online_mask);
		cpumask_set_cpu(cpu, &adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].affinity_hint_mask);

		return 0;
	}
	/* MSI-X per queue*/
	snprintf(adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].name, AL_ETH_IRQNAME_SIZE,
		"al-eth-msix-mgmt@pci:%s", pci_name(adapter->pdev));
	adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].handler = al_eth_intr_msix_mgmt;

	adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].data = adapter;
	adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].vector =
		adapter->msix_entries[AL_ETH_MGMT_IRQ_IDX].vector;
	cpu = cpumask_first(cpu_online_mask);
	cpumask_set_cpu(cpu, &adapter->irq_tbl[AL_ETH_MGMT_IRQ_IDX].affinity_hint_mask);

	for (i = 0; i < adapter->num_rx_queues; i++) {
		int	irq_idx = AL_ETH_RXQ_IRQ_IDX(adapter, i);
		int	napi_idx = AL_ETH_RXQ_NAPI_IDX(adapter, i);

		snprintf(adapter->irq_tbl[irq_idx].name, AL_ETH_IRQNAME_SIZE,
			 "al-eth-rx-comp-%d@pci:%s", i,
			 pci_name(adapter->pdev));
		adapter->irq_tbl[irq_idx].handler = al_eth_intr_msix_rx;
		adapter->irq_tbl[irq_idx].data = &adapter->al_napi[napi_idx];
		adapter->irq_tbl[irq_idx].vector = adapter->msix_entries[irq_idx].vector;

		cpu = cpumask_next((i % num_online_cpus() - 1), cpu_online_mask);
		cpumask_set_cpu(cpu, &adapter->irq_tbl[irq_idx].affinity_hint_mask);
	}

	for (i = 0; i < adapter->num_tx_queues; i++) {
		int	irq_idx = AL_ETH_TXQ_IRQ_IDX(adapter, i);
		int	napi_idx = AL_ETH_TXQ_NAPI_IDX(adapter, i);

		snprintf(adapter->irq_tbl[irq_idx].name,
			 AL_ETH_IRQNAME_SIZE, "al-eth-tx-comp-%d@pci:%s", i,
			 pci_name(adapter->pdev));
		adapter->irq_tbl[irq_idx].handler = al_eth_intr_msix_tx;
		adapter->irq_tbl[irq_idx].data = &adapter->al_napi[napi_idx];
		adapter->irq_tbl[irq_idx].vector = adapter->msix_entries[irq_idx].vector;

		cpu = cpumask_next((i % num_online_cpus() - 1), cpu_online_mask);
		cpumask_set_cpu(cpu, &adapter->irq_tbl[irq_idx].affinity_hint_mask);
	}

	return 0;
}

static inline void
al_eth_vlan_rx_frag(struct al_eth_adapter *adapter, struct sk_buff *skb, u8 *va, unsigned int *len)
{
	skb_frag_t *frag;
	struct vlan_ethhdr *veh = (struct vlan_ethhdr *)va;

	if (!al_eth_vlan_hwaccel_check_and_put(&adapter->netdev->features, skb, veh)) {
		/* remove vlan header and modify the length bookkeeping fields accordignly */
		memmove(va + VLAN_HLEN, va, 2 * ETH_ALEN);
		skb->len -= VLAN_HLEN;
		skb->data_len -= VLAN_HLEN;
		frag = skb_shinfo(skb)->frags;
		skb_frag_off_add(frag, VLAN_HLEN);
		skb_frag_size_sub(frag, VLAN_HLEN);
		if (len)
			*len -= VLAN_HLEN;
	}
}

static inline void
al_eth_vlan_rx_linear(struct al_eth_adapter *adapter, struct sk_buff *skb, u8 **va,
		unsigned int *len)
{
	struct vlan_ethhdr *veh = (struct vlan_ethhdr *)*va;

	if (!al_eth_vlan_hwaccel_check_and_put(&adapter->netdev->features, skb, veh)) {
		/* remove vlan header (length bookkeeping will be done by calling function) */
		memmove(*va + VLAN_HLEN, *va, 2 * ETH_ALEN);
		*va += VLAN_HLEN;
		if (len)
			*len -= VLAN_HLEN;
	}
}

static	struct sk_buff *al_eth_rx_skb(struct al_eth_adapter *adapter,
				      struct al_eth_ring *rx_ring,
				      struct al_eth_pkt *hal_pkt,
				      unsigned int descs,
				      u16 *next_to_clean)
{
	struct sk_buff *skb;
	struct al_eth_rx_buffer *rx_info =
		&rx_ring->rx_buffer_info[*next_to_clean];
	u8 *va = rx_info->data + AL_ETH_RX_OFFSET;
	unsigned int len, orig_len;
	unsigned int buf = 0;

	len = hal_pkt->bufs[0].len;
	netdev_dbg(adapter->netdev, "rx_info %p data %p\n", rx_info,
		   rx_info->data);

	prefetch(va);

	if (len <= adapter->small_copy_len) {
		netdev_dbg(adapter->netdev, "rx small packet. len %d\n", len);

		skb = netdev_alloc_skb_ip_align(adapter->netdev,
				adapter->small_copy_len);
		if (unlikely(!skb)) {
			u64_stats_update_begin(&rx_ring->syncp);
			rx_ring->rx_stats.skb_alloc_fail++;
			u64_stats_update_end(&rx_ring->syncp);
			return NULL;
		}

		/* Need to use the same length when using the dma_* APIs */
		orig_len = len;

		dma_sync_single_for_cpu(&adapter->pdev->dev, rx_info->dma,
					    orig_len, DMA_FROM_DEVICE);
		if (hal_pkt->source_vlan_count > 0)
			/* This function alters len when the packet has a vlan tag */
			al_eth_vlan_rx_linear(adapter, skb, &va, &len);

		skb_copy_to_linear_data(skb, va, len);

		dma_sync_single_for_device(&adapter->pdev->dev, rx_info->dma,
				orig_len, DMA_FROM_DEVICE);

		skb_put(skb, len);
		skb->protocol = eth_type_trans(skb, adapter->netdev);
		*next_to_clean = AL_ETH_RX_RING_IDX_NEXT(rx_ring, *next_to_clean);
		rx_ring->bytes += orig_len;
		return skb;
	}

	/* No unmap here - page_pool keeps the page DMA-mapped and recycles
	 * it once the skb (marked below) is dropped; see #168. */
#if 0
	skb = build_skb(rx_info->data, rx_ring->frag_size);
	if (unlikely(!skb))
		return NULL;
#else
	skb = napi_get_frags(rx_ring->napi);
	if (unlikely(!skb)) {
		u64_stats_update_begin(&rx_ring->syncp);
		rx_ring->rx_stats.skb_alloc_fail++;
		u64_stats_update_end(&rx_ring->syncp);
		return NULL;
	}

	skb_mark_for_recycle(skb);

	skb_fill_page_desc(skb, skb_shinfo(skb)->nr_frags,
				rx_info->page,
				rx_info->page_offset + AL_ETH_RX_OFFSET, len);

	skb->len += len;
	skb->data_len += len;
	skb->truesize += len;
	/** Increase adaptive threshold (relevent only when adapter->adaptive_intr_rate is set */
	rx_ring->bytes += len;
#endif
#if 0
	skb_reserve(skb, AL_ETH_RX_OFFSET);
	skb_put(skb, len);
#endif
	al_eth_vlan_rx_frag(adapter, skb, va, NULL);

	netdev_dbg(adapter->netdev, "rx skb updated. len %d. data_len %d\n",
				skb->len, skb->data_len);

	rx_info->data = NULL;
	rx_info->page = NULL;
	*next_to_clean = AL_ETH_RX_RING_IDX_NEXT(rx_ring, *next_to_clean);

	while (--descs) {
		rx_info = &rx_ring->rx_buffer_info[*next_to_clean];
		len = hal_pkt->bufs[++buf].len;
		rx_ring->bytes += len;

		skb_add_rx_frag(skb, skb_shinfo(skb)->nr_frags,
				rx_info->page,
				rx_info->page_offset + AL_ETH_RX_OFFSET,
				len, rx_info->data_size);

		netdev_dbg(adapter->netdev, "rx skb updated. len %d. data_len %d\n",
			skb->len, skb->data_len);

		rx_info->data = NULL;
		rx_info->page = NULL;

		*next_to_clean = AL_ETH_RX_RING_IDX_NEXT(rx_ring, *next_to_clean);
	}

	return skb;
}

/* configure the RX forwarding (UDMA/QUEUE.. selection)
 * currently we don't use the full control table, we use only the default configuration
 */

static void
al_eth_config_rx_fwd(struct al_eth_adapter *adapter)
{
	struct al_eth_fwd_ctrl_table_entry entry;
	int i;
	int rc;

	/* let priority be equal to pbits */
	for (i = 0; i < AL_ETH_FWD_PBITS_TABLE_NUM; i++) {
		rc = al_eth_fwd_pbits_table_set(&adapter->hal_adapter, i, i);
		if (rc)
			netdev_err(adapter->netdev,
				   "%s: failed to set pbits table entry %d (rc %d)\n",
				   __func__, i, rc);
	}

	/* map priority to queue index, queue id = priority/2 */
	for (i = 0; i < AL_ETH_FWD_PRIO_TABLE_NUM; i++) {
		rc = al_eth_fwd_priority_table_set(&adapter->hal_adapter, i, i >> 1);
		if (rc)
			netdev_err(adapter->netdev,
				   "%s: failed to set priority table entry %d (rc %d)\n",
				   __func__, i, rc);
	}

	entry.prio_sel = AL_ETH_CTRL_TABLE_PRIO_SEL_VAL_0;
	entry.queue_sel_1 = AL_ETH_CTRL_TABLE_QUEUE_SEL_1_THASH_TABLE;
	entry.queue_sel_2 = AL_ETH_CTRL_TABLE_QUEUE_SEL_2_NO_PRIO;
	entry.udma_sel = AL_ETH_CTRL_TABLE_UDMA_SEL_MAC_TABLE;
	entry.filter = AL_FALSE;

	rc = al_eth_ctrl_table_def_set(&adapter->hal_adapter, AL_FALSE, &entry);
	if (rc)
		netdev_err(adapter->netdev, "%s: failed to set default ctrl table entry (rc %d)\n",
			   __func__, rc);

	/*
	 * By default set the mac table to forward all unicast packets to our
	 * MAC address and all broadcast. all the rest will be dropped.
	 */
	al_eth_mac_table_unicast_add(adapter, AL_ETH_MAC_TABLE_UNICAST_IDX_BASE,
				     adapter->mac_addr, 1 << adapter->udma_num);
	al_eth_mac_table_broadcast_add(adapter, AL_ETH_MAC_TABLE_BROADCAST_IDX, 1 << adapter->udma_num);
	al_eth_mac_table_promiscuous_set(adapter, false, 1 << adapter->udma_num);

	/* set toeplitz hash keys */
	get_random_bytes(adapter->toeplitz_hash_key,
			 sizeof(adapter->toeplitz_hash_key));

	for (i = 0; i < AL_ETH_RX_HASH_KEY_NUM; i++)
		if (al_eth_hash_key_set(&adapter->hal_adapter, i,
				    htonl(adapter->toeplitz_hash_key[i])))
			netdev_err(adapter->netdev, "%s: failed to set hash key entry %d\n",
				   __func__, i);

	for (i = 0; i < AL_ETH_RX_RSS_TABLE_SIZE; i++)
		if (al_eth_thash_table_set(&adapter->hal_adapter, i, adapter->udma_num,
					    adapter->rss_ind_tbl[i]))
			netdev_err(adapter->netdev, "%s: failed to set rss table entry %d\n",
				   __func__, i);

	al_eth_fsm_table_init(adapter);
}

/* MDIO */

/* Clause 22 MDIO read — for standard 1GbE PHYs (e.g. Marvell 88E1512) */
static int al_mdio_read(struct mii_bus *bp, int mii_id, int reg)
{
	struct al_eth_adapter *adapter = bp->priv;
	u16 value = 0;
	int rc;
	int timeout = MDIO_TIMEOUT_MSEC;

	while (timeout > 0) {
		rc = al_eth_mdio_read(&adapter->hal_adapter, mii_id,
			0, reg, &value);
		if (rc == 0)
			return value;
		timeout -= 10;
		msleep(10);
	}

	if (rc)
		netdev_err(adapter->netdev, "MDIO C22 read phy %d reg %d failed\n",
			   mii_id, reg);

	/*
	 * mii_bus->read must return a NEGATIVE ERRNO on failure. Returning
	 * `value` (0) here made a failed read indistinguishable from a genuine
	 * 0x0000, so phylib accepted it as real register content: a failed
	 * MII_STAT1000 read then reads as "link partner advertises no
	 * gigabit" and genphy_read_lpa() clears lp_advertising - the exact
	 * "negotiated 100Mb on a gigabit link, intermittently" symptom.
	 * al_mdio_write() below already returned rc correctly.
	 */
	return rc;
}

/* Clause 22 MDIO write */
static int al_mdio_write(struct mii_bus *bp, int mii_id, int reg, u16 val)
{
	struct al_eth_adapter *adapter = bp->priv;
	int rc;
	int timeout = MDIO_TIMEOUT_MSEC;

	while (timeout > 0) {
		rc = al_eth_mdio_write(&adapter->hal_adapter, mii_id,
			0, reg, val);
		if (rc == 0)
			return 0;
		timeout -= 10;
		msleep(10);
	}

	if (rc)
		netdev_err(adapter->netdev, "MDIO C22 write phy %d reg %d failed\n",
			   mii_id, reg);

	return rc;
}

static int al_mdio_read_c45(struct mii_bus *bp, int mii_id, int dev, int reg)
{
	struct al_eth_adapter *adapter = bp->priv;
	u16 value = 0;
	int rc;
	int timeout = MDIO_TIMEOUT_MSEC;

	while (timeout > 0) {
		pr_debug("%s [c45]: dev %x reg %x val %x\n",
			__func__, dev, reg, value);
		rc = al_eth_mdio_read(&adapter->hal_adapter, adapter->phy_addr,
			dev, reg, &value);

		if (rc == 0)
			return value;

		netdev_dbg(adapter->netdev,
			   "mdio read failed. try again in 10 msec\n");

		timeout -= 10;
		msleep(10);
	}

	if (rc)
		netdev_err(adapter->netdev, "MDIO read failed on timeout\n");

	/* Negative errno on failure, not a fake 0x0000 - see al_mdio_read(). */
	return rc;
}

static int
al_mdio_write_c45(struct mii_bus *bp, int mii_id, int dev, int reg, u16 val)
{
	struct al_eth_adapter *adapter = bp->priv;
	int rc;
	int timeout = MDIO_TIMEOUT_MSEC;

	while (timeout > 0) {
		pr_debug("%s [c45]: device %x reg %x val %x\n",
			__func__, dev, reg, val);
		rc = al_eth_mdio_write(&adapter->hal_adapter, adapter->phy_addr,
			dev, reg, val);

		if (rc == 0)
			return 0;

		netdev_err(adapter->netdev,
			   "mdio write failed. try again in 10 msec\n");

		timeout -= 10;
		msleep(10);
	}


	if (rc)
		netdev_err(adapter->netdev, "MDIO write failed on timeout\n");

	return rc;
}

/**
 * al_eth_mdiobus_teardown - mdiobus unregister
 *
 *
 **/
static void al_eth_mdiobus_teardown(struct al_eth_adapter *adapter)
{
	if (!adapter->mdio_bus)
		return;

	/* Shared bus persists across port up/down — only drop our reference.
	 * Last adapter out actually unregisters it, so a later re-open
	 * (this port or a fresh module load) doesn't hit a duplicate-name
	 * sysfs collision against a still-registered bus (#115). */
	if (adapter->mdio_bus == alpine_shared_mdio_bus) {
		adapter->mdio_bus = NULL;

		mutex_lock(&al_shared_mdio_lock);
		if (--al_shared_mdio_refcount > 0) {
			mutex_unlock(&al_shared_mdio_lock);
			return;
		}
		mdiobus_unregister(alpine_shared_mdio_bus);
		mdiobus_free(alpine_shared_mdio_bus);
		alpine_shared_mdio_bus = NULL;
		al_shared_mdio_adapter = NULL;
		mutex_unlock(&al_shared_mdio_lock);
		return;
	}

	mdiobus_unregister(adapter->mdio_bus);
	mdiobus_free(adapter->mdio_bus);
	phy_device_free(adapter->phydev);
}

/**
 * al_eth_mdiobus_create_shared - register the shared MDIO bus
 *
 * On Alpine V2, all Ethernet MACs share one physical MDIO bus.
 * The first port with phy_exist creates and registers it.
 * This replaces the stock out-of-tree "alpine_mdio_shared" driver.
 */
static int al_eth_mdiobus_create_shared(struct al_eth_adapter *adapter)
{
	struct mii_bus *bus;
	int i, rc;

	bus = mdiobus_alloc();
	if (!bus)
		return -ENOMEM;

	bus->name  = "alpine_mdio_shared";
	snprintf(bus->id, MII_BUS_ID_SIZE, "alpine_mdio_shared_%x",
		 adapter->pdev->bus->number);
	bus->priv  = adapter;
	bus->parent = &adapter->pdev->dev;
	bus->read  = &al_mdio_read;
	bus->write = &al_mdio_write;
	bus->read_c45  = &al_mdio_read_c45;
	bus->write_c45 = &al_mdio_write_c45;

	for (i = 0; i < PHY_MAX_ADDR; i++)
		bus->irq[i] = PHY_POLL;

	/* Don't auto-probe — ports connect their own PHYs by address */
	bus->phy_mask = 0xffffffff;

	rc = mdiobus_register(bus);
	if (rc) {
		netdev_err(adapter->netdev, "shared mdiobus_register failed (%d)\n", rc);
		mdiobus_free(bus);
		return rc;
	}

	alpine_shared_mdio_bus = bus;
	al_shared_mdio_adapter = adapter;
	netdev_info(adapter->netdev, "registered shared MDIO bus %s\n", bus->id);
	return 0;
}

/**
 * al_eth_mdiobus_setup - initialize mdiobus and register to kernel
 *
 * Uses a shared MDIO bus for all ports on the same PCI bus (Alpine V2
 * internal PCIe). The first port with phy_exist creates the bus,
 * subsequent ports reuse it and connect their PHY by address.
 **/
static int al_eth_mdiobus_setup(struct al_eth_adapter *adapter)
{
	struct phy_device *phydev;
	int rc;

	mutex_lock(&al_shared_mdio_lock);

	/* Create shared bus if it doesn't exist yet */
	if (!alpine_shared_mdio_bus) {
		rc = al_eth_mdiobus_create_shared(adapter);
		if (rc) {
			mutex_unlock(&al_shared_mdio_lock);
			return rc;
		}
	}

	adapter->mdio_bus = alpine_shared_mdio_bus;
	mutex_unlock(&al_shared_mdio_lock);

	/* Check if PHY is already registered on the shared bus (port up/down cycle) */
	phydev = mdiobus_get_phy(adapter->mdio_bus, adapter->phy_addr);
	if (phydev) {
		netdev_info(adapter->netdev,
			    "PHY at addr %d already on bus: %s\n",
			    adapter->phy_addr,
			    phydev->drv ? phydev->drv->name : "generic");
		mutex_lock(&al_shared_mdio_lock);
		al_shared_mdio_refcount++;
		mutex_unlock(&al_shared_mdio_lock);
		return 0;
	}

	/* Connect to our PHY at the configured address */
	phydev = get_phy_device(adapter->mdio_bus, adapter->phy_addr, false);
	if (IS_ERR_OR_NULL(phydev)) {
		netdev_warn(adapter->netdev,
			    "no standard PHY at addr %d — may be a switch\n",
			    adapter->phy_addr);
		/* Not fatal — PHY might appear later (e.g. switch PHY) */
		adapter->mdio_bus = NULL;
		return 0;
	}

	/* Reject bogus PHY IDs (MDIO timeout returns 0x0000 or 0xFFFF) */
	if (phydev->phy_id == 0x00000000 || phydev->phy_id == 0xFFFFFFFF) {
		netdev_info(adapter->netdev,
			    "invalid PHY ID 0x%08x at addr %d — not a standard PHY\n",
			    phydev->phy_id, adapter->phy_addr);
		phy_device_free(phydev);
		adapter->mdio_bus = NULL;
		return 0;
	}

	rc = phy_device_register(phydev);
	if (rc && rc != -EEXIST) {
		netdev_err(adapter->netdev, "phy_device_register failed (%d)\n", rc);
		phy_device_free(phydev);
		adapter->mdio_bus = NULL;
		return 0;
	}

	/* Applied directly: since 7.4 phy_register_fixup_for_uid() is __init and
	 * not exported, so a module cannot register a fixup (f619d5003ff4). */
	if (adapter->phy_fixup_needed && phydev->phy_id == AQUANTIA_AQR105_ID)
		al_eth_aq_phy_fixup(phydev);

	if (!phydev->drv) {
		netdev_warn(adapter->netdev,
			    "PHY at addr %d (id 0x%08x) has no driver\n",
			    adapter->phy_addr, phydev->phy_id);
	} else {
		netdev_info(adapter->netdev,
			    "PHY at addr %d: %s (id 0x%08x)\n",
			    adapter->phy_addr,
			    phydev->drv->name, phydev->phy_id);
	}

	mutex_lock(&al_shared_mdio_lock);
	al_shared_mdio_refcount++;
	mutex_unlock(&al_shared_mdio_lock);

	return 0;
}

static void al_eth_adjust_link(struct net_device *dev)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	struct al_eth_link_config *link_config = &adapter->link_config;
	struct phy_device *phydev = adapter->phydev;
	enum al_eth_mac_mode mac_mode_needed = AL_ETH_MAC_MODE_RGMII;
	int new_state = 0;
	int force_1000_base_x = false;

	if (phydev->link) {
		if (phydev->duplex != link_config->active_duplex) {
			new_state = 1;
			link_config->active_duplex = phydev->duplex;
		}

		if (phydev->speed != link_config->active_speed) {
			new_state = 1;
			switch (phydev->speed) {
			case SPEED_1000:
			case SPEED_100:
			case SPEED_10:
				if (adapter->mac_mode == AL_ETH_MAC_MODE_RGMII)
					mac_mode_needed = AL_ETH_MAC_MODE_RGMII;
				else
					mac_mode_needed = AL_ETH_MAC_MODE_SGMII;
				break;
			case SPEED_10000:
			case SPEED_2500:
				mac_mode_needed = AL_ETH_MAC_MODE_10GbE_Serial;
				break;
			default:
				if (netif_msg_link(adapter))
					netdev_warn(adapter->netdev,
					"Ack!  Speed (%d) is not 10M/100M/1G/2.5G/10G!",
						phydev->speed);
				break;
			}
			link_config->active_speed = phydev->speed;
		}

		if (!link_config->old_link) {
			new_state = 1;
			link_config->old_link = 1;
		}

		if (new_state) {
			int rc;

			if (adapter->mac_mode != mac_mode_needed) {
				al_eth_down(adapter);
				adapter->mac_mode = mac_mode_needed;
				if (link_config->active_speed > 1000)
					al_eth_serdes_mode_set(adapter);
				else {
					al_eth_serdes_mode_set(adapter);
					force_1000_base_x = true;
				}
				al_eth_up(adapter);
			}

			if (adapter->mac_mode != AL_ETH_MAC_MODE_10GbE_Serial) {
				/* change the MAC link configuration */
				rc = al_eth_mac_link_config(&adapter->hal_adapter,
						force_1000_base_x,
						link_config->autoneg,
						link_config->active_speed,
						link_config->active_duplex ? AL_TRUE : AL_FALSE);
				if (rc) {
					netdev_warn(adapter->netdev,
					"Failed to config the mac with the new link settings!");
				}
			}
		}

		if (link_config->flow_ctrl_supported & AL_ETH_FLOW_CTRL_AUTONEG) {
			uint8_t new_flow_ctrl =
				al_eth_flow_ctrl_mutual_cap_get(adapter);

			if (new_flow_ctrl != link_config->flow_ctrl_active) {
				link_config->flow_ctrl_active = new_flow_ctrl;
				al_eth_flow_ctrl_config(adapter);
			}

		}
	} else if (adapter->link_config.old_link) {
			new_state = 1;
			link_config->old_link = 0;
			link_config->active_duplex = DUPLEX_UNKNOWN;
			link_config->active_speed = SPEED_UNKNOWN;
	}

	if (new_state && netif_msg_link(adapter))
		phy_print_status(phydev);
}

static int al_eth_phy_init(struct al_eth_adapter *adapter)
{
	struct phy_device *phydev;

	__ETHTOOL_DECLARE_LINK_MODE_MASK(mask) = { 0, };

	adapter->link_config.old_link = 0;
	adapter->link_config.active_duplex = DUPLEX_UNKNOWN;
	adapter->link_config.active_speed = SPEED_UNKNOWN;

	/* Find OUR PHY by address on the shared bus */
	phydev = mdiobus_get_phy(adapter->mdio_bus, adapter->phy_addr);
	if (!phydev) {
		netdev_info(adapter->netdev,
			    "no PHY at addr %d, skipping phy_init\n",
			    adapter->phy_addr);
		return 0;
	}

	/* Attach the MAC to the PHY. */
	phydev = phy_connect(adapter->netdev, dev_name(&phydev->mdio.dev), al_eth_adjust_link,
		PHY_INTERFACE_MODE_RGMII_ID);
	if (IS_ERR(phydev)) {
		netdev_err(adapter->netdev, "Could not attach to PHY\n");
		return PTR_ERR(phydev);
	}

	netdev_info(adapter->netdev, "phy[%d]: device %s, driver %s\n",
		phydev->mdio.addr, dev_name(&phydev->mdio.dev),
		phydev->drv ? phydev->drv->name : "unknown");

	linkmode_set_bit(ETHTOOL_LINK_MODE_Autoneg_BIT, mask);
	linkmode_set_bit(ETHTOOL_LINK_MODE_TP_BIT, mask);
	linkmode_set_bit(ETHTOOL_LINK_MODE_MII_BIT, mask);
	linkmode_set_bit(ETHTOOL_LINK_MODE_10baseT_Full_BIT, mask);
	linkmode_set_bit(ETHTOOL_LINK_MODE_100baseT_Full_BIT, mask);
	linkmode_set_bit(ETHTOOL_LINK_MODE_1000baseT_Full_BIT, mask);
	linkmode_set_bit(ETHTOOL_LINK_MODE_Autoneg_BIT, mask);
	linkmode_set_bit(ETHTOOL_LINK_MODE_Autoneg_BIT, mask);
	linkmode_set_bit(ETHTOOL_LINK_MODE_Pause_BIT, mask);
	linkmode_set_bit(ETHTOOL_LINK_MODE_Asym_Pause_BIT, mask);

	/* Mask with MAC supported features. */
	linkmode_and(phydev->supported, phydev->supported, mask);
	linkmode_copy(phydev->advertising, phydev->supported);

	adapter->phydev = phydev;
	/* Bring the PHY up */
	phy_start(adapter->phydev);

	return 0;
}

static int al_eth_ioctl(struct net_device *netdev, struct ifreq *ifr, int cmd)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	struct mii_ioctl_data *mdio = if_mii(ifr);
	struct phy_device *phydev;

	if (adapter->phy_exist == false)
		return -EOPNOTSUPP;

	netdev_info(adapter->netdev, "ioctl: phy id 0x%x, reg 0x%x, val_in 0x%x\n",
			mdio->phy_id, mdio->reg_num, mdio->val_in);

	if (adapter->mdio_bus) {
		phydev = mdiobus_get_phy(adapter->mdio_bus, adapter->phy_addr);
		if (phydev)
			return phy_mii_ioctl(phydev, ifr, cmd);
	}

	return -EOPNOTSUPP;
}

static void al_eth_tx_timeout(struct net_device *dev, unsigned int txqueue)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);

	u64_stats_update_begin(&adapter->syncp);
	adapter->dev_stats.tx_timeout++;
	u64_stats_update_end(&adapter->syncp);

	if (netif_msg_tx_err(adapter))
		netdev_err(dev, "transmit timed out!!!!\n");
	schedule_work(&adapter->reset_task);
}

static int al_eth_read_pci_config(void *handle, int where, uint32_t *val)
{
	/* handle is a pointer to the pci_dev */
	pci_read_config_dword((struct pci_dev *)handle, where, val);
	return 0;
}

static int al_eth_write_pci_config(void *handle, int where, uint32_t val)
{
	/* handle is a pointer to the pci_dev */
	pci_write_config_dword((struct pci_dev *)handle, where, val);
	return 0;
}

/* al_eth_close() holds rtnl and waits for this work via cancel_work_sync(), so a
 * plain rtnl_lock() here deadlocks. Poll for the lock and give up if a close is
 * in progress - the close is about to tear the interface down anyway (#171). */
#define AL_ETH_RTNL_LOCK_CHECK_PERIOD_MS	1

static int al_eth_rtnl_lock_w_flags_check(struct al_eth_adapter *adapter)
{
	while (!rtnl_trylock()) {
		if (adapter->flags & AL_ETH_FLAG_CLOSE_ONGOING)
			return -ESHUTDOWN;
		msleep(AL_ETH_RTNL_LOCK_CHECK_PERIOD_MS);
	}

	return 0;
}

static void al_eth_set_rx_mode(struct net_device *netdev);

static void al_eth_reset_task(struct work_struct *work)
{
	struct al_eth_adapter *adapter;
	adapter = container_of(work, struct al_eth_adapter, reset_task);
	netdev_err(adapter->netdev, "%s restarting interface\n", __func__);
	/*restart interface*/
	if (al_eth_rtnl_lock_w_flags_check(adapter) < 0) {
		netdev_info(adapter->netdev, "%s: close in progress, skipping reset\n",
			    __func__);
		return;
	}
	al_eth_down(adapter);
	{
		int rc = al_eth_up(adapter);

		if (rc)
			netdev_err(adapter->netdev, "%s: reset failed to bring interface back up (rc %d)\n",
				   __func__, rc);
		else
			/* up() rebuilt the MAC table with unicast+broadcast only (#379) */
			al_eth_set_rx_mode(adapter->netdev);
	}
	rtnl_unlock();
}

static int
al_eth_function_reset(struct al_eth_adapter *adapter)
{
	struct al_eth_board_params params;
	int rc;
	uint32_t adapter_pci_cmd;

	/** FLR is different for VF */
	if (adapter->udma_num) {
		writel(AL_PCI_EXP_DEVCTL_BCR_FLR, adapter->internal_pcie_base + 0x1000 * adapter->udma_num + AL_PCI_EXP_CAP_BASE + AL_PCI_EXP_DEVCTL);
		/* make sure flr is done */
		readl(adapter->internal_pcie_base + 0x1000 * adapter->udma_num + 0x48);
		mdelay(1);
		/* enable master/slave in the adapter conf */
		adapter_pci_cmd = readw(adapter->internal_pcie_base + 0x1000 * (adapter->udma_num) + PCI_COMMAND);
		adapter_pci_cmd |= PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
		writew(adapter_pci_cmd, adapter->internal_pcie_base + 0x1000 * (adapter->udma_num) + PCI_COMMAND);

		return 0;
	}

	/* save board params so we restore it after reset. `params` is an
	 * uninitialized stack local - if the get fails partway, restoring it
	 * post-reset would write garbage stack data into hardware board-param
	 * registers, which is worse than not restoring at all. */
	{
		int save_rc = al_eth_board_params_get(adapter->mac_base, &params);
		int sub_rc;

		if (save_rc)
			netdev_err(adapter->netdev,
				   "%s: failed to save board params before FLR (rc %d) - will skip restore\n",
				   __func__, save_rc);
		/* Read into a scratch buffer, never over adapter->mac_addr: on
		 * failure the read leaves it zeroed, which discards the address
		 * already resolved from DT and then stores zeros back into the EC
		 * below. Same shape as the board-params guard above. #340 */
		{
			u8 ec_addr[ETH_ALEN];

			sub_rc = al_eth_mac_addr_read(adapter->ec_base, 0, ec_addr);
			if (sub_rc)
				netdev_err(adapter->netdev,
					   "%s: no mac address in the EC to save before FLR (rc %d) - keeping %pM\n",
					   __func__, sub_rc, adapter->mac_addr);
			else if (!is_valid_ether_addr(ec_addr))
				netdev_err(adapter->netdev,
					   "%s: EC holds an invalid mac %pM - keeping %pM\n",
					   __func__, ec_addr, adapter->mac_addr);
			else
				ether_addr_copy(adapter->mac_addr, ec_addr);
		}

		rc = al_eth_flr_rmn(&al_eth_read_pci_config,
			&al_eth_write_pci_config,
			adapter->pdev, adapter->mac_base);

		/* restore params - only if the save above actually succeeded */
		if (!save_rc) {
			sub_rc = al_eth_board_params_set(adapter->mac_base, &params);
			if (sub_rc)
				netdev_err(adapter->netdev,
					   "%s: failed to restore board params after FLR (rc %d)\n",
					   __func__, sub_rc);
		}
		/* Only ever write a real address back. Storing a zeroed buffer is
		 * what left the EC empty for the next reader. #340 */
		if (is_valid_ether_addr(adapter->mac_addr)) {
			sub_rc = al_eth_mac_addr_store(adapter->ec_base, 0,
						       adapter->mac_addr);
			if (sub_rc)
				netdev_err(adapter->netdev,
					   "%s: failed to restore mac address after FLR (rc %d)\n",
					   __func__, sub_rc);
		}
	}
	return rc;
}

static __must_check int
al_eth_hal_adapter_init(struct al_eth_adapter *adapter)
{
	struct al_hal_eth_adapter *hal_adapter = &adapter->hal_adapter;
	struct al_udma_params udma_params;
	int rc;
	int i;

	hal_adapter->name = adapter->name;
	hal_adapter->rev_id = adapter->rev_id;
	hal_adapter->udma_id = adapter->udma_num;
	hal_adapter->udma_regs_base = adapter->udma_base;
	hal_adapter->ec_regs_base = (struct al_ec_regs __iomem*)adapter->ec_base;
	hal_adapter->mac_regs_base = (struct al_eth_mac_regs __iomem*)adapter->mac_base;
	hal_adapter->unit_regs = (struct unit_regs __iomem *)adapter->udma_base;
	hal_adapter->enable_rx_parser = 1;
	hal_adapter->serdes_lane = adapter->serdes_lane;
	hal_adapter->ec_ints_base = ((void __iomem *)hal_adapter->ec_regs_base) + 0x1c00;
	hal_adapter->mac_ints_base = ((void __iomem *)hal_adapter->mac_regs_base) + 0x800;

	/* initialize Tx udma */
	udma_params.udma_regs_base = hal_adapter->unit_regs;
	udma_params.type = UDMA_TX;
	udma_params.num_of_queues = AL_ETH_UDMA_TX_QUEUES;
	udma_params.name = "eth tx";
	rc = al_udma_init(&hal_adapter->tx_udma, &udma_params);

	if (rc != 0) {
		pr_err("failed to initialize %s, error %d\n",
			 udma_params.name, rc);
		return rc;
	}
	/* initialize Rx udma */
	udma_params.udma_regs_base = hal_adapter->unit_regs;
	udma_params.type = UDMA_RX;
	udma_params.num_of_queues = AL_ETH_UDMA_RX_QUEUES;
	udma_params.name = "eth rx";
	rc = al_udma_init(&hal_adapter->rx_udma, &udma_params);

	if (rc != 0) {
		pr_err("failed to initialize %s, error %d\n",
			 udma_params.name, rc);
		return rc;
	}

	/* init queue structure fields required for udma_q_reset */
	for (i = 0; i < adapter->num_tx_queues; i++) {
		struct al_eth_ring *ring = &adapter->tx_ring[i];

		rc = al_udma_q_handle_get(&hal_adapter->tx_udma, i, &ring->dma_q);
		if (rc)
			return rc;
		ring->dma_q->q_regs = (union udma_q_regs __iomem *)
				&hal_adapter->tx_udma.udma_regs->m2s.m2s_q[i];
		ring->dma_q->qid = i;
		ring->dma_q->udma = &hal_adapter->tx_udma;
	}

	for (i = 0; i < adapter->num_rx_queues; i++) {
		struct al_eth_ring *ring = &adapter->rx_ring[i];

		rc = al_udma_q_handle_get(&hal_adapter->rx_udma, i, &ring->dma_q);
		if (rc)
			return rc;
		ring->dma_q->q_regs = (union udma_q_regs __iomem *)
				&hal_adapter->rx_udma.udma_regs->s2m.s2m_q[i];
		ring->dma_q->qid = i;
		ring->dma_q->udma = &hal_adapter->rx_udma;
	}

	return 0;
}

static __must_check int
al_eth_init_rings(struct al_eth_adapter *adapter)
{
	int i, rc;
	uint sb_clk_freq =  AL_ETH_REF_CLK_FREQ_TO_HZ(adapter->ref_clk_freq) / 1000;

	for (i = 0; i < adapter->num_tx_queues; i++) {
		struct al_eth_ring *ring = &adapter->tx_ring[i];

		ring->dev = &adapter->pdev->dev;
		ring->netdev = adapter->netdev;
		rc = al_udma_q_handle_get(&adapter->hal_adapter.tx_udma, i, &ring->dma_q);
		if (rc)
			return rc;
		ring->sw_count = adapter->tx_ring_count;
		ring->hw_count = adapter->tx_descs_count;
		ring->unmask_reg_offset = al_udma_iofic_unmask_offset_get(
						(struct unit_regs *)adapter->udma_base,
						AL_UDMA_IOFIC_LEVEL_PRIMARY,
						AL_INT_GROUP_C);
		ring->unmask_val = ~(1 << i);

		ring->moderation_table_indx = AL_ETH_INTR_MODERATION_LOWEST;
		ring->smoothed_interval = AL_ETH_INTR_LOWEST_VALUE(sb_clk_freq);
		ring->packets = 0;
		ring->bytes = 0;
		u64_stats_init(&ring->syncp);
	}

	for (i = 0; i < adapter->num_rx_queues; i++) {
		struct al_eth_ring *ring = &adapter->rx_ring[i];

		ring->dev = &adapter->pdev->dev;
		ring->netdev = adapter->netdev;
		ring->napi = &adapter->al_napi[AL_ETH_RXQ_NAPI_IDX(adapter,
				i)].napi;
		rc = al_udma_q_handle_get(&adapter->hal_adapter.rx_udma, i, &ring->dma_q);
		if (rc)
			return rc;
		ring->sw_count = adapter->rx_ring_count;
		ring->hw_count = adapter->rx_descs_count;
		ring->unmask_reg_offset = al_udma_iofic_unmask_offset_get(
						(struct unit_regs *)adapter->udma_base,
						AL_UDMA_IOFIC_LEVEL_PRIMARY,
						AL_INT_GROUP_B);
		ring->unmask_val = ~(1 << i);

		ring->moderation_table_indx = AL_ETH_INTR_MODERATION_LOWEST;
		ring->smoothed_interval = AL_ETH_INTR_LOWEST_VALUE(sb_clk_freq);
		ring->packets = 0;
		ring->bytes = 0;
		u64_stats_init(&ring->syncp);
	}

	return 0;
}

/**
 * al_eth_setup_tx_resources - allocate Tx resources (Descriptors)
 * @adapter: network interface device structure
 * @qid: queue index
 *
 * Return 0 on success, negative on failure
 **/
static int
al_eth_setup_tx_resources(struct al_eth_adapter *adapter, int qid)
{
	struct al_eth_ring *tx_ring = &adapter->tx_ring[qid];
	struct device *dev = tx_ring->dev;
	struct al_udma_q_params *q_params = &tx_ring->q_params;
	int size;

	size = sizeof(struct al_eth_tx_buffer) * tx_ring->sw_count;

	tx_ring->tx_buffer_info = kzalloc(size, GFP_KERNEL);
	if (!tx_ring->tx_buffer_info)
		return -ENOMEM;

	/* TODO: consider ALIGN to page size */
	tx_ring->descs_size = tx_ring->hw_count * sizeof(union al_udma_desc);
	q_params->size = tx_ring->hw_count;

	q_params->desc_base = dma_alloc_coherent(dev,
					tx_ring->descs_size,
					&q_params->desc_phy_base,
					GFP_KERNEL);

	if (!q_params->desc_base)
		return -ENOMEM;

	q_params->cdesc_base = NULL; /* completion queue not used for tx */
	q_params->cdesc_size = 8;

	/* Reset ethtool TX statistics */
	memset(&tx_ring->tx_stats, 0x0, sizeof(tx_ring->tx_stats));

	tx_ring->next_to_use = 0;
	tx_ring->next_to_clean = 0;
	tx_ring->tx_comp_carry = 0;
	return 0;
}

/**
 * al_eth_free_tx_resources - Free Tx Resources per Queue
 * @adapter: network interface device structure
 * @qid: queue index
 *
 * Free all transmit software resources
 **/
static void
al_eth_free_tx_resources(struct al_eth_adapter *adapter, int qid)
{
	struct al_eth_ring *tx_ring = &adapter->tx_ring[qid];
	struct al_udma_q_params *q_params = &tx_ring->q_params;

	netdev_dbg(adapter->netdev, "%s qid %d\n", __func__, qid);

	kfree(tx_ring->tx_buffer_info);
	tx_ring->tx_buffer_info = NULL;

	/* if not set, then don't free */
	if (!q_params->desc_base)
		return;

	dma_free_coherent(tx_ring->dev, tx_ring->descs_size,
			  q_params->desc_base,
			  q_params->desc_phy_base);

	q_params->desc_base = NULL;
}


/**
 * al_eth_setup_all_tx_resources - allocate all queues Tx resources
 * @adapter: private structure
 *
 * Return 0 on success, negative on failure
 **/
static int
al_eth_setup_all_tx_resources(struct al_eth_adapter *adapter)
{
	int i, rc = 0;

	for (i = 0; i < adapter->num_tx_queues; i++) {
		rc = al_eth_setup_tx_resources(adapter, i);
		if (!rc)
			continue;

		netdev_err(adapter->netdev, "Allocation for Tx Queue %u failed\n", i);
		goto err_setup_tx;
	}

	return 0;
err_setup_tx:
	/* rewind the index freeing the rings as we go */
	while (i--)
		al_eth_free_tx_resources(adapter, i);
	return rc;
}

/**
 * al_eth_free_all_tx_resources - Free Tx Resources for All Queues
 * @adapter: board private structure
 *
 * Free all transmit software resources
 **/
static void
al_eth_free_all_tx_resources(struct al_eth_adapter *adapter)
{
	int i;

	for (i = 0; i < adapter->num_tx_queues; i++)
		if (adapter->tx_ring[i].q_params.desc_base)
			al_eth_free_tx_resources(adapter, i);
}


/**
 * al_eth_setup_rx_resources - allocate Rx resources (Descriptors)
 * @adapter: network interface device structure
 * @qid: queue index
 *
 * Returns 0 on success, negative on failure
 **/
static int
al_eth_setup_rx_resources(struct al_eth_adapter *adapter, unsigned int qid)
{
	struct al_eth_ring *rx_ring = &adapter->rx_ring[qid];
	struct device *dev = rx_ring->dev;
	struct al_udma_q_params *q_params = &rx_ring->q_params;
	int size;

	size = sizeof(struct al_eth_rx_buffer) * rx_ring->sw_count;

	/* alloc extra element so in rx path we can always prefetch rx_info + 1*/
	size += 1;

	rx_ring->rx_buffer_info = kzalloc(size, GFP_KERNEL);
	if (!rx_ring->rx_buffer_info)
		return -ENOMEM;

	/* TODO: consider Round up to nearest 4K */
	rx_ring->descs_size = rx_ring->hw_count * sizeof(union al_udma_desc);
	q_params->size = rx_ring->hw_count;

	q_params->desc_base = dma_alloc_coherent(dev, rx_ring->descs_size,
					&q_params->desc_phy_base,
					GFP_KERNEL);
	if (!q_params->desc_base)
		return -ENOMEM;

	q_params->cdesc_size = 16;
	rx_ring->cdescs_size = rx_ring->hw_count * q_params->cdesc_size;
	q_params->cdesc_base = dma_alloc_coherent(dev,
					   rx_ring->cdescs_size,
					   &q_params->cdesc_phy_base,
					   GFP_KERNEL);
	if (!q_params->cdesc_base)
		return -ENOMEM;

	/* Zero out the descriptor ring */
	memset(q_params->cdesc_base, 0, rx_ring->cdescs_size);

	/* Reset ethtool RX statistics */
	memset(&rx_ring->rx_stats, 0x0, sizeof(rx_ring->rx_stats));

	rx_ring->next_to_clean = 0;
	rx_ring->next_to_use = 0;

	{
		struct page_pool_params pp_params = { 0 };

		pp_params.order = 0;
		pp_params.pool_size = rx_ring->sw_count;
		pp_params.nid = NUMA_NO_NODE;
		pp_params.dev = dev;
		pp_params.napi = rx_ring->napi;
		pp_params.dma_dir = DMA_FROM_DEVICE;
		pp_params.max_len = PAGE_SIZE - AL_ETH_RX_OFFSET;
		pp_params.offset = AL_ETH_RX_OFFSET;
		pp_params.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV;

		rx_ring->page_pool = page_pool_create(&pp_params);
		if (IS_ERR(rx_ring->page_pool)) {
			int rc = PTR_ERR(rx_ring->page_pool);

			dev_err(dev, "failed to create page pool for rx queue %d: %d\n",
				qid, rc);
			rx_ring->page_pool = NULL;
			return rc;
		}
	}

	return 0;
}

/**
 * al_eth_free_rx_resources - Free Rx Resources
 * @adapter: network interface device structure
 * @qid: queue index
 *
 * Free all receive software resources
 **/
static void
al_eth_free_rx_resources(struct al_eth_adapter *adapter, unsigned int qid)
{
	struct al_eth_ring *rx_ring = &adapter->rx_ring[qid];
	struct al_udma_q_params *q_params = &rx_ring->q_params;

	kfree(rx_ring->rx_buffer_info);
	rx_ring->rx_buffer_info = NULL;

	if (rx_ring->page_pool) {
		page_pool_destroy(rx_ring->page_pool);
		rx_ring->page_pool = NULL;
	}

	/* if not set, then don't free */
	if (!q_params->desc_base)
		return;

	dma_free_coherent(rx_ring->dev, rx_ring->descs_size,
			  q_params->desc_base,
			  q_params->desc_phy_base);

	q_params->desc_base = NULL;

	/* if not set, then don't free */
	if (!q_params->cdesc_base)
		return;

	dma_free_coherent(rx_ring->dev, rx_ring->cdescs_size,
			  q_params->cdesc_base,
			  q_params->cdesc_phy_base);

	q_params->cdesc_phy_base = 0;
}

/**
 * al_eth_setup_all_rx_resources - allocate all queues Rx resources
 * @adapter: board private structure
 *
 * Return 0 on success, negative on failure
 **/
static int al_eth_setup_all_rx_resources(struct al_eth_adapter *adapter)
{
	int i, rc = 0;

	for (i = 0; i < adapter->num_rx_queues; i++) {
		rc = al_eth_setup_rx_resources(adapter, i);
		if (!rc)
			continue;

		netdev_err(adapter->netdev, "Allocation for Rx Queue %u failed\n", i);
		goto err_setup_rx;
	}
	return 0;

err_setup_rx:
	/* rewind the index freeing the rings as we go */
	while (i--)
		al_eth_free_rx_resources(adapter, i);
	return rc;
}

/**
 * al_eth_free_all_rx_resources - Free Rx Resources for All Queues
 * @adapter: board private structure
 *
 * Free all receive software resources
 **/
static void al_eth_free_all_rx_resources(struct al_eth_adapter *adapter)
{
	int i;

	for (i = 0; i < adapter->num_rx_queues; i++)
		if (adapter->rx_ring[i].q_params.desc_base)
			al_eth_free_rx_resources(adapter, i);
}

static inline int
al_eth_alloc_rx_frag(struct al_eth_adapter *adapter,
		     struct al_eth_ring *rx_ring,
		     struct al_eth_rx_buffer *rx_info)
{
	struct al_buf *al_buf;
	struct page *page;
	dma_addr_t dma;
	unsigned int offset;

	/* if previous allocated frag is not used */
	if (rx_info->data != NULL)
		return 0;

	rx_info->data_size = min_t(unsigned int,
				  (rx_ring->netdev->mtu + ETH_HLEN + ETH_FCS_LEN + VLAN_HLEN),
				   adapter->max_rx_buff_alloc_size);

	rx_info->data_size = max_t(unsigned int,
				   rx_info->data_size,
				   AL_ETH_DEFAULT_MIN_RX_BUFF_ALLOC_SIZE);

	/* page_pool keeps pages DMA-mapped and recycles them across
	 * refills instead of a fresh netdev_alloc_frag()+dma_map_single()
	 * per buffer - see docs/kernel-boot-fixes.md, #168. */
	page = page_pool_dev_alloc_frag(rx_ring->page_pool, &offset,
			SKB_DATA_ALIGN(rx_info->data_size + AL_ETH_RX_OFFSET));
	if (!page)
		return -ENOMEM;

	dma = page_pool_get_dma_addr(page) + offset + AL_ETH_RX_OFFSET;
	netdev_dbg(rx_ring->netdev, "alloc frag page %p offset %u, rx_info %p len %x\n",
		page, offset, rx_info, rx_info->data_size);

	rx_info->data = page_address(page) + offset;
	rx_info->page = page;
	rx_info->page_offset = offset;
	al_buf = &rx_info->al_buf;
	dma_unmap_addr_set(al_buf, addr, dma);
	dma_unmap_addr_set(rx_info, dma, dma);
	dma_unmap_len_set(al_buf, len, rx_info->data_size);
	return 0;
}

static void
al_eth_free_rx_frag(struct al_eth_adapter *adapter,
		    struct al_eth_ring *rx_ring,
		    struct al_eth_rx_buffer *rx_info)
{
	if (!rx_info->data)
		return;

	page_pool_put_full_page(rx_ring->page_pool, rx_info->page, false);
	rx_info->data = NULL;
	rx_info->page = NULL;
}

static int
al_eth_refill_rx_bufs(struct al_eth_adapter *adapter, unsigned int qid,
		      unsigned int num)
{
	struct al_eth_ring *rx_ring = &adapter->rx_ring[qid];
	u16 next_to_use;
	unsigned int i;

	next_to_use = rx_ring->next_to_use;

	for (i = 0; i < num; i++) {
		int rc;
		struct al_eth_rx_buffer *rx_info = &rx_ring->rx_buffer_info[next_to_use];

		if (unlikely(al_eth_alloc_rx_frag(adapter, rx_ring, rx_info) < 0)) {
			net_warn_ratelimited("%s: failed to alloc buffer for rx queue %d\n",
				    adapter->netdev->name, qid);
			break;
		}
		rc = al_eth_rx_buffer_add(rx_ring->dma_q,
					 &rx_info->al_buf, AL_ETH_RX_FLAGS_INT,
					 NULL);
		if (unlikely(rc)) {
			net_warn_ratelimited("%s: failed to add buffer for rx queue %d\n",
				    adapter->netdev->name, qid);
			break;

		}
		next_to_use = AL_ETH_RX_RING_IDX_NEXT(rx_ring, next_to_use);
	}

	if (unlikely(i < num)) {
		net_warn_ratelimited("%s: refilled rx queue %d with %d pages only - available %d\n",
			    adapter->netdev->name, qid, i, al_udma_available_get(rx_ring->dma_q));
	}

	if (likely(i))
		al_eth_rx_buffer_action(rx_ring->dma_q, i);

	rx_ring->next_to_use = next_to_use;

	return i;
}

static void
al_eth_free_rx_bufs(struct al_eth_adapter *adapter, unsigned int qid)
{
	struct al_eth_ring *rx_ring = &adapter->rx_ring[qid];
	unsigned int i;

	for (i = 0; i < AL_ETH_DEFAULT_RX_DESCS; i++) {
		struct al_eth_rx_buffer *rx_info = &rx_ring->rx_buffer_info[i];

		if (rx_info->data)
			al_eth_free_rx_frag(adapter, rx_ring, rx_info);
	}
}

/**
 * al_eth_refill_all_rx_bufs - allocate all queues Rx buffers
 * @adapter: board private structure
 *
 **/
static void
al_eth_refill_all_rx_bufs(struct al_eth_adapter *adapter)
{
	int i;

	for (i = 0; i < adapter->num_rx_queues; i++)
		al_eth_refill_rx_bufs(adapter, i, AL_ETH_DEFAULT_RX_DESCS - 1);
}

static void
al_eth_free_all_rx_bufs(struct al_eth_adapter *adapter)
{
	int i;

	for (i = 0; i < adapter->num_rx_queues; i++)
		al_eth_free_rx_bufs(adapter, i);
}

/**
 * al_eth_free_tx_bufs - Free Tx Buffers per Queue
 * @adapter: network interface device structure
 * @qid: queue index
 **/
static void
al_eth_free_tx_bufs(struct al_eth_adapter *adapter, unsigned int qid)
{
	struct al_eth_ring *tx_ring = &adapter->tx_ring[qid];
	unsigned int i;
	bool udma_debug_printed = 0;

	for (i = 0; i < AL_ETH_DEFAULT_TX_SW_DESCS; i++) {
		struct al_eth_tx_buffer *tx_info = &tx_ring->tx_buffer_info[i];
		struct al_buf *al_buf;
		int nr_frags;
		int j;

		if (tx_info->skb == NULL)
			continue;

		if (!udma_debug_printed) {
			al_udma_regs_print(tx_ring->dma_q->udma, AL_UDMA_DEBUG_QUEUE(qid));
			al_udma_q_struct_print(tx_ring->dma_q->udma, qid);
			udma_debug_printed = 1;
		}
		netdev_warn(adapter->netdev, "free uncompleted tx skb qid %d idx 0x%x\n",
				qid, i);

		al_buf = tx_info->hal_pkt.bufs;
		dma_unmap_single(&adapter->pdev->dev,
				 dma_unmap_addr(al_buf, addr),
				 dma_unmap_len(al_buf, len), DMA_TO_DEVICE);

		/* unmap remaining mapped pages */
		nr_frags = tx_info->hal_pkt.num_of_bufs - 1;
		for (j = 0; j < nr_frags; j++) {
			al_buf++;
			dma_unmap_page(&adapter->pdev->dev,
				       dma_unmap_addr(al_buf, addr),
				       dma_unmap_len(al_buf, len),
				       DMA_TO_DEVICE);
		}

		dev_kfree_skb_any(tx_info->skb);
	}
	netdev_tx_reset_queue(netdev_get_tx_queue(adapter->netdev, qid));
}

static void
al_eth_free_all_tx_bufs(struct al_eth_adapter *adapter)
{
	int i;

	for (i = 0; i < adapter->num_tx_queues; i++)
		al_eth_free_tx_bufs(adapter, i);
}

static int al_eth_request_irq(struct al_eth_adapter *adapter)
{
	unsigned long flags;
	struct al_eth_irq *irq;
	int rc = 0, i;

	if (adapter->flags & AL_ETH_FLAG_MSIX_ENABLED)
		flags = 0;
	else
		flags = IRQF_SHARED;

	for (i = 0; i < adapter->irq_vecs; i++) {
		irq = &adapter->irq_tbl[i];
		rc = request_irq(irq->vector, irq->handler, flags, irq->name, irq->data);
		if (rc) {
			netdev_err(adapter->netdev,
				"failed to request irq. index %d rc %d\n", i, rc);
			break;
		}
		irq->requested = 1;

		netdev_dbg(adapter->netdev,
			"set affinity hint of irq. index %d to 0x%lx (irq vector: %d)\n",
			i, irq->affinity_hint_mask.bits[0], irq->vector);

		irq_set_affinity_hint(irq->vector, &irq->affinity_hint_mask);
	}
	return rc;
}

static void __al_eth_free_irq(struct al_eth_adapter *adapter)
{
	struct al_eth_irq *irq;
	int i;

	for (i = 0; i < adapter->irq_vecs; i++) {
		irq = &adapter->irq_tbl[i];
		if (irq->requested) {
			irq_set_affinity_hint(irq->vector, NULL);
			free_irq(irq->vector, irq->data);
		}
		irq->requested = 0;
	}
}

static void
al_eth_free_irq(struct al_eth_adapter *adapter)
{
#ifdef CONFIG_RFS_ACCEL
	if (adapter->msix_vecs >= 1) {
		free_irq_cpu_rmap(adapter->netdev->rx_cpu_rmap);
		adapter->netdev->rx_cpu_rmap = NULL;
	}
#endif

	__al_eth_free_irq(adapter);
	if (adapter->flags & AL_ETH_FLAG_MSIX_ENABLED)
		pci_disable_msix(adapter->pdev);

	adapter->flags &= ~AL_ETH_FLAG_MSIX_ENABLED;

	kfree(adapter->msix_entries);
	adapter->msix_entries = NULL;
}

/**
 * al_eth_tx_poll - NAPI Tx polling callback
 * @napi: structure for representing this polling device
 * @budget: how many packets driver is allowed to clean
 *
 * This function is used for legacy and MSI, NAPI mode
 **/
static int
al_eth_tx_poll(struct napi_struct *napi, int budget)
{
	struct al_eth_napi *al_napi = container_of(napi, struct al_eth_napi, napi);
	struct al_eth_adapter *adapter = al_napi->adapter;
	unsigned int qid = al_napi->qid;
	struct al_eth_ring *tx_ring = &adapter->tx_ring[qid];
	struct netdev_queue *txq;
	unsigned int tx_bytes = 0;
	unsigned int total_done;
	u16 next_to_clean;
	int tx_pkt = 0;
	total_done = al_eth_comp_tx_get(tx_ring->dma_q);
	/* al_eth_comp_tx_get() returns int while wrapping a uint32_t HAL
	 * value (al_udma_cdesc_get_all()) - a value with the top bit set
	 * would come back negative and silently become huge here via the
	 * int->unsigned assignment. Ring size is a small fixed constant
	 * (AL_ETH_DEFAULT_TX_SW_DESCS); a real completion count can never
	 * legitimately approach it, so treat anything absurd as corruption
	 * and refuse to run the free/unmap loop on it rather than walking
	 * off into buffers that are still in flight.
	 */
	if (unlikely(total_done > AL_ETH_DEFAULT_TX_SW_DESCS)) {
		netdev_err(adapter->netdev,
			   "q %d: al_eth_comp_tx_get returned an out-of-range completion count %u (ring size %u) - dropping it, not processing\n",
			   qid, total_done, AL_ETH_DEFAULT_TX_SW_DESCS);
		total_done = 0;
	}
	dev_dbg(&adapter->pdev->dev, "tx_poll: q %d total completed descs %x\n",
		qid, total_done);
	/* comp_tx_get() already acked these; a packet cut mid-way keeps its share */
	total_done += tx_ring->tx_comp_carry;
	next_to_clean = tx_ring->next_to_clean;
	txq = netdev_get_tx_queue(adapter->netdev, qid);

	while (total_done) {
		struct al_eth_tx_buffer *tx_info;
		struct sk_buff *skb;
		struct al_buf *al_buf;
		int i, nr_frags;

		tx_info = &tx_ring->tx_buffer_info[next_to_clean];
		/* stop if not all descriptors of the packet are completed */
		if (tx_info->tx_descs > total_done)
			break;

		skb = tx_info->skb;

		/* prefetch skb_end_pointer() to speedup skb_shinfo(skb) */
		prefetch(&skb->end);

		tx_info->skb = NULL;
		al_buf = tx_info->hal_pkt.bufs;
		dma_unmap_single(tx_ring->dev, dma_unmap_addr(al_buf, addr),
				 dma_unmap_len(al_buf, len), DMA_TO_DEVICE);

		/* unmap remaining mapped pages */
		nr_frags = tx_info->hal_pkt.num_of_bufs - 1;
		for (i = 0; i < nr_frags; i++) {
			al_buf++;
			dma_unmap_page(tx_ring->dev, dma_unmap_addr(al_buf, addr),
				       dma_unmap_len(al_buf, len), DMA_TO_DEVICE);
		}

		tx_bytes += skb->len;
		dev_dbg(&adapter->pdev->dev, "tx_poll: q %d skb %p completed\n",
				qid, skb);
		/* NAPI-aware free: returns the skb to the per-cpu cache
		 * instead of straight to the slab allocator (#205). */
		napi_consume_skb(skb, budget);
		tx_pkt++;

		total_done -= tx_info->tx_descs;
		next_to_clean = AL_ETH_TX_RING_IDX_NEXT(tx_ring, next_to_clean);
	}

	tx_ring->tx_comp_carry = total_done;

	netdev_tx_completed_queue(txq, tx_pkt, tx_bytes);

	/* Counters for adaptive moderation. These used to be accumulated with
	 * the RUNNING TOTALS inside the completion loop above, so N packets
	 * added N(N+1)/2 - quadratic over-counting that would slam moderation
	 * straight to HIGHEST the moment the adaptive TX path is wired up.
	 * Add once, after the loop, matching al_eth_rx_poll(). */
	tx_ring->packets += tx_pkt;
	tx_ring->bytes += tx_bytes;

	tx_ring->next_to_clean = next_to_clean;

	dev_dbg(&adapter->pdev->dev, "tx_poll: q %d done next to clean %x\n",
		qid, next_to_clean);

	/* need to make the rings circular update visible to
	 * al_eth_start_xmit() before checking for netif_queue_stopped().
	 */
	smp_mb();

	if (unlikely(netif_tx_queue_stopped(txq) &&
		     (al_udma_available_get(tx_ring->dma_q) > AL_ETH_TX_WAKEUP_THRESH))) {
		__netif_tx_lock(txq, smp_processor_id());
		if (netif_tx_queue_stopped(txq) &&
		    (al_udma_available_get(tx_ring->dma_q) > AL_ETH_TX_WAKEUP_THRESH))
			netif_tx_wake_queue(txq);
		__netif_tx_unlock(txq);
	}

	/* all work done, exit the polling mode */
	napi_complete(napi);
	/* SCHED must be visible as clear before the vector can fire again (#379) */
	wmb();
	al_reg_write32_relaxed(tx_ring->unmask_reg_offset, tx_ring->unmask_val);
	/* a completion landing before the unmask raised no edge (#418) */
	al_eth_vector_recheck(napi,
			      al_eth_tx_comp_pending(tx_ring->dma_q,
						     READ_ONCE(tx_ring->next_to_use) != next_to_clean),
			      &tx_ring->tx_stats.vector_repolls);
	return 0;
}

/**
 * al_eth_rx_checksum - indicate in skb if hw indicated a good cksum
 * @adapter: structure containing adapter specific data
 * @hal_pkt: HAL structure for the packet
 * @skb: skb currently being received and modified
 **/
static inline void al_eth_rx_checksum(struct al_eth_adapter *adapter,
				      struct al_eth_pkt *hal_pkt,
				      struct sk_buff *skb)
{
	skb_checksum_none_assert(skb);

	/* Rx csum disabled */
	if (unlikely(!(adapter->netdev->features & NETIF_F_RXCSUM))) {
		netdev_dbg(adapter->netdev, "hw checksum offloading disabled\n");
		return;
	}

	/* if IP and error */
	if (unlikely((hal_pkt->l3_proto_idx == AL_ETH_PROTO_ID_IPv4) &&
		(hal_pkt->flags & AL_ETH_RX_FLAGS_L3_CSUM_ERR))) {
		/* ipv4 checksum error */
		netdev_dbg(adapter->netdev, "rx ipv4 header checksum error\n");
		return;
	}

	/* if TCP/UDP */
	if (likely((hal_pkt->l4_proto_idx == AL_ETH_PROTO_ID_TCP) ||
	   (hal_pkt->l4_proto_idx == AL_ETH_PROTO_ID_UDP))) {
		/* TODO: check if we need the test above for TCP/UDP */
		if (unlikely(hal_pkt->flags & AL_ETH_RX_FLAGS_L4_CSUM_ERR)) {
			/* TCP/UDP checksum error */
			netdev_dbg(adapter->netdev, "rx L4 checksum error\n");
			return;
		} else {
			netdev_dbg(adapter->netdev, "rx checksum correct\n");
			skb->ip_summed = CHECKSUM_UNNECESSARY;
		}
	}
}

/**
 * al_eth_rx_poll_finish - refill the ring, then leave polling mode if under budget
 *
 * An under-budget poll MUST napi_complete() whatever the refill did: scheduling
 * from inside poll is a no-op (SCHED is still set) and left the queue dead with
 * its IRQ masked (#305). Same as ena_io_poll(): complete when under budget.
 * A short refill is counted; al_eth_rx_watchdog() recovers an emptied ring.
 */
static void
al_eth_rx_poll_finish(struct al_eth_adapter *adapter, struct al_eth_ring *rx_ring,
		      struct napi_struct *napi, unsigned int qid, int budget_left)
{
	int refill_required = al_udma_available_get(rx_ring->dma_q);
	int refill_actual = al_eth_refill_rx_bufs(adapter, qid, refill_required);

	if (unlikely(refill_actual < refill_required)) {
		u64_stats_update_begin(&rx_ring->syncp);
		rx_ring->rx_stats.refill_fail++;
		u64_stats_update_end(&rx_ring->syncp);
	}

	if (budget_left > 0) {
		napi_complete(napi);
		if (adapter->adaptive_intr_rate)
			al_eth_update_intr_moderation(adapter, qid, AL_ETH_RX);
		/* SCHED must be visible as clear before the vector can fire again (#379) */
		wmb();
		al_reg_write32_relaxed(rx_ring->unmask_reg_offset, rx_ring->unmask_val);
		/* order the unmask before the ring read; a completion landing before it raised no edge (#418) */
		mb();
		al_eth_vector_recheck(napi, al_eth_rx_comp_pending(rx_ring->dma_q),
				      &rx_ring->rx_stats.vector_repolls);
	}
}

/**
 * al_eth_check_for_empty_rx_ring - kick NAPI on a ring that has no buffers
 *
 * With every RX descriptor consumed and none refilled the MAC has nowhere to
 * write, no completion arrives, so no IRQ ever runs rx_poll to refill:
 * ena check_for_empty_rx_ring(). Empty = all descriptors free.
 */
static void al_eth_check_for_empty_rx_ring(struct al_eth_adapter *adapter)
{
	int i;

	for (i = 0; i < adapter->num_rx_queues; i++) {
		struct al_eth_ring *rx_ring = &adapter->rx_ring[i];

		if (al_udma_available_get(rx_ring->dma_q) != AL_ETH_DEFAULT_RX_DESCS - 1) {
			rx_ring->empty_rx_queue = 0;
			continue;
		}
		if (++rx_ring->empty_rx_queue < AL_ETH_EMPTY_RX_REFILL)
			continue;

		u64_stats_update_begin(&rx_ring->syncp);
		rx_ring->rx_stats.empty_ring++;
		u64_stats_update_end(&rx_ring->syncp);
		netdev_err(adapter->netdev, "rx queue %d empty, rescheduling to refill\n", i);
		napi_schedule(rx_ring->napi);
		rx_ring->empty_rx_queue = 0;
	}
}

/**
 * al_eth_check_for_stuck_vectors - re-poll a queue whose vector is masked with no poll pending
 *
 * A vector auto-masks when it fires and only the poll's unmask re-arms it. Mask
 * set + NAPI_STATE_SCHED clear is a nanosecond window in normal operation; seen
 * on two ticks running it is a lost wakeup and nothing will ever unmask it.
 * Scheduling NAPI makes the poll do the unmask (#379, ena missing-interrupt check).
 */
static void al_eth_check_for_stuck_vectors(struct al_eth_adapter *adapter)
{
	struct unit_regs __iomem *regs_base = (struct unit_regs __iomem *)adapter->udma_base;
	void __iomem *iofic = al_udma_iofic_reg_base_get(regs_base, AL_UDMA_IOFIC_LEVEL_PRIMARY);
	u32 mask_b = al_iofic_read_mask(iofic, AL_INT_GROUP_B);
	u32 mask_c = al_iofic_read_mask(iofic, AL_INT_GROUP_C);
	u64 stalls, *cnt;
	int i;

	for (i = 0; i < adapter->num_rx_queues + adapter->num_tx_queues; i++) {
		bool rx = i < adapter->num_rx_queues;
		int q = rx ? i : i - adapter->num_rx_queues;
		struct al_eth_ring *ring = rx ? &adapter->rx_ring[q] : &adapter->tx_ring[q];
		struct napi_struct *napi = &adapter->al_napi[i].napi;
		bool stuck = ((rx ? mask_b : mask_c) & BIT(q)) &&
			     !test_bit(NAPI_STATE_SCHED, &napi->state);

		if (!stuck) {
			ring->stuck_ticks = 0;
			continue;
		}
		if (++ring->stuck_ticks < AL_ETH_STUCK_VECTOR_TICKS)
			continue;

		ring->stuck_ticks = 0;
		cnt = rx ? &ring->rx_stats.vector_stalls : &ring->tx_stats.vector_stalls;
		u64_stats_update_begin(&ring->syncp);
		stalls = ++*cnt;
		u64_stats_update_end(&ring->syncp);
		netdev_warn(adapter->netdev, "%s queue %d: vector masked with no poll pending, polling to recover (stall %llu)\n",
			    rx ? "rx" : "tx", q, stalls);
		napi_schedule(napi);
	}
}

static void al_eth_rx_watchdog(struct timer_list *t)
{
	struct al_eth_adapter *adapter = timer_container_of(adapter, t, rx_watchdog);

	if (!adapter->up)
		return;

	al_eth_check_for_empty_rx_ring(adapter);
	al_eth_check_for_stuck_vectors(adapter);
	mod_timer(&adapter->rx_watchdog,
		  round_jiffies(jiffies + AL_ETH_RX_WATCHDOG_PERIOD));
}

/**
 * al_eth_rx_poll - NAPI Rx polling callback
 * @napi: structure for representing this polling device
 * @budget: how many packets driver is allowed to clean
 *
 * This function is used for legacy and MSI, NAPI mode
 **/
static int
al_eth_rx_poll(struct napi_struct *napi, int budget)
{
	struct al_eth_napi *al_napi = container_of(napi, struct al_eth_napi, napi);
	struct al_eth_adapter *adapter = al_napi->adapter;
	unsigned int qid = al_napi->qid;
	struct al_eth_ring *rx_ring = &adapter->rx_ring[qid];
	struct al_eth_pkt *hal_pkt = &rx_ring->hal_pkt;
	int work_done = 0;
	u16 next_to_clean = rx_ring->next_to_clean;
	unsigned int total_len = 0;
	unsigned int small_copy_len_pkt = 0;
	unsigned int rx_dropped = 0;

	/* netpoll polls with budget 0 for TX cleaning only (ena_io_poll()) */
	if (unlikely(budget <= 0))
		return 0;

	netdev_dbg(adapter->netdev, "%s qid %d\n", __func__, qid);

	do {
		struct sk_buff *skb;
		unsigned int descs;

		descs = al_eth_pkt_rx(rx_ring->dma_q, hal_pkt);
		if (unlikely(descs == 0))
			break;

		netdev_dbg(adapter->netdev, "rx_poll: q %d got packet from hal. descs %d\n",
					   qid, descs);
		netdev_dbg(adapter->netdev, "rx_poll: q %d flags %x. l3 proto %d l4 proto %d\n",
					qid, hal_pkt->flags, hal_pkt->l3_proto_idx,
					hal_pkt->l4_proto_idx);
		/**
		 * Increase packets counter
		 * will be used to adjust threshold if using adaptive interrupt moderation
		 **/
		rx_ring->packets++;

		/* ignore if detected dma or eth controller errors */
		if (hal_pkt->flags & (AL_ETH_RX_ERROR | AL_UDMA_CDESC_ERROR)) {
			netdev_dbg(adapter->netdev, "receive packet with error. flags = 0x%x\n", hal_pkt->flags);
			rx_dropped++;
			next_to_clean = AL_ETH_RX_RING_IDX_ADD(rx_ring, next_to_clean, descs);
			goto next;
		}

		/* allocate skb and fill it */
		skb = al_eth_rx_skb(adapter, rx_ring, hal_pkt, descs,
				&next_to_clean);

		/* exit if we failed to retrieve a buffer */
		if (unlikely(!skb)) {
			next_to_clean = AL_ETH_RX_RING_IDX_ADD(rx_ring,
					next_to_clean, descs);
			break;
		}

		al_eth_rx_checksum(adapter, hal_pkt, skb);

		if (likely(adapter->netdev->features & NETIF_F_RXHASH)) {
			uint32_t rxhash;
			enum pkt_hash_types type;
			/*
			 * The HW performs a 16-bit hash. Expand to 32-bit
			 * for the kernel's skb hash.
			 */
			rxhash = (((uint32_t)hal_pkt->rxhash) << 16) ^ hal_pkt->rxhash;
			if (likely((hal_pkt->l4_proto_idx == AL_ETH_PROTO_ID_TCP) ||
				   (hal_pkt->l4_proto_idx == AL_ETH_PROTO_ID_UDP)))
				type = PKT_HASH_TYPE_L4;
			else
				type = PKT_HASH_TYPE_L3;
			skb_set_hash(skb, rxhash, type);
		}

		skb_record_rx_queue(skb, qid);

		total_len += skb->len;
		if (hal_pkt->bufs[0].len <= adapter->small_copy_len) {
			small_copy_len_pkt++;
			napi_gro_receive(napi, skb);
		} else
			napi_gro_frags(napi);

next:
		budget--;
		work_done++;
	} while (likely(budget));

	rx_ring->next_to_clean = next_to_clean;

	u64_stats_update_begin(&rx_ring->syncp);
	rx_ring->rx_stats.bytes += total_len;
	rx_ring->rx_stats.packets += work_done - rx_dropped;
	rx_ring->rx_stats.dropped += rx_dropped;
	rx_ring->rx_stats.small_copy_len_pkt += small_copy_len_pkt;
	u64_stats_update_end(&rx_ring->syncp);

	al_eth_rx_poll_finish(adapter, rx_ring, napi, qid, budget);

	return work_done;
}

static void
al_eth_del_napi(struct al_eth_adapter *adapter)
{
	int i;
	int napi_num = adapter->num_rx_queues + adapter->num_tx_queues;

	for (i = 0; i < napi_num; i++)
		netif_napi_del(&adapter->al_napi[i].napi);
}

static void
al_eth_init_napi(struct al_eth_adapter *adapter)
{
	int i;
	int napi_num = adapter->num_rx_queues + adapter->num_tx_queues;

	for (i = 0; i < napi_num; i++) {
		struct al_eth_napi *napi = &adapter->al_napi[i];
		int (*poll)(struct napi_struct *, int);

		if (i < adapter->num_rx_queues) {
			poll = al_eth_rx_poll;
			napi->qid = i;
		} else {
			poll = al_eth_tx_poll;
			napi->qid = i - adapter->num_rx_queues;
		}
		netif_napi_add(adapter->netdev, &adapter->al_napi[i].napi, poll);
		napi->adapter = adapter;
	}
}


static void
al_eth_napi_disable_all(struct al_eth_adapter *adapter)
{
	int i;
	int napi_num = adapter->num_rx_queues + adapter->num_tx_queues;

	for (i = 0; i < napi_num; i++)
		napi_disable(&adapter->al_napi[i].napi);
}

static void
al_eth_napi_enable_all(struct al_eth_adapter *adapter)

{
	int i;
	int napi_num = adapter->num_rx_queues + adapter->num_tx_queues;

	for (i = 0; i < napi_num; i++)
		napi_enable(&adapter->al_napi[i].napi);
}

static void al_eth_restore_ethtool_params(struct al_eth_adapter *adapter)
{
	int i;
	unsigned int tx_usecs = adapter->tx_usecs;
	unsigned int rx_usecs = adapter->rx_usecs;

	adapter->tx_usecs = 0;
	adapter->rx_usecs = 0;

	al_eth_set_coalesce(adapter, tx_usecs, rx_usecs);

	for (i = 0; i < AL_ETH_RX_RSS_TABLE_SIZE; i++)
		if (al_eth_thash_table_set(&adapter->hal_adapter, i, adapter->udma_num,
					    adapter->rss_ind_tbl[i]))
			netdev_err(adapter->netdev, "%s: failed to set rss table entry %d\n",
				   __func__, i);
}

static int al_eth_up_complete(struct al_eth_adapter *adapter)
{
	int rc;

	al_eth_configure_int_mode(adapter);

	/*config rx fwd*/
	al_eth_config_rx_fwd(adapter);

	al_eth_init_napi(adapter);
	al_eth_napi_enable_all(adapter);

	al_eth_change_mtu(adapter->netdev, adapter->netdev->mtu);
	/* enable hw queues */
	al_eth_udma_queues_enable_all(adapter);

	al_eth_refill_all_rx_bufs(adapter);

	al_eth_interrupts_unmask(adapter);

	/** Linux kernel / Alpine integrated driver */
	/* enable forwarding interrupts from eth through pci end point*/
	if (IS_NIC(adapter->board_type))
		writel(0x1FFFF, adapter->internal_pcie_base + 0x1800000
				+ 0x1210);

	/* enable transmits */
	netif_tx_start_all_queues(adapter->netdev);

	/* enable flow control */
	al_eth_flow_ctrl_enable(adapter);

	al_eth_restore_ethtool_params(adapter);

	/* enable the mac tx and rx paths */
	rc = al_eth_mac_start(&adapter->hal_adapter);
	if (rc)
		netdev_err(adapter->netdev, "%s: failed to start mac (rc %d)\n", __func__, rc);
	return rc;
}

static int al_eth_up(struct al_eth_adapter *adapter)
{
	int rc;

	netdev_dbg(adapter->netdev, "%s\n", __func__);

	if (adapter->flags & AL_ETH_FLAG_RESET_REQUESTED) {
		al_eth_function_reset(adapter);
		adapter->flags &= ~AL_ETH_FLAG_RESET_REQUESTED;
	}

	rc = al_eth_hw_init(adapter);
	if (rc)
		goto err_hw_init_open;

	rc = al_eth_setup_int_mode(adapter, disable_msi);
	if (rc) {
		dev_err(&adapter->pdev->dev, "%s failed at setup interrupt mode! (rc %d)\n",
			__func__, rc);
		goto err_setup_int;
	}

	/* allocate transmit descriptors */
	rc = al_eth_setup_all_tx_resources(adapter);
	if (rc)
		goto err_setup_tx;

	/* allocate receive descriptors */
	rc = al_eth_setup_all_rx_resources(adapter);
	if (rc)
		goto err_setup_rx;

	rc = al_eth_request_irq(adapter);
	if (rc)
		goto err_req_irq;

	rc = al_eth_up_complete(adapter);
	if (rc)
		goto err_req_irq;

	adapter->up = true;

	timer_setup(&adapter->rx_watchdog, al_eth_rx_watchdog, 0);
	mod_timer(&adapter->rx_watchdog,
		  round_jiffies(jiffies + AL_ETH_RX_WATCHDOG_PERIOD));

	return rc;

err_req_irq:
	al_eth_free_all_rx_resources(adapter);
err_setup_rx:
	al_eth_free_all_tx_resources(adapter);
err_setup_tx:
	al_eth_free_irq(adapter);
err_setup_int:
	/* `rc` already holds the original failure that triggered this
	 * unwind - don't clobber it with a secondary cleanup-path failure,
	 * just make sure it's not silent. */
	if (al_eth_hw_stop(adapter))
		netdev_err(adapter->netdev, "%s: hw_stop also failed during error cleanup\n", __func__);
err_hw_init_open:
	al_eth_function_reset(adapter);

	return rc;
}

#ifdef CONFIG_RFS_ACCEL
static int
al_eth_flow_steer(struct net_device *netdev, const struct sk_buff *skb,
	       u16 rxq_index, u32 flow_id)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	int rc = 0;

	if ((skb->protocol != htons(ETH_P_IP)) && (skb->protocol != htons(ETH_P_IPV6)))
		return -EPROTONOSUPPORT;

	if (skb->protocol == htons(ETH_P_IP)) {
		if (ip_is_fragment(ip_hdr(skb)))
			return -EPROTONOSUPPORT;
		if ((ip_hdr(skb)->protocol != IPPROTO_TCP) && (ip_hdr(skb)->protocol != IPPROTO_UDP))
			return -EPROTONOSUPPORT;
	}

	if (skb->protocol == htons(ETH_P_IPV6)) {
		/* ipv6 with extension not supported yet */
		if ((ipv6_hdr(skb)->nexthdr != IPPROTO_TCP) && (ipv6_hdr(skb)->nexthdr != IPPROTO_UDP))
			return -EPROTONOSUPPORT;
	}
	rc = flow_id & (AL_ETH_RX_THASH_TABLE_SIZE - 1);

	adapter->rss_ind_tbl[rc] = rxq_index;
	/* `rc` doubles as this function's eventual return value (the filter
	 * id) below - don't clobber it with the HAL call's own status. */
	if (al_eth_thash_table_set(&adapter->hal_adapter, rc, adapter->udma_num, rxq_index))
		netdev_err(adapter->netdev, "%s: failed to set rss table entry %d\n", __func__, rc);
	if (skb->protocol == htons(ETH_P_IP)) {
		int nhoff = skb_network_offset(skb);
		const struct iphdr *ip = (const struct iphdr *)(skb->data + nhoff);
		const __be16 *ports = (const __be16 *)(skb->data + nhoff + 4 * ip->ihl);

		netdev_info(adapter->netdev, "steering %s %pI4:%u:%pI4:%u to queue %u [flow %u filter %d]\n",
		   (ip->protocol == IPPROTO_TCP) ? "TCP" : "UDP",
		   &ip->saddr, ntohs(ports[0]), &ip->daddr, ntohs(ports[1]),
		   rxq_index, flow_id, rc);
	} else {
		struct ipv6hdr *ip6h = ipv6_hdr(skb);
		const __be16 *ports = (const __be16 *)skb_transport_header(skb);

		netdev_info(adapter->netdev, "steering %s %pI6c:%u:%pI6c:%u to queue %u [flow %u filter %d]\n",
		   (ipv6_hdr(skb)->nexthdr == IPPROTO_TCP) ? "TCP" : "UDP",
		   &ip6h->saddr, ntohs(ports[0]), &ip6h->daddr, ntohs(ports[1]),
		   rxq_index, flow_id, rc);

	}

	return rc;
}
#endif


static int al_set_features(struct net_device *dev,
		    netdev_features_t features) {
	struct al_eth_adapter *adapter = netdev_priv(dev);

	/* MAC/PCS loopback, for NIC-only throughput tests with no link partner. */
	if ((dev->features ^ features) & NETIF_F_LOOPBACK) {
		int rc;

		al_eth_pcs_lock(adapter);
		rc = al_eth_mac_loopback_config(&adapter->hal_adapter,
						!!(features & NETIF_F_LOOPBACK));
		al_eth_pcs_unlock(adapter);
		return rc;
	}
	return 0;
}

/************************ Link management ************************/

static void al_eth_lm_led_config_init_single(unsigned int gpio, const char *name)
{
	int err;

	if (!gpio)
		return;

	err = gpio_request_one(gpio, GPIOF_OUT_INIT_LOW, name);
	if (err)
		pr_err("[%s] LED %s (%u): unable to request GPIO\n", __func__, name, gpio);
}

static void al_eth_lm_led_config_init(struct al_eth_adapter *adapter)
{
	al_eth_lm_led_config_init_single(
		adapter->gpio_spd_1g_10g, "1g/10g");
	al_eth_lm_led_config_init_single(
		adapter->gpio_spd_25g, "25g");
}

static void al_eth_lm_led_config_terminate(struct al_eth_adapter *adapter)
{
	if (adapter->gpio_spd_1g_10g)
		gpio_free(adapter->gpio_spd_1g_10g);
	if (adapter->gpio_spd_25g)
		gpio_free(adapter->gpio_spd_25g);
}

static void al_eth_lm_led_config_single(unsigned int gpio, unsigned int val, const char *name)
{
	if (gpio) {
		gpio_set_value(gpio, val);
		pr_debug("[%s] LED %s (%u) set to %u\n", __func__, name, gpio, val);
	}
}

/*
 * Board speed-indicator LEDs (gpio_spd_1g_10g/gpio_spd_25g board params).
 * Called directly from al_eth_phylink.c's mac_link_up/mac_link_down - the
 * SFP+ port no longer runs the vendor LM, whose led_config callback this
 * used to be wired through.
 */
void al_eth_link_leds_set(struct al_eth_adapter *adapter, int speed)
{
	al_eth_lm_led_config_single(adapter->gpio_spd_1g_10g,
				    (speed == SPEED_1000) || (speed == SPEED_10000),
				    "1g/10g");
	al_eth_lm_led_config_single(adapter->gpio_spd_25g,
				    speed == SPEED_25000, "25g");
}

static void al_eth_serdes_mode_set(struct al_eth_adapter *adapter)
{
	phy_interface_t mode = (adapter->mac_mode == AL_ETH_MAC_MODE_SGMII) ?
			       PHY_INTERFACE_MODE_SGMII :
			       PHY_INTERFACE_MODE_10GBASER;
	int rc;

	rc = adapter->serdes_phy ?
	     phy_set_mode_ext(adapter->serdes_phy, PHY_MODE_ETHERNET, mode) :
	     -ENODEV;
	if (rc)
		netdev_err(adapter->netdev,
			   "%s: serdes grp %u mode %d failed (%d)\n",
			   __func__, adapter->serdes_grp, mode, rc);

	al_udelay(1000);
}

/*
 * Take the SerDes lane from DT (phys = <&serdes GRP LANE>, #409). Idempotent.
 * -ENODEV (no phys, e.g. the RGMII port) is silent; -EPROBE_DEFER means the
 * al_serdes_phy provider has not bound yet.
 */
static int al_eth_serdes_init(struct al_eth_adapter *adapter)
{
	struct device_node *np = al_eth_mac_of_node(adapter->pdev);
	struct phy *phy;

	if (adapter->serdes_init)
		return 0;

	if (!np || !of_property_present(np, "phys"))
		return -ENODEV;

	phy = devm_of_phy_get(&adapter->pdev->dev, np, "serdes");
	if (IS_ERR(phy)) {
		if (PTR_ERR(phy) != -EPROBE_DEFER)
			netdev_err(adapter->netdev, "serdes phy get failed (%pe)\n", phy);
		return PTR_ERR(phy);
	}

	adapter->serdes_obj = al_serdes_phy_obj(phy);
	if (!adapter->serdes_obj) {
		netdev_err(adapter->netdev, "serdes_obj get failed!\n");
		return -EIO;
	}
	adapter->serdes_phy = phy;

	if (al_serdes_phy_group(phy) != adapter->serdes_grp ||
	    al_serdes_phy_lane(phy) != adapter->serdes_lane)
		netdev_warn(adapter->netdev,
			    "DT phys grp %u lane %u != board params grp %u lane %u; using DT\n",
			    al_serdes_phy_group(phy), al_serdes_phy_lane(phy),
			    adapter->serdes_grp, adapter->serdes_lane);
	adapter->serdes_grp = al_serdes_phy_group(phy);
	adapter->serdes_lane = al_serdes_phy_lane(phy);

	if (phy_init(phy))
		netdev_warn(adapter->netdev, "serdes phy_init failed\n");

	adapter->serdes_init = true;

	return 0;
}

static void al_eth_down(struct al_eth_adapter *adapter)
{
	netdev_info(adapter->netdev, "%s\n", __func__);

	adapter->up = false;
	adapter->last_link = false;

	/* shutdown, not delete: the callback re-arms itself */
	timer_shutdown_sync(&adapter->rx_watchdog);
	netif_carrier_off(adapter->netdev);
	al_eth_disable_int_sync(adapter);
	al_eth_napi_disable_all(adapter);
	netif_tx_disable(adapter->netdev);
	al_eth_free_irq(adapter);
	if (al_eth_hw_stop(adapter))
		netdev_err(adapter->netdev, "%s: hw_stop failed\n", __func__);
	al_eth_del_napi(adapter);

	al_eth_free_all_tx_bufs(adapter);
	al_eth_free_all_rx_bufs(adapter);
	al_eth_free_all_tx_resources(adapter);
	al_eth_free_all_rx_resources(adapter);
}

/*
 * Minimal al_eth_lm_context init for the 10G SFP+ phylink port: fills only
 * what al_eth_serdes_static_tx_params_set()/_rx_params_set() (called from
 * al_eth_phylink.c's pcs_config) read - serdes_obj/lane/mode and the static
 * tables. sfp.c and phylink own SFP presence, EEPROM and carrier.
 * docs: debris/code/al_eth-phylink-wip/eth-10g-phylink.md
 */
static void al_eth_lm_static_init(struct al_eth_adapter *adapter)
{
	struct al_eth_lm_init_params	params = {0};
	struct device_node		*np;

	params.adapter = &adapter->hal_adapter;
	params.serdes_obj = adapter->serdes_obj;
	params.lane = adapter->serdes_lane;
	params.static_values = !adapter->dont_override_serdes;

	al_eth_lm_init(&adapter->lm_context, &params);
	al_eth_lm_debug_mode_set(&adapter->lm_context, debug > 0);

	np = al_eth_mac_of_node(adapter->pdev);
	al_eth_lm_tx_dt_parse(&adapter->lm_context, np);
	of_node_put(np);
	al_eth_lm_tx_report(&adapter->lm_context, &adapter->pdev->dev);
}

/**
 * al_eth_open - Called when a network interface is made active
 * @netdev: network interface device structure
 *
 * Returns 0 on success, negative value on failure
 *
 * The open entry point is called when a network interface is made
 * active by the system (IFF_UP).  At this point all resources needed
 * for transmit and receive operations are allocated, the interrupt
 * handler is registered with the OS, the watchdog timer is started,
 * and the stack is notified that the interface is ready.
 **/
static int al_eth_open(struct net_device *netdev)
{
	struct al_eth_adapter		*adapter = netdev_priv(netdev);
	int				rc;

	netdev_dbg(adapter->netdev, "%s\n", __func__);
	netif_carrier_off(netdev);

	/* Notify the stack of the actual queue counts. */
	rc = netif_set_real_num_tx_queues(netdev, adapter->num_tx_queues);
	if (rc)
		return rc;

	rc = netif_set_real_num_rx_queues(netdev, adapter->num_rx_queues);
	if (rc)
		return rc;

	al_eth_serdes_init(adapter);

	adapter->last_establish_failed = false;

	if (adapter->phy_exist == false) {
		/* mac_mode is fixed at probe time (board params, or forced to
		 * 10GbE_Serial for the phylink port) - no runtime mode switch
		 * to wait for, so datapath bring-up is synchronous here for
		 * both the phylink port and the no-LM case. */
		rc = al_eth_up(adapter);
		if (rc)
			return rc;

		if (adapter->plink) {
			al_eth_lm_led_config_init(adapter);
			al_eth_phylink_start(adapter);
		}
	} else {
		rc = al_eth_up(adapter);
		if (rc)
			return rc;

		rc = al_eth_mdiobus_setup(adapter);
		if (rc) {
			netdev_err(netdev, "failed at mdiobus setup! (rc %d)\n", rc);
			al_eth_down(adapter);
			return rc;
		}
	}

	if (adapter->mdio_bus) {
		rc = al_eth_phy_init(adapter);
		return rc;
	}

	u64_stats_update_begin(&adapter->syncp);
	adapter->dev_stats.interface_up++;
	u64_stats_update_end(&adapter->syncp);

	/* phylink owns carrier + polling (1s, phylink_pcs.poll) for its
	 * port; every other ALPINE_INTEGRATED port had no link task once
	 * the vendor group-LM was retired, so carrier is just declared up. */
	if (!adapter->plink)
		netif_carrier_on(adapter->netdev);

	return rc;
}

/**
 * al_eth_close - Disables a network interface
 * @netdev: network interface device structure
 *
 * Returns 0, this is not allowed to fail
 *
 * The close entry point is called when an interface is de-activated
 * by the OS.  The hardware is still under the drivers control, but
 * needs to be disabled.  A global MAC reset is issued to stop the
 * hardware, and all transmit and receive resources are freed.
 */
static int al_eth_close(struct net_device *netdev)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);

	netdev_dbg(adapter->netdev, "%s\n", __func__);

	/* Must be set BEFORE the cancel_work_sync() it releases (#171). */
	adapter->flags |= AL_ETH_FLAG_CLOSE_ONGOING;

	cancel_work_sync(&adapter->reset_task);

	if (adapter->plink)
		al_eth_phylink_stop(adapter);

	/** Stop PHY & MDIO BUS */
	if (adapter->phydev) {
		phy_stop(adapter->phydev);
		phy_disconnect(adapter->phydev);
		al_eth_mdiobus_teardown(adapter);
	}

	if (adapter->up)
		al_eth_down(adapter);

	u64_stats_update_begin(&adapter->syncp);
	adapter->dev_stats.interface_down++;
	u64_stats_update_end(&adapter->syncp);

	if (adapter->plink)
		al_eth_lm_led_config_terminate(adapter);

	adapter->flags &= ~AL_ETH_FLAG_CLOSE_ONGOING;

	return 0;
}

static int
al_eth_get_link_ksettings(struct net_device *netdev,
			  struct ethtool_link_ksettings *cmd)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	struct al_eth_board_params params;
	int rc;

	if (adapter->plink)
		return al_eth_phylink_ksettings_get(adapter, cmd);

	if (adapter->phydev)
		return phy_ethtool_get_link_ksettings(netdev, cmd);

	rc = al_eth_board_params_get(adapter->mac_base, &params);
	if (rc) {
		netdev_err(adapter->netdev, "Board info not available\n");
		return rc;
	}

	/* If we are in 25g_10g_autodetect, need to check the speed on the fly */
	if (params.media_type == AL_ETH_BOARD_MEDIA_TYPE_25G_10G_AUTO) {
		rc = al_eth_get_serdes_25g_speed(adapter, &adapter->link_config.active_speed);
		if (rc) {
			netdev_err(adapter->netdev, "Invalid speed read from 25G serdes\n");
			return rc;
		}
	}

	cmd->base.speed = adapter->link_config.active_speed;
	cmd->base.duplex = adapter->link_config.active_duplex;
	cmd->base.autoneg = adapter->link_config.autoneg;

	return 0;
}

static int
al_eth_set_link_ksettings(struct net_device *netdev,
			  const struct ethtool_link_ksettings *cmd)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	int rc = 0;
	if (adapter->plink)
		return al_eth_phylink_ksettings_set(adapter, cmd);
	if (adapter->phydev)
		return phy_ethtool_set_link_ksettings(netdev, cmd);

	/* in case no phy exist set only mac parameters */
	adapter->link_config.active_speed = cmd->base.speed;
	adapter->link_config.active_duplex = cmd->base.duplex;
	adapter->link_config.autoneg = cmd->base.autoneg;

	if (adapter->up)
		dev_warn(&adapter->pdev->dev,
			 "%s this action will take place in the next activation (up)\n",
			 __func__);

	return rc;
}

static int al_eth_ethtool_set_coalesce(
			struct net_device *net_dev,
			struct ethtool_coalesce *coalesce,
			struct kernel_ethtool_coalesce *kernel_coal,
			struct netlink_ext_ack *extack)
{
	struct al_eth_adapter *adapter = netdev_priv(net_dev);
	unsigned int tx_usecs = adapter->tx_usecs;
	unsigned int rx_usecs = adapter->rx_usecs;
	uint sb_clk_freq = AL_ETH_REF_CLK_FREQ_TO_HZ(adapter->ref_clk_freq) / 1000;

	/* allow setting coalescing parameters only if adaptive coalescing  isn't enabled*/
	if (adapter->adaptive_intr_rate)
		return -EINVAL;

	if (coalesce->use_adaptive_tx_coalesce)
		return -EINVAL;

	if (coalesce->rx_coalesce_usecs != rx_usecs)
		rx_usecs = coalesce->rx_coalesce_usecs;
	else
		rx_usecs = coalesce->rx_coalesce_usecs_irq;

	if (coalesce->tx_coalesce_usecs != tx_usecs)
		tx_usecs = coalesce->tx_coalesce_usecs;
	else
		tx_usecs = coalesce->tx_coalesce_usecs_irq;

	if (tx_usecs > (uint)(255 * AL_ETH_INTR_MODERATION_RESOLUTION_NSECS(sb_clk_freq) / 1000))
		return -EINVAL;
	if (rx_usecs > (uint)(255 * AL_ETH_INTR_MODERATION_RESOLUTION_NSECS(sb_clk_freq) / 1000))
		return -EINVAL;

	al_eth_set_coalesce(adapter, tx_usecs, rx_usecs);

	return 0;
}

static int al_eth_nway_reset(struct net_device *netdev)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);

	if (adapter->plink)
		return al_eth_phylink_nway_reset(adapter);
	if (!adapter->phydev)
		return -ENODEV;

	return phy_start_aneg(adapter->phydev);
}

static u32 al_eth_get_msglevel(struct net_device *netdev)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	return adapter->msg_enable;
}

static void al_eth_set_msglevel(struct net_device *netdev, u32 value)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	adapter->msg_enable = value;
}

/* Driver-side drops, summed over the rings (not in the MAC counters). */
static void al_eth_ring_drops(struct al_eth_adapter *adapter, u64 *rx_dropped,
			      u64 *tx_dropped)
{
	unsigned int start;
	int i;

	*rx_dropped = 0;
	*tx_dropped = 0;

	for (i = 0; i < adapter->num_rx_queues; i++) {
		struct al_eth_ring *ring = &adapter->rx_ring[i];
		u64 n;

		do {
			start = u64_stats_fetch_begin(&ring->syncp);
			n = ring->rx_stats.dropped + ring->rx_stats.skb_alloc_fail;
		} while (u64_stats_fetch_retry(&ring->syncp, start));
		*rx_dropped += n;
	}

	for (i = 0; i < adapter->num_tx_queues; i++) {
		struct al_eth_ring *ring = &adapter->tx_ring[i];
		u64 n;

		do {
			start = u64_stats_fetch_begin(&ring->syncp);
			n = ring->tx_stats.dropped;
		} while (u64_stats_fetch_retry(&ring->syncp, start));
		*tx_dropped += n;
	}
}

static void al_eth_get_stats64(struct net_device *netdev,
			       struct rtnl_link_stats64 *stats)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	struct al_eth_mac_stats *mac_stats = &adapter->mac_stats;
	int rc;

	if (!adapter->up)
		return;

	al_eth_ring_drops(adapter, &stats->rx_dropped, &stats->tx_dropped);

	/* .ndo_get_stats64 is void per the kernel's own net_device_ops
	 * contract - can't propagate a failure upward, only log it. Rate
	 * limited since this can be polled frequently (ethtool/ip -s link). */
	rc = al_eth_mac_stats_get(&adapter->hal_adapter, mac_stats);
	if (rc)
		net_err_ratelimited("%s: failed to read mac stats (rc %d)\n",
				     adapter->netdev->name, rc);

	stats->rx_packets = mac_stats->aFramesReceivedOK; /* including pause frames */
	stats->tx_packets = mac_stats->aFramesTransmittedOK; /* including pause frames */
	stats->rx_bytes = mac_stats->aOctetsReceivedOK;
	stats->tx_bytes = mac_stats->aOctetsTransmittedOK;
	stats->multicast = mac_stats->ifInMulticastPkts;
	stats->collisions = 0;

	stats->rx_length_errors = (mac_stats->etherStatsUndersizePkts + /* good but short */
				   mac_stats->etherStatsFragments + /* short and bad*/
				   mac_stats->etherStatsJabbers + /* with crc errors */
				   mac_stats->etherStatsOversizePkts);
	stats->rx_crc_errors = mac_stats->aFrameCheckSequenceErrors;
	stats->rx_frame_errors = mac_stats->aAlignmentErrors;
	stats->rx_fifo_errors = mac_stats->etherStatsDropEvents;
	stats->rx_missed_errors = 0;
	stats->tx_window_errors = 0;

	stats->rx_errors = mac_stats->ifInErrors;
	stats->tx_errors = mac_stats->ifOutErrors;
}

static void
al_eth_get_drvinfo(struct net_device *dev, struct ethtool_drvinfo *info)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);

	strscpy(info->driver, DRV_MODULE_NAME, sizeof(info->driver));
	strscpy(info->version, DRV_MODULE_VERSION, sizeof(info->version));
	strscpy(info->bus_info, pci_name(adapter->pdev), sizeof(info->bus_info));
}

static void
al_eth_get_ringparam(struct net_device *netdev, struct ethtool_ringparam *ring,
		     struct kernel_ethtool_ringparam *kernel_ring,
		     struct netlink_ext_ack *extack)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	struct al_eth_ring *tx_ring = &adapter->tx_ring[0];
	struct al_eth_ring *rx_ring = &adapter->rx_ring[0];

	ring->rx_max_pending = AL_ETH_DEFAULT_RX_DESCS;
	ring->tx_max_pending = AL_ETH_DEFAULT_TX_SW_DESCS;
	ring->rx_pending = rx_ring->sw_count;
	ring->tx_pending = tx_ring->sw_count;
}

/* ethtool -d is NOT implemented, deliberately.
 *
 * A blind readl() sweep of mac_base HARD-RESETS the box - reproduced twice on
 * both ports, no oops, no console output: an unrecoverable SError. The windows
 * span mode-dependent sub-blocks (1G RGMII vs 10G KR) that are unclocked or
 * absent depending on configuration, and reading an unclocked block aborts the
 * SoC. Any future attempt must enumerate only the blocks live for the current
 * media type, and must still exclude stat@0xc00/stat_lane@0xd00 (clear-on-read
 * - dumping them would zero what ethtool -S reports). #176.
 */

static void
al_eth_get_pauseparam(struct net_device *netdev,
			 struct ethtool_pauseparam *pause)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	struct al_eth_link_config *link_config = &adapter->link_config;

	pause->autoneg = ((link_config->flow_ctrl_active &
					AL_ETH_FLOW_CTRL_AUTONEG) != 0);
	pause->rx_pause = ((link_config->flow_ctrl_active &
					AL_ETH_FLOW_CTRL_RX_PAUSE) != 0);
	pause->tx_pause = ((link_config->flow_ctrl_active &
					AL_ETH_FLOW_CTRL_TX_PAUSE) != 0);
}

static int
al_eth_set_pauseparam(struct net_device *netdev,
			 struct ethtool_pauseparam *pause)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	struct al_eth_link_config *link_config = &adapter->link_config;
	uint32_t newadv;

	/* auto negotiation and receive pause are currently not supported */
	if (pause->autoneg == AUTONEG_ENABLE)
		return -EINVAL;

	link_config->flow_ctrl_supported = 0;

	if (pause->rx_pause)
		link_config->flow_ctrl_supported |= AL_ETH_FLOW_CTRL_RX_PAUSE;

	if (pause->tx_pause)
		link_config->flow_ctrl_supported |= AL_ETH_FLOW_CTRL_TX_PAUSE;

	if (pause->tx_pause & pause->rx_pause)
		newadv = ADVERTISED_Pause;
	else if (pause->rx_pause)
		newadv = ADVERTISED_Pause | ADVERTISED_Asym_Pause;
	else if (pause->tx_pause)
		newadv = ADVERTISED_Asym_Pause;
	else
		newadv = 0;

	if (pause->autoneg) {
		struct phy_device *phydev;
		__ETHTOOL_DECLARE_LINK_MODE_MASK(old_adv);
		__ETHTOOL_DECLARE_LINK_MODE_MASK(new_adv);

		phydev = mdiobus_get_phy(adapter->mdio_bus, adapter->phy_addr);
		link_config->flow_ctrl_supported |= AL_ETH_FLOW_CTRL_AUTONEG;

		linkmode_zero(old_adv);
		linkmode_zero(new_adv);

		/* capture old pause advertising */
		if (linkmode_test_bit(ETHTOOL_LINK_MODE_Pause_BIT, phydev->advertising))
			linkmode_set_bit(ETHTOOL_LINK_MODE_Pause_BIT, old_adv);
		if (linkmode_test_bit(ETHTOOL_LINK_MODE_Asym_Pause_BIT, phydev->advertising))
			linkmode_set_bit(ETHTOOL_LINK_MODE_Asym_Pause_BIT, old_adv);

		/* set new pause advertising */
		if (newadv & ADVERTISED_Pause)
			linkmode_set_bit(ETHTOOL_LINK_MODE_Pause_BIT, new_adv);
		if (newadv & ADVERTISED_Asym_Pause)
			linkmode_set_bit(ETHTOOL_LINK_MODE_Asym_Pause_BIT, new_adv);

		if (!linkmode_equal(old_adv, new_adv)) {
			linkmode_clear_bit(ETHTOOL_LINK_MODE_Pause_BIT, phydev->advertising);
			linkmode_clear_bit(ETHTOOL_LINK_MODE_Asym_Pause_BIT, phydev->advertising);
			if (newadv & ADVERTISED_Pause)
				linkmode_set_bit(ETHTOOL_LINK_MODE_Pause_BIT, phydev->advertising);
			if (newadv & ADVERTISED_Asym_Pause)
				linkmode_set_bit(ETHTOOL_LINK_MODE_Asym_Pause_BIT, phydev->advertising);

			if (phydev->autoneg)
				return phy_start_aneg(phydev);
		}
	} else {
		int cfg_rc;

		link_config->flow_ctrl_active = link_config->flow_ctrl_supported;
		cfg_rc = al_eth_flow_ctrl_config(adapter);
		if (cfg_rc)
			netdev_err(adapter->netdev, "%s: failed to configure flow control (rc %d)\n",
				   __func__, cfg_rc);
	}
	return 0;
}

static int
al_eth_get_rxnfc(struct net_device *netdev, struct ethtool_rxnfc *info,
		 u32 *rules __always_unused)
{
	/*struct al_eth_adapter *adapter = netdev_priv(netdev);*/

	switch (info->cmd) {
	case ETHTOOL_GRXRINGS:
		info->data = AL_ETH_NUM_QUEUES;
		return 0;
/*	case ETHTOOL_GRXFH:
		return bnx2x_get_rss_flags(bp, info);
*/
	default:
		/* debug, not error: ethtool probes several commands and takes
		 * -EOPNOTSUPP as "not supported", so netdev_err made routine
		 * probing look like a fault in dmesg. */
		netdev_dbg(netdev, "get_rxnfc: cmd 0x%x not supported\n",
			   info->cmd);
		return -EOPNOTSUPP;
	}
}

static u32 al_eth_get_rxfh_indir_size(struct net_device *netdev)
{
	return AL_ETH_RX_RSS_TABLE_SIZE;
}

static u32 al_eth_get_rxfh_key_size(struct net_device *netdev)
{
	return AL_ETH_RX_HASH_KEY_NUM * sizeof(u32);
}

/* The key is held as host-order words but programmed through htonl(), so the
 * byte order the hardware hashes with - and the one ethtool must show - is
 * big-endian. */
static void al_eth_rxfh_key_to_bytes(const struct al_eth_adapter *adapter,
				     u8 *key)
{
	int i;

	for (i = 0; i < AL_ETH_RX_HASH_KEY_NUM; i++)
		put_unaligned_be32(adapter->toeplitz_hash_key[i],
				   key + i * sizeof(u32));
}

static int al_eth_get_rxfh(struct net_device *netdev,
			   struct ethtool_rxfh_param *rxfh)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	int i;

	rxfh->hfunc = ETH_RSS_HASH_TOP;

	if (rxfh->indir) {
		for (i = 0; i < AL_ETH_RX_RSS_TABLE_SIZE; i++)
			rxfh->indir[i] = adapter->rss_ind_tbl[i];
	}

	if (rxfh->key)
		al_eth_rxfh_key_to_bytes(adapter, rxfh->key);

	return 0;
}

static int al_eth_set_rxfh(struct net_device *netdev,
			   struct ethtool_rxfh_param *rxfh,
			   struct netlink_ext_ack *extack)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	size_t i;

	/* Toeplitz is the only function this hardware implements. */
	if (rxfh->hfunc != ETH_RSS_HASH_NO_CHANGE &&
	    rxfh->hfunc != ETH_RSS_HASH_TOP) {
		NL_SET_ERR_MSG_MOD(extack, "only Toeplitz hashing is supported");
		return -EOPNOTSUPP;
	}

	if (rxfh->key) {
		for (i = 0; i < AL_ETH_RX_HASH_KEY_NUM; i++) {
			u32 word = get_unaligned_be32(rxfh->key + i * sizeof(u32));
			int rc = al_eth_hash_key_set(&adapter->hal_adapter, i,
						     htonl(word));

			if (rc) {
				netdev_err(netdev, "%s: failed to set hash key word %zu (rc %d)\n",
					   __func__, i, rc);
				return rc;
			}
			adapter->toeplitz_hash_key[i] = word;
		}
	}

	if (!rxfh->indir)
		return 0;

	/* Reject entries pointing past the currently-active RX queue count -
	 * otherwise RSS would steer live traffic into a ring al_eth_down()
	 * has already idled and freed (same class of bug as finding #2,
	 * al_eth_set_channels() below). */
	for (i = 0; i < AL_ETH_RX_RSS_TABLE_SIZE; i++)
		if (rxfh->indir[i] >= adapter->num_rx_queues)
			return -EINVAL;

	for (i = 0; i < AL_ETH_RX_RSS_TABLE_SIZE; i++) {
		adapter->rss_ind_tbl[i] = rxfh->indir[i];
		if (al_eth_thash_table_set(&adapter->hal_adapter, i, adapter->udma_num, rxfh->indir[i]))
			netdev_err(adapter->netdev, "%s: failed to set rss table entry %zu\n",
				   __func__, i);
	}

	return 0;
}

static void al_eth_get_channels(struct net_device *netdev,
				struct ethtool_channels *channels)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);

	channels->max_rx = AL_ETH_NUM_QUEUES;
	channels->max_tx = AL_ETH_NUM_QUEUES;
	channels->max_other = 0;
	channels->max_combined = 0;
	channels->rx_count = adapter->num_rx_queues;
	channels->tx_count = adapter->num_tx_queues;
	channels->other_count = 0;
	channels->combined_count = 0;
}

/* tx_ring/rx_ring/al_napi are all statically sized to AL_ETH_NUM_QUEUES
 * (al_eth.h) and every setup/teardown loop already iterates
 * adapter->num_{tx,rx}_queues rather than the compile-time max, so changing
 * the count is just "use fewer of the pre-allocated slots" - no dynamic
 * (re)allocation needed.
 *
 * Goes through the real al_eth_close()/al_eth_open() (ndo_stop/ndo_open),
 * not the lower-level al_eth_down()/al_eth_up() al_eth_reset_task() uses -
 * a legacy-PHY port (CONFIG_PHYLIB, adapter->phydev, e.g. the 1G RGMII
 * port) only gets its MDIO bus/PHY torn down and rebuilt inside
 * close()/open(), not down()/up(). Confirmed live: down()+up() alone left
 * enp0s1 at NO-CARRIER indefinitely after a queue-count change; the
 * phylink-based 10G port tolerated it, the MDIO-PHY port did not.
 *
 * No rtnl_lock() here since ethtool ops already run under RTNL. */
static int al_eth_set_channels(struct net_device *netdev,
			       struct ethtool_channels *channels)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	unsigned int tx = channels->tx_count;
	unsigned int rx = channels->rx_count;
	bool was_running = netif_running(netdev);
	int rc;

	if (channels->other_count || channels->combined_count)
		return -EINVAL;
	if (!tx || !rx || tx > AL_ETH_NUM_QUEUES || rx > AL_ETH_NUM_QUEUES)
		return -EINVAL;

	if (was_running)
		al_eth_close(netdev);

	adapter->num_tx_queues = tx;
	adapter->num_rx_queues = rx;

	/* rss_ind_tbl[] is populated once at probe against AL_ETH_NUM_QUEUES
	 * (al_eth_main.c ~5469) and al_eth_up() -> al_eth_restore_ethtool_
	 * params() unconditionally reprograms all 256 hardware entries from
	 * it - without this, shrinking rx here would leave RSS steering live
	 * traffic into a ring that's about to be idled/freed below. */
	{
		u32 i;

		for (i = 0; i < AL_ETH_RX_RSS_TABLE_SIZE; i++)
			adapter->rss_ind_tbl[i] = ethtool_rxfh_indir_default(i, rx);
	}

	rc = netif_set_real_num_tx_queues(netdev, tx);
	if (rc)
		return rc;
	rc = netif_set_real_num_rx_queues(netdev, rx);
	if (rc)
		return rc;

	if (was_running)
		return al_eth_open(netdev);

	return 0;
}

/* Chip-erratum workaround for a specific third-party PHY, unrelated to the
 * Alpine SoC's own serdes/phylink code - grouped here with the other
 * PHY-level ethtool ops rather than near al_eth_open()'s one call site. */
static int al_eth_aq_phy_fixup(struct phy_device *phydev)
{
	int temp = 0;

	temp = phy_read_mmd(phydev, 7, 0x20);
	temp &= ~(1 << 12);

	phy_write_mmd(phydev, 7, 0x20, temp);

	temp = phy_read_mmd(phydev, 7, 0xc400);
	temp |= ((1 << 15) | (1 << 11) | (1 << 10));
	phy_write_mmd(phydev, 7, 0xc400, temp);

	temp = phy_read_mmd(phydev, 7, 0);
	temp |= (1 << 9);
	temp &= ~(1 << 15);

	phy_write_mmd(phydev, 7, 0, temp);

	return 0;
}

static int al_eth_get_eee(struct net_device *netdev,
			  struct ethtool_keee *edata)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	struct al_eth_eee_params params;
	int rc;

	if (!adapter->phy_exist)
		return -EOPNOTSUPP;

	rc = al_eth_eee_get(&adapter->hal_adapter, &params);
	if (rc) {
		netdev_err(adapter->netdev, "%s: failed to get EEE params (rc %d)\n", __func__, rc);
		return rc;
	}

	edata->eee_enabled = params.enable;
	edata->tx_lpi_timer = params.tx_eee_timer;

	return phy_ethtool_get_eee(adapter->phydev, edata);
}

static int al_eth_set_eee(struct net_device *netdev,
			  struct ethtool_keee *edata)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	struct al_eth_eee_params params;
	struct phy_device *phydev;
	int rc;

	if (!adapter->phy_exist)
		return -EOPNOTSUPP;

	phydev = mdiobus_get_phy(adapter->mdio_bus, adapter->phy_addr);

	phy_init_eee(phydev, 1);

	params.enable = edata->eee_enabled;
	params.tx_eee_timer = edata->tx_lpi_timer;
	params.min_interval = 10;

	rc = al_eth_eee_config(&adapter->hal_adapter, &params);
	if (rc) {
		netdev_err(adapter->netdev, "%s: failed to configure EEE (rc %d)\n", __func__, rc);
		return rc;
	}

	return phy_ethtool_set_eee(phydev, edata);
}

static void al_eth_get_wol(struct net_device *netdev,
			   struct ethtool_wolinfo *wol)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	struct phy_device *phydev;

	wol->wolopts = adapter->wol;

	if ((adapter) && (adapter->phy_exist) && (adapter->mdio_bus)) {
		phydev = mdiobus_get_phy(adapter->mdio_bus, adapter->phy_addr);
		if (phydev) {
			phy_ethtool_get_wol(phydev, wol);
			wol->supported |= WAKE_PHY;
			return;
		}
	}

	wol->supported |= WAKE_UCAST | WAKE_MCAST | WAKE_BCAST;
}

static int al_eth_set_wol(struct net_device *netdev, struct ethtool_wolinfo *wol)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	struct phy_device *phydev;

	if (wol->wolopts & (WAKE_ARP | WAKE_MAGICSECURE))
		return -EOPNOTSUPP;

	adapter->wol = wol->wolopts;

	if ((adapter) && (adapter->phy_exist) && (adapter->mdio_bus)) {
		phydev = mdiobus_get_phy(adapter->mdio_bus, adapter->phy_addr);
		if (phydev)
			return phy_ethtool_set_wol(phydev, wol);
	}

	device_set_wakeup_enable(&adapter->pdev->dev, adapter->wol);

	return 0;
}


/****************** ETHTOOL_STATS BEGIN ******************/

struct al_eth_ethtool_stats {
	char name[ETH_GSTRING_LEN];
	int stat_offset;
};

#define AL_ETH_ETHTOOL_STAT_ENTRY(stat, stat_type) { \
	.name = #stat, \
	.stat_offset = offsetof(struct al_eth_stats_##stat_type, stat) \
}

#define AL_ETH_ETHTOOL_STAT_RX_ENTRY(stat) \
	AL_ETH_ETHTOOL_STAT_ENTRY(stat, rx)

#define AL_ETH_ETHTOOL_STAT_TX_ENTRY(stat) \
	AL_ETH_ETHTOOL_STAT_ENTRY(stat, tx)

#define AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(stat) \
	AL_ETH_ETHTOOL_STAT_ENTRY(stat, dev)

static const struct al_eth_ethtool_stats al_eth_ethtool_stats_global_strings[] = {
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(tx_timeout),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(interface_up),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(interface_down),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_m2s_errors),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_s2m_errors),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_hints),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_resets),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(pcs_errored_blocks),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(pcs_ber_events),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_faf_in_rx_short),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_faf_in_rx_long),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_faf_out_rx_short),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_faf_out_rx_long),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_faf_out_drop),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rxf_in_fifo_err),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_lbf_in_fifo_err),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rxf_out_drop_1_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rxf_out_drop_2_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rfw_in_vlan_drop),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rfw_in_parse_drop),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rfw_in_mac_drop),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rfw_in_mac_ndet_drop),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rfw_in_ctrl_drop),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rfw_in_prot_i_drop),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_faf_in_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_faf_out_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rxf_in_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_lbf_in_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rxf_out_rx_1_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rxf_out_rx_2_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rpe_1_in_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rpe_1_out_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rpe_2_in_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rpe_2_out_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rpe_3_in_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rpe_3_out_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_tpe_in_tx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_tpe_out_tx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_tpm_tx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_tfw_in_tx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_tfw_out_tx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rfw_in_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rfw_in_mc),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rfw_in_bc),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rfw_in_vlan_exist),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_rfw_in_vlan_nexist),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ec_eee_in),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_rfw_out_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_rfw_out_drop),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_msw_in_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_msw_drop_q_full),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_msw_drop_sop),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_msw_drop_eop),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_msw_wr_eop),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_msw_out_rx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_tso_no_tso_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_tso_tso_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_tso_seg_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_tso_pad_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_tpm_tx_spoof),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_tmi_in_tx_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_tmi_out_to_mac),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(ecu_tmi_out_to_rx),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(fec_corrected),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(fec_uncorrectable),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_tx_pkts),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_tx_bytes),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_tx_prefed_desc),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_tx_comp_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_tx_comp_desc),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_tx_ack_pkts),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_rx_pkts),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_rx_bytes),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_rx_prefed_desc),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_rx_comp_pkt),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_rx_comp_desc),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_rx_ack_pkts),
	AL_ETH_ETHTOOL_STAT_GLOBAL_ENTRY(udma_rx_drop_pkt),
};

static const struct al_eth_ethtool_stats al_eth_ethtool_stats_tx_strings[] = {
	AL_ETH_ETHTOOL_STAT_TX_ENTRY(packets),
	AL_ETH_ETHTOOL_STAT_TX_ENTRY(bytes),
	AL_ETH_ETHTOOL_STAT_TX_ENTRY(dropped),
	AL_ETH_ETHTOOL_STAT_TX_ENTRY(pad_err),
	AL_ETH_ETHTOOL_STAT_TX_ENTRY(dma_mapping_err),
	AL_ETH_ETHTOOL_STAT_TX_ENTRY(csum_err),
	AL_ETH_ETHTOOL_STAT_TX_ENTRY(frag_err),
	AL_ETH_ETHTOOL_STAT_TX_ENTRY(vector_stalls),
	AL_ETH_ETHTOOL_STAT_TX_ENTRY(vector_repolls),
};

static const struct al_eth_ethtool_stats al_eth_ethtool_stats_rx_strings[] = {
	AL_ETH_ETHTOOL_STAT_RX_ENTRY(packets),
	AL_ETH_ETHTOOL_STAT_RX_ENTRY(bytes),
	AL_ETH_ETHTOOL_STAT_RX_ENTRY(skb_alloc_fail),
	AL_ETH_ETHTOOL_STAT_RX_ENTRY(dma_mapping_err),
	AL_ETH_ETHTOOL_STAT_RX_ENTRY(small_copy_len_pkt),
	AL_ETH_ETHTOOL_STAT_RX_ENTRY(dropped),
	AL_ETH_ETHTOOL_STAT_RX_ENTRY(refill_fail),
	AL_ETH_ETHTOOL_STAT_RX_ENTRY(empty_ring),
	AL_ETH_ETHTOOL_STAT_RX_ENTRY(vector_stalls),
	AL_ETH_ETHTOOL_STAT_RX_ENTRY(vector_repolls),
};

#define AL_ETH_ETHTOOL_STATS_ARRAY_GLOBAL	ARRAY_SIZE(al_eth_ethtool_stats_global_strings)
#define AL_ETH_ETHTOOL_STATS_ARRAY_TX	ARRAY_SIZE(al_eth_ethtool_stats_tx_strings)
#define AL_ETH_ETHTOOL_STATS_ARRAY_RX	ARRAY_SIZE(al_eth_ethtool_stats_rx_strings)

static void al_eth_safe_update_stat(u64 *src, u64 *dst,
				 struct u64_stats_sync *syncp)
{
	unsigned int start;

	do {
		start = u64_stats_fetch_begin(syncp);
		*(dst) = *src;
	} while (u64_stats_fetch_retry(syncp, start));
}

static void al_eth_ethtool_queue_stats(struct al_eth_adapter *adapter, u64 **data)
{
	const struct al_eth_ethtool_stats *al_eth_ethtool_stats;
	struct al_eth_ring *ring;

	u64 *ptr;
	int i, j;

	for (i = 0; i < adapter->num_tx_queues; i++) {
		/* Tx stats */
		ring = &adapter->tx_ring[i];

		for (j = 0; j < AL_ETH_ETHTOOL_STATS_ARRAY_TX; j++) {
			al_eth_ethtool_stats = &al_eth_ethtool_stats_tx_strings[j];

			ptr = (u64 *)((uintptr_t)&ring->tx_stats +
				(uintptr_t)al_eth_ethtool_stats->stat_offset);

			al_eth_safe_update_stat(ptr, (*data)++, &ring->syncp);
		}
	}

	for (i = 0; i < adapter->num_rx_queues; i++) {
		/* Rx stats */
		ring = &adapter->rx_ring[i];

		for (j = 0; j < AL_ETH_ETHTOOL_STATS_ARRAY_RX; j++) {
			al_eth_ethtool_stats = &al_eth_ethtool_stats_rx_strings[j];

			ptr = (u64 *)((uintptr_t)&ring->rx_stats +
				(uintptr_t)al_eth_ethtool_stats->stat_offset);

			al_eth_safe_update_stat(ptr, (*data)++, &ring->syncp);
		}
	}
}

/*
 * Mirror the EC and per-UDMA EC counters into dev_stats so the table-driven
 * ethtool path emits them (#210). ACCUMULATED, not assigned: these registers
 * ARE clear-on-read - measured on an idle port, two back-to-back reads gave
 * ec_rxf_in_rx_pkt 293 -> 0. Assigning would discard everything since the last
 * read, so every `ethtool -S` would report only the delta and the counter would
 * appear to go backwards.
 */
static void al_eth_refresh_ec_stats(struct al_eth_adapter *adapter)
{
	struct al_eth_ec_stat_udma ecu;
	uint32_t fec_cor, fec_unc;
	struct al_eth_ec_stats ec;
	struct al_udma_stats ust;

	if (al_eth_ec_stats_get(&adapter->hal_adapter, &ec))
		return;
	if (al_eth_ec_stat_udma_get(&adapter->hal_adapter, adapter->udma_num, &ecu))
		return;

	u64_stats_update_begin(&adapter->syncp);
	adapter->dev_stats.ec_faf_in_rx_short += ec.faf_in_rx_short;
	adapter->dev_stats.ec_faf_in_rx_long += ec.faf_in_rx_long;
	adapter->dev_stats.ec_faf_out_rx_short += ec.faf_out_rx_short;
	adapter->dev_stats.ec_faf_out_rx_long += ec.faf_out_rx_long;
	adapter->dev_stats.ec_faf_out_drop += ec.faf_out_drop;
	adapter->dev_stats.ec_rxf_in_fifo_err += ec.rxf_in_fifo_err;
	adapter->dev_stats.ec_lbf_in_fifo_err += ec.lbf_in_fifo_err;
	adapter->dev_stats.ec_rxf_out_drop_1_pkt += ec.rxf_out_drop_1_pkt;
	adapter->dev_stats.ec_rxf_out_drop_2_pkt += ec.rxf_out_drop_2_pkt;
	adapter->dev_stats.ec_rfw_in_vlan_drop += ec.rfw_in_vlan_drop;
	adapter->dev_stats.ec_rfw_in_parse_drop += ec.rfw_in_parse_drop;
	adapter->dev_stats.ec_rfw_in_mac_drop += ec.rfw_in_mac_drop;
	adapter->dev_stats.ec_rfw_in_mac_ndet_drop += ec.rfw_in_mac_ndet_drop;
	adapter->dev_stats.ec_rfw_in_ctrl_drop += ec.rfw_in_ctrl_drop;
	adapter->dev_stats.ec_rfw_in_prot_i_drop += ec.rfw_in_prot_i_drop;

	adapter->dev_stats.ec_faf_in_rx_pkt += ec.faf_in_rx_pkt;
	adapter->dev_stats.ec_faf_out_rx_pkt += ec.faf_out_rx_pkt;
	adapter->dev_stats.ec_rxf_in_rx_pkt += ec.rxf_in_rx_pkt;
	adapter->dev_stats.ec_lbf_in_rx_pkt += ec.lbf_in_rx_pkt;
	adapter->dev_stats.ec_rxf_out_rx_1_pkt += ec.rxf_out_rx_1_pkt;
	adapter->dev_stats.ec_rxf_out_rx_2_pkt += ec.rxf_out_rx_2_pkt;
	adapter->dev_stats.ec_rpe_1_in_rx_pkt += ec.rpe_1_in_rx_pkt;
	adapter->dev_stats.ec_rpe_1_out_rx_pkt += ec.rpe_1_out_rx_pkt;
	adapter->dev_stats.ec_rpe_2_in_rx_pkt += ec.rpe_2_in_rx_pkt;
	adapter->dev_stats.ec_rpe_2_out_rx_pkt += ec.rpe_2_out_rx_pkt;
	adapter->dev_stats.ec_rpe_3_in_rx_pkt += ec.rpe_3_in_rx_pkt;
	adapter->dev_stats.ec_rpe_3_out_rx_pkt += ec.rpe_3_out_rx_pkt;
	adapter->dev_stats.ec_tpe_in_tx_pkt += ec.tpe_in_tx_pkt;
	adapter->dev_stats.ec_tpe_out_tx_pkt += ec.tpe_out_tx_pkt;
	adapter->dev_stats.ec_tpm_tx_pkt += ec.tpm_tx_pkt;
	adapter->dev_stats.ec_tfw_in_tx_pkt += ec.tfw_in_tx_pkt;
	adapter->dev_stats.ec_tfw_out_tx_pkt += ec.tfw_out_tx_pkt;
	adapter->dev_stats.ec_rfw_in_rx_pkt += ec.rfw_in_rx_pkt;
	adapter->dev_stats.ec_rfw_in_mc += ec.rfw_in_mc;
	adapter->dev_stats.ec_rfw_in_bc += ec.rfw_in_bc;
	adapter->dev_stats.ec_rfw_in_vlan_exist += ec.rfw_in_vlan_exist;
	adapter->dev_stats.ec_rfw_in_vlan_nexist += ec.rfw_in_vlan_nexist;
	adapter->dev_stats.ec_eee_in += ec.eee_in;

	adapter->dev_stats.ecu_rfw_out_rx_pkt += ecu.rfw_out_rx_pkt;
	adapter->dev_stats.ecu_rfw_out_drop += ecu.rfw_out_drop;
	adapter->dev_stats.ecu_msw_in_rx_pkt += ecu.msw_in_rx_pkt;
	adapter->dev_stats.ecu_msw_drop_q_full += ecu.msw_drop_q_full;
	adapter->dev_stats.ecu_msw_drop_sop += ecu.msw_drop_sop;
	adapter->dev_stats.ecu_msw_drop_eop += ecu.msw_drop_eop;
	adapter->dev_stats.ecu_msw_wr_eop += ecu.msw_wr_eop;
	adapter->dev_stats.ecu_msw_out_rx_pkt += ecu.msw_out_rx_pkt;
	adapter->dev_stats.ecu_tso_no_tso_pkt += ecu.tso_no_tso_pkt;
	adapter->dev_stats.ecu_tso_tso_pkt += ecu.tso_tso_pkt;
	adapter->dev_stats.ecu_tso_seg_pkt += ecu.tso_seg_pkt;
	adapter->dev_stats.ecu_tso_pad_pkt += ecu.tso_pad_pkt;
	adapter->dev_stats.ecu_tpm_tx_spoof += ecu.tpm_tx_spoof;
	adapter->dev_stats.ecu_tmi_in_tx_pkt += ecu.tmi_in_tx_pkt;
	adapter->dev_stats.ecu_tmi_out_to_mac += ecu.tmi_out_to_mac;
	adapter->dev_stats.ecu_tmi_out_to_rx += ecu.tmi_out_to_rx;

	if (!al_eth_fec_stats_get(&adapter->hal_adapter, &fec_cor, &fec_unc)) {
		adapter->dev_stats.fec_corrected = fec_cor;
		adapter->dev_stats.fec_uncorrectable = fec_unc;
	}

	if (!al_udma_stats_get(&adapter->hal_adapter.tx_udma, &ust)) {
		adapter->dev_stats.udma_tx_pkts = ust.pkts;
		adapter->dev_stats.udma_tx_bytes = ust.bytes;
		adapter->dev_stats.udma_tx_prefed_desc = ust.prefed_desc;
		adapter->dev_stats.udma_tx_comp_pkt = ust.comp_pkt;
		adapter->dev_stats.udma_tx_comp_desc = ust.comp_desc;
		adapter->dev_stats.udma_tx_ack_pkts = ust.ack_pkts;
	}
	if (!al_udma_stats_get(&adapter->hal_adapter.rx_udma, &ust)) {
		adapter->dev_stats.udma_rx_pkts = ust.pkts;
		adapter->dev_stats.udma_rx_bytes = ust.bytes;
		adapter->dev_stats.udma_rx_prefed_desc = ust.prefed_desc;
		adapter->dev_stats.udma_rx_comp_pkt = ust.comp_pkt;
		adapter->dev_stats.udma_rx_comp_desc = ust.comp_desc;
		adapter->dev_stats.udma_rx_ack_pkts = ust.ack_pkts;
		adapter->dev_stats.udma_rx_drop_pkt = ust.drop_pkt;
	}
	u64_stats_update_end(&adapter->syncp);
}

static void al_eth_get_ethtool_stats(struct net_device *netdev,
				  struct ethtool_stats *stats,
				  u64 *data)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	const struct al_eth_ethtool_stats *al_eth_ethtool_stats;
	u64 *ptr;
	int i;

	al_eth_refresh_ec_stats(adapter);

	for (i = 0; i < AL_ETH_ETHTOOL_STATS_ARRAY_GLOBAL; i++) {
		al_eth_ethtool_stats = &al_eth_ethtool_stats_global_strings[i];

		ptr = (u64 *)((uintptr_t)&adapter->dev_stats +
			(uintptr_t)al_eth_ethtool_stats->stat_offset);

		al_eth_safe_update_stat(ptr, data++, &adapter->syncp);
	}

	al_eth_ethtool_queue_stats(adapter, &data);
}

/* ethtool -t: the MAC cross-check as a pass/fail a script can branch on.
 * Addresses and provenance come from `devlink health diagnose` - a self-test
 * result is one number per named test (#222).
 * Read-only (EC regs + nvmem), so safe on a live link - keep it that way, or
 * ethtool -t here starts costing traffic. */
static const char al_eth_selftest_strings[][ETH_GSTRING_LEN] = {
	"mac_matches_nor",
};

#define AL_ETH_SELFTEST_COUNT	ARRAY_SIZE(al_eth_selftest_strings)

static void al_eth_self_test(struct net_device *netdev,
			     struct ethtool_test *test, u64 *data)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	struct al_eth_mac_check c;

	al_eth_mac_verify(adapter, &c);

	/* Unknown (NOR unreadable) is not a failure: MTD is a module and may
	 * simply be absent. ethtool has no "skipped" result, so report 0 and
	 * say why in the log - devlink diagnose gives the full picture. */
	if (!c.have_ec || !c.have_nor) {
		data[0] = 0;
		netdev_info(netdev, "MAC check skipped: EC %s, NOR %s\n",
			    c.ec_src, c.nor_src);
		return;
	}

	data[0] = c.match ? 0 : 1;
	if (!c.match) {
		test->flags |= ETH_TEST_FL_FAILED;
		netdev_err(netdev,
			   "MAC mismatch - %s gives %pM, bootloader programmed %pM\n",
			   c.nor_src, c.nor, c.ec);
	}
}

static int al_eth_get_sset_count(struct net_device *netdev, int sset)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);

	if (sset == ETH_SS_TEST)
		return AL_ETH_SELFTEST_COUNT;

	if (sset != ETH_SS_STATS)
		return -EOPNOTSUPP;

	return  (adapter->num_tx_queues * AL_ETH_ETHTOOL_STATS_ARRAY_TX)
		+ (adapter->num_rx_queues * AL_ETH_ETHTOOL_STATS_ARRAY_RX)
		+ AL_ETH_ETHTOOL_STATS_ARRAY_GLOBAL;
}

static void al_eth_queue_strings(struct al_eth_adapter *adapter, u8 **data)
{
	const struct al_eth_ethtool_stats *al_eth_ethtool_stats;
	int i, j;

	for (i = 0; i < adapter->num_tx_queues; i++) {
		/* Tx stats */
		for (j = 0; j < AL_ETH_ETHTOOL_STATS_ARRAY_TX; j++) {
			al_eth_ethtool_stats = &al_eth_ethtool_stats_tx_strings[j];

			snprintf(*data, ETH_GSTRING_LEN,
				 "queue_%u_tx_%s", i, al_eth_ethtool_stats->name);
			 (*data) += ETH_GSTRING_LEN;
		}
	}

	for (i = 0; i < adapter->num_rx_queues; i++) {
		/* Rx stats */
		for (j = 0; j < AL_ETH_ETHTOOL_STATS_ARRAY_RX; j++) {
			al_eth_ethtool_stats = &al_eth_ethtool_stats_rx_strings[j];

			snprintf(*data, ETH_GSTRING_LEN,
				 "queue_%u_rx_%s", i, al_eth_ethtool_stats->name);
			(*data) += ETH_GSTRING_LEN;
		}
	}
}

static void al_eth_get_strings(struct net_device *netdev, u32 sset, u8 *data)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	const struct al_eth_ethtool_stats *al_eth_ethtool_stats;
	int i;

	if (sset == ETH_SS_TEST) {
		memcpy(data, al_eth_selftest_strings,
		       sizeof(al_eth_selftest_strings));
		return;
	}

	if (sset != ETH_SS_STATS)
		return;

	for (i = 0; i < AL_ETH_ETHTOOL_STATS_ARRAY_GLOBAL; i++) {
		al_eth_ethtool_stats = &al_eth_ethtool_stats_global_strings[i];

		memcpy(data, al_eth_ethtool_stats->name, ETH_GSTRING_LEN);
		data += ETH_GSTRING_LEN;
	}

	al_eth_queue_strings(adapter, &data);
}

/****************** ETHTOOL_STATS END ******************/

/* ethtool --get/set-tunable rx-copybreak; same field as the small_copy_len sysfs knob (#326). */
static int al_eth_get_tunable(struct net_device *netdev,
			      const struct ethtool_tunable *tuna, void *data)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);

	if (tuna->id != ETHTOOL_RX_COPYBREAK)
		return -EOPNOTSUPP;

	*(u32 *)data = adapter->small_copy_len;
	return 0;
}

static int al_eth_set_tunable(struct net_device *netdev,
			      const struct ethtool_tunable *tuna,
			      const void *data)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);
	u32 len;

	if (tuna->id != ETHTOOL_RX_COPYBREAK)
		return -EOPNOTSUPP;

	len = *(const u32 *)data;
	if (len > netdev->mtu)
		return -EINVAL;

	adapter->small_copy_len = len;
	return 0;
}

static const struct ethtool_ops al_eth_ethtool_ops = {
	.supported_coalesce_params = ETHTOOL_COALESCE_USECS |
				     ETHTOOL_COALESCE_USE_ADAPTIVE_RX,
	.get_drvinfo		= al_eth_get_drvinfo,
	.get_link_ksettings	= al_eth_get_link_ksettings,
	.set_link_ksettings	= al_eth_set_link_ksettings,
	.get_wol		= al_eth_get_wol,
	.set_wol		= al_eth_set_wol,
	.get_msglevel		= al_eth_get_msglevel,
	.set_msglevel		= al_eth_set_msglevel,
	.nway_reset		= al_eth_nway_reset,
	.get_link		= ethtool_op_get_link,
	.get_coalesce		= al_eth_get_coalesce,
	.set_coalesce		= al_eth_ethtool_set_coalesce,
	.get_ringparam		= al_eth_get_ringparam,
	.get_pauseparam		= al_eth_get_pauseparam,
	.set_pauseparam		= al_eth_set_pauseparam,
	.get_strings		= al_eth_get_strings,
	.self_test		= al_eth_self_test,
	.get_ethtool_stats	= al_eth_get_ethtool_stats,
	.get_rxnfc		= al_eth_get_rxnfc,
	.get_sset_count		= al_eth_get_sset_count,
	.get_rxfh_indir_size    = al_eth_get_rxfh_indir_size,
	.get_rxfh_key_size	= al_eth_get_rxfh_key_size,
	.get_rxfh		= al_eth_get_rxfh,
	.set_rxfh		= al_eth_set_rxfh,
	.get_channels		= al_eth_get_channels,
	.set_channels		= al_eth_set_channels,
	.get_eee		= al_eth_get_eee,
	.set_eee		= al_eth_set_eee,
	.get_tunable		= al_eth_get_tunable,
	.set_tunable		= al_eth_set_tunable,
};

/* These numbers were obtained empirically by simulation of valid mss, header length
 * and payload length values
 */
#define AL_ETH_TSO_FIX_MIN_MSS 64
#define AL_ETH_TSO_FIX_FAST_MSS_THRESOLD 260

static int al_eth_is_mss_valid(u32 mss, u32 total_payload_len, u32 header_len)
{
	int res_payload_len;

	res_payload_len = total_payload_len % mss;

	/* check that the last packet which will be semgented by TSO, is larger than the
	 * ETH minimum length
	 */
	return (((res_payload_len) == 0) || ((header_len + res_payload_len) >= ETH_ZLEN));
}

/* This fix modifies (as little as possible) the MSS value so the last packet which
 * will be created by the TSO engine will be at least the ETH min frame size
 * NOTICE: In some cases this will create more packets than what originally would have been
 * segmented by the TSO engine with the original mss val.
 */
static int al_eth_tx_tso_mss_fix(struct sk_buff *skb, u32 orig_mss)
{
	int header_len, total_payload_len;
	int new_mss = orig_mss;
	int last_frame_pad;
	int i;

	header_len = skb_transport_offset(skb) + tcp_hdrlen(skb);
	total_payload_len = skb->len - header_len;

	if (likely(al_eth_is_mss_valid(orig_mss, total_payload_len, header_len)))
		return 0;

	if (orig_mss < AL_ETH_TSO_FIX_MIN_MSS)
		return -EINVAL;

	/* last_frame_pad is always <=6. (60 - (ETH_HLEN + MIN_IP_HDR + MIN_TCP_HDR)) */
	last_frame_pad = ETH_ZLEN - header_len;
	if (orig_mss >= AL_ETH_TSO_FIX_FAST_MSS_THRESOLD) {
		/* if the number of packets is smaller then the pad length we directly set the mss
		 * so it will be enough for the case that the segment will be fragmented into just
		 * 2 frames.
		 */
		if ((total_payload_len / orig_mss) < last_frame_pad)
			new_mss = orig_mss - last_frame_pad;
		else
			new_mss = orig_mss - 1;
	} else {
		for (i = 1; i <= last_frame_pad; i++)
			if (al_eth_is_mss_valid(orig_mss - i, total_payload_len, header_len)) {
				new_mss = orig_mss - i;
				break;
			}
	}

	skb_shinfo(skb)->gso_size = new_mss;

	return 0;
}

/* Count a TX skb the driver discarded, and why (reason may be NULL). */
static void al_eth_tx_drop(struct al_eth_ring *tx_ring, u64 *reason)
{
	u64_stats_update_begin(&tx_ring->syncp);
	tx_ring->tx_stats.dropped++;
	if (reason)
		(*reason)++;
	u64_stats_update_end(&tx_ring->syncp);
}

/**
 * al_eth_tx_l4_proto - L4 protocol the MAC can checksum for this skb, 0 if none
 *
 * IPv6 reads nexthdr, which is an extension header's type when there is one
 * (no csum offload past extension headers), and tunnels are not parsed.
 */
static u8 al_eth_tx_l4_proto(const struct sk_buff *skb)
{
	u8 proto;

	if (skb->encapsulation)
		return 0;

	switch (ip_hdr(skb)->version) {
	case IPVERSION:
		proto = ip_hdr(skb)->protocol;
		break;
	case 6:
		proto = ipv6_hdr(skb)->nexthdr;
		break;
	default:
		return 0;
	}

	return (proto == IPPROTO_TCP || proto == IPPROTO_UDP) ? proto : 0;
}

/* Offload TCP/UDP csum and TCP segmentation only; anything else is checksummed
 * (or segmented) by the stack before it gets here, as igb_features_check()
 * strips features per skb. */
static netdev_features_t al_eth_features_check(struct sk_buff *skb,
					       struct net_device *dev,
					       netdev_features_t features)
{
	u8 l4;

	if (skb->ip_summed != CHECKSUM_PARTIAL && !skb_is_gso(skb))
		return features;

	l4 = al_eth_tx_l4_proto(skb);
	if (l4 == IPPROTO_TCP || (l4 == IPPROTO_UDP && !skb_is_gso(skb)))
		return features;

	return features & ~(NETIF_F_CSUM_MASK | NETIF_F_GSO_MASK);
}

static int
al_eth_tx_csum(struct al_eth_ring *tx_ring, struct al_eth_tx_buffer *tx_info,
	struct al_eth_pkt *hal_pkt, struct sk_buff *skb)
{
	u32 mss = skb_shinfo(skb)->gso_size;
	u8 l4_protocol;
	int rc;

	if ((skb->ip_summed == CHECKSUM_PARTIAL) || mss) {
		struct al_eth_meta_data *meta = &tx_ring->hal_meta;

		l4_protocol = al_eth_tx_l4_proto(skb);
		if (!l4_protocol || (mss && l4_protocol != IPPROTO_TCP)) {
			/* al_eth_features_check() routes these to the stack, so
			 * this is the backstop. A GSO skb cannot be checksummed
			 * here (skb_checksum_help() refuses it): drop it. Same
			 * fallback as skb_tx_csum() in mv643xx_eth.c. */
			if (mss)
				return -EOPNOTSUPP;
			rc = skb_checksum_help(skb);
			if (rc)
				return rc;
			hal_pkt->meta = NULL;
			return 0;
		}

		if (mss)
			hal_pkt->flags |= AL_ETH_TX_FLAGS_TSO|AL_ETH_TX_FLAGS_L4_CSUM;
		else
			hal_pkt->flags |= AL_ETH_TX_FLAGS_L4_CSUM|AL_ETH_TX_FLAGS_L4_PARTIAL_CSUM;

		if (ip_hdr(skb)->version == IPVERSION) {
			hal_pkt->l3_proto_idx = AL_ETH_PROTO_ID_IPv4;
			if (mss)
				hal_pkt->flags |= AL_ETH_TX_FLAGS_IPV4_L3_CSUM;
		} else {
			hal_pkt->l3_proto_idx = AL_ETH_PROTO_ID_IPv6;
		}

		if (l4_protocol == IPPROTO_TCP) {
			hal_pkt->l4_proto_idx = AL_ETH_PROTO_ID_TCP;
			if (mss) {
				rc = al_eth_tx_tso_mss_fix(skb, mss);
				if (rc != 0) {
					pr_warn("Dropping skb due to invalid invalid MSS size (%dB) for TSO. skb_len:%d, header_len:%d\n",
						mss, skb->len,
						skb_transport_offset(skb) + tcp_hdrlen(skb));
					return rc;
				}
			}
		} else {
			hal_pkt->l4_proto_idx = AL_ETH_PROTO_ID_UDP;
		}

		if (skb->protocol == __constant_htons(ETH_P_8021Q))
			hal_pkt->source_vlan_count = 1;
		else
			hal_pkt->source_vlan_count = 0;

		meta->words_valid = 4;
		meta->l3_header_len = skb_network_header_len(skb);
		meta->l3_header_offset = skb_network_offset(skb) -
			(VLAN_HLEN * hal_pkt->source_vlan_count);
		/* doff is a TCP field; UDP has no such field (reading it fed
		 * payload bytes into the descriptor, #121). */
		meta->l4_header_len = (l4_protocol == IPPROTO_TCP) ?
			tcp_hdr(skb)->doff : 0;
		meta->mss_idx_sel = 0; /* TODO: check how to select MSS */
		meta->mss_val = skb_shinfo(skb)->gso_size;
		hal_pkt->meta = meta;
	} else
		hal_pkt->meta = NULL;

	return 0;
}

/* Called with netif_tx_lock.
 */
static netdev_tx_t
al_eth_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	dma_addr_t dma;
	struct al_eth_tx_buffer *tx_info;
	struct al_eth_pkt *hal_pkt;
	struct al_buf *al_buf;
	u32 len, last_frag;
	u16 next_to_use;
	int i = 0, qid;
	struct al_eth_ring *tx_ring;
	struct netdev_queue *txq;
	int rc;

	netdev_dbg(adapter->netdev, "%s skb %p\n", __func__, skb);
	/*  Determine which tx ring we will be placed on */
	qid = skb_get_queue_mapping(skb);
	tx_ring = &adapter->tx_ring[qid];
	txq = netdev_get_tx_queue(dev, qid);

	/* Bail out BEFORE any bookkeeping/DMA-mapping work starts if the ring
	 * doesn't have room for this packet's worst case (MAX_SKB_FRAGS + 1
	 * buffers + a meta descriptor - the same bound used below to decide
	 * when to stop future producers). Without this check,
	 * al_eth_tx_pkt_prepare() can internally decide there isn't room and
	 * return 0 (see al_hal_eth_main.c) *after* this function has already
	 * committed the skb to the ring's software bookkeeping
	 * (tx_buffer_info[], next_to_use, netdev_tx_sent_queue) - the
	 * previously-unchecked return value. al_eth_tx_poll()'s completion
	 * loop treats tx_descs==0 as instantly satisfied (0 > total_done is
	 * never true for an unsigned total_done), so it frees the skb as
	 * "sent" even though no descriptor was ever written to hardware -
	 * silent packet loss with nothing in dmesg or any ethtool -S counter.
	 * Checking up front avoids needing to unwind that partial commit.
	 */
	if (unlikely(al_udma_available_get(tx_ring->dma_q) < (MAX_SKB_FRAGS + 2))) {
		net_warn_ratelimited("%s: qid %d tx ring full, stopping queue\n",
				     adapter->netdev->name, qid);
		netif_tx_stop_queue(txq);
		return NETDEV_TX_BUSY;
	}

	/* Need to pad the frame to ETH minimal, since MAC padding isn't zeroed
	 * when packet size is <60 and not 4-byte aligned
	 */
	if (eth_skb_pad(skb)) {
		netdev_dbg(adapter->netdev, "failed to pad skb to minimum ETH size (60B). skb->len = %d, skb->data_len= %d\n",
			   skb->len, skb->data_len);
		/* eth_skb_pad frees skb on error */
		al_eth_tx_drop(tx_ring, &tx_ring->tx_stats.pad_err);
		return NETDEV_TX_OK;
	}

	next_to_use = tx_ring->next_to_use;
	tx_info = &tx_ring->tx_buffer_info[next_to_use];
	tx_info->skb = skb;
	hal_pkt = &tx_info->hal_pkt;

	/* set flags and meta data */
	hal_pkt->flags = AL_ETH_TX_FLAGS_INT;
	rc = al_eth_tx_csum(tx_ring, tx_info, hal_pkt, skb);
	if (rc != 0)
		goto tx_csum_error;

	al_buf = hal_pkt->bufs;

	len = skb_headlen(skb);
	dma = dma_map_single(tx_ring->dev, skb->data, len, DMA_TO_DEVICE);
	if (dma_mapping_error(tx_ring->dev, dma)) {
		/* the slot is reused by the next skb; do not leave this one in it */
		tx_info->skb = NULL;
		dev_kfree_skb(skb);
		al_eth_tx_drop(tx_ring, &tx_ring->tx_stats.dma_mapping_err);
		return NETDEV_TX_OK;
	}
	dma_unmap_addr_set(al_buf, addr, dma);
	dma_unmap_len_set(al_buf, len, len);

	last_frag = skb_shinfo(skb)->nr_frags;

	for (i = 0; i < last_frag; i++) {
		const skb_frag_t *frag = &skb_shinfo(skb)->frags[i];

		al_buf++;

		len = skb_frag_size(frag);
		dma = skb_frag_dma_map(tx_ring->dev, frag, 0, len,
				       DMA_TO_DEVICE);
		if (dma_mapping_error(tx_ring->dev, dma))
			goto dma_error;
		dma_unmap_addr_set(al_buf, addr, dma);
		dma_unmap_len_set(al_buf, len, len);
	}

	hal_pkt->num_of_bufs = 1 + last_frag;
	/* Reachable only if the kernel hands us more frags than the descriptor
	 * ring can hold - i.e. CONFIG_MAX_SKB_FRAGS raised above this bound.
	 * Drop the packet; panicking a NAS over one oversized skb is not a
	 * proportionate response (#179). */
	BUILD_BUG_ON_MSG(CONFIG_MAX_SKB_FRAGS > (AL_ETH_PKT_MAX_BUFS - 2),
			 "CONFIG_MAX_SKB_FRAGS exceeds AL_ETH_PKT_MAX_BUFS - 2; raise AL_ETH_PKT_MAX_BUFS");
	if (unlikely(last_frag > (AL_ETH_PKT_MAX_BUFS - 2))) {
		int f;

		WARN_ONCE(1, "%s: %d frags exceeds the %d-buffer descriptor limit, dropping\n",
			  netdev_name(adapter->netdev), last_frag,
			  AL_ETH_PKT_MAX_BUFS - 2);
		for (f = 0; f <= last_frag; f++)
			netdev_dbg(adapter->netdev, "frag[%d]: addr:0x%llx, len 0x%x\n",
				   f, (unsigned long long)hal_pkt->bufs[f].addr,
				   hal_pkt->bufs[f].len);
		/* every frag was mapped by the loop above - unwind all of them */
		i = last_frag;
		al_eth_tx_drop(tx_ring, &tx_ring->tx_stats.frag_err);
		goto tx_unmap;
	}
	netdev_tx_sent_queue(txq, skb->len);

	u64_stats_update_begin(&tx_ring->syncp);
	tx_ring->tx_stats.packets++;
	tx_ring->tx_stats.bytes += skb->len;
	u64_stats_update_end(&tx_ring->syncp);

	smp_wmb(); /* commit the item before incrementing the head */
	tx_ring->next_to_use = AL_ETH_TX_RING_IDX_NEXT(tx_ring, next_to_use);

	/* prepare the packet's descriptors to dma engine */
	tx_info->tx_descs = al_eth_tx_pkt_prepare(tx_ring->dma_q, hal_pkt);
	/* Should be unreachable given the ring-space check at function entry
	 * (single producer per queue, netif_tx_lock held) - if this still
	 * fires, the entry check's accounting has diverged from
	 * al_eth_tx_pkt_prepare()'s own view of available descriptors, which
	 * is itself a bug worth knowing about loudly rather than silently
	 * completing a packet that was never given to hardware.
	 */
	WARN_ON_ONCE(tx_info->tx_descs == 0);

	/* stop the queue when no more space available, the packet can have up
	 * to MAX_SKB_FRAGS + 1 buffers and a meta descriptor */
	if (unlikely(al_udma_available_get(tx_ring->dma_q) <
				(MAX_SKB_FRAGS + 2))) {
		dev_dbg(&adapter->pdev->dev, "%s stop queue %d\n", __func__, qid);
		netif_tx_stop_queue(txq);
	}

	/* trigger the dma engine */
	al_eth_tx_dma_action(tx_ring->dma_q, tx_info->tx_descs);

	return NETDEV_TX_OK;

tx_csum_error:
	/* Reached before skb->data was mapped, so bufs[0] still holds the
	 * previous packet's already-unmapped addr/len - unmapping it here would
	 * be a double-unmap (#172). Only the ring slot needs releasing. */
	tx_info->skb = NULL;
	dev_kfree_skb(skb);
	al_eth_tx_drop(tx_ring, &tx_ring->tx_stats.csum_err);
	return NETDEV_TX_OK;

dma_error:
	al_eth_tx_drop(tx_ring, &tx_ring->tx_stats.dma_mapping_err);
tx_unmap:
	/* save value of frag that failed */
	last_frag = i;

	/* start back at beginning and unmap skb */
	tx_info->skb = NULL;
	al_buf = hal_pkt->bufs;
	dma_unmap_single(tx_ring->dev, dma_unmap_addr(al_buf, addr),
			 dma_unmap_len(al_buf, len), DMA_TO_DEVICE);

	/* unmap remaining mapped pages */
	for (i = 0; i < last_frag; i++) {
		al_buf++;
		dma_unmap_page(tx_ring->dev, dma_unmap_addr(al_buf, addr),
			       dma_unmap_len(al_buf, len), DMA_TO_DEVICE);
	}

	dev_kfree_skb(skb);
	return NETDEV_TX_OK;
}

/* Return subqueue id on this core (one per core). */
static u16 al_eth_select_queue(struct net_device *dev, struct sk_buff *skb,
			       struct net_device *sb_dev)
{
	u16 qid;
	/* we suspect that this is good for in--kernel network services that want to loop incoming skb rx to tx
	 * in normal user generated traffic, most probably we will not get to this */
	if(skb_rx_queue_recorded(skb)) {
		qid = skb_get_rx_queue(skb);
		pr_debug("sel_rec_qid=%d\n", qid);
	}
	else {
		/* netdev_pick_tx() picks per-flow (stable, XPS-aware), unlike
		 * per-CPU selection which scrambles wire order under core
		 * migration. See #121. */
		qid = netdev_pick_tx(dev, skb, sb_dev);
		pr_debug("sel_qid=%d\n", qid);
	}
	return qid;
}


static int al_eth_set_mac_addr(struct net_device *dev, void *p)
{
	struct al_eth_adapter *adapter = netdev_priv(dev);
	struct sockaddr *addr = p;
	int err = 0;

	if (!is_valid_ether_addr(addr->sa_data))
		return -EADDRNOTAVAIL;

	eth_hw_addr_set(dev, addr->sa_data);
	memcpy(adapter->mac_addr, addr->sa_data, dev->addr_len);
	al_eth_mac_table_unicast_add(adapter, AL_ETH_MAC_TABLE_UNICAST_IDX_BASE,
				     adapter->mac_addr, 1 << adapter->udma_num);

	if (!netif_running(dev))
		return 0;

	return err;
}

/**
 *  Unicast, Multicast and Promiscuous mode set
 *  @netdev: network interface device structure
 *
 *  The set_rx_mode entry point is called whenever the unicast or multicast
 *  address lists or the network interface flags are updated.  This routine is
 *  responsible for configuring the hardware for proper unicast, multicast,
 *  promiscuous mode, and all-multi behavior.
 **/
static void al_eth_set_rx_mode(struct net_device *netdev)
{
	struct al_eth_adapter *adapter = netdev_priv(netdev);

	if (netdev->flags & IFF_PROMISC) {
		al_eth_mac_table_promiscuous_set(adapter, true, 1 << adapter->udma_num);
	} else {
		if (netdev->flags & IFF_ALLMULTI) {
			al_eth_mac_table_all_multicast_add(adapter,
					AL_ETH_MAC_TABLE_ALL_MULTICAST_IDX, 1 << adapter->udma_num);
		} else {
			if (netdev_mc_empty(netdev))
				al_eth_mac_table_entry_clear(adapter,
					AL_ETH_MAC_TABLE_ALL_MULTICAST_IDX);
			else
				al_eth_mac_table_all_multicast_add(adapter,
					AL_ETH_MAC_TABLE_ALL_MULTICAST_IDX, 1 << adapter->udma_num);
		}

		if (!netdev_uc_empty(netdev)) {
			struct netdev_hw_addr *ha;
			uint8_t i = AL_ETH_MAC_TABLE_UNICAST_IDX_BASE + 1;

			if (netdev_uc_count(netdev) >
				AL_ETH_MAC_TABLE_UNICAST_MAX_COUNT) {
				/* In this case there are more addresses then
				 * entries in the mac table - set promiscuous */
				netdev_warn(netdev,
					    "%s: %d unicast addresses requested, only %d mac table entries available - falling back to promiscuous\n",
					    __func__, netdev_uc_count(netdev),
					    AL_ETH_MAC_TABLE_UNICAST_MAX_COUNT);
				al_eth_mac_table_promiscuous_set(adapter, true, 1 << adapter->udma_num);
				return;
			}

			/* clear the last configuration */
			while (i < (AL_ETH_MAC_TABLE_UNICAST_IDX_BASE +
				    AL_ETH_MAC_TABLE_UNICAST_MAX_COUNT)) {
				al_eth_mac_table_entry_clear(adapter, i);
				i++;
			}

			/* set new addresses */
			i = AL_ETH_MAC_TABLE_UNICAST_IDX_BASE + 1;
			netdev_for_each_uc_addr(ha, netdev) {
				al_eth_mac_table_unicast_add(adapter, i,
							     ha->addr, 1 << adapter->udma_num);
				i++;
			}
		}

		al_eth_mac_table_promiscuous_set(adapter, false, 1 << adapter->udma_num);
	}
}

static const struct net_device_ops al_eth_netdev_ops = {
	.ndo_open		= al_eth_open,
	.ndo_stop		= al_eth_close,
	.ndo_start_xmit		= al_eth_start_xmit,
	.ndo_features_check	= al_eth_features_check,
	.ndo_select_queue	= al_eth_select_queue,
	.ndo_get_stats64	= al_eth_get_stats64,
	.ndo_eth_ioctl		= al_eth_ioctl,
	.ndo_tx_timeout		= al_eth_tx_timeout,
	.ndo_change_mtu		= al_eth_change_mtu,
	.ndo_set_mac_address	= al_eth_set_mac_addr,
	.ndo_set_rx_mode	= al_eth_set_rx_mode,
#ifdef CONFIG_RFS_ACCEL
	.ndo_rx_flow_steer      = al_eth_flow_steer,
#endif
	.ndo_set_features       = al_set_features,
};

/* TEMP DIAGNOSTIC for #131: bisects which al_eth_probe() call corrupts the
 * SPECIFIC net_device fields net/core/dev.c:11371 WARNs on garbage in
 * (request_ops_lock/queue_mgmt_ops). v1 of this watched the whole last-700-
 * bytes "tail" of net_device and got a false positive on 'after mac_addr
 * set': eth_hw_addr_set()/eth_hw_addr_random() legitimately write into
 * dev->dev_addr_shadow[] via dev_addr_mod() (net/core/dev_addr_lists.c) -
 * a real, correct write to a real net_device field, not a bug. Watching
 * the two actually-corrupted fields BY NAME (offsetof, compiler-resolved
 * for this exact build - no offset guessing) instead of a broad byte range
 * excludes that and any other legitimate late-struct write. Remove once
 * the actual write is found - see the issue. */

/**
 * al_eth_probe - Device Initialization Routine
 * @pdev: PCI device information struct
 * @ent: entry in al_eth_pci_tbl
 *
 * Returns 0 on success, negative on failure
 *
 * al_eth_probe initializes an adapter identified by a pci_dev structure.
 * The OS initialization, configuring of the adapter private structure,
 * and a hardware reset occur.
 **/
static int
al_eth_probe(struct pci_dev *pdev, const struct pci_device_id *ent)
{
	static int version_printed;
	struct net_device *netdev;
	struct al_eth_adapter *adapter;
	void __iomem * const *iomap;
	struct al_hal_eth_adapter *hal_adapter;
	static int adapters_found;
	u16 dev_id;
	u8 rev_id;
	int i;
	bool use_phylink;

	int rc;

	dev_dbg(&pdev->dev, "%s\n", __func__);

	if (version_printed++ == 0)
		dev_info(&pdev->dev, "%s", version);

	rc = pcim_enable_device(pdev);
	if (rc) {
		dev_err(&pdev->dev, "pcim_enable_device failed!\n");
		return rc;
	}
	dev_info(&pdev->dev, "driver_data is 0x%lx", ent->driver_data);

	if (ent->driver_data == ALPINE_INTEGRATED)
		rc = pcim_iomap_regions(pdev, (1 << 0) | (1 << 2) | (1 << 4), DRV_MODULE_NAME);
	else {
		int bar;
		bar = board_info[ent->driver_data].bar;
		dev_dbg(&pdev->dev, "bar is %d\n", bar);
		rc = pcim_iomap_regions(pdev, (1 << bar), DRV_MODULE_NAME);
	}
	if (rc) {
		dev_err(&pdev->dev,
			"pci_request_selected_regions failed 0x%x\n", rc);
		return rc;
	}

	iomap = pcim_iomap_table(pdev);
	if (!iomap) {
		dev_err(&pdev->dev, "pcim_iomap_table failed\n");
		return -ENOMEM;
	}

	rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(40));
	if (rc) {
		dev_err(&pdev->dev, "dma_set_mask_and_coherent failed (rc %d)\n",
			rc);
		return rc;
	}

	pci_set_master(pdev);
	pci_save_state(pdev);

	/* dev zeroed in init_etherdev */
	netdev = alloc_etherdev_mq(sizeof(struct al_eth_adapter), AL_ETH_NUM_QUEUES);
	if (!netdev) {
		dev_err(&pdev->dev, "alloc_etherdev_mq failed\n");
		return -ENOMEM;
	}

	SET_NETDEV_DEV(netdev, &pdev->dev);


	adapter = netdev_priv(netdev);
	pci_set_drvdata(pdev, adapter);

	adapter->netdev = netdev;
	adapter->pdev = pdev;
	adapter->board_type = ent->driver_data;
	hal_adapter = &adapter->hal_adapter;
	adapter->msg_enable = netif_msg_init(debug, DEFAULT_MSG_ENABLE);

	if (adapter->board_type == ALPINE_INTEGRATED) {
		/** For integrated networking always use udma 0 in host & kernel driver */
		adapter->udma_num = 0;
		adapter->udma_base = iomap[AL_ETH_UDMA_BAR];
		adapter->ec_base = iomap[AL_ETH_EC_BAR];
		adapter->mac_base = iomap[AL_ETH_MAC_BAR];

		pci_read_config_word(pdev, PCI_DEVICE_ID, &dev_id);
		pci_read_config_byte(pdev, PCI_REVISION_ID, &rev_id);
	} else {
		u16 adapter_pci_cmd;

		int bar = board_info[ent->driver_data].bar;

		if (adapter->board_type == ALPINE_NIC_V2_25_DUAL) {
			if (PCI_FUNC(pdev->devfn) == 1)
				port_num = 2;
			else
				port_num = 0;
			netdev_info(adapter->netdev, "eth port %d\n", port_num);
		}

		adapter->udma_num = udma_num;
		/*
		 * pci adapter configuration space: 0-4K
		 * BAR0-ETH_CTL: 20K-36K (start offset 0x5000)
		 * BAR1-MAC_CTL: 36K-40K (start offset 0x9000)
		 * BAR2-UDMA: 128K-256K
		 */
		adapter->internal_pcie_base = iomap[bar] + port_num * 0x100000;
		dev_id = readw(adapter->internal_pcie_base + PCI_DEVICE_ID);
		rev_id = readb(adapter->internal_pcie_base + PCI_REVISION_ID);

		netdev_info(adapter->netdev, "eth rev_id %d\n", rev_id);

		/** In general, offsets should come from HAL functions! take care of that */
		adapter->udma_base =
			iomap[bar] + port_num * 0x100000 + (128 * 0x400)*(1 + udma_num);
		adapter->ec_base = iomap[bar] + port_num * 0x100000 + 20 * 0x400;
		adapter->serdes_base = iomap[bar] + 0x18c0000;

		if (rev_id < AL_ETH_REV_ID_3)
			adapter->mac_base = iomap[bar] + port_num * 0x100000 + 36 * 0x400;
		else
			adapter->mac_base = iomap[bar] + port_num * 0x100000 + 96 * 0x400;

		netdev_info(adapter->netdev,
			"Mapped addresses - port base %p udma %p ex %p mac %p\n",
			adapter->internal_pcie_base, adapter->udma_base, adapter->ec_base,
			adapter->mac_base);

		/* enable sriov*/
		if (adapter->udma_num > 0) {
			/* enable all 3 VF's */
			writel(3, adapter->internal_pcie_base + 0x300 + PCI_SRIOV_NUM_VF);
			writel(PCI_SRIOV_CTRL_VFE | PCI_SRIOV_CTRL_MSE,
				adapter->internal_pcie_base + 0x300 + PCI_SRIOV_CTRL);
			/* enable master/slave in the adapter conf */
			adapter_pci_cmd =
				readw(adapter->internal_pcie_base + 0x1000 * (adapter->udma_num) +\
				PCI_COMMAND);
			adapter_pci_cmd |= PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
			writew(adapter_pci_cmd,
				adapter->internal_pcie_base + 0x1000 * (adapter->udma_num) +\
				PCI_COMMAND);
		} else {
			/* enable master/slave in the adapter conf */
			adapter_pci_cmd = readw(adapter->internal_pcie_base + PCI_COMMAND);
			adapter_pci_cmd |= PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
			adapter_pci_cmd &= ~PCI_COMMAND_INTX_DISABLE;
			writew(adapter_pci_cmd, adapter->internal_pcie_base + PCI_COMMAND);
		}
	}


	adapter->rev_id = rev_id;
	adapter->dev_id = dev_id;
	adapter->id_number = adapters_found;

	/* set default ring sizes */
	adapter->tx_ring_count = AL_ETH_DEFAULT_TX_SW_DESCS;
	adapter->tx_descs_count = AL_ETH_DEFAULT_TX_HW_DESCS;
	adapter->rx_ring_count = AL_ETH_DEFAULT_RX_DESCS;
	adapter->rx_descs_count = AL_ETH_DEFAULT_RX_DESCS;

	adapter->num_tx_queues = AL_ETH_NUM_QUEUES;
	adapter->num_rx_queues = AL_ETH_NUM_QUEUES;

	adapter->small_copy_len = AL_ETH_DEFAULT_SMALL_PACKET_LEN;
	adapter->link_poll_interval = AL_ETH_DEFAULT_LINK_POLL_INTERVAL;
	adapter->max_rx_buff_alloc_size = AL_ETH_DEFAULT_MAX_RX_BUFF_ALLOC_SIZE;
	adapter->link_config.force_1000_base_x = AL_ETH_DEFAULT_FORCE_1000_BASEX;

	spin_lock_init(&adapter->serdes_config_lock);

	snprintf(adapter->name, AL_ETH_NAME_MAX_LEN, "al_eth_%d", adapter->id_number);

	rc = al_eth_board_params_init(adapter);
	if (rc)
		goto err_hw_init;

	/* 10G SFP+ port: mainline phylink + sfp.c own link management, not
	 * the retired vendor group-LM. AUTO_DETECT_AUTO_SPEED media leaves
	 * mac_mode unset; phylink's PCS only advertises 10GBASE-R, so force
	 * it here. eth1 (RGMII, phy_exist=true) is untouched - phylib.
	 * docs: debris/code/al_eth-phylink-wip/eth-10g-phylink.md */
	use_phylink = adapter->use_lm && adapter->sfp_detection_needed &&
		      adapter->max_speed == AL_ETH_LM_MAX_SPEED_10G;
	if (use_phylink)
		adapter->mac_mode = AL_ETH_MAC_MODE_10GbE_Serial;

	/** Perform HW stop to clean garbage left-overs from PXE / Uboot driver */
	rc = al_eth_hal_adapter_init(adapter);
	if (rc)
		goto err_hw_init;
	adapter->hal_adapter.mac_mode = adapter->mac_mode;
	if (al_eth_hw_stop(adapter))
		dev_err(&pdev->dev, "%s: hw_stop failed\n", __func__);

	if (use_phylink) {
		rc = al_eth_serdes_init(adapter);
		if (rc)
			goto err_hw_init;

		al_eth_lm_static_init(adapter);

		rc = al_eth_phylink_setup(adapter);
		if (rc)
			goto err_hw_init;
	}

	al_eth_function_reset(adapter);

	rc = al_eth_hw_init_adapter(adapter);
	if (rc)
		goto err_hw_init;

	rc = al_eth_init_rings(adapter);
	if (rc)
		goto err_hw_init;
	INIT_WORK(&adapter->reset_task, al_eth_reset_task);
	timer_setup(&adapter->rx_watchdog, al_eth_rx_watchdog, 0);

	netdev->netdev_ops = &al_eth_netdev_ops;

	netdev->watchdog_timeo = TX_TIMEOUT;
	netdev->ethtool_ops = &al_eth_ethtool_ops;

	if (!is_valid_ether_addr(adapter->mac_addr)) {
		eth_hw_addr_random(netdev);
		memcpy(adapter->mac_addr, netdev->dev_addr, ETH_ALEN);
		dev_err(&adapter->pdev->dev,
			"no MAC from NOR EEPROM, DT or the EC forwarding table - INVENTED a random one (%pM)\n",
			adapter->mac_addr);
		dev_err(&adapter->pdev->dev,
			"this MAC changes on every boot; DHCP reservations and MAC ACLs will not work\n");
	} else {
		eth_hw_addr_set(netdev, adapter->mac_addr);
	}

	memcpy(adapter->netdev->perm_addr, adapter->mac_addr, netdev->addr_len);

	netdev->features =	NETIF_F_SG |
				NETIF_F_IP_CSUM |
				NETIF_F_IPV6_CSUM |
				NETIF_F_TSO |
				NETIF_F_TSO_ECN |
				NETIF_F_TSO6 |
				NETIF_F_RXCSUM |
				/* Not an ethtool -N claim (there is no hardware
				 * filter table and no .set_rxnfc): net/core/dev.c
				 * gates aRFS on this bit, and we do implement
				 * ndo_rx_flow_steer + rx_cpu_rmap (#173). */
				NETIF_F_NTUPLE |
				NETIF_F_RXHASH |
				NETIF_F_HIGHDMA;

	netdev->hw_features |= netdev->features | NETIF_F_LOOPBACK;

#if defined(AL_ETH_BUILD_1G_ONLY)
	/* 64 KiB TSO bursts delay the ACKs behind them in the 1G tx queue:
	 * bidirectional TCP collapsed to ~200 Mbit/s on one leg (#413). */
	netif_set_tso_max_size(netdev, 16384);
#endif

	netdev->vlan_features |= netdev->features;

	/* Do NOT enable NETIF_F_HW_VLAN_CTAG_RX — the switch trunk (sw0)
	 * uses 802.1Q VLAN sub-interfaces (sw0.10, sw0.3000, etc.) that
	 * need the VLAN tag to reach the network stack intact. HW stripping
	 * would silently eat all VLAN tags and break zone isolation. */

	netdev->priv_flags |= IFF_UNICAST_FLT;

	for (i = 0; i < AL_ETH_RX_RSS_TABLE_SIZE; i++)
		adapter->rss_ind_tbl[i] =
			ethtool_rxfh_indir_default(i, AL_ETH_NUM_QUEUES);

	netdev->min_mtu = AL_ETH_MIN_MTU;
	netdev->max_mtu = AL_ETH_MAX_MTU;

	u64_stats_init(&adapter->syncp);

	adapter->adaptive_intr_rate = adaptive_int_moderation;
	al_eth_init_intr_default_moderation_table_intervals(adapter);
	/* assign initial_moderation_table the accurate interval values,according to SB frequency */
	al_eth_initial_moderation_table_restore_default();

	/* register_netdev() is the last step that can fail (ena_probe() does
	 * the same): the netdev is live from the moment it returns, so nothing
	 * after it may unwind by hand (#299). */
	rc = al_eth_sysfs_init(&adapter->pdev->dev);
	if (rc)
		goto err_sysfs;

	rc = register_netdev(netdev);
	if (rc) {
		dev_err(&pdev->dev, "Cannot register net device\n");
		goto err_register;
	}

	/* Reporting only - a failure here must never cost us the interface. */
	rc = al_eth_devlink_init(adapter);
	if (rc)
		dev_warn(&pdev->dev, "no devlink MAC reporter (%d)\n", rc);
	al_eth_bp_debugfs_init(adapter);

	netdev_info(netdev, "%s found at mem %lx, mac addr %pM\n",
		board_info[ent->driver_data].name,
		(long)pci_resource_start(pdev, 0), netdev->dev_addr);

adapters_found++;
	return 0;
err_register:
err_sysfs:
	/* al_eth_sysfs_init() leaves the files it did create when it fails */
	al_eth_sysfs_terminate(&pdev->dev);
err_hw_init:
	/* NULL-safe: plink is only set once al_eth_phylink_setup() succeeded */
	al_eth_phylink_teardown(adapter);
	free_netdev(netdev);
	return rc;
}

/**
 * al_eth_remove - Device Removal Routine
 * @pdev: PCI device information struct
 *
 * al_eth_remove is called by the PCI subsystem to alert the driver
 * that it should release a PCI device.
 **/
static void
al_eth_remove(struct pci_dev *pdev)
{
	struct al_eth_adapter *adapter = pci_get_drvdata(pdev);
	struct net_device *dev = adapter->netdev;

	/* Rare, significant lifecycle event (module unload / device unbind) -
	 * probe() logs the symmetric "found" case, this shouldn't be silent. */
	netdev_info(adapter->netdev, "%s: removing\n", __func__);

	if (al_eth_hw_stop(adapter))
		dev_err(&pdev->dev, "%s: hw_stop failed\n", __func__);

	unregister_netdev(dev);

	al_eth_phylink_teardown(adapter);

	al_eth_bp_debugfs_fini(adapter);
	al_eth_devlink_fini(adapter);
	al_eth_sysfs_terminate(&pdev->dev);
	free_netdev(dev);

	pci_set_drvdata(pdev, NULL);
	/* No explicit pci_disable_device() here: probe used pcim_enable_device()
	 * (the devm-managed variant), which already registers an automatic
	 * disable-on-unbind cleanup - it fires right after this function
	 * returns. Calling it here too raced ahead of that cleanup and hit
	 * pci.c's "disabling already-disabled device" WARN on every remove
	 * (#143). */
}

#ifdef CONFIG_PM
static int al_eth_resume(struct pci_dev *pdev)
{
	struct al_eth_adapter *adapter = pci_get_drvdata(pdev);
	struct net_device *netdev = adapter->netdev;
	u32 err;

	pci_set_power_state(pdev, PCI_D0);
	pci_restore_state(pdev);
	/*
	 * pci_restore_state clears dev->state_saved so call
	 * pci_save_state to restore it.
	 */
	pci_save_state(pdev);

	err = pci_enable_device_mem(pdev);
	if (err) {
		pr_err("Cannot enable PCI device from suspend\n");
		return err;
	}
	pci_set_master(pdev);

	pci_wake_from_d3(pdev, false);

	{
		int wol_rc = al_eth_wol_disable(&adapter->hal_adapter);

		if (wol_rc)
			dev_err(&pdev->dev, "%s: failed to disable WoL (rc %d)\n", __func__, wol_rc);
	}

	netif_device_attach(netdev);

	netdev_info(netdev, "%s: resumed from D%d\n", __func__, pdev->current_state);

	return 0;
}

static int al_eth_wol_config(struct al_eth_adapter *adapter)
{
	struct al_eth_wol_params wol = {0};

	if (adapter->wol & WAKE_UCAST) {
		wol.int_mask = AL_ETH_WOL_INT_UNICAST;
		wol.forward_mask = AL_ETH_WOL_FWRD_UNICAST;
	}

	if (adapter->wol & WAKE_MCAST) {
		wol.int_mask = AL_ETH_WOL_INT_MULTICAST;
		wol.forward_mask = AL_ETH_WOL_FWRD_MULTICAST;
	}

	if (adapter->wol & WAKE_BCAST) {
		wol.int_mask = AL_ETH_WOL_INT_BROADCAST;
		wol.forward_mask = AL_ETH_WOL_FWRD_BROADCAST;
	}

	if (wol.int_mask != 0) {
		int rc = al_eth_wol_enable(&adapter->hal_adapter, &wol);

		if (rc)
			netdev_err(adapter->netdev, "%s: failed to enable WoL (rc %d)\n",
				   __func__, rc);
		return 1;
	}

	return 0;
}

static int al_eth_suspend(struct pci_dev *pdev, pm_message_t state)
{
	struct al_eth_adapter *adapter = pci_get_drvdata(pdev);

	/* Rare, slow-path transition with real behavioral consequences (WoL
	 * armed vs. full power-down) - worth a plain visible log line so an
	 * unexpected branch here (e.g. wol_config silently returning 0 when
	 * WoL was expected) shows up in dmesg instead of being silent. */
	if (al_eth_wol_config(adapter)) {
		netdev_info(adapter->netdev, "%s: WoL armed (wol=0x%x), suspending to D3 standby\n",
			    __func__, adapter->wol);
		pci_prepare_to_sleep(pdev);
	} else {
		netdev_info(adapter->netdev, "%s: no WoL requested, powering down to D3hot\n",
			    __func__);
		pci_wake_from_d3(pdev, false);
		pci_set_power_state(pdev, PCI_D3hot);
	}

	return 0;
}
#endif /* CONFIG_PM */


static struct pci_driver al_eth_pci_driver = {
	.name		= DRV_MODULE_NAME,
	.id_table	= al_eth_pci_tbl,
	.probe		= al_eth_probe,
	.remove		= al_eth_remove,
	.shutdown	= al_eth_remove,
#ifdef CONFIG_PM
	.suspend	= al_eth_suspend,
	.resume		= al_eth_resume,
#endif
};

static int __init al_eth_init(void)
{
	int rc;

	/* pr_fmt() already prefixes every pr_* call in this file with
	 * KBUILD_MODNAME - no need to also print DRV_MODULE_NAME here. */
	pr_info("loading\n");

	rc = pci_register_driver(&al_eth_pci_driver);
	if (rc)
		pr_err("failed to register pci driver (rc %d)\n", rc);

	return rc;
}

static void __exit al_eth_cleanup(void)
{
	pr_info("unloading\n");
	pci_unregister_driver(&al_eth_pci_driver);
}

module_init(al_eth_init);
module_exit(al_eth_cleanup);
