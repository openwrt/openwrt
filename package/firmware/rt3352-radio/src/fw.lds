/* SPDX-License-Identifier: GPL-2.0-or-later */
OUTPUT_ARCH(mips)
ENTRY(_start)
SECTIONS
{
	. = 0x80001000;
	.text : { KEEP(*(.start)) *(.text .text.*) }
	.rodata : { *(.rodata .rodata.* .sdata2*) }
	.data : { *(.data .data.* .sdata .sdata.*) . = ALIGN(4); }
	__bss_start = .;
	.bss : { *(.sbss .sbss.* .scommon .bss .bss.* COMMON) . = ALIGN(16); }
	__bss_end = .;
	. = ALIGN(16);
	. += 8192;
	__stack_top = .;
	. = ALIGN(4096);
	.dma (NOLOAD) : { *(.dma) }
	__end = .;
	ASSERT(__end < 0x80800000, "does not fit into 8 MB")
	/DISCARD/ : { *(.reginfo) *(.MIPS.*) *(.pdr) *(.comment) *(.gnu.*) *(.note*) }
}
