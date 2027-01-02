/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_TEST_RULE_H__
#define __PPE_TEST_RULE_H__

#include "ppe_test_net.h"

/* What a rule can do with a frame */
enum ppe_test_do {
	PPE_TEST_PASS,
	PPE_TEST_DROP,
	PPE_TEST_TRAP,
	PPE_TEST_TO,			/* it leaves by port @val */
	PPE_TEST_COPY,			/* and a copy does */
	PPE_TEST_PRIO,			/* its priority is @val */
	PPE_TEST_RING,			/* it goes to receive queue @val */
	PPE_TEST_POP,
	PPE_TEST_PUSH,			/* a tag of kind @tpid with number @val and @pcp */
	PPE_TEST_TAG,			/* the same for the tag that it has */
	PPE_TEST_TOS,			/* the bits of @mask in its TOS are those of @val */
	PPE_TEST_LIMIT,			/*
					 * above @rate bytes or @pps packets it is dropped, and
					 * if it is longer than @val
					 */
	PPE_TEST_SAMPLE,		/* one of @val goes to @group, @trunc bytes of it */
	PPE_TEST_MARK,			/* the switch has no such action */
};

/* A device in a slot of the network instead of a port, for @val */
#define PPE_TEST_SLOT(_slot)	(BIT(8) | (_slot))

/* Meters that are more than one rate with a drop */
#define PPE_TEST_MORE_GOES	BIT(0)	/* what is above goes on */
#define PPE_TEST_LESS_ENDS	BIT(1)	/* what is below is not looked at any more */
#define PPE_TEST_PEAK		BIT(2)	/* there is a peak rate */
#define PPE_TEST_OVERHEAD	BIT(3)	/* a frame counts for more than its length */

/**
 * struct ppe_test_act - an action of a rule
 * @what: which one
 * @val: see there
 * @tpid: kind of a tag, 0 to say nothing
 * @pcp: its priority, or a negative value to say nothing
 * @mask: bits of the TOS that change
 * @v6: they are those of an IPv6 header
 * @rate: bytes per second
 * @burst: bytes at once
 * @pps: packets per second
 * @packets: at once
 * @group: group of psample
 * @trunc: so many bytes of a sample at most, or 0 for all
 * @how: what else a meter does
 * @off: the word of the header that holds the TOS
 * @late: its counters may be old when they are asked for
 * @id: number of the meter, for rules that share one, or 0
 */
struct ppe_test_act {
	enum ppe_test_do what;
	u32 val;
	u16 tpid;
	s8 pcp;
	u8 mask;
	bool v6;
	u32 rate;
	u32 burst;
	u32 pps;
	u32 packets;
	u32 group;
	u32 trunc;
	u8 how;
	u8 off;
	bool late;
	u32 id;
};

/* An attribute of flower, as it is in the request */
struct ppe_test_key {
	u16 type;
	u8 len;
	u8 val[16];
};

/**
 * struct ppe_test_tcf - a rule of flower, or of matchall without @key
 * @flower: which of the two
 * @out: for frames that leave
 * @proto: protocol of tc
 * @pref: its place, those with less go first
 * @chain: its chain
 * @bare: the protocol is not among the keys either. tc of iproute2 always puts it there.
 * @key: what it compares
 * @keys: how much of that
 * @act: what it does
 * @acts: how much of that
 * @like: frame that it was made for
 * @block: the ports' block that it is in, or 0 for a rule of one port
 */
struct ppe_test_tcf {
	bool flower;
	bool out;
	u16 proto;
	u16 pref;
	u32 chain;
	bool bare;
	struct ppe_test_key key[28];
	unsigned int keys;
	struct ppe_test_act act[5];
	unsigned int acts;
	unsigned int like;
	u32 block;
};

/* What tc says about a rule */
struct ppe_test_counted {
	bool in_hw;
	u64 packets;
	u64 bytes;
	u32 drops;
};

int ppe_test_tcf(struct ppe_test_net *n, unsigned int port,
		 const struct ppe_test_tcf *f, u32 flags, bool add);
struct ppe_test_counted ppe_test_tcf_get(struct ppe_test_net *n, unsigned int port,
					 const struct ppe_test_tcf *f);

#endif
