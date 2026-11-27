// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS traffic manager (TMU) initialization.
 *
 * Every egress port has 8 queues, 2 schedulers and 6 shapers. They are reset
 * to a single strict priority scheduler over all queues with tail drop and
 * no shaping, so that the TMU passes all traffic at line rate.
 */
#include <linux/bitfield.h>

#include "dpns.h"
#include "sf_dpns_tmu.h"

/* rate limits are computed without preamble, IFG and FCS: 8 + 12 + 4 bytes */
#define TMU_TDQ_IFG_BYTES		24

static void dpns_tmu_reset_port(struct dpns_priv *priv, unsigned int p)
{
	unsigned int i, q;

	for (q = 0; q < TMU_QUEUES; q++) {
		u32 base = TMU_QUEUE(p, q);

		dpns_w32(priv, base + TMU_QUEUE_CFG0,
			 FIELD_PREP(TMU_QUEUE_MAX, 0x11f) |
			 FIELD_PREP(TMU_QUEUE_DROP_TYPE, 0));
		dpns_w32(priv, base + TMU_QUEUE_CFG1, 0);
		dpns_w32(priv, base + TMU_QUEUE_CFG2, 0);
		dpns_w32(priv, base + TMU_QUEUE_STS0, 0);
		dpns_w32(priv, base + TMU_QUEUE_STS1, 0);
		dpns_w32(priv, base + TMU_QUEUE_STS2, 0);
		dpns_w32(priv, base + TMU_QUEUE_CFG3, 0x5ee);
	}

	for (i = 0; i < TMU_SCHEDS; i++) {
		u32 base = TMU_SCHED(p, i);

		dpns_w32(priv, base + TMU_SCH_CTRL, 0);
		for (q = 0; q < TMU_QUEUES; q++)
			dpns_w32(priv, base + TMU_SCH_Q_WEIGHT(q), 0);
		/* queues 0-3 on scheduler 0, 4-7 on scheduler 1 (8 = none) */
		dpns_w32(priv, base + TMU_SCH_QUEUE_ALLOC0,
			 i ? 0x06050400 : 0x03020100);
		dpns_w32(priv, base + TMU_SCH_QUEUE_ALLOC1,
			 i ? 0x08080807 : 0x08080808);
		dpns_w32(priv, base + TMU_SCH_BIT_RATE, 0);
		if (!i)
			dpns_w32(priv, base + TMU_SCH0_POS, 0);
	}

	for (i = 0; i < TMU_SHAPERS; i++) {
		u32 base = TMU_SHAPER(p, i);

		dpns_w32(priv, base + TMU_SHP_CTRL, 0);
		dpns_w32(priv, base + TMU_SHP_WEIGHT, 0);
		dpns_w32(priv, base + TMU_SHP_CTRL2, FIELD_PREP(TMU_SHP_POS, i));
		dpns_w32(priv, base + TMU_SHP_MIN_CREDIT, 0x3ff00);
		dpns_w32(priv, base + TMU_SHP_MAX_CREDIT, 0x400);
	}

	dpns_w32(priv, TMU_TDQ(p) + TMU_TDQ_IFG, TMU_TDQ_IFG_BYTES);
	if (dpns_r32(priv, TMU_TDQ(p) + TMU_TDQ_CTRL) & TMU_TDQ_ALLOW_CFG)
		dpns_w32(priv, TMU_TDQ(p) + TMU_TDQ_CTRL, 0x2f);
}

int dpns_tmu_init(struct dpns_priv *priv)
{
	unsigned int p;

	dpns_w32(priv, TMU_CTRL, TMU_MF_IN_CNT_EN | TMU_MD_RDY_EN);
	dpns_w32(priv, TMU_LLM_FIFO_CTRL0,
		 FIELD_PREP(TMU_LLM_FIFO_FULL_ASSERT, 0x7ff) |
		 FIELD_PREP(TMU_LLM_FIFO_FULL_NEGATE, 0x7fe));
	dpns_w32(priv, TMU_LLM_FIFO_CTRL1,
		 FIELD_PREP(TMU_LLM_FIFO_EMPTY_ASSERT, 0x24) |
		 FIELD_PREP(TMU_LLM_FIFO_EMPTY_NEGATE, 0x28));

	for (p = 0; p < TMU_PORTS; p++)
		dpns_tmu_reset_port(priv, p);

	return 0;
}
