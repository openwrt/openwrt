// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Shaping of an uplink. The switch queues and paces the packets, and the CPU
 * only looks at the queues, some thousand times a second.
 *
 * What goes up waits at the uplink's port. What comes down is routed first, then
 * waits in queues of the host's port, passes the DMA engine's loop and is
 * bridged to its port in a second pass. A tag that exists only in the loop tells
 * that pass the network.
 *
 * All queues of a direction are on one scheduler node. Sparse flows go first.
 * The others take turns by weights, which make the share of a client the same
 * however many flows it has. A client that has such a flow gets a set of queues
 * of its own.
 *
 * A client whose packets wait for too long is told so by CoDel. The classifier
 * then marks its packets for a moment, or drops one if it does not know marks:
 * behind the queue on the way down, in front of it on the way up.
 */

#include <kunit/visibility.h>
#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/export.h>
#include <linux/hrtimer.h>
#include <linux/if_pppox.h>
#include <linux/if_vlan.h>
#include <linux/iopoll.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <net/inet_ecn.h>

#include "ppe_acl.h"
#include "ppe_edma.h"
#include "ppe_flow.h"
#include "ppe_port.h"
#include "ppe_shape.h"

/* Set 0 is for the host and for clients that have none of their own. */
#define PPE_SETS		8

/* A queue is said to wait with more than a full-size packet in it. */
#define PPE_FEW			7

/*
 * A flow that is not sparse has one of the lanes of its client's set, a queue that
 * it shares with others only if there are more of them. Where a packet's DSCP
 * decides, every class has two lanes.
 */
#define PPE_LANES		6
#define PPE_LANES_CLASS		2

/*
 * What stands for a queue is a port number: one for each sparse queue of every set,
 * and one for each lane.
 */
#define PPE_NUMBERS		(PPE_SETS * PPE_SET_QUEUES)

/*
 * Weight of a client's class, which those of its queues share that have packets, on
 * average. Only what weights are to each other counts: the queue with the least one
 * sends a packet in its turn, the others so many times more.
 */
#define PPE_TURN		60

/*
 * What the line is divided by for a queue that is guaranteed a part of it. It has
 * the rest too when nobody else wants it. cake has the same parts.
 */
#define PPE_PART_SPARSE		4
#define PPE_PART_BULK		16

/* A line on which nothing has waited for that long is free, in ms. */
#define PPE_FREE_TIME		5

/*
 * How often the weights are looked at, in ms. A queue whose entry is written
 * starts its turn anew, and the others wait.
 */
#define PPE_TURN_TIME		100

/* A client that uses more queues than before is not to gain by it for that long. */
#define PPE_TURN_SOON		5

/* Every packet of a client is marked from three times the target on. */
#define PPE_HARD(_target)	((_target) * 3)

/* A flow that is no longer sparse for less than that begins, in ms. */
#define PPE_BEGIN_TIME		200

/*
 * Flows that begin are told when they fill a part of the memory: a quarter leaves up
 * to four of them the time to find the line's rate, and eight need an eighth. That
 * goes on until each lane has got packets, but not for longer than this in ms.
 */
#define PPE_BEGIN_PARTS		4
#define PPE_BEGIN_PARTS_MAX	8
#define PPE_BEGIN_TELL		16

/* More flows of a client than that are told as so many. */
#define PPE_FLOWS_TOLD		16

/*
 * A packet shorter than this is neither marked nor dropped. The switch compares
 * the length of an IPv6 packet without its header.
 */
#define PPE_LONG		1000
#define PPE_LONG_V6		(PPE_LONG - 40)

/* A meter that only counts: a rate that no port has, in bit/s, and a burst in bytes */
#define PPE_COUNT_RATE		(10ULL * NSEC_PER_SEC)
#define PPE_COUNT_BURST		SZ_64K

/* How often the queues are looked at, in us: at work, idle, after a second */
#define PPE_TICK_BUSY		250
#define PPE_TICK_IDLE		1000
#define PPE_TICK_SLEEP		4000

/* And how often a rule that is to drop one packet on a slow line */
#define PPE_TICK_DROP		50

/* How long the mark may stay when that stops, in ms */
#define PPE_WATCH		5

/* How long to wait for the packet that is to be dropped, in us */
#define PPE_DROP_WAIT		60

/*
 * It is only waited for a packet to mark, or to drop, if one of its kind was seen
 * in this time, in ms.
 */
#define PPE_KIND_TIME		100

/*
 * Buffers of a sparse queue from which on it is looked for the flow that fills it,
 * and how often that is done, in ms
 */
#define PPE_URGE		24
#define PPE_URGE_TIME		10

/*
 * When a flow begins, the host's queue goes first until it was empty in that many
 * looks, but for no more bytes than flows send before they wait for an answer: ten
 * packets, and as many again on the way to the host when the flow is offloaded.
 */
#define PPE_HOST_LOOKS		4
#define PPE_HOST_FIRST		(20 * ETH_FRAME_LEN)
#define PPE_HOST_FLOWS		32	/* that begin at once */

/*
 * A packet has two tags on its way through the loop. No network has the number of
 * the outer one. The inner one is the number of the domain it goes to.
 */
#define PPE_LOOP_VID		VLAN_VID_MASK
#define PPE_LOOP_HLEN		(ETH_HLEN + 2 * VLAN_HLEN)

/* Admission groups. The host and the ports are in the first one. */
#define PPE_GROUP_UP		2
#define PPE_GROUP_DOWN		3
#define PPE_GROUP_RESERVE	200	/* buffers left to the others */

/*
 * A direction may use what the other does not. So many buffers less are lent, for
 * what may come until the next look, and a smaller change is not worth a write.
 */
#define PPE_GROUP_MARGIN	150
#define PPE_GROUP_STEP		50

static const u8 ppe_shape_group[PPE_SHAPE_DIRS] = {
	[PPE_SHAPE_DOWN] = PPE_GROUP_DOWN,
	[PPE_SHAPE_UP] = PPE_GROUP_UP,
};

/*
 * The shaper's rules, by entry. All packets of a shaped path meet them, and the
 * one with the highest priority that a packet matches acts.
 */
#define PPE_RULE_DROP_DOWN	0	/* chain of 2 */
#define PPE_RULE_PLAIN_DOWN	2
#define PPE_RULE_NO_ECN		3
#define PPE_RULE_PLAIN_UP	4
#define PPE_RULE_SHORT		6
#define PPE_RULE_DROP_UP	8	/* chain of 4 */
#define PPE_RULE_SHORT_V6	12
#define PPE_RULE_NOT_DOWN	16	/* chain of 4 */
#define PPE_RULE_NOT_UP		20	/* chain of 4 */
#define PPE_RULE_NOT_ROUTER	24	/* chain of 4 */
#define PPE_RULE_WIRE		28
#define PPE_RULE_AIR		29
#define PPE_RULE_AIR_WASH	30	/* the same for the pool of PPE_RULE_WASH */
#define PPE_RULE_MARK_DOWN	32	/* one per DSCP */
#define PPE_RULE_ONLY		96	/* one for each of ppe_only[], chains of 4 */
#define PPE_RULE_BUT		112	/* one for each of ppe_dscps[] */
#define PPE_RULE_WASH		124	/* one per value of the ECN bits */
#define PPE_RULE_MARK_UP	128	/* one per DSCP */
#define PPE_RULE_LISTS		24

enum {
	PPE_RULE_PRIO_WASH = 100,	/* in the other pool */
	PPE_RULE_PRIO_MARK,
	PPE_RULE_PRIO_NOT,
	PPE_RULE_PRIO_EXEMPT,
	PPE_RULE_PRIO_PLAIN,
	PPE_RULE_PRIO_DROP,
	PPE_RULE_PRIO_CLASS,
	PPE_RULE_PRIO_WIRE,
	PPE_RULE_PRIO_AIR,
};

/*
 * The DSCPs that have another priority than best effort, as values and the bits that
 * count. ppe_prio_init() sends them to the queues of the class. The packets that are
 * marked are counted by priority.
 */
static const struct {
	u8 dscp;
	u8 mask;
	u8 prio;
} ppe_dscps[] = {
	{ 1, 0x3f, PPE_PRIO_BULK },
	{ 8, 0x3f, PPE_PRIO_BULK },
	{ 4, 0x3f, PPE_PRIO_LOW_DELAY },
	{ 16, 0x31, PPE_PRIO_VIDEO },
	{ 34, 0x3b, PPE_PRIO_VIDEO },
	{ 36, 0x3f, PPE_PRIO_VIDEO },
	{ 32, 0x37, PPE_PRIO_CS4_CS5 },
	{ 44, 0x3d, PPE_PRIO_SPARSE },
	{ 48, 0x37, PPE_PRIO_SPARSE },
};

/* Priorities that a DSCP can have, as bits */
#define PPE_SHAPE_PRIOS							\
	(BIT(PPE_PRIO_BEST_EFFORT) | BIT(PPE_PRIO_BULK) |		\
	 BIT(PPE_PRIO_VIDEO) | BIT(PPE_PRIO_LOW_DELAY) |		\
	 BIT(PPE_PRIO_SPARSE) | BIT(PPE_PRIO_CS4_CS5))

/* Classes to which the rules can be kept, where @ds3 is another set of DSCPs */
#define PPE_ONLY_DSCPS		4

static const struct {
	u8 class;
	bool ds3;
} ppe_only[] = {
	{ PPE_CLASS_BULK },
	{ PPE_CLASS_VIDEO },
	{ PPE_CLASS_SPARSE },
	{ PPE_CLASS_SPARSE, true },
};

static_assert(PPE_RULE_ONLY + ARRAY_SIZE(ppe_only) * PPE_ONLY_DSCPS <= PPE_RULE_BUT);
static_assert(PPE_RULE_BUT + ARRAY_SIZE(ppe_dscps) <= PPE_RULE_WASH);
static_assert(PPE_RULE_WASH + INET_ECN_MASK < PPE_RULE_MARK_UP);
static_assert(PPE_RULE_MARK_UP + PPE_DSCPS <= PPE_RULE_LISTS * PPE_ACL_PER_LIST);
static_assert((int)PPE_CLASS_VIDEO == (int)PPE_TRAFFIC_VIDEO &&
	      (int)PPE_CLASS_SPARSE == (int)PPE_TRAFFIC_SPARSE);

#define PPE_ACL_ANY_MAC		GENMASK_ULL(47, 0)

/* Clients whose packets can be marked at the same time, by direction */
#define PPE_SLOTS_DOWN		4
#define PPE_SLOTS_UP		2

/**
 * struct ppe_client - a device on the local side
 * @list: in the shaper's
 * @mac: its address
 * @router: address of the router that it sends to
 * @users: flows
 * @placed: flows that need the switch to be told where it is, for there is no
 *	bridge that learns it, by domain
 * @home: its lane in the shared set
 * @way: by direction
 * @way.set: its set of queues, 0 for the shared one
 * @way.lane: flows that are not sparse, by lane
 * @way.bulk: all of them
 * @way.idle: when the last of those ended
 * @way.began: when a flow was found not to be sparse last, in ns
 * @way.bytes: sent since the busiest client was looked for
 */
struct ppe_client {
	struct list_head list;
	u8 mac[ETH_ALEN];
	u8 router[ETH_ALEN];
	unsigned int users;
	u16 placed[PPE_VSIS];
	u8 home;
	struct {
		u8 set;
		u16 lane[PPE_LANES];
		u16 bulk;
		unsigned long idle;
		u64 began;
		u64 bytes;
	} way[PPE_SHAPE_DIRS];
};

/**
 * struct ppe_tin - the queues of a client for one class
 * @turn: how many of them share the weight
 * @seen: those that have waited since that was looked at
 * @looks: looks since then at which a packet waited
 * @busy: queues that had one, all these looks together
 * @weight: of each queue
 * @waiting: buffers in them
 * @mark: state of the law for packets that can be marked
 * @drop: the same for the others
 * @to_mark: one is to be marked
 * @armed: it is waited for that one to come
 * @hits: packets that were marked before
 * @to_drop: one is to be dropped
 * @begun: beginning of a flow that has been told, in ns
 * @first: when that was
 * @told: a bit for each lane that has got packets since then
 * @grew: the same for the time since the last look
 * @depth: what waited then
 * @delay: what a packet waits, on average, in ns
 */
struct ppe_tin {
	u8 turn;
	u8 seen;
	u16 looks;
	u16 busy;
	u16 weight;
	u16 waiting;
	struct ppe_codel mark;
	struct ppe_codel drop;
	bool to_mark;
	bool armed;
	u32 hits;
	bool to_drop;
	u64 begun;
	u64 first;
	u8 told;
	u8 grew;
	u16 depth[PPE_LANES];
	u64 delay;
};

/**
 * struct ppe_shape_set - the queues of a client
 * @q: the queues
 * @client: whose they are. Of the shared set, the busiest one.
 * @tins: the same by class
 * @shared: when the weight was shared out last, in ns
 * @before: drops of the queues before the shaper had them
 */
struct ppe_shape_set {
	struct ppe_qset q;
	struct ppe_client *client;
	struct ppe_tin tins[PPE_SHAPE_CLASSES + 1];
	u64 shared;
	u32 before;
};

/**
 * struct ppe_shaper - one direction
 * @on: its queues are served
 * @open: flows go through them
 * @conf: what it is shaped to
 * @lanes: queues that a class has in a set
 * @weighed: when the weights were looked at last
 * @shared: when best effort or video waited last
 * @quiet: nothing waits, and no packet is marked
 * @at: the node of its queues
 * @sets: the queues
 * @numbers: the port numbers that stand for them
 * @first: the host's queue goes first, until it was empty in so many looks
 * @until: or has sent so many bytes, for each class
 * @parts: how many share the line with that queue
 * @parted: when that changed
 * @slot: whose packets are marked
 * @slots: how many there can be
 * @only: class to which marks and drops are kept
 * @turn: queue that is told first in the next look, all of a class after each other
 * @dropping: whose packet is dropped if one comes before the next look
 * @drop_class: its class
 * @drop_hits: packets that were dropped before
 * @kind: packets seen that can be marked, and that can only be dropped
 * @bps: rate that the switch is told
 * @room: how long the line takes for its share of the memory, in ns
 * @share: that share, in buffers
 * @limit: buffers that it may use now
 * @depth: buffers that it uses
 * @peak: longest delay in ns, by class, forgotten slowly
 * @last_packets: counter of a queue
 * @last_bytes: the same
 * @last_marks: packets that were marked before, by class
 * @sum: what has happened, also before it was started anew
 */
struct ppe_shaper {
	bool on;
	bool open;
	struct ppe_shape_conf conf;
	u8 lanes;
	u64 weighed;
	u64 shared;
	bool quiet;
	struct ppe_qnode at;
	struct ppe_shape_set sets[PPE_SETS];
	u8 numbers;
	const struct ppe_client *slot[PPE_SLOTS_DOWN];
	u8 slots;
	u8 only;
	u8 turn;
	struct ppe_tin *dropping;
	u8 drop_class;
	u32 drop_hits;
	struct ppe_kind {
		u32 hits;
		u32 marked;
		u64 at;
	} kind[2];
	u64 bps;
	u64 room;
	u16 share;
	u16 limit;
	u16 depth;
	u8 first;
	u32 until[PPE_SHAPE_CLASSES];
	u8 parts;
	u64 parted;
	u64 peak[PPE_SHAPE_CLASSES + 1];
	u32 last_packets[PPE_SETS * PPE_SET_QUEUES];
	u64 last_bytes[PPE_SETS * PPE_SET_QUEUES];
	u32 last_marks[PPE_SHAPE_CLASSES + 1];
	struct ppe_shape_sum sum;
};

/**
 * struct ppe_shape_air - the uplink's rules for frames from Wi-Fi
 * @on: the uplink is shaped
 * @prios: priorities of the packets to mark or to drop, as bits
 * @slot: clients whose packets are marked, by address and by that of the router, or 0
 * @drop: the same for the one of which a packet is dropped
 * @long_ecn: long packets that could be marked
 * @long_plain: long ones that could not
 * @marked: packets marked, by priority
 * @dropped: packets dropped
 *
 * The classifier knows a client by its address and by the port on which its frames
 * came in. Those from Wi-Fi came in on none, but the driver has each of them in hand.
 * The tick writes what is wanted. Frames may come on several CPUs at a time.
 */
struct ppe_shape_air {
	bool on;
	u16 prios;
	struct ppe_air_client {
		u64 mac;
		u64 router;
	} slot[PPE_SLOTS_UP], drop;
	atomic_t long_ecn;
	atomic_t long_plain;
	atomic_t marked[PPE_PRIOS_USED];
	atomic_t dropped;
};

/**
 * struct ppe_shape - the shaper of an uplink. &ppe.conf covers it.
 * @ppe: the packet engine
 * @lock: against the timers: sets, slots and what the law counts
 * @way: the directions
 * @clients: devices with flows through it
 * @homes: clients there have been
 * @urged: when the flows were last looked at before it was time, in ns
 * @rules: first entry of the classifier
 * @meters: first of those that count the marked packets, by direction and priority
 * @tag: rule of the loop's tag for a domain, or -1
 * @tag_users: flows that use it
 * @l2: Ethernet header of a frame on the uplink, with its tag
 * @inner: PPPoE header behind it, or 0
 * @tick: looks at the queues
 * @watch: looks whether that happens
 * @ticks: how often it has
 * @seen: @ticks when it was looked at last
 * @idle: ticks since something moved
 * @due: time of the next one, in ns
 * @rx_frames: what the uplink had received at the last correction
 * @rx_bytes: the same
 * @loop_frames: what the loop had sent
 * @loop_bytes: the same
 * @lost_frames: what the queues of the way down had dropped when that was read last
 * @lost_bytes: the same
 * @waiting: what waited for the loop, in buffers
 * @corrected: time of it in ns
 * @others: what the uplink receives beside, in bits per second
 * @lost: what the queues of the way down drop, the same
 * @frame: length of a packet through the loop, on average
 * @air: what the uplink wants from the frames that come from Wi-Fi
 */
struct ppe_shape {
	struct ppe *ppe;
	spinlock_t lock;
	struct ppe_shaper way[PPE_SHAPE_DIRS];
	struct list_head clients;
	unsigned int homes;
	u64 urged;
	unsigned int rules;
	unsigned int meters;
	s8 tag[PPE_VSIS];
	u16 tag_users[PPE_VSIS];
	u8 l2;
	u8 inner;
	struct hrtimer tick;
	struct hrtimer watch;
	u32 ticks;
	u32 seen;
	u32 idle;
	u64 due;
	u64 rx_frames;
	u64 rx_bytes;
	u32 loop_frames;
	u64 loop_bytes;
	u32 lost_frames;
	u64 lost_bytes;
	u32 waiting;
	u64 corrected;
	u64 others;
	u64 lost;
	u32 frame;
	struct ppe_shape_air air;
};

static bool ppe_shape_any(const struct ppe_shape *sh)
{
	return sh->way[PPE_SHAPE_DOWN].on || sh->way[PPE_SHAPE_UP].on;
}

bool ppe_shape_active(const struct ppe *ppe)
{
	return ppe_shape_any(ppe->shape);
}

static u8 ppe_shape_uplink(const struct ppe_shape *sh)
{
	return sh->way[sh->way[PPE_SHAPE_DOWN].on ? PPE_SHAPE_DOWN :
						    PPE_SHAPE_UP].conf.port;
}

/* Rules */

static void ppe_shape_scope(const struct ppe_shape *sh, bool down, bool up,
			    u16 prio, struct ppe_acl_scope *scope)
{
	u8 lan = GENMASK(sh->ppe->soc->ports - 1, 1) &
		 ~BIT(ppe_shape_uplink(sh));

	*scope = (struct ppe_acl_scope) {
		.src_type = PPE_ACL_FROM_PORTS,
		.src = (down ? BIT(PPE_PORT_CPU) : 0) | (up ? lan : 0),
		.prio = prio,
		.pool = PPE_ACL_POOL_SHAPER,
	};
}

/* An address of zeros is nobody's. */
static void ppe_shape_mac(struct ppe_acl_match *m, u8 type, bool invert,
			  const u8 *mac)
{
	*m = (struct ppe_acl_match) {
		.type = type,
		.invert = invert,
		.key = mac ? ether_addr_to_u64(mac) : 0,
		.mask = PPE_ACL_ANY_MAC,
	};
}

/*
 * A packet that is long enough to be slowed down and knows no marks. One range is for
 * both versions, so an IPv4 packet may be dropped that is a header of IPv6 too short.
 */
static const struct ppe_acl_match ppe_match_plain = {
	.type = PPE_ACL_IP,
	.range = true,
	.key = PPE_LONG_V6,
	.mask = PPE_ACL_IP_LEN | FIELD_PREP_CONST(PPE_ACL_IP_TOS, INET_ECN_MASK),
};

/* Entries that keep the rules to one class */
static unsigned int ppe_shape_only_rule(const struct ppe_shape *sh,
					unsigned int i)
{
	return sh->rules + PPE_RULE_ONLY + i * PPE_ONLY_DSCPS;
}

/* Is it such an entry for @only, a class of the direction? */
static bool ppe_only_is(unsigned int i, const struct ppe_shaper *s, u8 only)
{
	return ppe_only[i].class == only &&
	       (only != PPE_CLASS_SPARSE || ppe_only[i].ds3 == s->conf.ds3);
}

/* The priorities that make a class of the direction, as bits */
static u16 ppe_shape_prios(const struct ppe_shaper *s, u8 class)
{
	unsigned int i;
	u16 prios = 0;

	for (i = 0; i < PPE_PRIOS_USED; i++)
		if (class == PPE_CLASS_ANY ||
		    ppe_prio_traffic(i, s->conf.ds3) == class)
			prios |= BIT(i);

	return prios;
}

static u8 ppe_shape_prio(u8 dscp)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ppe_dscps); i++)
		if ((dscp & ppe_dscps[i].mask) == ppe_dscps[i].dscp)
			return ppe_dscps[i].prio;

	return PPE_PRIO_BEST_EFFORT;
}

static struct ppe_acl_match ppe_shape_dscp(unsigned int i, bool invert)
{
	return (struct ppe_acl_match) {
		.type = PPE_ACL_IP,
		.invert = invert,
		.key = FIELD_PREP(PPE_ACL_IP_TOS, ppe_dscps[i].dscp << 2),
		.mask = FIELD_PREP(PPE_ACL_IP_TOS, ppe_dscps[i].mask << 2),
	};
}

/* What is not of a class. A pattern may be there more than once, to fill the chain. */
static void ppe_shape_not(unsigned int only,
			  struct ppe_acl_match m[PPE_ONLY_DSCPS])
{
	unsigned int i, n = 0;

	for (i = 0; i < ARRAY_SIZE(ppe_dscps) && n < PPE_ONLY_DSCPS; i++)
		if (ppe_prio_traffic(ppe_dscps[i].prio, ppe_only[only].ds3) ==
		    ppe_only[only].class)
			m[n++] = ppe_shape_dscp(i, true);
	for (; n < PPE_ONLY_DSCPS; n++)
		m[n] = m[0];
}

/*
 * A rule for each class but best effort takes away what is not of the class, and
 * others what is, each for the directions where it is so now. There is one entry to
 * write for the first, and what is left without all of the others is best effort.
 */
static void ppe_shape_only_init(struct ppe_shape *sh)
{
	const struct ppe_acl_action nothing = {};
	struct ppe_acl_match m[PPE_ONLY_DSCPS];
	struct ppe_acl_scope off, scope;
	unsigned int i, j;

	ppe_shape_scope(sh, false, false, PPE_RULE_PRIO_CLASS, &off);
	ppe_shape_scope(sh, true, true, PPE_RULE_PRIO_CLASS, &scope);
	for (i = 0; i < ARRAY_SIZE(ppe_dscps); i++) {
		m[0] = ppe_shape_dscp(i, false);
		ppe_acl_set(sh->ppe, sh->rules + PPE_RULE_BUT + i, &off, m, 1,
			    &nothing);
	}
	for (i = 0; i < ARRAY_SIZE(ppe_only); i++) {
		ppe_shape_not(i, m);
		ppe_acl_set(sh->ppe, ppe_shape_only_rule(sh, i), &off, m,
			    PPE_ONLY_DSCPS, &nothing);
		for (j = 1; j < PPE_ONLY_DSCPS; j++)
			ppe_acl_rematch(sh->ppe, ppe_shape_only_rule(sh, i) + j,
					&scope, &m[j]);
	}
}

#define PPE_SHAPE_METERS	(PPE_SHAPE_DIRS * PPE_PRIOS_USED)

static unsigned int ppe_shape_meter(const struct ppe_shape *sh,
				    enum ppe_shape_dir dir, u8 prio)
{
	return sh->meters + dir * PPE_PRIOS_USED + prio;
}

static int ppe_shape_rules_get(struct ppe_shape *sh)
{
	int rules, meters;

	rules = ppe_acl_get(sh->ppe, PPE_RULE_LISTS, "shaper");
	if (rules < 0)
		return rules;
	meters = ppe_res_get(sh->ppe, PPE_RES_METER, PPE_SHAPE_METERS, 1,
			     "shaper");
	if (meters < 0) {
		ppe_acl_put(sh->ppe, rules, PPE_RULE_LISTS);
		return meters;
	}
	sh->rules = rules;
	sh->meters = meters;

	return 0;
}

static void ppe_shape_rules_put(struct ppe_shape *sh)
{
	ppe_acl_put(sh->ppe, sh->rules, PPE_RULE_LISTS);
	ppe_res_put(sh->ppe, PPE_RES_METER, sh->meters, PPE_SHAPE_METERS);
}

/*
 * The rules that mark are one per DSCP and direction. Those of a priority send their
 * packets through a meter that lets all of them pass, for it counts them in one place.
 */
static void ppe_shape_meters_init(struct ppe_shape *sh)
{
	struct ppe_acl_meter m = { .enable = 1, .mode = 1, .violate_forward = 1 };
	struct ppe_bucket b = {};
	unsigned int i;

	ppe_bucket(sh->ppe, PPE_BUCKET_METER, PPE_COUNT_RATE, PPE_COUNT_BURST, &b);
	m.unit = b.unit;
	m.cir = b.rate;
	m.cbs = b.burst;
	for (i = 0; i < PPE_SHAPE_METERS; i++)
		ppe_entry_set(sh->ppe, ACL_METER, sh->meters + i, acl_meter, &m);
}

/* The action writes the whole byte, so that each DSCP has its rule. */
static struct ppe_acl_action ppe_shape_marks(const struct ppe_shape *sh,
					     enum ppe_shape_dir dir, u8 dscp)
{
	u8 keep = sh->way[dir].conf.wash ? 0 : dscp;

	return (struct ppe_acl_action) {
		.tos_en = 1,
		.tos = keep << 2 | INET_ECN_CE,
		.prio_en = 1,
		.prio = ppe_dscp_prio(sh->ppe, keep),
		.meter_en = 1,
		.meter = ppe_shape_meter(sh, dir, ppe_shape_prio(dscp)),
	};
}

/*
 * Write the rules that wash. Of the shaper's own rules one alone acts, but these are
 * in the other pool, where tc has nothing for port 0. What a mark writes goes first.
 */
static void ppe_shape_wash_set(struct ppe_shape *sh, bool on)
{
	struct ppe_acl_action a = {
		.tos_en = 1,
		.prio_en = 1,
		.prio = ppe_dscp_prio(sh->ppe, 0),
	};
	struct ppe_acl_scope scope;
	struct ppe_acl_match m = {
		.type = PPE_ACL_IP,
		.mask = FIELD_PREP(PPE_ACL_IP_TOS, INET_ECN_MASK),
	};

	ppe_shape_scope(sh, on, false, PPE_RULE_PRIO_WASH, &scope);
	scope.pool = PPE_ACL_POOL_RULES;
	for (a.tos = 0; a.tos <= INET_ECN_MASK; a.tos++) {
		m.key = FIELD_PREP(PPE_ACL_IP_TOS, a.tos);
		ppe_acl_set(sh->ppe, sh->rules + PPE_RULE_WASH + a.tos, &scope,
			    &m, 1, &a);
	}
}

/* Begin to wash what comes down, or leave it from now on. */
static void ppe_shape_wash(struct ppe_shape *sh)
{
	struct ppe_acl_action mark;
	unsigned int i;

	for (i = 0; i < PPE_DSCPS; i++) {
		mark = ppe_shape_marks(sh, PPE_SHAPE_DOWN, i);
		ppe_acl_act(sh->ppe, sh->rules + PPE_RULE_MARK_DOWN + i, &mark);
	}
	ppe_shape_wash_set(sh, sh->way[PPE_SHAPE_DOWN].conf.wash);
}

static void ppe_shape_rules_init(struct ppe_shape *sh)
{
	const struct ppe_acl_action nothing = {};
	const struct ppe_acl_action drop = {
		.dest_en = 1,
		.fwd_cmd = PPE_CMD_DROP,
	};
	struct ppe *ppe = sh->ppe;
	struct ppe_acl_match m[4];
	struct ppe_acl_scope scope;
	unsigned int i;

	/*
	 * The tags of the loop are not for the other side of the uplink. They are
	 * gone here, but the DEI bit that was set as they went is still seen. And
	 * the classifier knows the port on which a packet came in for real.
	 */
	m[0] = (struct ppe_acl_match) {
		.type = PPE_ACL_VLAN,
		.key = PPE_ACL_VLAN_S_DEI |
		       FIELD_PREP(PPE_ACL_VLAN_S_FMT, PPE_FMT_UNTAGGED),
		.mask = PPE_ACL_VLAN_S_DEI | PPE_ACL_VLAN_S_FMT,
	};
	ppe_shape_scope(sh, false, false, PPE_RULE_PRIO_WIRE, &scope);
	scope.src = BIT(ppe_shape_uplink(sh));
	ppe_acl_set(ppe, sh->rules + PPE_RULE_WIRE, &scope, m, 1, &drop);

	/*
	 * What the host hands over from Wi-Fi comes from port 0 as well, but without
	 * that bit. Nothing of the way down is for it.
	 */
	m[0].invert = true;
	ppe_shape_scope(sh, true, false, PPE_RULE_PRIO_AIR, &scope);
	ppe_acl_set(ppe, sh->rules + PPE_RULE_AIR, &scope, m, 1, &nothing);
	scope.pool = PPE_ACL_POOL_RULES;
	ppe_acl_set(ppe, sh->rules + PPE_RULE_AIR_WASH, &scope, m, 1, &nothing);

	/* What is dropped on demand */
	m[0] = ppe_match_plain;
	ppe_shape_mac(&m[1], PPE_ACL_DST_MAC, false, NULL);
	ppe_shape_scope(sh, true, false, PPE_RULE_PRIO_DROP, &scope);
	ppe_acl_set(ppe, sh->rules + PPE_RULE_DROP_DOWN, &scope, m, 2, &drop);

	ppe_shape_mac(&m[1], PPE_ACL_SRC_MAC, false, NULL);
	ppe_shape_mac(&m[2], PPE_ACL_DST_MAC, false, NULL);
	m[3] = m[1];
	ppe_shape_scope(sh, false, true, PPE_RULE_PRIO_DROP, &scope);
	ppe_acl_set(ppe, sh->rules + PPE_RULE_DROP_UP, &scope, m, 4, &drop);

	/* These count what could be. */
	ppe_shape_scope(sh, true, false, PPE_RULE_PRIO_PLAIN, &scope);
	ppe_acl_set(ppe, sh->rules + PPE_RULE_PLAIN_DOWN, &scope,
		    &ppe_match_plain, 1, &nothing);
	ppe_shape_scope(sh, false, true, PPE_RULE_PRIO_PLAIN, &scope);
	ppe_acl_set(ppe, sh->rules + PPE_RULE_PLAIN_UP, &scope,
		    &ppe_match_plain, 1, &nothing);

	/* What is never marked */
	ppe_shape_scope(sh, true, true, PPE_RULE_PRIO_EXEMPT, &scope);
	m[0] = (struct ppe_acl_match) {
		.type = PPE_ACL_IP,
		.mask = FIELD_PREP(PPE_ACL_IP_TOS, INET_ECN_MASK),
	};
	ppe_acl_set(ppe, sh->rules + PPE_RULE_NO_ECN, &scope, m, 1, &nothing);
	m[0] = (struct ppe_acl_match) {
		.type = PPE_ACL_IP,
		.range = true,
		.mask = PPE_ACL_IP_V6 | (PPE_LONG - 1),
	};
	ppe_acl_set(ppe, sh->rules + PPE_RULE_SHORT, &scope, m, 1, &nothing);
	m[0].key = PPE_ACL_IP_V6;
	m[0].mask = PPE_ACL_IP_V6 | (PPE_LONG_V6 - 1);
	ppe_acl_set(ppe, sh->rules + PPE_RULE_SHORT_V6, &scope, m, 1, &nothing);

	/*
	 * Everybody else than the clients in the slots. On the way up it takes
	 * both rules for that: a transfer between local ports is no reason to
	 * be marked for one that sends to the router as well.
	 */
	for (i = 0; i < 4; i++)
		ppe_shape_mac(&m[i], PPE_ACL_DST_MAC, true, NULL);
	ppe_shape_scope(sh, true, false, PPE_RULE_PRIO_NOT, &scope);
	ppe_acl_set(ppe, sh->rules + PPE_RULE_NOT_DOWN, &scope, m, 4, &nothing);
	ppe_shape_scope(sh, false, true, PPE_RULE_PRIO_NOT, &scope);
	ppe_acl_set(ppe, sh->rules + PPE_RULE_NOT_ROUTER, &scope, m, 4,
		    &nothing);
	for (i = 0; i < 4; i++)
		ppe_shape_mac(&m[i], PPE_ACL_SRC_MAC, true, NULL);
	ppe_acl_set(ppe, sh->rules + PPE_RULE_NOT_UP, &scope, m, 4, &nothing);

	for (i = 0; i < PPE_SHAPE_DIRS; i++)
		sh->way[i].only = PPE_CLASS_ANY;
	WRITE_ONCE(sh->air.prios, ppe_shape_prios(sh->way, PPE_CLASS_ANY));
	ppe_shape_only_init(sh);

	ppe_shape_meters_init(sh);
	for (i = 0; i < PPE_DSCPS; i++) {
		struct ppe_acl_action mark;

		m[0] = (struct ppe_acl_match) {
			.type = PPE_ACL_IP,
			.key = FIELD_PREP(PPE_ACL_IP_TOS, i << 2),
			.mask = FIELD_PREP(PPE_ACL_IP_TOS, 0xfc),
		};
		mark = ppe_shape_marks(sh, PPE_SHAPE_DOWN, i);
		ppe_shape_scope(sh, true, false, PPE_RULE_PRIO_MARK, &scope);
		ppe_acl_set(ppe, sh->rules + PPE_RULE_MARK_DOWN + i, &scope, m,
			    1, &mark);
		mark = ppe_shape_marks(sh, PPE_SHAPE_UP, i);
		ppe_shape_scope(sh, false, true, PPE_RULE_PRIO_MARK, &scope);
		ppe_acl_set(ppe, sh->rules + PPE_RULE_MARK_UP + i, &scope, m, 1,
			    &mark);
	}
}

/* The marks go first. */
static void ppe_shape_rules_exit(struct ppe_shape *sh)
{
	static const u8 chains[][2] = {
		{ PPE_RULE_DROP_DOWN, 2 }, { PPE_RULE_DROP_UP, 4 },
		{ PPE_RULE_NOT_DOWN, 4 }, { PPE_RULE_NOT_UP, 4 },
		{ PPE_RULE_NOT_ROUTER, 4 },
	};
	static const u8 singles[] = {
		PPE_RULE_NO_ECN, PPE_RULE_SHORT, PPE_RULE_SHORT_V6,
		PPE_RULE_PLAIN_DOWN, PPE_RULE_PLAIN_UP, PPE_RULE_WIRE,
		PPE_RULE_AIR, PPE_RULE_AIR_WASH,
	};
	unsigned int i;

	ppe_acl_clear(sh->ppe, sh->rules + PPE_RULE_MARK_DOWN, PPE_DSCPS);
	ppe_acl_clear(sh->ppe, sh->rules + PPE_RULE_MARK_UP, PPE_DSCPS);
	ppe_acl_clear(sh->ppe, sh->rules + PPE_RULE_WASH, INET_ECN_MASK + 1);
	for (i = 0; i < ARRAY_SIZE(chains); i++)
		ppe_acl_clear(sh->ppe, sh->rules + chains[i][0], chains[i][1]);
	for (i = 0; i < ARRAY_SIZE(singles); i++)
		ppe_acl_clear(sh->ppe, sh->rules + singles[i], 1);
	for (i = 0; i < ARRAY_SIZE(ppe_only); i++)
		ppe_acl_clear(sh->ppe, ppe_shape_only_rule(sh, i),
			      PPE_ONLY_DSCPS);
	for (i = 0; i < ARRAY_SIZE(ppe_dscps); i++)
		ppe_acl_clear(sh->ppe, sh->rules + PPE_RULE_BUT + i, 1);
	for (i = 0; i < PPE_SHAPE_METERS; i++)
		ppe_acl_meter_clear(sh->ppe, sh->meters + i);
	ppe_shape_rules_put(sh);
}

static void ppe_air_name(struct ppe_air_client *a, const struct ppe_client *c)
{
	WRITE_ONCE(a->mac, 0);
	WRITE_ONCE(a->router, c ? ether_addr_to_u64(c->router) : 0);
	/* Pairs with the one in ppe_air_is() */
	smp_store_release(&a->mac, c ? ether_addr_to_u64(c->mac) : 0);
}

static bool ppe_air_is(const struct ppe_air_client *a, const struct ethhdr *eth)
{
	/* Pairs with the one in ppe_air_name() */
	return smp_load_acquire(&a->mac) == ether_addr_to_u64(eth->h_source) &&
	       READ_ONCE(a->router) == ether_addr_to_u64(eth->h_dest);
}

/**
 * ppe_shape_air() - what does the uplink want from a frame that comes from Wi-Fi?
 * @ppe: the packet engine
 * @data: the frame, from its Ethernet header on
 * @len: its length
 */
enum ppe_verdict ppe_shape_air(struct ppe *ppe, const void *data,
			       unsigned int len)
{
	struct ppe_shape_air *a = &ppe->shape->air;
	const struct ethhdr *eth = data;
	const struct ipv6hdr *ip6 = data + ETH_HLEN;
	const struct iphdr *ip = data + ETH_HLEN;
	unsigned int i;
	u8 prio, tos;
	bool wanted;
	u64 mac;

	if (!READ_ONCE(a->on) || len < ETH_HLEN + PPE_LONG)
		return PPE_VERDICT_PASS;
	if (eth->h_proto == htons(ETH_P_IP))
		tos = ip->tos;
	else if (eth->h_proto == htons(ETH_P_IPV6))
		tos = ipv6_get_dsfield(ip6);
	else
		return PPE_VERDICT_PASS;

	prio = ppe_shape_prio(tos >> 2);
	wanted = READ_ONCE(a->prios) & BIT(prio);
	if (INET_ECN_is_not_ect(tos)) {
		atomic_inc(&a->long_plain);
		if (!wanted || !ppe_air_is(&a->drop, eth))
			return PPE_VERDICT_PASS;
		/* One is enough, and the next client may be named already. */
		mac = ether_addr_to_u64(eth->h_source);
		if (cmpxchg(&a->drop.mac, mac, 0) != mac)
			return PPE_VERDICT_PASS;
		atomic_inc(&a->dropped);
		return PPE_VERDICT_DROP;
	}

	atomic_inc(&a->long_ecn);
	if (!wanted)
		return PPE_VERDICT_PASS;
	for (i = 0; i < ARRAY_SIZE(a->slot); i++)
		if (ppe_air_is(&a->slot[i], eth)) {
			atomic_inc(&a->marked[prio]);
			return PPE_VERDICT_MARK;
		}

	return PPE_VERDICT_PASS;
}

/* Name the client whose packets are marked, or nobody. */
static void ppe_shape_slot(struct ppe_shape *sh, enum ppe_shape_dir dir,
			   unsigned int i, const struct ppe_client *c)
{
	struct ppe_acl_scope scope;
	struct ppe_acl_match m;

	if (sh->way[dir].slot[i] == c)
		return;
	sh->way[dir].slot[i] = c;

	if (dir == PPE_SHAPE_DOWN) {
		ppe_shape_scope(sh, true, false, PPE_RULE_PRIO_NOT, &scope);
		ppe_shape_mac(&m, PPE_ACL_DST_MAC, true, c ? c->mac : NULL);
		ppe_acl_rematch(sh->ppe, sh->rules + PPE_RULE_NOT_DOWN + i,
				&scope, &m);
		return;
	}

	ppe_shape_scope(sh, false, true, PPE_RULE_PRIO_NOT, &scope);
	ppe_shape_mac(&m, PPE_ACL_SRC_MAC, true, c ? c->mac : NULL);
	ppe_acl_rematch(sh->ppe, sh->rules + PPE_RULE_NOT_UP + i, &scope, &m);
	ppe_shape_mac(&m, PPE_ACL_DST_MAC, true, c ? c->router : NULL);
	ppe_acl_rematch(sh->ppe, sh->rules + PPE_RULE_NOT_ROUTER + i, &scope,
			&m);
	ppe_air_name(&sh->air.slot[i], c);
}

/* Are the packets of a DSCP to be left alone, for only best effort is told? */
static bool ppe_shape_but(const struct ppe_shaper *s, unsigned int i)
{
	return s->only == PPE_CLASS_BEST_EFFORT &&
	       ppe_prio_traffic(ppe_dscps[i].prio, s->conf.ds3) !=
	       PPE_TRAFFIC_BEST_EFFORT;
}

/* Keep the rules for marks and drops to a class, or to PPE_CLASS_ANY. */
static void ppe_shape_only(struct ppe_shape *sh, enum ppe_shape_dir dir, u8 only)
{
	const struct ppe_shaper *down = &sh->way[PPE_SHAPE_DOWN];
	const struct ppe_shaper *up = &sh->way[PPE_SHAPE_UP];
	struct ppe_shaper *s = &sh->way[dir];
	struct ppe_acl_match m[PPE_ONLY_DSCPS];
	struct ppe_acl_scope scope;
	u8 was = s->only;
	unsigned int i;

	if (s->conf.classes == 1)
		only = PPE_CLASS_ANY;
	if (was == only)
		return;

	/* A rule still made for a client of the old class would mark the new one. */
	for (i = 0; i < s->slots; i++)
		ppe_shape_slot(sh, dir, i, NULL);
	s->only = only;
	if (dir == PPE_SHAPE_UP)
		WRITE_ONCE(sh->air.prios, ppe_shape_prios(s, only));

	for (i = 0; i < ARRAY_SIZE(ppe_only); i++) {
		if (!ppe_only_is(i, s, was) && !ppe_only_is(i, s, only))
			continue;
		ppe_shape_scope(sh, ppe_only_is(i, down, down->only),
				ppe_only_is(i, up, up->only),
				PPE_RULE_PRIO_CLASS, &scope);
		ppe_shape_not(i, m);
		ppe_acl_rematch(sh->ppe, ppe_shape_only_rule(sh, i), &scope, m);
	}
	if (was != PPE_CLASS_BEST_EFFORT && only != PPE_CLASS_BEST_EFFORT)
		return;

	for (i = 0; i < ARRAY_SIZE(ppe_dscps); i++) {
		ppe_shape_scope(sh, ppe_shape_but(down, i), ppe_shape_but(up, i),
				PPE_RULE_PRIO_CLASS, &scope);
		m[0] = ppe_shape_dscp(i, false);
		ppe_acl_rematch(sh->ppe, sh->rules + PPE_RULE_BUT + i, &scope, m);
	}
}

static void ppe_shape_drop_who(struct ppe_shape *sh, enum ppe_shape_dir dir,
			       const struct ppe_client *c)
{
	struct ppe_acl_scope scope;
	struct ppe_acl_match m;

	if (dir == PPE_SHAPE_DOWN) {
		ppe_shape_scope(sh, true, false, PPE_RULE_PRIO_DROP, &scope);
		ppe_shape_mac(&m, PPE_ACL_DST_MAC, false, c ? c->mac : NULL);
		ppe_acl_rematch(sh->ppe, sh->rules + PPE_RULE_DROP_DOWN + 1,
				&scope, &m);
		return;
	}

	ppe_shape_scope(sh, false, true, PPE_RULE_PRIO_DROP, &scope);
	ppe_shape_mac(&m, PPE_ACL_DST_MAC, false, c ? c->router : NULL);
	ppe_acl_rematch(sh->ppe, sh->rules + PPE_RULE_DROP_UP + 2, &scope, &m);
	ppe_shape_mac(&m, PPE_ACL_SRC_MAC, false, c ? c->mac : NULL);
	ppe_acl_rematch(sh->ppe, sh->rules + PPE_RULE_DROP_UP + 1, &scope, &m);
	ppe_acl_rematch(sh->ppe, sh->rules + PPE_RULE_DROP_UP + 3, &scope, &m);
	ppe_air_name(&sh->air.drop, c);
}

static u32 ppe_shape_drop_hits(const struct ppe_shape *sh,
			       enum ppe_shape_dir dir)
{
	if (dir == PPE_SHAPE_DOWN)
		return ppe_acl_hits(sh->ppe, sh->rules + PPE_RULE_DROP_DOWN);

	return ppe_acl_hits(sh->ppe, sh->rules + PPE_RULE_DROP_UP) +
	       atomic_read(&sh->air.dropped);
}

/*
 * Drop the client's next long packet of a class, if one comes at once. Return how
 * many it were: those right behind it may be faster than the rule goes.
 */
static u32 ppe_shape_drop(struct ppe_shape *sh, enum ppe_shape_dir dir,
			  const struct ppe_client *c, u8 class)
{
	u32 was = ppe_shape_drop_hits(sh, dir), now;

	ppe_shape_only(sh, dir, class);
	ppe_shape_drop_who(sh, dir, c);
	read_poll_timeout_atomic(ppe_shape_drop_hits, now, now != was, 1,
				 PPE_DROP_WAIT, false, sh, dir);
	ppe_shape_drop_who(sh, dir, NULL);

	return ppe_shape_drop_hits(sh, dir) - was;
}

/* Packets marked of a class or of any */
static u32 ppe_shape_mark_hits(struct ppe_shape *sh, enum ppe_shape_dir dir,
			       u8 class)
{
	unsigned long prios = ppe_shape_prios(&sh->way[dir], class) &
			      PPE_SHAPE_PRIOS;
	unsigned int i;
	u32 hits = 0;

	for_each_set_bit(i, &prios, PPE_PRIOS_USED) {
		hits += ppe_acl_metered(sh->ppe, ppe_shape_meter(sh, dir, i),
					PPE_METER_GREEN);
		if (dir == PPE_SHAPE_UP)
			hits += atomic_read(&sh->air.marked[i]);
	}

	return hits;
}

/* Where only one class is told apart, its packets have any DSCP. */
static u32 ppe_shape_mark_seen(struct ppe_shape *sh, enum ppe_shape_dir dir,
			       u8 class)
{
	if (sh->way[dir].conf.classes == 1)
		class = PPE_CLASS_ANY;

	return ppe_shape_mark_hits(sh, dir, class);
}

/* Mark the client's next packet of a class, if one comes at once. */
static bool ppe_shape_mark(struct ppe_shape *sh, enum ppe_shape_dir dir,
			   unsigned int slot, const struct ppe_client *c,
			   u8 class)
{
	u32 was = ppe_shape_mark_seen(sh, dir, class), now;
	int ret;

	ppe_shape_only(sh, dir, class);
	ppe_shape_slot(sh, dir, slot, c);
	ret = read_poll_timeout_atomic(ppe_shape_mark_seen, now, now != was, 1,
				       PPE_DROP_WAIT, false, sh, dir, class);
	if (!ret)
		ppe_shape_slot(sh, dir, slot, NULL);

	return !ret;
}

/* The law */

static u64 ppe_codel_later(u64 t, u64 interval, u32 count)
{
	return t + div_u64(interval << 8, int_sqrt((unsigned long)count << 16));
}

/* Is it time to tell the senders that the delay is too long? */
bool ppe_codel(struct ppe_codel *c, u64 now, u64 delay, u64 target,
	       u64 interval)
{
	u32 more;

	if (delay < target) {
		c->above = 0;
		c->on = false;
		return false;
	}
	if (!c->above) {
		c->above = now + interval;
		return false;
	}
	if (now < c->above)
		return false;

	if (c->on) {
		if (now < c->next)
			return false;
		c->count++;
		c->next = ppe_codel_later(c->next, interval, c->count);
		return true;
	}

	c->on = true;
	more = c->count - c->last;
	/* It begins again soon after the last time, and goes on from there. */
	c->count = more > 1 && now < c->next + 16 * interval ? more : 1;
	c->last = c->count;
	c->next = ppe_codel_later(now, interval, c->count);

	return true;
}
EXPORT_SYMBOL_IF_KUNIT(ppe_codel);

/* With classes one of the sparse queues is for frames whose DSCP names it. */
static unsigned int ppe_shaper_first(const struct ppe_shaper *s)
{
	return s->conf.classes > 1 ? 1 : PPE_LANES_SPARSE;
}

/*
 * A flow that has just begun is a sparse one. If it fills their queue, it is not
 * left there until the next time that the flows are looked at.
 */
static void ppe_shape_urge(struct ppe_shape *sh, const struct ppe_shaper *s,
			   const struct ppe_shape_set *set, u64 now)
{
	unsigned int i, n = 0;

	if (now - sh->urged < PPE_URGE_TIME * NSEC_PER_MSEC)
		return;
	for (i = 0; i < ppe_shaper_first(s); i++)
		n = max(n, ppe_queue_depth(sh->ppe, set->q.first + i));
	if (n <= PPE_URGE)
		return;
	sh->urged = now;
	ppe_flow_urge(sh->ppe);
}

/**
 * struct ppe_look - a look at the queues of a direction
 * @now: when, in ns
 * @interval: time that senders have to react, in ns
 * @target: delay from which on packets are marked, in ns
 * @limit: the same for those that are dropped
 * @room: how long the memory takes to be sent if it is full, in ns
 * @waiting: clients of which packets wait, by class
 * @free: neither best effort nor video wait
 * @ecn: there are packets that can be marked
 * @plain: there are some that cannot
 * @marked: it was waited for one to mark
 * @dropped: it was waited for one to drop
 * @who: clients whose packets are marked until the next look
 * @n: how many they are
 * @only: class of those packets and of the one to drop
 */
struct ppe_look {
	u64 now;
	u64 interval;
	u64 target;
	u64 limit;
	u64 room;
	u8 waiting[PPE_SHAPE_CLASSES];
	bool free;
	bool ecn;
	bool plain;
	bool marked;
	bool dropped;
	const struct ppe_client *who[PPE_SLOTS_DOWN];
	unsigned int n;
	u8 only;
};

/*
 * The weight of a queue goes by those that had a packet, on average. A queue starts
 * its turn anew when that is written, so small changes are left out.
 */
static void ppe_tin_weigh(struct ppe_shape *sh, struct ppe_shape_set *set,
			  unsigned int class)
{
	struct ppe_tin *tin = &set->tins[class];
	u16 weight = PPE_TURN / tin->turn;

	if (tin->busy)
		weight = max(weight, PPE_TURN * tin->looks / tin->busy);
	tin->looks = 0;
	tin->busy = 0;
	if (abs(weight - tin->weight) <= tin->weight / 8)
		return;
	tin->weight = weight;
	ppe_qset_weigh(sh->ppe, &set->q, class, weight);
}

/* Does the host still send what it had when a flow began? */
static void ppe_shape_host_look(struct ppe_shape *sh, struct ppe_shaper *s)
{
	bool waits = false;
	unsigned int i;
	u16 q;

	for (i = 0; i < s->conf.classes; i++) {
		q = ppe_qset_first(&s->sets[0].q, i);
		if (ppe_queue_depth(sh->ppe, q) &&
		    (s32)(s->until[i] - ppe_queue_sent(sh->ppe, q)) > 0)
			waits = true;
	}
	s->first = waits ? PPE_HOST_LOOKS : s->first - 1;
}

/*
 * The queue of the host goes before all others, but for no more than what one of so
 * many that wait gets of the line.
 */
static void ppe_shape_host_rate(struct ppe_shape *sh, struct ppe_shaper *s,
				u8 parts)
{
	unsigned int i;
	u64 rate;

	if (parts == s->parts)
		return;
	s->parts = parts;
	s->parted = ktime_get_ns();
	for (i = 0; i < s->conf.classes; i++) {
		rate = parts == 1 ? 2 * s->conf.rate :
		       div_u64(s->conf.rate, i == PPE_CLASS_BULK ?
					     PPE_PART_BULK : parts);
		ppe_qset_lead_rate(sh->ppe, &s->sets[0].q, i, rate,
				   2 * PPE_LOOP_BUF_SIZE);
	}
}

/*
 * Look at the queues of a set. Those of a class that wait share its weight, which
 * is written if @weigh is set.
 *
 * @l counts the classes in which something waits.
 */
static void ppe_shape_look(struct ppe_shape *sh, struct ppe_shaper *s,
			   struct ppe_shape_set *set, bool weigh,
			   struct ppe_look *l)
{
	unsigned int c, i, n, busy;
	u64 now = l->now;
	u8 turn;

	ppe_shape_urge(sh, s, set, now);

	for (c = 0; c < s->conf.classes; c++) {
		struct ppe_tin *tin = &set->tins[c];

		tin->waiting = 0;
		tin->grew = 0;
		busy = 0;
		for (i = 0; i < s->lanes; i++) {
			n = ppe_queue_depth(sh->ppe,
					    ppe_qset_first(&set->q, c) + i);
			if (n > PPE_FEW)
				tin->seen |= BIT(i);
			if (n > tin->depth[i])
				tin->grew |= BIT(i);
			tin->depth[i] = n;
			tin->waiting += n;
			busy += n > 0;
		}
		tin->looks += busy > 0;
		tin->busy += busy;
		if (tin->waiting > PPE_FEW)
			l->waiting[c]++;

		turn = max(hweight8(tin->seen), 1);
		if (weigh)
			tin->seen = 0;
		else if (turn < tin->turn ||
			 now - set->shared < PPE_TURN_SOON * NSEC_PER_MSEC)
			continue;
		if (!weigh) {
			if (turn == tin->turn)
				continue;
			tin->busy = 0;
			set->shared = now;
		}
		tin->turn = turn;
		ppe_tin_weigh(sh, set, c);
	}

	/* What waits in the first ones is of flows that begin. */
	for (i = 0; i < ppe_shaper_first(s); i++)
		set->tins[PPE_CLASS_BEST_EFFORT].waiting +=
			ppe_queue_depth(sh->ppe, set->q.first + i);
	for (n = 0; i < PPE_LANES_SPARSE; i++)
		n += ppe_queue_depth(sh->ppe, set->q.first + i);
	set->tins[PPE_CLASS_SPARSE].waiting = n;
}

static u64 ppe_shape_buffers_time(const struct ppe_shaper *s,
				  unsigned int buffers)
{
	return div64_u64((u64)buffers * PPE_BUF_SIZE * BITS_PER_BYTE *
			 NSEC_PER_SEC, s->conf.rate);
}

/* How long it takes to send so many buffers of a client's class, in ns */
static u64 ppe_shape_time(const struct ppe_shaper *s, const struct ppe_look *l,
			  u8 class, unsigned int buffers)
{
	unsigned int parts;

	switch (class) {
	case PPE_CLASS_SPARSE:
		parts = l->free ? 1 : PPE_PART_SPARSE;
		break;
	case PPE_CLASS_BULK:
		parts = l->free ? l->waiting[class] : PPE_PART_BULK;
		break;
	default:
		parts = l->waiting[PPE_CLASS_BEST_EFFORT] +
			l->waiting[PPE_CLASS_VIDEO];
	}

	return ppe_shape_buffers_time(s, buffers * max(parts, 1));
}

/*
 * Has a long packet of a kind been seen lately? One that is not for a client in a
 * slot and could be marked meets one of the rules that exempt it.
 */
static bool ppe_shape_seen(struct ppe_shape *sh, enum ppe_shape_dir dir,
			   bool plain, u64 now)
{
	struct ppe_kind *k = &sh->way[dir].kind[plain];
	bool down = dir == PPE_SHAPE_DOWN;
	unsigned int rule;
	u32 hits, marked;

	rule = plain ? (down ? PPE_RULE_PLAIN_DOWN : PPE_RULE_PLAIN_UP) :
		       (down ? PPE_RULE_NOT_DOWN : PPE_RULE_NOT_UP);
	hits = ppe_acl_hits(sh->ppe, sh->rules + rule);
	if (!plain && !down)
		hits += ppe_acl_hits(sh->ppe, sh->rules + PPE_RULE_NOT_ROUTER);
	if (!down)
		hits += atomic_read(plain ? &sh->air.long_plain :
					    &sh->air.long_ecn);
	/* Those that are marked do not hit that. */
	marked = plain ? 0 : ppe_shape_mark_hits(sh, dir, PPE_CLASS_ANY);
	if (hits != k->hits || marked != k->marked)
		k->at = now;
	k->hits = hits;
	k->marked = marked;

	return now - k->at < PPE_KIND_TIME * NSEC_PER_MSEC;
}

/*
 * Have the client's packets of a class marked until the next look. Those of others
 * that are armed are of the same class.
 */
static void ppe_look_mark(struct ppe_look *l, const struct ppe_client *c,
			  u8 class)
{
	l->only = class;
	l->who[l->n++] = c;
}

/* Has a packet been marked for it? If not, one is to be, now or until the next look. */
static void ppe_tin_mark(struct ppe_shape *sh, enum ppe_shape_dir dir,
			 const struct ppe_client *c, struct ppe_tin *tin,
			 u8 class, bool slow, struct ppe_look *l)
{
	u32 hits = ppe_shape_mark_seen(sh, dir, class);

	if (tin->armed && hits != tin->hits) {
		tin->to_mark = false;
		return;
	}
	if (!tin->armed) {
		if (!slow && l->marked)
			return;
		sh->way[dir].sum.told[class]++;
		tin->hits = hits;
		if (!slow) {
			l->marked = true;
			if (ppe_shape_mark(sh, dir, l->n, c, class)) {
				tin->to_mark = false;
				return;
			}
		}
		tin->armed = true;
	}
	ppe_look_mark(l, c, class);
}

/* The same for one to drop. Only one client's can be at a time. */
static void ppe_tin_drop(struct ppe_shape *sh, enum ppe_shape_dir dir,
			 const struct ppe_client *c, struct ppe_tin *tin,
			 u8 class, bool slow, struct ppe_look *l)
{
	struct ppe_shaper *s = &sh->way[dir];
	u32 n;

	l->dropped = true;
	if (slow) {
		s->dropping = tin;
		s->drop_class = class;
		s->drop_hits = ppe_shape_drop_hits(sh, dir);
		l->only = class;
		ppe_shape_only(sh, dir, class);
		ppe_shape_drop_who(sh, dir, c);
		return;
	}

	n = ppe_shape_drop(sh, dir, c, class);
	if (n)
		tin->to_drop = false;
	s->sum.drops[class] += n;
}

/*
 * Has the rule that was left to drop a packet found one? It goes then, or when its
 * time is up. Return whether it stays.
 */
static bool ppe_shape_dropping(struct ppe_shape *sh, enum ppe_shape_dir dir,
			       bool over)
{
	struct ppe_shaper *s = &sh->way[dir];

	if (!s->dropping)
		return false;
	if (!over && ppe_shape_drop_hits(sh, dir) == s->drop_hits)
		return true;

	ppe_shape_drop_who(sh, dir, NULL);
	s->drop_hits = ppe_shape_drop_hits(sh, dir) - s->drop_hits;
	if (s->drop_hits)
		s->dropping->to_drop = false;
	s->sum.drops[s->drop_class] += s->drop_hits;
	s->dropping = NULL;

	return false;
}

/*
 * Flows that one of them is told for. Each packet that is marked is of one, where
 * cake looks at each flow for itself.
 */
static unsigned int ppe_tin_flows(const struct ppe_tin *tin,
				  const struct ppe_client *c,
				  enum ppe_shape_dir dir)
{
	unsigned int n = max(tin->turn, 1);

	return clamp(c ? c->way[dir].bulk : n, n, PPE_FLOWS_TOLD);
}

/*
 * A flow that begins sends twice as much with every round trip until it is told, and
 * the memory is full before a law would do it. When packets begin to wait, all are
 * marked once, for that long that each such flow has some among them.
 */
static bool ppe_tin_begins(struct ppe_tin *tin, const struct ppe_client *c,
			   enum ppe_shape_dir dir, const struct ppe_look *l,
			   bool waits)
{
	u64 began = READ_ONCE(c->way[dir].began);
	unsigned int i;
	u8 lanes = 0;

	if (tin->begun == began || l->now - began > PPE_BEGIN_TIME * NSEC_PER_MSEC)
		return false;
	if (tin->first < began) {
		if (!waits)
			return false;
		tin->first = l->now;
		tin->told = 0;
		return true;
	}
	/* What has come since the last look was marked. */
	tin->told |= tin->grew;
	for (i = 0; i < PPE_LANES; i++)
		if (READ_ONCE(c->way[dir].lane[i]))
			lanes |= BIT(i);
	if ((lanes & ~tin->told) && l->now - tin->first < PPE_BEGIN_TELL * NSEC_PER_MSEC)
		return true;
	tin->begun = began;

	return false;
}

/* If a client's packets of a class wait for too long, their senders are told. */
static void ppe_tin_tell(struct ppe_shape *sh, enum ppe_shape_dir dir,
			 struct ppe_shape_set *set, u8 class, struct ppe_look *l)
{
	u64 delay = 0, target = l->target, limit = l->limit, packet;
	struct ppe_tin *tin = &set->tins[class];
	struct ppe_shaper *s = &sh->way[dir];
	unsigned int flows = ppe_tin_flows(tin, set->client, dir);
	u64 interval = div_u64(l->interval, flows);
	bool slow = false;
	u64 early;

	if (tin->waiting > PPE_FEW) {
		delay = ppe_shape_time(s, l, class, tin->waiting);
		packet = ppe_shape_time(s, l, class, PPE_FEW);
		slow = packet > PPE_TICK_BUSY * NSEC_PER_USEC;
		/* Two packets may wait, however little of the line it gets. */
		target = max(target, 2 * packet);
		limit = max(limit, 2 * packet);
	}
	tin->delay += (delay >> 8) - (tin->delay >> 8);
	s->peak[class] = max(s->peak[class], delay);

	/* Who is not there to be told has not been told. */
	if (ppe_codel(&tin->mark, l->now, l->ecn ? delay : 0, target,
		      interval))
		tin->to_mark = true;
	if (!l->ecn || delay < target)
		tin->to_mark = false;
	if (ppe_codel(&tin->drop, l->now, delay, limit, interval))
		tin->to_drop = true;
	if (!l->plain || delay < limit)
		tin->to_drop = false;

	early = div_u64(l->room, clamp(flows, PPE_BEGIN_PARTS,
				       PPE_BEGIN_PARTS_MAX));
	/* The rules know one class at a time. Another one is first the next time. */
	if (set->client && (l->only == PPE_CLASS_ANY || l->only == class)) {
		if (l->n < s->slots && l->ecn &&
		    (delay > min(PPE_HARD(target), l->room / 2) ||
		     ppe_tin_begins(tin, set->client, dir, l,
				    delay > min(target, early)))) {
			s->sum.told[class]++;
			tin->to_mark = false;
			ppe_look_mark(l, set->client, class);
		} else if (l->n < s->slots && tin->to_mark) {
			ppe_tin_mark(sh, dir, set->client, tin, class, slow, l);
		}
		if (tin->to_drop && !l->dropped)
			ppe_tin_drop(sh, dir, set->client, tin, class, slow, l);
	}
	if (!tin->to_mark)
		tin->armed = false;
}

/* Returns whether something waits. */
static bool ppe_shaper_tick(struct ppe_shape *sh, enum ppe_shape_dir dir,
			    u64 now)
{
	struct ppe_shaper *s = &sh->way[dir];
	u64 target = (u64)s->conf.target * NSEC_PER_USEC;
	struct ppe_look l = {
		.now = now,
		.interval = (u64)s->conf.interval * NSEC_PER_USEC,
		/* On a fast line the memory is full before that long. */
		.target = min(target, s->room / 3),
		.limit = min(target, s->room / 3 * 2),
		.only = PPE_CLASS_ANY,
	};
	unsigned int all = s->conf.classes > 1 ?
			   PPE_SETS * (PPE_CLASS_SPARSE + 1) : PPE_SETS;
	unsigned int i, n, told, turn = s->turn;
	bool busy, weigh;
	u8 class;

	ppe_shape_dropping(sh, dir, true);
	s->depth = ppe_group_depth(sh->ppe, ppe_shape_group[dir]);
	busy = s->depth > PPE_FEW;
	for (class = 0; class <= PPE_CLASS_SPARSE; class++)
		s->peak[class] -= s->peak[class] >> 12;
	if (!busy && s->quiet)
		return false;
	s->quiet = !busy;

	weigh = now - s->weighed >= PPE_TURN_TIME * NSEC_PER_MSEC;
	if (weigh)
		s->weighed = now;
	for (i = 0; i < PPE_SETS; i++)
		if (!i || s->sets[i].client)
			ppe_shape_look(sh, s, &s->sets[i], weigh, &l);
	if (l.waiting[PPE_CLASS_BEST_EFFORT] || l.waiting[PPE_CLASS_VIDEO])
		s->shared = now;
	if (s->first)
		ppe_shape_host_look(sh, s);
	if (dir == PPE_SHAPE_UP && !s->first &&
	    now - s->parted > PPE_TURN_SOON * NSEC_PER_MSEC)
		ppe_shape_host_rate(sh, s,
				    max(l.waiting[PPE_CLASS_BEST_EFFORT] +
					l.waiting[PPE_CLASS_VIDEO], 1));
	l.room = ppe_shape_buffers_time(s, s->limit);
	l.free = now - s->shared > PPE_FREE_TIME * NSEC_PER_MSEC;

	l.ecn = ppe_shape_seen(sh, dir, false, now);
	l.plain = ppe_shape_seen(sh, dir, true, now);

	/* If there are too many, the next look begins behind the last one told. */
	for (n = 0; n < all; n++) {
		struct ppe_shape_set *set;

		i = (turn + n) % all;
		set = &s->sets[i % PPE_SETS];
		if (set != s->sets && !set->client)
			continue;
		told = l.n + l.marked + l.dropped;
		ppe_tin_tell(sh, dir, set, i / PPE_SETS, &l);
		if (l.n + l.marked + l.dropped != told)
			s->turn = (i + 1) % all;
	}

	ppe_shape_only(sh, dir, l.only);
	for (i = 0; i < s->slots; i++)
		ppe_shape_slot(sh, dir, i, l.who[i]);

	return busy;
}

static unsigned int ppe_shape_memory(const struct ppe_shape *sh)
{
	return sh->ppe->soc->buffers - PPE_GROUP_RESERVE;
}

/* A flow that begins sends more than the line takes, until it is told. */
static void ppe_shape_lend(struct ppe_shape *sh, enum ppe_shape_dir dir)
{
	unsigned int all = ppe_shape_memory(sh);
	struct ppe_shaper *s = &sh->way[dir];
	int n = all;

	if (sh->way[!dir].on)
		n = max(n - sh->way[!dir].depth - PPE_GROUP_MARGIN, s->share);
	if (abs(n - s->limit) < PPE_GROUP_STEP)
		return;
	s->limit = n;
	ppe_group_limit(sh->ppe, ppe_shape_group[dir], n);
}

/* Between two ticks it is only seen to it that no more than one packet is dropped. */
static bool ppe_shape_between(struct ppe_shape *sh, struct hrtimer *t, u64 now)
{
	unsigned int dir;
	u64 left;

	if (now >= sh->due)
		return false;

	left = sh->due - now;
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
		if (ppe_shape_dropping(sh, dir, false))
			left = min(left, PPE_TICK_DROP * NSEC_PER_USEC);
	hrtimer_forward_now(t, ns_to_ktime(left));

	return true;
}

static enum hrtimer_restart ppe_shape_tick(struct hrtimer *t)
{
	struct ppe_shape *sh = container_of(t, struct ppe_shape, tick);
	unsigned int us, dir, turned = 0;
	bool busy = false;
	u64 now;

	guard(spinlock)(&sh->lock);

	now = ktime_get_ns();
	if (ppe_shape_between(sh, t, now))
		return HRTIMER_RESTART;

	sh->ticks++;
	if (sh->way[PPE_SHAPE_DOWN].on) {
		turned = ppe_loop_turn(sh->ppe);
		busy |= ppe_shaper_tick(sh, PPE_SHAPE_DOWN, now);
	}
	if (sh->way[PPE_SHAPE_UP].on)
		busy |= ppe_shaper_tick(sh, PPE_SHAPE_UP, now);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
		if (sh->way[dir].on)
			ppe_shape_lend(sh, dir);

	sh->idle = busy || turned ? 0 : sh->idle + 1;
	us = busy ? PPE_TICK_BUSY :
	     sh->idle < USEC_PER_SEC / PPE_TICK_IDLE ? PPE_TICK_IDLE :
	     PPE_TICK_SLEEP;
	sh->due = now + us * NSEC_PER_USEC;
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
		if (sh->way[dir].dropping)
			us = PPE_TICK_DROP;
	hrtimer_forward_now(t, us_to_ktime(us));

	return HRTIMER_RESTART;
}

/*
 * The core of the other timer may be busy with something else. Marks must not
 * stay on for that time, and the loop has to be turned.
 */
static enum hrtimer_restart ppe_shape_watch(struct hrtimer *t)
{
	struct ppe_shape *sh = container_of(t, struct ppe_shape, watch);
	unsigned int dir, i;

	guard(spinlock)(&sh->lock);

	if (sh->ticks == sh->seen) {
		if (sh->way[PPE_SHAPE_DOWN].on)
			ppe_loop_turn(sh->ppe);
		for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
			if (!sh->way[dir].on)
				continue;
			ppe_shape_dropping(sh, dir, true);
			for (i = 0; i < sh->way[dir].slots; i++)
				ppe_shape_slot(sh, dir, i, NULL);
		}
	}
	sh->seen = sh->ticks;
	hrtimer_forward_now(t, ms_to_ktime(PPE_WATCH));

	return HRTIMER_RESTART;
}

static void ppe_shape_tick_start(void *data)
{
	struct ppe_shape *sh = data;

	hrtimer_start(&sh->tick, ms_to_ktime(1), HRTIMER_MODE_REL_PINNED_SOFT);
}

static void ppe_shape_watch_start(void *data)
{
	struct ppe_shape *sh = data;

	hrtimer_start(&sh->watch, ms_to_ktime(PPE_WATCH),
		      HRTIMER_MODE_REL_PINNED_SOFT);
}

/* Rates */

/*
 * Bytes by which a packet is longer on the line than the frame with its checksum
 * in which it passes the shaper. The loop's frames have a tag and no PPPoE header.
 */
static int ppe_shape_extra(const struct ppe_shape *sh, enum ppe_shape_dir dir)
{
	int over = sh->way[dir].conf.overhead - ETH_FCS_LEN;

	return dir == PPE_SHAPE_DOWN ? over + sh->inner - PPE_LOOP_HLEN :
				       over - sh->l2;
}

/*
 * A shaper can count some bytes more for every frame. There is one number for
 * all. It is right for the way up if that is shaped.
 */
static int ppe_shape_more(const struct ppe_shape *sh)
{
	return clamp(ppe_shape_extra(sh, sh->way[PPE_SHAPE_UP].on ?
				     PPE_SHAPE_UP : PPE_SHAPE_DOWN),
		     0, PPE_IPG_PRE_MAX);
}

static void ppe_shape_frame_apply(struct ppe_shape *sh)
{
	ppe_reg_set(sh->ppe, PPE_TBL_IPG_PRE_LEN, 0, ppe_shape_more(sh));
}

static int ppe_shaper_rate(struct ppe_shape *sh, enum ppe_shape_dir dir,
			   u64 bps)
{
	/* What comes in an eighth of a millisecond, or two frames */
	u32 burst = max_t(u64, div_u64(bps, 8 * 8000), 2 * PPE_LOOP_BUF_SIZE);
	struct ppe_shaper *s = &sh->way[dir];

	s->bps = bps;

	return dir == PPE_SHAPE_DOWN ?
	       ppe_qnode_rate(sh->ppe, &s->at, bps, burst) :
	       ppe_port_rate(sh->ppe, s->conf.port, bps, burst);
}

/* Frames and bytes that the loop has sent */
static void ppe_loop_count(struct ppe *ppe, u32 *frames, u64 *bytes)
{
	*frames = ppe_rd(ppe, EDMA_TX_CNT(PPE_LOOP_RING));
	*bytes = ppe_rd(ppe, EDMA_TX_CNT(PPE_LOOP_RING) + 4) |
		 (u64)ppe_rd(ppe, EDMA_TX_CNT(PPE_LOOP_RING) + 8) << 32;
}

/*
 * Bytes on the line of what the queues of the way down dropped since the last call.
 * They count a frame as it came in, without its checksum.
 */
static u64 ppe_shape_lost(struct ppe_shape *sh)
{
	struct ppe_shaper *s = &sh->way[PPE_SHAPE_DOWN];
	u32 frames = 0, n;
	u64 bytes = 0, sum;
	unsigned int i;

	for (i = 0; i < PPE_SETS; i++)
		frames += ppe_qset_drops(sh->ppe, &s->sets[i].q, &bytes);
	n = frames - sh->lost_frames;
	sum = (bytes - sh->lost_bytes) & PPE_FLOW_CNT_BYTES;
	sh->lost_frames = frames;
	sh->lost_bytes = bytes;

	return max_t(s64, sum + (s64)n * (s->conf.overhead - sh->l2), 0);
}

/*
 * Not everything that the uplink receives goes through the loop. The rest is
 * taken off the loop's rate, or both would be more than the line takes. What the
 * queues in front of the loop dropped or still have is not part of it. The line had to
 * carry what was dropped, and cake counts that if it is told to, for up to a third.
 */
static void ppe_shape_correct(struct ppe_shape *sh, u64 now)
{
	struct ppe_shaper *s = &sh->way[PPE_SHAPE_DOWN];
	int more = ppe_shape_extra(sh, PPE_SHAPE_DOWN);
	u64 rx_frames, rx_bytes, loop_bytes, lost = 0, bps;
	u64 last = sh->corrected;
	u32 loop_frames, waiting;
	s64 all, loop, others;

	ppe_mib_rx(netdev_priv(sh->ppe->ports[s->conf.port]), &rx_frames,
		   &rx_bytes);
	ppe_loop_count(sh->ppe, &loop_frames, &loop_bytes);
	waiting = ppe_group_depth(sh->ppe, PPE_GROUP_DOWN);

	all = rx_bytes - sh->rx_bytes +
	      (s64)(rx_frames - sh->rx_frames) *
	      (s->conf.overhead - sh->l2 - ETH_FCS_LEN);
	loop = loop_bytes - sh->loop_bytes +
	       (s64)(u32)(loop_frames - sh->loop_frames) *
	       (more + ETH_FCS_LEN);
	others = all - loop -
		 ((s64)waiting - sh->waiting) * PPE_BUF_SIZE;
	if (loop_frames != sh->loop_frames)
		sh->frame = div_u64(max(loop, 1), loop_frames - sh->loop_frames);

	sh->rx_frames = rx_frames;
	sh->rx_bytes = rx_bytes;
	sh->loop_frames = loop_frames;
	sh->loop_bytes = loop_bytes;
	sh->waiting = waiting;
	sh->corrected = now;
	if (!last) {
		ppe_shape_lost(sh);
		sh->others = 0;
		sh->lost = 0;
		sh->frame = 0;
		return;
	}

	others = mul_u64_u64_div_u64(max(others, 0), BITS_PER_BYTE * NSEC_PER_SEC,
				     now - last);
	/* There are hundreds of drop counters, read only if it makes a difference. */
	if (others > s->bps >> 7) {
		lost = mul_u64_u64_div_u64(ppe_shape_lost(sh),
					   BITS_PER_BYTE * NSEC_PER_SEC,
					   now - last);
		lost = min_t(u64, others, lost);
		others -= lost;
	}
	if (!sh->others)
		sh->others = others;
	sh->others = (sh->others * 3 + others) / 4;
	if (!sh->lost)
		sh->lost = lost;
	sh->lost = (sh->lost * 3 + lost) / 4;

	bps = s->conf.rate - min(sh->others, s->conf.rate * 9 / 10);
	if (s->conf.ingress)
		bps -= min(sh->lost, bps / 3);
	more -= ppe_shape_more(sh);
	if (sh->frame)
		bps = div_s64((s64)bps * ((s64)sh->frame - more), sh->frame);
	/* A small difference is not worth a new bucket. */
	if (abs_diff(bps, s->bps) > s->bps >> 7)
		ppe_shaper_rate(sh, PPE_SHAPE_DOWN, bps);
}

/* Clients */

/* Take back what a client has, for good or for another one. */
static void ppe_client_leave(struct ppe_shape *sh, struct ppe_client *c,
			     enum ppe_shape_dir dir)
{
	struct ppe_shaper *s = &sh->way[dir];
	unsigned int i, j;

	guard(spinlock_bh)(&sh->lock);

	for (i = 0; i < PPE_SETS; i++) {
		if (s->sets[i].client != c)
			continue;
		s->sets[i].client = NULL;
		ppe_shape_dropping(sh, dir, true);
		for (j = 0; j <= PPE_CLASS_SPARSE; j++)
			s->sets[i].tins[j] = (struct ppe_tin) {
				.turn = s->sets[i].tins[j].turn,
				.weight = s->sets[i].tins[j].weight,
			};
	}
	for (i = 0; i < s->slots; i++)
		if (s->slot[i] == c)
			ppe_shape_slot(sh, dir, i, NULL);
	c->way[dir].set = 0;
}

/*
 * A client with a flow that is not sparse takes a set that is free, or that of
 * the client which has had no such flow for the longest time. The flows of both
 * go to their new queues when they are looked at next.
 */
static void ppe_client_take(struct ppe_shape *sh, struct ppe_client *c,
			    enum ppe_shape_dir dir)
{
	struct ppe_shaper *s = &sh->way[dir];
	struct ppe_client *was;
	unsigned int i, best = 0;

	for (i = 1; i < PPE_SETS; i++) {
		was = s->sets[i].client;
		if (!was) {
			best = i;
			break;
		}
		if (was->way[dir].bulk)
			continue;
		if (!best || time_before(was->way[dir].idle,
					 s->sets[best].client->way[dir].idle))
			best = i;
	}
	if (!best)
		return;
	if (s->sets[best].client)
		ppe_client_leave(sh, s->sets[best].client, dir);
	ppe_client_leave(sh, c, dir);

	guard(spinlock_bh)(&sh->lock);

	s->sets[best].client = c;
	c->way[dir].set = best;
}

/**
 * ppe_client_get() - find the client of a flow
 * @ppe: the packet engine
 * @mac: its address
 * @router: address of the router that it sends to
 *
 * Return: the client, or NULL without memory. Its flows then use what is shared.
 */
struct ppe_client *ppe_client_get(struct ppe *ppe, const u8 *mac,
				  const u8 *router)
{
	struct ppe_shape *sh = ppe->shape;
	struct ppe_client *c;

	list_for_each_entry(c, &sh->clients, list)
		if (ether_addr_equal(c->mac, mac) &&
		    ether_addr_equal(c->router, router)) {
			c->users++;
			return c;
		}

	c = kzalloc_obj(*c);
	if (!c)
		return NULL;

	ether_addr_copy(c->mac, mac);
	ether_addr_copy(c->router, router);
	c->users = 1;
	c->home = sh->homes++ % PPE_LANES;
	list_add_tail(&c->list, &sh->clients);

	return c;
}

void ppe_client_put(struct ppe *ppe, struct ppe_client *c)
{
	if (--c->users)
		return;

	ppe_client_leave(ppe->shape, c, PPE_SHAPE_DOWN);
	ppe_client_leave(ppe->shape, c, PPE_SHAPE_UP);
	list_del(&c->list);
	kfree(c);
}

/**
 * ppe_client_bulk() - a flow is no longer sparse
 * @ppe: the packet engine
 * @c: its client
 * @dir: the direction
 *
 * Return: the lane with the fewest flows, which is the flow's now.
 */
u8 ppe_client_bulk(struct ppe *ppe, struct ppe_client *c,
		   enum ppe_shape_dir dir)
{
	u16 *lane = c->way[dir].lane;
	unsigned int i, best = 0;

	for (i = 1; i < ppe->shape->way[dir].lanes; i++)
		if (lane[i] < lane[best])
			best = i;
	lane[best]++;
	c->way[dir].bulk++;
	WRITE_ONCE(c->way[dir].began, ktime_get_ns());
	if (!c->way[dir].set)
		ppe_client_take(ppe->shape, c, dir);

	return best;
}

/* A flow is sparse again, or gone. */
void ppe_client_unbulk(struct ppe_client *c, enum ppe_shape_dir dir, u8 lane)
{
	c->way[dir].lane[lane]--;
	c->way[dir].bulk--;
	c->way[dir].idle = jiffies;
}

void ppe_client_moved(struct ppe_client *c, enum ppe_shape_dir dir, u64 bytes)
{
	c->way[dir].bytes += bytes;
}

/* The shared set belongs to many, and the one that fills it is marked. */
static void ppe_shape_share(struct ppe_shape *sh, enum ppe_shape_dir dir)
{
	struct ppe_client *c, *most = NULL;

	list_for_each_entry(c, &sh->clients, list) {
		if (!c->way[dir].set && c->way[dir].bulk)
			ppe_client_take(sh, c, dir);
		if (!c->way[dir].set && c->way[dir].bytes &&
		    (!most || c->way[dir].bytes > most->way[dir].bytes))
			most = c;
	}
	scoped_guard(spinlock_bh, &sh->lock)
		sh->way[dir].sets[0].client = most;
	list_for_each_entry(c, &sh->clients, list)
		c->way[dir].bytes = 0;
}

static void ppe_shape_count(struct ppe_shape *sh, enum ppe_shape_dir dir)
{
	struct ppe_shaper *s = &sh->way[dir];
	unsigned int tags = dir == PPE_SHAPE_DOWN ? 2 * VLAN_HLEN : 0;
	unsigned int n = s->conf.classes > 1 ? PPE_CLASS_SPARSE + 1 : 1;
	unsigned int i, j, class;
	u32 w[PPE_TBL_MAX_WORDS];
	u32 packets, marks;
	u64 bytes;

	for (class = 0; class < n; class++) {
		marks = ppe_shape_mark_seen(sh, dir, class);
		s->sum.marks[class] += marks - s->last_marks[class];
		s->last_marks[class] = marks;
	}
	for (i = 0; i < PPE_SETS; i++) {
		for (j = 0; j < PPE_SET_QUEUES; j++) {
			unsigned int at = i * PPE_SET_QUEUES + j;

			ppe_tbl_read(sh->ppe, PPE_TBL_QUEUE_TX_CNT,
				     s->sets[i].q.first + j, w);
			bytes = (w[1] | (u64)w[2] << 32) & PPE_FLOW_CNT_BYTES;
			class = j < ppe_shaper_first(s) ? PPE_CLASS_BEST_EFFORT :
				j < PPE_LANES_SPARSE ? PPE_CLASS_SPARSE :
				(j - PPE_LANES_SPARSE) / s->lanes;
			packets = w[0] - s->last_packets[at];
			s->sum.packets[class] += packets;
			s->sum.bytes[class] += ((bytes - s->last_bytes[at]) &
						PPE_FLOW_CNT_BYTES) -
					       packets * tags;
			s->last_packets[at] = w[0];
			s->last_bytes[at] = bytes;
		}
	}
}

/**
 * ppe_shape_work() - what does not have to be done in time
 * @ppe: the packet engine
 *
 * It is called ten times a second, after the flows were looked at.
 */
void ppe_shape_work(struct ppe *ppe)
{
	struct ppe_shape *sh = ppe->shape;
	unsigned int dir;

	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		if (!sh->way[dir].on)
			continue;
		ppe_shape_share(sh, dir);
		ppe_shape_count(sh, dir);
	}
	if (sh->way[PPE_SHAPE_DOWN].on)
		ppe_shape_correct(sh, ktime_get_ns());
}

/* Flows */

/**
 * ppe_shape_way() - does a flow pass a shaper?
 * @ppe: the packet engine
 * @in: where its frames arrive
 * @out: where they leave
 *
 * Return: the direction, or PPE_SHAPE_NONE.
 */
enum ppe_shape_dir ppe_shape_way(struct ppe *ppe, const struct ppe_l2_end *in,
				 const struct ppe_l2_end *out)
{
	const struct ppe_shaper *down = &ppe->shape->way[PPE_SHAPE_DOWN];
	const struct ppe_shaper *up = &ppe->shape->way[PPE_SHAPE_UP];

	if (up->open && out->ports == BIT(up->conf.port))
		return PPE_SHAPE_UP;
	if (down->open && in->ports == BIT(down->conf.port) &&
	    out->ports != in->ports)
		return PPE_SHAPE_DOWN;

	return PPE_SHAPE_NONE;
}

/*
 * Let packets out of the loop into a domain, with the number of its VLAN if it has
 * one: whether that leaves with them is up to the port. They come from port 0, but
 * this table takes the port that the preheader names, which is still the uplink.
 */
static int ppe_shape_tag_get(struct ppe_shape *sh, u8 vsi, u16 vid)
{
	const struct ppe_xlt_rule rule = {
		.valid = 1,
		.ports = BIT(PPE_PORT_CPU) | BIT(ppe_shape_uplink(sh)),
		.s_fmt = PPE_FMT_TAGGED,
		.s_vid_en = 1,
		.s_vid = PPE_LOOP_VID,
		.c_fmt = PPE_FMT_TAGGED,
		.c_vid_en = 1,
		.c_vid = vsi,
	};
	const struct ppe_xlt_action action = {
		.vsi_en = 1,
		.vsi = vsi,
		.s_vid_cmd = PPE_XLT_VID_DEL,
		.c_vid_cmd = vid ? PPE_XLT_VID_SET : PPE_XLT_VID_DEL,
		.c_vid = vid,
		.s_dei_en = 1,		/* for PPE_RULE_WIRE and PPE_RULE_AIR */
		.s_dei = 1,
	};
	int i;

	if (sh->tag_users[vsi]++)
		return 0;

	i = ppe_res_get(sh->ppe, PPE_RES_XLT_LOOP, 1, 1, "loop");
	if (i < 0) {
		sh->tag_users[vsi]--;
		return i;
	}
	sh->tag[vsi] = i;
	ppe_entry_set(sh->ppe, XLT_ACTION, i, xlt_action, &action);
	ppe_entry_set(sh->ppe, XLT_RULE, i, xlt_rule, &rule);

	return 0;
}

static void ppe_shape_tag_put(struct ppe_shape *sh, u8 vsi)
{
	if (--sh->tag_users[vsi])
		return;

	ppe_tbl_clear(sh->ppe, PPE_TBL_XLT_RULE, sh->tag[vsi]);
	ppe_res_put(sh->ppe, PPE_RES_XLT_LOOP, sh->tag[vsi], 1);
}

/* In a bridge the switch knows where a client is. Elsewhere it is told. */
static int ppe_client_place(struct ppe *ppe, struct ppe_client *c,
			    const struct ppe_l2_end *out)
{
	const struct ppe_fdb e = {
		.mac = ether_addr_to_u64(c->mac),
		.valid = 1,
		.lookup = 1,
		.vsi = out->vsi,
		.dst = out->dst,
		.dst_type = PPE_DST_PORT,
		.age = PPE_FDB_AGE_STATIC,
	};
	int ret;

	if (!c->placed[out->vsi]) {
		ret = ppe_fdb_add(ppe, &e);
		if (ret)
			return ret;
	}
	c->placed[out->vsi]++;

	return 0;
}

static void ppe_client_unplace(struct ppe *ppe, struct ppe_client *c, u8 vsi)
{
	const struct ppe_client *other;

	if (--c->placed[vsi])
		return;
	/* It has the same address if the router has got another one meanwhile. */
	list_for_each_entry(other, &ppe->shape->clients, list)
		if (other->placed[vsi] && ether_addr_equal(other->mac, c->mac))
			return;
	ppe_fdb_del(ppe, c->mac, vsi);
}

/**
 * ppe_shape_number() - the queue of a flow
 * @ppe: the packet engine
 * @c: its client, or NULL
 * @dir: the direction
 * @sparse: whether it is a sparse flow
 * @lane: its lane. What is shared has one for a client.
 *
 * Return: the port number that stands for it.
 */
u8 ppe_shape_number(struct ppe *ppe, const struct ppe_client *c,
		    enum ppe_shape_dir dir, bool sparse, u8 lane)
{
	const struct ppe_shaper *s = &ppe->shape->way[dir];
	u8 set = c ? c->way[dir].set : 0;

	if (!set && !sparse)
		lane = c ? c->home % s->lanes : 0;

	return s->numbers + set * PPE_SET_QUEUES +
	       (sparse ? 0 : PPE_LANES_SPARSE) + lane;
}

/* Does a port number stand for a queue of the set that belongs to many? */
bool ppe_shape_shared(struct ppe *ppe, enum ppe_shape_dir dir, u8 number)
{
	return number - ppe->shape->way[dir].numbers < PPE_SET_QUEUES;
}

/**
 * ppe_shape_hop() - send a flow into its queue
 * @dir: the direction
 * @number: the port number that stands for the queue
 * @out: where the frames leave in the end
 * @nh: the next hop, as it would be without the shaper
 */
void ppe_shape_hop(enum ppe_shape_dir dir, u8 number,
		   const struct ppe_l2_end *out, struct ppe_nexthop *nh)
{
	nh->port = number;
	if (dir == PPE_SHAPE_UP)
		return;

	nh->s_fmt = 1;
	nh->s_vid = PPE_LOOP_VID;
	nh->c_fmt = 1;
	nh->c_vid = out->vsi;
}

/**
 * ppe_shape_route() - prepare the way of a flow through the shaper
 * @ppe: the packet engine
 * @c: its client, or NULL
 * @dir: the direction
 * @out: where the frames leave in the end
 *
 * Return: 0 or an error, after which nothing has changed.
 */
int ppe_shape_route(struct ppe *ppe, struct ppe_client *c,
		    enum ppe_shape_dir dir, const struct ppe_l2_end *out)
{
	struct ppe_shape *sh = ppe->shape;
	int ret;

	if (dir == PPE_SHAPE_UP)
		return 0;

	/* The second pass needs a domain, and an address to find there. */
	if (!out->vsi || (!out->bridged && !c))
		return -ENOSPC;
	ret = ppe_shape_tag_get(sh, out->vsi, out->vid);
	if (ret)
		return ret;
	if (!out->bridged) {
		ret = ppe_client_place(ppe, c, out);
		if (ret)
			ppe_shape_tag_put(sh, out->vsi);
	}

	return ret;
}

/* The flow goes another way now. */
void ppe_shape_unroute(struct ppe *ppe, struct ppe_client *c,
		       enum ppe_shape_dir dir, const struct ppe_l2_end *out)
{
	if (dir == PPE_SHAPE_UP)
		return;

	if (!out->bridged)
		ppe_client_unplace(ppe, c, out->vsi);
	ppe_shape_tag_put(ppe->shape, out->vsi);
}

/* Priority profile of a flow. With classes a frame's own DSCP decides. */
u8 ppe_shape_profile(struct ppe *ppe, enum ppe_shape_dir dir)
{
	return ppe->shape->way[dir].conf.classes > 1 ?
	       0 : PPE_PROFILE_PRIO(PPE_PRIO_BEST_EFFORT);
}

/* How many queues there are for those that send little */
unsigned int ppe_shape_first(struct ppe *ppe, enum ppe_shape_dir dir)
{
	return ppe_shaper_first(&ppe->shape->way[dir]);
}

/**
 * ppe_shape_host_first() - a flow begins
 * @ppe: the packet engine
 * @dir: the direction
 *
 * Its first packets come from the host, and may still wait there: the host may only
 * have a few at a time in the switch. They all go by one queue of the uplink, which is
 * emptied before all others now, so that the flow stays behind them.
 */
void ppe_shape_host_first(struct ppe *ppe, enum ppe_shape_dir dir)
{
	struct ppe_shape *sh = ppe->shape;
	struct ppe_shaper *s = &sh->way[dir];
	unsigned int i;
	s32 left;
	u32 sent;

	if (dir != PPE_SHAPE_UP)
		return;

	guard(spinlock_bh)(&sh->lock);
	for (i = 0; i < s->conf.classes; i++) {
		sent = ppe_queue_sent(ppe, ppe_qset_first(&s->sets[0].q, i));
		left = s->first ? s->until[i] - sent : 0;
		s->until[i] = sent + PPE_HOST_FIRST +
			      clamp(left, 0, PPE_HOST_FIRST * PPE_HOST_FLOWS);
	}
	s->first = PPE_HOST_LOOKS;
	ppe_shape_host_rate(sh, s, 1);
}

/* Bytes per second up to which a flow is sparse: a hundredth of the line */
u64 ppe_shape_sparse(struct ppe *ppe, enum ppe_shape_dir dir)
{
	return div_u64(ppe->shape->way[dir].conf.rate, 100 * BITS_PER_BYTE);
}

/**
 * ppe_shape_header() - learn how long the headers on the uplink are
 * @ppe: the packet engine
 * @out: where a flow leaves
 * @tagged: its frames have a tag there
 * @pppoe: they have a PPPoE header there
 */
void ppe_shape_header(struct ppe *ppe, const struct ppe_l2_end *out,
		      bool tagged, bool pppoe)
{
	u8 l2 = ETH_HLEN + (tagged ? VLAN_HLEN : 0);
	u8 inner = pppoe ? PPPOE_SES_HLEN : 0;
	struct ppe_shape *sh = ppe->shape;

	if (!ppe_shape_any(sh) || out->ports != BIT(ppe_shape_uplink(sh)) ||
	    (sh->l2 == l2 && sh->inner == inner))
		return;
	sh->l2 = l2;
	sh->inner = inner;
	ppe_shape_frame_apply(sh);
}

/* Start and stop */

static void ppe_shaper_free(struct ppe_shape *sh, enum ppe_shape_dir dir,
			    unsigned int sets)
{
	struct ppe_shaper *s = &sh->way[dir];

	while (sets--)
		ppe_qset_leave(sh->ppe, &s->sets[sets].q);
	ppe_res_put(sh->ppe, PPE_RES_VPORT, s->numbers, PPE_NUMBERS);
	ppe_qnode_free(sh->ppe, &s->at);
}

/* Queues, a node for them, and the port numbers */
static int ppe_shaper_alloc(struct ppe_shape *sh, enum ppe_shape_dir dir)
{
	struct ppe_shaper *s = &sh->way[dir];
	bool down = dir == PPE_SHAPE_DOWN;
	const char *owner = down ? "download" : "upload";
	enum ppe_qlayout layout = PPE_QLAYOUT_LANES_6;
	struct ppe *ppe = sh->ppe;
	unsigned int i;
	int ret;

	if (s->conf.classes > 1)
		layout = s->conf.ds3 ? PPE_QLAYOUT_LANES_DS3 :
				       PPE_QLAYOUT_LANES_3X2;

	ret = ppe_qnode_alloc(ppe, &s->at, down ? PPE_PORT_CPU : s->conf.port,
			      owner);
	if (ret)
		return ret;

	ret = ppe_res_get(ppe, PPE_RES_VPORT, PPE_NUMBERS, 1, owner);
	if (ret < 0) {
		ppe_qnode_free(ppe, &s->at);
		return ret;
	}
	s->numbers = ret;

	for (i = 0; i < PPE_SETS; i++) {
		ret = ppe_qset_join(ppe, &s->sets[i].q, layout, &s->at, owner);
		if (ret) {
			ppe_shaper_free(sh, dir, i);
			return ret;
		}
	}

	return 0;
}

/*
 * Each direction has a share of the memory by its rate. A queue has at most two
 * thirds of what there is, to leave something to the others. Those of sparse flows
 * hold twice as much as a lane: several may begin at once there. Frames that are sparse
 * for their DSCP go first for a quarter of the line only: each flow may say so.
 */
static void ppe_shape_limits(struct ppe_shape *sh)
{
	unsigned int all = ppe_shape_memory(sh), dir, i, n;
	u64 sum = 0;

	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++)
		if (sh->way[dir].on)
			sum += sh->way[dir].conf.rate;

	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		struct ppe_shaper *s = &sh->way[dir];
		u64 rate = s->conf.rate;

		if (!s->on)
			continue;
		s->share = max_t(u64, div64_u64(all * rate, sum), 100);
		s->room = div64_u64((u64)s->share * PPE_BUF_SIZE *
				    BITS_PER_BYTE * NSEC_PER_SEC, rate);
		scoped_guard(spinlock_bh, &sh->lock) {
			s->limit = s->share;
			ppe_group_limit(sh->ppe, ppe_shape_group[dir],
					s->share);
		}
		/* 20 ms, and not less than what four flows begin with */
		n = clamp_t(u64, div_u64(rate, 400 * PPE_BUF_SIZE), 240,
			    all * 2 / 3);
		for (i = 0; i < PPE_SETS; i++) {
			ppe_qset_limit(sh->ppe, &s->sets[i].q, 0,
				       PPE_LANES_SPARSE,
				       min(2 * n, all * 2 / 3),
				       ppe_shape_group[dir]);
			ppe_qset_limit(sh->ppe, &s->sets[i].q,
				       PPE_LANES_SPARSE, PPE_SET_QUEUES, n,
				       ppe_shape_group[dir]);
			if (s->conf.classes == 1)
				continue;
			ppe_qset_guarantee(sh->ppe, &s->sets[i].q,
					   s->conf.classes,
					   div_u64(rate, PPE_PART_SPARSE),
					   2 * PPE_LOOP_BUF_SIZE);
			ppe_qset_guarantee(sh->ppe, &s->sets[i].q,
					   PPE_CLASS_BULK,
					   div_u64(rate, PPE_PART_BULK),
					   2 * PPE_LOOP_BUF_SIZE);
		}
		if (dir != PPE_SHAPE_UP)
			continue;
		scoped_guard(spinlock_bh, &sh->lock) {
			s->parts = 0;
			ppe_shape_host_rate(sh, s, 1);
		}
	}
}

static int ppe_shape_loop_start(struct ppe_shape *sh)
{
	const struct ppe_shaper *s = &sh->way[PPE_SHAPE_DOWN];
	DECLARE_BITMAP(queues, PPE_UCAST_QUEUES) = {};
	unsigned int i;

	for (i = 0; i < PPE_SETS; i++)
		bitmap_set(queues, s->sets[i].q.first, PPE_SET_QUEUES);

	return ppe_loop_start(sh->ppe, queues);
}

static u32 ppe_shape_full(struct ppe *ppe, const struct ppe_shape_set *set)
{
	u64 bytes = 0;

	return ppe_qset_drops(ppe, &set->q, &bytes) - set->before;
}

static void ppe_shaper_stop(struct ppe_shape *sh, enum ppe_shape_dir dir)
{
	struct ppe_shaper *s = &sh->way[dir];
	struct ppe *ppe = sh->ppe;
	unsigned int i, n;

	/* The flows go around it, and what waits is still sent. */
	s->open = false;
	if (dir == PPE_SHAPE_UP)
		ppe_edma_tx_name(ppe, s->conf.port, s->conf.port);
	ppe_flow_reroute(ppe);
	if (read_poll_timeout(ppe_group_depth, n, !n, 2000, 200000, true, ppe,
			      ppe_shape_group[dir]))
		dev_warn(ppe->dev, "the shaper's queues do not empty\n");
	ppe_shape_count(sh, dir);
	for (i = 0; i < PPE_SETS; i++) {
		s->sum.full += ppe_shape_full(ppe, &s->sets[i]);
		ppe_qset_open(ppe, &s->sets[i].q, false);
	}

	scoped_guard(spinlock_bh, &sh->lock) {
		for (i = 0; i < s->slots; i++)
			ppe_shape_slot(sh, dir, i, NULL);
		ppe_shape_dropping(sh, dir, true);
		ppe_shape_only(sh, dir, PPE_CLASS_ANY);
		s->on = false;
		if (dir == PPE_SHAPE_UP)
			WRITE_ONCE(sh->air.on, false);
	}
	if (dir == PPE_SHAPE_DOWN)
		ppe_loop_stop(ppe);
	ppe_shaper_rate(sh, dir, 0);
	ppe_shaper_free(sh, dir, PPE_SETS);

	if (ppe_shape_any(sh)) {
		if (dir == PPE_SHAPE_DOWN)
			ppe_shape_wash_set(sh, false);
		ppe_shape_limits(sh);
		ppe_shape_frame_apply(sh);
		return;
	}
	hrtimer_cancel(&sh->tick);
	hrtimer_cancel(&sh->watch);
	ppe_shape_rules_exit(sh);
	ppe_reg_set(ppe, PPE_TBL_IPG_PRE_LEN, 0, PPE_IPG_PRE_DEFAULT);
}

static int ppe_shaper_start(struct ppe_shape *sh, enum ppe_shape_dir dir,
			    const struct ppe_shape_conf *conf,
			    const struct ppe_shape_sum *sum)
{
	struct ppe_shaper *s = &sh->way[dir];
	bool first = !ppe_shape_any(sh);
	struct ppe *ppe = sh->ppe;
	struct ppe_client *c;
	unsigned int i, j, n;
	int ret;

	/* The tick of the other direction looks at what this one marks. */
	scoped_guard(spinlock_bh, &sh->lock) {
		memset(s, 0, sizeof(*s));
		s->conf = *conf;
		s->only = PPE_CLASS_ANY;
		s->lanes = conf->classes > 1 ? PPE_LANES_CLASS : PPE_LANES;
		s->slots = dir == PPE_SHAPE_DOWN ? PPE_SLOTS_DOWN : PPE_SLOTS_UP;
	}

	ret = ppe_shaper_alloc(sh, dir);
	if (ret)
		return ret;
	ret = ppe_shaper_rate(sh, dir, conf->rate);
	if (ret)
		goto err_alloc;

	if (first) {
		ret = ppe_shape_rules_get(sh);
		if (ret)
			goto err_rate;
	}

	if (dir == PPE_SHAPE_DOWN) {
		ret = ppe_shape_loop_start(sh);
		if (ret)
			goto err_rules;
	}

	for (i = 0; i < PPE_SETS; i++) {
		for (j = 0; j < s->conf.classes; j++) {
			ppe_qset_weigh(ppe, &s->sets[i].q, j, PPE_TURN);
			s->sets[i].tins[j].turn = 1;
			s->sets[i].tins[j].weight = PPE_TURN;
		}
		s->sets[i].before += ppe_shape_full(ppe, &s->sets[i]);
	}
	ppe_shape_count(sh, dir);
	s->sum = *sum;

	s->first = 0;
	if (dir == PPE_SHAPE_UP)
		ppe_qset_lead(ppe, &s->sets[0].q);
	scoped_guard(spinlock_bh, &sh->lock)
		s->on = true;
	if (dir == PPE_SHAPE_UP)
		WRITE_ONCE(sh->air.on, true);
	if (first)
		ppe_shape_rules_init(sh);
	if (dir == PPE_SHAPE_DOWN)
		ppe_shape_wash(sh);
	ppe_shape_limits(sh);
	ppe_shape_frame_apply(sh);
	for (i = 0; i < PPE_SETS; i++) {
		ppe_qset_open(ppe, &s->sets[i].q, true);
		n = s->numbers + i * PPE_SET_QUEUES;
		for (j = 0; j < PPE_LANES_SPARSE; j++)
			ppe_qset_map_one(ppe, &s->sets[i].q, n + j, j);
		for (j = 0; j < s->lanes; j++)
			ppe_qset_map(ppe, &s->sets[i].q,
				     n + PPE_LANES_SPARSE + j, j);
	}
	list_for_each_entry(c, &sh->clients, list)
		c->way[dir].set = 0;

	if (first) {
		sh->idle = 0;
		sh->due = 0;
		smp_call_function_single(cpumask_last(cpu_online_mask),
					 ppe_shape_tick_start, sh, 1);
		smp_call_function_single(cpumask_first(cpu_online_mask),
					 ppe_shape_watch_start, sh, 1);
	}
	if (dir == PPE_SHAPE_DOWN) {
		sh->corrected = 0;
		ppe_shape_correct(sh, ktime_get_ns());
	}
	s->open = true;
	ppe_flow_reroute(ppe);
	/* What the host sends until this returns is counted as sent around the shaper. */
	if (dir == PPE_SHAPE_UP)
		ppe_edma_tx_name(ppe, conf->port,
				 ppe_shape_number(ppe, NULL, dir, false, 0));

	return 0;

err_rules:
	if (first)
		ppe_shape_rules_put(sh);
err_rate:
	ppe_shaper_rate(sh, dir, 0);
err_alloc:
	ppe_shaper_free(sh, dir, PPE_SETS);

	return ret;
}

/**
 * ppe_shape_set() - shape one direction, or change how
 * @ppe: the packet engine
 * @dir: the direction
 * @conf: what to
 * @extack: says why not
 *
 * Return: 0 or an error. After -EBUSY and -ERANGE nothing has changed, after
 * another one the direction is not shaped.
 */
int ppe_shape_set(struct ppe *ppe, enum ppe_shape_dir dir,
		  const struct ppe_shape_conf *conf,
		  struct netlink_ext_ack *extack)
{
	struct ppe_shape *sh = ppe->shape;
	struct ppe_shaper *s = &sh->way[dir];
	const struct ppe_shaper *other = &sh->way[!dir];
	struct ppe_shape_sum sum = {};
	struct ppe_bucket b;
	int ret;

	/* What is marked and dropped is chosen by the DSCP, and that by the queue. */
	if (!ppe_dcb_usual(ppe)) {
		NL_SET_ERR_MSG(extack, "DCB has changed what the DSCPs stand for");
		return -EOPNOTSUPP;
	}

	guard(mutex)(&ppe->conf);

	if ((other->on && other->conf.port != conf->port) ||
	    (s->on && s->conf.port != conf->port)) {
		NL_SET_ERR_MSG(extack, "another port is shaped already");
		return -EBUSY;
	}
	if (ppe_bucket(ppe, dir == PPE_SHAPE_DOWN ? PPE_BUCKET_NODE :
		       PPE_BUCKET_PORT, conf->rate, 2 * PPE_LOOP_BUF_SIZE,
		       &b)) {
		NL_SET_ERR_MSG(extack, "the switch has no such rate");
		return -ERANGE;
	}

	if (s->on && s->conf.classes == conf->classes &&
	    s->conf.ds3 == conf->ds3) {
		bool wash = s->conf.wash != conf->wash;

		scoped_guard(spinlock_bh, &sh->lock) {
			s->conf = *conf;
			s->quiet = false;
		}
		if (wash)
			ppe_shape_wash(sh);
		ppe_shape_limits(sh);
		ppe_shape_frame_apply(sh);
		return ppe_shaper_rate(sh, dir, conf->rate);
	}
	if (s->on) {
		ppe_shaper_stop(sh, dir);
		sum = s->sum;
	}

	ret = ppe_shaper_start(sh, dir, conf, &sum);
	if (ret) {
		NL_SET_ERR_MSG(extack, "the switch has no room for the shaper");
		s->sum = sum;
	}

	return ret;
}

void ppe_shape_clear(struct ppe *ppe, enum ppe_shape_dir dir)
{
	guard(mutex)(&ppe->conf);

	if (ppe->shape->way[dir].on)
		ppe_shaper_stop(ppe->shape, dir);
}

/* What has happened since the start, up to the stop if it is off */
void ppe_shape_get_stats(struct ppe *ppe, enum ppe_shape_dir dir,
			 struct ppe_shape_stats *st)
{
	struct ppe_shape *sh = ppe->shape;
	struct ppe_shaper *s = &sh->way[dir];
	const struct ppe_client *c;
	unsigned int i, class;
	u64 delay;

	memset(st, 0, sizeof(*st));

	guard(mutex)(&ppe->conf);

	if (!s->on) {
		st->sum = s->sum;
		return;
	}
	ppe_shape_count(sh, dir);
	st->sum = s->sum;
	st->waiting = ppe_group_depth(ppe, ppe_shape_group[dir]) * PPE_BUF_SIZE;
	for (i = 0; i < PPE_SETS; i++)
		st->sum.full += ppe_shape_full(ppe, &s->sets[i]);
	for (class = 0; class <= PPE_CLASS_SPARSE; class++) {
		delay = 0;
		for (i = 0; i < PPE_SETS; i++)
			delay = max(delay, s->sets[i].tins[class].delay);
		st->delay[class] = div_u64(delay, NSEC_PER_USEC);
		st->peak[class] = div_u64(s->peak[class], NSEC_PER_USEC);
	}
	list_for_each_entry(c, &sh->clients, list)
		st->bulk += c->way[dir].bulk;
}

/**
 * ppe_shape_show() - say what is shaped, for debugfs
 * @ppe: the packet engine
 * @s: where to
 */
void ppe_shape_show(struct ppe *ppe, struct seq_file *s)
{
	static const char * const names[] = { "down", "up" };
	struct ppe_shape *sh = ppe->shape;
	const struct ppe_client *c;
	unsigned int dir, i, class;

	guard(mutex)(&ppe->conf);

	seq_printf(s, "ticks %u, header %u, others %llu, lost %llu, frame %u\n",
		   sh->ticks, sh->l2 + sh->inner, sh->others, sh->lost, sh->frame);
	for (dir = 0; dir < PPE_SHAPE_DIRS; dir++) {
		const struct ppe_shaper *w = &sh->way[dir];

		if (!w->on)
			continue;
		seq_printf(s, "%s: rate %llu, told %llu, node %u, numbers from %u%s\n",
			   names[dir], w->conf.rate, w->bps, w->at.node,
			   w->numbers, w->conf.wash ? ", wash" : "");
		for (class = 0; class <= PPE_CLASS_SPARSE; class++)
			seq_printf(s, "  class %u: told %u, marks %u, drops %u, peak %llu us\n",
				   class, w->sum.told[class], w->sum.marks[class],
				   w->sum.drops[class],
				   div_u64(w->peak[class], NSEC_PER_USEC));
		for (i = 0; i < PPE_SETS; i++) {
			const struct ppe_shape_set *set = &w->sets[i];

			seq_printf(s, "  set %u: queues %u, client %s, waiting %u, drops %u, delays",
				   i, set->q.first, set->client ? "yes" : "no",
				   ppe_qset_depth(ppe, &set->q),
				   ppe_shape_full(ppe, set));
			for (class = 0; class <= PPE_CLASS_SPARSE; class++)
				seq_printf(s, " %llu",
					   div_u64(set->tins[class].delay,
						   NSEC_PER_USEC));
			seq_puts(s, " us\n");
		}
	}
	list_for_each_entry(c, &sh->clients, list)
		seq_printf(s, "client %pM: flows %u, down set %u bulk %u, up set %u bulk %u\n",
			   c->mac, c->users, c->way[0].set, c->way[0].bulk,
			   c->way[1].set, c->way[1].bulk);
}

/**
 * ppe_shape_init() - shape nothing
 * @ppe: the packet engine
 *
 * Return: 0 or -ENOMEM.
 */
int ppe_shape_init(struct ppe *ppe)
{
	struct ppe_shape *sh;

	sh = devm_kzalloc(ppe->dev, sizeof(*sh), GFP_KERNEL);
	if (!sh)
		return -ENOMEM;

	sh->ppe = ppe;
	sh->l2 = ETH_HLEN;
	spin_lock_init(&sh->lock);
	INIT_LIST_HEAD(&sh->clients);
	hrtimer_setup(&sh->tick, ppe_shape_tick, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_PINNED_SOFT);
	hrtimer_setup(&sh->watch, ppe_shape_watch, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_PINNED_SOFT);
	ppe->shape = sh;

	return 0;
}
