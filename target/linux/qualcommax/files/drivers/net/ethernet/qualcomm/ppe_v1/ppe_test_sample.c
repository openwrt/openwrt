// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Samples that tc takes of what the switch forwards by itself. A sample is a frame as it was
 * on the wire, belongs to the rule that has met it, and stands for all frames of that rule
 * since the last one. So what the samples of a rule say has to add up to what was sent.
 */

#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/kprobes.h>
#include <linux/kthread.h>
#include <linux/pkt_cls.h>
#include <linux/rtnetlink.h>
#include <net/psample.h>

#include "ppe_edma.h"
#include "ppe_queue.h"
#include "ppe_tc.h"
#include "ppe_test_rule.h"

/* Of a long frame only this much is compared. */
/* The longest that is waited for samples: a starved guest gets 10 of them in a second. */
#define PPE_TEST_SAMPLE_TIME	(60 * HZ)
#define PPE_TEST_SAMPLED	64
#define PPE_TEST_SAMPLES	600
/* The VLAN of a frame says which rule it is for, and the MAC address where it goes. */
#define PPE_TEST_SAMPLE_BR	4

/**
 * struct ppe_test_sample - what psample was given
 * @group: number of the group
 * @frames: how many the sample stands for
 * @len: length of the frame
 * @trunc: so much of it is for the user
 * @in: device it came in by, or 0
 * @out: device it leaves by, or 0
 * @sent: frames that had been sent by then
 * @at: when that was, in ns
 * @data: how the frame begins
 */
struct ppe_test_sample {
	u32 group;
	u32 frames;
	u32 len;
	u32 trunc;
	int in;
	int out;
	u32 sent;
	u64 at;
	u8 data[PPE_TEST_SAMPLED];
};

/**
 * struct ppe_test_samples - ports whose frames are sampled
 * @kp: looks at what psample is given
 * @n: the network
 * @got: the samples
 * @num: how many, those that found no room as well
 * @sent: frames sent
 * @group: a group of psample that the test has too
 * @buf: a frame
 */
struct ppe_test_samples {
	struct kprobe kp;
	struct ppe_test_net *n;
	struct ppe_test_sample *got;
	atomic_t num;
	atomic_t sent;
	struct psample_group *group;
	u8 buf[1514];
};

static int ppe_test_sample_seen(struct kprobe *kp, struct pt_regs *regs)
{
	struct ppe_test_samples *s = container_of(kp, struct ppe_test_samples, kp);
	const struct psample_group *group = (void *)regs_get_kernel_argument(regs, 0);
	const struct sk_buff *skb = (void *)regs_get_kernel_argument(regs, 1);
	const struct psample_metadata *md = (void *)regs_get_kernel_argument(regs, 3);
	unsigned int i = atomic_inc_return(&s->num) - 1;
	struct ppe_test_sample *got = &s->got[i];

	if (i >= PPE_TEST_SAMPLES)
		return 0;
	*got = (struct ppe_test_sample) {
		.group = group->group_num,
		.frames = regs_get_kernel_argument(regs, 2),
		.len = skb->len,
		.trunc = md->trunc_size,
		.in = md->in_ifindex,
		.out = md->out_ifindex,
		.sent = atomic_read(&s->sent),
		.at = ktime_get_mono_fast_ns(),
	};
	memcpy(got->data, skb->data, min(skb_headlen(skb), PPE_TEST_SAMPLED));

	return 0;
}

static void ppe_test_sample_mac(u8 *mac, unsigned int port)
{
	const u8 a[ETH_ALEN] = { 0x02, 0x00, 0x5e, 0x10, 0x00, port };

	ether_addr_copy(mac, a);
}

/*
 * Send frame number @id from one port to another, all others if @to is 0. A tag with
 * number 0 is one that only has a priority.
 */
static void ppe_test_sample_send(struct ppe_test_samples *s, unsigned int from,
				 unsigned int to, int stag, int ctag, u32 id,
				 unsigned int len)
{
	struct ppe_model *m = s->n->hw->m;
	__be16 *w = (__be16 *)(s->buf + 2 * ETH_ALEN);
	struct ppe_model_fwd f = {};

	memset(s->buf, 0, PPE_TEST_SAMPLED);
	if (to)
		ppe_test_sample_mac(s->buf, to);
	else
		eth_broadcast_addr(s->buf);
	ppe_test_sample_mac(s->buf + ETH_ALEN, from);
	if (stag >= 0) {
		*w++ = htons(ETH_P_8021AD);
		*w++ = htons(stag);
	}
	if (ctag >= 0) {
		*w++ = htons(ETH_P_8021Q);
		*w++ = htons(ctag);
	}
	*w++ = htons(PPE_TEST_ETYPE);
	*w++ = htons(id >> 16);
	*w++ = htons(id);
	atomic_inc(&s->sent);
	KUNIT_ASSERT_TRUE(s->n->test,
			  ppe_test_wait(ppe_model_l2_rx(m, from, s->buf, len,
							PPE_HOST_RXDESC(0), &f)));
	scoped_guard(spinlock_irqsave, &m->lock)
		__skb_queue_purge(&m->edma.out);
}

/* The number of a frame that a sample shows */
static u32 ppe_test_sample_id(const struct ppe_test_sample *got)
{
	const __be16 *w = (const __be16 *)(got->data + 2 * ETH_ALEN);

	while (eth_type_vlan(*w))
		w += 2;

	return ntohs(w[1]) << 16 | ntohs(w[2]);
}

static struct ppe_test_tcf ppe_test_sample_rule(bool out, u32 rate, u32 group)
{
	return (struct ppe_test_tcf) {
		.out = out,
		.proto = ETH_P_ALL,
		.pref = 1,
		.act[0] = { .what = PPE_TEST_SAMPLE, .val = rate, .group = group },
		.acts = 1,
	};
}

static void ppe_test_sample_add(struct ppe_test_samples *s, unsigned int port,
				const struct ppe_test_tcf *f)
{
	KUNIT_ASSERT_EQ_MSG(s->n->test, ppe_test_tcf(s->n, port, f, TCA_CLS_FLAGS_SKIP_SW, true),
			    0, "%s", s->n->why);
}

static void ppe_test_sample_del(struct ppe_test_samples *s, unsigned int port,
				const struct ppe_test_tcf *f)
{
	KUNIT_ASSERT_EQ(s->n->test, ppe_test_tcf(s->n, port, f, 0, false), 0);
}

static void ppe_test_sample_clear(struct ppe_test_samples *s)
{
	ppe_test_settled(s->n);
	atomic_set(&s->num, 0);
	atomic_set(&s->sent, 0);
}

/* Copies are made for nobody. */
static void ppe_test_sample_off(struct ppe_test_samples *s, const char *what)
{
	struct ppe_test_net *n = s->n;
	struct ppe_acl_action a;
	unsigned int i;

	for (i = 0; i < PPE_PORTS; i++)
		KUNIT_EXPECT_EQ_MSG(n->test, *ppe_model_entry(n->hw->m, PPE_TBL_PORT_MIRROR, i), 0,
				    "%s: port %u", what, i);
	for (i = 0; i < n->hw->ppe->tbl[PPE_TBL_ACL_ACTION].count; i++) {
		ppe_unpack_acl_action(ppe_model_entry(n->hw->m, PPE_TBL_ACL_ACTION, i), &a);
		KUNIT_EXPECT_EQ_MSG(n->test, a.mirror + 0, 0, "%s: entry %u", what, i);
	}
}

static void ppe_test_sample_blind(void *data)
{
	struct ppe_test_samples *s = data;

	unregister_kprobe(&s->kp);
}

static struct ppe_test_samples *ppe_test_samples_start(struct kunit *test)
{
	/* A bridge that has nothing to say */
	static const struct ppe_test_attr attr[] = {
		PPE_TEST_U32(IFLA_BR_FORWARD_DELAY, 0), PPE_TEST_U32(IFLA_BR_STP_STATE, 0),
		PPE_TEST_U8(IFLA_BR_MCAST_SNOOPING, 0),
	};
	struct ppe_test_samples *s;
	unsigned int p;

	if (!IS_ENABLED(CONFIG_KPROBES) || !IS_ENABLED(CONFIG_NET_ACT_SAMPLE) ||
	    !IS_BUILTIN(CONFIG_PSAMPLE))
		kunit_skip(test, "needs KPROBES, NET_ACT_SAMPLE and PSAMPLE");

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->got = kunit_kcalloc(test, PPE_TEST_SAMPLES, sizeof(*s->got), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->got);
	s->n = ppe_test_net_start(test, 0xe);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(s->n, PPE_TEST_SAMPLE_BR, "bridge", attr,
						ARRAY_SIZE(attr), NULL), 0);
	for (p = 1; p <= 3; p++) {
		struct net_device *dev = ppe_test_net_port(s->n, p);

		KUNIT_ASSERT_TRUE(test, ppe_test_hw_tc(dev, true));
		KUNIT_ASSERT_EQ(test, ppe_test_qdisc(s->n, dev, TC_H_CLSACT,
						     TC_H_MAKE(TC_H_CLSACT, 0), "clsact", 0, NULL,
						     0, NLM_F_CREATE | NLM_F_EXCL), 0);
		ppe_test_join(s->n, dev, s->n->dev[PPE_TEST_SAMPLE_BR]);
	}
	ppe_test_links(s->n);
	for (p = 1; p <= 3; p++)
		ppe_test_sample_send(s, p, 0, -1, -1, 0, 64);
	s->group = psample_group_get(&init_net, 7);
	KUNIT_ASSERT_NOT_NULL(test, s->group);
	s->kp.symbol_name = "psample_sample_packet";
	s->kp.pre_handler = ppe_test_sample_seen;
	KUNIT_ASSERT_EQ(test, register_kprobe(&s->kp), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ppe_test_sample_blind, s), 0);
	ppe_test_sample_clear(s);

	return s;
}

/* The kernel lets go of a rule some time after it is gone. */
static bool ppe_test_sample_users(struct ppe_test_samples *s, u32 num)
{
	return ppe_test_wait(READ_ONCE(s->group->refcount) == num);
}

static void ppe_test_samples_stop(struct ppe_test_samples *s)
{
	struct ppe_test_hw *hw = s->n->hw;

	ppe_test_sample_off(s, "at the end");
	/* The rules have given back what they took. */
	KUNIT_EXPECT_TRUE(s->n->test, ppe_test_sample_users(s, 1));
	psample_group_put(s->group);
	ppe_test_net_stop(s->n);
	ppe_test_hw_remove(hw);
}

/* What the samples of one rule have to be */
struct ppe_test_expect {
	u32 group;
	u32 rate;
	u32 trunc;
	unsigned int in;
	unsigned int out;
	unsigned int len;
};

static int ppe_test_sample_dev(struct ppe_test_samples *s, unsigned int port)
{
	return port ? ppe_test_net_port(s->n, port)->ifindex : 0;
}

/*
 * The number of a frame is also how many were sent before it. Those of a sample are counted
 * up to one that has been sent by then.
 */
static void ppe_test_sample_check(struct ppe_test_samples *s, const struct ppe_test_expect *e,
				  const char *what)
{
	unsigned int i, num = min(atomic_read(&s->num), PPE_TEST_SAMPLES), bad = 0;
	struct kunit *test = s->n->test;
	u64 sum = 0;

	for (i = 0; i < num; i++) {
		const struct ppe_test_sample *got = &s->got[i];
		u32 id = ppe_test_sample_id(got);

		sum += got->frames;
		if (got->group == e->group && got->in == ppe_test_sample_dev(s, e->in) &&
		    got->out == ppe_test_sample_dev(s, e->out) && got->len == e->len &&
		    got->trunc == min(e->trunc ?: U32_MAX, e->len) && sum > id &&
		    sum <= got->sent &&
		    /* One in a ms at most, but a slow guest can get some of them at once. */
		    (i < 8 || got->at - s->got[i - 8].at > NSEC_PER_MSEC * 4))
			continue;
		if (bad++ > 2)
			continue;
		KUNIT_FAIL(test, "%s: sample %u of frame %u, %u sent, says %llu, %d to %d, group %u, %u of %u bytes",
			   what, i, id, got->sent, sum, got->in, got->out, got->group, got->trunc,
			   got->len);
	}
	KUNIT_EXPECT_GT_MSG(test, num, 0, "%s: no samples", what);
	if (!num)
		return;
	KUNIT_EXPECT_GE_MSG(test, sum, (u64)e->rate * num * 2 / 3,
			    "%s: %u samples of %llu frames", what, num, sum);
	/* There is one per millisecond at most. */
	if (e->rate >= 100)
		KUNIT_EXPECT_LE_MSG(test, sum, (u64)e->rate * num * 2,
				    "%s: %u samples of %llu frames", what, num, sum);
}

/* Send until there are 120 samples, or for as long as is waited for them. Returns the frames. */
static u32 ppe_test_sample_run(struct ppe_test_samples *s, unsigned int from, unsigned int to,
			       unsigned int rate, unsigned int len)
{
	unsigned long end = jiffies + PPE_TEST_SAMPLE_TIME;
	u32 id = 0;

	while (atomic_read(&s->num) < 120 && time_before(jiffies, end)) {
		ppe_test_sample_send(s, from, to, -1, -1, id++, len);
		/* A starved guest sleeps for ms, and gets one sample for all of a turn. */
		if (!(id % DIV_ROUND_UP(rate, 5)))
			usleep_range(20, 40);
	}

	return id;
}

/* One of so many, of what comes in and of what leaves, with all that a rule may do then */
static void ppe_test_sample_counts(struct kunit *test)
{
	static const struct {
		const char *what;
		bool out;
		u32 rate, trunc;
		unsigned int len;
		int then;
	} run[] = {
		{ "all that comes in", false, 1, 0, 64, -1 },
		{ "one of 3", false, 3, 32, 64, PPE_TEST_PASS },
		{ "one of 100", false, 100, 128, 1514, -1 },
		{ "one of 5 that are dropped", false, 5, 0, 64, PPE_TEST_DROP },
		{ "one of 5 for the host", false, 5, 0, 64, PPE_TEST_TRAP },
		{ "one of 5 sent elsewhere", false, 5, 0, 64, PPE_TEST_TO },
		{ "one of 5 with a limit", false, 5, 0, 64, PPE_TEST_LIMIT },
		{ "all that leaves", true, 1, 0, 64, -1 },
		{ "one of 100 that leave", true, 100, 100, 1000, -1 },
	};
	struct ppe_test_samples *s = ppe_test_samples_start(test);
	struct ppe_test_counted c;
	unsigned int i;
	u32 sent;

	for (i = 0; i < ARRAY_SIZE(run); i++) {
		struct ppe_test_tcf f = ppe_test_sample_rule(run[i].out, run[i].rate, 7);
		const struct ppe_test_expect e = {
			.group = 7, .rate = run[i].rate, .trunc = run[i].trunc, .in = 1,
			.out = run[i].out ? 2 : 0, .len = run[i].len,
		};

		f.act[0].trunc = run[i].trunc;
		if (run[i].then >= 0)
			f.act[f.acts++] = (struct ppe_test_act) {
				.what = run[i].then, .rate = 1000, .burst = 2000,
				/* A port, but the largest frame for a meter */
				.val = run[i].then == PPE_TEST_TO ? 3 : 0,
			};
		/* The port's counter wraps while the rule is there. */
		*ppe_model_entry(s->n->hw->m, PPE_TBL_PORT_TX_CNT, 2) = -40;
		ppe_test_sample_clear(s);
		ppe_test_sample_add(s, run[i].out ? 2 : 1, &f);
		sent = ppe_test_sample_run(s, 1, 2, run[i].rate, run[i].len);
		ppe_test_settled(s->n);
		ppe_test_sample_check(s, &e, run[i].what);
		KUNIT_EXPECT_GE_MSG(test, atomic_read(&s->num), 120, "%s: %u frames",
				    run[i].what, sent);
		c = ppe_test_tcf_get(s->n, run[i].out ? 2 : 1, &f);
		KUNIT_EXPECT_TRUE(test, c.in_hw);
		if (!run[i].out)
			KUNIT_EXPECT_EQ_MSG(test, c.packets, sent, "%s", run[i].what);
		ppe_test_sample_del(s, run[i].out ? 2 : 1, &f);
		ppe_test_sample_off(s, run[i].what);
	}
	ppe_test_samples_stop(s);
}

/* A sample has all tags of the frame. */
static void ppe_test_sample_tags(struct kunit *test)
{
	static const struct {
		int stag, ctag;
	} tags[] = {
		{ -1, -1 }, { -1, 5 }, { -1, 0xe000 }, { 9, -1 }, { 0x7009, 5 }, { 0, 0x3005 },
	};
	struct ppe_test_samples *s = ppe_test_samples_start(test);
	unsigned int i, out;

	for (out = 0; out < 2; out++) {
		struct ppe_test_tcf f = ppe_test_sample_rule(out, 1, 7);

		ppe_test_sample_add(s, out ? 2 : 1, &f);
		for (i = 0; i < ARRAY_SIZE(tags); i++) {
			unsigned long end = jiffies + PPE_TEST_SAMPLE_TIME;

			ppe_test_sample_clear(s);
			while (!atomic_read(&s->num) && time_before(jiffies, end)) {
				ppe_test_sample_send(s, 1, 2, tags[i].stag, tags[i].ctag, 77, 64);
				usleep_range(200, 400);
			}
			ppe_test_settled(s->n);
			KUNIT_ASSERT_GT_MSG(test, atomic_read(&s->num), 0, "tags %x %x",
					    tags[i].stag, tags[i].ctag);
			KUNIT_EXPECT_MEMEQ_MSG(test, s->got[0].data, s->buf, PPE_TEST_SAMPLED,
					       "tags %x %x, %s", tags[i].stag, tags[i].ctag,
					       out ? "leaves" : "comes in");
		}
		ppe_test_sample_del(s, out ? 2 : 1, &f);
	}
	ppe_test_samples_stop(s);
}

/*
 * Rules that take turns: those of a port, and all that are for frames that leave. Each gets
 * samples, of its own frames, and one that meets no frames holds up nobody. A copy that is
 * later than a millisecond is taken for one of the next rule, which a busy machine that
 * runs this may bring about.
 */
static void ppe_test_sample_turns(struct kunit *test)
{
	static const struct {
		bool out;
		unsigned int port;
		u16 vid;
		u32 rate;
	} rule[2][4] = {
		{ { false, 1, 5, 1 }, { false, 1, 6, 10 }, { false, 1, 7, 10 },
		  { false, 1, 8, 1 } },
		{ { true, 2, 0, 1 }, { true, 3, 0, 10 }, { true, 1, 0, 1 }, { } },
	};
	struct ppe_test_samples *s = ppe_test_samples_start(test);
	struct ppe_test_tcf *f = kunit_kcalloc(test, 4, sizeof(*f), GFP_KERNEL);
	unsigned int run, i, k, num, wrong;
	unsigned long end;

	KUNIT_ASSERT_NOT_NULL(test, f);
	for (run = 0; run < 2; run++) {
		unsigned int rules = run ? 3 : 4, got[4] = {};
		u32 sent[4] = {}, id = 0;
		u64 sum[4] = {};

		for (i = 0; i < rules; i++) {
			f[i] = ppe_test_sample_rule(run, rule[run][i].rate, 20 + i);
			f[i].pref = i + 1;
			if (!run) {
				f[i].flower = true;
				f[i].proto = ETH_P_8021Q;
				f[i].key[0] = (struct ppe_test_key) {
					.type = TCA_FLOWER_KEY_ETH_TYPE, .len = 2,
				};
				*(__be16 *)f[i].key[0].val = htons(ETH_P_8021Q);
				f[i].key[1] = (struct ppe_test_key) {
					.type = TCA_FLOWER_KEY_VLAN_ID, .len = 2,
				};
				*(u16 *)f[i].key[1].val = rule[run][i].vid;
				f[i].keys = 2;
			}
		}
		ppe_test_sample_clear(s);
		for (i = 0; i < rules; i++)
			ppe_test_sample_add(s, rule[run][i].port, &f[i]);

		/* Nothing for the last rule. The first one has no more after some time. */
		end = jiffies + PPE_TEST_SAMPLE_TIME;
		while (atomic_read(&s->num) < 300 && time_before(jiffies, end)) {
			i = id % (rules - 1);
			if (!i && atomic_read(&s->num) > 100)
				i = 1;
			sent[i]++;
			if (run)
				ppe_test_sample_send(s, 1, i + 2, -1, -1, i << 24 | id++, 64);
			else
				ppe_test_sample_send(s, 1, 2, -1, rule[run][i].vid,
						     i << 24 | id++, 64);
			usleep_range(20, 40);
		}
		ppe_test_settled(s->n);

		num = min(atomic_read(&s->num), PPE_TEST_SAMPLES);
		for (k = 0, wrong = 0; k < num; k++) {
			const struct ppe_test_sample *g = &s->got[k];

			i = g->group - 20;
			KUNIT_ASSERT_LT(test, i, rules);
			got[i]++;
			sum[i] += g->frames;
			wrong += ppe_test_sample_id(g) >> 24 != i;
			KUNIT_EXPECT_EQ(test, g->in, ppe_test_sample_dev(s, 1));
			KUNIT_EXPECT_EQ(test, g->out,
					ppe_test_sample_dev(s, run ? rule[run][i].port : 0));
		}
		kunit_info(test, "%u samples, %u of the wrong rule: %u of %u, %u of %u, %u of %u\n",
			   num, wrong, got[0], sent[0], got[1], sent[1], got[2], sent[2]);
		KUNIT_EXPECT_LE(test, wrong * 20, num);
		for (i = 0; i < rules; i++) {
			if (i == rules - 1) {
				KUNIT_EXPECT_LE(test, got[i] * 20, num);
			} else {
				KUNIT_EXPECT_GE(test, got[i], 15);
				/* A copy for the wrong rule stands for a frame at least. */
				KUNIT_EXPECT_LE(test, sum[i], sent[i] + wrong);
			}
			ppe_test_sample_del(s, rule[run][i].port, &f[i]);
		}
		ppe_test_sample_off(s, "without rules");
	}
	ppe_test_samples_stop(s);
}

/* Does the switch copy what the rule at port 1, or the one for frames to port 2, meets? */
static bool ppe_test_sample_armed(struct ppe_test_samples *s, bool out)
{
	struct ppe_acl_action a;
	unsigned int i;

	if (out)
		return *ppe_model_entry(s->n->hw->m, PPE_TBL_PORT_MIRROR, 2) & PPE_PORT_MIRROR_OUT;
	for (i = 0; i < s->n->hw->ppe->tbl[PPE_TBL_ACL_ACTION].count; i++) {
		ppe_unpack_acl_action(ppe_model_entry(s->n->hw->m, PPE_TBL_ACL_ACTION, i), &a);
		if (a.mirror)
			return true;
	}

	return false;
}

/* A copy arrives, for whomever */
static void ppe_test_sample_stray(struct ppe_test_samples *s, unsigned int port, u8 code)
{
	const struct ppe_model_rx info = { .port = port, .cpu_code = code };

	KUNIT_EXPECT_TRUE(s->n->test, ppe_model_edma_rx(s->n->hw->m, PPE_HOST_RXDESC(0), s->buf,
							64, &info));
}

/* A rule for every frame, off the stack */
static const struct ppe_test_tcf *ppe_test_sample_kept(struct kunit *test, bool out)
{
	const struct ppe_test_tcf f = ppe_test_sample_rule(out, 1, 7);
	struct ppe_test_tcf *kept = kunit_kmalloc(test, sizeof(f), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, kept);
	*kept = f;

	return kept;
}

/* A rule goes while it waits, while frames are copied for it, and just before a copy comes. */
static void ppe_test_sample_end(struct kunit *test)
{
	struct ppe_test_samples *s = ppe_test_samples_start(test);
	struct ppe_port *port = netdev_priv(ppe_test_net_port(s->n, 1));
	struct rtnl_link_stats64 was, is;
	const struct ppe_test_tcf *rules[2], *f;
	unsigned int out, i;

	for (i = 0; i < 2; i++)
		rules[i] = ppe_test_sample_kept(test, i);

	for (out = 0; out < 2; out++) {
		const char *what = out ? "what leaves" : "what comes in";

		f = rules[out];
		ppe_test_sample_add(s, 1 + out, f);
		KUNIT_EXPECT_TRUE(test, ppe_test_sample_users(s, 3));
		ppe_test_sample_del(s, 1 + out, f);
		ppe_test_sample_off(s, what);

		ppe_test_sample_add(s, 1 + out, f);
		ppe_test_sample_send(s, 1, 2, -1, -1, 0, 64);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(ppe_test_sample_armed(s, out)), "%s",
				      what);
		ppe_test_sample_del(s, 1 + out, f);
		ppe_test_sample_off(s, what);

		/* Copies for a rule that is gone, and those that no port has */
		ppe_test_sample_clear(s);
		dev_get_stats(port->dev, &was);
		ppe_test_sample_stray(s, 1, out ? EDMA_CODE_COPY_OUT : EDMA_CODE_COPY_IN);
		ppe_test_sample_stray(s, PPE_PORTS, out ? EDMA_CODE_COPY_OUT : EDMA_CODE_COPY_IN);
		ppe_test_settled(s->n);
		KUNIT_EXPECT_EQ(test, atomic_read(&s->num), 0);
		dev_get_stats(port->dev, &is);
		KUNIT_EXPECT_EQ(test, is.rx_packets, was.rx_packets);
		KUNIT_EXPECT_EQ(test, is.rx_dropped, was.rx_dropped);

		/* A frame of the host itself has come in nowhere. */
		ppe_test_sample_add(s, 1 + out, f);
		ppe_test_sample_send(s, 1, 2, -1, -1, 0, 64);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_sample_armed(s, out)));
		ppe_test_sample_stray(s, 0, out ? EDMA_CODE_COPY_OUT : EDMA_CODE_COPY_IN);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(out == atomic_read(&s->num)));
		if (atomic_read(&s->num))
			KUNIT_EXPECT_EQ(test, s->got[0].in, 0);
		ppe_test_sample_del(s, 1 + out, f);
	}

	/* Without frames nothing is copied, however often the rule looks. */
	for (i = 0; i < 2; i++) {
		f = rules[i];
		ppe_test_sample_clear(s);
		ppe_test_sample_add(s, 1 + i, f);
		msleep(250);
		KUNIT_EXPECT_FALSE(test, ppe_test_sample_armed(s, i));
		ppe_test_sample_send(s, 1, 2, -1, -1, 0, 64);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_sample_armed(s, i)));
		ppe_test_sample_send(s, 1, 2, -1, -1, 1, 64);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(atomic_read(&s->num)));
		ppe_test_settled(s->n);
		KUNIT_EXPECT_EQ(test, atomic_read(&s->num), 1);
		KUNIT_EXPECT_EQ(test, s->got[0].frames, 2);
		KUNIT_EXPECT_EQ(test, ppe_test_sample_id(&s->got[0]), 1);
		ppe_test_sample_del(s, 1 + i, f);
	}
	ppe_test_samples_stop(s);
}

static int ppe_test_sample_busy(void *data)
{
	struct ppe_test_samples *s = data;
	u32 id = 0;

	while (!kthread_should_stop()) {
		ppe_test_sample_send(s, 1, 2, -1, -1, id++, 64);
		cond_resched();
	}

	return 0;
}

/* Rules come and go while frames do. */
static void ppe_test_sample_race(struct kunit *test)
{
	struct ppe_test_samples *s = ppe_test_samples_start(test);
	struct task_struct *task;
	unsigned int i;

	task = kthread_run(ppe_test_sample_busy, s, "ppe-samples");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	for (i = 0; i < 120 && test->status != KUNIT_FAILURE; i++) {
		struct ppe_test_tcf f = ppe_test_sample_rule(i & 1, 1, 7);

		if (ppe_test_tcf(s->n, 1 + (i & 1), &f, TCA_CLS_FLAGS_SKIP_SW, true)) {
			KUNIT_FAIL(test, "round %u: %s", i, s->n->why);
			break;
		}
		usleep_range(500, 500 + i * 50);
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(s->n, 1 + (i & 1), &f, 0, false), 0);
	}
	kthread_stop(task);
	ppe_test_settled(s->n);
	KUNIT_EXPECT_GT(test, atomic_read(&s->num), 10);
	ppe_test_samples_stop(s);
}

/* What the switch cannot do is refused with a reason, and leaves nothing behind. */
static void ppe_test_sample_refused(struct kunit *test)
{
	static const struct {
		const char *what;
		bool out;
		int ret;
		unsigned int acts;
		struct ppe_test_act act[2];
		const char *why;
	} no[] = {
		{ "one of 2^29 and one more", false, -EOPNOTSUPP, 2,
		  { { .what = PPE_TEST_SAMPLE, .val = BIT(29) + 1, .group = 7 },
		    { .what = PPE_TEST_PASS } }, "too far apart" },
		{ "the same of what leaves", true, -EOPNOTSUPP, 1,
		  { { .what = PPE_TEST_SAMPLE, .val = BIT(29) + 1, .group = 7 } },
		  "too far apart" },
		{ "samples twice", false, -EBUSY, 2,
		  { { .what = PPE_TEST_SAMPLE, .val = 1, .group = 7 },
		    { .what = PPE_TEST_SAMPLE, .val = 1, .group = 7 } }, "all copies go to" },
		{ "a copy and samples", false, -EBUSY, 2,
		  { { .what = PPE_TEST_COPY, .val = 3 },
		    { .what = PPE_TEST_SAMPLE, .val = 1, .group = 7 } }, "all copies go to" },
		{ "samples and a copy", false, -EBUSY, 2,
		  { { .what = PPE_TEST_SAMPLE, .val = 1, .group = 7 },
		    { .what = PPE_TEST_COPY, .val = 3 } }, "all copies go to" },
		{ "samples behind a meter", false, -EOPNOTSUPP, 2,
		  { { .what = PPE_TEST_LIMIT, .rate = 100000, .burst = 10000 },
		    { .what = PPE_TEST_SAMPLE, .val = 1, .group = 7 } }, "behind a meter" },
		{ "samples of what leaves, and more", true, -EOPNOTSUPP, 2,
		  { { .what = PPE_TEST_SAMPLE, .val = 1, .group = 7 },
		    { .what = PPE_TEST_PASS } }, "is to copy them" },
	};
	struct ppe_test_samples *s = ppe_test_samples_start(test);
	struct ppe_test_net *n = s->n;
	struct ppe_test_tcf *f = kunit_kcalloc(test, 2, sizeof(*f), GFP_KERNEL), *g = f + 1;
	struct ppe_test_fail fail;
	unsigned int i, out;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, f);
	for (i = 0; i < ARRAY_SIZE(no); i++) {
		*f = ppe_test_sample_rule(no[i].out, 1, 7);
		memcpy(f->act, no[i].act, sizeof(no[i].act));
		f->acts = no[i].acts;
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_tcf(n, 1, f, TCA_CLS_FLAGS_SKIP_SW, true),
				    no[i].ret, "%s: %s", no[i].what, n->why);
		KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(n->why, no[i].why), "%s: %s", no[i].what,
					  n->why);
		ppe_test_sample_off(s, no[i].what);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_sample_users(s, 1), "%s", no[i].what);
	}

	/* The largest distance, and copies for a port that is not the host */
	for (out = 0; out < 2; out++) {
		*f = ppe_test_sample_rule(out, BIT(29), 7);
		*g = ppe_test_sample_rule(out, 1, 7);
		g->act[0] = (struct ppe_test_act) { .what = PPE_TEST_COPY, .val = 3 };
		g->pref = 2;
		ppe_test_sample_add(s, 1, f);
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, 2, g, TCA_CLS_FLAGS_SKIP_SW, true), -EBUSY);
		KUNIT_EXPECT_NOT_NULL(test, strstr(n->why, "all copies go to"));
		ppe_test_sample_del(s, 1, f);
		ppe_test_sample_add(s, 2, g);
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, 1, f, TCA_CLS_FLAGS_SKIP_SW, true), -EBUSY);
		KUNIT_EXPECT_NOT_NULL(test, strstr(n->why, "all copies go to"));
		KUNIT_EXPECT_TRUE(test, ppe_test_sample_users(s, 1));
		ppe_test_sample_del(s, 2, g);

		/* No memory for the sampler */
		ppe_test_fail_under(test, &fail, PPE_TEST_SLAB, "ppe_sample_new");
		ret = ppe_test_tcf(n, 1, f, TCA_CLS_FLAGS_SKIP_SW, true);
		KUNIT_EXPECT_EQ(test, ppe_test_fail_stop(&fail), 1);
		KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
		KUNIT_EXPECT_TRUE(test, ppe_test_sample_users(s, 1));
		ppe_test_sample_add(s, 1, f);
		ppe_test_sample_del(s, 1, f);
	}

	/* The switch does not look at what leaves. */
	*f = ppe_test_sample_rule(true, 1, 7);
	f->flower = true;
	KUNIT_EXPECT_EQ(test, ppe_test_tcf(n, 1, f, TCA_CLS_FLAGS_SKIP_SW, true), -EOPNOTSUPP);
	KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(n->why, "what leaves"), "%s", n->why);
	ppe_test_samples_stop(s);
}

/*
 * A copy of what leaves can say that the frame came from a port that is none of the
 * switch's: from an interface, or from its second round. There are no more than PPE_VPORTS.
 */
static void ppe_test_sample_from(struct kunit *test)
{
	static const u16 from[] = { 0, 1, PPE_PORTS - 1, PPE_PORTS, 64, 65, PPE_VPORTS - 1,
				    PPE_VPORTS, U16_MAX };
	struct ppe_test_samples *s = ppe_test_samples_start(test);
	struct ppe_test_tcf f = ppe_test_sample_rule(true, 1, 7);
	struct ppe *ppe = s->n->hw->ppe;
	unsigned int i, out, want = 0;
	struct sk_buff *skb;

	ppe_test_sample_add(s, 2, &f);
	for (i = 0; i < 2 * ARRAY_SIZE(from); i++) {
		const unsigned int port = from[i / 2];

		out = i & 1;
		/* A frame has left, so the next one is to be copied. */
		if (!out && want == i / 2)
			ppe_model_entry(s->n->hw->m, PPE_TBL_PORT_TX_CNT, 2)[0]++;
		KUNIT_ASSERT_TRUE(test, ppe_test_wait(READ_ONCE(ppe->sampling[PPE_PORTS].who)));
		skb = netdev_alloc_skb(ppe_test_net_port(s->n, 2), ETH_ZLEN);
		KUNIT_ASSERT_NOT_NULL(test, skb);
		skb_put_zero(skb, ETH_ZLEN);
		atomic_inc(&s->sent);
		local_bh_disable();
		ppe_sample_rx(ppe, port, out, skb);
		local_bh_enable();
		/* Nothing that comes in is sampled here. */
		if (!out || port >= PPE_VPORTS)
			continue;
		KUNIT_ASSERT_EQ_MSG(test, atomic_read(&s->num), want + 1, "from %u", port);
		KUNIT_EXPECT_EQ_MSG(test, s->got[want].in,
				    port && port < PPE_PORTS && ppe->ports[port] ?
				    ppe->ports[port]->ifindex : 0, "from %u", port);
		KUNIT_EXPECT_EQ(test, s->got[want].out, ppe_test_sample_dev(s, 2));
		KUNIT_EXPECT_EQ(test, s->got[want].len, ETH_ZLEN);
		want++;
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&s->num), want);
	ppe_test_sample_del(s, 2, &f);
	ppe_test_samples_stop(s);
}

static struct kunit_case ppe_test_sample_cases[] = {
	PPE_TEST_CASE(ppe_test_sample_counts),
	PPE_TEST_CASE(ppe_test_sample_tags),
	PPE_TEST_CASE(ppe_test_sample_turns),
	PPE_TEST_CASE(ppe_test_sample_end),
	PPE_TEST_CASE(ppe_test_sample_race),
	PPE_TEST_CASE(ppe_test_sample_from),
	PPE_TEST_CASE(ppe_test_sample_refused),
	{}
};

static struct kunit_suite ppe_test_sample_suite = {
	.name = "qcom-ppe-v1-sample",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_sample_cases,
};

kunit_test_suite(ppe_test_sample_suite);
