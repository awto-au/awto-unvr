// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * pll_probe - run the CPU cores at a higher CPU PLL clock with no DRAM or L2 traffic (#29).
 *
 * stop_machine() holds every CPU with interrupts off. On CPU0: count iterations of a register-only
 * loop for @ms at the current clock, switch the CPU PLL to @mhz, count again, switch back.
 * The iteration ratio is the real clock ratio. Loop code is warmed in L1-I by the first pass.
 *
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */
#include <linux/io.h>
#include <linux/module.h>
#include <linux/smp.h>
#include <linux/stop_machine.h>
#include <asm/arch_timer.h>
#include <asm/sysreg.h>

static unsigned int mhz = 2100;
module_param(mhz, uint, 0444);
MODULE_PARM_DESC(mhz, "target CPU PLL MHz (vendor v1 table, 1600-2700)");
static unsigned int ms = 200;
module_param(ms, uint, 0444);
MODULE_PARM_DESC(ms, "measurement window per clock, ms");

#define PLL_BASE	0xfd860d00
#define SETUP_0		0x00
#define SETUP_1		0x04
#define STATUS_7	0x1c
#define RELOCK		BIT(31)
#define LOCKED		BIT(31)
/* PLL relock has no documented bound; observed 7-95 us (#29). 1M polls ~ >10 ms at 100+ MHz. */
#define LOCK_POLLS	1000000

/* MHz -> nf, od, bwadj from the vendor al_pll_freq_map_v1_100 (nr is 0 for all) */
static const struct { u16 mhz; u8 nf, od, bw; } v1_100[] = {
	{ 1600, 31, 1, 15 }, { 1700, 33, 1, 16 }, { 1800, 35, 1, 17 }, { 1900, 37, 1, 18 },
	{ 2000, 19, 0, 9 },  { 2100, 20, 0, 9 },  { 2200, 21, 0, 10 }, { 2300, 22, 0, 10 },
	{ 2400, 23, 0, 11 }, { 2500, 24, 0, 11 }, { 2600, 25, 0, 12 }, { 2700, 26, 0, 12 },
};

struct probe {
	void __iomem *pll;
	u32 new0, new1;
	u64 base_iters, fast_iters, window;
	u32 polls_up, polls_back;
	int err;
};

static noinline u64 spin(u64 ticks)
{
	u64 t0 = __arch_counter_get_cntvct(), n = 0, k;

	while (__arch_counter_get_cntvct() - t0 < ticks) {
		k = 4096;
		asm volatile("1: subs %0, %0, #1\n b.ne 1b" : "+r"(k) : : "cc");
		n++;
	}
	return n;
}

static u32 relock(void __iomem *pll, u32 s0, u32 s1)
{
	u32 i;

	writel(s0 & ~RELOCK, pll + SETUP_0);
	writel(s1, pll + SETUP_1);
	writel(s0 | RELOCK, pll + SETUP_0);
	for (i = 0; i < LOCK_POLLS; i++)
		if (readl(pll + STATUS_7) & LOCKED)
			return i;
	return LOCK_POLLS;
}

static int probe_fn(void *data)
{
	struct probe *p = data;
	u32 old0 = readl(p->pll + SETUP_0), old1 = readl(p->pll + SETUP_1);

	p->base_iters = spin(p->window);
	p->polls_up = relock(p->pll, p->new0, p->new1);
	if (p->polls_up == LOCK_POLLS)
		p->err = -ETIMEDOUT;
	else
		p->fast_iters = spin(p->window);
	p->polls_back = relock(p->pll, old0, old1);
	return 0;
}

static unsigned int l2read;
module_param(l2read, uint, 0444);
MODULE_PARM_DESC(l2read, "1 = only print L2CTLR_EL1 (data/tag RAM latency) and exit");

/* Cortex-A57 TRM: CPUECTLR[2:0] CPU / [5:3] NEON retention, L2ECTLR[2:0] L2 dynamic retention (0 = off) */
#define CPUECTLR_EL1	sys_reg(3, 1, 15, 2, 1)
#define L2ECTLR_EL1	sys_reg(3, 1, 11, 0, 3)
#define RET_MASK	0x3fULL

static unsigned int noret;
module_param(noret, uint, 0444);
MODULE_PARM_DESC(noret, "with l2read=1: clear CPU+NEON retention on every CPU and L2 dynamic retention");

static void ret_fn(void *unused)
{
	u64 c = read_sysreg_s(CPUECTLR_EL1), l = read_sysreg_s(L2ECTLR_EL1);

	if (noret) {
		write_sysreg_s(c & ~RET_MASK, CPUECTLR_EL1);
		write_sysreg_s(l & ~7ULL, L2ECTLR_EL1);
		isb();
	}
	pr_info("pll_probe: cpu%d CPUECTLR 0x%llx -> 0x%llx (cpu_ret %llu neon_ret %llu) L2ECTLR 0x%llx -> 0x%llx (l2_ret %llu)\n",
		smp_processor_id(), c, read_sysreg_s(CPUECTLR_EL1), c & 7, (c >> 3) & 7,
		l, read_sysreg_s(L2ECTLR_EL1), l & 7);
}

static int __init pll_probe_init(void)
{
	struct probe p = { .window = (u64)arch_timer_get_cntfrq() * ms / 1000 };
	u32 old1;
	int i, ret;

	if (l2read) {
		u64 v = read_sysreg_s(sys_reg(3, 1, 11, 0, 2));	/* L2CTLR_EL1, Cortex-A57 */

		pr_info("pll_probe: L2CTLR_EL1=0x%llx data_lat=%llu tag_lat=%llu data_setup=%llu tag_setup=%llu (fields+1 = cycles)\n",
			v, (v & 7) + 1, ((v >> 6) & 7) + 1, (v >> 5) & 1, (v >> 9) & 1);
		on_each_cpu(ret_fn, NULL, 1);
		return -EAGAIN;
	}

	for (i = 0; i < ARRAY_SIZE(v1_100); i++)
		if (v1_100[i].mhz == mhz)
			break;
	if (i == ARRAY_SIZE(v1_100) || ms < 10 || ms > 2000)
		return -EINVAL;
	p.pll = ioremap(PLL_BASE, 0x100);
	if (!p.pll)
		return -ENOMEM;
	old1 = readl(p.pll + SETUP_1);
	p.new0 = v1_100[i].nf | (u32)v1_100[i].od << 24;
	p.new1 = (old1 & ~0xfffU) | v1_100[i].bw;

	ret = stop_machine(probe_fn, &p, cpumask_of(0));
	iounmap(p.pll);
	pr_info("pll_probe: %u MHz for %u ms: base %llu iters, fast %llu iters, ratio x1000 %llu, lock polls up %u back %u, err %d\n",
		mhz, ms, p.base_iters, p.fast_iters,
		p.base_iters ? p.fast_iters * 1000 / p.base_iters : 0,
		p.polls_up, p.polls_back, p.err);
	/* Fail the load on purpose: nothing stays resident, the result is in the log. */
	return ret ? ret : -EAGAIN;
}
module_init(pll_probe_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Alpine V2 CPU PLL probe: higher clock with no DRAM/L2 traffic (#29)");
