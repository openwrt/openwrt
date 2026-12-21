/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Entry stub for HP U-Boot 20.18 on the MSM720.
 *
 * HP bootm jumps here with the old bd_t convention and no device tree.
 * The stub flushes the caches over the image, checks the FDT magic,
 * prints 'S' and 'F' (or 'x' for a bad FDT) on DUART0 and enters the
 * zImage wrapper with the ePAPR convention:
 * r3 = FDT, r4 = r5 = 0, r6 = ePAPR magic, r7 = IMA size.
 * Defines: FDT_ADDR (FDT embedded after the stub), IMA_HI (IMA size >> 16),
 * WRAP_ADDR (zImage wrapper link address).
 */
	.text
_start:
	lis	12, 0x100		/* ~20 ms: let U-Boot's UART FIFO drain */
	mtctr	12
1:	bdnz	1b
	lis	8, 0xffe0
	ori	8, 8, 0x4500		/* r8 = DUART0 */
	li	9, 'S'
	bl	putc

	/* --- caches over stub, FDT and wrapper (0x2ff0000 .. 0x4000000) --- */
	lis	10, 0x2ff
	lis	11, 0x400
2:	dcbst	0, 10
	addi	10, 10, 32
	cmplw	10, 11
	blt	2b
	sync
	lis	10, 0x2ff
3:	icbi	0, 10
	addi	10, 10, 32
	cmplw	10, 11
	blt	3b
	sync
	isync

	/* --- FDT check --- */
	lis	3, FDT_ADDR@h
	ori	3, 3, FDT_ADDR@l
	lwz	10, 0(3)
	lis	11, 0xd00e
	addi	11, 11, -0x113	/* 0xd00dfeed */
	li	9, 'F'
	cmpw	10, 11
	beq	4f
	li	9, 'x'
4:	bl	putc
	li	9, 13
	bl	putc
	li	9, 10
	bl	putc

	/* --- ePAPR handoff --- */
	lis	3, FDT_ADDR@h
	ori	3, 3, FDT_ADDR@l
	li	4, 0
	li	5, 0
	lis	6, 0x4550
	ori	6, 6, 0x4150		/* 'EPAP' */
	lis	7, IMA_HI
	lis	12, WRAP_ADDR@h
	ori	12, 12, WRAP_ADDR@l
	mtctr	12
	bctr

/* putc(r9): wait for THRE (LSR bit 5), then store. Clobbers r0. */
putc:
	lbz	0, 5(8)
	andi.	0, 0, 0x20
	beq	putc
	stb	9, 0(8)
	sync
	blr
