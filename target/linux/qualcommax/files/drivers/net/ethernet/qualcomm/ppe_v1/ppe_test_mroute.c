// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Packets to a group that the kernel routes. The first one of a stream goes through the
 * kernel's own multicast routing, and those behind it have to leave as it did: at the same
 * places and with the same bytes.
 */

#include <kunit/test.h>
#include <linux/icmpv6.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/igmp.h>
#include <linux/inetdevice.h>
#include <linux/in6.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/mroute.h>
#include <linux/mroute6.h>
#include <linux/netdevice.h>
#include <linux/net.h>
#include <linux/ppp_defs.h>
#include <linux/rtnetlink.h>
#include <linux/udp.h>
#include <net/checksum.h>
#include <net/fib_notifier.h>
#include <net/ip.h>
#include <net/ip6_checksum.h>

#include "ppe_edma.h"
#include "ppe_l2.h"
#include "ppe_mroute.h"
#include "ppe_test_flow.h"
#include "ppe_test_net.h"

#define PPE_TEST_MC_LEN		100
/* Where the packets go */
#define PPE_TEST_MC_PORT	1234

/* Numbers that the routing daemon gives to the interfaces */
enum {
	PPE_TEST_MC_IN,
	PPE_TEST_MC_OUT,
	PPE_TEST_MC_SECOND,
	PPE_TEST_MC_NONE = MAXVIFS - 1,
};

/* Devices of the test */
enum {
	PPE_TEST_MC_VLAN = PPE_TEST_FOREIGN + 1,	/* VLAN 7 of port 5 */
	PPE_TEST_MC_BR,
	PPE_TEST_MC_UPPER,
	PPE_TEST_MC_LANE,
	PPE_TEST_MC_MORE,
};

/* A packet */
struct ppe_test_mpkt {
	bool v6;
	u8 group;
	u8 host;			/* the sender */
	u8 ttl;				/* 0 for 64 */
	u16 sport;
	u16 len;			/* of its payload, 0 for the usual one */
};

/* And what the switch says about its frame */
struct ppe_test_mframe {
	struct ppe_test_mpkt p;
	unsigned int len;
	unsigned int ip;		/* where that begins */
	u8 port;
	u8 code;
	u16 tci;
	bool tag;
	bool stag;
	bool bad_l3;
	u8 d[2048];
};

/* Where the frames of a stream left */
struct ppe_test_mout {
	unsigned int n[PPE_PORTS];	/* 0 for the interface that is not the switch's */
	unsigned int len[PPE_PORTS];
	u8 d[PPE_PORTS][256];
};

/**
 * struct ppe_test_mc - a multicast router
 * @t: the ports and a flowtable
 * @n: the network
 * @ppe: the packet engine
 * @sk: the daemon's sockets, for IPv4 and IPv6
 * @nb: gets told what the driver is told
 * @mfc: entry that was told last
 * @idle: an entry that no packet has
 * @tap: sees what the port hands to the stack
 * @stack: how many of these
 * @in: where packets arrive
 * @vid: tag that they have, or 0
 * @session: of PPPoE, or 0
 * @peer: who sends their frames
 * @out: where they leave
 * @f: the last frame
 * @was: the same as it came
 */
struct ppe_test_mc {
	struct ppe_test_flows *t;
	struct ppe_test_net *n;
	struct ppe *ppe;
	struct socket *sk[2];
	struct notifier_block nb;
	struct mr_mfc *mfc;
	struct mr_mfc *idle;
	struct packet_type tap;
	atomic_t stack;
	struct net_device *in;
	u16 vid;
	u16 session;
	u8 peer[ETH_ALEN];
	struct net_device *out;
	struct ppe_test_mframe f;
	u8 was[2048];
};

/* Packets */

/* The group's address on Ethernet: 23 bits of it as RFC 1112 has them, or 32 as RFC 2464 */
static void ppe_test_mc_mac(u8 *mac, const struct ppe_test_mpkt *p)
{
	const u8 v4[] = { 0x01, 0x00, 0x5e, 0x01, 0x02, p->group };
	const u8 v6[] = { 0x33, 0x33, 0x42, 0x00, 0x00, p->group };

	ether_addr_copy(mac, p->v6 ? v6 : v4);
}

static __be32 ppe_test_mc_group(const struct ppe_test_mpkt *p)
{
	return htonl(0xef810200 | p->group);
}

static __be32 ppe_test_mc_sender(const struct ppe_test_mpkt *p)
{
	return htonl(0xc6125000 | p->host);
}

static void ppe_test_mc_addrs(struct in6_addr *src, struct in6_addr *dst,
			      const struct ppe_test_mpkt *p)
{
	*src = (struct in6_addr) { .s6_addr32 = { htonl(0x20010db8), htonl(5), 0,
						  htonl(p->host) } };
	*dst = (struct in6_addr) { .s6_addr32 = { htonl(0xff1e0000), 0, 0,
						  htonl(0x42000000 | p->group) } };
}

/* The IP packet, as it comes or as it is one hop later. Returns its length. */
static unsigned int ppe_test_mc_ip(u8 *d, const struct ppe_test_mpkt *p, bool after)
{
	unsigned int hdr = p->v6 ? sizeof(struct ipv6hdr) : sizeof(struct iphdr);
	unsigned int len = sizeof(struct udphdr) + (p->len ?: PPE_TEST_MC_LEN), i;
	struct udphdr *uh = (void *)(d + hdr);
	u8 ttl = (p->ttl ?: 64) - after;

	memset(d, 0, hdr + sizeof(*uh));
	for (i = sizeof(*uh); i < len; i++)
		d[hdr + i] = i * 5 + p->group;
	uh->source = htons(p->sport);
	uh->dest = htons(PPE_TEST_MC_PORT);
	uh->len = htons(len);
	if (p->v6) {
		struct ipv6hdr *ip6 = (void *)d;

		ip6->version = 6;
		ip6->payload_len = htons(len);
		ip6->nexthdr = IPPROTO_UDP;
		ip6->hop_limit = ttl;
		ppe_test_mc_addrs(&ip6->saddr, &ip6->daddr, p);
		uh->check = csum_ipv6_magic(&ip6->saddr, &ip6->daddr, len, IPPROTO_UDP,
					    csum_partial(uh, len, 0)) ?: CSUM_MANGLED_0;
	} else {
		struct iphdr *ip = (void *)d;

		ip->version = 4;
		ip->ihl = 5;
		ip->tot_len = htons(hdr + len);
		ip->id = htons(p->group);
		ip->ttl = ttl;
		ip->protocol = IPPROTO_UDP;
		ip->saddr = ppe_test_mc_sender(p);
		ip->daddr = ppe_test_mc_group(p);
		ip->check = ip_fast_csum(ip, 5);
		uh->check = csum_tcpudp_magic(ip->saddr, ip->daddr, len, IPPROTO_UDP,
					      csum_partial(uh, len, 0)) ?: CSUM_MANGLED_0;
	}

	return hdr + len;
}

/* The frame that a port gets, with its tag in it or beside it as the switch has it */
static void ppe_test_mc_frame(struct ppe_test_mc *c, const struct ppe_test_mpkt *p, bool wire)
{
	struct ppe_test_mframe *f = &c->f;
	u8 *d = f->d;
	unsigned int len;

	memset(f, 0, sizeof(*f));
	f->p = *p;
	f->port = 5;
	if (c->session)
		ether_addr_copy(d, ppe_test_net_port(c->n, 5)->dev_addr);
	else
		ppe_test_mc_mac(d, p);
	ether_addr_copy(d + ETH_ALEN, c->peer);
	d += 2 * ETH_ALEN;
	f->tag = c->vid;
	f->tci = c->vid;
	if (wire && c->vid) {
		put_unaligned_be32(ETH_P_8021Q << 16 | c->vid, d);
		d += VLAN_HLEN;
	}
	if (c->session) {
		struct pppoe_hdr *ph = (void *)(d + 2);

		put_unaligned_be16(ETH_P_PPP_SES, d);
		ph->ver = 1;
		ph->type = 1;
		ph->sid = htons(c->session);
		d += 2 + sizeof(*ph) + 2;
		len = ppe_test_mc_ip(d, p, false);
		ph->length = htons(len + 2);
		put_unaligned_be16(p->v6 ? PPP_IPV6 : PPP_IP, d - 2);
	} else {
		put_unaligned_be16(p->v6 ? ETH_P_IPV6 : ETH_P_IP, d);
		d += 2;
		len = ppe_test_mc_ip(d, p, false);
	}
	f->ip = d - f->d;
	f->len = max_t(unsigned int, f->ip + len, ETH_ZLEN);
}

/* The Ethernet frame that has to come out of it. Returns its length. */
static unsigned int ppe_test_mc_want(struct ppe_test_mc *c, const struct ppe_test_mpkt *p, u8 *d)
{
	ppe_test_mc_mac(d, p);
	ether_addr_copy(d + ETH_ALEN, c->out->dev_addr);
	put_unaligned_be16(p->v6 ? ETH_P_IPV6 : ETH_P_IP, d + 2 * ETH_ALEN);

	return ETH_HLEN + ppe_test_mc_ip(d + ETH_HLEN, p, true);
}

/* The daemon */

static int ppe_test_mc_opt(struct ppe_test_mc *c, bool v6, int opt, void *val, int len)
{
	return c->sk[v6]->ops->setsockopt(c->sk[v6], v6 ? SOL_IPV6 : SOL_IP, opt,
					  KERNEL_SOCKPTR(val), len);
}

static void ppe_test_mc_vif(struct ppe_test_mc *c, bool v6, unsigned int i,
			    const struct net_device *dev)
{
	struct vifctl vif = {
		.vifc_vifi = i,
		.vifc_flags = VIFF_USE_IFINDEX,
		.vifc_threshold = 1,
		.vifc_lcl_ifindex = dev->ifindex,
	};
	struct mif6ctl mif = {
		.mif6c_mifi = i,
		.vifc_threshold = 1,
		.mif6c_pifi = dev->ifindex,
	};
	int ret;

	/* With its first address it has a route to the groups of IPv6. */
	if (v6) {
		ret = ppe_test_addr6(c->n, dev, 9);
		KUNIT_ASSERT_TRUE_MSG(c->n->test, !ret || ret == -EEXIST, "%d", ret);
	}
	KUNIT_ASSERT_EQ(c->n->test, v6 ?
			ppe_test_mc_opt(c, v6, MRT6_ADD_MIF, &mif, sizeof(mif)) :
			ppe_test_mc_opt(c, v6, MRT_ADD_VIF, &vif, sizeof(vif)), 0);
}

static void ppe_test_mc_no_vif(struct ppe_test_mc *c, bool v6, unsigned int i)
{
	struct vifctl vif = { .vifc_vifi = i };
	mifi_t mif = i;

	KUNIT_ASSERT_EQ(c->n->test, v6 ?
			ppe_test_mc_opt(c, v6, MRT6_DEL_MIF, &mif, sizeof(mif)) :
			ppe_test_mc_opt(c, v6, MRT_DEL_VIF, &vif, sizeof(vif)), 0);
}

/* What the daemon calls the route of a packet. Host 0 stands for all senders, group 0 for all. */
static void ppe_test_mc_name(const struct ppe_test_mpkt *p, struct mfcctl *mf, struct mf6cctl *mf6)
{
	struct in6_addr *src = &mf6->mf6cc_origin.sin6_addr, *dst = &mf6->mf6cc_mcastgrp.sin6_addr;

	ppe_test_mc_addrs(src, dst, p);
	mf->mfcc_origin.s_addr = p->host ? ppe_test_mc_sender(p) : 0;
	mf->mfcc_mcastgrp.s_addr = p->group ? ppe_test_mc_group(p) : 0;
	if (!p->host)
		*src = in6addr_any;
	if (!p->group)
		*dst = in6addr_any;
}

/* Route a packet from an interface to others. @ttl is what it needs to pass there. */
static struct mr_mfc *ppe_test_mc_route(struct ppe_test_mc *c, const struct ppe_test_mpkt *p,
					unsigned int from, u32 to, u8 ttl)
{
	struct mf6cctl mf6 = { .mf6cc_parent = from };
	struct mfcctl mf = { .mfcc_parent = from };
	unsigned int i;

	ppe_test_mc_name(p, &mf, &mf6);
	for (i = 0; i < MAXVIFS; i++)
		if (to & BIT(i)) {
			mf.mfcc_ttls[i] = ttl;
			IF_SET(i, &mf6.mf6cc_ifset);
		}
	c->mfc = NULL;
	KUNIT_ASSERT_EQ(c->n->test, p->v6 ?
			ppe_test_mc_opt(c, true, MRT6_ADD_MFC, &mf6, sizeof(mf6)) :
			ppe_test_mc_opt(c, false, MRT_ADD_MFC, &mf, sizeof(mf)), 0);
	KUNIT_ASSERT_NOT_NULL(c->n->test, c->mfc);

	return c->mfc;
}

static void ppe_test_mc_no_route(struct ppe_test_mc *c, const struct ppe_test_mpkt *p)
{
	struct mf6cctl mf6 = {};
	struct mfcctl mf = {};

	ppe_test_mc_name(p, &mf, &mf6);
	KUNIT_ASSERT_EQ(c->n->test, p->v6 ?
			ppe_test_mc_opt(c, true, MRT6_DEL_MFC, &mf6, sizeof(mf6)) :
			ppe_test_mc_opt(c, false, MRT_DEL_MFC, &mf, sizeof(mf)), 0);
}

static int ppe_test_mc_told(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct ppe_test_mc *c = container_of(nb, struct ppe_test_mc, nb);
	const struct mfc_entry_notifier_info *men = ptr;

	if ((men->info.family == RTNL_FAMILY_IPMR || men->info.family == RTNL_FAMILY_IP6MR) &&
	    (event == FIB_EVENT_ENTRY_ADD || event == FIB_EVENT_ENTRY_REPLACE))
		c->mfc = men->mfc;

	return NOTIFY_DONE;
}

/*
 * Wait until the driver has dealt with all that it was told. Each time it takes the mark of
 * entries that it has no stream for. It may be at work when it is told, so that the first
 * time says nothing.
 */
static void ppe_test_mc_sync(struct ppe_test_mc *c)
{
	struct vif_entry_notifier_info info = {
		.info.family = RTNL_FAMILY_IPMR,
		.dev = ppe_test_net_port(c->n, 5),
		.vif_index = PPE_TEST_MC_NONE,
		.tb_id = RT_TABLE_DEFAULT,
	};
	unsigned int i;

	for (i = 0; i < 2; i++) {
		rtnl_lock();
		c->idle->mfc_flags |= MFC_OFFLOAD;
		rtnl_unlock();
		call_fib_notifiers(&init_net, FIB_EVENT_VIF_DEL, &info.info);
		KUNIT_EXPECT_TRUE(c->n->test,
				  ppe_test_wait(!(READ_ONCE(c->idle->mfc_flags) & MFC_OFFLOAD)));
	}
}

static int ppe_test_mc_tap(struct sk_buff *skb, struct net_device *dev, struct packet_type *pt,
			   struct net_device *orig)
{
	struct ppe_test_mc *c = pt->af_packet_priv;
	static const u8 tail[] = { 1234 >> 8, 1234 & 0xff };
	unsigned int i;
	u8 d[96];

	/* The port of the packets, behind headers of every kind */
	if (skb->pkt_type != PACKET_OUTGOING && skb->len > sizeof(d) &&
	    !skb_copy_bits(skb, 0, d, sizeof(d)))
		for (i = 0; i < sizeof(d) - 1; i++)
			if (!memcmp(d + i, tail, sizeof(tail))) {
				atomic_inc(&c->stack);
				break;
			}
	consume_skb(skb);

	return NET_RX_SUCCESS;
}

static void ppe_test_mc_free(void *data)
{
	struct ppe_test_mc *c = data;
	unsigned int v6;

	dev_remove_pack(&c->tap);
	for (v6 = 0; v6 < 2; v6++)
		if (c->sk[v6])
			sock_release(c->sk[v6]);
	unregister_fib_notifier(&init_net, &c->nb);
}

/* A router with port 5 to the Internet, and no interfaces yet */
static struct ppe_test_mc *ppe_test_mc_start(struct kunit *test)
{
	const struct ppe_test_mpkt idle = { .group = 250, .host = 250 };
	struct ppe_test_mc *c;
	int one = 1, v6;

	if (!IS_ENABLED(CONFIG_IP_MROUTE) || !IS_ENABLED(CONFIG_IPV6_MROUTE))
		kunit_skip(test, "needs CONFIG_IP_MROUTE and CONFIG_IPV6_MROUTE");

	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	c->t = ppe_test_flows_ports(test, BIT(1) | BIT(2) | BIT(5), 1);
	c->n = c->t->n;
	c->ppe = c->n->hw->ppe;
	memcpy(c->peer, ((const u8 []){ 0x02, 0, 0, 0, 0x60, 1 }), ETH_ALEN);
	c->nb.notifier_call = ppe_test_mc_told;
	KUNIT_ASSERT_EQ(test, register_fib_notifier(&init_net, &c->nb, NULL, NULL), 0);
	c->tap = (struct packet_type) {
		.type = htons(ETH_P_ALL),
		.dev = ppe_test_net_port(c->n, 5),
		.func = ppe_test_mc_tap,
		.af_packet_priv = c,
	};
	dev_add_pack(&c->tap);
	ppe_test_at_end(c->n->hw, ppe_test_mc_free, c);

	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET, SOCK_RAW, IPPROTO_IGMP,
					       &c->sk[0]), 0);
	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET6, SOCK_RAW, IPPROTO_ICMPV6,
					       &c->sk[1]), 0);
	for (v6 = 0; v6 < 2; v6++)
		KUNIT_ASSERT_EQ(test, ppe_test_mc_opt(c, v6, v6 ? MRT6_INIT : MRT_INIT, &one,
						      sizeof(one)), 0);
	c->idle = ppe_test_mc_route(c, &idle, PPE_TEST_MC_NONE, 0, 0);
	ppe_test_mc_sync(c);

	return c;
}

static void ppe_test_mc_stop(struct ppe_test_mc *c)
{
	struct ppe_test_net *n = c->n;

	KUNIT_EXPECT_EQ_MSG(n->test, n->hw->m->edma.bad, 0, "%s", n->hw->m->edma.why);
	ppe_test_end_now(n->hw, ppe_test_mc_free, c);
	/* The driver still has to hear of it, or its devices do not go. */
	msleep(50);
	ppe_test_flows_stop(c->t);
	KUNIT_EXPECT_EQ(n->test, ppe_res_used(n->hw->ppe, PPE_RES_VPORT), PPE_TEST_KEPT);
}

/* Interfaces that packets arrive at: the port, its VLAN 7, and a session on either */
static struct net_device *ppe_test_mc_arrive(struct ppe_test_mc *c, bool vlan, bool session)
{
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	struct net_device *port = ppe_test_net_port(c->n, 5), *ppp = NULL;

	c->in = port;
	c->vid = 0;
	c->session = 0;
	if (vlan) {
		KUNIT_ASSERT_EQ(c->n->test, ppe_test_link_add(c->n, PPE_TEST_MC_VLAN, "vlan",
							      &vid7, 1, port), 0);
		c->in = c->n->dev[PPE_TEST_MC_VLAN];
		c->vid = 7;
	}
	if (session) {
		ppp = ppe_test_ppp_add(c->n, c->in, c->peer);
		c->in = ppp;
		c->session = PPE_TEST_PPP_SESSION;
	}

	return ppp;
}

static void ppe_test_mc_leave(struct ppe_test_mc *c, struct net_device *ppp)
{
	if (ppp)
		unregister_netdev(ppp);
	if (c->vid)
		ppe_test_link_del(c->n, PPE_TEST_MC_VLAN);
}

/* A frame of the stream goes out through the stack. Returns what the driver says of it. */
static bool ppe_test_mc_sent(struct ppe_test_mc *c, const struct ppe_test_mpkt *p,
			     const struct net_device *from)
{
	struct sk_buff *skb = alloc_skb(1600, GFP_KERNEL);
	struct net_device *out = c->out;
	bool ret;

	KUNIT_ASSERT_NOT_NULL(c->n->test, skb);
	c->out = (struct net_device *)from;
	skb_put(skb, ppe_test_mc_want(c, p, skb->data));
	c->out = out;
	local_bh_disable();
	ret = ppe_mroute_tx(c->ppe, skb);
	local_bh_enable();
	kfree_skb(skb);

	return ret;
}

/* Give the driver the frame that the test has. It has to leave it alone if it does not take it. */
static u8 ppe_test_mc_turn(struct ppe_test_mc *c, void **data, unsigned int *len)
{
	const struct ppe_test_mframe *f = &c->f;
	__le32 ph[EDMA_PREHEADER_WORDS] = {
		[1] = cpu_to_le32(FIELD_PREP(EDMA_PH_SRC, EDMA_PH_IS_PORT | f->port) |
				  FIELD_PREP(EDMA_PH_DST, EDMA_PH_IS_PORT)),
		[2] = cpu_to_le32((f->tag ? EDMA_PH_CTAG : 0) | (f->stag ? EDMA_PH_STAG : 0)),
		[3] = cpu_to_le32(FIELD_PREP(EDMA_PH_CTAG_TCI, f->tci)),
		[4] = cpu_to_le32(FIELD_PREP(EDMA_RXPH_CPU_CODE, f->code)),
	};
	u8 number;

	local_bh_disable();
	number = ppe_mroute_turn(c->ppe, data, len, ph,
				 f->p.v6 || f->bad_l3 ? 0 : EDMA_RX_L3_OK);
	local_bh_enable();

	return number;
}

/* Is the frame of the test the switch's? What comes out is looked at in either case. */
static bool ppe_test_mc_takes(struct ppe_test_mc *c, const char *what)
{
	struct kunit *test = c->n->test;
	unsigned int len = c->f.len, want;
	struct ppe_lane *l;
	void *data;
	u8 number;

	/* So that a look behind its end is seen */
	u8 *d __free(kfree) = kmemdup(c->f.d, len, GFP_KERNEL);
	u8 *w __free(kfree) = kzalloc(2048, GFP_KERNEL);
	if (!d || !w) {
		KUNIT_FAIL(test, "no memory");
		return false;
	}
	data = d;
	number = ppe_test_mc_turn(c, &data, &len);
	if (!number) {
		KUNIT_EXPECT_PTR_EQ_MSG(test, data, (void *)d, "%s", what);
		KUNIT_EXPECT_EQ_MSG(test, len, c->f.len, "%s", what);
		KUNIT_EXPECT_MEMEQ_MSG(test, d, c->f.d, len, "%s", what);
		return false;
	}

	l = &c->ppe->lanes[number];
	KUNIT_EXPECT_TRUE_MSG(test, l->group, "%s: number %u", what, number);
	KUNIT_EXPECT_PTR_EQ_MSG(test, rcu_access_pointer(l->out), c->out, "%s", what);
	want = ppe_test_mc_want(c, &c->f.p, w);
	KUNIT_EXPECT_EQ_MSG(test, data - (void *)d, c->f.ip - ETH_HLEN, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, len, c->f.len - c->f.ip + ETH_HLEN, "%s", what);
	if (len >= want)
		KUNIT_EXPECT_MEMEQ_MSG(test, (u8 *)data, w, want, "%s", what);

	return true;
}

/* The same for a new frame of a packet */
static bool ppe_test_mc_try(struct ppe_test_mc *c, const struct ppe_test_mpkt *p, const char *what)
{
	ppe_test_mc_frame(c, p, false);

	return ppe_test_mc_takes(c, what);
}

/* The headers that packets of a stream have, and what else they can have there */

enum {
	PPE_TEST_MC_ETH = BIT(0),	/* only without PPPoE */
	PPE_TEST_MC_PPP = BIT(1),	/* only with it */
	PPE_TEST_MC_ALL = PPE_TEST_MC_ETH | PPE_TEST_MC_PPP,
};

#define PPE_TEST_MC_NOT		0xff

static const struct ppe_test_mchange {
	const char *what;
	u8 kinds;
	bool ip;			/* @at counts from there, otherwise from the start */
	u8 at[2];			/* for IPv4 and IPv6 */
	u8 val[2];
} ppe_test_mchanges[] = {
	{ "for one receiver", PPE_TEST_MC_ETH, false, { 0, 0 }, { 0x02, 0x02 } },
	{ "of another server", PPE_TEST_MC_PPP, false, { 11, 11 }, { 0x77, 0x77 } },
	{ "of PPPoE version 2", PPE_TEST_MC_PPP, false, { 14, 14 }, { 0x21, 0x21 } },
	{ "of PPPoE type 2", PPE_TEST_MC_PPP, false, { 14, 14 }, { 0x12, 0x12 } },
	{ "of PPPoE discovery", PPE_TEST_MC_PPP, false, { 15, 15 }, { 0x09, 0x09 } },
	{ "of another session", PPE_TEST_MC_PPP, false, { 16, 16 }, { 0x77, 0x77 } },
	{ "of another session", PPE_TEST_MC_PPP, false, { 17, 17 }, { 0x77, 0x77 } },
	{ "of another PPP protocol", PPE_TEST_MC_PPP, false, { 21, 21 }, { 0x23, 0x23 } },
	{ "of the other IP's PPP", PPE_TEST_MC_PPP, false, { 21, 21 }, { 0x57, 0x21 } },
	{ "of another type", PPE_TEST_MC_ETH, false, { 13, 13 }, { 0x06, 0x06 } },
	{ "of another version", PPE_TEST_MC_ALL, true, { 0, 0 }, { 0x65, 0x40 } },
	{ "with options", PPE_TEST_MC_ALL, true, { 0, PPE_TEST_MC_NOT }, { 0x46 } },
	{ "with too short a header", PPE_TEST_MC_ALL, true, { 0, PPE_TEST_MC_NOT }, { 0x44 } },
	{ "in fragments, the first", PPE_TEST_MC_ALL, true, { 6, PPE_TEST_MC_NOT }, { 0x20 } },
	{ "in fragments, the last", PPE_TEST_MC_ALL, true, { 7, PPE_TEST_MC_NOT }, { 0x01 } },
	{ "in fragments", PPE_TEST_MC_ALL, true, { PPE_TEST_MC_NOT, 6 },
	  { 0, NEXTHDR_FRAGMENT } },
	{ "with an extension", PPE_TEST_MC_ALL, true, { PPE_TEST_MC_NOT, 6 }, { 0, NEXTHDR_HOP } },
	{ "of TCP", PPE_TEST_MC_ALL, true, { 9, 6 }, { IPPROTO_TCP, IPPROTO_TCP } },
	{ "with TTL 1", PPE_TEST_MC_ALL, true, { 8, 7 }, { 1, 1 } },
	{ "with TTL 0", PPE_TEST_MC_ALL, true, { 8, 7 }, { 0, 0 } },
	{ "of another sender", PPE_TEST_MC_ALL, true, { 12, 8 }, { 0x77, 0x77 } },
	{ "of another sender", PPE_TEST_MC_ALL, true, { 15, 23 }, { 0x77, 0x77 } },
	{ "to another group", PPE_TEST_MC_ALL, true, { 16, 24 }, { 0xe7, 0xfd } },
	{ "to another group", PPE_TEST_MC_ALL, true, { 19, 39 }, { 0x77, 0x77 } },
	{ "from another port", PPE_TEST_MC_ALL, true, { 20, 40 }, { 0x77, 0x77 } },
	{ "from another port", PPE_TEST_MC_ALL, true, { 21, 41 }, { 0x77, 0x77 } },
	{ "to another port", PPE_TEST_MC_ALL, true, { 22, 42 }, { 0x77, 0x77 } },
	{ "to another port", PPE_TEST_MC_ALL, true, { 23, 43 }, { 0x77, 0x77 } },
};

static void ppe_test_mc_sum(struct ppe_test_mc *c)
{
	struct iphdr *ip = (void *)(c->f.d + c->f.ip);

	if (c->f.p.v6)
		return;
	ip->check = 0;
	ip->check = ip_fast_csum(ip, 5);
}

/* Everything that tells a frame of a stream from others */
static void ppe_test_mc_changes(struct ppe_test_mc *c, const struct ppe_test_mpkt *p)
{
	unsigned int i, max = c->out->mtu, len;
	struct kunit *test = c->n->test;
	struct ppe_test_mpkt q = *p;
	u16 session = c->session;

	for (i = 0; i < ARRAY_SIZE(ppe_test_mchanges); i++) {
		const struct ppe_test_mchange *x = &ppe_test_mchanges[i];

		if (!(x->kinds & (c->session ? PPE_TEST_MC_PPP : PPE_TEST_MC_ETH)) ||
		    x->at[p->v6] == PPE_TEST_MC_NOT)
			continue;
		ppe_test_mc_frame(c, p, false);
		c->f.d[x->at[p->v6] + (x->ip ? c->f.ip : 0)] = x->val[p->v6];
		if (x->ip)
			ppe_test_mc_sum(c);
		KUNIT_EXPECT_FALSE_MSG(test, ppe_test_mc_takes(c, x->what), "%s", x->what);
	}

	/* In a session, where the route has none, or without the one that it has */
	c->session = session ? 0 : PPE_TEST_PPP_SESSION;
	KUNIT_EXPECT_FALSE(test, ppe_test_mc_try(c, p, "in another kind of frame"));
	c->session = session;

	/* What the switch says about it */
	for (i = 0; i < 8; i++) {
		ppe_test_mc_frame(c, p, false);
		switch (i) {
		case 0:
			c->f.port = 4;
			break;
		case 1:
			c->f.port = 0;
			break;
		case 2:
			c->f.code = 1;
			break;
		case 3:
			c->f.stag = true;
			break;
		case 4:
			c->f.tag = !c->f.tag;
			c->f.tci = 7;
			break;
		case 5:
			c->f.tag = true;
			c->f.tci = 8;
			break;
		case 6:
			/* The priority does not count, and VLAN 0 is none. */
			c->f.tag = true;
			c->f.tci |= 0xe000;
			KUNIT_EXPECT_TRUE(test, ppe_test_mc_takes(c, "with a priority"));
			continue;
		case 7:
			if (p->v6)
				continue;
			c->f.bad_l3 = true;
			break;
		}
		KUNIT_EXPECT_FALSE_MSG(test, ppe_test_mc_takes(c, "said by the switch"), "%u", i);
	}

	/* The longest one, and one that is too long */
	for (i = 0; i < 2; i++) {
		q.len = max + i - sizeof(struct udphdr) -
			(p->v6 ? sizeof(struct ipv6hdr) : sizeof(struct iphdr));
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_mc_try(c, &q, "long"), !i, "%u", max + i);
	}
	q = *p;
	q.ttl = 2;
	KUNIT_EXPECT_TRUE(test, ppe_test_mc_try(c, &q, "with TTL 2"));

	/* It ends too early. The switch has none without a whole Ethernet header. */
	ppe_test_mc_frame(c, p, false);
	len = c->f.ip + (p->v6 ? sizeof(struct ipv6hdr) : sizeof(struct iphdr)) +
	      sizeof(struct udphdr);
	for (i = ETH_HLEN; i < len; i++) {
		c->f.len = i;
		KUNIT_EXPECT_FALSE_MSG(test, ppe_test_mc_takes(c, "that is short"), "%u of %u", i,
				       len);
	}
}

static void ppe_test_mroute_turn(struct kunit *test)
{
	struct ppe_test_mc *c = ppe_test_mc_start(test);
	struct ppe_test_mpkt p, other;
	struct ppe_test_net *n = c->n;
	unsigned int kind, v6;
	struct net_device *ppp;
	struct mr_mfc *mfc;
	long pkt;

	c->out = ppe_test_bridge(n, PPE_TEST_MC_BR, false, false);
	ppe_test_join(n, ppe_test_net_port(n, 1), c->out);
	ppe_test_join(n, ppe_test_net_port(n, 2), c->out);
	ppe_test_settled(n);
	for (kind = 0; kind < 4; kind++) {
		ppp = ppe_test_mc_arrive(c, kind & 1, kind & 2);
		for (v6 = 0; v6 < 2; v6++) {
			p = (struct ppe_test_mpkt) { .v6 = v6, .group = kind + 1, .host = 1,
						     .sport = 5000 };
			ppe_test_mc_vif(c, v6, PPE_TEST_MC_IN, c->in);
			ppe_test_mc_vif(c, v6, PPE_TEST_MC_OUT, c->out);
			mfc = ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_FALSE(test, ppe_test_mc_try(c, &p, "the first one"));

			/* Those are no reason to pass by the stack. */
			other = p;
			other.host = 2;
			KUNIT_EXPECT_FALSE(test, ppe_test_mc_sent(c, &other, c->out));
			KUNIT_EXPECT_FALSE(test, ppe_test_mc_try(c, &other, "without a route"));
			/* The bridge can have the address of its first port. */
			KUNIT_EXPECT_FALSE(test, ppe_test_mc_sent(c, &p,
								  ppe_test_net_port(n, 5)));
			KUNIT_EXPECT_FALSE(test, ppe_test_mc_try(c, &p, "sent by another one"));

			KUNIT_EXPECT_FALSE(test, ppe_test_mc_sent(c, &p, c->out));
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_mc_try(c, &p, "a stream"),
					      "kind %u, IPv%u", kind, v6 ? 6 : 4);
			other = p;
			other.sport++;
			KUNIT_EXPECT_FALSE(test, ppe_test_mc_try(c, &other, "another stream"));
			ppe_test_mc_changes(c, &p);

			pkt = atomic_long_read(&mfc->mfc_un.res.pkt);
			atomic_long_set(&mfc->mfc_un.res.bytes, 0);
			mfc->mfc_un.res.lastuse = jiffies - HZ;
			KUNIT_EXPECT_TRUE(test, ppe_test_mc_try(c, &p, "counted"));
			KUNIT_EXPECT_EQ(test, atomic_long_read(&mfc->mfc_un.res.pkt), pkt + 1);
			KUNIT_EXPECT_EQ(test, atomic_long_read(&mfc->mfc_un.res.bytes),
					c->f.len - c->f.ip);
			KUNIT_EXPECT_TRUE(test, time_after(READ_ONCE(mfc->mfc_un.res.lastuse),
							   jiffies - HZ / 2));

			ppe_test_mc_no_route(c, &p);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_FALSE(test, ppe_test_mc_try(c, &p, "the route is gone"));
			ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_OUT);
			ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_IN);
		}
		ppe_test_mc_sync(c);
		ppe_test_mc_leave(c, ppp);
	}
	ppe_test_mc_stop(c);
}

/* Paths */

/* Take what has left so far. */
static void ppe_test_mc_drain(struct ppe_test_mc *c, struct ppe_test_mout *o)
{
	struct ppe_model *m = c->n->hw->m;
	struct sk_buff_head all;
	struct sk_buff *skb;
	u8 mac[ETH_ALEN];

	ppe_test_mc_mac(mac, &c->f.p);
	__skb_queue_head_init(&all);
	scoped_guard(spinlock_irqsave, &m->lock)
		skb_queue_splice_init(&m->edma.out, &all);
	while ((skb = __skb_dequeue(&all))) {
		unsigned int port = PPE_MODEL_CB(skb)->port;

		if (o && skb->len >= ETH_ZLEN && ether_addr_equal(skb->data, mac)) {
			o->n[port]++;
			o->len[port] = skb->len;
			skb_copy_bits(skb, 0, o->d[port], min(skb->len, sizeof(o->d[port])));
		}
		kfree_skb(skb);
	}
}

static unsigned int ppe_test_mc_places(const struct ppe_test_mout *o)
{
	unsigned int i, n = 0;

	for (i = 0; i < PPE_PORTS; i++)
		n += o->n[i];

	return n;
}

/* The interface of a session here only sends. Give the stack what PPP would. */
static void ppe_test_mc_decap(struct ppe_test_mc *c)
{
	unsigned int len = c->f.len - c->f.ip;
	struct sk_buff *skb = netdev_alloc_skb(c->in, len);

	KUNIT_ASSERT_NOT_NULL(c->n->test, skb);
	skb_put_data(skb, c->f.d + c->f.ip, len);
	skb_reset_mac_header(skb);
	skb->protocol = c->f.p.v6 ? htons(ETH_P_IPV6) : htons(ETH_P_IP);
	local_bh_disable();
	netif_receive_skb(skb);
	local_bh_enable();
}

/*
 * A frame of @p comes in at port 5. See where it leaves, @num times. The @first one is for
 * the stack.
 */
static void ppe_test_mc_pass(struct ppe_test_mc *c, const struct ppe_test_mpkt *p, bool first,
			     unsigned int num, struct ppe_test_mout *o)
{
	struct ppe_test_net *n = c->n;
	struct ppe_model_fwd fwd = {};
	unsigned int i;

	memset(o, 0, sizeof(*o));
	ppe_test_mc_frame(c, p, true);
	ppe_test_hw_sync(n->hw);
	ppe_test_mc_drain(c, NULL);
	if (first && c->session)
		ppe_test_mc_decap(c);
	else
		KUNIT_ASSERT_TRUE(n->test,
				  ppe_test_wait(ppe_model_l2_rx(n->hw->m, 5, c->f.d, c->f.len,
								PPE_HOST_RXDESC(0), &fwd)));
	ppe_test_hw_sync(n->hw);
	for (i = 0; i < 1000 && ppe_test_mc_places(o) < num; i++) {
		usleep_range(50, 100);
		ppe_test_mc_drain(c, o);
	}
	ppe_test_hw_sync(n->hw);
	ppe_test_mc_drain(c, o);
}

enum {
	PPE_TEST_MC_TO_PORT,
	PPE_TEST_MC_TO_VLAN,		/* number 20 of port 2 */
	PPE_TEST_MC_TO_BRIDGE,
	PPE_TEST_MC_TO_SNOOPER,		/* it knows who listens, and who has asked */
	PPE_TEST_MC_TO_FILTER,		/* a bridge with VLANs, in number 1 */
	PPE_TEST_MC_TO_TAG,		/* number 10 of that */
	PPE_TEST_MC_TOS
};

static const char * const ppe_test_mc_to[] = {
	"a port", "a VLAN of a port", "a bridge", "a bridge that knows who listens",
	"a bridge with VLANs", "a VLAN of a bridge",
};

/* Make the interface that packets leave by. Returns at how many places they do. */
static unsigned int ppe_test_mc_depart(struct ppe_test_mc *c, unsigned int to)
{
	struct net_device *one = ppe_test_net_port(c->n, 1), *two = ppe_test_net_port(c->n, 2);
	const struct ppe_test_attr vid[] = {
		PPE_TEST_U16(IFLA_VLAN_ID, 20), PPE_TEST_U16(IFLA_VLAN_ID, 10),
	};
	struct net_device *br, *lane;
	struct kunit *test = c->n->test;
	struct ppe_test_net *n = c->n;
	bool filter = to == PPE_TEST_MC_TO_FILTER || to == PPE_TEST_MC_TO_TAG;
	unsigned int i, v6;

	c->out = two;
	if (to == PPE_TEST_MC_TO_PORT)
		return 1;
	if (to == PPE_TEST_MC_TO_VLAN) {
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_MC_UPPER, "vlan", &vid[0], 1,
							two), 0);
		c->out = n->dev[PPE_TEST_MC_UPPER];
		return 1;
	}

	br = ppe_test_bridge(n, PPE_TEST_MC_BR, filter, to == PPE_TEST_MC_TO_SNOOPER);
	lane = ppe_test_lane_add(n, PPE_TEST_MC_LANE);
	ppe_test_join(n, one, br);
	ppe_test_join(n, two, br);
	ppe_test_join(n, lane, br);
	c->out = br;
	if (to == PPE_TEST_MC_TO_SNOOPER) {
		KUNIT_ASSERT_EQ(test, ppe_test_br_set(n, br, (struct ppe_test_attr)
						      PPE_TEST_U8(IFLA_BR_MCAST_QUERIER, 1)), 0);
		for (v6 = 0; v6 < 2; v6++) {
			const struct ppe_test_mpkt p = { .v6 = v6, .group = to + 1 };
			struct in6_addr src, dst;

			ppe_test_mc_addrs(&src, &dst, &p);
			KUNIT_ASSERT_EQ(test, v6 ?
					ppe_test_mdb6(n, br, two, &dst, 0, MDB_PERMANENT) :
					ppe_test_mdb(n, br, two, NULL, ppe_test_mc_group(&p), 0,
						     MDB_PERMANENT), 0);
			KUNIT_ASSERT_EQ(test, v6 ?
					ppe_test_mdb6(n, br, lane, &dst, 0, MDB_PERMANENT) :
					ppe_test_mdb(n, br, lane, NULL, ppe_test_mc_group(&p), 0,
						     MDB_PERMANENT), 0);
		}
		/* The driver asks once a second whether there is a querier. */
		KUNIT_ASSERT_TRUE(test, ppe_test_wait(ppe_bridge_find(n->hw->ppe, br)->queriers ==
						      (PPE_QUERIER_V4 | PPE_QUERIER_V6)));
	}
	if (to == PPE_TEST_MC_TO_TAG) {
		struct net_device *all[] = { one, two, lane, br };

		for (i = 0; i < ARRAY_SIZE(all); i++)
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, all[i], 10, i == 1 ?
							    BRIDGE_VLAN_INFO_UNTAGGED : 0), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_MC_UPPER, "vlan", &vid[1], 1,
							br), 0);
		c->out = n->dev[PPE_TEST_MC_UPPER];
	}
	ppe_test_settled(n);

	return to == PPE_TEST_MC_TO_SNOOPER ? 2 : 3;
}

static void ppe_test_mc_return(struct ppe_test_mc *c, unsigned int to)
{
	if (c->n->dev[PPE_TEST_MC_UPPER])
		ppe_test_link_del(c->n, PPE_TEST_MC_UPPER);
	if (to >= PPE_TEST_MC_TO_BRIDGE) {
		ppe_test_link_del(c->n, PPE_TEST_MC_LANE);
		ppe_test_link_del(c->n, PPE_TEST_MC_BR);
	}
	ppe_test_settled(c->n);
}

/* Are the frames that left at each place the same, as far as both have some there? */
static void ppe_test_mc_same(struct kunit *test, const struct ppe_test_mout *one,
			     const struct ppe_test_mout *two, const char *what)
{
	unsigned int i;

	for (i = 0; i < PPE_PORTS; i++) {
		KUNIT_EXPECT_EQ_MSG(test, two->n[i], one->n[i], "%s: place %u", what, i);
		if (!one->n[i] || !two->n[i])
			continue;
		KUNIT_EXPECT_EQ_MSG(test, two->len[i], one->len[i], "%s: place %u", what, i);
		KUNIT_EXPECT_MEMEQ_MSG(test, two->d[i], one->d[i], min(one->len[i], 256),
				       "%s: place %u", what, i);
	}
}

/* The second frame of a stream passes by the stack, and nothing else is different. */
static void ppe_test_mroute_paths(struct kunit *test)
{
	struct ppe_test_mc *c = ppe_test_mc_start(test);
	unsigned int to, kind, v6, k, num, stack;
	struct ppe_test_mout *one, *two;
	struct ppe_test_mpkt p;
	struct net_device *ppp;
	struct mr_mfc *mfc;
	u8 *want;

	one = kunit_kzalloc(test, sizeof(*one), GFP_KERNEL);
	two = kunit_kzalloc(test, sizeof(*two), GFP_KERNEL);
	want = kunit_kzalloc(test, 2048, GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, one && two && want);
	for (to = 0; to < PPE_TEST_MC_TOS; to++) {
		num = ppe_test_mc_depart(c, to);
		for (kind = 0; kind < 4; kind++) {
			ppp = ppe_test_mc_arrive(c, kind & 1, kind & 2);
			for (v6 = 0; v6 < 2; v6++) {
				char what[80];

				snprintf(what, sizeof(what), "IPv%u from%s%s to %s", v6 ? 6 : 4,
					 kind & 1 ? " a VLAN" : "", kind & 2 ? " a session" : "",
					 ppe_test_mc_to[to]);
				p = (struct ppe_test_mpkt) { .v6 = v6, .group = to + 1, .host = 1,
							     .sport = 6000 };
				ppe_test_mc_vif(c, v6, PPE_TEST_MC_IN, c->in);
				ppe_test_mc_vif(c, v6, PPE_TEST_MC_OUT, c->out);
				mfc = ppe_test_mc_route(c, &p, PPE_TEST_MC_IN,
							BIT(PPE_TEST_MC_OUT), 1);
				ppe_test_mc_sync(c);

				ppe_test_mc_pass(c, &p, true, num, one);
				KUNIT_EXPECT_EQ_MSG(test, ppe_test_mc_places(one), num, "%s", what);
				for (k = 0; k < 3; k++) {
					stack = atomic_read(&c->stack);
					ppe_test_mc_pass(c, &p, false, num, two);
					KUNIT_EXPECT_EQ_MSG(test, atomic_read(&c->stack), stack,
							    "%s: frame %u", what, k + 2);
					ppe_test_mc_same(test, one, two, what);
				}
				/* The kernel has counted them all, and says who does the work. */
				KUNIT_EXPECT_EQ_MSG(test, atomic_long_read(&mfc->mfc_un.res.pkt), 4,
						    "%s", what);
				KUNIT_EXPECT_EQ_MSG(test, atomic_long_read(&mfc->mfc_un.res.bytes),
						    4 * ppe_test_mc_ip(want, &p, false), "%s",
						    what);
				ppe_test_mc_sync(c);
				KUNIT_EXPECT_TRUE_MSG(test, mfc->mfc_flags & MFC_OFFLOAD, "%s",
						      what);

				ppe_test_mc_no_route(c, &p);
				ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_OUT);
				ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_IN);
			}
			ppe_test_mc_sync(c);
			ppe_test_mc_leave(c, ppp);
		}
		ppe_test_mc_return(c, to);
	}
	ppe_test_mc_stop(c);
}

/* Changes */

/* A stream begins, or it cannot. */
static bool ppe_test_mc_begins(struct ppe_test_mc *c, const struct ppe_test_mpkt *p)
{
	ppe_test_mc_sent(c, p, c->out);

	return ppe_test_mc_try(c, p, "it begins");
}

/* Port 5 to a bridge of two ports, for one of the two families or for both */
static struct ppe_test_mc *ppe_test_mc_home(struct kunit *test, unsigned int families)
{
	struct ppe_test_mc *c = ppe_test_mc_start(test);
	unsigned int v6;

	c->in = ppe_test_net_port(c->n, 5);
	c->out = ppe_test_bridge(c->n, PPE_TEST_MC_BR, false, false);
	ppe_test_join(c->n, ppe_test_net_port(c->n, 1), c->out);
	ppe_test_join(c->n, ppe_test_net_port(c->n, 2), c->out);
	ppe_test_settled(c->n);
	for (v6 = 0; v6 < 2; v6++) {
		if (!(families & BIT(v6)))
			continue;
		ppe_test_mc_vif(c, v6, PPE_TEST_MC_IN, c->in);
		ppe_test_mc_vif(c, v6, PPE_TEST_MC_OUT, c->out);
	}

	return c;
}

/* What the daemon does, in every order */
static void ppe_test_mroute_events(struct kunit *test)
{
	struct ppe_test_mc *c = ppe_test_mc_home(test, 0);
	const u32 both = BIT(PPE_TEST_MC_OUT) | BIT(PPE_TEST_MC_SECOND), one = BIT(PPE_TEST_MC_OUT);
	struct ppe_test_mpkt p = { .group = 1, .host = 1, .sport = 7000 };
	unsigned int v6, order, i;
	static const u8 orders[][3] = {
		{ 0, 1, 2 }, { 0, 2, 1 }, { 1, 0, 2 }, { 1, 2, 0 }, { 2, 0, 1 }, { 2, 1, 0 },
	};

	for (v6 = 0; v6 < 2; v6++) {
		p.v6 = v6;
		for (order = 0; order < ARRAY_SIZE(orders); order++) {
			for (i = 0; i < 3; i++) {
				ppe_test_mc_sync(c);
				KUNIT_EXPECT_FALSE_MSG(test, ppe_test_mc_begins(c, &p),
						       "order %u, %u", order, i);
				if (orders[order][i] == 2)
					ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, one, 1);
				else
					ppe_test_mc_vif(c, v6, orders[order][i],
							orders[order][i] ? c->out : c->in);
			}
			ppe_test_mc_sync(c);
			/* The kernel only takes an output that is there already. */
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_mc_begins(c, &p),
					    order == 0 || order == 2 || order == 3, "order %u",
					    order);
			for (i = 0; i < 3; i++) {
				if (orders[order][i] == 2)
					ppe_test_mc_no_route(c, &p);
				else
					ppe_test_mc_no_vif(c, v6, orders[order][i]);
				ppe_test_mc_sync(c);
				KUNIT_EXPECT_FALSE_MSG(test, ppe_test_mc_begins(c, &p),
						       "order %u, %u gone", order, i);
			}
		}

		/* A route that changes, with the same entry of the kernel */
		ppe_test_mc_vif(c, v6, PPE_TEST_MC_IN, c->in);
		ppe_test_mc_vif(c, v6, PPE_TEST_MC_OUT, c->out);
		ppe_test_mc_vif(c, v6, PPE_TEST_MC_SECOND, ppe_test_net_port(c->n, 3));
		for (i = 0; i < 6; i++) {
			static const char * const what[] = {
				"one output", "two outputs", "one again", "from elsewhere",
				"no output", "one at last",
			};

			ppe_test_mc_route(c, &p, i == 3 ? PPE_TEST_MC_SECOND : PPE_TEST_MC_IN,
					  i == 1 ? both : i == 4 ? 0 : one, 1);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_mc_begins(c, &p),
					    i == 0 || i == 2 || i == 5, "%s", what[i]);
		}
		/* A packet needs more than one hop that is left. IPv6 has no such limit. */
		if (!v6) {
			ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, one, 2);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_FALSE(test, ppe_test_mc_begins(c, &p));
			ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, one, 1);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p));
		}
		ppe_test_mc_no_route(c, &p);
	}
	/* The daemon ends with all that it has. */
	ppe_test_mc_stop(c);
}

/* An interface of another table, which can have the same number */
static void ppe_test_mc_elsewhere(struct ppe_test_mc *c, bool v6, bool add)
{
	struct vif_entry_notifier_info info = {
		.info.family = v6 ? RTNL_FAMILY_IP6MR : RTNL_FAMILY_IPMR,
		.dev = ppe_test_net_port(c->n, 2),
		.vif_index = PPE_TEST_MC_OUT,
		.tb_id = 100,
	};

	call_fib_notifiers(&init_net, add ? FIB_EVENT_VIF_ADD : FIB_EVENT_VIF_DEL, &info.info);
	ppe_test_mc_sync(c);
}

/* Interfaces and routes that are not for the packets of the test */
static void ppe_test_mroute_others(struct kunit *test)
{
	struct ppe_test_mc *c = ppe_test_mc_home(test, 0);
	struct ppe_test_mpkt p = { .group = 1, .host = 1, .sport = 7000 }, all;
	unsigned int v6, i;

	for (v6 = 0; v6 < 2; v6++) {
		p.v6 = v6;
		/* The interface of the other table is told first, and then last. */
		for (i = 0; i < 2; i++) {
			if (!i)
				ppe_test_mc_elsewhere(c, v6, true);
			ppe_test_mc_vif(c, v6, PPE_TEST_MC_IN, c->in);
			ppe_test_mc_vif(c, v6, PPE_TEST_MC_OUT, c->out);
			if (i)
				ppe_test_mc_elsewhere(c, v6, true);
			ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_mc_begins(c, &p), "IPv%u, order %u",
					      v6 ? 6 : 4, i);
			ppe_test_mc_elsewhere(c, v6, false);
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_mc_try(c, &p, "of this table"),
					      "IPv%u, order %u", v6 ? 6 : 4, i);
			ppe_test_mc_no_route(c, &p);

			/* A route for all senders, or for all groups, is not one for a stream. */
			all = p;
			if (i)
				all.group = 0;
			else
				all.host = 0;
			ppe_test_mc_route(c, &all, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_FALSE(test, ppe_test_mc_begins(c, &p));
			ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p));
			ppe_test_mc_no_route(c, &all);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_TRUE(test, ppe_test_mc_try(c, &p, "of its own route"));
			ppe_test_mc_no_route(c, &p);
			ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_OUT);
			ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_IN);
		}
	}
	ppe_test_mc_stop(c);
}

/* Number of the interface that packets leave by, or of one that nothing leaves by */
static u8 ppe_test_mc_number(struct ppe_test_mc *c, const struct net_device *out)
{
	const struct ppe_res *r = &c->ppe->res[PPE_RES_VPORT];
	unsigned int i;

	for (i = r->base; i < r->base + r->count; i++)
		if (c->ppe->lanes[i].group && rcu_access_pointer(c->ppe->lanes[i].out) == out)
			return i;

	return 0;
}

/* A packet is freed, or is nobody's while it waits to be sent. */
static void ppe_test_mc_gone(struct sk_buff *skb)
{
	atomic_inc(skb_shinfo(skb)->destructor_arg);
}

/* The host gets a routed packet back. Returns whether it was one, and where it left. */
static bool ppe_test_mc_back(struct ppe_test_mc *c, const struct ppe_test_mpkt *p, u8 number,
			     u8 code, struct ppe_test_mout *o)
{
	struct sk_buff *skb = alloc_skb(1600 + NET_SKB_PAD, GFP_KERNEL);
	atomic_t gone = ATOMIC_INIT(0);
	struct kunit *test = c->n->test;
	bool ret;

	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_reserve(skb, NET_SKB_PAD);
	skb_shinfo(skb)->destructor_arg = &gone;
	skb->destructor = ppe_test_mc_gone;
	memset(o, 0, sizeof(*o));
	ppe_test_mc_frame(c, p, false);
	ppe_test_mc_drain(c, NULL);
	skb_put(skb, ppe_test_mc_want(c, p, skb->data));
	local_bh_disable();
	rcu_read_lock();
	ret = ppe_mroute_rx(c->ppe, skb, number, code);
	rcu_read_unlock();
	local_bh_enable();
	ppe_test_hw_sync(c->n->hw);
	ppe_test_mc_drain(c, o);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(atomic_read(&gone) == ret));
	if (!ret)
		kfree_skb(skb);
	KUNIT_EXPECT_EQ(test, atomic_read(&gone), 1);

	return ret;
}

/*
 * What the host gets back leaves by the interface. The ports do not send what the switch has
 * sent there: a frame that it has forwarded to the group, or any if it floods the bridge.
 */
static void ppe_test_mroute_back(struct kunit *test)
{
	struct ppe_test_mc *c = ppe_test_mc_home(test, 3);
	struct ppe_test_mpkt p = { .group = 1, .host = 1, .sport = 7000 };
	struct net_device *br = c->out, *port = ppe_test_net_port(c->n, 1);
	struct ppe_test_mout *o = kunit_kzalloc(test, sizeof(*o), GFP_KERNEL);
	unsigned int v6, i;
	u8 number;

	KUNIT_ASSERT_NOT_NULL(test, o);
	KUNIT_ASSERT_EQ(test, ppe_test_master(c->n, port, NULL), 0);
	ppe_test_settled(c->n);
	for (v6 = 0; v6 < 2; v6++) {
		p.v6 = v6;
		for (i = 0; i < 4; i++) {
			c->out = i & 1 ? port : br;
			if (i == 1)
				ppe_test_mc_vif(c, v6, PPE_TEST_MC_SECOND, port);
			ppe_test_mc_route(c, &p, PPE_TEST_MC_IN,
					  BIT(i & 1 ? PPE_TEST_MC_SECOND : PPE_TEST_MC_OUT), 1);
			ppe_test_mc_sync(c);
			number = ppe_test_mc_number(c, c->out);
			KUNIT_ASSERT_NE(test, number, 0);
			KUNIT_EXPECT_TRUE(test, ppe_test_mc_back(c, &p, number,
								 i & 2 ? EDMA_CODE_GROUP : 0, o));
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_mc_places(o), i == 1, "IPv%u, %u",
					    v6 ? 6 : 4, i);
			KUNIT_EXPECT_EQ_MSG(test, o->n[1], i == 1, "IPv%u, %u", v6 ? 6 : 4, i);
		}
		ppe_test_mc_no_route(c, &p);
		ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_SECOND);
	}
	ppe_test_mc_sync(c);

	/*
	 * Its interface is gone, and the frame with it. A number of another kind is not for
	 * this.
	 */
	number = ppe_test_mc_number(c, NULL);
	KUNIT_ASSERT_NE(test, number, 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_mc_back(c, &p, number, 0, o));
	KUNIT_EXPECT_EQ(test, ppe_test_mc_places(o), 0);
	KUNIT_EXPECT_FALSE(test, ppe_test_mc_back(c, &p, 1, 0, o));
	KUNIT_EXPECT_EQ(test, ppe_test_mc_places(o), 0);
	c->out = br;
	ppe_test_mc_stop(c);
}

/* Frames to a group from which no stream begins, while there is a route */
static void ppe_test_mroute_odd(struct kunit *test)
{
	struct ppe_test_mc *c = ppe_test_mc_home(test, 3);
	struct ppe_test_mpkt p = { .group = 1, .host = 1, .sport = 7000 };
	static const u16 types[] = { ETH_P_ARP, ETH_P_TSN, ETH_P_8021Q, ETH_P_802_3_MIN };
	unsigned int v6, i, l4;
	struct sk_buff *skb;

	for (v6 = 0; v6 < 2; v6++) {
		p.v6 = v6;
		ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
		ppe_test_mc_sync(c);
		l4 = ETH_HLEN + (v6 ? sizeof(struct ipv6hdr) : sizeof(struct iphdr));
		/* Another protocol, and then one whose headers are not all in one piece */
		for (i = 0; i < ARRAY_SIZE(types) + l4 + 4; i++) {
			skb = alloc_skb(1600, GFP_KERNEL);
			KUNIT_ASSERT_NOT_NULL(test, skb);
			skb_put(skb, ppe_test_mc_want(c, &p, skb->data));
			if (i < ARRAY_SIZE(types))
				put_unaligned_be16(types[i], skb->data + 2 * ETH_ALEN);
			else
				skb_trim(skb, i - ARRAY_SIZE(types));
			local_bh_disable();
			KUNIT_EXPECT_FALSE(test, ppe_mroute_tx(c->ppe, skb));
			local_bh_enable();
			kfree_skb(skb);
			KUNIT_EXPECT_FALSE_MSG(test, ppe_test_mc_try(c, &p, "after an odd one"),
					       "IPv%u, %u", v6 ? 6 : 4, i);
		}
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p));
	}
	ppe_test_mc_stop(c);
}

/* Memory that is not there costs time, but no route. */
static void ppe_test_mroute_memory(struct kunit *test)
{
	static const char * const at[] = {
		"ppe_mroute_event", "ppe_mroute_work", "ppe_mroute_tx",
	};
	struct ppe_test_mpkt p = { .group = 1, .host = 1, .sport = 7000 };
	struct ppe_test_mc *c = ppe_test_mc_home(test, 0);
	struct ppe_test_fail fail;
	unsigned int v6, i;

	for (v6 = 0; v6 < 2; v6++) {
		p.v6 = v6;
		for (i = 0; i < ARRAY_SIZE(at); i++) {
			ppe_test_fail_under(test, &fail, PPE_TEST_SLAB, at[i]);
			ppe_test_mc_vif(c, v6, PPE_TEST_MC_IN, c->in);
			ppe_test_mc_vif(c, v6, PPE_TEST_MC_OUT, c->out);
			ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
			/* The last one needs the route, which the others do not let in. */
			if (i == 2)
				ppe_test_mc_sync(c);
			else
				KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(atomic_read(&fail.hits)),
						      "%s", at[i]);
			KUNIT_EXPECT_FALSE_MSG(test, ppe_test_mc_begins(c, &p), "%s", at[i]);
			KUNIT_EXPECT_GT_MSG(test, ppe_test_fail_stop(&fail), 0, "%s", at[i]);
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(ppe_test_mc_begins(c, &p)), "%s",
					      at[i]);
			ppe_test_mc_no_route(c, &p);
			ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_OUT);
			ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_IN);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_FALSE_MSG(test, ppe_test_mc_begins(c, &p), "%s", at[i]);
		}
	}
	ppe_test_mc_stop(c);
}

/* Routes of a family that nobody has, which change while the kernel gives all of them out */
static struct {
	unsigned int seq;
	unsigned int times;
} ppe_test_mc_other;

static unsigned int ppe_test_mc_other_seq(const struct net *net)
{
	return ppe_test_mc_other.seq;
}

static int ppe_test_mc_other_dump(struct net *net, struct notifier_block *nb,
				  struct netlink_ext_ack *extack)
{
	if (ppe_test_mc_other.times) {
		ppe_test_mc_other.seq++;
		WRITE_ONCE(ppe_test_mc_other.times, ppe_test_mc_other.times - 1);
	}

	return 0;
}

static void ppe_test_mc_other_end(void *data)
{
	fib_notifier_ops_unregister(data);
	/* A dump may still be at it. */
	synchronize_rcu();
}

/*
 * The driver asks for all routes again if it has missed one. If they change meanwhile it gets
 * some of them twice, and after five times none.
 */
static void ppe_test_mroute_again(struct kunit *test)
{
	static const struct fib_notifier_ops tmpl = {
		.family = AF_ALG,
		.fib_seq_read = ppe_test_mc_other_seq,
		.fib_dump = ppe_test_mc_other_dump,
	};
	struct ppe_test_mpkt p[2] = {
		{ .v6 = false, .group = 1, .host = 1, .sport = 7000 },
		{ .v6 = true, .group = 1, .host = 1, .sport = 7000 },
	};
	static const u8 times[] = { 1, 4, 5, 7, 1, 7 };
	struct ppe_test_mc *c = ppe_test_mc_home(test, 3);
	struct fib_notifier_ops *ops;
	struct fib_notifier_info info = { .family = RTNL_FAMILY_IPMR };
	struct ppe_test_fail fail, more;
	unsigned int i, v6;

	ops = fib_notifier_ops_register(&tmpl, &init_net);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ops);
	ppe_test_at_end(c->n->hw, ppe_test_mc_other_end, ops);
	for (v6 = 0; v6 < 2; v6++)
		ppe_test_mc_route(c, &p[v6], PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
	ppe_test_mc_sync(c);

	for (i = 0; i < ARRAY_SIZE(times); i++) {
		for (v6 = 0; v6 < 2; v6++)
			KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p[v6]));
		WRITE_ONCE(ppe_test_mc_other.times, times[i]);
		/* The last two times there is no memory either to say that it begins again. */
		if (i >= 4)
			ppe_test_fail_under(test, &more, PPE_TEST_SLAB, "ppe_mroute_again");
		ppe_test_fail_under(test, &fail, PPE_TEST_SLAB, "ppe_mroute_event");
		call_fib_notifiers(&init_net, FIB_EVENT_VIF_DEL, &info);
		KUNIT_EXPECT_GT(test, ppe_test_fail_stop(&fail), 0);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(!READ_ONCE(ppe_test_mc_other.times)),
				      "%u times", times[i]);
		/* It is told after it was given them for the last time. */
		if (i >= 4) {
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(atomic_read(&more.hits)));
			KUNIT_EXPECT_GT(test, ppe_test_fail_stop(&more), 0);
		}
		ppe_test_mc_sync(c);
		for (v6 = 0; v6 < 2; v6++)
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_mc_begins(c, &p[v6]),
					      "%u times, IPv%u", times[i], v6 ? 6 : 4);
	}

	/* What has nothing to do with it changes nothing. */
	call_fib_notifiers(&init_net, FIB_EVENT_RULE_ADD, &info);
	call_fib_notifiers(&init_net, FIB_EVENT_NH_ADD, &info);
	ppe_test_mc_sync(c);
	for (v6 = 0; v6 < 2; v6++)
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_try(c, &p[v6], "after other events"));

	/* Each is there once, and goes at once. */
	for (v6 = 0; v6 < 2; v6++) {
		ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_OUT);
		ppe_test_mc_sync(c);
		KUNIT_EXPECT_FALSE(test, ppe_test_mc_try(c, &p[v6], "without its output"));
		KUNIT_EXPECT_FALSE(test, ppe_test_mc_begins(c, &p[v6]));
	}
	ppe_test_end_now(c->n->hw, ppe_test_mc_other_end, ops);
	ppe_test_mc_stop(c);
}

/* Interfaces that packets come from and that the switch cannot tell them by */
static void ppe_test_mroute_inputs(struct kunit *test)
{
	static const char * const what[] = {
		"a tag of the provider's", "another device", "its VLAN", "a session there",
		"PPP that says nothing", "PPP over something else", "a session that is down",
	};
	const struct ppe_test_attr stag[] = {
		PPE_TEST_U16(IFLA_VLAN_ID, 7),
		PPE_TEST_U16(IFLA_VLAN_PROTOCOL, htons(ETH_P_8021AD)),
	};
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	struct ppe_test_mc *c = ppe_test_mc_home(test, 0);
	struct ppe_test_mpkt p = { .group = 1, .host = 1, .sport = 7000 };
	struct net_device *port = c->in, *lane, *dev, *ppp = NULL;
	struct ppe_test_net *n = c->n;
	unsigned int v6, i;

	lane = ppe_test_lane_add(n, PPE_TEST_MC_LANE);
	for (v6 = 0; v6 < 2; v6++) {
		p.v6 = v6;
		ppe_test_mc_vif(c, v6, PPE_TEST_MC_OUT, c->out);
		for (i = 0; i < ARRAY_SIZE(what); i++) {
			dev = lane;
			if (i == 0 || i == 2 || i == 5) {
				KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_MC_VLAN, "vlan",
									i ? &vid7 : stag, i ? 1 : 2,
									i == 2 ? lane : port), 0);
				dev = n->dev[PPE_TEST_MC_VLAN];
			} else if (i == 3 || i == 6) {
				ppp = ppe_test_ppp_add(n, i == 3 ? lane : port, c->peer);
				dev = ppp;
			}
			if (i == 4 || i == 5)
				dev->type = ARPHRD_PPP;
			if (i == 6)
				ppe_test_ppp_session(ppp, 0);
			ppe_test_mc_vif(c, v6, PPE_TEST_MC_IN, dev);
			ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_FALSE_MSG(test, ppe_test_mc_begins(c, &p), "%s", what[i]);
			ppe_test_mc_no_route(c, &p);
			ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_IN);
			ppe_test_mc_sync(c);
			if (i == 4 || i == 5)
				dev->type = ARPHRD_ETHER;
			if (i == 3 || i == 6)
				unregister_netdev(ppp);
			else if (dev != lane)
				ppe_test_link_del(n, PPE_TEST_MC_VLAN);
		}

		/* The port itself, also when it has no IPv6 any more */
		ppe_test_mc_vif(c, v6, PPE_TEST_MC_IN, port);
		ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
		if (v6) {
			rtnl_lock();
			KUNIT_EXPECT_EQ(test, dev_set_mtu(port, IPV6_MIN_MTU - 1), 0);
			rtnl_unlock();
		}
		ppe_test_mc_sync(c);
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p));
		ppe_test_mc_no_route(c, &p);
		ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_IN);
		ppe_test_mc_sync(c);
	}
	rtnl_lock();
	KUNIT_EXPECT_EQ(test, dev_set_mtu(port, ETH_DATA_LEN), 0);
	rtnl_unlock();

	/* An interface with an MTU below 68 has no IPv4 any more, and its route stays. */
	p.v6 = false;
	ppe_test_mc_arrive(c, true, false);
	ppe_test_mc_vif(c, false, PPE_TEST_MC_IN, c->in);
	ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
	rtnl_lock();
	KUNIT_EXPECT_EQ(test, dev_set_mtu(c->in, 67), 0);
	KUNIT_EXPECT_NULL(test, __in_dev_get_rtnl(c->in));
	rtnl_unlock();
	ppe_test_mc_sync(c);
	KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p));
	ppe_test_mc_no_route(c, &p);
	ppe_test_mc_no_vif(c, false, PPE_TEST_MC_IN);
	ppe_test_mc_sync(c);
	ppe_test_mc_leave(c, NULL);

	/* PPP dials again, and keeps its interface. */
	ppp = ppe_test_mc_arrive(c, false, true);
	for (v6 = 0; v6 < 2; v6++) {
		p.v6 = v6;
		ppe_test_mc_vif(c, v6, PPE_TEST_MC_IN, ppp);
		ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
		ppe_test_mc_sync(c);
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p));
		ppe_test_ppp_session(ppp, ++c->session);
		KUNIT_EXPECT_FALSE(test, ppe_test_mc_begins(c, &p));
		ppe_test_mc_sync(c);
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p));
		c->session--;
		KUNIT_EXPECT_FALSE(test, ppe_test_mc_try(c, &p, "of the last session"));
		c->session++;
		ppe_test_mc_no_route(c, &p);
		ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_IN);
		ppe_test_mc_sync(c);
	}
	ppe_test_mc_leave(c, ppp);
	ppe_test_mc_stop(c);
}

/* Somebody in the router who has joined the group, and takes a port of it, or none (0) */
static struct socket *ppe_test_mc_listen(struct ppe_test_mc *c, const struct ppe_test_mpkt *p,
					 u16 port)
{
	struct ip_mreqn mreq = {
		.imr_multiaddr.s_addr = ppe_test_mc_group(p),
		.imr_ifindex = c->in->ifindex,
	};
	struct ipv6_mreq mreq6 = { .ipv6mr_ifindex = c->in->ifindex };
	struct sockaddr_storage any = {};
	struct kunit *test = c->n->test;
	struct in6_addr src;
	struct socket *sk;

	if (p->v6)
		*(struct sockaddr_in6 *)&any = (struct sockaddr_in6) {
			.sin6_family = AF_INET6, .sin6_port = htons(port),
		};
	else
		*(struct sockaddr_in *)&any = (struct sockaddr_in) {
			.sin_family = AF_INET, .sin_port = htons(port),
		};
	ppe_test_mc_addrs(&src, &mreq6.ipv6mr_multiaddr, p);
	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, p->v6 ? AF_INET6 : AF_INET, SOCK_DGRAM,
					       IPPROTO_UDP, &sk), 0);
	KUNIT_EXPECT_EQ(test, p->v6 ?
			sk->ops->setsockopt(sk, SOL_IPV6, IPV6_ADD_MEMBERSHIP,
					    KERNEL_SOCKPTR(&mreq6), sizeof(mreq6)) :
			sk->ops->setsockopt(sk, SOL_IP, IP_ADD_MEMBERSHIP, KERNEL_SOCKPTR(&mreq),
					    sizeof(mreq)), 0);
	if (port)
		KUNIT_EXPECT_EQ(test, kernel_bind(sk, (void *)&any, p->v6 ?
						  sizeof(struct sockaddr_in6) :
						  sizeof(struct sockaddr_in)), 0);

	return sk;
}

/* What ends a stream, and when it can begin again */
static void ppe_test_mroute_ends(struct kunit *test)
{
	struct ppe_test_mc *c = ppe_test_mc_home(test, 3);
	struct ppe_test_mpkt p[2] = {
		{ .v6 = false, .group = 1, .host = 1, .sport = 7000 },
		{ .v6 = true, .group = 1, .host = 1, .sport = 7000 },
	};
	struct ppe_test_net *n = c->n;
	struct socket *daemon, *stranger, *other;
	unsigned int v6, i, begun;
	struct mr_mfc *mfc[2];
	unsigned long was;
	u8 mac[ETH_ALEN];

	for (v6 = 0; v6 < 2; v6++)
		mfc[v6] = ppe_test_mc_route(c, &p[v6], PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
	ppe_test_mc_sync(c);

	/* The rules change. What they have let through before may still be on its way. */
	for (v6 = 0; v6 < 2; v6++)
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p[v6]));
	was = jiffies;
	ppe_mroute_forget(c->ppe);
	for (v6 = 0; v6 < 2; v6++) {
		KUNIT_EXPECT_FALSE(test, ppe_test_mc_try(c, &p[v6], "forgotten"));
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_mc_begins(c, &p[v6])));
		KUNIT_EXPECT_GE(test, jiffies - was, HZ / 10);
		KUNIT_EXPECT_LT(test, jiffies - was, HZ);
	}

	/*
	 * Somebody in the router needs the packets. The daemon has joined the group too, for
	 * others, and has no use for them.
	 */
	for (v6 = 0; v6 < 2; v6++) {
		daemon = ppe_test_mc_listen(c, &p[v6], 0);
		stranger = ppe_test_mc_listen(c, &p[v6], PPE_TEST_MC_PORT + 1);
		ppe_test_mc_sync(c);
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p[v6]));
		msleep(1500);
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_try(c, &p[v6], "not heard"));
		other = ppe_test_mc_listen(c, &p[v6], PPE_TEST_MC_PORT);
		/* Nobody tells the driver. It looks every second. */
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(!ppe_test_mc_try(c, &p[v6], "heard")));
		KUNIT_EXPECT_FALSE(test, ppe_test_mc_begins(c, &p[v6]));
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p[!v6]));
		/* With a static route it is alone. */
		sock_release(daemon);
		sock_release(stranger);
		msleep(1500);
		KUNIT_EXPECT_FALSE(test, ppe_test_mc_begins(c, &p[v6]));
		sock_release(other);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_mc_begins(c, &p[v6])));
	}

	/* The interface that they leave by changes. */
	ether_addr_copy(mac, c->out->dev_addr);
	mac[5] ^= 1;
	rtnl_lock();
	KUNIT_EXPECT_EQ(test, dev_set_mac_address(c->out, &(struct sockaddr_storage) {
		.ss_family = ARPHRD_ETHER,
		.__data = { mac[0], mac[1], mac[2], mac[3], mac[4], mac[5] },
	}, NULL), 0);
	KUNIT_EXPECT_EQ(test, dev_set_mtu(c->out, 1000), 0);
	rtnl_unlock();
	ppe_test_mc_sync(c);
	for (v6 = 0; v6 < 2; v6++) {
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p[v6]));
		ppe_test_mc_changes(c, &p[v6]);
	}

	/* As many as there is room for, and one more */
	ppe_mroute_forget(c->ppe);
	msleep(110);
	for (i = 0, begun = 0; i < 70; i++) {
		p[0].sport = 8000 + i;
		begun += ppe_test_mc_begins(c, &p[0]);
	}
	KUNIT_EXPECT_EQ(test, begun, 64);
	ppe_test_mc_sync(c);

	/* All but one of these stand still for ten seconds. */
	p[0].sport = 8000;
	was = jiffies;
	for (i = 0; i < 45; i++) {
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_try(c, &p[0], "goes on"));
		msleep(250);
		if (time_before(jiffies, was + 9 * HZ))
			KUNIT_EXPECT_TRUE(test, mfc[0]->mfc_flags & MFC_OFFLOAD);
	}
	KUNIT_EXPECT_TRUE(test, mfc[0]->mfc_flags & MFC_OFFLOAD);
	KUNIT_EXPECT_FALSE(test, mfc[1]->mfc_flags & MFC_OFFLOAD);
	p[0].sport = 8001;
	KUNIT_EXPECT_FALSE(test, ppe_test_mc_try(c, &p[0], "was idle"));
	p[0].sport = 8069;
	KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p[0]));

	/* Without a flowtable nothing passes by the stack. */
	while (!list_empty(&c->t->hook.ops_list))
		ppe_test_flow_nodevice(c->t);
	KUNIT_EXPECT_FALSE(test, ppe_test_mc_try(c, &p[0], "without a flowtable"));
	msleep(110);
	ppe_test_mc_sync(c);
	KUNIT_EXPECT_FALSE(test, ppe_test_mc_begins(c, &p[0]));
	for (i = 1; i < PPE_PORTS; i++)
		if (n->on & BIT(i))
			ppe_test_flow_device(c->t, ppe_test_net_port(n, i), true);
	ppe_test_mc_sync(c);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_mc_begins(c, &p[0])));
	ppe_test_mc_stop(c);
}

/* Interfaces that the switch does not know, and more than it has numbers for */
static void ppe_test_mroute_outputs(struct kunit *test)
{
	struct ppe_test_mc *c = ppe_test_mc_home(test, 3);
	struct ppe_test_mpkt p = { .group = 1, .host = 1, .sport = 7000 };
	struct net_device *home = c->out, *port = ppe_test_net_port(c->n, 2);
	struct ppe_test_net *n = c->n;
	struct ppe_test_attr attr[] = {
		PPE_TEST_U16(IFLA_VLAN_ID, 30),
		PPE_TEST_U16(IFLA_VLAN_PROTOCOL, htons(ETH_P_8021AD)),
	};
	struct ppe_test_rule rule = {};
	unsigned int v6, i, on = 0;

	for (v6 = 0; v6 < 2; v6++) {
		p.v6 = v6;
		/* A tag of the provider's, on a port and on the bridge */
		for (i = 0; i < 2; i++) {
			KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_MC_UPPER, "vlan", attr,
								2, i ? home : port), 0);
			c->out = n->dev[PPE_TEST_MC_UPPER];
			ppe_test_mc_vif(c, v6, PPE_TEST_MC_SECOND, c->out);
			ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_SECOND), 1);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_FALSE_MSG(test, ppe_test_mc_begins(c, &p), "802.1ad, %u", i);
			ppe_test_mc_no_route(c, &p);
			ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_SECOND);
			ppe_test_mc_sync(c);
			ppe_test_link_del(n, PPE_TEST_MC_UPPER);
		}
		/* One that is not the switch's */
		c->out = ppe_test_lane_add(n, PPE_TEST_MC_LANE);
		ppe_test_mc_vif(c, v6, PPE_TEST_MC_SECOND, c->out);
		ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_SECOND), 1);
		ppe_test_mc_sync(c);
		KUNIT_EXPECT_FALSE(test, ppe_test_mc_begins(c, &p));
		ppe_test_mc_no_route(c, &p);
		ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_SECOND);
		ppe_test_mc_sync(c);
		ppe_test_link_del(n, PPE_TEST_MC_LANE);
	}

	/*
	 * A rule that has to see the packets: at a port of the bridge, and where they arrive.
	 * There the switch can have it, and sees them itself.
	 */
	c->out = home;
	p.v6 = false;
	ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
	ppe_test_mc_sync(c);
	for (i = 0; i < 3; i++) {
		struct net_device *at = i ? c->in : port;

		rule.dev = at;
		rule.out = !i;
		/* The switch has the first chain alone. */
		rule.chain = i == 1;
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p));
		KUNIT_ASSERT_EQ(test, ppe_test_qdisc(n, at, TC_H_CLSACT,
						     TC_H_MAKE(TC_H_CLSACT, 0), "clsact", 0, NULL,
						     0, NLM_F_CREATE), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_rule(n, &rule, true), 0);
		ppe_test_mc_sync(c);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_mc_begins(c, &p), i == 2, "%s, %u", at->name, i);
		KUNIT_ASSERT_EQ(test, ppe_test_rule(n, &rule, false), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_qdisc_del(n, at, TC_H_CLSACT), 0);
		ppe_test_mc_sync(c);
		KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p));
	}

	/* The other family has the same interface, and stays. */
	p.v6 = true;
	ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
	ppe_test_mc_sync(c);
	KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p));
	ppe_test_mc_no_vif(c, false, PPE_TEST_MC_OUT);
	ppe_test_mc_sync(c);
	KUNIT_EXPECT_TRUE(test, ppe_test_mc_try(c, &p, "of the other family"));
	ppe_test_mc_vif(c, false, PPE_TEST_MC_OUT, home);

	/* VLANs of the bridge's, each one an interface of its own */
	p.v6 = false;
	attr[1] = (struct ppe_test_attr)PPE_TEST_U16(IFLA_VLAN_PROTOCOL, htons(ETH_P_8021Q));
	for (i = 0; i < 3; i++) {
		static const u8 slot[] = { PPE_TEST_MC_UPPER, PPE_TEST_MC_LANE, PPE_TEST_MC_MORE };

		attr[0].val = 40 + i;
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, slot[i], "vlan", attr, 2, port), 0);
		c->out = n->dev[slot[i]];
		p.group = 10 + i;
		ppe_test_mc_vif(c, false, PPE_TEST_MC_SECOND + i, c->out);
		ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_SECOND + i), 1);
		ppe_test_mc_sync(c);
		on += ppe_test_mc_begins(c, &p);
	}
	/* The bridge has the fourth. */
	KUNIT_EXPECT_EQ(test, on, PPE_LANE_GROUPS - 1);
	c->out = ppe_test_net_port(n, 1);
	KUNIT_ASSERT_EQ(test, ppe_test_master(n, c->out, NULL), 0);
	p.group = 20;
	ppe_test_mc_vif(c, false, PPE_TEST_MC_SECOND + i, c->out);
	ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_SECOND + i), 1);
	ppe_test_mc_sync(c);
	KUNIT_EXPECT_FALSE(test, ppe_test_mc_begins(c, &p));
	ppe_test_mc_no_vif(c, false, PPE_TEST_MC_SECOND);
	ppe_test_mc_sync(c);
	KUNIT_EXPECT_TRUE(test, ppe_test_mc_begins(c, &p));
	ppe_test_mc_stop(c);
}

/*
 * The VLAN of a bridge is something for the switch while it has a port and the bridge
 * filters.
 */
static void ppe_test_mroute_domain(struct kunit *test)
{
	static const struct {
		const char *what;
		bool filter;
		bool port;
	} state[] = {
		{ "nobody is in it", true, false },
		{ "a port is", true, true },
		{ "the bridge does not filter", false, true },
		{ "it does again", true, true },
		{ "the port has left it", true, false },
	};
	const struct ppe_test_attr vid = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	struct ppe_test_mc *c = ppe_test_mc_home(test, 0);
	struct ppe_test_mpkt p = { .group = 1, .host = 1, .sport = 7000 };
	struct net_device *br = c->out, *port = ppe_test_net_port(c->n, 2);
	struct ppe_test_net *n = c->n;
	unsigned int v6, i;
	bool in = false;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_MC_UPPER, "vlan", &vid, 1, br), 0);
	c->out = n->dev[PPE_TEST_MC_UPPER];
	ppe_test_filter(n, br, true);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, br, 10, 0), 0);
	for (v6 = 0; v6 < 2; v6++) {
		p.v6 = v6;
		ppe_test_mc_vif(c, v6, PPE_TEST_MC_IN, c->in);
		ppe_test_mc_vif(c, v6, PPE_TEST_MC_OUT, c->out);
		ppe_test_mc_route(c, &p, PPE_TEST_MC_IN, BIT(PPE_TEST_MC_OUT), 1);
		for (i = 0; i < ARRAY_SIZE(state); i++) {
			ppe_test_filter(n, br, state[i].filter);
			if (in != state[i].port)
				KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, port, 10, in ? -1 : 0), 0);
			in = state[i].port;
			ppe_test_settled(n);
			ppe_test_mc_sync(c);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_mc_begins(c, &p),
					    state[i].filter && state[i].port, "IPv%u, %s",
					    v6 ? 6 : 4, state[i].what);
		}
		ppe_test_mc_no_route(c, &p);
		ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_IN);
		ppe_test_mc_no_vif(c, v6, PPE_TEST_MC_OUT);
	}
	ppe_test_mc_sync(c);
	c->out = br;
	ppe_test_mc_stop(c);
}

static struct kunit_case ppe_test_mroute_cases[] = {
	PPE_TEST_CASE(ppe_test_mroute_turn),
	PPE_TEST_CASE(ppe_test_mroute_paths),
	PPE_TEST_CASE(ppe_test_mroute_events),
	PPE_TEST_CASE(ppe_test_mroute_others),
	PPE_TEST_CASE(ppe_test_mroute_back),
	PPE_TEST_CASE(ppe_test_mroute_odd),
	PPE_TEST_CASE(ppe_test_mroute_memory),
	PPE_TEST_CASE(ppe_test_mroute_again),
	PPE_TEST_CASE(ppe_test_mroute_inputs),
	PPE_TEST_CASE(ppe_test_mroute_ends),
	PPE_TEST_CASE(ppe_test_mroute_outputs),
	PPE_TEST_CASE(ppe_test_mroute_domain),
	{}
};

static struct kunit_suite ppe_test_mroute_suite = {
	.name = "qcom-ppe-v1-mroute",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_mroute_cases,
};

kunit_test_suite(ppe_test_mroute_suite);
