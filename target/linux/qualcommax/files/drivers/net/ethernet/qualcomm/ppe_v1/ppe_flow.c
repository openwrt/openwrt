// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Routing and NAT. The kernel's flowtable hands over one direction of a
 * connection at a time. An entry of the switch has the addresses and ports of
 * its frames as they arrive and the domain they arrive in. It names a next hop:
 * the port, the tag, the new addresses and the interface whose own address and
 * PPPoE session the frames leave with.
 *
 * A frame without an entry goes to the host. So a flow that the switch cannot
 * express, or has no room for, stays in the flowtable's software path.
 */

#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/if_pppox.h>
#include <linux/jhash.h>
#include <linux/random.h>
#include <linux/rhashtable.h>
#include <linux/seq_file.h>
#include <net/dst.h>
#include <net/flow_offload.h>
#include <net/neighbour.h>
#include <net/netfilter/nf_flow_table.h>
#include <net/pkt_sched.h>
#include <net/tcp.h>

#include "ppe_flow.h"
#include "ppe_mroute.h"
#include "ppe_port.h"
#include "ppe_shape.h"

/* What an entry does with a frame */
#define PPE_FWD_SNAT		1
#define PPE_FWD_DNAT		2
#define PPE_FWD_ROUTE		3

#define PPE_PROTO_OTHER		0
#define PPE_PROTO_TCP		1
#define PPE_PROTO_UDP		2

#define PPE_HOST_V4		0
#define PPE_HOST_V6		2

/* The largest age. Entries keep it: the timer stands still. */
#define PPE_FLOW_AGE		3

/* A size every frame is within */
#define PPE_MRU_ANY		GENMASK(13, 0)

/* A slower flow may go to make room: the host takes its frames without notice. */
#define PPE_EVICT_RATE		10	/* frames per second */

/*
 * How often shaped flows are looked at, in ms, and after how many looks one that
 * is slow is sparse again. One that is fast is so no longer at once: it begins, and
 * fills a queue that is there for others.
 */
#define PPE_FLOW_LOOK		100
#define PPE_FLOW_SLOW		10

/*
 * How long a frame may take from the first round of a flow to the second, in us:
 * twice the longest time that the host lets its receive rings wait.
 */
#define PPE_FLOW_BETWEEN	1000

/* So many bytes at a time make no flow a fast one: four full-size packets. */
#define PPE_FLOW_LITTLE		6000ULL

/* Words 1 and 2 of an entry have these in the same place, IPv4 or IPv6. */
#define PPE_FLOW_W1_NEXTHOP	GENMASK(11, 0)
#define PPE_FLOW_W1_PROFILE	BIT(31)
#define PPE_FLOW_W2_PROFILE	GENMASK(3, 0)

/* Why a flow is not in the switch */
enum ppe_refusal {
	PPE_REFUSE_MATCH = 1,
	PPE_REFUSE_ACTION,
	PPE_REFUSE_IN,
	PPE_REFUSE_OUT,
	PPE_REFUSE_NAT6,
	PPE_REFUSE_TWICE,
	PPE_REFUSE_QDISC,
	PPE_REFUSE_ROOM,
	PPE_REFUSALS
};

static const char * const ppe_refusal_name[PPE_REFUSALS] = {
	[PPE_REFUSE_MATCH]	= "match",
	[PPE_REFUSE_ACTION]	= "action",
	[PPE_REFUSE_IN]		= "ingress_interface",
	[PPE_REFUSE_OUT]	= "egress_device",
	[PPE_REFUSE_NAT6]	= "ipv6_nat",
	[PPE_REFUSE_TWICE]	= "source_and_destination_nat",
	[PPE_REFUSE_QDISC]	= "software_qdisc",
	[PPE_REFUSE_ROOM]	= "no_room",
};

/**
 * struct ppe_session - a PPPoE session whose frames are routed
 * @users: flows that arrive or leave in it
 * @id: its number
 * @ports: where it is
 * @vsi: domain its frames arrive in
 * @mac: the server's address
 */
struct ppe_session {
	unsigned int users;
	u16 id;
	u8 ports;
	u8 vsi;
	u8 mac[ETH_ALEN];
};

/**
 * struct ppe_route - the way a flow takes in the switch
 * @dir: PPE_SHAPE_*, whether it goes through the shaper
 * @sparse: the shaper sends its frames first
 * @lane: which of the queues that it could have there is its own
 * @number: port number that stands for the queue
 * @client: whose it is there
 * @nexthop: next hop, -1 for none
 */
struct ppe_route {
	u8 dir;
	bool sparse;
	u8 lane;
	u8 number;
	struct ppe_client *client;
	s16 nexthop;
};

/**
 * struct ppe_flow - one direction of a connection
 * @node: in the table of flows, by @cookie
 * @cookie: the flowtable's name for it
 * @block: the flowtable
 * @in: where its frames arrive
 * @out: where they leave
 * @idx: entry in the switch
 * @host: entry of its source address
 * @my_mac: entry of the router's address that its frames are sent to
 * @eg_if: egress interface
 * @pub_ip: entry of the address it has after source NAT
 * @session: PPPoE session that it leaves in
 * @from: the one it arrives in. Of these entries, -1 stands for none.
 * @hop: next hop without the shaper
 * @route: the way it takes
 * @sender: address that its frames come from, zeros if it is not known
 * @router: address of the router that they are sent to
 * @source: address that they leave with
 * @tagged: they leave with a tag
 * @prio: the kernel wants them to go first
 * @turn: looks at it that say it is not in the right class
 * @moved: bytes since the last of them
 * @packets: the switch's counter as it was read last
 * @bytes: the same
 * @new_packets: counted since the flowtable asked last
 * @new_bytes: the same, negative for headers whose frames are not in it yet
 * @used: when it was last seen to move
 * @since: when the present measurement of @rate began
 * @recent: frames since then
 * @rate: frames per second
 * @may: what it counts in, see ppe_flow_may()
 * @other: its other round if two of its addresses are translated
 * @again: it is the second of them
 */
struct ppe_flow {
	struct rhash_head node;
	unsigned long cookie;
	const void *block;
	struct ppe_l2_end in;
	struct ppe_l2_end out;
	u16 idx;
	u16 host;
	u16 may;
	s16 my_mac;
	s16 eg_if;
	s16 pub_ip;
	s16 session;
	s16 from;
	struct ppe_nexthop hop;
	struct ppe_route route;
	u8 sender[ETH_ALEN];
	u8 router[ETH_ALEN];
	u8 source[ETH_ALEN];
	bool tagged;
	bool prio;
	u8 turn;
	u64 moved;
	u32 packets;
	u64 bytes;
	u64 new_packets;
	s64 new_bytes;
	unsigned long used;
	unsigned long since;
	u32 recent;
	u32 rate;
	struct ppe_flow *other;
	bool again;
};

/*
 * How many flows of interfaces of other devices share a hash of the addresses and
 * ports, for four times as many hashes as the switch has room for flows
 */
#define PPE_MAY_SLOTS		16384

struct ppe_may {
	u16 flows;
	u8 port;	/* by which the last of them leaves */
};

/*
 * How the frames of an entry come in, with a hash of their addresses. That stays when
 * the flow goes, for those that wait in the ring to the host.
 */
#define PPE_ENTERED_VID		GENMASK_ULL(11, 0)
#define PPE_ENTERED_PORTS	GENMASK_ULL(23, 16)
#define PPE_ENTERED_ADDRS	GENMASK_ULL(63, 32)

/**
 * struct ppe_flows - what is routed, under &ppe.conf
 * @table: flows by cookie
 * @slot: flows by entry
 * @entered: with which tag, by which ports and from whom the frames of an entry come
 *	    in, read by the receive path
 * @left: last round that had begun when the flow of an entry ended
 * @round: last round that has begun. When one is over, the host has taken all that
 *	   waited for it when that round began.
 * @past: last round that is over
 * @wait: the rounds
 * @routers: addresses that the switch routes frames to, or did, read there as well
 * @stray: entries that have been hit by frames of others
 * @clean: ends their flows
 * @host_users: flows by source address entry
 * @sessions: PPPoE sessions
 * @count: number of flows
 * @peak: most there have been at once
 * @evicted: flows that made room for others
 * @refused: flows the switch did not take, by reason
 * @keep_in: ports whose flows stay in software, for those that arrive
 * @keep_out: the same for those that leave
 * @work: tells sparse flows from others while something is shaped
 * @looked: when it looked at all of them last, in ns
 * @urged: when it looked at the sparse ones last
 * @lane: sparse flows there have been
 * @blocks: the flowtables
 * @bonds: bindings of a flowtable to a bond, under the lock of the core
 * @ppe: the packet engine
 * @may: flows by a hash of what ppe_flow_may() sees of a frame
 */
struct ppe_flows {
	struct rhashtable table;
	struct ppe_flow **slot;
	u64 *entered;
	u64 *left;
	u64 round;
	u64 past;
	struct delayed_work wait;
	u64 *routers;
	unsigned long *stray;
	struct work_struct clean;
	u16 *host_users;
	struct ppe_may *may;
	struct ppe_session sessions[PPE_SESSIONS];
	u32 count;
	u32 peak;
	u32 evicted;
	u32 refused[PPE_REFUSALS];
	u8 keep_in;
	u8 keep_out;
	struct delayed_work work;
	u64 looked;
	u64 urged;
	unsigned int lane;
	struct list_head blocks;
	struct list_head bonds;
	struct ppe *ppe;
};

/**
 * struct ppe_flow_block - a flowtable that has the switch's ports
 * @list: entry in &ppe_flows.blocks
 * @users: how often it is bound, once for all ports and once for each bond
 * @table: what the kernel knows it by
 * @ppe: the packet engine
 * @net: namespace of its devices
 */
struct ppe_flow_block {
	struct list_head list;
	unsigned int users;
	const struct flow_block *table;
	struct ppe *ppe;
	struct net *net;
};

/**
 * struct ppe_flow_spec - a flowtable rule, taken apart
 * @in: where the frames arrive
 * @out: where they leave
 * @src: address they come from. IPv6 addresses have their last word first.
 * @dst: address they go to
 * @new_src: IPv4 source after NAT
 * @new_dst: IPv4 destination after NAT
 * @ports: source port in the upper half, destination port in the lower
 * @new_ports: the same after NAT
 * @proto: IPPROTO_*
 * @v6: the addresses are IPv6 ones
 * @tagged: they leave with a tag
 * @vid: its number
 * @pppoe: they leave in a PPPoE session
 * @session: its number
 * @from_pppoe: they arrive in a PPPoE session
 * @from: its number
 * @prio: priority, in terms of the kernel
 * @mtu: largest packet of the route
 * @router: address of the router the frames are sent to
 * @sender: address they come from, zeros if it is not known
 * @eth: header they leave with
 * @eth_w: the same, for the rule's actions
 */
struct ppe_flow_spec {
	struct ppe_l2_end in;
	struct ppe_l2_end out;
	u32 src[4];
	u32 dst[4];
	u32 new_src;
	u32 new_dst;
	u32 ports;
	u32 new_ports;
	u8 proto;
	bool v6;
	bool tagged;
	u16 vid;
	bool pppoe;
	u16 session;
	bool from_pppoe;
	u16 from;
	u32 prio;
	u16 mtu;
	u8 router[ETH_ALEN];
	u8 sender[ETH_ALEN];
	union {
		struct ethhdr eth;
		u32 eth_w[4];
	};
};

static const struct rhashtable_params ppe_flow_params = {
	.head_offset = offsetof(struct ppe_flow, node),
	.key_offset = offsetof(struct ppe_flow, cookie),
	.key_len = sizeof_field(struct ppe_flow, cookie),
	.automatic_shrinking = true,
};

static int ppe_refuse(struct ppe *ppe, enum ppe_refusal why)
{
	ppe->flows->refused[why]++;

	return why == PPE_REFUSE_ROOM ? -ENOSPC : -EOPNOTSUPP;
}

/* Taking a rule apart */

static void ppe_flow_word(u32 *w, u32 mask, u32 val)
{
	*w = (*w & mask) | (val & ~mask);
}

static int ppe_flow_mangle(struct ppe_flow_spec *s,
			   const struct flow_action_entry *a)
{
	u32 mask = a->mangle.mask, val = a->mangle.val, at = a->mangle.offset;

	switch (a->mangle.htype) {
	case FLOW_ACT_MANGLE_HDR_TYPE_ETH:
		if (at % 4 || at > 8)
			return PPE_REFUSE_ACTION;
		ppe_flow_word(&s->eth_w[at / 4], mask, val);
		return 0;
	case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
		if (mask)
			return PPE_REFUSE_ACTION;
		if (at == offsetof(struct iphdr, saddr))
			s->new_src = ntohl((__force __be32)val);
		else if (at == offsetof(struct iphdr, daddr))
			s->new_dst = ntohl((__force __be32)val);
		else
			return PPE_REFUSE_ACTION;
		return 0;
	case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
	case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
		if (at)
			return PPE_REFUSE_ACTION;
		ppe_flow_word(&s->new_ports, ntohl((__force __be32)mask),
			      ntohl((__force __be32)val));
		return 0;
	case FLOW_ACT_MANGLE_HDR_TYPE_IP6:
		return PPE_REFUSE_NAT6;
	default:
		return PPE_REFUSE_ACTION;
	}
}

static int ppe_flow_parse_match(struct ppe_flow_spec *s,
				const struct flow_rule *rule, int *ifindex,
				u16 *vid)
{
	const u64 known = BIT_ULL(FLOW_DISSECTOR_KEY_META) |
			  BIT_ULL(FLOW_DISSECTOR_KEY_CONTROL) |
			  BIT_ULL(FLOW_DISSECTOR_KEY_BASIC) |
			  BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) |
			  BIT_ULL(FLOW_DISSECTOR_KEY_IPV6_ADDRS) |
			  BIT_ULL(FLOW_DISSECTOR_KEY_TCP) |
			  BIT_ULL(FLOW_DISSECTOR_KEY_PORTS) |
			  BIT_ULL(FLOW_DISSECTOR_KEY_VLAN);
	struct flow_match_ipv6_addrs v6;
	struct flow_match_ipv4_addrs v4;
	struct flow_match_ports ports;
	struct flow_match_basic basic;
	struct flow_match_vlan vlan;
	struct flow_match_meta meta;
	unsigned int i;

	if (rule->match.dissector->used_keys & ~known ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC))
		return PPE_REFUSE_MATCH;

	flow_rule_match_meta(rule, &meta);
	*ifindex = meta.key->ingress_ifindex;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN)) {
		flow_rule_match_vlan(rule, &vlan);
		if (vlan.key->vlan_tpid != htons(ETH_P_8021Q))
			return PPE_REFUSE_MATCH;
		*vid = vlan.key->vlan_id;
	}

	flow_rule_match_basic(rule, &basic);
	s->proto = basic.key->ip_proto;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS)) {
		flow_rule_match_ipv4_addrs(rule, &v4);
		s->src[0] = ntohl(v4.key->src);
		s->dst[0] = ntohl(v4.key->dst);
	} else if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV6_ADDRS)) {
		flow_rule_match_ipv6_addrs(rule, &v6);
		s->v6 = true;
		for (i = 0; i < 4; i++) {
			s->src[i] = ntohl(v6.key->src.s6_addr32[3 - i]);
			s->dst[i] = ntohl(v6.key->dst.s6_addr32[3 - i]);
		}
	} else {
		return PPE_REFUSE_MATCH;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS)) {
		flow_rule_match_ports(rule, &ports);
		s->ports = ntohs(ports.key->src) << 16 | ntohs(ports.key->dst);
	} else if (s->proto == IPPROTO_TCP || s->proto == IPPROTO_UDP) {
		return PPE_REFUSE_MATCH;
	}

	s->new_src = s->src[0];
	s->new_dst = s->dst[0];
	s->new_ports = s->ports;

	return 0;
}

static int ppe_flow_parse_actions(struct ppe_flow_spec *s,
				  const struct flow_rule *rule,
				  struct net_device **out)
{
	const struct flow_action_entry *a;
	int i, ret;

	flow_action_for_each(i, a, &rule->action) {
		switch (a->id) {
		case FLOW_ACTION_MANGLE:
			ret = ppe_flow_mangle(s, a);
			if (ret)
				return ret;
			break;
		case FLOW_ACTION_REDIRECT:
			*out = a->dev;
			break;
		case FLOW_ACTION_VLAN_PUSH:
			if (s->tagged || a->vlan.proto != htons(ETH_P_8021Q))
				return PPE_REFUSE_ACTION;
			s->tagged = true;
			s->vid = a->vlan.vid;
			break;
		case FLOW_ACTION_PPPOE_PUSH:
			s->pppoe = true;
			s->session = a->pppoe.sid;
			break;
		case FLOW_ACTION_PRIORITY:
			s->prio = a->priority;
			break;
		case FLOW_ACTION_CSUM:
		case FLOW_ACTION_VLAN_POP:
			break;
		default:
			return PPE_REFUSE_ACTION;
		}
	}

	return 0;
}

/*
 * What the flowtable knows of a flow and does not say in the rule. Its cookie is
 * the address of the flow's tuple.
 */
static int ppe_flow_parse_tuple(struct ppe_flow_spec *s, struct net *net,
				const struct flow_offload_tuple *t)
{
	const struct flow_offload *flow =
		container_of(t, struct flow_offload, tuplehash[t->dir].tuple);
	const struct flow_offload_tuple *back = &flow->tuplehash[!t->dir].tuple;
	const struct net_device *dev;
	struct neighbour *n;
	unsigned int i;

	s->mtu = t->mtu;
	for (i = 0; i < t->encap_num; i++) {
		if (t->encap[i].proto != htons(ETH_P_PPP_SES))
			continue;
		s->from_pppoe = true;
		s->from = t->encap[i].id;
	}

	/* Frames are sent to the address that the answers to them come from. */
	if (back->xmit_type == FLOW_OFFLOAD_XMIT_DIRECT) {
		ether_addr_copy(s->router, back->out.h_source);
		ether_addr_copy(s->sender, back->out.h_dest);
		return 0;
	}

	if (back->xmit_type == FLOW_OFFLOAD_XMIT_NEIGH) {
		n = dst_neigh_lookup(back->dst_cache, &t->src_v4);
		if (n) {
			neigh_ha_snapshot(s->sender, n, n->dev);
			neigh_release(n);
		}
	}

	guard(rcu)();
	dev = dev_get_by_index_rcu(net, t->iifidx);
	if (!dev)
		return PPE_REFUSE_IN;
	ether_addr_copy(s->router, dev->dev_addr);

	return 0;
}

static int ppe_flow_parse(struct ppe *ppe, struct net *net,
			  const struct flow_cls_offload *cls,
			  struct ppe_flow_spec *s)
{
	const struct flow_rule *rule =
		flow_cls_offload_flow_rule((struct flow_cls_offload *)cls);
	struct net_device *in, *out = NULL;
	int ret, ifindex;
	u16 vid = 0;

	ret = ppe_flow_parse_match(s, rule, &ifindex, &vid) ?:
	      ppe_flow_parse_actions(s, rule, &out) ?:
	      ppe_flow_parse_tuple(s, net, (const void *)cls->cookie);
	if (ret)
		return ret;

	scoped_guard(rcu) {
		in = dev_get_by_index_rcu(net, ifindex);
		if (!in || (ppe_l2_end(ppe, in, vid, &s->in) &&
			    (s->from_pppoe ||
			     ppe_l2_lane_end(ppe, in, vid, &s->in))) ||
		    !s->in.vsi ||
		    (s->from_pppoe && !is_valid_ether_addr(s->sender)))
			return PPE_REFUSE_IN;
	}

	if (!out || !is_valid_ether_addr(s->eth.h_dest))
		return PPE_REFUSE_OUT;
	vid = s->tagged ? s->vid : 0;
	if (ppe_l2_end(ppe, out, vid, &s->out) &&
	    (s->pppoe || ppe_l2_lane_end(ppe, out, vid, &s->out)))
		return PPE_REFUSE_OUT;

	/* Nobody tells about the qdisc of a bond. By default it has none. */
	if (netif_is_lag_master(out)) {
		guard(rcu)();
		if (rcu_dereference(out->qdisc)->handle)
			return PPE_REFUSE_QDISC;
	}

	return 0;
}

/* PPPoE sessions */

/*
 * The switch finds a session by its number and the server's address. Two VLANs
 * of a port cannot have the same. Without an entry it does not look for the flow
 * of a packet that arrives in one.
 */
static int ppe_session_get(struct ppe *ppe, u16 id, const u8 *mac,
			   const struct ppe_l2_end *at)
{
	struct ppe_session *e, *free = NULL;
	unsigned int i, users;

	for (i = 0; i < PPE_SESSIONS; i++) {
		e = &ppe->flows->sessions[i];
		if (!e->users) {
			free = free ?: e;
			continue;
		}
		if (e->id != id || !ether_addr_equal(e->mac, mac))
			continue;
		if (e->vsi == at->vsi)
			break;
		if (e->ports & at->ports)
			return -ENOSPC;
	}
	users = i < PPE_SESSIONS ? e->users : 0;
	e = users ? e : free;
	if (!e)
		return -ENOSPC;
	i = e - ppe->flows->sessions;
	e->users++;
	/* The ports of a bond may have changed since. */
	if (users && e->ports == at->ports)
		return i;

	e->id = id;
	e->ports = at->ports;
	e->vsi = at->vsi;
	ether_addr_copy(e->mac, mac);

	ppe_reg_set(ppe, PPE_TBL_PPPOE_SESSION, i,
		    FIELD_PREP(PPE_PPPOE_ID, e->id) |
		    FIELD_PREP(PPE_PPPOE_PORTS, e->ports) |
		    FIELD_PREP(PPE_PPPOE_L3_IF, e->vsi));
	ppe_reg_set(ppe, PPE_TBL_PPPOE_EXT1, i, ether_addr_to_u64(mac) >> 16);
	/* This makes it valid. */
	ppe_reg_set(ppe, PPE_TBL_PPPOE_EXT, i,
		    PPE_PPPOE_L3_IF_VALID | PPE_PPPOE_UNICAST |
		    PPE_PPPOE_BY_MAC |
		    FIELD_PREP(PPE_PPPOE_MAC_LOW,
			       ether_addr_to_u64(mac) & 0xffff));

	return i;
}

static void ppe_session_put(struct ppe *ppe, unsigned int i)
{
	if (--ppe->flows->sessions[i].users)
		return;

	ppe_tbl_clear(ppe, PPE_TBL_PPPOE_EXT, i);
	ppe_tbl_clear(ppe, PPE_TBL_PPPOE_EXT1, i);
	ppe_tbl_clear(ppe, PPE_TBL_PPPOE_SESSION, i);
}

/* What a flow refers to */

static void ppe_flow_put(struct ppe *ppe, struct ppe_flow *f)
{
	if (f->from >= 0)
		ppe_session_put(ppe, f->from);
	if (f->session >= 0)
		ppe_session_put(ppe, f->session);
	if (f->pub_ip >= 0)
		ppe_shared_put(ppe, PPE_SHARED_PUB_IP, f->pub_ip);
	if (f->eg_if >= 0)
		ppe_shared_put(ppe, PPE_SHARED_EG_L3_IF, f->eg_if);
	if (f->my_mac >= 0)
		ppe_shared_put(ppe, PPE_SHARED_MY_MAC, f->my_mac);
}

static bool ppe_flow_snat(const struct ppe_flow_spec *s)
{
	return s->new_src != s->src[0] || (s->new_ports ^ s->ports) >> 16;
}

static void ppe_flow_round(struct work_struct *work)
{
	struct ppe_flows *flows = container_of(to_delayed_work(work),
					       struct ppe_flows, wait);
	u64 round = flows->round + 1;

	WRITE_ONCE(flows->round, round);
	/* Who noted the round before this one has taken the entry away by now. */
	smp_mb();
	if (ppe_edma_rx_wait(flows->ppe))
		WRITE_ONCE(flows->past, round);
}

/* Is a round over that began after @left? */
static bool ppe_flow_is_past(const struct ppe_flows *flows, u64 left)
{
	return READ_ONCE(flows->past) > left;
}

/* Wait for that. */
static bool ppe_flow_wait(struct ppe_flows *flows, u64 left)
{
	if (ppe_flow_is_past(flows, left))
		return true;

	schedule_delayed_work(&flows->wait, 0);
	flush_delayed_work(&flows->wait);

	return ppe_flow_is_past(flows, left);
}

static bool ppe_flow_dnat(const struct ppe_flow_spec *s)
{
	return s->new_dst != s->dst[0] || (u16)(s->new_ports ^ s->ports);
}

static int ppe_flow_get_refs(struct ppe *ppe, const struct ppe_flow_spec *s,
			     struct ppe_flow *f)
{
	struct ppe_my_mac router = {
		.mac = ether_addr_to_u64(s->router),
		.valid = 1,
	};
	struct ppe_eg_l3_if eg = {
		.mac = ether_addr_to_u64(s->eth.h_source),
		.session = s->session,
		.pppoe = s->pppoe,
	};
	struct ppe_in_l3_if size = {
		.mru = min(s->mtu, PPE_MRU_ANY),
		.mtu = min(s->mtu, PPE_MRU_ANY),
	};
	u32 w[PPE_WORDS_eg_l3_if + PPE_WORDS_in_l3_if];
	u32 m[PPE_WORDS_my_mac];
	u64 *known;

	f->hop = (struct ppe_nexthop) {
		.to_port = 1,
		.port = s->out.dst,
		.c_fmt = s->tagged,
		.c_vid = s->vid,
		.mac = ether_addr_to_u64(s->eth.h_dest),
	};

	ppe_pack_my_mac(m, &router);
	f->my_mac = ppe_shared_get(ppe, PPE_SHARED_MY_MAC, m, "flow");
	if (f->my_mac < 0)
		return f->my_mac;
	known = &ppe->flows->routers[f->my_mac];
	if (*known != router.mac) {
		/* Frames to the one before may still wait for the host. */
		if (*known &&
		    !ppe_flow_wait(ppe->flows, READ_ONCE(ppe->flows->round)))
			return -EBUSY;
		WRITE_ONCE(*known, router.mac);
	}

	ppe_pack_eg_l3_if(w, &eg);
	ppe_pack_in_l3_if(w + PPE_WORDS_eg_l3_if, &size);
	f->eg_if = ppe_shared_get(ppe, PPE_SHARED_EG_L3_IF, w, "flow");
	if (f->eg_if < 0)
		return f->eg_if;
	f->hop.l3_if = f->eg_if;

	if (ppe_flow_snat(s)) {
		f->pub_ip = ppe_shared_get(ppe, PPE_SHARED_PUB_IP, &s->new_src,
					   "flow");
		if (f->pub_ip < 0)
			return f->pub_ip;
		f->hop.pub_ip = f->pub_ip;
	} else if (ppe_flow_dnat(s)) {
		f->hop.dnat_ip = s->new_dst;
	}

	if (s->pppoe && s->out.vsi) {
		f->session = ppe_session_get(ppe, s->session, s->eth.h_dest,
					     &s->out);
		if (f->session < 0)
			return f->session;
	}
	if (s->from_pppoe) {
		f->from = ppe_session_get(ppe, s->from, s->sender, &s->in);
		if (f->from < 0)
			return f->from;
	}

	return 0;
}

/* The way through the switch */

/* The next hop also says which queue a frame waits in. */
static int ppe_route_hop(struct ppe *ppe, const struct ppe_flow *f,
			 struct ppe_route *r)
{
	struct ppe_nexthop hop = f->hop;
	u32 w[PPE_WORDS_nexthop];
	u8 number = 0;
	int ret;

	if (r->dir != PPE_SHAPE_NONE) {
		number = ppe_shape_number(ppe, r->client, r->dir, r->sparse,
					  r->lane);
		ppe_shape_hop(r->dir, number, &f->out, &hop);
	}
	ppe_pack_nexthop(w, &hop);
	ret = ppe_shared_get(ppe, PPE_SHARED_NEXTHOP, w, "flow");
	if (ret < 0)
		return ret;
	r->nexthop = ret;
	r->number = number;

	return 0;
}

/*
 * Find out where a flow goes: straight to its port, or through the shaper. There
 * it is taken for a sparse one until it has shown that it is not.
 */
static int ppe_route_get(struct ppe *ppe, const struct ppe_flow *f,
			 struct ppe_route *r)
{
	u8 mac[ETH_ALEN];
	int ret;

	ppe_shape_header(ppe, &f->out, f->tagged, f->session >= 0);
	ppe_shape_header(ppe, &f->in, f->in.tag, f->from >= 0);
	*r = (struct ppe_route) {
		.dir = ppe_shape_way(ppe, &f->in, &f->out),
		.nexthop = -1,
	};
	if (r->dir != PPE_SHAPE_NONE) {
		r->sparse = true;
		r->lane = ppe->flows->lane++ %
				  ppe_shape_first(ppe, r->dir);
		if (r->dir == PPE_SHAPE_DOWN) {
			u64_to_ether_addr(f->hop.mac, mac);
			r->client = ppe_client_get(ppe, mac, f->source);
		} else if (is_valid_ether_addr(f->sender)) {
			r->client = ppe_client_get(ppe, f->sender, f->router);
		}
		ret = ppe_shape_route(ppe, r->client, r->dir, &f->out);
		if (ret)
			goto err_client;
		ppe_shape_host_first(ppe, r->dir);
	}

	ret = ppe_route_hop(ppe, f, r);
	if (ret)
		goto err_route;

	return 0;

err_route:
	if (r->dir != PPE_SHAPE_NONE)
		ppe_shape_unroute(ppe, r->client, r->dir, &f->out);
err_client:
	if (r->client)
		ppe_client_put(ppe, r->client);

	return ret;
}

static void ppe_route_put(struct ppe *ppe, const struct ppe_flow *f,
			  const struct ppe_route *r)
{
	ppe_shared_put(ppe, PPE_SHARED_NEXTHOP, r->nexthop);
	if (r->dir == PPE_SHAPE_NONE)
		return;

	ppe_shape_unroute(ppe, r->client, r->dir, &f->out);
	if (!r->client)
		return;
	if (!r->sparse)
		ppe_client_unbulk(r->client, r->dir, r->lane);
	ppe_client_put(ppe, r->client);
}

static u8 ppe_flow_profile(struct ppe *ppe, const struct ppe_flow *f)
{
	if (f->route.dir != PPE_SHAPE_NONE)
		return ppe_shape_profile(ppe, f->route.dir);

	return f->prio ? PPE_PROFILE_PRIO(PPE_PRIO_SPARSE) : 0;
}

/* Entries */

static void ppe_flow_pack(struct ppe *ppe, const struct ppe_flow_spec *s,
			  const struct ppe_flow *f, u32 *flow, u32 *host)
{
	bool snat = ppe_flow_snat(s), dnat = ppe_flow_dnat(s);
	struct ppe_flow6 e = {
		.valid = 1,
		.v6 = s->v6,
		.age = PPE_FLOW_AGE,
		.src_if_valid = 1,
		.src_if = s->in.vsi,
		.fwd = snat ? PPE_FWD_SNAT :
		       dnat ? PPE_FWD_DNAT : PPE_FWD_ROUTE,
		.nexthop = f->route.nexthop,
		.new_port = snat ? s->new_ports >> 16 : dnat ? s->new_ports : 0,
		.profile = ppe_flow_profile(ppe, f),
		.sport = s->ports >> 16,
		.dport = s->ports,
	};

	switch (s->proto) {
	case IPPROTO_TCP:
		e.proto = PPE_PROTO_TCP;
		break;
	case IPPROTO_UDP:
		e.proto = PPE_PROTO_UDP;
		break;
	default:
		/* It has no ports. Their place is the protocol's. */
		e.proto = PPE_PROTO_OTHER;
		e.sport = s->proto;
		e.dport = 0;
		break;
	}

	if (s->v6) {
		struct ppe_host6 h = { .valid = 1, .type = PPE_HOST_V6 };

		memcpy(h.addr, s->src, sizeof(h.addr));
		memcpy(e.daddr, s->dst, sizeof(e.daddr));
		ppe_pack_host6(host, &h);
		ppe_pack_flow6(flow, &e);
	} else {
		struct ppe_host4 h = {
			.valid = 1,
			.type = PPE_HOST_V4,
			.addr = s->src[0],
		};
		struct ppe_flow4 e4 = {
			.valid = 1,
			.proto = e.proto,
			.age = e.age,
			.src_if_valid = 1,
			.src_if = e.src_if,
			.fwd = e.fwd,
			.nexthop = e.nexthop,
			.new_port = e.new_port,
			.profile = e.profile,
			.daddr = s->dst[0],
			.sport = e.sport,
			.dport = e.dport,
		};

		ppe_pack_host4(host, &h);
		ppe_pack_flow4(flow, &e4);
	}
}

static void ppe_flow_read(struct ppe *ppe, const struct ppe_flow *f,
			  u32 *packets, u64 *bytes)
{
	u32 w[PPE_TBL_MAX_WORDS];

	ppe_tbl_read(ppe, PPE_TBL_FLOW_CNT, f->idx, w);
	*packets = w[0];
	*bytes = (w[1] | (u64)w[2] << 32) & PPE_FLOW_CNT_BYTES;
}

static void ppe_flow_count(struct ppe *ppe, struct ppe_flow *f)
{
	unsigned long elapsed = jiffies - f->since;
	u32 now_packets, packets;
	u64 now_bytes, bytes;

	ppe_flow_read(ppe, f, &now_packets, &now_bytes);
	bytes = (now_bytes - f->bytes) & PPE_FLOW_CNT_BYTES;
	/* The upper word was read after a carry into it, the lower one before. */
	if (bytes > (u64)(now_packets - f->packets) * PPE_MAX_FRAME) {
		ppe_flow_read(ppe, f, &now_packets, &now_bytes);
		bytes = (now_bytes - f->bytes) & PPE_FLOW_CNT_BYTES;
	}
	packets = now_packets - f->packets;
	f->packets = now_packets;
	f->bytes = now_bytes;

	f->recent += packets;
	if (elapsed >= HZ) {
		f->rate = div64_ul((u64)f->recent * HZ, elapsed);
		f->recent = 0;
		f->since = jiffies;
	}
	f->moved += bytes;
	f->new_bytes += bytes;
	if (!packets)
		return;

	f->used = jiffies;
	f->new_packets += packets;
}

static u32 ppe_entered_addrs(const u8 *router, const u8 *sender)
{
	u64 to = ether_addr_to_u64(router), from = ether_addr_to_u64(sender);

	return from ? jhash_3words(to, from, (to >> 32) << 16 | from >> 32, 0) : 0;
}

/*
 * Another flow has got an entry. If its frames are not like those of the last one,
 * the host has to take these before that is known.
 */
static void ppe_flow_enter(struct ppe *ppe, u32 idx, const struct ppe_flow *f)
{
	u64 *entered = &ppe->flows->entered[idx];
	u64 now = FIELD_PREP(PPE_ENTERED_VID, f->in.tag) |
		  FIELD_PREP(PPE_ENTERED_PORTS, f->in.ports) |
		  FIELD_PREP(PPE_ENTERED_ADDRS,
			     ppe_entered_addrs(f->router, f->sender));

	if (*entered == now)
		return;

	WRITE_ONCE(*entered, 0);
	if (ppe_flow_wait(ppe->flows, ppe->flows->left[idx]))
		WRITE_ONCE(*entered, now);
}

/* The sender's view: before the source or the destination is translated */
static u16 ppe_may_slot(u32 src, u32 dst, u32 ports, u8 proto)
{
	return jhash_3words(src, dst, ports, proto) % PPE_MAY_SLOTS;
}

/**
 * ppe_flow_may() - can the switch have a flow for a frame?
 * @ppe: the packet engine
 * @data: an IPv4 or IPv6 packet from an interface with a lane, with its Ethernet header
 * @len: its length
 *
 * Without one the frame would only come back. A few do in vain.
 *
 * Return: how it leaves then, from ppe_way(), or 0.
 */
int ppe_flow_may(const struct ppe *ppe, const void *data, unsigned int len)
{
	const struct ethhdr *eth = data;
	const struct ppe_may *may;
	u32 src, dst, ports = 0;
	const void *l4;
	u8 proto;

	if (eth->h_proto == htons(ETH_P_IP)) {
		const struct iphdr *ip = data + ETH_HLEN;

		l4 = ip + 1;
		if (len < ETH_HLEN + sizeof(*ip) + sizeof(ports) ||
		    ip->ihl != 5 || ip_is_fragment(ip))
			return 0;
		src = ntohl(ip->saddr);
		dst = ntohl(ip->daddr);
		proto = ip->protocol;
	} else {
		const struct ipv6hdr *ip = data + ETH_HLEN;

		l4 = ip + 1;
		if (len < ETH_HLEN + sizeof(*ip) + sizeof(ports))
			return 0;
		src = ntohl(ip->saddr.s6_addr32[3] ^ ip->saddr.s6_addr32[2]);
		dst = ntohl(ip->daddr.s6_addr32[3] ^ ip->daddr.s6_addr32[2]);
		proto = ip->nexthdr;
	}
	if (proto == IPPROTO_TCP || proto == IPPROTO_UDP)
		ports = get_unaligned_be32(l4);

	may = &ppe->flows->may[ppe_may_slot(src, dst, ports, proto)];

	return READ_ONCE(may->flows) ? ppe_way(ppe, READ_ONCE(may->port)) : 0;
}

static void ppe_flow_may_count(struct ppe_flows *flows, const struct ppe_flow *f,
			       int n)
{
	struct ppe_may *may = &flows->may[f->may];

	if (f->in.port != PPE_PORT_CPU)
		return;
	if (n > 0)
		WRITE_ONCE(may->port, f->out.port);
	WRITE_ONCE(may->flows, may->flows + n);
}

/*
 * The switch counts a frame as it comes in, without its checksum. conntrack counts
 * from the network header on. A frame from a lane has the tag of its VLAN.
 */
static void ppe_flow_report(struct ppe_flow *f, struct flow_stats *stats)
{
	bool tagged = f->in.port == PPE_PORT_CPU ? f->in.vid : f->in.tag;
	unsigned int header = ETH_HLEN + (tagged ? VLAN_HLEN : 0) +
			      (f->from >= 0 ? PPPOE_SES_HLEN : 0);
	s64 bytes = f->new_bytes - f->new_packets * header;

	flow_stats_update(stats, max(bytes, 0), f->new_packets, 0, f->used,
			  FLOW_ACTION_HW_STATS_DELAYED);
	f->new_packets = 0;
	f->new_bytes = min(bytes, 0);
}

/*
 * The entry goes first: what it refers to may be another flow's in the next
 * moment.
 */
static void ppe_flow_remove_one(struct ppe *ppe, struct ppe_flow *f,
				struct flow_stats *last)
{
	struct ppe_flows *flows = ppe->flows;

	ppe_flow_may_count(flows, f, -1);
	ppe_flow_del(ppe, f->idx);
	ppe_flow_prio_set(ppe, f->idx, 0);
	/* The counter stands still only now, the next flow here starts at 0. */
	ppe_flow_count(ppe, f);
	ppe_tbl_clear(ppe, PPE_TBL_FLOW_CNT, f->idx);
	if (last)
		ppe_flow_report(f, last);
	if (!--flows->host_users[f->host])
		ppe_host_del(ppe, f->host);
	/* Pairs with ppe_flow_round(). One serves all that end in the meantime. */
	smp_mb();
	flows->left[f->idx] = READ_ONCE(flows->round);
	schedule_delayed_work(&flows->wait, 1);
	flows->slot[f->idx] = NULL;
	flows->count--;
	ppe_route_put(ppe, f, &f->route);
	ppe_flow_put(ppe, f);
	rhashtable_remove_fast(&flows->table, &f->node, ppe_flow_params);
	kfree(f);
}

/* Add to @last what the flow has counted since it was last asked. */
static void ppe_flow_end(struct ppe *ppe, struct ppe_flow *f,
			 struct flow_stats *last)
{
	struct ppe_flow *second = f->other;

	if (second && f->again)
		swap(f, second);
	ppe_flow_remove_one(ppe, f, last);
	if (!second)
		return;
	/* The last frames are between the rounds. */
	usleep_range(PPE_FLOW_BETWEEN, 2 * PPE_FLOW_BETWEEN);
	ppe_flow_remove_one(ppe, second, NULL);
}

static void ppe_flow_remove(struct ppe *ppe, struct ppe_flow *f)
{
	ppe_flow_end(ppe, f, NULL);
}

/* The slowest of the flows at @ways goes. An IPv6 flow takes two entries. */
static bool ppe_flow_evict(struct ppe *ppe, unsigned int ways, bool v6)
{
	struct ppe_flow **slot = &ppe->flows->slot[ways];
	u32 rate, least = PPE_EVICT_RATE;
	unsigned int step = v6 ? 2 : 1;
	unsigned int i, k, at = 0;
	bool any;

	for (i = 0; i < PPE_FLOW_WAYS; i += step) {
		rate = 0;
		any = false;
		for (k = i; k < i + step; k++) {
			if (!slot[k])
				continue;
			ppe_flow_count(ppe, slot[k]);
			rate = max(rate, slot[k]->rate);
			any = true;
		}
		if (any && rate < least) {
			least = rate;
			at = i;
		}
	}
	if (least == PPE_EVICT_RATE)
		return false;

	for (k = at; k < at + step; k++) {
		if (!slot[k])
			continue;
		ppe_flow_remove(ppe, slot[k]);
		ppe->flows->evicted++;
	}

	return true;
}

/*
 * Where a flow can be depends on the slot of its source, so that one stays while
 * others go. Without the flow nothing would remove it.
 */
static int ppe_flow_squeeze(struct ppe *ppe, bool v6, const u32 *flow,
			    const u32 *host, u32 *idx, u32 *host_idx)
{
	u16 *users = ppe->flows->host_users;
	int ret;
	u32 at;

	ret = ppe_host_add(ppe, v6, host, &at);
	if (ret)
		return ret;

	users[at]++;
	ret = -ENOSPC;
	if (ppe_flow_evict(ppe, ppe_flow_ways(ppe, v6, flow, at), v6))
		ret = ppe_flow_op(ppe, PPE_OP_ADD, v6, flow, host, idx, host_idx);
	if (!--users[at] && ret)
		ppe_host_del(ppe, at);

	return ret;
}

static int ppe_flow_insert(struct ppe *ppe, const struct ppe_flow_spec *s,
			   struct ppe_flow *f)
{
	u32 flow[PPE_WORDS_flow6], host[PPE_WORDS_host6], idx, host_idx;
	struct ppe_flows *flows = ppe->flows;
	int ret;

	ppe_flow_pack(ppe, s, f, flow, host);
	ret = ppe_flow_op(ppe, PPE_OP_ADD, s->v6, flow, host, &idx, &host_idx);
	if (ret == -ENOSPC)
		ret = ppe_flow_squeeze(ppe, s->v6, flow, host, &idx, &host_idx);
	/*
	 * A client has moved to another port of the bridge, and the flowtable
	 * has not taken back the flow it had there.
	 */
	if (!ret && flows->slot[idx]) {
		ppe_flow_remove(ppe, flows->slot[idx]);
		ret = ppe_flow_op(ppe, PPE_OP_ADD, s->v6, flow, host, &idx,
				  &host_idx);
	}
	if (ret)
		return ret;

	ppe_flow_prio_set(ppe, idx, ppe_flow_profile(ppe, f));
	ppe_flow_enter(ppe, idx, f);
	/* That was for the flow that had the entry before. */
	clear_bit(idx, flows->stray);
	f->idx = idx;
	f->host = host_idx;
	flows->host_users[host_idx]++;
	flows->slot[idx] = f;
	flows->count++;
	flows->peak = max(flows->peak, flows->count);

	f->may = ppe_may_slot(s->src[0] ^ s->src[1], s->dst[0] ^ s->dst[1],
			      s->ports, s->proto);
	ppe_flow_may_count(flows, f, 1);

	return 0;
}

/**
 * ppe_flow_routes() - can a frame that names a flow have been routed by it?
 * @ppe: the packet engine
 * @dest: where the frame was sent to
 *
 * One that is only bridged names the flow with its IP addresses and ports as well,
 * but has its own tags. Safe in any context.
 *
 * Return: whether it was sent to the router.
 */
bool ppe_flow_routes(const struct ppe *ppe, const u8 *dest)
{
	u64 addr = ether_addr_to_u64(dest);
	unsigned int i;

	for (i = 0; i < ppe->tbl[PPE_TBL_MY_MAC].count; i++)
		if (READ_ONCE(ppe->flows->routers[i]) == addr)
			return true;

	return false;
}

/**
 * ppe_flow_entered() - with which tag a frame that a flow has routed came in
 * @ppe: the packet engine
 * @idx: entry of the flow
 * @port: where the frame came in
 * @eth: its addresses, or NULL if they do not matter
 *
 * It has the tag of the flow's next hop instead of its own. If it does not come in
 * like those of the flow, nobody knows that: its sender may have moved to another
 * port. The flow ends then, and the next ones keep their tag. Safe in any context.
 *
 * Return: the VLAN, 0 for none, or -ENOENT if nobody knows.
 */
int ppe_flow_entered(struct ppe *ppe, unsigned int idx, unsigned int port,
		     const struct ethhdr *eth)
{
	struct ppe_flows *flows = ppe->flows;
	u64 entered;
	u32 known;

	if (idx >= ppe->tbl[PPE_TBL_FLOW_FLAT].count)
		return -ENOENT;
	entered = READ_ONCE(flows->entered[idx]);
	if (!entered)
		return -ENOENT;

	known = FIELD_GET(PPE_ENTERED_ADDRS, entered);
	if (FIELD_GET(PPE_ENTERED_PORTS, entered) & BIT(port) &&
	    (!eth || !known ||
	     known == ppe_entered_addrs(eth->h_dest, eth->h_source)))
		return FIELD_GET(PPE_ENTERED_VID, entered);

	ppe_flow_stray(ppe, idx);

	return -ENOENT;
}

/**
 * ppe_flow_stray() - end a flow because of a frame that is not one of its own
 * @ppe: the packet engine
 * @idx: entry of the flow
 *
 * Safe in any context.
 */
void ppe_flow_stray(struct ppe *ppe, unsigned int idx)
{
	struct ppe_flows *flows = ppe->flows;

	if (idx < ppe->tbl[PPE_TBL_FLOW_FLAT].count &&
	    !test_and_set_bit(idx, flows->stray))
		schedule_work(&flows->clean);
}

static void ppe_flow_clean(struct work_struct *work)
{
	struct ppe_flows *flows = container_of(work, struct ppe_flows, clean);
	struct ppe *ppe = flows->ppe;
	unsigned int i;

	guard(mutex)(&ppe->conf);

	for_each_set_bit(i, flows->stray, ppe->tbl[PPE_TBL_FLOW_FLAT].count) {
		if (flows->slot[i])
			ppe_flow_remove(ppe, flows->slot[i]);
		clear_bit(i, flows->stray);
	}
}

/*
 * Have the entry say where the flow goes now. It is rewritten while frames use
 * it: the switch takes it over with the last word.
 */
static void ppe_flow_rewrite(struct ppe *ppe, const struct ppe_flow *f)
{
	u8 profile = ppe_flow_profile(ppe, f);
	u32 w[PPE_TBL_MAX_WORDS];

	ppe_tbl_read(ppe, PPE_TBL_FLOW_FLAT, f->idx, w);
	w[1] &= ~(PPE_FLOW_W1_NEXTHOP | PPE_FLOW_W1_PROFILE);
	w[1] |= FIELD_PREP(PPE_FLOW_W1_NEXTHOP, f->route.nexthop) |
		FIELD_PREP(PPE_FLOW_W1_PROFILE, profile & 1);
	w[2] &= ~PPE_FLOW_W2_PROFILE;
	w[2] |= FIELD_PREP(PPE_FLOW_W2_PROFILE, profile >> 1);
	ppe_tbl_set(ppe, PPE_TBL_FLOW_FLAT, f->idx, w);
	ppe_flow_prio_set(ppe, f->idx, profile);
}

/**
 * ppe_flow_reroute() - the shaper has started or stopped
 * @ppe: the packet engine, with &ppe.conf held
 *
 * A flow that finds no way any more goes back to the host.
 */
void ppe_flow_reroute(struct ppe *ppe)
{
	struct ppe_flows *flows = ppe->flows;
	struct ppe_route was, now;
	struct ppe_flow *f;
	unsigned int i;

	for (i = 0; i < ppe->tbl[PPE_TBL_FLOW_FLAT].count; i++) {
		f = flows->slot[i];
		if (!f)
			continue;
		if (ppe_route_get(ppe, f, &now)) {
			ppe_flow_remove(ppe, f);
			continue;
		}
		was = f->route;
		f->route = now;
		f->turn = 0;
		ppe_flow_rewrite(ppe, f);
		ppe_route_put(ppe, f, &was);
	}

	flows->looked = ktime_get_ns();
	flows->urged = flows->looked;
	if (ppe_shape_active(ppe))
		mod_delayed_work(system_percpu_wq, &flows->work,
				 msecs_to_jiffies(PPE_FLOW_LOOK));
}

/**
 * ppe_flow_urge() - look at the sparse flows now
 * @ppe: the packet engine
 *
 * The queue of some has filled. May be called from a timer.
 */
void ppe_flow_urge(struct ppe *ppe)
{
	mod_delayed_work(system_percpu_wq, &ppe->flows->work, 0);
}

/*
 * Send the flow into another queue. If there is no room for the next hop, it stays
 * where it is until the next look.
 */
static void ppe_flow_repoint(struct ppe *ppe, struct ppe_flow *f)
{
	struct ppe_route r = f->route;
	int was = r.nexthop;

	if (ppe_route_hop(ppe, f, &r))
		return;
	f->route = r;
	ppe_flow_rewrite(ppe, f);
	ppe_shared_put(ppe, PPE_SHARED_NEXTHOP, was);
}

/*
 * A flow is sparse as long as it takes less than a hundredth of the line. It has
 * to be well below that for a second to be one again.
 */
static void ppe_flow_classify(struct ppe *ppe, struct ppe_flow *f, u64 ns)
{
	struct ppe_route *r = &f->route;
	u64 limit, bytes;
	bool other;

	ppe_flow_count(ppe, f);
	bytes = f->moved;
	f->moved = 0;
	if (r->client)
		ppe_client_moved(r->client, r->dir, bytes);

	limit = mul_u64_u64_div_u64(ppe_shape_sparse(ppe, r->dir), ns,
				    NSEC_PER_SEC);
	limit = max(limit, PPE_FLOW_LITTLE);
	other = r->sparse ? bytes > limit : bytes < limit / 2;
	f->turn = other ? f->turn + 1 : 0;
	if (f->turn >= (r->sparse ? 1 : PPE_FLOW_SLOW)) {
		f->turn = 0;
		r->sparse = !r->sparse;
		if (r->sparse) {
			if (r->client)
				ppe_client_unbulk(r->client, r->dir, r->lane);
			r->lane = ppe->flows->lane++ %
				  ppe_shape_first(ppe, r->dir);
		} else {
			r->lane = r->client ?
				  ppe_client_bulk(ppe, r->client, r->dir) : 0;
		}
		ppe_flow_repoint(ppe, f);
	} else if (r->number != ppe_shape_number(ppe, r->client, r->dir,
						 r->sparse, r->lane) &&
		   !(r->sparse && ppe_shape_shared(ppe, r->dir, r->number))) {
		/*
		 * The client has got other queues. A sparse flow may stay in the
		 * shared one, where its frames would wait beside those in the new.
		 */
		ppe_flow_repoint(ppe, f);
	}
}

static void ppe_flow_work(struct work_struct *work)
{
	struct ppe_flows *flows = container_of(to_delayed_work(work),
					       struct ppe_flows, work);
	struct ppe *ppe = flows->ppe;
	u64 now, sparse, bulk;
	struct ppe_flow *f;
	unsigned int i;
	bool all;

	guard(mutex)(&ppe->conf);

	if (!ppe_shape_active(ppe))
		return;

	now = ktime_get_ns();
	sparse = now - flows->urged;
	bulk = now - flows->looked;
	all = bulk >= (PPE_FLOW_LOOK - 10) * NSEC_PER_MSEC;
	flows->urged = now;
	for (i = 0; i < ppe->tbl[PPE_TBL_FLOW_FLAT].count; i++) {
		f = flows->slot[i];
		if (!f || f->route.dir == PPE_SHAPE_NONE)
			continue;
		if (f->route.sparse)
			ppe_flow_classify(ppe, f, sparse);
		else if (all)
			ppe_flow_classify(ppe, f, bulk);
	}
	if (all) {
		flows->looked = now;
		bulk = 0;
		ppe_shape_work(ppe);
	}

	queue_delayed_work(system_percpu_wq, &flows->work,
			   nsecs_to_jiffies(PPE_FLOW_LOOK * NSEC_PER_MSEC -
					    bulk));
}

/* What the flowtable asks for */

/* It asks again for a flow whose frames still come to the host. */
static bool ppe_flow_kept(const struct ppe_flows *flows,
			  const struct ppe_l2_end *in,
			  const struct ppe_l2_end *out)
{
	return in->ports & flows->keep_in || out->ports & flows->keep_out;
}

static struct ppe_flow *ppe_flow_add(struct ppe *ppe,
				     const struct ppe_flow_block *b,
				     const struct ppe_flow_spec *s)
{
	struct ppe_flow *f;
	int ret;

	f = kzalloc_obj(*f);
	if (!f)
		return ERR_PTR(-ENOMEM);
	f->block = b;
	f->in = s->in;
	f->out = s->out;
	f->my_mac = -1;
	f->eg_if = -1;
	f->pub_ip = -1;
	f->session = -1;
	f->from = -1;
	f->prio = s->prio >= TC_PRIO_INTERACTIVE && s->prio <= TC_PRIO_MAX;
	f->tagged = s->tagged;
	ether_addr_copy(f->sender, s->sender);
	ether_addr_copy(f->router, s->router);
	ether_addr_copy(f->source, s->eth.h_source);
	f->used = jiffies;
	f->since = jiffies;
	f->rate = U32_MAX;

	ret = ppe_flow_get_refs(ppe, s, f) ?: ppe_route_get(ppe, f, &f->route);
	if (ret)
		goto err_refs;
	ret = ppe_flow_insert(ppe, s, f);
	if (ret)
		goto err_route;

	return f;

err_route:
	ppe_route_put(ppe, f, &f->route);
err_refs:
	ppe_flow_put(ppe, f);
	kfree(f);

	return ERR_PTR(ret);
}

/*
 * Both addresses are translated: the destination in the first round, at whose end
 * the frame is sent to the router again, and the source in the second.
 */
static int ppe_flow_split(struct ppe *ppe, struct ppe_flow_spec *s,
			  struct ppe_flow_spec *second)
{
	struct ppe_l2_end again;

	/* Between the rounds a frame has to fit in one buffer. */
	if (s->mtu > ETH_DATA_LEN || s->pppoe || s->from_pppoe ||
	    ppe_lane_again(ppe, &again))
		return PPE_REFUSE_TWICE;

	*second = *s;
	second->in = again;
	second->dst[0] = s->new_dst;
	second->ports = (s->ports & ~0xffff) | (u16)s->new_ports;

	s->out = again;
	s->new_src = s->src[0];
	s->new_ports = second->ports;
	s->tagged = false;
	s->vid = 0;
	/* Its own address as the sender's might be taken for a loop. */
	ether_addr_copy(s->eth.h_source, s->router);
	s->eth.h_source[0] ^= 0x02;
	ether_addr_copy(s->eth.h_dest, s->router);

	return 0;
}

/**
 * ppe_flow_wanted() - may packets pass by the stack?
 * @ppe: the packet engine
 * @in: ports that they arrive at
 * @out: ports that they leave by
 *
 * Return: true if there is a flowtable, and nothing on the ports has to see them.
 */
bool ppe_flow_wanted(struct ppe *ppe, u8 in, u8 out)
{
	const struct ppe_flows *flows = ppe->flows;

	guard(mutex)(&ppe->conf);

	return !list_empty(&flows->blocks) && !(in & flows->keep_in) &&
	       !(out & flows->keep_out);
}

static int ppe_flow_replace(struct ppe *ppe, const struct ppe_flow_block *b,
			    const struct flow_cls_offload *cls)
{
	struct ppe_flow_spec s = {}, second;
	struct ppe_flow *f, *g = NULL;
	struct ppe_flows *flows = ppe->flows;
	int ret;

	ret = ppe_flow_parse(ppe, b->net, cls, &s);
	f = rhashtable_lookup_fast(&flows->table, &cls->cookie,
				   ppe_flow_params);
	if (f && !ret && f->in.vsi == s.in.vsi)
		return 0;
	if (f)
		ppe_flow_remove(ppe, f);
	if (ret)
		return ppe_refuse(ppe, ret);

	if (s.v6 && (s.new_src != s.src[0] || s.new_dst != s.dst[0] ||
		     s.new_ports != s.ports))
		return ppe_refuse(ppe, PPE_REFUSE_NAT6);
	if (ppe_flow_kept(flows, &s.in, &s.out))
		return ppe_refuse(ppe, PPE_REFUSE_QDISC);

	if (ppe_flow_snat(&s) && ppe_flow_dnat(&s)) {
		ret = ppe_flow_split(ppe, &s, &second);
		if (ret)
			return ppe_refuse(ppe, ret);
		g = ppe_flow_add(ppe, b, &second);
		if (IS_ERR(g)) {
			ret = PTR_ERR(g);
			goto err;
		}
		g->again = true;
	}

	f = ppe_flow_add(ppe, b, &s);
	if (IS_ERR(f)) {
		ret = PTR_ERR(f);
		if (g)
			ppe_flow_remove(ppe, g);
		goto err;
	}
	f->cookie = cls->cookie;
	if (g) {
		f->other = g;
		g->other = f;
	}

	ret = rhashtable_insert_fast(&flows->table, &f->node, ppe_flow_params);
	if (ret)
		ppe_flow_remove(ppe, f);

	return ret;

err:
	return ret == -ENOSPC ? ppe_refuse(ppe, PPE_REFUSE_ROOM) : ret;
}

/* The flowtable takes the last count from the answer to FLOW_CLS_DESTROY. */
static int ppe_flow_stats(struct ppe *ppe, struct flow_cls_offload *cls)
{
	struct ppe_flow *f;

	f = rhashtable_lookup_fast(&ppe->flows->table, &cls->cookie,
				   ppe_flow_params);
	if (!f)
		return -ENOENT;

	if (cls->command == FLOW_CLS_DESTROY) {
		ppe_flow_end(ppe, f, &cls->stats);
		return 0;
	}
	ppe_flow_count(ppe, f);
	ppe_flow_report(f, &cls->stats);

	return 0;
}

static int ppe_flow_block_cb(enum tc_setup_type type, void *data, void *priv)
{
	struct flow_cls_offload *cls = data;
	struct ppe_flow_block *b = priv;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	guard(mutex)(&b->ppe->conf);

	switch (cls->command) {
	case FLOW_CLS_REPLACE:
		return ppe_flow_replace(b->ppe, b, cls);
	case FLOW_CLS_STATS:
	case FLOW_CLS_DESTROY:
		return ppe_flow_stats(b->ppe, cls);
	default:
		return -EOPNOTSUPP;
	}
}

static struct ppe_flow_block *ppe_flow_block_get(struct ppe *ppe,
						 const struct flow_block_offload *f)
{
	struct ppe_flow_block *b;

	guard(mutex)(&ppe->conf);

	list_for_each_entry(b, &ppe->flows->blocks, list) {
		if (b->table != f->block)
			continue;
		b->users++;
		return b;
	}

	b = kzalloc_obj(*b);
	if (!b)
		return NULL;
	b->users = 1;
	b->table = f->block;
	b->ppe = ppe;
	b->net = f->net;
	list_add(&b->list, &ppe->flows->blocks);

	return b;
}

static void ppe_flow_block_put(void *priv)
{
	struct ppe_flow_block *b = priv;
	struct ppe *ppe = b->ppe;
	struct ppe_flow *f;
	unsigned int i;

	guard(mutex)(&ppe->conf);

	if (--b->users)
		return;
	ppe_mroute_forget(ppe);
	for (i = 0; i < ppe->tbl[PPE_TBL_FLOW_FLAT].count; i++) {
		f = ppe->flows->slot[i];
		if (f && f->block == b)
			ppe_flow_remove(ppe, f);
	}
	list_del(&b->list);
	kfree(b);
}

/**
 * ppe_flow_setup() - a flowtable gets or loses a port
 * @ppe: the packet engine
 * @f: the flowtable
 *
 * The ports of a flowtable share one block.
 *
 * Return: 0 or an error.
 */
int ppe_flow_setup(struct ppe *ppe, struct flow_block_offload *f)
{
	struct ppe_flow_block *b;
	struct flow_block_cb *cb;

	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	cb = flow_block_cb_lookup(f->block, ppe_flow_block_cb, ppe);

	switch (f->command) {
	case FLOW_BLOCK_BIND:
		if (cb) {
			flow_block_cb_incref(cb);
			return 0;
		}
		b = ppe_flow_block_get(ppe, f);
		if (!b)
			return -ENOMEM;
		cb = flow_block_cb_alloc(ppe_flow_block_cb, ppe, b,
					 ppe_flow_block_put);
		if (IS_ERR(cb)) {
			ppe_flow_block_put(b);
			return PTR_ERR(cb);
		}
		flow_block_cb_incref(cb);
		flow_block_cb_add(cb, f);
		return 0;
	case FLOW_BLOCK_UNBIND:
		if (!cb)
			return -ENOENT;
		if (!flow_block_cb_decref(cb))
			flow_block_cb_remove(cb, f);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/*
 * A flowtable gets or loses a bond, which has no driver of its own to ask. If
 * it has ports too, it asks for every flow twice, which changes nothing.
 */
static int ppe_flow_bond_setup(struct net_device *dev, struct Qdisc *sch,
			       void *priv, enum tc_setup_type type,
			       void *type_data, void *data,
			       void (*cleanup)(struct flow_block_cb *cb))
{
	struct flow_block_offload *f = type_data;
	struct ppe *ppe = priv;
	struct ppe_flow_block *b;
	struct flow_block_cb *cb;
	struct ppe_l2_end end;

	if (type != TC_SETUP_FT || !dev || !netif_is_lag_master(dev))
		return -EOPNOTSUPP;

	switch (f->command) {
	case FLOW_BLOCK_BIND:
		if (ppe_l2_end(ppe, dev, 0, &end))
			return -EOPNOTSUPP;
		b = ppe_flow_block_get(ppe, f);
		if (!b)
			return -ENOMEM;
		cb = flow_indr_block_cb_alloc(ppe_flow_block_cb, dev, b,
					      ppe_flow_block_put, f, dev, sch,
					      data, ppe, cleanup);
		if (IS_ERR(cb)) {
			ppe_flow_block_put(b);
			return PTR_ERR(cb);
		}
		flow_block_cb_add(cb, f);
		list_add(&cb->driver_list, &ppe->flows->bonds);
		return 0;
	case FLOW_BLOCK_UNBIND:
		cb = flow_block_cb_lookup(f->block, ppe_flow_block_cb, dev);
		if (!cb)
			return -ENOENT;
		flow_indr_block_cb_remove(cb, f);
		list_del(&cb->driver_list);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/**
 * ppe_flow_leave() - remove the flows from and to some domains
 * @ppe: the packet engine
 * @vsis: the domains, which have no ports any more
 *
 * They have to be gone before another interface gets the domain.
 */
void ppe_flow_leave(struct ppe *ppe, u32 vsis)
{
	struct ppe_flow *f;
	unsigned int i;

	guard(mutex)(&ppe->conf);

	for (i = 0; i < ppe->tbl[PPE_TBL_FLOW_FLAT].count; i++) {
		f = ppe->flows->slot[i];
		if (f && vsis & (BIT(f->in.vsi) | BIT(f->out.vsi)))
			ppe_flow_remove(ppe, f);
	}
}

/**
 * ppe_flow_drop() - remove the flows over some ports
 * @ppe: the packet engine
 * @ports: those of a bond that has got or lost one
 *
 * An entry is for the ports that the bond had. The flowtable asks for a flow again
 * within a second if packets still come.
 */
void ppe_flow_drop(struct ppe *ppe, u8 ports)
{
	struct ppe_flow *f;
	unsigned int i;

	guard(mutex)(&ppe->conf);

	for (i = 0; i < ppe->tbl[PPE_TBL_FLOW_FLAT].count; i++) {
		f = ppe->flows->slot[i];
		if (f && ports & (f->in.ports | f->out.ports))
			ppe_flow_remove(ppe, f);
	}
}

/**
 * ppe_flow_lane_leave() - remove the flows to an interface of another device
 * @ppe: the packet engine
 * @number: port number of the interface
 */
void ppe_flow_lane_leave(struct ppe *ppe, u8 number)
{
	struct ppe_flow *f;
	unsigned int i;

	guard(mutex)(&ppe->conf);

	for (i = 0; i < ppe->tbl[PPE_TBL_FLOW_FLAT].count; i++) {
		f = ppe->flows->slot[i];
		if (f && ((f->in.port == PPE_PORT_CPU && f->in.dst == number) ||
			  (f->out.port == PPE_PORT_CPU && f->out.dst == number)))
			ppe_flow_remove(ppe, f);
	}
}

/**
 * ppe_flow_keep() - keep the flows over some ports in software
 * @ppe: the packet engine
 * @in: ports that they arrive at
 * @out: ports that they leave by
 */
void ppe_flow_keep(struct ppe *ppe, u8 in, u8 out)
{
	struct ppe_flows *flows = ppe->flows;
	struct ppe_flow *f;
	unsigned int i;

	guard(mutex)(&ppe->conf);

	if (flows->keep_in == in && flows->keep_out == out)
		return;
	flows->keep_in = in;
	flows->keep_out = out;

	for (i = 0; i < ppe->tbl[PPE_TBL_FLOW_FLAT].count; i++) {
		f = flows->slot[i];
		if (f && ppe_flow_kept(flows, &f->in, &f->out))
			ppe_flow_remove(ppe, f);
	}
}

/* How many there are, each direction for itself */
unsigned int ppe_flow_used(const struct ppe *ppe)
{
	return READ_ONCE(ppe->flows->count);
}

/* How many PPPoE sessions they leave and arrive in */
unsigned int ppe_flow_sessions(const struct ppe *ppe)
{
	unsigned int i, n = 0;

	for (i = 0; i < PPE_SESSIONS; i++)
		n += !!READ_ONCE(ppe->flows->sessions[i].users);

	return n;
}

/**
 * ppe_flow_show() - list the flows, and why others are not among them
 * @ppe: the packet engine
 * @s: where to
 */
void ppe_flow_show(struct ppe *ppe, struct seq_file *s)
{
	const struct ppe_flows *flows = ppe->flows;
	const struct ppe_flow *f;
	unsigned int i;

	guard(mutex)(&ppe->conf);

	seq_printf(s, "flows %u, peak %u, evicted %u\nrefused:", flows->count,
		   flows->peak, flows->evicted);
	for (i = PPE_REFUSE_MATCH; i < PPE_REFUSALS; i++)
		seq_printf(s, " %s %u", ppe_refusal_name[i], flows->refused[i]);
	seq_puts(s, "\nentry domain port vlan to vlan nexthop session from frames rate shaped sparse\n");
	for (i = 0; i < ppe->tbl[PPE_TBL_FLOW_FLAT].count; i++) {
		f = flows->slot[i];
		if (f)
			seq_printf(s, "%u %u %u %u %u %u %d %d %d %u %u %c %u\n",
				   i, f->in.vsi, f->in.port, f->in.vid,
				   f->out.dst, f->out.vid, f->route.nexthop,
				   f->session, f->from, f->packets, f->rate,
				   "du-"[f->route.dir], f->route.sparse);
	}
}

/* Setup */

/*
 * Frames of a flow that the kernel has to see: without a proper header, with IP
 * options, at the end of their TTL or larger than the route takes. The first
 * and the last of a TCP connection are not looked up at all.
 */
static void ppe_flow_exceptions_init(struct ppe *ppe)
{
	static const u8 exceptions[] = {
		0, 1, 2, 3,			/* Ethernet, PPPoE */
		5, 6, 7, 8, 9, 10, 12, 14, 20,	/* IPv4 */
		22, 23, 24, 25, 26, 30, 38,	/* IPv6 */
		42, 45, 55, 61,			/* TCP, UDP, UDP-Lite */
	};
	static const u8 flags[] = { TCPHDR_FIN, TCPHDR_SYN, TCPHDR_RST };
	u32 w[PPE_TCP_PATTERNS / 2] = {};
	unsigned int i;

	/* A pattern of zeros is that of every frame, so all are used. */
	for (i = 0; i < PPE_TCP_PATTERNS; i++) {
		u8 flag = flags[i % ARRAY_SIZE(flags)];

		w[i / 2] |= (FIELD_PREP(PPE_TCP_PATTERN, flag) |
			     FIELD_PREP(PPE_TCP_PATTERN_MASK, flag)) <<
			    (i % 2 * PPE_TCP_PATTERN_SHIFT);
	}
	for (i = 0; i < ARRAY_SIZE(w); i++)
		ppe_reg_set(ppe, PPE_TBL_L4_EXCEP_FLAGS, i, w[i]);

	for (i = 0; i < ppe->tbl[PPE_TBL_L3_EXCEP_CMD].count; i++) {
		ppe_reg_set(ppe, PPE_TBL_L3_EXCEP_CMD, i, PPE_CMD_FORWARD);
		ppe_reg_set(ppe, PPE_TBL_L3_EXCEP_FLOW, i, 0);
	}
	for (i = 0; i < ARRAY_SIZE(exceptions); i++) {
		ppe_reg_set(ppe, PPE_TBL_L3_EXCEP_CMD, exceptions[i],
			    PPE_CMD_TO_CPU);
		ppe_reg_set(ppe, PPE_TBL_L3_EXCEP_FLOW, exceptions[i], 1);
	}
}

/**
 * ppe_flow_init() - route what has an entry
 * @ppe: the packet engine, after a reset
 *
 * Every domain is an interface that routes. As long as no address is the
 * router's, no frame is looked up.
 *
 * Return: 0 or an error.
 */
int ppe_flow_init(struct ppe *ppe)
{
	struct ppe_in_l3_if route = {
		.mru = PPE_MRU_ANY,
		.mtu = PPE_MRU_ANY,
		.route_v4 = 1,
		.route_v6 = 1,
		.ttl_cmd = PPE_CMD_TO_CPU,
		.macs = GENMASK(7, 0),
		.pppoe = 1,
	};
	struct ppe_flows *flows;
	unsigned int i;
	u32 dirs = 0;
	int ret;

	flows = devm_kzalloc(ppe->dev, sizeof(*flows), GFP_KERNEL);
	if (!flows)
		return -ENOMEM;
	flows->slot = devm_kcalloc(ppe->dev, ppe->tbl[PPE_TBL_FLOW_FLAT].count,
				   sizeof(*flows->slot), GFP_KERNEL);
	flows->entered = devm_kcalloc(ppe->dev,
				      ppe->tbl[PPE_TBL_FLOW_FLAT].count,
				      sizeof(*flows->entered), GFP_KERNEL);
	flows->left = devm_kcalloc(ppe->dev, ppe->tbl[PPE_TBL_FLOW_FLAT].count,
				   sizeof(*flows->left), GFP_KERNEL);
	flows->routers = devm_kcalloc(ppe->dev, ppe->tbl[PPE_TBL_MY_MAC].count,
				      sizeof(*flows->routers), GFP_KERNEL);
	flows->stray = devm_bitmap_zalloc(ppe->dev,
					  ppe->tbl[PPE_TBL_FLOW_FLAT].count,
					  GFP_KERNEL);
	flows->host_users = devm_kcalloc(ppe->dev,
					 ppe->tbl[PPE_TBL_HOST_FLAT].count,
					 sizeof(*flows->host_users),
					 GFP_KERNEL);
	flows->may = devm_kcalloc(ppe->dev, PPE_MAY_SLOTS, sizeof(*flows->may),
				  GFP_KERNEL);
	if (!flows->slot || !flows->entered || !flows->left || !flows->routers ||
	    !flows->stray || !flows->host_users || !flows->may)
		return -ENOMEM;

	ret = rhashtable_init(&flows->table, &ppe_flow_params);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&flows->work, ppe_flow_work);
	INIT_WORK(&flows->clean, ppe_flow_clean);
	INIT_DELAYED_WORK(&flows->wait, ppe_flow_round);
	/* An entry that had no flow yet has noted round 0. */
	flows->round = 1;
	flows->past = 1;
	INIT_LIST_HEAD(&flows->blocks);
	INIT_LIST_HEAD(&flows->bonds);
	flows->ppe = ppe;
	ppe->flows = flows;

	ppe_flow_exceptions_init(ppe);

	for (i = 0; i < PPE_VSI_NOWHERE; i++) {
		ppe_entry_set(ppe, IN_L3_IF, i, in_l3_if, &route);
		ppe_reg_set(ppe, PPE_TBL_L3_VSI, i, PPE_L3_VSI_VALID |
			    FIELD_PREP(PPE_L3_VSI_IF, i));
	}

	/*
	 * What has no entry goes on by its MAC address, which is the host's. Were it
	 * trapped, the host would get it as it came, without what the rules change.
	 */
	ppe_reg_update(ppe, PPE_TBL_L3_ROUTE_CTRL, 0, PPE_ROUTE_MISS_CMD,
		       FIELD_PREP(PPE_ROUTE_MISS_CMD, PPE_CMD_FORWARD));

	/*
	 * Only the first fragment of a packet has the ports, so none is looked
	 * up, and neither is a TCP frame with one of the flags above. Frames out
	 * of a PPPoE session are looked up with source and destination exchanged,
	 * unless that is undone here.
	 */
	for (i = 0; i < PPE_FLOW_DIRS; i++)
		dirs |= (FIELD_PREP(PPE_FLOW_MISS_CMD, PPE_CMD_FORWARD) |
			 PPE_FLOW_SKIP_FRAGMENTS | PPE_FLOW_SKIP_SPECIAL |
			 (i == PPE_FLOW_DIR_TUNNEL ? PPE_FLOW_SWAP_KEY : 0)) <<
			(i * PPE_FLOW_DIR_BITS);
	for (i = 0; i < ppe->tbl[PPE_TBL_FLOW_CTRL1].count; i++)
		ppe_reg_set(ppe, PPE_TBL_FLOW_CTRL1, i, dirs);
	/* Twice the same hash would be one place for a flow and not two. */
	ppe_reg_set(ppe, PPE_TBL_FLOW_CTRL0, 0,
		    PPE_FLOW_ENABLE |
		    FIELD_PREP(PPE_FLOW_HASH0, PPE_HASH_CRC10) |
		    FIELD_PREP(PPE_FLOW_HASH1, PPE_HASH_XOR));

	ret = flow_indr_dev_register(ppe_flow_bond_setup, ppe);
	if (ret)
		rhashtable_destroy(&flows->table);

	return ret;
}

/* The flowtables went with the ports, and the flows with them. */
void ppe_flow_exit(struct ppe *ppe)
{
	flow_indr_dev_unregister(ppe_flow_bond_setup, ppe, ppe_flow_block_put);
	cancel_delayed_work_sync(&ppe->flows->work);
	disable_work_sync(&ppe->flows->clean);
	disable_delayed_work_sync(&ppe->flows->wait);
	rhashtable_destroy(&ppe->flows->table);
}
