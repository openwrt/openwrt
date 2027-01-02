// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Tests of the classifier: what the rules of ppe_acl.c do in the register model is
 * compared with what their descriptions say.
 */

#include <kunit/test.h>
#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/prandom.h>
#include <net/dsfield.h>

#include "ppe_acl.h"
#include "ppe_model.h"
#include "ppe_test_hw.h"

#define PPE_TEST_RULES		24
#define PPE_TEST_LISTS		6

/* What the rules can see of a frame */
struct ppe_test_frame {
	u8 port;
	u8 mac[2][ETH_ALEN];		/* destination and source */
	u16 type;
	u8 proto;
	u8 tos;
	u16 len;			/* as the IP header has it */
};

struct ppe_test_rule {
	bool on;
	unsigned int first;
	unsigned int n;
	struct ppe_acl_scope scope;
	struct ppe_acl_match m[PPE_ACL_PER_LIST];
	struct ppe_acl_action a;
	u32 hits;
};

struct ppe_test_acl {
	struct kunit *test;
	struct ppe *ppe;
	struct ppe_model *m;
	unsigned int first;
	struct ppe_test_rule rule[PPE_TEST_RULES];
	struct rnd_state rnd;
};

/* Have the switch look at a frame. */
static struct ppe_model_fwd ppe_test_acl_look(struct ppe_test_acl *t,
					      const struct ppe_test_frame *fr)
{
	u8 d[ETH_HLEN + sizeof(struct ipv6hdr)] = {};
	struct ppe_model_tags tags = {
		.len = ETH_HLEN,
		.type = htons(fr->type),
	};
	struct ppe_model_fwd f = {};

	memcpy(d, fr->mac, sizeof(fr->mac));
	put_unaligned_be16(fr->type, d + 2 * ETH_ALEN);
	if (fr->type == ETH_P_IP) {
		struct iphdr *iph = (void *)(d + ETH_HLEN);

		iph->version = 4;
		iph->ihl = 5;
		iph->tos = fr->tos;
		iph->tot_len = htons(fr->len);
		iph->protocol = fr->proto;
	} else if (fr->type == ETH_P_IPV6) {
		struct ipv6hdr *ip6h = (void *)(d + ETH_HLEN);

		ip6h->version = 6;
		ipv6_change_dsfield(ip6h, 0, fr->tos);
		ip6h->payload_len = htons(fr->len);
		ip6h->nexthdr = fr->proto;
	}

	scoped_guard(spinlock_irqsave, &t->m->lock)
		ppe_model_acl_look(t->m, fr->port, d, sizeof(d), &tags, &f);

	return f;
}

/* Does a frame match, by the description of the rule? */
static bool ppe_test_acl_matches(const struct ppe_test_rule *r,
				 const struct ppe_test_frame *fr)
{
	unsigned int i;

	if (!r->on || !(r->scope.src & BIT(fr->port)))
		return false;
	for (i = 0; i < r->n; i++) {
		const struct ppe_acl_match *m = &r->m[i];
		bool ok;

		if (m->type == PPE_ACL_IP) {
			u32 val = fr->proto << 16 | (u32)fr->tos << 24;
			u32 rest = GENMASK(31, 16);

			ok = fr->type == ETH_P_IP || fr->type == ETH_P_IPV6;
			if (m->range)
				ok = ok && fr->len >= (m->key & U16_MAX) &&
				     fr->len <= (m->mask & U16_MAX);
			else
				ok = ok && !((fr->len ^ m->key) & m->mask & U16_MAX);
			ok = ok && !((val ^ (u32)m->key) & (u32)m->mask & rest);
			if (m->mask & BIT_ULL(49))
				ok = ok && !!(m->key & BIT_ULL(49)) ==
					   (fr->type == ETH_P_IPV6);
		} else {
			u64 mac = ether_addr_to_u64(fr->mac[m->type == PPE_ACL_SRC_MAC]);

			ok = (mac & m->mask) == (m->key & m->mask);
		}
		if (ok == m->invert)
			return false;
	}

	return true;
}

/* What is in the fields of IP of another frame is not known, so no rule may ask. */
static bool ppe_test_acl_asks(struct ppe_test_acl *t, const struct ppe_test_frame *fr)
{
	unsigned int i, k;

	if (fr->type == ETH_P_IP || fr->type == ETH_P_IPV6)
		return false;
	for (i = 0; i < ARRAY_SIZE(t->rule); i++)
		for (k = 0; k < t->rule[i].n; k++)
			if (t->rule[i].on && t->rule[i].m[k].type == PPE_ACL_IP)
				return true;

	return false;
}

/* The switch does with a frame what the rules say, and counts it. */
static void ppe_test_acl_check(struct ppe_test_acl *t, const struct ppe_test_frame *fr,
			       const char *what)
{
	struct ppe_test_rule *best[2] = {};
	struct ppe_model_fwd f;
	bool dropped = false, marked = false;
	struct kunit *test = t->test;
	unsigned int i;
	u8 tos = 0;

	if (ppe_test_acl_asks(t, fr))
		return;
	f = ppe_test_acl_look(t, fr);

	for (i = 0; i < ARRAY_SIZE(t->rule); i++) {
		struct ppe_test_rule *r = &t->rule[i];

		if (ppe_test_acl_matches(r, fr) &&
		    (!best[r->scope.pool] || best[r->scope.pool]->scope.prio < r->scope.prio))
			best[r->scope.pool] = r;
	}
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ_MSG(test, f.rule[i], best[i] ? best[i]->first + 1 : 0,
				    "%s, pool %u", what, i);
		if (!best[i])
			continue;
		best[i]->hits++;
		KUNIT_EXPECT_EQ_MSG(test, ppe_acl_hits(t->ppe, best[i]->first),
				    best[i]->hits, "%s, pool %u", what, i);
		dropped |= best[i]->a.dest_en;
		if (best[i]->a.tos_en) {
			marked = true;
			tos = best[i]->a.tos;
		}
	}
	KUNIT_EXPECT_EQ_MSG(test, !!f.dropped, dropped, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, !!f.marked, marked, "%s", what);
	if (marked)
		KUNIT_EXPECT_EQ_MSG(test, f.tos, tos, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, t->m->edma.bad, 0, "%s: %s", what, t->m->edma.why);
	t->m->edma.bad = 0;
}

static void ppe_test_acl_add(struct ppe_test_acl *t, struct ppe_test_rule *r)
{
	ppe_acl_set(t->ppe, r->first, &r->scope, r->m, r->n, &r->a);
	r->hits = ppe_acl_hits(t->ppe, r->first);
	r->on = true;
}

static void ppe_test_acl_del(struct ppe_test_acl *t, struct ppe_test_rule *r)
{
	ppe_acl_clear(t->ppe, r->first, r->n);
	r->on = false;
}

/* Nothing of the lists is left in the tables. */
static void ppe_test_acl_empty(struct ppe_test_acl *t, const char *what)
{
	static const enum ppe_tbl_id entries[] = {
		PPE_TBL_ACL_RULE, PPE_TBL_ACL_MASK, PPE_TBL_ACL_ACTION,
	};
	static const enum ppe_tbl_id lists[] = {
		PPE_TBL_ACL_EXT1, PPE_TBL_ACL_EXT2, PPE_TBL_ACL_EXT4,
	};
	unsigned int i, j, k;

	for (i = 0; i < ARRAY_SIZE(entries); i++)
		for (j = 0; j < t->ppe->tbl[entries[i]].count; j++)
			for (k = 0; k < t->ppe->tbl[entries[i]].words; k++)
				KUNIT_EXPECT_EQ_MSG(t->test,
						    ppe_model_entry(t->m, entries[i], j)[k], 0,
						    "%s: table %u, entry %u", what, i, j);
	for (i = 0; i < ARRAY_SIZE(lists); i++)
		for (j = 0; j < t->ppe->tbl[lists[i]].count; j++)
			KUNIT_EXPECT_EQ_MSG(t->test, *ppe_model_entry(t->m, lists[i], j), 0,
					    "%s: chain %u, list %u", what, i, j);
}

static struct ppe_test_acl *ppe_test_acl_start(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_acl *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	int first;

	KUNIT_ASSERT_NOT_NULL(test, t);
	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	t->test = test;
	t->ppe = hw->ppe;
	t->m = hw->m;
	ppe_test_random(&t->rnd, 1);
	ppe_test_acl_empty(t, "after the probe");
	mutex_lock(&t->ppe->conf);
	first = ppe_acl_get(t->ppe, PPE_TEST_LISTS, "test");
	mutex_unlock(&t->ppe->conf);
	KUNIT_ASSERT_GE(test, first, 0);
	t->first = first;

	return t;
}

static void ppe_test_acl_stop(struct ppe_test_acl *t)
{
	ppe_test_acl_empty(t, "at the end");
	mutex_lock(&t->ppe->conf);
	ppe_acl_put(t->ppe, t->first, PPE_TEST_LISTS);
	mutex_unlock(&t->ppe->conf);
	KUNIT_EXPECT_EQ(t->test, ppe_res_used(t->ppe, PPE_RES_ACL_LIST), 0);
}

/* 64 lists of 8 entries, which are handed out in a row */
static void ppe_test_acl_lists(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	unsigned int i;
	struct ppe *ppe;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	ppe = hw->ppe;
	mutex_lock(&ppe->conf);
	for (i = 0; i < 64; i++)
		KUNIT_EXPECT_EQ(test, ppe_acl_get(ppe, 1, "test"), i * 8);
	KUNIT_EXPECT_EQ(test, ppe_acl_get(ppe, 1, "test"), -ENOSPC);
	/* Two and three in a row are free, and one more. */
	ppe_acl_put(ppe, 8, 2);
	ppe_acl_put(ppe, 5 * 8, 3);
	ppe_acl_put(ppe, 63 * 8, 1);
	KUNIT_EXPECT_EQ(test, ppe_acl_get(ppe, 4, "test"), -ENOSPC);
	KUNIT_EXPECT_EQ(test, ppe_acl_get(ppe, 3, "test"), 5 * 8);
	KUNIT_EXPECT_EQ(test, ppe_acl_get(ppe, 3, "test"), -ENOSPC);
	KUNIT_EXPECT_EQ(test, ppe_acl_get(ppe, 2, "test"), 8);
	KUNIT_EXPECT_EQ(test, ppe_acl_get(ppe, 2, "test"), -ENOSPC);
	KUNIT_EXPECT_EQ(test, ppe_acl_get(ppe, 1, "test"), 63 * 8);
	ppe_acl_put(ppe, 0, 64);
	KUNIT_EXPECT_EQ(test, ppe_acl_get(ppe, 64, "test"), 0);
	ppe_acl_put(ppe, 0, 64);
	KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_ACL_LIST), 0);
	mutex_unlock(&ppe->conf);
}

/* One rule for each field: a frame matches, and does not with one bit of it changed. */
static void ppe_test_acl_fields(struct kunit *test)
{
	struct ppe_test_acl *t = ppe_test_acl_start(test);
	struct ppe_test_rule *r = &t->rule[0];
	const struct ppe_test_frame fr = {
		.port = 3,
		.mac = { { 0x02, 0x10, 0x20, 0x30, 0x40, 0x51 },
			 { 0x02, 0x11, 0x21, 0x31, 0x41, 0x52 } },
		.type = ETH_P_IP,
		.proto = IPPROTO_UDP,
		.tos = 0xb9,
		.len = 1000,
	};
	struct ppe_test_frame other;
	unsigned int i, k;
	u32 was;

	r->first = t->first;
	r->n = 1;
	r->scope.src = BIT(3);
	r->scope.prio = 511;
	r->a.tos_en = 1;
	r->a.tos = 0x2f;

	for (k = 0; k < 2; k++) {
		r->m[0] = (struct ppe_acl_match) {
			.type = k ? PPE_ACL_SRC_MAC : PPE_ACL_DST_MAC,
			.key = ether_addr_to_u64(fr.mac[k]),
			.mask = GENMASK_ULL(47, 0),
		};
		ppe_test_acl_add(t, r);
		was = r->hits;
		ppe_test_acl_check(t, &fr, "a MAC address");
		KUNIT_EXPECT_EQ(test, r->hits, was + 1);
		for (i = 0; i < 2 * 48; i++) {
			other = fr;
			other.mac[i / 48][i % 48 / 8] ^= BIT(i % 8);
			ppe_test_acl_check(t, &other, "another MAC address");
		}
		KUNIT_EXPECT_EQ(test, r->hits, was + 1 + 48);
		for (i = 0; i < 8; i++) {
			other = fr;
			other.port = i;
			ppe_test_acl_check(t, &other, "another port");
		}
		ppe_test_acl_del(t, r);
		ppe_test_acl_check(t, &fr, "without a rule");
	}

	for (k = 0; k < 4; k++) {
		static const u64 mask[] = {
			PPE_ACL_IP_LEN, PPE_ACL_IP_PROTO, PPE_ACL_IP_TOS, PPE_ACL_IP_V6,
		};

		r->m[0] = (struct ppe_acl_match) {
			.type = PPE_ACL_IP,
			.key = 1000 | IPPROTO_UDP << 16 | 0xb9ULL << 24,
			.mask = mask[k],
		};
		ppe_test_acl_add(t, r);
		ppe_test_acl_check(t, &fr, "a packet");
		for (i = 0; i < 32; i++) {
			other = fr;
			if (i < 16)
				other.len ^= BIT(i);
			else if (i < 24)
				other.proto ^= BIT(i - 16);
			else
				other.tos ^= BIT(i - 24);
			ppe_test_acl_check(t, &other, "another packet");
			other.type = ETH_P_IPV6;
			ppe_test_acl_check(t, &other, "another packet with IPv6");
			other.type = ETH_P_ARP;
			ppe_test_acl_check(t, &other, "no packet");
		}
		ppe_test_acl_del(t, r);
	}

	/* Both ends belong to a range. */
	r->m[0] = (struct ppe_acl_match) {
		.type = PPE_ACL_IP,
		.range = true,
		.key = 999 | IPPROTO_UDP << 16,
		.mask = 1001 | PPE_ACL_IP_PROTO,
	};
	ppe_test_acl_add(t, r);
	for (i = 997; i < 1004; i++) {
		other = fr;
		other.len = i;
		ppe_test_acl_check(t, &other, "a range");
		KUNIT_EXPECT_EQ(test, r->on && ppe_test_acl_matches(r, &other),
				i >= 999 && i <= 1001);
		other.proto = IPPROTO_TCP;
		ppe_test_acl_check(t, &other, "a range of another protocol");
	}
	ppe_test_acl_del(t, r);
	ppe_test_acl_stop(t);
}

/*
 * Rules of each length at each place of a list, whose other half is another rule. All
 * of the entries have to match, and the first one counts.
 */
static void ppe_test_acl_chain(struct kunit *test)
{
	struct ppe_test_acl *t = ppe_test_acl_start(test);
	struct ppe_test_rule *r = &t->rule[0], *beside = &t->rule[1];
	struct ppe_test_frame fr = { .port = 1, .type = ETH_P_IP, .len = 100 };
	unsigned int n, at, i, k, list;
	char what[48];

	eth_broadcast_addr(fr.mac[1]);
	list = t->first / 8 + 2;
	for (n = 1; n <= 8; n *= 2)
		for (at = 0; at < 8; at += n) {
			u32 ext[3] = {};

			snprintf(what, sizeof(what), "%u entries from %u", n, at);
			*beside = (struct ppe_test_rule) {
				.first = list * 8 + (at < 4 ? 4 : 0),
				.n = 4,
				.scope = { .src = BIT(1), .prio = 1, .pool = 1 },
			};
			for (i = 0; i < 4; i++)
				beside->m[i].type = PPE_ACL_DST_MAC;
			if (n < 8)
				ppe_test_acl_add(t, beside);

			*r = (struct ppe_test_rule) {
				.first = list * 8 + at,
				.n = n,
				.scope = { .src = BIT(1), .prio = 1 },
				.a = { .dest_en = 1, .fwd_cmd = PPE_CMD_DROP },
			};
			/* Each entry has a byte of the addresses for itself. */
			for (i = 0; i < n; i++)
				r->m[i] = (struct ppe_acl_match) {
					.type = i / 4 ? PPE_ACL_SRC_MAC : PPE_ACL_DST_MAC,
					.invert = i % 2,
					.key = (i % 2 ? 0xffULL : 0x40ULL + i) << 8 * (i % 4),
					.mask = 0xffULL << 8 * (i % 4),
				};
			ppe_test_acl_add(t, r);

			/* Entries 2k and 2k + 1, 4k and 4k + 2, 0 and 4 belong together. */
			for (i = at; i < at + n; i++) {
				if (n >= 2 && !(i % 2))
					ext[0] |= BIT(i / 2);
				if (n >= 4 && !(i % 4))
					ext[1] |= BIT(i / 4);
				if (n == 8)
					ext[2] = 1;
			}
			if (n < 8) {
				ext[0] |= at < 4 ? 0xc : 0x3;
				ext[1] |= at < 4 ? 0x2 : 0x1;
			}
			KUNIT_EXPECT_EQ_MSG(test, *ppe_model_entry(t->m, PPE_TBL_ACL_EXT1, list),
					    ext[0], "%s", what);
			KUNIT_EXPECT_EQ_MSG(test, *ppe_model_entry(t->m, PPE_TBL_ACL_EXT2, list),
					    ext[1], "%s", what);
			KUNIT_EXPECT_EQ_MSG(test, *ppe_model_entry(t->m, PPE_TBL_ACL_EXT4, list),
					    ext[2], "%s", what);

			for (i = 0; i < 8; i++)
				fr.mac[i / 4][5 - i % 4] = 0x40 + i;
			r->hits = 0;
			ppe_test_acl_check(t, &fr, what);
			KUNIT_EXPECT_EQ_MSG(test, r->hits, 1, "%s", what);
			for (k = 0; k < 8; k++) {
				u8 *byte = &fr.mac[k / 4][5 - k % 4];

				*byte = k % 2 ? 0xff : 0;
				ppe_test_acl_check(t, &fr, what);
				KUNIT_EXPECT_EQ_MSG(test, r->hits, 1 + (k >= n ? k - n + 1 : 0),
						    "%s, entry %u", what, k);
				*byte = 0x40 + k;
			}
			ppe_test_acl_del(t, r);
			ppe_test_acl_check(t, &fr, what);
			if (n < 8)
				ppe_test_acl_del(t, beside);
			ppe_test_acl_empty(t, what);
			memset(ppe_model_entry(t->m, PPE_TBL_ACL_CNT, list * 8), 0,
			       8 * t->ppe->tbl[PPE_TBL_ACL_CNT].words * sizeof(u32));
		}
	ppe_test_acl_stop(t);
}

static u32 ppe_test_acl_below(struct ppe_test_acl *t, u32 n)
{
	return prandom_u32_state(&t->rnd) % n;
}

static struct ppe_acl_match ppe_test_acl_match(struct ppe_test_acl *t, unsigned int at)
{
	static const u16 lens[] = { 100, 999, 1000, 1400, 1500 };
	struct ppe_acl_match m = { .type = PPE_ACL_IP };
	u8 mac[ETH_ALEN] = { 0x02, 0, 0, 0, 0, ppe_test_acl_below(t, 4) };

	if (ppe_test_acl_below(t, 3)) {
		m.type = ppe_test_acl_below(t, 2) ? PPE_ACL_DST_MAC : PPE_ACL_SRC_MAC;
		m.key = ether_addr_to_u64(mac);
		m.mask = ppe_test_acl_below(t, 4) ? GENMASK_ULL(47, 0) : BIT_ULL(0);
		m.invert = ppe_test_acl_below(t, 2);
		return m;
	}
	m.key = lens[ppe_test_acl_below(t, 5)] | (u64)ppe_test_acl_below(t, 4) << 24;
	if (ppe_test_acl_below(t, 2)) {
		m.key |= PPE_ACL_IP_V6;
		m.mask |= PPE_ACL_IP_V6;
	}
	if (ppe_test_acl_below(t, 2))
		m.mask |= FIELD_PREP(PPE_ACL_IP_TOS, 3);
	if (at % 2 || ppe_test_acl_below(t, 2))
		return m;
	m.range = true;
	m.mask |= (m.key & U16_MAX) + ppe_test_acl_below(t, 500);

	return m;
}

static void ppe_test_acl_action(struct ppe_test_acl *t, struct ppe_test_rule *r)
{
	r->a = (struct ppe_acl_action) {};
	/* Only one pool writes the byte: which one would win is not known. */
	if (!r->scope.pool && ppe_test_acl_below(t, 2)) {
		r->a.tos_en = 1;
		r->a.tos = ppe_test_acl_below(t, 256);
	}
	if (!ppe_test_acl_below(t, 3)) {
		r->a.dest_en = 1;
		r->a.fwd_cmd = PPE_CMD_DROP;
	}
}

/* Rules come, go and change, and every frame meets the right one. */
static void ppe_test_acl_random(struct kunit *test)
{
	struct ppe_test_acl *t = ppe_test_acl_start(test);
	unsigned int step, i, k;

	for (step = 0; step < 600 && !test->status; step++) {
		struct ppe_test_rule *r = &t->rule[ppe_test_acl_below(t, PPE_TEST_RULES)];
		const char *what = "a change";

		switch (r->on ? ppe_test_acl_below(t, 4) : 3) {
		case 0:
			ppe_acl_act(t->ppe, r->first, (ppe_test_acl_action(t, r), &r->a));
			what = "another action";
			break;
		case 1:
			/* The mask stays. */
			k = ppe_test_acl_below(t, r->n);
			if (r->m[k].type == PPE_ACL_IP)
				r->m[k].key ^= FIELD_PREP(PPE_ACL_IP_TOS, 1);
			else
				r->m[k].key = 0x020000000000ULL + ppe_test_acl_below(t, 4);
			ppe_acl_rematch(t->ppe, r->first + k, &r->scope, &r->m[k]);
			what = "another key";
			break;
		case 2:
			ppe_test_acl_del(t, r);
			what = "one less";
			break;
		case 3:
			if (r->on)
				break;
			r->n = 1 << ppe_test_acl_below(t, 4);
			r->first = t->first +
				   ppe_test_acl_below(t, PPE_TEST_LISTS * 8 / r->n) * r->n;
			for (i = 0; i < PPE_TEST_RULES; i++)
				if (t->rule[i].on &&
				    t->rule[i].first < r->first + r->n &&
				    r->first < t->rule[i].first + t->rule[i].n)
					break;
			if (i < PPE_TEST_RULES)
				break;
			r->scope = (struct ppe_acl_scope) {
				.src = 1 + ppe_test_acl_below(t, 255),
				.prio = (r - t->rule) * 21 + ppe_test_acl_below(t, 21),
				.pool = ppe_test_acl_below(t, 2),
			};
			for (k = 0; k < r->n; k++)
				r->m[k] = ppe_test_acl_match(t, r->first + k);
			ppe_test_acl_action(t, r);
			ppe_test_acl_add(t, r);
			what = "one more";
			break;
		}
		for (i = 0; i < 20; i++) {
			static const u16 types[] = { ETH_P_IP, ETH_P_IPV6, ETH_P_ARP };
			static const u16 lens[] = { 99, 100, 998, 999, 1000, 1001, 1400, 1500 };
			struct ppe_test_frame fr = {
				.port = ppe_test_acl_below(t, t->ppe->soc->ports),
				.mac = { { 0x02 }, { 0x02 } },
				.type = types[ppe_test_acl_below(t, 3)],
				.tos = ppe_test_acl_below(t, 4),
				.len = lens[ppe_test_acl_below(t, 8)],
			};

			fr.mac[0][5] = ppe_test_acl_below(t, 4);
			fr.mac[1][5] = ppe_test_acl_below(t, 4);
			ppe_test_acl_check(t, &fr, what);
		}
	}
	for (i = 0; i < PPE_TEST_RULES; i++)
		if (t->rule[i].on)
			ppe_test_acl_del(t, &t->rule[i]);
	ppe_test_acl_stop(t);
}

/* A frame that matches a part of the rule, or all of it */
struct ppe_test_part {
	struct ppe_test_acl *t;
	struct ppe_test_frame fr;
	unsigned int writes;
	unsigned int hits;
};

static void ppe_test_acl_wrote(void *arg, u32 reg)
{
	struct ppe_test_part *p = arg;

	p->writes++;
	p->hits += !!ppe_test_acl_look(p->t, &p->fr).rule[0];
}

/*
 * Frames arrive while a rule is written, changed and taken away. None is taken by
 * the entries that are there already.
 */
static void ppe_test_acl_order(struct kunit *test)
{
	struct ppe_test_acl *t = ppe_test_acl_start(test);
	const struct ppe_acl_scope scope = { .src = 0xff, .prio = 1 };
	const struct ppe_acl_action drop = { .dest_en = 1, .fwd_cmd = PPE_CMD_DROP };
	struct ppe_test_part p = { .t = t, .fr.type = ETH_P_IP };
	struct ppe_acl_match m[8];
	unsigned int n, i;
	u32 part;

	for (n = 1; n <= 8; n *= 2)
		for (part = 0; part < BIT(n); part++) {
			for (i = 0; i < n; i++) {
				m[i] = (struct ppe_acl_match) {
					.type = i / 4 ? PPE_ACL_SRC_MAC : PPE_ACL_DST_MAC,
					.key = 0x40ULL << 8 * (i % 4),
					.mask = 0xffULL << 8 * (i % 4),
				};
				p.fr.mac[i / 4][5 - i % 4] = part & BIT(i) ? 0x40 : 0;
			}
			p.writes = 0;
			p.hits = 0;
			t->m->wrote_arg = &p;
			t->m->wrote = ppe_test_acl_wrote;
			ppe_acl_set(t->ppe, t->first, &scope, m, n, &drop);
			for (i = 0; i < n; i++)
				ppe_acl_rematch(t->ppe, t->first + i, &scope, &m[i]);
			ppe_acl_clear(t->ppe, t->first, n);
			t->m->wrote = NULL;
			KUNIT_EXPECT_GT(test, p.writes, 0);
			if (part == BIT(n) - 1)
				KUNIT_EXPECT_GT_MSG(test, p.hits, 0, "%u entries", n);
			else
				KUNIT_EXPECT_EQ_MSG(test, p.hits, 0, "%u entries, %#x match",
						    n, part);
		}
	KUNIT_EXPECT_EQ_MSG(test, t->m->edma.bad, 0, "%s", t->m->edma.why);
	ppe_test_acl_stop(t);
}

static struct kunit_case ppe_test_acl_cases[] = {
	PPE_TEST_CASE(ppe_test_acl_lists),
	PPE_TEST_CASE(ppe_test_acl_fields),
	PPE_TEST_CASE(ppe_test_acl_chain),
	PPE_TEST_CASE(ppe_test_acl_random),
	PPE_TEST_CASE(ppe_test_acl_order),
	{}
};

static struct kunit_suite ppe_test_acl_suite = {
	.name = "qcom-ppe-v1-acl",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_acl_cases,
};

kunit_test_suite(ppe_test_acl_suite);
