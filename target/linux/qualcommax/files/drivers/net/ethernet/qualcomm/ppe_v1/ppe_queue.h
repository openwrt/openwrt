/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_QUEUE_H__
#define __PPE_QUEUE_H__

#include "ppe.h"

/*
 * Queues 0 to 255 take frames for one destination, the 44 after them copies of
 * frames for several. Those belong to a port: 16 to the CPU, 4 to each other.
 */
#define PPE_UCAST_QUEUES	256
#define PPE_ALL_QUEUES		300

/* Memory of the switch is handed out in buffers of this size. */
#define PPE_BUF_SIZE		256
/* Where the packet memory counts what a port has received */
#define PPE_BM_PORT(port)	(7 + (port))

/*
 * A frame has one of 16 priorities. From 8 on it is sparse: it waits only for
 * other sparse frames. Sets that do not tell the others apart take them all for
 * best effort.
 *
 * Without a class for video, as in cake's diffserv3, what asks for a low delay is
 * sparse, and what CS4 and CS5 name is best effort.
 */
#define PPE_PRIOS		16
#define PPE_PRIO_BEST_EFFORT	0
#define PPE_PRIO_BULK		1
#define PPE_PRIO_VIDEO		2
#define PPE_PRIO_LOW_DELAY	3	/* by the old meaning of the TOS */
#define PPE_PRIO_SPARSE		8
#define PPE_PRIO_CS4_CS5	9
#define PPE_PRIOS_USED		10

/* The first profiles of flows leave a frame's priority alone, these set it. */
#define PPE_PROFILE_PRIO(_p)	(PPE_PRIOS + (_p))

/* How a set lays its queues out. That of the host has the receive table. */
enum ppe_qlayout {
	PPE_QLAYOUT_HOST,		/* 2 classes of 4 queues */
	PPE_QLAYOUT_2X4,		/* 2 classes of 4 queues */
	PPE_QLAYOUT_2X2,		/* 2 classes of 2 queues */
	PPE_QLAYOUT_LANES_6,		/* 6 lanes and 2 sparse queues */
	PPE_QLAYOUT_LANES_3X2,		/* 3 classes of 2 lanes, 2 sparse queues */
	PPE_QLAYOUT_LANES_3X2_ODD,	/* the same for the second lane */
	PPE_QLAYOUT_LANES_DS3,		/* the same without frames for video */
	PPE_QLAYOUT_LANES_DS3_ODD,
	PPE_QLAYOUT_ONE,		/* one queue for all */
	PPE_QLAYOUTS
};

/* Most queues that a set has */
#define PPE_SET_QUEUES		8

/* The table has one more for each port but the host's, whose bands tc may ask for. */
#define PPE_QPROFILE(port)	(PPE_QLAYOUTS - 1 + (port))

int ppe_qnode_alloc(struct ppe *ppe, struct ppe_qnode *at, u8 port,
		    const char *owner);
void ppe_qnode_free(struct ppe *ppe, const struct ppe_qnode *at);

int ppe_qset_alloc(struct ppe *ppe, struct ppe_qset *s, enum ppe_qlayout layout,
		   u8 port, const char *owner);
void ppe_qset_free(struct ppe *ppe, struct ppe_qset *s);
int ppe_qset_join(struct ppe *ppe, struct ppe_qset *s, enum ppe_qlayout layout,
		  const struct ppe_qnode *at, const char *owner);
void ppe_qset_leave(struct ppe *ppe, struct ppe_qset *s);
void ppe_qset_weigh(struct ppe *ppe, const struct ppe_qset *s,
		    unsigned int class, u16 weight);
void ppe_qset_lead(struct ppe *ppe, const struct ppe_qset *s);
int ppe_qset_lead_rate(struct ppe *ppe, const struct ppe_qset *s,
		       unsigned int class, u64 bps, u32 burst);
void ppe_queue_serve(struct ppe *ppe, u16 queue, bool serve);
unsigned int ppe_queue_depth(struct ppe *ppe, u16 queue);
u32 ppe_queue_sent(struct ppe *ppe, u16 queue);
void ppe_qset_limit(struct ppe *ppe, const struct ppe_qset *s,
		    unsigned int from, unsigned int to, u16 ceiling, u8 group);
void ppe_group_limit(struct ppe *ppe, u8 group, u16 limit);
unsigned int ppe_group_depth(struct ppe *ppe, u8 group);
u32 ppe_qset_drops(struct ppe *ppe, const struct ppe_qset *s, u64 *bytes);
u32 ppe_queues_drops(struct ppe *ppe, bool early);
void ppe_qset_open(struct ppe *ppe, const struct ppe_qset *s, bool open);
void ppe_qset_serve(struct ppe *ppe, const struct ppe_qset *s, bool serve);
int ppe_qset_flush(struct ppe *ppe, const struct ppe_qset *s);
unsigned int ppe_qset_depth(struct ppe *ppe, const struct ppe_qset *s);
u16 ppe_qset_first(const struct ppe_qset *s, unsigned int class);
void ppe_qset_map(struct ppe *ppe, const struct ppe_qset *s, u8 dst,
		  unsigned int lane);
void ppe_qset_map_one(struct ppe *ppe, const struct ppe_qset *s, u8 dst,
		      unsigned int i);

u8 ppe_dscp_prio(struct ppe *ppe, u8 dscp);
void ppe_flow_prio_set(struct ppe *ppe, unsigned int idx, u8 profile);
void ppe_dscp_prio_set(struct ppe *ppe, u8 dscp, int prio);
void ppe_pcp_prio_set(struct ppe *ppe, u8 pcp, bool dei, int prio);
void ppe_prio_trust(struct ppe *ppe, unsigned int port, u8 dscp, u8 pcp);
u8 ppe_kernel_prio(u32 prio);

int ppe_port_queues_alloc(struct ppe *ppe, struct ppe_port_queues *q, u8 port,
			  const char *owner);
void ppe_port_queues_free(struct ppe *ppe, struct ppe_port_queues *q);
void ppe_port_queues_open(struct ppe *ppe, struct ppe_port_queues *q,
			  bool open);
void ppe_port_queues_limit(struct ppe *ppe, struct ppe_port_queues *q,
			   int speed, unsigned int frame);
void ppe_port_pause(struct ppe *ppe, u8 port, bool on);

/* What a frame's priority says about it */
enum ppe_traffic {
	PPE_TRAFFIC_BEST_EFFORT,
	PPE_TRAFFIC_BULK,
	PPE_TRAFFIC_VIDEO,
	PPE_TRAFFIC_SPARSE,
	PPE_TRAFFICS
};

enum ppe_traffic ppe_prio_traffic(unsigned int prio, bool ds3);

/**
 * struct ppe_band - a queue of a port that somebody has asked for
 * @last: how many are to have nothing to send before it is its turn
 * @weight: against others with the same @last
 * @bps: what it may send at most, in bit/s, 0 for any
 * @burst: bytes that may go at once
 */
struct ppe_band {
	u8 last;
	u16 weight;
	u64 bps;
	u32 burst;
};

int ppe_port_queues_rate(struct ppe *ppe, struct ppe_port_queues *q, u64 bps,
			 u32 burst);
int ppe_port_queues_bands(struct ppe *ppe, struct ppe_port_queues *q,
			  const struct ppe_band *bands, unsigned int n,
			  const u8 of[PPE_TRAFFICS]);
u32 ppe_port_queues_drops(struct ppe *ppe, const struct ppe_port_queues *q);

/* Token buckets, by what they limit */
enum ppe_bucket_kind {
	PPE_BUCKET_QUEUE,
	PPE_BUCKET_NODE,
	PPE_BUCKET_PORT,
	PPE_BUCKET_METER,
};

/**
 * struct ppe_bucket - a rate as the hardware counts it
 * @unit: what a token stands for: 0 is the finest, each next one four times that
 * @rate: tokens per slot
 * @burst: size of the bucket
 */
struct ppe_bucket {
	u8 unit;
	u32 rate;
	u32 burst;
};

int ppe_bucket(const struct ppe *ppe, enum ppe_bucket_kind kind, u64 bps,
	       u32 burst, struct ppe_bucket *b);

int ppe_qnode_rate(struct ppe *ppe, const struct ppe_qnode *at, u64 bps,
		   u32 burst);
int ppe_qset_guarantee(struct ppe *ppe, const struct ppe_qset *s,
		       unsigned int class, u64 bps, u32 burst);
int ppe_port_rate(struct ppe *ppe, u8 port, u64 bps, u32 burst);

int ppe_queue_init(struct ppe *ppe);
void ppe_queue_exit(struct ppe *ppe);

void ppe_host_name(struct ppe *ppe, u8 number);
void ppe_host_serve(struct ppe *ppe, bool serve);
bool ppe_host_wait(struct ppe *ppe);
void ppe_host_table_set(struct ppe *ppe, const u8 *table);

#endif
