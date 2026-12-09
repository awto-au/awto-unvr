// SPDX-License-Identifier: GPL-2.0-or-later
/* alu_eth datapath core - the UDMA/EC half the 1G and 10G ports share.
 *
 * Copyright (C) 2026 Awto / Daniel Tyrrell <dan@awto.au>
 * Co-authored with Claude (Anthropic).
 *
 * Runs on the SHARED Linux HAL (modules/al_eth, staged by scripts/stage_hal.py),
 * so every fix landed there is already here. Every HAL entry point is
 * __must_check, so every return is handled.
 *
 * DMA coherency: this driver enables SMCC snoop on the eth function itself,
 * post-adapter-init - board_late_init's pass skips eth because the reset would
 * wipe it. Explicit flush/invalidate is kept as a safety net.
 */

#include <dm.h>
#include <errno.h>
#include <lmb.h>
#include <memalign.h>
#include <net.h>
#include <pci.h>
#include <stdio.h>
#include <cpu_func.h>
#include <env.h>
#include <env_callback.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <asm/io.h>
#include <dm/device_compat.h>

#include <al_hal_eth.h>
#include <al_hal_udma.h>

#include "alu_eth.h"
#include "alu_eth_core.h"

/* TX completion budget = 1.25 x (wire time + fixed DMA allowance), per frame and
 * link speed. Wire = (len + 24 preamble/FCS/IFG) * 8 / Mbps us: 1538B = 12.3us
 * @1G, 123us @100M, 1.23ms @10M, 1.23us @10G. The allowance is an unmeasured
 * estimate (#226). On expiry: log descs-left + elapsed, dump M2S, fail send. */
#define ALU_ETH_TX_WIRE_OVERHEAD	24
#define ALU_ETH_TX_DMA_ALLOW_US		10
#define ALU_ETH_TX_MARGIN_PCT		125

/* RX frame length window handed to the EC. 30 is the vendor minimum; 1518 is a
 * standard untagged frame with FCS. */
#define ALU_ETH_RX_MIN_LEN	30
#define ALU_ETH_RX_MAX_LEN	1518

/* Low DRAM for rings + buffers, shared by both ports (#90). 1MB directly below
 * TEXT_BASE: clear of loadaddr 0x02000000, where tftp/ext4load used to trample
 * the RX ring. LMB-reserved so an overlapping load is refused, not silent. */
#define ALU_ETH_DMA_LOW_BASE	0x01000000UL
#define ALU_ETH_DMA_LOW_SIZE	0x00100000UL
static uintptr_t alu_eth_dma_low_next = ALU_ETH_DMA_LOW_BASE;

/* Unit-adapter registers in this function's PCI config space. */
#define ALU_ETH_SMCC		0x110	/* GEN_CTL: SMCC sub-master 0 */
#define ALU_ETH_SMCC_BUNDLE	0x20
#define ALU_ETH_SMCC_COHERENT	0x3	/* SNOOP_OVR | SNOOP_EN */
#define ALU_ETH_SMCC_CONF_2	0x114
#define ALU_ETH_DIS_ERR_TRACK	0x100	/* SMCC_CONF_2 bit 8 */
#define ALU_ETH_APP_CONTROL	0x220	/* GEN_CTL_11: axcache */
#define ALU_ETH_APP_LO16	0x3ff
#define ALU_ETH_GEN_CTL_19	0x240	/* ROB config */
#define ALU_ETH_RD_ROB_EN	0x00000001
#define ALU_ETH_WR_ROB_EN	0x00010000
#define ALU_ETH_RD_ROB_RESET	0x00008000
#define ALU_ETH_WR_ROB_RESET	0x80000000

/* M2S engine + Q0 ring pointers, straight off BAR0. NEVER read 0x1038
 * (drtp_inc is write-only and data-aborts), nor Q0 cfg/pref/tdrbp
 * (0x1000/0x1020/0x1028..0x1030) for the same reason on this rev.
 * m2s.state nibbles: 1 = NORMAL/active, 2 = ABORT; 0 = healthy idle. */
void alu_eth_dump_tx(struct alu_eth_priv *priv, const char *tag)
{
	void __iomem *u = priv->udma_regs;

	printf("alu_eth[%s]: m2s.state=%08x tx0 drhp=%08x drtp=%08x dcp=%08x crhp=%08x qpkt=%08x\n",
	       tag, readl(u + 0x200), readl(u + 0x1034), readl(u + 0x103c),
	       readl(u + 0x1040), readl(u + 0x104c), readl(u + 0x10c0));
	/* The Linux-diff set (#253): a WORKING Linux 10G TX q0 reads
	 * status=30000000 tcrbp=0 comp_cfg=00000002, with tcrhp tracking tdcp.
	 * Offsets from struct udma_m2s_q (queue base 0x1000, block at +0x20):
	 * status 0x1024, tcrbp_low/high 0x1044/0x1048, comp_cfg 0x10a0.
	 * cfg (0x1020) is NOT readable on this rev - see the warning above. */
	printf("alu_eth[%s]: tx0 status=%08x tcrbp=%08x%08x comp_cfg=%08x\n",
	       tag, readl(u + 0x1024), readl(u + 0x1048), readl(u + 0x1044),
	       readl(u + 0x10a0));
	/* Mid-send MAC + TFW state (#253). Read HERE, not at the prompt: by then
	 * eth_halt -> al_eth_mac_stop has cleared TX_ENA|RX_ENA (HAL :2106), so a
	 * post-halt cmd_cfg says nothing about the state during the send.
	 * mac_10g.cmd_cfg +0x408 (want ..13 = TX_ENA|RX_ENA), mac_10g.status +0x440,
	 * gen.mac_10g_stat +0x924; EC tfw data/ctrl FIFO status +0xc1c/+0xc20
	 * (non-zero = packets stuck in the forwarder). One word each - a 2-word
	 * read into tfw_udma's reserved slot SError'd and reset the box. */
	{
		u8 __iomem *m = priv->mac_regs, *e = priv->ec_regs;

		printf("alu_eth[%s]: mac10g cmd_cfg=%08x status=%08x gen.10g_stat=%08x tfw fifo data=%08x ctrl=%08x\n",
		       tag, readl(m + 0x408), readl(m + 0x440), readl(m + 0x924),
		       readl(e + 0xc1c), readl(e + 0xc20));
	}
	/* EC TX packet counters (#253): tpe_in 0 = frame never entered the EC;
	 * tpe_in > 0 with tfw_out 0 = stuck in the TX path before the MAC. */
	{
		struct al_eth_ec_stats es;

		if (!al_eth_ec_stats_get(&priv->adapter, &es))
			printf("alu_eth[%s]: ec tx pkts tpe_in=%u tpe_out=%u tpm=%u tfw_in=%u tfw_out=%u\n",
			       tag, es.tpe_in_tx_pkt, es.tpe_out_tx_pkt,
			       es.tpm_tx_pkt, es.tfw_in_tx_pkt, es.tfw_out_tx_pkt);
	}
}

/* Unit-adapter AXI-master READ error attributes. addr_to = never routed to a
 * slave; comp_to = routed, no answer. Needs error tracking left ENABLED. */
#define ALU_ETH_RD_ERR_ATTR	0x1B8
#define ALU_ETH_RD_ERR_LO	0x1C8
#define ALU_ETH_RD_ERR_HI	0x1CC
#define ALU_ETH_AXI_MSTR_TO	0x1D0

static void alu_eth_dump_axi_err(struct udevice *dev)
{
	u32 attr = 0, lo = 0, hi = 0, to = 0;

	dm_pci_read_config32(dev, ALU_ETH_RD_ERR_ATTR, &attr);
	dm_pci_read_config32(dev, ALU_ETH_RD_ERR_LO, &lo);
	dm_pci_read_config32(dev, ALU_ETH_RD_ERR_HI, &hi);
	dm_pci_read_config32(dev, ALU_ETH_AXI_MSTR_TO, &to);
	printf("alu_eth[axi-rd-err]: attr=%08x addr_to=%d comp_err=%d comp_to=%d "
	       "err_blk=%d rd_parity=%d mstr_id=%u comp_stat=%u fail_addr=%08x%08x "
	       "mstr_to(rd)=%04x\n",
	       attr, !!(attr & 0x100), !!(attr & 0x200), !!(attr & 0x400),
	       !!(attr & 0x800), !!(attr & 0x1000), (attr >> 2) & 0x7, attr & 0x3,
	       hi, lo, to & 0xffff);
}

/* ---- low-DRAM allocation ---------------------------------------------- */

void *alu_eth_dma_low_alloc(size_t size)
{
	uintptr_t p = ALIGN(alu_eth_dma_low_next, ARCH_DMA_MINALIGN);
	uintptr_t end = p + ALIGN(size, ARCH_DMA_MINALIGN);
	static bool reserved;

	if (!reserved) {
		phys_addr_t base = ALU_ETH_DMA_LOW_BASE;

		if (lmb_alloc_mem(LMB_MEM_ALLOC_ADDR, 0, &base,
				  ALU_ETH_DMA_LOW_SIZE, LMB_NOOVERWRITE))
			printf("alu_eth: LMB reserve of DMA window 0x%lx+0x%lx failed\n",
			       ALU_ETH_DMA_LOW_BASE, ALU_ETH_DMA_LOW_SIZE);
		reserved = true;
	}

	if (end > ALU_ETH_DMA_LOW_BASE + ALU_ETH_DMA_LOW_SIZE)
		return NULL;
	alu_eth_dma_low_next = end;
	return (void *)p;
}

int alu_eth_bufs_alloc(struct alu_eth_priv *priv)
{
	int i;

	priv->desc_block = alu_eth_dma_low_alloc(ALU_ETH_DESC_BLOCK_SIZE);
	if (!priv->desc_block)
		return -ENOMEM;
	memset(priv->desc_block, 0, ALU_ETH_DESC_BLOCK_SIZE);

	for (i = 0; i < ALU_ETH_RX_BUFFERS; i++) {
		priv->rx_buf[i] = alu_eth_dma_low_alloc(PKTSIZE_ALIGN);
		if (!priv->rx_buf[i])
			return -ENOMEM;
	}

	priv->tx_bounce = alu_eth_dma_low_alloc(PKTSIZE_ALIGN);
	return priv->tx_bounce ? 0 : -ENOMEM;
}

/* ---- cache maintenance ------------------------------------------------- */

void alu_eth_cache_flush(void *p, size_t len)
{
	uintptr_t s = rounddown((uintptr_t)p, ARCH_DMA_MINALIGN);
	uintptr_t e = roundup((uintptr_t)p + len, ARCH_DMA_MINALIGN);

	flush_dcache_range(s, e);
}

void alu_eth_cache_inval(void *p, size_t len)
{
	uintptr_t s = rounddown((uintptr_t)p, ARCH_DMA_MINALIGN);
	uintptr_t e = roundup((uintptr_t)p + len, ARCH_DMA_MINALIGN);

	invalidate_dcache_range(s, e);
}

/* ---- unit adapter ------------------------------------------------------ */

void alu_eth_unit_adapter_setup(struct udevice *dev, bool err_track)
{
	u32 v;
	int i;

	/* Coherent AXI master on all four sub-masters, plus axcache.
	 *
	 * DO NOT re-test this group against a reference to chase #253. Snoop has
	 * been tested 5x (added, removed, swept 0/1/3, setpci-diffed against a
	 * working Linux, bundles 1-3 unwritten) and never changed the failure.
	 * The 1G and 10G program BYTE-IDENTICAL values here and one works, so
	 * this cannot be the discriminator. docs/eth-uboot-tx-ruled-out.md */
	dm_pci_read_config32(dev, ALU_ETH_SMCC, &v);
	v |= ALU_ETH_SMCC_COHERENT;
	dm_pci_write_config32(dev, ALU_ETH_SMCC, v);
	for (i = 1; i < 4; i++)
		dm_pci_write_config32(dev, ALU_ETH_SMCC + i * ALU_ETH_SMCC_BUNDLE, v);

	dm_pci_read_config32(dev, ALU_ETH_APP_CONTROL, &v);
	v = (v & 0xffff0000) | ALU_ETH_APP_LO16;
	dm_pci_write_config32(dev, ALU_ETH_APP_CONTROL, v);

	/* Error tracking latches the attributes a failed M2S read leaves behind
	 * (alu_eth_dump_axi_err). Stock disables it. */
	dm_pci_read_config32(dev, ALU_ETH_SMCC_CONF_2, &v);
	if (err_track)
		v &= ~ALU_ETH_DIS_ERR_TRACK;
	else
		v |= ALU_ETH_DIS_ERR_TRACK;
	dm_pci_write_config32(dev, ALU_ETH_SMCC_CONF_2, v);

	/* Reset both ROBs, then enable read + write ROB. */
	dm_pci_read_config32(dev, ALU_ETH_GEN_CTL_19, &v);
	v |= ALU_ETH_RD_ROB_RESET | ALU_ETH_WR_ROB_RESET;
	dm_pci_write_config32(dev, ALU_ETH_GEN_CTL_19, v);
	v &= ~(ALU_ETH_RD_ROB_RESET | ALU_ETH_WR_ROB_RESET);
	dm_pci_write_config32(dev, ALU_ETH_GEN_CTL_19, v);
	v |= ALU_ETH_RD_ROB_EN | ALU_ETH_WR_ROB_EN;
	dm_pci_write_config32(dev, ALU_ETH_GEN_CTL_19, v);
}

/* ---- FLR ---------------------------------------------------------------- */

static int alu_eth_cfg_read(void *handle, int where, uint32_t *val)
{
	return dm_pci_read_config32((struct udevice *)handle, where, val);
}

static int alu_eth_cfg_write(void *handle, int where, uint32_t val)
{
	return dm_pci_write_config32((struct udevice *)handle, where, val);
}

/* Raw al_eth_flr_rmn() WIPES the MAC scratchpad board params and the EC MAC
 * filter (#253). This wrapper saves and restores both, as Linux's
 * al_eth_function_reset() does. Per-port because the 1G path passes traffic
 * today with no FLR at all - see priv->want_flr. */
static int alu_eth_flr(struct udevice *dev, struct alu_eth_priv *priv)
{
	if (!priv->want_flr || priv->hw_cfg_done)
		return 0;

	return al_eth_flr_rmn_restore_params(alu_eth_cfg_read, alu_eth_cfg_write,
					     dev, priv->mac_regs, priv->ec_regs,
					     1);
}

/* ---- bring-up ----------------------------------------------------------- */

/* `cdesc_slot` < 0 means no completion ring, which is what TX wants.
 *
 * Linux, whose 10G TX runs at line rate, passes cdesc_base = NULL for TX -
 * "completion queue not used for tx" (modules/al_eth/al_eth_main.c:3073); only
 * RX gets a ring (:3195). A NULL base makes the HAL set
 * AL_UDMA_Q_FLAGS_NO_COMP_UPDATE, which CLEARS EN_COMP_RING_UPDATE in comp_cfg,
 * telling the hardware not to write completion descriptors to memory at all.
 * Measured on a working Linux 10G: comp_cfg=00000002, tcrbp=0, tcrhp tracking
 * tdcp. Ours read comp_cfg=00000003, tcrbp=02002800, tcrhp stuck (#253).
 *
 * `crhp` still advances without the ring: al_udma_cdesc_get_all() reads it as a
 * REGISTER (al_hal_udma.h:628) and, unlike al_udma_cdesc_packet_get(), does not
 * assert against NO_COMP_UPDATE. The ring only held descriptor content, which
 * the TX path never reads. */
static void alu_eth_q_params(struct al_udma_q_params *p, uintptr_t base,
			     unsigned int sdesc_slot, int cdesc_slot,
			     u8 rev_id)
{
	uintptr_t sdesc = base + sdesc_slot * ALU_ETH_Q_DESCS_SIZE;

	memset(p, 0, sizeof(*p));
	p->size = ALU_ETH_DESCS_PER_Q;
	p->cdesc_size = ALU_ETH_CDESC_SIZE;
	p->adapter_rev_id = rev_id;
	p->desc_base = (union al_udma_desc *)sdesc;
	p->desc_phy_base = sdesc;

	if (cdesc_slot < 0)
		return;

	p->cdesc_base = (uint8_t *)(base + cdesc_slot * ALU_ETH_Q_DESCS_SIZE);
	p->cdesc_phy_base = base + cdesc_slot * ALU_ETH_Q_DESCS_SIZE;
	memset(p->cdesc_base, 0, ALU_ETH_Q_DESCS_SIZE);
}

/* Both the initial priming and every recycle use these flags. A recycled buffer
 * that dropped NO_SNOOP would be written back through a different path than the
 * one our invalidate assumes. */
#define ALU_ETH_RX_FLAGS	(AL_ETH_RX_FLAGS_INT | AL_ETH_RX_FLAGS_NO_SNOOP)

static int alu_eth_rx_ring_prime(struct udevice *dev,
				 struct alu_eth_priv *priv)
{
	int i, rc;

	priv->rx_head = 0;
	for (i = 0; i < ALU_ETH_RX_BUFFERS; i++) {
		struct al_buf buf = {
			.addr = (al_phys_addr_t)(uintptr_t)priv->rx_buf[i],
			.len = PKTSIZE_ALIGN,
		};

		rc = al_eth_rx_buffer_add(priv->rx_q, &buf, ALU_ETH_RX_FLAGS,
					  NULL);
		if (rc) {
			dev_err(dev, "rx_buffer_add[%d] failed: %d\n", i, rc);
			return rc;
		}
	}

	/* RX buffers are about to be DMA-written: drop stale dirty lines, and
	 * publish the descriptors BEFORE the doorbell. */
	for (i = 0; i < ALU_ETH_RX_BUFFERS; i++)
		alu_eth_cache_inval(priv->rx_buf[i], PKTSIZE_ALIGN);
	alu_eth_cache_flush(priv->desc_block, ALU_ETH_DESC_BLOCK_SIZE);
	al_eth_rx_buffer_action(priv->rx_q, ALU_ETH_RX_BUFFERS);

	return 0;
}

int alu_eth_core_init(struct udevice *dev, struct alu_eth_priv *priv)
{
	uintptr_t base = (uintptr_t)priv->desc_block;
	struct al_eth_adapter_params ap;
	struct al_udma_q_params txp, rxp;
	u8 rev_id;
	int rc;

	priv->regdumped = false;

	/* The HAL branches on rev_id: the 10G function is PCI rev 3 (1G: rev 2) and
	 * rev 3 gets the MAC<->EC async FIFO bring-up. Hardcoding 2 left TX packets
	 * parked in the EC forwarder (#407). */
	dm_pci_read_config8(dev, PCI_REVISION_ID, &rev_id);
	priv->rev_id = rev_id;
	if (rev_id < AL_ETH_REV_ID_2 || rev_id > AL_ETH_REV_ID_3) {
		dev_err(dev, "unsupported eth rev_id %u\n", rev_id);
		return -ENODEV;
	}

	rc = alu_eth_flr(dev, priv);
	if (rc) {
		dev_err(dev, "FLR failed: %d\n", rc);
		return rc;
	}

	memset(&ap, 0, sizeof(ap));
	ap.rev_id = rev_id;
	ap.udma_id = 0;
	ap.enable_rx_parser = 0;
	ap.udma_regs_base = priv->udma_regs;
	ap.ec_regs_base = priv->ec_regs;
	ap.mac_regs_base = priv->mac_regs;
	ap.name = priv->name;
	/* HSSP group D lane 0 for the 10G port; unused at RGMII. The DT is
	 * hardware-of-record here - stock's code default (3 - port) is wrong for
	 * this board and cost an SError (eac280a). */
	ap.serdes_lane = 0;

	rc = al_eth_adapter_init(&priv->adapter, &ap);
	if (rc) {
		dev_err(dev, "al_eth_adapter_init failed: %d\n", rc);
		return rc;
	}

	/* From here a failed start() leaves a live engine; stop() must still run. */
	priv->engine_up = true;

	al_eth_regdump(&priv->adapter, "after_adapter_init");
	/* adapter_init resets SMCC to 0, so snoop/ROB come after it. Error
	 * tracking stays on: it is the only latch for a failed M2S read. */
	alu_eth_unit_adapter_setup(dev, true);

	alu_eth_q_params(&txp, base, 0, -1, rev_id);	/* TX: no completion ring, as Linux */
	alu_eth_q_params(&rxp, base, 2, 3, rev_id);

	/* al_eth_queue_enable() is a HAL stub that always returns -EPERM; the
	 * queue is live after queue_config(). The old glue called it and
	 * discarded the result, so the no-op was invisible. */
	rc = al_eth_queue_config(&priv->adapter, UDMA_TX, 0, &txp);
	if (!rc)
		rc = al_eth_queue_config(&priv->adapter, UDMA_RX, 0, &rxp);
	if (rc) {
		dev_err(dev, "queue config failed: %d\n", rc);
		return rc;
	}

	rc = al_udma_q_handle_get(&priv->adapter.tx_udma, 0, &priv->tx_q);
	if (!rc)
		rc = al_udma_q_handle_get(&priv->adapter.rx_udma, 0, &priv->rx_q);
	if (rc) {
		dev_err(dev, "udma_q_handle_get failed: %d\n", rc);
		return rc;
	}

	/* Steer RX to UDMA0/Q0. Without it the EC drops every frame before the
	 * S2M ring - TX goes out, replies never arrive (#234). */
	rc = alu_eth_rxfwd_config(&priv->adapter);
	if (rc) {
		dev_err(dev, "rx forwarding config failed: %d\n", rc);
		return rc;
	}

	/* No al_eth_mac_link_config: stock skips it for external-PHY RGMII (the
	 * AR8033 drives the link and the MAC follows via RGMII in-band) and the
	 * 10G speed is fixed by the SerDes/PCS. Forcing it wedged the UDMA TX. */
	/* Once per boot: re-running it (PCS reset, mux/clk writes) glitches TX, the
	 * upstream switch re-converges for ~4.5 s and tftp stalls on its 5 s timeout (#408). */
	if (!priv->hw_cfg_done) {
		rc = al_eth_mac_config(&priv->adapter, priv->mac_mode);
		if (rc) {
			dev_err(dev, "al_eth_mac_config failed: %d\n", rc);
			return rc;
		}
	}

	al_eth_regdump(&priv->adapter, "after_mac_config");
	rc = al_eth_rx_pkt_limit_config(&priv->adapter, ALU_ETH_RX_MIN_LEN,
					ALU_ETH_RX_MAX_LEN);
	if (rc) {
		dev_err(dev, "rx_pkt_limit_config failed: %d\n", rc);
		return rc;
	}

	rc = alu_eth_rx_ring_prime(dev, priv);
	if (rc)
		return rc;

	/* The MAC's TX/RX enable can fail on its own; kicking the UDMA at a MAC
	 * that never enabled transmit consumes descriptors and posts no
	 * completion, which reads as a TX hang. */
	rc = al_eth_mac_start(&priv->adapter);
	if (rc) {
		dev_err(dev, "al_eth_mac_start failed: %d\n", rc);
		return rc;
	}

	al_eth_regdump(&priv->adapter, "after_mac_start");
	priv->hw_cfg_done = true;
	return 0;
}

/* ---- ethact rotation notice (#254, #227, #170) ------------------------- */

/* A failed start() makes eth_init() silently rotate ethact to the next NIC.
 * start() records the failure; the ethact callback announces the switch. */
static char alu_eth_failed[16];

int alu_eth_start_result(struct udevice *dev, int rc)
{
	const char *rotate = env_get("ethrotate");

	if (!rc) {
		alu_eth_failed[0] = '\0';
		return rc;
	}

	/* eth_init() never calls stop() for a start() that failed, so quiesce
	 * the engine here or the next start() meets a live UDMA (#254). */
	alu_eth_core_stop(dev);

	if (!rotate || strcmp(rotate, "no"))
		strlcpy(alu_eth_failed, dev->name, sizeof(alu_eth_failed));
	return rc;
}

static int on_ethact(const char *name, const char *value, enum env_op op,
		     int flags)
{
	if (alu_eth_failed[0] && value && strcmp(value, alu_eth_failed)) {
		printf("\n>>> ETHACT ROTATED: %s FAILED TO START, now using %s."
		       " This transfer runs on %s, NOT %s. <<<\n\n",
		       alu_eth_failed, value, value, alu_eth_failed);
		alu_eth_failed[0] = '\0';
	}
	return 0;
}
U_BOOT_ENV_CALLBACK(ethact, on_ethact);

/* ---- eth_ops ------------------------------------------------------------ */

int alu_eth_core_send(struct udevice *dev, void *packet, int length)
{
	struct alu_eth_priv *priv = dev_get_priv(dev);
	struct al_eth_pkt pkt;
	int ndesc, done;
	unsigned int mbps;
	unsigned long wire_us, limit_us, start_us, elapsed_us;

	memset(&pkt, 0, sizeof(pkt));
	pkt.num_of_bufs = 1;
	/* NO_SNOOP: descriptor + buffer read as plain DRAM reads rather than
	 * snoop reads.
	 *
	 * CONTRADICTS alu_eth_unit_adapter_setup() above, which enables snoop on
	 * all four sub-masters, and al_dma dropped NO_SNOOP as a hardware fact
	 * (#23, 3b2b44a). Likely cargo from the d69b711 -> d4f176a thrash, never
	 * re-tested since the 0x2222-ABORT model collapsed.
	 * docs/eth-uboot-tx-ruled-out.md */
	pkt.flags = AL_ETH_TX_FLAGS_NO_SNOOP;

	/* The caller's packet is in U-Boot's high heap, which the al_udma master
	 * cannot reach; bounce it through the low window. */
	if (length > PKTSIZE_ALIGN)
		length = PKTSIZE_ALIGN;
	memcpy(priv->tx_bounce, packet, length);
	pkt.bufs[0].addr = (al_phys_addr_t)(uintptr_t)priv->tx_bounce;
	pkt.bufs[0].len = length;

	ndesc = al_eth_tx_pkt_prepare(priv->tx_q, &pkt);
	if (!ndesc) {
		dev_err(dev, "tx_pkt_prepare produced 0 descriptors\n");
		return -EIO;
	}

	alu_eth_cache_flush(priv->tx_bounce, length);
	alu_eth_cache_flush(priv->desc_block, ALU_ETH_DESC_BLOCK_SIZE);
	al_eth_tx_dma_action(priv->tx_q, ndesc);

	mbps = priv->link_mbps ? priv->link_mbps : 10;	/* unknown: slowest */
	wire_us = DIV_ROUND_UP((length + ALU_ETH_TX_WIRE_OVERHEAD) * 8, mbps);
	limit_us = (wire_us + ALU_ETH_TX_DMA_ALLOW_US) * ALU_ETH_TX_MARGIN_PCT / 100;
	start_us = timer_get_us();

	while (ndesc) {
		alu_eth_cache_inval(priv->desc_block, ALU_ETH_DESC_BLOCK_SIZE);
		done = al_eth_comp_tx_get(priv->tx_q);
		ndesc -= done;
		if (!ndesc)
			break;
		elapsed_us = timer_get_us() - start_us;
		if (elapsed_us >= limit_us) {
			dev_err(dev, "TX completion timeout: %d descs left after %lu us (limit %lu us, %uB @ %u Mbps)\n",
				ndesc, elapsed_us, limit_us, length, mbps);
			alu_eth_dump_tx(priv, "timeout");
			alu_eth_dump_axi_err(dev);
			if (!priv->regdumped) {
				priv->regdumped = true;
				al_eth_regdump(&priv->adapter, "tx_timeout");
			}
			return -ETIMEDOUT;
		}
		udelay(1);
	}

	return 0;
}

int alu_eth_core_recv(struct udevice *dev, int flags, uchar **packetp)
{
	struct alu_eth_priv *priv = dev_get_priv(dev);
	struct al_eth_pkt pkt;
	int ndesc;

	memset(&pkt, 0, sizeof(pkt));
	alu_eth_cache_inval(priv->desc_block, ALU_ETH_DESC_BLOCK_SIZE);

	ndesc = al_eth_pkt_rx(priv->rx_q, &pkt);
	if (!ndesc)
		return -EAGAIN;

	/* Invalidate after the completion is seen: a line prefetched before it holds
	 * the buffer's previous packet. */
	alu_eth_cache_inval(priv->rx_buf[priv->rx_head], PKTSIZE_ALIGN);

	if (pkt.flags & AL_ETH_RX_ERROR) {
		alu_eth_core_free_pkt(dev, NULL, 0);	/* recycle, drop */
		return -EIO;
	}

	*packetp = priv->rx_buf[priv->rx_head];
	return pkt.bufs[0].len;
}

int alu_eth_core_free_pkt(struct udevice *dev, uchar *packet, int length)
{
	struct alu_eth_priv *priv = dev_get_priv(dev);
	struct al_buf buf;
	int rc;

	buf.addr = (al_phys_addr_t)(uintptr_t)priv->rx_buf[priv->rx_head];
	buf.len = PKTSIZE_ALIGN;

	/* About to be DMA-written again: drop stale lines before re-posting. */
	alu_eth_cache_inval(priv->rx_buf[priv->rx_head], PKTSIZE_ALIGN);

	rc = al_eth_rx_buffer_add(priv->rx_q, &buf, ALU_ETH_RX_FLAGS, NULL);
	if (rc) {
		dev_err(dev, "rx_buffer_add (recycle) failed: %d\n", rc);
		return rc;
	}

	/* Descriptor visible before the doorbell: the engine prefetches on tail update. */
	alu_eth_cache_flush(priv->desc_block, ALU_ETH_DESC_BLOCK_SIZE);
	al_eth_rx_buffer_action(priv->rx_q, 1);

	if (++priv->rx_head == ALU_ETH_RX_BUFFERS)
		priv->rx_head = 0;
	return 0;
}

void alu_eth_core_stop(struct udevice *dev)
{
	struct alu_eth_priv *priv = dev_get_priv(dev);
	int rc;

	/* Not `started`: a start() that failed after adapter_init (no link, PHY
	 * error, MAC start) left the engine and MAC running (#254). */
	if (!priv->engine_up)
		return;

	rc = al_eth_mac_stop(&priv->adapter);
	if (rc)
		dev_err(dev, "al_eth_mac_stop failed: %d\n", rc);

	udelay(100);	/* Linux al_eth_hw_stop(): MAC FIFO (~10KB) drains to memory */

	/* Order is Linux's al_eth_hw_stop(): queue reset (stops prefetch and
	 * scheduler, zeroes crhp/dcp) BEFORE the UDMA DISABLE. DISABLE waits for
	 * IDLE and a queue still prefetching reads busy (m2s.state 0x1000), so
	 * DISABLE-first timed out with -110 and left the engine live (#254). */
	if (priv->tx_q && priv->tx_q->q_regs && al_udma_q_reset(priv->tx_q))
		dev_err(dev, "tx queue reset failed\n");
	if (priv->rx_q && priv->rx_q->q_regs && al_udma_q_reset(priv->rx_q))
		dev_err(dev, "rx queue reset failed\n");

	rc = al_eth_adapter_stop(&priv->adapter);
	if (rc)
		dev_err(dev, "al_eth_adapter_stop failed: %d\n", rc);

	priv->engine_up = false;
	priv->started = false;
}

int alu_eth_core_write_hwaddr(struct udevice *dev)
{
	struct alu_eth_priv *priv = dev_get_priv(dev);
	struct eth_pdata *pdata = dev_get_plat(dev);

	return al_eth_mac_addr_store(priv->ec_regs, 0, pdata->enetaddr);
}

/* Per-unit MAC from the SPI-NOR identity blob. The eth uclass calls this when
 * env carries no ethaddr (#89); probe already committed the same value to the
 * EC filter. */
int alu_eth_core_read_rom_hwaddr(struct udevice *dev)
{
	struct alu_eth_priv *priv = dev_get_priv(dev);
	struct eth_pdata *pdata = dev_get_plat(dev);
	int rc = alu_eth_hwaddr_get(priv->port, pdata->enetaddr);

	if (rc)
		dev_dbg(dev, "no MAC from NOR: %d\n", rc);
	return rc;
}
