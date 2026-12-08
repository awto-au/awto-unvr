// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Minimal LZMA-alone decoder (format: LZMA SDK "LzmaSpec" reference decoder).
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */

#include "lzma_dec.h"

#define LC		3
#define LP		0
#define PB		2
#define PROB_INIT	1024
#define TOP		(1U << 24)
#define PET_BYTES	0x10000	/* pet hook period, output bytes */

struct len_dec {
	uint16_t choice, choice2, low[16][8], mid[16][8], high[256];
};

struct probs {
	uint16_t is_match[12 << 4], is_rep[12], is_rep_g0[12], is_rep_g1[12], is_rep_g2[12];
	uint16_t is_rep0_long[12 << 4], pos_slot[4][64], pos_dec[115], align[16];
	struct len_dec len, rep_len;
	uint16_t literal[0x300 << (LC + LP)];
};

struct rc {
	const uint8_t *p, *end;
	uint32_t range, code;
	int err;
};

static unsigned int bit(struct rc *r, uint16_t *prob)
{
	uint32_t bound = (r->range >> 11) * *prob;
	unsigned int b;

	if (r->code < bound) {
		r->range = bound;
		*prob += (2048 - *prob) >> 5;
		b = 0;
	} else {
		r->range -= bound;
		r->code -= bound;
		*prob -= *prob >> 5;
		b = 1;
	}
	if (r->range < TOP) {
		r->range <<= 8;
		if (r->p >= r->end) {
			r->err = 1;
			return b;
		}
		r->code = (r->code << 8) | *r->p++;
	}
	return b;
}

static unsigned int tree(struct rc *r, uint16_t *probs, unsigned int nbits)
{
	unsigned int m = 1, i;

	for (i = 0; i < nbits; i++)
		m = (m << 1) + bit(r, probs + m);
	return m - (1U << nbits);
}

static unsigned int tree_rev(struct rc *r, uint16_t *probs, unsigned int nbits)
{
	unsigned int m = 1, sym = 0, i, b;

	for (i = 0; i < nbits; i++) {
		b = bit(r, probs + m);
		m = (m << 1) + b;
		sym |= b << i;
	}
	return sym;
}

static uint32_t direct(struct rc *r, unsigned int nbits)
{
	uint32_t res = 0, t;

	while (nbits--) {
		r->range >>= 1;
		r->code -= r->range;
		t = 0 - (r->code >> 31);
		r->code += r->range & t;
		if (r->range < TOP) {
			r->range <<= 8;
			if (r->p >= r->end)
				r->err = 1;
			else
				r->code = (r->code << 8) | *r->p++;
		}
		res = (res << 1) + t + 1;
	}
	return res;
}

static unsigned int len_decode(struct rc *r, struct len_dec *l, unsigned int pos_state)
{
	if (!bit(r, &l->choice))
		return tree(r, l->low[pos_state], 3);
	if (!bit(r, &l->choice2))
		return 8 + tree(r, l->mid[pos_state], 3);
	return 16 + tree(r, l->high, 8);
}

static void init_probs(uint16_t *p, size_t n)
{
	while (n--)
		*p++ = PROB_INIT;
}

int lzma_decode(uint8_t *dst, size_t dstlen, const uint8_t *src, size_t srclen, void *work,
		void (*pet)(void))
{
	struct probs *pr = work;
	struct rc r;
	size_t pos = 0, next_pet = PET_BYTES;
	uint32_t rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;
	unsigned int state = 0, i;

	if (srclen < 13 + 5 || src[0] != ((PB * 5 + LP) * 9 + LC))
		return -1;
	r.p = src + 13;
	r.end = src + srclen;
	r.err = 0;
	if (*r.p++ != 0)
		return -1;
	r.code = 0;
	for (i = 0; i < 4; i++)
		r.code = (r.code << 8) | *r.p++;
	r.range = 0xffffffffU;
	init_probs((uint16_t *)pr, sizeof(*pr) / 2);

	while (pos < dstlen && !r.err) {
		unsigned int ps = pos & ((1U << PB) - 1);
		size_t len;

		if (pet && pos >= next_pet) {
			pet();
			next_pet += PET_BYTES;
		}
		if (!bit(&r, &pr->is_match[(state << 4) + ps])) {
			unsigned int prev = pos ? dst[pos - 1] : 0, sym = 1;
			uint16_t *lp = pr->literal + 0x300 * (prev >> (8 - LC));

			if (state >= 7) {
				unsigned int mb = dst[pos - rep0 - 1], mbit, b;

				do {
					mbit = (mb >> 7) & 1;
					mb <<= 1;
					b = bit(&r, &lp[((1 + mbit) << 8) + sym]);
					sym = (sym << 1) | b;
					if (mbit != b)
						break;
				} while (sym < 0x100);
			}
			while (sym < 0x100)
				sym = (sym << 1) | bit(&r, &lp[sym]);
			dst[pos++] = (uint8_t)sym;
			state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
			continue;
		}
		if (bit(&r, &pr->is_rep[state])) {
			if (!pos)
				return -1;
			if (!bit(&r, &pr->is_rep_g0[state])) {
				if (!bit(&r, &pr->is_rep0_long[(state << 4) + ps])) {
					state = state < 7 ? 9 : 11;
					dst[pos] = dst[pos - rep0 - 1];
					pos++;
					continue;
				}
			} else {
				uint32_t d;

				if (!bit(&r, &pr->is_rep_g1[state])) {
					d = rep1;
				} else {
					if (!bit(&r, &pr->is_rep_g2[state])) {
						d = rep2;
					} else {
						d = rep3;
						rep3 = rep2;
					}
					rep2 = rep1;
				}
				rep1 = rep0;
				rep0 = d;
			}
			len = len_decode(&r, &pr->rep_len, ps);
			state = state < 7 ? 8 : 11;
		} else {
			unsigned int slot, nd;

			rep3 = rep2;
			rep2 = rep1;
			rep1 = rep0;
			len = len_decode(&r, &pr->len, ps);
			state = state < 7 ? 7 : 10;
			slot = tree(&r, pr->pos_slot[len < 4 ? len : 3], 6);
			if (slot < 4) {
				rep0 = slot;
			} else {
				nd = (slot >> 1) - 1;
				rep0 = (2U | (slot & 1)) << nd;
				if (slot < 14) {
					rep0 += tree_rev(&r, pr->pos_dec + rep0 - slot, nd);
				} else {
					rep0 += direct(&r, nd - 4) << 4;
					rep0 += tree_rev(&r, pr->align, 4);
				}
			}
			if (rep0 == 0xffffffffU)
				break;	/* end marker */
		}
		len += 2;
		if (rep0 >= pos)
			return -1;
		while (len-- && pos < dstlen) {
			dst[pos] = dst[pos - rep0 - 1];
			pos++;
		}
	}
	return (pos == dstlen && !r.err) ? 0 : -1;
}
