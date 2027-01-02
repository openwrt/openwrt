// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The loop: some of the host's queues go to a receive ring whose frames the
 * engine sends again by itself. They come back into the switch with the header
 * they left it with, and are handled a second time.
 *
 * The transmit ring reads the receive descriptors, and the fill ring the
 * completions, so nothing is copied and no frame costs the CPU anything. Three
 * indices are not moved by the engine. ppe_loop_turn() moves them for all frames
 * since its last call.
 */

#include <linux/dma-mapping.h>
#include <linux/iopoll.h>
#include <linux/slab.h>
#include <net/page_pool/helpers.h>

#include "ppe_edma.h"
#include "ppe_queue.h"

/* Free entries of the ring at which its queues stop and go on */
#define PPE_LOOP_FC_OFF		64
#define PPE_LOOP_FC_ON		128

/* No port of the host's transmit rings is counted here. */
#define PPE_LOOP_GROUP		7

/**
 * struct ppe_loop - the loop, if something is shaped
 * @lock: covers the indices and @run
 * @run: the engine runs with it
 * @queues: queues of the host's port that go into it
 * @done: frames that were sent when the indices were moved last
 * @desc: received frames, which are frames to send for the transmit ring
 * @fill: empty buffers, which the completion ring gives back
 * @desc_dma: address of @desc
 * @fill_dma: address of @fill
 * @pool: maps the buffers
 * @pages: two buffers each
 */
struct ppe_loop {
	spinlock_t lock;
	bool run;
	DECLARE_BITMAP(queues, PPE_UCAST_QUEUES);
	u16 done;
	__le64 *desc;
	__le64 *fill;
	dma_addr_t desc_dma;
	dma_addr_t fill_dma;
	struct page_pool *pool;
	struct page *pages[PPE_LOOP_PAGES];
};

static u32 ppe_loop_txcmpl(const struct ppe *ppe)
{
	return ppe->soc->edma.txcmpl + PPE_LOOP_RING * 0x1000;
}

/* Does the queue go into the loop? */
bool ppe_loop_has(const struct ppe *ppe, u16 queue)
{
	const struct ppe_loop *l = ppe->edma->loop;

	return l && queue < PPE_UCAST_QUEUES && test_bit(queue, l->queues);
}

static void ppe_loop_serve(struct ppe *ppe, bool serve)
{
	const struct ppe_loop *l = ppe->edma->loop;
	unsigned int i;

	for_each_set_bit(i, l->queues, PPE_UCAST_QUEUES)
		ppe_queue_serve(ppe, i, serve);
}

/* The engine is fresh from its reset: all indices are the same. */
void ppe_loop_setup(struct ppe *ppe)
{
	u32 cmpl = ppe_loop_txcmpl(ppe), send = EDMA_TXDESC(PPE_LOOP_RING);
	u32 recv = EDMA_RXDESC(PPE_LOOP_RING), fill = EDMA_RXFILL(PPE_LOOP_FILL);
	struct ppe_loop *l = ppe->edma->loop;
	unsigned int i;

	if (!l)
		return;

	for (i = 0; i < PPE_LOOP_SIZE; i++) {
		struct page *page = l->pages[i * PPE_LOOP_BUF_SIZE / PAGE_SIZE];

		l->fill[i] = cpu_to_le64((page_pool_get_dma_addr(page) +
					  i * PPE_LOOP_BUF_SIZE % PAGE_SIZE) |
					 (u64)PPE_LOOP_BUF_SIZE << 32);
	}
	dma_wmb();

	ppe_wr(ppe, cmpl + EDMA_TXCMPL_BA, lower_32_bits(l->fill_dma));
	ppe_wr(ppe, cmpl + EDMA_TXCMPL_SIZE, PPE_LOOP_SIZE);
	ppe_wr(ppe, cmpl + EDMA_TXCMPL_CTRL, EDMA_TXCMPL_BUF_ADDR);
	ppe_wr(ppe, cmpl + EDMA_TXCMPL_CONS, 0);

	ppe_wr(ppe, send + EDMA_TXDESC_BA, lower_32_bits(l->desc_dma));
	ppe_wr(ppe, send + EDMA_TXDESC_SIZE, PPE_LOOP_SIZE);
	ppe_wr(ppe, send + EDMA_TXDESC_PROD, 0);

	/* The length is given here: a completion has none. */
	ppe_wr(ppe, fill + EDMA_RXFILL_BA, lower_32_bits(l->fill_dma));
	ppe_wr(ppe, fill + EDMA_RXFILL_SIZE, PPE_LOOP_SIZE |
	       FIELD_PREP(EDMA_RXFILL_BUF_SIZE, PPE_LOOP_BUF_SIZE));

	ppe_wr(ppe, recv + EDMA_RXDESC_BA, lower_32_bits(l->desc_dma));
	ppe_wr(ppe, recv + EDMA_RXDESC_SIZE, PPE_LOOP_SIZE |
	       FIELD_PREP(EDMA_RXDESC_PL_OFFSET, EDMA_PREHEADER));
	ppe_wr(ppe, recv + EDMA_RXDESC_FC,
	       FIELD_PREP(EDMA_FC_OFF, PPE_LOOP_FC_OFF) |
	       FIELD_PREP(EDMA_FC_ON, PPE_LOOP_FC_ON));
	ppe_wr(ppe, recv + EDMA_RXDESC_CONS, 0);

	ppe_wr(ppe, EDMA_LOOPBACK_CTRL,
	       EDMA_LOOPBACK_EN | BIT(PPE_LOOP_RING));
}

/* The engine takes frames from here on. */
void ppe_loop_enable(struct ppe *ppe)
{
	struct ppe_loop *l = ppe->edma->loop;

	if (!l)
		return;

	ppe_wr(ppe, EDMA_RXDESC(PPE_LOOP_RING) + EDMA_RXDESC_CTRL,
	       EDMA_RXDESC_EN | EDMA_RXDESC_BUF_ADDR | EDMA_RXDESC_LOOP);
	ppe_wr(ppe, EDMA_RXFILL(PPE_LOOP_FILL) + EDMA_RXFILL_CTRL,
	       EDMA_RXFILL_EN);
	ppe_wr(ppe, EDMA_RXFILL(PPE_LOOP_FILL) + EDMA_RXFILL_PROD,
	       PPE_LOOP_SIZE - 1);
	ppe_wr(ppe, EDMA_TXDESC(PPE_LOOP_RING) + EDMA_TXDESC_CTRL,
	       EDMA_TXDESC_EN | FIELD_PREP(EDMA_TXDESC_FC_GROUP, PPE_LOOP_GROUP));

	scoped_guard(spinlock_bh, &l->lock) {
		l->done = 0;
		l->run = true;
	}
	ppe_loop_serve(ppe, true);
}

/**
 * ppe_loop_turn() - give the engine back what it has sent
 * @ppe: the packet engine
 *
 * A loop that is not turned for too long takes no more frames, and they wait in
 * its queues.
 *
 * Return: frames sent since the last call.
 */
unsigned int ppe_loop_turn(struct ppe *ppe)
{
	struct ppe_loop *l = ppe->edma->loop;
	u32 sent, done;
	u16 n;

	guard(spinlock_bh)(&l->lock);

	if (!l->run)
		return 0;

	sent = ppe_rd(ppe, EDMA_TXDESC(PPE_LOOP_RING) + EDMA_TXDESC_CONS);
	done = ppe_rd(ppe, ppe_loop_txcmpl(ppe) + EDMA_TXCMPL_PROD);
	sent &= PPE_LOOP_SIZE - 1;
	done &= PPE_LOOP_SIZE - 1;

	ppe_wr(ppe, EDMA_RXDESC(PPE_LOOP_RING) + EDMA_RXDESC_CONS, sent);
	ppe_wr(ppe, EDMA_RXFILL(PPE_LOOP_FILL) + EDMA_RXFILL_PROD,
	       (done - 1) & (PPE_LOOP_SIZE - 1));
	ppe_wr(ppe, ppe_loop_txcmpl(ppe) + EDMA_TXCMPL_CONS, done);

	n = (done - l->done) & (PPE_LOOP_SIZE - 1);
	l->done = done;

	return n;
}

static bool ppe_loop_empty(struct ppe *ppe)
{
	u32 got = ppe_rd(ppe, EDMA_RXDESC(PPE_LOOP_RING) + EDMA_RXDESC_PROD);
	u32 done = ppe_rd(ppe, ppe_loop_txcmpl(ppe) + EDMA_TXCMPL_PROD);

	return !((got ^ done) & (PPE_LOOP_SIZE - 1));
}

/* The engine is about to stop. What waits in the queues stays there. */
void ppe_loop_drain(struct ppe *ppe)
{
	struct ppe_loop *l = ppe->edma->loop;
	bool empty;

	if (!l)
		return;

	ppe_loop_serve(ppe, false);
	/* A frame may be on its way out of the switch. */
	fsleep(20);
	if (!ppe->edma->dead &&
	    read_poll_timeout(ppe_loop_empty, empty, empty, 20, 100000, false,
			      ppe))
		dev_warn(ppe->dev, "the loop does not empty\n");

	guard(spinlock_bh)(&l->lock);

	l->run = false;
}

static void ppe_loop_free(struct ppe *ppe, struct ppe_loop *l)
{
	size_t len = PPE_LOOP_SIZE * sizeof(__le64);
	unsigned int i;

	for (i = 0; i < PPE_LOOP_PAGES && l->pages[i]; i++)
		page_pool_put_full_page(l->pool, l->pages[i], false);
	page_pool_destroy(l->pool);
	if (l->fill)
		dma_free_coherent(ppe->dev, len, l->fill, l->fill_dma);
	if (l->desc)
		dma_free_coherent(ppe->dev, len, l->desc, l->desc_dma);
	kfree(l);
}

static struct ppe_loop *ppe_loop_alloc(struct ppe *ppe)
{
	/*
	 * The CPU never looks into a buffer, but what it has written to the page before
	 * must not go to memory over a frame.
	 */
	struct page_pool_params pp = {
		.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		.nid = NUMA_NO_NODE,
		.dev = ppe->dev,
		.dma_dir = DMA_BIDIRECTIONAL,
		.max_len = PAGE_SIZE,
	};
	size_t len = PPE_LOOP_SIZE * sizeof(__le64);
	struct ppe_loop *l;
	unsigned int i;

	l = kzalloc_obj(*l);
	if (!l)
		return NULL;

	spin_lock_init(&l->lock);
	l->desc = dma_alloc_coherent(ppe->dev, len, &l->desc_dma, GFP_KERNEL);
	l->fill = dma_alloc_coherent(ppe->dev, len, &l->fill_dma, GFP_KERNEL);
	l->pool = page_pool_create(&pp);
	if (IS_ERR(l->pool))
		l->pool = NULL;
	if (!l->desc || !l->fill || !l->pool)
		goto err;

	for (i = 0; i < PPE_LOOP_PAGES; i++) {
		l->pages[i] = page_pool_alloc_pages(l->pool, GFP_KERNEL);
		if (!l->pages[i])
			goto err;
	}

	return l;

err:
	ppe_loop_free(ppe, l);

	return NULL;
}

/* Which queues wait when the ring is full. */
static void ppe_loop_ring_map(struct ppe *ppe, const unsigned long *queues)
{
	u32 w[PPE_TBL_MAX_WORDS] = {};

	bitmap_to_arr32(w, queues, PPE_UCAST_QUEUES);
	ppe_tbl_set(ppe, PPE_TBL_RING_QUEUE_MAP, PPE_LOOP_RING, w);
}

/**
 * ppe_loop_start() - have queues of the host's port go into the loop
 * @ppe: the packet engine
 * @queues: which of them
 *
 * The engine is reset for it. Nothing is lost by that.
 *
 * Return: 0 or -ENOMEM.
 */
int ppe_loop_start(struct ppe *ppe, const unsigned long *queues)
{
	struct ppe_loop *l;

	l = ppe_loop_alloc(ppe);
	if (!l)
		return -ENOMEM;

	bitmap_copy(l->queues, queues, PPE_UCAST_QUEUES);
	ppe_loop_ring_map(ppe, queues);
	ppe_edma_loop_swap(ppe, &l);

	return 0;
}

/* Its queues are closed and empty. */
void ppe_loop_stop(struct ppe *ppe)
{
	struct ppe_loop *l = NULL;

	ppe_edma_loop_swap(ppe, &l);
	ppe_tbl_clear(ppe, PPE_TBL_RING_QUEUE_MAP, PPE_LOOP_RING);
	ppe_loop_free(ppe, l);
}
