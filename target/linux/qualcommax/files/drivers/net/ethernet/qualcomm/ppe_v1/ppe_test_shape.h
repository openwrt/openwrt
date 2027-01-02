/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_TEST_SHAPE_H__
#define __PPE_TEST_SHAPE_H__

#include "ppe.h"
#include "ppe_test_flow.h"

/*
 * Queues of a client. The first two are for sparse flows. The others are lanes, all
 * of them for the one class there is, or two for each of three.
 */
#define PPE_TEST_SET		8
#define PPE_TEST_SPARSE		2

/* What the shaper has of the switch while nothing is shaped: nothing */
struct ppe_test_shape_was {
	unsigned int used[PPE_RES_COUNT];
	unsigned int acl;
	u32 ipg;
};

void ppe_test_shape_begin(struct ppe_test_flows *t,
			  struct ppe_test_shape_was *was);
void ppe_test_shape_end(struct ppe_test_flows *t,
			const struct ppe_test_shape_was *was,
			const char *what);
void ppe_test_shape_check(struct ppe_test_flows *t, const char *what);
unsigned int ppe_test_shape_load(struct ppe_test_flows *t,
				 const struct ppe_test_way *w);
void ppe_test_shape_feed(struct ppe_test_flows *t, const struct ppe_test_way *w);
unsigned int ppe_test_shape_lost(struct ppe_test_flows *t, const char *what);
unsigned int ppe_test_weight(struct ppe_test_flows *t, unsigned int queue);
u64 ppe_test_node_bps(struct ppe_test_flows *t, unsigned int queue);
u64 ppe_test_port_bps(struct ppe_test_flows *t, unsigned int port);
bool ppe_test_near(u64 is, u64 want);

#endif
