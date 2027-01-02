/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_L2_H__
#define __PPE_L2_H__

#include <linux/if_ether.h>
#include <linux/list.h>
#include <linux/notifier.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "ppe_fields.h"

struct net_device;
struct netlink_callback;
struct ppe;
struct ppe_port;
struct sk_buff;

#define PPE_LAGS		2

/*
 * Addresses that a port of the switch may learn, and that a bridge may add for hosts
 * behind another of its ports: one alone cannot fill the table.
 */
#define PPE_LEARN_MAX		(PPE_FDB_ENTRIES / 2)

/*
 * Domains with a fixed number: interfaces outside every bridge that have none
 * of their own, and frames of a VLAN that the port is not in.
 */
#define PPE_VSI_ALONE		0
#define PPE_VSI_NOWHERE		31
#define PPE_VSIS		32

/*
 * An interface outside every bridge gets a domain only while so many are left
 * for bridges: it works without one, a bridge does not.
 */
#define PPE_VSI_SPARE		8

/**
 * struct ppe_vlan - a VLAN of a bridge, or the bridge as a whole
 * @list: in the bridge's
 * @vid: its number. 0 is the bridge while it does not filter VLANs.
 * @ports: ports in it
 * @untagged: ports that send its frames without a tag
 * @pvid: ports whose untagged frames are its
 * @host: the bridge itself, or a port that is not the switch's, is in it
 * @seen_host: the same, as far as a walk over the bridge has come
 * @vsi: domain in the switch, -1 while it has none
 * @rule: rule that puts tagged frames into the domain, or -1
 * @rule_pvid: rule for untagged frames, or -1
 */
struct ppe_vlan {
	struct list_head list;
	u16 vid;
	u8 ports;
	u8 untagged;
	u8 pvid;
	bool host;
	bool seen_host;
	s8 vsi;
	s8 rule;
	s8 rule_pvid;
};

/**
 * struct ppe_addr - an address the bridge has told the switch
 * @list: in the bridge's
 * @mac: the address
 * @vid: its VLAN
 * @ports: ports it is behind
 * @seen_ports: the same, as far as a walk over the bridge has come
 * @host: it is behind the host
 * @seen_host: as @seen_ports
 * @lane: port number of the interface of another device that it is behind, or 0
 * @ifindex: the bridge's port that it is behind, if it is not a group
 * @group: a multicast group
 * @told: the bridge knows that the switch has it
 * @sent: the switch has got frames from it since the bridge was told last
 * @ours: the bridge leaves it to the switch to say when the address is gone
 * @user: somebody has set it, and it does not age
 * @learned: the bridge has it from a frame
 * @used: when frames from it were seen last
 * @hw: entry in the switch, not valid while there is none
 */
struct ppe_addr {
	struct list_head list;
	u8 mac[ETH_ALEN];
	u16 vid;
	u8 ports;
	u8 seen_ports;
	bool host;
	bool seen_host;
	u8 lane;
	int ifindex;
	bool group;
	bool told;
	bool sent;
	bool ours;
	bool user;
	bool learned;
	unsigned long used;
	struct ppe_fdb hw;
};

/**
 * struct ppe_crowd - a port with more hosts behind it than the switch takes
 * @list: in the bridge's
 * @ifindex: of its device
 */
struct ppe_crowd {
	struct list_head list;
	int ifindex;
};

#define PPE_QUERIER_V4		BIT(0)
#define PPE_QUERIER_V6		BIT(1)

/**
 * struct ppe_bridge - a bridge with ports of the switch
 * @list: in the switch's
 * @dev: its device
 * @vlans: its VLANs
 * @addrs: addresses that are not learned from the wire
 * @ports: ports in it
 * @routers: ports with a multicast router behind them
 * @host_router: the host, or something behind it, routes multicast
 * @filtering: it filters VLANs
 * @snooping: it knows which port wants which group
 * @queriers: PPE_QUERIER_*, it can rely on that for the family's groups, for
 *	somebody asks the ports
 * @ageing: seconds until it forgets a silent address, 0 to learn none
 * @crowds: ports with hosts that the switch had no room for
 */
struct ppe_bridge {
	struct list_head list;
	struct net_device *dev;
	struct list_head vlans;
	struct list_head addrs;
	u8 ports;
	u8 routers;
	bool host_router;
	bool filtering;
	bool snooping;
	u8 queriers;
	u32 ageing;
	struct list_head crowds;
};

/**
 * struct ppe_lag - ports that are one link
 * @dev: the bond, NULL for a free one
 * @ports: its ports
 * @vsi: its domain while it is in no bridge, or PPE_VSI_ALONE
 * @hash: header fields that choose the port
 * @backup: one port works, the others wait
 */
struct ppe_lag {
	struct net_device *dev;
	u8 ports;
	u8 vsi;
	u32 hash;
	bool backup;
};

/**
 * struct ppe_upper - a VLAN interface on a port or a bond
 * @list: in the switch's
 * @vid: the VLAN
 * @stag: the tag is an 802.1ad one
 * @ports: the port, or the bond's
 * @was: the same before a change that may have to be taken back
 * @vsi: its domain, or PPE_VSI_ALONE
 * @rule: rule that keeps its frames out of a bridge, or -1
 */
struct ppe_upper {
	struct list_head list;
	u16 vid;
	bool stag;
	u8 ports;
	u8 was;
	u8 vsi;
	s8 rule;
};

/*
 * How often a bridge hears who still sends. The shortest ageing time that it takes is
 * 10 s.
 */
#define PPE_SILENT_LOOK		(5 * HZ)

/* Rules of tc that change the tag of frames */
#define PPE_RETAGS		16

/**
 * struct ppe_retag - a change of the tag of frames that arrive
 * @port: the port's number
 * @from: which frames, but for the port
 * @to: what happens to their tags
 * @stag: the outer tag that they have then is an 802.1ad one
 * @vid: its number, or 0 if they have none
 */
struct ppe_retag {
	u8 port;
	struct ppe_xlt_rule from;
	struct ppe_xlt_action to;
	bool stag;
	u16 vid;
};

/**
 * struct ppe_l2 - what the switch is to do between its ports
 * @lock: covers everything here and in &struct ppe_port_l2
 * @bridges: bridges. The list changes under the RTNL too.
 * @uppers: VLAN interfaces on ports
 * @lags: bonds
 * @retags: changes of tags, the first that takes a frame counts
 * @retag_count: their number
 * @retag_used: rules that they have in the switch
 * @keep_tags: ports that leave the tags of VLAN interfaces on the frames
 * @spare: domains left to bridges
 * @stale: domains to hand back once their learned addresses are gone
 * @left: a domain that some ports have left, and what was learned there with
 *	them
 * @left_ports: those ports
 * @resync: the bridge has to be asked for groups and VLANs again
 * @work: asks it, tells it which addresses the switch has, and lets ports join
 *	or leave whose bridge has changed what it wants of them
 * @poll: finds out whether there is a querier
 * @silent: tells the bridge who behind the interfaces of other devices still sends,
 *	and asks for addresses again that there was no room for
 * @ppe: the packet engine
 * @netdev_nb: devices get and lose upper devices
 * @atomic_nb: addresses
 * @blocking_nb: the bridge's other events
 */
struct ppe_l2 {
	spinlock_t lock;
	struct list_head bridges;
	struct list_head uppers;
	struct ppe_lag lags[PPE_LAGS];
	struct ppe_retag retags[PPE_RETAGS];
	u8 retag_count;
	u8 retag_used;
	u8 keep_tags;
	unsigned int spare;
	u32 stale;
	u32 left;
	u8 left_ports;
	bool resync;
	struct work_struct work;
	struct delayed_work poll;
	struct delayed_work silent;
	struct ppe *ppe;
	struct notifier_block netdev_nb;
	struct notifier_block atomic_nb;
	struct notifier_block blocking_nb;
};

/**
 * struct ppe_port_l2 - what a port is to do in a bridge
 * @br: the bridge, NULL for a port on its own
 * @brport: the bridge's port: the device, or the bond it is in
 * @lag: the bond
 * @lag_tx: the bond sends through the port
 * @router: the bridge has heard a multicast router there
 * @vsi: its domain while it is in neither, or PPE_VSI_ALONE
 * @stp: BR_STATE_*
 * @flags: BR_*
 * @speed: of its link in Mbit/s, 0 without one
 */
struct ppe_port_l2 {
	struct ppe_bridge *br;
	struct net_device *brport;
	struct ppe_lag *lag;
	bool lag_tx;
	bool router;
	u8 vsi;
	u8 stp;
	unsigned long flags;
	int speed;
};

/**
 * struct ppe_l2_end - where a routed frame enters or leaves
 * @port: the port, or one of the bond. That of the host if it is an interface of
 *	another device.
 * @ports: the port, or all of the bond
 * @dst: what the switch calls it as a destination
 * @vsi: domain of the interface, or PPE_VSI_ALONE if it has none
 * @bridged: the interface is a bridge's
 * @vid: VLAN of the frame, or 0
 * @tag: the same if there is a tag with it on the wire, or 0
 */
struct ppe_l2_end {
	u8 port;
	u8 ports;
	u8 dst;
	u8 vsi;
	bool bridged;
	u16 vid;
	u16 tag;
};

/* ppe_l2.c */

int ppe_l2_init(struct ppe *ppe);
int ppe_l2_apply(struct ppe *ppe);
void ppe_l2_unlock(struct ppe *ppe);
void ppe_l2_make_room(struct ppe *ppe, unsigned int vsis);
void ppe_l2_addr_free(struct ppe_addr *a);
void ppe_l2_addr_apply(struct ppe *ppe, struct ppe_bridge *b,
		       struct ppe_addr *a);
void ppe_l2_addr_drop(struct ppe *ppe, const struct ppe_bridge *b, const u8 *mac,
		      u16 vid);
int ppe_l2_retag(struct ppe *ppe, const struct ppe_retag *retags, unsigned int n,
		 u8 keep_tags);
void ppe_l2_forget(struct ppe_port *port);
void ppe_l2_link(struct ppe_port *port, int speed);
void ppe_l2_port_del(struct ppe_port *port);
u8 ppe_l2_ports_of(struct ppe *ppe, const struct net_device *dev);
int ppe_l2_end(struct ppe *ppe, const struct net_device *dev, u16 vid,
	       struct ppe_l2_end *end);
struct ppe_bridge *ppe_bridge_find(struct ppe *ppe, const struct net_device *dev);
struct ppe_bridge *ppe_bridge_of(struct ppe *ppe, struct net_device *dev);
int ppe_l2_lane_end(struct ppe *ppe, struct net_device *dev, u16 vid,
		     struct ppe_l2_end *end);
void ppe_l2_lane_leave(struct ppe *ppe, u8 number);
void ppe_l2_lanes_sync(struct ppe *ppe);
void ppe_l2_addr_seen(struct ppe *ppe, const u8 *mac, u8 vsi);
unsigned int ppe_l2_fdb_used(struct ppe *ppe);
int ppe_l2_fdb_dump(struct sk_buff *skb, struct netlink_callback *cb,
		    struct net_device *dev, struct net_device *filter_dev,
		    int *idx);

/* ppe_switchdev.c */

void ppe_l2_resync(struct ppe *ppe);
int ppe_switchdev_init(struct ppe *ppe);
void ppe_switchdev_exit(struct ppe *ppe);

#endif
