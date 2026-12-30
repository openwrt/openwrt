/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_SHAPE_H__
#define __PPE_SHAPE_H__

#include <linux/if_ether.h>
#include <linux/types.h>

struct netlink_ext_ack;
struct ppe;
struct ppe_client;
struct ppe_l2_end;
struct ppe_nexthop;
struct seq_file;

enum ppe_shape_dir {
	PPE_SHAPE_DOWN,			/* what comes from the uplink */
	PPE_SHAPE_UP,			/* what leaves by it */
	PPE_SHAPE_DIRS,
	PPE_SHAPE_NONE = PPE_SHAPE_DIRS
};

/* Queues that a client has for its sparse flows. They are the first ones of its set. */
#define PPE_LANES_SPARSE	2

/*
 * Best effort and video share the line. Of the sparse class a part of it goes first,
 * of bulk a small one goes with them, and what is beyond that when there is room.
 */
enum {
	PPE_CLASS_BEST_EFFORT,
	PPE_CLASS_BULK,
	PPE_CLASS_VIDEO,
	PPE_SHAPE_CLASSES,
	PPE_CLASS_SPARSE = PPE_SHAPE_CLASSES,
	PPE_CLASS_ANY
};

/**
 * struct ppe_shape_conf - what one direction is shaped to
 * @rate: bits per second
 * @overhead: bytes that a packet takes on the line beside what is behind its
 *	Ethernet header
 * @target: delay in us that is left alone
 * @interval: time in us that senders have to react
 * @port: the uplink
 * @classes: 1, or PPE_SHAPE_CLASSES to go by the DSCP of a packet
 * @ds3: by the DSCPs of cake's diffserv3, which has no class for video
 * @wash: take the DSCP off behind the queues, only on the way down
 * @ingress: the line has carried what full queues drop, only on the way down
 */
struct ppe_shape_conf {
	u64 rate;
	s16 overhead;
	u32 target;
	u32 interval;
	u8 port;
	u8 classes;
	bool ds3;
	bool wash;
	bool ingress;
};

/**
 * struct ppe_shape_sum - what has happened to one direction since its start
 * @bytes: sent, by class, the sparse one last
 * @packets: the same
 * @told: times that packets of a client were to be marked, by class
 * @marks: packets that were marked, by class
 * @drops: packets that were dropped to slow a sender down, by class
 * @full: packets that found their queue full
 */
struct ppe_shape_sum {
	u64 bytes[PPE_SHAPE_CLASSES + 1];
	u64 packets[PPE_SHAPE_CLASSES + 1];
	u32 told[PPE_SHAPE_CLASSES + 1];
	u32 marks[PPE_SHAPE_CLASSES + 1];
	u32 drops[PPE_SHAPE_CLASSES + 1];
	u32 full;
};

/**
 * struct ppe_shape_stats - the same, and how it is now
 * @sum: what has happened
 * @delay: time in us that a packet of the busiest client waits, on average, by
 *	class
 * @peak: the same at its highest in the last seconds
 * @waiting: bytes that wait now
 * @bulk: flows that are not sparse
 */
struct ppe_shape_stats {
	struct ppe_shape_sum sum;
	u32 delay[PPE_SHAPE_CLASSES + 1];
	u32 peak[PPE_SHAPE_CLASSES + 1];
	u32 waiting;
	u32 bulk;
};

/**
 * struct ppe_codel - the control law
 * @above: when the delay will have been above the target for an interval, or 0
 * @next: when to tell the senders again
 * @count: how often they were told since the delay is above the target
 * @last: @count of the time before
 * @on: they are being told
 */
struct ppe_codel {
	u64 above;
	u64 next;
	u32 count;
	u32 last;
	bool on;
};

int ppe_shape_init(struct ppe *ppe);
int ppe_shape_set(struct ppe *ppe, enum ppe_shape_dir dir,
		  const struct ppe_shape_conf *conf,
		  struct netlink_ext_ack *extack);
void ppe_shape_clear(struct ppe *ppe, enum ppe_shape_dir dir);
void ppe_shape_get_stats(struct ppe *ppe, enum ppe_shape_dir dir,
			 struct ppe_shape_stats *st);
void ppe_shape_show(struct ppe *ppe, struct seq_file *s);

/* For the frames of Wi-Fi */
enum ppe_verdict {
	PPE_VERDICT_PASS,
	PPE_VERDICT_MARK,
	PPE_VERDICT_DROP
};

enum ppe_verdict ppe_shape_air(struct ppe *ppe, const void *data,
			       unsigned int len);

/* For the flows */
enum ppe_shape_dir ppe_shape_way(struct ppe *ppe, const struct ppe_l2_end *in,
				 const struct ppe_l2_end *out);
struct ppe_client *ppe_client_get(struct ppe *ppe, const u8 *mac,
				  const u8 *router);
void ppe_client_put(struct ppe *ppe, struct ppe_client *c);
u8 ppe_client_bulk(struct ppe *ppe, struct ppe_client *c,
		   enum ppe_shape_dir dir);
void ppe_client_unbulk(struct ppe_client *c, enum ppe_shape_dir dir, u8 lane);
void ppe_client_moved(struct ppe_client *c, enum ppe_shape_dir dir, u64 bytes);
u8 ppe_shape_number(struct ppe *ppe, const struct ppe_client *c,
		    enum ppe_shape_dir dir, bool sparse, u8 lane);
void ppe_shape_hop(enum ppe_shape_dir dir, u8 number,
		   const struct ppe_l2_end *out, struct ppe_nexthop *nh);
int ppe_shape_route(struct ppe *ppe, struct ppe_client *c,
		    enum ppe_shape_dir dir, const struct ppe_l2_end *out);
void ppe_shape_unroute(struct ppe *ppe, struct ppe_client *c,
		       enum ppe_shape_dir dir, const struct ppe_l2_end *out);
void ppe_shape_header(struct ppe *ppe, const struct ppe_l2_end *out,
		      bool tagged, bool pppoe);
u8 ppe_shape_profile(struct ppe *ppe, enum ppe_shape_dir dir);
bool ppe_shape_shared(struct ppe *ppe, enum ppe_shape_dir dir, u8 number);
unsigned int ppe_shape_first(struct ppe *ppe, enum ppe_shape_dir dir);
void ppe_shape_host_first(struct ppe *ppe, enum ppe_shape_dir dir);
u64 ppe_shape_sparse(struct ppe *ppe, enum ppe_shape_dir dir);
bool ppe_shape_active(const struct ppe *ppe);
void ppe_shape_work(struct ppe *ppe);

bool ppe_codel(struct ppe_codel *c, u64 now, u64 delay, u64 target,
	       u64 interval);

#endif
