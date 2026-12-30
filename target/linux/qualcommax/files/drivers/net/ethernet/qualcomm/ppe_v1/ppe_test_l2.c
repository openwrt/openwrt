// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Bridging. After every change of the network the same frames go into the
 * kernel's own bridge and into the switch, which has to send them where the
 * kernel does. What the switch holds for it is counted against what the kernel
 * says about its bridges.
 */

#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/igmp.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/moduleparam.h>
#include <linux/prandom.h>
#include <net/bonding.h>
#include <net/if_inet6.h>
#include <net/ip6_checksum.h>
#include <net/mld.h>
#include <net/switchdev.h>

#include "ppe_test_net.h"

/* Devices of a test */
enum {
	PPE_TEST_BR = PPE_TEST_FOREIGN + 1,
	PPE_TEST_BR2,
	PPE_TEST_BOND,
	PPE_TEST_BOND2,
	PPE_TEST_UPPER,
	PPE_TEST_UPPER2,
};

#define PPE_TEST_MAC(_kind, _i)	{ 0x02, 0, 0, 0, (_kind), (_i) }

static const u8 ppe_test_bcast[] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static const u8 ppe_test_nobody[] = PPE_TEST_MAC(0x99, 0);
static const u8 ppe_test_static[][ETH_ALEN] = {
	PPE_TEST_MAC(0x20, 0), PPE_TEST_MAC(0x20, 1),
};
static const u8 ppe_test_no_group[] = { 0x03, 0, 0, 0, 0x99, 0 };
static const u8 ppe_test_group[][ETH_ALEN] = {
	{ 0x03, 0, 0, 0, 0, 0 }, { 0x03, 0, 0, 0, 0, 1 },
};
static const u8 ppe_test_local[] = { 0x01, 0x80, 0xc2, 0, 0, 0x0e };
static const u16 ppe_test_vids[] = { 1, 10, 20 };

/* Two groups and one that nobody joins */
#define PPE_TEST_GROUPS		3
#define ppe_test_ip4(_i)	htonl(0xef010200 + (_i))
#define ppe_test_ip6(_i)	((struct in6_addr) \
	{ .in6_u.u6_addr8 = { 0xff, 0x0e, [13] = 1, [14] = 2, [15] = (_i) } })

static struct ppe_port *ppe_port_of(struct net_device *dev)
{
	return netdev_priv(dev);
}

/* The bridge of a port, and the bridge's port it is */
static struct net_device *ppe_test_bridge_of(struct ppe_test_net *n,
					     unsigned int port,
					     struct net_device **brport)
{
	struct net_device *dev = ppe_test_net_port(n, port), *up;

	ASSERT_RTNL();

	*brport = dev;
	up = netdev_master_upper_dev_get(dev);
	if (up && netif_is_lag_master(up)) {
		*brport = up;
		up = netdev_master_upper_dev_get(up);
	}

	return up && netif_is_bridge_master(up) ? up : NULL;
}

/*
 * The switch forwards for a port of a bridge. It has two ways to spread frames
 * over a bond, and leaves a port to the kernel that needs it for every frame.
 */
static bool ppe_test_can(struct net_device *brport)
{
	const unsigned long soft = BR_HAIRPIN_MODE | BR_MULTICAST_TO_UNICAST |
				   BR_PROXYARP | BR_PROXYARP_WIFI |
				   BR_NEIGH_SUPPRESS | BR_NEIGH_VLAN_SUPPRESS;
	const struct bonding *bond;
	struct net_device *br;
	unsigned int i;
	u16 proto;

	for_each_set_bit(i, &soft, BITS_PER_LONG)
		if (br_port_flag_is_set(brport, BIT(i)))
			return false;
	br = netdev_master_upper_dev_get(brport);
	if (br_mst_enabled(br) ||
	    (br_vlan_enabled(br) && !br_vlan_get_proto(br, &proto) &&
	     proto != ETH_P_8021Q))
		return false;
	if (!netif_is_bond_master(brport))
		return true;

	bond = netdev_priv(brport);
	switch (bond->params.mode) {
	case BOND_MODE_ACTIVEBACKUP:
		return true;
	case BOND_MODE_XOR:
	case BOND_MODE_8023AD:
		return bond->params.xmit_policy <= BOND_XMIT_POLICY_LAYER23;
	default:
		return false;
	}
}

/* A bond that the switch has taken, in a bridge or not */
static bool ppe_test_offloads(struct ppe_test_net *n, struct net_device *bond)
{
	unsigned int i;

	for (i = 0; i < PPE_LAGS; i++)
		if (n->hw->ppe->l2->lags[i].dev == bond)
			return true;

	return false;
}

/* Frames */

/* Begin a frame. Returns where what follows its type goes. */
static void *ppe_test_begin(struct ppe_test_net *n, unsigned int port,
			    const u8 *to, const u8 *from, u64 tag, u16 type)
{
	struct ppe_test_sent *s = &n->sent[n->num];
	__be16 *d = (__be16 *)(s->data + 2 * ETH_ALEN);

	KUNIT_ASSERT_LT(n->test, n->num, PPE_TEST_SENT);
	memset(s, 0, sizeof(*s));
	ether_addr_copy(s->data, to);
	ether_addr_copy(s->data + ETH_ALEN, from);
	if (tag >> 32) {
		*d++ = htons(tag >> 48);
		*d++ = htons(tag >> 32);
	}
	if (tag) {
		*d++ = htons(tag >> 16);
		*d++ = htons(tag);
	}
	*d++ = htons(type);
	s->port = port;
	s->tag = tag;

	return d;
}

/* End a frame that has its number at @d. */
static void ppe_test_end(struct ppe_test_net *n, void *d, bool loose,
			 const char *what)
{
	struct ppe_test_sent *s = &n->sent[n->num];
	__be16 *id = d;

	id[0] = htons(PPE_TEST_MAGIC);
	id[1] = htons(n->num);
	s->len = max_t(unsigned int, 64, d + 4 - (void *)s->data);
	KUNIT_EXPECT_LE(n->test, d + 4 - (void *)s->data, sizeof(s->data));
	s->loose = loose;
	snprintf(s->what, sizeof(s->what), "port %u tag %08llx to %s", s->port,
		 s->tag, what);
	n->num++;
}

static void ppe_test_add_from(struct ppe_test_net *n, unsigned int port,
			      const u8 *to, const u8 *from, u64 tag, bool loose,
			      const char *what)
{
	ppe_test_end(n, ppe_test_begin(n, port, to, from, tag, PPE_TEST_ETYPE),
		     loose, what);
}

static void ppe_test_add(struct ppe_test_net *n, unsigned int port, const u8 *to,
			 u64 tag, bool loose, const char *what)
{
	ppe_test_add_from(n, port, to, (const u8 [])PPE_TEST_MAC(0x10, port), tag,
			  loose, what);
}

static void *ppe_test_put_ip4(void *d, __be32 src, __be32 dst, u8 proto,
			      unsigned int len)
{
	struct iphdr *iph = d;

	*iph = (struct iphdr) {
		.version = 4,
		.ihl = 5,
		.tot_len = htons(sizeof(*iph) + len),
		.ttl = 1,
		.protocol = proto,
		.saddr = src,
		.daddr = dst,
	};
	iph->check = ip_fast_csum(iph, iph->ihl);

	return iph + 1;
}

static void *ppe_test_put_ip6(void *d, const struct in6_addr *src,
			      const struct in6_addr *dst, u8 proto,
			      unsigned int len)
{
	struct ipv6hdr *ip6h = d;

	*ip6h = (struct ipv6hdr) {
		.version = 6,
		.payload_len = htons(len),
		.nexthdr = proto,
		.hop_limit = 1,
		.saddr = *src,
		.daddr = *dst,
	};

	return ip6h + 1;
}

/*
 * The bridge finds the members of a group by its IP address and looks for it
 * behind one tag. The switch looks for the MAC address: without VLANs a frame
 * with two tags goes to the members of the group too, not to all. A rule that
 * hands such frames to the host would take all others with two tags as well.
 */
static void ppe_test_two_tags(struct ppe_test_net *n)
{
	struct ppe_test_sent *s = &n->sent[n->num - 1];
	struct net_device *br, *brport;
	unsigned int i;
	bool all;

	rtnl_lock();
	br = ppe_test_bridge_of(n, s->port, &brport);
	all = br && !br_vlan_enabled(br);
	rtnl_unlock();
	if (!all || !(s->tag >> 32))
		return;

	for (i = 0; i < n->num; i++)
		if (!n->sent[i].tag && n->sent[i].port == s->port &&
		    ether_addr_equal(n->sent[i].data, s->data))
			s->like = i;
}

/* A frame to group @i, by IPv4 and by IPv6 */
static void ppe_test_add_group(struct ppe_test_net *n, unsigned int port,
			       unsigned int i, u64 tag, bool unknown4,
			       bool unknown6)
{
	const struct in6_addr src = { .in6_u.u6_addr8 = { 0xfe, 0x80, [15] = port } };
	u8 from[ETH_ALEN] = PPE_TEST_MAC(0x10, port), to[ETH_ALEN];
	struct in6_addr ip6 = ppe_test_ip6(i);
	char what[16];
	void *d;

	ip_eth_mc_map(ppe_test_ip4(i), to);
	d = ppe_test_begin(n, port, to, from, tag, ETH_P_IP);
	d = ppe_test_put_ip4(d, htonl(0x0a000001 + port), ppe_test_ip4(i),
			     IPPROTO_RAW, 4);
	snprintf(what, sizeof(what), "IPv4 group %u", i);
	ppe_test_end(n, d, false, what);
	if (!unknown4)
		ppe_test_two_tags(n);

	ipv6_eth_mc_map(&ip6, to);
	d = ppe_test_begin(n, port, to, from, tag, ETH_P_IPV6);
	d = ppe_test_put_ip6(d, &src, &ip6, IPPROTO_RAW, 4);
	snprintf(what, sizeof(what), "IPv6 group %u", i);
	ppe_test_end(n, d, false, what);
	if (!unknown6)
		ppe_test_two_tags(n);
}

#define PPE_TEST_TAG(_proto, _tci)	((u64)(_proto) << 16 | (_tci))

/* The tag, and in the upper half one that is in front of it */
static const u64 ppe_test_tags[] = {
	0,
	PPE_TEST_TAG(ETH_P_8021Q, 5 << VLAN_PRIO_SHIFT),
	PPE_TEST_TAG(ETH_P_8021Q, 1),
	PPE_TEST_TAG(ETH_P_8021Q, 3 << VLAN_PRIO_SHIFT | 10),
	PPE_TEST_TAG(ETH_P_8021Q, 20),
	PPE_TEST_TAG(ETH_P_8021Q, 4000),
	PPE_TEST_TAG(ETH_P_8021AD, 10),
	PPE_TEST_TAG(ETH_P_8021AD, 20) << 32 | PPE_TEST_TAG(ETH_P_8021Q, 10),
};

/* The VLAN a frame is in for the bridge. A tag of 802.1ad is none to it. */
static u16 ppe_test_vid_of(struct net_device *br, struct net_device *brport,
			   u64 tag)
{
	u16 vid = 0;

	if (!br_vlan_enabled(br))
		return 0;
	if (tag >> 16 == ETH_P_8021Q)
		vid = tag & VLAN_VID_MASK;
	if (!vid)
		br_vlan_get_pvid(brport, &vid);

	return vid;
}

/*
 * The bridge keeps what it knew of a port that has stopped learning, or was
 * stopped, the switch forgets it at once.
 */
static void ppe_test_forget(struct ppe_test_net *n)
{
	struct switchdev_notifier_fdb_info info = {};
	struct net_device *brport;
	unsigned int p;
	u8 state;

	rtnl_lock();
	for (p = 1; p < PPE_PORTS; p++) {
		if (!(n->on & BIT(p)) || !ppe_test_bridge_of(n, p, &brport))
			continue;
		state = br_port_get_stp_state(brport);
		if (!br_port_flag_is_set(brport, BR_LEARNING) ||
		    br_port_flag_is_set(brport, BR_PORT_LOCKED) ||
		    (state != BR_STATE_LEARNING && state != BR_STATE_FORWARDING))
			call_switchdev_notifiers(SWITCHDEV_FDB_FLUSH_TO_BRIDGE,
						 brport, &info.info, NULL);
	}
	rtnl_unlock();
}

/* Both bridges hear of every station, in the same order. */
static void ppe_test_meet(struct ppe_test_net *n)
{
	unsigned int p, t;

	ppe_test_forget(n);
	n->num = 0;
	for (t = 0; t < ARRAY_SIZE(ppe_test_tags); t++)
		for (p = 0; p < PPE_PORTS; p++)
			if (p ? n->on & BIT(p) : !!n->dev[PPE_TEST_FOREIGN])
				ppe_test_add(n, p, ppe_test_bcast,
					     ppe_test_tags[t], false, "all");
	ppe_test_flood(n, 1);
	ppe_test_flood(n, 0);
}

/*
 * The bridge remembers a station that asks to be let in, and sends to where it
 * is. The switch has not learned it and sends to all.
 */
static bool ppe_test_asks(struct ppe_test_net *n, unsigned int port)
{
	struct net_device *brport;
	bool ret;

	rtnl_lock();
	ret = ppe_test_bridge_of(n, port, &brport) &&
	      br_port_flag_is_set(brport, BR_PORT_MAB);
	rtnl_unlock();

	return ret;
}

struct ppe_test_groups {
	unsigned int num;
	struct br_mdb_entry e[32];
	int bridge[32];
};

/*
 * With somebody who asks for groups the bridge sends one that nobody has joined
 * to nobody but routers. The switch leaves these frames to it.
 */
static bool ppe_test_unknown(struct ppe_test_net *n,
			     const struct ppe_test_groups *g, unsigned int port,
			     u64 tag, unsigned int i, bool ip6)
{
	struct in6_addr a6 = ppe_test_ip6(i);
	struct net_device *br, *brport;
	bool unknown = false;
	unsigned int k;
	u16 vid;

	rtnl_lock();
	br = ppe_test_bridge_of(n, port, &brport);
	if (!br || !br_multicast_enabled(br) ||
	    !br_multicast_has_querier_anywhere(brport, ip6 ? ETH_P_IPV6 : ETH_P_IP))
		goto out;
	vid = ppe_test_vid_of(br, brport, tag);
	unknown = true;
	for (k = 0; k < g->num; k++) {
		const struct br_mdb_entry *e = &g->e[k];

		if (g->bridge[k] != br->ifindex || e->vid != vid)
			continue;
		if (ip6 && e->addr.proto == htons(ETH_P_IPV6))
			unknown &= !ipv6_addr_equal(&e->addr.u.ip6, &a6);
		else if (!ip6 && e->addr.proto == htons(ETH_P_IP))
			unknown &= e->addr.u.ip4 != ppe_test_ip4(i);
	}
out:
	rtnl_unlock();

	return unknown;
}

/*
 * Two stations at ports that the switch forwards for, and the bridge knows both
 * of them. Frames with a tag of 802.1ad are the kernel's if the bridge filters.
 */
static bool ppe_test_direct(struct ppe_test_net *n, unsigned int from,
			    unsigned int to, u64 tag)
{
	const u8 src[ETH_ALEN] = PPE_TEST_MAC(0x10, from);
	const u8 dst[ETH_ALEN] = PPE_TEST_MAC(0x10, to);
	struct net_device *br, *a, *b;
	bool ret = false;
	u16 vid;

	rtnl_lock();
	br = ppe_test_bridge_of(n, from, &a);
	if (br && ppe_test_bridge_of(n, to, &b) == br &&
	    ppe_test_can(a) && ppe_test_can(b) &&
	    !(br_vlan_enabled(br) && tag && tag >> 16 != ETH_P_8021Q)) {
		vid = ppe_test_vid_of(br, a, tag);
		ret = br_fdb_find_port(br, src, vid) == a &&
		      br_fdb_find_port(br, dst, vid) == b;
	}
	rtnl_unlock();

	return ret;
}

/* From every port, with every kind of tag, to every kind of address */
static void ppe_test_all(struct ppe_test_net *n)
{
	struct ppe_test_groups *g = kunit_kzalloc(n->test, sizeof(*g), GFP_KERNEL);
	const u64 *tags = ppe_test_tags;
	bool asks[PPE_PORTS] = {};
	unsigned int p, q, t, i;
	char what[16];

	KUNIT_ASSERT_NOT_NULL(n->test, g);
	g->num = ppe_test_mdb_dump(n, g->e, g->bridge, ARRAY_SIZE(g->e));
	n->num = 0;
	for (q = 1; q < PPE_PORTS; q++)
		if (n->on & BIT(q))
			asks[q] = ppe_test_asks(n, q);
	for (t = 0; t < ARRAY_SIZE(ppe_test_tags); t++)
		for (p = 1; p < PPE_PORTS; p++) {
			if (!(n->on & BIT(p)))
				continue;
			/* Where the last change left the senders */
			for (q = 1; q < PPE_PORTS; q++) {
				u8 to[ETH_ALEN] = PPE_TEST_MAC(0x10, q);

				if (!(n->on & BIT(q)) || q == p)
					continue;
				snprintf(what, sizeof(what), "sender %u", q);
				ppe_test_add(n, p, to, tags[t], asks[q], what);
				n->sent[n->num - 1].direct = !asks[q] &&
					ppe_test_direct(n, p, q, tags[t]);
			}
			ppe_test_add(n, p, ppe_test_bcast, tags[t], false, "all");
			ppe_test_add(n, p, ppe_test_nobody, tags[t], false,
				     "nobody");
			ppe_test_add(n, p, ppe_test_static[0], tags[t], false,
				     "static 0");
			ppe_test_add(n, p, ppe_test_static[1], tags[t], false,
				     "static 1");
			ppe_test_add(n, p, ppe_test_no_group, tags[t], false,
				     "no group");
			ppe_test_add(n, p, ppe_test_group[0], tags[t], false,
				     "group 0");
			ppe_test_add(n, p, ppe_test_group[1], tags[t], false,
				     "group 1");
			ppe_test_add(n, p, ppe_test_local, tags[t], false,
				     "link-local");
			ppe_test_add(n, p, (const u8 [])PPE_TEST_MAC(0x10, 0),
				     tags[t], false, "sender 0");
			if (n->dev[PPE_TEST_BR])
				ppe_test_add(n, p, n->dev[PPE_TEST_BR]->dev_addr,
					     tags[t], false, "the bridge");
			for (i = 0; i < PPE_TEST_GROUPS; i++)
				ppe_test_add_group(n, p, i, tags[t],
						   ppe_test_unknown(n, g, p, tags[t], i, false),
						   ppe_test_unknown(n, g, p, tags[t], i, true));
		}
	kunit_kfree(n->test, g);
}

/* What the switch holds */

struct ppe_test_need {
	unsigned int vsis;
	unsigned int rules;
	/* Domains with a port that sends tagged frames: a rule gives them their tag. */
	unsigned int tagged;
	unsigned int rest;
	unsigned int num;
	/*
	 * An interface outside every bridge, or one for a VLAN. One of another device has
	 * a port number instead of ports.
	 */
	struct {
		u8 number;
		u8 ports;
		u16 vid;
		bool stag;
	} iface[32];
};

/* Domains and rules for one bridge */
static void ppe_test_need_bridge(struct ppe_test_net *n, struct net_device *br,
				 struct ppe_test_need *need)
{
	struct net_device *brport;
	unsigned int i, p;
	u8 ports = 0;

	for (p = 1; p < PPE_PORTS; p++)
		if (ppe_test_net_port(n, p) &&
		    ppe_test_bridge_of(n, p, &brport) == br &&
		    ppe_test_can(brport))
			ports |= BIT(p);
	if (!ports)
		return;
	if (!br_vlan_enabled(br)) {
		need->vsis++;
		return;
	}

	/* One for the frames with an S-tag, one for VLANs without a port */
	need->rest = 2;
	for (i = 1; i < VLAN_N_VID; i++) {
		bool in = false, pvid = false, tagged = false;

		for (p = 1; p < PPE_PORTS; p++) {
			struct bridge_vlan_info info;

			if (!(ports & BIT(p)))
				continue;
			ppe_test_bridge_of(n, p, &brport);
			if (br_vlan_get_info(brport, i, &info))
				continue;
			in = true;
			pvid |= info.flags & BRIDGE_VLAN_INFO_PVID;
			tagged |= !(info.flags & BRIDGE_VLAN_INFO_UNTAGGED);
		}
		need->vsis += in;
		need->tagged += tagged;
		need->rules += in + pvid;
	}
}

static bool ppe_test_upper(struct net_device *dev, u16 vid, u16 proto)
{
	struct net_device *up;
	struct list_head *iter;

	netdev_for_each_upper_dev_rcu(dev, up, iter)
		if (is_vlan_dev(up) && vlan_dev_vlan_id(up) == vid &&
		    vlan_dev_vlan_proto(up) == htons(proto))
			return true;

	return false;
}

/* The rule for a VLAN interface, or -1 */
static int ppe_test_iface_rule(struct ppe_test_net *n, u8 ports, u16 vid, bool stag)
{
	struct ppe_xlt_rule r;
	unsigned int i;

	for (i = 0; i < n->hw->ppe->tbl[PPE_TBL_XLT_RULE].count; i++) {
		ppe_unpack_xlt_rule(ppe_model_entry(n->hw->m, PPE_TBL_XLT_RULE, i), &r);
		if (r.valid && r.ports == ports &&
		    (stag ? r.s_vid_en && r.s_vid == vid :
			    r.s_fmt == PPE_FMT_UNTAGGED && r.c_vid_en && r.c_vid == vid))
			return i;
	}

	return -1;
}

/* The VLAN interfaces of a port or a bond */
static void ppe_test_need_vlans(struct ppe_test_net *n, struct net_device *dev, u8 ports,
				struct ppe_test_need *need)
{
	unsigned int i;

	guard(rcu)();

	for (i = 0; i < 2 * ARRAY_SIZE(ppe_test_vids); i++) {
		if (!ppe_test_upper(dev, ppe_test_vids[i / 2],
				    i & 1 ? ETH_P_8021AD : ETH_P_8021Q))
			continue;
		need->iface[need->num].ports = ports;
		need->iface[need->num].vid = ppe_test_vids[i / 2];
		need->iface[need->num++].stag = i & 1;
		need->rules++;
	}

	/* Frames with a priority only are not the bridge's then, and need no domain. */
	if (!ppe_test_upper(dev, 0, ETH_P_8021Q))
		return;
	need->rules++;
	KUNIT_EXPECT_GE(n->test, ppe_test_iface_rule(n, ports, 0, false), 0);
}

/* A port, or the bond that the switch has it in, with its VLANs */
static void ppe_test_need_port(struct ppe_test_net *n, unsigned int port,
			       struct ppe_test_need *need)
{
	struct net_device *dev = ppe_test_net_port(n, port), *bond, *brport;
	struct net_device *br = ppe_test_bridge_of(n, port, &brport);
	u8 members = 0;
	unsigned int p;

	bond = netdev_master_upper_dev_get(dev);
	if (!bond || !netif_is_lag_master(bond) || !ppe_test_offloads(n, bond))
		bond = NULL;
	for (p = 1; bond && p < PPE_PORTS; p++)
		if (ppe_test_net_port(n, p) &&
		    netdev_master_upper_dev_get(ppe_test_net_port(n, p)) == bond)
			members |= BIT(p);
	ppe_test_need_vlans(n, dev, BIT(port), need);
	/* The first one stands for the bond. */
	if (bond && BIT(port) != BIT(__ffs(members)))
		return;
	if (bond)
		ppe_test_need_vlans(n, bond, members, need);
	if (!br || !ppe_test_can(brport))
		need->iface[need->num++].ports = members ?: BIT(port);
}

/* An interface of another device, or what the driver keeps for a second round */
static void ppe_test_need_lane(struct ppe_test_net *n, unsigned int number,
			       struct ppe_test_need *need)
{
	const struct ppe_lane *l = &n->hw->ppe->lanes[number];
	struct net_device *dev = rcu_access_pointer(l->dev), *br, *brport;
	unsigned int p;

	if (!dev && !l->again)
		return;
	br = dev ? netdev_master_upper_dev_get(dev) : NULL;
	for (p = 1; br && p < PPE_PORTS; p++)
		if (ppe_test_net_port(n, p) && ppe_test_bridge_of(n, p, &brport) == br &&
		    ppe_test_can(brport))
			return;
	need->iface[need->num++].number = number;
}

/*
 * Every interface has a domain that no other one has, from where all goes to
 * the host. Returns how many have. The others are together in domain 0.
 */
static unsigned int ppe_test_ifaces(struct ppe_test_net *n,
				    const struct ppe_test_need *need,
				    const char *what)
{
	const struct ppe_tbl *tbl = n->hw->ppe->tbl;
	unsigned int i, p, got = 0, tags = 0, found = 0;
	struct ppe_model *m = n->hw->m;
	struct kunit *test = n->test;
	u32 seen = 0;

	for (i = 0; i < need->num; i++) {
		u8 ports = need->iface[i].ports, vsi;
		u16 vid = need->iface[i].vid;
		struct ppe_xlt_action a;
		struct ppe_l3_port l3;
		int rule;

		if (vid) {
			rule = ppe_test_iface_rule(n, ports, vid, need->iface[i].stag);
			KUNIT_EXPECT_GE_MSG(test, rule, 0, "ports %#x VLAN %u after %s",
					    ports, vid, what);
			if (rule < 0)
				continue;
			ppe_unpack_xlt_action(ppe_model_entry(m, PPE_TBL_XLT_ACTION, rule),
					      &a);
			vsi = a.vsi;
		} else {
			ppe_unpack_l3_port(ppe_model_entry(m, PPE_TBL_L3_PORT,
							   need->iface[i].number ?:
							   __ffs(ports)), &l3);
			vsi = l3.vsi;
			for (p = 1; p < PPE_PORTS; p++) {
				if (!(ports & BIT(p)))
					continue;
				ppe_unpack_l3_port(ppe_model_entry(m, PPE_TBL_L3_PORT,
								   p), &l3);
				KUNIT_EXPECT_EQ_MSG(test, l3.vsi, vsi, "port %u after %s",
						    p, what);
			}
		}
		if (need->iface[i].stag)
			KUNIT_EXPECT_EQ_MSG(test, vsi, 0, "after %s", what);
		if (!vsi)
			continue;
		KUNIT_EXPECT_FALSE_MSG(test, seen & BIT(vsi),
				       "domain %u is that of two after %s", vsi, what);
		KUNIT_EXPECT_MEMEQ_MSG(test, ppe_model_entry(m, PPE_TBL_VSI, vsi),
				       ppe_model_entry(m, PPE_TBL_VSI, 0),
				       tbl[PPE_TBL_VSI].words * sizeof(u32),
				       "domain %u after %s", vsi, what);
		seen |= BIT(vsi);
		got++;
		tags += vid != 0;
	}
	for (i = 0; i < tbl[PPE_TBL_EG_XLT_RULE].count; i++)
		found += *ppe_model_entry(m, PPE_TBL_EG_XLT_RULE, i) & 1;
	KUNIT_EXPECT_EQ_MSG(test, found, tags + need->tagged, "after %s", what);

	return got;
}

/* A bond has a port that it can send through. */
static bool ppe_test_bond_has(struct net_device *dev)
{
	const struct slave *slave;

	guard(rcu)();

	slave = bond_slave_get_rcu(dev);

	return slave && slave->link == BOND_LINK_UP;
}

/* No more domains and rules are taken than the bridges need, and no fewer. */
static void ppe_test_held(struct ppe_test_net *n, const char *what)
{
	struct ppe *ppe = n->hw->ppe;
	struct ppe_test_need need = {};
	unsigned int i, p, got, valid = 0, vsis = 0, used;
	struct ppe_xlt_action action;
	bool room;

	rtnl_lock();
	for (i = 0; i < PPE_TEST_DEVS; i++)
		if (n->dev[i] && netif_is_bridge_master(n->dev[i]))
			ppe_test_need_bridge(n, n->dev[i], &need);
	for (p = 1; p < PPE_PORTS; p++)
		if (ppe_test_net_port(n, p))
			ppe_test_need_port(n, p, &need);
	for (i = PPE_PORTS; i < PPE_VPORTS; i++)
		ppe_test_need_lane(n, i, &need);
	rtnl_unlock();

	n->need[PPE_RES_VSI] = need.vsis;
	n->need[PPE_RES_XLT_PORT] = need.rules;
	got = ppe_test_ifaces(n, &need, what);
	KUNIT_EXPECT_EQ_MSG(n->test, ppe_res_used(ppe, PPE_RES_VSI),
			    need.vsis + n->taken[PPE_RES_VSI] + got, "after %s",
			    what);
	/* One that had to go without gets its own at the next change. */
	for (i = 0, used = 0; i < need.num; i++)
		used += !need.iface[i].stag;
	room = need.vsis + n->taken[PPE_RES_VSI] + used + n->spare <=
	       ppe->res[PPE_RES_VSI].count;
	if (room && !n->scarce)
		KUNIT_EXPECT_EQ_MSG(n->test, got, used, "after %s", what);
	n->scarce = !room;
	KUNIT_EXPECT_EQ_MSG(n->test, ppe_res_used(ppe, PPE_RES_XLT_PORT),
			    need.rules + n->taken[PPE_RES_XLT_PORT], "after %s",
			    what);
	for (i = 0; i < ppe->tbl[PPE_TBL_XLT_RULE].count; i++) {
		if (!(*ppe_model_entry(n->hw->m, PPE_TBL_XLT_RULE, i) & BIT(0)))
			continue;
		valid++;
		ppe_unpack_xlt_action(ppe_model_entry(n->hw->m,
						      PPE_TBL_XLT_ACTION, i),
				      &action);
		vsis |= BIT(action.vsi);
	}
	KUNIT_EXPECT_EQ_MSG(n->test, valid, need.rules + need.rest, "after %s",
			    what);

	/* A domain that nothing leads to is empty. */
	for (p = 1; p < PPE_PORTS; p++) {
		struct ppe_l3_port l3;

		ppe_unpack_l3_port(ppe_model_entry(n->hw->m, PPE_TBL_L3_PORT, p),
				   &l3);
		vsis |= BIT(l3.vsi);
	}
	for (i = 0; i < need.num; i++)
		if (need.iface[i].number) {
			struct ppe_l3_port l3;

			ppe_unpack_l3_port(ppe_model_entry(n->hw->m, PPE_TBL_L3_PORT,
							   need.iface[i].number), &l3);
			vsis |= BIT(l3.vsi);
		}
	for (i = 0, used = 0; i < 31; i++) {
		const u32 *w = ppe_model_entry(n->hw->m, PPE_TBL_VSI, i);

		if (i && !(vsis & BIT(i)))
			used += w[0] || w[1];
	}
	KUNIT_EXPECT_EQ_MSG(n->test, used, 0, "after %s", what);
	KUNIT_EXPECT_EQ_MSG(n->test, ppe_tbl_verify(ppe, NULL), 0, "after %s",
			    what);
}

static void __printf(2, 3) ppe_test_check(struct ppe_test_net *n,
					  const char *fmt, ...)
{
	char what[80];
	va_list args;

	va_start(args, fmt);
	vsnprintf(what, sizeof(what), fmt, args);
	va_end(args);
	ppe_test_meet(n);
	ppe_test_all(n);
	ppe_test_agree(n, what);
	ppe_test_held(n, what);
}

/* Building things */

/* On one of the chips it takes redirected frames, on the other one it does not. */
static struct net_device *ppe_test_foreign(struct ppe_test_net *n)
{
	if (n->hw->soc == &ppe_soc_ipq8074)
		return ppe_test_lane_add(n, PPE_TEST_FOREIGN);

	KUNIT_ASSERT_EQ(n->test, ppe_test_link_add(n, PPE_TEST_FOREIGN, "dummy",
						   NULL, 0, NULL), 0);

	return n->dev[PPE_TEST_FOREIGN];
}

/* Cases */

/* Ports on their own: every frame is the host's, and nothing else gets it. */
static void ppe_test_l2_alone(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);

	ppe_test_check(n, "the start");
	ppe_test_net_stop(n);
}

/* Three ports and one of another device join and leave in every order. */
static void ppe_test_l2_join(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct net_device *br, *dev[4];
	unsigned int i, k, order;

	for (k = 0; k < 2; k++) {
		br = ppe_test_bridge(n, PPE_TEST_BR, k, false);
		dev[0] = ppe_test_net_port(n, 2);
		dev[1] = ppe_test_net_port(n, 3);
		dev[2] = ppe_test_net_port(n, 5);
		dev[3] = ppe_test_foreign(n);
		for (order = 0; order < 24; order++) {
			u8 at[4] = { 0, 1, 2, 3 };

			/* Permutation number @order */
			for (i = 0; i < 4; i++)
				swap(at[i], at[i + order / (i == 0 ? 6 : i == 1 ? 2 : 1) %
					    (4 - i)]);
			for (i = 0; i < 4; i++) {
				ppe_test_join(n, dev[at[i]], br);
				if (order % 5 == 0 || i == 3)
					ppe_test_check(n, "%s joins, filtering %u",
						       dev[at[i]]->name, k);
			}
			for (i = 0; i < 4; i++) {
				ppe_test_join(n, dev[at[(i * 3 + order) % 4]], NULL);
				if (order % 5 == 1 || i == 3)
					ppe_test_check(n, "%s leaves, filtering %u",
						       dev[at[(i * 3 + order) % 4]]->name,
						       k);
			}
		}
		/* The bridge goes while it has ports. */
		for (i = 0; i < 4; i++)
			ppe_test_join(n, dev[i], br);
		ppe_test_check(n, "all four are in");
		ppe_test_link_del(n, PPE_TEST_BR);
		ppe_test_check(n, "the bridge is gone");
		ppe_test_link_del(n, PPE_TEST_FOREIGN);
	}
	ppe_test_net_stop(n);
}

/* Two bridges do not hear of each other. */
static void ppe_test_l2_two(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct net_device *br[2];
	unsigned int k;

	br[0] = ppe_test_bridge(n, PPE_TEST_BR, false, false);
	br[1] = ppe_test_bridge(n, PPE_TEST_BR2, false, false);
	for (k = 0; k < 4; k++) {
		ppe_test_filter(n, br[0], k & 1);
		ppe_test_filter(n, br[1], k & 2);
		ppe_test_join(n, ppe_test_net_port(n, 2), br[0]);
		ppe_test_join(n, ppe_test_net_port(n, 3), br[1]);
		ppe_test_join(n, ppe_test_net_port(n, 5), br[0]);
		ppe_test_join(n, ppe_test_net_port(n, 4), br[1]);
		ppe_test_check(n, "two bridges, filtering %u", k);

		/* A port changes sides, without leaving first in between. */
		ppe_test_join(n, ppe_test_net_port(n, 5), br[1]);
		ppe_test_check(n, "a port has changed sides, filtering %u", k);
		ppe_test_join(n, ppe_test_net_port(n, 5), br[0]);
		ppe_test_join(n, ppe_test_net_port(n, 3), br[0]);
		ppe_test_check(n, "another one too, filtering %u", k);
	}
	ppe_test_net_stop(n);
}

/* VLANs come, change and go, while the bridge looks at them and while not. */
static void ppe_test_l2_vlans(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	static const int flags[] = {
		0, BRIDGE_VLAN_INFO_UNTAGGED, BRIDGE_VLAN_INFO_PVID,
		BRIDGE_VLAN_INFO_PVID | BRIDGE_VLAN_INFO_UNTAGGED,
	};
	struct net_device *br, *port[3], *foreign;
	unsigned int k, i, f, v;

	br = ppe_test_bridge(n, PPE_TEST_BR, false, false);
	port[0] = ppe_test_net_port(n, 2);
	port[1] = ppe_test_net_port(n, 3);
	port[2] = ppe_test_net_port(n, 5);
	foreign = ppe_test_foreign(n);
	for (i = 0; i < 3; i++)
		ppe_test_join(n, port[i], br);
	ppe_test_join(n, foreign, br);

	for (k = 0; k < 2; k++) {
		ppe_test_filter(n, br, k);
		ppe_test_check(n, "filtering is %u", k);
		for (v = 1; v < ARRAY_SIZE(ppe_test_vids); v++)
			for (f = 0; f < ARRAY_SIZE(flags); f++) {
				u16 vid = ppe_test_vids[v];

				for (i = 0; i < 2; i++) {
					KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, port[i], vid,
									    flags[(f + i) % 4]),
							0);
					ppe_test_check(n, "%s has VLAN %u as %x, filtering %u",
						       port[i]->name, vid,
						       flags[(f + i) % 4], k);
				}
			}
		/* The host, and a device that is not the switch's */
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, br, 10, 0), 0);
		ppe_test_check(n, "the host is in VLAN 10, filtering %u", k);
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, foreign, 20, 0), 0);
		ppe_test_check(n, "the other device is in VLAN 20, filtering %u",
			       k);
		ppe_test_filter(n, br, !k);
		ppe_test_check(n, "filtering turned %u", !k);
		ppe_test_filter(n, br, k);
		ppe_test_check(n, "filtering turned back to %u", k);

		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, br, 10, -1), 0);
		ppe_test_check(n, "the host has left VLAN 10, filtering %u", k);
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, foreign, 20, -1), 0);
		ppe_test_check(n, "the other device has left, filtering %u", k);

		/* A port with no VLAN at all, and one that leaves with some */
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, port[2], 1, -1), 0);
		ppe_test_check(n, "%s is in no VLAN, filtering %u", port[2]->name,
			       k);
		ppe_test_join(n, port[1], NULL);
		ppe_test_check(n, "%s has left with VLANs, filtering %u",
			       port[1]->name, k);
		ppe_test_join(n, port[1], br);
		ppe_test_check(n, "%s is back, filtering %u", port[1]->name, k);
		for (i = 0; i < 2; i++)
			for (v = 1; v < ARRAY_SIZE(ppe_test_vids); v++)
				ppe_test_vlan(n, port[i], ppe_test_vids[v], -1);
		ppe_test_check(n, "only VLAN 1 is left, filtering %u", k);
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, port[2], 1,
						    BRIDGE_VLAN_INFO_PVID |
						    BRIDGE_VLAN_INFO_UNTAGGED), 0);
	}
	ppe_test_net_stop(n);
}

static struct ppe_test_attr ppe_test_vid(u16 vid)
{
	return (struct ppe_test_attr)PPE_TEST_U16(IFLA_VLAN_ID, vid);
}

/* How a frame leaves a port: not at all, without a tag, with this one, or with more */
#define PPE_TEST_BARE		BIT(16)
#define PPE_TEST_ONE_TAG	BIT(17)
#define PPE_TEST_MORE_TAGS	BIT(18)

#define PPE_TEST_KINDS		5

/**
 * struct ppe_test_meanwhile - frames that go on while the bridge changes
 * @n: the network
 * @busy: one is on its way
 * @looks: how often they were sent
 * @frame: the frames, all from port 2
 * @seen: in which ways each has left each port
 * @host: how often the host got one with another tag than it came with
 */
struct ppe_test_meanwhile {
	struct ppe_test_net *n;
	unsigned long busy;
	unsigned int looks;
	u8 frame[PPE_TEST_KINDS][64];
	u32 seen[PPE_TEST_KINDS][PPE_PORTS][8];
	unsigned int host[PPE_TEST_KINDS];
};

/* A tag with the number 0 belongs to no VLAN, so it is like none. */
static u32 ppe_test_leaves(const u8 *d)
{
	u16 type = get_unaligned_be16(d + 2 * ETH_ALEN);
	u16 tci = get_unaligned_be16(d + 2 * ETH_ALEN + 2);
	u16 next = get_unaligned_be16(d + 2 * ETH_ALEN + VLAN_HLEN);

	if (type != ETH_P_8021Q && type != ETH_P_8021AD)
		return PPE_TEST_BARE;
	if (type == ETH_P_8021AD || next == ETH_P_8021Q || next == ETH_P_8021AD)
		return PPE_TEST_MORE_TAGS;

	return tci & VLAN_VID_MASK ? PPE_TEST_ONE_TAG | tci : PPE_TEST_BARE;
}

static void ppe_test_meanwhile_out(struct ppe_test_meanwhile *w)
{
	struct ppe_model *m = w->n->hw->m;
	struct sk_buff_head all;
	struct sk_buff *skb;
	unsigned int i;
	u32 way, *seen;
	int id;

	__skb_queue_head_init(&all);
	scoped_guard(spinlock_irqsave, &m->lock)
		skb_queue_splice_init(&m->edma.out, &all);
	while ((skb = __skb_dequeue(&all))) {
		id = ppe_test_number(skb->data, skb->len);
		if (PPE_MODEL_CB(skb)->port && id >= 0 && id < PPE_TEST_KINDS) {
			way = ppe_test_leaves(skb->data);
			seen = w->seen[id][PPE_MODEL_CB(skb)->port];
			for (i = 0; i < 7 && seen[i] && seen[i] != way; i++)
				;
			seen[i] = way;
		}
		kfree_skb(skb);
	}
}

static void ppe_test_meanwhile_look(struct ppe_test_meanwhile *w)
{
	struct ppe_model *m = w->n->hw->m;
	struct ppe_model_fwd f;
	struct sk_buff *skb;
	unsigned int i;

	/* No meter drops them. */
	ppe_model_l2_time(m, NSEC_PER_SEC);
	for (i = 0; i < PPE_TEST_KINDS; i++) {
		memset(&f, 0, sizeof(f));
		ppe_model_l2_rx(m, 2, w->frame[i], sizeof(w->frame[i]), PPE_HOST_RXDESC(0), &f);
		if (!f.host)
			continue;
		scoped_guard(spinlock_irqsave, &m->lock)
			skb = ppe_model_l2_edit(m, PPE_PORT_CPU, w->frame[i],
						sizeof(w->frame[i]), &f);
		w->host[i] += skb && ppe_test_leaves(skb->data) != ppe_test_leaves(w->frame[i]);
		kfree_skb(skb);
	}
	w->looks++;
	ppe_test_meanwhile_out(w);
}

/*
 * The host's rings are written for each frame that it gets, and the addresses are read by a
 * command. Neither changes where a frame goes.
 */
static void ppe_test_meanwhile_wrote(void *arg, u32 reg)
{
	struct ppe_test_meanwhile *w = arg;

	if (reg >= PPE_EDMA || reg == PPE_FDB_RD_OP ||
	    (reg >= PPE_FDB_RD_OP_DATA && reg < PPE_FDB_RD_OP_DATA + 4 * PPE_WORDS_fdb) ||
	    test_and_set_bit_lock(0, &w->busy))
		return;
	ppe_test_meanwhile_look(w);
	clear_bit_unlock(0, &w->busy);
}

/* The ways of the frames when nothing changes */
static void ppe_test_meanwhile_rest(struct ppe_test_meanwhile *w, u32 way[][PPE_PORTS],
				    const char *what)
{
	unsigned int i, p;

	ppe_test_settled(w->n);
	ppe_test_meanwhile_out(w);
	memset(w->seen, 0, sizeof(w->seen));
	ppe_test_meanwhile_look(w);
	ppe_test_settled(w->n);
	ppe_test_meanwhile_out(w);
	for (i = 0; i < PPE_TEST_KINDS; i++)
		for (p = 0; p < PPE_PORTS; p++) {
			way[i][p] = w->seen[i][p][0];
			KUNIT_EXPECT_EQ_MSG(w->n->test, w->seen[i][p][1], 0,
					    "frame %u, port %u, %s", i, p, what);
		}
}

enum ppe_test_turn {
	PPE_TEST_PVID_20, PPE_TEST_PVID_10, PPE_TEST_BARE_10, PPE_TEST_TAGGED_10, PPE_TEST_NO_10,
	PPE_TEST_IN_10, PPE_TEST_FILTER_OFF, PPE_TEST_FILTER_ON, PPE_TEST_LEAVES, PPE_TEST_JOINS,
	PPE_TEST_IN_10_AGAIN, PPE_TEST_FROM_NO_20, PPE_TEST_UPPER_COMES, PPE_TEST_UPPER_GOES,
	PPE_TEST_TURNS,
};

static const char * const ppe_test_turns[] = {
	"the PVID is 20", "the PVID is 10 again", "port 3 is untagged in VLAN 10",
	"it is tagged again", "the last tagged port has left VLAN 10", "it is in there again",
	"filtering is off", "filtering is on", "port 3 leaves", "port 3 joins",
	"and is tagged in VLAN 10", "port 2 leaves VLAN 20",
	"port 2 has an interface for VLAN 20", "it has none",
};

static void ppe_test_turn(struct ppe_test_net *n, struct net_device *br, unsigned int turn)
{
	const int both = BRIDGE_VLAN_INFO_PVID | BRIDGE_VLAN_INFO_UNTAGGED;
	struct net_device *from = ppe_test_net_port(n, 2), *to = ppe_test_net_port(n, 3);
	struct ppe_test_attr vid = ppe_test_vid(20);
	int ret = 0;

	switch (turn) {
	case PPE_TEST_PVID_20:
		ret = ppe_test_vlan(n, from, 20, both);
		break;
	case PPE_TEST_PVID_10:
		ret = ppe_test_vlan(n, from, 10, both);
		break;
	case PPE_TEST_BARE_10:
		ret = ppe_test_vlan(n, to, 10, BRIDGE_VLAN_INFO_UNTAGGED);
		break;
	case PPE_TEST_NO_10:
		ret = ppe_test_vlan(n, to, 10, -1);
		break;
	case PPE_TEST_FROM_NO_20:
		ret = ppe_test_vlan(n, from, 20, -1);
		break;
	case PPE_TEST_TAGGED_10:
	case PPE_TEST_IN_10:
	case PPE_TEST_IN_10_AGAIN:
		ret = ppe_test_vlan(n, to, 10, 0);
		break;
	case PPE_TEST_FILTER_OFF:
	case PPE_TEST_FILTER_ON:
		ppe_test_filter(n, br, turn == PPE_TEST_FILTER_ON);
		break;
	case PPE_TEST_LEAVES:
	case PPE_TEST_JOINS:
		ppe_test_join(n, to, turn == PPE_TEST_JOINS ? br : NULL);
		break;
	case PPE_TEST_UPPER_COMES:
		ret = ppe_test_link_add(n, PPE_TEST_UPPER, "vlan", &vid, 1, from);
		break;
	case PPE_TEST_UPPER_GOES:
		if (n->dev[PPE_TEST_UPPER])
			ppe_test_link_del(n, PPE_TEST_UPPER);
		break;
	}
	KUNIT_EXPECT_EQ_MSG(n->test, ret, 0, "%s", ppe_test_turns[turn]);
	ppe_test_settled(n);
}

/*
 * Frames go on while VLANs change, one of each kind after each register that the driver
 * writes. Each leaves a port as before, as after, or not at all, and never with another tag.
 * The host gets it as it came.
 */
static void ppe_test_l2_meanwhile(struct kunit *test)
{
	static const u64 tags[PPE_TEST_KINDS] = {
		0, PPE_TEST_TAG(ETH_P_8021Q, 5 << VLAN_PRIO_SHIFT),
		PPE_TEST_TAG(ETH_P_8021Q, 3 << VLAN_PRIO_SHIFT | 10), 0,
		PPE_TEST_TAG(ETH_P_8021Q, 3 << VLAN_PRIO_SHIFT | 20),
	};
	static const u8 three[ETH_ALEN] = PPE_TEST_MAC(0x10, 3);
	struct ppe_test_meanwhile *w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	u32 (*way)[PPE_TEST_KINDS][PPE_PORTS], *seen;
	struct ppe_model *m = n->hw->m;
	struct net_device *br;
	unsigned int i, p, k, turn, looks = 0;

	way = kunit_kcalloc(test, 2, sizeof(*way), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, w);
	KUNIT_ASSERT_NOT_NULL(test, way);
	seen = kunit_kzalloc(test, sizeof(w->seen), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, seen);
	w->n = n;
	br = ppe_test_bridge(n, PPE_TEST_BR, true, false);
	for (p = 2; p < 6; p++)
		if (p != 4)
			ppe_test_join(n, ppe_test_net_port(n, p), br);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, 3), 20, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, 5), 10,
					    BRIDGE_VLAN_INFO_UNTAGGED), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, 5), 20,
					    BRIDGE_VLAN_INFO_UNTAGGED), 0);
	ppe_test_turn(n, br, PPE_TEST_PVID_10);
	ppe_test_turn(n, br, PPE_TEST_IN_10);

	for (turn = 0; turn < PPE_TEST_TURNS; turn++) {
		const char *what = ppe_test_turns[turn];

		ppe_test_check(n, "before %s", what);
		n->num = 0;
		for (i = 0; i < PPE_TEST_KINDS; i++) {
			ppe_test_add(n, 2, i == 3 ? three : ppe_test_bcast, tags[i], false, "all");
			memcpy(w->frame[i], n->sent[i].data, sizeof(w->frame[i]));
		}
		ppe_test_meanwhile_rest(w, way[0], what);
		memset(w->seen, 0, sizeof(w->seen));
		w->looks = 0;
		m->wrote_arg = w;
		/* The hook finds its argument. */
		smp_store_release(&m->wrote, ppe_test_meanwhile_wrote);
		ppe_test_turn(n, br, turn);
		WRITE_ONCE(m->wrote, NULL);
		KUNIT_ASSERT_TRUE(test, ppe_test_wait(!test_bit_acquire(0, &w->busy)));
		ppe_test_settled(n);
		ppe_test_meanwhile_out(w);
		looks += w->looks;
		for (i = 0; i < PPE_TEST_KINDS; i++)
			KUNIT_EXPECT_EQ_MSG(test, w->host[i], 0, "%s: frame %u at the host", what,
					    i);
		memset(w->host, 0, sizeof(w->host));
		KUNIT_EXPECT_GT_MSG(test, w->looks, 0, "%s", what);
		memcpy(seen, w->seen, sizeof(w->seen));
		ppe_test_meanwhile_rest(w, way[1], what);
		for (i = 0; i < sizeof(w->seen) / sizeof(u32); i++) {
			k = i / 8 / PPE_PORTS;
			p = i / 8 % PPE_PORTS;
			KUNIT_EXPECT_TRUE_MSG(test, !seen[i] || seen[i] == way[0][k][p] ||
					      seen[i] == way[1][k][p],
					      "%s: frame %u left port %u as %#x, before as %#x, after as %#x",
					      what, k, p, seen[i], way[0][k][p], way[1][k][p]);
		}
	}
	kunit_info(test, "%u looks\n", looks);
	ppe_test_check(n, "all changes");
	ppe_test_net_stop(n);
}

static const struct {
	u16 attr;
	bool usual;
	const char *name;
} ppe_test_flags[] = {
	{ IFLA_BRPORT_LEARNING, true, "learning" },
	{ IFLA_BRPORT_UNICAST_FLOOD, true, "flood" },
	{ IFLA_BRPORT_MCAST_FLOOD, true, "mcast_flood" },
	{ IFLA_BRPORT_BCAST_FLOOD, true, "bcast_flood" },
	{ IFLA_BRPORT_ISOLATED, false, "isolated" },
	{ IFLA_BRPORT_LOCKED, false, "locked" },
	{ IFLA_BRPORT_MAB, false, "mab" },
};

/* Every option of a port, alone and with every other one, on two ports */
static void ppe_test_l2_flags(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct net_device *br, *a, *b, *foreign;
	unsigned int i, j, k;

	br = ppe_test_bridge(n, PPE_TEST_BR, false, false);
	a = ppe_test_net_port(n, 2);
	b = ppe_test_net_port(n, 3);
	foreign = ppe_test_foreign(n);
	ppe_test_join(n, a, br);
	ppe_test_join(n, b, br);
	ppe_test_join(n, ppe_test_net_port(n, 5), br);
	ppe_test_join(n, foreign, br);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, a, ppe_test_static[0], 0,
					   NUD_NOARP), 0);
	/* Without this a frame for the bridge itself opens a locked port. */
	KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
					      PPE_TEST_U64(IFLA_BR_MULTI_BOOLOPT,
							   BIT_ULL(BR_BOOLOPT_NO_LL_LEARN) |
							   BIT_ULL(BR_BOOLOPT_NO_LL_LEARN + 32))),
			0);
	for (k = 0; k < 2; k++) {
		ppe_test_filter(n, br, k);
		for (i = 0; i < ARRAY_SIZE(ppe_test_flags); i++) {
			/* A port asks who is new only if it is locked. */
			if (ppe_test_flags[i].attr == IFLA_BRPORT_MAB)
				continue;
			KUNIT_ASSERT_EQ(test, ppe_test_brport(n, a,
							      ppe_test_flags[i].attr,
							      !ppe_test_flags[i].usual), 0);
			ppe_test_check(n, "%s of %s is not usual, filtering %u",
				       ppe_test_flags[i].name, a->name, k);
			for (j = 0; j < ARRAY_SIZE(ppe_test_flags); j++) {
				struct net_device *on = j == i ? b : a;

				if (ppe_test_brport(n, on, ppe_test_flags[j].attr,
						    !ppe_test_flags[j].usual))
					continue;
				ppe_test_check(n, "nor is %s of %s",
					       ppe_test_flags[j].name, on->name);
				KUNIT_ASSERT_EQ(test, ppe_test_brport(n, on,
								      ppe_test_flags[j].attr,
								      ppe_test_flags[j].usual), 0);
			}
			KUNIT_ASSERT_EQ(test, ppe_test_brport(n, a,
							      ppe_test_flags[i].attr,
							      ppe_test_flags[i].usual), 0);
			ppe_test_check(n, "%s of %s is as usual again",
				       ppe_test_flags[i].name, a->name);
		}
	}
	ppe_test_net_stop(n);
}

/* Take an address out of the bridge, wherever it is by now. */
static void ppe_test_fdb_drop(struct ppe_test_net *n, struct net_device *br,
			      const u8 *mac, u16 vid)
{
	unsigned int i;

	for (i = 1; i < PPE_PORTS; i++)
		if (ppe_test_net_port(n, i))
			ppe_test_fdb(n, ppe_test_net_port(n, i), mac, vid, -1);
	if (n->dev[PPE_TEST_FOREIGN])
		ppe_test_fdb(n, n->dev[PPE_TEST_FOREIGN], mac, vid, -1);
	ppe_test_fdb(n, br, mac, vid, -1);
}

/* Addresses that are entered by hand, on any port, for the host, or elsewhere */
static void ppe_test_l2_static(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	static const u8 three[ETH_ALEN] = PPE_TEST_MAC(0x10, 3);
	struct net_device *br, *dev[4];
	unsigned int k, i, v;

	br = ppe_test_bridge(n, PPE_TEST_BR, false, false);
	dev[0] = ppe_test_net_port(n, 2);
	dev[1] = ppe_test_net_port(n, 5);
	dev[2] = ppe_test_foreign(n);
	dev[3] = br;
	for (i = 0; i < 3; i++)
		ppe_test_join(n, dev[i], br);
	ppe_test_join(n, ppe_test_net_port(n, 3), br);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, dev[0], 10, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, dev[1], 10, 0), 0);

	for (k = 0; k < 4; k++) {
		static const u16 vids[] = { 0, 1, 10 };
		static const int states[] = { NUD_NOARP, NUD_PERMANENT };

		ppe_test_filter(n, br, k & 1);
		for (v = 0; v < ARRAY_SIZE(vids); v++) {
			/* The entry goes from one device to the next. */
			for (i = 0; i < 4; i++) {
				int state = i == 3 ? NUD_PERMANENT : states[k >> 1];

				if (ppe_test_fdb(n, dev[i], ppe_test_static[0],
						 vids[v], state))
					continue;
				ppe_test_check(n, "%s has an address in VLAN %u, state %x, filtering %u",
					       dev[i]->name, vids[v], state, k & 1);
				/* It is where the station is not. */
				KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, dev[i], three,
								   vids[v], state), 0);
				ppe_test_check(n, "%s has the address of station 3 in VLAN %u, state %x, filtering %u",
					       dev[i]->name, vids[v], state, k & 1);
				ppe_test_fdb_drop(n, br, three, vids[v]);
			}
			ppe_test_filter(n, br, !(k & 1));
			ppe_test_check(n, "filtering has turned");
			ppe_test_filter(n, br, k & 1);
			ppe_test_fdb_drop(n, br, ppe_test_static[0], vids[v]);
			ppe_test_check(n, "the address in VLAN %u is gone", vids[v]);
		}
	}

	/* Entries leave with their port, and are not there when it comes back. */
	ppe_test_filter(n, br, false);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, dev[0], ppe_test_static[0], 0,
					   NUD_NOARP), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, dev[2], ppe_test_static[1], 0,
					   NUD_NOARP), 0);
	ppe_test_check(n, "two entries");
	ppe_test_join(n, dev[0], NULL);
	ppe_test_join(n, dev[2], NULL);
	ppe_test_check(n, "their ports have left");
	ppe_test_join(n, dev[0], br);
	ppe_test_join(n, dev[2], br);
	ppe_test_check(n, "they are back");
	ppe_test_net_stop(n);
}

/* A station plugs over: the next frame it sends brings its address along. */
static void ppe_test_l2_move(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	static const u8 who[ETH_ALEN] = PPE_TEST_MAC(0x30, 0);
	static const u8 at[] = { 2, 3, 0, 5, 0, 2 };
	struct net_device *br;
	unsigned int i, p, k;

	br = ppe_test_bridge(n, PPE_TEST_BR, false, false);
	ppe_test_join(n, ppe_test_net_port(n, 2), br);
	ppe_test_join(n, ppe_test_net_port(n, 3), br);
	ppe_test_join(n, ppe_test_net_port(n, 5), br);
	ppe_test_join(n, ppe_test_foreign(n), br);
	for (k = 0; k < 2; k++) {
		ppe_test_filter(n, br, k);
		for (i = 0; i < ARRAY_SIZE(at); i++) {
			n->num = 0;
			ppe_test_add_from(n, at[i], ppe_test_bcast, who, 0,
					  false, "all");
			KUNIT_EXPECT_TRUE(test, ppe_test_agree(n, "the move"));

			n->num = 0;
			for (p = 1; p < PPE_PORTS; p++)
				if (n->on & BIT(p))
					ppe_test_add(n, p, who, 0, false,
						     "the station");
			if (!ppe_test_agree(n, "a station has moved"))
				kunit_info(test, "to port %u, filtering %u\n",
					   at[i], k);
		}
	}
	ppe_test_net_stop(n);
}

/* How long an address is kept, with one timer for all bridges */
static void ppe_test_l2_ageing(struct kunit *test)
{
	/* Seconds for each bridge, and what the switch counts, in units of 8 s */
	static const struct {
		u32 t[2];
		u32 want;
	} age[] = {
		{ { 300, 300 }, 38 }, { { 16, 300 }, 2 }, { { 300, 17 }, 3 },
		{ { 1, 300 }, 1 }, { { 0, 300 }, 38 }, { { 300, 0 }, 38 },
		{ { 0, 0 }, 38 }, { { 1000000, 2000000 }, 125000 },
		{ { 100000000, 100000000 }, PPE_AGE_TIMER_MAX },
	};
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct switchdev_notifier_fdb_info info = {};
	struct net_device *br[2];
	unsigned int i, k;

	br[0] = ppe_test_bridge(n, PPE_TEST_BR, false, false);
	br[1] = ppe_test_bridge(n, PPE_TEST_BR2, false, false);
	ppe_test_join(n, ppe_test_net_port(n, 2), br[0]);
	ppe_test_join(n, ppe_test_net_port(n, 5), br[0]);
	ppe_test_join(n, ppe_test_foreign(n), br[0]);
	ppe_test_join(n, ppe_test_net_port(n, 3), br[0]);
	ppe_test_join(n, ppe_test_net_port(n, 4), br[1]);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, ppe_test_net_port(n, 5),
					   ppe_test_static[0], 0, NUD_NOARP), 0);
	for (i = 0; i < ARRAY_SIZE(age); i++) {
		for (k = 0; k < 2; k++)
			KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br[k], (struct ppe_test_attr)
							      PPE_TEST_U32(IFLA_BR_AGEING_TIME,
									   age[i].t[k] * USER_HZ)),
					0);
		ppe_test_settled(n);
		KUNIT_EXPECT_EQ_MSG(test, *ppe_model_entry(n->hw->m,
							   PPE_TBL_AGE_TIMER, 0),
				    age[i].want, "%u s and %u s", age[i].t[0],
				    age[i].t[1]);
	}

	for (k = 0; k < 2; k++)
		KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br[k], (struct ppe_test_attr)
						      PPE_TEST_U32(IFLA_BR_AGEING_TIME,
								   300 * USER_HZ)), 0);
	ppe_test_check(n, "both age in 300 s");

	/* The timer runs out twice, and the bridges forget as well. */
	ppe_model_l2_age(n->hw->m);
	ppe_model_l2_age(n->hw->m);
	rtnl_lock();
	for (i = 2; i < 6; i++)
		call_switchdev_notifiers(SWITCHDEV_FDB_FLUSH_TO_BRIDGE,
					 ppe_test_net_port(n, i), &info.info,
					 NULL);
	rtnl_unlock();
	ppe_test_settled(n);
	for (i = 0, k = 0; i < PPE_FDB_ENTRIES; i++) {
		struct ppe_fdb e;

		ppe_unpack_fdb(n->hw->m->fdb[i], &e);
		k += e.valid && e.age != PPE_FDB_AGE_STATIC;
	}
	KUNIT_EXPECT_EQ(test, k, 0);
	ppe_test_check(n, "every address has aged");

	/* A bridge that learns nothing */
	KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br[0], (struct ppe_test_attr)
					      PPE_TEST_U32(IFLA_BR_AGEING_TIME, 0)),
			0);
	msleep(20);
	ppe_model_l2_age(n->hw->m);
	ppe_model_l2_age(n->hw->m);
	ppe_test_check(n, "the first bridge keeps nothing");
	ppe_test_net_stop(n);
}

/* The states of the spanning tree, set by hand and by the kernel's own tree */

/* What a better root than any bridge here sends */
static void ppe_test_bpdu(struct ppe_test_net *n, unsigned int port, u8 cost)
{
	static const u8 to[] = { 0x01, 0x80, 0xc2, 0, 0, 0 };
	u8 from[ETH_ALEN] = PPE_TEST_MAC(0x40, port);
	u8 bpdu[] = {
		0x42, 0x42, 0x03,		/* LLC */
		0, 0, 0, 0, 0,			/* configuration, no flags */
		0, 0, 2, 0, 0, 0, 0x40, 1,	/* root */
		0, 0, 0, cost,
		0, 0, 2, 0, 0, 0, 0x40, 2,	/* sender */
		0x80, port,
		0, 0, 20, 0, 2, 0, 2, 0,	/* age, limits and delay */
	};
	struct ppe_test_sent *s = &n->sent[0];

	memset(s, 0, sizeof(*s));
	ether_addr_copy(s->data, to);
	ether_addr_copy(s->data + ETH_ALEN, from);
	put_unaligned_be16(sizeof(bpdu), s->data + 2 * ETH_ALEN);
	memcpy(s->data + ETH_HLEN, bpdu, sizeof(bpdu));
	s->len = 64;
	s->port = port;
	n->num = 1;
	ppe_test_flood(n, 1);
	ppe_test_settled(n);
}

static u8 ppe_test_stp(const struct net_device *dev)
{
	u8 state;

	rtnl_lock();
	state = br_port_get_stp_state(dev);
	rtnl_unlock();

	return state;
}

/* Each state of the kernel's tree lasts 2 s here. */
static bool ppe_test_until(struct ppe_test_net *n, const struct net_device *dev, u8 state)
{
	unsigned int i;

	for (i = 0; i < 300 && ppe_test_stp(dev) != state; i++)
		msleep(20);
	ppe_test_settled(n);

	return ppe_test_stp(dev) == state;
}

static void ppe_test_l2_stp(struct kunit *test)
{
	static const u8 states[] = {
		BR_STATE_LISTENING, BR_STATE_LEARNING, BR_STATE_FORWARDING,
		BR_STATE_LEARNING, BR_STATE_DISABLED, BR_STATE_LEARNING,
		BR_STATE_LISTENING, BR_STATE_FORWARDING, BR_STATE_DISABLED,
		BR_STATE_FORWARDING,
	};
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct net_device *br, *port;
	unsigned int i, k, p;

	br = ppe_test_bridge(n, PPE_TEST_BR, false, false);
	port = ppe_test_net_port(n, 2);
	ppe_test_join(n, port, br);
	ppe_test_join(n, ppe_test_net_port(n, 3), br);
	ppe_test_join(n, ppe_test_net_port(n, 5), br);
	ppe_test_join(n, ppe_test_foreign(n), br);
	for (k = 0; k < 2; k++) {
		ppe_test_filter(n, br, k);
		for (i = 0; i < ARRAY_SIZE(states); i++) {
			KUNIT_ASSERT_EQ(test, ppe_test_brport(n, port,
							      IFLA_BRPORT_STATE,
							      states[i]), 0);
			ppe_test_check(n, "%s is in state %u, filtering %u",
				       port->name, states[i], k);
		}
	}
	ppe_test_filter(n, br, false);

	/* The kernel's tree: 2 s of listening, 2 s of learning */
	KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
					      PPE_TEST_U32(IFLA_BR_FORWARD_DELAY,
							   2 * USER_HZ)), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
					      PPE_TEST_U32(IFLA_BR_STP_STATE, 1)),
			0);
	/* A bridge that starts lets no port forward before it has listened. */
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, br, false), 0);
	ppe_test_check(n, "the bridge is down");
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, br, true), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_stp(ppe_test_net_port(n, 2)), BR_STATE_LISTENING);
	ppe_test_check(n, "the tree listens");
	KUNIT_ASSERT_TRUE(test, ppe_test_until(n, ppe_test_net_port(n, 2),
					       BR_STATE_LEARNING));
	ppe_test_check(n, "the tree learns");
	for (p = 2; p <= 5; p++)
		if (p != 4)
			KUNIT_ASSERT_TRUE(test, ppe_test_until(n, ppe_test_net_port(n, p),
							       BR_STATE_FORWARDING));
	/* Each of them has a timer of its own. */
	KUNIT_ASSERT_TRUE(test, ppe_test_until(n, n->dev[PPE_TEST_FOREIGN], BR_STATE_FORWARDING));
	ppe_test_check(n, "the tree forwards");

	/* The root is behind two ports: one of them has to stay silent. */
	ppe_test_bpdu(n, 2, 0);
	ppe_test_bpdu(n, 3, 0);
	KUNIT_EXPECT_EQ(test, ppe_test_stp(ppe_test_net_port(n, 2)), BR_STATE_FORWARDING);
	KUNIT_EXPECT_EQ(test, ppe_test_stp(ppe_test_net_port(n, 3)), BR_STATE_BLOCKING);
	ppe_test_check(n, "a loop was cut");

	KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
					      PPE_TEST_U32(IFLA_BR_STP_STATE, 0)),
			0);
	KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
					      PPE_TEST_U32(IFLA_BR_FORWARD_DELAY, 0)),
			0);
	ppe_test_check(n, "there is no tree");
	ppe_test_net_stop(n);
}

/* Groups */

/* Have a device join group @g, or leave it: 0 by its MAC address, 4 and 6 by IP */
static int ppe_test_join_group(struct ppe_test_net *n, struct net_device *br,
			       struct net_device *dev, unsigned int kind,
			       unsigned int g, u16 vid, bool join)
{
	/* The bridge itself joins groups of IP for as long as it is asked to. */
	int state = !join ? -1 : dev == br && kind ? 0 : MDB_PERMANENT;
	struct in6_addr ip6 = ppe_test_ip6(g);

	if (kind == 6)
		return ppe_test_mdb6(n, br, dev, &ip6, vid, state);

	return ppe_test_mdb(n, br, dev, kind ? NULL : ppe_test_group[g],
			    ppe_test_ip4(g), vid, state);
}

static void ppe_test_l2_groups(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	static const unsigned int kinds[] = { 0, 4, 6 };
	struct net_device *br, *dev[4];
	unsigned int k, i, g, t, o;

	br = ppe_test_bridge(n, PPE_TEST_BR, false, true);
	dev[0] = ppe_test_net_port(n, 2);
	dev[1] = ppe_test_net_port(n, 5);
	dev[2] = ppe_test_foreign(n);
	dev[3] = br;
	for (i = 0; i < 3; i++)
		ppe_test_join(n, dev[i], br);
	ppe_test_join(n, ppe_test_net_port(n, 3), br);
	for (i = 0; i < 4; i++)
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, dev[i], 10, 0), 0);
	ppe_test_check(n, "a bridge that snoops");

	for (k = 0; k < 2; k++) {
		ppe_test_filter(n, br, k);
		for (t = 0; t < ARRAY_SIZE(kinds); t++) {
			u16 vid = k ? 10 : 0;

			/* All join, one by one, and leave, the first one first. */
			for (o = 0; o < 2; o++)
				for (i = 0; i < 4; i++) {
					int ret;

					/* The host only joins groups of IP. */
					if (dev[i] == br && !kinds[t])
						continue;
					ret = ppe_test_join_group(n, br, dev[i], kinds[t], 0,
								  vid, !o);

					KUNIT_EXPECT_EQ_MSG(test, ret, 0, "%s: %s",
							    dev[i]->name, n->why);
					ppe_test_check(n, "%s %s group 0 of kind %u, filtering %u",
						       dev[i]->name,
						       o ? "leaves" : "joins",
						       kinds[t], k);
				}
		}
	}

	/* Snooping goes and comes back while groups are joined. */
	ppe_test_filter(n, br, false);
	for (t = 0; t < ARRAY_SIZE(kinds); t++)
		for (g = 0; g < 2; g++)
			KUNIT_ASSERT_EQ(test, ppe_test_join_group(n, br, dev[g], kinds[t], g,
								  0, true), 0);
	ppe_test_check(n, "two ports have joined");
	for (i = 0; i < 2; i++) {
		KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
						      PPE_TEST_U8(IFLA_BR_MCAST_SNOOPING, i)),
				0);
		ppe_test_check(n, "snooping is %u", i);
	}

	/* If nobody asks who wants a group, its members may not be all. */
	for (i = 0; i < 2; i++) {
		KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
						      PPE_TEST_U8(IFLA_BR_MCAST_QUERIER, i)),
				0);
		ppe_test_check(n, "%s asks for groups", i ? "the bridge" : "nobody");
	}

	/* A router gets every group. */
	for (i = 0; i < 4; i++) {
		static const u8 router[] = { MDB_RTR_TYPE_PERM, MDB_RTR_TYPE_DISABLED };

		for (o = 0; o < 2; o++) {
			if (dev[i] == br)
				KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
						PPE_TEST_U8(IFLA_BR_MCAST_ROUTER, router[o])), 0);
			else
				KUNIT_ASSERT_EQ(test, ppe_test_brport(n, dev[i],
								      IFLA_BRPORT_MULTICAST_ROUTER,
								      router[o]), 0);
			ppe_test_check(n, "%s is %sa router", dev[i]->name,
				       o ? "not " : "");
		}
	}

	/* A port comes late, and one leaves with what it has joined. */
	ppe_test_join(n, ppe_test_net_port(n, 4), br);
	ppe_test_check(n, "a port has come");
	ppe_test_join(n, dev[0], NULL);
	ppe_test_check(n, "a member has left");
	ppe_test_net_stop(n);
}

/* Joining for real: messages from hosts and routers behind the ports */

static void ppe_test_igmp(struct ppe_test_net *n, unsigned int port, u8 type,
			  __be32 group)
{
	__be32 dst = type == IGMP_HOST_MEMBERSHIP_QUERY ? htonl(INADDR_ALLHOSTS_GROUP) :
		     type == IGMP_HOST_LEAVE_MESSAGE ? htonl(INADDR_ALLRTRS_GROUP) :
						       group;
	u8 from[ETH_ALEN] = PPE_TEST_MAC(0x10, port), to[ETH_ALEN];
	struct igmphdr *ih;

	n->num = 0;
	ip_eth_mc_map(dst, to);
	ih = ppe_test_begin(n, port, to, from, 0, ETH_P_IP);
	ih = ppe_test_put_ip4(ih, htonl(0x0a000001 + port), dst, IPPROTO_IGMP,
			      sizeof(*ih));
	*ih = (struct igmphdr) { .type = type, .group = group };
	if (type == IGMP_HOST_MEMBERSHIP_QUERY)
		ih->code = 1;	/* in 0.1 s */
	ih->csum = ip_compute_csum(ih, sizeof(*ih));
	n->sent[0].len = 64;
	n->num = 1;
	ppe_test_flood(n, 1);
}

static void ppe_test_mld(struct ppe_test_net *n, unsigned int port, u8 type,
			 const struct in6_addr *group)
{
	static const u8 alert[] = { IPPROTO_ICMPV6, 0, 5, 2, 0, 0, 1, 0 };
	const struct in6_addr src = { .in6_u.u6_addr8 = { 0xfe, 0x80, [15] = port } };
	const struct in6_addr nodes = IN6ADDR_LINKLOCAL_ALLNODES_INIT;
	const struct in6_addr routers = IN6ADDR_LINKLOCAL_ALLROUTERS_INIT;
	const struct in6_addr *dst = type == ICMPV6_MGM_QUERY ? &nodes :
				     type == ICMPV6_MGM_REDUCTION ? &routers : group;
	u8 from[ETH_ALEN] = PPE_TEST_MAC(0x10, port), to[ETH_ALEN];
	struct mld_msg *mld;
	void *d;

	n->num = 0;
	ipv6_eth_mc_map(dst, to);
	d = ppe_test_begin(n, port, to, from, 0, ETH_P_IPV6);
	d = ppe_test_put_ip6(d, &src, dst, IPPROTO_HOPOPTS,
			     sizeof(alert) + sizeof(*mld));
	memcpy(d, alert, sizeof(alert));
	mld = d + sizeof(alert);
	*mld = (struct mld_msg) { .mld_type = type, .mld_mca = *group };
	if (type == ICMPV6_MGM_QUERY)
		mld->mld_maxdelay = htons(10);
	mld->mld_cksum = csum_ipv6_magic(&src, dst, sizeof(*mld), IPPROTO_ICMPV6,
					 csum_partial(mld, sizeof(*mld), 0));
	n->sent[0].len = 14 + 40 + sizeof(alert) + sizeof(*mld);
	static_assert(sizeof(n->sent[0].data) >= 14 + 40 + sizeof(alert) + sizeof(*mld));
	n->num = 1;
	ppe_test_flood(n, 1);
}

/* How often other ports than @port are members of the two groups */
static unsigned int ppe_test_members(struct ppe_test_net *n, unsigned int port, __be32 g4,
				     const struct in6_addr *g6)
{
	struct br_ip_list *e, *tmp;
	unsigned int num = 0;
	LIST_HEAD(groups);

	br_multicast_list_adjacent(ppe_test_net_port(n, port), &groups);
	list_for_each_entry_safe(e, tmp, &groups, list) {
		if (e->addr.proto == htons(ETH_P_IP))
			num += e->addr.dst.ip4 == g4;
#if IS_ENABLED(CONFIG_IPV6)
		else
			num += ipv6_addr_equal(&e->addr.dst.ip6, g6);
#endif
		kfree(e);
	}

	return num;
}

static bool ppe_test_asked(struct ppe_test_net *n, unsigned int port)
{
	struct net_device *dev = ppe_test_net_port(n, port);
	bool ret;

	rtnl_lock();
	ret = br_multicast_has_querier_anywhere(dev, ETH_P_IP) &&
	      br_multicast_has_querier_anywhere(dev, ETH_P_IPV6);
	rtnl_unlock();

	return ret;
}

static void ppe_test_l2_igmp(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct in6_addr g6 = ppe_test_ip6(0), any = {};
	__be32 g4 = ppe_test_ip4(0);
	struct net_device *br, *dev;
	unsigned int p;

	br = ppe_test_bridge(n, PPE_TEST_BR, false, true);
	for (p = 2; p <= 5; p++) {
		ppe_test_join(n, ppe_test_net_port(n, p), br);
		KUNIT_ASSERT_EQ(test, ppe_test_brport(n, ppe_test_net_port(n, p),
						      IFLA_BRPORT_FAST_LEAVE, 1), 0);
	}
	ppe_test_join(n, ppe_test_foreign(n), br);
	ppe_test_check(n, "nobody has joined");

	/*
	 * A router behind port 5 asks. It gets everything from now on. The bridge
	 * waits for the answers before it believes that it knows all members.
	 */
	ppe_test_mld(n, 5, ICMPV6_MGM_QUERY, &any);
	dev = ppe_test_net_port(n, 4);
	KUNIT_ASSERT_TRUE(test,
			  ppe_test_wait(br_multicast_has_router_adjacent(dev, ETH_P_IPV6)));
	/* One that joins now learns that from the bridge. */
	ppe_test_join(n, dev, NULL);
	ppe_test_join(n, dev, br);
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, dev, IFLA_BRPORT_FAST_LEAVE, 1), 0);
	ppe_test_links(n);
	ppe_test_check(n, "a router of IPv6 is behind port 5");
	ppe_test_igmp(n, 5, IGMP_HOST_MEMBERSHIP_QUERY, 0);
	KUNIT_ASSERT_TRUE(test, ppe_test_wait(ppe_test_asked(n, 2)));
	ppe_test_check(n, "a router is behind port 5");

	for (p = 2; p <= 3; p++) {
		ppe_test_igmp(n, p, IGMPV2_HOST_MEMBERSHIP_REPORT, g4);
		ppe_test_mld(n, p, ICMPV6_MGM_REPORT, &g6);
		ppe_test_check(n, "port %u has joined", p);
		KUNIT_EXPECT_EQ(test, ppe_test_members(n, 4, g4, &g6), 2 * (p - 1));
	}
	for (p = 2; p <= 3; p++) {
		ppe_test_igmp(n, p, IGMP_HOST_LEAVE_MESSAGE, g4);
		ppe_test_mld(n, p, ICMPV6_MGM_REDUCTION, &g6);
		ppe_test_check(n, "port %u has left", p);
		KUNIT_EXPECT_EQ(test, ppe_test_members(n, 4, g4, &g6), 2 * (3 - p));
	}

	/* The bridge itself is told not to route, and then that it does. */
	for (p = 0; p < 2; p++) {
		static const u8 router[] = { MDB_RTR_TYPE_DISABLED, MDB_RTR_TYPE_PERM };

		KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
						      PPE_TEST_U8(IFLA_BR_MCAST_ROUTER,
								  router[p])), 0);
		ppe_test_check(n, "the bridge is %sa router", p ? "" : "not ");
	}
	ppe_test_net_stop(n);
}

/* Bonds */

/* Where a frame to an address that was entered goes, -1 if it was not entered */
static int ppe_test_entered(struct ppe_test_net *n, const u8 *mac)
{
	unsigned int i;

	for (i = 0; i < PPE_FDB_ENTRIES; i++) {
		struct ppe_fdb e;

		ppe_unpack_fdb(n->hw->m->fdb[i], &e);
		if (e.valid && e.age == PPE_FDB_AGE_STATIC &&
		    e.mac == ether_addr_to_u64(mac))
			return e.dst;
	}

	return -1;
}

/*
 * What the bridge has learned at a bond is behind the host until the bond has ports of
 * the switch only.
 */
static void ppe_test_l2_bond_late(struct kunit *test)
{
	static const u8 mac[ETH_ALEN] = PPE_TEST_MAC(0x10, 0);
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct net_device *br, *bond, *foreign = ppe_test_foreign(n);
	unsigned int k, lane;

	for (k = 0; k < 2; k++) {
		br = ppe_test_bridge(n, PPE_TEST_BR, k, false);
		ppe_test_join(n, ppe_test_net_port(n, 3), br);
		bond = ppe_test_bond(n, PPE_TEST_BOND, BOND_MODE_XOR,
				     BOND_XMIT_POLICY_LAYER2);
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, foreign, bond), 0);
		ppe_test_join(n, bond, br);
		/* ppe_test_l2_bond() says why the bond is not the newest port. */
		ppe_test_join(n, ppe_test_net_port(n, 5), br);
		ppe_test_links(n);
		n->num = 0;
		ppe_test_add(n, 0, ppe_test_bcast, 0, false, "all");
		ppe_test_flood(n, 0);
		ppe_test_settled(n);
		/* It is a device without a parent, and those get no number. */
		lane = ppe_test_lane_number(n, bond);
		KUNIT_EXPECT_EQ(test, lane, 0);
		KUNIT_EXPECT_EQ(test, ppe_test_entered(n, mac), lane);
		KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, bond, ppe_test_static[0], 0,
						   NUD_NOARP), 0);
		ppe_test_settled(n);
		KUNIT_EXPECT_EQ(test, ppe_test_entered(n, ppe_test_static[0]), lane);

		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 2),
						       bond), 0);
		ppe_test_settled(n);
		KUNIT_EXPECT_EQ(test, ppe_test_lane_number(n, bond), 0);
		/* The kernel may choose the other port. */
		KUNIT_EXPECT_EQ(test, ppe_test_entered(n, mac), PPE_PORT_CPU);
		KUNIT_EXPECT_EQ(test, ppe_test_entered(n, ppe_test_static[0]),
				PPE_PORT_CPU);
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, foreign, NULL), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 2),
						       NULL), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 2),
						       bond), 0);
		ppe_test_settled(n);
		KUNIT_EXPECT_EQ(test, ppe_test_entered(n, mac), -1);
		KUNIT_EXPECT_GE(test, ppe_test_entered(n, ppe_test_static[0]), 32);

		/* The station is behind the new port now. */
		n->num = 0;
		ppe_test_add_from(n, 2, ppe_test_bcast, mac, 0, false, "all");
		ppe_test_flood(n, 1);
		ppe_test_flood(n, 0);
		ppe_test_check(n, "the bond has a port, filtering %u", k);

		/* With a port of another device it is the kernel's again. */
		KUNIT_EXPECT_TRUE(test, ppe_test_offloads(n, bond));
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, foreign, bond), 0);
		ppe_test_settled(n);
		KUNIT_EXPECT_FALSE(test, ppe_test_offloads(n, bond));
		KUNIT_EXPECT_EQ(test, ppe_test_entered(n, ppe_test_static[0]), PPE_PORT_CPU);
		ppe_test_link_del(n, PPE_TEST_BOND);
		KUNIT_ASSERT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, 2),
						      true), 0);
		ppe_test_links(n);
		ppe_test_link_del(n, PPE_TEST_BR);
	}
	ppe_test_net_stop(n);
}

static void ppe_test_l2_bond(struct kunit *test)
{
	static const struct {
		u8 mode, hash;
	} kind[] = {
		{ BOND_MODE_ACTIVEBACKUP }, { BOND_MODE_XOR, BOND_XMIT_POLICY_LAYER2 },
		{ BOND_MODE_XOR, BOND_XMIT_POLICY_LAYER23 },
		{ BOND_MODE_XOR, BOND_XMIT_POLICY_LAYER34 },
		/* What the switch has no equivalent for */
		{ BOND_MODE_ROUNDROBIN }, { BOND_MODE_XOR, BOND_XMIT_POLICY_ENCAP23 },
	};
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct net_device *br, *bond, *a, *b;
	unsigned int i, k;

	a = ppe_test_net_port(n, 2);
	b = ppe_test_net_port(n, 5);
	for (i = 0; i < ARRAY_SIZE(kind); i++) {
		br = ppe_test_bridge(n, PPE_TEST_BR, i & 1, false);
		ppe_test_join(n, ppe_test_net_port(n, 3), br);
		ppe_test_join(n, ppe_test_net_port(n, 4), br);
		bond = ppe_test_bond(n, PPE_TEST_BOND, kind[i].mode, kind[i].hash);
		for (k = 0; k < 2; k++) {
			/*
			 * The bond joins the bridge last, or first. Then another
			 * port has to come after it: the kernel would take the
			 * newest port of the bridge for one that no switch
			 * forwards for, and send every frame a second time.
			 */
			if (k) {
				ppe_test_join(n, bond, br);
				ppe_test_join(n, ppe_test_net_port(n, 4), NULL);
				ppe_test_join(n, ppe_test_net_port(n, 4), br);
			}
			KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, a, bond), 0);
			ppe_test_check(n, "bond %u, order %u: a port", i, k);
			KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, b, bond), 0);
			ppe_test_check(n, "bond %u, order %u: two ports", i, k);
			if (!k)
				ppe_test_join(n, bond, br);
			ppe_test_links(n);
			ppe_test_check(n, "bond %u, order %u: in the bridge", i, k);

			/* An address behind a bond is behind all of its ports. */
			KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, bond, ppe_test_static[0],
							   0, NUD_NOARP), 0);
			ppe_test_check(n, "bond %u, order %u: an address", i, k);
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, bond, 10, 0), 0);
			ppe_test_check(n, "bond %u, order %u: a VLAN", i, k);

			ppe_test_net_link(n, 2, false);
			KUNIT_ASSERT_TRUE(test, ppe_test_wait(!ppe_test_bond_has(a)));
			ppe_test_links(n);
			ppe_test_check(n, "bond %u, order %u: a link is down", i, k);
			ppe_test_net_link(n, 2, true);
			ppe_test_links(n);
			ppe_test_check(n, "bond %u, order %u: it is back", i, k);

			KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, k ? a : b, NULL), 0);
			ppe_test_check(n, "bond %u, order %u: one port has left", i, k);
			if (k)
				ppe_test_join(n, bond, NULL);
			KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, k ? b : a, NULL), 0);
			ppe_test_check(n, "bond %u, order %u: both have left", i, k);
			if (!k)
				ppe_test_join(n, bond, NULL);
		}

		/* The bond goes with its ports, and with its place in the bridge. */
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, a, bond), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, b, bond), 0);
		ppe_test_join(n, bond, br);
		ppe_test_link_del(n, PPE_TEST_BOND);
		KUNIT_ASSERT_EQ(test, ppe_test_updown(n, a, true), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_updown(n, b, true), 0);
		ppe_test_links(n);
		ppe_test_check(n, "bond %u is gone", i);
		ppe_test_link_del(n, PPE_TEST_BR);
	}
	ppe_test_net_stop(n);
}

/* Interfaces for a VLAN of a port, which take it from the port's bridge */
static void ppe_test_l2_iface(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct ppe_test_attr vid10 = ppe_test_vid(10), vid20 = ppe_test_vid(20);
	const struct ppe_test_attr ad[] = {
		vid10, PPE_TEST_U16(IFLA_VLAN_PROTOCOL, htons(ETH_P_8021AD)),
	};
	struct net_device *br, *a, *b, *bond;
	unsigned int k;

	a = ppe_test_net_port(n, 2);
	b = ppe_test_net_port(n, 5);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER, "vlan", &vid10,
						1, a), 0);
	ppe_test_check(n, "port 2 has an interface");
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER2, "vlan", &vid10,
						1, b), 0);
	ppe_test_check(n, "port 5 has one for the same VLAN");

	for (k = 0; k < 2; k++) {
		br = ppe_test_bridge(n, PPE_TEST_BR, k, false);
		ppe_test_join(n, a, br);
		ppe_test_join(n, b, br);
		ppe_test_join(n, ppe_test_net_port(n, 3), br);
		ppe_test_check(n, "both are in a bridge, filtering %u", k);

		/* The bridge cannot have the VLAN too, only on other ports. */
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, 3), 10, 0), 0);
		ppe_test_check(n, "another port has the VLAN in the bridge");
		if (k) {
			KUNIT_EXPECT_EQ(test, ppe_test_vlan(n, a, 10, 0), -EBUSY);
			KUNIT_EXPECT_STREQ(test, n->why,
					   KBUILD_MODNAME ": the port has an interface for this VLAN");
			ppe_test_check(n, "the bridge was refused the VLAN");
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, a, 20, 0), 0);
			ppe_test_link_del(n, PPE_TEST_UPPER);
			KUNIT_EXPECT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER, "vlan",
								&vid20, 1, a), -EBUSY);
			ppe_test_check(n, "the interface was refused");
			KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER, "vlan",
								&vid10, 1, a), 0);
			ppe_test_check(n, "it is back");
		} else {
			/* Only a bridge that filters looks at VLANs. */
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, a, 10, 0), 0);
			ppe_test_check(n, "the bridge has the VLAN, but does not filter");
			KUNIT_EXPECT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
					PPE_TEST_U8(IFLA_BR_VLAN_FILTERING, 1)), -EBUSY);
			ppe_test_check(n, "it was refused to filter");
		}
		ppe_test_link_del(n, PPE_TEST_BR);
		ppe_test_check(n, "the bridge is gone");
	}

	/* An interface on a bond is one on each of its ports. */
	ppe_test_link_del(n, PPE_TEST_UPPER);
	ppe_test_link_del(n, PPE_TEST_UPPER2);
	bond = ppe_test_bond(n, PPE_TEST_BOND, BOND_MODE_ACTIVEBACKUP, 0);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER, "vlan", &vid20,
						1, bond), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, a, bond), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, b, bond), 0);
	ppe_test_check(n, "a bond has an interface");
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, a, NULL), 0);
	ppe_test_check(n, "a port has left the bond");
	ppe_test_link_del(n, PPE_TEST_UPPER);
	ppe_test_link_del(n, PPE_TEST_BOND);
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, b, true), 0);
	ppe_test_links(n);

	/* One for a tag of 802.1ad is no VLAN of the bridge. */
	for (k = 0; k < 2; k++) {
		br = ppe_test_bridge(n, PPE_TEST_BR, k, false);
		ppe_test_join(n, a, br);
		ppe_test_join(n, b, br);
		ppe_test_join(n, ppe_test_net_port(n, 3), br);
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER, "vlan",
							ad, ARRAY_SIZE(ad), a), 0);
		ppe_test_check(n, "port 2 has one for 802.1ad, filtering %u", k);
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, a, 10, 0), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, b, 10, 0), 0);
		ppe_test_check(n, "the bridge has the same number, filtering %u", k);
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER2, "vlan",
							&vid20, 1, a), 0);
		ppe_test_check(n, "port 2 has one of each, filtering %u", k);
		ppe_test_link_del(n, PPE_TEST_UPPER);
		ppe_test_check(n, "the one for 802.1ad is gone, filtering %u", k);
		ppe_test_link_del(n, PPE_TEST_UPPER2);
		ppe_test_link_del(n, PPE_TEST_BR);
	}
	ppe_test_net_stop(n);
}

/* What the switch cannot do is refused, or left to the kernel, and changes nothing. */
static void ppe_test_l2_refused(struct kunit *test)
{
	/* The bridge does not tell anybody of IFLA_BRPORT_PROXYARP. */
	static const u16 soft[] = {
		IFLA_BRPORT_MODE, IFLA_BRPORT_VLAN_TUNNEL,
		IFLA_BRPORT_NEIGH_SUPPRESS, IFLA_BRPORT_MCAST_TO_UCAST,
	};
	static const u16 alone[] = {
		IFLA_BRPORT_MODE, IFLA_BRPORT_MCAST_TO_UCAST,
		IFLA_BRPORT_PROXYARP, IFLA_BRPORT_PROXYARP_WIFI,
		IFLA_BRPORT_NEIGH_SUPPRESS, IFLA_BRPORT_NEIGH_VLAN_SUPPRESS,
	};
	/* The value and, in the upper half, what of it is meant */
	const struct ppe_test_attr mst[] = {
		PPE_TEST_U64(IFLA_BR_MULTI_BOOLOPT, BIT_ULL(BR_BOOLOPT_MST_ENABLE) |
			     BIT_ULL(BR_BOOLOPT_MST_ENABLE + 32)),
		PPE_TEST_U64(IFLA_BR_MULTI_BOOLOPT, BIT_ULL(BR_BOOLOPT_MST_ENABLE + 32)),
	};
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct net_device *br, *a, *b, *bond[3];
	unsigned int i;

	a = ppe_test_net_port(n, 2);
	b = ppe_test_net_port(n, 3);
	br = ppe_test_bridge(n, PPE_TEST_BR, true, false);
	ppe_test_join(n, a, br);
	ppe_test_join(n, b, br);
	ppe_test_join(n, ppe_test_net_port(n, 5), br);
	ppe_test_check(n, "the start");

	for (i = 0; i < 2 * ARRAY_SIZE(soft); i++) {
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_brport(n, a, soft[i / 2], !(i & 1)),
				    0, "option %u: %s", soft[i / 2], n->why);
		/* The bridge does not tell the switch of this one. */
		if (soft[i / 2] == IFLA_BRPORT_NEIGH_SUPPRESS)
			schedule_work(&n->hw->ppe->l2->work);
		ppe_test_settled(n);
		/* Tunnels are for ports that have some. */
		KUNIT_EXPECT_EQ_MSG(test, !!((struct ppe_port *)netdev_priv(a))->l2.br,
				    i & 1 || soft[i / 2] == IFLA_BRPORT_VLAN_TUNNEL,
				    "option %u", soft[i / 2]);
		ppe_test_check(n, "option %u is %s", soft[i / 2],
			       i & 1 ? "off" : "on");
	}
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
						      PPE_TEST_U16(IFLA_BR_VLAN_PROTOCOL,
								   htons(i ? ETH_P_8021Q :
									     ETH_P_8021AD))),
				0);
		ppe_test_check(n, "the bridge filters 802.1%s", i ? "Q" : "ad");
	}
	/* Filtering decides whether the protocol matters. */
	ppe_test_filter(n, br, false);
	KUNIT_EXPECT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
					      PPE_TEST_U16(IFLA_BR_VLAN_PROTOCOL,
							   htons(ETH_P_8021AD))), 0);
	ppe_test_check(n, "the bridge would filter 802.1ad");
	ppe_test_filter(n, br, true);
	ppe_test_check(n, "it does");
	ppe_test_filter(n, br, false);
	ppe_test_check(n, "it does not any more");
	KUNIT_EXPECT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
					      PPE_TEST_U16(IFLA_BR_VLAN_PROTOCOL,
							   htons(ETH_P_8021Q))), 0);
	ppe_test_filter(n, br, true);

	/* Several trees are for a bridge without VLANs so far. */
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, a, 1, -1), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, b, 1, -1), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, 5), 1, -1), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, br, 1, -1), 0);
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, ppe_test_br_set(n, br, mst[i]), 0);
		ppe_test_check(n, "several trees are %s", i ? "off" : "on");
	}
	ppe_test_link_del(n, PPE_TEST_BR);

	/*
	 * An option that a bond has before it gets a port of the switch: the
	 * port stays with the kernel.
	 */
	for (i = 0; i < ARRAY_SIZE(alone); i++) {
		br = ppe_test_bridge(n, PPE_TEST_BR, i & 1, false);
		ppe_test_join(n, b, br);
		ppe_test_join(n, ppe_test_net_port(n, 5), br);
		bond[0] = ppe_test_bond(n, PPE_TEST_BOND, BOND_MODE_ACTIVEBACKUP, 0);
		ppe_test_join(n, bond[0], br);
		KUNIT_ASSERT_EQ(test, ppe_test_brport(n, bond[0], alone[i], 1), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, a, bond[0]), 0);
		KUNIT_EXPECT_NULL_MSG(test, ((struct ppe_port *)netdev_priv(a))->l2.br,
				      "option %u", alone[i]);
		ppe_test_check(n, "the bond has option %u", alone[i]);
		KUNIT_ASSERT_EQ(test, ppe_test_brport(n, bond[0], alone[i], 0), 0);
		schedule_work(&n->hw->ppe->l2->work);
		ppe_test_settled(n);
		KUNIT_EXPECT_NOT_NULL_MSG(test, ((struct ppe_port *)netdev_priv(a))->l2.br,
					  "option %u", alone[i]);
		ppe_test_check(n, "the bond has option %u no more", alone[i]);
		ppe_test_link_del(n, PPE_TEST_BOND);
		KUNIT_ASSERT_EQ(test, ppe_test_updown(n, a, true), 0);
		ppe_test_links(n);
		ppe_test_check(n, "the bond with option %u is gone", alone[i]);
		ppe_test_link_del(n, PPE_TEST_BR);
	}

	/* A bridge that has one of these from the start: the kernel forwards. */
	br = ppe_test_bridge(n, PPE_TEST_BR, false, false);
	KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
					      PPE_TEST_U16(IFLA_BR_VLAN_PROTOCOL,
							   htons(ETH_P_8021AD))), 0);
	ppe_test_filter(n, br, true);
	ppe_test_join(n, a, br);
	ppe_test_join(n, b, br);
	KUNIT_EXPECT_EQ(test, ppe_res_used(n->hw->ppe, PPE_RES_VSI),
			n->hw->soc->gmacs + PPE_TEST_AGAIN);
	ppe_test_check(n, "a bridge for 802.1ad");
	ppe_test_link_del(n, PPE_TEST_BR);

	/* Two bonds have room, and two policies do not go together. */
	bond[0] = ppe_test_bond(n, PPE_TEST_BOND, BOND_MODE_XOR,
				BOND_XMIT_POLICY_LAYER2);
	bond[1] = ppe_test_bond(n, PPE_TEST_BOND2, BOND_MODE_XOR,
				BOND_XMIT_POLICY_LAYER34);
	bond[2] = ppe_test_bond(n, PPE_TEST_UPPER, BOND_MODE_ACTIVEBACKUP, 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, a, bond[0]), 0);
	KUNIT_EXPECT_PTR_EQ(test, n->hw->ppe->l2->lags[0].dev, bond[0]);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, b, bond[1]), 0);
	KUNIT_EXPECT_NULL(test, n->hw->ppe->l2->lags[1].dev);
	ppe_test_check(n, "two policies");
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 5), bond[2]), 0);
	KUNIT_EXPECT_PTR_EQ(test, n->hw->ppe->l2->lags[1].dev, bond[2]);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, b, NULL), 0);
	ppe_test_check(n, "two bonds");
	ppe_test_net_stop(n);
}

/* Any order of anything */

static u32 ppe_test_dice(struct rnd_state *rnd, u32 sides)
{
	return prandom_u32_state(rnd) % sides;
}

static struct net_device *ppe_test_master_of(struct net_device *dev)
{
	struct net_device *up;

	rtnl_lock();
	up = netdev_master_upper_dev_get(dev);
	rtnl_unlock();

	return up;
}

/* A port, the bond, or the device that is not the switch's */
static struct net_device *ppe_test_any(struct ppe_test_net *n,
				       struct rnd_state *rnd)
{
	unsigned int i = ppe_test_dice(rnd, 7);
	struct net_device *dev;

	if (!i)
		return n->dev[PPE_TEST_FOREIGN];
	if (i == 6)
		return n->dev[PPE_TEST_BOND];
	dev = ppe_test_net_port(n, i);

	return netif_is_lag_port(dev) ? ppe_test_master_of(dev) : dev;
}

/* Do one thing. What is refused has to change nothing. */
static int ppe_test_step(struct ppe_test_net *n, struct rnd_state *rnd,
			 char *what, size_t len)
{
	static const int vlan[] = {
		0, BRIDGE_VLAN_INFO_UNTAGGED, BRIDGE_VLAN_INFO_PVID,
		BRIDGE_VLAN_INFO_PVID | BRIDGE_VLAN_INFO_UNTAGGED, -1, -1,
	};
	static const unsigned int kinds[] = { 0, 4, 6 };
	static const u32 age[] = { 300, 16, 0 };
	struct net_device *br = n->dev[PPE_TEST_BR + ppe_test_dice(rnd, 2)];
	struct net_device *dev = ppe_test_any(n, rnd), *up;
	unsigned int i = ppe_test_dice(rnd, 6), k = ppe_test_dice(rnd, 3);
	u16 vid = ppe_test_vids[ppe_test_dice(rnd, 3)];
	u8 on = ppe_test_dice(rnd, 2);
	struct ppe_test_attr attr, vlan_attr[2];

	switch (ppe_test_dice(rnd, 25)) {
	case 0 ... 3:
		up = i > 1 ? br : NULL;
		snprintf(what, len, "%s into %s", dev->name, up ? up->name : "none");
		return ppe_test_master(n, dev, up);
	case 4 ... 7:
		snprintf(what, len, "%s VLAN %u as %d", dev->name, vid, vlan[i]);
		return ppe_test_vlan(n, dev, vid, vlan[i]);
	case 8:
		snprintf(what, len, "%s VLAN %u as %d", br->name, vid, -on);
		return ppe_test_vlan(n, br, vid, -on);
	case 9:
	case 10:
		snprintf(what, len, "%s filters %u", br->name, on);
		attr = (struct ppe_test_attr)PPE_TEST_U8(IFLA_BR_VLAN_FILTERING, on);
		return ppe_test_br_set(n, br, attr);
	case 11 ... 13:
		snprintf(what, len, "%s %s %u", dev->name, ppe_test_flags[i].name, on);
		return ppe_test_brport(n, dev, ppe_test_flags[i].attr, on);
	case 14:
		/*
		 * The switch takes nothing from a port that is stopped, the kernel
		 * hands frames to its VLAN interface.
		 */
		if (n->dev[PPE_TEST_UPPER])
			i = BR_STATE_FORWARDING;
		snprintf(what, len, "%s state %u", dev->name, i % 4);
		return ppe_test_brport(n, dev, IFLA_BRPORT_STATE, i % 4);
	case 15:
	case 16:
		vid = on ? vid : 0;
		snprintf(what, len, "%s static %u VLAN %u kind %u", dev->name, k & 1,
			 vid, i % 3);
		return ppe_test_fdb(n, dev, ppe_test_static[k & 1], vid,
				    i % 3 == 0 ? NUD_NOARP :
				    i % 3 == 1 ? NUD_PERMANENT : -1);
	case 17 ... 19:
		up = ppe_test_master_of(dev);
		if (!up || !netif_is_bridge_master(up))
			up = br;
		vid = i & 1 ? vid : 0;
		snprintf(what, len, "%s group %u kind %u VLAN %u: %u",
			 i > 3 ? up->name : dev->name, on, kinds[k], vid, i & 2);
		return ppe_test_join_group(n, up, i > 3 ? up : dev, kinds[k], on, vid,
					   i & 2);
	case 20:
		snprintf(what, len, "%s router %u", dev->name, k);
		return ppe_test_brport(n, dev, IFLA_BRPORT_MULTICAST_ROUTER, k);
	case 21:
		snprintf(what, len, "%s snoops %u, keeps addresses for %u s",
			 br->name, on, age[k]);
		attr = (struct ppe_test_attr)PPE_TEST_U32(IFLA_BR_AGEING_TIME,
							  age[k] * USER_HZ);
		KUNIT_EXPECT_EQ(n->test, ppe_test_br_set(n, br, attr), 0);
		attr = (struct ppe_test_attr)PPE_TEST_U8(IFLA_BR_MCAST_SNOOPING, on);
		return ppe_test_br_set(n, br, attr);
	case 22:
		i = 2 + ppe_test_dice(rnd, 4);
		dev = ppe_test_net_port(n, i);
		up = netif_is_lag_port(dev) ? NULL : n->dev[PPE_TEST_BOND];
		snprintf(what, len, "%s into %s", dev->name, up ? up->name : "none");
		return ppe_test_enslave(n, dev, up);
	case 23:
		if (n->dev[PPE_TEST_UPPER]) {
			snprintf(what, len, "no interface");
			ppe_test_link_del(n, PPE_TEST_UPPER);
			return 0;
		}
		snprintf(what, len, "%s has an interface for %u of %x", dev->name,
			 vid, on ? ETH_P_8021AD : ETH_P_8021Q);
		vlan_attr[0] = ppe_test_vid(vid);
		vlan_attr[1] = (struct ppe_test_attr)
			PPE_TEST_U16(IFLA_VLAN_PROTOCOL,
				     htons(on ? ETH_P_8021AD : ETH_P_8021Q));
		ppe_test_brport(n, dev, IFLA_BRPORT_STATE, BR_STATE_FORWARDING);
		return ppe_test_link_add(n, PPE_TEST_UPPER, "vlan", vlan_attr, 2,
					 dev);
	default:
		/* Port 1 and 4 have no cable that can be pulled quickly. */
		i = k < 2 ? 2 + k : 5;
		on = !(n->on & BIT(i));
		snprintf(what, len, "port %u link %u", i, on);
		ppe_test_net_link(n, i, on);
		if (!on)
			KUNIT_EXPECT_TRUE(n->test,
					  ppe_test_wait(!netif_oper_up(ppe_test_net_port(n, i))));
		return 0;
	}
}

/* A longer run: qcom_ppe_v1.ppe_test_steps=250 on the command line of the kernel */
static unsigned int ppe_test_steps = 60;
module_param(ppe_test_steps, uint, 0444);

static void ppe_test_steps_run(struct kunit *test, u64 seed)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	unsigned int i, k, refused = 0;
	struct rnd_state rnd;
	char what[64], (*hist)[80];
	int ret;

	ppe_test_random(&rnd, seed);
	ppe_test_foreign(n);
	ppe_test_bridge(n, PPE_TEST_BR, false, true);
	ppe_test_bridge(n, PPE_TEST_BR2, true, true);
	ppe_test_bond(n, PPE_TEST_BOND, seed & 1 ? BOND_MODE_XOR :
					  BOND_MODE_ACTIVEBACKUP,
		      BOND_XMIT_POLICY_LAYER2);
	hist = kunit_kcalloc(test, ppe_test_steps, sizeof(*hist), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hist);
	for (i = 0; i < ppe_test_steps && test->status != KUNIT_FAILURE; i++) {
		ret = ppe_test_step(n, &rnd, what, sizeof(what));
		snprintf(hist[i], sizeof(hist[i]), "%s = %d", what, ret);
		refused += !!ret;
		ppe_test_links(n);
		ppe_test_check(n, "step %u: %s = %d", i, what, ret);
	}
	if (test->status == KUNIT_FAILURE)
		for (k = 0; k < i; k++)
			kunit_info(test, "step %u: %s\n", k, hist[k]);
	kunit_info(test, "%u of %u steps were refused\n", refused,
		   ppe_test_steps);
	KUNIT_EXPECT_LE(test, refused, ppe_test_steps * 3 / 4);
	for (i = 1; i < PPE_PORTS; i++)
		if (ppe_test_net_port(n, i) && !(n->on & BIT(i)) && i < 6)
			ppe_test_net_link(n, i, true);
	ppe_test_net_stop(n);
}

static void ppe_test_l2_random(struct kunit *test)
{
	ppe_test_steps_run(test, 1);
}

static void ppe_test_l2_random2(struct kunit *test)
{
	ppe_test_steps_run(test, 2);
}

/* No room: what is refused leaves everything as it was. */

static void ppe_test_take(struct ppe_test_net *n, enum ppe_res_id id,
			  unsigned int left, s16 *got)
{
	unsigned int i;

	for (i = 0; i < 64; i++) {
		int ret = ppe_res_get(n->hw->ppe, id, 1, 1, "test");

		if (ret < 0)
			break;
		got[i] = ret;
	}
	KUNIT_ASSERT_LT(n->test, i, 64);
	n->taken[id] = i;
	for (; left && n->taken[id]; left--)
		ppe_res_put(n->hw->ppe, id, got[--n->taken[id]], 1);
}

static void ppe_test_l2_full(struct kunit *test)
{
	/* The domains with and without those that interfaces can do without */
	static const enum ppe_res_id ids[] = {
		PPE_RES_VSI, PPE_RES_XLT_PORT, PPE_RES_VSI,
	};
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct ppe *ppe = n->hw->ppe;
	struct net_device *br, *a, *b;
	struct ppe_test_attr vid = ppe_test_vid(20);
	unsigned int k, left, i, refused, was, end, both, more;
	s16 got[64];

	a = ppe_test_net_port(n, 2);
	b = ppe_test_net_port(n, 3);
	for (k = 0; k < ARRAY_SIZE(ids); k++) {
		/* What a state takes, and two that follow each other */
		end = 0;
		both = 0;
		more = k == 2 ? n->hw->soc->gmacs + PPE_TEST_AGAIN : 0;
		if (!k) {
			n->spare = ppe->res[PPE_RES_VSI].count;
			ppe_l2_make_room(ppe, n->spare);
			ppe_test_check(n, "no interface has a domain");
			KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_VSI), 0);
		}
		for (left = 10; left--;) {
			br = ppe_test_bridge(n, PPE_TEST_BR, left & 1, false);
			ppe_test_take(n, ids[k], left, got);
			refused = 0;
			for (i = 0; i < 12; i++) {
				int ret = 0;

				was = n->need[ids[k]];
				switch (i) {
				case 0:
					ret = ppe_test_master(n, a, br);
					break;
				case 1:
					ret = ppe_test_master(n, b, br);
					break;
				case 2:
					ret = ppe_test_vlan(n, a, 10, 0);
					break;
				case 3:
					ret = ppe_test_vlan(n, b, 10, BRIDGE_VLAN_INFO_PVID);
					break;
				case 4:
					ret = ppe_test_br_set(n, br, (struct ppe_test_attr)
							      PPE_TEST_U8(IFLA_BR_VLAN_FILTERING,
									  !(left & 1)));
					break;
				case 5:
					ret = ppe_test_vlan(n, a, 20, 0);
					break;
				case 6:
					ret = ppe_test_vlan(n, a, 20, BRIDGE_VLAN_INFO_PVID);
					break;
				case 7:
					ret = ppe_test_vlan(n, b, 1, -1);
					break;
				case 8:
					ret = ppe_test_link_add(n, PPE_TEST_UPPER, "vlan",
								&vid, 1, b);
					break;
				case 9:
					ret = ppe_test_br_set(n, br, (struct ppe_test_attr)
							      PPE_TEST_U8(IFLA_BR_VLAN_FILTERING,
									  left & 1));
					break;
				case 10:
					ret = ppe_test_vlan(n, a, 10, -1);
					break;
				case 11:
					ret = ppe_test_master(n, b, NULL);
					break;
				}
				if (ret == -ENOSPC) {
					refused |= BIT(i);
					if (i != 8)
						KUNIT_EXPECT_STREQ(test, n->why, KBUILD_MODNAME
								   ": the switch has no room for another VLAN");
				}
				ppe_test_check(n, "%u of resource %u left, step %u gave %d",
					       left, ids[k], i, ret);
				if (left >= 8) {
					end = max(end, n->need[ids[k]]);
					both = max(both, was + n->need[ids[k]]);
				}
			}
			/* The new entries can be there before the old ones go. */
			if (left + more < end)
				KUNIT_EXPECT_NE_MSG(test, refused, 0,
						    "%u of %u to %u of resource %u",
						    left, end, both, ids[k]);
			if (left + more >= min(both, 8))
				KUNIT_EXPECT_EQ_MSG(test, refused, 0,
						    "%u of %u to %u of resource %u",
						    left, end, both, ids[k]);
			if (n->dev[PPE_TEST_UPPER])
				ppe_test_link_del(n, PPE_TEST_UPPER);
			ppe_test_link_del(n, PPE_TEST_BR);
			ppe_test_settled(n);
			while (n->taken[ids[k]])
				ppe_res_put(ppe, ids[k], got[--n->taken[ids[k]]], 1);
			ppe_test_check(n, "it is over");
			if (left && k != 2)
				continue;
			n->spare = 8;
			scoped_guard(spinlock_bh, &ppe->l2->lock)
				ppe->l2->spare = n->spare;
			/* The next change gives every interface its own again. */
			ppe_test_link_add(n, PPE_TEST_UPPER, "vlan", &vid, 1, b);
			ppe_test_link_del(n, PPE_TEST_UPPER);
			n->scarce = false;
			ppe_test_check(n, "all have a domain again");
		}
	}
	ppe_test_net_stop(n);
}

/* The driver goes away from below bridges and bonds, and comes back. */
static void ppe_test_l2_gone(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct ppe_test_attr vid10 = ppe_test_vid(10);
	struct net_device *br, *br2, *bond;
	unsigned int k, i;

	for (k = 0; k < 2; k++) {
		br = ppe_test_bridge(n, PPE_TEST_BR, k, true);
		br2 = ppe_test_bridge(n, PPE_TEST_BR2, !k, false);
		ppe_test_join(n, ppe_test_foreign(n), br);
		bond = ppe_test_bond(n, PPE_TEST_BOND, BOND_MODE_ACTIVEBACKUP, 0);
		ppe_test_join(n, bond, br);
		for (i = 0; i < 2; i++) {
			ppe_test_join(n, ppe_test_net_port(n, 2), br);
			ppe_test_join(n, ppe_test_net_port(n, 3), br2);
			KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 4),
							       bond), 0);
			KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 5),
							       bond), 0);
			KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER, "vlan",
								&vid10, 1,
								ppe_test_net_port(n, 1)), 0);
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, bond, 10, 0), 0);
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, br, 10, 0), 0);
			KUNIT_ASSERT_EQ(test, ppe_test_join_group(n, br, bond, 4, 0,
								  k ? 10 : 0, true), 0);
			ppe_test_check(n, "before the driver goes, filtering %u", k);
			ppe_test_net_rebind(n);
			ppe_test_links(n);
			ppe_test_check(n, "the driver is back, filtering %u", k);
		}
		for (i = PPE_TEST_DEVS; i--;)
			if (n->dev[i])
				ppe_test_link_del(n, i);
		ppe_test_check(n, "without bridges");
	}
	ppe_test_net_stop(n);
}

/* No memory: every place in the driver that asks for some gets none once. */
static int ppe_test_mem_step(struct ppe_test_net *n, struct net_device *br,
			     unsigned int i, bool undo)
{
	struct net_device *a = ppe_test_net_port(n, 2), *c = ppe_test_net_port(n, 4);
	struct ppe_test_attr vid = ppe_test_vid(20);

	switch (i) {
	case 0:
		return ppe_test_master(n, a, undo ? NULL : br);
	case 1:
		return ppe_test_vlan(n, a, 10, undo ? -1 : 0);
	case 2:
		return ppe_test_vlan(n, br, 10, undo ? -1 : 0);
	case 3:
		return ppe_test_fdb(n, a, ppe_test_static[0], 0, undo ? -1 : NUD_NOARP);
	case 4:
		return ppe_test_join_group(n, br, a, 4, 0, 0, !undo);
	case 5:
		return ppe_test_join_group(n, br, br, 6, 1, 0, !undo);
	case 6:
		if (!undo)
			return ppe_test_link_add(n, PPE_TEST_UPPER, "vlan", &vid, 1, a);
		if (n->dev[PPE_TEST_UPPER])
			ppe_test_link_del(n, PPE_TEST_UPPER);
		return 0;
	default:
		/* A bond with two interfaces gets a port. */
		if (!undo)
			return ppe_test_enslave(n, c, n->dev[PPE_TEST_BOND]);
		if (ppe_test_master_of(c))
			KUNIT_EXPECT_EQ(n->test, ppe_test_enslave(n, c, NULL), 0);
		KUNIT_EXPECT_EQ(n->test, ppe_test_updown(n, c, true), 0);
		ppe_test_links(n);
		return 0;
	}
}

static int ppe_test_l2_tell(unsigned long what, struct net_device *dev,
			    struct switchdev_notifier_info *info)
{
	int ret;

	rtnl_lock();
	ret = notifier_to_errno(call_switchdev_blocking_notifiers(what, dev, info, NULL));
	rtnl_unlock();

	return ret;
}

/*
 * What the kernel tells everybody and what is not for a port, or says nothing new.
 * All of it is told once more here, and nothing changes.
 */
static void ppe_test_l2_calls(struct kunit *test)
{
	static const enum switchdev_attr_id attrs[] = {
		SWITCHDEV_ATTR_ID_PORT_STP_STATE, SWITCHDEV_ATTR_ID_PORT_PRE_BRIDGE_FLAGS,
	};
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct switchdev_obj_port_vlan vlan = {
		.obj.id = SWITCHDEV_OBJ_ID_PORT_VLAN, .vid = 99,
	};
	struct switchdev_obj_port_mdb group = {
		.obj.id = SWITCHDEV_OBJ_ID_PORT_MDB, .addr = PPE_TEST_MAC(0x99, 9),
	};
	struct switchdev_obj ring = { .id = SWITCHDEV_OBJ_ID_MRP };
	struct switchdev_notifier_port_obj_info o = {};
	struct switchdev_notifier_port_attr_info i = {};
	struct switchdev_attr attr = { .u.stp_state = BR_STATE_BLOCKING };
	struct net_device *br, *br2, *a, *b, *other;
	unsigned int k;

	a = ppe_test_net_port(n, 2);
	b = ppe_test_net_port(n, 5);
	br = ppe_test_bridge(n, PPE_TEST_BR, true, true);
	ppe_test_join(n, a, br);
	ppe_test_join(n, b, br);
	ppe_test_join(n, ppe_test_foreign(n), br);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, a, 10, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, b, 10, 0), 0);
	ppe_test_check(n, "the start");

	i.attr = &attr;
	for (k = 0; k < ARRAY_SIZE(attrs); k++) {
		attr.id = attrs[k];
		/* For another port, and by a device that is not the bridge's port */
		attr.orig_dev = a;
		i.info.ctx = netdev_priv(b);
		KUNIT_EXPECT_EQ(test, ppe_test_l2_tell(SWITCHDEV_PORT_ATTR_SET, a, &i.info),
				0);
		KUNIT_EXPECT_TRUE(test, i.handled);
		attr.orig_dev = b;
		i.info.ctx = NULL;
		i.handled = false;
		KUNIT_EXPECT_EQ(test, ppe_test_l2_tell(SWITCHDEV_PORT_ATTR_SET, a, &i.info),
				0);
		KUNIT_EXPECT_FALSE(test, i.handled);
	}

	/* A kind that the switch has nothing for */
	ring.orig_dev = a;
	o.obj = &ring;
	KUNIT_EXPECT_EQ(test, ppe_test_l2_tell(SWITCHDEV_PORT_OBJ_ADD, a, &o.info), 0);
	KUNIT_EXPECT_FALSE(test, o.handled);

	/* A VLAN that the port does not have goes, one comes for another device. */
	vlan.obj.orig_dev = a;
	o.obj = &vlan.obj;
	KUNIT_EXPECT_EQ(test, ppe_test_l2_tell(SWITCHDEV_PORT_OBJ_DEL, a, &o.info), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_l2_tell(SWITCHDEV_PORT_OBJ_ADD, b, &o.info), 0);
	group.obj.orig_dev = a;
	o.obj = &group.obj;
	KUNIT_EXPECT_EQ(test, ppe_test_l2_tell(SWITCHDEV_PORT_OBJ_ADD, b, &o.info), 0);
	ppe_test_settled(n);
	ppe_test_check(n, "news for others");

	/* The bridge takes the address of a group as a station and never looks for it. */
	KUNIT_EXPECT_EQ(test, ppe_test_fdb(n, a, ppe_test_group[0], 10, NUD_NOARP), 0);
	ppe_test_check(n, "a group as a station");
	KUNIT_EXPECT_EQ(test, ppe_test_fdb(n, a, ppe_test_group[0], 10, -1), 0);

	/* Routers behind devices that are not the switch's: the second changes nothing. */
	br2 = ppe_test_bridge(n, PPE_TEST_BR2, false, true);
	for (k = 0; k < 2; k++) {
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER + k, "dummy", NULL, 0,
							NULL), 0);
		ppe_test_join(n, n->dev[PPE_TEST_UPPER + k], k ? br2 : br);
	}
	for (k = 0; k < 3; k++) {
		other = n->dev[k ? PPE_TEST_UPPER + k - 1 : PPE_TEST_FOREIGN];
		KUNIT_ASSERT_EQ(test, ppe_test_brport(n, other, IFLA_BRPORT_MULTICAST_ROUTER,
						      MDB_RTR_TYPE_PERM), 0);
		ppe_test_check(n, "router %u", k);
	}
	/* A port comes to a bridge with a router behind another one of the switch. */
	for (k = 0; k < 2; k++)
		KUNIT_ASSERT_EQ(test, ppe_test_brport(n, k ? n->dev[PPE_TEST_UPPER] :
						      n->dev[PPE_TEST_FOREIGN],
						      IFLA_BRPORT_MULTICAST_ROUTER,
						      MDB_RTR_TYPE_DISABLED), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, a, IFLA_BRPORT_MULTICAST_ROUTER,
					      MDB_RTR_TYPE_PERM), 0);
	ppe_test_check(n, "a router behind port 2");
	ppe_test_join(n, ppe_test_net_port(n, 3), br);
	ppe_test_check(n, "port 3 comes later");
	/* The other way round: the switch comes to a bridge that has one. */
	ppe_test_join(n, b, br2);
	ppe_test_check(n, "port 5 comes to a bridge with a router");
	ppe_test_net_stop(n);
}

/* Combinations that are allowed and rare */
static void ppe_test_l2_odd(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct ppe_test_attr vid0 = ppe_test_vid(0), vid10 = ppe_test_vid(10),
			     vid20 = ppe_test_vid(20);
	const struct ppe_test_attr ad[] = {
		vid10, PPE_TEST_U16(IFLA_VLAN_PROTOCOL, htons(ETH_P_8021AD)),
	};
	struct ppe *ppe = n->hw->ppe;
	struct net_device *br, *a, *b, *c, *bond;
	unsigned int used, i, was = n->spare;

	a = ppe_test_net_port(n, 2);
	b = ppe_test_net_port(n, 3);
	c = ppe_test_net_port(n, 5);

	/* Two interfaces with one number, and a third one */
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER, "vlan", &vid20, 1, a), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER2, "vlan", &vid10, 1, a), 0);
	ppe_test_check(n, "two interfaces");
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_BOND2, "vlan", ad, ARRAY_SIZE(ad),
						a), 0);
	ppe_test_check(n, "one for 802.1ad with a number that is taken");
	ppe_test_link_del(n, PPE_TEST_UPPER2);
	ppe_test_check(n, "that of 802.1Q is gone");
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER2, "vlan", &vid10, 1, a), 0);
	ppe_test_link_del(n, PPE_TEST_BOND2);
	ppe_test_check(n, "that of 802.1ad is gone");
	ppe_test_link_del(n, PPE_TEST_UPPER2);

	/* An interface for frames with a priority only */
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER2, "vlan", &vid0, 1, a), 0);
	ppe_test_check(n, "an interface for VLAN 0");
	ppe_test_link_del(n, PPE_TEST_UPPER2);

	/* The host has joined a group in a VLAN that it is not in. */
	br = ppe_test_bridge(n, PPE_TEST_BR, true, true);
	ppe_test_join(n, b, br);
	ppe_test_join(n, c, br);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, b, 30, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, c, 30, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_join_group(n, br, b, 4, 0, 30, true), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_join_group(n, br, br, 4, 0, 30, true), 0);
	ppe_test_check(n, "the host is not in the VLAN of its group");
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, br, 30, 0), 0);
	ppe_test_check(n, "the host is in the VLAN of its group");

	/* No room for an address: it is there after the next change. */
	n->hw->m->fail_ops = 1;
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, b, ppe_test_static[0], 30, NUD_NOARP), 0);
	ppe_test_settled(n);
	KUNIT_EXPECT_EQ(test, n->hw->m->fail_ops, 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, b, 10, 0), 0);
	ppe_test_check(n, "an address got its place later");
	ppe_test_link_del(n, PPE_TEST_BR);

	/* All interfaces give their domains back, those of ports first. */
	bond = ppe_test_bond(n, PPE_TEST_BOND, BOND_MODE_ACTIVEBACKUP, 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, b, bond), 0);
	ppe_test_check(n, "a port, a bond and a VLAN have interfaces");
	used = ppe_res_used(ppe, PPE_RES_VSI);
	for (i = 1; i <= used; i++) {
		n->spare = ppe->res[PPE_RES_VSI].count - used + i;
		rtnl_lock();
		ppe_l2_make_room(ppe, n->spare);
		rtnl_unlock();
		KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_VSI), used - i);
		KUNIT_EXPECT_EQ(test, !!ppe->l2->lags[0].vsi, i < used - 1 - PPE_TEST_AGAIN);
	}
	ppe_test_check(n, "no interface has a domain");

	/* As it was at the start, which the next change makes of it */
	n->spare = was;
	scoped_guard(spinlock_bh, &ppe->l2->lock)
		ppe->l2->spare = was;
	ppe_test_link_del(n, PPE_TEST_UPPER);
	n->scarce = false;
	ppe_test_check(n, "all have a domain again");
	ppe_test_net_stop(n);
}

/* Masters that say nothing about themselves, and one that the switch does not know */
static void ppe_test_l2_strange(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct netdev_notifier_changeupper_info info = { .linking = true, .master = true };
	struct net_device *bond[4], *other, *a, *b, *c;
	struct ppe_l2 *l2 = n->hw->ppe->l2;
	struct netlink_ext_ack ack = {};
	int ret;

	a = ppe_test_net_port(n, 2);
	b = ppe_test_net_port(n, 3);
	c = ppe_test_net_port(n, 5);
	other = ppe_test_foreign(n);
	bond[0] = ppe_test_bond(n, PPE_TEST_BOND, BOND_MODE_ACTIVEBACKUP, 0);
	info.info.dev = a;
	info.info.extack = &ack;
	info.upper_dev = bond[0];

	rtnl_lock();
	ret = netdev_upper_dev_link(a, other, &ack);
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (!ret)
		netdev_upper_dev_unlink(a, other);
	/* What bonding does itself always comes with its mode. */
	ret = l2->netdev_nb.notifier_call(&l2->netdev_nb, NETDEV_CHANGEUPPER, &info);
	KUNIT_EXPECT_EQ(test, notifier_to_errno(ret), 0);
	KUNIT_EXPECT_NULL(test, ppe_port_of(a)->l2.lag);
	KUNIT_EXPECT_NOT_NULL(test, ack._msg);
	rtnl_unlock();
	ppe_test_check(n, "two of a kind that is not known");

	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, a, bond[0]), 0);
	ppe_test_check(n, "a bond");
	rtnl_lock();
	netdev_lower_state_changed(a, NULL);
	netdev_lower_state_changed(b, NULL);
	rtnl_unlock();
	ppe_test_check(n, "a state that is not known");

	/* There is room for two bonds, of which both can have the same policy. */
	bond[1] = ppe_test_bond(n, PPE_TEST_BOND2, BOND_MODE_ACTIVEBACKUP, 0);
	bond[2] = ppe_test_bond(n, PPE_TEST_BR, BOND_MODE_ACTIVEBACKUP, 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, b, bond[1]), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, c, bond[2]), 0);
	KUNIT_EXPECT_NULL(test, ppe_port_of(c)->l2.lag);
	ppe_test_check(n, "three bonds");
	ppe_test_link_del(n, PPE_TEST_BR);
	ppe_test_link_del(n, PPE_TEST_BOND2);
	ppe_test_link_del(n, PPE_TEST_BOND);
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, a, true), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, b, true), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, c, true), 0);
	ppe_test_links(n);
	bond[0] = ppe_test_bond(n, PPE_TEST_BOND, BOND_MODE_XOR, BOND_XMIT_POLICY_LAYER2);
	bond[1] = ppe_test_bond(n, PPE_TEST_BOND2, BOND_MODE_XOR, BOND_XMIT_POLICY_LAYER2);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, a, bond[0]), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, b, bond[1]), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, c, bond[0]), 0);
	KUNIT_EXPECT_NOT_NULL(test, ppe_port_of(b)->l2.lag);
	KUNIT_EXPECT_PTR_EQ(test, ppe_port_of(c)->l2.lag, ppe_port_of(a)->l2.lag);
	ppe_test_check(n, "two bonds of one policy");
	ppe_test_net_stop(n);
}

static void ppe_test_l2_memory(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct ppe_test_attr vid10 = ppe_test_vid(10), vid20 = ppe_test_vid(20);
	struct net_device *br, *bond;
	struct ppe_test_sites *sites;
	unsigned int i, hits, total = 0;
	struct ppe_test_fail fail;

	sites = kunit_kzalloc(test, sizeof(*sites), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sites);
	sites->driver = true;
	br = ppe_test_bridge(n, PPE_TEST_BR, false, true);
	ppe_test_join(n, ppe_test_net_port(n, 3), br);
	ppe_test_join(n, ppe_test_net_port(n, 5), br);
	ppe_test_filter(n, br, true);
	for (i = 0; i < 8; i++) {
		/* The first port of a bridge brings the bridge along. */
		if (!i) {
			ppe_test_join(n, ppe_test_net_port(n, 3), NULL);
			ppe_test_join(n, ppe_test_net_port(n, 5), NULL);
		}
		if (i == 7) {
			bond = ppe_test_bond(n, PPE_TEST_BOND, BOND_MODE_ACTIVEBACKUP, 0);
			KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_BOND2, "vlan", &vid10,
								1, bond), 0);
			KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER2, "vlan", &vid20,
								1, bond), 0);
		}
		for (;;) {
			bool lost;
			int ret;

			/* The one after it fails as well, each second time. */
			ppe_test_fail_next(test, &fail, PPE_TEST_SLAB, sites, false,
					   0, 1 + total % 2);
			ret = ppe_test_mem_step(n, br, i, false);
			hits = ppe_test_fail_stop(&fail);
			ppe_test_settled(n);
			if (!hits) {
				KUNIT_EXPECT_EQ_MSG(test, ret, 0, "step %u: %s", i,
						    n->why);
				break;
			}
			total++;
			/* It can be the answer that got no memory. */
			lost = ret == -EAGAIN && total % 2 == 0;
			if (ret && !lost)
				KUNIT_EXPECT_EQ_MSG(test, ret, -ENOMEM, "step %u", i);
			/* Addresses and groups come by events nobody can refuse. */
			if (!ret && (i < 3 || i > 5))
				ppe_test_check(n, "step %u did without memory", i);
			ppe_test_held(n, "no memory");
			ppe_test_mem_step(n, br, i, true);
			ppe_test_check(n, "step %u got no memory and was undone", i);
		}
		ppe_test_check(n, "step %u got its memory", i);
		if (!i) {
			ppe_test_join(n, ppe_test_net_port(n, 3), br);
			ppe_test_join(n, ppe_test_net_port(n, 5), br);
		}
	}
	KUNIT_EXPECT_GE(test, total, 7);
	ppe_test_net_stop(n);
}

/* What the switch has learned can be listed, as "bridge fdb show self" does. */
struct ppe_test_list {
	struct kunit *test;
	DECLARE_BITMAP(seen, 512);
	unsigned int other;
	u16 vid;
	bool fixed;
};

static void ppe_test_list_seen(void *data, const u8 *mac, u16 vid, u16 state)
{
	struct ppe_test_list *l = data;
	unsigned int i = mac[4] << 8 | mac[5];

	if (mac[3] != 0x77 || i >= 512) {
		l->other++;
		return;
	}
	KUNIT_EXPECT_FALSE(l->test, __test_and_set_bit(i, l->seen));
	KUNIT_EXPECT_EQ(l->test, vid, l->vid);
	KUNIT_EXPECT_EQ(l->test, state, l->fixed ? NUD_NOARP : NUD_REACHABLE);
}

static void ppe_test_l2_dump(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct ppe_test_list *l = kunit_kzalloc(test, sizeof(*l), GFP_KERNEL);
	struct net_device *br, *a, *b, *bond;
	struct ppe_fdb group;
	unsigned int k, i, num;

	KUNIT_ASSERT_NOT_NULL(test, l);
	l->test = test;
	a = ppe_test_net_port(n, 2);
	b = ppe_test_net_port(n, 3);
	KUNIT_EXPECT_EQ(test, ppe_test_fdb_dump(n, a, ppe_test_list_seen, l), 0);
	br = ppe_test_bridge(n, PPE_TEST_BR, false, false);
	ppe_test_join(n, a, br);
	ppe_test_join(n, b, br);
	for (k = 0; k < 4; k++) {
		struct ppe_l3_port l3;
		u32 vsi;

		ppe_test_filter(n, br, k & 1);
		if (k == 2) {
			bond = ppe_test_bond(n, PPE_TEST_BOND, BOND_MODE_ACTIVEBACKUP, 0);
			KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, a, bond), 0);
			ppe_test_join(n, bond, br);
			ppe_test_links(n);
		}
		if (k & 1) {
			struct ppe_model *m = n->hw->m;
			struct ppe_xlt_action act = {};

			/* The first rule is the one for frames with the tag. */
			for (i = 0; i < 64 && act.vsi == 0; i++)
				if (*ppe_model_entry(m, PPE_TBL_XLT_RULE, i) & BIT(0))
					ppe_unpack_xlt_action(ppe_model_entry(m, PPE_TBL_XLT_ACTION,
									      i), &act);
			vsi = act.vsi;
		} else {
			ppe_unpack_l3_port(ppe_model_entry(n->hw->m, PPE_TBL_L3_PORT, 2),
					   &l3);
			vsi = l3.vsi;
		}
		l->vid = k & 1;
		l->fixed = k & 1;
		num = k & 1 ? 300 : 20;
		for (i = 0; i < num; i++) {
			struct ppe_fdb e = {
				.mac = 0x020000770000ULL + i,
				.valid = 1,
				.lookup = 1,
				.vsi = vsi,
				.dst = k & 2 ? 32 : 2,
				.dst_type = PPE_DST_PORT,
				.age = l->fixed ? PPE_FDB_AGE_STATIC : PPE_FDB_AGE_FRESH,
			};

			KUNIT_ASSERT_EQ(test, ppe_fdb_add(n->hw->ppe, &e), 0);
		}
		/* A group whose ports look like the number of this one */
		group = (struct ppe_fdb) {
			.mac = 0x030000770000ULL + num,
			.valid = 1,
			.lookup = 1,
			.vsi = vsi,
			.dst = k & 2 ? 32 : 2,
			.dst_type = PPE_DST_PORTMAP,
			.age = PPE_FDB_AGE_STATIC,
		};
		KUNIT_ASSERT_EQ(test, ppe_fdb_add(n->hw->ppe, &group), 0);
		/* An address at the same port in the domain of another one */
		ppe_unpack_l3_port(ppe_model_entry(n->hw->m, PPE_TBL_L3_PORT, 5), &l3);
		KUNIT_ASSERT_NE(test, l3.vsi, vsi);
		group.mac = 0x020000770000ULL + num + 1;
		group.vsi = l3.vsi;
		group.dst_type = PPE_DST_PORT;
		KUNIT_ASSERT_EQ(test, ppe_fdb_add(n->hw->ppe, &group), 0);
		bitmap_zero(l->seen, 512);
		l->other = 0;
		ppe_test_fdb_dump(n, a, ppe_test_list_seen, l);
		KUNIT_EXPECT_EQ_MSG(test, bitmap_weight(l->seen, 512), num, "case %u", k);
		bitmap_zero(l->seen, 512);
		ppe_test_fdb_dump(n, b, ppe_test_list_seen, l);
		KUNIT_EXPECT_EQ_MSG(test, bitmap_weight(l->seen, 512), 0, "case %u", k);
		for (i = 0; i < num; i++)
			KUNIT_ASSERT_EQ(test, ppe_fdb_del(n->hw->ppe, (const u8 [])
							  { 2, 0, 0, 0x77, i >> 8, i },
							  vsi), 0);
		KUNIT_ASSERT_EQ(test, ppe_fdb_del(n->hw->ppe, (const u8 [])
						  { 3, 0, 0, 0x77, num >> 8, num },
						  vsi), 0);
		num++;
		KUNIT_ASSERT_EQ(test, ppe_fdb_del(n->hw->ppe, (const u8 [])
						  { 2, 0, 0, 0x77, num >> 8, num },
						  l3.vsi), 0);
	}
	ppe_test_net_stop(n);
}

/* The part of its rate that a port may send as storm, in percent, and the burst */
#define PPE_TEST_STORM_RATE	1
#define PPE_TEST_STORM_BURST	65536

/* Frames of a storm: 200 of 1000 bytes and their checksum */
#define PPE_TEST_STORM		200
#define PPE_TEST_STORM_LEN	1000

/*
 * Send at three times the rate a storm may have. Returns how many frames were
 * not dropped.
 */
static unsigned int ppe_test_blow(struct ppe_test_net *n, unsigned int port,
				  int speed, const u8 *to, u64 tag)
{
	unsigned int bits = (PPE_TEST_STORM_LEN + ETH_FCS_LEN) * BITS_PER_BYTE;
	u64 gap = div_u64(bits * 100ULL * NSEC_PER_USEC,
			  3 * PPE_TEST_STORM_RATE * speed);
	u8 *d = kunit_kzalloc(n->test, PPE_TEST_STORM_LEN, GFP_KERNEL);
	struct ppe_model_fwd f;
	unsigned int i, num = 0;

	KUNIT_ASSERT_NOT_NULL(n->test, d);
	n->num = 0;
	ppe_test_add(n, port, to, tag, false, "a storm");
	memcpy(d, n->sent[0].data, n->sent[0].len);
	ppe_model_l2_time(n->hw->m, 10ULL * NSEC_PER_SEC);
	for (i = 0; i < PPE_TEST_STORM; i++) {
		scoped_guard(spinlock_irqsave, &n->hw->m->lock)
			ppe_model_l2_look(n->hw->m, port, port, d,
					  PPE_TEST_STORM_LEN, &f);
		num += !!f.ports;
		ppe_model_l2_time(n->hw->m, gap);
	}
	kunit_kfree(n->test, d);

	return num;
}

/* The burst gets through, and a third of what was sent meanwhile. */
static void ppe_test_limited(struct ppe_test_net *n, unsigned int port,
			     int speed, const u8 *to, bool limited,
			     const char *what, const char *whom)
{
	unsigned int num = ppe_test_blow(n, port, speed, to, 0);
	unsigned int want = PPE_TEST_STORM_BURST /
			    (PPE_TEST_STORM_LEN + ETH_FCS_LEN) + PPE_TEST_STORM / 3;

	if (!limited) {
		KUNIT_EXPECT_EQ_MSG(n->test, num, PPE_TEST_STORM,
				    "%s, %d Mbit/s: frames to %s are dropped",
				    what, speed, whom);
		return;
	}
	KUNIT_EXPECT_GE_MSG(n->test, num, want - 3, "%s, %d Mbit/s: to %s", what,
			    speed, whom);
	KUNIT_EXPECT_LE_MSG(n->test, num, want + 1, "%s, %d Mbit/s: to %s", what,
			    speed, whom);
}

/* Does the bridge know where to find a station? */
static bool ppe_test_known(struct ppe_test_net *n, unsigned int port,
			   const u8 *mac)
{
	struct net_device *br, *brport;
	bool known;

	rtnl_lock();
	br = ppe_test_bridge_of(n, port, &brport);
	known = br && br_fdb_find_port(br, mac, ppe_test_vid_of(br, brport, 0));
	rtnl_unlock();

	return known;
}

/*
 * What is limited at port 5 with this network, before and after its link was
 * away. Frames that go to one place are never limited, whatever the switch
 * calls them: those for a port that is in no bridge, for its VLAN interface and
 * for stations that the bridge knows.
 */
static void ppe_test_calm(struct ppe_test_net *n, bool unicast, u16 vid,
			  const char *what)
{
	const u8 *own = ppe_test_net_port(n, 5)->dev_addr;
	const int speed = SPEED_2500;
	unsigned int i, q, num;

	for (i = 0; i < 2; i++) {
		ppe_test_meet(n);
		ppe_test_settled(n);
		ppe_test_limited(n, 5, speed, ppe_test_bcast, true, what, "all");
		ppe_test_limited(n, 5, speed, ppe_test_nobody, unicast, what,
				 "nobody");
		ppe_test_limited(n, 5, speed, own, false, what, "the port");
		ppe_test_limited(n, 5, speed, ppe_test_no_group, false, what,
				 "a group");
		for (q = 0; q < 5; q++) {
			const u8 mac[ETH_ALEN] = PPE_TEST_MAC(0x10, q);

			if (ppe_test_known(n, 5, mac))
				ppe_test_limited(n, 5, speed, mac, false, what,
						 "a station");
		}
		if (vid) {
			num = ppe_test_blow(n, 5, speed, own,
					    PPE_TEST_TAG(ETH_P_8021Q, vid));
			KUNIT_EXPECT_EQ_MSG(n->test, num, PPE_TEST_STORM,
					    "%s: frames to the interface are dropped",
					    what);
		}
		if (i)
			break;

		ppe_test_net_link(n, 5, false);
		KUNIT_EXPECT_TRUE_MSG(n->test,
				      ppe_test_wait(!*ppe_model_entry(n->hw->m,
								      PPE_TBL_PORT_METER, 5)),
				      "%s: a limit without a link", what);
		ppe_test_net_link(n, 5, true);
		ppe_test_links(n);
	}
}

static void ppe_test_l2_storm(struct kunit *test)
{
	static const int speeds[] = { 10, 100, 1000, 2500, 5000, 10000 };
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	const struct ppe_test_attr vid20 = ppe_test_vid(20);
	struct net_device *br = NULL, *bond, *dev;
	unsigned int i, k;

	dev = ppe_test_net_port(n, 5);
	ppe_test_calm(n, false, 0, "outside a bridge");
	for (k = 0; k < 2; k++) {
		br = ppe_test_bridge(n, PPE_TEST_BR, k, false);
		ppe_test_join(n, dev, br);
		ppe_test_join(n, ppe_test_net_port(n, 2), br);
		ppe_test_join(n, ppe_test_net_port(n, 3), br);
		ppe_test_join(n, ppe_test_foreign(n), br);
		ppe_test_calm(n, true, 0, "in a bridge");

		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER, "vlan",
							&vid20, 1,
							ppe_test_net_port(n, 2)), 0);
		ppe_test_calm(n, true, 0, "another port has an interface");
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER2, "vlan",
							&vid20, 1, dev), 0);
		ppe_test_calm(n, false, 20, "the port has one");
		ppe_test_link_del(n, PPE_TEST_UPPER);
		ppe_test_calm(n, false, 20, "only the port has one");
		ppe_test_join(n, dev, NULL);
		ppe_test_calm(n, false, 20, "it has left the bridge");
		ppe_test_join(n, dev, br);
		ppe_test_calm(n, false, 20, "it is back in the bridge");
		ppe_test_link_del(n, PPE_TEST_UPPER2);
		ppe_test_calm(n, true, 0, "its interface is gone");
		ppe_test_link_del(n, PPE_TEST_BR);
		ppe_test_link_del(n, PPE_TEST_FOREIGN);
		ppe_test_calm(n, false, 0, "the bridge is gone");
	}

	bond = ppe_test_bond(n, PPE_TEST_BOND, BOND_MODE_ACTIVEBACKUP, 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, dev, bond), 0);
	ppe_test_calm(n, false, 0, "in a bond");
	br = ppe_test_bridge(n, PPE_TEST_BR, false, false);
	ppe_test_join(n, bond, br);
	ppe_test_join(n, ppe_test_net_port(n, 2), br);
	ppe_test_links(n);
	ppe_test_calm(n, true, 0, "in a bond in a bridge");
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_UPPER, "vlan", &vid20,
						1, bond), 0);
	ppe_test_calm(n, false, 20, "the bond has an interface");
	ppe_test_join(n, bond, NULL);
	ppe_test_calm(n, false, 20, "the bond has left the bridge");
	ppe_test_link_del(n, PPE_TEST_UPPER);
	ppe_test_link_del(n, PPE_TEST_BR);
	ppe_test_link_del(n, PPE_TEST_BOND);
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, dev, true), 0);
	ppe_test_links(n);

	/* The rate goes with the speed of the link, the burst does not. */
	br = ppe_test_bridge(n, PPE_TEST_BR, false, false);
	for (k = 0; k < 2; k++) {
		for (i = 0; i < ARRAY_SIZE(speeds); i++) {
			ppe_test_link(n->hw, 5, speeds[i], DUPLEX_FULL, 0);
			ppe_test_limited(n, 5, speeds[i], ppe_test_bcast, true,
					 "at each speed", "all");
			ppe_test_limited(n, 5, speeds[i], ppe_test_nobody, k,
					 "at each speed", "nobody");
		}
		if (!k) {
			ppe_test_join(n, dev, br);
			ppe_test_join(n, ppe_test_net_port(n, 2), br);
			ppe_test_links(n);
		}
	}
	ppe_test_net_link(n, 5, true);
	ppe_test_link_del(n, PPE_TEST_BR);
	ppe_test_net_stop(n);
}

/*
 * A bridge that begins to filter needs a domain per VLAN at once. What is kept back for that
 * is for the others again when it is over, and nothing is when it stops to filter.
 */
static void ppe_test_l2_spare(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct net_device *br = ppe_test_bridge(n, PPE_TEST_BR, false, false);
	unsigned int p, i;

	for (p = 2; p <= 3; p++) {
		ppe_test_join(n, ppe_test_net_port(n, p), br);
		for (i = 0; i < 14; i++)
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, p), 100 + i, 0),
					0);
	}
	for (i = 0; i < 6; i++) {
		KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
						      PPE_TEST_U8(IFLA_BR_VLAN_FILTERING,
								  !(i & 1))), 0);
		ppe_test_check(n, "filtering %u, round %u", !(i & 1), i / 2);
		KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(n->hw->ppe->l2->spare), n->spare, "round %u",
				    i / 2);
	}
	ppe_test_net_stop(n);
}

/* What the bridge knows of routers behind a port, and what the switch has of it */
static void ppe_test_routers(struct ppe_test_net *n, u8 ports, const char *what)
{
	unsigned int p;

	ppe_test_settled(n);
	for (p = 2; p <= 5; p++) {
		const struct ppe_port *port = netdev_priv(ppe_test_net_port(n, p));

		KUNIT_EXPECT_EQ_MSG(n->test, READ_ONCE(port->l2.router), !!(ports & BIT(p)),
				    "%s: port %u", what, p);
	}
	ppe_test_check(n, "%s", what);
}

/*
 * The bridge says once that there is a router behind a port. That holds while it does
 * without the switch, for all ports of a bond, and not for one that has left it.
 */
static void ppe_test_l2_routers(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	struct in6_addr any = {}, g6 = ppe_test_ip6(0);
	__be32 g4 = ppe_test_ip4(0);
	struct net_device *br, *bond;
	unsigned int p, k;

	br = ppe_test_bridge(n, PPE_TEST_BR, false, true);
	for (p = 2; p <= 5; p++)
		ppe_test_join(n, ppe_test_net_port(n, p), br);
	ppe_test_links(n);
	ppe_test_routers(n, 0, "nobody has asked");
	ppe_test_mld(n, 5, ICMPV6_MGM_QUERY, &any);
	ppe_test_igmp(n, 5, IGMP_HOST_MEMBERSHIP_QUERY, 0);
	KUNIT_ASSERT_TRUE(test, ppe_test_wait(ppe_test_asked(n, 2)));
	ppe_test_igmp(n, 2, IGMPV2_HOST_MEMBERSHIP_REPORT, g4);
	ppe_test_mld(n, 2, ICMPV6_MGM_REPORT, &g6);
	ppe_test_routers(n, BIT(5), "a router behind port 5");
	/* It goes with its port, and is not behind the host then. */
	ppe_test_join(n, ppe_test_net_port(n, 5), NULL);
	ppe_test_routers(n, 0, "the port has left");
	KUNIT_EXPECT_FALSE(test, ppe_bridge_find(n->hw->ppe, br)->host_router);
	ppe_test_join(n, ppe_test_net_port(n, 5), br);
	ppe_test_links(n);
	ppe_test_mld(n, 5, ICMPV6_MGM_QUERY, &any);
	ppe_test_igmp(n, 5, IGMP_HOST_MEMBERSHIP_QUERY, 0);
	KUNIT_ASSERT_TRUE(test, ppe_test_wait(({
		const struct ppe_port *port = netdev_priv(ppe_test_net_port(n, 5));

		READ_ONCE(port->l2.router);
	})));
	ppe_test_routers(n, BIT(5), "the router is back");
	/* With hairpin the bridge does it alone, whichever port has it. */
	for (k = 0; k < 4; k++) {
		KUNIT_ASSERT_EQ(test, ppe_test_brport(n, ppe_test_net_port(n, k & 2 ? 5 : 3),
						      IFLA_BRPORT_MODE, !(k & 1)), 0);
		ppe_test_routers(n, BIT(5), k & 1 ? "without hairpin again" : "with hairpin");
	}
	for (p = 2; p <= 5; p++)
		ppe_test_join(n, ppe_test_net_port(n, p), NULL);
	ppe_test_routers(n, 0, "no bridge");

	/* One behind a VLAN interface is not behind the port below that. */
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_BR2, "vlan", &vid7, 1,
						ppe_test_net_port(n, 3)), 0);
	ppe_test_join(n, ppe_test_net_port(n, 2), br);
	ppe_test_join(n, n->dev[PPE_TEST_BR2], br);
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, n->dev[PPE_TEST_BR2], IFLA_BRPORT_MULTICAST_ROUTER,
					      MDB_RTR_TYPE_PERM), 0);
	ppe_test_settled(n);
	for (p = 2; p <= 3; p++) {
		const struct ppe_port *port = netdev_priv(ppe_test_net_port(n, p));

		KUNIT_EXPECT_FALSE_MSG(test, READ_ONCE(port->l2.router), "port %u", p);
	}
	ppe_test_link_del(n, PPE_TEST_BR2);
	ppe_test_join(n, ppe_test_net_port(n, 2), NULL);

	bond = ppe_test_bond(n, PPE_TEST_BOND, BOND_MODE_XOR, BOND_XMIT_POLICY_LAYER2);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 5), bond), 0);
	ppe_test_join(n, bond, br);
	ppe_test_join(n, ppe_test_net_port(n, 2), br);
	ppe_test_join(n, ppe_test_net_port(n, 3), br);
	ppe_test_links(n);
	ppe_test_mld(n, 5, ICMPV6_MGM_QUERY, &any);
	ppe_test_igmp(n, 5, IGMP_HOST_MEMBERSHIP_QUERY, 0);
	KUNIT_ASSERT_TRUE(test, ppe_test_wait(ppe_test_asked(n, 2)));
	ppe_test_routers(n, BIT(5), "a router behind the bond");
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 4), bond), 0);
	ppe_test_routers(n, BIT(4) | BIT(5), "another port in the bond");
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 5), NULL), 0);
	ppe_test_routers(n, BIT(4), "the first one has left the bond");
	ppe_test_join(n, ppe_test_net_port(n, 5), br);
	ppe_test_routers(n, BIT(4), "and is in the bridge itself");
	/* The switch comes to a bridge whose bond has a router. */
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, bond, IFLA_BRPORT_MODE, 1), 0);
	ppe_test_routers(n, BIT(4), "the bond with hairpin");
	KUNIT_ASSERT_EQ(test, ppe_test_brport(n, bond, IFLA_BRPORT_MODE, 0), 0);
	ppe_test_routers(n, BIT(4), "the bond without hairpin again");
	ppe_test_net_stop(n);
}

static struct kunit_case ppe_test_l2_cases[] = {
	PPE_TEST_CASE(ppe_test_l2_alone),
	PPE_TEST_CASE(ppe_test_l2_join),
	PPE_TEST_CASE(ppe_test_l2_two),
	PPE_TEST_CASE(ppe_test_l2_vlans),
	PPE_TEST_CASE(ppe_test_l2_meanwhile),
	PPE_TEST_CASE(ppe_test_l2_flags),
	PPE_TEST_CASE(ppe_test_l2_static),
	PPE_TEST_CASE(ppe_test_l2_move),
	PPE_TEST_CASE(ppe_test_l2_ageing),
	PPE_TEST_CASE(ppe_test_l2_stp),
	PPE_TEST_CASE(ppe_test_l2_groups),
	PPE_TEST_CASE(ppe_test_l2_igmp),
	PPE_TEST_CASE(ppe_test_l2_routers),
	PPE_TEST_CASE(ppe_test_l2_spare),
	PPE_TEST_CASE(ppe_test_l2_bond),
	PPE_TEST_CASE(ppe_test_l2_bond_late),
	PPE_TEST_CASE(ppe_test_l2_iface),
	PPE_TEST_CASE(ppe_test_l2_refused),
	PPE_TEST_CASE(ppe_test_l2_full),
	PPE_TEST_CASE(ppe_test_l2_gone),
	PPE_TEST_CASE(ppe_test_l2_calls),
	PPE_TEST_CASE(ppe_test_l2_odd),
	PPE_TEST_CASE(ppe_test_l2_strange),
	PPE_TEST_CASE(ppe_test_l2_memory),
	PPE_TEST_CASE(ppe_test_l2_dump),
	PPE_TEST_CASE(ppe_test_l2_storm),
	PPE_TEST_CASE(ppe_test_l2_random),
	PPE_TEST_CASE(ppe_test_l2_random2),
	{}
};

static struct kunit_suite ppe_test_l2_suite = {
	.name = "qcom-ppe-v1-l2",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_l2_cases,
};

kunit_test_suite(ppe_test_l2_suite);
