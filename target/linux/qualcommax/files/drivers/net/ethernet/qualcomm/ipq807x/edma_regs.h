/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2016, 2018-2021, The Linux Foundation. All rights reserved.
 *
 * EDMA register definitions for IPQ807x. Carried over from qca_edma.h.
 * Offsets are relative to the EDMA block, which sits EDMA_BASE_OFFSET
 * above the start of the PPE register space.
 */

#ifndef __IPQ807X_EDMA_REGS_H
#define __IPQ807X_EDMA_REGS_H

#define EDMA_BASE_OFFSET 0xb00000

/* Global / control registers */
#define EDMA_REG_PORT_CTRL 0x4
/*
 * Which RX fill ring an RX ring takes its buffers from: three bits for each
 * RX ring, ten RX rings to a register
 */
#define EDMA_REG_RXDESC2FILL_MAP(n) (0x18 + 0x4 * (n))
#define EDMA_RING_MAP_PER_REG 10
#define EDMA_RING_MAP_BITS 3
#define EDMA_RING_MAP_MASK 0x7
#define EDMA_REG_DMAR_CTRL 0x48
#define EDMA_REG_AXIW_CTRL 0x50
#define EDMA_REG_MISC_INT_STAT 0x5c
#define EDMA_REG_MISC_INT_MASK 0x60

#define EDMA_PORT_PAD_EN 0x1
#define EDMA_PORT_EDMA_EN 0x2

#define EDMA_DMAR_REQ_PRI_MASK 0x7
#define EDMA_DMAR_REQ_PRI_SHIFT 0
#define EDMA_DMAR_BURST_LEN_MASK 0x1
#define EDMA_DMAR_BURST_LEN_SHIFT 3
#define EDMA_DMAR_TXDATA_NUM_MASK 0x1f
#define EDMA_DMAR_TXDATA_NUM_SHIFT 4
#define EDMA_DMAR_TXDESC_NUM_MASK 0x7
#define EDMA_DMAR_TXDESC_NUM_SHIFT 9
#define EDMA_DMAR_RXFILL_NUM_MASK 0x7
#define EDMA_DMAR_RXFILL_NUM_SHIFT 12

#define EDMA_DMAR_REQ_PRI_SET(x) \
	(((x) & EDMA_DMAR_REQ_PRI_MASK) << EDMA_DMAR_REQ_PRI_SHIFT)
#define EDMA_DMAR_TXDATA_NUM_SET(x) \
	(((x) & EDMA_DMAR_TXDATA_NUM_MASK) << EDMA_DMAR_TXDATA_NUM_SHIFT)
#define EDMA_DMAR_TXDESC_NUM_SET(x) \
	(((x) & EDMA_DMAR_TXDESC_NUM_MASK) << EDMA_DMAR_TXDESC_NUM_SHIFT)
#define EDMA_DMAR_RXFILL_NUM_SET(x) \
	(((x) & EDMA_DMAR_RXFILL_NUM_MASK) << EDMA_DMAR_RXFILL_NUM_SHIFT)
#define EDMA_DMAR_BURST_LEN_SET(x) \
	(((x) & EDMA_DMAR_BURST_LEN_MASK) << EDMA_DMAR_BURST_LEN_SHIFT)

#define EDMA_AXIW_MAX_WR_SIZE_EN 0x400

/* TX descriptor ring registers */
#define EDMA_REG_TXDESC_BA(n) (0x1000 + (0x1000 * (n)))
#define EDMA_REG_TXDESC_PROD_IDX(n) (0x1004 + (0x1000 * (n)))
#define EDMA_REG_TXDESC_CONS_IDX(n) (0x1008 + (0x1000 * (n)))
#define EDMA_REG_TXDESC_RING_SIZE(n) (0x100c + (0x1000 * (n)))
#define EDMA_REG_TXDESC_CTRL(n) (0x1010 + (0x1000 * (n)))

#define EDMA_TXDESC_CONS_IDX_MASK 0xffff
#define EDMA_TXDESC_RING_SIZE_MASK 0xffff
#define EDMA_TXDESC_TX_EN 0x1
/* Which of the eight flow control groups a TX ring is in */
#define EDMA_TXDESC_FC_GRP_SHIFT 1
#define EDMA_TXDESC_FC_GRP_MASK 0xe

/* TX completion ring registers */
#define EDMA_REG_TXCMPL_BA(b, n)        ((b) + (0x1000 * (n)))
#define EDMA_REG_TXCMPL_PROD_IDX(b, n)  ((b) + 0x004 + (0x1000 * (n)))
#define EDMA_REG_TXCMPL_CONS_IDX(b, n)  ((b) + 0x008 + (0x1000 * (n)))
#define EDMA_REG_TXCMPL_RING_SIZE(b, n) ((b) + 0x00c + (0x1000 * (n)))
#define EDMA_REG_TXCMPL_CTRL(b, n)      ((b) + 0x014 + (0x1000 * (n)))

#define EDMA_TXCMPL_PROD_IDX_MASK 0xffff
#define EDMA_TXCMPL_CONS_IDX_MASK 0xffff
#define EDMA_TXCMPL_RETMODE_OPAQUE 0x0

/* TX interrupt registers */
#define EDMA_REG_TX_INT_STAT(b, n)  ((b) + (0x1000 * (n)))
#define EDMA_REG_TX_INT_MASK(b, n)  ((b) + 0x004 + (0x1000 * (n)))
#define EDMA_REG_TX_MOD_TIMER(b, n) ((b) + 0x008 + (0x1000 * (n)))
#define EDMA_REG_TX_INT_CTRL(b, n)  ((b) + 0x00c + (0x1000 * (n)))

#define EDMA_TX_INT_MASK 0x3
#define EDMA_TX_MOD_TIMER 150

/* RX fill ring registers */
#define EDMA_REG_RXFILL_BA(n) (0x29000 + (0x1000 * (n)))
#define EDMA_REG_RXFILL_PROD_IDX(n) (0x29004 + (0x1000 * (n)))
#define EDMA_REG_RXFILL_CONS_IDX(n) (0x29008 + (0x1000 * (n)))
#define EDMA_REG_RXFILL_RING_SIZE(n) (0x2900c + (0x1000 * (n)))
#define EDMA_REG_RXFILL_RING_EN(n) (0x2901c + (0x1000 * (n)))

#define EDMA_RXFILL_PROD_IDX_MASK 0xffff
#define EDMA_RXFILL_CONS_IDX_MASK 0xffff
#define EDMA_RXFILL_RING_SIZE_MASK 0xffff
#define EDMA_RXFILL_BUF_SIZE_MASK 0x3fff
#define EDMA_RXFILL_RING_EN 0x1
#define EDMA_RXFILL_INT_MASK 0x1

/* RX fill ring interrupt registers */
#define EDMA_REG_RXFILL_INT_STAT(n) (0x31000 + (0x1000 * (n)))
#define EDMA_REG_RXFILL_INT_MASK(n) (0x31004 + (0x1000 * (n)))

/* RX descriptor ring registers */
#define EDMA_REG_RXDESC_BA(n) (0x39000 + (0x1000 * (n)))
#define EDMA_REG_RXDESC_PROD_IDX(n) (0x39004 + (0x1000 * (n)))
#define EDMA_REG_RXDESC_CONS_IDX(n) (0x39008 + (0x1000 * (n)))
#define EDMA_REG_RXDESC_RING_SIZE(n) (0x3900c + (0x1000 * (n)))
#define EDMA_REG_RXDESC_CTRL(n) (0x39018 + (0x1000 * (n)))

#define EDMA_RXDESC_PROD_IDX_MASK 0xffff
#define EDMA_RXDESC_CONS_IDX_MASK 0xffff
#define EDMA_RXDESC_RING_SIZE_MASK 0xffff
#define EDMA_RXDESC_PL_OFFSET_MASK 0x1ff
#define EDMA_RXDESC_PL_OFFSET_SHIFT 16
#define EDMA_RXDESC_RX_EN 0x1
#define EDMA_RXDESC_PACKET_LEN_MASK 0x3fff

/* RX descriptor ring interrupt registers */
#define EDMA_REG_RXDESC_INT_STAT(n) (0x49000 + (0x1000 * (n)))
#define EDMA_REG_RXDESC_INT_MASK(n) (0x49004 + (0x1000 * (n)))
#define EDMA_REG_RX_MOD_TIMER(n) (0x49008 + (0x1000 * (n)))
#define EDMA_REG_RX_INT_CTRL(n) (0x4900c + (0x1000 * (n)))

#define EDMA_RXDESC_INT_MASK_PKT_INT 0x1
#define EDMA_RX_MOD_TIMER_INIT 1000

/* QID to ring mapping */
#define EDMA_QID2RID_TABLE_MEM(q) (0x5a000 + (0x4 * (q)))

/* TXDESC to TXCMPL ring mapping, laid out like the RX one */
#define EDMA_REG_TXDESC2CMPL_MAP(n) (0x0c + 0x4 * (n))

/*
 * How many PPE queues one entry of the QID to ring table maps, and how many
 * entries the table has
 */
#define EDMA_QID2RID_QUEUES_PER_ENTRY 8
#define EDMA_QID2RID_DEPTH 64

/* Misc error interrupt bits, as the IPQ807x has them */
#define EDMA_MISC_AXI_RD_ERR 0x1
#define EDMA_MISC_AXI_WR_ERR 0x2
#define EDMA_MISC_RX_DESC_FIFO_FULL 0x4
#define EDMA_MISC_RX_ERR_BUF_SIZE 0x8
#define EDMA_MISC_TX_SRAM_FULL 0x10
#define EDMA_MISC_TX_CMPL_BUF_FULL 0x20
#define EDMA_MISC_PKT_LEN_LA_64K 0x40
#define EDMA_MISC_PKT_LEN_LE_40 0x80
#define EDMA_MISC_DATA_LEN_ERR 0x100

/*
 * Ring sizes. The TX ring is stopped when fewer than EDMA_TX_RING_THRESH
 * slots are left. How many packets wait in a TX ring is for the stack's byte
 * queue limit to decide, not for the ring: the ring is long enough never to
 * be the first to fill with full-sized frames. A TX completion ring reports
 * for a TX ring of every port; when it is full the hardware waits.
 */
#define EDMA_TX_RING_SIZE 1024
#define EDMA_TXCMPL_RING_SIZE 4096
#define EDMA_RX_RING_SIZE 2048
#define EDMA_TX_RING_THRESH 16

/* A ring slot is eight bytes whatever the ring */
struct edma_txdesc {
	__le32 buffer_addr;
	__le32 word1;
};

/*
 * buffer_addr holds what the driver put into the first four bytes of the
 * packet's pre-header: its slot in the TX ring.
 */
struct edma_txcmpl {
	__le32 buffer_addr;
	__le32 status;
};

struct edma_rxfill_desc {
	__le32 buffer_addr;
	__le32 word1;
};

struct edma_rxdesc {
	__le32 buffer_addr;
	__le32 status;
};

#define EDMA_TXDESC_PREHEADER BIT(29)

/*
 * What the driver puts into the first four bytes of a TX packet's pre-header
 * and gets back in the TX completion ring: the TX ring's number and the slot
 */
#define EDMA_TX_OPAQUE_RING_SHIFT 16
#define EDMA_TX_OPAQUE_SLOT_MASK 0xffff
#define EDMA_TXDESC_DATA_OFFSET_SHIFT 16
#define EDMA_TXDESC_DATA_LENGTH_MASK 0xffff

/*
 * Set in every slot but the last of a frame the hardware had to spread over
 * more than one RX buffer
 */
#define EDMA_RXDESC_MORE BIT(30)

/*
 * The 32 bytes in front of every packet. On RX the hardware fills them in,
 * on TX the driver does. Everything the driver does not set stays zero.
 */
struct edma_preheader {
	__le32 opaque;
	__le16 src_info;
	__le16 dst_info;
	__le32 pre2;
	__le32 pre3;
	__le32 pre4;
	__le32 pre5;
	__le32 pre6;
	__le32 pre7;
};

#define EDMA_PREHDR_SIZE (sizeof(struct edma_preheader))

/*
 * src_info and dst_info: type "port" in the upper byte, the port number in
 * the lower bits
 */
#define EDMA_PREHDR_TYPE_PORT 0x20
#define EDMA_PREHDR_SRC_TYPE(info) (((info) >> 8) & 0xf0)
#define EDMA_PREHDR_SRC_PORT_MASK 0x0fff
#define EDMA_PREHDR_DST_PORT_MASK 0x1f

#endif /* __IPQ807X_EDMA_REGS_H */
