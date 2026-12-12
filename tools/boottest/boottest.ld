/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Awto / Daniel Tyrrell */
/* Linked and loaded at 0x02100000: absolute literal pools, no relocation. */
ENTRY(_start)
SECTIONS
{
	. = 0x02100000;
	.text : { *(.text.start) *(.text*) }
	.rodata : { *(.rodata*) }
	.data : { *(.data*) }
	__image_end = .;
	. = ALIGN(64);
	__bss_start = .;
	.bss (NOLOAD) : { *(.bss*) *(COMMON) }
	. = ALIGN(64);
	__bss_end = .;
	ASSERT(. < 0x02600000, "boottest image + bss overruns the page-table area")
}
