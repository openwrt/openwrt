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

/*
 * Both schedulers are strict priority, a higher input winning. Each
 * TMU_SCH_QUEUE_ALLOC byte is the queue on one input (8 = none); input 0 of
 * scheduler 1 is scheduler 0. Reset: queues 0-3 on scheduler 0, queues 4-7
 * above it on scheduler 1, so the queue number is the priority.
 */
static void dpns_tmu_sched_reset(struct dpns_priv *priv, unsigned int p)
{
	unsigned int i, q;

	for (i = 0; i < TMU_SCHEDS; i++) {
		u32 base = TMU_SCHED(p, i);

		dpns_w32(priv, base + TMU_SCH_CTRL, TMU_SCH_PQ);
		for (q = 0; q < TMU_QUEUES; q++)
			dpns_w32(priv, base + TMU_SCH_Q_WEIGHT(q), 0);
		dpns_w32(priv, base + TMU_SCH_QUEUE_ALLOC0,
			 i ? 0x06050400 : 0x03020100);
		dpns_w32(priv, base + TMU_SCH_QUEUE_ALLOC1,
			 i ? 0x08080807 : 0x08080808);
		dpns_w32(priv, base + TMU_SCH_BIT_RATE, 0);
		if (!i)
			dpns_w32(priv, base + TMU_SCH0_POS, 0);
	}
}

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

	dpns_tmu_sched_reset(priv, p);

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
	int ret;

	if (qopt->parent != TC_H_ROOT)
		return -EOPNOTSUPP;

	switch (qopt->command) {
	case TC_TBF_REPLACE:
		ret = dpns_tmu_port_rate(priv, port,
					 qopt->replace_params.rate.rate_bytes_ps,
					 qopt->replace_params.max_size);
		if (ret) {
			/* the TBF runs in software: no rate in hardware */
			dpns_tmu_port_rate(priv, port, 0, 0);
			priv->tmu_root[port] = 0;
			return ret;
		}
		priv->tmu_root[port] = qopt->handle;
		return 0;
	case TC_TBF_DESTROY:
		/* not when a new TBF has replaced this one */
		if (qopt->handle != priv->tmu_root[port])
			return 0;
		priv->tmu_root[port] = 0;
		return dpns_tmu_port_rate(priv, port, 0, 0);
	case TC_TBF_STATS:
		/* the shaper has no counters; "offloaded" if it is this TBF */
		return qopt->handle == priv->tmu_root[port] ? 0 : -EOPNOTSUPP;
	default:
		return -EOPNOTSUPP;
	}
}

/* a scheduling qdisc is offloaded at the root of a port or under its TBF */
static bool dpns_tmu_parent_ok(struct dpns_priv *priv, unsigned int port,
			       u32 parent)
{
	return parent == TC_H_ROOT ||
	       (priv->tmu_root[port] &&
		TC_H_MAJ(parent) == TC_H_MAJ(priv->tmu_root[port]));
}

/* is @handle the scheduling qdisc of @type in hardware? */
static bool dpns_tmu_sched_is(struct dpns_priv *priv, unsigned int port,
			      u32 handle, enum tc_setup_type type)
{
	return handle == priv->tmu_sched[port] &&
	       priv->tmu_sched_type[port] == type;
}

/* a scheduling qdisc that goes away, or whose change was refused */
static void dpns_tmu_sched_clear(struct dpns_priv *priv, unsigned int port,
				 u32 handle, enum tc_setup_type type)
{
	/* the parent TBF may already be gone; a new qdisc may be there */
	if (!dpns_tmu_sched_is(priv, port, handle, type))
		return;
	dpns_tmu_sched_reset(priv, port);
	priv->tmu_sched[port] = 0;
}

/*
 * PRIO at the root of a port, or under its TBF: packets of priority p (set by
 * an offloaded tc filter, 0 by default) are in queue p. All queues go on
 * scheduler 0, ordered by the band of their priority, the first band on the
 * highest input; scheduler 1 only takes scheduler 0.
 */
static int dpns_tmu_prio(struct dpns_priv *priv, unsigned int port,
			 struct tc_prio_qopt_offload *qopt)
{
	u32 base = TMU_SCHED(port, 0), alloc[2] = {};
	const u8 *map = qopt->replace_params.priomap;
	unsigned int in = 0, q;
	int band;

	switch (qopt->command) {
	case TC_PRIO_REPLACE:
		break;
	case TC_PRIO_DESTROY:
		dpns_tmu_sched_clear(priv, port, qopt->handle, TC_SETUP_QDISC_PRIO);
		return 0;
	case TC_PRIO_STATS:
		/* no counters; "offloaded" if it is this qdisc */
		return dpns_tmu_sched_is(priv, port, qopt->handle,
					 TC_SETUP_QDISC_PRIO) ? 0 : -EOPNOTSUPP;
	default:
		return -EOPNOTSUPP;
	}

	if (!dpns_tmu_parent_ok(priv, port, qopt->parent))
		return -EOPNOTSUPP;

	/* the last band on input 0, the first one on the last input */
	for (band = qopt->replace_params.bands - 1; band >= 0; band--)
		for (q = 0; q < TMU_QUEUES; q++)
			if (map[q] == band) {
				alloc[in / 4] |= q << (8 * (in % 4));
				in++;
			}
	/* priorities beyond the bands of the qdisc are not possible */
	if (in != TMU_QUEUES)
		return -EINVAL;

	dpns_tmu_sched_reset(priv, port);
	dpns_w32(priv, base + TMU_SCH_QUEUE_ALLOC0, alloc[0]);
	dpns_w32(priv, base + TMU_SCH_QUEUE_ALLOC1, alloc[1]);
	base = TMU_SCHED(port, 1);
	dpns_w32(priv, base + TMU_SCH_QUEUE_ALLOC0, 0x08080800);
	dpns_w32(priv, base + TMU_SCH_QUEUE_ALLOC1, 0x08080808);
	priv->tmu_sched[port] = qopt->handle;
	priv->tmu_sched_type[port] = TC_SETUP_QDISC_PRIO;
	return 0;
}

/*
 * ETS at the root of a port, or under its TBF. Strict bands go on scheduler 1
 * above scheduler 0, the first band on the highest input; the bandwidth
 * sharing bands go on scheduler 0 in DWRR mode, each queue weighted with the
 * quantum of its band. DWRR shares the bandwidth between queues, not bands,
 * so a bandwidth sharing band can hold one priority (queue) only.
 */
static int dpns_tmu_ets(struct dpns_priv *priv, unsigned int port,
			struct tc_ets_qopt_offload *qopt)
{
	struct tc_ets_qopt_offload_replace_params *p = &qopt->replace_params;
	u32 alloc0[2] = {}, alloc1[2] = {}, weight[TMU_QUEUES] = {};
	unsigned int queues[TCQ_ETS_MAX_BANDS] = {};
	unsigned int in0 = 0, in1 = 1, q;
	u32 base0 = TMU_SCHED(port, 0), base1 = TMU_SCHED(port, 1);
	int band;

	switch (qopt->command) {
	case TC_ETS_REPLACE:
		break;
	case TC_ETS_DESTROY:
		dpns_tmu_sched_clear(priv, port, qopt->handle, TC_SETUP_QDISC_ETS);
		return 0;
	case TC_ETS_STATS:
		/* no counters; "offloaded" if it is this qdisc */
		return dpns_tmu_sched_is(priv, port, qopt->handle,
					 TC_SETUP_QDISC_ETS) ? 0 : -EOPNOTSUPP;
	default:
		return -EOPNOTSUPP;
	}

	if (!dpns_tmu_parent_ok(priv, port, qopt->parent))
		return -EOPNOTSUPP;

	/* one queue per bandwidth sharing band */
	for (q = 0; q < TMU_QUEUES; q++)
		if (p->priomap[q] < p->bands && p->quanta[p->priomap[q]] &&
		    queues[p->priomap[q]]++)
			return -EOPNOTSUPP;

	/* from the last band up: sharing bands first, on scheduler 0 */
	for (band = p->bands - 1; band >= 0; band--) {
		for (q = 0; q < TMU_QUEUES; q++) {
			if (p->priomap[q] != band)
				continue;
			if (p->quanta[band]) {
				if (in1 > 1)
					return -EOPNOTSUPP;	/* not below a strict band */
				weight[in0] = p->quanta[band];
				alloc0[in0 / 4] |= q << (8 * (in0 % 4));
				in0++;
			} else {
				if (in1 == TMU_QUEUES)
					return -EOPNOTSUPP;
				alloc1[in1 / 4] |= q << (8 * (in1 % 4));
				in1++;
			}
		}
	}
	if (in0 + in1 - 1 != TMU_QUEUES)
		return -EINVAL;

	/* unused inputs: no queue */
	for (; in0 < TMU_QUEUES; in0++)
		alloc0[in0 / 4] |= 8 << (8 * (in0 % 4));
	for (; in1 < TMU_QUEUES; in1++)
		alloc1[in1 / 4] |= 8 << (8 * (in1 % 4));

	/* the weights are per scheduler input, like the queue allocation */
	dpns_w32(priv, base0 + TMU_SCH_CTRL, TMU_SCH_DWRR);
	for (q = 0; q < TMU_QUEUES; q++)
		dpns_w32(priv, base0 + TMU_SCH_Q_WEIGHT(q), weight[q]);
	dpns_w32(priv, base0 + TMU_SCH_QUEUE_ALLOC0, alloc0[0]);
	dpns_w32(priv, base0 + TMU_SCH_QUEUE_ALLOC1, alloc0[1]);
	/* input 0 of scheduler 1 is scheduler 0 */
	dpns_w32(priv, base1 + TMU_SCH_CTRL, TMU_SCH_PQ);
	dpns_w32(priv, base1 + TMU_SCH_QUEUE_ALLOC0, alloc1[0]);
	dpns_w32(priv, base1 + TMU_SCH_QUEUE_ALLOC1, alloc1[1]);
	priv->tmu_sched[port] = qopt->handle;
	priv->tmu_sched_type[port] = TC_SETUP_QDISC_ETS;
	return 0;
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
	case TC_SETUP_QDISC_PRIO:
		return dpns_tmu_prio(priv, port, type_data);
	case TC_SETUP_QDISC_ETS:
		return dpns_tmu_ets(priv, port, type_data);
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
