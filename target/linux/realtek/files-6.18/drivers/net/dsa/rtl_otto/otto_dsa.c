// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitops.h>
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/inetdevice.h>
#include <linux/mfd/syscon.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/rhashtable.h>

#include <net/arp.h>
#include <net/dsa.h>
#include <net/neighbour.h>
#include <net/netevent.h>
#include <net/nexthop.h>

#include <asm/mach-rtl-otto/mach-rtl-otto.h>

#include "otto_fdb.h"
#include "otto_l2.h"
#include "otto_l3.h"
#include "otto_lag.h"
#include "otto_led.h"
#include "otto_mac.h"
#include "otto_mirror.h"
#include "otto_dsa.h"
#include "otto_pie.h"
#include "otto_qos.h"
#include "otto_rma.h"
#include "otto_stats.h"
#include "otto_stp.h"
#include "otto_tc.h"
#include "otto_vlan.h"

/* Switch interrupts */
#define RTL838X_IMR_GLB				(0x1100)
#define RTL838X_IMR_PORT_LINK_STS_CHG		(0x1104)
#define RTL838X_ISR_GLB_SRC			(0x1148)
#define RTL838X_ISR_PORT_LINK_STS_CHG		(0x114C)
#define RTL839X_IMR_GLB				(0x0064)
#define RTL839X_IMR_PORT_LINK_STS_CHG		(0x0068)
#define RTL839X_ISR_GLB_SRC			(0x009c)
#define RTL839X_ISR_PORT_LINK_STS_CHG		(0x00a0)
#define RTL930X_IMR_GLB				(0xC628)
#define RTL930X_IMR_PORT_LINK_STS_CHG		(0xC62C)
#define RTL930X_ISR_GLB				(0xC658)
#define RTL930X_ISR_PORT_LINK_STS_CHG		(0xC660)
#define RTL931X_IMR_PORT_LINK_STS_CHG		(0x126C)
#define RTL931X_ISR_GLB_SRC			(0x12B4)
#define RTL931X_ISR_PORT_LINK_STS_CHG		(0x12B8)

int otto_dsa_port_from_netdev(const struct net_device *dev, struct otto_dsa_priv *priv)
{
	/* Is the lower network device a DSA user network device of our RTL930X-switch?
	 * Unfortunately we cannot just follow dev->dsa_prt as this is only set for the
	 * DSA conduit device. TODO: since 6.12:
	 *
	 * if(!dsa_user_dev_check(dev)) {
	 *   netdev_info(dev, "%s: not a DSA device.\n", __func__);
	 *   return -EINVAL;
	 * }
	 */

	if (!dev)
		return -EINVAL;

	for (int i = 0; i < priv->r->cpu_port; i++) {
		const struct dsa_port *dp = priv->ports[i].dp;

		if (dp && dp->type == DSA_PORT_TYPE_USER && dp->user == dev)
			return i;
	}

	return -EINVAL;
}

int otto_dsa_num_user_ports(struct otto_dsa_priv *priv)
{
	struct dsa_port *dp;
	int n = 0;

	dsa_switch_for_each_user_port(dp, priv->ds)
		n++;

	return n;
}

/* DSA callbacks */

static enum dsa_tag_protocol otto_dsa_get_tag_protocol(struct dsa_switch *ds,
						       int port,
						       enum dsa_tag_protocol mprot)
{
	/* The switch does not tag the frames, instead internally the header
	 * structure for each packet is tagged accordingly.
	 */
	return DSA_TAG_PROTO_RTL_OTTO;
}

/* Can be called in atomic context */
static void otto_dsa_port_set_host_flood(struct dsa_switch *ds, int port, bool uc, bool mc)
{
	struct otto_dsa_priv *priv = ds->priv;

	scoped_guard(spinlock_bh, &priv->uc_lm_lock)
		priv->ports[port].host_uc_flood = uc;

	otto_l2_port_sync_uc_lm(priv, port);
}

static void otto_dsa_static_move_setup(struct otto_dsa_priv *priv)
{
	/* Forward static FDB moves on standalone ports and trunks
	 * until they join a bridge.
	 */
	for (int i = 0; i <= priv->r->cpu_port; i++)
		otto_l2_port_action_set(priv, priv->l2->port_static_mv_act, i,
					OTTO_L2_ACTION_FORWARD);

	if (priv->l2->trk_static_mv_act) {
		for (int i = 0; i < priv->lag->num_lag_ids; i++)
			otto_l2_port_action_set(priv, priv->l2->trk_static_mv_act, i,
						OTTO_L2_ACTION_FORWARD);
	}
}

static int otto_dsa_83xx_setup(struct dsa_switch *ds)
{
	struct otto_dsa_priv *priv = ds->priv;
	int err;

	pr_debug("%s called\n", __func__);

	for (int i = 0; i < ds->num_ports; i++)
		priv->ports[i].enable = false;
	priv->ports[priv->r->cpu_port].enable = true;

	/* Configure ports so they are disabled by default, but once enabled
	 * they will work in isolated mode (only traffic between port and CPU)
	 * and without address learning.
	 */
	for (int i = 0; i < priv->r->cpu_port; i++) {
		if (priv->ports[i].phy || priv->ports[i].has_pcs) {
			priv->ports[i].pm = BIT_ULL(priv->r->cpu_port);
			priv->iso->set(priv, i, BIT_ULL(i));
			otto_l2_port_sync_uc_lm(priv, i);
			otto_l2_port_set_salrn(priv, i, false);
		}
	}
	priv->iso->set(priv, priv->r->cpu_port, BIT_ULL(priv->r->cpu_port));

	otto_dsa_static_move_setup(priv);

	priv->iso->print_matrix(priv);
	otto_stats_init(priv);
	otto_stats_init_counters(priv);

	otto_l2_83xx_flood_setup(priv);
	otto_vlan_setup(priv);

	otto_rma_setup(priv);

	ds->configure_vlan_while_not_filtering = true;

	priv->l2->learning_setup(priv);

	otto_l2_port_set_salrn(priv, priv->r->cpu_port, false);
	ds->assisted_learning_on_cpu_port = true;

	/* Make sure all frames sent to the switch's MAC are trapped to the CPU-port
	 *  0: FWD, 1: DROP, 2: TRAP2CPU
	 */
	regmap_write(priv->map, priv->l2->self_mac_trap_ctrl, 0x2);

	err = otto_pie_init(priv);
	if (err)
		return err;

	if (priv->pie->cls_flower) {
		err = otto_tc_init(priv);
		if (err)
			return err;
	}

	otto_led_init(priv);

	otto_qos_setup(ds);

	return 0;
}

static int otto_dsa_93xx_setup(struct dsa_switch *ds)
{
	struct otto_dsa_priv *priv = ds->priv;
	int err;

	pr_info("%s called\n", __func__);

	/* Disable all ports except CPU port */
	for (int i = 0; i < ds->num_ports; i++)
		priv->ports[i].enable = false;
	priv->ports[priv->r->cpu_port].enable = true;

	/* Configure ports so they are disabled by default, but once enabled
	 * they will work in isolated mode (only traffic between port and CPU)
	 * and without address learning.
	 */
	for (int i = 0; i < priv->r->cpu_port; i++) {
		if (priv->ports[i].phy || priv->ports[i].has_pcs) {
			priv->ports[i].pm = BIT_ULL(priv->r->cpu_port);
			priv->iso->set(priv, i, BIT_ULL(i));
			otto_l2_port_sync_uc_lm(priv, i);
			otto_l2_port_set_salrn(priv, i, false);
		}
	}
	priv->iso->set(priv, priv->r->cpu_port, BIT_ULL(priv->r->cpu_port));

	otto_dsa_static_move_setup(priv);

	priv->iso->print_matrix(priv);

	otto_stats_init(priv);
	otto_stats_init_counters(priv);

	otto_vlan_setup(priv);

	otto_rma_setup(priv);

	ds->configure_vlan_while_not_filtering = true;

	priv->l2->learning_setup(priv);

	otto_l2_port_set_salrn(priv, priv->r->cpu_port, false);
	ds->assisted_learning_on_cpu_port = true;

	err = otto_pie_init(priv);
	if (err)
		return err;

	err = otto_tc_init(priv);
	if (err)
		return err;

	otto_led_init(priv);

	otto_qos_setup(ds);

	return 0;
}

static int otto_dsa_port_enable(struct dsa_switch *ds, int port, struct phy_device *phydev)
{
	struct otto_dsa_priv *priv = ds->priv;

	pr_debug("%s: %x %d", __func__, (u32)priv, port);
	priv->ports[port].enable = true;

	otto_vlan_port_commit_tags(priv, port);

	if (dsa_is_cpu_port(ds, port))
		return 0;

	/* add port to switch mask of CPU_PORT */
	priv->iso->enable(priv, priv->r->cpu_port, port);

	/* add all other ports in the same bridge to switch mask of port */
	priv->iso->set(priv, port, priv->ports[port].pm);
	otto_l3_isolation_changed(priv);

	return 0;
}

static void otto_dsa_port_disable(struct dsa_switch *ds, int port)
{
	struct otto_dsa_priv *priv = ds->priv;

	pr_debug("%s %x: %d", __func__, (u32)priv, port);
	/* you can only disable user ports */
	if (!dsa_is_user_port(ds, port))
		return;

	/* remove port from switch mask of CPU_PORT */
	priv->iso->disable(priv, priv->r->cpu_port, port);

	/* remove all other ports from switch mask of port */
	priv->iso->set(priv, port, 0);

	priv->ports[port].enable = false;
	otto_l3_isolation_changed(priv);
}

/* A bridge with an ageing time of 0 learns no addresses */
static bool otto_dsa_port_learns(const struct otto_dsa_port *p)
{
	return (p->cached_flags & BR_LEARNING) && !p->ageing_off;
}

/* On a locked port, trap frames with an unknown source address to the CPU, so that
 * an authenticator can inspect them and add an FDB entry. With MAB, the bridge adds
 * a locked entry for such an address itself. Drop frames whose source address was
 * learned on another port: the bridge drops them as well, without moving the entry.
 * The switch does not know a locked entry, so with MAB in the bridge the learning
 * ports trap the first frame of an address that is new to them or moves to them.
 * It shows the bridge that the address has moved there.
 */
static void otto_dsa_port_sync_sa_action(struct otto_dsa_priv *priv, int port, bool mab)
{
	unsigned long flags = priv->ports[port].cached_flags;
	enum otto_l2_action new_sa = OTTO_L2_ACTION_FORWARD;
	enum otto_l2_action move = OTTO_L2_ACTION_FORWARD;

	if (flags & BR_PORT_LOCKED) {
		new_sa = OTTO_L2_ACTION_TRAP2CPU;
		move = OTTO_L2_ACTION_DROP;
	} else if (mab && otto_dsa_port_learns(&priv->ports[port])) {
		new_sa = OTTO_L2_ACTION_TRAP2CPU;
		move = OTTO_L2_ACTION_TRAP2CPU;
	}

	otto_l2_port_action_set(priv, priv->l2->port_new_sa_fwd, port, new_sa);
	otto_l2_port_action_set(priv, priv->l2->port_mv_act, port, move);
}

/* Each port of the bridge once, with the MAB state of the whole bridge */
static void otto_dsa_bridge_sync_sa_action(struct otto_dsa_priv *priv, const struct net_device *br)
{
	struct dsa_port *dp;
	bool mab = false;

	dsa_switch_for_each_user_port(dp, priv->ds)
		if (priv->ports[dp->index].bridge_dev == br &&
		    priv->ports[dp->index].cached_flags & BR_PORT_MAB)
			mab = true;

	dsa_switch_for_each_user_port(dp, priv->ds)
		if (priv->ports[dp->index].bridge_dev == br)
			otto_dsa_port_sync_sa_action(priv, dp->index, mab);
}

static int otto_dsa_set_ageing_time(struct dsa_switch *ds, unsigned int msec)
{
	struct otto_dsa_priv *priv = ds->priv;
	unsigned long shortest = 0;
	struct dsa_port *dp;

	dsa_switch_for_each_user_port(dp, ds) {
		struct otto_dsa_port *p = &priv->ports[dp->index];
		unsigned long age;
		bool learns;

		if (!p->bridge_dev)
			continue;

		age = br_get_ageing_time(p->bridge_dev);
		shortest = min_not_zero(shortest, age);
		if (p->ageing_off == !age)
			continue;

		p->ageing_off = !age;
		otto_dsa_bridge_sync_sa_action(priv, p->bridge_dev);
		learns = otto_dsa_port_learns(p);
		otto_l2_port_set_salrn(priv, dp->index,
				       learns && !(p->cached_flags & BR_PORT_LOCKED));
		priv->l2->enable_learning(priv, dp->index, learns);
		if (!age)
			otto_dsa_fast_age(priv, dp->index, -1);
	}

	/* The register is for all bridges, and 0 is no ageing at all there, which is
	 * also what much less than a second is rounded to. DSA gives the shortest
	 * time of the bridges, but not if this one has 0.
	 */
	if (!msec)
		msec = jiffies_to_msecs(clock_t_to_jiffies(shortest));

	return msec ? priv->l2->set_ageing_time(priv, max(msec, 1000U)) : 0;
}

/* The addresses of the switch itself are static entries of the CPU port. While a
 * port is locked, trap frames from them, or they would pass that port.
 */
static void otto_dsa_sync_own_sa_trap(struct otto_dsa_priv *priv)
{
	bool locked = false;

	for (int i = 0; i < priv->r->cpu_port; i++)
		if (priv->ports[i].cached_flags & BR_PORT_LOCKED)
			locked = true;

	otto_l2_port_action_set(priv, priv->l2->port_static_mv_act, priv->r->cpu_port,
				locked ? OTTO_L2_ACTION_TRAP2CPU : OTTO_L2_ACTION_FORWARD);
}

static void otto_dsa_update_port_member(struct otto_dsa_priv *priv, int port,
					const struct net_device *bridge_dev, bool join)
					__must_hold(&priv->reg_mutex)
{
	otto_iso_update_port_member(priv, port, bridge_dev, join);
	otto_l3_isolation_changed(priv);
}

static int otto_dsa_port_bridge_join(struct dsa_switch *ds, int port, struct dsa_bridge bridge,
				     bool *tx_fwd_offload, struct netlink_ext_ack *extack)
{
	struct net_device *brport = dsa_port_to_bridge_port(dsa_to_port(ds, port));
	struct otto_dsa_priv *priv = ds->priv;
	int proto, group, err;

	pr_debug("%s %x: %d", __func__, (u32)priv, port);

	proto = otto_vlan_bridge_proto(priv, bridge.dev, extack);
	if (proto < 0)
		return proto;

	mutex_lock(&priv->reg_mutex);

	err = otto_vlan_bridge_vid_get(priv, bridge.num, extack);
	if (err) {
		mutex_unlock(&priv->reg_mutex);
		return err;
	}

	/* reset to default flags for new net_bridge_port */
	priv->ports[port].isolated = false;
	priv->ports[port].cached_flags = 0;
	/* DSA hands down neither MAB nor BR_ISOLATED, which a LAG can have before a member joins */
	if (brport && br_port_flag_is_set(brport, BR_PORT_MAB))
		priv->ports[port].cached_flags = BR_PORT_MAB;
	if (brport && br_port_flag_is_set(brport, BR_ISOLATED)) {
		priv->ports[port].isolated = true;
		priv->ports[port].cached_flags |= BR_ISOLATED;
	}

	if (proto == ETH_P_8021AD) {
		priv->vlan->port_qinq_set(priv, port, true);
		priv->ports[port].qinq = true;
	}

	scoped_guard(spinlock_bh, &priv->uc_lm_lock)
		priv->ports[port].bridged = true;
	priv->ports[port].bridge_dev = bridge.dev;
	priv->ports[port].ageing_off = !br_get_ageing_time(bridge.dev);
	otto_fdb_port_nexthops_unpin(priv, port);
	otto_vlan_port_commit_pvid(priv, port);

	otto_dsa_update_port_member(priv, port, bridge.dev, true);

	/* The bridge moves a static entry unless it is sticky: let it see the frame */
	otto_l2_port_action_set(priv, priv->l2->port_static_mv_act, port,
				OTTO_L2_ACTION_TRAP2CPU);
	group = otto_lag_find_group_from_port(priv, port);
	if (priv->l2->trk_static_mv_act && group >= 0)
		otto_l2_port_action_set(priv, priv->l2->trk_static_mv_act, group,
					OTTO_L2_ACTION_TRAP2CPU);

	otto_l2_port_sync_uc_lm(priv, port);

	/* Set to disabled in all MSTs, common code will take care of CIST */
	otto_stp_port_non_cist_states_set(priv, port, BR_STATE_DISABLED);

	mutex_unlock(&priv->reg_mutex);
	otto_l3_bridge_changed(priv);

	return 0;
}

static void otto_dsa_port_bridge_leave(struct dsa_switch *ds, int port, struct dsa_bridge bridge)
{
	struct otto_dsa_priv *priv = ds->priv;
	int group;

	pr_debug("%s %x: %d", __func__, (u32)priv, port);

	mutex_lock(&priv->reg_mutex);

	otto_dsa_update_port_member(priv, port, bridge.dev, false);

	if (priv->ports[port].qinq) {
		priv->vlan->port_qinq_set(priv, port, false);
		priv->ports[port].qinq = false;
	}

	scoped_guard(spinlock_bh, &priv->uc_lm_lock)
		priv->ports[port].bridged = false;
	priv->ports[port].bridge_dev = NULL;
	priv->ports[port].ageing_off = false;
	otto_l3_port_changed(priv, port);
	otto_vlan_port_commit_pvid(priv, port);

	otto_l2_port_action_set(priv, priv->l2->port_static_mv_act, port,
				OTTO_L2_ACTION_FORWARD);
	group = otto_lag_find_group_from_port(priv, port);
	if (priv->l2->trk_static_mv_act && group >= 0) {
		bool bridged = false;

		for (int i = 0; i < priv->r->cpu_port; i++) {
			if ((priv->lags_port_members[group] & BIT_ULL(i)) &&
			    priv->ports[i].bridged) {
				bridged = true;
				break;
			}
		}
		if (!bridged)
			otto_l2_port_action_set(priv, priv->l2->trk_static_mv_act, group,
						OTTO_L2_ACTION_FORWARD);
	}

	otto_l2_port_sync_uc_lm(priv, port);

	/* Set to forwarding in all MSTs, common code will take care of CIST */
	otto_stp_port_non_cist_states_set(priv, port, BR_STATE_FORWARDING);

	otto_vlan_bridge_vid_put(priv, bridge.num);
	mutex_unlock(&priv->reg_mutex);
	otto_l3_bridge_changed(priv);

	/* A failed join leaves without DSA clearing the flags of the port */
	priv->ports[port].cached_flags = 0;
	otto_dsa_port_sync_sa_action(priv, port, false);
	otto_dsa_sync_own_sa_trap(priv);
	/* The port may have been the last one with MAB */
	otto_dsa_bridge_sync_sa_action(priv, bridge.dev);
	otto_fdb_vlan_macs_changed(priv);
}

static int otto_dsa_port_vlan_protocol(struct dsa_switch *ds, int port, u16 proto,
				       struct netlink_ext_ack *extack)
{
	struct otto_dsa_priv *priv = ds->priv;

	if (proto == (priv->ports[port].qinq ? ETH_P_8021AD : ETH_P_8021Q))
		return 0;

	NL_SET_ERR_MSG_MOD(extack, "VLAN protocol can't be changed on a bridge with switch ports");
	return -EINVAL;
}

/* Queue a recheck for the old port before FDB replaces the entry. */
void otto_dsa_fdb_port_changed(struct otto_dsa_priv *priv, int old_port)
				__must_hold(&priv->reg_mutex)
{
	otto_l3_port_changed(priv, old_port);
}

/* Queue the update after clearing the member bits and before reselecting
 * the primary port. The caller still holds reg_mutex.
 */
void otto_dsa_lag_member_removed(struct otto_dsa_priv *priv, int port)
				__must_hold(&priv->reg_mutex)
{
	otto_l3_port_changed(priv, port);
}

/* Drop the learnt entries of @port, in VLAN @vid, or in all of them for -1 */
int otto_dsa_fast_age(struct otto_dsa_priv *priv, int port, int vid)
{
	int err;

	if (!priv->l2->fast_age)
		return -EOPNOTSUPP;

	scoped_guard(mutex, &priv->reg_mutex)
		err = priv->l2->fast_age(priv, port, vid);

	otto_l3_fast_aged(priv);

	return err;
}

void rtldsa_port_fast_age(struct dsa_switch *ds, int port)
{
	otto_dsa_fast_age(ds->priv, port, -1);
}

static int otto_dsa_port_pre_bridge_flags(struct dsa_switch *ds, int port,
					  struct switchdev_brport_flags flags,
					  struct netlink_ext_ack *extack)
{
	struct otto_dsa_priv *priv = ds->priv;
	unsigned long features = BR_ISOLATED | BR_PORT_LOCKED | BR_PORT_MAB | BR_LEARNING;

	pr_debug("%s: %d %lX\n", __func__, port, flags.val);

	if (priv->l2->enable_flood)
		features |= BR_FLOOD;
	if (priv->l2->enable_mcast_flood)
		features |= BR_MCAST_FLOOD;
	if (priv->l2->enable_bcast_flood)
		features |= BR_BCAST_FLOOD;
	if (flags.mask & ~(features))
		return -EINVAL;

	return 0;
}

/* dsa_port_fast_age() is DSA internal, repeat its bridge notification here. */
static void otto_dsa_port_fast_age_notify(struct dsa_port *dp)
{
	struct net_device *brport_dev = dsa_port_to_bridge_port(dp);
	struct switchdev_notifier_fdb_info info = {
		.vid = 0, /* all VLANs */
	};

	rtldsa_port_fast_age(dp->ds, dp->index);

	if (!brport_dev)
		return;

	call_switchdev_notifiers(SWITCHDEV_FDB_FLUSH_TO_BRIDGE, brport_dev,
				 &info.info, NULL);
}

static int otto_dsa_port_bridge_flags(struct dsa_switch *ds, int port,
				      struct switchdev_brport_flags flags,
				      struct netlink_ext_ack *extack)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct dsa_port *dp = dsa_to_port(ds, port);
	unsigned long cached_flags;

	pr_debug("%s: %d %lX\n", __func__, port, flags.val);

	priv->ports[port].cached_flags &= ~flags.mask;
	priv->ports[port].cached_flags |= flags.val & flags.mask;

	cached_flags = priv->ports[port].cached_flags;

	if (cached_flags & BR_PORT_LOCKED) {
		/* A locked port must not learn addresses on its own, and the
		 * entries it learned before are no longer authorized.
		 */
		otto_l2_port_set_salrn(priv, port, false);

		if (flags.mask & BR_PORT_LOCKED)
			otto_dsa_port_fast_age_notify(dp);
	} else {
		otto_l2_port_set_salrn(priv, port, otto_dsa_port_learns(&priv->ports[port]));
	}

	if ((flags.mask & BR_FLOOD) && priv->l2->enable_flood)
		priv->l2->enable_flood(priv, port, !!(cached_flags & BR_FLOOD));

	if (flags.mask & (BR_PORT_LOCKED | BR_PORT_MAB | BR_LEARNING)) {
		const struct net_device *br = priv->ports[port].bridge_dev;

		if (br)
			otto_dsa_bridge_sync_sa_action(priv, br);
		else
			otto_dsa_port_sync_sa_action(priv, port, false);
	}
	if (flags.mask & BR_PORT_LOCKED)
		otto_dsa_sync_own_sa_trap(priv);

	priv->l2->enable_learning(priv, port, otto_dsa_port_learns(&priv->ports[port]));

	if ((flags.mask & BR_MCAST_FLOOD) && priv->l2->enable_mcast_flood)
		priv->l2->enable_mcast_flood(priv, port, !!(cached_flags & BR_MCAST_FLOOD));

	if ((flags.mask & BR_BCAST_FLOOD) && priv->l2->enable_bcast_flood)
		priv->l2->enable_bcast_flood(priv, port, !!(cached_flags & BR_BCAST_FLOOD));

	if (flags.mask & BR_ISOLATED) {
		struct net_device *bridge_dev = dsa_port_bridge_dev_get(dp);

		priv->ports[port].isolated = !!(cached_flags & BR_ISOLATED);

		mutex_lock(&priv->reg_mutex);
		otto_dsa_update_port_member(priv, port, bridge_dev, true);
		mutex_unlock(&priv->reg_mutex);
	}

	return 0;
}

static int otto_dsa_port_vlan_filtering(struct dsa_switch *ds, int port,
					bool vlan_filtering,
					struct netlink_ext_ack *extack)
{
	struct otto_dsa_priv *priv = ds->priv;
	int err;

	err = otto_vlan_port_filtering(ds, port, vlan_filtering, extack);
	if (err)
		return err;

	otto_l3_bridge_changed(priv);
	otto_l3_isolation_changed(priv);
	otto_fdb_vlan_macs_changed(priv);

	return 0;
}

static const struct dsa_switch_ops rtldsa_83xx_switch_ops = {
	.get_tag_protocol	= otto_dsa_get_tag_protocol,
	.setup			= otto_dsa_83xx_setup,

	.phylink_get_caps	= otto_mac_phylink_get_caps,

	.get_strings		= otto_stats_get_strings,
	.get_ethtool_stats	= otto_stats_get_ethtool,
	.get_sset_count		= otto_stats_get_sset_count,
	.get_eth_phy_stats	= otto_stats_get_eth_phy,
	.get_eth_mac_stats	= otto_stats_get_eth_mac,
	.get_eth_ctrl_stats	= otto_stats_get_eth_ctrl,
	.get_rmon_stats		= otto_stats_get_rmon,
	.get_stats64		= otto_stats_get64,
	.get_pause_stats	= otto_stats_get_pause,

	.port_enable		= otto_dsa_port_enable,
	.port_disable		= otto_dsa_port_disable,

	.port_change_mtu	= otto_mac_port_change_mtu,
	.port_max_mtu		= otto_mac_port_max_mtu,

	.support_eee		= otto_mac_support_eee,
	.set_mac_eee		= otto_mac_set_eee,

	.set_ageing_time	= otto_dsa_set_ageing_time,
	.port_bridge_join	= otto_dsa_port_bridge_join,
	.port_bridge_leave	= otto_dsa_port_bridge_leave,
	.port_stp_state_set	= otto_stp_port_state_set,
	.port_fast_age		= rtldsa_port_fast_age,
	.port_mst_state_set	= otto_stp_port_mst_state_set,

	.port_vlan_filtering	= otto_dsa_port_vlan_filtering,
	.port_vlan_protocol	= otto_dsa_port_vlan_protocol,
	.port_vlan_add		= otto_vlan_port_add,
	.port_vlan_del		= otto_vlan_port_del,
	.port_vlan_fast_age	= otto_vlan_port_fast_age,
	.vlan_msti_set		= otto_vlan_msti_set,

	.port_fdb_add		= otto_fdb_port_add,
	.port_fdb_del		= otto_fdb_port_del,
	.port_fdb_dump		= otto_fdb_port_dump,

	.port_mdb_add		= otto_fdb_port_mdb_add,
	.port_mdb_del		= otto_fdb_port_mdb_del,

	.port_mirror_add	= otto_mirror_port_add,
	.port_mirror_del	= otto_mirror_port_del,

	.port_lag_change	= otto_lag_port_change,
	.port_lag_join		= otto_lag_port_join,
	.port_lag_leave		= otto_lag_port_leave,

	.port_pre_bridge_flags	= otto_dsa_port_pre_bridge_flags,
	.port_bridge_flags	= otto_dsa_port_bridge_flags,
	.port_set_host_flood	= otto_dsa_port_set_host_flood,

	.cls_flower_add		= otto_tc_cls_flower_add,
	.cls_flower_del		= otto_tc_cls_flower_del,
	.cls_flower_stats	= otto_tc_cls_flower_stats,

	.devlink_param_get	= otto_l3_devlink_param_get,
	.devlink_param_set	= otto_l3_devlink_param_set,
};

static const struct dsa_switch_ops rtldsa_93xx_switch_ops = {
	.get_tag_protocol	= otto_dsa_get_tag_protocol,
	.setup			= otto_dsa_93xx_setup,

	.phylink_get_caps	= otto_mac_phylink_get_caps,

	.get_strings		= otto_stats_get_strings,
	.get_ethtool_stats	= otto_stats_get_ethtool,
	.get_sset_count		= otto_stats_get_sset_count,
	.get_eth_phy_stats	= otto_stats_get_eth_phy,
	.get_eth_mac_stats	= otto_stats_get_eth_mac,
	.get_eth_ctrl_stats	= otto_stats_get_eth_ctrl,
	.get_rmon_stats		= otto_stats_get_rmon,
	.get_stats64		= otto_stats_get64,
	.get_pause_stats	= otto_stats_get_pause,

	.port_enable		= otto_dsa_port_enable,
	.port_disable		= otto_dsa_port_disable,

	.port_change_mtu	= otto_mac_port_change_mtu,
	.port_max_mtu		= otto_mac_port_max_mtu,

	.support_eee		= otto_mac_support_eee,
	.set_mac_eee		= otto_mac_set_eee,

	.set_ageing_time	= otto_dsa_set_ageing_time,
	.port_bridge_join	= otto_dsa_port_bridge_join,
	.port_bridge_leave	= otto_dsa_port_bridge_leave,
	.port_stp_state_set	= otto_stp_port_state_set,
	.port_fast_age		= rtldsa_port_fast_age,
	.port_mst_state_set	= otto_stp_port_mst_state_set,

	.port_vlan_filtering	= otto_dsa_port_vlan_filtering,
	.port_vlan_protocol	= otto_dsa_port_vlan_protocol,
	.port_vlan_add		= otto_vlan_port_add,
	.port_vlan_del		= otto_vlan_port_del,
	.port_vlan_fast_age	= otto_vlan_port_fast_age,
	.vlan_msti_set		= otto_vlan_msti_set,

	.port_fdb_add		= otto_fdb_port_add,
	.port_fdb_del		= otto_fdb_port_del,
	.port_fdb_dump		= otto_fdb_port_dump,

	.port_mdb_add		= otto_fdb_port_mdb_add,
	.port_mdb_del		= otto_fdb_port_mdb_del,

	.port_mirror_add	= otto_mirror_port_add,
	.port_mirror_del	= otto_mirror_port_del,

	.port_lag_change	= otto_lag_port_change,
	.port_lag_join		= otto_lag_port_join,
	.port_lag_leave		= otto_lag_port_leave,

	.port_pre_bridge_flags	= otto_dsa_port_pre_bridge_flags,
	.port_bridge_flags	= otto_dsa_port_bridge_flags,
	.port_set_host_flood	= otto_dsa_port_set_host_flood,

	.port_setup_tc		= otto_tc_port_setup_tc,
	.cls_flower_add		= otto_tc_cls_flower_add,
	.cls_flower_del		= otto_tc_cls_flower_del,
	.cls_flower_stats	= otto_tc_cls_flower_stats,

	.devlink_param_get	= otto_l3_devlink_param_get,
	.devlink_param_set	= otto_l3_devlink_param_set,

	.port_get_default_prio	= otto_qos_port_get_default_prio,
	.port_set_default_prio	= otto_qos_port_set_default_prio,
	.port_get_dscp_prio	= otto_qos_port_get_dscp_prio,
	.port_add_dscp_prio	= otto_qos_port_add_dscp_prio,
	.port_del_dscp_prio	= otto_qos_port_del_dscp_prio,
	.port_get_apptrust	= otto_qos_port_get_apptrust,
	.port_set_apptrust	= otto_qos_port_set_apptrust,
};

/*
 * A port with a PHY and without in-band status takes its link state from
 * phylib, which polls the PHY once a second. Reporting a MAC link loss to
 * phylink would make it take the link down and then straight back up from the
 * PHY state of the last poll, until the next poll reads the link as down. Let
 * phylib read the PHY now instead, which also reports a new link without
 * waiting for the poll.
 *
 * With in-band status, phylink takes the link state also from the PCS, and
 * needs the MAC link change to resolve the link again when the PCS comes up
 * after the PHY. The SFP ports have no PHY in the device tree, so the PHY of
 * an SFP module, which goes away with the module, is not used here.
 */
static void otto_dsa_port_link_change(struct dsa_switch *ds, int port,
				      const struct otto_dsa_port *p, bool up)
{
	struct dsa_port *dp = dsa_to_port(ds, port);

	if (p->phy && !p->inband && dp->user && dp->user->phydev)
		phy_mac_interrupt(dp->user->phydev);
	else
		dsa_port_phylink_mac_change(ds, port, up);
}

static irqreturn_t otto_dsa_switch_irq(int irq, void *dev_id)
{
	struct dsa_switch *ds = dev_id;
	struct otto_dsa_priv *priv;
	u32 link, ports;

	priv = ds->priv;

	for (int i = 0; i < DIV_ROUND_UP(priv->r->cpu_port + 1, 32); i++) {
		if (regmap_read(priv->map, priv->r->isr_port_link_sts_chg + i * 4,
				&ports))
			break;

		/* Acknowledge only the status bits read above. */
		if (regmap_write(priv->map, priv->r->isr_port_link_sts_chg + i * 4,
				 ports))
			break;

		/* read latched */
		if (regmap_read(priv->map, priv->mac->link_sts + i * 4, &link))
			break;
		if (regmap_read(priv->map, priv->mac->link_sts + i * 4, &link))
			break;

		for (int port = i * 32; port < (i + 1) * 32 && port < priv->r->cpu_port; port++)
			if (ports & BIT(port % 32))
				otto_dsa_port_link_change(ds, port, &priv->ports[port],
							  link & BIT(port % 32));
	}

	return IRQ_HANDLED;
}

static void otto_dsa_switch_irq_disable(struct otto_dsa_priv *priv)
{
	const u32 masks[2] = { 0 };

	/* Stop the device from asserting the shared IRQ before releasing it. */
	regmap_bulk_write(priv->map, priv->r->imr_port_link_sts_chg, masks,
			  DIV_ROUND_UP(priv->r->cpu_port + 1, 32));

	if (priv->r->imr_glb)
		regmap_write(priv->map, priv->r->imr_glb, 0);
}

static bool otto_dsa_phy_load_deferred(struct phy_device *phydev)
{
	struct device *d = &phydev->mdio.dev;

	if (d->driver)
		return false;

	return driver_deferred_probe_check_state(d) == -EPROBE_DEFER;
}

static bool otto_dsa_phys_load_deferred(void)
{
	struct device_node *phy_node;
	struct phy_device *phydev;
	struct device_node *dn;
	bool deferred;

	for_each_node_by_name(dn, "port") {
		if (!of_device_is_available(dn))
			continue;

		phy_node = of_parse_phandle(dn, "phy-handle", 0);
		if (!phy_node)
			continue;

		phydev = of_phy_find_device(phy_node);
		of_node_put(phy_node);
		if (!phydev)
			continue;

		deferred = otto_dsa_phy_load_deferred(phydev);
		put_device(&phydev->mdio.dev);

		if (deferred) {
			of_node_put(dn);
			return true;
		}
	}

	return false;
}

/*
 * TODO: This check is usually built into the DSA initialization functions. After carving
 * out the mdio driver from the ethernet driver, there are two drivers that must be loaded
 * before the DSA setup can start. This driver has severe issues with handling of deferred
 * probing. For now provide this function for early dependency checks.
 */
static int otto_dsa_ethernet_loaded(struct platform_device *pdev)
{
	struct platform_device *eth_pdev;
	struct device_node *port_np;
	struct device_node *eth_np;
	int ret = -EPROBE_DEFER;

	for_each_node_with_property(port_np, "ethernet") {
		eth_np = of_parse_phandle(port_np, "ethernet", 0);
		if (!eth_np)
			continue;

		eth_pdev = of_find_device_by_node(eth_np);
		of_node_put(eth_np);

		if (!eth_pdev)
			continue;

		if (eth_pdev->dev.driver)
			ret = 0;

		put_device(&eth_pdev->dev);
	}

	return ret;
}

static int otto_dsa_mdio_loaded(void)
{
	struct device_node *dn;

	/* Check if all buses of the Realtek MDIO controller are registered. */
	dn = of_find_compatible_node(NULL, NULL, "realtek,otto-mdio");
	if (!of_device_is_available(dn)) {
		of_node_put(dn);
		return -ENODEV;
	}

	for_each_child_of_node_scoped(dn, bn) {
		struct mii_bus *bus = of_mdio_find_bus(bn);

		if (!bus) {
			of_node_put(dn);
			return -EPROBE_DEFER;
		}
		put_device(&bus->dev);
	}
	of_node_put(dn);

	return 0;
}

static int otto_dsa_ports_probe(struct otto_dsa_priv *priv)
{
	struct device_node *ports __free(device_node) =
		of_get_child_by_name(priv->dev->of_node, "ethernet-ports");
	struct device_node *led_node __free(device_node) =
		otto_led_find_node(priv);
	struct device_node *phy_node;
	u32 pn;

	if (!ports) {
		dev_err(priv->dev, "No ethernet-ports node in DTS\n");
		return -ENODEV;
	}

	for_each_available_child_of_node_scoped(ports, dn) {
		const char *managed;
		int err;

		if (of_property_read_u32(dn, "reg", &pn))
			continue;

		if (pn > priv->r->cpu_port) {
			dev_err(priv->dev, "Port node %u is beyond the CPU port\n", pn);
			continue;
		}

		phy_node = of_parse_phandle(dn, "phy-handle", 0);
		priv->ports[pn].phy = !!phy_node;
		of_node_put(phy_node);
		priv->ports[pn].has_pcs = fwnode_property_present(of_fwnode_handle(dn),
								  "pcs-handle");
		if (pn != priv->r->cpu_port && !priv->ports[pn].phy && !priv->ports[pn].has_pcs) {
			dev_err(priv->dev, "Port node %d has neither pcs-handle nor phy-handle\n", pn);
			continue;
		}

		err = otto_led_port_probe(priv, led_node, dn, pn);
		if (err)
			return err;

		/* In-band status as phylink reads it */
		if (!of_property_read_string(dn, "managed", &managed) &&
		    !strcmp(managed, "in-band-status"))
			priv->ports[pn].inband = true;
	}

	return 0;
}

static int otto_dsa_sw_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct otto_dsa_cfg *r;
	struct otto_dsa_priv *priv;
	int err = 0;

	pr_debug("Probing RTL838X switch device\n");
	if (!pdev->dev.of_node) {
		dev_err(dev, "No DT found\n");
		return -EINVAL;
	}

	if (otto_dsa_phys_load_deferred())
		return -EPROBE_DEFER;

	err = otto_dsa_ethernet_loaded(pdev);
	if (err)
		return err;

	err = otto_table_loaded();
	if (err)
		return dev_err_probe(dev, err, "no switch table access\n");

	r = device_get_match_data(&pdev->dev);
	priv = devm_kzalloc(dev, struct_size(priv, msts, r->stp->n_mst - 1), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->r = r;
	priv->iso = r->iso;
	priv->l2 = r->l2;
	priv->lag = r->lag;
	priv->led = r->led;
	priv->mac = r->mac;
	priv->mirror = r->mirror;
	priv->pie = r->pie;
	priv->qos = r->qos;
	priv->rma = r->rma;
	priv->stats = r->stats;
	priv->storm = r->storm;
	priv->stp = r->stp;
	priv->tc = r->tc;
	priv->vlan = r->vlan;
	priv->map = syscon_node_to_regmap(dev->of_node);
	if (IS_ERR(priv->map))
		return dev_err_probe(dev, PTR_ERR(priv->map),
				     "no switch register map\n");

	memset(priv->lag_primary, -1, sizeof(priv->lag_primary));
	err = otto_l2_table_init(priv);
	if (err)
		return dev_err_probe(dev, err, "no L2 table\n");
	err = otto_fdb_init(dev, priv);
	if (err)
		return err;

	priv->ds = devm_kzalloc(dev, sizeof(*priv->ds), GFP_KERNEL);
	if (!priv->ds)
		return -ENOMEM;

	priv->ds->dev = dev;
	priv->ds->priv = priv;
	/* VLAN-unaware bridges have an FDB of their own each, in their reserved VID.
	 * VLAN-aware bridges do not: the switch looks addresses up by VID and MAC,
	 * so those with the same VID share its entries. An address that shows up in
	 * two of them is found behind the port it was last seen on, and port
	 * isolation drops the frames the other bridge has for it.
	 */
	priv->ds->fdb_isolation = true;
	/* Bridge numbers stay below the user ports and the arrays; the pool of
	 * reserved VIDs is what limits the offloaded bridges
	 */
	priv->ds->max_num_bridges = min_t(unsigned int, priv->r->cpu_port,
					  OTTO_DSA_MAX_BRIDGES - 1);
	priv->ds->ops = priv->r->switch_ops;
	priv->ds->phylink_mac_ops = priv->mac->phylink_ops;
	priv->ds->num_lag_ids = priv->lag->num_lag_ids;
	priv->ds->num_ports = priv->r->cpu_port + 1;

	priv->dev = dev;
	dev_set_drvdata(dev, priv);

	spin_lock_init(&priv->uc_lm_lock);

	err = devm_mutex_init(dev, &priv->reg_mutex);
	if (err)
		return err;

	err = devm_mutex_init(dev, &priv->counters_lock);
	if (err)
		return err;

	priv->family_id = soc_info.family;
	priv->stp->init(priv);
	priv->irq_mask = GENMASK_ULL(priv->r->cpu_port - 1, 0);

	err = otto_dsa_mdio_loaded();
	if (err)
		return err;

	err = otto_dsa_ports_probe(priv);
	if (err)
		return err;

	priv->wq = create_singlethread_workqueue("rtl83xx");
	if (!priv->wq) {
		dev_err(dev, "Error creating workqueue: %d\n", err);
		return -ENOMEM;
	}

	/* The error path cancels it even if setup() never queued it */
	INIT_DELAYED_WORK(&priv->counters_work, otto_stats_poll_counters);

	err = dsa_register_switch(priv->ds);
	if (err) {
		dev_err(dev, "Error registering switch: %d\n", err);
		goto err_register_switch;
	}

	/* dsa_to_port returns dsa_port from the port list in
	 * dsa_switch_tree, the tree is built when the switch
	 * is registered by dsa_register_switch
	 */
	for (int i = 0; i <= priv->r->cpu_port; i++)
		priv->ports[i].dp = dsa_to_port(priv->ds, i);

	/* Enable link and media change interrupts. Are the SERDES masks needed? */
	regmap_write_bits(priv->map, priv->r->isr_glb_src, 3, 3);

	for (int i = 0; i < DIV_ROUND_UP(priv->r->cpu_port + 1, 32); i++) {
		u32 mask = priv->irq_mask >> (i * 32);

		regmap_write(priv->map, priv->r->isr_port_link_sts_chg + i * 4, mask);
		regmap_write(priv->map, priv->r->imr_port_link_sts_chg + i * 4, mask);
	}

	priv->link_state_irq = platform_get_irq(pdev, 0);
	pr_info("LINK state irq: %d\n", priv->link_state_irq);
	err = request_irq(priv->link_state_irq, otto_dsa_switch_irq,
			  IRQF_SHARED, "rtldsa-link-state", priv->ds);
	if (err) {
		dev_err(dev, "Error setting up switch interrupt.\n");
		/* Need to free allocated switch here */
	} else {
		priv->link_state_irq_requested = true;
	}

	/* Enable the global interrupt mask where one exists. */
	if (priv->r->imr_glb)
		regmap_write(priv->map, priv->r->imr_glb, 1);

	otto_l2_get_ageing_time(priv);

	otto_qos_init(priv);

	/* Clear all destination ports for mirror groups */
	for (int i = 0; i < 4; i++)
		priv->mirror_group_ports[i] = -1;

	err = otto_fdb_vlan_macs_start(priv);
	if (err)
		goto err_register_l3;

	err = otto_l3_probe(dev, priv);
	if (err)
		goto err_vlan_macs;
	err = otto_l3_devlink_register(priv);
	if (err)
		dev_warn(dev, "L3 devlink parameters unavailable (%d)\n", err);

	otto_rma_setup_global(priv);

	otto_fdb_dbgfs_init(priv);

	if (priv->lag->switch_init)
		priv->lag->switch_init(priv);

	otto_stats_dbgfs_init(priv);

	return 0;

err_vlan_macs:
	otto_fdb_vlan_macs_stop(priv);
err_register_l3:
	otto_dsa_switch_irq_disable(priv);
	if (priv->link_state_irq_requested)
		free_irq(priv->link_state_irq, priv->ds);
	dsa_unregister_switch(priv->ds);
err_register_switch:
	cancel_delayed_work_sync(&priv->counters_work);
	otto_tc_cleanup(priv);
	destroy_workqueue(priv->wq);

	return err;
}

static void otto_dsa_sw_remove(struct platform_device *pdev)
{
	struct otto_dsa_priv *priv = platform_get_drvdata(pdev);

	if (!priv)
		return;

	pr_debug("Removing platform driver for rtl83xx-sw\n");

	/* Stop debugfs readers before tearing down the switch. */
	otto_stats_dbgfs_remove(priv);

	/* unregister notifiers which will create workqueue entries with
	 * references to the switch structures. Also stop self-arming delayed
	 * work items to avoid them still accessing the DSA structures
	 * when they are getting shut down.
	 */
	otto_fdb_vlan_macs_stop(priv);
	otto_l3_remove(priv);
	cancel_delayed_work_sync(&priv->counters_work);

	otto_dsa_switch_irq_disable(priv);
	if (priv->link_state_irq_requested)
		free_irq(priv->link_state_irq, priv->ds);
	dsa_unregister_switch(priv->ds);

	otto_tc_cleanup(priv);

	destroy_workqueue(priv->wq);

	dev_set_drvdata(&pdev->dev, NULL);
}

static u32 rtl930x_read_debug_reg(struct otto_dsa_priv *priv, u32 reg)
{
	u32 val;

	if (regmap_read(priv->map, reg, &val))
		return 0;
	return val;
}

void rtl9300_dump_debug(struct otto_dsa_priv *priv)
{
	u16 r = RTL930X_STAT_PRVTE_DROP_COUNTER0;

	for (int i = 0; i < 10; i++) {
		pr_debug("# %d %08x %08x %08x %08x %08x %08x %08x %08x\n", i * 8,
			 rtl930x_read_debug_reg(priv, r),
			 rtl930x_read_debug_reg(priv, r + 4),
			 rtl930x_read_debug_reg(priv, r + 8),
			 rtl930x_read_debug_reg(priv, r + 12),
			 rtl930x_read_debug_reg(priv, r + 16),
			 rtl930x_read_debug_reg(priv, r + 20),
			 rtl930x_read_debug_reg(priv, r + 24),
			 rtl930x_read_debug_reg(priv, r + 28));
		r += 32;
	}
	pr_debug("# %08x %08x %08x %08x %08x\n",
		 rtl930x_read_debug_reg(priv, r),
		 rtl930x_read_debug_reg(priv, r + 4),
		 rtl930x_read_debug_reg(priv, r + 8),
		 rtl930x_read_debug_reg(priv, r + 12),
		 rtl930x_read_debug_reg(priv, r + 16));
	priv->iso->print_matrix(priv);
	pr_debug("RTL930X_L2_PORT_SABLK_CTRL: %08x, RTL930X_L2_PORT_DABLK_CTRL %08x\n",
		 rtl930x_read_debug_reg(priv, RTL930X_L2_PORT_SABLK_CTRL),
		 rtl930x_read_debug_reg(priv, RTL930X_L2_PORT_DABLK_CTRL));
}

static const struct otto_dsa_cfg otto_dsa_838x_cfg = {
	.switch_ops = &rtldsa_83xx_switch_ops,
	.cpu_port = RTL838X_CPU_PORT,
	.isr_glb_src = RTL838X_ISR_GLB_SRC,
	.isr_port_link_sts_chg = RTL838X_ISR_PORT_LINK_STS_CHG,
	.imr_port_link_sts_chg = RTL838X_IMR_PORT_LINK_STS_CHG,
	.imr_glb = RTL838X_IMR_GLB,
	.port_ignore = 0x1f,

	.iso = &otto_iso_838x_cfg,
	.l2 = &otto_l2_838x_cfg,
	.lag = &otto_lag_838x_cfg,
	.mac = &otto_mac_838x_cfg,
	.led = &otto_led_838x_cfg,
	.mirror = &otto_mirror_838x_cfg,
	.pie = &otto_pie_838x_cfg,
	.qos = &otto_qos_838x_cfg,
	.stats = &otto_stats_838x_cfg,
	.rma = &otto_rma_838x_cfg,
	.stp = &otto_stp_838x_cfg,
	.tc = &otto_tc_838x_cfg,
	.vlan = &otto_vlan_838x_cfg,
};

static const struct otto_dsa_cfg otto_dsa_839x_cfg = {
	.switch_ops = &rtldsa_83xx_switch_ops,
	.cpu_port = RTL839X_CPU_PORT,
	.isr_glb_src = RTL839X_ISR_GLB_SRC,
	.isr_port_link_sts_chg = RTL839X_ISR_PORT_LINK_STS_CHG,
	.imr_port_link_sts_chg = RTL839X_IMR_PORT_LINK_STS_CHG,
	.imr_glb = RTL839X_IMR_GLB,
	.port_ignore = 0x3f,

	.iso = &otto_iso_839x_cfg,
	.l2 = &otto_l2_839x_cfg,
	.lag = &otto_lag_839x_cfg,
	.mac = &otto_mac_839x_cfg,
	.mirror = &otto_mirror_839x_cfg,
	.pie = &otto_pie_839x_cfg,
	.qos = &otto_qos_839x_cfg,
	.stats = &otto_stats_839x_cfg,
	.rma = &otto_rma_839x_cfg,
	.stp = &otto_stp_839x_cfg,
	.tc = &otto_tc_839x_cfg,
	.vlan = &otto_vlan_839x_cfg,
};

static const struct otto_dsa_cfg otto_dsa_930x_cfg = {
	.switch_ops = &rtldsa_93xx_switch_ops,
	.cpu_port = RTL930X_CPU_PORT,
	.isr_glb_src = RTL930X_ISR_GLB,
	.isr_port_link_sts_chg = RTL930X_ISR_PORT_LINK_STS_CHG,
	.imr_port_link_sts_chg = RTL930X_IMR_PORT_LINK_STS_CHG,
	.imr_glb = RTL930X_IMR_GLB,
	.port_ignore = 0x3f,

	.iso = &otto_iso_930x_cfg,
	.l2 = &otto_l2_930x_cfg,
	.lag = &otto_lag_930x_cfg,
	.led = &otto_led_930x_cfg,
	.mac = &otto_mac_930x_cfg,
	.mirror = &otto_mirror_930x_cfg,
	.pie = &otto_pie_930x_cfg,
	.qos = &otto_qos_930x_cfg,
	.stats = &otto_stats_930x_cfg,
	.storm = &otto_storm_930x_cfg,
	.rma = &otto_rma_930x_cfg,
	.stp = &otto_stp_930x_cfg,
	.tc = &otto_tc_930x_cfg,
	.vlan = &otto_vlan_930x_cfg,
};

static const struct otto_dsa_cfg otto_dsa_931x_cfg = {
	.switch_ops = &rtldsa_93xx_switch_ops,
	.cpu_port = RTL931X_CPU_PORT,
	.isr_glb_src = RTL931X_ISR_GLB_SRC,
	.isr_port_link_sts_chg = RTL931X_ISR_PORT_LINK_STS_CHG,
	.imr_port_link_sts_chg = RTL931X_IMR_PORT_LINK_STS_CHG,
	/* imr_glb does not exist on RTL931X */
	.port_ignore = 0x3f,

	.iso = &otto_iso_931x_cfg,
	.l2 = &otto_l2_931x_cfg,
	.lag = &otto_lag_931x_cfg,
	.led = &otto_led_931x_cfg,
	.mac = &otto_mac_931x_cfg,
	.mirror = &otto_mirror_931x_cfg,
	.pie = &otto_pie_931x_cfg,
	.qos = &otto_qos_931x_cfg,
	.stats = &otto_stats_931x_cfg,
	.storm = &otto_storm_931x_cfg,
	.rma = &otto_rma_931x_cfg,
	.stp = &otto_stp_931x_cfg,
	.tc = &otto_tc_931x_cfg,
	.vlan = &otto_vlan_931x_cfg,
};

static const struct of_device_id rtl83xx_switch_of_ids[] = {
	{
		.compatible = "realtek,rtl8380-switch",
		.data = &otto_dsa_838x_cfg,
	},
	{
		.compatible = "realtek,rtl8392-switch",
		.data = &otto_dsa_839x_cfg,
	},
	{
		.compatible = "realtek,rtl9301-switch",
		.data = &otto_dsa_930x_cfg,
	},
	{
		.compatible = "realtek,rtl9311-switch",
		.data = &otto_dsa_931x_cfg,
	},
	{ /* sentinel */ }
};

MODULE_DEVICE_TABLE(of, rtl83xx_switch_of_ids);

static struct platform_driver rtl83xx_switch_driver = {
	.probe  = otto_dsa_sw_probe,
	.remove = otto_dsa_sw_remove,
	.driver = {
		.name = "rtl83xx-switch",
		.pm = NULL,
		.of_match_table = rtl83xx_switch_of_ids,
	},
};

module_platform_driver(rtl83xx_switch_driver);

MODULE_AUTHOR("B. Koblitz");
MODULE_DESCRIPTION("RTL83XX SoC Switch Driver");
MODULE_LICENSE("GPL");
