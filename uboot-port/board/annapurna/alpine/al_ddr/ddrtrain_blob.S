/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The DDR retrain SRAM stage images (#393), one per SRAM link address.
 * Built by scripts/ddrtrain_stage.py into this object dir before the make.
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */

	.section .rodata.ddrtrain, "a"

	.balign	8
	.globl	ddrtrain_stage_eth
	.globl	ddrtrain_stage_eth_end
ddrtrain_stage_eth:
	.incbin	DDRTRAIN_BIN_ETH
	.balign	8
ddrtrain_stage_eth_end:

	.balign	8
	.globl	ddrtrain_stage_ll
	.globl	ddrtrain_stage_ll_end
ddrtrain_stage_ll:
	.incbin	DDRTRAIN_BIN_LL
	.balign	8
ddrtrain_stage_ll_end:

/* Packed copy of the U-Boot without this payload (scripts/uboot-build.py); empty in pass 1 of the build. */
	.balign	8
	.globl	ddrtrain_payload
	.globl	ddrtrain_payload_end
ddrtrain_payload:
	.incbin	DDRTRAIN_PAYLOAD
	.balign	8
ddrtrain_payload_end:
