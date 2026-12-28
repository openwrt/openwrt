/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Gennaro Cimmino <gcimmino@rayonra.net>
 * Assisted-by: Claude:claude-opus-5, Claude:claude-opus-5-5
 */

#ifndef _OTTO_L3_H
#define _OTTO_L3_H

#include <linux/bitmap.h>
#include <linux/hashtable.h>
#include <net/inet_dscp.h>

#include "otto_dsa.h"
#include "otto_l3pie.h"

struct neigh_table;
struct seq_file;
struct socket;

#define MAX_SMACS 64
#define FIB_GUARD_V4	BIT(0)
#define FIB_GUARD_V6	BIT(1)
#define FIB_GUARD_BOTH	(FIB_GUARD_V4 | FIB_GUARD_V6)

#define MAX_DMACS 2048
#define MAX_ROUTER_MACS 64
#define MAX_HOST_ROUTES		1536
#define MAX_ROUTES		512

/* Route entry types */
#define ROUTE_TYPE_IP4UC	0
#define ROUTE_TYPE_IP4MC	1
#define ROUTE_TYPE_IP6UC	2
#define ROUTE_TYPE_IP6MC	3

static inline u8 otto_l3_guard_bit(u8 type)
{
	return type == ROUTE_TYPE_IP6UC ? FIB_GUARD_V6 : FIB_GUARD_V4;
}

/* Route actions */
#define ROUTE_ACT_FORWARD	0
#define ROUTE_ACT_TRAP2CPU	1
#define ROUTE_ACT_COPY2CPU	2
#define ROUTE_ACT_DROP		3

/* Row zero is unusable on RTL930x. On RTL83xx its two PIE rules
 * precede every prefix, even when the table is full.
 */
#define FIRST_PREFIX_ROW	1

#define HASH_PICK(val, lsb, len) ((val & (((1 << len) - 1) << lsb)) >> lsb)

/* An entry in the RTL93XX SoC's ROUTER_MAC tables setting up a termination point
 * for the L3 routing system. Packets arriving and matching an entry in this table
 * will be considered for routing.
 * Mask fields state whether the corresponding data fields matter for matching
 */
struct otto_l3_router_mac {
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

struct otto_l3_intf {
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

struct otto_l3_route_attr {
	bool valid;
	bool hit;
	bool ttl_dec;
	bool ttl_check;
	bool dst_null;
	bool qos_as;
	u8 qos_prio;
	u8 type;
	u8 action;
};

struct otto_l3_nexthop {
	u16 id;		/* ID: L3_NEXT_HOP table-index or route-index */
	u32 dev_id;
	u16 port;
	u16 rvid;	/* Relay VID/FID for the L2 table entry */
	u64 mac;	/* The MAC address of the entry in the L2_NEXT_HOP table */
	u16 mac_id;
	u16 l2_id;	/* L2 index of this next hop forwarding entry */
	u64 l2_seed;	/* Seed the entry at l2_id was claimed on */
	u64 gw;		/* The gateway MAC address packets are forwarded to */
	int if_id;	/* Interface (into L3_EGR_INTF_IDX) */
	int dmac_id;	/* Gateway MAC entry the L2 entry names, or route id */
	u64 l2_hold;	/* Hold on the entry at l2_id, 0 for none */
};

struct otto_l3_route {
	struct fib6_info *f6i;		/* FIB entry to report the offload on */
	struct in6_addr gw_ip;		/* Gateway of the route, IPv4 v4-mapped */
	int gw_ifindex;			/* Device the gateway is reached on */
	int gw_port;			/* Port that device is, or is a VLAN of, else < 0 */
	u32 dst_ip;			/* IP of the destination net */
	struct in6_addr dst_ip6;
	int prefix_len;			/* Network prefix len of the destination net */
	bool is_host_route;
	bool replaced;			/* torn down for a route to the same destination */
	int id;				/* ID number of this route */
	int row;			/* Row it occupies in the prefix route table */
	bool row_reserved;		/* Placed prefix row without a confirmed write */
	unsigned int members;		/* FIB entries a trap row stands for */
	struct list_head srcs;		/* source-specific routes a trap row stands for */
	bool srcs_incomplete;		/* a source could not be tracked */
	struct list_head list;		/* all routes, for every lookup */
	struct hlist_node gw_node;	/* in gw_routes */
	u32 tb_id;			/* routing table the route came from */
	int switch_mac_id;		/* Switch MAC entry it routes with, RTL839x */
	u64 switch_mac;			/* MAC of its device, which that entry holds */
	bool l2_taken;			/* its gateway's L2 entry names another row */
	u64 ingress_blocked;		/* ports its PIE rule leaves to the CPU, RTL83xx */
	struct otto_l3_nexthop nh;
	struct pie_rule pr;
	struct fib_info *fi;
	bool hw_forward;
	bool vid_lost;			/* its device has no VID to route in any more */
	bool waits_for_dev;	/* trapped until its device has a switch port and a VID */
	bool l2_wait;		/* trapped until the switch learns its gateway */
	dscp_t dscp;
	u8 fib_type;
	struct otto_l3_route_attr attr;
};

/* What a DMAC entry holds: a gateway's MAC and, on RTL839x, the switch MAC
 * entry the frames routed to it leave with
 */
struct otto_l3_dmac {
	u64 mac;
	u16 smac_id;	/* not taken for RTL930x */
};

struct otto_l3_config {
	/* Which of the two routing models the family uses. RTL930x writes the
	 * destination and its mask into the route entry, so the L3 tables match
	 * on their own. RTL838x and RTL839x store only the gateway there and
	 * need a PIE rule to match the destination and point at the next hop.
	 */
	bool use_l3_tables;
	/* Can keep packets on the CPU while rebuilding the FIB. */
	bool fib_replay;
	int (*fib_lookup)(struct otto_dsa_priv *priv, u8 families);
	int (*fib_guard)(struct otto_l3_ctrl *ctrl, bool ipv6, bool enable);
	/* RTL83xx: a route holds the source MAC entry of the device it goes
	 * out of, which its DMAC entry names on RTL839x, and the source MAC
	 * entries are also the MACs whose frames are routed. A route whose
	 * device has a MAC no entry holds stays in software. RTL930x reaches
	 * its source MAC through the egress interface of a next hop instead.
	 */
	bool smac_per_route;
	/* Source MAC entries, at most MAX_SWITCH_MACS. Entry 0 is the switch's
	 * own MAC; RTL838x has only that one.
	 */
	int n_switch_macs;
	int (*find_slot)(struct otto_l3_ctrl *ctrl, struct otto_l3_route *rt, bool must_exist);
	void (*get_egress_intf)(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_intf *intf);
	int (*set_egress_intf)(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_intf *intf);
	/* Source MAC entries by their index: on RTL839x those of
	 * ROUTING_SA_CTRL, on RTL930x the source MAC rows of the egress MAC
	 * table
	 */
	int (*get_smac)(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac);
	int (*set_smac)(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac);
	int (*get_dmac)(struct otto_l3_ctrl *ctrl, u32 idx, struct otto_l3_dmac *dmac);
	int (*set_dmac)(struct otto_l3_ctrl *ctrl, u32 idx, const struct otto_l3_dmac *dmac);
	/* DMAC entries the next hop field of an L2 entry can name, at most MAX_DMACS */
	int n_dmacs;
	int (*host_route_write)(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_route *rt);
	void (*get_router_mac)(struct otto_l3_ctrl *ctrl, u32 idx, struct otto_l3_router_mac *m);
	void (*set_router_mac)(struct otto_l3_ctrl *ctrl, u32 idx, struct otto_l3_router_mac *m);
	void (*get_nexthop)(struct otto_l3_ctrl *ctrl, int idx, u16 *dmac_id, u16 *interface);
	int (*set_nexthop)(struct otto_l3_ctrl *ctrl, int idx, u16 dmac_id, u16 interface);
	int (*route_lookup_hw)(struct otto_l3_ctrl *ctrl, struct otto_l3_route *rt);
	int (*route_rows_move)(struct otto_l3_ctrl *ctrl, int dst, int src, int count);
	/* First prefix table row of the IPv6 entry in a slot, the slots counted
	 * from the first IPv6 entry downwards, and the slot of an entry's first
	 * row. Every family that moves prefix rows has them.
	 */
	int (*v6_slot_to_row)(struct otto_l3_ctrl *ctrl, int slot);
	int (*v6_row_to_slot)(struct otto_l3_ctrl *ctrl, int row);
	/* 1 when a prefix row holds the route, 0 when it holds nothing or
	 * another one, negative when it could not be read. Every family that
	 * moves prefix rows has it.
	 */
	int (*route_matches)(struct otto_l3_ctrl *ctrl, int row, struct otto_l3_route *rt);
	int (*route_write)(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_route *rt);
	/* Rows of the prefix route table, in every family that moves them */
	int prefix_rows;
	/* ROUTING_EXCPT_CTRL of a family that routes through the PIE */
	u32 excpt_ctrl;
	int (*setup)(struct otto_l3_ctrl *ctrl);
	void (*dbgfs_init)(struct otto_l3_ctrl *ctrl);
	/* Print the router MAC table as the hardware holds it */
	int (*router_mac_dump)(struct otto_l3_ctrl *ctrl, struct seq_file *s);
	/* What otto_l3_mode_set() needs to turn ordinary hardware routing off
	 * and on. A family without them always routes in hardware.
	 *
	 * offload_suspend() sends every packet that would be routed to the CPU,
	 * by whatever means the family has, while the routes are rebuilt, and
	 * offload_resume() undoes that. They set and clear offload_suspended.
	 * Suspending again after an error is allowed.
	 */
	int (*offload_suspend)(struct otto_l3_ctrl *ctrl);
	int (*offload_resume)(struct otto_l3_ctrl *ctrl);
	/* Empty the route tables */
	int (*routes_clear)(struct otto_l3_ctrl *ctrl);
	/* Write the next hop CPU_NH_ID, which sends packets to the CPU. A family
	 * whose route_write needs no such next hop leaves it out.
	 */
	int (*cpu_nh_setup)(struct otto_l3_ctrl *ctrl);
};

struct otto_l3_ctrl {
	const struct otto_l3_config *cfg;
	struct device *dev;
	struct otto_dsa_priv *priv;
	struct notifier_block fib_nb;
	struct task_struct *fib_dump_task;	/* in register_fib_notifier() */
	struct notifier_block ne_nb;
	struct notifier_block nd_nb;
	struct notifier_block inet6addr_nb;	/* addresses come and go: disable_ipv6 */
	struct notifier_block sw_nb;	/* VLANs of bridges themselves, for the tag gate */
	struct delayed_work resync_work;
	unsigned int resync_delay;
	bool resync_wanted;
	spinlock_t lookup_lock;	/* pending counts and lookup bits shared with the notifier */
	unsigned int fib_pending[2];	/* queued IPv4 and IPv6 events */
	u8 lookup_blocked;	/* unconfirmed permanent guards under lookup_lock */
	u8 lookup_lost;		/* no queued work to release these families */
	u8 lookup_active;	/* last verified temporary guards */
	bool lookup_dirty;
	bool replaying;
	bool prefix_changed;	/* a delete raced the last dump */
	u8 replay_failed;	/* families with incomplete hardware state */
	u8 prefix_full;		/* families waiting for space, shared table */
	struct delayed_work guard_work;
	u8 guard_want;		/* families to trap, under resource_lock */
	u8 guard_dirty;		/* hardware state not yet confirmed */
	struct work_struct fast_age_work;
	struct work_struct port_work;	/* places the routes of ports again */
	struct work_struct bridge_work;	/* follows the VIDs of bridges */
	struct delayed_work l2_wait_work;	/* looks for gateways not learnt yet */
	unsigned long l2_wait_delay;
	unsigned long l2_wait_due;	/* when it looks next */
	atomic64_t ports_changed;
	struct delayed_work isolation_work;	/* writes PIE routes again */
	struct otto_l3_gate_rule gate_want[OTTO_L3_GATE_RULES];	/* for the tag gate */
	struct otto_l3_gate_rule gate_have[OTTO_L3_GATE_RULES];	/* what it lets through now */
	int gate_rules;		/* how many, or -1 when unknown */
	u64 gate_tag_ports;	/* ports it traps the other tagged frames of */
	u64 gate_any_ports;	/* ports it traps the other frames of */
	struct list_head routes_list;
	DECLARE_HASHTABLE(gw_routes, 8);	/* routes by type, gateway and its device */
	struct list_head rmac_devs;	/* devices router MACs follow */
	DECLARE_BITMAP(route_use_bm, MAX_ROUTES);
	DECLARE_BITMAP(host_route_use_bm, MAX_HOST_ROUTES);
	struct otto_l3_intf interfaces[MAX_SMACS];
	unsigned int intf_refs[MAX_SMACS];	/* routes holding each */
	struct otto_l3_dmac *dmacs;		/* what each DMAC entry holds */
	unsigned int *dmac_refs;		/* routes holding each */
	u64 switch_macs[MAX_SWITCH_MACS];	/* MAC of each switch MAC entry */
	unsigned int switch_mac_refs[MAX_SWITCH_MACS];	/* routes holding each */
	DECLARE_BITMAP(router_mac_bm, MAX_ROUTER_MACS);	/* entries written here */
	bool prefix_rows_stale;	/* a move failed, the rows are not where we say */
	bool v4_fwd_off;	/* IPv4 forwarding stays in software */
	bool v6_fwd_off;	/* IPv6 forwarding stays in software */
	bool v4_rules_off;	/* because of the policy rules */
	bool v6_rules_off;
	bool fwd_reported;	/* otto_l3_fwd_apply() logs changes from here on */
	struct work_struct fwd_report_work;	/* logs the state once at probe */
	bool v4_sysctl_off;	/* because of the forwarding sysctls */
	bool v6_sysctl_off;
	struct socket *netconf_sock;	/* tells of netconf changes */
	struct work_struct fwd_work;	/* reads the forwarding sysctls again */
	bool route_offload;	/* requested: ordinary routes forward in hardware */
	bool fasttrack;	/* only flowtable rules may forward in hardware */
	bool devlink_registered;
	bool cpu_nh_reserved;	/* routes may name CPU_NH_ID */
	bool offload_suspended;	/* routed packets trap until a mode change completes */
	bool offload_unknown;	/* trapping them failed: some may still forward in hardware */
	u32 suspended_router_macs[MAX_ROUTER_MACS][7];	/* entries to resume with */
	/* Shared FIB/flow resources. Lock order: RTNL -> resources -> registers. */
	struct mutex resource_lock;
	struct mutex *lock; /* protect register access */
};

/* Common routing helpers. */
void otto_l3_resync_request(struct otto_l3_ctrl *ctrl, unsigned long delay);
void otto_l3_mark_stale(struct otto_l3_ctrl *ctrl);
void otto_l3_fib4_flags_set(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
			    bool offload, bool trap, bool failed);
void otto_l3_fib4_trap_report(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
void otto_l3_fib6_flags_report(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
bool otto_l3_row_frozen(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
int otto_l3_route_rewrite(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
int otto_l3_route_trap(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
int otto_l3_route_trap_sw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
bool otto_l3_dmac_equal(const struct otto_l3_dmac *a, const struct otto_l3_dmac *b);
bool otto_l3_route_has_gw(const struct otto_l3_route *r);
int otto_l3_port_gw_resolve(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
			    struct net_device *dev, struct neigh_table *tbl,
			    const struct in6_addr *gw);
int otto_l3_mask6_len(const struct in6_addr *mask);
struct dentry *otto_l3_dbgfs_root(struct otto_l3_ctrl *ctrl);

int otto_l3_probe(struct device *dev, struct otto_dsa_priv *priv);
void otto_l3_remove(struct otto_dsa_priv *priv);
void otto_l3_fast_aged(struct otto_dsa_priv *priv);
void otto_l3_port_changed(struct otto_dsa_priv *priv, int port);
void otto_l3_isolation_changed(struct otto_dsa_priv *priv);
void otto_l3_bridge_changed(struct otto_dsa_priv *priv);
int otto_l3_devlink_register(struct otto_dsa_priv *priv);
int otto_l3_devlink_param_get(struct dsa_switch *ds, u32 id, struct devlink_param_gset_ctx *ctx);
int otto_l3_devlink_param_set(struct dsa_switch *ds, u32 id, struct devlink_param_gset_ctx *ctx);
/* Get requires RTNL. Put needs no RTNL; remove the PIE rule before calling it. */
int otto_l3_flow_nexthop_get(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh,
			     u64 smac, u64 dmac, u16 vlan, int port);
void otto_l3_flow_nexthop_put(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh);

#endif /* _OTTO_L3_H */
