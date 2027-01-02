// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Tables and command engines.
 *
 * An entry of more than one word goes through a latch that all entries of its
 * table share: reading word 0 fetches the entry, writing the last word commits
 * it. Two writers at once would mix their entries, so every access to a table
 * takes the table's lock, and no other file touches a table register.
 *
 * What the driver configured is kept in a shadow. Changing one field starts
 * from the shadow, a reset is undone from it, and comparing it with the
 * hardware shows an entry that something else wrote.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/bitmap.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/seq_file.h>

#include "ppe.h"

/*
 * A command takes a microsecond or two. The present driver allows the flow
 * engine a thousand, and no result has been seen to come later than that.
 */
#define PPE_ENGINE_POLLS	1000

/* Search both hash blocks. */
#define PPE_HASH_BLOCKS		3

#define PPE_TBL_DESC(_id, _base, _count, _stride, _words, _slot, _kind) \
	[PPE_TBL_##_id] = {						\
		.name = #_id,						\
		.base = _base,						\
		.stride = _stride,					\
		.count = _count,					\
		.words = _words,					\
		.slot = _slot,						\
		.kind = _kind,						\
	},
static const struct ppe_tbl ppe_tbl_desc[PPE_TBL_COUNT] = {
	PPE_TABLES(PPE_TBL_DESC)
};
#undef PPE_TBL_DESC

int ppe_tbl_init(struct ppe *ppe)
{
	size_t words = 0;
	u32 *shadow;
	int i;

	memcpy(ppe->tbl, ppe_tbl_desc, sizeof(ppe->tbl));

	for (i = 0; i < ppe->soc->num_fix; i++) {
		const struct ppe_tbl_fix *fix = &ppe->soc->fix[i];

		ppe->tbl[fix->id].count = fix->count;
		if (fix->stride)
			ppe->tbl[fix->id].stride = fix->stride;
	}

	for (i = 0; i < PPE_TBL_COUNT; i++) {
		spin_lock_init(&ppe->tbl[i].lock);
		if (ppe->tbl[i].kind == PPE_CFG)
			words += ppe->tbl[i].count * ppe->tbl[i].words;
	}

	shadow = kvcalloc(words, sizeof(*shadow), GFP_KERNEL);
	if (!shadow)
		return -ENOMEM;

	for (i = 0; i < PPE_TBL_COUNT; i++) {
		struct ppe_tbl *t = &ppe->tbl[i];

		if (t->kind != PPE_CFG)
			continue;
		t->shadow = shadow;
		shadow += t->count * t->words;
	}

	spin_lock_init(&ppe->fdb.lock);
	spin_lock_init(&ppe->flow.lock);

	return 0;
}

void ppe_tbl_exit(struct ppe *ppe)
{
	/* The first table of the list owns the memory of all shadows. */
	kvfree(ppe->tbl[0].shadow);
}

static bool ppe_tbl_valid(struct ppe *ppe, const struct ppe_tbl *t, u32 i)
{
	return !WARN_ONCE(i >= t->count, "ppe: %s has no entry %u\n", t->name, i);
}

static void ppe_tbl_hw_read(struct ppe *ppe, const struct ppe_tbl *t, u32 i,
			    u32 *w)
{
	u32 reg = t->base + i * t->stride;
	int n;

	for (n = 0; n < t->words; n++)
		w[n] = ppe_rd(ppe, reg + n * sizeof(u32));
}

static void ppe_tbl_hw_write(struct ppe *ppe, const struct ppe_tbl *t, u32 i,
			     const u32 *w)
{
	u32 reg = t->base + i * t->stride;
	int n;

	for (n = 0; n < t->slot; n++)
		ppe_wr(ppe, reg + n * sizeof(u32), n < t->words ? w[n] : 0);
}

/**
 * ppe_tbl_load() - take over the state a reset left as the shadow
 * @ppe: the packet engine
 */
void ppe_tbl_load(struct ppe *ppe)
{
	struct ppe_tbl *t;
	u32 i;

	for (t = ppe->tbl; t < ppe->tbl + PPE_TBL_COUNT; t++) {
		if (t->kind != PPE_CFG)
			continue;
		for (i = 0; i < t->count; i++) {
			guard(spinlock_bh)(&t->lock);
			ppe_tbl_hw_read(ppe, t, i, t->shadow + i * t->words);
		}
	}
}

/**
 * ppe_tbl_verify() - compare the hardware with the shadows
 * @ppe: the packet engine
 * @s: gets a line per entry that differs, or NULL
 *
 * Return: number of entries that differ.
 */
unsigned int ppe_tbl_verify(struct ppe *ppe, struct seq_file *s)
{
	u32 hw[PPE_TBL_MAX_WORDS], sw[PPE_TBL_MAX_WORDS];
	unsigned int bad = 0;
	struct ppe_tbl *t;
	u32 i;

	for (t = ppe->tbl; t < ppe->tbl + PPE_TBL_COUNT; t++) {
		if (t->kind != PPE_CFG)
			continue;
		for (i = 0; i < t->count; i++) {
			scoped_guard(spinlock_bh, &t->lock) {
				ppe_tbl_hw_read(ppe, t, i, hw);
				memcpy(sw, t->shadow + i * t->words,
				       t->words * sizeof(u32));
			}
			if (!memcmp(hw, sw, t->words * sizeof(u32)))
				continue;
			bad++;
			if (s)
				seq_printf(s, "%s %u: %*ph, written %*ph\n",
					   t->name, i,
					   (int)(t->words * sizeof(u32)), hw,
					   (int)(t->words * sizeof(u32)), sw);
		}
	}

	return bad;
}

/**
 * ppe_tbl_set() - write one entry
 * @ppe: the packet engine
 * @id: table
 * @i: entry
 * @w: all words of the entry
 */
void ppe_tbl_set(struct ppe *ppe, enum ppe_tbl_id id, u32 i, const u32 *w)
{
	struct ppe_tbl *t = &ppe->tbl[id];

	if (!ppe_tbl_valid(ppe, t, i))
		return;

	guard(spinlock_bh)(&t->lock);
	if (t->shadow)
		memcpy(t->shadow + i * t->words, w, t->words * sizeof(u32));
	ppe_tbl_hw_write(ppe, t, i, w);
}

/**
 * ppe_tbl_get() - what the driver last wrote to an entry
 * @ppe: the packet engine
 * @id: a PPE_CFG table
 * @i: entry
 * @w: gets all words of the entry
 */
void ppe_tbl_get(struct ppe *ppe, enum ppe_tbl_id id, u32 i, u32 *w)
{
	struct ppe_tbl *t = &ppe->tbl[id];

	if (!ppe_tbl_valid(ppe, t, i) || WARN_ON_ONCE(!t->shadow)) {
		memset(w, 0, t->words * sizeof(u32));
		return;
	}

	guard(spinlock_bh)(&t->lock);
	memcpy(w, t->shadow + i * t->words, t->words * sizeof(u32));
}

/**
 * ppe_tbl_read() - read one entry from the hardware
 * @ppe: the packet engine
 * @id: table
 * @i: entry
 * @w: gets all words of the entry
 */
void ppe_tbl_read(struct ppe *ppe, enum ppe_tbl_id id, u32 i, u32 *w)
{
	struct ppe_tbl *t = &ppe->tbl[id];

	if (!ppe_tbl_valid(ppe, t, i)) {
		memset(w, 0, t->words * sizeof(u32));
		return;
	}

	guard(spinlock_bh)(&t->lock);
	ppe_tbl_hw_read(ppe, t, i, w);
}

/**
 * ppe_tbl_update() - change bits of one word of an entry
 * @ppe: the packet engine
 * @id: a PPE_CFG table
 * @i: entry
 * @word: which word
 * @mask: bits to change
 * @val: their new value
 */
void ppe_tbl_update(struct ppe *ppe, enum ppe_tbl_id id, u32 i, u32 word,
		    u32 mask, u32 val)
{
	struct ppe_tbl *t = &ppe->tbl[id];
	u32 *w;

	if (!ppe_tbl_valid(ppe, t, i) ||
	    WARN_ON_ONCE(!t->shadow || word >= t->words))
		return;

	guard(spinlock_bh)(&t->lock);
	w = t->shadow + i * t->words;
	w[word] = (w[word] & ~mask) | (val & mask);
	ppe_tbl_hw_write(ppe, t, i, w);
}

/*
 * 0 is what a result register holds before its first result. Each register
 * counts on its own: it may go on showing its last number, which the next
 * command of that register then never has.
 */
static u32 ppe_engine_cmd(struct ppe_engine *e, enum ppe_engine_queue q, u8 op)
{
	e->id[q] = e->id[q] % FIELD_MAX(PPE_OP_ID) + 1;

	return FIELD_PREP(PPE_OP_ID, e->id[q]) | FIELD_PREP(PPE_OP_TYPE, op) |
	       FIELD_PREP(PPE_OP_HASH_BLOCKS, PPE_HASH_BLOCKS);
}

/*
 * Results queue up and reading the result register takes the oldest away, so
 * the value is kept from the read that saw it, and the data of a result is
 * read before the result. The result of a command that timed out is passed
 * over here when it comes after all.
 */
static int ppe_engine_wait(struct ppe *ppe, struct ppe_engine *e,
			   enum ppe_engine_queue q, u32 reg, u32 *rslt,
			   u32 *fdb)
{
	int i, n;

	lockdep_assert_held(&e->lock);

	for (i = 0; i < PPE_ENGINE_POLLS; i++) {
		for (n = 0; fdb && n < PPE_WORDS_fdb; n++)
			fdb[n] = ppe_rd(ppe, PPE_FDB_RD_RSLT_DATA +
					n * sizeof(u32));
		*rslt = ppe_rd(ppe, reg);
		if (FIELD_GET(PPE_RSLT_ID, *rslt) == e->id[q])
			return 0;
		udelay(1);
	}

	e->timeouts++;

	return -ETIMEDOUT;
}

static void ppe_engine_data(struct ppe *ppe, u32 reg, const u32 *w, int words)
{
	int n;

	for (n = 0; n < words; n++)
		ppe_wr(ppe, reg + n * sizeof(u32), w[n]);
}

static int ppe_fdb_write(struct ppe *ppe, const struct ppe_fdb *e, u8 op)
{
	u32 w[PPE_WORDS_fdb], rslt;
	int ret;

	ppe_pack_fdb(w, e);

	guard(spinlock_bh)(&ppe->fdb.lock);
	ppe_engine_data(ppe, PPE_FDB_OP_DATA, w, ARRAY_SIZE(w));
	ppe_wr(ppe, PPE_FDB_OP, ppe_engine_cmd(&ppe->fdb, PPE_ENGINE_WRITE, op));
	ret = ppe_engine_wait(ppe, &ppe->fdb, PPE_ENGINE_WRITE, PPE_FDB_RSLT,
			      &rslt, NULL);
	if (ret)
		return ret;
	if (rslt & PPE_RSLT_FAIL)
		return op == PPE_OP_ADD ? -ENOSPC : -ENOENT;

	return 0;
}

/**
 * ppe_fdb_add() - add or replace an address
 * @ppe: the packet engine
 * @e: the entry
 *
 * Return: 0, -ENOSPC when the buckets of the address are full, or -ETIMEDOUT.
 */
int ppe_fdb_add(struct ppe *ppe, const struct ppe_fdb *e)
{
	return ppe_fdb_write(ppe, e, PPE_OP_ADD);
}

/**
 * ppe_fdb_del() - remove an address
 * @ppe: the packet engine
 * @addr: the address
 * @vsi: its bridge domain
 *
 * Return: 0, -ENOENT or -ETIMEDOUT.
 */
int ppe_fdb_del(struct ppe *ppe, const u8 *addr, u8 vsi)
{
	const struct ppe_fdb e = {
		.mac = ether_addr_to_u64(addr),
		.valid = 1,
		.lookup = 1,
		.vsi = vsi,
	};

	return ppe_fdb_write(ppe, &e, PPE_OP_DEL);
}

static int ppe_fdb_read(struct ppe *ppe, const u32 *key, u32 cmd,
			struct ppe_fdb *e)
{
	u32 w[PPE_WORDS_fdb], rslt;
	int ret;

	guard(spinlock_bh)(&ppe->fdb.lock);
	ppe_engine_data(ppe, PPE_FDB_RD_OP_DATA, key, PPE_WORDS_fdb);
	ppe_wr(ppe, PPE_FDB_RD_OP, cmd |
	       ppe_engine_cmd(&ppe->fdb, PPE_ENGINE_READ, PPE_OP_GET));
	ret = ppe_engine_wait(ppe, &ppe->fdb, PPE_ENGINE_READ, PPE_FDB_RD_RSLT,
			      &rslt, w);
	if (ret)
		return ret;

	ppe_unpack_fdb(w, e);

	return e->valid ? 0 : -ENOENT;
}

/**
 * ppe_fdb_find() - look an address up
 * @ppe: the packet engine
 * @addr: the address
 * @vsi: its bridge domain
 * @e: gets the entry
 *
 * Return: 0, -ENOENT or -ETIMEDOUT.
 */
int ppe_fdb_find(struct ppe *ppe, const u8 *addr, u8 vsi, struct ppe_fdb *e)
{
	const struct ppe_fdb key = {
		.mac = ether_addr_to_u64(addr),
		.vsi = vsi,
	};
	u32 w[PPE_WORDS_fdb];

	ppe_pack_fdb(w, &key);

	return ppe_fdb_read(ppe, w, 0, e);
}

/**
 * ppe_fdb_get() - read the entry in one slot, for a walk
 * @ppe: the packet engine
 * @i: slot, below PPE_FDB_ENTRIES
 * @e: gets the entry
 *
 * Return: 0, -ENOENT for a free slot, or -ETIMEDOUT.
 */
int ppe_fdb_get(struct ppe *ppe, u32 i, struct ppe_fdb *e)
{
	static const u32 none[PPE_WORDS_fdb];

	return ppe_fdb_read(ppe, none, PPE_OP_BY_INDEX |
			    FIELD_PREP(PPE_FDB_OP_INDEX, i), e);
}

/**
 * ppe_fdb_flush() - remove all addresses, static ones too
 * @ppe: the packet engine
 *
 * Return: 0 or -ETIMEDOUT.
 */
int ppe_fdb_flush(struct ppe *ppe)
{
	u32 rslt;

	guard(spinlock_bh)(&ppe->fdb.lock);
	ppe_wr(ppe, PPE_FDB_OP,
	       ppe_engine_cmd(&ppe->fdb, PPE_ENGINE_WRITE, PPE_OP_FDB_FLUSH));

	return ppe_engine_wait(ppe, &ppe->fdb, PPE_ENGINE_WRITE, PPE_FDB_RSLT,
			       &rslt, NULL);
}

/**
 * ppe_flow_op() - add, delete or find a flow by its key
 * @ppe: the packet engine
 * @op: PPE_OP_ADD, PPE_OP_DEL or PPE_OP_GET
 * @v6: the entries are struct ppe_flow6 and struct ppe_host6, packed
 * @flow: the flow
 * @host: its source, which has a table of its own
 * @idx: gets the slot the hardware chose for the flow
 * @host_idx: gets the slot of the source, or NULL
 *
 * An add writes both entries and links them. Adding a flow that exists
 * replaces it in its slot.
 *
 * Return: 0, -ENOSPC for a full bucket, -ENOENT, or -ETIMEDOUT.
 */
int ppe_flow_op(struct ppe *ppe, u8 op, bool v6, const u32 *flow,
		const u32 *host, u32 *idx, u32 *host_idx)
{
	u32 w[PPE_WORDS_flow4], rslt;
	struct ppe_flow4 e;
	int ret;

	scoped_guard(spinlock_bh, &ppe->flow.lock) {
		ppe_engine_data(ppe, PPE_FLOW_HOST_OP_DATA, host,
				v6 ? PPE_WORDS_host6 : PPE_WORDS_host4);
		ppe_wr(ppe, PPE_FLOW_HOST_OP,
		       FIELD_PREP(PPE_FLOW_HOST_OP_HASH_BLOCKS,
				  PPE_HASH_BLOCKS));
		ppe_engine_data(ppe, PPE_FLOW_OP_DATA, flow,
				v6 ? PPE_WORDS_flow6 : PPE_WORDS_flow4);
		ppe_wr(ppe, PPE_FLOW_OP, PPE_FLOW_OP_WITH_HOST |
		       ppe_engine_cmd(&ppe->flow, PPE_ENGINE_WRITE, op));
		ret = ppe_engine_wait(ppe, &ppe->flow, PPE_ENGINE_WRITE,
				      PPE_FLOW_RSLT, &rslt, NULL);
	}
	if (ret)
		return ret;
	if (rslt & PPE_RSLT_FAIL)
		return op == PPE_OP_ADD ? -ENOSPC : -ENOENT;

	*idx = FIELD_GET(PPE_FLOW_RSLT_INDEX, rslt);
	if (!host_idx)
		return 0;

	/*
	 * The host engine has a result queue of its own that fills at its own
	 * pace. The link the hardware wrote into the flow is the slot in use.
	 */
	ppe_tbl_read(ppe, PPE_TBL_FLOW_FLAT, *idx, w);
	ppe_unpack_flow4(w, &e);
	*host_idx = e.host;

	return 0;
}

/**
 * ppe_flow_get() - read the flow in one slot
 * @ppe: the packet engine
 * @i: slot
 * @flow: gets PPE_WORDS_flow6 words; an IPv4 flow uses the first
 *	PPE_WORDS_flow4 of them
 *
 * The engine returns the words of an IPv6 flow as they were added. In the
 * table they are spread over two slots.
 *
 * Return: 0, -ENOENT or -ETIMEDOUT.
 */
int ppe_flow_get(struct ppe *ppe, u32 i, u32 *flow)
{
	u32 rslt;
	int ret, n;

	guard(spinlock_bh)(&ppe->flow.lock);
	ppe_wr(ppe, PPE_FLOW_RD_OP,
	       ppe_engine_cmd(&ppe->flow, PPE_ENGINE_READ, PPE_OP_GET) |
	       PPE_OP_BY_INDEX | FIELD_PREP(PPE_FLOW_OP_INDEX, i));
	ret = ppe_engine_wait(ppe, &ppe->flow, PPE_ENGINE_READ,
			      PPE_FLOW_RD_RSLT, &rslt, NULL);
	if (ret)
		return ret;
	if (rslt & PPE_RSLT_FAIL)
		return -ENOENT;

	for (n = 0; n < PPE_WORDS_flow6; n++)
		flow[n] = ppe_rd(ppe, PPE_FLOW_RD_RSLT_DATA + n * sizeof(u32));

	return 0;
}

/**
 * ppe_flow_del() - remove the flow in one slot
 * @ppe: the packet engine
 * @i: slot
 *
 * Return: 0, -ENOENT or -ETIMEDOUT.
 */
int ppe_flow_del(struct ppe *ppe, u32 i)
{
	u32 rslt;
	int ret;

	guard(spinlock_bh)(&ppe->flow.lock);
	ppe_wr(ppe, PPE_FLOW_OP,
	       ppe_engine_cmd(&ppe->flow, PPE_ENGINE_WRITE, PPE_OP_DEL) |
	       PPE_OP_BY_INDEX | FIELD_PREP(PPE_FLOW_OP_INDEX, i));
	ret = ppe_engine_wait(ppe, &ppe->flow, PPE_ENGINE_WRITE, PPE_FLOW_RSLT,
			      &rslt, NULL);
	if (ret)
		return ret;

	return rslt & PPE_RSLT_FAIL ? -ENOENT : 0;
}

/**
 * ppe_flow_ways() - where a flow can be by the second hash
 * @ppe: the packet engine
 * @v6: @flow is a struct ppe_flow6, packed
 * @flow: the flow
 * @host: slot of its source
 *
 * Each hash names eight slots and has one half of them. With PPE_HASH_XOR the key is
 * added up in pieces of ten bits, without carry.
 *
 * Return: the first of PPE_FLOW_WAYS slots.
 */
unsigned int ppe_flow_ways(const struct ppe *ppe, bool v6, const u32 *flow,
			   u32 host)
{
	DECLARE_BITMAP(key, 200) = {};
	unsigned int i, n, way, sum = 0;
	struct ppe_flow6 e;
	struct ppe_flow4 e4;

	if (v6) {
		ppe_unpack_flow6(flow, &e);
		for (n = 0; n < 128; n += 32)
			bitmap_write(key, e.daddr[n / 32], n, 32);
	} else {
		ppe_unpack_flow4(flow, &e4);
		e.proto = e4.proto;
		e.sport = e4.sport;
		e.dport = e4.dport;
		n = 32;
		bitmap_write(key, e4.daddr, 0, n);
	}
	bitmap_write(key, e.proto, n, 2);
	bitmap_write(key, v6, n + 6, 1);
	bitmap_write(key, e.sport, n + 8, 16);
	bitmap_write(key, e.dport, n + 24, 16);
	bitmap_write(key, host, 168, 13);

	for (i = 0; i < 200; i += 10)
		sum ^= bitmap_read(key, i, 10);

	way = (sum & GENMASK(2, 0)) << 9 | (sum >> 4) << 3 | PPE_FLOW_WAYS;

	return way % ppe->tbl[PPE_TBL_FLOW_FLAT].count;
}

/**
 * ppe_host_add() - add a source address, or find the one that is there
 * @ppe: the packet engine
 * @v6: @host is a struct ppe_host6, packed
 * @host: the address
 * @i: gets its slot
 *
 * Return: 0, -ENOSPC or -ETIMEDOUT.
 */
int ppe_host_add(struct ppe *ppe, bool v6, const u32 *host, u32 *i)
{
	u32 rslt;
	int ret;

	guard(spinlock_bh)(&ppe->flow.lock);
	ppe_engine_data(ppe, PPE_HOST_OP_DATA, host,
			v6 ? PPE_WORDS_host6 : PPE_WORDS_host4);
	ppe_wr(ppe, PPE_HOST_OP,
	       ppe_engine_cmd(&ppe->flow, PPE_ENGINE_HOST, PPE_OP_ADD));
	ret = ppe_engine_wait(ppe, &ppe->flow, PPE_ENGINE_HOST, PPE_HOST_RSLT,
			      &rslt, NULL);
	if (ret)
		return ret;
	if (rslt & PPE_RSLT_FAIL)
		return -ENOSPC;
	*i = FIELD_GET(PPE_HOST_RSLT_INDEX, rslt);

	return 0;
}

/**
 * ppe_host_del() - remove the source address in one slot
 * @ppe: the packet engine
 * @i: slot
 *
 * Return: 0, -ENOENT or -ETIMEDOUT.
 */
int ppe_host_del(struct ppe *ppe, u32 i)
{
	u32 rslt;
	int ret;

	guard(spinlock_bh)(&ppe->flow.lock);
	ppe_wr(ppe, PPE_HOST_OP,
	       ppe_engine_cmd(&ppe->flow, PPE_ENGINE_HOST, PPE_OP_DEL) |
	       PPE_OP_BY_INDEX | FIELD_PREP(PPE_HOST_OP_INDEX, i));
	ret = ppe_engine_wait(ppe, &ppe->flow, PPE_ENGINE_HOST, PPE_HOST_RSLT,
			      &rslt, NULL);
	if (ret)
		return ret;

	return rslt & PPE_RSLT_FAIL ? -ENOENT : 0;
}
