// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * What the switch does with a frame that comes in at a port: VLAN rules, traps
 * for the host, spanning tree, learning, the look-up of the address, and the
 * copies that leave with their tags. The fields are those of Qualcomm's switch
 * driver (qca-ssdk, hppe_*_reg.h).
 */

#include <linux/bitfield.h>
#include <linux/crc32.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/in6.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/unaligned.h>

#include "ppe_edma.h"
#include "ppe_model.h"

/* Of PORT_EG_VLAN and EG_VSI_TAG: the driver has no use for that */
#define PPE_EG_TAG_UNTOUCHED	3

/* Protocols of APP_CTRL */
#define PPE_MODEL_IGMP		BIT(2)
#define PPE_MODEL_MLD		BIT(6)

/**
 * ppe_model_sees_stag() - whether a port's parser knows the S-tag
 * @m: the model
 * @port: where the frame comes in, or a virtual port
 *
 * Seen on an IPQ8074: at a port of the edge a frame with an S-tag has no tag.
 *
 * Return: true for a port of the core.
 */
bool ppe_model_sees_stag(struct ppe_model *m, unsigned int port)
{
	return port >= m->ppe->tbl[PPE_TBL_PORT_PARSING].count ||
	       *ppe_model_entry(m, PPE_TBL_PORT_PARSING, port) & BIT(0);
}

static void ppe_model_tags_get(struct ppe_model *m, unsigned int port,
			       const u8 *d, struct ppe_model_tags *t)
{
	*t = (struct ppe_model_tags) { .len = ETH_HLEN };

	t->type = *(const __be16 *)(d + 2 * ETH_ALEN);
	if (t->type == htons(ETH_P_8021AD) && ppe_model_sees_stag(m, port)) {
		t->s = true;
		t->s_tci = ntohs(*(const __be16 *)(d + t->len));
		t->type = *(const __be16 *)(d + t->len + 2);
		t->len += VLAN_HLEN;
	}
	if (t->type == htons(ETH_P_8021Q)) {
		t->c = true;
		t->c_tci = ntohs(*(const __be16 *)(d + t->len));
		t->type = *(const __be16 *)(d + t->len + 2);
		t->len += VLAN_HLEN;
	}
}

u8 ppe_model_fmt(bool tag, u16 tci)
{
	if (!tag)
		return PPE_FMT_UNTAGGED;

	return tci & VLAN_VID_MASK ? PPE_FMT_TAGGED : PPE_FMT_PRIO_TAGGED;
}

static bool ppe_model_rule_takes(const struct ppe_xlt_rule *r, unsigned int port,
				 const struct ppe_model_tags *t)
{
	return r->valid && r->ports & BIT(port) &&
	       r->s_fmt & ppe_model_fmt(t->s, t->s_tci) &&
	       r->c_fmt & ppe_model_fmt(t->c, t->c_tci) &&
	       (!r->s_vid_en || r->s_vid == (t->s_tci & VLAN_VID_MASK)) &&
	       (!r->c_vid_en || r->c_vid == (t->c_tci & VLAN_VID_MASK)) &&
	       (!r->s_pcp_en || r->s_pcp == t->s_tci >> VLAN_PRIO_SHIFT) &&
	       (!r->c_pcp_en || r->c_pcp == t->c_tci >> VLAN_PRIO_SHIFT) &&
	       (!r->s_dei_en || r->s_dei == !!(t->s_tci & VLAN_CFI_MASK)) &&
	       (!r->c_dei_en || r->c_dei == !!(t->c_tci & VLAN_CFI_MASK)) &&
	       (!r->proto_en || r->proto == ntohs(t->type));
}

/* The rule with the lowest number wins. */
static int ppe_model_rule(struct ppe_model *m, unsigned int port,
			  const struct ppe_model_tags *t)
{
	struct ppe_xlt_rule r;
	int i;

	for (i = 0; i < m->ppe->tbl[PPE_TBL_XLT_RULE].count; i++) {
		const u32 *w = ppe_model_entry(m, PPE_TBL_XLT_RULE, i);

		if (!(w[0] & BIT(0)))
			continue;
		ppe_unpack_xlt_rule(w, &r);
		if (ppe_model_rule_takes(&r, port, t))
			return i;
	}

	return -1;
}

static u32 ppe_model_protos(const u8 *d, const struct ppe_model_tags *t)
{
	const struct ipv6hdr *ip6h = (const void *)(d + t->len);
	const struct iphdr *iph = (const void *)(d + t->len);

	if (t->type == htons(ETH_P_IP) && iph->protocol == IPPROTO_IGMP)
		return PPE_MODEL_IGMP;
	/* A listener report has the router alert option before its header. */
	if (t->type == htons(ETH_P_IPV6) && ip6h->nexthdr == IPPROTO_HOPOPTS &&
	    d[t->len + sizeof(*ip6h)] == IPPROTO_ICMPV6)
		return PPE_MODEL_MLD;

	return 0;
}

static bool ppe_model_reserved(struct ppe_model *m, u32 which, u64 mac)
{
	struct ppe_rfdb e;
	unsigned int i;

	for (i = 0; i < m->ppe->tbl[PPE_TBL_RFDB].count; i++) {
		ppe_unpack_rfdb(ppe_model_entry(m, PPE_TBL_RFDB, i), &e);
		if (which & BIT(i) && e.valid && e.mac == mac)
			return true;
	}

	return false;
}

static bool ppe_model_trap(struct ppe_model *m, unsigned int port, const u8 *d,
			   const struct ppe_model_tags *t, struct ppe_app_ctrl *e)
{
	u32 protos = ppe_model_protos(d, t);
	unsigned int i;

	for (i = 0; i < m->ppe->tbl[PPE_TBL_APP_CTRL].count; i++) {
		ppe_unpack_app_ctrl(ppe_model_entry(m, PPE_TBL_APP_CTRL, i), e);
		if (e->valid && (!e->ports_en || e->ports & BIT(port)) &&
		    (!e->proto_en || e->proto & protos) && !e->etype_en &&
		    (!e->rfdb_en ||
		     ppe_model_reserved(m, e->rfdb, ether_addr_to_u64(d))))
			return true;
	}

	return false;
}

/* What the bridge calls the source of a frame */
u16 ppe_model_source(struct ppe_model *m, unsigned int port)
{
	u32 trunk = *ppe_model_entry(m, PPE_TBL_PORT_TRUNK, port);

	return trunk & PPE_TRUNK_EN ? 32 + FIELD_GET(PPE_TRUNK_ID, trunk) : port;
}

/* The strongest of two commands: drop, then to the host, then a copy */
static u8 ppe_model_cmd(u8 a, u8 b)
{
	if (a == PPE_CMD_DROP || b == PPE_CMD_DROP)
		return PPE_CMD_DROP;

	return max(a, b);
}

/**
 * ppe_model_learned() - addresses that were learned from a port or trunk
 * @m: the model
 * @src: what an address has as its place
 *
 * The caller holds the model's lock.
 *
 * Return: their number.
 */
unsigned int ppe_model_learned(struct ppe_model *m, u16 src)
{
	unsigned int i, n = 0;
	struct ppe_fdb e;

	for (i = 0; i < PPE_FDB_ENTRIES; i++) {
		if (!(m->fdb[i][1] & PPE_MODEL_FDB_VALID))
			continue;
		ppe_unpack_fdb(m->fdb[i], &e);
		n += e.age != PPE_FDB_AGE_STATIC && e.dst == src;
	}

	return n;
}

static bool ppe_model_room(struct ppe_model *m, unsigned int port, u16 src)
{
	u32 limit = *ppe_model_entry(m, PPE_TBL_LEARN_LIMIT, port);

	return !(limit & PPE_LEARN_LIMIT_EN) ||
	       ppe_model_learned(m, src) < FIELD_GET(PPE_LEARN_LIMIT, limit);
}

/*
 * The sender: is it known, and here. Returns what that means for the frame.
 *
 * Seen on an IPQ8074: an address with a static entry elsewhere keeps the entry,
 * and the command for a sender that has moved applies.
 */
static u8 ppe_model_learn(struct ppe_model *m, unsigned int port, u16 source,
			  const u8 *mac, u8 domain, const struct ppe_vsi *vsi, u8 *code)
{
	u32 cfg = *ppe_model_entry(m, PPE_TBL_PORT_BRIDGE, port);
	bool on = *ppe_model_entry(m, PPE_TBL_L2_GLOBAL, 0) & PPE_L2_LEARN;
	struct ppe_fdb e, new = {
		.mac = ether_addr_to_u64(mac),
		.valid = 1,
		.lookup = 1,
		.vsi = domain,
		.dst = source,
		.dst_type = PPE_DST_PORT,
		.age = PPE_FDB_AGE_FRESH,
	};
	u32 w[PPE_WORDS_fdb];
	int i;

	if (is_multicast_ether_addr(mac))
		return PPE_CMD_FORWARD;

	ppe_pack_fdb(w, &new);
	i = ppe_model_fdb_slot(m, w);
	if (i < 0) {
		i = -i - 1;
		if (on && cfg & PPE_BRIDGE_LEARN && vsi->learn &&
		    i < PPE_FDB_ENTRIES && ppe_model_room(m, port, new.dst))
			memcpy(m->fdb[i], w, sizeof(w));
		*code = PPE_MODEL_CODE_NEW;
		return ppe_model_cmd(FIELD_GET(PPE_BRIDGE_NEW_CMD, cfg),
				     vsi->new_cmd);
	}

	ppe_unpack_fdb(m->fdb[i], &e);
	if (e.dst == new.dst && e.dst_type == PPE_DST_PORT) {
		if (e.age != PPE_FDB_AGE_STATIC)
			memcpy(m->fdb[i], w, sizeof(w));
		return e.sa_cmd;
	}

	if (on && e.age != PPE_FDB_AGE_STATIC && cfg & PPE_BRIDGE_MOVE_LEARN &&
	    vsi->move_learn)
		memcpy(m->fdb[i], w, sizeof(w));
	*code = EDMA_CODE_MOVED;

	return ppe_model_cmd(FIELD_GET(PPE_BRIDGE_MOVE_CMD, cfg), vsi->move_cmd);
}

/* A bond sends a frame through the port that its hash chooses. */
u8 ppe_model_member(struct ppe_model *m, unsigned int bond, const u8 *d,
		    unsigned int len)
{
	u32 hash = crc32_le(0, d, *ppe_model_entry(m, PPE_TBL_TRUNK_HASH, 0) &
				  (PPE_TRUNK_HASH_SPORT | PPE_TRUNK_HASH_SIP) ?
				  len : 2 * ETH_ALEN);

	return *ppe_model_entry(m, PPE_TBL_TRUNK_MEMBER, bond) >>
	       (hash % 8 * 4) & 7;
}

/* The kinds of frames a meter tells apart, as in fal_policer.h */
static u8 ppe_model_kind(const u8 *d, bool known)
{
	if (is_broadcast_ether_addr(d))
		return BIT(4);
	if (is_multicast_ether_addr(d))
		return known ? BIT(2) : BIT(3);

	return known ? BIT(0) : BIT(1);
}

/* Tokens for a bit. The size of a bucket is in units of 2^19 of them. */
static unsigned int ppe_model_bit(const struct ppe_port_meter *e)
{
	return 16384 >> (2 * e->unit);
}

/*
 * The meter of a port. A frame for which the bucket has too little is dropped.
 *
 * Seen on an IPQ8074: a unicast without an entry in its domain is an unknown
 * one, also at a port that is in no bridge.
 */
static bool ppe_model_meter(struct ppe_model *m, unsigned int port, u8 kind,
			    unsigned int len)
{
	struct ppe_port_meter e;
	bool red;
	u64 cost;
	u32 *cnt;

	ppe_unpack_port_meter(ppe_model_entry(m, PPE_TBL_PORT_METER, port), &e);
	if (!e.enable || !(e.frames & kind))
		return true;
	if (e.packets || e.colour_aware || e.eir || e.ebs || e.violate_forward)
		ppe_model_bad(m, "a meter in a way that the model does not know");

	len += ETH_FCS_LEN;
	cost = (u64)len * BITS_PER_BYTE * ppe_model_bit(&e);
	red = m->metered[port] + cost > (u64)e.cbs << 19;
	if (!red)
		m->metered[port] += cost;

	cnt = ppe_model_entry(m, PPE_TBL_PORT_METER_CNT, 3 * port + (red ? 2 : 0));
	cnt[0]++;
	cnt[1] += len;
	cnt[2] += cnt[1] < len;

	return !red;
}

/**
 * ppe_model_l2_time() - time goes by for the meters
 * @m: the model
 * @ns: how much
 *
 * It stands still otherwise, so that a test decides what a rate is.
 */
void ppe_model_l2_time(struct ppe_model *m, u64 ns)
{
	struct ppe_port_meter e;
	struct ppe_acl_meter r;
	unsigned int i;
	u32 slot;
	u64 add;

	guard(spinlock_irqsave)(&m->lock);

	slot = *ppe_model_entry(m, PPE_TBL_METER_SLOT, 0);
	for (i = 0; i < PPE_PORTS + PPE_MODEL_METERS; i++) {
		u64 *owes = i < PPE_PORTS ? &m->metered[i] : &m->rule_metered[i - PPE_PORTS];
		u32 cir;

		if (!*owes)
			continue;
		if (i < PPE_PORTS) {
			ppe_unpack_port_meter(ppe_model_entry(m, PPE_TBL_PORT_METER, i),
					      &e);
			cir = e.cir;
		} else {
			ppe_unpack_acl_meter(ppe_model_entry(m, PPE_TBL_ACL_METER,
							     i - PPE_PORTS), &r);
			cir = r.cir;
		}
		if (!slot) {
			ppe_model_bad(m, "a meter without a time slot");
			return;
		}
		add = mul_u64_u64_div_u64(ns * cir, m->ppe->clk_rate,
					  (u64)NSEC_PER_SEC * slot);
		*owes -= min(*owes, add);
	}
}

static u8 ppe_model_look_up(struct ppe_model *m, const u8 *d, unsigned int len,
			    const struct ppe_vsi *vsi, struct ppe_model_fwd *f,
			    u8 *cmd, bool *known)
{
	struct ppe_fdb e = { .mac = ether_addr_to_u64(d), .vsi = f->vsi };
	u32 w[PPE_WORDS_fdb];
	int i;

	*cmd = PPE_CMD_FORWARD;
	ppe_pack_fdb(w, &e);
	i = ppe_model_fdb_slot(m, w);
	if (i >= 0)
		ppe_unpack_fdb(m->fdb[i], &e);
	*known = i >= 0 && e.lookup;
	if (!*known)
		return is_broadcast_ether_addr(d) ? vsi->bc :
		       is_multicast_ether_addr(d) ? vsi->umc : vsi->uuc;

	*cmd = e.da_cmd;
	if (e.dst_type == PPE_DST_PORTMAP)
		return e.dst;
	if (e.dst_type == PPE_DST_PORT && e.dst >= 64) {
		if (ppe_model_sends(m, e.dst) != PPE_PORT_CPU)
			ppe_model_bad(m, "an address behind a number without queues of the host");
		f->number = e.dst;
		return BIT(PPE_PORT_CPU);
	}
	if (e.dst_type != PPE_DST_PORT || e.dst >= 34 ||
	    (e.dst >= PPE_PORTS && e.dst < 32)) {
		ppe_model_bad(m, "an address with a destination there is not");
		return 0;
	}

	return BIT(e.dst < 32 ? e.dst :
				ppe_model_member(m, e.dst - 32, d, len));
}

/*
 * Whether a frame may leave by the port that it came in by. Which entry counts on an IPQ6018
 * for one with the number of an interface is not known, so the model wants it in both.
 */
static bool ppe_model_may_return(struct ppe_model *m, unsigned int port, unsigned int named)
{
	if (!ppe_model_is_cppe(m))
		return *ppe_model_entry(m, PPE_TBL_PORT_IN_FORWARD, port) & BIT(0);

	return ppe_model_entry(m, PPE_TBL_MRU_MTU, port)[1] &
	       ppe_model_entry(m, PPE_TBL_MRU_MTU, named)[1] & PPE_MODEL_MTU_BACK;
}

/* Ports a frame of @port cannot leave by */
static u8 ppe_model_closed(struct ppe_model *m, unsigned int port, unsigned int named)
{
	u16 src = ppe_model_source(m, port);
	u8 closed = ppe_model_may_return(m, port, named) ? 0 : BIT(port);
	unsigned int i;

	/* Assumed, not seen: a port with TX_EN off gets no copies. */
	closed |= ~FIELD_GET(PPE_BRIDGE_ISOLATION,
			     *ppe_model_entry(m, PPE_TBL_PORT_BRIDGE, port));
	if (src >= 32)
		closed |= *ppe_model_entry(m, PPE_TBL_TRUNK_FILTER, src - 32);
	for (i = 0; i < PPE_PORTS; i++)
		if (*ppe_model_entry(m, PPE_TBL_CST_STATE, i) !=
		    PPE_CST_FORWARDING ||
		    !(*ppe_model_entry(m, PPE_TBL_PORT_BRIDGE, i) &
		      PPE_BRIDGE_TX_EN))
			closed |= BIT(i);

	return closed;
}

/*
 * What a rule of the entry makes of the tags. Seen on an IPQ8074: a tag that is taken
 * off keeps its priority and the DEI bit for those who look later. Seen for the C-tag,
 * assumed for the S-tag.
 */
static void ppe_model_translate(struct ppe_model *m,
				const struct ppe_xlt_action *a,
				struct ppe_model_tags *t,
				struct ppe_model_fwd *f)
{
	if (a->c_dei_en)
		ppe_model_bad(m, "a rule's action that the model does not know");

	if (a->vsi_en)
		f->vsi = a->vsi;
	if (a->c_vid_cmd == PPE_XLT_VID_SET) {
		t->c = true;
		t->c_tci = (t->c_tci & ~VLAN_VID_MASK) | a->c_vid;
	} else if (a->c_vid_cmd == PPE_XLT_VID_DEL) {
		t->c = false;
		t->c_tci &= ~VLAN_VID_MASK;
	}
	if (a->s_vid_cmd == PPE_XLT_VID_SET) {
		t->s = true;
		t->s_tci = (t->s_tci & ~VLAN_VID_MASK) | a->s_vid;
	} else if (a->s_vid_cmd == PPE_XLT_VID_DEL) {
		t->s = false;
		t->s_tci &= ~VLAN_VID_MASK;
	}
	if (a->c_pcp_en)
		t->c_tci = (t->c_tci & ~VLAN_PRIO_MASK) | a->c_pcp << VLAN_PRIO_SHIFT;
	if (a->s_pcp_en)
		t->s_tci = (t->s_tci & ~VLAN_PRIO_MASK) | a->s_pcp << VLAN_PRIO_SHIFT;
	if (a->s_dei_en)
		t->s_tci = (t->s_tci & ~VLAN_CFI_MASK) |
			   (a->s_dei ? VLAN_CFI_MASK : 0);
}

/**
 * ppe_model_l2_look() - what becomes of a frame
 * @m: the model
 * @port: port it comes in at
 * @named: the one that its preheader names. In the loop's second pass that is
 *	still the port of the first one. Seen on an IPQ8074: the VLAN rules go by it,
 *	and the classifier by @port. If it is the number of an interface, the domain
 *	and the source of the frame go by it as well.
 * @d: the frame
 * @len: its length
 * @f: is filled in
 *
 * The caller holds the model's lock. The switch learns from the frame.
 */
void ppe_model_l2_look(struct ppe_model *m, unsigned int port,
		       unsigned int named, const u8 *d, unsigned int len,
		       struct ppe_model_fwd *f)
{
	u32 stp = *ppe_model_entry(m, PPE_TBL_CST_STATE, port);
	u8 cmd = PPE_CMD_FORWARD, code = 0, da;
	struct ppe_model_tags t, now;
	struct ppe_l3_port l3;
	struct ppe_vsi vsi;
	struct ppe_app_ctrl trap;
	bool trapped, tagged, known, number = named >= PPE_PORTS;
	int i;

	*f = (struct ppe_model_fwd) {};
	f->from = port;
	f->source = number ? named : port;
	ppe_model_tags_get(m, port, d, &t);
	ppe_unpack_l3_port(ppe_model_entry(m, PPE_TBL_L3_PORT, number ? named : port),
			   &l3);
	f->vsi = l3.vsi;
	now = t;
	i = ppe_model_rule(m, number ? port : named, &t);
	if (i >= 0) {
		struct ppe_xlt_action a;

		ppe_unpack_xlt_action(ppe_model_entry(m, PPE_TBL_XLT_ACTION, i),
				      &a);
		ppe_model_translate(m, &a, &now, f);
	} else {
		/* Also for a frame without a tag, seen on an IPQ8074 */
		cmd = FIELD_GET(PPE_VLAN_MISS_CMD,
				*ppe_model_entry(m, PPE_TBL_PORT_VLAN_CFG, port));
	}
	ppe_unpack_vsi(ppe_model_entry(m, PPE_TBL_VSI, f->vsi), &vsi);

	tagged = now.s || now.c;
	ppe_model_acl_look(m, port, d, len, &now, f);
	f->now = now;
	/*
	 * Seen on an IPQ8074: a frame without a tag has the VID 0 for EG_VSI_TAG. The number of
	 * neither port counts, which qca-ssdk calls PORT_DEF_VID.
	 */
	f->vid = now.c ? now.c_tci & VLAN_VID_MASK : 0;
	trapped = ppe_model_trap(m, port, d, &t, &trap);
	/* Also from what is trapped, seen on an IPQ8074 with LLDP, IGMP and EAPOL */
	if (stp >= PPE_CST_LEARNING && cmd != PPE_CMD_DROP)
		cmd = ppe_model_cmd(cmd, ppe_model_learn(m, port, number ? named :
							 ppe_model_source(m, port),
							 d + ETH_ALEN, f->vsi, &vsi,
							 &code));
	if (f->dropped)
		return;
	if (f->to) {
		f->ports = f->to;
		return;
	}
	if (f->decided && f->cmd == PPE_CMD_TO_CPU) {
		f->ports = BIT(PPE_PORT_CPU);
		f->code = PPE_MODEL_CODE_TRAP;
		f->raw = true;
		return;
	}
	if (trapped && (trap.bypass_vlan || cmd != PPE_CMD_DROP) &&
	    (trap.bypass_stp || stp == PPE_CST_FORWARDING)) {
		cmd = trap.cmd;
		code = PPE_MODEL_CODE_TRAP;
	} else if (stp != PPE_CST_FORWARDING) {
		return;
	}

	if (!trapped && (cmd == PPE_CMD_FORWARD || cmd == PPE_CMD_COPY)) {
		i = ppe_model_l3_look(m, port, d, len, t.len,
				      tagged, f);
		if (i == PPE_CMD_TO_CPU) {
			f->ports = BIT(PPE_PORT_CPU);
			if (!f->hit) {
				f->code = f->code ?: PPE_MODEL_CODE_TRAP;
				f->raw = true;
			}
		} else if (i == PPE_CMD_FORWARD) {
			f->copy = cmd == PPE_CMD_COPY ? code : 0;
		}
		if (i >= 0)
			return;
	}

	f->ports = ppe_model_look_up(m, d, len, &vsi, f, &da, &known);
	f->ports &= vsi.members & ~ppe_model_closed(m, port, number ? named : port);
	if (!ppe_model_meter(m, port, ppe_model_kind(d, known), len))
		cmd = PPE_CMD_DROP;
	switch (ppe_model_cmd(cmd, da)) {
	case PPE_CMD_DROP:
		f->ports = 0;
		break;
	case PPE_CMD_TO_CPU:
		f->ports = BIT(PPE_PORT_CPU);
		f->code = code;
		f->raw = true;
		f->number = 0;
		break;
	case PPE_CMD_COPY:
		/*
		 * Seen on an IPQ8074: the host gets it with the code, and once
		 * more without if the frame is for the host as well.
		 */
		f->copy = cmd == PPE_CMD_COPY ? code :
			  is_multicast_ether_addr(d) ? EDMA_CODE_GROUP :
						       PPE_MODEL_CODE_TRAP;
		break;
	}
}

/* How a frame leaves a port: without its C-tag, with one, or as it came */
static u32 ppe_model_tag_mode(struct ppe_model *m, unsigned int port, u8 vsi)
{
	u32 cfg = *ppe_model_entry(m, PPE_TBL_PORT_EG_VLAN, port);

	if (cfg & PPE_EG_VLAN_BY_VSI)
		return *ppe_model_entry(m, PPE_TBL_EG_VSI_TAG, vsi) >>
		       (2 * port) & 3;

	return FIELD_GET(PPE_EG_VLAN_CTAG, cfg);
}

/**
 * ppe_model_keeps_stag() - whether an S-tag leaves with its frame
 * @m: the model
 * @port: where the frame leaves, the host's port among them
 *
 * Seen on an IPQ8074: a port of the edge takes the tag off that the parser saw.
 * One that it did not see is part of the data.
 *
 * Return: true for a port of the core.
 */
bool ppe_model_keeps_stag(struct ppe_model *m, unsigned int port)
{
	return *ppe_model_entry(m, PPE_TBL_PORT_EG_VLAN, port) & BIT(0);
}

/*
 * The first egress rule for a frame of a domain, and what it does. The tags are
 * those that the frame has behind the rules of the entry.
 */
static bool ppe_model_eg_rule(struct ppe_model *m, unsigned int port, u8 vsi,
			      const struct ppe_model_tags *t,
			      struct ppe_eg_xlt_action *a)
{
	struct ppe_eg_xlt_rule r;
	unsigned int i;

	for (i = 0; i < m->ppe->tbl[PPE_TBL_EG_XLT_RULE].count; i++) {
		const u32 *w = ppe_model_entry(m, PPE_TBL_EG_XLT_RULE, i);

		if (!(w[0] & BIT(0)))
			continue;
		ppe_unpack_eg_xlt_rule(w, &r);
		if (!(r.ports & BIT(port)) ||
		    (r.vsi_en && (!r.vsi_valid || r.vsi != vsi)) ||
		    !(r.s_fmt & ppe_model_fmt(t->s, t->s_tci)) ||
		    !(r.c_fmt & ppe_model_fmt(t->c, t->c_tci)) ||
		    (r.c_vid_en && r.c_vid != (t->c_tci & VLAN_VID_MASK)))
			continue;
		if (r.s_vid_en || r.s_pcp_en || r.s_dei_en || r.c_pcp_en ||
		    r.c_dei_en)
			ppe_model_bad(m, "an egress rule in a way that the model does not know");
		ppe_unpack_eg_xlt_action(ppe_model_entry(m, PPE_TBL_EG_XLT_ACTION,
							 i), a);
		if (a->s_vid_cmd || a->s_pcp_en || a->s_dei_en || a->c_pcp_en ||
		    a->c_dei_en)
			ppe_model_bad(m, "an egress action in a way that the model does not know");
		return true;
	}

	return false;
}

/**
 * ppe_model_l2_edit() - a frame as it leaves
 * @m: the model
 * @port: by this port, the host's among them
 * @d: the frame as it came
 * @len: its length
 * @f: what ppe_model_l2_look() says about it
 *
 * The caller holds the model's lock.
 *
 * Return: the frame, or NULL if there is no memory.
 */
struct sk_buff *ppe_model_l2_edit(struct ppe_model *m, unsigned int port, const u8 *d,
				  unsigned int len, const struct ppe_model_fwd *f)
{
	unsigned int at = 2 * ETH_ALEN, mode;
	struct ppe_eg_xlt_action a;
	struct ppe_model_tags t = f->now;
	struct sk_buff *skb;
	u16 prio;

	skb = alloc_skb(max(len + 2 * VLAN_HLEN, ETH_ZLEN), GFP_ATOMIC);
	if (!skb)
		return NULL;

	if (f->raw && port == PPE_PORT_CPU) {
		skb_put_data(skb, d, len);
		return skb;
	}

	skb_put_data(skb, d, at);
	/* Assumed, not seen: so has the copy of a routed one. */
	if (f->hit || f->routed)
		ppe_model_hop_tags(m, f->flow, &t);
	/* Assumed, not seen: a tag that is given back has the old priority. */
	prio = t.c_tci & ~VLAN_VID_MASK;
	mode = ppe_model_tag_mode(m, port, f->vsi);
	if (f->direct || f->hit || f->routed) {
		mode = PPE_EG_TAG_UNMODIFIED;
	} else if (mode == PPE_EG_TAG_UNTOUCHED) {
		/* As it came. Seen on an IPQ8074 for the host */
		ppe_model_tags_get(m, f->from, d, &t);
	}
	if (t.s && (f->direct || port == PPE_PORT_CPU || ppe_model_keeps_stag(m, port)))
		put_unaligned_be32(ETH_P_8021AD << 16 | t.s_tci,
				   skb_put(skb, VLAN_HLEN));

	if (mode == PPE_EG_TAG_TAGGED) {
		t.c = true;
		t.c_tci = prio | f->vid;
	} else if (mode == PPE_EG_TAG_UNTAGGED) {
		t.c = false;
	}
	/* Seen on an IPQ8074: a routed frame does not meet the rule of the domain it was in. */
	if (!f->hit && !f->routed && !f->direct && mode != PPE_EG_TAG_UNTOUCHED &&
	    ppe_model_eg_rule(m, port, f->vsi, &t, &a) && a.c_vid_cmd) {
		t.c = a.c_vid_cmd == PPE_XLT_VID_SET;
		t.c_tci = prio | a.c_vid;
	}
	if (t.c)
		put_unaligned_be32(ETH_P_8021Q << 16 | t.c_tci,
				   skb_put(skb, VLAN_HLEN));
	at = t.len - 2;
	/* From the type on */
	ppe_model_acl_mark(f, skb_put_data(skb, d + at, len - at) + 2, t.type);

	return skb;
}

static void ppe_model_l2_send(struct ppe_model *m, unsigned int port,
			      const u8 *d, unsigned int len,
			      const struct ppe_model_fwd *f)
{
	bool ip = f->now.type == htons(ETH_P_IP) || f->now.type == htons(ETH_P_IPV6);
	unsigned int prio = 0, hash = 0;
	struct sk_buff *skb = f->routed ?
			      ppe_model_l3_send(m, d, f, &port, &prio, &hash) :
			      ppe_model_l2_edit(m, port, d, len, f);

	if (!skb)
		return;
	if (!f->routed)
		prio = ppe_model_prio(m, f, ip ? d + f->now.len : NULL);
	if (skb->len < ETH_ZLEN)
		skb_put_zero(skb, ETH_ZLEN - skb->len);

	*PPE_MODEL_CB(skb) = (struct ppe_model_cb) {
		.port = port, .from = f->source, .hw = true, .prio = prio,
		.flow = f->routed ? f->flow + 1 : 0,
	};
	if (port >= 64 || m->slow & BIT(port))
		ppe_model_queue_put(m, skb, port, prio, hash);
	else if (ppe_model_port_pays(m, port))
		ppe_model_leave(m, skb);
	else
		kfree_skb(skb);
}

/*
 * The copies that rules want of a frame as it came. Assumed, not seen: also of one that
 * is dropped.
 */
static void ppe_model_l2_mirror(struct ppe_model *m, unsigned int port, const u8 *d,
				unsigned int len)
{
	u32 to = FIELD_GET(PPE_MIRROR_IN, *ppe_model_entry(m, PPE_TBL_MIRROR, 0));
	struct sk_buff *skb;

	if (to >= PPE_PORTS) {
		ppe_model_bad(m, "copies for a port there is not");
		return;
	}
	skb = alloc_skb(max(len, ETH_ZLEN), GFP_ATOMIC);
	if (!skb)
		return;
	skb_put_data(skb, d, len);
	if (skb->len < ETH_ZLEN)
		skb_put_zero(skb, ETH_ZLEN - skb->len);
	*PPE_MODEL_CB(skb) = (struct ppe_model_cb) { .port = to, .from = port, .hw = true };
	if (to == PPE_PORT_CPU) {
		PPE_MODEL_CB(skb)->code = EDMA_CODE_COPY_IN;
		__skb_queue_tail(&m->copies, skb);
		return;
	}
	ppe_model_leave(m, skb);
}

/**
 * ppe_model_l2_pass() - a frame goes through the switch once
 * @m: the model
 * @port: the port
 * @named: the one that its preheader names, as for ppe_model_l2_look()
 * @d: the frame, without its checksum
 * @len: its length
 * @ring: receive ring for a copy for the host
 * @f: zeroed at first. With it a frame that found no room can be tried again.
 *
 * Return: false if there is no room for that copy. The others have left.
 */
bool ppe_model_l2_pass(struct ppe_model *m, unsigned int port,
		       unsigned int named, const u8 *d, unsigned int len,
		       unsigned int ring, struct ppe_model_fwd *f)
{
	struct ppe_model_rx info = { .port = named >= PPE_PORTS ? named : port };
	struct sk_buff *skb = NULL;
	bool done = true;
	unsigned int i;

	scoped_guard(spinlock_irqsave, &m->lock) {
		if (!f->sent) {
			ppe_model_l2_look(m, port, named, d, len, f);
			f->host = !!f->copy + !!(f->ports & BIT(PPE_PORT_CPU));
			if (f->mirror)
				ppe_model_l2_mirror(m, port, d, len);
			if (f->routed)
				ppe_model_l2_send(m, 0, d, len, f);
			for (i = 1; i < PPE_PORTS; i++)
				if (f->ports & BIT(i))
					ppe_model_l2_send(m, i, d, len, f);
			f->sent = true;
		}
		if (f->copy || f->ports & BIT(PPE_PORT_CPU))
			skb = ppe_model_l2_edit(m, PPE_PORT_CPU, d, len, f);
	}
	ppe_model_copies_run(m);
	if (!skb)
		return true;
	if (f->queue)
		ring = ppe_model_ring_of(m, f->queue - 1);
	else if (f->number)
		ring = ppe_model_ring_of(m, ppe_model_queue_of(m, f->number, 0, 0));
	if (f->match) {
		info.hash_type = EDMA_RXPH_HASH_FLOW;
		info.hash = f->flow;
	}
	if (f->copy) {
		info.cpu_code = f->copy;
		done = ppe_model_edma_rx(m, ring, skb->data, skb->len, &info);
		if (done)
			f->copy = 0;
	}
	if (done && f->ports & BIT(PPE_PORT_CPU)) {
		info.cpu_code = f->code;
		info.number = f->number;
		done = ppe_model_edma_rx(m, ring, skb->data, skb->len, &info);
	}
	kfree_skb(skb);

	return done;
}

/* A frame comes in at a port, and what follows from that happens at once. */
bool ppe_model_l2_rx(struct ppe_model *m, unsigned int port, const u8 *d,
		     unsigned int len, unsigned int ring,
		     struct ppe_model_fwd *f)
{
	bool done = ppe_model_l2_pass(m, port, port, d, len, ring, f);

	ppe_model_queues_run(m);

	return done;
}

/* The timer of the bridge has run out once. Assumed: an entry lasts for two. */
void ppe_model_l2_age(struct ppe_model *m)
{
	struct ppe_fdb e;
	unsigned int i;

	guard(spinlock_irqsave)(&m->lock);

	if (!(*ppe_model_entry(m, PPE_TBL_L2_GLOBAL, 0) & PPE_L2_AGE))
		return;
	for (i = 0; i < PPE_FDB_ENTRIES; i++) {
		ppe_unpack_fdb(m->fdb[i], &e);
		if (!e.valid || e.age == PPE_FDB_AGE_STATIC)
			continue;
		if (--e.age)
			ppe_pack_fdb(m->fdb[i], &e);
		else
			memset(m->fdb[i], 0, sizeof(m->fdb[i]));
	}
}
