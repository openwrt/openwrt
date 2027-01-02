// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The APP table of DCB: which priority a DSCP or that of a VLAN tag stands for, and which
 * of the two counts at a port. It is set over netlink, and what the switch makes of frames
 * has to follow from the entries alone, whatever came before.
 */

#include <linux/dcbnl.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/pkt_sched.h>
#include <linux/prandom.h>
#include <net/dsfield.h>
#include <net/inet_ecn.h>
#include <net/pkt_cls.h>

#include "ppe_queue.h"
#include "ppe_test_rule.h"

/* What an entry is about. Numbers 8 to 15 of a tag are those with the DEI. */
#define PPE_TEST_BY_DSCP	0
#define PPE_TEST_BY_PCP		1

/**
 * struct ppe_test_dcb - ports with an APP table
 * @n: the network
 * @prios: by selector and number the priorities that entries give, one bit each
 * @trust: selectors that count at a port, the first one before the second, -1 for none
 * @rnd: where all chance comes from
 */
struct ppe_test_dcb {
	struct ppe_test_net *n;
	u8 prios[2][64];
	s8 trust[PPE_PORTS][2];
	struct rnd_state rnd;
};

static const u8 ppe_test_selector[] = { IEEE_8021QAZ_APP_SEL_DSCP, DCB_APP_SEL_PCP };

/* The traffic types of the priorities in IEEE 802.1Q, table I-1, by what tc calls them */
static const u8 ppe_test_traffic[] = {
	[TC_PRIO_BESTEFFORT] = PPE_PRIO_BEST_EFFORT,
	[TC_PRIO_FILLER] = PPE_PRIO_BULK,
	[TC_PRIO_BULK] = PPE_PRIO_BULK,
	[3] = PPE_PRIO_BEST_EFFORT,
	[TC_PRIO_INTERACTIVE_BULK] = PPE_PRIO_VIDEO,
	[5] = PPE_PRIO_SPARSE,
	[TC_PRIO_INTERACTIVE] = PPE_PRIO_SPARSE,
	[TC_PRIO_CONTROL] = PPE_PRIO_SPARSE,
};

/* Without an entry a tag means what the same table says. */
static const u8 ppe_test_tags[] = {
	PPE_PRIO_BEST_EFFORT, PPE_PRIO_BULK, PPE_PRIO_BEST_EFFORT, PPE_PRIO_BEST_EFFORT,
	PPE_PRIO_VIDEO, PPE_PRIO_SPARSE, PPE_PRIO_SPARSE, PPE_PRIO_SPARSE,
};

/* Requests */

static void ppe_test_dcb_seen(void *to, const struct nlmsghdr *nlh)
{
	const struct nlattr *a = nlmsg_find_attr(nlh, sizeof(struct dcbmsg), DCB_ATTR_IEEE);

	/* The result comes as a byte, and the request itself is said to have gone well. */
	if (a && nla_len(a) == 1)
		*(int *)to = (s8)nla_get_u8(a);
}

/* One entry of table @table, or the selectors that count */
static int ppe_test_dcb_ask(struct ppe_test_dcb *d, unsigned int port, u8 cmd, u16 table,
			    const struct dcb_app *app, const u8 *trust, unsigned int num)
{
	const struct dcbmsg msg = { .dcb_family = AF_UNSPEC, .cmd = cmd };
	struct sk_buff *skb = ppe_test_req(d->n, RTM_SETDCB, 0, &msg, sizeof(msg));
	struct nlattr *ieee, *list;
	unsigned int i;
	int ret, err = 1;

	KUNIT_ASSERT_NOT_NULL(d->n->test, skb);
	WARN_ON(nla_put_string(skb, DCB_ATTR_IFNAME, ppe_test_net_port(d->n, port)->name));
	ieee = nla_nest_start(skb, DCB_ATTR_IEEE);
	list = nla_nest_start(skb, table);
	if (app)
		WARN_ON(nla_put(skb, app->selector == DCB_APP_SEL_PCP ? DCB_ATTR_DCB_APP :
									DCB_ATTR_IEEE_APP,
				sizeof(*app), app));
	for (i = 0; i < num; i++)
		WARN_ON(nla_put_u8(skb, trust[i] == DCB_APP_SEL_PCP ? DCB_ATTR_DCB_APP :
								      DCB_ATTR_IEEE_APP,
				   trust[i]));
	nla_nest_end(skb, list);
	nla_nest_end(skb, ieee);
	ret = ppe_test_ask_for(d->n, skb, ppe_test_dcb_seen, &err);

	return ret ?: err;
}

static int ppe_test_dcb_app(struct ppe_test_dcb *d, unsigned int port, bool add, u8 selector,
			    u16 number, u8 prio)
{
	const struct dcb_app app = {
		.selector = selector, .protocol = number, .priority = prio,
	};

	return ppe_test_dcb_ask(d, port, add ? DCB_CMD_IEEE_SET : DCB_CMD_IEEE_DEL,
				DCB_ATTR_IEEE_APP_TABLE, &app, NULL, 0);
}

static int ppe_test_dcb_trust(struct ppe_test_dcb *d, unsigned int port, const u8 *sel,
			      unsigned int num)
{
	return ppe_test_dcb_ask(d, port, DCB_CMD_IEEE_SET, DCB_ATTR_DCB_APP_TRUST_TABLE, NULL,
				sel, num);
}

/* What a port says of its table */
struct ppe_test_dcb_table {
	u8 prios[2][64];
	s8 trust[2];
	unsigned int num;
	bool odd;
};

static void ppe_test_dcb_read(void *to, const struct nlmsghdr *nlh)
{
	const struct nlattr *ieee = nlmsg_find_attr(nlh, sizeof(struct dcbmsg), DCB_ATTR_IEEE);
	struct ppe_test_dcb_table *t = to;
	const struct nlattr *list, *a;
	int rem;

	if (!ieee)
		return;
	list = nla_find_nested(ieee, DCB_ATTR_IEEE_APP_TABLE);
	if (list)
		nla_for_each_nested(a, list, rem) {
			const struct dcb_app *app = nla_data(a);
			bool pcp = app->selector == DCB_APP_SEL_PCP;

			if (app->selector != ppe_test_selector[pcp] ||
			    app->protocol >= ARRAY_SIZE(t->prios[0]) || app->priority > 7 ||
			    t->prios[pcp][app->protocol] & BIT(app->priority))
				t->odd = true;
			else
				t->prios[pcp][app->protocol] |= BIT(app->priority);
		}
	list = nla_find_nested(ieee, DCB_ATTR_DCB_APP_TRUST_TABLE);
	if (!list) {
		t->odd = true;
		return;
	}
	nla_for_each_nested(a, list, rem)
		if (t->num < 2)
			t->trust[t->num++] = nla_get_u8(a) == DCB_APP_SEL_PCP;
		else
			t->odd = true;
}

static struct ppe_test_dcb_table ppe_test_dcb_get(struct ppe_test_dcb *d, unsigned int port)
{
	const struct dcbmsg msg = { .dcb_family = AF_UNSPEC, .cmd = DCB_CMD_IEEE_GET };
	struct sk_buff *skb = ppe_test_req(d->n, RTM_GETDCB, 0, &msg, sizeof(msg));
	struct ppe_test_dcb_table t = { .trust = { -1, -1 } };

	KUNIT_ASSERT_NOT_NULL(d->n->test, skb);
	WARN_ON(nla_put_string(skb, DCB_ATTR_IFNAME, ppe_test_net_port(d->n, port)->name));
	KUNIT_EXPECT_EQ(d->n->test, ppe_test_ask_for(d->n, skb, ppe_test_dcb_read, &t), 0);

	return t;
}

/* What there has to be */

static u8 ppe_test_dcb_prio(const struct ppe_test_dcb *d, unsigned int by, u8 number)
{
	u8 prios = d->prios[by][number];

	if (prios)
		return ppe_test_traffic[fls(prios) - 1];

	return by == PPE_TEST_BY_PCP ? ppe_test_tags[number % 8] :
				       ppe_test_dscp_prio(number);
}

/*
 * The priority of a frame that comes in at a port. The switch takes one without a tag for
 * one whose tag has priority 0.
 */
static u8 ppe_test_dcb_want(const struct ppe_test_dcb *d, unsigned int port, int dscp, int pcp)
{
	unsigned int i;

	for (i = 0; i < 2; i++) {
		if (d->trust[port][i] == PPE_TEST_BY_DSCP && dscp >= 0)
			return ppe_test_dcb_prio(d, PPE_TEST_BY_DSCP, dscp);
		if (d->trust[port][i] == PPE_TEST_BY_PCP)
			return ppe_test_dcb_prio(d, PPE_TEST_BY_PCP, max(pcp, 0));
	}

	return PPE_PRIO_BEST_EFFORT;
}

/* Frames of all kinds at all ports, and what the kernel says of the entries */
static void ppe_test_dcb_check(struct ppe_test_dcb *d, const char *what)
{
	struct ppe_model *m = d->n->hw->m;
	struct kunit *test = d->n->test;
	unsigned int port, bad = 0;
	int dscp, pcp;

	for (port = 0; port < PPE_PORTS; port++) {
		struct ppe_test_dcb_table t;

		if (!d->n->hw->ppe->ports[port])
			continue;
		t = ppe_test_dcb_get(d, port);
		KUNIT_EXPECT_FALSE_MSG(test, t.odd, "%s: port %u", what, port);
		KUNIT_EXPECT_MEMEQ_MSG(test, t.prios, d->prios, sizeof(t.prios), "%s: port %u",
				       what, port);
		KUNIT_EXPECT_MEMEQ_MSG(test, t.trust, d->trust[port], sizeof(t.trust),
				       "%s: port %u", what, port);
		for (dscp = -1; dscp < 64; dscp++)
			for (pcp = -1; pcp < 16; pcp++) {
				struct ppe_model_fwd f = { .from = port };
				struct ipv6hdr ip6 = { .version = 6 };
				struct iphdr ip = { .version = 4 };
				u8 is, want = ppe_test_dcb_want(d, port, dscp, pcp);
				const void *h = &ip;

				if (pcp >= 0) {
					f.now.c = true;
					/* DCB has the DEI as the highest bit. */
					f.now.c_tci = (pcp % 8) << VLAN_PRIO_SHIFT |
						      (pcp / 8) << 12 | 5;
				}
				if (dscp >= 0) {
					ipv4_change_dsfield(&ip, 0, dscp << 2);
					ipv6_change_dsfield(&ip6, 0, dscp << 2);
				}
				if (dscp & 1)
					h = &ip6;
				is = ppe_model_prio(m, &f, dscp < 0 ? NULL : h);
				if (is == want || bad++ > 2)
					continue;
				KUNIT_FAIL(test, "%s: port %u, DSCP %d, PCP %d: priority %u, not %u",
					   what, port, dscp, pcp, is, want);
			}
	}
}

static struct ppe_test_dcb *ppe_test_dcb_start(struct kunit *test)
{
	struct ppe_test_dcb *d;
	unsigned int i;

	d = kunit_kzalloc(test, sizeof(*d), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, d);
	d->n = ppe_test_net_start(test, 0x2e);
	ppe_test_random(&d->rnd, 1);
	for (i = 0; i < PPE_PORTS; i++)
		d->trust[i][1] = PPE_TEST_BY_PCP;

	return d;
}

/* Without entries the switch is as it was. */
static void ppe_test_dcb_stop(struct ppe_test_dcb *d)
{
	struct ppe_test_hw *hw = d->n->hw;
	unsigned int by, i, prio;

	for (by = 0; by < 2; by++)
		for (i = 0; i < ARRAY_SIZE(d->prios[0]); i++)
			for (prio = 0; prio < 8; prio++)
				if (d->prios[by][i] & BIT(prio))
					KUNIT_EXPECT_EQ(d->n->test,
							ppe_test_dcb_app(d, 1, false,
									 ppe_test_selector[by],
									 i, prio), 0);

	ppe_test_net_stop(d->n);
	ppe_test_hw_remove(hw);
}

static u32 ppe_test_dcb_any(struct ppe_test_dcb *d, u32 n)
{
	return prandom_u32_state(&d->rnd) % n;
}

/* Entries come and go at any port and are there for all of them. */
static void ppe_test_dcb_entries(struct kunit *test)
{
	static const u8 ports[] = { 1, 2, 3, 5 };
	struct ppe_test_dcb *d = ppe_test_dcb_start(test);
	unsigned int step, by, port;
	u8 number, prio, *prios;
	const char *what;
	int ret, want;
	bool add;

	ppe_test_dcb_check(d, "as it starts");
	for (step = 0; step < 300 && test->status != KUNIT_FAILURE; step++) {
		by = ppe_test_dcb_any(d, 2);
		port = ports[ppe_test_dcb_any(d, ARRAY_SIZE(ports))];
		/* Few numbers, that entries meet others, and sometimes any */
		number = ppe_test_dcb_any(d, ppe_test_dcb_any(d, 4) ? 3 : by ? 16 : 64);
		prio = ppe_test_dcb_any(d, 8);
		add = ppe_test_dcb_any(d, 5) > 1;
		prios = &d->prios[by][number];
		want = add == !!(*prios & BIT(prio)) ? add ? -EEXIST : -ENOENT : 0;
		if (!want)
			*prios ^= BIT(prio);

		what = ppe_test_name(test, "step %u: port %u, %s %u, priority %u %s", step, port,
				     by ? "PCP" : "DSCP", number, prio, add ? "added" : "gone");
		ret = ppe_test_dcb_app(d, port, add, ppe_test_selector[by], number, prio);
		KUNIT_EXPECT_EQ_MSG(test, ret, want, "%s", what);
		if (!want)
			ppe_test_dcb_check(d, what);
	}
	ppe_test_dcb_stop(d);
}

/* Every choice of what counts, at one port only */
static void ppe_test_dcb_trusts(struct kunit *test)
{
	static const struct {
		const char *what;
		u8 sel[3];
		unsigned int num;
		s8 is[2];
		int ret;
	} run[] = {
		{ "nothing", {}, 0, { -1, -1 } },
		{ "DSCP", { IEEE_8021QAZ_APP_SEL_DSCP }, 1, { PPE_TEST_BY_DSCP, -1 } },
		{ "PCP", { DCB_APP_SEL_PCP }, 1, { PPE_TEST_BY_PCP, -1 } },
		{ "DSCP, then PCP", { IEEE_8021QAZ_APP_SEL_DSCP, DCB_APP_SEL_PCP }, 2,
		  { PPE_TEST_BY_DSCP, PPE_TEST_BY_PCP } },
		/* A frame without a tag would count as one with PCP 0. */
		{ "PCP, then DSCP", { DCB_APP_SEL_PCP, IEEE_8021QAZ_APP_SEL_DSCP }, 2, {},
		  -EOPNOTSUPP },
		{ "the type", { IEEE_8021QAZ_APP_SEL_ETHERTYPE }, 1, {}, -EOPNOTSUPP },
		{ "DSCP, then the type",
		  { IEEE_8021QAZ_APP_SEL_DSCP, IEEE_8021QAZ_APP_SEL_ETHERTYPE }, 2, {},
		  -EOPNOTSUPP },
		{ "three", { IEEE_8021QAZ_APP_SEL_DSCP, DCB_APP_SEL_PCP,
			     IEEE_8021QAZ_APP_SEL_STREAM }, 3, {}, -EOPNOTSUPP },
	};
	struct ppe_test_dcb *d = ppe_test_dcb_start(test);
	unsigned int i, port;

	KUNIT_EXPECT_EQ(test, ppe_test_dcb_app(d, 1, true, DCB_APP_SEL_PCP, 13, 1), 0);
	d->prios[PPE_TEST_BY_PCP][13] = BIT(1);
	for (port = 1; port <= 3; port++)
		for (i = 0; i < ARRAY_SIZE(run); i++) {
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_dcb_trust(d, port, run[i].sel,
								     run[i].num), run[i].ret,
					    "%s", run[i].what);
			if (!run[i].ret)
				memcpy(d->trust[port], run[i].is, sizeof(run[i].is));
			ppe_test_dcb_check(d, run[i].what);
		}
	/* The kernel lets no selector through twice. */
	for (i = 0; i < 2; i++) {
		struct net_device *dev = ppe_test_net_port(d->n, 1);
		u8 twice[] = { ppe_test_selector[i], ppe_test_selector[i] };

		rtnl_lock();
		KUNIT_EXPECT_EQ(test, dev->dcbnl_ops->dcbnl_setapptrust(dev, twice, 2),
				-EOPNOTSUPP);
		rtnl_unlock();
		ppe_test_dcb_check(d, "a selector twice");
	}
	ppe_test_dcb_stop(d);
}

/* What the switch has no table for is refused, and nothing has changed then. */
static void ppe_test_dcb_refused(struct kunit *test)
{
	static const struct {
		u8 selector;
		u16 number;
		u8 prio;
		int ret;
	} no[] = {
		{ IEEE_8021QAZ_APP_SEL_ETHERTYPE, 0, 1, -EOPNOTSUPP },
		{ IEEE_8021QAZ_APP_SEL_ETHERTYPE, ETH_P_IP, 1, -EOPNOTSUPP },
		{ IEEE_8021QAZ_APP_SEL_STREAM, 443, 1, -EOPNOTSUPP },
		{ IEEE_8021QAZ_APP_SEL_DGRAM, 53, 1, -EOPNOTSUPP },
		{ IEEE_8021QAZ_APP_SEL_ANY, 53, 1, -EOPNOTSUPP },
		{ IEEE_8021QAZ_APP_SEL_DSCP, 64, 1, -EINVAL },
		{ IEEE_8021QAZ_APP_SEL_DSCP, 256 + 8, 1, -EINVAL },
		{ DCB_APP_SEL_PCP, 16, 1, -EINVAL },
		{ IEEE_8021QAZ_APP_SEL_DSCP, 8, 8, -ERANGE },
		{ DCB_APP_SEL_PCP, 8, 8, -ERANGE },
	};
	struct ppe_test_dcb *d = ppe_test_dcb_start(test);
	const struct dcb_app rewrite = {
		.selector = IEEE_8021QAZ_APP_SEL_DSCP, .protocol = 8, .priority = 1,
	};
	struct ppe_test_fail fail;
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(no); i++) {
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_dcb_app(d, 1, true, no[i].selector,
							   no[i].number, no[i].prio),
				    no[i].ret, "%u: number %u, priority %u", no[i].selector,
				    no[i].number, no[i].prio);
		ppe_test_dcb_check(d, "a refusal");
	}
	KUNIT_EXPECT_EQ(test, ppe_test_dcb_ask(d, 1, DCB_CMD_IEEE_SET, DCB_ATTR_DCB_REWR_TABLE,
					       &rewrite, NULL, 0), -EOPNOTSUPP);
	ppe_test_dcb_check(d, "a refusal to rewrite");

	/* No memory for the entry of one of the ports */
	for (i = 0; i < 4; i++) {
		ppe_test_fail_under(test, &fail, PPE_TEST_SLAB, "dcb_ieee_setapp");
		atomic_set(&fail.left, i);
		ret = ppe_test_dcb_app(d, 2, true, IEEE_8021QAZ_APP_SEL_DSCP, 8, 5);
		KUNIT_EXPECT_GE(test, ppe_test_fail_stop(&fail), 1);
		KUNIT_EXPECT_EQ_MSG(test, ret, -ENOMEM, "after %u ports", i);
		ppe_test_dcb_check(d, "no memory");
	}
	ppe_test_dcb_stop(d);
}

/*
 * The shaper marks a frame with a rule that writes its whole TOS and decides its priority as
 * well. That has to be the priority of the DSCP, or the frame would leave the lane of its
 * flow.
 */
static void ppe_test_dcb_marks(struct ppe_test_dcb *d, bool on, const char *what)
{
	struct ppe_model *m = d->n->hw->m;
	struct ppe_acl_action a;
	unsigned int i, num = 0;

	for (i = 0; i < d->n->hw->ppe->tbl[PPE_TBL_ACL_ACTION].count; i++) {
		ppe_unpack_acl_action(ppe_model_entry(m, PPE_TBL_ACL_ACTION, i), &a);
		if (!a.tos_en)
			continue;
		num++;
		KUNIT_EXPECT_EQ_MSG(d->n->test, a.tos & INET_ECN_MASK, INET_ECN_CE, "%s", what);
		KUNIT_EXPECT_EQ_MSG(d->n->test, a.prio_en + 0, 1, "%s", what);
		KUNIT_EXPECT_EQ_MSG(d->n->test, a.prio + 0,
				    ppe_test_dcb_prio(d, PPE_TEST_BY_DSCP, a.tos >> 2),
				    "%s: DSCP %u", what, a.tos >> 2);
	}
	/* One for each DSCP and direction */
	KUNIT_EXPECT_EQ_MSG(d->n->test, num, on ? 2 * 64 : 0, "%s", what);
}

/* A cake at port 5, which is the switch's if @on */
static void ppe_test_dcb_cake(struct ppe_test_dcb *d, bool on, const char *what)
{
	static const struct ppe_test_attr attr[] = {
		PPE_TEST_U64(TCA_CAKE_BASE_RATE64, 100000000 / 8),
		PPE_TEST_U32(TCA_CAKE_DIFFSERV_MODE, CAKE_DIFFSERV_DIFFSERV4),
	};
	struct net_device *dev = ppe_test_net_port(d->n, 5);

	KUNIT_ASSERT_EQ_MSG(d->n->test, ppe_test_qdisc(d->n, dev, TC_H_ROOT, 0x10000, "cake", 0,
						       attr, ARRAY_SIZE(attr),
						       NLM_F_CREATE | NLM_F_REPLACE), 0, "%s: %s",
			    what, d->n->why);
	KUNIT_EXPECT_EQ_MSG(d->n->test, ppe_test_qdisc_get(d->n, dev).offload, on, "%s", what);
	ppe_test_dcb_marks(d, on, what);
}

/*
 * The shaper chooses by the DSCP what it marks and drops, and by the priority the queue that
 * this is for. While it runs nobody changes what the one makes of the other. Where that has
 * been changed cake stays in software.
 */
static void ppe_test_dcb_shaped(struct kunit *test)
{
	static const u8 dscp_only[] = { IEEE_8021QAZ_APP_SEL_DSCP };
	static const u8 pcp_only[] = { DCB_APP_SEL_PCP };
	static const u8 both[] = { IEEE_8021QAZ_APP_SEL_DSCP, DCB_APP_SEL_PCP };
	static const u8 ports[] = { 1, 2, 3, 5 };
	struct ppe_test_dcb *d = ppe_test_dcb_start(test);
	struct net_device *dev = ppe_test_net_port(d->n, 5);
	unsigned int run, i, dscp;

	KUNIT_ASSERT_TRUE(test, ppe_test_hw_tc(dev, true));
	for (run = 0; run < 2; run++) {
		ppe_test_dcb_cake(d, true, "nothing has been changed");
		for (dscp = 0; dscp < 64; dscp += 9)
			KUNIT_EXPECT_EQ(test, ppe_test_dcb_app(d, 1 + dscp % 3, true,
							       IEEE_8021QAZ_APP_SEL_DSCP, dscp,
							       dscp % 8), -EBUSY);
		KUNIT_EXPECT_EQ(test, ppe_test_dcb_trust(d, 2, NULL, 0), -EBUSY);
		KUNIT_EXPECT_EQ(test, ppe_test_dcb_trust(d, 2, pcp_only, 1), -EBUSY);
		ppe_test_dcb_check(d, "refused for the shaper");
		ppe_test_dcb_marks(d, true, "refused for the shaper");
		/* The tag does not decide about a packet of a flow. */
		KUNIT_EXPECT_EQ(test, ppe_test_dcb_trust(d, 2, dscp_only, 1), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_dcb_trust(d, 2, both, 2), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_dcb_app(d, 1, true, DCB_APP_SEL_PCP, 3, 5), 0);
		d->prios[PPE_TEST_BY_PCP][3] = BIT(5);
		ppe_test_dcb_check(d, "allowed beside the shaper");
		KUNIT_EXPECT_EQ(test, ppe_test_dcb_app(d, 1, false, DCB_APP_SEL_PCP, 3, 5), 0);
		d->prios[PPE_TEST_BY_PCP][3] = 0;
		KUNIT_ASSERT_EQ(test, ppe_test_qdisc_del(d->n, dev, TC_H_ROOT), 0);

		/* A single DSCP is enough. */
		KUNIT_EXPECT_EQ(test, ppe_test_dcb_app(d, 1, true, IEEE_8021QAZ_APP_SEL_DSCP,
						       46, 3), 0);
		d->prios[PPE_TEST_BY_DSCP][46] = BIT(3);
		ppe_test_dcb_cake(d, false, "a DSCP has another priority");
		KUNIT_EXPECT_EQ(test, ppe_test_dcb_app(d, 1, true, IEEE_8021QAZ_APP_SEL_DSCP,
						       10, 3), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_dcb_app(d, 1, false, IEEE_8021QAZ_APP_SEL_DSCP,
						       10, 3), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_qdisc_del(d->n, dev, TC_H_ROOT), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_dcb_app(d, 1, false, IEEE_8021QAZ_APP_SEL_DSCP,
						       46, 3), 0);
		d->prios[PPE_TEST_BY_DSCP][46] = 0;

		/* So is one port that does not look at it, whichever that is. */
		for (i = 0; i < ARRAY_SIZE(ports); i++) {
			KUNIT_EXPECT_EQ(test, ppe_test_dcb_trust(d, ports[i], pcp_only, 1), 0);
			ppe_test_dcb_cake(d, false, "a port goes by the tag");
			KUNIT_ASSERT_EQ(test, ppe_test_qdisc_del(d->n, dev, TC_H_ROOT), 0);
			KUNIT_EXPECT_EQ(test, ppe_test_dcb_trust(d, ports[i], both, 2), 0);
		}
		ppe_test_dcb_check(d, "as it was");
	}
	ppe_test_dcb_stop(d);
}

/* The rules' actions in the switch, by the DSCP that they write */
static void ppe_test_dcb_ruled(struct ppe_test_dcb *d, u8 own, const char *what)
{
	unsigned int i, num = 0;
	struct ppe_acl_action a;

	for (i = 0; i < d->n->hw->ppe->tbl[PPE_TBL_ACL_ACTION].count; i++) {
		ppe_unpack_acl_action(ppe_model_entry(d->n->hw->m, PPE_TBL_ACL_ACTION, i), &a);
		if (!a.tos_en)
			continue;
		num++;
		KUNIT_EXPECT_EQ_MSG(d->n->test, a.prio_en + 0, 1, "%s", what);
		KUNIT_EXPECT_EQ_MSG(d->n->test, a.prio + 0,
				    a.tos >> 2 == own ? PPE_PRIO_BULK :
				    ppe_test_dcb_prio(d, PPE_TEST_BY_DSCP, a.tos >> 2),
				    "%s: DSCP %u", what, a.tos >> 2);
	}
	KUNIT_EXPECT_GE_MSG(d->n->test, num, 3, "%s", what);
}

/*
 * A frame whose DSCP a rule writes gets the priority of the new one, also of an entry that
 * comes later. A rule that names a priority itself keeps that.
 */
static void ppe_test_dcb_rules(struct kunit *test)
{
	static const u8 dscp[] = { 10, 12, 46 };
	static const struct {
		u8 dscp;
		u8 prio;
		bool add;
	} step[] = {
		{ 10, 5, true }, { 46, 1, true }, { 12, 7, true }, { 10, 6, true },
		{ 20, 6, true }, { 10, 6, false }, { 46, 1, false }, { 10, 5, false },
	};
	struct ppe_test_dcb *d = ppe_test_dcb_start(test);
	struct net_device *dev = ppe_test_net_port(d->n, 2);
	struct ppe_test_tcf *f = kunit_kcalloc(test, ARRAY_SIZE(dscp), sizeof(*f), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, f);
	KUNIT_ASSERT_TRUE(test, ppe_test_hw_tc(dev, true));
	KUNIT_ASSERT_EQ(test, ppe_test_qdisc(d->n, dev, TC_H_CLSACT, TC_H_MAKE(TC_H_CLSACT, 0),
					     "clsact", 0, NULL, 0,
					     NLM_F_CREATE | NLM_F_EXCL), 0);
	for (i = 0; i < ARRAY_SIZE(dscp); i++) {
		f[i].flower = true;
		f[i].proto = ETH_P_IP;
		f[i].pref = 1 + i;
		f[i].act[0].what = PPE_TEST_TOS;
		f[i].act[0].val = dscp[i] << 2;
		f[i].act[0].mask = 0xfc;
		f[i].act[1].what = PPE_TEST_PRIO;
		f[i].act[1].val = TC_PRIO_BULK;
		f[i].acts = 1 + (i == 1);
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_tcf(d->n, 2, &f[i], TCA_CLS_FLAGS_SKIP_SW,
						       true), 0, "%s", d->n->why);
	}
	ppe_test_dcb_ruled(d, dscp[1], "no entries");
	for (i = 0; i < ARRAY_SIZE(step); i++) {
		u8 *prios = &d->prios[PPE_TEST_BY_DSCP][step[i].dscp];

		KUNIT_ASSERT_EQ(test, ppe_test_dcb_app(d, 1 + i % 3, step[i].add,
						       IEEE_8021QAZ_APP_SEL_DSCP, step[i].dscp,
						       step[i].prio), 0);
		if (step[i].add)
			*prios |= BIT(step[i].prio);
		else
			*prios &= ~BIT(step[i].prio);
		ppe_test_dcb_ruled(d, dscp[1], step[i].add ? "an entry more" : "an entry less");
		ppe_test_dcb_check(d, "with rules");
	}
	for (i = 0; i < ARRAY_SIZE(dscp); i++)
		KUNIT_EXPECT_EQ(test, ppe_test_tcf(d->n, 2, &f[i], 0, false), 0);
	ppe_test_dcb_stop(d);
}

static struct kunit_case ppe_test_dcb_cases[] = {
	PPE_TEST_CASE(ppe_test_dcb_entries),
	PPE_TEST_CASE(ppe_test_dcb_trusts),
	PPE_TEST_CASE(ppe_test_dcb_refused),
	PPE_TEST_CASE(ppe_test_dcb_shaped),
	PPE_TEST_CASE(ppe_test_dcb_rules),
	{}
};

static struct kunit_suite ppe_test_dcb_suite = {
	.name = "qcom-ppe-v1-dcb",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_dcb_cases,
};

kunit_test_suite(ppe_test_dcb_suite);
