// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Samples of the frames that a rule of tc is about, or of all that leaves by a port, also
 * of what the switch forwards by itself. The switch copies all of these to the host or
 * none. So a timer reads their counter, has them copied when the next sample is due, and
 * the first copy to arrive ends that. A sample tells how many frames it stands for: with
 * more than one due per millisecond these are more than the user has asked for.
 *
 * It is the mirror that copies. The classifier has a command for it too, but a frame on its
 * way into the shaper would then go to the host itself.
 */

#include <linux/etherdevice.h>
#include <linux/hrtimer.h>
#include <linux/if_vlan.h>
#include <linux/module.h>
#include <linux/random.h>
#include <net/flow_offload.h>
#include <net/psample.h>

#include "ppe_acl.h"
#include "ppe_port.h"
#include "ppe_tc.h"

/*
 * The time between two looks at a counter, in ns. The least of it limits what the host
 * spends on samples.
 */
#define PPE_SAMPLE_WAIT_MIN	NSEC_PER_MSEC
#define PPE_SAMPLE_WAIT_MAX	(100 * NSEC_PER_MSEC)
/* Counters are compared by their difference, up to twice the rate and what is late. */
#define PPE_SAMPLE_RATE_MAX	BIT(29)

/**
 * struct ppe_sampler - samples of what one rule matches
 * @ppe: the packet engine
 * @port: the port that has the rule
 * @turn: those that have to take turns with this one
 * @group: where samples go
 * @report: psample_sample_packet()
 * @put: psample_group_put()
 * @rate: one sample for so many frames
 * @trunc: so many bytes of a frame at most
 * @out: it is for what leaves by the port, and the classifier has no part in it
 * @at: first entries of the rule and its copies
 * @does: what these do if no sample is due
 * @n: their number
 * @timer: looks at the counter, and stands still while the frames are copied. This and
 *	   what follows is covered by the lock of @turn, and so are the entries' actions.
 * @ended: the rule is about to go
 * @last: frames up to the last sample
 * @next: frames up to the next one
 * @seen: frames up to the last look
 * @looked: when that was, in ns
 */
struct ppe_sampler {
	struct ppe *ppe;
	const struct ppe_port *port;
	struct ppe_sampling *turn;
	struct psample_group *group;
	typeof(&psample_sample_packet) report;
	typeof(&psample_group_put) put;
	u32 rate;
	u32 trunc;
	bool out;
	u16 at[PPE_RULE_COPIES];
	struct ppe_acl_action does[PPE_RULE_COPIES];
	unsigned int n;
	struct hrtimer timer;
	bool ended;
	u32 last;
	u32 next;
	u32 seen;
	u64 looked;
};

static u32 ppe_sample_frames(const struct ppe_sampler *s)
{
	u32 w[PPE_TBL_MAX_WORDS], n = 0;
	unsigned int i;

	if (s->out) {
		ppe_tbl_read(s->ppe, PPE_TBL_PORT_TX_CNT, s->port->id, w);
		return w[0];
	}
	for (i = 0; i < s->n; i++)
		n += ppe_acl_hits(s->ppe, s->at[i]);

	return n;
}

static void ppe_sample_arm(struct ppe_sampler *s, bool on)
{
	unsigned int i;

	if (s->out)
		ppe_reg_update(s->ppe, PPE_TBL_PORT_MIRROR, s->port->id,
			       PPE_PORT_MIRROR_OUT,
			       on ? PPE_PORT_MIRROR_OUT : 0);
	for (i = 0; i < s->n; i++) {
		s->does[i].mirror = on;
		ppe_acl_act(s->ppe, s->at[i], &s->does[i]);
	}
}

/* Look again when the next sample is due, if frames keep coming as they did. */
static void ppe_sample_wait(struct ppe_sampler *s, u32 frames)
{
	u64 now = ktime_get_ns(), wait = PPE_SAMPLE_WAIT_MAX, since;
	u32 moved = frames - s->seen;

	if (moved) {
		/* It is longer if the rule has waited for a frame to copy. */
		since = min(now - s->looked, PPE_SAMPLE_WAIT_MAX);
		wait = clamp(div_u64((s->next - frames) * since, moved),
			     PPE_SAMPLE_WAIT_MIN, PPE_SAMPLE_WAIT_MAX);
	}
	s->seen = frames;
	s->looked = now;
	hrtimer_start(&s->timer, ns_to_ktime(wait), HRTIMER_MODE_REL_SOFT);
}

/* What has been copied until now needs a moment to arrive. */
static void ppe_sample_stop(struct ppe_sampling *t, u64 now)
{
	ppe_sample_arm(t->who, false);
	t->who = NULL;
	t->from = now + PPE_SAMPLE_WAIT_MIN;
}

/*
 * A copy does not tell which rule it is from. So only one at a time has frames copied,
 * and one whose frames do not come lets the next have its turn.
 */
static enum hrtimer_restart ppe_sample_timer(struct hrtimer *timer)
{
	struct ppe_sampler *s = container_of(timer, struct ppe_sampler, timer);
	struct ppe_sampling *t = s->turn;
	u64 now = ktime_get_ns();
	u32 frames;

	guard(spinlock)(&t->lock);

	if (s->ended)
		return HRTIMER_NORESTART;
	frames = ppe_sample_frames(s);
	if ((s32)(s->next - frames) > 0) {
		ppe_sample_wait(s, frames);
		return HRTIMER_NORESTART;
	}
	if (now >= t->from && !t->who) {
		t->who = s;
		t->from = now + PPE_SAMPLE_WAIT_MIN;
		ppe_sample_arm(s, true);
		return HRTIMER_NORESTART;
	}
	if (now >= t->from) {
		hrtimer_start(&t->who->timer,
			      ns_to_ktime(2 * PPE_SAMPLE_WAIT_MIN),
			      HRTIMER_MODE_REL_SOFT);
		ppe_sample_stop(t, now);
	}
	hrtimer_start(timer, ns_to_ktime(PPE_SAMPLE_WAIT_MIN),
		      HRTIMER_MODE_REL_SOFT);

	return HRTIMER_NORESTART;
}

/* Returns how many frames the copy stands for. */
static u32 ppe_sample_take(struct ppe_sampler *s)
{
	u32 frames, n;

	ppe_sample_stop(s->turn, ktime_get_ns());
	frames = ppe_sample_frames(s);
	n = max(frames - s->last, 1U);
	s->last = frames;

	/* Traffic has patterns, so the distance is random. Its mean is the rate. */
	s->next += 1 + get_random_u32_below(2 * s->rate - 1);
	if ((s32)(s->next - frames) < 0)
		s->next = frames;
	ppe_sample_wait(s, frames);

	return n;
}

/**
 * ppe_sample_rx() - a copy has arrived
 * @ppe: the packet engine
 * @port: number of the port that the frame came in by, 0 for one of the host
 * @out: it is a copy of one that leaves
 * @skb: the copy, from its first byte on
 */
void ppe_sample_rx(struct ppe *ppe, unsigned int port, bool out,
		   struct sk_buff *skb)
{
	struct psample_metadata md = {};
	const struct net_device *in;
	struct ppe_sampling *t;
	struct ppe_sampler *s;
	u32 frames = 0;

	if (port >= PPE_VPORTS || (!out && port >= PPE_PORTS))
		goto out;
	t = &ppe->sampling[out ? PPE_PORTS : port];
	scoped_guard(spinlock, &t->lock) {
		s = t->who;
		if (s)
			frames = ppe_sample_take(s);
	}
	if (!s)
		goto out;

	in = port < PPE_PORTS ? ppe->ports[port] :
				rcu_dereference_bh(ppe->lanes[port].dev);
	if (in)
		md.in_ifindex = in->ifindex;
	if (out)
		md.out_ifindex = s->port->dev->ifindex;
	skb->protocol = eth_type_trans(skb, s->port->dev);
	__skb_push(skb, ETH_HLEN);
	md.trunc_size = min(s->trunc, skb->len);
	s->report(s->group, skb, frames, &md);
out:
	dev_consume_skb_any(skb);
}

/**
 * ppe_sample_new() - get what it takes to sample
 * @port: port whose rule it is
 * @out: the rule is for what leaves
 * @e: the action
 * @extack: for the reason of a refusal
 *
 * psample is a module that comes with the action. A driver that is built in can only
 * ask for its functions.
 *
 * Return: the sampler, or an error pointer.
 */
struct ppe_sampler *ppe_sample_new(const struct ppe_port *port, bool out,
				   const struct flow_action_entry *e,
				   struct netlink_ext_ack *extack)
{
	typeof(&psample_group_take) take;
	struct ppe *ppe = port->ppe;
	struct ppe_sampler *s;

	if (e->sample.rate > PPE_SAMPLE_RATE_MAX) {
		NL_SET_ERR_MSG(extack, "samples are too far apart for the counters");
		return ERR_PTR(-EOPNOTSUPP);
	}
	s = kzalloc_obj(*s);
	if (!s)
		return ERR_PTR(-ENOMEM);
	s->report = symbol_get(psample_sample_packet);
	s->put = symbol_get(psample_group_put);
	take = symbol_get(psample_group_take);
	if (!s->report || !s->put || !take) {
		if (take)
			symbol_put(psample_group_take);
		if (s->put)
			symbol_put(psample_group_put);
		if (s->report)
			symbol_put(psample_sample_packet);
		kfree(s);
		return ERR_PTR(-EOPNOTSUPP);
	}
	s->group = e->sample.psample_group;
	take(s->group);
	symbol_put(psample_group_take);

	s->ppe = ppe;
	s->port = port;
	s->out = out;
	s->turn = &ppe->sampling[out ? PPE_PORTS : port->id];
	s->rate = e->sample.rate;
	s->trunc = e->sample.truncate ? e->sample.trunc_size : U32_MAX;
	hrtimer_setup(&s->timer, ppe_sample_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_SOFT);

	return s;
}

/**
 * ppe_sample_start() - the rule is in the switch
 * @s: its sampler
 * @at: first entries of the rule and its copies
 * @n: their number, 0 for what leaves
 */
void ppe_sample_start(struct ppe_sampler *s, const u16 *at, unsigned int n)
{
	unsigned int i;

	guard(spinlock_bh)(&s->turn->lock);
	for (i = 0; i < n; i++) {
		s->at[i] = at[i];
		ppe_entry_get(s->ppe, ACL_ACTION, at[i], acl_action, &s->does[i]);
	}
	s->n = n;
	s->last = ppe_sample_frames(s);
	s->seen = s->last;
	s->looked = ktime_get_ns();
	s->next = s->last + 1 + get_random_u32_below(2 * s->rate - 1);
	hrtimer_start(&s->timer, ns_to_ktime(PPE_SAMPLE_WAIT_MIN),
		      HRTIMER_MODE_REL_SOFT);
}

/* Nothing touches the rule's entries after this. */
void ppe_sample_end(struct ppe_sampler *s)
{
	struct ppe_sampling *t = s->turn;

	scoped_guard(spinlock_bh, &t->lock) {
		s->ended = true;
		if (t->who == s)
			ppe_sample_stop(t, ktime_get_ns());
	}
	hrtimer_cancel(&s->timer);
	synchronize_net();
	s->put(s->group);
	symbol_put(psample_group_put);
	symbol_put(psample_sample_packet);
	kfree(s);
}
