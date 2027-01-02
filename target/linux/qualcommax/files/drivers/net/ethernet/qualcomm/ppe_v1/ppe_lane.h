/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_LANE_H__
#define __PPE_LANE_H__

#include <linux/types.h>

struct net_device;
struct ppe;
struct ppe_l2_end;
struct sk_buff;
struct xdp_frame;

/**
 * struct ppe_lane - an interface of another device with a port number
 * @node: among those of all switches, by @dev
 * @ppe: the packet engine
 * @dev: the interface
 * @number: its port number
 * @forwarding: it is a bridge's port, whose spanning tree lets frames through
 * @bridged: the switch bridges between it and its own ports
 * @again: it is no interface. Frames for it enter the switch once more, for the
 *	second address of theirs that is to be translated.
 * @group: it is no interface. Packets to a group that the host has routed enter the
 *	switch from it.
 * @out: interface that those leave by, or NULL while it is free
 * @to: port below it, or 0 if it is a bridge
 * @floods: the switch sends to all ports of the bridge what nobody has asked for
 * @vsi: domain that frames from it arrive in, or PPE_VSI_ALONE
 * @own: the same for as long as it is not @bridged
 * @vid: VLAN that they are in, or 0 if the bridge does not filter
 * @router: address of the router there
 *
 * It changes under the RTNL, and what is about the bridge under the lock of layer 2.
 */
struct ppe_lane {
	struct hlist_node node;
	struct ppe *ppe;
	struct net_device __rcu *dev;
	u8 number;
	bool forwarding;
	bool bridged;
	bool again;
	bool group;
	struct net_device __rcu *out;
	u8 to;
	bool floods;
	u8 vsi;
	u8 own;
	u16 vid;
	u64 router;
};

/* Networks that packets to groups are routed to at once: LAN, guests and two more */
#define PPE_LANE_GROUPS		4

/* Answers that are kept for a second */
#define PPE_LANE_ANSWERS	256

/*
 * How frames from an interface leave the switch, for those that send them: this number,
 * or that of a slow port added to it. 0 is for what the switch does not take.
 */
#define PPE_WAY_ANY		1

#define for_each_ppe_lane(_ppe, _lane)					\
	for (_lane = &(_ppe)->lanes[(_ppe)->res[PPE_RES_VPORT].base];	\
	     _lane < &(_ppe)->lanes[(_ppe)->res[PPE_RES_VPORT].base +	\
				    (_ppe)->res[PPE_RES_VPORT].count]; _lane++)

int ppe_lane_init(struct ppe *ppe);
void ppe_lane_exit(struct ppe *ppe);
u8 ppe_lane_find(const struct ppe *ppe, const struct net_device *dev);
int ppe_way(const struct ppe *ppe, unsigned int number);
int ppe_lane_again(const struct ppe *ppe, struct ppe_l2_end *end);
u8 ppe_lane_out(struct ppe *ppe, struct net_device *dev);
void ppe_lane_out_put(struct ppe *ppe, const struct net_device *dev);
void ppe_lane_sync(struct ppe *ppe);
bool ppe_lane_takes(const struct ppe *ppe, u8 number, const __le32 *ph,
		    unsigned int len, bool bridged);
void ppe_lane_xmit(struct ppe *ppe, u8 number, struct xdp_frame **frames, int n);
void ppe_lane_send(struct ppe *ppe, u8 number, struct sk_buff *skb, bool tagged,
		   u16 tci);

#endif
