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
#include "otto_fdb.h"
#include "otto_l3pie.h"
#include "otto_l3synth.h"
#include "otto_l3tbl.h"

struct seq_file;
struct socket;

#define FIB_GUARD_V4	BIT(0)
#define FIB_GUARD_V6	BIT(1)
#define FIB_GUARD_BOTH	(FIB_GUARD_V4 | FIB_GUARD_V6)

#define MAX_DMACS 2048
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

/* Route kinds */
#define ROUTE_PREFIX		0
#define ROUTE_HOST		1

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
	struct otto_fdb_nexthop fdb;
	u64 gw;		/* Gateway MAC address */
	int if_id;	/* Interface index in L3_EGR_INTF_IDX */
	int dmac_id;	/* DMAC entry or route ID */
	u16 id;		/* L3_NEXT_HOP index or route index */
	u16 mac_id;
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
	bool synthesized;		/* a neighbour's, see otto_l3synth.c, not from the FIB */
	struct otto_l3_route *parent;	/* on-link prefix a synthesized host is under */
	struct list_head synth_list;	/* in synth_routes */
	unsigned long last_used;	/* when a synthesized host was last seen in use */
	int host_slot;			/* host table slot last written, RTL930x */
	u32 tb_id;			/* routing table the route came from */
	int switch_mac_id;		/* Switch MAC entry it routes with, RTL839x */
	u64 switch_mac;			/* MAC of its device, which that entry holds */
	bool l2_taken;			/* its gateway's L2 entry names another row */
	u64 ingress_blocked;		/* ports its PIE rule leaves to the CPU, RTL83xx */
	struct otto_l3_nexthop nh;
	int packet_cntr;		/* its PIE rules count in, RTL83xx, or -1 */
	struct fib_info *fi;
	bool hw_forward;
	bool vid_lost;			/* its device has no VID to route in any more */
	bool waits_for_dev;	/* trapped until its device has a switch port and a VID */
	bool l2_wait;		/* trapped for want of an L2 entry or a switch MAC */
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
	void (*get_egress_intf)(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3tbl_intf *intf);
	int (*set_egress_intf)(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3tbl_intf *intf);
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
	void (*get_router_mac)(struct otto_l3_ctrl *ctrl, u32 idx, struct otto_l3tbl_router_mac *m);
	void (*set_router_mac)(struct otto_l3_ctrl *ctrl, u32 idx, struct otto_l3tbl_router_mac *m);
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
	/* What otto_l3tbl_mode_set() needs to turn ordinary hardware routing and
	 * flowtable offload off and on. A family without them always routes in
	 * hardware and offloads no flows.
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
	/* Set the MTU entry that the next hops of flows use */
	int (*flow_mtu_setup)(struct otto_l3_ctrl *ctrl, bool enabled);
	/* Host routes for neighbours, see otto_l3synth.c. l3_host_synthesis cannot
	 * be turned on for a family without them. They use the entries for host
	 * routes where there are any, and prefix rows otherwise.
	 *
	 * synth_room() tells whether one more fits without any other route
	 * making way. synth_prepare() takes what a route out of a device needs,
	 * for otto_l3_route_release() to give back. synth_clear() takes a host
	 * out of the hardware, if it is there. After an error it may still
	 * forward, and is tried again. synth_used() tells whether the hardware
	 * forwarded to a host since it was last asked, or cannot tell.
	 */
	unsigned int synth_hosts;	/* the most at a time */
	bool (*synth_room)(struct otto_l3_ctrl *ctrl);
	int (*synth_prepare)(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
			     struct net_device *dev, int vid);
	int (*synth_clear)(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
	bool (*synth_used)(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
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
	struct delayed_work synth_work;	/* adds and withdraws synthesized hosts */
	bool synth_requested;		/* for soon, not just at the next interval */
	struct list_head synth_routes;	/* these hosts, also in routes_list */
	unsigned int synth_start[OTTO_L3SYNTH_FAMILIES];	/* neighbour a scan starts at */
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
	struct delayed_work l2_wait_work;	/* looks for these entries */
	atomic64_t ports_changed;
	struct delayed_work isolation_work;	/* writes PIE routes again */
	struct otto_pie_set gate;	/* VLANs that Linux routes, see otto_l3pie_gate_sync() */
	struct otto_pie_set gate_traps;	/* of the other frames */
	struct otto_pie_set gate_shut;	/* of all while a rule is missing */
	struct list_head routes_list;
	struct otto_l3_route *pie_routes[PIE_ROUTE_ROWS];	/* the one in each row, RTL83xx */
	DECLARE_HASHTABLE(gw_routes, 8);	/* routes by type, gateway and its device */
	struct list_head rmac_devs;	/* devices router MACs follow */
	DECLARE_BITMAP(route_use_bm, MAX_ROUTES);
	DECLARE_BITMAP(host_route_use_bm, MAX_HOST_ROUTES);
	struct otto_l3tbl_intf interfaces[MAX_SMACS];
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
	bool synthesize;	/* neighbours under on-link prefixes get host routes */
	bool flow_offload;	/* requested: forward the connections of flowtables in hardware */
	bool fasttrack;	/* flowtable offload and CPU next hops for unicast traps */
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
bool otto_l3_route_has_gateway(const struct otto_l3_route *r);
void otto_l3_route_refresh_gateway(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
int otto_l3_mask6_len(const struct in6_addr *mask);
struct dentry *otto_l3_dbgfs_root(struct otto_l3_ctrl *ctrl);

/* Common helpers used by the table backend. */
bool otto_l3_route_offloaded(struct otto_l3_ctrl *ctrl);
int otto_l3_route_place(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
int otto_l3_dmac_get(struct otto_l3_ctrl *ctrl, const struct otto_l3_dmac *dmac);
void otto_l3_dmac_put(struct otto_l3_ctrl *ctrl, int idx);
void otto_l3_route_update_hw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
			     u64 mac);
void otto_l3_route_teardown(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
struct otto_l3_route *otto_l3_route_alloc(struct otto_l3_ctrl *ctrl,
					  const struct in6_addr *gw, int kind);

/* Common helpers used by the host synthesis. */
int otto_l3_port_dev_lower_find(struct net_device *dev, struct otto_l3_ctrl *ctrl);
int otto_l3_port_dev_find(struct net_device *dev, struct otto_l3_ctrl *ctrl);
void otto_l3_route_hash_gw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
void otto_l3_route_release(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);

int otto_l3_probe(struct device *dev, struct otto_dsa_priv *priv);
void otto_l3_remove(struct otto_dsa_priv *priv);
void otto_l3_fast_aged(struct otto_dsa_priv *priv);
void otto_l3_port_changed(struct otto_dsa_priv *priv, int port);
void otto_l3_isolation_changed(struct otto_dsa_priv *priv);
void otto_l3_bridge_changed(struct otto_dsa_priv *priv);
int otto_l3_devlink_register(struct otto_dsa_priv *priv);
int otto_l3_devlink_param_get(struct dsa_switch *ds, u32 id, struct devlink_param_gset_ctx *ctx);
int otto_l3_devlink_param_set(struct dsa_switch *ds, u32 id, struct devlink_param_gset_ctx *ctx);

#endif /* _OTTO_L3_H */
