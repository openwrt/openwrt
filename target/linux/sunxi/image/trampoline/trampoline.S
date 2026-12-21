/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Relocation trampoline for booting a mainline arm64 kernel through an
 * Allwinner 32-bit vendor U-Boot. The payload placed right behind this
 * loader starts with two little-endian 64-bit words, the kernel size and
 * the DTB size, followed by the kernel and the DTB. The kernel is copied
 * to a 2 MiB-aligned address and entered with x0 pointing at the DTB.
 */
#ifndef KERNEL_ADDR
#define KERNEL_ADDR	0x50000000
#endif
#ifndef DTB_ADDR
#define DTB_ADDR	0x4a000000
#endif

	.text
	.globl _start
_start:
	adr	x1, payload
	ldp	x3, x6, [x1], #16
	movz	x2, #(KERNEL_ADDR >> 16), lsl #16
1:	ldp	x4, x5, [x1], #16
	stp	x4, x5, [x2], #16
	subs	x3, x3, #16
	b.gt	1b
	movz	x2, #(DTB_ADDR >> 16), lsl #16
	mov	x0, x2
2:	ldp	x4, x5, [x1], #16
	stp	x4, x5, [x2], #16
	subs	x6, x6, #16
	b.gt	2b
	mov	x1, #0
	mov	x2, #0
	mov	x3, #0
	movz	x16, #(KERNEL_ADDR >> 16), lsl #16
	br	x16
	.balign 16
payload:
