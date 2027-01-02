/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_H__
#define __PPE_H__

#include <linux/if_ether.h>
#include <linux/io.h>
#include <linux/kconfig.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/phy.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "ppe_fields.h"
#include "ppe_regs.h"
#include "ppe_lane.h"

struct clk;
struct dentry;
struct device;
struct device_node;
struct net_device;
struct ppe;
struct ppe_devlink;
struct ppe_edma;
struct ppe_flows;
struct ppe_model;
struct ppe_sampler;
struct ppe_shape;
struct ppe_tc;
struct seq_file;

/*
 * The SoCs have four cores. Each has a receive ring and a transmit queue of
 * every port.
 */
#define PPE_RX_RINGS		4
#define PPE_QUEUES		4
#define PPE_TX_RINGS		24

/* Which of the hardware's rings are the host's */
#define PPE_HOST_RXDESC(i)	(15 - (i))
#define PPE_HOST_RXFILL(i)	(7 - (i))

/*
 * Numbers a frame's source and destination can have: the CPU, the physical
 * ports, and from 64 on the ones given to stations and clients.
 */
#define PPE_PORT_CPU		0
#define PPE_PORTS		8
#define PPE_VPORTS		256

/* What a frame's DSCP can be, and the priority of its tag with the DEI */
#define PPE_DSCPS		64
#define PPE_PCPS		16

/*
 * The service code of frames that the host sends out of a port it names. The
 * switch does not look them up again.
 */
#define PPE_SERVICE_PORT_TX	18

/* Tables */

enum ppe_tbl_kind {
	PPE_CFG,
	PPE_CNT,
};

#define PPE_TBL_ENUM(_id, ...)	PPE_TBL_##_id,
enum ppe_tbl_id {
	PPE_TABLES(PPE_TBL_ENUM)
	PPE_TBL_COUNT
};
#undef PPE_TBL_ENUM

#define PPE_TBL_MAX_WORDS	10

/**
 * struct ppe_tbl - one table of the hardware
 * @name: name in debugfs and messages
 * @base: offset of the first entry
 * @stride: bytes between two entries
 * @count: entries
 * @words: words an entry has
 * @slot: words written per entry; the write of the last one commits it
 * @kind: whether the driver or the hardware owns the content
 * @shadow: what the driver wrote, @words per entry, NULL for PPE_CNT
 * @lock: covers the latch, which the entries of a table share, and @shadow
 */
struct ppe_tbl {
	const char *name;
	u32 base;
	u16 stride;
	u16 count;
	u8 words;
	u8 slot;
	u8 kind;
	u32 *shadow;
	spinlock_t lock;
};

int ppe_tbl_init(struct ppe *ppe);
void ppe_tbl_exit(struct ppe *ppe);
void ppe_tbl_load(struct ppe *ppe);
unsigned int ppe_tbl_verify(struct ppe *ppe, struct seq_file *s);
void ppe_tbl_set(struct ppe *ppe, enum ppe_tbl_id id, u32 i, const u32 *w);
void ppe_tbl_get(struct ppe *ppe, enum ppe_tbl_id id, u32 i, u32 *w);
void ppe_tbl_read(struct ppe *ppe, enum ppe_tbl_id id, u32 i, u32 *w);
void ppe_tbl_update(struct ppe *ppe, enum ppe_tbl_id id, u32 i, u32 word,
		    u32 mask, u32 val);

static inline void ppe_reg_set(struct ppe *ppe, enum ppe_tbl_id id, u32 i,
			       u32 val)
{
	ppe_tbl_set(ppe, id, i, &val);
}

static inline void ppe_reg_update(struct ppe *ppe, enum ppe_tbl_id id, u32 i,
				  u32 mask, u32 val)
{
	ppe_tbl_update(ppe, id, i, 0, mask, val);
}

static inline void ppe_tbl_clear(struct ppe *ppe, enum ppe_tbl_id id, u32 i)
{
	static const u32 zero[PPE_TBL_MAX_WORDS];

	ppe_tbl_set(ppe, id, i, zero);
}

/* Write or read back (from the shadow) one entry in its unpacked form. */
#define ppe_entry_set(_ppe, _tbl, _i, _name, _e) do {			\
	u32 __w[PPE_WORDS_##_name];					\
									\
	ppe_pack_##_name(__w, _e);					\
	ppe_tbl_set(_ppe, PPE_TBL_##_tbl, _i, __w);			\
} while (0)

#define ppe_entry_get(_ppe, _tbl, _i, _name, _e) do {			\
	u32 __w[PPE_WORDS_##_name];					\
									\
	ppe_tbl_get(_ppe, PPE_TBL_##_tbl, _i, __w);			\
	ppe_unpack_##_name(__w, _e);					\
} while (0)

/* Command engines */

enum ppe_engine_queue {
	PPE_ENGINE_WRITE,
	PPE_ENGINE_READ,
	PPE_ENGINE_HOST,
	PPE_ENGINE_QUEUES
};

/**
 * struct ppe_engine - a hash table behind command registers
 * @lock: covers a command from its data to its result
 * @id: number of the last command per result register, never 0
 * @timeouts: commands that got no result
 */
struct ppe_engine {
	spinlock_t lock;
	u8 id[PPE_ENGINE_QUEUES];
	u32 timeouts;
};

#define PPE_FDB_ENTRIES		2048

/* dst_type of an FDB entry and dest_type of a classifier action */
#define PPE_DST_PORT		2
#define PPE_DST_PORTMAP		3

#define PPE_FDB_AGE_STATIC	3
#define PPE_FDB_AGE_FRESH	2

int ppe_fdb_add(struct ppe *ppe, const struct ppe_fdb *e);
int ppe_fdb_del(struct ppe *ppe, const u8 *addr, u8 vsi);
int ppe_fdb_find(struct ppe *ppe, const u8 *addr, u8 vsi, struct ppe_fdb *e);
int ppe_fdb_get(struct ppe *ppe, u32 i, struct ppe_fdb *e);
int ppe_fdb_flush(struct ppe *ppe);

int ppe_flow_op(struct ppe *ppe, u8 op, bool v6, const u32 *flow,
		const u32 *host, u32 *idx, u32 *host_idx);
int ppe_flow_get(struct ppe *ppe, u32 i, u32 *flow);
int ppe_flow_del(struct ppe *ppe, u32 i);
unsigned int ppe_flow_ways(const struct ppe *ppe, bool v6, const u32 *flow,
			   u32 host);
int ppe_host_add(struct ppe *ppe, bool v6, const u32 *host, u32 *i);
int ppe_host_del(struct ppe *ppe, u32 i);

/* Resources */

enum ppe_res_id {
	PPE_RES_VSI,
	PPE_RES_XLT_LOOP,		/* the lowest index wins: loop, tc, port */
	PPE_RES_XLT_TC,
	PPE_RES_XLT_PORT,
	PPE_RES_ACL_LIST,
	PPE_RES_METER,
	PPE_RES_QUEUE,
	PPE_RES_NODE,
	PPE_RES_DRR,
	PPE_RES_VPORT,
	PPE_RES_NEXTHOP,
	PPE_RES_EG_L3_IF,
	PPE_RES_PUB_IP,
	PPE_RES_MY_MAC,
	PPE_RES_COUNT
};

/**
 * struct ppe_res - a range of table entries, queues or numbers to hand out
 * @used: one bit per item
 * @owner: who holds an item, for debugfs and for the message about a leak
 * @base: number of the first item
 * @count: items
 * @peak: most items that were in use at once
 */
struct ppe_res {
	unsigned long *used;
	const char **owner;
	u16 base;
	u16 count;
	u16 peak;
};

int ppe_res_init(struct ppe *ppe);
void ppe_res_exit(struct ppe *ppe);
int ppe_res_get(struct ppe *ppe, enum ppe_res_id id, unsigned int n,
		unsigned int align, const char *owner);
void ppe_res_put(struct ppe *ppe, enum ppe_res_id id, unsigned int first,
		 unsigned int n);
unsigned int ppe_res_used(struct ppe *ppe, enum ppe_res_id id);
const char *ppe_res_name(enum ppe_res_id id);
void ppe_res_show(struct ppe *ppe, struct seq_file *s);

/* Entries that are the same for many flows are written once and counted. */
enum ppe_shared_id {
	PPE_SHARED_NEXTHOP,
	PPE_SHARED_EG_L3_IF,
	PPE_SHARED_PUB_IP,
	PPE_SHARED_MY_MAC,
	PPE_SHARED_COUNT
};

#define PPE_SHARED_BITS		8

struct ppe_shared;

struct ppe_shared_pool {
	struct hlist_head hash[1 << PPE_SHARED_BITS];
	struct ppe_shared **slot;
};

int ppe_shared_get(struct ppe *ppe, enum ppe_shared_id id, const u32 *w,
		   const char *owner);
void ppe_shared_put(struct ppe *ppe, enum ppe_shared_id id, u32 i);

/* Queues. ppe_queue.h has what is done with them. */

/**
 * struct ppe_qnode - queues that are scheduled together
 * @port: physical port they send out of
 * @node: scheduler node. The nodes of a port take turns.
 * @drr: first of its two lists. The sparse frames in the second one go first.
 */
struct ppe_qnode {
	u8 port;
	u8 node;
	u8 drr;
};

/**
 * struct ppe_qset - the queues of a port, a client or a station
 * @first: first queue
 * @layout: enum ppe_qlayout: classes, the last one for sparse frames, and
 *	queues in each over which flows are spread
 * @at: the node they are on
 */
struct ppe_qset {
	u16 first;
	u8 layout;
	struct ppe_qnode at;
};

/**
 * struct ppe_port_queues - the queues of a physical port
 * @set: for frames with one destination
 * @mcast: node of the queues for copies
 * @lock: covers what is below, and changes of the queues
 * @open: they take frames
 * @bands: there is one for each band, in place of the classes
 * @speed: of the link, in Mbit/s
 * @frame: longest frame
 * @bps: what the port may send, in bit/s, 0 for any
 * @band_bps: the same for each band
 */
struct ppe_port_queues {
	struct ppe_qset set;
	struct ppe_qnode mcast;
	struct mutex lock;
	bool open;
	bool bands;
	int speed;
	unsigned int frame;
	u64 bps;
	u64 band_bps[4];
};

/* SoC */

#define PPE_PSCH_SLOTS		50
#define PPE_PRX_SLOTS		96

/**
 * struct ppe_tbl_fix - a table that differs from the list in ppe_regs.h
 * @id: the table
 * @stride: bytes between two entries, 0 when it is the same
 * @count: entries, 0 when the table does not exist
 */
struct ppe_tbl_fix {
	u8 id;
	u8 stride;
	u16 count;
};

/**
 * struct ppe_edma_soc - the DMA engine of a chip
 * @txcmpl: address of the completion rings
 * @txint: address of their interrupts
 * @misc: names of the causes of the error interrupt
 * @misc_mask: those that exist
 * @misc_fatal: those that stop the engine for good
 * @txdesc_rings: transmit rings
 * @txcmpl_rings: completion rings, one per transmit ring or the first ones only
 * @rxfill_rings: fill rings
 * @rxdesc_rings: receive rings
 * @min_len: shortest frame the engine takes
 * @long_burst: reads in long bursts
 * @long_write: writes of the bus's full size
 */
struct ppe_edma_soc {
	u32 txcmpl;
	u32 txint;
	const char * const *misc;
	u16 misc_mask;
	u16 misc_fatal;
	u8 txdesc_rings;
	u8 txcmpl_rings;
	u8 rxfill_rings;
	u8 rxdesc_rings;
	u8 min_len;
	bool long_burst;
	bool long_write;
};

/**
 * struct ppe_soc - what a chip has
 * @name: its name
 * @fix: tables that differ from the list
 * @num_fix: their number
 * @ports: ports of the switch, the CPU's included
 * @gmacs: MACs for up to 2.5 Gbit/s, of port 1 onwards
 * @xgmacs: MACs for up to 10 Gbit/s, of port 5 onwards
 * @loop_port: port that is wired back to itself inside the chip, or 0
 * @bm_shared: buffers that all sources of frames share
 * @bm_ceiling: how many of them one may take
 * @buffers: buffers that all queues share
 * @queue_ceiling: how many of them one queue may take
 * @mcast_ceiling: the same for a queue of copies
 * @psch_tdm: turns of the ports at sending, taking in and giving out
 * @prx_tdm: turns of the ports at receiving
 * @mux: connects a port's MAC to its PCS. @channel is the PCS's.
 * @edma: the DMA engine
 * @res: what each allocator has to give
 */
struct ppe_soc {
	const char *name;
	const struct ppe_tbl_fix *fix;
	u8 num_fix;
	u8 ports;
	u8 gmacs;
	u8 xgmacs;
	u8 loop_port;
	u16 bm_shared;
	u16 bm_ceiling;
	u16 buffers;
	u16 queue_ceiling;
	u16 mcast_ceiling;
	const u8 *psch_tdm;
	const u8 *prx_tdm;
	void (*mux)(struct ppe *ppe, u8 port, u8 channel,
		    phy_interface_t interface, bool xgmac);
	struct ppe_edma_soc edma;
	struct {
		u16 base;
		u16 count;
	} res[PPE_RES_COUNT];
};

extern const struct ppe_soc ppe_soc_ipq8074;
extern const struct ppe_soc ppe_soc_ipq6018;

/**
 * struct ppe_sampling - rules whose copies cannot be told from each other
 * @lock: taken in the receive path
 * @who: the one that has frames copied now
 * @from: when the next one may, in ns
 */
struct ppe_sampling {
	spinlock_t lock;
	struct ppe_sampler *who;
	u64 from;
};

/**
 * struct ppe - the packet engine
 * @dev: its device
 * @soc: what this chip has
 * @base: its registers
 * @model: stands in for the registers in a KUnit test
 * @conf: covers clients, next hops, flows, queue sets and lanes. Taken inside
 *	the RTNL and outside every table and engine lock; two of those are never
 *	held together.
 * @tbl: the tables
 * @fdb: command engine of the bridge's addresses
 * @flow: command engine of flows and their source addresses
 * @res: allocators
 * @res_lock: covers @res
 * @shared: entries that are shared by content, under @conf
 * @flush: covers the queue manager's flush command
 * @host: queues of frames for the host
 * @edma: the DMA engine
 * @ports: devices of the physical ports
 * @l2: what the ports of bridges and bonds share
 * @flows: what is routed
 * @shape: shaping of the uplink
 * @tc: what tc has asked for
 * @dscp_prios: priorities that DCB has for a DSCP, a bit for each
 * @pcp_prios: the same for a tag's priority with the DEI above it
 * @rules: those of tc and ethtool that the switch carries out
 * @sampling: whose turn it is to have frames copied, by port, and at the end for what leaves
 * @rx_dev: device of a frame by the number of its source
 * @lanes: interfaces of other devices by their port number, under the RTNL
 * @answers: where addresses are that these have asked for
 * @lane_nb: tells of interfaces that come, change or go
 * @clk_rate: of the clock that shapers, meters and timers count
 * @mib_work: reads the counters of ports and rules before they wrap
 * @devlink: what devlink shows of all this
 * @traps: why the switch has dropped frames
 * @debugfs: directory with "verify", the entries that differ from the shadows
 */
struct ppe {
	struct device *dev;
	const struct ppe_soc *soc;
	void __iomem *base;
	struct ppe_model *model;
	struct mutex conf;
	struct ppe_tbl tbl[PPE_TBL_COUNT];
	struct ppe_engine fdb;
	struct ppe_engine flow;
	struct ppe_res res[PPE_RES_COUNT];
	spinlock_t res_lock;
	struct ppe_shared_pool shared[PPE_SHARED_COUNT];
	struct mutex flush;
	struct ppe_port_queues host;
	struct ppe_edma *edma;
	struct net_device *ports[PPE_PORTS];
	struct ppe_l2 *l2;
	struct ppe_flows *flows;
	struct ppe_shape *shape;
	struct ppe_tc *tc;
	u8 dscp_prios[PPE_DSCPS];
	u8 pcp_prios[PPE_PCPS];
	struct ppe_rules *rules;
	struct ppe_sampling sampling[PPE_PORTS + 1];
	struct net_device __rcu *rx_dev[PPE_PORTS];
	struct ppe_lane lanes[PPE_VPORTS];
	u64 answers[PPE_LANE_ANSWERS];
	struct notifier_block lane_nb;
	unsigned long clk_rate;
	struct delayed_work mib_work;
	struct ppe_devlink *devlink;
	struct ppe_trapping *traps;
	struct ppe_mroutes *mroutes;
	struct dentry *debugfs;
};

struct devlink *ppe_to_devlink(struct ppe *ppe);
struct ppe *ppe_from_devlink(struct devlink *devlink);
int ppe_devlink_init(struct ppe *ppe);
void ppe_devlink_exit(struct ppe *ppe);
int ppe_devlink_start(struct ppe *ppe);
void ppe_devlink_stop(struct ppe *ppe);
void ppe_devlink_dma(struct ppe *ppe);
void ppe_devlink_silent(struct ppe *ppe);

int ppe_trap_init(struct ppe *ppe);
void ppe_trap_fold(struct ppe *ppe);
bool ppe_trap_rx(struct ppe *ppe, struct net_device *dev, u8 code,
		 struct sk_buff *skb);

int ppe_core_init(struct ppe *ppe);
void ppe_core_exit(struct ppe *ppe);
struct clk *ppe_child_clk(struct ppe *ppe, struct device_node *np,
			  const char *name);
#if IS_ENABLED(CONFIG_KUNIT)
int ppe_state_init(struct ppe *ppe);
#endif

/* Registers */

#if IS_ENABLED(CONFIG_QCOM_PPE_V1_KUNIT_TEST)
u32 ppe_model_read(struct ppe_model *m, u32 reg);
void ppe_model_write(struct ppe_model *m, u32 reg, u32 val);
#else
static inline u32 ppe_model_read(struct ppe_model *m, u32 reg) { return 0; }
static inline void ppe_model_write(struct ppe_model *m, u32 reg, u32 val) { }
#endif

static inline bool ppe_is_model(const struct ppe *ppe)
{
	return IS_ENABLED(CONFIG_QCOM_PPE_V1_KUNIT_TEST) && ppe->model;
}

static inline u32 ppe_rd(struct ppe *ppe, u32 reg)
{
	if (ppe_is_model(ppe))
		return ppe_model_read(ppe->model, reg);

	return readl_relaxed(ppe->base + reg);
}

static inline void ppe_wr(struct ppe *ppe, u32 reg, u32 val)
{
	if (ppe_is_model(ppe))
		ppe_model_write(ppe->model, reg, val);
	else
		writel_relaxed(val, ppe->base + reg);
}

#endif
