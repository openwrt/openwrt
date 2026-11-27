// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS traffic manager (TMU) initialization.
 *
 * Every egress port has 8 queues, 2 schedulers and 6 shapers. They are reset
 * to a single strict priority scheduler over all queues with tail drop and
 * no shaping, so that the TMU passes all traffic at line rate.
 */
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/math64.h>
#include <net/pkt_cls.h>
#include <net/pkt_sched.h>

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

/* shape what leaves @port to @rate bytes per second, 0 = no limit */
static int dpns_tmu_port_rate(struct dpns_priv *priv, unsigned int port,
			      u64 rate, u32 burst)
{
	u32 base = TMU_SHAPER(port, TMU_PORT_SHAPER);
	u64 clk = clk_get_rate(priv->clk), weight = 0;
	int div;

	if (!rate) {
		dpns_w32(priv, base + TMU_SHP_CTRL, 0);
		dpns_w32(priv, TMU_TDQ(port) + TMU_TDQ_IFG, TMU_TDQ_IFG_BYTES);
		return 0;
	}

	/*
	 * The shaper adds weight / 4096 bytes of credit every 2^(div + 1)
	 * cycles: the largest divider whose weight fits is the most precise.
	 */
	for (div = TMU_SHP_CLK_DIV_MAX; div >= 0; div--) {
		weight = div64_u64(rate << (div + 13), clk);
		if (weight <= TMU_SHP_WEIGHT_MAX)
			break;
	}
	if (div < 0 || !weight)
		return -ERANGE;

	/* the maximum is a multiple of 1 KiB: no overflow when rounding up */
	burst = round_up(clamp(burst, 2048U, (u32)TMU_SHP_MAX_CREDIT_BYTES), 1024);
	dpns_w32(priv, base + TMU_SHP_CTRL, 0);
	dpns_w32(priv, base + TMU_SHP_WEIGHT, weight);
	dpns_w32(priv, base + TMU_SHP_MAX_CREDIT, burst & TMU_SHP_MAX_CREDIT_BYTES);
	/* rates of qdiscs count the frame, without preamble, IFG and FCS */
	dpns_w32(priv, TMU_TDQ(port) + TMU_TDQ_IFG, 0);
	dpns_w32(priv, base + TMU_SHP_CTRL,
		 TMU_SHP_EN | FIELD_PREP(TMU_SHP_CLK_DIV, div));
	return 0;
}

/* a TBF at the root of a port: the port shaper */
static int dpns_tmu_tbf(struct dpns_priv *priv, unsigned int port,
			struct tc_tbf_qopt_offload *qopt)
{
	if (qopt->parent != TC_H_ROOT)
		return -EOPNOTSUPP;

	switch (qopt->command) {
	case TC_TBF_REPLACE:
		return dpns_tmu_port_rate(priv, port,
					  qopt->replace_params.rate.rate_bytes_ps,
					  qopt->replace_params.max_size);
	case TC_TBF_DESTROY:
		return dpns_tmu_port_rate(priv, port, 0, 0);
	case TC_TBF_STATS:
		/* the shaper has no counters; "offloaded" if it is this TBF */
		return qopt->handle == priv->tmu_root[port] ? 0 : -EOPNOTSUPP;
	default:
		return -EOPNOTSUPP;
	}
}

/* qdisc offload for the Ethernet ports, called by their driver with RTNL */
int dpns_tmu_setup_tc(void *npu, struct net_device *dev,
		      enum tc_setup_type type, void *type_data)
{
	struct dpns_priv *priv = npu;
	int port = dpns_port_id(dev);

	if (port < 0)
		return -EOPNOTSUPP;

	switch (type) {
	case TC_SETUP_QDISC_TBF:
		return dpns_tmu_tbf(priv, port, type_data);
	default:
		return -EOPNOTSUPP;
	}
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
