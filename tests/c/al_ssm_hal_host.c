/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host harness for modules/al_ssm/al_hal_ssm_crypto.c (#412): SA template + IV equals a full
 * SA init, and the batched doorbell rings rx before tx with the summed counts. */
#include <stdio.h>
#include <string.h>
#include "al_hal_ssm_crypto.h"

unsigned int host_fifo_writes, host_fifo_reads;
void *host_fifo_addr;

static struct al_ssm_dma dma;
static union udma_q_regs rx_regs;
static struct al_udma_q rx_q, tx_q;
static uint32_t rx_at_tx, tx_count;

int al_udma_q_handle_get(struct al_udma *udma, uint32_t qid, struct al_udma_q **q)
{
	*q = (udma == &dma.m2m_udma.rx_udma) ? &rx_q : &tx_q;
	return 0;
}

uint32_t al_udma_cdesc_packet_get(struct al_udma_q *q, volatile union al_udma_cdesc **cdesc)
{
	return 0;
}

int al_ssm_dma_action(struct al_ssm_dma *dma, uint32_t qid, int tx_descs)
{
	rx_at_tx = rx_regs.rings.drtp_inc;	/* rx must already be rung */
	tx_count = tx_descs;
	return 0;
}

static void fill(struct al_crypto_sa *sa, const uint8_t *iv)
{
	int i;

	memset(sa, 0, sizeof(*sa));
	sa->sa_op = AL_CRYPT_ENC;
	sa->enc_type = AL_CRYPT_AES_XTS;
	sa->aes_ksize = AL_CRYPT_AES_256;
	sa->cntr_size = AL_CRYPT_CNTR_128_BIT;
	for (i = 0; i < 32; i++) {
		sa->enc_key[i] = i + 1;
		sa->enc_xts_tweak_key[i] = 0x80 + i;
	}
	memcpy(sa->enc_iv, iv, 16);
}

int main(void)
{
	static struct al_crypto_sa sa;
	static struct al_crypto_hw_sa full, tmpl;
	uint8_t zero[16] = { 0 }, iv[16];
	int n, i;

	for (n = 0; n < 4; n++) {
		for (i = 0; i < 16; i++)
			iv[i] = n * 17 + i * 3 + 1;
		memset(&full, 0, sizeof(full));
		fill(&sa, iv);
		al_crypto_hw_sa_init(&sa, &full);
		memset(&tmpl, 0, sizeof(tmpl));
		fill(&sa, zero);
		al_crypto_hw_sa_init(&sa, &tmpl);
		al_crypto_hw_sa_set_enc_iv(&tmpl, iv);
		if (memcmp(&full, &tmpl, sizeof(full))) {
			printf("FAIL sa mismatch %d\n", n);
			return 1;
		}
	}
	printf("sa template + iv == full init\n");

	rx_q.q_regs = &rx_regs;
	rx_q.size = 256;
	if (al_crypto_dma_doorbell(&dma, 0, 5, 12) || rx_at_tx != 5 || tx_count != 12) {
		printf("FAIL doorbell rx_at_tx=%u tx=%u\n", rx_at_tx, tx_count);
		return 1;
	}
	printf("doorbell: rx 5 then tx 12\n");
	return 0;
}
