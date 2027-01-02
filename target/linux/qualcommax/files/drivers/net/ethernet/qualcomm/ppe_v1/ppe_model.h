/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_MODEL_H__
#define __PPE_MODEL_H__

#include <linux/hrtimer.h>
#include <linux/skbuff.h>

#include "ppe.h"

#define PPE_MODEL_RESULTS	4

/*
 * Lists of the scheduler's two levels, L0_C_DRR_HEAD_TBL_MAX_ENTRY and
 * L1_C_DRR_HEAD_TBL_MAX_ENTRY in Qualcomm's switch driver
 */
#define PPE_MODEL_L0_LISTS	160
#define PPE_MODEL_L1_LISTS	36

/* Tags of a frame, or those that the rules of the entry leave of them */
struct ppe_model_tags {
	bool s, c;
	u16 s_tci, c_tci;
	unsigned int len;		/* of the header as the frame came */
	__be16 type;
};

/* Meters of the classifier's rules, IN_ACL_METER_CFG_TBL_MAX_ENTRY there */
#define PPE_MODEL_METERS	512

struct ppe_model_latch {
	u32 w[PPE_TBL_MAX_WORDS];
	u32 entry;
	u8 next;			/* word that has to come next */
};

struct ppe_model_queue {
	struct {
		u32 rslt;
		u32 data[PPE_WORDS_flow6];
	} e[PPE_MODEL_RESULTS];
	unsigned int head, tail;
	unsigned int wait;		/* reads until the oldest result shows */
	u32 last;
};

/* DMA engine */

enum ppe_model_irq {
	PPE_MODEL_IRQ_RX,
	PPE_MODEL_IRQ_TX,
	PPE_MODEL_IRQ_MISC,
};

/* What the switch says about a frame for the host */
struct ppe_model_rx {
	u16 port;
	u8 cpu_code;
	u8 l3;				/* where the headers are, if not where they are */
	u8 l4;
	u8 hash_type;
	u32 hash;
	u8 number;			/* port number it was sent to, if from 64 on */
	bool vport;			/* the source is no port */
	bool group;			/* and neither is @number */
	bool bad_l3;
	bool bad_l4;
};

/* A frame that left, in the control block of its skb */
struct ppe_model_cb {
	u8 port;
	u8 from;			/* the one it came in at */
	u8 ring;
	u8 pieces;			/* descriptors it was given in */
	bool tso;
	bool hw;			/* from another port, not from the host */
	u8 number;			/* port number it was sent to, if from 64 on */
	u8 prio;			/* its priority, if it has one */
	u8 code;			/* of a copy that the mirror makes for the host */
	u16 flow;			/* the one it was routed by, plus one, or 0 */
	u16 queue;			/* of that number, where it waited */
};

#define PPE_MODEL_CB(skb)	((struct ppe_model_cb *)(skb)->cb)

/*
 * What a moderation timer that runs makes of a new value. Nothing says what the
 * hardware does, so the driver has to do with each.
 */
enum ppe_model_timed {
	PPE_MODEL_TIMED_NEW,		/* the frame has waited so long */
	PPE_MODEL_TIMED_NEXT,		/* it is for the next time */
	PPE_MODEL_TIMED_AGAIN,		/* it starts again */
	PPE_MODEL_TIMED_KINDS,
};

/**
 * struct ppe_model_timer - moderation of a receive ring
 * @timer: its timer
 * @m: the model
 * @ring: the ring
 * @first: when the first frame came that waits, or 0
 * @end: when it has waited for long enough
 * @off: the ring was so full that its queues hold their frames back
 */
struct ppe_model_timer {
	struct hrtimer timer;
	struct ppe_model *m;
	unsigned int ring;
	ktime_t first;
	ktime_t end;
	bool off;
};

/**
 * struct ppe_model_edma - the DMA engine
 * @reg: its registers
 * @out: frames that left, as they are on the wire
 * @irq: raises an interrupt
 * @irq_data: for @irq
 * @hold: takes no descriptors
 * @step: holds again after so many frames, 0 for never
 * @mute: raises no interrupts
 * @moderate: moderates those of the receive rings, else they come at once, and
 *	stops the queues of a ring that gets full
 * @timed: what a new value does to a timer that runs
 * @timer: these timers
 * @discard: does not keep the frames that left
 * @lose: that many of the next frames get no completion
 * @skip: that many buffers are lost before the next received frame
 * @swap: the next two buffers come back in the wrong order
 * @wrong: buffer of the next received frame, from 1, with a wrong address
 * @cut: the next received frame ends after so many buffers, without an end
 * @no_rx: receives nothing until it is reset
 * @no_tx: sends nothing until it is reset
 * @bad: descriptors, rings or registers the hardware would not cope with
 * @why: the first of them
 * @no_buf: received frames that found no buffer
 * @offs: times the queues of a ring were stopped
 * @resets: times it was reset
 * @keep: frames for the host stay in the switch's queues, those of class @keep - 1
 * @kept: those frames
 * @off: it is held in reset, and nobody may write to it
 * @may_break: a buffer without a length is given to it on purpose
 */
struct ppe_model_edma {
	u32 *reg;
	struct sk_buff_head out;
	void (*irq)(void *data, enum ppe_model_irq kind, unsigned int ring);
	void *irq_data;
	bool hold;
	unsigned int step;
	bool mute;
	bool moderate;
	enum ppe_model_timed timed;
	struct ppe_model_timer timer[16];
	bool discard;
	unsigned int lose;
	unsigned int skip;
	bool swap;
	unsigned int wrong;
	unsigned int cut;
	bool no_rx;
	bool no_tx;
	unsigned int bad;
	const char *why;
	unsigned int no_buf;
	unsigned int offs;
	unsigned int resets;
	u8 keep;
	struct sk_buff_head kept;
	bool off;
	bool may_break;
};

/**
 * struct ppe_model_fwd - where a frame from a port goes
 * @ports: ports that get a copy, the host's among them
 * @code: why the host gets one, 0 if it is a port like the others
 * @copy: the same for one more frame that it gets beside that, 0 for none
 * @vsi: domain it is in
 * @vid: VLAN that a tag given to it names
 * @now: its tags behind the rules of the entry and the classifier
 * @routed: a flow has it, and it leaves as ppe_model_l3_send() says
 * @match: a flow has its addresses and ports, which its preheader says
 * @hit: it has a flow, but the host gets it for an exception
 * @l3_if: interface it is routed at
 * @flow: entry of its flow
 * @ip: offset of its IP header
 * @ip_len: length from there on
 * @from: the port it came in at
 * @source: that, or the number of the interface it came from
 * @host: how many the host gets
 * @sent: the copies for the other ports have left
 * @rule: entry of the classifier's rule that acts, by pool and from 1 on
 * @decided: a rule says what happens to it
 * @cmd: PPE_CMD_* then
 * @to: ports that the rule sends it to, 0 if the bridge knows
 * @direct: it goes there as it is
 * @queue: queue of the host that a rule has chosen, from 1 on
 * @mirror: a rule wants a copy as it came
 * @raw: the host gets it as it came
 * @dropped: a rule or its meter drops it
 * @marked: a rule gives it another TOS byte
 * @tos: that byte
 * @has_prio: a rule decides the priority
 * @prio: that priority
 * @number: its address is behind this port number, from 64 on, or 0
 */
struct ppe_model_fwd {
	u8 ports;
	u8 code;
	u8 copy;
	u8 vsi;
	u16 vid;
	struct ppe_model_tags now;
	bool routed;
	bool match;
	bool hit;
	u8 l3_if;
	u16 flow;
	u16 ip;
	u16 ip_len;
	u8 from;
	u8 source;
	u8 host;
	bool sent;
	u16 rule[2];
	bool decided;
	u8 cmd;
	u8 to;
	bool direct;
	u16 queue;
	bool mirror;
	bool raw;
	bool dropped;
	bool marked;
	u8 tos;
	bool has_prio;
	u8 prio;
	u8 number;
};

/**
 * struct ppe_model - registers of the packet engine in memory
 * @ppe: whose tables they are
 * @lock: a register access is atomic, a table access is not
 * @mem: content per table
 * @words: words of an entry per table. One is stored when the last is written.
 * @wr: write latch per table
 * @rd: read latch per table
 * @torn: accesses that mixed two entries or came out of order
 * @unknown: accesses to an address that no table and no engine has
 * @id: what the register says that names the chip
 * @lost: a queue that the scheduler does not have in a list though something waits, or -1
 * @writes: register writes
 * @wrote: is called after each of them if it is set, with the register's address
 * @wrote_arg: for it
 * @peek: may answer a register read in place of the register, if it is set
 * @peek_arg: for it
 * @fdb: the bridge's addresses
 * @flow: the flows, an IPv6 one in two slots
 * @host: their source addresses
 * @fdb_wr: results of the bridge's write command
 * @fdb_rd: results of its read command
 * @flow_wr: results of the flow command
 * @flow_rd: results of the flow read command
 * @host_wr: results of the host command
 * @reg: data registers of the engines
 * @delay: reads a result takes to show
 * @flow_any: a flow can have every entry and gets the first one that is free. Else its key says
 *	      which eight it can have.
 * @fail_ops: that many of the next add commands find a full bucket
 * @lose_ops: that many of the next commands never answer
 * @late: a lost result shows with the next one
 * @between: length of a frame that a flow gets while its counter is read, by the
 *	word before it. That counter has no latch.
 * @edma: the DMA engine
 * @wait: frames in the queues of port numbers from 64 on, and of ports in @slow
 * @still: they stay there
 * @slow: ports that send nothing for now, by bit
 * @jam: one of these queues that the scheduler does not come to for now, plus 1, or 0
 * @given: the host has put a frame into one of them that nobody has looked at yet
 * @queue: the one that the last of these frames was in
 * @again: frames that the loop gives back, or that come from an interface with a
 *	port number
 * @copies: what the mirror has for the host
 * @looped: how many have come in so
 * @second: what the switch decided about the last one of them
 * @mib: counters of the MACs by address
 * @flush: the queue manager's flush command
 * @flush_wait: reads until it is done
 * @flushes: queues that were flushed
 * @flush_fail: that many of the next flushes report a failure
 * @flush_lose: that many of the next flushes never end
 * @flush_bad: flushes of an open queue or with the clock gated
 * @sched_bad: scheduler entries that name a list there is not, or that give a queue
 *	in which something waits another priority
 * @rule_bad: actions that changed while a rule had them
 * @unsent: frames for a port that the switch dropped or never sends
 * @looks: how often the depth of each of the first groups of buffers was read
 * @metered: tokens that are missing in the buckets of the ports' meters
 * @rule_metered: the same for the meters of rules
 * @cleared: per table, bits of the reset that a write took away for no reason
 * @filled: the tables do not hold what a reset leaves
 */
struct ppe_model {
	struct ppe *ppe;
	spinlock_t lock;	/* the registers, against readers in any context */
	u32 *mem[PPE_TBL_COUNT];
	u8 words[PPE_TBL_COUNT];
	struct ppe_model_latch wr[PPE_TBL_COUNT];
	struct ppe_model_latch rd[PPE_TBL_COUNT];
	unsigned int torn;
	unsigned int unknown;
	u32 id;
	int lost;
	unsigned long writes;
	/* Reads of what waits in each group, one for each look of the shaper */
	unsigned int looks[4];
	void (*wrote)(void *arg, u32 reg);
	void *wrote_arg;
	bool (*peek)(void *arg, u32 reg, u32 *val);
	void *peek_arg;
	u32 (*fdb)[PPE_WORDS_fdb];
	u32 (*flow)[PPE_WORDS_flow6];
	u32 (*host)[PPE_WORDS_host6];
	struct ppe_model_queue fdb_wr, fdb_rd, flow_wr, flow_rd, host_wr;
	struct {
		u32 fdb[PPE_WORDS_fdb];
		u32 fdb_rd[PPE_WORDS_fdb];
		u32 flow[PPE_WORDS_flow6];
		u32 host[PPE_WORDS_host6];
		u32 host_op[PPE_WORDS_host6];
	} reg;
	unsigned int delay;
	bool flow_any;
	unsigned int fail_ops;
	unsigned int lose_ops;
	bool late;
	u16 between[3];
	struct ppe_model_edma edma;
	struct sk_buff_head wait;
	bool still;
	u8 slow;
	unsigned int jam;
	bool given;
	unsigned int queue;
	struct sk_buff_head again;
	struct sk_buff_head copies;
	unsigned int looped;
	struct ppe_model_fwd second;
	u32 *mib;
	u32 flush;
	unsigned int flush_wait;
	unsigned int flushes;
	unsigned int flush_fail;
	unsigned int flush_lose;
	unsigned int flush_bad;
	unsigned int sched_bad;
	unsigned int rule_bad;
	unsigned int unsent;
	u64 metered[PPE_PORTS];
	u64 rule_metered[PPE_MODEL_METERS];
	u32 cleared[PPE_TBL_COUNT];
	bool filled;
};

/* Why the host gets a frame, besides EDMA_CODE_MOVED. The numbers are ours. */
#define PPE_MODEL_CODE_NEW	1
#define PPE_MODEL_CODE_TRAP	2
/*
 * These are the chip's, PPE_DRV_CC_L3_* of Qualcomm's nss-ppe (ppe_drv_cc.h): MTU_FAIL, MRU_FAIL,
 * IP_RT_TTL1_TO_ME, FLOW_SRC_IF_CHK_FAIL and MTU_DF_FAIL.
 */
#define PPE_MODEL_CODE_MTU	82
#define PPE_MODEL_CODE_MRU	83
#define PPE_MODEL_CODE_TTL	85
#define PPE_MODEL_CODE_FLOW_IF	89
#define PPE_MODEL_CODE_MTU_DF	91

/* Of L2_SERVICE: SOURCE_FLTR_BYP in Qualcomm's switch driver (fal_servcode.h) */
#define PPE_MODEL_NO_SOURCE_FILTER	BIT(6 + 10)

/* Of an MRU/MTU entry of IPQ6018, in its second word: SOURCE_FILTERING_BYPASS */
#define PPE_MODEL_MTU_BACK	BIT(58 - 32)

/*
 * QOS_MAPPING_TBL of IPQ6018, cppe_qos_reg.h and adpt_cppe_qos.c: entries for the flows, for
 * two groups of TOS bytes and for two of what a tag has above its VLAN; INT_PRI_EN, INT_PRI
 */
#define PPE_MODEL_MAP_TOS(_group)	(2048 + 256 * (_group))
#define PPE_MODEL_MAP_TAG(_group)	(2048 + 2 * 256 + 16 * (_group))
#define PPE_MODEL_MAP_EN	BIT(23)
#define PPE_MODEL_MAP_PRIO	GENMASK(27, 24)

/* What can give a frame its priority, apart from a rule */
enum ppe_model_by {
	PPE_MODEL_BY_FLOW,
	PPE_MODEL_BY_TOS,
	PPE_MODEL_BY_TAG,
};

/* Of an address, in its second word */
#define PPE_MODEL_FDB_VALID	BIT(16)
#define PPE_MODEL_FDB_KEY	(GENMASK(22, 18) | GENMASK(15, 0))

#ifdef CONFIG_DMA_API_DEBUG
/* Of kernel/dma/debug.h: is this part of what the driver has mapped? */
void debug_dma_sync_single_for_device(struct device *dev, dma_addr_t handle,
				      size_t size, int direction);
#endif

void ppe_model_bad(struct ppe_model *m, const char *why);
int ppe_model_fdb_slot(struct ppe_model *m, const u32 *key);
unsigned int ppe_model_flow_group(const struct ppe_model *m, const struct ppe_flow6 *e,
				  unsigned int hash);
int ppe_model_host_slot(struct ppe_model *m, bool v6, const u32 *host);
void ppe_model_l2_look(struct ppe_model *m, unsigned int port,
		       unsigned int named, const u8 *d, unsigned int len,
		       struct ppe_model_fwd *f);
struct sk_buff *ppe_model_l2_edit(struct ppe_model *m, unsigned int port, const u8 *d,
				  unsigned int len, const struct ppe_model_fwd *f);
bool ppe_model_l2_pass(struct ppe_model *m, unsigned int port,
		       unsigned int named, const u8 *d, unsigned int len,
		       unsigned int ring, struct ppe_model_fwd *f);
bool ppe_model_l2_rx(struct ppe_model *m, unsigned int port, const u8 *d,
		     unsigned int len, unsigned int ring,
		     struct ppe_model_fwd *f);
void ppe_model_l2_age(struct ppe_model *m);
u8 ppe_model_member(struct ppe_model *m, unsigned int bond, const u8 *d,
		    unsigned int len);
void ppe_model_flow_count(struct ppe_model *m, unsigned int flow,
			  unsigned int len);
void ppe_model_hop_tags(struct ppe_model *m, unsigned int flow,
			struct ppe_model_tags *t);
int ppe_model_l3_look(struct ppe_model *m, unsigned int port, const u8 *d,
		      unsigned int len, unsigned int hdr, bool tagged,
		      struct ppe_model_fwd *f);
struct sk_buff *ppe_model_l3_send(struct ppe_model *m, const u8 *d,
				  const struct ppe_model_fwd *f,
				  unsigned int *port, unsigned int *prio,
				  unsigned int *hash);
void ppe_model_l2_time(struct ppe_model *m, u64 ns);
bool ppe_model_sees_stag(struct ppe_model *m, unsigned int port);
bool ppe_model_keeps_stag(struct ppe_model *m, unsigned int port);
u16 ppe_model_source(struct ppe_model *m, unsigned int port);
unsigned int ppe_model_learned(struct ppe_model *m, u16 src);

int ppe_model_edma_create(struct ppe_model *m);
void ppe_model_edma_destroy(struct ppe_model *m);
void ppe_model_edma_reset(struct ppe_model *m);
bool ppe_model_edma_write(struct ppe_model *m, u32 reg, u32 val);
bool ppe_model_edma_read(struct ppe_model *m, u32 reg, u32 *val);
void ppe_model_edma_run(struct ppe_model *m);
void ppe_model_edma_let(struct ppe_model *m);
void ppe_model_edma_complete(struct ppe_model *m, unsigned int ring, u64 w);
u32 *ppe_model_reg(struct ppe_model *m, u32 reg);
bool ppe_model_served(struct ppe_model *m, unsigned int ring);
void ppe_model_edma_rx_again(struct ppe_model *m, unsigned int ring);
void ppe_model_edma_error(struct ppe_model *m, u32 cause);
bool ppe_model_edma_rx(struct ppe_model *m, unsigned int ring, const u8 *data,
		       unsigned int len, const struct ppe_model_rx *info);

int ppe_model_sends(struct ppe_model *m, unsigned int number);
unsigned int ppe_model_lists(enum ppe_tbl_id id);
bool ppe_model_list_ok(struct ppe_model *m, enum ppe_tbl_id id, u32 i);
unsigned int ppe_model_queue_of(struct ppe_model *m, unsigned int number,
				unsigned int prio, unsigned int hash);
int ppe_model_port_of(struct ppe_model *m, unsigned int queue);
void ppe_model_queue_put(struct ppe_model *m, struct sk_buff *skb,
			 unsigned int number, unsigned int prio,
			 unsigned int hash);
void ppe_model_waits(struct ppe_model *m, unsigned int queue, int n);
void ppe_model_queue_empty(struct ppe_model *m, unsigned int queue);
void ppe_model_queues_run(struct ppe_model *m);
void ppe_model_copies_run(struct ppe_model *m);
void ppe_model_leave(struct ppe_model *m, struct sk_buff *skb);
unsigned int ppe_model_ring_of(struct ppe_model *m, unsigned int queue);
int ppe_model_prio_by(struct ppe_model *m, enum ppe_model_by by, unsigned int group,
		      unsigned int i);
unsigned int ppe_model_prio(struct ppe_model *m, const struct ppe_model_fwd *f,
			    const void *ip);
bool ppe_model_port_pays(struct ppe_model *m, unsigned int port);
u8 ppe_model_fmt(bool tag, u16 tci);
void ppe_model_acl_look(struct ppe_model *m, unsigned int port, const u8 *d,
			unsigned int len, struct ppe_model_tags *t,
			struct ppe_model_fwd *f);
void ppe_model_acl_mark(const struct ppe_model_fwd *f, void *ip, __be16 type);
void ppe_model_poke(struct ppe_model *m, u32 reg, u32 val);

struct ppe_model *ppe_model_create(struct ppe *ppe);
void ppe_model_destroy(struct ppe_model *m);
void ppe_model_reset(struct ppe_model *m, u8 fill);
u32 *ppe_model_entry(struct ppe_model *m, enum ppe_tbl_id id, u32 i);

/* IPQ6018, which Qualcomm's drivers call CPPE */
static inline bool ppe_model_is_cppe(const struct ppe_model *m)
{
	return m->ppe->soc != &ppe_soc_ipq8074;
}

#endif
