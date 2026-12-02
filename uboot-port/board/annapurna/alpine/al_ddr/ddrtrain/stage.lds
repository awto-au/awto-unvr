/* SPDX-License-Identifier: GPL-2.0-or-later */
/* DDR retrain SRAM stage (#393). STAGE_BASE / STAGE_LIMIT / STAGE_STACK via --defsym. */
OUTPUT_ARCH(aarch64)
ENTRY(_head)

SECTIONS
{
	. = STAGE_BASE;
	.text : {
		KEEP(*(.text.head))
		*(.text .text.*)
	}
	.rodata : ALIGN(8) {
		*(.rodata .rodata.*)
	}
	.data : ALIGN(8) {
		*(.data .data.*)
		LONG(0)		/* .data never empty, so objcopy's binary ends at __image_end */
		. = ALIGN(8);
	}
	__image_end = .;
	.bss (NOLOAD) : ALIGN(16) {
		__bss_start = .;
		*(.bss .bss.* COMMON)
		. = ALIGN(8);
		__bss_end = .;
	}
	. = ALIGN(16);
	. = . + STAGE_STACK;
	__stack_top = .;
	__mem_end = .;

	/DISCARD/ : {
		*(.comment) *(.note*) *(.eh_frame*) *(.interp) *(.dynamic)
	}
	ASSERT(__mem_end - STAGE_BASE <= STAGE_LIMIT, "ddrtrain stage exceeds its SRAM budget")
}
