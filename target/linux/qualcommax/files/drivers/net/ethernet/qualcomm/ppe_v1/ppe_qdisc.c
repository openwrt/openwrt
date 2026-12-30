// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Qdiscs that only say how fast a port is to send and what goes first: tbf at the
 * root, ets, prio or mqprio there or below that, and a tbf below each of their
 * bands. The switch does all of them or none, since a packet that it forwards
 * passes no qdisc.
 *
 * It knows four kinds of frames, by DSCP or VLAN priority. To the qdisc they have
 * the priorities that 802.1p has for best effort, background, video and voice.
 */

#include <linux/gcd.h>
#include <linux/netdevice.h>
#include <linux/pkt_sched.h>
#include <linux/sizes.h>
#include <net/pkt_cls.h>
#include <net/pkt_sched.h>
#include <net/sch_generic.h>

#include "ppe_port.h"
#include "ppe_tc.h"

#define PPE_QD_BANDS	TCQ_ETS_MAX_BANDS

/* Weights are written as quarters of the least one. */
#define PPE_QD_QUARTERS	4
#define PPE_QD_WEIGHT	255

static const u8 ppe_qd_prios[PPE_TRAFFICS] = {
	[PPE_TRAFFIC_BEST_EFFORT]	= TC_PRIO_BESTEFFORT,
	[PPE_TRAFFIC_BULK]		= TC_PRIO_FILLER,
	[PPE_TRAFFIC_VIDEO]		= TC_PRIO_INTERACTIVE_BULK,
	[PPE_TRAFFIC_SPARSE]		= TC_PRIO_INTERACTIVE,
};

/**
 * struct ppe_qd_sent - what a port has sent
 * @bytes: in all
 * @packets: the same
 * @drops: packets that it has not
 */
struct ppe_qd_sent {
	u64 bytes;
	u64 packets;
	u64 drops;
};

/**
 * struct ppe_qd_rate - a tbf
 * @handle: its handle, 0 if there is none
 * @below: that of the qdisc in it, 0 for the one that it makes itself
 * @bps: in bit/s
 * @burst: in bytes
 * @before: sent before it was there
 */
struct ppe_qd_rate {
	u32 handle;
	u32 below;
	u64 bps;
	u32 burst;
	struct ppe_qd_sent before;
};

/**
 * struct ppe_qd_bands - an ets, a prio or an mqprio
 * @used: there is one
 * @mqprio: it is an mqprio, which does not tell its handle
 * @handle: its handle
 * @num: bands
 * @map: band for each priority
 * @quanta: what a band may send in its turn, 0 for one that goes before the next ones
 * @below: handles of the qdiscs in them
 * @rates: a tbf in a band
 * @before: sent before it was there
 */
struct ppe_qd_bands {
	bool used;
	bool mqprio;
	u32 handle;
	u8 num;
	u8 map[TC_PRIO_MAX + 1];
	unsigned int quanta[PPE_QD_BANDS];
	u32 below[PPE_QD_BANDS];
	struct ppe_qd_rate rates[PPE_QD_BANDS];
	struct ppe_qd_sent before;
};

/**
 * struct ppe_qd_queues - bands as the switch has them
 * @num: queues, 0 without bands
 * @queue: what each may send and when
 * @of: queue for each kind of frame
 */
struct ppe_qd_queues {
	unsigned int num;
	struct ppe_band queue[PPE_TRAFFICS];
	u8 of[PPE_TRAFFICS];
};

/**
 * struct ppe_qd - the qdiscs of a port, under the RTNL
 * @on: the switch does what they say
 * @unknown: tc has not told what is at the root and below
 * @bps: of the port, while @on
 * @burst: the same
 * @queues: the same
 * @rate: at the root
 * @bands: at the root or in there
 */
struct ppe_qd {
	bool on;
	bool unknown;
	u64 bps;
	u32 burst;
	struct ppe_qd_queues queues;
	struct ppe_qd_rate rate;
	struct ppe_qd_bands bands;
};

/* Is there nothing among the qdiscs that the switch does not do? */
static bool ppe_qd_whole(const struct ppe_qd *q, u32 root)
{
	const struct ppe_qd_bands *b = &q->bands;
	unsigned int i;

	/* An mqprio is told in any case. */
	if (!root || (q->unknown && !b->mqprio))
		return false;
	if (q->rate.handle == root) {
		root = q->rate.below;
		if (!root)
			return true;
	} else if (q->rate.handle) {
		return false;
	}

	if (!b->used || (!b->mqprio && b->handle != root))
		return false;
	/* Those below an mqprio are for its rings, as they are without it. */
	for (i = 0; i < b->num && !b->mqprio; i++)
		if (b->below[i] && (b->below[i] != b->rates[i].handle ||
				    b->rates[i].below))
			return false;

	return true;
}

/*
 * A queue for each band that frames can be in. Those before the first one with a
 * quantum go one after the other, the rest take turns.
 */
static void ppe_qd_queues(const struct ppe_qd_bands *b, struct ppe_qd_queues *to)
{
	unsigned int i, j, n = 0, least = 0, most = 0, common = 0;
	unsigned int parts = 0, unit = 1;
	struct ppe_band *queue = to->queue;
	u8 band[PPE_TRAFFICS];

	for (i = 0; i < b->num; i++) {
		bool used = false;

		for (j = 0; j < PPE_TRAFFICS; j++) {
			if (b->map[ppe_qd_prios[j]] != i)
				continue;
			to->of[j] = n;
			used = true;
		}
		if (used)
			band[n++] = i;
	}
	to->num = n;

	for (i = 0; i < n; i++) {
		least = min_not_zero(least, b->quanta[band[i]]);
		most = max(most, b->quanta[band[i]]);
	}
	/*
	 * The least gets as many parts as leave the most within a weight, so that
	 * their proportion is kept. If they are too far apart for one, the large
	 * ones keep theirs.
	 */
	if (most) {
		parts = min_t(u64, (u64)least * PPE_QD_WEIGHT / most,
			      PPE_QD_QUARTERS);
		unit = parts ? least : most;
		parts = parts ?: PPE_QD_WEIGHT;
	}
	for (i = 0; i < n; i++) {
		unsigned int quantum = b->quanta[band[i]];
		const struct ppe_qd_rate *rate = &b->rates[band[i]];

		queue[i].last = quantum ? 0 : n - 1 - i;
		queue[i].weight = 1;
		queue[i].bps = rate->handle ? rate->bps : 0;
		queue[i].burst = rate->burst;
		if (!quantum)
			continue;
		queue[i].weight = max_t(u64, 1,
			DIV_ROUND_CLOSEST_ULL((u64)quantum * parts, unit));
		common = gcd(common, queue[i].weight);
	}
	for (i = 0; i < n; i++)
		if (b->quanta[band[i]])
			queue[i].weight /= common;
}

static struct ppe_qd_sent ppe_qd_sent(struct ppe_port *port)
{
	struct rtnl_link_stats64 s = {};

	ppe_port_stats64(port->dev, &s);

	return (struct ppe_qd_sent) {
		.bytes = s.tx_bytes,
		.packets = s.tx_packets,
		.drops = s.tx_dropped,
	};
}

/* The queues are as they are without any of these qdiscs again. */
void ppe_qdisc_stop(struct ppe_port *port)
{
	struct ppe_qd *q = port->qd;

	if (!q->on)
		return;
	q->on = false;
	ppe_port_queues_bands(port->ppe, &port->queues, NULL, 0, NULL);
	ppe_port_queues_rate(port->ppe, &port->queues, 0, 0);
}

/**
 * ppe_qdisc_apply() - do what the qdiscs of a port say, if the switch can
 * @port: the port
 * @root: handle of the one at the root
 *
 * New bands empty the queues, so nothing is written that is there already.
 *
 * Return: true if it does.
 */
bool ppe_qdisc_apply(struct ppe_port *port, u32 root)
{
	struct ppe_qd *q = port->qd;
	u64 bps = q->rate.handle ? q->rate.bps : 0;
	struct ppe_qd_queues queues;
	int ret = 0;

	if (!ppe_qd_whole(q, root)) {
		ppe_qdisc_stop(port);
		return false;
	}

	/* Compared as a whole, the holes in it too */
	memset(&queues, 0, sizeof(queues));
	if (q->bands.used)
		ppe_qd_queues(&q->bands, &queues);
	if (!q->on || q->bps != bps || q->burst != q->rate.burst)
		ret = ppe_port_queues_rate(port->ppe, &port->queues, bps,
					   q->rate.burst);
	if (!ret && (!q->on || memcmp(&q->queues, &queues, sizeof(queues))))
		ret = ppe_port_queues_bands(port->ppe, &port->queues,
					    queues.queue, queues.num, queues.of);
	q->on = true;
	if (ret) {
		ppe_qdisc_stop(port);
		return false;
	}
	q->bps = bps;
	q->burst = q->rate.burst;
	memcpy(&q->queues, &queues, sizeof(queues));

	return true;
}

/*
 * What the host sends has been counted by the qdisc. It passes the switch too, so
 * that only what is missing is added.
 */
static int ppe_qd_stats(struct ppe_port *port,
			const struct ppe_qd_sent *before,
			const struct tc_qopt_offload_stats *to)
{
	struct ppe_qd_sent now;
	u64 bytes, packets;

	if (!port->qd->on)
		return -EOPNOTSUPP;

	now = ppe_qd_sent(port);
	bytes = before->bytes + u64_stats_read(&to->bstats->bytes);
	packets = before->packets + u64_stats_read(&to->bstats->packets);
	if (now.bytes > bytes && now.packets > packets)
		_bstats_update(to->bstats, now.bytes - bytes,
			       now.packets - packets);
	to->qstats->drops = max_t(u64, to->qstats->drops,
				  now.drops - before->drops);

	return 0;
}

/* The band that a qdisc is for, by the handle of its parent */
static struct ppe_qd_rate *ppe_qd_rate_at(struct ppe_qd *q, u32 parent)
{
	unsigned int band = TC_H_MIN(parent) - 1;

	if (parent == TC_H_ROOT)
		return &q->rate;
	if (!q->bands.used || q->bands.mqprio ||
	    TC_H_MAJ(parent) != q->bands.handle || band >= q->bands.num)
		return NULL;

	return &q->bands.rates[band];
}

static int ppe_qd_tbf(struct ppe_port *port, struct ppe_qd *q,
		      const struct tc_tbf_qopt_offload *opt)
{
	const struct psched_ratecfg *r = &opt->replace_params.rate;
	struct ppe_qd_rate *rate = ppe_qd_rate_at(q, opt->parent);

	if (!rate) {
		NL_SET_ERR_MSG(opt->extack, "the switch has tbf at the root or in a band of ets or prio");
		return -EOPNOTSUPP;
	}
	if (opt->command == TC_TBF_REPLACE) {
		if (rate->handle != opt->handle)
			*rate = (struct ppe_qd_rate) {
				.handle = opt->handle,
				.before = ppe_qd_sent(port),
			};
		rate->bps = r->rate_bytes_ps * BITS_PER_BYTE;
		rate->burst = opt->replace_params.max_size;
		return 0;
	}
	if (rate->handle != opt->handle)
		return -EOPNOTSUPP;

	switch (opt->command) {
	case TC_TBF_DESTROY:
		*rate = (struct ppe_qd_rate) {};
		return 0;
	case TC_TBF_GRAFT:
		rate->below = opt->child_handle;
		return 0;
	case TC_TBF_STATS:
		if (rate == &q->rate)
			return ppe_qd_stats(port, &rate->before, &opt->stats);
		/* A band has no counters, but tc asks whether it is done here. */
		return q->on ? 0 : -EOPNOTSUPP;
	default:
		return -EOPNOTSUPP;
	}
}

/* An ets or a prio is there, or has other parameters. */
static int ppe_qd_bands_set(struct ppe_port *port, u32 handle, u32 parent,
			    unsigned int num, const u8 *map,
			    const unsigned int *quanta)
{
	struct ppe_qd *q = port->qd;
	struct ppe_qd_bands *b = &q->bands;
	unsigned int i;

	if (parent != TC_H_ROOT &&
	    (!q->rate.handle || TC_H_MAJ(parent) != q->rate.handle))
		return -EOPNOTSUPP;
	if (num > PPE_QD_BANDS)
		return -EOPNOTSUPP;

	if (!b->used || b->handle != handle)
		*b = (struct ppe_qd_bands) {
			.used = true,
			.handle = handle,
			.before = ppe_qd_sent(port),
		};
	b->num = num;
	memcpy(b->map, map, sizeof(b->map));
	for (i = 0; i < num; i++)
		b->quanta[i] = quanta ? quanta[i] : 0;
	/* What was in the bands that are gone goes after them. */
	for (; i < PPE_QD_BANDS; i++) {
		b->below[i] = 0;
		b->rates[i] = (struct ppe_qd_rate) {};
	}

	return 0;
}

static int ppe_qd_graft(struct ppe_qd_bands *b, u8 band, u32 child)
{
	if (band >= b->num)
		return -EOPNOTSUPP;
	b->below[band] = child;

	return 0;
}

static int ppe_qd_ets(struct ppe_port *port, struct ppe_qd *q,
		      const struct tc_ets_qopt_offload *opt)
{
	if (opt->command == TC_ETS_REPLACE)
		return ppe_qd_bands_set(port, opt->handle, opt->parent,
					opt->replace_params.bands,
					opt->replace_params.priomap,
					opt->replace_params.quanta);
	if (!q->bands.used || q->bands.handle != opt->handle)
		return -EOPNOTSUPP;

	switch (opt->command) {
	case TC_ETS_DESTROY:
		q->bands = (struct ppe_qd_bands) {};
		return 0;
	case TC_ETS_GRAFT:
		return ppe_qd_graft(&q->bands, opt->graft_params.band,
				    opt->graft_params.child_handle);
	case TC_ETS_STATS:
		return ppe_qd_stats(port, &q->bands.before, &opt->stats);
	default:
		return -EOPNOTSUPP;
	}
}

static int ppe_qd_prio(struct ppe_port *port, struct ppe_qd *q,
		       const struct tc_prio_qopt_offload *opt)
{
	if (opt->command == TC_PRIO_REPLACE)
		return ppe_qd_bands_set(port, opt->handle, opt->parent,
					opt->replace_params.bands,
					opt->replace_params.priomap, NULL);
	if (!q->bands.used || q->bands.handle != opt->handle)
		return -EOPNOTSUPP;

	switch (opt->command) {
	case TC_PRIO_DESTROY:
		q->bands = (struct ppe_qd_bands) {};
		return 0;
	case TC_PRIO_GRAFT:
		return ppe_qd_graft(&q->bands, opt->graft_params.band,
				    opt->graft_params.child_handle);
	case TC_PRIO_STATS:
		return ppe_qd_stats(port, &q->bands.before, &opt->stats);
	default:
		return -EOPNOTSUPP;
	}
}

/* The class with the highest number goes first. */
static int ppe_qd_mqprio(struct ppe_port *port, struct ppe_qd *q,
			 struct tc_mqprio_qopt_offload *opt)
{
	struct tc_mqprio_qopt *p = &opt->qopt;
	unsigned int i, last = p->num_tc - 1;
	struct ppe_qd_bands *b = &q->bands;
	struct net_device *dev = port->dev;

	if (!p->num_tc) {
		if (b->mqprio)
			*b = (struct ppe_qd_bands) {};
		netdev_reset_tc(dev);
		ppe_port_steer(port);
		return 0;
	}

	if (!(dev->features & NETIF_F_HW_TC)) {
		NL_SET_ERR_MSG(opt->extack, "hw-tc-offload is off");
		return -EOPNOTSUPP;
	}
	if (opt->flags & TC_MQPRIO_F_MIN_RATE) {
		NL_SET_ERR_MSG(opt->extack, "the switch has no least rate for a class");
		return -EOPNOTSUPP;
	}
	if (opt->preemptible_tcs) {
		NL_SET_ERR_MSG(opt->extack, "the switch does not preempt frames");
		return -EOPNOTSUPP;
	}

	*b = (struct ppe_qd_bands) {
		.used = true,
		.mqprio = true,
		.num = p->num_tc,
	};
	for (i = 0; i <= TC_PRIO_MAX; i++)
		b->map[i] = last - min(p->prio_tc_map[i], last);
	for (i = 0; i < p->num_tc; i++) {
		u64 rate = opt->flags & TC_MQPRIO_F_MAX_RATE ?
			   opt->max_rate[i] : 0;

		/* 1 ms, and two of the longest frames */
		if (rate)
			b->rates[last - i] = (struct ppe_qd_rate) {
				.handle = 1,
				.bps = rate * BITS_PER_BYTE,
				.burst = clamp_t(u64, div_u64(rate, 1000),
						 2 * ppe_port_frame(dev->mtu),
						 SZ_1M),
			};
	}

	netdev_set_num_tc(dev, p->num_tc);
	for (i = 0; i < p->num_tc; i++)
		netdev_set_tc_queue(dev, i, p->count[i], p->offset[i]);
	p->hw = TC_MQPRIO_HW_OFFLOAD_TCS;

	return 0;
}

/**
 * ppe_qdisc_setup() - take in what a qdisc says
 * @port: the port
 * @type: what kind of qdisc
 * @data: the details
 *
 * ppe_qdisc_apply() has to follow.
 *
 * Return: 0 or -EOPNOTSUPP.
 */
int ppe_qdisc_setup(struct ppe_port *port, enum tc_setup_type type, void *data)
{
	struct ppe_qd *q = port->qd;

	switch (type) {
	case TC_SETUP_ROOT_QDISC:
		q->unknown = false;
		return 0;
	case TC_SETUP_QDISC_TBF:
		return ppe_qd_tbf(port, q, data);
	case TC_SETUP_QDISC_ETS:
		return ppe_qd_ets(port, q, data);
	case TC_SETUP_QDISC_PRIO:
		return ppe_qd_prio(port, q, data);
	case TC_SETUP_QDISC_MQPRIO:
		return ppe_qd_mqprio(port, q, data);
	default:
		return -EOPNOTSUPP;
	}
}

/**
 * ppe_qdisc_forget() - tc stops or starts to say what happens to the qdiscs
 * @port: the port
 * @root: there is one at the root
 *
 * It does not say what has happened before, except for an mqprio.
 */
void ppe_qdisc_forget(struct ppe_port *port, bool root)
{
	struct ppe_qd *q = port->qd;

	ppe_qdisc_stop(port);
	q->unknown = root;
	q->rate = (struct ppe_qd_rate) {};
	if (!q->bands.mqprio)
		q->bands = (struct ppe_qd_bands) {};
}

int ppe_qdisc_init(struct ppe_port *port)
{
	port->qd = devm_kzalloc(port->ppe->dev, sizeof(*port->qd), GFP_KERNEL);

	return port->qd ? 0 : -ENOMEM;
}
