/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_EDMA_H__
#define __PPE_EDMA_H__

#include <linux/dim.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>

#include "ppe.h"
#include "ppe_shape.h"

struct device_node;
struct reset_control;

/* Descriptors: two little-endian words, written and read as one */

#define EDMA_DESC_LEN			GENMASK_ULL(47, 32)
#define EDMA_DESC_OFFSET		GENMASK_ULL(55, 48)
#define EDMA_DESC_TSO			BIT_ULL(60)
#define EDMA_DESC_PREHEADER		BIT_ULL(61)
#define EDMA_DESC_MORE			BIT_ULL(62)

#define EDMA_FILL_LEN			GENMASK_ULL(45, 32)

/* A completion per descriptor. Only the first one of a frame names it. */
#define EDMA_CMPL_ERROR			GENMASK_ULL(61, 39)
#define EDMA_CMPL_MORE			BIT_ULL(62)

#define EDMA_RX_LEN			GENMASK_ULL(45, 32)
#define EDMA_RX_L4_OK			BIT_ULL(46)
#define EDMA_RX_L3_OK			BIT_ULL(47)
#define EDMA_RX_TYPE			GENMASK_ULL(59, 56)
#define   EDMA_RX_TYPE_IPV6		BIT(2)
#define   EDMA_RX_TYPE_NOT_IP		8
#define   EDMA_RX_TYPES_L4		(BIT(1) | BIT(2) | BIT(5) | BIT(6))
#define EDMA_RX_MORE			BIT_ULL(62)

/*
 * The engine puts these 32 bytes before a received frame and takes them from
 * a frame to send.
 */
#define EDMA_PREHEADER			32
#define EDMA_PREHEADER_WORDS		(EDMA_PREHEADER / 4)

/* word 1 */
#define EDMA_PH_SRC			GENMASK(15, 0)
#define EDMA_PH_DST			GENMASK(31, 16)
#define   EDMA_PH_IS_PORT		0x2000
#define   EDMA_PH_TYPE			GENMASK(15, 12)
#define   EDMA_PH_PORT			GENMASK(11, 0)
/* word 2 */
#define EDMA_PH_CTAG			BIT(30)
#define EDMA_PH_STAG			BIT(31)
#define EDMA_RXPH_HASH			GENMASK(20, 0)
#define EDMA_RXPH_HASH_TYPE		GENMASK(23, 21)
#define   EDMA_RXPH_HASH_L4		1
#define   EDMA_RXPH_HASH_L3		2
#define   EDMA_RXPH_HASH_FLOW		7	/* the number of its flow entry */
/* word 3 */
#define EDMA_PH_CTAG_TCI		GENMASK(15, 0)
#define EDMA_PH_STAG_TCI		GENMASK(31, 16)
/* word 4 */
#define EDMA_TXPH_SERVICE		GENMASK(7, 0)
#define EDMA_TXPH_CTAG_ADD		BIT(24)
#define EDMA_TXPH_STAG_ADD		BIT(26)
#define EDMA_TXPH_OFFLOAD		BIT(28)
#define EDMA_RXPH_L4_OFFSET		GENMASK(15, 8)
#define EDMA_RXPH_L3_OFFSET		GENMASK(23, 16)
#define EDMA_RXPH_CPU_CODE		GENMASK(31, 24)
#define   EDMA_CODE_FLOW_IF		89	/* a flow of another domain */
#define   EDMA_CODE_MOVED		170
#define   EDMA_CODE_GROUP		173
#define   EDMA_CODE_COPY_OUT		254	/* by the mirror, of what leaves */
#define   EDMA_CODE_COPY_IN		255	/* and of what arrives */
/* word 6 */
#define EDMA_TXPH_MSS			GENMASK(13, 0)
#define EDMA_TXPH_L4_CSUM		BIT(29)
#define EDMA_RXPH_CSUM			GENMASK(31, 16)

/*
 * What a frame may look like to the engine: this many buffers, none before the
 * last one shorter than EDMA_TX_MIN_PIECE. Below EDMA_TX_MIN_MSS it reports an
 * error and cuts segments of a wrong size.
 */
#define EDMA_TX_MAX_PIECES		32
#define EDMA_TX_MIN_PIECE		16
#define EDMA_TX_MIN_MSS			256

/* When a ring interrupts: with so many frames, or so long after the first */
struct ppe_coalesce {
	u32 usecs;
	u32 frames;
};

/* Transmit */

/*
 * An aggregate of more pieces goes out as several frames, each with a buffer
 * for its headers.
 */
#define PPE_TX_FRAMES			4
#define PPE_TX_DESCS			(PPE_TX_FRAMES * EDMA_TX_MAX_PIECES)
#define PPE_TX_HDR_SIZE			256

/**
 * struct ppe_tx_buf - a descriptor in flight
 * @skb: in the first descriptor of the frame that ends it
 * @xdpf: the same for a frame that another device has received
 * @sent: when such a frame was put there, in its second descriptor
 * @dma: address to unmap
 * @len: bytes to unmap, 0 if nothing was mapped
 * @n: descriptors of the frame, in its first one, else 0
 * @xdp: it holds @xdpf
 */
struct ppe_tx_buf {
	union {
		struct sk_buff *skb;
		struct xdp_frame *xdpf;
		u64 sent;
	};
	u32 dma;
	u16 len;
	u8 n;
	bool xdp;
};

struct ppe_tx_stats {
	u64 packets;
	u64 bytes;
	u64 tso_packets;
	u64 tso_bytes;
};

/**
 * struct ppe_tx_ring - the memory of a transmit ring and its completion ring
 * @desc: descriptors, written by the driver only
 * @cmpl: completions, cached memory
 * @hdr: a buffer for the headers of a segmented frame per two descriptors
 * @buf: what the descriptors hold
 * @desc_dma: address of @desc
 * @cmpl_dma: address of @cmpl
 * @hdr_dma: address of @hdr
 * @size: descriptors, a power of two
 */
struct ppe_tx_ring {
	__le64 *desc;
	__le64 *cmpl;
	u8 *hdr;
	struct ppe_tx_buf *buf;
	dma_addr_t desc_dma;
	dma_addr_t cmpl_dma;
	dma_addr_t hdr_dma;
	u16 size;
};

/**
 * struct ppe_txq - a transmit ring of a port
 * @ring: its memory
 * @ppe: the packet engine
 * @dev: the port
 * @dst: the port in the engine's words
 * @lock: covers @head and @kick. Several of the port's queues send here.
 * @head: next descriptor to write, counts on past the ring's end
 * @kick: descriptors were written that the engine was not told about
 * @halt: the engine is about to stop. The poll wakes no queue.
 * @tail: oldest descriptor in flight, as the senders see it
 * @clean: the same for the poll, ahead until the engine has the completions back
 * @cons: next completion
 * @run: the next completion belongs to the frame at @clean
 * @napi: the poll that completes
 * @irq: the completion ring's interrupt
 * @name: name of the interrupt, here and in the device tree
 * @id: number of both rings in hardware
 * @first: first of the port's queues that send here. The ring of the lanes has none.
 * @step: distance to the next of them
 * @group: flow-control group. The switch stops the rings of one alone.
 * @coal: moderation of the interrupt
 * @law: tells the senders of the lanes' frames that these wait too long, under @lock
 * @sent: when the last of the lanes' frames was put there that the poll has taken
 *	back, 0 if it took none
 * @wait: how long the last of them waited that was sent
 * @marked: frames of the lanes marked for it
 * @dropped: frames of the lanes dropped for it
 * @errors: completions with an error
 * @resync: frames whose completion was missing
 */
struct ppe_txq {
	struct ppe_tx_ring ring;
	struct ppe *ppe;
	struct net_device *dev;
	u32 dst;

	spinlock_t lock ____cacheline_aligned_in_smp;
	u16 head;
	bool kick;
	bool halt;
	struct ppe_codel law;
	u64 marked;
	u64 dropped;

	u16 tail ____cacheline_aligned_in_smp;
	u16 clean;
	u16 cons;
	bool run;
	struct napi_struct napi;
	int irq;
	char name[12];
	u8 id;
	u8 first;
	u8 step;
	u8 group;
	struct ppe_coalesce coal;
	u64 sent;
	u64 wait;
	u64 errors;
	u64 resync;
};

netdev_tx_t ppe_tx_xmit(struct sk_buff *skb, struct net_device *dev);
netdev_features_t ppe_tx_features(struct sk_buff *skb, struct net_device *dev,
				  netdev_features_t features);
int ppe_tx_poll(struct napi_struct *napi, int budget);
void ppe_tx_drop_all(struct ppe_txq *q);
int ppe_xdp_send(struct ppe *ppe, u8 number, u16 vid, int way,
		 struct xdp_frame **frames, int n);

static inline u16 ppe_tx_room(const struct ppe_txq *q)
{
	return q->ring.size - 1 -
	       (u16)(READ_ONCE(q->head) - READ_ONCE(q->tail));
}

/* Receive */

/* Half a page per buffer. A longer frame takes several. */
#define PPE_RX_BUF_SIZE			2048
#define PPE_RX_HEADROOM			(NET_SKB_PAD + EDMA_PREHEADER)
#define PPE_RX_BUF_LEN							\
	(PPE_RX_BUF_SIZE - NET_SKB_PAD -				\
	 SKB_DATA_ALIGN(sizeof(struct skb_shared_info)))

struct ppe_rx_buf {
	struct page *page;
	u32 dma;
	u32 off;
};

struct ppe_rx_stats {
	u64 packets;
	u64 bytes;
	u64 csum_ok;
	u64 csum_sum;
	u64 csum_none;
};

/**
 * struct ppe_rx_ring - the memory of a receive ring and the ring that feeds it
 * @desc: received buffers, cached memory
 * @fill: empty buffers, written by the driver only
 * @buf: what the fill ring's slots hold
 * @pool: where the buffers come from
 * @desc_dma: address of @desc
 * @fill_dma: address of @fill
 * @size: entries of each ring, a power of two
 */
struct ppe_rx_ring {
	__le64 *desc;
	__le64 *fill;
	struct ppe_rx_buf *buf;
	struct page_pool *pool;
	dma_addr_t desc_dma;
	dma_addr_t fill_dma;
	u16 size;
};

/**
 * struct ppe_rxq - a receive ring of the host
 * @ring: its memory
 * @ppe: the packet engine
 * @napi: the poll
 * @dim: chooses the moderation by what the ring receives
 * @events: interrupts, for @dim
 * @packets: frames, for @dim
 * @bytes: their length, for @dim
 * @refill: tries again when no buffer could be had
 * @lane: frames for interfaces with a lane that this poll has taken
 * @lane_no: port numbers of these
 * @lane_count: their number
 * @skb: a frame of several buffers that is not complete
 * @status: the first descriptor of @skb
 * @broken: a buffer of @skb is missing
 * @cons: next descriptor
 * @prod: next slot of the fill ring to use
 * @slot: slot of the oldest buffer that is still out
 * @idx: number of the ring for the stack
 * @desc_id: number of the receive ring in hardware
 * @fill_id: number of the fill ring in hardware
 * @irq: the receive ring's interrupt
 * @name: name of the interrupt, here and in the device tree
 * @no_buf: polls that ended with an empty slot
 * @no_skb: frames dropped for want of memory
 * @no_port: frames from a port that has no device
 * @no_frame: frames of several buffers of which one was missing
 * @lost_buf: buffers that never came back
 * @bad_buf: addresses that are no buffer's
 * @no_flow: frames with the tag of the next hop of a flow that has ended, or is not theirs
 * @flooded: copies of frames from interfaces of other devices
 * @back: frames of these that the switch has given back
 */
struct ppe_rxq {
	struct ppe_rx_ring ring;
	struct ppe *ppe;
	struct napi_struct napi;
	struct dim dim;
	u16 events;
	u64 packets;
	u64 bytes;
	struct timer_list refill;
	struct xdp_frame *lane[NAPI_POLL_WEIGHT];
	u8 lane_no[NAPI_POLL_WEIGHT];
	u8 lane_count;
	struct sk_buff *skb;
	u64 status;
	bool broken;
	u16 cons;
	u16 prod;
	u16 slot;
	u8 idx;
	u8 desc_id;
	u8 fill_id;
	int irq;
	char name[12];
	u64 no_buf;
	u64 no_skb;
	u64 no_port;
	u64 no_frame;
	u64 lost_buf;
	u64 bad_buf;
	u64 no_flow;
	u64 flooded;
	struct ppe_rx_stats back;
};

int ppe_rx_poll(struct napi_struct *napi, int budget);
void ppe_rx_fill(struct ppe_rxq *q);
void ppe_rx_refill_timer(struct timer_list *t);
void ppe_rx_drop_all(struct ppe_rxq *q);

/* The loop, ppe_edma_loop.c */

/*
 * The number of its transmit and receive ring. The ports have the ones below,
 * one each, on every board.
 */
#define PPE_LOOP_RING			6

#define PPE_LOOP_FILL			0

/*
 * The ring for what interfaces of other devices have received. No port is on it, so
 * that none of them has to wait for the other, and the flow-control group is free.
 */
#define PPE_LANE_RING			7
#define PPE_LANE_GROUP			6

/*
 * Two descriptors per frame. A burst of 5 ms at 2.4 Gbit/s, the fastest link of a station
 * with two streams, leaves 600 frames waiting for a port of 1 Gbit/s.
 */
#define PPE_LANE_SIZE			2048

/*
 * It holds what comes between two calls of ppe_loop_turn(). 2048 frames are 1 ms
 * of the shortest ones at 1 Gbit/s. A frame is in one buffer.
 */
#define PPE_LOOP_SIZE			2048
#define PPE_LOOP_BUF_SIZE		2048
#define PPE_LOOP_PAGES			(PPE_LOOP_SIZE * PPE_LOOP_BUF_SIZE / PAGE_SIZE)
#define PPE_LOOP_FRAME			(PPE_LOOP_BUF_SIZE - EDMA_PREHEADER)

struct ppe_loop;

int ppe_loop_start(struct ppe *ppe, const unsigned long *queues);
void ppe_loop_stop(struct ppe *ppe);
unsigned int ppe_loop_turn(struct ppe *ppe);

/* Between the loop and the start and the stop of the engine */
void ppe_edma_loop_swap(struct ppe *ppe, struct ppe_loop **loop);
bool ppe_loop_has(const struct ppe *ppe, u16 queue);
void ppe_loop_setup(struct ppe *ppe);
void ppe_loop_enable(struct ppe *ppe);
void ppe_loop_drain(struct ppe *ppe);

/* Rings */

#define PPE_RX_TABLE			256

/**
 * struct ppe_edma - the engine's rings
 * @lock: covers starting, stopping and resizing. Taken inside the RTNL.
 * @np: its device-tree node
 * @rst: its reset
 * @clk_rate: of the clock that the moderation timers count
 * @rxq: the host's receive rings, one per core
 * @txq: transmit rings, by number in hardware
 * @spare: those of them that nobody has yet and that can complete
 * @users: open ports, and what else needs the engine to run
 * @loop: the loop, if something is shaped
 * @rx_size: entries of a receive ring
 * @tx_size: entries of a transmit ring
 * @rx_coal: moderation of the receive rings
 * @rx_dim: each ring chooses its own instead
 * @table: receive ring by the low byte of the hash
 * @table_user: @table is the administrator's
 * @misc: times each cause of the error interrupt was reported
 * @dead: an error has stopped the engine
 * @off: the engine has stopped for good, before another kernel takes over
 * @closed: it is about to stop or not back yet, and what Wi-Fi receives is for the stack
 */
struct ppe_edma {
	struct mutex lock;
	struct device_node *np;
	struct reset_control *rst;
	unsigned long clk_rate;
	struct ppe_rxq rxq[PPE_RX_RINGS];
	struct ppe_txq *txq[PPE_TX_RINGS];
	u32 spare;
	unsigned int users;
	struct ppe_loop *loop;
	u16 rx_size;
	u16 tx_size;
	struct ppe_coalesce rx_coal;
	bool rx_dim;
	u8 table[PPE_RX_TABLE];
	bool table_user;
	u32 misc[16];
	bool dead;
	bool off;
	bool closed;
};

/* A ring holds at least two of the largest aggregates. */
#define PPE_RING_MIN			256
#define PPE_RING_MAX			4096

int ppe_edma_init(struct ppe *ppe);
int ppe_edma_get(struct ppe *ppe);
void ppe_edma_put(struct ppe *ppe);
bool ppe_edma_rx_wait(struct ppe *ppe);
int ppe_edma_restart(struct ppe *ppe, u16 rx_size, u16 tx_size);
void ppe_edma_recover(struct ppe *ppe);
int ppe_edma_break(struct ppe *ppe);
void ppe_edma_tx_name(struct ppe *ppe, u8 port, u8 number);
bool ppe_edma_tx_idle(struct ppe_txq *q);
void ppe_edma_coalesce_rx(struct ppe *ppe, const struct ppe_coalesce *c,
			  bool adaptive);
void ppe_edma_coalesce_tx(struct ppe_txq *q, const struct ppe_coalesce *c);
bool ppe_edma_coalesce_ok(struct ppe *ppe, const struct ppe_coalesce *c);
void ppe_edma_shutdown(struct ppe *ppe);

int ppe_edma_rx_add(struct ppe *ppe, struct net_device *dev);
void ppe_edma_rx_del(struct ppe *ppe);
struct ppe_txq *ppe_edma_tx_add(struct ppe *ppe, struct net_device *dev,
				u8 port, u8 ring, u8 first, u8 step);
void ppe_edma_tx_del(struct ppe_txq *q);
int ppe_edma_lane_add(struct ppe *ppe, struct net_device *dev);
void ppe_edma_lane_del(struct ppe *ppe);

int ppe_tx_ring_alloc(struct device *dev, struct ppe_tx_ring *r, u16 size);
void ppe_tx_ring_free(struct device *dev, struct ppe_tx_ring *r);

/* Ring memory that the engine writes and the driver reads is cached. */
void ppe_ring_sync(struct device *dev, dma_addr_t dma, u16 size, u16 first,
		   u16 n);

#endif
