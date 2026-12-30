// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The law that says when a sender is told, against the one that the kernel's qdiscs
 * have. That one asks for the time itself.
 */

#include <kunit/skbuff.h>
#include <kunit/test.h>
#include <linux/ip.h>
#include <linux/ktime.h>
#include <linux/prandom.h>
#include <linux/skbuff.h>
#include <net/inet_ecn.h>

static u64 ppe_test_codel_now;

#define ktime_get_ns()	ppe_test_codel_now
#include <net/codel.h>
#include <net/codel_impl.h>
#undef ktime_get_ns

#include "ppe_shape.h"
#include "ppe_test_hw.h"

/* The packet that is there at each step, and how long it has waited */
struct ppe_test_codel {
	struct sk_buff *skb;
	u64 delay;
};

static u32 ppe_test_codel_len(const struct sk_buff *skb)
{
	return skb->len;
}

static codel_time_t ppe_test_codel_time(const struct sk_buff *skb)
{
	u64 delay;

	memcpy(&delay, skb->cb, sizeof(delay));

	return (ppe_test_codel_now - delay) >> CODEL_SHIFT;
}

static void ppe_test_codel_drop(struct sk_buff *skb, void *ctx)
{
}

static struct sk_buff *ppe_test_codel_next(struct codel_vars *vars, void *ctx)
{
	struct ppe_test_codel *c = ctx;

	memcpy(c->skb->cb, &c->delay, sizeof(c->delay));
	ip_hdr(c->skb)->tos = INET_ECN_ECT_0;
	ip_hdr(c->skb)->check = 0;

	return c->skb;
}

/*
 * A delay that rises and falls around the target, looked at four times in a
 * millisecond for five minutes. The kernel's law counts in 1024 ns, and its root is
 * that of a larger number for a while after it has begun again, so that it says a few
 * more. All of ours are at most 2.5 % behind.
 */
static void ppe_test_codel_law(struct kunit *test)
{
	static const struct {
		u32 target;		/* in us */
		u32 interval;
	} rows[] = { { 5000, 100000 }, { 1000, 20000 }, { 20000, 400000 }, { 5000, 6000 } };
	const u64 step = 250 * NSEC_PER_USEC;
	struct ppe_test_codel c = {};
	struct ppe_codel ours;
	struct codel_params params;
	struct codel_stats stats;
	struct codel_vars vars;
	unsigned int i, n, theirs, marks, again;
	u32 backlog = 100000;
	u64 target, interval, until;
	struct rnd_state rnd;
	s64 ahead, most;

	c.skb = kunit_zalloc_skb(test, 1000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c.skb);
	skb_put_zero(c.skb, 1000);
	skb_reset_network_header(c.skb);
	c.skb->protocol = htons(ETH_P_IP);
	ip_hdr(c.skb)->version = 4;
	ip_hdr(c.skb)->ihl = 5;

	ppe_test_random(&rnd, 1);
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		target = rows[i].target * NSEC_PER_USEC;
		interval = rows[i].interval * NSEC_PER_USEC;
		codel_params_init(&params);
		params.target = target >> CODEL_SHIFT;
		params.interval = interval >> CODEL_SHIFT;
		params.ecn = true;
		params.mtu = 1500;
		codel_vars_init(&vars);
		stats = (struct codel_stats){};
		codel_stats_init(&stats);
		ours = (struct ppe_codel){};
		ppe_test_codel_now = NSEC_PER_SEC;
		until = 0;
		marks = 0;
		most = 0;
		again = 0;
		for (n = 0; n < 300 * 4000; n++, ppe_test_codel_now += step) {
			/* Too long for up to 15 intervals, and then not for up to 20 */
			if (ppe_test_codel_now >= until) {
				bool above = c.delay < target;

				until = ppe_test_codel_now +
					prandom_u32_state(&rnd) % (above ? 30 : 40) * interval / 2 +
					prandom_u32_state(&rnd) % (u32)interval;
				c.delay = above ? target + prandom_u32_state(&rnd) % (u32)target +
						  NSEC_PER_USEC * 2 :
						  target - NSEC_PER_USEC * 2 -
						  prandom_u32_state(&rnd) % (u32)(target / 2);
			}
			codel_dequeue(&c, &backlog, &params, &vars, &stats, ppe_test_codel_len,
				      ppe_test_codel_time, ppe_test_codel_drop,
				      ppe_test_codel_next);
			theirs = stats.ecn_mark;
			marks += ppe_codel(&ours, ppe_test_codel_now, c.delay, target, interval);
			again = max(again, ours.last);
			ahead = (s64)marks - theirs;
			most = max(most, abs(ahead));
		}
		KUNIT_EXPECT_EQ(test, stats.drop_count, 0);
		KUNIT_EXPECT_GT_MSG(test, marks, 300, "row %u", i);
		/* It has gone on from where it was. */
		KUNIT_EXPECT_GT_MSG(test, again, 2, "row %u", i);
		KUNIT_EXPECT_LE_MSG(test, most, marks / 40 + 2, "row %u: %u marks, not %u", i,
				    marks, stats.ecn_mark);
	}
}

/* When exactly it is said, for one that is always too long */
static void ppe_test_codel_steps(struct kunit *test)
{
	const u64 interval = 100 * NSEC_PER_MSEC, target = 5 * NSEC_PER_MSEC;
	/*
	 * 100 ms by the root of the number of times, added up, in us. The root is a whole
	 * number of 1/1024, so that it can be 0.1 % late.
	 */
	static const u32 at[] = { 100000, 200000, 270710, 328445, 378445, 423167, 463992 };
	struct ppe_codel c = {}, was;
	const u64 due = NSEC_PER_SEC + 501788 * NSEC_PER_USEC;
	unsigned int i, us;
	u64 from, next;

	for (us = 0, i = 0; us < 480000; us++)
		if (ppe_codel(&c, NSEC_PER_SEC + us * NSEC_PER_USEC, target, target, interval)) {
			KUNIT_ASSERT_LT(test, i, ARRAY_SIZE(at));
			KUNIT_EXPECT_LE_MSG(test, abs_diff(us, at[i]), at[i] / 1000 + 1,
					    "number %u at %u", i, us);
			i++;
		}
	KUNIT_EXPECT_EQ(test, i, ARRAY_SIZE(at));

	/*
	 * If it begins again within 16 intervals, it goes on with one less than the number
	 * before, here 6, and otherwise with one. The next one was due 37796 us after the last.
	 */
	was = c;
	for (i = 0; i < 2; i++) {
		c = was;
		from = c.next + 16 * interval - !i;
		KUNIT_EXPECT_LE(test, abs_diff(c.next, due),
				600 * NSEC_PER_USEC);
		KUNIT_EXPECT_FALSE(test, ppe_codel(&c, from - interval - 1, 0, target, interval));
		KUNIT_EXPECT_FALSE(test, ppe_codel(&c, from - interval, target, target, interval));
		KUNIT_EXPECT_TRUE(test, ppe_codel(&c, from, target, target, interval));
		next = i ? interval : 40825 * NSEC_PER_USEC;
		KUNIT_EXPECT_FALSE(test, ppe_codel(&c, from + next - 1000, target, target,
						   interval));
		KUNIT_EXPECT_TRUE(test, ppe_codel(&c, from + next + 100 * NSEC_PER_USEC, target,
						  target, interval));
	}
	c = was;

	/* A nanosecond less than the target ends it, and it has to be above for long again. */
	KUNIT_EXPECT_FALSE(test, ppe_codel(&c, 2 * NSEC_PER_SEC, target - 1, target, interval));
	KUNIT_EXPECT_FALSE(test, ppe_codel(&c, 2 * NSEC_PER_SEC, target, target, interval));
	KUNIT_EXPECT_FALSE(test, ppe_codel(&c, 2 * NSEC_PER_SEC + interval - 1, target, target,
					   interval));
	KUNIT_EXPECT_TRUE(test, ppe_codel(&c, 2 * NSEC_PER_SEC + interval, target, target,
					  interval));
}

static struct kunit_case ppe_test_codel_cases[] = {
	KUNIT_CASE_SLOW(ppe_test_codel_law),
	KUNIT_CASE(ppe_test_codel_steps),
	{}
};

static struct kunit_suite ppe_test_codel_suite = {
	.name = "qcom-ppe-v1-codel",
	.test_cases = ppe_test_codel_cases,
};

kunit_test_suite(ppe_test_codel_suite);
