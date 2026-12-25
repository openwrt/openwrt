/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The boot ROM copies the image to 0x80001000 and jumps to its first byte.
 *
 * Copyright (C) 2026 Josef H.B. Schneider <git@netpage.dk>
 */
#define zero	$0
#define a0	$4
#define a1	$5
#define a2	$6
#define t0	$8
#define t1	$9
#define t2	$10
#define t3	$11
#define t4	$12
#define t5	$13
#define s0	$16
#define s1	$17
#define s2	$18
#define t9	$25
#define sp	$29
	.set	noreorder
	.set	noat
	.section .start, "ax"
	.globl	_start
_start:
	lui	t0, 0x0040		/* Status: no interrupts, kernel mode, BEV */
	mtc0	t0, $12
	b	setup
	 mtc0	zero, $13

	.org	0x80
	b	trap
	 nop
	.org	0x100
	b	trap
	 nop
	.org	0x180
trap:	mfc0	a0, $13			/* Cause */
	mfc0	a1, $14			/* EPC */
	mfc0	a2, $8			/* BadVAddr */
	lui	sp, %hi(__stack_top)
	addiu	sp, sp, %lo(__stack_top)
	lui	t9, %hi(crash)
	addiu	t9, t9, %lo(crash)
	jr	t9
	 addiu	sp, sp, -32

	.org	0x200
setup:	lui	t0, %hi(_start)		/* exception vectors are at our start */
	addiu	t0, t0, %lo(_start)
	ehb
	mtc0	t0, $15, 1
	ehb
	mtc0	zero, $12
	ehb
	/* continue uncached while touching the caches */
	lui	t0, %hi(1f)
	addiu	t0, t0, %lo(1f)
	lui	t1, 0x2000
	or	t0, t0, t1
	jr	t0
	 nop
1:	mfc0	s0, $16, 0		/* Config as the ROM left it */
	mfc0	s1, $16, 1
	/* D-cache size: sets = 64 << DS, line = 2 << DL, ways = DA + 1 */
	ext	t0, s1, 13, 3
	li	t1, 64
	sllv	t0, t1, t0
	ext	t2, s1, 10, 3
	li	t1, 2
	sllv	t2, t1, t2		/* line size */
	ext	t3, s1, 7, 3
	addiu	t3, t3, 1
	mul	t0, t0, t3
	mul	t0, t0, t2		/* bytes */
	lui	t1, 0x8000
	addu	t0, t0, t1
	mtc0	zero, $28, 0		/* TagLo */
	mtc0	zero, $28, 2
	andi	t4, s0, 7
	li	t5, 2
	beq	t4, t5, 3f		/* ROM ran uncached: tags are garbage */
	 nop
2:	cache	0x01, 0(t1)		/* index writeback invalidate D */
	addu	t1, t1, t2
	bne	t1, t0, 2b
	 nop
	b	4f
	 nop
3:	cache	0x09, 0(t1)		/* index store tag D */
	addu	t1, t1, t2
	bne	t1, t0, 3b
	 nop
4:	sync
	/* I-cache */
	ext	t0, s1, 22, 3
	li	t1, 64
	sllv	t0, t1, t0
	ext	t2, s1, 19, 3
	li	t1, 2
	sllv	t2, t1, t2
	ext	t3, s1, 16, 3
	addiu	t3, t3, 1
	mul	t0, t0, t3
	mul	t0, t0, t2
	lui	t1, 0x8000
	addu	t0, t0, t1
5:	cache	0x08, 0(t1)		/* index store tag I */
	addu	t1, t1, t2
	bne	t1, t0, 5b
	 nop
	ins	s0, zero, 0, 3
	ori	t4, s0, 3		/* KSEG0: cached, write back */
	mfc0	s2, $16, 0
	mtc0	t4, $16, 0
	ehb
	lui	t0, %hi(__bss_start)
	addiu	t0, t0, %lo(__bss_start)
	lui	t1, %hi(__bss_end)
	addiu	t1, t1, %lo(__bss_end)
6:	sw	zero, 0(t0)
	addiu	t0, t0, 4
	sltu	t2, t0, t1
	bnez	t2, 6b
	 nop
	lui	sp, %hi(__stack_top)
	addiu	sp, sp, %lo(__stack_top)
	addiu	sp, sp, -32
	move	a0, s2
	move	a1, s1
	lui	t9, %hi(main)
	addiu	t9, t9, %lo(main)
	jr	t9
	 nop
