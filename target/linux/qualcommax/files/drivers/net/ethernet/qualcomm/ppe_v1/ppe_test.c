// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Tests of the table, engine and allocator code against the register model.
 * The words in the layout test were written to an IPQ8074 by another driver
 * and read back from it.
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/etherdevice.h>
#include <linux/kthread.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/packing.h>
#include <linux/random.h>

#include "ppe_model.h"

struct ppe_test_ctx {
	struct ppe ppe;
	struct ppe_model *model;
};

static const struct ppe_soc *ppe_test_socs[] = {
	&ppe_soc_ipq8074,
	&ppe_soc_ipq6018,
};

static void ppe_test_soc_desc(const struct ppe_soc **soc, char *desc)
{
	strscpy(desc, (*soc)->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(ppe_soc, ppe_test_socs, ppe_test_soc_desc);

static int ppe_test_init(struct kunit *test)
{
	const struct ppe_soc *const *soc = test->param_value;
	struct ppe_test_ctx *ctx;
	struct ppe *ppe;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	test->priv = ctx;

	ppe = &ctx->ppe;
	ppe->soc = soc ? *soc : &ppe_soc_ipq8074;
	ppe->dev = kunit_device_register(test, "ppe");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ppe->dev);
	KUNIT_ASSERT_EQ(test, ppe_core_init(ppe), 0);

	ctx->model = ppe_model_create(ppe);
	if (!ctx->model) {
		ppe_core_exit(ppe);
		return -ENOMEM;
	}
	ppe->model = ctx->model;
	ppe_tbl_load(ppe);

	return 0;
}

static void ppe_test_exit(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;

	if (!ctx || !ctx->model)
		return;

	KUNIT_EXPECT_EQ(test, ctx->model->torn, 0);
	KUNIT_EXPECT_EQ(test, ctx->model->unknown, 0);
	ppe_model_destroy(ctx->model);
	ppe_core_exit(&ctx->ppe);
}

/* Tables */

static void ppe_test_tables(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	const struct ppe_tbl *t, *o, *end = ctx->ppe.tbl + PPE_TBL_COUNT;

	KUNIT_EXPECT_NOT_NULL(test, ctx->ppe.tbl[0].shadow);

	for (t = ctx->ppe.tbl; t < end; t++) {
		KUNIT_EXPECT_LE_MSG(test, t->words, PPE_TBL_MAX_WORDS, "%s", t->name);
		KUNIT_EXPECT_LE_MSG(test, t->words, t->slot, "%s", t->name);
		KUNIT_EXPECT_EQ_MSG(test, t->words,
				    ctx->model->words[t - ctx->ppe.tbl], "%s",
				    t->name);
		KUNIT_EXPECT_LE_MSG(test, t->slot * sizeof(u32), t->stride, "%s", t->name);
		KUNIT_EXPECT_EQ_MSG(test, t->kind == PPE_CFG, !!t->shadow, "%s", t->name);

		/* Tables may interleave, so compare every register. */
		for (o = t + 1; o < end; o++) {
			u32 i, off;

			if (o->base >= t->base + t->count * t->stride ||
			    t->base >= o->base + o->count * o->stride)
				continue;
			for (i = 0; i < o->count; i++) {
				off = o->base + i * o->stride - t->base;
				if (o->base + i * o->stride < t->base ||
				    off >= t->count * t->stride)
					continue;
				KUNIT_EXPECT_GE_MSG(test, off % t->stride,
						    t->slot * sizeof(u32),
						    "%s %u is in %s", o->name, i,
						    t->name);
			}
		}
	}
}

static void ppe_test_shadow(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	struct ppe *ppe = &ctx->ppe;
	u32 w[PPE_TBL_MAX_WORDS], r[PPE_TBL_MAX_WORDS];
	int id, i;

	for (id = 0; id < PPE_TBL_COUNT; id++) {
		const struct ppe_tbl *t = &ppe->tbl[id];

		if (!t->count || t->kind != PPE_CFG)
			continue;
		get_random_bytes(w, sizeof(w));
		i = t->count - 1;
		ppe_tbl_set(ppe, id, i, w);
		KUNIT_EXPECT_MEMEQ_MSG(test, ppe_model_entry(ctx->model, id, i),
				       w, t->words * sizeof(u32), "%s", t->name);
		ppe_tbl_get(ppe, id, i, r);
		KUNIT_EXPECT_MEMEQ_MSG(test, r, w, t->words * sizeof(u32), "%s", t->name);
		ppe_tbl_read(ppe, id, i, r);
		KUNIT_EXPECT_MEMEQ_MSG(test, r, w, t->words * sizeof(u32), "%s", t->name);
	}
	KUNIT_EXPECT_EQ(test, ppe_tbl_verify(ppe, NULL), 0);
}

static void ppe_test_update(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	struct ppe *ppe = &ctx->ppe;
	const u32 w[] = { 0x11111111, 0x22222222 };
	u32 r[2];

	ppe_tbl_set(ppe, PPE_TBL_VSI, 3, w);
	ppe_tbl_update(ppe, PPE_TBL_VSI, 3, 1, GENMASK(15, 8), 0xffffff00);
	ppe_tbl_read(ppe, PPE_TBL_VSI, 3, r);
	KUNIT_EXPECT_EQ(test, r[0], 0x11111111);
	KUNIT_EXPECT_EQ(test, r[1], 0x2222ff22);
}

/*
 * The shadow begins as what a reset has left, and what differs from it later is found. An
 * entry that nothing wrote reads as ones on the device.
 */
static void ppe_test_load(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	struct ppe *ppe = &ctx->ppe;
	const u32 w[] = { 0x0101013d, 9 };
	unsigned int entries = 0;
	u32 is[2];
	int id;

	ppe_model_reset(ctx->model, 0xff);
	ppe_tbl_load(ppe);
	KUNIT_EXPECT_EQ(test, ppe_tbl_verify(ppe, NULL), 0);
	ppe_tbl_set(ppe, PPE_TBL_VSI, 0, w);
	KUNIT_EXPECT_EQ(test, ppe_tbl_verify(ppe, NULL), 0);

	ppe_model_reset(ctx->model, 0);
	for (id = 0; id < PPE_TBL_COUNT; id++)
		/* All clock gates are ones after a reset too. */
		if (ppe->tbl[id].kind == PPE_CFG && id != PPE_TBL_CLK_GATE)
			entries += ppe->tbl[id].count;
	KUNIT_EXPECT_EQ(test, ppe_tbl_verify(ppe, NULL), entries);

	ppe_tbl_get(ppe, PPE_TBL_VSI, 0, is);
	KUNIT_EXPECT_MEMEQ(test, is, w, sizeof(w));
	ppe_tbl_load(ppe);
	KUNIT_EXPECT_EQ(test, ppe_tbl_verify(ppe, NULL), 0);
	ppe_tbl_get(ppe, PPE_TBL_VSI, 0, is);
	KUNIT_EXPECT_EQ(test, is[0] | is[1], 0);

	*ppe_model_entry(ctx->model, PPE_TBL_VSI, 0) ^= 1;
	KUNIT_EXPECT_EQ(test, ppe_tbl_verify(ppe, NULL), 1);
}

#define PPE_TEST_THREADS	4
#define PPE_TEST_LOOPS		20000

struct ppe_test_thread {
	struct ppe *ppe;
	struct completion done;
	unsigned int bad;
	u32 id;
};

/* Every word of an entry has the same value, so a mix of two writers shows. */
static int ppe_test_writer(void *data)
{
	struct ppe_test_thread *t = data;
	u32 w[PPE_TBL_MAX_WORDS], r[PPE_TBL_MAX_WORDS];
	int i, n;

	for (i = 0; i < PPE_TEST_LOOPS; i++) {
		memset32(w, t->id << 24 | i, ARRAY_SIZE(w));
		ppe_tbl_set(t->ppe, PPE_TBL_ACL_ACTION, i % 8, w);
		ppe_tbl_read(t->ppe, PPE_TBL_ACL_ACTION, (i + t->id) % 8, r);
		for (n = 1; n < t->ppe->tbl[PPE_TBL_ACL_ACTION].words; n++)
			t->bad += r[n] != r[0];
		cond_resched();
	}
	complete(&t->done);

	return 0;
}

static void ppe_test_parallel(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	struct ppe_test_thread *t;
	struct task_struct *task;
	int i;

	t = kunit_kcalloc(test, PPE_TEST_THREADS, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);

	for (i = 0; i < PPE_TEST_THREADS; i++) {
		t[i].ppe = &ctx->ppe;
		t[i].id = i;
		init_completion(&t[i].done);
		task = kthread_run(ppe_test_writer, &t[i], "ppe-test/%d", i);
		if (IS_ERR(task)) {
			KUNIT_FAIL(test, "no thread");
			complete(&t[i].done);
		}
	}
	for (i = 0; i < PPE_TEST_THREADS; i++) {
		wait_for_completion(&t[i].done);
		KUNIT_EXPECT_EQ(test, t[i].bad, 0);
	}
	KUNIT_EXPECT_EQ(test, ppe_tbl_verify(&ctx->ppe, NULL), 0);
}

/* Layouts */

#define PPE_EXPECT_LAYOUT(_test, _name, _e, ...) do {			\
	const u32 __hw[PPE_WORDS_##_name] = { __VA_ARGS__ };		\
	struct ppe_##_name __e = {};					\
	u32 __w[PPE_WORDS_##_name];					\
									\
	ppe_pack_##_name(__w, _e);					\
	KUNIT_EXPECT_MEMEQ(_test, __w, __hw, sizeof(__w));		\
	ppe_unpack_##_name(__hw, &__e);					\
	KUNIT_EXPECT_MEMEQ(_test, &__e, _e, sizeof(__e));		\
} while (0)

/*
 * What pack_fields() would check of a list while it is compiled: fields of a
 * size that fits, in ascending order, none in another's bits or bytes
 */
static void ppe_test_lists_sound(struct kunit *test)
{
	const struct ppe_layout *l;

	for (l = ppe_layouts; l->name; l++) {
		unsigned int i, j, next = 0;
		u8 *owner = kunit_kzalloc(test, l->size, GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, owner);
		KUNIT_EXPECT_GT_MSG(test, l->count, 0, "%s", l->name);
		for (i = 0; i < l->count; i++) {
			const struct packed_field_u16 *w = l->fields;
			const struct packed_field_u8 *n = l->fields;
			unsigned int start = l->wide ? w[i].startbit : n[i].startbit;
			unsigned int end = l->wide ? w[i].endbit : n[i].endbit;
			unsigned int at = l->wide ? w[i].offset : n[i].offset;
			unsigned int size = l->wide ? w[i].size : n[i].size;

			KUNIT_EXPECT_GE_MSG(test, end, next, "%s %u", l->name, i);
			KUNIT_EXPECT_GE_MSG(test, start, end, "%s %u", l->name, i);
			KUNIT_EXPECT_LT_MSG(test, start, l->words * 32, "%s %u",
					    l->name, i);
			KUNIT_EXPECT_TRUE_MSG(test, is_power_of_2(size) && size <= 8,
					      "%s %u", l->name, i);
			KUNIT_EXPECT_LE_MSG(test, start - end + 1, size * 8, "%s %u",
					    l->name, i);
			KUNIT_ASSERT_LE_MSG(test, at + size, l->size, "%s %u",
					    l->name, i);
			for (j = at; j < at + size; j++)
				KUNIT_EXPECT_EQ_MSG(test, owner[j]++, 0, "%s %u",
						    l->name, i);
			next = start + 1;
		}
	}
}

static void ppe_test_layouts(struct kunit *test)
{
	static const struct ppe_vsi vsi = {
		.members = 0x3d, .uuc = 1, .umc = 1, .bc = 1,
		.learn = 1, .move_learn = 1,
	};
	static const struct ppe_mru_mtu mru_mtu = {
		.mru = 1522, .mru_cmd = 3, .mtu = 1522, .mtu_cmd = 1,
		.rx_count = 1, .tx_count = 1,
	};
	static const struct ppe_xlt_rule xlt_rule = {
		.valid = 1, .ports = BIT(2), .s_fmt = 1, .c_fmt = 4,
		.c_vid_en = 1, .c_vid = 7,
	};
	static const struct ppe_xlt_action xlt_action = {
		.c_vid_cmd = 2, .vsi_en = 1, .vsi = 3,
	};
	static const struct ppe_eg_xlt_rule eg_xlt_rule = {
		.valid = 1, .ports = BIT(0), .vsi_en = 1, .vsi = 3,
		.vsi_valid = 1, .s_fmt = 1, .c_fmt = 1,
	};
	static const struct ppe_eg_xlt_action eg_xlt_action = {
		.c_vid_cmd = 1, .c_vid = 7,
	};
	static const struct ppe_in_l3_if in_l3_if = {
		.mru = 1526, .mtu = 1526, .route_v4 = 1, .route_v6 = 1,
		.ttl_cmd = 3, .macs = 0xff, .pppoe = 1,
	};
	static const struct ppe_l3_port l3_port = {
		.vsi_valid = 1, .vsi = 4,
	};
	static const struct ppe_app_ctrl app_ctrl = {
		.valid = 1, .rfdb_en = 1, .rfdb = 0xffff, .ports_en = 1,
		.ports = 0x7e, .bypass_vlan = 1, .bypass_stp = 1, .cmd = 3,
	};
	static const struct ppe_acl_rule acl_rule = {
		.key = 53, .type = 5, .src = 4, .prio = 255,
	};
	static const struct ppe_acl_action acl_action = {
		.tos_en = 1, .tos = 0xa0, .prio_en = 1, .prio = 5,
	};
	static const struct ppe_bm_port_fc bm_port_fc = {
		.react = 100, .resume_off = 36, .ceiling = 250, .weight = 4,
		.dynamic = 1,
	};
	static const struct ppe_ac_uni ac_uni = {
		.enable = 1, .dynamic = 1, .weight = 4, .ceiling = 400,
		.grn_resume = 36,
	};
	static const struct ppe_ac_mul ac_mul = {
		.enable = 1, .ceiling = 250, .grn_resume = 36,
	};
	static const struct ppe_ac_grp ac_grp = { .limit = 2000 };

	PPE_EXPECT_LAYOUT(test, vsi, &vsi, 0x0101013d, 0x9);
	PPE_EXPECT_LAYOUT(test, mru_mtu, &mru_mtu, 0x45f2c5f2, 0x3);
	PPE_EXPECT_LAYOUT(test, xlt_rule, &xlt_rule, 0x209, 0x3e);
	PPE_EXPECT_LAYOUT(test, xlt_action, &xlt_action, 0x10000, 0x3800);
	PPE_EXPECT_LAYOUT(test, eg_xlt_rule, &eg_xlt_rule, 0x18e03, 0x40);
	PPE_EXPECT_LAYOUT(test, eg_xlt_action, &eg_xlt_action, 0xe8000, 0);
	PPE_EXPECT_LAYOUT(test, in_l3_if, &in_l3_if, 0x617d85f6, 0xffb);
	PPE_EXPECT_LAYOUT(test, l3_port, &l3_port, 0, 0x1200, 0);
	PPE_EXPECT_LAYOUT(test, app_ctrl, &app_ctrl, 0x3ffff, 0, 0x19bf4);
	PPE_EXPECT_LAYOUT(test, acl_rule, &acl_rule, 0x35, 0x82800000, 0x1fe0);
	PPE_EXPECT_LAYOUT(test, acl_action, &acl_action, 0, 0, 0x504000, 0x58, 0);
	PPE_EXPECT_LAYOUT(test, bm_port_fc, &bm_port_fc, 0x40900064, 0xc1f);
	PPE_EXPECT_LAYOUT(test, ac_uni, &ac_uni, 0x32120001, 0, 0, 0x48000);
	PPE_EXPECT_LAYOUT(test, ac_mul, &ac_mul, 0xfa0001, 0, 0x1200);
	PPE_EXPECT_LAYOUT(test, ac_grp, &ac_grp, 0, 0x7d00, 0);
}

/* Engines */

static const u8 ppe_test_mac[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };

static void ppe_test_fdb(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	struct ppe *ppe = &ctx->ppe;
	struct ppe_fdb e = {
		.mac = ether_addr_to_u64(ppe_test_mac),
		.valid = 1,
		.lookup = 1,
		.vsi = 2,
		.dst = 3,
		.dst_type = PPE_DST_PORT,
		.age = PPE_FDB_AGE_STATIC,
	};
	struct ppe_fdb r;
	unsigned int found = 0;
	int i;

	ctx->model->delay = 3;

	/* More commands than there are numbers. */
	for (i = 0; i < 40; i++)
		KUNIT_ASSERT_EQ(test, ppe_fdb_add(ppe, &e), 0);
	KUNIT_ASSERT_EQ(test, ppe_fdb_find(ppe, ppe_test_mac, 2, &r), 0);
	KUNIT_EXPECT_MEMEQ(test, &r, &e, sizeof(e));
	KUNIT_EXPECT_EQ(test, ppe_fdb_find(ppe, ppe_test_mac, 3, &r), -ENOENT);

	e.dst = 4;
	KUNIT_EXPECT_EQ(test, ppe_fdb_add(ppe, &e), 0);
	for (i = 0; i < PPE_FDB_ENTRIES; i++) {
		if (ppe_fdb_get(ppe, i, &r))
			continue;
		found++;
		KUNIT_EXPECT_EQ(test, r.dst, 4);
	}
	KUNIT_EXPECT_EQ(test, found, 1);

	KUNIT_EXPECT_EQ(test, ppe_fdb_del(ppe, ppe_test_mac, 2), 0);
	KUNIT_EXPECT_EQ(test, ppe_fdb_del(ppe, ppe_test_mac, 2), -ENOENT);

	KUNIT_EXPECT_EQ(test, ppe_fdb_add(ppe, &e), 0);
	KUNIT_EXPECT_EQ(test, ppe_fdb_flush(ppe), 0);
	KUNIT_EXPECT_EQ(test, ppe_fdb_find(ppe, ppe_test_mac, 2, &r), -ENOENT);
	KUNIT_EXPECT_EQ(test, ppe->fdb.timeouts, 0);
}

static void ppe_test_engine_errors(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	struct ppe *ppe = &ctx->ppe;
	const struct ppe_fdb e = {
		.mac = ether_addr_to_u64(ppe_test_mac), .valid = 1, .lookup = 1,
	};

	ctx->model->fail_ops = 1;
	KUNIT_EXPECT_EQ(test, ppe_fdb_add(ppe, &e), -ENOSPC);
	KUNIT_EXPECT_EQ(test, ppe_fdb_add(ppe, &e), 0);

	ctx->model->lose_ops = 1;
	KUNIT_EXPECT_EQ(test, ppe_fdb_add(ppe, &e), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ppe->fdb.timeouts, 1);
	KUNIT_EXPECT_EQ(test, ppe_fdb_del(ppe, ppe_test_mac, 0), 0);

	/* The lost result is not taken for that of the next command. */
	ctx->model->lose_ops = 1;
	ctx->model->late = true;
	KUNIT_EXPECT_EQ(test, ppe_fdb_add(ppe, &e), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ppe_fdb_del(ppe, ppe_test_mac, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_fdb_del(ppe, ppe_test_mac, 0), -ENOENT);
}

/* Whatever command gets no answer says so, and the next one does its work. */
static void ppe_test_engine_lost(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	struct ppe *ppe = &ctx->ppe;
	const struct ppe_flow4 f = {
		.valid = 1, .proto = 1, .age = 3, .daddr = 0xc0000201, .dport = 443,
	};
	const struct ppe_host4 h = { .valid = 1, .addr = 0xc6336401 };
	u32 flow[PPE_WORDS_flow4], host[PPE_WORDS_host4], r[PPE_WORDS_flow6];
	unsigned int *lose = &ctx->model->lose_ops;
	u32 idx = 0, at = 0;
	struct ppe_fdb e;

	ppe_pack_flow4(flow, &f);
	ppe_pack_host4(host, &h);

	*lose = 1;
	KUNIT_EXPECT_EQ(test, ppe_fdb_get(ppe, 0, &e), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ppe_fdb_get(ppe, 0, &e), -ENOENT);
	*lose = 1;
	KUNIT_EXPECT_EQ(test, ppe_fdb_find(ppe, ppe_test_mac, 0, &e), -ETIMEDOUT);
	*lose = 1;
	KUNIT_EXPECT_EQ(test, ppe_fdb_flush(ppe), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ppe_fdb_flush(ppe), 0);
	KUNIT_EXPECT_EQ(test, ppe->fdb.timeouts, 3);

	*lose = 1;
	KUNIT_EXPECT_EQ(test, ppe_flow_op(ppe, PPE_OP_ADD, false, flow, host, &idx, &at),
			-ETIMEDOUT);
	KUNIT_ASSERT_EQ(test, ppe_flow_op(ppe, PPE_OP_ADD, false, flow, host, &idx, &at), 0);
	*lose = 1;
	KUNIT_EXPECT_EQ(test, ppe_flow_op(ppe, PPE_OP_GET, false, flow, host, &idx, NULL),
			-ETIMEDOUT);
	*lose = 1;
	KUNIT_EXPECT_EQ(test, ppe_flow_get(ppe, idx, r), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ppe_flow_get(ppe, idx, r), 0);
	*lose = 1;
	KUNIT_EXPECT_EQ(test, ppe_flow_del(ppe, idx), -ETIMEDOUT);
	*lose = 1;
	KUNIT_EXPECT_EQ(test, ppe_host_del(ppe, at), -ETIMEDOUT);
	*lose = 1;
	KUNIT_EXPECT_EQ(test, ppe_host_add(ppe, false, host, &at), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ppe->flow.timeouts, 6);
}

/*
 * The number of suppressed warnings: @flags from WARN_ON_ONCE() and @texts from
 * WARN_ONCE(). Where that one is not a trap with arguments, each place in the code
 * warns once and never again, also when it was suppressed.
 */
static void ppe_test_warned(struct kunit *test, unsigned int warned,
			    unsigned int flags, unsigned int texts)
{
#ifdef __WARN_print_arg
	KUNIT_EXPECT_EQ(test, warned, flags + texts);
#else
	KUNIT_EXPECT_GE(test, warned, flags);
	KUNIT_EXPECT_LE(test, warned, flags + texts);
#endif
}

/* What the driver must not do leaves the tables as they are, and says so. */
static void ppe_test_wrong_use(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	struct ppe *ppe = &ctx->ppe;
	const struct ppe_tbl *vsi = &ppe->tbl[PPE_TBL_VSI];
	const struct ppe_res *vp = &ppe->res[PPE_RES_VPORT];
	const struct ppe_res *hop = &ppe->res[PPE_RES_NEXTHOP];
	const u32 w[PPE_TBL_MAX_WORDS] = { [0 ... PPE_TBL_MAX_WORDS - 1] = 0x5a5a5a5a };
	unsigned long writes = ctx->model->writes;
	unsigned int warned = 0;
	u32 r[PPE_TBL_MAX_WORDS];
	int first;

	kunit_warning_suppress(test) {
		ppe_tbl_set(ppe, PPE_TBL_VSI, vsi->count, w);
		ppe_tbl_update(ppe, PPE_TBL_VSI, vsi->count, 0, ~0, 1);
		ppe_tbl_update(ppe, PPE_TBL_VSI, 0, vsi->words, ~0, 1);
		/* Only what the driver alone writes has a copy. */
		ppe_tbl_update(ppe, PPE_TBL_FLOW_CNT, 0, 0, ~0, 1);
		ppe_test_warned(test, KUNIT_SUPPRESSED_WARNING_COUNT(), 2, 2);

		memcpy(r, w, sizeof(r));
		ppe_tbl_get(ppe, PPE_TBL_VSI, vsi->count, r);
		KUNIT_EXPECT_NULL(test, memchr_inv(r, 0, vsi->words * sizeof(u32)));
		memcpy(r, w, sizeof(r));
		ppe_tbl_get(ppe, PPE_TBL_FLOW_CNT, 0, r);
		KUNIT_EXPECT_NULL(test, memchr_inv(r, 0, ppe->tbl[PPE_TBL_FLOW_CNT].words *
						   sizeof(u32)));
		memcpy(r, w, sizeof(r));
		ppe_tbl_read(ppe, PPE_TBL_VSI, vsi->count, r);
		KUNIT_EXPECT_NULL(test, memchr_inv(r, 0, vsi->words * sizeof(u32)));
		warned = KUNIT_SUPPRESSED_WARNING_COUNT();
	}
	ppe_test_warned(test, warned, 3, 4);
	KUNIT_EXPECT_EQ(test, ctx->model->writes, writes);

	/* Two are taken and stay so while others are given back. */
	first = ppe_res_get(ppe, PPE_RES_VPORT, 2, 1, "test");
	kunit_warning_suppress(test) {
		ppe_res_put(ppe, PPE_RES_VPORT, vp->base - 1, 1);
		ppe_res_put(ppe, PPE_RES_VPORT, vp->base + vp->count - 1, 2);
		ppe_res_put(ppe, PPE_RES_VPORT, vp->base + vp->count, 1);
		ppe_test_warned(test, KUNIT_SUPPRESSED_WARNING_COUNT(), 0, 3);
		KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_VPORT), 2);
		/* The free one between does not keep the others. */
		ppe_res_put(ppe, PPE_RES_VPORT, first, 3);
		warned = KUNIT_SUPPRESSED_WARNING_COUNT();
	}
	ppe_test_warned(test, warned, 0, 4);
	KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_VPORT), 0);

	mutex_lock(&ppe->conf);
	kunit_warning_suppress(test) {
		ppe_shared_put(ppe, PPE_SHARED_NEXTHOP, hop->base + hop->count);
		ppe_shared_put(ppe, PPE_SHARED_NEXTHOP, hop->base);
		/* The first ones of these are the ports' own. */
		KUNIT_EXPECT_GT(test, ppe->res[PPE_RES_EG_L3_IF].base, 0);
		ppe_shared_put(ppe, PPE_SHARED_EG_L3_IF, ppe->res[PPE_RES_EG_L3_IF].base - 1);
		warned = KUNIT_SUPPRESSED_WARNING_COUNT();
	}
	mutex_unlock(&ppe->conf);
	KUNIT_EXPECT_EQ(test, warned, 3);

	/* Its owner has forgotten this one, which costs a line in the log. */
	KUNIT_EXPECT_GE(test, ppe_res_get(ppe, PPE_RES_METER, 1, 1, "test"), 0);
}

static void ppe_test_flow4(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	struct ppe *ppe = &ctx->ppe;
	struct ppe_flow4 f = {
		.valid = 1, .proto = 1, .age = 3, .src_if_valid = 1,
		.src_if = 2, .fwd = 1, .nexthop = 5, .new_port = 40000,
		.daddr = 0xc0000201, .sport = 1234, .dport = 443,
	};
	struct ppe_host4 h = { .valid = 1, .addr = 0xc6336401 };
	u32 flow[PPE_WORDS_flow4], host[PPE_WORDS_host4], r[PPE_WORDS_flow6];
	u32 idx, idx2, host_idx, at;
	struct ppe_flow4 e;

	ppe_pack_flow4(flow, &f);
	ppe_pack_host4(host, &h);

	KUNIT_ASSERT_EQ(test, ppe_flow_op(ppe, PPE_OP_ADD, false, flow, host,
					  &idx, &host_idx), 0);
	KUNIT_ASSERT_EQ(test, ppe_flow_get(ppe, idx, r), 0);
	ppe_unpack_flow4(r, &e);
	KUNIT_EXPECT_EQ(test, e.host, host_idx);
	KUNIT_EXPECT_EQ(test, e.daddr, f.daddr);
	KUNIT_EXPECT_EQ(test, e.new_port, f.new_port);

	/* Another next hop for the same key stays in its slot. */
	f.nexthop = 6;
	ppe_pack_flow4(flow, &f);
	KUNIT_EXPECT_EQ(test, ppe_flow_op(ppe, PPE_OP_ADD, false, flow, host,
					  &idx2, NULL), 0);
	KUNIT_EXPECT_EQ(test, idx2, idx);

	f.dport = 80;
	ppe_pack_flow4(flow, &f);
	KUNIT_EXPECT_EQ(test, ppe_flow_op(ppe, PPE_OP_GET, false, flow, host,
					  &idx2, NULL), -ENOENT);
	ctx->model->fail_ops = 1;
	KUNIT_EXPECT_EQ(test, ppe_flow_op(ppe, PPE_OP_ADD, false, flow, host,
					  &idx2, NULL), -ENOSPC);

	KUNIT_EXPECT_EQ(test, ppe_flow_del(ppe, idx), 0);
	KUNIT_EXPECT_EQ(test, ppe_flow_del(ppe, idx), -ENOENT);
	KUNIT_EXPECT_EQ(test, ppe_flow_get(ppe, idx, r), -ENOENT);
	KUNIT_EXPECT_EQ(test, ppe_host_del(ppe, host_idx), 0);
	KUNIT_EXPECT_EQ(test, ppe_host_del(ppe, host_idx), -ENOENT);

	/* A source can be there before its flow, and is there only once. */
	KUNIT_ASSERT_EQ(test, ppe_host_add(ppe, false, host, &at), 0);
	KUNIT_EXPECT_MEMEQ(test, ctx->model->host[at], host, sizeof(host));
	KUNIT_EXPECT_EQ(test, ppe_host_add(ppe, false, host, &host_idx), 0);
	KUNIT_EXPECT_EQ(test, host_idx, at);
	KUNIT_EXPECT_EQ(test, ppe_flow_op(ppe, PPE_OP_ADD, false, flow, host,
					  &idx, &host_idx), 0);
	KUNIT_EXPECT_EQ(test, host_idx, at);
	h.addr++;
	ppe_pack_host4(host, &h);
	ctx->model->fail_ops = 1;
	KUNIT_EXPECT_EQ(test, ppe_host_add(ppe, false, host, &host_idx), -ENOSPC);
	KUNIT_EXPECT_EQ(test, ppe_host_add(ppe, false, host, &host_idx), 0);
	KUNIT_EXPECT_NE(test, host_idx, at);
	KUNIT_EXPECT_EQ(test, ppe->flow.timeouts, 0);
}

static void ppe_test_flow6(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	struct ppe *ppe = &ctx->ppe;
	const struct ppe_flow6 f = {
		.valid = 1, .v6 = 1, .proto = 1, .age = 3, .nexthop = 7,
		.sport = 5000, .dport = 443,
		.daddr = { 1, 0, 0, 0x20010db8 },
	};
	const struct ppe_host6 h = {
		.valid = 1, .type = 2, .addr = { 2, 0, 0, 0x20010db8 },
	};
	u32 flow[PPE_WORDS_flow6], host[PPE_WORDS_host6], r[PPE_WORDS_flow6];
	u32 idx, host_idx, at;
	struct ppe_flow6 e;

	ppe_pack_flow6(flow, &f);
	ppe_pack_host6(host, &h);

	KUNIT_ASSERT_EQ(test, ppe_flow_op(ppe, PPE_OP_ADD, true, flow, host,
					  &idx, &host_idx), 0);
	KUNIT_EXPECT_EQ(test, idx % 2, 0);
	KUNIT_ASSERT_EQ(test, ppe_flow_get(ppe, idx, r), 0);
	ppe_unpack_flow6(r, &e);
	KUNIT_EXPECT_MEMEQ(test, e.daddr, f.daddr, sizeof(f.daddr));
	KUNIT_EXPECT_EQ(test, e.dport, 443);
	KUNIT_EXPECT_EQ(test, ppe_flow_del(ppe, idx), 0);
	KUNIT_EXPECT_EQ(test, ppe_flow_get(ppe, idx + 1, r), -ENOENT);
	KUNIT_EXPECT_EQ(test, ppe_host_add(ppe, true, host, &at), 0);
	KUNIT_EXPECT_EQ(test, at, host_idx);
	KUNIT_EXPECT_MEMEQ(test, ctx->model->host[at], host, sizeof(host));
	KUNIT_EXPECT_EQ(test, ppe_host_del(ppe, host_idx), 0);
}

/* Resources */

static void ppe_test_res(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	struct ppe *ppe = &ctx->ppe;
	const struct ppe_res *r = &ppe->res[PPE_RES_VPORT];
	int a, b, i;

	a = ppe_res_get(ppe, PPE_RES_VPORT, 1, 1, "a");
	KUNIT_EXPECT_EQ(test, a, r->base);
	b = ppe_res_get(ppe, PPE_RES_VPORT, 8, 8, "b");
	KUNIT_EXPECT_EQ(test, b % 8, 0);
	KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_VPORT), 9);
	KUNIT_EXPECT_STREQ(test, r->owner[b - r->base + 7], "b");
	ppe_res_put(ppe, PPE_RES_VPORT, b, 8);
	ppe_res_put(ppe, PPE_RES_VPORT, a, 1);

	for (i = 0; i < r->count; i++)
		KUNIT_ASSERT_EQ(test, ppe_res_get(ppe, PPE_RES_VPORT, 1, 1, "all"),
				r->base + i);
	KUNIT_EXPECT_EQ(test, ppe_res_get(ppe, PPE_RES_VPORT, 1, 1, "x"), -ENOSPC);
	KUNIT_EXPECT_EQ(test, r->peak, r->count);
	ppe_res_put(ppe, PPE_RES_VPORT, r->base, r->count);
	KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_VPORT), 0);
}

/* What the allocators hand out exists in the tables of the chip. */
static void ppe_test_res_fit(struct kunit *test)
{
	static const struct {
		u8 res;
		u8 tbl;
	} map[] = {
		{ PPE_RES_VSI,		PPE_TBL_VSI },
		{ PPE_RES_XLT_LOOP,	PPE_TBL_XLT_RULE },
		{ PPE_RES_XLT_TC,	PPE_TBL_XLT_RULE },
		{ PPE_RES_XLT_PORT,	PPE_TBL_XLT_RULE },
		{ PPE_RES_METER,	PPE_TBL_ACL_METER },
		{ PPE_RES_QUEUE,	PPE_TBL_AC_UNI },
		{ PPE_RES_NEXTHOP,	PPE_TBL_NEXTHOP },
		{ PPE_RES_EG_L3_IF,	PPE_TBL_EG_L3_IF },
		{ PPE_RES_PUB_IP,	PPE_TBL_PUB_IP },
		{ PPE_RES_MY_MAC,	PPE_TBL_MY_MAC },
	};
	struct ppe_test_ctx *ctx = test->priv;
	int i;

	for (i = 0; i < ARRAY_SIZE(map); i++) {
		const struct ppe_res *r = &ctx->ppe.res[map[i].res];
		const struct ppe_tbl *t = &ctx->ppe.tbl[map[i].tbl];

		KUNIT_EXPECT_GT_MSG(test, r->count, 0, "%s", t->name);
		KUNIT_EXPECT_LE_MSG(test, r->base + r->count, t->count, "%s", t->name);
	}
}

static void ppe_test_shared(struct kunit *test)
{
	struct ppe_test_ctx *ctx = test->priv;
	struct ppe *ppe = &ctx->ppe;
	struct ppe_nexthop nh = { .port = 64, .l3_if = 40 };
	u32 a[PPE_WORDS_nexthop], b[PPE_WORDS_nexthop], r[PPE_WORDS_nexthop];
	int i, j, k;

	ppe_pack_nexthop(a, &nh);
	nh.port = 65;
	ppe_pack_nexthop(b, &nh);

	guard(mutex)(&ppe->conf);

	i = ppe_shared_get(ppe, PPE_SHARED_NEXTHOP, a, "a");
	j = ppe_shared_get(ppe, PPE_SHARED_NEXTHOP, b, "b");
	k = ppe_shared_get(ppe, PPE_SHARED_NEXTHOP, a, "c");
	KUNIT_ASSERT_GE(test, i, 0);
	KUNIT_ASSERT_GE(test, j, 0);
	KUNIT_EXPECT_NE(test, i, j);
	KUNIT_EXPECT_EQ(test, i, k);

	ppe_shared_put(ppe, PPE_SHARED_NEXTHOP, i);
	ppe_tbl_read(ppe, PPE_TBL_NEXTHOP, i, r);
	KUNIT_EXPECT_MEMEQ(test, r, a, sizeof(a));
	ppe_shared_put(ppe, PPE_SHARED_NEXTHOP, k);
	ppe_tbl_read(ppe, PPE_TBL_NEXTHOP, i, r);
	KUNIT_EXPECT_EQ(test, r[0], 0);
	KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_NEXTHOP), 1);
	ppe_shared_put(ppe, PPE_SHARED_NEXTHOP, j);
	KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_NEXTHOP), 0);
}

static struct kunit_case ppe_test_cases[] = {
	KUNIT_CASE_PARAM(ppe_test_tables, ppe_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_shadow, ppe_soc_gen_params),
	KUNIT_CASE(ppe_test_update),
	KUNIT_CASE_PARAM(ppe_test_load, ppe_soc_gen_params),
	KUNIT_CASE(ppe_test_parallel),
	KUNIT_CASE(ppe_test_lists_sound),
	KUNIT_CASE(ppe_test_layouts),
	KUNIT_CASE(ppe_test_fdb),
	KUNIT_CASE(ppe_test_engine_errors),
	KUNIT_CASE(ppe_test_engine_lost),
	KUNIT_CASE_PARAM(ppe_test_wrong_use, ppe_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_flow4, ppe_soc_gen_params),
	KUNIT_CASE_PARAM(ppe_test_flow6, ppe_soc_gen_params),
	KUNIT_CASE(ppe_test_res),
	KUNIT_CASE_PARAM(ppe_test_res_fit, ppe_soc_gen_params),
	KUNIT_CASE(ppe_test_shared),
	{}
};

static struct kunit_suite ppe_test_suite = {
	.name = "qcom-ppe-v1",
	.init = ppe_test_init,
	.exit = ppe_test_exit,
	.test_cases = ppe_test_cases,
};

kunit_test_suite(ppe_test_suite);
