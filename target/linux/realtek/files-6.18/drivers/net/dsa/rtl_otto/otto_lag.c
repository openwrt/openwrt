// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/regmap.h>
#include <linux/string.h>
#include <net/dsa.h>

#include "otto_fdb.h"
#include "otto_lag.h"
#include "otto_dsa.h"
#include "otto_stp.h"

struct otto_lag_93xx_entry {
	u32 trk_port0:6;
	u32 trk_dev0:4;
	u32 trk_port1:6;
	u32 trk_dev1:4;
	u32 trk_port2:6;
	u32 trk_dev2:4;
	u32 trk_port3:6;
	u32 trk_dev3:4;
	u32 trk_port4:6;
	u32 trk_dev4:4;
	u32 trk_port5:6;
	u32 trk_dev5:4;
	u32 trk_port6:6;
	u32 trk_dev6:4;
	u32 trk_port7:6;
	u32 trk_dev7:4;
	u32 sep_kwn_mc_en:1;
	union {
		// for rtl930x
		u32 sep_dlf_bcast_en:1;
		// for rtl931x
		u32 sep_flood_en:1;
	} flood_dlf_bcast;
	u32 ip6_hash_mask_idx:1;
	u32 ip4_hash_mask_idx:1;
	u32 l2_hash_mask_idx:1;
	u32 num_tx_candi:4;
};

/* Link aggregation (Trunking) */
#define TRUNK_DISTRIBUTION_ALGO_SPA_BIT         BIT(0)
#define TRUNK_DISTRIBUTION_ALGO_SMAC_BIT        BIT(1)
#define TRUNK_DISTRIBUTION_ALGO_DMAC_BIT        BIT(2)

#define TRUNK_DISTRIBUTION_ALGO_SIP_BIT         BIT(3)
#define TRUNK_DISTRIBUTION_ALGO_DIP_BIT         BIT(4)
#define TRUNK_DISTRIBUTION_ALGO_SRC_L4PORT_BIT  BIT(5)
#define TRUNK_DISTRIBUTION_ALGO_DST_L4PORT_BIT  BIT(6)
#define TRUNK_DISTRIBUTION_ALGO_VLAN_BIT        BIT(7)
#define TRUNK_DISTRIBUTION_ALGO_MASKALL		GENMASK(6, 0)

#define TRUNK_DISTRIBUTION_ALGO_L2_SPA_BIT         BIT(0)
#define TRUNK_DISTRIBUTION_ALGO_L2_SMAC_BIT        BIT(1)
#define TRUNK_DISTRIBUTION_ALGO_L2_DMAC_BIT        BIT(2)
#define TRUNK_DISTRIBUTION_ALGO_L2_VLAN_BIT        BIT(3)

#define TRUNK_DISTRIBUTION_ALGO_L3_SPA_BIT         BIT(4 + 0)
#define TRUNK_DISTRIBUTION_ALGO_L3_SMAC_BIT        BIT(4 + 1)
#define TRUNK_DISTRIBUTION_ALGO_L3_DMAC_BIT        BIT(4 + 2)
#define TRUNK_DISTRIBUTION_ALGO_L3_VLAN_BIT        BIT(4 + 3)
#define TRUNK_DISTRIBUTION_ALGO_L3_SIP_BIT         BIT(4 + 4)
#define TRUNK_DISTRIBUTION_ALGO_L3_DIP_BIT         BIT(4 + 5)
#define TRUNK_DISTRIBUTION_ALGO_L3_SRC_L4PORT_BIT  BIT(4 + 6)
#define TRUNK_DISTRIBUTION_ALGO_L3_DST_L4PORT_BIT  BIT(4 + 7)

#define RTL838X_TRK_MBR_CTR			(0x3E00)
#define RTL838X_TRK_HASH_IDX_CTRL		(0x3E20)
#define RTL838X_TRK_HASH_CTRL			(0x3E24)

#define RTL839X_TRK_MBR_CTR			(0x2200)
#define RTL839X_TRK_HASH_IDX_CTRL		(0x2280)
#define RTL839X_TRK_HASH_CTRL			(0x2284)

#define RTL930X_LOCAL_PORT_TRK_MAP		(0xD0C8)
#define RTL930X_TRK_HASH_CTRL			(0x9F80)
#define RTL930X_TRK_CTRL			(0x9F88)
#define RTL930X_TRK_ID_CTRL			(0xA3A8)
#define RTL930X_TRK_MBR_CTRL			(0xA41C)
#define RTL930X_TRK_LOCAL_TBL_REFRESH		(0x9F90)

#define RTL930X_TRK_ID_CTRL_TRK_VALID		BIT(6)
#define RTL930X_TRK_ID_CTRL_TRK_ID		GENMASK(5, 0)

#define RTL930X_LOCAL_PORT_TRK_MAP_IS_TRK_MBR	BIT(6)
#define RTL930X_LOCAL_PORT_TRK_MAP_TRK_ID	GENMASK(5, 0)

#define RTL930X_SRC_TRK_MAP_TRK_VALID		BIT(31)
#define RTL930X_SRC_TRK_MAP_TRK_ID		GENMASK(30, 25)

#define RTL931X_LOCAL_PORT_TRK_MAP		(0x4CAC)
#define RTL931X_TRK_HASH_CTRL			(0xBA70)
#define RTL931X_TRK_CTRL			(0xBA78)
#define RTL931X_TRK_ID_CTRL			(0xB800)
#define RTL931X_TRK_MBR_CTRL			(0xB8D0)
#define RTL931X_TRK_LOCAL_TBL_REFRESH		(0xBA80)

#define RLT931X_TRK_ID_CTRL_TRK_ID		GENMASK(6, 0)
#define RTL931X_TRK_ID_CTRL_TRK_VALID		BIT(7)

#define RTL931X_LOCAL_PORT_TRK_MAP_IS_TRK_MBR	BIT(7)
#define RTL931X_LOCAL_PORT_TRK_MAP_TRK_ID	GENMASK(6, 0)

#define RTL931X_SRC_TRK_MAP_TRK_ID		GENMASK(30, 24)
#define RTL931X_SRC_TRK_MAP_TRK_ID_VALID	BIT(31)

#define GENMASK_MOD(high, low)			GENMASK((high) % 32, (low) % 32)
#define BIT_MOD(bit)				BIT((bit) % 32)

/* RTL930X LAG Table offsets */
#define RTL930X_LAG_NUM_TX_CANDI		GENMASK_MOD(92, 89)
#define RTL930X_LAG_L2_HASH_MSK_IDX		BIT_MOD(88)
#define RTL930X_LAG_IP4_HASH_MSK_IDX		BIT_MOD(87)
#define RTL930X_LAG_IP6_HASH_MSK_IDX		BIT_MOD(86)
#define RTL930X_LAG_SEP_DLF_BCAST_EN		BIT_MOD(85)
#define RTL930X_LAG_SEP_KWN_MC_EN		BIT_MOD(84)
#define RTL930X_LAG_TRK_DEV7			GENMASK_MOD(83, 80)
#define RTL930X_LAG_TRK_PORT7			GENMASK_MOD(79, 74)
#define RTL930X_LAG_TRK_DEV6			GENMASK_MOD(73, 70)
#define RTL930X_LAG_TRK_PORT6			GENMASK_MOD(69, 64)

#define RTL930X_LAG_TRK_DEV5			GENMASK_MOD(61, 58)
#define RTL930X_LAG_TRK_PORT5			GENMASK_MOD(57, 52)
#define RTL930X_LAG_TRK_DEV4			GENMASK_MOD(51, 48)
#define RTL930X_LAG_TRK_PORT4			GENMASK_MOD(47, 42)
#define RTL930X_LAG_TRK_DEV3			GENMASK_MOD(41, 38)
#define RTL930X_LAG_TRK_PORT3			GENMASK_MOD(37, 32)

#define RTL930X_LAG_TRK_DEV2			GENMASK_MOD(29, 26)
#define RTL930X_LAG_TRK_PORT2			GENMASK_MOD(25, 20)
#define RTL930X_LAG_TRK_DEV1			GENMASK_MOD(19, 16)
#define RTL930X_LAG_TRK_PORT1			GENMASK_MOD(15, 10)
#define RTL930X_LAG_TRK_DEV0			GENMASK_MOD(9, 6)
#define RTL930X_LAG_TRK_PORT0			GENMASK_MOD(5, 0)

/* RTL931X LAG Table offsets */
#define RTL931X_LAG_NUM_TX_CANDI		GENMASK_MOD(92, 89)
#define RTL931X_LAG_L2_HASH_MSK_IDX		BIT_MOD(88)
#define RTL931X_LAG_IP4_HASH_MSK_IDX		BIT_MOD(87)
#define RTL931X_LAG_IP6_HASH_MSK_IDX		BIT_MOD(86)
#define RTL931X_LAG_SEP_FLOOD_EN		BIT_MOD(85)
#define RTL931X_LAG_SEP_KWN_MC_EN		BIT_MOD(84)
#define RTL931X_LAG_TRK_DEV7			GENMASK_MOD(83, 80)
#define RTL931X_LAG_TRK_PORT7			GENMASK_MOD(79, 74)
#define RTL931X_LAG_TRK_DEV6			GENMASK_MOD(73, 70)
#define RTL931X_LAG_TRK_PORT6			GENMASK_MOD(69, 64)

#define RTL931X_LAG_TRK_DEV5			GENMASK_MOD(61, 58)
#define RTL931X_LAG_TRK_PORT5			GENMASK_MOD(57, 52)
#define RTL931X_LAG_TRK_DEV4			GENMASK_MOD(51, 48)
#define RTL931X_LAG_TRK_PORT4			GENMASK_MOD(47, 42)
#define RTL931X_LAG_TRK_DEV3			GENMASK_MOD(41, 38)
#define RTL931X_LAG_TRK_PORT3			GENMASK_MOD(37, 32)

#define RTL931X_LAG_TRK_DEV2			GENMASK_MOD(29, 26)
#define RTL931X_LAG_TRK_PORT2			GENMASK_MOD(25, 20)
#define RTL931X_LAG_TRK_DEV1			GENMASK_MOD(19, 16)
#define RTL931X_LAG_TRK_PORT1			GENMASK_MOD(15, 10)
#define RTL931X_LAG_TRK_DEV0			GENMASK_MOD(9, 6)
#define RTL931X_LAG_TRK_PORT0			GENMASK_MOD(5, 0)

#define RTL93XX_TRK_CTRL_NON_TMN_TUNNEL_HASH_SEL	BIT(0)
#define RTL93XX_TRK_CTRL_TRK_STAND_ALONE_MODE		BIT(2)
#define RTL93XX_TRK_CTRL_LOCAL_FIRST			BIT(4)

/**
 * otto_lag_find_group_from_port() - Find lag group of current port
 * @priv: private data of rtldsa switch
 * @port: port id of potential LAG member
 * Return: -ENOENT when port does not belong to any lag group, lag id otherwise
 */
int otto_lag_find_group_from_port(struct otto_dsa_priv *priv, int port)
{
	if (!(priv->lagmembers & BIT_ULL(port)))
		return -ENOENT;

	/* port is a lag member */
	for (int lag_group = 0; lag_group < MAX_LAGS; lag_group++) {
		if (priv->lags_port_members[lag_group] & BIT_ULL(port))
			return lag_group;
	}

	return -ENOENT;
}

/**
 * otto_lag_93xx_prepare_fdb() - Prepare fdb entry for LAG
 * @e: L2 entry data
 * @lag_group: lag id of the trunk group
 */
static void otto_lag_93xx_prepare_fdb(struct otto_l2_entry *e, int lag_group)
{
	if (e && lag_group >= 0) {
		e->is_trunk = true;
		e->trunk = lag_group;
	}
}

static bool otto_lag_83xx_can_offload(struct dsa_switch *ds,
				      struct net_device *lag,
				      struct netdev_lag_upper_info *info)
{
	struct dsa_port *dp;
	int id;

	id = dsa_lag_id(ds->dst, lag);
	if (id < 1 || id > ds->num_lag_ids)
		return false;

	/* A member that fell back to software stays in the bond, but DSA
	 * clears its dp->lag. Keep the whole local LAG in software until
	 * those members leave, else the bond ends up with both. The joining
	 * port has dp->lag set already.
	 */
	dsa_switch_for_each_user_port(dp, ds) {
		if (dp->user && !dp->lag && netdev_master_upper_dev_get(dp->user) == lag)
			return false;
	}

	if (info->tx_type != NETDEV_LAG_TX_TYPE_HASH)
		return false;

	if (info->hash_type != NETDEV_LAG_HASH_L2 && info->hash_type != NETDEV_LAG_HASH_L23 &&
	    info->hash_type != NETDEV_LAG_HASH_L34)
		return false;

	return true;
}

/*
 * Known multicast groups list only the primary member of a LAG, the ASIC
 * resolves it to the trunk as long as that port is in the trunk mask. Move the
 * port bit of every group from @old to @new. Caller must hold priv->reg_mutex.
 */
static void otto_lag_mc_primary_move(struct otto_dsa_priv *priv, int old, int new)
{
	unsigned int i;

	for_each_set_bit(i, priv->mc_group_bm, MC_PMASK_GROUPS) {
		u64 pmask;
		int err;

		err = priv->l2->read_mcast_pmask(i, &pmask);
		if (err) {
			dev_err(priv->dev, "cannot read multicast portmask %u: %d\n", i, err);
			continue;
		}

		if (!(pmask & BIT_ULL(old)))
			continue;

		priv->l2->write_mcast_pmask(i, (pmask & ~BIT_ULL(old)) | BIT_ULL(new));
	}
}

/* A member that leaves no longer takes part in deleting group entries. */
static void otto_lag_mc_del_forget(struct otto_dsa_priv *priv, int port)
{
	unsigned int i;

	for_each_set_bit(i, priv->mc_group_bm, MC_PMASK_GROUPS)
		priv->mc_lag_del[i] &= ~BIT_ULL(port);
}

/*
 * With tx_uses_member_mask the ASIC resolves the port of a multicast group
 * to the trunk only while that port is a transmitting member of the trunk,
 * and, as measured on RTL8380M, only if it is the lowest one of them. Keep
 * the lowest transmitting member as the primary one and move the port bit of
 * the multicast groups along. Caller must hold priv->reg_mutex.
 */
static void otto_lag_primary_update(struct otto_dsa_priv *priv, int group)
{
	u64 members = priv->lags_port_members[group];
	int old = priv->lag_primary[group];
	int new = -1;
	int p;

	if (!priv->lag->tx_uses_member_mask || old < 0)
		return;

	for (p = 0; p < ARRAY_SIZE(priv->ports); p++) {
		if ((members & BIT_ULL(p)) && priv->ports[p].dp &&
		    priv->ports[p].dp->lag_tx_enabled) {
			new = p;
			break;
		}
	}

	if (new < 0 || new == old)
		return;

	otto_lag_mc_primary_move(priv, old, new);
	priv->lag_primary[group] = new;
	priv->lag_non_primary |= BIT_ULL(old);
	priv->lag_non_primary &= ~BIT_ULL(new);
}

int otto_lag_port_change(struct dsa_switch *ds, int port)
{
	struct dsa_port *dp = dsa_to_port(ds, port);
	struct otto_dsa_priv *priv = ds->priv;
	int lag_group;
	int ret;

	if (!dp)
		return -EINVAL;

	lag_group = otto_lag_find_group_from_port(priv, port);
	if (lag_group < 0)
		return lag_group;

	/* Block a port before it leaves the hardware trunk, see
	 * otto_stp_port_slot_state_set()
	 */
	if (!dp->lag_tx_enabled)
		otto_stp_port_state_set(ds, port, dp->stp_state);

	/* The member mask and the primary member change together, as in join
	 * and leave
	 */
	mutex_lock(&priv->reg_mutex);
	if (priv->lag->set_port_members) {
		/* Set same port members again, the function should check against
		 * lag_tx_enabled and set egress ports accordingly.
		 */
		ret = priv->lag->set_port_members(priv, lag_group,
						  priv->lags_port_members[lag_group],
						  NULL);
		if (ret) {
			mutex_unlock(&priv->reg_mutex);
			return ret;
		}
	}

	otto_lag_primary_update(priv, lag_group);
	mutex_unlock(&priv->reg_mutex);

	/* ... and let it forward again only once it is back in the trunk */
	if (dp->lag_tx_enabled)
		otto_stp_port_state_set(ds, port, dp->stp_state);

	/* Addresses are learned on the member port, not on the trunk. Entries
	 * learned while the trunk had other members stop forwarding once the
	 * member set changes, until the address is learned again.
	 */
	if (priv->lag->tx_uses_member_mask)
		for (int p = 0; p < ds->num_ports; p++)
			if (priv->lags_port_members[lag_group] & BIT_ULL(p))
				rtldsa_port_fast_age(ds, p);

	return 0;
}

/* Caller must hold priv->reg_mutex */
static int otto_lag_add(struct dsa_switch *ds, int group, int port,
			struct netdev_lag_upper_info *info)
{
	struct otto_dsa_priv *priv = ds->priv;
	int ret;
	int i;

	for (i = 0; i < priv->ds->num_lag_ids; i++) {
		if (priv->lags_port_members[i] & BIT_ULL(port))
			break;
	}
	if (i != priv->ds->num_lag_ids) {
		pr_err("%s: Port %d already member of LAG %d.\n", __func__, port, i);
		return -ENOSPC;
	}

	if (priv->lag->setup_algomask) {
		ret = priv->lag->setup_algomask(priv, group, info);
		if (ret)
			return ret;
	}

	ret = priv->lag->set_port_members(priv, group,
					  priv->lags_port_members[group] | BIT_ULL(port), info);
	if (ret)
		return ret;

	pr_info("%s: Added port %d to LAG %d. Members now %016llx.\n",
		__func__, port, group, priv->lags_port_members[group]);

	return 0;
}

/* Caller must hold priv->reg_mutex */
static int otto_lag_del(struct dsa_switch *ds, int group, int port)
{
	struct otto_dsa_priv *priv = ds->priv;
	int ret;

	if (group >= priv->ds->num_lag_ids) {
		pr_err("%s: LAG %d invalid.\n", __func__, group);
		return -EINVAL;
	}

	if (!(priv->lags_port_members[group] & BIT_ULL(port))) {
		pr_err("%s: Port %d not member of LAG %d.\n", __func__, port, group);
		return -ENOSPC;
	}

	/* Don't touch hash mask bits, as only the port might be removed from
	 * the LAG group. This means the lag group stays valid with existing
	 * mask algo bits. If there are no lag members left, then
	 * otto_lag_add will reconfigure hash mask when new LAG group is
	 * created.
	 */
	ret = priv->lag->set_port_members(priv, group,
					  priv->lags_port_members[group] & ~BIT_ULL(port),
					  NULL);
	if (ret)
		return ret;

	pr_info("%s: Removed port %d from LAG %d. Members now %016llx.\n",
		__func__, port, group, priv->lags_port_members[group]);

	return 0;
}

int otto_lag_port_join(struct dsa_switch *ds, int port, struct dsa_lag lag,
		       struct netdev_lag_upper_info *info,
		       struct netlink_ext_ack *extack)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct dsa_port *dp = dsa_to_port(ds, port);
	int err = 0;
	int group;

	if (!otto_lag_83xx_can_offload(ds, lag.dev, info))
		return -EOPNOTSUPP;

	mutex_lock(&priv->tc_flow_lock);
	mutex_lock(&priv->reg_mutex);

	if (port >= priv->r->cpu_port) {
		err = -EINVAL;
		goto out;
	}

	group = lag.id - 1;

	if (priv->ports[port].pie_rules && !priv->pie->spm_tells_lag_members) {
		NL_SET_ERR_MSG_MOD(extack, "a flower rule cannot tell LAG members apart");
		/* In software only as a whole: do not add it to members in hardware */
		err = priv->lags_port_members[group] ? -EBUSY : -EOPNOTSUPP;
		goto out;
	}

	pr_info("port_lag_join: group %d, port %d\n", group, port);

	err = otto_lag_add(priv->ds, group, port, info);
	if (err)
		goto out;

	if (priv->lag_primary[group] == -1)
		priv->lag_primary[group] = port;
	else
		priv->lag_non_primary |= BIT_ULL(port);

	priv->lagmembers |= BIT_ULL(port);
	otto_fdb_port_nexthops_unpin(priv, port);
	pr_debug("lag_members = %llX\n", priv->lagmembers);

out:
	mutex_unlock(&priv->reg_mutex);
	mutex_unlock(&priv->tc_flow_lock);

	/* A new member may not transmit yet, so it is blocked in the CIST and
	 * every MSTI from the start, see otto_stp_port_slot_state_set()
	 */
	if (!err && dp)
		otto_stp_port_state_set(ds, port, dp->stp_state);

	return err;
}

int otto_lag_port_leave(struct dsa_switch *ds, int port, struct dsa_lag lag)
{
	int group, err;
	struct dsa_port *dp = dsa_to_port(ds, port);
	struct otto_dsa_priv *priv = ds->priv;

	mutex_lock(&priv->tc_flow_lock);
	mutex_lock(&priv->reg_mutex);

	group = lag.id - 1;

	if (port >= priv->r->cpu_port) {
		err = -EINVAL;
		goto out;
	}
	pr_info("port_lag_del: group %d, port %d\n", group, port);
	err = otto_lag_del(priv->ds, group, port);
	if (err)
		goto out;

	priv->lagmembers &= ~BIT_ULL(port);
	priv->lag_non_primary &= ~BIT_ULL(port);
	otto_dsa_lag_member_removed(priv, port);
	pr_debug("lag_members = %llX\n", priv->lagmembers);

	if (priv->lag_primary[group] == port) {
		u64 members = priv->lags_port_members[group];

		priv->lag_primary[group] = members ? __ffs64(members) : -1;
		if (members) {
			priv->lag_non_primary &= ~BIT_ULL(priv->lag_primary[group]);
			/* The bridge deleted the groups of this port, but the
			 * deletion is held back while other members remain.
			 */
			otto_lag_mc_primary_move(priv, port,
						 priv->lag_primary[group]);
		}
	}
	otto_lag_mc_del_forget(priv, port);

	/* The member picked above may not transmit */
	otto_lag_primary_update(priv, group);

	/* No need to update fdb entries since they make use of trunk_id for entry.
	 * The primary interface is only calculated at time of
	 * port_fdb_dump
	 */

out:
	mutex_unlock(&priv->reg_mutex);
	mutex_unlock(&priv->tc_flow_lock);

	/* DSA puts a bridged port back to BR_STATE_FORWARDING before it clears
	 * dp->lag, so otto_stp_port_state_set() turned that into BLOCKING again
	 * for a member without lag_tx_enabled. Nothing sets the state later for
	 * a port that was not in a bridge either. Apply the bridge port state
	 * again now that the port is no longer a LAG member.
	 */
	if (!err && dp)
		otto_stp_port_state_set(ds, port, dp->stp_state);

	return err;
}

/* The switch hashes known unicast by the L3 part of the mask if it is IP, else by the L2
 * part. With an empty part all frames of that kind leave through the same member.
 *
 * There are two hash slots. Pick one by mask: keep or share a slot an active LAG already
 * runs with this mask, else take one no other active LAG uses. If both are taken with other
 * masks, refuse, so no LAG changes its hashing: with -EOPNOTSUPP a new LAG runs in software.
 * A LAG with members in hardware, whose policy changed since they joined, gets -EBUSY, else
 * only the new member would run in software.
 *
 * Caller must hold priv->reg_mutex and the LAG table @tbl. Returns the slot or an error.
 */
static int otto_lag_93xx_get_hash_slot(struct otto_dsa_priv *priv, int tbl, int group,
				       enum netdev_lag_hash hash_type)
{
	bool used[2] = { false, false };
	struct otto_lag_93xx_entry e;
	u32 data[3], cur, newmask;
	int i, slot, err;

	/* Frames other than IP are hashed by MAC address with every policy */
	newmask = TRUNK_DISTRIBUTION_ALGO_L2_SMAC_BIT | TRUNK_DISTRIBUTION_ALGO_L2_DMAC_BIT;

	switch (hash_type) {
	case NETDEV_LAG_HASH_L34:
		newmask |= TRUNK_DISTRIBUTION_ALGO_L3_SIP_BIT |
			   TRUNK_DISTRIBUTION_ALGO_L3_DIP_BIT |
			   TRUNK_DISTRIBUTION_ALGO_L3_SRC_L4PORT_BIT |
			   TRUNK_DISTRIBUTION_ALGO_L3_DST_L4PORT_BIT;
		break;
	case NETDEV_LAG_HASH_L23:
		newmask |= TRUNK_DISTRIBUTION_ALGO_L3_SIP_BIT |
			   TRUNK_DISTRIBUTION_ALGO_L3_DIP_BIT;
		fallthrough;
	case NETDEV_LAG_HASH_L2:
		newmask |= TRUNK_DISTRIBUTION_ALGO_L3_SMAC_BIT |
			   TRUNK_DISTRIBUTION_ALGO_L3_DMAC_BIT;
		break;
	default:
		return -EOPNOTSUPP;
	}

	for (i = 0; i < priv->ds->num_lag_ids; i++) {
		if (!priv->lags_port_members[i])
			continue;

		/* A failed read gives zeroes, which would look like slot 0 */
		err = __otto_table_read(tbl, i, &data);
		if (err)
			return err;

		/* The L2, IPv4 and IPv6 index of a LAG are always the same */
		priv->lag->fill_data(data, &e);
		slot = e.l2_hash_mask_idx;

		err = regmap_read(priv->map, priv->lag->trk_hash_ctrl + (slot << 2), &cur);
		if (err)
			return err;
		if (cur == newmask)
			return slot;

		if (i != group)
			used[slot] = true;
	}

	if (used[0] && used[1])
		return priv->lags_port_members[group] ? -EBUSY : -EOPNOTSUPP;

	slot = used[0] ? 1 : 0;
	err = regmap_write(priv->map, priv->lag->trk_hash_ctrl + (slot << 2), newmask);

	return err ? err : slot;
}

static int otto_lag_83xx_setup_algomask(struct otto_dsa_priv *priv, int group,
					struct netdev_lag_upper_info *info)
{
	u32 algomsk = 0;
	u32 algoidx = 0;

	switch (info->hash_type) {
	case NETDEV_LAG_HASH_L2:
		algomsk |= TRUNK_DISTRIBUTION_ALGO_DMAC_BIT;
		algomsk |= TRUNK_DISTRIBUTION_ALGO_SMAC_BIT;
		break;
	case NETDEV_LAG_HASH_L23:
		algomsk |= TRUNK_DISTRIBUTION_ALGO_DMAC_BIT;
		algomsk |= TRUNK_DISTRIBUTION_ALGO_SMAC_BIT;
		algomsk |= TRUNK_DISTRIBUTION_ALGO_SIP_BIT; /* source ip */
		algomsk |= TRUNK_DISTRIBUTION_ALGO_DIP_BIT; /* dest ip */
		algoidx = 1;
		break;
	case NETDEV_LAG_HASH_L34:
		algomsk |= TRUNK_DISTRIBUTION_ALGO_SRC_L4PORT_BIT; /* sport */
		algomsk |= TRUNK_DISTRIBUTION_ALGO_DST_L4PORT_BIT; /* dport */
		algomsk |= TRUNK_DISTRIBUTION_ALGO_SIP_BIT; /* source ip */
		algomsk |= TRUNK_DISTRIBUTION_ALGO_DIP_BIT; /* dest ip */
		algoidx = 2;
		break;
	default:
		algomsk |= TRUNK_DISTRIBUTION_ALGO_MASKALL;
	}

	return priv->lag->set_distribution_algorithm(priv, group, algoidx, algomsk);
}

static int otto_lag_93xx_set_group2ports(struct otto_dsa_priv *priv, int group,
					 u64 members,
					 struct netdev_lag_upper_info *info)
{
	DECLARE_BITMAP(ports, ARRAY_SIZE(priv->ports));
	struct otto_lag_93xx_entry e;
	unsigned int table_pos = 0;
	u8 num_of_lag_ports = 0;
	u8 group_ports[8];
	u32 data[3];
	int i, err;

	/* Read lag table using Table control register 2 */
	int tbl = priv->lag->table();

	err = __otto_table_read(tbl, group, &data);
	if (err) {
		otto_table_release(tbl);
		return err;
	}

	bitmap_clear(ports, 0, ARRAY_SIZE(priv->ports));
	bitmap_from_arr64(ports, &members, ARRAY_SIZE(priv->ports));

	priv->lag->fill_data(data, &e);

	num_of_lag_ports = bitmap_weight(ports, ARRAY_SIZE(priv->ports));
	if (num_of_lag_ports > ARRAY_SIZE(group_ports)) {
		pr_err("%s: Number of LAG ports too high: %u", __func__,
		       num_of_lag_ports);

		otto_table_release(tbl);
		return -ENOSPC;
	}

	memset(group_ports, 0x3f, sizeof(group_ports));

	table_pos = 0;
	for_each_set_bit(i, ports, ARRAY_SIZE(priv->ports)) {
		if (!priv->ports[i].dp->lag_tx_enabled)
			continue;

		group_ports[table_pos] = i;
		table_pos++;
	}

	/* Remove tx disabled ports */
	num_of_lag_ports = table_pos;

	e.trk_dev0 = 0;
	e.trk_port0 = group_ports[0];
	e.trk_dev1 = 0;
	e.trk_port1 = group_ports[1];
	e.trk_dev2 = 0;
	e.trk_port2 = group_ports[2];
	e.trk_dev3 = 0;
	e.trk_port3 = group_ports[3];
	e.trk_dev4 = 0;
	e.trk_port4 = group_ports[4];
	e.trk_dev5 = 0;
	e.trk_port5 = group_ports[5];
	e.trk_dev6 = 0;
	e.trk_port6 = group_ports[6];
	e.trk_dev7 = 0;
	e.trk_port7 = group_ports[7];

	e.num_tx_candi = num_of_lag_ports;

	/* Without info only the members change, the LAG keeps its hash slot */
	if (info) {
		int slot = otto_lag_93xx_get_hash_slot(priv, tbl, group, info->hash_type);

		if (slot < 0) {
			otto_table_release(tbl);
			return slot;
		}

		e.l2_hash_mask_idx = slot;
		e.ip4_hash_mask_idx = slot;
		e.ip6_hash_mask_idx = slot;
	}

	priv->lag->write_data(data, &e);

	err = __otto_table_write(tbl, group, &data);
	otto_table_release(tbl);

	return err;
}

static inline void otto_lag_93xx_set_local_group2ports(struct otto_dsa_priv *priv, int group,
						       u64 ports)
{
	int reg = priv->lag->trk_mbr_ctr(group);

	if (priv->r->cpu_port >= 32) {
		regmap_write(priv->map, reg, upper_32_bits(ports));
		reg += 4;
	}
	regmap_write(priv->map, reg, lower_32_bits(ports));
}

static int otto_lag_93xx_set_port_members(struct otto_dsa_priv *priv, int group,
					  u64 members, struct netdev_lag_upper_info *info)
{
	DECLARE_BITMAP(affected_members, ARRAY_SIZE(priv->ports));
	u64 old_members = priv->lags_port_members[group];
	bool valid_group;
	u64 affected;
	size_t port;
	int ret;

	/* apply global group and port settings */
	ret = otto_lag_93xx_set_group2ports(priv, group, members, info);
	if (ret) {
		/* A join or a TX state change can fail, but a port that leaves is gone
		 * from the bond in any case. Take it out of everything else then. The
		 * next successful update of this LAG rewrites all ports of its entry.
		 */
		if (!(old_members & ~members))
			return ret;

		dev_err(priv->dev, "cannot update table entry of LAG %d on leave: %d\n",
			group, ret);
	}

	/* calculate modifications of the LAG group */
	priv->lags_port_members[group] = members;

	affected = old_members | members;

	bitmap_from_arr64(affected_members, &affected, ARRAY_SIZE(priv->ports));

	valid_group = __sw_hweight64(members);

	for_each_set_bit(port, affected_members, ARRAY_SIZE(priv->ports)) {
		bool valid = priv->lags_port_members[group] & BIT_ULL(port);

		priv->lag->set_port2group(group, port, valid);
	}

	/* apply local group and port settings */
	priv->lag->set_local_group_id(priv, group, group, valid_group);
	otto_lag_93xx_set_local_group2ports(priv, group, priv->lags_port_members[group]);

	for_each_set_bit(port, affected_members, ARRAY_SIZE(priv->ports)) {
		bool valid = priv->lags_port_members[group] & BIT_ULL(port);

		priv->lag->set_local_port2group(priv, group, port, valid);
	}

	/* write lag table (and maybe additional information) to SRAM */
	priv->lag->sync_tables(priv);

	return 0;
}

static void otto_lag_93xx_switch_init(struct otto_dsa_priv *priv)
{
	u32 trk_ctrlmask = 0;

	trk_ctrlmask |= RTL93XX_TRK_CTRL_NON_TMN_TUNNEL_HASH_SEL;
	trk_ctrlmask |= RTL93XX_TRK_CTRL_TRK_STAND_ALONE_MODE;
	trk_ctrlmask |= RTL93XX_TRK_CTRL_LOCAL_FIRST;

	regmap_write(priv->map, priv->lag->trk_ctrl, trk_ctrlmask);
}

static int otto_lag_838x_trk_mbr_ctr(int group)
{
	return RTL838X_TRK_MBR_CTR + (group << 2);
}

static int otto_lag_838x_set_distribution_algorithm(struct otto_dsa_priv *priv,
						    int group, int algoidx, u32 algomsk)
{
	bool used[2] = { false, false };
	u32 cur[2], idx;
	int i, slot = -1;

	/* RTL838x has two hash slots. Pick one by mask instead of by hash
	 * type: reuse a slot another active LAG already runs with this mask,
	 * else take one no other active LAG uses. If both are taken with other
	 * masks, refuse, so the bond runs in software and no LAG changes
	 * its hashing.
	 */
	for (i = 0; i < ARRAY_SIZE(cur); i++)
		regmap_read(priv->map, RTL838X_TRK_HASH_CTRL + (i << 2), &cur[i]);

	for (i = 0; i < priv->ds->num_lag_ids; i++) {
		if (i == group || !priv->lags_port_members[i])
			continue;
		regmap_read(priv->map, RTL838X_TRK_HASH_IDX_CTRL + ((i >> 3) << 2), &idx);
		used[(idx >> (i % 8)) & 1] = true;
	}

	for (i = 0; i < ARRAY_SIZE(cur); i++) {
		if (used[i] && cur[i] == algomsk) {
			slot = i;
			break;
		}
	}
	for (i = 0; slot < 0 && i < ARRAY_SIZE(cur); i++) {
		if (!used[i])
			slot = i;
	}
	if (slot < 0)
		return -EOPNOTSUPP;

	regmap_write_bits(priv->map, RTL838X_TRK_HASH_IDX_CTRL + ((group >> 3) << 2),
			  1 << (group % 8), slot << (group % 8));
	regmap_write(priv->map, RTL838X_TRK_HASH_CTRL + (slot << 2), algomsk);
	return 0;
}

static int otto_lag_83xx_set_port_members(struct otto_dsa_priv *priv, int group,
					  u64 members, struct netdev_lag_upper_info *info)
{
	int reg = priv->lag->trk_mbr_ctr(group);
	u64 tx_members = 0;

	priv->lags_port_members[group] = members;

	/* Only ports allowed to transmit may be trunk members in hardware, else
	 * the ASIC hashes forwarded frames onto them and they are lost. Such a
	 * port must also be blocked, see otto_stp_port_slot_state_set().
	 */
	for (int i = 0; i < ARRAY_SIZE(priv->ports); i++)
		if ((members & BIT_ULL(i)) &&
		    (!priv->lag->tx_uses_member_mask ||
		     (priv->ports[i].dp && priv->ports[i].dp->lag_tx_enabled)))
			tx_members |= BIT_ULL(i);

	if (priv->r->cpu_port >= 32) {
		regmap_write(priv->map, reg, upper_32_bits(tx_members));
		reg += 4;
	}
	regmap_write(priv->map, reg, lower_32_bits(tx_members));

	return 0;
}

static int otto_lag_839x_trk_mbr_ctr(int group)
{
	return RTL839X_TRK_MBR_CTR + (group << 3);
}

static int otto_lag_839x_set_distribution_algorithm(struct otto_dsa_priv *priv,
						    int group, int algoidx, u32 algomsk)
{
	regmap_write_bits(priv->map, RTL839X_TRK_HASH_IDX_CTRL + ((group >> 4) << 2),
			  3U << ((group & 0xf) << 1), (u32)algoidx << ((group & 0xf) << 1));
	regmap_write(priv->map, RTL839X_TRK_HASH_CTRL + (algoidx << 2), algomsk);

	return 0;
}

static int otto_lag_930x_trk_mbr_ctr(int group)
{
	return RTL930X_TRK_MBR_CTRL + (group << 2);
}

static void otto_lag_930x_set_port2group(int group, int port, bool valid)
{
	int tbl = otto_table_acquire(RTL9300_TBL_SRC_TRK_MAP);
	u32 mask = valid ? RTL930X_SRC_TRK_MAP_TRK_VALID : 0;

	mask |= FIELD_PREP(RTL930X_SRC_TRK_MAP_TRK_ID, group); // Update TRK Field.
	__otto_table_write(tbl, port, &mask);
	otto_table_release(tbl);
}

/* Write data from the data buffer into the lag-entry strucure */
static void otto_lag_930x_fill_data(u32 data[], struct otto_lag_93xx_entry *e)
{
	/* 95-64 */
	e->num_tx_candi = FIELD_GET(RTL930X_LAG_NUM_TX_CANDI, data[0]);
	e->l2_hash_mask_idx = FIELD_GET(RTL930X_LAG_L2_HASH_MSK_IDX, data[0]);
	e->ip4_hash_mask_idx = FIELD_GET(RTL930X_LAG_IP4_HASH_MSK_IDX, data[0]);
	e->ip6_hash_mask_idx = FIELD_GET(RTL930X_LAG_IP6_HASH_MSK_IDX, data[0]);
	e->flood_dlf_bcast.sep_dlf_bcast_en = FIELD_GET(RTL930X_LAG_SEP_DLF_BCAST_EN, data[0]);
	e->sep_kwn_mc_en = FIELD_GET(RTL930X_LAG_SEP_KWN_MC_EN, data[0]);
	e->trk_dev7 = FIELD_GET(RTL930X_LAG_TRK_DEV7, data[0]);
	e->trk_port7 = FIELD_GET(RTL930X_LAG_TRK_PORT7, data[0]);
	e->trk_dev6 = FIELD_GET(RTL930X_LAG_TRK_DEV6, data[0]);
	e->trk_port6 = FIELD_GET(RTL930X_LAG_TRK_PORT6, data[0]);

	/* 63-32 */
	e->trk_dev5 = FIELD_GET(RTL930X_LAG_TRK_DEV5, data[1]);
	e->trk_port5 = FIELD_GET(RTL930X_LAG_TRK_PORT5, data[1]);
	e->trk_dev4 = FIELD_GET(RTL930X_LAG_TRK_DEV4, data[1]);
	e->trk_port4 = FIELD_GET(RTL930X_LAG_TRK_PORT4, data[1]);
	e->trk_dev3 = FIELD_GET(RTL930X_LAG_TRK_DEV3, data[1]);
	e->trk_port3 = FIELD_GET(RTL930X_LAG_TRK_PORT3, data[1]);

	/* 31-0 */
	e->trk_dev2 = FIELD_GET(RTL930X_LAG_TRK_DEV2, data[2]);
	e->trk_port2 = FIELD_GET(RTL930X_LAG_TRK_PORT2, data[2]);
	e->trk_dev1 = FIELD_GET(RTL930X_LAG_TRK_DEV1, data[2]);
	e->trk_port1 = FIELD_GET(RTL930X_LAG_TRK_PORT1, data[2]);
	e->trk_dev0 = FIELD_GET(RTL930X_LAG_TRK_DEV0, data[2]);
	e->trk_port0 = FIELD_GET(RTL930X_LAG_TRK_PORT0, data[2]);
}

/* Write lag-entry data into buffer */
static void otto_lag_930x_write_data(u32 data[], struct otto_lag_93xx_entry *e)
{
	/* 95-64 */
	data[0] = FIELD_PREP(RTL930X_LAG_NUM_TX_CANDI, e->num_tx_candi);
	data[0] |= FIELD_PREP(RTL930X_LAG_L2_HASH_MSK_IDX, e->l2_hash_mask_idx);
	data[0] |= FIELD_PREP(RTL930X_LAG_IP4_HASH_MSK_IDX, e->ip4_hash_mask_idx);
	data[0] |= FIELD_PREP(RTL930X_LAG_IP6_HASH_MSK_IDX, e->ip6_hash_mask_idx);
	data[0] |= FIELD_PREP(RTL930X_LAG_SEP_DLF_BCAST_EN, e->flood_dlf_bcast.sep_dlf_bcast_en);
	data[0] |= FIELD_PREP(RTL930X_LAG_SEP_KWN_MC_EN, e->sep_kwn_mc_en);
	data[0] |= FIELD_PREP(RTL930X_LAG_TRK_DEV7, e->trk_dev7);
	data[0] |= FIELD_PREP(RTL930X_LAG_TRK_PORT7, e->trk_port7);
	data[0] |= FIELD_PREP(RTL930X_LAG_TRK_DEV6, e->trk_dev6);
	data[0] |= FIELD_PREP(RTL930X_LAG_TRK_PORT6, e->trk_port6);

	/* 63-32 */
	data[1] = FIELD_PREP(RTL930X_LAG_TRK_DEV5, e->trk_dev5);
	data[1] |= FIELD_PREP(RTL930X_LAG_TRK_PORT5, e->trk_port5);
	data[1] |= FIELD_PREP(RTL930X_LAG_TRK_DEV4, e->trk_dev4);
	data[1] |= FIELD_PREP(RTL930X_LAG_TRK_PORT4, e->trk_port4);
	data[1] |= FIELD_PREP(RTL930X_LAG_TRK_DEV3, e->trk_dev3);
	data[1] |= FIELD_PREP(RTL930X_LAG_TRK_PORT3, e->trk_port3);

	/* 31-0 */
	data[2] = FIELD_PREP(RTL930X_LAG_TRK_DEV2, e->trk_dev2);
	data[2] |= FIELD_PREP(RTL930X_LAG_TRK_PORT2, e->trk_port2);
	data[2] |= FIELD_PREP(RTL930X_LAG_TRK_DEV1, e->trk_dev1);
	data[2] |= FIELD_PREP(RTL930X_LAG_TRK_PORT1, e->trk_port1);
	data[2] |= FIELD_PREP(RTL930X_LAG_TRK_DEV0, e->trk_dev0);
	data[2] |= FIELD_PREP(RTL930X_LAG_TRK_PORT0, e->trk_port0);
}

static void otto_lag_930x_set_local_group_id(struct otto_dsa_priv *priv,
					     int local_group, int global_group, bool valid)
{
	u32 mask = 0;

	mask |= valid ? RTL930X_TRK_ID_CTRL_TRK_VALID : 0;
	mask |= FIELD_PREP(RTL930X_TRK_ID_CTRL_TRK_ID, global_group);
	regmap_write(priv->map, RTL930X_TRK_ID_CTRL + (4 * local_group), mask);
}

static void otto_lag_930x_set_local_port2group(struct otto_dsa_priv *priv,
					       int group, int port, bool valid)
{
	u32 mask = 0;

	mask |= valid ? RTL930X_LOCAL_PORT_TRK_MAP_IS_TRK_MBR : 0;
	mask |= FIELD_PREP(RTL930X_LOCAL_PORT_TRK_MAP_TRK_ID, group);
	regmap_write(priv->map, RTL930X_LOCAL_PORT_TRK_MAP + (4 * port), mask);
}

static void otto_lag_930x_sync_tables(struct otto_dsa_priv *priv)
{
	u32 val;
	int ret;

	regmap_write(priv->map, RTL930X_TRK_LOCAL_TBL_REFRESH, BIT(0));

	ret = regmap_read_poll_timeout(priv->map, RTL930X_TRK_LOCAL_TBL_REFRESH,
				       val, !(val & BIT(0)), 20, 10000);
	if (ret)
		pr_err("%s: timeout\n", __func__);
}

static int otto_lag_930x_table(void)
{
	return otto_table_acquire(RTL9300_TBL_LAG);
}

static int otto_lag_931x_trk_mbr_ctr(int group)
{
	return RTL931X_TRK_MBR_CTRL + (group << 3);
}

static void otto_lag_931x_set_port2group(int group, int port, bool valid)
{
	u32 trk_id_valid = valid ? RTL931X_SRC_TRK_MAP_TRK_ID_VALID : 0;
	int tbl = otto_table_acquire(RTL9310_TBL_SRC_TRK_MAP);
	u32 mask = 0;

	mask |= trk_id_valid;
	/* Update TRK Field */
	mask |= FIELD_PREP(RTL931X_SRC_TRK_MAP_TRK_ID, group);

	__otto_table_write(tbl, port, &mask);
	otto_table_release(tbl);
}

/* Write data from the data buffer into the lag-entry strucure */
static void otto_lag_931x_fill_data(u32 data[], struct otto_lag_93xx_entry *e)
{
	/* 95-64 */
	e->num_tx_candi = FIELD_GET(RTL931X_LAG_NUM_TX_CANDI, data[0]);
	e->l2_hash_mask_idx = FIELD_GET(RTL931X_LAG_L2_HASH_MSK_IDX, data[0]);
	e->ip4_hash_mask_idx = FIELD_GET(RTL931X_LAG_IP4_HASH_MSK_IDX, data[0]);
	e->ip6_hash_mask_idx = FIELD_GET(RTL931X_LAG_IP6_HASH_MSK_IDX, data[0]);
	e->flood_dlf_bcast.sep_flood_en = FIELD_GET(RTL931X_LAG_SEP_FLOOD_EN, data[0]);
	e->sep_kwn_mc_en = FIELD_GET(RTL931X_LAG_SEP_KWN_MC_EN, data[0]);
	e->trk_dev7 = FIELD_GET(RTL931X_LAG_TRK_DEV7, data[0]);
	e->trk_port7 = FIELD_GET(RTL931X_LAG_TRK_PORT7, data[0]);
	e->trk_dev6 = FIELD_GET(RTL931X_LAG_TRK_DEV6, data[0]);
	e->trk_port6 = FIELD_GET(RTL931X_LAG_TRK_PORT6, data[0]);

	/* 63-32 */
	e->trk_dev5 = FIELD_GET(RTL931X_LAG_TRK_DEV5, data[1]);
	e->trk_port5 = FIELD_GET(RTL931X_LAG_TRK_PORT5, data[1]);
	e->trk_dev4 = FIELD_GET(RTL931X_LAG_TRK_DEV4, data[1]);
	e->trk_port4 = FIELD_GET(RTL931X_LAG_TRK_PORT4, data[1]);
	e->trk_dev3 = FIELD_GET(RTL931X_LAG_TRK_DEV3, data[1]);
	e->trk_port3 = FIELD_GET(RTL931X_LAG_TRK_PORT3, data[1]);

	/* 31-0 */
	e->trk_dev2 = FIELD_GET(RTL931X_LAG_TRK_DEV2, data[2]);
	e->trk_port2 = FIELD_GET(RTL931X_LAG_TRK_PORT2, data[2]);
	e->trk_dev1 = FIELD_GET(RTL931X_LAG_TRK_DEV1, data[2]);
	e->trk_port1 = FIELD_GET(RTL931X_LAG_TRK_PORT1, data[2]);
	e->trk_dev0 = FIELD_GET(RTL931X_LAG_TRK_DEV0, data[2]);
	e->trk_port0 = FIELD_GET(RTL931X_LAG_TRK_PORT0, data[2]);
}

/* Write lag-entry data into buffer */
static void otto_lag_931x_write_data(u32 data[], struct otto_lag_93xx_entry *e)
{
	/* 95-64 */
	data[0] = FIELD_PREP(RTL931X_LAG_NUM_TX_CANDI, e->num_tx_candi);
	data[0] |= FIELD_PREP(RTL931X_LAG_L2_HASH_MSK_IDX, e->l2_hash_mask_idx);
	data[0] |= FIELD_PREP(RTL931X_LAG_IP4_HASH_MSK_IDX, e->ip4_hash_mask_idx);
	data[0] |= FIELD_PREP(RTL931X_LAG_IP6_HASH_MSK_IDX, e->ip6_hash_mask_idx);
	data[0] |= FIELD_PREP(RTL931X_LAG_SEP_FLOOD_EN, e->flood_dlf_bcast.sep_flood_en);
	data[0] |= FIELD_PREP(RTL931X_LAG_SEP_KWN_MC_EN, e->sep_kwn_mc_en);
	data[0] |= FIELD_PREP(RTL931X_LAG_TRK_DEV7, e->trk_dev7);
	data[0] |= FIELD_PREP(RTL931X_LAG_TRK_PORT7, e->trk_port7);
	data[0] |= FIELD_PREP(RTL931X_LAG_TRK_DEV6, e->trk_dev6);
	data[0] |= FIELD_PREP(RTL931X_LAG_TRK_PORT6, e->trk_port6);

	/* 63-32 */
	data[1] = FIELD_PREP(RTL931X_LAG_TRK_DEV5, e->trk_dev5);
	data[1] |= FIELD_PREP(RTL931X_LAG_TRK_PORT5, e->trk_port5);
	data[1] |= FIELD_PREP(RTL931X_LAG_TRK_DEV4, e->trk_dev4);
	data[1] |= FIELD_PREP(RTL931X_LAG_TRK_PORT4, e->trk_port4);
	data[1] |= FIELD_PREP(RTL931X_LAG_TRK_DEV3, e->trk_dev3);
	data[1] |= FIELD_PREP(RTL931X_LAG_TRK_PORT3, e->trk_port3);

	/* 31-0 */
	data[2] = FIELD_PREP(RTL931X_LAG_TRK_DEV2, e->trk_dev2);
	data[2] |= FIELD_PREP(RTL931X_LAG_TRK_PORT2, e->trk_port2);
	data[2] |= FIELD_PREP(RTL931X_LAG_TRK_DEV1, e->trk_dev1);
	data[2] |= FIELD_PREP(RTL931X_LAG_TRK_PORT1, e->trk_port1);
	data[2] |= FIELD_PREP(RTL931X_LAG_TRK_DEV0, e->trk_dev0);
	data[2] |= FIELD_PREP(RTL931X_LAG_TRK_PORT0, e->trk_port0);
}

static void otto_lag_931x_set_local_group_id(struct otto_dsa_priv *priv,
					     int local_group, int global_group, bool valid)
{
	u32 mask = 0;

	mask |= valid ? RTL931X_TRK_ID_CTRL_TRK_VALID : 0;
	mask |= FIELD_PREP(RLT931X_TRK_ID_CTRL_TRK_ID, global_group);
	regmap_write(priv->map, RTL931X_TRK_ID_CTRL + (4 * local_group), mask);
}

static void otto_lag_931x_set_local_port2group(struct otto_dsa_priv *priv,
					       int group, int port, bool valid)
{
	u32 mask = 0;

	mask |= valid ? RTL931X_LOCAL_PORT_TRK_MAP_IS_TRK_MBR : 0;
	mask |= FIELD_PREP(RTL931X_LOCAL_PORT_TRK_MAP_TRK_ID, group);
	regmap_write(priv->map, RTL931X_LOCAL_PORT_TRK_MAP + (4 * port), mask);
}

static void otto_lag_931x_sync_tables(struct otto_dsa_priv *priv)
{
	u32 val;
	int ret;

	regmap_write(priv->map, RTL931X_TRK_LOCAL_TBL_REFRESH, BIT(0));

	ret = regmap_read_poll_timeout(priv->map, RTL931X_TRK_LOCAL_TBL_REFRESH,
				       val, !(val & BIT(0)), 20, 10000);
	if (ret)
		pr_err("%s: timeout\n", __func__);
}

static int otto_lag_931x_table(void)
{
	return otto_table_acquire(RTL9310_TBL_LAG);
}

const struct otto_lag_cfg otto_lag_838x_cfg = {
	.num_lag_ids = 8,
	.tx_uses_member_mask = true,

	.set_distribution_algorithm = otto_lag_838x_set_distribution_algorithm,
	.set_port_members = otto_lag_83xx_set_port_members,
	.setup_algomask = otto_lag_83xx_setup_algomask,
	.trk_mbr_ctr = otto_lag_838x_trk_mbr_ctr,
};

const struct otto_lag_cfg otto_lag_839x_cfg = {
	.num_lag_ids = 16,
	.tx_uses_member_mask = true,

	.set_distribution_algorithm = otto_lag_839x_set_distribution_algorithm,
	.set_port_members = otto_lag_83xx_set_port_members,
	.setup_algomask = otto_lag_83xx_setup_algomask,
	.trk_mbr_ctr = otto_lag_839x_trk_mbr_ctr,
};

const struct otto_lag_cfg otto_lag_930x_cfg = {
	.num_lag_ids = 16,
	.trk_ctrl = RTL930X_TRK_CTRL,
	.trk_hash_ctrl = RTL930X_TRK_HASH_CTRL,

	.fill_data = otto_lag_930x_fill_data,
	.prepare_fdb = otto_lag_93xx_prepare_fdb,
	.set_local_group_id = otto_lag_930x_set_local_group_id,
	.set_local_port2group = otto_lag_930x_set_local_port2group,
	.set_port2group = otto_lag_930x_set_port2group,
	.set_port_members = otto_lag_93xx_set_port_members,
	.switch_init = otto_lag_93xx_switch_init,
	.sync_tables = otto_lag_930x_sync_tables,
	.table = otto_lag_930x_table,
	.trk_mbr_ctr = otto_lag_930x_trk_mbr_ctr,
	.write_data = otto_lag_930x_write_data,
};

const struct otto_lag_cfg otto_lag_931x_cfg = {
	.num_lag_ids = 16,
	.trk_ctrl = RTL931X_TRK_CTRL,
	.trk_hash_ctrl = RTL931X_TRK_HASH_CTRL,

	.fill_data = otto_lag_931x_fill_data,
	.prepare_fdb = otto_lag_93xx_prepare_fdb,
	.set_local_group_id = otto_lag_931x_set_local_group_id,
	.set_local_port2group = otto_lag_931x_set_local_port2group,
	.set_port2group = otto_lag_931x_set_port2group,
	.set_port_members = otto_lag_93xx_set_port_members,
	.switch_init = otto_lag_93xx_switch_init,
	.sync_tables = otto_lag_931x_sync_tables,
	.table = otto_lag_931x_table,
	.trk_mbr_ctr = otto_lag_931x_trk_mbr_ctr,
	.write_data = otto_lag_931x_write_data,
};
