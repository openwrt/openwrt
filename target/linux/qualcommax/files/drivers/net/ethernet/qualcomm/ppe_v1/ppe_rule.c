// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Rules of tc and ethtool for the frames that arrive at a port. The switch applies
 * them to all of these, also to those that it forwards by itself. What it has no
 * field or no action for is refused, and tc does it in software.
 */

#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/if_vlan.h>
#include <linux/log2.h>
#include <linux/ppp_defs.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>
#include <net/tcp.h>

#include "ppe_acl.h"
#include "ppe_edma.h"
#include "ppe_port.h"
#include "ppe_queue.h"
#include "ppe_tc.h"

/* The classifier's fields, as far as the shaper has no use for them */
#define PPE_KEY_ETHERTYPE	GENMASK_ULL(31, 16)
#define PPE_KEY_SESSION		GENMASK_ULL(47, 32)
#define PPE_KEY_IS_IP		BIT_ULL(48)
#define PPE_KEY_IS_IPV6		BIT_ULL(49)
/* These four are in the entries with a whole IPv4 or the end of an IPv6 address. */
#define PPE_KEY_L4		GENMASK_ULL(15, 0)	/* the first four bytes behind IP */
#define PPE_KEY_ADDR		GENMASK_ULL(47, 16)
#define PPE_KEY_L4_FRAG		BIT_ULL(48)
#define PPE_KEY_L4_TYPE		GENMASK_ULL(51, 49)
#define PPE_KEY_L4_TCP		0
#define PPE_KEY_L4_UDP		1
#define PPE_KEY_L4_ARP		5
#define PPE_KEY_L4_ICMP		7
#define PPE_KEY_FIRST_FRAG	BIT_ULL(32)
#define PPE_KEY_TCP_FLAGS	GENMASK_ULL(38, 33)
#define PPE_KEY_TTL		GENMASK_ULL(41, 40)	/* 0, 1, 255, others */
#define PPE_KEY_TTL_255		2
#define PPE_KEY_FRAG		BIT_ULL(48)

/* A meter that counts packets has as many tokens for one as for so many bytes. */
#define PPE_METER_PACKET	128

#define PPE_RULE_PRIO		511

/*
 * The classifier compares four pairs of bytes at places of our choice, here those behind
 * the addresses. They are as they came: what the switch has done to the tags by then
 * does not show. An entry has room for the first three or for the last three.
 */
#define PPE_KEY_PAIRS		4
#define PPE_KEY_PER_ENTRY	3
#define PPE_KEY_BEHIND_MAC	(2 * ETH_ALEN)

/* Rules of ethtool come after those of tc. */
#define PPE_RULE_LOC		BIT(16)
#define PPE_RULE_LOCS		512

/**
 * struct ppe_key - what a rule compares
 * @m: entries, one for each group of fields
 * @n: their number
 * @full: there are more than fit in one rule
 * @exact: a protocol is what comes right behind the addresses and the tags that are
 *	named, as tc has it
 * @plain: it compares nothing but these
 * @tags: tags that it names
 * @tpid: their kinds
 * @tci: their numbers and priorities
 * @tci_mask: what of these counts
 * @proto: protocol behind them, or 0 for any
 * @family: ETH_P_IP or ETH_P_IPV6 if it is for one of these only
 * @ip_proto: protocol behind IP, or 0 for any
 * @l4: that is compared along with a port already
 * @session: it is for frames of PPPoE
 */
struct ppe_key {
	struct ppe_acl_match m[PPE_ACL_PER_LIST];
	u8 n;
	bool full;
	bool exact;
	bool plain;
	u8 tags;
	u16 tpid[2];
	u16 tci[2];
	u16 tci_mask[2];
	u16 proto;
	u16 family;
	u8 ip_proto;
	bool l4;
	bool session;
};

/* What a rule has counted. The hardware has 32 bits for packets and 40 for bytes. */
struct ppe_rule_count {
	u64 bytes;
	u64 packets;
	u64 drops;
};

/**
 * struct ppe_rule - a rule
 * @list: entry in &ppe_rules.list, in the order in which tc would try them
 * @cookie: what tc knows it by
 * @fs: what ethtool has asked for, or NULL
 * @port: the port's number
 * @out: it copies the frames that leave
 * @pref: those with less go first
 * @prio: the same for the classifier, no two have the same: those with more go first
 * @m: what is compared
 * @n: entries of that
 * @tos_en: the TOS of a frame is changed
 * @tos: to that, but for the ECN bits
 * @tos_prio: the frame gets the priority of @tos
 * @at: first entries, one for each value of the ECN bits if @tos_en
 * @copies: how many of these are used
 * @action: what it does
 * @meter: number of the meter, or -1. Rules with the same @police have the same one.
 * @police: number of the kernel's action
 * @mirror: it has a reference on the mirror
 * @sampler: takes samples, or NULL
 * @retag: how the frames' tag changes on their way to another VLAN
 * @retags: it does
 * @keep_tags: the port has to leave the tags of VLAN interfaces on the frames
 * @outer: what comes right behind the addresses, or 0 for anything
 * @tci: number and priority of the tag, if that is one
 * @tci_mask: what of these counts
 * @seen: what the counters were at the last look
 * @fresh: counted since tc has asked
 */
struct ppe_rule {
	struct list_head list;
	unsigned long cookie;
	struct ethtool_rx_flow_spec *fs;
	u8 port;
	bool out;
	u32 pref;
	u16 prio;
	struct ppe_acl_match m[PPE_ACL_PER_LIST];
	u8 n;
	bool tos_en;
	u8 tos;
	bool tos_prio;
	u16 at[PPE_RULE_COPIES];
	u8 copies;
	struct ppe_acl_action action;
	int meter;
	u32 police;
	bool mirror;
	struct ppe_sampler *sampler;
	struct ppe_retag retag;
	bool retags;
	bool keep_tags;
	u16 outer;
	u16 tci;
	u16 tci_mask;
	struct ppe_rule_count seen;
	struct ppe_rule_count fresh;
};

/**
 * struct ppe_rules - all of them, under the RTNL
 * @lock: covers a change of @list and the counters
 * @list: struct ppe_rule
 * @lists: a bit for each entry in use, by list of the classifier
 * @ours: lists that are ours
 * @mirror_to: port that gets copies of what arrives and of what leaves
 * @mirrors: users of that
 * @retags: room for ppe_rules_retag()
 */
struct ppe_rules {
	struct mutex lock;
	struct list_head list;
	u8 lists[64];
	DECLARE_BITMAP(ours, 64);
	u8 mirror_to[2];
	unsigned int mirrors[2];
	struct ppe_retag retags[PPE_RETAGS];
};

/* Entries of the classifier */

static int ppe_rule_place(struct ppe *ppe, unsigned int n)
{
	struct ppe_rules *rules = ppe->rules;
	u8 mask = GENMASK(n - 1, 0);
	unsigned int list, at;
	int first;

	for_each_set_bit(list, rules->ours, ARRAY_SIZE(rules->lists))
		for (at = 0; at < PPE_ACL_PER_LIST; at += n)
			if (!(rules->lists[list] & mask << at))
				goto found;

	first = ppe_acl_get(ppe, 1, "tc");
	if (first < 0)
		return first;
	list = first / PPE_ACL_PER_LIST;
	at = 0;
	__set_bit(list, rules->ours);
found:
	rules->lists[list] |= mask << at;
	first = list * PPE_ACL_PER_LIST + at;
	/* It still counts for the one that had the entry before. */
	ppe_tbl_clear(ppe, PPE_TBL_ACL_CNT, first);

	return first;
}

static void ppe_rule_unplace(struct ppe *ppe, unsigned int first,
			     unsigned int n)
{
	unsigned int list = first / PPE_ACL_PER_LIST;
	struct ppe_rules *rules = ppe->rules;

	rules->lists[list] &= ~(GENMASK(n - 1, 0) << first % PPE_ACL_PER_LIST);
	if (rules->lists[list])
		return;
	__clear_bit(list, rules->ours);
	ppe_acl_put(ppe, first, 1);
}

/*
 * A range is only compared in an even entry. An entry that compares nothing fills
 * up what a rule has too few of.
 */
static int ppe_key_arrange(struct ppe_rule *r, const struct ppe_key *key)
{
	unsigned int i, ranges = 0, even = 0, any;
	u8 used = 0;

	for (i = 0; i < key->n; i++)
		ranges += key->m[i].range;
	r->n = roundup_pow_of_two(max3(key->n, 2 * ranges, 1U));
	if (key->full || r->n > PPE_ACL_PER_LIST)
		return -E2BIG;

	for (i = 0; i < r->n; i++)
		r->m[i] = (struct ppe_acl_match) { .type = PPE_ACL_DST_MAC };
	for (i = 0; i < key->n; i++) {
		if (!key->m[i].range)
			continue;
		r->m[even] = key->m[i];
		used |= BIT(even);
		even += 2;
	}
	for (i = 0; i < key->n; i++) {
		if (key->m[i].range)
			continue;
		any = ffz(used);
		r->m[any] = key->m[i];
		used |= BIT(any);
	}

	return 0;
}

static struct ppe_acl_scope ppe_rule_scope(const struct ppe_rule *r)
{
	return (struct ppe_acl_scope) {
		.src_type = PPE_ACL_FROM_PORTS,
		.src = BIT(r->port),
		.prio = r->prio,
		.pool = PPE_ACL_POOL_RULES,
	};
}

/* The entry of a rule that compares the TOS */
static struct ppe_acl_match *ppe_rule_ip(struct ppe_rule *r)
{
	unsigned int i;

	for (i = 0; i < r->n; i++)
		if (r->m[i].type == PPE_ACL_IP)
			return &r->m[i];

	return NULL;
}

/*
 * The action writes the whole TOS byte. For the ECN bits to stay there is a rule for
 * each value of them, or for those only that the rule is about.
 */
static int ppe_rule_write(struct ppe *ppe, struct ppe_rule *r)
{
	const struct ppe_acl_scope scope = ppe_rule_scope(r);
	struct ppe_acl_match *ip = r->tos_en ? ppe_rule_ip(r) : NULL;
	struct ppe_acl_match was;
	unsigned int ecn;
	int first;

	if (!ip) {
		first = ppe_rule_place(ppe, r->n);
		if (first < 0)
			return first;
		r->at[r->copies++] = first;
		ppe_acl_set(ppe, first, &scope, r->m, r->n, &r->action);
		return 0;
	}

	was = *ip;
	for (ecn = 0; ecn < PPE_RULE_COPIES; ecn++) {
		u64 key = FIELD_PREP(PPE_ACL_IP_TOS, ecn);
		u64 mask = FIELD_PREP(PPE_ACL_IP_TOS, INET_ECN_MASK);

		if ((was.key ^ key) & was.mask & mask)
			continue;
		first = ppe_rule_place(ppe, r->n);
		if (first < 0) {
			*ip = was;
			return first;
		}
		r->at[r->copies++] = first;
		ip->key = (was.key & ~mask) | key;
		ip->mask = was.mask | mask;
		r->action.tos = r->tos | ecn;
		ppe_acl_set(ppe, first, &scope, r->m, r->n, &r->action);
	}
	*ip = was;

	return 0;
}

/*
 * Rules get priorities by their place. Those that move down go in the order from the
 * last one, those that move up from the first one: no two are ever the same.
 */
static void ppe_rule_reprio(struct ppe *ppe, struct ppe_rule *r, u16 prio)
{
	unsigned int i, j;

	r->prio = prio;
	for (i = 0; i < r->copies; i++)
		for (j = 0; j < r->n; j++)
			ppe_acl_reprio(ppe, r->at[i] + j, prio);
}

static void ppe_rules_order(struct ppe *ppe)
{
	struct ppe_rules *rules = ppe->rules;
	struct ppe_rule *r;
	u16 prio;

	prio = PPE_RULE_PRIO + 1 - list_count_nodes(&rules->list);
	list_for_each_entry_reverse(r, &rules->list, list) {
		if (prio < r->prio)
			ppe_rule_reprio(ppe, r, prio);
		prio++;
	}
	prio = PPE_RULE_PRIO;
	list_for_each_entry(r, &rules->list, list) {
		if (prio > r->prio)
			ppe_rule_reprio(ppe, r, prio);
		prio--;
	}
}

/* Copies of frames */

static int ppe_mirror_get(struct ppe *ppe, struct ppe_rule *r, u8 to,
			  struct netlink_ext_ack *extack)
{
	struct ppe_rules *rules = ppe->rules;
	bool out = r->out;

	if (r->mirror || (rules->mirrors[out] && rules->mirror_to[out] != to)) {
		NL_SET_ERR_MSG(extack,
			       "all copies go to one port, and samples to the host");
		return -EBUSY;
	}
	r->mirror = true;
	rules->mirror_to[out] = to;
	rules->mirrors[out]++;
	ppe_reg_set(ppe, PPE_TBL_MIRROR, 0,
		    FIELD_PREP(PPE_MIRROR_IN, rules->mirror_to[0]) |
		    FIELD_PREP(PPE_MIRROR_OUT, rules->mirror_to[1]));

	return 0;
}

static void ppe_mirror_put(struct ppe *ppe, bool out)
{
	ppe->rules->mirrors[out]--;
}

/* Matches */

static struct ppe_acl_match *ppe_key_entry(struct ppe_key *k, u8 type)
{
	unsigned int i;

	for (i = 0; i < k->n; i++)
		if (k->m[i].type == type)
			return &k->m[i];
	if (i == ARRAY_SIZE(k->m)) {
		k->full = true;
		return NULL;
	}
	k->n++;
	k->m[i] = (struct ppe_acl_match) { .type = type };

	return &k->m[i];
}

static void ppe_key_add(struct ppe_key *k, u8 type, u64 key, u64 mask)
{
	struct ppe_acl_match *m = mask ? ppe_key_entry(k, type) : NULL;

	if (!m)
		return;
	m->key |= key & mask;
	m->mask |= mask;
}

static void ppe_key_ipv6(struct ppe_key *k, u8 type, const struct in6_addr *key,
			 const struct in6_addr *mask)
{
	unsigned int i;
	u64 v[2][3];

	for (i = 0; i < 2; i++) {
		const struct in6_addr *a = i ? mask : key;
		u64 high = be64_to_cpu(*(const __be64 *)&a->s6_addr32[0]);
		u64 low = be64_to_cpu(*(const __be64 *)&a->s6_addr32[2]);

		/* 48 bits in the first two entries, the port is in the third. */
		v[i][0] = low & GENMASK_ULL(47, 0);
		v[i][1] = low >> 48 | (high & GENMASK_ULL(31, 0)) << 16;
		v[i][2] = FIELD_PREP(PPE_KEY_ADDR, high >> 32);
	}
	for (i = 0; i < 3; i++)
		ppe_key_add(k, type + i, v[0][i], v[1][i]);
}

/* Make room for a tag. The protocol behind two of them can be that of a third. */
static int ppe_key_tag_add(struct ppe_key *k, struct netlink_ext_ack *extack)
{
	if (k->tags == ARRAY_SIZE(k->tpid)) {
		NL_SET_ERR_MSG(extack, "the switch compares two tags");
		return -EOPNOTSUPP;
	}

	return k->tags++;
}

/* Who names no kind of tag means the usual one. */
static int ppe_key_tag(struct ppe_key *k, const struct flow_match_vlan *m,
		       struct netlink_ext_ack *extack)
{
	const struct flow_dissector_key_vlan *key = m->key, *mask = m->mask;
	int i;

	if (mask->vlan_tpid && mask->vlan_tpid != htons(0xffff)) {
		NL_SET_ERR_MSG(extack, "the switch compares a protocol as a whole");
		return -EOPNOTSUPP;
	}
	i = ppe_key_tag_add(k, extack);
	if (i < 0)
		return i;
	k->tpid[i] = mask->vlan_tpid ? ntohs(key->vlan_tpid) : ETH_P_8021Q;
	k->tci[i] = FIELD_PREP(VLAN_PRIO_MASK, key->vlan_priority) |
		    FIELD_PREP(VLAN_CFI_MASK, key->vlan_dei) |
		    FIELD_PREP(VLAN_VID_MASK, key->vlan_id);
	k->tci_mask[i] = FIELD_PREP(VLAN_PRIO_MASK, mask->vlan_priority) |
			 FIELD_PREP(VLAN_CFI_MASK, mask->vlan_dei) |
			 FIELD_PREP(VLAN_VID_MASK, mask->vlan_id);

	return 0;
}

static int ppe_key_vlan(struct flow_rule *rule, struct ppe_key *k,
			struct netlink_ext_ack *extack)
{
	struct flow_match_vlan m;
	int ret;

	flow_rule_match_vlan(rule, &m);
	ret = ppe_key_tag(k, &m, extack);
	if (ret || !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CVLAN))
		return ret;
	flow_rule_match_cvlan(rule, &m);

	return ppe_key_tag(k, &m, extack);
}

/* The protocol that the keys name for what is behind the addresses, or 0 */
static u16 ppe_key_outer(const struct ppe_key *k)
{
	if (k->tags)
		return k->tpid[0];

	return k->session ? ETH_P_PPP_SES : k->proto;
}

/* The frame has no tag. */
static bool ppe_key_untagged(const struct ppe_key *k)
{
	return k->exact && !k->tags && (k->proto || k->session);
}

/* Number of the outer tag, or 0 if the rule does not say or means that */
static u16 ppe_key_vid(const struct ppe_key *k)
{
	return k->tags ? k->tci[0] & k->tci_mask[0] & VLAN_VID_MASK : 0;
}

static int ppe_key_proto(struct ppe_key *k, u16 proto,
			 struct netlink_ext_ack *extack)
{
	int i;

	switch (proto) {
	case ETH_P_ALL:
		return 0;
	case ETH_P_8021Q:
	case ETH_P_8021AD:
		i = ppe_key_tag_add(k, extack);
		if (i < 0)
			return i;
		k->tpid[i] = proto;
		return 0;
	case ETH_P_IP:
	case ETH_P_IPV6:
		k->family = proto;
		break;
	default:
		if (eth_proto_is_802_3(htons(proto)))
			break;
		NL_SET_ERR_MSG(extack, "the switch compares what is in the frame, and this is not");
		return -EOPNOTSUPP;
	}
	k->proto = proto;

	return 0;
}

static int ppe_key_basic(struct flow_rule *rule, struct ppe_key *k,
			 struct netlink_ext_ack *extack)
{
	struct flow_match_basic m;
	int ret;

	flow_rule_match_basic(rule, &m);
	if (m.mask->n_proto) {
		if (m.mask->n_proto != htons(0xffff)) {
			NL_SET_ERR_MSG(extack, "the switch compares a protocol as a whole");
			return -EOPNOTSUPP;
		}
		ret = ppe_key_proto(k, ntohs(m.key->n_proto), extack);
		if (ret)
			return ret;
	}
	if (m.mask->ip_proto && m.mask->ip_proto != 0xff) {
		NL_SET_ERR_MSG(extack, "the switch compares a protocol as a whole");
		return -EOPNOTSUPP;
	}
	k->ip_proto = m.key->ip_proto & m.mask->ip_proto;

	return 0;
}

/*
 * The switch finds the IP header behind tags and in a PPPoE session. A rule of tc for
 * a protocol is only about frames without these, unless it names them.
 */
static void ppe_key_finish(struct ppe_key *k)
{
	u16 proto = k->session ? ETH_P_PPP_SES : k->proto;
	u16 key[PPE_KEY_PAIRS + 1] = {}, mask[PPE_KEY_PAIRS + 1] = {};
	unsigned int i, entry, at;

	k->plain = !k->n && !k->ip_proto && !(k->session && k->family);

	if (k->ip_proto && !k->l4)
		ppe_key_add(k, PPE_ACL_IP,
			    FIELD_PREP(PPE_ACL_IP_PROTO, k->ip_proto),
			    PPE_ACL_IP_PROTO);
	if (k->family && (k->session || !k->exact))
		ppe_key_add(k, PPE_ACL_L2, PPE_KEY_IS_IP |
			    (k->family == ETH_P_IPV6 ? PPE_KEY_IS_IPV6 : 0),
			    PPE_KEY_IS_IP | PPE_KEY_IS_IPV6);

	for (i = 0; i < k->tags; i++) {
		key[2 * i] = k->tpid[i];
		mask[2 * i] = U16_MAX;
		key[2 * i + 1] = k->tci[i];
		mask[2 * i + 1] = k->tci_mask[i];
	}
	i = k->exact ? 2 * k->tags : PPE_KEY_PAIRS;
	if (proto && (k->exact || !k->family)) {
		key[i] = proto;
		mask[i] = U16_MAX;
	}

	for (i = 0; i < PPE_KEY_PAIRS; i++) {
		entry = i / PPE_KEY_PER_ENTRY;
		at = 16 * (i - entry);
		ppe_key_add(k, PPE_ACL_BYTES(entry), (u64)key[i] << at,
			    (u64)mask[i] << at);
	}
	/* This is the protocol behind all tags. */
	ppe_key_add(k, PPE_ACL_L2, FIELD_PREP(PPE_KEY_ETHERTYPE, key[i]),
		    FIELD_PREP(PPE_KEY_ETHERTYPE, mask[i]));
}

static int ppe_key_control(struct flow_rule *rule, struct ppe_key *k,
			   struct netlink_ext_ack *extack)
{
	struct flow_match_control m;

	flow_rule_match_control(rule, &m);
	if (!flow_rule_is_supp_control_flags(FLOW_DIS_IS_FRAGMENT |
					     FLOW_DIS_FIRST_FRAG,
					     m.mask->flags, extack))
		return -EOPNOTSUPP;
	if (m.mask->flags & FLOW_DIS_IS_FRAGMENT)
		ppe_key_add(k, PPE_ACL_IP,
			    m.key->flags & FLOW_DIS_IS_FRAGMENT ?
			    PPE_KEY_FRAG : 0, PPE_KEY_FRAG);
	if (m.mask->flags & FLOW_DIS_FIRST_FRAG)
		ppe_key_add(k, PPE_ACL_IP,
			    m.key->flags & FLOW_DIS_FIRST_FRAG ?
			    PPE_KEY_FIRST_FRAG : 0, PPE_KEY_FIRST_FRAG);

	return 0;
}

/* The protocol in the session is in the basic key then. */
static int ppe_key_pppoe(struct flow_rule *rule, struct ppe_key *k,
			 struct netlink_ext_ack *extack)
{
	struct flow_match_pppoe m;

	flow_rule_match_pppoe(rule, &m);
	k->session = true;
	if (m.mask->ppp_proto && m.key->ppp_proto != htons(PPP_IP) &&
	    m.key->ppp_proto != htons(PPP_IPV6)) {
		NL_SET_ERR_MSG(extack, "the switch sees only IP in a session");
		return -EOPNOTSUPP;
	}
	ppe_key_add(k, PPE_ACL_L2,
		    FIELD_PREP(PPE_KEY_SESSION, ntohs(m.key->session_id)),
		    FIELD_PREP(PPE_KEY_SESSION, ntohs(m.mask->session_id)));

	return 0;
}

static int ppe_key_ip(struct flow_rule *rule, struct ppe_key *k,
		      struct netlink_ext_ack *extack)
{
	struct flow_match_ip m;

	flow_rule_match_ip(rule, &m);
	if (m.mask->ttl) {
		if (m.mask->ttl != 0xff ||
		    (m.key->ttl > 1 && m.key->ttl != 0xff)) {
			NL_SET_ERR_MSG(extack, "the switch knows a TTL of 0, 1 and 255");
			return -EOPNOTSUPP;
		}
		ppe_key_add(k, PPE_ACL_IP,
			    FIELD_PREP(PPE_KEY_TTL, m.key->ttl == 0xff ?
				       PPE_KEY_TTL_255 : m.key->ttl),
			    PPE_KEY_TTL);
	}
	ppe_key_add(k, PPE_ACL_IP, FIELD_PREP(PPE_ACL_IP_TOS, m.key->tos),
		    FIELD_PREP(PPE_ACL_IP_TOS, m.mask->tos));

	return 0;
}

static int ppe_key_tcp(struct flow_rule *rule, struct ppe_key *k,
		       struct netlink_ext_ack *extack)
{
	struct flow_match_tcp m;
	u16 mask;

	flow_rule_match_tcp(rule, &m);
	mask = ntohs(m.mask->flags);
	if (mask & ~FIELD_MAX(PPE_KEY_TCP_FLAGS)) {
		NL_SET_ERR_MSG(extack, "the switch knows the TCP flags up to URG");
		return -EOPNOTSUPP;
	}
	ppe_key_add(k, PPE_ACL_IP,
		    FIELD_PREP(PPE_KEY_TCP_FLAGS, ntohs(m.key->flags) & mask),
		    FIELD_PREP(PPE_KEY_TCP_FLAGS, mask) | PPE_KEY_FRAG);

	return 0;
}

static int ppe_key_arp(struct flow_rule *rule, struct ppe_key *k,
		       struct netlink_ext_ack *extack)
{
	const u64 type = FIELD_PREP(PPE_KEY_L4_TYPE, PPE_KEY_L4_ARP);
	struct flow_match_arp m;

	flow_rule_match_arp(rule, &m);
	if (m.mask->op || !is_zero_ether_addr(m.mask->sha) ||
	    !is_zero_ether_addr(m.mask->tha)) {
		NL_SET_ERR_MSG(extack, "of ARP the switch knows the IP addresses");
		return -EOPNOTSUPP;
	}
	if (m.mask->sip)
		ppe_key_add(k, PPE_ACL_SRC_IPV4,
			    type | FIELD_PREP(PPE_KEY_ADDR, ntohl((__force __be32)m.key->sip)),
			    PPE_KEY_L4_TYPE |
			    FIELD_PREP(PPE_KEY_ADDR, ntohl((__force __be32)m.mask->sip)));
	if (m.mask->tip)
		ppe_key_add(k, PPE_ACL_DST_IPV4,
			    type | FIELD_PREP(PPE_KEY_ADDR, ntohl((__force __be32)m.key->tip)),
			    PPE_KEY_L4_TYPE |
			    FIELD_PREP(PPE_KEY_ADDR, ntohl((__force __be32)m.mask->tip)));

	return 0;
}

/* An entry with (the end of) an address that compares what is behind IP, too */
static void ppe_key_behind(struct ppe_key *k, u8 entry, u8 type, u16 key,
			   u16 mask)
{
	if (!mask)
		return;
	k->l4 = true;
	ppe_key_add(k, entry, FIELD_PREP(PPE_KEY_L4_TYPE, type),
		    PPE_KEY_L4_TYPE | PPE_KEY_L4_FRAG);
	ppe_key_add(k, entry, key, mask);
}

/* The mask of the port is the end of the range then. */
static void ppe_key_range(struct ppe_key *k, u8 entry, u8 type, u16 min, u16 max)
{
	struct ppe_acl_match *m;

	ppe_key_behind(k, entry, type, min, PPE_KEY_L4);
	m = ppe_key_entry(k, entry);
	if (!m)
		return;
	m->range = true;
	m->mask = (m->mask & ~PPE_KEY_L4) | max;
}

/* ICMP begins with its type and code where TCP and UDP have the source port. */
static int ppe_key_l4(struct flow_rule *rule, struct ppe_key *k,
		      struct netlink_ext_ack *extack)
{
	bool v6 = k->family == ETH_P_IPV6;
	u8 src = v6 ? PPE_ACL_SRC_IPV6(2) : PPE_ACL_SRC_IPV4;
	u8 dst = v6 ? PPE_ACL_DST_IPV6(2) : PPE_ACL_DST_IPV4;
	u8 type;

	switch (k->ip_proto) {
	case IPPROTO_TCP:
		type = PPE_KEY_L4_TCP;
		break;
	case IPPROTO_UDP:
		type = PPE_KEY_L4_UDP;
		break;
	case IPPROTO_ICMP:
	case IPPROTO_ICMPV6:
		type = PPE_KEY_L4_ICMP;
		break;
	default:
		goto refuse;
	}
	if (!k->family)
		goto refuse;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS)) {
		struct flow_match_ports m;

		flow_rule_match_ports(rule, &m);
		ppe_key_behind(k, src, type, ntohs(m.key->src),
			       ntohs(m.mask->src));
		ppe_key_behind(k, dst, type, ntohs(m.key->dst),
			       ntohs(m.mask->dst));
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS_RANGE)) {
		struct flow_match_ports_range m;

		flow_rule_match_ports_range(rule, &m);
		if (m.mask->tp_min.src)
			ppe_key_range(k, src, type, ntohs(m.key->tp_min.src),
				      ntohs(m.key->tp_max.src));
		if (m.mask->tp_min.dst)
			ppe_key_range(k, dst, type, ntohs(m.key->tp_min.dst),
				      ntohs(m.key->tp_max.dst));
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ICMP)) {
		struct flow_match_icmp m;

		flow_rule_match_icmp(rule, &m);
		ppe_key_behind(k, src, type, m.key->type << 8 | m.key->code,
			       m.mask->type << 8 | m.mask->code);
	}

	return 0;

refuse:
	NL_SET_ERR_MSG(extack,
		       "the switch compares ports of TCP and UDP and types of ICMP, for ip or ipv6");
	return -EOPNOTSUPP;
}

static void ppe_key_addrs(struct flow_rule *rule, struct ppe_key *k)
{
	u16 type = 0;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS)) {
		struct flow_match_eth_addrs m;

		flow_rule_match_eth_addrs(rule, &m);
		ppe_key_add(k, PPE_ACL_DST_MAC, ether_addr_to_u64(m.key->dst),
			    ether_addr_to_u64(m.mask->dst));
		ppe_key_add(k, PPE_ACL_SRC_MAC, ether_addr_to_u64(m.key->src),
			    ether_addr_to_u64(m.mask->src));
	}

	/* flower has room for either kind in one place, and says which it is. */
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL)) {
		struct flow_match_control m;

		flow_rule_match_control(rule, &m);
		type = m.key->addr_type;
	} else if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS)) {
		type = FLOW_DISSECTOR_KEY_IPV4_ADDRS;
	} else if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV6_ADDRS)) {
		type = FLOW_DISSECTOR_KEY_IPV6_ADDRS;
	}

	if (type == FLOW_DISSECTOR_KEY_IPV4_ADDRS) {
		struct flow_match_ipv4_addrs m;

		flow_rule_match_ipv4_addrs(rule, &m);
		ppe_key_add(k, PPE_ACL_SRC_IPV4,
			    FIELD_PREP(PPE_KEY_ADDR, ntohl(m.key->src)),
			    FIELD_PREP(PPE_KEY_ADDR, ntohl(m.mask->src)));
		ppe_key_add(k, PPE_ACL_DST_IPV4,
			    FIELD_PREP(PPE_KEY_ADDR, ntohl(m.key->dst)),
			    FIELD_PREP(PPE_KEY_ADDR, ntohl(m.mask->dst)));
	} else if (type == FLOW_DISSECTOR_KEY_IPV6_ADDRS) {
		struct flow_match_ipv6_addrs m;

		flow_rule_match_ipv6_addrs(rule, &m);
		ppe_key_ipv6(k, PPE_ACL_SRC_IPV6(0), &m.key->src, &m.mask->src);
		ppe_key_ipv6(k, PPE_ACL_DST_IPV6(0), &m.key->dst, &m.mask->dst);
	}
}

static int ppe_key_parse(struct flow_rule *rule, struct ppe_key *k,
			 struct netlink_ext_ack *extack)
{
	static const struct {
		enum flow_dissector_key_id id;
		int (*parse)(struct flow_rule *rule, struct ppe_key *k,
			     struct netlink_ext_ack *extack);
	} parts[] = {
		/* The protocol is what comes behind these tags, and may be one more. */
		{ FLOW_DISSECTOR_KEY_VLAN, ppe_key_vlan },
		{ FLOW_DISSECTOR_KEY_BASIC, ppe_key_basic },
		{ FLOW_DISSECTOR_KEY_CONTROL, ppe_key_control },
		{ FLOW_DISSECTOR_KEY_PPPOE, ppe_key_pppoe },
		{ FLOW_DISSECTOR_KEY_IP, ppe_key_ip },
		{ FLOW_DISSECTOR_KEY_TCP, ppe_key_tcp },
		{ FLOW_DISSECTOR_KEY_ARP, ppe_key_arp },
	};
	u64 known = BIT_ULL(FLOW_DISSECTOR_KEY_CVLAN) |
		    BIT_ULL(FLOW_DISSECTOR_KEY_ETH_ADDRS) |
		    BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) |
		    BIT_ULL(FLOW_DISSECTOR_KEY_IPV6_ADDRS) |
		    BIT_ULL(FLOW_DISSECTOR_KEY_PORTS) |
		    BIT_ULL(FLOW_DISSECTOR_KEY_PORTS_RANGE) |
		    BIT_ULL(FLOW_DISSECTOR_KEY_ICMP);
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(parts); i++)
		known |= BIT_ULL(parts[i].id);
	if (rule->match.dissector->used_keys & ~known) {
		NL_SET_ERR_MSG(extack, "the switch has no field for one of the keys");
		return -EOPNOTSUPP;
	}

	for (i = 0; i < ARRAY_SIZE(parts); i++) {
		if (!flow_rule_match_key(rule, parts[i].id))
			continue;
		ret = parts[i].parse(rule, k, extack);
		if (ret)
			return ret;
	}
	ppe_key_addrs(rule, k);
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS) ||
	    flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS_RANGE) ||
	    flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ICMP)) {
		ret = ppe_key_l4(rule, k, extack);
		if (ret)
			return ret;
	}
	/* The switch skips one S-tag and one C-tag behind it, no other pair. */
	if (k->tags == 2 && (k->proto || k->session) &&
	    (k->tpid[0] != ETH_P_8021AD || k->tpid[1] != ETH_P_8021Q)) {
		NL_SET_ERR_MSG(extack, "the switch finds a protocol behind an 802.1ad and an 802.1Q tag only");
		return -EOPNOTSUPP;
	}
	ppe_key_finish(k);

	return 0;
}

/* Actions */

static int ppe_do_dest(struct ppe_acl_action *a, u8 cmd, u8 ports,
		       struct netlink_ext_ack *extack)
{
	if (a->dest_en) {
		NL_SET_ERR_MSG(extack, "a frame has one destination");
		return -EOPNOTSUPP;
	}
	a->dest_en = 1;
	a->fwd_cmd = cmd;
	if (ports) {
		a->dest_type = PPE_DST_PORTMAP;
		a->dest = ports;
	}

	return 0;
}

/* The host's rings have queues of their own, one after the other. */
static int ppe_do_ring(struct ppe *ppe, struct ppe_acl_action *a, u32 ring,
		       struct netlink_ext_ack *extack)
{
	if (ring >= PPE_RX_RINGS) {
		NL_SET_ERR_MSG(extack, "there is no such receive queue");
		return -EOPNOTSUPP;
	}
	a->queue_en = 1;
	a->queue = ppe->host.set.first + ring;

	return ppe_do_dest(a, PPE_CMD_TO_CPU, 0, extack);
}

/* The tag at one place of a frame, for the table that changes tags on arrival */
struct ppe_tag_match {
	u8 fmt;
	u8 vid_en;
	u16 vid;
	u8 pcp_en;
	u8 pcp;
};

static bool ppe_tag_match(const struct ppe_key *k, unsigned int i,
			  struct ppe_tag_match *m)
{
	u16 vid = k->tci_mask[i] & VLAN_VID_MASK;
	u16 pcp = k->tci_mask[i] & VLAN_PRIO_MASK;

	*m = (struct ppe_tag_match) { .fmt = PPE_FMT_TAGGED | PPE_FMT_PRIO_TAGGED };
	if (vid) {
		m->vid = k->tci[i] & VLAN_VID_MASK;
		m->vid_en = m->vid > 0;
		m->fmt = m->vid ? PPE_FMT_TAGGED : PPE_FMT_PRIO_TAGGED;
	}
	if (pcp) {
		m->pcp_en = 1;
		m->pcp = FIELD_GET(VLAN_PRIO_MASK, k->tci[i]);
	}

	return (!vid || vid == VLAN_VID_MASK) &&
	       (!pcp || pcp == VLAN_PRIO_MASK) &&
	       !(k->tci_mask[i] & VLAN_CFI_MASK);
}

/* Write a rule as that table compares it, if it can. */
static bool ppe_key_retag(const struct ppe_key *k, struct ppe_xlt_rule *from)
{
	u16 proto = k->session ? ETH_P_PPP_SES : k->proto;
	struct ppe_tag_match s = { .fmt = PPE_FMT_UNTAGGED };
	struct ppe_tag_match c = { .fmt = PPE_FMT_UNTAGGED };
	unsigned int i = 0;

	if (!k->plain)
		return false;
	if (i < k->tags && k->tpid[i] == ETH_P_8021AD) {
		if (!ppe_tag_match(k, i++, &s))
			return false;
		if (!proto)
			c.fmt = PPE_FMT_ANY;
	}
	if (i < k->tags && k->tpid[i] == ETH_P_8021Q &&
	    !ppe_tag_match(k, i++, &c))
		return false;

	*from = (struct ppe_xlt_rule) {
		.valid = 1,
		.s_fmt = s.fmt,
		.s_vid_en = s.vid_en,
		.s_vid = s.vid,
		.s_pcp_en = s.pcp_en,
		.s_pcp = s.pcp,
		.c_fmt = c.fmt,
		.c_vid_en = c.vid_en,
		.c_vid = c.vid,
		.c_pcp_en = c.pcp_en,
		.c_pcp = c.pcp,
		.proto_en = proto > 0,
		.proto = proto,
	};

	return i == k->tags;
}

/*
 * A frame that goes straight to a port leaves as it came, but for what the rule
 * changes. The tag of a VLAN interface has been taken off by then: it is put on
 * again, or left on by the port if the rule does not say which it is.
 */
static void ppe_do_as_is(struct ppe_rule *r, const struct ppe_key *k)
{
	struct ppe_acl_action *a = &r->action;
	u16 vid = ppe_key_vid(k);

	a->service_en = 1;
	a->service = PPE_SERVICE_PORT_TX;
	if (ppe_key_untagged(k) || (k->tags && k->tpid[0] != ETH_P_8021Q))
		return;

	if (vid) {
		a->c_vid_en = 1;
		a->c_fmt = 1;
		a->c_vid = vid;
	} else {
		r->keep_tags = true;
	}
}

static void ppe_do_tag(struct ppe_acl_action *a, bool stag, bool on, u16 vid,
		       bool pcp_en, u8 pcp)
{
	if (stag) {
		a->s_vid_en = 1;
		a->s_fmt = on;
		a->s_vid = vid;
		a->s_pcp_en = pcp_en;
		a->s_pcp = pcp;
	} else {
		a->c_vid_en = 1;
		a->c_fmt = on;
		a->c_vid = vid;
		a->c_pcp_en = pcp_en;
		a->c_pcp = pcp;
	}
}

/*
 * The classifier can change a tag, but by then the frame is in a VLAN and stays
 * there. For a frame that goes on through the switch the tag changes before that. tc
 * leaves the priority of a tag alone if it has none to write, but does not say so: 0
 * is taken for that.
 */
static int ppe_do_vlan(struct ppe_rule *r, const struct ppe_key *k,
		       const struct flow_action_entry *e,
		       struct netlink_ext_ack *extack)
{
	bool push = e->id == FLOW_ACTION_VLAN_PUSH;
	bool pop = e->id == FLOW_ACTION_VLAN_POP;
	u16 tpid = pop ? k->tpid[0] : ntohs(e->vlan.proto);
	struct ppe_acl_action *a = &r->action;
	bool pcp_en = push || (!pop && e->vlan.prio);
	struct ppe_retag *t = &r->retag;
	bool stag = tpid == ETH_P_8021AD;
	u16 vid = pop ? 0 : e->vlan.vid;
	u8 pcp = pop ? 0 : e->vlan.prio;
	bool can;

	if (push)
		can = ppe_key_untagged(k) ||
		      (stag && k->tags == 1 && k->tpid[0] == ETH_P_8021Q);
	else
		can = k->tags && k->tpid[0] == tpid;
	if (!can || (!stag && tpid != ETH_P_8021Q)) {
		NL_SET_ERR_MSG(extack,
			       "the switch adds a tag to a frame without, and changes the one that the rule names");
		return -EOPNOTSUPP;
	}

	if (a->dest_type == PPE_DST_PORTMAP) {
		ppe_do_tag(a, stag, !pop, vid, pcp_en, pcp);
		return 0;
	}

	/* Which tag has the frame then? */
	t->stag = stag && !pop;
	t->vid = vid;
	if (pop && stag) {
		if (k->tags == 2)
			t->vid = k->tci[1] & k->tci_mask[1] & VLAN_VID_MASK;
		can = k->tags == 2 ? t->vid : k->proto || k->session;
	}
	if (can && ppe_key_retag(k, &t->from)) {
		u8 cmd = pop ? PPE_XLT_VID_DEL : PPE_XLT_VID_SET;

		if (stag)
			t->to = (struct ppe_xlt_action) {
				.s_vid_cmd = cmd,
				.s_vid = vid,
				.s_pcp_en = pcp_en,
				.s_pcp = pcp,
			};
		else
			t->to = (struct ppe_xlt_action) {
				.c_vid_cmd = cmd,
				.c_vid = vid,
				.c_pcp_en = pcp_en,
				.c_pcp = pcp,
			};
		t->port = r->port;
		r->retags = true;
		return 0;
	}
	if (e->id == FLOW_ACTION_VLAN_MANGLE && vid && vid == ppe_key_vid(k)) {
		ppe_do_tag(a, stag, true, vid, pcp_en, pcp);
		return 0;
	}

	NL_SET_ERR_MSG(extack,
		       "a rule that moves frames to another VLAN can only compare their tags and protocol");
	return -EOPNOTSUPP;
}

/* A new TOS. The kernel says which bits of the header's first word stay. */
static int ppe_do_tos(struct ppe *ppe, struct ppe_rule *r,
		      const struct flow_action_entry *e, u16 family,
		      struct netlink_ext_ack *extack)
{
	u32 stay = ntohl((__force __be32)e->mangle.mask);
	u32 val = ntohl((__force __be32)e->mangle.val);
	unsigned int shift;
	u8 bits;

	if (family == ETH_P_IP &&
	    e->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_IP4)
		shift = 16;
	else if (family == ETH_P_IPV6 &&
		 e->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_IP6)
		shift = 20;
	else
		goto refuse;

	bits = ~stay >> shift;
	if (e->mangle.offset || ~stay != (u32)bits << shift || val & stay ||
	    (bits != 0xff && bits != (u8)~INET_ECN_MASK))
		goto refuse;

	r->action.tos_en = 1;
	r->action.tos = val >> shift;
	r->tos = val >> shift;
	r->tos_en = bits != 0xff;
	/* A rule that writes the TOS decides the priority too. */
	if (!r->action.prio_en) {
		r->action.prio_en = 1;
		r->action.prio = ppe_dscp_prio(ppe, r->tos >> 2);
		r->tos_prio = true;
	}

	return 0;

refuse:
	NL_SET_ERR_MSG(extack, "the switch writes the DSCP of the IP version that the rule is for");
	return -EOPNOTSUPP;
}

/* The meter that rules have for an action of the kernel, or -1 */
static int ppe_police_meter(const struct ppe *ppe, u32 police)
{
	const struct ppe_rule *r;

	list_for_each_entry(r, &ppe->rules->list, list)
		if (r->meter >= 0 && r->police == police)
			return r->meter;

	return -1;
}

/* The meter counts frames of any size, where that of tc drops those above its MTU. */
static int ppe_do_police(struct ppe *ppe, struct ppe_rule *r,
			 const struct flow_action *action,
			 const struct flow_action_entry *e,
			 struct netlink_ext_ack *extack)
{
	const struct flow_action_police *p = &e->police;
	bool packets = p->rate_pkt_ps;
	struct ppe_acl_meter m = { .enable = 1, .mode = 1, .packets = packets };
	u64 rate = packets ? p->rate_pkt_ps * PPE_METER_PACKET :
			     p->rate_bytes_ps;
	u64 burst = packets ? p->burst_pkt * PPE_METER_PACKET : p->burst;
	struct ppe_bucket b;
	int meter;

	if (!rate || p->rate_pkt_ps > U32_MAX || p->burst_pkt > U32_MAX ||
	    (packets && p->rate_bytes_ps) || p->peakrate_bytes_ps ||
	    p->avrate || p->overhead || p->mtu < ppe->ports[r->port]->mtu + VLAN_ETH_HLEN ||
	    p->exceed.act_id != FLOW_ACTION_DROP ||
	    (p->notexceed.act_id != FLOW_ACTION_PIPE &&
	     (p->notexceed.act_id != FLOW_ACTION_ACCEPT ||
	      !flow_action_is_last_entry(action, e)))) {
		NL_SET_ERR_MSG(extack,
			       "a meter of the switch has one rate and drops what is above");
		return -EOPNOTSUPP;
	}
	if (r->meter >= 0) {
		NL_SET_ERR_MSG(extack, "a rule has one meter");
		return -EOPNOTSUPP;
	}
	if (rate > U64_MAX / BITS_PER_BYTE || burst > U32_MAX ||
	    ppe_bucket(ppe, PPE_BUCKET_METER, rate * BITS_PER_BYTE, burst, &b)) {
		NL_SET_ERR_MSG(extack, "the meters have no such rate or burst");
		return -EOPNOTSUPP;
	}

	m.unit = b.unit;
	m.cir = b.rate;
	m.cbs = b.burst;
	meter = ppe_police_meter(ppe, e->hw_index);
	if (meter < 0) {
		meter = ppe_res_get(ppe, PPE_RES_METER, 1, 1, "tc");
		if (meter < 0)
			return meter;
		ppe_acl_meter_clear(ppe, meter);
		ppe_tbl_clear(ppe, PPE_TBL_ACL_METER_CREDIT, meter);
	}
	r->meter = meter;
	r->police = e->hw_index;
	r->seen.drops = ppe_acl_metered(ppe, meter, PPE_METER_RED);
	ppe_entry_set(ppe, ACL_METER, meter, acl_meter, &m);
	r->action.meter_en = 1;
	r->action.meter = meter;

	return 0;
}

static struct ppe_port *ppe_rule_port(struct ppe *ppe,
				      const struct net_device *dev)
{
	struct ppe_port *port;

	if (!ppe_port_check(dev))
		return NULL;
	port = netdev_priv(dev);

	return port->ppe == ppe ? port : NULL;
}

static int ppe_do_mirror(struct ppe *ppe, struct ppe_rule *r,
			 const struct net_device *dev,
			 struct netlink_ext_ack *extack)
{
	struct ppe_port *to = ppe_rule_port(ppe, dev);
	int ret;

	if (!to) {
		NL_SET_ERR_MSG(extack, "the switch copies to another of its ports");
		return -EOPNOTSUPP;
	}
	ret = ppe_mirror_get(ppe, r, to->id, extack);
	if (!ret)
		r->action.mirror = 1;

	return ret;
}

static int ppe_do_sample(struct ppe *ppe, struct ppe_rule *r,
			 const struct flow_action_entry *e,
			 struct netlink_ext_ack *extack)
{
	struct ppe_sampler *s;
	int ret;

	if (r->meter >= 0) {
		NL_SET_ERR_MSG(extack, "the switch takes no samples behind a meter");
		return -EOPNOTSUPP;
	}
	ret = ppe_mirror_get(ppe, r, PPE_PORT_CPU, extack);
	if (ret)
		return ret;
	s = ppe_sample_new(netdev_priv(ppe->ports[r->port]), r->out, e, extack);
	if (IS_ERR(s))
		return PTR_ERR(s);
	r->sampler = s;

	return 0;
}

static int ppe_rule_actions(struct ppe *ppe, struct ppe_rule *r,
			    const struct flow_action *action,
			    const struct ppe_key *key,
			    struct netlink_ext_ack *extack)
{
	const struct flow_action_entry *e, *tag = NULL;
	struct ppe_acl_action *a = &r->action;
	struct ppe_port *to;
	unsigned int i;
	int ret = 0;

	flow_action_for_each(i, e, action) {
		switch (e->id) {
		case FLOW_ACTION_ACCEPT:
			ret = ppe_do_dest(a, PPE_CMD_FORWARD, 0, extack);
			break;
		case FLOW_ACTION_DROP:
			ret = ppe_do_dest(a, PPE_CMD_DROP, 0, extack);
			break;
		case FLOW_ACTION_TRAP:
			ret = ppe_do_dest(a, PPE_CMD_TO_CPU, 0, extack);
			break;
		case FLOW_ACTION_REDIRECT:
			to = ppe_rule_port(ppe, e->dev);
			if (!to) {
				NL_SET_ERR_MSG(extack, "the switch sends to its own ports");
				return -EOPNOTSUPP;
			}
			ret = ppe_do_dest(a, PPE_CMD_FORWARD, BIT(to->id),
					  extack);
			break;
		case FLOW_ACTION_MIRRED:
			ret = ppe_do_mirror(ppe, r, e->dev, extack);
			break;
		case FLOW_ACTION_PRIORITY:
			if (e->priority > TC_PRIO_MAX) {
				NL_SET_ERR_MSG(extack, "a class of a qdisc is no priority");
				return -EOPNOTSUPP;
			}
			a->prio_en = 1;
			a->prio = ppe_kernel_prio(e->priority);
			r->tos_prio = false;
			break;
		case FLOW_ACTION_RX_QUEUE_MAPPING:
			ret = ppe_do_ring(ppe, a, e->rx_queue, extack);
			break;
		case FLOW_ACTION_QUEUE:
			ret = e->queue.vf || e->queue.ctx ? -EOPNOTSUPP :
			      ppe_do_ring(ppe, a, e->queue.index, extack);
			break;
		case FLOW_ACTION_VLAN_POP:
		case FLOW_ACTION_VLAN_PUSH:
		case FLOW_ACTION_VLAN_MANGLE:
			if (tag) {
				NL_SET_ERR_MSG(extack, "the switch changes one tag");
				return -EOPNOTSUPP;
			}
			tag = e;
			break;
		case FLOW_ACTION_MANGLE:
			ret = ppe_do_tos(ppe, r, e, key->family,
					 extack);
			break;
		case FLOW_ACTION_CSUM:
			/* The switch does that by itself. */
			break;
		case FLOW_ACTION_POLICE:
			ret = ppe_do_police(ppe, r, action, e, extack);
			break;
		case FLOW_ACTION_SAMPLE:
			ret = ppe_do_sample(ppe, r, e, extack);
			break;
		default:
			NL_SET_ERR_MSG(extack, "the switch has no such action");
			return -EOPNOTSUPP;
		}
		if (ret)
			return ret;
	}
	if (a->dest_en && a->fwd_cmd == PPE_CMD_TO_CPU && (tag || a->tos_en)) {
		NL_SET_ERR_MSG(extack, "the host gets a frame as it came");
		return -EOPNOTSUPP;
	}
	if (a->dest_type == PPE_DST_PORTMAP)
		ppe_do_as_is(r, key);
	if (tag && a->fwd_cmd != PPE_CMD_DROP)
		return ppe_do_vlan(r, key, tag, extack);

	return 0;
}

/* Counters */

static struct ppe_rule_count ppe_rule_read(struct ppe *ppe,
					   const struct ppe_rule *r)
{
	struct ppe_rule_count now = {};
	u32 w[PPE_TBL_MAX_WORDS];
	unsigned int i;

	if (r->out) {
		struct rtnl_link_stats64 s = {};

		ppe_port_stats64(ppe->ports[r->port], &s);
		now.bytes = s.tx_bytes;
		now.packets = s.tx_packets;
	}
	for (i = 0; i < r->copies; i++) {
		ppe_tbl_read(ppe, PPE_TBL_ACL_CNT, r->at[i], w);
		now.packets += w[0];
		now.bytes += w[1] | (u64)(w[2] & 0xff) << 32;
	}
	if (r->meter >= 0)
		now.drops = ppe_acl_metered(ppe, r->meter, PPE_METER_RED);

	return now;
}

static void ppe_rule_look(struct ppe *ppe, struct ppe_rule *r)
{
	const struct ppe_rule_count now = ppe_rule_read(ppe, r);
	struct ppe_rule *other;

	r->fresh.bytes += (now.bytes - r->seen.bytes) & GENMASK_ULL(39, 0);
	r->fresh.packets += (u32)(now.packets - r->seen.packets);
	r->fresh.drops += (u32)(now.drops - r->seen.drops);
	r->seen = now;
	/* Rules that share a meter count for one action: only the first one has it. */
	if (r->meter >= 0)
		list_for_each_entry(other, &ppe->rules->list, list)
			if (other->meter == r->meter)
				other->seen.drops = now.drops;
}

/* DCB has changed the priority of a DSCP, and there are rules that write it. */
void ppe_rule_dscp_prio(struct ppe *ppe, u8 dscp)
{
	struct ppe_acl_action a;
	struct ppe_rule *r;
	unsigned int i;

	list_for_each_entry(r, &ppe->rules->list, list) {
		if (!r->tos_prio || r->tos >> 2 != dscp)
			continue;
		r->action.prio = ppe_dscp_prio(ppe, dscp);
		for (i = 0; i < r->copies; i++) {
			ppe_entry_get(ppe, ACL_ACTION, r->at[i], acl_action, &a);
			a.prio = r->action.prio;
			ppe_acl_act(ppe, r->at[i], &a);
		}
	}
}

/* Look at all counters before they wrap. */
void ppe_rule_fold(struct ppe *ppe)
{
	struct ppe_rule *r;

	guard(mutex)(&ppe->rules->lock);
	list_for_each_entry(r, &ppe->rules->list, list)
		ppe_rule_look(ppe, r);
}

/* Rules */

/* Tell the ports what is to happen to tags. */
static int ppe_rules_retag(struct ppe *ppe)
{
	struct ppe_rules *rules = ppe->rules;
	const struct ppe_rule *r;
	unsigned int n = 0;
	u8 keep = 0;

	list_for_each_entry(r, &rules->list, list) {
		if (r->keep_tags)
			keep |= BIT(r->port);
		if (!r->retags)
			continue;
		if (n == ARRAY_SIZE(rules->retags))
			return -ENOSPC;
		rules->retags[n++] = r->retag;
	}

	return ppe_l2_retag(ppe, rules->retags, n, keep);
}

static void ppe_rule_free(struct ppe *ppe, struct ppe_rule *r)
{
	unsigned int i;

	if (r->sampler)
		ppe_sample_end(r->sampler);
	for (i = 0; i < r->copies; i++) {
		ppe_acl_clear(ppe, r->at[i], r->n);
		ppe_rule_unplace(ppe, r->at[i], r->n);
	}
	if (r->out)
		ppe_reg_update(ppe, PPE_TBL_PORT_MIRROR, r->port,
			       PPE_PORT_MIRROR_OUT, 0);
	if (r->mirror)
		ppe_mirror_put(ppe, r->out);
	if (r->meter >= 0 && ppe_police_meter(ppe, r->police) < 0) {
		ppe_acl_meter_clear(ppe, r->meter);
		ppe_res_put(ppe, PPE_RES_METER, r->meter, 1);
	}
	kfree(r->fs);
	kfree(r);
}

static void ppe_rule_list(struct ppe *ppe, struct ppe_rule *r,
			  struct ppe_rule *next)
{
	guard(mutex)(&ppe->rules->lock);
	list_add_tail(&r->list, &next->list);
}

static void ppe_rule_del(struct ppe *ppe, struct ppe_rule *r)
{
	scoped_guard(mutex, &ppe->rules->lock)
		list_del(&r->list);
	if (r->retags || r->keep_tags)
		ppe_rules_retag(ppe);
	ppe_rule_free(ppe, r);
	ppe_rules_order(ppe);
}

/*
 * Tags change before the classifier sees the frame. If a rule in front of the one that
 * changes them takes the same frames, that would be too late.
 */
static bool ppe_rule_too_late(const struct ppe_rule *first,
			      const struct ppe_rule *second)
{
	u16 tci = (first->tci ^ second->tci) & first->tci_mask &
		  second->tci_mask;

	return second->retags && !first->retags &&
	       first->port == second->port && !first->out &&
	       first->action.fwd_cmd != PPE_CMD_DROP && !tci &&
	       (!first->outer || !second->outer ||
		first->outer == second->outer);
}

static int ppe_rule_order_check(struct ppe *ppe, const struct ppe_rule *r,
				struct netlink_ext_ack *extack)
{
	const struct ppe_rule *other;

	list_for_each_entry(other, &ppe->rules->list, list)
		if (other->pref > r->pref ? ppe_rule_too_late(r, other) :
					    ppe_rule_too_late(other, r)) {
			NL_SET_ERR_MSG(extack,
				       "a rule that moves frames to another VLAN has to come before others for the same frames");
			return -EOPNOTSUPP;
		}

	return 0;
}

static struct ppe_rule *ppe_rule_new(const struct ppe_port *port, u32 pref,
				     unsigned long cookie)
{
	struct ppe_rule *r = kzalloc_obj(*r);

	if (!r)
		return NULL;
	r->port = port->id;
	r->pref = pref;
	r->cookie = cookie;
	r->meter = -1;

	return r;
}

/* tc has a cookie for a rule, ethtool a place. */
static struct ppe_rule *ppe_rule_find(const struct ppe_port *port, u32 pref,
				      unsigned long cookie)
{
	struct ppe_rule *r;

	list_for_each_entry(r, &port->ppe->rules->list, list)
		if (r->port == port->id && r->cookie == cookie &&
		    (cookie || r->pref == pref))
			return r;

	return NULL;
}

static struct ppe_rule *ppe_rule_add(struct ppe_port *port, struct ppe_key *key,
				     const struct flow_action *action, u32 pref,
				     unsigned long cookie,
				     struct netlink_ext_ack *extack)
{
	struct ppe *ppe = port->ppe;
	struct ppe_rule *r, *next;
	int ret;

	r = ppe_rule_new(port, pref, cookie);
	if (!r)
		return ERR_PTR(-ENOMEM);
	ret = ppe_rule_actions(ppe, r, action, key, extack);
	if (ret)
		goto err;
	r->outer = key->tags ? key->tpid[0] :
		   !key->exact ? 0 : key->session ? ETH_P_PPP_SES : key->proto;
	r->tci = key->tci[0];
	r->tci_mask = key->tci_mask[0];
	ret = ppe_rule_order_check(ppe, r, extack);
	if (ret)
		goto err;
	if (r->tos_en)
		ppe_key_entry(key, PPE_ACL_IP);
	ret = ppe_key_arrange(r, key);
	if (ret)
		goto room;

	list_for_each_entry(next, &ppe->rules->list, list)
		if (next->pref > pref)
			break;
	ppe_rule_list(ppe, r, next);
	ppe_rules_order(ppe);
	scoped_guard(mutex, &ppe->rules->lock)
		ret = ppe_rule_write(ppe, r);
	if (!ret && (r->retags || r->keep_tags))
		ret = ppe_rules_retag(ppe);
	if (!ret) {
		if (r->sampler)
			ppe_sample_start(r->sampler, r->at, r->copies);
		return r;
	}

	NL_SET_ERR_MSG(extack, "the switch has no room for the rule");
	ppe_rule_del(ppe, r);

	return ERR_PTR(ret);

room:
	NL_SET_ERR_MSG(extack, "the rule compares more than the switch can");
err:
	ppe_rule_free(ppe, r);

	return ERR_PTR(ret);
}

/* Copies of all that leaves by a port are not the classifier's work. */
static struct ppe_rule *ppe_rule_add_out(struct ppe_port *port,
					 const struct tc_cls_matchall_offload *f)
{
	struct netlink_ext_ack *extack = f->common.extack;
	const struct flow_action_entry *e = &f->rule->action.entries[0];
	struct ppe *ppe = port->ppe;
	struct ppe_port *to = NULL;
	struct ppe_rule *r;
	int ret;

	if (f->common.protocol != htons(ETH_P_ALL) ||
	    !flow_offload_has_one_action(&f->rule->action) ||
	    (e->id != FLOW_ACTION_MIRRED && e->id != FLOW_ACTION_SAMPLE)) {
		NL_SET_ERR_MSG(extack,
			       "all that the switch does with frames that leave is to copy them");
		return ERR_PTR(-EOPNOTSUPP);
	}
	if (e->id == FLOW_ACTION_MIRRED) {
		to = ppe_rule_port(ppe, e->dev);
		if (!to || to == port) {
			NL_SET_ERR_MSG(extack,
				       "the switch copies to another of its ports");
			return ERR_PTR(-EOPNOTSUPP);
		}
	}
	list_for_each_entry(r, &ppe->rules->list, list)
		if (r->out && r->port == port->id) {
			NL_SET_ERR_MSG(extack, "the port has a copy already");
			return ERR_PTR(-EBUSY);
		}

	r = ppe_rule_new(port, 0, f->cookie);
	if (!r)
		return ERR_PTR(-ENOMEM);
	r->out = true;
	if (to)
		ret = ppe_mirror_get(ppe, r, to->id, extack);
	else
		ret = ppe_do_sample(ppe, r, e, extack);
	if (ret) {
		ppe_rule_free(ppe, r);
		return ERR_PTR(ret);
	}
	r->seen = ppe_rule_read(ppe, r);
	ppe_rule_list(ppe, r, list_first_entry(&ppe->rules->list,
					       struct ppe_rule, list));
	ppe_rules_order(ppe);
	if (r->sampler)
		ppe_sample_start(r->sampler, NULL, 0);
	else
		ppe_reg_update(ppe, PPE_TBL_PORT_MIRROR, port->id,
			       PPE_PORT_MIRROR_OUT, PPE_PORT_MIRROR_OUT);

	return r;
}

static void ppe_rule_stats(struct ppe *ppe, struct ppe_rule *r,
			   struct flow_stats *stats)
{
	guard(mutex)(&ppe->rules->lock);
	ppe_rule_look(ppe, r);
	flow_stats_update(stats, r->fresh.bytes, r->fresh.packets,
			  r->fresh.drops, r->fresh.packets ? jiffies : 0,
			  FLOW_ACTION_HW_STATS_IMMEDIATE);
	r->fresh = (struct ppe_rule_count) {};
}

/**
 * ppe_rule_flower() - do what tc flower asks for
 * @port: port that the frames arrive at
 * @f: the request
 *
 * Return: 0 or an error, with which the kernel carries out the rule.
 */
int ppe_rule_flower(struct ppe_port *port, struct flow_cls_offload *f)
{
	struct ppe_rule *r = ppe_rule_find(port, 0, f->cookie);
	struct ppe_key key = { .exact = true };
	struct flow_rule *rule;
	int ret;

	switch (f->command) {
	case FLOW_CLS_REPLACE:
		if (r)
			ppe_rule_del(port->ppe, r);
		rule = flow_cls_offload_flow_rule(f);
		if (!flow_action_basic_hw_stats_check(&rule->action,
						      f->common.extack))
			return -EOPNOTSUPP;
		ret = ppe_key_parse(rule, &key, f->common.extack);
		if (ret)
			return ret;
		/* tc looks at the protocol before it looks at the keys. */
		if (f->common.protocol != htons(ETH_P_ALL) &&
		    f->common.protocol != htons(ppe_key_outer(&key))) {
			NL_SET_ERR_MSG(f->common.extack,
				       "the keys do not name the rule's protocol");
			return -EOPNOTSUPP;
		}
		r = ppe_rule_add(port, &key, &rule->action, f->common.prio,
				 f->cookie, f->common.extack);
		return PTR_ERR_OR_ZERO(r);
	case FLOW_CLS_DESTROY:
		if (!r)
			return -ENOENT;
		ppe_rule_del(port->ppe, r);
		return 0;
	case FLOW_CLS_STATS:
		if (!r)
			return -ENOENT;
		ppe_rule_stats(port->ppe, r, &f->stats);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/**
 * ppe_rule_classes() - ports with rules that decide about the priority of frames
 * @ppe: the packet engine
 *
 * Return: a bit for each
 */
u8 ppe_rule_classes(const struct ppe *ppe)
{
	const struct ppe_rule *r;
	u8 ports = 0;

	list_for_each_entry(r, &ppe->rules->list, list)
		if (r->action.prio_en)
			ports |= BIT(r->port);

	return ports;
}

/**
 * ppe_rule_matchall() - the same for all frames, or for all of a protocol
 * @port: port that the frames arrive at, or leave by
 * @f: the request
 * @out: they leave
 *
 * Return: 0 or an error, with which the kernel carries out the rule.
 */
int ppe_rule_matchall(struct ppe_port *port, struct tc_cls_matchall_offload *f,
		      bool out)
{
	struct ppe_rule *r = ppe_rule_find(port, 0, f->cookie);
	struct ppe_key key = { .exact = true };
	int ret;

	switch (f->command) {
	case TC_CLSMATCHALL_REPLACE:
		if (r)
			ppe_rule_del(port->ppe, r);
		if (!flow_action_basic_hw_stats_check(&f->rule->action,
						      f->common.extack))
			return -EOPNOTSUPP;
		if (out)
			return PTR_ERR_OR_ZERO(ppe_rule_add_out(port, f));
		ret = ppe_key_proto(&key, ntohs(f->common.protocol),
				    f->common.extack);
		if (ret)
			return ret;
		ppe_key_finish(&key);
		r = ppe_rule_add(port, &key, &f->rule->action, f->common.prio,
				 f->cookie, f->common.extack);
		return PTR_ERR_OR_ZERO(r);
	case TC_CLSMATCHALL_DESTROY:
		if (!r)
			return -ENOENT;
		ppe_rule_del(port->ppe, r);
		return 0;
	case TC_CLSMATCHALL_STATS:
		if (!r)
			return -ENOENT;
		ppe_rule_stats(port->ppe, r, &f->stats);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/* Does the port have a rule of tc in the switch? */
bool ppe_rule_any(const struct ppe_port *port)
{
	const struct ppe_rule *r;

	list_for_each_entry(r, &port->ppe->rules->list, list)
		if (r->port == port->id && r->cookie)
			return true;

	return false;
}

/* ethtool */

static int ppe_rxnfc_add(struct ppe_port *port,
			 const struct ethtool_rx_flow_spec *fs)
{
	struct ethtool_rx_flow_spec_input input = { .fs = fs };
	const u32 pref = PPE_RULE_LOC | fs->location;
	struct ethtool_rx_flow_spec *copy;
	struct ethtool_rx_flow_rule *flow;
	struct ppe_rule *r, *old;
	struct ppe_key key = {};
	int ret;

	if (fs->location >= PPE_RULE_LOCS || fs->flow_type & FLOW_RSS ||
	    fs->ring_cookie == RX_CLS_FLOW_WAKE)
		return -EINVAL;
	/* Bytes at a place of the user's choice */
	if (fs->flow_type & FLOW_EXT && (fs->m_ext.data[0] || fs->m_ext.data[1]))
		return -EOPNOTSUPP;

	flow = ethtool_rx_flow_rule_create(&input);
	if (IS_ERR(flow))
		return PTR_ERR(flow);
	ret = ppe_key_parse(flow->rule, &key, NULL);
	if (ret)
		goto out;
	copy = kmemdup(fs, sizeof(*fs), GFP_KERNEL);
	if (!copy) {
		ret = -ENOMEM;
		goto out;
	}

	old = ppe_rule_find(port, pref, 0);
	r = ppe_rule_add(port, &key, &flow->rule->action, pref, 0, NULL);
	if (IS_ERR(r)) {
		kfree(copy);
		ret = PTR_ERR(r);
	} else {
		r->fs = copy;
		if (old)
			ppe_rule_del(port->ppe, old);
	}
out:
	ethtool_rx_flow_rule_destroy(flow);

	return ret;
}

int ppe_rule_set_rxnfc(struct ppe_port *port, const struct ethtool_rxnfc *nfc)
{
	struct ppe_rule *r;

	switch (nfc->cmd) {
	case ETHTOOL_SRXCLSRLINS:
		return ppe_rxnfc_add(port, &nfc->fs);
	case ETHTOOL_SRXCLSRLDEL:
		r = ppe_rule_find(port, PPE_RULE_LOC | nfc->fs.location, 0);
		if (!r)
			return -ENOENT;
		ppe_rule_del(port->ppe, r);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

int ppe_rule_get_rxnfc(struct ppe_port *port, struct ethtool_rxnfc *nfc,
		       u32 *locs)
{
	const struct ppe_rule *r;
	unsigned int n = 0;

	switch (nfc->cmd) {
	case ETHTOOL_GRXCLSRULE:
		r = ppe_rule_find(port, PPE_RULE_LOC | nfc->fs.location, 0);
		if (!r)
			return -ENOENT;
		nfc->fs = *r->fs;
		return 0;
	case ETHTOOL_GRXCLSRLCNT:
	case ETHTOOL_GRXCLSRLALL:
		list_for_each_entry(r, &port->ppe->rules->list, list) {
			if (r->port != port->id || !r->fs)
				continue;
			if (nfc->cmd == ETHTOOL_GRXCLSRLALL) {
				if (n == nfc->rule_cnt)
					return -EMSGSIZE;
				locs[n] = r->fs->location;
			}
			n++;
		}
		nfc->rule_cnt = n;
		nfc->data = PPE_RULE_LOCS;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

int ppe_rule_init(struct ppe *ppe)
{
	unsigned int i;

	/* For frames that are not IP, for IPv4 and for IPv6 */
	for (i = 0; i < ppe->tbl[PPE_TBL_ACL_UDF].count; i++)
		ppe_reg_set(ppe, PPE_TBL_ACL_UDF, i,
			    FIELD_PREP(PPE_UDF_AT, PPE_KEY_BEHIND_MAC / 2 +
					       i % PPE_KEY_PAIRS));

	ppe->rules = devm_kzalloc(ppe->dev, sizeof(*ppe->rules), GFP_KERNEL);
	if (!ppe->rules)
		return -ENOMEM;
	INIT_LIST_HEAD(&ppe->rules->list);
	for (i = 0; i < ARRAY_SIZE(ppe->sampling); i++)
		spin_lock_init(&ppe->sampling[i].lock);

	return devm_mutex_init(ppe->dev, &ppe->rules->lock);
}

/* The ports are gone. tc has taken its rules back, ethtool has not. */
void ppe_rule_exit(struct ppe *ppe)
{
	struct ppe_rule *r, *next;

	list_for_each_entry_safe(r, next, &ppe->rules->list, list) {
		list_del(&r->list);
		ppe_rule_free(ppe, r);
	}
}
