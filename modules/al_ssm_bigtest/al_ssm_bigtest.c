// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 *
 * al_ssm_bigtest: one in-kernel skcipher request per size (4 KiB .. 256 KiB),
 * al_ssm output vs software output (#332). Result is the modprobe return code.
 * One request in flight, ascending sizes, pr_info BEFORE each submit.
 */
#include <linux/module.h>
#include <linux/crypto.h>
#include <linux/completion.h>
#include <linux/ktime.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/gfp.h>
#include <crypto/skcipher.h>

/* Wait for one request to finish: slowest expected 256 KiB request is ms-scale,
 * 5 s is a hang. On expiry: log, leak everything (DMA may be live), stay loaded. */
#define BIGTEST_TIMEOUT_MS 5000

static const unsigned int sizes[] = { 4096, 65536, 65536 + 4096, 131072, 262144 };
static unsigned int sz_override[8];
static unsigned int nsz;
module_param_array(sz_override, uint, &nsz, 0444);
MODULE_PARM_DESC(sz_override, "request sizes in bytes (ascending), replaces the default list");

struct alg_case {
	const char *hw;		/* al_ssm cra_driver_name */
	const char *sw;		/* software reference, never al_ssm */
	unsigned int keylen;
};

static const struct alg_case cases[] = {
	{ "cbc-aes-al-ssm", "cbc-aes-neon", 32 },
	{ "xts-aes-al-ssm", "xts-aes-ce", 64 },
};

struct bigreq {
	struct completion done;
	int err;
};

static bool timed_out;

static void bigtest_cb(void *data, int err)
{
	struct bigreq *b = data;

	if (err == -EINPROGRESS)
		return;
	b->err = err;
	complete(&b->done);
}

struct buf {
	struct scatterlist *sg;
	struct page **pages;
	unsigned int nents, npages, order;
	bool contig;
};

static void buf_free(struct buf *b)
{
	unsigned int i;

	if (b->contig && b->pages && b->pages[0])
		__free_pages(b->pages[0], b->order);
	else if (b->pages)
		for (i = 0; i < b->npages; i++)
			if (b->pages[i])
				__free_page(b->pages[i]);
	kfree(b->pages);
	kfree(b->sg);
	memset(b, 0, sizeof(*b));
}

/* Bytes of entry @i: a page, the remainder for the last paged entry. */
static unsigned int ent_len(const struct buf *b, unsigned int i, unsigned int len)
{
	if (b->contig)
		return len;
	return i == b->npages - 1 ? len - i * PAGE_SIZE : PAGE_SIZE;
}

/* contig: one sg entry of len bytes (exercises the descriptor split);
 * else one sg entry per page. */
static int buf_alloc(struct buf *b, unsigned int len, bool contig)
{
	unsigned int i;

	memset(b, 0, sizeof(*b));
	b->contig = contig;
	b->npages = contig ? 1 : DIV_ROUND_UP(len, PAGE_SIZE);
	b->nents = b->npages;
	b->order = contig ? get_order(len) : 0;
	b->pages = kcalloc(b->npages, sizeof(*b->pages), GFP_KERNEL);
	b->sg = kcalloc(b->nents, sizeof(*b->sg), GFP_KERNEL);
	if (!b->pages || !b->sg)
		goto fail;
	sg_init_table(b->sg, b->nents);
	for (i = 0; i < b->npages; i++) {
		b->pages[i] = alloc_pages(GFP_KERNEL, b->order);
		if (!b->pages[i])
			goto fail;
		sg_set_page(&b->sg[i], b->pages[i], ent_len(b, i, len), 0);
	}
	sg_mark_end(&b->sg[b->nents - 1]);
	return 0;
fail:
	buf_free(b);
	return -ENOMEM;
}

static void buf_fill(struct buf *b, unsigned int len)
{
	u32 x = 0x12345678;
	u8 *p;
	unsigned int i, j, n;

	for (i = 0; i < b->npages; i++) {
		p = page_address(b->pages[i]);
		n = ent_len(b, i, len);
		for (j = 0; j < n; j++) {
			x = x * 1664525 + 1013904223;
			p[j] = x >> 24;
		}
	}
}

static bool buf_equal(struct buf *a, struct buf *b, unsigned int len)
{
	unsigned int n = len, off = 0, chunk;
	unsigned int ai, bi, ao = 0, bo = 0;
	u8 *pa, *pb;

	ai = bi = 0;
	while (off < n) {
		pa = page_address(a->pages[ai]) + ao;
		pb = page_address(b->pages[bi]) + bo;
		chunk = min3(n - off,
			     ent_len(a, ai, len) - ao,
			     ent_len(b, bi, len) - bo);
		if (memcmp(pa, pb, chunk))
			return false;
		off += chunk;
		ao += chunk;
		bo += chunk;
		if (ao == ent_len(a, ai, len)) {
			ai++;
			ao = 0;
		}
		if (bo == ent_len(b, bi, len)) {
			bi++;
			bo = 0;
		}
	}
	return true;
}

/* returns 0, or -errno; *us = elapsed microseconds */
static int run_one(struct crypto_skcipher *tfm, struct buf *src, struct buf *dst,
		   unsigned int len, s64 *us)
{
	struct skcipher_request *req;
	struct bigreq *b;
	u8 iv[16];
	ktime_t t0;
	int rc;

	b = kzalloc(sizeof(*b), GFP_KERNEL);
	req = skcipher_request_alloc(tfm, GFP_KERNEL);
	if (!b || !req) {
		kfree(b);
		skcipher_request_free(req);
		return -ENOMEM;
	}
	init_completion(&b->done);
	memset(iv, 0x5a, sizeof(iv));
	skcipher_request_set_callback(req, CRYPTO_TFM_REQ_MAY_SLEEP, bigtest_cb, b);
	skcipher_request_set_crypt(req, src->sg, dst->sg, len, iv);

	t0 = ktime_get();
	rc = crypto_skcipher_encrypt(req);
	if (rc == -EINPROGRESS) {
		if (!wait_for_completion_timeout(&b->done,
						 msecs_to_jiffies(BIGTEST_TIMEOUT_MS))) {
			pr_emerg("al_ssm_bigtest: TIMEOUT %u bytes after %d ms, leaking req/buffers\n",
				 len, BIGTEST_TIMEOUT_MS);
			timed_out = true;
			return -ETIMEDOUT;	/* b, req deliberately leaked */
		}
		rc = b->err;
	}
	*us = ktime_us_delta(ktime_get(), t0);
	kfree(b);
	skcipher_request_free(req);
	return rc;
}

static int run_case(const struct alg_case *c)
{
	struct crypto_skcipher *hw, *sw;
	u8 key[64];
	unsigned int si, k;
	int fails = 0, rc;

	hw = crypto_alloc_skcipher(c->hw, 0, 0);
	if (IS_ERR(hw)) {
		pr_err("al_ssm_bigtest: FAIL alloc %s: %ld (al_ssm loaded?)\n",
		       c->hw, PTR_ERR(hw));
		return 1;
	}
	sw = crypto_alloc_skcipher(c->sw, 0, 0);
	if (IS_ERR(sw)) {
		pr_err("al_ssm_bigtest: FAIL alloc %s: %ld\n", c->sw, PTR_ERR(sw));
		crypto_free_skcipher(hw);
		return 1;
	}
	pr_info("al_ssm_bigtest: %s hw=%s sw=%s\n", c->hw,
		crypto_tfm_alg_driver_name(crypto_skcipher_tfm(hw)),
		crypto_tfm_alg_driver_name(crypto_skcipher_tfm(sw)));
	for (k = 0; k < sizeof(key); k++)
		key[k] = k * 7 + 3;
	if (crypto_skcipher_setkey(hw, key, c->keylen) ||
	    crypto_skcipher_setkey(sw, key, c->keylen)) {
		pr_err("al_ssm_bigtest: FAIL setkey %s\n", c->hw);
		fails = 1;
		goto out;
	}

	for (si = 0; si < (nsz ? nsz : ARRAY_SIZE(sizes)); si++) {
		unsigned int len = nsz ? sz_override[si] : sizes[si];
		int layout;

		for (layout = 0; layout < 2; layout++) {
			bool contig = layout;
			struct buf src, dhw, dsw;
			s64 us = 0, usw;
			bool ok = false;

			if (buf_alloc(&src, len, contig) ||
			    buf_alloc(&dhw, len, contig) ||
			    buf_alloc(&dsw, len, contig)) {
				pr_err("al_ssm_bigtest: FAIL %s %u %s: -ENOMEM\n",
				       c->hw, len, contig ? "contig" : "paged");
				fails++;
				continue;
			}
			buf_fill(&src, len);
			pr_info("al_ssm_bigtest: submit %s %u bytes %s\n",
				c->hw, len, contig ? "contig" : "paged");
			rc = run_one(hw, &src, &dhw, len, &us);
			if (rc == -ETIMEDOUT)
				return fails + 1;	/* leak, stay loaded */
			if (!rc)
				rc = run_one(sw, &src, &dsw, len, &usw);
			if (!rc)
				ok = buf_equal(&dhw, &dsw, len);
			pr_info("al_ssm_bigtest: %s %s %u bytes %s %lld us rc=%d\n",
				ok ? "PASS" : "FAIL", c->hw, len,
				contig ? "contig" : "paged", us, rc);
			if (!ok)
				fails++;
			buf_free(&src);
			buf_free(&dhw);
			buf_free(&dsw);
		}
	}
out:
	crypto_free_skcipher(sw);
	crypto_free_skcipher(hw);
	return fails;
}

static int __init bigtest_init(void)
{
	unsigned int i;
	int fails = 0;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		fails += run_case(&cases[i]);
		if (timed_out)
			break;
	}
	if (timed_out) {
		pr_emerg("al_ssm_bigtest: HUNG, staying loaded (request leaked)\n");
		return 0;
	}
	pr_info("al_ssm_bigtest: %s (%d failures)\n", fails ? "FAIL" : "ALL PASS", fails);
	return fails ? -EAGAIN : 0;
}

static void __exit bigtest_exit(void)
{
}

module_init(bigtest_init);
module_exit(bigtest_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("al_ssm >64 KiB single-request hardware test (#332)");
