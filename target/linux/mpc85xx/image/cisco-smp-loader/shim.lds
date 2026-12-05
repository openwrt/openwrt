/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Linker script for Cisco AP3G2 pre-kernel SMP shim loader.
 */
OUTPUT_ARCH(powerpc:common)
ENTRY(_start)

SECTIONS {
	.text : {
		*(.text*)
		*(.rodata*)
	}
	/DISCARD/ : {
		*(.comment)
		*(.note*)
		*(.eh_frame*)
	}
}
