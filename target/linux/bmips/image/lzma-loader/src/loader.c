// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * LZMA compressed kernel loader for BMIPS based boards
 *
 * Copyright (C) 2011 Gabor Juhos <juhosg@openwrt.org>
 *
 * Some parts of this code was based on the OpenWrt specific lzma-loader
 * for the BCM47xx and ADM5120 based boards:
 *	Copyright (C) 2004 Manuel Novoa III (mjn3@codepoet.org)
 *	Copyright (C) 2005 Mineharu Takahara <mtakahar@yahoo.com>
 *	Copyright (C) 2005 by Oleg I. Vdovikin <oleg@cs.msu.su>
 *
 * The image_header structure has been taken from the U-Boot project.
 *	(C) Copyright 2008 Semihalf
 *	(C) Copyright 2000-2005
 *	Wolfgang Denk, DENX Software Engineering, wd@denx.de.
 */

#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "cache.h"
#include "printf.h"
#include "LzmaDecode.h"

#define KSEG0			0x80000000
#define KSEG1			0xa0000000

#define KSEG1ADDR(a)		((((unsigned)(a)) & 0x1fffffffU) | KSEG1)

#undef LZMA_DEBUG

#ifdef LZMA_DEBUG
#  define DBG(f, a...)	printf(f, ## a)
#else
#  define DBG(f, a...)	do {} while (0)
#endif

/* beyond the image end, size not known in advance */
extern unsigned char workspace[];


static CLzmaDecoderState lzma_state;
static unsigned char *lzma_data;
static unsigned long lzma_datasize;
static unsigned long lzma_outsize;
static unsigned long kernel_la;
static unsigned long kernel_entry_addr;

static void halt(void)
{
	printf("\nSystem halted!\n");
	for(;;);
}

static __inline__ unsigned char lzma_get_byte(void)
{
	unsigned char c;

	lzma_datasize--;
	c = *lzma_data++;

	return c;
}

static int lzma_init_props(void)
{
	unsigned char props[LZMA_PROPERTIES_SIZE];
	int res;
	int i;

	/* read lzma properties */
	for (i = 0; i < LZMA_PROPERTIES_SIZE; i++)
		props[i] = lzma_get_byte();

	/* read the lower half of uncompressed size in the header */
	lzma_outsize = ((SizeT) lzma_get_byte()) +
		       ((SizeT) lzma_get_byte() << 8) +
		       ((SizeT) lzma_get_byte() << 16) +
		       ((SizeT) lzma_get_byte() << 24);

	/* skip rest of the header (upper half of uncompressed size) */
	for (i = 0; i < 4; i++)
		lzma_get_byte();

	res = LzmaDecodeProperties(&lzma_state.Properties, props,
					LZMA_PROPERTIES_SIZE);
	return res;
}

static int lzma_decompress(unsigned char *outStream)
{
	SizeT ip, op;
	int ret;

	lzma_state.Probs = (CProb *) workspace;

	ret = LzmaDecode(&lzma_state, lzma_data, lzma_datasize, &ip, outStream,
			 lzma_outsize, &op);

	if (ret != LZMA_RESULT_OK) {
		int i;

		DBG("LzmaDecode error %d at %08x, osize:%d ip:%d op:%d\n",
		    ret, lzma_data + ip, lzma_outsize, ip, op);

		for (i = 0; i < 16; i++)
			DBG("%02x ", lzma_data[ip + i]);

		DBG("\n");
	}

	return ret;
}

#ifdef LOADER_FROM_FLASH
static unsigned long be32(unsigned char *p)
{
	return ((unsigned long) p[0] << 24) | ((unsigned long) p[1] << 16) |
	       ((unsigned long) p[2] << 8) | (unsigned long) p[3];
}

/* The bootloader leaves the hardware watchdog running, and a reset in the
 * middle of the flash read or the decompression looks exactly like a hang.
 */
#define TIMR_BASE	0xb0000040
#define WD_CTL_OFF	0x2c
#define WD_CTL_STOP	0xee0000ee

static void watchdog_stop(void)
{
	volatile unsigned long *ctl = (volatile unsigned long *)
				      (TIMR_BASE + WD_CTL_OFF);

	*ctl = WD_CTL_STOP;
}

/* Memory-mapped flash window.  The bootloader (BcmSpi_SetFlashCtrl) leaves
 * the bridge disabled, so a plain load at 0xB83xxxxx wedges the bus.  Reads
 * only work once HS_SPI_FCTRL_MB_ENABLE is set *and* hs_spiFlashAddrBase
 * points at the flash offset the window should alias -- the aperture is much
 * smaller than the 16 MiB chip, so large reads have to be chunked.
 */
#define HSSPI_BASE		0xb0003000UL
#define HSSPI_FLASHCTRL		(HSSPI_BASE + 0x14)
#define HSSPI_ADDRBASE		(HSSPI_BASE + 0x18)
#define HSSPI_FCTRL_MB_ENABLE	(1UL << 23)

#define FLASH_WIN_ADDR		0xb8000000UL
#define FLASH_WIN_SIZE		0x100000UL	/* addrbase latches at 1 MiB, never cross */
#define STAGE_ADDR		0x80c00000UL	/* free RAM below the loader text */
#if !defined(LZMA_TEXT_START)
#error "LZMA_TEXT_START must be defined for LOADER_FROM_FLASH"
#elif LZMA_TEXT_START <= STAGE_ADDR
#error "STAGE_ADDR must be below LZMA_TEXT_START"
#endif
#define STAGE_SIZE		((unsigned long) (LZMA_TEXT_START - STAGE_ADDR))

static volatile unsigned long *const hsspi_flashctrl =
	(volatile unsigned long *) HSSPI_FLASHCTRL;
static volatile unsigned long *const hsspi_addrbase =
	(volatile unsigned long *) HSSPI_ADDRBASE;

static void flash_window_map(unsigned long flash_ofs)
{
	*hsspi_addrbase = flash_ofs;
	*hsspi_flashctrl = *hsspi_flashctrl | HSSPI_FCTRL_MB_ENABLE;
	/* let the bridge settle before the first load */
	(void) *hsspi_flashctrl;
}

static void flash_read(unsigned long flash_ofs, unsigned char *dst,
		       unsigned long len)
{
	while (len) {
		unsigned long base = flash_ofs & ~(FLASH_WIN_SIZE - 1);
		unsigned long off = flash_ofs - base;
		unsigned long n = FLASH_WIN_SIZE - off;
		volatile unsigned long *src;

		if (n > len)
			n = len;

		flash_window_map(base);
		src = (volatile unsigned long *) (FLASH_WIN_ADDR + off);

		while (n >= 4) {
			unsigned long w = *src++;
			unsigned int x = (unsigned int) w;

			*dst++ = (unsigned char) (x >> 24);
			*dst++ = (unsigned char) (x >> 16);
			*dst++ = (unsigned char) (x >> 8);
			*dst++ = (unsigned char) x;
			n -= 4;
			flash_ofs += 4;
			len -= 4;
		}
		if (n) {
			unsigned int x = (unsigned int) *src;

			while (n--) {
				*dst++ = (unsigned char) (x >> 24);
				x <<= 8;
				flash_ofs++;
				len--;
			}
		}
	}
}
#endif /* LOADER_FROM_FLASH */

static void lzma_init_data(void)
{
#if defined(LOADER_FROM_FLASH)
	unsigned char hdr[12];
	unsigned long ofs;

	/* The bootloader runs this loader as the application and keeps the
	 * kernel section behind it in flash, so the stream has to be read
	 * through the HS-SPI memory bridge.  The bootloader leaves that bridge
	 * disabled and its aperture is only 1 MiB, so the window has to be
	 * remapped for every chunk instead of doing one big memcpy.
	 */
	watchdog_stop();

	ofs = KERNEL_FLASH_ADDR - FLASH_WIN_ADDR;

	flash_read(ofs, hdr, sizeof(hdr));

	kernel_la = KSEG0 | be32(hdr);
	kernel_entry_addr = be32(hdr + 4);
	lzma_datasize = be32(hdr + 8);

	if (!lzma_datasize || lzma_datasize > STAGE_SIZE) {
		printf("Invalid kernel LZMA stream size %08x\n",
		       (unsigned int) lzma_datasize);
		halt();
	}

	printf("Kernel at %08x, LZMA stream %d bytes\n",
	       (unsigned int) kernel_la, (unsigned int) lzma_datasize);

	flash_read(ofs + sizeof(hdr), (unsigned char *) STAGE_ADDR,
		   lzma_datasize);

	lzma_data = (unsigned char *) STAGE_ADDR;
#else
	extern unsigned char _lzma_data_start[];
	extern unsigned char _lzma_data_end[];

	kernel_la = LOADADDR;
	kernel_entry_addr = kernel_la;
	lzma_data = _lzma_data_start;
	lzma_datasize = _lzma_data_end - _lzma_data_start;
#endif
}

void loader_main(unsigned long reg_a0, unsigned long reg_a1,
		 unsigned long reg_a2, unsigned long reg_a3)
{
	void (*kernel_entry) (unsigned long, unsigned long, unsigned long,
			      unsigned long);
	int res;

	printf("\n\nOpenWrt kernel loader for BMIPS\n");
	printf("Copyright (C) 2011 Gabor Juhos <juhosg@openwrt.org>\n");
	printf("Copyright (C) 2014 Jonas Gorski <jogo@openwrt.org>\n");
	printf("Copyright (C) 2020 Alvaro Fernandez Rojas <noltari@gmail.com>\n");

	lzma_init_data();

	res = lzma_init_props();
	if (res != LZMA_RESULT_OK) {
		printf("Incorrect LZMA stream properties!\n");
		halt();
	}

	printf("Decompressing kernel... ");

	res = lzma_decompress((unsigned char *) kernel_la);
	if (res != LZMA_RESULT_OK) {
		printf("failed, ");
		switch (res) {
		case LZMA_RESULT_DATA_ERROR:
			printf("data error!\n");
			break;
		default:
			printf("unknown error %d!\n", res);
		}
		halt();
	} else {
		printf("done!\n");
	}

	flush_cache(kernel_la, lzma_outsize);

	printf("Starting kernel at %08x...\n\n", kernel_entry_addr);

	kernel_entry = (void *) kernel_entry_addr;
	kernel_entry(reg_a0, reg_a1, reg_a2, reg_a3);
}
