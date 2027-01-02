// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Bridging. A frame belongs to a domain (VSI), which has members and a set of
 * ports that get what no port has learned. A bridge is one domain, or one per
 * VLAN when it filters them.
 *
 * The tables are a function of the state in struct ppe_l2: whatever changes
 * there, ppe_l2_apply() works all of it out again and writes what differs. So
 * no order of events leaves something behind.
 */

#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/rtnetlink.h>
#include <net/switchdev.h>

#include "ppe_flow.h"
#include "ppe_port.h"

/*
 * The rules for what no other one takes. The lowest number wins, and both are
 * behind the range that ppe_soc.c hands out.
 */
#define PPE_XLT_STAG		62
#define PPE_XLT_REST		63

#define PPE_AGE_UNIT		8	/* seconds */
#define PPE_AGE_DEFAULT		300

/*
 * A port may send this part of its rate as broadcasts and to addresses that
 * nobody has learned, and so much at once.
 */
#define PPE_STORM_PERCENT	1
#define PPE_STORM_BURST		65536

/* Destinations from here on are bonds */
#define PPE_DST_LAG(_i)		(32 + (_i))

/* What an entry of APP_CTRL does with a frame */
#define PPE_CTRL_LINK_LOCAL	0
#define PPE_CTRL_GROUPS		1
#define PPE_PROTO_IGMP		BIT(2)
#define PPE_PROTO_MLD		BIT(6)

#define PPE_LINK_LOCALS		16

/* Writing what differs */

static void ppe_sync(struct ppe *ppe, enum ppe_tbl_id id, u32 i, const u32 *w)
{
	u32 was[PPE_TBL_MAX_WORDS];

	ppe_tbl_get(ppe, id, i, was);
	if (memcmp(was, w, ppe->tbl[id].words * sizeof(u32)))
		ppe_tbl_set(ppe, id, i, w);
}

static void ppe_sync_reg(struct ppe *ppe, enum ppe_tbl_id id, u32 i, u32 val)
{
	ppe_sync(ppe, id, i, &val);
}

static void ppe_sync_bits(struct ppe *ppe, enum ppe_tbl_id id, u32 i, u32 mask,
			  u32 val)
{
	u32 was;

	ppe_tbl_get(ppe, id, i, &was);
	if ((was & mask) != val)
		ppe_reg_update(ppe, id, i, mask, val);
}

/* Bonds */

/*
 * The ports a bond sends through. Without a link it has none, and what goes to
 * a port without a link is dropped there.
 */
static u8 ppe_lag_active(struct ppe *ppe, const struct ppe_lag *lag)
{
	struct ppe_port *port;
	u8 active = 0;

	for_each_ppe_port(ppe, port)
		if (port->l2.lag == lag && port->l2.lag_tx)
			active |= BIT(port->id);

	return active ?: lag->ports;
}

/* A bond gets one copy of a frame, through one of its ports. */
static u8 ppe_l2_copies(struct ppe *ppe, u8 ports)
{
	unsigned int i;

	for (i = 0; i < PPE_LAGS; i++) {
		const struct ppe_lag *lag = &ppe->l2->lags[i];

		if (!(ports & lag->ports))
			continue;
		ports &= ~lag->ports;
		ports |= BIT(__ffs(ppe_lag_active(ppe, lag)));
	}

	return ports;
}

/* The table has a place per hash value. The active ports take turns at them. */
static void ppe_l2_lags_apply(struct ppe *ppe)
{
	unsigned int i, n;
	u32 hash = 0;

	for (i = 0; i < PPE_LAGS; i++) {
		const struct ppe_lag *lag = &ppe->l2->lags[i];
		unsigned long active;
		unsigned int port = PPE_PORTS;
		u32 val = 0;

		hash |= lag->hash;
		active = lag->ports ? ppe_lag_active(ppe, lag) : 0;
		for (n = 0; active && n < 8; n++) {
			port = find_next_bit(&active, PPE_PORTS, port + 1);
			if (port >= PPE_PORTS)
				port = __ffs(active);
			val |= port << (4 * n);
		}
		ppe_sync_reg(ppe, PPE_TBL_TRUNK_MEMBER, i, val);
		ppe_sync_reg(ppe, PPE_TBL_TRUNK_FILTER, i, lag->ports);
	}
	ppe_sync_reg(ppe, PPE_TBL_TRUNK_HASH, 0, hash);
}

/* VLANs */

static bool ppe_vlan_active(const struct ppe_bridge *b,
			    const struct ppe_vlan *v)
{
	return v->ports && b->filtering == !!v->vid;
}

static int ppe_vlan_take(struct ppe *ppe, struct ppe_vlan *v)
{
	int ret;

	if (v->vsi < 0) {
		ret = ppe_res_get(ppe, PPE_RES_VSI, 1, 1, "bridge");
		if (ret < 0)
			return ret;
		v->vsi = ret;
	}
	if (v->vid && v->rule < 0) {
		ret = ppe_res_get(ppe, PPE_RES_XLT_PORT, 1, 1, "vlan");
		if (ret < 0)
			return ret;
		v->rule = ret;
	}
	if (v->pvid && v->rule_pvid < 0) {
		ret = ppe_res_get(ppe, PPE_RES_XLT_PORT, 1, 1, "pvid");
		if (ret < 0)
			return ret;
		v->rule_pvid = ret;
	}

	return 0;
}

/* A rule never works with the action of the one that had its number before. */
static void ppe_rule_apply(struct ppe *ppe, u32 i,
			   const struct ppe_xlt_rule *rule,
			   const struct ppe_xlt_action *action)
{
	u32 r[PPE_WORDS_xlt_rule] = {}, a[PPE_WORDS_xlt_action] = {};
	u32 was[PPE_WORDS_xlt_action];

	if (rule->ports) {
		ppe_pack_xlt_rule(r, rule);
		ppe_pack_xlt_action(a, action);
	}
	ppe_tbl_get(ppe, PPE_TBL_XLT_ACTION, i, was);
	if (memcmp(was, a, sizeof(a))) {
		ppe_tbl_clear(ppe, PPE_TBL_XLT_RULE, i);
		ppe_tbl_set(ppe, PPE_TBL_XLT_ACTION, i, a);
	}
	ppe_sync(ppe, PPE_TBL_XLT_RULE, i, r);
}

static void ppe_rule_put(struct ppe *ppe, s8 *rule)
{
	if (*rule < 0)
		return;

	ppe_tbl_clear(ppe, PPE_TBL_XLT_RULE, *rule);
	ppe_res_put(ppe, PPE_RES_XLT_PORT, *rule, 1);
	*rule = -1;
}

/*
 * The tag stays on the frame: the domain says where it goes, and each port takes the tag
 * off or leaves it. The host gets a frame without a tag as it came.
 */
static void ppe_vlan_rules_apply(struct ppe *ppe, const struct ppe_bridge *b,
				 const struct ppe_vlan *v)
{
	struct ppe_xlt_rule rule = {
		.valid = 1,
		.s_fmt = PPE_FMT_UNTAGGED,
		.c_fmt = PPE_FMT_TAGGED,
		.c_vid_en = 1,
		.c_vid = v->vid,
	};
	struct ppe_xlt_action action = {
		.vsi_en = 1,
		.vsi = v->vsi,
	};
	bool active = ppe_vlan_active(b, v);

	if (v->rule >= 0) {
		rule.ports = active ? v->ports : 0;
		ppe_rule_apply(ppe, v->rule, &rule, &action);
	}
	if (v->rule_pvid >= 0) {
		rule.ports = active ? v->ports & v->pvid : 0;
		rule.c_fmt = PPE_FMT_UNTAGGED | PPE_FMT_PRIO_TAGGED;
		rule.c_vid_en = 0;
		rule.c_vid = 0;
		ppe_rule_apply(ppe, v->rule_pvid, &rule, &action);
	}
}

/* Ports of a set on which the bridge has set a flag */
static u8 ppe_l2_flagged(struct ppe *ppe, u8 ports, unsigned long flag)
{
	struct ppe_port *port;

	for_each_ppe_port(ppe, port)
		if (!(port->l2.flags & flag))
			ports &= ~BIT(port->id);

	return ports;
}

/*
 * Give a tag to the frames of a domain that leave by some ports and have none. The rule
 * has the number of the domain.
 */
static void ppe_domain_tag_apply(struct ppe *ppe, u8 vsi, u8 ports, u16 vid)
{
	struct ppe_eg_xlt_rule rule = {
		.valid = 1,
		.ports = ports,
		.vsi_en = 1,
		.vsi = vsi,
		.vsi_valid = 1,
		.s_fmt = PPE_FMT_UNTAGGED,
		.c_fmt = PPE_FMT_UNTAGGED | PPE_FMT_PRIO_TAGGED,
	};
	struct ppe_eg_xlt_action action = {
		.c_vid_cmd = PPE_XLT_VID_SET,
		.c_vid = vid,
	};
	u32 w[PPE_WORDS_eg_xlt_action] = {};

	if (ports)
		ppe_pack_eg_xlt_action(w, &action);
	ppe_sync(ppe, PPE_TBL_EG_XLT_ACTION, vsi, w);
	memset(w, 0, sizeof(w));
	if (ports)
		ppe_pack_eg_xlt_rule(w, &rule);
	ppe_sync(ppe, PPE_TBL_EG_XLT_RULE, vsi, w);
}

static void ppe_vlan_domain_apply(struct ppe *ppe, const struct ppe_bridge *b,
				  const struct ppe_vlan *v)
{
	u8 host = v->host ? BIT(PPE_PORT_CPU) : 0;
	u32 tags = PPE_EG_VSI_TAG_DEFAULT;
	u32 w[PPE_WORDS_vsi];
	struct ppe_vsi e = {
		.members = v->ports | host,
		.learn = b->ageing > 0,
		.move_learn = b->ageing > 0,
	};
	struct ppe_vsi part, was;
	unsigned int i;

	if (v->vsi < 0 || !ppe_vlan_active(b, v))
		return;

	e.uuc = ppe_l2_copies(ppe, ppe_l2_flagged(ppe, v->ports, BR_FLOOD)) |
		host;
	e.umc = ppe_l2_copies(ppe, ppe_l2_flagged(ppe, v->ports,
						  BR_MCAST_FLOOD)) | host;
	/*
	 * Who gets a frame to a group that nobody has joined depends on the
	 * address. The bridge decides that.
	 */
	if (b->queriers) {
		e.umc = BIT(PPE_PORT_CPU);
		e.members |= BIT(PPE_PORT_CPU);
	}
	e.bc = ppe_l2_copies(ppe, ppe_l2_flagged(ppe, v->ports,
						 BR_BCAST_FLOOD)) | host;

	/*
	 * A port that leaves is out before its tag goes, and one that joins is in once
	 * it has it. In between its frames would go into the VLAN of untagged ones.
	 */
	ppe_entry_get(ppe, VSI, v->vsi, vsi, &was);
	part = e;
	part.members &= was.members;
	part.uuc &= was.members;
	part.umc &= was.members;
	part.bc &= was.members;
	ppe_pack_vsi(w, &part);
	ppe_sync(ppe, PPE_TBL_VSI, v->vsi, w);

	for (i = 1; v->vid && i < PPE_PORTS; i++)
		if (v->ports & v->untagged & BIT(i))
			tags &= ~(3 << (2 * i));
	ppe_domain_tag_apply(ppe, v->vsi, v->vid ? v->ports & ~v->untagged : 0,
			     v->vid);
	ppe_sync_reg(ppe, PPE_TBL_EG_VSI_TAG, v->vsi, tags);

	ppe_pack_vsi(w, &e);
	ppe_sync(ppe, PPE_TBL_VSI, v->vsi, w);
}

/* Interfaces outside every bridge */

/* All of a domain's frames go to the host, but for those that a flow takes. */
static void ppe_iface_take(struct ppe *ppe, u8 *vsi, bool wanted, u16 vid)
{
	const struct ppe_res *res = &ppe->res[PPE_RES_VSI];
	u32 w[PPE_WORDS_vsi];
	int ret;

	if (!wanted)
		return;

	if (!*vsi) {
		if (ppe_res_used(ppe, PPE_RES_VSI) + ppe->l2->spare >=
		    res->count)
			return;
		ret = ppe_res_get(ppe, PPE_RES_VSI, 1, 1, "interface");
		if (ret < 0)
			return;
		*vsi = ret;
	}

	ppe_tbl_get(ppe, PPE_TBL_VSI, PPE_VSI_ALONE, w);
	ppe_sync(ppe, PPE_TBL_VSI, *vsi, w);
	ppe_sync_reg(ppe, PPE_TBL_EG_VSI_TAG, *vsi, PPE_EG_VSI_TAG_DEFAULT);
	/* The host gets back the tag that was taken off at the entry. */
	if (vid)
		ppe_domain_tag_apply(ppe, *vsi, BIT(PPE_PORT_CPU), vid);
}

/* The first round of a packet took one off its TTL, the second is to leave it. */
static void ppe_iface_ttl(struct ppe *ppe, u8 vsi, bool keep)
{
	u32 w[PPE_WORDS_in_l3_if];
	struct ppe_in_l3_if in;

	ppe_entry_get(ppe, IN_L3_IF, vsi, in_l3_if, &in);
	in.keep_ttl = keep;
	ppe_pack_in_l3_if(w, &in);
	ppe_sync(ppe, PPE_TBL_IN_L3_IF, vsi, w);
}

/* Nothing names the domain any more. */
static void ppe_iface_drop(struct ppe *ppe, u8 vsi)
{
	ppe_tbl_clear(ppe, PPE_TBL_VSI, vsi);
	ppe_tbl_clear(ppe, PPE_TBL_EG_XLT_RULE, vsi);
	ppe_iface_ttl(ppe, vsi, false);
	ppe->l2->stale |= BIT(vsi);
}

static void ppe_iface_put(struct ppe *ppe, u8 *vsi, bool wanted)
{
	if (wanted || !*vsi)
		return;

	ppe_iface_drop(ppe, *vsi);
	*vsi = PPE_VSI_ALONE;
}

/* Does it need a domain of its own? */
static bool ppe_lane_alone(const struct ppe_lane *l)
{
	return l->again || (rcu_access_pointer(l->dev) && !l->bridged);
}

/*
 * A domain is what tells the flows that enter by one interface from those that
 * enter by another.
 */
static void ppe_ifaces_apply(struct ppe *ppe, bool take)
{
	struct ppe_port *port;
	struct ppe_upper *u;
	struct ppe_lane *l;
	unsigned int i;
	bool wanted;

	for_each_ppe_port(ppe, port) {
		wanted = !port->l2.br && !port->l2.lag;
		if (take)
			ppe_iface_take(ppe, &port->l2.vsi, wanted, 0);
		else
			ppe_iface_put(ppe, &port->l2.vsi, wanted);
	}

	for (i = 0; i < PPE_LAGS; i++) {
		struct ppe_lag *lag = &ppe->l2->lags[i];

		wanted = lag->ports &&
			 !ppe_port_next(ppe, __ffs(lag->ports))->l2.br;
		if (take)
			ppe_iface_take(ppe, &lag->vsi, wanted, 0);
		else
			ppe_iface_put(ppe, &lag->vsi, wanted);
	}

	list_for_each_entry(u, &ppe->l2->uppers, list) {
		wanted = u->ports && u->vid && !u->stag &&
			 !(u->ports & ppe->l2->keep_tags);
		if (take)
			ppe_iface_take(ppe, &u->vsi, wanted, u->vid);
		else
			ppe_iface_put(ppe, &u->vsi, wanted);
	}

	for_each_ppe_lane(ppe, l) {
		wanted = ppe_lane_alone(l);
		if (take)
			ppe_iface_take(ppe, &l->own, wanted, 0);
		else
			ppe_iface_put(ppe, &l->own, wanted);
	}
}

/*
 * Frames of a VLAN interface are the host's, though the port is in a bridge. The
 * switch finds no PPPoE session behind a tag, so that is taken off.
 */
static void ppe_uppers_apply(struct ppe *ppe)
{
	struct ppe_upper *u;

	list_for_each_entry(u, &ppe->l2->uppers, list) {
		struct ppe_xlt_rule rule = {
			.valid = 1,
			.ports = u->ports,
			.s_fmt = u->stag ? PPE_FMT_TAGGED : PPE_FMT_UNTAGGED,
			.s_vid_en = u->stag,
			.s_vid = u->stag ? u->vid : 0,
			.c_fmt = u->stag ? PPE_FMT_ANY : PPE_FMT_TAGGED,
			.c_vid_en = !u->stag,
			.c_vid = u->stag ? 0 : u->vid,
		};
		struct ppe_xlt_action action = {
			.vsi_en = 1,
			.vsi = u->vsi,
			.c_vid_cmd = u->vsi ? PPE_XLT_VID_DEL : 0,
		};

		if (u->rule >= 0)
			ppe_rule_apply(ppe, u->rule, &rule, &action);
	}
}

/* The domain of a frame with the tag it has then, as the other rules have it */
static void ppe_retag_domain(struct ppe *ppe, const struct ppe_retag *t,
			     struct ppe_xlt_action *action)
{
	const struct ppe_port *port = ppe_port_next(ppe, t->port);
	const struct ppe_bridge *b = port->l2.br;
	const struct ppe_upper *u;
	const struct ppe_vlan *v;

	list_for_each_entry(u, &ppe->l2->uppers, list) {
		if (!(u->ports & BIT(t->port)) || !t->vid || u->vid != t->vid ||
		    u->stag != t->stag)
			continue;
		action->vsi_en = 1;
		action->vsi = u->vsi;
		if (u->vsi)
			action->c_vid_cmd = PPE_XLT_VID_DEL;
		return;
	}
	if (!b || !b->filtering)
		return;

	action->vsi_en = 1;
	action->vsi = t->stag ? PPE_VSI_ALONE : PPE_VSI_NOWHERE;
	if (t->stag)
		return;
	list_for_each_entry(v, &b->vlans, list)
		if (ppe_vlan_active(b, v) && v->ports & BIT(t->port) &&
		    (t->vid ? v->vid == t->vid : v->pvid & BIT(t->port)))
			action->vsi = v->vsi;
}

/*
 * Changes of tags come before the ports' rules. One more moves others down, so these
 * are written from the last to the first, and the other way round when one goes: none
 * is ever missing.
 */
static void ppe_retags_apply(struct ppe *ppe)
{
	const unsigned int first = ppe->res[PPE_RES_XLT_TC].base;
	struct ppe_l2 *l2 = ppe->l2;
	bool more = l2->retag_count > l2->retag_used;
	unsigned int n, i;

	while (l2->retag_used < l2->retag_count) {
		ppe_res_get(ppe, PPE_RES_XLT_TC, 1, 1, "tc");
		l2->retag_used++;
	}
	for (n = 0; n < l2->retag_used; n++) {
		struct ppe_xlt_rule rule = {};
		struct ppe_xlt_action action = {};

		i = more ? l2->retag_used - 1 - n : n;
		if (i < l2->retag_count) {
			rule = l2->retags[i].from;
			rule.ports = BIT(l2->retags[i].port);
			action = l2->retags[i].to;
			ppe_retag_domain(ppe, &l2->retags[i], &action);
		}
		ppe_rule_apply(ppe, first + i, &rule, &action);
	}
	while (l2->retag_used > l2->retag_count)
		ppe_res_put(ppe, PPE_RES_XLT_TC, first + --l2->retag_used, 1);
}

/*
 * Ports with a bridge that filters. To the bridge a frame with an S-tag has no
 * tag, and it puts its own in front of that one. The switch would put it
 * behind, so the host forwards such frames. Those that reach the last rule are
 * not dropped by it: the traps for the host come later.
 */
static void ppe_rest_apply(struct ppe *ppe)
{
	struct ppe_xlt_rule rule = {
		.valid = 1,
		.s_fmt = PPE_FMT_TAGGED | PPE_FMT_PRIO_TAGGED,
		.c_fmt = PPE_FMT_ANY,
	};
	struct ppe_xlt_action action = {
		.vsi_en = 1,
		.vsi = PPE_VSI_ALONE,
	};
	struct ppe_port *port;

	for_each_ppe_port(ppe, port)
		if (port->l2.br && port->l2.br->filtering)
			rule.ports |= BIT(port->id);
	ppe_rule_apply(ppe, PPE_XLT_STAG, &rule, &action);

	rule.s_fmt = PPE_FMT_ANY;
	action.vsi = PPE_VSI_NOWHERE;
	ppe_rule_apply(ppe, PPE_XLT_REST, &rule, &action);
}

/* Ports */

static u32 ppe_port_stp(const struct ppe_port *port)
{
	if (!port->l2.br)
		return PPE_CST_FORWARDING;

	switch (port->l2.stp) {
	case BR_STATE_FORWARDING:
		return PPE_CST_FORWARDING;
	case BR_STATE_LEARNING:
		return PPE_CST_LEARNING;
	case BR_STATE_LISTENING:
	case BR_STATE_BLOCKING:
		return PPE_CST_BLOCKING;
	default:
		return PPE_CST_DISABLED;
	}
}

/*
 * A port of an active-backup bond that is not the active one: the bond drops
 * what arrives there, so the switch may neither forward it nor learn from it.
 */
static bool ppe_port_waits(struct ppe *ppe, const struct ppe_port *port)
{
	return port->l2.lag && port->l2.lag->backup &&
	       !(ppe_lag_active(ppe, port->l2.lag) & BIT(port->id));
}

/*
 * The bridge hears of an address that moves to another port, and the flows to
 * it follow. A locked port learns nothing: frames from an address the bridge
 * did not enter go to the bridge, which drops them or enters it as locked.
 */
static u32 ppe_port_learning(struct ppe *ppe, const struct ppe_port *port)
{
	if (!port->l2.br || ppe_port_waits(ppe, port))
		return 0;

	if (port->l2.flags & BR_PORT_LOCKED)
		return FIELD_PREP(PPE_BRIDGE_NEW_CMD, PPE_CMD_TO_CPU) |
		       FIELD_PREP(PPE_BRIDGE_MOVE_CMD, PPE_CMD_TO_CPU);

	if (port->l2.flags & BR_LEARNING)
		return PPE_BRIDGE_LEARN | PPE_BRIDGE_MOVE_LEARN |
		       FIELD_PREP(PPE_BRIDGE_MOVE_CMD, PPE_CMD_COPY);

	return 0;
}

/* The ports that frames of a port may leave by */
static u8 ppe_port_reach(struct ppe *ppe, const struct ppe_port *port)
{
	u8 all = GENMASK(ppe->soc->ports - 1, 0);

	if (ppe_port_waits(ppe, port))
		return BIT(PPE_PORT_CPU);

	if (port->l2.br && port->l2.flags & BR_ISOLATED)
		return all & ~ppe_l2_flagged(ppe, port->l2.br->ports,
					     BR_ISOLATED);

	return all;
}

static const struct ppe_vlan *ppe_port_vlan(const struct ppe_port *port)
{
	const struct ppe_vlan *v;

	if (port->l2.br)
		list_for_each_entry(v, &port->l2.br->vlans, list)
			if (ppe_vlan_active(port->l2.br, v) &&
			    (v->vid ? v->pvid : v->ports) & BIT(port->id))
				return v;

	return NULL;
}

/* It has a VLAN interface, whose frames stay out of the bridge. */
static bool ppe_port_has_upper(struct ppe *ppe, const struct ppe_port *port)
{
	const struct ppe_upper *u;

	list_for_each_entry(u, &ppe->l2->uppers, list)
		if (u->ports & BIT(port->id))
			return true;

	return false;
}

/*
 * Limit what of a port's frames goes everywhere. Outside a bridge the switch
 * knows no address, so there all unicasts are unknown to it, and none is
 * flooded. Multicasts are not in it: a TV stream is one that nobody has joined
 * as long as the bridge does not snoop.
 */
static void ppe_port_storm_apply(struct ppe *ppe, const struct ppe_port *port)
{
	struct ppe_port_meter m = {
		.enable = 1,
		.frames = PPE_METER_BROADCAST,
		.mode = 1,
	};
	u32 w[PPE_WORDS_port_meter] = {};
	struct ppe_bucket b;

	if (port->l2.br && !ppe_port_has_upper(ppe, port))
		m.frames |= PPE_METER_UNKNOWN_UNICAST;

	if (port->l2.speed && !ppe_bucket(ppe, PPE_BUCKET_METER,
					  port->l2.speed * 10000ULL *
					  PPE_STORM_PERCENT,
					  PPE_STORM_BURST, &b)) {
		m.unit = b.unit;
		m.cir = b.rate;
		m.cbs = b.burst;
		ppe_pack_port_meter(w, &m);
	}
	ppe_sync(ppe, PPE_TBL_PORT_METER, port->id, w);
}

static void ppe_port_l2_apply(struct ppe *ppe, struct ppe_port *port)
{
	bool filtering = port->l2.br && port->l2.br->filtering;
	const struct ppe_vlan *v = ppe_port_vlan(port);
	struct ppe_l3_port l3 = { .vsi_valid = 1 };
	u32 w[PPE_WORDS_l3_port];
	u32 trunk = 0;

	if (filtering)
		l3.vsi = PPE_VSI_NOWHERE;
	else if (v)
		l3.vsi = v->vsi;
	else
		l3.vsi = port->l2.lag ? port->l2.lag->vsi : port->l2.vsi;
	ppe_pack_l3_port(w, &l3);
	ppe_sync(ppe, PPE_TBL_L3_PORT, port->id, w);

	ppe_sync_bits(ppe, PPE_TBL_PORT_VLAN_CFG, port->id, PPE_VLAN_MISS_CMD,
		      filtering ? FIELD_PREP(PPE_VLAN_MISS_CMD, PPE_CMD_DROP) :
				  0);
	ppe_sync_bits(ppe, PPE_TBL_PORT_EG_VLAN, port->id, PPE_EG_VLAN_BY_VSI,
		      filtering ? PPE_EG_VLAN_BY_VSI : 0);

	if (port->l2.lag)
		trunk = PPE_TRUNK_EN |
			FIELD_PREP(PPE_TRUNK_ID, port->l2.lag - ppe->l2->lags);
	ppe_sync_reg(ppe, PPE_TBL_PORT_TRUNK, port->id, trunk);

	ppe_sync_reg(ppe, PPE_TBL_CST_STATE, port->id, ppe_port_stp(port));
	ppe_sync_bits(ppe, PPE_TBL_PORT_BRIDGE, port->id,
		      PPE_BRIDGE_LEARN | PPE_BRIDGE_NEW_CMD |
		      PPE_BRIDGE_MOVE_LEARN | PPE_BRIDGE_MOVE_CMD |
		      PPE_BRIDGE_ISOLATION,
		      ppe_port_learning(ppe, port) |
		      FIELD_PREP(PPE_BRIDGE_ISOLATION,
				 ppe_port_reach(ppe, port)));
	ppe_port_storm_apply(ppe, port);
	WRITE_ONCE(port->pvid, filtering && v ? v->vid : 0);
	WRITE_ONCE(port->bridged, !port->l2.br ? 0 : PPE_BRIDGED |
		   (filtering ? PPE_BRIDGED_NO_STAG : 0) |
		   (port->l2.br->queriers ? PPE_BRIDGED_NO_GROUP : 0) |
		   (ppe_port_waits(ppe, port) ? PPE_BRIDGED_WAITS : 0));
}

/* Interfaces of other devices */

/* Its domains go with the last port of the switch in it. */
static const struct ppe_bridge *ppe_lane_bridge(struct ppe *ppe,
						struct net_device *dev)
{
	const struct ppe_bridge *b = ppe_bridge_of(ppe, dev);

	return b && b->ports ? b : NULL;
}

/* The bridge that an interface is in, and the VLAN there of frames with a tag */
static const struct ppe_vlan *ppe_lane_vlan(struct ppe *ppe,
					    struct net_device *dev, u16 vid)
{
	const struct ppe_bridge *b = ppe_lane_bridge(ppe, dev);
	const struct ppe_vlan *v;

	if (!b || (b->filtering && !vid && br_vlan_get_pvid_rcu(dev, &vid)))
		return NULL;
	list_for_each_entry(v, &b->vlans, list)
		if (v->vid == vid && v->vsi >= 0)
			return v;

	return NULL;
}

/*
 * Is an interface in a bridge with ports of the switch? In a VLAN of it that has none
 * there is nothing for the switch to bridge, and no domain.
 */
static bool ppe_lane_bridged(struct ppe *ppe, struct net_device *dev)
{
	const struct ppe_bridge *b = ppe_lane_bridge(ppe, dev);
	const struct ppe_vlan *v;
	u16 vid = 0;

	if (!b)
		return false;
	/* The bridge drops what has no tag then. */
	if (b->filtering && (br_vlan_get_pvid_rcu(dev, &vid) || !vid))
		return true;
	list_for_each_entry(v, &b->vlans, list)
		if (v->vid == vid)
			return ppe_vlan_active(b, v);

	return false;
}

static void ppe_lanes_find(struct ppe *ppe)
{
	struct net_device *dev;
	struct ppe_lane *l;

	guard(rcu)();

	for_each_ppe_lane(ppe, l) {
		dev = rcu_dereference(l->dev);
		WRITE_ONCE(l->bridged, dev && ppe_lane_bridged(ppe, dev));
	}
}

/* The same for packets to groups that the host has routed to an interface */
static void ppe_lane_out_apply(struct ppe *ppe, struct ppe_lane *l,
			       struct ppe_l3_port *l3, u16 *vid)
{
	const struct net_device *dev = rcu_dereference(l->out);
	const struct ppe_bridge *b;
	const struct ppe_vlan *v;
	bool floods = false;
	u8 port, to = 0;

	if (dev && is_vlan_dev(dev)) {
		*vid = vlan_dev_vlan_id(dev);
		dev = vlan_dev_priv(dev)->real_dev;
	}
	l3->vsi = PPE_VSI_ALONE;

	b = dev ? ppe_bridge_find(ppe, dev) : NULL;
	if (b) {
		floods = !b->queriers;
		if (b->filtering && !*vid)
			br_vlan_get_pvid_rcu(dev, vid);
		list_for_each_entry(v, &b->vlans, list)
			if (v->vid == *vid && v->vsi >= 0 && v->ports)
				l3->vsi = v->vsi;
	} else if (dev) {
		for (port = PPE_PORT_CPU + 1; port < PPE_PORTS; port++)
			if (ppe->ports[port] == dev)
				to = port;
	}
	WRITE_ONCE(l->floods, floods);
	WRITE_ONCE(l->to, to);
}

/*
 * Say where frames from them arrive. A frame without a tag belongs to a VLAN if the
 * bridge filters, and gets its number on the way into the switch.
 */
static void ppe_lanes_apply(struct ppe *ppe)
{
	struct net_device *dev, *upper;
	const struct ppe_vlan *v;
	struct ppe_lane *l;

	guard(rcu)();

	for_each_ppe_lane(ppe, l) {
		struct ppe_l3_port l3 = {
			.vsi_valid = 1,
			/* What is not wanted is about to go. */
			.vsi = ppe_lane_alone(l) ? l->own : PPE_VSI_ALONE,
		};
		u32 w[PPE_WORDS_l3_port];
		u16 vid = 0;

		dev = rcu_dereference(l->dev);
		if (!dev && !l->vsi && !l->again && !l->group)
			continue;
		if (l->group)
			ppe_lane_out_apply(ppe, l, &l3, &vid);
		if (l->again && l->own)
			ppe_iface_ttl(ppe, l->own, true);
		if (dev) {
			v = ppe_lane_vlan(ppe, dev, 0);
			if (l->bridged) {
				l3.vsi = v ? v->vsi : PPE_VSI_ALONE;
				vid = v ? v->vid : 0;
			}
			upper = netdev_master_upper_dev_get_rcu(dev);
			WRITE_ONCE(l->router,
				   ether_addr_to_u64(upper ? upper->dev_addr :
							     dev->dev_addr));
		}
		ppe_pack_l3_port(w, &l3);
		ppe_sync(ppe, PPE_TBL_L3_PORT, l - ppe->lanes, w);
		WRITE_ONCE(l->vid, vid);
		WRITE_ONCE(l->vsi, l3.vsi);
	}
}

/**
 * ppe_l2_lanes_sync() - an interface has come or gone, or its bridge has changed
 * @ppe: the packet engine
 */
void ppe_l2_lanes_sync(struct ppe *ppe)
{
	spin_lock_bh(&ppe->l2->lock);
	ppe_l2_apply(ppe);
	ppe_l2_unlock(ppe);
}

/* Addresses */

static const struct ppe_vlan *ppe_addr_vlan(const struct ppe_bridge *b, u16 vid)
{
	const struct ppe_vlan *v;

	list_for_each_entry(v, &b->vlans, list)
		if (v->vid == vid)
			return ppe_vlan_active(b, v) && v->vsi >= 0 ? v : NULL;

	return NULL;
}

/* What the switch names as the place of an address behind these ports */
static u8 ppe_l2_dst(struct ppe *ppe, u8 ports)
{
	const struct ppe_port *port = ppe_port_next(ppe, __ffs(ports));

	return port->l2.lag ? PPE_DST_LAG(port->l2.lag - ppe->l2->lags) :
			      port->id;
}

/* As in br_multicast_querier_exists() */
static bool ppe_group_asked(const struct ppe_bridge *b, const u8 *mac)
{
	if (ether_addr_is_ipv4_mcast(mac))
		return b->queriers & PPE_QUERIER_V4;
	if (ether_addr_is_ipv6_mcast(mac))
		return b->queriers & PPE_QUERIER_V6;

	return true;
}

/*
 * A group that nobody has joined needs no entry: it is flooded like one the
 * bridge does not know. The same goes for one that nobody asks for.
 */
static bool ppe_addr_wanted(struct ppe *ppe, const struct ppe_bridge *b,
			    const struct ppe_addr *a, struct ppe_fdb *e)
{
	const struct ppe_vlan *v = ppe_addr_vlan(b, a->vid);
	u8 ports;

	if (!v)
		return false;

	*e = (struct ppe_fdb) {
		.mac = ether_addr_to_u64(a->mac),
		.valid = 1,
		.lookup = 1,
		.vsi = v->vsi,
		.dst_type = PPE_DST_PORT,
		.age = PPE_FDB_AGE_STATIC,
	};

	if (a->group) {
		ports = a->ports & v->ports;
		if (!b->snooping || !(ports || a->host) ||
		    !ppe_group_asked(b, a->mac))
			return false;
		ports = ppe_l2_copies(ppe, ports | (b->routers & v->ports));
		/* The host sees by the code that others have theirs. */
		if (v->host && (a->host || b->host_router))
			e->da_cmd = PPE_CMD_COPY;
		e->dst_type = PPE_DST_PORTMAP;
		e->dst = ports;
		return true;
	}

	if (a->host) {
		e->dst = a->lane ?: PPE_PORT_CPU;
		return true;
	}

	if (!(a->ports & v->ports))
		return false;
	e->dst = ppe_l2_dst(ppe, a->ports & v->ports);

	return true;
}

/**
 * ppe_l2_addr_apply() - bring the switch's entry for one address up to date
 * @ppe: the packet engine
 * @b: its bridge
 * @a: the address
 *
 * Without room in the switch the address is one that nobody has learned.
 */
void ppe_l2_addr_apply(struct ppe *ppe, struct ppe_bridge *b,
		       struct ppe_addr *a)
{
	struct ppe_fdb e = {};
	bool wanted = ppe_addr_wanted(ppe, b, a, &e);

	if (a->hw.valid && (!wanted || a->hw.vsi != e.vsi)) {
		ppe_fdb_del(ppe, a->mac, a->hw.vsi);
		a->hw.valid = 0;
	}
	if (!wanted || !memcmp(&a->hw, &e, sizeof(e)))
		return;

	a->hw = e;
	if (ppe_fdb_add(ppe, &e))
		a->hw.valid = 0;
}

/**
 * ppe_l2_addr_drop() - remove what the switch has learned about an address
 * @ppe: the packet engine
 * @b: a bridge
 * @mac: the address, not in the bridge's list
 * @vid: its VLAN
 */
void ppe_l2_addr_drop(struct ppe *ppe, const struct ppe_bridge *b, const u8 *mac,
		      u16 vid)
{
	const struct ppe_vlan *v = ppe_addr_vlan(b, vid);

	if (v)
		ppe_fdb_del(ppe, mac, v->vsi);
}

/* Remove what was learned in some domains, all of it or behind one place. */
static void ppe_fdb_sweep(struct ppe *ppe, u32 vsis, int dst)
{
	struct ppe_fdb e;
	u8 mac[ETH_ALEN];
	u32 i;

	for (i = 0; i < PPE_FDB_ENTRIES; i++) {
		if (ppe_fdb_get(ppe, i, &e) || e.age == PPE_FDB_AGE_STATIC)
			continue;
		if (!(vsis & BIT(e.vsi)) ||
		    (dst >= 0 && (e.dst_type != PPE_DST_PORT || e.dst != dst)))
			continue;
		u64_to_ether_addr(e.mac, mac);
		ppe_fdb_del(ppe, mac, e.vsi);
	}
}

/* All of it */

/* Give back what a VLAN no longer uses, and the VLAN itself if it is empty. */
static void ppe_vlan_prune(struct ppe *ppe, struct ppe_bridge *b,
			   struct ppe_vlan *v)
{
	bool active = ppe_vlan_active(b, v);

	if (!active || !v->pvid)
		ppe_rule_put(ppe, &v->rule_pvid);
	if (!active) {
		ppe_rule_put(ppe, &v->rule);
		if (v->vsi >= 0) {
			ppe_tbl_clear(ppe, PPE_TBL_VSI, v->vsi);
			ppe_tbl_clear(ppe, PPE_TBL_EG_XLT_RULE, v->vsi);
			ppe->l2->stale |= BIT(v->vsi);
			v->vsi = -1;
		}
	}
	if (v->ports || (v->host && v->vid && b->ports))
		return;

	list_del(&v->list);
	kfree(v);
}

/**
 * ppe_l2_addr_free() - forget an address of a bridge
 * @a: the address, no longer in the switch
 */
void ppe_l2_addr_free(struct ppe_addr *a)
{
	list_del(&a->list);
	kfree(a);
}

/**
 * ppe_l2_apply() - make the switch do what the state says
 * @ppe: the packet engine, with its layer 2 lock held
 *
 * Return: 0, or -ENOSPC when the switch has no room for another VLAN. Nothing
 * has changed then; the caller takes back what it did to the state and calls
 * again.
 */
int ppe_l2_apply(struct ppe *ppe)
{
	struct ppe_l2 *l2 = ppe->l2;
	struct ppe_bridge *b, *nb;
	struct ppe_crowd *c, *nc;
	struct ppe_upper *u, *nu;
	struct ppe_vlan *v, *nv;
	struct ppe_addr *a, *na;
	struct ppe_port *port;
	u32 age = PPE_AGE_DEFAULT;
	bool any = false;
	int ret;

	lockdep_assert_held(&l2->lock);

	list_for_each_entry(b, &l2->bridges, list)
		list_for_each_entry(v, &b->vlans, list) {
			if (!ppe_vlan_active(b, v))
				continue;
			ret = ppe_vlan_take(ppe, v);
			if (ret)
				return ret;
		}
	list_for_each_entry(u, &l2->uppers, list) {
		if (!u->ports || u->rule >= 0)
			continue;
		ret = ppe_res_get(ppe, PPE_RES_XLT_PORT, 1, 1, "interface");
		if (ret < 0)
			return ret;
		u->rule = ret;
	}

	ppe_l2_lags_apply(ppe);
	ppe_lanes_find(ppe);
	ppe_ifaces_apply(ppe, true);
	ppe_uppers_apply(ppe);
	list_for_each_entry(b, &l2->bridges, list) {
		list_for_each_entry(v, &b->vlans, list) {
			ppe_vlan_domain_apply(ppe, b, v);
			ppe_vlan_rules_apply(ppe, b, v);
		}
		if (b->ageing && b->ports) {
			age = any ? min(age, b->ageing) : b->ageing;
			any = true;
		}
	}
	ppe_retags_apply(ppe);
	ppe_rest_apply(ppe);
	for_each_ppe_port(ppe, port)
		ppe_port_l2_apply(ppe, port);
	ppe_lanes_apply(ppe);
	/* The switch has one timer. The bridge that forgets first sets it. */
	ppe_sync_reg(ppe, PPE_TBL_AGE_TIMER, 0,
		     min_t(u32, DIV_ROUND_UP(age, PPE_AGE_UNIT),
			   PPE_AGE_TIMER_MAX));

	ppe_ifaces_apply(ppe, false);
	list_for_each_entry_safe(b, nb, &l2->bridges, list) {
		list_for_each_entry_safe(a, na, &b->addrs, list) {
			ppe_l2_addr_apply(ppe, b, a);
			if (b->ports && (a->ports || a->host))
				continue;
			ppe_l2_addr_free(a);
		}
		list_for_each_entry_safe(v, nv, &b->vlans, list)
			ppe_vlan_prune(ppe, b, v);
		if (b->ports)
			continue;
		list_for_each_entry_safe(c, nc, &b->crowds, list)
			kfree(c);
		list_del(&b->list);
		kfree(b);
	}
	list_for_each_entry_safe(u, nu, &l2->uppers, list) {
		if (u->ports)
			continue;
		ppe_rule_put(ppe, &u->rule);
		list_del(&u->list);
		kfree(u);
	}

	return 0;
}

/**
 * ppe_l2_unlock() - release the layer 2 lock after ppe_l2_apply()
 * @ppe: the packet engine
 *
 * A domain is handed out again when no flow and no address is left in it. The
 * walk over the tables takes milliseconds, so it is done without the lock.
 */
void ppe_l2_unlock(struct ppe *ppe)
{
	unsigned long stale = ppe->l2->stale;
	u32 left = ppe->l2->left & ~stale;
	unsigned int i;
	int dst = -1;

	if (left)
		dst = ppe_l2_dst(ppe, ppe->l2->left_ports);
	ppe->l2->stale = 0;
	ppe->l2->left = 0;
	spin_unlock_bh(&ppe->l2->lock);

	if (left)
		ppe_fdb_sweep(ppe, left, dst);
	if (!stale)
		return;

	ppe_flow_leave(ppe, stale);
	ppe_fdb_sweep(ppe, stale, -1);
	for_each_set_bit(i, &stale, BITS_PER_TYPE(u32))
		ppe_res_put(ppe, PPE_RES_VSI, i, 1);
}

/* The domain that is missed least: one whose port has no link, if there is one */
static u8 *ppe_iface_yields(struct ppe *ppe)
{
	struct ppe_port *port;
	struct ppe_upper *u;
	struct ppe_lane *l;
	u8 *vsi = NULL;
	unsigned int i;

	for_each_ppe_port(ppe, port)
		if (port->l2.vsi && (!vsi || !port->l2.speed))
			vsi = &port->l2.vsi;
	for (i = 0; !vsi && i < PPE_LAGS; i++)
		if (ppe->l2->lags[i].vsi)
			vsi = &ppe->l2->lags[i].vsi;
	list_for_each_entry(u, &ppe->l2->uppers, list)
		if (!vsi && u->vsi)
			vsi = &u->vsi;
	for_each_ppe_lane(ppe, l)
		if (!vsi && l->own)
			vsi = &l->own;

	return vsi;
}

static void ppe_iface_yield(struct ppe *ppe, u8 *vsi)
{
	u8 was = *vsi;

	*vsi = PPE_VSI_ALONE;
	ppe_l2_apply(ppe);
	ppe_iface_drop(ppe, was);
}

/**
 * ppe_l2_make_room() - take domains back from interfaces for a bridge
 * @ppe: the packet engine
 * @vsis: number of domains it is about to need
 *
 * An interface works without one. What the kernel routes to and from it is not
 * offloaded then.
 */
void ppe_l2_make_room(struct ppe *ppe, unsigned int vsis)
{
	const struct ppe_res *res = &ppe->res[PPE_RES_VSI];
	u8 *vsi;

	spin_lock_bh(&ppe->l2->lock);
	ppe->l2->spare = max(ppe->l2->spare, vsis);
	while (ppe_res_used(ppe, PPE_RES_VSI) + vsis > res->count) {
		vsi = ppe_iface_yields(ppe);
		if (!vsi)
			break;
		ppe_iface_yield(ppe, vsi);
		ppe_l2_unlock(ppe);
		spin_lock_bh(&ppe->l2->lock);
	}
	spin_unlock_bh(&ppe->l2->lock);
}

/**
 * ppe_l2_retag() - change the tags of frames that arrive
 * @ppe: the packet engine
 * @retags: all such changes, the first that takes a frame counts
 * @n: their number
 * @keep_tags: ports where frames keep the tag of a VLAN interface. Those of the
 *	interface get no domain then, and what is routed to and from it is not
 *	offloaded.
 *
 * Return: 0, or -ENOSPC when there are too many.
 */
int ppe_l2_retag(struct ppe *ppe, const struct ppe_retag *retags, unsigned int n,
		 u8 keep_tags)
{
	struct ppe_l2 *l2 = ppe->l2;
	struct ppe_upper *u;

	if (n > ARRAY_SIZE(l2->retags))
		return -ENOSPC;

	spin_lock_bh(&l2->lock);
	memcpy(l2->retags, retags, n * sizeof(*retags));
	l2->retag_count = n;
	l2->keep_tags = keep_tags;
	list_for_each_entry(u, &l2->uppers, list)
		if (u->vsi && u->ports & keep_tags)
			ppe_iface_yield(ppe, &u->vsi);
	ppe_l2_apply(ppe);
	ppe_l2_unlock(ppe);

	return 0;
}

/* Addresses that the switch has learned at a port */
unsigned int ppe_port_learned(const struct ppe_port *port)
{
	u32 n;

	ppe_tbl_read(port->ppe, PPE_TBL_LEARNED, port->id, &n);

	return FIELD_GET(PPE_LEARN_LIMIT, n);
}

/* Somebody may be making up senders. Say so once, until there is room again. */
void ppe_port_learned_check(struct ppe_port *port)
{
	bool full = ppe_port_learned(port) >= PPE_LEARN_MAX;

	if (full && !port->full)
		netdev_warn(port->dev, "%u addresses behind this port, no more are learned\n",
			    PPE_LEARN_MAX);
	port->full = full;
}

/**
 * ppe_l2_forget() - remove the addresses that were learned behind a port
 * @port: the port
 *
 * Those behind a bond are behind all of its ports.
 */
void ppe_l2_forget(struct ppe_port *port)
{
	struct ppe *ppe = port->ppe;
	const struct ppe_lag *lag = READ_ONCE(port->l2.lag);

	ppe_fdb_sweep(ppe, ~0, lag ? PPE_DST_LAG(lag - ppe->l2->lags) :
				     port->id);
}

/**
 * ppe_l2_link() - fit a port's storm limit to its link
 * @port: the port
 * @speed: its link's in Mbit/s, 0 without one
 */
void ppe_l2_link(struct ppe_port *port, int speed)
{
	struct ppe *ppe = port->ppe;

	spin_lock_bh(&ppe->l2->lock);
	port->l2.speed = speed;
	ppe_l2_apply(ppe);
	ppe_l2_unlock(ppe);
}

/**
 * ppe_l2_port_del() - give back what a port has while it is on its own
 * @port: the port, whose device is gone
 */
void ppe_l2_port_del(struct ppe_port *port)
{
	struct ppe *ppe = port->ppe;

	if (!port->l2.vsi)
		return;

	ppe_tbl_clear(ppe, PPE_TBL_VSI, port->l2.vsi);
	ppe_res_put(ppe, PPE_RES_VSI, port->l2.vsi, 1);
}

/**
 * ppe_l2_ports_of() - the ports that a device is
 * @ppe: the packet engine
 * @dev: a port or the bond that some are in. The RTNL is held.
 *
 * Return: a bitmap, 0 for any other device.
 */
u8 ppe_l2_ports_of(struct ppe *ppe, const struct net_device *dev)
{
	struct ppe_port *port;
	u8 ports = 0;

	for_each_ppe_port(ppe, port)
		if (port->dev == dev ||
		    (port->l2.lag && port->l2.lag->dev == dev))
			ports |= BIT(port->id);

	return ports;
}

/* Find a bridge that has ports of the switch. The RTNL or the lock here is held. */
struct ppe_bridge *ppe_bridge_find(struct ppe *ppe, const struct net_device *dev)
{
	struct ppe_bridge *b;

	list_for_each_entry(b, &ppe->l2->bridges, list)
		if (b->dev == dev)
			return b;

	return NULL;
}

/* The same for the bridge that a device is, or is a port of */
struct ppe_bridge *ppe_bridge_of(struct ppe *ppe, struct net_device *dev)
{
	guard(rcu)();

	if (!netif_is_bridge_master(dev))
		dev = netdev_master_upper_dev_get_rcu(dev);

	return dev ? ppe_bridge_find(ppe, dev) : NULL;
}

/**
 * ppe_l2_end() - find where the frames of an interface are
 * @ppe: the packet engine
 * @dev: a port or a bond
 * @vid: number of the tag the frames have there, 0 for none
 * @end: what was found
 *
 * Return: 0, or -ENODEV when the device is not the switch's.
 */
int ppe_l2_end(struct ppe *ppe, const struct net_device *dev, u16 vid,
	       struct ppe_l2_end *end)
{
	const struct ppe_upper *u;
	const struct ppe_vlan *v;
	struct ppe_port *port;

	guard(spinlock_bh)(&ppe->l2->lock);

	for_each_ppe_port(ppe, port)
		if (port->dev == dev ||
		    (port->l2.lag && port->l2.lag->dev == dev))
			break;
	if (!port)
		return -ENODEV;

	*end = (struct ppe_l2_end) {
		.port = port->id,
		.ports = port->l2.lag ? port->l2.lag->ports : BIT(port->id),
		.dst = ppe_l2_dst(ppe, BIT(port->id)),
		.vid = vid,
		.tag = vid,
	};

	list_for_each_entry(u, &ppe->l2->uppers, list) {
		if (!vid || u->stag || u->vid != vid ||
		    !(u->ports & BIT(port->id)))
			continue;
		end->vsi = u->vsi;
		return 0;
	}

	if (!port->l2.br) {
		if (!vid)
			end->vsi = port->l2.lag ? port->l2.lag->vsi :
						  port->l2.vsi;
		return 0;
	}

	end->bridged = true;
	if (!vid) {
		v = ppe_port_vlan(port);
	} else {
		list_for_each_entry(v, &port->l2.br->vlans, list)
			if (v->vid == vid && v->ports & BIT(port->id) &&
			    ppe_vlan_active(port->l2.br, v))
				break;
		if (list_entry_is_head(v, &port->l2.br->vlans, list))
			v = NULL;
	}
	if (v) {
		end->vsi = v->vsi;
		end->vid = v->vid;
	}

	return 0;
}

/**
 * ppe_l2_lane_end() - find where the frames of an interface with a lane are
 * @ppe: the packet engine
 * @dev: the interface
 * @vid: number of the tag the frames have there, 0 for none
 * @end: what was found
 *
 * Return: 0, or -ENODEV when it has none.
 */
int ppe_l2_lane_end(struct ppe *ppe, struct net_device *dev, u16 vid,
		    struct ppe_l2_end *end)
{
	u8 number = ppe_lane_find(ppe, dev);
	const struct ppe_vlan *v;

	if (!number)
		return -ENODEV;

	guard(rcu)();
	guard(spinlock_bh)(&ppe->l2->lock);

	*end = (struct ppe_l2_end) {
		.port = PPE_PORT_CPU,
		.ports = BIT(PPE_PORT_CPU),
		.dst = number,
		.vsi = ppe->lanes[number].own,
		.vid = vid,
		.tag = vid,
	};

	v = ppe_lane_vlan(ppe, dev, vid);
	if (v) {
		end->bridged = true;
		end->vsi = v->vsi;
		end->vid = v->vid;
	}

	return 0;
}

/**
 * ppe_l2_addr_seen() - somebody behind an interface with a lane sends
 * @ppe: the packet engine
 * @mac: the address
 * @vsi: its domain
 *
 * The bridge does not see the frames, and would forget the address.
 */
void ppe_l2_addr_seen(struct ppe *ppe, const u8 *mac, u8 vsi)
{
	struct ppe_bridge *b;
	struct ppe_addr *a;

	guard(spinlock_bh)(&ppe->l2->lock);

	list_for_each_entry(b, &ppe->l2->bridges, list)
		list_for_each_entry(a, &b->addrs, list) {
			if (!a->lane || a->user || a->hw.vsi != vsi ||
			    !ether_addr_equal(a->mac, mac))
				continue;
			a->used = jiffies;
			a->sent = true;
			schedule_delayed_work(&ppe->l2->silent, PPE_SILENT_LOOK);
			return;
		}
}

/**
 * ppe_l2_lane_leave() - an interface of another device goes
 * @ppe: the packet engine
 * @number: its port number
 *
 * The host takes the frames for what is left behind it until the bridge says that
 * the addresses are gone.
 */
void ppe_l2_lane_leave(struct ppe *ppe, u8 number)
{
	struct ppe_bridge *b;
	struct ppe_addr *a;

	spin_lock_bh(&ppe->l2->lock);
	list_for_each_entry(b, &ppe->l2->bridges, list)
		list_for_each_entry(a, &b->addrs, list)
			if (a->lane == number) {
				a->lane = 0;
				ppe_l2_addr_apply(ppe, b, a);
			}
	/* Its own domain is free then. */
	ppe_l2_apply(ppe);
	ppe_l2_unlock(ppe);
}

/* How many addresses the switch has */
unsigned int ppe_l2_fdb_used(struct ppe *ppe)
{
	struct ppe_fdb e;
	u32 i, n = 0;

	for (i = 0; i < PPE_FDB_ENTRIES; i++)
		if (!ppe_fdb_get(ppe, i, &e))
			n++;

	return n;
}

/**
 * ppe_l2_fdb_dump() - list the addresses the switch has for a port
 * @skb: gets the list
 * @cb: state of the dump
 * @dev: the port's device
 * @filter_dev: not used
 * @idx: place in the list
 *
 * Return: 0, or -EMSGSIZE when @skb is full.
 */
int ppe_l2_fdb_dump(struct sk_buff *skb, struct netlink_callback *cb,
		    struct net_device *dev, struct net_device *filter_dev,
		    int *idx)
{
	struct ndo_fdb_dump_context *ctx = (void *)cb->ctx;
	struct ppe_port *port = netdev_priv(dev);
	struct ppe *ppe = port->ppe;
	const struct ppe_vlan *v;
	u16 vid[BITS_PER_TYPE(u32)];
	struct ppe_fdb e;
	u32 vsis = 0, i;
	int dst;

	scoped_guard(spinlock_bh, &ppe->l2->lock) {
		if (!port->l2.br)
			return 0;
		list_for_each_entry(v, &port->l2.br->vlans, list) {
			if (v->vsi < 0)
				continue;
			vsis |= BIT(v->vsi);
			vid[v->vsi] = v->vid;
		}
		dst = port->l2.lag ? PPE_DST_LAG(port->l2.lag - ppe->l2->lags) :
				     port->id;
	}

	for (i = 0; i < PPE_FDB_ENTRIES; i++) {
		struct nlmsghdr *nlh;
		struct ndmsg *ndm;
		u8 mac[ETH_ALEN];

		if (ppe_fdb_get(ppe, i, &e) || !(vsis & BIT(e.vsi)) ||
		    e.dst_type != PPE_DST_PORT || e.dst != dst)
			continue;
		if ((*idx)++ < ctx->fdb_idx)
			continue;

		nlh = nlmsg_put(skb, NETLINK_CB(cb->skb).portid,
				cb->nlh->nlmsg_seq, RTM_NEWNEIGH, sizeof(*ndm),
				NLM_F_MULTI);
		if (!nlh)
			goto full;
		ndm = nlmsg_data(nlh);
		memset(ndm, 0, sizeof(*ndm));
		ndm->ndm_family = AF_BRIDGE;
		ndm->ndm_flags = NTF_SELF;
		ndm->ndm_ifindex = dev->ifindex;
		ndm->ndm_state = e.age == PPE_FDB_AGE_STATIC ? NUD_NOARP :
							       NUD_REACHABLE;
		u64_to_ether_addr(e.mac, mac);
		if (nla_put(skb, NDA_LLADDR, ETH_ALEN, mac) ||
		    (vid[e.vsi] && nla_put_u16(skb, NDA_VLAN, vid[e.vsi]))) {
			nlmsg_cancel(skb, nlh);
			goto full;
		}
		nlmsg_end(skb, nlh);
	}

	return 0;

full:
	(*idx)--;

	return -EMSGSIZE;
}

/* Set up */

/* Ports whose frames come from outside */
static u8 ppe_l2_ports(const struct ppe *ppe)
{
	return GENMASK(ppe->soc->gmacs, 1);
}

/*
 * Frames to 01:80:c2:00:00:00 to 0f are for the host, whatever VLAN or
 * spanning-tree state the port is in. So are IGMP and MLD, whose groups may
 * have an entry of their own. What the host sends to these addresses leaves.
 */
static void ppe_l2_traps_init(struct ppe *ppe)
{
	static const u8 addr[ETH_ALEN] = { 0x01, 0x80, 0xc2, 0, 0, 0 };
	struct ppe_app_ctrl local = {
		.valid = 1,
		.rfdb_en = 1,
		.rfdb = GENMASK(PPE_LINK_LOCALS - 1, 0),
		.ports_en = 1,
		.ports = ppe_l2_ports(ppe),
		.bypass_vlan = 1,
		.bypass_stp = 1,
		.cmd = PPE_CMD_TO_CPU,
	};
	struct ppe_app_ctrl groups = {
		.valid = 1,
		.proto_en = 1,
		.proto = PPE_PROTO_IGMP | PPE_PROTO_MLD,
		.ports_en = 1,
		.ports = ppe_l2_ports(ppe),
		.cmd = PPE_CMD_TO_CPU,
	};
	unsigned int i;

	for (i = 0; i < PPE_LINK_LOCALS; i++) {
		struct ppe_rfdb e = {
			.mac = ether_addr_to_u64(addr) + i,
			.valid = 1,
		};

		ppe_entry_set(ppe, RFDB, i, rfdb, &e);
	}
	ppe_entry_set(ppe, APP_CTRL, PPE_CTRL_LINK_LOCAL, app_ctrl, &local);
	ppe_entry_set(ppe, APP_CTRL, PPE_CTRL_GROUPS, app_ctrl, &groups);
}

/*
 * What of a port stays the same whatever it is in. The CPU's port never learns:
 * every address behind it is entered.
 *
 * The CPU port's row of PORT_EG_VLAN is that of every port number above the
 * physical ones too. A frame routed to such a number needs the tag of its next
 * hop, a frame for the host the one it came with, so the row asks the domain.
 *
 * An S-tag is seen at the entry of a core port only, and what was seen there
 * leaves with the frame through a core port only.
 */
static void ppe_l2_port_init(struct ppe *ppe, unsigned int port)
{
	bool cpu = port == PPE_PORT_CPU;
	struct ppe_l3_port l3 = { .vsi_valid = !cpu, .vsi = PPE_VSI_ALONE };

	ppe_reg_set(ppe, PPE_TBL_CST_STATE, port, PPE_CST_FORWARDING);
	ppe_reg_set(ppe, PPE_TBL_PORT_PARSING, port, PPE_PARSING_CORE);
	ppe_reg_update(ppe, PPE_TBL_PORT_BRIDGE, port,
		       PPE_BRIDGE_LEARN | PPE_BRIDGE_NEW_CMD |
		       PPE_BRIDGE_MOVE_LEARN | PPE_BRIDGE_MOVE_CMD |
		       PPE_BRIDGE_ISOLATION | (cpu ? PPE_BRIDGE_TX_EN : 0),
		       FIELD_PREP(PPE_BRIDGE_ISOLATION,
				  GENMASK(ppe->soc->ports - 1, 0)) |
		       (cpu ? PPE_BRIDGE_TX_EN : 0));
	ppe_reg_set(ppe, PPE_TBL_LEARN_LIMIT, port,
		    PPE_LEARN_LIMIT_EN |
		    FIELD_PREP(PPE_LEARN_LIMIT, PPE_LEARN_MAX));
	ppe_reg_update(ppe, PPE_TBL_PORT_EG_VLAN, port,
		       PPE_EG_VLAN_CORE | PPE_EG_VLAN_CTAG | PPE_EG_VLAN_STAG |
		       PPE_EG_VLAN_BY_VSI | PPE_EG_VLAN_COUNT,
		       PPE_EG_VLAN_CORE |
		       FIELD_PREP(PPE_EG_VLAN_CTAG, PPE_EG_TAG_UNMODIFIED) |
		       FIELD_PREP(PPE_EG_VLAN_STAG, PPE_EG_TAG_UNMODIFIED) |
		       (cpu ? PPE_EG_VLAN_BY_VSI : 0) | PPE_EG_VLAN_COUNT);
	ppe_entry_set(ppe, L3_PORT, port, l3_port, &l3);
	/* What came from one interface of another device can be for the next one. */
	if (ppe->tbl[PPE_TBL_PORT_IN_FORWARD].count)
		ppe_reg_set(ppe, PPE_TBL_PORT_IN_FORWARD, port,
			    cpu ? PPE_IN_FORWARD_BACK : 0);

	ppe_reg_set(ppe, PPE_TBL_MC_MTU, port,
		    FIELD_PREP(PPE_MC_MTU, PPE_MAX_FRAME) |
		    FIELD_PREP(PPE_MC_MTU_CMD, PPE_CMD_DROP) |
		    PPE_MC_MTU_COUNT);
}

/*
 * The same for every port number, those of other devices' interfaces included. A flow
 * and a domain count a frame only if the entry of the number it came in by says so, and
 * the shaper takes a flow that counts nothing for one that sends nothing.
 */
static void ppe_l2_number_init(struct ppe *ppe, unsigned int number)
{
	struct ppe_mru_mtu e;

	ppe_entry_get(ppe, MRU_MTU, number, mru_mtu, &e);
	e.mru = PPE_MAX_FRAME;
	e.mru_cmd = PPE_CMD_TO_CPU;
	e.mtu = PPE_MAX_FRAME;
	e.mtu_cmd = PPE_CMD_DROP;
	e.rx_count = 1;
	e.tx_count = 1;
	/* As PORT_IN_FORWARD, of a chip that has it here */
	if (!ppe->tbl[PPE_TBL_PORT_IN_FORWARD].count)
		e.in_forward_back = number == PPE_PORT_CPU ||
				    number >= ppe->soc->ports;
	ppe_entry_set(ppe, MRU_MTU, number, mru_mtu, &e);
}

/**
 * ppe_l2_init() - every port on its own
 * @ppe: the packet engine, after a reset
 *
 * Return: 0, -ENOMEM or -ETIMEDOUT.
 */
int ppe_l2_init(struct ppe *ppe)
{
	u8 ports = GENMASK(ppe->soc->gmacs, 0);
	struct ppe_vsi alone = {
		.members = ports,
		.uuc = BIT(PPE_PORT_CPU),
		.umc = BIT(PPE_PORT_CPU),
		.bc = BIT(PPE_PORT_CPU),
	};
	struct ppe_l2 *l2;
	unsigned int i;

	/*
	 * What the host sends out of a port is ready. The port filter would
	 * also stop it where the port is a virtual one.
	 */
	u32 direct[2] = {
		PPE_SERVICE_NO_FLOW_LOOKUP | PPE_SERVICE_NO_FLOW_ACTION |
		PPE_SERVICE_NO_FLOW_SERVICE,
	};
	u32 direct_l2 = PPE_L2_SERVICE_NO_EG_VLAN | PPE_L2_SERVICE_NO_FDB |
			PPE_L2_SERVICE_NO_SOURCE_CHECK |
			PPE_L2_SERVICE_NO_TRAP | PPE_L2_SERVICE_NO_FORWARD |
			PPE_L2_SERVICE_NO_STP | PPE_L2_SERVICE_NO_PORT_FILTER |
			PPE_L2_SERVICE_NO_ISOLATION;

	l2 = devm_kzalloc(ppe->dev, sizeof(*l2), GFP_KERNEL);
	if (!l2)
		return -ENOMEM;
	spin_lock_init(&l2->lock);
	INIT_LIST_HEAD(&l2->bridges);
	INIT_LIST_HEAD(&l2->uppers);
	l2->ppe = ppe;
	l2->spare = PPE_VSI_SPARE;
	ppe->l2 = l2;

	for (i = 0; i < ppe->soc->ports; i++)
		ppe_l2_port_init(ppe, i);
	for (i = 0; i < ppe->tbl[PPE_TBL_MRU_MTU].count; i++)
		ppe_l2_number_init(ppe, i);

	/* An entry that was never written has every port as a member. */
	for (i = 0; i < ppe->tbl[PPE_TBL_VSI].count; i++)
		ppe_tbl_clear(ppe, PPE_TBL_VSI, i);
	ppe_entry_set(ppe, VSI, PPE_VSI_ALONE, vsi, &alone);
	for (i = 0; i < ppe->tbl[PPE_TBL_EG_VSI_TAG].count; i++)
		ppe_reg_set(ppe, PPE_TBL_EG_VSI_TAG, i,
			    PPE_EG_VSI_TAG_DEFAULT);
	ppe_reg_update(ppe, PPE_TBL_EG_BRIDGE, 0, PPE_EG_BRIDGE_EDIT,
		       PPE_EG_BRIDGE_EDIT);

	ppe_l2_traps_init(ppe);
	ppe_tbl_set(ppe, PPE_TBL_SERVICE, PPE_SERVICE_PORT_TX, direct);
	ppe_tbl_set(ppe, PPE_TBL_L2_SERVICE, PPE_SERVICE_PORT_TX, &direct_l2);

	ppe_reg_set(ppe, PPE_TBL_AGE_TIMER, 0,
		    DIV_ROUND_UP(PPE_AGE_DEFAULT, PPE_AGE_UNIT));
	/* Twice the same hash would be one place for an address and not two. */
	ppe_reg_update(ppe, PPE_TBL_L2_GLOBAL, 0,
		       PPE_L2_LEARN | PPE_L2_AGE | PPE_L2_HASH0 | PPE_L2_HASH1,
		       PPE_L2_LEARN | PPE_L2_AGE |
		       FIELD_PREP(PPE_L2_HASH0, PPE_HASH_CRC10) |
		       FIELD_PREP(PPE_L2_HASH1, PPE_HASH_XOR));

	return ppe_fdb_flush(ppe);
}
