// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Alpine V2 SoC error interrupts: NB service (SPI 96-99) and PBS IOFIC (SPI 0).
 *
 * - Logs (ratelimited), clears and counts the causes the vendor err_events service
 *   takes by interrupt; nothing in mainline reads them (#415, for #414).
 * - Vendor flow: UBNT 4.1.37 drivers/soc/alpine/alpine_fabric.c (NB chained handler),
 *   delroth-alpine_hal services/err_events/al_err_events_{sys,io}_fabric.c.
 * - debugfs: /sys/kernel/debug/al_soc_err/{status,pbs_inject}.
 *
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/debugfs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

/*
 * NB service registers: struct al_nb_regs in
 * uboot-port/board/annapurna/alpine/al_ddr/al_hal_nb_regs_v1_v2.h (same file in delroth-alpine_hal).
 * Cause registers: write 0 clears, 1 no effect (al_sys_fabric_int_clear/error_int_clear callers pass ~bits).
 */
#define NB_INT_CAUSE		0x10	/* global.nb_int_cause */
#define NB_SB_POS_LOG1		0x84	/* [7:0] addr_hi, [16:8] req id, [18:17] bresp, [31] valid */
#define NB_SB_POS_LOG0		0x88	/* addr_low */
#define NB_MSIX_ERR_LOG		0x90	/* [30:0] msix addr, [31] valid */
#define NB_ERR_CAUSE		0x94
#define NB_ERR_MASK		0x98	/* 1 = deliver to nb_int_cause bit 23 */
#define NB_CPUN(n)		(0x2000 + (n) * 0x100)	/* cpun_config_status[n] */
#define NB_LOCAL_CAUSE_MASK(n)	(NB_CPUN(n) + 0x08)	/* drives SPI 96 + n */
#define NB_SEI_CAUSE_MASK(n)	(NB_CPUN(n) + 0x14)	/* nSEI (SError) request; logged only */
#define NB_VERSION		0x4400
#define NB_VERSION_MAJOR	GENMASK(15, 8)
#define NB_INSTANCES		4	/* AL_FABRIC_INSTANCE_N, UBNT include/soc/alpine/alpine_fabric.h */

/* nb_int_cause bits (NB_GLOBAL_NB_INT_CAUSE_*) */
#define NB_AXIERR		BIT(16)
#define NB_INTERR		BIT(17)
#define NB_ACF_ERR		BIT(18)
#define NB_ECC_CORR		BIT(19)
#define NB_ECC_UNCORR		BIT(20)
#define NB_MCTL_PARITY		BIT(21)
#define NB_ERR_CAUSE_SUM	BIT(23)
#define NB_SB_POS_ERR		BIT(24)
/* Level-type cause bits, NB_GLOBAL_NB_INT_CAUSE_LEVEL_IRQ_MASK (UBNT include/soc/alpine/al_hal_nb_regs.h) */
#define NB_LEVEL_MASK		0x3D803000

/*
 * Vendor err_events V2 interrupt-mode fields (al_err_events_sys_fabric_fields + L2 uncorrectable).
 * ECC_CORR stays masked: vendor polls it, mainline al_mc_edac polls the MC.
 */
#define NB_UNMASK_DEFAULT	(NB_AXIERR | NB_INTERR | NB_ACF_ERR | NB_ECC_UNCORR | \
				 NB_MCTL_PARITY | NB_ERR_CAUSE_SUM | NB_SB_POS_ERR)

/*
 * error_cause bits (NB_GLOBAL_ERROR_CAUSE_*); vendor unmasks MSIX + LOCAL_GIC (sys_fabric_ints_enable).
 * We also take the SB parity bits: quiet since awto-uboot turns on PCIe AXI parity generation (#416).
 */
#define NB_EC_MSIX_ERR		BIT(2)
#define NB_EC_SB_PERR		(BIT(4) | BIT(5) | BIT(6))
#define NB_EC_LOCAL_GIC_ECC	BIT(7)
#define NB_EC_UNMASK_DEFAULT	(NB_EC_MSIX_ERR | NB_EC_SB_PERR | NB_EC_LOCAL_GIC_ECC)

/* RMN 10628: V2 log_1 read may not clear the cause; vendor re-reads up to 1000x (al_sys_fabric_sb_pos_info_get_and_clear) */
#define SB_POS_CLEAR_TRIES	1000

/*
 * PBS IOFIC group A at PBS + 0x300 (modules/al_hal/al_hal_pbs_regs.h iofic_base, V1/V2;
 * delroth include/pbs/al_hal_pbs_iofic.h). Group ctrl layout: modules/al_hal/al_hal_iofic_regs.h.
 */
#define PBS_IOFIC		0x300
#define IOFIC_CAUSE		0x00	/* write 0 clears */
#define IOFIC_CAUSE_SET		0x08	/* write 1 sets: software-raised interrupt */
#define IOFIC_MASK		0x10	/* 1 = masked */
#define IOFIC_MASK_CLEAR	0x18	/* write 0 unmasks, 1 no effect */
#define IOFIC_CONTROL		0x28
#define IOFIC_CTRL_MASK_MSI_X	BIT(5)	/* vendor pbs_ints_enable config */

/* AL_PBS_IOFIC_INT_ID_* errors the vendor PBS err_events module takes (al_err_events_pbs_fields) */
#define PBS_UNMASK_DEFAULT	(BIT(2) | BIT(3) | BIT(4) | BIT(5) | BIT(19) | BIT(20))

static uint nb_unmask = NB_UNMASK_DEFAULT;
module_param(nb_unmask, uint, 0444);
MODULE_PARM_DESC(nb_unmask, "nb_int_cause bits unmasked on SPI 96 (cpu0 local cause)");
static uint nb_err_unmask = NB_EC_UNMASK_DEFAULT;
module_param(nb_err_unmask, uint, 0444);
MODULE_PARM_DESC(nb_err_unmask, "error_cause bits routed to nb_int_cause bit 23");
static uint pbs_unmask = PBS_UNMASK_DEFAULT;
module_param(pbs_unmask, uint, 0444);
MODULE_PARM_DESC(pbs_unmask, "PBS IOFIC group A bits unmasked on SPI 0");

static const char * const nb_cause_names[32] = {
	[0] = "ncti0", [1] = "ncti1", [2] = "ncti2", [3] = "ncti3",
	[4] = "commrx0", [5] = "commrx1", [6] = "commrx2", [7] = "commrx3",
	[8] = "commtx0", [9] = "commtx1", [10] = "commtx2", [11] = "commtx3",
	[16] = "cpu_axierrirq", [17] = "cpu_interrirq", [18] = "acf_errorirq",
	[19] = "mctl_ecc_corr", [20] = "mctl_ecc_uncorr", [21] = "mctl_parity",
	[22] = "mctl_wdataram_par", [23] = "err_cause_sum", [24] = "sb_pos_err",
	[26] = "wr_log_fifo_wrap", [27] = "wr_log_fifo_full",
	[28] = "wr_log_fifo_wrap_1", [29] = "wr_log_fifo_full_1",
	[30] = "pcie_rd_log_set_0", [31] = "pcie_rd_log_set_1",
};

static const char * const nb_err_names[32] = {
	[2] = "msix_err_int", [3] = "coresight_ts_overflow", [4] = "sb0_wrdata_perr",
	[5] = "sb1_wrdata_perr", [6] = "sb_slv_rdata_perr", [7] = "local_gic_ecc_fatal",
	[8] = "sb_pos_err", [9] = "acf_errorirq", [10] = "cpu_axierrirq",
	[12] = "cpu_interrirq", [14] = "ddr_cause_sum",
};

static const char * const pbs_cause_names[32] = {
	[2] = "bootrom_parity", [3] = "ufc_parity", [4] = "apb_pready_no_psel",
	[5] = "apb_double_pready", [6] = "thermal_result", [7] = "thermal_high",
	[8] = "thermal_low", [9] = "pll_sb", [10] = "pll_nb", [11] = "pll_cpu",
	[19] = "tdm_tx_parity", [20] = "tdm_rx_parity",
};

struct al_soc_err {
	spinlock_t lock;		/* cause-register RMW and counters */
	struct dentry *dir;

	void __iomem *nb;
	int nb_irq[NB_INSTANCES];
	u32 nb_irq_count[NB_INSTANCES];
	u32 nb_count[32];		/* per nb_int_cause bit */
	u32 nb_err_count[32];		/* per error_cause bit */
	u32 nb_guard_masked;		/* level bits masked because they would not clear */
	u32 nb_orig_local[NB_INSTANCES], nb_orig_err_mask;
	u32 nb_probe_cause, nb_probe_err, nb_probe_sei[NB_INSTANCES];
	u32 sb_pos_log0, sb_pos_log1, sb_pos_giveup, msix_log;

	void __iomem *pbs;
	int pbs_irq;
	u32 pbs_irq_count;
	u32 pbs_count[32];
	u32 pbs_guard_masked;
	u32 pbs_orig_mask, pbs_orig_ctrl, pbs_probe_cause;
	struct dentry *pbs_inject;
};

static struct al_soc_err st = { .lock = __SPIN_LOCK_UNLOCKED(st.lock) };

static void count_bits(u32 *counts, u32 bits)
{
	unsigned long b = bits;
	int i;

	for_each_set_bit(i, &b, 32)
		counts[i]++;
}

static void log_bits(const char *what, const char * const *names, u32 bits)
{
	unsigned long b = bits;
	int i;

	for_each_set_bit(i, &b, 32) {
		if (names[i])
			pr_err_ratelimited("al_soc_err: %s: %s\n", what, names[i]);
		else
			pr_err_ratelimited("al_soc_err: %s: bit%d\n", what, i);
	}
}

/* SB PoS error log read-and-clear, as al_sys_fabric_sb_pos_info_get_and_clear() */
static void nb_sb_pos(void)
{
	u32 lo = readl(st.nb + NB_SB_POS_LOG0);
	u32 hi = readl(st.nb + NB_SB_POS_LOG1);	/* this read clears the interrupt */
	int i;

	for (i = 0; i < SB_POS_CLEAR_TRIES; i++) {
		if (!(readl(st.nb + NB_INT_CAUSE) & NB_SB_POS_ERR))
			break;
		readl(st.nb + NB_SB_POS_LOG1);
	}
	if (i == SB_POS_CLEAR_TRIES) {
		st.sb_pos_giveup++;
		pr_err_ratelimited("al_soc_err: sb_pos_err: cause still set after %d log_1 reads\n", i);
	}
	st.sb_pos_log0 = lo;
	st.sb_pos_log1 = hi;
	pr_err_ratelimited("al_soc_err: sb_pos_err: addr 0x%llx req_id 0x%lx bresp %lu (%s) valid %u\n",
			    ((u64)(hi & GENMASK(7, 0)) << 32) | lo,
			    FIELD_GET(GENMASK(16, 8), hi), FIELD_GET(GENMASK(18, 17), hi),
			    FIELD_GET(GENMASK(18, 17), hi) == 2 ? "slave error" : "decode error",
			    !!(hi & BIT(31)));
	if (hi & BIT(31))
		writel(0, st.nb + NB_SB_POS_LOG1);	/* re-arm capture */
}

static irqreturn_t nb_isr(int irq, void *data)
{
	unsigned int idx = (uintptr_t)data;
	u32 mask, pending, ec, stuck;
	unsigned long flags;

	spin_lock_irqsave(&st.lock, flags);
	if (!st.nb) {
		spin_unlock_irqrestore(&st.lock, flags);
		return IRQ_NONE;
	}
	st.nb_irq_count[idx]++;
	mask = readl(st.nb + NB_LOCAL_CAUSE_MASK(idx));
	pending = readl(st.nb + NB_INT_CAUSE) & mask;
	if (!pending) {
		spin_unlock_irqrestore(&st.lock, flags);
		return IRQ_NONE;
	}
	count_bits(st.nb_count, pending);

	/* edge bits first, then sources, then level bits: alpine_fabric.c sf_irq_handler order */
	writel(~(pending & ~NB_LEVEL_MASK), st.nb + NB_INT_CAUSE);
	pr_err_ratelimited("al_soc_err: nb spi%u cause 0x%08x (mask 0x%08x) on cpu%d\n",
			   96 + idx, pending, mask, raw_smp_processor_id());
	log_bits("nb", nb_cause_names, pending);

	if (pending & NB_SB_POS_ERR)
		nb_sb_pos();
	if (pending & NB_ERR_CAUSE_SUM) {
		ec = readl(st.nb + NB_ERR_CAUSE) & readl(st.nb + NB_ERR_MASK);
		count_bits(st.nb_err_count, ec);
		if (ec & NB_EC_MSIX_ERR)
			st.msix_log = readl(st.nb + NB_MSIX_ERR_LOG);
		writel(~ec, st.nb + NB_ERR_CAUSE);
		pr_err_ratelimited("al_soc_err: nb error_cause 0x%08x msix_log 0x%08x\n",
				   ec, st.msix_log);
		log_bits("nb error_cause", nb_err_names, ec);
	}
	writel(~(pending & NB_LEVEL_MASK), st.nb + NB_INT_CAUSE);

	/* A level bit whose source we could not clear would storm: mask it on this line. */
	stuck = readl(st.nb + NB_INT_CAUSE) & pending & NB_LEVEL_MASK;
	if (stuck) {
		writel(mask & ~stuck, st.nb + NB_LOCAL_CAUSE_MASK(idx));
		st.nb_guard_masked |= stuck;
	}
	spin_unlock_irqrestore(&st.lock, flags);
	if (stuck)
		pr_err("al_soc_err: nb spi%u: 0x%08x would not clear, masked\n", 96 + idx, stuck);
	return IRQ_HANDLED;
}

static irqreturn_t pbs_isr(int irq, void *data)
{
	void __iomem *g;
	u32 pending, stuck;
	unsigned long flags;

	spin_lock_irqsave(&st.lock, flags);
	if (!st.pbs) {
		spin_unlock_irqrestore(&st.lock, flags);
		return IRQ_NONE;
	}
	g = st.pbs + PBS_IOFIC;
	st.pbs_irq_count++;
	pending = readl(g + IOFIC_CAUSE) & ~readl(g + IOFIC_MASK);
	if (!pending) {
		spin_unlock_irqrestore(&st.lock, flags);
		return IRQ_NONE;
	}
	count_bits(st.pbs_count, pending);
	writel(~pending, g + IOFIC_CAUSE);	/* al_iofic_clear_cause() */
	/* Set-on-level (no SET_ON_POSEDGE): a held source re-sets the cause at once. */
	stuck = readl(g + IOFIC_CAUSE) & pending;
	if (stuck) {
		writel(readl(g + IOFIC_MASK) | stuck, g + IOFIC_MASK);	/* al_iofic_mask() */
		st.pbs_guard_masked |= stuck;
	}
	spin_unlock_irqrestore(&st.lock, flags);

	pr_err_ratelimited("al_soc_err: pbs cause 0x%08x on cpu%d\n", pending, raw_smp_processor_id());
	log_bits("pbs", pbs_cause_names, pending);
	if (stuck)
		pr_err("al_soc_err: pbs 0x%08x would not clear, masked\n", stuck);
	return IRQ_HANDLED;
}

static void seq_counts(struct seq_file *s, const char *what, const char * const *names,
		       const u32 *counts)
{
	int i;

	for (i = 0; i < 32; i++) {
		if (!counts[i])
			continue;
		if (names[i])
			seq_printf(s, "  %s %s: %u\n", what, names[i], counts[i]);
		else
			seq_printf(s, "  %s bit%d: %u\n", what, i, counts[i]);
	}
}

static int status_show(struct seq_file *s, void *unused)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&st.lock, flags);	/* remove() clears st.nb/st.pbs under it */
	if (st.nb) {
		seq_printf(s, "nb: version 0x%08x\n", readl(st.nb + NB_VERSION));
		seq_printf(s, "nb: at probe cause 0x%08x error_cause 0x%08x\n",
			   st.nb_probe_cause, st.nb_probe_err);
		seq_printf(s, "nb: now cause 0x%08x error_cause 0x%08x error_mask 0x%08x\n",
			   readl(st.nb + NB_INT_CAUSE), readl(st.nb + NB_ERR_CAUSE),
			   readl(st.nb + NB_ERR_MASK));
		for (i = 0; i < NB_INSTANCES; i++)
			seq_printf(s, "nb: spi%d irq %d fired %u local_mask 0x%08x (orig 0x%08x) sei_mask 0x%08x (probe 0x%08x)\n",
				   96 + i, st.nb_irq[i], st.nb_irq_count[i],
				   readl(st.nb + NB_LOCAL_CAUSE_MASK(i)), st.nb_orig_local[i],
				   readl(st.nb + NB_SEI_CAUSE_MASK(i)), st.nb_probe_sei[i]);
		seq_printf(s, "nb: guard_masked 0x%08x sb_pos log0 0x%08x log1 0x%08x giveup %u msix_log 0x%08x\n",
			   st.nb_guard_masked, st.sb_pos_log0, st.sb_pos_log1,
			   st.sb_pos_giveup, st.msix_log);
		seq_counts(s, "nb", nb_cause_names, st.nb_count);
		seq_counts(s, "nb error_cause", nb_err_names, st.nb_err_count);
	}
	if (st.pbs) {
		void __iomem *g = st.pbs + PBS_IOFIC;

		seq_printf(s, "pbs: irq %d fired %u at probe cause 0x%08x mask 0x%08x ctrl 0x%08x\n",
			   st.pbs_irq, st.pbs_irq_count, st.pbs_probe_cause,
			   st.pbs_orig_mask, st.pbs_orig_ctrl);
		seq_printf(s, "pbs: now cause 0x%08x mask 0x%08x ctrl 0x%08x guard_masked 0x%08x\n",
			   readl(g + IOFIC_CAUSE), readl(g + IOFIC_MASK),
			   readl(g + IOFIC_CONTROL), st.pbs_guard_masked);
		seq_counts(s, "pbs", pbs_cause_names, st.pbs_count);
	}
	spin_unlock_irqrestore(&st.lock, flags);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(status);

/* Raise PBS causes in hardware (cause_set), limited to unmasked error bits: tests the SPI 0 path. */
static ssize_t pbs_inject_write(struct file *f, const char __user *ubuf, size_t len, loff_t *ppos)
{
	unsigned long flags;
	u32 bits;
	int ret = kstrtou32_from_user(ubuf, len, 0, &bits);

	if (ret)
		return ret;
	if (!bits || (bits & ~pbs_unmask))
		return -EINVAL;
	spin_lock_irqsave(&st.lock, flags);
	if (st.pbs)
		writel(bits, st.pbs + PBS_IOFIC + IOFIC_CAUSE_SET);
	else
		ret = -ENODEV;
	spin_unlock_irqrestore(&st.lock, flags);
	return ret ?: len;
}

static const struct file_operations pbs_inject_fops = {
	.owner = THIS_MODULE,
	.write = pbs_inject_write,
	.llseek = noop_llseek,
};

/*
 * Rate of error_cause bits, independent of the irq mask (#416): EC_WINDOWS x 1 ms, each window
 * clears error_cause, reads it back at once (does the clear stick?) and again after 1 ms.
 */
#define EC_WINDOWS	1000

static int ec_sample_show(struct seq_file *s, void *unused)
{
	u32 now[32] = {}, later[32] = {};
	unsigned long flags;
	int w, i;

	for (w = 0; w < EC_WINDOWS; w++) {
		spin_lock_irqsave(&st.lock, flags);
		if (!st.nb) {
			spin_unlock_irqrestore(&st.lock, flags);
			return -ENODEV;
		}
		writel(0, st.nb + NB_ERR_CAUSE);
		count_bits(now, readl(st.nb + NB_ERR_CAUSE));
		spin_unlock_irqrestore(&st.lock, flags);
		usleep_range(1000, 1100);
		spin_lock_irqsave(&st.lock, flags);
		if (st.nb)
			count_bits(later, readl(st.nb + NB_ERR_CAUSE));
		spin_unlock_irqrestore(&st.lock, flags);
	}
	seq_printf(s, "error_cause over %d x 1 ms windows: bit name set_right_after_clear set_after_1ms\n",
		   EC_WINDOWS);
	for (i = 0; i < 32; i++)
		if (now[i] || later[i])
			seq_printf(s, "  bit%d %s %u %u\n", i, nb_err_names[i] ?: "?", now[i], later[i]);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ec_sample);

enum al_soc_err_unit { UNIT_NB, UNIT_PBS };

static int nb_probe(struct platform_device *pdev, void __iomem *base)
{
	struct device *dev = &pdev->dev;
	unsigned long flags;
	u32 ver;
	int i, ret;

	ver = FIELD_GET(NB_VERSION_MAJOR, readl(base + NB_VERSION));
	st.nb_probe_cause = readl(base + NB_INT_CAUSE);
	st.nb_probe_err = readl(base + NB_ERR_CAUSE);
	st.nb_orig_err_mask = readl(base + NB_ERR_MASK);
	for (i = 0; i < NB_INSTANCES; i++) {
		st.nb_orig_local[i] = readl(base + NB_LOCAL_CAUSE_MASK(i));
		st.nb_probe_sei[i] = readl(base + NB_SEI_CAUSE_MASK(i));
	}
	dev_info(dev, "nb major %u cause 0x%08x error_cause 0x%08x error_mask 0x%08x local %08x/%08x/%08x/%08x sei %08x/%08x/%08x/%08x\n",
		 ver, st.nb_probe_cause, st.nb_probe_err, st.nb_orig_err_mask,
		 st.nb_orig_local[0], st.nb_orig_local[1], st.nb_orig_local[2], st.nb_orig_local[3],
		 st.nb_probe_sei[0], st.nb_probe_sei[1], st.nb_probe_sei[2], st.nb_probe_sei[3]);
	if (st.nb_probe_cause & nb_unmask)
		dev_warn(dev, "nb cause bits set before probe: 0x%08x (reported by the first irq)\n",
			 st.nb_probe_cause & nb_unmask);

	st.nb = base;
	for (i = 0; i < NB_INSTANCES; i++) {
		ret = platform_get_irq(pdev, i);
		if (ret < 0)
			goto fail;
		st.nb_irq[i] = ret;
		ret = devm_request_irq(dev, st.nb_irq[i], nb_isr, 0, "al_soc_err-nb",
				       (void *)(uintptr_t)i);
		if (ret) {
			dev_err(dev, "irq spi%d: %d\n", 96 + i, ret);
			goto fail;
		}
	}

	/* al_sys_fabric_error_int_unmask() + al_sys_fabric_int_local_unmask(idx 0) */
	spin_lock_irqsave(&st.lock, flags);
	writel(st.nb_orig_err_mask | nb_err_unmask, base + NB_ERR_MASK);
	writel(st.nb_orig_local[0] | nb_unmask, base + NB_LOCAL_CAUSE_MASK(0));
	spin_unlock_irqrestore(&st.lock, flags);
	dev_info(dev, "spi96 unmasked 0x%08x, error_mask |= 0x%08x\n", nb_unmask, nb_err_unmask);
	return 0;

fail:
	spin_lock_irqsave(&st.lock, flags);
	st.nb = NULL;
	spin_unlock_irqrestore(&st.lock, flags);
	return ret;
}

static int pbs_probe(struct platform_device *pdev, void __iomem *base)
{
	struct device *dev = &pdev->dev;
	void __iomem *g = base + PBS_IOFIC;
	unsigned long flags;
	int ret;

	st.pbs_probe_cause = readl(g + IOFIC_CAUSE);
	st.pbs_orig_mask = readl(g + IOFIC_MASK);
	st.pbs_orig_ctrl = readl(g + IOFIC_CONTROL);
	dev_info(dev, "pbs iofic cause 0x%08x mask 0x%08x ctrl 0x%08x\n",
		 st.pbs_probe_cause, st.pbs_orig_mask, st.pbs_orig_ctrl);

	ret = platform_get_irq(pdev, 0);
	if (ret < 0)
		return ret;
	st.pbs_irq = ret;
	st.pbs = base;
	ret = devm_request_irq(dev, st.pbs_irq, pbs_isr, 0, "al_soc_err-pbs", NULL);
	if (ret) {
		spin_lock_irqsave(&st.lock, flags);
		st.pbs = NULL;
		spin_unlock_irqrestore(&st.lock, flags);
		return dev_err_probe(dev, ret, "irq spi0\n");
	}

	/* al_err_events_pbs_ints_enable(): config MASK_MSI_X, then unmask */
	spin_lock_irqsave(&st.lock, flags);
	writel(IOFIC_CTRL_MASK_MSI_X, g + IOFIC_CONTROL);
	writel(~pbs_unmask, g + IOFIC_MASK_CLEAR);
	spin_unlock_irqrestore(&st.lock, flags);
	st.pbs_inject = debugfs_create_file("pbs_inject", 0200, st.dir, NULL, &pbs_inject_fops);
	dev_info(dev, "spi0 unmasked 0x%08x\n", pbs_unmask);
	return 0;
}

static int al_soc_err_probe(struct platform_device *pdev)
{
	enum al_soc_err_unit unit = (uintptr_t)device_get_match_data(&pdev->dev);
	struct resource *res;
	void __iomem *base;

	/* no region request: al_thermal/al_nand of_iomap the PBS too */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -ENODEV;
	base = devm_ioremap(&pdev->dev, res->start, resource_size(res));
	if (!base)
		return -ENOMEM;
	platform_set_drvdata(pdev, (void *)(uintptr_t)unit);
	return unit == UNIT_NB ? nb_probe(pdev, base) : pbs_probe(pdev, base);
}

static void al_soc_err_remove(struct platform_device *pdev)
{
	enum al_soc_err_unit unit = (uintptr_t)platform_get_drvdata(pdev);
	unsigned long flags;

	if (unit == UNIT_PBS) {
		debugfs_remove(st.pbs_inject);
		st.pbs_inject = NULL;
	}
	/* Restore the masks; the isr ignores a NULL base until devm frees the irq. */
	spin_lock_irqsave(&st.lock, flags);
	if (unit == UNIT_NB && st.nb) {
		writel(st.nb_orig_local[0], st.nb + NB_LOCAL_CAUSE_MASK(0));
		writel(st.nb_orig_err_mask, st.nb + NB_ERR_MASK);
		st.nb = NULL;
	} else if (unit == UNIT_PBS && st.pbs) {
		writel(st.pbs_orig_mask, st.pbs + PBS_IOFIC + IOFIC_MASK);
		writel(st.pbs_orig_ctrl, st.pbs + PBS_IOFIC + IOFIC_CONTROL);
		st.pbs = NULL;
	}
	spin_unlock_irqrestore(&st.lock, flags);
}

static const struct of_device_id al_soc_err_of_match[] = {
	{ .compatible = "annapurna-labs,al-nb-service", .data = (void *)UNIT_NB },
	{ .compatible = "annapurna-labs,al-pbs", .data = (void *)UNIT_PBS },
	{ }
};
MODULE_DEVICE_TABLE(of, al_soc_err_of_match);

static struct platform_driver al_soc_err_driver = {
	.probe = al_soc_err_probe,
	.remove = al_soc_err_remove,
	.driver = {
		.name = "al_soc_err",
		.of_match_table = al_soc_err_of_match,
	},
};

static int __init al_soc_err_init(void)
{
	int ret;

	st.dir = debugfs_create_dir("al_soc_err", NULL);
	debugfs_create_file("status", 0444, st.dir, NULL, &status_fops);
	debugfs_create_file("ec_sample", 0400, st.dir, NULL, &ec_sample_fops);
	ret = platform_driver_register(&al_soc_err_driver);
	if (ret)
		debugfs_remove_recursive(st.dir);
	return ret;
}

static void __exit al_soc_err_exit(void)
{
	platform_driver_unregister(&al_soc_err_driver);
	debugfs_remove_recursive(st.dir);
}

module_init(al_soc_err_init);
module_exit(al_soc_err_exit);

MODULE_DESCRIPTION("Alpine V2 NB/PBS error interrupt reporter");
MODULE_AUTHOR("Daniel Tyrrell <dan@awto.au>");
MODULE_LICENSE("GPL");
