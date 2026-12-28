/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Gennaro Cimmino <gcimmino@rayonra.net>
 * Assisted-by: Claude:claude-opus-5, Claude:claude-opus-5-5
 */

#ifndef _OTTO_L3PIE_H
#define _OTTO_L3PIE_H

#include <linux/compiler_attributes.h>
#include <linux/types.h>

#include "otto_pie.h"

struct net_device;
struct otto_dsa_priv;
struct otto_l3_ctrl;
struct otto_l3_dmac;
struct otto_l3_route;

#define MAX_SWITCH_MACS 16
#define OTTO_L3_GATE_RULES	256	/* the most PIE entries a family keeps for the tag gate */

/* A VID the tag gate lets through from some ports, only tagged or all frames */
struct otto_l3pie_gate_rule {
	u64 ports;
	u16 vid;
	bool tagged;
};

/* Each prefix row is a pair of the PIE rules L3 keeps for itself */
#define PIE_ROUTE_ROWS		(PIE_L3_RULES / 2)

/* Callbacks for the RTL838x and RTL839x configurations in otto_l3.c. */
int otto_l3pie_fib_guard(struct otto_l3_ctrl *ctrl, bool ipv6, bool enable);
int otto_l3pie_838x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     struct otto_l3_dmac *dmac);
int otto_l3pie_838x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     const struct otto_l3_dmac *dmac);
int otto_l3pie_route_rows_move(struct otto_l3_ctrl *ctrl, int dst, int src, int count);
int otto_l3pie_v6_slot_to_row(struct otto_l3_ctrl *ctrl, int slot);
int otto_l3pie_v6_row_to_slot(struct otto_l3_ctrl *ctrl, int row);
int otto_l3pie_route_matches(struct otto_l3_ctrl *ctrl, int row,
			     struct otto_l3_route *rt);
int otto_l3pie_route_write(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_route *rt);
int otto_l3pie_setup(struct otto_l3_ctrl *ctrl);
void otto_l3pie_dbgfs_init(struct otto_l3_ctrl *ctrl);
int otto_l3pie_839x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     struct otto_l3_dmac *dmac);
int otto_l3pie_839x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     const struct otto_l3_dmac *dmac);
int otto_l3pie_839x_get_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac);
int otto_l3pie_839x_set_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac);

void otto_l3pie_route_mac_get(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
			      const struct net_device *dev);
int otto_l3pie_switch_mac_get(struct otto_l3_ctrl *ctrl, u64 mac);
void otto_l3pie_switch_mac_put(struct otto_l3_ctrl *ctrl, int idx);
void otto_l3pie_switch_mac_sync(struct otto_l3_ctrl *ctrl, struct net_device *dev, u64 mac);
bool otto_l3pie_l2_entry_conflicts(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
				   const struct otto_l3_dmac *key);
void otto_l3pie_isolation_init(struct otto_l3_ctrl *ctrl);
int otto_l3pie_guards_init(struct otto_l3_ctrl *ctrl);
int otto_l3pie_register_notifier(struct otto_l3_ctrl *ctrl);
void otto_l3pie_unregister_notifier(struct otto_l3_ctrl *ctrl);
void otto_l3pie_counter_get(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);
void otto_l3pie_counter_put(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r);

void otto_l3pie_fib_failed(struct otto_l3_ctrl *ctrl, u8 type);
void otto_l3pie_lookup_hold(struct otto_l3_ctrl *ctrl, bool ipv6);
void otto_l3pie_lookup_lost(struct otto_l3_ctrl *ctrl, bool ipv6);
void otto_l3pie_lookup_finish(struct otto_l3_ctrl *ctrl, const bool *done_ipv6);
void otto_l3pie_lookup_reset(struct otto_l3_ctrl *ctrl);
int otto_l3pie_guard_set(struct otto_l3_ctrl *ctrl, u8 want);
int otto_l3pie_replay_begin(struct otto_l3_ctrl *ctrl);
int otto_l3pie_replay_end(struct otto_l3_ctrl *ctrl);
void otto_l3pie_guard_work_init(struct otto_l3_ctrl *ctrl);

#endif /* _OTTO_L3PIE_H */
