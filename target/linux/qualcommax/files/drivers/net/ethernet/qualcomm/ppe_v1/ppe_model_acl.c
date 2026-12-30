// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The classifier. Its fields are those of the structures ADPT_HPPE_ACL_*_RULE in
 * Qualcomm's switch driver (qca-ssdk, adpt_hppe_acl.c), as are the chains
 * (s_acl_entries there). What a frame does not have a field for has no value here
 * either: a rule whose answer depends on such a field is an error.
 */

#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/if_pppox.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/ppp_defs.h>
#include <linux/unaligned.h>
#include <net/dsfield.h>
#include <net/ip.h>
#include <net/ipv6.h>

#include "ppe_model.h"

#define PPE_MODEL_ACL_DMAC	0
#define PPE_MODEL_ACL_SMAC	1
#define PPE_MODEL_ACL_VLAN	2
#define PPE_MODEL_ACL_L2	3
#define PPE_MODEL_ACL_DIP	4
#define PPE_MODEL_ACL_SIP	5
#define PPE_MODEL_ACL_DIP6	6
#define PPE_MODEL_ACL_SIP6	9
#define PPE_MODEL_ACL_IP	12
#define PPE_MODEL_ACL_UDF	13
#define PPE_MODEL_ACL_TYPES	15
#define PPE_MODEL_ACL_PER_LIST	8

/* Seen on an IPQ8074: what the switch takes the header behind IP for */
#define PPE_MODEL_L4_TCP	0
#define PPE_MODEL_L4_UDP	1
#define PPE_MODEL_L4_OTHER	2
#define PPE_MODEL_L4_UDPLITE	3
#define PPE_MODEL_L4_GRE	4
#define PPE_MODEL_L4_ARP	5
#define PPE_MODEL_L4_ICMP	7

/* The fields of a frame, by type of entry, and the bits of them that it has */
struct ppe_model_acl {
	u64 val[PPE_MODEL_ACL_TYPES];
	u64 has[PPE_MODEL_ACL_TYPES];
};

enum ppe_model_match {
	PPE_MODEL_NO,
	PPE_MODEL_YES,
	PPE_MODEL_UNSURE,
};

static void ppe_model_acl_is(struct ppe_model_acl *k, unsigned int type,
			     unsigned int bit, unsigned int num, u64 val)
{
	u64 mask = GENMASK_ULL(bit + num - 1, bit);

	k->val[type] |= val << bit & mask;
	k->has[type] |= mask;
}

/*
 * The tags as the VLAN rules of the entry leave them, seen on an IPQ8074, one rule
 * per bit and one kind of frame after the other. The places are those of
 * ADPT_HPPE_ACL_VLAN_RULE, where no field crosses a word of 32 bits.
 */
static void ppe_model_acl_vlan(struct ppe_model_acl *k,
			       const struct ppe_model_tags *t, u8 vsi)
{
	const unsigned int type = PPE_MODEL_ACL_VLAN;

	ppe_model_acl_is(k, type, 0, 12, t->c_tci & VLAN_VID_MASK);
	ppe_model_acl_is(k, type, 15, 3, t->c_tci >> VLAN_PRIO_SHIFT);
	ppe_model_acl_is(k, type, 18, 1, !!(t->c_tci & VLAN_CFI_MASK));
	ppe_model_acl_is(k, type, 19, 12, t->s_tci & VLAN_VID_MASK);
	ppe_model_acl_is(k, type, 32, 3, t->s_tci >> VLAN_PRIO_SHIFT);
	ppe_model_acl_is(k, type, 35, 1, !!(t->s_tci & VLAN_CFI_MASK));
	ppe_model_acl_is(k, type, 36, 3, ppe_model_fmt(t->c, t->c_tci));
	ppe_model_acl_is(k, type, 39, 3, ppe_model_fmt(t->s, t->s_tci));
	ppe_model_acl_is(k, type, 42, 6, vsi);
	ppe_model_acl_is(k, type, 48, 1, 1);
}

/*
 * What is behind IP. Seen on an IPQ8074: ICMP has its type and code where others have
 * the source port, and a fragment that is not the first one has another kind.
 */
static void ppe_model_acl_l4(struct ppe_model_acl *k, unsigned int src,
			     unsigned int dst, u8 proto, bool frag, bool later,
			     const u8 *l4, unsigned int len)
{
	static const struct {
		u8 proto;
		u8 kind;
	} kinds[] = {
		{ IPPROTO_TCP,		PPE_MODEL_L4_TCP },
		{ IPPROTO_UDP,		PPE_MODEL_L4_UDP },
		{ IPPROTO_UDPLITE,	PPE_MODEL_L4_UDPLITE },
		{ IPPROTO_GRE,		PPE_MODEL_L4_GRE },
		{ IPPROTO_ICMP,		PPE_MODEL_L4_ICMP },
		{ IPPROTO_ICMPV6,	PPE_MODEL_L4_ICMP },
	};
	u8 kind = PPE_MODEL_L4_OTHER;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(kinds) && !later; i++)
		if (kinds[i].proto == proto)
			kind = kinds[i].kind;
	for (i = 0; i < 2; i++) {
		ppe_model_acl_is(k, i ? dst : src, 48, 1, frag);
		ppe_model_acl_is(k, i ? dst : src, 49, 3, kind);
	}
	if (later || len < 4 || kind == PPE_MODEL_L4_OTHER || kind == PPE_MODEL_L4_GRE)
		return;
	ppe_model_acl_is(k, src, 0, 16, get_unaligned_be16(l4));
	if (kind != PPE_MODEL_L4_ICMP)
		ppe_model_acl_is(k, dst, 0, 16, get_unaligned_be16(l4 + 2));
	if (kind == PPE_MODEL_L4_TCP && len >= sizeof(struct tcphdr))
		ppe_model_acl_is(k, PPE_MODEL_ACL_IP, 33, 6, l4[13]);
}

/* 0, 1 and 255 have a number, and all others have one. */
static u8 ppe_model_acl_ttl(u8 ttl)
{
	return ttl < 2 ? ttl : ttl == 255 ? 2 : 3;
}

static void ppe_model_acl_ipv4(struct ppe_model_acl *k, const struct iphdr *iph,
			       unsigned int len)
{
	const unsigned int type = PPE_MODEL_ACL_IP;
	bool later = iph->frag_off & htons(IP_OFFSET);
	bool frag = ip_is_fragment(iph);

	if (len < sizeof(*iph))
		return;
	ppe_model_acl_is(k, type, 0, 16, ntohs(iph->tot_len));
	ppe_model_acl_is(k, type, 16, 8, iph->protocol);
	ppe_model_acl_is(k, type, 24, 8, iph->tos);
	if (frag)
		ppe_model_acl_is(k, type, 32, 1, !later);
	ppe_model_acl_is(k, type, 39, 1, iph->ihl > 5);
	ppe_model_acl_is(k, type, 40, 2, ppe_model_acl_ttl(iph->ttl));
	ppe_model_acl_is(k, type, 48, 1, frag);
	ppe_model_acl_is(k, type, 49, 1, 0);

	ppe_model_acl_is(k, PPE_MODEL_ACL_DIP, 16, 32, ntohl(iph->daddr));
	ppe_model_acl_is(k, PPE_MODEL_ACL_SIP, 16, 32, ntohl(iph->saddr));
	ppe_model_acl_l4(k, PPE_MODEL_ACL_SIP, PPE_MODEL_ACL_DIP, iph->protocol,
			 frag, later, (const u8 *)iph + iph->ihl * 4,
			 len - min(len, iph->ihl * 4U));
}

/* The length is that of the payload, seen on an IPQ8074. */
static void ppe_model_acl_ipv6(struct ppe_model_acl *k,
			       const struct ipv6hdr *ip6h, unsigned int len)
{
	const struct frag_hdr *fh = (const void *)(ip6h + 1);
	const unsigned int type = PPE_MODEL_ACL_IP;
	bool frag = ip6h->nexthdr == IPPROTO_FRAGMENT;
	unsigned int i;

	if (len < sizeof(*ip6h) + (frag ? sizeof(*fh) : 0))
		return;
	ppe_model_acl_is(k, type, 0, 16, ntohs(ip6h->payload_len));
	/* Not seen yet: which one the switch has if there is more than one header */
	if (!ipv6_ext_hdr(ip6h->nexthdr))
		ppe_model_acl_is(k, type, 16, 8, ip6h->nexthdr);
	ppe_model_acl_is(k, type, 24, 8, ipv6_get_dsfield(ip6h));
	if (frag)
		ppe_model_acl_is(k, type, 32, 1, !(fh->frag_off & htons(IP6_OFFSET)));
	ppe_model_acl_is(k, type, 40, 2, ppe_model_acl_ttl(ip6h->hop_limit));
	ppe_model_acl_is(k, type, 48, 1, frag);
	ppe_model_acl_is(k, type, 49, 1, 1);

	for (i = 0; i < 2; i++) {
		const struct in6_addr *a = i ? &ip6h->saddr : &ip6h->daddr;
		unsigned int at = i ? PPE_MODEL_ACL_SIP6 : PPE_MODEL_ACL_DIP6;

		ppe_model_acl_is(k, at, 0, 48, get_unaligned_be48(a->s6_addr + 10));
		ppe_model_acl_is(k, at + 1, 0, 48, get_unaligned_be48(a->s6_addr + 4));
		ppe_model_acl_is(k, at + 2, 16, 32, get_unaligned_be32(a->s6_addr));
	}
	if (!ipv6_ext_hdr(ip6h->nexthdr))
		ppe_model_acl_l4(k, PPE_MODEL_ACL_SIP6 + 2, PPE_MODEL_ACL_DIP6 + 2,
				 ip6h->nexthdr, false, false,
				 (const u8 *)(ip6h + 1), len - sizeof(*ip6h));
	else if (frag)
		ppe_model_acl_l4(k, PPE_MODEL_ACL_SIP6 + 2, PPE_MODEL_ACL_DIP6 + 2,
				 IPPROTO_NONE, true, true, NULL, 0);
}

static void ppe_model_acl_arp(struct ppe_model_acl *k, const u8 *d,
			      unsigned int len)
{
	/* The addresses of the sender and the target follow the header of 8 bytes. */
	const unsigned int from = 8 + ETH_ALEN, to = from + 4 + ETH_ALEN;

	if (len < to + 4)
		return;
	ppe_model_acl_is(k, PPE_MODEL_ACL_SIP, 16, 32, get_unaligned_be32(d + from));
	ppe_model_acl_is(k, PPE_MODEL_ACL_DIP, 16, 32, get_unaligned_be32(d + to));
	ppe_model_acl_is(k, PPE_MODEL_ACL_SIP, 49, 3, PPE_MODEL_L4_ARP);
	ppe_model_acl_is(k, PPE_MODEL_ACL_DIP, 49, 3, PPE_MODEL_L4_ARP);
}

/*
 * Four pairs of bytes at places that ACL_UDF names, for frames that are not IP, for
 * IPv4 and for IPv6. They are as they came, seen on an IPQ8074.
 */
static void ppe_model_acl_udf(struct ppe_model *m, struct ppe_model_acl *k,
			      const u8 *d, unsigned int len, bool v4, bool v6)
{
	unsigned int first = v4 ? 4 : v6 ? 8 : 0, i, j, at;
	u32 udf;

	for (i = 0; i < 2; i++)
		for (j = 0; j < 3; j++) {
			udf = *ppe_model_entry(m, PPE_TBL_ACL_UDF, first + i + j);
			if (udf & ~PPE_UDF_AT)
				ppe_model_bad(m, "bytes from a place that the model does not know");
			at = 2 * FIELD_GET(PPE_UDF_AT, udf);
			if (at + 2 > len)
				continue;
			ppe_model_acl_is(k, PPE_MODEL_ACL_UDF + i, 16 * j, 16,
					 get_unaligned_be16(d + at));
		}
}

static void ppe_model_acl_fields(struct ppe_model *m, const u8 *d,
				 unsigned int len, const struct ppe_model_tags *t,
				 u8 vsi, struct ppe_model_acl *k)
{
	unsigned int at = t->len;
	__be16 type = t->type;
	bool v4, v6;

	*k = (struct ppe_model_acl) {};
	ppe_model_acl_is(k, PPE_MODEL_ACL_DMAC, 0, 48, ether_addr_to_u64(d));
	ppe_model_acl_is(k, PPE_MODEL_ACL_SMAC, 0, 48, ether_addr_to_u64(d + ETH_ALEN));
	ppe_model_acl_vlan(k, t, vsi);
	if (eth_proto_is_802_3(type))
		ppe_model_acl_is(k, PPE_MODEL_ACL_L2, 16, 16, ntohs(type));
	if (type == htons(ETH_P_PPP_SES) && len >= at + PPPOE_SES_HLEN) {
		const struct pppoe_hdr *ph = (const void *)(d + at);

		ppe_model_acl_is(k, PPE_MODEL_ACL_L2, 32, 16, ntohs(ph->sid));
		at += PPPOE_SES_HLEN;
		type = get_unaligned_be16(d + at - 2) == PPP_IP ? htons(ETH_P_IP) :
		       get_unaligned_be16(d + at - 2) == PPP_IPV6 ? htons(ETH_P_IPV6) :
								     0;
	}
	v4 = type == htons(ETH_P_IP);
	v6 = type == htons(ETH_P_IPV6);
	ppe_model_acl_is(k, PPE_MODEL_ACL_L2, 48, 1, v4 || v6);
	ppe_model_acl_is(k, PPE_MODEL_ACL_L2, 49, 1, v6);
	if (v4)
		ppe_model_acl_ipv4(k, (const void *)(d + at), len - at);
	else if (v6)
		ppe_model_acl_ipv6(k, (const void *)(d + at), len - at);
	else if (type == htons(ETH_P_ARP))
		ppe_model_acl_arp(k, d + at, len - at);
	ppe_model_acl_udf(m, k, d, len, v4, v6);
}

/* Does an entry match, alone? */
static enum ppe_model_match ppe_model_acl_entry(struct ppe_model *m, unsigned int i,
						unsigned int port,
						const struct ppe_model_acl *k,
						struct ppe_acl_rule *r)
{
	bool no = false, unsure;
	struct ppe_acl_mask mask;
	u64 val, has;

	ppe_unpack_acl_rule(ppe_model_entry(m, PPE_TBL_ACL_RULE, i), r);
	ppe_unpack_acl_mask(ppe_model_entry(m, PPE_TBL_ACL_MASK, i), &mask);
	if (r->src_type || r->routed)
		ppe_model_bad(m, "a rule for sources that the model does not know");
	if (!(r->src & BIT(port)))
		return PPE_MODEL_NO;
	if (r->type >= PPE_MODEL_ACL_TYPES) {
		ppe_model_bad(m, "a rule for fields that the model does not know");
		return PPE_MODEL_NO;
	}

	val = k->val[r->type];
	has = k->has[r->type];
	unsure = false;
	if (r->range) {
		const u64 field = r->type == PPE_MODEL_ACL_VLAN ||
				  r->type == PPE_MODEL_ACL_L2 ? VLAN_VID_MASK : U16_MAX;

		/* By s_acl_entries the switch compares a range in even entries. */
		if (i % 2 || r->type < PPE_MODEL_ACL_VLAN)
			ppe_model_bad(m, "a range where there is none");
		unsure = ~has & field;
		no = !unsure && ((val & field) < (r->key & field) ||
				 (val & field) > (mask.key & field));
		mask.key &= ~field;
	}
	no |= (val ^ r->key) & mask.key & has;
	if (!no && (unsure || mask.key & ~has))
		return PPE_MODEL_UNSURE;

	return no == r->invert ? PPE_MODEL_YES : PPE_MODEL_NO;
}

/* The first entry of each entry's rule */
static void ppe_model_acl_heads(struct ppe_model *m, unsigned int list,
				u8 head[PPE_MODEL_ACL_PER_LIST])
{
	const struct {
		u32 on;
		u8 num;
		u8 step;		/* from one entry to the other */
	} level[] = {
		{ *ppe_model_entry(m, PPE_TBL_ACL_EXT1, list), 4, 1 },
		{ *ppe_model_entry(m, PPE_TBL_ACL_EXT2, list), 2, 2 },
		{ *ppe_model_entry(m, PPE_TBL_ACL_EXT4, list), 1, 4 },
	};
	unsigned int i, k, e;

	for (e = 0; e < PPE_MODEL_ACL_PER_LIST; e++)
		head[e] = e;
	for (i = 0; i < ARRAY_SIZE(level); i++)
		for (k = 0; k < level[i].num; k++) {
			u8 a = head[2 * k * level[i].step];
			u8 b = head[(2 * k + 1) * level[i].step];

			for (e = 0; level[i].on & BIT(k) &&
			     e < PPE_MODEL_ACL_PER_LIST; e++)
				if (head[e] == b)
					head[e] = a;
		}
}

/* The rule of a pool that acts, by its first entry, or -1 */
static int ppe_model_acl_pool(struct ppe_model *m, unsigned int port, u8 pool,
			      const struct ppe_model_acl *k)
{
	int best = -1, prio = -1, unsure = -1;
	struct ppe_acl_action a;
	unsigned int list, e, h;

	for (list = 0; list < m->ppe->tbl[PPE_TBL_ACL_EXT1].count; list++) {
		unsigned int first = list * PPE_MODEL_ACL_PER_LIST;
		enum ppe_model_match is[PPE_MODEL_ACL_PER_LIST];
		struct ppe_acl_rule r[PPE_MODEL_ACL_PER_LIST];
		u8 head[PPE_MODEL_ACL_PER_LIST];

		if (!memchr_inv(ppe_model_entry(m, PPE_TBL_ACL_RULE, first), 0,
				PPE_MODEL_ACL_PER_LIST *
				m->words[PPE_TBL_ACL_RULE] * sizeof(u32)))
			continue;
		ppe_model_acl_heads(m, list, head);
		for (e = 0; e < PPE_MODEL_ACL_PER_LIST; e++) {
			is[e] = ppe_model_acl_entry(m, first + e, port, k, &r[e]);
			h = head[e];
			if (is[e] == PPE_MODEL_NO || is[h] == PPE_MODEL_NO)
				is[h] = PPE_MODEL_NO;
			else if (is[e] == PPE_MODEL_UNSURE)
				is[h] = PPE_MODEL_UNSURE;
		}
		for (h = 0; h < PPE_MODEL_ACL_PER_LIST; h++) {
			if (head[h] != h || r[h].pool != pool || is[h] == PPE_MODEL_NO)
				continue;
			if (is[h] == PPE_MODEL_UNSURE) {
				ppe_unpack_acl_action(ppe_model_entry(m, PPE_TBL_ACL_ACTION,
								      first + h), &a);
				/* Whether one counts, or sets a priority, does not show. */
				if (a.dest_en || a.mirror || a.s_vid_en || a.c_vid_en ||
				    a.service_en || a.queue_en)
					unsure = max(unsure, r[h].prio);
				continue;
			}
			if (r[h].prio < prio)
				continue;
			if (r[h].prio > prio) {
				prio = r[h].prio;
				best = first + h;
			} else if (memcmp(ppe_model_entry(m, PPE_TBL_ACL_ACTION, best),
					  ppe_model_entry(m, PPE_TBL_ACL_ACTION,
							  first + h),
					  m->words[PPE_TBL_ACL_ACTION] * sizeof(u32))) {
				ppe_model_bad(m, "two rules of one priority match");
			}
		}
	}
	if (unsure > prio)
		ppe_model_bad(m, "a rule asks for what the frame does not have");

	return best;
}

/*
 * The meter of a rule: may the frame go on? Seen on an IPQ8074: one that is off counts
 * nothing. One that lets everything go on is there to count, and no port is faster than
 * its rate.
 */
static bool ppe_model_acl_meter(struct ppe_model *m, unsigned int meter,
				unsigned int len)
{
	struct ppe_acl_meter e, known;
	bool red = false;
	u64 cost;
	u32 *cnt;

	ppe_unpack_acl_meter(ppe_model_entry(m, PPE_TBL_ACL_METER, meter), &e);
	if (!e.enable)
		return true;
	known = (struct ppe_acl_meter) {
		.enable = 1,
		.mode = 1,
		.unit = e.unit,
		.packets = e.packets,
		.cbs = e.cbs,
		.cir = e.cir,
		.violate_forward = e.violate_forward,
	};
	if (memcmp(&e, &known, sizeof(e)))
		ppe_model_bad(m, "a meter in a way that the model does not know");

	if (!e.violate_forward) {
		/* A packet costs as much as 128 bytes, hppe_policer_token_unit in qca-ssdk. */
		cost = (u64)(e.packets ? 128 : len + ETH_FCS_LEN) * BITS_PER_BYTE *
		       (16384 >> (2 * e.unit));
		red = m->rule_metered[meter] + cost > (u64)e.cbs << 19;
		if (!red)
			m->rule_metered[meter] += cost;
	}
	cnt = ppe_model_entry(m, PPE_TBL_ACL_METER_CNT, 3 * meter + (red ? 2 : 0));
	cnt[0]++;
	cnt[1] += len;
	cnt[2] += cnt[1] < len;

	return !red || e.violate_forward;
}

/* What the driver uses of an action */
static void ppe_model_acl_known(struct ppe_model *m, const struct ppe_acl_action *a)
{
	const struct ppe_acl_action known = {
		.dest_en = a->dest_en,
		.fwd_cmd = a->fwd_cmd,
		.dest = a->dest,
		.dest_type = a->dest_type,
		.mirror = a->mirror,
		.s_vid_en = a->s_vid_en,
		.s_fmt = a->s_fmt,
		.s_vid = a->s_vid,
		.c_vid_en = a->c_vid_en,
		.c_fmt = a->c_fmt,
		.c_vid = a->c_vid,
		.tos_en = a->tos_en,
		.tos = a->tos,
		.s_pcp_en = a->s_pcp_en,
		.s_pcp = a->s_pcp,
		.c_pcp_en = a->c_pcp_en,
		.c_pcp = a->c_pcp,
		.prio_en = a->prio_en,
		.prio = a->prio,
		.meter_en = a->meter_en,
		.meter = a->meter,
		.queue_en = a->queue_en,
		.queue = a->queue,
		.service_en = a->service_en,
		.service = a->service,
	};

	if (memcmp(a, &known, sizeof(*a)) || (!a->dest_en && (a->fwd_cmd || a->dest)) ||
	    a->fwd_cmd == PPE_CMD_COPY ||
	    (a->dest_type && a->dest_type != PPE_DST_PORTMAP) ||
	    (a->service_en && a->service != PPE_SERVICE_PORT_TX))
		ppe_model_bad(m, "an action that the model does not know");
}

/* The tags of the frame as the action has them */
static void ppe_model_acl_tags(const struct ppe_acl_action *a,
			       struct ppe_model_tags *t)
{
	if (a->s_vid_en) {
		t->s = a->s_fmt;
		t->s_tci = (t->s_tci & ~VLAN_VID_MASK) | a->s_vid;
	}
	if (a->s_pcp_en)
		t->s_tci = (t->s_tci & ~VLAN_PRIO_MASK) | a->s_pcp << VLAN_PRIO_SHIFT;
	if (a->c_vid_en) {
		t->c = a->c_fmt;
		t->c_tci = (t->c_tci & ~VLAN_VID_MASK) | a->c_vid;
	}
	if (a->c_pcp_en)
		t->c_tci = (t->c_tci & ~VLAN_PRIO_MASK) | a->c_pcp << VLAN_PRIO_SHIFT;
}

/**
 * ppe_model_acl_look() - what the classifier wants with a frame
 * @m: the model
 * @port: port it comes in at
 * @d: the frame
 * @len: its length
 * @t: its tags, are changed
 * @f: is told. The domain is known already.
 *
 * Seen on an IPQ8074: pool 1 wins for what both pools decide.
 *
 * The caller holds the model's lock.
 */
void ppe_model_acl_look(struct ppe_model *m, unsigned int port, const u8 *d,
			unsigned int len, struct ppe_model_tags *t,
			struct ppe_model_fwd *f)
{
	struct ppe_acl_action a[2] = {};
	struct ppe_model_acl k;
	bool over = false;
	unsigned int pool;
	u32 *cnt;
	u64 bytes;
	int i;

	ppe_model_acl_fields(m, d, len, t, f->vsi, &k);
	for (pool = 0; pool < 2; pool++) {
		i = ppe_model_acl_pool(m, port, pool, &k);
		if (i < 0)
			continue;
		cnt = ppe_model_entry(m, PPE_TBL_ACL_CNT, i);
		bytes = (cnt[1] | (u64)cnt[2] << 32) + len;
		cnt[0]++;
		cnt[1] = bytes;
		cnt[2] = bytes >> 32;
		f->rule[pool] = i + 1;

		ppe_unpack_acl_action(ppe_model_entry(m, PPE_TBL_ACL_ACTION, i),
				      &a[pool]);
		ppe_model_acl_known(m, &a[pool]);
		if (a[pool].meter_en && !ppe_model_acl_meter(m, a[pool].meter, len))
			over = true;
		if (a[pool].dest_en) {
			f->decided = true;
			f->cmd = a[pool].fwd_cmd;
			f->to = a[pool].dest_type ? a[pool].dest : 0;
			f->direct = a[pool].service_en;
		}
		if (a[pool].queue_en)
			f->queue = a[pool].queue + 1;
		f->mirror |= a[pool].mirror;
		if (a[pool].tos_en) {
			f->marked = true;
			f->tos = a[pool].tos;
		}
		/*
		 * Seen on an IPQ8074: who writes the TOS byte decides the priority
		 * as well, and that is 0 if the action does not name it.
		 */
		if (a[pool].tos_en || a[pool].prio_en) {
			f->has_prio = true;
			f->prio = a[pool].prio_en ? a[pool].prio : 0;
		}
	}
	for (pool = 0; pool < 2; pool++)
		ppe_model_acl_tags(&a[pool], t);
	f->dropped = over || (f->decided && f->cmd == PPE_CMD_DROP);
}

/* Write the TOS byte that the classifier wants into an IP packet. */
void ppe_model_acl_mark(const struct ppe_model_fwd *f, void *ip, __be16 type)
{
	if (!f->marked)
		return;
	if (type == htons(ETH_P_IP))
		ipv4_change_dsfield(ip, 0, f->tos);
	else if (type == htons(ETH_P_IPV6))
		ipv6_change_dsfield(ip, 0, f->tos);
}
