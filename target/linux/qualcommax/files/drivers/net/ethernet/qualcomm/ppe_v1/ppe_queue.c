// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The switch's memory, its queues and their scheduler. A queue belongs to a
 * node, a node to a port. A node has two lists: sparse frames go first. The
 * queues of a list take turns by their weights, and so do the nodes of a port.
 */

#include <linux/bitmap.h>
#include <linux/device.h>
#include <linux/if_ether.h>
#include <linux/iopoll.h>
#include <linux/pkt_sched.h>
#include <linux/units.h>

#include "ppe_queue.h"

#define PPE_MCAST_CPU		16
#define PPE_MCAST_PORT		4
#define PPE_MCAST_CLASSES	2

#define PPE_NODE_PRIOS		8
#define PPE_NODE_LISTS		4
#define PPE_SRC_PROFILES	4
#define PPE_CPU_CODES		256
#define PPE_HASHES		256

/*
 * Sources of frames for the buffer manager: the DMA engine's flow-control
 * groups, then the ports from port 1 on, then the chip's own.
 */
#define PPE_BM_SOURCES		15

/* Clocks between two fillings of a token bucket, by kind */
#define PPE_SLOT_PORT		8
#define PPE_SLOT_QUEUE		300
#define PPE_SLOT_NODE		64
#define PPE_SLOT_METER		600

/* Of a port's rate, what each queue for sparse frames may take before the others */
#define PPE_PART_VOICE		8
#define PPE_BURST_VOICE		(4 * ETH_FRAME_LEN)

/* The same for frames to the host, whose rate nobody knows, in bit/s */
#define PPE_HOST_VOICE		(100 * HZ_PER_MHZ)

/* Kinds of drops a queue counts. The first ones are early, before it is full. */
#define PPE_UNI_DROPS		6
#define PPE_UNI_EARLY		3
#define PPE_MUL_DROPS		3
#define PPE_MUL_DROP_PORT	256	/* entries per port */

/*
 * What a queue holds back when it is full again after a drop, in buffers. The
 * numbers here and below are those of Qualcomm's switch driver.
 */
#define PPE_RESUME		36

/*
 * The sparse class has @sparse queues, each of the others has @spread. The hash of
 * a frame chooses one of them, but with @lanes the port number does. The sparse
 * ones come first then, so that every lane stays within the set. The first of them
 * has a port number of its own, and with classes the second one is for frames that are
 * sparse for their DSCP: it is so many queues after a lane's as @said. With @ds3 no
 * frame is for the class of video.
 */
static const struct {
	u8 classes;
	u8 spread;
	u8 sparse;
	bool lanes;
	u8 said;
	bool ds3;
} ppe_layout[PPE_QLAYOUTS] = {
	[PPE_QLAYOUT_HOST]	= { 1, 4, 4 },
	[PPE_QLAYOUT_2X4]	= { 1, 4, 4 },
	[PPE_QLAYOUT_2X2]	= { 1, 2, 2 },
	[PPE_QLAYOUT_LANES_6]	= { 1, 6, 2, true },
	[PPE_QLAYOUT_LANES_3X2]	= { 3, 2, 2, true, 1 },
	[PPE_QLAYOUT_LANES_3X2_ODD] = { 3, 2, 2, true, 0 },
	[PPE_QLAYOUT_LANES_DS3]	= { 3, 2, 2, true, 1, true },
	[PPE_QLAYOUT_LANES_DS3_ODD] = { 3, 2, 2, true, 0, true },
	[PPE_QLAYOUT_ONE]	= { 1, 1, 0, true },
};

/* Where the queues of a class begin. The sparse one is the last class. */
static unsigned int ppe_layout_first(enum ppe_qlayout layout,
				     unsigned int class)
{
	unsigned int classes = ppe_layout[layout].classes;

	if (!ppe_layout[layout].lanes)
		return class * ppe_layout[layout].spread;

	return class == classes ? 0 : ppe_layout[layout].sparse +
				      class * ppe_layout[layout].spread;
}

static unsigned int ppe_layout_size(enum ppe_qlayout layout)
{
	return ppe_layout[layout].classes * ppe_layout[layout].spread +
	       ppe_layout[layout].sparse;
}

static unsigned int ppe_qset_size(const struct ppe_qset *s)
{
	return ppe_layout_size(s->layout);
}

/* The first queue of a class */
u16 ppe_qset_first(const struct ppe_qset *s, unsigned int class)
{
	return s->first + ppe_layout_first(s->layout, class);
}

/*
 * Put a queue on one of a node's lists. What a queue sends beyond the rate that it
 * is guaranteed is on the lowest one, and comes after all that is guaranteed. All
 * queues of the node stop if this is done while something waits in this one.
 */
static void ppe_queue_attach(struct ppe *ppe, u16 queue,
			     const struct ppe_qnode *at, u8 prio, u16 weight)
{
	ppe_reg_set(ppe, PPE_TBL_L0_FLOW_MAP, queue,
		    FIELD_PREP(PPE_L0_NODE, at->node) |
		    FIELD_PREP(PPE_L0_C_PRIO, prio) |
		    FIELD_PREP(PPE_L0_C_WEIGHT, weight) |
		    FIELD_PREP(PPE_L0_E_WEIGHT, weight));
	ppe_reg_set(ppe, PPE_TBL_L0_PORT_MAP, queue, at->port);
}

/**
 * ppe_qnode_alloc() - take a scheduler node
 * @ppe: the packet engine
 * @at: the node
 * @port: physical port
 * @owner: name of the holder for debugfs
 *
 * Return: 0 or -ENOSPC.
 */
int ppe_qnode_alloc(struct ppe *ppe, struct ppe_qnode *at, u8 port,
		    const char *owner)
{
	u32 entry = port * PPE_NODE_PRIOS;
	int node, drr;
	unsigned int i;

	node = ppe_res_get(ppe, PPE_RES_NODE, 1, 1, owner);
	if (node < 0)
		return node;

	drr = ppe_res_get(ppe, PPE_RES_DRR, PPE_NODE_LISTS, 1, owner);
	if (drr < 0) {
		ppe_res_put(ppe, PPE_RES_NODE, node, 1);
		return drr;
	}

	at->port = port;
	at->node = node;
	at->drr = drr;
	for (i = 0; i < PPE_NODE_LISTS; i++) {
		ppe_reg_set(ppe, PPE_TBL_L0_C_SP, node * PPE_NODE_PRIOS + i,
			    drr + i);
		ppe_reg_set(ppe, PPE_TBL_L0_E_SP, node * PPE_NODE_PRIOS + i,
			    drr + i);
	}

	ppe_reg_set(ppe, PPE_TBL_L1_FLOW_MAP, node,
		    FIELD_PREP(PPE_L1_PORT, port) |
		    FIELD_PREP(PPE_L1_C_WEIGHT, 1) |
		    FIELD_PREP(PPE_L1_E_WEIGHT, 1));
	/* There are 36 lists here, too few for one per port and priority. */
	ppe_reg_set(ppe, PPE_TBL_L1_C_SP, entry, port);
	ppe_reg_set(ppe, PPE_TBL_L1_E_SP, entry, port);
	ppe_reg_set(ppe, PPE_TBL_L1_PORT_MAP, node, port);

	return 0;
}

/* No queue is on it any more. */
void ppe_qnode_free(struct ppe *ppe, const struct ppe_qnode *at)
{
	ppe_res_put(ppe, PPE_RES_DRR, at->drr, PPE_NODE_LISTS);
	ppe_res_put(ppe, PPE_RES_NODE, at->node, 1);
}

void ppe_queue_serve(struct ppe *ppe, u16 queue, bool serve)
{
	ppe_reg_set(ppe, PPE_TBL_DEQ_DIS, queue, !serve);
}

static void ppe_queue_open(struct ppe *ppe, u16 queue, bool open)
{
	ppe_reg_set(ppe, PPE_TBL_ENQ_DIS, queue, !open);
	ppe_queue_serve(ppe, queue, open);
}

/*
 * There is one flush command. With its clock gated the queue manager takes far
 * longer for it.
 */
static void ppe_flush_begin(struct ppe *ppe)
{
	mutex_lock(&ppe->flush);
	ppe_reg_update(ppe, PPE_TBL_CLK_GATE, 0, PPE_CLK_GATE_QM, 0);
}

static void ppe_flush_end(struct ppe *ppe)
{
	ppe_reg_update(ppe, PPE_TBL_CLK_GATE, 0, PPE_CLK_GATE_QM,
		       PPE_CLK_GATE_QM);
	mutex_unlock(&ppe->flush);
}

static int ppe_queue_flush(struct ppe *ppe, u16 queue, u8 port)
{
	u32 val;
	int ret;

	ppe_wr(ppe, PPE_QM_FLUSH, FIELD_PREP(PPE_FLUSH_QUEUE, queue) |
				  FIELD_PREP(PPE_FLUSH_PORT, port) |
				  PPE_FLUSH_BUSY);
	ret = read_poll_timeout(ppe_rd, val, !(val & PPE_FLUSH_BUSY), 10, 10000,
				false, ppe, PPE_QM_FLUSH);
	if (!ret && !(val & PPE_FLUSH_OK))
		ret = -EIO;
	if (ret)
		dev_warn(ppe->dev, "queue %u of port %u did not flush: %d\n",
			 queue, port, ret);

	return ret;
}

/*
 * The limit follows what the group has left, up to @ceiling buffers: a quarter of
 * it, and twice as much, which is the most there is, in another group than the
 * first. So a queue may have 2^(weight - 6) times what is left. Without @dynamic it
 * is as much as is left.
 *
 * What was sent by one that can be told to wait, the host or a port with pause, is not
 * dropped in the first group. In the others are the queues of a shaper. A client that
 * fills one of them would have the ring or the port wait with all that is behind it, so
 * they drop whatever comes. The shaper has the senders slow down long before. Should it
 * ever not, the last quarter drops ever more frames, and not all of them at once.
 */
static void ppe_queue_limit(struct ppe *ppe, u16 queue, u16 ceiling, u8 group)
{
	struct ppe_ac_uni e = {
		.enable = 1,
		.wred = !!group,
		.force = !!group,
		.group = group,
		.dynamic = 1,
		.weight = group ? 7 : 4,
		.ceiling = ceiling,
		.gap_grn_min = group ? ceiling / 4 : 0,
		.grn_resume = PPE_RESUME,
	};

	ppe_entry_set(ppe, AC_UNI, queue, ac_uni, &e);
}

/* The list that a queue is on. A sparse one that others may not join is the first. */
static u8 ppe_qset_prio(const struct ppe_qset *s, unsigned int i)
{
	i -= ppe_layout_first(s->layout, ppe_layout[s->layout].classes);
	if (i >= ppe_layout[s->layout].sparse)
		return 0;

	return i < ppe_layout[s->layout].said ? 2 : 1;
}

/**
 * ppe_qset_weigh() - say how much the queues of a class get in their turn
 * @ppe: the packet engine
 * @s: the set
 * @class: one of its classes, not the sparse one
 * @weight: from 1 on. It counts against the other queues of the node.
 */
void ppe_qset_weigh(struct ppe *ppe, const struct ppe_qset *s,
		    unsigned int class, u16 weight)
{
	unsigned int i;

	for (i = 0; i < ppe_layout[s->layout].spread; i++)
		ppe_reg_update(ppe, PPE_TBL_L0_FLOW_MAP,
			       ppe_qset_first(s, class) + i,
			       PPE_L0_C_WEIGHT | PPE_L0_E_WEIGHT,
			       FIELD_PREP(PPE_L0_C_WEIGHT, weight) |
			       FIELD_PREP(PPE_L0_E_WEIGHT, weight));
}

/**
 * ppe_qset_lead() - have the first queue of each class go before all others
 * @ppe: the packet engine
 * @s: the set, which takes no frames yet
 */
void ppe_qset_lead(struct ppe *ppe, const struct ppe_qset *s)
{
	unsigned int i;

	for (i = 0; i < ppe_layout[s->layout].classes; i++)
		ppe_queue_attach(ppe, ppe_qset_first(s, i), &s->at,
				 PPE_NODE_LISTS - 1, 1);
}

/**
 * ppe_qset_join() - take queues and put them on a node that is there
 * @ppe: the packet engine
 * @s: the set
 * @layout: how many queues, and for what
 * @at: the node
 * @owner: name of the holder for debugfs
 *
 * The set takes no frame before ppe_qset_open().
 *
 * Return: 0 or -ENOSPC.
 */
int ppe_qset_join(struct ppe *ppe, struct ppe_qset *s, enum ppe_qlayout layout,
		  const struct ppe_qnode *at, const char *owner)
{
	unsigned int n = ppe_layout_size(layout), i;
	int first;

	first = ppe_res_get(ppe, PPE_RES_QUEUE, n, n, owner);
	if (first < 0)
		return first;

	s->first = first;
	s->layout = layout;
	for (i = 0; i < n; i++) {
		ppe_queue_open(ppe, first + i, false);
		ppe_queue_limit(ppe, first + i, ppe->soc->queue_ceiling, 0);
	}
	s->at = *at;
	for (i = 0; i < n; i++)
		ppe_queue_attach(ppe, first + i, at, ppe_qset_prio(s, i), 1);

	return 0;
}

/* Nothing may name the set any more. Its node stays. */
void ppe_qset_leave(struct ppe *ppe, struct ppe_qset *s)
{
	unsigned int i;

	ppe_qset_open(ppe, s, false);
	ppe_qset_flush(ppe, s);
	for (i = 0; i < ppe_qset_size(s); i++) {
		ppe_tbl_clear(ppe, PPE_TBL_L0_SHAPER, s->first + i);
		ppe_tbl_clear(ppe, PPE_TBL_L0_CREDIT, s->first + i);
	}
	ppe_res_put(ppe, PPE_RES_QUEUE, s->first, ppe_qset_size(s));
}

/**
 * ppe_qset_alloc() - take queues and have them sent out of a port
 * @ppe: the packet engine
 * @s: the set
 * @layout: how many queues, and for what
 * @port: physical port
 * @owner: name of the holder for debugfs
 *
 * The set has a node of its own. It takes no frame before ppe_qset_open().
 *
 * Return: 0 or -ENOSPC.
 */
int ppe_qset_alloc(struct ppe *ppe, struct ppe_qset *s, enum ppe_qlayout layout,
		   u8 port, const char *owner)
{
	struct ppe_qnode at;
	int ret;

	ret = ppe_qnode_alloc(ppe, &at, port, owner);
	if (ret)
		return ret;

	ret = ppe_qset_join(ppe, s, layout, &at, owner);
	if (ret)
		ppe_qnode_free(ppe, &at);

	return ret;
}

/* Nothing may name the set any more. */
void ppe_qset_free(struct ppe *ppe, struct ppe_qset *s)
{
	ppe_qset_leave(ppe, s);
	ppe_qnode_free(ppe, &s->at);
}

/* A closed set drops what is sent to it and keeps what it holds. */
void ppe_qset_open(struct ppe *ppe, const struct ppe_qset *s, bool open)
{
	unsigned int i;

	for (i = 0; i < ppe_qset_size(s); i++)
		ppe_queue_open(ppe, s->first + i, open);
}

/* A set that is not served fills. */
void ppe_qset_serve(struct ppe *ppe, const struct ppe_qset *s, bool serve)
{
	unsigned int i;

	for (i = 0; i < ppe_qset_size(s); i++)
		ppe_queue_serve(ppe, s->first + i, serve);
}

/**
 * ppe_qset_flush() - drop what a closed set holds
 * @ppe: the packet engine
 * @s: the set
 *
 * Return: 0 or the last error.
 */
int ppe_qset_flush(struct ppe *ppe, const struct ppe_qset *s)
{
	unsigned int i;
	int ret, err = 0;

	ppe_flush_begin(ppe);
	for (i = 0; i < ppe_qset_size(s); i++) {
		ret = ppe_queue_flush(ppe, s->first + i, s->at.port);
		if (ret)
			err = ret;
	}
	ppe_flush_end(ppe);

	return err;
}

/**
 * ppe_qset_limit() - have queues of a set hold less
 * @ppe: the packet engine
 * @s: the set
 * @from: the first of the queues
 * @to: the one after the last
 * @ceiling: what each may hold, in buffers
 * @group: admission group, not the first one
 */
void ppe_qset_limit(struct ppe *ppe, const struct ppe_qset *s,
		    unsigned int from, unsigned int to, u16 ceiling, u8 group)
{
	for (; from < to; from++)
		ppe_queue_limit(ppe, s->first + from, ceiling, group);
}

/* Buffers that all queues of an admission group may hold together */
void ppe_group_limit(struct ppe *ppe, u8 group, u16 limit)
{
	const struct ppe_ac_grp e = { .limit = limit };

	ppe_entry_set(ppe, AC_GRP, group, ac_grp, &e);
}

/* Buffers that wait in the queues of an admission group */
unsigned int ppe_group_depth(struct ppe *ppe, u8 group)
{
	u32 val;

	ppe_tbl_read(ppe, PPE_TBL_AC_GRP_CNT, group, &val);

	return FIELD_GET(PPE_AC_GRP_PENDING, val);
}

/* Buffers that wait in a queue */
unsigned int ppe_queue_depth(struct ppe *ppe, u16 queue)
{
	u32 val;

	ppe_tbl_read(ppe, PPE_TBL_AC_UNI_CNT, queue, &val);

	return FIELD_GET(PPE_AC_UNI_PENDING, val);
}

/* Bytes that a queue has sent, which start from 0 again */
u32 ppe_queue_sent(struct ppe *ppe, u16 queue)
{
	u32 w[PPE_TBL_MAX_WORDS];

	ppe_tbl_read(ppe, PPE_TBL_QUEUE_TX_CNT, queue, w);

	return w[1];
}

/* Buffers that wait in the set */
unsigned int ppe_qset_depth(struct ppe *ppe, const struct ppe_qset *s)
{
	unsigned int i, n = 0;

	for (i = 0; i < ppe_qset_size(s); i++)
		n += ppe_queue_depth(ppe, s->first + i);

	return n;
}

/* Frames that a queue has sent, which start from 0 again */
static u32 ppe_queue_frames(struct ppe *ppe, u16 queue)
{
	u32 w[PPE_TBL_MAX_WORDS];

	ppe_tbl_read(ppe, PPE_TBL_QUEUE_TX_CNT, queue, w);

	return w[0];
}

/* Has each queue of the host been empty or sent as many frames as it had to? */
static bool ppe_host_past(struct ppe *ppe, const u32 *end, unsigned long *left)
{
	u16 first = ppe->host.set.first;
	unsigned int i;

	for_each_set_bit(i, left, PPE_SET_QUEUES)
		if ((s32)(ppe_queue_frames(ppe, first + i) - end[i]) >= 0 ||
		    !ppe_queue_depth(ppe, first + i))
			__clear_bit(i, left);

	return !*left;
}

/**
 * ppe_host_wait() - wait until what waits for the host now has left its queues
 * @ppe: the packet engine
 *
 * Under load they are never empty, and the sparse ones go first. So each is waited
 * for until it has sent as many frames as it has buffers in use, which are never
 * fewer. What it sends between the two reads makes that too late and not too early.
 *
 * Return: false if that takes more than a tenth of a second.
 */
bool ppe_host_wait(struct ppe *ppe)
{
	unsigned long left = GENMASK(ppe_qset_size(&ppe->host.set) - 1, 0);
	u16 first = ppe->host.set.first;
	u32 end[PPE_SET_QUEUES];
	unsigned int i;
	bool past;

	for_each_set_bit(i, &left, PPE_SET_QUEUES) {
		end[i] = ppe_queue_depth(ppe, first + i);
		end[i] += ppe_queue_frames(ppe, first + i);
	}

	return !read_poll_timeout(ppe_host_past, past, past, 50, 100000, false,
				  ppe, end, &left);
}

static u32 ppe_qset_entry(const struct ppe_qset *s, unsigned int lane)
{
	enum ppe_qlayout layout = s->layout;

	/* The one for the second lane is the next. */
	if (ppe_layout[layout].said && lane % 2)
		layout++;

	return FIELD_PREP(PPE_UCAST_QUEUE, s->first + lane) |
	       FIELD_PREP(PPE_UCAST_PROFILE, layout);
}

/*
 * Send what goes to port number @dst, physical or virtual, into the set. A layout
 * without lanes has only lane 0.
 */
void ppe_qset_map(struct ppe *ppe, const struct ppe_qset *s, u8 dst,
		  unsigned int lane)
{
	unsigned int src;

	for (src = 0; src < PPE_SRC_PROFILES; src++)
		ppe_reg_set(ppe, PPE_TBL_UCAST_MAP, PPE_UCAST_BY_PORT(src, dst),
			    ppe_qset_entry(s, lane));
}

/**
 * ppe_qset_map_one() - send all frames for a destination to one queue
 * @ppe: the packet engine
 * @s: the set
 * @dst: port number
 * @i: which of the set's queues
 *
 * Their priority does not matter there.
 */
void ppe_qset_map_one(struct ppe *ppe, const struct ppe_qset *s, u8 dst,
		      unsigned int i)
{
	unsigned int src;

	for (src = 0; src < PPE_SRC_PROFILES; src++)
		ppe_reg_set(ppe, PPE_TBL_UCAST_MAP, PPE_UCAST_BY_PORT(src, dst),
			    FIELD_PREP(PPE_UCAST_QUEUE, s->first + i) |
			    FIELD_PREP(PPE_UCAST_PROFILE, PPE_QLAYOUT_ONE));
}

static u16 ppe_mcast_first(u8 port)
{
	return PPE_UCAST_QUEUES +
	       (port ? PPE_MCAST_CPU + (port - 1) * PPE_MCAST_PORT : 0);
}

/**
 * ppe_port_queues_alloc() - set up the queues of a physical port
 * @ppe: the packet engine
 * @q: the queues
 * @port: number of the port
 * @owner: name of the holder for debugfs
 *
 * Copies have a node of their own. They take turns with the other frames, which
 * bounds a flood to half of the port and keeps a television stream from waiting
 * for a download.
 *
 * Return: 0 or -ENOSPC.
 */
int ppe_port_queues_alloc(struct ppe *ppe, struct ppe_port_queues *q, u8 port,
			  const char *owner)
{
	unsigned int i;
	int ret;

	mutex_init(&q->lock);
	ret = ppe_qnode_alloc(ppe, &q->mcast, port, owner);
	if (ret)
		return ret;

	ret = ppe_qset_alloc(ppe, &q->set, port ? PPE_QLAYOUT_2X4 :
						  PPE_QLAYOUT_HOST,
			     port, owner);
	if (ret) {
		ppe_qnode_free(ppe, &q->mcast);
		return ret;
	}

	for (i = 0; i < PPE_MCAST_CLASSES; i++) {
		ppe_queue_open(ppe, ppe_mcast_first(port) + i, false);
		ppe_queue_attach(ppe, ppe_mcast_first(port) + i, &q->mcast, i,
				 1);
	}
	for (i = 0; i < PPE_PRIOS; i++)
		ppe_reg_set(ppe, PPE_TBL_MCAST_PRI_MAP, port * PPE_PRIOS + i,
			    i * PPE_MCAST_CLASSES / PPE_PRIOS);

	ppe_qset_map(ppe, &q->set, port, 0);

	return 0;
}

void ppe_port_queues_free(struct ppe *ppe, struct ppe_port_queues *q)
{
	ppe_port_queues_open(ppe, q, false);
	ppe_qset_free(ppe, &q->set);
	ppe_qnode_free(ppe, &q->mcast);
}

static void ppe_port_queues_admit(struct ppe *ppe,
				  const struct ppe_port_queues *q, bool open)
{
	u16 mcast = ppe_mcast_first(q->set.at.port);
	unsigned int i;

	ppe_qset_open(ppe, &q->set, open);
	for (i = 0; i < PPE_MCAST_CLASSES; i++)
		ppe_queue_open(ppe, mcast + i, open);
	if (open)
		return;

	ppe_qset_flush(ppe, &q->set);
	ppe_flush_begin(ppe);
	for (i = 0; i < PPE_MCAST_CLASSES; i++)
		ppe_queue_flush(ppe, mcast + i, q->set.at.port);
	ppe_flush_end(ppe);
}

/**
 * ppe_port_queues_open() - let a port have frames, or take them all away
 * @ppe: the packet engine
 * @q: the port's queues
 * @open: false drops what they hold
 */
void ppe_port_queues_open(struct ppe *ppe, struct ppe_port_queues *q, bool open)
{
	guard(mutex)(&q->lock);

	q->open = open;
	ppe_port_queues_admit(ppe, q, open);
}

/*
 * At the speed of the link a queue holds 5 ms. One with a rate of its own holds 20,
 * for that is slower than what sends to it. Two of the longest frames always fit.
 */
static void ppe_port_queues_fit(struct ppe *ppe, const struct ppe_port_queues *q)
{
	unsigned int i, n;
	u64 bps;

	for (i = 0; i < ppe_qset_size(&q->set); i++) {
		bps = min_not_zero(q->bps, i < PPE_TRAFFICS ? q->band_bps[i] : 0);
		n = min(q->speed * 625ULL, div_u64(bps ?: U64_MAX, 400)) /
		    PPE_BUF_SIZE;
		n = clamp(n, 2 * DIV_ROUND_UP(q->frame, PPE_BUF_SIZE),
			  ppe->soc->queue_ceiling);
		ppe_queue_limit(ppe, q->set.first + i, n, 0);
	}

	/* Whoever calls all of its frames voice is not to stop the others. */
	bps = min_not_zero(q->bps, q->speed * (u64)HZ_PER_MHZ);
	if (!q->bands)
		ppe_qset_guarantee(ppe, &q->set, 1, div_u64(bps, PPE_PART_VOICE),
				   PPE_BURST_VOICE);
}

/**
 * ppe_port_queues_limit() - fit the queues to the speed of the link
 * @ppe: the packet engine
 * @q: the port's queues
 * @speed: in Mbit/s
 * @frame: longest frame
 */
void ppe_port_queues_limit(struct ppe *ppe, struct ppe_port_queues *q,
			   int speed, unsigned int frame)
{
	guard(mutex)(&q->lock);

	q->speed = speed;
	q->frame = frame;
	ppe_port_queues_fit(ppe, q);
}

/*
 * Frames that the queues of a set dropped, a sum that wraps. Their bytes are added to
 * @bytes, of which the bits in PPE_FLOW_CNT_BYTES count.
 */
u32 ppe_qset_drops(struct ppe *ppe, const struct ppe_qset *s, u64 *bytes)
{
	u32 w[PPE_TBL_MAX_WORDS], n = 0;
	unsigned int i;

	for (i = 0; i < ppe_qset_size(s) * PPE_UNI_DROPS; i++) {
		ppe_tbl_read(ppe, PPE_TBL_UNI_DROP_CNT,
			     s->first * PPE_UNI_DROPS + i, w);
		n += w[0];
		*bytes += w[1] | (u64)w[2] << 32;
	}

	return n;
}

/* Frames that all queues of a port dropped */
u32 ppe_port_queues_drops(struct ppe *ppe, const struct ppe_port_queues *q)
{
	unsigned int first = q->set.at.port * PPE_MUL_DROP_PORT;
	u32 w[PPE_TBL_MAX_WORDS], n;
	unsigned int i;
	u64 bytes = 0;

	n = ppe_qset_drops(ppe, &q->set, &bytes);
	for (i = 0; i < PPE_MCAST_CLASSES * PPE_MUL_DROPS; i++) {
		ppe_tbl_read(ppe, PPE_TBL_MUL_DROP_CNT, first + i, w);
		n += w[0];
	}

	return n;
}

/**
 * ppe_queues_drops() - frames that all queues together have dropped
 * @ppe: the packet engine
 * @early: those that a queue dropped before it was full, else the others
 *
 * Return: a sum that wraps.
 */
u32 ppe_queues_drops(struct ppe *ppe, bool early)
{
	unsigned int i, j, k;
	u32 w[PPE_TBL_MAX_WORDS], n = 0;

	for (i = 0; i < ppe->tbl[PPE_TBL_UNI_DROP_CNT].count; i++) {
		if ((i % PPE_UNI_DROPS < PPE_UNI_EARLY) != early)
			continue;
		ppe_tbl_read(ppe, PPE_TBL_UNI_DROP_CNT, i, w);
		n += w[0];
	}
	if (early)
		return n;

	for (i = 0; i < PPE_PORTS; i++) {
		k = (i ? PPE_MCAST_PORT : PPE_MCAST_CPU) * PPE_MUL_DROPS;
		for (j = 0; j < k; j++) {
			ppe_tbl_read(ppe, PPE_TBL_MUL_DROP_CNT,
				     i * PPE_MUL_DROP_PORT + j, w);
			n += w[0];
		}
	}

	return n;
}

/*
 * Two halves of the memory's cycle, a slot after the other: one port's turn to
 * be read and one's to be filled up again.
 */
static void ppe_tdm_init(struct ppe *ppe)
{
	const struct ppe_soc *soc = ppe->soc;
	u8 last = soc->psch_tdm[PPE_PSCH_SLOTS - 1];
	unsigned int i;

	for (i = 0; i < PPE_PSCH_SLOTS; i++) {
		u8 slot = soc->psch_tdm[i];
		u8 idle = ~(BIT(FIELD_GET(PPE_PSCH_DEQUEUE, last)) |
			    BIT(FIELD_GET(PPE_PSCH_DEQUEUE, slot)));

		ppe_reg_set(ppe, PPE_TBL_PSCH_TDM, i,
			    slot | FIELD_PREP(PPE_PSCH_IDLE_PORTS, idle));
		last = slot;
	}
	ppe_reg_set(ppe, PPE_TBL_TM_TDM_DEPTH, 0, PPE_PSCH_SLOTS);

	for (i = 0; i < PPE_PRX_SLOTS; i++)
		ppe_reg_set(ppe, PPE_TBL_PRX_TDM, i,
			    FIELD_PREP(PPE_TDM_SLOT, soc->prx_tdm[i]) |
			    PPE_TDM_SLOT_VALID);
	ppe_reg_set(ppe, PPE_TBL_PRX_TDM_CTRL, 0,
		    FIELD_PREP(PPE_TDM_DEPTH, PPE_PRX_SLOTS) | PPE_TDM_EN);
}

/*
 * A ring of the host is told to wait when it has a quarter of what is left of the
 * memory, a port, if pause was negotiated, when it has twice as much as that is: more
 * than a queue of the shaper may hold. The ring of the lanes waits as well: a radio
 * delivers 256 frames at once, and the queue of a port has room for 66 full ones.
 * @react is what still arrives after that.
 */
static void ppe_buffers_init(struct ppe *ppe)
{
	const struct ppe_soc *soc = ppe->soc;
	unsigned int i;

	for (i = 0; i < PPE_BM_SOURCES; i++) {
		bool port = i >= PPE_BM_PORT(1) && i <= PPE_BM_PORT(soc->gmacs);
		struct ppe_bm_port_fc e = {
			.react = i < PPE_BM_PORT(1) ? 100 : port ? 128 : 40,
			.resume_off = PPE_RESUME,
			.ceiling = port ? soc->bm_shared : soc->bm_ceiling,
			.weight = port ? 7 : 4,
			.dynamic = 1,
		};

		ppe_reg_set(ppe, PPE_TBL_BM_FC_MODE, i, !port);
		ppe_reg_set(ppe, PPE_TBL_BM_GROUP, i, 0);
		ppe_entry_set(ppe, BM_PORT_FC, i, bm_port_fc, &e);
	}
	ppe_reg_set(ppe, PPE_TBL_BM_SHARED, 0, soc->bm_shared);
}

/* Have the link partner of a port wait when the memory fills. */
void ppe_port_pause(struct ppe *ppe, u8 port, bool on)
{
	ppe_reg_set(ppe, PPE_TBL_BM_FC_MODE, PPE_BM_PORT(port), on);
}

/**
 * ppe_prio_traffic() - what a priority says about a frame
 * @prio: the priority
 * @ds3: where there is no class for video
 */
enum ppe_traffic ppe_prio_traffic(unsigned int prio, bool ds3)
{
	switch (prio) {
	case PPE_PRIO_BULK:
		return PPE_TRAFFIC_BULK;
	case PPE_PRIO_VIDEO:
		return ds3 ? PPE_TRAFFIC_BEST_EFFORT : PPE_TRAFFIC_VIDEO;
	case PPE_PRIO_LOW_DELAY:
		return ds3 ? PPE_TRAFFIC_SPARSE : PPE_TRAFFIC_VIDEO;
	case PPE_PRIO_CS4_CS5:
		return ds3 ? PPE_TRAFFIC_BEST_EFFORT : PPE_TRAFFIC_SPARSE;
	default:
		return prio >= PPE_PRIO_SPARSE ? PPE_TRAFFIC_SPARSE :
						 PPE_TRAFFIC_BEST_EFFORT;
	}
}

/* Where the queues for a priority begin, seen from the first one of the lane */
static unsigned int ppe_layout_prio(enum ppe_qlayout layout, unsigned int prio)
{
	enum ppe_traffic t = ppe_prio_traffic(prio, ppe_layout[layout].ds3);
	unsigned int classes = ppe_layout[layout].classes;

	if (t != PPE_TRAFFIC_SPARSE)
		return ppe_layout_first(layout, t < classes ? t : 0);
	if (!ppe_layout[layout].lanes)
		return ppe_layout_first(layout, classes);

	return classes > 1 ? ppe_layout[layout].said :
			     ppe_layout_first(layout, 0);
}

static void ppe_layouts_init(struct ppe *ppe)
{
	unsigned int i, j;

	BUILD_BUG_ON(PPE_QPROFILE(PPE_PORTS - 1) > FIELD_MAX(PPE_UCAST_PROFILE));

	for (i = 0; i < PPE_QLAYOUTS; i++) {
		unsigned int spread = ppe_layout[i].spread;

		for (j = 0; j < PPE_PRIOS; j++)
			ppe_reg_set(ppe, PPE_TBL_UCAST_PRI_MAP,
				    i * PPE_PRIOS + j, ppe_layout_prio(i, j));
		for (j = 0; j < PPE_HASHES; j++)
			ppe_reg_set(ppe, PPE_TBL_UCAST_HASH_MAP,
				    i * PPE_HASHES + j,
				    ppe_layout[i].lanes ? 0 : j % spread);
	}
}

static void ppe_limits_init(struct ppe *ppe)
{
	struct ppe_ac_mul mul = {
		.enable = 1,
		.ceiling = ppe->soc->mcast_ceiling,
		.grn_resume = PPE_RESUME,
	};
	struct ppe_ac_grp grp = { .limit = ppe->soc->buffers };
	unsigned int i;

	for (i = 0; i < PPE_ALL_QUEUES - PPE_UCAST_QUEUES; i++)
		ppe_entry_set(ppe, AC_MUL, i, ac_mul, &mul);
	ppe_entry_set(ppe, AC_GRP, 0, ac_grp, &grp);
	ppe_reg_update(ppe, PPE_TBL_EG_BRIDGE, 0, PPE_EG_BRIDGE_QUEUE_COUNT,
		       PPE_EG_BRIDGE_QUEUE_COUNT);
}

/**
 * ppe_bucket() - a rate and a burst in the hardware's units
 * @ppe: the packet engine
 * @kind: what is limited
 * @bps: rate in bit/s
 * @burst: in bytes
 * @b: result, with the finest unit that holds both
 *
 * The bucket gets @rate tokens per slot. In unit 0 a bit is 16384 of them, and
 * the size of the bucket is counted in 65536 tokens per byte.
 *
 * Return: 0, or -ERANGE for a rate no unit can hold.
 */
int ppe_bucket(const struct ppe *ppe, enum ppe_bucket_kind kind, u64 bps,
	       u32 burst, struct ppe_bucket *b)
{
	static const struct {
		u16 slot;
		u8 burst_bits;
	} kinds[] = {
		[PPE_BUCKET_QUEUE]	= { PPE_SLOT_QUEUE, 14 },
		[PPE_BUCKET_NODE]	= { PPE_SLOT_NODE, 14 },
		[PPE_BUCKET_PORT]	= { PPE_SLOT_PORT, 14 },
		[PPE_BUCKET_METER]	= { PPE_SLOT_METER, 16 },
	};

	for (b->unit = 0; b->unit < 8; b->unit++) {
		u32 tokens = 16384 >> (2 * b->unit);
		u64 rate = mul_u64_u64_div_u64(bps, tokens * kinds[kind].slot,
					       ppe->clk_rate);
		u64 size = DIV_ROUND_UP_ULL((u64)burst * tokens, 65536);

		if (!rate)
			break;
		if (rate >> 18 || size >> kinds[kind].burst_bits)
			continue;
		b->rate = rate;
		b->burst = size;
		return 0;
	}

	return -ERANGE;
}

/*
 * A queue and a node have two buckets each, and what the first one refuses goes
 * by the second. That one is there and stays empty, so that the first one's rate
 * is all there is.
 *
 * Tokens outlive a change. They stay if they count the same as before.
 */
static int ppe_shaper_set(struct ppe *ppe, enum ppe_bucket_kind kind,
			  enum ppe_tbl_id shaper, enum ppe_tbl_id credit, u32 i,
			  bool most, u64 bps, u32 burst)
{
	u32 old[PPE_WORDS_node_shaper], w[PPE_WORDS_node_shaper];
	/* Without a second bucket a queue goes on when the first one is empty. */
	struct ppe_node_shaper e = {
		.c_enable = 1,
		.e_enable = most,
	}, was;
	struct ppe_bucket b;
	int ret;

	if (!bps) {
		ppe_tbl_clear(ppe, shaper, i);
		ppe_tbl_clear(ppe, credit, i);
		return 0;
	}

	ret = ppe_bucket(ppe, kind, bps, burst, &b);
	if (ret)
		return ret;
	e.cir = b.rate;
	e.cbs = b.burst;
	e.unit = b.unit;

	ppe_tbl_get(ppe, shaper, i, old);
	ppe_unpack_node_shaper(old, &was);
	ppe_pack_node_shaper(w, &e);
	ppe_tbl_set(ppe, shaper, i, w);
	if (!was.c_enable || was.unit != e.unit)
		ppe_tbl_clear(ppe, credit, i);

	return 0;
}

/**
 * ppe_qnode_rate() - let a node send no more than a rate
 * @ppe: the packet engine
 * @at: the node
 * @bps: in bit/s, 0 for any
 * @burst: bytes that may go at once
 *
 * Return: 0 or -ERANGE.
 */
int ppe_qnode_rate(struct ppe *ppe, const struct ppe_qnode *at, u64 bps,
		   u32 burst)
{
	return ppe_shaper_set(ppe, PPE_BUCKET_NODE, PPE_TBL_L1_SHAPER,
			      PPE_TBL_L1_CREDIT, at->node, true, bps, burst);
}

/**
 * ppe_qset_guarantee() - what the queues of a class get before all others
 * @ppe: the packet engine
 * @s: the set
 * @class: the class, or the number of them for what is sparse for its DSCP
 * @bps: in bit/s for each queue, 0 for no such limit
 * @burst: bytes that may go at once
 *
 * What they have beyond that waits until nothing else does.
 *
 * Return: 0 or -ERANGE.
 */
int ppe_qset_guarantee(struct ppe *ppe, const struct ppe_qset *s,
		       unsigned int class, u64 bps, u32 burst)
{
	bool sparse = class == ppe_layout[s->layout].classes;
	unsigned int i = sparse ? ppe_layout[s->layout].said : 0;
	unsigned int n = sparse ? ppe_layout[s->layout].sparse :
				  ppe_layout[s->layout].spread;
	int ret;

	for (; i < n; i++) {
		ret = ppe_shaper_set(ppe, PPE_BUCKET_QUEUE, PPE_TBL_L0_SHAPER,
				     PPE_TBL_L0_CREDIT,
				     ppe_qset_first(s, class) + i, false, bps,
				     burst);
		if (ret)
			return ret;
	}

	return 0;
}

/**
 * ppe_qset_lead_rate() - what such a queue may send before all others
 * @ppe: the packet engine
 * @s: the set
 * @class: the class
 * @bps: in bit/s
 * @burst: bytes that may go at once
 *
 * Return: 0 or -ERANGE.
 */
int ppe_qset_lead_rate(struct ppe *ppe, const struct ppe_qset *s,
		       unsigned int class, u64 bps, u32 burst)
{
	return ppe_shaper_set(ppe, PPE_BUCKET_QUEUE, PPE_TBL_L0_SHAPER,
			      PPE_TBL_L0_CREDIT, ppe_qset_first(s, class),
			      false, bps, burst);
}

/*
 * A bucket may owe tokens for the last frame. Without a shaper nothing pays for them,
 * and the port would never send again.
 */
static void ppe_port_settle(struct ppe *ppe, u8 port)
{
	ppe_tbl_clear(ppe, PPE_TBL_PORT_CREDIT, port);
	ppe_tbl_clear(ppe, PPE_TBL_PORT_SHAPER_SIGN, port);
}

/* The same for all that leaves by a port */
int ppe_port_rate(struct ppe *ppe, u8 port, u64 bps, u32 burst)
{
	struct ppe_port_shaper e = { .enable = 1 }, was;
	struct ppe_bucket b;
	int ret;

	if (!bps) {
		ppe_tbl_clear(ppe, PPE_TBL_PORT_SHAPER, port);
		ppe_port_settle(ppe, port);
		return 0;
	}

	ret = ppe_bucket(ppe, PPE_BUCKET_PORT, bps, burst, &b);
	if (ret)
		return ret;
	e.cir = b.rate;
	e.cbs = b.burst;
	e.unit = b.unit;

	ppe_entry_get(ppe, PORT_SHAPER, port, port_shaper, &was);
	ppe_entry_set(ppe, PORT_SHAPER, port, port_shaper, &e);
	if (!was.enable || was.unit != e.unit)
		ppe_port_settle(ppe, port);

	return 0;
}

/**
 * ppe_port_queues_rate() - have a port send no more than a rate
 * @ppe: the packet engine
 * @q: the port's queues
 * @bps: in bit/s, 0 for any
 * @burst: bytes that may go at once
 *
 * Return: 0 or -ERANGE.
 */
int ppe_port_queues_rate(struct ppe *ppe, struct ppe_port_queues *q, u64 bps,
			 u32 burst)
{
	int ret;

	guard(mutex)(&q->lock);

	ret = ppe_port_rate(ppe, q->set.at.port, bps, burst);
	if (ret)
		return ret;
	q->bps = bps;
	ppe_port_queues_fit(ppe, q);

	return 0;
}

/**
 * ppe_port_queues_bands() - have a port's queues go by what somebody asks for
 * @ppe: the packet engine
 * @q: the port's queues
 * @bands: a queue each
 * @n: their number, 0 for the classes that a port has by itself
 * @of: the band for each kind of frames
 *
 * What waits in the queues is dropped. Copies of a frame for several ports have
 * queues of their own, which take turns with these.
 *
 * Return: 0, or -ERANGE with nothing changed.
 */
int ppe_port_queues_bands(struct ppe *ppe, struct ppe_port_queues *q,
			  const struct ppe_band *bands, unsigned int n,
			  const u8 of[PPE_TRAFFICS])
{
	const struct ppe_qset *s = &q->set;
	u8 profile = PPE_QPROFILE(s->at.port);
	struct ppe_bucket b;
	unsigned int i;

	guard(mutex)(&q->lock);

	if (!n && !q->bands)
		return 0;
	for (i = 0; i < n; i++)
		if (bands[i].bps && ppe_bucket(ppe, PPE_BUCKET_QUEUE,
					       bands[i].bps, bands[i].burst, &b))
			return -ERANGE;

	ppe_qset_open(ppe, s, false);
	ppe_qset_flush(ppe, s);
	for (i = 0; i < ppe_qset_size(s); i++) {
		const struct ppe_band *band = i < n ? &bands[i] : NULL;

		ppe_queue_attach(ppe, s->first + i, &s->at,
				 band ? band->last : ppe_qset_prio(s, i),
				 band ? band->weight : 1);
		if (i >= PPE_TRAFFICS)
			continue;
		q->band_bps[i] = band ? band->bps : 0;
		ppe_shaper_set(ppe, PPE_BUCKET_QUEUE, PPE_TBL_L0_SHAPER,
			       PPE_TBL_L0_CREDIT, s->first + i, true,
			       q->band_bps[i], band ? band->burst : 0);
	}

	q->bands = n;
	if (n) {
		for (i = 0; i < PPE_PRIOS; i++)
			ppe_reg_set(ppe, PPE_TBL_UCAST_PRI_MAP,
				    profile * PPE_PRIOS + i,
				    of[ppe_prio_traffic(i, false)]);
		for (i = 0; i < PPE_HASHES; i++)
			ppe_reg_set(ppe, PPE_TBL_UCAST_HASH_MAP,
				    profile * PPE_HASHES + i, 0);
		for (i = 0; i < PPE_SRC_PROFILES; i++)
			ppe_reg_set(ppe, PPE_TBL_UCAST_MAP,
				    PPE_UCAST_BY_PORT(i, s->at.port),
				    FIELD_PREP(PPE_UCAST_QUEUE, s->first) |
				    FIELD_PREP(PPE_UCAST_PROFILE, profile));
	} else {
		ppe_qset_map(ppe, s, s->at.port, 0);
	}
	ppe_port_queues_fit(ppe, q);
	ppe_qset_open(ppe, s, q->open);

	return 0;
}

/*
 * Token buckets are filled once per slot, which is this many clocks per bucket
 * of the kind. A shaper counts preamble and gap, a meter only the checksum, and
 * a frame that is dropped anyway spends no tokens.
 */
static void ppe_rates_init(struct ppe *ppe)
{
	unsigned int i;

	ppe_reg_set(ppe, PPE_TBL_SHP_SLOT_PORT, 0, PPE_SLOT_PORT);
	ppe_reg_set(ppe, PPE_TBL_SHP_SLOT_L0, 0, PPE_SLOT_QUEUE);
	ppe_reg_set(ppe, PPE_TBL_SHP_SLOT_L1, 0, PPE_SLOT_NODE);
	ppe_reg_set(ppe, PPE_TBL_IPG_PRE_LEN, 0, PPE_IPG_PRE_DEFAULT);
	ppe_reg_set(ppe, PPE_TBL_METER_SLOT, 0, PPE_SLOT_METER);
	ppe_reg_set(ppe, PPE_TBL_DROP_BYPASS, 0, 1);
	for (i = 0; i < PPE_PORTS; i++)
		ppe_reg_set(ppe, PPE_TBL_CMPST_LEN, i, ETH_FCS_LEN);
}

/*
 * What the queue within a class and the CPU's ring are chosen by. The seed is
 * a constant: flows are spread the same way after every start.
 */
static void ppe_hash_init(struct ppe *ppe)
{
	static const u32 fin[] = { 0x205, 0x264, 0x227, 0x245, 0x201 };
	unsigned int i;

	ppe_reg_set(ppe, PPE_TBL_RSS_MASK, 0, 0xfff);
	ppe_reg_set(ppe, PPE_TBL_RSS_SEED, 0, 0x5eedc0de);
	ppe_reg_set(ppe, PPE_TBL_RSS_MASK_V4, 0, 0xfff);
	ppe_reg_set(ppe, PPE_TBL_RSS_SEED_V4, 0, 0x5eedc0de);
	for (i = 0; i < 11; i++)
		ppe_reg_set(ppe, PPE_TBL_RSS_MIX, i, i % 2 ? 0xb : 0x13);
	for (i = 0; i < 5; i++) {
		ppe_reg_set(ppe, PPE_TBL_RSS_MIX_V4, i, i % 2 ? 0xb : 0x13);
		ppe_reg_set(ppe, PPE_TBL_RSS_FIN, i, fin[i]);
		ppe_reg_set(ppe, PPE_TBL_RSS_FIN_V4, i, fin[i]);
	}
}

/* Priority of a frame by its DSCP, unless the user says otherwise */
static u8 ppe_dscp_default(u8 dscp)
{
	switch (dscp) {
	case 1:
	case 8:
		return PPE_PRIO_BULK;
	case 4:
		return PPE_PRIO_LOW_DELAY;
	case 16:
	case 18:
	case 20:
	case 22:
	case 24:
	case 26:
	case 28:
	case 30:
	case 34:
	case 36:
	case 38:
		return PPE_PRIO_VIDEO;
	case 32:
	case 40:
		/* Games, and the signalling of voice */
		return PPE_PRIO_CS4_CS5;
	case 44:
	case 46:
	case 48:
	case 56:
		/* Voice and network control */
		return PPE_PRIO_SPARSE;
	default:
		return PPE_PRIO_BEST_EFFORT;
	}
}

/* The same by the priority of its VLAN tag, as 802.1Q names them */
static u8 ppe_pcp_default(u8 pcp)
{
	switch (pcp) {
	case 1:
		return PPE_PRIO_BULK;
	case 4:
		return PPE_PRIO_VIDEO;
	case 5:
	case 6:
	case 7:
		return PPE_PRIO_SPARSE;
	default:
		return PPE_PRIO_BEST_EFFORT;
	}
}

/* For a priority of the kernel, which has made it from a TOS mostly */
u8 ppe_kernel_prio(u32 prio)
{
	switch (prio) {
	case TC_PRIO_FILLER:
	case TC_PRIO_BULK:
		return PPE_PRIO_BULK;
	case TC_PRIO_INTERACTIVE_BULK:
		return PPE_PRIO_VIDEO;
	case TC_PRIO_INTERACTIVE_BULK + 1:
	case TC_PRIO_INTERACTIVE:
	case TC_PRIO_CONTROL:
		return PPE_PRIO_SPARSE;
	default:
		return PPE_PRIO_BEST_EFFORT;
	}
}

static bool ppe_has_prio_map(const struct ppe *ppe)
{
	return ppe->tbl[PPE_TBL_PRIO_MAP].count;
}

static void ppe_prio_map_set(struct ppe *ppe, unsigned int i, u8 prio)
{
	const u32 w[] = {
		PPE_PRIO_MAP_EN | FIELD_PREP(PPE_PRIO_MAP_PRIO, prio), 0
	};

	ppe_tbl_set(ppe, PPE_TBL_PRIO_MAP, i, w);
}

/* The map has an entry for each value of the TOS byte. */
static void ppe_dscp_prio_write(struct ppe *ppe, unsigned int group, u8 dscp, u8 prio)
{
	unsigned int i;

	if (!ppe_has_prio_map(ppe)) {
		ppe_reg_set(ppe, group ? PPE_TBL_DSCP_QOS1 : PPE_TBL_DSCP_QOS0, dscp,
			    FIELD_PREP(PPE_QOS_PRIO, prio));
		return;
	}
	for (i = 0; i < 4; i++)
		ppe_prio_map_set(ppe, PPE_PRIO_MAP_TOS(group) + (dscp << 2 | i), prio);
}

static void ppe_pcp_prio_write(struct ppe *ppe, unsigned int group, unsigned int i, u8 prio)
{
	if (ppe_has_prio_map(ppe))
		ppe_prio_map_set(ppe, PPE_PRIO_MAP_TAG(group) + i, prio);
	else
		ppe_reg_set(ppe, group ? PPE_TBL_PCP_QOS1 : PPE_TBL_PCP_QOS0, i,
			    FIELD_PREP(PPE_QOS_PRIO, prio));
}

/**
 * ppe_flow_prio_set() - set the priority of a flow where its entry cannot
 * @ppe: the packet engine
 * @idx: entry of the flow
 * @profile: PPE_PROFILE_PRIO(), or 0 to leave the priority to the frame
 *
 * On IPQ8074 the entry names one of a few profiles. IPQ6018 has one for each entry.
 */
void ppe_flow_prio_set(struct ppe *ppe, unsigned int idx, u8 profile)
{
	if (!ppe_has_prio_map(ppe))
		return;
	if (profile)
		ppe_prio_map_set(ppe, idx, profile - PPE_PROFILE_PRIO(0));
	else
		ppe_tbl_clear(ppe, PPE_TBL_PRIO_MAP, idx);
}

/* Priority of a frame by its DSCP, as it is now */
u8 ppe_dscp_prio(struct ppe *ppe, u8 dscp)
{
	u32 w[PPE_TBL_MAX_WORDS];

	if (ppe_has_prio_map(ppe)) {
		ppe_tbl_get(ppe, PPE_TBL_PRIO_MAP, PPE_PRIO_MAP_TOS(0) + (dscp << 2), w);
		return FIELD_GET(PPE_PRIO_MAP_PRIO, w[0]);
	}
	ppe_tbl_get(ppe, PPE_TBL_DSCP_QOS0, dscp, w);

	return FIELD_GET(PPE_QOS_PRIO, w[0]);
}

/**
 * ppe_dscp_prio_set() - change the priority of a DSCP
 * @ppe: the packet engine
 * @dscp: the DSCP
 * @prio: the priority, or less than 0 for the usual one
 */
void ppe_dscp_prio_set(struct ppe *ppe, u8 dscp, int prio)
{
	ppe_dscp_prio_write(ppe, 0, dscp, prio < 0 ? ppe_dscp_default(dscp) : prio);
}

/* The same for what a VLAN tag has. The table has the DEI in the lowest bit. */
void ppe_pcp_prio_set(struct ppe *ppe, u8 pcp, bool dei, int prio)
{
	ppe_pcp_prio_write(ppe, 0, pcp << 1 | dei, prio < 0 ? ppe_pcp_default(pcp) : prio);
}

/**
 * ppe_prio_trust() - say what decides about the priority of a port's frames
 * @ppe: the packet engine
 * @port: number of the port
 * @dscp: rank of the DSCP, 1 or 2, or 0 if it does not count
 * @pcp: the same for the priority of the VLAN tag
 *
 * The switch can only rank them. What does not count is looked up in a second
 * table, where all have the same priority. A classifier rule decides before the flow
 * does, the flow before the host, and all three before these. A rule that writes a
 * frame's TOS decides both, and has to name the priority too.
 */
void ppe_prio_trust(struct ppe *ppe, unsigned int port, u8 dscp, u8 pcp)
{
	struct ppe_mru_mtu e;

	if (ppe->tbl[PPE_TBL_PORT_QOS].count) {
		ppe_reg_set(ppe, PPE_TBL_PORT_QOS, port,
			    FIELD_PREP(PPE_QOS_PCP_GROUP, !pcp) |
			    FIELD_PREP(PPE_QOS_DSCP_GROUP, !dscp) |
			    FIELD_PREP(PPE_QOS_PREC_ACL, 5) |
			    FIELD_PREP(PPE_QOS_PREC_FLOW, 4) |
			    FIELD_PREP(PPE_QOS_PREC_PREHEADER, 3) |
			    FIELD_PREP(PPE_QOS_PREC_DSCP, dscp) |
			    FIELD_PREP(PPE_QOS_PREC_PCP, pcp));
		return;
	}
	ppe_entry_get(ppe, MRU_MTU, port, mru_mtu, &e);
	e.pcp_group = !pcp;
	e.dscp_group = !dscp;
	e.prec_acl = 5;
	e.prec_flow = 4;
	e.prec_preheader = 3;
	e.prec_dscp = dscp;
	e.prec_pcp = pcp;
	ppe_entry_set(ppe, MRU_MTU, port, mru_mtu, &e);
}

static void ppe_prio_init(struct ppe *ppe)
{
	/* Without a table of its own this is in one that has every port number. */
	unsigned int n = ppe->tbl[PPE_TBL_PORT_QOS].count ?:
			 ppe->tbl[PPE_TBL_MRU_MTU].count;
	unsigned int i;

	for (i = 0; i < n; i++)
		ppe_prio_trust(ppe, i, 2, 1);
	for (i = 0; i < PPE_DSCPS; i++) {
		ppe_dscp_prio_set(ppe, i, -1);
		ppe_dscp_prio_write(ppe, 1, i, PPE_PRIO_BEST_EFFORT);
	}
	for (i = 0; i < 16; i++) {
		ppe_pcp_prio_set(ppe, i >> 1, i & 1, -1);
		ppe_pcp_prio_write(ppe, 1, i, PPE_PRIO_BEST_EFFORT);
	}

	/*
	 * A flow names a profile. The first ones stay 0, so that a flow without
	 * a priority leaves the choice to the frame.
	 */
	for (i = 0; i < PPE_PRIOS && !ppe_has_prio_map(ppe); i++)
		ppe_reg_set(ppe, PPE_TBL_FLOW_QOS0, PPE_PROFILE_PRIO(i),
			    FIELD_PREP(PPE_QOS_PRIO, i));
}

/* Frames for the host */

/*
 * A frame the switch hands to the host for a reason finds its queue by that
 * reason's code, the others by the number of the CPU's port.
 */
static void ppe_host_map(struct ppe *ppe)
{
	unsigned int src, code;

	for (src = 0; src < PPE_SRC_PROFILES; src++)
		for (code = 0; code < PPE_CPU_CODES; code++)
			ppe_reg_set(ppe, PPE_TBL_UCAST_MAP,
				    PPE_UCAST_BY_CODE(src, code),
				    ppe_qset_entry(&ppe->host.set, 0));
}

/**
 * ppe_host_name() - have the host take the frames for another device's interface
 * @ppe: the packet engine
 * @number: its port number
 *
 * All of them come by one ring. They wait in one queue at the interface, and two
 * CPUs that fill it at once only wait for each other.
 */
void ppe_host_name(struct ppe *ppe, u8 number)
{
	ppe_qset_map_one(ppe, &ppe->host.set, number, number % PPE_RX_RINGS);
}

/*
 * The queues that a ring takes frames from stop when it is nearly full, and no
 * others.
 */
static void ppe_host_rings_init(struct ppe *ppe)
{
	unsigned int ring, i;

	for (ring = 0; ring < PPE_RX_RINGS; ring++) {
		DECLARE_BITMAP(queues, PPE_ALL_QUEUES) = {};
		u32 w[PPE_TBL_MAX_WORDS];

		for (i = ring; i < ppe_qset_size(&ppe->host.set);
		     i += PPE_RX_RINGS) {
			__set_bit(ppe->host.set.first + i, queues);
		}
		if (ring < PPE_MCAST_CLASSES)
			__set_bit(ppe_mcast_first(PPE_PORT_CPU) + ring, queues);
		bitmap_to_arr32(w, queues, PPE_ALL_QUEUES);
		ppe_tbl_set(ppe, PPE_TBL_RING_QUEUE_MAP, PPE_HOST_RXDESC(ring),
			    w);
	}
}

/* Hold back or hand over what waits for the host. */
void ppe_host_serve(struct ppe *ppe, bool serve)
{
	unsigned int i;

	ppe_qset_serve(ppe, &ppe->host.set, serve);
	for (i = 0; i < PPE_MCAST_CLASSES; i++)
		ppe_queue_serve(ppe, ppe_mcast_first(PPE_PORT_CPU) + i, serve);
}

/**
 * ppe_host_table_set() - choose the ring of a flow by its hash
 * @ppe: the packet engine
 * @table: ring by the low byte of the hash
 *
 * Packets of a flow that is under way can overtake each other at the change.
 */
void ppe_host_table_set(struct ppe *ppe, const u8 *table)
{
	unsigned int i;

	for (i = 0; i < PPE_HASHES; i++)
		ppe_reg_set(ppe, PPE_TBL_UCAST_HASH_MAP,
			    PPE_QLAYOUT_HOST * PPE_HASHES + i, table[i]);
}

/**
 * ppe_queue_init() - set up memory, queues and scheduler after a reset
 * @ppe: the packet engine
 *
 * Return: 0 or -ENOSPC.
 */
int ppe_queue_init(struct ppe *ppe)
{
	int ret;

	mutex_init(&ppe->flush);

	ppe_tdm_init(ppe);
	ppe_buffers_init(ppe);
	ppe_limits_init(ppe);
	ppe_layouts_init(ppe);
	ppe_rates_init(ppe);
	ppe_hash_init(ppe);
	ppe_prio_init(ppe);

	ret = ppe_port_queues_alloc(ppe, &ppe->host, PPE_PORT_CPU, "host");
	if (ret)
		return ret;

	ppe_host_map(ppe);
	ppe_qset_map(ppe, &ppe->host.set, PPE_PORT_CPU, 0);
	ppe_host_rings_init(ppe);

	ppe_qset_guarantee(ppe, &ppe->host.set, 1, PPE_HOST_VOICE, PPE_BURST_VOICE);

	/* The queues fill from now on and wait for the DMA engine. */
	ppe_port_queues_open(ppe, &ppe->host, true);
	ppe_host_serve(ppe, false);

	return 0;
}

void ppe_queue_exit(struct ppe *ppe)
{
	ppe_port_queues_free(ppe, &ppe->host);
	mutex_destroy(&ppe->flush);
}
