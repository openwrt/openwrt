/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_VLAN_H
#define _OTTO_VLAN_H

#include <linux/netlink.h>
#include <linux/types.h>
#include <net/dsa.h>
#include <net/switchdev.h>

struct otto_dsa_priv;

/* VLAN definitions shared with family and debug code. */
#define RTL838X_VLAN_CTRL			(0x3a74)
#define RTL838X_VLAN_PORT_EGR_FLTR		(0x3a84)
#define RTL838X_VLAN_PORT_IGR_FLTR		(0x3a7c)
#define RTL838X_VLAN_PROFILE_MAX		7

#define RTL839X_VLAN_CTRL			(0x26d4)
#define RTL839X_VLAN_PORT_EGR_FLTR		(0x27c4)
#define RTL839X_VLAN_PORT_IGR_FLTR		(0x27b4)
#define RTL839X_VLAN_PROFILE_MAX		7

#define RTL930X_VLAN_PORT_EGR_FLTR		(0x83c8)
#define RTL930X_VLAN_PORT_IGR_FLTR		(0x83c0)
#define RTL930X_VLAN_PROFILE_MAX		7

#define RTL931X_VLAN_PORT_EGR_FLTR		(0x96c4)
#define RTL931X_VLAN_PORT_IGR_FLTR		(0x96b4)
#define RTL931X_VLAN_PROFILE_MAX		15

#define MAX_VLANS				4096

enum igr_filter {
	IGR_FORWARD = 0,
	IGR_DROP = 1,
	IGR_TRAP = 2,
};

enum egr_filter {
	EGR_DISABLE = 0,
	EGR_ENABLE = 1,
};

enum pbvlan_mode {
	PBVLAN_MODE_UNTAG_AND_PRITAG = 0,
	PBVLAN_MODE_UNTAG_ONLY,
	PBVLAN_MODE_ALL_PKT,
};

struct otto_vlan_info {
	u64 untagged_ports;
	u64 member_ports;
	u8 profile_id;
	bool hash_mc_fid;
	bool hash_uc_fid;
	u8 fid; /* AKA MSTI */

	/* The following fields are used only by the RTL931X */
	int if_id;		/* Interface (index in L3_EGR_INTF_IDX) */
	u16 multicast_grp_mask;
	int l2_tunnel_list_id;
};

struct otto_vlan_profile {
	union {
		struct {
			u64 l2;
			u64 ip;
			u64 ip6;
		} pmsks;
		struct {
			u16 l2;
			u16 ip;
			u16 ip6;
		} pmsks_idx;
	} unkn_mc_fld;

	int l2_learn;

	u8 pmsk_is_idx:1, routing_ipuc:1, routing_ip6uc:1,
	   routing_ipmc:1, routing_ip6mc:1, bridge_ipmc:1, bridge_ip6mc:1;
};

void otto_vlan_838x_set_egr_filter(struct otto_dsa_priv *priv, int port, enum egr_filter state);
void otto_vlan_838x_tables_read(u32 vlan, struct otto_vlan_info *info);
void otto_vlan_838x_set_tagged(u32 vlan, struct otto_vlan_info *info);
void otto_vlan_838x_set_untagged(u32 vlan, u64 portmask);
void otto_vlan_838x_port_forward_on_inner(struct otto_dsa_priv *priv, int port, bool is_set);
int otto_vlan_838x_profile_get(struct otto_dsa_priv *priv, int idx,
			       struct otto_vlan_profile *profile);
void otto_vlan_838x_profile_setup(struct otto_dsa_priv *priv, int profile);
void otto_vlan_838x_port_keep_tag_set(struct otto_dsa_priv *priv, int port, bool keep_outer,
				      bool keep_inner);
void otto_vlan_838x_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid,
				  bool all_frames);
void otto_vlan_838x_port_qinq_set(struct otto_dsa_priv *priv, int port, bool enable);
void otto_vlan_838x_profile_dump(struct otto_dsa_priv *priv, int idx);

void otto_vlan_839x_set_egr_filter(struct otto_dsa_priv *priv, int port, enum egr_filter state);
void otto_vlan_839x_tables_read(u32 vlan, struct otto_vlan_info *info);
void otto_vlan_839x_set_tagged(u32 vlan, struct otto_vlan_info *info);
void otto_vlan_839x_set_untagged(u32 vlan, u64 portmask);
void otto_vlan_839x_port_forward_on_inner(struct otto_dsa_priv *priv, int port, bool is_set);
int otto_vlan_839x_profile_get(struct otto_dsa_priv *priv, int idx,
			       struct otto_vlan_profile *profile);
void otto_vlan_839x_profile_setup(struct otto_dsa_priv *priv, int profile);
void otto_vlan_839x_profile_dump(struct otto_dsa_priv *priv, int idx);
void otto_vlan_839x_port_keep_tag_set(struct otto_dsa_priv *priv, int port, bool keep_outer,
				      bool keep_inner);
void otto_vlan_839x_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid,
				  bool all_frames);
void otto_vlan_839x_port_qinq_set(struct otto_dsa_priv *priv, int port, bool enable);

void otto_vlan_930x_set_egr_filter(struct otto_dsa_priv *priv, int port, enum egr_filter state);
void otto_vlan_930x_tables_read(u32 vlan, struct otto_vlan_info *info);
void otto_vlan_930x_set_tagged(u32 vlan, struct otto_vlan_info *info);
int otto_vlan_930x_profile_get(struct otto_dsa_priv *priv, int idx,
			       struct otto_vlan_profile *profile);
void otto_vlan_930x_profile_dump(struct otto_dsa_priv *priv, int idx);
void otto_vlan_930x_set_untagged(u32 vlan, u64 portmask);
void otto_vlan_930x_port_forward_on_inner(struct otto_dsa_priv *priv, int port, bool is_set);
void otto_vlan_930x_profile_setup(struct otto_dsa_priv *priv, int profile);
void otto_vlan_930x_port_keep_tag_set(struct otto_dsa_priv *priv, int port, bool keep_outer,
				      bool keep_inner);
void otto_vlan_930x_qinq_setup(struct otto_dsa_priv *priv);
void otto_vlan_930x_port_qinq_set(struct otto_dsa_priv *priv, int port, bool enable);
void otto_vlan_930x_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid,
				  bool all_frames);

void otto_vlan_931x_set_egr_filter(struct otto_dsa_priv *priv, int port, enum egr_filter state);
int otto_vlan_931x_profile_get(struct otto_dsa_priv *priv, int idx,
			       struct otto_vlan_profile *profile);
void otto_vlan_931x_profile_dump(struct otto_dsa_priv *priv, int idx);
void otto_vlan_931x_tables_read(u32 vlan, struct otto_vlan_info *info);
void otto_vlan_931x_set_tagged(u32 vlan, struct otto_vlan_info *info);
void otto_vlan_931x_set_untagged(u32 vlan, u64 portmask);
void otto_vlan_931x_port_forward_on_inner(struct otto_dsa_priv *priv, int port, bool is_set);
void otto_vlan_931x_profile_setup(struct otto_dsa_priv *priv, int profile);
void otto_vlan_931x_port_keep_tag_set(struct otto_dsa_priv *priv, int port, bool keep_outer,
				      bool keep_inner);
void otto_vlan_931x_port_pvid_set(struct otto_dsa_priv *priv, int port, u16 pvid,
				  bool all_frames);

#define RTL838X_VLAN_PORT_TAG_STS_CTRL_BASE	0xA530
/* Keep, unless the switch decides otherwise: a routed frame gets the VID of its next hop */
#define   RTL838X_VLAN_PORT_TAG_KEEP	(BIT(10) | BIT(8) | BIT(6) | BIT(4))
#define RTL839X_VLAN_PORT_TAG_STS_CTRL_BASE	0x6828
#define   RTL839X_VLAN_PORT_TAG_KEEP	GENMASK(3, 0)
#define RTL930X_VLAN_PORT_TAG_STS_CTRL_BASE	0xCE24
#define   RTL930X_VLAN_PORT_TAG_KEEP	GENMASK(3, 0)
#define RTL931X_VLAN_PORT_TAG_CTRL_BASE		0x4860
#define   RTL931X_VLAN_PORT_TAG_KEEP	GENMASK(9, 6)

/*
 * Each offloaded bridge has a reserved VID of its own from a pool at the top of
 * the range: it forwards there without VLAN filtering, and the entries of its
 * database without a VID go there
 */
#define OTTO_VLAN_BRIDGE_VIDS		16
#define OTTO_VLAN_RSV_START		(MAX_VLANS - OTTO_VLAN_BRIDGE_VIDS)

u16 otto_vlan_db_vid(struct otto_dsa_priv *priv, const struct dsa_db *db, u16 vid);
int otto_vlan_l3_vid(struct otto_dsa_priv *priv, const struct net_device *dev);
int otto_vlan_bridge_vid_get(struct otto_dsa_priv *priv, unsigned int num,
			     struct netlink_ext_ack *extack);
void otto_vlan_bridge_vid_put(struct otto_dsa_priv *priv, unsigned int num);
void otto_vlan_setup(struct otto_dsa_priv *priv);
void otto_vlan_port_commit_tags(struct otto_dsa_priv *priv, int port);
void otto_vlan_port_commit_pvid(struct otto_dsa_priv *priv, int port);
bool otto_vlan_has_other_bridge(struct dsa_switch *ds, u64 members,
				const struct net_device *bridge);
int otto_vlan_port_filtering(struct dsa_switch *ds, int port, bool vlan_filtering,
			     struct netlink_ext_ack *extack);
int otto_vlan_bridge_proto(struct otto_dsa_priv *priv, const struct net_device *bridge,
			   struct netlink_ext_ack *extack);
int otto_vlan_port_add(struct dsa_switch *ds, int port, const struct switchdev_obj_port_vlan *vlan,
		       struct netlink_ext_ack *extack);
int otto_vlan_port_del(struct dsa_switch *ds, int port, const struct switchdev_obj_port_vlan *vlan);
int otto_vlan_port_fast_age(struct dsa_switch *ds, int port, u16 vid);
int otto_vlan_msti_set(struct dsa_switch *ds, struct dsa_bridge bridge,
		       const struct switchdev_vlan_msti *msti);

#endif /* _OTTO_VLAN_H */
