// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * What stands between the decision about a frame and its port: the queues that a port
 * number from 64 on stands for, and the DMA engine's loop, which gives the frames of
 * some queues back to the switch. A test can stop the queues, count what waits in them,
 * and let it go.
 */

#include <linux/bitfield.h>
#include <linux/dma-direct.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/jhash.h>
#include <net/dsfield.h>

#include "ppe_edma.h"
#include "ppe_model.h"
#include "ppe_queue.h"

/* Counters of drops that a queue has. The first is that of green frames. */
#define PPE_MODEL_DROPS		6

/* A buffer of the switch's memory */
#define PPE_MODEL_BUF		256

/* The queues */

/**
 * ppe_model_queue_of() - the queue of a frame
 * @m: the model
 * @number: port number it is for
 * @prio: its priority
 * @hash: its hash
 *
 * Return: the number of the queue.
 */
unsigned int ppe_model_queue_of(struct ppe_model *m, unsigned int number,
				unsigned int prio, unsigned int hash)
{
	u32 map = *ppe_model_entry(m, PPE_TBL_UCAST_MAP,
				   PPE_UCAST_BY_PORT(0, number));
	unsigned int layout = FIELD_GET(PPE_UCAST_PROFILE, map);

	return FIELD_GET(PPE_UCAST_QUEUE, map) +
	       *ppe_model_entry(m, PPE_TBL_UCAST_PRI_MAP,
				layout * PPE_PRIOS + prio) +
	       *ppe_model_entry(m, PPE_TBL_UCAST_HASH_MAP, layout * 256 + hash);
}

/* Lists a table of the scheduler can name, 0 for every other table */
unsigned int ppe_model_lists(enum ppe_tbl_id id)
{
	switch (id) {
	case PPE_TBL_L0_C_SP:
	case PPE_TBL_L0_E_SP:
		return PPE_MODEL_L0_LISTS;
	case PPE_TBL_L1_C_SP:
	case PPE_TBL_L1_E_SP:
		return PPE_MODEL_L1_LISTS;
	default:
		return 0;
	}
}

bool ppe_model_list_ok(struct ppe_model *m, enum ppe_tbl_id id, u32 i)
{
	/* The list has 8 bits on the first level and 6 on the second. */
	return (*ppe_model_entry(m, id, i) & GENMASK(7, 0)) < ppe_model_lists(id);
}

/**
 * ppe_model_port_of() - where the scheduler sends the frames of a queue
 * @m: the model
 * @queue: the queue
 *
 * Return: the port, or -1 if it never comes to the queue.
 */
int ppe_model_port_of(struct ppe_model *m, unsigned int queue)
{
	u32 l0 = *ppe_model_entry(m, PPE_TBL_L0_FLOW_MAP, queue);
	unsigned int node = FIELD_GET(PPE_L0_NODE, l0), port;

	port = FIELD_GET(PPE_L1_PORT,
			 *ppe_model_entry(m, PPE_TBL_L1_FLOW_MAP, node));
	if (!ppe_model_list_ok(m, PPE_TBL_L0_C_SP,
			       node * 8 + FIELD_GET(PPE_L0_C_PRIO, l0)) ||
	    !ppe_model_list_ok(m, PPE_TBL_L0_E_SP,
			       node * 8 + FIELD_GET(PPE_L0_E_PRIO, l0)) ||
	    !ppe_model_list_ok(m, PPE_TBL_L1_C_SP, port * 8) ||
	    !ppe_model_list_ok(m, PPE_TBL_L1_E_SP, port * 8) ||
	    *ppe_model_entry(m, PPE_TBL_L0_PORT_MAP, queue) != port ||
	    *ppe_model_entry(m, PPE_TBL_L1_PORT_MAP, node) != port)
		return -1;

	return port;
}

/**
 * ppe_model_sends() - does a frame for a port leave there
 * @m: the model
 * @number: the port, or a number that stands for queues of one
 *
 * This is the way of a frame with priority and hash 0. The caller holds the
 * model's lock.
 *
 * Return: the port it leaves by, or -1 if its queue is closed or the scheduler
 * never comes to it.
 */
int ppe_model_sends(struct ppe_model *m, unsigned int number)
{
	unsigned int queue = ppe_model_queue_of(m, number, 0, 0);
	int port;

	if (*ppe_model_entry(m, PPE_TBL_ENQ_DIS, queue) ||
	    *ppe_model_entry(m, PPE_TBL_DEQ_DIS, queue))
		return -1;
	port = ppe_model_port_of(m, queue);

	return number < PPE_PORTS && port != number ? -1 : port;
}

/**
 * ppe_model_port_pays() - a frame leaves by a port of the switch
 * @m: the model
 * @port: the port
 *
 * Seen on an IPQ8074: with a shaper the port owes tokens for a frame that has left,
 * and gets new ones. If the shaper goes before that, the port sends nothing any more.
 *
 * Return: whether the frame leaves.
 */
bool ppe_model_port_pays(struct ppe_model *m, unsigned int port)
{
	struct ppe_port_shaper e;
	u32 *owes = ppe_model_entry(m, PPE_TBL_PORT_SHAPER_SIGN, port);

	ppe_unpack_port_shaper(ppe_model_entry(m, PPE_TBL_PORT_SHAPER, port), &e);
	if (e.enable) {
		*owes = 1;
		return true;
	}
	if (*owes & 1) {
		m->unsent++;
		return false;
	}

	return true;
}

/* Something that waits comes or goes. */
static void ppe_model_queue_wait(struct ppe_model *m, unsigned int queue, int n)
{
	u32 *grp, *uni = ppe_model_entry(m, PPE_TBL_AC_UNI_CNT, queue);
	struct ppe_ac_uni e;

	ppe_unpack_ac_uni(ppe_model_entry(m, PPE_TBL_AC_UNI, queue), &e);
	grp = ppe_model_entry(m, PPE_TBL_AC_GRP_CNT, e.group);
	*uni += n;
	*grp += n << 4;
	/* The number of the first frame is that of the queue. */
	if (queue < m->ppe->tbl[PPE_TBL_QUEUE_HEAD].count)
		*ppe_model_entry(m, PPE_TBL_QUEUE_HEAD, queue) =
			*uni ? FIELD_PREP(PPE_QUEUE_FIRST, queue) : PPE_QUEUE_EMPTY;
}

static unsigned int ppe_model_bufs(const struct sk_buff *skb)
{
	return DIV_ROUND_UP(skb->len, PPE_MODEL_BUF);
}

static void ppe_model_queue_drop(struct ppe_model *m, struct sk_buff *skb)
{
	(*ppe_model_entry(m, PPE_TBL_UNI_DROP_CNT,
			  PPE_MODEL_CB(skb)->queue * PPE_MODEL_DROPS))++;
	kfree_skb(skb);
}

/* Can whoever sent a frame be told to wait? That is a port, or the ring of the interfaces. */
static bool ppe_model_source_waits(struct ppe_model *m, unsigned int from)
{
	unsigned int source = PPE_BM_PORT(from);

	if (from >= PPE_PORTS)
		source = FIELD_GET(EDMA_TXDESC_FC_GROUP,
				   *ppe_model_reg(m, EDMA_TXDESC(PPE_LANE_RING) +
						     EDMA_TXDESC_CTRL));

	return from && *ppe_model_entry(m, PPE_TBL_BM_FC_MODE, source);
}

/*
 * Is there room in the queue? Seen on an IPQ8074: a dynamic limit is what the group has
 * left, times 2 to the power of the weight less 6. A group with its own limit switched
 * on lets nearly nothing pass. What is above the limit stays with a source that can wait,
 * unless the queue drops it all the same. It is counted for the queue here.
 */
static bool ppe_model_queue_room(struct ppe_model *m, const struct sk_buff *skb)
{
	unsigned int queue = PPE_MODEL_CB(skb)->queue, n = ppe_model_bufs(skb);
	unsigned int used, limit;
	struct ppe_ac_uni e;
	struct ppe_ac_grp g;

	ppe_unpack_ac_uni(ppe_model_entry(m, PPE_TBL_AC_UNI, queue), &e);
	ppe_unpack_ac_grp(ppe_model_entry(m, PPE_TBL_AC_GRP, e.group), &g);
	if (g.enable)
		ppe_model_bad(m, "an admission group has a limit of its own");
	if (!e.enable || (!e.force && ppe_model_source_waits(m, PPE_MODEL_CB(skb)->from)))
		return true;

	used = FIELD_GET(GENMASK(15, 4),
			 *ppe_model_entry(m, PPE_TBL_AC_GRP_CNT, e.group));
	limit = g.limit > used ? g.limit - used : 0;
	if (e.dynamic)
		limit = (limit << e.weight) >> 6;
	limit = min(limit, e.ceiling);

	return *ppe_model_entry(m, PPE_TBL_AC_UNI_CNT, queue) + n <= limit;
}

/**
 * ppe_model_queue_put() - a frame goes to a port number
 * @m: the model
 * @skb: the frame, as it leaves in the end. It is consumed.
 * @number: the port number
 * @prio: priority of the frame
 * @hash: its hash
 *
 * The caller holds the model's lock, and calls ppe_model_queues_run() after it
 * has let go of that.
 */
void ppe_model_queue_put(struct ppe_model *m, struct sk_buff *skb,
			 unsigned int number, unsigned int prio,
			 unsigned int hash)
{
	unsigned int queue = ppe_model_queue_of(m, number, prio, hash);

	m->queue = queue;
	PPE_MODEL_CB(skb)->queue = queue;
	PPE_MODEL_CB(skb)->number = number;
	if (queue >= PPE_UCAST_QUEUES ||
	    *ppe_model_entry(m, PPE_TBL_ENQ_DIS, queue)) {
		m->unsent++;
		kfree_skb(skb);
		return;
	}
	if (!ppe_model_queue_room(m, skb)) {
		ppe_model_queue_drop(m, skb);
		return;
	}
	ppe_model_queue_wait(m, queue, ppe_model_bufs(skb));
	__skb_queue_tail(&m->wait, skb);
}

/* Say that @n buffers more wait in a queue, or fewer, which no frame has. */
void ppe_model_waits(struct ppe_model *m, unsigned int queue, int n)
{
	guard(spinlock_irqsave)(&m->lock);
	ppe_model_queue_wait(m, queue, n);
}

/* The queue is flushed. */
void ppe_model_queue_empty(struct ppe_model *m, unsigned int queue)
{
	struct sk_buff *skb, *next;

	skb_queue_walk_safe(&m->wait, skb, next)
		if (PPE_MODEL_CB(skb)->queue == queue) {
			__skb_unlink(skb, &m->wait);
			kfree_skb(skb);
		}
	ppe_model_queue_wait(m, queue,
			     -*ppe_model_entry(m, PPE_TBL_AC_UNI_CNT, queue));
}

/* The loop */

static void *ppe_model_ring(struct ppe_model *m, u32 ba)
{
	return phys_to_virt(dma_to_phys(m->ppe->dev, *ppe_model_reg(m, ba)));
}

/*
 * A receive ring and the transmit ring with the same number have the same memory,
 * and the transmit ring's completions go where empty buffers are taken from. The
 * engine moves the receive ring's producer, the transmit ring's consumer and the
 * completions' producer, and the driver has to move the others.
 */
static bool ppe_model_loop(struct ppe_model *m, unsigned int ring,
			   const struct sk_buff *skb)
{
	u32 rx = EDMA_RXDESC(ring), tx = EDMA_TXDESC(ring), fill, cmpl, size, len;
	u32 mask, fmask, *prod, *fcons, *done, *cnt;
	struct sk_buff *copy;
	__le64 *desc, *empty;
	u64 w, bytes;
	u8 *to;

	fill = EDMA_RXFILL(*ppe_model_reg(m, EDMA_RXDESC2FILL_MAP(ring)) >>
			   EDMA_RING_MAP_SHIFT(ring) & 7);
	cmpl = m->ppe->soc->edma.txcmpl + ring * 0x1000;
	if (!(*ppe_model_reg(m, EDMA_PORT_CTRL) & EDMA_PORT_EN) ||
	    !(*ppe_model_reg(m, rx + EDMA_RXDESC_CTRL) & EDMA_RXDESC_EN) ||
	    !(*ppe_model_reg(m, tx + EDMA_TXDESC_CTRL) & EDMA_TXDESC_EN) ||
	    !(*ppe_model_reg(m, fill + EDMA_RXFILL_CTRL) & EDMA_RXFILL_EN) ||
	    m->edma.no_rx || m->edma.no_tx)
		return false;

	mask = FIELD_GET(EDMA_INDEX, *ppe_model_reg(m, rx + EDMA_RXDESC_SIZE)) - 1;
	size = *ppe_model_reg(m, fill + EDMA_RXFILL_SIZE);
	fmask = FIELD_GET(EDMA_INDEX, size) - 1;
	if (*ppe_model_reg(m, rx + EDMA_RXDESC_BA) !=
	    *ppe_model_reg(m, tx + EDMA_TXDESC_BA) ||
	    *ppe_model_reg(m, fill + EDMA_RXFILL_BA) !=
	    *ppe_model_reg(m, cmpl + EDMA_TXCMPL_BA) ||
	    mask != *ppe_model_reg(m, tx + EDMA_TXDESC_SIZE) - 1 ||
	    fmask != *ppe_model_reg(m, cmpl + EDMA_TXCMPL_SIZE) - 1 ||
	    !(*ppe_model_reg(m, cmpl + EDMA_TXCMPL_CTRL) & EDMA_TXCMPL_BUF_ADDR) ||
	    !(*ppe_model_reg(m, rx + EDMA_RXDESC_CTRL) & EDMA_RXDESC_BUF_ADDR) ||
	    (m->ppe->soc->edma.txcmpl_rings != m->ppe->soc->edma.txdesc_rings &&
	     (*ppe_model_reg(m, EDMA_TXDESC2CMPL_MAP(ring)) >>
	      EDMA_RING_MAP_SHIFT(ring) & 7) != ring))
		ppe_model_bad(m, "the rings of the loop do not fit together");

	prod = ppe_model_reg(m, rx + EDMA_RXDESC_PROD);
	fcons = ppe_model_reg(m, fill + EDMA_RXFILL_CONS);
	done = ppe_model_reg(m, cmpl + EDMA_TXCMPL_PROD);
	/* The queues wait when little of the ring is free. */
	if (((*ppe_model_reg(m, rx + EDMA_RXDESC_CONS) - *prod - 1) & mask) <=
	    FIELD_GET(EDMA_FC_OFF, *ppe_model_reg(m, rx + EDMA_RXDESC_FC)))
		return false;
	if (*fcons == *ppe_model_reg(m, fill + EDMA_RXFILL_PROD)) {
		m->edma.no_buf++;
		return false;
	}

	empty = ppe_model_ring(m, fill + EDMA_RXFILL_BA);
	desc = ppe_model_ring(m, rx + EDMA_RXDESC_BA);
	w = le64_to_cpu(empty[*fcons]);
	len = FIELD_GET(EDMA_RXFILL_BUF_SIZE, size) ?: FIELD_GET(EDMA_FILL_LEN, w);
	if (len < skb->len + EDMA_PREHEADER) {
		/* Seen on an IPQ8074: without a length the engine stops. */
		m->edma.no_rx = true;
		ppe_model_bad(m, "a buffer of the loop is too short");
		return false;
	}
	copy = skb_copy(skb, GFP_ATOMIC);
	if (!copy)
		return false;

#ifdef CONFIG_DMA_API_DEBUG
	debug_dma_sync_single_for_device(m->ppe->dev, lower_32_bits(w), len,
					 DMA_FROM_DEVICE);
	debug_dma_sync_single_for_device(m->ppe->dev, lower_32_bits(w), len,
					 DMA_TO_DEVICE);
#endif
	*fcons = (*fcons + 1) & fmask;
	to = phys_to_virt(dma_to_phys(m->ppe->dev, lower_32_bits(w)));
	memset(to, 0, EDMA_PREHEADER);
	skb_copy_bits(skb, 0, to + EDMA_PREHEADER, skb->len);
	desc[*prod] = cpu_to_le64(lower_32_bits(w) |
				  FIELD_PREP(EDMA_RX_LEN, skb->len));
	*prod = (*prod + 1) & mask;

	/* It is sent at once. */
	skb_copy_to_linear_data(copy, to + EDMA_PREHEADER, skb->len);
	*ppe_model_reg(m, tx + EDMA_TXDESC_PROD) = *prod;
	*ppe_model_reg(m, tx + EDMA_TXDESC_CONS) = *prod;
	cnt = ppe_model_reg(m, EDMA_TX_CNT(ring));
	bytes = (cnt[1] | (u64)cnt[2] << 32) + skb->len;
	cnt[0]++;
	cnt[1] = bytes;
	cnt[2] = bytes >> 32;
	empty[*done] = cpu_to_le64(lower_32_bits(w));
	*done = (*done + 1) & fmask;
	__skb_queue_tail(&m->again, copy);

	return true;
}

/* A frame of the port or queue @i has left. */
static void ppe_model_count(struct ppe_model *m, enum ppe_tbl_id id, unsigned int i,
			    unsigned int len)
{
	u32 *cnt = ppe_model_entry(m, id, i);
	u64 bytes = ((cnt[1] | (u64)cnt[2] << 32) + len) & PPE_FLOW_CNT_BYTES;

	cnt[0]++;
	cnt[1] = bytes;
	cnt[2] = bytes >> 32;
}

/*
 * The MAC counts a frame with its checksum, by the kind of its destination. Registers
 * of Qualcomm's qca-ssdk, hppe_mib_reg.h and hppe_xgmacmib_reg.h.
 */
static void ppe_model_mac_count(struct ppe_model *m, unsigned int port, const struct sk_buff *skb)
{
	const u8 *dst = skb->data;
	unsigned int kind = is_broadcast_ether_addr(dst) ? 2 : is_multicast_ether_addr(dst);
	u32 mux = *ppe_model_entry(m, PPE_TBL_PORT_MUX, 0), bytes, frames, *lo;
	bool xgmac = ppe_model_is_cppe(m) ?
		     port == 5 && mux & PPE_MUX_CPPE_PORT5_XGMAC :
		     (port == 5 && !(mux & PPE_MUX_HPPE_PORT5_GMAC)) ||
		     (port == 6 && !(mux & PPE_MUX_HPPE_PORT6_GMAC));

	if (xgmac) {
		static const u16 reg[] = { 0x864, 0x86c, 0x874 };

		bytes = PPE_XGMAC_MIB(port, 0x814);
		frames = PPE_XGMAC_MIB(port, reg[kind]);
	} else {
		static const u16 reg[] = { 0xf0, 0xa8, 0xa0 };

		bytes = PPE_GMAC_MIB(port, 0xcc);
		frames = PPE_GMAC_MIB(port, reg[kind]);
	}
	lo = &m->mib[bytes / 4];
	lo[0] += skb->len + ETH_FCS_LEN;
	if (lo[0] < skb->len + ETH_FCS_LEN)
		lo[1]++;
	m->mib[frames / 4]++;
	if (xgmac && !m->mib[frames / 4])
		m->mib[frames / 4 + 1]++;
}

/**
 * ppe_model_leave() - a frame leaves by a port
 * @m: the model
 * @skb: the frame, whose port is known
 *
 * The caller holds the model's lock.
 */
void ppe_model_leave(struct ppe_model *m, struct sk_buff *skb)
{
	unsigned int port = PPE_MODEL_CB(skb)->port, to;
	struct sk_buff *copy;

	ppe_model_count(m, PPE_TBL_PORT_TX_CNT, port, skb->len);
	if (port && port <= m->ppe->soc->gmacs)
		ppe_model_mac_count(m, port, skb);
	__skb_queue_tail(&m->edma.out, skb);
	if (!(*ppe_model_entry(m, PPE_TBL_PORT_MIRROR, port) & PPE_PORT_MIRROR_OUT))
		return;
	to = FIELD_GET(PPE_MIRROR_OUT, *ppe_model_entry(m, PPE_TBL_MIRROR, 0));
	if (to >= PPE_PORTS || to == port) {
		ppe_model_bad(m, "copies for a port that does not get them");
		return;
	}
	copy = skb_copy(skb, GFP_ATOMIC);
	if (!copy)
		return;
	PPE_MODEL_CB(copy)->port = to;
	PPE_MODEL_CB(copy)->number = 0;
	PPE_MODEL_CB(copy)->flow = 0;
	if (to == PPE_PORT_CPU) {
		PPE_MODEL_CB(copy)->code = EDMA_CODE_COPY_OUT;
		__skb_queue_tail(&m->copies, copy);
		return;
	}
	__skb_queue_tail(&m->edma.out, copy);
}

/**
 * ppe_model_copies_run() - give the host what has left for it
 * @m: the model
 *
 * These are the mirror's copies and frames for the number of an interface. What leaves
 * does so while the model's lock is held, and reception takes that lock. A frame that
 * finds no buffer is lost.
 */
void ppe_model_copies_run(struct ppe_model *m)
{
	struct ppe_model_rx info;
	struct ppe_model_cb *cb;
	struct sk_buff *skb;
	unsigned int ring;

	for (;;) {
		scoped_guard(spinlock_irqsave, &m->lock)
			skb = __skb_dequeue(&m->copies);
		if (!skb)
			return;
		cb = PPE_MODEL_CB(skb);
		ring = cb->number ? ppe_model_ring_of(m, cb->queue) : PPE_HOST_RXDESC(0);
		info = (struct ppe_model_rx) {
			.port = cb->from,
			.number = cb->number,
			.cpu_code = cb->code,
			.hash_type = cb->flow ? EDMA_RXPH_HASH_FLOW : 0,
			.hash = cb->flow ? cb->flow - 1 : 0,
		};
		ppe_model_edma_rx(m, ring, skb->data, skb->len, &info);
		kfree_skb(skb);
	}
}

/* A frame leaves its queue. Returns false if it has to wait. */
static bool ppe_model_queue_out(struct ppe_model *m, struct sk_buff *skb)
{
	unsigned int queue = PPE_MODEL_CB(skb)->queue, ring = 0;
	int port = ppe_model_port_of(m, queue);
	bool rings = false;

	if (port < 0 || *ppe_model_entry(m, PPE_TBL_DEQ_DIS, queue))
		return false;
	if (m->slow & BIT(port) || m->jam == queue + 1)
		return false;
	if (port != PPE_PORT_CPU && !ppe_model_port_pays(m, port))
		return false;
	if (port == PPE_PORT_CPU) {
		ring = ppe_model_ring_of(m, queue);
		rings = ring <= PPE_HOST_RXDESC(0) && ring > PPE_HOST_RXDESC(PPE_RX_RINGS);
	}
	if (port == PPE_PORT_CPU && !rings) {
		if (!(*ppe_model_reg(m, EDMA_LOOPBACK_CTRL) & BIT(ring)) ||
		    !(*ppe_model_reg(m, EDMA_LOOPBACK_CTRL) & EDMA_LOOPBACK_EN)) {
			ppe_model_bad(m, "a queue of the host's port without the loop");
			return false;
		}
		/* A full ring stops the queues that its row has. */
		if (!(ppe_model_entry(m, PPE_TBL_RING_QUEUE_MAP, ring)[queue / 32] &
		      BIT(queue % 32)))
			ppe_model_bad(m, "a full ring does not stop its queue");
		if (!ppe_model_loop(m, ring, skb))
			return false;
	}

	ppe_model_count(m, PPE_TBL_QUEUE_TX_CNT, queue, skb->len);
	ppe_model_queue_wait(m, queue, -ppe_model_bufs(skb));
	__skb_unlink(skb, &m->wait);
	if (rings) {
		__skb_queue_tail(&m->copies, skb);
		return true;
	}
	if (port == PPE_PORT_CPU) {
		kfree_skb(skb);
		return true;
	}
	PPE_MODEL_CB(skb)->port = port;
	if (PPE_MODEL_CB(skb)->number < PPE_PORTS)
		PPE_MODEL_CB(skb)->number = 0;
	ppe_model_leave(m, skb);

	return true;
}

/**
 * ppe_model_queues_run() - let go what waits in the queues
 * @m: the model
 *
 * Nothing happens as long as @still of the model is set. What the loop gives
 * back goes through the switch for the second time.
 */
void ppe_model_queues_run(struct ppe_model *m)
{
	struct sk_buff *skb, *next;
	struct sk_buff_head again;

	__skb_queue_head_init(&again);
	do {
		scoped_guard(spinlock_irqsave, &m->lock) {
			m->given = false;
			if (!m->still)
				skb_queue_walk_safe(&m->wait, skb, next)
					ppe_model_queue_out(m, skb);
			skb_queue_splice_init(&m->again, &again);
		}
		skb = __skb_dequeue(&again);
		while (skb) {
			struct ppe_model_fwd f = {};

			/* Without room for the host's copy the frame is lost. */
			ppe_model_l2_pass(m, PPE_PORT_CPU,
					  PPE_MODEL_CB(skb)->from, skb->data,
					  skb->len, PPE_HOST_RXDESC(0), &f);
			m->looped++;
			m->second = f;
			kfree_skb(skb);
			skb = __skb_dequeue(&again);
		}
	} while (!skb_queue_empty(&m->again));
	ppe_model_copies_run(m);
}

/**
 * ppe_model_prio_by() - priority that one of its sources gives a frame
 * @m: the model
 * @by: which source
 * @group: the group that the port of the frame names, 0 for a flow
 * @i: entry of the flow, the TOS byte, or PCP and DEI
 *
 * Assumed: on IPQ8074 a flow whose profile has priority 0 says nothing.
 *
 * Return: the priority, or -1 if the source says nothing.
 */
int ppe_model_prio_by(struct ppe_model *m, enum ppe_model_by by, unsigned int group,
		      unsigned int i)
{
	struct ppe_flow4 e;
	u32 v;

	if (ppe_model_is_cppe(m)) {
		if (by == PPE_MODEL_BY_TOS)
			i += PPE_MODEL_MAP_TOS(group);
		else if (by == PPE_MODEL_BY_TAG)
			i += PPE_MODEL_MAP_TAG(group);
		v = *ppe_model_entry(m, PPE_TBL_PRIO_MAP, i);
		return v & PPE_MODEL_MAP_EN ? FIELD_GET(PPE_MODEL_MAP_PRIO, v) : -1;
	}

	switch (by) {
	case PPE_MODEL_BY_FLOW:
		/* An IPv6 flow has its profile in the same place. */
		ppe_unpack_flow4(m->flow[i], &e);
		v = *ppe_model_entry(m, PPE_TBL_FLOW_QOS0, e.profile);
		return FIELD_GET(PPE_QOS_PRIO, v) ?: -1;
	case PPE_MODEL_BY_TOS:
		v = *ppe_model_entry(m, group ? PPE_TBL_DSCP_QOS1 : PPE_TBL_DSCP_QOS0, i >> 2);
		break;
	default:
		v = *ppe_model_entry(m, group ? PPE_TBL_PCP_QOS1 : PPE_TBL_PCP_QOS0, i);
		break;
	}

	return FIELD_GET(PPE_QOS_PRIO, v);
}

/**
 * ppe_model_prio() - priority of a frame
 * @m: the model
 * @f: what the switch knows about it
 * @ip: its IP header, or NULL if it has none
 *
 * Each source has a rank at the port that the frame came in by, and of those that say
 * something the one with the highest rank counts. A frame without a C-tag is looked up as
 * one with priority 0.
 *
 * Return: the priority.
 */
unsigned int ppe_model_prio(struct ppe_model *m, const struct ppe_model_fwd *f,
			    const void *ip)
{
	struct ppe_mru_mtu e;
	struct {
		int prio, rank;
	} by[3] = {};
	unsigned int prio = 0, i;
	int best = -1;
	u32 v;

	ppe_unpack_mru_mtu(ppe_model_entry(m, PPE_TBL_MRU_MTU, f->from), &e);
	if (!ppe_model_is_cppe(m)) {
		v = *ppe_model_entry(m, PPE_TBL_PORT_QOS, f->from);
		e.prec_acl = FIELD_GET(PPE_QOS_PREC_ACL, v);
		e.prec_flow = FIELD_GET(PPE_QOS_PREC_FLOW, v);
		e.prec_dscp = FIELD_GET(PPE_QOS_PREC_DSCP, v);
		e.prec_pcp = FIELD_GET(PPE_QOS_PREC_PCP, v);
		e.pcp_group = FIELD_GET(PPE_QOS_PCP_GROUP, v);
		e.dscp_group = FIELD_GET(PPE_QOS_DSCP_GROUP, v);
	}

	if (f->has_prio) {
		best = e.prec_acl;
		prio = f->prio;
	}
	by[PPE_MODEL_BY_FLOW].rank = e.prec_flow;
	by[PPE_MODEL_BY_FLOW].prio =
		f->routed ? ppe_model_prio_by(m, PPE_MODEL_BY_FLOW, 0, f->flow) : -1;
	by[PPE_MODEL_BY_TOS].rank = e.prec_dscp;
	by[PPE_MODEL_BY_TOS].prio =
		ip ? ppe_model_prio_by(m, PPE_MODEL_BY_TOS, e.dscp_group,
				       *(const u8 *)ip >> 4 == 4 ? ipv4_get_dsfield(ip) :
								   ipv6_get_dsfield(ip)) : -1;
	/* PCP and DEI are the highest bits of the tag. */
	by[PPE_MODEL_BY_TAG].rank = e.prec_pcp;
	by[PPE_MODEL_BY_TAG].prio =
		ppe_model_prio_by(m, PPE_MODEL_BY_TAG, e.pcp_group,
				  f->now.c ? f->now.c_tci / VLAN_CFI_MASK : 0);
	for (i = 0; i < ARRAY_SIZE(by); i++) {
		if (by[i].prio < 0 || by[i].rank <= best)
			continue;
		best = by[i].rank;
		prio = by[i].prio;
	}

	return prio;
}
