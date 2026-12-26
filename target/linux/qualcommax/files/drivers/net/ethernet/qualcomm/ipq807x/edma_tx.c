// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2023-2024, Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * EDMA transmit side. Every port has its own TX rings, one for each of its
 * netdev's TX queues, into which the driver puts packets. A port's TX rings
 * are in a flow control group of their own, so that a port that cannot send
 * holds back its own rings only (see ppe_config_bm()). The hardware
 * reports sent packets in a TX completion ring. There are as many of those
 * as a 10G port has TX queues, shared by all ports: queue n of a 10G port
 * reports to completion ring n. A 1G port has half as many queues. The 1G
 * ports take the completion rings in turns, in the order of their numbers:
 * the first reports to completion rings 0 and 1, the second to 2 and 3, the
 * third to 0 and 1 again, so that their completions are not all dealt with
 * on the same two CPUs. The ring handling is carried over from qca_edma.c.
 */

#include <linux/array_size.h>
#include <linux/compiler.h>
#include <linux/container_of.h>
#include <linux/dev_printk.h>
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/minmax.h>
#include <linux/netdevice.h>
#include <linux/regmap.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <asm/barrier.h>
#include <asm/byteorder.h>

#include "edma.h"
#include "edma_regs.h"
#include "ppe.h"
#include "ppe_regs.h"

/*
 * This register does not read back what was written to it, so it is only
 * ever written as a whole. @ring is a TX completion ring.
 */
void edma_tx_irq_set(struct edma_ring *ring, bool enable)
{
	struct ppe_device *ppe_dev = ring->ppe_dev;

	regmap_write(ppe_dev->regmap,
		     EDMA_BASE_OFFSET +
		     EDMA_REG_TX_INT_MASK(ppe_dev->soc->edma_tx_int_base,
					  ring->id),
		     enable ? EDMA_TX_INT_MASK : 0);
}

irqreturn_t edma_tx_irq(int irq, void *ctx)
{
	struct edma_ring *ring = ctx;
	struct ppe_device *ppe_dev;
	u32 stat;

	ppe_dev = ring->ppe_dev;

	regmap_read(ppe_dev->regmap,
		    EDMA_BASE_OFFSET +
		    EDMA_REG_TX_INT_STAT(ppe_dev->soc->edma_tx_int_base,
					 ring->id),
		    &stat);
	if (!stat)
		return IRQ_NONE;

	edma_tx_irq_set(ring, false);

	if (likely(napi_schedule_prep(&ring->napi)))
		__napi_schedule(&ring->napi);

	return IRQ_HANDLED;
}

/*
 * The TX ring that TX queue @queue of port @port_id goes into: the port's
 * own, counted from the first one it was dealt. How many TX rings each port
 * has and where they start is settled in ppe_netdev_alloc_all(); that and
 * this function are all that says how packets are spread over TX rings.
 */
struct edma_ring *edma_tx_ring_get(struct ppe_device *ppe_dev, int port_id,
				   int queue)
{
	return &ppe_dev->edma.txdesc[ppe_dev->ports[port_id]->tx_ring_base +
				     queue];
}

int edma_tx_rings_alloc(struct ppe_device *ppe_dev)
{
	const struct ppe_soc_data *soc = ppe_dev->soc;
	struct edma *edma = &ppe_dev->edma;
	struct edma_ring *ring;
	struct ppe_port *port;
	int i, q, ret;
	int gmacs = 0;

	edma->num_txcmpl = 0;
	for (i = 0; i < ARRAY_SIZE(ppe_dev->ports); i++)
		if (ppe_dev->ports[i])
			edma->num_txcmpl = max(edma->num_txcmpl,
					       ppe_dev->ports[i]->num_txq);

	for (i = 0; i < ARRAY_SIZE(ppe_dev->ports); i++) {
		port = ppe_dev->ports[i];
		if (!port || i >= soc->first_xgmac_port)
			continue;

		port->tx_cmpl_base = gmacs++ * port->num_txq %
				     edma->num_txcmpl;
	}

	/* The highest numbered completion rings */
	for (q = 0; q < edma->num_txcmpl; q++) {
		ring = &edma->txcmpl[q];
		ring->id = soc->edma_num_txcmpl_rings - edma->num_txcmpl + q;

		ret = edma_ring_alloc(ppe_dev, ring, EDMA_TXCMPL_RING_SIZE);
		if (ret)
			goto err;
	}

	for (i = 0; i < ARRAY_SIZE(ppe_dev->ports); i++) {
		port = ppe_dev->ports[i];
		if (!port)
			continue;

		for (q = 0; q < port->num_txq; q++) {
			ring = edma_tx_ring_get(ppe_dev, i, q);
			ring->id = port->tx_ring_base + q;
			ring->queue = q;
			ring->port = i;

			ret = edma_ring_alloc(ppe_dev, ring, EDMA_TX_RING_SIZE);
			if (ret)
				goto err;

			ring->skb_store = kzalloc_objs(*ring->skb_store,
						       ring->count);
			if (!ring->skb_store) {
				ret = -ENOMEM;
				goto err;
			}
		}
	}

	return 0;

err:
	edma_tx_rings_free(ppe_dev);
	return ret;
}

/*
 * The rings are off in the hardware by now. Packets it never reported as
 * sent are still in the stores.
 */
void edma_tx_rings_free(struct ppe_device *ppe_dev)
{
	struct edma *edma = &ppe_dev->edma;
	struct edma_txdesc *desc;
	struct edma_ring *ring;
	struct sk_buff *skb;
	int i, slot;

	for (i = 0; i < ARRAY_SIZE(edma->txdesc); i++) {
		ring = &edma->txdesc[i];
		if (!ring->desc)
			continue;

		desc = ring->desc;
		for (slot = 0; ring->skb_store && slot < ring->count; slot++) {
			skb = ring->skb_store[slot];
			if (!skb)
				continue;

			dma_unmap_single(ppe_dev->dev,
					 le32_to_cpu(desc[slot].buffer_addr),
					 skb->len, DMA_TO_DEVICE);
			dev_kfree_skb_any(skb);
		}

		kfree(ring->skb_store);
		ring->skb_store = NULL;
		edma_ring_free(ppe_dev, ring);
	}

	for (i = 0; i < edma->num_txcmpl; i++)
		edma_ring_free(ppe_dev, &edma->txcmpl[i]);
}

void edma_tx_rings_configure(struct ppe_device *ppe_dev)
{
	const struct ppe_soc_data *soc = ppe_dev->soc;
	struct regmap *regmap = ppe_dev->regmap;
	struct edma *edma = &ppe_dev->edma;
	struct edma_ring *ring;
	u32 cons;
	int i;

	for (i = 0; i < ARRAY_SIZE(edma->txdesc); i++) {
		ring = &edma->txdesc[i];
		if (!ring->desc)
			continue;

		regmap_write(regmap,
			     EDMA_BASE_OFFSET + EDMA_REG_TXDESC_BA(ring->id),
			     (u32)ring->dma);
		regmap_write(regmap, EDMA_BASE_OFFSET +
			     EDMA_REG_TXDESC_RING_SIZE(ring->id),
			     ring->count & EDMA_TXDESC_RING_SIZE_MASK);

		/* Start where the hardware stands */
		regmap_read(regmap, EDMA_BASE_OFFSET +
			    EDMA_REG_TXDESC_CONS_IDX(ring->id), &cons);
		regmap_write(regmap, EDMA_BASE_OFFSET +
			     EDMA_REG_TXDESC_PROD_IDX(ring->id),
			     cons & EDMA_TXDESC_CONS_IDX_MASK);
		ring->prod = cons & EDMA_TXDESC_CONS_IDX_MASK &
			     (ring->count - 1);
		ring->cons = ring->prod;
	}

	for (i = 0; i < edma->num_txcmpl; i++) {
		ring = &edma->txcmpl[i];

		regmap_write(regmap,
			     EDMA_BASE_OFFSET +
			     EDMA_REG_TXCMPL_BA(soc->edma_txcmpl_base,
						ring->id),
			     (u32)ring->dma);
		regmap_write(regmap,
			     EDMA_BASE_OFFSET +
			     EDMA_REG_TXCMPL_RING_SIZE(soc->edma_txcmpl_base,
						       ring->id),
			     ring->count & EDMA_TXDESC_RING_SIZE_MASK);
		regmap_write(regmap,
			     EDMA_BASE_OFFSET +
			     EDMA_REG_TXCMPL_CTRL(soc->edma_txcmpl_base,
						  ring->id),
			     EDMA_TXCMPL_RETMODE_OPAQUE);

		regmap_write(regmap,
			     EDMA_BASE_OFFSET +
			     EDMA_REG_TX_MOD_TIMER(soc->edma_tx_int_base,
						   ring->id),
			     EDMA_TX_MOD_TIMER);
		regmap_write(regmap,
			     EDMA_BASE_OFFSET +
			     EDMA_REG_TX_INT_CTRL(soc->edma_tx_int_base,
						  ring->id),
			     0x2);
	}
}

/* How many slots of a TX ring the driver may still fill */
static u16 edma_tx_ring_free_slots(struct edma_ring *ring)
{
	struct regmap *regmap = ring->ppe_dev->regmap;
	u32 prod, cons;

	regmap_read(regmap, EDMA_BASE_OFFSET +
		    EDMA_REG_TXDESC_PROD_IDX(ring->id), &prod);
	regmap_read(regmap, EDMA_BASE_OFFSET +
		    EDMA_REG_TXDESC_CONS_IDX(ring->id), &cons);

	/*
	 * A slot the hardware is done with still holds its packet until the
	 * completion of that packet has been dealt with. While the slot the
	 * next packet goes into is taken the ring has no room, whatever the
	 * positions of the hardware say: edma_xmit() turns the packet away.
	 */
	if (READ_ONCE(ring->skb_store[prod & (ring->count - 1)]))
		return 0;

	return (cons - prod - 1) & (ring->count - 1);
}

/*
 * Stop a port's TX queue because its TX ring is full or nearly so. The
 * completion poll runs at the same time and wakes the queue, so look again
 * afterwards: it may have made room just before the queue was stopped.
 */
static void edma_tx_queue_stop(struct edma_ring *ring, struct ppe_port *port,
			       struct netdev_queue *txq)
{
	port->tx_ring_stopped[ring->queue]++;
	netif_tx_stop_queue(txq);
	/*
	 * Pairs with the barrier in edma_tx_clean(): either the completion
	 * poll sees the queue stopped, or the slots it emptied are seen here.
	 */
	smp_mb();
	if (edma_tx_ring_free_slots(ring) > EDMA_TX_RING_THRESH) {
		port->tx_ring_rewoken[ring->queue]++;
		netif_tx_wake_queue(txq);
	}
}

/*
 * Tell the hardware how far a TX ring has been filled.
 */
static void edma_tx_ring_kick(struct edma_ring *ring)
{
	/* The slots have to be written before the hardware sees them */
	wmb();
	regmap_write(ring->ppe_dev->regmap,
		     EDMA_BASE_OFFSET + EDMA_REG_TXDESC_PROD_IDX(ring->id),
		     ring->prod);
}

/*
 * The stack hands packets over in runs and says for each whether more follow;
 * the hardware is only told at the end of a run. A packet that is dropped
 * before it gets into the ring may have been the last of its run: tell the
 * hardware about the ones before it. Called under the TX queue's lock, like
 * edma_xmit().
 */
void edma_tx_flush(struct ppe_device *ppe_dev, struct net_device *netdev,
		   unsigned int queue)
{
	struct ppe_port *port = netdev_priv(netdev);

	edma_tx_ring_kick(edma_tx_ring_get(ppe_dev, port->port_id, queue));
}

/*
 * Put one packet into the TX ring of its port and TX queue. The packet is
 * linear, has room for the pre-header in front and is the driver's alone;
 * ppe_netdev_xmit() saw to that.
 *
 * A TX ring takes the packets of one TX queue of one netdev only, and the
 * stack holds that queue's lock around this, so nothing else fills the ring
 * at the same time.
 *
 * The ring's registers are touched as little as can be: on four CPUs sending
 * at once they are what the CPUs wait for. The driver remembers how far it
 * has filled the ring. It asks the hardware how far it has sent only when,
 * going by what it last heard, the ring is about to run short. And it tells
 * the hardware about new packets once for a run of packets, not for each.
 */
netdev_tx_t edma_xmit(struct ppe_device *ppe_dev, struct net_device *netdev,
		      struct sk_buff *skb)
{
	struct ppe_port *port = netdev_priv(netdev);
	struct regmap *regmap = ppe_dev->regmap;
	int queue = skb_get_queue_mapping(skb);
	struct edma_preheader *txph;
	struct netdev_queue *txq;
	struct edma_txdesc *desc;
	struct edma_ring *ring;
	u16 prod, cons, next;
	unsigned int len;
	bool kick, stop;
	dma_addr_t dma;
	u32 val;

	txq = netdev_get_tx_queue(netdev, queue);
	ring = edma_tx_ring_get(ppe_dev, port->port_id, queue);

	prod = ring->prod;
	next = (prod + 1) & (ring->count - 1);

	if (((ring->cons - next - 1) & (ring->count - 1)) <
	    EDMA_TX_RING_THRESH) {
		regmap_read(regmap, EDMA_BASE_OFFSET +
			    EDMA_REG_TXDESC_CONS_IDX(ring->id), &val);
		ring->cons = val & EDMA_TXDESC_CONS_IDX_MASK &
			     (ring->count - 1);
	}
	cons = ring->cons;

	/*
	 * No room. edma_xmit() has not touched the packet up to here and
	 * keeps no pointer to it: the stack takes it back and sends it again.
	 * The run it was part of ends here.
	 *
	 * A slot is this side's to fill only once the completion poll has
	 * emptied its place in the store: until then the poll still reads
	 * the slot. Pairs with the smp_store_release() in edma_tx_clean().
	 */
	if (next == cons || smp_load_acquire(&ring->skb_store[prod])) {
		edma_tx_ring_kick(ring);
		edma_tx_queue_stop(ring, port, txq);
		return NETDEV_TX_BUSY;
	}

	len = skb->len;

	/*
	 * Only the ring with the slot and the port are set. Other bits of
	 * the pre-header make the PPE drop the frame or queue it where
	 * nothing takes it out again.
	 */
	txph = skb_push(skb, EDMA_PREHDR_SIZE);
	memset(txph, 0, EDMA_PREHDR_SIZE);
	txph->opaque = cpu_to_le32(ring->id << EDMA_TX_OPAQUE_RING_SHIFT |
				   prod);
	txph->dst_info = cpu_to_le16((EDMA_PREHDR_TYPE_PORT << 8) |
				     (port->port_id &
				      EDMA_PREHDR_DST_PORT_MASK));

	dma = dma_map_single(ppe_dev->dev, skb->data, skb->len,
			     DMA_TO_DEVICE);
	if (dma_mapping_error(ppe_dev->dev, dma)) {
		edma_tx_ring_kick(ring);
		dev_kfree_skb_any(skb);
		DEV_STATS_INC(netdev, tx_dropped);
		return NETDEV_TX_OK;
	}

	ring->skb_store[prod] = skb;

	desc = ring->desc;
	desc += prod;
	desc->buffer_addr = cpu_to_le32(dma);
	desc->word1 = cpu_to_le32(EDMA_TXDESC_PREHEADER |
				  (EDMA_PREHDR_SIZE <<
				   EDMA_TXDESC_DATA_OFFSET_SHIFT) |
				  (len & EDMA_TXDESC_DATA_LENGTH_MASK));

	port->tx_ring_packets[queue]++;

	/*
	 * "Sent" is noted before the hardware can see the packet: once it
	 * can, it may report the packet as sent at any moment, and a
	 * completion must not be accounted before its packet.
	 */
	ring->prod = next;
	kick = __netdev_tx_sent_queue(txq, len, netdev_xmit_more());
	stop = ((cons - next - 1) & (ring->count - 1)) < EDMA_TX_RING_THRESH;

	/*
	 * A queue is only ever stopped with the hardware told about every
	 * packet in the ring: edma_tx_ring_free_slots() goes by the
	 * hardware's registers.
	 */
	if (kick || stop)
		edma_tx_ring_kick(ring);

	if (stop)
		edma_tx_queue_stop(ring, port, txq);

	return NETDEV_TX_OK;
}

/*
 * Free the packets the hardware reports as sent in a TX completion ring. At
 * most @budget entries are looked at. Each entry carries what the packet's
 * pre-header was given: its TX ring and its slot there.
 */
static int edma_tx_clean(struct edma_ring *cmpl_ring, int budget)
{
	struct ppe_device *ppe_dev = cmpl_ring->ppe_dev;
	const struct ppe_soc_data *soc = ppe_dev->soc;
	struct regmap *regmap = ppe_dev->regmap;
	unsigned int bytes[PPE_NUM_PORTS] = {};
	unsigned int pkts[PPE_NUM_PORTS] = {};
	struct edma *edma = &ppe_dev->edma;
	u32 val, opaque, ring_id, slot;
	struct edma_txdesc *txdesc;
	struct netdev_queue *txq;
	struct edma_txcmpl *cmpl;
	struct edma_ring *ring;
	struct ppe_port *port;
	struct sk_buff *skb;
	unsigned int len;
	u16 prod, cons;
	dma_addr_t dma;
	int done = 0;
	int cmpl_idx;
	int i;

	cmpl_idx = cmpl_ring - edma->txcmpl;

	regmap_read(regmap,
		    EDMA_BASE_OFFSET +
		    EDMA_REG_TXCMPL_PROD_IDX(soc->edma_txcmpl_base,
					     cmpl_ring->id),
		    &val);
	prod = val & EDMA_TXCMPL_PROD_IDX_MASK;

	regmap_read(regmap,
		    EDMA_BASE_OFFSET +
		    EDMA_REG_TXCMPL_CONS_IDX(soc->edma_txcmpl_base,
					     cmpl_ring->id),
		    &val);
	cons = val & EDMA_TXCMPL_CONS_IDX_MASK;

	while (cons != prod && done < budget) {
		cmpl = cmpl_ring->desc;
		cmpl += cons;

		opaque = le32_to_cpu(cmpl->buffer_addr);
		ring_id = opaque >> EDMA_TX_OPAQUE_RING_SHIFT;
		slot = opaque & EDMA_TX_OPAQUE_SLOT_MASK;

		ring = ring_id < ARRAY_SIZE(edma->txdesc) ?
		       &edma->txdesc[ring_id] : NULL;
		skb = ring && ring->skb_store && slot < ring->count ?
		      ring->skb_store[slot] : NULL;
		if (unlikely(!skb)) {
			cmpl_ring->tx_no_packet++;
			edma_ring_fault_note(ppe_dev, EDMA_RING_FAULT_NO_PACKET,
					     cmpl_ring->id, cons, opaque, 0);
			dev_warn_ratelimited(ppe_dev->dev,
					     "TX completion %#010x, which holds no packet\n",
					     opaque);
		} else {
			txdesc = ring->desc;
			dma = le32_to_cpu(txdesc[slot].buffer_addr);
			len = skb->len;
			/*
			 * What unmapping needs is out of the slot. Emptying
			 * its place in the store hands the slot back to
			 * edma_xmit(), which may put the next packet into it
			 * on another CPU at once. Pairs with the
			 * smp_load_acquire() there.
			 */
			smp_store_release(&ring->skb_store[slot], NULL);

			dma_unmap_single(ppe_dev->dev, dma, len,
					 DMA_TO_DEVICE);
			port = netdev_priv(skb->dev);
			pkts[port->port_id]++;
			bytes[port->port_id] += len - EDMA_PREHDR_SIZE;
			napi_consume_skb(skb, budget);
		}

		if (++cons == cmpl_ring->count)
			cons = 0;

		done++;
	}

	if (!done)
		return 0;

	/* The entries have been dealt with before the hardware is told so */
	wmb();
	regmap_write(regmap,
		     EDMA_BASE_OFFSET +
		     EDMA_REG_TXCMPL_CONS_IDX(soc->edma_txcmpl_base,
					      cmpl_ring->id),
		     cons);

	/*
	 * This completion ring reports for one TX ring of every port that
	 * uses it. What this round completed for a port is
	 * reported to the stack in one go: the byte queue limits size the
	 * queue by how much one round completes, so a report per packet
	 * shrinks the limit to two packets.
	 *
	 * A stopped queue is woken whatever its link: one stopped while the
	 * link was down would otherwise stay stopped once the ring has
	 * drained, with no completion left to wake it. A port that has been
	 * closed keeps its queues stopped.
	 *
	 * The barrier pairs with the one in edma_tx_queue_stop(): either that
	 * sees the emptied slots or the stopped queue is seen here.
	 */
	smp_mb();
	for (i = 0; i < ARRAY_SIZE(ppe_dev->ports); i++) {
		int q;

		port = ppe_dev->ports[i];
		if (!port)
			continue;

		/* The port's TX queue that reports to this completion ring */
		q = cmpl_idx - port->tx_cmpl_base;
		if (q < 0 || q >= port->num_txq)
			continue;

		txq = netdev_get_tx_queue(port->netdev, q);
		if (pkts[i])
			netdev_tx_completed_queue(txq, pkts[i], bytes[i]);

		if (!netif_tx_queue_stopped(txq) ||
		    !netif_running(port->netdev))
			continue;

		ring = edma_tx_ring_get(ppe_dev, i, q);
		if (edma_tx_ring_free_slots(ring) > EDMA_TX_RING_THRESH) {
			port->tx_ring_woken[q]++;
			netif_tx_wake_queue(txq);
		}
	}

	return done;
}

int edma_tx_poll(struct napi_struct *napi, int budget)
{
	struct edma_ring *ring = container_of(napi, struct edma_ring, napi);
	struct ppe_device *ppe_dev = ring->ppe_dev;
	int done;
	u32 stat;

	done = edma_tx_clean(ring, budget);
	if (done >= budget)
		return budget;

	regmap_read(ppe_dev->regmap,
		    EDMA_BASE_OFFSET +
		    EDMA_REG_TX_INT_STAT(ppe_dev->soc->edma_tx_int_base,
					 ring->id),
		    &stat);
	if (stat)
		return budget;

	if (napi_complete_done(napi, done))
		edma_tx_irq_set(ring, true);

	return done;
}
