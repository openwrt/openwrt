// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Gennaro Cimmino <gcimmino@rayonra.net>
 * Assisted-by: Claude:claude-opus-5, Claude:claude-opus-5-5
 */

/*
 * Layer 3 unicast routing offload for the Realtek Otto switches
 *
 * The driver follows the kernel's routes through the FIB notifier and its
 * neighbours through the netevent notifier, and mirrors the routes whose
 * gateway sits behind a switch port into the switch, which then routes their
 * packets without the CPU. A directly connected IPv6 unicast /128, and
 * on RTL838x and RTL839x also an IPv4 unicast /32, can use the destination
 * itself as the next hop. Only the local and main tables are taken.
 *
 * Hardware logic. The families route in one of two ways (use_l3_tables in
 * struct otto_l3_config):
 * - RTL930x matches the destination in its own tables: a host table of single
 *   addresses and a prefix table, which answers with the lowest matching row
 *   rather than the longest prefix. A packet whose destination MAC hits a
 *   router MAC entry is routed. The entry it matches either traps it to the
 *   CPU or points at a next hop entry, which names the gateway's entry in the
 *   L2 table, for its MAC and port, and an egress interface with the VLAN,
 *   source MAC and MTU to route with.
 * - RTL838x and RTL839x hold no destination in their route table, only the
 *   gateway's MAC. A PIE rule matches the destination prefix and points at
 *   the gateway's L2 entry, or redirects to the CPU port. Of the rules that
 *   match, the one at the lowest index acts.
 *
 * Driver logic on RTL930x. IPv4 /32 routes go to the host table, all others,
 * IPv6 /128 included, to the prefix table. A route takes its entry as soon as
 * it is added, trapping to the CPU, and forwards once the gateway's neighbour
 * is resolved and its MAC is learnt on a port. It traps again when the
 * neighbour goes away. A destination the switch must not forward itself - an
 * address of the box, an on-link prefix, a route the hardware cannot carry -
 * gets a trapping entry too, so that no shorter prefix in hardware forwards
 * it. The prefix rows of each family form one block, longest prefix first,
 * and a catch-all row below each block hands lookup misses to the CPU, which
 * the hardware would otherwise drop. Policy rules under which the kernel's
 * lookup for a forwarded packet is not local, then main, turn the forwarding
 * entries of that family into traps until those rules are gone, and so do
 * forwarding sysctls under which the kernel would not forward a packet that
 * came in through the switch (net.ipv4.ip_forward and the per-device IPv4
 * forwarding, net.ipv6.conf.all.forwarding, force_forwarding and
 * disable_ipv6). An event the driver could not take, for want of memory, has
 * the routes flushed and the FIB replayed.
 *
 * Driver logic on RTL839x. The PIE rules L3 keeps for itself are the prefix
 * rows, and every route takes one, in the same order and with the same traps.
 * A route forwards once the gateway's neighbour is resolved and the switch
 * holds an L2 entry for its MAC. A trapping rule only takes frames addressed
 * to one of the switch's MACs, so a frame for another station goes its way. A
 * destination no rule matches needs no catch-all: its frames are addressed to
 * the switch, which traps them. The switch's MACs (ROUTING_SA_CTRL) are both
 * the source MACs a routed frame leaves with and the MACs whose frames are
 * routed: entry 0 is the switch's own, and a device with a MAC of its own
 * takes another for as long as a route out of it holds one, its on-link
 * prefix included.
 *
 * State per family:
 * - RTL930x: IPv4 and IPv6 unicast routes through a gateway are forwarded.
 *   The prefix table has 512 rows shared by both families; an IPv6 entry
 *   takes three, and at most two start in every eight rows. The driver takes
 *   up to 1536 host routes. Trapped to the CPU: addresses of the box, on-link
 *   prefixes, blackhole, unreachable and prohibit routes, routes through a
 *   device outside the switch, a nexthop object or a lightweight tunnel,
 *   multipath routes, IPv4 routes for one DSCP value and, for IPv6,
 *   source-specific and RA-learnt routes.
 *   Default routes have no entry, so their packets reach the CPU through the
 *   catch-all rows. Multicast routing is not offloaded, and all egress
 *   interfaces share one 1536 byte MTU. The programmed state is shown in
 *   debugfs, under realtek_otto_l3.
 * - RTL839x: IPv4 and IPv6 unicast routes through a gateway are forwarded,
 *   through the last 512 ingress PIE rules, after the ingress ACL ones, with
 *   the MAC of the device they go out of. IPv4 rules run up from the third
 *   rule, IPv6 ones down from the last. Up to 15 MACs besides the switch's
 *   own are taken; a route out of a device whose MAC finds no entry traps. A
 *   route counts its packets from when its gateway resolves, while a counter
 *   is free. The first pair of rules traps routed traffic during FIB replay,
 *   until the queued updates have reached hardware.
 * - RTL838x: as RTL839x, through the 512 PIE rules of the last two logical
 *   blocks, but all routes leave with the one switch MAC: a route out of a
 *   device with another MAC stays in software.
 * - RTL931x: not supported. FIB and neighbour events are ignored.
 */

#include <linux/debugfs.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/inet.h>
#include <linux/inetdevice.h>
#include <linux/net.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>
#include <linux/vmalloc.h>
#include <net/addrconf.h>
#include <net/arp.h>
#include <net/fib_notifier.h>
#include <net/ip6_fib.h>
#include <net/ip6_route.h>
#include <net/ip_fib.h>
#include <net/ndisc.h>
#include <net/netevent.h>
#include <net/nexthop.h>
#include <net/sock.h>
#include <net/switchdev.h>
#include <uapi/linux/rtnetlink.h>

#include "otto_fdb.h"
#include "otto_l2.h"
#include "otto_l3.h"
#include "otto_flow.h"
#include "otto_pie.h"
#include "otto_dsa.h"
#include "otto_stats.h"
#include "otto_vlan.h"

/* Route entry types */
#define ROUTE_TYPE_IP4UC	0
#define ROUTE_TYPE_IP4MC	1
#define ROUTE_TYPE_IP6UC	2
#define ROUTE_TYPE_IP6MC	3

#define FIB_GUARD_V4	BIT(0)
#define FIB_GUARD_V6	BIT(1)
#define FIB_GUARD_BOTH	(FIB_GUARD_V4 | FIB_GUARD_V6)

/* Route actions */
#define ROUTE_ACT_FORWARD	0
#define ROUTE_ACT_TRAP2CPU	1
#define ROUTE_ACT_COPY2CPU	2
#define ROUTE_ACT_DROP		3

/* Router MAC actions, which are encoded differently */
#define ROUTER_MAC_ACT_FORWARD	0
#define ROUTER_MAC_ACT_TRAP2CPU	2

/* Next hop destination that traps to the CPU instead of naming an L2 entry */
#define NEXTHOP_TRAP2CPU	0x7ffe

/* Route kinds */
#define ROUTE_PREFIX		0
#define ROUTE_HOST		1

/* L3 Routing */
#define RTL838X_ROUTING_EXCPT_CTRL		0x3374
#define RTL839X_ROUTING_SA_CTRL			0x6afc
#define RTL839X_ROUTING_EXCPT_CTRL		0x100c
#define RTL930X_L3_HOST_TBL_CTRL		(0xAB48)
#define RTL930X_L3_IPUC_ROUTE_CTRL		(0xAB4C)
#define RTL930X_L3_IP6UC_ROUTE_CTRL		(0xAB50)
#define RTL930X_L3_IPMC_ROUTE_CTRL		(0xAB54)
#define RTL930X_L3_IP6MC_ROUTE_CTRL		(0xAB58)
#define RTL930X_L3_IP_MTU_CTRL(i)		(0xAB5C + ((i >> 1) << 2))
#define RTL930X_L3_IP6_MTU_CTRL(i)		(0xAB6C + ((i >> 1) << 2))
#define RTL930X_L3_HW_LU_KEY_CTRL		(0xAC9C)
#define RTL930X_L3_HW_LU_KEY_IP_CTRL		(0xACA0)
#define RTL930X_L3_HW_LU_CTRL			(0xACC0)
#define RTL930X_L3_IP_ROUTE_CTRL		0xab44

/* Words 0 and 6 of an L3_ROUTER_MAC entry */
#define RTL930X_ROUTER_MAC_VALID		BIT(20)
#define RTL930X_ROUTER_MAC_ACT			GENMASK(2, 0)

#define DEFAULT_MTU 1536
#define L3_EGRESS_DMACS 2048
#define ROUTE_MTU_ID 1
#define FLOW_MTU_ID 2
#define CPU_NH_ID (MAX_ROUTES + MAX_HOST_ROUTES - 2)
#define CPU_NH_INTF 127

/* Explicit FIB traps can preempt force-PBR. CPU-only routing, and traps
 * while flow offload is enabled, use the CPU-action next hop instead.
 */
static bool otto_l3_route_cpu(struct otto_l3_ctrl *ctrl, const struct otto_l3_route_attr *attr)
{
	return (attr->type == ROUTE_TYPE_IP4UC || attr->type == ROUTE_TYPE_IP6UC) &&
	       (attr->action == ROUTE_ACT_FORWARD || attr->action == ROUTE_ACT_TRAP2CPU) &&
	       (!ctrl->route_offload ||
		(ctrl->fasttrack && attr->action == ROUTE_ACT_TRAP2CPU));
}

/* Whether ordinary routes forward in hardware right now. route_offload is what
 * was requested; offload stays suspended if that mode change failed.
 */
static bool otto_l3_route_offloaded(struct otto_l3_ctrl *ctrl)
{
	return READ_ONCE(ctrl->route_offload) && !READ_ONCE(ctrl->offload_suspended);
}

static u16 otto_l3_route_nexthop(struct otto_l3_ctrl *ctrl, const struct otto_l3_route *rt)
{
	return otto_l3_route_cpu(ctrl, &rt->attr) ? CPU_NH_ID : rt->nh.id;
}

static void otto_l3_route_attrs(struct otto_l3_ctrl *ctrl, struct otto_l3_route_attr *attr)
{
	if (!otto_l3_route_cpu(ctrl, attr))
		return;
	attr->action = ROUTE_ACT_FORWARD;
	attr->dst_null = false;
	attr->ttl_dec = false;
	attr->ttl_check = false;
}

bool otto_l3_fasttrack(struct otto_dsa_priv *priv)
{
	return priv->l3_ctrl && READ_ONCE(priv->l3_ctrl->fasttrack);
}

struct otto_l3_net_event_work {
	struct work_struct work;
	struct otto_l3_ctrl *ctrl;
	u64 mac;
	struct in6_addr gw_addr;
	int ifindex;
	bool valid;
	u8 type;
};

struct otto_l3_fib_event_work {
	struct work_struct work;
	struct otto_l3_ctrl *ctrl;
	union {
		struct fib_entry_notifier_info fen_info;
		struct fib6_entry_notifier_info fen6_info;
		struct fib_rule_notifier_info fr_info;
	};
	unsigned int members;
	unsigned long event;
	bool ipv6;
};

struct otto_l3_walk_data {
	struct otto_l3_ctrl *ctrl;
	int port;
};

/* An RTL838x ROUTING row holds only the gateway's MAC: all routes go out with the one
 * switch MAC
 */
static int otto_l3_838x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
				 struct otto_l3_dmac *dmac)
{
	u32 data[2];
	int err;

	err = otto_table_read(RTL8380_TBL_ROUTING, idx, &data);
	dmac->mac = (u64)(data[0] & 0xffff) << 32 | data[1];
	dmac->smac_id = 0;

	return err;
}

static int otto_l3_838x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
				 const struct otto_l3_dmac *dmac)
{
	u32 data[2] = { dmac->mac >> 32, dmac->mac };

	return otto_table_write(RTL8380_TBL_ROUTING, idx, &data);
}

/* A ROUTING row holds a gateway's MAC and the switch MAC entry to route with
 * (SW_MAC_IDX). The routes through one gateway out of one device share a row,
 * the way RTL930x routes share a DMAC entry: the L2 entry of the gateway names
 * one row, whichever route claimed it.
 */
static int otto_l3_839x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
				 struct otto_l3_dmac *dmac)
{
	u32 data[2];
	u64 v;
	int err;

	err = otto_table_read(RTL8390_TBL_ROUTING, idx, &data);
	v = (u64)data[0] << 32 | data[1];
	dmac->mac = v >> 16;
	dmac->smac_id = (v >> 12) & 0xf;

	return err;
}

static int otto_l3_839x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
				 const struct otto_l3_dmac *dmac)
{
	u32 data[2] = { dmac->mac >> 16, dmac->mac << 16 | (dmac->smac_id & 0xf) << 12 };

	return otto_table_write(RTL8390_TBL_ROUTING, idx, &data);
}

/* An entry of the switch's own MACs: SA_47_32 in the low half of the first
 * word, SA_31_0 in the second (Realtek GPL SDK, rtk_cypress_regField_list.c)
 */
static int otto_l3_839x_get_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 hi = 0, lo = 0;
	int err;

	err = regmap_read(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8, &hi);
	if (err)
		return err;
	err = regmap_read(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8 + 4, &lo);
	if (err)
		return err;

	*mac = (u64)(hi & 0xffff) << 32 | lo;

	return 0;
}

static int otto_l3_839x_set_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int err;

	err = regmap_write(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8, mac >> 32);
	if (err)
		return err;

	return regmap_write(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8 + 4, mac);
}

/* Each prefix row is a pair of the PIE rules L3 keeps for itself */
#define PIE_ROUTE_ROWS		(PIE_L3_RULES / 2)

/* Take only routed frames of this family. Traffic bridged to another
 * station must pass both guards, including while rebuilding both tables.
 */
static int otto_l3_83xx_guard_write(struct otto_l3_ctrl *ctrl, bool ipv6, bool enable,
				    bool temporary)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u8 frame_type = ipv6 ? 3 : 2;
	struct pie_rule pr = {};
	int idx = ipv6 ? 1 : 0;
	int err;

	if (enable) {
		pr.valid = true;
		pr.is_ipv6 = ipv6;
		pr.frame_type = frame_type;
		pr.frame_type_m = 3;
		pr.dmac_hit_sw = true;
		pr.dmac_hit_sw_m = true;
		pr.fwd_sel = true;
		pr.fwd_act = PIE_ACT_REDIRECT_TO_PORT;
		pr.fwd_data = priv->r->cpu_port;
	}

	if (temporary) {
		idx = priv->pie->l3_first - priv->pie->hold_rules + idx * PIE_BLOCK_SIZE;
		err = priv->pie->rule_install(priv, &pr, idx);
	} else {
		err = otto_pie_83xx_l3_rule_write(priv, idx, &pr);
	}
	if (err)
		return err;

	if (temporary)
		err = priv->pie->rule_read(priv, idx, &pr);
	else
		err = otto_pie_83xx_l3_rule_read(priv, idx, &pr);
	if (err)
		return err;
	if (!enable)
		return pr.valid ? -EIO : 0;

	/* Only the IP family and the switch MAC hit may restrict a guard. */
	if (pr.spmmask_fix_m || pr.spn_m || pr.mgnt_vlan_m || pr.not_first_frag_m ||
	    pr.frame_type_l4_m || pr.frame_type_l2_m || pr.otag_fmt_m || pr.itag_fmt_m ||
	    pr.otag_exist_m || pr.itag_exist_m || pr.spm_m || pr.dip_m ||
	    !ipv6_addr_any(&pr.dip6_m) || pr.icmp_igmp_m || pr.tos_proto_m)
		return -EIO;

	if (!pr.valid || pr.frame_type != frame_type || pr.frame_type_m != 3 ||
	    !pr.dmac_hit_sw || !pr.dmac_hit_sw_m || pr.cond_not || pr.cond_and1 || pr.cond_and2 ||
	    !pr.fwd_sel || pr.fwd_act != PIE_ACT_REDIRECT_TO_PORT ||
	    pr.fwd_data != priv->r->cpu_port)
		return -EIO;

	return 0;
}

static int otto_l3_83xx_fib_guard(struct otto_l3_ctrl *ctrl, bool ipv6, bool enable)
{
	return otto_l3_83xx_guard_write(ctrl, ipv6, enable, false);
}

static int otto_l3_guard_set(struct otto_l3_ctrl *ctrl, u8 want);

/* A replay cannot repair a partial move: even a complete FIB dump does
 * not tell us where the stale hardware entries are.
 */
static void otto_l3_mark_stale(struct otto_l3_ctrl *ctrl)
{
	ctrl->prefix_rows_stale = true;
	otto_l3_guard_set(ctrl, FIB_GUARD_BOTH);
}

/* Probe holds the work disabled through the first replay attempt, and a
 * work that is disabled does not queue: the request is noted first, for probe
 * to find once it has enabled the work.
 */
static void otto_l3_resync_request(struct otto_l3_ctrl *ctrl, unsigned long delay)
{
	WRITE_ONCE(ctrl->resync_wanted, true);
	smp_mb(); /* pairs with the one after enable_delayed_work() in probe */
	queue_delayed_work(system_long_wq, &ctrl->resync_work, delay);
}

static u8 otto_l3_guard_bit(u8 type)
{
	return type == ROUTE_TYPE_IP6UC ? FIB_GUARD_V6 : FIB_GUARD_V4;
}

/* A hole can send packets down a shorter prefix. Hold the affected
 * family on the CPU until a complete replay proves the hole is gone.
 */
static void otto_l3_fib_failed(struct otto_l3_ctrl *ctrl, u8 type)
{
	u8 bit = otto_l3_guard_bit(type);

	if (!ctrl->cfg->fib_guard || ctrl->prefix_rows_stale)
		return;

	if (ctrl->replaying) {
		ctrl->replay_failed |= bit;
		return;
	}

	if (!(ctrl->guard_want & bit))
		otto_l3_guard_set(ctrl, ctrl->guard_want | bit);
	if (!(ctrl->prefix_full & bit))
		otto_l3_resync_request(ctrl, HZ);
}

/* Whether the destination of @inner lies inside the prefix of @outer */
static bool otto_l3_83xx_dst_within(const struct pie_rule *outer, const struct pie_rule *inner)
{
	if (outer->frame_type != inner->frame_type)
		return false;

	if (outer->frame_type == 3) {
		for (int i = 0; i < 4; i++)
			if ((inner->dip6_m.s6_addr32[i] & outer->dip6_m.s6_addr32[i]) !=
			    outer->dip6_m.s6_addr32[i])
				return false;

		return !ipv6_masked_addr_cmp(&inner->dip6, &outer->dip6_m, &outer->dip6);
	}

	return (inner->dip_m & outer->dip_m) == outer->dip_m &&
	       !((inner->dip ^ outer->dip) & outer->dip_m);
}

/* Whether the first rule of a row takes every frame the second one matches,
 * so that the second one is never reached: a destination inside the first
 * rule's prefix, no port the first rule leaves out, and no destination MAC
 * the first rule does not take.
 */
static bool otto_l3_83xx_rule_shadows(const struct pie_rule *first, const struct pie_rule *second)
{
	return first->valid && !first->spm_m && otto_l3_83xx_dst_within(first, second) &&
	       !(first->dmac_hit_sw_m && first->dmac_hit_sw &&
		 !(second->dmac_hit_sw_m && second->dmac_hit_sw));
}

/* Whether a row a write failed on can stay as it is, with @first the rule its
 * first entry holds now (NULL: none) and @want the rule it was to hold. The
 * second rule, read into @second so that the caller's stack frame holds no
 * further rule, may stay behind a first rule that takes all its frames.
 * Without a first rule, a row that was to hold a route needs a second rule
 * that traps all of the prefix, or its frames go on to a shorter
 * prefix further down.
 */
static bool otto_l3_83xx_row_safe(struct otto_dsa_priv *priv, int idx,
				  const struct pie_rule *first, const struct pie_rule *want,
				  struct pie_rule *second)
{
	if (otto_pie_83xx_l3_rule_read(priv, 2 * idx + 1, second))
		return false;

	if (first)
		return !second->valid || otto_l3_83xx_rule_shadows(first, second);

	if (!want->valid)
		return !second->valid;

	return second->valid && second->fwd_sel && second->fwd_act == PIE_ACT_REDIRECT_TO_PORT &&
	       second->fwd_data == priv->r->cpu_port && !second->spm_m &&
	       otto_l3_83xx_dst_within(second, want);
}

/* The prefix rows of an RTL838x or RTL839x are pairs of the PIE rules L3
 * keeps for itself. The first rule matches the destination prefix. One that
 * forwards points at the gateway's L2 entry, which names the ROUTING row
 * holding the gateway's MAC, and leaves out the ingress ports isolation would
 * drop the routed frame from. One that traps redirects to the CPU port, and
 * only frames addressed to one of the switch's MACs (SWITCHMAC): a frame for
 * another station with the same destination goes its way. The second rule
 * traps what the first left out, so that it reaches the CPU instead of a
 * shorter prefix in a later row. Without a route, both are cleared.
 */
static int otto_l3_83xx_route_write(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_route *rt)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct pie_rule pr = {}, trap = {}, all = {};
	const struct pie_rule *first;
	int err, ret = 0;
	bool failed;

	/* The rows otto_l3_route_place() hands out stay below prefix_rows */
	BUILD_BUG_ON(2 * PIE_ROUTE_ROWS > PIE_L3_RULES);

	if (rt && rt->attr.valid) {
		pr.valid = true;
		if (rt->attr.type == ROUTE_TYPE_IP6UC) {
			struct in6_addr ones;

			memset(&ones, 0xff, sizeof(ones));
			pr.is_ipv6 = true;
			pr.dip6 = rt->dst_ip6;
			ipv6_addr_prefix(&pr.dip6_m, &ones, rt->prefix_len);
			pr.frame_type = 3;	/* IPv6 */
		} else {
			pr.dip = rt->dst_ip;
			pr.dip_m = inet_make_mask(rt->prefix_len);
			/* The DIP fields hold part of an IPv6 destination as well */
			pr.frame_type = 2;	/* IPv4 */
		}
		pr.frame_type_m = 0x3;
		pr.fwd_sel = true;

		if (rt->pr.packet_cntr >= 0) {
			pr.log_sel = true;
			pr.log_data = rt->pr.packet_cntr;
		}

		/* The same match, counted on the same counter */
		trap = pr;
		trap.fwd_act = PIE_ACT_REDIRECT_TO_PORT;
		trap.fwd_data = priv->r->cpu_port;
		trap.dmac_hit_sw = true;
		trap.dmac_hit_sw_m = true;
		all = trap;

		if (rt->attr.action == ROUTE_ACT_FORWARD) {
			pr.fwd_act = PIE_ACT_ROUTE_UC;
			pr.fwd_data = rt->nh.l2_id;
			/* An SPM of 0 under the mask: the ingress port is not one of them */
			pr.spm_m = otto_iso_83xx_ingress_blocked(priv, rt->nh.port);
			if (!pr.spm_m)
				trap = (struct pie_rule){};
		} else {
			pr = trap;
			trap = (struct pie_rule){};
		}
	}

	/* The two rules cannot change at once, so each step leaves a pair that
	 * sends every frame of the prefix its way: a trap rule goes in before
	 * the forward rule leaves its ports to it, and out after the forward rule
	 * takes them back. What a failed write leaves in the second rule is
	 * checked below.
	 */
	if (trap.valid) {
		err = otto_pie_83xx_l3_rule_write(priv, 2 * idx + 1, &trap) ?:
		      otto_pie_83xx_l3_rule_write(priv, 2 * idx, &pr);
	} else {
		err = otto_pie_83xx_l3_rule_write(priv, 2 * idx, &pr);
		if (!err)
			ret = otto_pie_83xx_l3_rule_write(priv, 2 * idx + 1, &trap);
	}

	/* After a failed write the first rule traps the prefix on all ports,
	 * which needs no second rule
	 */
	failed = err || ret;
	first = &pr;
	if (err && all.valid && !otto_pie_83xx_l3_rule_write(priv, 2 * idx, &all)) {
		first = &all;
		/* A route that traps asked for just this rule */
		if (rt->attr.action == ROUTE_ACT_FORWARD)
			dev_err(ctrl->dev, "L3 rules of row %d not written, trapping: %d\n",
				idx, err);
		else
			err = 0;
	} else if (err) {
		first = NULL;
		dev_err(ctrl->dev, "L3 rules of row %d not written: %d\n", idx, err);
	}

	/* A second rule that did not go, left from the route the row held
	 * before, can match frames of another prefix ahead of the row that
	 * prefix moved to, and a row with neither rule sends the prefix on
	 * to a shorter one. Otherwise the rows no longer route as the
	 * list says. trap is written and done with, and takes the second rule.
	 */
	if (failed && !otto_l3_83xx_row_safe(priv, idx, first, &pr, &trap)) {
		otto_l3_mark_stale(ctrl);
		dev_err(ctrl->dev,
			"L3 row %d not left in a state it can route with, no prefix route will be placed again\n",
			idx);
		err = err ?: ret ?: -EIO;
	}

	if (err && rt && rt->attr.valid)
		otto_l3_fib_failed(ctrl, rt->attr.type);

	/* After a failed write, a mask no ports give: the next change of
	 * isolation writes the row again
	 */
	if (rt && rt->attr.valid)
		rt->ingress_blocked = err ? U64_MAX : pr.spm_m;

	return err;
}

/* A rule holds nothing its route does not, and counts its packets apart from
 * it, so a move writes the routes again at their new rows. The routes still
 * name the rows they leave. The ranges overlap by one row per insertion or
 * removal, so the copy runs away from the direction of travel. A rule that
 * was not written may be half written, so a failed write leaves the block
 * half shifted wherever it happens.
 */
static int otto_l3_83xx_route_rows_move(struct otto_l3_ctrl *ctrl, int dst, int src, int count)
{
	for (int n = 0; n < count; n++) {
		int i = dst > src ? count - 1 - n : n;
		struct otto_l3_route *q, *at = NULL;

		list_for_each_entry(q, &ctrl->routes_list, list) {
			if (!q->is_host_route && q->row == src + i) {
				at = q;
				break;
			}
		}

		if (otto_l3_83xx_route_write(ctrl, dst + i, at))
			return -EIO;
	}

	return 0;
}

/* A PIE rule matches a whole IPv6 destination, in any row */
static int otto_l3_83xx_v6_slot_to_row(struct otto_l3_ctrl *ctrl, int slot)
{
	return PIE_ROUTE_ROWS - 1 - slot;
}

static int otto_l3_83xx_v6_row_to_slot(struct otto_l3_ctrl *ctrl, int row)
{
	return PIE_ROUTE_ROWS - 1 - row;
}

/* Whether a rule read back matches the destination and mask of the route */
static bool otto_l3_83xx_rule_has_dst(const struct pie_rule *pr, const struct otto_l3_route *rt)
{
	if (rt->attr.type == ROUTE_TYPE_IP6UC) {
		struct in6_addr ones, mask;

		memset(&ones, 0xff, sizeof(ones));
		ipv6_addr_prefix(&mask, &ones, rt->prefix_len);
		return pr->frame_type == 3 && ipv6_addr_equal(&pr->dip6, &rt->dst_ip6) &&
		       ipv6_addr_equal(&pr->dip6_m, &mask);
	}

	return pr->frame_type == 2 && pr->dip == rt->dst_ip &&
	       pr->dip_m == inet_make_mask(rt->prefix_len);
}

/* The rules otto_l3_83xx_route_write() wrote for the route, read back: the
 * destination and mask of the first, where it sends the frame, and the trap
 * rule behind it when it leaves out ports, or when a failed write emptied it
 */
static int otto_l3_83xx_route_matches(struct otto_l3_ctrl *ctrl, int row,
				      struct otto_l3_route *rt)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	bool fwd = rt->attr.action == ROUTE_ACT_FORWARD;
	struct pie_rule pr, trap;
	int err;

	err = otto_pie_83xx_l3_rule_read(priv, 2 * row, &pr);
	if (err)
		return err;

	if (pr.valid) {
		if (!pr.fwd_sel || !otto_l3_83xx_rule_has_dst(&pr, rt))
			return 0;

		/* A forwarding route whose write failed traps the prefix on all ports */
		if (pr.fwd_act == PIE_ACT_REDIRECT_TO_PORT &&
		    pr.fwd_data == priv->r->cpu_port && !pr.spm_m)
			return 1;

		if (!fwd || pr.fwd_act != PIE_ACT_ROUTE_UC || pr.fwd_data != rt->nh.l2_id)
			return 0;

		if (!pr.spm_m)
			return 1;
	}

	err = otto_pie_83xx_l3_rule_read(priv, 2 * row + 1, &trap);
	if (err)
		return err;

	return trap.valid && trap.fwd_sel && trap.fwd_act == PIE_ACT_REDIRECT_TO_PORT &&
	       trap.fwd_data == priv->r->cpu_port && !trap.spm_m &&
	       otto_l3_83xx_rule_has_dst(&trap, rt);
}

static int otto_l3_setup_port_macs(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct net_device *dev;
	int err;
	u64 mac;

	/* Configure the switch's own MAC addresses used when routing packets */
	dev_dbg(ctrl->dev, "got port %08x\n", (u32)priv->ports[priv->r->cpu_port].dp);
	dev = priv->ports[priv->r->cpu_port].dp->user;
	mac = ether_addr_to_u64(dev->dev_addr);

	/* Entry 0 is the switch's own MAC, the others wait for a device with a
	 * MAC of its own (otto_l3_switch_mac_get()). On RTL838x it is the only
	 * one, and the ethernet driver writes it.
	 */
	ctrl->switch_macs[0] = mac;
	if (!ctrl->cfg->set_smac)
		return 0;

	err = ctrl->cfg->set_smac(ctrl, 0, mac);
	for (int i = 1; i < ctrl->cfg->n_switch_macs && !err; i++)
		err = ctrl->cfg->set_smac(ctrl, i, SWITCH_MAC_FREE);

	return err;
}

/* ROUTING_EXCPT_CTRL has the same fields on RTL838x and RTL839x */
static int otto_l3_83xx_setup(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 reg = ctrl->cfg->excpt_ctrl;
	int err;

	if (ctrl->cfg->smac_per_route) {
		err = otto_l3_setup_port_macs(ctrl);
		if (err)
			return err;
	}

	/* A routed packet whose TTL runs out goes to the CPU, which answers
	 * it with Time Exceeded, instead of being dropped. IP4_TTL_EXECEED,
	 * bits 3:2: 0 drop, 1 forward, 2 trap (Realtek GPL SDK,
	 * dal_cypress_trap.c).
	 */
	err = regmap_write_bits(priv->map, reg, 0x3 << 2, 2 << 2);
	if (err)
		return err;

	/* The same for an IPv6 packet whose hop limit runs out, answered with
	 * Time Exceeded: IP6_HL_EXCEED, bits 9:8.
	 */
	err = regmap_write_bits(priv->map, reg, 0x3 << 8, 2 << 8);
	if (err)
		return err;

	/* A packet routed through a gateway whose L2 entry has aged out goes
	 * to the CPU alone. Forwarded, the default, it is routed and reaches
	 * the CPU as well, which routes it a second time. ROUTING_AGE, bits
	 * 15:14, same encoding.
	 */
	err = regmap_write_bits(priv->map, reg, 0x3 << 14, 2 << 14);
	if (err)
		return err;

	/* A packet a route matches that was not sent to a switch MAC is no
	 * routed packet: bridge it. GW_MAC_ERR, bits 13:12: 0 drop, 1 forward
	 * on L2, 2 trap. That is the reset value, but a driver loaded again
	 * finds the switch as the last one left it.
	 */
	return regmap_write_bits(priv->map, reg, 0x3 << 12, 1 << 12);
}

static u32 otto_l3_930x_hash4(u32 ip, int algorithm)
{
	u32 s0, s1, pH;
	u32 rows[4];
	u32 hash;

	rows[0] = HASH_PICK(ip, 27, 5);
	rows[1] = HASH_PICK(ip, 18, 9);
	rows[2] = HASH_PICK(ip, 9, 9);
	rows[3] = HASH_PICK(ip, 0, 9);

	if (!algorithm) {
		hash = rows[0] ^ rows[1] ^ rows[2] ^ rows[3];
	} else {
		s0 = rows[0] + rows[1] + rows[2];
		s1 = (s0 & 0x1ff) + ((s0 & (0x1ff << 9)) >> 9);
		pH = (s1 & 0x1ff) + ((s1 & (0x1ff << 9)) >> 9);
		hash = pH ^ rows[3];
	}
	return hash;
}

/* The SDK folds the upper 96 address bits into nine-bit XOR chunks.
 * The low 32 bits use the IPv4 hash, including its end-around-carry variant.
 */
static u32 otto_l3_930x_hash6(const struct in6_addr *ip, int algorithm)
{
	const u8 *bytes = ip->s6_addr;
	u32 hash = bytes[0] >> 6;
	unsigned int bit, byte;
	u32 word;

	for (bit = 2; bit < 96; bit += 9) {
		byte = bit / 8;
		word = bytes[byte] << 8;
		if (byte + 1 < 12)
			word |= bytes[byte + 1];
		hash ^= (word >> (7 - bit % 8)) & 0x1ff;
	}
	return hash ^ otto_l3_930x_hash4(be32_to_cpu(ip->s6_addr32[3]), algorithm);
}

/*
 * Get the Destination-MAC of an L3 egress interface or the Source MAC for routed packets
 * from the SoC's L3_EGR_INTF_MAC table. Indexes 0-2047 are DMACs, 2048+ are SMACs
 */
static int otto_l3_930x_get_egress_mac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac)
{
	u32 data[2];
	int err;

	err = otto_table_read(RTL9300_TBL_L3_EGR_INTF_MAC, idx, &data);
	*mac = (u64)data[0] << 32 | data[1];

	return err;
}

/* Set the Destination-MAC of a route or the Source MAC of an L3 egress interface
 * in the SoC's L3_EGR_INTF_MAC table. Indexes 0-2047 are DMACs, 2048+ are SMACs
 */
static int otto_l3_930x_set_egress_mac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac)
{
	u32 data[2] = { mac >> 32, mac };

	dev_dbg(ctrl->dev, "setting index %d to %016llx\n", idx, mac);
	return otto_table_write(RTL9300_TBL_L3_EGR_INTF_MAC, idx, &data);
}

/* The egress interface of a next hop names the source MAC, not its DMAC */
static int otto_l3_930x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
				 struct otto_l3_dmac *dmac)
{
	dmac->smac_id = 0;

	return otto_l3_930x_get_egress_mac(ctrl, idx, &dmac->mac);
}

static int otto_l3_930x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
				 const struct otto_l3_dmac *dmac)
{
	return otto_l3_930x_set_egress_mac(ctrl, idx, dmac->mac);
}

static int otto_l3_930x_get_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac)
{
	return otto_l3_930x_get_egress_mac(ctrl, L3_EGRESS_DMACS + idx, mac);
}

static int otto_l3_930x_set_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac)
{
	return otto_l3_930x_set_egress_mac(ctrl, L3_EGRESS_DMACS + idx, mac);
}

/* Decode a host route entry fetched into @data. Returns false unless it is a
 * valid unicast entry; valid is set for any entry, type for any valid one.
 */
static bool otto_l3_930x_host_route_decode(const u32 *data, struct otto_l3_route *rt)
{
	u32 v = data[0];

	rt->attr.valid = !!(v & BIT(31));
	if (!rt->attr.valid)
		return false;
	rt->attr.type = (v >> 29) & 0x3;
	switch (rt->attr.type) {
	case ROUTE_TYPE_IP4UC:
		rt->dst_ip = data[4];
		break;
	case ROUTE_TYPE_IP6UC:
		ipv6_addr_set(&rt->dst_ip6,
			      data[1], data[2],
			      data[3], data[4]);
		break;
	default:
		return false;
	}

	rt->attr.hit = !!(v & BIT(20));
	rt->attr.dst_null = !!(v & BIT(19));
	rt->attr.action = (v >> 17) & 3;
	rt->nh.id = (v >> 6) & 0x7ff;
	rt->attr.ttl_dec = !!(v & BIT(5));
	rt->attr.ttl_check = !!(v & BIT(4));
	rt->attr.qos_as = !!(v & BIT(3));
	rt->attr.qos_prio =  v & 0x7;

	return true;
}

/* Read a host route entry from the table using its index. Only IPv4 and IPv6 unicast supported */
static int otto_l3_930x_host_route_read(struct otto_l3_ctrl *ctrl, int idx,
					struct otto_l3_route *rt)
{
	/* Only the unicast layout is handled below */
	u32 data[5];
	int err;

	idx = ((idx / 6) * 8) + (idx % 6);

	err = otto_table_read(RTL9300_TBL_L3_HOST_ROUTE_IPUC, idx, &data);
	if (err)
		return err;
	if (!otto_l3_930x_host_route_decode(data, rt)) {
		if (rt->attr.valid)
			dev_warn(ctrl->dev, "route type not supported\n");
		return 0;
	}

	dev_dbg(ctrl->dev, "index %d is valid: %d\n", idx, rt->attr.valid);
	dev_dbg(ctrl->dev, "next_hop: %d, hit: %d, action :%d, ttl_dec %d, ttl_check %d, dst_null %d\n",
		rt->nh.id, rt->attr.hit, rt->attr.action, rt->attr.ttl_dec, rt->attr.ttl_check,
		rt->attr.dst_null);
	dev_dbg(ctrl->dev, "Destination: %pI4\n", &rt->dst_ip);

	return 0;
}

/* Write a host route entry from the table using its index. Only unicast routes supported */
static int otto_l3_930x_host_route_write(struct otto_l3_ctrl *ctrl, int idx,
					 struct otto_l3_route *rt)
{
	/* Only the unicast layout is handled below */
	struct otto_l3_route_attr attr = rt->attr;
	u32 data[5];
	u32 v;
	int err;

	otto_l3_route_attrs(ctrl, &attr);

	idx = ((idx / 6) * 8) + (idx % 6);

	dev_dbg(ctrl->dev, "index %d is valid: %d\n", idx, rt->attr.valid);
	dev_dbg(ctrl->dev, "next_hop: %d, hit: %d, action :%d, ttl_dec %d, ttl_check %d, dst_null %d\n",
		rt->nh.id, rt->attr.hit, rt->attr.action, rt->attr.ttl_dec, rt->attr.ttl_check,
		rt->attr.dst_null);
	dev_dbg(ctrl->dev, "GW: %pI4, prefix_len: %d\n", &rt->dst_ip, rt->prefix_len);

	v = rt->attr.valid ? BIT(31) : 0;
	v |= (rt->attr.type & 0x3) << 29;
	v |= rt->attr.hit ? BIT(20) : 0;
	v |= attr.dst_null ? BIT(19) : 0;
	v |= (attr.action & 0x3) << 17;
	v |= (otto_l3_route_nexthop(ctrl, rt) & 0x7ff) << 6;
	v |= attr.ttl_dec ? BIT(5) : 0;
	v |= attr.ttl_check ? BIT(4) : 0;
	v |= rt->attr.qos_as ? BIT(3) : 0;
	v |= rt->attr.qos_prio & 0x7;

	data[0] = v;
	switch (rt->attr.type) {
	case ROUTE_TYPE_IP4UC:
		data[1] = 0;
		data[2] = 0;
		data[3] = 0;
		data[4] = rt->dst_ip;
		break;
	case ROUTE_TYPE_IP6UC:
		data[1] = rt->dst_ip6.s6_addr32[0];
		data[2] = rt->dst_ip6.s6_addr32[1];
		data[3] = rt->dst_ip6.s6_addr32[2];
		data[4] = rt->dst_ip6.s6_addr32[3];
		break;
	case ROUTE_TYPE_IP4MC:
	case ROUTE_TYPE_IP6MC:
		dev_warn(ctrl->dev, "route type not supported\n");
		return -EOPNOTSUPP;
	}

	err = otto_table_write(RTL9300_TBL_L3_HOST_ROUTE_IPUC, idx, &data);
	if (!err && rt->parent)
		rt->synth_slot = (idx / 8) * 6 + idx % 8;
	return err;
}

/* Slots one entry occupies, by type: IPv4 unicast, IPv4 multicast, IPv6
 * unicast, IPv6 multicast. They come from the SDK allocator rather than from
 * the entry size, which does not imply them.
 */
static const u8 otto_l3_930x_slot_widths[] = { 1, 2, 3, 6 };

/* Return a logical slot, -ENOENT for a missing route, or -ENOSPC if full. */
static int otto_l3_930x_find_slot(struct otto_l3_ctrl *ctrl, struct otto_l3_route *rt, bool must_exist)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int slot_width, algorithm, addr, idx, err, width;
	struct otto_l3_route route_entry;
	u32 hash, occupied, mask, v;

	slot_width = otto_l3_930x_slot_widths[rt->attr.type & 0x3];

	for (int t = 0; t < 2; t++) {
		err = regmap_read(priv->map, RTL930X_L3_HOST_TBL_CTRL, &v);
		if (err)
			return err;
		algorithm = (v >> (2 + t)) & 0x1;
		hash = rt->attr.type == ROUTE_TYPE_IP6UC ?
			otto_l3_930x_hash6(&rt->dst_ip6, algorithm) :
			otto_l3_930x_hash4(rt->dst_ip, algorithm);
		occupied = 0;

		/* Walk entry boundaries, not continuation slots: IPv6 unicast
		 * occupies slots 0..2 or 3..5, and multicast can also span slots.
		 * A free starting slot alone does not make the whole group free.
		 */
		for (int slot = 0; slot < 6; slot += width) {
			addr = (t << 12) | ((hash & 0x1ff) << 3) | slot;
			idx = (addr / 8) * 6 + addr % 8;
			err = otto_l3_930x_host_route_read(ctrl, idx, &route_entry);
			if (err)
				return err;
			width = route_entry.attr.valid ?
				otto_l3_930x_slot_widths[route_entry.attr.type] : 1;
			if (!route_entry.attr.valid) {
				/* A single-slot entry fits in the first free slot,
				 * so there is no need to read the rest of the bucket.
				 */
				if (!must_exist && slot_width == 1)
					return (addr / 8) * 6 + addr % 8;
				continue;
			}
			occupied |= ((1U << width) - 1) << slot;
			if (!must_exist || route_entry.attr.type != rt->attr.type)
				continue;
			if (rt->attr.type == ROUTE_TYPE_IP4UC && route_entry.dst_ip == rt->dst_ip)
				return idx;
			if (rt->attr.type == ROUTE_TYPE_IP6UC &&
			    ipv6_addr_equal(&route_entry.dst_ip6, &rt->dst_ip6))
				return idx;
		}
		if (must_exist)
			continue;
		for (int slot = 0; slot + slot_width <= 6; slot += slot_width) {
			mask = ((1U << slot_width) - 1) << slot;
			if (occupied & mask)
				continue;
			addr = (t << 12) | ((hash & 0x1ff) << 3) | slot;
			return (addr / 8) * 6 + addr % 8;
		}
	}

	return must_exist ? -ENOENT : -ENOSPC;
}

/*
 * Reads a MAC entry for L3 termination as entry point for routing from the hardware table.
 * idx is the index into the L3_ROUTER_MAC table
 */
static void otto_l3_930x_get_router_mac(struct otto_l3_ctrl *ctrl,
					u32 idx, struct otto_l3_router_mac *m)
{
	u32 data[7];
	u32 v, w;

	otto_table_read(RTL9300_TBL_L3_ROUTER_MAC, idx, &data);
	v = data[0];
	w = data[3];
	m->valid = !!(v & BIT(20));
	if (!m->valid)
		return;

	m->p_type = !!(v & BIT(19));
	m->p_id = (v >> 13) & 0x3f;  /* trunk id of port */
	m->vid = v & 0xfff;
	m->vid_mask = w & 0xfff;
	m->action = data[6] & 0x7;
	m->mac_mask = ((u64)(data[4] & 0xffff) << 32) | data[5];
	m->mac = ((((u64)data[1]) << 32) & 0xffffffffffffULL) | data[2];
	/* Bits L3_INTF and BMSK_L3_INTF are 0 */
}

/*
 * Writes a MAC entry for L3 termination as entry point for routing into the hardware table
 * idx is the index into the L3_ROUTER_MAC table
 */
static void otto_l3_930x_set_router_mac(struct otto_l3_ctrl *ctrl,
					u32 idx, struct otto_l3_router_mac *m)
{
	u32 data[7];
	u32 v, w;

	v = m->valid ? BIT(20) : 0; /* port type is 0: individual */
	v |= (m->p_id & 0x3f) << 13;
	v |= (m->vid & 0xfff); /* Set the interface_id to the vlan id */

	w = m->vid_mask;
	w |= (m->p_id_mask & 0x3f) << 13;

	data[0] = v;
	data[3] = w;

	/* Set MAC address, L3_INTF (bit 12 in register 1) needs to be 0 */
	data[2] = (u32)(m->mac);
	data[1] = m->mac >> 32;

	/* Set MAC address mask, BMSK_L3_INTF (bit 12 in register 5) needs to be 0 */
	data[4] = (u32)(m->mac_mask >> 32);
	data[5] = (u32)m->mac_mask;

	data[6] = m->action & 0x7;

	dev_dbg(ctrl->dev, "writing index %d: %08x %08x %08x %08x %08x %08x %08x\n", idx,
		 data[0], data[1], data[2], data[3], data[4], data[5], data[6]);
	otto_table_write(RTL9300_TBL_L3_ROUTER_MAC, idx, &data);
}

/* Destination MAC and L3 egress interface ID of a nexthop entry from the SoC's L3_NEXTHOP table */
static void otto_l3_930x_get_nexthop(struct otto_l3_ctrl *ctrl,
				     int idx, u16 *dmac_id, u16 *interface)
{
	u32 v;

	otto_table_read(RTL9300_TBL_L3_NEXTHOP, idx, &v);

	*dmac_id = (v >> 7) & 0x7fff;
	*interface = v & 0x7f;
}

/*
 * Set the destination MAC and L3 egress interface ID for a nexthop entry in the SoC's L3_NEXTHOP
 * table. The nexthop entry is identified by idx. dmac_id is the reference to the L2 entry in the
 * L2 forwarding table, special values are
 * 0x7ffe: TRAP2CPU
 * 0x7ffd: TRAP2MASTERCPU
 * 0x7fff: DMAC_ID_DROP
 */
static int otto_l3_930x_set_nexthop(struct otto_l3_ctrl *ctrl,
				    int idx, u16 dmac_id, u16 interface)
{
	u32 v = ((dmac_id & 0x7fff) << 7) | (interface & 0x7f);

	dev_dbg(ctrl->dev, "Writing to L3_NEXTHOP table, index %d, dmac_id %d, interface %d\n",
		idx, dmac_id, interface);

	dev_dbg(ctrl->dev, "value at index 0: %08x\n", v);
	return otto_table_write(RTL9300_TBL_L3_NEXTHOP, idx, &v);
}

/* Prefix length of an IPv6 mask, i.e. how many leading bits are set */
static int otto_l3_930x_mask6_len(const struct in6_addr *mask)
{
	int len = 0;

	for (int i = 0; i < 4; i++) {
		u32 word = ntohl(mask->s6_addr32[i]);

		if (word == 0xffffffff) {
			len += 32;
			continue;
		}

		return len + 32 - fls(~word);
	}

	return len;
}

/* Decode a prefix route entry fetched into @data. Returns false unless it is
 * a valid unicast entry; valid is set for any entry, type for any valid one.
 */
static bool otto_l3_930x_route_decode(const u32 *data, struct otto_l3_route *rt)
{
	bool host_route, default_route;
	struct in6_addr ip6_m;
	u32 v;

	rt->attr.valid = !!(data[0] & BIT(31));
	if (!rt->attr.valid)
		return false;

	rt->attr.type = (data[0] >> 29) & 0x3;

	v = data[10];
	host_route = !!(v & BIT(21));
	default_route = !!(v & BIT(20));
	rt->prefix_len = -1;

	switch (rt->attr.type) {
	case ROUTE_TYPE_IP4UC:
		rt->dst_ip = data[4];
		if (host_route)
			rt->prefix_len = 32;
		else if (default_route)
			rt->prefix_len = 0;
		else
			rt->prefix_len = inet_mask_len(data[9]);
		break;
	case ROUTE_TYPE_IP6UC:
		ipv6_addr_set(&rt->dst_ip6,
			      data[1], data[2],
			      data[3], data[4]);
		ipv6_addr_set(&ip6_m,
			      data[6], data[7],
			      data[8], data[9]);
		if (host_route)
			rt->prefix_len = 128;
		else if (default_route)
			rt->prefix_len = 0;
		else
			rt->prefix_len = otto_l3_930x_mask6_len(&ip6_m);
		break;
	default:
		return false;
	}

	rt->attr.hit = !!(v & BIT(22));
	rt->attr.action = (v >> 18) & 3;
	rt->nh.id = (v >> 7) & 0x7ff;
	rt->attr.ttl_dec = !!(v & BIT(6));
	rt->attr.ttl_check = !!(v & BIT(5));
	rt->attr.dst_null = !!(v & BIT(4));
	rt->attr.qos_as = !!(v & BIT(3));
	rt->attr.qos_prio =  v & 0x7;

	return true;
}

static int otto_l3_930x_route_matches(struct otto_l3_ctrl *ctrl, int row,
				      struct otto_l3_route *rt)
{
	struct otto_l3_route entry;
	u32 data[11];
	int err;

	err = otto_table_read(RTL9300_TBL_L3_PREFIX_ROUTE_IPUC, row, &data);
	if (err)
		return err;

	/* The next hop index a row carries is the one the route wrote: its
	 * own id once its gateway answered, and zero on a row that only
	 * traps, which the SDK keeps for exactly that. Comparing it with the
	 * route's own next hop tells two routes for one destination apart,
	 * whatever their action. Unicast rows routed through the CPU instead
	 * name the reserved CPU next hop; compare the encoded next hop.
	 * A row that is not unicast decodes as none.
	 */
	if (!otto_l3_930x_route_decode(data, &entry) || entry.attr.type != rt->attr.type ||
	    entry.prefix_len != rt->prefix_len ||
	    entry.nh.id != otto_l3_route_nexthop(ctrl, rt))
		return 0;

	if (rt->attr.type == ROUTE_TYPE_IP6UC)
		return ipv6_addr_equal(&entry.dst_ip6, &rt->dst_ip6);

	return entry.dst_ip == rt->dst_ip;
}

static void otto_l3_930x_net6_mask(int prefix_len, struct in6_addr *ip6_m)
{
	int o = prefix_len >> 3;
	int b = prefix_len & 0x7;

	memset(ip6_m, 0, sizeof(*ip6_m));
	memset(ip6_m->s6_addr, 0xff, o);
	if (b)
		ip6_m->s6_addr[o] = 0xff00 >> b;
}

/* Load the destination of a unicast route into the key of the hardware lookup */
static int otto_l3_930x_lookup_key_write(struct otto_l3_ctrl *ctrl, struct otto_l3_route *rt)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 key[4] = {};
	int err;

	err = regmap_write_bits(priv->map, RTL930X_L3_HW_LU_KEY_CTRL, 0x3 << 19,
				rt->attr.type << 19);
	if (err)
		return err;

	if (rt->attr.type) { /* IPv6 */
		struct in6_addr ip6;

		ipv6_addr_prefix(&ip6, &rt->dst_ip6, rt->prefix_len);
		for (int i = 0; i < 4; i++)
			key[i] = (__force u32)ip6.s6_addr32[i];
	} else { /* IPv4 */
		key[3] = rt->dst_ip & inet_make_mask(rt->prefix_len);
		dev_dbg(ctrl->dev, "searching for %pI4\n", &key[3]);
	}

	for (int i = 0; i < 4; i++) {
		err = regmap_write(priv->map, RTL930X_L3_HW_LU_KEY_IP_CTRL + (i << 2), key[i]);
		if (err)
			return err;
	}

	return 0;
}

/*
 * Look up the index of a prefix route in the routing table CAM for unicast IPv4/6 routes
 * using hardware offload. A lookup whose registers cannot be accessed did not
 * complete, and returns -ETIMEDOUT like one that times out.
 */
static int otto_l3_930x_route_lookup_hw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *rt)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 v;

	if (rt->attr.type == ROUTE_TYPE_IP4MC || rt->attr.type == ROUTE_TYPE_IP6MC)
		return -1;

	if (otto_l3_930x_lookup_key_write(ctrl, rt))
		return -ETIMEDOUT;

	/* Execute CAM lookup in SoC */
	if (regmap_write(priv->map, RTL930X_L3_HW_LU_CTRL, BIT(15)))
		return -ETIMEDOUT;

	/* Wait until execute bit clears and result is ready */
	if (regmap_read_poll_timeout(priv->map, RTL930X_L3_HW_LU_CTRL, v, !(v & BIT(15)),
				     20, 10000))
		return -ETIMEDOUT;

	dev_dbg(ctrl->dev, "found: %d, index: %d\n", !!(v & BIT(14)), v & 0x1ff);

	/* Test if search successful (BIT 14 set) */
	if (v & BIT(14))
		return v & 0x1ff;

	return -1;
}

/* Move count prefix route rows from src to dst. The rows are copied as they
 * are: re-encoding them would rebuild the entries from driver state, which
 * does not carry the hit bit, and would lose the multicast rows the driver
 * cannot decode. Returns -EAGAIN when no row was written and the table is as
 * it was, and -EIO when the block may be half shifted.
 */
static int otto_l3_930x_route_rows_move(struct otto_l3_ctrl *ctrl, int dst, int src, int count)
{
	u32 data[11];
	int handle, err = 0;

	handle = otto_table_acquire(RTL9300_TBL_L3_PREFIX_ROUTE_IPUC);
	if (handle < 0) {
		dev_err(ctrl->dev, "cannot move prefix route rows: %d\n", handle);
		return -EAGAIN;
	}

	/* The ranges overlap by one row per insertion or removal, so the copy
	 * runs away from the direction of travel. A read that fails hands back
	 * a cleared buffer, so a row is only written once its source is in.
	 */
	for (int n = 0; n < count; n++) {
		int i = dst > src ? count - 1 - n : n;
		bool unread;

		err = __otto_table_read(handle, src + i, &data);
		unread = err;
		if (!err)
			err = __otto_table_write(handle, dst + i, &data);
		if (err) {
			dev_err(ctrl->dev, "prefix route row %d not moved to %d: %d\n",
				src + i, dst + i, err);
			err = unread && !n ? -EAGAIN : -EIO;
			break;
		}
	}

	otto_table_release(handle);

	return err;
}

/* On RTL930x an IPv6 prefix route is matched over three consecutive rows, and
 * only rows 0 and 3 of every eight can hold the first of the three, so two rows
 * in every eight start no route at all. The last row one may start at is four
 * below the last row of the table. The IPv6 rows therefore run downwards from
 * there against the IPv4 rows, which run upwards from FIRST_PREFIX_ROW (Realtek
 * GPL SDK, dal_longan_l3.c: L3_ROUTE_TBL_USED, IS_L3_ROUTE_IPV6_IDX_VALID and
 * L3_ROUTE_IPV6_IDX_MAX).
 */
#define V6_PREFIX_ROWS		3
#define FIRST_V6_ROW		(MAX_ROUTES - 1 - 4)

static int otto_l3_930x_v6_slot_to_row(struct otto_l3_ctrl *ctrl, int slot)
{
	return FIRST_V6_ROW - (slot / 2) * 8 - (slot % 2) * V6_PREFIX_ROWS;
}

static int otto_l3_930x_v6_row_to_slot(struct otto_l3_ctrl *ctrl, int row)
{
	return 2 * (FIRST_V6_ROW / 8 - row / 8) + (row % 8 ? 0 : 1);
}

/* Write a prefix route into the routing table CAM at position idx
 * Currently only IPv4 and IPv6 unicast routes are supported
 */
static int otto_l3_930x_route_write(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_route *rt)
{
	struct otto_l3_route_attr attr = rt->attr;
	struct in6_addr ip6_m;
	u32 data[11];
	u32 v, ip4_m;

	otto_l3_route_attrs(ctrl, &attr);

	dev_dbg(ctrl->dev, "%s\n", __func__);
	dev_dbg(ctrl->dev, "index %d is valid: %d\n", idx, rt->attr.valid);
	dev_dbg(ctrl->dev, "nexthop: %d, hit: %d, action :%d, ttl_dec %d, ttl_check %d, dst_null %d\n",
		rt->nh.id, rt->attr.hit, rt->attr.action,
		rt->attr.ttl_dec, rt->attr.ttl_check, rt->attr.dst_null);
	dev_dbg(ctrl->dev, "GW: %pI4, prefix_len: %d\n", &rt->dst_ip, rt->prefix_len);

	v = rt->attr.valid ? BIT(31) : 0;
	v |= (rt->attr.type & 0x3) << 29;
	data[0] = v;

	v = rt->attr.hit ? BIT(22) : 0;
	v |= (attr.action & 0x3) << 18;
	v |= (otto_l3_route_nexthop(ctrl, rt) & 0x7ff) << 7;
	v |= attr.ttl_dec ? BIT(6) : 0;
	v |= attr.ttl_check ? BIT(5) : 0;
	v |= attr.dst_null ? BIT(4) : 0;
	v |= rt->attr.qos_as ? BIT(3) : 0;
	v |= rt->attr.qos_prio & 0x7;
	v |= rt->prefix_len == 0 ? BIT(20) : 0; /* set default route bit */

	/* set bit mask for entry type always to 0x3 */
	data[5] = 0x3 << 29;

	switch (rt->attr.type) {
	case ROUTE_TYPE_IP4UC:
		data[1] = 0;
		data[2] = 0;
		data[3] = 0;
		data[4] = rt->dst_ip;

		v |= rt->prefix_len == 32 ? BIT(21) : 0; /* set host-route bit */
		ip4_m = inet_make_mask(rt->prefix_len);
		data[6] = 0;
		data[7] = 0;
		data[8] = 0;
		data[9] = ip4_m;
		break;
	case ROUTE_TYPE_IP6UC:
		data[1] = rt->dst_ip6.s6_addr32[0];
		data[2] = rt->dst_ip6.s6_addr32[1];
		data[3] = rt->dst_ip6.s6_addr32[2];
		data[4] = rt->dst_ip6.s6_addr32[3];

		v |= rt->prefix_len == 128 ? BIT(21) : 0; /* set host-route bit */

		otto_l3_930x_net6_mask(rt->prefix_len, &ip6_m);

		data[6] = ip6_m.s6_addr32[0];
		data[7] = ip6_m.s6_addr32[1];
		data[8] = ip6_m.s6_addr32[2];
		data[9] = ip6_m.s6_addr32[3];
		break;
	case ROUTE_TYPE_IP4MC:
	case ROUTE_TYPE_IP6MC:
		dev_warn(ctrl->dev, "route type not supported\n");
		return -EOPNOTSUPP;
	}
	data[10] = v;

	dev_dbg(ctrl->dev, "%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
		 data[0], data[1], data[2], data[3], data[4], data[5],
		 data[6], data[7], data[8], data[9], data[10]);

	return otto_table_write(RTL9300_TBL_L3_PREFIX_ROUTE_IPUC, idx, &data);
}

static int otto_l3_port_lower_walk(struct net_device *lower, struct netdev_nested_priv *_priv)
{
	struct otto_l3_walk_data *data = (struct otto_l3_walk_data *)_priv->data;
	struct otto_dsa_priv *priv = data->ctrl->priv;
	struct otto_l3_ctrl *ctrl = data->ctrl;
	int ret = 0;
	int index;

	index = otto_dsa_port_from_netdev(lower, priv);
	data->port = index;
	if (index >= 0) {
		dev_dbg(ctrl->dev, "Found DSA-port, index %d\n", index);
		ret = 1;
	}

	return ret;
}

static int otto_l3_port_dev_lower_find(struct net_device *dev, struct otto_l3_ctrl *ctrl)
{
	struct otto_l3_walk_data data;
	struct netdev_nested_priv _priv;

	data.ctrl = ctrl;
	data.port = -EINVAL;
	_priv.data = (void *)&data;

	netdev_walk_all_lower_dev(dev, otto_l3_port_lower_walk, &_priv);

	return data.port;
}

/* The port @dev is, or is a VLAN device of. Such a device reaches its hosts
 * through that port alone.
 */
static int otto_l3_port_dev_find(struct net_device *dev, struct otto_l3_ctrl *ctrl)
{
	return otto_dsa_port_from_netdev(is_vlan_dev(dev) ? vlan_dev_real_dev(dev) : dev,
					 ctrl->priv);
}

/* On the RTL93xx, an L3 termination endpoint MAC address on which the router waits
 * for packets to be routed needs to be allocated.
 */
static int otto_l3_alloc_router_mac(struct otto_l3_ctrl *ctrl, u64 mac)
{
	struct otto_l3_router_mac m;
	int free_mac = -1;

	mutex_lock(ctrl->lock);
	for (int i = 0; i < MAX_ROUTER_MACS; i++) {
		ctrl->cfg->get_router_mac(ctrl, i, &m);
		if (free_mac < 0 && !m.valid) {
			free_mac = i;
			continue;
		}
		if (m.valid && m.mac == mac) {
			free_mac = i;
			break;
		}
	}

	if (free_mac < 0) {
		dev_err(ctrl->dev, "No free router MACs, cannot offload\n");
		mutex_unlock(ctrl->lock);
		return -1;
	}

	/* Written whole rather than field by field, because the scan above left
	 * m holding whatever the last entry it read did, and a mask carried
	 * over from another entry narrows what this one matches. p_mask is the
	 * one that bites: on a family that programs it, such as the RTL931x, a
	 * leftover 1 turns "any port" into a particular port type. Nothing
	 * clears L3_ROUTER_MAC at setup, so the leftover can be the
	 * bootloader's.
	 */
	m = (struct otto_l3_router_mac){
		.valid = true,
		.mac = mac,
		.p_type = 0,		/* An individual port, not a trunk port */
		.p_mask = false,	/* ... and do not match on that at all */
		.p_id = 0x3f,		/* Listen on any port */
		.p_id_mask = 0,
		.vid = 0,		/* Listen on any VLAN... */
		.vid_mask = 0,		/* ... so mask needs to be 0 */
		.mac_mask = 0xffffffffffffULL,	/* Exact match of the interface MAC */
		/* Route the packet, unless a mode change keeps routing on the CPU */
		.action = ctrl->offload_suspended ? ROUTER_MAC_ACT_TRAP2CPU :
						    ROUTER_MAC_ACT_FORWARD,
	};
	ctrl->cfg->set_router_mac(ctrl, free_mac, &m);
	set_bit(free_mac, ctrl->router_mac_bm);

	mutex_unlock(ctrl->lock);

	return 0;
}

/* A device a router MAC follows, see otto_l3_router_mac_sync() */
struct otto_l3_rmac_dev {
	struct list_head list;
	int ifindex;
};

/* A port of a bridge, bond or team receives for its master, not on a MAC of
 * its own. Its master link changes before NETDEV_CHANGEUPPER, its port flags
 * only around that event.
 */
static bool otto_l3_router_mac_receiver(struct net_device *dev)
{
	struct net_device *master = netdev_master_upper_dev_get(dev);

	return dev->addr_len == ETH_ALEN &&
	       !(master && (netif_is_bridge_master(master) || netif_is_lag_master(master)));
}

static bool otto_l3_router_mac_tracked(struct otto_l3_ctrl *ctrl, int ifindex)
{
	struct otto_l3_rmac_dev *d;

	list_for_each_entry(d, &ctrl->rmac_devs, list)
		if (d->ifindex == ifindex)
			return true;

	return false;
}

/* Remembers every device that has this MAC, whether a route went out of it or
 * it only receives on the entry, so that the entry follows each of them
 */
static int otto_l3_router_mac_track(struct otto_l3_ctrl *ctrl, u64 mac)
{
	struct otto_l3_rmac_dev *d;
	struct net_device *dev;

	for_each_netdev(&init_net, dev) {
		if (!otto_l3_router_mac_receiver(dev) || ether_addr_to_u64(dev->dev_addr) != mac ||
		    otto_l3_router_mac_tracked(ctrl, dev->ifindex))
			continue;

		d = kzalloc(sizeof(*d), GFP_KERNEL);
		if (!d) {
			dev_err(ctrl->dev, "cannot remember %s for router MAC %pM\n",
				dev->name, dev->dev_addr);
			return -ENOMEM;
		}

		d->ifindex = dev->ifindex;
		list_add_tail(&d->list, &ctrl->rmac_devs);
	}

	return 0;
}

/* Called under RTNL, from the FIB work */
static int otto_l3_router_mac_get(struct otto_l3_ctrl *ctrl, struct net_device *ndev)
{
	u64 mac = ether_addr_to_u64(ndev->dev_addr);

	if (otto_l3_alloc_router_mac(ctrl, mac))
		return -ENOSPC;

	return otto_l3_router_mac_track(ctrl, mac);
}

/* A router MAC is what makes the switch route what arrives on that MAC, so it
 * follows the devices that have the MAC rather than the routes out of them.
 * Every device found with the MAC of an entry this driver wrote, the one a
 * route gave it to or any other receiving on it, is remembered: as long as it
 * exists, its current MAC keeps an entry, whatever routes or ports it has
 * left, and an entry none of them has the MAC of is written back invalid.
 * Called under RTNL, as the FIB work that gives them is.
 */
static void otto_l3_router_mac_sync(struct otto_l3_ctrl *ctrl, bool may_free)
{
	struct otto_l3_rmac_dev *d, *tmp;
	bool have[MAX_ROUTER_MACS] = {};
	u64 macs[MAX_ROUTER_MACS];
	struct otto_l3_router_mac m;
	struct net_device *dev;
	int n = 0, i, k;
	u64 mac;

	/* Remember whatever has the MAC of an entry now. One that could not be
	 * remembered may still receive on it, so nothing is freed then.
	 */
	mutex_lock(ctrl->lock);
	for_each_set_bit(i, ctrl->router_mac_bm, MAX_ROUTER_MACS) {
		ctrl->cfg->get_router_mac(ctrl, i, &m);
		if (m.valid && otto_l3_router_mac_track(ctrl, m.mac)) {
			mutex_unlock(ctrl->lock);
			return;
		}
	}
	mutex_unlock(ctrl->lock);

	list_for_each_entry_safe(d, tmp, &ctrl->rmac_devs, list) {
		dev = __dev_get_by_index(&init_net, d->ifindex);
		if (!dev) {
			list_del(&d->list);
			kfree(d);
			continue;
		}

		/* A bridge with no port left may have no MAC: it gets one back
		 * with its first port, and the entry with it
		 */
		if (!is_valid_ether_addr(dev->dev_addr) || !otto_l3_router_mac_receiver(dev))
			continue;

		mac = ether_addr_to_u64(dev->dev_addr);
		for (k = 0; k < n && macs[k] != mac; k++)
			;
		if (k < n)
			continue;

		if (n == MAX_ROUTER_MACS) {
			dev_warn_once(ctrl->dev, "more MACs in use than router MACs, table left as is\n");
			return;
		}
		macs[n++] = mac;
	}

	mutex_lock(ctrl->lock);
	for_each_set_bit(i, ctrl->router_mac_bm, MAX_ROUTER_MACS) {
		ctrl->cfg->get_router_mac(ctrl, i, &m);
		for (k = 0; m.valid && k < n && macs[k] != m.mac; k++)
			;
		if (m.valid && k < n) {
			have[k] = true;
			continue;
		}
		if (!may_free)
			continue;

		dev_dbg(ctrl->dev, "freeing router MAC %d\n", i);
		memset(&m, 0, sizeof(m));
		ctrl->cfg->set_router_mac(ctrl, i, &m);
		clear_bit(i, ctrl->router_mac_bm);
	}
	mutex_unlock(ctrl->lock);

	/* A device that changed its MAC gets an entry for the new one */
	for (k = 0; k < n; k++)
		if (!have[k])
			otto_l3_alloc_router_mac(ctrl, macs[k]);
}

/* Read back an egress interface descriptor, the layout written below. */
static void otto_l3_930x_get_egress_intf(struct otto_l3_ctrl *ctrl, int idx,
					 struct otto_l3_intf *intf)
{
	u32 data[2];

	otto_table_read(RTL9300_TBL_L3_EGR_INTF, idx & 0x7f, &data);

	intf->vid = (data[0] >> 9) & 0xfff;
	intf->smac_idx = (data[0] >> 3) & 0x3f;
	intf->ip4_mtu_id = data[0] & 0x7;

	intf->ip6_mtu_id = (data[1] >> 28) & 0x7;
	intf->ttl_scope = (data[1] >> 20) & 0xff;
	intf->hl_scope = (data[1] >> 12) & 0xff;
	intf->ip4_icmp_redirect = (data[1] >> 9) & 0x7;
	intf->ip6_icmp_redirect = (data[1] >> 6) & 0x7;
	intf->ip4_pbr_icmp_redirect = (data[1] >> 3) & 0x7;
	intf->ip6_pbr_icmp_redirect = data[1] & 0x7;
}

/* Set an egress interface (idx < 0x80). Longan's ICMP redirect action fields
 * encode 0: TRAP2CPU, 1: DROP, 2: FORWARD, 3: COPY2CPU, 4: TRAP2MASTERCPU,
 * 5: COPY2MASTERCPU. This applies to both IP families and the PBR fields.
 */
static int otto_l3_930x_set_egress_intf(struct otto_l3_ctrl *ctrl, int idx,
					struct otto_l3_intf *intf)
{
	u32 data[2];

	data[0] = (intf->vid & 0xfff) << 9;
	data[0] |= (intf->smac_idx & 0x3f) << 3;
	data[0] |= (intf->ip4_mtu_id & 0x7);

	data[1] = (intf->ip6_mtu_id & 0x7) << 28;
	data[1] |= (intf->ttl_scope & 0xff) << 20;
	data[1] |= (intf->hl_scope & 0xff) << 12;
	data[1] |= (intf->ip4_icmp_redirect & 0x7) << 9;
	data[1] |= (intf->ip6_icmp_redirect & 0x7) << 6;
	data[1] |= (intf->ip4_pbr_icmp_redirect & 0x7) << 3;
	data[1] |= (intf->ip6_pbr_icmp_redirect & 0x7);

	dev_dbg(ctrl->dev, "writing to index %d: %08x %08x\n", idx, data[0], data[1]);
	return otto_table_write(RTL9300_TBL_L3_EGR_INTF, idx & 0x7f, &data);
}

static void otto_l3_930x_dump_route_ctrl(struct otto_dsa_priv *priv)
{
	u32 ipuc = 0, ipmc = 0, ip6uc = 0, ip6mc = 0;

	regmap_read(priv->map, RTL930X_L3_IPUC_ROUTE_CTRL, &ipuc);
	regmap_read(priv->map, RTL930X_L3_IPMC_ROUTE_CTRL, &ipmc);
	regmap_read(priv->map, RTL930X_L3_IP6UC_ROUTE_CTRL, &ip6uc);
	regmap_read(priv->map, RTL930X_L3_IP6MC_ROUTE_CTRL, &ip6mc);

	pr_debug("L3_IPUC_ROUTE_CTRL %08x, IPMC_ROUTE %08x, IP6UC_ROUTE %08x, IP6MC_ROUTE %08x\n",
		 ipuc, ipmc, ip6uc, ip6mc);
}

/* A warm boot or an earlier driver can leave routes outside our software
 * lists. Clear them before rebuilding the current software routes.
 */
static int otto_l3_930x_routes_clear(struct otto_l3_ctrl *ctrl)
{
	const enum otto_table_id tables[] = {
		RTL9300_TBL_L3_HOST_ROUTE_IPUC,
		RTL9300_TBL_L3_PREFIX_ROUTE_IPUC,
	};
	u32 host_empty[5] = {};
	u32 prefix_empty[11] = {};
	int handle, rows, err;

	for (int i = 0; i < ARRAY_SIZE(tables); i++) {
		rows = otto_table_rows(tables[i]);
		if (rows < 0)
			return rows;
		handle = otto_table_acquire(tables[i]);
		if (handle < 0)
			return handle;
		for (int row = 0; row < rows; row++) {
			if (!i && (row & 7) >= 6)
				continue;
			if (!i)
				err = __otto_table_write(handle, row, &host_empty);
			else
				err = __otto_table_write(handle, row, &prefix_empty);
			if (err) {
				otto_table_release(handle);
				return err;
			}
			if (!(row % 64))
				cond_resched();
		}
		otto_table_release(handle);
	}
	return 0;
}

/* Longan nextHop_create() supports CPU-action next hops for normal routes,
 * encoding DMAC_IDX = 0x7ffe. Reserve its nonzero null-interface CPU next-hop
 * ID while routes may use it. Interface 127 is outside the interface
 * allocator (0..63); the null destination never uses its rewrite fields.
 * Check every transfer before allowing a FIB entry to reference this fallback.
 */
static int otto_l3_930x_cpu_nh_setup(struct otto_l3_ctrl *ctrl)
{
	u32 intf[2] = { ROUTE_MTU_ID, ROUTE_MTU_ID << 28 };
	u32 next = (NEXTHOP_TRAP2CPU << 7) | CPU_NH_INTF;
	u32 intf_read[2], next_read;
	int err;

	BUILD_BUG_ON(CPU_NH_ID < MAX_ROUTES || CPU_NH_ID >= MAX_ROUTES + MAX_HOST_ROUTES);
	BUILD_BUG_ON(CPU_NH_INTF < MAX_SMACS);
	err = otto_table_write(RTL9300_TBL_L3_EGR_INTF, CPU_NH_INTF, &intf);
	if (err)
		return err;
	err = otto_table_read(RTL9300_TBL_L3_EGR_INTF, CPU_NH_INTF, &intf_read);
	if (err)
		return err;
	if ((intf_read[0] & GENMASK(20, 0)) != intf[0] ||
	    (intf_read[1] & GENMASK(30, 0)) != intf[1])
		return -EIO;
	err = otto_table_write(RTL9300_TBL_L3_NEXTHOP, CPU_NH_ID, &next);
	if (err)
		return err;
	err = otto_table_read(RTL9300_TBL_L3_NEXTHOP, CPU_NH_ID, &next_read);
	if (err)
		return err;
	return (next_read & GENMASK(21, 0)) == next ? 0 : -EIO;
}

static int otto_l3_930x_flow_mtu_setup(struct otto_l3_ctrl *ctrl, bool enabled)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 mtu = enabled ? ETH_DATA_LEN : DEFAULT_MTU;
	u32 ip = 0, ip6 = 0;
	int err;

	/* The SDK writes MTUs in IP bytes, independently for both families. */
	err = regmap_write_bits(priv->map, RTL930X_L3_IP_MTU_CTRL(FLOW_MTU_ID), 0xffff, mtu);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP6_MTU_CTRL(FLOW_MTU_ID), 0xffff, mtu);
	if (err)
		return err;
	err = regmap_read(priv->map, RTL930X_L3_IP_MTU_CTRL(FLOW_MTU_ID), &ip);
	if (err)
		return err;
	err = regmap_read(priv->map, RTL930X_L3_IP6_MTU_CTRL(FLOW_MTU_ID), &ip6);
	if (err)
		return err;
	if ((ip & 0xffff) != mtu || (ip6 & 0xffff) != mtu)
		return -EIO;
	priv->intf_mtus[FLOW_MTU_ID] = enabled ? mtu : 0;
	priv->intf_mtu_count[FLOW_MTU_ID] = enabled ? 1 : 0;
	return 0;
}

/* Configure L3 routing settings of the device:
 * - MTUs
 * - Egress interface
 * - The router's MAC address on which routed packets are expected
 * - MAC addresses used as source macs of routed packets
 */
static int otto_l3_930x_setup(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int uncleared = 0;
	u32 v = 0;
	int err;

	/* Setup MTU with id 0 for default interface */
	for (int i = 0; i < MAX_INTF_MTUS; i++)
		priv->intf_mtu_count[i] = priv->intf_mtus[i] = 0;

	priv->intf_mtu_count[0] = 0; /* Needs to stay forever */
	priv->intf_mtus[0] = DEFAULT_MTU;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP_MTU_CTRL(0), 0xffff, DEFAULT_MTU);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP6_MTU_CTRL(0), 0xffff, DEFAULT_MTU);
	if (err)
		return err;
	priv->intf_mtus[1] = DEFAULT_MTU;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP_MTU_CTRL(0), 0xffff0000,
				DEFAULT_MTU << 16);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP6_MTU_CTRL(0), 0xffff0000,
				DEFAULT_MTU << 16);
	if (err)
		return err;

	err = regmap_write_bits(priv->map, RTL930X_L3_IP_MTU_CTRL(1), 0xffff, DEFAULT_MTU);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP6_MTU_CTRL(1), 0xffff, DEFAULT_MTU);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP_MTU_CTRL(1), 0xffff0000,
				DEFAULT_MTU << 16);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP6_MTU_CTRL(1), 0xffff0000,
				DEFAULT_MTU << 16);
	if (err)
		return err;

	/* Clear all source port MACs. One that cannot be cleared is only
	 * logged: a failed setup fails the switch probe.
	 */
	for (int i = 0; i < MAX_SMACS; i++)
		if (otto_l3_930x_set_smac(ctrl, i, 0))
			uncleared++;
	if (uncleared)
		dev_err(ctrl->dev, "%d source MACs not cleared\n", uncleared);

	/* Configure the default L3 hash algorithm: selection 0 = 0, selection 1 = 1 */
	err = regmap_write_bits(priv->map, RTL930X_L3_HOST_TBL_CTRL, BIT(2), 0);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_HOST_TBL_CTRL, BIT(3), BIT(3));
	if (err)
		return err;

	otto_l3_930x_dump_route_ctrl(priv);
	/* A packet whose hop count runs out is answered, not dropped: the
	 * action for it is TTL_FAIL_ACT at bit 17 and HL_FAIL_ACT at bit
	 * 21, two bits each, and the Realtek GPL SDK lists the values as
	 * drop, trap to CPU, trap to master CPU in that order
	 * (dal_longan_l3.c, _actIpucRouteCtrlTtlFail and
	 * _actIp6ucRouteCtrlHlFail).
	 */
	err = regmap_write(priv->map, RTL930X_L3_IPUC_ROUTE_CTRL, 0x00022001);
	if (err)
		return err;
	err = regmap_write(priv->map, RTL930X_L3_IP6UC_ROUTE_CTRL, 0x00214581);
	if (err)
		return err;
	err = regmap_write(priv->map, RTL930X_L3_IPMC_ROUTE_CTRL, 0x00000501);
	if (err)
		return err;
	err = regmap_write(priv->map, RTL930X_L3_IP6MC_ROUTE_CTRL, 0x00012881);
	if (err)
		return err;

	otto_l3_930x_dump_route_ctrl(priv);

	/* Trap non-ip traffic to the CPU-port (e.g. ARP so we stay reachable) */
	err = regmap_write_bits(priv->map, RTL930X_L3_IP_ROUTE_CTRL, 0x3 << 8, 0x1 << 8);
	if (err)
		return err;
	regmap_read(priv->map, RTL930X_L3_IP_ROUTE_CTRL, &v);
	pr_debug("L3_IP_ROUTE_CTRL %08x\n", v);

	/* PORT_ISO_RESTRICT_ROUTE_CTRL? */

	/* Do not use prefix route 0 because of HW limitations */
	set_bit(0, ctrl->route_use_bm);

	return 0;
}

static int otto_l3_alloc_egress_intf(struct otto_l3_ctrl *ctrl, u64 mac, int vlan,
				    u8 mtu_id)
{
	struct otto_l3_intf intf = {};
	int free_mac = -1, err;
	u64 m;

	mutex_lock(ctrl->lock);
	for (int i = 0; i < MAX_SMACS; i++) {
		/* A source MAC that cannot be read is neither free nor a match */
		if (ctrl->cfg->get_smac(ctrl, i, &m))
			continue;
		if (free_mac < 0 && !m) {
			free_mac = i;
			continue;
		}
		if (m == mac && ctrl->interfaces[i].vid == vlan &&
		    ctrl->interfaces[i].ip4_mtu_id == mtu_id) {
			dev_dbg(ctrl->dev, "reusing egress interface %d for VLAN %d\n",
				i, vlan);
			ctrl->intf_refs[i]++;
			mutex_unlock(ctrl->lock);
			return i;
		}
	}

	if (free_mac < 0) {
		dev_err(ctrl->dev, "No free egress interface, cannot offload\n");
		mutex_unlock(ctrl->lock);
		return -ENOSPC;
	}

	/* Set up default egress interface 1 */
	intf.vid = vlan;
	intf.smac_idx = free_mac;
	intf.ip4_mtu_id = intf.ip6_mtu_id = mtu_id;
	intf.ttl_scope = 1; /* TTL */
	intf.hl_scope = 1;  /* Hop Limit */
	intf.ip4_icmp_redirect = intf.ip6_icmp_redirect = 2;  /* FORWARD */
	intf.ip4_pbr_icmp_redirect = intf.ip6_pbr_icmp_redirect = 2; /* FORWARD; */
	dev_dbg(ctrl->dev, "new egress interface %d for VLAN %d\n", free_mac, vlan);
	err = ctrl->cfg->set_egress_intf(ctrl, free_mac, &intf);
	if (err) {
		mutex_unlock(ctrl->lock);
		return err;
	}
	ctrl->interfaces[free_mac] = intf;

	/* An interface whose source MAC was not written stays free */
	err = ctrl->cfg->set_smac(ctrl, free_mac, mac);
	if (err) {
		dev_err(ctrl->dev, "source MAC of egress interface %d not written: %d\n",
			free_mac, err);
		mutex_unlock(ctrl->lock);
		return err;
	}
	ctrl->intf_refs[free_mac]++;

	mutex_unlock(ctrl->lock);

	return free_mac;
}

/* Row zero is unusable on RTL930x. On RTL83xx its two PIE rules
 * precede every prefix, even when the table is full.
 */
#define FIRST_PREFIX_ROW	1

/* One access at an entry's first row reads or writes the whole entry, so a
 * move copies that row alone
 */
#define V6_MOVE_ROWS		1

static int otto_l3_v6_row(struct otto_l3_ctrl *ctrl, int slot)
{
	return ctrl->cfg->v6_slot_to_row(ctrl, slot);
}

static int otto_l3_v6_slot(struct otto_l3_ctrl *ctrl, int row)
{
	return ctrl->cfg->v6_row_to_slot(ctrl, row);
}

/* The programmed prefix routes of one address family sit in one dense block,
 * longest prefix first, because the hardware answers a lookup with the lowest
 * matching row rather than the most specific one. A lookup carries the entry
 * type, so a block is only ever matched against its own family.
 */
static int otto_l3_prefix_rows(struct otto_l3_ctrl *ctrl, u8 type, int min_pref_len)
{
	struct otto_l3_route *q;
	int n = 0;

	list_for_each_entry(q, &ctrl->routes_list, list) {
		if (!q->is_host_route && q->row >= 0 &&
		    q->attr.type == type && q->prefix_len >= min_pref_len)
			n++;
	}

	return n;
}

/* A row move that fails partway leaves the block half shifted: some rows have
 * moved, and the list still names the rows they were at. Every placement and
 * every compaction after that is computed from those names, so the next route
 * placed lands on a row that still holds a live one, and the copy an
 * interrupted move left behind goes on forwarding after the route that made it
 * is gone. The mover reports no progress to renumber from, and the engine that
 * failed is the only way to undo it, so the table is declared unusable and left
 * as it is: what is in it keeps working and can still be removed, and nothing
 * new is placed until the driver is loaded again.
 */
static void otto_l3_rows_stale(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
			       int row)
{
	if (ctrl->prefix_rows_stale)
		return;

	otto_l3_mark_stale(ctrl);
	dev_err(ctrl->dev,
		"prefix route %d: row %d not moved, no prefix route will be placed again\n",
		r->id, row);
}

/* Open the row this route belongs at, pushing everything below it down. */
static int otto_l3_route_place(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	int below, rows, row, last, v6_rows, err;
	struct otto_l3_route *q;

	if (!ctrl->cfg->route_rows_move)
		return r->id;

	if (ctrl->prefix_rows_stale)
		return -1;

	/* The local table is looked up before main, so its entries go ahead of
	 * main's of the same length: the hardware answers with the first row
	 * that matches.
	 */
	below = otto_l3_prefix_rows(ctrl, r->attr.type,
				    r->prefix_len + (r->tb_id == RT_TABLE_LOCAL));
	rows = otto_l3_prefix_rows(ctrl, r->attr.type, 0);

	if (r->attr.type == ROUTE_TYPE_IP6UC) {
		int v4_rows = otto_l3_prefix_rows(ctrl, ROUTE_TYPE_IP4UC, 0);

		if (otto_l3_v6_row(ctrl, rows) < FIRST_PREFIX_ROW + v4_rows) {
			if (ctrl->cfg->fib_guard)
				ctrl->prefix_full |= FIB_GUARD_V6;
			dev_err_ratelimited(ctrl->dev, "prefix table full: %d IPv4, %d IPv6\n",
					    v4_rows, rows);
			return -1;
		}

		/* Deepest first, so a route is only written over a slot the
		 * route that held it has already left. Once one slot has
		 * moved, a failure leaves the block half shifted whatever the
		 * failing move wrote itself.
		 */
		for (int s = rows - 1; s >= rows - below; s--) {
			err = ctrl->cfg->route_rows_move(ctrl, otto_l3_v6_row(ctrl, s + 1),
							 otto_l3_v6_row(ctrl, s), V6_MOVE_ROWS);
			if (err) {
				if (err == -EIO || s < rows - 1)
					otto_l3_rows_stale(ctrl, r, otto_l3_v6_row(ctrl, s));
				return -1;
			}
		}

		row = otto_l3_v6_row(ctrl, rows - below);

		list_for_each_entry(q, &ctrl->routes_list, list)
			if (!q->is_host_route && q->attr.type == r->attr.type &&
			    q->row >= FIRST_PREFIX_ROW && q->row <= row)
				q->row = otto_l3_v6_row(ctrl, otto_l3_v6_slot(ctrl, q->row) + 1);

		return row;
	}

	v6_rows = otto_l3_prefix_rows(ctrl, ROUTE_TYPE_IP6UC, 0);
	row = FIRST_PREFIX_ROW + below;
	last = FIRST_PREFIX_ROW + rows;

	if (last >= ctrl->cfg->prefix_rows ||
	    (v6_rows && otto_l3_v6_row(ctrl, v6_rows - 1) <= last)) {
		if (ctrl->cfg->fib_guard)
			ctrl->prefix_full |= FIB_GUARD_V4;
		dev_err_ratelimited(ctrl->dev, "prefix table full: %d IPv4, %d IPv6\n",
				    rows, v6_rows);
		return -1;
	}

	if (row < last) {
		/* A move that fails partway leaves the block half shifted, and
		 * the rows the list names would no longer be the rows that hold
		 * them. One that wrote nothing leaves the table as it was.
		 */
		err = ctrl->cfg->route_rows_move(ctrl, row + 1, row, last - row);
		if (err) {
			if (err == -EIO)
				otto_l3_rows_stale(ctrl, r, row);
			return -1;
		}

		list_for_each_entry(q, &ctrl->routes_list, list)
			if (!q->is_host_route && q->attr.type == r->attr.type &&
			    q->row >= row)
				q->row++;
	}

	return row;
}

/* Close the row this route leaves behind, pulling everything below it up. */
static void otto_l3_route_compact(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route *q;
	int rows, last;

	if (!ctrl->cfg->route_rows_move || r->row < FIRST_PREFIX_ROW ||
	    ctrl->prefix_rows_stale)
		return;

	rows = otto_l3_prefix_rows(ctrl, r->attr.type, 0);

	/* The leaving row is already invalid, so even a move that wrote nothing
	 * leaves a hole in the block that the row count cannot see.
	 */
	if (r->attr.type == ROUTE_TYPE_IP6UC) {
		int slot = otto_l3_v6_slot(ctrl, r->row);

		last = otto_l3_v6_row(ctrl, rows - 1);
		if (slot >= rows - 1)
			return;

		for (int s = slot + 1; s < rows; s++)
			if (ctrl->cfg->route_rows_move(ctrl, otto_l3_v6_row(ctrl, s - 1),
						       otto_l3_v6_row(ctrl, s), V6_MOVE_ROWS)) {
				otto_l3_rows_stale(ctrl, r, otto_l3_v6_row(ctrl, s));
				return;
			}

		list_for_each_entry(q, &ctrl->routes_list, list)
			if (!q->is_host_route && q->attr.type == r->attr.type &&
			    q->row >= FIRST_PREFIX_ROW && q->row < r->row)
				q->row = otto_l3_v6_row(ctrl, otto_l3_v6_slot(ctrl, q->row) - 1);
	} else {
		last = FIRST_PREFIX_ROW + rows - 1;
		if (r->row >= last)
			return;

		if (ctrl->cfg->route_rows_move(ctrl, r->row, r->row + 1, last - r->row)) {
			otto_l3_rows_stale(ctrl, r, r->row);
			return;
		}

		list_for_each_entry(q, &ctrl->routes_list, list)
			if (!q->is_host_route && q->attr.type == r->attr.type &&
			    q->row > r->row)
				q->row--;
	}

	/* The tail now holds a copy of the row the block has pulled up. */
	r->attr.valid = false;
	if (ctrl->cfg->route_write(ctrl, last, r))
		otto_l3_rows_stale(ctrl, r, last);
}

/* %pI4 and %pI6c take arguments of different types, so a message that can
 * name either builds its destination first.
 */
static const char *otto_l3_route_dst(struct otto_l3_route *r, char *buf, size_t len)
{
	if (r->attr.type == ROUTE_TYPE_IP6UC)
		snprintf(buf, len, "%pI6c/%d", &r->dst_ip6, r->prefix_len);
	else
		snprintf(buf, len, "%pI4/%d", &r->dst_ip, r->prefix_len);

	return buf;
}

static void otto_l3_fib4_flags_set(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
				   bool offload, bool trap, bool failed)
{
	struct fib_rt_info fri = {
		.fi = r->fi,
		.tb_id = r->tb_id,
		.dst = cpu_to_be32(r->dst_ip),
		.dst_len = r->prefix_len,
		.dscp = r->dscp,
		.type = r->fib_type,
		.offload = offload,
		.trap = trap,
		.offload_failed = failed,
	};

	if (offload && ((ctrl->guard_want | ctrl->guard_dirty) & FIB_GUARD_V4)) {
		fri.offload = false;
		fri.offload_failed = !!(ctrl->guard_dirty & FIB_GUARD_V4);
		fri.trap = !fri.offload_failed;
	}
	if (!otto_l3_route_offloaded(ctrl) && fri.offload) {
		fri.offload = false;
		fri.trap = true;
	}
	if (r->fi)
		fib_alias_hw_flags_set(&init_net, &fri);
}

static void otto_l3_fib4_info_failed(struct otto_l3_ctrl *ctrl,
				     struct fib_entry_notifier_info *info)
{
	struct fib_rt_info fri = {
		.fi = info->fi,
		.tb_id = info->tb_id,
		.dst = cpu_to_be32(info->dst),
		.dst_len = info->dst_len,
		.dscp = info->dscp,
		.type = info->type,
		.offload_failed = true,
	};

	otto_l3_fib_failed(ctrl, ROUTE_TYPE_IP4UC);
	fib_alias_hw_flags_set(&init_net, &fri);
}

static void otto_l3_fib4_trap_report(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	bool in_hw = r->is_host_route ? ctrl->cfg->find_slot(ctrl, r, true) >= 0 :
					r->row >= FIRST_PREFIX_ROW;

	otto_l3_fib4_flags_set(ctrl, r, false, in_hw, !in_hw);
}

/* The host table holds one entry per address, and the local table is looked up
 * before main: while an address is the switch's own, the entry is the local
 * route's, and a host route from main for that address keeps out of it.
 */
static bool otto_l3_host_shadowed(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route *q;

	if (!r->is_host_route || r->tb_id == RT_TABLE_LOCAL)
		return false;

	list_for_each_entry(q, &ctrl->routes_list, list)
		if (q != r && q->is_host_route && q->tb_id == RT_TABLE_LOCAL &&
		    q->attr.type == r->attr.type && q->dst_ip == r->dst_ip)
			return true;

	return false;
}

/* The address is the switch's no longer: a host route from main for it gets
 * the entry back, as it last wrote it
 */
static void otto_l3_host_unshadow(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route *q;
	int slot;

	list_for_each_entry(q, &ctrl->routes_list, list) {
		if (q == r || !q->is_host_route || q->tb_id == RT_TABLE_LOCAL ||
		    q->attr.type != r->attr.type || q->dst_ip != r->dst_ip ||
		    !q->attr.valid)
			continue;

		slot = ctrl->cfg->find_slot(ctrl, q, false);
		if (slot >= 0 && !ctrl->cfg->host_route_write(ctrl, slot, q)) {
			q->hw_forward = otto_l3_route_offloaded(ctrl) &&
					q->attr.action == ROUTE_ACT_FORWARD;
			otto_l3_fib4_flags_set(ctrl, q, q->attr.action == ROUTE_ACT_FORWARD,
					       q->attr.action != ROUTE_ACT_FORWARD, false);
		}
		return;
	}
}

static bool otto_l3_fwd_off(struct otto_l3_ctrl *ctrl, u8 type)
{
	return type == ROUTE_TYPE_IP6UC ? ctrl->v6_fwd_off : ctrl->v4_fwd_off;
}

/* The kernel looks the local table up whole before main, so a local prefix
 * shorter than a host address (AnyIP: ip route add local ... table local)
 * takes the destinations of a longer main route inside it, which the switch,
 * longest prefix first, would forward.
 */
static bool otto_l3_local_covers(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route *q;

	if (r->tb_id == RT_TABLE_LOCAL)
		return false;

	list_for_each_entry(q, &ctrl->routes_list, list) {
		if (q->attr.type != r->attr.type || q->tb_id != RT_TABLE_LOCAL ||
		    q->is_host_route || q->prefix_len >= r->prefix_len)
			continue;
		if (r->attr.type == ROUTE_TYPE_IP4UC &&
		    !((q->dst_ip ^ r->dst_ip) & inet_make_mask(q->prefix_len)))
			return true;
		if (r->attr.type == ROUTE_TYPE_IP6UC &&
		    ipv6_prefix_equal(&q->dst_ip6, &r->dst_ip6, q->prefix_len))
			return true;
	}

	return false;
}

/* The hardware search keys on the masked destination, so a shorter prefix that
 * covers the same address answers as well. The SDK reads the entry back and
 * compares it with the route it asked for before touching it.
 */
static int otto_l3_route_matches(struct otto_l3_ctrl *ctrl, int row, struct otto_l3_route *r)
{
	if (row < FIRST_PREFIX_ROW)
		return 0;

	return ctrl->cfg->route_matches(ctrl, row, r);
}

/* Once the rows are not where the list says, the row a prefix route was given
 * may hold another route by now. A route whose row no longer reads back as it,
 * or cannot be read, is left as it is, so that nothing is written over the
 * other one; a route whose row still does is updated as before, and its
 * removal still finds it.
 */
static bool otto_l3_row_frozen(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	return ctrl->prefix_rows_stale && !r->is_host_route && r->row >= FIRST_PREFIX_ROW &&
	       otto_l3_route_matches(ctrl, r->row, r) != 1;
}

/* Writes a route to its host slot or prefix row, taking a free slot or placing
 * a row when it has none yet. A host route that a local route shadows keeps out
 * of the entry, and nothing is written for it.
 */
static int otto_l3_route_install(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	int slot, err;

	if (otto_l3_host_shadowed(ctrl, r)) {
		dev_dbg(ctrl->dev, "%pI4 is an address of the switch, its entry stays\n",
			&r->dst_ip);
		return 0;
	}

	if (r->is_host_route) {
		slot = ctrl->cfg->find_slot(ctrl, r, true);
		if (slot == -ENOENT)
			slot = ctrl->cfg->find_slot(ctrl, r, false);
		if (slot == -ENOSPC)
			dev_err(ctrl->dev, "no slot for host route %pI4\n", &r->dst_ip);
		if (slot < 0)
			return slot;

		dev_dbg(ctrl->dev, "Got slot for route: %d\n", slot);
		return ctrl->cfg->host_route_write(ctrl, slot, r);
	}

	if (r->row < 0) {
		r->row = otto_l3_route_place(ctrl, r);
		r->row_reserved = r->row >= FIRST_PREFIX_ROW;
	}
	if (r->row < 0) {
		otto_l3_fib_failed(ctrl, r->attr.type);
		dev_err_ratelimited(ctrl->dev, "no row for prefix route %s\n",
				    otto_l3_route_dst(r, dst, sizeof(dst)));
		return -ENOSPC;
	}

	err = ctrl->cfg->route_write(ctrl, r->row, r);
	if (!err)
		r->row_reserved = false;
	return err;
}

/* Writes what a route now says where it already is */
static int otto_l3_route_rewrite(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	int slot;

	if (otto_l3_host_shadowed(ctrl, r))
		return 0;

	if (r->is_host_route) {
		slot = ctrl->cfg->find_slot(ctrl, r, true);
		if (slot >= 0)
			return ctrl->cfg->host_route_write(ctrl, slot, r);
		if (slot != -ENOENT)
			return slot;
	} else if (r->row >= FIRST_PREFIX_ROW) {
		return ctrl->cfg->route_write(ctrl, r->row, r);
	}

	return 0;
}

/* Has a route trap to the CPU, where it is in hardware already, and for its
 * next write otherwise. A route whose entry is not written goes back to what
 * was last written of it, but for hw_forward: isolation_work, where a family
 * has it, or the next update of its neighbour tries again.
 */
static int otto_l3_route_trap(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	struct otto_l3_route_attr attr = r->attr;
	int err;

	r->attr.action = ROUTE_ACT_TRAP2CPU;
	r->attr.ttl_dec = false;
	r->attr.ttl_check = false;
	r->hw_forward = false;

	err = otto_l3_route_rewrite(ctrl, r);
	if (err) {
		r->attr = attr;
		dev_err(ctrl->dev, "route %s not trapped: %d\n",
			otto_l3_route_dst(r, dst, sizeof(dst)), err);
		if (!ctrl->prefix_rows_stale)
			queue_delayed_work(ctrl->priv->wq, &ctrl->isolation_work, 5 * HZ);
	}

	return err;
}

static bool otto_l3_dmac_equal(const struct otto_l3_dmac *a, const struct otto_l3_dmac *b)
{
	return a->mac == b->mac && a->smac_id == b->smac_id;
}

/* Routes through one gateway share its L2 entry, and that names a single
 * DMAC entry, whichever route claimed it first. So the entry is held per MAC,
 * and on RTL839x per switch MAC entry too, by every route through it, the way
 * the SDK holds it (_dal_longan_l3_dmacEntry_alloc()), not per route: a route
 * that goes leaves it to the others. A route holds one at most, and there are
 * no more routes than entries. Entry 0 stays unused, as it did while route 0,
 * which is never allocated, named it.
 */
static int otto_l3_dmac_get(struct otto_l3_ctrl *ctrl, const struct otto_l3_dmac *dmac)
{
	int i, unused = -1, err;

	mutex_lock(ctrl->lock);

	for (i = 1; i < ctrl->cfg->n_dmacs; i++) {
		if (ctrl->dmac_refs[i] && otto_l3_dmac_equal(&ctrl->dmacs[i], dmac))
			break;
		if (unused < 0 && !ctrl->dmac_refs[i])
			unused = i;
	}

	if (i == ctrl->cfg->n_dmacs) {
		i = unused;
		if (i < 0) {
			i = -ENOSPC;
			goto out;
		}

		/* An entry whose write failed stays free */
		err = ctrl->cfg->set_dmac(ctrl, i, dmac);
		if (err) {
			i = err;
			goto out;
		}
		ctrl->dmacs[i] = *dmac;
	}

	ctrl->dmac_refs[i]++;
out:
	mutex_unlock(ctrl->lock);

	return i;
}

static void otto_l3_dmac_put(struct otto_l3_ctrl *ctrl, int idx)
{
	if (!ctrl->cfg->set_dmac || idx < 0)
		return;

	mutex_lock(ctrl->lock);
	ctrl->dmac_refs[idx]--;
	mutex_unlock(ctrl->lock);
}

/* A route whose device has a MAC no switch MAC entry holds stays in software.
 * With entries to spare that means they ran out; on RTL838x, which routes
 * with its one switch MAC only, it is how routing out of such a device works.
 */
static __printf(3, 4) void otto_l3_switch_mac_missing(struct otto_l3_ctrl *ctrl, const u8 *mac,
						      const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	va_start(args, fmt);
	vaf.fmt = fmt;
	vaf.va = &args;
	if (ctrl->cfg->n_switch_macs > 1)
		dev_err(ctrl->dev, "no switch MAC entry free for %pM, %pV", mac, &vaf);
	else
		dev_dbg(ctrl->dev, "%pM is not the switch MAC, %pV", mac, &vaf);
	va_end(args);
}

/* On RTL839x the source MACs a routed frame leaves with are also the MACs
 * whose frames are routed. Entry 0 is the switch's own; each other MAC a route
 * goes out of a device with, its on-link prefix and its addresses included,
 * takes an entry while a route holds it, so a device with a MAC of its own
 * routes what arrives on it while it has an address. Devices with one MAC
 * share its entry. An entry no route holds any more goes back to the unused
 * value, after the ROUTING rows that named it, which the routes held too.
 */
static int otto_l3_switch_mac_get(struct otto_l3_ctrl *ctrl, u64 mac)
{
	int i, unused = -1, err;

	if (mac == ctrl->switch_macs[0])
		return 0;

	mutex_lock(ctrl->lock);

	for (i = 1; i < ctrl->cfg->n_switch_macs; i++) {
		if (ctrl->switch_mac_refs[i] && ctrl->switch_macs[i] == mac)
			break;
		if (unused < 0 && !ctrl->switch_mac_refs[i])
			unused = i;
	}

	if (i == ctrl->cfg->n_switch_macs) {
		i = unused;
		if (i < 0) {
			mutex_unlock(ctrl->lock);
			return -ENOSPC;
		}

		/* An entry whose write failed stays free */
		err = ctrl->cfg->set_smac(ctrl, i, mac);
		if (err) {
			mutex_unlock(ctrl->lock);
			return err;
		}
		ctrl->switch_macs[i] = mac;
	}

	ctrl->switch_mac_refs[i]++;
	mutex_unlock(ctrl->lock);

	return i;
}

static void otto_l3_switch_mac_put(struct otto_l3_ctrl *ctrl, int idx)
{
	if (idx <= 0)
		return;

	mutex_lock(ctrl->lock);
	if (!--ctrl->switch_mac_refs[idx] &&
	    ctrl->cfg->set_smac(ctrl, idx, SWITCH_MAC_FREE))
		dev_err(ctrl->dev, "switch MAC entry %d not freed\n", idx);
	mutex_unlock(ctrl->lock);
}

/* A route the switch cannot route keeps to the CPU, its next hop as it was */
static int otto_l3_route_trap_sw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	if (r->attr.action == ROUTE_ACT_TRAP2CPU || otto_l3_row_frozen(ctrl, r))
		return 0;

	return otto_l3_route_trap(ctrl, r);
}

/* A gateway's L2 entry names one ROUTING row, which on RTL839x also names the
 * switch MAC entry. Two devices with different MACs on one VLAN reach a
 * gateway through the same L2 entry, but each with a row of its own: the
 * routes forwarding through the entry keep it.
 */
static bool otto_l3_l2_entry_taken(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
				   const struct otto_l3_dmac *key)
{
	struct otto_l3_route *q;

	list_for_each_entry(q, &ctrl->routes_list, list)
		if (q != r && q->attr.action == ROUTE_ACT_FORWARD && q->nh.mac == key->mac &&
		    q->nh.rvid == r->nh.rvid && q->nh.dmac_id >= 0 &&
		    !otto_l3_dmac_equal(&ctrl->dmacs[q->nh.dmac_id], key))
			return true;

	return false;
}

static void otto_l3_route_update_hw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
				    u64 mac)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	bool trapped = r->attr.action == ROUTE_ACT_TRAP2CPU;
	struct otto_l3_route_attr attr;
	int old_dmac = r->nh.dmac_id;
	struct otto_l3_dmac key = { .mac = mac };
	bool first = !r->nh.mac;
	bool no_port, no_l2, trap, shadowed;
	int old_sa = -1, sa;
	bool new_sa = false;
	int dmac = r->id;

	/* Stop waiting for the old address, also when the new one does not get in */
	if (mac != r->nh.mac)
		r->l2_wait = false;

	/* Its VID is gone: it keeps to the CPU until the bridge has one again */
	if (otto_l3_row_frozen(ctrl, r) || r->vid_lost)
		return;

	dev_dbg(ctrl->dev, "setting up fwding: gw %pI6c, mac %016llx\n",
		&r->gw_ip, mac);

	dev_dbg(ctrl->dev, "route %d to %s\n",
		r->id, otto_l3_route_dst(r, dst, sizeof(dst)));

	/* A route that forwards and gets a new gateway MAC traps while its
	 * next hop moves over, or it would forward through the L2 entry
	 * otto_fdb_nexthop_add() releases. One that cannot keeps its next hop.
	 */
	if (!first && mac != r->nh.mac && r->attr.action == ROUTE_ACT_FORWARD &&
	    otto_l3_route_trap(ctrl, r))
		return;

	/* An RTL839x route routes with the switch MAC entry of its device's
	 * MAC. One without, or whose device took another MAC, takes one here,
	 * and gives the old one up only with the ROUTING row that names it.
	 * With none free it keeps to the CPU, its next hop untouched.
	 */
	if (ctrl->cfg->smac_per_route &&
	    (r->switch_mac_id < 0 || ctrl->switch_macs[r->switch_mac_id] != r->switch_mac)) {
		sa = otto_l3_switch_mac_get(ctrl, r->switch_mac);
		if (sa < 0) {
			if (!otto_l3_route_trap_sw(ctrl, r))
				otto_l3_fib4_trap_report(ctrl, r);
			return;
		}
		old_sa = r->switch_mac_id;
		r->switch_mac_id = sa;
		new_sa = true;
	}

	/* An RTL839x ROUTING row also names the switch MAC entry */
	if (r->switch_mac_id > 0)
		key.smac_id = r->switch_mac_id;

	if (ctrl->cfg->set_dmac) {
		dmac = otto_l3_dmac_get(ctrl, &key);
		if (dmac < 0) {
			dev_err(ctrl->dev, "no DMAC entry for %016llx: %d\n", mac, dmac);
			goto undo_sa;
		}
	}

	if (ctrl->cfg->smac_per_route && otto_l3_l2_entry_taken(ctrl, r, &key)) {
		if (!r->l2_taken) {
			if (r->attr.type == ROUTE_TYPE_IP4UC)
				dev_info(ctrl->dev, "gateway %pI4 also reached from another MAC on VLAN %d, routing %s in software\n",
					 &r->gw_ip.s6_addr32[3], r->nh.rvid,
					 otto_l3_route_dst(r, dst, sizeof(dst)));
			else
				dev_info(ctrl->dev, "gateway %pI6c also reached from another MAC on VLAN %d, routing %s in software\n",
					 &r->gw_ip, r->nh.rvid,
					 otto_l3_route_dst(r, dst, sizeof(dst)));
		}
		r->l2_taken = true;
		otto_l3_dmac_put(ctrl, dmac);
		if (!otto_l3_route_trap_sw(ctrl, r))
			otto_l3_fib4_trap_report(ctrl, r);
		goto undo_sa;
	}

	r->l2_taken = false;
	r->hw_forward = false;
	r->nh.mac = r->nh.gw = mac;
	r->nh.port = priv->r->port_ignore;
	r->nh.id = r->id;
	r->nh.dmac_id = dmac;

	/* Update ROUTING table: map gateway-mac and switch-mac id to route id */
	no_l2 = otto_fdb_nexthop_add(priv, &r->nh, r->gw_port);

	/* The route names its gateway's entry now, through its L2 entry, and
	 * the old row gave up the switch MAC entry it named
	 */
	otto_l3_dmac_put(ctrl, old_dmac);
	otto_l3_switch_mac_put(ctrl, old_sa);

	/* A next hop with no port delivers the frame twice, so where the
	 * route entry can trap, let the CPU route it alone until an update
	 * brings one, the way otto_l3_fib_add_v4() treats a host route
	 * with no gateway. A family that routes through a PIE rule keeps
	 * the rule it had.
	 */
	no_port = ctrl->cfg->use_l3_tables &&
		  r->nh.port == priv->r->port_ignore;
	if ((no_port || no_l2) && (first || !trapped)) {
		if (r->attr.type == ROUTE_TYPE_IP4UC)
			dev_dbg(ctrl->dev, "no port for %pI4, routing %s in software\n",
				&r->gw_ip.s6_addr32[3], otto_l3_route_dst(r, dst, sizeof(dst)));
		else
			dev_dbg(ctrl->dev, "no port for %pI6c, routing %s in software\n",
				&r->gw_ip, otto_l3_route_dst(r, dst, sizeof(dst)));
	}

	trap = no_port || no_l2 || otto_l3_fwd_off(ctrl, r->attr.type) ||
	       otto_l3_local_covers(ctrl, r);

	/* Nothing tells the driver when the switch learns the gateway, as after
	 * its route moved to another VID: look for its entry again
	 */
	if (no_l2 && !r->l2_wait &&
	    (!delayed_work_pending(&ctrl->l2_wait_work) ||
	     time_after(ctrl->l2_wait_due, jiffies + HZ))) {
		/* Bring the next look forward, never put it off */
		ctrl->l2_wait_delay = HZ;
		ctrl->l2_wait_due = jiffies + HZ;
		mod_delayed_work(priv->wq, &ctrl->l2_wait_work, HZ);
	}
	r->l2_wait = no_l2;

	attr = r->attr;
	r->attr.valid = true;
	r->attr.action = trap ? ROUTE_ACT_TRAP2CPU : ROUTE_ACT_FORWARD;
	r->attr.hit = false; /* Reset route-used indicator */

	/* Forwarding a packet is what makes this a hop, and a hop
	 * spends one of the packet's. The two bits are what the SDK
	 * asks for on an entry it creates with no flags of its own.
	 * A route that traps does not forward, so it keeps them clear.
	 */
	r->attr.ttl_dec = !trap;
	r->attr.ttl_check = !trap;

	/* The next hop is in place before the entry that points at it */
	if (ctrl->cfg->set_nexthop)
		ctrl->cfg->set_nexthop(ctrl, r->nh.id, r->nh.l2_id, r->nh.if_id);

	/* A PIE rule counts the packets of its route while a counter is free,
	 * from zero: the counter may still hold the count of its last user.
	 */
	if (!ctrl->cfg->use_l3_tables && r->pr.packet_cntr < 0) {
		r->pr.packet_cntr = otto_stats_packet_cntr_alloc(priv);
		if (r->pr.packet_cntr >= 0) {
			dev_dbg(ctrl->dev, "Using packet counter %d\n", r->pr.packet_cntr);
			scoped_guard(mutex, &priv->reg_mutex)
				priv->stats->packet_cntr_clear(priv, r->pr.packet_cntr);
		}
	}

	if (otto_l3_route_install(ctrl, r)) {
		/* Back to what was last written of the route */
		r->attr = attr;
		otto_l3_fib4_flags_set(ctrl, r, false, false, true);
		return;
	}

	shadowed = otto_l3_host_shadowed(ctrl, r);
	otto_l3_fib4_flags_set(ctrl, r, !trap && !shadowed, trap || shadowed, false);
	r->hw_forward = otto_l3_route_offloaded(ctrl) && !trap && !shadowed;
	return;

undo_sa:
	if (new_sa) {
		otto_l3_switch_mac_put(ctrl, r->switch_mac_id);
		r->switch_mac_id = old_sa;
	}
}

/* The hardware would go on forwarding to the address the gateway last
 * answered from. The CPU resolves it again or reports it unreachable, and the
 * next update with a valid neighbour gives the route back.
 */
static void otto_l3_route_trap_hw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	int slot = r->row;

	/* The gateway is gone: learning its old address must not bring the route back */
	r->l2_wait = false;

	if (r->attr.action == ROUTE_ACT_TRAP2CPU || otto_l3_row_frozen(ctrl, r))
		return;

	if (r->is_host_route)
		slot = ctrl->cfg->find_slot(ctrl, r, true);

	if (otto_l3_route_trap(ctrl, r))
		return;

	otto_l3_fib4_flags_set(ctrl, r, false, slot >= 0, slot < 0);

	/* Not in the hardware, so nothing forwards to the old address */
	if (slot < 0)
		return;

	if (r->attr.type == ROUTE_TYPE_IP4UC)
		dev_dbg(ctrl->dev, "no valid neighbour for %pI4, routing %s in software\n",
			&r->gw_ip.s6_addr32[3], otto_l3_route_dst(r, dst, sizeof(dst)));
	else
		dev_dbg(ctrl->dev, "no valid neighbour for %pI6c, routing %s in software\n",
			&r->gw_ip, otto_l3_route_dst(r, dst, sizeof(dst)));
}

static void otto_l3_fib6_flags_report(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	bool trap;

	if (!IS_REACHABLE(CONFIG_IPV6) || !r->f6i)
		return;

	/* A route takes its row when it is added, so one still without a
	 * row is one that could not be placed.
	 */
	trap = !otto_l3_route_offloaded(ctrl) || r->attr.action == ROUTE_ACT_TRAP2CPU ||
	       (ctrl->guard_want & FIB_GUARD_V6);
	if (r->row >= FIRST_PREFIX_ROW && !(ctrl->guard_dirty & FIB_GUARD_V6))
		fib6_info_hw_flags_set(&init_net, r->f6i, !trap, trap, false);
	else
		fib6_info_hw_flags_set(&init_net, r->f6i, false, false, true);
}

/* FIB acknowledgements may precede the ordered worker by an entire batch.
 * Trap the affected family before returning from the notifier. Updating a
 * PIE table would sleep here, so probe installs the two rules in advance.
 */
static void otto_l3_lookup_sync(struct otto_l3_ctrl *ctrl)
{
	u8 want = ctrl->lookup_blocked | ctrl->lookup_lost;
	int err;

	lockdep_assert_held(&ctrl->lookup_lock);
	if (ctrl->fib_pending[0])
		want |= FIB_GUARD_V4;
	if (ctrl->fib_pending[1])
		want |= FIB_GUARD_V6;
	if (want == ctrl->lookup_active && !ctrl->lookup_dirty)
		return;

	err = ctrl->cfg->fib_lookup(ctrl->priv, want);
	if (err)
		err = ctrl->cfg->fib_lookup(ctrl->priv, want);
	ctrl->lookup_dirty = !!err;
	if (!err) {
		ctrl->lookup_active = want;
		return;
	}

	dev_err_ratelimited(ctrl->dev, "FIB hold mask %u failed: %d\n", want, err);
	queue_delayed_work(ctrl->priv->wq, &ctrl->guard_work, HZ);
}

static void otto_l3_lookup_hold(struct otto_l3_ctrl *ctrl, bool ipv6)
{
	if (!ctrl->cfg->fib_lookup)
		return;

	guard(spinlock_irqsave)(&ctrl->lookup_lock);
	ctrl->fib_pending[ipv6]++;
	otto_l3_lookup_sync(ctrl);
}

static void otto_l3_lookup_lost(struct otto_l3_ctrl *ctrl, bool ipv6)
{
	if (!ctrl->cfg->fib_lookup)
		return;

	guard(spinlock_irqsave)(&ctrl->lookup_lock);
	ctrl->lookup_lost |= ipv6 ? FIB_GUARD_V6 : FIB_GUARD_V4;
	otto_l3_lookup_sync(ctrl);
}

/* A failed permanent guard must stay covered even after the last queued
 * event. Only the worker holding resource_lock can mirror guard_dirty.
 */
static void otto_l3_lookup_finish(struct otto_l3_ctrl *ctrl,
				  const struct otto_l3_fib_event_work *done)
{
	if (!ctrl->cfg->fib_lookup)
		return;

	lockdep_assert_held(&ctrl->resource_lock);
	guard(spinlock_irqsave)(&ctrl->lookup_lock);
	if (done)
		ctrl->fib_pending[done->ipv6]--;
	ctrl->lookup_blocked = ctrl->guard_dirty;
	otto_l3_lookup_sync(ctrl);
}

/* A failed write may have reached the switch. Retry even if the desired
 * state changes back before the next attempt. Do not claim a trap until
 * the read-back has confirmed it.
 */
static int otto_l3_guard_set(struct otto_l3_ctrl *ctrl, u8 want)
{
	struct otto_l3_route *r;
	u8 changed, bit;
	int err;

	if (!ctrl->cfg->fib_guard)
		return 0;

	lockdep_assert_held(&ctrl->resource_lock);
	changed = (ctrl->guard_want ^ want) | ctrl->guard_dirty;
	if (!changed)
		return 0;

	ctrl->guard_want = want;
	ctrl->guard_dirty = changed;
	for (bit = FIB_GUARD_V4; bit <= FIB_GUARD_V6; bit <<= 1) {
		if (!(changed & bit))
			continue;

		err = ctrl->cfg->fib_guard(ctrl, bit == FIB_GUARD_V6, want & bit);
		if (err)
			err = ctrl->cfg->fib_guard(ctrl, bit == FIB_GUARD_V6, want & bit);
		if (!err)
			ctrl->guard_dirty &= ~bit;
		else
			dev_err_ratelimited(ctrl->dev, "IPv%d guard %s failed: %d\n",
					    bit == FIB_GUARD_V6 ? 6 : 4,
					    want & bit ? "enable" : "disable", err);
	}

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->fi && r->hw_forward && (changed & FIB_GUARD_V4))
			otto_l3_fib4_flags_set(ctrl, r, true, false, false);
		if (r->f6i && (changed & FIB_GUARD_V6))
			otto_l3_fib6_flags_report(ctrl, r);
	}

	otto_l3_lookup_finish(ctrl, NULL);
	if (!ctrl->guard_dirty)
		return 0;

	queue_delayed_work(ctrl->priv->wq, &ctrl->guard_work, HZ);
	return -EIO;
}

static void otto_l3_guard_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(to_delayed_work(work), struct otto_l3_ctrl,
						 guard_work);

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	otto_l3_guard_set(ctrl, ctrl->guard_want);
	otto_l3_lookup_finish(ctrl, NULL);
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

/* Updates an L3 next hop entry in the ROUTING table */
static int otto_l3_nexthop_update(struct otto_l3_ctrl *ctrl, u8 type, int ifindex,
				  const struct in6_addr *gw, u64 mac, bool valid)
{
	struct otto_l3_route *r;
	bool known = false;

	/* A route with no gateway keeps the unspecified address in its place,
	 * and a neighbour can be added for that address by hand. It is the
	 * gateway of no route, and must not turn the row of one that traps
	 * into a row forwarding to its MAC.
	 */
	if (type == ROUTE_TYPE_IP4UC ? !gw->s6_addr32[3] : ipv6_addr_any(gw))
		return -ENOENT;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (!ipv6_addr_equal(&r->gw_ip, gw))
			continue;

		known = true;

		/* An IPv4 gateway written v4-mapped is a valid IPv6 one, so
		 * the address alone does not say whose route this is.
		 */
		if (r->attr.type != type || r->gw_ifindex != ifindex)
			continue;

		if (valid && r->hw_forward && r->nh.mac == mac &&
		    otto_fdb_nexthop_current(ctrl->priv, &r->nh))
			continue;

		if (valid)
			otto_l3_route_update_hw(ctrl, r, mac);
		else
			otto_l3_route_trap_hw(ctrl, r);
	}

	if (!known)
		return -ENOENT;

	/* An address of one family can be written as an address of the other,
	 * so a neighbour of the wrong family reaches this far without having
	 * placed anything, and has nothing to report.
	 */
	if (type != ROUTE_TYPE_IP6UC)
		return 0;

	/* Reporting the offload allocates and can send a netlink message. It
	 * takes no lock of its own, so unlike the FIB work this path needs no
	 * rtnl. The FIB notifier is registered on init_net, which is where
	 * every route here comes from.
	 */
	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->gw_ifindex == ifindex && ipv6_addr_equal(&r->gw_ip, gw))
			otto_l3_fib6_flags_report(ctrl, r);
	}

	return 0;
}

/* A port that left a bridge or a LAG learns no more, so the learnt entry its
 * forwarding routes go through would age out, and the bridge may move an
 * entry written for a port that is alone to one of its own ports. Placing the
 * routes again writes the entry of a port that is alone, or traps the route.
 */
static void otto_l3_port_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(work, struct otto_l3_ctrl, port_work);
	u64 ports = atomic64_xchg(&ctrl->ports_changed, 0);
	int n_ports = ctrl->priv->ds->num_ports;
	struct otto_l3_route *r;

	mutex_lock(&ctrl->resource_lock);
	list_for_each_entry(r, &ctrl->routes_list, list) {
		bool hit = (r->gw_port >= 0 && (ports & BIT_ULL(r->gw_port))) ||
			   (r->nh.port < n_ports && (ports & BIT_ULL(r->nh.port)));

		if (!hit || !r->attr.valid || r->attr.action != ROUTE_ACT_FORWARD)
			continue;

		otto_l3_route_update_hw(ctrl, r, r->nh.mac);
		if (r->attr.type == ROUTE_TYPE_IP6UC)
			otto_l3_fib6_flags_report(ctrl, r);
	}
	mutex_unlock(&ctrl->resource_lock);
}

/* Place the forwarding routes through @port again. Called with reg_mutex held,
 * which placing a route takes itself.
 */
void otto_l3_port_changed(struct otto_dsa_priv *priv, int port)
{
	/* Pairs with the release in otto_l3_probe() */
	struct otto_l3_ctrl *ctrl = smp_load_acquire(&priv->l3_ctrl);

	if (!ctrl)
		return;

	atomic64_or(BIT_ULL(port), &ctrl->ports_changed);
	queue_work(priv->wq, &ctrl->port_work);
}

static void otto_l3_route_flags_report(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	if (r->attr.type == ROUTE_TYPE_IP6UC)
		otto_l3_fib6_flags_report(ctrl, r);
	else if (r->attr.action == ROUTE_ACT_TRAP2CPU)
		otto_l3_fib4_trap_report(ctrl, r);
}

static int otto_l3_fib_add_v4(struct otto_l3_ctrl *ctrl, struct fib_entry_notifier_info *info);
static int otto_l3_fib_add_v6(struct otto_l3_ctrl *ctrl, struct fib6_entry_notifier_info *info,
			      unsigned int members);
static bool otto_l3_route_has_srcs(struct otto_l3_route *r);
static void otto_l3_synth_request(struct otto_l3_ctrl *ctrl);
static int otto_l3_port_gw_resolve(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
				   struct net_device *dev, struct neigh_table *tbl,
				   const struct in6_addr *gw);

static struct net_device *otto_l3_route_fib_dev(struct otto_l3_route *r)
{
	if (r->attr.type == ROUTE_TYPE_IP6UC)
		return r->f6i && !r->f6i->nh ? r->f6i->fib6_nh->fib_nh_dev : NULL;

	return r->fi && !r->fi->nh ? fib_info_nh(r->fi, 0)->fib_nh_dev : NULL;
}

/* A route of the FIB to hand to the add path again, as the FIB does on a replace */
struct otto_l3_offer {
	struct list_head list;
	struct fib_entry_notifier_info v4;
	struct fib6_info *f6i;		/* NULL for an IPv4 route */
};

/* That takes the route out and puts in a new one, and may move others, so it has
 * to wait until the walk over the routes is done. A row that also stands for
 * source-specific routes is left alone.
 */
static void otto_l3_route_offer_collect(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
					struct list_head *offers)
{
	struct otto_l3_offer *o;

	if (otto_l3_route_has_srcs(r))
		return;

	o = kzalloc(sizeof(*o), GFP_KERNEL | __GFP_NOWARN);
	if (!o) {
		dev_err(ctrl->dev, "no memory to offer a route again, it stays in software\n");
		return;
	}

	if (r->attr.type == ROUTE_TYPE_IP6UC) {
		o->f6i = r->f6i;
		fib6_info_hold(o->f6i);
	} else {
		o->v4.dst = r->dst_ip;
		o->v4.dst_len = r->prefix_len;
		o->v4.dscp = r->dscp;
		o->v4.type = r->fib_type;
		o->v4.tb_id = r->tb_id;
		o->v4.fi = r->fi;
		fib_info_hold(o->v4.fi);
	}

	r->waits_for_dev = false;
	list_add_tail(&o->list, offers);
}

static void otto_l3_offers_add(struct otto_l3_ctrl *ctrl, struct list_head *offers)
{
	struct otto_l3_offer *o, *tmp;

	list_for_each_entry_safe(o, tmp, offers, list) {
		if (o->f6i) {
			struct fib6_entry_notifier_info info = { .rt = o->f6i };

			if (otto_l3_fib_add_v6(ctrl, &info, 1))
				otto_l3_fib_failed(ctrl, ROUTE_TYPE_IP6UC);
			fib6_info_release(o->f6i);
		} else {
			otto_l3_fib_add_v4(ctrl, &o->v4);
			fib_info_put(o->v4.fi);
		}
		kfree(o);
	}
}

/* A bridge's frames move to another VID when it turns VLAN filtering on or
 * off, and when it gives its reserved VID back and takes one again, while a
 * next hop entry is found by MAC and VID. A route through the bridge traps
 * while its next hop moves to the new VID, and stays with the CPU where there
 * is none: a VLAN upper of a bridge without VLAN filtering, or a bridge the
 * switch does not offload. On RTL930x the egress interface holds the VID as
 * well: a route from the FIB is added again there, and one from a neighbour
 * stays with the CPU until its VID is back. A route the FIB gave while its
 * device had no switch port or VID is added again once it has both.
 */
static void otto_l3_bridge_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(work, struct otto_l3_ctrl, bridge_work);
	struct otto_l3_route *r;
	LIST_HEAD(offers);

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	list_for_each_entry(r, &ctrl->routes_list, list) {
		struct net_device *dev;
		int vid;

		if (!r->attr.valid || otto_l3_row_frozen(ctrl, r))
			continue;

		if (r->waits_for_dev) {
			dev = otto_l3_route_fib_dev(r);
			if (dev && otto_l3_port_dev_lower_find(dev, ctrl) >= 0 &&
			    otto_vlan_l3_vid(ctrl->priv, dev) >= 0)
				otto_l3_route_offer_collect(ctrl, r, &offers);
			continue;
		}

		/* A row that only traps has no next hop to move */
		if (!r->gw_ifindex || ipv6_addr_any(&r->gw_ip))
			continue;

		dev = __dev_get_by_index(&init_net, r->gw_ifindex);
		if (!dev)
			continue;

		vid = otto_vlan_l3_vid(ctrl->priv, dev);
		if (vid == r->nh.rvid && !r->vid_lost)
			continue;

		/* Nothing places it in the old VID again, also when the trap fails */
		r->vid_lost = true;
		if (r->attr.action == ROUTE_ACT_FORWARD && otto_l3_route_trap(ctrl, r))
			continue;

		if (vid >= 0 && (vid == r->nh.rvid || !ctrl->cfg->use_l3_tables)) {
			struct neigh_table *tbl = &arp_tbl;

			if (r->attr.type == ROUTE_TYPE_IP6UC)
				tbl = &nd_tbl;
			r->vid_lost = false;
			r->nh.rvid = vid;
			/* Its gateway may have changed while the route kept to the CPU */
			otto_l3_port_gw_resolve(ctrl, r, dev, tbl, &r->gw_ip);
		} else if (vid >= 0 && (r->fi || r->f6i)) {
			otto_l3_route_offer_collect(ctrl, r, &offers);
		}
		otto_l3_route_flags_report(ctrl, r);
	}
	otto_l3_offers_add(ctrl, &offers);
	otto_l3_synth_request(ctrl);
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

/* The VLAN filtering of a bridge, or the bridges of the ports, changed */
void otto_l3_bridge_changed(struct otto_dsa_priv *priv)
{
	/* Pairs with the release in otto_l3_probe() */
	struct otto_l3_ctrl *ctrl = smp_load_acquire(&priv->l3_ctrl);

	if (ctrl)
		queue_work(priv->wq, &ctrl->bridge_work);
}

/* A rule of the tag gate: IPv4 and IPv6 frames to one of the switch's MACs
 * from @ports, only tagged ones (a tag with a VID, not a priority tag) where
 * @tagged
 */
static void otto_l3_gate_rule_init(struct otto_l3_ctrl *ctrl, struct pie_rule *pr,
				   u64 ports, bool tagged)
{
	memset(pr, 0, sizeof(*pr));
	pr->valid = true;
	pr->frame_type = 2;
	pr->frame_type_m = 2;
	pr->dmac_hit_sw = true;
	pr->dmac_hit_sw_m = true;
	/* An SPM of 0 under the mask: the ingress port is none of the others */
	pr->spm_m = GENMASK_ULL(ctrl->priv->r->cpu_port, 0) & ~ports;
	if (tagged) {
		pr->itag_exist = true;
		pr->itag_exist_m = true;
		pr->itag_fmt = false;
		pr->itag_fmt_m = true;
	}
}

/* The gate's trap of the frames from @ports to the CPU */
static void otto_l3_gate_trap_init(struct otto_l3_ctrl *ctrl, struct pie_rule *pr,
				   u64 ports, bool tagged)
{
	otto_l3_gate_rule_init(ctrl, pr, ports, tagged);
	pr->fwd_sel = true;
	pr->fwd_act = PIE_ACT_REDIRECT_TO_PORT;
	pr->fwd_data = ctrl->priv->r->cpu_port;
}

/* Let @vid through from @ports, one rule for each VID and kind of frame */
static int otto_l3_gate_allow(struct otto_l3_ctrl *ctrl, int n, int max, int port, u16 vid,
			      bool tagged)
{
	for (int i = 0; i < n; i++) {
		if (ctrl->gate_want[i].vid == vid && ctrl->gate_want[i].tagged == tagged) {
			ctrl->gate_want[i].ports |= BIT_ULL(port);
			return n;
		}
	}

	if (n == max) {
		dev_warn_once(ctrl->dev,
			      "tag gate full, more VLANs on the switch's ports go through the CPU\n");
		return n;
	}

	ctrl->gate_want[n].ports = BIT_ULL(port);
	ctrl->gate_want[n].vid = vid;
	ctrl->gate_want[n].tagged = tagged;

	return n + 1;
}

/* Whether frames in @vid reach Linux on a bridge with VLAN filtering: the
 * bridge itself is a member, and they come out on its upper for @vid where
 * they leave tagged to it, or on the bridge itself, where untagged
 */
static bool otto_l3_bridge_takes_vid(const struct net_device *br, u16 vid, bool upper)
{
	struct bridge_vlan_info info;

	if (br_vlan_get_info_rcu(br, vid, &info) || !(info.flags & BRIDGE_VLAN_INFO_BRENTRY))
		return false;

	if (info.flags & BRIDGE_VLAN_INFO_UNTAGGED)
		return br->flags & IFF_UP;

	return upper;
}

/* What Linux routes from each port, in gate_want, and the ports whose other
 * frames the gate traps. A standalone port, or its LAG, routes the tagged
 * frames of its 802.1Q uppers, and its untagged ones itself. A port of a
 * bridge without VLAN filtering takes tagged frames of any VID into the
 * bridge's own: they are Linux's only through a VLAN upper of the bridge,
 * which the switch does not route. A port of a bridge with VLAN filtering
 * routes the VLANs whose frames the bridge passes to itself or to its upper
 * for them; its other VLANs are only bridged. Of those that reach the bridge
 * itself only its PVID is looked up here, the CPU routes any other one that is
 * untagged on it. Their ingress VID is the tag's, or the port's PVID for an
 * untagged frame, which the rule's ITAG field holds.
 */
static int otto_l3_gate_collect(struct otto_l3_ctrl *ctrl, int max, u64 *tag_ports,
				u64 *any_ports)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct dsa_port *dp;
	int n = 0;

	*tag_ports = 0;
	*any_ports = 0;
	rcu_read_lock();
	dsa_switch_for_each_user_port(dp, priv->ds) {
		struct net_device *dev = dp->user, *upper;
		struct list_head *iter;
		bool tagged = true;
		u16 pvid;

		if (priv->ports[dp->index].bridged) {
			dev = dsa_port_bridge_dev_get(dp);
			if (!dev)
				continue;
			if (!priv->ports[dp->index].vlan_filtering) {
				*tag_ports |= BIT_ULL(dp->index);
				continue;
			}
			*any_ports |= BIT_ULL(dp->index);
			tagged = false;
			if (!br_vlan_get_pvid_rcu(dev, &pvid) && pvid &&
			    otto_l3_bridge_takes_vid(dev, pvid, false))
				n = otto_l3_gate_allow(ctrl, n, max, dp->index, pvid, false);
		} else {
			*tag_ports |= BIT_ULL(dp->index);
			upper = netdev_master_upper_dev_get_rcu(dev);
			if (upper && netif_is_lag_master(upper))
				dev = upper;
		}

		netdev_for_each_upper_dev_rcu(dev, upper, iter) {
			u16 vid;

			if (!is_vlan_dev(upper) || !(upper->flags & IFF_UP) ||
			    vlan_dev_vlan_proto(upper) != htons(ETH_P_8021Q))
				continue;

			vid = vlan_dev_vlan_id(upper);
			if (tagged || otto_l3_bridge_takes_vid(dev, vid, true))
				n = otto_l3_gate_allow(ctrl, n, max, dp->index, vid, tagged);
		}
	}
	rcu_read_unlock();

	return n;
}

static bool otto_l3_gate_same(struct otto_l3_ctrl *ctrl, int n, u64 tag_ports, u64 any_ports)
{
	if (n != ctrl->gate_rules || tag_ports != ctrl->gate_tag_ports ||
	    any_ports != ctrl->gate_any_ports)
		return false;

	for (int i = 0; i < n; i++)
		if (ctrl->gate_want[i].ports != ctrl->gate_have[i].ports ||
		    ctrl->gate_want[i].vid != ctrl->gate_have[i].vid ||
		    ctrl->gate_want[i].tagged != ctrl->gate_have[i].tagged)
			return false;

	return true;
}

/* Ports without a VLAN filter take tagged frames of any VID, and a port of a
 * bridge with VLAN filtering takes the frames of VLANs that are only bridged,
 * while Linux routes only frames that reach a device of its own. The route
 * rows do not match the VID, and would route those frames to the switch MAC
 * all the same. The tag gate, a lookup block before the route rows, lets the
 * VLANs Linux routes through with rules without action, so that the route
 * rows decide, and after them traps the other frames from those ports to the
 * CPU, which routes or drops them as Linux does.
 */
static int otto_l3_83xx_gate_sync(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int size = min(priv->pie->gate_rules, OTTO_L3_GATE_RULES);
	u64 tag_ports, any_ports;
	int n, i, end, err = 0;
	bool trapped = false;
	struct pie_rule pr;
	int traps;

	if (!size)
		return 0;

	n = otto_l3_gate_collect(ctrl, size - 2, &tag_ports, &any_ports);
	if (otto_l3_gate_same(ctrl, n, tag_ports, any_ports))
		return 0;
	traps = !!tag_ports + !!any_ports;

	/* No step lets more through than the gate before or after: a trap of
	 * all frames from those ports in the first entry, which is hit first,
	 * holds while the traps go to their new place and the rules after the
	 * first are written, and the first rule replaces it last
	 */
	if (traps) {
		otto_l3_gate_trap_init(ctrl, &pr, tag_ports | any_ports, false);
		err = otto_pie_83xx_gate_rule_write(priv, 0, &pr);
	}
	if (!err && any_ports) {
		otto_l3_gate_trap_init(ctrl, &pr, any_ports, false);
		err = otto_pie_83xx_gate_rule_write(priv, n + !!tag_ports, &pr);
	}
	if (!err && tag_ports) {
		otto_l3_gate_trap_init(ctrl, &pr, tag_ports, true);
		err = otto_pie_83xx_gate_rule_write(priv, n, &pr);
	}

	for (i = n - 1; i >= 0 && !err; i--) {
		otto_l3_gate_rule_init(ctrl, &pr, ctrl->gate_want[i].ports,
				       ctrl->gate_want[i].tagged);
		pr.itag = ctrl->gate_want[i].vid;
		pr.itag_m = VLAN_VID_MASK;
		err = otto_pie_83xx_gate_rule_write(priv, i, &pr);
	}

	end = ctrl->gate_rules < 0 ? size :
	      ctrl->gate_rules + !!ctrl->gate_tag_ports + !!ctrl->gate_any_ports;
	memset(&pr, 0, sizeof(pr));
	for (i = n + traps; i < end && !err; i++)
		err = otto_pie_83xx_gate_rule_write(priv, i, &pr);

	if (err) {
		/* A failed write empties its entry. Trap all frames from those
		 * ports in the first entry until the work writes the whole gate
		 * again.
		 */
		ctrl->gate_rules = -1;
		if (traps) {
			otto_l3_gate_trap_init(ctrl, &pr, tag_ports | any_ports, false);
			trapped = !otto_pie_83xx_gate_rule_write(priv, 0, &pr);
		}
		if (trapped)
			dev_err(ctrl->dev, "tag gate not written, its ports route through the CPU: %d\n",
				err);
		else
			dev_err(ctrl->dev, "tag gate not written: %d\n", err);
		return err;
	}

	memcpy(ctrl->gate_have, ctrl->gate_want, n * sizeof(*ctrl->gate_have));
	ctrl->gate_rules = n;
	ctrl->gate_tag_ports = tag_ports;
	ctrl->gate_any_ports = any_ports;

	return 0;
}

/* A forwarding PIE rule leaves out the ports that cannot reach every port its
 * gateway may be on; write those whose set has changed again, and the tag gate.
 */
static void otto_l3_isolation_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(to_delayed_work(work), struct otto_l3_ctrl,
						 isolation_work);
	struct otto_l3_route *r;
	int err;

	/* What queued the work may still hold RTNL: the gate reads bridges and
	 * uppers only once their change is complete
	 */
	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	err = otto_l3_83xx_gate_sync(ctrl);
	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->is_host_route || r->row < FIRST_PREFIX_ROW || !r->attr.valid ||
		    r->attr.action != ROUTE_ACT_FORWARD || otto_l3_row_frozen(ctrl, r))
			continue;

		/* A trap that was not written: the next hop may be an old one */
		if (!r->hw_forward) {
			if (!otto_l3_route_trap(ctrl, r)) {
				otto_l3_fib4_trap_report(ctrl, r);
				otto_l3_fib6_flags_report(ctrl, r);
				if (r->vid_lost)
					queue_work(ctrl->priv->wq, &ctrl->bridge_work);
			}
			continue;
		}

		if (r->ingress_blocked !=
		    otto_iso_83xx_ingress_blocked(ctrl->priv, r->nh.port))
			err = otto_l3_route_rewrite(ctrl, r) ?: err;
	}
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();

	/* No further change may come that would write what failed */
	if (err)
		queue_delayed_work(ctrl->priv->wq, &ctrl->isolation_work, 5 * HZ);
}

/* Write the routes again whose PIE rule leaves out other ports now, as a port
 * joined or left a bridge, changed BR_ISOLATED, or came up or went down. Only
 * queues the work, so it may be called with reg_mutex held.
 */
void otto_l3_isolation_changed(struct otto_dsa_priv *priv)
{
	/* Pairs with the release in otto_l3_probe() */
	struct otto_l3_ctrl *ctrl = smp_load_acquire(&priv->l3_ctrl);

	/* At once, also while the work waits to try again */
	if (ctrl)
		mod_delayed_work(priv->wq, &ctrl->isolation_work, 0);
}

static int otto_l3_port_gw_resolve(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
				   struct net_device *dev, struct neigh_table *tbl,
				   const struct in6_addr *gw)
{
	/* An ARP neighbour is keyed on four bytes, which in a v4-mapped
	 * address are the last word of it.
	 */
	const void *key = tbl == &arp_tbl ? (const void *)&gw->s6_addr32[3] : gw;
	struct neighbour *n = neigh_lookup(tbl, key, dev);
	int err = 0;
	u64 mac;

	if (!n) {
		n = neigh_create(tbl, key, dev);
		if (IS_ERR(n))
			return PTR_ERR(n);
	}

	/* If the neigh is already resolved, then go ahead and
	 * install the entry, otherwise start the resolution.
	 */
	if (n->nud_state & NUD_VALID) {
		read_lock_bh(&n->lock);
		mac = ether_addr_to_u64(n->ha);
		read_unlock_bh(&n->lock);
		dev_dbg(ctrl->dev, "resolved mac: %016llx\n", mac);
		otto_l3_route_update_hw(ctrl, r, mac);
		otto_l3_fib6_flags_report(ctrl, r);
	} else {
		dev_dbg(ctrl->dev, "need to wait\n");
		neigh_event_send(n, NULL);
	}

	neigh_release(n);

	return err;
}

static struct otto_l3_route *otto_l3_route_find(struct otto_l3_ctrl *ctrl, u32 tb_id, u8 type,
						u32 dst_ip, const struct in6_addr *dst_ip6,
						int prefix_len)
{
	struct otto_l3_route *r;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->parent || r->tb_id != tb_id || r->attr.type != type ||
		    r->prefix_len != prefix_len)
			continue;

		switch (type) {
		case ROUTE_TYPE_IP4UC:
			if (r->dst_ip == dst_ip)
				return r;
			break;
		case ROUTE_TYPE_IP6UC:
			if (ipv6_addr_equal(&r->dst_ip6, dst_ip6))
				return r;
			break;
		}
	}

	return NULL;
}

/* One source of the source-specific routes a trap row stands for */
struct otto_l3_route_src {
	struct list_head list;
	struct in6_addr addr;
	int plen;
	unsigned int members;
};

/* Drops a hold on an egress interface, and frees one no route holds any
 * more by zeroing its source MAC, which is what otto_l3_alloc_egress_intf()
 * takes for a free one.
 */
static void otto_l3_intf_put(struct otto_l3_ctrl *ctrl, int if_id)
{
	mutex_lock(ctrl->lock);

	if (if_id >= 0 && !--ctrl->intf_refs[if_id] && ctrl->cfg->set_smac(ctrl, if_id, 0))
		dev_err(ctrl->dev, "egress interface %d not freed\n", if_id);

	mutex_unlock(ctrl->lock);
}

/* The PIE rule has already been removed, so no packet can use this next hop.
 * Reset its stale contents before returning the row and shared resources.
 */
static void otto_l3_flow_nexthop_release(struct otto_l3_ctrl *ctrl,
					 struct otto_l3_nexthop *nh)
{
	int err;

	if (nh->id < MAX_ROUTES || nh->id >= MAX_ROUTES + MAX_HOST_ROUTES)
		return;

	mutex_lock(ctrl->lock);
	err = ctrl->cfg->set_nexthop(ctrl, nh->id, NEXTHOP_TRAP2CPU, 0);
	mutex_unlock(ctrl->lock);
	if (err)
		dev_warn(ctrl->dev, "unused flow next hop %u not reset: %d\n", nh->id, err);

	otto_fdb_nexthop_del(ctrl->priv, nh);
	otto_l3_intf_put(ctrl, nh->if_id);
	otto_l3_dmac_put(ctrl, nh->dmac_id);
	clear_bit(nh->id - MAX_ROUTES, ctrl->host_route_use_bm);
	memset(nh, 0, sizeof(*nh));
	nh->if_id = -1;
	nh->dmac_id = -1;
}

/* A flow owns a next-hop row without installing any destination route. This
 * also handles on-link IPv4 hosts and default routes, which the FIB offload traps.
 * RTNL protects the output port topology; resource_lock serializes allocations
 * against the FIB and neighbour workers and flow deletion, which needs no RTNL.
 */
int otto_l3_flow_nexthop_get(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh,
			     u64 smac, u64 dmac, u16 vlan, int port)
{
	struct otto_l3_dmac key = { .mac = dmac };
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;
	struct otto_l2_entry e = {};
	u8 mac[ETH_ALEN];
	int idx, err;

	ASSERT_RTNL();
	if (!otto_l3_fasttrack(priv) || !ctrl->cfg->set_nexthop)
		return -EOPNOTSUPP;
	if (port < 0 || port >= priv->ds->num_ports || !dsa_is_user_port(priv->ds, port) ||
	    (priv->lagmembers & BIT_ULL(port)) || vlan >= VLAN_VID_MASK ||
	    smac >> 48 || dmac >> 48)
		return -EOPNOTSUPP;
	u64_to_ether_addr(smac, mac);
	if (!is_valid_ether_addr(mac))
		return -EINVAL;
	u64_to_ether_addr(dmac, mac);
	if (!is_valid_ether_addr(mac))
		return -EINVAL;

	mutex_lock(&ctrl->resource_lock);
	memset(nh, 0, sizeof(*nh));
	nh->if_id = -1;
	nh->dmac_id = -1;
	mutex_lock(ctrl->lock);
	idx = find_first_zero_bit(ctrl->host_route_use_bm, MAX_HOST_ROUTES);
	if (idx < MAX_HOST_ROUTES)
		set_bit(idx, ctrl->host_route_use_bm);
	mutex_unlock(ctrl->lock);
	if (idx == MAX_HOST_ROUTES) {
		err = -ENOSPC;
		goto unlock;
	}
	nh->id = MAX_ROUTES + idx;
	nh->mac = nh->gw = dmac;
	nh->rvid = vlan;
	nh->if_id = otto_l3_alloc_egress_intf(ctrl, smac, vlan, FLOW_MTU_ID);
	if (nh->if_id < 0) {
		err = nh->if_id;
		goto release;
	}
	nh->dmac_id = otto_l3_dmac_get(ctrl, &key);
	if (nh->dmac_id < 0) {
		err = nh->dmac_id;
		goto release;
	}
	err = otto_fdb_nexthop_add(priv, nh, port);
	if (err)
		goto release;

	/* The entry, rather than a CPU-port fallback, must name the neighbour
	 * on exactly the physical port selected by the flowtable.
	 */
	mutex_lock(ctrl->lock);
	if (!otto_l2_holds(priv, nh->l2_id, nh->l2_seed, &e) || !e.next_hop ||
	    e.port != port || e.is_trunk || e.stack_dev || e.block_da || e.suspended) {
		err = -EAGAIN;
	} else {
		err = ctrl->cfg->set_nexthop(ctrl, nh->id, nh->l2_id, nh->if_id);
	}
	mutex_unlock(ctrl->lock);
	if (err)
		goto release;
	mutex_unlock(&ctrl->resource_lock);
	return 0;

release:
	otto_l3_flow_nexthop_release(ctrl, nh);
unlock:
	mutex_unlock(&ctrl->resource_lock);
	return err;
}

void otto_l3_flow_nexthop_put(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh)
{
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;

	if (!ctrl)
		return;
	mutex_lock(&ctrl->resource_lock);
	otto_l3_flow_nexthop_release(ctrl, nh);
	mutex_unlock(&ctrl->resource_lock);
}

static void otto_l3_route_put_intf(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	otto_l3_intf_put(ctrl, r->nh.if_id);
}

/* A main route inside the local prefix @info names */
static bool otto_l3_route_inside(struct otto_l3_route *r, struct fib_notifier_info *info)
{
	struct fib_entry_notifier_info *fen;
	struct fib6_info *rt;

	if (r->tb_id == RT_TABLE_LOCAL)
		return false;

	if (info->family == AF_INET) {
		fen = container_of(info, struct fib_entry_notifier_info, info);
		return r->attr.type == ROUTE_TYPE_IP4UC && r->prefix_len > fen->dst_len &&
		       !((r->dst_ip ^ fen->dst) & inet_make_mask(fen->dst_len));
	}

	rt = container_of(info, struct fib6_entry_notifier_info, info)->rt;
	return r->attr.type == ROUTE_TYPE_IP6UC && r->prefix_len > rt->fib6_dst.plen &&
	       ipv6_prefix_equal(&r->dst_ip6, &rt->fib6_dst.addr, rt->fib6_dst.plen);
}

struct otto_l3_egress_work {
	struct work_struct work;
	struct otto_l3_ctrl *ctrl;
	int ifindex;
};

/* Whether a route goes through a gateway; an IPv4 one is kept v4-mapped */
static bool otto_l3_route_has_gw(const struct otto_l3_route *r)
{
	if (r->attr.type == ROUTE_TYPE_IP4UC)
		return r->gw_ip.s6_addr32[3];

	return !ipv6_addr_any(&r->gw_ip);
}

/* Whether an entry other than @skip holds @mac */
static bool otto_l3_switch_mac_held(struct otto_l3_ctrl *ctrl, u64 mac, int skip)
{
	if (mac == ctrl->switch_macs[0])
		return true;

	for (int i = 1; i < ctrl->cfg->n_switch_macs; i++)
		if (i != skip && ctrl->switch_mac_refs[i] && ctrl->switch_macs[i] == mac)
			return true;

	return false;
}

/* Whether a route follows a new MAC of @dev: one out of @dev, and where the
 * switch MAC itself went from @was to @mac, one out of a device with either
 */
static bool otto_l3_switch_mac_follows(const struct otto_l3_route *r, const struct net_device *dev,
				       u64 was, u64 mac)
{
	if (r->gw_ifindex == dev->ifindex)
		return true;

	return was && (r->switch_mac == was || r->switch_mac == mac);
}

/* A device that took a new MAC routes with it. On RTL839x a switch MAC entry
 * that only routes out of the device hold takes the new MAC where it is, and
 * the ROUTING rows naming it follow. Routes on any other entry move: one
 * without a gateway names no row and moves now; one through a gateway traps
 * and moves in otto_l3_route_update_hw(), with its row, once the resolve
 * asked for here brings its gateway back. On RTL838x the ethernet driver
 * writes the conduit's MAC as the one switch MAC: entry 0 follows it, and
 * routes out of any device with the old or the new MAC move as well.
 */
static void otto_l3_switch_mac_sync(struct otto_l3_ctrl *ctrl, struct net_device *dev, u64 mac)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct otto_l3_route *r;
	bool none = false;
	u64 was = 0;
	int old;

	if (!ctrl->cfg->set_smac && dev == priv->ports[priv->r->cpu_port].dp->conduit &&
	    mac != ctrl->switch_macs[0]) {
		was = ctrl->switch_macs[0];
		mutex_lock(ctrl->lock);
		ctrl->switch_macs[0] = mac;
		mutex_unlock(ctrl->lock);
	}

	/* An entry keeps to one MAC, so it is only rewritten where no other
	 * entry has the new one
	 */
	for (int k = 1; k < ctrl->cfg->n_switch_macs; k++) {
		unsigned int n = 0;

		list_for_each_entry(r, &ctrl->routes_list, list)
			if (r->gw_ifindex == dev->ifindex && r->switch_mac_id == k)
				n++;

		if (n && n == ctrl->switch_mac_refs[k] && !otto_l3_switch_mac_held(ctrl, mac, k)) {
			/* One not rewritten keeps the old MAC, and the
			 * routes below move off it
			 */
			mutex_lock(ctrl->lock);
			if (!ctrl->cfg->set_smac(ctrl, k, mac))
				ctrl->switch_macs[k] = mac;
			mutex_unlock(ctrl->lock);
		}
	}

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (!otto_l3_switch_mac_follows(r, dev, was, mac))
			continue;

		if (r->gw_ifindex == dev->ifindex)
			r->switch_mac = mac;
		old = r->switch_mac_id;
		if (old >= 0 && ctrl->switch_macs[old] == r->switch_mac)
			continue;

		if (otto_l3_route_has_gw(r)) {
			otto_l3_route_trap_sw(ctrl, r);
			continue;
		}

		otto_l3_switch_mac_put(ctrl, old);
		r->switch_mac_id = otto_l3_switch_mac_get(ctrl, r->switch_mac);
		none |= r->switch_mac_id < 0 && r->gw_ifindex == dev->ifindex;
	}

	if (none)
		otto_l3_switch_mac_missing(ctrl, dev->dev_addr,
					   "routes out of %s stay in software\n", dev->name);

	list_for_each_entry(r, &ctrl->routes_list, list) {
		struct net_device *gw_dev = dev;

		if (!otto_l3_switch_mac_follows(r, dev, was, mac) || !otto_l3_route_has_gw(r) ||
		    r->attr.action != ROUTE_ACT_TRAP2CPU)
			continue;

		/* Under RTNL, which otto_l3_egress_sync() holds */
		if (r->gw_ifindex != dev->ifindex)
			gw_dev = __dev_get_by_index(&init_net, r->gw_ifindex);
		if (gw_dev)
			otto_l3_port_gw_resolve(ctrl, r, gw_dev, IS_REACHABLE(CONFIG_IPV6) &&
						r->attr.type == ROUTE_TYPE_IP6UC ?
						&nd_tbl : &arp_tbl, &r->gw_ip);
	}
}

/* Whether every hold on an egress interface is a route out of this device */
static bool otto_l3_intf_only_dev(struct otto_l3_ctrl *ctrl, int if_id, int ifindex)
{
	struct otto_l3_route *r;
	unsigned int n = 0;

	list_for_each_entry(r, &ctrl->routes_list, list)
		if (r->nh.if_id == if_id && r->gw_ifindex == ifindex)
			n++;

	return n == ctrl->intf_refs[if_id];
}

/* Routes out of a device that took a new MAC go out with that one as source:
 * each moves to an egress interface carrying it, and the next hop it has
 * programmed moves with it. This runs on the queue the neighbour work runs on,
 * which writes the same next hops, and under RTNL, as the FIB work does.
 */
static void otto_l3_egress_sync(struct work_struct *work)
{
	struct otto_l3_egress_work *ew = container_of(work, struct otto_l3_egress_work, work);
	struct otto_l3_ctrl *ctrl = ew->ctrl;
	struct otto_l3_route *r;
	struct net_device *dev;
	bool kept = false;
	int if_id, old;
	u64 mac, m;

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);

	/* A source MAC of zero is how a free interface is told apart */
	dev = __dev_get_by_index(&init_net, ew->ifindex);
	if (!dev || !is_valid_ether_addr(dev->dev_addr))
		goto out;

	mac = ether_addr_to_u64(dev->dev_addr);

	if (ctrl->cfg->smac_per_route) {
		otto_l3_switch_mac_sync(ctrl, dev, mac);
		goto out;
	}

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->gw_ifindex != dev->ifindex || r->nh.if_id < 0)
			continue;

		old = r->nh.if_id;
		if (!ctrl->cfg->get_smac(ctrl, old, &m) && m == mac)
			continue;

		/* An interface that only routes out of this device takes the
		 * new MAC where it is, which needs no free one
		 */
		if (otto_l3_intf_only_dev(ctrl, old, dev->ifindex)) {
			mutex_lock(ctrl->lock);
			if (ctrl->cfg->set_smac(ctrl, old, mac))
				kept = true;
			mutex_unlock(ctrl->lock);
			continue;
		}

		if_id = otto_l3_alloc_egress_intf(ctrl, mac, r->nh.rvid,
					       ctrl->interfaces[old].ip4_mtu_id);
		if (if_id < 0) {
			kept = true;
			continue;
		}

		r->nh.if_id = if_id;
		if (if_id != old && r->nh.gw && ctrl->cfg->set_nexthop)
			ctrl->cfg->set_nexthop(ctrl, r->nh.id, r->nh.l2_id, r->nh.if_id);
		otto_l3_intf_put(ctrl, old);
	}

	if (kept)
		dev_err(ctrl->dev, "routes out of %s keep their old source MAC\n", dev->name);

out:
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
	kfree(ew);
}

static void otto_l3_egress_sync_request(struct otto_l3_ctrl *ctrl, struct net_device *dev)
{
	struct otto_l3_egress_work *ew;

	ew = kzalloc(sizeof(*ew), GFP_KERNEL);
	if (!ew) {
		dev_err(ctrl->dev, "routes out of %s keep their old source MAC\n", dev->name);
		return;
	}

	INIT_WORK(&ew->work, otto_l3_egress_sync);
	ew->ctrl = ctrl;
	ew->ifindex = dev->ifindex;
	queue_work(ctrl->priv->wq, &ew->work);
}

/* The VLANs of a bridge itself decide, with its uppers, which VLANs the tag
 * gate lets through. DSA passes on none of their flag changes, such as a new
 * PVID. The notifier comes before the change is complete, the work after.
 */
static int otto_l3_switchdev_blocking_notifier(struct notifier_block *nb, unsigned long event,
					       void *ptr)
{
	struct otto_l3_ctrl *ctrl = container_of(nb, struct otto_l3_ctrl, sw_nb);
	struct switchdev_notifier_port_obj_info *info = ptr;

	if ((event == SWITCHDEV_PORT_OBJ_ADD || event == SWITCHDEV_PORT_OBJ_DEL) &&
	    info->obj->id == SWITCHDEV_OBJ_ID_PORT_VLAN &&
	    netif_is_bridge_master(switchdev_notifier_info_to_dev(&info->info)))
		otto_l3_isolation_changed(ctrl->priv);

	return NOTIFY_DONE;
}

static int otto_l3_netdev_notifier(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct otto_l3_ctrl *ctrl = container_of(nb, struct otto_l3_ctrl, nd_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);

	if (!net_eq(dev_net(dev), &init_net))
		return NOTIFY_DONE;

	/* Which devices count for the forwarding sysctls depends on bridge and
	 * LAG membership, which changes without a netconf message. The worker
	 * looks once the change is complete and the port flags are final.
	 * IPv4 settings written through RTNETLINK (IFLA_INET_CONF) send no
	 * netconf message either, only NETDEV_CHANGE, and only while the device
	 * is up: NETDEV_UP covers what changed while it was down. A device, or
	 * its in_device or inet6_dev, coming or going is reported through
	 * netconf as well; those events are only a safety net.
	 */
	switch (event) {
	case NETDEV_CHANGEUPPER:
	case NETDEV_CHANGE:
	case NETDEV_UP:
	case NETDEV_REGISTER:
	case NETDEV_UNREGISTER:
	case NETDEV_CHANGEMTU:
		queue_work(ctrl->priv->wq, &ctrl->fwd_work);
		break;
	}

	/* The rest only for the chips that use it */
	if (!ctrl->cfg->set_router_mac && !ctrl->cfg->smac_per_route)
		return NOTIFY_DONE;

	/* A VLAN upper or a bridge coming up or going down, or a port joining
	 * a LAG, changes what the tag gate lets through
	 */
	if (event == NETDEV_CHANGEUPPER ||
	    ((is_vlan_dev(dev) || netif_is_bridge_master(dev)) &&
	     (event == NETDEV_UP || event == NETDEV_DOWN)))
		otto_l3_isolation_changed(ctrl->priv);

	/* RTL83xx keep no router MAC table: the routes hold their switch MACs */
	if (!ctrl->cfg->set_router_mac) {
		if (event == NETDEV_CHANGEADDR)
			otto_l3_egress_sync_request(ctrl, netdev_notifier_info_to_dev(ptr));
		return NOTIFY_DONE;
	}

	switch (event) {
	case NETDEV_CHANGEUPPER:
		/* A port joins or leaves its master. One joining a bridge stops
		 * counting before the bridge, which may take its MAC, sends its
		 * NETDEV_CHANGEADDR: free nothing here.
		 */
		otto_l3_router_mac_sync(ctrl, false);
		break;
	case NETDEV_CHANGEADDR:
		otto_l3_router_mac_sync(ctrl, true);
		otto_l3_egress_sync_request(ctrl, netdev_notifier_info_to_dev(ptr));
		break;
	case NETDEV_REGISTER:	/* it may come with the MAC of an entry */
	case NETDEV_UNREGISTER:
		otto_l3_router_mac_sync(ctrl, true);
		break;
	}

	otto_l3_synth_request(ctrl);
	return NOTIFY_DONE;
}

static void otto_l3_fib6_put(struct otto_l3_route *r)
{
	if (!IS_REACHABLE(CONFIG_IPV6) || !r->f6i)
		return;

	fib6_info_hw_flags_set(&init_net, r->f6i, false, false, false);
	fib6_info_release(r->f6i);
	r->f6i = NULL;
}

static int otto_l3_synth_purge(struct otto_l3_ctrl *ctrl, struct otto_l3_route *parent);

static void otto_l3_route_free(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route_src *s, *tmp;

	list_for_each_entry_safe(s, tmp, &r->srcs, list)
		kfree(s);

	/* On RTL930x a prefix route's id is also the next hop row it routes
	 * through, which a row left in hardware may still name while the rows
	 * are stale
	 */
	if (r->is_host_route)
		clear_bit(r->id - MAX_ROUTES, ctrl->host_route_use_bm);
	else if (!ctrl->prefix_rows_stale)
		clear_bit(r->id, ctrl->route_use_bm);

	otto_l3_fib6_put(r);

	if (r->fi) {
		otto_l3_fib4_flags_set(ctrl, r, false, false, false);
		fib_info_put(r->fi);
	}

	if (r->parent)
		list_del(&r->synth_list);
	list_del(&r->list);
	kfree(r);
}

static void otto_l3_route_remove(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	int id;
	int found;

	if (otto_l3_host_shadowed(ctrl, r)) {
		/* The entry for the address is the local route's */
	} else if (r->is_host_route) {
		id = ctrl->cfg->find_slot(ctrl, r, true);
		if (id >= 0) {
			dev_dbg(ctrl->dev, "Got id for host route: %d\n", id);
			r->attr.valid = false;
			ctrl->cfg->host_route_write(ctrl, id, r);
		} else {
			dev_err(ctrl->dev, "Host route %pI4 was not in hardware\n",
				&r->dst_ip);
		}

		if (r->tb_id == RT_TABLE_LOCAL && !r->replaced)
			otto_l3_host_unshadow(ctrl, r);
	} else {
		/* If there is a HW representation of the route, delete it */
		if (r->row >= FIRST_PREFIX_ROW) {
			/* Placement reserved this slot even if the initial write
			 * failed. It may hold an old row's duplicate, or a write
			 * that completed late. Clear it before closing the gap;
			 * a completed table write also drains preceding commands.
			 * Once rows are stale, only the readback path below can
			 * establish which row still belongs to this route.
			 */
			if (r->row_reserved && !ctrl->prefix_rows_stale) {
				r->attr.valid = false;
				if (ctrl->cfg->route_write(ctrl, r->row, r)) {
					otto_l3_rows_stale(ctrl, r, r->row);
					return;
				}
				r->row_reserved = false;
				otto_l3_route_compact(ctrl, r);
				return;
			}

			/* The route was written at the row we recorded, and one
			 * that could not be placed has none. A row is only
			 * cleared while it reads back as the route; where the
			 * hardware looks a route up, ask it when the route is not
			 * where we put it.
			 */
			id = r->row;
			found = otto_l3_route_matches(ctrl, id, r);
			if (!found && ctrl->cfg->route_lookup_hw) {
				id = ctrl->cfg->route_lookup_hw(ctrl, r);
				if (id != -ETIMEDOUT)
					found = otto_l3_route_matches(ctrl, id, r);
			}
			if (!found && id >= FIRST_PREFIX_ROW) {
				if (ctrl->cfg->fib_guard)
					otto_l3_mark_stale(ctrl);
				dev_err(ctrl->dev, "prefix route %s: row %d holds another route\n",
					otto_l3_route_dst(r, dst, sizeof(dst)), id);
				id = -1;
			}

			if (found > 0) {
				dev_dbg(ctrl->dev, "Got id for prefix route: %d\n", id);
				r->attr.valid = false;
				if (ctrl->cfg->route_write(ctrl, id, r)) {
					/* What is left of the row stays where it is */
					otto_l3_rows_stale(ctrl, r, id);
					return;
				}
			} else if (id == -ETIMEDOUT) {
				/* The route may still hold a row that the block,
				 * counted from the list, will no longer include
				 */
				otto_l3_mark_stale(ctrl);
				dev_err(ctrl->dev,
					"prefix route %s: hardware lookup timed out, no prefix route will be placed again\n",
					otto_l3_route_dst(r, dst, sizeof(dst)));
			} else if (found < 0) {
				/* A row that could not be read may hold the route:
				 * it stays as it is, and so do the egress interface,
				 * DMAC and switch MAC entries it names
				 */
				otto_l3_mark_stale(ctrl);
				dev_err(ctrl->dev,
					"prefix route %s: row %d not read: %d, no prefix route will be placed again\n",
					otto_l3_route_dst(r, dst, sizeof(dst)), id, found);
			} else {
				dev_err(ctrl->dev, "prefix route %s was not in hardware\n",
					otto_l3_route_dst(r, dst, sizeof(dst)));
			}

			/* The block closes up over the row the route was
			 * really at, which is not always the one recorded.
			 */
			r->row = id;
			otto_l3_route_compact(ctrl, r);
		}
	}
}

static int otto_l3_route_teardown(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_dsa_priv *priv = ctrl->priv;

	int slot, err;

	if (r->parent) {
		/* A failed host-table write must not release a live next hop.
		 * Keep the child and its parent until a later retry can retire it.
		 */
		slot = ctrl->cfg->find_slot(ctrl, r, true);
		if (slot < 0 && slot != -ENOENT)
			return slot;
		if (slot >= 0) {
			r->attr.valid = false;
			err = ctrl->cfg->host_route_write(ctrl, slot, r);
			if (err) {
				r->attr.valid = true;
				return err;
			}
		}
	} else {
		err = otto_l3_synth_purge(ctrl, r);
		if (err)
			return err;
	}

	/* What forwards through the route goes before the next hop it forwards
	 * to
	 */
	if (!r->parent)
		otto_l3_route_remove(ctrl, r);

	/* Once the rows are not where the list says, after a failed move, a
	 * lookup that timed out or a row that could not be read, the row of a
	 * prefix route may still be in hardware, and so may a copy a failed
	 * move left behind. Everything such a row routes through stays for
	 * good: its gateway's L2 entry, its packet counter, its egress
	 * interface, its gateway's DMAC entry and its switch MAC entry, and
	 * otto_l3_route_free() keeps its id.
	 */
	if (r->is_host_route || !ctrl->prefix_rows_stale) {
		otto_fdb_nexthop_del(priv, &r->nh);

		dev_dbg(ctrl->dev, "releasing packet counter %d\n", r->pr.packet_cntr);
		otto_stats_packet_cntr_free(priv, r->pr.packet_cntr);

		otto_l3_route_put_intf(ctrl, r);
		otto_l3_dmac_put(ctrl, r->nh.dmac_id);
		otto_l3_switch_mac_put(ctrl, r->switch_mac_id);
	}

	otto_l3_route_free(ctrl, r);
	return 0;
}

static struct otto_l3_route *otto_l3_route_alloc(struct otto_l3_ctrl *ctrl,
						 const struct in6_addr *gw, int kind)
{
	bool host = kind == ROUTE_HOST;
	unsigned long *use_bm = host ? ctrl->host_route_use_bm : ctrl->route_use_bm;
	int size = host ? MAX_HOST_ROUTES : MAX_ROUTES;
	struct otto_l3_route *r;
	int idx;

	mutex_lock(ctrl->lock);

	idx = find_first_zero_bit(use_bm, size);
	if (idx >= size) {
		dev_err(ctrl->dev, "%s route table full, %d entries in use\n",
			host ? "host" : "prefix", size);
		mutex_unlock(ctrl->lock);
		return NULL;
	}
	dev_dbg(ctrl->dev, "id: %d, gw %pI6c\n", idx, gw);

	r = kzalloc(sizeof(*r), GFP_KERNEL);
	if (!r) {
		mutex_unlock(ctrl->lock);
		return NULL;
	}

	/* We require a unique route ID irrespective of whether it is a prefix or host
	 * route (on RTL93xx) as we use this ID to associate a next-hop entry
	 */
	r->id = host ? idx + MAX_ROUTES : idx;
	r->row = -1;	/* no row until placed; a host route never has one */
	r->gw_ip = *gw;
	r->pr.packet_cntr = -1;
	r->nh.if_id = -1;
	r->nh.dmac_id = -1;
	r->switch_mac_id = -1;
	r->gw_port = -1;
	r->is_host_route = host;
	INIT_LIST_HEAD(&r->srcs);

	list_add_tail(&r->list, &ctrl->routes_list);
	set_bit(idx, use_bm);

	mutex_unlock(ctrl->lock);

	return r;
}

/* Synthetic entries are driver-owned host routes, not kernel FIB entries.
 * All callers serialize the route lists with resource_lock. The second list
 * lets a parent retire children without invalidating a walk over FIB routes.
 */
static int otto_l3_synth_purge(struct otto_l3_ctrl *ctrl, struct otto_l3_route *parent)
{
	struct otto_l3_route *r, *tmp;
	int err, first_err = 0;

	list_for_each_entry_safe(r, tmp, &ctrl->synth_routes, synth_list) {
		if (parent && r->parent != parent)
			continue;
		err = otto_l3_route_teardown(ctrl, r);
		if (err && !first_err)
			first_err = err;
	}
	return first_err;
}

static struct otto_l3_route *otto_l3_synth_parent(struct otto_l3_ctrl *ctrl,
					       struct net_device *dev, __be32 address)
{
	struct flowi4 fl4 = { .daddr = address };
	struct fib_result res;
	struct otto_l3_route *parent = NULL, *r;
	u32 ip = be32_to_cpu(address), mask;

	if (!otto_l3_route_offloaded(ctrl) || !ctrl->synthesize ||
	    ctrl->prefix_rows_stale || ctrl->v4_fwd_off || !netif_running(dev) ||
	    !net_eq(dev_net(dev), &init_net) || ipv4_is_zeronet(address) ||
	    ipv4_is_loopback(address) || ipv4_is_multicast(address) || ipv4_is_lbcast(address))
		return NULL;

	/* The kernel lookup rules out local/broadcast addresses and more-specific
	 * routes, including routes the driver could not offload. Never turn a
	 * neighbour merely covered by an on-link prefix into a forwarding entry.
	 */
	rcu_read_lock();
	if (fib_lookup(&init_net, &fl4, &res, FIB_LOOKUP_NOREF) || res.type != RTN_UNICAST)
		goto out;
	/* That lookup leaves out routes for a DSCP value. A host row would also
	 * take the traffic of a more specific one, which has to reach the CPU.
	 */
	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->parent || r->attr.type != ROUTE_TYPE_IP4UC || !r->dscp ||
		    r->prefix_len <= res.prefixlen)
			continue;
		mask = be32_to_cpu(inet_make_mask(r->prefix_len));
		if ((ip & mask) == r->dst_ip)
			goto out;
	}
	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->parent || !r->fi || r->fi != res.fi || r->tb_id != RT_TABLE_MAIN ||
		    r->attr.type != ROUTE_TYPE_IP4UC || r->fib_type != RTN_UNICAST ||
		    !r->attr.valid || r->row < FIRST_PREFIX_ROW || r->gw_ip.s6_addr32[3] ||
		    r->prefix_len <= 0 || r->prefix_len >= 32 || r->prefix_len != res.prefixlen ||
		    r->gw_ifindex != dev->ifindex || r->nh.if_id < 0 || r->dscp)
			continue;
		mask = be32_to_cpu(inet_make_mask(r->prefix_len));
		if ((ip & mask) != r->dst_ip)
			continue;
		if (r->prefix_len < 31 && (ip == r->dst_ip || ip == (r->dst_ip | ~mask)))
			continue;
		parent = r;
		break;
	}
out:
	rcu_read_unlock();
	return parent;
}

/* Only ordinary, unscoped IPv6 unicast addresses may become hardware
 * hosts. Exclude RFC 2526 reserved anycast IIDs and all local addresses,
 * including tentative/optimistic addresses not yet present in the FIB.
 */
static struct otto_l3_route *otto_l3_synth_parent6(struct otto_l3_ctrl *ctrl,
						   struct net_device *dev,
						   const struct in6_addr *address)
{
	struct otto_l3_route *parent = NULL, *r;
	struct flowi6 fl6 = { .daddr = *address };
	struct dst_entry *dst;
	struct fib6_info *f6i;
	struct rt6_info *rt;

	if (!IS_REACHABLE(CONFIG_IPV6) || !otto_l3_route_offloaded(ctrl) ||
	    !ctrl->synthesize || ctrl->prefix_rows_stale || ctrl->v6_fwd_off ||
	    !netif_running(dev) || !net_eq(dev_net(dev), &init_net) ||
	    ipv6_addr_type(address) != IPV6_ADDR_UNICAST ||
	    (address->s6_addr32[2] == cpu_to_be32(0xfdffffff) &&
	     (address->s6_addr32[3] & cpu_to_be32(0xffffff80)) == cpu_to_be32(0xffffff80)) ||
	    ipv6_chk_addr_and_flags(&init_net, address, NULL, true, 0, 0))
		return NULL;

	rcu_read_lock();
	/* A destination-only hardware row would also win for sources omitted
	 * from this lookup. Reject every covering source-specific prefix,
	 * including a more-specific one and an incompletely tracked source set.
	 */
	list_for_each_entry(r, &ctrl->routes_list, list)
		if (!r->parent && r->attr.type == ROUTE_TYPE_IP6UC &&
		    (r->srcs_incomplete || !list_empty(&r->srcs)) &&
		    ipv6_prefix_equal(address, &r->dst_ip6, r->prefix_len))
			goto unlock;

	/* Use an exported lookup API so modular IPv6 builds work as well.
	 * The selected cached route may carry a redirect: it must still be
	 * directly connected through the neighbour's actual device.
	 */
	dst = ip6_route_lookup(&init_net, &fl6, NULL, 0);
	if (dst->error || dst->dev != dev)
		goto put;
	rt = dst_rt6_info(dst);
	f6i = rcu_dereference(rt->from);
	if (!f6i || f6i->nh || f6i->fib6_type != RTN_UNICAST ||
	    f6i->fib6_src.plen || f6i->fib6_nsiblings || fib6_check_expired(f6i) ||
	    (f6i->fib6_flags & RTF_REJECT) || (rt->rt6i_flags & RTF_GATEWAY) ||
	    f6i->fib6_nh->fib_nh_gw_family || f6i->fib6_nh->fib_nh_lws ||
	    fib6_metric_locked(f6i, RTAX_MTU))
		goto put;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->parent || r->f6i != f6i || r->attr.type != ROUTE_TYPE_IP6UC ||
		    r->tb_id != RT_TABLE_MAIN || !r->attr.valid || r->row < FIRST_PREFIX_ROW ||
		    !ipv6_addr_any(&r->gw_ip) || r->members != 1 ||
		    r->prefix_len <= 0 || r->prefix_len >= 128 || r->gw_ifindex != dev->ifindex ||
		    !ipv6_prefix_equal(address, &r->dst_ip6, r->prefix_len))
			continue;
		/* RFC 6164 disables Subnet-Router anycast on /127 links. */
		if (r->prefix_len < 127 && ipv6_addr_equal(address, &r->dst_ip6))
			continue;
		parent = r;
		break;
	}
put:
	dst_release(dst);
unlock:
	rcu_read_unlock();
	return parent;
}

static struct neigh_table *otto_l3_synth_table(u8 type)
{
	if (type == ROUTE_TYPE_IP4UC)
		return &arp_tbl;
	if (IS_REACHABLE(CONFIG_IPV6) && type == ROUTE_TYPE_IP6UC)
		return &nd_tbl;
	return NULL;
}

static struct otto_l3_route *otto_l3_synth_neigh_parent(struct otto_l3_ctrl *ctrl,
							struct neighbour *n)
{
	if (n->tbl == &arp_tbl)
		return otto_l3_synth_parent(ctrl, n->dev, *(__be32 *)n->primary_key);
	if (IS_REACHABLE(CONFIG_IPV6) && n->tbl == &nd_tbl)
		return otto_l3_synth_parent6(ctrl, n->dev, (struct in6_addr *)n->primary_key);
	return NULL;
}

/* neigh_for_each() holds a spinlock. Only acquire references there; all
 * allocation, FIB decisions and hardware writes happen after it returns.
 */
struct otto_l3_synth_neighs {
	struct otto_l3_ctrl *ctrl;
	struct neighbour **entries;
	unsigned int count;
};

static void otto_l3_synth_collect(struct neighbour *n, void *data)
{
	struct otto_l3_synth_neighs *snapshot = data;

	/* Neighbours on other devices must not use up the scan */
	if (snapshot->count >= MAX_HOST_ROUTES || !net_eq(dev_net(n->dev), &init_net) ||
	    otto_l3_port_dev_lower_find(n->dev, snapshot->ctrl) < 0)
		return;
	read_lock_bh(&n->lock);
	if (!n->dead && (n->nud_state & NUD_VALID) && is_valid_ether_addr(n->ha)) {
		neigh_hold(n);
		snapshot->entries[snapshot->count++] = n;
	}
	read_unlock_bh(&n->lock);
}

static void otto_l3_synth_sync(struct otto_l3_ctrl *ctrl)
{
	struct otto_l3_synth_neighs snapshot = { .ctrl = ctrl };
	struct otto_l3_route *parent, *r, *tmp;
	struct net_device *dev;
	struct neighbour *n;
	struct neigh_table *table;
	const void *key;
	struct in6_addr gw;
	unsigned int i;
	u8 type;
	u64 mac;
	bool valid;
	int vid;

	ASSERT_RTNL();
	if (!otto_l3_route_offloaded(ctrl) || !ctrl->synthesize ||
	    ctrl->prefix_rows_stale) {
		otto_l3_synth_purge(ctrl, NULL);
		return;
	}

	/* Validate installed hosts independently of the bounded discovery scan.
	 * Even if ARP/ND contain more entries than the hardware can hold, an invalid
	 * installed host must still be withdrawn on this pass.
	 */
	list_for_each_entry_safe(r, tmp, &ctrl->synth_routes, synth_list) {
		dev = __dev_get_by_index(&init_net, r->gw_ifindex);
		table = otto_l3_synth_table(r->attr.type);
		key = r->attr.type == ROUTE_TYPE_IP4UC ?
			(const void *)&r->gw_ip.s6_addr32[3] : &r->gw_ip;
		n = dev && table ? neigh_lookup(table, key, dev) : NULL;
		valid = false;
		if (n) {
			read_lock_bh(&n->lock);
			valid = !n->dead && (n->nud_state & NUD_VALID) &&
				is_valid_ether_addr(n->ha);
			mac = ether_addr_to_u64(n->ha);
			read_unlock_bh(&n->lock);
		}
		/* A host whose device moved to another VID is set up again below */
		if (!valid || r->vid_lost || otto_vlan_l3_vid(ctrl->priv, dev) != r->nh.rvid ||
		    otto_l3_synth_neigh_parent(ctrl, n) != r->parent) {
			otto_l3_route_teardown(ctrl, r);
		} else {
			if (!r->hw_forward || r->nh.mac != mac ||
			    !otto_fdb_nexthop_current(ctrl->priv, &r->nh))
				otto_l3_route_update_hw(ctrl, r, mac);
			/* Let ARP/ND perform real reachability probes for stale hosts;
			 * hardware traffic itself does not refresh software NUD state.
			 */
			neigh_event_send(n, NULL);
		}
		if (n)
			neigh_release(n);
	}

	snapshot.entries = kcalloc(MAX_HOST_ROUTES, sizeof(*snapshot.entries), GFP_KERNEL);
	if (!snapshot.entries)
		return;
	/* Separate discovery passes prevent ARP from consuming the ND scan
	 * budget. The hardware resources themselves remain shared.
	 */
	for (type = ROUTE_TYPE_IP4UC; type <= ROUTE_TYPE_IP6UC; type += 2) {
		table = otto_l3_synth_table(type);
		if (!table)
			continue;
		snapshot.count = 0;
		neigh_for_each(table, otto_l3_synth_collect, &snapshot);
		for (i = 0; i < snapshot.count; i++) {
			n = snapshot.entries[i];
			dev = n->dev;
			vid = otto_vlan_l3_vid(ctrl->priv, dev);
			if (vid < 0)
				goto release;
			parent = otto_l3_synth_neigh_parent(ctrl, n);
			if (!parent)
				goto release;
			if (type == ROUTE_TYPE_IP4UC)
				ipv6_addr_set_v4mapped(*(__be32 *)n->primary_key, &gw);
			else
				gw = *(struct in6_addr *)n->primary_key;
			list_for_each_entry(r, &ctrl->synth_routes, synth_list)
				if (r->attr.type == type && r->gw_ifindex == dev->ifindex &&
				    ipv6_addr_equal(&r->gw_ip, &gw))
					goto release;
			read_lock_bh(&n->lock);
			valid = !n->dead && (n->nud_state & NUD_VALID) &&
				is_valid_ether_addr(n->ha);
			mac = ether_addr_to_u64(n->ha);
			read_unlock_bh(&n->lock);
			if (!valid)
				goto release;
			r = otto_l3_route_alloc(ctrl, &gw, ROUTE_HOST);
			if (!r)
				goto release;
			r->parent = parent;
			r->synth_slot = -1;
			list_add_tail(&r->synth_list, &ctrl->synth_routes);
			r->dst_ip = be32_to_cpu(gw.s6_addr32[3]);
			r->dst_ip6 = gw;
			r->prefix_len = type == ROUTE_TYPE_IP4UC ? 32 : 128;
			r->tb_id = RT_TABLE_MAIN;
			r->fib_type = RTN_UNICAST;
			r->gw_ifindex = dev->ifindex;
			r->gw_port = otto_l3_port_dev_find(dev, ctrl);
			r->nh.rvid = vid;
			r->attr.type = type;
			r->attr.action = ROUTE_ACT_TRAP2CPU;
			r->nh.if_id = otto_l3_alloc_egress_intf(ctrl,
								ether_addr_to_u64(dev->dev_addr),
								r->nh.rvid, ROUTE_MTU_ID);
			if (r->nh.if_id < 0) {
				otto_l3_route_free(ctrl, r);
				goto release;
			}
			otto_l3_route_update_hw(ctrl, r, mac);
			if (r->synth_slot < 0)
				otto_l3_route_teardown(ctrl, r);
release:
			neigh_release(n);
		}
	}
	kfree(snapshot.entries);
}

static void otto_l3_synth_request(struct otto_l3_ctrl *ctrl)
{
	if (READ_ONCE(ctrl->synth_running))
		mod_delayed_work(system_long_wq, &ctrl->synth_work, 0);
}

static void otto_l3_synth_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(to_delayed_work(work), struct otto_l3_ctrl,
						 synth_work);

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	if (ctrl->synth_running) {
		otto_l3_synth_sync(ctrl);
		if (ctrl->synthesize && ctrl->route_offload)
			queue_delayed_work(system_long_wq, &ctrl->synth_work, 5 * HZ);
	}
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

static int otto_l3_fib_check_v4(struct otto_l3_ctrl *ctrl,
				struct fib_entry_notifier_info *info,
				enum fib_event_type event)
{
	struct net_device *ndev = fib_info_nh(info->fi, 0)->fib_nh_dev;
	int vlan = is_vlan_dev(ndev) ? vlan_dev_vlan_id(ndev) : 0;
	struct fib_nh *nh = fib_info_nh(info->fi, 0);
	char gw_message[32] = "";

	if (nh->fib_nh_gw4)
		snprintf(gw_message, sizeof(gw_message), "via %pI4 ", &nh->fib_nh_gw4);

	dev_dbg(ctrl->dev, "%s IPv4 route %pI4/%d %s(VLAN %d, MAC %pM)\n",
		event == FIB_EVENT_ENTRY_ADD ? "add" : "delete",
		&info->dst, info->dst_len, gw_message, vlan, ndev->dev_addr);

	if ((info->type == RTN_BROADCAST) || ipv4_is_loopback(info->dst) || !info->dst) {
		dev_dbg(ctrl->dev, "skip loopback/broadcast addresses and default routes\n");
		return -EINVAL;
	}

	return 0;
}

/* A route this driver leaves out still has to keep a shorter prefix in
 * hardware from forwarding its traffic, so it gets an entry that traps: a /32
 * in the host table where there is one, anything else a row of its own. The
 * default route gets none, since its row would match every destination; what
 * nothing else matches reaches the CPU through the catch-all row, or on
 * RTL839x as a frame addressed to the switch. Returns the trapping route.
 */
static struct otto_l3_route *otto_l3_fib_trap_v4(struct otto_l3_ctrl *ctrl,
						 struct fib_entry_notifier_info *info)
{
	struct otto_l3_route *route;
	struct in6_addr gw;

	if (!info->dst_len)
		return NULL;

	ipv6_addr_set_v4mapped(0, &gw);
	route = otto_l3_route_alloc(ctrl, &gw,
				    info->dst_len == 32 && ctrl->cfg->host_route_write ?
				    ROUTE_HOST : ROUTE_PREFIX);
	if (!route) {
		dev_err(ctrl->dev, "no row to trap %pI4/%d\n", &info->dst, info->dst_len);
		otto_l3_fib4_info_failed(ctrl, info);
		return NULL;
	}

	route->dst_ip = info->dst;
	route->prefix_len = info->dst_len;
	route->tb_id = info->tb_id;
	route->attr.type = ROUTE_TYPE_IP4UC;
	route->attr.action = ROUTE_ACT_TRAP2CPU;
	route->attr.valid = true;
	route->fi = info->fi;
	fib_info_hold(route->fi);
	route->dscp = info->dscp;
	route->fib_type = info->type;

	if (otto_l3_route_install(ctrl, route)) {
		/* Placement may already have shifted other routes. Keep its
		 * reserved row in the count until removal can close the gap.
		 */
		if (route->row < FIRST_PREFIX_ROW)
			otto_l3_route_free(ctrl, route);
		otto_l3_fib4_info_failed(ctrl, info);
		return NULL;
	}

	otto_l3_fib4_flags_set(ctrl, route, false, true, false);

	return route;
}

/* A link-scope /32 has just one ARP neighbour. Keep connected prefixes,
 * addresses of the switch and routes with their own MTU on the CPU. Only
 * the PIE families use this path, leaving the RTL930x host table alone.
 */
static __be32 otto_l3_fib_v4_nexthop(const struct otto_l3_ctrl *ctrl,
				      const struct fib_entry_notifier_info *info,
				      const struct fib_nh *nh)
{
	__be32 dst = htonl(info->dst);

	if (nh->fib_nh_gw_family || nh->fib_nh_gw4)
		return nh->fib_nh_gw4;

	if (ctrl->cfg->use_l3_tables || info->tb_id != RT_TABLE_MAIN ||
	    info->type != RTN_UNICAST || info->dst_len != 32 ||
	    info->fi->fib_scope != RT_SCOPE_LINK || info->fi->fib_mtu)
		return 0;

	if (ipv4_is_multicast(dst) || ipv4_is_lbcast(dst) ||
	    ipv4_is_loopback(dst) || ipv4_is_linklocal_169(dst))
		return 0;

	return dst;
}

static void otto_l3_route_trap_new(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	r->attr.valid = true;
	r->attr.action = ROUTE_ACT_TRAP2CPU;

	if (otto_l3_route_install(ctrl, r))
		otto_l3_fib4_flags_set(ctrl, r, false, false, true);
	else
		otto_l3_fib4_flags_set(ctrl, r, false, true, false);
}

static int otto_l3_fib_add_v4(struct otto_l3_ctrl *ctrl, struct fib_entry_notifier_info *info)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct otto_l3_route *route;
	struct net_device *ndev;
	struct in6_addr gw;
	struct fib_nh *nh;
	int port, vlan;

	/* A route through a nexthop object has no nexthop array to read, a
	 * blackhole, unreachable or prohibit route has no device behind its
	 * nexthop, a route with a lightweight tunnel (seg6, MPLS) needs the
	 * CPU to encapsulate what the hardware would forward bare, a multipath
	 * route would be forwarded through its first next hop alone, and a route
	 * for one DSCP value would carry every other value too, since the entry
	 * matches on the destination only. None is offloaded, but any can
	 * replace a route that is.
	 */
	if (info->fi->nh || !fib_info_nh(info->fi, 0)->fib_nh_dev ||
	    fib_info_nh(info->fi, 0)->fib_nh_lws || fib_info_num_path(info->fi) > 1 ||
	    info->dscp) {
		dev_dbg(ctrl->dev,
			"route not offloaded: no device, nexthop object, tunnel, ECMP or DSCP\n");
		route = otto_l3_route_find(ctrl, info->tb_id, ROUTE_TYPE_IP4UC, info->dst,
					   NULL, info->dst_len);
		if (route) {
			route->replaced = true;
			otto_l3_route_teardown(ctrl, route);
		}
		otto_l3_fib_trap_v4(ctrl, info);
		return 0;
	}

	nh = fib_info_nh(info->fi, 0);
	ndev = nh->fib_nh_dev;
	vlan = otto_vlan_l3_vid(ctrl->priv, ndev);

	if (otto_l3_fib_check_v4(ctrl, info, FIB_EVENT_ENTRY_ADD))
		return 0;

	/* Every add that reaches the driver arrives as a replace, so a route
	 * for this destination may already be programmed. Take it out first,
	 * before anything can turn the new one down: deleting the programmed
	 * route arrives as a replace too, carrying its successor.
	 */
	route = otto_l3_route_find(ctrl, info->tb_id, ROUTE_TYPE_IP4UC, info->dst, NULL,
				   info->dst_len);
	if (route) {
		dev_dbg(ctrl->dev, "replacing route %pI4/%d, id %d\n",
			&info->dst, info->dst_len, route->id);
		/* A route to the same destination takes the entry over: a
		 * main /32 kept out of it stays out while it changes hands
		 */
		route->replaced = true;
		otto_l3_route_teardown(ctrl, route);
	}

	/* A route through a device outside the switch is the CPU's, and so is
	 * an address of the box on such a device. Neither is a failure:
	 * otto_l3_fib_trap_v4() gives the destination a row that traps, so the
	 * CPU gets the traffic. An address put straight on a port rather than
	 * on a bridge over it looks like this, which every boot does before the
	 * bridge exists.
	 */
	port = otto_l3_port_dev_lower_find(ndev, ctrl);
	if (port < 0) {
		dev_dbg(ctrl->dev, "no switch port under %s, trapping instead\n",
			ndev->name);
		route = otto_l3_fib_trap_v4(ctrl, info);
		if (route)
			route->waits_for_dev = true;
		return -ENODEV;
	}

	/* A device whose frames the switch forwards in no VID of its own */
	if (vlan < 0) {
		dev_dbg(ctrl->dev, "no VID to route through %s in, trapping instead\n",
			ndev->name);
		route = otto_l3_fib_trap_v4(ctrl, info);
		if (route)
			route->waits_for_dev = true;
		return -EOPNOTSUPP;
	}

	/* Allocate route or host-route entry (if hardware supports this) */
	ipv6_addr_set_v4mapped(nh->fib_nh_gw4, &gw);
	route = otto_l3_route_alloc(ctrl, &gw,
				    info->dst_len == 32 && ctrl->cfg->host_route_write ?
				    ROUTE_HOST : ROUTE_PREFIX);

	if (route)
		dev_dbg(ctrl->dev, "route allocated for gw %pI4\n", &nh->fib_nh_gw4);
	else {
		dev_err(ctrl->dev, "could not allocate a route for gw %pI4\n",
			&nh->fib_nh_gw4);
		otto_l3_fib4_info_failed(ctrl, info);
		return -ENOSPC;
	}

	route->dst_ip = info->dst;
	route->prefix_len = info->dst_len;
	route->tb_id = info->tb_id;
	route->attr.type = ROUTE_TYPE_IP4UC;
	route->fi = info->fi;
	fib_info_hold(route->fi);
	route->dscp = info->dscp;
	route->fib_type = info->type;
	route->nh.rvid = vlan;
	route->gw_ifindex = ndev->ifindex;
	route->gw_port = otto_l3_port_dev_find(ndev, ctrl);

	if (ctrl->cfg->smac_per_route) {
		route->switch_mac = ether_addr_to_u64(ndev->dev_addr);
		route->switch_mac_id = otto_l3_switch_mac_get(ctrl, route->switch_mac);
		if (route->switch_mac_id < 0)
			otto_l3_switch_mac_missing(ctrl, ndev->dev_addr,
						   "%pI4/%d stays in software\n",
						   &info->dst, info->dst_len);
	}

	if (ctrl->cfg->set_router_mac) {
		u64 mac = ether_addr_to_u64(ndev->dev_addr);

		dev_dbg(ctrl->dev, "Local route and router MAC %pM\n", ndev->dev_addr);
		if (otto_l3_router_mac_get(ctrl, ndev))
			goto out_free_rt;

		/* vid = 0: Do not care about VID */
		route->nh.if_id = otto_l3_alloc_egress_intf(ctrl, mac, vlan, ROUTE_MTU_ID);
		if (route->nh.if_id < 0)
			goto out_free_rmac;

		if (!nh->fib_nh_gw4 && route->is_host_route) {
			route->nh.mac = mac;
			route->nh.port = priv->r->port_ignore;
			route->attr.valid = true;
			route->attr.action = ROUTE_ACT_TRAP2CPU;
			route->attr.type = ROUTE_TYPE_IP4UC;

			if (otto_l3_route_install(ctrl, route))
				goto out_free_rt;

			otto_l3_fib4_flags_set(ctrl, route, false, true, false);
		}
	}

	/* Until the gateway answers, or for good where there is none, a shorter
	 * prefix in hardware would forward this destination. The route takes
	 * its entry now, trapping to the CPU, and otto_l3_route_update_hw()
	 * turns it into a forwarding one once the gateway resolves. The next
	 * hop index stays zero until then, as on any entry that only traps.
	 */
	if (nh->fib_nh_gw4 || !route->is_host_route) {
		otto_l3_route_trap_new(ctrl, route);
		/* A failed PIE placement owns no row. Do not consume a
		 * software route ID or resolve its gateway while full.
		 */
		if (ctrl->cfg->fib_guard && route->row < FIRST_PREFIX_ROW)
			goto out_free_rt;
	}

	/* Publish a direct neighbour only after the trap is in place.
	 * A failed placement or write must not let an ARP notification
	 * turn this route into a forwarding entry.
	 */
	if (!nh->fib_nh_gw4 && route->row >= FIRST_PREFIX_ROW && !route->row_reserved)
		route->gw_ip.s6_addr32[3] = otto_l3_fib_v4_nexthop(ctrl, info, nh);

	if (route->gw_ip.s6_addr32[3])
		otto_l3_port_gw_resolve(ctrl, route, ndev, &arp_tbl, &route->gw_ip);

	return 0;

out_free_rmac:
out_free_rt:
	otto_l3_route_put_intf(ctrl, route);
	otto_l3_switch_mac_put(ctrl, route->switch_mac_id);
	otto_l3_route_free(ctrl, route);
	otto_l3_fib4_info_failed(ctrl, info);
	return 0;
}

/* A delete can free a prefix row or withdraw a prefix that never got
 * one. Report either case so the worker can retry a full table, but
 * leave ignored routes and rows still in use out of the retry path.
 */
static bool otto_l3_fib_del_v4(struct otto_l3_ctrl *ctrl,
			       struct fib_entry_notifier_info *info)
{
	struct otto_l3_route *route;
	struct in6_addr gw;
	struct fib_nh *nh;

	/* A route through a nexthop object, without a device, with a
	 * lightweight tunnel, with several paths or for one DSCP value holds at
	 * most a trap entry
	 */
	if (info->fi->nh || !fib_info_nh(info->fi, 0)->fib_nh_dev ||
	    fib_info_nh(info->fi, 0)->fib_nh_lws || fib_info_num_path(info->fi) > 1 ||
	    info->dscp) {
		route = otto_l3_route_find(ctrl, info->tb_id, ROUTE_TYPE_IP4UC, info->dst,
					   NULL, info->dst_len);
		if (!route)
			return ctrl->prefix_full & FIB_GUARD_V4;
		otto_l3_route_teardown(ctrl, route);
		return true;
	}

	nh = fib_info_nh(info->fi, 0);

	if (otto_l3_fib_check_v4(ctrl, info, FIB_EVENT_ENTRY_DEL))
		return false;

	/* The entry that traps for a route left out carries no gateway,
	 * whatever gateway the route itself names
	 */
	route = otto_l3_route_find(ctrl, info->tb_id, ROUTE_TYPE_IP4UC, info->dst, NULL,
				   info->dst_len);
	if (route && !route->gw_ip.s6_addr32[3]) {
		otto_l3_route_teardown(ctrl, route);
		return true;
	}

	ipv6_addr_set_v4mapped(otto_l3_fib_v4_nexthop(ctrl, info, nh), &gw);

	if (!route || !ipv6_addr_equal(&route->gw_ip, &gw)) {
		dev_err(ctrl->dev, "no route %pI4/%d via %pI4\n",
			&info->dst, info->dst_len, &gw.s6_addr32[3]);
		return !route && (ctrl->prefix_full & FIB_GUARD_V4);
	}

	/* A direct /32 keeps the same next hop when it moves to another
	 * device. Ignore a late delete for the old device.
	 */
	if (!nh->fib_nh_gw_family && route->gw_ifindex != nh->fib_nh_dev->ifindex) {
		dev_dbg(ctrl->dev, "ignoring stale delete for %pI4/%d on ifindex %d\n",
			&info->dst, info->dst_len, nh->fib_nh_dev->ifindex);
		return false;
	}

	dev_dbg(ctrl->dev, "found a route with id %d, nh-id %d\n",
		route->id, route->nh.id);

	otto_l3_route_teardown(ctrl, route);

	return true;
}

/* Call after excluding nexthop objects. A directly connected host has
 * exactly one neighbour to resolve, the destination itself. A connected
 * prefix cannot be represented by a single hardware next hop.
 */
static const struct in6_addr *otto_l3_fib_v6_nexthop(const struct fib6_info *rt)
{
	const struct in6_addr *dst = &rt->fib6_dst.addr;

	if (rt->fib6_nh->fib_nh_gw_family == AF_INET6)
		return &rt->fib6_nh->fib_nh_gw6;

	if (!rt->fib6_nh->fib_nh_gw_family && rt->fib6_dst.plen == 128 &&
	    ipv6_addr_type(dst) == IPV6_ADDR_UNICAST)
		return dst;

	return NULL;
}

/* A route that carries a nexthop object keeps its next hop elsewhere, and its
 * next hop array is not allocated behind it at all, so nothing that reads
 * one may run before the object itself has been ruled out.
 *
 * The members are the ones the notifier counted. The route's own sibling
 * count is read later, and a member deleted in between has had it cleared,
 * so it would pass for a route of its own.
 */
static int otto_l3_fib_check_v6(struct otto_l3_ctrl *ctrl, struct fib6_info *rt,
				unsigned int members)
{
	dev_dbg(ctrl->dev, "IPv6 route %pI6c/%d, type %d, flags %x, members %u\n",
		&rt->fib6_dst.addr, rt->fib6_dst.plen, rt->fib6_type,
		rt->fib6_flags, members);

	if (rt->nh)
		return -EOPNOTSUPP;

	if (rt->fib6_src.plen || members > 1)
		return -EOPNOTSUPP;

	if (rt->fib6_type != RTN_UNICAST || rt->fib6_flags & RTF_REJECT)
		return -EOPNOTSUPP;

	/* Linux enforces a locked route MTU when forwarding IPv6. Trap
	 * the route so the kernel can send ICMPv6 Packet Too Big.
	 */
	if (fib6_metric_locked(rt, RTAX_MTU))
		return -EOPNOTSUPP;

	/* Routers advertise these, and the kernel picks among them at lookup
	 * time, with no event when its pick changes
	 */
	if (rt->fib6_flags & RTF_ADDRCONF)
		return -EOPNOTSUPP;

	/* A row for the default route matches every destination no more
	 * specific row holds, and the destinations this driver leaves out are
	 * exactly the ones it does not know what to do with - a prefix that is
	 * on-link somewhere else among them. Sending those to the gateway is
	 * worse than trapping them, which is what the catch-all row does with
	 * them.
	 */
	if (ipv6_addr_any(&rt->fib6_dst.addr) || ipv6_addr_loopback(&rt->fib6_dst.addr))
		return -EOPNOTSUPP;

	if (!otto_l3_fib_v6_nexthop(rt))
		return -EOPNOTSUPP;

	/* The hardware would forward bare what the tunnel has to encapsulate */
	if (rt->fib6_nh->fib_nh_lws)
		return -EOPNOTSUPP;

	return 0;
}

/* An address of the switch itself has no gateway to resolve, and the hardware
 * keeps no notion of its own addresses: the router MAC table it terminates on
 * carries no IP at all. Without a row that traps them, packets to one of those
 * addresses are looked up as routes, miss, and are dropped - which is what the
 * IPUC_ROUTING_LOOKUP_MISS drop counter counts. The IPv4 path writes the same
 * kind of entry, into the host route table.
 *
 * An address the box holds on several devices at once - the link-local of a
 * bridge is also the link-local of its VLAN interfaces and of the conduit -
 * reaches the driver once, for whichever of them the kernel made the leaf of
 * that destination. That device is not necessarily one of ours, so which
 * device holds an address says nothing about whether it has to be trapped:
 * every address of the box does, and each costs an entry, which on RTL930x
 * is three rows.
 */
static int otto_l3_fib_trap_v6(struct otto_l3_ctrl *ctrl, struct fib6_info *rt,
			       unsigned int members)
{
	struct net_device *ndev = rt->nh ? NULL : rt->fib6_nh->fib_nh_dev;
	struct otto_l3_route *route;
	int err;

	/* While a copy of the address remains the kernel replaces the entry
	 * rather than deleting it, so a row already trapping here is the row
	 * this event asks for. Any other row for the destination belongs to
	 * the route this one replaces: an address of the switch arrives before
	 * the replace path in otto_l3_fib_add_v6() has taken that out.
	 */
	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (route && ipv6_addr_any(&route->gw_ip)) {
		route->members = members;
		goto router_mac;
	}
	if (route)
		otto_l3_route_teardown(ctrl, route);

	route = otto_l3_route_alloc(ctrl, &in6addr_any, ROUTE_PREFIX);
	if (!route) {
		dev_err(ctrl->dev, "no row to trap %pI6c/%d\n",
			&rt->fib6_dst.addr, rt->fib6_dst.plen);
		return -ENOSPC;
	}

	route->dst_ip6 = rt->fib6_dst.addr;
	route->prefix_len = rt->fib6_dst.plen;
	route->tb_id = rt->fib6_table->tb6_id;
	route->attr.type = ROUTE_TYPE_IP6UC;
	route->attr.action = ROUTE_ACT_TRAP2CPU;
	route->attr.valid = true;
	route->members = members;

	if (ctrl->cfg->use_l3_tables && ndev && !rt->nh && members == 1 &&
	    rt->fib6_type == RTN_UNICAST && !rt->fib6_src.plen &&
	    !rt->fib6_nh->fib_nh_gw_family && !rt->fib6_nh->fib_nh_lws &&
	    rt->fib6_dst.plen > 0 && rt->fib6_dst.plen < 128) {
		/* Whether the device has a switch port and a VID can change
		 * later, so the scan for hosts checks that.
		 */
		route->f6i = rt;
		fib6_info_hold(rt);
		route->gw_ifindex = ndev->ifindex;
	}

	/* An address or an on-link prefix on one of our devices holds the
	 * switch MAC entry of that device, as on IPv4. An IPv6-only device with
	 * a MAC of its own may have no other route to take one, and frames to
	 * that MAC would miss the trap rules, which match on the switch's MACs.
	 */
	if (ctrl->cfg->smac_per_route && ndev && !rt->fib6_nh->fib_nh_gw_family &&
	    otto_l3_port_dev_lower_find(ndev, ctrl) >= 0) {
		route->gw_ifindex = ndev->ifindex;
		route->switch_mac = ether_addr_to_u64(ndev->dev_addr);
		route->switch_mac_id = otto_l3_switch_mac_get(ctrl, route->switch_mac);
		if (route->switch_mac_id < 0)
			otto_l3_switch_mac_missing(ctrl, ndev->dev_addr,
						   "%pI6c/%d stays in software\n",
						   &rt->fib6_dst.addr, rt->fib6_dst.plen);
	}

	/* The next hop index stays zero, which is what the hardware reads as
	 * "no next hop" on a route that only traps.
	 */
	err = otto_l3_route_install(ctrl, route);
	if (err) {
		otto_l3_route_teardown(ctrl, route);
		return err;
	}
	dev_dbg(ctrl->dev, "%pI6c/%d trapped at row %d\n",
		&rt->fib6_dst.addr, rt->fib6_dst.plen, route->row);

router_mac:
	/* Connected prefixes and local addresses may be the only routes on an
	 * IPv6-only interface: defaults and RA gateways are not offloaded.
	 * Register its routing endpoint only after the trap is installed,
	 * including when this route already traps. The MAC follows receiving
	 * devices, independently of route lifetime. Without it the switch does
	 * not route what arrives on this device, but the trap is still needed
	 * for what arrives on any other router MAC, so keep it on failure.
	 */
	if (ctrl->cfg->set_router_mac && ndev && !rt->fib6_nh->fib_nh_gw_family &&
	    otto_l3_port_dev_lower_find(ndev, ctrl) >= 0 &&
	    otto_l3_router_mac_get(ctrl, ndev))
		dev_warn(ctrl->dev, "no router MAC for %s, the switch does not route what arrives on it\n",
			 ndev->name);

	return 0;
}

static bool otto_l3_route_has_srcs(struct otto_l3_route *r);

/* A row that traps for a single FIB entry holds it and reports rt_trap on it,
 * as on IPv4, and clears the flag when it goes. One that stands for several
 * entries, the members of a multipath route or source-specific routes,
 * reports on none: it holds none of them, so it could not clear the flag.
 */
static void otto_l3_trap6_report(struct otto_l3_ctrl *ctrl, struct fib6_info *rt)
{
	struct otto_l3_route *r;
	bool one;

	r = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
			       0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (!r || !ipv6_addr_any(&r->gw_ip))
		return;

	one = r->members == 1 && !otto_l3_route_has_srcs(r);
	if (!one || r->f6i != rt)
		otto_l3_fib6_put(r);
	if (!one)
		return;

	if (!r->f6i) {
		fib6_info_hold(rt);
		r->f6i = rt;
	}
	otto_l3_fib6_flags_report(ctrl, r);
}

static int otto_l3_fib_add_v6_local(struct otto_l3_ctrl *ctrl, struct fib6_info *rt)
{
	int err;

	if (rt->nh || ipv6_addr_loopback(&rt->fib6_dst.addr))
		return 0;

	err = otto_l3_fib_trap_v6(ctrl, rt, 1);
	if (!err)
		otto_l3_trap6_report(ctrl, rt);

	return err;
}

static bool otto_l3_fib_del_v6_local(struct otto_l3_ctrl *ctrl, struct fib6_info *rt)
{
	struct otto_l3_route *route;

	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (!route)
		return !rt->nh && !ipv6_addr_loopback(&rt->fib6_dst.addr) &&
		       (ctrl->prefix_full & FIB_GUARD_V6);

	otto_l3_route_teardown(ctrl, route);

	return true;
}

static struct otto_l3_route_src *otto_l3_route_src_find(struct otto_l3_route *r,
							 const struct rt6key *src)
{
	struct otto_l3_route_src *s;

	list_for_each_entry(s, &r->srcs, list)
		if (s->plen == src->plen && ipv6_addr_equal(&s->addr, &src->addr))
			return s;

	return NULL;
}

/* A source that could not be tracked is still a route the row stands for */
static bool otto_l3_route_has_srcs(struct otto_l3_route *r)
{
	return !list_empty(&r->srcs) || r->srcs_incomplete;
}

/* A source-specific route matches only the packets from its source, and the
 * hardware matches on the destination alone, so the destination traps for as
 * long as one of them remains. The trap row counts the members of each source
 * apart, and those of the route without a source in its own members: each
 * delete names one source, and only empties its own count.
 */
static int otto_l3_fib_add_v6_src(struct otto_l3_ctrl *ctrl, struct fib6_info *rt,
				  unsigned int members)
{
	struct otto_l3_route_src *s;
	struct otto_l3_route *route;
	unsigned int plain = 0;
	int err;

	if (!rt->fib6_dst.plen || rt->fib6_type == RTN_MULTICAST)
		return 0;

	/* A row that forwards here is the route without a source, which the
	 * trap row stands for from now on
	 */
	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (route && !ipv6_addr_any(&route->gw_ip)) {
		dev_info(ctrl->dev, "route %pI6c/%d is no longer offloaded\n",
			 &rt->fib6_dst.addr, rt->fib6_dst.plen);
		otto_l3_route_teardown(ctrl, route);
		route = NULL;
		plain = 1;
	}

	if (!route) {
		err = otto_l3_fib_trap_v6(ctrl, rt, plain);
		if (err)
			return err;
		route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
					   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
		if (!route)
			return -ENOENT;
	}

	/* The row stands for more than the one entry it may hold */
	otto_l3_fib6_put(route);

	s = otto_l3_route_src_find(route, &rt->fib6_src);
	if (!s) {
		s = kzalloc(sizeof(*s), GFP_KERNEL);
		if (!s) {
			/* The row keeps trapping whatever the list says; a replay
			 * builds the list again
			 */
			route->srcs_incomplete = true;
			dev_err(ctrl->dev, "%pI6c/%d from %pI6c/%d: no memory to track the source\n",
				&rt->fib6_dst.addr, rt->fib6_dst.plen,
				&rt->fib6_src.addr, rt->fib6_src.plen);
			otto_l3_resync_request(ctrl, 0);
			return -ENOMEM;
		}
		s->addr = rt->fib6_src.addr;
		s->plen = rt->fib6_src.plen;
		list_add_tail(&s->list, &route->srcs);
	}
	s->members = members;

	return 0;
}

static bool otto_l3_fib_del_v6_src(struct otto_l3_ctrl *ctrl, struct fib6_info *rt,
				   unsigned int members)
{
	struct otto_l3_route_src *s;
	struct otto_l3_route *route;

	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (!route)
		return rt->fib6_type != RTN_MULTICAST && (ctrl->prefix_full & FIB_GUARD_V6);
	if (!ipv6_addr_any(&route->gw_ip))
		return false;

	s = otto_l3_route_src_find(route, &rt->fib6_src);
	if (!s)
		return false;

	if (s->members > members) {
		s->members -= members;
		return false;
	}

	list_del(&s->list);
	kfree(s);

	if (otto_l3_route_has_srcs(route) || route->members)
		return false;

	otto_l3_route_teardown(ctrl, route);
	return true;
}

/* A destination with no row of its own misses the route lookup, and the miss
 * is a drop the hardware gives no way to change: the Realtek GPL SDK carries a
 * lookup miss action in the multicast route controls and in neither of the
 * unicast ones (rtk_longan_regField_list.c, L3_IP6MC_ROUTE_CTRL against
 * L3_IP6UC_ROUTE_CTRL). The router MAC matches on any port and any VLAN, so
 * that drop takes every IP frame addressed to the switch whose destination
 * this driver did not program, including on-link prefixes too broad to
 * resolve to a single neighbour.
 *
 * One row below the whole block catches them and hands them to the CPU, which
 * is what the box does with the offload off. It forwards nothing, so it needs
 * no next hop: index zero is what the hardware reads as "no next hop" on a
 * route that only traps. The block is ordered longest prefix first and the
 * hardware answers with the lowest matching row, so a destination that has a
 * row of its own is answered by that row and never reaches this one.
 *
 * It is not a route the kernel knows about: table id zero is not a table the
 * kernel hands out, so no FIB event finds it and takes it away.
 */
static int otto_l3_add_catch_all(struct otto_l3_ctrl *ctrl, u8 type)
{
	struct otto_l3_route *route;
	int err;

	route = otto_l3_route_alloc(ctrl, &in6addr_any, ROUTE_PREFIX);
	if (!route)
		return -ENOSPC;

	route->attr.type = type;
	route->attr.action = ROUTE_ACT_TRAP2CPU;
	route->attr.valid = true;

	route->row = otto_l3_route_place(ctrl, route);
	if (route->row < FIRST_PREFIX_ROW) {
		otto_l3_route_teardown(ctrl, route);
		return -ENOSPC;
	}

	err = ctrl->cfg->route_write(ctrl, route->row, route);
	if (err) {
		otto_l3_route_teardown(ctrl, route);
		return err;
	}

	return 0;
}

static int otto_l3_fib_add_v6(struct otto_l3_ctrl *ctrl, struct fib6_entry_notifier_info *info,
			      unsigned int members)
{
	bool dropped = false, waits = false;
	struct fib6_info *rt = info->rt;
	struct otto_l3_route *route;
	const struct in6_addr *gw;
	struct net_device *ndev;
	int vlan, port, err;

	/* The kernel joins the subnet-router anycast address of every prefix
	 * shorter than a /127 and names its route RTN_ANYCAST, so that one is
	 * an address of the switch as much as the RTN_LOCAL ones are.
	 */
	if (rt->fib6_type == RTN_LOCAL || rt->fib6_type == RTN_ANYCAST)
		return otto_l3_fib_add_v6_local(ctrl, rt);

	if (rt->fib6_src.plen)
		return otto_l3_fib_add_v6_src(ctrl, rt, members);

	/* Every add that reaches the driver arrives as a replace, and a replace
	 * is the only word the kernel sends when the route that was programmed
	 * for this destination goes away. Take that one out before deciding
	 * anything about the one replacing it, or a route this driver will not
	 * take keeps the old row forwarding. A row that also stands for
	 * source-specific routes stays, and traps for this one too.
	 */
	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (route && otto_l3_route_has_srcs(route)) {
		route->members = members;
		return 0;
	}
	if (route) {
		dropped = !ipv6_addr_any(&route->gw_ip);
		otto_l3_route_teardown(ctrl, route);
	}

	if (otto_l3_fib_check_v6(ctrl, rt, members))
		goto not_offloaded;

	gw = otto_l3_fib_v6_nexthop(rt);
	ndev = rt->fib6_nh->fib_nh_dev;

	/* Without a switch port or a VID under its device a route waits for
	 * them in a row that traps
	 */
	waits = true;
	port = otto_l3_port_dev_lower_find(ndev, ctrl);
	if (port < 0)
		goto not_offloaded;

	vlan = otto_vlan_l3_vid(ctrl->priv, ndev);
	if (vlan < 0)
		goto not_offloaded;
	waits = false;

	route = otto_l3_route_alloc(ctrl, gw, ROUTE_PREFIX);
	if (!route) {
		dev_err(ctrl->dev, "could not allocate a route for gw %pI6c\n", gw);
		fib6_info_hw_flags_set(&init_net, rt, false, false, true);
		return -ENOSPC;
	}

	route->dst_ip6 = rt->fib6_dst.addr;
	route->prefix_len = rt->fib6_dst.plen;
	route->tb_id = rt->fib6_table->tb6_id;
	route->attr.type = ROUTE_TYPE_IP6UC;
	route->nh.rvid = vlan;
	route->gw_ifindex = ndev->ifindex;
	route->gw_port = otto_l3_port_dev_find(ndev, ctrl);

	if (ctrl->cfg->smac_per_route) {
		route->switch_mac = ether_addr_to_u64(ndev->dev_addr);
		route->switch_mac_id = otto_l3_switch_mac_get(ctrl, route->switch_mac);
		if (route->switch_mac_id < 0)
			otto_l3_switch_mac_missing(ctrl, ndev->dev_addr,
						   "%pI6c/%d stays in software\n",
						   &rt->fib6_dst.addr, rt->fib6_dst.plen);
	}

	if (ctrl->cfg->set_router_mac) {
		u64 mac = ether_addr_to_u64(ndev->dev_addr);

		if (otto_l3_router_mac_get(ctrl, ndev))
			goto out_trap;

		route->nh.if_id = otto_l3_alloc_egress_intf(ctrl, mac, vlan, ROUTE_MTU_ID);
		if (route->nh.if_id < 0)
			goto out_trap;
	}

	/* Until the gateway answers, a shorter prefix in hardware would still
	 * forward this destination. The route takes its row now, trapping to
	 * the CPU, which resolves the gateway. otto_l3_port_gw_resolve() for a
	 * gateway already resolved, otherwise otto_l3_nexthop_update() once it
	 * answers, turns the row into a forwarding one and reports the offload.
	 * The next hop index stays zero until then, as on any row that traps.
	 */
	route->attr.action = ROUTE_ACT_TRAP2CPU;
	route->attr.valid = true;
	err = otto_l3_route_install(ctrl, route);
	if (err) {
		otto_l3_route_teardown(ctrl, route);
		fib6_info_hw_flags_set(&init_net, rt, false, false, true);
		return err;
	}

	route->f6i = rt;
	fib6_info_hold(rt);
	fib6_info_hw_flags_set(&init_net, rt, false, true, false);
	otto_l3_port_gw_resolve(ctrl, route, ndev, &nd_tbl, gw);

	return 0;

out_trap:
	/* A trap needs neither a router MAC nor an egress interface. Release
	 * the unfinished route before allocating the trap in its place.
	 */
	otto_l3_route_teardown(ctrl, route);
not_offloaded:
	/* A replace is also how the kernel says a programmed route is gone, so
	 * this is where a destination stops being forwarded by hardware.
	 */
	if (dropped)
		dev_info(ctrl->dev, "route %pI6c/%d is no longer offloaded\n",
			 &rt->fib6_dst.addr, rt->fib6_dst.plen);

	/* A shorter prefix in hardware would still match this destination and
	 * forward it, whatever this route says - a blackhole or a gateway
	 * the switch cannot reach. A row of its own traps it to the CPU, which
	 * routes it as the kernel does. The default route gets none: that row
	 * would match every destination.
	 */
	if (!rt->fib6_dst.plen || rt->fib6_type == RTN_MULTICAST)
		return 0;

	err = otto_l3_fib_trap_v6(ctrl, rt, members);
	if (err) {
		if (members == 1)
			fib6_info_hw_flags_set(&init_net, rt, false, false, true);
		return err;
	}

	otto_l3_trap6_report(ctrl, rt);
	if (!waits || members != 1)
		return 0;

	/* The row holds the FIB entry now, to offer the route again */
	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (route && route->f6i == rt)
		route->waits_for_dev = true;

	return 0;
}

static bool otto_l3_fib_del_v6(struct otto_l3_ctrl *ctrl,
			       struct fib6_entry_notifier_info *info,
			       unsigned int members)
{
	struct fib6_info *rt = info->rt;
	struct otto_l3_route *route;
	const struct in6_addr *gw;

	if (rt->fib6_type == RTN_LOCAL || rt->fib6_type == RTN_ANYCAST)
		return otto_l3_fib_del_v6_local(ctrl, rt);

	if (rt->fib6_src.plen)
		return otto_l3_fib_del_v6_src(ctrl, rt, members);

	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);

	if (!route)
		return rt->fib6_type != RTN_MULTICAST && (ctrl->prefix_full & FIB_GUARD_V6);

	/* A route left out of the offload holds at most the row trapping it.
	 * A multipath route keeps that row until its last member is gone: a
	 * delete names only the members that leave. The row stays while it
	 * also stands for source-specific routes.
	 */
	if (ipv6_addr_any(&route->gw_ip)) {
		if (route->members > members) {
			route->members -= members;
			return false;
		}
		if (otto_l3_route_has_srcs(route)) {
			route->members = 0;
			return false;
		}
		otto_l3_route_teardown(ctrl, route);
		return true;
	}

	if (otto_l3_fib_check_v6(ctrl, rt, members))
		return false;

	/* A delete arrives with the sibling count already cleared. Match the
	 * next hop. For direct host routes this is always the destination,
	 * so check the output device too.
	 */
	gw = otto_l3_fib_v6_nexthop(rt);
	if (!ipv6_addr_equal(&route->gw_ip, gw) ||
	    (!rt->fib6_nh->fib_nh_gw_family &&
	     route->gw_ifindex != rt->fib6_nh->fib_nh_dev->ifindex)) {
		/* Most IPv6 routes are never offloaded, so this is the ordinary
		 * case rather than a failure.
		 */
		dev_dbg(ctrl->dev, "no route %pI6c/%d via %pI6c\n",
			&rt->fib6_dst.addr, rt->fib6_dst.plen, gw);
		return false;
	}

	otto_l3_route_teardown(ctrl, route);
	return true;
}

/* A dscp selector the rule was given explicitly, 0 included, is kept in the
 * family's own part of the rule, which only the family's callbacks see; its
 * fill callback reports one as FRA_DSCP. A rule that cannot be read out counts
 * as having one.
 */
static bool otto_l3_rule_dscp(struct fib_rules_ops *ops, struct fib_rule *rule)
{
	struct fib_rule_hdr *frh;
	struct sk_buff *skb;
	bool dscp = true;

	skb = alloc_skb(sizeof(*frh) + ops->nlmsg_payload(rule), GFP_KERNEL);
	if (!skb)
		return true;

	frh = skb_put_zero(skb, sizeof(*frh));
	if (!ops->fill(rule, skb, frh))
		dscp = nla_find((struct nlattr *)(frh + 1), skb->len - sizeof(*frh), FRA_DSCP);

	consume_skb(skb);

	return dscp;
}

static bool otto_l3_rule_default(struct fib_rules_ops *ops, struct fib_rule *rule,
				 int family)
{
	bool def = false;

	/* The kernel's own test leaves the protocol and the mark mask out */
	if (rule->ip_proto || rule->mark_mask)
		return false;
#if IS_ENABLED(CONFIG_IP_MULTIPLE_TABLES)
	if (family == AF_INET)
		def = fib4_rule_default(rule);
#endif
#if IS_REACHABLE(CONFIG_IPV6) && IS_ENABLED(CONFIG_IPV6_MULTIPLE_TABLES)
	if (family == AF_INET6)
		def = fib6_rule_default(rule);
#endif
	return def && !otto_l3_rule_dscp(ops, rule);
}

/* The switch looks a destination up in one table, so it forwards the way the
 * kernel does only while the kernel's lookup for a forwarded packet is the
 * local table, then main. A rule ahead of main may send the packet elsewhere,
 * and so does a main rule that is missing or takes only some packets. A rule
 * after main only sees what main has no route for, and no row forwards that
 * either. A rule that only matches what the switch sends itself never sees a
 * forwarded packet.
 */
static bool otto_l3_rules_allow(int family)
{
	struct fib_rules_ops *ops = NULL;
	struct fib_rule *rule;
	bool main_seen = false;
	u32 main_pref = 0;

#if IS_ENABLED(CONFIG_IP_MULTIPLE_TABLES)
	if (family == AF_INET)
		ops = init_net.ipv4.rules_ops;
#endif
#if IS_REACHABLE(CONFIG_IPV6) && IS_ENABLED(CONFIG_IPV6_MULTIPLE_TABLES)
	if (family == AF_INET6)
		ops = init_net.ipv6.fib6_rules_ops;
#endif
	/* Without policy routing the lookup is local, then main */
	if (!ops)
		return true;

	/* Sorted by priority, and changed only under rtnl, which is held */
	list_for_each_entry(rule, &ops->rules_list, list) {
		if (main_seen) {
			if (rule->pref == main_pref)
				return false;
			break;
		}

		if (otto_l3_rule_default(ops, rule, family)) {
			if (rule->table == RT_TABLE_MAIN) {
				main_seen = true;
				main_pref = rule->pref;
			} else if (rule->table != RT_TABLE_LOCAL) {
				return false;
			}
			continue;
		}

		if (rule->iifindex == LOOPBACK_IFINDEX && !(rule->flags & FIB_RULE_INVERT))
			continue;

		return false;
	}

	return main_seen;
}

static void otto_l3_fwd_report(struct otto_l3_ctrl *ctrl, int family)
{
	bool v6 = family == AF_INET6;
	bool rules = v6 ? ctrl->v6_rules_off : ctrl->v4_rules_off;
	bool sysctl = v6 ? ctrl->v6_sysctl_off : ctrl->v4_sysctl_off;
	const char *fam = v6 ? "IPv6" : "IPv4";

	if (!(v6 ? ctrl->v6_fwd_off : ctrl->v4_fwd_off))
		dev_info(ctrl->dev, "Realtek Otto %s routing offload activated\n", fam);
	else if (rules && sysctl)
		dev_info(ctrl->dev,
			 "Realtek Otto %s routing offload deactivated (policy rules, forwarding sysctls)\n",
			 fam);
	else
		dev_info(ctrl->dev, "Realtek Otto %s routing offload deactivated (%s)\n", fam,
			 rules ? "policy rules" : "forwarding sysctls");
}

/* Forwarding of @family stays in software while the policy rules or the
 * forwarding sysctls say so. When that changes, the forwarding rows of the
 * family turn into traps, or back. Called with rtnl and resource_lock held.
 */
static void otto_l3_fwd_apply(struct otto_l3_ctrl *ctrl, int family)
{
	u8 type = family == AF_INET6 ? ROUTE_TYPE_IP6UC : ROUTE_TYPE_IP4UC;
	bool *off = family == AF_INET6 ? &ctrl->v6_fwd_off : &ctrl->v4_fwd_off;
	struct neigh_table *tbl = &arp_tbl;
	struct otto_l3_route *r;
	struct net_device *dev;
	bool want;

	if (family == AF_INET6)
		want = ctrl->v6_rules_off || ctrl->v6_sysctl_off;
	else
		want = ctrl->v4_rules_off || ctrl->v4_sysctl_off;
	if (want == *off)
		return;

	*off = want;

	if (family == AF_INET6) {
		if (!IS_REACHABLE(CONFIG_IPV6))
			return;
		tbl = &nd_tbl;
	}
	if (ctrl->fwd_reported)
		otto_l3_fwd_report(ctrl, family);

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->attr.type != type || !r->tb_id)
			continue;

		if (*off) {
			if (r->attr.action != ROUTE_ACT_FORWARD || otto_l3_row_frozen(ctrl, r))
				continue;
			if (otto_l3_route_trap(ctrl, r))
				continue;
			otto_l3_fib4_trap_report(ctrl, r);
			if (IS_REACHABLE(CONFIG_IPV6) && r->f6i && r->row >= FIRST_PREFIX_ROW)
				fib6_info_hw_flags_set(&init_net, r->f6i, false, true, false);
			continue;
		}

		/* Back to forwarding the way a neighbour update brings a route
		 * back: through the gateway, if it still answers
		 */
		if (ipv6_addr_any(&r->gw_ip) ||
		    (type == ROUTE_TYPE_IP4UC && !r->gw_ip.s6_addr32[3]))
			continue;
		dev = __dev_get_by_index(&init_net, r->gw_ifindex);
		if (dev)
			otto_l3_port_gw_resolve(ctrl, r, dev, tbl, &r->gw_ip);
	}
}

static void otto_l3_rules_check(struct otto_l3_ctrl *ctrl, int family)
{
	bool *rules_off = family == AF_INET6 ? &ctrl->v6_rules_off : &ctrl->v4_rules_off;

	if (otto_l3_rules_allow(family) != *rules_off)
		return;

	*rules_off = !*rules_off;
	dev_dbg(ctrl->dev, "%s policy rules %s routing offload\n",
		family == AF_INET6 ? "IPv6" : "IPv4", *rules_off ? "block" : "allow");
	otto_l3_fwd_apply(ctrl, family);
}

/* Runs after the FIB notifier's replay on the ordered workqueue, so the
 * policy rules it brings are in by then
 */
static void otto_l3_fwd_report_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(work, struct otto_l3_ctrl, fwd_report_work);

	mutex_lock(&ctrl->resource_lock);
	otto_l3_fwd_report(ctrl, AF_INET);
	if (IS_REACHABLE(CONFIG_IPV6))
		otto_l3_fwd_report(ctrl, AF_INET6);
	ctrl->fwd_reported = true;
	mutex_unlock(&ctrl->resource_lock);
}

/* A device the switch may route packets from, as the kernel sees them come
 * in: a switch port, or a device on top of one, whose packets no bridge or
 * LAG takes over. Called with rtnl held.
 */
static bool otto_l3_fwd_ingress(struct otto_l3_ctrl *ctrl, struct net_device *dev)
{
	if (netif_is_bridge_port(dev) || netif_is_lag_port(dev))
		return false;

	return otto_dsa_port_from_netdev(dev, ctrl->priv) >= 0 ||
	       otto_l3_port_dev_lower_find(dev, ctrl) >= 0;
}

static void otto_l3_sysctl_set(struct otto_l3_ctrl *ctrl, int family, struct net_device *dev,
			       const char *why)
{
	bool *sysctl_off = family == AF_INET6 ? &ctrl->v6_sysctl_off : &ctrl->v4_sysctl_off;
	const char *fam = family == AF_INET6 ? "IPv6" : "IPv4";

	if (!!dev == *sysctl_off)
		return;

	*sysctl_off = !!dev;
	if (dev)
		dev_dbg(ctrl->dev, "%s forwarding sysctls block routing offload: %s %s\n", fam,
			dev->name, why);
	else
		dev_dbg(ctrl->dev, "%s forwarding sysctls allow routing offload\n", fam);
	otto_l3_fwd_apply(ctrl, family);
}

/* The kernel forwards an IPv4 packet only if the device it came in on has an
 * in_device with forwarding on (net.ipv4.ip_forward sets it on all of them).
 * It drops any IPv6 packet from a device without an inet6_dev or with IPv6
 * disabled, and forwards one only if net.ipv6.conf.all.forwarding is on, or
 * force_forwarding on the device it came in on. The switch's rules cannot
 * tell those devices apart, so it forwards a family only while the kernel
 * would forward from every device the switch may route from. Called with
 * rtnl and resource_lock held.
 */
static void otto_l3_sysctl_check(struct otto_l3_ctrl *ctrl)
{
	struct net_device *dev, *v4_dev = NULL, *v6_dev = NULL;
	const char *v4_why = NULL, *v6_why = NULL;
#if IS_REACHABLE(CONFIG_IPV6)
	bool v6_all = READ_ONCE(init_net.ipv6.devconf_all->forwarding);
#endif

	for_each_netdev(&init_net, dev) {
		struct in_device *in_dev;

		if (v4_dev && (v6_dev || !IS_REACHABLE(CONFIG_IPV6)))
			break;
		if (!otto_l3_fwd_ingress(ctrl, dev))
			continue;

		in_dev = __in_dev_get_rtnl(dev);
		if (!v4_dev && !in_dev) {
			v4_dev = dev;
			v4_why = "has no in_device";
		} else if (!v4_dev && !IN_DEV_FORWARD(in_dev)) {
			v4_dev = dev;
			v4_why = "has forwarding 0";
		}
#if IS_REACHABLE(CONFIG_IPV6)
		if (!v6_dev) {
			struct inet6_dev *idev = __in6_dev_get(dev);

			if (!idev) {
				v6_dev = dev;
				v6_why = "has no inet6_dev";
			} else if (READ_ONCE(idev->cnf.disable_ipv6)) {
				v6_dev = dev;
				v6_why = "has IPv6 disabled";
			} else if (!v6_all && !READ_ONCE(idev->cnf.force_forwarding)) {
				v6_dev = dev;
				v6_why = "has no force_forwarding and all.forwarding is 0";
			}
		}
#endif
	}

	otto_l3_sysctl_set(ctrl, AF_INET, v4_dev, v4_why);
	otto_l3_sysctl_set(ctrl, AF_INET6, v6_dev, v6_why);
}

#define OTTO_L3_NETCONF_BUDGET	1024	/* receives per run of fwd_work */

static void otto_l3_fwd_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(work, struct otto_l3_ctrl, fwd_work);
	struct kvec vec;
	struct msghdr msg;
	char buf[NLMSG_HDRLEN];
	bool changed = false;
	int err, i;

	/* Only that something changed matters, not what. Empty the queue before
	 * looking, so a change after the look queues the work again; the
	 * receive also clears the congestion that an overflow left behind.
	 */
	for (i = 0; i < OTTO_L3_NETCONF_BUDGET; i++) {
		memset(&msg, 0, sizeof(msg));
		vec.iov_base = buf;
		vec.iov_len = sizeof(buf);
		err = kernel_recvmsg(ctrl->netconf_sock, &msg, &vec, 1, sizeof(buf),
				     MSG_DONTWAIT | MSG_TRUNC);
		if (err < 0 && err != -ENOBUFS)
			break;
		changed = true;
	}
	/* Messages left behind would keep a congested socket refusing new ones */
	if (i == OTTO_L3_NETCONF_BUDGET)
		queue_work(ctrl->priv->wq, &ctrl->fwd_work);

	/* Outside resource_lock: the flow controller takes it inside its own */
	if (changed)
		otto_flow_flush_sysctl(ctrl->priv);

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	otto_l3_sysctl_check(ctrl);
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

static void otto_l3_netconf_data_ready(struct sock *sk)
{
	struct otto_l3_ctrl *ctrl = sk->sk_user_data;

	queue_work(ctrl->priv->wq, &ctrl->fwd_work);
}

/* No notifier tells the kernel's own code of a forwarding sysctl changing,
 * only an RTM_NEWNETCONF to netlink listeners, sent under rtnl. Listen to
 * those.
 */
static int otto_l3_netconf_open(struct otto_l3_ctrl *ctrl)
{
	struct sockaddr_nl snl = {
		.nl_family = AF_NETLINK,
		.nl_groups = BIT(RTNLGRP_IPV4_NETCONF - 1) | BIT(RTNLGRP_IPV6_NETCONF - 1),
	};
	struct socket *sock;
	int err;

	err = sock_create_kern(&init_net, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, &sock);
	if (err)
		return err;

	/* Before the bind, which starts the messages. A message that cannot be
	 * cloned for this socket comes only as sk_error_report: netlink_overrun()
	 * sets ENOBUFS and marks the socket congested, which refuses every later
	 * message until a receive empties the queue, so queue the work for that
	 * too.
	 */
	write_lock_bh(&sock->sk->sk_callback_lock);
	sock->sk->sk_user_data = ctrl;
	sock->sk->sk_data_ready = otto_l3_netconf_data_ready;
	sock->sk->sk_error_report = otto_l3_netconf_data_ready;
	write_unlock_bh(&sock->sk->sk_callback_lock);

	err = kernel_bind(sock, (struct sockaddr *)&snl, sizeof(snl));
	if (err) {
		sock_release(sock);
		return err;
	}

	ctrl->netconf_sock = sock;
	return 0;
}

/* The release takes the socket out of the groups once no broadcast is
 * delivering to it, so nothing queues the work after it.
 */
static void otto_l3_netconf_close(struct otto_l3_ctrl *ctrl)
{
	if (!ctrl->netconf_sock)
		return;

	sock_release(ctrl->netconf_sock);
	ctrl->netconf_sock = NULL;
}

#if IS_REACHABLE(CONFIG_IPV6)
/* A change of disable_ipv6 reaches neither netconf nor the netdevice
 * notifier: dev_disable_change() calls addrconf_notify() directly. Turning
 * IPv6 off removes the device's addresses, turning it on adds its link-local
 * one, so look again when an address comes or goes. Atomic context.
 */
static int otto_l3_inet6addr_notifier(struct notifier_block *nb, unsigned long event,
				      void *ptr)
{
	struct otto_l3_ctrl *ctrl = container_of(nb, struct otto_l3_ctrl, inet6addr_nb);
	struct inet6_ifaddr *ifa = ptr;

	if (!net_eq(dev_net(ifa->idev->dev), &init_net))
		return NOTIFY_DONE;

	if (event == NETDEV_UP || event == NETDEV_DOWN)
		queue_work(ctrl->priv->wq, &ctrl->fwd_work);

	return NOTIFY_DONE;
}
#endif

/* A main route inside a local prefix that came or went decides again whether
 * it forwards, the way the policy rules bring a route back: through its
 * gateway, if it still answers.
 */
static void otto_l3_local_prefix_check(struct otto_l3_ctrl *ctrl, struct fib_notifier_info *info)
{
	struct neigh_table *tbl = &arp_tbl;
	struct fib_entry_notifier_info *fen;
	struct otto_l3_route *r;
	struct net_device *dev;
	struct fib6_info *rt;
	int len, host = 32;
	u32 tb_id;

	if (info->family == AF_INET) {
		fen = container_of(info, struct fib_entry_notifier_info, info);
		tb_id = fen->tb_id;
		len = fen->dst_len;
	} else {
		if (!IS_REACHABLE(CONFIG_IPV6))
			return;
		rt = container_of(info, struct fib6_entry_notifier_info, info)->rt;
		tb_id = rt->fib6_table->tb6_id;
		len = rt->fib6_dst.plen;
		host = 128;
		tbl = &nd_tbl;
	}

	if (tb_id != RT_TABLE_LOCAL || len >= host)
		return;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (!otto_l3_route_inside(r, info) || ipv6_addr_any(&r->gw_ip) ||
		    (r->attr.type == ROUTE_TYPE_IP4UC && !r->gw_ip.s6_addr32[3]))
			continue;
		dev = __dev_get_by_index(&init_net, r->gw_ifindex);
		if (dev)
			otto_l3_port_gw_resolve(ctrl, r, dev, tbl, &r->gw_ip);
	}
}

/* A delete in either family can free a shared row. A delete in the
 * affected family can also withdraw the missing prefix itself without
 * freeing a row. Coalesce a burst into one delayed dump. The dump only
 * adds routes, so another full table cannot start a retry loop.
 */
static void otto_l3_prefix_deleted(struct otto_l3_ctrl *ctrl, u8 type)
{
	if (!ctrl->prefix_full || ctrl->prefix_rows_stale)
		return;

	if (!(ctrl->prefix_full & otto_l3_guard_bit(type)) &&
	    otto_l3_prefix_rows(ctrl, ROUTE_TYPE_IP4UC, 0) +
	    otto_l3_prefix_rows(ctrl, ROUTE_TYPE_IP6UC, 0) >=
	    ctrl->cfg->prefix_rows - FIRST_PREFIX_ROW)
		return;

	/* A live delete can follow the dump onto the queue before the
	 * worker drains it. This is a capacity change, not a lost event.
	 */
	if (ctrl->replaying)
		ctrl->prefix_changed = true;
	else
		otto_l3_resync_request(ctrl, HZ);
}

static void otto_l3_fib_event_work_do(struct work_struct *work)
{
	struct otto_l3_fib_event_work *fib_work =
		container_of(work, struct otto_l3_fib_event_work, work);
	struct otto_l3_ctrl *ctrl = fib_work->ctrl;
	struct fib_rule *rule;
	int err;

	/* Protect internal structures from changes */
	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	err = otto_l3_synth_purge(ctrl, NULL);
	if (err) {
		/* Replaying the FIB retries withdrawal before a real /32 can
		 * take over a slot still owned by a synthesized host.
		 */
		otto_l3_resync_request(ctrl, 0);
		if (fib_work->event == FIB_EVENT_RULE_ADD || fib_work->event == FIB_EVENT_RULE_DEL)
			fib_rule_put(fib_work->fr_info.rule);
		else
			fib_info_put(fib_work->fen_info.fi);
		goto unlock;
	}
	dev_dbg(ctrl->dev, "doing work, event %ld\n", fib_work->event);
	switch (fib_work->event) {
	case FIB_EVENT_ENTRY_ADD:
	case FIB_EVENT_ENTRY_REPLACE:
	case FIB_EVENT_ENTRY_APPEND:
		err = otto_l3_fib_add_v4(ctrl, &fib_work->fen_info);
		/* A route the driver will not take is not a failure, and it
		 * says so with -ENODEV or -EOPNOTSUPP: the destination gets a
		 * row that traps and the CPU routes it. Anything else means
		 * the hardware would not take what the driver did want.
		 */
		if (err && err != -ENODEV && err != -EOPNOTSUPP)
			dev_err(ctrl->dev, "fib_add() failed: %d\n", err);
		else if (err)
			dev_dbg(ctrl->dev, "route left to the CPU: %d\n", err);

		otto_l3_local_prefix_check(ctrl, &fib_work->fen_info.info);
		fib_info_put(fib_work->fen_info.fi);
		break;
	case FIB_EVENT_ENTRY_DEL:
		if (otto_l3_fib_del_v4(ctrl, &fib_work->fen_info) && fib_work->fen_info.dst_len)
			otto_l3_prefix_deleted(ctrl, ROUTE_TYPE_IP4UC);

		otto_l3_local_prefix_check(ctrl, &fib_work->fen_info.info);
		fib_info_put(fib_work->fen_info.fi);
		break;
	case FIB_EVENT_RULE_ADD:
	case FIB_EVENT_RULE_DEL:
		rule = fib_work->fr_info.rule;
		otto_l3_rules_check(ctrl, fib_work->fr_info.info.family);
		fib_rule_put(rule);
		break;
	}
unlock:
	otto_l3_synth_request(ctrl);
	otto_l3_lookup_finish(ctrl, fib_work);
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
	kfree(fib_work);
}

static void otto_l3_fib6_event_work_do(struct work_struct *work)
{
	struct otto_l3_fib_event_work *fib_work =
		container_of(work, struct otto_l3_fib_event_work, work);
	struct otto_l3_ctrl *ctrl = fib_work->ctrl;
	int err = 0;

	/* Protect internal structures from changes */
	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	err = otto_l3_synth_purge(ctrl, NULL);
	if (err) {
		otto_l3_resync_request(ctrl, 0);
		goto unlock;
	}
	switch (fib_work->event) {
	case FIB_EVENT_ENTRY_REPLACE:
	case FIB_EVENT_ENTRY_APPEND:
		err = otto_l3_fib_add_v6(ctrl, &fib_work->fen6_info, fib_work->members);
		otto_l3_local_prefix_check(ctrl, &fib_work->fen6_info.info);
		break;
	case FIB_EVENT_ENTRY_DEL:
		if (otto_l3_fib_del_v6(ctrl, &fib_work->fen6_info, fib_work->members) &&
		    fib_work->fen6_info.rt->fib6_dst.plen)
			otto_l3_prefix_deleted(ctrl, ROUTE_TYPE_IP6UC);
		otto_l3_local_prefix_check(ctrl, &fib_work->fen6_info.info);
		break;
	}
unlock:
	otto_l3_synth_request(ctrl);
	if (err) {
		otto_l3_fib_failed(ctrl, ROUTE_TYPE_IP6UC);
		dev_err_ratelimited(ctrl->dev, "FIB6 event %ld failed: %d\n",
				    fib_work->event, err);
	}
	otto_l3_lookup_finish(ctrl, fib_work);
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();

	fib6_info_release(fib_work->fen6_info.rt);
	kfree(fib_work);
}


/* The switch has a single routing table. A route from any table but these two
 * would be written to it as if the kernel looked it up for every packet.
 */
static bool otto_l3_fib_table_ok(struct otto_l3_ctrl *ctrl, unsigned long event, u32 tb_id)
{
	if (tb_id == RT_TABLE_MAIN || tb_id == RT_TABLE_LOCAL)
		return true;

	if (event != FIB_EVENT_ENTRY_DEL)
		dev_warn_ratelimited(ctrl->dev, "routes in table %u are not offloaded\n", tb_id);

	return false;
}

/* Called with rcu_read_lock() */
static int otto_l3_fib_notifier(struct notifier_block *this, unsigned long event, void *ptr)
{
	struct otto_l3_ctrl *ctrl = container_of(this, struct otto_l3_ctrl, fib_nb);
	struct otto_dsa_priv *priv = ctrl->priv;
	struct otto_l3_fib_event_work *fib_work;
	struct fib_notifier_info *info = ptr;

	if (info->family != AF_INET && info->family != AF_INET6)
		return NOTIFY_DONE;

	/* ignore FIB events for HW with missing L3 offloading implementation */
	if (!ctrl->cfg->setup)
		return NOTIFY_DONE;

	fib_work = kzalloc(sizeof(*fib_work), GFP_ATOMIC);
	if (!fib_work) {
		otto_l3_lookup_lost(ctrl, info->family == AF_INET6);
		otto_l3_resync_request(ctrl, 0);
		return NOTIFY_BAD;
	}

	fib_work->ctrl = ctrl;
	fib_work->event = event;

	switch (event) {
	case FIB_EVENT_ENTRY_ADD:
	case FIB_EVENT_ENTRY_REPLACE:
	case FIB_EVENT_ENTRY_APPEND:
	case FIB_EVENT_ENTRY_DEL:
		dev_dbg(ctrl->dev, "FIB_ENTRY ADD/DEL, event %ld\n", event);
		if (info->family == AF_INET) {
			struct fib_entry_notifier_info *fen_info = ptr;

			if (!otto_l3_fib_table_ok(ctrl, event, fen_info->tb_id)) {
				kfree(fib_work);
				return NOTIFY_DONE;
			}

			if (fen_info->fi->fib_nh_is_v6) {
				NL_SET_ERR_MSG_MOD(info->extack,
						   "IPv6 gateway with IPv4 route is not supported");
				kfree(fib_work);
				return notifier_from_errno(-EINVAL);
			}

			memcpy(&fib_work->fen_info, ptr, sizeof(fib_work->fen_info));
			/* Take referece on fib_info to prevent it from being
			 * freed while work is queued. Release it afterwards.
			 */
			fib_info_hold(fib_work->fen_info.fi);
			INIT_WORK(&fib_work->work, otto_l3_fib_event_work_do);
		} else if (info->family == AF_INET6 && IS_REACHABLE(CONFIG_IPV6)) {
			struct fib6_entry_notifier_info *fen6_info = ptr;

			if (!otto_l3_fib_table_ok(ctrl, event, fen6_info->rt->fib6_table->tb6_id)) {
				kfree(fib_work);
				return NOTIFY_DONE;
			}

			memcpy(&fib_work->fen6_info, ptr, sizeof(fib_work->fen6_info));
			fib6_info_hold(fib_work->fen6_info.rt);
			INIT_WORK(&fib_work->work, otto_l3_fib6_event_work_do);

			/* An add carries the route with every sibling it has by
			 * now, which only this moment still counts: the work runs
			 * later. A delete names the members that left, already
			 * unlinked from the others.
			 */
			if (event == FIB_EVENT_ENTRY_DEL)
				fib_work->members = fib_work->fen6_info.nsiblings + 1;
			else
				fib_work->members = READ_ONCE(fib_work->fen6_info.rt->fib6_nsiblings) + 1;
		} else {
			kfree(fib_work);
			return NOTIFY_DONE;
		}
		break;

	case FIB_EVENT_RULE_ADD:
	case FIB_EVENT_RULE_DEL:
		dev_dbg(ctrl->dev, "FIB_RULE ADD/DEL, event: %ld\n", event);
		memcpy(&fib_work->fr_info, ptr, sizeof(fib_work->fr_info));
		fib_rule_get(fib_work->fr_info.rule);
		INIT_WORK(&fib_work->work, otto_l3_fib_event_work_do);
		break;
	default:
		kfree(fib_work);
		return NOTIFY_DONE;
	}

	fib_work->ipv6 = info->family == AF_INET6;
	otto_l3_lookup_hold(ctrl, fib_work->ipv6);
	queue_work(priv->wq, &fib_work->work);

	return NOTIFY_DONE;
}

static void otto_l3_net_event_work_do(struct work_struct *work)
{
	struct otto_l3_net_event_work *net_work =
		container_of(work, struct otto_l3_net_event_work, work);

	mutex_lock(&net_work->ctrl->resource_lock);
	otto_l3_nexthop_update(net_work->ctrl, net_work->type, net_work->ifindex,
			       &net_work->gw_addr, net_work->mac, net_work->valid);
	otto_l3_synth_request(net_work->ctrl);
	mutex_unlock(&net_work->ctrl->resource_lock);

	kfree(net_work);
}

/* nd_tbl exists only where IPv6 is built in, or is a module this driver
 * can reach
 */
static bool otto_l3_is_nd_tbl(const struct neigh_table *tbl)
{
	return IS_REACHABLE(CONFIG_IPV6) && tbl == &nd_tbl;
}

static int otto_l3_netevent_notifier(struct notifier_block *this, unsigned long event, void *ptr)
{
	struct otto_l3_ctrl *ctrl = container_of(this, struct otto_l3_ctrl, ne_nb);
	struct otto_dsa_priv *priv = ctrl->priv;
	struct otto_l3_net_event_work *net_work;
	struct neighbour *n = ptr;
	struct net_device *dev;
	int port;

	switch (event) {
	case NETEVENT_NEIGH_UPDATE:
		/* ignore events for HW with missing L3 offloading implementation */
		if (!ctrl->cfg->setup)
			return NOTIFY_DONE;

		if (n->tbl != &arp_tbl && !otto_l3_is_nd_tbl(n->tbl))
			return NOTIFY_DONE;

		dev = n->dev;

		/* Every route here comes from init_net, the only namespace the FIB
		 * notifier follows, and an ifindex is only unique within one
		 */
		if (!net_eq(dev_net(dev), &init_net))
			return NOTIFY_DONE;

		port = otto_l3_port_dev_lower_find(dev, ctrl);
		if (port < 0) {
			dev_dbg(ctrl->dev, "Neighbour not on a switch port, not updating\n");
			return NOTIFY_DONE;
		}

		net_work = kzalloc(sizeof(*net_work), GFP_ATOMIC);
		if (!net_work) {
			otto_l3_lookup_lost(ctrl, otto_l3_is_nd_tbl(n->tbl));
			otto_l3_resync_request(ctrl, 0);
			return NOTIFY_BAD;
		}

		INIT_WORK(&net_work->work, otto_l3_net_event_work_do);
		net_work->ctrl = ctrl;

		/* A neighbour taken out of the table is marked dead, and keeps a
		 * NUD_VALID state if it had one
		 */
		read_lock_bh(&n->lock);
		net_work->valid = (n->nud_state & NUD_VALID) && !n->dead;
		net_work->mac = ether_addr_to_u64(n->ha);
		read_unlock_bh(&n->lock);
		net_work->ifindex = dev->ifindex;
		if (n->tbl == &arp_tbl) {
			ipv6_addr_set_v4mapped(*(__be32 *)n->primary_key,
					       &net_work->gw_addr);
			net_work->type = ROUTE_TYPE_IP4UC;
		} else {
			net_work->gw_addr = *(struct in6_addr *)n->primary_key;
			net_work->type = ROUTE_TYPE_IP6UC;
		}

		dev_dbg(ctrl->dev, "updating neighbour on port %d, mac %016llx\n",
			port, net_work->mac);
		queue_work(priv->wq, &net_work->work);
		break;
	}

	return NOTIFY_DONE;
}

/* debugfs dump of the RTL930x L3 route tables (realtek_otto_l3/routes,
 * realtek_otto_l3/clear_route_hits). Requested on issue #25129; RTL930x
 * only, since the other families' L3 tables have different layouts and are
 * not decoded here.
 *
 * Both tables are reached through OTTO_REG_9300_1, the same access register
 * as every other L3 table, so only one of the two is ever held at a time
 * (otto_table_acquire() takes a mutex per register, not per table).
 *
 * Rows are decoded by otto_l3_930x_host_route_decode() and
 * otto_l3_930x_route_decode(), the decoders the route readers use.
 */

static const char * const otto_l3_930x_dump_type_name[4] = {
	"ip4uc", "ip4mc", "ip6uc", "ip6mc",
};

/* Indexed by ROUTE_ACT_*; multicast entries never reach this, so it is only
 * ever indexed with a value produced by the unicast decoders.
 */
static const char * const otto_l3_930x_dump_action_name[4] = {
	[ROUTE_ACT_FORWARD]  = "fwd",
	[ROUTE_ACT_TRAP2CPU] = "trap",
	[ROUTE_ACT_COPY2CPU] = "copy",
	[ROUTE_ACT_DROP]     = "drop",
};

/* Rows one entry of the prefix route table covers, by type: IPv4 unicast,
 * IPv4 multicast, IPv6 unicast, IPv6 multicast. The rows behind the first
 * read back as entries of their own, so anything walking the table has to
 * step over them. The multicast pair is the Realtek GPL SDK's
 * (dal_longan_l3.h: LONGAN_L3_ROUTE_IPMC_WIDTH_IPV4 and _IPV6); nothing here
 * programs a multicast entry, and the walk has to step over one it meets all
 * the same.
 */
static const u8 otto_l3_930x_prefix_widths[] = { 1, 2, V6_PREFIX_ROWS, 8 };

/* One valid entry, where it sits and the route it holds. Multicast entries
 * (type 1 and 3) only carry what word 0 says (valid, type, hence width): no
 * field position beyond that is in this driver or in the GPL SDK excerpts it
 * was written against, so decoded stays false and the dump prints '-' for
 * the rest.
 */
struct otto_l3_930x_dump_rec {
	bool is_prefix;
	bool decoded;
	u32 addr;
	u32 idx;
	u8 width;
	struct otto_l3_route rt;
};

/* Decode a host route row already fetched into @data (words 0-4 of the
 * RTL9300_TBL_L3_HOST_ROUTE_IPMC layout). Returns false if the row is not
 * valid.
 */
static bool otto_l3_930x_dump_decode_host(const u32 *data, u32 addr,
					  struct otto_l3_930x_dump_rec *rec)
{
	memset(rec, 0, sizeof(*rec));
	rec->decoded = otto_l3_930x_host_route_decode(data, &rec->rt);
	if (!rec->rt.attr.valid)
		return false;

	rec->addr = addr;
	rec->idx = (addr / 8) * 6 + (addr % 8);
	rec->width = otto_l3_930x_slot_widths[rec->rt.attr.type];
	if (rec->decoded)
		rec->rt.prefix_len = rec->rt.attr.type == ROUTE_TYPE_IP4UC ? 32 : 128;

	return true;
}

/* Decode a prefix route row already fetched into @data (words 0-10 of the
 * RTL9300_TBL_L3_PREFIX_ROUTE_IPMC layout). Returns false if not valid.
 */
static bool otto_l3_930x_dump_decode_prefix(const u32 *data, u32 addr,
					    struct otto_l3_930x_dump_rec *rec)
{
	memset(rec, 0, sizeof(*rec));
	rec->decoded = otto_l3_930x_route_decode(data, &rec->rt);
	if (!rec->rt.attr.valid)
		return false;

	rec->is_prefix = true;
	rec->addr = addr;
	rec->idx = addr;
	rec->width = otto_l3_930x_prefix_widths[rec->rt.attr.type];

	return true;
}

static const char *otto_l3_930x_dump_ttl_label(bool dec, bool chk)
{
	if (dec && chk)
		return "chk,dec";
	if (chk)
		return "chk";
	if (dec)
		return "dec";
	return "-";
}

/* Find the next hops that send their packets to the CPU. They share an access
 * register with the route tables, so read them before acquiring one of those.
 */
static void otto_l3_930x_dump_cpu_nexthops(struct otto_l3_ctrl *ctrl, unsigned long *cpu_nh)
{
	u16 dmac_idx, intf;

	for (int idx = 0; idx < MAX_ROUTES + MAX_HOST_ROUTES; idx++) {
		if (!(idx % 64))
			cond_resched();

		ctrl->cfg->get_nexthop(ctrl, idx, &dmac_idx, &intf);
		__assign_bit(idx, cpu_nh, dmac_idx == NEXTHOP_TRAP2CPU);
	}
}

static void otto_l3_930x_dump_print(struct seq_file *m, const struct otto_l3_930x_dump_rec *r,
				    const unsigned long *cpu_nh)
{
	char nh_id[8] = "-", dst_null[8] = "-", ttl[8] = "-", qos[8] = "-";
	char hash[8] = "-", slot[8] = "-", hit[8] = "-", action[8] = "-";
	char dest[INET6_ADDRSTRLEN + sizeof("/128")] = "-";

	if (!r->is_prefix) {
		snprintf(hash, sizeof(hash), "%u", (r->addr >> 3) & 0x1ff);
		snprintf(slot, sizeof(slot), "%u", r->addr & 7);
	}

	if (r->decoded) {
		const struct otto_l3_route *rt = &r->rt;

		snprintf(hit, sizeof(hit), "%d", rt->attr.hit);
		snprintf(action, sizeof(action), "%s%s",
			 otto_l3_930x_dump_action_name[rt->attr.action],
			 rt->attr.action == ROUTE_ACT_FORWARD &&
			 test_bit(rt->nh.id, cpu_nh) ? "*" : "");
		snprintf(nh_id, sizeof(nh_id), "%u", rt->nh.id);
		snprintf(dst_null, sizeof(dst_null), "%d", rt->attr.dst_null);
		snprintf(ttl, sizeof(ttl), "%s",
			 otto_l3_930x_dump_ttl_label(rt->attr.ttl_dec, rt->attr.ttl_check));
		if (rt->attr.qos_as)
			snprintf(qos, sizeof(qos), "%u", rt->attr.qos_prio);

		if (rt->attr.type == ROUTE_TYPE_IP6UC)
			snprintf(dest, sizeof(dest), "%pI6c/%d", &rt->dst_ip6, rt->prefix_len);
		else
			snprintf(dest, sizeof(dest), "%pI4/%d", &rt->dst_ip, rt->prefix_len);
	}

	seq_printf(m, "%-7s%5u 0x%04x %4s %4s %5u 1 %-6s%4s %-48s %-7s%5s %4s %-8s %s\n",
		   r->is_prefix ? "prefix" : "host", r->idx, r->addr, hash, slot, r->width,
		   otto_l3_930x_dump_type_name[r->rt.attr.type], hit, dest, action, nh_id, dst_null,
		   ttl, qos);
}

/* Sweep both tables in one call. A per-row seq_file iterator cannot do this
 * safely: seq_read_iter() advances the position past a row and then skips
 * its show() whenever the output buffer fills, which loses that row for good
 * because the position no longer identifies it. single_open() renders the
 * whole dump in one pass.
 */
/* A small readback cache avoids nesting the host and prefix table locks,
 * which share one hardware access register. Index zero terminates each list.
 */
struct otto_l3_synth_dump {
	u32 data[5];
	u32 addr, dst_ip;
	struct in6_addr dst_ip6;
	u8 type;
	u16 next;
	bool valid;
};

static int otto_l3_930x_dump_show_locked(struct seq_file *m, void *v)
{
	DECLARE_BITMAP(cpu_nh, MAX_ROUTES + MAX_HOST_ROUTES);
	struct otto_l3_ctrl *ctrl = m->private;
	struct otto_l3_930x_dump_rec rec;
	struct otto_l3_synth_dump *children = NULL;
	struct otto_l3_route *r;
	u16 *host_map = NULL, *heads = NULL;
	unsigned int count = 0, child;
	int err = 0, host_rows;
	unsigned int mc_seen = 0;
	u32 prefix_data[20];
	u32 host_data[11];
	unsigned int n, width;
	int handle;
	int rows;
	u32 addr;

	host_rows = otto_table_rows(RTL9300_TBL_L3_HOST_ROUTE_IPMC);
	if (host_rows < 0)
		return host_rows;
	list_for_each_entry(r, &ctrl->synth_routes, synth_list)
		count++;
	if (count) {
		children = kvcalloc(count + 1, sizeof(*children), GFP_KERNEL);
		host_map = kvcalloc(host_rows + MAX_ROUTES, sizeof(*host_map), GFP_KERNEL);
		if (!children || !host_map) {
			err = -ENOMEM;
			goto out;
		}
		heads = host_map + host_rows;
		child = 0;
		list_for_each_entry(r, &ctrl->synth_routes, synth_list) {
			int row = r->parent->row;
			u32 address;

			if (r->synth_slot < 0 || row < FIRST_PREFIX_ROW || row >= MAX_ROUTES)
				continue;
			address = (r->synth_slot / 6) * 8 + r->synth_slot % 6;
			if (address >= host_rows)
				continue;
			child++;
			children[child].addr = address;
			children[child].dst_ip = r->dst_ip;
			children[child].dst_ip6 = r->dst_ip6;
			children[child].type = r->attr.type;
			children[child].next = heads[row];
			heads[row] = child;
			host_map[address] = child;
		}
	}

	otto_l3_930x_dump_cpu_nexthops(ctrl, cpu_nh);

	seq_puts(m, "TABLE    IDX   ADDR HASH SLOT WIDTH V TYPE   HIT DESTINATION                                      ACTION NH_ID NULL TTL      QOS\n");

	rows = otto_table_rows(RTL9300_TBL_L3_HOST_ROUTE_IPMC);
	if (rows < 0) {
		err = rows;
		goto out;
	}

	handle = otto_table_acquire(RTL9300_TBL_L3_HOST_ROUTE_IPMC);
	if (handle < 0) {
		err = handle;
		goto out;
	}

	for (addr = 0, n = 0; addr < rows; n++) {
		if (!(n % 64))
			cond_resched();

		if ((addr & 7) >= 6) { /* unused address, no logical slot maps here */
			addr++;
			continue;
		}

		__otto_table_read(handle, addr, &host_data);
		if (!otto_l3_930x_dump_decode_host(host_data, addr, &rec)) {
			addr++;
			continue;
		}

		if (!rec.decoded)
			mc_seen++;

		child = host_map ? host_map[addr] : 0;
		if (child && rec.decoded && rec.rt.attr.type == children[child].type &&
		    (rec.rt.attr.type == ROUTE_TYPE_IP4UC ?
		     rec.rt.dst_ip == children[child].dst_ip :
		     ipv6_addr_equal(&rec.rt.dst_ip6, &children[child].dst_ip6))) {
			memcpy(children[child].data, host_data, sizeof(children[child].data));
			children[child].valid = true;
		} else {
			otto_l3_930x_dump_print(m, &rec, cpu_nh);
		}
		addr += rec.width;
	}

	otto_table_release(handle);

	rows = otto_table_rows(RTL9300_TBL_L3_PREFIX_ROUTE_IPMC);
	if (rows < 0) {
		err = rows;
		goto out;
	}

	handle = otto_table_acquire(RTL9300_TBL_L3_PREFIX_ROUTE_IPMC);
	if (handle < 0) {
		err = handle;
		goto out;
	}

	for (addr = 0, n = 0; addr < rows; n++) {
		if (!(n % 64))
			cond_resched();

		__otto_table_read(handle, addr, &prefix_data);
		if (!otto_l3_930x_dump_decode_prefix(prefix_data, addr, &rec)) {
			addr++;
			continue;
		}

		if (!rec.decoded)
			mc_seen++;

		width = rec.width;
		otto_l3_930x_dump_print(m, &rec, cpu_nh);
		if (host_map) {
			for (child = heads[addr]; child; child = children[child].next) {
				if (!children[child].valid ||
				    !otto_l3_930x_dump_decode_host(children[child].data,
							       children[child].addr, &rec))
					continue;
				seq_puts(m, "  ");
				otto_l3_930x_dump_print(m, &rec, cpu_nh);
			}
		}
		addr += width;
	}

	otto_table_release(handle);

	/* Report once per read, not once per attempt: seq_file re-runs show()
	 * on a larger buffer until the whole dump fits, and only the run that
	 * fits has not overflowed.
	 */
	if (mc_seen && !seq_has_overflowed(m))
		dev_notice(ctrl->dev,
			   "routes: %u multicast entries printed as type only, field layout not implemented\n",
			   mc_seen);

out:
	kvfree(host_map);
	kvfree(children);
	return err;
}

static int otto_l3_930x_dump_show(struct seq_file *m, void *v)
{
	struct otto_l3_ctrl *ctrl = m->private;
	int err;

	mutex_lock(&ctrl->resource_lock);
	err = otto_l3_930x_dump_show_locked(m, v);
	mutex_unlock(&ctrl->resource_lock);
	return err;
}

static int otto_l3_930x_route_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, otto_l3_930x_dump_show, inode->i_private);
}

static const struct file_operations otto_l3_930x_route_fops = {
	.owner   = THIS_MODULE,
	.open    = otto_l3_930x_route_open,
	.read    = seq_read,
	.llseek  = seq_lseek,
	.release = single_release,
};

/* The chain a routed packet follows once the route table has matched. The next
 * hop names both halves of what the packet becomes: a DMAC entry in the L2
 * table, which carries the destination MAC and the port it leaves by, and an
 * egress interface, which carries the VLAN it is sent into and the source MAC
 * it is sent with. A route that matches and still does not forward is broken at
 * one of these, and none of it can be read back anywhere else.
 */
static int otto_l3_930x_nexthop_show(struct seq_file *m, void *v)
{
	struct otto_l3_ctrl *ctrl = m->private;
	struct otto_dsa_priv *priv = ctrl->priv;
	int rows;

	seq_puts(m,
		 "NH_ID DMAC_IDX INTF  VID SMAC              V NH STATIC TRK PORT MAC               RVID NH_RID\n");

	rows = otto_table_rows(RTL9300_TBL_L3_NEXTHOP);
	if (rows < 0)
		return rows;

	for (int idx = 0; idx < rows; idx++) {
		struct otto_l2_entry e = {};
		struct otto_l3_intf egr = {};
		u16 dmac_idx, intf;
		u8 smac[ETH_ALEN];
		u64 sa;

		if (!(idx % 64))
			cond_resched();

		ctrl->cfg->get_nexthop(ctrl, idx, &dmac_idx, &intf);
		if (!dmac_idx && !intf)
			continue;

		ctrl->cfg->get_egress_intf(ctrl, intf, &egr);
		if (ctrl->cfg->get_smac(ctrl, egr.smac_idx, &sa)) {
			seq_printf(m, "%5d %8d %4d %4d %17s", idx, dmac_idx, intf, egr.vid, "-");
		} else {
			u64_to_ether_addr(sa, smac);
			seq_printf(m, "%5d %8d %4d %4d %pM", idx, dmac_idx, intf, egr.vid, smac);
		}

		/* The field also carries the three values that name an action
		 * instead of an entry, and they are all above the table.
		 */
		if (dmac_idx >= priv->l2_rows) {
			seq_printf(m, " %s\n",
				   dmac_idx == 0x7fff ? "drop" :
				   dmac_idx == 0x7ffe ? "trap to CPU" :
				   dmac_idx == 0x7ffd ? "trap to master CPU" :
				   "out of the L2 table");
			continue;
		}

		otto_l2_read(priv, dmac_idx, &e);
		if (!e.valid) {
			seq_puts(m, " 0  -      -   -    -                 -    -      -\n");
			continue;
		}

		seq_printf(m, " %d %2d %6d %3d %4d %pM %4d %6d\n",
			   e.valid, e.next_hop, e.is_static, e.is_trunk, e.port,
			   e.mac, e.rvid, e.nh_route_id);
	}

	return 0;
}

static int otto_l3_930x_nexthop_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, otto_l3_930x_nexthop_show, inode->i_private);
}

static const struct file_operations otto_l3_930x_nexthop_fops = {
	.owner   = THIS_MODULE,
	.open    = otto_l3_930x_nexthop_open,
	.read    = seq_read,
	.llseek  = seq_lseek,
	.release = single_release,
};

/* The L3 termination endpoints: only a frame whose destination MAC matches a
 * valid entry here reaches the route tables, and the action of that entry
 * decides what becomes of it. Print every valid entry decoded and raw.
 */
static int otto_l3_930x_router_mac_dump(struct otto_l3_ctrl *ctrl, struct seq_file *s)
{
	u32 data[7];
	u8 mac[ETH_ALEN], mask[ETH_ALEN];
	int err = 0;

	seq_printf(s, "offload_suspended %u\n", ctrl->offload_suspended);
	for (int row = 0; row < MAX_ROUTER_MACS; row++) {
		err = otto_table_read(RTL9300_TBL_L3_ROUTER_MAC, row, &data);
		if (err) {
			seq_printf(s, "router_mac %d read_error %d\n", row, err);
			break;
		}
		if (!(data[0] & BIT(20)))
			continue;
		u64_to_ether_addr(((u64)(data[1] & 0xffff) << 32) | data[2], mac);
		u64_to_ether_addr(((u64)(data[4] & 0xffff) << 32) | data[5], mask);
		seq_printf(s, "router_mac %d mac %pM mask %pM action %u port_type %u ",
			   row, mac, mask, data[6] & 7, !!(data[0] & BIT(19)));
		seq_printf(s, "port %u port_type_mask %u port_mask %02x vid %u vid_mask %03x raw",
			   (data[0] >> 13) & 0x3f, !!(data[3] & BIT(19)),
			   (data[3] >> 13) & 0x3f, data[0] & 0xfff, data[3] & 0xfff);
		for (unsigned int i = 0; i < ARRAY_SIZE(data); i++)
			seq_printf(s, " %08x", data[i]);
		seq_putc(s, '\n');
	}
	return err;
}

/* Every router MAC update holds the register lock, and every mode change the
 * resource lock as well.
 */
static int otto_l3_router_mac_dump(struct otto_l3_ctrl *ctrl, struct seq_file *s)
{
	int err;

	mutex_lock(&ctrl->resource_lock);
	mutex_lock(ctrl->lock);
	err = ctrl->cfg->router_mac_dump(ctrl, s);
	mutex_unlock(ctrl->lock);
	mutex_unlock(&ctrl->resource_lock);
	return err;
}

static int otto_l3_router_mac_show(struct seq_file *m, void *v)
{
	return otto_l3_router_mac_dump(m->private, m);
}
DEFINE_SHOW_ATTRIBUTE(otto_l3_router_mac);

/* Clear the HIT bit of every valid unicast entry in the host route table by
 * read-modify-write. Read through the unicast view so the write covers the
 * entry and nothing else, the way the vendor SDK rewrites it through its own
 * typed setter. Multicast entries are left untouched: their HIT bit position
 * is not verified, and they do not fit this view anyway.
 *
 * Step by the width of the entry, not by one address: the allocator reserves
 * width consecutive slots per entry and only the first is ever written, so
 * what the others read back is not a defined entry. Decoding one and writing
 * it back would put that content into a slot reserved for a real entry.
 */
static int otto_l3_930x_clear_hit_host(unsigned int *cleared, unsigned int *skipped_mc)
{
	struct otto_l3_930x_dump_rec rec;
	u32 data[5];
	int handle;
	int rows;
	u32 addr;

	rows = otto_table_rows(RTL9300_TBL_L3_HOST_ROUTE_IPUC);
	if (rows < 0)
		return rows;

	handle = otto_table_acquire(RTL9300_TBL_L3_HOST_ROUTE_IPUC);
	if (handle < 0)
		return handle;

	for (addr = 0; addr < rows;) {
		if ((addr & 7) >= 6) {
			addr++;
			continue;
		}

		__otto_table_read(handle, addr, &data);
		if (!otto_l3_930x_dump_decode_host(data, addr, &rec)) {
			addr++;
			continue;
		}

		if (!rec.decoded) {
			(*skipped_mc)++;
		} else if (rec.rt.attr.hit) {
			data[0] &= ~BIT(20);
			__otto_table_write(handle, addr, &data);
			(*cleared)++;
		}

		addr += rec.width;
	}

	otto_table_release(handle);

	return 0;
}

/* Same as otto_l3_930x_clear_hit_host(), for the prefix route table. */
static int otto_l3_930x_clear_hit_prefix(unsigned int *cleared, unsigned int *skipped_mc)
{
	struct otto_l3_930x_dump_rec rec;
	u32 data[11];
	int handle;
	int rows;
	u32 addr;

	rows = otto_table_rows(RTL9300_TBL_L3_PREFIX_ROUTE_IPUC);
	if (rows < 0)
		return rows;

	handle = otto_table_acquire(RTL9300_TBL_L3_PREFIX_ROUTE_IPUC);
	if (handle < 0)
		return handle;

	for (addr = 0; addr < rows;) {
		__otto_table_read(handle, addr, &data);
		if (!otto_l3_930x_dump_decode_prefix(data, addr, &rec)) {
			addr++;
			continue;
		}

		if (!rec.decoded) {
			(*skipped_mc)++;
		} else if (rec.rt.attr.hit) {
			data[10] &= ~BIT(22);
			__otto_table_write(handle, addr, &data);
			(*cleared)++;
		}

		addr += rec.width;
	}

	otto_table_release(handle);

	return 0;
}

static ssize_t otto_l3_930x_clear_hit_write(struct file *filp, const char __user *buf,
					    size_t count, loff_t *ppos)
{
	struct otto_l3_ctrl *ctrl = filp->private_data;
	unsigned int cleared = 0, skipped_mc = 0;
	int err;

	if (*ppos)
		return -EINVAL;

	err = otto_l3_930x_clear_hit_host(&cleared, &skipped_mc);
	if (!err)
		err = otto_l3_930x_clear_hit_prefix(&cleared, &skipped_mc);
	if (err) {
		dev_err(ctrl->dev, "clear_route_hits: could not take the table: %d\n", err);
		return err;
	}

	dev_info(ctrl->dev, "clear_route_hits: cleared %u entries\n", cleared);
	if (skipped_mc)
		dev_notice(ctrl->dev,
			   "clear_route_hits: left %u multicast entries untouched, HIT bit position not implemented\n",
			   skipped_mc);

	return count;
}

static const struct file_operations otto_l3_930x_clear_hit_fops = {
	.owner = THIS_MODULE,
	.open  = simple_open,
	.write = otto_l3_930x_clear_hit_write,
};

/* An RTL839x routes through PIE rules: each one matches a destination prefix
 * and forwards to the L2 entry of its gateway, and that entry names the
 * ROUTING table row holding the gateway MAC. A rule that traps redirects to the
 * CPU port instead.
 */
static int otto_l3_83xx_route_show(struct seq_file *m, void *v)
{
	struct otto_l3_ctrl *ctrl = m->private;
	struct otto_dsa_priv *priv = ctrl->priv;
	int rows = PIE_L3_RULES;

	seq_puts(m,
		 " PIE DESTINATION                                      L2_IDX V NH PORT MAC               RVID ROUTE GATEWAY           MAC_ID  PACKETS NOT_FROM\n");

	/* NOT_FROM: the ingress ports a forwarding rule leaves to the trap rule after it */
	for (int idx = 0; idx < rows; idx++) {
		char dst[INET6_ADDRSTRLEN + sizeof("/128")];
		struct otto_l2_entry e = {};
		struct otto_l3_dmac dmac;
		struct pie_rule pr;
		u8 gw[ETH_ALEN];

		if (!(idx % 64))
			cond_resched();

		otto_pie_83xx_l3_rule_read(priv, idx, &pr);
		if (!pr.valid || !pr.fwd_sel || (pr.fwd_act != PIE_ACT_ROUTE_UC &&
						 pr.fwd_act != PIE_ACT_REDIRECT_TO_PORT))
			continue;

		if (pr.is_ipv6)
			snprintf(dst, sizeof(dst), "%pI6c/%d", &pr.dip6,
				 otto_l3_930x_mask6_len(&pr.dip6_m));
		else
			snprintf(dst, sizeof(dst), "%pI4/%d", &pr.dip, inet_mask_len(pr.dip_m));

		if (pr.fwd_act == PIE_ACT_REDIRECT_TO_PORT) {
			seq_printf(m, "%4d %-48s   trap", priv->pie->l3_first + idx, dst);
			seq_puts(m, " -  -    -                 -    -     -                 -      -");
			goto packets;
		}

		seq_printf(m, "%4d %-48s %6d", priv->pie->l3_first + idx, dst, pr.fwd_data);

		otto_l2_read(priv, pr.fwd_data, &e);
		if (!e.valid) {
			seq_puts(m, " 0  -    -                 -    -     -                 -      -");
		} else {
			seq_printf(m, " %d %2d %4d %pM %4d", e.valid, e.next_hop, e.port, e.mac, e.rvid);

			if (e.next_hop && ctrl->cfg->get_dmac(ctrl, e.nh_route_id, &dmac)) {
				seq_printf(m, " %5d %17s %6s", e.nh_route_id, "-", "-");
			} else if (e.next_hop) {
				u64_to_ether_addr(dmac.mac, gw);
				seq_printf(m, " %5d %pM %6d", e.nh_route_id, gw, dmac.smac_id);
			} else {
				seq_puts(m, "     -                 -      -");
			}
		}

packets:
		if (pr.log_sel)
			seq_printf(m, " %8u", priv->stats->packet_cntr_read(priv, pr.log_data));
		else
			seq_puts(m, "        -");
		seq_printf(m, " %llx\n", pr.spm_m);
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(otto_l3_83xx_route);

static void otto_l3_dbgfs_remove(void *data)
{
	debugfs_remove_recursive(data);
}

#define OTTO_L3_DBG_ROOT_DIR	"realtek_otto_l3"

/* A second switch would find the name taken and log the warning below
 * rather than share the tree, since the directory is tied to @dev's
 * devm lifetime.
 */
static struct dentry *otto_l3_dbgfs_root(struct otto_l3_ctrl *ctrl)
{
	struct device *dev = ctrl->dev;
	struct dentry *root;

	root = debugfs_create_dir(OTTO_L3_DBG_ROOT_DIR, NULL);
	if (IS_ERR(root)) {
		/* -ENODEV is a kernel built without debugfs, not a failure */
		if (PTR_ERR(root) != -ENODEV)
			dev_warn(dev, "could not create %s debugfs directory\n",
				 OTTO_L3_DBG_ROOT_DIR);
		return NULL;
	}

	if (devm_add_action_or_reset(dev, otto_l3_dbgfs_remove, root))
		return NULL;

	return root;
}

static void otto_l3_83xx_dbgfs_init(struct otto_l3_ctrl *ctrl)
{
	struct dentry *root = otto_l3_dbgfs_root(ctrl);

	if (root)
		debugfs_create_file("routes", 0400, root, ctrl, &otto_l3_83xx_route_fops);
}

static void otto_l3_930x_dbgfs_init(struct otto_l3_ctrl *ctrl)
{
	struct dentry *root = otto_l3_dbgfs_root(ctrl);

	if (!root)
		return;

	debugfs_create_file("routes", 0400, root, ctrl, &otto_l3_930x_route_fops);
	debugfs_create_file("nexthops", 0400, root, ctrl, &otto_l3_930x_nexthop_fops);
	debugfs_create_file("router_macs", 0400, root, ctrl, &otto_l3_router_mac_fops);
	debugfs_create_file("clear_route_hits", 0200, root, ctrl, &otto_l3_930x_clear_hit_fops);
}

const struct otto_l3_config otto_l3_838x_cfg = {
	.fib_lookup = otto_pie_838x_l3_lookup,
	.fib_replay = true,
	.fib_guard = otto_l3_83xx_fib_guard,
	.smac_per_route = true,
	.n_switch_macs = 1,
	.get_dmac = otto_l3_838x_get_dmac,
	.set_dmac = otto_l3_838x_set_dmac,
	.n_dmacs = 512,
	.route_rows_move = otto_l3_83xx_route_rows_move,
	.v6_slot_to_row = otto_l3_83xx_v6_slot_to_row,
	.v6_row_to_slot = otto_l3_83xx_v6_row_to_slot,
	.route_matches = otto_l3_83xx_route_matches,
	.route_write = otto_l3_83xx_route_write,
	.prefix_rows = PIE_ROUTE_ROWS,
	.excpt_ctrl = RTL838X_ROUTING_EXCPT_CTRL,
	.setup = otto_l3_83xx_setup,
	.dbgfs_init = otto_l3_83xx_dbgfs_init,
};

const struct otto_l3_config otto_l3_839x_cfg = {
	.fib_lookup = otto_pie_839x_l3_lookup,
	.fib_replay = true,
	.fib_guard = otto_l3_83xx_fib_guard,
	.smac_per_route = true,
	.n_switch_macs = MAX_SWITCH_MACS,
	.get_dmac = otto_l3_839x_get_dmac,
	.set_dmac = otto_l3_839x_set_dmac,
	.n_dmacs = MAX_DMACS,
	.get_smac = otto_l3_839x_get_smac,
	.set_smac = otto_l3_839x_set_smac,
	.route_rows_move = otto_l3_83xx_route_rows_move,
	.v6_slot_to_row = otto_l3_83xx_v6_slot_to_row,
	.v6_row_to_slot = otto_l3_83xx_v6_row_to_slot,
	.route_matches = otto_l3_83xx_route_matches,
	.route_write = otto_l3_83xx_route_write,
	.prefix_rows = PIE_ROUTE_ROWS,
	.excpt_ctrl = RTL839X_ROUTING_EXCPT_CTRL,
	.setup = otto_l3_83xx_setup,
	.dbgfs_init = otto_l3_83xx_dbgfs_init,
};

/* Router MACs have no hardware-updated fields. Compare implemented bits only:
 * key VALID/type/port/interface, MAC, their masks, and the three-bit action.
 */
static bool otto_l3_930x_mode_mac_equal(const u32 *a, const u32 *b)
{
	const u32 masks[7] = {
		GENMASK(20, 0), GENMASK(15, 0), U32_MAX, GENMASK(19, 0),
		GENMASK(15, 0), U32_MAX, RTL930X_ROUTER_MAC_ACT,
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(masks); i++)
		if ((a[i] ^ b[i]) & masks[i])
			return false;
	return true;
}

static int otto_l3_930x_mode_mac_write(int row, const u32 *words)
{
	u32 data[7], check[7];
	int err;

	memcpy(data, words, sizeof(data));
	err = otto_table_write(RTL9300_TBL_L3_ROUTER_MAC, row, &data);
	if (err)
		return err;
	err = otto_table_read(RTL9300_TBL_L3_ROUTER_MAC, row, &check);
	if (err)
		return err;
	return otto_l3_930x_mode_mac_equal(data, check) ? 0 : -EIO;
}

static int otto_l3_930x_offload_suspend(struct otto_l3_ctrl *ctrl)
{
	u32 data[7];
	int err;

	/* Snapshot every original action before changing the first entry. A
	 * failed transaction retains this snapshot for a later retry.
	 */
	if (!ctrl->offload_suspended) {
		for (int i = 0; i < MAX_ROUTER_MACS; i++) {
			err = otto_table_read(RTL9300_TBL_L3_ROUTER_MAC, i,
					      &ctrl->suspended_router_macs[i]);
			if (err)
				return err;
		}
		WRITE_ONCE(ctrl->offload_suspended, true);
	}
	for (int i = 0; i < MAX_ROUTER_MACS; i++) {
		err = otto_table_read(RTL9300_TBL_L3_ROUTER_MAC, i, &data);
		if (err)
			return err;
		if (!(data[0] & RTL930X_ROUTER_MAC_VALID))
			continue;
		data[6] = (data[6] & ~RTL930X_ROUTER_MAC_ACT) | ROUTER_MAC_ACT_TRAP2CPU;
		err = otto_l3_930x_mode_mac_write(i, data);
		if (err)
			return err;
	}
	return 0;
}

static int otto_l3_930x_offload_resume(struct otto_l3_ctrl *ctrl)
{
	u32 data[7], saved[7];
	int err;

	if (!ctrl->offload_suspended)
		return 0;
	for (int i = 0; i < MAX_ROUTER_MACS; i++) {
		err = otto_table_read(RTL9300_TBL_L3_ROUTER_MAC, i, &data);
		if (err)
			return err;
		if (!(data[0] & RTL930X_ROUTER_MAC_VALID))
			continue;
		memcpy(saved, ctrl->suspended_router_macs[i], sizeof(saved));
		/* New router MACs created while suspended are ordinary routing
		 * endpoints. Preserve a prior action only for the same entry.
		 */
		saved[6] = data[6] & ~RTL930X_ROUTER_MAC_ACT;
		data[6] &= ~RTL930X_ROUTER_MAC_ACT;
		if (otto_l3_930x_mode_mac_equal(data, saved))
			data[6] |= ctrl->suspended_router_macs[i][6] & RTL930X_ROUTER_MAC_ACT;
		err = otto_l3_930x_mode_mac_write(i, data);
		if (err)
			return err;
	}
	WRITE_ONCE(ctrl->offload_suspended, false);
	return 0;
}

const struct otto_l3_config otto_l3_930x_cfg = {
	.use_l3_tables = true,
	.fib_replay = true,
	.find_slot = otto_l3_930x_find_slot,
	.get_egress_intf = otto_l3_930x_get_egress_intf,
	.get_smac = otto_l3_930x_get_smac,
	.set_smac = otto_l3_930x_set_smac,
	.get_dmac = otto_l3_930x_get_dmac,
	.set_dmac = otto_l3_930x_set_dmac,
	.n_dmacs = MAX_DMACS,
	.set_egress_intf = otto_l3_930x_set_egress_intf,
	.host_route_write = otto_l3_930x_host_route_write,
	.get_router_mac = otto_l3_930x_get_router_mac,
	.set_router_mac = otto_l3_930x_set_router_mac,
	.get_nexthop = otto_l3_930x_get_nexthop,
	.set_nexthop = otto_l3_930x_set_nexthop,
	.route_lookup_hw = otto_l3_930x_route_lookup_hw,
	.route_rows_move = otto_l3_930x_route_rows_move,
	.v6_slot_to_row = otto_l3_930x_v6_slot_to_row,
	.v6_row_to_slot = otto_l3_930x_v6_row_to_slot,
	.route_matches = otto_l3_930x_route_matches,
	.route_write = otto_l3_930x_route_write,
	.prefix_rows = MAX_ROUTES,
	.setup = otto_l3_930x_setup,
	.dbgfs_init = otto_l3_930x_dbgfs_init,
	.router_mac_dump = otto_l3_930x_router_mac_dump,
	.offload_suspend = otto_l3_930x_offload_suspend,
	.offload_resume = otto_l3_930x_offload_resume,
	.routes_clear = otto_l3_930x_routes_clear,
	.cpu_nh_setup = otto_l3_930x_cpu_nh_setup,
	.flow_mtu_setup = otto_l3_930x_flow_mtu_setup,
};

const struct otto_l3_config otto_l3_931x_cfg = {
};

static const struct of_device_id otto_l3_of_ids[] = {
	{ .compatible = "realtek,rtl8380-switch", .data = &otto_l3_838x_cfg, },
	{ .compatible = "realtek,rtl8392-switch", .data = &otto_l3_839x_cfg, },
	{ .compatible = "realtek,rtl9301-switch", .data = &otto_l3_930x_cfg, },
	{ .compatible = "realtek,rtl9311-switch", .data = &otto_l3_931x_cfg, },
	{ /* sentinel */ }
};

/* The caller holds the flow-controller lock, keeping @priv alive */
int otto_l3_flow_dump(struct otto_dsa_priv *priv, struct seq_file *s)
{
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;

	if (!ctrl || !ctrl->cfg->router_mac_dump)
		return -EOPNOTSUPP;
	return otto_l3_router_mac_dump(ctrl, s);
}

static bool otto_l3_mode_catchalls(struct otto_l3_ctrl *ctrl)
{
	struct otto_l3_route *r;
	unsigned int found = 0;

	list_for_each_entry(r, &ctrl->routes_list, list)
		if (!r->tb_id && !r->prefix_len && r->row >= FIRST_PREFIX_ROW)
			found |= BIT(r->attr.type);
	return (found & (BIT(ROUTE_TYPE_IP4UC) | BIT(ROUTE_TYPE_IP6UC))) ==
		(BIT(ROUTE_TYPE_IP4UC) | BIT(ROUTE_TYPE_IP6UC));
}

/* Called with offload suspended, as this clears the route tables. Rebuild from
 * current route objects, not a snapshot taken at the previous mode change:
 * FIB and neighbour events keep those objects current in either mode.
 */
static int otto_l3_mode_rebuild(struct otto_l3_ctrl *ctrl)
{
	struct otto_l3_route *r;
	int err, slot;

	err = ctrl->cfg->routes_clear(ctrl);
	if (err)
		return err;
	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->is_host_route || r->row < FIRST_PREFIX_ROW)
			continue;
		err = ctrl->cfg->route_write(ctrl, r->row, r);
		if (err)
			return err;
	}
	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (!r->is_host_route || otto_l3_host_shadowed(ctrl, r))
			continue;
		slot = ctrl->cfg->find_slot(ctrl, r, false);
		/* Its bucket is full. Leave the route out, as when it is added:
		 * otto_l3_mode_report() flags it.
		 */
		if (slot == -ENOSPC)
			continue;
		if (slot < 0)
			return slot;
		err = ctrl->cfg->host_route_write(ctrl, slot, r);
		if (err)
			return err;
	}

	/* The fast age work passes over routes that do not forward in
	 * hardware. Place again, as it would, every forwarding route whose
	 * gateway entry changed while routing went through the CPU.
	 */
	if (!ctrl->route_offload)
		return 0;
	list_for_each_entry(r, &ctrl->routes_list, list)
		if (r->attr.action == ROUTE_ACT_FORWARD &&
		    !otto_fdb_nexthop_current(ctrl->priv, &r->nh))
			otto_l3_route_update_hw(ctrl, r, r->nh.mac);

	return 0;
}

static void otto_l3_mode_report(struct otto_l3_ctrl *ctrl)
{
	struct otto_l3_route *r;
	bool in_hw;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		in_hw = r->is_host_route ? !otto_l3_host_shadowed(ctrl, r) &&
			ctrl->cfg->find_slot(ctrl, r, true) >= 0 : r->row >= FIRST_PREFIX_ROW;
		r->hw_forward = in_hw && otto_l3_route_offloaded(ctrl) &&
				r->attr.action == ROUTE_ACT_FORWARD;
		if (r->attr.type == ROUTE_TYPE_IP4UC)
			otto_l3_fib4_flags_set(ctrl, r, r->hw_forward,
					    in_hw && !r->hw_forward, !in_hw);
		else if (IS_REACHABLE(CONFIG_IPV6) && r->attr.type == ROUTE_TYPE_IP6UC)
			otto_l3_fib6_flags_report(ctrl, r);
	}
}

/* Reserve the next hop that sends routed packets to the CPU, if the family uses
 * one. It must be valid before any route may name it.
 */
static int otto_l3_cpu_nh_get(struct otto_l3_ctrl *ctrl)
{
	if (!ctrl->cfg->cpu_nh_setup)
		return 0;

	set_bit(CPU_NH_ID - MAX_ROUTES, ctrl->host_route_use_bm);
	ctrl->cpu_nh_reserved = true;

	return ctrl->cfg->cpu_nh_setup(ctrl);
}

static void otto_l3_cpu_nh_put(struct otto_l3_ctrl *ctrl)
{
	if (!ctrl->cpu_nh_reserved)
		return;

	clear_bit(CPU_NH_ID - MAX_ROUTES, ctrl->host_route_use_bm);
	ctrl->cpu_nh_reserved = false;
}

/* Withdraw every flow and stop accepting new ones. Without a flow controller
 * there are none, which must not keep the routing mode from changing.
 */
static int otto_l3_flow_disable(struct otto_l3_ctrl *ctrl)
{
	int err = otto_flow_set_enabled(ctrl->priv, false);

	return err == -EOPNOTSUPP ? 0 : err;
}

/* Switch flowtable offload (enabled) and whether ordinary routes forward in
 * hardware. Called under RTNL, never under resource_lock: the flow controller
 * takes that lock while withdrawing next hops.
 */
static int otto_l3_mode_set(struct otto_l3_ctrl *ctrl, bool enabled, bool route_offload)
{
	bool previous = ctrl->fasttrack;
	bool retry;
	int err;

	ASSERT_RTNL();
	if (!ctrl->offload_suspended && previous == enabled && ctrl->route_offload == route_offload)
		return enabled ? otto_flow_set_enabled(ctrl->priv, true) :
				 otto_l3_flow_disable(ctrl);

	/* A routing mode change also withdraws active flow rules before tables
	 * are rebuilt. Accept flows again only once the new mode is in place.
	 */
	err = otto_l3_flow_disable(ctrl);
	if (!err && enabled)
		err = otto_flow_prepare(ctrl->priv);
	if (err)
		return err;

	mutex_lock(&ctrl->resource_lock);
	if (ctrl->prefix_rows_stale || !otto_l3_mode_catchalls(ctrl)) {
		err = -EAGAIN;
		goto unlock;
	}
	if ((enabled || !route_offload) && ctrl->cfg->cpu_nh_setup && !ctrl->cpu_nh_reserved &&
	    test_bit(CPU_NH_ID - MAX_ROUTES, ctrl->host_route_use_bm)) {
		err = -EBUSY;
		goto unlock;
	}
	retry = ctrl->offload_suspended;
	err = ctrl->cfg->offload_suspend(ctrl);
	if (err) {
		/* After a failed transition the tables may match neither mode:
		 * keep offload suspended. Otherwise no FIB entry has changed,
		 * so restore the old mode's forwarding where possible. If that
		 * fails too, some packets still trap: update the reported state.
		 */
		if (!retry && ctrl->cfg->offload_resume(ctrl))
			otto_l3_mode_report(ctrl);
		goto unlock;
	}
	err = otto_l3_synth_purge(ctrl, NULL);
	if (err)
		goto suspended;
	WRITE_ONCE(ctrl->fasttrack, enabled);
	WRITE_ONCE(ctrl->route_offload, route_offload);
	if (enabled || !route_offload) {
		err = otto_l3_cpu_nh_get(ctrl);
		if (err)
			goto suspended;
	}
	if (ctrl->cfg->flow_mtu_setup) {
		err = ctrl->cfg->flow_mtu_setup(ctrl, enabled);
		if (err)
			goto suspended;
	}
	err = otto_l3_mode_rebuild(ctrl);
	if (err)
		goto suspended;
	err = ctrl->cfg->offload_resume(ctrl);
	if (err) {
		/* Some packets may be routed already: trap them all again */
		ctrl->cfg->offload_suspend(ctrl);
		goto suspended;
	}
	if (!enabled && route_offload)
		otto_l3_cpu_nh_put(ctrl);
	otto_l3_mode_report(ctrl);
	goto unlock;

suspended:
	/* Everything already traps. Keep offload suspended and the CPU next hop
	 * reserved, and accept no flows, until a later write succeeds.
	 */
	WRITE_ONCE(ctrl->fasttrack, previous || enabled);
	otto_l3_mode_report(ctrl);
	dev_err(ctrl->dev, "L3 mode transition failed (%d), routing remains on CPU\n", err);
unlock:
	mutex_unlock(&ctrl->resource_lock);
	if (enabled) {
		if (err)
			otto_l3_flow_disable(ctrl);
		else
			err = otto_flow_set_enabled(ctrl->priv, true);
	}
	otto_l3_synth_request(ctrl);
	return err;
}

/* Switch whether resolved on-link neighbours get host routes. Called under
 * RTNL, never under resource_lock.
 */
static int otto_l3_synth_set(struct otto_l3_ctrl *ctrl, bool enabled)
{
	int err = 0;

	mutex_lock(&ctrl->resource_lock);
	if (!enabled)
		err = otto_l3_synth_purge(ctrl, NULL);
	if (!err) {
		WRITE_ONCE(ctrl->synthesize, enabled);
		otto_l3_synth_sync(ctrl);
	}
	mutex_unlock(&ctrl->resource_lock);
	otto_l3_synth_request(ctrl);

	return err;
}

enum otto_l3_devlink_param_id {
	OTTO_L3_DEVLINK_PARAM_ID_BASE = DEVLINK_PARAM_GENERIC_ID_MAX,
	OTTO_L3_DEVLINK_PARAM_ID_ROUTE_OFFLOAD,
	OTTO_L3_DEVLINK_PARAM_ID_HOST_SYNTHESIS,
	OTTO_L3_DEVLINK_PARAM_ID_FLOW_OFFLOAD,
};

static const struct devlink_param otto_l3_devlink_params[] = {
	DSA_DEVLINK_PARAM_DRIVER(OTTO_L3_DEVLINK_PARAM_ID_ROUTE_OFFLOAD,
				 "l3_route_offload", DEVLINK_PARAM_TYPE_BOOL,
				 BIT(DEVLINK_PARAM_CMODE_RUNTIME)),
	DSA_DEVLINK_PARAM_DRIVER(OTTO_L3_DEVLINK_PARAM_ID_HOST_SYNTHESIS,
				 "l3_host_synthesis", DEVLINK_PARAM_TYPE_BOOL,
				 BIT(DEVLINK_PARAM_CMODE_RUNTIME)),
	DSA_DEVLINK_PARAM_DRIVER(OTTO_L3_DEVLINK_PARAM_ID_FLOW_OFFLOAD,
				 "l3_flow_offload", DEVLINK_PARAM_TYPE_BOOL,
				 BIT(DEVLINK_PARAM_CMODE_RUNTIME)),
};

int otto_l3_devlink_param_get(struct dsa_switch *ds, u32 id, struct devlink_param_gset_ctx *ctx)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;

	switch (id) {
	case OTTO_L3_DEVLINK_PARAM_ID_ROUTE_OFFLOAD:
		ctx->val.vbool = otto_l3_route_offloaded(ctrl);
		return 0;
	case OTTO_L3_DEVLINK_PARAM_ID_HOST_SYNTHESIS:
		ctx->val.vbool = READ_ONCE(ctrl->synthesize);
		return 0;
	case OTTO_L3_DEVLINK_PARAM_ID_FLOW_OFFLOAD:
		ctx->val.vbool = otto_flow_enabled(priv);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

int otto_l3_devlink_param_set(struct dsa_switch *ds, u32 id, struct devlink_param_gset_ctx *ctx)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;
	int err;

	rtnl_lock();
	switch (id) {
	case OTTO_L3_DEVLINK_PARAM_ID_ROUTE_OFFLOAD:
		err = otto_l3_mode_set(ctrl, ctrl->fasttrack, ctx->val.vbool);
		break;
	case OTTO_L3_DEVLINK_PARAM_ID_HOST_SYNTHESIS:
		err = otto_l3_synth_set(ctrl, ctx->val.vbool);
		break;
	case OTTO_L3_DEVLINK_PARAM_ID_FLOW_OFFLOAD:
		err = otto_l3_mode_set(ctrl, ctx->val.vbool, ctrl->route_offload);
		break;
	default:
		err = -EOPNOTSUPP;
		break;
	}
	rtnl_unlock();

	return err;
}

/* The parameters exist only while the L3 state and the flow controller do:
 * devlink serializes their accesses with registration and removal through its
 * instance lock.
 */
int otto_l3_devlink_register(struct otto_dsa_priv *priv)
{
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;
	int err;

	if (!ctrl->cfg->offload_suspend)
		return 0;

	WRITE_ONCE(ctrl->synth_running, true);
	err = dsa_devlink_params_register(priv->ds, otto_l3_devlink_params,
					  ARRAY_SIZE(otto_l3_devlink_params));
	ctrl->devlink_registered = !err;

	return err;
}

/* Takes the devlink instance lock, which nests outside RTNL */
static void otto_l3_devlink_unregister(struct otto_dsa_priv *priv)
{
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;

	if (!ctrl->devlink_registered)
		return;

	dsa_devlink_params_unregister(priv->ds, otto_l3_devlink_params,
				      ARRAY_SIZE(otto_l3_devlink_params));
	ctrl->devlink_registered = false;
}

void otto_l3_remove(struct otto_dsa_priv *priv)
{
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;
	struct otto_l3_rmac_dev *d, *dtmp;
	struct otto_l3_route *r, *tmp;

	otto_l3_devlink_unregister(priv);

	/* Neighbour work requests runs without RTNL: stop it queueing one */
	WRITE_ONCE(ctrl->synth_running, false);
	disable_delayed_work_sync(&ctrl->synth_work);

	/* A replay would register the FIB notifier again */
	disable_delayed_work_sync(&ctrl->resync_work);
	disable_delayed_work_sync(&ctrl->guard_work);
	disable_work_sync(&ctrl->fwd_report_work);
	/* No work once the socket is gone, and none queued after this */
	disable_work_sync(&ctrl->fwd_work);
	otto_l3_netconf_close(ctrl);
	/* DSA fast ages the ports again as it takes them down */
	disable_work_sync(&ctrl->fast_age_work);
	disable_work_sync(&ctrl->port_work);
	disable_work_sync(&ctrl->bridge_work);
	disable_delayed_work_sync(&ctrl->l2_wait_work);
	disable_delayed_work_sync(&ctrl->isolation_work);

	if (ctrl->nd_nb.notifier_call) {
		unregister_netdevice_notifier(&ctrl->nd_nb);
		ctrl->nd_nb.notifier_call = NULL;
	}
#if IS_REACHABLE(CONFIG_IPV6)
	if (ctrl->inet6addr_nb.notifier_call) {
		unregister_inet6addr_notifier(&ctrl->inet6addr_nb);
		ctrl->inet6addr_nb.notifier_call = NULL;
	}
#endif
	if (ctrl->sw_nb.notifier_call) {
		unregister_switchdev_blocking_notifier(&ctrl->sw_nb);
		ctrl->sw_nb.notifier_call = NULL;
	}
	if (ctrl->ne_nb.notifier_call) {
		unregister_netevent_notifier(&ctrl->ne_nb);
		ctrl->ne_nb.notifier_call = NULL;
	}
	if (ctrl->fib_nb.notifier_call) {
		unregister_fib_notifier(&init_net, &ctrl->fib_nb);
		ctrl->fib_nb.notifier_call = NULL;
	}

	/* Unregistering stops new events, not the work already queued, and that
	 * work walks this list. Wait for it before touching the list here: the
	 * queue is single threaded, which is what lets the rest of the driver
	 * walk it with no lock at all.
	 */
	flush_workqueue(priv->wq);

	/* Nothing takes a route out now, and a FIB entry one still names would
	 * be kept alive by it.
	 */
	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	list_for_each_entry_safe(r, tmp, &ctrl->routes_list, list)
		otto_l3_route_free(ctrl, r);
	otto_l3_guard_set(ctrl, 0);
	list_for_each_entry_safe(d, dtmp, &ctrl->rmac_devs, list) {
		list_del(&d->list);
		kfree(d);
	}
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

struct otto_l3_flush_work {
	struct work_struct work;
	struct otto_l3_ctrl *ctrl;
};

static void otto_l3_fib_flush_work_do(struct work_struct *work)
{
	struct otto_l3_flush_work *fw = container_of(work, struct otto_l3_flush_work, work);
	struct otto_l3_ctrl *ctrl = fw->ctrl;
	struct otto_l3_route *r, *tmp;

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	if (otto_l3_synth_purge(ctrl, NULL))
		goto unlock;
	list_for_each_entry_safe(r, tmp, &fw->ctrl->routes_list, list)
		if (r->tb_id)
			otto_l3_route_teardown(fw->ctrl, r);

	/* The notifier is detached. Only verified guards can take over
	 * events lost before this dump, including a missed deletion.
	 */
	if (ctrl->cfg->fib_lookup && ctrl->replaying &&
	    ctrl->guard_want == FIB_GUARD_BOTH && !ctrl->guard_dirty) {
		guard(spinlock_irqsave)(&ctrl->lookup_lock);
		ctrl->lookup_lost = 0;
		otto_l3_lookup_sync(ctrl);
	}

	/* Only the next dump counts. A stale row stays pinned separately. */
	ctrl->replay_failed = 0;
	ctrl->prefix_full = 0;
	ctrl->prefix_changed = false;
unlock:
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

/* A dump that raced a change to the FIB leaves programmed what it saw, and the
 * events in between never arrived. The kernel unregisters the notifier, calls
 * this and dumps again, so every route the last dump brought goes - all but
 * the catch-all rows, which no table owns - once the work it queued has run.
 * The teardown runs on the same single threaded queue, so nothing else walks
 * the routes meanwhile.
 */
static void otto_l3_fib_dump_flush(struct notifier_block *nb)
{
	struct otto_l3_ctrl *ctrl = container_of(nb, struct otto_l3_ctrl, fib_nb);
	struct otto_l3_flush_work fw = { .ctrl = ctrl };

	INIT_WORK_ONSTACK(&fw.work, otto_l3_fib_flush_work_do);
	queue_work(ctrl->priv->wq, &fw.work);
	flush_work(&fw.work);
	destroy_work_on_stack(&fw.work);
}

/* The notifier may flush a partial dump and start over inside registration.
 * Arm both guards before even the first dump, and before unregistering a
 * live notifier. The ordered workqueue must be able to take both locks.
 */
static int otto_l3_replay_begin(struct otto_l3_ctrl *ctrl)
{
	int err;

	if (!ctrl->cfg->fib_guard)
		return 0;

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	err = otto_l3_guard_set(ctrl, FIB_GUARD_BOTH);
	ctrl->replaying = !err;
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();

	return err;
}

/* Registration only queued the dump. Wait outside RTNL for all its writes,
 * including any that failed after the notifier returned success.
 */
static int otto_l3_replay_end(struct otto_l3_ctrl *ctrl)
{
	int err = 0;

	if (!ctrl->cfg->fib_guard)
		return 0;

	flush_workqueue(ctrl->priv->wq);
	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	ctrl->replaying = false;
	if (!ctrl->prefix_rows_stale) {
		if (READ_ONCE(ctrl->resync_wanted))
			ctrl->replay_failed = FIB_GUARD_BOTH;
		otto_l3_guard_set(ctrl, ctrl->replay_failed);
		/* A new dump cannot make room in a full table. Keep its
		 * guards, but wait for a deletion before trying again.
		 */
		if (ctrl->replay_failed & ~ctrl->prefix_full)
			err = -EAGAIN;
		else if (ctrl->prefix_changed)
			otto_l3_resync_request(ctrl, HZ);
	}
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();

	return err;
}

static int otto_l3_fib_register(struct otto_l3_ctrl *ctrl)
{
	int err;

	ctrl->fib_nb.notifier_call = otto_l3_fib_notifier;
	err = register_fib_notifier(&init_net, &ctrl->fib_nb, otto_l3_fib_dump_flush, NULL);
	if (err)
		ctrl->fib_nb.notifier_call = NULL;

	return err;
}

/* Recover lost events by asking the kernel for a complete dump. RTL930x
 * has catch-all rows. On RTL83xx no route may be flushed until the PIE
 * guards have been verified, including on a retry after registration failed.
 */
static void otto_l3_resync_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(to_delayed_work(work), struct otto_l3_ctrl,
						 resync_work);
	int err;

	WRITE_ONCE(ctrl->resync_wanted, false);
	err = otto_l3_replay_begin(ctrl);
	if (err)
		goto retry;

	if (ctrl->fib_nb.notifier_call) {
		unregister_fib_notifier(&init_net, &ctrl->fib_nb);
		ctrl->fib_nb.notifier_call = NULL;
	}
	otto_l3_fib_dump_flush(&ctrl->fib_nb);

	err = otto_l3_fib_register(ctrl);
	if (err) {
		/* The kernel does not flush a dump that failed halfway. */
		otto_l3_fib_dump_flush(&ctrl->fib_nb);
		goto retry;
	}

	err = otto_l3_replay_end(ctrl);
	if (!err) {
		ctrl->resync_delay = 0;
		return;
	}

retry:
	/* Memory may still be short, or a route the notifier refuses may have come
	 * in while it was away: try again, less and less often
	 */
	ctrl->resync_delay = clamp(2 * ctrl->resync_delay, HZ, 64 * HZ);
	dev_err(ctrl->dev, "FIB replay failed: %d, next try in %us\n",
		err, ctrl->resync_delay / HZ);
	mod_delayed_work(system_long_wq, &ctrl->resync_work, ctrl->resync_delay);
}

/* A fast age takes the next hops among the learnt entries of a port out of the
 * table on RTL839x, while their routes go on naming the rows, and the switch
 * may learn another address into one. Place such routes again, as an update of
 * their neighbour would: one whose gateway is not learnt again yet traps until
 * the next update. RTL930x keeps the rows, with no port, and still delivers
 * through them.
 */
static void otto_l3_fast_age_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(work, struct otto_l3_ctrl, fast_age_work);
	struct otto_l3_route *r;

	guard(mutex)(&ctrl->resource_lock);

	list_for_each_entry(r, &ctrl->routes_list, list) {
		/* Without hw_forward its trap was not written, see otto_l3_route_trap() */
		if (r->attr.action != ROUTE_ACT_FORWARD || !r->hw_forward ||
		    otto_fdb_nexthop_current(ctrl->priv, &r->nh))
			continue;

		otto_l3_route_update_hw(ctrl, r, r->nh.mac);
		otto_l3_fib6_flags_report(ctrl, r);
	}
}

/* Place the routes again whose gateway the switch has learnt since they had to
 * trap for want of its entry. While any still wait, look again, less often
 * each time.
 */
static void otto_l3_l2_wait_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(to_delayed_work(work), struct otto_l3_ctrl,
						  l2_wait_work);
	struct otto_l3_route *r;
	bool waiting = false;
	unsigned long delay;

	guard(mutex)(&ctrl->resource_lock);

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (!r->l2_wait)
			continue;

		if (!r->attr.valid || r->vid_lost) {
			r->l2_wait = false;
			continue;
		}

		if (!otto_l3_row_frozen(ctrl, r) && otto_fdb_nexthop_learnt(ctrl->priv, &r->nh)) {
			otto_l3_route_update_hw(ctrl, r, r->nh.mac);
			otto_l3_fib6_flags_report(ctrl, r);
		}
		waiting |= r->l2_wait;
	}

	if (waiting) {
		delay = min(2 * ctrl->l2_wait_delay, 64UL * HZ);
		/* Fails when a route that started to wait has just queued an earlier look */
		if (queue_delayed_work(ctrl->priv->wq, &ctrl->l2_wait_work, delay)) {
			ctrl->l2_wait_delay = delay;
			ctrl->l2_wait_due = jiffies + delay;
		}
	}
}

/* The switch has dropped learnt entries. DSA fast ages ports before
 * otto_l3_probe() is done and after otto_l3_remove(), with the work off.
 */
void otto_l3_fast_aged(struct otto_dsa_priv *priv)
{
	/* Pairs with the release in otto_l3_probe() */
	struct otto_l3_ctrl *ctrl = smp_load_acquire(&priv->l3_ctrl);

	if (ctrl)
		queue_work(priv->wq, &ctrl->fast_age_work);
}

int otto_l3_probe(struct device *dev, struct otto_dsa_priv *priv)
{
	const struct of_device_id *match;
	struct otto_l3_ctrl *ctrl;
	int err;

	ctrl = devm_kzalloc(dev, sizeof(struct otto_l3_ctrl), GFP_KERNEL);
	if (!ctrl)
		return -ENOMEM;
	ctrl->priv = priv;
	ctrl->dev = priv->dev;
	/* For now share the register access lock with the DSA driver */
	ctrl->lock = &priv->reg_mutex;
	mutex_init(&ctrl->resource_lock);
	/* Until the FIB notifier is in place there is nothing to replay */
	INIT_DELAYED_WORK(&ctrl->guard_work, otto_l3_guard_work_do);
	INIT_DELAYED_WORK(&ctrl->resync_work, otto_l3_resync_work_do);
	INIT_DELAYED_WORK(&ctrl->synth_work, otto_l3_synth_work_do);
	disable_delayed_work(&ctrl->resync_work);
	/* Nor any route a fast age or a port left alone could leave behind */
	INIT_WORK(&ctrl->fast_age_work, otto_l3_fast_age_work_do);
	disable_work(&ctrl->fast_age_work);
	INIT_WORK(&ctrl->port_work, otto_l3_port_work_do);
	disable_work(&ctrl->port_work);
	INIT_WORK(&ctrl->bridge_work, otto_l3_bridge_work_do);
	disable_work(&ctrl->bridge_work);
	INIT_DELAYED_WORK(&ctrl->l2_wait_work, otto_l3_l2_wait_work_do);
	disable_delayed_work(&ctrl->l2_wait_work);
	INIT_DELAYED_WORK(&ctrl->isolation_work, otto_l3_isolation_work_do);
	disable_delayed_work(&ctrl->isolation_work);
	INIT_WORK(&ctrl->fwd_report_work, otto_l3_fwd_report_work_do);
	INIT_WORK(&ctrl->fwd_work, otto_l3_fwd_work_do);
	disable_work(&ctrl->fwd_work);
	/* otto_l3_fast_aged() and the other work callers find the controller from here on */
	smp_store_release(&priv->l3_ctrl, ctrl);

	match = of_match_node(otto_l3_of_ids, dev->of_node);
	if (!match)
		return dev_err_probe(dev, -EINVAL, "No compatible configuration found\n");
	ctrl->cfg = match->data;
	ctrl->route_offload = true;
	spin_lock_init(&ctrl->lookup_lock);
	if (ctrl->cfg->fib_lookup) {
		if (regmap_might_sleep(priv->map))
			return dev_err_probe(dev, -EOPNOTSUPP, "FIB lookup needs atomic MMIO\n");
		err = ctrl->cfg->fib_lookup(priv, 0);
		if (err)
			return dev_err_probe(dev, err, "failed to reset FIB holds\n");
		for (int i = 0; i < 2; i++) {
			err = otto_l3_83xx_guard_write(ctrl, i, true, true);
			if (err)
				return dev_err_probe(dev, err, "failed to stage FIB hold %d\n", i);
		}
		err = ctrl->cfg->fib_lookup(priv, 0);
		if (err)
			return dev_err_probe(dev, err, "failed to enable routing blocks\n");
	}

	if (ctrl->cfg->set_dmac) {
		ctrl->dmacs = devm_kcalloc(dev, MAX_DMACS, sizeof(*ctrl->dmacs), GFP_KERNEL);
		ctrl->dmac_refs = devm_kcalloc(dev, MAX_DMACS, sizeof(*ctrl->dmac_refs),
					       GFP_KERNEL);
		if (!ctrl->dmacs || !ctrl->dmac_refs)
			return -ENOMEM;
	}

	if (ctrl->cfg->setup) {
		err = ctrl->cfg->setup(ctrl);
		if (err)
			return dev_err_probe(dev, err, "device specific L3 setup failed\n");
	}

	INIT_LIST_HEAD(&ctrl->routes_list);
	INIT_LIST_HEAD(&ctrl->synth_routes);
	INIT_LIST_HEAD(&ctrl->rmac_devs);

	/* Before the notifiers, so no destination is dropped in the window
	 * where the tables are live and the routes have not arrived yet.
	 */
	if (ctrl->cfg->use_l3_tables && otto_l3_add_catch_all(ctrl, ROUTE_TYPE_IP6UC))
		dev_err(dev, "no row for the IPv6 catch-all, destinations without one will be dropped\n");

	if (ctrl->cfg->use_l3_tables && otto_l3_add_catch_all(ctrl, ROUTE_TYPE_IP4UC))
		dev_err(dev, "no row for the IPv4 catch-all, destinations without one will be dropped\n");

	/* Before the first route can forward */
	enable_work(&ctrl->fast_age_work);
	enable_work(&ctrl->port_work);
	enable_work(&ctrl->bridge_work);
	enable_delayed_work(&ctrl->l2_wait_work);
	if (!ctrl->cfg->use_l3_tables && ctrl->cfg->route_write) {
		enable_delayed_work(&ctrl->isolation_work);
		/* The tag gate, for what came before the work was on */
		queue_delayed_work(priv->wq, &ctrl->isolation_work, 0);
	}

	/*
	 * Register netevent notifier callback to catch notifications about neighboring changes
	 * to update nexthop entries for L3 routing.
	 */
	ctrl->ne_nb.notifier_call = otto_l3_netevent_notifier;
	err = register_netevent_notifier(&ctrl->ne_nb);
	if (err) {
		ctrl->ne_nb.notifier_call = NULL;
		otto_l3_remove(priv);
		return dev_err_probe(dev, err, "Failed to register netevent notifier\n");
	}

	/* On every chip: it also tells the forwarding check of topology changes */
	ctrl->nd_nb.notifier_call = otto_l3_netdev_notifier;
	err = register_netdevice_notifier(&ctrl->nd_nb);
	if (err) {
		ctrl->nd_nb.notifier_call = NULL;
		otto_l3_remove(priv);
		return dev_err_probe(dev, err, "Failed to register netdevice notifier\n");
	}

#if IS_REACHABLE(CONFIG_IPV6)
	ctrl->inet6addr_nb.notifier_call = otto_l3_inet6addr_notifier;
	err = register_inet6addr_notifier(&ctrl->inet6addr_nb);
	if (err) {
		ctrl->inet6addr_nb.notifier_call = NULL;
		otto_l3_remove(priv);
		return dev_err_probe(dev, err, "Failed to register inet6addr notifier\n");
	}
#endif

	if (priv->pie && priv->pie->gate_rules) {
		ctrl->sw_nb.notifier_call = otto_l3_switchdev_blocking_notifier;
		err = register_switchdev_blocking_notifier(&ctrl->sw_nb);
		if (err) {
			ctrl->sw_nb.notifier_call = NULL;
			otto_l3_remove(priv);
			return dev_err_probe(dev, err, "Failed to register switchdev notifier\n");
		}
	}

	/* Before the FIB notifier, so that no route forwards in hardware while
	 * the kernel would not forward. Without the socket the driver cannot
	 * follow the sysctls, and keeps all forwarding in software.
	 */
	err = otto_l3_netconf_open(ctrl);
	if (err) {
		dev_err(dev, "cannot follow the forwarding sysctls (%d), forwarding stays in software\n",
			err);
		ctrl->v4_sysctl_off = ctrl->v6_sysctl_off = true;
		ctrl->v4_fwd_off = ctrl->v6_fwd_off = true;
	} else {
		/* A message since the bind could not queue the work yet */
		enable_and_queue_work(priv->wq, &ctrl->fwd_work);
		rtnl_lock();
		mutex_lock(&ctrl->resource_lock);
		otto_l3_sysctl_check(ctrl);
		mutex_unlock(&ctrl->resource_lock);
		rtnl_unlock();
	}

	/*
	 * Register Forwarding Information Base notifier to offload routes where possible. Only
	 * FIBs pointing to our own netdevs are programmed into the device.
	 */
	err = otto_l3_replay_begin(ctrl);
	if (!err) {
		err = otto_l3_fib_register(ctrl);
		if (err) {
			otto_l3_remove(priv);
			return dev_err_probe(dev, err, "Failed to register fib event notifier\n");
		}
		err = otto_l3_replay_end(ctrl);
	}
	queue_work(priv->wq, &ctrl->fwd_report_work);
	if (err)
		otto_l3_resync_request(ctrl, 0);

	if (ctrl->cfg->fib_replay) {
		enable_delayed_work(&ctrl->resync_work);
		smp_mb(); /* pairs with the one in otto_l3_resync_request() */
		if (READ_ONCE(ctrl->resync_wanted))
			queue_delayed_work(system_long_wq, &ctrl->resync_work, 0);
	}

	if (ctrl->cfg->dbgfs_init)
		ctrl->cfg->dbgfs_init(ctrl);

	return 0;
}
