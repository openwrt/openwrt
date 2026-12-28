// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Gennaro Cimmino <gcimmino@rayonra.net>
 * Assisted-by: Claude:claude-opus-5, Claude:claude-opus-5-5
 */

/* PIE-based IPv4 and IPv6 routing on RTL838x and RTL839x. */

#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/inet.h>
#include <linux/inetdevice.h>
#include <linux/regmap.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <net/arp.h>
#include <net/ipv6.h>
#include <net/ndisc.h>
#include <net/switchdev.h>

#include "otto_dsa.h"
#include "otto_iso.h"
#include "otto_l2.h"
#include "otto_l3.h"
#include "otto_l3pie.h"
#include "otto_pie.h"
#include "otto_stats.h"

/* FIB acknowledgements may precede the ordered worker by an entire batch.
 * Trap the affected family before returning from the notifier. Updating a
 * PIE table would sleep here, so probe installs the two rules in advance.
 */
static void otto_l3pie_lookup_sync(struct otto_l3_ctrl *ctrl)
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

void otto_l3pie_lookup_hold(struct otto_l3_ctrl *ctrl, bool ipv6)
{
	if (!ctrl->cfg->fib_lookup)
		return;

	guard(spinlock_irqsave)(&ctrl->lookup_lock);
	ctrl->fib_pending[ipv6]++;
	otto_l3pie_lookup_sync(ctrl);
}

void otto_l3pie_lookup_lost(struct otto_l3_ctrl *ctrl, bool ipv6)
{
	if (!ctrl->cfg->fib_lookup)
		return;

	guard(spinlock_irqsave)(&ctrl->lookup_lock);
	ctrl->lookup_lost |= ipv6 ? FIB_GUARD_V6 : FIB_GUARD_V4;
	otto_l3pie_lookup_sync(ctrl);
}

/* A failed permanent guard must stay covered even after the last queued
 * event. Only the worker holding resource_lock can mirror guard_dirty.
 */
void otto_l3pie_lookup_finish(struct otto_l3_ctrl *ctrl, const bool *done_ipv6)
{
	if (!ctrl->cfg->fib_lookup)
		return;

	lockdep_assert_held(&ctrl->resource_lock);
	guard(spinlock_irqsave)(&ctrl->lookup_lock);
	if (done_ipv6)
		ctrl->fib_pending[*done_ipv6]--;
	ctrl->lookup_blocked = ctrl->guard_dirty;
	otto_l3pie_lookup_sync(ctrl);
}

/* A failed write may have reached the switch. Retry even if the desired
 * state changes back before the next attempt. Do not claim a trap until
 * the read-back has confirmed it.
 */
int otto_l3pie_guard_set(struct otto_l3_ctrl *ctrl, u8 want)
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

	otto_l3pie_lookup_finish(ctrl, NULL);
	if (!ctrl->guard_dirty)
		return 0;

	queue_delayed_work(ctrl->priv->wq, &ctrl->guard_work, HZ);
	return -EIO;
}

/* A hole can send packets down a shorter prefix. Hold the affected
 * family on the CPU until a complete replay proves the hole is gone.
 */
void otto_l3pie_fib_failed(struct otto_l3_ctrl *ctrl, u8 type)
{
	u8 bit = otto_l3_guard_bit(type);

	if (!ctrl->cfg->fib_guard || ctrl->prefix_rows_stale)
		return;

	if (ctrl->replaying) {
		ctrl->replay_failed |= bit;
		return;
	}

	if (!(ctrl->guard_want & bit))
		otto_l3pie_guard_set(ctrl, ctrl->guard_want | bit);
	if (!(ctrl->prefix_full & bit))
		otto_l3_resync_request(ctrl, HZ);
}

static void otto_l3pie_guard_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(to_delayed_work(work), struct otto_l3_ctrl,
						 guard_work);

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	otto_l3pie_guard_set(ctrl, ctrl->guard_want);
	otto_l3pie_lookup_finish(ctrl, NULL);
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

void otto_l3pie_lookup_reset(struct otto_l3_ctrl *ctrl)
{
	/* The notifier is detached. Only verified guards can take over
	 * events lost before this dump, including a missed deletion.
	 */
	if (ctrl->cfg->fib_lookup && ctrl->replaying &&
	    ctrl->guard_want == FIB_GUARD_BOTH && !ctrl->guard_dirty) {
		guard(spinlock_irqsave)(&ctrl->lookup_lock);
		ctrl->lookup_lost = 0;
		otto_l3pie_lookup_sync(ctrl);
	}
}

/* The notifier may flush a partial dump and start over inside registration.
 * Arm both guards before even the first dump, and before unregistering a
 * live notifier. The ordered workqueue must be able to take both locks.
 */
int otto_l3pie_replay_begin(struct otto_l3_ctrl *ctrl)
{
	int err;

	if (!ctrl->cfg->fib_guard)
		return 0;

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	err = otto_l3pie_guard_set(ctrl, FIB_GUARD_BOTH);
	ctrl->replaying = !err;
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();

	return err;
}

/* Registration only queued the dump. Wait outside RTNL for all its writes,
 * including any that failed after the notifier returned success.
 */
int otto_l3pie_replay_end(struct otto_l3_ctrl *ctrl)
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
		otto_l3pie_guard_set(ctrl, ctrl->replay_failed);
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

void otto_l3pie_guard_work_init(struct otto_l3_ctrl *ctrl)
{
	spin_lock_init(&ctrl->lookup_lock);
	INIT_DELAYED_WORK(&ctrl->guard_work, otto_l3pie_guard_work_do);
}

#define RTL839X_ROUTING_SA_CTRL			0x6afc

/* What an unused switch MAC entry holds (Realtek GPL SDK, dal_cypress_l3_init()) */
#define SWITCH_MAC_FREE 0xfffffffffffeULL

/* An RTL838x ROUTING row holds only the gateway's MAC: all routes go out with the one
 * switch MAC
 */
int otto_l3pie_838x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     struct otto_l3_dmac *dmac)
{
	u32 data[2];
	int err;

	err = otto_table_read(RTL8380_TBL_ROUTING, idx, &data);
	dmac->mac = (u64)(data[0] & 0xffff) << 32 | data[1];
	dmac->smac_id = 0;

	return err;
}

int otto_l3pie_838x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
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
int otto_l3pie_839x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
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

int otto_l3pie_839x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     const struct otto_l3_dmac *dmac)
{
	u32 data[2] = { dmac->mac >> 16, dmac->mac << 16 | (dmac->smac_id & 0xf) << 12 };

	return otto_table_write(RTL8390_TBL_ROUTING, idx, &data);
}

/* An entry of the switch's own MACs: SA_47_32 in the low half of the first
 * word, SA_31_0 in the second (Realtek GPL SDK, rtk_cypress_regField_list.c)
 */
int otto_l3pie_839x_get_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac)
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

int otto_l3pie_839x_set_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int err;

	err = regmap_write(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8, mac >> 32);
	if (err)
		return err;

	return regmap_write(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8 + 4, mac);
}

/* Take only routed frames of this family. Traffic bridged to another
 * station must pass both guards, including while rebuilding both tables.
 */
static int otto_l3pie_fib_guard_write(struct otto_l3_ctrl *ctrl, bool ipv6, bool enable,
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

int otto_l3pie_fib_guard(struct otto_l3_ctrl *ctrl, bool ipv6, bool enable)
{
	return otto_l3pie_fib_guard_write(ctrl, ipv6, enable, false);
}

/* Whether the destination of @inner lies inside the prefix of @outer */
static bool otto_l3pie_prefix_contains(const struct pie_rule *outer, const struct pie_rule *inner)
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
static bool otto_l3pie_rule_shadows(const struct pie_rule *first, const struct pie_rule *second)
{
	return first->valid && !first->spm_m && otto_l3pie_prefix_contains(first, second) &&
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
static bool otto_l3pie_row_is_safe(struct otto_dsa_priv *priv, int idx,
				   const struct pie_rule *first, const struct pie_rule *want,
				   struct pie_rule *second)
{
	if (otto_pie_83xx_l3_rule_read(priv, 2 * idx + 1, second))
		return false;

	if (first)
		return !second->valid || otto_l3pie_rule_shadows(first, second);

	if (!want->valid)
		return !second->valid;

	return second->valid && second->fwd_sel && second->fwd_act == PIE_ACT_REDIRECT_TO_PORT &&
	       second->fwd_data == priv->r->cpu_port && !second->spm_m &&
	       otto_l3pie_prefix_contains(second, want);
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
int otto_l3pie_route_write(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_route *rt)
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
	if (failed && !otto_l3pie_row_is_safe(priv, idx, first, &pr, &trap)) {
		otto_l3_mark_stale(ctrl);
		dev_err(ctrl->dev,
			"L3 row %d not left in a state it can route with, no prefix route will be placed again\n",
			idx);
		err = err ?: ret ?: -EIO;
	}

	if (err && rt && rt->attr.valid)
		otto_l3pie_fib_failed(ctrl, rt->attr.type);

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
int otto_l3pie_route_rows_move(struct otto_l3_ctrl *ctrl, int dst, int src, int count)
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

		if (otto_l3pie_route_write(ctrl, dst + i, at))
			return -EIO;
	}

	return 0;
}

/* A PIE rule matches a whole IPv6 destination, in any row */
int otto_l3pie_v6_slot_to_row(struct otto_l3_ctrl *ctrl, int slot)
{
	return PIE_ROUTE_ROWS - 1 - slot;
}

int otto_l3pie_v6_row_to_slot(struct otto_l3_ctrl *ctrl, int row)
{
	return PIE_ROUTE_ROWS - 1 - row;
}

/* Whether a rule read back matches the destination and mask of the route */
static bool otto_l3pie_rule_matches_dst(const struct pie_rule *pr, const struct otto_l3_route *rt)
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

/* The rules otto_l3pie_route_write() wrote for the route, read back: the
 * destination and mask of the first, where it sends the frame, and the trap
 * rule behind it when it leaves out ports, or when a failed write emptied it
 */
int otto_l3pie_route_matches(struct otto_l3_ctrl *ctrl, int row,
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
		if (!pr.fwd_sel || !otto_l3pie_rule_matches_dst(&pr, rt))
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
	       otto_l3pie_rule_matches_dst(&trap, rt);
}

static int otto_l3pie_switch_macs_init(struct otto_l3_ctrl *ctrl)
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
	 * MAC of its own (otto_l3pie_switch_mac_get()). On RTL838x it is the only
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
int otto_l3pie_setup(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 reg = ctrl->cfg->excpt_ctrl;
	int err;

	if (ctrl->cfg->smac_per_route) {
		err = otto_l3pie_switch_macs_init(ctrl);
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

/* A route whose device has a MAC no switch MAC entry holds stays in software.
 * With entries to spare that means they ran out; on RTL838x, which routes
 * with its one switch MAC only, it is how routing out of such a device works.
 */
static __printf(3, 4) void otto_l3pie_report_missing_mac(struct otto_l3_ctrl *ctrl, const u8 *mac,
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
int otto_l3pie_switch_mac_get(struct otto_l3_ctrl *ctrl, u64 mac)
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

void otto_l3pie_route_mac_get(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
			      const struct net_device *dev)
{
	r->switch_mac = ether_addr_to_u64(dev->dev_addr);
	r->switch_mac_id = otto_l3pie_switch_mac_get(ctrl, r->switch_mac);
	if (r->switch_mac_id >= 0)
		return;

	if (r->attr.type == ROUTE_TYPE_IP4UC)
		otto_l3pie_report_missing_mac(ctrl, dev->dev_addr,
					      "%pI4/%d stays in software\n",
					      &r->dst_ip, r->prefix_len);
	else
		otto_l3pie_report_missing_mac(ctrl, dev->dev_addr,
					      "%pI6c/%d stays in software\n",
					      &r->dst_ip6, r->prefix_len);
}

void otto_l3pie_switch_mac_put(struct otto_l3_ctrl *ctrl, int idx)
{
	if (idx <= 0)
		return;

	mutex_lock(ctrl->lock);
	if (!--ctrl->switch_mac_refs[idx] &&
	    ctrl->cfg->set_smac(ctrl, idx, SWITCH_MAC_FREE))
		dev_err(ctrl->dev, "switch MAC entry %d not freed\n", idx);
	mutex_unlock(ctrl->lock);
}

/* A gateway's L2 entry names one ROUTING row, which on RTL839x also names the
 * switch MAC entry. Two devices with different MACs on one VLAN reach a
 * gateway through the same L2 entry, but each with a row of its own: the
 * routes forwarding through the entry keep it.
 */
bool otto_l3pie_l2_entry_conflicts(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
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

/* Whether an entry other than @skip holds @mac */
static bool otto_l3pie_switch_mac_held(struct otto_l3_ctrl *ctrl, u64 mac, int skip)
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
static bool otto_l3pie_switch_mac_follows(const struct otto_l3_route *r,
					  const struct net_device *dev, u64 was, u64 mac)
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
void otto_l3pie_switch_mac_sync(struct otto_l3_ctrl *ctrl, struct net_device *dev, u64 mac)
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

		if (n && n == ctrl->switch_mac_refs[k] &&
		    !otto_l3pie_switch_mac_held(ctrl, mac, k)) {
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
		if (!otto_l3pie_switch_mac_follows(r, dev, was, mac))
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

		otto_l3pie_switch_mac_put(ctrl, old);
		r->switch_mac_id = otto_l3pie_switch_mac_get(ctrl, r->switch_mac);
		none |= r->switch_mac_id < 0 && r->gw_ifindex == dev->ifindex;
	}

	if (none)
		otto_l3pie_report_missing_mac(ctrl, dev->dev_addr,
					      "routes out of %s stay in software\n", dev->name);

	list_for_each_entry(r, &ctrl->routes_list, list) {
		struct net_device *gw_dev = dev;

		if (!otto_l3pie_switch_mac_follows(r, dev, was, mac) ||
		    !otto_l3_route_has_gw(r) || r->attr.action != ROUTE_ACT_TRAP2CPU)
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

void otto_l3pie_counter_get(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_dsa_priv *priv = ctrl->priv;

	/* A PIE rule counts the packets of its route while a counter is free,
	 * from zero: the counter may still hold the count of its last user.
	 */
	if (r->pr.packet_cntr < 0) {
		r->pr.packet_cntr = otto_stats_packet_cntr_alloc(priv);
		if (r->pr.packet_cntr >= 0) {
			dev_dbg(ctrl->dev, "Using packet counter %d\n", r->pr.packet_cntr);
			scoped_guard(mutex, &priv->reg_mutex)
				priv->stats->packet_cntr_clear(priv, r->pr.packet_cntr);
		}
	}
}

void otto_l3pie_counter_put(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	dev_dbg(ctrl->dev, "releasing packet counter %d\n", r->pr.packet_cntr);
	otto_stats_packet_cntr_free(ctrl->priv, r->pr.packet_cntr);
}

/* A rule of the tag gate: IPv4 and IPv6 frames to one of the switch's MACs
 * from @ports, only tagged ones (a tag with a VID, not a priority tag) where
 * @tagged
 */
static void otto_l3pie_gate_rule_init(struct otto_l3_ctrl *ctrl, struct pie_rule *pr,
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
static void otto_l3pie_gate_trap_init(struct otto_l3_ctrl *ctrl, struct pie_rule *pr,
				      u64 ports, bool tagged)
{
	otto_l3pie_gate_rule_init(ctrl, pr, ports, tagged);
	pr->fwd_sel = true;
	pr->fwd_act = PIE_ACT_REDIRECT_TO_PORT;
	pr->fwd_data = ctrl->priv->r->cpu_port;
}

/* Let @vid through from @ports, one rule for each VID and kind of frame */
static int otto_l3pie_gate_allow(struct otto_l3_ctrl *ctrl, int n, int max, int port, u16 vid,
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
static bool otto_l3pie_bridge_accepts_vid(const struct net_device *br, u16 vid, bool upper)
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
static int otto_l3pie_gate_collect(struct otto_l3_ctrl *ctrl, int max, u64 *tag_ports,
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
			    otto_l3pie_bridge_accepts_vid(dev, pvid, false))
				n = otto_l3pie_gate_allow(ctrl, n, max, dp->index, pvid, false);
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
			if (tagged || otto_l3pie_bridge_accepts_vid(dev, vid, true))
				n = otto_l3pie_gate_allow(ctrl, n, max, dp->index, vid, tagged);
		}
	}
	rcu_read_unlock();

	return n;
}

static bool otto_l3pie_gate_unchanged(struct otto_l3_ctrl *ctrl, int n,
				      u64 tag_ports, u64 any_ports)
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
static int otto_l3pie_gate_sync(struct otto_l3_ctrl *ctrl)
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

	n = otto_l3pie_gate_collect(ctrl, size - 2, &tag_ports, &any_ports);
	if (otto_l3pie_gate_unchanged(ctrl, n, tag_ports, any_ports))
		return 0;
	traps = !!tag_ports + !!any_ports;

	/* No step lets more through than the gate before or after: a trap of
	 * all frames from those ports in the first entry, which is hit first,
	 * holds while the traps go to their new place and the rules after the
	 * first are written, and the first rule replaces it last
	 */
	if (traps) {
		otto_l3pie_gate_trap_init(ctrl, &pr, tag_ports | any_ports, false);
		err = otto_pie_83xx_gate_rule_write(priv, 0, &pr);
	}
	if (!err && any_ports) {
		otto_l3pie_gate_trap_init(ctrl, &pr, any_ports, false);
		err = otto_pie_83xx_gate_rule_write(priv, n + !!tag_ports, &pr);
	}
	if (!err && tag_ports) {
		otto_l3pie_gate_trap_init(ctrl, &pr, tag_ports, true);
		err = otto_pie_83xx_gate_rule_write(priv, n, &pr);
	}

	for (i = n - 1; i >= 0 && !err; i--) {
		otto_l3pie_gate_rule_init(ctrl, &pr, ctrl->gate_want[i].ports,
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
			otto_l3pie_gate_trap_init(ctrl, &pr, tag_ports | any_ports, false);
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
static void otto_l3pie_isolation_work(struct work_struct *work)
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
	err = otto_l3pie_gate_sync(ctrl);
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

void otto_l3pie_isolation_init(struct otto_l3_ctrl *ctrl)
{
	INIT_DELAYED_WORK(&ctrl->isolation_work, otto_l3pie_isolation_work);
	disable_delayed_work(&ctrl->isolation_work);
}

/* The VLANs of a bridge itself decide, with its uppers, which VLANs the tag
 * gate lets through. DSA passes on none of their flag changes, such as a new
 * PVID. The notifier comes before the change is complete, the work after.
 */
static int otto_l3pie_switchdev_notifier(struct notifier_block *nb, unsigned long event,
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

int otto_l3pie_register_notifier(struct otto_l3_ctrl *ctrl)
{
	int err;

	if (!ctrl->priv->pie || !ctrl->priv->pie->gate_rules)
		return 0;

	ctrl->sw_nb.notifier_call = otto_l3pie_switchdev_notifier;
	err = register_switchdev_blocking_notifier(&ctrl->sw_nb);
	if (err)
		ctrl->sw_nb.notifier_call = NULL;

	return err;
}

void otto_l3pie_unregister_notifier(struct otto_l3_ctrl *ctrl)
{
	if (ctrl->sw_nb.notifier_call) {
		unregister_switchdev_blocking_notifier(&ctrl->sw_nb);
		ctrl->sw_nb.notifier_call = NULL;
	}
}

int otto_l3pie_guards_init(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct device *dev = ctrl->dev;
	int err;

	if (regmap_might_sleep(priv->map))
		return dev_err_probe(dev, -EOPNOTSUPP, "FIB lookup needs atomic MMIO\n");
	err = ctrl->cfg->fib_lookup(priv, 0);
	if (err)
		return dev_err_probe(dev, err, "failed to reset FIB holds\n");
	for (int i = 0; i < 2; i++) {
		err = otto_l3pie_fib_guard_write(ctrl, i, true, true);
		if (err)
			return dev_err_probe(dev, err, "failed to stage FIB hold %d\n", i);
	}
	err = ctrl->cfg->fib_lookup(priv, 0);
	if (err)
		return dev_err_probe(dev, err, "failed to enable routing blocks\n");

	return 0;
}

/* An RTL839x routes through PIE rules: each one matches a destination prefix
 * and forwards to the L2 entry of its gateway, and that entry names the
 * ROUTING table row holding the gateway MAC. A rule that traps redirects to the
 * CPU port instead.
 */
static int otto_l3pie_route_show(struct seq_file *m, void *v)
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
				 otto_l3_mask6_len(&pr.dip6_m));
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
DEFINE_SHOW_ATTRIBUTE(otto_l3pie_route);

void otto_l3pie_dbgfs_init(struct otto_l3_ctrl *ctrl)
{
	struct dentry *root = otto_l3_dbgfs_root(ctrl);

	if (root)
		debugfs_create_file("routes", 0400, root, ctrl, &otto_l3pie_route_fops);
}
