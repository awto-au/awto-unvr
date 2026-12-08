// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * `ddrtrain` - DDR retrain from on-chip SRAM, milestone 1 (#393).
 * Copies the SRAM stage (ddrtrain/, built by scripts/ddrtrain_stage.py) to
 * eth or LL SRAM, arms the SP805, turns MMU/caches off and jumps. The stage
 * relocks the NB PLL, runs al_ddr_init, BIST + memtest, prints PASS/FAIL and
 * resets. DRAM (and this U-Boot) is lost; nothing persistent is touched.
 * Design + run steps: docs/uboot-ddr-port.md §6c.
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */

#include <command.h>
#include <env.h>
#include <cpu_func.h>
#include <irq_func.h>
#include <net-common.h>
#include <usb.h>
#include <vsprintf.h>
#include <asm/io.h>
#include <dm/root.h>
#include <linux/delay.h>
#include <linux/string.h>

#include "ddrtrain/ddrtrain_params.h"

void al_eth_flr_all(void);	/* alpine.c */

extern const char ddrtrain_stage_eth[], ddrtrain_stage_eth_end[];
extern const char ddrtrain_stage_ll[], ddrtrain_stage_ll_end[];
extern const char ddrtrain_payload[], ddrtrain_payload_end[];

/* eth0 unit adapter (al_hal_unit_adapter_regs.h) + big-SRAM enable (al_dram_margins.c:71-77). */
#define ETH0_ADAPTER		0xfc000000UL
#define ADAPTER_PM_1		0x84
#define ADAPTER_PCIE_DEVCTL	(0x40 + 0x8)
#define ADAPTER_GEN_CTRL_0	0x1e0
#define ADAPTER_GEN_CTRL_3	0x1ec
#define GEN_CTRL_0_CLK_GATE_EN	0x01
#define GEN_CTRL_0_ADAPTER_DIS	0x40
#define PCIE_DEVCTL_BCR_FLR	0x8000
#define ETH0_BIG_SRAM_EN	(ETH0_ADAPTER + 0xd030)
#define ETH0_ALBOOT_5098	(ETH0_ADAPTER + 0x5098)	/* al_boot clears [3:0]; role unknown */

/* V2 LL SRAM PASW: PBS unit low_latency_sram_bar_{high,low}_v2 (al_hal_pbs_regs.h:455-458). */
#define PBS_LL_BAR_HIGH		0xfd8a8218UL
#define PBS_LL_BAR_LOW		0xfd8a821cUL

#define NBPLL_BASE		0xfd860c00UL
#define SP805_BASE		0xfd88c000UL
#define SP805_LOAD		0x000
#define SP805_VALUE		0x004
#define SP805_CONTROL		0x008
#define SP805_INTCLR		0x00c
#define SP805_LOCK		0xc00
#define SP805_UNLOCK		0x1acce551

/*
 * Stall watchdog: the stage pets it on every UART char and per memtest chunk;
 * its longest silence is al_ddr_init. Bound + source: docs/uboot-ddr-port.md §6c.
 * Expiry = SP805 SoC reset (the failure path).
 */
#define DDRTRAIN_STALL_MS	375
/* SP805 rate measurement window: 1 ms of arch-counter udelay (CNTFRQ is correct here). */
#define WDT_MEASURE_US		1000

/*
 * Boot-time retrain (ddr_mhz): SRAM holds stage | packed U-Boot | agent snapshot.
 * Agent = al_boot's EL3 code at 0x1000 (copy size 0x5e18, boot-select.md); page 0 rides along.
 */
#define AGENT_SNAP_LEN		0x7000UL
#define LZMA_HDR_SIZE_OFF	5		/* .lzma header: u64 unpacked size */
#define LZMA_WORK_ADDR		0x00800000UL	/* DRAM scratch for the unpacker's probs */
#define UBOOT_LOAD_ADDR		0x01100000UL	/* CONFIG_TEXT_BASE */

#define MEMTEST_BASE		0x01000000ULL	/* 16 MiB: clear of the EL3 agent at 0x1000 */
#define MEMTEST_DEF_MIB		4
#define MEMTEST_MAX_MIB		256

struct ddrtrain_loc {
	const char *name;
	unsigned long base;
	unsigned long size;
	const char *img, *img_end;
};

static const struct ddrtrain_loc locs[] = {
	{ "eth", 0xf2200000UL, 416 * 1024, ddrtrain_stage_eth, ddrtrain_stage_eth_end },
	{ "ll", 0xf2000000UL, 256 * 1024, ddrtrain_stage_ll, ddrtrain_stage_ll_end },
};

static const struct ddrtrain_loc *loc_find(const char *s)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(locs); i++)
		if (!strcmp(s, locs[i].name))
			return &locs[i];
	return NULL;
}

static u64 hdr64(const char *img, unsigned int off)
{
	u64 v;

	memcpy(&v, img + off, sizeof(v));
	return v;
}

static void regs_show(void)
{
	u32 g0 = readl(ETH0_ADAPTER + ADAPTER_GEN_CTRL_0);
	u64 cntfrq;

	asm volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
	printf("ddrtrain: eth0 adapter GEN_CTRL_0 %08x (ADAPTER_DIS %u, CLK_GATE_EN %u) PM_1 %08x GEN_CTRL_3 %08x\n",
	       g0, !!(g0 & GEN_CTRL_0_ADAPTER_DIS), !!(g0 & GEN_CTRL_0_CLK_GATE_EN),
	       readl(ETH0_ADAPTER + ADAPTER_PM_1), readl(ETH0_ADAPTER + ADAPTER_GEN_CTRL_3));
	/* Past the 4 KiB config space: read only with the adapter enabled (vendor order). */
	if (!(g0 & GEN_CTRL_0_ADAPTER_DIS))
		printf("ddrtrain: eth0 BIG_SRAM_EN %08x, +0x5098 %08x\n",
		       readl(ETH0_BIG_SRAM_EN), readl(ETH0_ALBOOT_5098));
	else
		printf("ddrtrain: eth0 BIG_SRAM_EN / +0x5098 not read (adapter disabled)\n");
	printf("ddrtrain: PBS LL SRAM BAR high %08x low %08x (WIN_SIZE %u, 0 = closed)\n",
	       readl(PBS_LL_BAR_HIGH), readl(PBS_LL_BAR_LOW), readl(PBS_LL_BAR_LOW) & 0x3f);
	printf("ddrtrain: NB PLL setup_0 %08x setup_1 %08x status_7 %08x ch_pair0 %08x, CNTFRQ %llu\n",
	       readl(NBPLL_BASE), readl(NBPLL_BASE + 4), readl(NBPLL_BASE + 0x1c),
	       readl(NBPLL_BASE + 0x20), cntfrq);
}

/* Vendor al_dram_margins_agent_init() order (al_dram_margins.c:960-990). */
static void eth_sram_enable(void)
{
	void __iomem *a = (void __iomem *)ETH0_ADAPTER;

	if (readl(a + ADAPTER_GEN_CTRL_0) & GEN_CTRL_0_ADAPTER_DIS) {
		printf("ddrtrain: eth0 adapter disabled - powering up (clk gate off, D0, FLR)\n");
		clrbits_le32(a + ADAPTER_GEN_CTRL_0, GEN_CTRL_0_CLK_GATE_EN);
		clrbits_le32(a + ADAPTER_PM_1, 0x3);			/* D0 */
		clrbits_le32(a + ADAPTER_GEN_CTRL_3, 0x8f000000);	/* unit power-up */
		setbits_le32(a + ADAPTER_PCIE_DEVCTL, PCIE_DEVCTL_BCR_FLR);
		udelay(1000);	/* vendor: al_udelay(1000) after the FLR */
	}
	clrsetbits_le32((void __iomem *)ETH0_BIG_SRAM_EN, 0x3, 0x3);
	printf("ddrtrain: eth0 BIG_SRAM_EN = %08x\n", readl(ETH0_BIG_SRAM_EN));
}

/* Returns 0 if the region may be touched. LL: refuse a closed PASW (an undecoded access hangs). */
static int sram_open(const struct ddrtrain_loc *l)
{
	if (!strcmp(l->name, "eth")) {
		eth_sram_enable();
		return 0;
	}
	if (!(readl(PBS_LL_BAR_LOW) & 0x3f)) {
		printf("ddrtrain: LL SRAM PASW closed (PBS %08lx = %08x) - refusing\n",
		       PBS_LL_BAR_LOW, readl(PBS_LL_BAR_LOW));
		return -1;
	}
	return 0;
}

/* 64-bit stores only: the SRAM is Device-mapped here (no DC ZVA / unaligned). */
static int sram_copy(unsigned long dst, const char *src, unsigned long len)
{
	unsigned long off;
	u64 v;

	for (off = 0; off < len; off += 8) {
		memcpy(&v, src + off, 8);
		writeq(v, (void __iomem *)(dst + off));
	}
	for (off = 0; off < len; off += 8) {
		memcpy(&v, src + off, 8);
		if (readq((void __iomem *)(dst + off)) != v) {
			printf("ddrtrain: SRAM verify FAIL at %08lx: wrote %016llx read %016llx\n",
			       dst + off, v, readq((void __iomem *)(dst + off)));
			return -1;
		}
	}
	return 0;
}

static int ddrtrain_probe(const struct ddrtrain_loc *l)
{
	unsigned long off;
	int bad = 0;

	if (sram_open(l))
		return CMD_RET_FAILURE;
	printf("ddrtrain: probing %s SRAM %08lx..%08lx (write/read every 4 KiB)\n",
	       l->name, l->base, l->base + l->size);
	for (off = 0; off < l->size; off += 4096) {
		u64 pat = 0x5a5a000000000000ULL | (l->base + off);

		writeq(pat, (void __iomem *)(l->base + off));
		if (readq((void __iomem *)(l->base + off)) != pat) {
			if (bad++ < 8)
				printf("ddrtrain: %08lx read %016llx want %016llx\n", l->base + off,
				       readq((void __iomem *)(l->base + off)), pat);
		}
	}
	printf("ddrtrain: probe %s: %d of %lu pages bad\n", l->name, bad, l->size / 4096);
	return bad ? CMD_RET_FAILURE : CMD_RET_SUCCESS;
}

/* SP805 WDOGCLK in Hz, counted against the arch timer. Leaves the SP805 stopped. */
static unsigned int wdt_measure(void)
{
	void __iomem *w = (void __iomem *)SP805_BASE;
	u32 v0, v1;

	writel(SP805_UNLOCK, w + SP805_LOCK);
	writel(0xffffffff, w + SP805_LOAD);
	writel(1, w + SP805_INTCLR);
	writel(0x1, w + SP805_CONTROL);	/* INTEN only: counts, no reset; IRQs are masked */
	v0 = readl(w + SP805_VALUE);
	udelay(WDT_MEASURE_US);
	v1 = readl(w + SP805_VALUE);
	writel(0, w + SP805_CONTROL);
	return (u32)((u64)(v0 - v1) * 1000000 / WDT_MEASURE_US);
}

static void wdt_arm(unsigned int hz, unsigned int stall_ms)
{
	void __iomem *w = (void __iomem *)SP805_BASE;
	u64 load = (u64)hz / 1000 * stall_ms / 2;	/* reset on the 2nd expiry */

	writel(SP805_UNLOCK, w + SP805_LOCK);
	writel(load > 0xffffffff ? 0xffffffff : (u32)load, w + SP805_LOAD);
	writel(1, w + SP805_INTCLR);
	writel(0x3, w + SP805_CONTROL);	/* INTEN | RESEN; left unlocked for the stage */
}

/* Experiment (#393): NB PLL ch1 divider for the retrain; env ddr_ch1_div, 0 = stock value. */
static unsigned int ch1_div;

static int ddrtrain_run(unsigned int rate, const struct ddrtrain_loc *l, int hold, unsigned int mib,
			bool resume)
{
	unsigned long len = l->img_end - l->img;
	u64 link = hdr64(l->img, DDRTRAIN_HDR_BASE_OFF);
	u64 image = hdr64(l->img, DDRTRAIN_HDR_IMAGE_OFF);
	u64 mem = hdr64(l->img, DDRTRAIN_HDR_MEM_OFF);
	struct ddrtrain_params p = {
		.magic = DDRTRAIN_PARAMS_MAGIC,
		.rate = rate,
		.flags = hold ? DDRTRAIN_FLAG_HOLD : 0,
		.wdt_stall_ms = DDRTRAIN_STALL_MS,
		.memtest_mib = mib,
		.memtest_base = MEMTEST_BASE,
		.ch1_div = ch1_div,
	};
	unsigned long payload_len = ddrtrain_payload_end - ddrtrain_payload;
	unsigned long payload_off = ALIGN(mem, 8), agent_off = 0;
	u64 image_len = 0;
	unsigned int magic;
	unsigned long i;
	void (*entry)(void) = (void (*)(void))l->base;

	memcpy(&magic, l->img + DDRTRAIN_HDR_MAGIC_OFF, 4);
	if (magic != DDRTRAIN_HDR_MAGIC || link != l->base || image > len || mem > l->size) {
		printf("ddrtrain: bad %s image: magic %08x link %llx image %llu/%lu footprint %llu/%lu\n",
		       l->name, magic, link, image, len, mem, l->size);
		return CMD_RET_FAILURE;
	}
	if (resume) {
		memcpy(&image_len, ddrtrain_payload + LZMA_HDR_SIZE_OFF, sizeof(image_len));
		agent_off = ALIGN(payload_off + payload_len, 8);
		if (agent_off + AGENT_SNAP_LEN > l->size || !image_len) {
			printf("ddrtrain: SRAM layout: stage %llu + payload %lu + agent %lu > %lu B\n", mem,
			       payload_len, AGENT_SNAP_LEN, l->size);
			return CMD_RET_FAILURE;
		}
		p.flags |= DDRTRAIN_FLAG_RESUME;
		p.payload_src = l->base + payload_off;
		p.payload_len = payload_len;
		p.image_dst = UBOOT_LOAD_ADDR;
		p.image_len = image_len;
		p.agent_src = l->base + agent_off;
		p.agent_len = AGENT_SNAP_LEN;
		p.work = LZMA_WORK_ADDR;
	}
	printf("ddrtrain: DDR4-%u via %s SRAM @%08lx: image %llu B, footprint %llu of %lu B\n",
	       rate, l->name, l->base, image, mem, l->size);
	regs_show();

	/* Every DMA master U-Boot started; secondaries are parked in the EL3 agent. */
	printf("ddrtrain: quiescing eth/USB/AHCI DMA\n");
	eth_halt();
	usb_stop();
	dm_remove_devices_active();
	al_eth_flr_all();

	if (sram_open(l) || sram_copy(l->base, l->img, ALIGN(image, 8)))
		return CMD_RET_FAILURE;

	if (resume) {
		/* Agent from DRAM through a variable pointer: the source is address 0. */
		volatile uintptr_t agent_base = 0;

		if (sram_copy(l->base + payload_off, ddrtrain_payload, ALIGN(payload_len, 8)) ||
		    sram_copy(l->base + agent_off, (const char *)agent_base, AGENT_SNAP_LEN))
			return CMD_RET_FAILURE;
	}

	p.wdt_hz = wdt_measure();
	printf("ddrtrain: SP805 WDOGCLK %u Hz; stall reset after %u ms\n", p.wdt_hz,
	       DDRTRAIN_STALL_MS);
	if (p.wdt_hz < 1000) {
		printf("ddrtrain: watchdog rate implausible - refusing\n");
		return CMD_RET_FAILURE;
	}
	for (i = 0; i < sizeof(p); i += 4)
		writel(*(u32 *)((char *)&p + i),
		       (void __iomem *)(l->base + DDRTRAIN_PARAMS_OFF + i));

	printf("ddrtrain: jumping to %08lx - this U-Boot and all DRAM contents are gone after this\n",
	       l->base);
	wdt_arm(p.wdt_hz, DDRTRAIN_STALL_MS);
	disable_interrupts();
	dcache_disable();	/* flush + MMU/D off: the stage runs flat, SRAM is plain memory */
	icache_disable();
	invalidate_icache_all();
	entry();
	return CMD_RET_FAILURE;	/* not reached */
}

static int do_ddrtrain(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	const struct ddrtrain_loc *l = &locs[0];
	unsigned int rate, mib = MEMTEST_DEF_MIB;
	int i, hold = 0;
	bool resume = false;

	if (argc < 2)
		return CMD_RET_USAGE;
	if (!strcmp(argv[1], "regs")) {
		regs_show();
		return CMD_RET_SUCCESS;
	}
	if (!strcmp(argv[1], "probe")) {
		l = argc > 2 ? loc_find(argv[2]) : NULL;
		return l ? ddrtrain_probe(l) : CMD_RET_USAGE;
	}
	rate = dectoul(argv[1], NULL);
	if (rate != 1866 && rate != 2133 && rate != 2400)
		return CMD_RET_USAGE;
	for (i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "hold")) {
			hold = 1;
		} else if (!strcmp(argv[i], "resume")) {
			resume = true;
		} else if (!strcmp(argv[i], "mib") && i + 1 < argc) {
			mib = dectoul(argv[++i], NULL);
			if (mib > MEMTEST_MAX_MIB)
				return CMD_RET_USAGE;
		} else if (loc_find(argv[i])) {
			l = loc_find(argv[i]);
		} else {
			return CMD_RET_USAGE;
		}
	}
	return ddrtrain_run(rate, l, hold, mib, resume);
}

/*
 * Arch counter rate for the running NB PLL. CNTFRQ is written once by al_boot for the strap
 * rate and EL2 cannot rewrite it; the counter itself ticks at NB ch0 / (1 + SCALE) (#393).
 * Scaled from CNTFRQ against the strap setup (VCO 2800 MHz, ch0 div 3, SCALE 15).
 */
#define NB_SYSCNT_CONTROL	0xf0071000UL
#define STRAP_VCO_MHZ		2800UL
#define STRAP_CH0_DIV		3UL
#define STRAP_SCALE		15UL

unsigned long al_nb_timer_hz(void)
{
	u32 s0 = readl(NBPLL_BASE);
	unsigned long vco = 100UL * ((s0 & 0x1fff) + 1) / (((s0 >> 16) & 0x3f) + 1) /
			    (((s0 >> 24) & 0xf) + 1);
	unsigned long div = readl(NBPLL_BASE + 0x20) & 0x7ff;
	unsigned long scale = (readl(NB_SYSCNT_CONTROL) >> 8) & 0xff;
	u64 frq;

	asm volatile("mrs %0, cntfrq_el0" : "=r"(frq));
	if (!div)
		return frq;
	return frq * vco * STRAP_CH0_DIV * (STRAP_SCALE + 1) / (div * STRAP_VCO_MHZ * (scale + 1));
}

/* NB PLL setup_0 (NF/NR/OD, relock bit masked) -> DDR rate; 0 = not one of ours. */
static unsigned int ddr_rate_now(void)
{
	u32 s0 = readl(NBPLL_BASE) & 0x7fffffff;

	switch (s0) {
	case 0x1b: return 1866;
	case 0x1f: return 2133;
	case 0x17: return 2400;
	default: return 0;
	}
}

static int env_save_or_fail(const char *what)
{
	if (env_save()) {
		printf("ddrtrain: saveenv FAILED (%s) - not retraining\n", what);
		return -1;
	}
	return 0;
}

/*
 * ddr_mhz / ddr_mhz_once (docs/boot-select.md). The packed copy of this U-Boot is only in the
 * first-pass image, so the unpacked second pass cannot retrain again.
 * ddr_attempt marks a retrain in flight: seen with the rate not reached = it failed (reset back
 * to stock), skip once instead of looping.
 */
void al_ddrtrain_boot_apply(void)
{
	const char *once = env_get("ddr_mhz_once"), *keep = env_get("ddr_mhz");
	const char *att = env_get("ddr_attempt"), *src = once ? once : keep;
	unsigned int cur = ddr_rate_now(), want, tried;
	char buf[8];

	printf("ddrtrain: DDR %u MT/s (NB PLL setup_0 %08x)\n", cur, readl(NBPLL_BASE));
	ch1_div = dectoul(env_get("ddr_ch1_div") ?: "0", NULL);
	if (att) {
		tried = dectoul(att, NULL);
		env_set("ddr_attempt", NULL);
		if (once)
			env_set("ddr_mhz_once", NULL);
		if (env_save_or_fail("clear ddr_attempt"))
			return;
		if (tried == cur) {
			printf("ddrtrain: retrain to %u MT/s done\n", cur);
			return;
		}
		printf("ddrtrain: retrain to %u MT/s did not complete - skipping this boot\n", tried);
		return;
	}
	if (!src)
		return;
	want = dectoul(src, NULL);
	strlcpy(buf, src, sizeof(buf));
	printf("ddrtrain: ddr_mhz%s=%s\n", once ? "_once" : "", buf);
	if (once) {
		env_set("ddr_mhz_once", NULL);
		if (env_save_or_fail("clear ddr_mhz_once"))
			return;
	}
	if (want == cur || (want != 2133 && want != 2400)) {
		if (want != cur && want != 1866)
			printf("ddrtrain: ddr_mhz '%s' not 1866/2133/2400 - ignored\n", buf);
		return;
	}
	if (ddrtrain_payload_end - ddrtrain_payload < 64) {
		printf("ddrtrain: no packed U-Boot in this image - cannot retrain\n");
		return;
	}
	snprintf(buf, sizeof(buf), "%u", want);
	env_set("ddr_attempt", buf);
	if (env_save_or_fail("set ddr_attempt"))
		return;
	ddrtrain_run(want, &locs[0], 0, MEMTEST_DEF_MIB, true);
	/* Only returns on a setup failure; the stage never came back. */
	env_set("ddr_attempt", NULL);
	env_save();
}

U_BOOT_CMD(ddrtrain, 6, 0, do_ddrtrain,
	   "DDR retrain from on-chip SRAM, milestone 1 (#393) - destroys DRAM, ends in reset",
	   "regs                 - SRAM gate regs (eth0 adapter, PBS LL PASW), NB PLL, CNTFRQ\n"
	   "ddrtrain probe eth|ll         - open the SRAM, write/read one word per 4 KiB\n"
	   "ddrtrain 1866|2133|2400 [eth|ll] [hold] [mib N] [resume]\n"
	   "    - retrain at that rate from eth (default) or LL SRAM, BIST + N MiB memtest\n"
	   "      (default 4, max 256), print RESULT PASS/FAIL, then SP805 reset;\n"
	   "      hold = stop the watchdog and spin instead (power-cycle to recover);\n"
	   "      resume = on PASS restore the EL3 agent and boot the packed U-Boot (needs eth)");
