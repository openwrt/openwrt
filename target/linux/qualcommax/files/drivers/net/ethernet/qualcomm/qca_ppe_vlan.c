// SPDX-License-Identifier: GPL-2.0-or-later OR MIT

#include <linux/bitmap.h>
#include <linux/if_bridge.h>

#include "qca_ppe.h"

int ppe_xlt_idx_alloc(struct qca_ppe_priv *priv)
{
	int idx;

	lockdep_assert_held(&priv->vlan_lock);

	idx = find_first_zero_bit(priv->xlt_bitmap, PPE_XLT_TBL_NUM);
	if (idx >= PPE_XLT_TBL_NUM)
		return -ENOSPC;

	set_bit(idx, priv->xlt_bitmap);
	return idx;
}

static void ppe_xlt_rule_set(struct qca_ppe_priv *priv, int idx,
			     u8 port_bmp, u16 vid, bool untagged)
{
	u32 w0, w1;

	/* The frame-format fields are match bitmaps, so a zero matches no frame
	 * at all and the rule never fires. These keys are single-tagged, which
	 * leaves the S-tag side to accept the untagged format.
	 */
	w0 = PPE_XLT_VALID | FIELD_PREP(PPE_XLT_PORT_BMP, port_bmp) |
	     FIELD_PREP(PPE_XLT_SKEY_FMT, PPE_XLT_SKEY_UNTAGGED);
	w1 = 0;

	/* The bridge classifies a priority-tagged frame by the PVID too. */
	if (untagged) {
		w0 |= PPE_XLT_CKEY_FMT_0;
		w1 |= FIELD_PREP(PPE_XLT_CKEY_FMT_1,
				  PPE_XLT_CKEY_PRIO_TAGGED >> 1);
	} else {
		w1 |= FIELD_PREP(PPE_XLT_CKEY_FMT_1,
				  PPE_XLT_CKEY_TAGGED >> 1);
		w1 |= PPE_XLT_CKEY_VID_INCL;
		w1 |= FIELD_PREP(PPE_XLT_CKEY_VID, vid);
	}

	regmap_write(priv->regmap, PPE_XLT_RULE_TBL(idx), w0);
	regmap_write(priv->regmap, PPE_XLT_RULE_W1(idx), w1);
	regmap_write(priv->regmap, PPE_XLT_RULE_TBL(idx) + 8, 0);
}

/* Classify into the VLAN's VSI and leave the tag alone: the VSI carries the
 * domain from here on, while the tag still has to reach the CPU for the software
 * bridge and survive to a port that egresses this VLAN tagged. Which ports strip
 * it is EG_VSI_TAG's decision, not this rule's. A frame the PVID classifies has
 * no tag to keep, so it is given the VLAN's: a port that egresses the VLAN
 * tagged writes the frame's VID, which would otherwise be 0.
 */
static void ppe_xlt_action_set(struct qca_ppe_priv *priv, int idx, u32 vsi,
			       u16 pvid)
{
	regmap_write(priv->regmap, PPE_XLT_ACTION_TBL(idx),
		     pvid ? FIELD_PREP(PPE_XLT_CVID_CMD,
				       PPE_XLT_CVID_ADDORREPLACE) |
			    FIELD_PREP(PPE_XLT_CVID, pvid) : 0);
	regmap_write(priv->regmap, PPE_XLT_ACTION_W1(idx),
		     PPE_XLT_VSI_CMD | FIELD_PREP(PPE_XLT_VSI, vsi));
}

static void ppe_xlt_clear(struct qca_ppe_priv *priv, int idx)
{
	regmap_write(priv->regmap, PPE_XLT_RULE_TBL(idx), 0);
	regmap_write(priv->regmap, PPE_XLT_RULE_W1(idx), 0);
	regmap_write(priv->regmap, PPE_XLT_RULE_TBL(idx) + 8, 0);
	regmap_write(priv->regmap, PPE_XLT_ACTION_TBL(idx), 0);
	regmap_write(priv->regmap, PPE_XLT_ACTION_W1(idx), 0);
}

void ppe_xlt_idx_free(struct qca_ppe_priv *priv, int *idx)
{
	lockdep_assert_held(&priv->vlan_lock);

	ppe_xlt_clear(priv, *idx);
	clear_bit(*idx, priv->xlt_bitmap);
	*idx = -1;
}

/* The trap for link-local frames comes after the translation, so none may be
 * dropped here. The lowest matching index wins: the last rule gets what no
 * VLAN's rule takes, and only the trap lets a frame out of a VSI that has no
 * members.
 */
static void ppe_xlt_no_vlan_set(struct qca_ppe_priv *priv, u32 ports)
{
	regmap_write(priv->regmap, PPE_XLT_RULE_TBL(PPE_XLT_NO_VLAN),
		     PPE_XLT_VALID | FIELD_PREP(PPE_XLT_PORT_BMP, ports) |
		     PPE_XLT_SKEY_FMT | PPE_XLT_CKEY_FMT_0);
	regmap_write(priv->regmap, PPE_XLT_RULE_W1(PPE_XLT_NO_VLAN),
		     PPE_XLT_CKEY_FMT_1);
	regmap_write(priv->regmap, PPE_XLT_RULE_TBL(PPE_XLT_NO_VLAN) + 8, 0);
}

static void ppe_eg_vsi_tag_port_set(struct qca_ppe_priv *priv,
				    u32 vsi, int port, u32 mode)
{
	regmap_update_bits(priv->regmap, PPE_EG_VSI_TAG(vsi),
			   0x3 << (port * 2), (mode & 0x3) << (port * 2));
}

static void ppe_port_def_cvid_set(struct qca_ppe_priv *priv,
				  int port, u16 vid, bool enable)
{
	regmap_update_bits(priv->regmap, PPE_PORT_DEF_VID(port),
			   PPE_PORT_DEF_CVID | PPE_PORT_DEF_CVID_EN,
			   enable ? FIELD_PREP(PPE_PORT_DEF_CVID, vid) |
			   PPE_PORT_DEF_CVID_EN : 0);
}

struct qca_ppe_vlan_entry *
ppe_vlan_find(struct qca_ppe_priv *priv, struct net_device *br_dev, u16 vid)
{
	int i;

	for (i = 0; i < PPE_VSI_MAX; i++)
		if (priv->vlans[i].br_dev == br_dev &&
		    priv->vlans[i].vid == vid)
			return &priv->vlans[i];

	return NULL;
}

static struct qca_ppe_vlan_entry *
ppe_vlan_alloc(struct qca_ppe_priv *priv, struct net_device *br_dev,
	       u16 vid)
{
	struct qca_ppe_vlan_entry *entry;
	int vsi, i;

	vsi = ppe_vsi_alloc(priv);
	if (vsi < 0)
		return NULL;

	for (i = 0; i < PPE_VSI_MAX; i++) {
		if (priv->vlans[i].br_dev)
			continue;

		entry = &priv->vlans[i];
		entry->br_dev = br_dev;
		entry->vid = vid;
		entry->vsi = vsi;
		entry->pvid_ports = 0;
		entry->xlt_idx = -1;
		entry->xlt_pvid_idx = -1;
		return entry;
	}

	ppe_vsi_free(priv, vsi);
	return NULL;
}

static void ppe_vlan_free(struct qca_ppe_priv *priv,
			  struct qca_ppe_vlan_entry *entry)
{
	if (entry->xlt_idx >= 0)
		ppe_xlt_idx_free(priv, &entry->xlt_idx);
	if (entry->xlt_pvid_idx >= 0)
		ppe_xlt_idx_free(priv, &entry->xlt_pvid_idx);
	ppe_flow_purge_vsi(priv, entry->vsi);
	ppe_vsi_free(priv, entry->vsi);
	entry->br_dev = NULL;
}

/* The ports a VLAN's rules name. A bridge that does not filter classifies by
 * its own VSI, so a VLAN it does not enforce names none of its ports; the entry
 * stays, because the bridge VLANs are not offered again when filtering comes
 * back on. The CPU port is never a key: the host sends each frame formatted
 * for the port it names, and a frame for a port outside the bridge that
 * carried the VLAN's VID would be classified into a VSI that cannot reach it.
 */
static u32 ppe_vlan_ports(struct qca_ppe_priv *priv,
			  struct qca_ppe_vlan_entry *entry)
{
	return entry->ports & priv->vlan_filtering;
}

static void ppe_vlan_members_update(struct qca_ppe_priv *priv,
				    struct qca_ppe_vlan_entry *entry)
{
	u32 ports = ppe_vlan_ports(priv, entry);

	ppe_vsi_member_set(priv, entry->vsi,
			   ports ? ports | BIT(QCA_PPE_CPU_PORT) : 0);
}

static void ppe_vlan_pvid_update(struct qca_ppe_priv *priv,
				 struct qca_ppe_vlan_entry *entry)
{
	if (!entry->pvid_ports && entry->xlt_pvid_idx >= 0) {
		ppe_xlt_idx_free(priv, &entry->xlt_pvid_idx);
		return;
	}

	if (entry->pvid_ports)
		ppe_xlt_rule_set(priv, entry->xlt_pvid_idx,
				 entry->pvid_ports & priv->vlan_filtering,
				 0, true);
}

int qca_ppe_vlan_setup(struct dsa_switch *ds)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	int i;

	for (i = 0; i < ds->num_ports; i++) {
		u32 mode = dsa_is_user_port(ds, i) ?
			   PPE_EG_UNMODIFIED : PPE_EG_UNTOUCHED;

		/* VSI_TAG_EN resets set; only a filtering port takes it. */
		regmap_update_bits(priv->regmap, PPE_PORT_EG_VLAN(i),
				   PPE_PORT_EG_VLAN_CTAG_MODE |
				   PPE_PORT_EG_VLAN_STAG_MODE |
				   PPE_PORT_EG_VSI_TAG_EN,
				   FIELD_PREP(PPE_PORT_EG_VLAN_CTAG_MODE, mode) |
				   FIELD_PREP(PPE_PORT_EG_VLAN_STAG_MODE, mode));
	}

	for (i = 0; i < PPE_VSI_MAX; i++)
		regmap_write(priv->regmap, PPE_EG_VSI_TAG(i),
			     PPE_EG_VSI_TAG_UNMODIFIED);

	regmap_update_bits(priv->regmap, PPE_EG_BRIDGE_CONFIG,
			   PPE_EG_L2_EDIT_EN, PPE_EG_L2_EDIT_EN);

	/* An entry nobody has written holds every port as a member. */
	set_bit(PPE_VSI_NO_VLAN, priv->vsi_bitmap);
	regmap_write(priv->regmap, PPE_VSI_TBL(PPE_VSI_NO_VLAN), 0);
	regmap_write(priv->regmap, PPE_VSI_TBL(PPE_VSI_NO_VLAN) + 4, 0);

	set_bit(PPE_XLT_NO_VLAN, priv->xlt_bitmap);
	ppe_xlt_action_set(priv, PPE_XLT_NO_VLAN, PPE_VSI_NO_VLAN, 0);

	return 0;
}

int qca_ppe_port_vlan_filtering(struct dsa_switch *ds, int port,
				bool vlan_filtering,
				struct netlink_ext_ack *extack)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	int i;

	guard(mutex)(&priv->flow_lock);
	guard(mutex)(&priv->vlan_lock);

	regmap_update_bits(priv->regmap, PPE_PORT_EG_VLAN(port),
			   PPE_PORT_EG_VSI_TAG_EN,
			   vlan_filtering ? PPE_PORT_EG_VSI_TAG_EN : 0);

	/* A miss would take the bridge's own VSI, past the VLAN filter. */
	regmap_update_bits(priv->regmap, PPE_PORT_VLAN_CFG(port),
			   PPE_VLAN_XLT_MISS_FWD,
			   vlan_filtering ?
			   FIELD_PREP(PPE_VLAN_XLT_MISS_FWD, PPE_XLT_MISS_DROP) : 0);

	if (vlan_filtering)
		priv->vlan_filtering |= BIT(port);
	else
		priv->vlan_filtering &= ~BIT(port);

	ppe_xlt_no_vlan_set(priv, priv->vlan_filtering);

	/* A virtual port classifies into the bridge's own VSI whatever the
	 * VLANs, so its flows are only right while the bridge does not filter.
	 */
	if (priv->port_br_dev[port])
		ppe_flow_drop_vp(priv, -1, priv->port_br_dev[port]);

	ppe_port_def_cvid_set(priv, port, priv->port_pvid[port],
			      vlan_filtering && priv->port_pvid[port]);

	for (i = 0; i < PPE_VSI_MAX; i++) {
		struct qca_ppe_vlan_entry *entry = &priv->vlans[i];

		if (!entry->br_dev || !(entry->ports & BIT(port)))
			continue;

		ppe_xlt_rule_set(priv, entry->xlt_idx,
				 ppe_vlan_ports(priv, entry), entry->vid,
				 false);
		ppe_vlan_pvid_update(priv, entry);
		ppe_vlan_members_update(priv, entry);
	}

	ppe_flow_port_untagged_sync(priv, port);

	return 0;
}

static void ppe_vlan_port_remove(struct qca_ppe_priv *priv,
				 struct qca_ppe_vlan_entry *entry, int port)
{
	entry->ports &= ~BIT(port);
	ppe_eg_vsi_tag_port_set(priv, entry->vsi, port, PPE_EG_UNMODIFIED);

	if (priv->port_pvid[port] == entry->vid) {
		ppe_port_def_cvid_set(priv, port, 0, false);
		priv->port_pvid[port] = 0;
		entry->pvid_ports &= ~BIT(port);
	}

	if (!entry->ports) {
		ppe_vlan_free(priv, entry);
		return;
	}

	ppe_xlt_rule_set(priv, entry->xlt_idx, ppe_vlan_ports(priv, entry),
			 entry->vid, false);
	ppe_vlan_pvid_update(priv, entry);
	ppe_vlan_members_update(priv, entry);
}

int qca_ppe_port_vlan_add(struct dsa_switch *ds, int port,
			  const struct switchdev_obj_port_vlan *vlan,
			  struct netlink_ext_ack *extack)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	struct net_device *br_dev = priv->port_br_dev[port];
	bool untagged = vlan->flags & BRIDGE_VLAN_INFO_UNTAGGED;
	bool pvid = vlan->flags & BRIDGE_VLAN_INFO_PVID;
	struct qca_ppe_vlan_entry *entry;
	u16 vid = vlan->vid;
	int idx;

	if (!br_dev)
		return 0;

	guard(mutex)(&priv->flow_lock);
	guard(mutex)(&priv->vlan_lock);

	entry = ppe_vlan_find(priv, br_dev, vid);
	if (!entry) {
		entry = ppe_vlan_alloc(priv, br_dev, vid);
		if (!entry)
			return -ENOSPC;
	}

	if (entry->xlt_idx < 0) {
		idx = ppe_xlt_idx_alloc(priv);
		if (idx < 0)
			goto err_free_entry;
		entry->xlt_idx = idx;
	}

	if (pvid && entry->xlt_pvid_idx < 0) {
		idx = ppe_xlt_idx_alloc(priv);
		if (idx < 0)
			goto err_free_entry;
		entry->xlt_pvid_idx = idx;
	}

	entry->ports |= BIT(port);

	/* The action names the VSI the rule classifies into, so it is programmed
	 * first: a rule made live over the action of whichever VLAN held the
	 * index before would bridge the frame in that VLAN's domain.
	 */
	ppe_xlt_action_set(priv, entry->xlt_idx, entry->vsi, 0);
	ppe_xlt_rule_set(priv, entry->xlt_idx, ppe_vlan_ports(priv, entry), vid,
			 false);

	ppe_eg_vsi_tag_port_set(priv, entry->vsi, port,
				untagged ? PPE_EG_UNTAGGED : PPE_EG_TAGGED);

	if (pvid) {
		/* The bridge notifies only the vid coming in, so the entry that
		 * held this port's untagged rule gives it up here or keeps a
		 * member it no longer has.
		 */
		if (priv->port_pvid[port] != vid) {
			struct qca_ppe_vlan_entry *old;

			old = ppe_vlan_find(priv, br_dev,
					    priv->port_pvid[port]);
			if (old) {
				old->pvid_ports &= ~BIT(port);
				ppe_vlan_pvid_update(priv, old);
			}
		}

		ppe_port_def_cvid_set(priv, port, vid,
				      priv->vlan_filtering & BIT(port));
		priv->port_pvid[port] = vid;
		entry->pvid_ports |= BIT(port);

		ppe_xlt_action_set(priv, entry->xlt_pvid_idx, entry->vsi, vid);
		ppe_xlt_rule_set(priv, entry->xlt_pvid_idx,
				 entry->pvid_ports & priv->vlan_filtering,
				 0, true);
	} else if (priv->port_pvid[port] == vid) {
		ppe_port_def_cvid_set(priv, port, 0, false);
		priv->port_pvid[port] = 0;
		entry->pvid_ports &= ~BIT(port);

		ppe_vlan_pvid_update(priv, entry);
	}

	ppe_vlan_members_update(priv, entry);
	ppe_flow_port_untagged_sync(priv, port);

	return 0;

err_free_entry:
	if (!entry->ports)
		ppe_vlan_free(priv, entry);
	return -ENOSPC;
}

int qca_ppe_port_vlan_del(struct dsa_switch *ds, int port,
			  const struct switchdev_obj_port_vlan *vlan)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	struct net_device *br_dev = priv->port_br_dev[port];
	struct qca_ppe_vlan_entry *entry;
	u16 vid = vlan->vid;

	if (!br_dev)
		return 0;

	guard(mutex)(&priv->flow_lock);
	guard(mutex)(&priv->vlan_lock);

	entry = ppe_vlan_find(priv, br_dev, vid);
	if (!entry)
		return 0;

	ppe_vlan_port_remove(priv, entry, port);
	ppe_flow_port_untagged_sync(priv, port);

	return 0;
}
