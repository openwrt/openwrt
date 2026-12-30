// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Rules of tc and ethtool in the switch. The kernel's own classifiers and actions do the
 * same in software with the same rules and the same frames. Both have to agree about where
 * a frame goes, how it looks then, and what a rule has counted.
 */

#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/icmp.h>
#include <linux/icmpv6.h>
#include <linux/if_arp.h>
#include <linux/if_pppox.h>
#include <linux/if_vlan.h>
#include <linux/ppp_defs.h>
#include <linux/prandom.h>
#include <linux/rtnetlink.h>
#include <linux/tc_act/tc_csum.h>
#include <linux/tc_act/tc_gact.h>
#include <linux/tc_act/tc_mirred.h>
#include <linux/tc_act/tc_pedit.h>
#include <linux/tc_act/tc_sample.h>
#include <linux/tc_act/tc_skbedit.h>
#include <linux/tc_act/tc_vlan.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/pkt_cls.h>
#include <net/pkt_sched.h>

#include "ppe_acl.h"
#include "ppe_edma.h"
#include "ppe_l2.h"
#include "ppe_queue.h"
#include "ppe_tc.h"
#include "ppe_test_rule.h"
#include "ppe_test_shape.h"

/* The port that has the rules, and those that they name */
#define PPE_TEST_IN		1
#define PPE_TEST_OUT		2
#define PPE_TEST_ELSE		3

/* Requests */

static struct nlattr *ppe_test_nest(struct kunit *test, struct sk_buff *skb, int type)
{
	struct nlattr *a = nla_nest_start(skb, type);

	KUNIT_ASSERT_NOT_NULL(test, a);

	return a;
}

/* The parameters that all actions begin with are at the start of @parms. */
/* The time in which so many packets may pass, as tc gives a burst: in units of 64 ns */
static u64 ppe_test_burst_ticks(const struct ppe_test_act *a)
{
	return DIV_ROUND_UP_ULL((u64)a->packets * NSEC_PER_SEC, 64ULL * a->pps);
}

static void ppe_test_act(struct ppe_test_net *n, struct sk_buff *skb, unsigned int i,
			 const char *kind, int type, const void *parms, int len,
			 const struct ppe_test_act *a)
{
	struct nlattr *act = ppe_test_nest(n->test, skb, i), *opt, *keys, *key;

	KUNIT_ASSERT_EQ(n->test, nla_put_string(skb, TCA_ACT_KIND, kind), 0);
	if (a->late)
		KUNIT_ASSERT_EQ(n->test, nla_put_bitfield32(skb, TCA_ACT_HW_STATS,
							    TCA_ACT_HW_STATS_DELAYED,
							    TCA_ACT_HW_STATS_DELAYED), 0);
	/* Which ring a frame gets is nothing for software. */
	if (a->what == PPE_TEST_RING)
		KUNIT_ASSERT_EQ(n->test, nla_put_bitfield32(skb, TCA_ACT_FLAGS,
							    TCA_ACT_FLAGS_SKIP_SW,
							    TCA_ACT_FLAGS_SKIP_SW), 0);
	opt = ppe_test_nest(n->test, skb, TCA_ACT_OPTIONS);
	KUNIT_ASSERT_EQ(n->test, nla_put(skb, type, len, parms), 0);
	switch (a->what) {
	case PPE_TEST_PRIO:
		KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, TCA_SKBEDIT_PRIORITY, a->val), 0);
		break;
	case PPE_TEST_RING:
		KUNIT_ASSERT_EQ(n->test, nla_put_u16(skb, TCA_SKBEDIT_QUEUE_MAPPING, a->val), 0);
		break;
	case PPE_TEST_MARK:
		KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, TCA_SKBEDIT_MARK, a->val), 0);
		break;
	case PPE_TEST_PUSH:
	case PPE_TEST_TAG:
		KUNIT_ASSERT_EQ(n->test, nla_put_u16(skb, TCA_VLAN_PUSH_VLAN_ID, a->val), 0);
		if (a->tpid)
			KUNIT_ASSERT_EQ(n->test, nla_put_be16(skb, TCA_VLAN_PUSH_VLAN_PROTOCOL,
							      htons(a->tpid)), 0);
		if (a->pcp >= 0)
			KUNIT_ASSERT_EQ(n->test, nla_put_u8(skb, TCA_VLAN_PUSH_VLAN_PRIORITY,
							    a->pcp), 0);
		break;
	case PPE_TEST_TOS:
		if (type != TCA_PEDIT_PARMS_EX)
			break;
		keys = ppe_test_nest(n->test, skb, TCA_PEDIT_KEYS_EX);
		key = ppe_test_nest(n->test, skb, TCA_PEDIT_KEY_EX);
		KUNIT_ASSERT_EQ(n->test, nla_put_u16(skb, TCA_PEDIT_KEY_EX_HTYPE, a->v6 ?
						     TCA_PEDIT_KEY_EX_HDR_TYPE_IP6 :
						     TCA_PEDIT_KEY_EX_HDR_TYPE_IP4), 0);
		KUNIT_ASSERT_EQ(n->test, nla_put_u16(skb, TCA_PEDIT_KEY_EX_CMD,
						     TCA_PEDIT_KEY_EX_CMD_SET), 0);
		nla_nest_end(skb, key);
		nla_nest_end(skb, keys);
		break;
	case PPE_TEST_LIMIT:
		KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, TCA_POLICE_RESULT,
						     a->how & PPE_TEST_LESS_ENDS ? TC_ACT_OK :
										   TC_ACT_PIPE),
				0);
		if (a->pps) {
			KUNIT_ASSERT_EQ(n->test, nla_put_u64_64bit(skb, TCA_POLICE_PKTRATE64,
								   a->pps, TCA_POLICE_PAD), 0);
			KUNIT_ASSERT_EQ(n->test, nla_put_u64_64bit(skb, TCA_POLICE_PKTBURST64,
								   ppe_test_burst_ticks(a),
								   TCA_POLICE_PAD), 0);
		} else {
			/* The table is asked for, but the kernel has its own. */
			struct nlattr *rate = nla_reserve(skb, TCA_POLICE_RATE,
							  TC_RTAB_SIZE);

			KUNIT_ASSERT_NOT_NULL(n->test, rate);
			memset(nla_data(rate), 0, TC_RTAB_SIZE);
			if (a->how & PPE_TEST_PEAK)
				KUNIT_ASSERT_EQ(n->test, nla_put(skb, TCA_POLICE_PEAKRATE,
								 TC_RTAB_SIZE, nla_data(rate)), 0);
		}
		break;
	case PPE_TEST_SAMPLE:
		KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, TCA_SAMPLE_RATE, a->val), 0);
		KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, TCA_SAMPLE_PSAMPLE_GROUP, a->group), 0);
		if (a->trunc)
			KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, TCA_SAMPLE_TRUNC_SIZE,
							     a->trunc), 0);
		break;
	default:
		break;
	}
	nla_nest_end(skb, opt);
	nla_nest_end(skb, act);
}

/*
 * Returns the number of the last action. In software a frame for a ring is one that goes
 * on to the host.
 */
static unsigned int ppe_test_act_put(struct ppe_test_net *n, struct sk_buff *skb,
				     unsigned int i, const struct ppe_test_act *a, bool soft)
{
	static const struct ppe_test_act pass = { .what = PPE_TEST_PASS };
	struct tc_gact gact = {};
	struct tc_mirred mirred = {};
	struct tc_skbedit skbedit = { .action = TC_ACT_PIPE };
	struct tc_vlan vlan = { .action = TC_ACT_PIPE };
	struct tc_sample sample = { .action = TC_ACT_PIPE };
	struct tc_csum csum = {
		.action = TC_ACT_PIPE, .update_flags = TCA_CSUM_UPDATE_FLAG_IPV4HDR,
	};
	struct tc_police police = {
		.index = a->id,
		.action = a->how & PPE_TEST_MORE_GOES ? TC_ACT_PIPE : TC_ACT_SHOT,
		.mtu = a->val,
		.burst = PSCHED_NS2TICKS(div_u64((u64)a->burst * NSEC_PER_SEC, a->rate ?: 1)),
		.rate = {
			.rate = a->rate,
			.cell_log = 3,
			.linklayer = TC_LINKLAYER_ETHERNET,
			.overhead = a->how & PPE_TEST_OVERHEAD ? 4 : 0,
		},
		.peakrate = {
			.rate = a->how & PPE_TEST_PEAK ? 2 * a->rate : 0,
			.cell_log = 3,
			.linklayer = TC_LINKLAYER_ETHERNET,
		},
	};
	struct {
		struct tc_pedit_sel sel;
		struct tc_pedit_key key;
	} pedit = {
		.sel = { .action = TC_ACT_PIPE, .nkeys = 1 },
		.key = {
			.mask = (__force u32)htonl(~((u32)a->mask << (a->v6 ? 20 : 16))),
			.val = (__force u32)htonl(a->val << (a->v6 ? 20 : 16)),
			.off = 4 * a->off,
		},
	};
	const struct net_device *to;

	if (soft && a->what == PPE_TEST_RING)
		a = &pass;
	switch (a->what) {
	case PPE_TEST_PASS:
	case PPE_TEST_DROP:
	case PPE_TEST_TRAP:
		gact.action = a->what == PPE_TEST_PASS ? TC_ACT_OK :
			      a->what == PPE_TEST_DROP ? TC_ACT_SHOT : TC_ACT_TRAP;
		ppe_test_act(n, skb, ++i, "gact", TCA_GACT_PARMS, &gact, sizeof(gact), a);
		break;
	case PPE_TEST_TO:
	case PPE_TEST_COPY:
		mirred.action = a->what == PPE_TEST_COPY ? TC_ACT_PIPE : TC_ACT_STOLEN;
		mirred.eaction = a->what == PPE_TEST_COPY ? TCA_EGRESS_MIRROR : TCA_EGRESS_REDIR;
		to = a->val & PPE_TEST_SLOT(0) ? n->dev[a->val & 0xff] :
						 ppe_test_net_port(n, a->val);
		mirred.ifindex = to->ifindex;
		ppe_test_act(n, skb, ++i, "mirred", TCA_MIRRED_PARMS, &mirred, sizeof(mirred), a);
		break;
	case PPE_TEST_PRIO:
	case PPE_TEST_RING:
	case PPE_TEST_MARK:
		ppe_test_act(n, skb, ++i, "skbedit", TCA_SKBEDIT_PARMS, &skbedit,
			     sizeof(skbedit), a);
		break;
	case PPE_TEST_POP:
	case PPE_TEST_PUSH:
	case PPE_TEST_TAG:
		vlan.v_action = a->what == PPE_TEST_POP ? TCA_VLAN_ACT_POP :
				a->what == PPE_TEST_PUSH ? TCA_VLAN_ACT_PUSH :
							   TCA_VLAN_ACT_MODIFY;
		ppe_test_act(n, skb, ++i, "vlan", TCA_VLAN_PARMS, &vlan, sizeof(vlan), a);
		break;
	case PPE_TEST_TOS:
		ppe_test_act(n, skb, ++i, "pedit", TCA_PEDIT_PARMS_EX, &pedit, sizeof(pedit), a);
		if (!a->v6)
			ppe_test_act(n, skb, ++i, "csum", TCA_CSUM_PARMS, &csum, sizeof(csum), a);
		break;
	case PPE_TEST_LIMIT:
		ppe_test_act(n, skb, ++i, "police", TCA_POLICE_TBF, &police, sizeof(police), a);
		break;
	case PPE_TEST_SAMPLE:
		ppe_test_act(n, skb, ++i, "sample", TCA_SAMPLE_PARMS, &sample, sizeof(sample), a);
		break;
	}

	return i;
}

static struct tcmsg ppe_test_tcf_msg(struct ppe_test_net *n, unsigned int port,
				     const struct ppe_test_tcf *f)
{
	return (struct tcmsg) {
		.tcm_ifindex = f->block ? TCM_IFINDEX_MAGIC_BLOCK :
					  ppe_test_net_port(n, port)->ifindex,
		.tcm_parent = f->block ?:
			      TC_H_MAKE(TC_H_CLSACT, f->out ? TC_H_MIN_EGRESS : TC_H_MIN_INGRESS),
		.tcm_info = TC_H_MAKE((u32)f->pref << 16, (__force u16)htons(f->proto)),
	};
}

/**
 * ppe_test_tcf() - add a rule, or take it away
 * @n: the network
 * @port: port with the rule
 * @f: the rule, the only one at its place
 * @flags: TCA_CLS_FLAGS_*
 * @add: add it
 *
 * Return: the kernel's answer.
 */
int ppe_test_tcf(struct ppe_test_net *n, unsigned int port,
		 const struct ppe_test_tcf *f, u32 flags, bool add)
{
	const struct tcmsg tcm = ppe_test_tcf_msg(n, port, f);
	struct sk_buff *skb = ppe_test_req(n, add ? RTM_NEWTFILTER : RTM_DELTFILTER,
					   add ? NLM_F_CREATE | NLM_F_EXCL : 0,
					   &tcm, sizeof(tcm));
	struct nlattr *opt, *acts;
	unsigned int i, num = 0;
	bool typed = false;

	KUNIT_ASSERT_NOT_NULL(n->test, skb);
	KUNIT_ASSERT_EQ(n->test, nla_put_string(skb, TCA_KIND, f->flower ? "flower" : "matchall"),
			0);
	if (f->chain)
		KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, TCA_CHAIN, f->chain), 0);
	if (!add)
		return ppe_test_ask_for(n, skb, NULL, NULL);

	opt = ppe_test_nest(n->test, skb, TCA_OPTIONS);
	for (i = 0; i < f->keys; i++) {
		KUNIT_ASSERT_EQ(n->test, nla_put(skb, f->key[i].type, f->key[i].len,
						 f->key[i].val), 0);
		typed |= f->key[i].type == TCA_FLOWER_KEY_ETH_TYPE;
	}
	if (f->flower && !typed && !f->bare && f->proto != ETH_P_ALL)
		KUNIT_ASSERT_EQ(n->test, nla_put_be16(skb, TCA_FLOWER_KEY_ETH_TYPE,
						      htons(f->proto)), 0);
	KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, f->flower ? TCA_FLOWER_FLAGS :
							       TCA_MATCHALL_FLAGS, flags), 0);
	acts = ppe_test_nest(n->test, skb, f->flower ? TCA_FLOWER_ACT : TCA_MATCHALL_ACT);
	for (i = 0; i < f->acts; i++)
		num = ppe_test_act_put(n, skb, num, &f->act[i], flags & TCA_CLS_FLAGS_SKIP_HW);
	nla_nest_end(skb, acts);
	nla_nest_end(skb, opt);

	return ppe_test_ask_for(n, skb, NULL, NULL);
}

static void ppe_test_tcf_seen(void *to, const struct nlmsghdr *nlh)
{
	struct ppe_test_counted *c = to;
	struct gnet_stats_basic basic = {};
	struct gnet_stats_queue queue = {};
	const struct nlattr *a, *s;
	bool flower;

	if (nlh->nlmsg_type != RTM_NEWTFILTER)
		return;
	a = nlmsg_find_attr(nlh, sizeof(struct tcmsg), TCA_KIND);
	flower = a && !nla_strcmp(a, "flower");
	a = nlmsg_find_attr(nlh, sizeof(struct tcmsg), TCA_OPTIONS);
	s = a ? nla_find_nested(a, flower ? TCA_FLOWER_FLAGS : TCA_MATCHALL_FLAGS) : NULL;
	c->in_hw = s && nla_get_u32(s) & TCA_CLS_FLAGS_IN_HW;
	/* All actions of a rule count the same frames, the first one all of them. */
	a = a ? nla_find_nested(a, flower ? TCA_FLOWER_ACT : TCA_MATCHALL_ACT) : NULL;
	a = a ? nla_find_nested(a, 1) : NULL;
	a = a ? nla_find_nested(a, TCA_ACT_STATS) : NULL;
	if (!a)
		return;
	s = nla_find_nested(a, TCA_STATS_BASIC);
	if (s)
		nla_memcpy(&basic, s, sizeof(basic));
	s = nla_find_nested(a, TCA_STATS_QUEUE);
	if (s)
		nla_memcpy(&queue, s, sizeof(queue));
	/* It is there if 32 bits are too few. */
	s = nla_find_nested(a, TCA_STATS_PKT64);
	c->packets = s ? nla_get_u64(s) : basic.packets;
	c->bytes = basic.bytes;
	c->drops = queue.drops;
}

/* What the kernel says about a rule */
struct ppe_test_counted ppe_test_tcf_get(struct ppe_test_net *n, unsigned int port,
					 const struct ppe_test_tcf *f)
{
	struct tcmsg tcm = ppe_test_tcf_msg(n, port, f);
	struct ppe_test_counted c = {};
	struct sk_buff *skb;

	/* The first rule at its place */
	tcm.tcm_handle = 1;
	skb = ppe_test_req(n, RTM_GETTFILTER, NLM_F_ECHO, &tcm, sizeof(tcm));
	KUNIT_ASSERT_NOT_NULL(n->test, skb);
	KUNIT_ASSERT_EQ(n->test, nla_put_string(skb, TCA_KIND, f->flower ? "flower" : "matchall"),
			0);
	KUNIT_EXPECT_EQ(n->test, ppe_test_ask_for(n, skb, ppe_test_tcf_seen, &c), 0);

	return c;
}

/* Frames */

/* What a frame has, and a rule may ask for */
struct ppe_test_look {
	u8 dst[ETH_ALEN];
	u8 src[ETH_ALEN];
	u8 tags;
	u16 tpid[2];
	u16 tci[2];
	u16 session;			/* of PPPoE, or 0 */
	u16 proto;			/* behind all tags and the session */
	u8 ip_proto;
	struct in6_addr from;		/* an IPv4 address in the first word */
	struct in6_addr to;
	u8 tos;
	u8 ttl;
	u16 frag;			/* as IPv4 has it */
	u16 port[2];			/* ICMP has type and code in the first */
	u8 flags;
};

#define PPE_TEST_RULES		8
#define PPE_TEST_FRAMES		220

/**
 * struct ppe_test_rules - a port with rules
 * @n: the network
 * @rnd: where all chance comes from
 * @head: what each frame has
 * @f: the rules, by their place
 * @num: how many
 * @count: what each has counted, by the kernel alone and with the switch
 * @done: rules that the switch took
 * @refused: rules that it did not take
 */
struct ppe_test_rules {
	struct ppe_test_net *n;
	struct rnd_state rnd;
	struct ppe_test_look *head;
	struct ppe_test_tcf f[PPE_TEST_RULES];
	unsigned int num;
	struct ppe_test_counted count[2][PPE_TEST_RULES];
	unsigned int done;
	unsigned int refused;
};

static u32 ppe_test_any(struct ppe_test_rules *r, u32 n)
{
	return prandom_u32_state(&r->rnd) % n;
}

#define PPE_TEST_PICK(_r, _of)	((_of)[ppe_test_any(_r, ARRAY_SIZE(_of))])

/* Slots of devices */
enum {
	PPE_TEST_RULE_BR = PPE_TEST_FOREIGN + 1,
	PPE_TEST_RULE_V10,
	PPE_TEST_RULE_V20,
	PPE_TEST_RULE_S20,
	PPE_TEST_RULE_V30,
	PPE_TEST_RULE_V40,
};

static void ppe_test_rule_mac(u8 *mac, u8 kind, u8 i)
{
	const u8 a[ETH_ALEN] = { 0x02, 0, 0, 0, kind, i };

	ether_addr_copy(mac, a);
}

/* The host's address on the way in */
static const u8 *ppe_test_rule_host(struct ppe_test_rules *r)
{
	const struct net_device *br = r->n->dev[PPE_TEST_RULE_BR];

	return br ? br->dev_addr : ppe_test_net_port(r->n, PPE_TEST_IN)->dev_addr;
}

static void ppe_test_rule_l4(struct ppe_test_rules *r, struct ppe_test_look *h)
{
	static const u8 protos[] = {
		IPPROTO_TCP, IPPROTO_TCP, IPPROTO_UDP, IPPROTO_UDP, IPPROTO_ICMP,
		IPPROTO_UDPLITE, IPPROTO_SCTP, 253,
	};
	static const u16 ports[] = { 80, 443, 5000, 5001, 0x8001 };
	static const u16 icmp[2][3] = {
		{ ICMP_ECHO << 8, ICMP_ECHOREPLY << 8, ICMP_DEST_UNREACH << 8 | 1 },
		{ ICMPV6_ECHO_REQUEST << 8, ICMPV6_ECHO_REPLY << 8, ICMPV6_DEST_UNREACH << 8 | 4 },
	};
	static const u8 flags[] = { 0x02, 0x10, 0x12, 0x01, 0x18, 0x20, 0x04 };
	bool v6 = h->proto == ETH_P_IPV6;

	h->ip_proto = PPE_TEST_PICK(r, protos);
	h->port[0] = PPE_TEST_PICK(r, ports);
	h->port[1] = PPE_TEST_PICK(r, ports);
	h->flags = PPE_TEST_PICK(r, flags);
	if (h->ip_proto == IPPROTO_ICMP) {
		h->ip_proto = v6 ? IPPROTO_ICMPV6 : IPPROTO_ICMP;
		h->port[0] = PPE_TEST_PICK(r, icmp[v6]);
		h->port[1] = 0;
	}
	/* The first piece of a packet, or a later one */
	if (!v6 && !ppe_test_any(r, 6))
		h->frag = ppe_test_any(r, 2) ? IP_MF : 185;
}

static struct ppe_test_look ppe_test_rule_head(struct ppe_test_rules *r)
{
	static const u16 protos[] = {
		ETH_P_IP, ETH_P_IP, ETH_P_IP, ETH_P_IPV6, ETH_P_IPV6, ETH_P_ARP, PPE_TEST_ETYPE,
	};
	static const u16 tcis[] = {
		10, 10, 20, 3 << VLAN_PRIO_SHIFT | 10, 5 << VLAN_PRIO_SHIFT | 20,
		VLAN_CFI_MASK | 10, 1, 7 << VLAN_PRIO_SHIFT,
	};
	static const u8 toses[] = { 0, 0, 0xb8, 0xb9, 0x28, 0x22, 0x02, 0x03 };
	static const u8 ttls[] = { 64, 64, 64, 1, 0, 255 };
	struct ppe_test_look h = {};
	unsigned int tag;

	tag = ppe_test_any(r, 5);
	ppe_test_rule_mac(h.src, 0x10, PPE_TEST_IN);
	switch (ppe_test_any(r, 5)) {
	case 0:
		eth_broadcast_addr(h.dst);
		break;
	case 1:
		ether_addr_copy(h.dst, ppe_test_rule_host(r));
		break;
	default:
		ppe_test_rule_mac(h.dst, 0x10, ppe_test_any(r, 2) ? PPE_TEST_OUT :
								     PPE_TEST_ELSE);
	}
	if (tag == 1)
		h.tpid[h.tags++] = ETH_P_8021AD;
	if (tag >= 3 || (tag == 1 && ppe_test_any(r, 2)))
		h.tpid[h.tags++] = ETH_P_8021Q;
	h.tci[0] = PPE_TEST_PICK(r, tcis);
	h.tci[1] = PPE_TEST_PICK(r, tcis);

	h.proto = PPE_TEST_PICK(r, protos);
	if (h.proto != ETH_P_ARP && h.proto != PPE_TEST_ETYPE && !ppe_test_any(r, 6))
		h.session = 0x100 + ppe_test_any(r, 2);
	h.tos = PPE_TEST_PICK(r, toses);
	h.ttl = PPE_TEST_PICK(r, ttls);
	if (h.proto == ETH_P_IPV6) {
		h.from.s6_addr32[0] = htonl(0x20010db8);
		h.from.s6_addr32[1 + ppe_test_any(r, 3)] = htonl(1 + ppe_test_any(r, 3));
		h.to.s6_addr32[0] = htonl(0x20010db8);
		h.to.s6_addr32[1 + ppe_test_any(r, 3)] = htonl(1 + ppe_test_any(r, 3));
	} else {
		h.from.s6_addr32[0] = htonl(0xc0000201 + ppe_test_any(r, 4));
		h.to.s6_addr32[0] = htonl(0xc6336401 + ppe_test_any(r, 4));
	}
	if (h.proto == ETH_P_IP || h.proto == ETH_P_IPV6)
		ppe_test_rule_l4(r, &h);

	return h;
}

static void *ppe_test_rule_ip(void *d, const struct ppe_test_look *h, unsigned int len)
{
	struct ipv6hdr *ip6h = d;
	struct iphdr *iph = d;

	if (h->proto == ETH_P_IPV6) {
		*ip6h = (struct ipv6hdr) {
			.payload_len = htons(len), .nexthdr = h->ip_proto, .hop_limit = h->ttl,
			.saddr = h->from, .daddr = h->to,
		};
		ip6_flow_hdr(ip6h, h->tos, 0);
		return ip6h + 1;
	}

	*iph = (struct iphdr) {
		.version = 4, .ihl = 5, .tos = h->tos, .tot_len = htons(sizeof(*iph) + len),
		.frag_off = htons(h->frag), .ttl = h->ttl, .protocol = h->ip_proto,
		.saddr = h->from.s6_addr32[0], .daddr = h->to.s6_addr32[0],
	};
	iph->check = ip_fast_csum(iph, iph->ihl);

	return iph + 1;
}

/* Returns the end of what is in there. */
static u8 *ppe_test_rule_arp(u8 *d, const struct ppe_test_look *h)
{
	struct arphdr *arp = (struct arphdr *)d;

	*arp = (struct arphdr) {
		.ar_hrd = htons(ARPHRD_ETHER), .ar_pro = htons(ETH_P_IP),
		.ar_hln = ETH_ALEN, .ar_pln = 4, .ar_op = htons(ARPOP_REPLY),
	};
	d += sizeof(*arp);
	ether_addr_copy(d, h->src);
	memcpy(d + ETH_ALEN, &h->from, 4);
	ether_addr_copy(d + ETH_ALEN + 4, h->dst);
	memcpy(d + 2 * ETH_ALEN + 4, &h->to, 4);

	return d + 2 * (ETH_ALEN + 4);
}

/* Write frame number @id. It ends with that number. */
static void ppe_test_rule_frame(struct ppe_test_rules *r, unsigned int id, unsigned int port)
{
	const struct ppe_test_look *h = &r->head[id];
	bool ip = h->proto == ETH_P_IP || h->proto == ETH_P_IPV6;
	struct ppe_test_sent *s = &r->n->sent[id];
	unsigned int l4 = h->ip_proto == IPPROTO_TCP ? 20 : 8, i;
	__be16 *w = (__be16 *)(s->data + 2 * ETH_ALEN);
	u8 *d;

	memset(s, 0, sizeof(*s));
	s->port = port;
	ether_addr_copy(s->data, h->dst);
	ether_addr_copy(s->data + ETH_ALEN, h->src);
	for (i = 0; i < h->tags; i++) {
		*w++ = htons(h->tpid[i]);
		*w++ = htons(h->tci[i]);
	}
	*w++ = htons(h->session ? ETH_P_PPP_SES : h->proto);
	if (h->session) {
		*w++ = htons(0x1100);
		*w++ = htons(h->session);
		*w++ = htons(2 + (h->proto == ETH_P_IPV6 ? 40 : 20) + l4 + 4);
		*w++ = htons(h->proto == ETH_P_IPV6 ? PPP_IPV6 : PPP_IP);
	}
	d = (u8 *)w;
	if (ip) {
		d = ppe_test_rule_ip(d, h, l4 + 4);
		*(__be16 *)d = htons(h->port[0]);
		*(__be16 *)(d + 2) = htons(h->port[1]);
		if (h->ip_proto == IPPROTO_TCP) {
			d[12] = 5 << 4;
			d[13] = h->flags;
		}
		d += l4;
	} else if (h->proto == ETH_P_ARP) {
		d = ppe_test_rule_arp(d, h);
	}
	*(__be16 *)d = htons(PPE_TEST_MAGIC);
	*(__be16 *)(d + 2) = htons(id);
	s->len = max_t(unsigned int, d + 4 - s->data, 64);
	KUNIT_ASSERT_LE(r->n->test, d + 4 - s->data, sizeof(s->data));
	snprintf(s->what, sizeof(s->what), "%*phN", (int)(sizeof(s->what) / 2 - 1),
		 s->data + 2 * ETH_ALEN);
}

/* All stations say where they are, in all VLANs. */
static void ppe_test_rule_meet(struct ppe_test_rules *r)
{
	static const u16 vids[] = { 0, 1, 10, 20 };
	struct ppe_test_net *n = r->n;
	unsigned int i, port;

	n->num = 0;
	for (i = 0; i < ARRAY_SIZE(vids); i++)
		for (port = PPE_TEST_IN; port <= PPE_TEST_ELSE; port++) {
			struct ppe_test_look *h = &r->head[n->num];

			*h = (struct ppe_test_look) {
				.tags = !!vids[i], .tpid[0] = ETH_P_8021Q, .tci[0] = vids[i],
				.proto = PPE_TEST_ETYPE,
			};
			eth_broadcast_addr(h->dst);
			ppe_test_rule_mac(h->src, 0x10, port);
			ppe_test_rule_frame(r, n->num++, port);
		}
	ppe_test_flood(n, 1);
	ppe_test_flood(n, 0);
}

static void ppe_test_rule_frames(struct ppe_test_rules *r)
{
	unsigned int i;

	r->n->num = PPE_TEST_FRAMES;
	for (i = 0; i < r->n->num; i++) {
		r->head[i] = ppe_test_rule_head(r);
		ppe_test_rule_frame(r, i, PPE_TEST_IN);
	}
}

/* Rules */

static void ppe_test_key(struct ppe_test_tcf *f, u16 type, const void *val, u8 len)
{
	struct ppe_test_key *k = &f->key[f->keys++];

	k->type = type;
	k->len = len;
	memcpy(k->val, val, len);
}

static void ppe_test_key8(struct ppe_test_tcf *f, u16 type, u8 val)
{
	ppe_test_key(f, type, &val, 1);
}

static void ppe_test_key16(struct ppe_test_tcf *f, u16 type, u16 val)
{
	__be16 v = htons(val);

	ppe_test_key(f, type, &v, 2);
}

/* The mask of an address follows it, and of a port as well. */
static void ppe_test_key_ip(struct ppe_test_rules *r, struct ppe_test_tcf *f, bool v6,
			    u16 type, const struct in6_addr *a)
{
	static const u8 lens[2][5] = { { 32, 32, 31, 24, 8 }, { 128, 128, 126, 64, 40 } };
	struct in6_addr mask = {};
	unsigned int i, len = PPE_TEST_PICK(r, lens[v6]);

	for (i = 0; i < len; i++)
		mask.s6_addr[i / 8] |= 0x80 >> i % 8;
	ppe_test_key(f, type, a, v6 ? 16 : 4);
	ppe_test_key(f, type + 1, &mask, v6 ? 16 : 4);
}

static void ppe_test_key_flags(struct ppe_test_tcf *f, u32 key, u32 mask)
{
	__be32 v[2] = { htonl(key), htonl(mask) };

	ppe_test_key(f, TCA_FLOWER_KEY_FLAGS, &v[0], 4);
	ppe_test_key(f, TCA_FLOWER_KEY_FLAGS_MASK, &v[1], 4);
}

static void ppe_test_key_port(struct ppe_test_rules *r, struct ppe_test_tcf *f, bool tcp,
			      bool dst, u16 port)
{
	static const u16 masks[] = { 0xffff, 0xffff, 0xfff0, 0xff00 };
	u16 mask = PPE_TEST_PICK(r, masks);

	if (!ppe_test_any(r, 3)) {
		ppe_test_key16(f, dst ? TCA_FLOWER_KEY_PORT_DST_MIN : TCA_FLOWER_KEY_PORT_SRC_MIN,
			       max(port - ppe_test_any(r, 80), 1U));
		ppe_test_key16(f, dst ? TCA_FLOWER_KEY_PORT_DST_MAX : TCA_FLOWER_KEY_PORT_SRC_MAX,
			       port + 1 + ppe_test_any(r, 400));
		return;
	}
	ppe_test_key16(f, (tcp ? TCA_FLOWER_KEY_TCP_SRC : TCA_FLOWER_KEY_UDP_SRC) + dst, port);
	ppe_test_key16(f, (tcp ? TCA_FLOWER_KEY_TCP_SRC_MASK : TCA_FLOWER_KEY_UDP_SRC_MASK) + dst,
		       mask);
}

static void ppe_test_keys_l4(struct ppe_test_rules *r, struct ppe_test_tcf *f,
			     const struct ppe_test_look *h)
{
	bool v6 = h->proto == ETH_P_IPV6, tcp = h->ip_proto == IPPROTO_TCP;
	unsigned int before;
	u8 mask;

	ppe_test_key8(f, TCA_FLOWER_KEY_IP_PROTO, h->ip_proto);
	if (h->frag) {
		ppe_test_key_flags(f, TCA_FLOWER_KEY_FLAGS_IS_FRAGMENT |
				      (h->frag == IP_MF ? TCA_FLOWER_KEY_FLAGS_FRAG_IS_FIRST : 0),
				   TCA_FLOWER_KEY_FLAGS_IS_FRAGMENT |
				   (ppe_test_any(r, 2) ? TCA_FLOWER_KEY_FLAGS_FRAG_IS_FIRST : 0));
		return;
	}
	before = f->keys;
	if (tcp || h->ip_proto == IPPROTO_UDP) {
		if (!ppe_test_any(r, 3))
			ppe_test_key_port(r, f, tcp, false, h->port[0]);
		if (!ppe_test_any(r, 2))
			ppe_test_key_port(r, f, tcp, true, h->port[1]);
	}
	if (tcp && !ppe_test_any(r, 3)) {
		mask = ppe_test_any(r, 2) ? h->flags : 0x3f;
		ppe_test_key16(f, TCA_FLOWER_KEY_TCP_FLAGS, h->flags);
		ppe_test_key16(f, TCA_FLOWER_KEY_TCP_FLAGS_MASK, mask);
	}
	if (h->ip_proto == IPPROTO_ICMP || h->ip_proto == IPPROTO_ICMPV6) {
		ppe_test_key8(f, v6 ? TCA_FLOWER_KEY_ICMPV6_TYPE : TCA_FLOWER_KEY_ICMPV4_TYPE,
			      h->port[0] >> 8);
		if (ppe_test_any(r, 2))
			ppe_test_key8(f, v6 ? TCA_FLOWER_KEY_ICMPV6_CODE :
					      TCA_FLOWER_KEY_ICMPV4_CODE, h->port[0]);
	}
	/* To tc all of these are 0 in a fragment. The switch knows those of the first one. */
	if (f->keys > before)
		ppe_test_key_flags(f, 0, TCA_FLOWER_KEY_FLAGS_IS_FRAGMENT);
}

static void ppe_test_keys_ip(struct ppe_test_rules *r, struct ppe_test_tcf *f,
			     const struct ppe_test_look *h)
{
	static const u8 masks[] = { 0xff, 0xfc, 0x03 };
	bool v6 = h->proto == ETH_P_IPV6;

	if (!ppe_test_any(r, 3)) {
		ppe_test_key8(f, TCA_FLOWER_KEY_IP_TOS, h->tos);
		ppe_test_key8(f, TCA_FLOWER_KEY_IP_TOS_MASK, PPE_TEST_PICK(r, masks));
	}
	if (!ppe_test_any(r, 6)) {
		ppe_test_key8(f, TCA_FLOWER_KEY_IP_TTL, h->ttl);
		ppe_test_key8(f, TCA_FLOWER_KEY_IP_TTL_MASK, 0xff);
	}
	if (!ppe_test_any(r, 3))
		ppe_test_key_ip(r, f, v6, v6 ? TCA_FLOWER_KEY_IPV6_SRC : TCA_FLOWER_KEY_IPV4_SRC,
				&h->from);
	if (!ppe_test_any(r, 3))
		ppe_test_key_ip(r, f, v6, v6 ? TCA_FLOWER_KEY_IPV6_DST : TCA_FLOWER_KEY_IPV4_DST,
				&h->to);
	if (ppe_test_any(r, 3))
		ppe_test_keys_l4(r, f, h);
}

/* Returns whether the rule says what is in the frame behind the tags. */
static bool ppe_test_keys_tags(struct ppe_test_rules *r, struct ppe_test_tcf *f,
			       const struct ppe_test_look *h, u16 proto)
{
	static const u16 types[2][3] = {
		{ TCA_FLOWER_KEY_VLAN_ID, TCA_FLOWER_KEY_VLAN_PRIO, TCA_FLOWER_KEY_VLAN_ETH_TYPE },
		{ TCA_FLOWER_KEY_CVLAN_ID, TCA_FLOWER_KEY_CVLAN_PRIO,
		  TCA_FLOWER_KEY_CVLAN_ETH_TYPE },
	};
	unsigned int i;
	u16 vid;

	for (i = 0; i < h->tags; i++) {
		vid = h->tci[i] & VLAN_VID_MASK;
		/* This one is not in the byte order of the wire. */
		if (ppe_test_any(r, 10) < 7)
			ppe_test_key(f, types[i][0], &vid, 2);
		if (!ppe_test_any(r, 4))
			ppe_test_key8(f, types[i][1], h->tci[i] >> VLAN_PRIO_SHIFT);
		if (!ppe_test_any(r, 3))
			return false;
		ppe_test_key16(f, types[i][2], i + 1 < h->tags ? h->tpid[i + 1] : proto);
	}

	return true;
}

static void ppe_test_keys(struct ppe_test_rules *r, struct ppe_test_tcf *f,
			  const struct ppe_test_look *h)
{
	u8 some[ETH_ALEN] = { 0xff, 0xff, 0xff }, all[ETH_ALEN];
	u16 proto = h->session ? ETH_P_PPP_SES : h->proto;

	eth_broadcast_addr(all);
	if (!ppe_test_any(r, 4)) {
		ppe_test_key(f, TCA_FLOWER_KEY_ETH_DST, h->dst, ETH_ALEN);
		ppe_test_key(f, TCA_FLOWER_KEY_ETH_DST_MASK, ppe_test_any(r, 3) ? all : some,
			     ETH_ALEN);
	}
	if (!ppe_test_any(r, 6)) {
		ppe_test_key(f, TCA_FLOWER_KEY_ETH_SRC, h->src, ETH_ALEN);
		ppe_test_key(f, TCA_FLOWER_KEY_ETH_SRC_MASK, all, ETH_ALEN);
	}
	if (f->proto == ETH_P_ALL)
		return;
	ppe_test_key16(f, TCA_FLOWER_KEY_ETH_TYPE, f->proto);
	if (!ppe_test_keys_tags(r, f, h, proto))
		return;
	if (h->session) {
		if (ppe_test_any(r, 2))
			ppe_test_key16(f, TCA_FLOWER_KEY_PPPOE_SID, h->session);
		if (!ppe_test_any(r, 3))
			return;
		ppe_test_key16(f, TCA_FLOWER_KEY_PPP_PROTO, h->proto == ETH_P_IPV6 ? PPP_IPV6 :
										      PPP_IP);
	}
	if (h->proto == ETH_P_IP || h->proto == ETH_P_IPV6) {
		ppe_test_keys_ip(r, f, h);
	} else if (h->proto == ETH_P_ARP) {
		if (ppe_test_any(r, 2))
			ppe_test_key_ip(r, f, false, TCA_FLOWER_KEY_ARP_SIP, &h->from);
		if (ppe_test_any(r, 2))
			ppe_test_key_ip(r, f, false, TCA_FLOWER_KEY_ARP_TIP, &h->to);
		if (!ppe_test_any(r, 6))
			ppe_test_key8(f, TCA_FLOWER_KEY_ARP_OP, ARPOP_REPLY);
	}
}

/* Is there a key of flower for this? */
static bool ppe_test_has(const struct ppe_test_tcf *f, u16 type, u16 val)
{
	unsigned int i;

	for (i = 0; i < f->keys; i++)
		if (f->key[i].type == type &&
		    (!val || *(const __be16 *)f->key[i].val == htons(val)))
			return true;

	return false;
}

static struct ppe_test_act *ppe_test_does(struct ppe_test_tcf *f, enum ppe_test_do what, u32 val)
{
	struct ppe_test_act *a = &f->act[f->acts++];

	*a = (struct ppe_test_act) { .what = what, .val = val, .pcp = -1 };

	return a;
}

static void ppe_test_does_tag(struct ppe_test_rules *r, struct ppe_test_tcf *f)
{
	static const u16 vids[] = { 10, 20, 30 };
	bool tagged = eth_type_vlan(htons(f->proto));
	struct ppe_test_act *a;

	if (tagged && ppe_test_any(r, 2)) {
		ppe_test_does(f, PPE_TEST_POP, 0);
		return;
	}
	a = ppe_test_does(f, tagged && ppe_test_any(r, 4) ? PPE_TEST_TAG : PPE_TEST_PUSH,
			  PPE_TEST_PICK(r, vids));
	a->tpid = tagged && a->what == PPE_TEST_TAG ? f->proto :
		  ppe_test_any(r, 3) ? ETH_P_8021Q : ETH_P_8021AD;
	/* To write a priority of 0 is the same as not to write one, by what tc tells. */
	if (ppe_test_any(r, 2))
		a->pcp = 1 + ppe_test_any(r, 7);
}

static void ppe_test_acts(struct ppe_test_rules *r, struct ppe_test_tcf *f)
{
	static const u8 prios[] = { 0, TC_PRIO_FILLER, TC_PRIO_BULK, TC_PRIO_INTERACTIVE };
	static const u8 to[] = { PPE_TEST_OUT, PPE_TEST_ELSE, PPE_TEST_IN };
	/* Behind two tags, or PPPoE, pedit of the kernel writes to the wrong place. */
	bool v4 = f->proto == ETH_P_IP || ppe_test_has(f, TCA_FLOWER_KEY_VLAN_ETH_TYPE, ETH_P_IP);
	bool v6 = f->proto == ETH_P_IPV6 ||
		  ppe_test_has(f, TCA_FLOWER_KEY_VLAN_ETH_TYPE, ETH_P_IPV6);
	struct ppe_test_act *a;

	if (!ppe_test_any(r, 8))
		ppe_test_does(f, PPE_TEST_COPY, ppe_test_any(r, 6) ? PPE_TEST_ELSE : PPE_TEST_OUT);
	else if (!ppe_test_any(r, 12))
		ppe_test_does(f, PPE_TEST_SAMPLE, 1 + ppe_test_any(r, 20))->group = 1;
	if ((v4 || v6) && !ppe_test_any(r, 4)) {
		a = ppe_test_does(f, PPE_TEST_TOS, ppe_test_any(r, 64) << 2);
		a->mask = 0xfc;
		a->v6 = v6;
		if (!ppe_test_any(r, 3)) {
			a->mask = 0xff;
			a->val |= ppe_test_any(r, 4);
		}
	}
	if (!ppe_test_any(r, 6))
		ppe_test_does(f, PPE_TEST_PRIO, PPE_TEST_PICK(r, prios));
	if (!ppe_test_any(r, 4))
		ppe_test_does_tag(r, f);
	switch (ppe_test_any(r, 8)) {
	case 0:
	case 1:
		ppe_test_does(f, PPE_TEST_PASS, 0);
		break;
	case 2:
	case 3:
		ppe_test_does(f, PPE_TEST_DROP, 0);
		break;
	case 4:
	case 5:
		ppe_test_does(f, PPE_TEST_TO, PPE_TEST_PICK(r, to));
		break;
	case 6:
		ppe_test_does(f, PPE_TEST_RING, ppe_test_any(r, PPE_RX_RINGS));
		break;
	default:
		if (!f->acts)
			ppe_test_does(f, PPE_TEST_PASS, 0);
	}
}

/* A rule that is about one of the frames, and maybe about others */
static struct ppe_test_tcf ppe_test_rule_make(struct ppe_test_rules *r)
{
	struct ppe_test_tcf f = {
		.flower = ppe_test_any(r, 10) > 0,
		.like = ppe_test_any(r, r->n->num),
	};
	const struct ppe_test_look *h = &r->head[f.like];

	f.proto = !ppe_test_any(r, 10) ? ETH_P_ALL : h->tags ? h->tpid[0] :
		  h->session ? ETH_P_PPP_SES : h->proto;
	if (f.flower)
		ppe_test_keys(r, &f, h);
	ppe_test_acts(r, &f);

	return f;
}

static void ppe_test_rule_show(struct ppe_test_rules *r, unsigned int i)
{
	const struct ppe_test_tcf *f = &r->f[i];
	struct kunit *test = r->n->test;
	unsigned int k;

	kunit_info(test, "rule %u: %s pref %u protocol %04x, like %s, %llu by tc and %llu\n", i,
		   f->flower ? "flower" : "matchall", f->pref, f->proto, r->n->sent[f->like].what,
		   r->count[0][i].packets, r->count[1][i].packets);
	for (k = 0; k < f->keys; k++)
		kunit_info(test, "  key %u %*phN\n", f->key[k].type, f->key[k].len, f->key[k].val);
	for (k = 0; k < f->acts; k++)
		kunit_info(test, "  does %u: %u tpid %04x pcp %d mask %02x%s\n", f->act[k].what,
			   f->act[k].val, f->act[k].tpid, f->act[k].pcp, f->act[k].mask,
			   f->act[k].v6 ? " ipv6" : "");
}

/*
 * The same frames meet the rules in the switch, then in the kernel. What the switch does
 * not take is in neither.
 */
static bool ppe_test_rules_agree(struct ppe_test_rules *r, const char *what)
{
	struct ppe_test_net *n = r->n;
	unsigned int i, run, bad = 0;

	for (run = 2; run--;) {
		if (!run)
			for (i = 0; i < r->num; i++)
				KUNIT_EXPECT_EQ_MSG(n->test, ppe_test_tcf(n, PPE_TEST_IN, &r->f[i],
									  TCA_CLS_FLAGS_SKIP_HW,
									  true), 0,
						    "%s: %s", what, n->why);
		ppe_test_flood(n, run);
		ppe_test_settled(n);
		for (i = 0; i < r->num; i++) {
			r->count[run][i] = ppe_test_tcf_get(n, PPE_TEST_IN, &r->f[i]);
			KUNIT_EXPECT_EQ(n->test, r->count[run][i].in_hw, !!run);
			KUNIT_EXPECT_EQ(n->test, ppe_test_tcf(n, PPE_TEST_IN, &r->f[i], 0, false),
					0);
		}
	}
	for (i = 0; i < r->num; i++)
		if (r->count[0][i].packets != r->count[1][i].packets) {
			KUNIT_FAIL(n->test, "%s: rule %u has counted %llu frames, not %llu", what,
				   i, r->count[1][i].packets, r->count[0][i].packets);
			bad++;
		}
	if (!ppe_test_compare(n, what))
		bad++;
	for (i = 0; bad && i < r->num; i++)
		ppe_test_rule_show(r, i);

	return !bad;
}

/* Add a rule to those of the switch. */
static int ppe_test_rule_add(struct ppe_test_rules *r, const struct ppe_test_tcf *f)
{
	int ret;

	KUNIT_ASSERT_LT(r->n->test, r->num, PPE_TEST_RULES);
	r->f[r->num] = *f;
	ret = ppe_test_tcf(r->n, PPE_TEST_IN, f, TCA_CLS_FLAGS_SKIP_SW, true);
	if (ret)
		r->refused++;
	else
		r->num++;

	return ret;
}

static struct ppe_test_rules *ppe_test_rules_start(struct kunit *test, unsigned int kind)
{
	static const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	static const struct ppe_test_attr vid20 = PPE_TEST_U16(IFLA_VLAN_ID, 20);
	struct ppe_test_net *n = ppe_test_net_start(test, 0xe);
	struct ppe_test_rules *r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	struct net_device *in, *br;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, r);
	r->n = n;
	r->head = kunit_kcalloc(test, PPE_TEST_SENT, sizeof(*r->head), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r->head);
	ppe_test_random(&r->rnd, 1 + kind);
	in = ppe_test_net_port(n, PPE_TEST_IN);
	for (i = PPE_TEST_IN; i <= PPE_TEST_ELSE; i++)
		KUNIT_ASSERT_TRUE(test, ppe_test_hw_tc(ppe_test_net_port(n, i), true));
	KUNIT_ASSERT_EQ(test, ppe_test_qdisc(n, in, TC_H_CLSACT, TC_H_MAKE(TC_H_CLSACT, 0),
					     "clsact", 0, NULL, 0, NLM_F_CREATE | NLM_F_EXCL), 0);

	if (kind == 1) {
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_RULE_V10, "vlan", &vid10, 1,
							in), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_RULE_V20, "vlan", &vid20, 1,
							in), 0);
	}
	if (kind < 2) {
		KUNIT_ASSERT_EQ(test, ppe_test_catch(n, in, true), 0);
		return r;
	}
	br = ppe_test_bridge(n, PPE_TEST_RULE_BR, kind == 3, false);
	for (i = PPE_TEST_IN; i <= PPE_TEST_ELSE; i++) {
		ppe_test_join(n, ppe_test_net_port(n, i), br);
		if (kind < 3)
			continue;
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, i), 10, 0), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, i), 20,
						    i == PPE_TEST_ELSE ?
						    BRIDGE_VLAN_INFO_UNTAGGED : 0), 0);
	}
	if (kind == 3) {
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, br, 10, 0), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, br, 20, 0), 0);
	}
	ppe_test_rule_meet(r);

	return r;
}

/* Take the network down, but leave the driver there. */
static void ppe_test_rules_end(struct ppe_test_rules *r)
{
	struct net_device *in = ppe_test_net_port(r->n, PPE_TEST_IN);

	KUNIT_EXPECT_EQ(r->n->test, ppe_test_qdisc_del(r->n, in, TC_H_CLSACT), 0);
	if (!r->n->dev[PPE_TEST_RULE_BR])
		KUNIT_EXPECT_EQ(r->n->test, ppe_test_catch(r->n, in, false), 0);
	ppe_test_net_stop(r->n);
}

static void ppe_test_rules_stop(struct ppe_test_rules *r)
{
	struct ppe_test_hw *hw = r->n->hw;

	ppe_test_rules_end(r);
	ppe_test_hw_remove(hw);
}

static const char * const ppe_test_rule_kinds[] = {
	"a port", "a port with VLAN interfaces", "a bridge", "a bridge that filters",
};

/* The frames alone go the same way. */
static void ppe_test_rule_none(struct kunit *test)
{
	struct ppe_test_rules *r;
	unsigned int kind;

	for (kind = 0; kind < ARRAY_SIZE(ppe_test_rule_kinds); kind++) {
		r = ppe_test_rules_start(test, kind);
		ppe_test_rule_frames(r);
		ppe_test_rules_agree(r, ppe_test_rule_kinds[kind]);
		ppe_test_rules_stop(r);
	}
}

/* What was counted for others before is still there. */
static void ppe_test_rule_counted(struct ppe_test_rules *r)
{
	struct ppe_test_hw *hw = r->n->hw;
	unsigned int i;

	for (i = 0; i < hw->ppe->tbl[PPE_TBL_ACL_CNT].count; i++) {
		u32 *cnt = ppe_model_entry(hw->m, PPE_TBL_ACL_CNT, i);

		cnt[0] = prandom_u32_state(&r->rnd);
		cnt[1] = prandom_u32_state(&r->rnd);
	}
	memset(ppe_model_entry(hw->m, PPE_TBL_ACL_METER_CNT, 0), 0xa5,
	       hw->ppe->tbl[PPE_TBL_ACL_METER_CNT].count * hw->m->words[PPE_TBL_ACL_METER_CNT] *
	       sizeof(u32));
}

/* Rules by chance */
static void ppe_test_rule_random(struct kunit *test)
{
	unsigned int kind, round, i, bad = 0;
	struct ppe_test_rules *r;
	struct ppe_test_tcf *f = kunit_kmalloc(test, sizeof(*f), GFP_KERNEL);
	bool known;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, f);
	for (kind = 0; kind < ARRAY_SIZE(ppe_test_rule_kinds); kind++) {
		r = ppe_test_rules_start(test, kind);
		for (round = 0; round < 60 && bad < 3; round++) {
			if (round % 10 == 0)
				ppe_test_rule_frames(r);
			r->num = 0;
			ppe_test_rule_counted(r);
			for (i = 0; i < PPE_TEST_RULES; i++) {
				*f = ppe_test_rule_make(r);
				f->pref = 1 + i * 37 % PPE_TEST_RULES;
				ret = ppe_test_rule_add(r, f);
				if (!ret) {
					r->done++;
					continue;
				}
				known = ret == -EOPNOTSUPP || ret == -EBUSY || ret == -E2BIG;
				KUNIT_EXPECT_TRUE_MSG(test, known, "%d: %s", ret, r->n->why);
				KUNIT_EXPECT_NE_MSG(test, r->n->why[0], '\0', "refused with %d",
						    ret);
			}
			bad += !ppe_test_rules_agree(r, ppe_test_name(test, "%s, round %u",
								      ppe_test_rule_kinds[kind],
								      round));
		}
		kunit_info(test, "%s: %u rules, %u refused\n", ppe_test_rule_kinds[kind], r->done,
			   r->refused);
		if (!bad)
			KUNIT_EXPECT_GT(test, r->done, r->refused);
		ppe_test_rules_stop(r);
	}
}

/* What the rules of a port have in the switch. A free rule has nothing left there. */
static const enum ppe_tbl_id ppe_test_rule_tables[] = {
	PPE_TBL_ACL_RULE, PPE_TBL_ACL_MASK, PPE_TBL_ACL_ACTION, PPE_TBL_ACL_METER,
	PPE_TBL_XLT_RULE, PPE_TBL_XLT_ACTION, PPE_TBL_PORT_EG_VLAN, PPE_TBL_PORT_MIRROR,
};

/**
 * struct ppe_test_state - what there was at a time
 * @tbl: contents of ppe_test_rule_tables[]
 * @used: how much of each resource was in use
 */
struct ppe_test_state {
	u32 *tbl[ARRAY_SIZE(ppe_test_rule_tables)];
	unsigned int used[PPE_RES_COUNT];
};

static void *ppe_test_dup(struct kunit *test, const void *from, size_t len)
{
	void *to = kunit_kmalloc(test, len, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, to);
	memcpy(to, from, len);

	return to;
}

static struct ppe_test_state *ppe_test_state_of(struct ppe_test_net *n)
{
	struct ppe_test_state *s = kunit_kzalloc(n->test, sizeof(*s), GFP_KERNEL);
	enum ppe_tbl_id id;
	unsigned int i;
	size_t size;

	KUNIT_ASSERT_NOT_NULL(n->test, s);
	for (i = 0; i < ARRAY_SIZE(s->tbl); i++) {
		id = ppe_test_rule_tables[i];
		size = n->hw->ppe->tbl[id].count * n->hw->m->words[id] * sizeof(u32);
		s->tbl[i] = ppe_test_dup(n->test, ppe_model_entry(n->hw->m, id, 0), size);
	}
	for (i = 0; i < PPE_RES_COUNT; i++)
		s->used[i] = ppe_res_used(n->hw->ppe, i);

	return s;
}

static bool ppe_test_state_is(struct ppe_test_net *n, const struct ppe_test_state *s,
			      const char *what)
{
	unsigned int i, j, words, bad = 0;
	enum ppe_tbl_id id;

	for (i = 0; i < ARRAY_SIZE(s->tbl); i++) {
		id = ppe_test_rule_tables[i];
		words = n->hw->m->words[id];
		for (j = 0; j < n->hw->ppe->tbl[id].count; j++) {
			const u32 *is = ppe_model_entry(n->hw->m, id, j);
			const u32 *was = s->tbl[i] + j * words;

			if (!memcmp(is, was, words * sizeof(u32)) || bad++ > 4)
				continue;
			KUNIT_FAIL(n->test, "%s: %s[%u] is %*ph, not %*ph", what,
				   n->hw->tbl[id], j, (int)(words * sizeof(u32)), is,
				   (int)(words * sizeof(u32)), was);
		}
	}
	for (i = 0; i < PPE_RES_COUNT; i++)
		if (s->used[i] != ppe_res_used(n->hw->ppe, i)) {
			KUNIT_FAIL(n->test, "%s: %u of resource %u in use, not %u", what,
				   ppe_res_used(n->hw->ppe, i), i, s->used[i]);
			bad++;
		}

	return !bad;
}

#define PPE_TEST_RETAG(_vid)	\
	.act = { { .what = PPE_TEST_TAG, .val = _vid, .tpid = ETH_P_8021Q, .pcp = -1 } }

/* Keys as they are in a request. The kernel is as the switch is, with the low byte first. */
#define PPE_TEST_K8(_type, _val)	{ .type = TCA_FLOWER_KEY_##_type, .len = 1, \
					  .val = { _val } }
#define PPE_TEST_K16(_type, _val)	{ .type = TCA_FLOWER_KEY_##_type, .len = 2, \
					  .val = { (_val) >> 8, (_val) & 0xff } }
#define PPE_TEST_KVID(_type, _val)	{ .type = TCA_FLOWER_KEY_##_type, .len = 2, \
					  .val = { (_val) & 0xff, (_val) >> 8 } }
#define PPE_TEST_K32(_type, _val)	{ .type = TCA_FLOWER_KEY_##_type, .len = 4, \
					  .val = { (_val) >> 24, (_val) >> 16 & 0xff, \
						   (_val) >> 8 & 0xff, (_val) & 0xff } }
#define PPE_TEST_KMAC(_type)		{ .type = TCA_FLOWER_KEY_##_type, .len = ETH_ALEN, \
					  .val = { 0x02, 0, 0, 0, 0, 0x17 } }
#define PPE_TEST_KIP6(_type)		{ .type = TCA_FLOWER_KEY_##_type, .len = 16, \
					  .val = { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, \
						   0, 0, 0, 0x17 } }

/**
 * struct ppe_test_no - a rule that the switch has no way to do
 * @what: what is wrong with it
 * @why: what the user reads
 * @f: the rule. Its keys are counted by their length.
 * @ret: the error, or 0 for -EOPNOTSUPP
 */
struct ppe_test_no {
	const char *what;
	const char *why;
	struct ppe_test_tcf f;
	int ret;
};

#define PPE_TEST_DROPS	.acts = 1, .act = { { .what = PPE_TEST_DROP } }

static const struct ppe_test_no ppe_test_rule_no[] = {
	{ "a protocol of the kernel alone", "is not",
	  { .flower = true, .proto = ETH_P_802_2, PPE_TEST_DROPS } },
	{ "the same for all frames of it", "is not", { .proto = ETH_P_802_3, PPE_TEST_DROPS } },
	{ "LCP in a session", "only IP in a session",
	  { .flower = true, .proto = ETH_P_PPP_SES, PPE_TEST_DROPS,
	    .key = { PPE_TEST_K16(PPP_PROTO, PPP_LCP) } } },
	{ "a TTL of 64", "a TTL of 0, 1 and 255",
	  { .flower = true, .proto = ETH_P_IP, PPE_TEST_DROPS,
	    .key = { PPE_TEST_K8(IP_TTL, 64) } } },
	{ "a TTL of less than 2", "a TTL of 0, 1 and 255",
	  { .flower = true, .proto = ETH_P_IPV6, PPE_TEST_DROPS,
	    .key = { PPE_TEST_K8(IP_TTL, 1), PPE_TEST_K8(IP_TTL_MASK, 0xfe) } } },
	{ "TCP with ECE", "the TCP flags up to URG",
	  { .flower = true, .proto = ETH_P_IP, PPE_TEST_DROPS,
	    .key = { PPE_TEST_K8(IP_PROTO, IPPROTO_TCP), PPE_TEST_K16(TCP_FLAGS, 0x40),
		     PPE_TEST_K16(TCP_FLAGS_MASK, 0x40) } } },
	{ "requests of ARP", "of ARP the switch knows",
	  { .flower = true, .proto = ETH_P_ARP, PPE_TEST_DROPS,
	    .key = { PPE_TEST_K8(ARP_OP, 1) } } },
	{ "ARP from a station", "of ARP the switch knows",
	  { .flower = true, .proto = ETH_P_ARP, PPE_TEST_DROPS,
	    .key = { PPE_TEST_KMAC(ARP_SHA) } } },
	{ "ARP to a station", "of ARP the switch knows",
	  { .flower = true, .proto = ETH_P_ARP, PPE_TEST_DROPS,
	    .key = { PPE_TEST_KMAC(ARP_THA) } } },
	{ "a port of SCTP", "ports of TCP and UDP",
	  { .flower = true, .proto = ETH_P_IP, PPE_TEST_DROPS,
	    .key = { PPE_TEST_K8(IP_PROTO, IPPROTO_SCTP), PPE_TEST_K16(SCTP_DST, 80) } } },
	{ "a tunnel", "no field for one of the keys",
	  { .flower = true, .proto = ETH_P_IP, PPE_TEST_DROPS,
	    .key = { PPE_TEST_K32(ENC_KEY_ID, 5) } } },
	{ "more than fits in 8 entries", "compares more than the switch can", .ret = -E2BIG,
	  .f = { .flower = true, .proto = ETH_P_IPV6, PPE_TEST_DROPS,
	    .key = { PPE_TEST_KMAC(ETH_DST), PPE_TEST_KMAC(ETH_SRC), PPE_TEST_KIP6(IPV6_SRC),
		     PPE_TEST_KIP6(IPV6_DST), PPE_TEST_K8(IP_TOS, 0x20) } } },
	{ "a range for a ninth entry", "compares more than the switch can", .ret = -E2BIG,
	  .f = { .flower = true, .proto = ETH_P_IPV6, PPE_TEST_DROPS,
	    .key = { PPE_TEST_KMAC(ETH_DST), PPE_TEST_KMAC(ETH_SRC), PPE_TEST_K8(IP_TOS, 0x20),
		     PPE_TEST_K8(IP_PROTO, IPPROTO_TCP), PPE_TEST_KIP6(IPV6_SRC),
		     PPE_TEST_KIP6(IPV6_DST), PPE_TEST_K16(PORT_DST_MIN, 80),
		     PPE_TEST_K16(PORT_DST_MAX, 90) } } },
	{ "5 ranges in 8 entries", "compares more than the switch can", .ret = -E2BIG,
	  .f = { .flower = true, .proto = ETH_P_IPV6, .acts = 1,
	    .act = { { .what = PPE_TEST_TOS, .val = 0x20, .mask = 0xfc, .v6 = true } },
	    .key = { PPE_TEST_KMAC(ETH_DST), PPE_TEST_K8(IP_PROTO, IPPROTO_TCP),
		     PPE_TEST_KIP6(IPV6_SRC), PPE_TEST_KIP6(IPV6_DST),
		     PPE_TEST_K16(PORT_DST_MIN, 80), PPE_TEST_K16(PORT_DST_MAX, 90) } } },
	{ "two destinations", "a frame has one destination",
	  { .proto = ETH_P_ALL, .acts = 2,
	    .act = { { .what = PPE_TEST_RING, .val = 1 }, { .what = PPE_TEST_DROP } } } },
	{ "a ring that is not there", "no such receive queue",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_RING, .val = PPE_RX_RINGS } } } },
	{ "no tag to take off", "adds a tag to a frame without",
	  { .flower = true, .proto = ETH_P_IP, .acts = 1, .act = { { .what = PPE_TEST_POP } } } },
	{ "a tag to frames with and without", "adds a tag to a frame without",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_PUSH, .val = 10, .tpid = ETH_P_8021Q, .pcp = -1 } } } },
	{ "a C-tag in front of another", "adds a tag to a frame without",
	  { .proto = ETH_P_8021Q, .acts = 1,
	    .act = { { .what = PPE_TEST_PUSH, .val = 10, .tpid = ETH_P_8021Q, .pcp = -1 } } } },
	{ "an S-tag in front of another", "adds a tag to a frame without",
	  { .proto = ETH_P_8021AD, .acts = 1,
	    .act = { { .what = PPE_TEST_PUSH, .val = 10, .tpid = ETH_P_8021AD, .pcp = -1 } } } },
	{ "a tag of the other kind", "adds a tag to a frame without",
	  { .proto = ETH_P_8021Q, .acts = 1,
	    .act = { { .what = PPE_TEST_TAG, .val = 10, .tpid = ETH_P_8021AD, .pcp = -1 } } } },
	{ "two tags to take off", "the switch changes one tag",
	  { .proto = ETH_P_8021AD, .acts = 2,
	    .act = { { .what = PPE_TEST_POP }, { .what = PPE_TEST_POP } } } },
	{ "another VLAN for some addresses", "can only compare their tags and protocol",
	  { .flower = true, .proto = ETH_P_8021Q, .acts = 1,
	    PPE_TEST_RETAG(20),
	    .key = { PPE_TEST_KVID(VLAN_ID, 10), PPE_TEST_KMAC(ETH_SRC) } } },
	{ "no VLAN for some addresses", "can only compare their tags and protocol",
	  { .flower = true, .proto = ETH_P_8021Q, .acts = 1,
	    PPE_TEST_RETAG(0),
	    .key = { PPE_TEST_KVID(VLAN_ID, 10), PPE_TEST_KMAC(ETH_SRC) } } },
	{ "an S-tag in front of another", "can only compare their tags and protocol",
	  { .flower = true, .proto = ETH_P_8021AD, .acts = 1,
	    .act = { { .what = PPE_TEST_TAG, .val = 20, .tpid = ETH_P_8021AD, .pcp = -1 } },
	    .key = { PPE_TEST_KVID(VLAN_ID, 10), PPE_TEST_K16(VLAN_ETH_TYPE, ETH_P_8021AD),
		     PPE_TEST_KVID(CVLAN_ID, 5) } } },
	{ "an S-tag to take off, and what is behind", "can only compare their tags and protocol",
	  { .proto = ETH_P_8021AD, .acts = 1, .act = { { .what = PPE_TEST_POP } } } },
	{ "a class", "a class of a qdisc is no priority",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_PRIO, .val = 0x10001 } } } },
	{ "the priority after the last", "a class of a qdisc is no priority",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_PRIO, .val = TC_PRIO_MAX + 1 } } } },
	{ "a TOS of IPv6 for IPv4", "writes the DSCP of the IP version",
	  { .flower = true, .proto = ETH_P_IP, .acts = 1,
	    .act = { { .what = PPE_TEST_TOS, .val = 0x20, .mask = 0xfc, .v6 = true } } } },
	{ "a TOS of IPv4 for IPv6", "writes the DSCP of the IP version",
	  { .flower = true, .proto = ETH_P_IPV6, .acts = 1,
	    .act = { { .what = PPE_TEST_TOS, .val = 0x20, .mask = 0xfc } } } },
	{ "a TOS for all", "writes the DSCP of the IP version",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_TOS, .val = 0x20, .mask = 0xfc } } } },
	{ "part of a DSCP", "writes the DSCP of the IP version",
	  { .flower = true, .proto = ETH_P_IP, .acts = 1,
	    .act = { { .what = PPE_TEST_TOS, .val = 0x20, .mask = 0xe0 } } } },
	{ "the ECN bits alone", "writes the DSCP of the IP version",
	  { .flower = true, .proto = ETH_P_IP, .acts = 1,
	    .act = { { .what = PPE_TEST_TOS, .val = 3, .mask = 3 } } } },
	{ "another word of the header", "writes the DSCP of the IP version",
	  { .flower = true, .proto = ETH_P_IP, .acts = 1,
	    .act = { { .what = PPE_TEST_TOS, .val = 0x20, .mask = 0xfc, .off = 2 } } } },
	{ "a tag less for the host", "as it came",
	  { .proto = ETH_P_8021Q, .acts = 2,
	    .act = { { .what = PPE_TEST_POP }, { .what = PPE_TEST_TRAP } } } },
	{ "a TOS for the host", "as it came",
	  { .flower = true, .proto = ETH_P_IP, .acts = 2,
	    .act = { { .what = PPE_TEST_TOS, .val = 0x20, .mask = 0xfc },
		     { .what = PPE_TEST_TRAP } } } },
	{ "a TOS for a ring", "as it came",
	  { .flower = true, .proto = ETH_P_IPV6, .acts = 2,
	    .act = { { .what = PPE_TEST_TOS, .val = 0x20, .mask = 0xfc, .v6 = true },
		     { .what = PPE_TEST_RING, .val = 1 } } } },
	{ "a meter that drops nothing", "one rate and drops what is above",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_LIMIT, .rate = 1000000, .burst = 10000,
		       .how = PPE_TEST_MORE_GOES } } } },
	{ "a meter with a peak", "one rate and drops what is above",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_LIMIT, .rate = 1000000, .burst = 10000,
		       .how = PPE_TEST_PEAK } } } },
	{ "a meter with an overhead", "one rate and drops what is above",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_LIMIT, .rate = 1000000, .burst = 10000,
		       .how = PPE_TEST_OVERHEAD } } } },
	{ "a meter that drops long frames", "one rate and drops what is above",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_LIMIT, .rate = 1000000, .burst = 10000,
		       .val = ETH_DATA_LEN + VLAN_ETH_HLEN - 1 } } } },
	{ "a meter that ends the actions before the last", "one rate and drops what is above",
	  { .proto = ETH_P_ALL, .acts = 2,
	    .act = { { .what = PPE_TEST_LIMIT, .rate = 1000000, .burst = 10000,
		       .how = PPE_TEST_LESS_ENDS }, { .what = PPE_TEST_PASS } } } },
	{ "two meters", "a rule has one meter",
	  { .proto = ETH_P_ALL, .acts = 2,
	    .act = { { .what = PPE_TEST_LIMIT, .rate = 1000000, .burst = 10000 },
		     { .what = PPE_TEST_LIMIT, .rate = 1000000, .burst = 10000 } } } },
	{ "a byte per second", "no such rate or burst",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_LIMIT, .rate = 1, .burst = 10000 } } } },
	{ "a copy for another device", "copies to another of its ports",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_COPY, .val = PPE_TEST_SLOT(PPE_TEST_FOREIGN) } } } },
	{ "two copies", "all copies go to one port", .ret = -EBUSY,
	  .f = { .proto = ETH_P_ALL, .acts = 2,
	    .act = { { .what = PPE_TEST_COPY, .val = PPE_TEST_OUT },
		     { .what = PPE_TEST_COPY, .val = PPE_TEST_ELSE } } } },
	{ "to another device", "sends to its own ports",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_TO, .val = PPE_TEST_SLOT(PPE_TEST_FOREIGN) } } } },
	{ "a mark", "no such action",
	  { .proto = ETH_P_ALL, .acts = 1, .act = { { .what = PPE_TEST_MARK, .val = 1 } } } },
	{ "old counters", "Driver supports only default HW stats type",
	  { .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_DROP, .late = true } } } },
	{ "old counters for some frames", "Driver supports only default HW stats type",
	  { .flower = true, .proto = ETH_P_IP, .acts = 1,
	    .act = { { .what = PPE_TEST_DROP, .late = true } } } },
	{ "all of a protocol that leaves", "is to copy them",
	  { .out = true, .proto = ETH_P_IP, .acts = 1,
	    .act = { { .what = PPE_TEST_COPY, .val = PPE_TEST_OUT } } } },
	{ "what leaves not to leave", "is to copy them",
	  { .out = true, .proto = ETH_P_ALL, PPE_TEST_DROPS } },
	{ "what leaves to be copied twice", "is to copy them",
	  { .out = true, .proto = ETH_P_ALL, .acts = 2,
	    .act = { { .what = PPE_TEST_COPY, .val = PPE_TEST_OUT },
		     { .what = PPE_TEST_COPY, .val = PPE_TEST_ELSE } } } },
	{ "copies of what leaves to leave there too", "copies to another of its ports",
	  { .out = true, .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_COPY, .val = PPE_TEST_IN } } } },
	{ "copies of what leaves for another device", "copies to another of its ports",
	  { .out = true, .proto = ETH_P_ALL, .acts = 1,
	    .act = { { .what = PPE_TEST_COPY, .val = PPE_TEST_SLOT(PPE_TEST_FOREIGN) } } } },
	{ "some of what leaves", "does not tell apart what leaves",
	  { .flower = true, .out = true, .proto = ETH_P_IP, PPE_TEST_DROPS } },
};

/* A rule of a table, with its keys counted */
static struct ppe_test_tcf *ppe_test_rule_of(struct kunit *test, const struct ppe_test_tcf *f)
{
	struct ppe_test_tcf *g = ppe_test_dup(test, f, sizeof(*f));

	while (g->keys < ARRAY_SIZE(g->key) && g->key[g->keys].len)
		g->keys++;
	if (!g->pref)
		g->pref = 1;

	return g;
}

/* What cannot be done is refused with a reason, and nothing is left of it. */
static void ppe_test_rule_refused(struct kunit *test)
{
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_state *s = ppe_test_state_of(r->n);
	struct ppe_test_net *n = r->n;
	struct ppe_test_tcf *f;
	unsigned int i, k;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN, "dummy", NULL, 0, NULL), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_updown(n, n->dev[PPE_TEST_FOREIGN], true), 0);
	for (i = 0; i < ARRAY_SIZE(ppe_test_rule_no); i++) {
		const struct ppe_test_no *no = &ppe_test_rule_no[i];

		f = ppe_test_rule_of(test, &no->f);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, f, TCA_CLS_FLAGS_SKIP_SW,
						       true), no->ret ?: -EOPNOTSUPP, "%s: %s",
				    no->what, n->why);
		KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(n->why, no->why), "%s: %s", no->what,
					  n->why);
		ppe_test_state_is(n, s, no->what);
		if (f->flower && f->out)
			continue;
		/* A ring is nothing that the kernel could choose, and it says so. */
		for (k = 0; k < f->acts && f->act[k].what != PPE_TEST_RING; k++)
			;
		if (k < f->acts)
			continue;
		/* The kernel does it then. */
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, f, 0, true), 0, "%s: %s",
				    no->what, n->why);
		KUNIT_EXPECT_FALSE_MSG(test, ppe_test_tcf_get(n, PPE_TEST_IN, f).in_hw, "%s",
				       no->what);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, f, 0, false), 0, "%s",
				    no->what);
		ppe_test_state_is(n, s, no->what);
	}
	ppe_test_rules_stop(r);
}

/* Keys that neither tc nor ethtool can write, or that they write in another way */
struct ppe_test_raw_keys {
	struct flow_dissector_key_basic basic;
	struct flow_dissector_key_control control;
	struct flow_dissector_key_vlan vlan;
	struct flow_dissector_key_vlan cvlan;
	struct flow_dissector_key_ports ports;
};

/**
 * struct ppe_test_raw - a rule as the driver gets it from the kernel
 * @what: what is wrong with it
 * @why: what the user reads
 * @keys: a bit for each key it has
 * @proto: protocol of tc, 0 for all
 * @key: what it compares
 * @mask: which bits of that
 * @act: what it does
 */
struct ppe_test_raw {
	const char *what;
	const char *why;
	u64 keys;
	u16 proto;
	struct ppe_test_raw_keys key;
	struct ppe_test_raw_keys mask;
	struct flow_action_entry act;
};

#define PPE_TEST_HAS(_key)	BIT_ULL(FLOW_DISSECTOR_KEY_##_key)
#define PPE_TEST_WORD(_val)	((__force u32)cpu_to_be32(_val))

/* A meter that is fine, but for what is said about it */
#define PPE_TEST_METER(...)	{						\
	.id = FLOW_ACTION_POLICE,						\
	.police = {								\
		.exceed.act_id = FLOW_ACTION_DROP,				\
		.notexceed.act_id = FLOW_ACTION_ACCEPT,				\
		.mtu = U32_MAX,							\
		__VA_ARGS__							\
	},									\
}

/* A rule for IPv4 that does this to the first word of the header */
#define PPE_TEST_MANGLE(_stay, _val)						\
	.keys = PPE_TEST_HAS(BASIC), .proto = ETH_P_IP,				\
	.key.basic.n_proto = cpu_to_be16(ETH_P_IP),				\
	.mask.basic.n_proto = cpu_to_be16(0xffff),				\
	.act = {								\
		.id = FLOW_ACTION_MANGLE,					\
		.mangle = {							\
			.htype = FLOW_ACT_MANGLE_HDR_TYPE_IP4,			\
			.mask = PPE_TEST_WORD(_stay),				\
			.val = PPE_TEST_WORD(_val),				\
		},								\
	}

/* A rule that moves frames with such a tag to VLAN 20 */
#define PPE_TEST_MOVE(_proto, _name, _val, _mask)				\
	.keys = PPE_TEST_HAS(BASIC) | PPE_TEST_HAS(VLAN), .proto = _proto,	\
	.key.vlan = {								\
		.vlan_id = 10, .vlan_tpid = cpu_to_be16(_proto), ._name = _val,	\
	},									\
	.mask.vlan = {								\
		.vlan_id = VLAN_VID_MASK, .vlan_tpid = cpu_to_be16(0xffff),	\
		._name = _mask,							\
	},									\
	.act = {								\
		.id = FLOW_ACTION_VLAN_MANGLE,					\
		.vlan = { .vid = 20, .proto = cpu_to_be16(_proto) },		\
	}

static const struct ppe_test_raw ppe_test_raw_no[] = {
	{ "part of a protocol", "compares a protocol as a whole", PPE_TEST_HAS(BASIC),
	  .key.basic.n_proto = cpu_to_be16(0x0800), .mask.basic.n_proto = cpu_to_be16(0xff00) },
	{ "part of the protocol of IP", "compares a protocol as a whole", PPE_TEST_HAS(BASIC),
	  .proto = ETH_P_IP, .key.basic = { cpu_to_be16(ETH_P_IP), IPPROTO_TCP },
	  .mask.basic = { cpu_to_be16(0xffff), 0x0f } },
	{ "what is in a tunnel", "Unsupported match on control.flags",
	  PPE_TEST_HAS(CONTROL), .key.control.flags = FLOW_DIS_ENCAPSULATION,
	  .mask.control.flags = FLOW_DIS_ENCAPSULATION },
	{ "a port of frames that need not be IP", "for ip or ipv6",
	  PPE_TEST_HAS(BASIC) | PPE_TEST_HAS(PORTS), .key.basic.ip_proto = IPPROTO_TCP,
	  .mask.basic.ip_proto = 0xff, .key.ports.dst = cpu_to_be16(80),
	  .mask.ports.dst = cpu_to_be16(0xffff) },
	{ "another tag than that of a VLAN", "adds a tag to a frame without",
	  PPE_TEST_HAS(VLAN), .proto = ETH_P_QINQ1,
	  .key.vlan.vlan_tpid = cpu_to_be16(ETH_P_QINQ1),
	  .mask.vlan.vlan_tpid = cpu_to_be16(0xffff), .act.id = FLOW_ACTION_VLAN_POP },
	{ "a move for some priorities", "can only compare their tags and protocol",
	  PPE_TEST_MOVE(ETH_P_8021Q, vlan_priority, 4, 4) },
	{ "a move for some priorities of an S-tag", "can only compare their tags and protocol",
	  PPE_TEST_MOVE(ETH_P_8021AD, vlan_priority, 4, 4) },
	{ "a move for the DEI bit", "can only compare their tags and protocol",
	  PPE_TEST_MOVE(ETH_P_8021Q, vlan_dei, 1, 1) },
	{ "the TOS and the length", "writes the DSCP of the IP version",
	  PPE_TEST_MANGLE(0xff000000, 0x00200000) },
	{ "a bit of the TOS that is to stay", "writes the DSCP of the IP version",
	  PPE_TEST_MANGLE(0xff03ffff, 0x00210000) },
	{ "no rate", "one rate and drops what is above", .act = PPE_TEST_METER(.burst = 10000) },
	{ "bytes and packets", "one rate and drops what is above",
	  .act = PPE_TEST_METER(.rate_bytes_ps = 1000000, .burst = 10000, .rate_pkt_ps = 1000,
				.burst_pkt = 100) },
	{ "an average", "one rate and drops what is above",
	  .act = PPE_TEST_METER(.rate_bytes_ps = 1000000, .burst = 10000, .avrate = 1) },
	{ "2^32 packets per second", "one rate and drops what is above",
	  .act = PPE_TEST_METER(.rate_pkt_ps = 1ULL << 32, .burst_pkt = 100) },
	{ "one less", "no such rate or burst",
	  .act = PPE_TEST_METER(.rate_pkt_ps = U32_MAX, .burst_pkt = 100) },
	{ "2^32 packets at once", "one rate and drops what is above",
	  .act = PPE_TEST_METER(.rate_pkt_ps = 1000, .burst_pkt = 1ULL << 32) },
	{ "2^26 packets at once", "no such rate or burst",
	  .act = PPE_TEST_METER(.rate_pkt_ps = 1000, .burst_pkt = 1 << 26) },
	{ "2^64 bits per second", "no such rate or burst",
	  .act = PPE_TEST_METER(.rate_bytes_ps = 1ULL << 61, .burst = 10000) },
	{ "a meter that drops what is below, too", "one rate and drops what is above",
	  .act = {
		.id = FLOW_ACTION_POLICE,
		.police = {
			.exceed.act_id = FLOW_ACTION_DROP, .notexceed.act_id = FLOW_ACTION_DROP,
			.mtu = U32_MAX, .rate_bytes_ps = 1000000, .burst = 10000,
		},
	  } },
	{ "a ring of a virtual function", "", .act = { .id = FLOW_ACTION_QUEUE, .queue.vf = 1 } },
	{ "a context of the hash", "", .act = { .id = FLOW_ACTION_QUEUE, .queue.ctx = 1 } },
};

/* What a rule is made of, for as long as the test runs */
struct ppe_test_raw_rule {
	struct flow_dissector d;
	struct ppe_test_raw_keys key;
	struct ppe_test_raw_keys mask;
	struct flow_rule *rule;
	struct netlink_ext_ack extack;
	struct flow_cls_offload flower;
	struct tc_cls_matchall_offload all;
};

static struct ppe_test_raw_rule *ppe_test_raw(struct kunit *test, const struct ppe_test_raw *raw,
					      unsigned long cookie)
{
	struct ppe_test_raw_rule *q = kunit_kzalloc(test, sizeof(*q), GFP_KERNEL);
	const struct flow_cls_common_offload common = {
		.protocol = htons(raw->proto ?: ETH_P_ALL), .prio = 1, .extack = &q->extack,
	};

	KUNIT_ASSERT_NOT_NULL(test, q);
	q->rule = kunit_kzalloc(test, struct_size(q->rule, action.entries, 1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, q->rule);
	q->key = raw->key;
	q->mask = raw->mask;
	q->d.used_keys = raw->keys;
	q->d.offset[FLOW_DISSECTOR_KEY_BASIC] = offsetof(struct ppe_test_raw_keys, basic);
	q->d.offset[FLOW_DISSECTOR_KEY_CONTROL] = offsetof(struct ppe_test_raw_keys, control);
	q->d.offset[FLOW_DISSECTOR_KEY_VLAN] = offsetof(struct ppe_test_raw_keys, vlan);
	q->d.offset[FLOW_DISSECTOR_KEY_CVLAN] = offsetof(struct ppe_test_raw_keys, cvlan);
	q->d.offset[FLOW_DISSECTOR_KEY_PORTS] = offsetof(struct ppe_test_raw_keys, ports);
	q->rule->match.dissector = &q->d;
	q->rule->match.key = &q->key;
	q->rule->match.mask = &q->mask;
	q->rule->action.num_entries = 1;
	q->rule->action.entries[0] = raw->act;
	q->rule->action.entries[0].hw_stats = FLOW_ACTION_HW_STATS_ANY;
	q->flower = (struct flow_cls_offload) {
		.common = common, .command = FLOW_CLS_REPLACE, .cookie = cookie, .rule = q->rule,
	};
	q->all = (struct tc_cls_matchall_offload) {
		.common = common, .command = TC_CLSMATCHALL_REPLACE, .cookie = cookie,
		.rule = q->rule,
	};

	return q;
}

/* Rules that the kernel's structures can hold, and the users' tools cannot write */
static void ppe_test_rule_raw(struct kunit *test)
{
	static const struct ppe_test_raw drop = { .act.id = FLOW_ACTION_DROP };
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_state *s = ppe_test_state_of(r->n), *one;
	struct ppe_test_net *n = r->n;
	struct ppe_port *port = netdev_priv(ppe_test_net_port(n, PPE_TEST_IN));
	struct ppe_test_raw copy = { .act.id = FLOW_ACTION_MIRRED };
	struct ppe_test_raw_rule *q;
	unsigned int i, k;
	int ret;

	for (i = 0; i < ARRAY_SIZE(ppe_test_raw_no); i++) {
		const struct ppe_test_raw *raw = &ppe_test_raw_no[i];

		q = ppe_test_raw(test, raw, 5);
		rtnl_lock();
		ret = ppe_rule_flower(port, &q->flower);
		rtnl_unlock();
		KUNIT_EXPECT_EQ_MSG(test, ret, -EOPNOTSUPP, "%s", raw->what);
		KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(q->extack._msg ?: "", raw->why), "%s: %s",
					  raw->what, q->extack._msg ?: "-");
		if (!ppe_test_state_is(n, s, raw->what)) {
			q->flower.command = FLOW_CLS_DESTROY;
			rtnl_lock();
			ppe_rule_flower(port, &q->flower);
			rtnl_unlock();
		}
	}

	/* The kernel tells of a rule once more when a block is bound: it is still one. */
	copy.act.dev = ppe_test_net_port(n, PPE_TEST_OUT);
	for (k = 0; k < 3; k++) {
		one = NULL;
		q = ppe_test_raw(test, k == 2 ? &copy : &drop, 6);
		for (i = 0; i < 3; i++) {
			if (i == 2) {
				q->flower.command = FLOW_CLS_DESTROY;
				q->all.command = TC_CLSMATCHALL_DESTROY;
			}
			rtnl_lock();
			ret = !k ? ppe_rule_flower(port, &q->flower) :
				   ppe_rule_matchall(port, &q->all, k == 2);
			rtnl_unlock();
			KUNIT_EXPECT_EQ_MSG(test, ret, 0, "%u, turn %u: %s", k, i,
					    q->extack._msg ?: "-");
			if (!one)
				one = ppe_test_state_of(n);
			ppe_test_state_is(n, i < 2 ? one : s, "the same rule again");
		}
	}
	ppe_test_rules_stop(r);
}

/* Frames with up to two tags of both kinds, and with a third one behind them */
static void ppe_test_rule_tagged_frames(struct ppe_test_rules *r)
{
	static const u16 protos[] = { ETH_P_IP, ETH_P_IPV6, ETH_P_8021Q, ETH_P_8021AD };
	static const u16 tpids[] = { 0, ETH_P_8021Q, ETH_P_8021AD };
	static const u8 vids[][2] = { { 10, 20 }, { 20, 10 }, { 10, 10 } };
	struct ppe_test_net *n = r->n;
	unsigned int i;

	n->num = 0;
	for (i = 0; i < 4 * 3 * 3 * 3; i++) {
		struct ppe_test_look *h = &r->head[n->num];
		const u8 *vid = vids[i / 36];
		u16 tpid[] = { tpids[i / 4 % 3], tpids[i / 12 % 3] };

		if (!tpid[0] && tpid[1])
			continue;
		*h = ppe_test_rule_head(r);
		h->tags = !!tpid[0] + !!tpid[1];
		memcpy(h->tpid, tpid, sizeof(tpid));
		h->tci[0] = vid[0];
		h->tci[1] = vid[1];
		h->session = 0;
		h->proto = protos[i % 4];
		h->ip_proto = IPPROTO_UDP;
		h->ttl = 64;
		h->frag = 0;
		eth_broadcast_addr(h->dst);
		ppe_test_rule_frame(r, n->num++, PPE_TEST_IN);
	}
}

/*
 * A rule of tc can name two tags and what is behind them, which can be a tag again. The
 * switch compares two of both kinds in either order, but it finds a protocol only behind
 * an S-tag and a C-tag. All else is the kernel's.
 */
static void ppe_test_rule_tags(struct kunit *test)
{
	static const u16 kinds[] = { ETH_P_8021Q, ETH_P_8021AD };
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_state *s = ppe_test_state_of(r->n);
	struct ppe_test_tcf *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	struct ppe_test_net *n = r->n;
	const u16 vid[] = { 10, 20 };
	unsigned int i, behind;
	const char *what;

	KUNIT_ASSERT_NOT_NULL(test, f);
	ppe_test_rule_tagged_frames(r);
	for (i = 0; i < 4 * 4; i++) {
		static const u16 last[] = { 0, ETH_P_IP, ETH_P_8021Q, ETH_P_8021AD };
		const bool usual = kinds[i & 1] == ETH_P_8021AD &&
				   kinds[i >> 1 & 1] == ETH_P_8021Q;

		behind = last[i / 4];
		*f = (struct ppe_test_tcf) {
			.flower = true, .proto = kinds[i & 1], .pref = 1, PPE_TEST_DROPS,
		};
		ppe_test_key(f, TCA_FLOWER_KEY_VLAN_ID, &vid[0], 2);
		ppe_test_key16(f, TCA_FLOWER_KEY_VLAN_ETH_TYPE, kinds[i >> 1 & 1]);
		ppe_test_key(f, TCA_FLOWER_KEY_CVLAN_ID, &vid[1], 2);
		if (behind)
			ppe_test_key16(f, TCA_FLOWER_KEY_CVLAN_ETH_TYPE, behind);
		what = ppe_test_name(test, "%#x, %#x, %#x", kinds[i & 1], kinds[i >> 1 & 1],
				     behind);
		r->num = 0;
		if (!behind || (behind == ETH_P_IP && usual)) {
			KUNIT_ASSERT_EQ_MSG(test, ppe_test_rule_add(r, f), 0, "%s: %s", what,
					    n->why);
			ppe_test_rules_agree(r, what);
			/* There is one with each of four protocols. */
			KUNIT_EXPECT_EQ_MSG(test, r->count[1][0].packets, behind ? 1 : 4, "%s",
					    what);
			continue;
		}
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_rule_add(r, f), -EOPNOTSUPP, "%s", what);
		KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(n->why, behind == ETH_P_IP ?
						       "802.1ad and an 802.1Q" :
						       "compares two tags"), "%s: %s", what,
					  n->why);
		ppe_test_state_is(n, s, what);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, f, 0, true), 0, "%s: %s",
				    what, n->why);
		KUNIT_EXPECT_FALSE_MSG(test, ppe_test_tcf_get(n, PPE_TEST_IN, f).in_hw, "%s",
				       what);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, f, 0, false), 0, "%s",
				    what);
	}
	ppe_test_rules_stop(r);
}

/* What such a key says about a tag: its kind, or none of the two, and VLAN 10 or 20 */
static const struct ppe_test_raw_tag {
	bool named;
	u16 tpid;
	u16 mask;
} ppe_test_raw_tags[] = {
	{ },
	{ true, ETH_P_8021Q, 0xffff },
	{ true, ETH_P_8021AD, 0xffff },
	{ true, 0, 0 },
	{ true, ETH_P_8021Q, 0xff00 },
};

static const struct {
	u16 proto;
	u16 mask;
} ppe_test_raw_protos[] = {
	{ 0, 0 }, { ETH_P_IP, 0xffff }, { ETH_P_8021Q, 0xffff }, { ETH_P_8021AD, 0xffff },
	{ ETH_P_8021Q, 0xff00 },
};

/* The keys mean this frame. A tag of no kind that is named is the usual one. */
static bool ppe_test_raw_means(const struct ppe_test_raw_tag *const tag[2], u16 proto,
			       const struct ppe_test_look *h)
{
	unsigned int i, at = 0;
	u16 next[] = { h->tpid[0], h->tpid[1], 0 };

	next[h->tags] = h->proto;
	for (i = 0; i < 2; i++) {
		if (!tag[i]->named)
			continue;
		if (at == h->tags || h->tpid[at] != (tag[i]->tpid ?: ETH_P_8021Q) ||
		    h->tci[at] != (i ? 20 : 10))
			return false;
		at++;
	}

	return !proto || next[at] == proto;
}

/*
 * All ways to fill in the protocol and two tags, as the structures of the kernel can have
 * them. The switch drops what the keys mean, or refuses the rule.
 */
static void ppe_test_rule_raw_tags(struct kunit *test)
{
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_state *s = ppe_test_state_of(r->n);
	struct ppe_test_net *n = r->n;
	struct ppe_port *port = netdev_priv(ppe_test_net_port(n, PPE_TEST_IN));
	unsigned int i, k, taken = 0;

	ppe_test_rule_tagged_frames(r);
	/* Those that the host gets without a rule */
	ppe_test_flood(n, 0);
	ppe_test_settled(n);
	for (i = 0; i < 5 * 5 * 5; i++) {
		const struct ppe_test_raw_tag *tag[] = {
			&ppe_test_raw_tags[i % 5], &ppe_test_raw_tags[i / 5 % 5],
		};
		const u16 proto = ppe_test_raw_protos[i / 25].proto;
		const u16 mask = ppe_test_raw_protos[i / 25].mask;
		unsigned int tags = tag[0]->named + tag[1]->named +
				    (proto == ETH_P_8021Q || proto == ETH_P_8021AD);
		bool part = tag[0]->mask == 0xff00 || tag[1]->mask == 0xff00 || mask == 0xff00;
		bool usual = tag[0]->tpid == ETH_P_8021AD && tag[1]->tpid != ETH_P_8021AD;
		struct ppe_test_raw raw = {
			.keys = (mask ? PPE_TEST_HAS(BASIC) : 0) |
				(tag[0]->named ? PPE_TEST_HAS(VLAN) : 0) |
				(tag[1]->named ? PPE_TEST_HAS(CVLAN) : 0),
			.proto = tag[0]->named ? tag[0]->tpid ?: ETH_P_8021Q : proto,
			.key = {
				.basic.n_proto = htons(proto),
				.vlan = { .vlan_id = 10, .vlan_tpid = htons(tag[0]->tpid) },
				.cvlan = { .vlan_id = 20, .vlan_tpid = htons(tag[1]->tpid) },
			},
			.mask = {
				.basic.n_proto = htons(mask),
				.vlan = {
					.vlan_id = VLAN_VID_MASK,
					.vlan_tpid = htons(tag[0]->mask),
				},
				.cvlan = {
					.vlan_id = VLAN_VID_MASK,
					.vlan_tpid = htons(tag[1]->mask),
				},
			},
			.act.id = FLOW_ACTION_DROP,
		};
		const char *what = ppe_test_name(test, "%#x/%#x, tags %#x/%#x and %#x/%#x%s%s",
						 proto, mask, tag[0]->tpid, tag[0]->mask,
						 tag[1]->tpid, tag[1]->mask,
						 tag[0]->named ? ", first" : "",
						 tag[1]->named ? ", second" : "");
		struct ppe_test_raw_rule *q = ppe_test_raw(test, &raw, 7);
		unsigned int bad = 0;
		int ret;

		/* flower has no key for a second tag without one for the first. */
		if (tag[1]->named && !tag[0]->named)
			continue;
		rtnl_lock();
		ret = ppe_rule_flower(port, &q->flower);
		rtnl_unlock();
		if (ret) {
			KUNIT_EXPECT_EQ_MSG(test, ret, -EOPNOTSUPP, "%s", what);
			/* flower names a tag that it knows the protocol of. */
			KUNIT_EXPECT_TRUE_MSG(test, part || tags > 2 ||
					      eth_type_vlan(htons(proto)) ||
					      (tags == 2 && proto && !usual), "%s: %s", what,
					      q->extack._msg ?: "-");
			ppe_test_state_is(n, s, what);
			continue;
		}
		KUNIT_EXPECT_FALSE_MSG(test, part || tags > 2, "%s: it was taken", what);
		taken++;
		ppe_test_flood(n, 1);
		ppe_test_settled(n);
		for (k = 0; k < n->num; k++) {
			bool gone = !n->seen[1][k].up[PPE_TEST_IN].n;
			bool want = ppe_test_raw_means(tag, proto, &r->head[k]);

			if (n->seen[0][k].up[PPE_TEST_IN].n && gone != want && !bad++)
				KUNIT_FAIL(test, "%s: %s is %s", what, n->sent[k].what,
					   gone ? "gone" : "still there");
		}
		q->flower.command = FLOW_CLS_DESTROY;
		rtnl_lock();
		KUNIT_EXPECT_EQ(test, ppe_rule_flower(port, &q->flower), 0);
		rtnl_unlock();
	}
	KUNIT_EXPECT_GE(test, taken, 4);
	ppe_test_state_is(n, s, "all rules are gone");
	ppe_test_rules_stop(r);
}

/* An S-tag goes, and there is no other behind it. */
static void ppe_test_rule_bared(struct kunit *test)
{
	static const u16 behind[] = { ETH_P_PPP_SES, ETH_P_IP, ETH_P_IPV6, ETH_P_ARP };
	struct ppe_test_tcf *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	struct ppe_test_rules *r;
	unsigned int kind, i;

	KUNIT_ASSERT_NOT_NULL(test, f);
	for (kind = 0; kind < ARRAY_SIZE(ppe_test_rule_kinds); kind++) {
		r = ppe_test_rules_start(test, kind);
		ppe_test_rule_frames(r);
		for (i = 0; i < r->n->num; i++) {
			r->head[i].tags = 1;
			r->head[i].tpid[0] = ETH_P_8021AD;
			ppe_test_rule_frame(r, i, PPE_TEST_IN);
		}
		for (i = 0; i < ARRAY_SIZE(behind); i++) {
			*f = (struct ppe_test_tcf) {
				.flower = true, .proto = ETH_P_8021AD, .pref = 1,
			};
			ppe_test_key16(f, TCA_FLOWER_KEY_VLAN_ETH_TYPE, behind[i]);
			ppe_test_does(f, PPE_TEST_POP, 0);
			r->num = 0;
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_rule_add(r, f), 0, "%#x: %s", behind[i],
					    r->n->why);
			ppe_test_rules_agree(r, ppe_test_name(test, "%s, %#x behind an S-tag",
							      ppe_test_rule_kinds[kind],
							      behind[i]));
		}
		ppe_test_rules_stop(r);
	}
}

/* The protocol of a rule counts, also when it is not among the keys. */
static void ppe_test_rule_bare(struct kunit *test)
{
	static const u16 protos[] = { ETH_P_IP, ETH_P_IPV6, ETH_P_ARP, ETH_P_8021Q };
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_net *n = r->n;
	struct ppe_test_tcf f = {
		.flower = true, .bare = true, .pref = 1, PPE_TEST_DROPS,
	};
	unsigned int i, k, bad = 0;

	/* A frame has one protocol, and this one would have two. */
	f.proto = ETH_P_IP;
	f.keys = 1;
	f.key[0] = (struct ppe_test_key)PPE_TEST_K16(ETH_TYPE, ETH_P_IPV6);
	KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &f, TCA_CLS_FLAGS_SKIP_SW, true),
			-EOPNOTSUPP);
	f.keys = 0;

	ppe_test_rule_frames(r);
	for (k = 0; k < ARRAY_SIZE(protos); k++) {
		f.proto = protos[k];
		ppe_test_rule_counted(r);
		if (ppe_test_tcf(n, PPE_TEST_IN, &f, TCA_CLS_FLAGS_SKIP_SW, true))
			continue;
		ppe_test_flood(n, 1);
		ppe_test_settled(n);
		for (i = 0; i < n->num; i++) {
			const struct ppe_test_look *h = &r->head[i];
			u16 first = h->tags ? h->tpid[0] : h->session ? ETH_P_PPP_SES : h->proto;
			bool gone = !n->seen[1][i].up[PPE_TEST_IN].n, want = first == f.proto;

			if (gone != want && !bad++)
				KUNIT_FAIL(test, "a rule for %#x and a frame of %#x", f.proto,
					   first);
		}
		KUNIT_EXPECT_EQ_MSG(test, bad, 0, "%u frames of %u", bad, n->num);
		bad = 0;
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &f, 0, false), 0);
	}
	ppe_test_rules_stop(r);
}

/* A rule that is fine but for the chain that it is in */
static void ppe_test_rule_chain(struct kunit *test)
{
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_state *s = ppe_test_state_of(r->n);
	struct ppe_test_tcf f = { .proto = ETH_P_ALL, .pref = 1, .chain = 1, PPE_TEST_DROPS };

	KUNIT_EXPECT_EQ(test, ppe_test_tcf(r->n, PPE_TEST_IN, &f, TCA_CLS_FLAGS_SKIP_SW, true),
			-EOPNOTSUPP);
	ppe_test_state_is(r->n, s, "a rule in chain 1");
	ppe_test_rules_stop(r);
}

/* The priorities that the kernel has, and which kind of frame the switch takes each for */
static u8 ppe_test_prio_of(unsigned int prio)
{
	switch (prio) {
	case TC_PRIO_FILLER:
	case TC_PRIO_BULK:
		return PPE_PRIO_BULK;
	case TC_PRIO_INTERACTIVE_BULK:
		return PPE_PRIO_VIDEO;
	case 5:
	case TC_PRIO_INTERACTIVE:
	case TC_PRIO_CONTROL:
		return PPE_PRIO_SPARSE;
	default:
		return PPE_PRIO_BEST_EFFORT;
	}
}

/* The only rule that decides a priority */
static struct ppe_acl_action ppe_test_rule_prio_act(struct ppe_test_net *n)
{
	struct ppe_acl_action a, found = {};
	unsigned int i;

	for (i = 0; i < n->hw->ppe->tbl[PPE_TBL_ACL_ACTION].count; i++) {
		ppe_unpack_acl_action(ppe_model_entry(n->hw->m, PPE_TBL_ACL_ACTION, i), &a);
		if (a.prio_en)
			found = a;
	}

	return found;
}

/*
 * A priority of skbedit counts, wherever it is. Without one a new DSCP decides, as it does
 * for a frame that arrives with it.
 */
static void ppe_test_rule_prios(struct kunit *test)
{
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_net *n = r->n;
	unsigned int i, v6, order;
	struct ppe_acl_action a;
	struct ppe_test_tcf f;
	u8 dscp, prio;

	for (i = 0; i <= TC_PRIO_MAX; i++) {
		f = (struct ppe_test_tcf) { .proto = ETH_P_ALL, .pref = 1 };
		ppe_test_does(&f, PPE_TEST_PRIO, i);
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, &f, TCA_CLS_FLAGS_SKIP_SW,
						       true), 0, "%s", n->why);
		a = ppe_test_rule_prio_act(n);
		KUNIT_EXPECT_EQ(test, a.prio_en + 0, 1);
		KUNIT_EXPECT_EQ_MSG(test, a.prio + 0, ppe_test_prio_of(i), "priority %u", i);
		KUNIT_EXPECT_EQ(test, ppe_rule_classes(n->hw->ppe), BIT(PPE_TEST_IN));
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &f, 0, false), 0);
		KUNIT_EXPECT_EQ(test, ppe_rule_classes(n->hw->ppe), 0);
	}
	for (i = 0; i < 64 * 3 * 2; i++) {
		dscp = i / 6;
		order = i % 3;
		v6 = i / 3 % 2;
		f = (struct ppe_test_tcf) {
			.flower = true, .proto = v6 ? ETH_P_IPV6 : ETH_P_IP, .pref = 1,
		};
		if (order == 1)
			ppe_test_does(&f, PPE_TEST_PRIO, TC_PRIO_BULK);
		*ppe_test_does(&f, PPE_TEST_TOS, dscp << 2) = (struct ppe_test_act) {
			.what = PPE_TEST_TOS, .val = dscp << 2, .mask = 0xfc, .v6 = v6,
		};
		if (order == 2)
			ppe_test_does(&f, PPE_TEST_PRIO, TC_PRIO_BULK);
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, &f, TCA_CLS_FLAGS_SKIP_SW,
						       true), 0, "%s", n->why);
		a = ppe_test_rule_prio_act(n);
		/* The table that a frame with this DSCP meets */
		prio = ppe_model_prio_by(n->hw->m, PPE_MODEL_BY_TOS, 0, dscp << 2);
		KUNIT_EXPECT_EQ_MSG(test, a.prio + 0, order ? PPE_PRIO_BULK : prio,
				    "DSCP %u, order %u", dscp, order);
		KUNIT_EXPECT_EQ(test, a.tos >> 2, dscp);
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &f, 0, false), 0);
	}
	ppe_test_rules_stop(r);
}

/* The order of the rules in the switch, read from the table: @num of them, by their DSCP */
static unsigned int ppe_test_rule_order(struct ppe_test_net *n, u8 *mark)
{
	struct ppe_acl_action a;
	struct ppe_acl_rule e;
	unsigned int i, j, num = 0;
	u16 prio[64];

	for (i = 0; i < n->hw->ppe->tbl[PPE_TBL_ACL_RULE].count; i++) {
		ppe_unpack_acl_rule(ppe_model_entry(n->hw->m, PPE_TBL_ACL_RULE, i), &e);
		ppe_unpack_acl_action(ppe_model_entry(n->hw->m, PPE_TBL_ACL_ACTION, i), &a);
		if (e.src_type != PPE_ACL_FROM_PORTS || e.src != BIT(PPE_TEST_IN) || !a.tos_en)
			continue;
		if (num == ARRAY_SIZE(prio))
			return UINT_MAX;
		for (j = num++; j && prio[j - 1] < e.prio; j--) {
			prio[j] = prio[j - 1];
			mark[j] = mark[j - 1];
		}
		prio[j] = e.prio;
		mark[j] = a.tos;
	}
	for (i = 1; i < num; i++)
		KUNIT_EXPECT_GT_MSG(n->test, prio[i - 1], prio[i], "rules %u and %u", i - 1, i);

	return num;
}

/* Rules come and go at any place, and the switch tries them in the order of tc. */
static void ppe_test_rule_places(struct kunit *test)
{
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	unsigned int step, i, num, got;
	struct ppe_test_net *n = r->n;
	struct ppe_test_tcf f;
	bool have[60] = {};
	u8 mark[64];

	for (step = 0; step < 300; step++) {
		u8 which = ppe_test_any(r, ARRAY_SIZE(have));

		/* A whole TOS, for the rule to be one entry that is known by it */
		f = (struct ppe_test_tcf) { .flower = true, .proto = ETH_P_IP, .pref = 1 + which };
		*ppe_test_does(&f, PPE_TEST_TOS, 0) = (struct ppe_test_act) {
			.what = PPE_TEST_TOS, .val = which, .mask = 0xff,
		};
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, &f, TCA_CLS_FLAGS_SKIP_SW,
						       !have[which]), 0, "%s", n->why);
		have[which] = !have[which];
		got = ppe_test_rule_order(n, mark);
		for (i = 0, num = 0; i < ARRAY_SIZE(have); i++) {
			if (!have[i])
				continue;
			if (num < got)
				KUNIT_EXPECT_EQ_MSG(test, mark[num], i, "step %u, place %u", step,
						    num);
			num++;
		}
		KUNIT_ASSERT_EQ_MSG(test, got, num, "step %u", step);
	}
	for (i = 0; i < ARRAY_SIZE(have); i++) {
		if (!have[i])
			continue;
		f = (struct ppe_test_tcf) { .flower = true, .proto = ETH_P_IP, .pref = 1 + i };
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &f, 0, false), 0);
	}
	ppe_test_rules_stop(r);
}

/*
 * A tag changes before the classifier looks. That is only right if no rule in front would
 * have had the frame.
 */
static void ppe_test_rule_moves(struct kunit *test)
{
	static const struct {
		const char *what;
		struct ppe_test_tcf first;
		struct ppe_test_tcf second;
		bool ok;
	} pair[] = {
		{ "a priority for the same tag",
		  { .proto = ETH_P_8021Q, .acts = 1,
		    .act = { { .what = PPE_TEST_PRIO, .val = 6 } } },
		  { .proto = ETH_P_8021Q, .acts = 1,
		    PPE_TEST_RETAG(20) } },
		{ "a priority for all",
		  { .proto = ETH_P_ALL, .acts = 1,
		    .act = { { .what = PPE_TEST_PRIO, .val = 6 } } },
		  { .flower = true, .proto = ETH_P_8021Q, .acts = 1,
		    .key = { PPE_TEST_KVID(VLAN_ID, 10) },
		    .act = { { .what = PPE_TEST_POP } } } },
		{ "a priority for another protocol",
		  { .proto = ETH_P_IP, .acts = 1,
		    .act = { { .what = PPE_TEST_PRIO, .val = 6 } } },
		  { .flower = true, .proto = ETH_P_8021Q, .acts = 1,
		    .key = { PPE_TEST_KVID(VLAN_ID, 10) },
		    .act = { { .what = PPE_TEST_POP } } }, true },
		{ "a priority for another VLAN",
		  { .flower = true, .proto = ETH_P_8021Q, .acts = 1,
		    .key = { PPE_TEST_KVID(VLAN_ID, 11) },
		    .act = { { .what = PPE_TEST_PRIO, .val = 6 } } },
		  { .flower = true, .proto = ETH_P_8021Q, .acts = 1,
		    .key = { PPE_TEST_KVID(VLAN_ID, 10) },
		    .act = { { .what = PPE_TEST_POP } } }, true },
		{ "a priority for a priority",
		  { .flower = true, .proto = ETH_P_8021Q, .acts = 1,
		    .key = { PPE_TEST_K8(VLAN_PRIO, 3) },
		    .act = { { .what = PPE_TEST_PRIO, .val = 6 } } },
		  { .flower = true, .proto = ETH_P_8021Q, .acts = 1,
		    .key = { PPE_TEST_KVID(VLAN_ID, 10) },
		    .act = { { .what = PPE_TEST_POP } } } },
		{ "a drop for all",
		  { .proto = ETH_P_ALL, PPE_TEST_DROPS },
		  { .proto = ETH_P_8021Q, .acts = 1,
		    PPE_TEST_RETAG(20) },
		  true },
		{ "another move",
		  { .flower = true, .proto = ETH_P_8021Q, .acts = 1,
		    .key = { PPE_TEST_KVID(VLAN_ID, 10) },
		    PPE_TEST_RETAG(30) },
		  { .proto = ETH_P_8021Q, .acts = 1,
		    PPE_TEST_RETAG(20) },
		  true },
	};
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_state *s = ppe_test_state_of(r->n);
	const char *too_late = "has to come before others";
	struct ppe_test_net *n = r->n;
	struct ppe_test_tcf *f[2];
	unsigned int i, turn;

	for (i = 0; i < ARRAY_SIZE(pair); i++) {
		f[0] = ppe_test_rule_of(test, &pair[i].first);
		f[1] = ppe_test_rule_of(test, &pair[i].second);
		f[1]->pref = 2;
		/* Whichever of the two is there before */
		for (turn = 0; turn < 2; turn++) {
			KUNIT_ASSERT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, f[turn],
							       TCA_CLS_FLAGS_SKIP_SW, true), 0,
					    "%s: %s", pair[i].what, n->why);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, f[!turn],
							       TCA_CLS_FLAGS_SKIP_SW, true),
					    pair[i].ok ? 0 : -EOPNOTSUPP, "%s, %u: %s",
					    pair[i].what, turn, n->why);
			if (pair[i].ok)
				KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, f[!turn], 0,
								   false), 0);
			else
				KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(n->why, too_late), "%s: %s",
							  pair[i].what, n->why);
			/* The other way round it is no matter, and at another port. */
			swap(f[0]->pref, f[1]->pref);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, f[turn], 0, false),
					    -ENOENT, "%s", pair[i].what);
			swap(f[0]->pref, f[1]->pref);
			KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, f[turn], 0, false), 0);
			ppe_test_state_is(n, s, pair[i].what);
		}
		swap(f[0]->pref, f[1]->pref);
		for (turn = 0; turn < 2; turn++)
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, f[turn],
							       TCA_CLS_FLAGS_SKIP_SW, true), 0,
					    "%s, the other way round: %s", pair[i].what, n->why);
		for (turn = 0; turn < 2; turn++)
			KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, f[turn], 0, false), 0);
		ppe_test_state_is(n, s, pair[i].what);
	}
	ppe_test_rules_stop(r);
}

/*
 * A rule that compares more than tags changes the priority of a tag if the frame stays in its
 * VLAN. For another VLAN the classifier is too late.
 */
static void ppe_test_rule_same(struct kunit *test)
{
	static const u16 tpids[] = { ETH_P_8021Q, ETH_P_8021AD };
	static const s8 pcps[] = { 5, -1 };
	struct ppe_test_rules *r;
	unsigned int kind, i;

	for (kind = 0; kind < ARRAY_SIZE(ppe_test_rule_kinds); kind++) {
		r = ppe_test_rules_start(test, kind);
		ppe_test_rule_tagged_frames(r);
		for (i = 0; i < 4; i++) {
			struct ppe_test_tcf f = {
				.flower = true, .proto = tpids[i / 2], .pref = 1, .acts = 1,
				.keys = 3,
				.key = { PPE_TEST_KVID(VLAN_ID, 10),
					 PPE_TEST_K16(VLAN_ETH_TYPE, ETH_P_IP),
					 PPE_TEST_K8(IP_PROTO, IPPROTO_UDP) },
				.act = { { .what = PPE_TEST_TAG, .val = 10, .tpid = tpids[i / 2],
					   .pcp = pcps[i % 2] } },
			};

			r->num = 0;
			KUNIT_ASSERT_EQ_MSG(test, ppe_test_rule_add(r, &f), 0, "%s, %u: %s",
					    ppe_test_rule_kinds[kind], i, r->n->why);
			ppe_test_rules_agree(r, ppe_test_name(test, "%s, %u",
							      ppe_test_rule_kinds[kind], i));
			f.act[0].val = 20;
			KUNIT_EXPECT_EQ(test, ppe_test_rule_add(r, &f), -EOPNOTSUPP);
			KUNIT_EXPECT_NOT_NULL(test, strstr(r->n->why,
							   "can only compare their tags"));
		}
		ppe_test_rules_stop(r);
	}
}

static void ppe_test_rule_vlan(struct ppe_test_net *n, unsigned int slot, u16 tpid, u16 vid,
			       unsigned int port)
{
	const struct ppe_test_attr attr[] = {
		PPE_TEST_U16(IFLA_VLAN_ID, vid), PPE_TEST_U16(IFLA_VLAN_PROTOCOL, htons(tpid)),
	};

	KUNIT_ASSERT_EQ(n->test, ppe_test_link_add(n, slot, "vlan", attr, ARRAY_SIZE(attr),
						   ppe_test_net_port(n, port)), 0);
}

static void ppe_test_rule_move(struct ppe_test_rules *r, u16 tpid, u16 vid, const char *what)
{
	struct ppe_test_tcf f = {
		.flower = true, .proto = tpid, .pref = 1, .acts = 1, .keys = 1,
		.key = { PPE_TEST_KVID(VLAN_ID, 10) },
		.act = { { .what = PPE_TEST_TAG, .val = vid, .tpid = tpid, .pcp = -1 } },
	};

	r->num = 0;
	KUNIT_ASSERT_EQ_MSG(r->n->test, ppe_test_rule_add(r, &f), 0, "%s: %s", what, r->n->why);
	ppe_test_rules_agree(r, what);
}

/* Frames that are moved to a VLAN go to whoever has that one. */
static void ppe_test_rule_into(struct kunit *test)
{
	const struct ppe_retag *many = kunit_kcalloc(test, PPE_RETAGS + 1, sizeof(*many),
						     GFP_KERNEL);
	struct ppe_test_rules *r = ppe_test_rules_start(test, 1);
	struct ppe_test_net *n = r->n;
	struct ppe *ppe = n->hw->ppe;
	unsigned int taken = 0, i;
	int vsi[PPE_VSIS];

	KUNIT_ASSERT_NOT_NULL(test, many);
	ppe_test_rule_vlan(n, PPE_TEST_RULE_S20, ETH_P_8021AD, 20, PPE_TEST_IN);
	ppe_test_rule_vlan(n, PPE_TEST_RULE_V40, ETH_P_8021Q, 40, PPE_TEST_OUT);
	while ((vsi[taken] = ppe_res_get(ppe, PPE_RES_VSI, 1, 1, "test")) >= 0)
		taken++;
	KUNIT_EXPECT_GT(test, taken, 0);
	ppe_test_rule_vlan(n, PPE_TEST_RULE_V30, ETH_P_8021Q, 30, PPE_TEST_IN);
	ppe_test_rule_frames(r);
	ppe_test_rule_move(r, ETH_P_8021Q, 20, "an interface of the port");
	ppe_test_rule_move(r, ETH_P_8021AD, 20, "an interface for S-tags");
	ppe_test_rule_move(r, ETH_P_8021Q, 30, "an interface without a domain");
	ppe_test_rule_move(r, ETH_P_8021Q, 40, "a VLAN that another port has");
	ppe_test_rule_move(r, ETH_P_8021AD, 40, "a VLAN that nobody has");
	KUNIT_EXPECT_EQ(test, ppe_l2_retag(ppe, many, PPE_RETAGS + 1, 0), -ENOSPC);
	for (i = 0; i < taken; i++)
		ppe_res_put(ppe, PPE_RES_VSI, vsi[i], 1);
	ppe_test_rules_stop(r);

	r = ppe_test_rules_start(test, 3);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(r->n, ppe_test_net_port(r->n, PPE_TEST_OUT), 40, 0), 0);
	ppe_test_rule_frames(r);
	ppe_test_rule_move(r, ETH_P_8021Q, 40, "a VLAN of the bridge that the port is not in");
	ppe_test_rule_move(r, ETH_P_8021AD, 20, "an S-tag, which the bridge does not look at");
	ppe_test_rules_stop(r);
}

/* Rules until there is no room, and with no memory at any point */
static void ppe_test_rule_room(struct kunit *test)
{
	static const struct {
		const char *what;
		struct ppe_test_tcf f;
		enum ppe_res_id res;
		unsigned int entries;		/* of the classifier, 0 for what @res has */
	} kind[] = {
		{ "one entry", { .proto = ETH_P_ALL, PPE_TEST_DROPS }, PPE_RES_ACL_LIST, 1 },
		{ "three of four entries",
		  { .flower = true, .proto = ETH_P_IPV6, PPE_TEST_DROPS,
		    .key = { PPE_TEST_KIP6(IPV6_SRC) } }, PPE_RES_ACL_LIST, 4 },
		{ "seven of eight entries",
		  { .flower = true, .proto = ETH_P_IPV6, PPE_TEST_DROPS,
		    .key = { PPE_TEST_KIP6(IPV6_SRC), PPE_TEST_KIP6(IPV6_DST) } },
		  PPE_RES_ACL_LIST, 8 },
		{ "a rule for each value of the ECN bits",
		  { .flower = true, .proto = ETH_P_IP, .acts = 1,
		    .act = { { .what = PPE_TEST_TOS, .val = 0x20, .mask = 0xfc } } },
		  PPE_RES_ACL_LIST, 8 },
		{ "a meter",
		  { .proto = ETH_P_ALL, .acts = 1,
		    .act = { { .what = PPE_TEST_LIMIT, .rate = 1000000, .burst = 10000 } } },
		  PPE_RES_METER, 1 },
		{ "another VLAN",
		  { .proto = ETH_P_8021Q, .acts = 1,
		    .act = { { .what = PPE_TEST_POP } } }, PPE_RES_XLT_TC },
	};
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_state *s = ppe_test_state_of(r->n), *full;
	struct ppe_test_net *n = r->n;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_test_fail fail;
	struct ppe_test_tcf *f;
	unsigned int i, k, num, room;
	int ret;

	for (k = 0; k < ARRAY_SIZE(kind); k++) {
		f = ppe_test_rule_of(test, &kind[k].f);
		for (i = 0; i < 20; i++) {
			ppe_test_fail_under(test, &fail, PPE_TEST_SLAB, "ppe_tc_block_cb");
			atomic_set(&fail.left, i);
			ret = ppe_test_tcf(n, PPE_TEST_IN, f, TCA_CLS_FLAGS_SKIP_SW, true);
			if (!ppe_test_fail_stop(&fail))
				break;
			if (!ret)
				KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, f, 0, false),
						0);
			else
				KUNIT_EXPECT_EQ_MSG(test, ret, -ENOMEM, "%s: %s", kind[k].what,
						    n->why);
			ppe_test_state_is(n, s, kind[k].what);
		}
		KUNIT_EXPECT_TRUE_MSG(test, i > 0 && i < 20, "%s: %u calls", kind[k].what, i);
		KUNIT_EXPECT_EQ(test, ret, 0);
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, f, 0, false), 0);

		room = ppe->res[PPE_RES_ACL_LIST].count - s->used[PPE_RES_ACL_LIST];
		room = kind[k].entries ? room * PPE_ACL_PER_LIST / kind[k].entries : UINT_MAX;
		if (kind[k].res != PPE_RES_ACL_LIST)
			room = min(room, ppe->res[kind[k].res].count - s->used[kind[k].res]);
		for (num = 0; num <= room; num++) {
			f->pref = 1 + num;
			full = num == room ? ppe_test_state_of(n) : NULL;
			ret = ppe_test_tcf(n, PPE_TEST_IN, f, TCA_CLS_FLAGS_SKIP_SW, true);
			if (ret)
				break;
		}
		KUNIT_EXPECT_EQ_MSG(test, num, room, "%s: %s", kind[k].what, n->why);
		KUNIT_EXPECT_EQ_MSG(test, ret, -ENOSPC, "%s: %s", kind[k].what, n->why);
		if (num == room)
			ppe_test_state_is(n, full, kind[k].what);
		while (num--) {
			f->pref = 1 + num;
			KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, f, 0, false), 0);
		}
		ppe_test_state_is(n, s, kind[k].what);
	}
	ppe_test_rules_stop(r);
}

/* Send all frames and see how many of them the host gets. */
static unsigned int ppe_test_rule_passed(struct ppe_test_net *n)
{
	unsigned int i, passed = 0;

	ppe_test_flood(n, 1);
	ppe_test_settled(n);
	for (i = 0; i < n->num; i++)
		passed += n->seen[1][i].up[n->sent[i].port].n;

	return passed;
}

/* The kernel has these numbers of a meter, whichever rule it is asked for. */
static void ppe_test_rule_metered(struct ppe_test_net *n, const struct ppe_test_tcf *f,
				  unsigned int packets, unsigned int drops, const char *what)
{
	const struct ppe_test_counted c = ppe_test_tcf_get(n, PPE_TEST_IN, f);

	KUNIT_EXPECT_TRUE_MSG(n->test, c.in_hw, "%s", what);
	KUNIT_EXPECT_EQ_MSG(n->test, c.packets, packets, "%s", what);
	KUNIT_EXPECT_EQ_MSG(n->test, c.drops, drops, "%s", what);
}

/*
 * Rules that name the same meter, or that ports share, have one bucket in the kernel. The
 * switch has one for them, too, that goes with the last rule, and what it drops counts once.
 */
static void ppe_test_rule_shares(struct kunit *test)
{
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct net_device *in = ppe_test_net_port(r->n, PPE_TEST_IN);
	struct net_device *other = ppe_test_net_port(r->n, PPE_TEST_ELSE);
	struct ppe_test_state *s = ppe_test_state_of(r->n);
	const struct ppe_test_tcf none = {
		.flower = true, .proto = ETH_P_8021Q, .pref = 9, PPE_TEST_DROPS, .keys = 1,
		.key = { PPE_TEST_KVID(VLAN_ID, 30) },
	};
	struct ppe_test_tcf *f[2], *all;
	struct ppe_test_net *n = r->n;
	unsigned int i, turn, meters;

	for (i = 0; i < 2; i++) {
		const u16 vid = i ? 20 : 10;

		f[i] = kunit_kzalloc(test, sizeof(*f[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, f[i]);
		f[i]->flower = true;
		f[i]->proto = ETH_P_8021Q;
		f[i]->pref = 1 + i;
		ppe_test_key(f[i], TCA_FLOWER_KEY_VLAN_ID, &vid, 2);
		*ppe_test_does(f[i], PPE_TEST_LIMIT, 0) = (struct ppe_test_act) {
			.what = PPE_TEST_LIMIT, .pps = 1, .packets = 5, .id = 77,
		};
	}
	n->num = 20;
	for (i = 0; i < n->num; i++) {
		r->head[i] = (struct ppe_test_look) {
			.tags = 1, .tpid[0] = ETH_P_8021Q, .tci[0] = i & 1 ? 20 : 10,
			.proto = PPE_TEST_ETYPE,
		};
		eth_broadcast_addr(r->head[i].dst);
		ppe_test_rule_mac(r->head[i].src, 0x10, PPE_TEST_IN);
		ppe_test_rule_frame(r, i, PPE_TEST_IN);
	}
	meters = ppe_res_used(n->hw->ppe, PPE_RES_METER);
	for (turn = 0; turn < 2; turn++) {
		const char *what = turn ? "the first one stays" : "the second one stays";

		/* The kernel keeps a meter for a moment after its last rule. */
		for (i = 0; i < 2; i++)
			f[i]->act[0].id = 77 + turn;
		for (i = 0; i < 2; i++)
			KUNIT_ASSERT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, f[i],
							       TCA_CLS_FLAGS_SKIP_SW, true), 0,
					    "%s", n->why);
		KUNIT_EXPECT_EQ(test, ppe_res_used(n->hw->ppe, PPE_RES_METER), meters + 1);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_rule_passed(n), 5, "%s", what);
		/* The packets of a rule are read with that rule, the drops with the first one. */
		ppe_test_rule_metered(n, f[0], 10, 15, "asked for one");
		ppe_test_rule_metered(n, f[1], 20, 15, "asked for the other");
		ppe_test_rule_metered(n, f[0], 20, 15, "asked for the first again");

		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, f[turn], 0, false), 0);
		KUNIT_EXPECT_EQ(test, ppe_res_used(n->hw->ppe, PPE_RES_METER), meters + 1);
		/* Those of the rule that has gone all pass. */
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_rule_passed(n), 15, "%s", what);
		ppe_test_rule_metered(n, f[!turn], 30, 20, what);
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, f[!turn], 0, false), 0);
		ppe_test_state_is(n, s, what);
	}

	/* Two numbers are two meters, also behind a rule that has none. */
	KUNIT_ASSERT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &none, TCA_CLS_FLAGS_SKIP_SW, true), 0);
	for (i = 0; i < 2; i++)
		f[i]->act[0].id = 80 + i;
	for (i = 0; i < 2; i++)
		KUNIT_ASSERT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, f[i], TCA_CLS_FLAGS_SKIP_SW,
						   true), 0);
	KUNIT_EXPECT_EQ(test, ppe_res_used(n->hw->ppe, PPE_RES_METER), meters + 2);
	KUNIT_EXPECT_EQ(test, ppe_test_rule_passed(n), 10);
	for (i = 0; i < 2; i++) {
		ppe_test_rule_metered(n, f[i], 10, 5, "a meter of its own");
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, f[i], 0, false), 0);
	}
	KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &none, 0, false), 0);
	ppe_test_state_is(n, s, "two meters");

	/* One rule for two ports */
	KUNIT_ASSERT_EQ(test, ppe_test_qdisc_del(n, in, TC_H_CLSACT), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_catch(n, other, true), 0);
	for (i = 0; i < 2; i++)
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_qdisc(n, i ? other : in, TC_H_CLSACT,
							 TC_H_MAKE(TC_H_CLSACT, 0), "clsact", 7,
							 NULL, 0, NLM_F_CREATE | NLM_F_EXCL), 0,
				    "%s", n->why);
	for (i = 0; i < n->num; i++)
		ppe_test_rule_frame(r, i, i & 1 ? PPE_TEST_ELSE : PPE_TEST_IN);
	all = f[0];
	all->block = 7;
	all->act[0].id = 90;
	all->keys = 0;
	KUNIT_ASSERT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, all, TCA_CLS_FLAGS_SKIP_SW, true), 0,
			    "%s", n->why);
	KUNIT_EXPECT_EQ(test, ppe_res_used(n->hw->ppe, PPE_RES_METER), meters + 1);
	KUNIT_EXPECT_EQ(test, ppe_test_rule_passed(n), 5);
	ppe_test_rule_metered(n, all, 20, 15, "a block");
	ppe_test_rule_metered(n, all, 20, 15, "a block that is asked again");
	KUNIT_EXPECT_EQ(test, ppe_test_qdisc_del(n, other, TC_H_CLSACT), 0);
	KUNIT_EXPECT_EQ(test, ppe_res_used(n->hw->ppe, PPE_RES_METER), meters + 1);
	KUNIT_EXPECT_EQ(test, ppe_test_rule_passed(n), 15);
	ppe_test_rule_metered(n, all, 30, 20, "a port has left the block");
	KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, all, 0, false), 0);
	ppe_test_state_is(n, s, "a block");
	KUNIT_EXPECT_EQ(test, ppe_test_catch(n, other, false), 0);
	ppe_test_rules_stop(r);
}

/* A port keeps the feature that its rules need until they are gone. */
static void ppe_test_rule_switch(struct kunit *test)
{
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct net_device *dev = ppe_test_net_port(r->n, PPE_TEST_IN);
	struct net_device *other = ppe_test_net_port(r->n, PPE_TEST_OUT);
	struct ppe_test_state *s = ppe_test_state_of(r->n);
	struct ppe_test_tcf f = { .proto = ETH_P_ALL, .pref = 1, PPE_TEST_DROPS };
	struct ppe_test_net *n = r->n;

	KUNIT_ASSERT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &f, TCA_CLS_FLAGS_SKIP_SW, true), 0);
	KUNIT_EXPECT_FALSE(test, ppe_test_hw_tc(dev, false));
	KUNIT_EXPECT_TRUE(test, dev->features & NETIF_F_HW_TC);
	KUNIT_EXPECT_TRUE(test, ppe_test_hw_tc(other, false));
	KUNIT_EXPECT_TRUE(test, ppe_test_hw_tc(other, true));
	KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &f, 0, false), 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_hw_tc(dev, false));
	KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &f, TCA_CLS_FLAGS_SKIP_SW, true),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &f, 0, true), 0);
	KUNIT_EXPECT_FALSE(test, ppe_test_tcf_get(n, PPE_TEST_IN, &f).in_hw);
	KUNIT_EXPECT_TRUE(test, ppe_test_hw_tc(dev, true));
	/* What was added before stays with the kernel. */
	KUNIT_EXPECT_FALSE(test, ppe_test_tcf_get(n, PPE_TEST_IN, &f).in_hw);
	KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &f, 0, false), 0);
	ppe_test_state_is(n, s, "all rules are gone");
	ppe_test_rules_stop(r);
}

/* Counters of 32 and 40 bits that wrap between two looks */
static void ppe_test_rule_wraps(struct kunit *test)
{
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_tcf f = { .proto = ETH_P_ALL, .pref = 1 };
	struct ppe_test_net *n = r->n;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_test_counted c;
	u64 packets = 0, bytes = 0, drops = 0;
	unsigned int i, at, meter;
	struct ppe_acl_action a;
	u32 *cnt, *red;

	*ppe_test_does(&f, PPE_TEST_LIMIT, 0) = (struct ppe_test_act) {
		.what = PPE_TEST_LIMIT, .rate = 1000000, .burst = 10000,
	};
	KUNIT_ASSERT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, &f, TCA_CLS_FLAGS_SKIP_SW, true), 0,
			    "%s", n->why);
	for (at = 0, meter = 0; at < ppe->tbl[PPE_TBL_ACL_ACTION].count; at++) {
		ppe_unpack_acl_action(ppe_model_entry(n->hw->m, PPE_TBL_ACL_ACTION, at), &a);
		if (a.meter_en) {
			meter = a.meter;
			break;
		}
	}
	KUNIT_ASSERT_LT(test, at, ppe->tbl[PPE_TBL_ACL_ACTION].count);
	cnt = ppe_model_entry(n->hw->m, PPE_TBL_ACL_CNT, at);
	red = ppe_model_entry(n->hw->m, PPE_TBL_ACL_METER_CNT, 3 * meter + 2);

	/* The worker looks more often than a counter can wrap. */
	for (i = 0; i < 24; i++) {
		u32 p = 0xf0000000 - i, d = 0xe0000000 + i;
		u64 b = 0xf000000000 + i * 77, sum = (cnt[1] | (u64)cnt[2] << 32) + b;

		cnt[0] += p;
		cnt[1] = sum;
		cnt[2] = sum >> 32 & 0xff;
		red[0] += d;
		packets += p;
		bytes += b;
		drops += d;
		if (i % 3) {
			ppe_rule_fold(ppe);
			continue;
		}
		c = ppe_test_tcf_get(n, PPE_TEST_IN, &f);
		KUNIT_EXPECT_EQ_MSG(test, c.packets, packets, "step %u", i);
		KUNIT_EXPECT_EQ_MSG(test, c.bytes, bytes, "step %u", i);
		KUNIT_EXPECT_EQ_MSG(test, c.drops, (u32)drops, "step %u", i);
	}
	KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &f, 0, false), 0);
	ppe_test_rules_stop(r);
}

/*
 * A meter lets so much through at once, and its rate from then on. The model has no clock
 * for these: what it takes off is what the frames cost.
 */
static void ppe_test_rule_meters(struct kunit *test)
{
	static const struct {
		u32 rate, burst, pps, packets;
	} limit[] = {
		{ .rate = 1000, .burst = 3000 }, { .rate = 12500, .burst = 1600 },
		{ .rate = 125000, .burst = 15000 }, { .rate = 1250000, .burst = 200000 },
		{ .rate = 12500000, .burst = 65536 }, { .rate = 125000000, .burst = 1000000 },
		{ .rate = 312500000, .burst = 4000000 }, { .rate = 1250000000, .burst = 1250000 },
		{ .pps = 10, .packets = 5 }, { .pps = 1000, .packets = 100 },
		{ .pps = 100000, .packets = 1000 }, { .pps = 14880952, .packets = 20000 },
	};
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_net *n = r->n;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_acl_action a;
	struct ppe_acl_meter m;
	struct ppe_test_tcf f;
	unsigned int i, at;
	u64 bps, bits, is;

	for (i = 0; i < ARRAY_SIZE(limit); i++) {
		f = (struct ppe_test_tcf) { .proto = ETH_P_ALL, .pref = 1 };
		*ppe_test_does(&f, PPE_TEST_LIMIT, 0) = (struct ppe_test_act) {
			.what = PPE_TEST_LIMIT, .rate = limit[i].rate, .burst = limit[i].burst,
			.pps = limit[i].pps, .packets = limit[i].packets,
			.how = i % 2 ? PPE_TEST_LESS_ENDS : 0,
			.val = i % 3 ? 0 : ETH_DATA_LEN + VLAN_ETH_HLEN,
		};
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, &f, TCA_CLS_FLAGS_SKIP_SW,
						       true), 0, "%u: %s", i, n->why);
		for (at = 0; at < ppe->tbl[PPE_TBL_ACL_ACTION].count; at++) {
			ppe_unpack_acl_action(ppe_model_entry(n->hw->m, PPE_TBL_ACL_ACTION, at),
					      &a);
			if (a.meter_en)
				break;
		}
		ppe_unpack_acl_meter(ppe_model_entry(n->hw->m, PPE_TBL_ACL_METER, a.meter), &m);
		KUNIT_EXPECT_EQ(test, m.enable + 0, 1);
		KUNIT_EXPECT_EQ(test, m.packets + 0, !!limit[i].pps);
		/* A packet costs as much as 128 bytes, and a bit 16384 >> 2 * unit tokens. */
		bps = (limit[i].pps ? 128ULL * limit[i].pps : limit[i].rate) * BITS_PER_BYTE;
		bits = (limit[i].pps ? 128ULL * limit[i].packets : limit[i].burst) * BITS_PER_BYTE;
		is = div_u64(ppe_test_rate_of(ppe, 600, m.cir, m.unit), 1000);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(is, bps), "%u: %llu bit/s, not %llu", i,
				      is, bps);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_near(((u64)m.cbs << 19) >> (14 - 2 * m.unit),
							  bits),
				      "%u: a burst of %llu bits, not %llu", i,
				      ((u64)m.cbs << 19) >> (14 - 2 * m.unit), bits);
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &f, 0, false), 0);
		/* It is off when it is no longer used, or it would count for the next one. */
	}
	ppe_test_rules_stop(r);
}

/* Copies of all that leaves by a port, and what tc says of them */
static void ppe_test_rule_leaves(struct kunit *test)
{
	struct ppe_test_rules *r = ppe_test_rules_start(test, 2);
	struct ppe_test_state *s = ppe_test_state_of(r->n);
	static const struct ppe_test_tcf f = {
		.out = true, .proto = ETH_P_ALL, .pref = 1, .acts = 1,
		.act = { { .what = PPE_TEST_COPY, .val = PPE_TEST_ELSE } },
	};
	struct ppe_test_tcf *g = ppe_test_dup(test, &f, sizeof(f));
	struct net_device *out = ppe_test_net_port(r->n, PPE_TEST_OUT);
	struct ppe_test_net *n = r->n;
	struct ppe_test_counted c[2];
	unsigned int run;

	KUNIT_ASSERT_EQ(test, ppe_test_qdisc(n, out, TC_H_CLSACT, TC_H_MAKE(TC_H_CLSACT, 0),
					     "clsact", 0, NULL, 0, NLM_F_CREATE | NLM_F_EXCL), 0);
	ppe_test_rule_frames(r);
	for (run = 2; run--;) {
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_OUT, &f,
						       run ? TCA_CLS_FLAGS_SKIP_SW :
							     TCA_CLS_FLAGS_SKIP_HW, true), 0, "%s",
				    n->why);
		ppe_test_flood(n, run);
		ppe_test_settled(n);
		c[run] = ppe_test_tcf_get(n, PPE_TEST_OUT, &f);
		KUNIT_EXPECT_EQ(test, c[run].in_hw, !!run);
		if (!run)
			break;

		/* One at a time, and one place for all copies */
		*g = f;
		g->pref = 2;
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_OUT, g, TCA_CLS_FLAGS_SKIP_SW,
						   true), -EBUSY);
		KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(n->why, "has a copy already"), "%s",
					  n->why);
		g->act[0].val = PPE_TEST_OUT;
		KUNIT_ASSERT_EQ(test, ppe_test_qdisc(n, ppe_test_net_port(n, PPE_TEST_ELSE),
						     TC_H_CLSACT, TC_H_MAKE(TC_H_CLSACT, 0),
						     "clsact", 0, NULL, 0,
						     NLM_F_CREATE | NLM_F_EXCL), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_ELSE, g, TCA_CLS_FLAGS_SKIP_SW,
						   true), -EBUSY);
		KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(n->why, "all copies go to one port"), "%s",
					  n->why);
		KUNIT_EXPECT_EQ(test, ppe_test_qdisc_del(n, ppe_test_net_port(n, PPE_TEST_ELSE),
							 TC_H_CLSACT), 0);
		/* What arrives has a place of its own. */
		*g = f;
		g->out = false;
		g->act[0].val = PPE_TEST_OUT;
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, g, TCA_CLS_FLAGS_SKIP_SW,
						       true), 0, "%s", n->why);
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, g, 0, false), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_OUT, &f, 0, false), 0);
		ppe_test_state_is(n, s, "no copies any more");
	}
	KUNIT_EXPECT_GT(test, c[1].packets, 0);
	/* IPv6 of the bridge sends a frame now and then, too. */
	KUNIT_EXPECT_GE(test, c[1].packets + 2, c[0].packets);
	KUNIT_EXPECT_LE(test, c[1].packets, c[0].packets + 2);
	/* The MAC counts what it fills short frames up with. */
	KUNIT_EXPECT_GE(test, c[1].bytes + 2 * ETH_DATA_LEN, c[0].bytes);
	KUNIT_EXPECT_LE(test, c[1].bytes, c[0].bytes + ETH_ZLEN * c[0].packets + 2 * ETH_DATA_LEN);
	ppe_test_compare(n, "copies of what leaves");
	KUNIT_EXPECT_EQ(test, ppe_test_qdisc_del(n, out, TC_H_CLSACT), 0);
	ppe_test_rules_stop(r);
}

/* A request of ethtool about the rules of a port, the way the kernel hands it on */
static int ppe_test_nfc_at(struct ppe_test_net *n, unsigned int port, struct ethtool_rxnfc *nfc)
{
	struct net_device *dev = ppe_test_net_port(n, port);
	int ret;

	rtnl_lock();
	ret = dev->ethtool_ops->set_rxnfc(dev, nfc);
	rtnl_unlock();

	return ret;
}

static int ppe_test_nfc(struct ppe_test_net *n, struct ethtool_rxnfc *nfc)
{
	return ppe_test_nfc_at(n, PPE_TEST_IN, nfc);
}

static int ppe_test_nfc_get(struct ppe_test_net *n, struct ethtool_rxnfc *nfc, u32 *locs)
{
	struct net_device *dev = ppe_test_net_port(n, PPE_TEST_IN);
	int ret;

	rtnl_lock();
	ret = dev->ethtool_ops->get_rxnfc(dev, nfc, locs);
	rtnl_unlock();

	return ret;
}

static int ppe_test_nfc_add(struct ppe_test_net *n, const struct ethtool_rx_flow_spec *fs)
{
	struct ethtool_rxnfc nfc = { .cmd = ETHTOOL_SRXCLSRLINS, .fs = *fs };

	return ppe_test_nfc(n, &nfc);
}

static int ppe_test_nfc_del(struct ppe_test_net *n, u32 location)
{
	struct ethtool_rxnfc nfc = { .cmd = ETHTOOL_SRXCLSRLDEL, .fs.location = location };

	return ppe_test_nfc(n, &nfc);
}

/* A rule of ethtool about a frame like @h, and maybe about others */
static struct ethtool_rx_flow_spec ppe_test_fs_make(struct ppe_test_rules *r,
						    const struct ppe_test_look *h)
{
	bool tcp = h->ip_proto == IPPROTO_TCP, v6 = h->proto == ETH_P_IPV6;
	struct ethtool_rx_flow_spec fs = { .flow_type = ETHER_FLOW, .location = 5 };

	if (h->tags && ppe_test_any(r, 2)) {
		fs.flow_type |= FLOW_EXT;
		if (ppe_test_any(r, 4)) {
			fs.h_ext.vlan_tci = htons(h->tci[0]);
			fs.m_ext.vlan_tci = htons(ppe_test_any(r, 2) ? 0xffff : VLAN_VID_MASK);
		}
		if (!fs.m_ext.vlan_tci || ppe_test_any(r, 2)) {
			fs.h_ext.vlan_etype = htons(h->tpid[0]);
			fs.m_ext.vlan_etype = htons(0xffff);
		}
	}
	if ((tcp || h->ip_proto == IPPROTO_UDP) && ppe_test_any(r, 4)) {
		if (ppe_test_any(r, 3) == 0) {
			fs.flow_type |= FLOW_MAC_EXT;
			ether_addr_copy(fs.h_ext.h_dest, h->dst);
			eth_broadcast_addr(fs.m_ext.h_dest);
		}
		if (v6) {
			fs.flow_type += (tcp ? TCP_V6_FLOW : UDP_V6_FLOW) - ETHER_FLOW;
			memcpy(fs.h_u.tcp_ip6_spec.ip6src, &h->from, 16);
			memcpy(fs.h_u.tcp_ip6_spec.ip6dst, &h->to, 16);
			fs.h_u.tcp_ip6_spec.psrc = htons(h->port[0]);
			fs.h_u.tcp_ip6_spec.pdst = htons(h->port[1]);
			fs.h_u.tcp_ip6_spec.tclass = h->tos;
			if (ppe_test_any(r, 2))
				memset(fs.m_u.tcp_ip6_spec.ip6src, 0xff, 8);
			if (ppe_test_any(r, 2))
				memset(fs.m_u.tcp_ip6_spec.ip6dst, 0xff, 16);
			fs.m_u.tcp_ip6_spec.psrc = htons(ppe_test_any(r, 2) ? 0xffff : 0);
			fs.m_u.tcp_ip6_spec.pdst = htons(ppe_test_any(r, 2) ? 0xfff0 : 0);
			fs.m_u.tcp_ip6_spec.tclass = ppe_test_any(r, 3) ? 0 : 0xfc;
		} else {
			fs.flow_type += (tcp ? TCP_V4_FLOW : UDP_V4_FLOW) - ETHER_FLOW;
			fs.h_u.tcp_ip4_spec.ip4src = h->from.s6_addr32[0];
			fs.h_u.tcp_ip4_spec.ip4dst = h->to.s6_addr32[0];
			fs.h_u.tcp_ip4_spec.psrc = htons(h->port[0]);
			fs.h_u.tcp_ip4_spec.pdst = htons(h->port[1]);
			fs.h_u.tcp_ip4_spec.tos = h->tos;
			fs.m_u.tcp_ip4_spec.ip4src = ppe_test_any(r, 2) ? htonl(~1U) : 0;
			fs.m_u.tcp_ip4_spec.ip4dst = ppe_test_any(r, 2) ? htonl(~0U) : 0;
			fs.m_u.tcp_ip4_spec.psrc = htons(ppe_test_any(r, 2) ? 0xffff : 0);
			fs.m_u.tcp_ip4_spec.pdst = htons(ppe_test_any(r, 2) ? 0xfff0 : 0);
			fs.m_u.tcp_ip4_spec.tos = ppe_test_any(r, 3) ? 0 : 0xff;
		}
		return fs;
	}
	if (ppe_test_any(r, 2)) {
		ether_addr_copy(fs.h_u.ether_spec.h_dest, h->dst);
		eth_broadcast_addr(fs.m_u.ether_spec.h_dest);
	}
	if (!ppe_test_any(r, 3)) {
		ether_addr_copy(fs.h_u.ether_spec.h_source, h->src);
		memset(fs.m_u.ether_spec.h_source, 0xff, 5);
	}
	if (ppe_test_any(r, 2)) {
		fs.h_u.ether_spec.h_proto = htons(h->session ? ETH_P_PPP_SES : h->proto);
		fs.m_u.ether_spec.h_proto = htons(0xffff);
	}

	return fs;
}

static bool ppe_test_like(const void *is, const void *key, const void *mask, unsigned int len)
{
	const u8 *a = is, *b = key, *m = mask;

	while (len--)
		if ((a[len] ^ b[len]) & m[len])
			return false;

	return true;
}

/*
 * Whether ethtool means a frame. Its rules say nothing of tags or a session unless they
 * name them: IP is IP, wherever it is.
 */
static bool ppe_test_fs_is(const struct ethtool_rx_flow_spec *fs, const struct ppe_test_look *h)
{
	const struct ethtool_tcpip4_spec *k4 = &fs->h_u.tcp_ip4_spec, *m4 = &fs->m_u.tcp_ip4_spec;
	const struct ethtool_tcpip6_spec *k6 = &fs->h_u.tcp_ip6_spec, *m6 = &fs->m_u.tcp_ip6_spec;
	const struct ethhdr *ek = &fs->h_u.ether_spec, *em = &fs->m_u.ether_spec;
	const __be16 port[2] = { htons(h->port[0]), htons(h->port[1]) };
	u32 type = fs->flow_type & ~(FLOW_EXT | FLOW_MAC_EXT);
	bool v6 = type == TCP_V6_FLOW || type == UDP_V6_FLOW, ports;
	__be16 tci = htons(h->tci[0]), proto;

	if (fs->flow_type & FLOW_EXT &&
	    (!h->tags || h->tpid[0] != (fs->m_ext.vlan_etype ? ntohs(fs->h_ext.vlan_etype) :
							       ETH_P_8021Q) ||
	     !ppe_test_like(&tci, &fs->h_ext.vlan_tci, &fs->m_ext.vlan_tci, 2)))
		return false;
	if (fs->flow_type & FLOW_MAC_EXT &&
	    !ppe_test_like(h->dst, fs->h_ext.h_dest, fs->m_ext.h_dest, ETH_ALEN))
		return false;
	if (type == ETHER_FLOW) {
		proto = ek->h_proto;
		if (em->h_proto && proto != htons(h->proto) &&
		    !(h->session && proto == htons(ETH_P_PPP_SES)))
			return false;
		return ppe_test_like(h->dst, ek->h_dest, em->h_dest, ETH_ALEN) &&
		       ppe_test_like(h->src, ek->h_source, em->h_source, ETH_ALEN);
	}

	if (h->proto != (v6 ? ETH_P_IPV6 : ETH_P_IP) ||
	    h->ip_proto != (type == TCP_V4_FLOW || type == TCP_V6_FLOW ? IPPROTO_TCP : IPPROTO_UDP))
		return false;
	ports = v6 ? m6->psrc || m6->pdst : m4->psrc || m4->pdst;
	/* As for flower: the ports of a fragment are not looked at, not even in the first. */
	if (ports && h->frag & (IP_OFFSET | IP_MF))
		return false;
	if (v6)
		return ppe_test_like(&h->from, k6->ip6src, m6->ip6src, 16) &&
		       ppe_test_like(&h->to, k6->ip6dst, m6->ip6dst, 16) &&
		       ppe_test_like(&port[0], &k6->psrc, &m6->psrc, 2) &&
		       ppe_test_like(&port[1], &k6->pdst, &m6->pdst, 2) &&
		       !((h->tos ^ k6->tclass) & m6->tclass);

	return ppe_test_like(&h->from, &k4->ip4src, &m4->ip4src, 4) &&
	       ppe_test_like(&h->to, &k4->ip4dst, &m4->ip4dst, 4) &&
	       ppe_test_like(&port[0], &k4->psrc, &m4->psrc, 2) &&
	       ppe_test_like(&port[1], &k4->pdst, &m4->pdst, 2) &&
	       !((h->tos ^ k4->tos) & m4->tos);
}

/* Rules of ethtool take the frames that they name and no others. */
static void ppe_test_rule_ethtool(struct kunit *test)
{
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_state *s = ppe_test_state_of(r->n);
	struct ppe_test_net *n = r->n;
	struct ethtool_rx_flow_spec fs;
	unsigned int round, i, like, met, hits = 0, bad = 0;

	for (round = 0; round < 60 && bad < 5; round++) {
		if (round % 10 == 0)
			ppe_test_rule_frames(r);
		like = ppe_test_any(r, n->num);
		fs = ppe_test_fs_make(r, &r->head[like]);
		fs.ring_cookie = RX_CLS_FLOW_DISC;
		ppe_test_rule_counted(r);
		KUNIT_ASSERT_EQ(test, ppe_test_nfc_add(n, &fs), 0);
		ppe_test_flood(n, 1);
		ppe_test_settled(n);
		for (i = 0, met = 0; i < n->num; i++) {
			bool gone = !n->seen[1][i].up[PPE_TEST_IN].n;

			met += gone;
			if (gone == ppe_test_fs_is(&fs, &r->head[i]))
				continue;
			if (bad++ < 5)
				KUNIT_FAIL(test,
					   "round %u, type %x, like frame %u: frame %u %s: tags %u %x/%x, session %x, protocol %x/%u, ports %u %u, fragment %x",
					   round, fs.flow_type, like, i,
					   gone ? "is gone" : "is still there", r->head[i].tags,
					   r->head[i].tpid[0], r->head[i].tci[0],
					   r->head[i].session, r->head[i].proto,
					   r->head[i].ip_proto, r->head[i].port[0],
					   r->head[i].port[1], r->head[i].frag);
		}
		hits += met > 0;
		KUNIT_EXPECT_EQ(test, ppe_test_nfc_del(n, fs.location), 0);
		ppe_test_state_is(n, s, "the rule is gone");
	}
	/* Rules made after a frame mostly find one. */
	KUNIT_EXPECT_GT(test, hits * 2, round);
	ppe_test_rules_stop(r);
}

/* What ethtool can ask about its rules, and what it asks for in vain */
static void ppe_test_rule_places_eth(struct kunit *test)
{
	static const struct {
		const char *what;
		struct ethtool_rx_flow_spec fs;
		int ret;
	} no[] = {
		{ "a place after the last", { .flow_type = ETHER_FLOW, .location = 512 }, -EINVAL },
		{ "a hash", { .flow_type = ETHER_FLOW | FLOW_RSS }, -EINVAL },
		{ "to wake up", { .flow_type = ETHER_FLOW, .ring_cookie = RX_CLS_FLOW_WAKE },
		  -EINVAL },
		{ "bytes anywhere, the first four",
		  { .flow_type = ETHER_FLOW | FLOW_EXT, .m_ext.data[0] = cpu_to_be32(1) },
		  -EOPNOTSUPP },
		{ "bytes anywhere, the others",
		  { .flow_type = ETHER_FLOW | FLOW_EXT, .m_ext.data[1] = cpu_to_be32(1) },
		  -EOPNOTSUPP },
		{ "SCTP", { .flow_type = SCTP_V4_FLOW }, -EINVAL },
		{ "part of a protocol",
		  { .flow_type = ETHER_FLOW, .h_u.ether_spec.h_proto = cpu_to_be16(0x0800),
		    .m_u.ether_spec.h_proto = cpu_to_be16(0xff00) }, -EOPNOTSUPP },
		{ "part of the kind of a tag",
		  { .flow_type = ETHER_FLOW | FLOW_EXT, .h_ext.vlan_etype = cpu_to_be16(0x8100),
		    .m_ext.vlan_etype = cpu_to_be16(0xff00) }, -EOPNOTSUPP },
		{ "a ring that is not there",
		  { .flow_type = ETHER_FLOW, .ring_cookie = PPE_RX_RINGS }, -EOPNOTSUPP },
		{ "a virtual function",
		  { .flow_type = ETHER_FLOW,
		    .ring_cookie = 1ULL << ETHTOOL_RX_FLOW_SPEC_RING_VF_OFF }, -EOPNOTSUPP },
	};
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_state *s = ppe_test_state_of(r->n), *full;
	struct ppe_test_net *n = r->n;
	struct ethtool_rx_flow_spec fs = { .flow_type = ETHER_FLOW };
	struct ethtool_rxnfc nfc;
	struct ppe_acl_action a;
	struct ppe_test_fail fail;
	unsigned int i, num = 0;
	bool have[20] = {};
	u32 locs[20];
	u16 first;
	int ret;

	for (i = 0; i < ARRAY_SIZE(no); i++) {
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_nfc_add(n, &no[i].fs), no[i].ret, "%s",
				    no[i].what);
		ppe_test_state_is(n, s, no[i].what);
	}
	nfc = (struct ethtool_rxnfc) { .cmd = ETHTOOL_SRXFH };
	KUNIT_EXPECT_EQ(test, ppe_test_nfc(n, &nfc), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_test_nfc_get(n, &nfc, NULL), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_test_nfc_del(n, 3), -ENOENT);

	/* Rules at any place, and another one at the same */
	for (i = 0; i < 100; i++) {
		u32 at = ppe_test_any(r, ARRAY_SIZE(have)), j, k;

		fs.location = at * 26;
		fs.ring_cookie = ppe_test_any(r, PPE_RX_RINGS);
		if (have[at] && ppe_test_any(r, 2)) {
			KUNIT_EXPECT_EQ(test, ppe_test_nfc_del(n, fs.location), 0);
			have[at] = false;
			num--;
		} else {
			num += !have[at];
			have[at] = true;
			KUNIT_ASSERT_EQ(test, ppe_test_nfc_add(n, &fs), 0);
			nfc = (struct ethtool_rxnfc) {
				.cmd = ETHTOOL_GRXCLSRULE, .fs.location = fs.location,
			};
			KUNIT_EXPECT_EQ(test, ppe_test_nfc_get(n, &nfc, NULL), 0);
			KUNIT_EXPECT_MEMEQ(test, &nfc.fs, &fs, sizeof(fs));
		}
		nfc = (struct ethtool_rxnfc) { .cmd = ETHTOOL_GRXCLSRLCNT };
		KUNIT_EXPECT_EQ(test, ppe_test_nfc_get(n, &nfc, NULL), 0);
		KUNIT_EXPECT_EQ(test, nfc.rule_cnt, num);
		KUNIT_EXPECT_EQ(test, nfc.data, 512);
		nfc = (struct ethtool_rxnfc) { .cmd = ETHTOOL_GRXCLSRLALL, .rule_cnt = num };
		KUNIT_EXPECT_EQ(test, ppe_test_nfc_get(n, &nfc, locs), 0);
		KUNIT_ASSERT_EQ(test, nfc.rule_cnt, num);
		for (j = 0, k = 0; j < ARRAY_SIZE(have); j++)
			if (have[j])
				KUNIT_EXPECT_EQ(test, locs[k++], j * 26);
		if (num) {
			nfc.rule_cnt = num - 1;
			KUNIT_EXPECT_EQ(test, ppe_test_nfc_get(n, &nfc, locs), -EMSGSIZE);
		}
	}
	for (i = 0; i < ARRAY_SIZE(have); i++)
		if (have[i])
			KUNIT_EXPECT_EQ(test, ppe_test_nfc_del(n, i * 26), 0);
	ppe_test_state_is(n, s, "all are gone");
	nfc = (struct ethtool_rxnfc) { .cmd = ETHTOOL_GRXCLSRULE };
	KUNIT_EXPECT_EQ(test, ppe_test_nfc_get(n, &nfc, NULL), -ENOENT);

	/* The host's rings have queues one after the other. */
	first = n->hw->ppe->host.set.first;
	for (i = 0; i < PPE_RX_RINGS; i++) {
		unsigned int j, found = 0;

		fs.ring_cookie = i;
		KUNIT_ASSERT_EQ(test, ppe_test_nfc_add(n, &fs), 0);
		for (j = 0; j < n->hw->ppe->tbl[PPE_TBL_ACL_ACTION].count; j++) {
			ppe_unpack_acl_action(ppe_model_entry(n->hw->m, PPE_TBL_ACL_ACTION, j),
					      &a);
			if (!a.queue_en)
				continue;
			found++;
			KUNIT_EXPECT_EQ(test, a.queue + 0, first + i);
			KUNIT_EXPECT_EQ(test, a.fwd_cmd + 0, PPE_CMD_TO_CPU);
		}
		KUNIT_EXPECT_EQ(test, found, 1);
	}

	/* A rule that cannot be had leaves the one before it at its place. */
	full = ppe_test_state_of(n);
	fs.ring_cookie = 0;
	for (i = 0; i < 20; i++) {
		ppe_test_fail_start(test, &fail, PPE_TEST_SLAB, false, i, UINT_MAX);
		ret = ppe_test_nfc_add(n, &fs);
		if (!ppe_test_fail_stop(&fail))
			break;
		KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
		ppe_test_state_is(n, full, "no memory for another rule");
	}
	KUNIT_EXPECT_TRUE_MSG(test, i > 1 && i < 20, "%u calls", i);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, ppe_test_nfc_del(n, fs.location), 0);
	ppe_test_state_is(n, s, "the last one is gone");
	ppe_test_rules_end(r);
	/* What the port has when it goes away goes with it. */
	KUNIT_EXPECT_EQ(test, ppe_test_nfc_add(n, &fs), 0);
	ppe_test_hw_remove(n->hw);
}

/* The rules of a port, and what others have beside them */
static void ppe_test_rule_beside(struct kunit *test)
{
	static const struct ppe_test_tcf copy = {
		.out = true, .proto = ETH_P_ALL, .pref = 1, .acts = 1,
		.act = { { .what = PPE_TEST_COPY, .val = PPE_TEST_OUT } },
	};
	static const struct ppe_test_tcf prio = {
		.proto = ETH_P_ALL, .pref = 1, .acts = 1,
		.act = { { .what = PPE_TEST_PRIO, .val = 6 } },
	};
	static const struct ppe_test_tcf move = {
		.flower = true, .proto = ETH_P_8021Q, .pref = 3, .acts = 1, PPE_TEST_RETAG(20),
		.key = { PPE_TEST_KVID(VLAN_ID, 10) }, .keys = 1,
	};
	struct ppe_test_rules *r = ppe_test_rules_start(test, 0);
	struct ppe_test_state *s = ppe_test_state_of(r->n);
	struct ppe_test_net *n = r->n;
	struct net_device *in = ppe_test_net_port(n, PPE_TEST_IN);
	struct net_device *other = ppe_test_net_port(n, PPE_TEST_ELSE);
	struct ethtool_rxnfc nfc = {
		.cmd = ETHTOOL_SRXCLSRLINS, .fs = { .flow_type = ETHER_FLOW, .location = 6 },
	};
	const struct ethtool_rx_flow_spec fs = { .flow_type = ETHER_FLOW, .location = 5 };
	struct ppe_test_fail fail;
	unsigned int i, hits;
	u32 locs[4] = {};
	int ret;

	KUNIT_ASSERT_EQ(test, ppe_test_qdisc(n, other, TC_H_CLSACT, TC_H_MAKE(TC_H_CLSACT, 0),
					     "clsact", 0, NULL, 0, NLM_F_CREATE | NLM_F_EXCL), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_tcf(n, PPE_TEST_ELSE, &prio, TCA_CLS_FLAGS_SKIP_SW,
					   true), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_nfc_at(n, PPE_TEST_ELSE, &nfc), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_tcf(n, PPE_TEST_ELSE, &copy, TCA_CLS_FLAGS_SKIP_SW,
					   true), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_nfc_add(n, &fs), 0);

	/* A copy of the frames that leave needs memory, and what is there stays. */
	for (i = 0; i < 9; i++) {
		struct ppe_test_state *now = ppe_test_state_of(n);

		ppe_test_fail_under(test, &fail, PPE_TEST_SLAB, "ppe_rule_matchall");
		atomic_set(&fail.left, i);
		ret = ppe_test_tcf(n, PPE_TEST_IN, &copy, TCA_CLS_FLAGS_SKIP_SW, true);
		hits = ppe_test_fail_stop(&fail);
		if (!hits)
			break;
		KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
		ppe_test_state_is(n, now, "no memory for a copy");
	}
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_GE(test, i, 1);

	/* What leaves is not in the way of what arrives. */
	KUNIT_EXPECT_EQ_MSG(test, ppe_test_tcf(n, PPE_TEST_IN, &move, TCA_CLS_FLAGS_SKIP_SW, true),
			    0, "%s", n->why);
	nfc = (struct ethtool_rxnfc) { .cmd = ETHTOOL_GRXCLSRLCNT };
	KUNIT_EXPECT_EQ(test, ppe_test_nfc_get(n, &nfc, NULL), 0);
	KUNIT_EXPECT_EQ(test, nfc.rule_cnt, 1);
	nfc = (struct ethtool_rxnfc) { .cmd = ETHTOOL_GRXCLSRLALL, .rule_cnt = ARRAY_SIZE(locs) };
	KUNIT_EXPECT_EQ(test, ppe_test_nfc_get(n, &nfc, locs), 0);
	KUNIT_EXPECT_EQ(test, nfc.rule_cnt, 1);
	KUNIT_EXPECT_EQ(test, locs[0], fs.location);

	/* The rules of tc keep the offload on, that of ethtool and those of others do not. */
	KUNIT_EXPECT_FALSE(test, ppe_test_hw_tc(in, false));
	KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &move, 0, false), 0);
	KUNIT_EXPECT_FALSE(test, ppe_test_hw_tc(in, false));
	KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, PPE_TEST_IN, &copy, 0, false), 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_hw_tc(in, false));
	KUNIT_EXPECT_TRUE(test, ppe_test_hw_tc(in, true));

	KUNIT_EXPECT_EQ(test, ppe_test_nfc_del(n, fs.location), 0);
	nfc = (struct ethtool_rxnfc) { .cmd = ETHTOOL_SRXCLSRLDEL, .fs.location = 6 };
	KUNIT_EXPECT_EQ(test, ppe_test_nfc_at(n, PPE_TEST_ELSE, &nfc), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_qdisc_del(n, other, TC_H_CLSACT), 0);
	ppe_test_state_is(n, s, "no rule any more");
	ppe_test_rules_stop(r);
}

static struct kunit_case ppe_test_rule_cases[] = {
	PPE_TEST_CASE(ppe_test_rule_none),
	PPE_TEST_CASE(ppe_test_rule_random),
	PPE_TEST_CASE(ppe_test_rule_refused),
	PPE_TEST_CASE(ppe_test_rule_raw),
	PPE_TEST_CASE(ppe_test_rule_tags),
	PPE_TEST_CASE(ppe_test_rule_shares),
	PPE_TEST_CASE(ppe_test_rule_raw_tags),
	PPE_TEST_CASE(ppe_test_rule_bare),
	PPE_TEST_CASE(ppe_test_rule_bared),
	PPE_TEST_CASE(ppe_test_rule_chain),
	PPE_TEST_CASE(ppe_test_rule_prios),
	PPE_TEST_CASE(ppe_test_rule_places),
	PPE_TEST_CASE(ppe_test_rule_moves),
	PPE_TEST_CASE(ppe_test_rule_same),
	PPE_TEST_CASE(ppe_test_rule_into),
	PPE_TEST_CASE(ppe_test_rule_room),
	PPE_TEST_CASE(ppe_test_rule_switch),
	PPE_TEST_CASE(ppe_test_rule_wraps),
	PPE_TEST_CASE(ppe_test_rule_meters),
	PPE_TEST_CASE(ppe_test_rule_leaves),
	PPE_TEST_CASE(ppe_test_rule_ethtool),
	PPE_TEST_CASE(ppe_test_rule_places_eth),
	PPE_TEST_CASE(ppe_test_rule_beside),
	{}
};

static struct kunit_suite ppe_test_rule_suite = {
	.name = "qcom-ppe-v1-rule",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_rule_cases,
};

kunit_test_suite(ppe_test_rule_suite);
