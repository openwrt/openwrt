// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * tc on the ports and on ppe-in0 as a user configures it: over netlink, with the
 * kernel's own cake, matchall and mirred. What the switch takes over it does like
 * cake, and what it refuses stays with the kernel.
 */

#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/kthread.h>
#include <linux/prandom.h>
#include <linux/rtnetlink.h>
#include <net/bonding.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>
#include <net/pkt_sched.h>

#include "ppe_edma.h"
#include "ppe_tc.h"
#include "ppe_test_shape.h"

/* The uplink, and a port that somebody could take for one */
#define PPE_TEST_WAN		5
#define PPE_TEST_ALT		2

/* tc counts in bytes per second. */
#define PPE_TEST_RATE(_mbit)	PPE_TEST_U64(TCA_CAKE_BASE_RATE64, (_mbit) * 125000ULL)

/* Where a frame for the host goes */
enum ppe_test_host {
	PPE_TEST_DIRECT,
	PPE_TEST_THROUGH,		/* by way of ppe-in0 */
	PPE_TEST_NOWHERE,
};

/**
 * struct ppe_test_tc - ports with tc
 * @t: connections from port 1 to the uplink and to the other port
 * @n: the ports
 * @in: ppe-in0
 * @was: what the shaper had of the switch at the start
 * @up: sees the frames that the stack gets
 * @late: see packets that have passed the ingress hook, as those from ppe-in0 do
 * @got: how many frames the stack got
 * @got_num: number of the last one
 * @got_dev: device it came from
 * @num: number of the last frame for the host
 * @handle: number of the last qdisc
 * @root: ports with a qdisc that somebody has put at their root
 * @rule: port whose frames the driver has been told to redirect, 0 for none
 * @off: ports that do not offload
 * @soft: ports with a rule that the kernel carries out, for the way in and the way out
 * @ops: changes since the last look at the flows
 * @kept: way in and way out that were kept in software then
 * @unsure: something failed, and flows can be in software for that
 */
struct ppe_test_tc {
	struct ppe_test_flows *t;
	struct ppe_test_net *n;
	struct net_device *in;
	struct ppe_test_shape_was was;
	struct packet_type up;
	struct packet_type late[2];
	atomic_t got;
	u32 got_num;
	const struct net_device *got_dev;
	u32 num;
	u32 handle;
	u8 root;
	u8 rule;
	u8 off;
	u8 soft[2];
	unsigned int ops;
	u8 kept[2];
	bool unsure;
};

static void ppe_test_tc_is(struct ppe_test_tc *c, unsigned int down, unsigned int up,
			   const char *what);

static int ppe_test_tc_rcv(struct sk_buff *skb, struct net_device *dev,
			   struct packet_type *pt, struct net_device *orig)
{
	struct ppe_test_tc *c = pt->af_packet_priv;

	WRITE_ONCE(c->got_num, get_unaligned((u32 *)skb->data));
	WRITE_ONCE(c->got_dev, dev);
	atomic_inc(&c->got);
	consume_skb(skb);

	return NET_RX_SUCCESS;
}

static int ppe_test_tc_routed(struct sk_buff *skb, struct net_device *dev,
			      struct packet_type *pt, struct net_device *orig)
{
	struct ppe_test_flows *t = pt->af_packet_priv;

	if (ppe_test_flow_ours(t, skb))
		ppe_test_flow_arrived(t, skb);
	consume_skb(skb);

	return NET_RX_SUCCESS;
}

static void ppe_test_tc_free(void *data)
{
	struct ppe_test_tc *c = data;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(c->late); i++)
		dev_remove_pack(&c->late[i]);
	dev_remove_pack(&c->up);
}

static struct ppe_test_tc *ppe_test_tc_start(struct kunit *test)
{
	struct ppe_test_tc *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	struct ppe_test_side lan, wan, alt;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, c);
	c->t = ppe_test_flows_ports(test, BIT(1) | BIT(PPE_TEST_ALT) | BIT(PPE_TEST_WAN), 4);
	c->n = c->t->n;
	rtnl_lock();
	c->in = __dev_get_by_name(&init_net, "ppe-in0");
	if (c->in)
		ppe_test_quiet(c->in);
	rtnl_unlock();
	KUNIT_ASSERT_NOT_NULL(test, c->in);
	KUNIT_ASSERT_EQ(test, ppe_test_updown(c->n, c->in, true), 0);
	c->up.type = htons(PPE_TEST_ETYPE);
	c->up.func = ppe_test_tc_rcv;
	c->up.af_packet_priv = c;
	for (i = 0; i < ARRAY_SIZE(c->late); i++) {
		c->late[i].type = htons(i ? ETH_P_IPV6 : ETH_P_IP);
		c->late[i].func = ppe_test_tc_routed;
		c->late[i].af_packet_priv = c->t;
		dev_add_pack(&c->late[i]);
	}
	dev_add_pack(&c->up);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ppe_test_tc_free, c), 0);

	ppe_test_shape_begin(c->t, &c->was);
	lan = ppe_test_port_side(c->t, 1, 1, 0, 0);
	alt = ppe_test_port_side(c->t, PPE_TEST_ALT, 2, 0, 0);
	wan = ppe_test_port_side(c->t, PPE_TEST_WAN, 3, 0, 0);
	ppe_test_flow_new(c->t, &lan, &wan, false, IPPROTO_TCP, PPE_TEST_SNAT);
	ppe_test_flow_new(c->t, &lan, &alt, true, IPPROTO_UDP, PPE_TEST_ROUTE);

	return c;
}

static void ppe_test_tc_stop(struct ppe_test_tc *c)
{
	ppe_test_tc_is(c, 0, 0, "the end");
	KUNIT_EXPECT_EQ(c->n->test, ppe_test_updown(c->n, c->in, false), 0);
	ppe_test_shape_end(c->t, &c->was, "the end");
	kunit_release_action(c->n->test, ppe_test_tc_free, c);
	ppe_test_flows_stop(c->t);
}

static struct net_device *ppe_test_tc_dev(struct ppe_test_tc *c, unsigned int port)
{
	return port ? ppe_test_net_port(c->n, port) : c->in;
}

/*
 * Give a device a cake, or change the one that it has. Without @more it is one that
 * the switch does. Port 0 is ppe-in0.
 */
static int ppe_test_cake(struct ppe_test_tc *c, unsigned int port, bool fresh,
			 const struct ppe_test_attr *more)
{
	static const struct ppe_test_attr base[] = {
		PPE_TEST_RATE(100),
		PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, CAKE_DIFFSERV_BESTEFFORT),
		PPE_TEST_U32(TCA_CAKE_FLOW_MODE, CAKE_FLOW_TRIPLE),
		PPE_TEST_U32(TCA_CAKE_ATM, CAKE_ATM_NONE),
		PPE_TEST_U32(TCA_CAKE_ACK_FILTER, CAKE_ACK_NONE),
		PPE_TEST_U32(TCA_CAKE_RTT, 100000),
		PPE_TEST_U32(TCA_CAKE_TARGET, 5000),
		PPE_TEST_U32(TCA_CAKE_AUTORATE, 0),
		PPE_TEST_U32(TCA_CAKE_FWMARK, 0),
		PPE_TEST_U32(TCA_CAKE_WASH, 0),
		PPE_TEST_U32(TCA_CAKE_MPU, 0),
		PPE_TEST_U32(TCA_CAKE_OVERHEAD, 0),
	};
	struct ppe_test_attr attr[ARRAY_SIZE(base) + 4];
	unsigned int num = ARRAY_SIZE(base);
	int ret;

	memcpy(attr, base, sizeof(base));
	for (; more && more->type; more++)
		attr[num++] = *more;
	if (fresh)
		c->handle += 0x10000;

	ret = ppe_test_qdisc(c->n, ppe_test_tc_dev(c, port), TC_H_ROOT,
			     fresh ? c->handle : 0, "cake", 0, attr, num,
			     fresh ? NLM_F_CREATE | NLM_F_REPLACE : 0);
	if (!ret)
		c->root |= BIT(port);
	c->ops++;

	return ret;
}

static int ppe_test_cake_del(struct ppe_test_tc *c, unsigned int port)
{
	c->root &= ~BIT(port);
	c->ops++;

	return ppe_test_qdisc_del(c->n, ppe_test_tc_dev(c, port), TC_H_ROOT);
}

/* Room for rules */
static int ppe_test_clsact(struct ppe_test_tc *c, unsigned int port, u32 block)
{
	return ppe_test_qdisc(c->n, ppe_test_tc_dev(c, port), TC_H_CLSACT,
			      TC_H_MAKE(TC_H_CLSACT, 0), "clsact", block, NULL, 0,
			      NLM_F_CREATE | NLM_F_EXCL);
}

static int ppe_test_clsact_del(struct ppe_test_tc *c, unsigned int port)
{
	if (c->rule == port)
		c->rule = 0;
	c->soft[0] &= ~BIT(port);
	c->soft[1] &= ~BIT(port);
	c->ops++;

	return ppe_test_qdisc_del(c->n, ppe_test_tc_dev(c, port), TC_H_CLSACT);
}

/* What a port receives is redirected to ppe-in0, by the switch's driver only or by tc. */
static int ppe_test_redirect(struct ppe_test_tc *c, unsigned int port, bool hw, bool add)
{
	const struct ppe_test_rule r = {
		.dev = ppe_test_tc_dev(c, port),
		.flags = hw ? TCA_CLS_FLAGS_SKIP_SW : 0,
		.to = c->in,
	};
	int ret = ppe_test_rule(c->n, &r, add);

	if (!ret && add && !c->rule && !(c->off & BIT(port)))
		c->rule = port;
	else if (!ret && add)
		c->soft[0] |= BIT(port);
	else if (!ret && c->rule == port)
		c->rule = 0;
	else if (!ret)
		c->soft[0] &= ~BIT(port);
	/* The driver hears of one that it has refused and then that it is gone. */
	c->ops += ret ? 2 : 1;

	return ret;
}

/* Turn the offloads of tc on or off. Returns whether that is so now. */
static bool ppe_test_tc_hw(struct ppe_test_tc *c, unsigned int port, bool on)
{
	bool ok = ppe_test_hw_tc(ppe_test_tc_dev(c, port), on);

	if (ok)
		c->off = (c->off & ~BIT(port)) | (on ? 0 : BIT(port));
	c->ops++;

	return ok;
}

/* A frame for the host gets there once, from its port, and passes ppe-in0 if it should. */
static void ppe_test_tc_host(struct ppe_test_tc *c, unsigned int port,
			     enum ppe_test_host how, const char *what)
{
	struct kunit *test = c->n->test;
	struct rtnl_link_stats64 was, is;
	struct ppe_model_fwd f = {};
	u8 d[ETH_ZLEN] = {};
	struct ethhdr *eth = (struct ethhdr *)d;

	dev_get_stats(c->in, &was);
	atomic_set(&c->got, 0);
	c->num++;
	ether_addr_copy(eth->h_dest, ppe_test_tc_dev(c, port)->dev_addr);
	eth->h_source[0] = 2;
	eth->h_source[5] = port;
	eth->h_proto = htons(PPE_TEST_ETYPE);
	put_unaligned(c->num, (u32 *)(eth + 1));
	KUNIT_ASSERT_TRUE(test, ppe_test_wait(ppe_model_l2_rx(c->n->hw->m, port, d, sizeof(d),
							      PPE_HOST_RXDESC(0), &f)));
	ppe_test_hw_sync(c->n->hw);
	/* Cake may have it for a moment. */
	KUNIT_EXPECT_TRUE_MSG(test, how == PPE_TEST_NOWHERE ||
			      ppe_test_wait(atomic_read(&c->got)), "%s: port %u", what, port);
	ppe_test_hw_sync(c->n->hw);
	KUNIT_EXPECT_EQ_MSG(test, atomic_read(&c->got), how != PPE_TEST_NOWHERE,
			    "%s: port %u", what, port);
	if (how != PPE_TEST_NOWHERE) {
		KUNIT_EXPECT_EQ_MSG(test, c->got_num, c->num, "%s", what);
		KUNIT_EXPECT_PTR_EQ_MSG(test, c->got_dev, ppe_test_tc_dev(c, port), "%s", what);
	}
	dev_get_stats(c->in, &is);
	KUNIT_EXPECT_EQ_MSG(test, is.tx_packets - was.tx_packets, how == PPE_TEST_THROUGH,
			    "%s: port %u", what, port);
	KUNIT_EXPECT_EQ_MSG(test, is.rx_packets - was.rx_packets, how == PPE_TEST_THROUGH,
			    "%s: port %u", what, port);
}

/*
 * A qdisc or a rule that the switch does not do itself has to see the packets: nothing
 * that passes it on its way in or out is in the switch. All others can be, and one that
 * was is still there.
 */
static void ppe_test_tc_flows(struct ppe_test_tc *c, const char *what)
{
	struct ppe_test_flows *t = c->t;
	struct kunit *test = c->n->test;
	unsigned int i, d;
	u8 kept[2];

	kept[0] = (c->off & ~BIT(0)) | (t->shaped[PPE_SHAPE_DOWN] ? 0 : BIT(c->rule));
	kept[1] = (c->off | c->root) & ~BIT(0);
	kept[1] &= ~BIT(t->shaped[PPE_SHAPE_UP]);
	kept[0] |= c->soft[0];
	kept[1] |= c->soft[1];
	kept[0] &= ~BIT(0);
	for (i = 0; i < t->num; i++)
		for (d = 0; d < 2; d++) {
			struct ppe_test_conn *n = &t->conn[i];
			const struct ppe_test_way *w = &n->way[d];
			bool soft = kept[0] & BIT(w->port) || kept[1] & w->ports;
			bool was = c->kept[0] & BIT(w->port) || c->kept[1] & w->ports;
			bool in = !ppe_test_flow_call(t, &n->flow->tuplehash[d].tuple,
						      FLOW_CLS_STATS, NULL);

			if (c->unsure) {
				n->in[d] = in || !ppe_test_flow_add(t, n, d);
				continue;
			}
			if (soft || (c->ops < 2 && !was))
				KUNIT_EXPECT_EQ_MSG(test, in, !soft, "%s: port %u to %x",
						    what, w->port, w->ports);
			n->in[d] = in;
			if (in)
				continue;
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, n, d),
					    soft ? -EOPNOTSUPP : 0, "%s: port %u to %x",
					    what, w->port, w->ports);
		}
	memcpy(c->kept, kept, sizeof(kept));
	c->ops = 0;
}

/*
 * What the switch shapes: what arrives at @down and what leaves by @up, 0 for
 * nothing. The kernel says the same about its qdiscs.
 */
static void ppe_test_tc_is(struct ppe_test_tc *c, unsigned int down, unsigned int up,
			   const char *what)
{
	struct kunit *test = c->n->test;
	unsigned int i;

	c->t->shaped[PPE_SHAPE_DOWN] = down;
	c->t->shaped[PPE_SHAPE_UP] = up;
	ppe_test_tc_flows(c, what);
	ppe_test_shape_check(c->t, what);
	if (!down && !up)
		ppe_test_shape_end(c->t, &c->was, what);
	for (i = 1; i < PPE_PORTS; i++) {
		if (!(c->n->on & BIT(i)))
			continue;
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_qdisc_get(c->n, ppe_test_tc_dev(c, i)).offload,
				    i == up, "%s: port %u", what, i);
		KUNIT_EXPECT_EQ_MSG(test, !!ppe_test_port_bps(c->t, i), i == up,
				    "%s: port %u", what, i);
	}
	KUNIT_EXPECT_EQ_MSG(test, ppe_test_qdisc_get(c->n, c->in).offload, !!down, "%s", what);
}

static u32 ppe_test_tc_marks(struct ppe_test_tc *c, const struct net_device *dev)
{
	return ppe_test_qdisc_get(c->n, dev).tin[0].marks;
}

static u32 ppe_test_tc_drops(struct ppe_test_tc *c, const struct net_device *dev)
{
	return ppe_test_qdisc_get(c->n, dev).drops;
}

static u32 ppe_test_tc_backlog(struct ppe_test_tc *c, const struct net_device *dev)
{
	return ppe_test_qdisc_get(c->n, dev).backlog;
}

/* Cases */

/* Everything that cake can be told, on the way up */
static void ppe_test_tc_up(struct kunit *test)
{
	static const char rate[] = "the switch needs a fixed bandwidth";
	static const char atm[] = "the switch does not count ATM cells";
	static const char share[] = "the switch shares by host and flow";
	static const char more[] = "the switch has no ack-filter, wash or fwmark";
	static const char tins[] = "the switch has diffserv3, diffserv4 and besteffort";
	static const char none[] = "the switch shapes to 64 kbit/s up to 10 Gbit/s";
	static const char mpu[] = "the switch has no larger mpu than the shortest frame";
	static const struct {
		struct ppe_test_attr attr[3];
		const char *why;		/* NULL: the switch does it */
		unsigned int mbit;		/* 0: 100 */
	} rows[] = {
		{ { PPE_TEST_RATE(0) }, rate },
		{ { PPE_TEST_RATE(20) }, NULL, 20 },
		{ { PPE_TEST_U32(TCA_CAKE_AUTORATE, 1) }, rate },
		{ { PPE_TEST_RATE(940) }, NULL, 940 },
		{ { PPE_TEST_U32(TCA_CAKE_ATM, CAKE_ATM_ATM) }, atm },
		{ { PPE_TEST_U32(TCA_CAKE_OVERHEAD, 40) } },
		{ { PPE_TEST_U32(TCA_CAKE_ATM, CAKE_ATM_PTM) }, atm },
		{ { PPE_TEST_U32(TCA_CAKE_FLOW_MODE, CAKE_FLOW_DUAL_SRC) } },
		{ { PPE_TEST_U32(TCA_CAKE_FLOW_MODE, CAKE_FLOW_NONE) }, share },
		{ { PPE_TEST_U32(TCA_CAKE_FLOW_MODE, CAKE_FLOW_DUAL_DST) } },
		{ { PPE_TEST_U32(TCA_CAKE_FLOW_MODE, CAKE_FLOW_SRC_IP) }, share },
		{ { PPE_TEST_U32(TCA_CAKE_NAT, 1) } },
		{ { PPE_TEST_U32(TCA_CAKE_FLOW_MODE, CAKE_FLOW_DST_IP) }, share },
		{ { PPE_TEST_U32(TCA_CAKE_INGRESS, 1) } },
		{ { PPE_TEST_U32(TCA_CAKE_FLOW_MODE, CAKE_FLOW_HOSTS) }, share },
		{ { PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, CAKE_DIFFSERV_DIFFSERV3) } },
		{ { PPE_TEST_U32(TCA_CAKE_FLOW_MODE, CAKE_FLOW_FLOWS) }, share },
		{ { PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, CAKE_DIFFSERV_DIFFSERV4) } },
		{ { PPE_TEST_U32(TCA_CAKE_ACK_FILTER, CAKE_ACK_FILTER) }, more },
		{ { PPE_TEST_U32(TCA_CAKE_ACK_FILTER, CAKE_ACK_AGGRESSIVE) }, more },
		{ { PPE_TEST_U32(TCA_CAKE_WASH, 1) }, more },
		{ { PPE_TEST_U32(TCA_CAKE_FWMARK, 0xff) }, more },
		{ { PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, CAKE_DIFFSERV_DIFFSERV8) }, tins },
		{ { PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, CAKE_DIFFSERV_PRECEDENCE) }, tins },
		{ { PPE_TEST_RATE(100000000) }, none },
		/* 46 bytes are the least behind an Ethernet header. */
		{ { PPE_TEST_U32(TCA_CAKE_MPU, 46) } },
		{ { PPE_TEST_U32(TCA_CAKE_MPU, 47) }, mpu },
		{ { PPE_TEST_U32(TCA_CAKE_MPU, 84), PPE_TEST_U32(TCA_CAKE_OVERHEAD, 38) } },
		{ { PPE_TEST_U32(TCA_CAKE_MPU, 85), PPE_TEST_U32(TCA_CAKE_OVERHEAD, 38) }, mpu },
	};
	/* The Ethernet header is a part of the length then. */
	const struct ppe_test_attr raw[] = {
		PPE_TEST_U32(TCA_CAKE_RAW, 0), PPE_TEST_U32(TCA_CAKE_MPU, 60),
	};
	const struct ppe_test_attr more_raw[] = {
		PPE_TEST_U32(TCA_CAKE_RAW, 0), PPE_TEST_U32(TCA_CAKE_MPU, 61),
	};
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	struct net_device *wan = ppe_test_tc_dev(c, PPE_TEST_WAN);
	unsigned int i, k;
	char what[48];

	KUNIT_ASSERT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, true, NULL), 0);
	KUNIT_EXPECT_STREQ(test, c->n->why, "");
	ppe_test_tc_is(c, 0, PPE_TEST_WAN, "a cake");
	/* The answer is the same for a new one and for a change. */
	for (k = 0; k < 2; k++)
		for (i = 0; i < ARRAY_SIZE(rows); i++) {
			snprintf(what, sizeof(what), "%s %u", k ? "a new cake" : "change", i);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_cake(c, PPE_TEST_WAN, k, rows[i].attr),
					    0, "%s", what);
			KUNIT_EXPECT_STREQ_MSG(test, c->n->why, rows[i].why ?: "", "%s", what);
			c->t->classes[PPE_SHAPE_UP] = 1;
			ppe_test_tc_is(c, 0, rows[i].why ? 0 : PPE_TEST_WAN, what);
			if (rows[i].why)
				continue;
			KUNIT_EXPECT_TRUE_MSG(test,
					      ppe_test_near(ppe_test_port_bps(c->t, PPE_TEST_WAN),
							    (rows[i].mbit ?: 100) * 1000000ULL),
					      "%s: %llu", what,
					      ppe_test_port_bps(c->t, PPE_TEST_WAN));
		}
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, false, NULL), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_qdisc(c->n, wan, TC_H_ROOT, 0, "cake", 0, raw,
					     ARRAY_SIZE(raw), 0), 0);
	KUNIT_EXPECT_STREQ(test, c->n->why, "");
	ppe_test_tc_is(c, 0, PPE_TEST_WAN, "raw");
	KUNIT_EXPECT_EQ(test, ppe_test_qdisc(c->n, wan, TC_H_ROOT, 0, "cake", 0, more_raw,
					     ARRAY_SIZE(more_raw), 0), 0);
	KUNIT_EXPECT_STREQ(test, c->n->why, mpu);
	ppe_test_tc_is(c, 0, 0, "raw with a larger mpu");
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_WAN), 0);
	ppe_test_tc_is(c, 0, 0, "no cake");
	ppe_test_tc_stop(c);
}

/*
 * One port is shaped at a time. One that was refused has no part in it, and any other
 * qdisc is not the switch's.
 */
static void ppe_test_tc_ports(struct kunit *test)
{
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	struct net_device *wan = ppe_test_tc_dev(c, PPE_TEST_WAN);
	const struct ppe_test_attr rate = PPE_TEST_RATE(100);

	KUNIT_ASSERT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, true, NULL), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, PPE_TEST_ALT, true, NULL), 0);
	KUNIT_EXPECT_STREQ(test, c->n->why, "another port is shaped already");
	ppe_test_tc_is(c, 0, PPE_TEST_WAN, "two ports");
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_ALT), 0);
	ppe_test_tc_is(c, 0, PPE_TEST_WAN, "the second one is gone");
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, PPE_TEST_ALT, true, NULL), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_WAN), 0);
	ppe_test_tc_is(c, 0, 0, "the first one is gone");
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, PPE_TEST_ALT, false, NULL), 0);
	KUNIT_EXPECT_STREQ(test, c->n->why, "");
	ppe_test_tc_is(c, 0, PPE_TEST_ALT, "asked again");
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_ALT), 0);
	ppe_test_tc_is(c, 0, 0, "none");

	/* What arrives at one port and what leaves by another one */
	KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_WAN, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, true, true), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, true, NULL), 0);
	ppe_test_tc_is(c, PPE_TEST_WAN, 0, "down");
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, PPE_TEST_ALT, true, NULL), 0);
	KUNIT_EXPECT_STREQ(test, c->n->why, "another port is shaped already");
	ppe_test_tc_is(c, PPE_TEST_WAN, 0, "down, and up on another port");
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, true, NULL), 0);
	KUNIT_EXPECT_STREQ(test, c->n->why, "");
	ppe_test_tc_is(c, PPE_TEST_WAN, PPE_TEST_WAN, "up on the uplink after all");
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_ALT), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_WAN), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_clsact_del(c, PPE_TEST_WAN), 0);
	ppe_test_tc_is(c, 0, 0, "none again");

	/* A cake below another qdisc has only a part of the port. */
	KUNIT_ASSERT_EQ(test, ppe_test_qdisc(c->n, wan, TC_H_ROOT, 0x7770000, "mq", 0, NULL, 0,
					     NLM_F_CREATE | NLM_F_REPLACE), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_qdisc(c->n, wan, 0x7770001, 0x7780000, "cake", 0, &rate,
					     1, NLM_F_CREATE | NLM_F_REPLACE), 0);
	KUNIT_EXPECT_STREQ(test, c->n->why, "the switch takes over a root qdisc");
	c->root |= BIT(PPE_TEST_WAN);
	c->ops += 2;
	ppe_test_tc_is(c, 0, 0, "a cake for one queue");
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_WAN), 0);
	ppe_test_tc_is(c, 0, 0, "the qdisc of a port");
	ppe_test_tc_stop(c);
}

/*
 * ppe-in0 with its cake and the rule that sends frames there, in every order, with
 * and without a cake on the way up
 */
static void ppe_test_tc_in(struct kunit *test)
{
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	unsigned int i, up, hw;
	enum ppe_test_host how;
	char what[64];

	KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_WAN, 0), 0);
	for (i = 0; i < 16; i++) {
		up = i & 1 ? PPE_TEST_WAN : 0;
		hw = i & 2;
		how = PPE_TEST_THROUGH;
		if (up)
			KUNIT_EXPECT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, true, NULL), 0);
		snprintf(what, sizeof(what), "order %u, the first one", i);
		if (i & 4) {
			KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, true, NULL), 0);
			ppe_test_tc_host(c, PPE_TEST_WAN, PPE_TEST_DIRECT, what);
			ppe_test_tc_is(c, 0, up, what);
			KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, hw, true), 0);
		} else {
			KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, hw, true), 0);
			ppe_test_tc_host(c, PPE_TEST_WAN, how, what);
			ppe_test_tc_is(c, 0, up, what);
			KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, true, NULL), 0);
		}
		snprintf(what, sizeof(what), "order %u, both", i);
		ppe_test_tc_host(c, PPE_TEST_WAN, how, what);
		ppe_test_tc_host(c, PPE_TEST_ALT, PPE_TEST_DIRECT, what);
		ppe_test_tc_is(c, PPE_TEST_WAN, up, what);

		/* The switch goes on when the device is closed. */
		KUNIT_EXPECT_EQ(test, ppe_test_updown(c->n, c->in, false), 0);
		ppe_test_tc_host(c, PPE_TEST_WAN, hw ? PPE_TEST_DIRECT : PPE_TEST_NOWHERE, what);
		ppe_test_tc_is(c, PPE_TEST_WAN, up, what);
		KUNIT_EXPECT_EQ(test, ppe_test_updown(c->n, c->in, true), 0);
		ppe_test_tc_host(c, PPE_TEST_WAN, how, what);

		snprintf(what, sizeof(what), "order %u, one is gone", i);
		if (i & 8) {
			KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, 0), 0);
			ppe_test_tc_host(c, PPE_TEST_WAN, how, what);
			ppe_test_tc_is(c, 0, up, what);
			KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, hw, false), 0);
		} else {
			KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, hw, false), 0);
			ppe_test_tc_host(c, PPE_TEST_WAN, PPE_TEST_DIRECT, what);
			ppe_test_tc_is(c, 0, up, what);
			KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, 0), 0);
		}
		ppe_test_tc_host(c, PPE_TEST_WAN, PPE_TEST_DIRECT, what);
		if (up)
			KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_WAN), 0);
		ppe_test_tc_is(c, 0, 0, what);
	}

	/* The rule goes with what it is in, and a refused cake leaves it alone. */
	KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, true, true), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, true, NULL), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, false, (struct ppe_test_attr[]) {
			PPE_TEST_U32(TCA_CAKE_WASH, 1), {} }), 0);
	ppe_test_tc_is(c, 0, 0, "a cake that is refused");
	ppe_test_tc_host(c, PPE_TEST_WAN, PPE_TEST_THROUGH, "a cake that is refused");
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, true, NULL), 0);
	ppe_test_tc_is(c, PPE_TEST_WAN, 0, "another cake");
	KUNIT_EXPECT_EQ(test, ppe_test_clsact_del(c, PPE_TEST_WAN), 0);
	ppe_test_tc_is(c, 0, 0, "without clsact");
	ppe_test_tc_host(c, PPE_TEST_WAN, PPE_TEST_DIRECT, "without clsact");
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, 0), 0);
	ppe_test_tc_stop(c);
}

/*
 * What is shaped on its way in has to fit a buffer of the loop, 2048 bytes with a
 * preheader of 32 and both tags. A larger MTU is refused while it is, and so is the
 * cake if the MTU was there first.
 */
static void ppe_test_tc_mtu(struct kunit *test)
{
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	struct net_device *wan = ppe_test_tc_dev(c, PPE_TEST_WAN);
	struct net_device *lan = ppe_test_tc_dev(c, 1);
	struct ppe_test_side a = ppe_test_port_side(c->t, 1, 4, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(c->t, PPE_TEST_WAN, 5, 0, 0);
	struct ppe_test_odd large = { "of full size" };
	struct ppe_model *m = c->n->hw->m;
	unsigned int i, looped;
	int mtu;

	KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_WAN, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, true, true), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, true, NULL), 0);
	ppe_test_tc_is(c, PPE_TEST_WAN, 0, "down");
	rtnl_lock();
	for (mtu = wan->mtu; mtu < 4000 && !dev_set_mtu(wan, mtu + 1); mtu++)
		;
	KUNIT_EXPECT_EQ(test, dev_set_mtu(wan, mtu + 1), -EBUSY);
	KUNIT_EXPECT_EQ(test, wan->mtu, mtu);
	KUNIT_EXPECT_EQ(test, dev_set_mtu(lan, 4000), 0);
	rtnl_unlock();
	/* PPPoE with full packets inside, and what there is room for */
	KUNIT_EXPECT_GE(test, mtu, ETH_DATA_LEN + 8);
	KUNIT_EXPECT_LE(test, mtu, 2048 - 32 - ETH_HLEN - 2 * VLAN_HLEN);

	a.mtu = mtu;
	b.mtu = mtu;
	large.len = mtu;
	for (i = 0; i < 2; i++) {
		struct ppe_test_conn *n = ppe_test_flow_new(c->t, &a, &b, i, IPPROTO_UDP,
							    i ? PPE_TEST_ROUTE : PPE_TEST_SNAT);

		looped = m->looped;
		ppe_test_flow_send(c->t, &n->way[1], &large, false, false, "down");
		KUNIT_EXPECT_EQ(test, m->looped - looped, 1);
		ppe_test_flow_send(c->t, &n->way[0], &large, false, false, "up");
	}
	ppe_test_tc_is(c, PPE_TEST_WAN, 0, "the largest MTU");

	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, 0), 0);
	rtnl_lock();
	KUNIT_EXPECT_EQ(test, dev_set_mtu(wan, mtu + 1), 0);
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, true, NULL), 0);
	KUNIT_EXPECT_STREQ(test, c->n->why, "the port's MTU is too large for that");
	ppe_test_tc_is(c, 0, 0, "too large an MTU");
	/* What leaves does not pass the loop. */
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, true, NULL), 0);
	KUNIT_EXPECT_STREQ(test, c->n->why, "");
	ppe_test_tc_is(c, 0, PPE_TEST_WAN, "up with a large MTU");
	rtnl_lock();
	KUNIT_EXPECT_EQ(test, dev_set_mtu(wan, mtu), 0);
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, false, NULL), 0);
	KUNIT_EXPECT_STREQ(test, c->n->why, "");
	ppe_test_tc_is(c, PPE_TEST_WAN, PPE_TEST_WAN, "both with an MTU that fits");

	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_WAN), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_clsact_del(c, PPE_TEST_WAN), 0);
	rtnl_lock();
	KUNIT_EXPECT_EQ(test, dev_set_mtu(wan, ETH_DATA_LEN), 0);
	KUNIT_EXPECT_EQ(test, dev_set_mtu(lan, ETH_DATA_LEN), 0);
	rtnl_unlock();
	ppe_test_tc_stop(c);
}

/* Rules that are something else, and more of them */
static void ppe_test_tc_rules(struct kunit *test)
{
	static const char copy[] = "the switch copies to another of its ports";
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	struct net_device *wan = ppe_test_tc_dev(c, PPE_TEST_WAN);
	struct net_device *alt = ppe_test_tc_dev(c, PPE_TEST_ALT);
	const struct {
		struct ppe_test_rule r;
		const char *why;		/* NULL: the switch does it */
	} rows[] = {
		{ { .dev = wan, .mirror = c->in }, copy },
		{ { .dev = wan, .mirror = c->in, .to = c->in }, copy },
		{ { .dev = wan, .to = c->in, .chain = 1 },
		  "Driver supports only offload of chain 0" },
		{ { .dev = wan } },
		{ { .dev = wan, .to = alt } },
	};
	const struct ppe_test_shape_was was = c->was;
	struct ppe_test_rule r;
	unsigned int i;

	KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_WAN, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_ALT, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, true, NULL), 0);
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		r = rows[i].r;
		r.flags = TCA_CLS_FLAGS_SKIP_SW;
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_rule(c->n, &r, true),
				    rows[i].why ? -EOPNOTSUPP : 0, "rule %u", i);
		c->ops += 2;
		if (rows[i].why)
			KUNIT_EXPECT_STREQ_MSG(test, c->n->why, rows[i].why, "rule %u", i);
		else
			ppe_test_shape_begin(c->t, &c->was);
		/* The last one takes the flows with it. */
		if (r.to != alt)
			ppe_test_tc_is(c, 0, 0, "a rule for the switch alone");
		ppe_test_tc_host(c, PPE_TEST_WAN, r.to == alt ? PPE_TEST_NOWHERE : PPE_TEST_DIRECT,
				 "a rule for the switch alone");
		if (!rows[i].why)
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_rule(c->n, &r, false), 0, "rule %u", i);
		/* The kernel does it by itself, what is refused. */
		r.flags = 0;
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_rule(c->n, &r, true), 0, "rule %u", i);
		c->soft[0] = rows[i].why ? BIT(PPE_TEST_WAN) : 0;
		if (r.to != alt)
			ppe_test_tc_is(c, 0, 0, "a rule");
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_rule(c->n, &r, false), 0, "rule %u", i);
		c->soft[0] = 0;
		c->was = was;
		ppe_test_tc_is(c, 0, 0, "it is gone");
	}
	/* One for what leaves */
	r = (struct ppe_test_rule){ .dev = wan, .to = alt, .out = true };
	KUNIT_EXPECT_EQ(test, ppe_test_rule(c->n, &r, true), 0);
	c->soft[1] = BIT(PPE_TEST_WAN);
	ppe_test_tc_is(c, 0, 0, "a rule on the way out");
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, true, NULL), 0);
	ppe_test_tc_is(c, 0, PPE_TEST_WAN, "beside a cake");
	KUNIT_EXPECT_EQ(test, ppe_test_rule(c->n, &r, false), 0);
	c->soft[1] = 0;
	ppe_test_tc_is(c, 0, PPE_TEST_WAN, "none on the way out");

	/* One that decides no priority is no matter to the shaper of another port. */
	r = (struct ppe_test_rule){ .dev = alt, .flags = TCA_CLS_FLAGS_SKIP_SW };
	KUNIT_EXPECT_EQ(test, ppe_test_rule(c->n, &r, true), 0);
	ppe_test_tc_flows(c, "a rule at another port");
	KUNIT_EXPECT_EQ(test, ppe_test_rule(c->n, &r, false), 0);
	ppe_test_tc_is(c, 0, PPE_TEST_WAN, "none at another port");
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_WAN), 0);

	r = (struct ppe_test_rule){ .dev = wan, .mirror = alt, .out = true, .chain = 1 };
	r.flags = TCA_CLS_FLAGS_SKIP_SW;
	KUNIT_EXPECT_EQ(test, ppe_test_rule(c->n, &r, true), -EOPNOTSUPP);
	KUNIT_EXPECT_STREQ(test, c->n->why, "Driver supports only offload of chain 0");
	r.flags = 0;
	KUNIT_EXPECT_EQ(test, ppe_test_rule(c->n, &r, true), 0);
	c->ops += 3;
	c->soft[1] = BIT(PPE_TEST_WAN);
	ppe_test_tc_is(c, 0, 0, "copies from another chain");
	KUNIT_EXPECT_EQ(test, ppe_test_rule(c->n, &r, false), 0);
	c->soft[1] = 0;
	ppe_test_tc_is(c, 0, 0, "no other chain");

	/* A second port is not redirected, and its rule can go without harm. */
	KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, true, true), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_ALT, true, true), -EBUSY);
	KUNIT_EXPECT_STREQ(test, c->n->why, "another port is redirected already");
	KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_ALT, false, true), 0);
	ppe_test_tc_is(c, PPE_TEST_WAN, 0, "two rules");
	ppe_test_tc_host(c, PPE_TEST_WAN, PPE_TEST_THROUGH, "two rules");
	ppe_test_tc_host(c, PPE_TEST_ALT, PPE_TEST_THROUGH, "two rules");
	KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_ALT, false, false), 0);
	ppe_test_tc_is(c, PPE_TEST_WAN, 0, "the second rule is gone");
	ppe_test_tc_host(c, PPE_TEST_WAN, PPE_TEST_THROUGH, "the second rule is gone");
	ppe_test_tc_host(c, PPE_TEST_ALT, PPE_TEST_DIRECT, "the second rule is gone");

	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_clsact_del(c, PPE_TEST_WAN), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_clsact_del(c, PPE_TEST_ALT), 0);
	ppe_test_tc_is(c, 0, 0, "no rules");
	ppe_test_tc_stop(c);
}

/*
 * One rule that two ports share. The one that came last is asked first, and is
 * redirected until the rule or it goes.
 */
static void ppe_test_tc_shared(struct kunit *test)
{
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	const struct ppe_test_rule r = { .block = 7, .to = c->in };
	struct ppe_test_rule only = r;
	unsigned int i;

	only.flags = TCA_CLS_FLAGS_SKIP_SW;
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, true, NULL), 0);
	for (i = 0; i < 3; i++) {
		KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_ALT, r.block), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_WAN, r.block), 0);
		/* All of its ports or none. */
		KUNIT_EXPECT_EQ(test, ppe_test_rule(c->n, &only, true), -EBUSY);
		c->ops += 2;
		ppe_test_tc_is(c, 0, 0, "a rule that one of them refuses");
		KUNIT_EXPECT_EQ(test, ppe_test_rule(c->n, &r, true), 0);
		c->rule = PPE_TEST_WAN;
		c->soft[0] = BIT(PPE_TEST_ALT);
		c->ops += 2;
		ppe_test_tc_is(c, PPE_TEST_WAN, 0, "a shared rule");
		ppe_test_tc_host(c, PPE_TEST_WAN, PPE_TEST_THROUGH, "a shared rule");
		ppe_test_tc_host(c, PPE_TEST_ALT, PPE_TEST_THROUGH, "a shared rule");
		if (!i) {
			KUNIT_EXPECT_EQ(test, ppe_test_rule(c->n, &r, false), 0);
			c->rule = 0;
			c->soft[0] = 0;
			c->ops++;
		}
		if (i < 2) {
			KUNIT_EXPECT_EQ(test, ppe_test_clsact_del(c, PPE_TEST_ALT), 0);
			ppe_test_tc_is(c, i ? PPE_TEST_WAN : 0, 0, "the second port has left");
		}
		KUNIT_EXPECT_EQ(test, ppe_test_clsact_del(c, PPE_TEST_WAN), 0);
		ppe_test_tc_is(c, 0, 0, "the first port has left");
		if (i == 2)
			KUNIT_EXPECT_EQ(test, ppe_test_clsact_del(c, PPE_TEST_ALT), 0);
	}
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, 0), 0);
	ppe_test_tc_stop(c);
}

/* Offloading is turned off, and on again */
static void ppe_test_tc_feature(struct kunit *test)
{
	struct ppe_test_tc *c = ppe_test_tc_start(test);

	KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_WAN, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, true, NULL), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_cake(c, 0, true, NULL), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, true, true), 0);
	ppe_test_tc_is(c, PPE_TEST_WAN, PPE_TEST_WAN, "both");

	/* The rule is in the driver only. */
	KUNIT_EXPECT_FALSE(test, ppe_test_tc_hw(c, PPE_TEST_WAN, false));
	ppe_test_tc_is(c, PPE_TEST_WAN, PPE_TEST_WAN, "a port in use");
	/* Nobody asks the others. */
	KUNIT_EXPECT_TRUE(test, ppe_test_tc_hw(c, PPE_TEST_ALT, false));
	ppe_test_tc_is(c, PPE_TEST_WAN, PPE_TEST_WAN, "another port");
	KUNIT_EXPECT_TRUE(test, ppe_test_tc_hw(c, PPE_TEST_ALT, true));
	ppe_test_tc_is(c, PPE_TEST_WAN, PPE_TEST_WAN, "the other port again");

	KUNIT_EXPECT_TRUE(test, ppe_test_tc_hw(c, 0, false));
	ppe_test_tc_is(c, 0, PPE_TEST_WAN, "ppe-in0 off");
	ppe_test_tc_host(c, PPE_TEST_WAN, PPE_TEST_THROUGH, "ppe-in0 off");
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, false, NULL), 0);
	ppe_test_tc_is(c, 0, PPE_TEST_WAN, "a cake that nobody hears of");
	KUNIT_EXPECT_TRUE(test, ppe_test_tc_hw(c, 0, true));
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, false, NULL), 0);
	ppe_test_tc_is(c, PPE_TEST_WAN, PPE_TEST_WAN, "ppe-in0 on");

	KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, true, false), 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_tc_hw(c, PPE_TEST_WAN, false));
	ppe_test_tc_is(c, 0, 0, "the port off");
	KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, true, true), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, false, true), 0);
	ppe_test_tc_is(c, 0, 0, "a rule that nobody hears of");
	ppe_test_tc_host(c, PPE_TEST_WAN, PPE_TEST_THROUGH, "a rule that nobody hears of");
	KUNIT_EXPECT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, false, false), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_WAN), 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_tc_hw(c, PPE_TEST_WAN, true));
	ppe_test_tc_is(c, 0, 0, "the port on");
	KUNIT_EXPECT_TRUE(test, ppe_test_tc_hw(c, PPE_TEST_WAN, false));
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, true, NULL), 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_tc_hw(c, PPE_TEST_WAN, true));
	ppe_test_tc_is(c, 0, 0, "a cake from before");
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, false, NULL), 0);
	ppe_test_tc_is(c, 0, PPE_TEST_WAN, "the port on");

	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_WAN), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_clsact_del(c, PPE_TEST_WAN), 0);
	ppe_test_tc_stop(c);
}

/* Packets of one class. Returns their bytes. */
static u64 ppe_test_tc_send(struct ppe_test_tc *c, unsigned int dir, unsigned int num, u8 tos)
{
	const struct ppe_test_odd odd = { "to be counted", .len = 500, .tos = tos };
	u64 bytes = 0;

	while (num--)
		bytes += ppe_test_flow_send(c->t, &c->t->conn[0].way[dir == PPE_SHAPE_DOWN], &odd,
					    false, false, "counted");

	return bytes;
}

/* A cake counts what it sent, and its tins have the same together. */
static struct ppe_test_qdisc ppe_test_tc_sum(struct ppe_test_tc *c, struct net_device *dev,
					     u64 packets, u64 bytes, const char *what)
{
	struct ppe_test_qdisc q = ppe_test_qdisc_get(c->n, dev);
	struct kunit *test = c->n->test;
	struct ppe_test_tin sum = {};
	unsigned int i;

	for (i = 0; i < q.tins; i++) {
		sum.bytes += q.tin[i].bytes;
		sum.packets += q.tin[i].packets;
		sum.drops += q.tin[i].drops;
		sum.backlog += q.tin[i].backlog;
	}
	KUNIT_EXPECT_TRUE_MSG(test, q.offload, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, q.packets, packets, "%s: %s", dev->name, what);
	KUNIT_EXPECT_EQ_MSG(test, q.bytes, bytes, "%s: %s", dev->name, what);
	KUNIT_EXPECT_EQ_MSG(test, sum.packets, q.packets, "%s: %s", dev->name, what);
	KUNIT_EXPECT_EQ_MSG(test, sum.bytes, q.bytes, "%s: %s", dev->name, what);
	KUNIT_EXPECT_EQ_MSG(test, sum.drops, q.drops, "%s: %s", dev->name, what);
	KUNIT_EXPECT_EQ_MSG(test, sum.backlog, q.backlog, "%s: %s", dev->name, what);

	return q;
}

/* Tins as diffserv3 and diffserv4 list them */
enum {
	PPE_TEST_TIN_BULK,
	PPE_TEST_TIN_BEST,
	PPE_TEST_TIN_VIDEO,
};

static void ppe_test_tc_count(struct ppe_test_tc *c, enum ppe_shape_dir dir)
{
	const struct ppe_test_attr three[] = {
		PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, CAKE_DIFFSERV_DIFFSERV3), {}
	};
	const struct ppe_test_attr four[] = {
		PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, CAKE_DIFFSERV_DIFFSERV4), {}
	};
	const struct ppe_test_way *w = &c->t->conn[0].way[dir == PPE_SHAPE_DOWN];
	unsigned int port = dir == PPE_SHAPE_UP ? PPE_TEST_WAN : 0;
	struct net_device *dev = ppe_test_tc_dev(c, port);
	struct ppe_model *m = c->n->hw->m;
	struct kunit *test = c->n->test;
	struct ppe_test_qdisc was, is;
	unsigned int queue, video;
	u64 bytes, packets, n;

	c->t->classes[dir] = 1;
	KUNIT_ASSERT_EQ(test, ppe_test_cake(c, port, true, NULL), 0);
	ppe_test_tc_flows(c, "a new cake");
	ppe_test_tc_sum(c, dev, 0, 0, "a new cake");
	bytes = ppe_test_tc_send(c, dir, 10, 0);
	packets = 10;
	ppe_test_tc_sum(c, dev, packets, bytes, "10 packets");
	bytes += ppe_test_tc_send(c, dir, 7, 0);
	packets += 7;

	/* With other classes the switch starts anew. The numbers go on. */
	KUNIT_ASSERT_EQ(test, ppe_test_cake(c, port, false, four), 0);
	c->t->classes[dir] = 3;
	ppe_test_tc_flows(c, "other classes");
	ppe_test_tc_sum(c, dev, packets, bytes, "other classes");
	bytes += ppe_test_tc_send(c, dir, 5, 0);
	packets += 5;
	ppe_test_tc_sum(c, dev, packets, bytes, "packets after that");

	/* Every class has its tin. */
	for (video = PPE_TEST_TIN_VIDEO;; video = PPE_TEST_TIN_BEST) {
		queue = ppe_test_shape_load(c->t, w);
		was = ppe_test_qdisc_get(c->n, dev);
		n = ppe_test_tc_send(c, dir, 4, 0);
		is = ppe_test_tc_sum(c, dev, was.packets + 4, was.bytes + n, "best effort");
		KUNIT_EXPECT_EQ(test, is.tin[PPE_TEST_TIN_BEST].bytes,
				was.tin[PPE_TEST_TIN_BEST].bytes + n);
		was = is;
		n = ppe_test_tc_send(c, dir, 3, 0x20);
		is = ppe_test_tc_sum(c, dev, was.packets + 3, was.bytes + n, "bulk");
		KUNIT_EXPECT_EQ(test, is.tin[PPE_TEST_TIN_BULK].bytes,
				was.tin[PPE_TEST_TIN_BULK].bytes + n);
		KUNIT_EXPECT_EQ(test, is.tin[PPE_TEST_TIN_BULK].packets,
				was.tin[PPE_TEST_TIN_BULK].packets + 3);
		was = is;
		n = ppe_test_tc_send(c, dir, 2, 0x88);
		is = ppe_test_tc_sum(c, dev, was.packets + 2, was.bytes + n, "video");
		KUNIT_EXPECT_EQ(test, is.tin[video].packets, was.tin[video].packets + 2);
		KUNIT_EXPECT_EQ(test, is.tin[PPE_TEST_TIN_BEST].bulk, 1);
		if (video == PPE_TEST_TIN_BEST)
			break;

		/* What waits, and what found no room */
		ppe_model_waits(m, queue, 20);
		is = ppe_test_tc_sum(c, dev, is.packets, is.bytes, "20 buffers wait");
		KUNIT_EXPECT_EQ(test, is.backlog, 20 * 256);
		ppe_model_waits(m, queue, -5);
		is = ppe_test_tc_sum(c, dev, is.packets, is.bytes, "15 buffers wait");
		KUNIT_EXPECT_EQ(test, is.backlog, 15 * 256);
		ppe_model_waits(m, queue, -15);
		/* It is told of these before it hears that they are gone. */
		KUNIT_ASSERT_EQ(test, ppe_test_cake(c, port, false, three), 0);
		is = ppe_test_tc_sum(c, dev, is.packets, is.bytes, "nothing waits");
		KUNIT_EXPECT_EQ(test, is.backlog, 0);
	}

	/* A cake takes over from another one: it starts from nothing, and the flows stay. */
	ppe_test_tc_flows(c, "the last cake");
	KUNIT_ASSERT_EQ(test, ppe_test_cake(c, port, true, three), 0);
	ppe_test_tc_flows(c, "the next cake");
	ppe_test_tc_sum(c, dev, 0, 0, "the next cake");
	n = ppe_test_tc_send(c, dir, 6, 0);
	ppe_test_tc_sum(c, dev, 6, n, "packets of the next cake");

	/* What waited when the switch let go is not said to wait for ever. */
	queue = ppe_test_shape_load(c->t, w);
	ppe_model_waits(m, queue, 20);
	KUNIT_EXPECT_EQ(test, ppe_test_tc_backlog(c, dev), 20 * 256);
	ppe_model_waits(m, queue, -20);
	KUNIT_ASSERT_EQ(test, ppe_test_cake(c, port, false, (struct ppe_test_attr[]) {
			PPE_TEST_U32(TCA_CAKE_WASH, 1), {} }), 0);
	is = ppe_test_qdisc_get(c->n, dev);
	KUNIT_EXPECT_FALSE(test, is.offload);
	KUNIT_EXPECT_EQ(test, is.backlog, 0);
	KUNIT_ASSERT_EQ(test, ppe_test_cake_del(c, port), 0);
}

static void ppe_test_tc_stats(struct kunit *test)
{
	struct ppe_test_tc *c = ppe_test_tc_start(test);

	c->t->shaped[PPE_SHAPE_UP] = PPE_TEST_WAN;
	ppe_test_tc_count(c, PPE_SHAPE_UP);
	c->t->shaped[PPE_SHAPE_UP] = 0;

	KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_WAN, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, true, true), 0);
	c->t->shaped[PPE_SHAPE_DOWN] = PPE_TEST_WAN;
	ppe_test_tc_count(c, PPE_SHAPE_DOWN);
	c->t->shaped[PPE_SHAPE_DOWN] = 0;
	KUNIT_ASSERT_EQ(test, ppe_test_clsact_del(c, PPE_TEST_WAN), 0);
	ppe_test_tc_stop(c);
}

/*
 * The cake of the uplink counts what the router sends when it passes the cake, and all of it
 * comes by the switch's counters again. Each packet is to be counted once, in the tin that
 * cake's own table has for it.
 */

/* Who sends a packet to the uplink */
enum ppe_test_from { PPE_TEST_ROUTER, PPE_TEST_PORT, PPE_TEST_AIR, PPE_TEST_FROMS };

/**
 * struct ppe_test_tally - what the cake of the uplink is to have counted
 * @c: the ports
 * @mode: how it sorts, CAKE_DIFFSERV_*
 * @packets: that it has sent
 * @bytes: of those
 * @drops: packets that it has dropped
 * @tin: packets and bytes by tin, in the order in which it lists them
 * @own: those of the router, by the number that the tin has in cake
 */
struct ppe_test_tally {
	struct ppe_test_tc *c;
	u32 mode;
	u64 packets;
	u64 bytes;
	u32 drops;
	struct ppe_test_tin tin[4];
	struct ppe_test_tin own[4];
};

static unsigned int ppe_test_tally_tin(const struct ppe_test_tally *y, u8 dscp)
{
	switch (y->mode) {
	case CAKE_DIFFSERV_DIFFSERV3:
		return ppe_test_diffserv3[dscp];
	case CAKE_DIFFSERV_DIFFSERV4:
		return ppe_test_diffserv4[dscp];
	default:
		return 0;
	}
}

static void ppe_test_tally_add(struct ppe_test_tally *y, u8 dscp, unsigned int packets, u64 bytes)
{
	unsigned int i = ppe_test_tally_tin(y, dscp);

	y->packets += packets;
	y->bytes += bytes;
	/* Of more than one, 0 and 1 are listed the other way round. */
	if (y->mode != CAKE_DIFFSERV_BESTEFFORT && i < 2)
		i = !i;
	y->tin[i].packets += packets;
	y->tin[i].bytes += bytes;
}

/* Those that the router sends are also in a tin of cake itself. */
static void ppe_test_tally_own(struct ppe_test_tally *y, u8 dscp, unsigned int packets, u64 bytes)
{
	struct ppe_test_tin *own = &y->own[ppe_test_tally_tin(y, dscp)];

	ppe_test_tally_add(y, dscp, packets, bytes);
	own->packets += packets;
	own->bytes += bytes;
}

/* Does the cake say so, also if it is asked again? */
static void ppe_test_tally_is(struct ppe_test_tally *y, const char *what)
{
	struct ppe_test_tc *c = y->c;
	struct kunit *test = c->n->test;
	struct ppe_test_qdisc q;
	unsigned int i, k;

	for (k = 0; k < 2; k++) {
		q = ppe_test_qdisc_get(c->n, ppe_test_tc_dev(c, PPE_TEST_WAN));
		KUNIT_EXPECT_EQ_MSG(test, q.packets, y->packets, "%s, mode %u", what, y->mode);
		KUNIT_EXPECT_EQ_MSG(test, q.bytes, y->bytes, "%s, mode %u", what, y->mode);
		KUNIT_EXPECT_EQ_MSG(test, q.drops, y->drops, "%s, mode %u", what, y->mode);
		KUNIT_EXPECT_EQ_MSG(test, q.backlog, 0, "%s, mode %u", what, y->mode);
		for (i = 0; i < q.tins; i++) {
			KUNIT_EXPECT_EQ_MSG(test, q.tin[i].packets, y->tin[i].packets,
					    "%s, mode %u, tin %u", what, y->mode, i);
			KUNIT_EXPECT_EQ_MSG(test, q.tin[i].bytes, y->tin[i].bytes,
					    "%s, mode %u, tin %u", what, y->mode, i);
			KUNIT_EXPECT_EQ_MSG(test, q.tin[i].drops, y->tin[i].drops,
					    "%s, mode %u, tin %u", what, y->mode, i);
		}
	}
}

/* Nothing of the numbers goes down. */
static void ppe_test_tally_up(struct ppe_test_tally *y, struct ppe_test_qdisc *was,
			      const char *what)
{
	struct ppe_test_tc *c = y->c;
	struct kunit *test = c->n->test;
	struct ppe_test_qdisc q = ppe_test_qdisc_get(c->n, ppe_test_tc_dev(c, PPE_TEST_WAN));
	unsigned int i;

	KUNIT_EXPECT_GE_MSG(test, q.packets, was->packets, "%s, mode %u", what, y->mode);
	KUNIT_EXPECT_GE_MSG(test, q.bytes, was->bytes, "%s, mode %u", what, y->mode);
	KUNIT_EXPECT_LE_MSG(test, q.packets, y->packets, "%s, mode %u", what, y->mode);
	KUNIT_EXPECT_LE_MSG(test, q.bytes, y->bytes, "%s, mode %u", what, y->mode);
	for (i = 0; i < q.tins; i++) {
		KUNIT_EXPECT_GE_MSG(test, q.tin[i].packets, was->tin[i].packets,
				    "%s, mode %u, tin %u", what, y->mode, i);
		KUNIT_EXPECT_GE_MSG(test, q.tin[i].bytes, was->tin[i].bytes,
				    "%s, mode %u, tin %u", what, y->mode, i);
	}
	*was = q;
}

/*
 * A new cake that sorts like that, or a change of the one there is. What was counted before
 * stays, in whatever tin that is now. Only of what cake itself has in a tin that it does not
 * list any more nothing is seen.
 */
static void ppe_test_tally_mode(struct ppe_test_tally *y, bool fresh, u32 mode, bool soft)
{
	const struct ppe_test_attr more[] = {
		PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, mode),
		/* Marks of the host, which it sets on no packet, are nothing for the switch. */
		PPE_TEST_U32(TCA_CAKE_FWMARK, soft), {}
	};
	struct ppe_test_tc *c = y->c;
	struct kunit *test = c->n->test;
	struct ppe_test_qdisc q;
	unsigned int i, packets = 0;
	u64 bytes = 0;

	KUNIT_ASSERT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, fresh, more), 0);
	c->t->shaped[PPE_SHAPE_UP] = soft ? 0 : PPE_TEST_WAN;
	c->t->classes[PPE_SHAPE_UP] = mode == CAKE_DIFFSERV_BESTEFFORT ? 1 : 3;
	c->t->ds3[PPE_SHAPE_UP] = mode == CAKE_DIFFSERV_DIFFSERV3;
	y->mode = mode;
	if (fresh) {
		y->packets = 0;
		y->bytes = 0;
		y->drops = 0;
		memset(y->own, 0, sizeof(y->own));
	}
	ppe_test_tc_flows(c, "a mode");
	q = ppe_test_qdisc_get(c->n, ppe_test_tc_dev(c, PPE_TEST_WAN));
	KUNIT_EXPECT_EQ_MSG(test, q.offload, !soft, "mode %u", mode);
	for (i = 0; i < ARRAY_SIZE(y->tin); i++) {
		y->tin[i] = q.tin[i];
		packets += q.tin[i].packets;
		bytes += q.tin[i].bytes;
		if (i >= q.tins) {
			packets += y->own[i].packets;
			bytes += y->own[i].bytes;
		}
	}
	KUNIT_EXPECT_EQ_MSG(test, packets, y->packets, "a change to mode %u", mode);
	KUNIT_EXPECT_EQ_MSG(test, bytes, y->bytes, "a change to mode %u", mode);
	ppe_test_tally_is(y, "a change");
}

/* Frames that wait in the switch have left. */
static void ppe_test_tally_settle(struct ppe_test_tally *y)
{
	struct ppe_test_tc *c = y->c;

	KUNIT_EXPECT_TRUE(c->n->test,
			  ppe_test_wait(!ppe_test_tc_backlog(c, ppe_test_tc_dev(c, PPE_TEST_WAN)) &&
					skb_queue_empty_lockless(&c->n->hw->m->wait)));
	ppe_test_hw_sync(c->n->hw);
}

static const struct ppe_test_way *ppe_test_tally_way(struct ppe_test_tally *y,
						     enum ppe_test_from from)
{
	return &y->c->t->conn[from == PPE_TEST_AIR ? 2 : 0].way[0];
}

/*
 * A sparse flow has a queue ahead of all the classes, which is better for it than the tin of
 * voice. It is for all of its packets, as the switch does not know the DSCPs of a flow, and
 * they are counted as best effort. Only the packets of other flows are in the tin of their
 * DSCP.
 */
static void ppe_test_tally_sparse(struct ppe_test_tally *y)
{
	static const u8 dscps[] = { 8, 34, 46 };
	struct ppe_test_flows *t = y->c->t;
	struct kunit *test = t->n->test;
	unsigned int i;

	KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[0], 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[0], 0), 0);
	for (i = 0; i < ARRAY_SIZE(dscps); i++) {
		const struct ppe_test_odd odd = {
			"of a sparse flow", .len = 200, .tos = dscps[i] << 2,
		};

		ppe_test_tally_add(y, 0, 1, ppe_test_flow_send(t, &t->conn[0].way[0], &odd, false,
							       false, "sparse"));
		KUNIT_EXPECT_LT(test, t->n->hw->m->queue % PPE_TEST_SET, PPE_TEST_SPARSE);
	}
	ppe_test_tally_is(y, "a sparse flow");
}

/* Send until the flow is not a sparse one any more. */
static void ppe_test_tally_load(struct ppe_test_tally *y, enum ppe_test_from from)
{
	const struct ppe_test_odd odd = { "of many", .len = 1400 };
	struct ppe_model *m = y->c->n->hw->m;
	unsigned int i;

	for (i = 0; i < 4000; i++) {
		ppe_test_tally_add(y, 0, 1, ppe_test_flow_send(y->c->t, ppe_test_tally_way(y, from),
							       &odd, false, false, "of many"));
		if (m->queue % PPE_TEST_SET >= PPE_TEST_SPARSE)
			return;
		if (i % 32 == 31)
			msleep(20);
	}
	KUNIT_FAIL(y->c->n->test, "it stays sparse");
}

static void ppe_test_tally_send(struct ppe_test_tally *y, enum ppe_test_from from, u8 dscp)
{
	const struct ppe_test_odd odd = { "to be counted", .len = 300 + dscp, .tos = dscp << 2 };
	const struct ppe_test_way *w = ppe_test_tally_way(y, from);
	struct ppe_test_flows *t = y->c->t;
	unsigned int len;

	if (from == PPE_TEST_ROUTER) {
		len = ppe_test_flow_by_host(t, w, &odd, 0);
		KUNIT_EXPECT_TRUE_MSG(t->n->test, ppe_test_wait(ppe_test_flow_sent(t)),
				      "DSCP %u of the router", dscp);
		ppe_test_tally_own(y, dscp, 1, len);
	} else {
		len = ppe_test_flow_send(t, w, &odd, false, false, "counted");
		ppe_test_tally_add(y, dscp, 1, len);
	}
}

/* As long as packets of the router wait in the switch, the cake knows of them all the same. */
static void ppe_test_tally_waits(struct ppe_test_tally *y, u8 dscp)
{
	const struct ppe_test_odd odd = { "that waits", .len = 700, .tos = dscp << 2 };
	struct ppe_test_flows *t = y->c->t;
	struct ppe_model *m = t->n->hw->m;
	struct ppe_test_qdisc was = {};
	unsigned int i, len;

	ppe_test_tally_load(y, PPE_TEST_PORT);
	ppe_test_tally_send(y, PPE_TEST_PORT, dscp);
	ppe_test_tally_send(y, PPE_TEST_PORT, dscp);
	ppe_test_tally_send(y, PPE_TEST_ROUTER, dscp);
	ppe_test_tally_up(y, &was, "before some wait");
	WRITE_ONCE(m->jam, m->queue + 1);
	for (i = 0; i < 5; i++) {
		len = ppe_test_flow_by_host(t, &t->conn[0].way[0], &odd, 0);
		ppe_test_tally_own(y, dscp, 1, len);
		ppe_test_tally_up(y, &was, "some wait");
	}
	KUNIT_EXPECT_EQ(t->n->test, was.packets, y->packets);
	KUNIT_EXPECT_FALSE(t->n->test, skb_queue_empty_lockless(&m->wait));
	WRITE_ONCE(m->jam, 0);
	ppe_model_queues_run(m);
	ppe_test_tally_settle(y);
	ppe_test_tally_is(y, "none waits any more");
}

static struct ppe_test_tally *ppe_test_tally_start(struct kunit *test)
{
	struct ppe_test_tally *y = kunit_kzalloc(test, sizeof(*y), GFP_KERNEL);
	struct ppe_test_side air, wan;
	struct net_device *dev;

	KUNIT_ASSERT_NOT_NULL(test, y);
	y->c = ppe_test_tc_start(test);
	dev = ppe_test_lane_add(y->c->n, PPE_TEST_FOREIGN);
	ppe_test_flow_device(y->c->t, dev, false);
	ppe_test_settled(y->c->n);
	air = ppe_test_lane_side(dev, 0, 0);
	wan = ppe_test_port_side(y->c->t, PPE_TEST_WAN, 3, 0, 0);
	ppe_test_flow_new(y->c->t, &air, &wan, false, IPPROTO_UDP, PPE_TEST_SNAT);

	return y;
}

static void ppe_test_tally_stop(struct ppe_test_tally *y)
{
	struct ppe_test_tc *c = y->c;

	c->t->shaped[PPE_SHAPE_UP] = 0;
	KUNIT_EXPECT_EQ(c->n->test, ppe_test_cake_del(c, PPE_TEST_WAN), 0);
	ppe_test_flows_empty(c->t);
	ppe_test_flow_nodevice(c->t);
	ppe_test_link_del(c->n, PPE_TEST_FOREIGN);
	ppe_test_tc_stop(c);
}

static void ppe_test_tc_tins(struct kunit *test)
{
	static const u32 modes[] = {
		CAKE_DIFFSERV_BESTEFFORT, CAKE_DIFFSERV_DIFFSERV4, CAKE_DIFFSERV_DIFFSERV3,
		CAKE_DIFFSERV_BESTEFFORT, CAKE_DIFFSERV_DIFFSERV3, CAKE_DIFFSERV_DIFFSERV4,
	};
	static const u8 waits[] = { 0, 8, 34, 46 };
	struct ppe_test_tally *y = ppe_test_tally_start(test);
	unsigned int cake, i, from, dscp;

	for (cake = 0; cake < 3; cake++) {
		/* The third one has packets of its own before the switch takes it over. */
		if (cake == 2) {
			ppe_test_tally_mode(y, true, CAKE_DIFFSERV_DIFFSERV4, true);
			for (dscp = 0; dscp < 64; dscp++)
				ppe_test_tally_send(y, PPE_TEST_ROUTER, dscp);
			ppe_test_tally_is(y, "in software");
		}
		for (i = 0; i < ARRAY_SIZE(modes); i++) {
			/* A new cake each time, or one that is changed */
			ppe_test_tally_mode(y, !cake || (cake < 2 && !i), modes[i], false);
			ppe_test_tally_sparse(y);
			for (from = 0; from < PPE_TEST_FROMS; from++) {
				if (from != PPE_TEST_ROUTER)
					ppe_test_tally_load(y, from);
				for (dscp = 0; dscp < 64; dscp++)
					ppe_test_tally_send(y, from, dscp);
				ppe_test_tally_is(y, from == PPE_TEST_ROUTER ? "by the router" :
						  from == PPE_TEST_AIR ? "from Wi-Fi" :
						  "from a port");
			}
			for (dscp = 0; dscp < ARRAY_SIZE(waits); dscp++)
				ppe_test_tally_waits(y, waits[dscp]);
		}
	}
	ppe_test_tally_stop(y);
}

/* A packet that is cut into segments, by cake or by the switch, is as many as leave. */
static void ppe_test_tc_segments(struct kunit *test)
{
	const struct ppe_test_odd odd = { "to be cut", .len = 1454, .tos = 46 << 2 };
	struct ppe_test_tally *y = ppe_test_tally_start(test);
	struct ppe_test_flows *t = y->c->t;
	unsigned int split, k, len;

	ppe_test_tally_mode(y, true, CAKE_DIFFSERV_DIFFSERV3, false);
	for (split = 0; split < 2; split++) {
		KUNIT_ASSERT_EQ(test, ppe_test_cake(y->c, PPE_TEST_WAN, false,
						    (struct ppe_test_attr[]) {
				PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, CAKE_DIFFSERV_DIFFSERV3),
				PPE_TEST_U32(TCA_CAKE_SPLIT_GSO, split), {} }), 0);
		for (k = 0; k < 5; k++) {
			len = ppe_test_flow_by_host(t, &t->conn[0].way[0], &odd, 400);
			/* Every one has the headers of Ethernet, IPv4 and TCP. */
			ppe_test_tally_add(y, 46, DIV_ROUND_UP(len - 54, 400),
					   len + (DIV_ROUND_UP(len - 54, 400) - 1) * 54);
			ppe_test_tally_settle(y);
		}
		ppe_test_tally_is(y, split ? "cut by cake" : "cut by the switch");
	}
	ppe_test_tally_stop(y);
}

/* A frame of the router without an IP header that cake or the switch would look at */
static void ppe_test_tally_raw(struct ppe_test_tally *y, u16 proto, const u8 *d, unsigned int len)
{
	struct net_device *dev = ppe_test_tc_dev(y->c, PPE_TEST_WAN);
	struct sk_buff *skb = alloc_skb(LL_RESERVED_SPACE(dev) + ETH_ZLEN, GFP_KERNEL);
	struct ethhdr *eth;

	KUNIT_ASSERT_NOT_NULL(y->c->n->test, skb);
	skb_reserve(skb, LL_RESERVED_SPACE(dev));
	eth = skb_put_zero(skb, ETH_ZLEN);
	eth_broadcast_addr(eth->h_dest);
	ether_addr_copy(eth->h_source, dev->dev_addr);
	eth->h_proto = htons(proto);
	memcpy(eth + 1, d, len);
	skb->dev = dev;
	skb_reset_mac_header(skb);
	skb_set_network_header(skb, ETH_HLEN);
	skb->protocol = eth->h_proto;
	dev_queue_xmit(skb);
	y->packets++;
	y->bytes += ETH_ZLEN;
}

/* A request of a host with Ethernet and IPv4 */
static const u8 ppe_test_arp[] = { 0, 1, 8, 0, 6, 4, 0, 1 };

/*
 * ARP of the router while a flow sends voice: the switch cannot tell whether it was the ARP
 * that it had in another class, but no tin shrinks and all together are right.
 */
static void ppe_test_tally_among(struct ppe_test_tally *y, u32 mode)
{
	struct net_device *wan = ppe_test_tc_dev(y->c, PPE_TEST_WAN);
	struct kunit *test = y->c->n->test;
	struct ppe_test_qdisc q, was = {};
	unsigned int k, n, packets;
	u64 bytes;

	ppe_test_tally_mode(y, true, mode, false);
	ppe_test_tally_load(y, PPE_TEST_PORT);
	for (k = 0; k < 40; k++) {
		if (k % 4)
			ppe_test_tally_send(y, PPE_TEST_PORT, 46);
		else
			ppe_test_tally_raw(y, ETH_P_ARP, ppe_test_arp, sizeof(ppe_test_arp));
		ppe_test_tally_settle(y);
		if (k % 3)
			continue;
		q = ppe_test_qdisc_get(y->c->n, wan);
		for (n = 0, packets = 0, bytes = 0; n < q.tins; n++) {
			packets += q.tin[n].packets;
			bytes += q.tin[n].bytes;
			KUNIT_EXPECT_GE_MSG(test, q.tin[n].packets, was.tin[n].packets,
					    "mode %u, tin %u, %u", mode, n, k);
			KUNIT_EXPECT_GE_MSG(test, q.tin[n].bytes, was.tin[n].bytes,
					    "mode %u, tin %u, %u", mode, n, k);
		}
		KUNIT_EXPECT_EQ_MSG(test, q.packets, y->packets, "mode %u, %u", mode, k);
		KUNIT_EXPECT_EQ_MSG(test, q.bytes, y->bytes, "mode %u, %u", mode, k);
		KUNIT_EXPECT_EQ_MSG(test, packets, y->packets, "mode %u, %u", mode, k);
		KUNIT_EXPECT_EQ_MSG(test, bytes, y->bytes, "mode %u, %u", mode, k);
		was = q;
	}
}

/*
 * What has no DSCP for one of them, or for both, is counted once as well. Cake has ARP in
 * the tin of voice, and it does not look into a PPPoE session, where the switch does.
 */
static void ppe_test_tc_unsorted(struct kunit *test)
{
	/* Session 1, IPv4 with DSCP 46 and 8 */
	static const u8 ppp[][30] = {
		{ 0x11, 0, 0, 1, 0, 22, 0, 0x21, 0x45, 46 << 2, 0, 20, 0, 0, 0, 0, 64, 17 },
		{ 0x11, 0, 0, 1, 0, 22, 0, 0x21, 0x45, 8 << 2, 0, 20, 0, 0, 0, 0, 64, 17 },
	};
	static const u32 modes[] = { CAKE_DIFFSERV_BESTEFFORT, CAKE_DIFFSERV_DIFFSERV3,
				     CAKE_DIFFSERV_DIFFSERV4 };
	struct ppe_test_tally *y = ppe_test_tally_start(test);
	struct ppe_test_qdisc q;
	unsigned int i, k, n, kind, packets;
	u64 bytes;

	for (i = 0; i < ARRAY_SIZE(modes); i++)
		for (kind = 0; kind < 3; kind++) {
			ppe_test_tally_mode(y, true, modes[i], false);
			for (k = 0; k < 7; k++) {
				if (!kind)
					ppe_test_tally_raw(y, ETH_P_ARP, ppe_test_arp,
							   sizeof(ppe_test_arp));
				else
					ppe_test_tally_raw(y, ETH_P_PPP_SES, ppp[kind - 1],
							   sizeof(ppp[0]));
				ppe_test_tally_settle(y);
			}
			q = ppe_test_qdisc_get(y->c->n, ppe_test_tc_dev(y->c, PPE_TEST_WAN));
			KUNIT_EXPECT_EQ_MSG(test, q.packets, y->packets, "mode %u, kind %u",
					    modes[i], kind);
			KUNIT_EXPECT_EQ_MSG(test, q.bytes, y->bytes, "mode %u, kind %u",
					    modes[i], kind);
			for (n = 0, packets = 0, bytes = 0; n < q.tins; n++) {
				packets += q.tin[n].packets;
				bytes += q.tin[n].bytes;
			}
			KUNIT_EXPECT_EQ_MSG(test, packets, y->packets, "mode %u, kind %u",
					    modes[i], kind);
			KUNIT_EXPECT_EQ_MSG(test, bytes, y->bytes, "mode %u, kind %u",
					    modes[i], kind);
		}
	for (i = 0; i < ARRAY_SIZE(modes); i++)
		ppe_test_tally_among(y, modes[i]);
	ppe_test_tally_stop(y);
}

/* What cake drops by itself never comes to the switch, and is not taken off its numbers. */
static void ppe_test_tc_dropped(struct kunit *test)
{
	static const u32 modes[] = { CAKE_DIFFSERV_BESTEFFORT, CAKE_DIFFSERV_DIFFSERV3,
				     CAKE_DIFFSERV_DIFFSERV4 };
	static const u8 dscps[] = { 0, 8 };
	const struct ppe_test_odd odds[] = {
		{ "for a full cake", .len = 900 }, { "for a full cake", .len = 900, .tos = 8 << 2 },
	};
	struct ppe_test_tally *y = ppe_test_tally_start(test);
	struct ppe_test_tc *c = y->c;
	struct net_device *wan = ppe_test_tc_dev(c, PPE_TEST_WAN);
	struct ppe_test_qdisc q;
	unsigned int i, k, len = 0, drops, round;

	for (i = 0; i < ARRAY_SIZE(modes); i++) {
		ppe_test_tally_mode(y, true, modes[i], false);
		KUNIT_ASSERT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, false,
						    (struct ppe_test_attr[]) {
				PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, modes[i]),
				PPE_TEST_U32(TCA_CAKE_MEMORY, 20000), {} }), 0);
		for (round = 0; round < 2; round++) {
			ppe_test_tally_load(y, PPE_TEST_PORT);
			for (k = 0; k < 20; k++)
				ppe_test_tally_send(y, PPE_TEST_PORT, dscps[k % 2]);
			netif_tx_stop_all_queues(wan);
			for (k = 0; k < 60; k++) {
				len = ppe_test_flow_by_host(c->t, &c->t->conn[0].way[0],
							    &odds[k % 2], 0);
				ppe_test_tally_add(y, dscps[k % 2], 1, len);
			}
			netif_tx_wake_all_queues(wan);
			ppe_test_tally_settle(y);
			ppe_test_tally_load(y, PPE_TEST_PORT);
			for (k = 0; k < 20; k++)
				ppe_test_tally_send(y, PPE_TEST_PORT, dscps[k % 2]);

			/* A tin has what came to it, and the qdisc what has left. */
			q = ppe_test_qdisc_get(c->n, wan);
			drops = q.drops - y->drops;
			KUNIT_EXPECT_GT_MSG(test, drops, 10, "mode %u", modes[i]);
			KUNIT_EXPECT_LT_MSG(test, drops, 60, "mode %u", modes[i]);
			y->drops = q.drops;
			y->packets -= drops;
			y->bytes -= (u64)drops * len;
			for (k = 0, drops = 0; k < q.tins; k++) {
				y->tin[k].drops = q.tin[k].drops;
				drops += q.tin[k].drops;
			}
			KUNIT_EXPECT_EQ_MSG(test, drops, q.drops, "mode %u", modes[i]);
			ppe_test_tally_is(y, "a full cake");
		}
	}
	ppe_test_tally_stop(y);
}

/**
 * struct ppe_test_chatter - a router that sends all the time
 * @t: connections, of which it sends packets of the first one
 * @dscp: of those
 * @packets: that it has sent
 * @len: bytes of each
 */
struct ppe_test_chatter {
	struct ppe_test_flows *t;
	u8 dscp;
	unsigned int packets;
	unsigned int len;
};

static int ppe_test_chat(void *data)
{
	struct ppe_test_chatter *h = data;
	const struct ppe_test_odd odd = { "in between", .len = 200, .tos = h->dscp << 2 };

	while (!kthread_should_stop()) {
		h->len = ppe_test_flow_by_host(h->t, &h->t->conn[0].way[0], &odd, 0);
		h->packets++;
		usleep_range(20, 50);
	}

	return 0;
}

/* The router goes on sending while the cake changes, by the shaper and around it. */
static void ppe_test_tc_meanwhile(struct kunit *test)
{
	static const u32 modes[] = {
		CAKE_DIFFSERV_DIFFSERV4, CAKE_DIFFSERV_DIFFSERV3, CAKE_DIFFSERV_DIFFSERV4,
		CAKE_DIFFSERV_BESTEFFORT,
	};
	static const u8 dscps[] = { 0, 46 };
	struct ppe_test_tally *y = ppe_test_tally_start(test);
	struct ppe_test_tc *c = y->c;
	struct net_device *wan = ppe_test_tc_dev(c, PPE_TEST_WAN);
	struct ppe_test_chatter *h = kunit_kzalloc(test, sizeof(*h), GFP_KERNEL);
	unsigned int i, k, n, packets;
	struct task_struct *task;
	struct ppe_test_qdisc q;
	u64 bytes;

	KUNIT_ASSERT_NOT_NULL(test, h);
	h->t = c->t;
	for (i = 0; i < ARRAY_SIZE(dscps); i++) {
		h->dscp = dscps[i];
		ppe_test_tally_mode(y, true, CAKE_DIFFSERV_BESTEFFORT, false);
		for (k = 0; k < 50; k++)
			ppe_test_tally_send(y, PPE_TEST_PORT, dscps[i]);
		for (k = 0; k < 12; k++) {
			const struct ppe_test_attr more[] = {
				PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, modes[k % 4]), {}
			};
			int ret;

			h->packets = 0;
			task = kthread_run(ppe_test_chat, h, "ppe-chat");
			KUNIT_ASSERT_FALSE(test, IS_ERR(task));
			usleep_range(2000, 3000);
			ret = ppe_test_cake(c, PPE_TEST_WAN, false, more);
			usleep_range(2000, 3000);
			kthread_stop(task);
			KUNIT_EXPECT_EQ(test, ret, 0);
			ppe_test_tally_settle(y);
			/* What a tin had too much is taken off what a flow sends later. */
			for (n = 0; n < 8; n++)
				ppe_test_tally_send(y, PPE_TEST_PORT, dscps[i]);
			y->packets += h->packets;
			y->bytes += (u64)h->packets * h->len;
			q = ppe_test_qdisc_get(c->n, wan);
			/* One at either end that is on its way is counted twice, or by none. */
			KUNIT_EXPECT_LE_MSG(test, abs_diff(q.packets, y->packets), 2,
					    "DSCP %u, change %u, %u in between", dscps[i], k,
					    h->packets);
			KUNIT_EXPECT_EQ_MSG(test, q.bytes - y->bytes,
					    (q.packets - y->packets) * h->len,
					    "DSCP %u, change %u", dscps[i], k);
			y->packets = q.packets;
			y->bytes = q.bytes;
			/* The others do not list all the tins that cake has. */
			if (modes[k % 4] != CAKE_DIFFSERV_DIFFSERV4)
				continue;
			for (n = 0, packets = 0, bytes = 0; n < q.tins; n++) {
				packets += q.tin[n].packets;
				bytes += q.tin[n].bytes;
			}
			KUNIT_EXPECT_EQ_MSG(test, packets, y->packets,
					    "DSCP %u, change %u, %u in between", dscps[i], k,
					    h->packets);
			KUNIT_EXPECT_EQ_MSG(test, bytes, y->bytes, "DSCP %u, change %u",
					    dscps[i], k);
		}
	}
	ppe_test_tally_stop(y);
}

/*
 * The rule that has the switch shape what arrives goes and comes again. The cakes stay, and
 * have counted all that was shaped, whether someone looked just before or not.
 */
static void ppe_test_tc_again(struct kunit *test)
{
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	struct ppe_test_tin sent[PPE_SHAPE_DIRS] = {};
	struct ppe_test_flows *t = c->t;
	const struct ppe_test_odd odd = { "to be counted", .len = 700 };
	static const unsigned int port[] = {
		[PPE_SHAPE_DOWN] = 0, [PPE_SHAPE_UP] = PPE_TEST_WAN,
	};
	unsigned int i, k, dir, on;

	KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_WAN, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, true, true), 0);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
		KUNIT_ASSERT_EQ(test, ppe_test_cake(c, port[dir], true, NULL), 0);
	t->shaped[PPE_SHAPE_UP] = PPE_TEST_WAN;
	for (i = 0; i < 12; i++) {
		on = !(i & 1);
		if (i)
			KUNIT_ASSERT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, true, on), 0);
		t->shaped[PPE_SHAPE_DOWN] = on ? PPE_TEST_WAN : 0;
		ppe_test_tc_flows(c, on ? "with the rule" : "without it");
		for (k = 0; k < 14; k++) {
			unsigned int len;

			dir = k & 1;
			len = ppe_test_flow_send(t, &t->conn[0].way[dir == PPE_SHAPE_DOWN], &odd,
						 false, false, "to be counted");
			if (dir == PPE_SHAPE_DOWN && !on)
				continue;
			sent[dir].packets++;
			sent[dir].bytes += len;
		}
		for (dir = 0; i % 3 && dir < PPE_SHAPE_DIRS; dir++) {
			struct net_device *dev = ppe_test_tc_dev(c, port[dir]);
			struct ppe_test_qdisc q = ppe_test_qdisc_get(c->n, dev);

			KUNIT_EXPECT_EQ_MSG(test, q.packets, sent[dir].packets,
					    "direction %u, %u", dir, i);
			KUNIT_EXPECT_EQ_MSG(test, q.bytes, sent[dir].bytes, "direction %u, %u",
					    dir, i);
			if (!q.offload)
				continue;
			KUNIT_EXPECT_EQ_MSG(test, q.tin[0].packets, sent[dir].packets,
					    "direction %u, %u", dir, i);
			KUNIT_EXPECT_EQ_MSG(test, q.tin[0].bytes, sent[dir].bytes,
					    "direction %u, %u", dir, i);
		}
	}
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
		KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, port[dir]), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_clsact_del(c, PPE_TEST_WAN), 0);
	t->shaped[PPE_SHAPE_UP] = 0;
	t->shaped[PPE_SHAPE_DOWN] = 0;
	ppe_test_tc_stop(c);
}

/*
 * Counters that go past 2^31 and 2^32 packets, seen by tc all the time or not for that
 * long. The switch's own are looked at in between, as they are ten times a second.
 */
static void ppe_test_tc_long(struct kunit *test)
{
	static const u8 steps[] = { 1, 9, 17 };
	const u32 step = BIT(28);
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	struct ppe_model *m = c->n->hw->m;
	struct ppe_test_qdisc q, was;
	unsigned int dir, i, k, tag;
	struct ppe_shape_stats st;
	struct net_device *dev;
	u64 packets, bytes;

	KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_WAN, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, true, true), 0);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		dev = ppe_test_tc_dev(c, dir == PPE_SHAPE_UP ? PPE_TEST_WAN : 0);
		c->t->shaped[dir] = PPE_TEST_WAN;
		c->t->classes[dir] = 1;
		c->t->ds3[dir] = false;
		KUNIT_ASSERT_EQ(test, ppe_test_cake(c, dir == PPE_SHAPE_UP ? PPE_TEST_WAN : 0,
						    true, NULL), 0);
		ppe_test_tc_flows(c, "a long time");
		packets = 3;
		bytes = ppe_test_tc_send(c, dir, 3, 0);
		if (dir == PPE_SHAPE_UP) {
			const struct ppe_test_odd odd = { "of the router", .len = 500 };

			bytes += ppe_test_flow_by_host(c->t, &c->t->conn[0].way[0], &odd, 0);
			packets++;
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_flow_sent(c->t)));
		}
		/* A frame in the loop has two tags, which it is not to be counted with. */
		tag = dir == PPE_SHAPE_DOWN ? 8 : 0;
		was = ppe_test_tc_sum(c, dev, packets, bytes, "at first");
		for (i = 0; i < 40; i++) {
			for (k = 0; k < steps[i < 20 ? 0 : i % 2 + 1]; k++) {
				scoped_guard(spinlock_irqsave, &m->lock) {
					u32 *e = ppe_model_entry(m, PPE_TBL_QUEUE_TX_CNT, m->queue);
					u64 b = (e[1] | (u64)e[2] << 32) + step * (100ULL + tag);

					e[0] += step;
					e[1] = b;
					e[2] = b >> 32 & 0xff;
				}
				packets += step;
				bytes += step * 100ULL;
				ppe_shape_get_stats(m->ppe, dir, &st);
			}
			q = ppe_test_qdisc_get(c->n, dev);
			KUNIT_EXPECT_EQ_MSG(test, q.packets, packets, "direction %u, %u", dir, i);
			KUNIT_EXPECT_EQ_MSG(test, q.bytes, bytes, "direction %u, %u", dir, i);
			/* cake has no more bits for the packets of a tin. */
			KUNIT_EXPECT_EQ_MSG(test, q.tin[0].packets, (u32)packets,
					    "direction %u, %u", dir, i);
			KUNIT_EXPECT_EQ_MSG(test, q.tin[0].bytes, bytes, "direction %u, %u", dir,
					    i);
			KUNIT_EXPECT_GT(test, q.packets, was.packets);
			was = q;
		}
		KUNIT_ASSERT_EQ(test, ppe_test_cake_del(c, dir == PPE_SHAPE_UP ? PPE_TEST_WAN : 0),
				0);
		c->t->shaped[dir] = 0;
	}
	KUNIT_ASSERT_EQ(test, ppe_test_clsact_del(c, PPE_TEST_WAN), 0);
	ppe_test_tc_stop(c);
}

/**
 * struct ppe_test_poll - a sender that is there whenever the shaper looks for hits
 * @m: the model
 * @port: where it sends
 * @len: of its packet
 * @lost: when one was dropped
 * @frame: the packet
 */
struct ppe_test_poll {
	struct ppe_model *m;
	unsigned int port;
	unsigned int len;
	ktime_t lost;
	u8 frame[ETH_FRAME_LEN];
};

/*
 * To drop one packet the timer opens a rule and waits for its hit, for some microseconds. A
 * sender on another core would have to run just then, which a busy PC does not grant.
 */
static bool ppe_test_poll_peek(void *arg, u32 reg, u32 *val)
{
	struct ppe_test_poll *p = arg;
	const struct ppe_tbl *t = &p->m->ppe->tbl[PPE_TBL_ACL_CNT];
	struct ppe_model_fwd f = {};

	if (in_task() || p->lost || reg < t->base || reg >= t->base + t->count * t->stride ||
	    (reg - t->base) % t->stride)
		return false;
	ppe_model_l2_rx(p->m, p->port, p->frame, p->len, PPE_HOST_RXDESC(0), &f);
	if (f.dropped)
		p->lost = ktime_get();

	return false;
}

/*
 * The delay that is allowed and the time that senders have. The switch marks at 1.4
 * times half of what cake is told, or of two packets, and it tells a sender that
 * knows no marks after a fifth of the time. At 100 Mbit/s a buffer of 256 bytes
 * takes 20.48 us. The mark comes at once if the client was not told for 16 times that
 * long.
 */
static void ppe_test_tc_delay(struct kunit *test)
{
	/* Three times the target, which is at least the time of two packets of 7 buffers */
	static const struct {
		u32 target;
		u32 hard;
	} rows[] = { { 10000, 30000 }, { 4000, 12000 }, { 100, 860 } };
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	const struct ppe_test_way *w = &c->t->conn[0].way[0];
	const struct ppe_test_odd plain = { "without ECN", .len = 1200 };
	struct net_device *wan = ppe_test_tc_dev(c, PPE_TEST_WAN);
	struct ppe_model *m = c->n->hw->m;
	unsigned int i, queue, k, hard, less, all = m->ppe->soc->buffers - 200;
	struct ppe_test_poll *p = kunit_kzalloc(test, sizeof(*p), GFP_KERNEL);
	u32 marks, drops, us;
	ktime_t from;

	KUNIT_ASSERT_NOT_NULL(test, p);
	/* 0 is the time when a client is told that never was. */
	while (ktime_get_ns() < 16 * 400 * (u64)NSEC_PER_MSEC)
		msleep(100);
	c->t->shaped[PPE_SHAPE_UP] = PPE_TEST_WAN;
	c->t->classes[PPE_SHAPE_UP] = 1;
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		KUNIT_ASSERT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, false + !i,
						    (struct ppe_test_attr[]) {
				PPE_TEST_U32(TCA_CAKE_TARGET, rows[i].target),
				PPE_TEST_U32(TCA_CAKE_RTT, 2000000), {} }), 0);
		queue = ppe_test_shape_load(c->t, w);
		/* A flow that begins is told at once. */
		for (k = 0; k < 50; k++) {
			usleep_range(5000, 6000);
			ppe_test_shape_feed(c->t, w);
		}
		marks = ppe_test_tc_marks(c, wan);
		/* 256 bytes take 20.48 us, and half of the memory is enough. */
		hard = min(rows[i].hard * 100 / 2048, all / 2);
		/* The packet that is sent may wait on top of that when the shaper looks. */
		less = hard * 96 / 100 - 7;
		ppe_model_waits(m, queue, less);
		for (k = 0; k < 10; k++) {
			usleep_range(5000, 6000);
			ppe_test_shape_feed(c->t, w);
		}
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_tc_marks(c, wan), marks,
				    "%u us", rows[i].target);
		ppe_model_waits(m, queue, hard * 104 / 100 + 1 - less);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(({
			ppe_test_shape_feed(c->t, w);
			ppe_test_tc_marks(c, wan) != marks;
		})), "%u us", rows[i].target);
		ppe_model_waits(m, queue, -(int)(hard * 104 / 100 + 1));
	}

	/* The first drop is after the interval. The guest may be late, but not early. */
	KUNIT_ASSERT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, false, (struct ppe_test_attr[]) {
			PPE_TEST_U32(TCA_CAKE_TARGET, 4000),
			PPE_TEST_U32(TCA_CAKE_RTT, 2000000), {} }), 0);
	/* 4 ms are 195 buffers. */
	queue = ppe_test_shape_load(c->t, w);
	drops = ppe_test_tc_drops(c, wan);
	p->m = m;
	p->port = w->port;
	p->len = ppe_test_packet(p->frame, w, &plain, false, 1);
	from = ktime_get();
	ppe_model_waits(m, queue, 260);
	m->peek_arg = p;
	/* Pairs with ppe_model_read(). */
	smp_store_release(&m->peek, ppe_test_poll_peek);
	while (!READ_ONCE(p->lost) && ktime_us_delta(ktime_get(), from) < 5 * USEC_PER_SEC) {
		usleep_range(1000, 2000);
		ppe_test_flow_drain(c->t);
	}
	us = ktime_us_delta(READ_ONCE(p->lost), from);
	WRITE_ONCE(m->peek, NULL);
	KUNIT_EXPECT_GE(test, us, 1990000);
	KUNIT_EXPECT_LE(test, us, 2600000);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_tc_drops(c, wan) == drops + 1));
	ppe_model_waits(m, queue, -260);

	c->t->shaped[PPE_SHAPE_UP] = 0;
	KUNIT_ASSERT_EQ(test, ppe_test_cake_del(c, PPE_TEST_WAN), 0);
	ppe_test_tc_stop(c);
}

/**
 * struct ppe_test_midway - somebody who sends while the driver is asked for its counters
 * @y: what is to be counted
 * @asks: who asks
 * @held: the driver's lock is taken
 * @len: bytes that were sent, 0 if nobody waited for the lock
 */
struct ppe_test_midway {
	struct ppe_test_tally *y;
	struct task_struct *asks;
	struct completion held;
	unsigned int len;
};

static int ppe_test_midway_send(void *data)
{
	const struct ppe_test_odd odd = { "midway", .len = 200 };
	struct ppe_test_midway *b = data;
	struct ppe_test_flows *t = b->y->c->t;
	struct ppe *ppe = t->n->hw->ppe;

	mutex_lock(&ppe->conf);
	complete(&b->held);
	if (ppe_test_wait(READ_ONCE(b->asks->__state) == TASK_UNINTERRUPTIBLE)) {
		b->len = ppe_test_flow_by_host(t, &t->conn[0].way[0], &odd, 0);
		if (!ppe_test_wait(ppe_test_flow_sent(t)))
			b->len = 0;
	}
	mutex_unlock(&ppe->conf);

	return 0;
}

/*
 * ARP is control traffic for cake, and best effort for the switch, which finds no DSCP in it.
 * The voice that flows have sent before is not taken for it.
 */
static void ppe_test_tally_beside(struct ppe_test_tally *y)
{
	struct net_device *wan = ppe_test_tc_dev(y->c, PPE_TEST_WAN);
	struct Qdisc *cake = rcu_access_pointer(wan->qdisc);
	unsigned int i, k, tin = ppe_test_tally_tin(y, 56);
	struct kunit *test = y->c->n->test;
	struct ppe_test_qdisc q, was;

	for (k = 0; k < 5; k++)
		ppe_test_tally_send(y, PPE_TEST_PORT, 46);
	ppe_test_tally_is(y, "voice");
	was = ppe_test_qdisc_get(y->c->n, wan);
	for (k = 0; k < 3; k++) {
		ppe_test_tally_raw(y, ETH_P_ARP, ppe_test_arp, sizeof(ppe_test_arp));
		/* Without a look at the counters, which would find it in one of them only */
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(!READ_ONCE(cake->q.qlen) &&
						      !qdisc_is_running(cake)));
		q = ppe_test_qdisc_get(y->c->n, wan);
		KUNIT_EXPECT_EQ_MSG(test, q.packets, y->packets, "mode %u, %u", y->mode, k);
		KUNIT_EXPECT_EQ_MSG(test, q.bytes, y->bytes, "mode %u, %u", y->mode, k);
		for (i = 0; i < q.tins; i++) {
			KUNIT_EXPECT_EQ_MSG(test, q.tin[i].packets,
					    was.tin[i].packets + (i == tin),
					    "mode %u, tin %u, %u", y->mode, i, k);
			KUNIT_EXPECT_EQ_MSG(test, q.tin[i].bytes,
					    was.tin[i].bytes + (i == tin ? ETH_ZLEN : 0),
					    "mode %u, tin %u, %u", y->mode, i, k);
		}
		was = q;
	}
}

/*
 * A packet of the router passes the cake and the switch while the counters are read, those of
 * one before the packet and those of the other behind it. It is still one packet.
 */
static void ppe_test_tc_midway(struct kunit *test)
{
	static const u32 modes[] = { CAKE_DIFFSERV_BESTEFFORT, CAKE_DIFFSERV_DIFFSERV3,
				     CAKE_DIFFSERV_DIFFSERV4 };
	static const u8 dscps[] = { 0, 8, 46 };
	struct ppe_test_tally *y = ppe_test_tally_start(test);
	struct ppe_test_midway b = { .y = y, .asks = current };
	struct ppe_test_tc *c = y->c;
	struct net_device *wan = ppe_test_tc_dev(c, PPE_TEST_WAN);
	struct tc_cake_qopt_offload opt = {
		.command = TC_CAKE_XSTATS,
		.parent = TC_H_ROOT,
	};
	struct tc_cake_xstats x[TC_CAKE_MAX_TINS];
	struct task_struct *task;
	unsigned int i, k, n;
	int ret;

	opt.xstats = x;
	for (i = 0; i < ARRAY_SIZE(modes); i++) {
		ppe_test_tally_mode(y, true, modes[i], false);
		ppe_test_tally_load(y, PPE_TEST_PORT);
		opt.handle = c->handle;
		for (k = 0; k < ARRAY_SIZE(dscps); k++) {
			ppe_test_tally_send(y, PPE_TEST_ROUTER, dscps[k]);
			ppe_test_tally_send(y, PPE_TEST_PORT, dscps[k]);
			ppe_test_tally_settle(y);
			ppe_test_tally_is(y, "before");

			/* The tins come from cake, which has read them by then. */
			memset(x, 0, sizeof(x));
			for (n = 0; n < ARRAY_SIZE(y->own); n++) {
				x[n].packets = y->own[n].packets;
				x[n].bytes = y->own[n].bytes;
			}
			ppe_test_tally_send(y, PPE_TEST_ROUTER, dscps[k]);
			rtnl_lock();
			ret = ppe_tc_setup(c->n->hw->ppe, PPE_SHAPE_UP, netdev_priv(wan),
					   TC_SETUP_QDISC_CAKE, &opt);
			rtnl_unlock();
			KUNIT_EXPECT_EQ(test, ret, 0);
			ppe_test_tally_is(y, "midway to the tins");
			ppe_test_tally_send(y, PPE_TEST_PORT, dscps[k]);
			ppe_test_tally_is(y, "after the tins");
		}

		/* The driver waits for its lock before it reads the switch. */
		init_completion(&b.held);
		b.len = 0;
		task = kthread_run(ppe_test_midway_send, &b, "ppe-midway");
		KUNIT_ASSERT_FALSE(test, IS_ERR(task));
		get_task_struct(task);
		wait_for_completion(&b.held);
		ppe_test_qdisc_get(c->n, wan);
		kthread_stop_put(task);
		KUNIT_EXPECT_NE(test, b.len, 0);
		ppe_test_tally_own(y, 0, 1, b.len);
		ppe_test_tally_is(y, "midway to the sum");
		ppe_test_tally_send(y, PPE_TEST_PORT, 0);
		ppe_test_tally_is(y, "after the sum");
		ppe_test_tally_beside(y);
	}
	ppe_test_tally_stop(y);
}

/* What no qdisc of today asks for */
static void ppe_test_tc_calls(struct kunit *test)
{
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	struct ppe *ppe = c->n->hw->ppe;
	struct ppe_port *port = netdev_priv(ppe_test_tc_dev(c, PPE_TEST_WAN));
	struct tc_cls_matchall_offload f = {
		.command = TC_CLSMATCHALL_STATS,
		.common.protocol = htons(ETH_P_ALL),
		.cookie = 3,
	};
	struct flow_cls_offload flower = { .command = FLOW_CLS_STATS, .cookie = 3 };
	struct tc_cake_qopt_offload opt = { .parent = TC_H_ROOT };
	struct tc_cake_xstats x[TC_CAKE_MAX_TINS] = {};
	struct tc_query_caps_base query = { .type = TC_SETUP_QDISC_TAPRIO };
	static const enum tc_setup_type trees[] = {
		TC_SETUP_QDISC_TBF, TC_SETUP_QDISC_ETS, TC_SETUP_QDISC_PRIO, TC_SETUP_QDISC_MQPRIO,
	};
	struct flow_block_offload bo = {
		.command = FLOW_BLOCK_BIND,
		.binder_type = FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS,
		.net = &init_net,
	};
	struct flow_block block;
	struct flow_block_cb *cb;
	unsigned int i;

	flow_block_init(&block);
	INIT_LIST_HEAD(&bo.cb_list);
	bo.block = &block;
	rtnl_lock();
	KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_UP, port, TC_SETUP_QDISC_RED, NULL),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_DOWN, NULL, TC_SETUP_QDISC_RED, NULL),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_DOWN, NULL, TC_SETUP_BLOCK, &bo),
			-EOPNOTSUPP);
	for (i = 0; i < ARRAY_SIZE(trees); i++)
		KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_DOWN, NULL, trees[i], NULL),
				-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_UP, port, TC_QUERY_CAPS, &query),
			-EOPNOTSUPP);

	/* Nothing is there to be asked about, and then somebody else's is. */
	for (i = TC_CAKE_DESTROY; i <= TC_CAKE_XSTATS + 1; i++) {
		opt.command = i;
		KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_UP, port, TC_SETUP_QDISC_CAKE,
						   &opt), -EOPNOTSUPP);
	}
	rtnl_unlock();

	/* One that waits for its port knows nothing. */
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, 0, true, NULL), 0);
	rtnl_lock();
	opt.handle = c->handle;
	opt.xstats = x;
	for (i = TC_CAKE_STATS; i <= TC_CAKE_XSTATS; i++) {
		opt.command = i;
		KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_DOWN, NULL, TC_SETUP_QDISC_CAKE,
						   &opt), -EOPNOTSUPP);
	}
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, true, NULL), 0);
	rtnl_lock();
	opt.handle = c->handle + 0x10000;
	for (i = TC_CAKE_DESTROY; i <= TC_CAKE_XSTATS + 1; i++) {
		opt.command = i;
		KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_UP, port, TC_SETUP_QDISC_CAKE,
						   &opt), -EOPNOTSUPP);
	}
	opt.handle = c->handle;
	opt.command = TC_CAKE_XSTATS + 1;
	KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_UP, port, TC_SETUP_QDISC_CAKE, &opt),
			-EOPNOTSUPP);
	opt.command = TC_CAKE_XSTATS;
	opt.xstats = x;
	KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_UP,
					   netdev_priv(ppe_test_tc_dev(c, PPE_TEST_ALT)),
					   TC_SETUP_QDISC_CAKE, &opt), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_UP, port, TC_SETUP_QDISC_CAKE, &opt), 0);

	/* A block of rules of other kinds */
	KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_UP, port, TC_SETUP_BLOCK, &bo), 0);
	if (!list_empty(&bo.cb_list)) {
		cb = list_first_entry(&bo.cb_list, struct flow_block_cb, list);
		KUNIT_EXPECT_EQ(test, cb->cb(TC_SETUP_CLSMATCHALL, &f, cb->cb_priv), -ENOENT);
		KUNIT_EXPECT_EQ(test, cb->cb(TC_SETUP_CLSFLOWER, &flower, cb->cb_priv), -ENOENT);
		flower.command = FLOW_CLS_TMPLT_CREATE;
		KUNIT_EXPECT_EQ(test, cb->cb(TC_SETUP_CLSFLOWER, &flower, cb->cb_priv),
				-EOPNOTSUPP);
		f.command = TC_CLSMATCHALL_STATS + 1;
		KUNIT_EXPECT_EQ(test, cb->cb(TC_SETUP_CLSMATCHALL, &f, cb->cb_priv), -EOPNOTSUPP);
		/* The same rule once more */
		f.command = TC_CLSMATCHALL_REPLACE;
		f.cookie = 2;
		f.rule = flow_rule_alloc(1);
		if (f.rule) {
			f.rule->action.entries[0].id = FLOW_ACTION_REDIRECT;
			f.rule->action.entries[0].dev = c->in;
			for (i = 0; i < 2; i++)
				KUNIT_EXPECT_EQ(test, cb->cb(TC_SETUP_CLSMATCHALL, &f,
							     cb->cb_priv), 0);
			f.command = TC_CLSMATCHALL_DESTROY;
			KUNIT_EXPECT_EQ(test, cb->cb(TC_SETUP_CLSMATCHALL, &f, cb->cb_priv), 0);
			kfree(f.rule);
		}
		f.command = TC_CLSMATCHALL_DESTROY;
		f.cookie = 1;
		KUNIT_EXPECT_EQ(test, cb->cb(TC_SETUP_CLSMATCHALL, &f, cb->cb_priv), -ENOENT);
		list_splice_init(&bo.cb_list, &block.cb_list);
		bo.command = FLOW_BLOCK_UNBIND;
		KUNIT_EXPECT_EQ(test, 0,
				ppe_tc_setup(ppe, PPE_SHAPE_UP, port, TC_SETUP_BLOCK, &bo));
		list_del(&cb->list);
		flow_block_cb_free(cb);
	}
	bo.command = FLOW_BLOCK_BIND;
	bo.binder_type = FLOW_BLOCK_BINDER_TYPE_RED_EARLY_DROP;
	KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_UP, port, TC_SETUP_BLOCK, &bo),
			-EOPNOTSUPP);
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, PPE_TEST_WAN), 0);
	ppe_test_tc_stop(c);
}

/*
 * The kernel carries out rules of every kind that the switch does not know, and has to
 * see the packets as long as there is one.
 */
static void ppe_test_tc_kinds(struct kunit *test)
{
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	struct ppe *ppe = c->n->hw->ppe;
	struct ppe_port *port[2] = {
		netdev_priv(ppe_test_tc_dev(c, PPE_TEST_WAN)),
		netdev_priv(ppe_test_tc_dev(c, PPE_TEST_ALT)),
	};
	static struct flow_dissector nothing;
	struct tc_cls_matchall_offload all = { .common.protocol = htons(ETH_P_ALL) };
	struct flow_cls_offload flower = {};
	struct tc_cls_u32_offload u32_ = {};
	struct tc_cls_bpf_offload bpf = {};
	const struct {
		enum tc_setup_type type;
		void *data;
	} kinds[] = {
		{ TC_SETUP_CLSMATCHALL, &all }, { TC_SETUP_CLSFLOWER, &flower },
		{ TC_SETUP_CLSU32, &u32_ }, { TC_SETUP_CLSBPF, &bpf },
	};
	/* Rules that come (1, 2), that go (-1, -2), and what is no change (0) */
	static const s8 steps[] = { 0, 1, 0, 1, 2, -1, -1, 0, -2, 0 };
	/* Of two ports, for each way */
	struct flow_block_cb *cb[2 * 2];
	struct flow_block block[2 * 2];
	static const struct {
		u8 block;
		u8 kind;
		u8 cookie;
	} many[] = {
		{ 0, 1, 1 }, { 1, 1, 1 }, { 0, 0, 1 }, { 2, 1, 1 }, { 0, 1, 2 }, { 3, 2, 1 },
	};
	struct ppe_test_fail fail;
	unsigned int out, i, k, on;
	char what[48];
	void *prog;
	s8 step;
	int ret;

	rtnl_lock();
	for (i = 0; i < ARRAY_SIZE(cb); i++) {
		struct flow_block_offload bo = {
			.command = FLOW_BLOCK_BIND,
			.binder_type = i % 2 ? FLOW_BLOCK_BINDER_TYPE_CLSACT_EGRESS :
					       FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS,
			.net = &init_net,
			.block = &block[i],
		};

		flow_block_init(&block[i]);
		INIT_LIST_HEAD(&bo.cb_list);
		KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_UP, port[i / 2], TC_SETUP_BLOCK,
						   &bo), 0);
		cb[i] = list_first_entry_or_null(&bo.cb_list, struct flow_block_cb, list);
		list_splice(&bo.cb_list, &block[i].cb_list);
	}
	rtnl_unlock();
	for (i = 0; i < ARRAY_SIZE(cb); i++)
		KUNIT_ASSERT_NOT_NULL(test, cb[i]);

	/* The switch has no such action. */
	all.rule = flow_rule_alloc(1);
	KUNIT_ASSERT_NOT_NULL(test, all.rule);
	all.rule->action.entries[0].id = FLOW_ACTION_WAKE;
	flower.rule = all.rule;
	flower.rule->match.dissector = &nothing;

	for (k = 0; k < ARRAY_SIZE(kinds) * 2 * ARRAY_SIZE(steps); k++) {
		i = k % ARRAY_SIZE(steps);
		out = k / ARRAY_SIZE(steps) % 2;
		step = steps[i];
		all.command = step > 0 ? TC_CLSMATCHALL_REPLACE : step ? TC_CLSMATCHALL_DESTROY :
					 TC_CLSMATCHALL_STATS;
		/* The driver has no rule 0. */
		all.cookie = abs(step) ?: 3;
		flower.command = step > 0 ? FLOW_CLS_REPLACE : step ? FLOW_CLS_DESTROY :
					    FLOW_CLS_STATS;
		flower.cookie = abs(step) ?: 3;
		/* A change of the rule, or a table of them */
		u32_.command = step > 0 ? i % 2 ? TC_CLSU32_NEW_KNODE : TC_CLSU32_REPLACE_KNODE :
			       step ? TC_CLSU32_DELETE_KNODE : TC_CLSU32_NEW_HNODE;
		u32_.knode.handle = abs(step);
		/* One program after the other */
		prog = (void *)(long)abs(step);
		bpf.command = step ? TC_CLSBPF_OFFLOAD : TC_CLSBPF_STATS;
		bpf.prog = step > 0 ? prog : NULL;
		bpf.oldprog = step > 0 ? NULL : prog;
		rtnl_lock();
		ret = cb[out]->cb(kinds[k / (2 * ARRAY_SIZE(steps))].type,
				  kinds[k / (2 * ARRAY_SIZE(steps))].data, cb[out]->cb_priv);
		rtnl_unlock();
		/* The switch could have had these. */
		KUNIT_EXPECT_EQ(test, ret, k < 3 * ARRAY_SIZE(steps) && step <= 0 ? -ENOENT :
										    -EOPNOTSUPP);
		snprintf(what, sizeof(what), "kind %zu, out %u, step %u",
			 k / (2 * ARRAY_SIZE(steps)), out, i);
		c->soft[out] = i && i < 8 ? BIT(PPE_TEST_WAN) : 0;
		c->ops += !step ? 0 : 1;
		ppe_test_tc_is(c, 0, 0, what);
	}

	/* A program takes the place of another one, and then goes as well. */
	for (i = 0; i < 3; i++) {
		bpf.command = TC_CLSBPF_OFFLOAD;
		bpf.prog = i < 2 ? (void *)(i + 1L) : NULL;
		bpf.oldprog = i ? (void *)(long)i : NULL;
		rtnl_lock();
		KUNIT_EXPECT_EQ(test, cb[0]->cb(TC_SETUP_CLSBPF, &bpf, cb[0]->cb_priv),
				-EOPNOTSUPP);
		/* Neither is a kind that is no rule. */
		KUNIT_EXPECT_EQ(test, cb[0]->cb(TC_SETUP_FT, &flower, cb[0]->cb_priv),
				-EOPNOTSUPP);
		rtnl_unlock();
		c->soft[0] = i < 2 ? BIT(PPE_TEST_WAN) : 0;
		c->ops++;
		ppe_test_tc_is(c, 0, 0, "one program after the other");
	}

	/* The same number stands for another rule in another place. All come and then go. */
	for (k = 0, on = 0; k < 2 * ARRAY_SIZE(many); k++) {
		i = k % ARRAY_SIZE(many);
		on ^= BIT(i);
		all.command = on & BIT(i) ? TC_CLSMATCHALL_REPLACE : TC_CLSMATCHALL_DESTROY;
		all.cookie = many[i].cookie;
		flower.command = on & BIT(i) ? FLOW_CLS_REPLACE : FLOW_CLS_DESTROY;
		flower.cookie = many[i].cookie;
		u32_.command = on & BIT(i) ? TC_CLSU32_NEW_KNODE : TC_CLSU32_DELETE_KNODE;
		u32_.knode.handle = many[i].cookie;
		rtnl_lock();
		cb[many[i].block]->cb(kinds[many[i].kind].type, kinds[many[i].kind].data,
				      cb[many[i].block]->cb_priv);
		rtnl_unlock();
		memset(c->soft, 0, sizeof(c->soft));
		for (i = 0; i < ARRAY_SIZE(many); i++)
			if (on & BIT(i))
				c->soft[many[i].block % 2] |=
					BIT(many[i].block / 2 ? PPE_TEST_ALT : PPE_TEST_WAN);
		c->ops++;
		snprintf(what, sizeof(what), "rules %x", on);
		ppe_test_tc_is(c, 0, 0, what);
	}

	/* A rule that there is no memory for is forgotten, and can still go. */
	flower.command = FLOW_CLS_REPLACE;
	ppe_test_fail_under(test, &fail, PPE_TEST_SLAB, "ppe_tc_block_cb");
	rtnl_lock();
	ret = cb[0]->cb(TC_SETUP_CLSFLOWER, &flower, cb[0]->cb_priv);
	rtnl_unlock();
	/* For the rule itself, and for the note that the kernel has it */
	KUNIT_EXPECT_EQ(test, ppe_test_fail_stop(&fail), 2);
	KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
	ppe_test_tc_is(c, 0, 0, "a rule without memory");
	flower.command = FLOW_CLS_DESTROY;
	rtnl_lock();
	KUNIT_EXPECT_EQ(test, cb[0]->cb(TC_SETUP_CLSFLOWER, &flower, cb[0]->cb_priv), -ENOENT);
	rtnl_unlock();
	ppe_test_tc_is(c, 0, 0, "it is gone as well");

	rtnl_lock();
	for (i = 0; i < ARRAY_SIZE(cb); i++) {
		struct flow_block_offload bo = {
			.command = FLOW_BLOCK_UNBIND,
			.binder_type = i % 2 ? FLOW_BLOCK_BINDER_TYPE_CLSACT_EGRESS :
					       FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS,
			.net = &init_net,
			.block = &block[i],
		};

		INIT_LIST_HEAD(&bo.cb_list);
		KUNIT_EXPECT_EQ(test, ppe_tc_setup(ppe, PPE_SHAPE_UP, port[i / 2], TC_SETUP_BLOCK,
						   &bo), 0);
		list_del(&cb[i]->list);
		flow_block_cb_free(cb[i]);
	}
	rtnl_unlock();
	kfree(all.rule);
	ppe_test_tc_stop(c);
}

/* No memory, at every place where it is asked for, for each thing that tc does */
static void ppe_test_tc_memory(struct kunit *test)
{
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	struct net_device *wan = ppe_test_tc_dev(c, PPE_TEST_WAN);
	struct ppe_test_sites *sites;
	unsigned int op, k, hits;
	struct ppe_test_fail fail;
	char what[48];
	int ret, i;

	sites = kunit_kzalloc(test, sizeof(*sites), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sites);
	/* The request is made with the same memory, and has to get its own. */
	sites->driver = true;
	for (op = 0; op < 4; op++)
		for (k = 0, sites->num = 0;; k++) {
			snprintf(what, sizeof(what), "operation %u, call %u", op, k);
			if (op == 3)
				KUNIT_ASSERT_EQ(test, ppe_test_cake(c, 0, true, NULL), 0);
			if (op >= 2)
				KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_WAN, 0), 0);
			ppe_test_fail_next(test, &fail, PPE_TEST_SLAB, sites, false, 0, 1);
			if (op == 0)
				ret = ppe_test_cake(c, PPE_TEST_WAN, true, NULL);
			else if (op == 1)
				ret = ppe_test_clsact(c, PPE_TEST_WAN, 0);
			else
				ret = ppe_test_redirect(c, PPE_TEST_WAN, op == 3, true);
			hits = ppe_test_fail_stop(&fail);
			c->unsure = hits;
			i = ppe_shape_active(c->n->hw->ppe) ? PPE_TEST_WAN : 0;
			if (ret)
				KUNIT_EXPECT_EQ_MSG(test, i, 0, "%s", what);
			ppe_test_tc_is(c, op == 3 ? i : 0, op ? 0 : i, what);
			if (!hits)
				KUNIT_EXPECT_EQ_MSG(test, ret, 0, "%s", what);
			if (op == 0)
				ppe_test_cake_del(c, PPE_TEST_WAN);
			else
				ppe_test_clsact_del(c, PPE_TEST_WAN);
			if (op == 3)
				KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, 0), 0);
			c->unsure = false;
			ppe_test_tc_is(c, 0, 0, what);
			if (!hits)
				break;
			KUNIT_ASSERT_LT(test, k, 200);
		}
	KUNIT_EXPECT_FALSE(test, ppe_test_qdisc_get(c->n, wan).offload);
	ppe_test_tc_stop(c);
}

/**
 * struct ppe_test_tc_state - what a user has configured
 * @feature: devices that offload, by port, 0 for ppe-in0
 * @cake: devices with a cake
 * @known: devices with a cake that the switch does and was told of
 * @clsact: ports with room for rules
 * @rule: ports with a rule to ppe-in0
 * @hw: of those, the ones that only the driver has
 * @redirect: the one whose rule the driver knows
 * @up: port that is shaped
 * @down: port that is shaped the other way
 * @open: ppe-in0 is up
 */
struct ppe_test_tc_state {
	u8 feature;
	u8 cake;
	u8 known;
	u8 clsact;
	u8 rule;
	u8 hw;
	u8 redirect;
	u8 up;
	u8 down;
	bool open;
};

/* The way down starts when the switch knows a cake and a rule, unless another port is shaped. */
static void ppe_test_tc_down(struct ppe_test_tc_state *s)
{
	s->down = s->known & BIT(0) && s->redirect && (!s->up || s->up == s->redirect) ?
		  s->redirect : 0;
}

static void ppe_test_tc_step(struct ppe_test_tc *c, struct ppe_test_tc_state *s,
			     struct rnd_state *rnd, char *what, size_t len)
{
	static const u8 ports[] = { PPE_TEST_WAN, PPE_TEST_ALT, PPE_TEST_WAN, 0 };
	unsigned int port = ports[prandom_u32_state(rnd) % 4], op = prandom_u32_state(rnd) % 9;
	const struct ppe_test_attr bad[] = { PPE_TEST_U32(TCA_CAKE_WASH, 1), {} };
	struct kunit *test = c->n->test;
	bool hw = s->feature & BIT(port), ok;
	unsigned int bit = BIT(port), kind;
	int ret;

	snprintf(what, len, "operation %u of port %u", op, port);
	switch (op) {
	case 0:
	case 1:
	case 2:
		/* A cake that the switch does, or one that it does not do */
		ok = op;
		ret = ppe_test_cake(c, port, op == 2 || !(s->cake & bit), ok ? NULL : bad);
		KUNIT_EXPECT_EQ_MSG(test, ret, 0, "%s", what);
		s->cake |= bit;
		if (!hw)
			break;
		if (!port) {
			s->known = (s->known & ~BIT(0)) | ok;
			ppe_test_tc_down(s);
			break;
		}
		if (s->up && s->up != port)
			break;
		s->up = ok && (!s->down || s->down == port) ? port : 0;
		break;
	case 3:
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_cake_del(c, port),
				    s->cake & bit ? 0 : -ENOENT, "%s", what);
		s->cake &= ~bit;
		if (!port) {
			s->known = 0;
			s->down = 0;
		} else if (s->up == port) {
			s->up = 0;
		}
		break;
	case 4:
		if (!port)
			break;
		if (s->clsact & bit) {
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_clsact_del(c, port), 0, "%s", what);
			s->rule &= ~bit;
			s->hw &= ~bit;
			if (s->redirect == port) {
				s->redirect = 0;
				s->down = 0;
			}
		} else {
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_clsact(c, port, 0), 0, "%s", what);
		}
		s->clsact ^= bit;
		break;
	case 5:
	case 6:
		if (!(s->clsact & bit) || s->rule & bit)
			break;
		ok = hw && !s->redirect;
		ret = ppe_test_redirect(c, port, op == 5, true);
		KUNIT_EXPECT_EQ_MSG(test, ret, op == 6 || ok ? 0 : hw ? -EBUSY : -EOPNOTSUPP,
				    "%s", what);
		if (op == 6 || ok)
			s->rule |= bit;
		if (op == 5 && ok)
			s->hw |= bit;
		if (ok) {
			s->redirect = port;
			ppe_test_tc_down(s);
		}
		break;
	case 7:
		if (!(s->rule & bit))
			break;
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_redirect(c, port, s->hw & bit, false), 0,
				    "%s", what);
		s->rule &= ~bit;
		s->hw &= ~bit;
		if (s->redirect == port) {
			s->redirect = 0;
			s->down = 0;
		}
		break;
	case 8:
		kind = prandom_u32_state(rnd) % 3;
		if (!port && kind) {
			s->open = !s->open;
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_updown(c->n, c->in, s->open), 0,
					    "%s", what);
			break;
		}
		if (hw && kind)
			break;
		ok = !port || s->redirect != port;
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_tc_hw(c, port, !hw), hw ? ok : true, "%s", what);
		if (hw && !ok)
			break;
		s->feature ^= bit;
		if (!hw)
			break;
		if (!port) {
			s->known = 0;
			s->down = 0;
		} else if (s->up == port) {
			s->up = 0;
		}
		break;
	}
}

/* Whatever a user does, the switch and the kernel are what the last states make them. */
static void ppe_test_tc_random(struct kunit *test)
{
	static const u8 ports[] = { PPE_TEST_WAN, PPE_TEST_ALT };
	struct ppe_test_tc *c = ppe_test_tc_start(test);
	struct ppe_test_tc_state s = {
		.feature = BIT(0) | BIT(PPE_TEST_WAN) | BIT(PPE_TEST_ALT),
		.open = true,
	};
	struct rnd_state rnd;
	unsigned int i, k;
	char what[48];

	ppe_test_random(&rnd, 0x7c);
	for (i = 0; i < 400; i++) {
		ppe_test_tc_step(c, &s, &rnd, what, sizeof(what));
		snprintf(what + strlen(what), sizeof(what) - strlen(what), ", step %u", i);
		c->t->dead = s.open ? 0 : s.rule & ~s.hw;
		ppe_test_tc_is(c, s.down, s.up, what);
		for (k = 0; k < ARRAY_SIZE(ports); k++) {
			bool rule = s.rule & BIT(ports[k]);

			ppe_test_tc_host(c, ports[k], !rule ? PPE_TEST_DIRECT :
					 s.open ? PPE_TEST_THROUGH :
					 s.hw & BIT(ports[k]) ? PPE_TEST_DIRECT :
					 PPE_TEST_NOWHERE, what);
		}
	}
	for (k = 0; k < ARRAY_SIZE(ports); k++) {
		if (s.clsact & BIT(ports[k]))
			KUNIT_EXPECT_EQ(test, ppe_test_clsact_del(c, ports[k]), 0);
		if (s.cake & BIT(ports[k]))
			KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, ports[k]), 0);
	}
	if (s.cake & BIT(0))
		KUNIT_EXPECT_EQ(test, ppe_test_cake_del(c, 0), 0);
	c->t->dead = 0;
	ppe_test_tc_is(c, 0, 0, "the end");
	ppe_test_tc_stop(c);
}

/* The driver goes away while everything is in use, and frames wait in ppe-in0's cake. */
static void ppe_test_tc_gone(struct kunit *test)
{
	struct ppe_test_tc *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	const struct ppe_test_attr slow[] = {
		PPE_TEST_U64(TCA_CAKE_BASE_RATE64, 100), PPE_TEST_U32(TCA_CAKE_WASH, 1), {}
	};
	struct ppe_test_flows *t;
	unsigned int i, k;
	u8 d[ETH_ZLEN] = {};

	KUNIT_ASSERT_NOT_NULL(test, c);
	c->n = ppe_test_net_start(test, BIT(1) | BIT(PPE_TEST_WAN));
	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	t->n = c->n;
	c->t = t;
	for (i = 0; i < 3; i++) {
		rtnl_lock();
		c->in = __dev_get_by_name(&init_net, "ppe-in0");
		rtnl_unlock();
		KUNIT_ASSERT_NOT_NULL(test, c->in);
		KUNIT_ASSERT_EQ(test, ppe_test_updown(c->n, c->in, true), 0);
		KUNIT_ASSERT_FALSE(test, ppe_shape_active(c->n->hw->ppe));
		KUNIT_ASSERT_EQ(test, ppe_test_clsact(c, PPE_TEST_WAN, 0), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_redirect(c, PPE_TEST_WAN, i != 1, true), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_cake(c, PPE_TEST_WAN, true, NULL), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_cake(c, 0, true, i == 2 ? slow : NULL), 0);
		KUNIT_ASSERT_TRUE(test, ppe_shape_active(c->n->hw->ppe));
		ether_addr_copy(d, ppe_test_tc_dev(c, PPE_TEST_WAN)->dev_addr);
		d[6] = 2;
		put_unaligned_be16(PPE_TEST_ETYPE, d + 12);
		for (k = 0; k < 20; k++) {
			struct ppe_model_fwd f = {};

			KUNIT_ASSERT_TRUE(test, ppe_test_wait(ppe_model_l2_rx(c->n->hw->m,
									      PPE_TEST_WAN, d,
									      sizeof(d),
									      PPE_HOST_RXDESC(0),
									      &f)));
		}
		if (i == 2)
			KUNIT_EXPECT_GT(test, ppe_test_tc_backlog(c, c->in), 0);
		ppe_test_net_rebind(c->n);
	}
	ppe_test_net_stop(c->n);
}

/* A direction is with the switch, or stays with the kernel: the flowtable asks once more. */
static void ppe_test_tc_way(struct ppe_test_flows *t, unsigned int d, bool kept, const char *what)
{
	unsigned int i;

	for (i = 0; i < t->num; i++) {
		struct ppe_test_conn *c = &t->conn[i];
		bool in = !ppe_test_flow_call(t, &c->flow->tuplehash[d].tuple, FLOW_CLS_STATS,
					      NULL);

		if (kept)
			KUNIT_EXPECT_FALSE_MSG(t->n->test, in, "%s: flow %u, way %u", what, i, d);
		if (!in)
			KUNIT_EXPECT_EQ_MSG(t->n->test, ppe_test_flow_add(t, c, d),
					    kept ? -EOPNOTSUPP : 0, "%s: flow %u, way %u", what, i,
					    d);
		c->in[d] = !kept;
	}
}

static int ppe_test_bond_clsact(struct ppe_test_net *n, struct net_device *bond)
{
	return ppe_test_qdisc(n, bond, TC_H_CLSACT, TC_H_MAKE(TC_H_CLSACT, 0), "clsact", 0, NULL,
			      0, NLM_F_CREATE | NLM_F_EXCL);
}

/*
 * What tc does at a bond is for the kernel, whose flows have to pass there then: those from
 * and to every port that the bond has at that time.
 */
static void ppe_test_tc_bond(struct kunit *test)
{
	struct ppe_test_flows *t =
		ppe_test_flows_ports(test, BIT(2) | BIT(4) | BIT(5), 4);
	struct ppe_test_net *n = t->n;
	struct net_device *bond, *port4, *port5;
	struct ppe_test_rule r[2] = {}, only;
	struct ppe_test_side a, b, w;
	struct ppe_test_fail fail;
	unsigned int d, i;

	port4 = ppe_test_net_port(n, 4);
	port5 = ppe_test_net_port(n, 5);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 2, "dummy", NULL, 0, NULL),
			0);
	bond = ppe_test_bond(n, PPE_TEST_FOREIGN + 1, BOND_MODE_XOR, BOND_XMIT_POLICY_LAYER23);
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	b = ppe_test_port_side(t, 4, 3, 0, 0);
	for (d = 0; d < 2; d++) {
		r[d].dev = bond;
		r[d].mirror = n->dev[PPE_TEST_FOREIGN + 2];
		r[d].out = d;
	}
	/* The first one is there before the bond has a port. */
	KUNIT_ASSERT_EQ(test, ppe_test_bond_clsact(n, bond), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_rule(n, &r[0], true), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, port4, bond), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, port5, bond), 0);
	ppe_test_settled(n);
	w = ppe_test_port_side(t, 5, 2, 0, 0);
	w.l3 = bond;
	w.dev = bond;
	w.ports = BIT(4) | BIT(5);
	ether_addr_copy(w.router, bond->dev_addr);
	ppe_test_connect(&t->conn[t->num], &a, &w, false, IPPROTO_UDP, PPE_TEST_SNAT, 1);
	ppe_test_flow_fill(&t->conn[t->num++]);
	ppe_test_connect(&t->conn[t->num], &a, &w, true, IPPROTO_TCP, PPE_TEST_ROUTE, 2);
	ppe_test_flow_fill(&t->conn[t->num++]);
	ppe_test_tc_way(t, 0, false, "a rule from before");
	ppe_test_tc_way(t, 1, true, "a rule from before");
	ppe_test_flow_check(t, "a rule from before");
	KUNIT_EXPECT_EQ(test, ppe_test_rule(n, &r[0], false), 0);
	ppe_test_tc_way(t, 1, false, "the first rule is gone");
	ppe_test_flow_check(t, "the first rule is gone");

	for (d = 0; d < 2; d++) {
		/* A rule that is not for the kernel is for nobody. */
		only = r[d];
		only.flags = TCA_CLS_FLAGS_SKIP_SW;
		KUNIT_EXPECT_EQ(test, ppe_test_rule(n, &only, true), -EOPNOTSUPP);
		ppe_test_tc_way(t, !d, false, "a rule that is refused");
		KUNIT_EXPECT_EQ(test, ppe_test_rule(n, &r[d], true), 0);
		ppe_test_tc_way(t, d, false, "a rule for the other way");
		ppe_test_tc_way(t, !d, true, "a rule");
		ppe_test_flow_check(t, "a rule");

		/* The port that leaves is not the bond's any more. */
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, port4, NULL), 0);
		ppe_test_settled(n);
		for (i = 0; i < t->num; i++) {
			t->conn[i].way[0].ports = BIT(5);
			t->conn[i].way[1].port = 5;
		}
		ppe_test_tc_way(t, d, false, "a port has left");
		ppe_test_tc_way(t, !d, true, "a port has left");
		ppe_test_flow_new(t, &a, &b, false, IPPROTO_UDP, PPE_TEST_ROUTE);
		ppe_test_flow_check(t, "a port has left");
		i = t->num - 1;
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[i], 0), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[i], 1), 0);
		t->num--;
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, port4, bond), 0);
		ppe_test_settled(n);
		for (i = 0; i < t->num; i++) {
			t->conn[i].way[0].ports = w.ports;
			t->conn[i].way[1].port = 4;
		}
		ppe_test_tc_way(t, d, false, "a port is back");
		ppe_test_tc_way(t, !d, true, "a port is back");
		ppe_test_flow_check(t, "a port is back");
		if (!d)
			KUNIT_EXPECT_EQ(test, ppe_test_rule(n, &r[d], false), 0);
		else
			KUNIT_EXPECT_EQ(test, ppe_test_qdisc_del(n, bond, TC_H_CLSACT), 0);
		ppe_test_tc_way(t, !d, false, "without a rule");
		ppe_test_flow_check(t, "without a rule");
	}

	/* Nobody says that a bond gets a qdisc, but whoever asks later hears of it. */
	KUNIT_EXPECT_EQ(test, ppe_test_qdisc(n, bond, TC_H_ROOT, 0x10000, "pfifo", 0, NULL, 0,
					     NLM_F_CREATE | NLM_F_REPLACE), 0);
	for (i = 0; i < t->num; i++)
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[i], 0), 0);
	ppe_test_tc_way(t, 0, true, "a qdisc");
	ppe_test_tc_way(t, 1, false, "a qdisc");
	ppe_test_flow_check(t, "a qdisc");
	KUNIT_EXPECT_EQ(test, ppe_test_qdisc_del(n, bond, TC_H_ROOT), 0);
	ppe_test_tc_way(t, 0, false, "without a qdisc");
	ppe_test_flow_check(t, "without a qdisc");
	ppe_test_flows_empty(t);

	/* What is no bond's, or no block for what arrives or leaves, is none of the driver's. */
	for (i = 0; i < 5; i++) {
		struct flow_block_offload bo = {
			.command = i < 4 ? FLOW_BLOCK_UNBIND : FLOW_BLOCK_UNBIND + 1,
			.binder_type = i == 3 ? FLOW_BLOCK_BINDER_TYPE_RED_EARLY_DROP :
						FLOW_BLOCK_BINDER_TYPE_CLSACT_EGRESS,
			.net = &init_net,
		};
		struct net_device *dev = !i ? NULL : i == 1 ? n->dev[PPE_TEST_FOREIGN + 2] :
					 i == 2 ? port4 : bond;

		INIT_LIST_HEAD(&bo.cb_list);
		rtnl_lock();
		KUNIT_EXPECT_EQ_MSG(test, flow_indr_dev_setup_offload(dev, NULL, TC_SETUP_BLOCK,
								      &bo, &bo, NULL),
				    -EOPNOTSUPP, "request %u", i);
		rtnl_unlock();
	}

	/* Without memory for a binding the rules are the kernel's all the same. */
	for (i = 0; i < 9; i++) {
		int ret;

		ppe_test_fail_under(test, &fail, PPE_TEST_SLAB, "ppe_tc_bond_setup");
		atomic_set(&fail.left, i);
		ret = ppe_test_bond_clsact(n, bond);
		d = ppe_test_fail_stop(&fail);
		KUNIT_ASSERT_EQ(test, ret, 0);
		KUNIT_EXPECT_EQ(test, ppe_test_rule(n, &r[0], true), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_rule(n, &r[1], true), 0);
		if (!d)
			break;
		KUNIT_EXPECT_EQ(test, ppe_test_qdisc_del(n, bond, TC_H_CLSACT), 0);
	}
	/* One of its own and that of the core, for both ways */
	KUNIT_EXPECT_EQ(test, i, 4);

	/* The rules of the last turn are still there when the switch goes, and when it comes. */
	for (i = 0; i < 3; i++)
		ppe_test_flow_nodevice(t);
	ppe_test_net_rebind(n);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 4), bond), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 5), bond), 0);
	ppe_test_settled(n);
	ppe_test_flow_device(t, ppe_test_net_port(n, 2), true);
	ppe_test_flow_device(t, ppe_test_net_port(n, 4), true);
	ppe_test_flow_device(t, ppe_test_net_port(n, 5), true);
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	ether_addr_copy(w.router, bond->dev_addr);
	ppe_test_connect(&t->conn[0], &a, &w, false, IPPROTO_UDP, PPE_TEST_SNAT, 1);
	ppe_test_flow_fill(&t->conn[0]);
	t->num = 1;
	ppe_test_tc_way(t, 0, true, "the switch is back");
	ppe_test_tc_way(t, 1, true, "the switch is back");
	KUNIT_EXPECT_EQ(test, ppe_test_qdisc_del(n, bond, TC_H_CLSACT), 0);
	ppe_test_tc_way(t, 0, false, "without the rules");
	ppe_test_tc_way(t, 1, false, "without the rules");
	ppe_test_flow_check(t, "without the rules");
	ppe_test_flows_stop(t);
}

static struct kunit_case ppe_test_tc_cases[] = {
	PPE_TEST_CASE(ppe_test_tc_up),
	PPE_TEST_CASE(ppe_test_tc_ports),
	PPE_TEST_CASE(ppe_test_tc_in),
	PPE_TEST_CASE(ppe_test_tc_mtu),
	PPE_TEST_CASE(ppe_test_tc_rules),
	PPE_TEST_CASE(ppe_test_tc_shared),
	PPE_TEST_CASE(ppe_test_tc_feature),
	PPE_TEST_CASE(ppe_test_tc_stats),
	PPE_TEST_CASE(ppe_test_tc_tins),
	PPE_TEST_CASE(ppe_test_tc_segments),
	PPE_TEST_CASE(ppe_test_tc_unsorted),
	PPE_TEST_CASE(ppe_test_tc_dropped),
	PPE_TEST_CASE(ppe_test_tc_meanwhile),
	PPE_TEST_CASE(ppe_test_tc_midway),
	PPE_TEST_CASE(ppe_test_tc_again),
	PPE_TEST_CASE(ppe_test_tc_long),
	PPE_TEST_CASE(ppe_test_tc_delay),
	PPE_TEST_CASE(ppe_test_tc_calls),
	PPE_TEST_CASE(ppe_test_tc_kinds),
	PPE_TEST_CASE(ppe_test_tc_memory),
	PPE_TEST_CASE(ppe_test_tc_random),
	PPE_TEST_CASE(ppe_test_tc_bond),
	PPE_TEST_CASE(ppe_test_tc_gone),
	{}
};

static struct kunit_suite ppe_test_tc_suite = {
	.name = "qcom-ppe-v1-tc",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_tc_cases,
};

kunit_test_suite(ppe_test_tc_suite);
