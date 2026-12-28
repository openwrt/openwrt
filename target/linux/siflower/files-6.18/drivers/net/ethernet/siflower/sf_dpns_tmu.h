/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Siflower SF21 DPNS traffic manager (TMU) registers.
 */
#ifndef __SF_DPNS_TMU_H__
#define __SF_DPNS_TMU_H__

#include <linux/bits.h>

#define TMU_CTRL			0x148004
#define  TMU_MF_IN_CNT_EN		BIT(1)
#define  TMU_MD_RDY_EN			BIT(2)
#define TMU_LLM_FIFO_CTRL0		0x148008
#define  TMU_LLM_FIFO_FULL_ASSERT	GENMASK(11, 0)
#define  TMU_LLM_FIFO_FULL_NEGATE	GENMASK(27, 16)
#define TMU_LLM_FIFO_CTRL1		0x14800c
#define  TMU_LLM_FIFO_EMPTY_ASSERT	GENMASK(11, 0)
#define  TMU_LLM_FIFO_EMPTY_NEGATE	GENMASK(27, 16)

/* per egress port blocks */
#define TMU_PORTS			10
#define TMU_PORT(p)			(0x2000 * (p))

#define TMU_QUEUES			8
#define TMU_QUEUE(p, q)			(TMU_PORT(p) + 0x100000 + 0x20 * (q))
#define TMU_QUEUE_CFG0			0x00
#define  TMU_QUEUE_DROP_TYPE		GENMASK(1, 0)
#define   TMU_QUEUE_MIX_TAIL_DROP	0
#define   TMU_QUEUE_TAIL_DROP		1
#define   TMU_QUEUE_WRED		2
/* packets: the tail drop limit, and where WRED starts dropping */
#define  TMU_QUEUE_MAX			GENMASK(18, 8)
#define  TMU_QUEUE_MIN			GENMASK(30, 20)
#define  TMU_QUEUE_MAX_DEFAULT		0x11f
/* WRED drop probability of the 8 stages between MIN and MAX, 5 bits each */
#define TMU_QUEUE_CFG1			0x04	/* stages 0-5 */
#define TMU_QUEUE_CFG2			0x08	/* stages 6-7 */
#define  TMU_WRED_STAGES		8
#define  TMU_WRED_STAGES_CFG1		6
#define  TMU_WRED_PROB_BITS		5
#define TMU_QUEUE_STS0			0x0c
#define TMU_QUEUE_STS1			0x10
#define TMU_QUEUE_STS2			0x14
#define TMU_QUEUE_CFG3			0x18

#define TMU_SCHEDS			2
#define TMU_SCHED(p, s)			(TMU_PORT(p) + 0x101000 + 0x40 * (s))
#define TMU_SCH_CTRL			0x00
#define  TMU_SCH_PQ			0
#define  TMU_SCH_DWRR			2
#define TMU_SCH_Q_WEIGHT(q)		(0x10 + 4 * (q))
#define TMU_SCH_QUEUE_ALLOC0		0x30
#define TMU_SCH_QUEUE_ALLOC1		0x34
#define TMU_SCH_BIT_RATE		0x38
#define TMU_SCH0_POS			0x3c

#define TMU_SHAPERS			6
#define TMU_SHAPER(p, s)		(TMU_PORT(p) + 0x101080 + 0x20 * (s))
#define TMU_SHP_CTRL			0x00
#define  TMU_SHP_EN			BIT(0)
#define  TMU_SHP_CLK_DIV		GENMASK(31, 1)
/* credit added per tick, bytes in 8.12 fixed point */
#define TMU_SHP_WEIGHT			0x04
#define  TMU_SHP_WEIGHT_MAX		GENMASK(19, 0)
/* bytes, multiple of 1024 */
#define TMU_SHP_MAX_CREDIT		0x08
#define  TMU_SHP_MAX_CREDIT_BYTES	GENMASK(31, 10)
#define TMU_SHP_CTRL2			0x0c
#define  TMU_SHP_POS			GENMASK(5, 1)
#define TMU_SHP_MIN_CREDIT		0x10
#define TMU_SHP_CLK_DIV_MAX		15
/* the shaper of the whole port */
#define TMU_PORT_SHAPER			0

#define TMU_TDQ(p)			(TMU_PORT(p) + 0x101140)
#define TMU_TDQ_IFG			0x00
#define TMU_TDQ_CTRL			0x04
#define  TMU_TDQ_ALLOW_CFG		BIT(4)

#endif /* __SF_DPNS_TMU_H__ */
