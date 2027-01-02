/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_TEST_FLOW_H__
#define __PPE_TEST_FLOW_H__

#include <net/netfilter/nf_flow_table.h>
#include <net/netfilter/nf_tables.h>

#include "ppe_shape.h"
#include "ppe_test_net.h"

#define PPE_TEST_LEN		120
#define PPE_TEST_ACTIONS	32

/* The last bytes of a packet: this and its number */
#define PPE_TEST_FLOW_MAGIC	0x50504546

/* In front of an IP packet */
struct ppe_test_head {
	u8 to[ETH_ALEN];
	u8 from[ETH_ALEN];
	u16 vid;			/* 0: no tag */
	u16 session;			/* 0: no PPPoE */
};

struct ppe_test_ends {
	union nf_inet_addr src;
	union nf_inet_addr dst;
	u16 sport;
	u16 dport;
};

/**
 * struct ppe_test_way - one direction of a connection
 * @in: header its frames arrive with
 * @out: header they leave with
 * @was: addresses and ports they arrive with
 * @is: addresses and ports they leave with
 * @v6: it is IPv6
 * @proto: IPPROTO_*
 * @from: device they arrive at, for the flowtable
 * @to: device they leave by
 * @port: port they arrive at
 * @ports: ports they may leave by
 * @mtu: largest packet
 * @bridged: they only have the addresses and ports, and leave as they came
 */
struct ppe_test_way {
	struct ppe_test_head in;
	struct ppe_test_head out;
	struct ppe_test_ends was;
	struct ppe_test_ends is;
	bool v6;
	u8 proto;
	struct net_device *from;
	struct net_device *to;
	u8 port;
	u8 ports;
	u16 mtu;
	bool bridged;
};

/**
 * struct ppe_test_conn - a connection
 * @flow: the flowtable's idea of it
 * @way: its directions
 * @snat: the source address or port changes on the way there
 * @dnat: the destination address or port does
 * @in: the switch should have this direction
 */
struct ppe_test_conn {
	struct flow_offload *flow;
	struct ppe_test_way way[2];
	bool snat;
	bool dnat;
	bool in[2];
};

/**
 * struct ppe_test_side - a network the router is in
 * @l3: device with the router's address
 * @dev: device the flowtable knows it by
 * @port: port its frames arrive at
 * @ports: ports they may leave by
 * @vid: tag they have on the wire
 * @session: PPPoE session they are in
 * @mtu: largest packet
 * @net: number of the network
 * @router: the router's hardware address in it
 * @peer: hardware address of everybody else
 */
struct ppe_test_side {
	struct net_device *l3;
	struct net_device *dev;
	u8 port;
	u8 ports;
	u16 vid;
	u16 session;
	u16 mtu;
	u8 net;
	u8 router[ETH_ALEN];
	u8 peer[ETH_ALEN];
};

enum ppe_test_nat {
	PPE_TEST_ROUTE,
	PPE_TEST_SNAT,
	PPE_TEST_SNAT_ADDR,
	PPE_TEST_SNAT_PORT,
	PPE_TEST_DNAT,
	PPE_TEST_DNAT_ADDR,
	PPE_TEST_DNAT_PORT,
	PPE_TEST_TWICE,
	PPE_TEST_NATS
};

/**
 * struct ppe_test_flows - a flowtable and what comes out of the switch
 * @n: the ports
 * @ft: the flowtable
 * @real: the kernel's code runs it
 * @hook: its devices, with a hook at each
 * @rule: a rule for the switch
 * @twist: spoils the rule, or NULL
 * @conn: the connections
 * @num: how many
 * @soft: the kernel's software path gets the frames first
 * @fwd: what the switch decided about the last packet
 * @id: number of the last packet
 * @frame: that packet as it arrives
 * @want: and as it has to leave
 * @want_len: length of that, for one that the router sends by itself
 * @got: as it left
 * @got_len: length of that
 * @got_port: port it left by
 * @wires: how often it left
 * @lost: packets that the switch has dropped where it may
 * @unmarked: packets that left without the mark they should have had
 * @hosts: how often the kernel's stack got it
 * @host: as it came there, but for a tag that is back in its place
 * @host_len: length of that
 * @host_sum: the sum that the driver gave it, if any, was right
 * @dead: ports whose packets for the stack are lost on their way there
 * @moved: how often the driver told of its sender only
 * @moved_vid: the tag that it had then
 * @learn: the bridge gets that too, and what comes for the router
 * @shaped: by direction, the uplink whose traffic goes through the shaper, or 0
 * @classes: classes that it has there
 * @ds3: they are those of cake's diffserv3, not of diffserv4
 * @mib: bytes that the uplink says it has received
 * @one_way: ports that no flow can arrive at, so sessions need not be known there
 */
struct ppe_test_flows {
	struct ppe_test_net *n;
	struct nft_flowtable ft;
	bool real;
	struct nft_hook hook;
	struct nf_flow_rule rule;
	void (*twist)(struct flow_rule *r);
	struct ppe_test_conn *conn;
	unsigned int num;
	bool soft;
	struct ppe_model_fwd fwd;
	u32 id;
	u8 frame[2048];
	u8 want[2048];
	unsigned int want_len;
	u8 got[2048];
	unsigned int got_len;
	unsigned int got_port;
	unsigned int wires;
	unsigned int lost;
	unsigned int unmarked;
	atomic_t hosts;
	u8 host[2048];
	unsigned int host_len;
	bool host_sum;
	u8 dead;
	atomic_t moved;
	u16 moved_vid;
	bool learn;
	u8 shaped[PPE_SHAPE_DIRS];
	u8 classes[PPE_SHAPE_DIRS];
	bool ds3[PPE_SHAPE_DIRS];
	u64 mib;
	u8 one_way;
};

/**
 * struct ppe_test_odd - a packet that is not like the others
 * @what: in which way
 * @len: its length, 0 for the usual one
 * @over: that many bytes more than the way takes
 * @ttl: its TTL, 0 for 64
 * @tos: its DSCP and ECN bits
 * @flags: TCP flags, 0 for PSH and ACK
 * @options: words of IP options, or an IPv6 extension header
 * @frag: fragment offset and flags as IPv4 has them
 * @no_sum: a UDP packet over IPv4 without a checksum
 * @bad_sum: the checksum of the IPv4 header is wrong
 * @stranger: it is not sent to the router's address
 * @ce: the switch says in it that there is congestion
 * @loss: the switch may drop it
 * @drop: the switch drops it as the stack would, if it is sent to the router
 * @proto: only for this protocol, 0 for all
 * @twist: changes the IP header as it arrives. The checksum of IPv4 is right again after it.
 * @host: the switch gives it to the host
 * @soft: so does the software path. -1 if that is not asked.
 */
struct ppe_test_odd {
	const char *what;
	u16 len;
	u16 over;
	u8 ttl;
	u8 tos;
	u8 flags;
	u8 options;
	u16 frag;
	bool no_sum;
	bool bad_sum;
	bool stranger;
	bool ce;
	bool loss;
	bool drop;
	void (*twist)(u8 *ip);
	u8 proto;
	bool host;
	int soft;
};

/* Number of the test's PPPoE sessions */
#define PPE_TEST_PPP_SESSION	77

#define PPE_TEST_ODDS		18

extern const struct ppe_test_odd ppe_test_odds[PPE_TEST_ODDS];

unsigned int ppe_test_packet(u8 *d, const struct ppe_test_way *w,
			     const struct ppe_test_odd *odd, bool after,
			     u32 id);
unsigned int ppe_test_flow_send(struct ppe_test_flows *t,
				const struct ppe_test_way *w,
				const struct ppe_test_odd *odd,
				bool soft, bool host, const char *what);
void ppe_test_flow_drain(struct ppe_test_flows *t);
unsigned int ppe_test_flow_by_host(struct ppe_test_flows *t, const struct ppe_test_way *w,
				   const struct ppe_test_odd *odd, unsigned int mss);
bool ppe_test_flow_sent(struct ppe_test_flows *t);
unsigned int ppe_test_flow_bytes(const struct ppe_test_flows *t);
void ppe_test_connect(struct ppe_test_conn *c,
		      const struct ppe_test_side *a,
		      const struct ppe_test_side *b, bool v6, u8 proto,
		      enum ppe_test_nat nat, u16 i);
struct ppe_test_side ppe_test_lane_side(struct net_device *dev, u16 vid, u16 session);
struct ppe_test_side ppe_test_port_side(struct ppe_test_flows *t,
					unsigned int port, u8 net,
					u16 vid, u16 session);
void ppe_test_flow_fill(struct ppe_test_conn *c);
bool ppe_test_flow_ours(struct ppe_test_flows *t, const struct sk_buff *skb);
void ppe_test_flow_arrived(struct ppe_test_flows *t, const struct sk_buff *skb);
int ppe_test_flow_call(struct ppe_test_flows *t,
		       const struct flow_offload_tuple *f, int cmd,
		       struct flow_stats *stats);
int ppe_test_flow_add(struct ppe_test_flows *t, struct ppe_test_conn *c,
		      unsigned int d);
int ppe_test_flow_del(struct ppe_test_flows *t, struct ppe_test_conn *c,
		      unsigned int d);
bool ppe_test_flow_ended(struct ppe_test_flows *t, struct ppe_test_conn *c,
			 unsigned int d);
void ppe_test_flow_adds(struct ppe_test_flows *t, int entry, unsigned int packets,
			unsigned int bytes);
u32 ppe_test_no_flow(const struct ppe_test_flows *t);
void ppe_test_flow_stray(struct ppe_test_flows *t, const struct ppe_test_way *w,
			 const struct ppe_test_odd *odd, struct ppe_test_conn *c,
			 unsigned int d, unsigned int wires, const char *what);
struct ppe_test_conn *ppe_test_flow_new(struct ppe_test_flows *t,
					const struct ppe_test_side *a,
					const struct ppe_test_side *b,
					bool v6, u8 proto,
					enum ppe_test_nat nat);
enum ppe_shape_dir ppe_test_flow_dir(const struct ppe_test_flows *t,
				     const struct ppe_test_way *w);
void ppe_test_flow_held(struct ppe_test_flows *t, const char *what);
void ppe_test_flow_check(struct ppe_test_flows *t, const char *what);
struct ppe_test_flows *ppe_test_flows_ports(struct kunit *test,
					    u8 ports, unsigned int max);
void ppe_test_flows_empty(struct ppe_test_flows *t);
void ppe_test_flows_stop(struct ppe_test_flows *t);
void ppe_test_flow_device(struct ppe_test_flows *t, struct net_device *dev,
			  bool port);
void ppe_test_flow_nodevice(struct ppe_test_flows *t);
void ppe_test_take(struct ppe_test_flows *t, enum ppe_res_id id, int num);
void ppe_test_flow_fill_up(struct ppe_test_flows *t, bool on);
struct net_device *ppe_test_ppp_add(struct ppe_test_net *n, struct net_device *lower,
				    const u8 *server);
void ppe_test_ppp_session(struct net_device *ppp, u16 session);
unsigned int ppe_test_entries(struct ppe_test_flows *t,
			      enum ppe_tbl_id id, unsigned int first);

#endif
