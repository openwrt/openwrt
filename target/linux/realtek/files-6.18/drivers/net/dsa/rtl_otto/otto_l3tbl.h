/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Gennaro Cimmino <gcimmino@rayonra.net>
 * Assisted-by: Claude:claude-opus-5, Claude:claude-opus-5-5
 */

#ifndef _OTTO_L3TBL_H
#define _OTTO_L3TBL_H

#include <linux/types.h>

struct net_device;
struct otto_dsa_priv;
struct otto_l3_dmac;
struct seq_file;
struct otto_l3_ctrl;
struct otto_l3_nexthop;
struct otto_l3_route;

#define MAX_SMACS 64
#define MAX_ROUTER_MACS 64
#define MAX_HOST_ROUTES		1536

/* An entry in the RTL93XX SoC's ROUTER_MAC tables setting up a termination point
 * for the L3 routing system. Packets arriving and matching an entry in this table
 * will be considered for routing.
 * Mask fields state whether the corresponding data fields matter for matching
 */
struct otto_l3tbl_router_mac {
	bool valid;	/* Valid or not */
	bool p_type;	/* Individual (0) or trunk (1) port */
	bool p_mask;	/* Whether the port type is used */
	u8 p_id;
	u8 p_id_mask;	/* Mask for the port */
	u8 action;	/* Routing action performed: 0: FORWARD, 1: DROP, 2: TRAP2CPU */
			/*   3: COPY2CPU, 4: TRAP2MASTERCPU, 5: COPY2MASTERCPU, 6: HARDDROP */
	u16 vid;
	u16 vid_mask;
	u64 mac;	/* MAC address used as source MAC in the routed packet */
	u64 mac_mask;
};

struct otto_l3tbl_intf {
	u16 vid;
	u8 smac_idx;
	u8 ip4_mtu_id;
	u8 ip6_mtu_id;
	u16 ip4_mtu;
	u16 ip6_mtu;
	u8 ttl_scope;
	u8 hl_scope;
	u8 ip4_icmp_redirect;
	u8 ip6_icmp_redirect;
	u8 ip4_pbr_icmp_redirect;
	u8 ip6_pbr_icmp_redirect;
};

/* Callbacks for the RTL930x configuration in otto_l3.c. */
int otto_l3tbl_930x_find_host_slot(struct otto_l3_ctrl *ctrl,
				   struct otto_l3_route *rt, bool must_exist);
void otto_l3tbl_930x_get_egress_intf(struct otto_l3_ctrl *ctrl, int idx,
				     struct otto_l3tbl_intf *intf);
int otto_l3tbl_930x_get_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac);
int otto_l3tbl_930x_set_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac);
int otto_l3tbl_930x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     struct otto_l3_dmac *dmac);
int otto_l3tbl_930x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     const struct otto_l3_dmac *dmac);
int otto_l3tbl_930x_set_egress_intf(struct otto_l3_ctrl *ctrl, int idx,
				    struct otto_l3tbl_intf *intf);
int otto_l3tbl_930x_host_route_write(struct otto_l3_ctrl *ctrl, int idx,
				     struct otto_l3_route *rt);
void otto_l3tbl_930x_get_router_mac(struct otto_l3_ctrl *ctrl,
				    u32 idx, struct otto_l3tbl_router_mac *m);
void otto_l3tbl_930x_set_router_mac(struct otto_l3_ctrl *ctrl,
				    u32 idx, struct otto_l3tbl_router_mac *m);
void otto_l3tbl_930x_get_nexthop(struct otto_l3_ctrl *ctrl,
				 int idx, u16 *dmac_id, u16 *interface);
int otto_l3tbl_930x_set_nexthop(struct otto_l3_ctrl *ctrl,
				int idx, u16 dmac_id, u16 interface);
int otto_l3tbl_930x_route_lookup_hw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *rt);
int otto_l3tbl_930x_route_rows_move(struct otto_l3_ctrl *ctrl, int dst, int src, int count);
int otto_l3tbl_930x_v6_slot_to_row(struct otto_l3_ctrl *ctrl, int slot);
int otto_l3tbl_930x_v6_row_to_slot(struct otto_l3_ctrl *ctrl, int row);
int otto_l3tbl_930x_route_matches(struct otto_l3_ctrl *ctrl, int row,
				  struct otto_l3_route *rt);
int otto_l3tbl_930x_route_write(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_route *rt);
int otto_l3tbl_930x_setup(struct otto_l3_ctrl *ctrl);
void otto_l3tbl_930x_dbgfs_init(struct otto_l3_ctrl *ctrl);
int otto_l3tbl_930x_router_mac_dump(struct otto_l3_ctrl *ctrl, struct seq_file *s);
int otto_l3tbl_930x_offload_suspend(struct otto_l3_ctrl *ctrl);
int otto_l3tbl_930x_offload_resume(struct otto_l3_ctrl *ctrl);
int otto_l3tbl_930x_routes_clear(struct otto_l3_ctrl *ctrl);
int otto_l3tbl_930x_cpu_nh_setup(struct otto_l3_ctrl *ctrl);
int otto_l3tbl_930x_flow_mtu_setup(struct otto_l3_ctrl *ctrl, bool enabled);

int otto_l3tbl_router_mac_get(struct otto_l3_ctrl *ctrl, struct net_device *ndev);
bool otto_l3tbl_host_shadowed(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
void otto_l3tbl_route_intf_put(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
int otto_l3tbl_mode_set(struct otto_l3_ctrl *ctrl, bool enabled, bool route_offload);

void otto_l3tbl_router_mac_event(struct otto_l3_ctrl *ctrl, unsigned long event);
void otto_l3tbl_router_mac_cleanup(struct otto_l3_ctrl *ctrl);
int otto_l3tbl_host_install(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
int otto_l3tbl_host_rewrite(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
void otto_l3tbl_host_remove(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
int otto_l3tbl_route_intf_get(struct otto_l3_ctrl *ctrl, struct otto_l3_route *route,
			      struct net_device *ndev, int vlan);
bool otto_l3tbl_synth_room(struct otto_l3_ctrl *ctrl);
int otto_l3tbl_synth_clear(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
bool otto_l3tbl_930x_synth_used(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
void otto_l3tbl_egress_sync(struct otto_l3_ctrl *ctrl, struct net_device *dev, u64 mac);
void otto_l3tbl_catchalls_init(struct otto_l3_ctrl *ctrl);

/* Get requires RTNL. Put needs no RTNL; remove the PIE rule before calling it. */
int otto_l3tbl_flow_nexthop_get(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh,
				u64 smac, u64 dmac, u16 vlan, int port);
void otto_l3tbl_flow_nexthop_put(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh);
int otto_l3tbl_flow_dump(struct otto_dsa_priv *priv, struct seq_file *s);

#endif /* _OTTO_L3TBL_H */
