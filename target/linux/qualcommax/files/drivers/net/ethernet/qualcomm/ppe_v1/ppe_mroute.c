// SPDX-License-Identifier: GPL-2.0-only
/*
 * Multicast routes
 *
 * Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de>
 *
 * The switch does not route what is sent to a group: its flow table finds the packet,
 * and lets it pass as it is. It does make the copies, one for each port that has asked
 * for the group. So the receive path writes the new header and gives the frame back
 * from a port number whose frames arrive in the domain that the route leads to. The
 * host gets a copy for the ports of the bridge that are not the switch's.
 *
 * The routing daemon knows senders and groups, but the firewall decides by more than
 * that. So a stream goes this way from the moment that a frame of it has gone through
 * the stack and leaves by a port. Like a flow it does so only while there is a
 * flowtable, and has to begin anew when the rules change.
 */

#include <linux/if_arp.h>
#include <linux/if_bridge.h>
#include <linux/if_pppox.h>
#include <linux/if_vlan.h>
#include <linux/igmp.h>
#include <linux/inetdevice.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/mroute.h>
#include <linux/mroute6.h>
#include <linux/netdevice.h>
#include <linux/ppp_defs.h>
#include <linux/udp.h>
#include <net/addrconf.h>
#include <net/fib_notifier.h>
#include <net/if_inet6.h>
#include <net/ip.h>
#include <net/udp.h>

#include "ppe.h"
#include "ppe_edma.h"
#include "ppe_flow.h"
#include "ppe_l2.h"
#include "ppe_lane.h"
#include "ppe_mroute.h"
#include "ppe_port.h"

/* More than a home watches at once */
#define PPE_MSTREAMS		64

/* A stream that stands still for so long is forgotten. */
#define PPE_MSTREAM_IDLE	(10 * HZ)

/* How often that is looked at, and whether somebody in the router listens */
#define PPE_MROUTE_LOOK		HZ

/* Frames that the old rules have let through are gone after this. */
#define PPE_MROUTE_SETTLE	(HZ / 10)

/**
 * struct ppe_mkey - what tells a stream from others
 * @src: its sender
 * @dst: the group
 * @ports: source and destination port, as in the packet
 * @v6: the addresses are IPv6 ones. An IPv4 one is the first word.
 */
struct ppe_mkey {
	__be32 src[4];
	__be32 dst[4];
	__be32 ports;
	bool v6;
};

/**
 * struct ppe_mvif - an interface that multicast is routed between
 * @list: in &ppe_mroutes.vifs
 * @v6: it is one for IPv6
 * @table: its table
 * @index: its number there
 * @dev: the interface
 * @tracker: of the reference to it
 */
struct ppe_mvif {
	struct list_head list;
	bool v6;
	u32 table;
	unsigned short index;
	struct net_device *dev;
	netdevice_tracker tracker;
};

/**
 * struct ppe_mroute_in - what the frames of a route look like
 * @port: port that they arrive at
 * @vid: number of their tag, 0 for none
 * @pppoe: they are in a PPPoE session
 * @session: its number
 * @peer: the other side
 */
struct ppe_mroute_in {
	u8 port;
	u16 vid;
	bool pppoe;
	__be16 session;
	u8 peer[ETH_ALEN];
};

/**
 * struct ppe_mroute - a multicast route of the kernel
 * @list: in &ppe_mroutes.routes
 * @key: its sender and group
 * @table: its table
 * @mfc: the kernel's entry
 * @dev: interface that the packets arrive at
 * @in: what they look like there. It does not change while there is a @number.
 * @number: port number that they are given back from, or 0 if the stack routes them
 * @mtu: the longest packet that fits there
 * @source: address that they leave with
 * @busy: it has a stream
 * @rcu: frees it
 */
struct ppe_mroute {
	struct list_head list;
	struct ppe_mkey key;
	u32 table;
	struct mr_mfc *mfc;
	struct net_device *dev;
	struct ppe_mroute_in in;
	u8 number;
	unsigned int mtu;
	u8 source[ETH_ALEN];
	bool busy;
	struct rcu_head rcu;
};

/**
 * struct ppe_mstream - frames of a route with the same ports
 * @list: in &ppe_mroutes.streams
 * @key: addresses and ports
 * @route: its route
 * @used: when its last frame came
 * @rcu: frees it
 */
struct ppe_mstream {
	struct list_head list;
	struct ppe_mkey key;
	struct ppe_mroute *route;
	unsigned long used;
	struct rcu_head rcu;
};

/**
 * struct ppe_mevent - something the kernel has told
 * @list: in &ppe_mroutes.events
 * @event: FIB_EVENT_*
 * @table: table that it is about
 * @v6: it is about IPv6
 * @flush: forget all that was told before
 * @mfc: the route
 * @index: number of the interface
 * @dev: the interface
 * @tracker: of the reference to it
 */
struct ppe_mevent {
	struct list_head list;
	unsigned long event;
	u32 table;
	bool v6;
	bool flush;
	struct mr_mfc *mfc;
	unsigned short index;
	struct net_device *dev;
	netdevice_tracker tracker;
};

/**
 * struct ppe_mroutes - multicast routes. What has no lock is @work's, under the RTNL.
 * @ppe: the packet engine
 * @nb: gets told about routes
 * @lock: for @events, @streams, @count and @since
 * @events: what was told and not looked at yet
 * @lost: there was no memory for one of them
 * @vifs: the interfaces
 * @routes: the routes
 * @streams: streams that need the stack no more
 * @count: how many of them
 * @since: when the rules have changed
 * @work: brings all of it up to date
 */
struct ppe_mroutes {
	struct ppe *ppe;
	struct notifier_block nb;
	spinlock_t lock;	/* see above */
	struct list_head events;
	bool lost;
	struct list_head vifs;
	struct list_head routes;
	struct list_head streams;
	unsigned int count;
	unsigned long since;
	struct delayed_work work;
};

/* Take apart a UDP packet. All others go through the stack. */
static bool ppe_mkey_get(const void *data, unsigned int len, bool v6,
			 struct ppe_mkey *k)
{
	const struct ipv6hdr *ip6 = data;
	const struct iphdr *ip = data;
	const struct udphdr *udp;

	memset(k, 0, sizeof(*k));
	k->v6 = v6;
	if (v6) {
		udp = (const void *)(ip6 + 1);
		if (len < sizeof(*ip6) + sizeof(*udp) || ip6->version != 6 ||
		    ip6->nexthdr != IPPROTO_UDP)
			return false;
		memcpy(k->src, &ip6->saddr, sizeof(k->src));
		memcpy(k->dst, &ip6->daddr, sizeof(k->dst));
	} else {
		udp = (const void *)(ip + 1);
		if (len < sizeof(*ip) + sizeof(*udp) || ip->version != 4 ||
		    ip->ihl != 5 || ip->protocol != IPPROTO_UDP ||
		    ip_is_fragment(ip))
			return false;
		k->src[0] = ip->saddr;
		k->dst[0] = ip->daddr;
	}
	memcpy(&k->ports, udp, sizeof(k->ports));

	return true;
}

static bool ppe_mkey_same_group(const struct ppe_mkey *a, const struct ppe_mkey *b)
{
	return a->v6 == b->v6 && !memcmp(a->src, b->src, sizeof(a->src)) &&
	       !memcmp(a->dst, b->dst, sizeof(a->dst));
}

static struct ppe_mstream *ppe_mstream_find(const struct ppe_mroutes *mr,
					    const struct ppe_mkey *k)
{
	struct ppe_mstream *s;

	list_for_each_entry_rcu(s, &mr->streams, list,
				lockdep_is_held(&mr->lock))
		if (s->key.ports == k->ports && ppe_mkey_same_group(&s->key, k))
			return s;

	return NULL;
}

/*
 * Does somebody in the router itself listen? That the group is joined does not tell, the
 * daemon does so for those it routes to. But it has no socket for the stream's port.
 */
static bool ppe_mroute_heard(const struct ppe_mroute *r, const struct ppe_mkey *k)
{
	const struct net *net = dev_net(r->dev);
	const struct udphdr *udp = (const void *)&k->ports;

	guard(rcu)();

	if (!k->v6) {
		const struct in_device *in_dev = __in_dev_get_rcu(r->dev);
		const struct ip_mc_list *mc;

		if (!in_dev)
			return false;
		for (mc = rcu_dereference(in_dev->mc_list); mc;
		     mc = rcu_dereference(mc->next_rcu))
			if (mc->multiaddr == k->dst[0])
				return __udp4_lib_lookup(net, k->src[0], udp->source,
							 k->dst[0], udp->dest,
							 r->dev->ifindex, 0,
							 net->ipv4.udp_table, NULL);
#if IS_ENABLED(CONFIG_IPV6)
	} else {
		const struct inet6_dev *idev = __in6_dev_get(r->dev);
		const struct in6_addr *src = (const void *)k->src;
		const struct in6_addr *dst = (const void *)k->dst;
		const struct ifmcaddr6 *mc;

		if (!idev)
			return false;
		for (mc = rcu_dereference(idev->mc_list); mc;
		     mc = rcu_dereference(mc->next))
			if (ipv6_addr_equal(&mc->mca_addr, dst))
				return __udp6_lib_lookup(net, src, udp->source,
							 dst, udp->dest,
							 r->dev->ifindex, 0,
							 net->ipv4.udp_table, NULL);
#endif
	}

	return false;
}

/* Give a packet the Ethernet header that it leaves with. */
static void ppe_mroute_header(struct ethhdr *eth, const struct ppe_mroute *r,
			      const struct ppe_mkey *k)
{
	if (k->v6)
		ipv6_eth_mc_map((const struct in6_addr *)k->dst,
				(char *)eth->h_dest);
	else
		ip_eth_mc_map(k->dst[0], (char *)eth->h_dest);
	ether_addr_copy(eth->h_source, r->source);
	eth->h_proto = k->v6 ? htons(ETH_P_IPV6) : htons(ETH_P_IP);
}

/* The paths of the frames, all under the RCU read lock */

/**
 * ppe_mroute_turn() - route a frame to a group
 * @ppe: the packet engine
 * @data: where the frame begins, with its Ethernet header
 * @len: its length
 * @ph: its preheader
 * @status: status of its descriptor
 *
 * Return: port number that it goes back to the switch from, or 0 if the stack gets it.
 */
u8 ppe_mroute_turn(struct ppe *ppe, void **data, unsigned int *len,
		   const __le32 *ph, u64 status)
{
	const struct ppe_mroutes *mr = ppe->mroutes;
	unsigned int hdr = ETH_HLEN, size;
	const struct ethhdr *eth = *data;
	const struct pppoe_hdr *pppoe;
	const struct ppe_mroute *r;
	struct ppe_mstream *s;
	struct ppe_mkey k;
	__be16 proto;
	u8 number;
	u32 w;

	if (likely(!READ_ONCE(mr->count)))
		return 0;

	proto = eth->h_proto;
	pppoe = (const void *)(eth + 1);
	if (proto == htons(ETH_P_PPP_SES)) {
		hdr += PPPOE_SES_HLEN;
		if (*len < hdr || pppoe->ver != 1 || pppoe->type != 1 ||
		    pppoe->code)
			return 0;
		proto = *(const __be16 *)(pppoe + 1) == htons(PPP_IP) ?
				htons(ETH_P_IP) :
			*(const __be16 *)(pppoe + 1) == htons(PPP_IPV6) ?
				htons(ETH_P_IPV6) : 0;
	} else if (!is_multicast_ether_addr(eth->h_dest)) {
		return 0;
	}
	size = *len - hdr;
	if ((proto != htons(ETH_P_IP) || !(status & EDMA_RX_L3_OK)) &&
	    proto != htons(ETH_P_IPV6))
		return 0;
	if (!ppe_mkey_get(*data + hdr, size, proto == htons(ETH_P_IPV6), &k))
		return 0;

	s = ppe_mstream_find(mr, &k);
	if (!s)
		return 0;
	r = s->route;
	/* Pairs with ppe_mroute_resolve(): the number comes after all else. */
	number = smp_load_acquire(&r->number);

	/* Is it where the route expects it? */
	w = le32_to_cpu(ph[2]);
	if (!number || size > r->mtu || w & EDMA_PH_STAG ||
	    FIELD_GET(EDMA_RXPH_CPU_CODE, le32_to_cpu(ph[4])) ||
	    r->in.vid != (w & EDMA_PH_CTAG ?
			  le32_to_cpu(ph[3]) & VLAN_VID_MASK : 0) ||
	    r->in.port != FIELD_GET(EDMA_PH_PORT, le32_to_cpu(ph[1])) ||
	    r->in.pppoe != (hdr > ETH_HLEN) ||
	    (r->in.pppoe && (r->in.session != pppoe->sid ||
			     !ether_addr_equal(r->in.peer, eth->h_source))))
		return 0;

	if (k.v6) {
		struct ipv6hdr *ip6 = *data + hdr;

		if (ip6->hop_limit <= 1)
			return 0;
		ip6->hop_limit--;
	} else {
		struct iphdr *ip = *data + hdr;

		if (ip->ttl <= 1)
			return 0;
		ip_decrease_ttl(ip);
	}

	*data += hdr - ETH_HLEN;
	*len -= hdr - ETH_HLEN;
	ppe_mroute_header(*data, r, &k);

	atomic_long_inc(&r->mfc->mfc_un.res.pkt);
	atomic_long_add(size, &r->mfc->mfc_un.res.bytes);
	WRITE_ONCE(r->mfc->mfc_un.res.lastuse, jiffies);
	WRITE_ONCE(s->used, jiffies);

	return number;
}

/**
 * ppe_mroute_rx() - take the host's copy of a frame that was given back
 * @ppe: the packet engine
 * @skb: the frame, from its Ethernet header on
 * @number: port number that it was given back from
 * @code: why the host gets it
 *
 * It leaves by the bridge, for the ports that the switch does not know.
 *
 * Return: false if the number is not one for this.
 */
bool ppe_mroute_rx(struct ppe *ppe, struct sk_buff *skb, u8 number, u8 code)
{
	const struct ppe_lane *l = &ppe->lanes[number];
	struct net_device *out;

	if (!l->group)
		return false;
	out = rcu_dereference(l->out);
	if (!out) {
		dev_kfree_skb_any(skb);
		return true;
	}

	skb->dev = out;
	skb->offload_l3_fwd_mark = code == EDMA_CODE_GROUP || READ_ONCE(l->floods);
	skb_reset_mac_header(skb);
	skb_set_network_header(skb, ETH_HLEN);
	skb->protocol = eth_hdr(skb)->h_proto;
	dev_queue_xmit(skb);

	return true;
}

/**
 * ppe_mroute_tx() - look at a frame to a group that the host sends
 * @ppe: the packet engine
 * @skb: the frame
 *
 * Return: true if the switch has sent it.
 */
bool ppe_mroute_tx(struct ppe *ppe, struct sk_buff *skb)
{
	struct ppe_mroutes *mr = ppe->mroutes;
	const struct ethhdr *eth = (const struct ethhdr *)skb->data;
	struct ppe_mroute *r, *route = NULL;
	struct ppe_mstream *s;
	struct ppe_mkey k;

	if (skb->offload_l3_fwd_mark)
		return true;
	if (list_empty(&mr->routes) ||
	    (eth->h_proto != htons(ETH_P_IP) && eth->h_proto != htons(ETH_P_IPV6)) ||
	    skb_headlen(skb) < ETH_HLEN ||
	    !ppe_mkey_get(eth + 1, skb_headlen(skb) - ETH_HLEN,
			  eth->h_proto == htons(ETH_P_IPV6), &k))
		return false;

	list_for_each_entry_rcu(r, &mr->routes, list)
		if (ppe_mkey_same_group(&r->key, &k)) {
			route = r;
			break;
		}
	/* Pairs with ppe_mroute_resolve(), for the address. */
	if (!route || !smp_load_acquire(&route->number) ||
	    !ether_addr_equal(eth->h_source, route->source) ||
	    ppe_mstream_find(mr, &k) || ppe_mroute_heard(route, &k))
		return false;

	s = kzalloc_obj(*s, GFP_ATOMIC);
	if (!s)
		return false;
	s->key = k;
	s->route = route;
	s->used = jiffies;

	scoped_guard(spinlock, &mr->lock) {
		/* A route that goes loses its number under the lock first. */
		if (mr->count < PPE_MSTREAMS && route->number &&
		    time_after(jiffies, mr->since + PPE_MROUTE_SETTLE) &&
		    !ppe_mstream_find(mr, &k)) {
			list_add_rcu(&s->list, &mr->streams);
			WRITE_ONCE(mr->count, mr->count + 1);
			s = NULL;
		}
	}
	kfree(s);

	return false;
}

/* Streams */

static void ppe_mstream_del(struct ppe_mroutes *mr, struct ppe_mstream *s)
{
	list_del_rcu(&s->list);
	WRITE_ONCE(mr->count, mr->count - 1);
	kfree_rcu(s, rcu);
}

/**
 * ppe_mroute_forget() - the rules may have changed
 * @ppe: the packet engine
 */
void ppe_mroute_forget(struct ppe *ppe)
{
	struct ppe_mroutes *mr = ppe->mroutes;
	struct ppe_mstream *s, *next;

	guard(spinlock_bh)(&mr->lock);

	mr->since = jiffies;
	list_for_each_entry_safe(s, next, &mr->streams, list)
		ppe_mstream_del(mr, s);
}

/*
 * The kernel shows which routes need it no more. The RTNL does not keep ipmr from
 * making a route static, so the flags are written only if this one changes.
 */
static void ppe_mroute_show(struct ppe_mroute *r, bool busy)
{
	if (!!(r->mfc->mfc_flags & MFC_OFFLOAD) != busy)
		r->mfc->mfc_flags ^= MFC_OFFLOAD;
}

static void ppe_mstreams_age(struct ppe_mroutes *mr)
{
	struct ppe_mstream *s, *next;
	struct ppe_mroute *r;

	list_for_each_entry(r, &mr->routes, list)
		r->busy = false;

	scoped_guard(spinlock_bh, &mr->lock) {
		list_for_each_entry_safe(s, next, &mr->streams, list) {
			if (time_after(jiffies, READ_ONCE(s->used) + PPE_MSTREAM_IDLE) ||
			    ppe_mroute_heard(s->route, &s->key))
				ppe_mstream_del(mr, s);
			else
				s->route->busy = true;
		}
	}

	list_for_each_entry(r, &mr->routes, list)
		ppe_mroute_show(r, r->busy);
}

/* Routes */

/* Port of the switch below an interface, and the tag that its frames have there */
static int ppe_mroute_port(const struct ppe *ppe, const struct net_device *dev,
			   u16 *vid)
{
	int i;

	*vid = 0;
	if (is_vlan_dev(dev)) {
		if (vlan_dev_vlan_proto(dev) != htons(ETH_P_8021Q))
			return -EOPNOTSUPP;
		*vid = vlan_dev_vlan_id(dev);
		dev = vlan_dev_priv(dev)->real_dev;
	}
	for (i = 0; i < PPE_PORTS; i++)
		if (dev && ppe->ports[i] == dev)
			return i;

	return -EOPNOTSUPP;
}

static int ppe_mroute_arrive(const struct ppe *ppe, const struct net_device *dev,
			     struct ppe_mroute_in *in)
{
	struct net_device_path_ctx ctx = { .dev = dev };
	struct net_device_path path = {};
	int ret;

	memset(in, 0, sizeof(*in));
	if (dev->type == ARPHRD_PPP) {
		guard(rcu)();

		if (!dev->netdev_ops->ndo_fill_forward_path ||
		    dev->netdev_ops->ndo_fill_forward_path(&ctx, &path) < 0 ||
		    path.type != DEV_PATH_PPPOE)
			return -EOPNOTSUPP;
		dev = ctx.dev;
		in->pppoe = true;
		in->session = cpu_to_be16(path.encap.id);
		ether_addr_copy(in->peer, path.encap.h_dest);
	}

	ret = ppe_mroute_port(ppe, dev, &in->vid);
	if (ret < 0)
		return ret;
	in->port = ret;

	return 0;
}

/* Ports that packets to an interface can leave by, those of a bridge or bond too */
static u8 ppe_mroute_ports(const struct ppe *ppe, struct net_device *dev)
{
	struct net_device *upper;
	u8 ports = 0;
	int i;

	if (is_vlan_dev(dev))
		dev = vlan_dev_priv(dev)->real_dev;
	for (i = 0; i < PPE_PORTS; i++)
		for (upper = ppe->ports[i]; upper;
		     upper = netdev_master_upper_dev_get(upper))
			if (upper == dev)
				ports |= BIT(i);

	return ports;
}

static struct net_device *ppe_mvif_dev(const struct ppe_mroutes *mr, bool v6,
				       u32 table, unsigned int index)
{
	const struct ppe_mvif *v;

	list_for_each_entry(v, &mr->vifs, list)
		if (v->v6 == v6 && v->table == table && v->index == index)
			return v->dev;

	return NULL;
}

/* A route goes back to the stack. */
static void ppe_mroute_quit(struct ppe_mroutes *mr, struct ppe_mroute *r)
{
	struct ppe_mstream *s, *next;

	if (!r->number)
		return;
	scoped_guard(spinlock_bh, &mr->lock) {
		WRITE_ONCE(r->number, 0);
		list_for_each_entry_safe(s, next, &mr->streams, list)
			if (s->route == r)
				ppe_mstream_del(mr, s);
	}
	ppe_mroute_show(r, false);
	/* A receiver may still be at it. */
	synchronize_net();
}

/*
 * Find out between which interfaces a route goes, and whether that is something for the
 * switch: one on each side, and no need for more than one hop that is left.
 */
static void ppe_mroute_resolve(struct ppe_mroutes *mr, struct ppe_mroute *r)
{
	struct net_device *dev, *out = NULL;
	struct ppe *ppe = mr->ppe;
	struct ppe_mroute_in in;
	unsigned int i, n = 0;
	u8 number = 0;

	for (i = 0; i < MAXVIFS; i++) {
		u8 ttl = READ_ONCE(r->mfc->mfc_un.res.ttls[i]);

		if (!ttl || ttl == 255)
			continue;
		n++;
		out = ttl == 1 ? ppe_mvif_dev(mr, r->key.v6, r->table, i) : NULL;
	}
	dev = ppe_mvif_dev(mr, r->key.v6, r->table, r->mfc->mfc_parent);

	if (n == 1 && out && dev && !ppe_mroute_arrive(ppe, dev, &in) &&
	    ppe_flow_wanted(ppe, BIT(in.port), ppe_mroute_ports(ppe, out)))
		number = ppe_lane_out(ppe, out);
	if (number && number == r->number && dev == r->dev && out->mtu == r->mtu &&
	    !memcmp(&in, &r->in, sizeof(in)) &&
	    ether_addr_equal(r->source, out->dev_addr))
		return;

	ppe_mroute_quit(mr, r);
	if (!number)
		return;
	r->dev = dev;
	r->in = in;
	r->mtu = out->mtu;
	ether_addr_copy(r->source, out->dev_addr);
	/* Pairs with those who read it for a frame. */
	smp_store_release(&r->number, number);
}

static struct ppe_mroute *ppe_mroute_find(const struct ppe_mroutes *mr,
					  const struct mr_mfc *mfc)
{
	struct ppe_mroute *r;

	list_for_each_entry(r, &mr->routes, list)
		if (r->mfc == mfc)
			return r;

	return NULL;
}

static void ppe_mroute_del(struct ppe_mroutes *mr, struct ppe_mroute *r)
{
	list_del_rcu(&r->list);
	ppe_mroute_quit(mr, r);
	mr_cache_put(r->mfc);
	kfree_rcu(r, rcu);
}

static void ppe_mroute_add(struct ppe_mroutes *mr, const struct ppe_mevent *e)
{
	struct ppe_mkey k = { .v6 = e->v6 };
	struct ppe_mroute *r;

	/* What has changed in it is looked at with all others. */
	if (ppe_mroute_find(mr, e->mfc))
		return;

	if (e->v6) {
		const struct mfc6_cache *c =
			container_of(e->mfc, struct mfc6_cache, _c);

		memcpy(k.src, &c->mf6c_origin, sizeof(k.src));
		memcpy(k.dst, &c->mf6c_mcastgrp, sizeof(k.dst));
	} else {
		const struct mfc_cache *c =
			container_of(e->mfc, struct mfc_cache, _c);

		k.src[0] = c->mfc_origin;
		k.dst[0] = c->mfc_mcastgrp;
	}
	/* A route for all senders or groups is only what others are made from. */
	if (!memchr_inv(k.src, 0, sizeof(k.src)) ||
	    !memchr_inv(k.dst, 0, sizeof(k.dst)))
		return;

	r = kzalloc_obj(*r);
	if (!r) {
		WRITE_ONCE(mr->lost, true);
		return;
	}
	r->key = k;
	r->table = e->table;
	r->mfc = e->mfc;
	mr_cache_hold(r->mfc);
	list_add_rcu(&r->list, &mr->routes);
}

static void ppe_mvif_add(struct ppe_mroutes *mr, const struct ppe_mevent *e)
{
	struct ppe_mvif *v;

	v = kzalloc_obj(*v);
	if (!v) {
		WRITE_ONCE(mr->lost, true);
		return;
	}
	v->v6 = e->v6;
	v->table = e->table;
	v->index = e->index;
	v->dev = e->dev;
	netdev_hold(v->dev, &v->tracker, GFP_KERNEL);
	list_add(&v->list, &mr->vifs);
}

static void ppe_mvif_free(struct ppe_mroutes *mr, struct ppe_mvif *v)
{
	const struct ppe_mvif *other;
	struct ppe_mroute *r;
	bool used = false;

	list_del(&v->list);
	list_for_each_entry(r, &mr->routes, list)
		ppe_mroute_resolve(mr, r);
	/* IPv4 and IPv6 have one each for the same interface. */
	list_for_each_entry(other, &mr->vifs, list)
		used |= other->dev == v->dev;
	if (!used)
		ppe_lane_out_put(mr->ppe, v->dev);
	netdev_put(v->dev, &v->tracker);
	kfree(v);
}

static void ppe_mvif_del(struct ppe_mroutes *mr, const struct ppe_mevent *e)
{
	struct ppe_mvif *v;

	list_for_each_entry(v, &mr->vifs, list)
		if (v->v6 == e->v6 && v->table == e->table && v->index == e->index) {
			ppe_mvif_free(mr, v);
			return;
		}
}

static void ppe_mroutes_flush(struct ppe_mroutes *mr)
{
	struct ppe_mroute *r, *r_next;
	struct ppe_mvif *v, *v_next;

	list_for_each_entry_safe(r, r_next, &mr->routes, list)
		ppe_mroute_del(mr, r);
	list_for_each_entry_safe(v, v_next, &mr->vifs, list)
		ppe_mvif_free(mr, v);
}

static void ppe_mroute_handle(struct ppe_mroutes *mr, struct ppe_mevent *e)
{
	struct ppe_mroute *r;

	if (e->flush) {
		ppe_mroutes_flush(mr);
		return;
	}

	switch (e->event) {
	case FIB_EVENT_ENTRY_ADD:
	case FIB_EVENT_ENTRY_REPLACE:
		ppe_mroute_add(mr, e);
		break;
	case FIB_EVENT_ENTRY_DEL:
		r = ppe_mroute_find(mr, e->mfc);
		if (r)
			ppe_mroute_del(mr, r);
		break;
	case FIB_EVENT_VIF_ADD:
		ppe_mvif_add(mr, e);
		break;
	case FIB_EVENT_VIF_DEL:
		ppe_mvif_del(mr, e);
		break;
	}
}

static void ppe_mevent_free(struct ppe_mevent *e)
{
	if (e->mfc)
		mr_cache_put(e->mfc);
	if (e->dev)
		netdev_put(e->dev, &e->tracker);
	kfree(e);
}

static void ppe_mroute_events(struct ppe_mroutes *mr, bool handle)
{
	struct ppe_mevent *e, *next;
	LIST_HEAD(events);

	scoped_guard(spinlock_bh, &mr->lock)
		list_splice_init(&mr->events, &events);

	list_for_each_entry_safe(e, next, &events, list) {
		if (handle)
			ppe_mroute_handle(mr, e);
		ppe_mevent_free(e);
	}
}

static void ppe_mevent_queue(struct ppe_mroutes *mr, struct ppe_mevent *e)
{
	if (e)
		scoped_guard(spinlock_bh, &mr->lock)
			list_add_tail(&e->list, &mr->events);
	else
		WRITE_ONCE(mr->lost, true);
	mod_delayed_work(system_percpu_wq, &mr->work, 0);
}

static int ppe_mroute_event(struct notifier_block *nb, unsigned long event,
			    void *ptr)
{
	struct ppe_mroutes *mr = container_of(nb, struct ppe_mroutes, nb);
	const struct vif_entry_notifier_info *vif = ptr;
	const struct mfc_entry_notifier_info *men = ptr;
	const struct fib_notifier_info *info = ptr;
	struct ppe_mevent *e;

	if (info->family != RTNL_FAMILY_IPMR && info->family != RTNL_FAMILY_IP6MR)
		return NOTIFY_DONE;
	if (event == FIB_EVENT_RULE_ADD || event == FIB_EVENT_RULE_DEL)
		return NOTIFY_DONE;

	e = kzalloc_obj(*e, GFP_ATOMIC);
	if (!e) {
		ppe_mevent_queue(mr, NULL);
		return NOTIFY_DONE;
	}
	e->event = event;
	e->v6 = info->family == RTNL_FAMILY_IP6MR;

	switch (event) {
	case FIB_EVENT_ENTRY_ADD:
	case FIB_EVENT_ENTRY_REPLACE:
	case FIB_EVENT_ENTRY_DEL:
		e->table = men->tb_id;
		e->mfc = men->mfc;
		mr_cache_hold(e->mfc);
		break;
	case FIB_EVENT_VIF_ADD:
	case FIB_EVENT_VIF_DEL:
		e->table = vif->tb_id;
		e->index = vif->vif_index;
		e->dev = vif->dev;
		netdev_hold(e->dev, &e->tracker, GFP_ATOMIC);
		break;
	default:
		kfree(e);
		return NOTIFY_DONE;
	}
	ppe_mevent_queue(mr, e);

	return NOTIFY_DONE;
}

/* The list that the kernel gave was not consistent. It begins again. */
static void ppe_mroute_again(struct notifier_block *nb)
{
	struct ppe_mroutes *mr = container_of(nb, struct ppe_mroutes, nb);
	struct ppe_mevent *e = kzalloc_obj(*e, GFP_ATOMIC);

	if (e)
		e->flush = true;
	ppe_mevent_queue(mr, e);
}

/* Ask for all routes, those that were missed among them. */
static int ppe_mroute_listen(struct ppe_mroutes *mr)
{
	return register_fib_notifier(&init_net, &mr->nb, ppe_mroute_again, NULL);
}

static void ppe_mroute_drop(struct ppe_mroutes *mr)
{
	unregister_fib_notifier(&init_net, &mr->nb);
	rtnl_lock();
	ppe_mroute_events(mr, false);
	ppe_mroutes_flush(mr);
	rtnl_unlock();
}

static void ppe_mroute_work(struct work_struct *work)
{
	struct ppe_mroutes *mr = container_of(to_delayed_work(work),
					      struct ppe_mroutes, work);
	struct ppe_mroute *r;
	bool more;

	if (READ_ONCE(mr->lost)) {
		WRITE_ONCE(mr->lost, false);
		ppe_mroute_drop(mr);
		if (ppe_mroute_listen(mr))
			WRITE_ONCE(mr->lost, true);
	}

	rtnl_lock();
	ppe_mroute_events(mr, true);
	list_for_each_entry(r, &mr->routes, list)
		ppe_mroute_resolve(mr, r);
	ppe_mstreams_age(mr);
	more = !list_empty(&mr->routes) || READ_ONCE(mr->lost);
	rtnl_unlock();

	if (more)
		queue_delayed_work(system_percpu_wq, &mr->work,
				   PPE_MROUTE_LOOK);
}

/**
 * ppe_mroute_init() - route streams to groups
 * @ppe: the packet engine
 *
 * Return: 0 or an error.
 */
int ppe_mroute_init(struct ppe *ppe)
{
	struct ppe_mroutes *mr;
	int ret;

	mr = devm_kzalloc(ppe->dev, sizeof(*mr), GFP_KERNEL);
	if (!mr)
		return -ENOMEM;
	mr->ppe = ppe;
	spin_lock_init(&mr->lock);
	INIT_LIST_HEAD(&mr->events);
	INIT_LIST_HEAD(&mr->vifs);
	INIT_LIST_HEAD(&mr->routes);
	INIT_LIST_HEAD(&mr->streams);
	INIT_DELAYED_WORK(&mr->work, ppe_mroute_work);
	mr->nb.notifier_call = ppe_mroute_event;
	ppe->mroutes = mr;

	ret = ppe_mroute_listen(mr);
	if (ret)
		ppe_mroute_exit(ppe);

	return ret;
}

/* The ports are gone, or were never there. */
void ppe_mroute_exit(struct ppe *ppe)
{
	disable_delayed_work_sync(&ppe->mroutes->work);
	ppe_mroute_drop(ppe->mroutes);
}
