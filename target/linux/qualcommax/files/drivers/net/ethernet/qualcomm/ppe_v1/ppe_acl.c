// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/* The classifier: rules, their actions and their counters */

#include <linux/bitops.h>
#include <linux/bug.h>
#include <linux/log2.h>

#include "ppe_acl.h"

/**
 * ppe_acl_get() - take lists in a row
 * @ppe: the packet engine
 * @lists: how many
 * @owner: name of the holder for debugfs
 *
 * Return: number of the first entry, or -ENOSPC.
 */
int ppe_acl_get(struct ppe *ppe, unsigned int lists, const char *owner)
{
	int first = ppe_res_get(ppe, PPE_RES_ACL_LIST, lists, 1, owner);

	return first < 0 ? first : first * PPE_ACL_PER_LIST;
}

/* Their entries are clear. */
void ppe_acl_put(struct ppe *ppe, unsigned int first, unsigned int lists)
{
	ppe_res_put(ppe, PPE_RES_ACL_LIST, first / PPE_ACL_PER_LIST, lists);
}

/* Have @n entries from @first on be one rule, or each its own again. */
static void ppe_acl_chain(struct ppe *ppe, unsigned int first, unsigned int n,
			  bool on)
{
	unsigned int list = first / PPE_ACL_PER_LIST;
	unsigned int at = first % PPE_ACL_PER_LIST;
	u32 pairs = n >= 2 ? GENMASK((at + n) / 2 - 1, at / 2) : 0;
	u32 fours = n >= 4 ? GENMASK((at + n) / 4 - 1, at / 4) : 0;
	u32 eight = n >= 8;

	ppe_reg_update(ppe, PPE_TBL_ACL_EXT1, list, pairs, on ? pairs : 0);
	ppe_reg_update(ppe, PPE_TBL_ACL_EXT2, list, fours, on ? fours : 0);
	ppe_reg_update(ppe, PPE_TBL_ACL_EXT4, list, eight, on ? eight : 0);
}

/**
 * ppe_acl_rematch() - change what one entry of a rule compares
 * @ppe: the packet engine
 * @entry: number of the entry
 * @scope: that of the rule
 * @m: the same as before but for the key
 */
void ppe_acl_rematch(struct ppe *ppe, unsigned int entry,
		     const struct ppe_acl_scope *scope,
		     const struct ppe_acl_match *m)
{
	struct ppe_acl_rule rule = {
		.key = m->key,
		.range = m->range,
		.invert = m->invert,
		.type = m->type,
		.src_type = scope->src_type,
		.src = scope->src,
		.prio = scope->prio,
		.pool = scope->pool,
		.routed = scope->routed,
	};

	ppe_entry_set(ppe, ACL_RULE, entry, acl_rule, &rule);
}

/* Change the priority of an entry. All entries of a rule have the same. */
void ppe_acl_reprio(struct ppe *ppe, unsigned int entry, u16 prio)
{
	struct ppe_acl_rule rule;

	ppe_entry_get(ppe, ACL_RULE, entry, acl_rule, &rule);
	rule.prio = prio;
	ppe_entry_set(ppe, ACL_RULE, entry, acl_rule, &rule);
}

/* Change what a rule does. */
void ppe_acl_act(struct ppe *ppe, unsigned int first,
		 const struct ppe_acl_action *a)
{
	ppe_entry_set(ppe, ACL_ACTION, first, acl_action, a);
}

/**
 * ppe_acl_set() - write a rule
 * @ppe: the packet engine
 * @first: first entry, which is clear, and those after it
 * @scope: where the rule applies
 * @m: what is compared, one per entry
 * @n: number of entries: 1, 2, 4 or 8
 * @a: what happens to a frame that matches
 */
void ppe_acl_set(struct ppe *ppe, unsigned int first,
		 const struct ppe_acl_scope *scope,
		 const struct ppe_acl_match *m, unsigned int n,
		 const struct ppe_acl_action *a)
{
	unsigned int i;

	WARN_ON_ONCE(!is_power_of_2(n));

	ppe_acl_chain(ppe, first, n, true);
	ppe_acl_act(ppe, first, a);
	/* An entry without a source matches nothing: the first one goes last. */
	for (i = n; i--; ) {
		struct ppe_acl_mask mask = { .key = m[i].mask };

		ppe_entry_set(ppe, ACL_MASK, first + i, acl_mask, &mask);
		ppe_acl_rematch(ppe, first + i, scope, &m[i]);
	}
}

void ppe_acl_clear(struct ppe *ppe, unsigned int first, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		ppe_tbl_clear(ppe, PPE_TBL_ACL_RULE, first + i);
	for (i = 0; i < n; i++) {
		ppe_tbl_clear(ppe, PPE_TBL_ACL_MASK, first + i);
		ppe_tbl_clear(ppe, PPE_TBL_ACL_ACTION, first + i);
	}
	if (n > 1)
		ppe_acl_chain(ppe, first, n, false);
}

/* Frames that a meter has found to be of a kind, a count that wraps */
u32 ppe_acl_metered(struct ppe *ppe, unsigned int meter, unsigned int kind)
{
	u32 w[PPE_TBL_MAX_WORDS];

	ppe_tbl_read(ppe, PPE_TBL_ACL_METER_CNT, meter * PPE_METER_KINDS + kind, w);

	return w[0];
}

void ppe_acl_meter_clear(struct ppe *ppe, unsigned int meter)
{
	unsigned int i;

	ppe_tbl_clear(ppe, PPE_TBL_ACL_METER, meter);
	for (i = 0; i < PPE_METER_KINDS; i++)
		ppe_tbl_clear(ppe, PPE_TBL_ACL_METER_CNT,
			      meter * PPE_METER_KINDS + i);
}

/* Frames a rule has matched, a count that wraps */
u32 ppe_acl_hits(struct ppe *ppe, unsigned int first)
{
	u32 w[PPE_TBL_MAX_WORDS];

	ppe_tbl_read(ppe, PPE_TBL_ACL_CNT, first, w);

	return w[0];
}
