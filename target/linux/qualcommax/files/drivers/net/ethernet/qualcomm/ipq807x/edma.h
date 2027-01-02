/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2023-2024, Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * Qualcomm IPQ807x Ethernet driver: the EDMA, which carries packets between
 * the PPE and the host.
 */

#ifndef __IPQ807X_EDMA_H
#define __IPQ807X_EDMA_H

#include <linux/irqreturn.h>
#include <linux/netdevice.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

struct clk;
struct page;
struct page_pool;
struct ppe_device;
struct ppe_port;
struct reset_control;

#define EDMA_MAX_RX_GROUPS	4
#define EDMA_MAX_TX_QUEUES	4
#define EDMA_NUM_TXDESC_RINGS	24

/*
 * One EDMA ring. Which of the fields below are used depends on the kind of
 * ring.
 */
struct edma_ring {
	struct ppe_device *ppe_dev;
	void *desc;
	dma_addr_t dma;
	u16 count;
	/* The ring's number in the hardware */
	u8 id;

	/*
	 * RX ring, RX fill ring and TX completion ring: the interrupt.
	 * RX ring and TX completion ring: the poll.
	 */
	int irq;
	bool irq_requested;
	char irq_name[16];
	struct napi_struct napi;

	/*
	 * RX fill ring: the page in each slot and where the pages come from.
	 * The slots are filled by the RX ring's poll only.
	 */
	struct page **page_store;
	struct page_pool *page_pool;

	/*
	 * RX ring: its fill ring, and a frame the hardware spread over
	 * several buffers of which not all have arrived yet
	 */
	struct edma_ring *fill;
	struct sk_buff *frame;
	bool frame_drop;
	u64 rx_packets;
	u64 rx_nobuf;
	u64 rx_frame_err;
	/*
	 * RX ring: how often a page came back that is not in the store, and
	 * how often the fill ring ran out of buffers
	 */
	u64 rx_bad_page;
	u64 rx_fill_empty;
	/* Fill ring: found without a single buffer and not refilled since */
	bool fill_empty;

	/* TX completion ring: how often a completion named no packet */
	u64 tx_no_packet;

	/*
	 * TX ring: the packet in each slot, and which TX queue of its port
	 * goes into it. A slot is filled under that TX queue's lock and
	 * emptied by the poll of the ring's completion ring.
	 */
	struct sk_buff **skb_store;
	u8 queue;
	/* TX ring: the port it belongs to */
	u8 port;
	/*
	 * TX ring: how far the driver has filled it, and how far the hardware
	 * had sent when the driver last asked. Both are the xmit side's.
	 */
	u16 prod;
	u16 cons;
};

/* The errors the EDMA reports with its error interrupt */
#define EDMA_MISC_NUM_ERRORS	9

/* What is handed to the health reporters with a report */
struct edma_hw_fault {
	u32 bits;
	u32 raw;
};

enum edma_ring_fault_kind {
	EDMA_RING_FAULT_BAD_PAGE,
	EDMA_RING_FAULT_NO_PACKET,
};

struct edma_ring_fault {
	u8 kind;
	u8 ring;
	u32 slot;
	u32 word[2];
};

struct edma {
	struct clk *sys_clk;
	struct clk *apb_clk;
	struct reset_control *rst;

	/*
	 * One RX ring with its fill ring for each CPU, at most
	 * EDMA_MAX_RX_GROUPS
	 */
	u8 num_rx;
	struct edma_ring rxdesc[EDMA_MAX_RX_GROUPS];
	struct edma_ring rxfill[EDMA_MAX_RX_GROUPS];

	/*
	 * TX rings by their number in the hardware; one the host does not
	 * use has no slots. TX completion rings by TX queue: completion ring
	 * n reports for the TX ring of every port's TX queue n.
	 */
	u8 num_txcmpl;
	struct edma_ring txdesc[EDMA_NUM_TXDESC_RINGS];
	struct edma_ring txcmpl[EDMA_MAX_TX_QUEUES];

	u32 rx_buffer_size;

	/*
	 * Never registered. They only carry the NAPI instances, the RX
	 * rings' on one and the TX completion rings' on the other.
	 */
	struct net_device *rx_napi_dev;
	struct net_device *tx_napi_dev;

	int misc_irq;
	/*
	 * The error interrupt. misc_lock guards the mask register, the copy
	 * of what is still unmasked in it, and what the handler and the
	 * polls leave for the work to report.
	 */
	spinlock_t misc_lock;
	u32 misc_enabled;
	u32 misc_pending;
	u32 misc_raw;
	u64 misc_count[EDMA_MISC_NUM_ERRORS];
	/*
	 * How many error interrupts came with none of the unmasked errors
	 * set
	 */
	u64 misc_unknown;

	/* Under misc_lock: a fault that has not been reported yet */
	bool ring_fault_pending;
	struct edma_ring_fault ring_fault;
	/*
	 * Under misc_lock, a bit for each of the host's fill rings: the ones
	 * that hold no buffer now, and the ones that ran empty and have not
	 * been reported yet
	 */
	u8 fill_empty;
	u8 fill_unreported;
	/*
	 * The work's own: it has reported an empty fill ring and not yet
	 * told the reporter that none is empty any more
	 */
	bool fill_in_error;

	/* Reports to the health reporters: they may sleep */
	struct work_struct fault_work;
};

/* edma.c */
int edma_setup(struct ppe_device *ppe_dev);
void edma_teardown(struct ppe_device *ppe_dev);
int edma_ring_alloc(struct ppe_device *ppe_dev, struct edma_ring *ring,
		    int count);
void edma_ring_free(struct ppe_device *ppe_dev, struct edma_ring *ring);
void edma_qid2rid_write_host(struct ppe_device *ppe_dev);
void edma_misc_irq_enable(struct ppe_device *ppe_dev, bool enable);
int edma_misc_recover(struct ppe_device *ppe_dev);
const char *edma_misc_error_name(int i);
void edma_ring_fault_note(struct ppe_device *ppe_dev, u8 kind, u8 ring,
			  u32 slot, u32 word0, u32 word1);
void edma_fill_empty_note(struct ppe_device *ppe_dev, struct edma_ring *fill,
			  bool empty);

/* edma_rx.c */
int edma_rx_rings_alloc(struct ppe_device *ppe_dev);
void edma_rx_rings_free(struct ppe_device *ppe_dev);
void edma_rx_rings_configure(struct ppe_device *ppe_dev);
void edma_rx_irq_set(struct edma_ring *ring, bool enable);
irqreturn_t edma_rx_irq(int irq, void *ctx);
int edma_rx_poll(struct napi_struct *napi, int budget);

/* edma_tx.c */
struct edma_ring *edma_tx_ring_get(struct ppe_device *ppe_dev, int port_id,
				   int queue);
int edma_tx_rings_alloc(struct ppe_device *ppe_dev);
void edma_tx_rings_free(struct ppe_device *ppe_dev);
void edma_tx_rings_configure(struct ppe_device *ppe_dev);
void edma_tx_irq_set(struct edma_ring *ring, bool enable);
irqreturn_t edma_tx_irq(int irq, void *ctx);
int edma_tx_poll(struct napi_struct *napi, int budget);
void edma_tx_flush(struct ppe_device *ppe_dev, struct net_device *netdev,
		   unsigned int queue);
netdev_tx_t edma_xmit(struct ppe_device *ppe_dev, struct net_device *netdev,
		      struct sk_buff *skb);

#endif /* __IPQ807X_EDMA_H */
