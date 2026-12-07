/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2016, 2018-2021, The Linux Foundation. All rights reserved.
 */

#ifndef __QCA_EDMA_H__
#define __QCA_EDMA_H__

#include <linux/dim.h>
#include <linux/dsa/tag_qca.h>
#include <linux/qca_edma.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/netdevice.h>
#include <linux/platform_device.h>
#include <linux/tcp.h>
#include <net/dsa.h>
#include <net/page_pool/helpers.h>

#define EDMA_HW_RESET_ID "edma_rst"

/* Global / control registers */
#define EDMA_REG_PORT_CTRL		0x4
#define EDMA_REG_RXDESC2FILL_MAP_0	0x18
#define EDMA_REG_RXDESC2FILL_MAP_1	0x1c
#define EDMA_REG_DMAR_CTRL		0x48
#define EDMA_REG_AXIW_CTRL		0x50
#define EDMA_REG_MISC_INT_STAT		0x5c
#define EDMA_REG_MISC_INT_MASK		0x60

#define EDMA_PORT_PAD_EN	0x1
#define EDMA_PORT_EDMA_EN	0x2

#define EDMA_DMAR_REQ_PRI_MASK		0x7
#define EDMA_DMAR_REQ_PRI_SHIFT		0
#define EDMA_DMAR_BURST_LEN_MASK	0x1
#define EDMA_DMAR_BURST_LEN_SHIFT	3
#define EDMA_DMAR_TXDATA_NUM_MASK	0x1f
#define EDMA_DMAR_TXDATA_NUM_SHIFT	4
#define EDMA_DMAR_TXDESC_NUM_MASK	0x7
#define EDMA_DMAR_TXDESC_NUM_SHIFT	9
#define EDMA_DMAR_RXFILL_NUM_MASK	0x7
#define EDMA_DMAR_RXFILL_NUM_SHIFT	12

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
#define EDMA_REG_TXDESC_BA(n)		(0x1000 + (0x1000 * (n)))
#define EDMA_REG_TXDESC_PROD_IDX(n)	(0x1004 + (0x1000 * (n)))
#define EDMA_REG_TXDESC_CONS_IDX(n)	(0x1008 + (0x1000 * (n)))
#define EDMA_REG_TXDESC_RING_SIZE(n)	(0x100c + (0x1000 * (n)))
#define EDMA_REG_TXDESC_CTRL(n)		(0x1010 + (0x1000 * (n)))

#define EDMA_TXDESC_PROD_IDX_MASK	0xffff
#define EDMA_TXDESC_CONS_IDX_MASK	0xffff
#define EDMA_TXDESC_RING_SIZE_MASK	0xffff
#define EDMA_TXDESC_TX_EN		0x1

/* TX completion ring registers */
#define EDMA_REG_TXCMPL_BA(b, n)	((b) + (0x1000 * (n)))
#define EDMA_REG_TXCMPL_PROD_IDX(b, n)	((b) + 0x004 + (0x1000 * (n)))
#define EDMA_REG_TXCMPL_CONS_IDX(b, n)	((b) + 0x008 + (0x1000 * (n)))
#define EDMA_REG_TXCMPL_RING_SIZE(b, n)	((b) + 0x00c + (0x1000 * (n)))
#define EDMA_REG_TXCMPL_UGT_THRE(b, n)	((b) + 0x010 + (0x1000 * (n)))
#define EDMA_REG_TXCMPL_CTRL(b, n)	((b) + 0x014 + (0x1000 * (n)))

#define EDMA_TXCMPL_PROD_IDX_MASK	0xffff
#define EDMA_TXCMPL_CONS_IDX_MASK	0xffff
#define EDMA_TXCMPL_RETMODE_OPAQUE	0x0
/* The engine returns one completion per descriptor: the more bit marks every
 * completion of a frame but its last, and the error field reports what the
 * engine made of the descriptor, above the ring id it read it from.
 */
#define EDMA_TXCMPL_ERROR	GENMASK(29, 7)
#define EDMA_TXCMPL_MORE	BIT(30)

/* TX interrupt registers */
#define EDMA_REG_TX_INT_STAT(b, n)	((b) + (0x1000 * (n)))
#define EDMA_REG_TX_INT_MASK(b, n)	((b) + 0x004 + (0x1000 * (n)))
#define EDMA_REG_TX_MOD_TIMER(b, n)	((b) + 0x008 + (0x1000 * (n)))
#define EDMA_REG_TX_INT_CTRL(b, n)	((b) + 0x00c + (0x1000 * (n)))

#define EDMA_TX_INT_MASK	0x3
#define EDMA_TX_MOD_TIMER	150

/* RX fill ring registers */
#define EDMA_REG_RXFILL_BA(n)		(0x29000 + (0x1000 * (n)))
#define EDMA_REG_RXFILL_PROD_IDX(n)	(0x29004 + (0x1000 * (n)))
#define EDMA_REG_RXFILL_CONS_IDX(n)	(0x29008 + (0x1000 * (n)))
#define EDMA_REG_RXFILL_RING_SIZE(n)	(0x2900c + (0x1000 * (n)))
#define EDMA_REG_RXFILL_RING_EN(n)	(0x2901c + (0x1000 * (n)))

#define EDMA_RXFILL_PROD_IDX_MASK	0xffff
#define EDMA_RXFILL_CONS_IDX_MASK	0xffff
#define EDMA_RXFILL_RING_SIZE_MASK	0xffff
#define EDMA_RXFILL_BUF_SIZE_MASK	0x3fff
#define EDMA_RXFILL_RING_EN		0x1
#define EDMA_RXFILL_INT_MASK		0x1

/* RX fill ring interrupt registers */
#define EDMA_REG_RXFILL_INT_STAT(n)	(0x31000 + (0x1000 * (n)))
#define EDMA_REG_RXFILL_INT_MASK(n)	(0x31004 + (0x1000 * (n)))

/* RX descriptor ring registers */
#define EDMA_REG_RXDESC_BA(n)		(0x39000 + (0x1000 * (n)))
#define EDMA_REG_RXDESC_PROD_IDX(n)	(0x39004 + (0x1000 * (n)))
#define EDMA_REG_RXDESC_CONS_IDX(n)	(0x39008 + (0x1000 * (n)))
#define EDMA_REG_RXDESC_RING_SIZE(n)	(0x3900c + (0x1000 * (n)))
#define EDMA_REG_RXDESC_UGT_THRE(n)	(0x39014 + (0x1000 * (n)))
#define EDMA_REG_RXDESC_CTRL(n)		(0x39018 + (0x1000 * (n)))

#define EDMA_RXDESC_PROD_IDX_MASK	0xffff
#define EDMA_RXDESC_CONS_IDX_MASK	0xffff
#define EDMA_RXDESC_RING_SIZE_MASK	0xffff
#define EDMA_RXDESC_PL_OFFSET_MASK	0x1ff
#define EDMA_RXDESC_PL_OFFSET_SHIFT	16
#define EDMA_RXDESC_RX_EN		0x1
#define EDMA_RXDESC_CTAG_REMOVE_EN	0x4
#define EDMA_RXDESC_PACKET_LEN_MASK	0x3fff
/* A frame the engine had to spread over several receive descriptors. The fill
 * buffers are sized for the largest frame the conduit accepts, so it does not
 * arise; a frame that carried it would be handed up in pieces.
 */
#define EDMA_RXDESC_MORE BIT(30)

/* RX descriptor ring interrupt registers */
#define EDMA_REG_RXDESC_INT_STAT(n)	(0x49000 + (0x1000 * (n)))
#define EDMA_REG_RXDESC_INT_MASK(n)	(0x49004 + (0x1000 * (n)))
#define EDMA_REG_RX_MOD_TIMER(n)	(0x49008 + (0x1000 * (n)))
#define EDMA_REG_RX_INT_CTRL(n)		(0x4900c + (0x1000 * (n)))

#define EDMA_RXDESC_INT_MASK_PKT_INT	0x1
/* Default moderation: an interrupt per 16 frames, or after 100 us on RX. */
#define EDMA_RX_COAL_US			100
#define EDMA_COAL_FRAMES		16

/* The profiles net DIM steps through scale the configured timer and frame
 * count: the values above, or what ethtool -C sets, are the middle profile a
 * ring starts on. Each step to the right waits longer and gathers more frames
 * per interrupt, each step to the left less.
 */
#define EDMA_DIM_BASE_IX		2

/* A moderation timer counts 128 cycles of the EDMA clock. */
#define EDMA_MOD_TIMER_CYCLES		128
#define EDMA_MOD_TIMER_MAX		0xffff
#define EDMA_UGT_THRE_MAX		0xffff

/* RX descriptor status fields */
#define EDMA_RXDESC_L4_CSUM_OK	BIT(14)
#define EDMA_RXDESC_L3_CSUM_OK	BIT(15)
#define EDMA_RXDESC_PID_SHIFT	24
#define EDMA_RXDESC_PID_MASK	0xf
/* The packet type the parser reports: the low two bits name the transport and
 * the next one the address family, so the four values the engine checksums are
 * TCP and UDP over either family.
 */
#define EDMA_RXDESC_PID_IPV6	0x4
#define EDMA_RXDESC_PID_NON_IP	0x8
#define EDMA_RXDESC_PID_TCP_UDP	(BIT(1) | BIT(2) | BIT(5) | BIT(6))

/* RX preheader fields */
#define EDMA_RXPH_HASH_MASK		GENMASK(20, 0)
#define EDMA_RXPH_HASH_FLAG_SHIFT	21
#define EDMA_RXPH_HASH_FLAG_MASK	0x7
#define EDMA_RXPH_HASH_5TUPLE		1
#define EDMA_RXPH_HASH_3TUPLE		2
#define EDMA_RXPH_HASH_FLOW		7
/* The tags the parser took, as flags in pre2 and the S-tag and C-tag TCIs in
 * the high and low halves of pre3. The C-tag flag is set whether or not the
 * ring removed the tag; the S-tag flag only on a port whose parser takes an
 * outer S-tag, which stays in the frame.
 */
#define EDMA_RXPH_STAG_FLAG		BIT(31)
#define EDMA_RXPH_CTAG_FLAG		BIT(30)
#define EDMA_RXPH_CTAG_TCI		GENMASK(15, 0)
/* Why the switch sent the frame to the CPU: zero for a frame it forwarded or
 * flooded there, the reason for one it trapped or redirected.
 */
#define EDMA_RXPH_CPU_CODE		GENMASK(31, 24)
#define EDMA_RXPH_L3_OFFSET_SHIFT	16
#define EDMA_RXPH_L3_OFFSET_MASK	0xff
#define EDMA_RXPH_L4_OFFSET_SHIFT	8
#define EDMA_RXPH_L4_OFFSET_MASK	0xff
#define EDMA_RXPH_CSUM_SHIFT		16
#define EDMA_RXPH_CSUM_MASK		0xffff

/* PPE queue to receive ring mapping: a four-bit ring id per switch queue. */
#define EDMA_QID2RID_TABLE_MEM(n)	(0x5a000 + (0x4 * (n)))
#define EDMA_QID2RID_DEPTH		0x40
#define EDMA_QID2RID_RING_MASK		0xf
#define EDMA_QID2RID_QUEUES_PER_ENTRY	8
#define EDMA_RSS_QUEUES			4
#define EDMA_RSS_HASHED_QUEUES		12

/* TXDESC to TXCMPL ring mapping */
#define EDMA_REG_TXDESC2CMPL_MAP(n) (0x0c + 0x4 * (n))

/* Registers the ethtool dump reports, as offset and value pairs. */
#define EDMA_REGS_GLOBAL 4
#define EDMA_REGS_QUEUE 30

/* Sizes and ring configuration */
#define EDMA_MAX_FRAME_SIZE	12288
#define EDMA_RX_PREHDR_SIZE	(sizeof(struct edma_rx_preheader))
#define EDMA_MAX_MTU (EDMA_MAX_FRAME_SIZE - ETH_HLEN - ETH_FCS_LEN - \
		      (2 * VLAN_HLEN))
#define EDMA_TX_PREHDR_SIZE	(sizeof(struct edma_tx_preheader))
#define EDMA_TX_RING_SIZE	128
#define EDMA_RX_RING_SIZE	512
/* A receive buffer that fits in this much is half a page, the other half of
 * which is the next buffer.
 */
#define EDMA_RX_FRAG_SIZE	2048
/* The bounds a frame is described to the engine within: at most this many
 * buffers, and no buffer below this size before the last. The queue stops
 * with room for a frame that takes every descriptor, or it would restart on
 * space that the next frame still could not use.
 */
#define EDMA_TX_MAX_SEGS	32
#define EDMA_TX_MIN_SEG		16
#define EDMA_TX_RING_THRESH	(EDMA_TX_MAX_SEGS + 1)
/* The shortest segment the engine cuts a TSO frame into. Below it the
 * engine flags the frame's completion with an error, and for a segment size
 * of 108 its segments carried 256 bytes each.
 */
#define EDMA_TX_MIN_MSS		256

/* A ring index wraps by masking, so a ring is a power of two. The size
 * registers are sixteen bits wide, but a fill ring pins a page per entry and
 * the ceiling below is that, not the field.
 */
#define EDMA_MIN_RING_SIZE	64
#define EDMA_MAX_RING_SIZE	8192

/* Every ring's descriptor is two words; the cached rings are synced by lines
 * of these.
 */
#define EDMA_DESC_SIZE		8
#define EDMA_DESCS_PER_LINE	(L1_CACHE_BYTES / EDMA_DESC_SIZE)

/* Descriptor accessors */
#define EDMA_GET_DESC(R, i, type) (&(((type *)((R)->desc))[i]))
#define EDMA_RXFILL_DESC(R, i) EDMA_GET_DESC(R, i, struct edma_rxfill_desc)
#define EDMA_RXDESC_DESC(R, i) EDMA_GET_DESC(R, i, struct edma_rxdesc)
#define EDMA_TXDESC_DESC(R, i) EDMA_GET_DESC(R, i, struct edma_txdesc)
#define EDMA_TXCMPL_DESC(R, i) EDMA_GET_DESC(R, i, struct edma_txcmpl)

/* TX descriptor fields */
#define EDMA_TXDESC_MORE		BIT(30)
#define EDMA_TXDESC_TSO_EN		BIT(28)
#define EDMA_TXDESC_PREHEADER_SHIFT	29
#define EDMA_TXDESC_PREHEADER		BIT(EDMA_TXDESC_PREHEADER_SHIFT)
#define EDMA_TXDESC_DATA_OFFSET_SHIFT	16
#define EDMA_TXDESC_DATA_OFFSET_MASK	0xff
#define EDMA_TXDESC_DATA_LENGTH_MASK	0xffff

/* TX preheader fields. A tag to insert is flagged in pre2, its TCI given in
 * pre3 (S-tag high, C-tag low) and the insertion commanded in pre4.
 */
#define EDMA_TX_PRE2_STAG_FLAG		BIT(31)
#define EDMA_TX_PRE2_CTAG_FLAG		BIT(30)
#define EDMA_TX_PRE3_STAG_SHIFT		16
#define EDMA_TX_PRE4_SERVICE_CODE	GENMASK(7, 0)
#define EDMA_TX_PRE4_CTAG_ADD		(0x1 << 24)
#define EDMA_TX_PRE4_STAG_ADD		(0x1 << 26)
#define EDMA_TX_PRE4_ADV_OFFLOAD_EN	BIT(28)
#define EDMA_TX_PRE6_CSUM_MODE_L4	(0x1 << 29)
#define EDMA_TX_PRE6_MSS_MASK		0x3fff
#define EDMA_TX_PRE6_IP_CSUM_EN		BIT(31)

/* Preheader fields */
#define EDMA_DST_PORT_TYPE			0x20
#define EDMA_DST_PORT_ID_MASK			0x1f
#define EDMA_SRC_PORT_MASK			0x0fff
#define EDMA_PORTS				8
/* The ports the PPE numbers, as a preheader names a source: its physical
 * ports below EDMA_PORTS and its virtual ports, from 64 up.
 */
#define EDMA_PPE_PORTS				256
#define EDMA_PREHDR_DSTINFO_PORTID_IND		0x20
#define EDMA_RXPH_SRC_INFO_TYPE_GET(rxph)	(((rxph)->src_info >> 8) & 0xf0)

struct edma_txdesc {
	u32 buffer_addr;
	u32 word1;
};

struct edma_txcmpl {
	u32 buffer_addr;
	u32 status;
};

struct edma_rxdesc {
	u32 buffer_addr;
	u32 status;
};

struct edma_rxfill_desc {
	u32 buffer_addr;
	u32 word1;
};

struct edma_tx_preheader {
	u32 opaque;
	u16 src_info;
	u16 dst_info;
	u32 tx_pre2;
	u32 tx_pre3;
	u32 tx_pre4;
	u32 tx_pre5;
	u32 tx_pre6;
	u32 tx_pre7;
};

struct edma_rx_preheader {
	u32 opaque;
	u16 src_info;
	u16 dst_info;
	u32 rx_pre2;
	u32 rx_pre3;
	u32 rx_pre4;
	u32 rx_pre5;
	u32 rx_pre6;
	u32 rx_pre7;
};

/* The headers of a TCP segment, as found in a frame that starts at its
 * Ethernet header.
 */
struct edma_tcp {
	struct ethhdr *eth;
	struct pppoe_hdr *ph;
	union {
		struct iphdr *ip4;
		struct ipv6hdr *ip6;
	};
	struct tcphdr *th;
	u16 hdr_len;
	u16 payload;
	u16 nhoff;
	bool v6;
};

/* The key of a run in place of a flow index: a stream the switch forwarded
 * to the CPU port from the port in the low bits, which no 21-bit flow index
 * reaches, or no key at all.
 */
#define EDMA_GRO_FWD		BIT(30)
#define EDMA_GRO_NONE		U32_MAX

/* A run of segments of one flow, merged into the first one's skb as its
 * fragments, or chained on its frag_list with their headers when @flist,
 * and what the next segment has to be to join it. @last is the skb the next
 * one is chained behind.
 */
struct edma_gro {
	struct sk_buff *head;
	struct sk_buff *last;
	const struct edma_rx_preheader *rxph;
	struct qca_edma_gso gso;
	struct edma_tcp t;
	u32 flow;
	u32 desc_status;
	u32 bytes;
	u32 next_seq;
	u16 last_id;
	u16 mss;
	u16 segs;
	u16 max_segs;
	u16 src_port;
	bool fixedid;
	bool flist;
};

struct edma_stats {
	u64 rx_untracked_page;
	u64 rx_fifo_miss;
	u64 rx_bad_src_info;
	u64 rx_no_skb;
	u64 rx_no_tag;
	u64 rx_vp_unclaimed;
	u64 rx_split_frame;
	u64 rx_fill_starved;
	u64 rx_flow_single;
	u64 rx_flow_merged;
	u64 rx_flow_aggs;
	u64 rx_fwd_merged;
	u64 rx_fwd_aggs;
	u64 rx_gro_buf;
	u64 tx_desc_error;
	u64 tx_unnamed_frame;
	u64 tx_gso_frames;
	u64 tx_gso_segs;
	u64 tx_fraglist_split;
	u64 tx_fraglist_parts;
	u64 tx_gso_split;
	u64 tx_gso_parts;
	u64 tx_src_parked;
	u64 tx_src_drained;
	u64 tx_src_dropped;
	u64 tx_src_park_drv;
	u64 tx_src_park_stack;
	u64 tx_src_park_ring;
	u64 tx_src_park_order;
	u64 tx_src_split;
	u64 tx_src_split_segs;
	u64 tx_src_queued;
	u64 tx_src_busy;
};

struct edma_soc_data {
	u32 txcmpl_base;
	u32 tx_int_base;
	u32 misc_int_mask;
	u8 txdesc_ring;
	u8 txcmpl_ring;
	u8 rxfill_ring;
	u8 rxdesc_ring;
	u8 tx_min_size;
	bool burst_enable;
	bool axiw_enable;
};

/* A receive buffer the fill ring holds: its page and the address the page
 * pool mapped it at, kept here so that taking it back needs nothing from the
 * page's own, cold, struct.
 */
struct edma_rx_buf {
	struct page *page;
	dma_addr_t dma;
	u32 off;
};

/* The address and length a transmit descriptor was mapped with, kept in
 * cached memory for its release: the descriptor ring itself is not cached.
 */
struct edma_tx_map {
	u32 dma;
	u32 len;
};

struct edma_ring {
	void *desc;
	dma_addr_t dma;
	u16 count;
	bool cached;
	struct sk_buff **skb_store;
	struct edma_tx_map *tx_map;
	struct edma_rx_buf *rx_store;
};

/* The rings a transmit and a receive queue each run on, the hardware numbers
 * of those rings, and the interrupts and NAPI contexts that serve them.
 */
struct edma_queue {
	struct edma_priv *priv;
	struct napi_struct napi;
	struct page_pool *page_pool;

	/* The frame a run of completions belongs to, named by the first of
	 * them and released on the last.
	 */
	struct sk_buff *txcmpl_skb;
	u32 txcmpl_idx;
	bool txcmpl_run;

	struct edma_ring txdesc_ring;
	struct edma_ring txcmpl_ring;
	struct edma_ring rxfill_ring;
	struct edma_ring rxdesc_ring;

	/* The ring indices only the driver moves, kept here so that the data
	 * path reads from the engine only what the engine moves: its consumer
	 * index of a ring the driver fills and its producer index of a ring
	 * the driver drains. tx_cons is the last consumer index read and is
	 * read again only when it reports too little room.
	 */
	u16 tx_prod;
	u16 tx_cons;
	u16 txcmpl_cons;
	u16 rxfill_prod;
	/* The slot of the fill ring whose buffer the engine returns next. */
	u16 rx_slot;
	u16 rxdesc_cons;
	/* The descriptors being read are the rest of a frame longer than a
	 * buffer, which is dropped.
	 */
	bool rx_more;
	/* The C-tag strip the ring was set up with, before it was enabled. */
	bool rx_ctag_strip;
	bool tx_kick;

	/* Taken only under the queue's transmit lock, with bottom halves off,
	 * or with interrupts off when netpoll transmits, so it leaves both
	 * alone.
	 */
	spinlock_t tx_lock;

	/* Source-port frames the ring had no room for, in the order they came,
	 * and the descriptors they will take. Only the queue's transmit lock
	 * guards them, and src_up says the queue takes frames: it is set by
	 * open and cleared, with the backlog purged, by stop.
	 */
	struct sk_buff_head src_backlog;
	u16 src_backlog_desc;
	bool src_up;

	/* Counted here rather than in netdev->stats, which cannot say which of
	 * the reasons a frame went missing for.
	 */
	struct edma_stats stats;

	/* The aggregate of consecutive segments of one flow the poll holds
	 * open, and the flow the switch last said takes none. Both are only
	 * the poll's, and the aggregate is always sent before the poll ends.
	 */
	struct edma_gro gro;
	u32 gro_skip;

	/* What net DIM samples: the interrupts this set took and what its
	 * receive and transmit completion rings moved. Only the poll writes
	 * them, and the workers apply the profile DIM chose.
	 */
	struct dim rx_dim;
	struct dim tx_dim;
	u16 dim_events;
	u64 rx_pkts;
	u64 rx_bytes;
	u64 tx_pkts;
	u64 tx_bytes;

	u8 idx;
	u8 txdesc;
	u8 txcmpl;
	u8 rxfill;
	u8 rxdesc;

	int txcmpl_irq;
	int rxfill_irq;
	int rxdesc_irq;
};

#define EDMA_MAX_QUEUES 4
#define EDMA_IRQS_PER_QUEUE 3

struct edma_priv {
	const struct edma_soc_data *soc;
	struct net_device *netdev;
	struct platform_device *pdev;
	struct regmap *regmap;
	void __iomem *base;
	struct reset_control *rst;
	u32 rx_buffer_size;
	u32 rx_frame_len;
	u32 rx_truesize;
	u16 tx_ring_size;
	u16 rx_ring_size;
	unsigned long clk_rate;
	u16 tx_mod_timer;
	u16 rx_mod_timer;
	u16 tx_ugt_thre;
	u16 rx_ugt_thre;
	bool rx_adaptive;
	bool tx_adaptive;
	/* The C-tag strip a ring takes when it is set up. */
	bool rx_ctag_strip;

	u64 misc_error;

	struct edma_queue q[EDMA_MAX_QUEUES];
	unsigned int num_queues;
	unsigned int max_queues;
	/* The PPE spreads unicast to the CPU by hash over four switch queues
	 * from each of the bases 0, 4 and 8.
	 */
	u8 rss_indir[EDMA_RSS_QUEUES];

	int misc_irq;

	/* Names the user port of a frame the switch forwarded itself, which
	 * the bridge then does not forward again.
	 */
	struct metadata_dst *port_md[EDMA_PORTS];
	/* The switch behind the conduit and what it provides, set while it
	 * is bound; read locklessly on the receive path.
	 */
	struct dsa_switch *sw_ds;
	const struct qca_edma_switch_ops *sw_ops;
};

#endif /* __QCA_EDMA_H__ */
