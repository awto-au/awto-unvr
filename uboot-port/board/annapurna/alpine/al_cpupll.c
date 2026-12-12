// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 *
 * CPU PLL clock + L2 RAM latency at boot and as `cpupll` (#29).
 * Env (docs/boot-select.md): cpu_mhz[_once], l2_lat[_once]. _once wins,
 * and is cleared + saveenv'd BEFORE anything is applied.
 */

#include <command.h>
#include <env.h>
#include <cpu_func.h>
#include <asm/io.h>
#include <asm/system.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <vsprintf.h>

/* REV1 Alpine PLL (vendor al_hal_pll.c); ring 0xfd860000 + CPU block 0xd00. */
#define AL_CPUPLL_BASE		0xfd860d00UL
#define AL_CPUPLL_SETUP_0	0x00	/* NFM1 [12:0], NRM1 [21:16], ODM1 [27:24] */
#define AL_CPUPLL_SETUP_1	0x04	/* BWADJM1 [11:0] */
#define AL_CPUPLL_SETUP_6	0x18
#define AL_CPUPLL_STATUS_7	0x1c
#define AL_CPUPLL_RELOCK	BIT(31)	/* setup_0 */
#define AL_CPUPLL_BYPASS	BIT(31)	/* setup_6 */
#define AL_CPUPLL_LOCK		BIT(31)	/* status_7 */
#define AL_CPUPLL_BWADJ_MASK	0xfffU

/*
 * Lock poll limit: waits for status_7 LOCK after RELOCK. Bound = 1.25x the
 * slowest lock seen on the box (#29). Expiry: restore the previous setup and
 * relock (same limit), print both results.
 */
#define AL_CPUPLL_LOCK_US	120

/* L2CTLR_EL1 (Cortex-A57 TRM r1p3, DDI0488H, L2 Control Register EL1). */
#define L2CTLR_DATA_LAT_MASK	GENMASK(2, 0)	/* 0b000/0b001 = 2 cycles, n = n+1 */
#define L2CTLR_DATA_SETUP	BIT(5)
#define L2CTLR_TAG_LAT_MASK	GENMASK(8, 6)	/* 0b001 = 2 .. 0b1xx = 5 cycles */
#define L2CTLR_TAG_SETUP	BIT(9)
#define L2CTLR_ECC_EN		BIT(21)
#define ACTLR_L2CTLR_ACCESS	BIT(4)		/* ACTLR_EL3/EL2: lower-EL write */

struct al_cpupll_ent {
	unsigned int mhz, nf, nr, od, bwadj;
};

#define AL_CPUPLL_ENT(m, f, r, o, b)	{ m, f, r, o, b }
/* Vendor al_pll_freq_map_v1_100 (REV1, 100 MHz ref); boot-next.py parses these lines. */
static const struct al_cpupll_ent al_cpupll_v1_100[] = {
	AL_CPUPLL_ENT(1600, 31, 0, 1, 15),
	AL_CPUPLL_ENT(1700, 33, 0, 1, 16),
	AL_CPUPLL_ENT(1800, 35, 0, 1, 17),
	AL_CPUPLL_ENT(1900, 37, 0, 1, 18),
	AL_CPUPLL_ENT(2000, 19, 0, 0, 9),
	AL_CPUPLL_ENT(2100, 20, 0, 0, 9),
	AL_CPUPLL_ENT(2200, 21, 0, 0, 10),
	AL_CPUPLL_ENT(2300, 22, 0, 0, 10),
	AL_CPUPLL_ENT(2400, 23, 0, 0, 11),
	AL_CPUPLL_ENT(2500, 24, 0, 0, 11),
	AL_CPUPLL_ENT(2600, 25, 0, 0, 12),
	AL_CPUPLL_ENT(2700, 26, 0, 0, 12),
};

static void __iomem *pll(unsigned int reg)
{
	return (void __iomem *)(AL_CPUPLL_BASE + reg);
}

static u64 cntpct(void)
{
	u64 v;

	asm volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static u64 cntfrq(void)
{
	u64 v;

	asm volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return v;
}

static u32 l2ctlr_read(void)
{
	u64 v;

	asm volatile("mrs %0, S3_1_C11_C0_2" : "=r"(v));
	return v;
}

static unsigned int pll_mhz(u32 s0)
{
	unsigned int nf = s0 & 0x1fff, nr = (s0 >> 16) & 0x3f, od = (s0 >> 24) & 0xf;

	return 100 * (nf + 1) / ((nr + 1) * (od + 1));
}

static const struct al_cpupll_ent *pll_lookup(const char *s)
{
	unsigned long m;
	int i;

	if (!s || !*s)
		return NULL;
	m = dectoul(s, NULL);
	/* "<MHz>o1": same MHz with OD=1 (VCO = 2x), experiment for #414 */
	if (strchr(s, 'o') && m >= 1600 && m <= 2400 && !(m % 100)) {
		static struct al_cpupll_ent alt;

		alt = (struct al_cpupll_ent){ m, m / 50 - 1, 0, 1, (m / 50 - 1) / 2 };
		return &alt;
	}
	for (i = 0; i < ARRAY_SIZE(al_cpupll_v1_100); i++)
		if (al_cpupll_v1_100[i].mhz == m)
			return &al_cpupll_v1_100[i];
	return NULL;
}

/* Vendor al_pll_freq_set_v1 order. Returns lock time in us, or -1 on timeout. */
static long pll_program(u32 s0, u32 bwadj)
{
	u64 t0, limit = cntfrq() * AL_CPUPLL_LOCK_US / 1000000, dt;
	u32 s1;

	clrbits_le32(pll(AL_CPUPLL_SETUP_6), AL_CPUPLL_BYPASS);
	s1 = (readl(pll(AL_CPUPLL_SETUP_1)) & ~AL_CPUPLL_BWADJ_MASK) | bwadj;
	writel(s0, pll(AL_CPUPLL_SETUP_0));
	writel(s1, pll(AL_CPUPLL_SETUP_1));
	writel(s0 | AL_CPUPLL_RELOCK, pll(AL_CPUPLL_SETUP_0));
	t0 = cntpct();
	do {
		dt = cntpct() - t0;
		if (readl(pll(AL_CPUPLL_STATUS_7)) & AL_CPUPLL_LOCK)
			return dt * 1000000 / cntfrq();
	} while (dt < limit);
	return -1;
}

static int al_cpupll_set(const struct al_cpupll_ent *e)
{
	u32 old0 = readl(pll(AL_CPUPLL_SETUP_0)) & ~AL_CPUPLL_RELOCK;
	u32 oldbw = readl(pll(AL_CPUPLL_SETUP_1)) & AL_CPUPLL_BWADJ_MASK;
	u32 s0 = e->nf | (e->nr << 16) | (e->od << 24);
	long us;

	us = pll_program(s0, e->bwadj);
	if (us >= 0) {
		printf("cpupll: %u -> %u MHz, lock %ld us\n", pll_mhz(old0), e->mhz, us);
		return 0;
	}
	printf("cpupll: %u MHz: NO LOCK within %u us - restoring %u MHz\n",
	       e->mhz, AL_CPUPLL_LOCK_US, pll_mhz(old0));
	us = pll_program(old0, oldbw);
	printf("cpupll: restore %u MHz: %s (%ld us)\n", pll_mhz(old0),
	       us >= 0 ? "locked" : "NO LOCK", us);
	return -1;
}

/* "D,T[,S]": data 2..8, tag 2..5 cycles, S = 1 adds the 1-cycle setup to both. */
static int l2_parse(const char *s, u32 cur, u32 *out)
{
	unsigned long d, t, su = 0;
	char *p;

	if (!s || !*s)
		return -1;
	d = simple_strtoul(s, &p, 10);
	if (*p != ',')
		return -1;
	t = simple_strtoul(p + 1, &p, 10);
	if (*p == ',')
		su = simple_strtoul(p + 1, &p, 10);
	if (*p || d < 2 || d > 8 || t < 2 || t > 5 || su > 1)
		return -1;
	cur &= ~(L2CTLR_DATA_LAT_MASK | L2CTLR_DATA_SETUP |
		 L2CTLR_TAG_LAT_MASK | L2CTLR_TAG_SETUP);
	cur |= (d - 1) | ((t - 1) << 6);
	if (su)
		cur |= L2CTLR_DATA_SETUP | L2CTLR_TAG_SETUP;
	*out = cur;
	return 0;
}

static unsigned int l2_cycles(u32 field, unsigned int max)
{
	return field < 1 ? 2 : min(field + 1, max);
}

static void l2_show(const char *what, u32 v)
{
	printf("cpupll: %s L2CTLR 0x%08x: data %u+%u tag %u+%u cycles, ecc %u\n", what, v,
	       l2_cycles(v & 7, 8), !!(v & L2CTLR_DATA_SETUP),
	       l2_cycles((v >> 6) & 7, 5), !!(v & L2CTLR_TAG_SETUP),
	       !!(v & L2CTLR_ECC_EN));
}

/*
 * EL2 write needs ACTLR_EL3.L2CTLR (unreadable here). al_boot's EL3 agent
 * writes one value to ACTLR_EL3 and ACTLR_EL2, so ACTLR_EL2 stands in.
 */
static int l2_write_allowed(void)
{
	u64 actlr;

	switch (current_el()) {
	case 3:
		return 1;
	case 2:
		asm volatile("mrs %0, actlr_el2" : "=r"(actlr));
		return !!(actlr & ACTLR_L2CTLR_ACCESS);
	default:
		return 0;
	}
}

/* TRM idle sequence: MMU + caches off, ISB, DSB, write, ISB, caches back on. */
static int al_l2ctlr_set(u32 val)
{
	u32 before = l2ctlr_read();
	int dc = dcache_status(), ic = icache_status();

	if (!l2_write_allowed()) {
		printf("cpupll: L2CTLR write not permitted at EL%u - skipped\n", current_el());
		return -1;
	}
	if (val == before) {
		l2_show("unchanged", before);
		return 0;
	}
	dcache_disable();
	icache_disable();
	asm volatile("isb; dsb sy; msr S3_1_C11_C0_2, %0; isb"
		     : : "r"((u64)val) : "memory");
	if (ic)
		icache_enable();
	if (dc)
		dcache_enable();
	l2_show("was", before);
	l2_show("now", l2ctlr_read());
	return l2ctlr_read() == val ? 0 : -1;
}

static void al_cpupll_show(void)
{
	u32 s0 = readl(pll(AL_CPUPLL_SETUP_0));
	u64 actlr = 0;

	if (current_el() == 2)
		asm volatile("mrs %0, actlr_el2" : "=r"(actlr));
	printf("cpupll: EL%u, ACTLR_EL2 0x%llx, CPU PLL %u MHz (setup_0 0x%08x setup_1 0x%08x status_7 0x%08x)\n",
	       current_el(), (unsigned long long)actlr, pll_mhz(s0), s0,
	       readl(pll(AL_CPUPLL_SETUP_1)), readl(pll(AL_CPUPLL_STATUS_7)));
	l2_show("current", l2ctlr_read());
}

static void al_cpupll_apply(const char *mhz, const char *l2)
{
	const struct al_cpupll_ent *e = NULL;
	u32 l2v;
	int l2ok = 0;

	if (*l2) {
		l2ok = !l2_parse(l2, l2ctlr_read(), &l2v);
		if (!l2ok)
			printf("cpupll: l2_lat '%s' invalid (D,T[,S]: D 2-8, T 2-5, S 0/1) - ignored\n", l2);
	}
	if (*mhz) {
		e = pll_lookup(mhz);
		if (!e)
			printf("cpupll: cpu_mhz '%s' not in the vendor v1 table (1600-2700 step 100) - ignored\n", mhz);
	}
	/* Latency first: a slower L2 is safe at any clock, a faster clock is not. */
	if (l2ok)
		al_l2ctlr_set(l2v);
	if (e)
		al_cpupll_set(e);
}

static void pick(char *dst, size_t n, const char *once, const char *keep,
		 const char *name)
{
	const char *src = once ? once : keep;

	strlcpy(dst, src ? src : "", n);
	if (*dst)
		printf("cpupll: %s%s=%s\n", name, once ? "_once" : "", dst);
}

/* Called from board_late_init(), before any PCI/AHCI/eth traffic. */
void al_cpupll_boot_apply(void)
{
	const char *mo = env_get("cpu_mhz_once"), *lo = env_get("l2_lat_once");
	char mhz[16], l2[16];

	al_cpupll_show();
	pick(mhz, sizeof(mhz), mo, env_get("cpu_mhz"), "cpu_mhz");
	pick(l2, sizeof(l2), lo, env_get("l2_lat"), "l2_lat");
	if (mo || lo) {
		env_set("cpu_mhz_once", NULL);
		env_set("l2_lat_once", NULL);
		if (env_save()) {
			printf("cpupll: saveenv FAILED - one-shot NOT applied (would repeat on hang)\n");
			return;
		}
		printf("cpupll: one-shot cleared + saved before applying\n");
	}
	al_cpupll_apply(mhz, l2);
}

static int do_cpupll(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	if (argc < 2 || !strcmp(argv[1], "status")) {
		al_cpupll_show();
		return CMD_RET_SUCCESS;
	}
	if (argc == 3 && !strcmp(argv[1], "set")) {
		const struct al_cpupll_ent *e = pll_lookup(argv[2]);

		if (!e) {
			printf("cpupll: %s not in the vendor v1 table\n", argv[2]);
			return CMD_RET_FAILURE;
		}
		return al_cpupll_set(e) ? CMD_RET_FAILURE : CMD_RET_SUCCESS;
	}
	if (argc == 3 && !strcmp(argv[1], "l2")) {
		u32 v;

		if (l2_parse(argv[2], l2ctlr_read(), &v)) {
			printf("cpupll: bad l2 '%s' (D,T[,S]: D 2-8, T 2-5, S 0/1)\n", argv[2]);
			return CMD_RET_FAILURE;
		}
		return al_l2ctlr_set(v) ? CMD_RET_FAILURE : CMD_RET_SUCCESS;
	}
	return CMD_RET_USAGE;
}

U_BOOT_CMD(cpupll, 3, 0, do_cpupll,
	   "CPU PLL clock + L2 RAM latency (#29)",
	   "status        - EL, ACTLR_EL2, PLL regs + MHz, L2CTLR decode\n"
	   "cpupll set MHZ      - relock to a vendor v1 table rate (1600..2700)\n"
	   "cpupll l2 D,T[,S]   - L2 data/tag RAM latency cycles, S=1 adds setup cycle\n"
	   "env: cpu_mhz / l2_lat at boot; *_once variants cleared + saved first");
