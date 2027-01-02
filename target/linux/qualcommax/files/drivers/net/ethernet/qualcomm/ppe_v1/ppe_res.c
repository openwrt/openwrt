// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Who holds which table entry, queue and number. An allocator knows the owner
 * of every item, so a leak or a second free names the code that caused it.
 */

#include <linux/bitmap.h>
#include <linux/device.h>
#include <linux/hash.h>
#include <linux/jhash.h>
#include <linux/seq_file.h>
#include <linux/slab.h>

#include "ppe.h"

static const char * const ppe_res_names[PPE_RES_COUNT] = {
	[PPE_RES_VSI]		= "vsi",
	[PPE_RES_XLT_LOOP]	= "vlan_rule_loop",
	[PPE_RES_XLT_TC]	= "vlan_rule_tc",
	[PPE_RES_XLT_PORT]	= "vlan_rule_port",
	[PPE_RES_ACL_LIST]	= "classifier_list",
	[PPE_RES_METER]		= "meter",
	[PPE_RES_QUEUE]		= "queue",
	[PPE_RES_NODE]		= "scheduler_node",
	[PPE_RES_DRR]		= "drr_list",
	[PPE_RES_VPORT]		= "virtual_port",
	[PPE_RES_NEXTHOP]	= "nexthop",
	[PPE_RES_EG_L3_IF]	= "egress_interface",
	[PPE_RES_PUB_IP]	= "public_address",
	[PPE_RES_MY_MAC]	= "router_mac",
};

/**
 * ppe_res_get() - take @n items in a row
 * @ppe: the packet engine
 * @id: kind of item
 * @n: how many
 * @align: the first number is a multiple of this power of two
 * @owner: name of the holder, which has to stay valid until ppe_res_put()
 *
 * Return: number of the first item, or -ENOSPC.
 */
int ppe_res_get(struct ppe *ppe, enum ppe_res_id id, unsigned int n,
		unsigned int align, const char *owner)
{
	struct ppe_res *r = &ppe->res[id];
	unsigned long first;
	unsigned int i;

	guard(spinlock_bh)(&ppe->res_lock);

	first = bitmap_find_next_zero_area_off(r->used, r->count, 0, n,
					       align - 1, r->base & (align - 1));
	if (first >= r->count)
		return -ENOSPC;

	bitmap_set(r->used, first, n);
	for (i = 0; i < n; i++)
		r->owner[first + i] = owner;
	r->peak = max_t(unsigned int, r->peak,
			bitmap_weight(r->used, r->count));

	return r->base + first;
}

/**
 * ppe_res_put() - give items back
 * @ppe: the packet engine
 * @id: kind of item
 * @first: number ppe_res_get() returned
 * @n: how many
 */
void ppe_res_put(struct ppe *ppe, enum ppe_res_id id, unsigned int first,
		 unsigned int n)
{
	struct ppe_res *r = &ppe->res[id];
	unsigned int i;

	guard(spinlock_bh)(&ppe->res_lock);

	if (WARN_ONCE(first < r->base || first - r->base + n > r->count,
		      "ppe: %s %u+%u is out of range\n", ppe_res_names[id],
		      first, n))
		return;

	first -= r->base;
	for (i = first; i < first + n; i++) {
		if (WARN_ONCE(!__test_and_clear_bit(i, r->used),
			      "ppe: %s %u is free already\n", ppe_res_names[id],
			      r->base + i))
			continue;
		r->owner[i] = NULL;
	}
}

const char *ppe_res_name(enum ppe_res_id id)
{
	return ppe_res_names[id];
}

unsigned int ppe_res_used(struct ppe *ppe, enum ppe_res_id id)
{
	guard(spinlock_bh)(&ppe->res_lock);

	return bitmap_weight(ppe->res[id].used, ppe->res[id].count);
}

/**
 * ppe_res_show() - print use, peak and owners
 * @ppe: the packet engine
 * @s: where to
 */
void ppe_res_show(struct ppe *ppe, struct seq_file *s)
{
	int id;

	for (id = 0; id < PPE_RES_COUNT; id++) {
		struct ppe_res *r = &ppe->res[id];
		const char *last = NULL;
		unsigned int i;

		guard(spinlock_bh)(&ppe->res_lock);
		seq_printf(s, "%s %u of %u, peak %u:", ppe_res_names[id],
			   bitmap_weight(r->used, r->count), r->count, r->peak);
		for_each_set_bit(i, r->used, r->count) {
			if (r->owner[i] != last)
				seq_printf(s, " %u %s", r->base + i,
					   r->owner[i]);
			last = r->owner[i];
		}
		seq_putc(s, '\n');
	}
}

struct ppe_shared {
	struct hlist_node node;
	unsigned int users;
	u16 idx;
	u32 w[];
};

static const struct {
	u8 res;
	u8 tbls;
	u8 tbl[2];
} ppe_shared_kind[PPE_SHARED_COUNT] = {
	[PPE_SHARED_NEXTHOP]	= { PPE_RES_NEXTHOP, 1, { PPE_TBL_NEXTHOP } },
	[PPE_SHARED_EG_L3_IF]	= { PPE_RES_EG_L3_IF, 2,
				    { PPE_TBL_EG_L3_IF, PPE_TBL_IN_L3_IF } },
	[PPE_SHARED_PUB_IP]	= { PPE_RES_PUB_IP, 1, { PPE_TBL_PUB_IP } },
	[PPE_SHARED_MY_MAC]	= { PPE_RES_MY_MAC, 1, { PPE_TBL_MY_MAC } },
};

static unsigned int ppe_shared_words(const struct ppe *ppe,
				     enum ppe_shared_id id)
{
	unsigned int i, words = 0;

	for (i = 0; i < ppe_shared_kind[id].tbls; i++)
		words += ppe->tbl[ppe_shared_kind[id].tbl[i]].words;

	return words;
}

/**
 * ppe_shared_get() - find or write an entry with this content
 * @ppe: the packet engine
 * @id: kind of entry
 * @w: its words, those of an egress interface followed by its size limits
 * @owner: name of the first user, valid until the last one is gone
 *
 * Return: index of the entry, -ENOSPC or -ENOMEM.
 */
int ppe_shared_get(struct ppe *ppe, enum ppe_shared_id id, const u32 *w,
		   const char *owner)
{
	struct ppe_shared_pool *pool = &ppe->shared[id];
	unsigned int i, words = ppe_shared_words(ppe, id);
	struct ppe_shared *e;
	struct hlist_head *h;
	int idx;

	lockdep_assert_held(&ppe->conf);

	h = &pool->hash[hash_32(jhash2(w, words, 0), PPE_SHARED_BITS)];
	hlist_for_each_entry(e, h, node) {
		if (memcmp(e->w, w, words * sizeof(u32)))
			continue;
		e->users++;
		return e->idx;
	}

	e = kmalloc_flex(*e, w, words);
	if (!e)
		return -ENOMEM;

	idx = ppe_res_get(ppe, ppe_shared_kind[id].res, 1, 1, owner);
	if (idx < 0) {
		kfree(e);
		return idx;
	}

	e->users = 1;
	e->idx = idx;
	memcpy(e->w, w, words * sizeof(u32));
	hlist_add_head(&e->node, h);
	pool->slot[idx - ppe->res[ppe_shared_kind[id].res].base] = e;
	for (i = 0; i < ppe_shared_kind[id].tbls; i++) {
		ppe_tbl_set(ppe, ppe_shared_kind[id].tbl[i], idx, w);
		w += ppe->tbl[ppe_shared_kind[id].tbl[i]].words;
	}

	return idx;
}

/**
 * ppe_shared_put() - drop one use of an entry
 * @ppe: the packet engine
 * @id: kind of entry
 * @i: index ppe_shared_get() returned
 *
 * The caller has removed what refers to the entry.
 */
void ppe_shared_put(struct ppe *ppe, enum ppe_shared_id id, u32 i)
{
	const struct ppe_res *r = &ppe->res[ppe_shared_kind[id].res];
	struct ppe_shared_pool *pool = &ppe->shared[id];
	struct ppe_shared *e;
	unsigned int n;

	lockdep_assert_held(&ppe->conf);

	if (WARN_ON_ONCE(i < r->base || i - r->base >= r->count))
		return;
	e = pool->slot[i - r->base];
	if (WARN_ON_ONCE(!e) || --e->users)
		return;

	pool->slot[i - r->base] = NULL;
	hlist_del(&e->node);
	kfree(e);
	for (n = 0; n < ppe_shared_kind[id].tbls; n++)
		ppe_tbl_clear(ppe, ppe_shared_kind[id].tbl[n], i);
	ppe_res_put(ppe, ppe_shared_kind[id].res, i, 1);
}

int ppe_res_init(struct ppe *ppe)
{
	int i;

	spin_lock_init(&ppe->res_lock);

	for (i = 0; i < PPE_RES_COUNT; i++) {
		struct ppe_res *r = &ppe->res[i];

		r->base = ppe->soc->res[i].base;
		r->count = ppe->soc->res[i].count;
		r->used = bitmap_zalloc(r->count, GFP_KERNEL);
		r->owner = kcalloc(r->count, sizeof(*r->owner), GFP_KERNEL);
		if (!r->used || !r->owner)
			goto err;
	}

	for (i = 0; i < PPE_SHARED_COUNT; i++) {
		struct ppe_shared_pool *pool = &ppe->shared[i];

		pool->slot = kcalloc(ppe->res[ppe_shared_kind[i].res].count,
				     sizeof(*pool->slot), GFP_KERNEL);
		if (!pool->slot)
			goto err;
	}

	return 0;

err:
	ppe_res_exit(ppe);

	return -ENOMEM;
}

/* Everything has been given back by now; what has not is a bug of its owner. */
void ppe_res_exit(struct ppe *ppe)
{
	unsigned int n;
	int i;

	for (i = 0; i < PPE_SHARED_COUNT; i++) {
		kfree(ppe->shared[i].slot);
		ppe->shared[i].slot = NULL;
	}

	for (i = 0; i < PPE_RES_COUNT; i++) {
		struct ppe_res *r = &ppe->res[i];

		if (r->used && r->owner) {
			n = find_first_bit(r->used, r->count);
			if (n < r->count)
				dev_warn(ppe->dev, "%s %u still held by %s\n",
					 ppe_res_names[i], r->base + n,
					 r->owner[n]);
		}
		bitmap_free(r->used);
		kfree(r->owner);
		r->used = NULL;
		r->owner = NULL;
	}
}
