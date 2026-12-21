/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Linker script for Cisco AP3G2 P1023 secondary-core boot page (4 KiB at 0xfffff000).
 */
OUTPUT_ARCH(powerpc:common)
ENTRY(_start)

SECTIONS {
	. = 0xfffff000;
	.text : {
		*(.text*)
	}
	/DISCARD/ : {
		*(.comment)
		*(.note*)
		*(.eh_frame*)
	}
}
