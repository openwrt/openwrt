// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The DMA engine: rings, interrupts, and how they start and stop. All rings do
 * so together, because one reset covers them. What waits for the host then stays
 * in the switch's queues.
 */

#include <linux/clk.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/reset.h>
#include <linux/slab.h>
#include <net/page_pool/helpers.h>

#include "ppe_edma.h"
#include "ppe_queue.h"

#define PPE_RX_RING_SIZE	256
#define PPE_TX_RING_SIZE	512

/* Free entries of a receive ring at which its queues stop and go on */
#define PPE_RX_FC_OFF		30
#define PPE_RX_FC_ON		50

struct ppe_edma_rings {
	struct ppe_rx_ring rx[PPE_RX_RINGS];
	struct ppe_tx_ring tx[PPE_TX_RINGS];
};

#define for_each_txq(_e, _i, _q)					\
	for (_i = 0; _i < PPE_TX_RINGS; _i++)				\
		if (!(_q = (_e)->txq[_i])) {} else

/* A frame's destination in the engine's words, by port number */
static u32 ppe_txq_dst(u8 number)
{
	return FIELD_PREP(EDMA_PH_DST, EDMA_PH_IS_PORT | number);
}

void ppe_ring_sync(struct device *dev, dma_addr_t dma, u16 size, u16 first,
		   u16 n)
{
	u16 part = min_t(u16, n, size - first);

	if (part)
		dma_sync_single_range_for_cpu(dev, dma, first * sizeof(__le64),
					      part * sizeof(__le64),
					      DMA_FROM_DEVICE);
	if (n > part)
		dma_sync_single_for_cpu(dev, dma, (n - part) * sizeof(__le64),
					DMA_FROM_DEVICE);
}

/* Memory */

/*
 * A ring that only the engine writes is read through the cache. The zeroes of
 * the allocation have to leave the cache first, or they are written over the
 * engine's entries later.
 */
static __le64 *ppe_ring_alloc(struct device *dev, u16 size, dma_addr_t *dma)
{
	size_t len = size * sizeof(__le64);
	__le64 *ring = dma_alloc_noncoherent(dev, len, dma, DMA_FROM_DEVICE,
					     GFP_KERNEL);

	if (ring)
		dma_sync_single_for_device(dev, *dma, len, DMA_FROM_DEVICE);

	return ring;
}

int ppe_tx_ring_alloc(struct device *dev, struct ppe_tx_ring *r, u16 size)
{
	r->size = size;
	r->desc = dma_alloc_coherent(dev, size * sizeof(*r->desc), &r->desc_dma,
				     GFP_KERNEL);
	r->hdr = dma_alloc_coherent(dev, size / 2 * PPE_TX_HDR_SIZE,
				    &r->hdr_dma, GFP_KERNEL);
	r->cmpl = ppe_ring_alloc(dev, size, &r->cmpl_dma);
	r->buf = kvcalloc(size, sizeof(*r->buf), GFP_KERNEL);
	if (r->desc && r->hdr && r->cmpl && r->buf)
		return 0;

	ppe_tx_ring_free(dev, r);

	return -ENOMEM;
}

void ppe_tx_ring_free(struct device *dev, struct ppe_tx_ring *r)
{
	kvfree(r->buf);
	if (r->cmpl)
		dma_free_noncoherent(dev, r->size * sizeof(*r->cmpl), r->cmpl,
				     r->cmpl_dma, DMA_FROM_DEVICE);
	if (r->hdr)
		dma_free_coherent(dev, r->size / 2 * PPE_TX_HDR_SIZE, r->hdr,
				  r->hdr_dma);
	if (r->desc)
		dma_free_coherent(dev, r->size * sizeof(*r->desc), r->desc,
				  r->desc_dma);
	memset(r, 0, sizeof(*r));
}

static void ppe_rx_ring_free(struct device *dev, struct ppe_rx_ring *r)
{
	page_pool_destroy(r->pool);
	kvfree(r->buf);
	if (r->desc)
		dma_free_noncoherent(dev, r->size * sizeof(*r->desc), r->desc,
				     r->desc_dma, DMA_FROM_DEVICE);
	if (r->fill)
		dma_free_coherent(dev, r->size * sizeof(*r->fill), r->fill,
				  r->fill_dma);
	memset(r, 0, sizeof(*r));
}

static int ppe_rx_ring_alloc(struct device *dev, struct ppe_rx_ring *r,
			     u16 size)
{
	/* A page holds two buffers and is synced when both are back. */
	struct page_pool_params pp = {
		.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		.pool_size = size,
		.nid = NUMA_NO_NODE,
		.dev = dev,
		.dma_dir = DMA_FROM_DEVICE,
		.max_len = PAGE_SIZE,
	};

	r->size = size;
	r->fill = dma_alloc_coherent(dev, size * sizeof(*r->fill), &r->fill_dma,
				     GFP_KERNEL);
	r->desc = ppe_ring_alloc(dev, size, &r->desc_dma);
	r->buf = kvcalloc(size, sizeof(*r->buf), GFP_KERNEL);
	if (!r->fill || !r->desc || !r->buf)
		goto err;

	r->pool = page_pool_create(&pp);
	if (IS_ERR(r->pool)) {
		r->pool = NULL;
		goto err;
	}

	return 0;

err:
	ppe_rx_ring_free(dev, r);

	return -ENOMEM;
}

static void ppe_edma_rings_free(struct ppe *ppe, struct ppe_edma_rings *r)
{
	unsigned int i;

	for (i = 0; i < PPE_RX_RINGS; i++)
		ppe_rx_ring_free(ppe->dev, &r->rx[i]);
	for (i = 0; i < PPE_TX_RINGS; i++)
		ppe_tx_ring_free(ppe->dev, &r->tx[i]);
	kfree(r);
}

static struct ppe_edma_rings *ppe_edma_rings_alloc(struct ppe *ppe, u16 rx_size,
						   u16 tx_size)
{
	struct ppe_edma *e = ppe->edma;
	struct ppe_edma_rings *r;
	struct ppe_txq *q;
	unsigned int i;

	r = kzalloc_obj(*r);
	if (!r)
		return NULL;

	for (i = 0; i < PPE_RX_RINGS; i++)
		if (ppe_rx_ring_alloc(ppe->dev, &r->rx[i], rx_size))
			goto err;
	for_each_txq(e, i, q)
		if (ppe_tx_ring_alloc(ppe->dev, &r->tx[i], i == PPE_LANE_RING ?
				      PPE_LANE_SIZE : tx_size))
			goto err;

	return r;

err:
	ppe_edma_rings_free(ppe, r);

	return NULL;
}

/*
 * Exchange the memory of a stopped engine with that in @r. A pool belongs to
 * the NAPI, which returns pages to it without a lock, only while it is in use.
 */
static void ppe_edma_rings_swap(struct ppe *ppe, struct ppe_edma_rings *r)
{
	struct ppe_edma *e = ppe->edma;
	struct ppe_txq *q;
	unsigned int i;

	for (i = 0; i < PPE_RX_RINGS; i++) {
		struct ppe_rxq *q = &e->rxq[i];

		if (q->ring.pool)
			page_pool_disable_direct_recycling(q->ring.pool);
		swap(q->ring, r->rx[i]);
		page_pool_enable_direct_recycling(q->ring.pool, &q->napi);
	}
	for_each_txq(e, i, q)
		swap(q->ring, r->tx[i]);
}

/* Interrupts. A handler only masks its ring: the poll reads the indices. */

static u32 ppe_edma_txint(const struct ppe_txq *q)
{
	return q->ppe->soc->edma.txint + q->id * 0x1000;
}

static irqreturn_t ppe_edma_rx_irq(int irq, void *data)
{
	struct ppe_rxq *q = data;

	ppe_wr(q->ppe, EDMA_RXDESC_INT(q->desc_id) + EDMA_INT_MASK, 0);
	napi_schedule_irqoff(&q->napi);

	return IRQ_HANDLED;
}

static irqreturn_t ppe_edma_tx_irq(int irq, void *data)
{
	struct ppe_txq *q = data;

	ppe_wr(q->ppe, ppe_edma_txint(q) + EDMA_INT_MASK, 0);
	napi_schedule_irqoff(&q->napi);

	return IRQ_HANDLED;
}

/*
 * A cause cannot be cleared, so it is reported once per start. Some stop the engine until
 * it is reset, also for the frames that the switch forwards: those for all ports wait for
 * the host's queue.
 */
static irqreturn_t ppe_edma_misc_irq(int irq, void *data)
{
	struct ppe *ppe = data;
	struct ppe_edma *e = ppe->edma;
	const struct ppe_edma_soc *soc = &ppe->soc->edma;
	unsigned long cause;
	unsigned int i;
	u32 mask;

	mask = ppe_rd(ppe, EDMA_MISC_INT_MASK);
	cause = ppe_rd(ppe, EDMA_MISC_INT_STAT) & mask;
	if (!cause)
		return IRQ_NONE;

	ppe_wr(ppe, EDMA_MISC_INT_MASK, mask & ~cause);
	for_each_set_bit(i, &cause, ARRAY_SIZE(e->misc)) {
		e->misc[i]++;
		dev_warn_ratelimited(ppe->dev, "DMA engine: %s\n", soc->misc[i]);
	}
	if (cause & soc->misc_fatal) {
		WRITE_ONCE(e->dead, true);
		ppe_devlink_dma(ppe);
	}

	return IRQ_HANDLED;
}

static void ppe_edma_mask_all(struct ppe *ppe)
{
	const struct ppe_edma_soc *soc = &ppe->soc->edma;
	unsigned int i;

	for (i = 0; i < soc->rxdesc_rings; i++)
		ppe_wr(ppe, EDMA_RXDESC_INT(i) + EDMA_INT_MASK, 0);
	for (i = 0; i < soc->rxfill_rings; i++)
		ppe_wr(ppe, EDMA_RXFILL_INT_MASK(i), 0);
	for (i = 0; i < soc->txcmpl_rings; i++)
		ppe_wr(ppe, soc->txint + i * 0x1000 + EDMA_INT_MASK, 0);
	ppe_wr(ppe, EDMA_MISC_INT_MASK, 0);
}

/*
 * A ring interrupts when it holds more than a number of frames, or when the
 * first one has waited for a time.
 */
static u32 ppe_edma_ticks(const struct ppe_edma *e, u32 usecs)
{
	return DIV_ROUND_CLOSEST_ULL((u64)usecs * e->clk_rate,
				     EDMA_INT_TIMER_CYCLES * USEC_PER_SEC);
}

bool ppe_edma_coalesce_ok(struct ppe *ppe, const struct ppe_coalesce *c)
{
	return c->frames && c->frames - 1 <= U16_MAX &&
	       c->usecs <= USEC_PER_SEC &&
	       ppe_edma_ticks(ppe->edma, c->usecs) <= U16_MAX &&
	       (c->usecs || c->frames == 1);
}

/*
 * What net_dim() chooses from, in microseconds. The longest of its own tables is 256,
 * where a stream at 1 Gbit/s still has an interrupt for every 20 frames. Twice that is
 * little against the milliseconds for which Wi-Fi gathers what it sends at a time.
 */
static const u16 ppe_rx_usecs[NET_DIM_PARAMS_NUM_PROFILES] = {
	8, 64, 128, 256, 512
};

static void ppe_edma_rx_moderate(struct ppe_rxq *q)
{
	const struct ppe_edma *e = q->ppe->edma;
	struct ppe_coalesce c = e->rx_coal;

	if (e->rx_dim) {
		c.usecs = ppe_rx_usecs[q->dim.profile_ix];
		/* The rest of the ring is for what comes until the poll runs. */
		c.frames = q->ring.size / 4;
	}
	ppe_wr(q->ppe, EDMA_RXDESC_INT(q->desc_id) + EDMA_INT_TIMER,
	       ppe_edma_ticks(e, c.usecs));
	ppe_wr(q->ppe, EDMA_RXDESC(q->desc_id) + EDMA_RXDESC_UGT, c.frames - 1);
}

static void ppe_edma_rx_dim(struct work_struct *work)
{
	struct dim *dim = container_of(work, struct dim, work);

	ppe_edma_rx_moderate(container_of(dim, struct ppe_rxq, dim));
	dim->state = DIM_START_MEASURE;
}

static void ppe_edma_tx_moderate(struct ppe_txq *q)
{
	ppe_wr(q->ppe, ppe_edma_txint(q) + EDMA_INT_TIMER,
	       ppe_edma_ticks(q->ppe->edma, q->coal.usecs));
	ppe_wr(q->ppe, q->ppe->soc->edma.txcmpl + q->id * 0x1000 +
		       EDMA_TXCMPL_UGT, q->coal.frames - 1);
}

static bool ppe_edma_runs(const struct ppe_edma *e)
{
	return e->users && !e->off;
}

/* The values are checked with ppe_edma_coalesce_ok() before. */
void ppe_edma_coalesce_rx(struct ppe *ppe, const struct ppe_coalesce *c,
			  bool adaptive)
{
	struct ppe_edma *e = ppe->edma;
	unsigned int i;

	guard(mutex)(&e->lock);

	e->rx_coal = *c;
	WRITE_ONCE(e->rx_dim, adaptive);
	/* No poll starts the work of a ring any more that shall not adapt. */
	synchronize_net();
	for (i = 0; ppe_edma_runs(e) && i < PPE_RX_RINGS; i++) {
		cancel_work_sync(&e->rxq[i].dim.work);
		e->rxq[i].dim.state = DIM_START_MEASURE;
		ppe_edma_rx_moderate(&e->rxq[i]);
	}
}

void ppe_edma_coalesce_tx(struct ppe_txq *q, const struct ppe_coalesce *c)
{
	struct ppe_edma *e = q->ppe->edma;

	guard(mutex)(&e->lock);

	q->coal = *c;
	if (ppe_edma_runs(e))
		ppe_edma_tx_moderate(q);
}

/* Start and stop */

static void ppe_edma_rx_setup(struct ppe_rxq *q)
{
	u32 fill = EDMA_RXFILL(q->fill_id), desc = EDMA_RXDESC(q->desc_id);
	const struct ppe_rx_ring *r = &q->ring;
	struct ppe *ppe = q->ppe;

	ppe_wr(ppe, fill + EDMA_RXFILL_BA, lower_32_bits(r->fill_dma));
	ppe_wr(ppe, fill + EDMA_RXFILL_SIZE, r->size);
	q->prod = ppe_rd(ppe, fill + EDMA_RXFILL_CONS) & (r->size - 1);
	q->slot = q->prod;
	ppe_rx_fill(q);

	ppe_wr(ppe, desc + EDMA_RXDESC_BA, lower_32_bits(r->desc_dma));
	ppe_wr(ppe, desc + EDMA_RXDESC_SIZE,
	       r->size | FIELD_PREP(EDMA_RXDESC_PL_OFFSET, EDMA_PREHEADER));
	ppe_wr(ppe, desc + EDMA_RXDESC_FC,
	       FIELD_PREP(EDMA_FC_OFF, PPE_RX_FC_OFF) |
	       FIELD_PREP(EDMA_FC_ON, PPE_RX_FC_ON));
	q->cons = ppe_rd(ppe, desc + EDMA_RXDESC_PROD) & (r->size - 1);
	ppe_wr(ppe, desc + EDMA_RXDESC_CONS, q->cons);

	q->dim.state = DIM_START_MEASURE;
	ppe_edma_rx_moderate(q);
	ppe_wr(ppe, EDMA_RXDESC_INT(q->desc_id) + EDMA_INT_CTRL,
	       EDMA_INT_MODERATE);
}

static void ppe_edma_tx_setup(struct ppe_txq *q)
{
	u32 cmpl = q->ppe->soc->edma.txcmpl + q->id * 0x1000;
	u32 desc = EDMA_TXDESC(q->id);
	const struct ppe_tx_ring *r = &q->ring;
	struct ppe *ppe = q->ppe;

	ppe_wr(ppe, desc + EDMA_TXDESC_BA, lower_32_bits(r->desc_dma));
	ppe_wr(ppe, desc + EDMA_TXDESC_SIZE, r->size);
	q->head = ppe_rd(ppe, desc + EDMA_TXDESC_CONS) & (r->size - 1);
	q->tail = q->head;
	q->clean = q->head;
	q->wait = 0;
	q->kick = false;
	ppe_wr(ppe, desc + EDMA_TXDESC_PROD, q->head);

	ppe_wr(ppe, cmpl + EDMA_TXCMPL_BA, lower_32_bits(r->cmpl_dma));
	ppe_wr(ppe, cmpl + EDMA_TXCMPL_SIZE, r->size);
	ppe_wr(ppe, cmpl + EDMA_TXCMPL_CTRL, EDMA_TXCMPL_OPAQUE);
	q->cons = ppe_rd(ppe, cmpl + EDMA_TXCMPL_PROD) & (r->size - 1);
	q->run = false;
	ppe_wr(ppe, cmpl + EDMA_TXCMPL_CONS, q->cons);

	ppe_edma_tx_moderate(q);
	ppe_wr(ppe, ppe_edma_txint(q) + EDMA_INT_CTRL, EDMA_INT_MODERATE);
}

/* Which ring feeds or completes which, three bits each */
static void ppe_edma_maps_setup(struct ppe *ppe)
{
	const struct ppe_edma_soc *soc = &ppe->soc->edma;
	struct ppe_edma *e = ppe->edma;
	u32 fill[2] = {}, cmpl[3] = {};
	struct ppe_txq *q;
	unsigned int i;

	fill[PPE_LOOP_RING / 10] = PPE_LOOP_FILL <<
				   EDMA_RING_MAP_SHIFT(PPE_LOOP_RING);
	for (i = 0; i < PPE_RX_RINGS; i++) {
		const struct ppe_rxq *rxq = &e->rxq[i];

		fill[rxq->desc_id / 10] |=
			rxq->fill_id << EDMA_RING_MAP_SHIFT(rxq->desc_id);
	}
	for (i = 0; i < ARRAY_SIZE(fill); i++)
		ppe_wr(ppe, EDMA_RXDESC2FILL_MAP(i * 10), fill[i]);

	/* With a completion ring for every transmit ring there is no map. */
	if (soc->txcmpl_rings == soc->txdesc_rings)
		return;

	cmpl[PPE_LOOP_RING / 10] = PPE_LOOP_RING <<
				   EDMA_RING_MAP_SHIFT(PPE_LOOP_RING);
	for_each_txq(e, i, q)
		cmpl[i / 10] |= i << EDMA_RING_MAP_SHIFT(i);
	for (i = 0; i < ARRAY_SIZE(cmpl); i++)
		ppe_wr(ppe, EDMA_TXDESC2CMPL_MAP(i * 10), cmpl[i]);
}

/*
 * For the host the hash has chosen among four queues, and each of those has a
 * ring.
 */
static void ppe_edma_queues_setup(struct ppe *ppe)
{
	unsigned int queue, ring;
	u32 val = 0;

	for (queue = 0; queue < EDMA_QUEUE_RING_REGS * 8; queue++) {
		ring = ppe_loop_has(ppe, queue) ? PPE_LOOP_RING :
		       PPE_HOST_RXDESC(queue % PPE_RX_RINGS);
		val |= ring << EDMA_QUEUE_RING_SHIFT(queue);
		if (queue % 8 == 7) {
			ppe_wr(ppe, EDMA_QUEUE_RING(queue), val);
			val = 0;
		}
	}
}

static void ppe_edma_start(struct ppe *ppe)
{
	const struct ppe_edma_soc *soc = &ppe->soc->edma;
	struct ppe_edma *e = ppe->edma;
	struct ppe_txq *q;
	unsigned int i;

	reset_control_assert(e->rst);
	fsleep(100);
	reset_control_deassert(e->rst);
	fsleep(100);
	ppe_edma_mask_all(ppe);
	if (e->dead) {
		WRITE_ONCE(e->dead, false);
		ppe_devlink_dma(ppe);
	}

	ppe_edma_queues_setup(ppe);
	ppe_edma_maps_setup(ppe);
	for (i = 0; i < PPE_RX_RINGS; i++)
		ppe_edma_rx_setup(&e->rxq[i]);
	for_each_txq(e, i, q)
		ppe_edma_tx_setup(q);
	ppe_loop_setup(ppe);

	ppe_wr(ppe, EDMA_DMAR_CTRL,
	       (soc->long_burst ? EDMA_DMAR_BURST_LEN : 0) |
	       FIELD_PREP(EDMA_DMAR_TXDATA, 31) |
	       FIELD_PREP(EDMA_DMAR_TXDESC, 7) |
	       FIELD_PREP(EDMA_DMAR_RXFILL, 7));
	if (soc->long_write)
		ppe_wr(ppe, EDMA_AXIW_CTRL, ppe_rd(ppe, EDMA_AXIW_CTRL) |
					    EDMA_AXIW_MAX_WR_SIZE_EN);
	ppe_wr(ppe, EDMA_MISC_INT_MASK, soc->misc_mask);
	ppe_wr(ppe, EDMA_PORT_CTRL, EDMA_PORT_PAD_EN | EDMA_PORT_EN);

	for (i = 0; i < PPE_RX_RINGS; i++) {
		ppe_wr(ppe, EDMA_RXDESC(e->rxq[i].desc_id) + EDMA_RXDESC_CTRL,
		       EDMA_RXDESC_EN | EDMA_RXDESC_CTAG_STRIP |
		       EDMA_RXDESC_BUF_ADDR);
		ppe_wr(ppe, EDMA_RXFILL(e->rxq[i].fill_id) + EDMA_RXFILL_CTRL,
		       EDMA_RXFILL_EN);
	}
	for_each_txq(e, i, q)
		ppe_wr(ppe, EDMA_TXDESC(i) + EDMA_TXDESC_CTRL,
		       EDMA_TXDESC_EN |
		       FIELD_PREP(EDMA_TXDESC_FC_GROUP, q->group));
	ppe_loop_enable(ppe);

	/* The first poll takes what is there and unmasks the interrupt. */
	for (i = 0; i < PPE_RX_RINGS; i++)
		napi_enable(&e->rxq[i].napi);
	for_each_txq(e, i, q)
		napi_enable(&q->napi);
	local_bh_disable();
	for (i = 0; i < PPE_RX_RINGS; i++)
		napi_schedule(&e->rxq[i].napi);
	for_each_txq(e, i, q)
		napi_schedule(&q->napi);
	local_bh_enable();

	ppe_host_serve(ppe, true);
}

/*
 * The count of a ring when it has had all that it holds now. The poll counts first and
 * moves on then, so what it is just doing makes this too late and never too early.
 */
static u64 ppe_edma_rx_end(struct ppe_rxq *q)
{
	u32 prod = ppe_rd(q->ppe, EDMA_RXDESC(q->desc_id) + EDMA_RXDESC_PROD);
	/* Pairs with ppe_rx_poll() */
	u16 cons = smp_load_acquire(&q->cons);

	return READ_ONCE(q->packets) + ((prod - cons) & (q->ring.size - 1));
}

static bool ppe_edma_rx_empty(struct ppe_rxq *q)
{
	u32 prod = ppe_rd(q->ppe, EDMA_RXDESC(q->desc_id) + EDMA_RXDESC_PROD);

	return !((prod - READ_ONCE(q->cons)) & (q->ring.size - 1));
}

/* Has each ring been empty or passed its end? */
static bool ppe_edma_rx_past(struct ppe *ppe, u64 *end)
{
	bool past = true;
	unsigned int i;

	for (i = 0; i < PPE_RX_RINGS; i++) {
		struct ppe_rxq *q = &ppe->edma->rxq[i];

		if (READ_ONCE(q->packets) < end[i] && !ppe_edma_rx_empty(q))
			past = false;
		else
			end[i] = 0;
	}

	return past;
}

/* Wait until the polls have taken what the rings hold now. */
static bool ppe_edma_rx_settle(struct ppe *ppe)
{
	u64 end[PPE_RX_RINGS];
	unsigned int i;
	bool past;

	for (i = 0; i < PPE_RX_RINGS; i++)
		end[i] = ppe_edma_rx_end(&ppe->edma->rxq[i]);

	return !read_poll_timeout(ppe_edma_rx_past, past, past, 50, 100000,
				  false, ppe, end);
}

/**
 * ppe_edma_rx_wait() - wait until the host has taken what the switch has for it now
 * @ppe: the packet engine
 *
 * Return: false if that takes more than a fifth of a second.
 */
bool ppe_edma_rx_wait(struct ppe *ppe)
{
	struct ppe_edma *e = ppe->edma;

	guard(mutex)(&e->lock);

	/* What a failed engine has in its rings is lost. */
	if (!ppe_edma_runs(e) || e->dead)
		return true;
	if (!ppe_host_wait(ppe))
		return false;

	/* The last frame may be on its way from a queue to the ring. */
	fsleep(20);

	return ppe_edma_rx_settle(ppe);
}

static void ppe_edma_stop(struct ppe *ppe)
{
	const struct ppe_edma_soc *soc = &ppe->soc->edma;
	struct ppe_edma *e = ppe->edma;
	struct ppe_txq *q;
	unsigned int i, j;

	ppe_host_serve(ppe, false);
	/* An engine that has stopped takes and gives nothing any more. */
	if (!e->dead && !ppe_edma_rx_settle(ppe))
		dev_warn(ppe->dev, "the receive rings do not empty\n");
	for (i = 0; i < PPE_RX_RINGS; i++)
		napi_synchronize(&e->rxq[i].napi);
	ppe_loop_drain(ppe);

	for_each_txq(e, i, q)
		if (!e->dead && !ppe_edma_tx_idle(q))
			dev_warn(ppe->dev, "transmit ring %u does not empty\n",
				 i);

	for (i = 0; i < PPE_RX_RINGS; i++) {
		napi_disable(&e->rxq[i].napi);
		cancel_work_sync(&e->rxq[i].dim.work);
		timer_delete_sync(&e->rxq[i].refill);
	}
	for_each_txq(e, i, q)
		napi_disable(&q->napi);
	ppe_edma_mask_all(ppe);

	for (i = 0; i < soc->rxdesc_rings; i++)
		ppe_wr(ppe, EDMA_RXDESC(i) + EDMA_RXDESC_CTRL, 0);
	for (i = 0; i < soc->rxfill_rings; i++)
		ppe_wr(ppe, EDMA_RXFILL(i) + EDMA_RXFILL_CTRL, 0);
	for (i = 0; i < soc->txdesc_rings; i++)
		ppe_wr(ppe, EDMA_TXDESC(i) + EDMA_TXDESC_CTRL, 0);
	ppe_wr(ppe, EDMA_LOOPBACK_CTRL, 0);
	ppe_wr(ppe, EDMA_PORT_CTRL, 0);

	/* What the engine has begun is written before the memory goes. */
	ppe_rd(ppe, EDMA_PORT_CTRL);
	fsleep(1000);
	reset_control_assert(e->rst);

	for (i = 0; i < PPE_RX_RINGS; i++)
		ppe_rx_drop_all(&e->rxq[i]);
	for_each_txq(e, i, q) {
		ppe_tx_drop_all(q);
		for (j = q->first; j < PPE_QUEUES; j += q->step)
			netdev_tx_reset_queue(netdev_get_tx_queue(q->dev, j));
	}
}

/**
 * ppe_edma_tx_idle() - wait until the engine has sent what it was given
 * @q: a transmit ring whose queues are stopped
 *
 * Return: false if it still holds frames after a tenth of a second.
 */
bool ppe_edma_tx_idle(struct ppe_txq *q)
{
	u16 tail;

	return !read_poll_timeout(READ_ONCE, tail, tail == READ_ONCE(q->head),
				  50, 100000, false, q->tail);
}

/**
 * ppe_edma_get() - have the engine run
 * @ppe: the packet engine
 *
 * Return: 0 or -ENOMEM.
 */
int ppe_edma_get(struct ppe *ppe)
{
	struct ppe_edma *e = ppe->edma;
	struct ppe_edma_rings *r;

	guard(mutex)(&e->lock);

	if (e->off)
		return -ESHUTDOWN;

	if (!e->users) {
		r = ppe_edma_rings_alloc(ppe, e->rx_size, e->tx_size);
		if (!r)
			return -ENOMEM;
		ppe_edma_rings_swap(ppe, r);
		kfree(r);
		ppe_edma_start(ppe);
	}
	e->users++;

	return 0;
}

void ppe_edma_put(struct ppe *ppe)
{
	struct ppe_edma *e = ppe->edma;
	struct ppe_txq *q;
	unsigned int i;

	guard(mutex)(&e->lock);

	if (--e->users || e->off)
		return;

	ppe_edma_stop(ppe);
	for (i = 0; i < PPE_RX_RINGS; i++)
		ppe_rx_ring_free(ppe->dev, &e->rxq[i].ring);
	for_each_txq(e, i, q)
		ppe_tx_ring_free(ppe->dev, &q->ring);
}

/* No transmit runs on the ring's queues after this, and none starts. */
static void ppe_edma_queues_stop(struct ppe_txq *q)
{
	unsigned int i;

	/* A poll that has not seen this may still wake a queue. */
	WRITE_ONCE(q->halt, true);
	napi_synchronize(&q->napi);

	for (i = q->first; i < PPE_QUEUES; i += q->step) {
		struct netdev_queue *txq = netdev_get_tx_queue(q->dev, i);

		__netif_tx_lock_bh(txq);
		netif_tx_stop_queue(txq);
		__netif_tx_unlock_bh(txq);
	}
}

static void ppe_edma_queues_wake(struct ppe_txq *q)
{
	unsigned int i;

	WRITE_ONCE(q->halt, false);
	if (!netif_running(q->dev))
		return;

	/* The time without the engine is no hang of a queue. */
	for (i = q->first; i < PPE_QUEUES; i += q->step) {
		struct netdev_queue *txq = netdev_get_tx_queue(q->dev, i);

		txq_trans_cond_update(txq);
		netif_tx_wake_queue(txq);
	}
}

/*
 * Stop the engine for as long as something is exchanged. Frames for the host
 * wait in the switch meanwhile, those of the host in their qdiscs. What Wi-Fi
 * receives is for the stack until then, so it is in the qdiscs as well. The ring
 * of the lanes gets frames from the receive polls as long as these run.
 */
static void ppe_edma_pause(struct ppe *ppe)
{
	struct ppe_edma *e = ppe->edma;
	struct ppe_txq *q;
	unsigned int i;

	WRITE_ONCE(e->closed, true);
	synchronize_net();
	for_each_txq(e, i, q)
		if (i != PPE_LANE_RING)
			ppe_edma_queues_stop(q);
	ppe_edma_stop(ppe);
}

static void ppe_edma_continue(struct ppe *ppe)
{
	struct ppe_edma *e = ppe->edma;
	struct ppe_txq *q;
	unsigned int i;

	ppe_edma_start(ppe);
	for_each_txq(e, i, q)
		ppe_edma_queues_wake(q);
	WRITE_ONCE(e->closed, false);
}

/**
 * ppe_edma_restart() - reset the engine, with rings of another size if wanted
 * @ppe: the packet engine
 * @rx_size: entries of a receive ring
 * @tx_size: entries of a transmit ring
 *
 * The memory is there before anything stops, so a failure changes nothing.
 *
 * Return: 0 or -ENOMEM.
 */
int ppe_edma_restart(struct ppe *ppe, u16 rx_size, u16 tx_size)
{
	struct ppe_edma *e = ppe->edma;
	struct ppe_edma_rings *r;

	guard(mutex)(&e->lock);

	if (ppe_edma_runs(e)) {
		r = ppe_edma_rings_alloc(ppe, rx_size, tx_size);
		if (!r)
			return -ENOMEM;

		ppe_edma_pause(ppe);
		ppe_edma_rings_swap(ppe, r);
		ppe_edma_continue(ppe);
		ppe_edma_rings_free(ppe, r);
	}
	e->rx_size = rx_size;
	e->tx_size = tx_size;

	return 0;
}

/* Start the engine again after an error. What its rings hold is lost. */
void ppe_edma_recover(struct ppe *ppe)
{
	guard(mutex)(&ppe->edma->lock);

	if (ppe_edma_runs(ppe->edma)) {
		ppe_edma_pause(ppe);
		ppe_edma_continue(ppe);
	}
}

/**
 * ppe_edma_break() - have the engine fail, to see that it comes back
 * @ppe: the packet engine
 *
 * It does so when it gets to the buffer that was given to it last.
 *
 * Return: 0 or -ENETDOWN.
 */
int ppe_edma_break(struct ppe *ppe)
{
	struct ppe_rxq *q = &ppe->edma->rxq[0];

	guard(mutex)(&ppe->edma->lock);

	if (!ppe_edma_runs(ppe->edma))
		return -ENETDOWN;

	napi_disable(&q->napi);
	q->ring.fill[(q->prod - 1) & (q->ring.size - 1)] &=
		~cpu_to_le64(EDMA_FILL_LEN);
	napi_enable(&q->napi);
	local_bh_disable();
	napi_schedule(&q->napi);
	local_bh_enable();

	return 0;
}

/**
 * ppe_edma_loop_swap() - exchange the loop
 * @ppe: the packet engine
 * @loop: the new one or none, and the old one after it
 */
void ppe_edma_loop_swap(struct ppe *ppe, struct ppe_loop **loop)
{
	struct ppe_edma *e = ppe->edma;

	guard(mutex)(&e->lock);

	if (ppe_edma_runs(e))
		ppe_edma_pause(ppe);
	swap(e->loop, *loop);
	if (ppe_edma_runs(e))
		ppe_edma_continue(ppe);
}

/**
 * ppe_edma_tx_name() - have what the host sends by a port go to another queue
 * @ppe: the packet engine
 * @port: the port
 * @number: port number that stands for the queue, or the port's own
 */
void ppe_edma_tx_name(struct ppe *ppe, u8 port, u8 number)
{
	struct ppe_txq *q;
	unsigned int i;

	for_each_txq(ppe->edma, i, q)
		if (q->group == port - 1)
			WRITE_ONCE(q->dst, ppe_txq_dst(number));
}

/* Set up and tear down */

static int ppe_edma_irq(struct ppe *ppe, const char *name)
{
	int irq = of_irq_get_byname(ppe->edma->np, name);

	if (irq > 0)
		return irq;

	return dev_err_probe(ppe->dev, irq ?: -ENXIO, "no interrupt %s\n",
			     name);
}

/*
 * @name lives as long as the interrupt. The rings of a kind start on different
 * cores.
 */
static int ppe_edma_irq_request(struct ppe *ppe, struct napi_struct *napi,
				const char *name, irq_handler_t handler,
				unsigned int cpu, void *data)
{
	int irq, ret;

	irq = ppe_edma_irq(ppe, name);
	if (irq < 0)
		return irq;

	ret = request_irq(irq, handler, 0, name, data);
	if (ret)
		return ret;

	cpu = cpumask_local_spread(cpu, NUMA_NO_NODE);
	irq_set_affinity_and_hint(irq, cpumask_of(cpu));
	netif_napi_set_irq(napi, irq);

	return irq;
}

static void ppe_edma_irq_free(int irq, void *data)
{
	irq_update_affinity_hint(irq, NULL);
	free_irq(irq, data);
}

/**
 * ppe_edma_rx_add() - give the host its receive rings
 * @ppe: the packet engine
 * @dev: the device their polls belong to
 *
 * Return: 0 or an error.
 */
int ppe_edma_rx_add(struct ppe *ppe, struct net_device *dev)
{
	struct ppe_edma *e = ppe->edma;
	unsigned int i;
	int irq;

	for (i = 0; i < PPE_RX_RINGS; i++) {
		struct ppe_rxq *q = &e->rxq[i];

		q->ppe = ppe;
		q->idx = i;
		q->desc_id = PPE_HOST_RXDESC(i);
		q->fill_id = PPE_HOST_RXFILL(i);
		timer_setup(&q->refill, ppe_rx_refill_timer, 0);
		INIT_WORK(&q->dim.work, ppe_edma_rx_dim);
		q->dim.mode = DIM_CQ_PERIOD_MODE_START_FROM_EQE;
		q->dim.profile_ix = NET_DIM_DEF_PROFILE_EQE;
		netif_napi_add(dev, &q->napi, ppe_rx_poll);
		snprintf(q->name, sizeof(q->name), "rxdesc_%u", q->desc_id);
		irq = ppe_edma_irq_request(ppe, &q->napi, q->name,
					   ppe_edma_rx_irq, i, q);
		if (irq < 0) {
			netif_napi_del(&q->napi);
			q->ppe = NULL;
			ppe_edma_rx_del(ppe);
			return irq;
		}
		q->irq = irq;
	}

	return 0;
}

void ppe_edma_rx_del(struct ppe *ppe)
{
	unsigned int i;

	for (i = 0; i < PPE_RX_RINGS; i++) {
		struct ppe_rxq *q = &ppe->edma->rxq[i];

		if (!q->ppe)
			continue;
		netif_napi_set_irq(&q->napi, -1);
		ppe_edma_irq_free(q->irq, q);
		netif_napi_del(&q->napi);
		q->ppe = NULL;
	}
}

/**
 * ppe_edma_tx_add() - give a port a transmit ring
 * @ppe: the packet engine
 * @dev: the port's device
 * @port: its number
 * @ring: number of the ring
 * @first: first of the device's queues that send there
 * @step: distance to the next of them
 *
 * The engine must not run yet.
 *
 * Return: the ring or an error pointer.
 */
struct ppe_txq *ppe_edma_tx_add(struct ppe *ppe, struct net_device *dev,
				u8 port, u8 ring, u8 first, u8 step)
{
	struct ppe_edma *e = ppe->edma;
	struct ppe_txq *q;
	int irq;

	q = kzalloc_obj(*q);
	if (!q)
		return ERR_PTR(-ENOMEM);

	spin_lock_init(&q->lock);
	q->ppe = ppe;
	q->dev = dev;
	q->dst = ppe_txq_dst(port);
	q->group = port - 1;
	q->id = ring;
	q->first = first;
	q->step = step;
	q->coal.usecs = 100;
	q->coal.frames = 32;

	netif_napi_add_tx(dev, &q->napi, ppe_tx_poll);
	snprintf(q->name, sizeof(q->name), "txcmpl_%u", ring);
	irq = ppe_edma_irq_request(ppe, &q->napi, q->name, ppe_edma_tx_irq,
				   ring, q);
	if (irq < 0) {
		netif_napi_del(&q->napi);
		kfree(q);
		return ERR_PTR(irq);
	}
	q->irq = irq;
	e->txq[ring] = q;

	return q;
}

void ppe_edma_tx_del(struct ppe_txq *q)
{
	q->ppe->edma->txq[q->id] = NULL;
	netif_napi_set_irq(&q->napi, -1);
	ppe_edma_irq_free(q->irq, q);
	netif_napi_del(&q->napi);
	kfree(q);
}

/**
 * ppe_edma_lane_add() - make the ring for what other devices receive
 * @ppe: the packet engine
 * @dev: the device its poll belongs to
 *
 * Return: 0 or an error.
 */
int ppe_edma_lane_add(struct ppe *ppe, struct net_device *dev)
{
	struct ppe_txq *q;

	q = ppe_edma_tx_add(ppe, dev, PPE_LANE_GROUP + 1, PPE_LANE_RING,
			    PPE_QUEUES, 1);
	if (IS_ERR(q))
		return PTR_ERR(q);

	/* Nobody waits for the completions. A frame has two. */
	q->coal.usecs = 1000;
	q->coal.frames = 128;

	return 0;
}

void ppe_edma_lane_del(struct ppe *ppe)
{
	struct ppe_txq *q = ppe->edma->txq[PPE_LANE_RING];

	if (q)
		ppe_edma_tx_del(q);
}

static void ppe_edma_put_reset(void *rst)
{
	reset_control_put(rst);
}

static void ppe_edma_put_node(void *np)
{
	of_node_put(np);
}

/**
 * ppe_edma_init() - find the engine and leave it stopped
 * @ppe: the packet engine, with its queues set up
 *
 * Return: 0 or an error.
 */
int ppe_edma_init(struct ppe *ppe)
{
	struct device *dev = ppe->dev;
	struct ppe_edma *e;
	struct clk *clk;
	unsigned int i;
	int ret;

	e = devm_kzalloc(dev, sizeof(*e), GFP_KERNEL);
	if (!e)
		return -ENOMEM;

	ret = devm_mutex_init(dev, &e->lock);
	if (ret)
		return ret;

	e->np = of_get_child_by_name(dev->of_node, "ethernet-dma");
	if (!e->np)
		return dev_err_probe(dev, -EINVAL, "no node ethernet-dma\n");
	ret = devm_add_action_or_reset(dev, ppe_edma_put_node, e->np);
	if (ret)
		return ret;

	e->rst = of_reset_control_get_exclusive(e->np, NULL);
	if (IS_ERR(e->rst))
		return dev_err_probe(dev, PTR_ERR(e->rst), "no DMA reset\n");
	ret = devm_add_action_or_reset(dev, ppe_edma_put_reset, e->rst);
	if (ret)
		return ret;

	/* ppe_edma_exit() leaves the engine in reset. No clock starts then. */
	reset_control_deassert(e->rst);
	clk = ppe_child_clk(ppe, e->np, "apb");
	if (IS_ERR(clk))
		return PTR_ERR(clk);
	clk = ppe_child_clk(ppe, e->np, "sys");
	if (IS_ERR(clk))
		return PTR_ERR(clk);
	e->clk_rate = clk_get_rate(clk);

	e->rx_size = PPE_RX_RING_SIZE;
	e->tx_size = PPE_TX_RING_SIZE;
	e->rx_coal.usecs = 30;
	e->rx_coal.frames = 32;
	e->rx_dim = true;
	for (i = 0; i < ARRAY_SIZE(e->table); i++)
		e->table[i] = i % PPE_RX_RINGS;
	ppe->edma = e;

	reset_control_assert(e->rst);
	fsleep(100);
	reset_control_deassert(e->rst);
	fsleep(100);
	ppe_edma_mask_all(ppe);
	ppe_wr(ppe, EDMA_PORT_CTRL, 0);

	ret = ppe_edma_irq(ppe, "misc");
	if (ret < 0)
		return ret;

	return devm_request_irq(dev, ret, ppe_edma_misc_irq, 0, "ppe-misc", ppe);
}

/*
 * Before another kernel takes the memory over. The ports are closed, and the engine
 * runs only if there are Wi-Fi interfaces. These get no more of it, and those that
 * go away later find it stopped.
 */
void ppe_edma_shutdown(struct ppe *ppe)
{
	struct ppe_edma *e = ppe->edma;

	guard(mutex)(&e->lock);

	if (ppe_edma_runs(e))
		ppe_edma_pause(ppe);
	e->off = true;
}
