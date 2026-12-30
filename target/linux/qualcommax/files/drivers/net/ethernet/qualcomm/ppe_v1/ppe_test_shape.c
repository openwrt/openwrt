// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The shaper. Packets of connections go through its queues and the loop and have
 * to leave as they would without it. What waits in the queues is said by the
 * test, and what the driver makes of it is seen in the scheduler's weights and in
 * what the classifier does to packets of every kind.
 */

#include <linux/bitfield.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kthread.h>
#include <linux/netlink.h>
#include <linux/prandom.h>
#include <linux/seq_file.h>
#include <net/inet_ecn.h>
#include <net/ipv6.h>

#include "ppe_edma.h"
#include "ppe_flow.h"
#include "ppe_test_shape.h"

/*
 * Buffers of a queue that take longer at 10 Mbit/s than three times the delay that
 * is aimed at, 15 ms, and leave some of the 97 that it may have
 */
#define PPE_TEST_LONG		80

/*
 * An interval, in us, in which the law has told nobody by the end of a case. What is far too
 * long is marked all the same.
 */
#define PPE_TEST_NEVER		(1000 * USEC_PER_SEC)

/* Looks that the shaper may have taken since a packet to mark was due */
#define PPE_TEST_LATE		100

/* No resource has more. */
#define PPE_TEST_HOG		4096

/* Entries of the classifier's tables that are in use */
static unsigned int ppe_test_acl_used(struct ppe_test_flows *t)
{
	return ppe_test_entries(t, PPE_TBL_ACL_RULE, 0) +
	       ppe_test_entries(t, PPE_TBL_ACL_MASK, 0) +
	       ppe_test_entries(t, PPE_TBL_ACL_ACTION, 0) +
	       ppe_test_entries(t, PPE_TBL_ACL_EXT1, 0) +
	       ppe_test_entries(t, PPE_TBL_ACL_EXT2, 0) +
	       ppe_test_entries(t, PPE_TBL_ACL_EXT4, 0);
}

static const enum ppe_res_id ppe_test_shape_res[] = {
	PPE_RES_ACL_LIST, PPE_RES_QUEUE, PPE_RES_NODE, PPE_RES_DRR, PPE_RES_VPORT,
	PPE_RES_XLT_LOOP, PPE_RES_METER,
};

void ppe_test_shape_begin(struct ppe_test_flows *t,
			  struct ppe_test_shape_was *was)
{
	struct ppe *ppe = t->n->hw->ppe;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ppe_test_shape_res); i++)
		was->used[i] = ppe_res_used(ppe, ppe_test_shape_res[i]);
	was->acl = ppe_test_acl_used(t);
	was->ipg = *ppe_model_entry(t->n->hw->m, PPE_TBL_IPG_PRE_LEN, 0);
}

void ppe_test_shape_end(struct ppe_test_flows *t,
			const struct ppe_test_shape_was *was,
			const char *what)
{
	struct ppe_model *m = t->n->hw->m;
	struct kunit *test = t->n->test;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ppe_test_shape_res); i++)
		KUNIT_EXPECT_EQ_MSG(test, ppe_res_used(m->ppe, ppe_test_shape_res[i]),
				    was->used[i], "%s: resource %u", what,
				    ppe_test_shape_res[i]);
	KUNIT_EXPECT_EQ_MSG(test, ppe_test_acl_used(t), was->acl, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, *ppe_model_entry(m, PPE_TBL_IPG_PRE_LEN, 0),
			    was->ipg, "%s", what);
	KUNIT_EXPECT_FALSE_MSG(test, ppe_shape_active(m->ppe), "%s", what);
	KUNIT_EXPECT_NULL_MSG(test, m->ppe->edma->loop, "%s", what);
	for (i = 0; i < PPE_PORTS; i++)
		KUNIT_EXPECT_EQ_MSG(test, ppe_model_entry(m, PPE_TBL_PORT_SHAPER, i)[1],
				    0, "%s: port %u", what, i);
	KUNIT_EXPECT_NULL_MSG(test, memchr_inv(ppe_model_entry(m, PPE_TBL_RING_QUEUE_MAP,
							       PPE_LOOP_RING), 0,
					       m->words[PPE_TBL_RING_QUEUE_MAP] * sizeof(u32)),
			      "%s", what);
}

/* What the driver is asked for. The way of ppe_test_shape_on() has its rate. */
static struct ppe_shape_conf ppe_test_shape_conf(unsigned int port, u64 rate,
						 unsigned int classes)
{
	return (struct ppe_shape_conf) {
		.rate = rate,
		.overhead = 18,
		.target = 5000,
		.interval = 100000,
		.port = port,
		.classes = classes,
	};
}

/* How a direction sorts its packets: not at all, or as cake does it */
enum ppe_test_sort { PPE_TEST_ALIKE, PPE_TEST_DS3, PPE_TEST_DS4 };

static const char * const ppe_test_sorts[] = { "besteffort", "diffserv3", "diffserv4" };

static int ppe_test_shape_sort(struct ppe_test_flows *t, enum ppe_shape_dir dir, u32 interval,
			       enum ppe_test_sort sort)
{
	struct ppe_shape_conf conf = ppe_test_shape_conf(5, 10000000,
							 sort == PPE_TEST_ALIKE ? 1 : 3);
	int ret;

	conf.interval = interval;
	conf.ds3 = sort == PPE_TEST_DS3;
	ret = ppe_shape_set(t->n->hw->ppe, dir, &conf, NULL);
	if (!ret) {
		t->shaped[dir] = 5;
		t->classes[dir] = conf.classes;
		t->ds3[dir] = conf.ds3;
	}

	return ret;
}

/* The class of a DSCP there. The tables have voice last, and diffserv3 has no video. */
static unsigned int ppe_test_shape_class(const struct ppe_test_flows *t, enum ppe_shape_dir dir,
					 u8 dscp)
{
	if (t->classes[dir] == 1)
		return 0;
	if (!t->ds3[dir])
		return ppe_test_diffserv4[dscp];

	return ppe_test_diffserv3[dscp] == 2 ? 3 : ppe_test_diffserv3[dscp];
}

static int ppe_test_shape_on(struct ppe_test_flows *t, enum ppe_shape_dir dir,
			     unsigned int port, unsigned int classes)
{
	struct ppe_shape_conf conf = ppe_test_shape_conf(port, 100000000, classes);
	int ret = ppe_shape_set(t->n->hw->ppe, dir, &conf, NULL);

	if (!ret) {
		t->shaped[dir] = port;
		t->classes[dir] = classes;
	}

	return ret;
}

/* What the driver says about a direction */
static struct ppe_shape_stats ppe_test_shape_stats(struct ppe_test_flows *t,
						   enum ppe_shape_dir dir)
{
	struct ppe_shape_stats st;

	ppe_shape_get_stats(t->n->hw->ppe, dir, &st);

	return st;
}

/* Times that a direction was to mark a sender's packets */
static unsigned int ppe_test_shape_tells(struct ppe_test_flows *t, enum ppe_shape_dir dir)
{
	struct ppe_shape_stats st = ppe_test_shape_stats(t, dir);

	return st.sum.told[0] + st.sum.told[1] + st.sum.told[2] + st.sum.told[3];
}

static unsigned int ppe_test_shape_dropped(struct ppe_test_flows *t,
					   enum ppe_shape_dir dir)
{
	struct ppe_shape_stats st = ppe_test_shape_stats(t, dir);

	return st.sum.drops[0] + st.sum.drops[1] + st.sum.drops[2] + st.sum.drops[3];
}

/*
 * Send in a direction of a connection until the driver has seen that this is not
 * a sparse flow. Returns the queue it has then.
 */
unsigned int ppe_test_shape_load(struct ppe_test_flows *t,
				 const struct ppe_test_way *w)
{
	/* One that knows no marks can be dropped. */
	const struct ppe_test_odd load = { "of many", .len = 1400, .loss = true };
	struct ppe_model *m = t->n->hw->m;
	unsigned int i;

	/*
	 * 6000 bytes in 100 ms make no flow a fast one. At least four are sent, and more at
	 * once if that is too slow for the line.
	 */
	for (i = 0; i < 400; i++) {
		ppe_test_flow_send(t, w, &load, false, false, "load");
		if (i % 4 == 3) {
			if (m->queue % PPE_TEST_SET >= PPE_TEST_SPARSE)
				break;
			if (i < 100 || i % 32 == 31)
				msleep(20);
		}
	}
	KUNIT_EXPECT_LT_MSG(t->n->test, i, 400, "port %u stays sparse", w->port);

	return m->queue;
}

/*
 * Wait for @cond, with a client that goes on sending: one that does not has no
 * queues of its own after a second.
 */
#define ppe_test_shape_until(_t, _w, _cond) ({				\
	unsigned long __end = jiffies + 10 * HZ;			\
	bool __ok;							\
									\
	while (!(__ok = !!(_cond)) && time_before(jiffies, __end))	\
		ppe_test_shape_load(_t, _w);				\
	__ok;								\
})

/* Weight of a queue against the others of its node */
unsigned int ppe_test_weight(struct ppe_test_flows *t, unsigned int queue)
{
	u32 val = *ppe_model_entry(t->n->hw->m, PPE_TBL_L0_FLOW_MAP, queue);

	KUNIT_EXPECT_EQ(t->n->test, FIELD_GET(PPE_L0_C_WEIGHT, val),
			FIELD_GET(PPE_L0_E_WEIGHT, val));

	return FIELD_GET(PPE_L0_C_WEIGHT, val);
}

/* Bits per second that the node of a queue lets through */
u64 ppe_test_node_bps(struct ppe_test_flows *t, unsigned int queue)
{
	struct ppe_model *m = t->n->hw->m;
	struct ppe_node_shaper e;
	u32 node;

	node = FIELD_GET(PPE_L0_NODE, *ppe_model_entry(m, PPE_TBL_L0_FLOW_MAP, queue));
	ppe_unpack_node_shaper(ppe_model_entry(m, PPE_TBL_L1_SHAPER, node), &e);
	if (!e.c_enable)
		return 0;

	return div_u64(ppe_test_rate_of(m->ppe, 64, e.cir, e.unit), 1000);
}

u64 ppe_test_port_bps(struct ppe_test_flows *t, unsigned int port)
{
	struct ppe_model *m = t->n->hw->m;
	struct ppe_port_shaper e;

	ppe_unpack_port_shaper(ppe_model_entry(m, PPE_TBL_PORT_SHAPER, port), &e);
	if (!e.enable)
		return 0;

	return div_u64(ppe_test_rate_of(m->ppe, 8, e.cir, e.unit), 1000);
}

/* Are two numbers the same but for a hundredth, and one? */
bool ppe_test_near(u64 is, u64 want)
{
	return abs_diff(is, want) <= div_u64(want, 100) + 1;
}

static void ppe_test_shape_off(struct ppe_test_flows *t, enum ppe_shape_dir dir)
{
	ppe_shape_clear(t->n->hw->ppe, dir);
	t->shaped[dir] = 0;
}

/*
 * The shaper whose queues a packet was in, by their group of buffers: 2 on the way up and 3
 * on the way down. A packet for a port and not for a number of the shaper is in none.
 */
static enum ppe_shape_dir ppe_test_shape_by(struct ppe_model *m)
{
	struct ppe_ac_uni e;

	if (m->queue >= PPE_UCAST_QUEUES)
		return PPE_SHAPE_NONE;
	ppe_unpack_ac_uni(ppe_model_entry(m, PPE_TBL_AC_UNI, m->queue), &e);

	return e.group == 2 ? PPE_SHAPE_UP : e.group == 3 ? PPE_SHAPE_DOWN : PPE_SHAPE_NONE;
}

/*
 * Packets of every connection, and that they went the way of a shaped one: by the queues of
 * their direction, and on the way down by the loop.
 */
void ppe_test_shape_check(struct ppe_test_flows *t, const char *what)
{
	struct ppe_model *m = t->n->hw->m;
	struct kunit *test = t->n->test;
	unsigned int i, d, looped;

	ppe_test_flow_held(t, what);
	for (i = 0; i < t->num; i++)
		for (d = 0; d < 2; d++) {
			const struct ppe_test_way *w = &t->conn[i].way[d];

			looped = m->looped;
			m->queue = PPE_UCAST_QUEUES;
			ppe_test_flow_send(t, w, &ppe_test_odds[0], false,
					   !t->conn[i].in[d], what);
			KUNIT_EXPECT_EQ_MSG(test, m->looped - looped,
					    t->conn[i].in[d] &&
					    ppe_test_flow_dir(t, w) == PPE_SHAPE_DOWN,
					    "%s: port %u to %x", what, w->port, w->ports);
			if (t->conn[i].in[d])
				KUNIT_EXPECT_EQ_MSG(test, ppe_test_shape_by(m),
						    ppe_test_flow_dir(t, w),
						    "%s: port %u to %x, session %u, queue %u",
						    what, w->port, w->ports, w->out.session,
						    m->queue);
		}
	KUNIT_EXPECT_EQ_MSG(test, m->edma.bad, 0, "%s: %s", what, m->edma.why);
}

/*
 * Routed connections of every kind while the shapers come and go in every order,
 * with flows from before and with new ones
 */
static void ppe_test_shape_flows(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(2) | BIT(5), 24);
	struct ppe_test_side lan[3], wan;
	struct ppe_test_shape_was was;
	unsigned int i, on, bit, round;
	static const u8 order[] = { 1, 3, 2, 0, 2, 3, 1, 0 };

	ppe_test_shape_begin(t, &was);
	lan[0] = ppe_test_port_side(t, 1, 1, 0, 0);
	lan[1] = ppe_test_port_side(t, 2, 2, 0, 0);
	lan[2] = lan[0];
	lan[2].peer[4] = 0x99;
	wan = ppe_test_port_side(t, 5, 3, 0, 0);

	for (round = 0; round < 2; round++) {
		for (i = 0, on = 0; i < ARRAY_SIZE(order); i++) {
			char what[48];

			snprintf(what, sizeof(what), "round %u, step %u, shaping %u",
				 round, i, order[i]);
			for (bit = 0; bit < 2; bit++) {
				if (!((on ^ order[i]) & BIT(bit)))
					continue;
				if (order[i] & BIT(bit))
					KUNIT_EXPECT_EQ_MSG(test,
							    ppe_test_shape_on(t, bit, 5,
									      round ? 3 : 1),
							    0, "%s", what);
				else
					ppe_test_shape_off(t, bit);
			}
			on = order[i];
			ppe_test_shape_check(t, what);
			ppe_test_flow_new(t, &lan[i % 3], &wan, i & 1,
					  i & 2 ? IPPROTO_TCP : IPPROTO_UDP,
					  i & 1 ? PPE_TEST_ROUTE : PPE_TEST_SNAT);
			ppe_test_shape_check(t, what);
			if (!on)
				ppe_test_shape_end(t, &was, what);
		}
		ppe_test_flow_new(t, &lan[0], &lan[1], false, IPPROTO_TCP, PPE_TEST_ROUTE);
		ppe_test_shape_check(t, "between local ports");
		ppe_test_flows_empty(t);
	}
	ppe_test_flows_stop(t);
}

/*
 * PPPoE sessions of the uplink, without a tag and in a VLAN: some are there before the
 * shapers, others begin while they are, and go and come again.
 */
static void ppe_test_shape_sessions(struct kunit *test)
{
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(2) | BIT(5), 24);
	struct ppe_test_side lan[2], wan[4];
	struct ppe_test_shape_was was;
	unsigned int on, i, k, d, dir;
	struct ppe_test_conn *c;
	char what[48];

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(t->n, PPE_TEST_FOREIGN + 1, "vlan", &vid7, 1,
						ppe_test_net_port(t->n, 5)), 0);
	ppe_test_settled(t->n);
	ppe_test_shape_begin(t, &was);
	lan[0] = ppe_test_port_side(t, 1, 1, 0, 0);
	lan[1] = ppe_test_port_side(t, 2, 2, 0, 0);
	wan[0] = ppe_test_port_side(t, 5, 3, 0, 77);
	wan[1] = ppe_test_port_side(t, 5, 3, 0, 78);
	wan[2] = ppe_test_port_side(t, 5, 3, 7, 79);
	wan[3] = ppe_test_port_side(t, 5, 3, 0, 0);

	/* Up, down, and both */
	for (on = 1; on < 4; on++) {
		snprintf(what, sizeof(what), "shaping %u", on);
		ppe_test_flow_new(t, &lan[0], &wan[0], false, IPPROTO_TCP, PPE_TEST_SNAT);
		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
			if (on & BIT(dir))
				KUNIT_ASSERT_EQ(test, ppe_test_shape_on(t, dir, 5, 1), 0);
		ppe_test_shape_check(t, what);
		/* A second one of the same session, then others, each in one direction first */
		for (i = 0; i < 5; i++) {
			c = ppe_test_flow_new(t, &lan[i & 1], &wan[i % 4], i == 4, IPPROTO_UDP,
					      i == 4 ? PPE_TEST_ROUTE : PPE_TEST_SNAT);
			ppe_test_shape_check(t, what);
			for (k = 0; k < 4; k++) {
				d = (k ^ i) & 1;
				if (k < 2)
					KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, c, d), 0);
				else
					KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, d), 0);
				ppe_test_shape_check(t, what);
			}
		}
		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
			ppe_test_shape_off(t, dir);
		ppe_test_shape_check(t, "without shapers");
		ppe_test_flows_empty(t);
		ppe_test_shape_end(t, &was, what);
	}
	ppe_test_link_del(t->n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/* Where the clients are: at ports, at an interface of another driver, or one at each */
enum ppe_test_clients { PPE_TEST_WIRED, PPE_TEST_WIFI, PPE_TEST_MIXED };

/*
 * Shaping at 10 Mbit/s for three connections with the uplink, the first two of one
 * client with IPv4 and IPv6, the third of another one. All have a set of queues
 * of their own.
 */
static struct ppe_test_flows *ppe_test_shape_ready_at(struct kunit *test,
						      unsigned int classes, u32 interval,
						      enum ppe_test_clients where)
{
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(2) | BIT(5), 8);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(t, 2, 2, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	struct ppe_shape_conf conf = ppe_test_shape_conf(5, 10000000, classes);
	struct net_device *dev;
	unsigned int dir;

	if (where != PPE_TEST_WIRED) {
		dev = ppe_test_lane_add(t->n, PPE_TEST_FOREIGN);
		ppe_test_flow_device(t, dev, false);
		ppe_test_settled(t->n);
		a = ppe_test_lane_side(dev, 0, 0);
	}
	if (where == PPE_TEST_WIFI) {
		b = a;
		ppe_test_station(b.peer, 1);
	}
	conf.interval = interval;
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		KUNIT_ASSERT_EQ(test, ppe_shape_set(t->n->hw->ppe, dir, &conf, NULL), 0);
		t->shaped[dir] = 5;
		t->classes[dir] = classes;
	}
	ppe_test_flow_new(t, &a, &wan, false, IPPROTO_TCP, PPE_TEST_SNAT);
	ppe_test_flow_new(t, &a, &wan, true, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_flow_new(t, &b, &wan, false, IPPROTO_UDP, PPE_TEST_SNAT);
	ppe_test_beats_start(test);

	return t;
}

static struct ppe_test_flows *ppe_test_shape_ready(struct kunit *test,
						   unsigned int classes, u32 interval)
{
	return ppe_test_shape_ready_at(test, classes, interval, PPE_TEST_WIRED);
}

static void ppe_test_shape_done(struct ppe_test_flows *t)
{
	KUNIT_EXPECT_EQ_MSG(t->n->test, t->n->hw->m->edma.bad, 0, "%s",
			    t->n->hw->m->edma.why);
	ppe_test_shape_off(t, PPE_SHAPE_DOWN);
	ppe_test_shape_off(t, PPE_SHAPE_UP);
	ppe_test_flows_empty(t);
	if (t->n->dev[PPE_TEST_FOREIGN]) {
		ppe_test_flow_nodevice(t);
		ppe_test_link_del(t->n, PPE_TEST_FOREIGN);
	}
	ppe_test_flows_stop(t);
}

/* Way of a connection whose packets pass the shaper of a direction */
static const struct ppe_test_way *ppe_test_shape_way(struct ppe_test_flows *t,
						     unsigned int conn,
						     enum ppe_shape_dir dir)
{
	return &t->conn[conn].way[dir == PPE_SHAPE_DOWN];
}

/**
 * ppe_test_shape_feed() - send a long packet that the shaper can mark
 * @t: the flowtable
 * @w: its direction
 *
 * A packet to mark is only waited for while some are seen. This one has a mark or not.
 */
void ppe_test_shape_feed(struct ppe_test_flows *t, const struct ppe_test_way *w)
{
	static const struct ppe_test_odd ect = {
		"that can be marked", .len = 1400, .tos = INET_ECN_ECT_0, .ce = true,
	};
	unsigned int unmarked = t->unmarked;

	ppe_test_flow_send(t, w, &ect, false, false, "in between");
	t->unmarked = unmarked;
}

/*
 * As long as far too much waits every packet that can have a mark gets one. That
 * the client's packets are seen by the rule that marks them is no reason to stop.
 */
static void ppe_test_shape_steady(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, PPE_TEST_NEVER);
	const struct ppe_test_odd ect = {
		"with ECN", .len = 1400, .tos = INET_ECN_ECT_0, .ce = true,
	};
	unsigned int dir, queue, sent, round, best;
	const struct ppe_test_way *w;
	unsigned long end;
	u32 marks;

	/* The timer that marks is on the last core. */
	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		w = ppe_test_shape_way(t, 0, dir);
		queue = ppe_test_shape_load(t, w);
		marks = ppe_test_shape_tells(t, dir);
		ppe_model_waits(t->n->hw->m, queue, PPE_TEST_LONG);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(({
			ppe_test_shape_feed(t, w);
			ppe_test_shape_tells(t, dir) > marks + 1;
		})));
		/* The timer of a guest can be late, but not each time. */
		for (round = 0, best = 1000; round < 5 && best > 5; round++) {
			t->unmarked = 0;
			end = jiffies + HZ / 2;
			for (sent = 0; time_before(jiffies, end); sent++)
				ppe_test_flow_send(t, w, &ect, false, false, "far too much waits");
			best = min(best, 1000 * t->unmarked / sent);
		}
		KUNIT_EXPECT_LE_MSG(test, best, 5, "of 1000, direction %u", dir);
		ppe_model_waits(t->n->hw->m, queue, -PPE_TEST_LONG);
	}
	ppe_test_shape_done(t);
}

/* Times that the timer has looked at a direction. Its group is 3 for the way down, or 2. */
static unsigned int ppe_test_shape_looks(struct ppe_model *m, enum ppe_shape_dir dir)
{
	return READ_ONCE(m->looks[dir == PPE_SHAPE_DOWN ? 3 : 2]);
}

/*
 * A client whose packets wait for too long is marked: every packet of its with an
 * ECN bit that has 1000 bytes or more, and no packet of anybody else.
 */
static void ppe_test_shape_marks_at(struct kunit *test, enum ppe_test_clients where)
{
	static const u16 lens[] = { 60, 999, 1000, 1400 };
	struct ppe_test_flows *t = ppe_test_shape_ready_at(test, 1, PPE_TEST_NEVER, where);
	struct ppe_model *m = t->n->hw->m;
	unsigned int dir, v6, i, tos, queue;
	struct ppe_test_odd odd = { "to be marked" };
	const struct ppe_test_way *w, *other;
	unsigned int idle, marks, looks, sent = 0;

	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		idle = ppe_test_shape_tells(t, !dir);
		for (v6 = 0; v6 < 2; v6++) {
			w = ppe_test_shape_way(t, v6, dir);
			other = ppe_test_shape_way(t, 2, dir);
			ppe_test_shape_load(t, other);
			queue = ppe_test_shape_load(t, w);

			marks = ppe_test_shape_tells(t, dir);
			ppe_model_waits(m, queue, PPE_TEST_LONG);
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(({
				ppe_test_shape_feed(t, w);
				ppe_test_shape_tells(t, dir) > marks + 1;
			})));
			for (tos = 0; tos < 256; tos++)
				for (i = 0; i < ARRAY_SIZE(lens); i++) {
					if (tos / 4 != 46 && i < 3 && tos % 16 > 3)
						continue;
					odd.tos = tos;
					odd.len = lens[i];
					odd.ce = tos & INET_ECN_MASK && lens[i] >= 1000;
					sent += odd.ce;
					ppe_test_flow_send(t, w, &odd, false, false,
							   "too long a queue");
					/* A mark takes no packet out of its lane. */
					KUNIT_EXPECT_EQ_MSG(test, m->queue, queue, "TOS %x", tos);
					odd.ce = false;
					if (!(tos & 0x1c))
						ppe_test_flow_send(t, other, &odd, false,
								   false, "another client");
				}

			/*
			 * 24 buffers take less than the delay that is aimed at, and the
			 * packet that is sent has six of them.
			 */
			ppe_model_waits(m, queue, 18 - PPE_TEST_LONG);
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(({
				/* A mark that is still to be had shows only with a packet. */
				ppe_test_shape_feed(t, w);
				marks = ppe_test_shape_tells(t, dir);
				looks = ppe_test_shape_looks(m, dir);
				usleep_range(20000, 21000);
				ppe_test_shape_feed(t, w);
				ppe_test_shape_tells(t, dir) == marks &&
				ppe_test_shape_looks(m, dir) - looks > 2;
			})));
			odd.tos = INET_ECN_ECT_0;
			odd.len = 1400;
			ppe_test_flow_send(t, w, &odd, false, false, "a short queue");
			ppe_model_waits(m, queue, -18);
		}
		KUNIT_EXPECT_EQ(test, ppe_test_shape_tells(t, !dir), idle);
	}
	KUNIT_EXPECT_GT(test, sent, 900);
	KUNIT_EXPECT_LT_MSG(test, t->unmarked, sent / 10, "of %u", sent);
	ppe_test_shape_done(t);
}

static void ppe_test_shape_marks(struct kunit *test)
{
	ppe_test_shape_marks_at(test, PPE_TEST_WIRED);
}

static void ppe_test_shape_marks_wifi(struct kunit *test)
{
	ppe_test_shape_marks_at(test, PPE_TEST_WIFI);
}

/*
 * A client that knows no marks loses a packet now and then: a long one of its own,
 * and one for each time that the law wants to tell it.
 */
static void ppe_test_shape_losses_at(struct kunit *test, enum ppe_test_clients where)
{
	/* Long enough for more than one packet between two losses, also on a PC that is busy */
	struct ppe_test_flows *t = ppe_test_shape_ready_at(test, 1, 20000, where);
	/*
	 * The classifier takes the length of an IPv6 packet without its header, and one rule
	 * drops those of both versions.
	 */
	const struct ppe_test_odd plain = { "without ECN", .len = 1000, .loss = true };
	const struct ppe_test_odd shorter[] = {
		{ "that is short", .len = 959 },
		{ "that is short", .len = 999 },
	};
	const struct ppe_test_odd often[] = {
		{ "of the other client", .len = 1400 },
		{ "with ECN", .len = 1400, .tos = INET_ECN_ECT_1, .ce = true },
	};
	struct ppe_shape_conf fast = ppe_test_shape_conf(5, 100000000, 1);
	struct ppe_model *m = t->n->hw->m;
	const struct ppe_test_way *w, *other;
	unsigned int k, dir, v6, queue, i, drops, marks, sent, now, waits;
	unsigned long end;

	fast.interval = 2000;
	fast.target = 1000;
	/* The timer waits for the packet that it drops, on the last core. */
	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	for (k = 0; k < 2 * PPE_SHAPE_DIRS; k++) {
		dir = k % 2;
		waits = k < 2 ? PPE_TEST_LONG : 5 * PPE_TEST_LONG;
		if (k >= 2)
			KUNIT_ASSERT_EQ(test, ppe_shape_set(m->ppe, dir, &fast, NULL), 0);
		for (v6 = 0; v6 < 2; v6++) {
			w = ppe_test_shape_way(t, v6, dir);
			other = ppe_test_shape_way(t, 2, dir);
			queue = ppe_test_shape_load(t, w);
			drops = ppe_test_shape_dropped(t, dir);
			marks = ppe_test_shape_tells(t, dir);
			t->lost = 0;
			sent = 0;
			ppe_model_waits(m, queue, waits);
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(({
				ppe_test_shape_feed(t, w);
				ppe_test_shape_tells(t, dir) > marks + 1;
			})));
			end = jiffies + 10 * HZ;
			do {
				for (i = 0; i < 50; i++, sent++)
					ppe_test_flow_send(t, w, &plain, false, false, "drops");
				ppe_test_flow_send(t, other, &often[0], false, false, "drops");
				ppe_test_flow_send(t, w, &shorter[v6], false, false, "drops");
				ppe_test_flow_send(t, w, &often[1], false, false, "drops");
			} while (ppe_test_shape_dropped(t, dir) < drops + 5 &&
				 time_before(jiffies, end));
			ppe_model_waits(m, queue, -(int)waits);
			now = ppe_test_shape_dropped(t, dir) - drops;
			KUNIT_EXPECT_GE_MSG(test, now, 5, "way %u", k);
			KUNIT_EXPECT_GE_MSG(test, t->lost, now, "way %u", k);
			/*
			 * A second one may have come before the rule was gone. On a slow line
			 * it stays until the timer runs again. The driver drops just one.
			 */
			if (where == PPE_TEST_WIFI && dir == PPE_SHAPE_UP)
				KUNIT_EXPECT_EQ_MSG(test, t->lost, now, "way %u", k);
			else if (k >= 2)
				KUNIT_EXPECT_LE_MSG(test, t->lost, 2 * now, "way %u", k);
			else
				KUNIT_EXPECT_LT_MSG(test, t->lost, sent, "way %u", k);
		}
	}
	ppe_test_shape_done(t);
}

static void ppe_test_shape_losses(struct kunit *test)
{
	ppe_test_shape_losses_at(test, PPE_TEST_WIRED);
}

static void ppe_test_shape_losses_wifi(struct kunit *test)
{
	ppe_test_shape_losses_at(test, PPE_TEST_WIFI);
}

/* Times that packets were to be marked, and those that left with a mark, in some microseconds */
struct ppe_test_marked {
	unsigned int marks;
	unsigned int packets;
	/* Times from one look of the shaper to the next in which at least one did */
	unsigned int spells;
	unsigned int sent;
	unsigned int us;
	/* Of that the times without a packet for more than 10 ms, when nobody can be told */
	unsigned int away;
	/* The longest time without a packet, and without a look of the shaper */
	unsigned int gap;
	unsigned int still;
	/* The longest time that the guest stood still */
	unsigned int stood;
	unsigned int looks;
	unsigned int queue;
};

static struct ppe_test_marked ppe_test_shape_count_dscp(struct ppe_test_flows *t,
							const struct ppe_test_way *w,
							enum ppe_shape_dir dir,
							unsigned int ms, u8 dscp)
{
	const struct ppe_test_odd ect = {
		"with ECN", .len = 1400, .tos = dscp << 2 | INET_ECN_ECT_0, .ce = true,
	};
	unsigned int marks = ppe_test_shape_tells(t, dir), unmarked = t->unmarked;
	unsigned int looks = ppe_test_shape_looks(t->n->hw->m, dir), look = looks, n;
	unsigned int spell = looks - 1, without, gap;
	unsigned long end = jiffies + msecs_to_jiffies(ms);
	struct ppe_test_marked c = {};
	ktime_t began = ktime_get(), last = began, looked = began, now;

	ppe_test_stood();
	for (; time_before(jiffies, end); c.sent++) {
		without = t->unmarked;
		ppe_test_flow_send(t, w, &ect, false, false, "a stream");
		now = ktime_get();
		gap = ktime_us_delta(now, last);
		c.gap = max(c.gap, gap);
		if (gap > 10 * USEC_PER_MSEC)
			c.away += gap;
		last = now;
		n = ppe_test_shape_looks(t->n->hw->m, dir);
		if (t->unmarked == without && n != spell) {
			c.spells++;
			spell = n;
		}
		if (n != look)
			looked = now;
		look = n;
		c.still = max_t(s64, c.still, ktime_us_delta(now, looked));
	}
	c.marks = ppe_test_shape_tells(t, dir) - marks;
	c.packets = c.sent - (t->unmarked - unmarked);
	c.us = ktime_us_delta(ktime_get(), began);
	c.looks = ppe_test_shape_looks(t->n->hw->m, dir) - looks;
	c.stood = ppe_test_stood();
	c.queue = t->n->hw->m->queue;
	t->unmarked = unmarked;

	return c;
}

/* Packets that waited and were not marked: what the driver thinks of them */
static void ppe_test_shape_why(struct ppe_test_flows *t, enum ppe_shape_dir dir, unsigned int queue,
			       const struct ppe_test_marked *c)
{
	struct ppe_shape_stats st = ppe_test_shape_stats(t, dir);
	struct ppe_model *m = t->n->hw->m;
	struct seq_file s = { .size = 4096 };
	unsigned int i;

	s.buf = kunit_kzalloc(t->n->test, s.size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(t->n->test, s.buf);
	mutex_init(&s.lock);
	ppe_shape_show(t->n->hw->ppe, &s);
	kunit_info(t->n->test, "%.*s\n", (int)s.count, s.buf);
	kunit_info(t->n->test,
		   "%u sent in %u us with a gap of %u, %u looks and none in %u us, the guest stood for %u us, %u wait in %u and the last one took %u\n",
		   c->sent, c->us, c->gap, c->looks, c->still, c->stood,
		   *ppe_model_entry(m, PPE_TBL_AC_UNI_CNT, queue), queue, c->queue);
	for (i = 0; i < ARRAY_SIZE(st.delay); i++)
		kunit_info(t->n->test, "class %u: delay %u, at most %u, told %u, %u marks\n", i,
			   st.delay[i], st.peak[i], st.sum.told[i], st.sum.marks[i]);
}

static struct ppe_test_marked ppe_test_shape_count(struct ppe_test_flows *t,
						   const struct ppe_test_way *w,
						   enum ppe_shape_dir dir, unsigned int ms)
{
	return ppe_test_shape_count_dscp(t, w, dir, ms, 0);
}

/*
 * How often CoDel (RFC 8289) tells the sender in that time: first after an interval,
 * and then after the interval by the square root of how often it has.
 */
static unsigned int ppe_test_shape_law(unsigned int us, unsigned int interval)
{
	unsigned int n = 0, at = interval;

	while (at < us)
		at += interval * 1000 / int_sqrt(++n * 1000000);

	return n;
}

/*
 * Time from the first mark to the second one, in microseconds, and how long the guest stood
 * still meanwhile. The second that it has for that begins again then.
 */
static unsigned int ppe_test_shape_second(struct ppe_test_flows *t,
					  const struct ppe_test_way *w,
					  enum ppe_shape_dir dir, unsigned int queue,
					  unsigned int *stood)
{
	unsigned int marks = ppe_test_shape_tells(t, dir), now = marks, us;
	unsigned long end = jiffies + HZ, last = jiffies + 20 * HZ;
	ktime_t first = 0;
	struct ppe_test_marked c;

	*stood = 0;
	ppe_test_stood();
	while (time_before(jiffies, end)) {
		us = ppe_test_stood();
		*stood = max(*stood, us);
		if (us > PPE_TEST_STOOD && time_before(jiffies, last))
			end = jiffies + HZ;
		ppe_test_shape_feed(t, w);
		now = ppe_test_shape_tells(t, dir);
		if (now > marks && !first)
			first = ktime_get();
		if (now > marks + 1)
			return ktime_us_delta(ktime_get(), first);
	}
	KUNIT_FAIL(t->n->test, "no second mark, direction %u, %u marks", dir, now - marks);
	c = ppe_test_shape_count(t, w, dir, 100);
	ppe_test_shape_why(t, dir, queue, &c);

	return 0;
}

/*
 * A packet that waits a little longer than it should: the client is told now and then,
 * by few packets. It goes on with the law where it was if the queue is too long again
 * soon after, and begins with one if not.
 */
static void ppe_test_shape_gentle(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, 100000);
	struct ppe_shape_conf conf = ppe_test_shape_conf(5, 10000000, 1);
	struct ppe_model *m = t->n->hw->m;
	const struct ppe_test_way *w;
	unsigned int dir, queue, i, gap, us, stood, law = 0, least;
	struct ppe_shape_stats st;
	struct ppe_test_marked c;
	ktime_t from;
	bool ok;

	/* The timer that marks is on the last core. */
	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		w = ppe_test_shape_way(t, 0, dir);
		queue = ppe_test_shape_load(t, w);
		/* A flow that begins is told at once. */
		stood = ppe_test_shape_count(t, w, dir, 250).stood;

		/*
		 * 5.3 ms at 10 Mbit/s, where 5 ms are aimed at and 15 ms are far too much.
		 * A packet of the stream that is just there makes it 6.6 ms.
		 */
		for (i = 0, ok = false; i < 10 && !ok; i++) {
			/* The law's time begins with them, also if the guest stands still then. */
			from = ktime_get();
			ppe_model_waits(m, queue, 26);
			c = ppe_test_shape_count(t, w, dir, 1100);
			us = ktime_us_delta(ktime_get(), from);
			ppe_model_waits(m, queue, -26);
			law = ppe_test_shape_law(us, 100000);
			least = ppe_test_shape_law(us - min(us, c.away), 100000) * 3 / 4;
			st = ppe_test_shape_stats(t, dir);
			stood = max(stood, c.stood);
			/* Packets that pile up in a slow guest are marked as far too much. */
			if (st.peak[0] < 15000 && stood < PPE_TEST_STOOD / 4)
				KUNIT_EXPECT_LE_MSG(test, c.marks, law,
						    "%u us, %u of them counted, stood for %u us, direction %u, try %u",
						    us, c.us, stood, dir, i);
			/*
			 * A guest can be late with the timer or the packets. If none comes
			 * at once, all are marked until the timer runs again.
			 */
			ok = st.peak[0] < 15000 && c.marks <= law &&
			     c.marks >= least && c.packets >= c.marks / 2 &&
			     c.packets <= c.sent / 4;
			/* The law begins again after 16 intervals. */
			stood = ppe_test_shape_count(t, w, dir, ok ? 50 : 1700).stood;
		}
		KUNIT_EXPECT_TRUE_MSG(test, ok,
				      "%u of %u marks, %u of %u packets, stood for %u us, direction %u",
				      c.marks, law, c.packets, c.sent, c.stood, dir);
		c = ppe_test_shape_count(t, w, dir, 50);
		KUNIT_EXPECT_EQ_MSG(test, c.marks, 0, "direction %u", dir);

		conf.interval = 20000;
		KUNIT_EXPECT_EQ(test, ppe_shape_set(m->ppe, dir, &conf, NULL), 0);
		for (i = 0, gap = UINT_MAX; i < 5 && gap > 10000; i++) {
			ppe_model_waits(m, queue, 26);
			ppe_test_shape_count(t, w, dir, 300);
			ppe_model_waits(m, queue, -26);
			ppe_test_shape_count(t, w, dir, 50);
			ppe_model_waits(m, queue, 26);
			gap = min(gap, ppe_test_shape_second(t, w, dir, queue, &stood));
			ppe_model_waits(m, queue, -26);
		}
		KUNIT_EXPECT_LE_MSG(test, gap, 10000, "soon after, direction %u", dir);
		for (i = 0, gap = 0; i < 10 && gap < 12000; i++) {
			ppe_test_shape_count(t, w, dir, 400);
			ppe_model_waits(m, queue, 26);
			us = ppe_test_shape_second(t, w, dir, queue, &stood);
			if (stood < PPE_TEST_STOOD / 4)
				gap = max(gap, us);
			ppe_model_waits(m, queue, -26);
		}
		/* The second one is due after another interval of 20 ms. */
		KUNIT_EXPECT_GE_MSG(test, gap, 12000, "much later, direction %u", dir);
	}
	ppe_test_shape_done(t);
}

/*
 * On a line that takes seven buffers in less than a look of the shaper, one packet is
 * marked each time that CoDel says so, and no other.
 */
static void ppe_test_shape_fast(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, 100000);
	struct ppe_shape_conf conf = ppe_test_shape_conf(5, 100000000, 1);
	struct ppe_model *m = t->n->hw->m;
	const struct ppe_test_way *w;
	unsigned int dir, i, queue, us, law = 0, least;
	struct ppe_test_marked c = {};
	struct ppe_shape_stats st;
	bool ok, few;
	ktime_t from;

	/* The timer that marks is on the last core. */
	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		KUNIT_ASSERT_EQ(test, ppe_shape_set(m->ppe, dir, &conf, NULL), 0);
		w = ppe_test_shape_way(t, 0, dir);
		queue = ppe_test_shape_load(t, w);
		/* A flow that begins is told at once. */
		ppe_test_shape_count(t, w, dir, 250);
		for (i = 0, ok = false; i < 5 && !ok; i++) {
			/*
			 * 5.4 ms at 100 Mbit/s, where 5 ms are aimed at. The law's time begins
			 * with them, also if the guest stands still then.
			 */
			from = ktime_get();
			ppe_model_waits(m, queue, 265);
			c = ppe_test_shape_count(t, w, dir, 1100);
			us = ktime_us_delta(ktime_get(), from);
			ppe_model_waits(m, queue, -265);
			law = ppe_test_shape_law(us, 100000);
			least = ppe_test_shape_law(us - min(us, c.away), 100000) * 3 / 4;
			st = ppe_test_shape_stats(t, dir);
			/* Packets that pile up in a slow guest are marked as far too much. */
			few = st.peak[0] < 15000;
			if (few)
				KUNIT_EXPECT_LE_MSG(test, c.marks, law,
						    "%u us, %u of them counted, direction %u, try %u",
						    us, c.us, dir, i);
			/*
			 * The next look takes the rule away. Packets before it have the mark too,
			 * and one while it does so.
			 */
			ok = few && c.marks >= least && c.spells >= c.marks &&
			     c.spells <= 2 * c.marks;
			/* The law begins again after 16 intervals. */
			ppe_test_shape_count(t, w, dir, ok ? 50 : 1700);
		}
		KUNIT_EXPECT_TRUE_MSG(test, ok,
				      "%u of %u marks, %u of %u packets in %u looks, %u of %u us without, direction %u",
				      c.marks, law, c.packets, c.sent, c.spells, c.away, us, dir);
		if (!ok)
			ppe_test_shape_why(t, dir, queue, &c);
	}
	ppe_test_shape_done(t);
}

/*
 * A client with several flows is told as often as if each of them had a law of its own,
 * up to 16 of them.
 */
static void ppe_test_shape_told(struct kunit *test)
{
	static const u8 nums[] = { 1, 3, 20 };
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(5), 20);
	struct ppe_shape_conf conf = ppe_test_shape_conf(5, 10000000, 1);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	unsigned int dir, i, k, n, queue, marks, want, looks, late, tries = 0;
	struct ppe_model *m = t->n->hw->m;
	const struct ppe_test_way *w;
	ktime_t from, begun, first;
	unsigned long end;
	s64 us;

	ppe_test_beats_start(test);
	conf.interval = 800000;
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		KUNIT_ASSERT_EQ(test, ppe_shape_set(m->ppe, dir, &conf, NULL), 0);
		t->shaped[dir] = 5;
		t->classes[dir] = 1;
	}
	/* The timer that marks is on the last core. */
	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	for (k = 0; k < ARRAY_SIZE(nums) * PPE_SHAPE_DIRS; k++) {
		n = nums[k / PPE_SHAPE_DIRS];
		dir = k % PPE_SHAPE_DIRS;
		want = conf.interval / min(n, 16);
		while (t->num < n)
			ppe_test_flow_new(t, &a, &wan, t->num & 1, IPPROTO_UDP, PPE_TEST_ROUTE);
		ppe_test_stood();
		/*
		 * A flow is told at once if it has begun less than 200 ms ago. That is when the
		 * switch has seen 6000 bytes of it, and with 20 flows a slow guest needs long.
		 */
		end = jiffies + 30 * HZ;
		begun = 0;
		do {
			for (i = 0; i < 5 * n; i++)
				ppe_test_shape_feed(t, ppe_test_shape_way(t, i / 5, dir));
			usleep_range(3000, 4000);
			if (ppe_test_shape_stats(t, dir).bulk != n)
				begun = 0;
			else if (!begun)
				begun = ktime_get();
		} while ((!begun || ktime_ms_delta(ktime_get(), begun) < 300) &&
			 time_before(jiffies, end));
		KUNIT_ASSERT_NE_MSG(test, begun, 0, "%u flows, direction %u", n, dir);
		w = ppe_test_shape_way(t, 0, dir);
		ppe_test_shape_feed(t, w);
		queue = m->queue;

		/*
		 * The law cannot be early, whatever the guest does. It can only be late by the
		 * packets that the shaper has looked at since then.
		 */
		marks = ppe_test_shape_tells(t, dir);
		looks = ppe_test_shape_looks(m, dir);
		from = ktime_get();
		ppe_model_waits(m, queue, 26);
		first = 0;
		for (i = 0, late = 0; late < 1000; i++) {
			us = ktime_us_delta(ktime_get(), from);
			if (us > 20 * USEC_PER_SEC || ppe_test_shape_tells(t, dir) != marks)
				break;
			ppe_test_shape_feed(t, ppe_test_shape_way(t, i % n, dir));
			if (ppe_test_shape_looks(m, dir) == looks)
				continue;
			looks = ppe_test_shape_looks(m, dir);
			if (!first)
				first = ktime_get();
			late += ktime_us_delta(ktime_get(), first) > want;
		}
		ppe_model_waits(m, queue, -26);
		/* One that sends nothing for a second is no fast one any more. */
		if ((ppe_test_stood() > PPE_TEST_STOOD ||
		     ppe_test_shape_stats(t, dir).bulk != n) && ++tries < 60) {
			k--;
			continue;
		}
		KUNIT_EXPECT_GE_MSG(test, us, want, "%u flows, direction %u", n, dir);
		KUNIT_EXPECT_LE_MSG(test, late, PPE_TEST_LATE, "%u flows, direction %u, %lld us", n,
				    dir, us);
	}
	ppe_test_shape_done(t);
}

/* Two clients that both send too much, and know no marks, both lose packets. */
static void ppe_test_shape_both_at(struct kunit *test, enum ppe_test_clients where)
{
	static const u8 conns[] = { 0, 2 };
	const struct ppe_test_odd plain = { "without ECN", .len = 1000, .loss = true };
	struct ppe_test_flows *t = ppe_test_shape_ready_at(test, 1, 2000, where);
	struct ppe_shape_conf fast = ppe_test_shape_conf(5, 100000000, 1);
	unsigned int k, dir, i, queue[2], lost[2], drops, sent, waits;
	struct ppe_model *m = t->n->hw->m;
	unsigned long end, last;

	fast.interval = 2000;
	fast.target = 1000;
	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	for (k = 0; k < 2 * PPE_SHAPE_DIRS; k++) {
		dir = k % PPE_SHAPE_DIRS;
		waits = k < PPE_SHAPE_DIRS ? PPE_TEST_LONG : 5 * PPE_TEST_LONG;
		if (k >= PPE_SHAPE_DIRS)
			KUNIT_ASSERT_EQ(test, ppe_shape_set(m->ppe, dir, &fast, NULL), 0);
		for (i = 0; i < 2; i++)
			queue[i] = ppe_test_shape_load(t, ppe_test_shape_way(t, conns[i], dir));
		drops = ppe_test_shape_dropped(t, dir);
		for (i = 0; i < 2; i++)
			ppe_model_waits(m, queue[i], waits);
		memset(lost, 0, sizeof(lost));
		end = jiffies + HZ;
		/* A slow guest sends few packets in that time, and only those can be lost. */
		last = jiffies + 20 * HZ;
		for (sent = 0; time_before(jiffies, last); sent++) {
			if (!time_before(jiffies, end) && min(lost[0], lost[1]) >= 5)
				break;
			t->lost = 0;
			ppe_test_flow_send(t, ppe_test_shape_way(t, conns[sent % 2], dir), &plain,
					   false, false, "from both");
			lost[sent % 2] += t->lost;
		}
		for (i = 0; i < 2; i++) {
			ppe_model_waits(m, queue[i], -(int)waits);
			KUNIT_EXPECT_GE_MSG(test, lost[i], 5, "way %u, client %u", k, i);
			KUNIT_EXPECT_LT_MSG(test, lost[i], sent / 2, "way %u, client %u", k, i);
		}
		/* The shaper counts a packet that was late for its rule with the next look. */
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(ppe_test_shape_dropped(t, dir) - drops >=
							  lost[0] + lost[1]),
				      "way %u: %u of %u", k, ppe_test_shape_dropped(t, dir) - drops,
				      lost[0] + lost[1]);
	}
	t->lost = 0;
	ppe_test_shape_done(t);
}

static void ppe_test_shape_both(struct kunit *test)
{
	ppe_test_shape_both_at(test, PPE_TEST_WIRED);
}

static void ppe_test_shape_both_wifi(struct kunit *test)
{
	ppe_test_shape_both_at(test, PPE_TEST_WIFI);
}

static void ppe_test_shape_both_mixed(struct kunit *test)
{
	ppe_test_shape_both_at(test, PPE_TEST_MIXED);
}

/* Packets of a connection that are in one class */
struct ppe_test_party {
	u8 conn;
	u8 dscp;
};

/*
 * Who waits for too long is told in turn: clients, classes of one, and classes of
 * different ones. On the slow line a mark waits for its packet, on the fast one a packet
 * is there, and there is one mark in a look.
 */
static void ppe_test_shape_in_turn(struct ppe_test_flows *t, enum ppe_shape_dir dir,
				   const struct ppe_test_party *p, unsigned int num,
				   const char *what)
{
	/*
	 * 2 ms for each, as all get the same part of the line, where 3 ms are far too much.
	 * Where 15 ms would be, that is half of the memory, and a third for all is not.
	 */
	const struct {
		u64 rate;
		u32 target;
		int waits;
	} line[] = {
		{ 100000000, 1000, 98 },
		{ 200000000, 5000, t->n->hw->soc->buffers / 3 },
	};
	struct ppe_shape_conf fast = ppe_test_shape_conf(5, 0, t->classes[dir]);
	unsigned int k, i, queue[4], marked[4], marks, looks, sent, got;
	struct rnd_state rnd;
	struct ppe_test_odd ect = { "of many", .len = 1400, .ce = true };
	struct ppe_model *m = t->n->hw->m;
	struct kunit *test = t->n->test;
	const struct ppe_test_way *w;
	unsigned long end;

	prandom_seed_state(&rnd, 1);
	fast.interval = 2000;
	for (k = 0; k < ARRAY_SIZE(line); k++) {
		fast.rate = line[k].rate;
		fast.target = line[k].target;
		KUNIT_ASSERT_EQ(test, ppe_shape_set(m->ppe, dir, &fast, NULL), 0);
		for (i = 0; i < num; i++) {
			/* More than the hundredth of the line that a sparse flow may take */
			w = ppe_test_shape_way(t, p[i].conn, dir);
			ect.tos = p[i].dscp << 2 | INET_ECN_ECT_0;
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(({
				ppe_test_flow_send(t, w, &ect, false, false, what);
				m->queue % PPE_TEST_SET >= PPE_TEST_SPARSE;
			})));
			queue[i] = m->queue;
		}
		/* A flow that begins is told at once. */
		for (end = jiffies + HZ / 4, i = 0; time_before(jiffies, end); i++) {
			ect.tos = p[i % num].dscp << 2 | INET_ECN_ECT_0;
			ppe_test_flow_send(t, ppe_test_shape_way(t, p[i % num].conn, dir), &ect,
					   false, false, what);
		}
		for (i = 0; i < num; i++)
			ppe_model_waits(m, queue[i], line[k].waits / num);
		looks = ppe_test_shape_looks(m, dir);
		marks = ppe_test_shape_tells(t, dir);
		memset(marked, 0, sizeof(marked));
		for (end = jiffies + HZ, sent = 0; time_before(jiffies, end); sent++) {
			/* In turn they would keep step with the driver, which looks at them so. */
			i = prandom_u32_state(&rnd) % num;
			w = ppe_test_shape_way(t, p[i].conn, dir);
			ect.tos = p[i].dscp << 2 | INET_ECN_ECT_0;
			t->unmarked = 0;
			ppe_test_flow_send(t, w, &ect, false, false, what);
			marked[i] += !t->unmarked;
		}
		marks = ppe_test_shape_tells(t, dir) - marks;
		looks = ppe_test_shape_looks(m, dir) - looks;
		/* Some of the marks found no packet. */
		for (i = 0, got = 0; i < num; i++)
			got += marked[i];
		for (i = 0; i < num; i++) {
			ppe_model_waits(m, queue[i], -(line[k].waits / (int)num));
			KUNIT_EXPECT_GE_MSG(test, marked[i], got / num / 2,
					    "%s, line %u, direction %u: %u of %u", what, k, dir,
					    i, sent);
		}
		/*
		 * They are 2 ms apart at first and then nearer, if there are packets. There is
		 * none while the guest stands still, and no look either.
		 */
		KUNIT_EXPECT_GE_MSG(test, marks, min3(sent / 20, looks / 10, 400U),
				    "%s, line %u, direction %u of %u, %u looks", what, k, dir,
				    sent, looks);
		/* A look can leave a mark for each of them, or make one. */
		KUNIT_EXPECT_LE_MSG(test, marks, (k && num == 2 ? 1 : num) * (looks + 1),
				    "%s, line %u, direction %u", what, k, dir);
	}
	t->unmarked = 0;
}

static void ppe_test_shape_next(struct kunit *test)
{
	static const struct ppe_test_party clients[] = { { 0 }, { 2 } };
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, 2000);
	unsigned int dir;

	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
		ppe_test_shape_in_turn(t, dir, clients, ARRAY_SIZE(clients), "two clients");
	ppe_test_shape_done(t);
}

/* The best effort and video, which have the same part of the line */
static void ppe_test_shape_next3_at(struct kunit *test, enum ppe_test_clients where)
{
	static const struct ppe_test_party one[] = { { 0, 0 }, { 0, 34 } };
	static const struct ppe_test_party two[] = { { 0, 34 }, { 2, 0 } };
	static const struct ppe_test_party all[] = { { 0, 0 }, { 2, 34 }, { 0, 34 }, { 2, 0 } };
	struct ppe_test_flows *t = ppe_test_shape_ready_at(test, 3, 2000, where);
	unsigned int dir;

	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		ppe_test_shape_in_turn(t, dir, one, ARRAY_SIZE(one), "two classes");
		ppe_test_shape_in_turn(t, dir, two, ARRAY_SIZE(two),
				       "two clients with a class each");
		ppe_test_shape_in_turn(t, dir, all, ARRAY_SIZE(all),
				       "two clients with two classes");
	}
	ppe_test_shape_done(t);
}

static void ppe_test_shape_next3(struct kunit *test)
{
	ppe_test_shape_next3_at(test, PPE_TEST_WIRED);
}

static void ppe_test_shape_next3_wifi(struct kunit *test)
{
	ppe_test_shape_next3_at(test, PPE_TEST_WIFI);
}

/* Without classes the DSCP of a packet makes no difference for its marks. */
static void ppe_test_shape_any(struct kunit *test)
{
	static const u8 dscps[] = { 0, 8, 34, 46 };
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, 100000);
	struct ppe_model *m = t->n->hw->m;
	const struct ppe_test_way *w;
	unsigned int dir, i, k, queue, tries;
	struct ppe_test_marked c;

	/* The timer that marks is on the last core. */
	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		w = ppe_test_shape_way(t, 0, dir);
		queue = ppe_test_shape_load(t, w);
		/* A flow that begins is told at once. */
		ppe_test_shape_count(t, w, dir, 250);
		for (i = 0; i < ARRAY_SIZE(dscps); i++) {
			/* 5.3 ms, where 5 ms are aimed at. The guest may be late once. */
			for (k = 0, tries = 0; k < 3 && tries < 20; tries++) {
				ppe_model_waits(m, queue, 26);
				c = ppe_test_shape_count_dscp(t, w, dir, 600, dscps[i]);
				ppe_model_waits(m, queue, -26);
				if (c.stood <= PPE_TEST_STOOD && c.packets <= c.sent / 4)
					break;
				/* For 16 times 100 ms the law goes on from where it was. */
				ppe_test_shape_count(t, w, dir, 1700);
				k += c.stood <= PPE_TEST_STOOD;
			}
			ppe_test_shape_count(t, w, dir, 50);
			KUNIT_EXPECT_GT_MSG(test, c.packets, 0, "DSCP %u, direction %u",
					    dscps[i], dir);
			KUNIT_EXPECT_LE_MSG(test, c.still, c.stood + PPE_TEST_STOOD,
					    "DSCP %u, direction %u", dscps[i], dir);
			if (!c.packets || c.still > c.stood + PPE_TEST_STOOD)
				ppe_test_shape_why(t, dir, queue, &c);
			KUNIT_EXPECT_LE_MSG(test, c.packets, c.sent / 4, "DSCP %u, direction %u",
					    dscps[i], dir);
		}
	}
	ppe_test_shape_done(t);
}

/* A class that waits is told by its own packets. */
static void ppe_test_shape_any3(struct kunit *test)
{
	/* Best effort, bulk and video */
	static const u8 dscps[] = { 0, 8, 34 };
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 3, 20000);
	struct ppe_model *m = t->n->hw->m;
	unsigned int dir, i, k, queue, tries;
	const struct ppe_test_way *w;
	struct ppe_test_marked c;

	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		w = ppe_test_shape_way(t, 0, dir);
		ppe_test_shape_load(t, w);
		/* A flow that begins is told at once, in each class. */
		for (i = 0; i < ARRAY_SIZE(dscps); i++)
			ppe_test_shape_count_dscp(t, w, dir, 250, dscps[i]);
		for (i = 0; i < ARRAY_SIZE(dscps); i++) {
			ppe_test_shape_count_dscp(t, w, dir, 50, dscps[i]);
			queue = m->queue;
			/* 8.2 ms, where 5 ms are aimed at and 15 ms are far too much */
			ppe_model_waits(m, queue, 40);
			for (k = 0; k < ARRAY_SIZE(dscps); k++) {
				for (tries = 0; tries < 20; tries++) {
					c = ppe_test_shape_count_dscp(t, w, dir, 400, dscps[k]);
					if (c.stood <= PPE_TEST_STOOD)
						break;
				}
				KUNIT_EXPECT_LE_MSG(test, c.still, c.stood + PPE_TEST_STOOD,
						    "DSCP %u for %u, direction %u",
						    dscps[k], dscps[i], dir);
				if (k == i)
					KUNIT_EXPECT_GT_MSG(test, c.packets, 0,
							    "DSCP %u, direction %u", dscps[i], dir);
				else
					KUNIT_EXPECT_EQ_MSG(test, c.packets, 0,
							    "DSCP %u for %u, direction %u",
							    dscps[k], dscps[i], dir);
				if (k == i ? !c.packets : c.packets)
					ppe_test_shape_why(t, dir, queue, &c);
			}
			ppe_model_waits(m, queue, -40);
		}
	}
	ppe_test_shape_done(t);
}

/* A frame from Wi-Fi as the driver has it in hand, against one that is to be marked */
static enum ppe_verdict ppe_test_air_verdict(struct ppe_test_flows *t, const struct ppe_test_way *w,
					     const u8 *from, const u8 *to, u16 type, u8 tos,
					     unsigned int len)
{
	u8 data[64] = {};
	struct ethhdr *eth = (struct ethhdr *)data;

	ether_addr_copy(eth->h_source, from ?: w->in.from);
	ether_addr_copy(eth->h_dest, to ?: w->in.to);
	eth->h_proto = htons(type);
	if (type == ETH_P_IPV6)
		ip6_flow_hdr((struct ipv6hdr *)(eth + 1), tos, 0);
	else
		*(struct iphdr *)(eth + 1) = (struct iphdr) { .version = 4, .ihl = 5, .tos = tos };

	return ppe_shape_air(t->n->hw->ppe, data, ETH_HLEN + len);
}

/*
 * What comes from Wi-Fi the classifier has no port for. The driver marks and drops it, by the
 * same rules: a long packet of the client, for its router, and of the class that waits.
 */
static void ppe_test_shape_air(struct kunit *test)
{
	static const u8 mac[ETH_ALEN] = { 0x02, 0, 0, 0, 0x77, 0x01 };
	const u8 video = 34 << 2;
	const struct {
		const char *what;
		const u8 *from;
		const u8 *to;
		u16 type;
		u8 tos;
		u16 len;
		enum ppe_verdict want;
	} row[] = {
		{ "IPv4", .type = ETH_P_IP, .tos = INET_ECN_ECT_0, .want = PPE_VERDICT_MARK },
		{ "IPv6", .type = ETH_P_IPV6, .tos = INET_ECN_ECT_1, .want = PPE_VERDICT_MARK },
		{ "a mark already", .type = ETH_P_IP, .tos = INET_ECN_CE,
		  .want = PPE_VERDICT_MARK },
		{ "a long one", .type = ETH_P_IP, .tos = INET_ECN_ECT_0, .len = 1000,
		  .want = PPE_VERDICT_MARK },
		{ "a short one", .type = ETH_P_IP, .tos = INET_ECN_ECT_0, .len = 999 },
		{ "another protocol", .type = ETH_P_PPP_SES, .tos = INET_ECN_ECT_0 },
		{ "another client", mac, .type = ETH_P_IP, .tos = INET_ECN_ECT_0 },
		{ "another router", NULL, mac, .type = ETH_P_IPV6, .tos = INET_ECN_ECT_0 },
		{ "another class", .type = ETH_P_IP, .tos = video | INET_ECN_ECT_0 },
	};
	struct ppe_test_flows *t = ppe_test_shape_ready_at(test, 3, 2000, PPE_TEST_WIFI);
	const struct ppe_test_way *w = ppe_test_shape_way(t, 0, PPE_SHAPE_UP);
	struct ppe_model *m = t->n->hw->m;
	unsigned int i, queue, marks, drops, dropped = 0;
	enum ppe_verdict is;
	unsigned long end;

	/* The timer is on the last core. */
	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	queue = ppe_test_shape_load(t, w);
	marks = ppe_test_shape_tells(t, PPE_SHAPE_UP);
	drops = ppe_test_shape_stats(t, PPE_SHAPE_UP).sum.drops[0];
	ppe_model_waits(m, queue, PPE_TEST_LONG);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(({
		ppe_test_shape_feed(t, w);
		ppe_test_shape_tells(t, PPE_SHAPE_UP) > marks + 1;
	})));
	for (i = 0; i < ARRAY_SIZE(row); i++)
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_air_verdict(t, w, row[i].from, row[i].to,
							       row[i].type, row[i].tos,
							       row[i].len ?: 1400),
				    row[i].want, "%s", row[i].what);

	/* Without ECN one is dropped now and then, and none of others in the meantime. */
	for (end = jiffies + 10 * HZ; dropped < 5 && time_before(jiffies, end); ) {
		ppe_test_shape_feed(t, w);
		is = ppe_test_air_verdict(t, w, mac, NULL, ETH_P_IP, 0, 1400);
		KUNIT_EXPECT_EQ(test, is, PPE_VERDICT_PASS);
		is = ppe_test_air_verdict(t, w, NULL, mac, ETH_P_IP, 0, 1400);
		KUNIT_EXPECT_EQ(test, is, PPE_VERDICT_PASS);
		is = ppe_test_air_verdict(t, w, NULL, NULL, ETH_P_IPV6, video, 1400);
		KUNIT_EXPECT_EQ(test, is, PPE_VERDICT_PASS);
		is = ppe_test_air_verdict(t, w, NULL, NULL, ETH_P_IPV6, 0, 1400);
		KUNIT_EXPECT_NE(test, is, PPE_VERDICT_MARK);
		dropped += is == PPE_VERDICT_DROP;
	}
	KUNIT_EXPECT_EQ(test, dropped, 5);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_shape_stats(t, PPE_SHAPE_UP).sum.drops[0] ==
					      drops + dropped));
	ppe_model_waits(m, queue, -PPE_TEST_LONG);
	ppe_test_shape_done(t);
}

/* Another core that asks about the same frame at the same time */
struct ppe_test_air_two {
	struct ppe_test_flows *t;
	const struct ppe_test_way *w;
	atomic_t round;
	atomic_t ready;
	atomic_t go;
	atomic_t done;
	enum ppe_verdict is;
};

/* It is that of the shaper's timer, which can ask for no other drop in the meantime. */
static int ppe_test_air_other(void *data)
{
	struct ppe_test_air_two *two = data;
	int round = 0;

	while (!kthread_should_stop()) {
		if (atomic_read_acquire(&two->round) == round) {
			cpu_relax();
			cond_resched();
			continue;
		}
		round++;
		local_bh_disable();
		atomic_set_release(&two->ready, round);
		while (atomic_read_acquire(&two->go) != round)
			cpu_relax();
		two->is = ppe_test_air_verdict(two->t, two->w, NULL, NULL, ETH_P_IP, 0, 1400);
		local_bh_enable();
		atomic_set_release(&two->done, round);
	}

	return 0;
}

/*
 * The frames of a client from Wi-Fi are on two rings, with a core each. When it is told by a
 * drop, that is one frame, whoever asks first, and each one is counted.
 */
static void ppe_test_shape_air_two(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_shape_ready_at(test, 1, 2000, PPE_TEST_WIFI);
	struct ppe_test_air_two two = { .t = t, .w = ppe_test_shape_way(t, 0, PPE_SHAPE_UP) };
	unsigned int queue, drops, dropped = 0, both = 0;
	struct ppe_model *m = t->n->hw->m;
	struct task_struct *other;
	enum ppe_verdict is;
	unsigned long end;
	int round = 0;

	if (num_online_cpus() < 2)
		kunit_skip(test, "one core");
	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	queue = ppe_test_shape_load(t, two.w);
	drops = ppe_test_shape_stats(t, PPE_SHAPE_UP).sum.drops[0];
	other = kthread_run_on_cpu(ppe_test_air_other, &two, cpumask_last(cpu_online_mask),
				   "ppe-test-air");
	KUNIT_ASSERT_FALSE(test, IS_ERR(other));
	ppe_model_waits(m, queue, PPE_TEST_LONG);
	for (end = jiffies + 20 * HZ; dropped < 1000 && time_before(jiffies, end); ) {
		ppe_test_shape_feed(t, two.w);
		atomic_set_release(&two.round, ++round);
		while (atomic_read_acquire(&two.ready) != round)
			cpu_relax();
		atomic_set_release(&two.go, round);
		is = ppe_test_air_verdict(t, two.w, NULL, NULL, ETH_P_IP, 0, 1400);
		while (atomic_read_acquire(&two.done) != round)
			cpu_relax();
		dropped += (is == PPE_VERDICT_DROP) + (two.is == PPE_VERDICT_DROP);
		both += is == PPE_VERDICT_DROP && two.is == PPE_VERDICT_DROP;
	}
	ppe_model_waits(m, queue, -PPE_TEST_LONG);
	kthread_stop(other);
	kunit_info(test, "%u drops in %d rounds, two at once in %u\n", dropped, round, both);
	KUNIT_EXPECT_GE(test, dropped, 100);
	KUNIT_EXPECT_EQ(test, both, 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_shape_stats(t, PPE_SHAPE_UP).sum.drops[0] ==
					      drops + dropped));
	ppe_test_shape_done(t);
}

/*
 * There are rules to mark for four clients on the way down and for two on the way up.
 * If more have to be told, each has its turn.
 */
static void ppe_test_shape_many(struct kunit *test)
{
	enum { CLIENTS = 6 };
	const struct ppe_test_odd ect = {
		"with ECN", .len = 1400, .tos = INET_ECN_ECT_0, .ce = true,
	};
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, PPE_TEST_NEVER);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	unsigned int dir, i, sent, queue[CLIENTS], marked[CLIENTS];
	struct ppe_model *m = t->n->hw->m;
	const struct ppe_test_way *w;
	unsigned long end;

	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	ppe_test_flows_empty(t);
	for (i = 0; i < CLIENTS; i++) {
		a.peer[4] = 0x60 + i;
		ppe_test_flow_new(t, &a, &wan, i & 1, IPPROTO_UDP, PPE_TEST_ROUTE);
	}
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		for (i = 0; i < CLIENTS; i++)
			queue[i] = ppe_test_shape_load(t, ppe_test_shape_way(t, i, dir));
		memset(marked, 0, sizeof(marked));
		for (i = 0; i < CLIENTS; i++)
			ppe_model_waits(m, queue[i], PPE_TEST_LONG);
		end = jiffies + HZ;
		for (sent = 0; time_before(jiffies, end); sent++)
			for (i = 0; i < CLIENTS; i++) {
				t->unmarked = 0;
				w = ppe_test_shape_way(t, i, dir);
				ppe_test_flow_send(t, w, &ect, false, false, "too many");
				marked[i] += !t->unmarked;
			}
		for (i = 0; i < CLIENTS; i++) {
			KUNIT_EXPECT_GE_MSG(test, marked[i], sent / 12, "client %u of %u, %u",
					    i, dir, sent);
			KUNIT_EXPECT_LT_MSG(test, marked[i], sent, "client %u of %u", i, dir);
		}

		/* One goes in the middle of it, and nothing of it stays. */
		for (i = 0; i < CLIENTS; i++) {
			ppe_test_shape_feed(t, ppe_test_shape_way(t, i, dir));
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[i],
								dir == PPE_SHAPE_DOWN), 0);
			ppe_test_flow_held(t, "one less");
			ppe_model_waits(m, queue[i], -PPE_TEST_LONG);
		}
	}
	t->unmarked = 0;
	ppe_test_shape_done(t);
}

/*
 * How long a packet waits. The buffers are those in the queues of two clients. Of the
 * line, each client in best effort and in video has the same part, a sparse class a
 * quarter and bulk a sixteenth, but these two have it all if nobody else waits.
 */
static void ppe_test_shape_delays(struct ppe_test_flows *t, enum ppe_shape_dir dir,
				  unsigned int first, unsigned int other,
				  unsigned int classes)
{
	static const struct {
		u8 a[PPE_TEST_SET];
		u8 b[PPE_TEST_SET];
		u16 want[4];		/* buffers that go before the last one of a class */
	} rows[] = {
		/* One class of 6 lanes, and then three classes of 2 */
		{ { [2] = 40, [3] = 20 }, {}, { 60 } },
		{ { [2] = 60 }, { [7] = 30 }, { 120 } },
		{ { [0] = 10, [1] = 10, [2] = 40 }, {}, { 60 } },
		{ { [2] = 60 }, { [3] = 7 }, { 60 } },
		{ { [2] = 40, [3] = 20 }, {}, { 60 } },
		{ { [2] = 60 }, { [3] = 30 }, { 120 } },
		{ { [2] = 60, [4] = 50, [5] = 50 }, { [6] = 30 }, { 120, 1600, 60 } },
		{ { [1] = 20, [2] = 60 }, {}, { 60, 0, 0, 80 } },
		{ { [1] = 20 }, {}, { 0, 0, 0, 20 } },
		{ { [4] = 50 }, {}, { 0, 50 } },
		{ { [4] = 50 }, { [5] = 30 }, { 0, 100 } },
		{ { [0] = 20 }, {}, { 20 } },
	};
	struct ppe_model *m = t->n->hw->m;
	struct kunit *test = t->n->test;
	unsigned int i, q, c, all, want;
	struct ppe_shape_stats st;
	bool near;

	for (i = classes > 1 ? 4 : 0; i < (classes > 1 ? ARRAY_SIZE(rows) : 4); i++) {
		for (q = 0, all = 0; q < PPE_TEST_SET; q++) {
			ppe_model_waits(m, first + q, rows[i].a[q]);
			ppe_model_waits(m, other + q, rows[i].b[q]);
			all += rows[i].a[q] + rows[i].b[q];
		}
		for (c = 0; c < 4; c++) {
			/* 256 bytes each, at 10 Mbit/s */
			want = rows[i].want[c] * 2048 / 10;
			/* An average over 256 looks at the queues */
			near = ppe_test_wait(({
				st = ppe_test_shape_stats(t, dir);
				abs_diff(st.delay[c], want) <= want / 20 + 200;
			}));
			KUNIT_EXPECT_TRUE_MSG(test, near, "row %u, class %u: %u us, not %u", i, c,
					      st.delay[c], want);
			KUNIT_EXPECT_GE_MSG(test, st.peak[c] + 1, want * 99 / 100,
					    "row %u, class %u", i, c);
		}
		KUNIT_EXPECT_EQ(test, st.waiting, all * 256);
		for (q = 0; q < PPE_TEST_SET; q++) {
			ppe_model_waits(m, first + q, -rows[i].a[q]);
			ppe_model_waits(m, other + q, -rows[i].b[q]);
		}
	}
	KUNIT_EXPECT_EQ(test, ppe_test_shape_stats(t, dir).waiting, 0);
}

/*
 * The queues of a class that wait share its weight, so that a client gets the same
 * with one flow and with many.
 */
static void ppe_test_turns(struct kunit *test, unsigned int classes)
{
	struct ppe_test_flows *t = ppe_test_shape_ready(test, classes, PPE_TEST_NEVER);
	unsigned int dir, first, other, class, i, n, q, last, spread = classes > 1 ? 2 : 6;
	/* It can be divided by the number of queues. */
	const unsigned int turn = 60;
	struct ppe_model *m = t->n->hw->m;
	bool done;

	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		first = round_down(ppe_test_shape_load(t, ppe_test_shape_way(t, 0, dir)),
				   PPE_TEST_SET);
		for (class = 0; class < classes; class++) {
			q = first + PPE_TEST_SPARSE + class * spread;
			last = q + spread - 1;
			/* One packet of full size is nothing that waits. */
			for (i = 0; i < spread; i++)
				ppe_model_waits(m, q + i, 7);
			for (n = 0; n <= spread; n++) {
				unsigned int want = turn / max(n, 1);

				if (n)
					ppe_model_waits(m, q + n - 1, 3);
				/* The last one is written last. */
				done = ppe_test_wait(ppe_test_weight(t, last) == want);
				KUNIT_EXPECT_TRUE_MSG(test, done,
						      "class %u of %u, %u queues: weight %u",
						      class, classes, n,
						      ppe_test_weight(t, last));
				for (i = 0; i < spread; i++)
					KUNIT_EXPECT_EQ(test, ppe_test_weight(t, q + i), want);
			}
			for (i = 0; i < spread; i++)
				ppe_model_waits(m, q + i, -10);
			/*
			 * It looks at the weights as long as anything waits, and leaves one
			 * that is wrong by an eighth of it.
			 */
			ppe_model_waits(m, first, 10);
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_weight(t, last) * 9 / 8 >=
							      turn));
			ppe_model_waits(m, first, -10);

			/*
			 * Two queues in turns are one that waits, on average. The driver forgets
			 * that if it has seen only one of them for 100 ms, as in a guest that
			 * stood still, and needs 100 ms more.
			 */
			for (i = 0; i < 300 ||
			     (i < 3000 && ppe_test_weight(t, last) < turn * 3 / 4); i++) {
				ppe_model_waits(m, q + i % 2, 10);
				usleep_range(1000, 1100);
				ppe_model_waits(m, q + i % 2, -10);
			}
			KUNIT_EXPECT_GE_MSG(test, ppe_test_weight(t, last), turn * 3 / 4,
					    "class %u of %u", class, classes);
			ppe_model_waits(m, first, 10);
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_weight(t, last) * 9 / 8 >=
							      turn));
			ppe_model_waits(m, first, -10);
		}

		other = round_down(ppe_test_shape_load(t, ppe_test_shape_way(t, 2, dir)),
				   PPE_TEST_SET);
		KUNIT_ASSERT_NE(test, first, other);
		ppe_test_shape_delays(t, dir, first, other, classes);
	}
	ppe_test_shape_done(t);
}

static void ppe_test_shape_turns(struct kunit *test)
{
	ppe_test_turns(test, 1);
}

static void ppe_test_shape_turns3(struct kunit *test)
{
	ppe_test_turns(test, 3);
}

/* Who sends */
enum ppe_test_who {
	PPE_TEST_LOADED,		/* a flow that is not sparse */
	PPE_TEST_SPARSELY,		/* one that is */
	PPE_TEST_ROUTER,		/* the host */
};

/* One packet of a size with every DSCP: the class that has it, and that counts it */
static void ppe_test_shape_dscps(struct ppe_test_flows *t, enum ppe_shape_dir dir,
				 unsigned int conn, enum ppe_test_who who)
{
	const struct ppe_test_way *w = ppe_test_shape_way(t, conn, dir);
	struct ppe_test_odd odd = { "with a DSCP", .len = 60 };
	unsigned int dscp, tin, q, j, classes = t->classes[dir];
	struct ppe_model *m = t->n->hw->m;
	struct kunit *test = t->n->test;
	struct ppe_shape_stats was, st;
	char what[48];

	for (dscp = 0; dscp < 64; dscp++) {
		snprintf(what, sizeof(what), "%s, direction %u, sender %u, DSCP %u",
			 ppe_test_sorts[classes == 1 ? 0 : 2 - t->ds3[dir]], dir, who, dscp);
		odd.tos = dscp << 2;
		was = ppe_test_shape_stats(t, dir);
		if (who == PPE_TEST_ROUTER) {
			ppe_test_flow_by_host(t, w, &odd, 0);
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(ppe_test_flow_sent(t)), "%s",
					      what);
		} else {
			ppe_test_flow_send(t, w, &odd, false, false, "a DSCP");
		}
		tin = who == PPE_TEST_SPARSELY ? 0 : ppe_test_shape_class(t, dir, dscp);
		q = m->queue % PPE_TEST_SET;
		if (who == PPE_TEST_SPARSELY)
			KUNIT_EXPECT_LT_MSG(test, q, classes > 1 ? 1 : 2, "%s", what);
		else if (tin == 3)
			KUNIT_EXPECT_EQ_MSG(test, q, 1, "%s", what);
		else
			KUNIT_EXPECT_EQ_MSG(test, (q - PPE_TEST_SPARSE) / (classes > 1 ? 2 : 6),
					    tin, "%s", what);
		st = ppe_test_shape_stats(t, dir);
		for (j = 0; j < 4; j++) {
			KUNIT_EXPECT_EQ_MSG(test, st.sum.packets[j] - was.sum.packets[j], j == tin,
					    "%s, class %u", what, j);
			/* The two tags of the loop do not count. */
			KUNIT_EXPECT_EQ_MSG(test, st.sum.bytes[j] - was.sum.bytes[j],
					    j == tin ? ETH_HLEN + 60 : 0, "%s, class %u", what, j);
		}
	}
}

/* The tins of cake, by DSCP, what is counted for them, and that a change goes on counting */
static void ppe_test_shape_classes(struct kunit *test)
{
	static const enum ppe_test_sort sorts[] = {
		PPE_TEST_DS4, PPE_TEST_ALIKE, PPE_TEST_DS3, PPE_TEST_DS4, PPE_TEST_DS3,
		PPE_TEST_ALIKE,
	};
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 3, PPE_TEST_NEVER);
	struct ppe_model *m = t->n->hw->m;
	struct ppe_shape_stats st;
	struct ppe_shape_sum was;
	unsigned int dir, i, k;

	for (k = 0; k < ARRAY_SIZE(sorts); k++)
		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
			was = ppe_test_shape_stats(t, dir).sum;
			KUNIT_EXPECT_EQ(test, !!was.packets[2], k > 0);
			KUNIT_ASSERT_EQ(test, ppe_test_shape_sort(t, dir, PPE_TEST_NEVER, sorts[k]),
					0);
			st = ppe_test_shape_stats(t, dir);
			KUNIT_EXPECT_MEMEQ(test, &st.sum, &was,
					   offsetofend(struct ppe_shape_sum, full));
			ppe_test_shape_dscps(t, dir, 2, PPE_TEST_SPARSELY);
			for (i = 0; i < 2; i++) {
				ppe_test_shape_load(t, ppe_test_shape_way(t, i, dir));
				ppe_test_shape_dscps(t, dir, i, PPE_TEST_LOADED);
				if (dir == PPE_SHAPE_UP)
					ppe_test_shape_dscps(t, dir, i, PPE_TEST_ROUTER);
			}
		}

	/* What finds its queue full is counted as well, also after another start. */
	ppe_test_shape_load(t, ppe_test_shape_way(t, 0, PPE_SHAPE_UP));
	st = ppe_test_shape_stats(t, PPE_SHAPE_UP);
	KUNIT_EXPECT_EQ(test, st.sum.full, 0);
	KUNIT_EXPECT_GE(test, st.bulk, 1);
	/* The last queue is one of the way up. */
	*ppe_model_entry(m, PPE_TBL_UNI_DROP_CNT, m->queue * 6 + 1) = 3;
	KUNIT_EXPECT_EQ(test, ppe_test_shape_stats(t, PPE_SHAPE_UP).sum.full, 3);
	KUNIT_EXPECT_EQ(test, ppe_test_shape_stats(t, PPE_SHAPE_DOWN).sum.full, 0);
	KUNIT_ASSERT_EQ(test, ppe_test_shape_sort(t, PPE_SHAPE_UP, PPE_TEST_NEVER, PPE_TEST_DS4),
			0);
	KUNIT_EXPECT_EQ(test, ppe_test_shape_stats(t, PPE_SHAPE_UP).sum.full, 3);

	/* What it has counted can still be asked for when it is off. */
	was = ppe_test_shape_stats(t, PPE_SHAPE_UP).sum;
	ppe_test_shape_done(t);
	st = ppe_test_shape_stats(t, PPE_SHAPE_UP);
	KUNIT_EXPECT_MEMEQ(test, &st.sum, &was, sizeof(st.sum));
	memset(&st.sum, 0, sizeof(st.sum));
	KUNIT_EXPECT_NULL(test, memchr_inv(&st, 0, sizeof(st)));
}

/*
 * Some classes of each direction wait for too long, @wait by bit. Their packets alone tell
 * the sender, those of every DSCP that they have, by a mark and now and then by a drop.
 */
static void ppe_test_shape_only(struct ppe_test_flows *t, const u8 wait[PPE_SHAPE_DIRS],
				const char *what)
{
	static const u8 dscps[] = { 0, 8, 34, 46 };
	struct ppe_test_odd ect = { "with ECN", .len = 1400, .ce = true };
	struct ppe_test_odd plain = { "without ECN", .len = 1400, .loss = true };
	unsigned int lost[PPE_SHAPE_DIRS][4] = {};
	u16 marked[PPE_SHAPE_DIRS][64] = {};
	unsigned int dir, c, dscp, sent, none, queue[PPE_SHAPE_DIRS][4], sum, all, looks;
	struct ppe_shape_stats was[PPE_SHAPE_DIRS], st;
	const struct ppe_test_way *w[PPE_SHAPE_DIRS];
	struct ppe_model *m = t->n->hw->m;
	struct kunit *test = t->n->test;
	unsigned long end;

	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		w[dir] = ppe_test_shape_way(t, 0, dir);
		ppe_test_shape_load(t, w[dir]);
		was[dir] = ppe_test_shape_stats(t, dir);
	}
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
		for (c = 0; c < 4; c++) {
			if (!(wait[dir] & BIT(c)))
				continue;
			ect.tos = dscps[c] << 2 | INET_ECN_ECT_0;
			ppe_test_flow_send(t, w[dir], &ect, false, false, "at first");
			queue[dir][c] = m->queue;
			ppe_model_waits(m, m->queue, PPE_TEST_LONG);
		}

	end = jiffies + 15 * HZ;
	/* A slow guest sends few packets in that time, and each DSCP needs some. */
	for (sent = 0, none = 1; none && (sent < 64 * 64 || time_before(jiffies, end)); sent++) {
		dscp = sent % 64;
		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
			c = ppe_test_shape_class(t, dir, dscp);
			ect.tos = dscp << 2 | INET_ECN_ECT_0;
			t->unmarked = 0;
			ppe_test_flow_send(t, w[dir], &ect, false, false, what);
			marked[dir][dscp] += !t->unmarked;
			plain.tos = dscp << 2;
			t->lost = 0;
			ppe_test_flow_send(t, w[dir], &plain, false, false, what);
			lost[dir][c] += t->lost;
		}
		if (dscp != 63 || sent < 1000)
			continue;
		for (dir = 0, none = 0; dir < PPE_SHAPE_DIRS; dir++)
			for (dscp = 0; dscp < 64; dscp++) {
				c = ppe_test_shape_class(t, dir, dscp);
				if (wait[dir] & BIT(c))
					none += !marked[dir][dscp] || !lost[dir][c];
			}
	}
	t->unmarked = 0;

	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		for (c = 0; c < 4; c++)
			if (wait[dir] & BIT(c))
				ppe_model_waits(m, queue[dir][c], -PPE_TEST_LONG);
		/* The shaper has seen it when others begin to send. */
		looks = ppe_test_shape_looks(m, dir);
		KUNIT_EXPECT_TRUE(test,
				  ppe_test_wait(ppe_test_shape_looks(m, dir) - looks > 2));
		st = ppe_test_shape_stats(t, dir);
		for (c = 0; c < 4; c++) {
			bool told = wait[dir] & BIT(c);

			for (dscp = 0, sum = 0, all = 0; dscp < 64; dscp++) {
				if (ppe_test_shape_class(t, dir, dscp) != c)
					continue;
				all += sent / 64;
				sum += marked[dir][dscp];
				if (told)
					KUNIT_EXPECT_GT_MSG(test, marked[dir][dscp], 0,
							    "%s, direction %u, waits %x: DSCP %u in %u",
							    what, dir, wait[dir], dscp, sent);
			}
			KUNIT_EXPECT_EQ_MSG(test, !!lost[dir][c], told,
					    "%s, direction %u, waits %x: %u of class %u lost",
					    what, dir, wait[dir], lost[dir][c], c);
			KUNIT_EXPECT_EQ_MSG(test, st.sum.drops[c] != was[dir].sum.drops[c], told,
					    "%s, direction %u, waits %x: class %u", what, dir,
					    wait[dir], c);
			if (told) {
				/* Another class that waits has its turns. */
				KUNIT_EXPECT_GE_MSG(test, sum, all / 8,
						    "%s, direction %u, waits %x: class %u of %u",
						    what, dir, wait[dir], c, all);
				KUNIT_EXPECT_GT_MSG(test, st.sum.told[c], was[dir].sum.told[c],
						    "%s, direction %u, waits %x: class %u",
						    what, dir, wait[dir], c);
				continue;
			}
			/* One can come while the rules change from class to class. */
			KUNIT_EXPECT_LE_MSG(test, sum, sent / 200,
					    "%s, direction %u, waits %x: class %u of %u", what,
					    dir, wait[dir], c, sent);
			KUNIT_EXPECT_LE_MSG(test, st.sum.told[c] - was[dir].sum.told[c],
					    sent / 200,
					    "%s, direction %u, waits %x: class %u of %u", what,
					    dir, wait[dir], c, sent);
		}
	}
}

/* The classes that a direction has, and its @i-th one, by bit */
static u8 ppe_test_shape_nth(const struct ppe_test_flows *t, enum ppe_shape_dir dir,
			     unsigned int i)
{
	static const u8 ds3[] = { BIT(0), BIT(1), BIT(3) };

	if (t->classes[dir] == 1)
		return BIT(0);

	/* Voice is the last one also where there is no video. */
	return t->ds3[dir] ? ds3[i % 3] : BIT(i % 4);
}

/* One class after the other waits, and then each with the next one. */
static void ppe_test_shape_kept_at(struct kunit *test, enum ppe_test_sort sort,
				   enum ppe_test_clients where)
{
	struct ppe_test_flows *t = ppe_test_shape_ready_at(test, 3, 2000, where);
	unsigned int dir, i, num = sort == PPE_TEST_DS3 ? 3 : 4;

	/* The timer waits for the packet, on the last core. */
	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
		KUNIT_ASSERT_EQ(test, ppe_test_shape_sort(t, dir, 2000, sort), 0);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
		for (i = 0; i < 2 * num; i++) {
			u8 wait[PPE_SHAPE_DIRS] = {};

			wait[dir] = ppe_test_shape_nth(t, dir, i);
			if (i >= num)
				wait[dir] |= ppe_test_shape_nth(t, dir, i + 1);
			ppe_test_shape_only(t, wait, ppe_test_sorts[sort]);
		}
	ppe_test_shape_done(t);
}

static void ppe_test_shape_kept(struct kunit *test)
{
	ppe_test_shape_kept_at(test, PPE_TEST_DS4, PPE_TEST_WIRED);
}

static void ppe_test_shape_kept3(struct kunit *test)
{
	ppe_test_shape_kept_at(test, PPE_TEST_DS3, PPE_TEST_WIRED);
}

static void ppe_test_shape_kept3_wifi(struct kunit *test)
{
	ppe_test_shape_kept_at(test, PPE_TEST_DS3, PPE_TEST_WIFI);
}

/* The directions sort in different ways, whichever of them starts first. */
static void ppe_test_shape_mixed(struct kunit *test)
{
	static const enum ppe_test_sort mixes[][PPE_SHAPE_DIRS] = {
		[0] = { [PPE_SHAPE_DOWN] = PPE_TEST_DS4, [PPE_SHAPE_UP] = PPE_TEST_DS3 },
		[1] = { [PPE_SHAPE_DOWN] = PPE_TEST_DS3, [PPE_SHAPE_UP] = PPE_TEST_DS4 },
		[2] = { [PPE_SHAPE_DOWN] = PPE_TEST_ALIKE, [PPE_SHAPE_UP] = PPE_TEST_DS3 },
		[3] = { [PPE_SHAPE_DOWN] = PPE_TEST_DS3, [PPE_SHAPE_UP] = PPE_TEST_ALIKE },
	};
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, 2000);
	unsigned int i, k, d, dir;
	u8 wait[PPE_SHAPE_DIRS];
	char what[64];

	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	for (k = 0; k < 2 * ARRAY_SIZE(mixes); k++) {
		const enum ppe_test_sort *sort = mixes[k / 2];

		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
			ppe_test_shape_off(t, dir);
		for (d = 0; d < PPE_SHAPE_DIRS; d++) {
			dir = d ^ (k & 1);
			KUNIT_ASSERT_EQ(test, ppe_test_shape_sort(t, dir, 2000, sort[dir]), 0);
		}
		snprintf(what, sizeof(what), "down %s, up %s, %s first",
			 ppe_test_sorts[sort[PPE_SHAPE_DOWN]], ppe_test_sorts[sort[PPE_SHAPE_UP]],
			 (k & 1) == PPE_SHAPE_DOWN ? "down" : "up");
		for (i = 0; i < 4; i++) {
			wait[PPE_SHAPE_DOWN] = ppe_test_shape_nth(t, PPE_SHAPE_DOWN, i);
			wait[PPE_SHAPE_UP] = ppe_test_shape_nth(t, PPE_SHAPE_UP, i + 1 + k / 4);
			ppe_test_shape_only(t, wait, what);
		}
	}
	ppe_test_shape_done(t);
}

/*
 * A direction starts beside the other one, and packets of best effort wait before its
 * first look. The rules are to be kept to that class then, as at any other time.
 */
static void ppe_test_shape_joins(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 3, 2000);
	const enum ppe_test_sort sorts[] = { PPE_TEST_DS4, PPE_TEST_DS3 };
	struct ppe_model *m = t->n->hw->m;
	const struct ppe_test_way *w;
	unsigned int i, dir, queue;

	for (i = 0; i < ARRAY_SIZE(sorts) * PPE_SHAPE_DIRS; i++) {
		u8 wait[PPE_SHAPE_DIRS] = {};

		dir = i % PPE_SHAPE_DIRS;
		w = ppe_test_shape_way(t, 0, dir);
		wait[dir] = BIT(0);
		KUNIT_ASSERT_EQ(test, ppe_test_shape_sort(t, dir, 2000, sorts[i / 2]), 0);
		queue = ppe_test_shape_load(t, w);
		ppe_test_shape_off(t, dir);
		/* The timer of the other one looks more seldom after a second without a packet. */
		msleep(1200);
		/* It gets the same queues again. */
		ppe_model_waits(m, queue, PPE_TEST_LONG);
		KUNIT_ASSERT_EQ(test, ppe_test_shape_sort(t, dir, 2000, sorts[i / 2]), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_shape_load(t, w), queue);
		ppe_test_shape_only(t, wait, "from its first look on");
		ppe_model_waits(m, queue, -PPE_TEST_LONG);
	}
	ppe_test_shape_done(t);
}

/* Marks and times that a direction was to give some, in all classes */
struct ppe_test_marks {
	u32 marks[4];
	u32 told;
};

static struct ppe_test_marks ppe_test_shape_marks_of(struct ppe_test_flows *t,
						     enum ppe_shape_dir dir)
{
	struct ppe_shape_stats st = ppe_test_shape_stats(t, dir);
	struct ppe_test_marks n = { .told = ppe_test_shape_tells(t, dir) };

	memcpy(n.marks, st.sum.marks, sizeof(n.marks));

	return n;
}

/*
 * Marks are packets that leave with one: of each direction and class for itself, whoever of
 * the clients is told, and also when the switch's counters wrap. Of senders without ECN
 * there are none.
 */
static void ppe_test_shape_packets(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 3, 2000);
	static const u8 dscps[] = { 0, 8, 34, 46 };
	struct ppe_model *m = t->n->hw->m;
	unsigned int sort, dir, i, k, c, queue[2];
	struct ppe_test_marks was[PPE_SHAPE_DIRS], is;

	for (sort = PPE_TEST_ALIKE; sort <= PPE_TEST_DS4; sort++) {
		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
			ppe_test_shape_off(t, dir);
		for (i = 0; i < m->ppe->tbl[PPE_TBL_ACL_METER_CNT].count; i++)
			*ppe_model_entry(m, PPE_TBL_ACL_METER_CNT, i) = -20;
		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
			KUNIT_ASSERT_EQ(test, ppe_test_shape_sort(t, dir, 2000, sort), 0);
			is = ppe_test_shape_marks_of(t, dir);
			for (c = 0; c < 4; c++)
				KUNIT_EXPECT_EQ_MSG(test, is.marks[c], 0, "%s, direction %u",
						    ppe_test_sorts[sort], dir);
		}

		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
			unsigned int packets[PPE_SHAPE_DIRS][4] = {}, all = 0;

			for (i = 0; i < 2; i++) {
				queue[i] = ppe_test_shape_load(t, ppe_test_shape_way(t, i, dir));
				ppe_model_waits(m, queue[i], PPE_TEST_LONG);
			}
			for (k = 0; k < PPE_SHAPE_DIRS; k++)
				was[k] = ppe_test_shape_marks_of(t, k);
			for (i = 0; i < 1200; i++) {
				struct ppe_test_odd ect = {
					"with ECN", .len = 1400, .ce = true,
					.tos = dscps[i / 4 % 4] << 2 | INET_ECN_ECT_0,
				};
				unsigned int d = i & 1 ? dir : !dir;

				c = ppe_test_shape_class(t, d, ect.tos >> 2);
				t->unmarked = 0;
				ppe_test_flow_send(t, ppe_test_shape_way(t, i / 2 % 2, d), &ect,
						   false, false, "to be counted");
				packets[d][c] += !t->unmarked;
				all += !t->unmarked;
			}
			t->unmarked = 0;
			KUNIT_EXPECT_GT_MSG(test, all, 20, "%s, direction %u",
					    ppe_test_sorts[sort], dir);
			for (k = 0; k < PPE_SHAPE_DIRS; k++) {
				is = ppe_test_shape_marks_of(t, k);
				for (c = 0; c < 4; c++)
					KUNIT_EXPECT_EQ_MSG(test, is.marks[c] - was[k].marks[c],
							    packets[k][c],
							    "%s, direction %u, those of %u, class %u",
							    ppe_test_sorts[sort], dir, k, c);
			}

			/* Who has sent such a packet is known for 100 ms. */
			msleep(150);
			for (k = 0; k < PPE_SHAPE_DIRS; k++)
				was[k] = ppe_test_shape_marks_of(t, k);
			for (i = 0; i < 200; i++) {
				const struct ppe_test_odd plain = {
					"without ECN", .len = 1400, .loss = true,
					.tos = dscps[i / 4 % 4] << 2,
				};

				ppe_test_flow_send(t, ppe_test_shape_way(t, i / 2 % 2,
									 i & 1 ? dir : !dir),
						   &plain, false, false, "to be counted");
			}
			for (k = 0; k < PPE_SHAPE_DIRS; k++) {
				is = ppe_test_shape_marks_of(t, k);
				KUNIT_EXPECT_MEMEQ_MSG(test, is.marks, was[k].marks,
						       sizeof(is.marks), "%s, direction %u: %u",
						       ppe_test_sorts[sort], dir, k);
				KUNIT_EXPECT_EQ_MSG(test, is.told, was[k].told,
						    "%s, direction %u: %u",
						    ppe_test_sorts[sort], dir, k);
			}
			for (i = 0; i < 2; i++)
				ppe_model_waits(m, queue[i], -PPE_TEST_LONG);
			msleep(20);
		}
	}
	ppe_test_shape_done(t);
}

/*
 * Packets come by @o, the other direction, until one of @w is to be marked. The driver tells
 * nobody by a mark who has sent nothing with ECN for 100 ms.
 */
static bool ppe_test_shape_told_by(struct ppe_test_flows *t, const struct ppe_test_way *w,
				   const struct ppe_test_way *o, enum ppe_shape_dir dir)
{
	unsigned long last = jiffies + 10 * HZ, end;
	unsigned int k, told;

	do {
		for (k = 0; k < 6; k++)
			ppe_test_shape_feed(t, w);
		told = ppe_test_shape_tells(t, dir);
		end = jiffies + HZ / 20;
		do {
			ppe_test_shape_feed(t, o);
			if (ppe_test_shape_tells(t, dir) != told)
				return true;
		} while (time_before(jiffies, end));
	} while (time_before(jiffies, last));

	return false;
}

/*
 * Both directions are loaded. Packets that are marked in one of them are no reason to stop
 * waiting for one of a client in the other.
 */
static void ppe_test_shape_apart(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, 60000);
	const struct ppe_test_odd ect = {
		"with ECN", .len = 1400, .tos = INET_ECN_ECT_0, .ce = true,
	};
	struct ppe_model *m = t->n->hw->m;
	const struct ppe_test_way *w, *o;
	unsigned int dir, i, k, queue, other, missed;
	unsigned long end;

	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		w = ppe_test_shape_way(t, 0, dir);
		o = ppe_test_shape_way(t, 1, !dir);
		other = ppe_test_shape_load(t, o);
		queue = ppe_test_shape_load(t, w);
		/* A flow that has just begun is told at once. */
		for (end = jiffies + 3 * HZ / 10; time_before(jiffies, end); ) {
			ppe_test_shape_feed(t, w);
			ppe_test_shape_feed(t, o);
		}
		/* 8 ms: more than is aimed at, and not so much that all are marked */
		ppe_model_waits(m, queue, 39);
		ppe_model_waits(m, other, PPE_TEST_LONG);
		for (i = 0, missed = 0; i < 20; i++) {
			KUNIT_EXPECT_TRUE(test, ppe_test_shape_told_by(t, w, o, dir));
			for (k = 0; k < 10; k++)
				ppe_test_shape_feed(t, o);
			t->unmarked = 0;
			ppe_test_flow_send(t, w, &ect, false, false, "of the other direction");
			missed += t->unmarked;
		}
		t->unmarked = 0;
		/* One can come when the law begins anew. */
		KUNIT_EXPECT_LE_MSG(test, missed, 4, "direction %u", dir);
		ppe_model_waits(m, queue, -39);
		ppe_model_waits(m, other, -PPE_TEST_LONG);
	}
	ppe_test_shape_done(t);
}

/*
 * When the shaper looked at a direction, and the buffers that a lane had then. On a busy PC
 * its timer can stand still for longer than the time that is to be measured.
 */
struct ppe_test_looks {
	struct ppe_model *m;
	u32 reg;
	unsigned int queue;
	unsigned int num;
	u64 at[512];
	u16 depth[512];
};

static bool ppe_test_looks_peek(void *arg, u32 reg, u32 *val)
{
	struct ppe_test_looks *l = arg;

	if (reg != l->reg || in_task() || l->num == ARRAY_SIZE(l->at))
		return false;
	l->depth[l->num] = *ppe_model_entry(l->m, PPE_TBL_AC_UNI_CNT, l->queue);
	l->at[l->num] = ktime_get_ns();
	/* Whoever sees the number also sees the time. */
	smp_store_release(&l->num, l->num + 1);

	return false;
}

static void ppe_test_looks_start(struct ppe_test_looks *l, struct ppe_model *m,
				 enum ppe_shape_dir dir, unsigned int queue)
{
	const struct ppe_tbl *t = &m->ppe->tbl[PPE_TBL_AC_GRP_CNT];

	l->m = m;
	l->reg = t->base + (dir == PPE_SHAPE_DOWN ? 3 : 2) * t->stride;
	l->queue = queue;
	l->num = 0;
	m->peek_arg = l;
	/* What it needs is there before it is. */
	smp_store_release(&m->peek, ppe_test_looks_peek);
}

static void ppe_test_looks_stop(struct ppe_test_looks *l)
{
	WRITE_ONCE(l->m->peek, NULL);
	/* It runs in a timer. */
	synchronize_rcu();
}

/* The first look that found the lane long, which is 26 buffers, or how many there are */
static unsigned int ppe_test_looks_first(const struct ppe_test_looks *l, unsigned int num)
{
	unsigned int i;

	for (i = 0; i < num && l->depth[i] < 26; i++)
		;

	return i;
}

/* Has the shaper looked for @ms since it found the lane long? */
static bool ppe_test_looks_for(const struct ppe_test_looks *l, unsigned int ms)
{
	/* The times are there when their number is. */
	unsigned int num = smp_load_acquire(&l->num), first = ppe_test_looks_first(l, num);

	return num == ARRAY_SIZE(l->at) ||
	       (first < num && l->at[num - 1] - l->at[first] >= ms * NSEC_PER_MSEC);
}

/* What the looks found from the one before the lane was long */
static void ppe_test_looks_show(struct kunit *test, const struct ppe_test_looks *l)
{
	unsigned int first = ppe_test_looks_first(l, l->num), i;
	char s[200];
	int len = 0;

	for (i = max(first, 1) - 1; i < l->num && len < (int)sizeof(s) - 12; i++)
		len += scnprintf(s + len, sizeof(s) - len, " %u", l->depth[i]);
	kunit_info(test, "%u looks, buffers:%.*s\n", l->num, len, s);
}

/*
 * Was the sender told by each look in 16 ms, and by none after them? The shaper takes the time
 * at some point after the look before, and may have seen the lane one look earlier.
 */
static void ppe_test_looks_told(struct kunit *test, const struct ppe_test_looks *l,
				unsigned int told, unsigned int dir, unsigned int k)
{
	unsigned int first = ppe_test_looks_first(l, l->num), least = 0, most = 1, i;
	const u64 time = 16 * NSEC_PER_MSEC;
	u64 still = 0;

	KUNIT_ASSERT_GE(test, first, 2);
	KUNIT_ASSERT_LT(test, first, l->num);
	for (i = first; i < l->num; i++) {
		least += l->at[i] - l->at[first - 2] < time;
		most += l->at[i - 1] - min(l->at[first], l->at[i - 1]) < time;
		still = max(still, l->at[i] - l->at[i - 1]);
	}
	if (told < least || told > most) {
		KUNIT_FAIL(test, "direction %u, %u: told %u times, not %u to %u, %llu us without a look",
			   dir, k, told, least, most, div_u64(still, NSEC_PER_USEC));
		ppe_test_looks_show(test, l);
	}
}

/*
 * A flow that begins sends more with every answer. The first packets of it that wait
 * are marked, long before the law would tell it, and only for a moment: 16 ms, or
 * until each lane with flows has got a packet since.
 */
static void ppe_test_shape_begins(struct kunit *test)
{
	struct ppe_test_looks *l = kunit_kzalloc(test, sizeof(*l), GFP_KERNEL);
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, PPE_TEST_NEVER);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(t, 2, 2, 0, 0);
	unsigned int dir, queue, k, way, marks, other, told, num, late = 0;
	struct ppe_model *m = t->n->hw->m;
	const struct ppe_test_way *w;
	struct ppe_test_marked c;
	unsigned long end;
	ktime_t from;

	KUNIT_ASSERT_NOT_NULL(test, l);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		way = dir == PPE_SHAPE_DOWN;
		w = ppe_test_shape_way(t, 2, dir);
		for (k = 0; k < 15; k++) {
			/* Another flow of the client that sends nothing holds that up for 16 ms. */
			if (k == 12 && !dir)
				ppe_test_flow_new(t, &b, &wan, true, IPPROTO_TCP, PPE_TEST_ROUTE);
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[2], way), 0);
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[2], way), 0);
			other = k < 12 ? 0 : ppe_test_shape_load(t, ppe_test_shape_way(t, 3, dir));
			from = ktime_get();
			queue = ppe_test_shape_load(t, w);
			KUNIT_EXPECT_NE(test, other, queue);
			if (k < 12) {
				c = ppe_test_shape_count(t, w, dir, k % 3 ? 8 : 250);
				KUNIT_EXPECT_EQ(test, c.marks, 0);
			}
			ppe_test_looks_start(l, m, dir, queue);
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(l->num) >= 2));
			/* Nobody is told before a packet has come that can be marked. */
			ppe_test_shape_feed(t, w);
			marks = ppe_test_shape_tells(t, dir);
			/* 5.3 ms, where 5 ms are aimed at and 15 ms are far too much */
			ppe_model_waits(m, queue, 26);
			if (k >= 12) {
				/* A packet that comes behind them is one of this flow alone. */
				ppe_test_shape_feed(t, w);
				ppe_model_waits(m, queue, 6);
			} else if (k % 3 == 1) {
				/*
				 * A packet comes behind them. The driver sees that by a longer
				 * lane, and may have seen one that was fed in there before.
				 */
				end = jiffies + HZ;
				while (ppe_test_shape_tells(t, dir) == marks &&
				       time_before(jiffies, end))
					ppe_test_shape_feed(t, w);
				ppe_model_waits(m, queue, 12);
				/* A look that began before them still tells. */
				num = READ_ONCE(l->num);
				KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(l->num) > num ||
								      num == ARRAY_SIZE(l->at)));
				marks = ppe_test_shape_tells(t, dir);
			}
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_looks_for(l, 20)));
			ppe_test_looks_stop(l);
			told = ppe_test_shape_tells(t, dir) - marks;
			ppe_model_waits(m, queue, k >= 12 ? -32 : k % 3 == 1 ? -38 : -26);

			/* A flow that has begun 200 ms ago is not told. */
			if ((k >= 12 || k % 3) && ktime_ms_delta(ktime_get(), from) >= 200 &&
			    late++ < 100) {
				k--;
			} else if (k >= 12 || k % 3 == 2) {
				ppe_test_looks_told(test, l, told, dir, k);
			} else if (told) {
				KUNIT_FAIL(test, "direction %u, %u: told %u times", dir, k, told);
				ppe_test_looks_show(test, l);
			}
		}
	}
	ppe_test_shape_done(t);
}

/* What a queue has of the line before all others, in bits per second, 0 for no part */
static u64 ppe_test_queue_bps(struct ppe_test_flows *t, unsigned int queue)
{
	struct ppe_model *m = t->n->hw->m;
	struct ppe_node_shaper e;

	ppe_unpack_node_shaper(ppe_model_entry(m, PPE_TBL_L0_SHAPER, queue), &e);
	/* It may have more, after all others. */
	KUNIT_EXPECT_EQ(t->n->test, e.e_enable, 0);
	if (!e.c_enable)
		return 0;

	return div_u64(ppe_test_rate_of(m->ppe, 300, e.cir, e.unit), 1000);
}

/*
 * What the host still has of a flow goes before all others on the way up when the switch
 * takes the flow over: for 20 frames of each flow, or until nothing of it waits. After
 * that the host's queue has what one client has.
 */
static void ppe_test_host_first(struct kunit *test, unsigned int classes)
{
	struct ppe_test_flows *t = ppe_test_shape_ready(test, classes, PPE_TEST_NEVER);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	unsigned int i, class, host, queue[2], rate = 10000000;
	struct ppe_model *m = t->n->hw->m;
	u64 bps, want;
	u32 *sent;

	/* The last connection is a sparse flow, and has the shared set. */
	for (i = 0; i < 2; i++)
		queue[i] = ppe_test_shape_load(t, ppe_test_shape_way(t, 2 * i, PPE_SHAPE_UP));
	ppe_test_flow_send(t, ppe_test_shape_way(t, 1, PPE_SHAPE_UP), &ppe_test_odds[0], false,
			   false, "a sparse one");
	host = round_down(m->queue, PPE_TEST_SET) + PPE_TEST_SPARSE;
	for (i = 0; i < 2; i++)
		KUNIT_ASSERT_NE(test, queue[i] / PPE_TEST_SET, host / PPE_TEST_SET);
	sent = ppe_model_entry(m, PPE_TBL_QUEUE_TX_CNT, host);

#define ppe_test_leads(_parts, _what) do {						\
	for (class = 0; class < classes; class++) {					\
		want = (_parts) == 1 ? 2 * rate : rate / (class == 1 ? 16 : (_parts));	\
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(({				\
			bps = ppe_test_queue_bps(t, host + class * 2);			\
			ppe_test_near(bps, want);					\
		})), "%s, class %u: %llu, not %llu", _what, class, bps, want);		\
	}										\
} while (0)
	ppe_test_leads(1, "at first");
	ppe_model_waits(m, queue[0], 20);
	ppe_test_leads(1, "one client");
	ppe_model_waits(m, queue[1], 20);
	ppe_test_leads(2, "two clients");
	ppe_model_waits(m, host, 20);
	ppe_test_leads(3, "two clients and the host");

	/* A flow begins, and ten packets of it wait. */
	ppe_test_flow_new(t, &a, &wan, false, IPPROTO_UDP, PPE_TEST_SNAT);
	bps = ppe_test_queue_bps(t, host);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(bps, 2 * rate), "%llu", bps);
	msleep(50);
	sent[1] += 19 * ETH_FRAME_LEN;
	msleep(50);
	bps = ppe_test_queue_bps(t, host);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(bps, 2 * rate), "after 19 frames %llu", bps);
	/* And another one: what is left of the first counts too. */
	ppe_test_flow_new(t, &a, &wan, false, IPPROTO_UDP, PPE_TEST_SNAT);
	sent[1] += 20 * ETH_FRAME_LEN;
	msleep(50);
	bps = ppe_test_queue_bps(t, host);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(bps, 2 * rate), "after 39 frames %llu", bps);
	sent[1] += ETH_FRAME_LEN;
	ppe_test_leads(3, "after 40 frames");

	/* The same, but the queue is empty before that. */
	ppe_test_flow_new(t, &a, &wan, false, IPPROTO_UDP, PPE_TEST_SNAT);
	msleep(50);
	bps = ppe_test_queue_bps(t, host);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(bps, 2 * rate), "%llu", bps);
	ppe_model_waits(m, host, -20);
	ppe_test_leads(2, "empty");
	/* A flow on the way down is no reason. */
	KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[3], 1), 0);
	ppe_model_waits(m, host, 20);
	ppe_test_leads(3, "the host again");
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[3], 1), 0);
	bps = ppe_test_queue_bps(t, host);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(bps, rate / 3), "%llu", bps);
#undef ppe_test_leads
	ppe_model_waits(m, host, -20);
	for (i = 0; i < 2; i++)
		ppe_model_waits(m, queue[i], -20);
	ppe_test_shape_done(t);
}

static void ppe_test_shape_host(struct kunit *test)
{
	ppe_test_host_first(test, 1);
}

static void ppe_test_shape_host3(struct kunit *test)
{
	ppe_test_host_first(test, 3);
}

/*
 * Long packets at once that make a flow a fast one. That takes more than 6000 bytes between
 * two looks at it, and one look can come in the middle.
 */
#define PPE_TEST_FAST		9

/*
 * There are sets for seven clients. The one whose last large flow ended first gives its
 * set to the next client.
 */
static void ppe_test_shape_longest(struct kunit *test)
{
	enum { CLIENTS = 8 };
	const struct ppe_test_odd load = { "of many", .len = 1400 };
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(5), CLIENTS);
	struct ppe_shape_conf conf = ppe_test_shape_conf(5, 10000000, 1);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	unsigned int dir, i, k, step, set[CLIENTS], all, bulk;
	struct ppe_model *m = t->n->hw->m;
	const struct ppe_test_way *w;
	unsigned long end;

	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		KUNIT_ASSERT_EQ(test, ppe_shape_set(m->ppe, dir, &conf, NULL), 0);
		t->shaped[dir] = 5;
		t->classes[dir] = 1;
	}
	for (i = 0; i < CLIENTS; i++) {
		a.peer[4] = 0x50 + i;
		ppe_test_flow_new(t, &a, &wan, i & 1, IPPROTO_UDP, PPE_TEST_ROUTE);
	}
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		/* The fourth one stops, and the others go on until it is a slow one. */
		end = jiffies + 20 * HZ;
		for (step = 0; time_before(jiffies, end); step++) {
			for (i = 0; i < CLIENTS - 1; i++) {
				if (step >= 10 && i == 3)
					continue;
				w = ppe_test_shape_way(t, i, dir);
				for (k = 0; k < PPE_TEST_FAST; k++)
					ppe_test_flow_send(t, w, &load, false, false, "load");
				set[i] = m->queue / PPE_TEST_SET;
			}
			bulk = ppe_test_shape_stats(t, dir).bulk;
			if (step == 9)
				KUNIT_EXPECT_EQ(test, bulk, CLIENTS - 1);
			if (step > 9 && bulk == CLIENTS - 2)
				break;
			msleep(50);
		}
		for (i = 0, all = 0; i < CLIENTS - 1; i++)
			all |= BIT(set[i] % PPE_TEST_SET);
		KUNIT_EXPECT_EQ(test, hweight32(all), CLIENTS - 1);
		KUNIT_EXPECT_EQ(test, ppe_test_shape_stats(t, dir).bulk, CLIENTS - 2);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(!ppe_test_shape_stats(t, dir).bulk));
		set[CLIENTS - 1] = ppe_test_shape_load(t, ppe_test_shape_way(t, CLIENTS - 1, dir)) /
				   PPE_TEST_SET;
		KUNIT_EXPECT_EQ_MSG(test, set[CLIENTS - 1], set[3], "direction %u", dir);
	}
	ppe_test_shape_done(t);
}

/*
 * More clients than there are sets of queues. One that stops for more than a
 * second makes room for another one.
 */
static void ppe_test_shape_clients(struct kunit *test)
{
	enum { CLIENTS = 10 };
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(5), CLIENTS);
	struct ppe_shape_conf conf = ppe_test_shape_conf(5, 1000000, 1);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	const struct ppe_test_odd load = { "of many", .len = 1400 };
	struct ppe_model *m = t->n->hw->m;
	unsigned int dir, i, j, step, own, set[PPE_SHAPE_DIRS][CLIENTS];
	unsigned int shared[PPE_SHAPE_DIRS], gone[PPE_SHAPE_DIRS], quits = CLIENTS;
	struct ppe_test_odd ect = { "with ECN", .len = 1400, .tos = INET_ECN_ECT_0 };
	struct ppe_shape_stats st;

	conf.interval = PPE_TEST_NEVER;
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		KUNIT_ASSERT_EQ(test, ppe_shape_set(t->n->hw->ppe, dir, &conf, NULL), 0);
		t->shaped[dir] = 5;
		t->classes[dir] = 1;
	}
	for (i = 0; i < CLIENTS; i++) {
		a.peer[4] = 0x50 + i;
		ppe_test_flow_new(t, &a, &wan, i & 1, IPPROTO_UDP, PPE_TEST_ROUTE);
	}
	/* All are sparse and share a set. */
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
		for (i = 0; i < CLIENTS; i++) {
			ppe_test_flow_send(t, ppe_test_shape_way(t, i, dir), &ppe_test_odds[0],
					   false, false, "at first");
			if (!i)
				shared[dir] = m->queue / PPE_TEST_SET;
			KUNIT_EXPECT_EQ(test, m->queue / PPE_TEST_SET, shared[dir]);
		}

	for (step = 0; step < 60; step++) {
		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
			for (i = 0; i < CLIENTS; i++) {
				if (i == quits)
					continue;
				for (j = 0; j < PPE_TEST_FAST; j++)
					ppe_test_flow_send(t, ppe_test_shape_way(t, i, dir), &load,
							   false, false, "load");
				set[dir][i] = m->queue / PPE_TEST_SET;
			}
		/* One that has a set in both directions stops. */
		if (step == 19) {
			for (i = 0; i < CLIENTS; i++)
				if (set[0][i] != shared[0] && set[1][i] != shared[1])
					break;
			KUNIT_ASSERT_LT(test, i, CLIENTS);
			quits = i;
			for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
				gone[dir] = set[dir][quits];
		}
		if (step != 19 && step != 59) {
			msleep(50);
			continue;
		}
		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
			for (i = 0, own = 0; i < CLIENTS; i++) {
				if (step == 59 && i == quits)
					continue;
				own += set[dir][i] != shared[dir];
				for (j = 0; j < i && set[dir][i] != shared[dir]; j++)
					if (step == 19 || j != quits)
						KUNIT_EXPECT_NE(test, set[dir][i], set[dir][j]);
			}
			KUNIT_EXPECT_EQ_MSG(test, own, 7, "step %u, direction %u", step, dir);
		}
	}
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		for (j = 0; j < 3; j++)
			ppe_test_flow_send(t, ppe_test_shape_way(t, quits, dir), &load, false,
					   false, "back");
		KUNIT_EXPECT_EQ(test, m->queue / PPE_TEST_SET, shared[dir]);
		KUNIT_EXPECT_EQ(test, ppe_test_shape_stats(t, dir).bulk, CLIENTS - 1);
		for (i = 0; i < CLIENTS && (i == quits || set[dir][i] != gone[dir]); i++)
			;
		KUNIT_EXPECT_LT(test, i, CLIENTS);
	}

	/* What waits in the shared set is held against the one that sends most. */
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		unsigned int most = 0, less = 0;

		for (i = 0; i < CLIENTS; i++)
			if (i != quits && set[dir][i] == shared[dir]) {
				less = most;
				most = i;
			}
		ppe_model_waits(m, shared[dir] * PPE_TEST_SET + PPE_TEST_SPARSE, 30);
		for (step = 0; step < 20; step++) {
			ppe_test_flow_send(t, ppe_test_shape_way(t, most, dir), &load, false,
					   false, "most");
			ppe_test_flow_send(t, ppe_test_shape_way(t, most, dir), &load, false,
					   false, "most");
			ppe_test_flow_send(t, ppe_test_shape_way(t, less, dir), &load, false,
					   false, "less");
			msleep(20);
		}
		ect.ce = true;
		ppe_test_flow_send(t, ppe_test_shape_way(t, most, dir), &ect, false, false,
				   "most");
		ect.ce = false;
		ppe_test_flow_send(t, ppe_test_shape_way(t, less, dir), &ect, false, false,
				   "less");
		ppe_model_waits(m, shared[dir] * PPE_TEST_SET + PPE_TEST_SPARSE, -30);
	}

	/* A client's last flow takes its set along. */
	KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[0], 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[0], 1), 0);
	ppe_test_flow_held(t, "one less");
	st = ppe_test_shape_stats(t, PPE_SHAPE_UP);
	KUNIT_EXPECT_LE(test, st.bulk, CLIENTS - 2);
	ppe_test_shape_done(t);
}

/*
 * A station that is in two of the router's networks is two clients, for the switch
 * finds it by the port. A flow that goes back out of the uplink is no way down.
 */
static void ppe_test_shape_twice(struct kunit *test)
{
	const struct ppe_test_attr vid = PPE_TEST_U16(IFLA_VLAN_ID, 20);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(2) | BIT(5), 4);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(t, 2, 2, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	struct ppe_test_side lan = ppe_test_port_side(t, 5, 4, 20, 0);
	unsigned int dir, i, queue[2];

	ether_addr_copy(b.peer, a.peer);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(t->n, PPE_TEST_FOREIGN + 1, "vlan", &vid, 1,
						lan.dev), 0);
	ppe_test_settled(t->n);
	KUNIT_ASSERT_EQ(test, ppe_test_shape_on(t, PPE_SHAPE_DOWN, 5, 1), 0);
	ppe_test_flow_new(t, &a, &wan, false, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_flow_new(t, &b, &wan, false, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_flow_new(t, &lan, &wan, false, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_shape_check(t, "down");
	KUNIT_ASSERT_EQ(test, ppe_test_shape_on(t, PPE_SHAPE_UP, 5, 1), 0);
	ppe_test_shape_check(t, "down and up");
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		for (i = 0; i < 2; i++)
			queue[i] = ppe_test_shape_load(t, ppe_test_shape_way(t, i, dir));
		KUNIT_EXPECT_NE_MSG(test, queue[0] / PPE_TEST_SET, queue[1] / PPE_TEST_SET,
				    "direction %u", dir);
	}
	ppe_test_shape_check(t, "loaded");
	ppe_test_shape_done(t);
}

static void ppe_test_shape_mac(struct kunit *test, struct net_device *dev, const u8 *mac)
{
	struct sockaddr_storage ss = { .ss_family = dev->type };
	int ret;

	memcpy(ss.__data, mac, ETH_ALEN);
	rtnl_lock();
	ret = dev_set_mac_address(dev, &ss, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, ret, 0);
}

/*
 * A router whose address changes has the flows of a station twice for a while: those of its
 * old address and those of the new one. They are two clients behind one address, which the
 * switch forgets with the last of them, whichever that is.
 */
static void ppe_test_shape_readdressed(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(5), 6);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	struct net_device *dev = ppe_test_net_port(t->n, 1);
	unsigned int run, d;
	u8 mac[ETH_ALEN];

	KUNIT_ASSERT_EQ(test, ppe_test_shape_on(t, PPE_SHAPE_DOWN, 5, 1), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_shape_on(t, PPE_SHAPE_UP, 5, 1), 0);
	for (run = 0; run < 2; run++) {
		const unsigned int old = t->num;

		ppe_test_flow_new(t, &a, &wan, false, IPPROTO_UDP, PPE_TEST_ROUTE);
		ether_addr_copy(mac, dev->dev_addr);
		mac[5] ^= 0x40;
		ppe_test_shape_mac(test, dev, mac);
		ether_addr_copy(a.router, dev->dev_addr);
		ppe_test_flow_new(t, &a, &wan, true, IPPROTO_UDP, PPE_TEST_ROUTE);
		ppe_test_flow_held(t, "two clients with one address");
		if (run) {
			/* The new one goes first. */
			swap(t->conn[old], t->conn[old + 1]);
			mac[5] ^= 0x40;
			ppe_test_shape_mac(test, dev, mac);
			ether_addr_copy(a.router, dev->dev_addr);
		}
		for (d = 0; d < 2; d++)
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[old], d), 0);
		ppe_test_flow_held(t, run ? "the new one is gone" : "the old one is gone");
		for (d = 0; d < 2; d++)
			ppe_test_flow_send(t, &t->conn[old + 1].way[d], &ppe_test_odds[0], false,
					   false, run ? "the old one is left" :
							"the new one is left");
		for (d = 0; d < 2; d++)
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[old + 1], d), 0);
		ppe_test_flow_held(t, "both are gone");
	}
	ppe_test_shape_done(t);
}

/* Flows that go on moving by the switch's counters, however few packets the guest can send */
struct ppe_test_movers {
	struct ppe_test_flows *t;
	enum ppe_shape_dir dir;
	unsigned long run;		/* which of them */
	unsigned int entry[9];
	ktime_t last;
};

/*
 * A packet of 1400 bytes in 2 ms is 5.6 Mbit/s. A flow is a fast one from 1 % of the line on,
 * and no longer after a second with less than half of that. Returns how many are fast.
 */
static unsigned int ppe_test_shape_move(struct ppe_test_movers *v)
{
	unsigned int i, packets = div_s64(ktime_us_delta(ktime_get(), v->last), 2000);

	v->last = ktime_add_us(v->last, packets * 2000);
	for_each_set_bit(i, &v->run, ARRAY_SIZE(v->entry))
		ppe_test_flow_adds(v->t, v->entry[i], packets, packets * 1400);

	return ppe_test_shape_stats(v->t, v->dir).bulk;
}

/* The client that has sent little for the longest time gives its queues to a new one. */
static void ppe_test_shape_idle(struct kunit *test)
{
	enum { SETS = 7, CLIENTS = SETS + 2 };
	/* The first one to stop is not the first one in the list. */
	static const u8 stops[] = { 4, 1 };
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(5), CLIENTS);
	struct ppe_shape_conf conf = ppe_test_shape_conf(5, 100000000, 1);
	const struct ppe_test_odd load = { "of many", .len = 1400 };
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	struct ppe_test_movers v = { .t = t };
	struct ppe_model *m = t->n->hw->m;
	unsigned int dir, i, j, left, queue[CLIENTS];

	BUILD_BUG_ON(ARRAY_SIZE(v.entry) < CLIENTS);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		KUNIT_ASSERT_EQ(test, ppe_shape_set(m->ppe, dir, &conf, NULL), 0);
		t->shaped[dir] = 5;
		t->classes[dir] = 1;
	}
	for (i = 0; i < CLIENTS; i++) {
		a.peer[4] = 0x50 + i;
		ppe_test_flow_new(t, &a, &wan, i & 1, IPPROTO_UDP, PPE_TEST_ROUTE);
	}
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		v.dir = dir;
		v.run = 0;
		v.last = ktime_get();
		for (i = 0; i < SETS; i++) {
			queue[i] = ppe_test_shape_load(t, ppe_test_shape_way(t, i, dir));
			v.entry[i] = t->fwd.flow;
			v.run |= BIT(i);
			ppe_test_shape_move(&v);
		}
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_shape_move(&v) == SETS));
		for (i = 0; i < ARRAY_SIZE(stops); i++) {
			v.run &= ~BIT(stops[i]);
			left = SETS - 1 - i;
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(ppe_test_shape_move(&v) == left),
					      "%u stopped, direction %u", i + 1, dir);
		}
		for (i = 0; i < ARRAY_SIZE(stops); i++) {
			queue[SETS + i] =
				ppe_test_shape_load(t, ppe_test_shape_way(t, SETS + i, dir));
			v.entry[SETS + i] = t->fwd.flow;
			v.run |= BIT(SETS + i);
			KUNIT_EXPECT_EQ_MSG(test, queue[SETS + i] / PPE_TEST_SET,
					    queue[stops[i]] / PPE_TEST_SET,
					    "number %u, direction %u", i, dir);
			/* The others stay where they are. */
			KUNIT_EXPECT_TRUE(test,
					  ppe_test_wait(ppe_test_shape_move(&v) == SETS - 1 + i));
			for (j = 0; j < SETS; j++) {
				if (!(v.run & BIT(j)))
					continue;
				ppe_test_flow_send(t, ppe_test_shape_way(t, j, dir), &load, false,
						   false, "load");
				KUNIT_EXPECT_EQ(test, m->queue / PPE_TEST_SET,
						queue[j] / PPE_TEST_SET);
			}
		}
	}
	ppe_test_shape_done(t);
}

/* Requests that are refused, and flows that are not like the others */
static void ppe_test_shape_odd(struct kunit *test)
{
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(2) | BIT(5), 16);
	struct ppe_test_side a, twice, up, wan;
	struct ppe_model *m = t->n->hw->m;
	unsigned int dir, queue, other, i;
	struct ppe_shape_conf conf;
	struct ppe_test_conn *c;
	ktime_t from;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(t->n, PPE_TEST_FOREIGN + 1, "vlan", &vid10, 1,
						ppe_test_net_port(t->n, 5)), 0);
	ppe_test_settled(t->n);
	a = ppe_test_port_side(t, 1, 1, 0, 0);
	wan = ppe_test_port_side(t, 5, 3, 0, 0);
	up = ppe_test_port_side(t, 5, 4, 10, 0);

	/* Between two networks behind the uplink nothing is shaped on its way down. */
	ppe_test_flow_new(t, &wan, &up, false, IPPROTO_UDP, PPE_TEST_ROUTE);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		KUNIT_ASSERT_EQ(test, ppe_test_shape_on(t, dir, 5, 1), 0);
		ppe_test_shape_check(t, "from the uplink to the uplink");
		/* The other port is refused for this direction and for the other one. */
		for (i = 0; i < 2 * PPE_SHAPE_DIRS; i++) {
			conf = ppe_test_shape_conf(2, 50000000, i < PPE_SHAPE_DIRS ? 1 : 3);
			KUNIT_EXPECT_EQ(test, ppe_shape_set(m->ppe, i % PPE_SHAPE_DIRS, &conf,
							    NULL), -EBUSY);
		}
		ppe_test_shape_check(t, "another port was refused");
	}

	/* A client is an address and the router's address that it knows. */
	twice = a;
	twice.router[4] ^= 0x10;
	ppe_test_flow_new(t, &a, &wan, false, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_flow_new(t, &a, &wan, true, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_flow_new(t, &twice, &wan, false, IPPROTO_UDP, PPE_TEST_ROUTE);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		queue = ppe_test_shape_load(t, ppe_test_shape_way(t, 1, dir));
		other = ppe_test_shape_load(t, ppe_test_shape_way(t, 2, dir));
		KUNIT_EXPECT_EQ(test, other / PPE_TEST_SET, queue / PPE_TEST_SET);
		other = ppe_test_shape_load(t, ppe_test_shape_way(t, 3, dir));
		KUNIT_EXPECT_NE(test, other / PPE_TEST_SET, queue / PPE_TEST_SET);
	}

	/* There is no room for the entry that finds the client behind its port. */
	c = &t->conn[t->num++];
	a.peer[4] = 0x77;
	ppe_test_connect(c, &a, &wan, false, IPPROTO_UDP, PPE_TEST_ROUTE, t->num);
	ppe_test_flow_fill(c);
	m->fail_ops = 1;
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 1), -ENOSPC);
	KUNIT_EXPECT_EQ(test, m->fail_ops, 0);
	ppe_test_shape_check(t, "no entry for the client");

	/* One whose sender nobody knows has the queues that all share. */
	c->flow->tuplehash[1].tuple.xmit_type = FLOW_OFFLOAD_XMIT_XFRM;
	c->flow->tuplehash[1].tuple.dst_cache = NULL;
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), 0);
	ppe_test_flow_send(t, &c->way[0], &ppe_test_odds[0], false, false, "an unknown one");
	queue = m->queue;
	KUNIT_EXPECT_LT(test, queue % PPE_TEST_SET, PPE_TEST_SPARSE);
	KUNIT_EXPECT_EQ(test, ppe_test_shape_load(t, &c->way[0]),
			round_down(queue, PPE_TEST_SET) + PPE_TEST_SPARSE);
	/* It has been a slow one for ten looks at the flows, which are at least 90 ms apart. */
	from = ktime_get();
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(({
		msleep(20);
		ppe_test_flow_send(t, &c->way[0], &ppe_test_odds[0], false, false,
				   "an unknown one");
		m->queue % PPE_TEST_SET < PPE_TEST_SPARSE;
	})));
	KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), from), 9 * 90);
	KUNIT_EXPECT_EQ(test, m->queue / PPE_TEST_SET, queue / PPE_TEST_SET);

	ppe_test_shape_off(t, PPE_SHAPE_DOWN);
	ppe_test_shape_off(t, PPE_SHAPE_UP);
	ppe_test_flows_empty(t);
	ppe_test_link_del(t->n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/*
 * Frames that the uplink receives and that do not go through the loop, by the
 * counters of both its MACs
 */
static void ppe_test_shape_others(struct ppe_test_flows *t, unsigned int ms,
				  u64 bps)
{
	struct ppe_model *m = t->n->hw->m;
	u64 begin = ktime_get_ns(), from = t->mib, ns;

	do {
		ns = ktime_get_ns() - begin;
		t->mib = from + div_u64(mul_u64_u64_div_u64(bps, ns, NSEC_PER_SEC), 8);
		ppe_model_poke(m, PPE_GMAC_MIB(5, 0x84), lower_32_bits(t->mib));
		ppe_model_poke(m, PPE_GMAC_MIB(5, 0x88), upper_32_bits(t->mib));
		ppe_model_poke(m, PPE_XGMAC_MIB(5, 0x910), lower_32_bits(t->mib));
		ppe_model_poke(m, PPE_XGMAC_MIB(5, 0x914), upper_32_bits(t->mib));
		usleep_range(500, 1000);
	} while (ns < ms * NSEC_PER_MSEC);
}

/*
 * The rates that the switch is told. What the uplink receives beside the loop is
 * taken off the loop's rate, up to nine tenths of it, and given back.
 */
static void ppe_test_shape_rates(struct kunit *test)
{
	static const struct {
		u8 share;		/* in percent of the rate */
		u8 left;
	} rows[] = { { 0, 100 }, { 40, 60 }, { 100, 10 }, { 200, 10 }, { 0, 100 } };
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(5), 4);
	struct ppe_shape_conf conf = ppe_test_shape_conf(5, 100000000, 1);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	struct ppe *ppe = t->n->hw->ppe;
	unsigned int i, k, queue;
	bool near;
	u64 bps;

	ppe_test_beats_start(test);
	/* The port has received a lot before anybody asks for shaping. */
	t->mib = 3000000000;
	ppe_test_shape_others(t, 1, 0);

	/* As it is on the line with an overhead of 22: Ethernet with a tag and FCS */
	conf.overhead = 22;
	KUNIT_ASSERT_EQ(test, ppe_shape_set(ppe, PPE_SHAPE_DOWN, &conf, NULL), 0);
	t->shaped[PPE_SHAPE_DOWN] = 5;
	t->classes[PPE_SHAPE_DOWN] = 1;
	ppe_test_flow_new(t, &a, &wan, false, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_flow_send(t, &t->conn[0].way[1], &ppe_test_odds[0], false, false, "rate");
	queue = t->n->hw->m->queue;
	bps = ppe_test_node_bps(t, queue);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(bps, 100000000), "at first %llu", bps);

	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		ppe_test_stood();
		ppe_test_shape_others(t, 3000, 1000000ULL * rows[i].share);
		/* The others stand still together with the guest. */
		for (k = 0; k < 40; k++) {
			bps = ppe_test_node_bps(t, queue);
			near = abs_diff(bps, 1000000ULL * rows[i].left) < 5000000;
			if (near || ppe_test_stood() <= PPE_TEST_STOOD)
				break;
			ppe_test_shape_others(t, 500, 1000000ULL * rows[i].share);
		}
		KUNIT_EXPECT_TRUE_MSG(test, near, "%u%% of others leave %llu", rows[i].share, bps);
	}

	/* Another rate is told at once. */
	conf.rate = 50000000;
	KUNIT_EXPECT_EQ(test, ppe_shape_set(ppe, PPE_SHAPE_DOWN, &conf, NULL), 0);
	bps = ppe_test_node_bps(t, queue);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(bps, 50000000), "%llu", bps);
	KUNIT_ASSERT_EQ(test, ppe_test_shape_on(t, PPE_SHAPE_UP, 5, 1), 0);
	bps = ppe_test_port_bps(t, 5);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(bps, 100000000), "%llu", bps);
	conf.rate = 20000000;
	KUNIT_EXPECT_EQ(test, ppe_shape_set(ppe, PPE_SHAPE_UP, &conf, NULL), 0);
	bps = ppe_test_port_bps(t, 5);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(bps, 20000000), "%llu", bps);

	/* What the switch cannot do changes nothing. */
	for (i = 0; i < PPE_SHAPE_DIRS; i++) {
		conf.rate = 1ULL << 50;
		KUNIT_EXPECT_EQ(test, ppe_shape_set(ppe, i, &conf, NULL), -ERANGE);
		conf.rate = 1000000;
		conf.port = 1;
		KUNIT_EXPECT_EQ(test, ppe_shape_set(ppe, i, &conf, NULL), -EBUSY);
		conf.port = 5;
	}
	KUNIT_EXPECT_TRUE(test, ppe_test_near(ppe_test_node_bps(t, queue), 50000000));
	KUNIT_EXPECT_TRUE(test, ppe_test_near(ppe_test_port_bps(t, 5), 20000000));
	ppe_test_shape_off(t, PPE_SHAPE_UP);
	KUNIT_EXPECT_EQ(test, ppe_test_port_bps(t, 5), 0);
	ppe_test_shape_done(t);
}

/*
 * Bytes that the switch adds to a frame, so that it counts what the line does. That
 * is right for the way up, and for the way down if only that one is shaped.
 */
static void ppe_test_shape_header(struct kunit *test)
{
	static const s16 overheads[] = { 18, 22, 38, 44, 0, -10, 100 };
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(5), 8);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0), wan;
	struct ppe_model *m = t->n->hw->m;
	unsigned int i, k, on, dir;
	struct ppe_test_conn *c;
	char what[48];

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(t->n, PPE_TEST_FOREIGN + 1, "vlan", &vid7, 1,
						ppe_test_net_port(t->n, 5)), 0);
	ppe_test_settled(t->n);
	for (k = 0; k < 4; k++) {
		wan = ppe_test_port_side(t, 5, 2, k & 1 ? 7 : 0, k & 2 ? 77 : 0);
		for (on = 1; on < 4; on++)
			for (i = 0; i < ARRAY_SIZE(overheads); i++) {
				struct ppe_shape_conf conf = ppe_test_shape_conf(5, 50000000, 1);
				int line, frame, want;

				snprintf(what, sizeof(what), "uplink %u, shaping %u, overhead %d",
					 k, on, overheads[i]);
				conf.overhead = overheads[i];
				for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
					if (on & BIT(dir)) {
						KUNIT_ASSERT_EQ(test, 0,
								ppe_shape_set(m->ppe, dir, &conf,
									      NULL));
						t->shaped[dir] = 5;
						t->classes[dir] = 1;
					}
				c = ppe_test_flow_new(t, &a, &wan, false, IPPROTO_UDP,
						      PPE_TEST_SNAT);
				ppe_test_flow_send(t, &c->way[0], &ppe_test_odds[0], false, false,
						   what);
				/* What is behind the Ethernet header, and the overhead */
				line = PPE_TEST_LEN + (k & 2 ? 8 : 0) + overheads[i];
				/* What the shaper sees: the frame, or that in the loop */
				frame = on & BIT(PPE_SHAPE_UP) ? t->got_len :
					ETH_HLEN + 2 * VLAN_HLEN + PPE_TEST_LEN;
				want = clamp(line - frame - ETH_FCS_LEN, 0, 31);
				KUNIT_EXPECT_EQ_MSG(test,
						    *ppe_model_entry(m, PPE_TBL_IPG_PRE_LEN, 0),
						    want, "%s", what);
				ppe_test_flow_send(t, &c->way[1], &ppe_test_odds[0], false, false,
						   what);
				ppe_test_flows_empty(t);
				t->num = 0;
				ppe_test_shape_off(t, PPE_SHAPE_DOWN);
				ppe_test_shape_off(t, PPE_SHAPE_UP);
			}
	}
	ppe_test_link_del(t->n, PPE_TEST_FOREIGN + 1);
	ppe_test_shape_done(t);
}

/* Buffers that a direction may have */
static unsigned int ppe_test_limit(struct ppe_model *m, enum ppe_shape_dir dir)
{
	struct ppe_ac_grp grp;

	ppe_unpack_ac_grp(ppe_model_entry(m, PPE_TBL_AC_GRP, dir == PPE_SHAPE_DOWN ? 3 : 2), &grp);

	return grp.limit;
}

/*
 * Memory of the switch: a lane holds 20 ms of the line or ten packets, a queue of sparse
 * flows twice that, and both at most two thirds of what the ports leave. A direction may
 * have what the other does not use, and has a share by its rate in any case. Packets
 * that are sparse for their DSCP have a quarter of the line before others, and bulk a
 * sixteenth.
 */
static void ppe_test_limits(struct kunit *test, unsigned int classes)
{
	static const u64 rates[][PPE_SHAPE_DIRS] = {
		{ 100000000, 40000000 }, { 1000000, 1000000 }, { 1000000000, 50000000 },
		{ 2000000000, 0 }, { 0, 300000000 }, { 1000000000, 1000000 },
	};
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(5), 4);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	struct ppe_model *m = t->n->hw->m;
	unsigned int i, dir, q, first, want, all = m->ppe->soc->buffers - 200, used;
	struct ppe_ac_uni uni;
	u64 sum, bps, part;

	ppe_test_flow_new(t, &a, &wan, false, IPPROTO_UDP, PPE_TEST_SNAT);
	for (i = 0; i < ARRAY_SIZE(rates); i++) {
		sum = rates[i][0] + rates[i][1];
		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
			struct ppe_shape_conf conf = ppe_test_shape_conf(5, rates[i][dir],
								    classes);

			if (!rates[i][dir]) {
				ppe_test_shape_off(t, dir);
				continue;
			}
			KUNIT_ASSERT_EQ(test, ppe_shape_set(m->ppe, dir, &conf, NULL), 0);
			t->shaped[dir] = 5;
			t->classes[dir] = classes;
		}
		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
			if (!rates[i][dir])
				continue;
			ppe_test_flow_send(t, ppe_test_shape_way(t, 0, dir), &ppe_test_odds[0],
					   false, false, "limits");
			first = round_down(m->queue, PPE_TEST_SET);
			for (q = 0; q < PPE_TEST_SET; q++) {
				want = max_t(u64, div_u64(rates[i][dir], 50 * 8 * 256), 240);
				if (q < PPE_TEST_SPARSE)
					want *= 2;
				want = min(want, all * 2 / 3);
				ppe_unpack_ac_uni(ppe_model_entry(m, PPE_TBL_AC_UNI, first + q),
						  &uni);
				KUNIT_EXPECT_EQ_MSG(test, uni.ceiling, want, "%u, %u, %u", i,
						    dir, q);
				/* It may have twice of what is left. */
				KUNIT_EXPECT_EQ(test, uni.dynamic, 1);
				KUNIT_EXPECT_EQ(test, uni.weight, 7);
				KUNIT_EXPECT_EQ(test, uni.enable, 1);
				KUNIT_EXPECT_EQ(test, uni.group, dir == PPE_SHAPE_DOWN ? 3 : 2);

				part = 0;
				if (classes > 1 && q == 1)
					part = div_u64(rates[i][dir], 4);
				else if (classes > 1 && (q == 4 || q == 5))
					part = div_u64(rates[i][dir], 16);
				/* What the host sends goes first, when nobody waits. */
				if (dir == PPE_SHAPE_UP && q >= PPE_TEST_SPARSE &&
				    !((q - PPE_TEST_SPARSE) % (classes > 1 ? 2 : 6)))
					part = 2 * rates[i][dir];
				bps = ppe_test_queue_bps(t, first + q);
				KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(bps, part),
						      "%u, %u, queue %u: %llu, not %llu", i,
						      dir, q, bps, part);
			}
			/* 150 buffers are kept for what may come. */
			for (used = 0; used <= all; used += 400) {
				unsigned int queue = 0;

				if (used && !rates[i][!dir])
					break;
				if (used) {
					ppe_test_flow_send(t, ppe_test_shape_way(t, 0, !dir),
							   &ppe_test_odds[0], false, false,
							   "limits");
					queue = m->queue;
					ppe_model_waits(m, queue, used);
				}
				want = rates[i][!dir] ? max_t(int, all - used - 150, 0) : all;
				want = max3(want, div64_u64((u64)all * rates[i][dir], sum), 100);
				/* A change of less than 50 is not worth a write. */
				KUNIT_EXPECT_TRUE_MSG(test,
						      ppe_test_wait(abs_diff(ppe_test_limit(m, dir),
									     want) < 50),
						      "%u, %u: %u, not %u, with %u of the other",
						      i, dir, ppe_test_limit(m, dir), want, used);
				if (used)
					ppe_model_waits(m, queue, -used);
			}
		}
	}
	ppe_test_shape_done(t);
}

static void ppe_test_shape_limits(struct kunit *test)
{
	ppe_test_limits(test, 1);
}

static void ppe_test_shape_limits3(struct kunit *test)
{
	ppe_test_limits(test, 3);
}

/* Take all that is left of a resource but @left, or give it back. */
static void ppe_test_hog(struct ppe_test_flows *t, enum ppe_res_id id,
			 unsigned int left, unsigned long *got)
{
	struct ppe *ppe = t->n->hw->ppe;
	unsigned int base = ppe->res[id].base, i;
	int num;

	KUNIT_ASSERT_LE(t->n->test, ppe->res[id].count, PPE_TEST_HOG);

	guard(mutex)(&ppe->conf);
	if (left == UINT_MAX) {
		for_each_set_bit(i, got, PPE_TEST_HOG)
			ppe_res_put(ppe, id, base + i, 1);
		return;
	}
	bitmap_zero(got, PPE_TEST_HOG);
	while ((num = ppe_res_get(ppe, id, 1, 1, "test")) >= 0)
		__set_bit(num - base, got);
	/* From the end, so that they are in a row */
	for (; left && !bitmap_empty(got, PPE_TEST_HOG); left--) {
		i = find_last_bit(got, PPE_TEST_HOG);
		ppe_res_put(ppe, id, base + i, 1);
		__clear_bit(i, got);
	}
}

/*
 * A flow for which there was no memory when a shaper came or went is the host's.
 * Returns how many, and brings them back.
 */
unsigned int ppe_test_shape_lost(struct ppe_test_flows *t, const char *what)
{
	unsigned int i, d, lost = 0;

	for (i = 0; i < t->num; i++)
		for (d = 0; d < 2; d++) {
			if (!t->conn[i].in[d] ||
			    !ppe_test_flow_call(t, &t->conn[i].flow->tuplehash[d].tuple,
						FLOW_CLS_STATS, NULL))
				continue;
			t->conn[i].in[d] = false;
			lost++;
			ppe_test_shape_check(t, what);
			KUNIT_EXPECT_EQ_MSG(t->n->test, ppe_test_flow_add(t, &t->conn[i], d), 0,
					    "%s", what);
		}

	return lost;
}

/* Without room for one of its parts there is no shaper, and nothing of it left. */
static void ppe_test_shape_full(struct kunit *test)
{
	static const struct {
		enum ppe_res_id id;
		u8 left;		/* one less than it takes */
	} rows[] = {
		{ PPE_RES_NODE, 0 }, { PPE_RES_DRR, 3 }, { PPE_RES_VPORT, 0 },
		{ PPE_RES_VPORT, 63 }, { PPE_RES_QUEUE, 0 }, { PPE_RES_QUEUE, 40 },
		{ PPE_RES_QUEUE, 63 }, { PPE_RES_ACL_LIST, 14 },
		{ PPE_RES_METER, 0 }, { PPE_RES_METER, 3 },
	};
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(5), 4);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	unsigned long *got = kunit_kcalloc(test, BITS_TO_LONGS(PPE_TEST_HOG), sizeof(long),
					   GFP_KERNEL);
	struct netlink_ext_ack extack = {};
	struct ppe *ppe = t->n->hw->ppe;
	struct ppe_shape_conf conf = ppe_test_shape_conf(5, 100000000, 3);
	struct ppe_test_shape_was was;
	struct ppe_test_fail fail;
	unsigned int i, dir, k, kind, way, hits, lost;
	char what[48];
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, got);
	ppe_test_shape_begin(t, &was);
	ppe_test_flow_new(t, &a, &wan, false, IPPROTO_UDP, PPE_TEST_SNAT);
	for (i = 0; i < ARRAY_SIZE(rows); i++)
		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
			snprintf(what, sizeof(what), "resource %u, direction %u", rows[i].id, dir);
			ppe_test_hog(t, rows[i].id, rows[i].left, got);
			extack._msg = NULL;
			KUNIT_EXPECT_EQ_MSG(test, ppe_shape_set(ppe, dir, &conf, &extack), -ENOSPC,
					    "%s", what);
			KUNIT_EXPECT_NOT_NULL(test, extack._msg);
			ppe_test_hog(t, rows[i].id, UINT_MAX, got);
			ppe_test_shape_end(t, &was, what);
			ppe_test_flow_check(t, what);
		}

	/* The first direction stays as it is when there is no room for the other. */
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		KUNIT_ASSERT_EQ(test, ppe_test_shape_on(t, dir, 5, 1), 0);
		ppe_test_hog(t, PPE_RES_QUEUE, 63, got);
		KUNIT_EXPECT_EQ(test, ppe_shape_set(ppe, !dir, &conf, NULL), -ENOSPC);
		ppe_test_hog(t, PPE_RES_QUEUE, UINT_MAX, got);
		ppe_test_shape_check(t, "one direction");
		ppe_test_shape_off(t, dir);
		ppe_test_shape_end(t, &was, "one direction");
	}

	/*
	 * Memory for the loop, at every place, with and without a shaper that has to
	 * change, and with and without one for the other direction. The buffers are taken
	 * many at a time, and one that cannot be mapped is not missed.
	 */
	for (way = 0; way < 4 * (PPE_TEST_MAP + 1); way++)
		for (k = 0, kind = way / 4;; k++) {
			snprintf(what, sizeof(what), "memory %u, way %u, call %u", kind, way % 4,
				 k);
			conf.classes = way & 1 ? 1 : 3;
			if (way & 1)
				KUNIT_ASSERT_EQ(test, 0,
						ppe_test_shape_on(t, PPE_SHAPE_DOWN, 5, 3));
			if (way & 2)
				KUNIT_ASSERT_EQ(test, 0, ppe_test_shape_on(t, PPE_SHAPE_UP, 5, 1));
			ppe_test_fail_start(test, &fail, kind, false, k,
					    kind == PPE_TEST_SLAB ? 1 : UINT_MAX);
			ret = ppe_shape_set(ppe, PPE_SHAPE_DOWN, &conf, NULL);
			hits = ppe_test_fail_stop(&fail);
			t->shaped[PPE_SHAPE_DOWN] = ret ? 0 : 5;
			t->classes[PPE_SHAPE_DOWN] = conf.classes;
			lost = ppe_test_shape_lost(t, what);
			ppe_test_shape_check(t, what);
			if (way & 2)
				ppe_test_shape_off(t, PPE_SHAPE_UP);
			if (!ret)
				ppe_test_shape_off(t, PPE_SHAPE_DOWN);
			ppe_test_shape_end(t, &was, what);
			if (!hits)
				break;
			/* Without a flow there is still a shaper. */
			if (ret || !lost)
				KUNIT_EXPECT_EQ_MSG(test, ret, -ENOMEM, "%s, %pS", what,
						    ppe_test_fail_place(&fail));
			if (test->status || k > 3000)
				break;
			/* A page after the other for the buffers */
			if (kind != PPE_TEST_SLAB && k > 8)
				k += 60;
		}
	ppe_test_shape_done(t);
}

/* A flow for which there is no tag or no memory for its client goes another way. */
static void ppe_test_shape_short(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(2) | BIT(5), 4);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(t, 2, 2, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	unsigned long *got = kunit_kcalloc(test, BITS_TO_LONGS(PPE_TEST_HOG), sizeof(long),
					   GFP_KERNEL);
	unsigned int dir, k, hits, queue, without = 0;
	const struct ppe_test_way *w;
	struct ppe_test_conn *c, *d;
	struct ppe_test_fail fail;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, got);
	KUNIT_ASSERT_EQ(test, ppe_test_shape_on(t, PPE_SHAPE_DOWN, 5, 1), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_shape_on(t, PPE_SHAPE_UP, 5, 1), 0);
	c = ppe_test_flow_new(t, &a, &wan, false, IPPROTO_UDP, PPE_TEST_SNAT);
	ppe_test_shape_check(t, "room");

	/* No tag: the way down stays with the host. */
	ppe_test_hog(t, PPE_RES_XLT_LOOP, 0, got);
	d = &t->conn[t->num++];
	ppe_test_connect(d, &b, &wan, false, IPPROTO_UDP, PPE_TEST_SNAT, 5);
	ppe_test_flow_fill(d);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, d, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, d, 1), -ENOSPC);
	ppe_test_hog(t, PPE_RES_XLT_LOOP, UINT_MAX, got);
	ppe_test_shape_check(t, "no tag");
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, d, 1), 0);
	ppe_test_shape_check(t, "a tag again");
	KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, d, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, d, 1), 0);

	/*
	 * No memory for the client: up its flow goes with the others, down it stays
	 * with the host, for the switch does not know where the client is.
	 */
	for (dir = 0; dir < 2; dir++)
		for (k = 0;; k++) {
			ppe_test_fail_start(test, &fail, PPE_TEST_SLAB, false, k, 1);
			ret = ppe_test_flow_add(t, d, dir);
			hits = ppe_test_fail_stop(&fail);
			without += hits && !ret;
			if (hits && ret)
				KUNIT_EXPECT_TRUE_MSG(test, ret == -ENOMEM || ret == -ENOSPC,
						      "%u, call %u: %d", dir, k, ret);
			ppe_test_shape_check(t, "no memory");
			if (!hits || test->status || k > 100)
				break;
			if (ret)
				continue;
			/* The flow that belongs to nobody is a fast one, and then not. */
			w = &d->way[dir];
			queue = ppe_test_shape_load(t, w);
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(({
				msleep(200);
				ppe_test_flow_send(t, w, &ppe_test_odds[0], false, false, "slow");
				t->n->hw->m->queue % PPE_TEST_SET < PPE_TEST_SPARSE;
			})));
			KUNIT_EXPECT_EQ(test, t->n->hw->m->queue / PPE_TEST_SET,
					queue / PPE_TEST_SET);
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, d, dir), 0);
		}
	KUNIT_EXPECT_EQ(test, without, 1);
	ppe_test_shape_check(t, "memory again");

	/* A start for which a flow has no way any more gives it to the host. */
	ppe_test_shape_off(t, PPE_SHAPE_DOWN);
	ppe_test_shape_check(t, "off");
	ppe_test_hog(t, PPE_RES_XLT_LOOP, 1, got);
	KUNIT_ASSERT_EQ(test, ppe_test_shape_on(t, PPE_SHAPE_DOWN, 5, 1), 0);
	KUNIT_EXPECT_EQ(test, !!c->in[1] + !!d->in[1], 2);
	if (ppe_test_flow_call(t, &c->flow->tuplehash[1].tuple, FLOW_CLS_STATS, NULL))
		c->in[1] = false;
	if (ppe_test_flow_call(t, &d->flow->tuplehash[1].tuple, FLOW_CLS_STATS, NULL))
		d->in[1] = false;
	KUNIT_EXPECT_EQ(test, c->in[1] + d->in[1], 1);
	ppe_test_hog(t, PPE_RES_XLT_LOOP, UINT_MAX, got);
	ppe_test_shape_check(t, "one tag for two");
	ppe_test_shape_done(t);
}

/* All bulk flows of the first client send until none of them is a sparse one. */
static void ppe_test_lanes_load(struct ppe_test_flows *t, enum ppe_shape_dir dir,
				u16 *queue)
{
	const struct ppe_test_odd load = { "of many", .len = 1400, .loss = true };
	unsigned int i, k, round, sparse;

	for (round = 0; round < 200; round++) {
		for (i = 0, sparse = 0; i < t->num; i++) {
			if (i == 2 || !t->conn[i].in[dir == PPE_SHAPE_DOWN])
				continue;
			for (k = 0; k < 4; k++)
				ppe_test_flow_send(t, ppe_test_shape_way(t, i, dir), &load, false,
						   false, "bulk");
			queue[i] = t->n->hw->m->queue;
			sparse += queue[i] % PPE_TEST_SET < PPE_TEST_SPARSE;
		}
		if (!sparse)
			return;
		msleep(20);
	}
	KUNIT_FAIL(t->n->test, "%u flows stay sparse, direction %u", sparse, dir);
}

/* They are in one set and one class, and no lane has two more than another one. */
static void ppe_test_lanes_even(struct ppe_test_flows *t, const u16 *queue,
				unsigned int spread, const char *what)
{
	unsigned int first = queue[0] - (queue[0] % PPE_TEST_SET - PPE_TEST_SPARSE) % spread;
	unsigned int i, most = 0, least = UINT_MAX, used[6] = {};
	struct kunit *test = t->n->test;

	for (i = 0; i < t->num; i++) {
		if (i == 2)
			continue;
		KUNIT_ASSERT_GE_MSG(test, queue[i], first, "%s: flow %u", what, i);
		KUNIT_ASSERT_LT_MSG(test, queue[i], first + spread, "%s: flow %u", what, i);
		used[queue[i] - first]++;
	}
	for (i = 0; i < spread; i++) {
		most = max(most, used[i]);
		least = min(least, used[i]);
	}
	KUNIT_EXPECT_LE_MSG(test, most, least + 1, "%s", what);
}

/*
 * The bulk flows of a client share its lanes, and one that comes gets the lane that
 * others have left.
 */
static void ppe_test_lanes(struct kunit *test, unsigned int classes)
{
	struct ppe_test_flows *t = ppe_test_shape_ready(test, classes, PPE_TEST_NEVER);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	unsigned int dir, i, spread = classes > 1 ? 2 : 6;
	u16 queue[8] = {}, now[8] = {};
	unsigned long gone;

	while (t->num < ARRAY_SIZE(queue))
		ppe_test_flow_new(t, &a, &wan, t->num & 1, IPPROTO_UDP,
				  t->num & 1 ? PPE_TEST_ROUTE : PPE_TEST_SNAT);
	for (dir = 0; dir < PPE_SHAPE_DIRS && !test->status; dir++) {
		unsigned int way = dir == PPE_SHAPE_DOWN;

		ppe_test_lanes_load(t, dir, queue);
		ppe_test_lanes_even(t, queue, spread, "all of them");

		for (i = 0, gone = 0; i < t->num; i++)
			if (i != 2 && queue[i] == queue[0]) {
				KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[i], way), 0);
				gone |= BIT(i);
			}
		for_each_set_bit(i, &gone, ARRAY_SIZE(queue)) {
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[i], way), 0);
			ppe_test_lanes_load(t, dir, now);
			if (i == __ffs(gone))
				KUNIT_EXPECT_EQ(test, now[i], queue[0]);
		}
		ppe_test_lanes_even(t, now, spread, "after some left");
		for (i = 0; i < t->num; i++)
			if (i != 2 && !(gone & BIT(i)))
				KUNIT_EXPECT_EQ_MSG(test, now[i], queue[i], "flow %u", i);
	}
	ppe_test_shape_done(t);
}

static void ppe_test_shape_lanes(struct kunit *test)
{
	ppe_test_lanes(test, 1);
}

static void ppe_test_shape_lanes3(struct kunit *test)
{
	ppe_test_lanes(test, 3);
}

/*
 * A new flow is seen as a bulk one with the next look at the flows, which are 100 ms
 * apart. For one that fills the queue of the sparse ones they are looked at before that,
 * and one for which there is no next hop has to stay there until there is one.
 */
static void ppe_test_shape_urge(struct kunit *test)
{
	unsigned long *got = kunit_kcalloc(test, BITS_TO_LONGS(PPE_TEST_HOG), sizeof(long),
					   GFP_KERNEL);
	const struct ppe_test_odd load = { "of many", .len = 1400, .loss = true };
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, PPE_TEST_NEVER);
	struct ppe_model *m = t->n->hw->m;
	unsigned int dir, i, k, queue, fast, slow;
	const struct ppe_test_way *w;
	unsigned long start;

	KUNIT_ASSERT_NOT_NULL(test, got);
	/* No other flow gives a next hop back. */
	for (i = 0; i < 4; i++)
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[i / 2], i & 1), 0);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		unsigned int way = dir == PPE_SHAPE_DOWN;

		w = ppe_test_shape_way(t, 2, dir);
		for (i = 0, slow = 0; i < 8; i++) {
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[2], way), 0);
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[2], way), 0);
			ppe_test_flow_send(t, w, &load, false, false, "the first one");
			queue = m->queue;
			KUNIT_EXPECT_LT(test, queue % PPE_TEST_SET, PPE_TEST_SPARSE);
			ppe_model_waits(m, queue, 30);
			for (start = jiffies; jiffies - start < HZ; usleep_range(1000, 2000)) {
				for (k = 0; k < 5; k++)
					ppe_test_flow_send(t, w, &load, false, false, "more");
				if (m->queue % PPE_TEST_SET >= PPE_TEST_SPARSE)
					break;
			}
			slow += jiffies_to_msecs(jiffies - start) > 40;
			ppe_model_waits(m, queue, -30);
		}
		/* Without that all would be this fast in one of 1500 runs. */
		KUNIT_EXPECT_LE_MSG(test, slow, 1, "direction %u", dir);

		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[2], way), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[2], way), 0);
		ppe_test_hog(t, PPE_RES_NEXTHOP, 0, got);
		for (start = jiffies; jiffies - start < HZ / 2; msleep(20)) {
			for (k = 0; k < 5; k++)
				ppe_test_flow_send(t, w, &load, false, false, "no next hop");
			KUNIT_EXPECT_LT(test, m->queue % PPE_TEST_SET, PPE_TEST_SPARSE);
		}
		ppe_test_hog(t, PPE_RES_NEXTHOP, UINT_MAX, got);
		ppe_test_shape_load(t, w);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[2], way), 0);
	}

	/* A look at the new one alone is no look at one that is known to be fast. */
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[2], 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[2], 1), 0);
	w = ppe_test_shape_way(t, 2, PPE_SHAPE_DOWN);
	fast = ppe_test_shape_load(t, w);
	w = ppe_test_shape_way(t, 2, PPE_SHAPE_UP);
	ppe_test_flow_send(t, w, &load, false, false, "the first one");
	queue = m->queue;
	ppe_model_waits(m, queue, 30);
	for (start = jiffies; jiffies - start < HZ / 4; usleep_range(1000, 2000))
		for (k = 0; k < 5; k++)
			ppe_test_flow_send(t, w, &load, false, false, "more");
	KUNIT_EXPECT_GE(test, m->queue % PPE_TEST_SET, PPE_TEST_SPARSE);
	ppe_model_waits(m, queue, -30);
	ppe_test_flow_send(t, ppe_test_shape_way(t, 2, PPE_SHAPE_DOWN), &load, false, false,
			   "the fast one");
	KUNIT_EXPECT_EQ(test, m->queue, fast);
	ppe_test_shape_done(t);
}

/*
 * A frame from outside that has the tags of the loop leaves by no port, whatever domain
 * it names and whatever else is in its tags. It is at most one with an unknown VLAN,
 * which the host gets.
 */
static void ppe_test_shape_forged(struct kunit *test)
{
	static const u8 ports[] = { 1, 2, 5 };
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, PPE_TEST_NEVER);
	u8 d[ETH_ZLEN + 2 * VLAN_HLEN] = {};
	struct vlan_ethhdr *eth = (void *)d;
	const struct ppe_test_way *w;
	unsigned int i, port, vsi, bits;
	struct ppe_model_fwd f;
	bool ok;

	eth->h_vlan_proto = htons(ETH_P_8021AD);
	eth->h_vlan_encapsulated_proto = htons(ETH_P_8021Q);
	put_unaligned_be16(ETH_P_IP, d + 20);
	d[22] = 0x45;
	/* To either client, with 40 domains and each PCP and DEI bit of both tags */
	for (i = 0; i < ARRAY_SIZE(ports) * 2 * 40 * 16; i++) {
		port = ports[i / (2 * 40 * 16)];
		w = ppe_test_shape_way(t, i / (40 * 16) & 1 ? 2 : 0, PPE_SHAPE_DOWN);
		vsi = i / 16 % 40;
		bits = i % 16;
		ether_addr_copy(eth->h_dest, w->out.to);
		eth_random_addr(eth->h_source);
		eth->h_vlan_TCI = htons((bits & 3) << 12 | 4095);
		put_unaligned_be16((bits >> 2) << 12 | vsi, d + 18);
		f = (struct ppe_model_fwd){};
		ok = ppe_test_wait(ppe_model_l2_rx(t->n->hw->m, port, d, sizeof(d),
						   PPE_HOST_RXDESC(0), &f));
		KUNIT_ASSERT_TRUE(test, ok);
		KUNIT_EXPECT_EQ_MSG(test, f.ports & ~BIT(PPE_PORT_CPU), 0,
				    "port %u to client %pM, domain %u, bits %x", port,
				    eth->h_dest, vsi, bits);
		ppe_test_hw_sync(t->n->hw);
	}
	ppe_test_shape_check(t, "after the forged ones");
	ppe_test_shape_done(t);
}

/* More frames than the loop has places, and an engine that starts anew */
static void ppe_test_shape_loop(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, PPE_TEST_NEVER);
	struct ppe_model *m = t->n->hw->m;
	unsigned int i, looped = m->looped;
	struct ppe_test_lie lie = {};

	for (i = 0; i < PPE_LOOP_SIZE + 100 && !test->status; i++)
		ppe_test_flow_send(t, ppe_test_shape_way(t, i % 3, PPE_SHAPE_DOWN),
				   &ppe_test_odds[0], false, false, "around");
	KUNIT_EXPECT_EQ(test, m->looped - looped, i);
	KUNIT_EXPECT_EQ(test, m->edma.no_buf, 0);
	ppe_test_shape_check(t, "after a turn");

	for (i = 0; i < 3; i++) {
		KUNIT_ASSERT_EQ(test, ppe_edma_restart(m->ppe, 256 << i, 512), 0);
		ppe_test_shape_check(t, "after a restart");
	}

	/* The engine stops, and what it says of the loop is of no use then. */
	for (i = 0; i < 3; i++) {
		unsigned int resets = m->edma.resets;

		m->edma.no_rx = true;
		m->edma.no_tx = true;
		ppe_model_edma_error(m, BIT(0));
		KUNIT_ASSERT_TRUE(test, ppe_test_wait(READ_ONCE(m->edma.resets) > resets &&
						      !READ_ONCE(m->ppe->edma->dead)));
		ppe_test_shape_check(t, "after an error of the engine");
	}

	/* One frame seems to be on its way for ever. */
	lie.reg = EDMA_RXDESC(PPE_LOOP_RING) + EDMA_RXDESC_PROD;
	lie.val = (ppe_rd(m->ppe, lie.reg) + 1) & (PPE_LOOP_SIZE - 1);
	ppe_test_lie(m, &lie);
	KUNIT_EXPECT_EQ(test, ppe_edma_restart(m->ppe, 512, 256), 0);
	ppe_test_lie(m, NULL);
	KUNIT_EXPECT_GT(test, lie.num, 2);
	ppe_test_shape_check(t, "after a loop that does not empty");

	/* What waits while the engine restarts goes on after that. */
	m->still = true;
	t->wires = 0;
	for (i = 0; i < 2; i++) {
		ppe_test_shape_off(t, PPE_SHAPE_UP);
		KUNIT_ASSERT_EQ(test, ppe_test_shape_on(t, PPE_SHAPE_UP, 5, 1), 0);
	}
	m->still = false;
	ppe_test_shape_check(t, "after a change of the other direction");
	ppe_test_shape_done(t);
}

struct ppe_test_busy {
	struct completion on;
	struct completion done;
};

/* The softirqs of a core wait for 100 ms. */
static int ppe_test_busy_core(void *data)
{
	struct ppe_test_busy *busy = data;

	local_bh_disable();
	complete(&busy->on);
	mdelay(100);
	complete(&busy->done);
	local_bh_enable();

	return 0;
}

static void ppe_test_busy_start(struct kunit *test, struct ppe_test_busy *busy)
{
	struct task_struct *task;

	init_completion(&busy->on);
	init_completion(&busy->done);
	task = kthread_run_on_cpu(ppe_test_busy_core, busy, cpumask_last(cpu_online_mask),
				  "ppe-busy");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	wait_for_completion(&busy->on);
}

/* The core of the timer that looks at the queues is busy with something else. */
static void ppe_test_shape_watch(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 1, PPE_TEST_NEVER);
	const struct ppe_test_way *w = ppe_test_shape_way(t, 0, PPE_SHAPE_DOWN);
	unsigned int last = cpumask_last(cpu_online_mask), queue, marks;
	struct ppe_model *m = t->n->hw->m;
	struct ppe_test_odd ect = { "with ECN", .len = 1400, .tos = INET_ECN_ECT_0 };
	unsigned long last_try = jiffies + 60 * HZ;
	unsigned int i, k, unmarked[2];
	u32 *cons = ppe_model_reg(m, EDMA_RXDESC(PPE_LOOP_RING) + EDMA_RXDESC_CONS);
	u32 *prod = ppe_model_reg(m, EDMA_RXDESC(PPE_LOOP_RING) + EDMA_RXDESC_PROD);
	struct ppe_test_busy *busy = kunit_kzalloc(test, sizeof(*busy), GFP_KERNEL);
	bool late = true, marked = true, fair;

	if (!last)
		kunit_skip(test, "needs two cores");
	KUNIT_ASSERT_NOT_NULL(test, busy);
	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(last > 1)), 0);
	queue = ppe_test_shape_load(t, w);
	ppe_model_waits(m, queue, PPE_TEST_LONG);
	do {
		for (i = 0, fair = true; i < ARRAY_SIZE(unmarked); i++) {
			marks = ppe_test_shape_tells(t, PPE_SHAPE_DOWN);
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(({
				ppe_test_shape_feed(t, w);
				ppe_test_shape_tells(t, PPE_SHAPE_DOWN) > marks + 1;
			})));
			ect.ce = true;
			t->unmarked = 0;
			ppe_test_stood();
			for (k = 0; k < 20; k++)
				ppe_test_flow_send(t, w, &ect, false, false,
						   i ? "at work again" : "at work");
			/* Without a look at the queues for 5 ms no packet is marked. */
			fair &= ppe_test_stood() < 4000;
			unmarked[i] = t->unmarked;
			t->unmarked = 0;
			if (i)
				break;

			ppe_test_busy_start(test, busy);
			/* The other timer has 5 ms, and has to come twice. */
			mdelay(30);
			ppe_test_flow_send(t, w, &ect, false, false, "with a busy core");
			marked = !t->unmarked;
			while (!completion_done(&busy->done) &&
			       READ_ONCE(*cons) != READ_ONCE(*prod))
				cpu_relax();
			late = completion_done(&busy->done);
			fair &= ppe_test_stood() < PPE_TEST_STOOD;
			wait_for_completion(&busy->done);
		}
	} while (!fair && time_before(jiffies, last_try));
	ppe_model_waits(m, queue, -PPE_TEST_LONG);
	ppe_test_shape_done(t);
	if (!fair)
		kunit_skip(test, "the guest stood still for a minute");
	KUNIT_EXPECT_LT(test, unmarked[0], 5);
	KUNIT_EXPECT_FALSE(test, marked);
	KUNIT_EXPECT_FALSE(test, late);
	KUNIT_EXPECT_LT(test, unmarked[1], 5);
}

/* Queues that do not empty, which a stop does not wait for forever */
static void ppe_test_shape_stuck(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(5), 4);
	struct ppe_shape_conf conf = ppe_test_shape_conf(5, 10000000, 1);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side wan = ppe_test_port_side(t, 5, 3, 0, 0);
	struct ppe_model *m = t->n->hw->m;
	struct ppe_test_shape_was was;
	unsigned int dir, queue;

	ppe_test_shape_begin(t, &was);
	ppe_test_flow_new(t, &a, &wan, false, IPPROTO_UDP, PPE_TEST_SNAT);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		KUNIT_ASSERT_EQ(test, ppe_shape_set(m->ppe, dir, &conf, NULL), 0);
		t->shaped[dir] = 5;
		t->classes[dir] = 1;
		queue = ppe_test_shape_load(t, ppe_test_shape_way(t, 0, dir));
		ppe_model_waits(m, queue, 20);
		ppe_test_shape_off(t, dir);
		KUNIT_EXPECT_EQ(test, *ppe_model_entry(m, PPE_TBL_AC_UNI_CNT, queue), 0);
		ppe_test_shape_end(t, &was, "stuck");
		ppe_test_flow_check(t, "stuck");
	}
	ppe_test_shape_done(t);
}

/* What debugfs says of it */
static void ppe_test_shape_show(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_shape_ready(test, 3, PPE_TEST_NEVER);
	struct seq_file s = { .size = 4 * PAGE_SIZE };
	char want[160];
	unsigned int dir, i, n;
	const char *at;

	s.buf = kunit_kzalloc(test, s.size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s.buf);
	ppe_test_shape_load(t, ppe_test_shape_way(t, 0, PPE_SHAPE_DOWN));
	ppe_shape_show(t->n->hw->ppe, &s);
	KUNIT_ASSERT_FALSE(test, seq_has_overflowed(&s));
	KUNIT_EXPECT_TRUE_MSG(test, strstarts(s.buf, "ticks "), "%s", s.buf);
	KUNIT_EXPECT_NOT_NULL(test, strstr(s.buf, ", header 14, "));
	KUNIT_EXPECT_NOT_NULL(test, strstr(s.buf, "\ndown: rate 10000000, told "));
	KUNIT_EXPECT_NOT_NULL(test, strstr(s.buf, "\nup: rate 10000000, told "));
	for (at = s.buf, n = 0; (at = strstr(at, "\n  set ")); at++)
		n++;
	KUNIT_EXPECT_EQ(test, n, 16);
	for (at = s.buf, n = 0; (at = strstr(at, "\n  class ")); at++)
		n++;
	KUNIT_EXPECT_EQ(test, n, 8);
	KUNIT_EXPECT_NOT_NULL(test, strstr(s.buf, "\n  class 3: told 0, marks 0, drops 0, peak "));
	KUNIT_EXPECT_NOT_NULL(test, strstr(s.buf,
					   ", client no, waiting 0, drops 0, delays 0 0 0 0 us\n"));
	for (i = 0; i < 2; i++) {
		snprintf(want, sizeof(want), "\nclient %pM: flows %u, down set ",
			 t->conn[i ? 2 : 0].way[0].in.from, i ? 2 : 4);
		KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(s.buf, want), "%s in %s", want, s.buf);
	}
	KUNIT_EXPECT_NOT_NULL(test, strstr(s.buf, ", down set 1 bulk 1, up set "));
	KUNIT_EXPECT_NOT_NULL(test, strstr(s.buf, ", up set 0 bulk 0\n"));

	/* Only what is shaped is shown. */
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		ppe_test_shape_off(t, dir);
		s.count = 0;
		memset(s.buf, 0, s.size);
		ppe_shape_show(t->n->hw->ppe, &s);
		KUNIT_EXPECT_NULL(test, strstr(s.buf, dir ? "\nup: " : "\ndown: "));
		KUNIT_EXPECT_EQ(test, !!strstr(s.buf, "\nup: "), !dir);
	}
	KUNIT_EXPECT_NULL(test, strstr(s.buf, "client"));
	ppe_test_shape_done(t);
}

static struct kunit_case ppe_test_shape_cases[] = {
	PPE_TEST_CASE(ppe_test_shape_flows),
	PPE_TEST_CASE(ppe_test_shape_sessions),
	PPE_TEST_CASE(ppe_test_shape_marks),
	PPE_TEST_CASE(ppe_test_shape_marks_wifi),
	PPE_TEST_CASE(ppe_test_shape_steady),
	PPE_TEST_CASE(ppe_test_shape_losses),
	PPE_TEST_CASE(ppe_test_shape_losses_wifi),
	PPE_TEST_CASE(ppe_test_shape_gentle),
	PPE_TEST_CASE(ppe_test_shape_fast),
	PPE_TEST_CASE(ppe_test_shape_told),
	PPE_TEST_CASE(ppe_test_shape_both),
	PPE_TEST_CASE(ppe_test_shape_both_wifi),
	PPE_TEST_CASE(ppe_test_shape_both_mixed),
	PPE_TEST_CASE(ppe_test_shape_next),
	PPE_TEST_CASE(ppe_test_shape_next3),
	PPE_TEST_CASE(ppe_test_shape_next3_wifi),
	PPE_TEST_CASE(ppe_test_shape_any),
	PPE_TEST_CASE(ppe_test_shape_any3),
	PPE_TEST_CASE(ppe_test_shape_air),
	PPE_TEST_CASE(ppe_test_shape_air_two),
	PPE_TEST_CASE(ppe_test_shape_many),
	PPE_TEST_CASE(ppe_test_shape_twice),
	PPE_TEST_CASE(ppe_test_shape_idle),
	PPE_TEST_CASE(ppe_test_shape_odd),
	PPE_TEST_CASE(ppe_test_shape_turns),
	PPE_TEST_CASE(ppe_test_shape_turns3),
	PPE_TEST_CASE(ppe_test_shape_classes),
	PPE_TEST_CASE(ppe_test_shape_kept),
	PPE_TEST_CASE(ppe_test_shape_kept3),
	PPE_TEST_CASE(ppe_test_shape_kept3_wifi),
	PPE_TEST_CASE(ppe_test_shape_mixed),
	PPE_TEST_CASE(ppe_test_shape_joins),
	PPE_TEST_CASE(ppe_test_shape_packets),
	PPE_TEST_CASE(ppe_test_shape_apart),
	PPE_TEST_CASE(ppe_test_shape_begins),
	PPE_TEST_CASE(ppe_test_shape_host),
	PPE_TEST_CASE(ppe_test_shape_host3),
	PPE_TEST_CASE(ppe_test_shape_longest),
	PPE_TEST_CASE(ppe_test_shape_clients),
	PPE_TEST_CASE(ppe_test_shape_rates),
	PPE_TEST_CASE(ppe_test_shape_header),
	PPE_TEST_CASE(ppe_test_shape_limits),
	PPE_TEST_CASE(ppe_test_shape_limits3),
	PPE_TEST_CASE(ppe_test_shape_full),
	PPE_TEST_CASE(ppe_test_shape_short),
	PPE_TEST_CASE(ppe_test_shape_lanes),
	PPE_TEST_CASE(ppe_test_shape_lanes3),
	PPE_TEST_CASE(ppe_test_shape_urge),
	PPE_TEST_CASE(ppe_test_shape_forged),
	PPE_TEST_CASE(ppe_test_shape_loop),
	PPE_TEST_CASE(ppe_test_shape_watch),
	PPE_TEST_CASE(ppe_test_shape_stuck),
	PPE_TEST_CASE(ppe_test_shape_show),
	PPE_TEST_CASE(ppe_test_shape_readdressed),
	{}
};

static struct kunit_suite ppe_test_shape_suite = {
	.name = "qcom-ppe-v1-shape",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_shape_cases,
};

kunit_test_suite(ppe_test_shape_suite);
