// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 *
 * boottest: bare-metal stages for the 2100 MHz question (awto-unvr#29, #414).
 * Stage list and run recipe: README.md. Params: params.h (build-generated).
 */
#include <stdarg.h>

#include "kernels.h"
#include "params.h"
#include "expect.h"

#define RD(r) ({ u64 _v; __asm__ volatile("mrs %0, " #r : "=r"(_v)); _v; })
#define WR(r, v) __asm__ volatile("msr " #r ", %0" ::"r"((u64)(v)))
#define ISB() __asm__ volatile("isb" ::: "memory")
#define DSB() __asm__ volatile("dsb sy" ::: "memory")

#define UART_BASE 0xfd883000UL	/* DW 16550, 32-bit regs, shift 2 */
#define SBCLK_HZ 500000000ULL	/* not tied to the CPU clock */
#define CPUPLL_S0 0xfd860d00UL	/* al_cpupll.c AL_CPUPLL_BASE + setup_0 */
#define WIN_BASE 0x40000000UL
#define WIN_SIZE (S2_WIN_MB * 0x100000UL)
#define PT_EL2 0x02600000UL
#define PT_EL1 0x02800000UL
#define MB(n) ((u64)(n) * 0x100000UL)

struct mbx {
	volatile u64 ctl[16];	/* core0 writes: cmd, seq, stack top, variant */
	volatile u64 res[16];	/* core n writes: see R_* */
} __attribute__((aligned(128)));
enum { R_STATE, R_SEQ, R_MPIDR, R_EL, R_S1, R_S2, R_S3, R_S7, R_TICKS, R_ESR,
       R_ELR, R_FAR };
enum { CMD_S6 = 1, CMD_S7 };

struct mbx mbox[4];
char core_stack[4][0x10000] __attribute__((aligned(16)));
char exc_stack[0x4000] __attribute__((aligned(16)));

extern void sec_entry(void), park(void), exc_vectors(void);
extern u64 smc_call(u64 fn, u64 a1, u64 a2, u64 a3);
extern u64 wake_test(u64 iters, u64 settle, u64 seed, u64 sev);
extern void enter_el1(void (*entry)(void), u64 sp);
extern void s4_fp(u64 iters, u64 out[3]);
extern void s4_vec(u64 iters, void *buf, u32 out[8]);

static u64 hz, uart_tmo, uart_drops, total_fails, dline, mmu_entry;

/* ---- timer / uart / print ---- */
static inline u64 cnt(void)
{
	ISB();
	return RD(cntvct_el0);
}

static inline u64 us_to_ticks(u64 us)
{
	return hz * us / 1000000;
}

static inline u64 ms_since(u64 t0)
{
	return (cnt() - t0) * 1000 / hz;
}

static inline u32 ur(u32 o)
{
	return *(volatile u32 *)(UART_BASE + o);
}

static inline void uw(u32 o, u32 v)
{
	*(volatile u32 *)(UART_BASE + o) = v;
}

/* Wait <= 1.25 x 16 chars at 115200 8N1 (1.39 ms) = 1.75 ms; on expiry drop the char, count it. */
static void putc_raw(char c)
{
	u64 t0 = cnt();

	while (!(ur(0x14) & 0x20))
		if (cnt() - t0 > uart_tmo) {
			uart_drops++;
			return;
		}
	uw(0, c);
}

static void putc(char c)
{
	if (c == '\n')
		putc_raw('\r');
	putc_raw(c);
}

static void flush(void)
{
	u64 t0 = cnt();

	while (!(ur(0x14) & 0x40))
		if (cnt() - t0 > uart_tmo)
			return;
}

static void putnum(u64 v, unsigned base, int w, int zero)
{
	char b[24];
	int n = 0;

	do {
		b[n++] = "0123456789abcdef"[v % base];
		v /= base;
	} while (v);
	for (; w > n; w--)
		putc(zero ? '0' : ' ');
	while (n)
		putc(b[--n]);
}

/* SP805 guard: each pr() reloads 0xffffffff (~17 s at 500 MHz); a hang with no output resets the box. */
static void wdt_feed(void)
{
	volatile u32 *w = (volatile u32 *)0xfd88c000UL;

	w[0xC00 / 4] = 0x1ACCE551;
	w[0] = 0xffffffffU;
	w[0x008 / 4] = 3;
	w[0xC00 / 4] = 0;
}

/* %s %u %x %c, optional 0 + width; every integer argument is cast to u64 by the caller. */
static void pr(const char *f, ...)
{
	va_list ap;

	wdt_feed();
	va_start(ap, f);
	while (*f) {
		int zero = 0, w = 0;

		if (*f != '%') {
			putc(*f++);
			continue;
		}
		f++;
		if (*f == '0') {
			zero = 1;
			f++;
		}
		while (*f >= '0' && *f <= '9')
			w = w * 10 + *f++ - '0';
		switch (*f++) {
		case 's':
			for (const char *s = va_arg(ap, const char *); *s;)
				putc(*s++);
			break;
		case 'u':
			putnum(va_arg(ap, u64), 10, w, zero);
			break;
		case 'x':
			putnum(va_arg(ap, u64), 16, w, zero);
			break;
		case 'c':
			putc((char)va_arg(ap, u64));
			break;
		default:
			putc('%');
		}
	}
	va_end(ap);
	flush();
}
#define U(x) ((u64)(x))

/* ---- cache / mailbox helpers ---- */
static inline u64 curel(void)
{
	return RD(CurrentEL) >> 2;
}

static void dc_range(int op, u64 base, u64 size)
{
	u64 a = base & ~(dline - 1), e = base + size;

	for (; a < e; a += dline) {
		if (op == 0)
			__asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
		else if (op == 1)
			__asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
		else
			__asm__ volatile("dc ivac, %0" ::"r"(a) : "memory");
	}
	DSB();
}

static void tlbi_all(void)
{
	DSB();
	if (curel() == 2)
		__asm__ volatile("tlbi alle2is");
	else
		__asm__ volatile("tlbi vmalle1is");
	DSB();
	ISB();
}

static u64 mb_rd(volatile u64 *p)
{
	__asm__ volatile("dc civac, %0\n dsb sy" ::"r"(p) : "memory");
	return *p;
}

static void mb_wr(volatile u64 *p, u64 v)
{
	*p = v;
	__asm__ volatile("dc civac, %0\n dsb sy" ::"r"(p) : "memory");
}

/* ---- page tables: 4 KiB granule, 39-bit VA, identity, 2 MiB blocks except L3 where needed ---- */
static u64 pt_next;
static u64 *l1tab;

static u64 *pt_alloc(void)
{
	u64 *t = (u64 *)pt_next;

	pt_next += 4096;
	for (int i = 0; i < 512; i++)
		t[i] = 0;
	return t;
}

static u64 *l2_get(u64 l1i)
{
	if (!l1tab[l1i])
		l1tab[l1i] = (u64)pt_alloc() | 3;
	return (u64 *)(l1tab[l1i] & ~0xfffULL);
}

static void map(u64 va, u64 size, u64 attr, int pages)
{
	for (u64 a = va; a < va + size; a += MB(2)) {
		u64 *l2 = l2_get(a >> 30);

		if (!pages) {
			l2[(a >> 21) & 511] = a | attr | 1;
		} else {
			u64 *l3 = pt_alloc();

			for (int j = 0; j < 512; j++)
				l3[j] = (a + j * 4096UL) | attr | 3;
			l2[(a >> 21) & 511] = (u64)l3 | 3;
		}
	}
}

/*
 * ap1: AP[1] (bit 6) is RES1 in the EL2 regime and EL0-access at EL1, so the
 * two tables differ. Normal = WB inner-shareable (MAIR 0), device = nGnRE (MAIR 1).
 */
static void build_tables(u64 base, int el1)
{
	u64 ap = el1 ? 0 : (1 << 6);
	u64 norm = (1 << 10) | (3 << 8) | (0 << 2) | ap;
	u64 dev = (1 << 10) | (2 << 8) | (1 << 2) | ap | (1ULL << 54) | (el1 ? (1ULL << 53) : 0);

	pt_next = base;
	l1tab = pt_alloc();
	map(0, 0xc0000000UL, norm, 0);
	map(0x02000000UL, MB(8), norm, 1);	/* image, bss, stacks */
	map(WIN_BASE, WIN_SIZE, norm, 1);
	map(0xf0000000UL, 0x10000000UL, dev, 0);
	map(0x200000000UL, 0x40000000UL, norm, 0);
	dc_range(1, base, pt_next - base);
}

#define MAIR_VAL 0x04ffULL
#define TCR_EL2_VAL (25ULL | (1 << 8) | (1 << 10) | (3 << 12) | (2ULL << 16) | (1ULL << 31) | (1ULL << 23))
#define TCR_EL1_VAL (25ULL | (1 << 8) | (1 << 10) | (3 << 12) | (1ULL << 23) | (2ULL << 32))

static void el2_mmu_on(void)
{
	if (RD(sctlr_el2) & 1)
		return;
	WR(mair_el2, MAIR_VAL);
	WR(tcr_el2, TCR_EL2_VAL);
	WR(ttbr0_el2, PT_EL2);
	DSB();
	__asm__ volatile("tlbi alle2\n ic iallu\n dsb sy\n isb");
	/* RES1 0x30c50830 | I | C | M; A, SA, WXN, EE clear */
	WR(sctlr_el2, 0x30c50830ULL | (1 << 12) | (1 << 2) | 1);
	ISB();
}

/* ---- memory tests ---- */
struct mt {
	u64 fails, a, e, g, xr;
};

static void mt_note(struct mt *r, u64 a, u64 e, u64 g)
{
	if (!r->fails) {
		r->a = a;
		r->e = e;
		r->g = g;
	}
	r->fails++;
	r->xr |= e ^ g;
}

static inline u64 pv(int pat, u64 i, u64 a, u64 *s)
{
	u64 x;

	switch (pat) {
	case 0:
		return 1ULL << (i & 63);
	case 1:
		return ~(1ULL << (i & 63));
	case 2:
		return a;
	default:
		x = *s;
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		*s = x;
		return x;
	}
}

static void pat_fill(u64 base, u64 size, int pat)
{
	u64 s = base ^ 0x5a5ac3c35a5ac3c3ULL, *p = (u64 *)base;

	for (u64 i = 0; i < size / 8; i++)
		p[i] = pv(pat, i, base + i * 8, &s);
	__asm__ volatile("" ::: "memory");
}

static void pat_verify(u64 base, u64 size, int pat, struct mt *r)
{
	u64 s = base ^ 0x5a5ac3c35a5ac3c3ULL, *p = (u64 *)base;

	for (u64 i = 0; i < size / 8; i++) {
		u64 e = pv(pat, i, base + i * 8, &s), g = p[i];

		if (g != e)
			mt_note(r, base + i * 8, e, g);
	}
}

/* r1 = read back through the caches, r2 = after dc civac of the whole window */
static void mem_test(u64 base, u64 size, int reps, struct mt *r1, struct mt *r2)
{
	for (int k = 0; k < reps; k++)
		for (int pat = 0; pat < 4; pat++) {
			pat_fill(base, size, pat);
			DSB();
			pat_verify(base, size, pat, r1);
			dc_range(1, base, size);
			pat_verify(base, size, pat, r2);
		}
}

static void key_fill(u64 base, u64 size, u64 key)
{
	u64 *p = (u64 *)base;

	for (u64 i = 0; i < size / 8; i++)
		p[i] = (base + i * 8) ^ key;
	__asm__ volatile("" ::: "memory");
}

static void key_verify(u64 base, u64 size, u64 key, struct mt *r)
{
	u64 *p = (u64 *)base;

	for (u64 i = 0; i < size / 8; i++) {
		u64 e = (base + i * 8) ^ key;

		if (p[i] != e)
			mt_note(r, base + i * 8, e, p[i]);
	}
}

/* Linux head.S / clear_page shaped: cvac, ivac-after-cvac, civac, zva, ic ialluis, tlbi. */
static void cache_test(u64 base, u64 size, int rounds, struct mt *r)
{
	u64 dz = RD(dczid_el0), zb = 4UL << (dz & 15), zn = size < 0x10000 ? size : 0x10000;

	for (int k = 0; k < rounds; k++) {
		u64 key = 0x9e3779b97f4a7c15ULL * (u64)(k + 1);

		key_fill(base, size, key);
		dc_range(0, base, size);
		dc_range(2, base, size);	/* ivac only after the cvac above */
		key_verify(base, size, key, r);

		key_fill(base, size, ~key);
		dc_range(1, base, size);
		key_verify(base, size, ~key, r);

		__asm__ volatile("ic ialluis");
		tlbi_all();
		key_verify(base, size, ~key, r);

		if (!(dz & 16)) {
			for (u64 a = base; a < base + zn; a += zb)
				__asm__ volatile("dc zva, %0" ::"r"(a) : "memory");
			DSB();
			dc_range(1, base, zn);
			u64 *p = (u64 *)base;

			for (u64 i = 0; i < zn / 8; i++)
				if (p[i])
					mt_note(r, base + i * 8, 0, p[i]);
		}
	}
}

static void show_mt(const char *tag, struct mt *r)
{
	pr(" %s=%u", tag, U(r->fails));
	if (r->fails)
		pr("[@%x e=%x g=%x xor=%x]", r->a, r->e, r->g, r->xr);
}

/* ---- stages ---- */
static void verdict(u64 fails, u64 t0)
{
	total_fails += fails;
	pr(" t=%u ms\n", U(ms_since(t0)));
}

static void s1_stage(const char *tag, u64 iters, const u64 *exp)
{
	u64 x, y, t0;

	pr("S1 integer %s start\n", tag);
	t0 = cnt();
	s1_run(0, iters, &x, &y);
	if (x == exp[0] && y == exp[1]) {
		pr("S1 PASS %s iters=%u x=%x y=%x", tag, U(iters), x, y);
		verdict(0, t0);
	} else {
		pr("S1 FAIL %s iters=%u got x=%x y=%x exp x=%x y=%x", tag, U(iters), x, y, exp[0], exp[1]);
		verdict(1, t0);
	}
}

static u64 pll_mhz(void)
{
	u32 s0 = *(volatile u32 *)CPUPLL_S0;
	u64 nf = s0 & 0x1fff, nr = (s0 >> 16) & 0x3f, od = (s0 >> 24) & 0xf;

	return 100 * (nf + 1) / ((nr + 1) * (od + 1));
}

static void s0_stage(void)
{
	u64 t0, lcr, div, bits, exp_cps, n, ticks, cps10, permille, ok;
	u64 actlr = RD(actlr_el2);

	pr("S0 uart start\n");
	pr("S0 info EL=%u midr=%x mpidr=%x sctlr_el2=%x actlr_el2=%x", U(curel()), RD(midr_el1), RD(mpidr_el1),
	   RD(sctlr_el2), actlr);
	if (actlr & 2)
		pr(" cpuectlr=%x", RD(S3_1_C15_C2_1));
	pr(" cntfrq=%u hz_used=%u pll_mhz=%u\n", RD(cntfrq_el0), hz, pll_mhz());
	for (int l = 0; l < 2; l++) {
		for (int i = 0; i < 128; i++)
			putc(0x21 + (i % 94));
		pr("\n");
	}
	flush();
	lcr = ur(0x0c);
	uw(0x0c, lcr | 0x80);
	div = (ur(0x04) & 0xff) << 8 | (ur(0x00) & 0xff);
	uw(0x0c, lcr);
	bits = 1 + 5 + (lcr & 3) + ((lcr >> 3) & 1) + 1 + ((lcr >> 2) & 1);
	n = UART_N;
	t0 = cnt();
	for (u64 i = 0; i < n; i++)
		putc_raw(i + 2 >= n ? "\r\n"[i + 2 - n] : 'U');
	while (!(ur(0x14) & 0x40) && cnt() - t0 < hz)
		;
	ticks = cnt() - t0;
	exp_cps = div ? SBCLK_HZ / (16 * div) / bits : 0;
	cps10 = n * hz * 10 / ticks;
	permille = exp_cps ? cps10 * 100 / exp_cps : 0;
	ok = permille > 970 && permille < 1030;	/* loop overhead is well under 1 % */
	pr("S0 %s lcr=%x div=%u bits=%u exp_cps=%u meas_cps=%u.%u permille=%u drops=%u\n", ok ? "PASS" : "FAIL", lcr,
	   div, bits, exp_cps, cps10 / 10, cps10 % 10, permille, uart_drops);
	total_fails += !ok;
}

static void s2_stage(void)
{
	struct mt r1 = { 0 }, r2 = { 0 };
	u64 t0;

	pr("S2 memory start win=%x size=%u MiB mmu_entry=%u\n", U(WIN_BASE), U(S2_WIN_MB), mmu_entry);
	t0 = cnt();
	mem_test(WIN_BASE, WIN_SIZE, S2_REPS, &r1, &r2);
	pr("S2 %s reps=%u", r1.fails + r2.fails ? "FAIL" : "PASS", U(S2_REPS));
	show_mt("cached", &r1);
	show_mt("flushed", &r2);
	verdict(r1.fails + r2.fails, t0);
}

static void s3_stage(void)
{
	struct mt r = { 0 };
	u64 t0;

	pr("S3 cache start size=%u MiB rounds=%u dline=%u\n", U(S3_MB), U(S3_ROUNDS), dline);
	t0 = cnt();
	cache_test(WIN_BASE, MB(S3_MB), S3_ROUNDS, &r);
	pr("S3 %s rounds=%u", r.fails ? "FAIL" : "PASS", U(S3_ROUNDS));
	show_mt("data", &r);
	verdict(r.fails, t0);
}

static void s4_stage(void)
{
	u64 fp[3], t0, bad = 0;
	u32 vec[8];
	u64 buf = WIN_BASE + WIN_SIZE - 0x10000;
	u64 *p = (u64 *)buf;

	pr("S4 fpneon start\n");
	t0 = cnt();
	for (int i = 0; i < VEC_SLOTS * 2; i++)
		p[i] = 0;
	s4_fp(S4_FP_ITERS, fp);
	for (int i = 0; i < 3; i++)
		bad += fp[i] != exp_fp[i];
	s4_vec(S4_VEC_ITERS, (void *)buf, vec);
	for (int i = 0; i < 8; i++)
		bad += vec[i] != exp_vec[i];
	pr("S4 %s fp_iters=%u vec_iters=%u mismatches=%u", bad ? "FAIL" : "PASS", U(S4_FP_ITERS), U(S4_VEC_ITERS), bad);
	if (bad)
		pr(" fp=%x,%x,%x exp=%x,%x,%x vec0=%x exp=%x", fp[0], fp[1], fp[2], exp_fp[0], exp_fp[1], exp_fp[2],
		   U(vec[0]), U(exp_vec[0]));
	verdict(bad, t0);
}

/* ---- SMP ---- */
#define PSCI_CPU_ON 0xC4000003UL
/* PSCI CPU_ON arrival: 5 ms, the figure awto-uboot's cpuon command (#140) already uses. */
#define ARRIVE_US 5000

static int ncores_up;
static int core_up[4];

static void job_s6(int core, u64 *f1, u64 *f2, u64 *f3)
{
	u64 x, y, base = WIN_BASE + core * MB(16);
	struct mt r1 = { 0 }, r2 = { 0 }, r3 = { 0 };

	s1_run(core, S6_S1_ITERS, &x, &y);
	*f1 = x != exp_s6[core][0] || y != exp_s6[core][1];
	mem_test(base, MB(16), S2_REPS, &r1, &r2);
	*f2 = r1.fails + r2.fails;
	cache_test(base, MB(16), S6_ROUNDS, &r3);
	*f3 = r3.fails;
}

static void evstream(u64 target_us)
{
	u64 need = us_to_ticks(target_us), idx = 0;

	while (idx < 15 && (2ULL << idx) < need)
		idx++;
	WR(cnthctl_el2, (RD(cnthctl_el2) & ~0xfdULL) | 3 | 4 | (idx << 4));
}

static u64 evperiod_us(u64 target_us)
{
	u64 need = us_to_ticks(target_us), idx = 0;

	while (idx < 15 && (2ULL << idx) < need)
		idx++;
	return (2ULL << idx) * 1000000 / hz;
}

struct s7var {
	const char *name;
	u64 target_us, settle_us, iters, sev;
};

static const struct s7var s7vars[] = {
	{ "A short", S7_SHORT_US, 0, S7_ITERS_SHORT, 0 },
	{ "B short+settle", S7_SHORT_US, S7_SETTLE_US, S7_ITERS_SHORT, 0 },
	{ "C long", S7_LONG_US, 0, S7_ITERS_LONG, 0 },
	{ "D long+settle", S7_LONG_US, S7_SETTLE_US, S7_ITERS_LONG, 0 },
	{ "E sev-pairs", S7_SHORT_US, 0, S7_ITERS_SHORT, 1 },
};
#define NVAR (int)(sizeof(s7vars) / sizeof(s7vars[0]))

static u64 run_s7(int core, int v)
{
	const struct s7var *s = &s7vars[v];

	evstream(s->target_us);
	return wake_test(s->iters, us_to_ticks(s->settle_us), 0x1234 + core, s->sev);
}

static void exc_setup(void)
{
	WR(vbar_el2, (u64)exc_vectors);
	WR(cptr_el2, 0x33ff);
	ISB();
}

void exc_c(u64 idx)
{
	u64 el = curel();
	u64 esr = el == 2 ? RD(esr_el2) : RD(esr_el1);
	u64 elr = el == 2 ? RD(elr_el2) : RD(elr_el1);
	u64 far = el == 2 ? RD(far_el2) : RD(far_el1);
	u64 core = RD(mpidr_el1) & 3;

	if (core == 0) {
		pr("EXC vec=%u el=%u esr=%x elr=%x far=%x\n", idx, el, esr, elr, far);
		return;
	}
	mb_wr(&mbox[core].res[R_ESR], esr);
	mb_wr(&mbox[core].res[R_ELR], elr);
	mb_wr(&mbox[core].res[R_FAR], far);
	mb_wr(&mbox[core].res[R_STATE], 0xe);
}

/* PSCI entry on cores 1-3 (MMU off). Never touches the UART. */
void sec_main(volatile u64 *ctl)
{
	struct mbx *m = (struct mbx *)ctl;
	u64 last = 0, core = m - mbox;

	exc_setup();
	if ((RD(actlr_el2) & 2) && !(RD(S3_1_C15_C2_1) & 0x40))
		WR(S3_1_C15_C2_1, RD(S3_1_C15_C2_1) | 0x40);	/* CPUECTLR.SMPEN */
	mb_wr(&m->res[R_MPIDR], RD(mpidr_el1));
	mb_wr(&m->res[R_EL], curel());
	mb_wr(&m->res[R_STATE], 1);
	el2_mmu_on();
	mb_wr(&m->res[R_STATE], 2);
	for (;;) {
		u64 seq = mb_rd(&m->ctl[1]);

		if (seq == last) {
			__asm__ volatile("wfe");
			continue;
		}
		last = seq;
		u64 cmd = mb_rd(&m->ctl[0]), t0 = cnt();

		if (cmd == CMD_S6) {
			u64 a, b, c;

			job_s6(core, &a, &b, &c);
			mb_wr(&m->res[R_S1], a);
			mb_wr(&m->res[R_S2], b);
			mb_wr(&m->res[R_S3], c);
		} else if (cmd == CMD_S7) {
			mb_wr(&m->res[R_S7], run_s7(core, mb_rd(&m->ctl[3])));
		}
		mb_wr(&m->res[R_TICKS], cnt() - t0);
		mb_wr(&m->res[R_SEQ], seq);
	}
}

static u64 cmd_seq;

static void post(int core, u64 cmd, u64 variant)
{
	mb_wr(&mbox[core].ctl[0], cmd);
	mb_wr(&mbox[core].ctl[3], variant);
	mb_wr(&mbox[core].ctl[1], cmd_seq);
}

static int wait_done(int core, u64 limit_ticks)
{
	u64 t0 = cnt();

	while (mb_rd(&mbox[core].res[R_SEQ]) != cmd_seq) {
		if (mb_rd(&mbox[core].res[R_STATE]) == 0xe || cnt() - t0 > limit_ticks)
			return 0;
	}
	return 1;
}

static void s6_stage(void)
{
	u64 t0, f1[4] = { 0 }, f2[4] = { 0 }, f3[4] = { 0 }, own, fails = 0;

	pr("S6 smp start\n");
	t0 = cnt();
	/* secondaries start with MMU/caches off and read globals + code from memory */
	dc_range(1, 0x02100000UL, MB(5));
	core_up[0] = 1;
	for (int n = 1; n < 4; n++) {
		long r;

		mb_wr(&mbox[n].ctl[2], (u64)core_stack[n] + 0x10000);
		r = (long)smc_call(PSCI_CPU_ON, n, (u64)sec_entry, (u64)&mbox[n].ctl[0]);
		pr("S6 cpu_on core=%u ret=%x", U(n), U(r));
		if (r == 0) {
			u64 t1 = cnt();

			while (mb_rd(&mbox[n].res[R_STATE]) < 2 && cnt() - t1 < us_to_ticks(ARRIVE_US))
				;
			core_up[n] = mb_rd(&mbox[n].res[R_STATE]) == 2;
		}
		pr(" up=%u mpidr=%x el=%u\n", U(core_up[n]), mb_rd(&mbox[n].res[R_MPIDR]), mb_rd(&mbox[n].res[R_EL]));
		if (core_up[n])
			ncores_up++;
		else
			fails++;
	}
	cmd_seq++;
	for (int n = 1; n < 4; n++)
		if (core_up[n])
			post(n, CMD_S6, 0);
	__asm__ volatile("sev");
	own = cnt();
	job_s6(0, &f1[0], &f2[0], &f3[0]);
	own = cnt() - own;
	for (int n = 1; n < 4; n++) {
		if (!core_up[n])
			continue;
		/* other cores run the same job concurrently: allow 3x core0's time + 50 ms */
		if (!wait_done(n, own * 3 + us_to_ticks(50000))) {
			pr("S6 core=%u no result (state=%x esr=%x elr=%x far=%x)\n", U(n), mb_rd(&mbox[n].res[R_STATE]),
			   mb_rd(&mbox[n].res[R_ESR]), mb_rd(&mbox[n].res[R_ELR]), mb_rd(&mbox[n].res[R_FAR]));
			core_up[n] = 0;
			fails++;
			continue;
		}
		f1[n] = mb_rd(&mbox[n].res[R_S1]);
		f2[n] = mb_rd(&mbox[n].res[R_S2]);
		f3[n] = mb_rd(&mbox[n].res[R_S3]);
	}
	for (int n = 0; n < 4; n++) {
		if (!core_up[n])
			continue;
		pr("S6 core=%u s1_fail=%u s2_fails=%u s3_fails=%u\n", U(n), f1[n], f2[n], f3[n]);
		fails += f1[n] + f2[n] + f3[n];
	}
	pr("S6 %s cores_up=%u", fails ? "FAIL" : "PASS", U(ncores_up + 1));
	verdict(fails, t0);
}

static void s7_stage(void)
{
	u64 t0, fails = 0;

	pr("S7 idle-wake start (WFE only; WFI needs GICv3 setup, not done)\n");
	t0 = cnt();
	for (int v = 0; v < NVAR; v++) {
		const struct s7var *s = &s7vars[v];
		u64 m[4] = { 0 }, vt = cnt(), per = evperiod_us(s->target_us);
		u64 est = s->sev ? s->iters * 10 : s->iters * (per + s->settle_us);

		pr("S7 var %s evstream_period=%u us settle=%u us iters=%u\n", s->name, per, s->settle_us, s->iters);
		cmd_seq++;
		for (int n = 1; n < 4; n++)
			if (core_up[n])
				post(n, CMD_S7, v);
		__asm__ volatile("sev");
		m[0] = run_s7(0, v);
		for (int n = 1; n < 4; n++) {
			if (!core_up[n])
				continue;
			/* 3x estimate + 100 ms: the cores finish within a few % of each other */
			if (!wait_done(n, us_to_ticks(est * 3 + 100000))) {
				pr("S7 core=%u no result (hung in wfe?)\n", U(n));
				core_up[n] = 0;
				fails++;
				continue;
			}
			m[n] = mb_rd(&mbox[n].res[R_S7]);
		}
		pr("S7 var %s mismatches c0=%u c1=%u c2=%u c3=%u t=%u ms\n", s->name, m[0], m[1], m[2], m[3],
		   U(ms_since(vt)));
		fails += m[0] + m[1] + m[2] + m[3];
	}
	pr("S7 %s", fails ? "FAIL" : "PASS");
	verdict(fails, t0);
}

/* ---- S5: EL1 + MMU ---- */
static void footer(void)
{
	pr("BOOTTEST DONE fails=%u mhz=%u uart_drops=%u\n", U(total_fails), pll_mhz(), uart_drops);
	for (;;)
		__asm__ volatile("wfe");
}

static void el1_main(void)
{
	struct mt r1 = { 0 }, r2 = { 0 }, r3 = { 0 };
	u64 t0 = cnt();

	pr("S5 EL1 up: CurrentEL=%u sctlr_el1=%x\n", U(curel()), RD(sctlr_el1));
	mem_test(WIN_BASE, MB(16), S5_REPS, &r1, &r2);
	cache_test(WIN_BASE, MB(S3_MB), S3_ROUNDS, &r3);
	pr("S5 %s reps=%u", r1.fails + r2.fails + r3.fails ? "FAIL" : "PASS", U(S5_REPS));
	show_mt("cached", &r1);
	show_mt("flushed", &r2);
	show_mt("cache", &r3);
	verdict(r1.fails + r2.fails + r3.fails, t0);
	footer();
}

static void s5_stage(void)
{
	pr("S5 el1-mmu start\n");
	WR(hcr_el2, 1ULL << 31);
	WR(cnthctl_el2, RD(cnthctl_el2) | 3);
	WR(cntvoff_el2, 0);
	WR(vpidr_el2, RD(midr_el1));
	WR(vmpidr_el2, RD(mpidr_el1));
	WR(cptr_el2, 0x33ff);
	WR(mdcr_el2, 0);
	WR(cpacr_el1, 3 << 20);
	WR(vbar_el1, (u64)exc_vectors);
	WR(mair_el1, MAIR_VAL);
	WR(tcr_el1, TCR_EL1_VAL);
	WR(ttbr0_el1, PT_EL1);
	__asm__ volatile("tlbi vmalle1\n dsb sy\n isb");
	/* RES1 0x30d00800 | I | C | M */
	WR(sctlr_el1, 0x30d00800ULL | (1 << 12) | (1 << 2) | 1);
	ISB();
	enter_el1(el1_main, (u64)core_stack[0] + 0x8000);
}

void boottest_main(u64 x0)
{
	u64 ctr = RD(ctr_el0);

	(void)x0;
	dline = 4UL << ((ctr >> 16) & 15);
	hz = TIMER_HZ_OVERRIDE ? TIMER_HZ_OVERRIDE : RD(cntfrq_el0);
	uart_tmo = hz * 1750 / 1000000;
	pr("\nBOOTTEST start (awto-unvr tools/boottest) EL=%u\n", U(curel()));
	if (curel() != 2) {
		pr("EL%u unsupported: needs EL2 entry\n", U(curel()));
		footer();
	}
	mmu_entry = RD(sctlr_el2) & 5;
	exc_setup();
	pr("mmu_c_at_entry=%u (bit0 M, bit2 C)\n", mmu_entry);
	s0_stage();
	build_tables(PT_EL2, 0);
	build_tables(PT_EL1, 1);
	s1_stage(mmu_entry & 1 ? "(entry state)" : "(entry state, MMU off)", mmu_entry & 1 ? S1_ITERS : S1N_ITERS,
		 mmu_entry & 1 ? exp_s1 : exp_s1n);
	if (!(mmu_entry & 1)) {
		dc_range(1, 0x02100000UL, MB(5));
		pr("MMU: enabling own EL2 tables (WB inner-shareable, 4 KiB pages over the window)\n");
		el2_mmu_on();
		s1_stage("(MMU+caches on)", S1_ITERS, exp_s1);
	}
	s2_stage();
	s3_stage();
	s4_stage();
	s6_stage();
	s7_stage();
	s5_stage();
	footer();
}
