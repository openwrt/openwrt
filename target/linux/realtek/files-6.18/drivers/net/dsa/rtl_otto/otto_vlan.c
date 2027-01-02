// SPDX-License-Identifier: GPL-2.0-only

#include <asm/mach-rtl-otto/mach-rtl-otto.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/regmap.h>
#include <net/dsa.h>

#include "otto_dsa.h"
#include "otto_fdb.h"
#include "otto_vlan.h"
#include "otto_stp.h"

/* VLAN register definitions private to this translation unit. */
#define RTL838X_VLAN_PORT_AFT			(0x3A00)
#define RTL838X_VLAN_PROFILE(idx)		(0x3A88 + ((idx) << 2))
#define RTL838X_VLAN_PORT_PB_VLAN		(0x3C00)
#define RTL838X_VLAN_L2_LEARN_EN(i)		(i)
#define RTL838X_VLAN_L2_UNKN_MC_FLD(pmsk)	(pmsk << 1)
#define RTL838X_VLAN_IP4_UNKN_MC_FLD(pmsk)	(pmsk << 10)
#define RTL838X_VLAN_IP6_UNKN_MC_FLD(pmsk)	(pmsk << 19)
#define RTL838X_VLAN_L2_LEARN_EN_R(p)		(p & RTL838X_VLAN_L2_LEARN_EN(1))
#define RTL838X_VLAN_L2_UNKN_MC_FLD_PMSK(p)	((p >> 1) & (MAX_MC_PMASKS - 1))
#define RTL838X_VLAN_IP4_UNKN_MC_FLD_PMSK(p)	((p >> 10) & (MAX_MC_PMASKS - 1))
#define RTL838X_VLAN_IP6_UNKN_MC_FLD_PMSK(p)	((p >> 19) & (MAX_MC_PMASKS - 1))
#define RTL839X_VLAN_PORT_AFT			(0x2600)
#define RTL839X_VLAN_PROFILE(idx)		(0x25C0 + (((idx) << 3)))
#define RTL839X_VLAN_PORT_PB_VLAN		(0x26D8)
#define RTL839X_VLAN_L2_LEARN_EN(i)		(i)
#define RTL839X_VLAN_L2_UNKN_MC_FLD(pmsk)	(pmsk << 1)
#define RTL839X_VLAN_IP4_UNKN_MC_FLD(pmsk)	(pmsk << 13)
#define RTL839X_VLAN_IP6_UNKN_MC_FLD(pmsk)	(pmsk)
#define RTL839X_VLAN_L2_LEARN_EN_R(p)		(p[1] & RTL839X_VLAN_L2_LEARN_EN(1))
#define RTL839X_VLAN_L2_UNKN_MC_FLD_PMSK(p)	((p[1] >> 1) & (MAX_MC_PMASKS - 1))
#define RTL839X_VLAN_IP4_UNKN_MC_FLD_PMSK(p)	((p[1] >> 13) & (MAX_MC_PMASKS - 1))
#define RTL839X_VLAN_IP6_UNKN_MC_FLD_PMSK(p)	((p[0]) & (MAX_MC_PMASKS - 1))
#define RTL930X_VLAN_PORT_AFT			(0x8260)
#define RTL930X_VLAN_PROFILE_SET(idx)		(0x9c60 + (((idx) * 20)))
#define RTL930X_VLAN_PORT_PB_VLAN		(0x82D8)
#define RTL930X_VLAN_L2_UNKN_MC_FLD(pmsk)	(pmsk)
#define RTL930X_VLAN_IP4_UNKN_MC_FLD(pmsk)	(pmsk)
#define RTL930X_VLAN_IP6_UNKN_MC_FLD(pmsk)	(pmsk)
#define RTL930X_VLAN_L2_LEARN_EN_R(p)		(p[0] & (3 << 21))
#define RTL930X_VLAN_L2_UNKN_MC_FLD_PMSK(p)	(p[2] & RTL930X_MC_PMASK_ALL_PORTS)
#define RTL930X_VLAN_IP4_UNKN_MC_FLD_PMSK(p)	(p[3] & RTL930X_MC_PMASK_ALL_PORTS)
#define RTL930X_VLAN_IP6_UNKN_MC_FLD_PMSK(p)	(p[4] & RTL930X_MC_PMASK_ALL_PORTS)
#define RTL931X_VLAN_PORT_AFT			(0x9400)
#define RTL931X_VLAN_PROFILE_SET(idx)		(0x9800 + (((idx) * 28)))
#define RTL931X_VLAN_PORT_IGR_CTRL		(0x94E8)
#define RTL931X_VLAN_L2_UNKN_MC_FLD_H(pmsk)	(((u64)pmsk) >> 32)
#define RTL931X_VLAN_L2_UNKN_MC_FLD_L(pmsk)	(pmsk & GENMASK_ULL(31, 0))
#define RTL931X_VLAN_IP4_UNKN_MC_FLD_H(pmsk)	(((u64)pmsk) >> 32)
#define RTL931X_VLAN_IP4_UNKN_MC_FLD_L(pmsk)	(pmsk & GENMASK_ULL(31, 0))
#define RTL931X_VLAN_IP6_UNKN_MC_FLD_H(pmsk)	(((u64)pmsk) >> 32)
#define RTL931X_VLAN_IP6_UNKN_MC_FLD_L(pmsk)	(pmsk & GENMASK_ULL(31, 0))
#define RTL931X_VLAN_L2_LEARN_EN_R(p)		(p[0] & (3 << 14))
#define RTL931X_VLAN_L2_UNKN_MC_FLD_PMSK(p)	((((u64)p[1]) << 32 | p[2]) & RTL931X_MC_PMASK_ALL_PORTS)
#define RTL931X_VLAN_IP4_UNKN_MC_FLD_PMSK(p)	((((u64)p[3]) << 32 | p[4]) & RTL931X_MC_PMASK_ALL_PORTS)
#define RTL931X_VLAN_IP6_UNKN_MC_FLD_PMSK(p)	((((u64)p[5]) << 32 | p[6]) & RTL931X_MC_PMASK_ALL_PORTS)
#define RTL838X_VLAN_PORT_FWD			(0x3A78)
#define RTL839X_VLAN_PORT_FWD			(0x27AC)
#define RTL930X_VLAN_PORT_FWD			(0x834C)
#define RTL931X_VLAN_PORT_FWD			(0x95CC)

#define RTL838X_VLAN_PORT_TAG_STS_UNTAG				0x0
#define RTL838X_VLAN_PORT_TAG_STS_TAGGED			0x1
#define RTL838X_VLAN_PORT_TAG_KEEP_FORMAT			0x1

/* port 0-28 */
#define RTL838X_VLAN_PORT_TAG_STS_CTRL(port) \
	(RTL838X_VLAN_PORT_TAG_STS_CTRL_BASE + (port << 2))

#define RTL838X_VLAN_PORT_TAG_STS_CTRL_EGR_P_ITAG_KEEP_MASK	GENMASK(9, 8)
#define RTL838X_VLAN_PORT_TAG_STS_CTRL_IGR_P_ITAG_KEEP_MASK	GENMASK(5, 4)
#define RTL838X_VLAN_PORT_TAG_STS_CTRL_OTAG_STS_MASK		GENMASK(3, 2)
#define RTL838X_VLAN_PORT_TAG_STS_CTRL_ITAG_STS_MASK		GENMASK(1, 0)

#define RTL838X_VLAN_PORT_OTAG_TPID_CMP_MSK(port)		(0xD574 + ((port) << 7))

#define RTL839X_VLAN_PORT_TAG_STS_UNTAG				0x0
#define RTL839X_VLAN_PORT_TAG_STS_TAGGED			0x1

/* port 0-52 */
#define RTL839X_VLAN_PORT_TAG_STS_CTRL(port) \
	(RTL839X_VLAN_PORT_TAG_STS_CTRL_BASE + (port << 2))
#define RTL839X_VLAN_PORT_TAG_STS_CTRL_OTAG_STS_MASK		GENMASK(7, 6)
#define RTL839X_VLAN_PORT_TAG_STS_CTRL_ITAG_STS_MASK		GENMASK(5, 4)
#define RTL839X_VLAN_PORT_TAG_STS_CTRL_EGR_P_ITAG_KEEP_MASK	GENMASK(2, 2)
#define RTL839X_VLAN_PORT_TAG_STS_CTRL_IGR_P_ITAG_KEEP_MASK	GENMASK(0, 0)

#define RTL839X_VLAN_PORT_OTAG_TPID_CMP_MSK(port)		(0x8048 + ((port) << 7))

#define RTL930X_VLAN_PORT_TAG_STS_INTERNAL			0x0
#define RTL930X_VLAN_PORT_TAG_STS_UNTAG				0x1
#define RTL930X_VLAN_PORT_TAG_STS_TAGGED			0x2

/* port 0-28 */
#define RTL930X_VLAN_PORT_TAG_STS_CTRL(port) \
	(RTL930X_VLAN_PORT_TAG_STS_CTRL_BASE + (port << 2))
#define RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_OTAG_STS_MASK	GENMASK(7, 6)
#define RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_ITAG_STS_MASK	GENMASK(5, 4)
#define RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_P_ITAG_KEEP_MASK	GENMASK(2, 2)
#define RTL930X_VLAN_PORT_TAG_STS_CTRL_IGR_P_ITAG_KEEP_MASK	GENMASK(0, 0)

#define RTL930X_VLAN_TAG_TPID_CTRL(idx)				(0xC7AC + ((idx) << 2))
#define RTL930X_VLAN_PORT_ITAG_TPID_CMP_MSK(port)		(0x327C + ((port) << 6))
#define RTL930X_VLAN_PORT_OTAG_TPID_CMP_MSK(port)		(0x3280 + ((port) << 6))
#define RTL930X_VLAN_PORT_EGR_TPID_CTRL(port)			(0xCE98 + ((port) << 2))
#define RTL930X_VLAN_PORT_EGR_TPID_OTPID_IDX			GENMASK(5, 4)
#define RTL930X_VLAN_PORT_EGR_TPID_OTPID_KEEP			BIT(3)

#define RTL931X_VLAN_TAG_TPID_CTRL(idx)				(0x13FC + ((idx) << 2))
#define RTL931X_VLAN_PORT_OTAG_TPID_CMP_MSK(port)		(0x600C + ((port) << 7))
#define RTL931X_VLAN_PORT_ITAG_TPID_CMP_MSK(port)		(0x6010 + ((port) << 7))
#define RTL931X_PKT_ENCAP_MISC_CTRL				(0x4FCC)
#define RTL931X_PKT_ENCAP_MISC_CTRL_EVC_TCAM_EN			BIT(0)

#define RTL931X_VLAN_PORT_TAG_STS_INTERNAL			0x0
#define RTL931X_VLAN_PORT_TAG_STS_UNTAG				0x1
#define RTL931X_VLAN_PORT_TAG_STS_TAGGED			0x2

/* port 0-56 */
#define RTL931X_VLAN_PORT_TAG_CTRL(port) \
	(RTL931X_VLAN_PORT_TAG_CTRL_BASE + (port << 2))
#define RTL931X_VLAN_PORT_TAG_EGR_OTAG_STS_MASK			GENMASK(13, 12)
#define RTL931X_VLAN_PORT_TAG_EGR_ITAG_STS_MASK			GENMASK(11, 10)
#define RTL931X_VLAN_PORT_TAG_EGR_ITAG_KEEP_MASK		GENMASK(8, 8)
#define RTL931X_VLAN_PORT_TAG_IGR_ITAG_KEEP_MASK		GENMASK(6, 6)

#define RTLDSA_VLAN_PORT_AFT_ITAG_UNTAG		BIT(1)
#define RTLDSA_VLAN_PORT_AFT_OTAG_UNTAG		BIT(3)
#define RTLDSA_VLAN_PORT_AFT_ALL		GENMASK(3, 0)

/*
 * Every port is a member of VID 0 for the frames the CPU sends, see
 * otto_vlan_setup(). A port without PVID in a VLAN-filtering bridge must not
 * flood its untagged frames there, so it accepts only tagged ones, outer tagged
 * ones as an 802.1ad port.
 */
static void otto_vlan_port_untagged_set(struct otto_dsa_priv *priv, int port)
{
	struct otto_dsa_port *p = &priv->ports[port];
	u32 aft = RTLDSA_VLAN_PORT_AFT_ALL;

	if (!priv->vlan->port_aft || port == priv->r->cpu_port)
		return;

	if (p->bridged && p->vlan_filtering && !p->pvid)
		aft &= ~(p->qinq ? RTLDSA_VLAN_PORT_AFT_OTAG_UNTAG :
				   RTLDSA_VLAN_PORT_AFT_ITAG_UNTAG);

	regmap_write(priv->map, priv->vlan->port_aft + (port << 2), aft);
}

/* The VID the switch looks up the addresses of a database with */
u16 otto_vlan_db_vid(struct otto_dsa_priv *priv, const struct dsa_db *db, u16 vid)
{
	lockdep_assert_held(&priv->reg_mutex);

	if (vid || db->type != DSA_DB_BRIDGE || db->bridge.num >= OTTO_DSA_MAX_BRIDGES)
		return vid;

	return priv->bridge_vid[db->bridge.num];
}

/*
 * The VID the switch learns and forwards the frames routed through @dev in,
 * for the gateway's next hop entry: that of a VLAN upper, the reserved VID of
 * a bridge without VLAN filtering, or 0 for a standalone port. A VLAN upper
 * of such a bridge has none, as the bridge forwards its tagged frames in the
 * reserved VID, and nor has a VID from the reserved range, which belongs to a
 * bridge. Nor has a bridge with VLAN filtering itself: its frames go in its
 * PVID, and the driver is not told when that changes.
 */
int otto_vlan_l3_vid(struct otto_dsa_priv *priv, const struct net_device *dev)
{
	const struct net_device *lower = dev;
	struct dsa_port *dp;
	u16 vid = 0;

	if (is_vlan_dev(dev)) {
		vid = vlan_dev_vlan_id(dev);
		lower = vlan_dev_real_dev(dev);
	}

	if (vid >= OTTO_VLAN_RSV_START)
		return -EOPNOTSUPP;

	if (!netif_is_bridge_master(lower))
		return vid;

	/* A bridge the switch does not offload forwards in software, and its
	 * VIDs may be another bridge's here
	 */
	dsa_switch_for_each_user_port(dp, priv->ds) {
		unsigned int num = dsa_port_bridge_num_get(dp);

		if (dsa_port_bridge_dev_get(dp) != lower || num >= OTTO_DSA_MAX_BRIDGES ||
		    !priv->bridge_vid[num])
			continue;

		if (br_vlan_enabled(lower))
			return vid ?: -EOPNOTSUPP;

		return vid ? -EOPNOTSUPP : priv->bridge_vid[num];
	}

	return -EOPNOTSUPP;
}

/*
 * A bridge takes a VID from the pool with its first port here and gives it
 * back with its last one, whether it filters VLANs or not: its entries without
 * a VID stay in that VID when VLAN filtering changes. The number of bridges
 * DSA numbers does not depend on the pool; with none left, a bridge stays in
 * software (-EOPNOTSUPP).
 */
int otto_vlan_bridge_vid_get(struct otto_dsa_priv *priv, unsigned int num,
			     struct netlink_ext_ack *extack)
{
	unsigned int slot;

	lockdep_assert_held(&priv->reg_mutex);
	if (WARN_ON(!num || num >= OTTO_DSA_MAX_BRIDGES))
		return -EINVAL;

	if (!priv->bridge_vid_ports[num]) {
		slot = find_first_zero_bit(&priv->bridge_vids_used, OTTO_VLAN_BRIDGE_VIDS);
		if (slot >= OTTO_VLAN_BRIDGE_VIDS) {
			NL_SET_ERR_MSG_MOD(extack, "No reserved VID left for another bridge");
			return -EOPNOTSUPP;
		}
		set_bit(slot, &priv->bridge_vids_used);
		priv->bridge_vid[num] = OTTO_VLAN_RSV_START + slot;
	}
	priv->bridge_vid_ports[num]++;

	return 0;
}

void otto_vlan_bridge_vid_put(struct otto_dsa_priv *priv, unsigned int num)
{
	lockdep_assert_held(&priv->reg_mutex);
	if (WARN_ON(!num || num >= OTTO_DSA_MAX_BRIDGES || !priv->bridge_vid_ports[num]))
		return;

	if (--priv->bridge_vid_ports[num])
		return;

	clear_bit(priv->bridge_vid[num] - OTTO_VLAN_RSV_START, &priv->bridge_vids_used);
	priv->bridge_vid[num] = 0;
}

static bool otto_vlan_port_unaware(struct otto_dsa_priv *priv, int port)
{
	return port != priv->r->cpu_port && !priv->ports[port].vlan_filtering;
}

/* A VLAN-unaware bridge forwards the tags of a frame as they are */
void otto_vlan_port_commit_tags(struct otto_dsa_priv *priv, int port)
{
	if (priv->ports[port].qinq && !otto_vlan_port_unaware(priv, port)) {
		priv->vlan->port_qinq_set(priv, port, true);
		return;
	}

	priv->vlan->port_keep_tag_set(priv, port, 0, 1);
	if (priv->ports[port].bridged && otto_vlan_port_unaware(priv, port))
		regmap_set_bits(priv->map, priv->vlan->port_tag_ctrl + (port << 2),
				priv->vlan->port_tag_keep);
}

static void otto_vlan_port_member_set(struct otto_dsa_priv *priv, int port, u16 vid, bool member)
{
	struct otto_vlan_info info;

	priv->vlan->tables_read(vid, &info);
	if (member) {
		info.member_ports |= BIT_ULL(port);
		info.untagged_ports |= BIT_ULL(port);
	} else {
		info.member_ports &= ~BIT_ULL(port);
		info.untagged_ports &= ~BIT_ULL(port);
	}
	priv->vlan->set_untagged(vid, info.untagged_ports);
	priv->vlan->set_tagged(vid, &info);
}

/*
 * A port is a member of a reserved VID only while its bridge is VLAN-unaware.
 * Otherwise frames tagged with that VID would pass its ingress filter.
 */
static void otto_vlan_port_set_unaware_vid(struct otto_dsa_priv *priv, int port, u16 vid)
{
	struct otto_dsa_port *p = &priv->ports[port];

	if (p->unaware_vid == vid)
		return;

	if (p->unaware_vid)
		otto_vlan_port_member_set(priv, port, p->unaware_vid, false);
	if (vid)
		otto_vlan_port_member_set(priv, port, vid, true);
	p->unaware_vid = vid;
}

/*
 * Bring the hardware in line with the PVID and the bridge state of the port.
 * The PVID only counts with VLAN filtering. Without it, a port puts all frames,
 * tagged or not, into the reserved VID of its bridge, or into VID 0 if it has
 * no bridge.
 */
void otto_vlan_port_commit_pvid(struct otto_dsa_priv *priv, int port)
{
	struct dsa_port *dp = dsa_to_port(priv->ds, port);
	bool unaware = otto_vlan_port_unaware(priv, port);
	unsigned int num = dsa_port_bridge_num_get(dp);
	u16 unaware_vid = 0;

	if (unaware && priv->ports[port].bridged && num < OTTO_DSA_MAX_BRIDGES)
		unaware_vid = priv->bridge_vid[num];
	otto_vlan_port_set_unaware_vid(priv, port, unaware_vid);

	priv->vlan->port_pvid_set(priv, port, unaware ? unaware_vid : priv->ports[port].pvid,
				  unaware);
	otto_vlan_port_commit_tags(priv, port);
	otto_vlan_port_untagged_set(priv, port);
}

static void otto_vlan_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid)
{
	priv->ports[port].pvid = pvid;
	otto_vlan_port_commit_pvid(priv, port);
}

static void otto_vlan_set_igr_filter(struct otto_dsa_priv *priv, int port,
				     enum igr_filter state)
{
	u32 reg = priv->vlan->port_igr_fltr + (port / 16) * 4;
	u32 shift = (port % 16) * 2;

	regmap_write_bits(priv->map, reg, GENMASK(1, 0) << shift,
			  (u32)(state & 0x3) << shift);
}

/* Initialize all VLANS */
void otto_vlan_setup(struct otto_dsa_priv *priv)
{
	struct otto_vlan_info info = {
		.l2_tunnel_list_id = -1,
	};

	pr_info("In %s\n", __func__);

	priv->vlan->profile_setup(priv, 0);
	priv->vlan->profile_dump(priv, 0);

	if (priv->vlan->qinq_setup)
		priv->vlan->qinq_setup(priv);

	/* Initialize normal VLANs 1-4095. Their untagged ports keep what they
	 * held at boot until a bridge writes the VLAN, and frames routed into the
	 * VLAN of an upper of a standalone port, which never joins one, would
	 * leave untagged.
	 */
	for (int i = 1; i < MAX_VLANS; i++) {
		priv->vlan->set_tagged(i, &info);
		priv->vlan->set_untagged(i, 0);
	}

	/*
	 * Initialize the special VLAN 0 and reset PVIDs. The CPU port PVID
	 * is applied to packets from the CPU for untagged destinations,
	 * regardless if the actual ingress VID. Any port with untagged
	 * egress VLAN(s) must therefore be a member of VLAN 0 to support
	 * CPU port as ingress when VLAN filtering is enabled.
	 */
	for (int i = 0; i <= priv->r->cpu_port; i++) {
		otto_vlan_port_pvid_set(priv, i, 0);
		info.member_ports |= BIT_ULL(i);
	}
	priv->vlan->set_tagged(0, &info);

	/* The ports join these with otto_vlan_port_set_unaware_vid() */
	info.member_ports = BIT_ULL(priv->r->cpu_port);
	for (int i = OTTO_VLAN_RSV_START; i < MAX_VLANS; i++)
		priv->vlan->set_tagged(i, &info);

	/* Set forwarding action based on inner VLAN tag. Ports start without
	 * VLAN filtering, and DSA reports only a change of it.
	 */
	for (int i = 0; i < priv->r->cpu_port; i++) {
		priv->vlan->fwd_on_inner(priv, i, true);
		otto_vlan_set_igr_filter(priv, i, IGR_FORWARD);
		priv->vlan->set_egr_filter(priv, i, EGR_DISABLE);
	}
}

/* RTL838x VLAN operations */
static void otto_vlan_838x_set_egr_filter(struct otto_dsa_priv *priv, int port,
					  enum egr_filter state)
{
	regmap_write_bits(priv->map, RTL838X_VLAN_PORT_EGR_FLTR + (((port / 29) << 2)),
			  BIT(port % 0x1d), (u32)(state & 0x1) << (port % 0x1d));
}

static void otto_vlan_838x_tables_read(u32 vlan, struct otto_vlan_info *info)
{
	u32 buf[2];
	u32 untag;
	u32 v;

	otto_table_read(RTL8380_TBL_VLAN, vlan, &buf);
	info->member_ports = buf[0];
	v = buf[1];
	pr_debug("VLAN_READ %d: %016llx %08x\n", vlan, info->member_ports, v);

	info->profile_id = v & 0x7;
	info->hash_mc_fid = !!(v & 0x8);
	info->hash_uc_fid = !!(v & 0x10);
	info->fid = (v >> 5) & 0x3f;

	otto_table_read(RTL8380_TBL_UNTAG, vlan, &untag);
	info->untagged_ports = untag;
}

static void otto_vlan_838x_set_tagged(u32 vlan, struct otto_vlan_info *info)
{
	u32 buf[2];
	u32 v;

	buf[0] = info->member_ports;

	v = info->profile_id;
	v |= info->hash_mc_fid ? 0x8 : 0;
	v |= info->hash_uc_fid ? 0x10 : 0;
	v |= ((u32)info->fid) << 5;
	buf[1] = v;

	otto_table_write(RTL8380_TBL_VLAN, vlan, &buf);
}

static void otto_vlan_838x_set_untagged(u32 vlan, u64 portmask)
{
	u32 buf[1];

	buf[0] = portmask & RTL838X_MC_PMASK_ALL_PORTS;

	otto_table_write(RTL8380_TBL_UNTAG, vlan, &buf);
}

/* Sets the L2 forwarding to be based on either the inner VLAN tag or the outer
 */
static void otto_vlan_838x_port_forward_on_inner(struct otto_dsa_priv *priv, int port, bool is_set)
{
	regmap_assign_bits(priv->map, RTL838X_VLAN_PORT_FWD,
			   BIT(port), !is_set);
}

static int otto_vlan_838x_profile_get(struct otto_dsa_priv *priv, int idx,
				      struct otto_vlan_profile *profile)
{
	u32 p;

	if (idx < 0 || idx > RTL838X_VLAN_PROFILE_MAX)
		return -EINVAL;

	regmap_read(priv->map, RTL838X_VLAN_PROFILE(idx), &p);

	*profile = (struct otto_vlan_profile) {
		.l2_learn = RTL838X_VLAN_L2_LEARN_EN_R(p),
		.unkn_mc_fld.pmsks_idx = {
			.l2 = RTL838X_VLAN_L2_UNKN_MC_FLD_PMSK(p),
			.ip = RTL838X_VLAN_IP4_UNKN_MC_FLD_PMSK(p),
			.ip6 = RTL838X_VLAN_IP6_UNKN_MC_FLD_PMSK(p),
		},
		.pmsk_is_idx = 1,
	};

	return 0;
}

static void otto_vlan_838x_profile_setup(struct otto_dsa_priv *priv, int profile)
{
	u32 p = RTL838X_VLAN_L2_LEARN_EN(1) |
		RTL838X_VLAN_L2_UNKN_MC_FLD(MC_PMASK_UNKN_MC_IDX) |
		RTL838X_VLAN_IP4_UNKN_MC_FLD(MC_PMASK_UNKN_MC_IDX) |
		RTL838X_VLAN_IP6_UNKN_MC_FLD(MC_PMASK_UNKN_MC_IDX);

	regmap_write(priv->map, RTL838X_VLAN_PROFILE(profile), p);
}

static void otto_vlan_838x_port_keep_tag_set(struct otto_dsa_priv *priv, int port, bool keep_outer,
					     bool keep_inner)
{
	regmap_write(priv->map, RTL838X_VLAN_PORT_TAG_STS_CTRL(port),
		     FIELD_PREP(RTL838X_VLAN_PORT_TAG_STS_CTRL_OTAG_STS_MASK,
				keep_outer ? RTL838X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL838X_VLAN_PORT_TAG_STS_UNTAG) |
		     FIELD_PREP(RTL838X_VLAN_PORT_TAG_STS_CTRL_ITAG_STS_MASK,
				keep_inner ? RTL838X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL838X_VLAN_PORT_TAG_STS_UNTAG));
}

/* RTL838x, RTL839x and RTL930x place each PVID above its two mode bits.
 * The PVID applies to untagged and priority-tagged frames, or to all of them.
 */
static void otto_vlan_pb_vlan_set(struct otto_dsa_priv *priv, u32 reg, u16 pvid, bool all_frames)
{
	u32 mode = all_frames ? PBVLAN_MODE_ALL_PKT : PBVLAN_MODE_UNTAG_AND_PRITAG;
	u32 val = FIELD_PREP(GENMASK(1, 0), mode) | FIELD_PREP(GENMASK(13, 2), pvid) |
		  FIELD_PREP(GENMASK(15, 14), mode) | FIELD_PREP(GENMASK(27, 16), pvid);

	regmap_write_bits(priv->map, reg, GENMASK(27, 0), val);
}

static void otto_vlan_838x_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid,
					 bool all_frames)
{
	otto_vlan_pb_vlan_set(priv, RTL838X_VLAN_PORT_PB_VLAN + (port << 2), pvid,
			      all_frames);
}

static void otto_vlan_838x_port_qinq_set(struct otto_dsa_priv *priv, int port, bool enable)
{
	otto_vlan_838x_port_forward_on_inner(priv, port, !enable);
	regmap_write(priv->map, RTL838X_VLAN_PORT_OTAG_TPID_CMP_MSK(port), enable ? BIT(0) : 0);

	if (!enable) {
		otto_vlan_838x_port_keep_tag_set(priv, port, false, true);
		return;
	}

	regmap_write(priv->map, RTL838X_VLAN_PORT_TAG_STS_CTRL(port),
		     FIELD_PREP(RTL838X_VLAN_PORT_TAG_STS_CTRL_OTAG_STS_MASK,
				RTL838X_VLAN_PORT_TAG_STS_TAGGED) |
		     FIELD_PREP(RTL838X_VLAN_PORT_TAG_STS_CTRL_ITAG_STS_MASK,
				RTL838X_VLAN_PORT_TAG_STS_UNTAG) |
		     FIELD_PREP(RTL838X_VLAN_PORT_TAG_STS_CTRL_EGR_P_ITAG_KEEP_MASK,
				RTL838X_VLAN_PORT_TAG_KEEP_FORMAT) |
		     FIELD_PREP(RTL838X_VLAN_PORT_TAG_STS_CTRL_IGR_P_ITAG_KEEP_MASK,
				RTL838X_VLAN_PORT_TAG_KEEP_FORMAT));
}

static void otto_vlan_838x_profile_dump(struct otto_dsa_priv *priv, int idx)
{
	struct otto_vlan_profile p;

	if (otto_vlan_838x_profile_get(priv, idx, &p) < 0)
		return;

	dev_dbg(priv->dev,
		"VLAN profile %d: L2 learning: %d, UNKN L2MC FLD PMSK %d, UNKN IPMC FLD PMSK %d, UNKN IPv6MC FLD PMSK: %d\n", idx,
		p.l2_learn, p.unkn_mc_fld.pmsks_idx.l2,
		p.unkn_mc_fld.pmsks_idx.ip, p.unkn_mc_fld.pmsks_idx.ip6);
}

/* RTL839x VLAN operations */
static void otto_vlan_839x_set_egr_filter(struct otto_dsa_priv *priv, int port,
					  enum egr_filter state)
{
	regmap_write_bits(priv->map, RTL839X_VLAN_PORT_EGR_FLTR + (((port >> 5) << 2)),
			  BIT(port % 0x20), (u32)(state & 0x1) << (port % 0x20));
}

static void otto_vlan_839x_tables_read(u32 vlan, struct otto_vlan_info *info)
{
	u32 buf[3], untag[2];
	u32 u, v, w;

	otto_table_read(RTL8390_TBL_VLAN, vlan, &buf);
	u = buf[0];
	v = buf[1];
	w = buf[2];

	info->member_ports = u;
	info->member_ports = (info->member_ports << 21) | ((v >> 11) & 0x1fffff);
	info->profile_id = w >> 30 | ((v & 1) << 2);
	info->hash_mc_fid = !!(v & BIT(1));
	info->hash_uc_fid = !!(v & BIT(2));
	info->fid = (v >> 3) & 0xff;

	otto_table_read(RTL8390_TBL_UNTAG, vlan, &untag);
	u = untag[0];
	v = untag[1];

	info->untagged_ports = u;
	info->untagged_ports = (info->untagged_ports << 21) | ((v >> 11) & 0x1fffff);
}

static void otto_vlan_839x_set_tagged(u32 vlan, struct otto_vlan_info *info)
{
	u32 buf[3];
	u32 u, v, w;

	u = info->member_ports >> 21;
	v = info->member_ports << 11;
	v |= ((u32)info->fid) << 3;
	v |= info->hash_uc_fid ? BIT(2) : 0;
	v |= info->hash_mc_fid ? BIT(1) : 0;
	v |= (info->profile_id & 0x4) ? 1 : 0;
	w = ((u32)(info->profile_id & 3)) << 30;

	buf[0] = u;
	buf[1] = v;
	buf[2] = w;

	otto_table_write(RTL8390_TBL_VLAN, vlan, &buf);
}

static void otto_vlan_839x_set_untagged(u32 vlan, u64 portmask)
{
	u32 buf[2];
	u32 u, v;

	u = portmask >> 21;
	v = portmask << 11;

	buf[0] = u;
	buf[1] = v;

	otto_table_write(RTL8390_TBL_UNTAG, vlan, &buf);
}

/* Sets the L2 forwarding to be based on either the inner VLAN tag or the outer */
static void otto_vlan_839x_port_forward_on_inner(struct otto_dsa_priv *priv, int port, bool is_set)
{
	regmap_assign_bits(priv->map, RTL839X_VLAN_PORT_FWD + (port / 32) * 4,
			   BIT(port % 32), !is_set);
}

static int otto_vlan_839x_profile_get(struct otto_dsa_priv *priv, int idx,
				      struct otto_vlan_profile *profile)
{
	u32 p[2];

	if (idx < 0 || idx > RTL839X_VLAN_PROFILE_MAX)
		return -EINVAL;

	regmap_read(priv->map, RTL839X_VLAN_PROFILE(idx), &p[0]);
	regmap_read(priv->map, RTL839X_VLAN_PROFILE(idx) + 4, &p[1]);

	*profile = (struct otto_vlan_profile) {
		.l2_learn = RTL839X_VLAN_L2_LEARN_EN_R(p),
		.unkn_mc_fld.pmsks_idx = {
			.l2 = RTL839X_VLAN_L2_UNKN_MC_FLD_PMSK(p),
			.ip = RTL839X_VLAN_IP4_UNKN_MC_FLD_PMSK(p),
			.ip6 = RTL839X_VLAN_IP6_UNKN_MC_FLD_PMSK(p),
		},
		.pmsk_is_idx = 1,
	};

	return 0;
}

static void otto_vlan_839x_profile_setup(struct otto_dsa_priv *priv, int profile)
{
	u32 p[2] = { 0, 0 };

	p[1] = RTL839X_VLAN_L2_LEARN_EN(1);
	p[1] |= RTL839X_VLAN_L2_UNKN_MC_FLD(MC_PMASK_UNKN_MC_IDX) |
		RTL839X_VLAN_IP4_UNKN_MC_FLD(MC_PMASK_UNKN_MC_IDX);
	p[0] |= RTL839X_VLAN_IP6_UNKN_MC_FLD(MC_PMASK_UNKN_MC_IDX);

	regmap_write(priv->map, RTL839X_VLAN_PROFILE(profile), p[0]);
	regmap_write(priv->map, RTL839X_VLAN_PROFILE(profile) + 4, p[1]);
}

static void otto_vlan_839x_profile_dump(struct otto_dsa_priv *priv, int idx)
{
	struct otto_vlan_profile p;
	u32 raw[2];

	if (otto_vlan_839x_profile_get(priv, idx, &p) < 0)
		return;

	regmap_read(priv->map, RTL839X_VLAN_PROFILE(idx), &raw[0]);
	regmap_read(priv->map, RTL839X_VLAN_PROFILE(idx) + 4, &raw[1]);

	dev_dbg(priv->dev,
		"VLAN profile %d: L2 learning: %d, UNKN L2MC FLD PMSK %d, UNKN IPMC FLD PMSK %d, UNKN IPv6MC FLD PMSK: %d\n"
		"VLAN profile %d: raw %08x, %08x\n", idx,
		p.l2_learn, p.unkn_mc_fld.pmsks_idx.l2,
		p.unkn_mc_fld.pmsks_idx.ip, p.unkn_mc_fld.pmsks_idx.ip6, idx,
		raw[0], raw[1]);
}

static void otto_vlan_839x_port_keep_tag_set(struct otto_dsa_priv *priv, int port, bool keep_outer,
					     bool keep_inner)
{
	regmap_write(priv->map, RTL839X_VLAN_PORT_TAG_STS_CTRL(port),
		     FIELD_PREP(RTL839X_VLAN_PORT_TAG_STS_CTRL_OTAG_STS_MASK,
				keep_outer ? RTL839X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL839X_VLAN_PORT_TAG_STS_UNTAG) |
		     FIELD_PREP(RTL839X_VLAN_PORT_TAG_STS_CTRL_ITAG_STS_MASK,
				keep_inner ? RTL839X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL839X_VLAN_PORT_TAG_STS_UNTAG));
}

static void otto_vlan_839x_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid,
					 bool all_frames)
{
	otto_vlan_pb_vlan_set(priv, RTL839X_VLAN_PORT_PB_VLAN + (port << 2), pvid,
			      all_frames);
}

static void otto_vlan_839x_port_qinq_set(struct otto_dsa_priv *priv, int port, bool enable)
{
	otto_vlan_839x_port_forward_on_inner(priv, port, !enable);
	regmap_write(priv->map, RTL839X_VLAN_PORT_OTAG_TPID_CMP_MSK(port), enable ? BIT(0) : 0);

	if (!enable) {
		otto_vlan_839x_port_keep_tag_set(priv, port, false, true);
		return;
	}

	regmap_write(priv->map, RTL839X_VLAN_PORT_TAG_STS_CTRL(port),
		     FIELD_PREP(RTL839X_VLAN_PORT_TAG_STS_CTRL_OTAG_STS_MASK,
				RTL839X_VLAN_PORT_TAG_STS_TAGGED) |
		     FIELD_PREP(RTL839X_VLAN_PORT_TAG_STS_CTRL_ITAG_STS_MASK,
				RTL839X_VLAN_PORT_TAG_STS_UNTAG) |
		     RTL839X_VLAN_PORT_TAG_STS_CTRL_EGR_P_ITAG_KEEP_MASK |
		     RTL839X_VLAN_PORT_TAG_STS_CTRL_IGR_P_ITAG_KEEP_MASK);
}

/* RTL930x VLAN operations */
static void otto_vlan_930x_set_egr_filter(struct otto_dsa_priv *priv, int port,
					  enum egr_filter state)
{
	regmap_write_bits(priv->map, RTL930X_VLAN_PORT_EGR_FLTR + (((port / 29) << 2)),
			  BIT(port % 0x1D), (u32)(state & 0x1) << (port % 0x1D));
}

static void otto_vlan_930x_tables_read(u32 vlan, struct otto_vlan_info *info)
{
	u32 buf[2];
	u32 v, w;

	otto_table_read(RTL9300_TBL_VLAN, vlan, &buf);
	v = buf[0];
	w = buf[1];
	pr_debug("VLAN_READ %d: %08x %08x\n", vlan, v, w);

	info->member_ports = v >> 3;
	info->profile_id = (w >> 24) & 7;
	info->hash_mc_fid = !!(w & BIT(27));
	info->hash_uc_fid = !!(w & BIT(28));
	info->fid = ((v & 0x7) << 3) | ((w >> 29) & 0x7);

	otto_table_read(RTL9300_TBL_UNTAG, vlan, &v);

	info->untagged_ports = v >> 3;
}

/* Group mask bits for the IGMP and MLD actions of VLAN_APP_PKT_CTRL */
#define RTLDSA_93XX_VLAN_GROUP_IGMP_MLD	(BIT(2) | BIT(3))

static void otto_vlan_930x_set_tagged(u32 vlan, struct otto_vlan_info *info)
{
	u32 v, w;
	u32 buf[2];

	v = info->member_ports << 3;
	v |= ((u32)info->fid) >> 3;

	w = ((u32)info->fid) << 29;
	w |= info->hash_mc_fid ? BIT(27) : 0;
	w |= info->hash_uc_fid ? BIT(28) : 0;
	w |= info->profile_id << 24;
	w |= RTLDSA_93XX_VLAN_GROUP_IGMP_MLD << 16;

	buf[0] = v;
	buf[1] = w;
	otto_table_write(RTL9300_TBL_VLAN, vlan, &buf);
}

static int otto_vlan_930x_profile_get(struct otto_dsa_priv *priv, int idx,
				      struct otto_vlan_profile *profile)
{
	u32 p[5];

	if (idx < 0 || idx > RTL930X_VLAN_PROFILE_MAX)
		return -EINVAL;

	for (int i = 0; i < 5; i++)
		regmap_read(priv->map, RTL930X_VLAN_PROFILE_SET(idx) + i * 4, &p[i]);

	*profile = (struct otto_vlan_profile) {
		.l2_learn = RTL930X_VLAN_L2_LEARN_EN_R(p),
		.unkn_mc_fld.pmsks = {
			.l2 = RTL930X_VLAN_L2_UNKN_MC_FLD_PMSK(p),
			.ip = RTL930X_VLAN_IP4_UNKN_MC_FLD_PMSK(p),
			.ip6 = RTL930X_VLAN_IP6_UNKN_MC_FLD_PMSK(p),
		},
		.pmsk_is_idx = 0,
		.routing_ipuc = p[0] & BIT(17),
		.routing_ip6uc = p[0] & BIT(16),
		.routing_ipmc = p[0] & BIT(13),
		.routing_ip6mc = p[0] & BIT(12),
		.bridge_ipmc = p[0] & BIT(15),
		.bridge_ip6mc = p[0] & BIT(14),
	};

	return 0;
}

static void otto_vlan_930x_profile_dump(struct otto_dsa_priv *priv, int idx)
{
	struct otto_vlan_profile p;
	u32 raw[5];

	if (otto_vlan_930x_profile_get(priv, idx, &p) < 0)
		return;

	for (int i = 0; i < 5; i++)
		regmap_read(priv->map, RTL930X_VLAN_PROFILE_SET(idx) + i * 4, &raw[i]);

	dev_dbg(priv->dev,
		"VLAN %d: L2 learn: %d; Unknown MC PMasks: L2 %llx, IPv4 %llx, IPv6: %llx\n"
		"  Routing enabled: IPv4 UC %c, IPv6 UC %c, IPv4 MC %c, IPv6 MC %c\n"
		"  Bridge enabled: IPv4 MC %c, IPv6 MC %c\n"
		"VLAN profile %d: raw %08x %08x %08x %08x %08x\n",
		idx, p.l2_learn, p.unkn_mc_fld.pmsks.l2,
		p.unkn_mc_fld.pmsks.ip, p.unkn_mc_fld.pmsks.ip6,
		p.routing_ipuc ? 'y' : 'n', p.routing_ip6uc ? 'y' : 'n',
		p.routing_ipmc ? 'y' : 'n', p.routing_ip6mc ? 'y' : 'n',
		p.bridge_ipmc ? 'y' : 'n', p.bridge_ip6mc ? 'y' : 'n', idx,
		raw[0], raw[1], raw[2] & 0x1FFFFFFF, raw[3] & 0x1FFFFFFF,
		raw[4] & 0x1FFFFFFF);
}

static void otto_vlan_930x_set_untagged(u32 vlan, u64 portmask)
{
	u32 v = portmask << 3;

	otto_table_write(RTL9300_TBL_UNTAG, vlan, &v);
}

/* Sets the L2 forwarding to be based on either the inner VLAN tag or the outer */
static void otto_vlan_930x_port_forward_on_inner(struct otto_dsa_priv *priv, int port, bool is_set)
{
	/* Always set all tag modes to fwd based on either inner or outer tag */
	regmap_assign_bits(priv->map, RTL930X_VLAN_PORT_FWD + (port << 2),
			   0xf, !is_set);
}

static void otto_vlan_930x_profile_setup(struct otto_dsa_priv *priv, int profile)
{
	const u32 masks[] = {
		RTL930X_VLAN_L2_UNKN_MC_FLD(RTL930X_MC_PMASK_ALL_PORTS),
		RTL930X_VLAN_IP4_UNKN_MC_FLD(RTL930X_MC_PMASK_ALL_PORTS),
		RTL930X_VLAN_IP6_UNKN_MC_FLD(RTL930X_MC_PMASK_ALL_PORTS),
	};
	u32 base = RTL930X_VLAN_PROFILE_SET(profile);
	int err;

	pr_debug("In %s\n", __func__);

	/* Enable IPv4 and IPv6 unicast and multicast routing. */
	err = regmap_set_bits(priv->map, base, BIT(17) | BIT(16) | BIT(13) | BIT(12));
	if (err)
		goto out_err;

	/* The three multicast flood masks occupy profile words 2 to 4. */
	for (unsigned int i = 0; i < ARRAY_SIZE(masks); i++) {
		err = regmap_write(priv->map, base + 8 + i * 4, masks[i]);
		if (err)
			goto out_err;
	}
	return;

out_err:
	dev_err(priv->dev, "Failed to configure VLAN profile %d: %d\n", profile, err);
}

/* Set whether @port is in the L2, IPv4 and IPv6 flood masks of the profile of all VLANs */
void otto_vlan_930x_enable_mcast_flood(struct otto_dsa_priv *priv, int port, bool enable)
{
	u32 base = RTL930X_VLAN_PROFILE_SET(0) + 8;

	for (int i = 0; i < 3; i++)
		regmap_assign_bits(priv->map, base + i * 4, BIT(port), enable);
}

static void otto_vlan_930x_qinq_setup(struct otto_dsa_priv *priv)
{
	for (int i = 0; i < 4; i++)
		regmap_write(priv->map, RTL930X_VLAN_TAG_TPID_CTRL(i),
			     (ETH_P_8021AD << 16) | ETH_P_8021Q);

	for (int port = 0; port <= priv->r->cpu_port; port++) {
		regmap_write(priv->map, RTL930X_VLAN_PORT_ITAG_TPID_CMP_MSK(port), BIT(0));
		regmap_write(priv->map, RTL930X_VLAN_PORT_OTAG_TPID_CMP_MSK(port), 0);
		regmap_write(priv->map, priv->vlan->port_aft + (port << 2),
			     RTLDSA_VLAN_PORT_AFT_ALL);
	}
}

static void otto_vlan_930x_port_keep_tag_set(struct otto_dsa_priv *priv, int port, bool keep_outer,
					     bool keep_inner)
{
	regmap_write(priv->map, RTL930X_VLAN_PORT_TAG_STS_CTRL(port),
		     FIELD_PREP(RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_OTAG_STS_MASK,
				keep_outer ? RTL930X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL930X_VLAN_PORT_TAG_STS_UNTAG) |
		     FIELD_PREP(RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_ITAG_STS_MASK,
				keep_inner ? RTL930X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL930X_VLAN_PORT_TAG_STS_UNTAG));
}

static void otto_vlan_930x_port_qinq_set(struct otto_dsa_priv *priv, int port, bool enable)
{
	otto_vlan_930x_port_forward_on_inner(priv, port, !enable);

	regmap_write(priv->map, RTL930X_VLAN_PORT_ITAG_TPID_CMP_MSK(port), BIT(0));
	regmap_write(priv->map, RTL930X_VLAN_PORT_OTAG_TPID_CMP_MSK(port), enable ? BIT(0) : 0);
	regmap_write_bits(priv->map, RTL930X_VLAN_PORT_EGR_TPID_CTRL(port),
			  RTL930X_VLAN_PORT_EGR_TPID_OTPID_IDX |
			  RTL930X_VLAN_PORT_EGR_TPID_OTPID_KEEP,
			  enable ? 0 : RTL930X_VLAN_PORT_EGR_TPID_OTPID_KEEP);

	if (!enable) {
		otto_vlan_930x_port_keep_tag_set(priv, port, false, true);
		return;
	}

	regmap_write(priv->map, RTL930X_VLAN_PORT_TAG_STS_CTRL(port),
		     FIELD_PREP(RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_OTAG_STS_MASK,
				RTL930X_VLAN_PORT_TAG_STS_TAGGED) |
		     FIELD_PREP(RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_ITAG_STS_MASK,
				RTL930X_VLAN_PORT_TAG_STS_INTERNAL) |
		     RTL930X_VLAN_PORT_TAG_STS_CTRL_EGR_P_ITAG_KEEP_MASK |
		     RTL930X_VLAN_PORT_TAG_STS_CTRL_IGR_P_ITAG_KEEP_MASK);
}

static void otto_vlan_930x_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid,
					 bool all_frames)
{
	otto_vlan_pb_vlan_set(priv, RTL930X_VLAN_PORT_PB_VLAN + (port << 2), pvid,
			      all_frames);
}

/* RTL931x VLAN operations */
static void otto_vlan_931x_set_egr_filter(struct otto_dsa_priv *priv, int port,
					  enum egr_filter state)
{
	regmap_write_bits(priv->map, RTL931X_VLAN_PORT_EGR_FLTR + (((port >> 5) << 2)),
			  BIT(port % 0x20), (u32)(state & 0x1) << (port % 0x20));
}

static int otto_vlan_931x_profile_get(struct otto_dsa_priv *priv, int idx,
				      struct otto_vlan_profile *profile)
{
	u32 p[7];

	if (idx < 0 || idx > RTL931X_VLAN_PROFILE_MAX)
		return -EINVAL;

	for (int i = 0; i < 7; i++)
		regmap_read(priv->map, RTL931X_VLAN_PROFILE_SET(idx) + i * 4, &p[i]);

	*profile = (struct otto_vlan_profile) {
		.l2_learn = RTL931X_VLAN_L2_LEARN_EN_R(p),
		.unkn_mc_fld.pmsks = {
			.l2 = RTL931X_VLAN_L2_UNKN_MC_FLD_PMSK(p),
			.ip = RTL931X_VLAN_IP4_UNKN_MC_FLD_PMSK(p),
			.ip6 = RTL931X_VLAN_IP6_UNKN_MC_FLD_PMSK(p),
		},
	};

	return 0;
}

static void otto_vlan_931x_profile_dump(struct otto_dsa_priv *priv, int idx)
{
	struct otto_vlan_profile p;

	if (otto_vlan_931x_profile_get(priv, idx, &p) < 0)
		return;

	dev_dbg(priv->dev,
		"VLAN %d: L2 learning: %d, L2 Unknown MultiCast Field %llx, IPv4 Unknown MultiCast Field %llx, IPv6 Unknown MultiCast Field: %llx\n",
		idx, p.l2_learn, p.unkn_mc_fld.pmsks.l2,
		p.unkn_mc_fld.pmsks.ip, p.unkn_mc_fld.pmsks.ip6);
}

static void otto_vlan_931x_tables_read(u32 vlan, struct otto_vlan_info *info)
{
	u32 v, w, x, y;
	u32 buf[4], buf2[2];

	otto_table_read(RTL9310_TBL_VLAN, vlan, &buf);
	v = buf[0];
	w = buf[1];
	x = buf[2];
	y = buf[3];

	pr_debug("VLAN_READ %d: %08x %08x %08x %08x\n", vlan, v, w, x, y);
	info->member_ports = ((u64)v) << 25 | (w >> 7);
	info->profile_id = (x >> 16) & 0xf;
	info->fid = w & 0x7f;				/* AKA MSTI depending on context */
	info->hash_uc_fid = !!(x & BIT(31));
	info->hash_mc_fid = !!(x & BIT(30));
	info->if_id = (x >> 20) & 0x3ff;
	info->multicast_grp_mask = x & 0xffff;
	if (y & BIT(31))
		info->l2_tunnel_list_id = (y >> 18) & 0x1fff;
	else
		info->l2_tunnel_list_id = -1;
	pr_debug("%s read member %016llx, profile-id %d, uc %d, mc %d, intf-id %d\n", __func__,
		 info->member_ports, info->profile_id, info->hash_uc_fid, info->hash_mc_fid,
		 info->if_id);

	otto_table_read(RTL9310_TBL_VLAN_UNTAG, vlan, &buf2);
	info->untagged_ports = ((u64)buf2[0]) << 25;
	info->untagged_ports |= buf2[1] >> 7;
}

static void otto_vlan_931x_set_tagged(u32 vlan, struct otto_vlan_info *info)
{
	u32 v, w, x, y;
	u32 buf[4];

	v = info->member_ports >> 25;
	w = (info->member_ports & GENMASK(24, 0)) << 7;
	w |= info->fid & 0x7f;
	x = info->hash_uc_fid ? BIT(31) : 0;
	x |= info->hash_mc_fid ? BIT(30) : 0;
	x |= ((u32)info->if_id & 0x3ff) << 20;
	x |= (info->profile_id & 0xf) << 16;
	x |= (info->multicast_grp_mask | RTLDSA_93XX_VLAN_GROUP_IGMP_MLD) & 0xffff;
	if (info->l2_tunnel_list_id >= 0) {
		y = info->l2_tunnel_list_id << 18;
		y |= BIT(31);
	} else {
		y = 0;
	}

	buf[0] = v;
	buf[1] = w;
	buf[2] = x;
	buf[3] = y;

	otto_table_write(RTL9310_TBL_VLAN, vlan, &buf);
}

static void otto_vlan_931x_set_untagged(u32 vlan, u64 portmask)
{
	u32 buf[2] = { portmask >> (32 - 7), portmask << 7 };

	otto_table_write(RTL9310_TBL_VLAN_UNTAG, vlan, &buf);
}

static void otto_vlan_931x_port_forward_on_inner(struct otto_dsa_priv *priv, int port, bool is_set)
{
	/* Always set all tag modes to fwd based on either inner or outer tag */
	regmap_assign_bits(priv->map, RTL931X_VLAN_PORT_FWD + (port << 2),
			   0xf, !is_set);
}

static void otto_vlan_931x_profile_setup(struct otto_dsa_priv *priv, int profile)
{
	u32 p[7];

	pr_debug("In %s\n", __func__);

	if (profile > 15)
		return;

	regmap_read(priv->map, RTL931X_VLAN_PROFILE_SET(profile), &p[0]);

	p[1] = RTL931X_VLAN_L2_UNKN_MC_FLD_H(RTL931X_MC_PMASK_ALL_PORTS);
	p[2] = RTL931X_VLAN_L2_UNKN_MC_FLD_L(RTL931X_MC_PMASK_ALL_PORTS);
	p[3] = RTL931X_VLAN_IP4_UNKN_MC_FLD_H(RTL931X_MC_PMASK_ALL_PORTS);
	p[4] = RTL931X_VLAN_IP4_UNKN_MC_FLD_L(RTL931X_MC_PMASK_ALL_PORTS);
	p[5] = RTL931X_VLAN_IP6_UNKN_MC_FLD_H(RTL931X_MC_PMASK_ALL_PORTS);
	p[6] = RTL931X_VLAN_IP6_UNKN_MC_FLD_L(RTL931X_MC_PMASK_ALL_PORTS);

	for (int i = 0; i < 7; i++)
		regmap_write(priv->map, RTL931X_VLAN_PROFILE_SET(profile) + i * 4, p[i]);
	pr_debug("Leaving %s\n", __func__);
}

/* Set whether @port is in the L2, IPv4 and IPv6 flood masks of the profile of all VLANs */
void otto_vlan_931x_enable_mcast_flood(struct otto_dsa_priv *priv, int port, bool enable)
{
	/* Each mask is a pair of words, the one for the high ports first */
	u32 base = RTL931X_VLAN_PROFILE_SET(0) + 4 + ((63 - port) / 32) * 4;

	for (int i = 0; i < 3; i++)
		regmap_assign_bits(priv->map, base + i * 8, BIT(port % 32), enable);
}

static void otto_vlan_931x_port_keep_tag_set(struct otto_dsa_priv *priv, int port, bool keep_outer,
					     bool keep_inner)
{
	regmap_write(priv->map, RTL931X_VLAN_PORT_TAG_CTRL(port),
		     FIELD_PREP(RTL931X_VLAN_PORT_TAG_EGR_OTAG_STS_MASK,
				keep_outer ? RTL931X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL931X_VLAN_PORT_TAG_STS_UNTAG) |
		     FIELD_PREP(RTL931X_VLAN_PORT_TAG_EGR_ITAG_STS_MASK,
				keep_inner ? RTL931X_VLAN_PORT_TAG_STS_TAGGED :
					     RTL931X_VLAN_PORT_TAG_STS_UNTAG));
}

static void otto_vlan_931x_qinq_setup(struct otto_dsa_priv *priv)
{
	for (int i = 0; i < 4; i++)
		regmap_write(priv->map, RTL931X_VLAN_TAG_TPID_CTRL(i),
			     (ETH_P_8021AD << 16) | ETH_P_8021Q);

	/* without egress VLAN conversion the outer tag status of a port has no effect */
	regmap_write_bits(priv->map, RTL931X_PKT_ENCAP_MISC_CTRL,
			  RTL931X_PKT_ENCAP_MISC_CTRL_EVC_TCAM_EN,
			  RTL931X_PKT_ENCAP_MISC_CTRL_EVC_TCAM_EN);

	for (int port = 0; port <= priv->r->cpu_port; port++) {
		regmap_write(priv->map, RTL931X_VLAN_PORT_ITAG_TPID_CMP_MSK(port), BIT(0));
		regmap_write(priv->map, RTL931X_VLAN_PORT_OTAG_TPID_CMP_MSK(port), 0);
	}
}

static void otto_vlan_931x_port_qinq_set(struct otto_dsa_priv *priv, int port, bool enable)
{
	otto_vlan_931x_port_forward_on_inner(priv, port, !enable);

	regmap_write(priv->map, RTL931X_VLAN_PORT_ITAG_TPID_CMP_MSK(port), BIT(0));
	regmap_write(priv->map, RTL931X_VLAN_PORT_OTAG_TPID_CMP_MSK(port), enable ? BIT(0) : 0);

	if (!enable) {
		otto_vlan_931x_port_keep_tag_set(priv, port, false, true);
		return;
	}

	regmap_write(priv->map, RTL931X_VLAN_PORT_TAG_CTRL(port),
		     FIELD_PREP(RTL931X_VLAN_PORT_TAG_EGR_OTAG_STS_MASK,
				RTL931X_VLAN_PORT_TAG_STS_TAGGED) |
		     FIELD_PREP(RTL931X_VLAN_PORT_TAG_EGR_ITAG_STS_MASK,
				RTL931X_VLAN_PORT_TAG_STS_INTERNAL) |
		     RTL931X_VLAN_PORT_TAG_EGR_ITAG_KEEP_MASK |
		     RTL931X_VLAN_PORT_TAG_IGR_ITAG_KEEP_MASK);
}

static void otto_vlan_931x_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid,
					 bool all_frames)
{
	/* RTL931x places the two mode bits above each PVID. */
	u32 mode = all_frames ? PBVLAN_MODE_ALL_PKT : PBVLAN_MODE_UNTAG_AND_PRITAG;
	u32 val = FIELD_PREP(GENMASK(11, 0), pvid) | FIELD_PREP(GENMASK(13, 12), mode) |
		  FIELD_PREP(GENMASK(25, 14), pvid) | FIELD_PREP(GENMASK(27, 26), mode);

	regmap_write_bits(priv->map, RTL931X_VLAN_PORT_IGR_CTRL + (port << 2),
			  GENMASK(27, 0), val);
}

int otto_vlan_port_filtering(struct dsa_switch *ds, int port,
			     bool vlan_filtering,
			     struct netlink_ext_ack *extack)
{
	struct otto_dsa_priv *priv = ds->priv;

	pr_debug("%s: port %d\n", __func__, port);
	mutex_lock(&priv->reg_mutex);

	if (vlan_filtering) {
		/* Enable ingress and egress filtering
		 * The VLAN_PORT_IGR_FILTER register uses 2 bits for each port to define
		 * the filter action:
		 * 0: Always Forward
		 * 1: Drop packet
		 * 2: Trap packet to CPU port
		 * The Egress filter used 1 bit per state (0: DISABLED, 1: ENABLED)
		 */
		if (port != priv->r->cpu_port) {
			otto_vlan_set_igr_filter(priv, port, IGR_DROP);
			priv->vlan->set_egr_filter(priv, port, EGR_ENABLE);
		} else {
			otto_vlan_set_igr_filter(priv, port, IGR_TRAP);
			priv->vlan->set_egr_filter(priv, port, EGR_DISABLE);
		}

	} else {
		/* Disable ingress and egress filtering */
		if (port != priv->r->cpu_port)
			otto_vlan_set_igr_filter(priv, port, IGR_FORWARD);

		priv->vlan->set_egr_filter(priv, port, EGR_DISABLE);
	}

	priv->ports[port].vlan_filtering = vlan_filtering;
	otto_vlan_port_commit_pvid(priv, port);

	/* Do we need to do something to the CPU-Port, too? */
	mutex_unlock(&priv->reg_mutex);

	return 0;
}

/* Unicast lookups use MAC and VID across the whole switch. */
bool otto_vlan_has_other_bridge(struct dsa_switch *ds, u64 members,
				const struct net_device *bridge)
{
	struct net_device *other;
	struct dsa_port *dp;

	dsa_switch_for_each_user_port(dp, ds) {
		other = dsa_port_bridge_dev_get(dp);
		if (!other || other == bridge)
			continue;

		/* A VLAN-unaware bridge looks up its reserved VID only */
		if (!br_vlan_enabled(other))
			continue;

		if (members & BIT_ULL(dp->index))
			return true;
	}

	return false;
}

int otto_vlan_bridge_proto(struct otto_dsa_priv *priv, const struct net_device *bridge,
			   struct netlink_ext_ack *extack)
{
	u16 proto = ETH_P_8021Q;

	if (bridge)
		br_vlan_get_proto(bridge, &proto);

	if (proto == ETH_P_8021Q || (proto == ETH_P_8021AD && priv->vlan->port_qinq_set))
		return proto;

	NL_SET_ERR_MSG_MOD(extack, "802.1ad bridges are not supported");
	return -EINVAL;
}

int otto_vlan_port_add(struct dsa_switch *ds, int port,
		       const struct switchdev_obj_port_vlan *vlan,
		       struct netlink_ext_ack *extack)
{
	struct otto_vlan_info info;
	struct otto_dsa_priv *priv = ds->priv;
	struct net_device *bridge_dev;
	int proto;

	pr_debug("%s port %d, vid %d, flags %x\n",
		 __func__, port, vlan->vid, vlan->flags);

	/* Let no one mess with our special VLAN 0 */
	if (!vlan->vid)
		return 0;

	if (vlan->vid >= MAX_VLANS) {
		dev_err(priv->dev, "VLAN out of range: %d", vlan->vid);
		return -ENOTSUPP;
	}

	if (vlan->vid >= OTTO_VLAN_RSV_START) {
		NL_SET_ERR_MSG_MOD(extack, "VLAN is reserved for the bridges of the switch");
		return -EBUSY;
	}

	/* A host VLAN arrives on the CPU port, which has no bridge, and names the bridge itself. */
	bridge_dev = vlan->obj.orig_dev;
	if (!bridge_dev || !netif_is_bridge_master(bridge_dev))
		bridge_dev = dsa_port_bridge_dev_get(dsa_to_port(ds, port));

	proto = otto_vlan_bridge_proto(priv, bridge_dev, extack);
	if (proto < 0)
		return proto;

	mutex_lock(&priv->reg_mutex);
	priv->vlan->tables_read(vlan->vid, &info);

	if (dsa_is_user_port(ds, port)) {
		if (!(info.member_ports & ~BIT_ULL(priv->r->cpu_port)))
			priv->vlan_proto[vlan->vid] = 0;

		if (priv->vlan_proto[vlan->vid] && priv->vlan_proto[vlan->vid] != proto) {
			mutex_unlock(&priv->reg_mutex);
			NL_SET_ERR_MSG_MOD(extack, "VLAN is in use by a bridge with another VLAN protocol");
			return -EBUSY;
		}
		if (bridge_dev && otto_vlan_has_other_bridge(ds, info.member_ports, bridge_dev))
			otto_fdb_vlan_macs_drop(priv, vlan->vid);
		priv->vlan_proto[vlan->vid] = proto;
	}

	/*
	 * Realtek switches copy frames as-is to/from the CPU. For a proper
	 * VLAN handling the 12 bit RVID field (= VLAN id) for incoming traffic
	 * and the 1 bit RVID_SEL field (0 = use inner tag, 1 = use outer tag)
	 * for outgoing traffic of the CPU tag structure need to be handled. As
	 * of now no such logic is in place. So for the CPU port keep the fixed
	 * PVID=0 from initial setup in place and ignore all subsequent settings.
	 */
	if (port != priv->r->cpu_port) {
		if (vlan->flags & BRIDGE_VLAN_INFO_PVID)
			otto_vlan_port_pvid_set(priv, port, vlan->vid);
		else if (priv->ports[port].pvid == vlan->vid)
			otto_vlan_port_pvid_set(priv, port, 0);
	}

	/* new VLAN? */
	if (!info.member_ports) {
		info.fid = 0;
		info.hash_mc_fid = false;
		info.hash_uc_fid = false;
		info.profile_id = 0;
	}

	/* sanitize untagged_ports - must be a subset */
	info.untagged_ports &= info.member_ports;

	info.member_ports |= BIT_ULL(port);
	if (vlan->flags & BRIDGE_VLAN_INFO_UNTAGGED)
		info.untagged_ports |= BIT_ULL(port);
	else
		info.untagged_ports &= ~BIT_ULL(port);

	priv->vlan->set_untagged(vlan->vid, info.untagged_ports);
	pr_debug("Untagged ports, VLAN %d: %llx\n", vlan->vid, info.untagged_ports);

	priv->vlan->set_tagged(vlan->vid, &info);
	pr_debug("Member ports, VLAN %d: %llx\n", vlan->vid, info.member_ports);

	mutex_unlock(&priv->reg_mutex);
	otto_fdb_vlan_macs_changed(priv);

	return 0;
}

int otto_vlan_port_del(struct dsa_switch *ds, int port,
		       const struct switchdev_obj_port_vlan *vlan)
{
	struct otto_vlan_info info;
	struct otto_dsa_priv *priv = ds->priv;
	u16 pvid;

	pr_debug("%s: port %d, vid %d, flags %x\n",
		 __func__, port, vlan->vid, vlan->flags);

	/* Let no one mess with our special VLAN 0 */
	if (!vlan->vid)
		return 0;

	if (vlan->vid >= MAX_VLANS) {
		dev_err(priv->dev, "VLAN out of range: %d", vlan->vid);
		return -ENOTSUPP;
	}

	/* otto_vlan_port_add() refuses these; a port is in one as a bridge port */
	if (vlan->vid >= OTTO_VLAN_RSV_START)
		return 0;

	mutex_lock(&priv->reg_mutex);
	pvid = priv->ports[port].pvid;

	/* Reset to default if removing the current PVID */
	if (vlan->vid == pvid)
		otto_vlan_port_pvid_set(priv, port, 0);

	/* Get port memberships of this vlan */
	priv->vlan->tables_read(vlan->vid, &info);

	/* remove port from both tables */
	info.untagged_ports &= (~BIT_ULL(port));
	info.member_ports &= (~BIT_ULL(port));

	if (!(info.member_ports & ~BIT_ULL(priv->r->cpu_port))) {
		priv->vlan_proto[vlan->vid] = 0;
		/* Another bridge may reuse this VID before the next scan. */
		otto_fdb_vlan_macs_drop(priv, vlan->vid);
	}

	/* VLANs without members are set back (implicitly) to CIST by DSA */
	if (!info.member_ports) {
		u16 mst = info.fid;

		info.fid = 0;

		otto_stp_slot_put(priv, mst);
	}

	priv->vlan->set_untagged(vlan->vid, info.untagged_ports);
	pr_debug("Untagged ports, VLAN %d: %llx\n", vlan->vid, info.untagged_ports);

	priv->vlan->set_tagged(vlan->vid, &info);
	pr_debug("Member ports, VLAN %d: %llx\n", vlan->vid, info.member_ports);

	mutex_unlock(&priv->reg_mutex);
	otto_fdb_vlan_macs_changed(priv);

	/* The bridge forgets what it has learnt there as well */
	if (dsa_is_user_port(ds, port))
		otto_dsa_fast_age(priv, port, vlan->vid);

	return 0;
}

int otto_vlan_port_fast_age(struct dsa_switch *ds, int port, u16 vid)
{
	return otto_dsa_fast_age(ds->priv, port, vid);
}

int otto_vlan_msti_set(struct dsa_switch *ds, struct dsa_bridge bridge,
		       const struct switchdev_vlan_msti *msti)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_vlan_info info;
	u16 mst_slot_old;
	int mst_slot;

	scoped_guard(mutex, &priv->reg_mutex) {
		priv->vlan->tables_read(msti->vid, &info);
		mst_slot_old = info.fid;

		/* find HW slot for MSTI */
		mst_slot = otto_stp_slot_replace(priv, msti->msti, mst_slot_old);
		if (mst_slot < 0)
			return mst_slot;

		info.fid = mst_slot;
		priv->vlan->set_tagged(msti->vid, &info);
	}

	return 0;
}

const struct otto_vlan_cfg otto_vlan_838x_cfg = {
	.port_aft = RTL838X_VLAN_PORT_AFT,
	.port_igr_fltr = RTL838X_VLAN_PORT_IGR_FLTR,
	.port_tag_ctrl = RTL838X_VLAN_PORT_TAG_STS_CTRL_BASE,
	.port_tag_keep = RTL838X_VLAN_PORT_TAG_KEEP,

	.fwd_on_inner = otto_vlan_838x_port_forward_on_inner,
	.port_keep_tag_set = otto_vlan_838x_port_keep_tag_set,
	.port_pvid_set = otto_vlan_838x_port_pvid_set,
	.port_qinq_set = otto_vlan_838x_port_qinq_set,
	.profile_dump = otto_vlan_838x_profile_dump,
	.profile_setup = otto_vlan_838x_profile_setup,
	.set_egr_filter = otto_vlan_838x_set_egr_filter,
	.set_tagged = otto_vlan_838x_set_tagged,
	.set_untagged = otto_vlan_838x_set_untagged,
	.tables_read = otto_vlan_838x_tables_read,
};

const struct otto_vlan_cfg otto_vlan_839x_cfg = {
	.port_aft = RTL839X_VLAN_PORT_AFT,
	.port_igr_fltr = RTL839X_VLAN_PORT_IGR_FLTR,
	.port_tag_ctrl = RTL839X_VLAN_PORT_TAG_STS_CTRL_BASE,
	.port_tag_keep = RTL839X_VLAN_PORT_TAG_KEEP,

	.fwd_on_inner = otto_vlan_839x_port_forward_on_inner,
	.port_keep_tag_set = otto_vlan_839x_port_keep_tag_set,
	.port_pvid_set = otto_vlan_839x_port_pvid_set,
	.port_qinq_set = otto_vlan_839x_port_qinq_set,
	.profile_dump = otto_vlan_839x_profile_dump,
	.profile_setup = otto_vlan_839x_profile_setup,
	.set_egr_filter = otto_vlan_839x_set_egr_filter,
	.set_tagged = otto_vlan_839x_set_tagged,
	.set_untagged = otto_vlan_839x_set_untagged,
	.tables_read = otto_vlan_839x_tables_read,
};

const struct otto_vlan_cfg otto_vlan_930x_cfg = {
	.port_aft = RTL930X_VLAN_PORT_AFT,
	.port_igr_fltr = RTL930X_VLAN_PORT_IGR_FLTR,
	.port_tag_ctrl = RTL930X_VLAN_PORT_TAG_STS_CTRL_BASE,
	.port_tag_keep = RTL930X_VLAN_PORT_TAG_KEEP,

	.fwd_on_inner = otto_vlan_930x_port_forward_on_inner,
	.port_keep_tag_set = otto_vlan_930x_port_keep_tag_set,
	.port_pvid_set = otto_vlan_930x_port_pvid_set,
	.port_qinq_set = otto_vlan_930x_port_qinq_set,
	.profile_dump = otto_vlan_930x_profile_dump,
	.profile_setup = otto_vlan_930x_profile_setup,
	.qinq_setup = otto_vlan_930x_qinq_setup,
	.set_egr_filter = otto_vlan_930x_set_egr_filter,
	.set_tagged = otto_vlan_930x_set_tagged,
	.set_untagged = otto_vlan_930x_set_untagged,
	.tables_read = otto_vlan_930x_tables_read,
};

const struct otto_vlan_cfg otto_vlan_931x_cfg = {
	.port_aft = RTL931X_VLAN_PORT_AFT,
	.port_igr_fltr = RTL931X_VLAN_PORT_IGR_FLTR,
	.port_tag_ctrl = RTL931X_VLAN_PORT_TAG_CTRL_BASE,
	.port_tag_keep = RTL931X_VLAN_PORT_TAG_KEEP,

	.fwd_on_inner = otto_vlan_931x_port_forward_on_inner,
	.port_keep_tag_set = otto_vlan_931x_port_keep_tag_set,
	.port_pvid_set = otto_vlan_931x_port_pvid_set,
	.port_qinq_set = otto_vlan_931x_port_qinq_set,
	.profile_dump = otto_vlan_931x_profile_dump,
	.profile_setup = otto_vlan_931x_profile_setup,
	.qinq_setup = otto_vlan_931x_qinq_setup,
	.set_egr_filter = otto_vlan_931x_set_egr_filter,
	.set_tagged = otto_vlan_931x_set_tagged,
	.set_untagged = otto_vlan_931x_set_untagged,
	.tables_read = otto_vlan_931x_tables_read,
};
