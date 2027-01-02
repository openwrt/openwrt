/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Second stage loader for SnapGear SG5x0 boards
 *
 * Copyright (C) 2026 Zoltan HERPAI <wigyori@uid0.hu>
 *
 * The addresses here and in loader.lds are verified on the SG580 only. The
 * name covers the board family this loader may be reused for.
 *
 * The boot loader copies 1 MB, starting at the kernel offset given in the
 * image header, to 0x01600000 and jumps there. This code fetches the rest of
 * the kernel from flash and puts it behind the first part, so that the whole
 * zImage can run in place.
 *
 * On entry the MMU is off and the CPU is big-endian. If the kernel turns out
 * to be incomplete we return to the boot loader, which then offers its
 * recovery menu. For this r4, r5 and sp must keep their values, and the RAM
 * from 0x03ff0000 up must not be touched.
 */

#define UART0_BASE	0xc8000000
#define UART_THR	0x00
#define UART_LSR	0x14
#define UART_LSR_TEMT	0x40

#define GPIO_BASE	0xc8004000
#define GPIO_GPCLK	0x18
#define GPCLK_CLK0	0x1ff		/* clock 0 on GPIO 14, TC 15, DC 15 */

#define ATAG_LIST	0x100

#define CR_M		0x0001		/* MMU */
#define CR_C		0x0004		/* D-cache */

#define END_MAGIC	0x35783045	/* "5x0E" */

	.arch	armv5te
	.arm

/*
 * Image header: the magic and the little-endian offset of the payload. The
 * linker script pads it to that offset.
 */
	.section .header, "a"
	.byte	0x45, 0x3d, 0xcd, 0x28
	.byte	0x00, 0x10, 0x00, 0x00

	.text
	.global	_start
_start:
	mov	r12, lr

	/*
	 * An external watchdog wants to see level changes on GPIO 14. Nobody
	 * provides them until the watchdog driver of the kernel is up, so let
	 * the clock generator do it. The upper half of the register controls
	 * GPIO 15.
	 */
	ldr	r0, =GPIO_BASE
	ldr	r1, [r0, #GPIO_GPCLK]
	ldr	r2, =GPCLK_CLK0
	mov	r1, r1, lsr #16
	orr	r1, r2, r1, lsl #16
	str	r1, [r0, #GPIO_GPCLK]

	adr	r0, msg_start
	bl	puts

#ifdef SOURCE_flash
	ldr	r6, =FLASH_REST
	ldr	r7, =RAM_REST
	ldr	r8, =_image_end
1:	cmp	r7, r8
	bhs	2f
	ldr	r0, [r6], #4
	str	r0, [r7], #4
	movs	r0, r7, lsl #14			@ one dot every 256 KB
	moveq	r0, #'.'
	bleq	putc
	b	1b
2:
#endif

	/* The last word is missing if the image was not written completely */
	ldr	r0, =_image_end
	ldr	r0, [r0, #-4]
	ldr	r1, =END_MAGIC
	cmp	r0, r1
	bne	bad_image

	adr	r0, msg_kernel
	bl	puts
	bl	flush

	/* Supervisor mode, IRQ and FIQ off */
	msr	cpsr_c, #0xd3

	/*
	 * Remove the ATAG list of the boot loader. Its command line disables
	 * the console, in case the kernel ever looks at it.
	 */
	mov	r0, #0
	mov	r1, #ATAG_LIST
	str	r0, [r1]
	str	r0, [r1, #4]

	/* Drain the write buffer, then switch the MMU and the D-cache off */
	mcr	p15, 0, r0, c7, c10, 4
	mrc	p15, 0, r1, c1, c0, 0
	bic	r1, r1, #(CR_C | CR_M)
	mcr	p15, 0, r1, c1, c0, 0
	mrc	p15, 0, r1, c2, c0, 0		@ wait for CP15
	mov	r1, r1
	sub	pc, pc, #4

	/* Invalidate both caches and the branch target buffer */
	mcr	p15, 0, r0, c7, c7, 0
	mrc	p15, 0, r1, c2, c0, 0		@ wait for CP15
	mov	r1, r1
	sub	pc, pc, #4

	/* r0 = 0, no machine ID, no boot parameters: the DTB is appended */
	mvn	r1, #0
	mov	r2, #0
	ldr	pc, =kernel

bad_image:
	adr	r0, msg_bad
	bl	puts
	mov	pc, r12

/* Print the string at r0. Clobbers r0-r3, r9 and lr */
puts:
	mov	r3, r0
	mov	r9, lr
1:	ldrb	r0, [r3], #1
	cmp	r0, #0
	moveq	pc, r9
	bl	putc
	b	1b

/* Print the character in r0. Clobbers r1 and r2 */
putc:
	ldr	r1, =UART0_BASE
1:	ldr	r2, [r1, #UART_LSR]
	tst	r2, #UART_LSR_TEMT
	beq	1b
	str	r0, [r1, #UART_THR]
	mov	pc, lr

/* Wait until the last character has left the UART. Clobbers r1 and r2 */
flush:
	ldr	r1, =UART0_BASE
1:	ldr	r2, [r1, #UART_LSR]
	tst	r2, #UART_LSR_TEMT
	beq	1b
	mov	pc, lr

	.ltorg

msg_start:
#ifdef SOURCE_flash
	.asciz	"\r\nSG5x0 loader: reading kernel from flash "
#else
	.asciz	"\r\nSG5x0 loader: kernel is in RAM "
#endif
msg_kernel:
	.asciz	"ok\r\nStarting kernel\r\n"
msg_bad:
	.asciz	"failed\r\nKernel is incomplete, returning to the boot loader\r\n"
	.balign	4

	.section .kernel, "a"
	.balign	32
kernel:
	.incbin	KERNEL_FILE
	.balign	4
	.word	END_MAGIC
