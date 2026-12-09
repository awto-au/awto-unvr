// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Awto / Daniel Tyrrell
/* Host driver for uboot-port alu_eth_sfp_derive.c: reads a raw A0h image from
 * argv[1], prints "media=<name> dac=<0|1> len=<n> f1000=<0|1>". */
#include <stdio.h>
#include <string.h>
#include "alu_eth_sfp.h"

int main(int argc, char **argv)
{
	unsigned char buf[ALU_SFP_A0_LEN] = { 0 };
	struct alu_eth_sfp_cfg c;
	FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
	size_t n;

	if (!f)
		return 2;
	n = fread(buf, 1, sizeof(buf), f);
	fclose(f);
	if (n < sizeof(buf))
		n = 0;	/* unreadable / short: derive must refuse */
	alu_eth_sfp_derive(buf, n ? n : 0, &c);
	printf("media=%s dac=%d len=%u f1000=%d\n", c.media, c.dac, c.dac_len, c.force_1000x);
	return 0;
}
