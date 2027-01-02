/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_ACL_H__
#define __PPE_ACL_H__

#include "ppe.h"
#include "ppe_fields.h"

/*
 * The classifier has 64 lists of 8 entries. An entry compares one group of
 * fields of a frame. Two, four or eight entries in a row can be one rule, which
 * a frame has to match in all of them. They begin at a multiple of their number,
 * and the action and the counter are those of the first one.
 *
 * Of the rules of a pool that match, the one with the highest priority acts. The
 * two pools do not know of each other.
 */
#define PPE_ACL_PER_LIST	8

#define PPE_ACL_POOL_RULES	0	/* those of the driver and of tc */
#define PPE_ACL_POOL_SHAPER	1

/* A meter counts what it finds within its rate, and what is above both of them. */
#define PPE_METER_KINDS		3
#define PPE_METER_GREEN		0
#define PPE_METER_RED		2

/* Groups of fields */
#define PPE_ACL_DST_MAC		0
#define PPE_ACL_SRC_MAC		1
#define PPE_ACL_VLAN		2
#define PPE_ACL_L2		3
#define PPE_ACL_DST_IPV4	4
#define PPE_ACL_SRC_IPV4	5
#define PPE_ACL_DST_IPV6(_i)	(6 + (_i))
#define PPE_ACL_SRC_IPV6(_i)	(9 + (_i))
#define PPE_ACL_IP		12
#define PPE_ACL_BYTES(_i)	(13 + (_i))	/* at the places in ACL_UDF */

/* Bits of PPE_ACL_VLAN */
#define PPE_ACL_VLAN_S_DEI	BIT_ULL(35)
#define PPE_ACL_VLAN_S_FMT	GENMASK_ULL(41, 39)

/* Bits of PPE_ACL_IP. A range is only compared in an even entry. */
#define PPE_ACL_IP_LEN		GENMASK_ULL(15, 0)
#define PPE_ACL_IP_PROTO	GENMASK_ULL(23, 16)
#define PPE_ACL_IP_TOS		GENMASK_ULL(31, 24)
#define PPE_ACL_IP_V6		BIT_ULL(49)

/* Sources */
#define PPE_ACL_FROM_PORTS	0	/* a bit per port */

/**
 * struct ppe_acl_match - what an entry compares
 * @type: PPE_ACL_*, which fields
 * @range: the first field lies between those of @key and @mask
 * @invert: the frame must not match
 * @key: values
 * @mask: bits that count
 */
struct ppe_acl_match {
	u8 type;
	bool range;
	bool invert;
	u64 key;
	u64 mask;
};

/**
 * struct ppe_acl_scope - what is the same in all entries of a rule
 * @src_type: PPE_ACL_FROM_*
 * @src: which of them
 * @prio: priority among the rules of the pool, up to 511
 * @pool: PPE_ACL_POOL_*
 * @routed: compare the frame as routing has left it
 */
struct ppe_acl_scope {
	u8 src_type;
	u8 src;
	u16 prio;
	u8 pool;
	bool routed;
};

int ppe_acl_get(struct ppe *ppe, unsigned int lists, const char *owner);
void ppe_acl_put(struct ppe *ppe, unsigned int first, unsigned int lists);
void ppe_acl_set(struct ppe *ppe, unsigned int first,
		 const struct ppe_acl_scope *scope,
		 const struct ppe_acl_match *m, unsigned int n,
		 const struct ppe_acl_action *a);
void ppe_acl_clear(struct ppe *ppe, unsigned int first, unsigned int n);
void ppe_acl_rematch(struct ppe *ppe, unsigned int entry,
		     const struct ppe_acl_scope *scope,
		     const struct ppe_acl_match *m);
void ppe_acl_reprio(struct ppe *ppe, unsigned int entry, u16 prio);
void ppe_acl_act(struct ppe *ppe, unsigned int first,
		 const struct ppe_acl_action *a);
u32 ppe_acl_metered(struct ppe *ppe, unsigned int meter, unsigned int kind);
void ppe_acl_meter_clear(struct ppe *ppe, unsigned int meter);
u32 ppe_acl_hits(struct ppe *ppe, unsigned int first);

#endif
