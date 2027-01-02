// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2023-2024, Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * EDMA receive side. Every CPU that gets one has an RX ring, in which the
 * hardware hands received packets back, with an RX fill ring of its own, into
 * which the driver puts empty pages, and a page pool of its own. An RX ring
 * and its fill ring are only ever worked on by that RX ring's poll. The ring
 * handling is carried over from qca_edma.c.
 */

#include <linux/array_size.h>
#include <linux/compiler.h>
#include <linux/container_of.h>
#include <linux/dev_printk.h>
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/etherdevice.h>
#include <linux/interrupt.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#include <linux/netdevice.h>
#include <linux/regmap.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <net/page_pool/helpers.h>
#include <asm/barrier.h>
#include <asm/byteorder.h>

#include "edma.h"
#include "edma_regs.h"
#include "ppe.h"

/* @ring is an RX ring. Its fill ring's interrupt goes with its own. */
void edma_rx_irq_set(struct edma_ring *ring, bool enable)
{
	struct regmap *regmap = ring->ppe_dev->regmap;

	regmap_write(regmap, EDMA_BASE_OFFSET +
		     EDMA_REG_RXFILL_INT_MASK(ring->fill->id),
		     enable ? EDMA_RXFILL_INT_MASK : 0);
	regmap_write(regmap,
		     EDMA_BASE_OFFSET + EDMA_REG_RXDESC_INT_MASK(ring->id),
		     enable ? EDMA_RXDESC_INT_MASK_PKT_INT : 0);
}

/* Shared by an RX ring's and its fill ring's interrupt lines. */
irqreturn_t edma_rx_irq(int irq, void *ctx)
{
	struct edma_ring *ring = ctx;
	u32 rxdesc_stat, rxfill_stat;
	struct regmap *regmap;

	regmap = ring->ppe_dev->regmap;

	regmap_read(regmap,
		    EDMA_BASE_OFFSET + EDMA_REG_RXDESC_INT_STAT(ring->id),
		    &rxdesc_stat);
	regmap_read(regmap,
		    EDMA_BASE_OFFSET + EDMA_REG_RXFILL_INT_STAT(ring->fill->id),
		    &rxfill_stat);
	if (!rxdesc_stat && !rxfill_stat)
		return IRQ_NONE;

	edma_rx_irq_set(ring, false);

	if (likely(napi_schedule_prep(&ring->napi)))
		__napi_schedule(&ring->napi);

	return IRQ_HANDLED;
}

/*
 * The host's RX rings are the highest numbered ones, and so are its fill
 * rings: with four CPUs RX rings 12 to 15 and fill rings 4 to 7.
 */
int edma_rx_rings_alloc(struct ppe_device *ppe_dev)
{
	const struct ppe_soc_data *soc = ppe_dev->soc;
	struct edma *edma = &ppe_dev->edma;
	struct edma_ring *rx, *fill;
	int i, ret;

	for (i = 0; i < edma->num_rx; i++) {
		rx = &edma->rxdesc[i];
		fill = &edma->rxfill[i];

		rx->id = soc->edma_num_rxdesc_rings - edma->num_rx + i;
		fill->id = soc->edma_num_rxfill_rings - edma->num_rx + i;
		rx->fill = fill;

		ret = edma_ring_alloc(ppe_dev, fill, EDMA_RX_RING_SIZE);
		if (ret)
			goto err;

		fill->page_store = kzalloc_objs(*fill->page_store,
						EDMA_RX_RING_SIZE);
		if (!fill->page_store) {
			ret = -ENOMEM;
			goto err;
		}

		ret = edma_ring_alloc(ppe_dev, rx, EDMA_RX_RING_SIZE);
		if (ret)
			goto err;
	}

	return 0;

err:
	edma_rx_rings_free(ppe_dev);
	return ret;
}

/*
 * The rings are off in the hardware by now. Whatever is still noted in a
 * store goes back to its pool; the hardware's indices say nothing about the
 * pages it had already fetched. So does a frame of which only a part had
 * arrived.
 */
void edma_rx_rings_free(struct ppe_device *ppe_dev)
{
	struct edma *edma = &ppe_dev->edma;
	struct edma_ring *rx, *fill;
	int i, slot;

	for (i = 0; i < edma->num_rx; i++) {
		rx = &edma->rxdesc[i];
		fill = &edma->rxfill[i];

		if (rx->frame)
			dev_kfree_skb_any(rx->frame);
		rx->frame = NULL;
		rx->frame_drop = false;

		for (slot = 0; fill->page_store && slot < fill->count; slot++)
			if (fill->page_store[slot])
				page_pool_put_full_page(fill->page_pool,
							fill->page_store[slot],
							false);

		kfree(fill->page_store);
		fill->page_store = NULL;

		edma_ring_free(ppe_dev, fill);
		edma_ring_free(ppe_dev, rx);
	}
}

/*
 * Put @page into slot @prod of a fill ring and note it in the store under
 * @store_idx. That number is also written where the pre-header will start,
 * so that the page can be found in the store again when the hardware hands
 * it back.
 *
 * The hardware does not know of the slot yet: the caller tells it, by
 * writing the ring's new producer index after a write barrier.
 */
static void edma_rx_fill_slot(struct edma_ring *fill, struct page *page,
			      u16 prod, u32 store_idx)
{
	struct ppe_device *ppe_dev = fill->ppe_dev;
	struct edma_rxfill_desc *desc = fill->desc;
	struct edma_preheader *rxph;
	dma_addr_t dma;

	dma = page_pool_get_dma_addr(page) + NET_SKB_PAD;
	rxph = page_address(page) + NET_SKB_PAD;
	rxph->opaque = cpu_to_le32(store_idx);
	/* In the direction the pool mapped the page in */
	dma_sync_single_for_device(ppe_dev->dev, dma, sizeof(rxph->opaque),
				   page_pool_get_dma_dir(fill->page_pool));

	fill->page_store[store_idx] = page;

	desc += prod;
	desc->buffer_addr = cpu_to_le32(dma);
	desc->word1 = cpu_to_le32(ppe_dev->edma.rx_buffer_size &
				  EDMA_RXFILL_BUF_SIZE_MASK);
}

/*
 * Put empty pages into a fill ring until it is full. This is how a ring gets
 * its pages when the driver loads. While packets flow the RX poll puts one
 * page back for every page it takes, so the ring stays full; this only finds
 * something to do again if the ring was drained some other way.
 */
static int edma_rx_fill(struct edma_ring *fill)
{
	struct regmap *regmap = fill->ppe_dev->regmap;
	u16 prod, cons, next;
	struct page *page;
	int filled = 0;
	u32 val;

	regmap_read(regmap, EDMA_BASE_OFFSET +
		    EDMA_REG_RXFILL_PROD_IDX(fill->id), &val);
	prod = val & EDMA_RXFILL_PROD_IDX_MASK & (fill->count - 1);

	regmap_read(regmap, EDMA_BASE_OFFSET +
		    EDMA_REG_RXFILL_CONS_IDX(fill->id), &val);
	cons = val & EDMA_RXFILL_CONS_IDX_MASK & (fill->count - 1);

	while (1) {
		next = (prod + 1) & (fill->count - 1);
		if (next == cons)
			break;

		/* The hardware may still hold the page noted here */
		if (unlikely(fill->page_store[prod]))
			break;

		page = page_pool_dev_alloc_pages(fill->page_pool);
		if (unlikely(!page))
			break;

		edma_rx_fill_slot(fill, page, prod, prod);

		filled++;
		prod = next;
	}

	if (filled) {
		/* The slots have to be written before the hardware sees them */
		wmb();
		regmap_write(regmap, EDMA_BASE_OFFSET +
			     EDMA_REG_RXFILL_PROD_IDX(fill->id),
			     prod & EDMA_RXFILL_PROD_IDX_MASK);
	}

	return filled;
}

void edma_rx_rings_configure(struct ppe_device *ppe_dev)
{
	struct regmap *regmap = ppe_dev->regmap;
	struct edma *edma = &ppe_dev->edma;
	struct edma_ring *rx, *fill;
	u32 val;
	int i;

	for (i = 0; i < edma->num_rx; i++) {
		rx = &edma->rxdesc[i];
		fill = &edma->rxfill[i];

		regmap_write(regmap,
			     EDMA_BASE_OFFSET + EDMA_REG_RXFILL_BA(fill->id),
			     (u32)fill->dma);
		regmap_write(regmap, EDMA_BASE_OFFSET +
			     EDMA_REG_RXFILL_RING_SIZE(fill->id),
			     fill->count & EDMA_RXFILL_RING_SIZE_MASK);

		regmap_write(regmap,
			     EDMA_BASE_OFFSET + EDMA_REG_RXDESC_BA(rx->id),
			     (u32)rx->dma);

		val = rx->count & EDMA_RXDESC_RING_SIZE_MASK;
		val |= (EDMA_PREHDR_SIZE & EDMA_RXDESC_PL_OFFSET_MASK)
		       << EDMA_RXDESC_PL_OFFSET_SHIFT;
		regmap_write(regmap, EDMA_BASE_OFFSET +
			     EDMA_REG_RXDESC_RING_SIZE(rx->id), val);

		regmap_write(regmap,
			     EDMA_BASE_OFFSET + EDMA_REG_RX_MOD_TIMER(rx->id),
			     EDMA_RX_MOD_TIMER_INIT);
		regmap_write(regmap,
			     EDMA_BASE_OFFSET + EDMA_REG_RX_INT_CTRL(rx->id),
			     0x2);

		edma_rx_fill(fill);
	}
}

/*
 * The hardware does not write a complete preheader to continuation
 * buffers. On IPQ8074, we observed that the buffer index written by
 * the driver remains intact, even for frames spanning multiple pages.
 *
 * Use that index to locate the page and fall back to a linear search
 * if the index does not match.
 */
static int edma_rx_page_take(struct edma_ring *fill, struct page *page,
			     u32 store_idx)
{
	int i;

	if (likely(store_idx < fill->count &&
		   fill->page_store[store_idx] == page)) {
		fill->page_store[store_idx] = NULL;
		return store_idx;
	}

	for (i = 0; i < fill->count; i++) {
		if (fill->page_store[i] != page)
			continue;

		fill->page_store[i] = NULL;
		return i;
	}

	return -1;
}

/*
 * The port a frame came in on, from the pre-header in the frame's first
 * buffer; NULL if that is not a port of this board or the port is not open.
 */
static struct ppe_port *edma_rx_port(struct ppe_device *ppe_dev,
				     struct page *page)
{
	struct edma_preheader *rxph = page_address(page) + NET_SKB_PAD;
	u16 src_info = le16_to_cpu(rxph->src_info);
	struct ppe_port *port;

	if (unlikely(EDMA_PREHDR_SRC_TYPE(src_info) != EDMA_PREHDR_TYPE_PORT))
		return NULL;

	src_info &= EDMA_PREHDR_SRC_PORT_MASK;
	port = src_info < ARRAY_SIZE(ppe_dev->ports) ?
	       ppe_dev->ports[src_info] : NULL;
	if (unlikely(!port || !netif_running(port->netdev)))
		return NULL;

	return port;
}

/*
 * One slot of an RX ring. The page the hardware handed back in it is
 * replaced in the fill ring, and goes into the frame it is a part of.
 *
 * @fill_prod is where the next buffer goes into the fill ring. It is moved
 * on for every buffer put there; the caller tells the hardware afterwards.
 */
static void edma_rx_slot(struct edma_ring *ring, u16 cons, u16 *fill_prod)
{
	struct ppe_device *ppe_dev = ring->ppe_dev;
	struct edma_ring *fill = ring->fill;
	struct page *page, *new_page;
	struct edma_preheader *rxph;
	struct edma_rxdesc *desc;
	struct ppe_port *port;
	struct sk_buff *skb;
	bool more, first;
	int store_idx;
	int pkt_len;
	u32 status;

	desc = ring->desc;
	desc += cons;
	status = le32_to_cpu(desc->status);
	pkt_len = status & EDMA_RXDESC_PACKET_LEN_MASK;
	more = status & EDMA_RXDESC_MORE;
	first = !ring->frame && !ring->frame_drop;

	/*
	 * The slot only says where the buffer is. On this SoC a DMA address
	 * is the physical address.
	 */
	rxph = phys_to_virt(le32_to_cpu(desc->buffer_addr));
	page = virt_to_head_page(rxph);

	page_pool_dma_sync_for_cpu(fill->page_pool, page, 0,
				   min_t(u32, EDMA_PREHDR_SIZE + pkt_len,
					 ppe_dev->edma.rx_buffer_size));

	store_idx = edma_rx_page_take(fill, page, le32_to_cpu(rxph->opaque));
	if (unlikely(store_idx < 0)) {
		/*
		 * It may belong to a packet already, so it can neither be
		 * used nor given back
		 */
		ring->rx_bad_page++;
		edma_ring_fault_note(ppe_dev, EDMA_RING_FAULT_BAD_PAGE,
				     ring->id, cons, le32_to_cpu(rxph->opaque),
				     status);
		dev_warn_ratelimited(ppe_dev->dev,
				     "RX ring %u: page is not in the store\n",
				     ring->id);
		goto drop_frame;
	}

	new_page = page_pool_dev_alloc_pages(fill->page_pool);
	if (unlikely(!new_page)) {
		/*
		 * No page to replace this one with: the frame goes and the
		 * page goes back to the hardware as it is.
		 */
		ring->rx_nobuf++;
		if (ring->frame) {
			DEV_STATS_INC(ring->frame->dev, rx_dropped);
		} else if (first) {
			port = edma_rx_port(ppe_dev, page);
			if (port)
				DEV_STATS_INC(port->netdev, rx_dropped);
		}

		edma_rx_fill_slot(fill, page, *fill_prod, store_idx);
		*fill_prod = (*fill_prod + 1) & (fill->count - 1);
		goto drop_frame;
	}

	edma_rx_fill_slot(fill, new_page, *fill_prod, store_idx);
	*fill_prod = (*fill_prod + 1) & (fill->count - 1);

	/* The rest of a frame that is being dropped */
	if (unlikely(ring->frame_drop)) {
		page_pool_put_full_page(fill->page_pool, page, true);
		ring->frame_drop = more;
		return;
	}

	if (first) {
		port = edma_rx_port(ppe_dev, page);
		if (unlikely(!port)) {
			/*
			 * Not from a port of this board, or from one that is
			 * not open: there is no netdev to count it on, so it
			 * is counted on the ring
			 */
			page_pool_put_full_page(fill->page_pool, page, true);
			ring->rx_frame_err++;
			ring->frame_drop = more;
			return;
		}

		skb = napi_build_skb(page_address(page), page_size(page));
		if (unlikely(!skb)) {
			page_pool_put_full_page(fill->page_pool, page, true);
			DEV_STATS_INC(port->netdev, rx_dropped);
			ring->frame_drop = more;
			return;
		}

		skb_mark_for_recycle(skb);
		skb_reserve(skb, NET_SKB_PAD + EDMA_PREHDR_SIZE);
		skb_put(skb, pkt_len);
		skb->dev = port->netdev;
		ring->frame = skb;
	} else {
		skb = ring->frame;
		if (unlikely(skb_shinfo(skb)->nr_frags >= MAX_SKB_FRAGS)) {
			page_pool_put_full_page(fill->page_pool, page, true);
			ring->rx_frame_err++;
			DEV_STATS_INC(skb->dev, rx_dropped);
			goto drop_frame;
		}

		skb_add_rx_frag(skb, skb_shinfo(skb)->nr_frags, page,
				NET_SKB_PAD + EDMA_PREHDR_SIZE, pkt_len,
				page_size(page));
	}

	if (more)
		return;

	skb = ring->frame;
	ring->frame = NULL;
	skb->protocol = eth_type_trans(skb, skb->dev);
	ring->rx_packets++;
	napi_gro_receive(&ring->napi, skb);

	return;

drop_frame:
	if (ring->frame) {
		dev_kfree_skb_any(ring->frame);
		ring->frame = NULL;
	}
	ring->frame_drop = more;
}

/*
 * Hand the frames the hardware put into an RX ring to the netdev of the port
 * each one came in on. At most @budget slots are looked at.
 *
 * For every buffer taken out of the RX ring one goes back into the fill
 * ring, so the fill ring never holds fewer buffers than it was given: a fill
 * ring that runs empty stops every RX ring as soon as a frame is due for it.
 * The buffer that goes back is a new page, or, when there is none to be had,
 * the page that was just taken out, whose frame is then dropped.
 *
 * A frame longer than a buffer arrives in several slots: all but the last
 * have EDMA_RXDESC_MORE set. The payload offset given to the ring holds for
 * every buffer, so each one has the room of a pre-header in front of its
 * frame data, though only the first one's is a pre-header. The pages are
 * strung together as one packet.
 */
static int edma_rx_clean(struct edma_ring *ring, int budget)
{
	struct regmap *regmap = ring->ppe_dev->regmap;
	struct edma_ring *fill = ring->fill;
	u16 prod, cons, fill_prod;
	int done = 0;
	u32 val;

	regmap_read(regmap, EDMA_BASE_OFFSET +
		    EDMA_REG_RXDESC_PROD_IDX(ring->id), &val);
	prod = val & EDMA_RXDESC_PROD_IDX_MASK;

	regmap_read(regmap, EDMA_BASE_OFFSET +
		    EDMA_REG_RXDESC_CONS_IDX(ring->id), &val);
	cons = val & EDMA_RXDESC_CONS_IDX_MASK;

	regmap_read(regmap, EDMA_BASE_OFFSET +
		    EDMA_REG_RXFILL_PROD_IDX(fill->id), &val);
	fill_prod = val & EDMA_RXFILL_PROD_IDX_MASK & (fill->count - 1);

	while (cons != prod && done < budget) {
		edma_rx_slot(ring, cons, &fill_prod);

		if (++cons == ring->count)
			cons = 0;

		done++;
	}

	if (done) {
		/*
		 * The new buffers go to the hardware first, then it is told
		 * that the slots up to cons have been taken over.
		 */
		wmb();
		regmap_write(regmap, EDMA_BASE_OFFSET +
			     EDMA_REG_RXFILL_PROD_IDX(fill->id),
			     fill_prod & EDMA_RXFILL_PROD_IDX_MASK);
		regmap_write(regmap, EDMA_BASE_OFFSET +
			     EDMA_REG_RXDESC_CONS_IDX(ring->id), cons);
	}

	return done;
}

int edma_rx_poll(struct napi_struct *napi, int budget)
{
	struct edma_ring *ring = container_of(napi, struct edma_ring, napi);
	struct regmap *regmap = ring->ppe_dev->regmap;
	u32 rxdesc_stat, rxfill_stat, prod, cons;
	struct edma_ring *fill = ring->fill;
	int done;

	done = edma_rx_clean(ring, budget);
	if (done >= budget)
		return budget;

	regmap_read(regmap,
		    EDMA_BASE_OFFSET + EDMA_REG_RXDESC_INT_STAT(ring->id),
		    &rxdesc_stat);
	regmap_read(regmap,
		    EDMA_BASE_OFFSET + EDMA_REG_RXFILL_INT_STAT(fill->id),
		    &rxfill_stat);
	if (rxdesc_stat || rxfill_stat)
		return budget;

	/*
	 * A fill ring without a single buffer stops every RX ring as soon as
	 * a frame is due for it, and only buffers get it going again. Its
	 * interrupt cannot be relied on, so keep polling until there are
	 * some.
	 */
	regmap_read(regmap, EDMA_BASE_OFFSET +
		    EDMA_REG_RXFILL_PROD_IDX(fill->id), &prod);
	regmap_read(regmap, EDMA_BASE_OFFSET +
		    EDMA_REG_RXFILL_CONS_IDX(fill->id), &cons);
	if ((prod & (fill->count - 1)) == (cons & (fill->count - 1))) {
		/*
		 * Counted and reported once for each time the ring runs
		 * empty, not for each poll that finds it still empty
		 */
		if (!fill->fill_empty) {
			fill->fill_empty = true;
			ring->rx_fill_empty++;
			edma_fill_empty_note(ring->ppe_dev, fill, true);
		}
		dev_warn_ratelimited(ring->ppe_dev->dev,
				     "RX fill ring %u is empty\n", fill->id);
		edma_rx_fill(fill);
		return budget;
	}
	if (fill->fill_empty) {
		fill->fill_empty = false;
		edma_fill_empty_note(ring->ppe_dev, fill, false);
	}

	if (napi_complete_done(napi, done))
		edma_rx_irq_set(ring, true);

	return done;
}
