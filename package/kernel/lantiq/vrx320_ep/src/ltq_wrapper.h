/*
 *  This program is free software; you can redistribute it and/or modify it
 *  under the terms of the GNU General Public License version 2 as published
 *  by the Free Software Foundation.
 *
 *  Copyright (C) 2010 John Crispin <blogic@openwrt.org>
 *  Copyright (C) 2013 Lei Chuanhua <chuanhua.lei@lantiq.com>
 */
#ifndef _LTQ_WRAPPER_H__
#define _LTQ_WRAPPER_H__

#include <linux/irq.h>
#include <linux/device.h>
#include <linux/clk.h>

/* The VRX320 is always a PCIe endpoint: its registers are little-endian
 * MMIO, so use the proper accessors. */
#define ltq_r32(reg)            readl(reg)
#define ltq_w32(val, reg)       writel(val, reg)

#define ltq_r16(reg)            readw(reg)
#define ltq_w16(val, reg)       writew(val, reg)

#define ltq_w32_mask(clear, set, reg)   \
        ltq_w32((ltq_r32(reg) & ~(clear)) | (set), reg)
#define ltq_r8(reg)             readb(reg)
#define ltq_w8(val, reg)        writeb(val, reg)

#endif
