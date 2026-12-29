// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2023-2024, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/dim.h>
#include <linux/ethtool.h>
#include <linux/hash.h>
#include <linux/if_bridge.h>
#include <linux/if_pppox.h>
#include <linux/if_vlan.h>
#include <linux/interrupt.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_net.h>
#include <linux/of_platform.h>
#include <linux/ppp_defs.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>
#include <linux/reset.h>
#include <net/dsa.h>
#include <net/dst_metadata.h>
#include <net/gso.h>
#include <net/inet6_hashtables.h>
#include <net/inet_hashtables.h>
#include <net/ip6_checksum.h>
#include <net/netdev_queues.h>

#include "qca_edma.h"

static void edma_irq_disable_all(struct edma_priv *priv)
{
	const struct edma_soc_data *soc = priv->soc;
	int i;

	/* One TX interrupt block per completion ring, not per descriptor ring */
	for (i = 0; i <= soc->txcmpl_ring; i++)
		regmap_write(priv->regmap,
			     EDMA_REG_TX_INT_MASK(soc->tx_int_base, i),
			     0);

	for (i = 0; i <= soc->rxfill_ring; i++)
		regmap_write(priv->regmap, EDMA_REG_RXFILL_INT_MASK(i), 0);

	for (i = 0; i <= soc->rxdesc_ring; i++) {
		regmap_write(priv->regmap, EDMA_REG_RXDESC_INT_MASK(i), 0);
		regmap_write(priv->regmap, EDMA_REG_RX_INT_CTRL(i), 0);
	}
}

static void edma_tx_irq_mask(struct edma_queue *q)
{
	struct edma_priv *priv = q->priv;
	const struct edma_soc_data *soc = priv->soc;

	regmap_write(priv->regmap,
		     EDMA_REG_TX_INT_MASK(soc->tx_int_base, q->txcmpl),
		     0);
}

static void edma_tx_irq_unmask(struct edma_queue *q)
{
	struct edma_priv *priv = q->priv;
	const struct edma_soc_data *soc = priv->soc;

	regmap_write(priv->regmap,
		     EDMA_REG_TX_INT_MASK(soc->tx_int_base, q->txcmpl),
		     EDMA_TX_INT_MASK);
}

static void edma_rx_irq_mask(struct edma_queue *q)
{
	struct edma_priv *priv = q->priv;

	regmap_write(priv->regmap,
		     EDMA_REG_RXFILL_INT_MASK(q->rxfill), 0);
	regmap_write(priv->regmap,
		     EDMA_REG_RXDESC_INT_MASK(q->rxdesc), 0);
}

static void edma_rx_irq_unmask(struct edma_queue *q)
{
	struct edma_priv *priv = q->priv;

	regmap_write(priv->regmap,
		     EDMA_REG_RXFILL_INT_MASK(q->rxfill),
		     EDMA_RXFILL_INT_MASK);
	regmap_write(priv->regmap,
		     EDMA_REG_RXDESC_INT_MASK(q->rxdesc),
		     EDMA_RXDESC_INT_MASK_PKT_INT);
}

static irqreturn_t edma_tx_irq_handle(int irq, void *ctx)
{
	struct edma_queue *q = ctx;
	struct edma_priv *priv = q->priv;
	const struct edma_soc_data *soc = priv->soc;
	u32 val;

	regmap_read(priv->regmap,
		    EDMA_REG_TX_INT_STAT(soc->tx_int_base,
					 q->txcmpl), &val);
	if (!val)
		return IRQ_NONE;

	edma_tx_irq_mask(q);
	edma_rx_irq_mask(q);

	if (likely(napi_schedule_prep(&q->napi)))
		__napi_schedule(&q->napi);

	return IRQ_HANDLED;
}

static irqreturn_t edma_rx_irq_handle(int irq, void *ctx)
{
	struct edma_queue *q = ctx;
	struct edma_priv *priv = q->priv;
	u32 val, status = 0;

	regmap_read(priv->regmap,
		    EDMA_REG_RXDESC_INT_STAT(q->rxdesc),
		    &val);
	status |= val;
	regmap_read(priv->regmap,
		    EDMA_REG_RXFILL_INT_STAT(q->rxfill),
		    &val);
	status |= val;

	if (!status)
		return IRQ_NONE;

	edma_tx_irq_mask(q);
	edma_rx_irq_mask(q);

	if (likely(napi_schedule_prep(&q->napi)))
		__napi_schedule(&q->napi);

	return IRQ_HANDLED;
}

static irqreturn_t edma_misc_irq_handle(int irq, void *ctx)
{
	struct edma_priv *priv = ctx;
	u32 val;

	regmap_read(priv->regmap, EDMA_REG_MISC_INT_STAT, &val);
	if (!val)
		return IRQ_NONE;

	/* Nothing here clears the status, so a condition that persists would
	 * raise the interrupt again at once. Report it and mask it.
	 */
	regmap_write(priv->regmap, EDMA_REG_MISC_INT_MASK, 0);
	priv->misc_error++;
	dev_warn(&priv->pdev->dev, "misc error %#x, masked\n", val);

	return IRQ_HANDLED;
}

/* A ring the CPU only reads, the receive descriptors and the transmit
 * completions, is cached memory: the engine writes it, and edma_ring_sync_cpu()
 * discards what the CPU holds of the entries the engine has just produced, so
 * that the loads that follow fill one line per EDMA_DESCS_PER_LINE entries
 * instead of reading each entry from memory uncached. The CPU never stores to
 * such a ring, so no line of it is ever dirty and an eviction cannot write a
 * stale line over an entry the engine wrote. Memory from
 * dma_alloc_noncoherent() belongs to the CPU, which just zeroed it into the
 * cache: the sync for the device cleans those lines before the engine's rings
 * are enabled. The rings the CPU writes, the transmit and fill descriptors,
 * stay coherent (uncached) memory.
 */
static int edma_ring_alloc(struct edma_priv *priv, struct edma_ring *ring, int count,
			   int desc_size, bool cached)
{
	struct device *dev = &priv->pdev->dev;
	size_t size = count * desc_size;

	ring->count = count;
	ring->cached = cached;
	if (cached) {
		ring->desc = dma_alloc_noncoherent(dev, size, &ring->dma,
						   DMA_FROM_DEVICE, GFP_KERNEL);
		if (ring->desc)
			dma_sync_single_for_device(dev, ring->dma, size,
						   DMA_FROM_DEVICE);
	} else {
		ring->desc = dma_alloc_coherent(dev, size, &ring->dma,
						GFP_KERNEL);
	}
	if (!ring->desc)
		return -ENOMEM;

	return 0;
}

static void edma_ring_free(struct edma_priv *priv, struct edma_ring *ring,
			   int desc_size)
{
	size_t size = ring->count * desc_size;

	if (!ring->desc)
		return;

	if (ring->cached)
		dma_free_noncoherent(&priv->pdev->dev, size, ring->desc,
				     ring->dma, DMA_FROM_DEVICE);
	else
		dma_free_coherent(&priv->pdev->dev, size, ring->desc,
				  ring->dma);
	ring->desc = NULL;
}

static int edma_tx_ring_alloc(struct edma_priv *priv, struct edma_ring *ring,
			      int count, int desc_size)
{
	int ret;

	ret = edma_ring_alloc(priv, ring, count, desc_size, false);
	if (ret)
		return ret;

	ring->skb_store = kcalloc(count, sizeof(struct sk_buff *), GFP_KERNEL);
	ring->tx_map = kcalloc(count, sizeof(*ring->tx_map), GFP_KERNEL);
	if (!ring->skb_store || !ring->tx_map) {
		kfree(ring->skb_store);
		kfree(ring->tx_map);
		ring->skb_store = NULL;
		ring->tx_map = NULL;
		edma_ring_free(priv, ring, desc_size);
		return -ENOMEM;
	}

	return 0;
}

static int edma_rx_ring_alloc(struct edma_priv *priv, struct edma_ring *ring,
			      int count, int desc_size)
{
	int ret;

	ret = edma_ring_alloc(priv, ring, count, desc_size, false);
	if (ret)
		return ret;

	ring->rx_store = kcalloc(count, sizeof(*ring->rx_store), GFP_KERNEL);
	if (!ring->rx_store) {
		edma_ring_free(priv, ring, desc_size);
		return -ENOMEM;
	}

	return 0;
}

/* Takes from the engine the lines holding the @n entries of @ring from
 * @first on, which the producer index just showed it has written. The
 * range is whole lines, the first and last of which may hold entries the
 * engine writes meanwhile or has not yet; that is harmless, since nothing
 * reads those before the next sync discards them again.
 */
static void edma_ring_sync_cpu(struct edma_priv *priv, struct edma_ring *ring,
			       u32 first, u32 n)
{
	size_t start, end;

	BUILD_BUG_ON(sizeof(struct edma_rxdesc) != EDMA_DESC_SIZE ||
		     sizeof(struct edma_txcmpl) != EDMA_DESC_SIZE);

	if (!ring->cached || !n)
		return;

	if (first + n > ring->count) {
		edma_ring_sync_cpu(priv, ring, first, ring->count - first);
		edma_ring_sync_cpu(priv, ring, 0, first + n - ring->count);
		return;
	}

	start = ALIGN_DOWN(first * EDMA_DESC_SIZE, L1_CACHE_BYTES);
	end = ALIGN((first + n) * EDMA_DESC_SIZE, L1_CACHE_BYTES);
	dma_sync_single_for_cpu(&priv->pdev->dev, ring->dma + start,
				end - start, DMA_FROM_DEVICE);
}

static u32 edma_tx_release(struct edma_queue *q, u32 idx, struct sk_buff *skb,
			   int napi_budget);

static void edma_tx_ring_free(struct edma_queue *q, struct edma_ring *ring,
			      int desc_size)
{
	struct edma_priv *priv = q->priv;
	int i;

	if (ring->skb_store) {
		for (i = 0; i < ring->count; i++) {
			struct edma_txdesc *txdesc = EDMA_TXDESC_DESC(ring, i);
			struct sk_buff *skb = ring->skb_store[i];

			if (skb && (txdesc->word1 & EDMA_TXDESC_PREHEADER))
				edma_tx_release(q, i, skb, 0);
		}
		kfree(ring->skb_store);
		ring->skb_store = NULL;
	}
	kfree(ring->tx_map);
	ring->tx_map = NULL;

	edma_ring_free(priv, ring, desc_size);
}

/* The ring index registers are accessed per frame and per poll, which the
 * register map's checks would cost more than the access itself.
 */
/* Both words of a descriptor, the address and the status, are read in one
 * access. The caller has synced the descriptor's line from the engine.
 */
static u64 edma_desc_read(const void *desc)
{
	return le64_to_cpu(READ_ONCE(*(const __le64 *)desc));
}

static u32 edma_idx_read(struct edma_priv *priv, u32 reg)
{
	return readl(priv->base + reg);
}

static void edma_idx_write(struct edma_priv *priv, u32 reg, u32 val)
{
	writel(val, priv->base + reg);
}

/* Fills the ring with every buffer the ring has room for. The buffers the
 * engine holds are the ones the shadow array still has: a buffer comes back
 * only through a descriptor, which the engine writes after it read the fill
 * descriptor of that buffer, so a slot without a page is a fill descriptor
 * the engine is done with. The slot after the one filled is kept free, so
 * that a full ring is never the producer meeting the consumer, which is how
 * the engine tells an empty one. That bounds the ring by what the driver
 * itself accounts for, without reading the engine's consumer index.
 */
static int edma_rx_fill(struct edma_queue *q)
{
	struct edma_ring *rxfill_ring = &q->rxfill_ring;
	struct edma_priv *priv = q->priv;
	struct edma_rxfill_desc *rxfill_desc;
	u16 prod, next;
	struct page *page;
	u16 filled = 0;
	dma_addr_t dma;
	unsigned int off, size;

	prod = q->rxfill_prod;

	while (1) {
		next = prod + 1;
		if (next == rxfill_ring->count)
			next = 0;

		if (rxfill_ring->rx_store[next].page)
			break;
		/* The page may still be prefetched inside EDMA. */
		if (unlikely(rxfill_ring->rx_store[prod].page))
			break;

		size = priv->rx_truesize;
		page = page_pool_dev_alloc(q->page_pool, &off, &size);
		if (unlikely(!page))
			break;

		rxfill_desc = EDMA_RXFILL_DESC(rxfill_ring, prod);

		dma = page_pool_get_dma_addr(page) + off;
		rxfill_ring->rx_store[prod].page = page;
		rxfill_ring->rx_store[prod].dma = dma;
		rxfill_ring->rx_store[prod].off = off;
		rxfill_desc->buffer_addr = cpu_to_le32(dma + NET_SKB_PAD);
		rxfill_desc->word1 = cpu_to_le32(priv->rx_buffer_size &
						 EDMA_RXFILL_BUF_SIZE_MASK);

		filled++;
		prod = next;
	}

	if (filled) {
		q->rxfill_prod = prod;
		edma_idx_write(priv, EDMA_REG_RXFILL_PROD_IDX(q->rxfill),
			       prod & EDMA_RXFILL_PROD_IDX_MASK);
	}

	return filled;
}

/* The buffer the descriptor at @addr hands back. The engine returns the
 * buffers of a fill ring in the order they were filled, so it is the one at
 * the next slot, which the address names; the page is not read to find out.
 * A buffer that comes back out of order is looked for in the whole ring, so
 * that the order is only ever a matter of speed, and the next frame is
 * expected after it.
 */
static struct edma_rx_buf *edma_rx_buf_find(struct edma_queue *q, u32 addr)
{
	struct edma_ring *ring = &q->rxfill_ring;
	int i;

	for (i = 0; i < ring->count; i++) {
		struct edma_rx_buf *buf = &ring->rx_store[i];

		if (!buf->page || lower_32_bits(buf->dma + NET_SKB_PAD) != addr)
			continue;

		q->stats.rx_fifo_miss++;
		q->rx_slot = (i + 1) & (ring->count - 1);
		return buf;
	}

	return NULL;
}

/* Descriptors the transmit ring has left, taken from the hardware rather than
 * from a cached index: the stop and its recheck have to see what the engine
 * has consumed by now, not what it had consumed when the frame arrived.
 */
static u16 edma_txdesc_free(struct edma_queue *q)
{
	u16 prod = READ_ONCE(q->tx_prod);
	u32 cons;

	cons = edma_idx_read(q->priv, EDMA_REG_TXDESC_CONS_IDX(q->txdesc));

	return ((cons & EDMA_TXDESC_CONS_IDX_MASK) - prod - 1) &
	       (q->txdesc_ring.count - 1);
}

/* Hands the engine every descriptor placed since the last kick. */
static void edma_tx_kick(struct edma_queue *q)
{
	edma_idx_write(q->priv, EDMA_REG_TXDESC_PROD_IDX(q->txdesc),
		       q->tx_prod & EDMA_TXDESC_PROD_IDX_MASK);
	q->tx_kick = false;
}

/* Unmaps every descriptor the frame was written from and releases the slots
 * that named them, returning the bytes the frame carried. A slot goes back
 * only once its descriptor has been read, so that a transmit taking the slot
 * cannot place a frame over what this walk has yet to reach. The address and
 * length come from the cached copy edma_ring_xmit() wrote beside each
 * descriptor, as the descriptor ring is not cached and every read of it waits
 * for memory.
 */
static u32 edma_tx_release(struct edma_queue *q, u32 idx, struct sk_buff *skb,
			   int napi_budget)
{
	struct edma_ring *ring = &q->txdesc_ring;
	struct edma_priv *priv = q->priv;
	struct device *dev = &priv->pdev->dev;
	u32 bytes, len, dma;

	len = skb_headlen(skb);
	dma = ring->tx_map[idx].dma;

	dma_unmap_single(dev, dma, len, DMA_TO_DEVICE);
	bytes = len - EDMA_TX_PREHDR_SIZE;
	/* Orders the reads above before edma_ring_xmit() can take the slot. */
	smp_store_release(&ring->skb_store[idx], NULL);

	idx = (idx + 1) & (ring->count - 1);
	while (READ_ONCE(ring->skb_store[idx]) == skb) {
		dma = ring->tx_map[idx].dma;
		len = ring->tx_map[idx].len;

		dma_unmap_page(dev, dma, len, DMA_TO_DEVICE);
		bytes += len;
		/* As for the head: the reads first, then the slot. */
		smp_store_release(&ring->skb_store[idx], NULL);
		idx = (idx + 1) & (ring->count - 1);
	}

	napi_consume_skb(skb, napi_budget);

	return bytes;
}

static void edma_src_drain(struct edma_queue *q);

/* Starts the loads the release of the completions after @cons takes: the
 * next line of the completion ring below @prod (one past what the poll
 * synced is discarded by the next poll's sync before it is read), and the
 * sk_buff the completion two ahead names, which the release reads
 * and frees and which is cold, the frame having been sent long before. The
 * opaque of a completion that is not the first of its frame is whatever the
 * field held: it is only bounded, and costs at most a wasted prefetch, as
 * nothing is read through it.
 */
static void edma_tx_cmpl_prefetch(struct edma_queue *q, u16 cons, u16 prod)
{
	struct edma_ring *ring = &q->txcmpl_ring;
	u16 mask = ring->count - 1, avail = (prod - cons) & mask;
	struct sk_buff *skb;
	u32 idx;

	if (avail > EDMA_DESCS_PER_LINE)
		prefetch(EDMA_TXCMPL_DESC(ring, (cons + EDMA_DESCS_PER_LINE) &
					  mask));
	if (avail <= 2)
		return;

	idx = lower_32_bits(edma_desc_read(EDMA_TXCMPL_DESC(ring,
							    (cons + 2) & mask)));
	if (idx >= q->txdesc_ring.count)
		return;

	skb = READ_ONCE(q->txdesc_ring.skb_store[idx]);
	if (skb) {
		prefetchw(skb);
		prefetchw((u8 *)skb + L1_CACHE_BYTES);
		prefetchw((u8 *)skb + 2 * L1_CACHE_BYTES);
		prefetchw((u8 *)skb + 3 * L1_CACHE_BYTES);
	}
}

/* Whether the queue takes a frame of the switch's own: running, and no
 * source-port frame waiting for room, which would go first.
 */
static bool edma_tx_room(struct edma_queue *q)
{
	struct netdev_queue *txq = netdev_get_tx_queue(q->priv->netdev, q->idx);

	return !netif_xmit_stopped(txq) &&
	       skb_queue_empty_lockless(&q->src_backlog);
}

/* The switch's ops, once its pointer is there to call them with: a poll may
 * run on another CPU while the switch binds, and the ops are published after
 * the pointer.
 */
static const struct qca_edma_switch_ops *edma_sw_ops(struct edma_priv *priv)
{
	/* pairs with the release in qca_edma_switch_register() */
	return smp_load_acquire(&priv->sw_ops);
}

/* A qdisc of the switch that stopped because this queue refused a frame
 * goes on once the queue has room. The barrier orders the room just made,
 * by a completion's wake or drain, before the switch looks at who waits; the
 * switch orders its stop before its own look at the room the same way.
 */
static void edma_tx_ready(struct edma_queue *q)
{
	struct edma_priv *priv = q->priv;
	const struct qca_edma_switch_ops *ops = edma_sw_ops(priv);

	if (!ops || !ops->tx_wake)
		return;

	/* pairs with the smp_mb() in ppe_shaper_wait() */
	smp_mb();
	if (edma_tx_room(q))
		ops->tx_wake(READ_ONCE(priv->sw_ds), q->idx);
}

/* @napi_budget is the NAPI budget the poll was given, or zero when the caller
 * is not a poll: the skb cache napi_consume_skb() recycles into is per-CPU and
 * is only safe to touch from softirq context.
 */
static u32 edma_clean_tx(struct edma_queue *q, int budget, int napi_budget)
{
	struct edma_ring *txcmpl_ring = &q->txcmpl_ring;
	struct edma_priv *priv = q->priv;
	const struct edma_soc_data *soc = priv->soc;
	struct platform_device *pdev = priv->pdev;
	u32 cleaned = 0, pkts = 0, bytes = 0;
	bool pf = txcmpl_ring->cached;
	struct sk_buff *skb;
	u16 prod, cons;

	prod = edma_idx_read(priv, EDMA_REG_TXCMPL_PROD_IDX(soc->txcmpl_base,
							    q->txcmpl)) &
	       EDMA_TXCMPL_PROD_IDX_MASK;
	cons = q->txcmpl_cons;
	edma_ring_sync_cpu(priv, txcmpl_ring, cons,
			   min_t(u32, (prod - cons) & (txcmpl_ring->count - 1),
				 budget));

	while (cons != prod && cleaned < budget) {
		u64 desc = edma_desc_read(EDMA_TXCMPL_DESC(txcmpl_ring, cons));
		u32 status = upper_32_bits(desc);

		if (pf)
			edma_tx_cmpl_prefetch(q, cons, prod);

		if (unlikely(status & EDMA_TXCMPL_ERROR)) {
			dev_warn_ratelimited(&pdev->dev, "tx error %#x\n",
					     status);
			q->stats.tx_desc_error++;
			DEV_STATS_INC(priv->netdev, tx_errors);
		}

		/* The engine writes the opaque only into the completion of
		 * the descriptor that carried the preheader, so a run is named
		 * once, by its first completion, and released on the one that
		 * clears the more bit. A later completion of the run would hand
		 * back whatever its field held and name a frame the engine
		 * still owns.
		 */
		if (!q->txcmpl_run) {
			q->txcmpl_run = true;
			q->txcmpl_idx = lower_32_bits(desc);
			if (q->txcmpl_idx < q->txdesc_ring.count)
				q->txcmpl_skb =
					q->txdesc_ring.skb_store[q->txcmpl_idx];
		}

		if (!(status & EDMA_TXCMPL_MORE)) {
			skb = q->txcmpl_skb;
			q->txcmpl_skb = NULL;
			q->txcmpl_run = false;

			if (unlikely(!skb)) {
				dev_warn(&pdev->dev,
					 "invalid skb: cons:%u prod:%u status %x\n",
					 cons, prod, status);
				q->stats.tx_unnamed_frame++;
			} else {
				bytes += edma_tx_release(q, q->txcmpl_idx, skb,
							 napi_budget);
				pkts++;
			}
		}

		if (++cons == txcmpl_ring->count)
			cons = 0;

		cleaned++;
	}

	if (cleaned == 0)
		return 0;

	q->tx_pkts += pkts;
	q->tx_bytes += bytes;

	/* A drain runs with the queue deliberately stopped and the rings about
	 * to be freed, so only a poll may wake it.
	 */
	__netif_txq_completed_wake(netdev_get_tx_queue(priv->netdev, q->idx),
				   pkts, bytes, edma_txdesc_free(q),
				   EDMA_TX_RING_THRESH, !napi_budget);

	q->txcmpl_cons = cons;
	edma_idx_write(priv, EDMA_REG_TXCMPL_CONS_IDX(soc->txcmpl_base,
						      q->txcmpl), cons);

	/* The wake above does not order the check below after it: a frame
	 * parked while the queue was still stopped is queued under the lock,
	 * and either sees the queue running again and sends itself, or is
	 * seen here.
	 */
	smp_mb();
	if (napi_budget && !skb_queue_empty(&q->src_backlog))
		edma_src_drain(q);
	if (napi_budget)
		edma_tx_ready(q);

	return cleaned;
}

/* The engine parsed the transport and found its checksum, and for IPv4 the
 * header's, good.
 */
static bool edma_rx_l4_ok(u32 status)
{
	u8 pid = (status >> EDMA_RXDESC_PID_SHIFT) & EDMA_RXDESC_PID_MASK;

	return (BIT(pid) & EDMA_RXDESC_PID_TCP_UDP) &&
	       (status & EDMA_RXDESC_L4_CSUM_OK) &&
	       ((pid & EDMA_RXDESC_PID_IPV6) ||
		(status & EDMA_RXDESC_L3_CSUM_OK));
}

/* The engine verifies the transport checksum of a TCP or UDP frame and
 * reports the result per descriptor. It reports a header checksum too, which
 * only IPv4 carries, and it names the packet type it parsed so that a verdict
 * on a frame it does not checksum is never taken for one it does.
 */
static void edma_rx_csum(struct net_device *netdev, struct sk_buff *skb,
			 const struct edma_rx_preheader *rxph, u32 status,
			 unsigned int l2_len)
{
	u32 pre4, sum, l3_off, l4_off, ip_len;
	unsigned char *l3;
	__sum16 hw;
	u8 pid;

	if (!(netdev->features & NETIF_F_RXCSUM))
		return;

	pid = (status >> EDMA_RXDESC_PID_SHIFT) & EDMA_RXDESC_PID_MASK;

	/* A transport the engine parses is answered with a verdict, which
	 * settles the frame without the stack reading it at all.
	 */
	if (BIT(pid) & EDMA_RXDESC_PID_TCP_UDP) {
		if (edma_rx_l4_ok(status))
			skb->ip_summed = CHECKSUM_UNNECESSARY;
		return;
	}

	/* Every other transport over IP is summed rather than judged, and the
	 * engine reports the complement of that sum in packet order, writing a
	 * sum of zero as its other representation. Carrying it up spares the
	 * stack the walk over the payload; only the headers ahead of the
	 * transport are left to add.
	 */
	if (pid == EDMA_RXDESC_PID_NON_IP)
		return;

	pre4 = le32_to_cpu(rxph->rx_pre4);
	l3_off = (pre4 >> EDMA_RXPH_L3_OFFSET_SHIFT) & EDMA_RXPH_L3_OFFSET_MASK;
	l4_off = (pre4 >> EDMA_RXPH_L4_OFFSET_SHIFT) & EDMA_RXPH_L4_OFFSET_MASK;
	if (l3_off < l2_len || l4_off <= l3_off ||
	    l4_off > skb_headlen(skb) + l2_len)
		return;

	/* The engine's sum stops at the end of the IP packet, while the stack
	 * subtracts any padding it trims from skb->csum, so a padded frame is
	 * left to software.
	 */
	l3 = skb->data + l3_off - l2_len;
	if (pid & EDMA_RXDESC_PID_IPV6)
		ip_len = sizeof(struct ipv6hdr) +
			 ntohs(((struct ipv6hdr *)l3)->payload_len);
	else
		ip_len = ntohs(((struct iphdr *)l3)->tot_len);
	if (skb->len + l2_len > l3_off + ip_len)
		return;

	sum = (le32_to_cpu(rxph->rx_pre6) >> EDMA_RXPH_CSUM_SHIFT) &
	      EDMA_RXPH_CSUM_MASK;
	hw = (__force __sum16)cpu_to_be16(sum);

	skb->csum = csum_partial(skb->data, l4_off - l2_len, csum_unfold(~hw));
	skb->ip_summed = CHECKSUM_COMPLETE;
}

/* The parser hashes the tuple it matched and says which tuple that was. The
 * same field takes other values that are not a tuple hash, so only the two
 * tuple verdicts are taken.
 *
 * The value arrives in the low bits of the word while the stack scales a hash
 * across the whole of it, so a hash left where the parser put it selects the
 * same receive queue for every flow. Spreading it over the word is one to one,
 * so the frames of a flow still land together.
 */
static void edma_rx_hash(struct net_device *netdev, struct sk_buff *skb,
			 const struct edma_rx_preheader *rxph)
{
	u32 pre2 = le32_to_cpu(rxph->rx_pre2);
	u8 flag;

	if (!(netdev->features & NETIF_F_RXHASH))
		return;

	flag = (pre2 >> EDMA_RXPH_HASH_FLAG_SHIFT) & EDMA_RXPH_HASH_FLAG_MASK;
	if (flag != EDMA_RXPH_HASH_5TUPLE && flag != EDMA_RXPH_HASH_3TUPLE)
		return;

	skb_set_hash(skb, hash_32(pre2 & EDMA_RXPH_HASH_MASK, 32),
		     flag == EDMA_RXPH_HASH_5TUPLE ? PKT_HASH_TYPE_L4 :
						     PKT_HASH_TYPE_L3);
}

/* A C-tag the ring removed is the frame's outer tag, unless an S-tag is in
 * front of it, and then it is back in the frame (edma_rx_inner_vlan()).
 */
static void edma_rx_vlan(struct sk_buff *skb,
			 const struct edma_rx_preheader *rxph)
{
	u16 tci = le32_to_cpu(rxph->rx_pre3) & EDMA_RXPH_CTAG_TCI;

	if (rxph->rx_pre2 & cpu_to_le32(EDMA_RXPH_CTAG_FLAG))
		__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021Q), tci);
}

/* The ring removes the first C-tag the parser takes, and behind an S-tag,
 * which stays in the frame, that is the inner tag. The stack takes an
 * accelerated tag for the outer one, so that tag goes back into the frame,
 * below the S-tag, before the frame goes to a flow's driver or to the stack.
 * The preheader is changed to match: no tag removed, and no L3 and L4
 * offsets, which count the frame without the tag. The tag takes the headroom
 * over rx_pre7, which nothing reads. False when the tag cannot go back.
 */
static bool edma_rx_inner_vlan(struct sk_buff *skb,
			       struct edma_rx_preheader *rxph)
{
	const __le32 both = cpu_to_le32(EDMA_RXPH_STAG_FLAG |
					EDMA_RXPH_CTAG_FLAG);
	u16 tci;

	if ((rxph->rx_pre2 & both) != both)
		return true;

	if (skb_headlen(skb) < VLAN_ETH_HLEN)
		return false;

	tci = le32_to_cpu(rxph->rx_pre3) & EDMA_RXPH_CTAG_TCI;
	rxph->rx_pre2 &= ~cpu_to_le32(EDMA_RXPH_CTAG_FLAG);
	rxph->rx_pre4 &= ~cpu_to_le32(EDMA_RXPH_L3_OFFSET_MASK <<
				      EDMA_RXPH_L3_OFFSET_SHIFT |
				      EDMA_RXPH_L4_OFFSET_MASK <<
				      EDMA_RXPH_L4_OFFSET_SHIFT);

	return !__vlan_insert_inner_tag(skb, htons(ETH_P_8021Q), tci,
					VLAN_ETH_HLEN);
}

/* The switch routed the frame to the CPU port on a flow it holds, with no
 * exception: its driver may own the egress and send it on unchanged.
 */
static bool edma_rx_is_flow(const struct edma_rx_preheader *rxph)
{
	return ((le32_to_cpu(rxph->rx_pre2) >> EDMA_RXPH_HASH_FLAG_SHIFT) &
		EDMA_RXPH_HASH_FLAG_MASK) == EDMA_RXPH_HASH_FLOW &&
	       le16_to_cpu(rxph->dst_info) == EDMA_PREHDR_DSTINFO_PORTID_IND << 8 &&
	       !FIELD_GET(EDMA_RXPH_CPU_CODE, le32_to_cpu(rxph->rx_pre4));
}

static u32 edma_rx_flow_id(const struct edma_rx_preheader *rxph)
{
	return le32_to_cpu(rxph->rx_pre2) & EDMA_RXPH_HASH_MASK;
}

/* The switch forwarded the frame to the CPU port by its address table, on no
 * flow and with no exception: a frame the stack receives on the switch port
 * it came in on, as the metadata dst of edma_rx_slow() names it.
 */
static bool edma_rx_is_fwd(const struct net_device *netdev,
			   const struct edma_rx_preheader *rxph)
{
	return netdev_uses_dsa(netdev) &&
	       !FIELD_GET(EDMA_RXPH_CPU_CODE, le32_to_cpu(rxph->rx_pre4));
}

static bool edma_rx_flow(struct net_device *netdev, struct sk_buff *skb,
			 u32 flow)
{
	struct edma_priv *priv = netdev_priv(netdev);
	const struct qca_edma_switch_ops *ops;

	ops = edma_sw_ops(priv);
	if (!ops || !ops->flow_xmit)
		return false;

	skb->dev = netdev;
	return ops->flow_xmit(READ_ONCE(priv->sw_ds), skb, flow);
}

/* The switch returned a frame that the CPU sent with a virtual source port:
 * an exception, such as a size limit or a flow entry that is gone. The
 * switch's driver knows whose port it was.
 */
static bool edma_rx_vp(struct net_device *netdev, struct sk_buff *skb,
		       u32 src_port)
{
	struct edma_priv *priv = netdev_priv(netdev);
	const struct qca_edma_switch_ops *ops;

	ops = edma_sw_ops(priv);
	if (!ops || !ops->vp_rx)
		return false;

	skb->dev = netdev;
	return ops->vp_rx(READ_ONCE(priv->sw_ds), skb, src_port);
}

/* A frame the switch trapped to the CPU is the bridge's to forward, so it
 * goes through the tagger, which leaves it unmarked: it gets the header the
 * QCA tagger reads its source port from, right behind the addresses, and
 * skb->data where the tagger expects it, past that header. The tagger pulls
 * the two bytes there out of a complete checksum, which covered none of
 * them, so a frame with one is left to software.
 */
static bool edma_rx_tag(struct sk_buff *skb, u32 src_port)
{
	__be16 *hdr;

	if (unlikely(skb_headroom(skb) < ETH_HLEN + QCA_HDR_LEN))
		return false;

	if (skb->ip_summed == CHECKSUM_COMPLETE)
		skb->ip_summed = CHECKSUM_NONE;

	__skb_push(skb, ETH_HLEN + QCA_HDR_LEN);
	memmove(skb->data, skb->data + QCA_HDR_LEN, 2 * ETH_ALEN);
	hdr = (__be16 *)(skb->data + 2 * ETH_ALEN);
	*hdr = htons(FIELD_PREP(QCA_HDR_RECV_VERSION, QCA_HDR_VERSION) |
		     FIELD_PREP(QCA_HDR_RECV_TYPE, QCA_HDR_RECV_TYPE_NORMAL) |
		     FIELD_PREP(QCA_HDR_RECV_SOURCE_PORT, src_port));
	skb_reset_mac_header(skb);
	__skb_pull(skb, ETH_HLEN);

	return true;
}

/* What a peek found: the descriptor, and the buffer of the slot it expected it
 * in, NULL when the descriptor does not name that buffer.
 */
struct edma_rx_peek {
	u32 addr;
	u32 status;
	u16 slot;
	struct edma_rx_buf *buf;
};

static u32 edma_rx_sync_len(struct edma_queue *q, u32 status)
{
	return min_t(u32, EDMA_RX_PREHDR_SIZE +
		     (status & EDMA_RXDESC_PACKET_LEN_MASK),
		     q->priv->rx_frame_len);
}

/* Reads a descriptor and, when it names the buffer of @slot, hands that
 * buffer's lines to the CPU: the preheader and the headers behind it are
 * prefetched, and so is the shared info the skb is built over, which the
 * caller does one frame ahead so that they arrive while the frame before is
 * processed. The buffer's shadow entry has its address, so nothing is read
 * from the page's own struct.
 */
static void edma_rx_peek(struct edma_queue *q, u16 idx, u16 slot,
			 struct edma_rx_peek *pk)
{
	struct edma_rx_buf *buf = &q->rxfill_ring.rx_store[slot];
	u64 desc = edma_desc_read(EDMA_RXDESC_DESC(&q->rxdesc_ring, idx));
	void *data;

	pk->addr = lower_32_bits(desc);
	pk->status = upper_32_bits(desc);
	pk->slot = slot;
	pk->buf = NULL;

	if (unlikely(!buf->page ||
		     lower_32_bits(buf->dma + NET_SKB_PAD) != pk->addr))
		return;

	pk->buf = buf;
	__page_pool_dma_sync_for_cpu(q->page_pool, buf->dma, 0,
				     edma_rx_sync_len(q, pk->status));
	data = page_address(buf->page) + buf->off;
	prefetch(data + NET_SKB_PAD);
	prefetch(data + NET_SKB_PAD + L1_CACHE_BYTES);
	prefetchw(data + q->priv->rx_truesize -
		  SKB_DATA_ALIGN(sizeof(struct skb_shared_info)));
}

#define EDMA_GRO_SEGS	8

static void edma_rx_netstats(struct net_device *netdev, u32 packets, u32 bytes)
{
	struct pcpu_sw_netstats *tstats = this_cpu_ptr(netdev->tstats);

	u64_stats_update_begin(&tstats->syncp);
	u64_stats_add(&tstats->rx_packets, packets);
	u64_stats_add(&tstats->rx_bytes, bytes);
	u64_stats_update_end(&tstats->syncp);
}

/* A frame that the normal receive path takes: one the switch returned from a
 * virtual port, or the rest. @segs frames of @bytes in all, which are more
 * than one for an aggregate whose flow's egress went away before it was
 * sent; its checksum is then the one the aggregate was given.
 */
static void edma_rx_slow(struct edma_queue *q, struct sk_buff *skb,
			 const struct edma_rx_preheader *rxph, u32 status,
			 u32 src_port, u32 segs, u32 bytes)
{
	struct edma_priv *priv = q->priv;
	struct net_device *netdev = priv->netdev;
	unsigned char *frame;

	/* Only the CPU and the switch's ports send frames the PPE
	 * can return, and a port above them is a virtual one.
	 */
	if (src_port >= EDMA_PORTS) {
		if (edma_rx_vp(netdev, skb, src_port)) {
			edma_rx_netstats(netdev, segs, bytes);
		} else {
			dev_kfree_skb_any(skb);
			q->stats.rx_vp_unclaimed++;
			DEV_STATS_INC(netdev, rx_dropped);
		}
		return;
	}

	edma_rx_vlan(skb, rxph);
	frame = skb->data;
	skb->protocol = eth_type_trans(skb, netdev);
	if (!skb_is_gso(skb))
		edma_rx_csum(netdev, skb, rxph, status, skb->data - frame);
	edma_rx_hash(netdev, skb, rxph);

	/* A forwarded frame names its port in a metadata dst, which
	 * DSA reads without a tagger; a trapped one carries a tag.
	 */
	if (src_port < EDMA_PORTS && netdev_uses_dsa(netdev)) {
		if (!FIELD_GET(EDMA_RXPH_CPU_CODE, le32_to_cpu(rxph->rx_pre4))) {
			skb_dst_set_noref(skb, &priv->port_md[src_port]->dst);
		} else if (unlikely(!edma_rx_tag(skb, src_port))) {
			dev_kfree_skb_any(skb);
			q->stats.rx_no_tag++;
			DEV_STATS_INC(netdev, rx_dropped);
			return;
		}
	}

	/* An aggregate takes the same way as a single frame, so it cannot
	 * pass the frames of its flow that GRO still holds for the poll.
	 */
	edma_rx_netstats(netdev, segs, bytes);
	napi_gro_receive(&q->napi, skb);
}

/* The link header of a flow frame the switch built for an uplink: one C-tag,
 * then a PPPoE session header carrying IPv4 or IPv6, whose length is the
 * frame's. Leaves @type the IP protocol and @off past the link header.
 */
static bool edma_gro_encap(u8 *d, unsigned int len, struct edma_tcp *t,
			   __be16 *type, unsigned int *off)
{
	struct pppoe_hdr *ph;
	__be16 ppp;

	if (*type == htons(ETH_P_8021Q)) {
		if (len < *off + VLAN_HLEN)
			return false;
		*type = ((struct vlan_hdr *)(d + *off))->h_vlan_encapsulated_proto;
		*off += VLAN_HLEN;
	}
	if (*type != htons(ETH_P_PPP_SES) || len < *off + PPPOE_SES_HLEN)
		return false;

	ph = (struct pppoe_hdr *)(d + *off);
	ppp = *(__be16 *)(ph + 1);
	if (ph->ver != 1 || ph->type != 1 || ph->code ||
	    *off + sizeof(*ph) + ntohs(ph->length) != len)
		return false;
	if (ppp == htons(PPP_IP))
		*type = htons(ETH_P_IP);
	else if (ppp == htons(PPP_IPV6))
		*type = htons(ETH_P_IPV6);
	else
		return false;

	t->ph = ph;
	*off += PPPOE_SES_HLEN;

	return true;
}

/* The headers of a TCP data segment of an IPv4 or IPv6 frame that carries
 * nothing the merge would lose: no IP options or extension headers, no
 * fragment, a length that is the frame's, flags of a plain acknowledgment,
 * and a TCP checksum the engine found good, which the merged frame is given
 * again. With @encap, a frame of a flow the switch routed may carry the
 * uplink's C-tag and PPPoE session (edma_gro_encap()); such a frame is merged
 * only into a frame list, whose segments keep the headers and checksums the
 * switch wrote, so the engine's verdict on its checksum is not needed.
 */
static bool edma_gro_parse(const struct net_device *netdev, u8 *d,
			   unsigned int len, u32 status, bool encap,
			   struct edma_tcp *t)
{
	unsigned int thoff, thlen, off = ETH_HLEN;
	struct tcphdr *th;
	__be16 type;

	if (len < ETH_HLEN + sizeof(struct iphdr) + sizeof(*th))
		return false;

	t->eth = (struct ethhdr *)d;
	t->ph = NULL;
	type = t->eth->h_proto;
	if (encap && type != htons(ETH_P_IP) && type != htons(ETH_P_IPV6) &&
	    !edma_gro_encap(d, len, t, &type, &off))
		return false;

	if (!t->ph && (!(netdev->features & NETIF_F_RXCSUM) ||
		       !edma_rx_l4_ok(status)))
		return false;

	if (type == htons(ETH_P_IP)) {
		struct iphdr *iph = (struct iphdr *)(d + off);

		if (len < off + sizeof(*iph) + sizeof(*th) ||
		    *(u8 *)iph != 0x45 || iph->protocol != IPPROTO_TCP ||
		    (iph->frag_off & htons(IP_MF | IP_OFFSET)) ||
		    off + ntohs(iph->tot_len) != len)
			return false;
		t->ip4 = iph;
		t->v6 = false;
		thoff = off + sizeof(*iph);
	} else if (type == htons(ETH_P_IPV6)) {
		struct ipv6hdr *ip6h = (struct ipv6hdr *)(d + off);

		if (len < off + sizeof(*ip6h) + sizeof(*th) ||
		    ip6h->version != 6 || ip6h->nexthdr != IPPROTO_TCP ||
		    off + sizeof(*ip6h) + ntohs(ip6h->payload_len) != len)
			return false;
		t->ip6 = ip6h;
		t->v6 = true;
		thoff = off + sizeof(*ip6h);
	} else {
		return false;
	}
	t->nhoff = off;

	th = (struct tcphdr *)(d + thoff);
	thlen = th->doff * 4;
	if (thlen < sizeof(*th) || thoff + thlen >= len)
		return false;

	/* Only an acknowledgment, that may push; a segment with any other
	 * flag, or an urgent pointer, ends a run.
	 */
	if (!th->ack || th->fin || th->syn || th->rst || th->urg ||
	    th->ece || th->cwr || th->urg_ptr)
		return false;

	t->th = th;
	t->hdr_len = thoff + thlen;
	t->payload = len - t->hdr_len;

	return true;
}

/* Whether segment @t follows the aggregate's last one as one segment of the
 * same stream would: the same flow, link and IP header but for the ID, the
 * same ports, acknowledgment, window and options, the next sequence
 * number, and an ID that goes up by one, or is the same where the egress can
 * keep it so. Sent again by the segmentation of the stack or the TCL, the
 * frames are then the ones that came in.
 */
static bool edma_gro_fits(const struct edma_gro *g, const struct edma_tcp *t,
			  u32 flow, bool *fixed)
{
	const struct edma_tcp *h = &g->t;
	unsigned int optlen;

	/* A frame list without a link header of its own, forwarded or routed
	 * into a download shaper, may reach edma_tx_fraglist() whole, which
	 * makes one TSO frame of it from its head's header: its segments carry
	 * the same flags, as the stack's own lists do (tcp_gro_receive()). One
	 * with the uplink's link header goes only to the switch driver's
	 * upload shaper, which cuts it with skb_segment_list()
	 * (ppe_shaper_features_check()); that keeps each segment's own TCP
	 * header, so its last segment may push.
	 */
	if (g->flist && !h->ph && t->th->psh)
		return false;

	if (flow != g->flow || t->v6 != h->v6 || t->hdr_len != h->hdr_len ||
	    t->nhoff != h->nhoff || !t->ph != !h->ph ||
	    t->payload > g->mss || ntohl(t->th->seq) != g->next_seq ||
	    g->head->len + t->payload > g->gso.max_size ||
	    memcmp(t->eth, h->eth, ETH_HLEN) ||
	    memcmp(&t->th->source, &h->th->source, sizeof(__be32)) ||
	    t->th->ack_seq != h->th->ack_seq || t->th->window != h->th->window)
		return false;

	optlen = t->hdr_len - ((u8 *)t->th - (u8 *)t->eth) - sizeof(*t->th);
	if (memcmp(t->th + 1, h->th + 1, optlen))
		return false;

	/* the same tag and session, the length aside, which is the frame's */
	if (t->ph &&
	    (memcmp(t->eth + 1, h->eth + 1, (u8 *)t->ph - (u8 *)(t->eth + 1)) ||
	     memcmp(t->ph, h->ph, offsetof(struct pppoe_hdr, length)) ||
	     *(__be16 *)(t->ph + 1) != *(__be16 *)(h->ph + 1)))
		return false;

	if (t->v6) {
		if (*(__be32 *)t->ip6 != *(__be32 *)h->ip6 ||
		    t->ip6->hop_limit != h->ip6->hop_limit ||
		    memcmp(&t->ip6->saddr, &h->ip6->saddr,
			   2 * sizeof(t->ip6->saddr)))
			return false;
		return true;
	}

	if (t->ip4->tos != h->ip4->tos || t->ip4->ttl != h->ip4->ttl ||
	    t->ip4->frag_off != h->ip4->frag_off ||
	    memcmp(&t->ip4->saddr, &h->ip4->saddr, 2 * sizeof(__be32)))
		return false;

	if (g->segs > 1)
		*fixed = g->fixedid;
	else
		*fixed = ntohs(t->ip4->id) == g->last_id;
	if (*fixed)
		return (t->ip4->frag_off & htons(IP_DF)) &&
		       (g->gso.features & NETIF_F_TSO_MANGLEID);

	return ntohs(t->ip4->id) == (u16)(g->last_id + 1);
}

/* Gives the aggregate what the TCP GRO of the stack gives its own: the
 * length of the IP packet it has become, the pseudo-header sum its checksum
 * is finished from by whoever segments it, and the size and number of the
 * segments.
 */
static void edma_gro_complete(struct edma_gro *g)
{
	struct sk_buff *skb = g->head;
	struct edma_tcp *t = &g->t;
	unsigned int thoff = (u8 *)t->th - skb->data;
	unsigned int l4len = skb->len - thoff;
	struct skb_shared_info *shinfo = skb_shinfo(skb);

	/* A frame list keeps the checksum of each segment, verified by the
	 * engine, as GRO's does: only the IP length of the head changes.
	 */
	if (g->flist) {
		if (t->v6) {
			t->ip6->payload_len = htons(skb->len - t->nhoff -
						    sizeof(*t->ip6));
			shinfo->gso_type = SKB_GSO_TCPV6 | SKB_GSO_FRAGLIST;
		} else {
			__be16 len = htons(skb->len - t->nhoff);

			csum_replace2(&t->ip4->check, t->ip4->tot_len, len);
			t->ip4->tot_len = len;
			shinfo->gso_type = SKB_GSO_TCPV4 | SKB_GSO_FRAGLIST;
		}
		/* The session's length is the aggregate's until it is cut;
		 * each segment's is set again where it is sent.
		 */
		if (t->ph)
			t->ph->length = htons(skb->len - ((u8 *)(t->ph + 1) -
							  skb->data));
		skb_set_network_header(skb, t->nhoff);
		skb_set_transport_header(skb, thoff);
		/* the engine did not vouch for an encapsulated frame's sum */
		skb->ip_summed = t->ph ? CHECKSUM_NONE : CHECKSUM_UNNECESSARY;
		skb->csum_level = 0;
		shinfo->gso_size = g->mss;
		shinfo->gso_segs = g->segs;
		return;
	}

	if (t->v6) {
		t->ip6->payload_len = htons(skb->len - t->nhoff -
					    sizeof(*t->ip6));
		t->th->check = ~csum_ipv6_magic(&t->ip6->saddr, &t->ip6->daddr,
						l4len, IPPROTO_TCP, 0);
		shinfo->gso_type = SKB_GSO_TCPV6;
	} else {
		__be16 len = htons(skb->len - t->nhoff);

		csum_replace2(&t->ip4->check, t->ip4->tot_len, len);
		t->ip4->tot_len = len;
		t->th->check = ~csum_tcpudp_magic(t->ip4->saddr, t->ip4->daddr,
						  l4len, IPPROTO_TCP, 0);
		shinfo->gso_type = SKB_GSO_TCPV4;
		if (g->fixedid)
			shinfo->gso_type |= SKB_GSO_TCP_FIXEDID;
	}

	skb_set_network_header(skb, t->nhoff);
	skb_set_transport_header(skb, thoff);
	skb->csum_start = (u8 *)t->th - skb->head;
	skb->csum_offset = offsetof(struct tcphdr, check);
	skb->ip_summed = CHECKSUM_PARTIAL;
	shinfo->gso_size = g->mss;
	shinfo->gso_segs = g->segs;
}

/* Sends the aggregate the poll holds. It is the frame of the flow that was
 * first in the poll's order and every frame after it of the flow has been
 * merged into it, so nothing of the flow waits behind or ahead of it. A
 * forwarded run goes to the receive path, as each of its frames would have.
 */
static void edma_gro_flush(struct edma_queue *q)
{
	struct net_device *netdev = q->priv->netdev;
	struct edma_gro *g = &q->gro;
	struct sk_buff *skb = g->head;

	if (!skb)
		return;

	/* complete before the aggregate is let go: it reads g->head */
	if (g->segs > 1)
		edma_gro_complete(g);
	g->head = NULL;

	if (g->flow & EDMA_GRO_FWD) {
		if (g->segs > 1) {
			q->stats.rx_fwd_merged += g->segs;
			q->stats.rx_fwd_aggs++;
		}
	} else if (edma_rx_flow(netdev, skb, g->flow)) {
		edma_rx_netstats(netdev, g->segs, g->bytes);
		if (g->segs > 1) {
			q->stats.rx_flow_merged += g->segs;
			q->stats.rx_flow_aggs++;
		} else {
			q->stats.rx_flow_single++;
		}
		return;
	}

	edma_rx_slow(q, skb, g->rxph, g->desc_status, g->src_port, g->segs,
		     g->bytes);
}

/* Counts a segment of @payload bytes, IP ID @id and @bytes on the wire into
 * the aggregate it joined, and sends the aggregate when the segment ends the
 * run: one that ends a write (@push), a short one, or the bound on its size.
 */
static void edma_gro_joined(struct edma_queue *q, u16 payload, u16 id,
			    bool push, u32 bytes, bool fixed)
{
	struct edma_gro *g = &q->gro;

	if (g->segs == 1)
		g->fixedid = fixed;
	g->segs++;
	g->bytes += bytes;
	g->next_seq += payload;
	g->last_id = id;
	/* A frame list keeps every segment's header, the pushed one's too,
	 * and its head's checksum covers the head's own flags. Any other
	 * aggregate is cut from its head's header, which carries the flag
	 * as a TSO frame of the stack does: tcp_gso_segment() leaves it on
	 * the last segment only.
	 */
	if (push && !g->flist)
		g->t.th->psh = 1;

	if (push || payload < g->mss || g->segs >= g->max_segs)
		edma_gro_flush(q);
}

/* Appends the payload of @skb, a segment that fits, to the aggregate as a
 * fragment, which takes the page it was received in and leaves the segment's
 * own skb to be freed, or chains the segment to a frame list whole. The
 * segment that cannot be taken is left as it was.
 */
static bool edma_gro_join(struct edma_queue *q, struct sk_buff *skb,
			  const struct edma_tcp *t, u32 bytes, bool fixed)
{
	struct edma_gro *g = &q->gro;
	u16 payload = t->payload, id = t->v6 ? 0 : ntohs(t->ip4->id);
	u16 hdr_len = t->hdr_len;
	bool push = t->th->psh, fragstolen;
	int delta;

	if (g->flist) {
		/* Chained as skb_gro_receive_list() chains a segment: its
		 * headers stay in front of its payload, where the network
		 * header names them for whoever cuts the list.
		 */
		skb_set_network_header(skb, t->nhoff);
		skb_set_transport_header(skb, (u8 *)t->th - skb->data);
		__skb_pull(skb, hdr_len);
		if (g->last == g->head)
			skb_shinfo(g->head)->frag_list = skb;
		else
			g->last->next = skb;
		g->last = skb;
		g->head->data_len += skb->len;
		g->head->len += skb->len;
		g->head->truesize += skb->truesize;
	} else {
		skb_pull(skb, hdr_len);
		if (!skb_try_coalesce(g->head, skb, &fragstolen, &delta)) {
			skb_push(skb, hdr_len);
			return false;
		}
		kfree_skb_partial(skb, fragstolen);
	}

	edma_gro_joined(q, payload, id, push, bytes, fixed);

	return true;
}

/* Appends the payload of a segment that fits, still in the receive buffer of
 * @page whose headers @t parsed, to the aggregate without building an skb for
 * it. It leaves the aggregate as skb_try_coalesce() leaves it with the skb
 * napi_build_skb() would have made of the buffer: the payload copied into the
 * head's tailroom where it fits, the buffer then going back to the pool;
 * else the page as the head's next fragment, taking the buffer's page pool
 * reference and adding the truesize of that skb less its struct, which is
 * rx_truesize. A frame list chains whole skbs, so it takes no buffer.
 *
 * Return: false, with the buffer untouched, when the aggregate cannot take it.
 */
static bool edma_gro_join_buf(struct edma_queue *q, struct page *page,
			      const struct edma_tcp *t, u32 bytes, bool fixed)
{
	struct edma_gro *g = &q->gro;
	struct sk_buff *head = g->head;
	u16 payload = t->payload, id = t->v6 ? 0 : ntohs(t->ip4->id);
	u8 *data = (u8 *)t->eth + t->hdr_len;
	bool push = t->th->psh;

	if (g->flist || skb_cloned(head) || skb_zcopy(head) ||
	    skb_has_frag_list(head) || !head->pp_recycle)
		return false;

	if (payload <= skb_tailroom(head)) {
		skb_put_data(head, data, payload);
		page_pool_put_full_page(q->page_pool, page, true);
	} else {
		if (skb_shinfo(head)->nr_frags >= MAX_SKB_FRAGS)
			return false;
		skb_add_rx_frag(head, skb_shinfo(head)->nr_frags, page,
				data - (u8 *)page_address(page), payload,
				q->priv->rx_truesize);
	}
	q->stats.rx_gro_buf++;

	edma_gro_joined(q, payload, id, push, bytes, fixed);

	return true;
}

/* The bridge port a forwarded frame of @t leaves by, as the bridge's own
 * address table says for its destination: the bridge @dev is a port of, the
 * VLAN an untagged frame is classified into there, and the entry. NULL when
 * the frame is not bridged, the address is unknown or local, or the entry
 * names a port the switch learned itself. Called under RCU; the bridge may
 * forward the frame elsewhere if the entry moves meanwhile, which changes
 * only the form of the aggregate it gets.
 */
static struct net_device *edma_gro_egress(struct net_device *dev,
					  const struct edma_tcp *t)
{
#if IS_REACHABLE(CONFIG_BRIDGE) && IS_ENABLED(CONFIG_NET_SWITCHDEV)
	struct net_device *br = netdev_master_upper_dev_get_rcu(dev);
	u16 vid = 0;

	if (!br || !netif_is_bridge_master(br))
		return NULL;
	if (br_vlan_enabled(br) && br_vlan_get_pvid_rcu(dev, &vid))
		return NULL;

	return br_switchdev_fdb_find_port(br, t->eth->h_dest, vid);
#else
	return NULL;
#endif
}

/* The aggregate a forwarded frame of @t starts on @dev, the netdev of the
 * port it came in on: none when the stack's GRO there is off or the netdev
 * has an XDP program, which see every frame alone. When the bridge sends the
 * stream to a port that segments it in hardware, frames with fragments sized
 * for that port, as for a routed flow. Otherwise what the stack's GRO on @dev
 * makes of it: with frame lists on a frame list (@flist), unless a socket of
 * the host takes the stream, as tcp4_check_fraglist_gro() and
 * tcp6_check_fraglist_gro() decide, else frames with fragments; either at
 * most the netdev's GRO size.
 */
static bool edma_gro_port(struct net_device *dev, const struct edma_tcp *t,
			  struct qca_edma_gso *gso, bool *flist)
{
	netdev_features_t need = NETIF_F_SG | (t->v6 ? NETIF_F_TSO6 :
						      NETIF_F_TSO);
	unsigned int gro_size = min3(READ_ONCE(dev->gro_max_size),
				     READ_ONCE(dev->gro_ipv4_max_size),
				     GRO_LEGACY_MAX_SIZE);
	int iif = dev->ifindex, sdif = 0;
	struct net_device *egress;
	struct sock *sk;

	if (netif_elide_gro(dev))
		return false;

	*flist = false;

	rcu_read_lock();
	egress = edma_gro_egress(dev, t);
	if (egress && (egress->features & need) == need) {
		gso->features = egress->features;
		gso->max_segs = READ_ONCE(egress->gso_max_segs);
		gso->max_size = min(READ_ONCE(egress->gso_max_size), gro_size);
		rcu_read_unlock();
		return true;
	}

	gso->features = NETIF_F_SG | NETIF_F_TSO | NETIF_F_TSO6 |
			NETIF_F_TSO_MANGLEID;
	gso->max_segs = GSO_MAX_SEGS;
	gso->max_size = gro_size;

	if (!(dev->features & NETIF_F_GRO_FRAGLIST)) {
		rcu_read_unlock();
		return true;
	}

#if IS_ENABLED(CONFIG_NET_L3_MASTER_DEV)
	if (netif_is_l3_slave(dev)) {
		struct net_device *master = netdev_master_upper_dev_get_rcu(dev);

		sdif = iif;
		iif = master ? master->ifindex : 0;
	}
#endif

	if (!t->v6)
		sk = __inet_lookup_established(dev_net_rcu(dev), t->ip4->saddr,
					       t->th->source, t->ip4->daddr,
					       ntohs(t->th->dest), iif, sdif);
#if IS_ENABLED(CONFIG_IPV6)
	else
		sk = __inet6_lookup_established(dev_net_rcu(dev),
						&t->ip6->saddr, t->th->source,
						&t->ip6->daddr,
						ntohs(t->th->dest), iif, sdif);
#else
	else
		sk = NULL;
#endif
	rcu_read_unlock();

	if (sk)
		sock_gen_put(sk);
	else
		*flist = true;

	return true;
}

/* Starts an aggregate with @skb when its flow leaves by a device that takes
 * a merged frame whole: with the segmentation offload for the frame's
 * family and for the IP ID it carries, scatter-gather, and more than one
 * segment. A forwarded run is started when the stack would merge the frames
 * of its port itself, to the size and in the form it would.
 */
static bool edma_gro_open(struct edma_queue *q, struct sk_buff *skb,
			  const struct edma_rx_preheader *rxph, u32 status,
			  u32 src_port, u32 bytes, u32 flow,
			  const struct edma_tcp *t)
{
	struct edma_priv *priv = q->priv;
	const struct qca_edma_switch_ops *ops = edma_sw_ops(priv);
	struct edma_gro *g = &q->gro;
	netdev_features_t need = NETIF_F_SG | (t->v6 ? NETIF_F_TSO6 :
						      NETIF_F_TSO);
	bool flist = false;

	if (!ops)
		return false;

	g->gso.flist = false;

	skb->dev = priv->netdev;
	if (flow & EDMA_GRO_FWD) {
		struct net_device *dev = ops->port_dev ?
			ops->port_dev(READ_ONCE(priv->sw_ds), src_port) : NULL;

		if (!dev || !edma_gro_port(dev, t, &g->gso, &flist))
			return false;
	} else if (!ops->flow_gso ||
		   !ops->flow_gso(READ_ONCE(priv->sw_ds), skb, flow, &g->gso)) {
		return false;
	} else {
		/* A routed frame with a link header of its own keeps it, and
		 * its checksum, in a frame list. So does one whose egress
		 * may cut the aggregate in software: skb_segment_list() then
		 * gives back the frames received, each of which returns its
		 * buffer to the page pool once sent, where skb_segment() would
		 * share the fragments' pages with the segments and so take
		 * them out of the pool.
		 */
		flist = t->ph || g->gso.flist;
	}
	if ((g->gso.features & need) != need || g->gso.max_segs < 2)
		return false;

	g->head = skb;
	g->last = skb;
	g->flist = flist;
	g->rxph = rxph;
	g->t = *t;
	g->flow = flow;
	g->desc_status = status;
	g->src_port = src_port;
	g->bytes = bytes;
	g->mss = t->payload;
	g->next_seq = ntohl(t->th->seq) + t->payload;
	g->last_id = t->v6 ? 0 : ntohs(t->ip4->id);
	g->segs = 1;
	g->fixedid = false;
	g->max_segs = min_t(u32, EDMA_GRO_SEGS, g->gso.max_segs);

	return true;
}

/* Whether a frame of @flow from @src_port, at @d for @len bytes, is a TCP
 * data segment the merge may take, with its headers in @t. A forwarded frame
 * is received on the switch port it came in on (edma_gro_open(),
 * edma_rx_slow()), so it is from one of the EDMA ports, and has no tag in
 * the preheader, which that port's netdev would not see. A routed frame is
 * sent on by the switch's driver, which takes no tag from the preheader: the
 * frames of one flow carry the same one. It may come from any port the PPE
 * numbers, a virtual port too for a flow that entered from one, which the
 * aggregate keeps for edma_rx_slow().
 */
static bool edma_gro_take(const struct net_device *netdev, u8 *d,
			  unsigned int len,
			  const struct edma_rx_preheader *rxph, u32 status,
			  u32 src_port, u32 flow, struct edma_tcp *t)
{
	bool fwd = flow & EDMA_GRO_FWD;

	if (fwd && (src_port >= EDMA_PORTS ||
		    (rxph->rx_pre2 & cpu_to_le32(EDMA_RXPH_CTAG_FLAG))))
		return false;
	if (src_port >= EDMA_PPE_PORTS)
		return false;

	return edma_gro_parse(netdev, d, len, status, !fwd, t) &&
	       !(fwd && is_multicast_ether_addr(t->eth->h_dest));
}

/* A frame the switch routed on a flow, or forwarded from a port as @flow
 * EDMA_GRO_FWD with the port says: merged into the aggregate the poll holds
 * when it is the next segment of it, else the aggregate is sent and the
 * frame starts one, or is sent alone. The frames of one flow leave in the
 * order they came in, and a frame never waits behind another flow's: any
 * frame that does not join ends the aggregate before it is handled.
 *
 * Return: false when the frame is left to the receive path: one forwarded,
 * or one whose flow's driver did not take it.
 */
static bool edma_gro_rx(struct edma_queue *q, struct sk_buff *skb,
			const struct edma_rx_preheader *rxph, u32 status,
			u32 src_port, u32 pkt_len, u32 flow)
{
	struct net_device *netdev = q->priv->netdev;
	struct edma_gro *g = &q->gro;
	struct edma_tcp t;
	bool fixed = false, ok;

	ok = edma_gro_take(netdev, skb->data, skb_headlen(skb), rxph, status,
			   src_port, flow, &t);

	if (g->head) {
		if (ok && edma_gro_fits(g, &t, flow, &fixed) &&
		    edma_gro_join(q, skb, &t, pkt_len, fixed))
			return true;
		edma_gro_flush(q);
	}

	/* a pushed segment ends its run, so it starts none */
	if (ok && !t.th->psh && q->gro_skip != flow + 1) {
		if (edma_gro_open(q, skb, rxph, status, src_port, pkt_len,
				  flow, &t))
			return true;
		q->gro_skip = flow + 1;
	}

	if ((flow & EDMA_GRO_FWD) || !edma_rx_flow(netdev, skb, flow))
		return false;

	edma_rx_netstats(netdev, 1, pkt_len);
	q->stats.rx_flow_single++;
	return true;
}

/* edma_gro_rx() for a frame of @flow still in its receive buffer of @page,
 * at @frame, while an aggregate of frames with fragments is open: the frame
 * joins it under the same checks, with no skb built for it. One that does not
 * join ends the aggregate, as it would there, and is left to be built and
 * handled as any frame that finds none open.
 *
 * Return: true when the buffer is the aggregate's.
 */
static bool edma_gro_rx_buf(struct edma_queue *q, struct page *page,
			    u8 *frame, const struct edma_rx_preheader *rxph,
			    u32 status, u32 src_port, u32 pkt_len, u32 flow)
{
	struct net_device *netdev = q->priv->netdev;
	struct edma_tcp t;
	bool fixed = false;

	if (edma_gro_take(netdev, frame, pkt_len, rxph, status, src_port,
			  flow, &t) &&
	    edma_gro_fits(&q->gro, &t, flow, &fixed) &&
	    edma_gro_join_buf(q, page, &t, pkt_len, fixed))
		return true;

	edma_gro_flush(q);
	return false;
}

static u32 edma_clean_rx(struct edma_queue *q, int budget)
{
	struct edma_ring *rxdesc_ring = &q->rxdesc_ring;
	struct edma_priv *priv = q->priv;
	struct net_device *netdev = priv->netdev;
	struct platform_device *pdev = priv->pdev;
	struct edma_rx_preheader *rxph;
	struct edma_rx_peek cur, nxt;
	void *data;
	bool ahead = false;
	struct sk_buff *skb;
	u16 prod, cons;
	struct page *page;
	u32 done = 0, bytes = 0;
	u32 src_port, desc_status, flow;
	int pkt_len;

	prod = edma_idx_read(priv, EDMA_REG_RXDESC_PROD_IDX(q->rxdesc)) &
	       EDMA_RXDESC_PROD_IDX_MASK;
	cons = q->rxdesc_cons;
	edma_ring_sync_cpu(priv, rxdesc_ring, cons,
			   min_t(u32, (prod - cons) & (rxdesc_ring->count - 1),
				 budget));

	q->gro_skip = 0;

	while (cons != prod && done < budget) {
		u16 next = cons + 1;
		struct edma_rx_buf *buf;

		if (ahead)
			cur = nxt;
		else
			edma_rx_peek(q, cons, q->rx_slot, &cur);

		if (next == rxdesc_ring->count)
			next = 0;
		ahead = next != prod && done + 1 < budget;
		if (ahead)
			edma_rx_peek(q, next, (q->rx_slot + 1) &
				     (q->rxfill_ring.count - 1), &nxt);

		/* The buffer of the next slot, unless the peek of this frame
		 * was made for a slot an earlier out-of-order buffer moved
		 * the expectation from.
		 */
		buf = cur.buf;
		if (likely(buf && cur.slot == q->rx_slot)) {
			q->rx_slot = (q->rx_slot + 1) &
				     (q->rxfill_ring.count - 1);
		} else {
			buf = edma_rx_buf_find(q, cur.addr);
			if (unlikely(!buf)) {
				dev_warn_ratelimited(&pdev->dev,
						     "rx buffer %#x is not tracked\n",
						     cur.addr);
				q->stats.rx_untracked_page++;
				DEV_STATS_INC(netdev, rx_errors);
				goto next;
			}
			__page_pool_dma_sync_for_cpu(q->page_pool, buf->dma, 0,
						     edma_rx_sync_len(q, cur.status));
		}
		page = buf->page;
		buf->page = NULL;
		data = page_address(page) + buf->off;
		rxph = data + NET_SKB_PAD;

		desc_status = cur.status;
		pkt_len = desc_status & EDMA_RXDESC_PACKET_LEN_MASK;
		bytes += pkt_len;

		/* A frame longer than a buffer arrives in several descriptors,
		 * which the driver cannot assemble, and the later ones are not
		 * frames of their own. The whole run is dropped: the first
		 * counts as the length error and the last, which has the bit
		 * clear, ends it.
		 */
		if (unlikely(q->rx_more || (desc_status & EDMA_RXDESC_MORE))) {
			if (desc_status & EDMA_RXDESC_MORE)
				q->stats.rx_split_frame++;
			if (!q->rx_more)
				DEV_STATS_INC(netdev, rx_length_errors);
			q->rx_more = desc_status & EDMA_RXDESC_MORE;
			page_pool_put_full_page(q->page_pool, page, true);
			goto next;
		}

		if (unlikely(EDMA_RX_PREHDR_SIZE + pkt_len > priv->rx_frame_len)) {
			page_pool_put_full_page(q->page_pool, page, true);
			DEV_STATS_INC(netdev, rx_length_errors);
			goto next;
		}

		if (EDMA_RXPH_SRC_INFO_TYPE_GET(rxph) !=
		    EDMA_PREHDR_DSTINFO_PORTID_IND) {
			dev_warn_ratelimited(&pdev->dev,
					     "rx drop: src_info_type=%#x src_info=%#06x dst_info=%#06x\n",
					     EDMA_RXPH_SRC_INFO_TYPE_GET(rxph),
					     le16_to_cpu(rxph->src_info),
					     le16_to_cpu(rxph->dst_info));
			page_pool_put_full_page(q->page_pool, page, true);
			q->stats.rx_bad_src_info++;
			DEV_STATS_INC(netdev, rx_errors);
			goto next;
		}

		src_port = rxph->src_info & EDMA_SRC_PORT_MASK;

		/* The C-tag flag says the parser took the tag, also when the
		 * ring left it in the frame; from here on it says the tag was
		 * removed.
		 */
		if (!q->rx_ctag_strip)
			rxph->rx_pre2 &= ~cpu_to_le32(EDMA_RXPH_CTAG_FLAG);

		if (edma_rx_is_flow(rxph))
			flow = edma_rx_flow_id(rxph);
		else if (edma_rx_is_fwd(netdev, rxph))
			flow = EDMA_GRO_FWD | src_port;
		else
			flow = EDMA_GRO_NONE;

		/* A segment of the open aggregate needs no skb of its own: its
		 * page becomes one of the aggregate's fragments.
		 */
		if (q->gro.head && !q->gro.flist &&
		    flow != EDMA_GRO_NONE &&
		    edma_gro_rx_buf(q, page, (u8 *)rxph + EDMA_RX_PREHDR_SIZE,
				    rxph, desc_status, src_port, pkt_len, flow))
			goto next;

		skb = napi_build_skb(data, priv->rx_truesize);
		if (unlikely(!skb)) {
			page_pool_put_full_page(q->page_pool, page, true);
			q->stats.rx_no_skb++;
			DEV_STATS_INC(netdev, rx_dropped);
			goto next;
		}

		skb_mark_for_recycle(skb);
		skb_reserve(skb, NET_SKB_PAD + EDMA_RX_PREHDR_SIZE);
		skb_put(skb, pkt_len);

		if (unlikely(!edma_rx_inner_vlan(skb, rxph))) {
			dev_kfree_skb_any(skb);
			DEV_STATS_INC(netdev, rx_dropped);
			goto next;
		}

		/* A frame handed to a multiqueue shaper picks its queue by
		 * the ring, so each ring's CPU feeds a queue of its own.
		 */
		skb_record_rx_queue(skb, q->idx);
		if (flow != EDMA_GRO_NONE) {
			if (edma_gro_rx(q, skb, rxph, desc_status, src_port,
					pkt_len, flow))
				goto next;
		} else {
			edma_gro_flush(q);
		}

		edma_rx_slow(q, skb, rxph, desc_status, src_port, 1, pkt_len);

next:
		if (++cons == rxdesc_ring->count)
			cons = 0;

		done++;
	}

	edma_gro_flush(q);
	edma_rx_fill(q);

	q->rx_pkts += done;
	q->rx_bytes += bytes;

	if (done) {
		q->rxdesc_cons = cons;
		edma_idx_write(priv, EDMA_REG_RXDESC_CONS_IDX(q->rxdesc), cons);
	}
	return done;
}

/* One poll serves a ring set's TX completions and its RX, so that each set
 * has a single NAPI context for the CPU its interrupts are on.
 */
/* The timer and threshold a ring runs with on profile @ix of net DIM: the
 * configured pair scaled, with the first profile an interrupt per frame.
 */
static void edma_coal_profile(u16 timer, u16 thre, unsigned int ix,
			      u16 *ticks, u16 *ugt)
{
	static const u16 pct[NET_DIM_PARAMS_NUM_PROFILES] = {
		10, 50, 100, 200, 400
	};
	u32 frames = ix ? ((u32)thre + 1) * pct[ix] / 100 : 1;
	u32 t = timer ? max_t(u32, (u32)timer * pct[ix] / 100, 1) : 0;

	*ticks = min_t(u32, t, EDMA_MOD_TIMER_MAX);
	*ugt = clamp_t(u32, frames, 1, EDMA_UGT_THRE_MAX + 1) - 1;
}

static void edma_rx_coal_write(struct edma_queue *q)
{
	struct edma_priv *priv = q->priv;
	unsigned int ix = EDMA_DIM_BASE_IX;
	u16 ticks, ugt;

	if (READ_ONCE(priv->rx_adaptive))
		ix = READ_ONCE(q->rx_dim.profile_ix);
	edma_coal_profile(priv->rx_mod_timer, priv->rx_ugt_thre, ix, &ticks,
			  &ugt);
	regmap_write(priv->regmap, EDMA_REG_RX_MOD_TIMER(q->rxdesc), ticks);
	regmap_write(priv->regmap, EDMA_REG_RXDESC_UGT_THRE(q->rxdesc), ugt);
}

static void edma_tx_coal_write(struct edma_queue *q)
{
	struct edma_priv *priv = q->priv;
	const struct edma_soc_data *soc = priv->soc;
	unsigned int ix = EDMA_DIM_BASE_IX;
	u16 ticks, ugt;

	if (READ_ONCE(priv->tx_adaptive))
		ix = READ_ONCE(q->tx_dim.profile_ix);
	edma_coal_profile(priv->tx_mod_timer, priv->tx_ugt_thre, ix, &ticks,
			  &ugt);
	regmap_write(priv->regmap,
		     EDMA_REG_TX_MOD_TIMER(soc->tx_int_base, q->txcmpl), ticks);
	regmap_write(priv->regmap,
		     EDMA_REG_TXCMPL_UGT_THRE(soc->txcmpl_base, q->txcmpl),
		     ugt);
}

static void edma_rx_dim_work(struct work_struct *work)
{
	struct dim *dim = container_of(work, struct dim, work);
	struct edma_queue *q = container_of(dim, struct edma_queue, rx_dim);

	edma_rx_coal_write(q);
	dim->state = DIM_START_MEASURE;
}

static void edma_tx_dim_work(struct work_struct *work)
{
	struct dim *dim = container_of(work, struct dim, work);
	struct edma_queue *q = container_of(dim, struct edma_queue, tx_dim);

	edma_tx_coal_write(q);
	dim->state = DIM_START_MEASURE;
}

/* Back to the middle profile with no history, as a ring starts. */
static void edma_dim_reset(struct dim *dim)
{
	dim->profile_ix = EDMA_DIM_BASE_IX;
	dim->state = DIM_START_MEASURE;
	dim->tune_state = DIM_PARKING_ON_TOP;
	dim->steps_right = 0;
	dim->steps_left = 0;
	dim->tired = 0;
	memset(&dim->prev_stats, 0, sizeof(dim->prev_stats));
}

/* Called as a poll completes, with the interrupts still masked: one event is
 * one poll that went idle, which is what an interrupt starts.
 */
static void edma_dim_sample(struct edma_queue *q)
{
	struct edma_priv *priv = q->priv;
	struct dim_sample sample;

	q->dim_events++;

	/* Pairs with the release in edma_set_coalesce(), which resets a dim
	 * before it says the ring is adaptive.
	 */
	if (smp_load_acquire(&priv->rx_adaptive)) {
		dim_update_sample(q->dim_events, q->rx_pkts, q->rx_bytes,
				  &sample);
		net_dim(&q->rx_dim, &sample);
	}
	/* As above, for the transmit side. */
	if (smp_load_acquire(&priv->tx_adaptive)) {
		dim_update_sample(q->dim_events, q->tx_pkts, q->tx_bytes,
				  &sample);
		net_dim(&q->tx_dim, &sample);
	}
}

static int edma_napi(struct napi_struct *napi, int budget)
{
	struct edma_queue *q = container_of(napi, struct edma_queue, napi);
	struct edma_priv *priv = q->priv;
	const struct edma_soc_data *soc = priv->soc;
	u32 tx, rx, fill;
	u16 prod, cons;
	int done;

	edma_clean_tx(q, budget, budget);
	done = edma_clean_rx(q, budget);
	if (done >= budget)
		return budget;

	tx = edma_idx_read(priv, EDMA_REG_TX_INT_STAT(soc->tx_int_base,
						      q->txcmpl));
	rx = edma_idx_read(priv, EDMA_REG_RXDESC_INT_STAT(q->rxdesc));
	fill = edma_idx_read(priv, EDMA_REG_RXFILL_INT_STAT(q->rxfill));
	if (tx || rx || fill)
		return budget;

	prod = q->rxfill_prod;
	cons = edma_idx_read(priv, EDMA_REG_RXFILL_CONS_IDX(q->rxfill)) &
	       (q->rxfill_ring.count - 1);
	if (prod == cons) {
		dev_warn_ratelimited(&priv->pdev->dev, "RXFILL ring starved\n");
		q->stats.rx_fill_starved++;
		DEV_STATS_INC(priv->netdev, rx_missed_errors);
		edma_rx_fill(q);
		return budget;
	}

	if (napi_complete_done(napi, done)) {
		edma_dim_sample(q);
		edma_tx_irq_unmask(q);
		edma_rx_irq_unmask(q);
	}

	return done;
}

/* The engine generates the transport checksum of an outgoing TCP or UDP frame,
 * and the IPv4 header checksum with it. It parses the frame for the offsets
 * rather than being handed a start and an offset, so the offload is announced
 * per protocol.
 */
static void edma_tx_csum(struct sk_buff *skb, struct edma_tx_preheader *txph,
			 __be16 proto)
{
	if (skb->ip_summed != CHECKSUM_PARTIAL)
		return;

	txph->tx_pre4 |= EDMA_TX_PRE4_ADV_OFFLOAD_EN;
	txph->tx_pre6 |= EDMA_TX_PRE6_CSUM_MODE_L4;

	if (proto == htons(ETH_P_IP))
		txph->tx_pre6 |= EDMA_TX_PRE6_IP_CSUM_EN;
}

static void edma_tx_vlan(struct sk_buff *skb, struct edma_tx_preheader *txph)
{
	u16 tci = skb_vlan_tag_get(skb);

	if (!skb_vlan_tag_present(skb))
		return;

	txph->tx_pre4 |= EDMA_TX_PRE4_ADV_OFFLOAD_EN;

	if (skb->vlan_proto == htons(ETH_P_8021AD)) {
		txph->tx_pre2 |= EDMA_TX_PRE2_STAG_FLAG;
		txph->tx_pre3 = tci << EDMA_TX_PRE3_STAG_SHIFT;
		txph->tx_pre4 |= EDMA_TX_PRE4_STAG_ADD;
	} else {
		txph->tx_pre2 |= EDMA_TX_PRE2_CTAG_FLAG;
		txph->tx_pre3 = tci;
		txph->tx_pre4 |= EDMA_TX_PRE4_CTAG_ADD;
	}
}

/* Segmentation is one bit in every descriptor of the frame and the segment
 * size in the preheader. The engine writes the headers of each segment it
 * cuts, so the checksums it is already asked for cover what it produced.
 */
static u32 edma_tx_tso(struct sk_buff *skb, struct edma_tx_preheader *txph)
{
	if (!skb_is_gso(skb))
		return 0;

	txph->tx_pre6 |= skb_shinfo(skb)->gso_size & EDMA_TX_PRE6_MSS_MASK;

	return EDMA_TXDESC_TSO_EN;
}

/* A frame is described by its head, its fragments, then the head and
 * fragments of every skb on its frag_list.
 */
static u16 edma_tx_ndesc(const struct sk_buff *skb)
{
	const struct sk_buff *seg;
	u16 n = skb_shinfo(skb)->nr_frags + 1;

	/* Each segment misses twice, on the skb and on its shared info, so
	 * the next one is fetched meanwhile.
	 */
	skb_walk_frags(skb, seg) {
		prefetch(seg->next);
		n += !!skb_headlen(seg) + skb_shinfo(seg)->nr_frags;
	}

	return n;
}

static bool edma_tx_map(struct device *dev, struct edma_ring *ring,
			struct sk_buff *skb, u32 idx, u16 *n, u16 ndesc,
			struct page *page, u32 off, u32 len, u32 tso)
{
	u32 fidx = (idx + *n) & (ring->count - 1);
	struct edma_txdesc *txdesc;
	dma_addr_t dma;

	dma = dma_map_page(dev, page, off, len, DMA_TO_DEVICE);
	if (dma_mapping_error(dev, dma))
		return false;

	WRITE_ONCE(ring->skb_store[fidx], skb);
	ring->tx_map[fidx].dma = dma;
	ring->tx_map[fidx].len = len & EDMA_TXDESC_DATA_LENGTH_MASK;
	txdesc = EDMA_TXDESC_DESC(ring, fidx);
	txdesc->buffer_addr = cpu_to_le32(dma);
	txdesc->word1 = tso | (++*n < ndesc ? EDMA_TXDESC_MORE : 0) |
			(len & EDMA_TXDESC_DATA_LENGTH_MASK);

	return true;
}

/* @src_info names the port the switch is to take the frame as arriving on,
 * zero for the CPU port; @dst_info names the switch port the frame leaves by,
 * zero for the switch to forward it; @tagged says the frame carries the QCA
 * tag that named it, which comes off once the frame is sure to be taken.
 */
static netdev_tx_t edma_ring_xmit(struct edma_queue *q, struct net_device *netdev,
				  struct sk_buff *skb, u16 src_info,
				  u16 dst_info, bool tagged)
{
	struct netdev_queue *txq = netdev_get_tx_queue(netdev, q->idx);
	const struct skb_shared_info *shinfo = skb_shinfo(skb);
	struct edma_ring *txdesc_ring = &q->txdesc_ring;
	struct edma_priv *priv = q->priv;
	struct device *dev = &priv->pdev->dev;
	u16 mask = txdesc_ring->count - 1;
	struct edma_tx_preheader *txph;
	u16 ndesc = edma_tx_ndesc(skb);
	struct edma_txdesc *txdesc;
	u16 prod, cons, n;
	u32 idx, i, len, bytes, tso;
	struct sk_buff *seg;
	dma_addr_t head_dma;
	bool taken = false;
	bool stop;
	__be16 proto;

	spin_lock(&q->tx_lock);

	/* The stop below is decided on the cached index too, so it is read
	 * again before it could stop the queue on room the engine has freed.
	 */
	prod = q->tx_prod;
	cons = q->tx_cons;
	if (((cons - prod - 1) & mask) < EDMA_TX_RING_THRESH + ndesc) {
		cons = edma_idx_read(priv, EDMA_REG_TXDESC_CONS_IDX(q->txdesc)) &
		       EDMA_TXDESC_CONS_IDX_MASK;
		q->tx_cons = cons;
	}

	idx = prod & mask;

	/* A frame holds every store slot it spans, not only the one its
	 * preheader names, so that a later frame placed over its descriptors
	 * cannot change the addresses its completion still has to unmap.
	 */
	for (i = 0; i < ndesc; i++)
		taken |= !!READ_ONCE(txdesc_ring->skb_store[(idx + i) & mask]);

	/* Both refusals come before the preheader is pushed: the qdisc requeues
	 * the frame as it was handed over, and a second push would prefix it
	 * twice and hand the hardware a length that no longer describes it.
	 */
	if (taken || ((cons - prod - 1) & mask) < ndesc)
		goto busy;

	if (tagged) {
		memmove(skb->data + QCA_HDR_LEN, skb->data, 2 * ETH_ALEN);
		__skb_pull(skb, QCA_HDR_LEN);
		skb_reset_mac_header(skb);
	}

	len = skb_headlen(skb);
	bytes = skb->len;

	/* vlan_get_protocol() walks the tags from skb->data, so the protocol is
	 * taken while that still points at the MAC header.
	 */
	proto = vlan_get_protocol(skb);

	txph = (struct edma_tx_preheader *)skb_push(skb, EDMA_TX_PREHDR_SIZE);
	memset((void *)txph, 0, EDMA_TX_PREHDR_SIZE);

	txph->src_info = src_info;
	txph->dst_info = dst_info;
	/* A frame sent out of a named port is finished. Without a code of its
	 * own the switch would look it up as one arriving on the CPU port, and
	 * an IPv6 frame of a flow the switch routes to the CPU port, which
	 * keeps its tuple, would match that flow again.
	 */
	if (dst_info)
		txph->tx_pre4 = FIELD_PREP(EDMA_TX_PRE4_SERVICE_CODE,
					   QCA_EDMA_SC_PORT_TX);
	edma_tx_csum(skb, txph, proto);
	edma_tx_vlan(skb, txph);
	tso = edma_tx_tso(skb, txph);

	WRITE_ONCE(txdesc_ring->skb_store[idx], skb);
	txph->opaque = idx;

	head_dma = dma_map_single(dev, skb->data, len + EDMA_TX_PREHDR_SIZE,
				  DMA_TO_DEVICE);
	if (dma_mapping_error(dev, head_dma)) {
		WRITE_ONCE(txdesc_ring->skb_store[idx], NULL);
		goto drop;
	}

	txdesc_ring->tx_map[idx].dma = head_dma;
	txdesc_ring->tx_map[idx].len = len + EDMA_TX_PREHDR_SIZE;
	txdesc = EDMA_TXDESC_DESC(txdesc_ring, idx);
	txdesc->buffer_addr = cpu_to_le32(head_dma);
	txdesc->word1 = tso | (1 << EDMA_TXDESC_PREHEADER_SHIFT) |
			(ndesc > 1 ? EDMA_TXDESC_MORE : 0) |
			((EDMA_TX_PREHDR_SIZE & EDMA_TXDESC_DATA_OFFSET_MASK)
			 << EDMA_TXDESC_DATA_OFFSET_SHIFT) |
			(len & EDMA_TXDESC_DATA_LENGTH_MASK);

	n = 1;
	seg = skb;
	do {
		const struct skb_shared_info *si = skb_shinfo(seg);

		if (seg != skb && skb_headlen(seg) &&
		    !edma_tx_map(dev, txdesc_ring, skb, idx, &n, ndesc,
				 virt_to_page(seg->data),
				 offset_in_page(seg->data), skb_headlen(seg),
				 tso))
			goto unmap;

		for (i = 0; i < si->nr_frags; i++) {
			const skb_frag_t *frag = &si->frags[i];

			if (!edma_tx_map(dev, txdesc_ring, skb, idx, &n, ndesc,
					 skb_frag_page(frag), skb_frag_off(frag),
					 skb_frag_size(frag), tso))
				goto unmap;
		}

		seg = seg == skb ? shinfo->frag_list : seg->next;
	} while (seg);

	prod = (prod + ndesc) & mask;
	WRITE_ONCE(q->tx_prod, prod);
	stop = ((cons - prod - 1) & mask) < EDMA_TX_RING_THRESH;

	dev_sw_netstats_tx_add(netdev, 1, bytes);
	if (tso) {
		q->stats.tx_gso_frames++;
		q->stats.tx_gso_segs += shinfo->gso_segs;
	}

	/* A queue about to stop gets its frames now: nothing after the stop
	 * would hand them over.
	 */
	if (__netdev_tx_sent_queue(txq, bytes, netdev_xmit_more() && !stop))
		edma_tx_kick(q);
	else
		q->tx_kick = true;

	/* The queue is rechecked against the hardware once it is stopped: a
	 * completion that drains the ring between the descriptor going out and
	 * the stop landing would otherwise find the queue still running and
	 * leave nothing behind to start it again. The indices this frame was
	 * placed from decide whether to stop at all, since a consumer index
	 * only ages into reporting less room than the ring has.
	 */
	if (stop)
		netif_txq_try_stop(txq, edma_txdesc_free(q),
				   EDMA_TX_RING_THRESH);

	spin_unlock(&q->tx_lock);
	return NETDEV_TX_OK;

unmap:
	while (--n) {
		u32 fidx = (idx + n) & mask;

		txdesc = EDMA_TXDESC_DESC(txdesc_ring, fidx);
		dma_unmap_page(dev, le32_to_cpu(txdesc->buffer_addr),
			       txdesc->word1 & EDMA_TXDESC_DATA_LENGTH_MASK,
			       DMA_TO_DEVICE);
		WRITE_ONCE(txdesc_ring->skb_store[fidx], NULL);
	}

	dma_unmap_single(dev, head_dma, skb_headlen(skb), DMA_TO_DEVICE);
	WRITE_ONCE(txdesc_ring->skb_store[idx], NULL);
drop:
	dev_kfree_skb_any(skb);
	if (q->tx_kick)
		edma_tx_kick(q);
	spin_unlock(&q->tx_lock);
	return NETDEV_TX_OK;

busy:
	if (q->tx_kick)
		edma_tx_kick(q);

	/* A refusal stops the queue here rather than in the caller, so that the
	 * recheck happens against the state this refusal was decided on: a
	 * completion that drains the ring once the lock is dropped would
	 * otherwise find the queue still running and leave nothing behind to
	 * start it again. A taken store slot outlives the descriptor that named
	 * it, because the engine releases the descriptor as soon as it reads it
	 * and only the completion clears the slot, so a free descriptor count
	 * would restart the queue on a resource the refused frame still lacks.
	 */
	netif_txq_try_stop(txq, taken ? 0 : edma_txdesc_free(q),
			   EDMA_TX_RING_THRESH);

	spin_unlock(&q->tx_lock);
	return NETDEV_TX_BUSY;
}

static void edma_rx_ring_free(struct edma_queue *q, struct edma_ring *ring,
			      int desc_size)
{
	struct edma_priv *priv = q->priv;
	int i;

	if (ring->rx_store) {
		/* Hardware indices do not account for prefetched RX pages. */
		for (i = 0; i < ring->count; i++) {
			if (!ring->rx_store[i].page)
				continue;

			page_pool_put_full_page(q->page_pool,
						ring->rx_store[i].page, false);
			ring->rx_store[i].page = NULL;
		}

		kfree(ring->rx_store);
		ring->rx_store = NULL;
	}

	edma_ring_free(priv, ring, desc_size);
}

static int edma_queue_rings_alloc(struct edma_queue *q)
{
	struct edma_priv *priv = q->priv;
	int ret;

	ret = edma_tx_ring_alloc(priv, &q->txdesc_ring, priv->tx_ring_size,
				 sizeof(struct edma_txdesc));
	if (ret)
		return ret;

	ret = edma_ring_alloc(priv, &q->txcmpl_ring, priv->tx_ring_size,
			      sizeof(struct edma_txcmpl), true);
	if (ret)
		goto err_txcmpl;

	ret = edma_rx_ring_alloc(priv, &q->rxfill_ring, priv->rx_ring_size,
				 sizeof(struct edma_rxfill_desc));
	if (ret)
		goto err_rxfill;

	ret = edma_ring_alloc(priv, &q->rxdesc_ring, priv->rx_ring_size,
			      sizeof(struct edma_rxdesc), true);
	if (ret)
		goto err_rxdesc;

	return 0;

err_rxdesc:
	edma_rx_ring_free(q, &q->rxfill_ring, sizeof(struct edma_rxfill_desc));
err_rxfill:
	edma_ring_free(priv, &q->txcmpl_ring, sizeof(struct edma_txcmpl));
err_txcmpl:
	edma_tx_ring_free(q, &q->txdesc_ring, sizeof(struct edma_txdesc));
	return ret;
}

static void edma_queue_rings_drain(struct edma_queue *q)
{
	struct edma_priv *priv = q->priv;

	edma_tx_ring_free(q, &q->txdesc_ring, sizeof(struct edma_txdesc));
	edma_ring_free(priv, &q->txcmpl_ring, sizeof(struct edma_txcmpl));
	edma_rx_ring_free(q, &q->rxfill_ring, sizeof(struct edma_rxfill_desc));
	edma_ring_free(priv, &q->rxdesc_ring, sizeof(struct edma_rxdesc));
}

/* Completions are only walked on rings the engine ran: a set that fails to
 * come up behind a reset has indices from the configuration before it, and
 * its memory was freed with the drain before that. The frames still on a ring
 * are freed with it, so its byte queue limit starts again from nothing.
 */
static void edma_rings_drain(struct edma_priv *priv)
{
	unsigned int i;

	for (i = 0; i < priv->num_queues; i++) {
		struct edma_queue *q = &priv->q[i];

		if (q->txcmpl_ring.desc)
			edma_clean_tx(q, INT_MAX, 0);
		q->txcmpl_skb = NULL;
		q->txcmpl_run = false;
		edma_queue_rings_drain(q);
		netdev_tx_reset_queue(netdev_get_tx_queue(priv->netdev, i));
	}
}

static int edma_rings_alloc(struct edma_priv *priv)
{
	unsigned int i;
	int ret;

	for (i = 0; i < priv->num_queues; i++) {
		ret = edma_queue_rings_alloc(&priv->q[i]);
		if (ret) {
			while (i--)
				edma_queue_rings_drain(&priv->q[i]);
			return ret;
		}
	}

	return 0;
}

static void edma_configure_txdesc_ring(struct edma_queue *q)
{
	struct edma_ring *txdesc_ring = &q->txdesc_ring;
	struct edma_priv *priv = q->priv;
	u32 val;

	regmap_write(priv->regmap, EDMA_REG_TXDESC_BA(q->txdesc),
		     (u32)txdesc_ring->dma);

	regmap_write(priv->regmap,
		     EDMA_REG_TXDESC_RING_SIZE(q->txdesc),
		     txdesc_ring->count & EDMA_TXDESC_RING_SIZE_MASK);

	regmap_read(priv->regmap, EDMA_REG_TXDESC_CONS_IDX(q->txdesc),
		    &val);
	val &= ~EDMA_TXDESC_CONS_IDX_MASK;

	regmap_update_bits(priv->regmap,
			   EDMA_REG_TXDESC_PROD_IDX(q->txdesc),
			   EDMA_TXDESC_PROD_IDX_MASK, val);

	q->tx_prod = edma_idx_read(priv, EDMA_REG_TXDESC_PROD_IDX(q->txdesc)) &
		     EDMA_TXDESC_PROD_IDX_MASK;
	q->tx_cons = edma_idx_read(priv, EDMA_REG_TXDESC_CONS_IDX(q->txdesc)) &
		     EDMA_TXDESC_CONS_IDX_MASK;
	q->tx_kick = false;
}

static void edma_configure_txcmpl_ring(struct edma_queue *q)
{
	struct edma_ring *txcmpl_ring = &q->txcmpl_ring;
	struct edma_priv *priv = q->priv;
	const struct edma_soc_data *soc = priv->soc;

	regmap_write(priv->regmap,
		     EDMA_REG_TXCMPL_BA(soc->txcmpl_base, q->txcmpl),
		     (u32)txcmpl_ring->dma);
	regmap_write(priv->regmap,
		     EDMA_REG_TXCMPL_RING_SIZE(soc->txcmpl_base,
					       q->txcmpl),
		     txcmpl_ring->count & EDMA_TXDESC_RING_SIZE_MASK);

	regmap_write(priv->regmap,
		     EDMA_REG_TXCMPL_CTRL(soc->txcmpl_base,
					  q->txcmpl),
		     EDMA_TXCMPL_RETMODE_OPAQUE);

	edma_tx_coal_write(q);

	regmap_write(priv->regmap,
		     EDMA_REG_TX_INT_CTRL(soc->tx_int_base,
					  q->txcmpl),
		     0x2);

	q->txcmpl_cons = edma_idx_read(priv,
				       EDMA_REG_TXCMPL_CONS_IDX(soc->txcmpl_base,
								q->txcmpl)) &
			 EDMA_TXCMPL_CONS_IDX_MASK;
}

static void edma_configure_rxdesc_ring(struct edma_queue *q)
{
	struct edma_ring *rxdesc_ring = &q->rxdesc_ring;
	struct edma_priv *priv = q->priv;
	u32 val;

	regmap_write(priv->regmap,
		     EDMA_REG_RXDESC_BA(q->rxdesc),
		     (u32)rxdesc_ring->dma);

	val = rxdesc_ring->count & EDMA_RXDESC_RING_SIZE_MASK;
	val |= (EDMA_RX_PREHDR_SIZE & EDMA_RXDESC_PL_OFFSET_MASK)
	       << EDMA_RXDESC_PL_OFFSET_SHIFT;
	regmap_write(priv->regmap,
		     EDMA_REG_RXDESC_RING_SIZE(q->rxdesc),
		     val);

	edma_rx_coal_write(q);

	regmap_write(priv->regmap,
		     EDMA_REG_RX_INT_CTRL(q->rxdesc),
		     0x2);

	/* The ring is not enabled yet, so every frame on it is written under
	 * the strip state it is polled with.
	 */
	regmap_assign_bits(priv->regmap, EDMA_REG_RXDESC_CTRL(q->rxdesc),
			   EDMA_RXDESC_CTAG_REMOVE_EN, priv->rx_ctag_strip);
	q->rx_ctag_strip = priv->rx_ctag_strip;

	q->rxdesc_cons = edma_idx_read(priv, EDMA_REG_RXDESC_CONS_IDX(q->rxdesc)) &
			 EDMA_RXDESC_CONS_IDX_MASK;
}

static void edma_configure_rxfill_ring(struct edma_queue *q)
{
	struct edma_ring *rxfill_ring = &q->rxfill_ring;
	struct edma_priv *priv = q->priv;

	regmap_write(priv->regmap,
		     EDMA_REG_RXFILL_BA(q->rxfill),
		     (u32)rxfill_ring->dma);

	regmap_write(priv->regmap,
		     EDMA_REG_RXFILL_RING_SIZE(q->rxfill),
		     rxfill_ring->count & EDMA_RXFILL_RING_SIZE_MASK);

	q->rxfill_prod = edma_idx_read(priv, EDMA_REG_RXFILL_PROD_IDX(q->rxfill)) &
			 EDMA_RXFILL_PROD_IDX_MASK & (rxfill_ring->count - 1);
	q->rx_slot = q->rxfill_prod;
	q->rx_more = false;
	edma_rx_fill(q);
}

static void edma_configure_rings(struct edma_priv *priv)
{
	unsigned int i;

	for (i = 0; i < priv->num_queues; i++) {
		struct edma_queue *q = &priv->q[i];

		edma_configure_txdesc_ring(q);
		edma_configure_txcmpl_ring(q);
		edma_configure_rxfill_ring(q);
		edma_configure_rxdesc_ring(q);
	}
}

static void edma_rings_disable(struct edma_priv *priv)
{
	const struct edma_soc_data *soc = priv->soc;
	int i;

	for (i = 0; i <= soc->rxdesc_ring; i++)
		regmap_clear_bits(priv->regmap, EDMA_REG_RXDESC_CTRL(i),
				  EDMA_RXDESC_RX_EN);

	for (i = 0; i <= soc->rxfill_ring; i++)
		regmap_clear_bits(priv->regmap, EDMA_REG_RXFILL_RING_EN(i),
				  EDMA_RXFILL_RING_EN);

	for (i = 0; i <= soc->txdesc_ring; i++)
		regmap_clear_bits(priv->regmap, EDMA_REG_TXDESC_CTRL(i),
				  EDMA_TXDESC_TX_EN);
}

static void edma_rings_enable(struct edma_priv *priv)
{
	unsigned int i;

	for (i = 0; i < priv->num_queues; i++) {
		struct edma_queue *q = &priv->q[i];

		regmap_set_bits(priv->regmap, EDMA_REG_RXDESC_CTRL(q->rxdesc),
				EDMA_RXDESC_RX_EN);
		regmap_set_bits(priv->regmap,
				EDMA_REG_RXFILL_RING_EN(q->rxfill),
				EDMA_RXFILL_RING_EN);
		regmap_set_bits(priv->regmap, EDMA_REG_TXDESC_CTRL(q->txdesc),
				EDMA_TXDESC_TX_EN);
	}
}

static void edma_hw_stop(struct edma_priv *priv)
{
	edma_irq_disable_all(priv);
	edma_rings_disable(priv);
	regmap_write(priv->regmap, EDMA_REG_PORT_CTRL, 0);
}

static void edma_hw_reset(struct edma_priv *priv)
{
	reset_control_assert(priv->rst);
	udelay(100);
	reset_control_deassert(priv->rst);
	udelay(100);
}

/* Every switch queue names a receive ring this driver enables: a hashed
 * queue the ring its indirection entry names, any other queue the ring of its
 * number modulo the queue count. Ring 0 is never given a base address here, so
 * a queue left pointing at it would deliver nowhere.
 */
static void edma_qid2rid_set(struct edma_priv *priv)
{
	unsigned int i, j;
	u32 val;

	for (i = 0; i < EDMA_QID2RID_DEPTH; i++) {
		val = 0;
		for (j = 0; j < EDMA_QID2RID_QUEUES_PER_ENTRY; j++) {
			u32 qid = i * EDMA_QID2RID_QUEUES_PER_ENTRY + j;
			u32 q = qid < EDMA_RSS_HASHED_QUEUES ?
				priv->rss_indir[qid % EDMA_RSS_QUEUES] :
				qid % priv->num_queues;

			val |= (priv->q[q].rxdesc & EDMA_QID2RID_RING_MASK) <<
			       (4 * j);
		}
		regmap_write(priv->regmap, EDMA_QID2RID_TABLE_MEM(i), val);
	}
}

static int edma_hw_init(struct edma_priv *priv)
{
	const struct edma_soc_data *soc = priv->soc;
	unsigned int i;
	int ret;
	u32 val;

	edma_hw_reset(priv);
	edma_hw_stop(priv);

	if (!netif_is_rxfh_configured(priv->netdev))
		for (i = 0; i < EDMA_RSS_QUEUES; i++)
			priv->rss_indir[i] =
				ethtool_rxfh_indir_default(i, priv->num_queues);
	edma_qid2rid_set(priv);

	ret = edma_rings_alloc(priv);
	if (ret)
		return ret;

	edma_configure_rings(priv);

	regmap_write(priv->regmap, EDMA_REG_RXDESC2FILL_MAP_0, 0);
	regmap_write(priv->regmap, EDMA_REG_RXDESC2FILL_MAP_1, 0);
	if (soc->txcmpl_ring != soc->txdesc_ring)
		for (i = 0; i < 3; i++)
			regmap_write(priv->regmap, EDMA_REG_TXDESC2CMPL_MAP(i),
				     0);

	for (i = 0; i < priv->num_queues; i++) {
		struct edma_queue *q = &priv->q[i];

		regmap_set_bits(priv->regmap, q->rxdesc >= 10 ?
				EDMA_REG_RXDESC2FILL_MAP_1 :
				EDMA_REG_RXDESC2FILL_MAP_0,
				(q->rxfill & 0x7) << ((q->rxdesc % 10) * 3));
		if (soc->txcmpl_ring != soc->txdesc_ring)
			regmap_set_bits(priv->regmap,
					EDMA_REG_TXDESC2CMPL_MAP(q->txdesc / 10),
					(q->txcmpl & 0x7) <<
					((q->txdesc % 10) * 3));
	}

	val = EDMA_DMAR_BURST_LEN_SET(soc->burst_enable) |
	      EDMA_DMAR_REQ_PRI_SET(0) | EDMA_DMAR_TXDATA_NUM_SET(31) |
	      EDMA_DMAR_TXDESC_NUM_SET(7) | EDMA_DMAR_RXFILL_NUM_SET(7);
	regmap_write(priv->regmap, EDMA_REG_DMAR_CTRL, val);

	if (soc->axiw_enable)
		regmap_set_bits(priv->regmap, EDMA_REG_AXIW_CTRL,
				EDMA_AXIW_MAX_WR_SIZE_EN);

	regmap_write(priv->regmap, EDMA_REG_MISC_INT_MASK, soc->misc_int_mask);

	regmap_write(priv->regmap, EDMA_REG_PORT_CTRL,
		     EDMA_PORT_PAD_EN | EDMA_PORT_EDMA_EN);

	edma_rings_enable(priv);

	return 0;
}

static void edma_get_ringparam(struct net_device *netdev,
			       struct ethtool_ringparam *ring,
			       struct kernel_ethtool_ringparam *kernel_ring,
			       struct netlink_ext_ack *extack)
{
	struct edma_priv *priv = netdev_priv(netdev);

	ring->tx_max_pending = EDMA_MAX_RING_SIZE;
	ring->rx_max_pending = EDMA_MAX_RING_SIZE;
	ring->tx_pending = priv->tx_ring_size;
	ring->rx_pending = priv->rx_ring_size;
}

static int edma_reconfigure(struct edma_priv *priv, int mtu, unsigned int nq,
			    u16 tx_size, u16 rx_size);

/* The core has already held the request to what get_ringparam calls the
 * maximum; the floor and the power of two are this driver's, and a transmit
 * ring shorter than the threshold it stops the queue at would never start it
 * again.
 */
static int edma_set_ringparam(struct net_device *netdev,
			      struct ethtool_ringparam *ring,
			      struct kernel_ethtool_ringparam *kernel_ring,
			      struct netlink_ext_ack *extack)
{
	struct edma_priv *priv = netdev_priv(netdev);

	if (!is_power_of_2(ring->tx_pending) ||
	    !is_power_of_2(ring->rx_pending)) {
		NL_SET_ERR_MSG_MOD(extack, "a ring index wraps by a mask, so a ring is a power of two");
		return -EINVAL;
	}

	if (ring->tx_pending < EDMA_MIN_RING_SIZE ||
	    ring->rx_pending < EDMA_MIN_RING_SIZE) {
		NL_SET_ERR_MSG_MOD(extack, "ring shorter than this driver's floor");
		return -EINVAL;
	}

	if (ring->tx_pending == priv->tx_ring_size &&
	    ring->rx_pending == priv->rx_ring_size)
		return 0;

	return edma_reconfigure(priv, netdev->mtu, priv->num_queues,
				ring->tx_pending, ring->rx_pending);
}

/* The rebuild asserts the block's reset line, so it is the DMA reset too. */
static int edma_reset(struct net_device *netdev, u32 *flags)
{
	struct edma_priv *priv = netdev_priv(netdev);
	int ret;

	if (!(*flags & ETH_RESET_DMA))
		return -EINVAL;

	ret = edma_reconfigure(priv, netdev->mtu, priv->num_queues,
			       priv->tx_ring_size, priv->rx_ring_size);
	if (!ret)
		*flags &= ~ETH_RESET_DMA;

	return ret;
}

/* A ring interrupts once it holds more frames than its threshold, and its
 * timer interrupts for fewer once they have waited that long. A threshold of
 * zero interrupts on every frame, which leaves the timer nothing to do.
 */
static u32 edma_mod_timer_us(struct edma_priv *priv, u16 ticks)
{
	return DIV_ROUND_CLOSEST_ULL((u64)ticks * EDMA_MOD_TIMER_CYCLES *
				     USEC_PER_SEC, priv->clk_rate);
}

static int edma_get_coalesce(struct net_device *netdev,
			     struct ethtool_coalesce *ec,
			     struct kernel_ethtool_coalesce *kernel_coal,
			     struct netlink_ext_ack *extack)
{
	struct edma_priv *priv = netdev_priv(netdev);

	ec->rx_coalesce_usecs = edma_mod_timer_us(priv, priv->rx_mod_timer);
	ec->tx_coalesce_usecs = edma_mod_timer_us(priv, priv->tx_mod_timer);
	ec->rx_max_coalesced_frames = priv->rx_ugt_thre + 1;
	ec->tx_max_coalesced_frames = priv->tx_ugt_thre + 1;
	ec->use_adaptive_rx_coalesce = priv->rx_adaptive;
	ec->use_adaptive_tx_coalesce = priv->tx_adaptive;

	return 0;
}

static int edma_set_coalesce(struct net_device *netdev,
			     struct ethtool_coalesce *ec,
			     struct kernel_ethtool_coalesce *kernel_coal,
			     struct netlink_ext_ack *extack)
{
	struct edma_priv *priv = netdev_priv(netdev);
	u64 rx_ticks, tx_ticks;
	unsigned int i;

	rx_ticks = DIV_ROUND_CLOSEST_ULL((u64)ec->rx_coalesce_usecs *
					 priv->clk_rate,
					 EDMA_MOD_TIMER_CYCLES * USEC_PER_SEC);
	tx_ticks = DIV_ROUND_CLOSEST_ULL((u64)ec->tx_coalesce_usecs *
					 priv->clk_rate,
					 EDMA_MOD_TIMER_CYCLES * USEC_PER_SEC);
	if (rx_ticks > EDMA_MOD_TIMER_MAX || tx_ticks > EDMA_MOD_TIMER_MAX) {
		NL_SET_ERR_MSG_MOD(extack, "longer than the moderation timer counts");
		return -EINVAL;
	}

	if (!ec->rx_max_coalesced_frames || !ec->tx_max_coalesced_frames ||
	    ec->rx_max_coalesced_frames > EDMA_UGT_THRE_MAX + 1 ||
	    ec->tx_max_coalesced_frames > EDMA_UGT_THRE_MAX + 1) {
		NL_SET_ERR_MSG_MOD(extack, "frames must be between 1 and 65536");
		return -EINVAL;
	}

	priv->rx_mod_timer = rx_ticks;
	priv->tx_mod_timer = tx_ticks;
	priv->rx_ugt_thre = ec->rx_max_coalesced_frames - 1;
	priv->tx_ugt_thre = ec->tx_max_coalesced_frames - 1;

	/* A ring that turns adaptive starts from the middle profile. One that
	 * turns fixed may still have a worker queued; it then writes the fixed
	 * pair, as the loop below does.
	 */
	for (i = 0; i < priv->num_queues; i++) {
		struct edma_queue *q = &priv->q[i];

		if (ec->use_adaptive_rx_coalesce && !priv->rx_adaptive)
			edma_dim_reset(&q->rx_dim);
		if (ec->use_adaptive_tx_coalesce && !priv->tx_adaptive)
			edma_dim_reset(&q->tx_dim);
	}
	/* Pairs with the acquire in edma_dim_sample(). */
	smp_store_release(&priv->rx_adaptive, ec->use_adaptive_rx_coalesce);
	/* And for the transmit side. */
	smp_store_release(&priv->tx_adaptive, ec->use_adaptive_tx_coalesce);

	for (i = 0; i < priv->num_queues; i++) {
		struct edma_queue *q = &priv->q[i];

		if (!priv->rx_adaptive)
			cancel_work_sync(&q->rx_dim.work);
		if (!priv->tx_adaptive)
			cancel_work_sync(&q->tx_dim.work);
		edma_rx_coal_write(q);
		edma_tx_coal_write(q);
	}

	return 0;
}

/* The registers the driver drives, in the order it configures them: the
 * global block, then each ring it owns and the interrupt that serves it. The
 * dump pairs every value with the offset it came from, so it reads without a
 * table on the other side. The misc status is left out, so that a dump cannot
 * take an error away from the handler.
 */
static int edma_get_regs_len(struct net_device *netdev)
{
	struct edma_priv *priv = netdev_priv(netdev);

	return (EDMA_REGS_GLOBAL + EDMA_REGS_QUEUE * priv->num_queues) * 2 *
	       sizeof(u32);
}

static u32 *edma_regs_dump(struct edma_priv *priv, const u32 *off, int n,
			   u32 *out)
{
	int i;

	for (i = 0; i < n; i++) {
		u32 val;

		regmap_read(priv->regmap, off[i], &val);
		*out++ = off[i];
		*out++ = val;
	}

	return out;
}

static void edma_get_regs(struct net_device *netdev,
			  struct ethtool_regs *regs, void *p)
{
	struct edma_priv *priv = netdev_priv(netdev);
	const struct edma_soc_data *soc = priv->soc;
	const u32 global[EDMA_REGS_GLOBAL] = {
		EDMA_REG_PORT_CTRL,
		EDMA_REG_DMAR_CTRL,
		EDMA_REG_AXIW_CTRL,
		EDMA_REG_MISC_INT_MASK,
	};
	u32 *out = p;
	unsigned int i;

	regs->version = 1;
	out = edma_regs_dump(priv, global, EDMA_REGS_GLOBAL, out);

	for (i = 0; i < priv->num_queues; i++) {
		const struct edma_queue *q = &priv->q[i];
		const u32 off[EDMA_REGS_QUEUE] = {
			EDMA_REG_TXDESC_BA(q->txdesc),
			EDMA_REG_TXDESC_PROD_IDX(q->txdesc),
			EDMA_REG_TXDESC_CONS_IDX(q->txdesc),
			EDMA_REG_TXDESC_RING_SIZE(q->txdesc),
			EDMA_REG_TXDESC_CTRL(q->txdesc),

			EDMA_REG_TXCMPL_BA(soc->txcmpl_base, q->txcmpl),
			EDMA_REG_TXCMPL_PROD_IDX(soc->txcmpl_base, q->txcmpl),
			EDMA_REG_TXCMPL_CONS_IDX(soc->txcmpl_base, q->txcmpl),
			EDMA_REG_TXCMPL_RING_SIZE(soc->txcmpl_base, q->txcmpl),
			EDMA_REG_TXCMPL_CTRL(soc->txcmpl_base, q->txcmpl),

			EDMA_REG_TX_INT_STAT(soc->tx_int_base, q->txcmpl),
			EDMA_REG_TX_INT_MASK(soc->tx_int_base, q->txcmpl),
			EDMA_REG_TX_MOD_TIMER(soc->tx_int_base, q->txcmpl),
			EDMA_REG_TX_INT_CTRL(soc->tx_int_base, q->txcmpl),

			EDMA_REG_RXFILL_BA(q->rxfill),
			EDMA_REG_RXFILL_PROD_IDX(q->rxfill),
			EDMA_REG_RXFILL_CONS_IDX(q->rxfill),
			EDMA_REG_RXFILL_RING_SIZE(q->rxfill),
			EDMA_REG_RXFILL_RING_EN(q->rxfill),
			EDMA_REG_RXFILL_INT_STAT(q->rxfill),
			EDMA_REG_RXFILL_INT_MASK(q->rxfill),

			EDMA_REG_RXDESC_BA(q->rxdesc),
			EDMA_REG_RXDESC_PROD_IDX(q->rxdesc),
			EDMA_REG_RXDESC_CONS_IDX(q->rxdesc),
			EDMA_REG_RXDESC_RING_SIZE(q->rxdesc),
			EDMA_REG_RXDESC_CTRL(q->rxdesc),
			EDMA_REG_RXDESC_INT_STAT(q->rxdesc),
			EDMA_REG_RXDESC_INT_MASK(q->rxdesc),
			EDMA_REG_RX_MOD_TIMER(q->rxdesc),
			EDMA_REG_RX_INT_CTRL(q->rxdesc),
		};

		out = edma_regs_dump(priv, off, EDMA_REGS_QUEUE, out);
	}
}

static const char edma_stat_names[][ETH_GSTRING_LEN] = {
	"rx_untracked_page",
	"rx_fifo_miss",
	"rx_bad_src_info",
	"rx_no_skb",
	"rx_no_tag",
	"rx_vp_unclaimed",
	"rx_split_frame",
	"rx_fill_starved",
	"rx_flow_single",
	"rx_flow_merged",
	"rx_flow_aggs",
	"rx_fwd_merged",
	"rx_fwd_aggs",
	"rx_gro_buf",
	"tx_desc_error",
	"tx_unnamed_frame",
	"tx_gso_frames",
	"tx_gso_segs",
	"tx_fraglist_split",
	"tx_fraglist_parts",
	"tx_gso_split",
	"tx_gso_parts",
	"tx_src_parked",
	"tx_src_drained",
	"tx_src_dropped",
	"tx_src_park_drv",
	"tx_src_park_stack",
	"tx_src_park_ring",
	"tx_src_park_order",
	"tx_src_split",
	"tx_src_split_segs",
	"tx_src_queued",
	"tx_src_busy",
	"misc_error",
};

static int edma_get_sset_count(struct net_device *netdev, int sset)
{
	if (sset != ETH_SS_STATS)
		return -EOPNOTSUPP;

	return ARRAY_SIZE(edma_stat_names) +
	       page_pool_ethtool_stats_get_count();
}

static void edma_get_strings(struct net_device *netdev, u32 sset, u8 *data)
{
	if (sset != ETH_SS_STATS)
		return;

	memcpy(data, edma_stat_names, sizeof(edma_stat_names));
	page_pool_ethtool_stats_get_strings(data + sizeof(edma_stat_names));
}

static void edma_get_ethtool_stats(struct net_device *netdev,
				   struct ethtool_stats *stats, u64 *data)
{
	struct edma_priv *priv = netdev_priv(netdev);
	unsigned int i, j;

	BUILD_BUG_ON(sizeof(struct edma_stats) + sizeof(priv->misc_error) !=
		     ARRAY_SIZE(edma_stat_names) * sizeof(u64));

	memset(data, 0, sizeof(struct edma_stats));
	for (i = 0; i < ARRAY_SIZE(priv->q); i++) {
		const u64 *s = (const u64 *)&priv->q[i].stats;

		for (j = 0; j < sizeof(struct edma_stats) / sizeof(u64); j++)
			data[j] += READ_ONCE(s[j]);
	}
	data[ARRAY_SIZE(edma_stat_names) - 1] = READ_ONCE(priv->misc_error);

	/* The pools' own counts, which say how often a buffer came back to
	 * the pool's cache, through its ring or not at all. They exist when
	 * the kernel counts them.
	 */
#ifdef CONFIG_PAGE_POOL_STATS
	{
		struct page_pool_stats ps = {};

		for (i = 0; i < priv->num_queues; i++)
			if (priv->q[i].page_pool)
				page_pool_get_stats(priv->q[i].page_pool, &ps);
		page_pool_ethtool_stats_get(data + ARRAY_SIZE(edma_stat_names),
					    &ps);
	}
#endif
}

/* One transmit and one receive queue per ring set, as many sets as the tree
 * names interrupts for.
 */
static void edma_get_channels(struct net_device *netdev,
			      struct ethtool_channels *ch)
{
	struct edma_priv *priv = netdev_priv(netdev);

	ch->max_combined = priv->max_queues;
	ch->combined_count = priv->num_queues;
}

static int edma_set_channels(struct net_device *netdev,
			     struct ethtool_channels *ch)
{
	struct edma_priv *priv = netdev_priv(netdev);

	if (ch->rx_count || ch->tx_count || !ch->combined_count)
		return -EINVAL;

	if (ch->combined_count == priv->num_queues)
		return 0;

	return edma_reconfigure(priv, netdev->mtu, ch->combined_count,
				priv->tx_ring_size, priv->rx_ring_size);
}

static u32 edma_get_rx_ring_count(struct net_device *netdev)
{
	struct edma_priv *priv = netdev_priv(netdev);

	return priv->num_queues;
}

static u32 edma_get_rxfh_indir_size(struct net_device *netdev)
{
	return EDMA_RSS_QUEUES;
}

static int edma_get_rxfh(struct net_device *netdev,
			 struct ethtool_rxfh_param *rxfh)
{
	struct edma_priv *priv = netdev_priv(netdev);
	unsigned int i;

	if (rxfh->indir)
		for (i = 0; i < EDMA_RSS_QUEUES; i++)
			rxfh->indir[i] = priv->rss_indir[i];

	return 0;
}

static int edma_set_rxfh(struct net_device *netdev,
			 struct ethtool_rxfh_param *rxfh,
			 struct netlink_ext_ack *extack)
{
	struct edma_priv *priv = netdev_priv(netdev);
	unsigned int i;

	if (rxfh->key || rxfh->hfunc != ETH_RSS_HASH_NO_CHANGE)
		return -EOPNOTSUPP;

	if (!rxfh->indir)
		return 0;

	for (i = 0; i < EDMA_RSS_QUEUES; i++)
		priv->rss_indir[i] = rxfh->indir[i];
	edma_qid2rid_set(priv);

	return 0;
}

static const struct ethtool_ops edma_ethtool_ops = {
	.supported_coalesce_params = ETHTOOL_COALESCE_USECS |
				     ETHTOOL_COALESCE_MAX_FRAMES |
				     ETHTOOL_COALESCE_USE_ADAPTIVE_RX |
				     ETHTOOL_COALESCE_USE_ADAPTIVE_TX,
	.get_coalesce = edma_get_coalesce,
	.set_coalesce = edma_set_coalesce,
	.get_sset_count = edma_get_sset_count,
	.get_strings = edma_get_strings,
	.get_ethtool_stats = edma_get_ethtool_stats,
	.get_link = ethtool_op_get_link,
	.get_ringparam = edma_get_ringparam,
	.set_ringparam = edma_set_ringparam,
	.get_regs_len = edma_get_regs_len,
	.get_regs = edma_get_regs,
	.get_channels = edma_get_channels,
	.set_channels = edma_set_channels,
	.get_rx_ring_count = edma_get_rx_ring_count,
	.get_rxfh_indir_size = edma_get_rxfh_indir_size,
	.get_rxfh = edma_get_rxfh,
	.set_rxfh = edma_set_rxfh,
	.reset = edma_reset,
};

/* The engine removes the C-tag when it writes a frame to the ring and the
 * poll learns of it only from the ring's strip state, so the state changes
 * only on rings that were reset and hold no frame: the rings are rebuilt,
 * and the frames on them are dropped. The rings come up enabled from probe
 * on, so they are rebuilt whether the conduit is up or not.
 */
static int edma_ndo_set_features(struct net_device *netdev,
				 netdev_features_t features)
{
	struct edma_priv *priv = netdev_priv(netdev);
	bool strip = features & NETIF_F_HW_VLAN_CTAG_RX;
	int ret;

	if (strip == priv->rx_ctag_strip)
		return 0;

	priv->rx_ctag_strip = strip;
	ret = edma_reconfigure(priv, netdev->mtu, priv->num_queues,
			       priv->tx_ring_size, priv->rx_ring_size);
	/* The features stay as they were. A ring rebuilt anyway carries its
	 * own state, and the next rebuild takes the old one again.
	 */
	if (ret)
		priv->rx_ctag_strip = !strip;

	return ret;
}

static int edma_ndo_open(struct net_device *netdev)
{
	struct edma_priv *priv = netdev_priv(netdev);
	unsigned int i;

	/* Every ring starts on the middle profile, whatever stop left. */
	for (i = 0; i < priv->num_queues; i++) {
		struct edma_queue *q = &priv->q[i];

		edma_dim_reset(&q->rx_dim);
		edma_dim_reset(&q->tx_dim);
		edma_rx_coal_write(q);
		edma_tx_coal_write(q);
	}

	for (i = 0; i < priv->num_queues; i++)
		napi_enable(&priv->q[i].napi);

	for (i = 0; i < priv->num_queues; i++) {
		struct netdev_queue *txq = netdev_get_tx_queue(netdev, i);

		__netif_tx_lock_bh(txq);
		priv->q[i].src_up = true;
		__netif_tx_unlock_bh(txq);
	}

	netif_tx_start_all_queues(netdev);
	for (i = 0; i < priv->num_queues; i++) {
		edma_tx_irq_unmask(&priv->q[i]);
		edma_rx_irq_unmask(&priv->q[i]);
	}

	/* The switch's qdiscs that stopped while the conduit was down go on. */
	local_bh_disable();
	for (i = 0; i < priv->num_queues; i++)
		edma_tx_ready(&priv->q[i]);
	local_bh_enable();

	return 0;
}

static int edma_ndo_stop(struct net_device *netdev)
{
	struct edma_priv *priv = netdev_priv(netdev);
	unsigned int i;

	for (i = 0; i < priv->num_queues; i++) {
		edma_tx_irq_mask(&priv->q[i]);
		edma_rx_irq_mask(&priv->q[i]);
	}
	netif_tx_stop_all_queues(netdev);
	for (i = 0; i < priv->num_queues; i++) {
		napi_disable(&priv->q[i].napi);
		cancel_work_sync(&priv->q[i].rx_dim.work);
		cancel_work_sync(&priv->q[i].tx_dim.work);
	}

	/* A source-port frame parked for a queue is not sent once the rings
	 * are gone, and none is parked once the queue says it is down, which
	 * it does under the lock a transmit parks under.
	 */
	for (i = 0; i < priv->num_queues; i++) {
		struct edma_queue *q = &priv->q[i];
		struct netdev_queue *txq = netdev_get_tx_queue(netdev, i);

		__netif_tx_lock_bh(txq);
		q->src_up = false;
		q->stats.tx_src_dropped += skb_queue_len(&q->src_backlog);
		skb_queue_purge(&q->src_backlog);
		q->src_backlog_desc = 0;
		__netif_tx_unlock_bh(txq);
	}

	return 0;
}

static int edma_ndo_change_mtu(struct net_device *netdev, int new_mtu);

/* A frame outside the bounds it may be described within is made linear
 * instead. The last buffer has no length floor, and the head grows by the
 * preheader before it is mapped, so neither is counted here.
 */
static bool edma_tx_needs_linearize(const struct sk_buff *skb)
{
	const struct sk_buff *seg = skb;
	bool short_prev = false;
	int i;

	if (edma_tx_ndesc(skb) > EDMA_TX_MAX_SEGS)
		return true;

	do {
		const struct skb_shared_info *si = skb_shinfo(seg);

		if (seg != skb && skb_headlen(seg)) {
			if (short_prev)
				return true;
			short_prev = skb_headlen(seg) < EDMA_TX_MIN_SEG;
		}

		for (i = 0; i < si->nr_frags; i++) {
			if (short_prev)
				return true;
			short_prev = skb_frag_size(&si->frags[i]) < EDMA_TX_MIN_SEG;
		}

		seg = seg == skb ? si->frag_list : seg->next;
	} while (seg);

	return false;
}

/* Whether TCP GSO frame @skb holds a single segment. tcp_gso_segment()
 * refuses to cut such a frame, and validate_xmit_skb() drops it on that
 * error, so it is never left to the stack to segment.
 */
static bool edma_tx_gso_one_seg(const struct sk_buff *skb)
{
	return (skb_shinfo(skb)->gso_type & (SKB_GSO_TCPV4 | SKB_GSO_TCPV6)) &&
	       skb_transport_header_was_set(skb) &&
	       skb->len - skb_tcp_all_headers(skb) <= skb_shinfo(skb)->gso_size;
}

/* Where the TCP header of a TCP GSO frame, a fraglist aggregate or one
 * edma_tx_splits() takes, starts, for headers at @noff in its head, or a
 * negative errno when its head holds no TCP header the engine can cut from.
 * Reads the head only.
 */
static int edma_tx_fraglist_thoff(const struct sk_buff *skb, unsigned int noff)
{
	u32 type = skb_shinfo(skb)->gso_type;
	unsigned int len = skb_headlen(skb);

	if (type & SKB_GSO_TCPV4) {
		const struct iphdr *iph = (const struct iphdr *)(skb->data + noff);

		if (len < noff + sizeof(*iph) || iph->version != 4 ||
		    iph->ihl < 5 || iph->protocol != IPPROTO_TCP)
			return -EOPNOTSUPP;
		noff += iph->ihl * 4;
	} else if (type & SKB_GSO_TCPV6) {
		const struct ipv6hdr *ip6h = (const struct ipv6hdr *)(skb->data + noff);

		if (len < noff + sizeof(*ip6h) || ip6h->version != 6 ||
		    ip6h->nexthdr != IPPROTO_TCP)
			return -EOPNOTSUPP;
		noff += sizeof(*ip6h);
	} else {
		return -EOPNOTSUPP;
	}

	if (len < noff + sizeof(struct tcphdr))
		return -EOPNOTSUPP;

	return noff;
}

/* A fraglist aggregate is the head, which has the headers of the first
 * segment, and one skb per further segment that holds the payload only, so it
 * is the byte stream the engine cuts at gso_size, as a TSO frame is: GRO took
 * each segment only with the next sequence number, the length of the first,
 * the same options and flags and an IP ID that goes up by one or stays
 * (tcp_gro_receive(), inet_gro_flush()). It differs in what the receive path
 * left in it: the segments were verified whole, so it is CHECKSUM_UNNECESSARY
 * with the first segment's checksum in the header, and the engine writes a
 * checksum only when asked, over what the header holds as the stack seeds a
 * TSO frame, the pseudo header of the whole length. Make it that frame. The IP
 * header is at @noff: behind the Ethernet header, and behind the QCA tag too
 * for a frame from a DSA port.
 *
 * Return: 0, or a negative errno with the frame as it was.
 */
static int edma_tx_fraglist(struct sk_buff *skb, unsigned int noff)
{
	u32 type = skb_shinfo(skb)->gso_type;
	struct tcphdr *th;
	int thoff, err;

	if (!(type & SKB_GSO_FRAGLIST))
		return 0;

	thoff = edma_tx_fraglist_thoff(skb, noff);
	if (thoff < 0)
		return thoff;

	/* The checksum field is written, so a head shared with a clone is
	 * copied first, and the headers are read again after it.
	 */
	err = skb_ensure_writable(skb, thoff + sizeof(*th));
	if (err)
		return err;

	th = (struct tcphdr *)(skb->data + thoff);
	if (type & SKB_GSO_TCPV4) {
		const struct iphdr *iph = (const struct iphdr *)(skb->data + noff);

		th->check = ~csum_tcpudp_magic(iph->saddr, iph->daddr,
					       skb->len - thoff, IPPROTO_TCP, 0);
	} else {
		const struct ipv6hdr *ip6h = (const struct ipv6hdr *)(skb->data + noff);

		th->check = ~csum_ipv6_magic(&ip6h->saddr, &ip6h->daddr,
					     skb->len - thoff, IPPROTO_TCP, 0);
	}

	skb->ip_summed = CHECKSUM_PARTIAL;
	skb->csum_level = 0;
	skb->csum_start = skb_headroom(skb) + thoff;
	skb->csum_offset = offsetof(struct tcphdr, check);
	skb_shinfo(skb)->gso_type = type & ~SKB_GSO_FRAGLIST;

	return 0;
}

/* Room on the ring for @ndesc descriptors from the producer index, in free
 * descriptors and in store slots, as edma_ring_xmit() asks of a frame. A
 * queue without it is stopped against the room it lacks, as there, so that
 * a completion that frees it starts the queue again.
 */
static bool edma_tx_reserve(struct edma_queue *q, struct netdev_queue *txq,
			    u16 ndesc)
{
	struct edma_ring *ring = &q->txdesc_ring;
	u16 mask = ring->count - 1;
	bool taken = false;
	u16 prod, cons, i;

	spin_lock(&q->tx_lock);
	prod = q->tx_prod;
	cons = q->tx_cons;
	if (((cons - prod - 1) & mask) < ndesc) {
		cons = edma_idx_read(q->priv, EDMA_REG_TXDESC_CONS_IDX(q->txdesc)) &
		       EDMA_TXDESC_CONS_IDX_MASK;
		q->tx_cons = cons;
	}

	for (i = 0; i < ndesc; i++)
		taken |= !!READ_ONCE(ring->skb_store[(prod + i) & mask]);

	if (!taken && ((cons - prod - 1) & mask) >= ndesc) {
		spin_unlock(&q->tx_lock);
		return true;
	}

	if (q->tx_kick)
		edma_tx_kick(q);
	netif_txq_try_stop(txq, taken ? 0 : edma_txdesc_free(q), ndesc);
	spin_unlock(&q->tx_lock);

	return false;
}

/* Descriptors the frames edma_tx_split() cuts GSO frame @skb into take: a
 * frag_list member joins the frame before it while that stays within
 * EDMA_TX_MAX_SEGS descriptors, else it starts a frame with a head of its own.
 */
static u16 edma_tx_split_ndesc(const struct sk_buff *skb)
{
	const struct sk_buff *seg;
	u16 n = skb_shinfo(skb)->nr_frags + 1, total = 0;

	skb_walk_frags(skb, seg) {
		u16 d = !!skb_headlen(seg) + skb_shinfo(seg)->nr_frags;

		if (n + d > EDMA_TX_MAX_SEGS) {
			total += n;
			n = 1 + skb_shinfo(seg)->nr_frags;
			continue;
		}
		n += d;
	}

	return total + n;
}

/* Whether TCP GSO frame @skb, too long for one frame because of its frag_list,
 * is sent as several by edma_xmit_split(), cut at the boundaries of its
 * members, each frame of fewer descriptors than a frame may take, and all of
 * them fitting on the ring at once, so that the queue can wait for room for
 * the whole frame. Two kinds are cut:
 *
 * - a frame list: each member carries its IP and TCP headers in front of its
 *   payload, as skb_gro_receive_list() leaves them;
 * - a frame of payload members, which GRO's skb_gro_receive() chains on the
 *   frag_list when their fragments no longer fit the head, as skb_segment()
 *   reads them: the head's headers describe the whole payload, and each frame
 *   cut from it gets them, set for the part of the stream it carries.
 *
 * The truesize of the members moves with them, so a frame a socket owns is
 * left to the stack, which accounts for it.
 */
static bool edma_tx_splits(struct edma_priv *priv, const struct sk_buff *skb)
{
	u16 ring = priv->q[skb_get_queue_mapping(skb)].txdesc_ring.count;
	const struct skb_shared_info *shinfo = skb_shinfo(skb);
	int min_hdr = sizeof(struct tcphdr);
	const struct sk_buff *seg;
	int thoff;

	if (!skb_is_gso(skb) || !skb_has_frag_list(skb) || skb->destructor ||
	    shinfo->gso_size < EDMA_TX_MIN_MSS ||
	    !skb_transport_header_was_set(skb) ||
	    shinfo->nr_frags + 1 >= EDMA_TX_MAX_SEGS)
		return false;

	thoff = edma_tx_fraglist_thoff(skb, skb_network_offset(skb));
	if (thoff < 0)
		return false;

	if (edma_tx_ndesc(skb) <= EDMA_TX_MAX_SEGS ||
	    edma_tx_split_ndesc(skb) > ring - EDMA_TX_RING_THRESH)
		return false;

	if (!(shinfo->gso_type & SKB_GSO_FRAGLIST)) {
		const struct tcphdr *th = (const struct tcphdr *)(skb->data + thoff);

		/* plain TCP segmentation, the headers in the head */
		if ((shinfo->gso_type & ~(SKB_GSO_TCPV4 | SKB_GSO_TCPV6 |
					  SKB_GSO_TCP_FIXEDID)) ||
		    th->doff < 5 || skb_headlen(skb) < thoff + th->doff * 4)
			return false;

		skb_walk_frags(skb, seg) {
			if (skb_has_frag_list(seg) || seg->destructor ||
			    skb_shinfo(seg)->nr_frags + 1 >= EDMA_TX_MAX_SEGS)
				return false;
		}

		return true;
	}

	min_hdr += shinfo->gso_type & SKB_GSO_TCPV6 ?
		   sizeof(struct ipv6hdr) : sizeof(struct iphdr);

	skb_walk_frags(skb, seg) {
		if (!skb_headlen(seg) ||
		    skb_shinfo(seg)->nr_frags + 1 >= EDMA_TX_MAX_SEGS ||
		    !skb_transport_header_was_set(seg) ||
		    -skb_network_offset(seg) < min_hdr)
			return false;
	}

	return true;
}

/* Gives frame list @skb of @segs segments, whose IP header is at @noff, the
 * IP length of what it holds; a list of one segment is that segment, with
 * the checksum it was received with.
 */
static void edma_tx_fraglist_end(struct sk_buff *skb, unsigned int noff,
				 u16 segs)
{
	if (skb_shinfo(skb)->gso_type & SKB_GSO_TCPV4) {
		struct iphdr *iph = (struct iphdr *)(skb->data + noff);
		__be16 len = htons(skb->len - noff);

		csum_replace2(&iph->check, iph->tot_len, len);
		iph->tot_len = len;
	} else {
		struct ipv6hdr *ip6h = (struct ipv6hdr *)(skb->data + noff);

		ip6h->payload_len = htons(skb->len - noff - sizeof(*ip6h));
	}

	if (segs > 1)
		skb_shinfo(skb)->gso_segs = segs;
	else
		skb_gso_reset(skb);
}

/* Where edma_tx_split() is in the stream of a frame of payload members: the
 * offsets of its TCP header and of its payload, the sequence number and IPv4
 * ID the next frame cut from it starts with, and the FIN and PSH of the whole,
 * which only its last frame carries.
 */
struct edma_tx_cut {
	unsigned int thoff;
	unsigned int hlen;
	u32 seq;
	u16 id;
	bool first;
	bool fin;
	bool psh;
};

/* Makes @skb, a frame cut from a frame of payload members whose IP header is
 * at @noff, the TSO frame of the stream it carries, as tcp_gso_segment() and
 * inet_gso_segment() make each segment from the headers of the whole: the
 * sequence number and IPv4 ID of its first segment (the ID stays for a
 * SKB_GSO_TCP_FIXEDID frame), its IP length, FIN and PSH only on the @last
 * frame, CWR only on the first, and the pseudo-header sum the engine finishes
 * the checksum of each segment from.
 */
static void edma_tx_cut_end(struct sk_buff *skb, unsigned int noff,
			    struct edma_tx_cut *cut, bool last)
{
	struct skb_shared_info *shinfo = skb_shinfo(skb);
	struct tcphdr *th = (struct tcphdr *)(skb->data + cut->thoff);
	unsigned int l4len = skb->len - cut->thoff;
	unsigned int payload = skb->len - cut->hlen;
	u16 segs = DIV_ROUND_UP(payload, shinfo->gso_size);

	th->seq = htonl(cut->seq);
	/* set, not cleared: each frame's header is copied from the first */
	th->fin = last && cut->fin;
	th->psh = last && cut->psh;
	if (!cut->first)
		th->cwr = 0;

	if (shinfo->gso_type & SKB_GSO_TCPV4) {
		struct iphdr *iph = (struct iphdr *)(skb->data + noff);
		__be16 len = htons(skb->len - noff);

		csum_replace2(&iph->check, iph->tot_len, len);
		iph->tot_len = len;
		if (!(shinfo->gso_type & SKB_GSO_TCP_FIXEDID)) {
			__be16 id = htons(cut->id);

			csum_replace2(&iph->check, iph->id, id);
			iph->id = id;
		}
		th->check = ~csum_tcpudp_magic(iph->saddr, iph->daddr, l4len,
					       IPPROTO_TCP, 0);
	} else {
		struct ipv6hdr *ip6h = (struct ipv6hdr *)(skb->data + noff);

		ip6h->payload_len = htons(skb->len - noff - sizeof(*ip6h));
		th->check = ~csum_ipv6_magic(&ip6h->saddr, &ip6h->daddr, l4len,
					     IPPROTO_TCP, 0);
	}

	skb->ip_summed = CHECKSUM_PARTIAL;
	skb->csum_level = 0;
	skb->csum_start = skb_headroom(skb) + cut->thoff;
	skb->csum_offset = offsetof(struct tcphdr, check);

	if (segs > 1)
		shinfo->gso_segs = segs;
	else
		skb_gso_reset(skb);

	cut->seq += payload;
	cut->id += segs;
	cut->first = false;
}

/* Cuts GSO frame @skb, which edma_tx_splits() takes and whose IP header is at
 * @noff behind the link-layer header and the QCA tag of a DSA frame, at the
 * boundaries of its frag_list members into frames of at most
 * EDMA_TX_MAX_SEGS descriptors each, chained on ->next in order, as
 * edma_tx_split_ndesc() counts them. A member that starts a frame is made its
 * head as skb_segment_list() makes a segment a frame, with the metadata of
 * @skb: a frame list's member gets the link-layer header of @skb in front of
 * its own IP and TCP header, and the frame stays a frame list, which
 * edma_tx_fraglist() makes a TSO frame; a payload member gets all headers of
 * @skb, which edma_tx_cut_end() sets for the part of the stream it starts.
 * Only a frame whose head and members are its own is cut.
 *
 * Return: 0, or -ENOMEM with @skb as it was.
 */
static int edma_tx_split(struct sk_buff *skb, unsigned int noff)
{
	struct sk_buff *head = skb, *seg, *next, *last = NULL;
	int nlen = skb_network_header_len(skb);
	unsigned int gso_type = skb_shinfo(skb)->gso_type;
	bool flist = gso_type & SKB_GSO_FRAGLIST;
	u16 gso_size = skb_shinfo(skb)->gso_size;
	u16 n = skb_shinfo(skb)->nr_frags + 1;
	struct edma_tx_cut cut = {};
	u16 segs = 1;

	if (!flist) {
		const struct tcphdr *th;

		cut.thoff = edma_tx_fraglist_thoff(skb, noff);
		th = (const struct tcphdr *)(skb->data + cut.thoff);
		cut.hlen = cut.thoff + th->doff * 4;
		cut.seq = ntohl(th->seq);
		cut.fin = th->fin;
		cut.psh = th->psh;
		if (gso_type & SKB_GSO_TCPV4)
			cut.id = ntohs(((struct iphdr *)(skb->data + noff))->id);
		cut.first = true;
	}

	/* Room for the copied header first, so that a failure leaves the
	 * frame as it was.
	 */
	skb_walk_frags(skb, seg) {
		u16 d = !!skb_headlen(seg) + skb_shinfo(seg)->nr_frags;

		if (n + d > EDMA_TX_MAX_SEGS) {
			if (skb_cow_head(seg, flist ?
					 noff - skb_network_offset(seg) :
					 cut.hlen))
				return -ENOMEM;
			n = 1 + skb_shinfo(seg)->nr_frags;
			continue;
		}
		n += d;
	}

	/* The head keeps only itself, and takes its members back below. */
	skb_walk_frags(skb, seg) {
		skb->len -= seg->len;
		skb->data_len -= seg->len;
		skb->truesize -= seg->truesize;
	}
	seg = skb_shinfo(skb)->frag_list;
	skb_shinfo(skb)->frag_list = NULL;

	n = skb_shinfo(skb)->nr_frags + 1;
	for (; seg; seg = next) {
		u16 d = !!skb_headlen(seg) + skb_shinfo(seg)->nr_frags;
		int len_diff;

		next = seg->next;
		seg->next = NULL;

		if (n + d > EDMA_TX_MAX_SEGS) {
			if (flist)
				edma_tx_fraglist_end(head, noff, segs);
			else
				edma_tx_cut_end(head, noff, &cut, false);

			skb_dst_drop(seg);
			nf_reset_ct(seg);
			skb_ext_reset(seg);
			if (flist) {
				__skb_push(seg, -skb_network_offset(seg));
				len_diff = skb_network_header_len(seg) - nlen;
				__skb_push(seg, noff);
			} else {
				len_diff = 0;
				__skb_push(seg, cut.hlen);
			}
			skb_copy_header(seg, skb);
			/* the GSO state of @skb, which ending a first part of
			 * one segment cleared
			 */
			skb_shinfo(seg)->gso_size = gso_size;
			skb_shinfo(seg)->gso_type = gso_type;
			skb_headers_offset_update(seg, skb_headroom(seg) -
						  skb_headroom(skb));
			seg->transport_header += len_diff;
			memcpy(seg->data, skb->data, flist ? noff : cut.hlen);

			head->next = seg;
			head = seg;
			last = NULL;
			n = 1 + skb_shinfo(seg)->nr_frags;
			segs = 1;
			continue;
		}

		if (last)
			last->next = seg;
		else
			skb_shinfo(head)->frag_list = seg;
		last = seg;
		head->len += seg->len;
		head->data_len += seg->len;
		head->truesize += seg->truesize;
		n += d;
		segs++;
	}
	if (flist)
		edma_tx_fraglist_end(head, noff, segs);
	else
		edma_tx_cut_end(head, noff, &cut, true);

	return 0;
}

/* Makes GSO frame @skb of payload members, shared with a clone as a packet tap
 * makes it, the driver's to cut: the head gets a header and shared info of its
 * own, and each member the clone also holds is replaced by a clone of it, so
 * that edma_tx_split() rewrites and relinks only what is the frame's. A member
 * whose data is shared keeps it; edma_tx_split() copies the header room it
 * writes, and the payload is only read.
 *
 * Return: 0, or -ENOMEM with a frame that is still whole.
 */
static int edma_tx_split_own(struct sk_buff *skb)
{
	struct sk_buff **pp, *seg, *c;

	if (skb_unclone(skb, GFP_ATOMIC))
		return -ENOMEM;

	for (pp = &skb_shinfo(skb)->frag_list; (seg = *pp); pp = &c->next) {
		c = seg;
		if (!skb_shared(seg))
			continue;
		c = skb_clone(seg, GFP_ATOMIC);
		if (!c)
			return -ENOMEM;
		c->next = seg->next;
		*pp = c;
		consume_skb(seg);
	}

	return 0;
}

/* A GRO aggregate on its frag_list can need more descriptors than a frame
 * may take; it is segmented in software rather than made linear, unless the
 * driver cuts it into frames itself (edma_tx_splits()). So is a GSO frame of
 * segments shorter than the engine cuts, which GRO builds of the size of the
 * first segment it took, and a fraglist aggregate edma_tx_fraglist() cannot
 * make a TSO frame.
 */
static netdev_features_t edma_ndo_features_check(struct sk_buff *skb,
						 struct net_device *netdev,
						 netdev_features_t features)
{
	if (skb_is_gso(skb) && !edma_tx_gso_one_seg(skb) &&
	    (skb_shinfo(skb)->gso_size < EDMA_TX_MIN_MSS ||
	     (edma_tx_needs_linearize(skb) &&
	      !edma_tx_splits(netdev_priv(netdev), skb)) ||
	     ((skb_shinfo(skb)->gso_type & SKB_GSO_FRAGLIST) &&
	      edma_tx_fraglist_thoff(skb, skb_network_offset(skb)) < 0)))
		features &= ~NETIF_F_GSO_MASK;

	return vlan_features_check(skb, features);
}

/* A frame refused before it reaches the ring may have been the last of a
 * batch whose earlier frames wait for their kick.
 */
static void edma_tx_flush(struct edma_queue *q)
{
	spin_lock(&q->tx_lock);
	if (q->tx_kick)
		edma_tx_kick(q);
	spin_unlock(&q->tx_lock);
}

/* The switch port a frame from DSA leaves by, out of the QCA tag the tagger
 * put behind its addresses: one port, the lowest named. Zero for a frame
 * not sent through the switch's ports, which the switch forwards itself.
 */
static u16 edma_tx_port(struct sk_buff *skb, struct net_device *netdev,
			bool *tagged)
{
	u16 hdr, ports;

	*tagged = false;
	if (!netdev_uses_dsa(netdev) || skb_headlen(skb) < ETH_HLEN + QCA_HDR_LEN)
		return 0;

	hdr = get_unaligned_be16(skb->data + 2 * ETH_ALEN);
	ports = FIELD_GET(QCA_HDR_XMIT_DP_BIT, hdr);
	if (FIELD_GET(QCA_HDR_XMIT_VERSION, hdr) != QCA_HDR_VERSION ||
	    !(hdr & QCA_HDR_XMIT_FROM_CPU) || !ports)
		return 0;

	*tagged = true;
	return (EDMA_DST_PORT_TYPE << 8) |
	       ((ffs(ports) - 1) & EDMA_DST_PORT_ID_MASK);
}

/* The switch inserts a C-tag behind an S-tag already in the frame and drops a
 * tag of the type the frame starts with, so on a tagged frame it is only given
 * an S-tag over a C-tag. Any other tag is put in here, at the end of a MAC
 * header of @mac_len: the features check cannot leave it to the stack, which
 * puts it in front of the QCA tag.
 */
static int edma_tx_vlan_push(struct sk_buff *skb, unsigned int mac_len)
{
	int ret;

	if (!skb_vlan_tag_present(skb) || !eth_type_vlan(skb->protocol) ||
	    (skb->vlan_proto == htons(ETH_P_8021AD) &&
	     skb->protocol == htons(ETH_P_8021Q)))
		return 0;

	ret = __vlan_insert_inner_tag(skb, skb->vlan_proto,
				      skb_vlan_tag_get(skb), mac_len);
	if (ret)
		return ret;

	skb->protocol = skb->vlan_proto;
	__vlan_hwaccel_clear_tag(skb);

	return 0;
}

static netdev_tx_t edma_xmit_frame(struct edma_queue *q, struct sk_buff *skb,
				   struct net_device *netdev, u16 src_info,
				   u16 dst_info, bool tagged)
{
	const struct edma_soc_data *soc = q->priv->soc;

	/* The features check leaves a GSO frame of one segment to the ring,
	 * as the stack would drop it. When its segment is shorter than the
	 * engine cuts, it is sent as the plain frame it is, its checksum still
	 * asked for.
	 */
	if (skb_is_gso(skb) && skb_shinfo(skb)->gso_size < EDMA_TX_MIN_MSS) {
		if (skb_unclone(skb, GFP_ATOMIC))
			goto drop;
		skb_gso_reset(skb);
	}

	/* A fraglist aggregate the stack left whole, which the features check
	 * let through only as one the engine can cut.
	 */
	if (skb_is_gso(skb) &&
	    edma_tx_fraglist(skb, skb_network_offset(skb)))
		goto drop;

	if (edma_tx_needs_linearize(skb) && skb_linearize(skb))
		goto drop;

	if (edma_tx_vlan_push(skb, ETH_HLEN + (tagged ? QCA_HDR_LEN : 0)))
		goto drop;

	/* skb_padto() zero-fills the tailroom but leaves the tail where it
	 * was, so advancing the length by hand puts skb->len past the data a
	 * later head reallocation copies: the pad would be reallocated
	 * uninitialised and transmitted. The tag comes off later, so it does
	 * not count towards the size.
	 */
	if (skb_put_padto(skb, soc->tx_min_size + (tagged ? QCA_HDR_LEN : 0))) {
		DEV_STATS_INC(netdev, tx_dropped);
		edma_tx_flush(q);
		return NETDEV_TX_OK;
	}

	/* Only the preheader is written in front of the frame, and the tag's
	 * bytes in it, so a clone whose header is released keeps its head.
	 */
	if (skb_cow_head(skb, netdev->needed_headroom))
		goto drop;

	return edma_ring_xmit(q, netdev, skb, src_info, dst_info, tagged);

drop:
	dev_kfree_skb_any(skb);
	DEV_STATS_INC(netdev, tx_dropped);
	edma_tx_flush(q);

	return NETDEV_TX_OK;
}

/* Sends GSO frame @skb, too long for one frame, as the frames edma_tx_split()
 * cuts it into, in order and with one doorbell, once the ring has room for
 * all of them: while it has not, the frame waits whole, as a frame the ring
 * refuses does.
 */
static netdev_tx_t edma_xmit_split(struct edma_queue *q, struct sk_buff *skb,
				   struct net_device *netdev, u16 src_info,
				   u16 dst_info, bool tagged)
{
	struct netdev_queue *txq = netdev_get_tx_queue(netdev, q->idx);
	bool more = netdev_xmit_more();
	bool flist = skb_shinfo(skb)->gso_type & SKB_GSO_FRAGLIST;
	struct sk_buff *next;
	u32 parts = 0;

	const struct sk_buff *seg;
	bool own = !skb_cloned(skb);

	if (!edma_tx_reserve(q, txq, edma_tx_split_ndesc(skb)))
		return NETDEV_TX_BUSY;

	/* A frame list shared with a clone, as a packet tap makes it, is cut
	 * into its segments in software instead, as the stack would have,
	 * which copies what it shares. They take no more descriptors than the
	 * list. A frame of payload members is made the driver's instead: cut
	 * by skb_segment(), it could take more descriptors than were reserved.
	 */
	skb_walk_frags(skb, seg)
		own &= !skb_shared(seg) && !skb_cloned(seg);
	if (!flist) {
		if (edma_tx_split_own(skb) ||
		    edma_tx_split(skb, skb_network_offset(skb))) {
			dev_kfree_skb_any(skb);
			DEV_STATS_INC(netdev, tx_dropped);
			edma_tx_flush(q);
			return NETDEV_TX_OK;
		}
	} else if (!own) {
		struct sk_buff *segs;

		segs = skb_gso_segment(skb, netdev->features & ~NETIF_F_GSO_MASK);
		if (IS_ERR_OR_NULL(segs)) {
			dev_kfree_skb_any(skb);
			DEV_STATS_INC(netdev, tx_dropped);
			edma_tx_flush(q);
			return NETDEV_TX_OK;
		}
		consume_skb(skb);
		skb = segs;
	} else if (edma_tx_split(skb, skb_network_offset(skb))) {
		dev_kfree_skb_any(skb);
		DEV_STATS_INC(netdev, tx_dropped);
		edma_tx_flush(q);
		return NETDEV_TX_OK;
	}

	for (; skb; skb = next) {
		next = skb->next;
		skb_mark_not_on_list(skb);
		netdev_xmit_set_more(next ? true : more);
		/* The room taken above holds every part, so none is refused;
		 * one that were would not be left behind its successors.
		 */
		if (edma_xmit_frame(q, skb, netdev, src_info, dst_info,
				    tagged) == NETDEV_TX_BUSY) {
			dev_kfree_skb_any(skb);
			DEV_STATS_INC(netdev, tx_dropped);
		}
		parts++;
	}
	netdev_xmit_set_more(more);

	if (!flist) {
		q->stats.tx_gso_split++;
		q->stats.tx_gso_parts += parts;
	} else if (own) {
		q->stats.tx_fraglist_split++;
		q->stats.tx_fraglist_parts += parts;
	}

	return NETDEV_TX_OK;
}

static netdev_tx_t edma_xmit(struct sk_buff *skb, struct net_device *netdev,
			     u16 src_info, u16 dst_info, bool tagged)
{
	struct edma_priv *priv = netdev_priv(netdev);
	struct edma_queue *q = &priv->q[skb_get_queue_mapping(skb)];

	if (skb->len < ETH_HLEN + (tagged ? QCA_HDR_LEN : 0)) {
		dev_kfree_skb_any(skb);
		DEV_STATS_INC(netdev, tx_dropped);
		edma_tx_flush(q);
		return NETDEV_TX_OK;
	}

	if (skb_is_gso(skb) && edma_tx_splits(priv, skb))
		return edma_xmit_split(q, skb, netdev, src_info, dst_info,
				       tagged);

	return edma_xmit_frame(q, skb, netdev, src_info, dst_info, tagged);
}

static netdev_tx_t edma_ndo_xmit(struct sk_buff *skb, struct net_device *netdev)
{
	bool tagged;
	u16 dst_info = edma_tx_port(skb, netdev, &tagged);

	return edma_xmit(skb, netdev, 0, dst_info, tagged);
}

/**
 * qca_edma_port_xmit - send a finished frame out of a switch port
 * @skb: the frame, untagged, on its transmit queue's mapping
 * @conduit: the EDMA conduit
 * @port: the switch port
 *
 * For the switch's driver, which knows the port without a tagger. Called
 * with the conduit's transmit queue locked, as its ndo_start_xmit is.
 *
 * Return: as ndo_start_xmit; NETDEV_TX_BUSY leaves @skb untouched.
 */
netdev_tx_t qca_edma_port_xmit(struct sk_buff *skb, struct net_device *conduit,
			       unsigned int port)
{
	return edma_xmit(skb, conduit, 0, (EDMA_DST_PORT_TYPE << 8) |
			 (port & EDMA_DST_PORT_ID_MASK), false);
}
EXPORT_SYMBOL_GPL(qca_edma_port_xmit);

static const struct net_device_ops edma_netdev_ops;

/**
 * qca_edma_port_xmit_ready - whether a transmit queue takes frames again
 * @conduit: the EDMA conduit
 * @queue: the transmit queue
 *
 * For the switch's driver, whose qdisc stops its own queue when the conduit's
 * refuses a frame: it looks here once it has stopped, and goes on at once
 * when the room came meanwhile; otherwise its tx_wake op is called once the
 * queue has room. A source-port frame waiting for room counts as no room.
 *
 * Return: true when @queue is running and no frame waits for it, or when
 * @conduit is not an EDMA conduit.
 */
bool qca_edma_port_xmit_ready(struct net_device *conduit, unsigned int queue)
{
	struct edma_priv *priv;

	if (conduit->netdev_ops != &edma_netdev_ops)
		return true;
	priv = netdev_priv(conduit);

	return edma_tx_room(&priv->q[queue % priv->num_queues]);
}
EXPORT_SYMBOL_GPL(qca_edma_port_xmit_ready);

/**
 * qca_edma_port_flush - hand the engine the frames held back for more
 * @conduit: the EDMA conduit
 * @queue: the transmit queue qca_edma_port_xmit() was called on
 *
 * A frame sent while netdev_xmit_more() said that more would follow waits
 * in the ring for the doorbell of the next one. A caller whose batch ends
 * without such a frame, or with one it did not send here, rings it here.
 */
void qca_edma_port_flush(struct net_device *conduit, unsigned int queue)
{
	struct edma_priv *priv;

	if (conduit->netdev_ops != &edma_netdev_ops)
		return;
	priv = netdev_priv(conduit);
	edma_tx_flush(&priv->q[queue % priv->num_queues]);
}
EXPORT_SYMBOL_GPL(qca_edma_port_flush);

/* What a parked frame needs to be sent later, kept in its control buffer: the
 * frame is the driver's from the moment it is parked.
 */
struct edma_src_cb {
	u16 ndesc;
	u16 src_info;
};

static struct edma_src_cb *edma_src_cb(struct sk_buff *skb)
{
	BUILD_BUG_ON(sizeof(struct edma_src_cb) > sizeof(skb->cb));

	return (struct edma_src_cb *)skb->cb;
}

/* Sends the parked frames, oldest first, for as long as the queue takes them.
 * Called with the queue's transmit lock held. A frame the ring refuses stays
 * at the head, so nothing behind it overtakes it.
 */
static void edma_src_drain_locked(struct edma_queue *q,
				  struct netdev_queue *txq)
{
	struct net_device *netdev = q->priv->netdev;
	struct sk_buff *skb;

	while (!netif_xmit_frozen_or_stopped(txq) &&
	       (skb = __skb_dequeue(&q->src_backlog))) {
		struct edma_src_cb cb = *edma_src_cb(skb);

		q->src_backlog_desc -= cb.ndesc;
		/* The doorbell rings once, for the last frame of the run. */
		netdev_xmit_set_more(!skb_queue_empty(&q->src_backlog));
		if (edma_xmit(skb, netdev, cb.src_info, 0, false) ==
		    NETDEV_TX_BUSY) {
			__skb_queue_head(&q->src_backlog, skb);
			q->src_backlog_desc += cb.ndesc;
			break;
		}
		q->stats.tx_src_drained++;
	}
	netdev_xmit_set_more(false);
}

/* The completion's side of the same: takes the lock a transmit would. */
static void edma_src_drain(struct edma_queue *q)
{
	struct netdev_queue *txq = netdev_get_tx_queue(q->priv->netdev, q->idx);

	__netif_tx_lock(txq, smp_processor_id());
	edma_src_drain_locked(q, txq);
	__netif_tx_unlock(txq);
}

/* The backlog holds the frames that arrive while the queue is stopped. It
 * stops for its ring, when every descriptor is in use, or for the byte limit
 * of the stack, when the bytes in flight reach it; either ends when the
 * frames in flight complete, and they hold at most one ring of descriptors.
 * What arrives meanwhile is of the same order, and a stop for the byte limit
 * can follow one for the ring at once, so two rings are kept. The count is
 * in descriptors because a frame takes one per fragment, and an aggregate
 * takes up to EDMA_TX_MAX_SEGS of a ring of 128 by default, so a ring alone
 * holds a handful of them. The bound stays one of the ring's size, at most
 * 2 * EDMA_MAX_RING_SIZE descriptors of a queue, and with the default ring
 * 256.
 */
#define EDMA_SRC_BACKLOG_RINGS	2

/* Sends one frame of qca_edma_src_xmit() with the queue's transmit lock held:
 * behind the frames already waiting, or parked when the ring, the stop or
 * those frames hold it back.
 */
static int edma_src_send_locked(struct edma_queue *q, struct netdev_queue *txq,
				struct sk_buff *skb, u16 src_info)
{
	struct net_device *conduit = q->priv->netdev;
	struct edma_priv *priv = q->priv;
	bool drv, stack;
	u16 ndesc;

	/* Frames already waiting go first. */
	edma_src_drain_locked(q, txq);

	drv = netif_tx_queue_stopped(txq);
	stack = test_bit(__QUEUE_STATE_STACK_XOFF, &txq->state);
	skb_set_queue_mapping(skb, q->idx);
	skb->dev = conduit;

	if (skb_queue_empty(&q->src_backlog) &&
	    !netif_xmit_frozen_or_stopped(txq) &&
	    edma_xmit(skb, conduit, src_info, 0, false) != NETDEV_TX_BUSY)
		return QCA_EDMA_SRC_SENT;

	/* The stop says why, or the ring refused, or the frames ahead. */
	if (drv)
		q->stats.tx_src_park_drv++;
	if (stack)
		q->stats.tx_src_park_stack++;
	if (!drv && !stack) {
		if (skb_queue_empty(&q->src_backlog))
			q->stats.tx_src_park_ring++;
		else
			q->stats.tx_src_park_order++;
	}

	ndesc = edma_tx_ndesc(skb);
	if (q->src_backlog_desc + ndesc >
	    EDMA_SRC_BACKLOG_RINGS * priv->tx_ring_size) {
		kfree_skb(skb);
		q->stats.tx_src_dropped++;
		DEV_STATS_INC(conduit, tx_dropped);
		return QCA_EDMA_SRC_DROPPED;
	}

	edma_src_cb(skb)->ndesc = ndesc;
	edma_src_cb(skb)->src_info = src_info;
	q->src_backlog_desc += ndesc;
	__skb_queue_tail(&q->src_backlog, skb);
	q->stats.tx_src_parked++;

	/* A completion that woke the queue before the frame was queued found
	 * the backlog empty and left it, so the queue is looked at again.
	 */
	smp_mb();
	edma_src_drain_locked(q, txq);

	return QCA_EDMA_SRC_PARKED;
}

/* Where the TCP header of a frame with its Ethernet header at skb->data is,
 * for the segmentation to find it, which the receive path did not set for a
 * frame taken before the stack: the offsets of the headers the hook admits.
 */
static int edma_src_set_headers(struct sk_buff *skb)
{
	unsigned int thoff;

	skb_reset_mac_header(skb);
	skb_set_network_header(skb, ETH_HLEN);
	skb_reset_mac_len(skb);

	if (skb->protocol == htons(ETH_P_IP)) {
		const struct iphdr *iph;

		if (!pskb_may_pull(skb, ETH_HLEN + sizeof(*iph)))
			return -EOPNOTSUPP;
		iph = (const struct iphdr *)(skb->data + ETH_HLEN);
		if (iph->version != 4 || iph->ihl < 5 ||
		    iph->protocol != IPPROTO_TCP)
			return -EOPNOTSUPP;
		thoff = ETH_HLEN + iph->ihl * 4;
	} else if (skb->protocol == htons(ETH_P_IPV6)) {
		const struct ipv6hdr *ip6h;

		if (!pskb_may_pull(skb, ETH_HLEN + sizeof(*ip6h)))
			return -EOPNOTSUPP;
		ip6h = (const struct ipv6hdr *)(skb->data + ETH_HLEN);
		if (ip6h->version != 6 || ip6h->nexthdr != IPPROTO_TCP)
			return -EOPNOTSUPP;
		thoff = ETH_HLEN + sizeof(*ip6h);
	} else {
		return -EOPNOTSUPP;
	}

	skb_set_transport_header(skb, thoff);

	return 0;
}

/**
 * qca_edma_src_xmit - hand a finished frame to the switch as received on a port
 * @skb: the frame, untagged, with skb->data at its Ethernet header
 * @conduit: the EDMA conduit
 * @port: the port number the switch takes the frame as coming from
 *
 * The descriptor carries @port as its source and no destination, so the
 * switch looks the frame up as it would one received on @port instead of one
 * from the CPU. The frame goes out on the transmit ring of the set the
 * calling CPU's transmit queue maps to, under that queue's lock, as the
 * conduit's own transmit would send it. For BH context.
 *
 * A frame the queue cannot take now, because its ring is full or the queue is
 * stopped for the ring or for its byte limit, waits in a backlog of that
 * queue, as long as two rings, and goes out, in order and ahead of later
 * frames, when a completion makes room. Sending it another way instead would
 * put it behind the frames the switch is still forwarding. A frame that finds
 * the backlog full is dropped, as a full qdisc drops one.
 *
 * A GSO frame goes to the engine as one frame, which cuts it into segments.
 * A fraglist aggregate is made a frame the engine can cut first, as
 * edma_tx_fraglist() says. One too long for a frame because of its frag_list
 * goes as the several frames edma_tx_splits() says. Any other GSO frame the
 * engine cannot take whole is cut into its segments here, as the stack would
 * before a device without GSO, and the segments are sent one after the other
 * under the queue's lock, so they keep their order and nothing of the flow is
 * sent another way.
 *
 * Return: %QCA_EDMA_SRC_SENT when the frame is on the ring,
 * %QCA_EDMA_SRC_PARKED when it, or a segment of it, waits and
 * %QCA_EDMA_SRC_DROPPED when it, or a segment of it, was freed for want of
 * room or memory. -ENETDOWN when the conduit is not running and -ENODEV when
 * it is not an EDMA conduit leave the frame the caller's, with its contents
 * unchanged, to send another way.
 */
int qca_edma_src_xmit(struct sk_buff *skb, struct net_device *conduit,
		      unsigned int port)
{
	u16 src_info = (EDMA_DST_PORT_TYPE << 8) | (port & EDMA_SRC_PORT_MASK);
	struct sk_buff *segs = NULL, *next;
	struct edma_priv *priv;
	struct netdev_queue *txq;
	struct edma_queue *q;
	int rc = QCA_EDMA_SRC_SENT, one;
	u16 qi, nsegs = 0;

	if (unlikely(conduit->netdev_ops != &edma_netdev_ops))
		return -ENODEV;
	if (unlikely(!netif_running(conduit) ||
		     !netif_device_present(conduit)))
		return -ENETDOWN;

	priv = netdev_priv(conduit);
	qi = smp_processor_id() % conduit->real_num_tx_queues;
	q = &priv->q[qi];
	txq = netdev_get_tx_queue(conduit, qi);

	/* The frame is changed from here on, so the queue is checked first;
	 * it is checked again under its lock.
	 */
	if (unlikely(!READ_ONCE(q->src_up)))
		return -ENETDOWN;

	if (skb_is_gso(skb)) {
		int err = -EOPNOTSUPP;

		if (skb_shinfo(skb)->gso_size >= EDMA_TX_MIN_MSS &&
		    !edma_tx_needs_linearize(skb))
			err = edma_tx_fraglist(skb, ETH_HLEN);
		if (err == -EOPNOTSUPP) {
			netdev_features_t features = conduit->features &
						     ~NETIF_F_GSO_MASK;

			skb->dev = conduit;
			skb_set_queue_mapping(skb, qi);
			err = edma_src_set_headers(skb);
			/* A frame of one segment goes out as it is, and so
			 * does one edma_xmit() cuts into frames itself.
			 */
			if (!err && !edma_tx_gso_one_seg(skb) &&
			    !edma_tx_splits(priv, skb)) {
				segs = skb_gso_segment(skb, features);
				if (IS_ERR(segs)) {
					err = PTR_ERR(segs);
					segs = NULL;
				} else if (segs) {
					consume_skb(skb);
				}
			}
		}
		if (err) {
			kfree_skb(skb);
			__netif_tx_lock(txq, smp_processor_id());
			q->stats.tx_src_dropped++;
			__netif_tx_unlock(txq);
			DEV_STATS_INC(conduit, tx_dropped);
			return QCA_EDMA_SRC_DROPPED;
		}
	}

	__netif_tx_lock(txq, smp_processor_id());
	if (unlikely(!q->src_up)) {
		/* Stopped meanwhile: the frame is changed, so it goes with
		 * the queue's backlog.
		 */
		q->stats.tx_src_dropped++;
		__netif_tx_unlock(txq);
		if (segs)
			kfree_skb_list(segs);
		else
			kfree_skb(skb);
		DEV_STATS_INC(conduit, tx_dropped);
		return QCA_EDMA_SRC_DROPPED;
	}

	if (!segs) {
		rc = edma_src_send_locked(q, txq, skb, src_info);
		goto out;
	}

	for (; segs; segs = next) {
		next = segs->next;
		skb_mark_not_on_list(segs);
		one = edma_src_send_locked(q, txq, segs, src_info);
		if (one > rc)
			rc = one;
		nsegs++;
	}
	q->stats.tx_src_split++;
	q->stats.tx_src_split_segs += nsegs;

out:
	__netif_tx_unlock(txq);
	return rc;
}
EXPORT_SYMBOL_GPL(qca_edma_src_xmit);

/**
 * qca_edma_src_port_xmit - hand a frame a qdisc let go to the switch as
 *	received on a port
 * @skb: the frame, untagged, with skb->data at its Ethernet header and on its
 *	transmit queue's mapping
 * @conduit: the EDMA conduit
 * @port: the port number the switch takes the frame as coming from
 *
 * As qca_edma_src_xmit(), the descriptor names @port as the source and no
 * destination, so the switch looks the frame up as one received on @port.
 * This one is for a qdisc of the switch's driver, which keeps the frame
 * while the ring has no room for it: called with the conduit's transmit
 * queue locked, as qca_edma_port_xmit() is, it never parks. A ring that has
 * no room, a stopped queue, or source-port frames already waiting there for
 * room refuse the frame and leave it with the caller, a frame it can offer
 * again, so that it stays in the qdisc and nothing queues behind it, and it
 * does not pass the frames that wait. A GSO frame goes as the conduit's own
 * transmit sends one.
 *
 * Return: as ndo_start_xmit; NETDEV_TX_BUSY leaves @skb the caller's,
 * NETDEV_TX_OK means it is on the ring or, when the queue is down, freed.
 */
netdev_tx_t qca_edma_src_port_xmit(struct sk_buff *skb,
				   struct net_device *conduit,
				   unsigned int port)
{
	u16 src_info = (EDMA_DST_PORT_TYPE << 8) | (port & EDMA_SRC_PORT_MASK);
	struct edma_priv *priv = netdev_priv(conduit);
	struct edma_queue *q = &priv->q[skb_get_queue_mapping(skb)];
	struct netdev_queue *txq = netdev_get_tx_queue(conduit, q->idx);
	netdev_tx_t rc;

	/* The queue went down under the lock held here: its backlog is gone
	 * and the frame goes with it.
	 */
	if (unlikely(!q->src_up)) {
		q->stats.tx_src_dropped++;
		DEV_STATS_INC(conduit, tx_dropped);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	if (!skb_queue_empty(&q->src_backlog) ||
	    netif_xmit_frozen_or_stopped(txq)) {
		q->stats.tx_src_busy++;
		return NETDEV_TX_BUSY;
	}

	rc = edma_xmit(skb, conduit, src_info, 0, false);
	if (rc == NETDEV_TX_BUSY)
		q->stats.tx_src_busy++;
	else
		q->stats.tx_src_queued++;

	return rc;
}
EXPORT_SYMBOL_GPL(qca_edma_src_port_xmit);

/**
 * qca_edma_src_stats - sum what the source-port transmits did, over all queues
 * @conduit: the EDMA conduit
 * @st: filled in, zero when @conduit is not an EDMA conduit
 */
void qca_edma_src_stats(struct net_device *conduit,
			struct qca_edma_src_stats *st)
{
	struct edma_priv *priv;
	unsigned int i;

	memset(st, 0, sizeof(*st));
	if (conduit->netdev_ops != &edma_netdev_ops)
		return;

	priv = netdev_priv(conduit);
	for (i = 0; i < ARRAY_SIZE(priv->q); i++) {
		const struct edma_stats *s = &priv->q[i].stats;

		st->parked += READ_ONCE(s->tx_src_parked);
		st->drained += READ_ONCE(s->tx_src_drained);
		st->dropped += READ_ONCE(s->tx_src_dropped);
		st->park_drv += READ_ONCE(s->tx_src_park_drv);
		st->park_stack += READ_ONCE(s->tx_src_park_stack);
		st->park_ring += READ_ONCE(s->tx_src_park_ring);
		st->park_order += READ_ONCE(s->tx_src_park_order);
		st->split += READ_ONCE(s->tx_src_split);
		st->split_segs += READ_ONCE(s->tx_src_split_segs);
		st->queued += READ_ONCE(s->tx_src_queued);
		st->busy += READ_ONCE(s->tx_src_busy);
	}
}
EXPORT_SYMBOL_GPL(qca_edma_src_stats);

/**
 * qca_edma_switch_register - bind the switch behind an EDMA conduit
 * @conduit: the conduit
 * @ds: the switch
 * @ops: what it provides
 *
 * Return: 0, or -ENODEV when @conduit is not an EDMA netdev.
 */
int qca_edma_switch_register(struct net_device *conduit, struct dsa_switch *ds,
			     const struct qca_edma_switch_ops *ops)
{
	struct edma_priv *priv;

	if (conduit->netdev_ops != &edma_netdev_ops)
		return -ENODEV;
	priv = netdev_priv(conduit);
	WRITE_ONCE(priv->sw_ds, ds);
	/* pairs with the acquire in edma_sw_ops() */
	smp_store_release(&priv->sw_ops, ops);

	return 0;
}
EXPORT_SYMBOL_GPL(qca_edma_switch_register);

/**
 * qca_edma_switch_unregister - unbind the switch behind an EDMA conduit
 * @conduit: the conduit
 *
 * Waits until no receive path still calls into the switch.
 */
void qca_edma_switch_unregister(struct net_device *conduit)
{
	struct edma_priv *priv;

	if (conduit->netdev_ops != &edma_netdev_ops)
		return;
	priv = netdev_priv(conduit);
	WRITE_ONCE(priv->sw_ops, NULL);
	synchronize_net();
	WRITE_ONCE(priv->sw_ds, NULL);
}
EXPORT_SYMBOL_GPL(qca_edma_switch_unregister);

/* The flow engine is the switch's, so a flowtable bound to one of its user
 * ports, which DSA hands to the conduit, goes on to the switch.
 */
static int edma_ndo_setup_tc(struct net_device *netdev,
			     enum tc_setup_type type, void *type_data)
{
	struct edma_priv *priv = netdev_priv(netdev);
	struct dsa_switch *ds;

	/* DSA has dsa_ptr unset while the ports come and go. */
	ds = READ_ONCE(priv->sw_ds);
	if (type != TC_SETUP_FT || !ds || !ds->ops->port_setup_tc)
		return -EOPNOTSUPP;

	return ds->ops->port_setup_tc(ds, 0, type, type_data);
}

static const struct net_device_ops edma_netdev_ops = {
	.ndo_open = edma_ndo_open,
	.ndo_stop = edma_ndo_stop,
	.ndo_start_xmit = edma_ndo_xmit,
	.ndo_features_check = edma_ndo_features_check,
	.ndo_set_features = edma_ndo_set_features,
	.ndo_change_mtu = edma_ndo_change_mtu,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_get_stats64 = dev_get_tstats64,
	.ndo_setup_tc = edma_ndo_setup_tc,
};

/* The first ring set's three interrupts come before the misc one, and every
 * further set's three follow it, so a tree that names one set describes the
 * same hardware as before.
 */
static int edma_irq_index(unsigned int queue, unsigned int which)
{
	return queue ? EDMA_IRQS_PER_QUEUE + 1 +
		       (queue - 1) * EDMA_IRQS_PER_QUEUE + which : which;
}

/* The interrupts are freed by devres, which leaves the hints to the driver. */
static void edma_irq_hint_clear(void *data)
{
	struct edma_queue *q = data;

	irq_update_affinity_hint(q->txcmpl_irq, NULL);
	irq_update_affinity_hint(q->rxfill_irq, NULL);
	irq_update_affinity_hint(q->rxdesc_irq, NULL);
}

static int edma_irq_init(struct edma_priv *priv)
{
	struct platform_device *pdev = priv->pdev;
	struct device *dev = &pdev->dev;
	unsigned int i;
	int ret;

	priv->misc_irq = platform_get_irq(pdev, EDMA_IRQS_PER_QUEUE);
	if (priv->misc_irq < 0)
		return priv->misc_irq;

	ret = devm_request_irq(dev, priv->misc_irq, edma_misc_irq_handle, 0,
			       "edma_misc", priv);
	if (ret)
		return ret;

	for (i = 0; i < priv->num_queues; i++) {
		struct edma_queue *q = &priv->q[i];
		const struct cpumask *cpu = cpumask_of(i % num_possible_cpus());

		q->txcmpl_irq = platform_get_irq(pdev, edma_irq_index(i, 0));
		if (q->txcmpl_irq < 0)
			return q->txcmpl_irq;

		q->rxfill_irq = platform_get_irq(pdev, edma_irq_index(i, 1));
		if (q->rxfill_irq < 0)
			return q->rxfill_irq;

		q->rxdesc_irq = platform_get_irq(pdev, edma_irq_index(i, 2));
		if (q->rxdesc_irq < 0)
			return q->rxdesc_irq;

		ret = devm_request_irq(dev, q->txcmpl_irq, edma_tx_irq_handle,
				       0, devm_kasprintf(dev, GFP_KERNEL,
							 "edma_txcmpl%u", i),
				       q);
		if (ret)
			return ret;

		ret = devm_request_irq(dev, q->rxfill_irq, edma_rx_irq_handle,
				       0, devm_kasprintf(dev, GFP_KERNEL,
							 "edma_rxfill%u", i),
				       q);
		if (ret)
			return ret;

		ret = devm_request_irq(dev, q->rxdesc_irq, edma_rx_irq_handle,
				       0, devm_kasprintf(dev, GFP_KERNEL,
							 "edma_rxdesc%u", i),
				       q);
		if (ret)
			return ret;

		irq_set_affinity_and_hint(q->txcmpl_irq, cpu);
		irq_set_affinity_and_hint(q->rxfill_irq, cpu);
		irq_set_affinity_and_hint(q->rxdesc_irq, cpu);

		ret = devm_add_action_or_reset(dev, edma_irq_hint_clear, q);
		if (ret)
			return ret;
	}

	return 0;
}

/* The longest frame the ports admit, preheader included. The page pool only
 * syncs this much for the device, so a longer frame the PPE still redirects to
 * the CPU may land on stale lines past it and is dropped.
 */
static u32 edma_rx_frame_len(int mtu)
{
	return EDMA_RX_PREHDR_SIZE + mtu + ETH_HLEN + 2 * VLAN_HLEN;
}

/* The memory a receive buffer takes: headroom, the longest frame and the
 * shared info the skb is built with. One that fits half a page is a fragment
 * of a page, one that does not takes whole pages.
 */
static u32 edma_rx_truesize(int mtu)
{
	u32 need = NET_SKB_PAD + edma_rx_frame_len(mtu) +
		   SKB_DATA_ALIGN(sizeof(struct skb_shared_info));

	if (need <= EDMA_RX_FRAG_SIZE)
		return EDMA_RX_FRAG_SIZE;

	return PAGE_SIZE << get_order(need);
}

static u32 edma_rx_buffer_size(u32 truesize)
{
	return truesize - NET_SKB_PAD -
	       SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
}

/* The pool syncs, for the device, from the start of the first buffer's
 * preheader to the end of the last buffer's longest frame, as a page comes
 * back from its last user.
 */
static u32 edma_rx_sync_span(u32 truesize, u32 frame_len)
{
	u32 order_size = PAGE_SIZE << get_order(truesize);

	return order_size - truesize + frame_len;
}

static struct page_pool *edma_page_pool_create(struct edma_priv *priv,
					       u32 truesize, u32 frame_len,
					       u16 size,
					       struct napi_struct *napi)
{
	struct page_pool_params pp = {
		.order     = get_order(truesize),
		.pool_size = size,
		.nid       = NUMA_NO_NODE,
		.dev       = &priv->pdev->dev,
		.dma_dir   = DMA_FROM_DEVICE,
		.offset    = NET_SKB_PAD,
		.max_len   = edma_rx_sync_span(truesize, frame_len),
		.flags     = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		.napi      = napi,
	};

	return page_pool_create(&pp);
}

static void edma_page_pools_destroy(struct page_pool **pools, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		page_pool_destroy(pools[i]);
}

static int edma_page_pools_create(struct edma_priv *priv, int mtu, u32 truesize,
				  u16 size, struct page_pool **pools,
				  unsigned int n)
{
	unsigned int i;

	memset(pools, 0, EDMA_MAX_QUEUES * sizeof(*pools));
	for (i = 0; i < n; i++) {
		pools[i] = edma_page_pool_create(priv, truesize,
						 edma_rx_frame_len(mtu), size,
						 &priv->q[i].napi);
		if (IS_ERR(pools[i])) {
			int ret = PTR_ERR(pools[i]);

			while (i--)
				page_pool_destroy(pools[i]);
			return ret;
		}
	}

	return 0;
}

static void edma_page_pools_swap(struct edma_priv *priv,
				 struct page_pool **pools)
{
	unsigned int i;

	for (i = 0; i < EDMA_MAX_QUEUES; i++)
		swap(priv->q[i].page_pool, pools[i]);
}

static void edma_set_xps(struct edma_priv *priv)
{
	unsigned int i;

	for (i = 0; i < priv->num_queues; i++)
		netif_set_xps_queue(priv->netdev,
				    cpumask_of(i % num_possible_cpus()), i);
}

/* The receive buffer size, the number of ring sets and the ring sizes are all
 * fixed at the moment the rings are allocated, so any of them changing means
 * taking them down and bringing them back - and putting the old ones back if
 * that fails, rather than leaving the conduit without a datapath.
 */
static int edma_reconfigure(struct edma_priv *priv, int mtu, unsigned int nq,
			    u16 tx_size, u16 rx_size)
{
	struct page_pool *pools[EDMA_MAX_QUEUES];
	struct net_device *netdev = priv->netdev;
	unsigned int old_nq = priv->num_queues;
	u32 old_truesize = priv->rx_truesize;
	u32 old_len = priv->rx_frame_len;
	u32 truesize = edma_rx_truesize(mtu);
	u16 old_tx = priv->tx_ring_size;
	u16 old_rx = priv->rx_ring_size;
	unsigned int i;
	bool running;
	int ret;

	ret = edma_page_pools_create(priv, mtu, truesize, rx_size, pools, nq);
	if (ret)
		return ret;

	running = netif_running(netdev);
	if (running) {
		/* The poll is the other writer of the queue state and it wakes
		 * a stopped queue whenever it completes a frame, so it is put
		 * down first: a wake landing after netif_tx_disable() leaves
		 * the transmit path running into the rings freed below.
		 */
		edma_ndo_stop(netdev);
		netif_tx_disable(netdev);
	}

	edma_hw_stop(priv);
	edma_rings_drain(priv);

	edma_page_pools_swap(priv, pools);
	priv->num_queues = nq;
	priv->rx_truesize = truesize;
	priv->rx_buffer_size = edma_rx_buffer_size(truesize);
	priv->rx_frame_len = edma_rx_frame_len(mtu);
	priv->tx_ring_size = tx_size;
	priv->rx_ring_size = rx_size;

	ret = edma_hw_init(priv);
	if (ret) {
		int restore_ret;

		edma_page_pools_swap(priv, pools);
		priv->num_queues = old_nq;
		priv->rx_truesize = old_truesize;
		priv->rx_buffer_size = edma_rx_buffer_size(old_truesize);
		priv->rx_frame_len = old_len;
		priv->tx_ring_size = old_tx;
		priv->rx_ring_size = old_rx;
		edma_page_pools_destroy(pools, nq);

		restore_ret = edma_hw_init(priv);
		if (restore_ret) {
			netdev_err(netdev,
				   "failed to restore the receive rings: %d\n",
				   restore_ret);
			if (running)
				for (i = 0; i < priv->num_queues; i++)
					napi_enable(&priv->q[i].napi);
			netif_device_detach(netdev);
			return restore_ret;
		}
	} else {
		edma_page_pools_destroy(pools, old_nq);
		netif_set_real_num_tx_queues(netdev, nq);
		netif_set_real_num_rx_queues(netdev, nq);
		edma_set_xps(priv);
	}

	if (running)
		edma_ndo_open(netdev);

	return ret;
}

static int edma_ndo_change_mtu(struct net_device *netdev, int new_mtu)
{
	struct edma_priv *priv = netdev_priv(netdev);
	int ret = 0;

	if (edma_rx_frame_len(new_mtu) != priv->rx_frame_len)
		ret = edma_reconfigure(priv, new_mtu, priv->num_queues,
				       priv->tx_ring_size, priv->rx_ring_size);
	if (!ret)
		WRITE_ONCE(netdev->mtu, new_mtu);

	return ret;
}

/* A ring's registers are only touched from its own NAPI context or under its
 * TX lock, and the shared ones only with every ring stopped, so the device-wide
 * regmap lock would serialize the ring sets for nothing.
 */
static const struct regmap_config edma_regmap_cfg = {
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.disable_locking = true,
};

/*
 * The conduit is a DMA engine behind the switch and has no address of its
 * own, so boards describe none: fall back to the switch this conduit serves,
 * whose ports carry the board's addresses either from DT or patched in by
 * the bootloader. DSA user ports without one of their own inherit whatever
 * ends up here.
 */
static int edma_get_mac_address(struct net_device *netdev,
				struct device_node *np)
{
	struct device_node *cpu_port;
	int ret;

	ret = of_get_ethdev_address(np, netdev);
	if (!ret || ret == -EPROBE_DEFER)
		return ret;

	for_each_node_with_property(cpu_port, "ethernet") {
		struct device_node *conduit __free(device_node) =
			of_parse_phandle(cpu_port, "ethernet", 0);

		if (conduit != np)
			continue;

		for_each_available_child_of_node_scoped(cpu_port->parent, port) {
			ret = of_get_ethdev_address(port, netdev);
			if (!ret || ret == -EPROBE_DEFER) {
				of_node_put(cpu_port);
				return ret;
			}
		}
	}

	return -ENODEV;
}

static void edma_port_md_free(struct edma_priv *priv)
{
	unsigned int i;

	for (i = 0; i < EDMA_PORTS; i++) {
		if (priv->port_md[i])
			metadata_dst_free(priv->port_md[i]);
		priv->port_md[i] = NULL;
	}
}

static int edma_port_md_alloc(struct edma_priv *priv)
{
	unsigned int i;

	for (i = 0; i < EDMA_PORTS; i++) {
		struct metadata_dst *md;

		md = metadata_dst_alloc(0, METADATA_HW_PORT_MUX, GFP_KERNEL);
		if (!md) {
			edma_port_md_free(priv);
			return -ENOMEM;
		}

		md->u.port_info.port_id = i;
		priv->port_md[i] = md;
	}

	return 0;
}

static int edma_probe(struct platform_device *pdev)
{
	struct page_pool *pools[EDMA_MAX_QUEUES];
	struct clk_bulk_data *clks;
	struct device *dev = &pdev->dev;
	struct reset_control *rst;
	struct net_device *netdev;
	struct edma_priv *priv;
	struct regmap *regmap;
	void __iomem *base;
	unsigned int i, nq;
	int ret, nirq, num_clks;

	num_clks = devm_clk_bulk_get_all_enabled(dev, &clks);
	if (num_clks < 0)
		return num_clks;

	rst = devm_reset_control_get(dev, EDMA_HW_RESET_ID);
	if (IS_ERR(rst))
		return PTR_ERR(rst);

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return dev_err_probe(dev, PTR_ERR(base), "failed to ioremap resource");

	regmap = devm_regmap_init_mmio(dev, base, &edma_regmap_cfg);
	if (IS_ERR(regmap))
		return dev_err_probe(dev, PTR_ERR(regmap), "failed to init regmap");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	/* A ring set beyond the first is used only where the tree names its
	 * interrupts, counting down from the top rings the SoC data names.
	 */
	nirq = platform_irq_count(pdev);
	if (nirq < 0)
		return nirq;
	nq = 1;
	if (nirq > EDMA_IRQS_PER_QUEUE + 1)
		nq += (nirq - EDMA_IRQS_PER_QUEUE - 1) / EDMA_IRQS_PER_QUEUE;
	nq = min(nq, EDMA_MAX_QUEUES);

	netdev = devm_alloc_etherdev_mqs(dev, sizeof(*priv), nq, nq);
	if (!netdev)
		return -ENOMEM;

	priv = netdev_priv(netdev);
	priv->regmap = regmap;
	priv->base = base;
	priv->rst = rst;
	priv->pdev = pdev;
	priv->soc = device_get_match_data(dev);
	priv->num_queues = nq;
	priv->max_queues = nq;

	for (i = 0; i < nq; i++) {
		struct edma_queue *q = &priv->q[i];

		q->priv = priv;
		q->idx = i;
		q->txdesc = priv->soc->txdesc_ring - i;
		q->txcmpl = priv->soc->txcmpl_ring - i;
		q->rxfill = priv->soc->rxfill_ring - i;
		q->rxdesc = priv->soc->rxdesc_ring - i;
		spin_lock_init(&q->tx_lock);
		skb_queue_head_init(&q->src_backlog);
		INIT_WORK(&q->rx_dim.work, edma_rx_dim_work);
		INIT_WORK(&q->tx_dim.work, edma_tx_dim_work);
		q->rx_dim.mode = DIM_CQ_PERIOD_MODE_START_FROM_EQE;
		q->tx_dim.mode = DIM_CQ_PERIOD_MODE_START_FROM_EQE;
	}

	ret = edma_get_mac_address(netdev, dev->of_node);
	if (ret == -EPROBE_DEFER)
		return dev_err_probe(dev, ret, "failed to get MAC address\n");
	if (ret)
		eth_hw_addr_random(netdev);

	priv->tx_ring_size = EDMA_TX_RING_SIZE;
	priv->rx_ring_size = EDMA_RX_RING_SIZE;
	for (i = 0; i < num_clks; i++)
		if (!strcmp(clks[i].id, "nss_edma_clk"))
			priv->clk_rate = clk_get_rate(clks[i].clk);
	if (!priv->clk_rate)
		return dev_err_probe(dev, -EINVAL, "no nss_edma_clk rate");
	priv->tx_mod_timer = EDMA_TX_MOD_TIMER;
	priv->rx_mod_timer = DIV_ROUND_CLOSEST_ULL((u64)EDMA_RX_COAL_US *
						   priv->clk_rate,
						   EDMA_MOD_TIMER_CYCLES *
						   USEC_PER_SEC);
	priv->rx_ugt_thre = EDMA_COAL_FRAMES - 1;
	priv->tx_ugt_thre = EDMA_COAL_FRAMES - 1;
	priv->rx_adaptive = true;
	priv->tx_adaptive = true;
	/* The features start as hw_features, which strip the C-tag. */
	priv->rx_ctag_strip = true;
	priv->rx_truesize = edma_rx_truesize(netdev->mtu);
	priv->rx_buffer_size = edma_rx_buffer_size(priv->rx_truesize);
	priv->rx_frame_len = edma_rx_frame_len(netdev->mtu);
	ret = edma_page_pools_create(priv, netdev->mtu, priv->rx_truesize,
				     priv->rx_ring_size, pools, nq);
	if (ret)
		return ret;
	edma_page_pools_swap(priv, pools);

	priv->netdev = netdev;
	ret = edma_hw_init(priv);
	if (ret)
		goto err_page_pool;

	SET_NETDEV_DEV(netdev, dev);
	netdev->dev.of_node = dev->of_node;
	netdev->netdev_ops = &edma_netdev_ops;
	netdev->hw_features = NETIF_F_RXCSUM | NETIF_F_IP_CSUM |
			      NETIF_F_IPV6_CSUM | NETIF_F_SG | NETIF_F_TSO |
			      NETIF_F_TSO6 | NETIF_F_RXHASH | NETIF_F_FRAGLIST |
			      NETIF_F_GSO_FRAGLIST | NETIF_F_HW_VLAN_CTAG_RX;
	/* Insertion cannot be turned off, for the reason edma_tx_vlan_push()
	 * gives.
	 */
	netdev->features = netdev->hw_features | NETIF_F_HW_VLAN_CTAG_TX |
			   NETIF_F_HW_VLAN_STAG_TX;
	/* A DSA user port takes its features from the conduit's vlan_features. */
	netdev->vlan_features = netdev->features & ~NETIF_F_HW_VLAN_CTAG_RX;
	netdev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	netdev->max_mtu = EDMA_MAX_MTU;
	netdev->needed_headroom = EDMA_TX_PREHDR_SIZE;
	netdev->ethtool_ops = &edma_ethtool_ops;

	for (i = 0; i < nq; i++)
		netif_napi_add(netdev, &priv->q[i].napi, edma_napi);

	ret = edma_port_md_alloc(priv);
	if (ret)
		goto err_md;

	ret = edma_irq_init(priv);
	if (ret)
		goto err_irq;

	ret = register_netdev(netdev);
	if (ret) {
		dev_warn(dev, "failed to register conduit netdevice\n");
		goto err_irq;
	}

	/* Each CPU transmits on the ring set whose interrupts it takes. */
	edma_set_xps(priv);

	platform_set_drvdata(pdev, priv);

	return 0;

err_irq:
	edma_port_md_free(priv);
err_md:
	for (i = 0; i < nq; i++)
		netif_napi_del(&priv->q[i].napi);
	edma_hw_stop(priv);
	edma_rings_drain(priv);
err_page_pool:
	for (i = 0; i < nq; i++)
		pools[i] = priv->q[i].page_pool;
	edma_page_pools_destroy(pools, nq);
	return ret;
}

static void edma_remove(struct platform_device *pdev)
{
	struct edma_priv *priv = platform_get_drvdata(pdev);
	struct page_pool *pools[EDMA_MAX_QUEUES];
	unsigned int i;

	unregister_netdev(priv->netdev);
	for (i = 0; i < priv->max_queues; i++) {
		netif_napi_del(&priv->q[i].napi);
		pools[i] = priv->q[i].page_pool;
	}
	edma_hw_stop(priv);
	edma_rings_drain(priv);
	edma_page_pools_destroy(pools, priv->num_queues);
	edma_port_md_free(priv);
}

/* A kexec jumps without a reset of the SoC, and closing the netdev leaves the
 * rings running, so they would go on receiving into memory that the next
 * kernel uses. The core does not open or resize a detached device again.
 */
static void edma_shutdown(struct platform_device *pdev)
{
	struct edma_priv *priv = platform_get_drvdata(pdev);

	rtnl_lock();
	netif_device_detach(priv->netdev);
	edma_hw_stop(priv);
	rtnl_unlock();
}

static const struct edma_soc_data ipq60xx_data = {
	.txcmpl_base = 0x79000,
	.tx_int_base = 0x91000,
	.misc_int_mask = 0xff,
	.txdesc_ring = 23,
	.txcmpl_ring = 23,
	.rxfill_ring = 7,
	.rxdesc_ring = 15,
	.burst_enable = true,
	.axiw_enable = true,
};

static const struct edma_soc_data ipq807x_data = {
	.txcmpl_base = 0x19000,
	.tx_int_base = 0x21000,
	.misc_int_mask = 0x1ff,
	.txdesc_ring = 23,
	.txcmpl_ring = 7,
	.rxfill_ring = 7,
	.rxdesc_ring = 15,
	.tx_min_size = 33,
};

static const struct of_device_id edma_of_match[] = {
	{ .compatible = "qcom,ipq6018-edma", .data = &ipq60xx_data },
	{ .compatible = "qcom,ipq8074-edma", .data = &ipq807x_data },
	{ .compatible = "qualcomm,ipq6018-edma", .data = &ipq60xx_data },
	{ .compatible = "qualcomm,ipq8074-edma", .data = &ipq807x_data },
	{},
};

static struct platform_driver edma_driver = {
	.driver = {
		.name = "qca-edma",
		.of_match_table = edma_of_match,
	},
	.probe = edma_probe,
	.remove = edma_remove,
	.shutdown = edma_shutdown,
};

module_platform_driver(edma_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Qualcomm IPQ EDMA Ethernet driver");
