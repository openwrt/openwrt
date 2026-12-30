/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_TEST_NET_H__
#define __PPE_TEST_NET_H__

#include <linux/if_bridge.h>
#include <linux/netdevice.h>
#include <linux/netfilter.h>
#include <net/xdp.h>

#include "ppe_test_hw.h"

struct socket;

/* For experiments, by IEEE 802 */
#define PPE_TEST_ETYPE		0x88b5

/* Devices a test has besides the switch's ports */
#define PPE_TEST_DEVS		8

/* Where copies of a frame came out, and a sum over their bytes for each place */
struct ppe_test_places {
	struct {
		u32 n;
		u32 sum;
	} wire[PPE_PORTS], up[PPE_PORTS], dev[PPE_TEST_DEVS];
};

/**
 * struct ppe_test_sent - what is sent into the network to see where it goes
 * @data: the frame
 * @len: its length
 * @port: where it comes in, 0 for the device that is not the switch's
 * @loose: the switch may send it to more ports than the kernel does
 * @like: the switch only sends it where the kernel sends the frame with this
 *	number, 0 for a frame of its own
 * @direct: both stations are known, at ports the switch forwards for
 * @host: how often the switch gave it to the host
 * @tag: the VLAN tag it has, 0 for none, and one in front of it from bit 32 on
 * @what: for messages
 */
struct ppe_test_sent {
	u8 data[96];
	u8 len;
	u8 port;
	bool loose;
	u16 like;
	bool direct;
	u8 host;
	u64 tag;
	char what[64];
};

#define PPE_TEST_SENT		1200

/* Follows PPE_TEST_ETYPE, before the number of the frame */
#define PPE_TEST_MAGIC		0x7070

/**
 * struct ppe_test_net - the ports with what the kernel puts on top of them
 * @test: the test
 * @hw: the board
 * @sock: how a user configures the network
 * @seq: number of the last request
 * @why: what the kernel said about the last request that it refused
 * @answer: its last answer
 * @up: sees what is handed to the stack
 * @tap: sees what leaves by the devices that are not the switch's
 * @dev: these devices
 * @on: ports that are open and have a link
 * @sent: frames of a comparison
 * @num: how many
 * @seen: where they went, by the kernel alone and with the switch
 * @run: which of the two is being written
 * @checks: comparisons made
 * @taken: resources of the switch that the test has taken
 * @need: resources the network needed at the last count
 * @scarce: too few domains were left at the last count for each interface
 * @spare: an interface gets a domain while more than these are left for bridges
 * @first: the tables before the first change
 */
struct ppe_test_net {
	struct kunit *test;
	struct ppe_test_hw *hw;
	struct socket *sock;
	u32 seq;
	char why[96];
	struct nlmsghdr *answer;
	struct packet_type up[5];
	struct packet_type tap;
	struct net_device *dev[PPE_TEST_DEVS];
	u8 on;
	struct ppe_test_sent *sent;
	unsigned int num;
	struct ppe_test_places *seen[2];
	unsigned int run;
	unsigned int checks;
	unsigned int taken[PPE_RES_COUNT];
	unsigned int need[PPE_RES_COUNT];
	bool scarce;
	unsigned int spare;
	u32 *first[PPE_TBL_COUNT];
};

/* The device that is not the switch's */
#define PPE_TEST_FOREIGN	0

/* Domains that the driver keeps for the second round of a flow */
#define PPE_TEST_AGAIN		1

/* Port numbers that no interface has: the one for that, and those for routed groups */
#define PPE_TEST_KEPT		(PPE_TEST_AGAIN + PPE_LANE_GROUPS)

/* Kind of an interface that takes redirected frames */
#define PPE_TEST_LANE		"ppe-lane"

/**
 * struct ppe_test_lane - an interface that takes redirected frames, its private data
 * @n: the network it is in
 * @take: how many it takes at once, or an error
 * @hold: it does not give them back yet
 * @held: these
 * @helds: how many
 * @redirected: frames it has taken so
 * @stack: frames that have come by way of the stack
 * @most: most of them at once
 * @wrong: calls that no driver has to expect
 *
 * What it has got is among what the model has sent, as from port 0. PPE_MODEL_CB(skb)->hw
 * says that it has been redirected.
 */
struct ppe_test_lane {
	struct ppe_test_net *n;
	int take;
	bool hold;
	struct xdp_frame *held[256];
	unsigned int helds;
	unsigned int redirected;
	unsigned int stack;
	int most;
	unsigned int wrong;
};

/* An attribute of a request */
struct ppe_test_attr {
	u16 type;
	u16 len;
	u64 val;
};

#define PPE_TEST_U8(_type, _val)	{ (_type), 1, (_val) }
#define PPE_TEST_U16(_type, _val)	{ (_type), 2, (_val) }
#define PPE_TEST_U32(_type, _val)	{ (_type), 4, (_val) }
#define PPE_TEST_U64(_type, _val)	{ (_type), 8, (_val) }

struct ppe_test_net *ppe_test_net_start(struct kunit *test, u8 ports);
void ppe_test_net_stop(struct ppe_test_net *n);
void ppe_test_net_rebind(struct ppe_test_net *n);
struct net_device *ppe_test_net_port(struct ppe_test_net *n, unsigned int port);

int ppe_test_link_add(struct ppe_test_net *n, unsigned int slot,
		      const char *kind, const struct ppe_test_attr *attr,
		      unsigned int num, const struct net_device *lower);
void ppe_test_link_del(struct ppe_test_net *n, unsigned int slot);
int ppe_test_link_set(struct ppe_test_net *n, const struct net_device *dev,
		      const char *kind, const struct ppe_test_attr *attr,
		      unsigned int num);
int ppe_test_master(struct ppe_test_net *n, const struct net_device *dev,
		    const struct net_device *master);
struct sk_buff *ppe_test_req(struct ppe_test_net *n, int type, int flags,
			     const void *hdr, int len);
int ppe_test_ask_for(struct ppe_test_net *n, struct sk_buff *skb,
		     void (*seen)(void *to, const struct nlmsghdr *nlh), void *to);

int ppe_test_addr(struct ppe_test_net *n, const struct net_device *dev, bool v6,
		  const union nf_inet_addr *ip, bool add);
int ppe_test_addr6(struct ppe_test_net *n, const struct net_device *dev, u8 last);
int ppe_test_neigh(struct ppe_test_net *n, const struct net_device *dev, bool v6,
		   const union nf_inet_addr *ip, const u8 *mac);
int ppe_test_updown(struct ppe_test_net *n, const struct net_device *dev,
		    bool up);
int ppe_test_brport(struct ppe_test_net *n, const struct net_device *dev,
		    u16 attr, u8 val);
int ppe_test_vlan(struct ppe_test_net *n, const struct net_device *dev, u16 vid,
		  int flags);
int ppe_test_fdb(struct ppe_test_net *n, const struct net_device *dev,
		 const u8 *mac, u16 vid, int state);
int ppe_test_mdb(struct ppe_test_net *n, const struct net_device *br,
		 const struct net_device *dev, const u8 *mac, __be32 ip, u16 vid,
		 int state);
int ppe_test_mdb6(struct ppe_test_net *n, const struct net_device *br,
		  const struct net_device *dev, const struct in6_addr *ip,
		  u16 vid, int state);
int ppe_test_mdb_dump(struct ppe_test_net *n, struct br_mdb_entry *e,
		      int *bridge, unsigned int max);
int ppe_test_fdb_dump(struct ppe_test_net *n, const struct net_device *dev,
		      void (*seen)(void *data, const u8 *mac, u16 vid,
				   u16 state), void *data);

/* What cake counts in a tin */
struct ppe_test_tin {
	u64 bytes;
	u32 packets;
	u32 drops;
	u32 marks;
	u32 backlog;
	u32 peak;
	u32 delay;
	u32 bulk;
};

/**
 * struct ppe_test_qdisc - what the kernel says about a qdisc
 * @handle: its number
 * @offload: the device does its work
 * @bytes: sent
 * @packets: sent
 * @drops: packets dropped
 * @backlog: bytes that wait
 * @tin: the first ones of a cake, in the order it lists them
 * @tins: how many
 */
struct ppe_test_qdisc {
	u32 handle;
	bool offload;
	u64 bytes;
	u64 packets;
	u32 drops;
	u32 backlog;
	struct ppe_test_tin tin[4];
	unsigned int tins;
};

/**
 * struct ppe_test_rule - a rule for all frames that a device receives
 * @dev: the device, or NULL
 * @block: block that the rule is in then
 * @chain: its chain
 * @flags: TCA_CLS_FLAGS_*
 * @mirror: copies go to this device first, or NULL
 * @to: the frames go to this device, or NULL
 * @out: it is for frames that leave by @dev
 */
struct ppe_test_rule {
	const struct net_device *dev;
	u32 block;
	u32 chain;
	u32 flags;
	const struct net_device *mirror;
	const struct net_device *to;
	bool out;
};

int ppe_test_qdisc(struct ppe_test_net *n, const struct net_device *dev,
		   u32 parent, u32 handle, const char *kind, u32 block,
		   const struct ppe_test_attr *attr, unsigned int num, int flags);
int ppe_test_qdisc_del(struct ppe_test_net *n, const struct net_device *dev,
		       u32 parent);
struct ppe_test_qdisc ppe_test_qdisc_below(struct ppe_test_net *n,
					   const struct net_device *dev, u32 parent);
struct ppe_test_qdisc ppe_test_qdisc_get(struct ppe_test_net *n,
					 const struct net_device *dev);
int ppe_test_rule(struct ppe_test_net *n, const struct ppe_test_rule *r, bool add);
bool ppe_test_hw_tc(struct net_device *dev, bool on);

int ppe_test_br_set(struct ppe_test_net *n, struct net_device *br,
		    struct ppe_test_attr attr);
struct net_device *ppe_test_bridge(struct ppe_test_net *n, unsigned int slot,
				   bool filtering, bool snooping);
void ppe_test_filter(struct ppe_test_net *n, struct net_device *br, bool on);
void ppe_test_join(struct ppe_test_net *n, struct net_device *dev,
		   struct net_device *master);
struct net_device *ppe_test_bond(struct ppe_test_net *n, unsigned int slot,
				 u8 mode, u8 hash);
int ppe_test_enslave(struct ppe_test_net *n, struct net_device *dev,
		     struct net_device *bond);
void ppe_test_net_link(struct ppe_test_net *n, unsigned int port, bool on);
void ppe_test_links(struct ppe_test_net *n);
void ppe_test_settled(struct ppe_test_net *n);
int ppe_test_number(const u8 *d, unsigned int len);
void ppe_test_flood(struct ppe_test_net *n, unsigned int run);
bool ppe_test_compare(struct ppe_test_net *n, const char *what);
bool ppe_test_agree(struct ppe_test_net *n, const char *what);
int ppe_test_catch(struct ppe_test_net *n, struct net_device *dev, bool on);
struct net_device *ppe_test_lane_add(struct ppe_test_net *n, unsigned int slot);
void ppe_test_station(u8 *mac, unsigned int i);
u64 ppe_test_port_stat(struct ppe_test_net *n, unsigned int port, const char *prefix,
		       const char *name);
bool ppe_test_lane_rx_by(struct ppe_test_net *n, struct net_device *dev, const void *data,
			 unsigned int len, int way, struct page **kept);
bool ppe_test_lane_rx(struct ppe_test_net *n, struct net_device *dev, const void *data,
		      unsigned int len);
void ppe_test_lane_release(struct net_device *dev);
unsigned int ppe_test_lane_number(struct ppe_test_net *n, const struct net_device *dev);

#endif
