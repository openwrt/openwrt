// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Interfaces of other devices that take redirected frames: who has a port number, which
 * frames go there without the stack, and what becomes of the others. What the stack's
 * bridge would have done is what has to happen.
 */

#include <kunit/test.h>
#include <linux/filter.h>
#include <linux/if_arp.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/kprobes.h>
#include <linux/netdevice.h>
#include <linux/netfilter_bridge.h>
#include <linux/netfilter_netdev.h>
#include <linux/platform_device.h>
#include <linux/rtnetlink.h>
#include <linux/soc/qcom/ppe.h>
#include <net/bonding.h>
#include <net/gro.h>
#include <net/inet_ecn.h>
#include <net/page_pool/helpers.h>
#include <net/pkt_sched.h>

#include "ppe_edma.h"
#include "ppe_flow.h"
#include "ppe_l2.h"
#include "ppe_lane.h"
#include "ppe_test_flow.h"
#include "ppe_test_net.h"

enum {
	PPE_TEST_LANE_BR = PPE_TEST_FOREIGN + 2,
	PPE_TEST_LANE_VLAN,
	PPE_TEST_LANE_MORE,
};

/* A reason for the host to get a frame that is no trap of devlink's */
#define PPE_TEST_CODE		100

/* How a frame came to an interface */
enum ppe_test_how {
	PPE_TEST_NOT,
	PPE_TEST_REDIRECTED,
	PPE_TEST_BY_STACK,
};

static const char * const ppe_test_how[] = { "not at all", "redirected", "by the stack" };

/**
 * struct ppe_test_wifi - ports and interfaces in a bridge
 * @n: the network
 * @m: the model
 * @br: the bridge, or NULL
 * @dev: the interfaces
 * @id: number of the last frame
 * @in: that frame as it came in
 * @want: and as an interface has to get it
 */
struct ppe_test_wifi {
	struct ppe_test_net *n;
	struct ppe_model *m;
	struct net_device *br;
	struct net_device *dev[2];
	u16 id;
	u8 in[1700];
	u8 want[1700];
};

/* A frame, with the tags it has: 0 for none */
struct ppe_test_air {
	u8 port;
	u8 to;				/* the interface whose station gets it */
	u16 stag;
	u16 vid;
	u16 len;
};

static unsigned int ppe_test_air_put(u8 *d, const struct ppe_test_air *f, u16 stag, u16 vid,
				     u16 id)
{
	unsigned int at = 2 * ETH_ALEN, len = f->len ?: ETH_ZLEN, i;

	memset(d, 0, len + 2 * VLAN_HLEN);
	ppe_test_station(d, f->to);
	memcpy(d + ETH_ALEN, ((const u8 []){ 0x02, 0, 0, 0, 0x10, f->port }), ETH_ALEN);
	if (stag) {
		put_unaligned_be32(ETH_P_8021AD << 16 | stag, d + at);
		at += VLAN_HLEN;
	}
	if (vid) {
		put_unaligned_be32(ETH_P_8021Q << 16 | vid, d + at);
		at += VLAN_HLEN;
	}
	len += at - 2 * ETH_ALEN;
	put_unaligned_be16(PPE_TEST_ETYPE, d + at);
	put_unaligned_be16(PPE_TEST_MAGIC, d + at + 2);
	put_unaligned_be16(id, d + at + 4);
	for (i = 0, at += 6; at < len; at++, i++)
		d[at] = i * 7 + id;

	return len;
}

/* Let a frame in. The model puts it into the ring at once. */
static void ppe_test_air_in(struct ppe_test_wifi *w, const struct ppe_test_air *f)
{
	struct ppe_model_fwd fwd = {};
	unsigned int len;

	len = ppe_test_air_put(w->in, f, f->stag, f->vid, ++w->id);
	KUNIT_ASSERT_TRUE(w->n->test, ppe_test_wait(ppe_model_l2_rx(w->m, f->port, w->in, len,
								    PPE_HOST_RXDESC(0), &fwd)));
}

/* The test's frame that an interface has got next, which is the caller's */
static struct sk_buff *ppe_test_air_out(struct ppe_test_wifi *w)
{
	struct sk_buff *skb, *next;

	guard(spinlock_irqsave)(&w->m->lock);
	skb_queue_walk_safe(&w->m->edma.out, skb, next) {
		if (PPE_MODEL_CB(skb)->port)
			continue;
		__skb_unlink(skb, &w->m->edma.out);
		/* The bridge sends some of its own. */
		if (skb->len > ETH_ZLEN - 1 && skb->data[4] == 0x50)
			return skb;
		kfree_skb(skb);
	}

	return NULL;
}

/*
 * Send a frame. It has to come once, to its interface alone, in the way that @how names,
 * and with the tag @vid.
 */
static void ppe_test_air(struct ppe_test_wifi *w, const struct ppe_test_air *f,
			 enum ppe_test_how how, u16 vid, const char *what)
{
	struct kunit *test = w->n->test;
	enum ppe_test_how came = PPE_TEST_NOT;
	unsigned int len, n = 0, i;
	struct sk_buff *skb;

	ppe_test_air_in(w, f);
	ppe_test_hw_sync(w->n->hw);
	len = ppe_test_air_put(w->want, f, f->stag, vid, w->id);
	while ((skb = ppe_test_air_out(w))) {
		/* A frame that goes everywhere is not the one to look at. */
		if (skb->dev != w->dev[f->to]) {
			KUNIT_EXPECT_EQ_MSG(test, how, PPE_TEST_NOT, "%s: %s gets it", what,
					    skb->dev->name);
			kfree_skb(skb);
			continue;
		}
		n++;
		came = PPE_MODEL_CB(skb)->hw ? PPE_TEST_REDIRECTED : PPE_TEST_BY_STACK;
		for (i = 0; i < min(len, skb->len) && skb->data[i] == w->want[i]; i++)
			;
		if (how != PPE_TEST_NOT && (skb->len != len || i < len))
			KUNIT_FAIL(test, "%s: it has %u bytes, not %u, and differs from byte %u on: %*ph, not %*ph",
				   what, skb->len, len, i, 32, skb->data, 32, w->want);
		kfree_skb(skb);
	}
	KUNIT_EXPECT_TRUE_MSG(test, came == how && n <= 1, "%s: it came %s, not %s, %u times",
			      what, ppe_test_how[came], ppe_test_how[how], n);
}

/* Behind an interface is a station that the bridge knows. */
static void ppe_test_station_add(struct ppe_test_wifi *w, unsigned int i, u16 vid)
{
	u8 mac[ETH_ALEN];

	ppe_test_station(mac, i);
	KUNIT_ASSERT_EQ_MSG(w->n->test, ppe_test_fdb(w->n, w->dev[i], mac, vid, NUD_NOARP), 0,
			    "%s", w->n->why);
}

/* The entry of a station in the switch */
static bool ppe_test_station_entry(struct ppe_test_wifi *w, unsigned int i, struct ppe_fdb *e)
{
	unsigned int k;
	u8 mac[ETH_ALEN];

	ppe_test_settled(w->n);
	ppe_test_station(mac, i);
	for (k = 0; k < PPE_FDB_ENTRIES; k++) {
		ppe_unpack_fdb(w->m->fdb[k], e);
		if (e->valid && e->mac == ether_addr_to_u64(mac))
			return true;
	}

	return false;
}

/* Where the switch sends the frames for a station: a port's number, or -1 */
static int ppe_test_station_at(struct ppe_test_wifi *w, unsigned int i)
{
	struct ppe_fdb e;

	if (!ppe_test_station_entry(w, i, &e))
		return -1;
	KUNIT_EXPECT_EQ(w->n->test, e.dst_type, PPE_DST_PORT);

	return e.dst;
}

/* Ports 2 and 3 and one or two interfaces, in a bridge */
static struct ppe_test_wifi *ppe_test_wifi_start(struct kunit *test, unsigned int num,
						 bool filtering)
{
	struct ppe_test_wifi *w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, w);
	w->n = ppe_test_net_start(test, BIT(2) | BIT(3));
	w->m = w->n->hw->m;
	w->br = ppe_test_bridge(w->n, PPE_TEST_LANE_BR, filtering, false);
	ppe_test_join(w->n, ppe_test_net_port(w->n, 2), w->br);
	ppe_test_join(w->n, ppe_test_net_port(w->n, 3), w->br);
	for (i = 0; i < num; i++) {
		w->dev[i] = ppe_test_lane_add(w->n, PPE_TEST_FOREIGN + i);
		ppe_test_join(w->n, w->dev[i], w->br);
		ppe_test_station_add(w, i, 0);
	}
	ppe_test_settled(w->n);

	return w;
}

static void ppe_test_wifi_stop(struct ppe_test_wifi *w)
{
	struct ppe_test_lane *l;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(w->dev); i++) {
		if (!w->dev[i])
			continue;
		l = netdev_priv(w->dev[i]);
		KUNIT_EXPECT_EQ(w->n->test, l->wrong, 0);
	}
	KUNIT_EXPECT_EQ_MSG(w->n->test, w->m->edma.bad, 0, "%s", w->m->edma.why);
	ppe_test_net_stop(w->n);
	KUNIT_EXPECT_EQ(w->n->test, ppe_res_used(w->n->hw->ppe, PPE_RES_VPORT), PPE_TEST_KEPT);
}

/* The numbers that interfaces use, and that an interface has one or has none */
static void ppe_test_numbered(struct ppe_test_wifi *w, const struct net_device *dev, bool has,
			      unsigned int used, const char *what)
{
	const struct ppe_res *r = &w->n->hw->ppe->res[PPE_RES_VPORT];
	unsigned int number = ppe_test_lane_number(w->n, dev);

	KUNIT_EXPECT_EQ_MSG(w->n->test, !!number, has, "%s", what);
	if (number) {
		KUNIT_EXPECT_GE_MSG(w->n->test, number, r->base, "%s", what);
		KUNIT_EXPECT_LT_MSG(w->n->test, number, r->base + r->count, "%s", what);
	}
	KUNIT_EXPECT_EQ_MSG(w->n->test, ppe_res_used(w->n->hw->ppe, PPE_RES_VPORT),
			    used + PPE_TEST_KEPT, "%s", what);
}

static void ppe_test_xdp_set(struct net_device *dev, bool on)
{
	rtnl_lock();
	if (on)
		xdp_features_set_redirect_target(dev, false);
	else
		xdp_features_clear_redirect_target(dev);
	rtnl_unlock();
}

/*
 * An interface has a number while it is up and takes redirected frames, and only then. The
 * frames for the station behind it go there in any case.
 */
static void ppe_test_lane_numbers(struct kunit *test)
{
	const struct ppe_test_air f = { .port = 2 };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe_test_net *n = w->n;
	struct net_device *dev = w->dev[0], *dummy;
	struct device *parent;
	unsigned int k;
	int i;

	ppe_test_numbered(w, dev, true, 1, "up");
	KUNIT_EXPECT_EQ(test, ppe_test_station_at(w, 0), ppe_test_lane_number(n, dev));
	ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "up");

	for (k = 0; k < 2; k++) {
		ppe_test_xdp_set(dev, false);
		ppe_test_numbered(w, dev, false, 0, "no longer a target");
		KUNIT_EXPECT_EQ(test, ppe_test_station_at(w, 0), PPE_PORT_CPU);
		ppe_test_air(w, &f, PPE_TEST_BY_STACK, 0, "no longer a target");
		ppe_test_xdp_set(dev, true);
		ppe_test_numbered(w, dev, true, 1, "a target again");
		KUNIT_EXPECT_EQ(test, ppe_test_station_at(w, 0), ppe_test_lane_number(n, dev));
		ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "a target again");
	}

	/* The same news twice changes nothing. */
	rtnl_lock();
	call_netdevice_notifiers(NETDEV_UP, dev);
	call_netdevice_notifiers(NETDEV_XDP_FEAT_CHANGE, dev);
	rtnl_unlock();
	ppe_test_numbered(w, dev, true, 1, "news");

	/* What is known of it while it is down waits until it is up. */
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, dev, false), 0);
	ppe_test_numbered(w, dev, false, 0, "down");
	ppe_test_air(w, &f, PPE_TEST_NOT, 0, "down");
	ppe_test_xdp_set(dev, false);
	ppe_test_xdp_set(dev, true);
	ppe_test_numbered(w, dev, false, 0, "a target, but down");
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, dev, true), 0);
	ppe_test_numbered(w, dev, true, 1, "up again");
	ppe_test_station_add(w, 0, 0);
	ppe_test_settled(n);
	ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "up again");

	/* One that says so but has no such function, and one that is no Ethernet */
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_LANE_MORE, "dummy", NULL, 0, NULL),
			0);
	dummy = n->dev[PPE_TEST_LANE_MORE];
	ppe_test_xdp_set(dummy, true);
	ppe_test_numbered(w, dummy, false, 1, "without the function");
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, dummy, false), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, dummy, true), 0);
	ppe_test_numbered(w, dummy, false, 1, "without the function, up");
	ppe_test_link_del(n, PPE_TEST_LANE_MORE);
	w->dev[1] = ppe_test_lane_add(n, PPE_TEST_FOREIGN + 1);
	ppe_test_numbered(w, w->dev[1], true, 2, "a second one");
	KUNIT_EXPECT_NE(test, ppe_test_lane_number(n, dev),
			ppe_test_lane_number(n, w->dev[1]));
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, w->dev[1], false), 0);
	w->dev[1]->type = ARPHRD_NONE;
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, w->dev[1], true), 0);
	ppe_test_numbered(w, w->dev[1], false, 1, "no Ethernet");
	w->dev[1]->type = ARPHRD_ETHER;
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, w->dev[1], false), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, w->dev[1], true), 0);
	ppe_test_numbered(w, w->dev[1], true, 2, "Ethernet");

	/* Software only, as a bridge or a tunnel: there is nothing to save by it. */
	parent = w->dev[1]->dev.parent;
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, w->dev[1], false), 0);
	w->dev[1]->dev.parent = NULL;
	i = ppe_test_updown(n, w->dev[1], true);
	ppe_test_numbered(w, w->dev[1], false, 1, "without hardware");
	w->dev[1]->dev.parent = parent;
	KUNIT_ASSERT_EQ(test, i, 0);
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, w->dev[1], false), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, w->dev[1], true), 0);
	ppe_test_numbered(w, w->dev[1], true, 2, "with hardware");

	/* It goes while it is up. */
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	w->dev[1] = NULL;
	ppe_test_numbered(w, dev, true, 1, "the second one is gone");
	ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "the second one is gone");

	/* The driver comes when there are interfaces already. */
	ppe_test_net_rebind(n);
	w->m = n->hw->m;
	ppe_test_join(n, ppe_test_net_port(n, 2), w->br);
	ppe_test_join(n, ppe_test_net_port(n, 3), w->br);
	ppe_test_settled(n);
	ppe_test_numbered(w, dev, true, 1, "a new driver");
	KUNIT_EXPECT_EQ(test, ppe_test_station_at(w, 0), ppe_test_lane_number(n, dev));
	ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "a new driver");
	ppe_test_wifi_stop(w);
}

/* Without a number left the bridge does the work, and nothing is lost or kept. */
static void ppe_test_lane_scarce(struct kunit *test)
{
	const struct ppe_test_air f = { .port = 3 };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe *ppe = w->n->hw->ppe;
	unsigned int others = ppe->res[PPE_RES_VPORT].count - PPE_TEST_KEPT - 1;
	struct net_device *dev = w->dev[0];
	int first, second;

	ppe_test_xdp_set(dev, false);
	first = ppe_res_get(ppe, PPE_RES_VPORT, others, 1, "test");
	second = ppe_res_get(ppe, PPE_RES_VPORT, 1, 1, "test");
	KUNIT_ASSERT_GT(test, first, 0);
	KUNIT_ASSERT_GT(test, second, 0);
	ppe_test_xdp_set(dev, true);
	ppe_test_numbered(w, dev, false, others + 1, "none is left");
	KUNIT_EXPECT_EQ(test, ppe_test_station_at(w, 0), PPE_PORT_CPU);
	ppe_test_air(w, &f, PPE_TEST_BY_STACK, 0, "none is left");
	ppe_res_put(ppe, PPE_RES_VPORT, second, 1);
	ppe_test_xdp_set(dev, false);
	ppe_test_xdp_set(dev, true);
	ppe_test_numbered(w, dev, true, others + 1, "one is left");
	KUNIT_EXPECT_EQ(test, ppe_test_lane_number(w->n, dev), second);
	ppe_test_settled(w->n);
	ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "one is left");
	ppe_res_put(ppe, PPE_RES_VPORT, first, others);
	ppe_test_wifi_stop(w);
}

static unsigned int ppe_test_hook_seen(void *priv, struct sk_buff *skb,
				       const struct nf_hook_state *state)
{
	atomic_inc(priv);

	return NF_ACCEPT;
}

static void ppe_test_mtu(struct ppe_test_net *n, struct net_device *dev, int mtu)
{
	int ret;

	rtnl_lock();
	ret = dev_set_mtu(dev, mtu);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(n->test, ret, 0);
}

/* What the bridge or the interface has to see or to stop does not pass them by. */
static void ppe_test_lane_seen(struct kunit *test)
{
	const struct ppe_test_air f = { .port = 2 };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct net_device *dev = w->dev[0], *port = ppe_test_net_port(w->n, 2);
	struct ppe_test_net *n = w->n;
	atomic_t seen = ATOMIC_INIT(0);
	struct nf_hook_ops hook = {
		.hook = ppe_test_hook_seen,
		.priv = &seen,
		.pf = NFPROTO_NETDEV,
		.hooknum = NF_NETDEV_EGRESS,
		.dev = dev,
	};
	struct ppe_test_air g = f;

	ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "the start");

	/* A queue, and the hooks of tc and netfilter */
	KUNIT_ASSERT_EQ_MSG(test, ppe_test_qdisc(n, dev, TC_H_ROOT, 0x10000, "pfifo", 0, NULL, 0,
						 NLM_F_CREATE), 0, "%s", n->why);
	ppe_test_air(w, &f, PPE_TEST_BY_STACK, 0, "a queue");
	/* The bridge sends some of its own. */
	KUNIT_EXPECT_GE(test, ppe_test_qdisc_get(n, dev).packets, 1);
	KUNIT_ASSERT_EQ(test, ppe_test_qdisc_del(n, dev, TC_H_ROOT), 0);
	ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "no queue");
	KUNIT_ASSERT_EQ(test, ppe_test_qdisc(n, dev, TC_H_CLSACT, TC_H_MAKE(TC_H_CLSACT, 0),
					     "clsact", 0, NULL, 0, NLM_F_CREATE), 0);
	ppe_test_air(w, &f, PPE_TEST_BY_STACK, 0, "a hook of tc");
	KUNIT_ASSERT_EQ(test, ppe_test_qdisc_del(n, dev, TC_H_CLSACT), 0);
	ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "no hook of tc");
	KUNIT_ASSERT_EQ(test, nf_register_net_hook(&init_net, &hook), 0);
	ppe_test_air(w, &f, PPE_TEST_BY_STACK, 0, "a hook of netfilter");
	KUNIT_EXPECT_EQ(test, atomic_read(&seen), 1);
	nf_unregister_net_hook(&init_net, &hook);
	ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "no hook of netfilter");

	/* As is_skb_forwardable() has it: the MTU, the header and a tag */
	ppe_test_mtu(n, dev, 200);
	g.len = 200 + VLAN_ETH_HLEN;
	ppe_test_air(w, &g, PPE_TEST_REDIRECTED, 0, "the longest frame");
	g.len++;
	ppe_test_air(w, &g, PPE_TEST_NOT, 0, "a longer frame");
	ppe_test_mtu(n, dev, ETH_DATA_LEN);
	ppe_test_air(w, &g, PPE_TEST_REDIRECTED, 0, "a longer MTU");

	/* Flags of its port of the bridge */
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, dev, IFLA_BRPORT_ISOLATED, 1), 0);
	ppe_test_settled(n);
	ppe_test_air(w, &f, PPE_TEST_BY_STACK, 0, "isolated from others");
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, port, IFLA_BRPORT_ISOLATED, 1), 0);
	ppe_test_settled(n);
	ppe_test_air(w, &f, PPE_TEST_NOT, 0, "isolated from each other");
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, dev, IFLA_BRPORT_ISOLATED, 0), 0);
	ppe_test_settled(n);
	ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "the port is isolated");
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, port, IFLA_BRPORT_ISOLATED, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, dev, IFLA_BRPORT_VLAN_TUNNEL, 1), 0);
	ppe_test_settled(n);
	ppe_test_air(w, &f, PPE_TEST_BY_STACK, 0, "tunnels for its VLANs");
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, dev, IFLA_BRPORT_VLAN_TUNNEL, 0), 0);

	/* The spanning tree. A blocked port would forward at once without one. */
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, dev, IFLA_BRPORT_STATE, BR_STATE_LISTENING), 0);
	ppe_test_settled(n);
	ppe_test_air(w, &f, PPE_TEST_NOT, 0, "listening");
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, dev, IFLA_BRPORT_STATE, BR_STATE_LEARNING), 0);
	ppe_test_settled(n);
	ppe_test_air(w, &f, PPE_TEST_NOT, 0, "learning");
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, dev, IFLA_BRPORT_STATE, BR_STATE_FORWARDING), 0);
	ppe_test_settled(n);
	ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "forwarding");
	ppe_test_wifi_stop(w);
}

/* A frame has the tag that the VLAN has at the interface, or does not come. */
static void ppe_test_lane_vlans(struct kunit *test)
{
	static const struct {
		const char *what;
		int flags;			/* of VLAN 10 at the interface, -1 for none */
		enum ppe_test_how how;
		bool tag;
	} at[] = {
		{ "not in the VLAN", -1, PPE_TEST_NOT },
		{ "tagged", 0, PPE_TEST_BY_STACK, true },
		{ "untagged", BRIDGE_VLAN_INFO_UNTAGGED, PPE_TEST_REDIRECTED },
		{ "its own VLAN", BRIDGE_VLAN_INFO_UNTAGGED | BRIDGE_VLAN_INFO_PVID,
		  PPE_TEST_REDIRECTED },
		{ "its own VLAN, tagged", BRIDGE_VLAN_INFO_PVID, PPE_TEST_BY_STACK, true },
	};
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, true);
	struct net_device *dev = w->dev[0];
	struct ppe_test_net *n = w->n;
	u8 mac[ETH_ALEN];
	unsigned int i;
	char what[64];

	ppe_test_station(mac, 0);
	ppe_test_fdb(n, dev, mac, 0, -1);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, dev, 1, -1), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, 2), 10, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, 3), 10,
					    BRIDGE_VLAN_INFO_UNTAGGED | BRIDGE_VLAN_INFO_PVID),
			0);
	for (i = 0; i < ARRAY_SIZE(at); i++) {
		if (at[i].flags >= 0) {
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, dev, 10, at[i].flags), 0);
			ppe_test_station_add(w, 0, 10);
		}
		ppe_test_settled(n);
		snprintf(what, sizeof(what), "%s, with a tag", at[i].what);
		ppe_test_air(w, &(struct ppe_test_air) { .port = 2, .vid = 10 }, at[i].how,
			     at[i].tag ? 10 : 0, what);
		snprintf(what, sizeof(what), "%s, without a tag", at[i].what);
		ppe_test_air(w, &(struct ppe_test_air) { .port = 3 }, at[i].how,
			     at[i].tag ? 10 : 0, what);
		/* The switch knows the address in one VLAN only. */
		ppe_test_air(w, &(struct ppe_test_air) { .port = 2 }, PPE_TEST_NOT, 0,
			     "another VLAN");
	}

	/* Without filtering a tag is none of the bridge's business. */
	ppe_test_filter(n, w->br, false);
	ppe_test_station_add(w, 0, 0);
	ppe_test_settled(n);
	ppe_test_air(w, &(struct ppe_test_air) { .port = 2, .vid = 10 }, PPE_TEST_BY_STACK, 10,
		     "a tag without filtering");
	ppe_test_air(w, &(struct ppe_test_air) { .port = 2 }, PPE_TEST_REDIRECTED, 0,
		     "no tag without filtering");
	ppe_test_air(w, &(struct ppe_test_air) { .port = 2, .stag = 10 }, PPE_TEST_BY_STACK, 0,
		     "an S-tag");
	ppe_test_air(w, &(struct ppe_test_air) { .port = 2, .stag = 10, .vid = 11 },
		     PPE_TEST_BY_STACK, 11, "two tags");
	ppe_test_wifi_stop(w);
}

/*
 * A routed frame that the stack has to see has the tag of its VLAN, and leaves the bridge as
 * the interface has it there.
 */
static void ppe_test_lane_tagged(struct kunit *test)
{
	static const struct {
		const char *what;
		int flags;			/* of VLAN 10 at the interface, -1 for none */
		u16 tag;			/* that it leaves with, if it came with one */
	} at[] = {
		{ "not in the VLAN", -1 },
		{ "tagged", 0, 5 << VLAN_PRIO_SHIFT | 10 },
		{ "untagged", BRIDGE_VLAN_INFO_UNTAGGED },
	};
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, true);
	const struct ppe_test_air f = { .port = 2 };
	struct net_device *dev = w->dev[0];
	struct ppe *ppe = w->n->hw->ppe;
	unsigned int number = ppe_test_lane_number(w->n, dev), len, i, tag;
	struct sk_buff *skb;
	bool comes;

	KUNIT_ASSERT_NE(test, number, 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(w->n, dev, 1, -1), 0);
	for (i = 0; i < 2 * ARRAY_SIZE(at) + 2; i++) {
		tag = i % 2;
		if (!tag && i / 2 < ARRAY_SIZE(at) && at[i / 2].flags >= 0)
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(w->n, dev, 10, at[i / 2].flags), 0);
		/* The last two are for a number that no interface has. */
		if (i / 2 == ARRAY_SIZE(at))
			number = ppe->res[PPE_RES_VPORT].base + ppe->res[PPE_RES_VPORT].count - 1;
		len = ppe_test_air_put(w->in, &f, 0, 0, ++w->id);
		skb = netdev_alloc_skb(dev, len);
		KUNIT_ASSERT_NOT_NULL(test, skb);
		skb_put_data(skb, w->in, len);
		local_bh_disable();
		rcu_read_lock();
		ppe_lane_send(ppe, number, skb, tag, 5 << VLAN_PRIO_SHIFT | 10);
		rcu_read_unlock();
		local_bh_enable();

		comes = i / 2 < ARRAY_SIZE(at) && (!tag || at[i / 2].flags >= 0);
		skb = ppe_test_air_out(w);
		KUNIT_EXPECT_EQ_MSG(test, !!skb, comes, "%u", i);
		if (!skb || !comes) {
			kfree_skb(skb);
			continue;
		}
		len = ppe_test_air_put(w->want, &f, 0, tag ? at[i / 2].tag : 0, w->id);
		KUNIT_EXPECT_EQ_MSG(test, skb->len, len, "%s, %u", at[i / 2].what, tag);
		if (skb->len == len)
			KUNIT_EXPECT_MEMEQ_MSG(test, skb->data, w->want, len, "%s, %u",
					       at[i / 2].what, tag);
		KUNIT_EXPECT_PTR_EQ(test, skb->dev, dev);
		kfree_skb(skb);
	}
	ppe_test_wifi_stop(w);
}

static const struct net_device *ppe_test_active(struct net_device *bond)
{
	guard(rcu)();

	return bond_option_active_slave_get_rcu(netdev_priv(bond));
}

/*
 * The bond in the stack drops what comes in on a port that waits to take over, and it has to
 * see it for that.
 */
static void ppe_test_lane_backup(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe_test_net *n = w->n;
	struct net_device *bond;
	unsigned int i, k;

	bond = ppe_test_bond(n, PPE_TEST_LANE_MORE, BOND_MODE_ACTIVEBACKUP, 0);
	ppe_test_join(n, bond, w->br);
	for (i = 2; i < 4; i++) {
		ppe_test_join(n, ppe_test_net_port(n, i), NULL);
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, i), bond), 0);
	}
	for (k = 0; k < 3; k++) {
		const struct ppe_test_air active = { .port = 2 + (k & 1) };
		const struct ppe_test_air backup = { .port = 3 - (k & 1) };

		ppe_test_links(n);
		ppe_test_settled(n);
		ppe_test_air(w, &active, PPE_TEST_REDIRECTED, 0,
			     k ? "the active port after a change" : "the active port");
		ppe_test_air(w, &backup, PPE_TEST_NOT, 0, "the port that waits");
		/* The other one takes over once the bond has seen that. */
		KUNIT_ASSERT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, active.port), false),
				0);
		KUNIT_ASSERT_TRUE(test, ppe_test_wait(ppe_test_active(bond) ==
						      ppe_test_net_port(n, backup.port)));
		KUNIT_ASSERT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, active.port), true),
				0);
	}
	ppe_test_wifi_stop(w);
}

/* Receiving by hand */

/* The queue whose ring has the frames for an interface */
static struct ppe_rxq *ppe_test_lane_rxq(struct ppe_test_wifi *w, unsigned int i)
{
	unsigned int number = ppe_test_lane_number(w->n, w->dev[i]);
	unsigned int queue = ppe_model_queue_of(w->m, number, 0, 0);

	return &w->n->hw->ppe->edma->rxq[PPE_HOST_RXDESC(0) - ppe_model_ring_of(w->m, queue)];
}

/* Frames that come from now on wait for ppe_model_edma_run(). */
static void ppe_test_lane_wait(struct ppe_test_wifi *w)
{
	ppe_test_hw_sync(w->n->hw);
	w->m->edma.mute = true;
}

static int ppe_test_lane_poll(struct ppe_rxq *q, int budget)
{
	struct bpf_net_context ctx, *set;
	int done;

	local_bh_disable();
	set = bpf_net_ctx_set(&ctx);
	done = q->napi.poll(&q->napi, budget);
	gro_flush_normal(&q->napi.gro, false);
	bpf_net_ctx_clear(set);
	local_bh_enable();

	return done;
}

/* A frame that the stack gets, in the ring where the frames for the interfaces come. */
static void ppe_test_lane_other(struct ppe_test_wifi *w, struct ppe_rxq *q)
{
	struct ppe_test_air f = { .port = 2 };
	struct ppe_model_rx info = { .port = 2 };
	u8 d[ETH_ZLEN + 2 * VLAN_HLEN];
	unsigned int len;

	len = ppe_test_air_put(d, &f, 0, 0, U16_MAX);
	ether_addr_copy(d, w->br->dev_addr);
	KUNIT_ASSERT_TRUE(w->n->test, ppe_model_edma_rx(w->m, q->desc_id, d, len, &info));
}

/* Buffers that the pools have got from the kernel so far */
static u32 ppe_test_lane_pages(struct ppe_test_wifi *w)
{
	unsigned int i;
	u32 n = 0;

	for (i = 0; i < PPE_RX_RINGS; i++)
		n += READ_ONCE(w->n->hw->ppe->edma->rxq[i].ring.pool->pages_state_hold_cnt);

	return n;
}

/* Look at what the interfaces have got: @num frames each, in the order they came. */
static void ppe_test_lane_got(struct ppe_test_wifi *w, unsigned int num0, unsigned int num1,
			      const char *what)
{
	unsigned int num[] = { num0, num1 }, n[2] = {}, i;
	struct kunit *test = w->n->test;
	int last[] = { -1, -1 }, id;
	struct sk_buff *skb;

	while ((skb = ppe_test_air_out(w))) {
		i = skb->dev == w->dev[1];
		id = get_unaligned_be16(skb->data + ETH_HLEN + 2);
		KUNIT_EXPECT_EQ_MSG(test, skb->data[ETH_ALEN - 1], i, "%s: number %d", what, id);
		KUNIT_EXPECT_GT_MSG(test, id, last[i], "%s", what);
		last[i] = id;
		n[i]++;
		kfree_skb(skb);
	}
	for (i = 0; i < 2; i++)
		KUNIT_EXPECT_EQ_MSG(test, n[i], num[i], "%s: interface %u", what, i);
}

/*
 * A frame that the switch has a reason to show to the host is the stack's, and so is one for a
 * group, whatever number it has. Neither goes to the interface with that port number.
 */
static void ppe_test_lane_reasons(struct kunit *test)
{
	static const struct {
		const char *what;
		bool group;
		u8 code;
		enum ppe_test_how how;
	} row[] = {
		{ "for the interface", false, 0, PPE_TEST_REDIRECTED },
		{ "with a reason", false, PPE_TEST_CODE, PPE_TEST_BY_STACK },
		{ "for a group", true, 0, PPE_TEST_BY_STACK },
		{ "for the interface again", false, 0, PPE_TEST_REDIRECTED },
	};
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe_test_air f = { .port = 2 };
	u8 d[ETH_ZLEN + 2 * VLAN_HLEN];
	unsigned int i, len, n;
	struct sk_buff *skb;

	for (i = 0; i < ARRAY_SIZE(row); i++) {
		struct ppe_model_rx info = {
			.port = 2, .cpu_code = row[i].code, .group = row[i].group,
			.number = ppe_test_lane_number(w->n, w->dev[0]),
		};

		len = ppe_test_air_put(d, &f, 0, 0, ++w->id);
		KUNIT_ASSERT_TRUE(test, ppe_model_edma_rx(w->m, ppe_test_lane_rxq(w, 0)->desc_id,
							  d, len, &info));
		ppe_test_hw_sync(w->n->hw);
		for (n = 0; (skb = ppe_test_air_out(w)); n++) {
			KUNIT_EXPECT_PTR_EQ(test, skb->dev, w->dev[0]);
			KUNIT_EXPECT_EQ_MSG(test, PPE_MODEL_CB(skb)->hw,
					    row[i].how == PPE_TEST_REDIRECTED, "%s", row[i].what);
			KUNIT_EXPECT_EQ_MSG(test, skb->len, len, "%s", row[i].what);
			KUNIT_EXPECT_MEMEQ_MSG(test, skb->data, d, min(len, skb->len), "%s",
					       row[i].what);
			kfree_skb(skb);
		}
		KUNIT_EXPECT_EQ_MSG(test, n, 1, "%s", row[i].what);
	}
	ppe_test_wifi_stop(w);
}

/* Frames that follow one another to the same interface are handed over together. */
static void ppe_test_lane_batches(struct kunit *test)
{
	/* One for the stack does not part those for an interface. */
	static const u8 to[] = { 0, 0, 0, 2, 0, 0, 1, 1, 1, 0, 2, 1, 1, 2, 1, 1, 0, 0 };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe *ppe = w->n->hw->ppe;
	struct ppe_test_air f = { .port = 2 };
	unsigned int i, sent[2] = {};
	struct ppe_test_lane *l[2];
	int others;

	/* The numbers take turns with the rings. These two have the same one. */
	others = ppe_res_get(ppe, PPE_RES_VPORT, PPE_RX_RINGS - 1, 1, "test");
	KUNIT_ASSERT_GT(test, others, 0);
	w->dev[1] = ppe_test_lane_add(w->n, PPE_TEST_FOREIGN + 1);
	ppe_test_join(w->n, w->dev[1], w->br);
	ppe_test_station_add(w, 1, 0);
	ppe_test_settled(w->n);
	KUNIT_ASSERT_PTR_EQ(test, ppe_test_lane_rxq(w, 0), ppe_test_lane_rxq(w, 1));
	l[0] = netdev_priv(w->dev[0]);
	l[1] = netdev_priv(w->dev[1]);

	ppe_test_lane_wait(w);
	for (i = 0; i < ARRAY_SIZE(to); i++) {
		if (to[i] == 2) {
			ppe_test_lane_other(w, ppe_test_lane_rxq(w, 0));
			continue;
		}
		f.to = to[i];
		sent[to[i]]++;
		ppe_test_air_in(w, &f);
	}
	ppe_model_edma_run(w->m);
	ppe_test_hw_sync(w->n->hw);
	ppe_test_lane_got(w, sent[0], sent[1], "some for each");
	KUNIT_EXPECT_EQ(test, l[0]->most, 5);
	KUNIT_EXPECT_EQ(test, l[1]->most, 4);
	KUNIT_EXPECT_EQ(test, l[0]->stack + l[1]->stack, 0);

	/* More than one poll takes, and the first one is alone */
	f.to = 1;
	ppe_test_air_in(w, &f);
	f.to = 0;
	ppe_test_lane_wait(w);
	for (i = 0; i < 200; i++)
		ppe_test_air_in(w, &f);
	ppe_model_edma_run(w->m);
	ppe_test_hw_sync(w->n->hw);
	ppe_test_lane_got(w, 200, 1, "more than a poll takes");
	KUNIT_EXPECT_EQ(test, l[0]->most, NAPI_POLL_WEIGHT);
	KUNIT_EXPECT_EQ(test, l[0]->stack, 0);
	ppe_res_put(ppe, PPE_RES_VPORT, others, PPE_RX_RINGS - 1);
	ppe_test_wifi_stop(w);
}

/* What an interface does not take is the pool's again. */
static void ppe_test_lane_refused(struct kunit *test)
{
	static const int take[] = { 0, 1, 5, 8, -ENETDOWN, -1 };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe_test_lane *l = netdev_priv(w->dev[0]);
	const struct ppe_test_air f = { .port = 2 };
	unsigned int i, k, round;
	u32 pages = 0;

	for (round = 0; round < 40; round++) {
		for (k = 0; k < ARRAY_SIZE(take); k++) {
			WRITE_ONCE(l->take, take[k]);
			ppe_test_lane_wait(w);
			for (i = 0; i < 8; i++)
				ppe_test_air_in(w, &f);
			ppe_model_edma_run(w->m);
			ppe_test_hw_sync(w->n->hw);
			ppe_test_lane_got(w, max(take[k], 0), 0, "refused");
		}
		/* The first ones come from a pool that is still empty. */
		if (round == 10)
			pages = ppe_test_lane_pages(w);
	}
	KUNIT_EXPECT_EQ(test, l->most, 8);
	KUNIT_EXPECT_LE(test, ppe_test_lane_pages(w) - pages, 256);
	WRITE_ONCE(l->take, INT_MAX);
	ppe_test_wifi_stop(w);
}

/* An interface can keep frames for longer than the rings live that they came by. */
static void ppe_test_lane_kept(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe_test_lane *l = netdev_priv(w->dev[0]);
	const struct ppe_test_air f = { .port = 2 };
	unsigned int i, k;

	for (k = 0; k < 2; k++) {
		l->hold = true;
		for (i = 0; i < 100; i++)
			ppe_test_air_in(w, &f);
		ppe_test_hw_sync(w->n->hw);
		ppe_test_lane_got(w, 100, 0, "kept");
		KUNIT_EXPECT_EQ(test, l->helds, 100);
		if (k)
			ppe_test_lane_release(w->dev[0]);
		for (i = 2; i <= 3; i++)
			KUNIT_EXPECT_EQ(test, ppe_test_updown(w->n, ppe_test_net_port(w->n, i),
							      false), 0);
		/* It runs for the interface. */
		KUNIT_EXPECT_EQ(test, w->n->hw->ppe->edma->users, 1);
		KUNIT_EXPECT_EQ(test, ppe_test_updown(w->n, w->dev[0], false), 0);
		KUNIT_EXPECT_EQ(test, w->n->hw->ppe->edma->users, 0);
		ppe_test_lane_release(w->dev[0]);
		KUNIT_EXPECT_EQ(test, ppe_test_updown(w->n, w->dev[0], true), 0);
		ppe_test_station_add(w, 0, 0);
		l->hold = false;
		for (i = 2; i <= 3; i++)
			KUNIT_EXPECT_EQ(test, ppe_test_updown(w->n, ppe_test_net_port(w->n, i),
							      true), 0);
		ppe_test_links(w->n);
		ppe_test_settled(w->n);
		ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "open again");
	}
	ppe_test_wifi_stop(w);
}

static ktime_t ppe_test_stack_at;

static int ppe_test_stack_rcv(struct sk_buff *skb, struct net_device *dev,
			      struct packet_type *pt, struct net_device *orig)
{
	if (dev == pt->dev)
		WRITE_ONCE(ppe_test_stack_at, ktime_get());
	consume_skb(skb);

	return NET_RX_SUCCESS;
}

/* A connection to the router */
static void ppe_test_lane_way(struct ppe_test_wifi *w, struct ppe_test_way *way)
{
	ether_addr_copy(way->in.to, w->br->dev_addr);
	way->in.from[0] = 2;
	way->was = (struct ppe_test_ends) {
		.src.ip = htonl(0x0a010101), .dst.ip = htonl(0x0a010102), .sport = 1, .dport = 2,
	};
	way->is = way->was;
}

/*
 * GRO keeps the last packet of a connection that went by the stack. The next one, for
 * which the switch has the flow, does not get past it.
 */
static void ppe_test_lane_order(struct kunit *test)
{
	static const struct ppe_test_odd ack = { "with an ACK", .flags = 0x10 };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe_test_way way = { .proto = IPPROTO_TCP, .mtu = ETH_DATA_LEN };
	struct packet_type up = {
		.type = htons(ETH_P_IP),
		.func = ppe_test_stack_rcv,
		.dev = w->br,
	};
	const struct ppe_test_air f = { .port = 2 };
	struct ppe_model_rx info = { .port = 2 };
	struct sk_buff *skb;
	unsigned int len;
	u8 d[256];

	ppe_test_lane_way(w, &way);
	len = ppe_test_packet(d, &way, &ack, false, 1);
	KUNIT_ASSERT_LE(test, len, sizeof(d));
	dev_add_pack(&up);

	ppe_test_stack_at = 0;
	ppe_test_lane_wait(w);
	KUNIT_ASSERT_TRUE(test, ppe_model_edma_rx(w->m, ppe_test_lane_rxq(w, 0)->desc_id, d, len,
						  &info));
	ppe_test_air_in(w, &f);
	ppe_model_edma_run(w->m);
	ppe_test_hw_sync(w->n->hw);
	skb = ppe_test_air_out(w);
	KUNIT_EXPECT_NE(test, ppe_test_stack_at, 0);
	KUNIT_EXPECT_NOT_NULL(test, skb);
	if (skb)
		KUNIT_EXPECT_GE(test, ktime_to_ns(skb->tstamp), ktime_to_ns(ppe_test_stack_at));
	kfree_skb(skb);
	dev_remove_pack(&up);
	ppe_test_wifi_stop(w);
}

/*
 * The switch does not look up some packets of a connection, like the last one, and names the
 * reason. They do not get past those for an interface that were before them in the ring.
 */
static void ppe_test_lane_behind(struct kunit *test)
{
	static const struct ppe_test_odd ack = { "with an ACK", .flags = 0x10 };
	/* The code of a FIN is one that an IPQ8074 has given. */
	static const struct {
		struct ppe_test_odd odd;
		u8 code;
	} ends[] = {
		{ { "the last one", .flags = 0x11 }, 47 },
		{ { "one for the stack", .flags = 0x10 }, PPE_MODEL_CODE_TRAP },
	};
	/* The poll takes 16 at once. */
	static const unsigned int nums[] = { 1, 15, 16, 40 };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe_test_way way = { .proto = IPPROTO_TCP, .mtu = ETH_DATA_LEN };
	struct packet_type up = {
		.type = htons(ETH_P_IP),
		.func = ppe_test_stack_rcv,
		.dev = w->br,
	};
	const struct ppe_model_rx lane = {
		.port = 2,
		.number = ppe_test_lane_number(w->n, w->dev[0]),
		.hash_type = EDMA_RXPH_HASH_FLOW,
	};
	struct ppe_model_rx host = { .port = 2 };
	struct ppe_rxq *q = ppe_test_lane_rxq(w, 0);
	unsigned int end, i, k, len, late;
	struct sk_buff *skb;
	u8 d[256];

	ppe_test_lane_way(w, &way);
	dev_add_pack(&up);
	for (end = 0; end < ARRAY_SIZE(ends); end++)
		for (i = 0; i < ARRAY_SIZE(nums); i++) {
			ppe_test_stack_at = 0;
			ppe_test_lane_wait(w);
			for (k = 0; k < nums[i]; k++) {
				len = ppe_test_packet(d, &way, &ack, false, k + 1);
				ppe_test_station(d, 0);
				KUNIT_ASSERT_TRUE(test, ppe_model_edma_rx(w->m, q->desc_id, d, len,
									  &lane));
			}
			len = ppe_test_packet(d, &way, &ends[end].odd, false, k + 1);
			KUNIT_ASSERT_LE(test, len, sizeof(d));
			host.cpu_code = ends[end].code;
			KUNIT_ASSERT_TRUE(test, ppe_model_edma_rx(w->m, q->desc_id, d, len, &host));
			ppe_model_edma_run(w->m);
			ppe_test_hw_sync(w->n->hw);
			for (k = 0, late = 0; (skb = ppe_test_air_out(w)); k++) {
				late += ktime_after(skb->tstamp, ppe_test_stack_at);
				kfree_skb(skb);
			}
			KUNIT_EXPECT_NE(test, ppe_test_stack_at, 0);
			KUNIT_EXPECT_EQ_MSG(test, k, nums[i], "%s", ends[end].odd.what);
			KUNIT_EXPECT_EQ_MSG(test, late, 0, "%s, behind %u", ends[end].odd.what,
					    nums[i]);
		}
	dev_remove_pack(&up);
	ppe_test_wifi_stop(w);
}

/*
 * One of the frames for an interface has a tag, and goes by the stack for that. It gets there
 * in its turn, whether the bridge has sent it or the switch has routed it.
 */
static void ppe_test_lane_around(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe_test_lane *l = netdev_priv(w->dev[0]);
	struct ppe_rxq *q = ppe_test_lane_rxq(w, 0);
	const struct ppe_model_rx info = {
		.port = 2,
		.number = ppe_test_lane_number(w->n, w->dev[0]),
		.hash_type = EDMA_RXPH_HASH_FLOW,
	};
	unsigned int routed, at, i, len;
	struct sk_buff *skb;
	int id, last;

	for (routed = 0; routed < 2; routed++)
		for (at = 0; at < 5; at++) {
			l->stack = 0;
			l->redirected = 0;
			l->most = 0;
			ppe_test_lane_wait(w);
			for (i = 0; i < 5; i++) {
				struct ppe_test_air f = { .port = 2, .vid = i == at ? 5 : 0 };

				if (!routed) {
					ppe_test_air_in(w, &f);
					continue;
				}
				len = ppe_test_air_put(w->in, &f, 0, f.vid, ++w->id);
				KUNIT_ASSERT_TRUE(test, ppe_model_edma_rx(w->m, q->desc_id, w->in,
									  len, &info));
			}
			ppe_model_edma_run(w->m);
			ppe_test_hw_sync(w->n->hw);
			for (i = 0, last = -1; (skb = ppe_test_air_out(w)); i++) {
				len = 2 * ETH_ALEN;
				if (get_unaligned_be16(skb->data + len) == ETH_P_8021Q)
					len += VLAN_HLEN;
				id = get_unaligned_be16(skb->data + len + 4);
				KUNIT_EXPECT_GT_MSG(test, id, last, "routed %u, %u, frame %u",
						    routed, at, i);
				last = id;
				kfree_skb(skb);
			}
			KUNIT_EXPECT_EQ_MSG(test, i, 5, "routed %u, %u", routed, at);
			KUNIT_EXPECT_EQ_MSG(test, l->stack, 1, "routed %u, %u", routed, at);
			KUNIT_EXPECT_EQ_MSG(test, l->redirected, 4, "routed %u, %u", routed, at);
			KUNIT_EXPECT_EQ_MSG(test, l->most, max(at, 4 - at), "routed %u, %u",
					    routed, at);
		}
	ppe_test_wifi_stop(w);
}

/*
 * Frames for an interface that wait for the next poll: the interface goes before that, its
 * number is another one's, or the ring goes.
 */
static void ppe_test_lane_between(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, false);
	const struct ppe_test_air f = { .port = 2 };
	struct ppe_test_net *n = w->n;
	struct page *page = NULL;
	struct ppe_rxq *q;
	unsigned int k, i, was;

	for (k = 0; k < 3; k++) {
		KUNIT_ASSERT_EQ(test, ppe_test_updown(n, w->dev[1], k == 0), 0);
		ppe_test_settled(n);
		was = ppe_test_lane_number(n, w->dev[0]);
		q = ppe_test_lane_rxq(w, 0);
		ppe_test_lane_wait(w);
		napi_disable(&q->napi);
		ppe_test_air_in(w, &f);
		ppe_test_lane_other(w, q);
		/* Without an interrupt there is no other poll. */
		ppe_test_lane_poll(q, NAPI_POLL_WEIGHT);
		if (q->lane_count) {
			page = virt_to_head_page(q->lane[0]);
			get_page(page);
		}
		if (k < 2) {
			KUNIT_EXPECT_EQ(test, ppe_test_updown(n, w->dev[0], false), 0);
			if (k == 1) {
				KUNIT_EXPECT_EQ(test, ppe_test_updown(n, w->dev[1], true), 0);
				KUNIT_EXPECT_EQ(test, ppe_test_lane_number(n, w->dev[1]), was);
			}
			ppe_test_lane_poll(q, NAPI_POLL_WEIGHT);
			napi_enable(&q->napi);
			ppe_test_lane_got(w, !page, 0, k ? "another one has the number" : "gone");
			KUNIT_EXPECT_EQ(test, ppe_test_updown(n, w->dev[0], true), 0);
			ppe_test_station_add(w, 0, 0);
		} else {
			napi_enable(&q->napi);
			for (i = 2; i <= 3; i++)
				KUNIT_EXPECT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, i),
								      false), 0);
			ppe_test_lane_got(w, !page, 0, "the ring is gone");
			if (page)
				KUNIT_EXPECT_EQ(test, page_ref_count(page), 1);
			for (i = 2; i <= 3; i++)
				KUNIT_EXPECT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, i),
								      true), 0);
			ppe_test_links(n);
		}
		if (page)
			put_page(page);
		page = NULL;
		ppe_model_edma_run(w->m);
		ppe_test_settled(n);
		ppe_test_air(w, &f, PPE_TEST_REDIRECTED, 0, "afterwards");
	}
	ppe_test_wifi_stop(w);
}

/* Who polls the queue without interrupts can ask for more than the usual number. */
static void ppe_test_lane_busy(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	const struct ppe_test_air f = { .port = 2 };
	struct ppe_rxq *q = ppe_test_lane_rxq(w, 0);
	unsigned int i, num = 3 * NAPI_POLL_WEIGHT + 1;
	int done;

	ppe_test_lane_wait(w);
	napi_disable(&q->napi);
	for (i = 0; i < num; i++)
		ppe_test_air_in(w, &f);
	done = ppe_test_lane_poll(q, 2 * NAPI_POLL_WEIGHT);
	KUNIT_EXPECT_LE(test, done, 2 * NAPI_POLL_WEIGHT);
	napi_enable(&q->napi);
	ppe_model_edma_run(w->m);
	ppe_test_hw_sync(w->n->hw);
	ppe_test_lane_got(w, num, 0, "a large budget");
	ppe_test_wifi_stop(w);
}

/* Flows */

/*
 * Packets of all flows to an interface and from it, from @first on. Those without a tag are
 * redirected, and only those can go to the switch.
 */
static void ppe_test_lane_flows(struct ppe_test_flows *t, struct net_device *dev,
				unsigned int first, bool redirected, const char *what)
{
	struct ppe_test_lane *l = netdev_priv(dev);
	unsigned int i, k, was[] = { l->redirected, l->stack }, sent = 0;

	/* What the driver has seen of the addresses is good for a second. */
	memset(t->n->hw->ppe->answers, 0, sizeof(t->n->hw->ppe->answers));
	for (i = first; i < t->num; i++) {
		const struct ppe_test_way *way = &t->conn[i].way[0];

		for (k = 0; k < PPE_TEST_ODDS; k++) {
			struct ppe_test_odd odd = ppe_test_odds[k];

			if ((odd.proto && odd.proto != way->proto) ||
			    (way->v6 && (odd.no_sum || odd.bad_sum)))
				continue;
			odd.drop &= redirected && t->conn[i].in[0];
			ppe_test_flow_send(t, way, &odd, false,
					   odd.host || !redirected || !t->conn[i].in[0], what);
		}

		way = &t->conn[i].way[1];
		if (!t->conn[i].in[1])
			continue;
		for (k = 0; k < PPE_TEST_ODDS; k++) {
			const struct ppe_test_odd *odd = &ppe_test_odds[k];

			if ((odd->proto && odd->proto != way->proto) ||
			    (way->v6 && (odd->no_sum || odd->bad_sum)))
				continue;
			ppe_test_flow_send(t, way, odd, false, odd->host, what);
			sent += !odd->host && !odd->drop;
		}
	}
	KUNIT_EXPECT_EQ_MSG(t->n->test, l->redirected - was[0], redirected ? sent : 0, "%s", what);
	KUNIT_EXPECT_EQ_MSG(t->n->test, l->stack - was[1], redirected ? 0 : sent, "%s", what);
}

/* What the flows from @first on count is what their IP headers say. */
static void ppe_test_lane_counts(struct ppe_test_flows *t, unsigned int first, bool from,
				 const char *what)
{
	struct kunit *test = t->n->test;
	struct flow_stats stats;
	unsigned int i, d, k;
	u64 bytes;

	for (i = first; i < t->num; i++)
		for (d = !from; d < 2; d++) {
			const struct ppe_test_conn *c = &t->conn[i];
			const struct flow_offload_tuple *f = &c->flow->tuplehash[d].tuple;

			if (!c->in[d])
				continue;
			ppe_test_flow_call(t, f, FLOW_CLS_STATS, NULL);
			for (k = 0, bytes = 0; k <= i; k++) {
				ppe_test_flow_send(t, &c->way[d], &ppe_test_odds[0], false, false,
						   what);
				bytes += ppe_test_flow_bytes(t);
			}
			memset(&stats, 0, sizeof(stats));
			ppe_test_flow_call(t, f, FLOW_CLS_STATS, &stats);
			KUNIT_EXPECT_EQ_MSG(test, stats.pkts, i + 1, "%s, direction %u", what, d);
			KUNIT_EXPECT_EQ_MSG(test, stats.bytes, bytes, "%s, direction %u", what, d);
		}
}

enum {
	PPE_TEST_LANE_ALONE,
	PPE_TEST_LANE_TAGGED,
	PPE_TEST_LANE_BRIDGED,
	PPE_TEST_LANE_FILTERED,
	PPE_TEST_LANE_FILTERED_TAGGED,
	PPE_TEST_LANE_OTHER_BRIDGE,
	PPE_TEST_LANE_KINDS
};

/*
 * A flow from a port to an interface is the switch's, and so is the way back if the
 * interface knows a domain for it.
 */
static void ppe_test_lane_routed(struct kunit *test)
{
	static const char * const kinds[] = {
		"alone", "a VLAN interface", "in a bridge", "in a filtering bridge",
		"tagged in a filtering bridge", "in a bridge without ports",
	};
	const struct ppe_test_attr vid20 = PPE_TEST_U16(IFLA_VLAN_ID, 20);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 32);
	struct ppe_test_net *n = t->n;
	struct net_device *dev, *upper;
	struct ppe_test_side a, b, c;
	unsigned int kind, i, k, num;
	struct ppe_test_lane *l;
	struct ppe_test_conn *x;
	u8 mac[ETH_ALEN];
	bool tagged;

	ppe_test_station(mac, 0);
	c = ppe_test_port_side(t, 2, 3, 0, 0);
	for (kind = 0; kind < PPE_TEST_LANE_KINDS; kind++) {
		const char *what = kinds[kind];

		tagged = kind == PPE_TEST_LANE_TAGGED || kind == PPE_TEST_LANE_FILTERED_TAGGED;
		dev = ppe_test_lane_add(n, PPE_TEST_FOREIGN);
		ppe_test_flow_device(t, dev, false);
		l = netdev_priv(dev);
		upper = NULL;
		if (kind == PPE_TEST_LANE_TAGGED) {
			KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_LANE_VLAN, "vlan",
								&vid20, 1, dev), 0);
			upper = n->dev[PPE_TEST_LANE_VLAN];
		} else if (kind != PPE_TEST_LANE_ALONE) {
			upper = ppe_test_bridge(n, PPE_TEST_LANE_BR,
						kind == PPE_TEST_LANE_FILTERED ||
						kind == PPE_TEST_LANE_FILTERED_TAGGED, false);
			ppe_test_join(n, dev, upper);
			if (kind != PPE_TEST_LANE_OTHER_BRIDGE)
				ppe_test_join(n, ppe_test_net_port(n, 2), upper);
		}
		if (kind == PPE_TEST_LANE_FILTERED_TAGGED)
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, dev, 20, 0), 0);
		if (upper && kind != PPE_TEST_LANE_TAGGED)
			KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, dev, mac, tagged ? 20 : 0,
							   NUD_NOARP), 0);
		ppe_test_settled(n);

		a = ppe_test_lane_side(dev, tagged ? 20 : 0, 0);
		/* In a bridge it is the bridge that routes. */
		if (kind != PPE_TEST_LANE_TAGGED && upper)
			ether_addr_copy(a.router, upper->dev_addr);
		b = ppe_test_port_side(t, 5, 2, kind & 1 ? 7 : 0, 0);
		b.vid = 0;
		/* One between ports, which has nothing to do with all that */
		if (kind < PPE_TEST_LANE_BRIDGED)
			ppe_test_flow_new(t, &c, &b, false, IPPROTO_UDP, PPE_TEST_SNAT);
		num = t->num;
		for (i = 0; i < 6; i++) {
			x = &t->conn[t->num++];
			ppe_test_connect(x, &a, &b, i & 1, i & 2 ? IPPROTO_TCP : IPPROTO_UDP,
					 i & 1 ? PPE_TEST_ROUTE : i < 4 ? PPE_TEST_SNAT :
						 PPE_TEST_DNAT, t->num);
			ppe_test_flow_fill(x);
			/*
			 * The stack gets what comes with a tag. That is seen at a port of a
			 * bridge, and not at a VLAN interface.
			 */
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, x, 0),
					    kind == PPE_TEST_LANE_FILTERED_TAGGED ?
					    -EOPNOTSUPP : 0, "%s", what);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, x, 1), 0, "%s", what);
		}
		ppe_test_flow_held(t, what);
		ppe_test_lane_flows(t, dev, num, !tagged, what);

		ppe_test_lane_counts(t, num, !tagged, what);

		/* A packet that is too long for it, and one of a VLAN that it is no longer in */
		ppe_test_mtu(n, dev, 100);
		k = l->redirected + l->stack;
		ppe_model_edma_run(n->hw->m);
		ppe_test_flow_send(t, &t->conn[num].way[1],
				   &(struct ppe_test_odd) { "that is too long", .loss = true,
							    .len = 200 }, false, false, what);
		KUNIT_EXPECT_EQ_MSG(test, l->redirected + l->stack, k, "%s", what);
		ppe_test_mtu(n, dev, ETH_DATA_LEN);
		if (kind == PPE_TEST_LANE_FILTERED_TAGGED) {
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, dev, 20, -1), 0);
			ppe_test_settled(n);
			ppe_test_flow_send(t, &t->conn[num].way[1],
					   &(struct ppe_test_odd) { "of a VLAN that is gone",
								    .loss = true },
					   false, false, what);
			KUNIT_EXPECT_EQ_MSG(test, l->redirected + l->stack, k, "%s", what);
		}

		/* The flows go with the interface, and others stay. */
		KUNIT_ASSERT_EQ(test, ppe_test_updown(n, dev, false), 0);
		for (i = num; i < t->num; i++)
			memset(t->conn[i].in, 0, sizeof(t->conn[i].in));
		ppe_test_flow_held(t, what);
		KUNIT_ASSERT_EQ(test, ppe_test_updown(n, dev, true), 0);
		ppe_test_settled(n);
		if (kind == PPE_TEST_LANE_FILTERED_TAGGED)
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, dev, 20, 0), 0);
		if (upper && kind != PPE_TEST_LANE_TAGGED)
			KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, dev, mac, tagged ? 20 : 0,
							   NUD_NOARP), 0);
		ppe_test_settled(n);
		for (i = num; i < t->num; i++) {
			ppe_test_flow_add(t, &t->conn[i], 0);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, &t->conn[i], 1), 0, "%s",
					    what);
		}
		ppe_test_flow_held(t, what);
		ppe_test_lane_flows(t, dev, num, !tagged, what);

		/* A session ends at a port, or not in the switch. */
		a = ppe_test_lane_side(dev, 0, 77);
		x = &t->conn[t->num++];
		ppe_test_connect(x, &a, &b, false, IPPROTO_UDP, PPE_TEST_SNAT, t->num);
		ppe_test_flow_fill(x);
		KUNIT_EXPECT_NE_MSG(test, ppe_test_flow_add(t, x, 0), 0, "%s", what);
		KUNIT_EXPECT_NE_MSG(test, ppe_test_flow_add(t, x, 1), 0, "%s", what);
		ppe_test_flow_held(t, what);

		/* Without a number the kernel has all of it. */
		ppe_test_flows_empty(t);
		ppe_test_xdp_set(dev, false);
		a = ppe_test_lane_side(dev, tagged ? 20 : 0, 0);
		x = &t->conn[t->num++];
		ppe_test_connect(x, &a, &b, false, IPPROTO_UDP, PPE_TEST_SNAT, t->num);
		ppe_test_flow_fill(x);
		KUNIT_EXPECT_NE_MSG(test, ppe_test_flow_add(t, x, 1), 0, "%s", what);
		ppe_test_flow_held(t, what);
		ppe_test_flows_empty(t);
		KUNIT_EXPECT_EQ(test, l->wrong, 0);

		if (upper)
			ppe_test_link_del(n, kind == PPE_TEST_LANE_TAGGED ?
					     PPE_TEST_LANE_VLAN : PPE_TEST_LANE_BR);
		ppe_test_flow_nodevice(t);
		ppe_test_link_del(n, PPE_TEST_FOREIGN);
	}
	KUNIT_EXPECT_EQ_MSG(test, n->hw->m->edma.bad, 0, "%s", n->hw->m->edma.why);
	ppe_test_flows_stop(t);
}

/* Routed packets that are in the ring when their interface goes are lost with it. */
static void ppe_test_lane_gone(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 4);
	struct ppe_test_net *n = t->n;
	struct net_device *dev = ppe_test_lane_add(n, PPE_TEST_FOREIGN);
	struct net_device *other = ppe_test_lane_add(n, PPE_TEST_FOREIGN + 1);
	struct ppe_test_side a = ppe_test_lane_side(dev, 0, 0);
	struct ppe_test_side a2 = ppe_test_lane_side(other, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(t, 5, 2, 0, 0);
	struct ppe_test_lane *l = netdev_priv(dev);
	struct ppe_test_conn *x = &t->conn[t->num++], *y = &t->conn[t->num++];
	struct ppe_model_fwd fwd = {};
	struct ppe_test_way *way = &x->way[1];
	unsigned int len;

	/* Each interface has a domain by then. */
	ppe_test_settled(n);
	ppe_test_connect(x, &a, &b, false, IPPROTO_UDP, PPE_TEST_SNAT, 1);
	ppe_test_flow_fill(x);
	KUNIT_ASSERT_EQ(test, ppe_test_flow_add(t, x, 1), 0);
	/* Another interface keeps its flows in both directions. */
	ppe_test_connect(y, &a2, &b, false, IPPROTO_UDP, PPE_TEST_SNAT, 2);
	ppe_test_flow_fill(y);
	KUNIT_ASSERT_EQ(test, ppe_test_flow_add(t, y, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_flow_add(t, y, 1), 0);
	ppe_test_hw_sync(n->hw);
	n->hw->m->edma.mute = true;
	WRITE_ONCE(t->id, t->id + 1);
	len = ppe_test_packet(t->frame, way, &ppe_test_odds[0], false, t->id);
	atomic_set(&t->hosts, 0);
	KUNIT_EXPECT_TRUE(test, ppe_model_l2_rx(n->hw->m, 5, t->frame, len, PPE_HOST_RXDESC(0),
						&fwd));
	KUNIT_EXPECT_TRUE(test, fwd.routed);
	KUNIT_EXPECT_EQ(test, ppe_test_updown(n, dev, false), 0);
	x->in[1] = false;
	ppe_model_edma_run(n->hw->m);
	ppe_test_hw_sync(n->hw);
	KUNIT_EXPECT_EQ(test, l->redirected + l->stack, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->hosts), 0);
	ppe_test_flow_held(t, "the interface is gone");
	ppe_test_link_del(n, PPE_TEST_FOREIGN);
	ppe_test_flow_held(t, "and is removed");
	ppe_test_flows_empty(t);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/*
 * The machine restarts while an interface is up. The engine that runs for it stops, and
 * nobody touches it after that, whatever the interfaces still do.
 */
static void ppe_test_lane_power(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe_test_net *n = w->n;
	struct ppe_test_hw *hw = n->hw;
	unsigned int resets;

	KUNIT_ASSERT_FALSE(test, hw->asserted & BIT(1));
	to_platform_driver(hw->pdev->dev.driver)->shutdown(hw->pdev);
	KUNIT_EXPECT_TRUE(test, hw->asserted & BIT(1));
	KUNIT_EXPECT_EQ(test, ppe_rd(hw->ppe, EDMA_PORT_CTRL), 0);
	resets = w->m->edma.resets;

	/* The interface has not gone yet. */
	KUNIT_EXPECT_NE(test, hw->ppe->edma->users, 0);
	KUNIT_EXPECT_EQ(test, ppe_edma_restart(hw->ppe, 512, 256), 0);
	KUNIT_EXPECT_TRUE(test, hw->asserted & BIT(1));
	KUNIT_EXPECT_NE(test, ppe_test_lane_number(n, w->dev[0]), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_updown(n, w->dev[0], false), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_lane_number(n, w->dev[0]), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_updown(n, w->dev[0], true), 0);
	w->dev[1] = ppe_test_lane_add(n, PPE_TEST_FOREIGN + 1);
	KUNIT_EXPECT_EQ(test, ppe_test_lane_number(n, w->dev[0]), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_lane_number(n, w->dev[1]), 0);
	KUNIT_EXPECT_EQ(test, ppe_edma_restart(hw->ppe, 256, 512), 0);
	KUNIT_EXPECT_TRUE(test, hw->asserted & BIT(1));
	KUNIT_EXPECT_EQ(test, w->m->edma.resets, resets);
	KUNIT_EXPECT_EQ_MSG(test, w->m->edma.bad, 0, "%s", w->m->edma.why);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_link_del(n, PPE_TEST_FOREIGN);
	ppe_test_link_del(n, PPE_TEST_LANE_BR);
}

/* What is taken from the pools when the driver ends */
struct ppe_test_exit {
	struct kprobe kp;
	unsigned int num;
	unsigned int held[PPE_RES_COUNT];
};

static int ppe_test_exit_seen(struct kprobe *kp, struct pt_regs *regs)
{
	struct ppe_test_exit *e = container_of(kp, struct ppe_test_exit, kp);
	const struct ppe *ppe = (void *)regs_get_kernel_argument(regs, 0);
	unsigned int i;

	e->num++;
	for (i = 0; i < PPE_RES_COUNT; i++)
		if (ppe->res[i].used && ppe->res[i].owner)
			e->held[i] = bitmap_weight(ppe->res[i].used, ppe->res[i].count);

	return 0;
}

/* The driver goes while interfaces are up, and gives back all that it has. */
static void ppe_test_lane_unbind(struct kunit *test)
{
	struct ppe_test_exit e;
	struct ppe_test_wifi *w;
	unsigned int run, i;

	if (!IS_ENABLED(CONFIG_KPROBES))
		kunit_skip(test, "needs KPROBES");
	w = ppe_test_wifi_start(test, 2, true);
	for (run = 0; run < 2; run++) {
		e = (struct ppe_test_exit) {
			.kp.symbol_name = "ppe_res_exit",
			.kp.pre_handler = ppe_test_exit_seen,
		};
		KUNIT_ASSERT_EQ(test, register_kprobe(&e.kp), 0);
		ppe_test_net_rebind(w->n);
		unregister_kprobe(&e.kp);
		w->m = w->n->hw->m;
		KUNIT_EXPECT_EQ(test, e.num, 1);
		for (i = 0; i < PPE_RES_COUNT; i++)
			KUNIT_EXPECT_EQ_MSG(test, e.held[i], 0, "resource %u, round %u", i, run);
		ppe_test_join(w->n, ppe_test_net_port(w->n, 2), w->br);
		ppe_test_join(w->n, ppe_test_net_port(w->n, 3), w->br);
		ppe_test_settled(w->n);
	}
	ppe_test_wifi_stop(w);
}

/*
 * netpoll may ask for what is done from an interrupt. A frame of XDP cannot be given back
 * there, and waits for the next poll.
 */
static void ppe_test_lane_netpoll(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, false);
	struct ppe_txq *q = w->n->hw->ppe->edma->txq[PPE_LANE_RING];
	struct ethhdr *eth = (void *)w->in;
	unsigned long flags;
	unsigned int i;

	memset(w->in, 0, 100);
	ppe_test_station(eth->h_dest, 1);
	ppe_test_station(eth->h_source, 0);
	eth->h_proto = htons(ETH_P_IP);
	*(struct iphdr *)(eth + 1) = (struct iphdr) {
		.version = 4, .ihl = 5, .ttl = 64, .protocol = IPPROTO_UDP,
		.tot_len = htons(100 - ETH_HLEN),
	};
	ppe_model_edma_run(w->m);
	KUNIT_ASSERT_TRUE(test, ppe_test_wait(READ_ONCE(q->head) == READ_ONCE(q->tail)));
	w->m->edma.mute = true;
	for (i = 0; i < 4; i++)
		KUNIT_ASSERT_TRUE(test, ppe_test_lane_rx(w->n, w->dev[0], w->in, 100));
	KUNIT_ASSERT_NE(test, READ_ONCE(q->head), READ_ONCE(q->tail));
	i = READ_ONCE(q->tail);
	local_irq_save(flags);
	KUNIT_EXPECT_EQ(test, q->napi.poll(&q->napi, 0), 0);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, READ_ONCE(q->tail), i);
	ppe_model_edma_run(w->m);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(q->head) == READ_ONCE(q->tail)));
	ppe_test_wifi_stop(w);
}

/* Frames that an interface has received, for the switch */

enum ppe_test_who {
	PPE_TEST_HERE, PPE_TEST_THERE, PPE_TEST_BESIDE, PPE_TEST_CABLE, PPE_TEST_NOBODY,
	PPE_TEST_ROUTER, PPE_TEST_GROUP, PPE_TEST_ALL,
};

/* The stations of the two interfaces, a second one of the first, and one behind port 2 */
static void ppe_test_who(const struct ppe_test_wifi *w, enum ppe_test_who who, u8 *mac)
{
	switch (who) {
	case PPE_TEST_CABLE:
		memcpy(mac, ((const u8 []){ 0x02, 0, 0, 0, 0x10, 2 }), ETH_ALEN);
		break;
	case PPE_TEST_ROUTER:
		ether_addr_copy(mac, w->br->dev_addr);
		break;
	case PPE_TEST_GROUP:
		memcpy(mac, ((const u8 []){ 0x01, 0, 0x5e, 1, 2, 3 }), ETH_ALEN);
		break;
	case PPE_TEST_ALL:
		eth_broadcast_addr(mac);
		break;
	default:
		ppe_test_station(mac, who);
	}
}

/* A UDP packet, which has its number in the identification or the flow label */
struct ppe_test_up {
	u8 from;
	u8 to;
	u16 proto;
	u16 len;
	u8 tos;
};

static unsigned int ppe_test_up_put(const struct ppe_test_wifi *w, u8 *d,
				    const struct ppe_test_up *u, u16 id)
{
	unsigned int len = u->len ?: 200, i;
	struct ethhdr *eth = (void *)d;
	struct ipv6hdr *ip6 = (void *)(eth + 1);
	struct iphdr *ip = (void *)(eth + 1);

	for (i = 0; i < max(len, 100U); i++)
		d[i] = i * 5 + id;
	ppe_test_who(w, u->to, eth->h_dest);
	ppe_test_who(w, u->from, eth->h_source);
	eth->h_proto = htons(u->proto);
	if (u->proto == ETH_P_IPV6) {
		ip6_flow_hdr(ip6, u->tos, htonl(id));
		ip6->payload_len = htons(len - ETH_HLEN - sizeof(*ip6));
		ip6->nexthdr = IPPROTO_UDP;
		ip6->hop_limit = 64;
	} else if (u->proto == ETH_P_IP) {
		*ip = (struct iphdr) {
			.version = 4, .ihl = 5, .tos = u->tos, .ttl = 64, .id = htons(id),
			.protocol = IPPROTO_UDP, .tot_len = htons(len - ETH_HLEN),
			.saddr = htonl(0x0a010101), .daddr = htonl(0x0a010102),
		};
		ip->check = ip_fast_csum(ip, 5);
	}

	return len;
}

static u16 ppe_test_up_id(const u8 *d)
{
	if (get_unaligned_be16(d + 2 * ETH_ALEN) == ETH_P_8021Q)
		d += VLAN_HLEN;
	if (d[12] == ETH_P_IPV6 >> 8 && d[13] == (ETH_P_IPV6 & 0xff))
		return get_unaligned_be16(d + ETH_HLEN + 2);

	return get_unaligned_be16(d + ETH_HLEN + 4);
}

/*
 * Is it from a station or from the cable? An interface has the address of a station, and the
 * stack sends from it when it likes.
 */
static bool ppe_test_up_is(const u8 *d)
{
	const struct ipv6hdr *ip6 = (const void *)(d + ETH_HLEN);
	const struct iphdr *ip = (const void *)(d + ETH_HLEN);

	if (d[ETH_ALEN + 4] != 0x50 && d[ETH_ALEN + 4] != 0x10)
		return false;
	if (get_unaligned_be16(d + 2 * ETH_ALEN) == ETH_P_IPV6)
		return ip6->nexthdr == IPPROTO_UDP;

	return get_unaligned_be16(d + 2 * ETH_ALEN) != ETH_P_IP || ip->protocol == IPPROTO_UDP;
}

/* The next frame of one of these that has left, which is the caller's */
static struct sk_buff *ppe_test_up_out(struct ppe_test_wifi *w)
{
	struct sk_buff *skb, *next;

	guard(spinlock_irqsave)(&w->m->lock);
	skb_queue_walk_safe(&w->m->edma.out, skb, next) {
		__skb_unlink(skb, &w->m->edma.out);
		if (skb->len >= ETH_HLEN + sizeof(struct iphdr) && ppe_test_up_is(skb->data))
			return skb;
		kfree_skb(skb);
	}

	return NULL;
}

/* What the driver has seen of the addresses is good for a second. */
static void ppe_test_lane_forget(struct ppe_test_net *n)
{
	memset(n->hw->ppe->answers, 0, sizeof(n->hw->ppe->answers));
}

/*
 * Send a packet from where its sender is, a station or the cable at port 2. It returns how
 * many come to its receiver, and in @hw how many of them the switch has brought there.
 */
static unsigned int ppe_test_up_send(struct ppe_test_wifi *w, const struct ppe_test_up *u,
				     u16 id, unsigned int *hw)
{
	unsigned int len = ppe_test_up_put(w, w->in, u, id), num = 0;
	struct ppe_model_fwd fwd = {};
	struct sk_buff *skb;

	if (u->from == PPE_TEST_CABLE)
		KUNIT_ASSERT_TRUE(w->n->test, ppe_test_wait(ppe_model_l2_rx(w->m, 2, w->in, len,
									    PPE_HOST_RXDESC(0),
									    &fwd)));
	else
		ppe_test_lane_rx(w->n, w->dev[u->from], w->in, len);
	ppe_test_hw_sync(w->n->hw);
	*hw = 0;
	while ((skb = ppe_test_up_out(w))) {
		if ((u->to == PPE_TEST_CABLE ? PPE_MODEL_CB(skb)->port == 2 :
					       skb->dev == w->dev[u->to]) &&
		    ppe_test_up_id(skb->data) == id) {
			num++;
			*hw += u->to == PPE_TEST_CABLE ? u->from != PPE_TEST_CABLE :
							 PPE_MODEL_CB(skb)->hw;
		}
		kfree_skb(skb);
	}

	return num;
}

/*
 * The switch gets the packets that it can forward: from a station that is behind the
 * interface to one that is behind another port of it. What it would only give back goes to
 * the stack at once. Either way a packet for a known station comes once.
 */
static void ppe_test_lane_takes(struct kunit *test)
{
	static const struct {
		const char *what;
		struct ppe_test_up u;
		bool takes;
	} row[] = {
		{ "to the cable", { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IP }, true },
		{ "IPv6", { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IPV6 }, true },
		{ "to another interface", { PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IP }, true },
		{ "from another station", { PPE_TEST_BESIDE, PPE_TEST_CABLE, ETH_P_IP }, true },
		{ "long", { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IP, 1514 }, true },
		{ "short", { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IP, 60 }, true },
		{ "ARP", { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_ARP } },
		{ "tagged", { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_8021Q } },
		{ "PPPoE", { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_PPP_SES } },
		{ "to a group", { PPE_TEST_HERE, PPE_TEST_GROUP, ETH_P_IP } },
		{ "to all", { PPE_TEST_HERE, PPE_TEST_ALL, ETH_P_IP } },
		{ "to nobody", { PPE_TEST_HERE, PPE_TEST_NOBODY, ETH_P_IP } },
		{ "to its own interface", { PPE_TEST_HERE, PPE_TEST_BESIDE, ETH_P_IP } },
		{ "without a flow", { PPE_TEST_HERE, PPE_TEST_ROUTER, ETH_P_IP } },
		{ "from nobody", { PPE_TEST_NOBODY, PPE_TEST_CABLE, ETH_P_IP } },
		{ "with a stolen address", { PPE_TEST_THERE, PPE_TEST_CABLE, ETH_P_IP } },
		{ "with one from the cable", { PPE_TEST_CABLE, PPE_TEST_THERE, ETH_P_IP } },
	};
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, false);
	struct ppe_test_net *n = w->n;
	unsigned int i, len, num;
	struct sk_buff *skb;
	u8 mac[ETH_ALEN];
	bool known;

	ppe_test_who(w, PPE_TEST_BESIDE, mac);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, w->dev[0], mac, 0, NUD_NOARP), 0);
	ppe_test_who(w, PPE_TEST_CABLE, mac);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, ppe_test_net_port(n, 2), mac, 0, NUD_NOARP), 0);
	ppe_test_settled(n);
	for (i = 0; i < ARRAY_SIZE(row); i++) {
		const struct ppe_test_up *u = &row[i].u;

		len = ppe_test_up_put(w, w->in, u, i + 1);
		ppe_test_lane_forget(n);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_lane_rx(n, w->dev[0], w->in, len),
				    row[i].takes, "%s", row[i].what);
		ppe_test_hw_sync(n->hw);
		num = 0;
		known = false;
		while ((skb = ppe_test_up_out(w))) {
			num++;
			known |= u->to == PPE_TEST_CABLE ? PPE_MODEL_CB(skb)->port == 2 :
							   skb->dev == w->dev[1];
			KUNIT_EXPECT_EQ_MSG(test, skb->len, len, "%s", row[i].what);
			KUNIT_EXPECT_MEMEQ_MSG(test, skb->data, w->in, min(len, skb->len), "%s",
					       row[i].what);
			kfree_skb(skb);
		}
		if (row[i].takes)
			KUNIT_EXPECT_TRUE_MSG(test, num == 1 && known, "%s: it came %u times",
					      row[i].what, num);
	}

	/* The bridge has believed the last ones. */
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, ppe_test_net_port(n, 2), mac, 0, NUD_NOARP), 0);
	ppe_test_settled(n);
	ppe_test_lane_forget(n);

	/* The header has to be there, and is asked for no more than that. */
	len = ppe_test_up_put(w, w->in, &row[0].u, 1);
	for (i = 0; i < 2; i++) {
		local_bh_disable();
		rcu_read_lock();
		KUNIT_EXPECT_EQ(test, qcom_ppe_rx_takes(qcom_ppe_rx_find(w->dev[0]), w->in,
							ETH_HLEN + 19 + i), i);
		rcu_read_unlock();
		local_bh_enable();
	}

	/* One that is kept from others asks the bridge. */
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, w->dev[0], IFLA_BRPORT_ISOLATED, 1), 0);
	ppe_test_settled(n);
	ppe_test_lane_forget(n);
	KUNIT_EXPECT_FALSE(test, ppe_test_lane_rx(n, w->dev[0], w->in, len));
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, w->dev[0], IFLA_BRPORT_ISOLATED, 0), 0);
	ppe_test_settled(n);
	KUNIT_EXPECT_TRUE(test, ppe_test_lane_rx(n, w->dev[0], w->in, len));
	ppe_test_wifi_stop(w);
}

/**
 * struct ppe_test_mapped - how the memory of a frame is given to the device
 * @watch: sees all mappings
 * @page: where the frame is
 * @num: how often that was mapped
 * @attrs: and how
 */
struct ppe_test_mapped {
	struct ppe_test_fail watch;
	const struct page *page;
	atomic_t num;
	unsigned long attrs;
};

static void ppe_test_lane_mapped(struct ppe_test_fail *f, struct pt_regs *regs)
{
	struct ppe_test_mapped *x = container_of(f, struct ppe_test_mapped, watch);

	/* dma_map_page_attrs(dev, page, offset, size, dir, attrs) */
	if (regs_get_kernel_argument(regs, 1) != (unsigned long)READ_ONCE(x->page))
		return;
	WRITE_ONCE(x->attrs, regs_get_kernel_argument(regs, 5));
	atomic_inc(&x->num);
}

/* A frame in a page of @pool, or in one of the kernel's if that is NULL */
static struct xdp_frame *ppe_test_lane_frame(struct kunit *test, struct page_pool *pool,
					     const u8 *d, unsigned int len, struct page **page)
{
	struct xdp_rxq_info rxq = {
		.mem.type = pool ? MEM_TYPE_PAGE_POOL : MEM_TYPE_PAGE_ORDER0,
	};
	struct xdp_buff xdp;

	local_bh_disable();
	*page = pool ? page_pool_dev_alloc_pages(pool) : dev_alloc_page();
	local_bh_enable();
	KUNIT_ASSERT_NOT_NULL(test, *page);
	xdp_init_buff(&xdp, PAGE_SIZE, &rxq);
	xdp_prepare_buff(&xdp, page_address(*page), XDP_PACKET_HEADROOM, len, false);
	memcpy(xdp.data, d, len);

	return xdp_convert_buff_to_frame(&xdp);
}

/*
 * What the CPU may have written has to be in memory before the switch reads it. A page of a
 * pool has only been written by the device that had it before, and goes back to its pool.
 */
static void ppe_test_lane_memory(struct kunit *test)
{
	/* Pages of this order come one by one, so that the next one is the last one again. */
	const struct page_pool_params params = { .order = 1, .pool_size = 16, .nid = NUMA_NO_NODE };
	const struct ppe_test_up u = { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IP, 1000 };
	struct ppe_test_mapped *x = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe_test_net *n = w->n;
	struct page_pool *pool = page_pool_create(&params);
	struct xdp_frame *frame;
	struct ppe_lane *lane;
	struct page *page;
	unsigned int i, len, num;
	struct sk_buff *skb;
	u8 mac[ETH_ALEN];
	int way;

	KUNIT_ASSERT_NOT_NULL(test, x);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pool);
	ppe_test_who(w, PPE_TEST_CABLE, mac);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, ppe_test_net_port(n, 2), mac, 0, NUD_NOARP), 0);
	ppe_test_settled(n);
	ppe_test_lane_forget(n);
	for (i = 0; i < 4; i++) {
		len = ppe_test_up_put(w, w->in, &u, i + 1);
		frame = ppe_test_lane_frame(test, i & 1 ? pool : NULL, w->in, len, &page);
		if (!(i & 1))
			get_page(page);
		WRITE_ONCE(x->page, page);
		atomic_set(&x->num, 0);
		ppe_test_watch(test, &x->watch, PPE_TEST_MAP, ppe_test_lane_mapped);
		local_bh_disable();
		rcu_read_lock();
		lane = qcom_ppe_rx_find(w->dev[0]);
		way = lane ? qcom_ppe_rx_takes(lane, w->in, len) : 0;
		if (way)
			qcom_ppe_rx(lane, way, &frame, 1);
		rcu_read_unlock();
		local_bh_enable();
		KUNIT_EXPECT_NE(test, way, 0);
		ppe_test_hw_sync(n->hw);
		ppe_test_fail_stop(&x->watch);
		KUNIT_EXPECT_EQ(test, atomic_read(&x->num), 1);
		KUNIT_EXPECT_EQ_MSG(test, !!(x->attrs & DMA_ATTR_SKIP_CPU_SYNC), i & 1,
				    "frame %u", i);
		for (num = 0; (skb = ppe_test_up_out(w)); num++) {
			KUNIT_EXPECT_EQ(test, PPE_MODEL_CB(skb)->port, 2);
			KUNIT_EXPECT_EQ(test, skb->len, len);
			KUNIT_EXPECT_MEMEQ(test, skb->data, w->in, min(len, skb->len));
			kfree_skb(skb);
		}
		KUNIT_EXPECT_EQ(test, num, 1);
		if (i & 1) {
			struct page *next;

			KUNIT_EXPECT_TRUE(test, ppe_test_wait(({
				local_bh_disable();
				next = page_pool_dev_alloc_pages(pool);
				local_bh_enable();
				if (next)
					page_pool_put_full_page(pool, next, false);
				next == page;
			})));
		} else {
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(page_ref_count(page) == 1));
			put_page(page);
		}
	}
	page_pool_destroy(pool);
	ppe_test_wifi_stop(w);
}

/* The switch still has frames for a number whose interface has gone. Nobody keeps them. */
static void ppe_test_lane_nobody(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe *ppe = w->n->hw->ppe;
	const struct ppe_res *r = &ppe->res[PPE_RES_VPORT];
	struct xdp_frame *frames[3];
	struct page *page[3];
	unsigned int i, number = 0;

	for (i = r->base; i < r->base + r->count; i++)
		if (!rcu_access_pointer(ppe->lanes[i].dev) && !ppe->lanes[i].again &&
		    !ppe->lanes[i].group)
			number = i;
	KUNIT_ASSERT_NE(test, number, 0);
	for (i = 0; i < ARRAY_SIZE(frames); i++) {
		frames[i] = ppe_test_lane_frame(test, NULL, w->in, ETH_ZLEN, &page[i]);
		get_page(page[i]);
	}
	local_bh_disable();
	rcu_read_lock();
	ppe_lane_xmit(ppe, number, frames, ARRAY_SIZE(frames));
	rcu_read_unlock();
	local_bh_enable();
	ppe_test_hw_sync(w->n->hw);
	KUNIT_EXPECT_NULL(test, ppe_test_air_out(w));
	for (i = 0; i < ARRAY_SIZE(frames); i++) {
		KUNIT_EXPECT_EQ(test, page_ref_count(page[i]), 1);
		put_page(page[i]);
	}
	/* There is no port 0, and no speed that frames for it would have to wait for. */
	KUNIT_EXPECT_EQ(test, ppe_way(ppe, PPE_PORT_CPU), PPE_WAY_ANY);
	ppe_test_wifi_stop(w);
}

/* Who sends to whom in the bridge */
static const struct ppe_test_up ppe_test_ups[] = {
	{ PPE_TEST_CABLE, PPE_TEST_THERE, ETH_P_IP },
	{ PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IP },
	{ PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IP },
	{ PPE_TEST_CABLE, PPE_TEST_THERE, ETH_P_IPV6 },
	{ PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IPV6 },
	{ PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IPV6 },
};

static const char *ppe_test_up_name(const struct ppe_test_up *u)
{
	return u->from == PPE_TEST_CABLE ? "from the cable" :
	       u->to == PPE_TEST_CABLE ? "to the cable" : "from one to the other";
}

/* Two interfaces and the cable, and everybody knows where the others are. */
static struct ppe_test_wifi *ppe_test_ups_start(struct kunit *test, bool filtering)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, filtering);
	u8 mac[ETH_ALEN];

	ppe_test_who(w, PPE_TEST_CABLE, mac);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(w->n, ppe_test_net_port(w->n, 2), mac, 0, NUD_NOARP),
			0);
	ppe_test_settled(w->n);

	return w;
}

/* Everything goes by the switch if nobody has to see it. */
static void ppe_test_ups_fast(struct ppe_test_wifi *w, u16 *id, const char *what)
{
	unsigned int i, num, hw;

	ppe_test_settled(w->n);
	ppe_test_lane_forget(w->n);
	for (i = 0; i < ARRAY_SIZE(ppe_test_ups); i++) {
		num = ppe_test_up_send(w, &ppe_test_ups[i], ++*id, &hw);
		KUNIT_EXPECT_TRUE_MSG(w->n->test, num == 1 && hw == 1,
				      "%s, %s: it came %u times, %u by the switch", what,
				      ppe_test_up_name(&ppe_test_ups[i]), num, hw);
	}
}

static unsigned int ppe_test_hook_drops(void *priv, struct sk_buff *skb,
					const struct nf_hook_state *state)
{
	/* The bridge sends some of its own. */
	if (!ppe_test_up_is(skb_mac_header(skb)))
		return NF_ACCEPT;
	atomic_inc(priv);

	return NF_DROP;
}

/*
 * A rule of the bridge's own firewall sees every packet that goes from a station to the
 * cable or to another station, or back, from the moment the rule is there.
 */
static void ppe_test_lane_rules(struct kunit *test)
{
	static const struct {
		const char *what;
		unsigned int num;
	} at[] = {
		{ "before the way is known", NF_BR_PRE_ROUTING },
		{ "when it is forwarded", NF_BR_FORWARD },
		{ "when it leaves", NF_BR_POST_ROUTING },
	};
	atomic_t seen = ATOMIC_INIT(0);
	struct nf_hook_ops hook = {
		.hook = ppe_test_hook_drops, .priv = &seen, .pf = NFPROTO_BRIDGE,
		.priority = NF_BR_PRI_FILTER_BRIDGED,
	};
	unsigned int i, k, num, hw;
	struct ppe_test_wifi *w;
	u16 id = 0;

	if (!IS_ENABLED(CONFIG_NETFILTER_FAMILY_BRIDGE))
		kunit_skip(test, "needs NETFILTER_FAMILY_BRIDGE");

	w = ppe_test_ups_start(test, false);
	ppe_test_ups_fast(w, &id, "without a rule");
	for (i = 0; i < ARRAY_SIZE(at); i++) {
		hook.hooknum = at[i].num;
		KUNIT_ASSERT_EQ(test, nf_register_net_hook(&init_net, &hook), 0);
		for (k = 0; k < ARRAY_SIZE(ppe_test_ups); k++) {
			atomic_set(&seen, 0);
			num = ppe_test_up_send(w, &ppe_test_ups[k], ++id, &hw);
			KUNIT_EXPECT_TRUE_MSG(test, num == 0 && atomic_read(&seen) == 1,
					      "%s, %s: it came %u times, the rule has seen %d",
					      at[i].what, ppe_test_up_name(&ppe_test_ups[k]),
					      num, atomic_read(&seen));
		}
		nf_unregister_net_hook(&init_net, &hook);
		ppe_test_ups_fast(w, &id, "without a rule again");
	}
	ppe_test_wifi_stop(w);
}

enum ppe_test_mind {
	PPE_TEST_MIND_ISOLATED, PPE_TEST_MIND_TUNNEL, PPE_TEST_MIND_TAG, PPE_TEST_MIND_QUEUE,
	PPE_TEST_MIND_TC, PPE_TEST_MIND_HOOK, PPE_TEST_MINDS,
};

static const char * const ppe_test_minds[] = {
	"isolated", "with tunnels for its VLANs", "with a tag", "with a queue",
	"with a hook of tc", "with a hook of netfilter",
};

/* Something that is not for the switch at the interface that is to get the frames */
static void ppe_test_mind(struct ppe_test_wifi *w, enum ppe_test_mind mind,
			  struct nf_hook_ops *hook, bool on)
{
	struct net_device *to = w->dev[1];
	struct ppe_test_net *n = w->n;
	int ret = 0;

	switch (mind) {
	case PPE_TEST_MIND_ISOLATED:
		ret = ppe_test_brport(n, to, IFLA_BRPORT_ISOLATED, on);
		break;
	case PPE_TEST_MIND_TUNNEL:
		ret = ppe_test_brport(n, to, IFLA_BRPORT_VLAN_TUNNEL, on);
		break;
	case PPE_TEST_MIND_TAG:
		ret = ppe_test_vlan(n, to, 1, BRIDGE_VLAN_INFO_PVID |
				    (on ? 0 : BRIDGE_VLAN_INFO_UNTAGGED));
		break;
	case PPE_TEST_MIND_QUEUE:
		ret = on ? ppe_test_qdisc(n, to, TC_H_ROOT, 0x10000, "pfifo", 0, NULL, 0,
					  NLM_F_CREATE) : ppe_test_qdisc_del(n, to, TC_H_ROOT);
		break;
	case PPE_TEST_MIND_TC:
		ret = on ? ppe_test_qdisc(n, to, TC_H_CLSACT, TC_H_MAKE(TC_H_CLSACT, 0), "clsact",
					  0, NULL, 0, NLM_F_CREATE) :
			   ppe_test_qdisc_del(n, to, TC_H_CLSACT);
		break;
	default:
		if (on)
			ret = nf_register_net_hook(&init_net, hook);
		else
			nf_unregister_net_hook(&init_net, hook);
	}
	KUNIT_ASSERT_EQ_MSG(n->test, ret, 0, "%s: %s", ppe_test_minds[mind], n->why);
}

/*
 * What an interface does not take from the switch comes to it by the bridge: from the cable,
 * and also from another interface, the first packet as well as those after it.
 */
static void ppe_test_lane_minds(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_ups_start(test, true);
	atomic_t seen = ATOMIC_INIT(0);
	struct nf_hook_ops hook = {
		.hook = ppe_test_hook_seen, .priv = &seen, .pf = NFPROTO_NETDEV,
		.hooknum = NF_NETDEV_EGRESS, .dev = w->dev[1],
	};
	unsigned int i, k, num, hw;
	u16 id = 0;

	ppe_test_ups_fast(w, &id, "at the start");
	for (i = 0; i < PPE_TEST_MINDS; i++) {
		ppe_test_mind(w, i, &hook, true);
		ppe_test_settled(w->n);
		for (k = 0; k < 2 * ARRAY_SIZE(ppe_test_ups); k++) {
			const struct ppe_test_up *u = &ppe_test_ups[k % ARRAY_SIZE(ppe_test_ups)];

			if (u->to != PPE_TEST_THERE)
				continue;
			/* First with what it has seen before, then it looks again. */
			if (k == ARRAY_SIZE(ppe_test_ups))
				ppe_test_lane_forget(w->n);
			num = ppe_test_up_send(w, u, ++id, &hw);
			KUNIT_EXPECT_TRUE_MSG(test, num == 1 && !hw,
					      "%s, %s, %u: it came %u times, %u by the switch",
					      ppe_test_minds[i], ppe_test_up_name(u), k, num, hw);
		}
		ppe_test_mind(w, i, &hook, false);
		ppe_test_ups_fast(w, &id, ppe_test_minds[i]);
	}
	ppe_test_wifi_stop(w);
}

/*
 * The switch takes both interfaces for one port, that of the host, so what goes from one to
 * the other leaves where it came in. A port of its own gets nothing back.
 */
static void ppe_test_lane_across(struct kunit *test)
{
	static const struct ppe_test_up row[] = {
		{ PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IP },
		{ PPE_TEST_THERE, PPE_TEST_HERE, ETH_P_IP },
		{ PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IPV6, 1514 },
		{ PPE_TEST_THERE, PPE_TEST_HERE, ETH_P_IPV6, 1514 },
	};
	struct ppe_test_wifi *w = ppe_test_ups_start(test, false);
	const struct ppe_test_up back = { PPE_TEST_CABLE, PPE_TEST_CABLE, ETH_P_IP };
	struct ppe_model_fwd fwd = {};
	unsigned int i, num, hw, len;
	bool took;

	ppe_test_lane_forget(w->n);
	for (i = 0; i < ARRAY_SIZE(row); i++) {
		num = ppe_test_up_send(w, &row[i], i + 1, &hw);
		KUNIT_EXPECT_TRUE_MSG(test, num == 1 && hw == 1,
				      "%u: it came %u times, %u by the switch", i, num, hw);
	}

	len = ppe_test_up_put(w, w->in, &back, i + 1);
	w->in[ETH_ALEN + 3] = 1;
	took = ppe_test_wait(ppe_model_l2_rx(w->m, 2, w->in, len, PPE_HOST_RXDESC(0), &fwd));
	KUNIT_ASSERT_TRUE(test, took);
	KUNIT_EXPECT_EQ(test, fwd.ports, 0);
	ppe_test_hw_sync(w->n->hw);
	KUNIT_EXPECT_NULL(test, ppe_test_up_out(w));
	ppe_test_wifi_stop(w);
}

/* Where the switch has an address: a port's number, or -1 */
static int ppe_test_fdb_at(struct ppe_test_wifi *w, const u8 *mac)
{
	struct ppe_fdb e;
	unsigned int k;

	for (k = 0; k < PPE_FDB_ENTRIES; k++) {
		ppe_unpack_fdb(w->m->fdb[k], &e);
		if (e.valid && e.mac == ether_addr_to_u64(mac))
			return e.dst;
	}

	return -1;
}

/* A sender that somebody behind an interface has made up */
static void ppe_test_made_up(u8 *mac, u8 set, u16 i)
{
	memcpy(mac, ((const u8 []){ 0x02, 0xaa, 0, set, i >> 8, i }), ETH_ALEN);
}

/* How many of those the switch has at a port */
static unsigned int ppe_test_made_up_at(struct ppe_test_wifi *w, u8 dst)
{
	unsigned int k, num = 0;
	struct ppe_fdb e;

	for (k = 0; k < PPE_FDB_ENTRIES; k++) {
		ppe_unpack_fdb(w->m->fdb[k], &e);
		num += e.valid && e.dst == dst && e.mac >> 32 == 0x02aa;
	}

	return num;
}

static void ppe_test_made_up_put(struct ppe_test_wifi *w, u8 set, u16 i)
{
	struct ethhdr *eth = (void *)w->in;

	memset(w->in, 0, ETH_ZLEN);
	ether_addr_copy(eth->h_dest, w->br->dev_addr);
	ppe_test_made_up(eth->h_source, set, i);
	eth->h_proto = htons(PPE_TEST_ETYPE);
}

/* Some of a set speak behind an interface. */
static void ppe_test_made_up_in(struct ppe_test_wifi *w, unsigned int who, u8 set,
				unsigned int first, unsigned int num)
{
	unsigned int i;

	for (i = 0; i < num; i++) {
		ppe_test_made_up_put(w, set, first + i);
		ppe_test_lane_rx(w->n, w->dev[who], w->in, ETH_ZLEN);
		if (i % 256 == 255)
			ppe_test_settled(w->n);
	}
	ppe_test_settled(w->n);
}

/* One of them speaks at port 2. The switch learns from it if the bridge does not stop that. */
static void ppe_test_made_up_wired(struct ppe_test_wifi *w, u8 set, u16 i)
{
	struct ppe_model_fwd fwd = {};

	ppe_test_made_up_put(w, set, i);
	KUNIT_ASSERT_TRUE(w->n->test, ppe_test_wait(ppe_model_l2_rx(w->m, 2, w->in, ETH_ZLEN,
								    PPE_HOST_RXDESC(0), &fwd)));
	ppe_test_settled(w->n);
}

/* A packet for one of them: how often it comes to @dev, or to @port if that is NULL */
static unsigned int ppe_test_made_up_gets(struct ppe_test_wifi *w, enum ppe_test_who from, u8 set,
					  u16 i, const struct net_device *dev, unsigned int port)
{
	const struct ppe_test_up u = { from, PPE_TEST_THERE, ETH_P_IP };
	unsigned int len = ppe_test_up_put(w, w->in, &u, i), num = 0;
	struct ppe_model_fwd fwd = {};
	struct sk_buff *skb;

	ppe_test_made_up(w->in, set, i);
	ppe_test_lane_forget(w->n);
	if (from == PPE_TEST_CABLE)
		KUNIT_ASSERT_TRUE(w->n->test, ppe_test_wait(ppe_model_l2_rx(w->m, 2, w->in, len,
									    PPE_HOST_RXDESC(0),
									    &fwd)));
	else
		ppe_test_lane_rx(w->n, w->dev[from], w->in, len);
	ppe_test_hw_sync(w->n->hw);
	for (; (skb = ppe_test_up_out(w)); kfree_skb(skb))
		num += dev ? skb->dev == dev : PPE_MODEL_CB(skb)->port == port;

	return num;
}

/*
 * Behind an interface can be a bridge, and that can make up senders. They leave room in the
 * switch for hosts at its ports, and one of them that has no place there gets its packets by
 * the bridge. When they have gone, others have their places.
 */
static void ppe_test_lane_many(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, false);
	u8 mac[ETH_ALEN], host[ETH_ALEN] = { 0x02, 0xbb };
	const int number = ppe_test_lane_number(w->n, w->dev[1]);
	unsigned int i, k, num, out = 0;
	struct ethhdr *eth = (void *)w->in;
	struct ppe_test_net *n = w->n;

	for (k = 0; k < 2; k++) {
		ppe_test_made_up_in(w, 1, k, 0, 2 * PPE_FDB_ENTRIES);
		/* Some of them have a place. */
		ppe_test_made_up(mac, k, 1);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_fdb_at(w, mac), number, "%u", k);
		KUNIT_EXPECT_LE_MSG(test, ppe_test_made_up_at(w, number), PPE_LEARN_MAX, "%u", k);

		/* Hosts at port 2 that speak for the first time */
		host[3] = k;
		for (i = 0; i < 256; i++) {
			struct ppe_model_fwd fwd = {};
			bool took;

			host[5] = i;
			ether_addr_copy(eth->h_source, host);
			took = ppe_test_wait(ppe_model_l2_rx(w->m, 2, w->in, 60,
							     PPE_HOST_RXDESC(0), &fwd));
			KUNIT_ASSERT_TRUE(test, took);
		}
		ppe_test_settled(n);
		for (i = 0, num = 0; i < 256; i++) {
			host[5] = i;
			num += ppe_test_fdb_at(w, host) == 2;
		}
		KUNIT_EXPECT_EQ_MSG(test, num, 256, "%u: hosts at the port", k);

		/* A packet for each of some that have a place or have none */
		for (i = 0; i < 2 * PPE_FDB_ENTRIES; i += 97) {
			ppe_test_made_up(mac, k, i);
			out += ppe_test_fdb_at(w, mac) < 0;
			num = ppe_test_made_up_gets(w, PPE_TEST_HERE, k, i, w->dev[1], 0);
			KUNIT_EXPECT_EQ_MSG(test, num, 1, "%u: packet for %u", k, i);
		}
		KUNIT_EXPECT_GT(test, out, 0);
		KUNIT_EXPECT_EQ(test, ppe_test_station_at(w, 0),
				ppe_test_lane_number(n, w->dev[0]));

		KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, w->br, (struct ppe_test_attr)
						      { IFLA_BR_FDB_FLUSH }), 0);
		ppe_test_settled(n);
		/* The bridge does not know of the hosts that the switch has learned itself. */
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_made_up_at(w, number), 0, "%u", k);
	}
	ppe_test_wifi_stop(w);
}

static void ppe_test_made_up_are(struct ppe_test_wifi *w, int number, u8 set, unsigned int num,
				 const char *what)
{
	unsigned int i, is = 0;
	u8 mac[ETH_ALEN];

	ppe_test_settled(w->n);
	for (i = 0; i < min(num, 100U) + 10; i++) {
		ppe_test_made_up(mac, set, i);
		is += ppe_test_fdb_at(w, mac) == number;
	}
	KUNIT_EXPECT_EQ_MSG(w->n->test, is, num ? min(num, 100U) + (num > 100) * 10 : 0, "%s",
			    what);
	KUNIT_EXPECT_EQ_MSG(w->n->test, ppe_test_made_up_at(w, number), num, "%s", what);
}

/* The driver looks who of them still sends. */
static void ppe_test_silent_look(struct ppe_test_wifi *w)
{
	flush_delayed_work(&w->n->hw->ppe->l2->silent);
	ppe_test_settled(w->n);
}

/*
 * However such a sender goes, the next one gets its place: it is deleted, it is silent, it
 * moves to a port and back, the interface leaves the bridge, or the bridge goes. What the
 * user has entered and the kernel's own addresses need no such place.
 */
static void ppe_test_lane_learned(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, false);
	int number = ppe_test_lane_number(w->n, w->dev[1]);
	struct ppe_test_up u = { PPE_TEST_THERE, PPE_TEST_CABLE, ETH_P_IP };
	struct ethhdr *eth = (void *)w->in;
	struct ppe_test_net *n = w->n;
	struct sockaddr_storage ss = {};
	unsigned int i, len;
	unsigned long end;
	u8 mac[ETH_ALEN];
	int ret;

	ppe_test_made_up_in(w, 1, 0, 0, 100);
	ppe_test_made_up_are(w, number, 0, 100, "at the start");
	for (i = 0; i < 100; i++) {
		ppe_test_made_up(mac, 0, i);
		KUNIT_EXPECT_EQ(test, ppe_test_fdb(n, w->dev[1], mac, 0, -1), 0);
	}
	ppe_test_made_up_are(w, number, 0, 0, "deleted");

	/* The bridge hears nothing of those whose packets the switch gets, the driver does. */
	KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, w->br, (struct ppe_test_attr)
					      PPE_TEST_U32(IFLA_BR_AGEING_TIME, 300)), 0);
	ppe_test_who(w, PPE_TEST_CABLE, mac);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, ppe_test_net_port(n, 2), mac, 0, NUD_NOARP), 0);
	ppe_test_made_up_in(w, 1, 1, 0, 40);
	ppe_test_lane_forget(n);
	for (i = 0; i < 20; i++) {
		len = ppe_test_up_put(w, w->in, &u, i);
		ppe_test_made_up(eth->h_source, 1, i);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_lane_rx(n, w->dev[1], w->in, len), "%u", i);
	}
	for (end = jiffies + 12 * HZ;
	     ppe_test_made_up_at(w, number) && time_before(jiffies, end); msleep(100))
		ppe_test_silent_look(w);
	ppe_test_made_up_are(w, number, 1, 0, "silent");
	KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, w->br, (struct ppe_test_attr)
					      PPE_TEST_U32(IFLA_BR_AGEING_TIME, 30000)), 0);

	/* The first frame at the port tells the bridge, and the switch learns from the next. */
	ppe_test_made_up_in(w, 1, 2, 0, 40);
	for (i = 0; i < 2 * 40; i++)
		ppe_test_made_up_wired(w, 2, i / 2);
	ppe_test_made_up_are(w, number, 2, 0, "at a port");
	ppe_test_made_up_are(w, 2, 2, 40, "at a port");
	ppe_test_made_up_in(w, 1, 2, 0, 40);
	ppe_test_made_up_are(w, number, 2, 40, "back from a port");

	/* More than have a place */
	ppe_test_made_up_in(w, 1, 2, 0, PPE_LEARN_MAX + 100);
	ppe_test_made_up_are(w, number, 2, PPE_LEARN_MAX, "too many");
	ppe_test_made_up(mac, 2, PPE_LEARN_MAX + 50);
	KUNIT_EXPECT_EQ(test, ppe_test_fdb_at(w, mac), -1);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, w->dev[1], mac, 0, NUD_NOARP), 0);
	ppe_test_settled(n);
	KUNIT_EXPECT_EQ(test, ppe_test_fdb_at(w, mac), number);
	ss.ss_family = w->br->type;
	ppe_test_made_up(ss.__data, 0xff, 0);
	rtnl_lock();
	ret = dev_set_mac_address(w->br, &ss, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, ret, 0);
	ppe_test_settled(n);
	KUNIT_EXPECT_EQ(test, ppe_test_fdb_at(w, ss.__data), PPE_PORT_CPU);
	ppe_test_made_up_are(w, number, 2, PPE_LEARN_MAX + 1, "the user's and the bridge's too");

	ppe_test_join(n, w->dev[1], NULL);
	ppe_test_made_up_are(w, number, 2, 0, "without the bridge");
	ppe_test_silent_look(w);
	ppe_test_join(n, w->dev[1], w->br);
	ppe_test_settled(n);
	number = ppe_test_lane_number(n, w->dev[1]);
	ppe_test_made_up_in(w, 1, 3, 0, PPE_LEARN_MAX + 100);
	ppe_test_made_up_are(w, number, 3, PPE_LEARN_MAX, "in the bridge again");
	ppe_test_link_del(n, PPE_TEST_LANE_BR);
	ppe_test_made_up_are(w, number, 3, 0, "the bridge is gone");
	ppe_test_silent_look(w);
	ppe_test_wifi_stop(w);
}

/* Each of @num from the first one on is where @at says, and gets a packet once. */
static void ppe_test_made_up_know(struct ppe_test_wifi *w, u8 set, unsigned int first,
				  unsigned int num, int at, unsigned int who, const char *what)
{
	struct kunit *test = w->n->test;
	unsigned int i, k, came;
	u8 mac[ETH_ALEN];

	for (i = first; i < first + num; i++) {
		ppe_test_made_up(mac, set, i);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_fdb_at(w, mac), at, "%s, %u", what, i);
		for (k = 0; k < 2; k++) {
			came = ppe_test_made_up_gets(w, k ? PPE_TEST_CABLE : !who, set, i,
						     w->dev[who], 0);
			KUNIT_EXPECT_EQ_MSG(test, came, 1, "%s, %u, from %s", what, i,
					    k ? "the cable" : "the other interface");
		}
	}
}

/*
 * Somebody behind one interface makes up senders until the switch takes no more. Who is
 * behind another one is learned as before, a new one or one that was at a port until now.
 * One that there is no room for is nowhere in the switch, also not where it was before, so
 * that its packets go to the host too and come by the bridge.
 */
static void ppe_test_lane_crowd_in(struct kunit *test, bool filtering)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, filtering);
	unsigned int i;
	int number[2];

	for (i = 0; i < 2; i++)
		number[i] = ppe_test_lane_number(w->n, w->dev[i]);
	ppe_test_made_up_in(w, 1, 0, 0, PPE_LEARN_MAX + 20);
	KUNIT_EXPECT_EQ(test, ppe_test_made_up_at(w, number[1]), PPE_LEARN_MAX);

	ppe_test_made_up_in(w, 0, 1, 0, 4);
	ppe_test_made_up_know(w, 1, 0, 4, number[0], 0, "new");
	for (i = 0; i < 2 * 4; i++)
		ppe_test_made_up_wired(w, 2, i / 2);
	KUNIT_EXPECT_EQ(test, ppe_test_made_up_at(w, 2), 4);
	ppe_test_made_up_in(w, 0, 2, 0, 4);
	ppe_test_made_up_know(w, 2, 0, 4, number[0], 0, "from a port");

	for (i = 0; i < 2 * 4; i++)
		ppe_test_made_up_wired(w, 3, i / 2);
	KUNIT_EXPECT_EQ(test, ppe_test_made_up_at(w, 2), 4);
	ppe_test_made_up_in(w, 1, 3, 0, 4);
	ppe_test_made_up_know(w, 3, 0, 4, -1, 1, "from a port to the crowd");
	ppe_test_made_up_in(w, 1, 1, 0, 4);
	ppe_test_made_up_know(w, 1, 0, 4, -1, 1, "from the other interface to the crowd");
	ppe_test_made_up_in(w, 0, 3, 0, 4);
	ppe_test_made_up_know(w, 3, 0, 4, number[0], 0, "away from the crowd");
	KUNIT_EXPECT_EQ(test, ppe_test_made_up_at(w, number[1]), PPE_LEARN_MAX);
	ppe_test_wifi_stop(w);
}

static void ppe_test_lane_crowd(struct kunit *test)
{
	ppe_test_lane_crowd_in(test, false);
}

static void ppe_test_lane_crowd_vlan(struct kunit *test)
{
	ppe_test_lane_crowd_in(test, true);
}

static void ppe_test_made_up_go(struct ppe_test_wifi *w, unsigned int who, u8 set,
				unsigned int first, unsigned int num)
{
	u8 mac[ETH_ALEN];
	unsigned int i;

	for (i = first; i < first + num; i++) {
		ppe_test_made_up(mac, set, i);
		KUNIT_ASSERT_EQ(w->n->test, ppe_test_fdb(w->n, w->dev[who], mac, 0, -1), 0);
	}
	ppe_test_settled(w->n);
}

/*
 * The bridge tells of an address once. Those that there was no room for get their places when
 * half of the others have gone, whatever other interface is crowded too by then.
 */
static void ppe_test_lane_places_in(struct kunit *test, bool both)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, false);
	unsigned int i;
	int number[2];

	for (i = 0; i < 2; i++)
		number[i] = ppe_test_lane_number(w->n, w->dev[i]);
	ppe_test_made_up_in(w, 1, 1, 0, PPE_LEARN_MAX + 20);
	if (both)
		ppe_test_made_up_in(w, 0, 0, 0, PPE_LEARN_MAX + 20);
	for (i = 0; i <= both; i++)
		ppe_test_made_up_know(w, !i, PPE_LEARN_MAX, 4, -1, !i, "no room");

	ppe_test_made_up_go(w, 1, 1, 0, PPE_LEARN_MAX / 2 - 1);
	ppe_test_silent_look(w);
	KUNIT_EXPECT_EQ(test, ppe_test_made_up_at(w, number[1]), PPE_LEARN_MAX / 2 + 1);
	ppe_test_made_up_go(w, 1, 1, PPE_LEARN_MAX / 2 - 1, 1);
	ppe_test_silent_look(w);
	KUNIT_EXPECT_EQ(test, ppe_test_made_up_at(w, number[1]), PPE_LEARN_MAX / 2 + 20);
	ppe_test_made_up_know(w, 1, PPE_LEARN_MAX, 4, number[1], 1, "room at the first one");
	if (both) {
		ppe_test_made_up_know(w, 0, PPE_LEARN_MAX, 4, -1, 0, "still no room");
		ppe_test_made_up_go(w, 0, 0, 0, PPE_LEARN_MAX / 2);
		ppe_test_silent_look(w);
		ppe_test_made_up_know(w, 0, PPE_LEARN_MAX, 4, number[0], 0,
				      "room at the second one");
	}
	ppe_test_wifi_stop(w);
}

static void ppe_test_lane_places(struct kunit *test)
{
	ppe_test_lane_places_in(test, false);
}

static void ppe_test_lane_places_both(struct kunit *test)
{
	ppe_test_lane_places_in(test, true);
}

/*
 * A host behind a bond is behind both of its ports for the switch, which finds the one for a
 * packet. It gets what an interface has received for such a host as for one behind a port.
 */
static void ppe_test_lane_bond(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe_test_net *n = w->n;
	struct ppe_test_up u = { PPE_TEST_HERE, PPE_TEST_NOBODY };
	struct net_device *bond = NULL, *at;
	unsigned int i, k, len, num, members;
	const u8 host[ETH_ALEN] = { 0x02, 0xdd, 0, 0, 0, 1 };
	struct sk_buff *skb;
	bool hw;

	for (k = 0; k < 3; k++) {
		members = BIT(3);
		if (k == 1) {
			bond = ppe_test_bond(n, PPE_TEST_LANE_MORE, BOND_MODE_XOR,
					     BOND_XMIT_POLICY_LAYER2);
			KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 3), bond),
					0);
			ppe_test_join(n, bond, w->br);
			ppe_test_join(n, w->dev[0], NULL);
			ppe_test_join(n, w->dev[0], w->br);
			ppe_test_station_add(w, 0, 0);
		} else if (k == 2) {
			ppe_test_join(n, ppe_test_net_port(n, 2), NULL);
			KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 2), bond),
					0);
			members |= BIT(2);
		}
		ppe_test_links(n);
		at = k ? bond : ppe_test_net_port(n, 3);
		KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, at, host, 0, NUD_NOARP), 0);
		ppe_test_settled(n);
		ppe_test_lane_forget(n);
		for (i = 0; i < 20; i++) {
			u.proto = i & 1 ? ETH_P_IPV6 : ETH_P_IP;
			len = ppe_test_up_put(w, w->in, &u, i + 1);
			ether_addr_copy(w->in, host);
			hw = ppe_test_lane_rx(n, w->dev[0], w->in, len);
			ppe_test_hw_sync(n->hw);
			for (num = 0; (skb = ppe_test_up_out(w)); kfree_skb(skb))
				num += PPE_MODEL_CB(skb)->port ?
				       !!(members & BIT(PPE_MODEL_CB(skb)->port)) : 2;
			KUNIT_EXPECT_TRUE_MSG(test, hw && num == 1,
					      "%u ports, %u: %s the switch, it came %u times",
					      k, i, hw ? "by" : "not by", num);
		}
	}
	ppe_test_wifi_stop(w);
}

static bool ppe_test_lane_finds(const struct net_device *dev)
{
	bool found;

	local_bh_disable();
	rcu_read_lock();
	found = qcom_ppe_rx_find(dev);
	rcu_read_unlock();
	local_bh_enable();

	return found;
}

static rx_handler_result_t ppe_test_handler(struct sk_buff **skb)
{
	return RX_HANDLER_PASS;
}

/* What has to see or to stop the frames that arrive on an interface gets all of them. */
static void ppe_test_lane_found(struct kunit *test)
{
	static const struct {
		const char *what;
		int attr[2];
		u8 on;
		u8 off;
	} port[] = {
		{ "locked", { IFLA_BRPORT_LOCKED }, 1, 0 },
		{ "locked, with MAB", { IFLA_BRPORT_LOCKED, IFLA_BRPORT_MAB }, 1, 0 },
		{ "tunnels", { IFLA_BRPORT_VLAN_TUNNEL }, 1, 0 },
		{ "listening", { IFLA_BRPORT_STATE }, BR_STATE_LISTENING, BR_STATE_FORWARDING },
		{ "learning", { IFLA_BRPORT_STATE }, BR_STATE_LEARNING, BR_STATE_FORWARDING },
	};
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct net_device *dev = w->dev[0];
	struct ppe_test_net *n = w->n;
	atomic_t seen = ATOMIC_INIT(0);
	struct nf_hook_ops hook[2] = {
		{
			.hook = ppe_test_hook_seen, .priv = &seen, .pf = NFPROTO_NETDEV,
			.hooknum = NF_NETDEV_INGRESS, .dev = dev,
			.hook_ops_type = NF_HOOK_OP_NFT_FT,
		}, {
			.hook = ppe_test_hook_seen, .priv = &seen, .pf = NFPROTO_NETDEV,
			.hooknum = NF_NETDEV_INGRESS, .dev = dev, .priority = 1,
		},
	};
	struct ppe_edma *e = n->hw->ppe->edma;
	unsigned int i, k;
	int ret;

	KUNIT_EXPECT_TRUE(test, ppe_test_lane_finds(dev));
	KUNIT_EXPECT_FALSE(test, ppe_test_lane_finds(w->br));
	KUNIT_EXPECT_FALSE(test, ppe_test_lane_finds(ppe_test_net_port(n, 2)));
	for (i = 0; i < ARRAY_SIZE(port); i++) {
		for (k = 0; k < 2 && port[i].attr[k]; k++)
			KUNIT_ASSERT_EQ_MSG(test, ppe_test_brport(n, dev, port[i].attr[k],
								  port[i].on), 0, "%s: %s",
					    port[i].what, n->why);
		ppe_test_settled(n);
		KUNIT_EXPECT_FALSE_MSG(test, ppe_test_lane_finds(dev), "%s", port[i].what);
		while (k--)
			KUNIT_ASSERT_EQ_MSG(test, ppe_test_brport(n, dev, port[i].attr[k],
								  port[i].off), 0, "%s: %s",
					    port[i].what, n->why);
		ppe_test_settled(n);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_lane_finds(dev), "no longer %s",
				      port[i].what);
	}

	/* A queue is for what leaves. */
	KUNIT_ASSERT_EQ(test, ppe_test_qdisc(n, dev, TC_H_ROOT, 0x10000, "pfifo", 0, NULL, 0,
					     NLM_F_CREATE), 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_lane_finds(dev));
	KUNIT_ASSERT_EQ(test, ppe_test_qdisc_del(n, dev, TC_H_ROOT), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_qdisc(n, dev, TC_H_CLSACT, TC_H_MAKE(TC_H_CLSACT, 0),
					     "clsact", 0, NULL, 0, NLM_F_CREATE), 0);
	KUNIT_EXPECT_FALSE(test, ppe_test_lane_finds(dev));
	KUNIT_ASSERT_EQ(test, ppe_test_qdisc_del(n, dev, TC_H_CLSACT), 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_lane_finds(dev));

	/* The switch does what a flowtable would do. */
	KUNIT_ASSERT_EQ(test, nf_register_net_hook(&init_net, &hook[0]), 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_lane_finds(dev));
	KUNIT_ASSERT_EQ(test, nf_register_net_hook(&init_net, &hook[1]), 0);
	KUNIT_EXPECT_FALSE(test, ppe_test_lane_finds(dev));
	nf_unregister_net_hook(&init_net, &hook[0]);
	KUNIT_EXPECT_FALSE(test, ppe_test_lane_finds(dev));
	nf_unregister_net_hook(&init_net, &hook[1]);
	KUNIT_EXPECT_TRUE(test, ppe_test_lane_finds(dev));

	/* Nobody runs it: no frame comes while it is there. */
	rcu_assign_pointer(dev->xdp_prog, (struct bpf_prog *)w);
	KUNIT_EXPECT_FALSE(test, ppe_test_lane_finds(dev));
	RCU_INIT_POINTER(dev->xdp_prog, NULL);

	WRITE_ONCE(e->closed, true);
	KUNIT_EXPECT_FALSE(test, ppe_test_lane_finds(dev));
	WRITE_ONCE(e->closed, false);
	KUNIT_EXPECT_TRUE(test, ppe_test_lane_finds(dev));

	/* Outside of the bridge somebody else can have the frames. */
	ppe_test_join(n, dev, NULL);
	ppe_test_settled(n);
	KUNIT_EXPECT_TRUE(test, ppe_test_lane_finds(dev));
	rtnl_lock();
	ret = netdev_rx_handler_register(dev, ppe_test_handler, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, ppe_test_lane_finds(dev));
	rtnl_lock();
	netdev_rx_handler_unregister(dev);
	rtnl_unlock();
	KUNIT_EXPECT_TRUE(test, ppe_test_lane_finds(dev));

	ppe_test_xdp_set(dev, false);
	ppe_test_settled(n);
	KUNIT_EXPECT_FALSE(test, ppe_test_lane_finds(dev));
	ppe_test_xdp_set(dev, true);
	ppe_test_settled(n);
	KUNIT_EXPECT_TRUE(test, ppe_test_lane_finds(dev));
	ppe_test_wifi_stop(w);
}

static u64 ppe_test_rx_dropped(struct net_device *dev)
{
	struct rtnl_link_stats64 st;

	return dev_get_stats(dev, &st)->rx_dropped;
}

/* What finds no room, or no address for the engine, is lost and counted at its interface. */
static void ppe_test_lane_full(struct kunit *test)
{
	const struct ppe_test_up u = { PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IP };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, false);
	struct net_device *dev = w->dev[0];
	struct ppe_txq *q = w->n->hw->ppe->edma->txq[PPE_LANE_RING];
	unsigned int i, sent, came = 0;
	struct ppe_test_fail fail;
	struct sk_buff *skb;

	ppe_test_hw_sync(w->n->hw);
	w->m->edma.hold = true;
	for (sent = 0; sent < PPE_LANE_SIZE && !ppe_test_rx_dropped(dev); sent++) {
		ppe_test_up_put(w, w->in, &u, sent);
		KUNIT_ASSERT_TRUE(test, ppe_test_lane_rx(w->n, dev, w->in, 200));
	}
	sent--;
	/* Two descriptors each. A ring whose last one is used looks empty to the engine. */
	KUNIT_EXPECT_EQ(test, sent, PPE_LANE_SIZE / 2 - 1);
	for (i = 0; i < 3; i++)
		KUNIT_EXPECT_TRUE(test, ppe_test_lane_rx(w->n, dev, w->in, 200));
	KUNIT_EXPECT_EQ(test, ppe_test_rx_dropped(dev), 4);

	while (w->m->edma.hold) {
		/* No more than the ring for the host has room for */
		w->m->edma.step = 64;
		ppe_model_edma_run(w->m);
		ppe_test_hw_sync(w->n->hw);
	}
	w->m->edma.step = 0;
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(q->head) == READ_ONCE(q->tail)));
	while ((skb = ppe_test_up_out(w))) {
		KUNIT_EXPECT_EQ(test, ppe_test_up_id(skb->data), came);
		KUNIT_EXPECT_PTR_EQ(test, skb->dev, w->dev[1]);
		kfree_skb(skb);
		came++;
	}
	KUNIT_EXPECT_EQ(test, came, sent);

	ppe_test_up_put(w, w->in, &u, 1);
	ppe_test_fail_start(test, &fail, PPE_TEST_MAP, false, 0, 1);
	ppe_test_lane_rx(w->n, dev, w->in, 200);
	KUNIT_EXPECT_EQ(test, ppe_test_fail_stop(&fail), 1);
	ppe_test_hw_sync(w->n->hw);
	KUNIT_EXPECT_NULL(test, ppe_test_up_out(w));
	KUNIT_EXPECT_EQ(test, ppe_test_rx_dropped(dev), 5);
	KUNIT_EXPECT_TRUE(test, ppe_test_lane_rx(w->n, dev, w->in, 200));
	ppe_test_hw_sync(w->n->hw);
	skb = ppe_test_up_out(w);
	KUNIT_EXPECT_NOT_NULL(test, skb);
	kfree_skb(skb);
	KUNIT_EXPECT_EQ(test, ppe_test_rx_dropped(dev), 5);
	ppe_test_wifi_stop(w);
}

/* A mark has to be in the part of the frame that is copied, and that has 42 bytes. */
static bool ppe_test_up_ecn(const struct ppe_test_up *u)
{
	return u->tos & INET_ECN_MASK && (!u->len || u->len >= 42);
}

/*
 * Send for @ms with frames that wait for some milliseconds, and return how many are marked,
 * or are lost if they cannot be. All others arrive as they were. @us is how long there was a
 * frame in front of the one that was sent.
 */
static unsigned int ppe_test_lane_waits(struct ppe_test_wifi *w, const struct ppe_test_up *u,
					unsigned int behind, unsigned int ms, unsigned int *us)
{
	bool ecn = ppe_test_up_ecn(u);
	struct ppe_test_up ce = *u;
	struct kunit *test = w->n->test;
	unsigned int sent = 0, came = 0, marked = 0, len, lost;
	u64 was = ppe_test_rx_dropped(w->dev[0]);
	ktime_t first = 0, start = ktime_get();
	struct sk_buff *skb;
	u16 id, next = 1;

	*us = 0;
	ce.tos |= INET_ECN_CE;
	for (;;) {
		const bool more = ktime_ms_delta(ktime_get(), start) < ms;

		if (more) {
			/* The first one finds the ring empty. */
			if (sent == 1)
				first = ktime_get();
			len = ppe_test_up_put(w, w->in, u, ++sent);
			KUNIT_EXPECT_TRUE(test, ppe_test_lane_rx(w->n, w->dev[0], w->in, len));
			if (sent > 1)
				*us = ktime_us_delta(ktime_get(), first);
		}
		usleep_range(5000, 6000);
		if (sent > behind || !more) {
			w->m->edma.step = more ? 1 : 0;
			ppe_model_edma_run(w->m);
			ppe_test_hw_sync(w->n->hw);
		}
		while ((skb = ppe_test_up_out(w))) {
			id = ppe_test_up_id(skb->data);
			KUNIT_EXPECT_GE(test, id, next);
			next = id + 1;
			len = ppe_test_up_put(w, w->want, u, id);
			KUNIT_EXPECT_EQ(test, skb->len, len);
			if (memcmp(skb->data, w->want, len)) {
				ppe_test_up_put(w, w->want, &ce, id);
				KUNIT_EXPECT_MEMEQ_MSG(test, skb->data, w->want, len, "number %u",
						       id);
				marked++;
			}
			came++;
			kfree_skb(skb);
		}
		/* The last ones wait for a poll, which can be late. */
		lost = ppe_test_rx_dropped(w->dev[0]) - was;
		if (!more && (came + lost == sent ||
			      ktime_ms_delta(ktime_get(), start) > ms + 2 * MSEC_PER_SEC))
			break;
	}
	lost = sent - came;
	KUNIT_EXPECT_EQ(test, ppe_test_rx_dropped(w->dev[0]) - was, lost);
	KUNIT_EXPECT_EQ(test, ecn ? lost : marked, 0);

	return ecn ? marked : lost;
}

/* Port 2 has a link of this speed, and the station behind it is known there. */
static void ppe_test_lane_cable(struct ppe_test_wifi *w, int speed)
{
	u8 mac[ETH_ALEN];

	ppe_test_link(w->n->hw, 2, speed, DUPLEX_FULL, 0);
	ppe_test_who(w, PPE_TEST_CABLE, mac);
	KUNIT_ASSERT_EQ(w->n->test, ppe_test_fdb(w->n, ppe_test_net_port(w->n, 2), mac, 0,
						 NUD_NOARP), 0);
	ppe_test_settled(w->n);
	ppe_test_lane_forget(w->n);
}

/* Frames that wait for more than 5 ms for the switch tell their senders, as CoDel has it. */
static void ppe_test_lane_late_at(struct kunit *test, bool slow)
{
	static const struct ppe_test_up kind[] = {
		{ PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IP, .tos = 0x28 | INET_ECN_ECT_0 },
		{ PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IPV6, .tos = 0x28 | INET_ECN_ECT_1 },
		{ PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IP, .tos = 0x28 },
		{ PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IPV6, .tos = 0x28 },
		{ PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IP, .tos = INET_ECN_ECT_0, .len = 41 },
		{ PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IP, .tos = INET_ECN_ECT_0, .len = 42 },
	};
	static const char * const name[] = { "wifi_rx_aqm_dropped", "wifi_rx_ecn_marked" };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, false);
	unsigned int i, k, n, us, at, law, tries;
	struct ppe_test_up u;
	u64 was[2];

	ppe_test_beats_start(test);
	if (slow)
		ppe_test_lane_cable(w, SPEED_100);
	/* A queue that is short is left alone. The poll is late when the PC has much to do. */
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(!ppe_test_lane_waits(w, &kind[0], 0, 300, &us)));
	for (i = 0; i < ARRAY_SIZE(kind); i++) {
		u = kind[i];
		if (slow)
			u.to = PPE_TEST_CABLE;
		/* A port sends no frame that is as short. */
		if (slow && u.len)
			continue;
		for (tries = 0; tries < 20; tries++) {
			/*
			 * The law begins again after 16 intervals of 100 ms. The short queue may
			 * have been a long one for a late poll.
			 */
			if (!i || tries)
				msleep(1700);
			for (k = 0; k < 2; k++)
				was[k] = ppe_test_port_stat(w->n, 2, "", name[k]);
			w->m->edma.hold = true;
			ppe_test_stood();
			n = ppe_test_lane_waits(w, &u, 3, 600, &us);
			if (ppe_test_stood() <= PPE_TEST_STOOD)
				break;
		}
		/* The first after 100 ms, and the next ones nearer to each other */
		for (law = 0, at = 100000; at < us; )
			at += 100000 * 1000 / int_sqrt(++law * 1000000);
		KUNIT_EXPECT_GE_MSG(test, n, 3, "kind %u", i);
		if (!i)
			KUNIT_EXPECT_LE_MSG(test, n, law, "in %u us", us);
		k = ppe_test_up_ecn(&kind[i]);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_port_stat(w->n, 2, "", name[k]) - was[k], n,
				    "kind %u", i);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_port_stat(w->n, 2, "", name[!k]), was[!k],
				    "kind %u", i);
	}
	if (slow)
		ppe_test_lane_cable(w, SPEED_1000);
	ppe_test_wifi_stop(w);
}

static void ppe_test_lane_late(struct kunit *test)
{
	ppe_test_lane_late_at(test, false);
}

static void ppe_test_lane_late_slow(struct kunit *test)
{
	ppe_test_lane_late_at(test, true);
}

static struct ppe_txq *ppe_test_lane_ring(struct ppe_test_wifi *w)
{
	return ((struct ppe_port *)netdev_priv(ppe_test_net_port(w->n, 2)))->txq[0];
}

static int ppe_test_lane_asks(struct net_device *dev, const u8 *d, unsigned int len);

/*
 * Frames for a port below 1 Gbit/s leave by a ring of that port, all others by the one of
 * the interfaces. The answer is good for a second.
 */
static void ppe_test_lane_ways(struct kunit *test)
{
	static const int speed[] = { SPEED_1000, SPEED_10, SPEED_1000, SPEED_100 };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, false);
	struct ppe_txq *all = w->n->hw->ppe->edma->txq[PPE_LANE_RING];
	struct ppe_txq *own = ppe_test_lane_ring(w);
	struct ppe_test_up u = { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IP };
	struct sk_buff *skb;
	unsigned int i, k, len;
	u16 was[2];
	int way;

	for (i = 0; i < ARRAY_SIZE(speed); i++) {
		ppe_test_lane_cable(w, speed[i]);
		for (k = 0; k < 2; k++) {
			u.to = k ? PPE_TEST_CABLE : PPE_TEST_THERE;
			way = k && speed[i] < SPEED_1000 ? PPE_WAY_ANY + 2 : PPE_WAY_ANY;
			len = ppe_test_up_put(w, w->in, &u, i + 1);
			was[0] = all->head;
			was[1] = own->head;
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_lane_asks(w->dev[0], w->in, len), way,
					    "%d Mbit/s, to %u", speed[i], k);
			KUNIT_EXPECT_TRUE(test, ppe_test_lane_rx(w->n, w->dev[0], w->in, len));
			KUNIT_EXPECT_EQ(test, (u16)(all->head - was[0]),
					way == PPE_WAY_ANY ? 2 : 0);
			KUNIT_EXPECT_EQ(test, (u16)(own->head - was[1]),
					way == PPE_WAY_ANY ? 0 : 2);
			ppe_test_hw_sync(w->n->hw);
			skb = ppe_test_up_out(w);
			KUNIT_ASSERT_NOT_NULL(test, skb);
			KUNIT_EXPECT_EQ(test, skb->len, len);
			KUNIT_EXPECT_MEMEQ(test, skb->data, w->in, min(skb->len, len));
			kfree_skb(skb);
			KUNIT_EXPECT_NULL(test, ppe_test_up_out(w));
		}
	}

	/* Nobody tells who has asked before that the link is another one. */
	len = ppe_test_up_put(w, w->in, &u, 1);
	KUNIT_EXPECT_EQ(test, ppe_test_lane_asks(w->dev[0], w->in, len), PPE_WAY_ANY + 2);
	ppe_test_link(w->n->hw, 2, SPEED_1000, DUPLEX_FULL, 0);
	ppe_test_settled(w->n);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_lane_asks(w->dev[0], w->in, len) ==
					      PPE_WAY_ANY));
	ppe_test_wifi_stop(w);
}

static struct sk_buff *ppe_test_lane_host(struct ppe_test_wifi *w, u16 id)
{
	const struct ppe_test_up u = { PPE_TEST_BESIDE, PPE_TEST_CABLE, ETH_P_IP };
	struct net_device *port = ppe_test_net_port(w->n, 2);
	unsigned int len = ppe_test_up_put(w, w->want, &u, id);
	struct sk_buff *skb = netdev_alloc_skb(port, len);

	KUNIT_ASSERT_NOT_NULL(w->n->test, skb);
	skb_put_data(skb, w->want, len);
	skb_reset_mac_header(skb);
	skb->protocol = eth_hdr(skb)->h_proto;

	return skb;
}

/* What Wi-Fi sends to a slow port leaves room for the host's own frames in its ring. */
static void ppe_test_lane_room(struct kunit *test)
{
	const struct ppe_test_up u = { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IP };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct net_device *port = ppe_test_net_port(w->n, 2);
	struct ppe_txq *own = ppe_test_lane_ring(w);
	unsigned int i, len, sent, free, own_came;
	struct sk_buff *skb;

	ppe_test_lane_cable(w, SPEED_100);
	ppe_test_hw_sync(w->n->hw);
	w->m->edma.hold = true;
	for (sent = 0; sent < own->ring.size && !ppe_test_rx_dropped(w->dev[0]); sent++) {
		len = ppe_test_up_put(w, w->in, &u, sent + 1);
		KUNIT_ASSERT_TRUE(test, ppe_test_lane_rx(w->n, w->dev[0], w->in, len));
	}
	sent--;
	KUNIT_EXPECT_EQ(test, ppe_test_rx_dropped(w->dev[0]), 1);
	/* Each is two descriptors. An eighth of the ring and one packet of the host fit. */
	free = own->ring.size - 1 - 2 * sent;
	KUNIT_EXPECT_GE(test, free, own->ring.size / 8 + PPE_TX_DESCS);
	KUNIT_EXPECT_LE(test, free, own->ring.size / 8 + PPE_TX_DESCS + 2);
	KUNIT_EXPECT_FALSE(test, netif_tx_queue_stopped(netdev_get_tx_queue(port, 0)));
	KUNIT_EXPECT_EQ(test, dev_queue_xmit(ppe_test_lane_host(w, sent + 1)), NET_XMIT_SUCCESS);
	KUNIT_EXPECT_FALSE(test, netif_tx_queue_stopped(netdev_get_tx_queue(port, 0)));

	ppe_model_edma_run(w->m);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(own->head) == READ_ONCE(own->tail)));
	/* The host's own one takes a shorter way through the model. */
	for (i = 0, own_came = 0; (skb = ppe_test_up_out(w)); ) {
		if (ppe_test_up_id(skb->data) == sent + 1)
			own_came++;
		else
			KUNIT_EXPECT_EQ(test, ppe_test_up_id(skb->data), ++i);
		kfree_skb(skb);
	}
	KUNIT_EXPECT_EQ(test, i, sent);
	KUNIT_EXPECT_EQ(test, own_came, 1);
	ppe_test_lane_cable(w, SPEED_1000);
	ppe_test_wifi_stop(w);
}

/* netpoll takes the host's own frames back up to the first one that it cannot. */
static void ppe_test_lane_netpoll_slow(struct kunit *test)
{
	const struct ppe_test_up u = { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IP };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct ppe_txq *own = ppe_test_lane_ring(w);
	struct sk_buff *skb;
	unsigned long flags;
	unsigned int i, len, n;
	u16 was;

	ppe_test_lane_cable(w, SPEED_100);
	ppe_test_hw_sync(w->n->hw);
	KUNIT_ASSERT_TRUE(test, ppe_test_wait(READ_ONCE(own->head) == READ_ONCE(own->tail)));
	w->m->edma.mute = true;
	was = own->tail;
	KUNIT_EXPECT_EQ(test, dev_queue_xmit(ppe_test_lane_host(w, 1)), NET_XMIT_SUCCESS);
	n = own->head - was;
	KUNIT_ASSERT_GT(test, n, 0);
	len = ppe_test_up_put(w, w->in, &u, 2);
	KUNIT_ASSERT_TRUE(test, ppe_test_lane_rx(w->n, w->dev[0], w->in, len));
	KUNIT_EXPECT_EQ(test, dev_queue_xmit(ppe_test_lane_host(w, 3)), NET_XMIT_SUCCESS);
	for (i = 0; i < 2; i++) {
		local_irq_save(flags);
		KUNIT_EXPECT_EQ(test, own->napi.poll(&own->napi, 0), 0);
		local_irq_restore(flags);
		KUNIT_EXPECT_EQ(test, (u16)(READ_ONCE(own->tail) - was), n);
	}
	ppe_model_edma_run(w->m);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(own->head) == READ_ONCE(own->tail)));
	for (i = 0; (skb = ppe_test_up_out(w)); i++)
		kfree_skb(skb);
	KUNIT_EXPECT_EQ(test, i, 3);
	ppe_test_lane_cable(w, SPEED_1000);
	ppe_test_wifi_stop(w);
}

/*
 * Whom a frame is for or from, by what the switch knows of the address: only another port,
 * or number, takes it, and only an interface's own number may send it.
 */
static void ppe_test_lane_answers(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, false);
	struct ppe *ppe = w->n->hw->ppe, *other;
	const u8 own = ppe_test_lane_number(w->n, w->dev[0]);
	const struct {
		const char *what;
		u8 type, dst;
		bool to, from;
	} row[] = {
		{ "the host", PPE_DST_PORT, PPE_PORT_CPU, false, false },
		{ "a port", PPE_DST_PORT, 2, true, false },
		{ "the interface itself", PPE_DST_PORT, own, false, true },
		{ "another interface", PPE_DST_PORT, ppe_test_lane_number(w->n, w->dev[1]), true,
		  false },
		{ "several ports", PPE_DST_PORTMAP, BIT(2), false, false },
	};
	const struct ppe_test_up u = { PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IP };
	struct ethhdr *eth = (void *)w->in;
	unsigned int i, len;
	u8 addr[ETH_ALEN];

	for (i = 0; i < ARRAY_SIZE(row); i++) {
		struct ppe_fdb e = {
			.valid = 1, .mac = 0x020000007700 + i, .vsi = ppe->lanes[own].vsi,
			.dst_type = row[i].type, .dst = row[i].dst, .age = 3,
		};

		u64_to_ether_addr(e.mac, addr);
		ppe_pack_fdb(w->m->fdb[PPE_FDB_ENTRIES - 1 - i], &e);
		len = ppe_test_up_put(w, w->in, &u, i);
		KUNIT_EXPECT_EQ(test, ppe_test_lane_asks(w->dev[0], w->in, len), PPE_WAY_ANY);
		ether_addr_copy(eth->h_dest, addr);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_lane_asks(w->dev[0], w->in, len),
				    row[i].to ? PPE_WAY_ANY : 0, "to %s", row[i].what);
		len = ppe_test_up_put(w, w->in, &u, i);
		ether_addr_copy(eth->h_source, addr);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_lane_asks(w->dev[0], w->in, len),
				    row[i].from ? PPE_WAY_ANY : 0, "from %s", row[i].what);
	}
	for (i = 0; i < ARRAY_SIZE(row); i++)
		memset(w->m->fdb[PPE_FDB_ENTRIES - 1 - i], 0, sizeof(w->m->fdb[0]));

	/* It has no number at another switch. */
	other = kunit_kzalloc(test, sizeof(*other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other);
	KUNIT_EXPECT_EQ(test, ppe_lane_find(ppe, w->dev[0]), own);
	KUNIT_EXPECT_EQ(test, ppe_lane_find(other, w->dev[0]), 0);
	ppe_test_wifi_stop(w);
}

/*
 * What may go straight to an interface: a tag is only for a bridge that filters, which
 * takes it away.
 */
static void ppe_test_lane_direct(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, true);
	struct net_device *dev = w->dev[0], *bond;
	struct ppe_test_net *n = w->n;
	struct ppe *ppe = n->hw->ppe;
	unsigned int i, tag, src, number;
	static const char * const what[] = {
		"in a bridge that filters", "in one that does not", "alone", "in a bond",
	};

	for (i = 0; i < ARRAY_SIZE(what); i++) {
		if (i == 1)
			ppe_test_filter(n, w->br, false);
		if (i == 2)
			ppe_test_join(n, dev, NULL);
		if (i == 3) {
			bond = ppe_test_bond(n, PPE_TEST_LANE_MORE, BOND_MODE_ACTIVEBACKUP, 0);
			KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, dev, bond), 0);
		}
		ppe_test_settled(n);
		number = ppe_test_lane_number(n, dev);
		KUNIT_ASSERT_NE_MSG(test, number, 0, "%s", what[i]);
		for (tag = 0; tag < 3; tag++)
			for (src = 0; src < 3; src += 2) {
				/* VLAN 1 is untagged at the interface, and 10 is not there. */
				const u16 vid = tag == 1 ? 1 : 10;
				const __le32 ph[8] = {
					[1] = cpu_to_le32(FIELD_PREP(EDMA_PH_PORT, src)),
					[2] = cpu_to_le32(tag ? EDMA_PH_CTAG : 0),
					[3] = cpu_to_le32(tag ? vid : 0),
				};
				bool takes;

				rcu_read_lock();
				takes = ppe_lane_takes(ppe, number, ph, 100, i < 2);
				rcu_read_unlock();
				KUNIT_EXPECT_EQ_MSG(test, takes, !tag || (!i && tag == 1),
						    "%s, tag %u, from %u", what[i], tag, src);
			}
	}
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, dev, NULL), 0);
	ppe_test_link_del(n, PPE_TEST_LANE_MORE);
	ppe_test_wifi_stop(w);
}

/* A bridge that filters, and has no VLAN for the frames of an interface */
static void ppe_test_lane_pvid(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, true);
	const struct ppe_test_up u = { PPE_TEST_HERE, PPE_TEST_THERE, ETH_P_IP };
	struct ppe *ppe = w->n->hw->ppe;
	unsigned int number = ppe_test_lane_number(w->n, w->dev[0]), i, len;

	for (i = 0; i < 3; i++) {
		if (i)
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(w->n, w->dev[0], 1,
							    i == 1 ? 0 : BRIDGE_VLAN_INFO_PVID |
								     BRIDGE_VLAN_INFO_UNTAGGED), 0);
		ppe_test_station_add(w, 0, 0);
		ppe_test_settled(w->n);
		len = ppe_test_up_put(w, w->in, &u, i);
		KUNIT_EXPECT_EQ(test, READ_ONCE(ppe->lanes[number].vsi) == PPE_VSI_ALONE, i == 1);
		KUNIT_EXPECT_EQ(test, READ_ONCE(ppe->lanes[number].vid), i == 1 ? 0 : 1);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_lane_asks(w->dev[0], w->in, len),
				    i == 1 ? 0 : PPE_WAY_ANY, "%u", i);
	}
	ppe_test_wifi_stop(w);
}

static void ppe_test_lane_may_not(struct ppe_test_flows *t, struct net_device *dev,
				  const struct ppe_test_way *w, const char *what);

/* By which domain the frames of an interface enter */
enum ppe_test_enters {
	PPE_TEST_ENTERS_NOT,
	PPE_TEST_ENTERS_OWN,		/* one that nobody else has */
	PPE_TEST_ENTERS_VLAN,		/* the one that the switch bridges in */
};

static void ppe_test_lane_enters(struct ppe_test_wifi *w, unsigned int i,
				 enum ppe_test_enters by, const char *what)
{
	unsigned int number = ppe_test_lane_number(w->n, w->dev[i]), k;
	struct ppe *ppe = w->n->hw->ppe;
	struct kunit *test = w->n->test;
	struct ppe_l3_port l3, other;
	struct ppe_fdb e = {};
	bool known;

	KUNIT_ASSERT_NE_MSG(test, number, 0, "%s", what);
	known = ppe_test_station_entry(w, i, &e);
	ppe_unpack_l3_port(ppe_model_entry(w->m, PPE_TBL_L3_PORT, number), &l3);
	KUNIT_EXPECT_EQ_MSG(test, l3.vsi == PPE_VSI_ALONE, by == PPE_TEST_ENTERS_NOT, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, known, by == PPE_TEST_ENTERS_VLAN, "%s", what);
	if (by == PPE_TEST_ENTERS_VLAN) {
		KUNIT_EXPECT_EQ_MSG(test, e.dst, number, "%s", what);
		KUNIT_EXPECT_EQ_MSG(test, e.vsi, l3.vsi, "%s", what);
	}
	for (k = 0; by == PPE_TEST_ENTERS_OWN && k < ppe->tbl[PPE_TBL_L3_PORT].count; k++) {
		ppe_unpack_l3_port(ppe_model_entry(w->m, PPE_TBL_L3_PORT, k), &other);
		KUNIT_EXPECT_TRUE_MSG(test, k == number || other.vsi != l3.vsi,
				      "%s: number %u is in its domain", what, k);
	}
}

/*
 * A guest network: a VLAN of the bridge that has interfaces of other devices and no port. The
 * switch bridges nothing there, and its flows enter by a domain of each interface. They go
 * when that changes.
 */
static void ppe_test_lane_guest(struct kunit *test)
{
	enum { OWN = BRIDGE_VLAN_INFO_PVID | BRIDGE_VLAN_INFO_UNTAGGED };
	static const struct {
		const char *what;
		int port;		/* flags of VLAN 55 at a port, -1 for none */
		int flags;		/* and at the interfaces */
		bool open;		/* the bridge does not filter */
		bool used_up;
		enum ppe_test_enters by;
	} row[] = {
		{ "a VLAN without ports", -1, OWN, .by = PPE_TEST_ENTERS_OWN },
		{ "a port joins", 0, OWN, .by = PPE_TEST_ENTERS_VLAN },
		{ "the port leaves", -1, OWN, .by = PPE_TEST_ENTERS_OWN },
		{ "no VLAN without a tag", -1, BRIDGE_VLAN_INFO_UNTAGGED },
		{ "no domain is left", -1, OWN, .used_up = true },
		{ "one is left", -1, OWN, .by = PPE_TEST_ENTERS_OWN },
		{ "no filtering", -1, OWN, .open = true, .by = PPE_TEST_ENTERS_VLAN },
		{ "filtering again", -1, OWN, .by = PPE_TEST_ENTERS_OWN },
	};
	const struct ppe_test_attr vid55 = PPE_TEST_U16(IFLA_VLAN_ID, 55);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 16);
	struct ppe_test_wifi *w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	struct ppe_test_net *n = t->n;
	struct ppe *ppe = n->hw->ppe;
	struct net_device *port = ppe_test_net_port(n, 2);
	struct ppe_test_side a, b;
	unsigned int r, i, k, first;
	int vsi[32], taken = 0;
	struct ppe_test_conn *x;
	char what[48];
	u64 back;

	KUNIT_ASSERT_NOT_NULL(test, w);
	w->n = n;
	w->m = n->hw->m;
	w->br = ppe_test_bridge(n, PPE_TEST_LANE_BR, true, false);
	ppe_test_join(n, port, w->br);
	for (i = 0; i < 2; i++) {
		w->dev[i] = ppe_test_lane_add(n, PPE_TEST_FOREIGN + i);
		ppe_test_flow_device(t, w->dev[i], false);
		ppe_test_join(n, w->dev[i], w->br);
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, w->dev[i], 1, -1), 0);
	}
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, w->br, 55, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_LANE_VLAN, "vlan", &vid55, 1, w->br),
			0);
	b = ppe_test_port_side(t, 5, 2, 0, 0);

	for (r = 0; r < ARRAY_SIZE(row); r++) {
		if (row[r].used_up)
			while ((vsi[taken] = ppe_res_get(ppe, PPE_RES_VSI, 1, 1, "test")) >= 0)
				taken++;
		else
			while (taken)
				ppe_res_put(ppe, PPE_RES_VSI, vsi[--taken], 1);
		n->taken[PPE_RES_VSI] = taken;
		if (r && row[r - 1].used_up)
			/* Any change will do for it to be seen. */
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, port, 99, 0), 0);
		if (r && row[r].port != row[r - 1].port)
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, port, 55, row[r].port), 0);
		if (r && row[r].open != row[r - 1].open)
			ppe_test_filter(n, w->br, !row[r].open);
		for (i = 0; i < 2; i++) {
			if (!r || row[r].flags != row[r - 1].flags)
				KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, w->dev[i], 55,
								    row[r].flags), 0);
			ppe_test_station_add(w, i, 0);
		}
		ppe_test_settled(n);

		/* Those of the domain that is gone */
		for (k = 0; k < t->num; k++)
			memset(t->conn[k].in, 0, sizeof(t->conn[k].in));
		ppe_test_flow_held(t, row[r].what);
		t->num = 0;

		for (i = 0; i < 2; i++) {
			snprintf(what, sizeof(what), "%s, interface %u", row[r].what, i);
			ppe_test_lane_enters(w, i, row[r].by, what);
			a = ppe_test_lane_side(w->dev[i], 0, 0);
			ether_addr_copy(a.router, w->br->dev_addr);
			ppe_test_station(a.peer, i);
			a.net = 1 + 2 * i;
			first = t->num;
			for (k = 0; k < 4; k++) {
				x = &t->conn[t->num++];
				ppe_test_connect(x, &a, &b, k & 1,
						 k & 2 ? IPPROTO_TCP : IPPROTO_UDP,
						 k & 1 ? PPE_TEST_ROUTE : PPE_TEST_SNAT, t->num);
				ppe_test_flow_fill(x);
				KUNIT_EXPECT_EQ_MSG(test, !ppe_test_flow_add(t, x, 0),
						    row[r].by != PPE_TEST_ENTERS_NOT, "%s", what);
				KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, x, 1), 0, "%s",
						    what);
				if (!x->in[0])
					ppe_test_lane_may_not(t, w->dev[i], &x->way[0], what);
			}
			ppe_test_flow_held(t, what);
			ppe_test_lane_flows(t, w->dev[i], first, true, what);
			ppe_test_lane_counts(t, first, true, what);
		}
		/* Each has its own domain, and a flow of the other one is not for it. */
		back = ppe_test_port_stat(n, 5, "", "wifi_rx_returned");
		for (k = 0; row[r].by == PPE_TEST_ENTERS_OWN && k < t->num; k++) {
			struct ppe_test_way way = t->conn[k].way[0];

			way.from = w->dev[way.from == w->dev[0]];
			ppe_test_flow_send(t, &way, &ppe_test_odds[0], false, true, row[r].what);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_port_stat(n, 5, "", "wifi_rx_returned"),
					    back + k + 1, "%s", row[r].what);
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_flow_ended(t, &t->conn[k], 0), "%s",
					      row[r].what);
			ppe_test_flow_held(t, row[r].what);
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[k], 0), 0);
		}
		/* A flow to an interface needs no domain of it, and stays where there is none. */
		if (row[r].by == PPE_TEST_ENTERS_NOT)
			ppe_test_flows_empty(t);
	}
	ppe_test_flows_empty(t);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, port, 99, -1), 0);
	for (i = 0; i < 2; i++) {
		struct ppe_test_lane *l = netdev_priv(w->dev[i]);

		KUNIT_EXPECT_EQ(test, l->wrong, 0);
	}
	ppe_test_link_del(n, PPE_TEST_LANE_VLAN);
	ppe_test_link_del(n, PPE_TEST_LANE_BR);
	ppe_test_flow_nodevice(t);
	ppe_test_flow_nodevice(t);
	for (i = 0; i < 2; i++)
		ppe_test_link_del(n, PPE_TEST_FOREIGN + i);
	KUNIT_EXPECT_EQ_MSG(test, w->m->edma.bad, 0, "%s", w->m->edma.why);
	ppe_test_flows_stop(t);
}

/* All numbers are taken when the driver looks for interfaces: they do without it. */
static void ppe_test_lane_none(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, BIT(2) | BIT(3));
	struct net_device *dev = ppe_test_lane_add(n, PPE_TEST_FOREIGN);
	struct net_device *port = ppe_test_net_port(n, 2);
	struct ppe *ppe = n->hw->ppe;
	const unsigned int number = ppe_test_lane_number(n, dev);
	int got[PPE_VPORTS];
	unsigned int i, k;

	KUNIT_ASSERT_NE(test, number, 0);
	for (k = 0; k < 2; k++) {
		ppe_lane_exit(ppe);
		KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_VPORT), 0);
		KUNIT_EXPECT_EQ(test, ppe_lane_find(ppe, dev), 0);
		for (i = 0; !k && i < PPE_VPORTS; i++) {
			got[i] = ppe_res_get(ppe, PPE_RES_VPORT, 1, 1, "test");
			if (got[i] < 0)
				break;
		}
		KUNIT_ASSERT_EQ(test, ppe_lane_init(ppe), 0);
		KUNIT_EXPECT_EQ(test, ppe_lane_find(ppe, dev), k ? number : 0);
		rtnl_lock();
		KUNIT_EXPECT_EQ(test, !!ppe_lane_out(ppe, port), k);
		if (k)
			ppe_lane_out_put(ppe, port);
		rtnl_unlock();
		while (!k && i--)
			ppe_res_put(ppe, PPE_RES_VPORT, got[i], 1);
	}
	ppe_test_net_stop(n);
}

/*
 * A slow port is closed, or the engine starts again, with frames of an interface in the
 * ring. Each is given back once. The ring of a closed port gets no more of them.
 */
static void ppe_test_lane_closed(struct kunit *test)
{
	static const char * const what[] = { "at work", "stands still", "starts again" };
	const struct ppe_test_up u = { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IP };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct net_device *port = ppe_test_net_port(w->n, 2);
	struct ppe *ppe = w->n->hw->ppe;
	struct ppe_txq *all = ppe->edma->txq[PPE_LANE_RING], *own = ppe_test_lane_ring(w);
	struct page *page[8];
	unsigned int i, k, len;
	struct sk_buff *skb;
	u16 was[2];

	for (k = 0; k < ARRAY_SIZE(what); k++) {
		ppe_test_lane_cable(w, SPEED_100);
		ppe_test_hw_sync(w->n->hw);
		was[1] = own->head;
		w->m->edma.hold = k;
		for (i = 0; i < ARRAY_SIZE(page); i++) {
			len = ppe_test_up_put(w, w->in, &u, i + 1);
			ppe_test_lane_rx_by(w->n, w->dev[0], w->in, len, PPE_WAY_ANY + 2, &page[i]);
		}
		/* The stack can have sent something of its own by that port. */
		i = (u16)(own->head - was[1]);
		KUNIT_EXPECT_GE_MSG(test, i, 2 * ARRAY_SIZE(page), "%s", what[k]);
		KUNIT_EXPECT_LT_MSG(test, i, 3 * ARRAY_SIZE(page), "%s", what[k]);
		if (k < 2) {
			rtnl_lock();
			dev_close(port);
			rtnl_unlock();
			was[0] = all->head;
			was[1] = own->head;
			ppe_test_lane_rx_by(w->n, w->dev[0], w->in, len, PPE_WAY_ANY + 2, NULL);
			KUNIT_EXPECT_EQ_MSG(test, (u16)(all->head - was[0]), 2, "%s", what[k]);
			KUNIT_EXPECT_EQ_MSG(test, own->head, was[1], "%s", what[k]);
			ppe_model_edma_run(w->m);
		} else {
			KUNIT_EXPECT_EQ(test, ppe_edma_restart(ppe, ppe->edma->rx_size,
							       ppe->edma->tx_size), 0);
			/* The stack may have sent something meanwhile. */
			ppe_model_edma_run(w->m);
		}
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(READ_ONCE(own->head) ==
							  READ_ONCE(own->tail)), "%s", what[k]);
		for (i = 0; i < ARRAY_SIZE(page); i++) {
			KUNIT_EXPECT_EQ_MSG(test, page_count(page[i]), 1, "%s: frame %u", what[k],
					    i);
			put_page(page[i]);
		}
		if (k < 2) {
			rtnl_lock();
			KUNIT_EXPECT_EQ(test, dev_open(port, NULL), 0);
			rtnl_unlock();
		}
		ppe_test_hw_sync(w->n->hw);
		while ((skb = ppe_test_up_out(w)))
			kfree_skb(skb);
	}
	ppe_test_lane_cable(w, SPEED_1000);
	ppe_test_wifi_stop(w);
}

/*
 * A radio delivers up to 256 frames at once, and the queue of a port has room for 66 or 36 long
 * ones. The ring waits for the port, and no frame is lost.
 */
static void ppe_test_lane_burst(struct kunit *test)
{
	const struct ppe_test_up u = { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IP, .len = 1514 };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	unsigned int len, i, n, waits;
	struct sk_buff *skb;
	u32 drops;

	ppe_test_lane_cable(w, SPEED_1000);
	/* Without its flow control the ring is as any other source: the queue drops. */
	for (waits = 2; waits--; ) {
		*ppe_model_entry(w->m, PPE_TBL_BM_FC_MODE, PPE_LANE_GROUP) &= waits;
		scoped_guard(spinlock_irqsave, &w->m->lock)
			w->m->slow = BIT(2);
		for (i = 0; i < 256; i++) {
			len = ppe_test_up_put(w, w->in, &u, i + 1);
			KUNIT_ASSERT_TRUE(test, ppe_test_lane_rx(w->n, w->dev[0], w->in, len));
		}
		ppe_test_settled(w->n);
		KUNIT_EXPECT_NULL(test, ppe_test_up_out(w));
		KUNIT_ASSERT_GT(test, w->m->queue, 0);
		drops = *ppe_model_entry(w->m, PPE_TBL_UNI_DROP_CNT, w->m->queue * 6);
		*ppe_model_entry(w->m, PPE_TBL_UNI_DROP_CNT, w->m->queue * 6) = 0;
		scoped_guard(spinlock_irqsave, &w->m->lock)
			w->m->slow = 0;
		ppe_model_queues_run(w->m);
		for (n = 0; (skb = ppe_test_up_out(w)); n++) {
			KUNIT_EXPECT_EQ(test, ppe_test_up_id(skb->data), n + 1);
			kfree_skb(skb);
		}
		if (waits)
			KUNIT_EXPECT_EQ(test, n, 256);
		else
			KUNIT_EXPECT_EQ(test, n, w->n->hw->ppe->soc->queue_ceiling /
						 DIV_ROUND_UP(len, 256));
		KUNIT_EXPECT_EQ(test, n + drops, 256);
	}
	ppe_reg_set(w->n->hw->ppe, PPE_TBL_BM_FC_MODE, PPE_LANE_GROUP, 1);
	ppe_test_wifi_stop(w);
}

/*
 * An answer about an address is good for a second. If the receiver goes in that time the
 * switch sends the frame to all ports, and the copy for the host is one too many.
 */
static void ppe_test_lane_flooded(struct kunit *test)
{
	const struct ppe_test_up u = { PPE_TEST_HERE, PPE_TEST_CABLE, ETH_P_IP };
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, false);
	struct net_device *port = ppe_test_net_port(w->n, 2);
	struct ppe_model_rx info = { .cpu_code = 4, .hash_type = 7, .hash = 4095 };
	struct ppe_rxq *q = &w->n->hw->ppe->edma->rxq[0];
	unsigned int len, came[2], i, tries = 0;
	u32 no_flow = READ_ONCE(q->no_flow);
	unsigned long second;
	struct sk_buff *skb;
	u8 mac[ETH_ALEN];
	bool taken;
	u64 was;

	len = ppe_test_up_put(w, w->in, &u, 1);
	ppe_test_who(w, PPE_TEST_CABLE, mac);
	do {
		KUNIT_ASSERT_EQ(test, ppe_test_fdb(w->n, port, mac, 0, NUD_NOARP), 0);
		ppe_test_settled(w->n);
		second = jiffies / HZ;
		KUNIT_ASSERT_TRUE(test, ppe_test_wait(jiffies / HZ != second));
		second = jiffies / HZ;
		KUNIT_EXPECT_TRUE(test, ppe_test_lane_rx(w->n, w->dev[0], w->in, len));
		KUNIT_ASSERT_EQ(test, ppe_test_fdb(w->n, port, mac, 0, -1), 0);
		ppe_test_settled(w->n);
		while ((skb = ppe_test_up_out(w)))
			kfree_skb(skb);
		was = ppe_test_port_stat(w->n, 3, "", "wifi_rx_flooded");
		taken = ppe_test_lane_rx(w->n, w->dev[0], w->in, len);
	} while (jiffies / HZ != second && ++tries < 5);
	KUNIT_EXPECT_TRUE(test, taken);
	for (i = 0; i < 2; i++) {
		ppe_test_hw_sync(w->n->hw);
		memset(came, 0, sizeof(came));
		while ((skb = ppe_test_up_out(w))) {
			if (PPE_MODEL_CB(skb)->port == 2 || PPE_MODEL_CB(skb)->port == 3)
				came[PPE_MODEL_CB(skb)->port - 2]++;
			kfree_skb(skb);
		}
		KUNIT_EXPECT_EQ_MSG(test, came[0], 1, "%s", i ? "the bridge" : "the switch");
		KUNIT_EXPECT_EQ_MSG(test, came[1], 1, "%s", i ? "the bridge" : "the switch");
		KUNIT_EXPECT_EQ(test, ppe_test_port_stat(w->n, 3, "", "wifi_rx_flooded"), was + 1);
		if (i)
			break;
		/* Then it is asked again, and the bridge does it. */
		KUNIT_ASSERT_TRUE(test, ppe_test_wait(jiffies / HZ != second));
		KUNIT_EXPECT_FALSE(test, ppe_test_lane_rx(w->n, w->dev[0], w->in, len));
	}

	/* An exception of a flow that has gone in the meantime. It is known who sent it. */
	info.port = ppe_test_lane_number(w->n, w->dev[0]);
	was = ppe_test_port_stat(w->n, 3, "", "wifi_rx_returned");
	KUNIT_ASSERT_TRUE(test, ppe_test_wait(ppe_model_edma_rx(w->m, PPE_HOST_RXDESC(0), w->in,
								len, &info)));
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_port_stat(w->n, 3, "", "wifi_rx_returned") ==
					      was + 1));
	KUNIT_EXPECT_EQ(test, READ_ONCE(q->no_flow), no_flow);
	while ((skb = ppe_test_up_out(w)))
		kfree_skb(skb);
	ppe_test_wifi_stop(w);
}

static bool ppe_test_known(struct ppe_test_wifi *w, unsigned int i)
{
	u8 mac[ETH_ALEN];
	bool known;

	ppe_test_station(mac, i);
	rtnl_lock();
	known = br_fdb_find_port(w->br, mac, 0) == w->dev[i];
	rtnl_unlock();

	return known;
}

/*
 * The bridge does not see what the switch gets, and does not forget who sends that. When
 * nothing comes any more the address goes, but not one that the user has entered.
 */
static void ppe_test_lane_silent(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 2, false);
	struct delayed_work *work = &w->n->hw->ppe->l2->silent;
	struct ppe_test_up u = { .to = PPE_TEST_CABLE, .proto = ETH_P_IP };
	unsigned long start;
	unsigned int i, len;
	u8 mac[ETH_ALEN];

	/* The unit is a hundredth of a second. */
	KUNIT_ASSERT_EQ(test, ppe_test_br_set(w->n, w->br, (struct ppe_test_attr)
					      PPE_TEST_U32(IFLA_BR_AGEING_TIME, 300)), 0);
	ppe_test_who(w, PPE_TEST_CABLE, mac);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(w->n, ppe_test_net_port(w->n, 2), mac, 0, NUD_NOARP),
			0);
	/* The first station is learned, and the user has entered the second one. */
	ppe_test_station(mac, 0);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(w->n, w->dev[0], mac, 0, -1), 0);
	ppe_test_settled(w->n);
	KUNIT_EXPECT_FALSE(test, ppe_test_known(w, 0));
	len = ppe_test_up_put(w, w->in, &u, 1);
	ppe_test_lane_forget(w->n);
	KUNIT_EXPECT_FALSE(test, ppe_test_lane_rx(w->n, w->dev[0], w->in, len));
	KUNIT_EXPECT_TRUE(test, ppe_test_known(w, 0));
	KUNIT_EXPECT_GT(test, ppe_test_station_at(w, 0), PPE_PORTS);

	ppe_test_lane_forget(w->n);
	for (start = jiffies; time_before(jiffies, start + 6 * HZ); ) {
		for (i = 0; i < 2; i++) {
			u.from = i;
			ppe_test_up_put(w, w->in, &u, 1);
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_lane_rx(w->n, w->dev[i], w->in, len),
					      "station %u after %u ms", i,
					      jiffies_to_msecs(jiffies - start));
		}
		/* It is not waited for in the test. */
		flush_delayed_work(work);
		msleep(200);
	}
	for (i = 0; i < 2; i++)
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_known(w, i), "station %u", i);

	/* The driver has asked for them up to a second before they sent the last frame. */
	msleep(1000);
	flush_delayed_work(work);
	for (i = 0; i < 2; i++)
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_known(w, i), "station %u, a second", i);
	msleep(2500);
	flush_delayed_work(work);
	KUNIT_EXPECT_FALSE(test, ppe_test_known(w, 0));
	KUNIT_EXPECT_EQ(test, ppe_test_station_at(w, 0), -1);
	KUNIT_EXPECT_TRUE(test, ppe_test_known(w, 1));
	KUNIT_EXPECT_GT(test, ppe_test_station_at(w, 1), PPE_PORTS);
	ppe_test_hw_sync(w->n->hw);
	ppe_test_wifi_stop(w);
}

/*
 * The same address can be behind an interface in two VLANs. Only the entry of the one that it
 * sends in is kept.
 */
static void ppe_test_lane_twice(struct kunit *test)
{
	struct ppe_test_wifi *w = ppe_test_wifi_start(test, 1, true);
	struct ppe_test_up u = { .to = PPE_TEST_CABLE, .proto = ETH_P_8021Q };
	struct ppe_test_net *n = w->n;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_addr *a, *found[2] = {};
	struct ppe_bridge *b;
	unsigned int i, k, len, num = 0;
	bool used[2];
	u8 mac[ETH_ALEN];

	ppe_test_station(mac, 0);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, w->dev[0], mac, 0, -1), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, w->dev[0], 10, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, 2), 10, 0), 0);
	ppe_test_settled(n);
	for (i = 0; i < 2; i++) {
		len = ppe_test_up_put(w, w->in, &u, i + 1);
		if (i)
			put_unaligned_be16(10, w->in + ETH_HLEN);
		else
			put_unaligned_be16(PPE_TEST_ETYPE, w->in + 2 * ETH_ALEN);
		ppe_test_lane_forget(n);
		KUNIT_EXPECT_FALSE(test, ppe_test_lane_rx(n, w->dev[0], w->in, len));
	}
	ppe_test_settled(n);

	scoped_guard(spinlock_bh, &ppe->l2->lock)
		list_for_each_entry(b, &ppe->l2->bridges, list)
			list_for_each_entry(a, &b->addrs, list)
				if (ether_addr_equal(a->mac, mac) && num < 2)
					found[num++] = a;
	KUNIT_ASSERT_EQ(test, num, 2);
	KUNIT_ASSERT_NE(test, found[0]->hw.vsi, found[1]->hw.vsi);
	/* The last one first, so that the other one is looked at before it. */
	for (i = 2; i--; ) {
		ppe_l2_addr_seen(ppe, mac, found[i]->hw.vsi);
		scoped_guard(spinlock_bh, &ppe->l2->lock)
			for (k = 0; k < 2; k++)
				used[k] = found[k]->sent || found[k]->ours;
		KUNIT_EXPECT_TRUE(test, used[1]);
		KUNIT_EXPECT_EQ(test, used[0], !i);
	}
	flush_delayed_work(&ppe->l2->silent);
	ppe_test_wifi_stop(w);
}

static int ppe_test_lane_asks(struct net_device *dev, const u8 *d, unsigned int len)
{
	struct ppe_lane *lane;
	int way;

	local_bh_disable();
	rcu_read_lock();
	lane = qcom_ppe_rx_find(dev);
	way = lane ? qcom_ppe_rx_takes(lane, d, len) : 0;
	rcu_read_unlock();
	local_bh_enable();

	return way;
}

static void ppe_test_lane_may_not(struct ppe_test_flows *t, struct net_device *dev,
				  const struct ppe_test_way *w, const char *what)
{
	unsigned int len = ppe_test_packet(t->frame, w, &ppe_test_odds[0], false, 1);

	KUNIT_EXPECT_FALSE_MSG(t->n->test, ppe_test_lane_asks(dev, t->frame, len), "%s, IPv%u",
			       what, w->v6 ? 6 : 4);
}

/*
 * What the router gets goes to the switch only if there may be a flow for it. A few come
 * back, which the stack gets as they were.
 */
static void ppe_test_lane_may(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 8);
	struct net_device *dev = ppe_test_lane_add(t->n, PPE_TEST_FOREIGN);
	struct ppe_model_rx info = { .cpu_code = 4, .hash_type = EDMA_RXPH_HASH_FLOW };
	const unsigned int l3 = ETH_HLEN;
	struct ppe_test_side a, b;
	unsigned int i, len, l4;
	struct ppe_test_conn *c;
	struct ppe_test_way w;
	u8 *d = t->frame;
	u64 was;

	ppe_test_flow_device(t, dev, false);
	ppe_test_settled(t->n);
	a = ppe_test_lane_side(dev, 0, 0);
	b = ppe_test_port_side(t, 5, 2, 0, 0);
	ppe_test_flow_new(t, &a, &b, false, IPPROTO_UDP, PPE_TEST_SNAT);
	ppe_test_flow_new(t, &a, &b, false, IPPROTO_TCP, PPE_TEST_ROUTE);
	ppe_test_flow_new(t, &a, &b, true, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_flow_new(t, &a, &b, true, IPPROTO_TCP, PPE_TEST_ROUTE);
	for (i = 0; i < t->num; i++) {
		w = t->conn[i].way[0];
		len = ppe_test_packet(d, &w, &ppe_test_odds[0], false, 1);
		l4 = l3 + (w.v6 ? 40 : 20);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_lane_asks(dev, d, len), "flow %u", i);
		/* The ports are the last thing to be looked at. */
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_lane_asks(dev, d, l4 + 4), "flow %u", i);
		KUNIT_EXPECT_FALSE_MSG(test, ppe_test_lane_asks(dev, d, l4 + 3), "flow %u", i);
		if (!w.v6) {
			d[l3 + 6] = 0x40;
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_lane_asks(dev, d, len),
					      "flow %u, not to be cut", i);
			d[l3 + 6] = 0x20;
			KUNIT_EXPECT_FALSE_MSG(test, ppe_test_lane_asks(dev, d, len),
					       "flow %u, first fragment", i);
			d[l3 + 6] = 0;
			d[l3 + 7] = 1;
			KUNIT_EXPECT_FALSE_MSG(test, ppe_test_lane_asks(dev, d, len),
					       "flow %u, last fragment", i);
			d[l3 + 7] = 0;
			d[l3] = 0x46;
			KUNIT_EXPECT_FALSE_MSG(test, ppe_test_lane_asks(dev, d, len),
					       "flow %u, with options", i);
		}
		w.was.sport++;
		ppe_test_lane_may_not(t, dev, &w, "another source port");
		w.was.sport--;
		w.was.dport++;
		ppe_test_lane_may_not(t, dev, &w, "another port");
		w.was.dport--;
		w.was.src.all[w.v6 ? 3 : 0] ^= htonl(1);
		ppe_test_lane_may_not(t, dev, &w, "another sender");
		w.was.src.all[w.v6 ? 3 : 0] ^= htonl(1);
		w.was.dst.all[w.v6 ? 3 : 0] ^= htonl(1);
		ppe_test_lane_may_not(t, dev, &w, "another receiver");
		w.was.dst.all[w.v6 ? 3 : 0] ^= htonl(1);
		w.proto = w.proto == IPPROTO_UDP ? IPPROTO_TCP : IPPROTO_UDP;
		ppe_test_lane_may_not(t, dev, &w, "another protocol");
		w = t->conn[i].way[0];
		w.in.to[5] ^= 1;
		ppe_test_lane_may_not(t, dev, &w, "not the router");
		/* It is about what comes from the interface. */
		w = t->conn[i].way[1];
		w.in = t->conn[i].way[0].in;
		ppe_test_lane_may_not(t, dev, &w, "the way back");
	}
	/* By which ring they leave is up to the uplink. */
	for (i = 0; i < t->num; i++) {
		len = ppe_test_packet(d, &t->conn[i].way[0], &ppe_test_odds[0], false, 1);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_lane_asks(dev, d, len), PPE_WAY_ANY,
				    "flow %u", i);
	}
	ppe_test_link(t->n->hw, 5, SPEED_100, DUPLEX_FULL, 0);
	ppe_test_settled(t->n);
	for (i = 0; i < t->num; i++) {
		len = ppe_test_packet(d, &t->conn[i].way[0], &ppe_test_odds[0], false, 1);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_lane_asks(dev, d, len), PPE_WAY_ANY + 5,
				    "flow %u", i);
	}
	ppe_test_link(t->n->hw, 5, SPEED_2500, DUPLEX_FULL, 0);
	ppe_test_settled(t->n);

	/* Another connection that has the same place in the table */
	w = t->conn[0].way[0];
	for (i = 0; i < 1000000; i++) {
		w.was.sport = i;
		w.was.dport = t->conn[0].way[0].was.dport + 1 + (i >> 16);
		len = ppe_test_packet(d, &w, &ppe_test_odds[0], false, 1);
		if (ppe_test_lane_asks(dev, d, len))
			break;
	}
	KUNIT_ASSERT_LT(test, i, 1000000);
	was = ppe_test_port_stat(t->n, 5, "", "wifi_rx_returned");
	ppe_test_flow_send(t, &w, &ppe_test_odds[0], false, true, "in vain");
	KUNIT_EXPECT_EQ(test, ppe_test_port_stat(t->n, 5, "", "wifi_rx_returned"), was + 1);

	/* A client at a port has that connection. Its flow is not for what the interface sends. */
	c = &t->conn[t->num];
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	ppe_test_connect(c, &a, &b, false, w.proto, PPE_TEST_ROUTE, 1);
	KUNIT_EXPECT_MEMEQ(test, &c->way[0].was.src, &w.was.src, sizeof(w.was.src));
	KUNIT_EXPECT_MEMEQ(test, &c->way[0].was.dst, &w.was.dst, sizeof(w.was.dst));
	c->way[0].was.sport = w.was.sport;
	c->way[0].was.dport = w.was.dport;
	c->way[0].is = c->way[0].was;
	c->way[1].was.sport = w.was.dport;
	c->way[1].was.dport = w.was.sport;
	c->way[1].is = c->way[1].was;
	ppe_test_flow_fill(c);
	t->num++;
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 1), 0);
	w.in = c->way[0].in;
	ether_addr_copy(w.in.to, dev->dev_addr);
	ppe_test_flow_send(t, &c->way[0], &ppe_test_odds[0], false, false, "at a port");
	ppe_test_flow_send(t, &w, &ppe_test_odds[0], false, true, "with a flow of a port");
	KUNIT_EXPECT_EQ(test, ppe_test_port_stat(t->n, 5, "", "wifi_rx_returned"), was + 2);
	KUNIT_EXPECT_TRUE(test, ppe_test_flow_ended(t, c, 0));
	ppe_test_flow_send(t, &c->way[1], &ppe_test_odds[0], false, false, "to a port");
	KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, c, 1), 0);
	t->num--;

	/* The other way round: the client has gone to a port. */
	for (i = 0; i < t->num; i++) {
		w = t->conn[i].way[0];
		w.port = 2;
		ppe_test_flow_stray(t, &w, &ppe_test_odds[0], &t->conn[i], 0, 0, "from a port");
		ppe_test_flow_send(t, &w, &ppe_test_odds[0], false, true, "from a port");
		KUNIT_ASSERT_EQ(test, ppe_test_flow_add(t, &t->conn[i], 0), 0);
	}

	for (i = 0; i < t->num; i++) {
		KUNIT_ASSERT_EQ(test, ppe_test_flow_del(t, &t->conn[i], 0), 0);
		ppe_test_lane_may_not(t, dev, &t->conn[i].way[0], "a flow that is gone");
		KUNIT_ASSERT_EQ(test, ppe_test_flow_add(t, &t->conn[i], 0), 0);
		len = ppe_test_packet(d, &t->conn[i].way[0], &ppe_test_odds[0], false, 1);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_lane_asks(dev, d, len), "flow %u again", i);
	}
	KUNIT_EXPECT_EQ_MSG(test, t->n->hw->m->edma.bad, 0, "%s", t->n->hw->m->edma.why);

	/* Exceptions of a flow that is gone by then, and of an entry that cannot be */
	w = t->conn[0].way[0];
	ppe_test_flows_empty(t);
	info.port = ppe_test_lane_number(t->n, dev);
	was = ppe_test_port_stat(t->n, 5, "", "wifi_rx_returned");
	for (i = 0; i < 2; i++) {
		info.hash = i ? 0x1fffff : 0;
		WRITE_ONCE(t->id, t->id + 1);
		atomic_set(&t->hosts, 0);
		len = ppe_test_packet(d, &w, &ppe_test_odds[0], false, t->id);
		KUNIT_ASSERT_TRUE(test, ppe_test_wait(ppe_model_edma_rx(t->n->hw->m,
									PPE_HOST_RXDESC(0), d, len,
									&info)));
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(atomic_read(&t->hosts)));
		KUNIT_EXPECT_EQ(test, ppe_test_port_stat(t->n, 5, "", "wifi_rx_returned"),
				was + i + 1);
	}
	ppe_test_flow_nodevice(t);
	ppe_test_link_del(t->n, PPE_TEST_FOREIGN);
	ppe_test_flows_stop(t);
}

static struct kunit_case ppe_test_lane_cases[] = {
	PPE_TEST_CASE(ppe_test_lane_numbers),
	PPE_TEST_CASE(ppe_test_lane_scarce),
	PPE_TEST_CASE(ppe_test_lane_seen),
	PPE_TEST_CASE(ppe_test_lane_vlans),
	PPE_TEST_CASE(ppe_test_lane_tagged),
	PPE_TEST_CASE(ppe_test_lane_backup),
	PPE_TEST_CASE(ppe_test_lane_reasons),
	PPE_TEST_CASE(ppe_test_lane_batches),
	PPE_TEST_CASE(ppe_test_lane_refused),
	PPE_TEST_CASE(ppe_test_lane_kept),
	PPE_TEST_CASE(ppe_test_lane_order),
	PPE_TEST_CASE(ppe_test_lane_behind),
	PPE_TEST_CASE(ppe_test_lane_around),
	PPE_TEST_CASE(ppe_test_lane_between),
	PPE_TEST_CASE(ppe_test_lane_busy),
	PPE_TEST_CASE(ppe_test_lane_routed),
	PPE_TEST_CASE(ppe_test_lane_gone),
	PPE_TEST_CASE(ppe_test_lane_power),
	PPE_TEST_CASE(ppe_test_lane_unbind),
	PPE_TEST_CASE(ppe_test_lane_netpoll),
	PPE_TEST_CASE(ppe_test_lane_takes),
	PPE_TEST_CASE(ppe_test_lane_across),
	PPE_TEST_CASE(ppe_test_lane_rules),
	PPE_TEST_CASE(ppe_test_lane_minds),
	PPE_TEST_CASE(ppe_test_lane_many),
	PPE_TEST_CASE(ppe_test_lane_learned),
	PPE_TEST_CASE(ppe_test_lane_crowd),
	PPE_TEST_CASE(ppe_test_lane_crowd_vlan),
	PPE_TEST_CASE(ppe_test_lane_places),
	PPE_TEST_CASE(ppe_test_lane_places_both),
	PPE_TEST_CASE(ppe_test_lane_bond),
	PPE_TEST_CASE(ppe_test_lane_memory),
	PPE_TEST_CASE(ppe_test_lane_nobody),
	PPE_TEST_CASE(ppe_test_lane_found),
	PPE_TEST_CASE(ppe_test_lane_full),
	PPE_TEST_CASE(ppe_test_lane_late),
	PPE_TEST_CASE(ppe_test_lane_late_slow),
	PPE_TEST_CASE(ppe_test_lane_ways),
	PPE_TEST_CASE(ppe_test_lane_room),
	PPE_TEST_CASE(ppe_test_lane_netpoll_slow),
	PPE_TEST_CASE(ppe_test_lane_answers),
	PPE_TEST_CASE(ppe_test_lane_direct),
	PPE_TEST_CASE(ppe_test_lane_pvid),
	PPE_TEST_CASE(ppe_test_lane_guest),
	PPE_TEST_CASE(ppe_test_lane_none),
	PPE_TEST_CASE(ppe_test_lane_closed),
	PPE_TEST_CASE(ppe_test_lane_burst),
	PPE_TEST_CASE(ppe_test_lane_flooded),
	PPE_TEST_CASE(ppe_test_lane_silent),
	PPE_TEST_CASE(ppe_test_lane_twice),
	PPE_TEST_CASE(ppe_test_lane_may),
	{}
};

static struct kunit_suite ppe_test_lane_suite = {
	.name = "qcom-ppe-v1-lane",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_lane_cases,
};

kunit_test_suite(ppe_test_lane_suite);
