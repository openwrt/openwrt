// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS search engine table access.
 *
 * All SE tables are reached through one window: the entry is staged in the
 * WRDATA registers (or read back from RDDATA) and the operation is started
 * by writing the table id, entry index and direction to SE_TB_OP, which
 * stays busy until the engine is done.
 */
#include <linux/bitfield.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/iopoll.h>

#include "sf_dpns_se.h"
#include "sf_dpns_table.h"

/* an access normally completes within a few cycles */
#define DPNS_TABLE_TIMEOUT_US	100

static int dpns_table_op(struct dpns_priv *priv, u32 op)
{
	u32 val;

	dpns_w32(priv, SE_TB_OP, op);
	return readl_poll_timeout_atomic(priv->ioaddr + SE_TB_OP, val,
					 !(val & SE_TB_OP_BUSY), 0,
					 DPNS_TABLE_TIMEOUT_US);
}

static bool dpns_table_args_valid(u8 table, unsigned int words)
{
	return table <= DPNS_TABLE_ID_MAX && words &&
	       words <= DPNS_TABLE_WORDS_MAX;
}

int dpns_table_read(struct dpns_priv *priv, u8 table, u16 index, u32 *data,
		    unsigned int words)
{
	unsigned long flags;
	unsigned int i;
	int ret;

	if (!dpns_table_args_valid(table, words))
		return -EINVAL;

	spin_lock_irqsave(&priv->table_lock, flags);
	ret = dpns_table_op(priv, FIELD_PREP(SE_TB_OP_REQ_ID, table) |
				  FIELD_PREP(SE_TB_OP_REQ_ADDR, index));
	if (!ret)
		for (i = 0; i < words; i++)
			data[i] = dpns_r32(priv, SE_TB_RDDATA(i));
	spin_unlock_irqrestore(&priv->table_lock, flags);

	if (ret)
		dev_err_ratelimited(priv->dev, "table %u entry %u: read timed out\n",
				    table, index);
	return ret;
}

int dpns_table_write(struct dpns_priv *priv, u8 table, u16 index,
		     const u32 *data, unsigned int words)
{
	unsigned long flags;
	unsigned int i;
	int ret;

	if (!dpns_table_args_valid(table, words))
		return -EINVAL;

	spin_lock_irqsave(&priv->table_lock, flags);
	for (i = 0; i < words; i++)
		dpns_w32(priv, SE_TB_WRDATA(i), data[i]);
	ret = dpns_table_op(priv, SE_TB_OP_WR |
				  FIELD_PREP(SE_TB_OP_REQ_ID, table) |
				  FIELD_PREP(SE_TB_OP_REQ_ADDR, index));
	spin_unlock_irqrestore(&priv->table_lock, flags);

	if (ret)
		dev_err_ratelimited(priv->dev, "table %u entry %u: write timed out\n",
				    table, index);
	return ret;
}
