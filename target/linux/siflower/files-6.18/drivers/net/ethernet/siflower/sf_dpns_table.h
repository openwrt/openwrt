/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Siflower SF21 DPNS search engine (SE) tables.
 */
#ifndef __SF_DPNS_TABLE_H__
#define __SF_DPNS_TABLE_H__

#include <linux/bits.h>
#include <linux/minmax.h>
#include <linux/types.h>

#include "dpns.h"

enum dpns_table_id {
	DPNS_TABLE_IVLAN_SPL		= 0,
	DPNS_TABLE_IVLAN_IPORT		= 1,
	DPNS_TABLE_IVLAN_XLT		= 2,
	DPNS_TABLE_IVLAN_PBV		= 3,
	DPNS_TABLE_IVLAN_LKP		= 4,
	DPNS_TABLE_L2_HASH0		= 5,
	DPNS_TABLE_L2_HASH1		= 6,
	DPNS_TABLE_L2_MAC		= 7,
	DPNS_TABLE_L2_MAC_SPL		= 8,
	DPNS_TABLE_INTF			= 9,
	DPNS_TABLE_EVLAN_OTPID		= 10,
	DPNS_TABLE_EVLAN_TPID		= 11,
	DPNS_TABLE_EVLAN_XLT		= 12,
	DPNS_TABLE_EVLAN_LKP		= 13,
	DPNS_TABLE_EVLAN_ACT		= 14,
	DPNS_TABLE_MODIFY_HEADER	= 16,
	DPNS_TABLE_L2_ISOLATION		= 17,
	DPNS_TABLE_L2_MC_PORT_MAP	= 18,
	DPNS_TABLE_L2_MC_FLOOD_SPL	= 19,
	DPNS_TABLE_L2_UC_PORT_MAP	= 20,
	DPNS_TABLE_ID_MAX		= 63,
};

int dpns_table_read(struct dpns_priv *priv, u8 table, u16 index, u32 *data,
		    unsigned int words);
int dpns_table_write(struct dpns_priv *priv, u8 table, u16 index,
		     const u32 *data, unsigned int words);

/*
 * Table entries are densely packed little-endian bit streams; fields may
 * cross 32-bit word boundaries.
 */
static inline void dpns_field_set(u32 *data, unsigned int offset,
				  unsigned int width, u64 value)
{
	while (width) {
		unsigned int shift = offset % 32;
		unsigned int chunk = min(width, 32U - shift);
		u32 mask = chunk == 32 ? U32_MAX : GENMASK(chunk - 1, 0);

		data[offset / 32] &= ~(mask << shift);
		data[offset / 32] |= ((u32)value & mask) << shift;
		value >>= chunk;
		offset += chunk;
		width -= chunk;
	}
}

static inline u64 dpns_field_get(const u32 *data, unsigned int offset,
				 unsigned int width)
{
	unsigned int done = 0;
	u64 value = 0;

	while (done < width) {
		unsigned int shift = offset % 32;
		unsigned int chunk = min(width - done, 32U - shift);
		u32 mask = chunk == 32 ? U32_MAX : GENMASK(chunk - 1, 0);

		value |= (u64)((data[offset / 32] >> shift) & mask) << done;
		offset += chunk;
		done += chunk;
	}

	return value;
}

/* access a field described by NAME_OFS and NAME_LEN */
#define DPNS_SET(data, f, v)	dpns_field_set(data, f##_OFS, f##_LEN, v)
#define DPNS_GET(data, f)	dpns_field_get(data, f##_OFS, f##_LEN)

#endif /* __SF_DPNS_TABLE_H__ */
