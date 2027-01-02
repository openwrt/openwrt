// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The qdiscs that the switch does itself, set up as a user does it. After each step the
 * kernel says what is offloaded, and the queues of the port have to give every pair of
 * frames the order and the share that the qdiscs give them.
 */

#include <kunit/skbuff.h>
#include <linux/bitfield.h>
#include <linux/ethtool.h>
#include <linux/pkt_sched.h>
#include <linux/prandom.h>
#include <linux/rtnetlink.h>
#include <net/netlink.h>
#include <net/pkt_cls.h>
#include <net/pkt_sched.h>

#include "ppe_port.h"
#include "ppe_tc.h"
#include "ppe_test_shape.h"

#define PPE_TEST_QD_IN		1
#define PPE_TEST_QD_OUT		5

/* Clocks between two fillings of a bucket, as the public driver of the switch has it */
#define PPE_TEST_SLOT_PORT	8
#define PPE_TEST_SLOT_QUEUE	300

/* Queues of a port, and kinds of sources, each with a map of its own to the queues */
#define PPE_TEST_QUEUES		8
#define PPE_TEST_SOURCES	4

enum ppe_test_qkind {
	PPE_TEST_NONE,
	PPE_TEST_TBF,
	PPE_TEST_ETS,
	PPE_TEST_PRIO,
	PPE_TEST_MQPRIO,
	PPE_TEST_FIFO,
};

static const char * const ppe_test_qnames[] = {
	"none", "tbf", "ets", "prio", "mqprio", "pfifo",
};

/**
 * struct ppe_test_qd - a qdisc
 * @kind: its kind
 * @parent: where it is
 * @handle: its number
 * @told: tc has told the driver about it, and has not stopped to do so since
 * @late: it was there before that
 * @rate: of a tbf, in bytes per second
 * @burst: of a tbf, in bytes
 * @bands: bands, or classes of an mqprio
 * @map: band for each priority, or the class
 * @quanta: of the bands of an ets, 0 for a strict one
 * @max: rates of the classes, in bytes per second, 0 for any
 */
struct ppe_test_qd {
	enum ppe_test_qkind kind;
	u32 parent;
	u32 handle;
	bool told;
	bool late;
	u64 rate;
	u32 burst;
	u8 bands;
	u8 map[TC_PRIO_MAX + 1];
	u32 quanta[TCQ_ETS_MAX_BANDS];
	u64 max[TC_QOPT_MAX_QUEUE];
};

/* Tables that hold what a port's queues do. The first is by the number of the queue. */
static const enum ppe_tbl_id ppe_test_qd_tables[] = {
	PPE_TBL_L0_FLOW_MAP, PPE_TBL_L0_SHAPER, PPE_TBL_AC_UNI, PPE_TBL_PORT_SHAPER,
	PPE_TBL_UCAST_MAP,
};

/**
 * struct ppe_test_tree - the qdiscs of a port
 * @t: a connection that leaves by it
 * @n: the ports
 * @dev: the port
 * @port: its number
 * @first: the first of its queues
 * @speed: of its link, in Mbit/s
 * @root: at the root
 * @in: in there, if that is a tbf
 * @band: in the bands of the ets or the prio
 * @major: number of the last qdisc
 * @off: hw-tc-offload is off
 * @deep: the tbf in a band has a qdisc in it
 * @was: the tables without any qdisc
 * @rnd: where all chance comes from
 */
struct ppe_test_tree {
	struct ppe_test_flows *t;
	struct ppe_test_net *n;
	struct net_device *dev;
	unsigned int port;
	unsigned int first;
	unsigned int speed;
	struct ppe_test_qd root;
	struct ppe_test_qd in;
	struct ppe_test_qd band[TCQ_ETS_MAX_BANDS];
	u16 major;
	bool off;
	bool deep;
	u32 *was[ARRAY_SIZE(ppe_test_qd_tables)];
	struct rnd_state rnd;
};

/* Requests */

static void ppe_test_put_tbf(struct sk_buff *skb, const struct ppe_test_qd *d)
{
	const struct tc_tbf_qopt opt = {
		.rate = {
			.linklayer = TC_LINKLAYER_ETHERNET,
			.rate = min_t(u64, d->rate, U32_MAX),
		},
		.limit = 100000,
	};
	struct nlattr *nest = nla_nest_start(skb, TCA_OPTIONS);

	WARN_ON(!nest || nla_put(skb, TCA_TBF_PARMS, sizeof(opt), &opt) ||
		nla_put_u64_64bit(skb, TCA_TBF_RATE64, d->rate, TCA_TBF_PAD) ||
		nla_put_u32(skb, TCA_TBF_BURST, d->burst));
	nla_nest_end(skb, nest);
}

static void ppe_test_put_ets(struct sk_buff *skb, const struct ppe_test_qd *d)
{
	struct nlattr *nest = nla_nest_start(skb, TCA_OPTIONS), *list;
	unsigned int i, strict = 0;

	while (strict < d->bands && !d->quanta[strict])
		strict++;
	WARN_ON(!nest || nla_put_u8(skb, TCA_ETS_NBANDS, d->bands) ||
		nla_put_u8(skb, TCA_ETS_NSTRICT, strict));
	if (strict < d->bands) {
		list = nla_nest_start(skb, TCA_ETS_QUANTA);
		for (i = strict; i < d->bands; i++)
			WARN_ON(nla_put_u32(skb, TCA_ETS_QUANTA_BAND, d->quanta[i]));
		nla_nest_end(skb, list);
	}
	list = nla_nest_start(skb, TCA_ETS_PRIOMAP);
	for (i = 0; i <= TC_PRIO_MAX; i++)
		WARN_ON(nla_put_u8(skb, TCA_ETS_PRIOMAP_BAND, d->map[i]));
	nla_nest_end(skb, list);
	nla_nest_end(skb, nest);
}

static void ppe_test_put_prio(struct sk_buff *skb, const struct ppe_test_qd *d)
{
	struct tc_prio_qopt opt = { .bands = d->bands };

	memcpy(opt.priomap, d->map, sizeof(opt.priomap));
	WARN_ON(nla_put(skb, TCA_OPTIONS, sizeof(opt), &opt));
}

/* The last class has the queues that are left. */
static void ppe_test_put_mqprio(struct sk_buff *skb, const struct ppe_test_qd *d,
				unsigned int queues)
{
	struct tc_mqprio_qopt opt = {
		.num_tc = d->bands,
		.hw = 1,
	};
	struct nlattr *nest = nla_nest_start_noflag(skb, TCA_OPTIONS), *list;
	bool max = false;
	unsigned int i;

	memcpy(opt.prio_tc_map, d->map, sizeof(opt.prio_tc_map));
	for (i = 0; i < d->bands; i++) {
		opt.offset[i] = i;
		opt.count[i] = i + 1 < d->bands ? 1 : queues - i;
		max |= d->max[i];
	}
	WARN_ON(!nest || nla_put_nohdr(skb, sizeof(opt), &opt));
	if (max) {
		WARN_ON(nla_put_u16(skb, TCA_MQPRIO_MODE, TC_MQPRIO_MODE_CHANNEL) ||
			nla_put_u16(skb, TCA_MQPRIO_SHAPER, TC_MQPRIO_SHAPER_BW_RATE));
		list = nla_nest_start(skb, TCA_MQPRIO_MAX_RATE64);
		for (i = 0; i < d->bands; i++)
			WARN_ON(nla_put(skb, TCA_MQPRIO_MAX_RATE64, sizeof(u64), &d->max[i]));
		nla_nest_end(skb, list);
	}
	nla_nest_end(skb, nest);
}

/* Add a qdisc, or change it if there is one with this handle. */
static int ppe_test_qd_put(struct ppe_test_tree *q, const struct ppe_test_qd *d)
{
	const struct tcmsg tcm = {
		.tcm_ifindex = q->dev->ifindex,
		.tcm_parent = d->parent,
		.tcm_handle = d->handle,
	};
	struct sk_buff *skb = ppe_test_req(q->n, RTM_NEWQDISC, NLM_F_CREATE | NLM_F_REPLACE,
					   &tcm, sizeof(tcm));

	KUNIT_ASSERT_EQ(q->n->test, nla_put_string(skb, TCA_KIND, ppe_test_qnames[d->kind]), 0);
	switch (d->kind) {
	case PPE_TEST_TBF:
		ppe_test_put_tbf(skb, d);
		break;
	case PPE_TEST_ETS:
		ppe_test_put_ets(skb, d);
		break;
	case PPE_TEST_PRIO:
		ppe_test_put_prio(skb, d);
		break;
	case PPE_TEST_MQPRIO:
		ppe_test_put_mqprio(skb, d, q->dev->real_num_tx_queues);
		break;
	default:
		break;
	}

	return ppe_test_ask_for(q->n, skb, NULL, NULL);
}

/* What there has to be */

/* The four kinds of frames that the switch tells apart, by IEEE 802.1Q, table I-1 */
static const struct {
	const char *what;
	u8 prio;
} ppe_test_kinds4[] = {
	{ "best effort", 0 }, { "background", 1 }, { "video", 4 }, { "voice", 6 },
};

/*
 * A bucket gets a whole number of tokens per slot, less than 2^18. A bit is 16384 of
 * them, or a quarter of that for each step of the unit, and 65536 are one byte in the
 * bucket's size, which has 14 bits: hppe_shaper_token_unit in the public driver.
 */
static bool ppe_test_rate_fits(struct ppe_test_tree *q, unsigned int slot, u64 bps, u32 burst)
{
	unsigned int unit;

	for (unit = 0; unit < 8; unit++) {
		u32 bit = 16384 >> 2 * unit;
		u64 rate = mul_u64_u64_div_u64(bps, bit * slot, q->n->hw->ppe->clk_rate);

		if (rate && rate < BIT(18) &&
		    DIV_ROUND_UP_ULL((u64)burst * bit, 65536) < BIT(14))
			return true;
	}

	return false;
}

/* The qdisc whose bands decide, or NULL */
static struct ppe_test_qd *ppe_test_qd_top(struct ppe_test_tree *q)
{
	struct ppe_test_qd *top = q->root.kind == PPE_TEST_TBF ? &q->in : &q->root;

	return top->kind == PPE_TEST_ETS || top->kind == PPE_TEST_PRIO ||
	       top->kind == PPE_TEST_MQPRIO ? top : NULL;
}

static unsigned int ppe_test_qd_band(const struct ppe_test_qd *top, unsigned int kind)
{
	return top->map[ppe_test_kinds4[kind].prio];
}

/* Rate of a band in bytes per second, 0 without one */
static u64 ppe_test_qd_rate(struct ppe_test_tree *q, const struct ppe_test_qd *top,
			    unsigned int band)
{
	if (top->kind == PPE_TEST_MQPRIO)
		return top->max[band];

	return q->band[band].kind == PPE_TEST_TBF ? q->band[band].rate : 0;
}

/*
 * Can the switch do all of it, and does it know? An mqprio stays in the switch without
 * hw-tc-offload too, as the kernel says of it: in software it has no rates.
 */
static bool ppe_test_qd_whole(struct ppe_test_tree *q)
{
	const struct ppe_test_qd *top = ppe_test_qd_top(q);
	unsigned int i;

	if ((q->off && q->root.kind != PPE_TEST_MQPRIO) || !q->root.kind || !q->root.told ||
	    q->deep)
		return false;
	if (q->root.kind == PPE_TEST_TBF) {
		if (!ppe_test_rate_fits(q, PPE_TEST_SLOT_PORT, q->root.rate * 8, q->root.burst))
			return false;
		if (!q->in.kind)
			return true;
	}
	if (!top || !top->told)
		return false;
	for (i = 0; i < top->bands && top->kind != PPE_TEST_MQPRIO; i++)
		if (q->band[i].kind &&
		    (q->band[i].kind != PPE_TEST_TBF || !q->band[i].told))
			return false;
	for (i = 0; i < ARRAY_SIZE(ppe_test_kinds4); i++) {
		const struct ppe_test_qd *b = &q->band[ppe_test_qd_band(top, i)];

		if (top->kind != PPE_TEST_MQPRIO && b->kind &&
		    !ppe_test_rate_fits(q, PPE_TEST_SLOT_QUEUE, b->rate * 8, b->burst))
			return false;
	}

	return true;
}

/* What there is */

static u32 *ppe_test_qd_entry(struct ppe_test_tree *q, enum ppe_tbl_id id, unsigned int i)
{
	return ppe_model_entry(q->n->hw->m, id, i);
}

/* Queue of a frame that has a priority of a VLAN tag */
static unsigned int ppe_test_qd_queue(struct ppe_test_tree *q, u8 pcp, unsigned int hash)
{
	unsigned int prio = ppe_model_prio_by(q->n->hw->m, PPE_MODEL_BY_TAG, 0, pcp * 2);

	return ppe_model_queue_of(q->n->hw->m, q->port, prio, hash);
}

/* Bit/s of a queue, 0 for any. @most says if it is what it gets at most. */
static u64 ppe_test_queue_bps(struct ppe_test_tree *q, unsigned int queue, bool *most)
{
	struct ppe_node_shaper e;
	u64 bps;

	ppe_unpack_node_shaper(ppe_test_qd_entry(q, PPE_TBL_L0_SHAPER, queue), &e);
	*most = e.e_enable;
	if (!e.c_enable)
		return 0;
	KUNIT_EXPECT_EQ(q->n->test, e.eir, 0);
	KUNIT_EXPECT_EQ(q->n->test, e.ebs, 0);
	KUNIT_EXPECT_EQ(q->n->test, e.packets, 0);
	KUNIT_EXPECT_EQ(q->n->test, e.coupling, 0);
	bps = mul_u64_u64_div_u64(e.cir, q->n->hw->ppe->clk_rate, PPE_TEST_SLOT_QUEUE);

	return div_u64(bps, 16384 >> 2 * e.unit);
}

/* Is what waits in a queue bounded in time? 5 ms at the link's speed, 20 ms at a rate */
static void ppe_test_qd_limit(struct ppe_test_tree *q, unsigned int queue, u64 bps,
			      const char *what)
{
	unsigned int frame = 2 * (q->dev->mtu + ETH_HLEN + ETH_FCS_LEN);
	struct kunit *test = q->n->test;
	struct ppe_ac_uni e;
	u64 bytes = q->speed * 625ULL;

	if (bps)
		bytes = min(bytes, div_u64(bps, 400));
	ppe_unpack_ac_uni(ppe_test_qd_entry(q, PPE_TBL_AC_UNI, queue), &e);
	KUNIT_EXPECT_GE_MSG(test, e.ceiling * 256, frame, "%s: queue %u", what, queue);
	if (bytes < 2 * frame)
		KUNIT_EXPECT_LE_MSG(test, e.ceiling * 256, 2 * frame, "%s: queue %u", what,
				    queue);
	else if (e.ceiling != q->n->hw->ppe->soc->queue_ceiling)
		KUNIT_EXPECT_LE_MSG(test, abs_diff(e.ceiling * 256ULL, bytes), 256,
				    "%s: queue %u", what, queue);
	else
		KUNIT_EXPECT_GE_MSG(test, bytes, e.ceiling * 256, "%s: queue %u", what, queue);
}

/* Two bands: does the first one go before the second, or how do they share? */
static void ppe_test_qd_pair(struct ppe_test_tree *q, const struct ppe_test_qd *top,
			     const unsigned int *band, const unsigned int *queue,
			     const char *what)
{
	const u32 quanta[] = { top->quanta[band[0]], top->quanta[band[1]] };
	struct kunit *test = q->n->test;
	unsigned int i, prio[2], weight[2];

	for (i = 0; i < 2; i++) {
		u32 val = *ppe_test_qd_entry(q, PPE_TBL_L0_FLOW_MAP, queue[i]);

		prio[i] = FIELD_GET(PPE_L0_C_PRIO, val);
		weight[i] = FIELD_GET(PPE_L0_C_WEIGHT, val);
		KUNIT_EXPECT_EQ_MSG(test, FIELD_GET(PPE_L0_E_WEIGHT, val), weight[i], "%s", what);
	}
	KUNIT_EXPECT_NE_MSG(test, queue[0], queue[1], "%s: bands %u and %u", what, band[0],
			    band[1]);
	if (!quanta[0] || !quanta[1] || top->kind != PPE_TEST_ETS) {
		KUNIT_EXPECT_GT_MSG(test, prio[0], prio[1], "%s: band %u before %u", what,
				    band[0], band[1]);
		return;
	}
	KUNIT_EXPECT_EQ_MSG(test, prio[0], prio[1], "%s: bands %u and %u", what, band[0],
			    band[1]);
	/* A weight has 8 bits. */
	i = quanta[1] > quanta[0];
	if (quanta[i] > 255ULL * quanta[!i]) {
		KUNIT_EXPECT_EQ_MSG(test, weight[i], 255, "%s: %u and %u", what, quanta[0],
				    quanta[1]);
		KUNIT_EXPECT_EQ_MSG(test, weight[!i], 1, "%s: %u and %u", what, quanta[0],
				    quanta[1]);
		return;
	}
	/* The share is right to a quarter. */
	KUNIT_EXPECT_LE_MSG(test, (u64)weight[0] * quanta[1] * 4,
			    (u64)weight[1] * quanta[0] * 5, "%s: weights %u and %u for %u and %u",
			    what, weight[0], weight[1], quanta[0], quanta[1]);
	KUNIT_EXPECT_LE_MSG(test, (u64)weight[1] * quanta[0] * 4,
			    (u64)weight[0] * quanta[1] * 5, "%s: weights %u and %u for %u and %u",
			    what, weight[0], weight[1], quanta[0], quanta[1]);
}

/* The queues do what the bands say. */
static void ppe_test_qd_bands(struct ppe_test_tree *q, const struct ppe_test_qd *top,
			      const char *what)
{
	unsigned int band[ARRAY_SIZE(ppe_test_kinds4)], queue[ARRAY_SIZE(ppe_test_kinds4)];
	u64 all = q->root.kind == PPE_TEST_TBF ? q->root.rate * 8 : 0, want, is;
	struct kunit *test = q->n->test;
	unsigned int i, j;
	bool most;

	for (i = 0; i < ARRAY_SIZE(band); i++) {
		u8 pcp = ppe_test_kinds4[i].prio;

		band[i] = ppe_test_qd_band(top, i);
		queue[i] = ppe_test_qd_queue(q, pcp, 0);
		KUNIT_EXPECT_EQ(test, ppe_test_qd_queue(q, pcp, 1), queue[i]);
		KUNIT_EXPECT_EQ(test, ppe_test_qd_queue(q, pcp, 255), queue[i]);
		KUNIT_ASSERT_GE_MSG(test, queue[i], q->first, "%s", what);
		KUNIT_ASSERT_LT_MSG(test, queue[i], q->first + PPE_TEST_QUEUES, "%s", what);

		want = ppe_test_qd_rate(q, top, band[i]) * 8;
		is = ppe_test_queue_bps(q, queue[i], &most);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(is, want),
				      "%s: %s has %llu bit/s instead of %llu", what,
				      ppe_test_kinds4[i].what, is, want);
		KUNIT_EXPECT_EQ_MSG(test, most, !!want, "%s: %s", what, ppe_test_kinds4[i].what);
		ppe_test_qd_limit(q, queue[i], min_not_zero(all, want), what);
	}
	for (i = 0; i < ARRAY_SIZE(band); i++)
		for (j = 0; j < ARRAY_SIZE(band); j++) {
			/* The class of an mqprio with the highest number goes first. */
			bool first = top->kind == PPE_TEST_MQPRIO ? band[i] > band[j] :
								    band[i] < band[j];

			if (band[i] == band[j])
				KUNIT_EXPECT_EQ_MSG(test, queue[i], queue[j], "%s: %s and %s",
						    what, ppe_test_kinds4[i].what,
						    ppe_test_kinds4[j].what);
			else if (first)
				ppe_test_qd_pair(q, top, (unsigned int []){ band[i], band[j] },
						 (unsigned int []){ queue[i], queue[j] }, what);
		}
}

/* The entries of a table that are about the port */
static void ppe_test_qd_same(struct ppe_test_tree *q, unsigned int k, const char *what)
{
	enum ppe_tbl_id id = ppe_test_qd_tables[k];
	unsigned int i, num = PPE_TEST_QUEUES, words = q->n->hw->m->words[id];

	if (id == PPE_TBL_PORT_SHAPER)
		num = 1;
	else if (id == PPE_TBL_UCAST_MAP)
		num = PPE_TEST_SOURCES;
	for (i = 0; i < num; i++) {
		unsigned int at = id == PPE_TBL_PORT_SHAPER ? q->port :
				  id == PPE_TBL_UCAST_MAP ? PPE_UCAST_BY_PORT(i, q->port) :
							    q->first + i;

		KUNIT_EXPECT_MEMEQ_MSG(q->n->test, ppe_test_qd_entry(q, id, at),
				       q->was[k] + at * words, words * sizeof(u32),
				       "%s: %s, entry %u", what, q->n->hw->ppe->tbl[id].name, at);
	}
}

static void ppe_test_qd_flows(struct ppe_test_tree *q, bool out, bool in, const char *what)
{
	struct ppe_test_conn *c = &q->t->conn[0];
	const bool may[] = { out, in };
	unsigned int d;

	for (d = 0; d < 2; d++) {
		if (!ppe_test_flow_call(q->t, &c->flow->tuplehash[d].tuple, FLOW_CLS_STATS,
					NULL)) {
			KUNIT_EXPECT_TRUE_MSG(q->n->test, may[d], "%s: way %u", what, d);
			continue;
		}
		KUNIT_EXPECT_EQ_MSG(q->n->test, ppe_test_flow_add(q->t, c, d),
				    may[d] ? 0 : -EOPNOTSUPP, "%s: way %u", what, d);
	}
}

static void ppe_test_qd_is(struct ppe_test_tree *q, const char *what)
{
	const struct ppe_test_qd *top = ppe_test_qd_top(q);
	bool hw = ppe_test_qd_whole(q), most;
	struct kunit *test = q->n->test;
	u64 is, all = 0;
	unsigned int i;

	/* The driver may wait for another one. */
	if (hw && q->root.late)
		hw = ppe_test_qdisc_get(q->n, q->dev).offload;

	/* An mqprio does not say. */
	if (q->root.kind && q->root.kind != PPE_TEST_MQPRIO)
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_qdisc_below(q->n, q->dev, TC_H_ROOT).offload,
				    hw, "%s: the root", what);
	if (q->in.kind)
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_qdisc_below(q->n, q->dev, q->in.parent).offload,
				    hw, "%s: in the tbf", what);
	ppe_test_qd_flows(q, !q->off && (!q->root.kind || hw), !q->off, what);

	if (!hw) {
		for (i = 0; i < ARRAY_SIZE(ppe_test_qd_tables); i++)
			ppe_test_qd_same(q, i, what);
		return;
	}

	if (q->root.kind == PPE_TEST_TBF)
		all = q->root.rate * 8;
	is = ppe_test_port_bps(q->t, q->port);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(is, all), "%s: %llu bit/s instead of %llu",
			      what, is, all);
	if (top) {
		ppe_test_qd_bands(q, top, what);
		return;
	}

	/* A port that is slower only: voice has an eighth of the rate before all others. */
	ppe_test_qd_same(q, 0, what);
	ppe_test_qd_same(q, ARRAY_SIZE(ppe_test_qd_tables) - 1, what);
	for (i = 0; i < PPE_TEST_QUEUES; i++) {
		is = ppe_test_queue_bps(q, q->first + i, &most);
		KUNIT_EXPECT_FALSE_MSG(test, most, "%s: queue %u", what, i);
		if (is || i >= PPE_TEST_QUEUES / 2)
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(is * 8, min(all, q->speed *
									      1000000ULL)),
					      "%s: queue %u has %llu bit/s", what, i, is);
		ppe_test_qd_limit(q, q->first + i, all, what);
	}
}

/* Steps */

static u32 ppe_test_qd_roll(struct ppe_test_tree *q, u32 n)
{
	return prandom_u32_state(&q->rnd) % n;
}

/* A qdisc by chance, in terms of the kernel */
static struct ppe_test_qd ppe_test_qd_make(struct ppe_test_tree *q, enum ppe_test_qkind kind,
					   u32 parent)
{
	/* 100 is less than the switch can count. */
	static const u64 rates[] = {
		100, 125000, 1250000, 12500000, 117000000, 125000000, 312500000, 1250000000,
	};
	/* The kernel takes no less than 256. 43520 is 170 times as much. */
	static const u32 quanta[] = { 256, 600, 1514, 1514, 3028, 9000, 15000, 20000, 43520 };
	struct ppe_test_qd d = {
		.kind = kind,
		.parent = parent,
		.handle = ++q->major << 16,
		.told = !q->off,
	};
	unsigned int i, strict;

	switch (kind) {
	case PPE_TEST_TBF:
		d.rate = rates[ppe_test_qd_roll(q, ARRAY_SIZE(rates))];
		/* Up to 20 ms */
		d.burst = clamp_t(u64, div_u64(d.rate, 50 + ppe_test_qd_roll(q, 1000)), 1600,
				  1 << 20);
		break;
	case PPE_TEST_ETS:
		d.bands = 1 + ppe_test_qd_roll(q, TCQ_ETS_MAX_BANDS);
		strict = ppe_test_qd_roll(q, d.bands + 1);
		for (i = strict; i < d.bands; i++)
			d.quanta[i] = quanta[ppe_test_qd_roll(q, ARRAY_SIZE(quanta))];
		break;
	case PPE_TEST_PRIO:
		d.bands = TCQ_MIN_PRIO_BANDS +
			  ppe_test_qd_roll(q, TCQ_PRIO_BANDS - TCQ_MIN_PRIO_BANDS + 1);
		break;
	case PPE_TEST_MQPRIO:
		d.bands = 1 + ppe_test_qd_roll(q, q->dev->real_num_tx_queues);
		for (i = 0; i < d.bands && ppe_test_qd_roll(q, 2); i++)
			d.max[i] = rates[1 + ppe_test_qd_roll(q, ARRAY_SIZE(rates) - 1)];
		break;
	default:
		break;
	}
	for (i = 0; i <= TC_PRIO_MAX && d.bands; i++)
		d.map[i] = ppe_test_qd_roll(q, d.bands);

	return d;
}

/* Those in the bands from @from on are gone. */
static void ppe_test_qd_gone(struct ppe_test_tree *q, unsigned int from)
{
	memset(&q->band[from], 0, (TCQ_ETS_MAX_BANDS - from) * sizeof(q->band[0]));
}

/* Put a qdisc at its place, where another one goes away. */
static void ppe_test_qd_set(struct ppe_test_tree *q, struct ppe_test_qd *at,
			    struct ppe_test_qd d, const char *what)
{
	/* An old mqprio takes the classes of the new one with it. */
	if (at->kind == PPE_TEST_MQPRIO && d.kind == PPE_TEST_MQPRIO)
		d.told = false;
	KUNIT_EXPECT_EQ_MSG(q->n->test, ppe_test_qd_put(q, &d), 0, "%s: %s", what, q->n->why);
	*at = d;
	if (at == &q->root)
		q->in = (struct ppe_test_qd) {};
	if (at == &q->root || at == &q->in)
		ppe_test_qd_gone(q, 0);
}

/* Give one other parameters. What is in it stays, except in bands that it loses. */
static void ppe_test_qd_change(struct ppe_test_tree *q, struct ppe_test_qd *at,
			       struct ppe_test_qd d, const char *what)
{
	d.handle = at->handle;
	d.parent = at->parent;
	KUNIT_EXPECT_EQ_MSG(q->n->test, ppe_test_qd_put(q, &d), 0, "%s: %s", what, q->n->why);
	d.late = at->late;
	*at = d;
	if ((at == &q->root || at == &q->in) && d.kind != PPE_TEST_TBF)
		ppe_test_qd_gone(q, d.bands);
}

static void ppe_test_qd_del(struct ppe_test_tree *q, struct ppe_test_qd *at, const char *what)
{
	KUNIT_EXPECT_EQ_MSG(q->n->test, ppe_test_qdisc_del(q->n, q->dev, at->parent), 0, "%s: %s",
			    what, q->n->why);
	*at = (struct ppe_test_qd) {};
	if (at == &q->root)
		q->in = (struct ppe_test_qd) {};
	if (at == &q->root || at == &q->in)
		ppe_test_qd_gone(q, 0);
}

static void ppe_test_qd_turn(struct ppe_test_tree *q, bool off)
{
	unsigned int i;

	KUNIT_EXPECT_TRUE(q->n->test, ppe_test_hw_tc(q->dev, !off));
	q->off = off;
	/* The driver does not hear of any of them again. An mqprio is always known. */
	if (q->root.kind != PPE_TEST_MQPRIO) {
		q->root.told = false;
		q->root.late = true;
	}
	q->in.told = false;
	for (i = 0; i < ARRAY_SIZE(q->band); i++)
		q->band[i].told = false;
}

static struct ppe_test_tree *ppe_test_qd_start(struct kunit *test)
{
	struct ppe_test_tree *q = kunit_kzalloc(test, sizeof(*q), GFP_KERNEL);
	struct ethtool_link_ksettings link;
	struct ppe_test_side in, out;
	unsigned int i;
	size_t size;

	KUNIT_ASSERT_NOT_NULL(test, q);
	q->port = PPE_TEST_QD_OUT;
	q->t = ppe_test_flows_ports(test, BIT(PPE_TEST_QD_IN) | BIT(q->port), 1);
	q->n = q->t->n;
	q->dev = ppe_test_net_port(q->n, q->port);
	q->first = ppe_model_queue_of(q->n->hw->m, q->port, 0, 0);
	rtnl_lock();
	i = __ethtool_get_link_ksettings(q->dev, &link);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, i, 0);
	q->speed = link.base.speed;
	ppe_test_random(&q->rnd, 1);

	in = ppe_test_port_side(q->t, PPE_TEST_QD_IN, 1, 0, 0);
	out = ppe_test_port_side(q->t, q->port, 3, 0, 0);
	ppe_test_flow_new(q->t, &in, &out, false, IPPROTO_TCP, PPE_TEST_SNAT);
	for (i = 0; i < ARRAY_SIZE(ppe_test_qd_tables); i++) {
		enum ppe_tbl_id id = ppe_test_qd_tables[i];

		size = q->n->hw->ppe->tbl[id].count * q->n->hw->m->words[id] * sizeof(u32);
		q->was[i] = kunit_kmalloc(test, size, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, q->was[i]);
		memcpy(q->was[i], ppe_test_qd_entry(q, id, 0), size);
	}

	return q;
}

static void ppe_test_qd_stop(struct ppe_test_tree *q)
{
	if (q->root.kind)
		ppe_test_qd_del(q, &q->root, "the end");
	if (q->off)
		ppe_test_qd_turn(q, false);
	ppe_test_qd_is(q, "the end");
	ppe_test_flows_stop(q->t);
}

/* Cases */

/* Trees that somebody would set up, and what becomes of them */
static void ppe_test_qdisc_trees(struct kunit *test)
{
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	/* 802.1Q, table 8-5, for four classes: the last band is background. */
	static const u8 map[TC_PRIO_MAX + 1] = {
		[0] = 2, [1] = 3, [2] = 2, [3] = 2, [4] = 1, [5] = 1, [6] = 0, [7] = 0,
		[8 ... TC_PRIO_MAX] = 2,
	};
	struct ppe_test_qd tbf = ppe_test_qd_make(q, PPE_TEST_TBF, TC_H_ROOT);
	struct ppe_test_qd ets = ppe_test_qd_make(q, PPE_TEST_ETS, TC_H_ROOT);
	struct ppe_test_qd prio = ppe_test_qd_make(q, PPE_TEST_PRIO, TC_H_ROOT);
	struct ppe_test_qd low = ppe_test_qd_make(q, PPE_TEST_TBF, 0);
	struct ppe_test_qd fifo = ppe_test_qd_make(q, PPE_TEST_FIFO, 0);
	unsigned int i;

	ppe_test_qd_is(q, "no qdisc");
	tbf.rate = 12500000;
	tbf.burst = 20000;
	ppe_test_qd_set(q, &q->root, tbf, "tbf");
	ppe_test_qd_is(q, "tbf");
	tbf.rate = 25000000;
	ppe_test_qd_change(q, &q->root, tbf, "tbf twice as fast");
	ppe_test_qd_is(q, "tbf twice as fast");

	ets.bands = 4;
	memcpy(ets.map, map, sizeof(map));
	memset(ets.quanta, 0, sizeof(ets.quanta));
	ets.quanta[1] = 6000;
	ets.quanta[2] = 3000;
	ets.quanta[3] = 1500;
	ets.parent = q->root.handle | 1;
	ppe_test_qd_set(q, &q->in, ets, "ets in a tbf");
	ppe_test_qd_is(q, "ets in a tbf");
	low.parent = q->in.handle | 2;
	low.rate = 2500000;
	low.burst = 10000;
	ppe_test_qd_set(q, &q->band[1], low, "tbf in a band");
	ppe_test_qd_is(q, "tbf in a band");
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_qdisc_below(q->n, q->dev, low.parent).offload,
			      "tc says that the tbf in a band is in software");
	fifo.parent = q->in.handle | 4;
	ppe_test_qd_set(q, &q->band[3], fifo, "pfifo in another");
	ppe_test_qd_is(q, "pfifo in another");
	ppe_test_qd_del(q, &q->band[3], "without the pfifo");
	ppe_test_qd_is(q, "without the pfifo");
	/* The band of the background is gone, and the one with the tbf is not. */
	ets.bands = 3;
	ets.map[1] = 2;
	ppe_test_qd_change(q, &q->in, ets, "a band less");
	ppe_test_qd_is(q, "a band less");

	prio.bands = 4;
	memcpy(prio.map, map, sizeof(map));
	ppe_test_qd_set(q, &q->root, prio, "prio");
	ppe_test_qd_is(q, "prio");
	for (i = 0; i < 4; i++) {
		low.handle = ++q->major << 16;
		low.parent = q->root.handle | (i + 1);
		low.rate = 1250000 << i;
		ppe_test_qd_set(q, &q->band[i], low, "tbf in each band");
		ppe_test_qd_is(q, "tbf in each band");
	}
	for (i = 0; i < 4; i++) {
		ppe_test_qd_del(q, &q->band[i], "one tbf less");
		ppe_test_qd_is(q, "one tbf less");
	}
	ppe_test_qd_stop(q);
}

/* A band goes, with the tbf in it, and comes back without. */
static void ppe_test_qdisc_shrink(struct kunit *test)
{
	static const enum ppe_test_qkind kinds[] = { PPE_TEST_ETS, PPE_TEST_PRIO };
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	struct ppe_test_qd top, low;
	unsigned int i, k;

	for (i = 0; i < ARRAY_SIZE(kinds); i++) {
		top = ppe_test_qd_make(q, kinds[i], TC_H_ROOT);
		top.bands = 4;
		for (k = 0; k <= TC_PRIO_MAX; k++)
			top.map[k] = k % 4;
		ppe_test_qd_set(q, &q->root, top, "four bands");
		low = ppe_test_qd_make(q, PPE_TEST_TBF, top.handle | 3);
		low.rate = 1250000;
		ppe_test_qd_set(q, &q->band[2], low, "tbf in the third");
		ppe_test_qd_is(q, "tbf in the third");
		top.bands = 2;
		for (k = 0; k <= TC_PRIO_MAX; k++)
			top.map[k] = k % 2;
		ppe_test_qd_change(q, &q->root, top, "two bands");
		ppe_test_qd_is(q, "two bands");
		top.bands = 4;
		for (k = 0; k <= TC_PRIO_MAX; k++)
			top.map[k] = k / 2 % 4;
		ppe_test_qd_change(q, &q->root, top, "four bands again");
		ppe_test_qd_is(q, "four bands again");
	}
	ppe_test_qd_stop(q);
}

/* While tc does not tell about the qdiscs, any can come. None is taken for another. */
static void ppe_test_qdisc_blind(struct kunit *test)
{
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	struct ppe_test_qd top = ppe_test_qd_make(q, PPE_TEST_TBF, TC_H_ROOT);
	struct ppe_test_qd in = ppe_test_qd_make(q, PPE_TEST_PRIO, top.handle | 1);
	struct ppe_test_qd low = ppe_test_qd_make(q, PPE_TEST_TBF, 0);

	top.rate = 12500000;
	low.rate = 1250000;
	ppe_test_qd_turn(q, true);
	ppe_test_qd_is(q, "nothing, and hw-tc-offload off");
	top.told = false;
	in.told = false;
	ppe_test_qd_set(q, &q->root, top, "tbf in software");
	ppe_test_qd_set(q, &q->in, in, "prio in software");
	ppe_test_qd_is(q, "both in software");
	ppe_test_qd_turn(q, false);
	ppe_test_qd_is(q, "hw-tc-offload on");
	top.told = true;
	ppe_test_qd_change(q, &q->root, top, "the tbf is told again");
	ppe_test_qd_is(q, "the tbf is told again");

	in = ppe_test_qd_make(q, PPE_TEST_PRIO, TC_H_ROOT);
	ppe_test_qd_set(q, &q->root, in, "prio");
	ppe_test_qd_is(q, "prio");
	low.parent = in.handle | 1;
	ppe_test_qd_turn(q, true);
	low.told = false;
	ppe_test_qd_set(q, &q->band[0], low, "tbf in a band in software");
	ppe_test_qd_turn(q, false);
	ppe_test_qd_change(q, &q->root, in, "the prio is told again");
	ppe_test_qd_is(q, "the prio is told again");
	low.told = true;
	ppe_test_qd_change(q, &q->band[0], low, "and the tbf");
	ppe_test_qd_is(q, "and the tbf");

	/* The kernel tells of an mqprio in any case. */
	in = ppe_test_qd_make(q, PPE_TEST_MQPRIO, TC_H_ROOT);
	ppe_test_qd_set(q, &q->root, in, "mqprio");
	ppe_test_qd_is(q, "mqprio");
	ppe_test_qd_turn(q, true);
	ppe_test_qd_is(q, "mqprio, and hw-tc-offload off");
	ppe_test_qd_turn(q, false);
	ppe_test_qd_is(q, "mqprio, and hw-tc-offload on again");
	ppe_test_qd_stop(q);
}

/* Steps by chance */
static void ppe_test_qdisc_random(struct kunit *test)
{
	static const enum ppe_test_qkind kinds[] = {
		PPE_TEST_TBF, PPE_TEST_TBF, PPE_TEST_ETS, PPE_TEST_ETS, PPE_TEST_ETS,
		PPE_TEST_PRIO, PPE_TEST_PRIO, PPE_TEST_MQPRIO, PPE_TEST_FIFO,
	};
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	unsigned int step, whole = 0, num = 0, band;
	struct ppe_test_qd d, *at, *top;
	const char *what;

	for (step = 0; step < 600 && test->status != KUNIT_FAILURE; step++) {
		enum ppe_test_qkind kind = kinds[ppe_test_qd_roll(q, ARRAY_SIZE(kinds))];
		unsigned int op = ppe_test_qd_roll(q, 16);

		top = ppe_test_qd_top(q);
		if (!q->root.kind || op < 3) {
			if (q->off && kind == PPE_TEST_MQPRIO)
				continue;
			at = &q->root;
			d = ppe_test_qd_make(q, kind, TC_H_ROOT);
		} else if (op < 6) {
			at = q->in.kind && ppe_test_qd_roll(q, 2) ? &q->in : &q->root;
			if (at->kind == PPE_TEST_MQPRIO || at->kind == PPE_TEST_FIFO)
				continue;
			d = ppe_test_qd_make(q, at->kind, 0);
			what = ppe_test_name(test, "step %u: %s changed", step,
					     ppe_test_qnames[d.kind]);
			ppe_test_qd_change(q, at, d, what);
			goto check;
		} else if (op == 6) {
			q->off = !q->off;
			what = ppe_test_name(test, "step %u: offload %s", step,
					     q->off ? "off" : "on");
			ppe_test_qd_turn(q, q->off);
			goto check;
		} else if (op == 7) {
			at = q->in.kind && ppe_test_qd_roll(q, 4) ? &q->in : &q->root;
			what = ppe_test_name(test, "step %u: %s away", step,
					     ppe_test_qnames[at->kind]);
			ppe_test_qd_del(q, at, what);
			goto check;
		} else if (op < 10 && q->root.kind == PPE_TEST_TBF) {
			at = &q->in;
			if (kind == PPE_TEST_MQPRIO)
				continue;
			d = ppe_test_qd_make(q, kind, q->root.handle | 1);
		} else if (top && top->kind != PPE_TEST_MQPRIO) {
			band = ppe_test_qd_roll(q, top->bands);
			at = &q->band[band];
			if (at->kind && ppe_test_qd_roll(q, 2)) {
				what = ppe_test_name(test, "step %u: band %u empty", step, band);
				ppe_test_qd_del(q, at, what);
				goto check;
			}
			d = ppe_test_qd_make(q, ppe_test_qd_roll(q, 5) ? PPE_TEST_TBF :
									 PPE_TEST_FIFO,
					     top->handle | (band + 1));
			what = ppe_test_name(test, "step %u: %s in band %u", step,
					     ppe_test_qnames[d.kind], band);
			if (at->kind == PPE_TEST_TBF && d.kind == PPE_TEST_TBF &&
			    ppe_test_qd_roll(q, 2))
				ppe_test_qd_change(q, at, d, what);
			else
				ppe_test_qd_set(q, at, d, what);
			goto check;
		} else {
			continue;
		}
		what = ppe_test_name(test, "step %u: %s %s", step, ppe_test_qnames[d.kind],
				     at == &q->root ? "at the root" : "in the tbf");
		ppe_test_qd_set(q, at, d, what);
check:
		num++;
		whole += ppe_test_qd_whole(q);
		ppe_test_qd_is(q, what);
	}
	if (test->status != KUNIT_FAILURE)
		KUNIT_EXPECT_GT_MSG(test, whole * 4, num, "the switch did %u of %u", whole, num);
	ppe_test_qd_stop(q);
}

static struct ppe_test_qd ppe_test_qd_plain(struct ppe_test_tree *q, enum ppe_test_qkind kind,
					    u32 parent)
{
	struct ppe_test_qd d = ppe_test_qd_make(q, kind, parent);
	unsigned int i;

	d.rate = 12500000;
	d.burst = 20000;
	d.bands = 4;
	memset(d.max, 0, sizeof(d.max));
	for (i = 0; i <= TC_PRIO_MAX; i++)
		d.map[i] = i / 2 % 4;
	for (i = 0; i < 4 && kind == PPE_TEST_ETS; i++)
		d.quanta[i] = i ? 1500 * i : 0;

	return d;
}

/* Whoever looks at the qdiscs, or changes something else, has no packets dropped. */
static void ppe_test_qdisc_look(struct kunit *test)
{
	static const enum ppe_test_qkind kinds[] = {
		PPE_TEST_TBF, PPE_TEST_ETS, PPE_TEST_PRIO, PPE_TEST_MQPRIO,
	};
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	struct net_device *other = ppe_test_net_port(q->n, PPE_TEST_QD_IN);
	struct ppe_model *m = q->n->hw->m;
	unsigned int i, queue;
	u32 *waits;

	for (i = 0; i < ARRAY_SIZE(kinds); i++) {
		const char *what = ppe_test_qnames[kinds[i]];

		ppe_test_qd_set(q, &q->root, ppe_test_qd_plain(q, kinds[i], TC_H_ROOT), what);
		ppe_test_qd_is(q, what);
		queue = ppe_test_qd_queue(q, 0, 0);
		waits = ppe_test_qd_entry(q, PPE_TBL_AC_UNI_CNT, queue);
		ppe_model_waits(m, queue, 10);
		ppe_test_qdisc_get(q->n, q->dev);
		KUNIT_EXPECT_EQ_MSG(test, *waits, 10, "%s: somebody has looked", what);
		ppe_model_waits(m, queue, 10 - *waits);
		KUNIT_ASSERT_EQ(test, ppe_test_qdisc(q->n, other, TC_H_ROOT, ++q->major << 16,
						     "pfifo", 0, NULL, 0,
						     NLM_F_CREATE | NLM_F_REPLACE), 0);
		KUNIT_EXPECT_EQ_MSG(test, *waits, 10, "%s: a qdisc for another port", what);
		ppe_model_waits(m, queue, 10 - *waits);
		KUNIT_ASSERT_EQ(test, ppe_test_qdisc_del(q->n, other, TC_H_ROOT), 0);
		KUNIT_EXPECT_EQ_MSG(test, *waits, 10, "%s: and none again", what);
		ppe_model_waits(m, queue, -*waits);
	}
	ppe_test_qd_stop(q);
}

/* A port has sent something, which the kernel has not. */
static void ppe_test_qd_sent(struct ppe_test_tree *q, u32 packets, u32 bytes)
{
	struct ppe_port *port = netdev_priv(q->dev);

	guard(spinlock_bh)(&port->mib.lock);
	port->mib.total[PPE_MIB_TX_UNICAST] += packets;
	port->mib.total[PPE_MIB_TX_BYTES] += bytes + packets * ETH_FCS_LEN;
}

/* The counters are about what the port has sent since the qdisc is there. */
static void ppe_test_qdisc_stats(struct kunit *test)
{
	static const struct {
		enum ppe_test_qkind root, in;
	} trees[] = {
		{ PPE_TEST_TBF }, { PPE_TEST_ETS }, { PPE_TEST_PRIO },
		{ PPE_TEST_TBF, PPE_TEST_ETS }, { PPE_TEST_TBF, PPE_TEST_PRIO },
	};
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	struct ppe_model *m = q->n->hw->m;
	unsigned int i, k, queue;
	struct ppe_test_qdisc is;
	struct sk_buff *skb;

	for (i = 0; i < ARRAY_SIZE(trees); i++) {
		const char *what = ppe_test_qnames[trees[i].root];
		u32 at[2] = { TC_H_ROOT };

		ppe_test_qd_sent(q, 1000, 1000000);
		ppe_test_qd_set(q, &q->root, ppe_test_qd_plain(q, trees[i].root, TC_H_ROOT), what);
		if (trees[i].in) {
			at[1] = q->root.handle | 1;
			ppe_test_qd_set(q, &q->in, ppe_test_qd_plain(q, trees[i].in, at[1]),
					what);
		}
		for (k = 0; k < 2 && at[k]; k++) {
			is = ppe_test_qdisc_below(q->n, q->dev, at[k]);
			KUNIT_EXPECT_EQ_MSG(test, is.packets, 0, "%s, %u", what, k);
			KUNIT_EXPECT_EQ_MSG(test, is.bytes, 0, "%s, %u", what, k);
			KUNIT_EXPECT_EQ_MSG(test, is.drops, 0, "%s, %u", what, k);
		}

		/* The kernel counts what the host sends, and so does the port. */
		skb = alloc_skb(200, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, skb);
		skb_put_zero(skb, 100);
		skb->dev = q->dev;
		skb_reset_mac_header(skb);
		dev_queue_xmit(skb);
		for (k = 0; k < 2 && at[k]; k++) {
			is = ppe_test_qdisc_below(q->n, q->dev, at[k]);
			KUNIT_EXPECT_EQ_MSG(test, is.packets, 1, "%s, %u", what, k);
			KUNIT_EXPECT_EQ_MSG(test, is.bytes, 100, "%s, %u", what, k);
		}

		/* A second look counts nothing again. */
		ppe_test_qd_sent(q, 50, 50000);
		queue = ppe_test_qd_queue(q, 0, 0);
		*ppe_model_entry(m, PPE_TBL_UNI_DROP_CNT, queue * 6 + 1) += 3;
		for (k = 0; k < 4; k++) {
			if (!at[k % 2])
				continue;
			is = ppe_test_qdisc_below(q->n, q->dev, at[k % 2]);
			KUNIT_EXPECT_EQ_MSG(test, is.packets, 51, "%s, %u", what, k);
			KUNIT_EXPECT_EQ_MSG(test, is.bytes, 50100, "%s, %u", what, k);
			KUNIT_EXPECT_EQ_MSG(test, is.drops, 3, "%s, %u", what, k);
		}

		/* The MAC's counters are not read all at once: bytes without their packet wait. */
		ppe_test_qd_sent(q, 0, 100);
		for (k = 0; k < 4; k++) {
			if (k == 2)
				ppe_test_qd_sent(q, 1, 0);
			if (!at[k % 2])
				continue;
			is = ppe_test_qdisc_below(q->n, q->dev, at[k % 2]);
			KUNIT_EXPECT_EQ_MSG(test, is.packets, 51 + k / 2, "%s, %u", what, k);
			KUNIT_EXPECT_EQ_MSG(test, is.bytes, 50100 + k / 2 * 100, "%s, %u", what,
					    k);
		}
	}
	ppe_test_qd_stop(q);
}

/* An mqprio with what the usual one does not have */
static int ppe_test_mqprio(struct ppe_test_tree *q, const struct tc_mqprio_qopt *opt, bool least)
{
	const struct tcmsg tcm = {
		.tcm_ifindex = q->dev->ifindex,
		.tcm_parent = TC_H_ROOT,
		.tcm_handle = ++q->major << 16,
	};
	struct sk_buff *skb = ppe_test_req(q->n, RTM_NEWQDISC, NLM_F_CREATE | NLM_F_REPLACE,
					   &tcm, sizeof(tcm));
	const u64 rate = 1250000;
	struct nlattr *nest, *list;
	unsigned int i;

	WARN_ON(nla_put_string(skb, TCA_KIND, "mqprio"));
	nest = nla_nest_start_noflag(skb, TCA_OPTIONS);
	WARN_ON(!nest || nla_put_nohdr(skb, sizeof(*opt), opt));
	if (least) {
		WARN_ON(nla_put_u16(skb, TCA_MQPRIO_MODE, TC_MQPRIO_MODE_CHANNEL) ||
			nla_put_u16(skb, TCA_MQPRIO_SHAPER, TC_MQPRIO_SHAPER_BW_RATE));
		list = nla_nest_start(skb, TCA_MQPRIO_MIN_RATE64);
		for (i = 0; i < opt->num_tc; i++)
			WARN_ON(nla_put(skb, TCA_MQPRIO_MIN_RATE64, sizeof(rate), &rate));
		nla_nest_end(skb, list);
	}
	nla_nest_end(skb, nest);

	return ppe_test_ask_for(q->n, skb, NULL, NULL);
}

/* Trees that go a little too far, and what is left when that is taken back */
static void ppe_test_qdisc_edges(struct kunit *test)
{
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	struct ppe_test_qd d, low;
	unsigned int i;

	ppe_test_qd_set(q, &q->root, ppe_test_qd_plain(q, PPE_TEST_TBF, TC_H_ROOT), "tbf");
	d = ppe_test_qd_plain(q, PPE_TEST_ETS, q->root.handle | 1);
	ppe_test_qd_set(q, &q->in, d, "ets in a tbf");
	for (i = PPE_TEST_ETS; i <= PPE_TEST_PRIO; i++) {
		low = ppe_test_qd_plain(q, i, q->in.handle | 1);
		ppe_test_qd_set(q, &q->band[0], low, "bands in a band");
		ppe_test_qd_is(q, "bands in a band");
	}
	ppe_test_qd_del(q, &q->band[0], "no bands in a band");
	ppe_test_qd_is(q, "no bands in a band");

	low = ppe_test_qd_plain(q, PPE_TEST_TBF, q->in.handle | 3);
	low.rate = 2500000;
	ppe_test_qd_set(q, &q->band[2], low, "tbf in a band");
	ppe_test_qd_is(q, "tbf in a band");
	d = ppe_test_qd_plain(q, PPE_TEST_FIFO, low.handle | 1);
	KUNIT_ASSERT_EQ(test, ppe_test_qd_put(q, &d), 0);
	q->deep = true;
	ppe_test_qd_is(q, "a qdisc in the tbf");
	KUNIT_EXPECT_FALSE(test, ppe_test_qdisc_below(q->n, q->dev, low.parent).offload);
	KUNIT_ASSERT_EQ(test, ppe_test_qdisc_del(q->n, q->dev, d.parent), 0);
	q->deep = false;
	ppe_test_qd_is(q, "no qdisc in the tbf");
	/* Less than one token per turn of the scheduler */
	low.rate = 1;
	ppe_test_qd_change(q, &q->band[2], low, "a byte per second");
	ppe_test_qd_is(q, "a byte per second");
	KUNIT_EXPECT_FALSE(test, ppe_test_qdisc_below(q->n, q->dev, low.parent).offload);
	low.rate = 1250000;
	ppe_test_qd_change(q, &q->band[2], low, "a rate again");
	ppe_test_qd_is(q, "a rate again");
	ppe_test_qd_stop(q);
}

/* 255 times as much is the most that two weights can say. */
static void ppe_test_qdisc_apart(struct kunit *test)
{
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	struct ppe_test_qd in, low;
	unsigned int i;

	in = ppe_test_qd_plain(q, PPE_TEST_ETS, TC_H_ROOT);
	ppe_test_qd_set(q, &q->root, in, "ets");
	for (i = 254; i <= 256; i++) {
		in.quanta[2] = 256;
		in.quanta[3] = 256 * i;
		ppe_test_qd_change(q, &q->root, in, "far apart");
		ppe_test_qd_is(q, "far apart");
	}
	in.quanta[2] = 1 << 20;
	in.quanta[3] = 256;
	ppe_test_qd_change(q, &q->root, in, "as far apart as it gets");
	ppe_test_qd_is(q, "as far apart as it gets");

	/* What is in the classes of an mqprio is for the rings of the host. */
	ppe_test_qd_set(q, &q->root, ppe_test_qd_plain(q, PPE_TEST_MQPRIO, TC_H_ROOT), "mqprio");
	low = ppe_test_qd_plain(q, PPE_TEST_TBF, q->root.handle | 1);
	KUNIT_ASSERT_EQ_MSG(test, ppe_test_qd_put(q, &low), 0, "%s", q->n->why);
	KUNIT_EXPECT_STREQ(test, q->n->why,
			   "the switch has tbf at the root or in a band of ets or prio");
	KUNIT_EXPECT_FALSE(test, ppe_test_qdisc_below(q->n, q->dev, low.parent).offload);
	ppe_test_qd_is(q, "tbf in a class");
	ppe_test_qd_stop(q);
}

/* Requests about a qdisc that is there, but that tc does not make today */
static void ppe_test_qd_call(struct ppe_test_tree *q, u32 handle, enum ppe_test_qkind kind)
{
	const struct net_device_ops *ops = q->dev->netdev_ops;
	struct tc_ets_qopt_offload ets = { .handle = handle, .parent = TC_H_ROOT };
	struct tc_prio_qopt_offload prio = { .handle = handle, .parent = TC_H_ROOT };
	struct tc_tbf_qopt_offload tbf = {
		.handle = handle, .parent = TC_H_ROOT, .command = TC_TBF_GRAFT + 1,
	};
	struct kunit *test = q->n->test;

	rtnl_lock();
	if (kind == PPE_TEST_TBF) {
		KUNIT_EXPECT_EQ(test, ops->ndo_setup_tc(q->dev, TC_SETUP_QDISC_TBF, &tbf),
				-EOPNOTSUPP);
	} else if (kind == PPE_TEST_ETS) {
		ets.command = TC_ETS_GRAFT + 1;
		KUNIT_EXPECT_EQ(test, ops->ndo_setup_tc(q->dev, TC_SETUP_QDISC_ETS, &ets),
				-EOPNOTSUPP);
		ets.command = TC_ETS_GRAFT;
		ets.graft_params.band = q->root.bands;
		KUNIT_EXPECT_EQ(test, ops->ndo_setup_tc(q->dev, TC_SETUP_QDISC_ETS, &ets),
				-EOPNOTSUPP);
		ets.command = TC_ETS_REPLACE;
		ets.replace_params.bands = TCQ_ETS_MAX_BANDS + 1;
		KUNIT_EXPECT_EQ(test, ops->ndo_setup_tc(q->dev, TC_SETUP_QDISC_ETS, &ets),
				-EOPNOTSUPP);
	} else {
		prio.command = TC_PRIO_GRAFT + 1;
		KUNIT_EXPECT_EQ(test, ops->ndo_setup_tc(q->dev, TC_SETUP_QDISC_PRIO, &prio),
				-EOPNOTSUPP);
		prio.command = TC_PRIO_GRAFT;
		prio.graft_params.band = q->root.bands;
		KUNIT_EXPECT_EQ(test, ops->ndo_setup_tc(q->dev, TC_SETUP_QDISC_PRIO, &prio),
				-EOPNOTSUPP);
	}
	rtnl_unlock();
}

/* What tc does not ask about qdiscs that are there */
static void ppe_test_qdisc_unasked(struct kunit *test)
{
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	struct ppe_test_qd d;
	unsigned int i;

	for (i = PPE_TEST_TBF; i <= PPE_TEST_PRIO; i++) {
		d = ppe_test_qd_plain(q, i, TC_H_ROOT);
		ppe_test_qd_set(q, &q->root, d, ppe_test_qnames[i]);
		ppe_test_qd_call(q, d.handle, i);
		ppe_test_qd_is(q, ppe_test_qnames[i]);
	}
	ppe_test_qd_stop(q);
}

/* What the switch does not do, and what nobody can */
static void ppe_test_qdisc_refuse(struct kunit *test)
{
	struct tc_mqprio_qopt opt = {
		.num_tc = 2, .hw = 1, .count = { 1, 1 }, .offset = { 0, 1 },
	};
	struct tc_mqprio_qopt_offload mq = { .qopt = opt, .preemptible_tcs = 1 };
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	struct tc_ets_qopt_offload ets = { .handle = 0x990000 };
	struct tc_prio_qopt_offload prio = { .handle = 0x990000 };
	struct tc_tbf_qopt_offload tbf = { .handle = 0x990000, .parent = TC_H_ROOT };
	const struct net_device_ops *ops = q->dev->netdev_ops;
	struct netlink_ext_ack extack = {};
	struct ppe_test_qd d;
	unsigned int i;

	d = ppe_test_qd_plain(q, PPE_TEST_TBF, TC_H_ROOT);
	ppe_test_qd_set(q, &q->root, d, "tbf");
	d = ppe_test_qd_plain(q, PPE_TEST_TBF, q->root.handle | 1);
	ppe_test_qd_set(q, &q->in, d, "tbf in a tbf");
	KUNIT_EXPECT_STREQ(test, q->n->why,
			   "the switch has tbf at the root or in a band of ets or prio");
	ppe_test_qd_is(q, "tbf in a tbf");
	ppe_test_qd_del(q, &q->root, "none");

	KUNIT_EXPECT_EQ(test, ppe_test_mqprio(q, &opt, true), -EOPNOTSUPP);
	KUNIT_EXPECT_STREQ(test, q->n->why, "the switch has no least rate for a class");
	KUNIT_EXPECT_EQ(test, netdev_get_num_tc(q->dev), 0);
	ppe_test_qd_is(q, "an mqprio with least rates");
	/* Queues that the port does not have, or that two classes have */
	opt.offset[1] = q->dev->real_num_tx_queues;
	KUNIT_EXPECT_EQ(test, ppe_test_mqprio(q, &opt, false), -EINVAL);
	opt.offset[1] = 0;
	KUNIT_EXPECT_EQ(test, ppe_test_mqprio(q, &opt, false), -EINVAL);
	opt.offset[1] = 1;
	opt.count[1] = 0;
	KUNIT_EXPECT_EQ(test, ppe_test_mqprio(q, &opt, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, netdev_get_num_tc(q->dev), 0);
	opt.count[1] = 1;
	if (netdev_get_num_tc(q->dev))
		KUNIT_EXPECT_EQ(test, ppe_test_qdisc_del(q->n, q->dev, TC_H_ROOT), 0);

	ppe_test_qd_turn(q, true);
	KUNIT_EXPECT_EQ(test, ppe_test_mqprio(q, &opt, false), -EOPNOTSUPP);
	KUNIT_EXPECT_STREQ(test, q->n->why, "hw-tc-offload is off");
	ppe_test_qd_turn(q, false);

	/* What tc does not ask today, or asks after it has lost its memory */
	mq.extack = &extack;
	rtnl_lock();
	KUNIT_EXPECT_EQ(test, ops->ndo_setup_tc(q->dev, TC_SETUP_QDISC_MQPRIO, &mq), -EOPNOTSUPP);
	for (i = 0; i <= TC_ETS_GRAFT + 1; i++) {
		ets.command = i;
		if (i != TC_ETS_REPLACE)
			KUNIT_EXPECT_EQ_MSG(test, ops->ndo_setup_tc(q->dev, TC_SETUP_QDISC_ETS,
								    &ets), -EOPNOTSUPP, "%u", i);
	}
	for (i = 0; i <= TC_PRIO_GRAFT + 1; i++) {
		prio.command = i;
		if (i != TC_PRIO_REPLACE)
			KUNIT_EXPECT_EQ_MSG(test, ops->ndo_setup_tc(q->dev, TC_SETUP_QDISC_PRIO,
								    &prio), -EOPNOTSUPP, "%u", i);
	}
	for (i = 0; i <= TC_TBF_GRAFT + 1; i++) {
		tbf.command = i;
		if (i != TC_TBF_REPLACE)
			KUNIT_EXPECT_EQ_MSG(test, ops->ndo_setup_tc(q->dev, TC_SETUP_QDISC_TBF,
								    &tbf), -EOPNOTSUPP, "%u", i);
	}
	KUNIT_EXPECT_EQ(test, ppe_qdisc_setup(netdev_priv(q->dev), TC_SETUP_QDISC_RED, NULL),
			-EOPNOTSUPP);
	rtnl_unlock();
	KUNIT_EXPECT_STREQ(test, extack._msg ?: "", "the switch does not preempt frames");
	ppe_test_qd_is(q, "after what nobody asks");
	ppe_test_qd_stop(q);
}

static int ppe_test_qd_cake(struct ppe_test_tree *q)
{
	static const struct ppe_test_attr attr[] = {
		PPE_TEST_U64(TCA_CAKE_BASE_RATE64, 12500000),
		PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, CAKE_DIFFSERV_BESTEFFORT),
	};

	return ppe_test_qdisc(q->n, q->dev, TC_H_ROOT, ++q->major << 16, "cake", 0, attr,
			      ARRAY_SIZE(attr), NLM_F_CREATE | NLM_F_REPLACE);
}

/* A cake comes after another qdisc, and the other way round. */
static void ppe_test_qdisc_cake(struct kunit *test)
{
	static const enum ppe_test_qkind kinds[] = {
		PPE_TEST_TBF, PPE_TEST_ETS, PPE_TEST_PRIO, PPE_TEST_MQPRIO,
	};
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	struct ppe *ppe = q->n->hw->ppe;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(kinds); i++) {
		const char *what = ppe_test_qnames[kinds[i]];

		ppe_test_qd_set(q, &q->root, ppe_test_qd_plain(q, kinds[i], TC_H_ROOT), what);
		ppe_test_qd_is(q, what);
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_qd_cake(q), 0, "%s", q->n->why);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_shape_active(ppe), "after %s", what);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_qdisc_get(q->n, q->dev).offload, "after %s",
				      what);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(ppe_test_port_bps(q->t, q->port),
							  100000000), "after %s", what);
		/* The port's own queues are as they are without a qdisc. */
		ppe_test_qd_same(q, 0, what);
		ppe_test_qd_same(q, 1, what);
		KUNIT_EXPECT_EQ(test, netdev_get_num_tc(q->dev), 0);
		q->root = (struct ppe_test_qd) {};
	}
	for (i = 0; i < ARRAY_SIZE(kinds); i++) {
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_qd_cake(q), 0, "%s", q->n->why);
		KUNIT_EXPECT_TRUE(test, ppe_shape_active(ppe));
		ppe_test_qd_set(q, &q->root, ppe_test_qd_plain(q, kinds[i], TC_H_ROOT),
				"after a cake");
		KUNIT_EXPECT_FALSE(test, ppe_shape_active(ppe));
		ppe_test_qd_is(q, "after a cake");
	}
	ppe_test_qd_stop(q);
}

/* The link's speed and the longest frame may change under a qdisc. */
static void ppe_test_qdisc_link(struct kunit *test)
{
	static const enum ppe_test_qkind kinds[] = {
		PPE_TEST_TBF, PPE_TEST_ETS, PPE_TEST_PRIO, PPE_TEST_MQPRIO,
	};
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	unsigned int i, mtu = q->dev->mtu;

	for (i = 0; i < ARRAY_SIZE(kinds); i++) {
		ppe_test_qd_set(q, &q->root, ppe_test_qd_plain(q, kinds[i], TC_H_ROOT), "new");
		q->n->on &= ~BIT(q->port);
		ppe_test_no_link(q->n->hw, q->port);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(!netif_carrier_ok(q->dev)));
		q->speed = SPEED_1000;
		ppe_test_link(q->n->hw, q->port, q->speed, DUPLEX_FULL, 0);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(netif_carrier_ok(q->dev)));
		q->n->on |= BIT(q->port);
		ppe_test_qd_is(q, "at 1 Gbit/s");
		rtnl_lock();
		KUNIT_EXPECT_EQ(test, dev_set_mtu(q->dev, 9000), 0);
		rtnl_unlock();
		ppe_test_qd_is(q, "with long frames");
		KUNIT_EXPECT_EQ(test, ppe_test_updown(q->n, q->dev, false), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_updown(q->n, q->dev, true), 0);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(netif_carrier_ok(q->dev)));
		rtnl_lock();
		KUNIT_EXPECT_EQ(test, dev_set_mtu(q->dev, mtu), 0);
		rtnl_unlock();
		ppe_test_net_link(q->n, q->port, false);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(!netif_carrier_ok(q->dev)));
		ppe_test_net_link(q->n, q->port, true);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(netif_carrier_ok(q->dev)));
		q->speed = SPEED_2500;
		ppe_test_qd_is(q, "as before");
	}
	ppe_test_qd_stop(q);
}

/* The queue that a frame takes which a CPU sends */
static int ppe_test_qd_pick(struct net_device *dev, struct sk_buff *skb, unsigned int cpu)
{
	int queue;

	/* As the stack notes it when a socket sends */
	skb->sender_cpu = cpu + 1;
	local_bh_disable();
	queue = netdev_pick_tx(dev, skb, NULL);
	local_bh_enable();

	return queue;
}

/* Each CPU has a queue of its own, with an mqprio one for the class, and then again. */
static void ppe_test_qdisc_steer(struct kunit *test)
{
	struct ppe_test_tree *q = ppe_test_qd_start(test);
	unsigned int cpu, prio, run;
	struct ppe_test_qd d;
	struct sk_buff *skb = kunit_zalloc_skb(test, 100, GFP_KERNEL);
	unsigned long seen;
	int queue;

	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb->dev = q->dev;
	d = ppe_test_qd_plain(q, PPE_TEST_MQPRIO, TC_H_ROOT);
	d.bands = 3;
	for (prio = 0; prio <= TC_PRIO_MAX; prio++)
		d.map[prio] = prio % 3;
	for (run = 0; run < 3; run++) {
		seen = 0;
		for_each_online_cpu(cpu)
			for (prio = 0; prio < 3; prio++) {
				skb->priority = prio;
				queue = ppe_test_qd_pick(q->dev, skb, cpu);
				if (run != 1) {
					KUNIT_EXPECT_TRUE_MSG(test, prio ? seen & BIT(queue) :
								    !(seen & BIT(queue)),
							      "CPU %u, queue %d", cpu, queue);
				} else {
					KUNIT_EXPECT_GE(test, queue, prio);
					KUNIT_EXPECT_LE(test, queue, prio == 2 ? 3 : prio);
				}
				seen |= BIT(queue);
			}
		if (run != 1)
			KUNIT_EXPECT_EQ_MSG(test, hweight_long(seen),
					    min(num_online_cpus(), q->dev->real_num_tx_queues),
					    "run %u", run);
		if (run == 0) {
			ppe_test_qd_set(q, &q->root, d, "mqprio");
			KUNIT_EXPECT_EQ(test, netdev_get_num_tc(q->dev), 3);
			ppe_test_qd_is(q, "mqprio");
		} else if (run == 1) {
			ppe_test_qd_del(q, &q->root, "mqprio away");
			KUNIT_EXPECT_EQ(test, netdev_get_num_tc(q->dev), 0);
		}
	}
	ppe_test_qd_stop(q);
}

static struct kunit_case ppe_test_qdisc_cases[] = {
	PPE_TEST_CASE(ppe_test_qdisc_trees),
	PPE_TEST_CASE(ppe_test_qdisc_shrink),
	PPE_TEST_CASE(ppe_test_qdisc_blind),
	PPE_TEST_CASE(ppe_test_qdisc_random),
	PPE_TEST_CASE(ppe_test_qdisc_look),
	PPE_TEST_CASE(ppe_test_qdisc_stats),
	PPE_TEST_CASE(ppe_test_qdisc_edges),
	PPE_TEST_CASE(ppe_test_qdisc_apart),
	PPE_TEST_CASE(ppe_test_qdisc_unasked),
	PPE_TEST_CASE(ppe_test_qdisc_refuse),
	PPE_TEST_CASE(ppe_test_qdisc_cake),
	PPE_TEST_CASE(ppe_test_qdisc_link),
	PPE_TEST_CASE(ppe_test_qdisc_steer),
	{}
};

static struct kunit_suite ppe_test_qdisc_suite = {
	.name = "qcom-ppe-v1-qdisc",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_qdisc_cases,
};

kunit_test_suite(ppe_test_qdisc_suite);
