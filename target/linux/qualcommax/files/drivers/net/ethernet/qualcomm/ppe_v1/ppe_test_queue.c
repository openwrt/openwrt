// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Tests of the queues against the register model. The way of a frame is
 * followed through the tables as the switch would: from its destination,
 * priority and hash to a queue, a list, a node and a port.
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/bitfield.h>

#include "ppe_model.h"
#include "ppe_queue.h"
#include "ppe_test_hw.h"

struct ppe_test_q {
	struct kunit *test;
	struct ppe ppe;
	struct ppe_model *m;
};

static void ppe_test_queue_desc(const struct ppe_soc **soc, char *desc)
{
	strscpy(desc, (*soc)->name, KUNIT_PARAM_DESC_SIZE);
}

static const struct ppe_soc *ppe_test_queue_socs[] = {
	&ppe_soc_ipq8074,
	&ppe_soc_ipq6018,
};
KUNIT_ARRAY_PARAM(ppe_queue_soc, ppe_test_queue_socs, ppe_test_queue_desc);

static int ppe_test_queue_init(struct kunit *test)
{
	static const enum ppe_tbl_id zero[] = {
		PPE_TBL_AC_UNI_CNT, PPE_TBL_L0_SHAPER, PPE_TBL_L1_SHAPER,
		PPE_TBL_PORT_SHAPER, PPE_TBL_DSCP_QOS0, PPE_TBL_PCP_QOS0,
		PPE_TBL_FLOW_QOS0, PPE_TBL_PRIO_MAP,
	};
	const struct ppe_soc *const *soc = test->param_value;
	struct ppe_test_q *c;
	unsigned int i;

	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	test->priv = c;
	c->test = test;
	c->ppe.soc = *soc;
	c->ppe.clk_rate = 300000000;
	c->ppe.dev = kunit_device_register(test, "ppe-queue");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c->ppe.dev);
	KUNIT_ASSERT_EQ(test, ppe_core_init(&c->ppe), 0);
	c->m = ppe_model_create(&c->ppe);
	if (!c->m) {
		ppe_core_exit(&c->ppe);
		return -ENOMEM;
	}
	c->ppe.model = c->m;

	/* Only of these the driver counts on being 0 after a reset. */
	ppe_model_reset(c->m, 0x5a);
	for (i = 0; i < ARRAY_SIZE(zero); i++)
		memset(ppe_model_entry(c->m, zero[i], 0), 0,
		       array3_size(c->ppe.tbl[zero[i]].count, c->ppe.tbl[zero[i]].words,
				   sizeof(u32)));
	ppe_tbl_load(&c->ppe);
	KUNIT_ASSERT_EQ(test, ppe_queue_init(&c->ppe), 0);

	return 0;
}

static void ppe_test_queue_exit(struct kunit *test)
{
	struct ppe_test_q *c = test->priv;
	unsigned int i;

	if (!c || !c->m)
		return;

	KUNIT_EXPECT_EQ(test, ppe_tbl_verify(&c->ppe, NULL), 0);
	ppe_queue_exit(&c->ppe);
	for (i = 0; i < PPE_RES_COUNT; i++)
		KUNIT_EXPECT_EQ_MSG(test, ppe_res_used(&c->ppe, i), 0, "%u", i);
	KUNIT_EXPECT_EQ(test, c->m->torn, 0);
	KUNIT_EXPECT_EQ(test, c->m->unknown, 0);
	KUNIT_EXPECT_EQ(test, c->m->flush_bad, 0);
	KUNIT_EXPECT_EQ(test, c->m->sched_bad, 0);
	ppe_model_destroy(c->m);
	ppe_core_exit(&c->ppe);
}

static u32 ppe_test_q_reg(struct ppe_test_q *c, enum ppe_tbl_id id, u32 i)
{
	return *ppe_model_entry(c->m, id, i);
}

struct ppe_test_way {
	unsigned int queue;
	unsigned int node;
	unsigned int prio;	/* of the queue within the node */
	unsigned int weight;	/* of the queue within its list */
	unsigned int port;
	unsigned int list;	/* of the port, on the second level */
};

/* Follow a frame to its port, and see that the scheduler agrees with itself. */
static void ppe_test_follow(struct kunit *test, u32 idx, unsigned int prio,
			    unsigned int hash, struct ppe_test_way *w)
{
	struct ppe_test_q *c = test->priv;
	u32 map = ppe_test_q_reg(c, PPE_TBL_UCAST_MAP, idx);
	unsigned int profile = FIELD_GET(PPE_UCAST_PROFILE, map);
	u32 flow, l1, list;

	w->queue = FIELD_GET(PPE_UCAST_QUEUE, map) +
		   ppe_test_q_reg(c, PPE_TBL_UCAST_PRI_MAP, profile * 16 + prio) +
		   ppe_test_q_reg(c, PPE_TBL_UCAST_HASH_MAP, profile * 256 + hash);
	KUNIT_ASSERT_LT(test, w->queue, PPE_UCAST_QUEUES);

	flow = ppe_test_q_reg(c, PPE_TBL_L0_FLOW_MAP, w->queue);
	w->node = FIELD_GET(PPE_L0_NODE, flow);
	w->prio = FIELD_GET(PPE_L0_C_PRIO, flow);
	/* What is beyond the part that a queue is guaranteed goes last. */
	KUNIT_ASSERT_EQ(test, 0, FIELD_GET(PPE_L0_E_PRIO, flow));
	KUNIT_ASSERT_EQ(test, ppe_test_q_reg(c, PPE_TBL_L0_E_SP, w->node * 8),
			ppe_test_q_reg(c, PPE_TBL_L0_C_SP, w->node * 8));
	w->weight = FIELD_GET(PPE_L0_C_WEIGHT, flow);
	KUNIT_ASSERT_EQ(test, w->weight, FIELD_GET(PPE_L0_E_WEIGHT, flow));
	list = ppe_test_q_reg(c, PPE_TBL_L0_C_SP, w->node * 8 + w->prio);
	KUNIT_ASSERT_EQ(test, list, ppe_test_q_reg(c, PPE_TBL_L0_E_SP,
						   w->node * 8 + w->prio));
	KUNIT_ASSERT_LT(test, list, PPE_MODEL_L0_LISTS);

	l1 = ppe_test_q_reg(c, PPE_TBL_L1_FLOW_MAP, w->node);
	w->port = FIELD_GET(PPE_L1_PORT, l1);
	KUNIT_ASSERT_EQ(test, w->port, ppe_test_q_reg(c, PPE_TBL_L1_PORT_MAP,
						      w->node));
	KUNIT_ASSERT_EQ(test, w->port, ppe_test_q_reg(c, PPE_TBL_L0_PORT_MAP,
						      w->queue));
	w->list = ppe_test_q_reg(c, PPE_TBL_L1_C_SP,
				 w->port * 8 + FIELD_GET(PPE_L1_C_PRIO, l1));
	KUNIT_ASSERT_EQ(test, w->list,
			ppe_test_q_reg(c, PPE_TBL_L1_E_SP, w->port * 8 +
				       FIELD_GET(PPE_L1_E_PRIO, l1)));
	KUNIT_ASSERT_LT(test, w->list, PPE_MODEL_L1_LISTS);
	KUNIT_ASSERT_EQ(test, FIELD_GET(PPE_L1_C_WEIGHT, l1), 1);
	KUNIT_ASSERT_EQ(test, FIELD_GET(PPE_L1_E_WEIGHT, l1), 1);
}

/*
 * Every frame for a port ends in a queue of that port, sparse ones before the
 * others, and flows are spread over all queues of a class.
 */
static void ppe_test_ways(struct kunit *test)
{
	struct ppe_test_q *c = test->priv;
	struct ppe_port_queues *q = kunit_kcalloc(test, PPE_PORTS, sizeof(*q), GFP_KERNEL);
	unsigned int port, prio, hash, src;
	unsigned long lists = 0;

	KUNIT_ASSERT_NOT_NULL(test, q);
	for (port = 1; port <= c->ppe.soc->gmacs; port++)
		KUNIT_ASSERT_EQ(test, ppe_port_queues_alloc(&c->ppe, &q[port], port,
							    "test"), 0);
	q[0] = c->ppe.host;

	for (port = 0; port <= c->ppe.soc->gmacs; port++)
		for (src = 0; src < 4; src++)
			for (prio = 0; prio < 16; prio++) {
				unsigned long seen = 0;
				struct ppe_test_way w;

				for (hash = 0; hash < 256; hash++) {
					ppe_test_follow(test, PPE_UCAST_BY_PORT(src, port),
							prio, hash, &w);
					KUNIT_ASSERT_EQ(test, w.port, port);
					KUNIT_ASSERT_EQ(test, w.prio, prio >= 8);
					KUNIT_ASSERT_EQ(test, w.node, q[port].set.at.node);
					KUNIT_ASSERT_EQ(test, w.weight, 1);
					KUNIT_ASSERT_GE(test, w.queue, q[port].set.first);
					KUNIT_ASSERT_LT(test, w.queue, q[port].set.first + 8);
					seen |= BIT(w.queue - q[port].set.first);
				}
				KUNIT_EXPECT_EQ(test, seen, prio >= 8 ? 0xf0 : 0x0f);
				if (!src && !prio) {
					KUNIT_EXPECT_FALSE(test, lists & BIT(w.list));
					lists |= BIT(w.list);
				}
			}

	/* Copies have a node of their own at the same port. */
	for (port = 0; port <= c->ppe.soc->gmacs; port++) {
		unsigned int first = 256 + (port ? 16 + (port - 1) * 4 : 0);

		for (prio = 0; prio < 16; prio++) {
			u32 class = ppe_test_q_reg(c, PPE_TBL_MCAST_PRI_MAP,
						   port * 16 + prio);
			u32 flow = ppe_test_q_reg(c, PPE_TBL_L0_FLOW_MAP,
						  first + class);

			KUNIT_EXPECT_EQ(test, class, prio >= 8);
			KUNIT_EXPECT_EQ(test, FIELD_GET(PPE_L0_NODE, flow),
					q[port].mcast.node);
			KUNIT_EXPECT_EQ(test, FIELD_GET(PPE_L0_C_PRIO, flow), class);
			KUNIT_EXPECT_NE(test, q[port].mcast.node, q[port].set.at.node);
			KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_L1_PORT_MAP,
							     q[port].mcast.node), port);
		}
	}

	for (port = 1; port <= c->ppe.soc->gmacs; port++)
		ppe_port_queues_free(&c->ppe, &q[port]);
}

/* The CPU's frames find their queue by a code as well, for every source. */
static void ppe_test_host_ways(struct kunit *test)
{
	struct ppe_test_q *c = test->priv;
	unsigned int src, code, hash, ring;
	struct ppe_test_way w;

	for (src = 0; src < 4; src++)
		for (code = 0; code < 256; code++) {
			ppe_test_follow(test, PPE_UCAST_BY_CODE(src, code), code % 16,
					code, &w);
			KUNIT_ASSERT_EQ(test, w.port, 0);
			KUNIT_ASSERT_EQ(test, w.node, c->ppe.host.set.at.node);
		}

	/* A full ring stops the queues that lead to it and no others. */
	for (ring = 0; ring < 4; ring++) {
		const u32 *map = ppe_model_entry(c->m, PPE_TBL_RING_QUEUE_MAP,
						 15 - ring);
		unsigned int i, n = 0;

		for (hash = 0; hash < 256; hash++) {
			ppe_test_follow(test, PPE_UCAST_BY_PORT(0, 0), hash % 16, hash,
					&w);
			KUNIT_ASSERT_EQ(test, map[w.queue / 32] >> w.queue % 32 & 1,
					w.queue % 4 == ring);
		}
		for (i = 0; i < PPE_ALL_QUEUES; i++)
			n += map[i / 32] >> i % 32 & 1;
		/* Two of its set, and one for copies to many */
		KUNIT_EXPECT_EQ(test, n, ring < 2 ? 3 : 2);
	}
}

/* No two queues of different nodes or classes share a list. */
static void ppe_test_lists(struct kunit *test)
{
	struct ppe_test_q *c = test->priv;
	struct ppe_qset s[24];
	u8 *owner;
	unsigned int i, n, list;
	u32 flow;

	owner = kunit_kzalloc(test, 256, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, owner);

	for (n = 0; n < ARRAY_SIZE(s); n++)
		if (ppe_qset_alloc(&c->ppe, &s[n], n % PPE_QLAYOUTS,
				   1 + n % c->ppe.soc->gmacs, "test"))
			break;
	KUNIT_ASSERT_GT(test, n, 10);

	for (i = 0; i < n; i++) {
		unsigned int q, size = ppe_res_used(&c->ppe, PPE_RES_QUEUE);

		for (q = s[i].first; q < size && q < 256; q++) {
			flow = ppe_test_q_reg(c, PPE_TBL_L0_FLOW_MAP, q);
			if (FIELD_GET(PPE_L0_NODE, flow) != s[i].at.node)
				break;
			list = ppe_test_q_reg(c, PPE_TBL_L0_C_SP, s[i].at.node * 8 +
					      FIELD_GET(PPE_L0_C_PRIO, flow));
			KUNIT_ASSERT_LT(test, list, 256);
			KUNIT_EXPECT_TRUE_MSG(test, !owner[list] ||
					      owner[list] == 1 + i * 8 +
					      FIELD_GET(PPE_L0_C_PRIO, flow),
					      "list %u", list);
			owner[list] = 1 + i * 8 + FIELD_GET(PPE_L0_C_PRIO, flow);
		}
	}
	while (n--)
		ppe_qset_free(&c->ppe, &s[n]);
}

/* Take what there is, in every order things can run out, and give it back. */
static void ppe_test_exhaust(struct kunit *test)
{
	static const enum ppe_res_id res[] = {
		PPE_RES_QUEUE, PPE_RES_NODE, PPE_RES_DRR,
	};
	struct ppe_test_q *c = test->priv;
	unsigned int before[PPE_RES_COUNT], i, j;

	for (i = 0; i < PPE_RES_COUNT; i++)
		before[i] = ppe_res_used(&c->ppe, i);

	for (i = 0; i < ARRAY_SIZE(res); i++) {
		struct ppe_port_queues q = {};
		struct ppe_qset s = {};
		unsigned int left;
		int first, *took;

		took = kunit_kcalloc(test, 512, sizeof(*took), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, took);
		for (left = 0; left < 512; left++) {
			first = ppe_res_get(&c->ppe, res[i], 1, 1, "hog");
			if (first < 0)
				break;
			took[left] = first;
		}
		KUNIT_EXPECT_EQ(test, ppe_qset_alloc(&c->ppe, &s, PPE_QLAYOUT_2X4, 1,
						     "test"), -ENOSPC);
		KUNIT_EXPECT_EQ(test, ppe_port_queues_alloc(&c->ppe, &q, 1, "test"),
				-ENOSPC);
		/* One node is enough for the copies but not for the rest. */
		ppe_res_put(&c->ppe, res[i], took[--left], 1);
		KUNIT_EXPECT_EQ(test, ppe_port_queues_alloc(&c->ppe, &q, 1, "test"),
				-ENOSPC);
		while (left--)
			ppe_res_put(&c->ppe, res[i], took[left], 1);
		for (j = 0; j < PPE_RES_COUNT; j++)
			KUNIT_EXPECT_EQ(test, ppe_res_used(&c->ppe, j), before[j]);
	}
}

static void ppe_test_limits(struct kunit *test)
{
	static const int speed[] = { 10, 100, 1000, 2500, 5000, 10000 };
	static const unsigned int frame[] = { 1522, 9022, 12288 };
	struct ppe_test_q *c = test->priv;
	const struct ppe_soc *soc = c->ppe.soc;
	struct ppe_port_queues q = {};
	struct ppe_qset set;
	struct ppe_ac_uni e;
	struct ppe_ac_mul mul;
	struct ppe_ac_grp grp;
	unsigned int i, j, k;
	const u32 *w;

	KUNIT_ASSERT_EQ(test, ppe_port_queues_alloc(&c->ppe, &q, 1, "test"), 0);
	for (i = 0; i < ARRAY_SIZE(speed); i++)
		for (j = 0; j < ARRAY_SIZE(frame); j++) {
			ppe_port_queues_limit(&c->ppe, &q, speed[i], frame[j]);
			for (k = 0; k < 8; k++) {
				ppe_unpack_ac_uni(ppe_model_entry(c->m, PPE_TBL_AC_UNI,
								  q.set.first + k), &e);
				KUNIT_EXPECT_EQ(test, e.enable, 1);
				KUNIT_EXPECT_EQ(test, e.dynamic, 1);
				KUNIT_EXPECT_EQ(test, e.force, 0);
				KUNIT_EXPECT_LE(test, e.ceiling, soc->queue_ceiling);
				KUNIT_EXPECT_GE(test, e.ceiling * 256,
						min(2 * frame[j], soc->queue_ceiling * 256u));
				if (e.ceiling > 2 * DIV_ROUND_UP(frame[j], 256))
					KUNIT_EXPECT_LE(test, e.ceiling * 256 * 8,
							speed[i] * 5000);
			}
		}
	ppe_port_queues_free(&c->ppe, &q);

	/*
	 * A queue of a shaper drops whoever sends, and begins at three quarters of what
	 * it may hold.
	 */
	set = c->ppe.host.set;
	set.first = 200;
	for (k = 1; k < 4; k++) {
		i = ppe_model_entry(c->m, PPE_TBL_AC_UNI, 205)[0];
		ppe_qset_limit(&c->ppe, &set, 3, 5, 400, k);
		KUNIT_EXPECT_EQ(test, ppe_model_entry(c->m, PPE_TBL_AC_UNI, 205)[0], i);
		ppe_unpack_ac_uni(ppe_model_entry(c->m, PPE_TBL_AC_UNI, 202 + k % 2 + 1), &e);
		KUNIT_EXPECT_EQ(test, e.force, 1);
		KUNIT_EXPECT_EQ(test, e.wred, 1);
		KUNIT_EXPECT_EQ(test, e.group, k);
		KUNIT_EXPECT_EQ(test, e.ceiling, 400);
		KUNIT_EXPECT_EQ(test, e.gap_grn_min, 100);
	}

	/* The host's queues are never told to drop a frame of its own. */
	for (k = 0; k < 8; k++) {
		ppe_unpack_ac_uni(ppe_model_entry(c->m, PPE_TBL_AC_UNI,
						  c->ppe.host.set.first + k), &e);
		KUNIT_EXPECT_EQ(test, e.ceiling, soc->queue_ceiling);
	}
	for (k = 0; k < 44; k++) {
		ppe_unpack_ac_mul(ppe_model_entry(c->m, PPE_TBL_AC_MUL, k), &mul);
		KUNIT_EXPECT_EQ(test, mul.enable, 1);
		KUNIT_EXPECT_EQ(test, mul.ceiling, soc->mcast_ceiling);
	}
	/* Drops without a color begin at the ceiling: 36 buffers later they end. */
	w = ppe_model_entry(c->m, PPE_TBL_AC_MUL, 0);
	KUNIT_EXPECT_EQ(test, w[0], BIT(0) | soc->mcast_ceiling << 16);
	KUNIT_EXPECT_EQ(test, w[1], 0);
	KUNIT_EXPECT_EQ(test, w[2], 36 << (71 - 64));
	ppe_unpack_ac_grp(ppe_model_entry(c->m, PPE_TBL_AC_GRP, 0), &grp);
	KUNIT_EXPECT_EQ(test, grp.limit, soc->buffers);
}

/* Queues of a layout for a frame, as ppe_queue.h describes them */
static const struct {
	u8 classes;		/* beside the sparse one */
	u8 spread;		/* queues of each */
	bool lanes;		/* the port number chooses, and the sparse ones are first */
	bool ds3;		/* no frame is for the third class */
} ppe_test_layouts[] = {
	[PPE_QLAYOUT_2X4] = { 1, 4 },
	[PPE_QLAYOUT_2X2] = { 1, 2 },
	[PPE_QLAYOUT_LANES_6] = { 1, 6, true },
	[PPE_QLAYOUT_LANES_3X2] = { 3, 2, true },
	/* The one for its second lanes has no set of its own. */
	[PPE_QLAYOUT_LANES_DS3] = { 3, 2, true, true },
};

/* What a priority stands for: 0 best effort, 1 bulk, 2 video, 3 sparse */
static unsigned int ppe_test_prio_class(unsigned int prio, bool ds3)
{
	switch (prio) {
	case PPE_PRIO_BULK:
		return 1;
	case PPE_PRIO_VIDEO:
		return ds3 ? 0 : 2;
	case PPE_PRIO_LOW_DELAY:
		return ds3 ? 3 : 2;
	case PPE_PRIO_CS4_CS5:
		return ds3 ? 0 : 3;
	default:
		return prio >= PPE_PRIO_SPARSE ? 3 : 0;
	}
}

/*
 * A lane has the frames of its flows whatever their priority is. With classes the
 * second queue has those that are sparse for their DSCP.
 */
static unsigned int ppe_test_layout_queue(enum ppe_qlayout layout,
					  unsigned int prio, unsigned int hash,
					  unsigned int lane)
{
	unsigned int class = ppe_test_prio_class(prio, ppe_test_layouts[layout].ds3);
	unsigned int spread = ppe_test_layouts[layout].spread;

	if (!ppe_test_layouts[layout].lanes)
		return (class == 3 ? spread : 0) + hash % spread;
	if (ppe_test_layouts[layout].classes == 1)
		return 2 + lane;

	return class == 3 ? 1 : 2 + class * spread + lane;
}

/*
 * List of a queue within its node. First come queues that no other flow may join, then
 * those that a DSCP leads to, and last what takes turns.
 */
static unsigned int ppe_test_layout_list(enum ppe_qlayout layout, unsigned int queue)
{
	if (!ppe_test_layouts[layout].lanes)
		return queue >= ppe_test_layouts[layout].spread;
	if (queue >= 2)
		return 0;

	return ppe_test_layouts[layout].classes > 1 && !queue ? 2 : 1;
}

/* Where the frames for a set go, by priority and hash. @step: 0 first, 1 weighed, 2 led */
static void ppe_test_layout_follow(struct kunit *test, unsigned int i, const struct ppe_qset *s,
				   const struct ppe_qnode *at, unsigned int step)
{
	unsigned int lanes = ppe_test_layouts[i].lanes ? ppe_test_layouts[i].spread : 1;
	unsigned int k, prio, lane, queue, list, weight;
	struct ppe_test_way w;

	for (k = 0; k < 16 * 256 * lanes; k++) {
		prio = k / (256 * lanes);
		lane = k / 256 % lanes;
		ppe_test_follow(test, PPE_UCAST_BY_PORT(1, 100 + 10 * i + lane), prio, k % 256, &w);
		queue = ppe_test_layout_queue(i, prio, k % 256, lane);
		list = ppe_test_layout_list(i, queue);
		weight = 1;
		if (ppe_test_layouts[i].classes > 1 && queue > 1) {
			if (step)
				weight = 4 * step + 100 * (queue / 2 - 1);
			if (step == 2 && !(queue % 2))
				list = 3;
		}
		KUNIT_ASSERT_EQ(test, w.queue - s->first, queue);
		KUNIT_ASSERT_EQ(test, w.node, at->node);
		KUNIT_ASSERT_EQ(test, w.port, 1);
		KUNIT_ASSERT_EQ_MSG(test, w.prio, list, "%u of %u, step %u", queue, i, step);
		KUNIT_ASSERT_EQ(test, w.weight, weight);
	}
}

/* Sets that share a node: who goes first there, who takes turns, and for how much */
static void ppe_test_nodes(struct kunit *test)
{
	struct ppe_test_q *c = test->priv;
	struct ppe *ppe = &c->ppe;
	struct ppe_qset s[ARRAY_SIZE(ppe_test_layouts)];
	unsigned int used = ppe_res_used(ppe, PPE_RES_NODE);
	unsigned int i, hash, step, class, lane, lanes;
	struct ppe_test_way w;
	struct ppe_qnode at;

	KUNIT_ASSERT_EQ(test, ppe_qnode_alloc(ppe, &at, 1, "test"), 0);
	for (i = PPE_QLAYOUT_2X4; i < ARRAY_SIZE(s); i++) {
		if (!ppe_test_layouts[i].classes)
			continue;
		KUNIT_ASSERT_EQ(test, ppe_qset_join(ppe, &s[i], i, &at, "test"), 0);
		lanes = ppe_test_layouts[i].lanes ? ppe_test_layouts[i].spread : 1;
		for (lane = 0; lane < lanes; lane++)
			ppe_qset_map(ppe, &s[i], 100 + 10 * i + lane, lane);
		for (class = 0; class < ppe_test_layouts[i].classes; class++)
			KUNIT_EXPECT_EQ(test, ppe_qset_first(&s[i], class) - s[i].first,
					(ppe_test_layouts[i].lanes ? 2 : 0) +
					class * ppe_test_layouts[i].spread);
	}
	KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_NODE), used + 1);

	/* As they are, then with weights, and last with a queue that leads each class */
	for (step = 0; step < 3; step++) {
		for (i = 0; i < ARRAY_SIZE(s) && step; i++) {
			if (ppe_test_layouts[i].classes < 3)
				continue;
			if (step == 2)
				ppe_qset_lead(ppe, &s[i]);
			for (class = 0; class < 3; class++)
				ppe_qset_weigh(ppe, &s[i], class, 4 * step + 100 * class);
		}
		for (i = PPE_QLAYOUT_2X4; i < ARRAY_SIZE(s); i++)
			if (ppe_test_layouts[i].classes)
				ppe_test_layout_follow(test, i, &s[i], &at, step);
	}

	/* One queue alone gets every frame for a number. */
	for (i = 0; i < 8; i++) {
		ppe_qset_map_one(ppe, &s[PPE_QLAYOUT_LANES_3X2], 90, i);
		for (hash = 0; hash < 4 * 16 * 256; hash += 7) {
			ppe_test_follow(test, PPE_UCAST_BY_PORT(hash / (16 * 256), 90),
					hash / 256 % 16, hash % 256, &w);
			KUNIT_ASSERT_EQ(test, w.queue, s[PPE_QLAYOUT_LANES_3X2].first + i);
		}
	}

	/* Those that stay are not touched when one goes. */
	ppe_qset_open(ppe, &s[PPE_QLAYOUT_2X4], true);
	ppe_qset_open(ppe, &s[PPE_QLAYOUT_2X2], true);
	ppe_qset_leave(ppe, &s[PPE_QLAYOUT_2X4]);
	for (i = 0; i < 8; i++)
		KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_ENQ_DIS,
						     s[PPE_QLAYOUT_2X4].first + i), 1);
	for (i = 0; i < 4; i++)
		KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_ENQ_DIS,
						     s[PPE_QLAYOUT_2X2].first + i), 0);
	ppe_qset_leave(ppe, &s[PPE_QLAYOUT_LANES_DS3]);
	ppe_qset_leave(ppe, &s[PPE_QLAYOUT_LANES_6]);
	ppe_qset_leave(ppe, &s[PPE_QLAYOUT_LANES_3X2]);
	ppe_qset_leave(ppe, &s[PPE_QLAYOUT_2X2]);
	ppe_qnode_free(ppe, &at);
}

/*
 * Queues of a group share its limit. Each has its own as well, and may not have more
 * than twice of what the group has left.
 */
static void ppe_test_groups(struct kunit *test)
{
	struct ppe_test_q *c = test->priv;
	struct ppe *ppe = &c->ppe;
	struct ppe_qnode at;
	struct ppe_ac_uni e;
	struct ppe_ac_grp grp;
	struct ppe_qset s;
	unsigned int i;

	KUNIT_ASSERT_EQ(test, ppe_qnode_alloc(ppe, &at, 1, "test"), 0);
	KUNIT_ASSERT_EQ(test, ppe_qset_join(ppe, &s, PPE_QLAYOUT_LANES_3X2, &at, "test"), 0);
	for (i = 0; i < 2; i++) {
		/* Two thirds of the memory are the most that anybody asks for. */
		u16 ask = i ? ppe->soc->buffers * 2 / 3 : 60;
		unsigned int j;

		ppe_qset_limit(ppe, &s, 0, 3, ask / 2, 2 + i);
		ppe_qset_limit(ppe, &s, 3, 8, ask, 2 + i);
		for (j = 0; j < 8; j++) {
			ppe_unpack_ac_uni(ppe_model_entry(c->m, PPE_TBL_AC_UNI,
							  s.first + j), &e);
			KUNIT_EXPECT_TRUE(test, e.enable);
			KUNIT_EXPECT_EQ(test, e.group, 2 + i);
			KUNIT_EXPECT_TRUE(test, e.dynamic);
			KUNIT_EXPECT_EQ(test, e.weight, 7);
			KUNIT_EXPECT_EQ(test, e.ceiling, j < 3 ? ask / 2 : ask);
			KUNIT_EXPECT_EQ(test, e.grn_resume, 36);
		}
		ppe_group_limit(ppe, 2 + i, 100 + i);
	}
	for (i = 0; i < 4; i++) {
		ppe_unpack_ac_grp(ppe_model_entry(c->m, PPE_TBL_AC_GRP, i), &grp);
		KUNIT_EXPECT_FALSE(test, grp.enable);
		if (i != 1)
			KUNIT_EXPECT_EQ(test, grp.limit,
					i ? 98 + i : ppe->soc->buffers);
		/* What waits is counted from bit 4 on. */
		*ppe_model_entry(c->m, PPE_TBL_AC_GRP_CNT, i) = (i * 1000 + 7) << 4 | 0xf;
		KUNIT_EXPECT_EQ(test, ppe_group_depth(ppe, i), i * 1000 + 7);
	}
	ppe_qset_leave(ppe, &s);
	ppe_qnode_free(ppe, &at);
}

/*
 * As Qualcomm's switch driver has it, in adpt_hppe_shaper.c: a rate of 1 is
 * clock / (slot * unit) bits per second, and a burst of 1 is 65536 / unit bytes.
 */
static const u32 ppe_test_unit[] = { 2048 * 8, 512 * 8, 128 * 8, 32 * 8, 8 * 8, 2 * 8, 4, 1 };

/**
 * ppe_test_rate_of() - what a token bucket lets through
 * @ppe: the packet engine
 * @slot: clocks between two fillings, per bucket
 * @rate: the rate that the switch was told
 * @unit: and its unit
 *
 * Return: thousandths of a bit per second.
 */
u64 ppe_test_rate_of(const struct ppe *ppe, unsigned int slot, u32 rate,
		     unsigned int unit)
{
	return div_u64(mul_u64_u64_div_u64((u64)rate * 1000, ppe->clk_rate, slot),
		       ppe_test_unit[unit]);
}

static void ppe_test_bucket_is(struct kunit *test, enum ppe_bucket_kind kind,
			       u64 bps, u32 burst)
{
	static const unsigned int slots[] = {
		[PPE_BUCKET_QUEUE] = 300, [PPE_BUCKET_NODE] = 64,
		[PPE_BUCKET_PORT] = 8, [PPE_BUCKET_METER] = 600,
	};
	struct ppe_test_q *c = test->priv;
	unsigned int bits = kind == PPE_BUCKET_METER ? 16 : 14, unit;
	u64 step, got, size;
	struct ppe_bucket b;
	int ret;

	ret = ppe_bucket(&c->ppe, kind, bps, burst, &b);
	for (unit = 0; unit < 8; unit++) {
		/* The largest rate and burst of a unit */
		got = ppe_test_rate_of(&c->ppe, slots[kind], BIT(18), unit);
		size = (u64)(BIT(bits) - 1) * 65536 / ppe_test_unit[unit];
		if (bps * 1000 < got && burst <= size)
			break;
	}
	step = unit < 8 ? ppe_test_rate_of(&c->ppe, slots[kind], 1, unit) + 1 : U64_MAX;
	if (bps * 1000 < step) {
		KUNIT_EXPECT_EQ_MSG(test, ret, -ERANGE, "%u: %llu, %u", kind, bps, burst);
		return;
	}
	KUNIT_ASSERT_EQ_MSG(test, ret, 0, "%u: %llu, %u", kind, bps, burst);
	KUNIT_EXPECT_EQ_MSG(test, b.unit, unit, "%u: %llu, %u", kind, bps, burst);
	KUNIT_EXPECT_LT(test, b.rate, BIT(18));
	KUNIT_EXPECT_LT(test, b.burst, BIT(bits));
	KUNIT_EXPECT_GT(test, b.rate, 0);

	/* Never more than asked for */
	got = ppe_test_rate_of(&c->ppe, slots[kind], b.rate, unit);
	KUNIT_EXPECT_LE_MSG(test, got, bps * 1000, "%u: %llu", kind, bps);
	KUNIT_EXPECT_GT_MSG(test, got + step + 1000, bps * 1000, "%u: %llu", kind, bps);
	size = (u64)b.burst * 65536;
	KUNIT_EXPECT_GE(test, size, (u64)burst * ppe_test_unit[unit]);
	KUNIT_EXPECT_LT(test, size, (u64)burst * ppe_test_unit[unit] + 65536);
}

static void ppe_test_buckets(struct kunit *test)
{
	static const u64 rates[] = {
		0, 1, 8, 5000, 64000, 1000000, 9999999, 40000000, 100000000, 950000000,
		2500000000, 10000000000, 100000000000, 1000000000000000,
	};
	static const u32 bursts[] = { 0, 1, 1514, 4096, 12288, 65535, 1000000, 1U << 30,
				      U32_MAX };
	unsigned int kind, i, j;

	for (kind = PPE_BUCKET_QUEUE; kind <= PPE_BUCKET_METER; kind++)
		for (i = 0; i < ARRAY_SIZE(rates); i++)
			for (j = 0; j < ARRAY_SIZE(bursts); j++)
				ppe_test_bucket_is(test, kind, rates[i], bursts[j]);
}

/*
 * A rate at each level. What it lets through as it starts is the burst and not
 * what is left from an earlier rate that counted in another unit.
 */
static void ppe_test_rates(struct kunit *test)
{
	struct ppe_test_q *c = test->priv;
	struct ppe *ppe = &c->ppe;
	struct ppe_node_shaper e;
	struct ppe_port_shaper p;
	struct ppe_qnode at;
	struct ppe_bucket b;
	struct ppe_qset s;
	unsigned int i, j, k;
	static const struct {
		u64 bps;
		u32 burst;
		int ret;
	} rows[] = {
		{ 100000000, 4096 }, { 90000000, 4096 }, { 90000000, 60000 },
		{ 1000000000, 60000 }, { 10000000000, 200000 },
		{ 1000000000000000, 4096, -ERANGE }, { 100000000, 4096 }, { 0, 0 },
		{ 0, 0 }, { 1, 4096, -ERANGE }, { 100000000, 4096 }, { 1, 4096, -ERANGE },
		{ 0, 0 },
	};
	static const struct {
		u8 class;		/* 4 for the first queue of the second one */
		u8 first;
		u8 num;
	} parts[] = { { 3, 1, 1 }, { 0, 2, 2 }, { 1, 4, 2 }, { 2, 6, 2 }, { 4, 4, 1 } };
	int unit_was[3] = { -1, -1, -1 };
	bool stayed = false;

	KUNIT_ASSERT_EQ(test, ppe_qnode_alloc(ppe, &at, 2, "test"), 0);
	KUNIT_ASSERT_EQ(test, ppe_qset_join(ppe, &s, PPE_QLAYOUT_LANES_3X2, &at, "test"), 0);
	for (k = 0; k < ARRAY_SIZE(rows) * ARRAY_SIZE(parts); k++) {
		unsigned int part = k / ARRAY_SIZE(rows), queue = s.first + parts[part].first;
		u32 *owes = ppe_model_entry(c->m, PPE_TBL_PORT_SHAPER_SIGN, 2);
		u32 was[3][3], *w[3] = {
			ppe_model_entry(c->m, PPE_TBL_L1_SHAPER, at.node),
			ppe_model_entry(c->m, PPE_TBL_L0_SHAPER, queue),
			ppe_model_entry(c->m, PPE_TBL_PORT_SHAPER, 2),
		};
		u32 *credit[3] = {
			ppe_model_entry(c->m, PPE_TBL_L1_CREDIT, at.node),
			ppe_model_entry(c->m, PPE_TBL_L0_CREDIT, queue),
			ppe_model_entry(c->m, PPE_TBL_PORT_CREDIT, 2),
		};
		static const enum ppe_bucket_kind kinds[] = {
			PPE_BUCKET_NODE, PPE_BUCKET_QUEUE, PPE_BUCKET_PORT,
		};
		int ret[3];

		i = k % ARRAY_SIZE(rows);
		*owes = 1;
		for (j = 0; j < 3; j++) {
			memcpy(was[j], w[j], (j < 2 ? 3 : 2) * sizeof(u32));
			credit[j][0] = 0x1234;
			if (j < 2)
				credit[j][1] = 0x1234;
		}
		ret[0] = ppe_qnode_rate(ppe, &at, rows[i].bps, rows[i].burst);
		ret[1] = parts[part].class == 4 ?
			 ppe_qset_lead_rate(ppe, &s, 1, rows[i].bps, rows[i].burst) :
			 ppe_qset_guarantee(ppe, &s, parts[part].class, rows[i].bps,
					    rows[i].burst);
		ret[2] = ppe_port_rate(ppe, 2, rows[i].bps, rows[i].burst);
		for (j = 0; j < 3; j++) {
			unsigned int unit;
			bool on;

			KUNIT_EXPECT_EQ_MSG(test, ret[j], rows[i].ret, "%u, %u", i, j);
			if (rows[i].ret) {
				KUNIT_EXPECT_EQ(test, memcmp(was[j], w[j],
							     (j < 2 ? 3 : 2) * sizeof(u32)),
						0);
				KUNIT_EXPECT_EQ(test, credit[j][0], 0x1234);
				continue;
			}
			if (j < 2) {
				ppe_unpack_node_shaper(w[j], &e);
				on = e.c_enable;
				/*
				 * What the first bucket refuses must not go by the other,
				 * but a queue may have more than it is guaranteed.
				 */
				KUNIT_EXPECT_EQ(test, e.e_enable, j ? 0 : e.c_enable);
				KUNIT_EXPECT_EQ(test, e.eir, 0);
				KUNIT_EXPECT_EQ(test, e.ebs, 0);
				KUNIT_EXPECT_EQ(test, e.coupling, 0);
				KUNIT_EXPECT_EQ(test, e.packets, 0);
				p.cir = e.cir;
				p.cbs = e.cbs;
				unit = e.unit;
			} else {
				ppe_unpack_port_shaper(w[j], &p);
				on = p.enable;
				KUNIT_EXPECT_EQ(test, p.packets, 0);
				unit = p.unit;
			}
			KUNIT_EXPECT_EQ_MSG(test, on, !!rows[i].bps, "%u, %u", i, j);
			if (!on) {
				/* Nothing is owed any more. */
				KUNIT_EXPECT_EQ(test, credit[j][0], 0);
				if (j < 2)
					KUNIT_EXPECT_EQ(test, credit[j][1], 0);
				unit_was[j] = -1;
				continue;
			}
			/* ppe_test_buckets() is about these numbers. */
			KUNIT_ASSERT_EQ(test, ppe_bucket(ppe, kinds[j], rows[i].bps,
							 rows[i].burst, &b), 0);
			KUNIT_EXPECT_EQ(test, p.cir, b.rate);
			KUNIT_EXPECT_EQ(test, p.cbs, b.burst);
			KUNIT_EXPECT_EQ(test, unit, b.unit);
			KUNIT_EXPECT_EQ_MSG(test, credit[j][0],
					    unit == unit_was[j] ? 0x1234 : 0,
					    "%u, %u", i, j);
			if (j < 2)
				KUNIT_EXPECT_EQ(test, credit[j][1], credit[j][0]);
			stayed |= unit == unit_was[j];
			unit_was[j] = unit;
		}
		KUNIT_EXPECT_EQ(test, *owes, credit[2][0] ? 1 : 0);
		/* Only what was asked for, and all of it */
		for (j = 0; j < 8; j++)
			KUNIT_EXPECT_EQ(test, !!memchr_inv(ppe_model_entry(c->m, PPE_TBL_L0_SHAPER,
									   s.first + j), 0,
							   3 * sizeof(u32)),
					j >= parts[part].first &&
					j < parts[part].first + parts[part].num &&
					memchr_inv(w[1], 0, 3 * sizeof(u32)));
	}

	KUNIT_EXPECT_TRUE(test, stayed);

	/* The next owner of the queues begins without a rate. */
	for (i = 0; i < 4; i++)
		KUNIT_ASSERT_EQ(test, ppe_qset_guarantee(ppe, &s, i, 1000000, 4096), 0);
	for (i = 0; i < 8; i++)
		*ppe_model_entry(c->m, PPE_TBL_L0_CREDIT, s.first + i) = 1;
	ppe_qset_leave(ppe, &s);
	for (i = 0; i < 8; i++) {
		KUNIT_EXPECT_NULL(test, memchr_inv(ppe_model_entry(c->m, PPE_TBL_L0_SHAPER,
								   s.first + i), 0,
						   3 * sizeof(u32)));
		KUNIT_EXPECT_EQ(test, 0, *ppe_model_entry(c->m, PPE_TBL_L0_CREDIT, s.first + i));
	}
	ppe_qnode_free(ppe, &at);

	/* A slot is what the switch is told it is. */
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_SHP_SLOT_L0, 0), 300);
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_SHP_SLOT_L1, 0), 64);
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_SHP_SLOT_PORT, 0), 8);
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_METER_SLOT, 0), 600);
}

static void ppe_test_port_frame(void *arg, u32 reg)
{
	struct ppe_test_q *c = arg;

	guard(spinlock_irqsave)(&c->m->lock);
	ppe_model_port_pays(c->m, 2);
}

/*
 * A frame leaves the port after each write with which its rate comes, changes or goes.
 * Whenever that was, the port sends the next one.
 */
static void ppe_test_port_owes(struct kunit *test)
{
	static const u64 rates[] = { 100000000, 0, 64000, 1000000000, 0, 0 };
	struct ppe_test_q *c = test->priv;
	unsigned int i;
	int ret;

	c->m->wrote_arg = c;
	for (i = 0; i < ARRAY_SIZE(rates); i++) {
		ppe_test_port_frame(c, 0);
		c->m->wrote = ppe_test_port_frame;
		ret = ppe_port_rate(&c->ppe, 2, rates[i], 4096);
		c->m->wrote = NULL;
		KUNIT_EXPECT_EQ(test, ret, 0);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_model_port_pays(c->m, 2), "rate %u", i);
	}
}

static void ppe_test_open_close(struct kunit *test)
{
	struct ppe_test_q *c = test->priv;
	struct ppe_port_queues q = {};
	unsigned int i, before;

	KUNIT_ASSERT_EQ(test, ppe_port_queues_alloc(&c->ppe, &q, 2, "test"), 0);
	for (i = 0; i < 8; i++)
		KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_ENQ_DIS,
						     q.set.first + i), 1);
	ppe_port_queues_open(&c->ppe, &q, true);
	for (i = 0; i < 8; i++) {
		KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_ENQ_DIS,
						     q.set.first + i), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_DEQ_DIS,
						     q.set.first + i), 0);
		*ppe_model_entry(c->m, PPE_TBL_AC_UNI_CNT, q.set.first + i) = i + 1;
	}
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_ENQ_DIS, 256 + 20), 0);
	KUNIT_EXPECT_EQ(test, ppe_qset_depth(&c->ppe, &q.set), 36);

	/* Closing drops what is there, eight queues and two of copies. */
	before = c->m->flushes;
	c->m->delay = 3;
	ppe_port_queues_open(&c->ppe, &q, false);
	KUNIT_EXPECT_EQ(test, c->m->flushes - before, 10);
	KUNIT_EXPECT_EQ(test, ppe_qset_depth(&c->ppe, &q.set), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_ENQ_DIS, 256 + 20), 1);
	KUNIT_EXPECT_TRUE(test, ppe_test_q_reg(c, PPE_TBL_CLK_GATE, 0) &
				PPE_CLK_GATE_QM);

	/* A flush that fails or never ends is reported, and the rest still run. */
	before = c->m->flushes;
	c->m->flush_fail = 1;
	KUNIT_EXPECT_EQ(test, ppe_qset_flush(&c->ppe, &q.set), -EIO);
	c->m->flush_lose = 1;
	KUNIT_EXPECT_EQ(test, ppe_qset_flush(&c->ppe, &q.set), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, c->m->flushes - before, 16);
	KUNIT_EXPECT_EQ(test, ppe_qset_flush(&c->ppe, &q.set), 0);
	ppe_port_queues_free(&c->ppe, &q);
}

/* The receive table is for every way to the host. */
static void ppe_test_table(struct kunit *test)
{
	struct ppe_test_q *c = test->priv;
	const struct ppe_qset *s = &c->ppe.host.set;
	struct ppe_test_way w;
	unsigned int i, n, ring;
	u8 table[256];

	/* A number of another device's interface has one queue, whatever the table says. */
	ppe_host_name(&c->ppe, 200);
	for (n = 0; n < 3; n++) {
		for (i = 0; i < 256; i++)
			table[i] = (i * 7 + n) % 4;
		ppe_host_table_set(&c->ppe, table);
		for (i = 0; i < 256 * 4; i++) {
			u32 way = i < 256 ? PPE_UCAST_BY_CODE(2, i) :
				  PPE_UCAST_BY_PORT(i / 256, i & 1 ? 200 : 0);

			ppe_test_follow(test, way, i % 16, i % 256, &w);
			KUNIT_ASSERT_GE(test, w.queue, s->first);
			ring = i >= 256 && i & 1 ? 200 % PPE_RX_RINGS :
						   table[i % 256] + (i % 16 >= 8 ? 4 : 0);
			KUNIT_ASSERT_EQ(test, w.queue - s->first, ring);
		}
	}

	/* Its queues fill before the DMA engine runs, and are emptied from then on. */
	for (n = 0; n < 2; n++) {
		for (i = 0; i < 8; i++) {
			KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_DEQ_DIS, s->first + i),
					!n);
			KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_ENQ_DIS, s->first + i), 0);
		}
		KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_DEQ_DIS, 256), !n);
		ppe_host_serve(&c->ppe, true);
	}
	ppe_host_serve(&c->ppe, false);
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_DEQ_DIS, 256), 1);
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_DEQ_DIS, 257), 1);
}

/* What the chip's memory and its clock cycle need */
static void ppe_test_globals(struct kunit *test)
{
	struct ppe_test_q *c = test->priv;
	const struct ppe_soc *soc = c->ppe.soc;
	unsigned int i, turns[3][8] = {};
	struct ppe_bm_port_fc fc;
	u32 last, slot;

	/* No port has two turns in a row, and an idle slot serves another. */
	last = ppe_test_q_reg(c, PPE_TBL_PSCH_TDM, 49);
	for (i = 0; i < 50; i++) {
		slot = ppe_test_q_reg(c, PPE_TBL_PSCH_TDM, i);
		turns[0][FIELD_GET(PPE_PSCH_DEQUEUE, slot)]++;
		KUNIT_EXPECT_EQ(test, FIELD_GET(PPE_PSCH_IDLE_PORTS, slot),
				(u8)~(BIT(FIELD_GET(PPE_PSCH_DEQUEUE, slot)) |
				      BIT(FIELD_GET(PPE_PSCH_DEQUEUE, last))));
		last = slot;
	}
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_TM_TDM_DEPTH, 0), 50);
	for (i = 0; i < 96; i++) {
		slot = ppe_test_q_reg(c, PPE_TBL_PRX_TDM, i);
		KUNIT_EXPECT_TRUE(test, slot & PPE_TDM_SLOT_VALID);
		/* The port, and bit 4 for the direction */
		slot = FIELD_GET(PPE_TDM_SLOT, slot);
		KUNIT_ASSERT_LT(test, slot & 0xf, 8);
		turns[1 + (slot >> 4)][slot & 0xf]++;
	}
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_PRX_TDM_CTRL, 0),
			FIELD_PREP(PPE_TDM_DEPTH, 96) | PPE_TDM_EN);
	for (i = 0; i <= soc->gmacs; i++) {
		KUNIT_EXPECT_GT_MSG(test, turns[0][i], 0, "port %u", i);
		KUNIT_EXPECT_GT_MSG(test, turns[1][i], 0, "port %u", i);
		KUNIT_EXPECT_GT_MSG(test, turns[2][i], 0, "port %u", i);
	}

	for (i = 0; i < 15; i++) {
		bool port = i > 7 && i < 8 + soc->gmacs;

		ppe_unpack_bm_port_fc(ppe_model_entry(c->m, PPE_TBL_BM_PORT_FC, i),
				      &fc);
		KUNIT_EXPECT_EQ(test, fc.ceiling, port ? soc->bm_shared :
							 soc->bm_ceiling);
		KUNIT_EXPECT_EQ(test, fc.weight, port ? 7 : 4);
		KUNIT_EXPECT_EQ(test, fc.react, i < 8 ? 100 : port ? 128 : 40);
		KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_BM_FC_MODE, i), !port);
	}
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_BM_SHARED, 0),
			soc->bm_shared);
	ppe_port_pause(&c->ppe, 3, true);
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_BM_FC_MODE, 10), 1);
	ppe_port_pause(&c->ppe, 3, false);
	KUNIT_EXPECT_EQ(test, ppe_test_q_reg(c, PPE_TBL_BM_FC_MODE, 10), 0);
}

/* Tins of diffserv4[] in net/sched/sch_cake.c: 0 best effort, 1 bulk, 2 video, 3 voice */
const u8 ppe_test_diffserv4[64] = {
	0, 1, 0, 0, 2, 0, 0, 0,
	1, 0, 0, 0, 0, 0, 0, 0,
	2, 0, 2, 0, 2, 0, 2, 0,
	2, 0, 2, 0, 2, 0, 2, 0,
	3, 0, 2, 0, 2, 0, 2, 0,
	3, 0, 0, 0, 3, 0, 3, 0,
	3, 0, 0, 0, 0, 0, 0, 0,
	3, 0, 0, 0, 0, 0, 0, 0,
};

/* The same of diffserv3[]: 0 best effort, 1 bulk, 2 voice */
const u8 ppe_test_diffserv3[64] = {
	0, 1, 0, 0, 2, 0, 0, 0,
	1, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 2, 0, 2, 0,
	2, 0, 0, 0, 0, 0, 0, 0,
	2, 0, 0, 0, 0, 0, 0, 0,
};

/**
 * ppe_test_dscp_prio() - the priority of a DSCP, which has to say the tin in both modes
 * @dscp: the DSCP
 *
 * Return: the priority.
 */
u8 ppe_test_dscp_prio(u8 dscp)
{
	/* By the tin of diffserv4 and the one of diffserv3. No DSCP has the others. */
	static const u8 prio[4][3] = {
		{ PPE_PRIO_BEST_EFFORT, U8_MAX, U8_MAX },
		{ U8_MAX, PPE_PRIO_BULK, U8_MAX },
		{ PPE_PRIO_VIDEO, U8_MAX, PPE_PRIO_LOW_DELAY },
		{ PPE_PRIO_CS4_CS5, U8_MAX, PPE_PRIO_SPARSE },
	};

	return prio[ppe_test_diffserv4[dscp]][ppe_test_diffserv3[dscp]];
}

/* What decides about the priority of frames from a port, the last one first */
static void ppe_test_ranks(struct kunit *test, unsigned int port, u8 dscp, u8 pcp)
{
	struct ppe_test_q *c = test->priv;
	struct ppe_mru_mtu e;

	ppe_unpack_mru_mtu(ppe_model_entry(c->m, PPE_TBL_MRU_MTU, port), &e);
	if (!ppe_model_is_cppe(c->m)) {
		/* Whoever has no rank looks at a table where all are the same. */
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_q_reg(c, PPE_TBL_PORT_QOS, port),
				    FIELD_PREP(PPE_QOS_PCP_GROUP, !pcp) |
				    FIELD_PREP(PPE_QOS_DSCP_GROUP, !dscp) |
				    FIELD_PREP(PPE_QOS_PREC_ACL, 5) |
				    FIELD_PREP(PPE_QOS_PREC_FLOW, 4) |
				    FIELD_PREP(PPE_QOS_PREC_PREHEADER, 3) |
				    FIELD_PREP(PPE_QOS_PREC_DSCP, dscp) |
				    FIELD_PREP(PPE_QOS_PREC_PCP, pcp), "port %u", port);
	} else {
		KUNIT_EXPECT_EQ(test, e.prec_acl, 5);
		KUNIT_EXPECT_EQ(test, e.prec_flow, 4);
		KUNIT_EXPECT_EQ(test, e.prec_preheader, 3);
		KUNIT_EXPECT_EQ_MSG(test, e.prec_dscp, dscp, "port %u", port);
		KUNIT_EXPECT_EQ_MSG(test, e.prec_pcp, pcp, "port %u", port);
		KUNIT_EXPECT_EQ_MSG(test, e.dscp_group, !dscp, "port %u", port);
		KUNIT_EXPECT_EQ_MSG(test, e.pcp_group, !pcp, "port %u", port);
	}
	/* The entry's other half is as the reset left it. */
	KUNIT_EXPECT_EQ(test, e.mru, 0x5a5a & GENMASK(13, 0));
}

/* The whole entry of a priority in the map of IPQ6018, or 0 without one */
static void ppe_test_map_is(struct ppe_test_q *c, unsigned int i, int prio)
{
	const u32 *w = ppe_model_entry(c->m, PPE_TBL_PRIO_MAP, i);

	KUNIT_EXPECT_EQ_MSG(c->test, w[0],
			    prio < 0 ? 0 : PPE_MODEL_MAP_EN | FIELD_PREP(PPE_MODEL_MAP_PRIO, prio),
			    "%u", i);
	KUNIT_EXPECT_EQ_MSG(c->test, w[1], 0, "%u", i);
}

/* What all frames with a DSCP get, and nothing else is in the entries */
static void ppe_test_dscp_is(struct ppe_test_q *c, unsigned int group, u8 dscp, u8 prio)
{
	unsigned int i;

	for (i = dscp << 2; i < (dscp + 1) << 2; i++) {
		KUNIT_EXPECT_EQ_MSG(c->test, ppe_model_prio_by(c->m, PPE_MODEL_BY_TOS, group, i),
				    prio, "group %u, TOS %#x", group, i);
		if (ppe_model_is_cppe(c->m))
			ppe_test_map_is(c, PPE_MODEL_MAP_TOS(group) + i, prio);
	}
	if (!ppe_model_is_cppe(c->m))
		KUNIT_EXPECT_EQ(c->test, ppe_test_q_reg(c, group ? PPE_TBL_DSCP_QOS1 :
							PPE_TBL_DSCP_QOS0, dscp),
				FIELD_PREP(PPE_QOS_PRIO, prio));
}

static void ppe_test_pcp_is(struct ppe_test_q *c, unsigned int group, u8 tag, u8 prio)
{
	KUNIT_EXPECT_EQ_MSG(c->test, ppe_model_prio_by(c->m, PPE_MODEL_BY_TAG, group, tag), prio,
			    "group %u, PCP %u, DEI %u", group, tag / 2, tag % 2);
	if (ppe_model_is_cppe(c->m))
		ppe_test_map_is(c, PPE_MODEL_MAP_TAG(group) + tag, prio);
	else
		KUNIT_EXPECT_EQ(c->test, ppe_test_q_reg(c, group ? PPE_TBL_PCP_QOS1 :
							PPE_TBL_PCP_QOS0, tag),
				FIELD_PREP(PPE_QOS_PRIO, prio));
}

/*
 * A flow's entry names a profile on IPQ8074, and on IPQ6018 the flow has a priority of its
 * own at the number of its entry.
 */
static void ppe_test_flow_prios(struct ppe_test_q *c)
{
	static const u16 at[] = { 0, 1, 2, 1023, 2046, 2047 };
	unsigned int i, k;

	if (!ppe_model_is_cppe(c->m)) {
		for (i = 0; i < 32; i++)
			KUNIT_EXPECT_EQ_MSG(c->test, ppe_test_q_reg(c, PPE_TBL_FLOW_QOS0, i),
					    i < 16 ? 0 : FIELD_PREP(PPE_QOS_PRIO, i - 16), "%u", i);
		k = c->m->writes;
		ppe_flow_prio_set(&c->ppe, 7, PPE_PROFILE_PRIO(5));
		ppe_flow_prio_set(&c->ppe, 7, 0);
		KUNIT_EXPECT_EQ(c->test, c->m->writes, k);
		return;
	}

	for (i = 0; i < 2048; i++)
		ppe_test_map_is(c, i, -1);
	for (i = 0; i < ARRAY_SIZE(at); i++)
		for (k = 0; k < 16; k++) {
			ppe_flow_prio_set(&c->ppe, at[i], PPE_PROFILE_PRIO(k));
			ppe_test_map_is(c, at[i], k);
			if (at[i])
				ppe_test_map_is(c, at[i] - 1, -1);
			if (at[i] < 2047)
				ppe_test_map_is(c, at[i] + 1, -1);
			ppe_flow_prio_set(&c->ppe, at[i], 0);
			ppe_test_map_is(c, at[i], -1);
		}
	/* The one behind the flows is the first TOS byte's. */
	ppe_test_dscp_is(c, 0, 0, ppe_test_dscp_prio(0));
}

/* A rule comes before a flow, a flow before the host, then DSCP, then PCP. */
static void ppe_test_prios(struct kunit *test)
{
	/* The traffic types of the priorities in IEEE 802.1Q, table I-1 */
	static const u8 pcp[] = {
		PPE_PRIO_BEST_EFFORT,	/* best effort */
		PPE_PRIO_BULK,		/* background */
		PPE_PRIO_BEST_EFFORT,	/* excellent effort */
		PPE_PRIO_BEST_EFFORT,	/* critical applications */
		PPE_PRIO_VIDEO,		/* video */
		PPE_PRIO_SPARSE,	/* voice */
		PPE_PRIO_SPARSE,	/* internetwork control */
		PPE_PRIO_SPARSE,	/* network control */
	};
	static const struct {
		u8 dscp, pcp;
	} trust[] = { { 0, 0 }, { 0, 2 }, { 2, 0 }, { 1, 2 }, { 2, 1 } };
	struct ppe_test_q *c = test->priv;
	unsigned int i, k;

	for (i = 0; i < PPE_PORTS; i++)
		ppe_test_ranks(test, i, 2, 1);
	for (i = 0; i < 16; i++) {
		ppe_test_pcp_is(c, 0, i, pcp[i / 2]);
		ppe_test_pcp_is(c, 1, i, PPE_PRIO_BEST_EFFORT);
	}
	for (i = 0; i < 64; i++) {
		ppe_test_dscp_is(c, 0, i, ppe_test_dscp_prio(i));
		KUNIT_EXPECT_EQ(test, ppe_dscp_prio(&c->ppe, i), ppe_test_dscp_prio(i));
		ppe_test_dscp_is(c, 1, i, PPE_PRIO_BEST_EFFORT);
	}
	ppe_test_flow_prios(c);

	/* One port at a time, the others keep what they have. */
	for (k = 0; k < ARRAY_SIZE(trust); k++)
		for (i = 0; i < PPE_PORTS; i++) {
			ppe_prio_trust(&c->ppe, i, trust[k].dscp, trust[k].pcp);
			ppe_test_ranks(test, i, trust[k].dscp, trust[k].pcp);
			if (i + 1 < PPE_PORTS)
				ppe_test_ranks(test, i + 1, k ? trust[k - 1].dscp : 2,
					       k ? trust[k - 1].pcp : 1);
		}

	/* Another priority for one of them, and the usual one again */
	for (i = 0; i < 64; i++) {
		ppe_dscp_prio_set(&c->ppe, i, 15 - i % 16);
		ppe_test_dscp_is(c, 0, i, 15 - i % 16);
		KUNIT_EXPECT_EQ(test, ppe_dscp_prio(&c->ppe, i), 15 - i % 16);
		KUNIT_EXPECT_EQ(test, ppe_dscp_prio(&c->ppe, (i + 1) % 64),
				ppe_test_dscp_prio((i + 1) % 64));
		ppe_dscp_prio_set(&c->ppe, i, -1);
		ppe_test_dscp_is(c, 0, i, ppe_test_dscp_prio(i));
		KUNIT_EXPECT_EQ(test, ppe_dscp_prio(&c->ppe, i), ppe_test_dscp_prio(i));
	}
	for (i = 0; i < 16; i++) {
		ppe_pcp_prio_set(&c->ppe, i / 2, i % 2, 15 - i);
		ppe_test_pcp_is(c, 0, i, 15 - i);
		ppe_test_pcp_is(c, 0, i ^ 1, pcp[i / 2]);
		ppe_pcp_prio_set(&c->ppe, i / 2, i % 2, -1);
		ppe_test_pcp_is(c, 0, i, pcp[i / 2]);
	}
}

static void ppe_test_drops(struct kunit *test)
{
	struct ppe_test_q *c = test->priv;
	struct ppe_port_queues q = {};
	unsigned int i, sum = 0;

	KUNIT_ASSERT_EQ(test, ppe_port_queues_alloc(&c->ppe, &q, 3, "test"), 0);
	for (i = 0; i < c->ppe.tbl[PPE_TBL_UNI_DROP_CNT].count; i++) {
		bool ours = i >= q.set.first * 6 && i < (q.set.first + 8) * 6;

		*ppe_model_entry(c->m, PPE_TBL_UNI_DROP_CNT, i) = ours ? i : 0x10000;
		sum += ours ? i : 0;
	}
	for (i = 0; i < c->ppe.tbl[PPE_TBL_MUL_DROP_CNT].count; i++) {
		bool ours = i >= 3 * 256 && i < 3 * 256 + 6;

		*ppe_model_entry(c->m, PPE_TBL_MUL_DROP_CNT, i) = ours ? i : 0x10000;
		sum += ours ? i : 0;
	}
	KUNIT_EXPECT_EQ(test, ppe_port_queues_drops(&c->ppe, &q), sum);
	ppe_port_queues_free(&c->ppe, &q);
}

static struct kunit_case ppe_test_queue_cases[] = {
	KUNIT_CASE_PARAM(ppe_test_ways, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_host_ways, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_lists, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_exhaust, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_limits, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_nodes, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_groups, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_buckets, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_rates, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_port_owes, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_open_close, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_table, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_globals, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_prios, ppe_queue_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_drops, ppe_queue_soc_gen_params),
	{}
};

static struct kunit_suite ppe_test_queue_suite = {
	.name = "qcom-ppe-v1-queue",
	.init = ppe_test_queue_init,
	.exit = ppe_test_queue_exit,
	.test_cases = ppe_test_queue_cases,
};

kunit_test_suite(ppe_test_queue_suite);
