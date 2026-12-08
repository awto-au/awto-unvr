// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * DDR retrain SRAM stage, milestone 1 (#393; docs/uboot-ddr-port.md §6b).
 * NB PLL relock -> al_ddr_init -> BIST + LFSR memtest -> PASS/FAIL on UART
 * -> SP805 reset (or hold). Runs from on-chip SRAM, MMU off, no DRAM until
 * training is done. Values: docs/ddr-eeprom-0x57.md §8 (org/addrmap/
 * impedance) and §11 (PLL, tmg).
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */

#include "al_hal_ddr_init.h"
#include "al_hal_nb_regs.h"
#include "ddrtrain_params.h"
#include "lzma_dec.h"
#include "stage_lib.h"

extern struct ddrtrain_params stage_params;

#define NB_BASE		0xf0070000UL
#define DDR_CTRL_BASE	0xf0080000UL
#define DDR_PHY_BASE	0xf0088000UL

/* NB PLL, REV1 (al_hal_pll_regs.h); doc §11 field layout. */
#define NBPLL_BASE		0xfd860c00UL
#define NBPLL_SETUP_0		0x00
#define NBPLL_SETUP_1		0x04
#define NBPLL_SETUP_6		0x18
#define NBPLL_STATUS_7		0x1c
#define NBPLL_CH_PAIR0		0x20
#define NBPLL_RELOCK		(1U << 31)	/* setup_0 */
#define NBPLL_BYPASS		(1U << 31)	/* setup_6 */
#define NBPLL_LOCK		(1U << 31)	/* status_7 */
#define NBPLL_FSM(s7)		(((s7) >> 8) & 0xf)
#define NBPLL_BWADJ_MASK	0xfffU
#define NBPLL_DIV_RELOCK_REQ	(1U << 12)
#define NBPLL_DIV_LAST		(1U << 13)
#define NBPLL_DIV_RESET_MASK	(1U << 14)

/*
 * PLL lock: CPU PLL (same REV1 IP) bound is 120 us (al_cpupll.c, 1.25x measured, #29).
 * Divider relock: vendor 3 us start delay (RMN 5593) + S2's 1000 us poll, no measurement
 * yet - the stage prints the time so it can be tightened. Expiry -> FAIL, watchdog reset.
 */
#define NBPLL_LOCK_US		120
#define NBPLL_DIV_START_US	3
#define NBPLL_DIV_LOCK_US	1000

#define MEMTEST_CHUNK		(256 * 1024)	/* one watchdog pet per chunk */
#define MEMTEST_MAX_ERRS	8

struct rate_ent {
	unsigned int mtps;
	uint32_t setup_0;	/* NF / NR / OD */
	uint32_t bwadj;
	uint32_t div0;
	uint64_t ch0_hz;
	unsigned int ref_mhz;
	enum al_ddr_freq freq;
	unsigned int cl, cwl;
	unsigned int t_ras, t_rc, t_rcd_rp, t_ccd;
};

/* doc §11 "New rates" + "tmg for al_ddr_init". */
static const struct rate_ent rates[] = {
	{ 1866, 0x1b, 13, 3, 933333333ULL, 933, AL_DDR_FREQ_1866, 13, 10,
	  34000, 47920, 13920, 5355 },
	{ 2133, 0x1f, 15, 3, 1066666667ULL, 1066, AL_DDR_FREQ_2133, 16, 11,
	  32000, 46160, 14160, 5625 },
	{ 2400, 0x17, 11, 2, 1200000000ULL, 1200, AL_DDR_FREQ_2400, 17, 12,
	  32000, 46160, 14160, 5000 },
};

#define NC AL_DDR_ADDRMAP_NC

/* Stock S2 scheduler/perf values, read back from the 1866 dump (#393). */
static struct al_ddr_init_cfg_perf stage_perf = {
	.refresh_burst = 1,
	.rdwr_idle_gap = 8,
	.lpr_num_entries = 43,
	.pageclose = AL_TRUE,
	.pageclose_timer = 100,
	.hpr_xact_run_length = 0x0f,
	.hpr_max_starve = 0x10,
	.lpr_xact_run_length = 0x0f,
	.lpr_max_starve = 0x80,
	.w_xact_run_length = 0x0f,
	.w_max_starve = 0x80,
};

/* ea16 constants, doc §8. tmg rate fields are filled per rate. */
static struct al_ddr_init_cfg cfg = {
	.org = {
		.data_width = AL_DDR_DATA_WIDTH_64_BITS,
		.ranks = 1,
		.cids = 1,
		.dimms = 1,
		.ddr_type = AL_DDR_TYPE_DDR4,
		.ddr_device = AL_DDR_DEVICE_X16,
	},
	.addrmap = {
		.col_b3_9_b11_13 = { 7, 8, 9, 10, 11, 12, 13, NC, NC, NC },
		.bank_b0_2 = { 17, 18, NC },
		.bg_b0_1 = { 6, NC },
		.row_b0_17 = { 14, 15, 16, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28,
			       29, 30, 31, NC, NC },
		.cs_b0_1 = { NC, NC },
		.cid_b0_1 = { NC, NC },
	},
	.tmg = {
		.t_faw_ps = 30000,
		.t_rrd_ps = 6400,
		.t_rfc_min_ps = 350000,
		.t_rfc2_ps = 260000,
		.t_rfc4_ps = 160000,
		.t_wtr_ps = 7500,	/* DDR4: HAL hardcodes tWR/tWTR/tRTP, these are unused */
		.t_rtp_ps = 7500,
		.t_wr_ps = 15000,
		.t_rrd_s_ps = 5300,
	},
	.impedance_ctrl = {
		.dic = AL_DDR_DIC_RZQ7,
		.odt = AL_DDR_ODT_RZQ4,
		.odt_dyn = AL_DDR_ODT_DYN_DIS,
		.rtt_park = AL_DDR_RTT_PARK_DIS,
		.host_initial_vref = 40,
		.vrefdq = 25,
		.hv_min = AL_DDR_HV_INVALID_VAL,	/* S2's older HAL has no hv_min/max */
		.hv_max = AL_DDR_HV_INVALID_VAL,
		.phy_rout_pu = { 13, 11 },
		.phy_rout_pd = { 13, 13 },
		.phy_pu_odt = { 7, 7 },
		.wr_odt_map = { 1, 2, 0, 0 },
		.rd_odt_map = { 0, 0, 0, 0 },
		.phy_rout = { AL_DDR_PHY_ROUT_34OHM, AL_DDR_PHY_ROUT_34OHM },
		.phy_odt = { AL_DDR_PHY_ODT_56OHM, AL_DDR_PHY_ODT_56OHM },
		.dqs_res = AL_DDR_DQS_RES_PULL_DOWN_500OHM,
		.dqsn_res = AL_DDR_DQSN_RES_PULL_UP_500OHM,
	},
	.misc = {
		.training_en = AL_TRUE,
		.phy_dll_en = AL_TRUE,
	},
	.perf = &stage_perf,
};

static struct ddrtrain_params *P = &stage_params;

static uint32_t rd(uintptr_t a)
{
	return *(volatile uint32_t *)a;
}

static void wr(uintptr_t a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
}

static void pll_show(const char *what)
{
	st_printf("ddrtrain: NB PLL %s: setup_0 %08x setup_1 %08x setup_6 %08x status_7 %08x ch_pair0 %08x\n",
		  what, rd(NBPLL_BASE + NBPLL_SETUP_0), rd(NBPLL_BASE + NBPLL_SETUP_1),
		  rd(NBPLL_BASE + NBPLL_SETUP_6), rd(NBPLL_BASE + NBPLL_STATUS_7),
		  rd(NBPLL_BASE + NBPLL_CH_PAIR0));
}

static void resume(void) __attribute__((noreturn));
static void finish(int pass) __attribute__((noreturn));
static void finish(int pass)
{
	st_printf("ddrtrain: RESULT %s @ DDR4-%u\n", pass ? "PASS" : "FAIL", P->rate);
	if (pass && (P->flags & DDRTRAIN_FLAG_RESUME))
		resume();
	if (P->flags & DDRTRAIN_FLAG_HOLD) {
		st_wdt_stop();
		st_printf("ddrtrain: hold - watchdog stopped; power-cycle to recover\n");
		st_hang();
	}
	st_printf("ddrtrain: resetting via SP805\n");
	st_wdt_reset_now();
}

/* Retrained: put the EL3 agent back (DRAM lost it), unpack the next U-Boot, enter it. */
static void resume(void)
{
	volatile uint64_t *a = (volatile uint64_t *)0;
	const volatile uint64_t *s = (const volatile uint64_t *)(uintptr_t)P->agent_src;
	uint64_t t0 = st_ticks();
	unsigned int i;
	int err;

	for (i = 0; i < P->agent_len / 8; i++)
		a[i] = s[i];
	err = lzma_decode((uint8_t *)(uintptr_t)P->image_dst, P->image_len,
			  (const uint8_t *)(uintptr_t)P->payload_src, P->payload_len,
			  (void *)(uintptr_t)P->work, st_wdt_pet);
	st_printf("ddrtrain: agent %u B restored, image %u B unpacked rc %d in %llu us\n",
		  P->agent_len, P->image_len, err, (unsigned long long)st_ticks_to_us(st_ticks() - t0));
	if (err)
		finish(0);
	st_printf("ddrtrain: entering %08x\n", P->image_dst);
	st_wdt_stop();
	asm volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
	((void (*)(unsigned long))(uintptr_t)P->image_dst)(0);
	st_hang();
}

/* Vendor al_pll_freq_set_v1 + al_pll_channel_div_set(ch0, div, reset=0, apply=1). */
static int nbpll_set(const struct rate_ent *r)
{
	uint32_t s1, pair;
	uint64_t t0, dt, lim;

	wr(NBPLL_BASE + NBPLL_SETUP_6, rd(NBPLL_BASE + NBPLL_SETUP_6) & ~NBPLL_BYPASS);
	s1 = (rd(NBPLL_BASE + NBPLL_SETUP_1) & ~NBPLL_BWADJ_MASK) | r->bwadj;
	wr(NBPLL_BASE + NBPLL_SETUP_0, r->setup_0);
	wr(NBPLL_BASE + NBPLL_SETUP_1, s1);
	wr(NBPLL_BASE + NBPLL_SETUP_0, r->setup_0 | NBPLL_RELOCK);
	t0 = st_ticks();
	lim = (uint64_t)NBPLL_LOCK_US * st_tick_hz / 1000000;
	do {
		dt = st_ticks() - t0;
		if (rd(NBPLL_BASE + NBPLL_STATUS_7) & NBPLL_LOCK)
			break;
	} while (dt < lim);
	if (!(rd(NBPLL_BASE + NBPLL_STATUS_7) & NBPLL_LOCK)) {
		st_printf("ddrtrain: NB PLL NO LOCK within %u us\n", NBPLL_LOCK_US);
		return -1;
	}
	st_printf("ddrtrain: NB PLL lock %llu us\n", (unsigned long long)st_ticks_to_us(dt));

	pair = rd(NBPLL_BASE + NBPLL_CH_PAIR0) & 0xffff0000U;	/* keep ch1 (DIV1) */
	if (P->ch1_div)
		pair = ((uint32_t)P->ch1_div << 16) | (NBPLL_DIV_RELOCK_REQ | NBPLL_DIV_RESET_MASK) << 16;
	pair |= r->div0 | NBPLL_DIV_RELOCK_REQ | NBPLL_DIV_RESET_MASK;
	wr(NBPLL_BASE + NBPLL_CH_PAIR0, pair);
	wr(NBPLL_BASE + NBPLL_CH_PAIR0, pair | NBPLL_DIV_LAST);
	st_udelay(NBPLL_DIV_START_US);
	t0 = st_ticks();
	lim = (uint64_t)NBPLL_DIV_LOCK_US * st_tick_hz / 1000000;
	do {
		uint32_t fsm = NBPLL_FSM(rd(NBPLL_BASE + NBPLL_STATUS_7));

		dt = st_ticks() - t0;
		if (fsm == 6 || fsm == 7) {	/* DIV_ACTIVE / DIV_STABLE (RMN 5633) */
			st_printf("ddrtrain: ch0 divider %u relock %llu us\n", r->div0,
				  (unsigned long long)st_ticks_to_us(dt));
			return 0;
		}
	} while (dt < lim);
	st_printf("ddrtrain: ch0 divider NO RELOCK within %u us (status_7 %08x)\n",
		  NBPLL_DIV_LOCK_US, rd(NBPLL_BASE + NBPLL_STATUS_7));
	return -1;
}

static uint64_t lfsr_next(uint64_t x)
{
	/* xorshift64: full period, cheap, no table */
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return x;
}

/* Two passes (LFSR, then its inverse) over [base, base+size); 64-bit Device accesses. */
static int memtest(uint64_t base, uint64_t size)
{
	unsigned int pass, errs = 0;

	for (pass = 0; pass < 2; pass++) {
		uint64_t inv = pass ? ~0ULL : 0, x = 0x9e3779b97f4a7c15ULL, off;
		uint64_t t0 = st_ticks();

		for (off = 0; off < size; off += 8) {
			x = lfsr_next(x);
			*(volatile uint64_t *)(uintptr_t)(base + off) = x ^ inv;
			if (!((off + 8) % MEMTEST_CHUNK))
				st_wdt_pet();
		}
		x = 0x9e3779b97f4a7c15ULL;
		for (off = 0; off < size; off += 8) {
			uint64_t got = *(volatile uint64_t *)(uintptr_t)(base + off);

			x = lfsr_next(x);
			if (got != (x ^ inv)) {
				if (errs < MEMTEST_MAX_ERRS)
					st_printf("ddrtrain: memtest pass %u ERR @%llx want %016llx got %016llx xor %016llx\n",
						  pass, (unsigned long long)(base + off),
						  (unsigned long long)(x ^ inv),
						  (unsigned long long)got,
						  (unsigned long long)(got ^ x ^ inv));
				errs++;
			}
			if (!((off + 8) % MEMTEST_CHUNK))
				st_wdt_pet();
		}
		st_printf("ddrtrain: memtest pass %u (%s) %llu MiB in %llu us, %u errors so far\n",
			  pass, pass ? "inverted" : "lfsr", (unsigned long long)(size >> 20),
			  (unsigned long long)st_ticks_to_us(st_ticks() - t0), errs);
	}
	return errs;
}

static int bist(void)
{
	struct al_ddr_bist_params p;
	struct al_ddr_bist_err_status st;
	int err;

	memset(&p, 0, sizeof(p));
	memset(&st, 0, sizeof(st));
	/* Same window as `ddr bist` (ddr_cmd.c); DRAM mode is allowed here: no DRAM user. */
	p.mode = AL_DDR_BIST_MODE_DRAM;
	p.pat = AL_DDR_BIST_PATTERN_LFSR;
	p.wc = 16;
	p.inc = 8;
	p.col_max = 0x38;
	al_ddr_active_byte_lanes_get(&cfg.ddr_cfg, p.active_byte_lanes);
	p.all_lanes_active = AL_TRUE;

	al_ddr_phy_datx_bist_pre(&cfg.ddr_cfg);
	err = al_ddr_phy_datx_bist(&cfg.ddr_cfg, &p, &st);
	al_ddr_phy_datx_bist_post(&cfg.ddr_cfg);
	if (st.timeout) {
		st_printf("ddrtrain: BIST TIMEOUT\n");
		return -1;
	}
	if (err) {
		st_printf("ddrtrain: BIST FAIL lane %d, word_err %u of %u\n",
			  st.lane_err, st.word_err, st.word_count);
		return -1;
	}
	st_printf("ddrtrain: BIST PASS, %u words\n", st.word_count);
	return 0;
}

void stage_exception(unsigned long type)
{
	unsigned long esr, elr, far, el;

	asm volatile("mrs %0, CurrentEL" : "=r"(el));
	if ((el >> 2) == 2) {
		asm volatile("mrs %0, esr_el2" : "=r"(esr));
		asm volatile("mrs %0, elr_el2" : "=r"(elr));
		asm volatile("mrs %0, far_el2" : "=r"(far));
	} else {
		asm volatile("mrs %0, esr_el1" : "=r"(esr));
		asm volatile("mrs %0, elr_el1" : "=r"(elr));
		asm volatile("mrs %0, far_el1" : "=r"(far));
	}
	st_printf("\nddrtrain: EXCEPTION vector %lu ESR %08lx ELR %016lx FAR %016lx\n",
		  type, esr, elr, far);
	finish(0);
}

void stage_main(void)
{
	struct al_nb_regs *nb = (struct al_nb_regs *)NB_BASE;
	const struct rate_ent *r = NULL;
	unsigned int i, scale, mr;
	uint64_t f, t0;
	int err, ok = 1;

	asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
	st_tick_hz = f;		/* correct until the NB relock */
	if (P->magic != DDRTRAIN_PARAMS_MAGIC) {
		st_printf("\nddrtrain: bad params magic %08x\n", P->magic);
		st_hang();
	}
	st_wdt_setup(P->wdt_hz, P->wdt_stall_ms);
	for (i = 0; i < sizeof(rates) / sizeof(rates[0]); i++)
		if (rates[i].mtps == P->rate)
			r = &rates[i];
	st_printf("\nddrtrain: stage @%p, DDR4-%u, CNTFRQ %llu, wdt %u Hz stall %u ms, memtest %u MiB @%llx%s\n",
		  (void *)&stage_params, P->rate, (unsigned long long)f, P->wdt_hz,
		  P->wdt_stall_ms, P->memtest_mib, P->memtest_base,
		  (P->flags & DDRTRAIN_FLAG_HOLD) ? ", hold" : "");
	if (!r) {
		st_printf("ddrtrain: rate %u not in table\n", P->rate);
		finish(0);
	}

	err = al_ddr_cfg_init((void *)NB_BASE, (void *)DDR_CTRL_BASE, (void *)DDR_PHY_BASE,
			      &cfg.ddr_cfg);
	if (err) {
		st_printf("ddrtrain: al_ddr_cfg_init %d\n", err);
		finish(0);
	}

	/* DDRC/PUB/PHY into reset before their clock moves (al_ddr_init re-asserts it). */
	wr((uintptr_t)&nb->global.ddrc_hold_reset,
	   NB_GLOBAL_DDRC_HOLD_RESET_APB_SYNC_RESET | NB_GLOBAL_DDRC_HOLD_RESET_CORE_SYNC_RESET |
	   NB_GLOBAL_DDRC_HOLD_RESET_AXI_SYNC_RESET | NB_GLOBAL_DDRC_HOLD_RESET_PUB_CTL_SYNC_RESET |
	   NB_GLOBAL_DDRC_HOLD_RESET_PUB_SDR_SYNC_RESET | NB_GLOBAL_DDRC_HOLD_RESET_PHY_SYNC_RESET);
	al_data_memory_barrier();

	pll_show("before");
	if (nbpll_set(r))
		finish(0);
	pll_show("after");

	/* Counter tick = NB ch0 / (1 + SCALE) (al_hal_nb_regs_v1_v2.h:1490-1496); CNTFRQ is stale. */
	scale = (rd((uintptr_t)&nb->system_counter.cnt_control) >> 8) & 0xff;
	st_tick_hz = r->ch0_hz / (scale + 1);
	st_printf("ddrtrain: counter SCALE %u -> tick %llu Hz (CNTFRQ still %llu)\n", scale,
		  (unsigned long long)st_tick_hz, (unsigned long long)f);

	cfg.tmg.ref_clk_freq_mhz = r->ref_mhz;
	cfg.tmg.ddr_freq = r->freq;
	cfg.tmg.cl = r->cl;
	cfg.tmg.cwl = r->cwl;
	cfg.tmg.t_ras_min_ps = r->t_ras;
	cfg.tmg.t_rc_ps = r->t_rc;
	cfg.tmg.t_rcd_ps = r->t_rcd_rp;
	cfg.tmg.t_rp_ps = r->t_rcd_rp;
	cfg.tmg.t_ccd_ps = r->t_ccd;
	st_printf("ddrtrain: tmg ref %u MHz CL %u CWL %u tRAS %u tRC %u tRCD/tRP %u tCCD_L %u ps\n",
		  r->ref_mhz, r->cl, r->cwl, r->t_ras, r->t_rc, r->t_rcd_rp, r->t_ccd);

	t0 = st_ticks();
	err = al_ddr_init(&cfg);
	st_printf("ddrtrain: al_ddr_init = %d in %llu us\n", err,
		  (unsigned long long)st_ticks_to_us(st_ticks() - t0));
	if (err)
		finish(0);

	al_ddr_phy_training_results_print(&cfg.ddr_cfg);
	for (mr = 0; mr <= 6; mr++)
		st_printf("ddrtrain: MR%u %04x\n", mr, al_ddr_mode_register_get(&cfg.ddr_cfg, mr));

	if (bist())
		ok = 0;
	if (P->memtest_mib && memtest(P->memtest_base, (uint64_t)P->memtest_mib << 20))
		ok = 0;
	finish(ok);
}
