// SPDX-License-Identifier: GPL-2.0-or-later OR MIT
/*
 * PPE boot-time configuration for IPQ807x: buffers, queues, scheduler,
 * queues towards the CPU, per-port defaults, port isolation.
 * The tables and most of the register sequences are carried over from
 * qca_ppe_scheduler.c and qca_ppe_main.c.
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/errno.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/mutex.h>
#include <linux/random.h>
#include <linux/regmap.h>
#include <linux/types.h>

#include "edma_regs.h"
#include "ppe.h"
#include "ppe_regs.h"

struct psch_tdm_entry {
	u8 en_port;
	u8 de_port;
};

struct bm_tdm_entry {
	u8 port;
	u8 dir;
};

enum psch_tdm_port {
	TDM_PORT_CPU = 0,
	TDM_PORT_PHY_1,
	TDM_PORT_PHY_2,
	TDM_PORT_PHY_3,
	TDM_PORT_PHY_4,
	TDM_PORT_FAB_0,
	TDM_PORT_FAB_1,
	TDM_PORT_PHY_7,
};

enum bm_tdm_dir {
	TDM_DIR_INGRESS = 0,
	TDM_DIR_EGRESS,
};

/*
 * HPPE (IPQ807x) port scheduler TDM -- 50 entries
 * Source: ssdk_hppe.c port_schedulerTDM_PORT_CPU_tbl[]
 */
static const struct psch_tdm_entry hppe_psch_tdm[] = {
	{ TDM_PORT_FAB_1, TDM_PORT_CPU },
	{ TDM_PORT_PHY_4, TDM_PORT_FAB_0 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_CPU },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_7 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_0 },
	{ TDM_PORT_PHY_7, TDM_PORT_FAB_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_CPU },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_1 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_0 },
	{ TDM_PORT_PHY_1, TDM_PORT_CPU },
	{ TDM_PORT_FAB_0, TDM_PORT_FAB_1 },
	{ TDM_PORT_CPU, TDM_PORT_PHY_2 },
	{ TDM_PORT_FAB_1, TDM_PORT_FAB_0 },
	{ TDM_PORT_PHY_2, TDM_PORT_CPU },
	{ TDM_PORT_FAB_0, TDM_PORT_FAB_1 },
	{ TDM_PORT_CPU, TDM_PORT_PHY_7 },
	{ TDM_PORT_FAB_1, TDM_PORT_CPU },
	{ TDM_PORT_PHY_7, TDM_PORT_FAB_0 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_PHY_3 },
	{ TDM_PORT_FAB_1, TDM_PORT_CPU },
	{ TDM_PORT_PHY_3, TDM_PORT_FAB_0 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_CPU },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_4 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_0 },
	{ TDM_PORT_PHY_4, TDM_PORT_FAB_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_CPU },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_7 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_0 },
	{ TDM_PORT_PHY_7, TDM_PORT_CPU },
	{ TDM_PORT_FAB_0, TDM_PORT_FAB_1 },
	{ TDM_PORT_CPU, TDM_PORT_PHY_1 },
	{ TDM_PORT_FAB_1, TDM_PORT_FAB_0 },
	{ TDM_PORT_PHY_1, TDM_PORT_CPU },
	{ TDM_PORT_FAB_0, TDM_PORT_FAB_1 },
	{ TDM_PORT_CPU, TDM_PORT_PHY_2 },
	{ TDM_PORT_FAB_1, TDM_PORT_CPU },
	{ TDM_PORT_PHY_2, TDM_PORT_FAB_0 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_PHY_7 },
	{ TDM_PORT_FAB_1, TDM_PORT_CPU },
	{ TDM_PORT_PHY_7, TDM_PORT_FAB_0 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_PHY_3 },
	{ TDM_PORT_FAB_1, TDM_PORT_CPU },
	{ TDM_PORT_PHY_3, TDM_PORT_FAB_0 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_PHY_4 },
};

/*
 * HPPE buffer manager TDM -- 96 entries
 * Source: ssdk_hppe.c port_tdmTDM_PORT_CPU_tbl[]
 */
static const struct bm_tdm_entry hppe_bm_tdm[] = {
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_3, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_2, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_4, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_4, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_1, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_3, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_2, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
};

const struct psch_tdm_data hppe_psch_tdm_data = {
	.entries = hppe_psch_tdm,
	.num = ARRAY_SIZE(hppe_psch_tdm),
};

const struct bm_tdm_data hppe_bm_tdm_data = {
	.entries = hppe_bm_tdm,
	.num = ARRAY_SIZE(hppe_bm_tdm),
};

static void ppe_config_tdm(struct ppe_device *ppe_dev)
{
	const struct ppe_soc_data *data = ppe_dev->soc;
	const struct psch_tdm_entry *psch;
	const struct bm_tdm_entry *bm;
	int psch_num, bm_num;
	u8 prev_de_port;
	int i;

	psch = data->psch_tdm->entries;
	psch_num = data->psch_tdm->num;

	bm = data->bm_tdm->entries;
	bm_num = data->bm_tdm->num;

	/*
	 * The port scheduler TDM is circular with the bitmap
	 * composed of the
	 * NOT (dequeue port (de_port) OR the previous dequeue port)
	 * Each bit correspond to a port from 0 to 7.
	 *
	 * For the first element, we refer to the last dequeue port
	 * (since it's circular).
	 *
	 * Taking an example for the first element:
	 * We dequeue port 6 and the last element dequeue port 3
	 * So the bitmap will be ~(BIT(6) | BIT(3)) = 0xb7
	 *
	 * Example for the second element:
	 * We dequeque port 0 and previously we dequeued port 6
	 * So the bitmap will be ~(BIT(0) | BIT(6)) = 0xbe
	 */
	prev_de_port = psch[psch_num - 1].de_port;
	for (i = 0; i < psch_num; i++) {
		u8 bmp = ~(BIT(prev_de_port) | BIT(psch[i].de_port));

		regmap_write(ppe_dev->regmap, PPE_TM_PSCH_TDM(i),
			     FIELD_PREP(PPE_PSCH_ENS_PORT_BMP, bmp) |
			     FIELD_PREP(PPE_PSCH_ENS_PORT, psch[i].en_port) |
			     FIELD_PREP(PPE_PSCH_DES_PORT, psch[i].de_port));

		prev_de_port = psch[i].de_port;
	}

	regmap_write(ppe_dev->regmap, PPE_TM_TDM_DEPTH,
		     FIELD_PREP(PPE_TM_TDM_DEPTH_MASK, psch_num));

	for (i = 0; i < bm_num; i++)
		regmap_write(ppe_dev->regmap, PPE_PRX_TDM_CFG(i),
			     FIELD_PREP(PPE_TDM_PORT_NUM, bm[i].port) |
			     FIELD_PREP(PPE_TDM_DIR, bm[i].dir) |
			     PPE_TDM_VALID);

	regmap_write(ppe_dev->regmap, PPE_PRX_TDM_CTRL,
		     FIELD_PREP(PPE_TDM_DEPTH, bm_num) |
		     PPE_TDM_EN);
}

/*
 * The buffer manager counts the buffers every source of frames holds in the
 * PPE and, when one holds too many, holds that source back (flow control).
 *
 * What the host sends is counted on one of eight sources on the CPU side:
 * the one with the number of the flow control group of the TX ring it came
 * through. The driver puts the TX rings of a port into the group with the
 * port's number (edma_host_rings_start()), so each port has a source of its
 * own. When a port cannot send, because its link partner sends pause frames
 * or because more is sent to it than its line carries, its source fills up
 * and the hardware stops taking packets from that port's TX rings: the
 * packets wait in the port's TX queues, where Linux sees them, and the other
 * ports go on. With all TX rings in one group, as qca_ppe has them, one port
 * that cannot send stops every port; with flow control off for the CPU side
 * the PPE drops what does not fit without the host knowing.
 *
 * The physical ports get flow control when their link comes up with pause
 * frames negotiated, the internal port has it always.
 */
static void ppe_config_bm(struct ppe_device *ppe_dev)
{
	const struct ppe_soc_data *d = ppe_dev->soc;
	int i;

	for (i = 0; i < PPE_BM_PORTS; i++) {
		bool fc_en = i < PPE_BM_PHY_START || i > d->bm_phy_end;

		regmap_write(ppe_dev->regmap, PPE_BM_FC_MODE(i),
			     fc_en ? PPE_BM_FC_EN : 0);
		regmap_write(ppe_dev->regmap, PPE_BM_GROUP_ID(i), 0);
	}

	regmap_write(ppe_dev->regmap, PPE_BM_SHARED_GRP(0),
		     FIELD_PREP(PPE_BM_SHARED_LIMIT, d->bm_group_buf));

	for (i = 0; i < PPE_BM_PORTS; i++) {
		u32 w0, w1;
		u16 react;

		if (i < PPE_BM_PHY_START)
			react = 100;
		else if (i >= d->bm_internal_start)
			react = 40;
		else
			react = 128;

		w0 = FIELD_PREP(PPE_BM_REACT_LIMIT, react) |
		     FIELD_PREP(PPE_BM_RESUME_OFF, 36) |
		     FIELD_PREP(PPE_BM_CEILING_LO, d->bm_ceiling & 0x7);
		w1 = FIELD_PREP(PPE_BM_CEILING_HI, d->bm_ceiling >> 3) |
		     FIELD_PREP(PPE_BM_WEIGHT, 4) |
		     PPE_BM_DYNAMIC;

		regmap_write(ppe_dev->regmap, PPE_BM_PORT_FC_W0(i), w0);
		regmap_write(ppe_dev->regmap, PPE_BM_PORT_FC_W1(i), w1);
	}
}

static void ppe_qm_map_set(struct ppe_device *ppe_dev, u32 index,
			   u8 queue_base, u8 profile)
{
	regmap_write(ppe_dev->regmap, PPE_QM_UCAST_MAP(index),
		     FIELD_PREP(PPE_QM_PROFILE_ID, profile) |
		     FIELD_PREP(PPE_QM_QUEUE_ID, queue_base));
}

static const u8 port_queue_base[PPE_NUM_PORTS] = {
	0, 144, 160, 176, 192, 208, 224, 240,
};

/* The first of a port's 16 unicast queues */
unsigned int ppe_port_ucast_queue_base(int port_id)
{
	return port_queue_base[port_id];
}

static const u8 port_l0_cdrr_num[PPE_NUM_PORTS] = {
	48, 16, 16, 16, 16, 16, 16, 16,
};

static void ppe_config_qm(struct ppe_device *ppe_dev)
{
	const struct ppe_soc_data *d = ppe_dev->soc;
	int i, pri;

	/*
	 * qca_ppe and qca-ssdk start service codes 3 and 4 at queue 128, which
	 * is a firmware's. Nothing takes frames out of that queue while no
	 * firmware runs: frames put there on purpose never reached the host
	 * and stayed in the PPE. They start at the host's first queue instead.
	 */
	ppe_qm_map_set(ppe_dev, QM_SERVICE_CODE_OFFSET + 2, 8, 0);
	ppe_qm_map_set(ppe_dev, QM_SERVICE_CODE_OFFSET + 3,
		       d->edma_host_queue_base, 0);
	ppe_qm_map_set(ppe_dev, QM_SERVICE_CODE_OFFSET + 4,
		       d->edma_host_queue_base, 0);
	ppe_qm_map_set(ppe_dev, QM_SERVICE_CODE_OFFSET + 5, 0, 0);
	ppe_qm_map_set(ppe_dev, QM_SERVICE_CODE_OFFSET + 6, 8, 0);
	ppe_qm_map_set(ppe_dev, QM_SERVICE_CODE_OFFSET + 7, 240, 0);

	/*
	 * Packets for the CPU port start at the host's first queue; the hash
	 * below adds the rest.
	 */
	for (i = 0; i < PPE_NUM_PORTS; i++)
		ppe_qm_map_set(ppe_dev, QM_VP_PORT_OFFSET + i,
			       i == QCA_PPE_CPU_PORT ?
			       d->edma_host_queue_base : port_queue_base[i],
			       i);

	for (i = 0; i < PPE_NUM_PORTS; i++) {
		u8 max_pri = port_l0_cdrr_num[i];
		u8 profile;

		if (max_pri > 16)
			max_pri = 1;

		for (pri = 0; pri < 16; pri++) {
			u8 cls = (pri >= max_pri) ? max_pri - 1 : pri;

			if (i == 0) {
				profile = 0;
				regmap_write(ppe_dev->regmap,
					     PPE_QM_UCAST_PRI_MAP(profile * 16 +
								  pri),
					     FIELD_PREP(PPE_QM_PRI_CLASS, cls));
				profile = 15;
				regmap_write(ppe_dev->regmap,
					     PPE_QM_UCAST_PRI_MAP(profile * 16 +
								  pri),
					     FIELD_PREP(PPE_QM_PRI_CLASS, cls));
			} else {
				regmap_write(ppe_dev->regmap,
					     PPE_QM_UCAST_PRI_MAP(i * 16 + pri),
					     FIELD_PREP(PPE_QM_PRI_CLASS, cls));
			}
		}
	}

	for (i = 0; i < 256; i++) {
		regmap_write(ppe_dev->regmap,
			     PPE_QM_UCAST_HASH_MAP(15 * 256 + i), 0);
		regmap_write(ppe_dev->regmap,
			     PPE_QM_UCAST_HASH_MAP(14 * 256 + i), 0);
	}

	/*
	 * The CPU port's profile: each of the 256 hash values picks one of the
	 * host's queues, in turn, so that flows are spread evenly over as
	 * many queues as CPUs take packets.
	 */
	for (i = 0; i < 256; i++)
		regmap_write(ppe_dev->regmap, PPE_QM_UCAST_HASH_MAP(i),
			     FIELD_PREP(PPE_QM_HASH_CLASS,
					i % ppe_dev->num_rx_groups));

	/*
	 * Packets sent to the CPU for a reason of their own are looked up by
	 * that reason, not by the CPU port. Every reason starts at the
	 * host's first queue as well; qca_ppe wrote entry 101 only and left
	 * the others at their reset value, queue 0.
	 */
	for (i = 0; i < PPE_MAX_CPU_CODES; i++)
		ppe_qm_map_set(ppe_dev, QM_CPU_CODE_OFFSET + i,
			       d->edma_host_queue_base, 0);

	for (i = 0; i < PPE_MAX_SERVICE_CODES; i++) {
		u32 idx = QM_SERVICE_CODE_OFFSET + (1 << 8) + i;

		if (i == 2 || i == 6)
			ppe_qm_map_set(ppe_dev, idx, 8, 0);
		else if (i == 3 || i == 4)
			ppe_qm_map_set(ppe_dev, idx, d->edma_host_queue_base,
				       0);
		else
			ppe_qm_map_set(ppe_dev, idx, 4, 0);
	}

	for (i = 0; i < PPE_MAX_CPU_CODES; i++)
		ppe_qm_map_set(ppe_dev, QM_CPU_CODE_OFFSET + (1 << 8) + i, 4,
			       0);

	for (i = 0; i < PPE_NUM_PORTS; i++)
		ppe_qm_map_set(ppe_dev, QM_VP_PORT_OFFSET + (1 << 8) + i,
			       port_queue_base[i], i);

	for (i = PPE_NUM_PORTS; i < PPE_MAX_VPORT; i++)
		ppe_qm_map_set(ppe_dev, QM_VP_PORT_OFFSET + (1 << 8) + i, 4, 0);

	for (i = 0; i < PPE_L0_UCAST_QUEUES; i++) {
		regmap_write(ppe_dev->regmap, PPE_QM_AC_UNI_W0(i),
			     PPE_AC_EN |
			     PPE_AC_SHARED_DYNAMIC |
			     FIELD_PREP(PPE_AC_SHARED_WEIGHT, 4) |
			     FIELD_PREP(PPE_AC_SHARED_CEILING, d->qm_ceiling));
		regmap_write(ppe_dev->regmap, PPE_QM_AC_UNI_W1(i), 0);
		regmap_write(ppe_dev->regmap, PPE_QM_AC_UNI_W2(i), 0);
		regmap_write(ppe_dev->regmap, PPE_QM_AC_UNI_W3(i),
			     FIELD_PREP(PPE_AC_GRN_RESUME_OFF, 36));
	}

	for (i = 0; i < PPE_L0_QUEUES - PPE_L0_UCAST_QUEUES; i++) {
		regmap_write(ppe_dev->regmap, PPE_QM_AC_MUL_W0(i),
			     PPE_AC_MUL_EN |
			     FIELD_PREP(PPE_AC_MUL_CEILING, d->qm_ceiling) |
			     FIELD_PREP(PPE_AC_MUL_GRN_MAX_LO,
					d->qm_green_max & 0x1f));
		regmap_write(ppe_dev->regmap, PPE_QM_AC_MUL_W1(i),
			     FIELD_PREP(PPE_AC_MUL_GRN_MAX_HI,
					d->qm_green_max >> 5));
		regmap_write(ppe_dev->regmap, PPE_QM_AC_MUL_W2(i),
			     FIELD_PREP(PPE_AC_MUL_GRN_RESUME_HI, 36));
	}

	regmap_write(ppe_dev->regmap, PPE_QM_AC_GRP_W0(0), 0);
	regmap_write(ppe_dev->regmap, PPE_QM_AC_GRP_W1(0),
		     FIELD_PREP(PPE_AC_GRP_LIMIT, d->qm_total_buf));
	regmap_write(ppe_dev->regmap, PPE_QM_AC_GRP_W2(0), 0);

	regmap_update_bits(ppe_dev->regmap, PPE_EG_BRIDGE_CONFIG,
			   PPE_EG_QUEUE_CNT_EN, PPE_EG_QUEUE_CNT_EN);
}

struct l1_cfg {
	u8 index;
	u8 port;
	u8 pri;
	u8 drr;
};

static const struct l1_cfg l1_cfg[] = {
	{  0, 0, 0,  0 },
	{  1, 0, 0,  0 },
	{ 36, 1, 0,  8 },
	{ 37, 1, 1,  9 },
	{ 40, 2, 0, 12 },
	{ 41, 2, 1, 13 },
	{ 44, 3, 0, 16 },
	{ 45, 3, 1, 17 },
	{ 48, 4, 0, 20 },
	{ 49, 4, 1, 21 },
	{ 52, 5, 0, 24 },
	{ 53, 5, 1, 25 },
	{ 56, 6, 0, 28 },
	{ 57, 6, 1, 29 },
	{ 60, 7, 0, 32 },
	{ 61, 7, 1, 33 },
};

/*
 * The host's queues in the scheduler. Each one hangs alone under a scheduler
 * node of its own, at priority 0, with a round-robin node of its own: at this
 * level no two of them share a round-robin node. The scheduler nodes all hang
 * under the CPU port at priority 0, where they take turns with each other
 * and with scheduler node 0, which holds the queues the host does not use.
 * The hardware has one round-robin node for a priority of a port, so equal
 * priority means sharing that one.
 */
#define PPE_HOST_L0_SP_BASE	1
#define PPE_HOST_L0_DRR_BASE	4

static void ppe_config_scheduler_l1(struct ppe_device *ppe_dev)
{
	int i;

	for (i = 0; i < ppe_dev->num_rx_groups; i++) {
		int sp = PPE_HOST_L0_SP_BASE + i;

		regmap_write(ppe_dev->regmap, PPE_TM_L1_FLOW_MAP(sp),
			     FIELD_PREP(PPE_L1_SP_ID, QCA_PPE_CPU_PORT) |
			     FIELD_PREP(PPE_L1_C_PRI, 0) |
			     FIELD_PREP(PPE_L1_E_PRI, 0) |
			     FIELD_PREP(PPE_L1_C_DRR_WT, 1) |
			     FIELD_PREP(PPE_L1_E_DRR_WT, 1));
		regmap_write(ppe_dev->regmap, PPE_TM_L1_PORT_MAP(sp),
			     FIELD_PREP(PPE_L1_PORT_NUM, QCA_PPE_CPU_PORT));
	}

	for (i = 0; i < ARRAY_SIZE(l1_cfg); i++) {
		const struct l1_cfg *c = &l1_cfg[i];
		u32 sp_idx;

		regmap_write(ppe_dev->regmap, PPE_TM_L1_FLOW_MAP(c->index),
			     FIELD_PREP(PPE_L1_SP_ID, c->port) |
			     FIELD_PREP(PPE_L1_C_PRI, c->pri) |
			     FIELD_PREP(PPE_L1_E_PRI, c->pri) |
			     FIELD_PREP(PPE_L1_C_DRR_WT, 1) |
			     FIELD_PREP(PPE_L1_E_DRR_WT, 1));

		sp_idx = c->port * 8 + c->pri;
		regmap_write(ppe_dev->regmap, PPE_TM_L1_C_SP(sp_idx),
			     FIELD_PREP(PPE_L1_SP_DRR_ID, c->drr));

		regmap_write(ppe_dev->regmap, PPE_TM_L1_E_SP(sp_idx),
			     FIELD_PREP(PPE_L1_SP_DRR_ID, c->drr));

		regmap_write(ppe_dev->regmap, PPE_TM_L1_PORT_MAP(c->index),
			     FIELD_PREP(PPE_L1_PORT_NUM, c->port));
	}
}

struct l0_cfg {
	u16 queue;
	u8 port;
	u8 sp;
	u8 cpri;
	u8 cdrr;
	u8 epri;
	u8 edrr;
};

/* A queue of the CPU port in the first scheduler level */
struct l0_port0_cfg {
	u16 queue;
	u8 cpri;
	u8 cdrr;
	u8 epri;
	u8 edrr;
};

static const struct l0_port0_cfg l0_port0[] = {
	{   0, 0, 0, 0, 0 }, {   4, 0, 0, 0, 0 },
	{   8, 0, 0, 0, 0 }, { 256, 0, 0, 0, 0 },
	{ 260, 0, 0, 0, 0 },
	{   1, 1, 1, 1, 1 }, {   5, 1, 1, 1, 1 },
	{   9, 1, 1, 1, 1 }, { 257, 1, 1, 1, 1 },
	{ 261, 1, 1, 1, 1 },
	{   2, 2, 2, 2, 2 }, {   6, 2, 2, 2, 2 },
	{  10, 2, 2, 2, 2 }, { 258, 2, 2, 2, 2 },
	{ 262, 2, 2, 2, 2 },
	{   3, 3, 3, 3, 3 }, {   7, 3, 3, 3, 3 },
	{  11, 3, 3, 3, 3 }, { 259, 3, 3, 3, 3 },
	{ 263, 3, 3, 3, 3 },
};

static void ppe_l0_entry_write(struct ppe_device *ppe_dev,
			       const struct l0_cfg *c)
{
	u32 sp_idx;

	regmap_write(ppe_dev->regmap, PPE_TM_L0_FLOW_MAP(c->queue),
		     FIELD_PREP(PPE_L0_SP_ID, c->sp) |
		     FIELD_PREP(PPE_L0_C_PRI, c->cpri) |
		     FIELD_PREP(PPE_L0_E_PRI, c->epri) |
		     FIELD_PREP(PPE_L0_C_DRR_WT, 1) |
		     FIELD_PREP(PPE_L0_E_DRR_WT, 1));

	sp_idx = c->sp * 8 + c->cpri;
	regmap_write(ppe_dev->regmap, PPE_TM_L0_C_SP(sp_idx),
		     FIELD_PREP(PPE_L0_SP_DRR_ID, c->cdrr));

	sp_idx = c->sp * 8 + c->epri;
	regmap_write(ppe_dev->regmap, PPE_TM_L0_E_SP(sp_idx),
		     FIELD_PREP(PPE_L0_SP_DRR_ID, c->edrr));

	regmap_write(ppe_dev->regmap, PPE_TM_L0_PORT_MAP(c->queue),
		     FIELD_PREP(PPE_L0_PORT_NUM, c->port));
}

struct port_l0_params {
	u16 ucast_base;
	u16 mcast_base;
	u8 mcast_count;
	u8 sp_base;
	u8 cdrr_base;
	u8 port;
};

static const struct port_l0_params port_l0[] = {
	{ 144, 272, 4, 36,  48, 1 },
	{ 160, 276, 4, 40,  64, 2 },
	{ 176, 280, 4, 44,  80, 3 },
	{ 192, 284, 4, 48,  96, 4 },
	{ 208, 288, 4, 52, 112, 5 },
	{ 224, 292, 4, 56, 128, 6 },
	{ 240, 296, 1, 60, 144, 7 },
};

static void ppe_config_scheduler_l0(struct ppe_device *ppe_dev)
{
	int i, j;

	for (i = 0; i < ARRAY_SIZE(l0_port0); i++) {
		struct l0_cfg c = {
			.queue = l0_port0[i].queue,
			.port = QCA_PPE_CPU_PORT,
			.sp = 0,
			.cpri = l0_port0[i].cpri,
			.cdrr = l0_port0[i].cdrr,
			.epri = l0_port0[i].epri,
			.edrr = l0_port0[i].edrr,
		};

		ppe_l0_entry_write(ppe_dev, &c);
	}

	for (i = 0; i < ppe_dev->num_rx_groups; i++) {
		struct l0_cfg c = {
			.queue = ppe_dev->soc->edma_host_queue_base + i,
			.port = QCA_PPE_CPU_PORT,
			.sp = PPE_HOST_L0_SP_BASE + i,
			.cdrr = PPE_HOST_L0_DRR_BASE + i,
			.edrr = PPE_HOST_L0_DRR_BASE + i,
		};

		ppe_l0_entry_write(ppe_dev, &c);
	}

	for (i = 0; i < ARRAY_SIZE(port_l0); i++) {
		const struct port_l0_params *p = &port_l0[i];
		u8 counts[] = { PPE_PORT_UCAST_QUEUES, p->mcast_count };
		u16 bases[] = { p->ucast_base, p->mcast_base };
		int k;

		/*
		 * Multicast queues take the port's top unicast slots, not
		 * 0..mcast_count-1: sharing a slot puts two queues on one DRR
		 * node, whose credit rotation can latch and freeze both until
		 * the node is rebuilt. The top slots idle unless skb->priority
		 * selects them, at the cost of sitting on the port's second SP,
		 * which puts flooding above best-effort unicast.
		 */
		for (k = 0; k < 2; k++) {
			for (j = 0; j < counts[k]; j++) {
				int slot = k ? PPE_PORT_UCAST_QUEUES -
					       counts[k] + j : j;
				struct l0_cfg c = {
					.queue = bases[k] + j,
					.port = p->port,
					.sp = p->sp_base +
					      slot / PPE_MAX_SP_PRI,
					.cpri = slot % PPE_MAX_SP_PRI,
					.cdrr = p->cdrr_base + slot,
					.epri = slot % PPE_MAX_SP_PRI,
					.edrr = p->cdrr_base + slot,
				};

				ppe_l0_entry_write(ppe_dev, &c);
			}
		}
	}
}

/*
 * Which PPE queues belong to an EDMA RX ring. The PPE keeps one row per ring:
 * a bitmap with one bit per queue, 300 bits in ten words.
 */
struct ring_queues {
	u8 ring;
	u16 first_queue;
	u8 num_queues;
};

/*
 * Rings 0 to 3 as qca-ssdk sets them up on IPQ807x (ssdk_hppe.c, "queue--edma
 * ring mapping"). The host does not use these rings.
 */
static const struct ring_queues hppe_ring_queues[] = {
	{ 0,   0,  4 },
	{ 3,   4,  4 },
	{ 1,   8,  4 },
	{ 2, 128, 16 },
};

/*
 * Write one row of the ring-to-queue table. The ten words go out in one
 * piece, word 0 first: the hardware takes a row only when its last word is
 * written, and a word written on its own afterwards is lost. qca_ppe wrote
 * word 4 of ring 2's row on its own, after the row, so that row stayed empty.
 */
static void ppe_ring_map_row_write(struct ppe_device *ppe_dev, int ring,
				   int first_queue, int num_queues)
{
	u32 row[PPE_RING_Q_MAP_WORDS] = {};
	int queue;

	for (queue = first_queue; queue < first_queue + num_queues; queue++)
		row[queue / 32] |= BIT(queue % 32);

	regmap_bulk_write(ppe_dev->regmap, PPE_TM_RING_Q_MAP(ring), row,
			  ARRAY_SIZE(row));
}

static void ppe_config_ring_map(struct ppe_device *ppe_dev)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(hppe_ring_queues); i++)
		ppe_ring_map_row_write(ppe_dev, hppe_ring_queues[i].ring,
				       hppe_ring_queues[i].first_queue,
				       hppe_ring_queues[i].num_queues);

	/*
	 * The host's RX rings, the highest numbered ones, take one of the
	 * host's queues each; the last one also takes the queues that are
	 * left over in the host's entry of the EDMA queue to ring table. The
	 * same mapping edma_qid2rid_write_host() writes there. qca-ssdk does
	 * not write these rows.
	 */
	for (i = 0; i < ppe_dev->num_rx_groups; i++) {
		int ring = ppe_dev->soc->edma_num_rxdesc_rings -
			   ppe_dev->num_rx_groups + i;
		int num = i < ppe_dev->num_rx_groups - 1 ? 1 :
			  EDMA_QID2RID_QUEUES_PER_ENTRY - i;

		ppe_ring_map_row_write(ppe_dev, ring,
				       ppe_dev->soc->edma_host_queue_base + i,
				       num);
	}
}

/*
 * A packet's priority can come from several places. Tell every port which
 * place wins: flow 4, preheader 3, ACL 2, DSCP 1, PCP 0, all in group 0, the
 * values qca-ssdk uses (ssdk_hppe.c, "qos precedence").
 *
 * On IPQ807x these fields are in a register of their own for each port.
 * qca_ppe wrote them, in the bit layout IPQ60xx uses, to an address that on
 * IPQ807x is a table of drop counters, so they never took effect there.
 * IPQ60xx keeps these fields in the second word of its frame size table
 * instead; that has to be added together with IPQ60xx.
 */
static void ppe_config_qos(struct ppe_device *ppe_dev)
{
	u32 qos_bits;
	int i;

	qos_bits = FIELD_PREP(PPE_PORT_QOS_PREHEADER_PREC, 3) |
		   FIELD_PREP(PPE_PORT_QOS_DSCP_PREC, 1) |
		   FIELD_PREP(PPE_PORT_QOS_FLOW_PREC, 4) |
		   FIELD_PREP(PPE_PORT_QOS_ACL_PREC, 2);

	for (i = 0; i < PPE_NUM_PORTS; i++)
		regmap_update_bits(ppe_dev->regmap, PPE_PORT_QOS_CTRL(i),
				   PPE_PORT_QOS_PCP_GRP |
				   PPE_PORT_QOS_DSCP_GRP |
				   PPE_PORT_QOS_FLOW_GRP |
				   PPE_PORT_QOS_PREHEADER_PREC |
				   PPE_PORT_QOS_PCP_PREC |
				   PPE_PORT_QOS_DSCP_PREC |
				   PPE_PORT_QOS_FLOW_PREC |
				   PPE_PORT_QOS_ACL_PREC,
				   qos_bits);
}

/*
 * How the PPE works out the hash that picks one of the host's queues for a
 * packet: from the addresses, the protocol and the ports, so that a flow
 * stays in one queue. The values are the ones the IPQ9574 driver uses;
 * qca-ssdk does not write these registers on this SoC.
 */
static void ppe_config_rss_hash(struct ppe_device *ppe_dev)
{
	static const u16 fins[PPE_RSS_HASH_FIN_ENTRIES] = {
		0x205, 0x264, 0x227, 0x245, 0x201
	};
	/*
	 * Source address, destination address, protocol, destination port,
	 * source port; an IPv6 address takes four entries.
	 */
	static const u8 mix_ipv4[PPE_RSS_HASH_MIX_IPV4_ENTRIES] = {
		0x13, 0xb, 0x13, 0xb, 0x13
	};
	static const u8 mix_ipv6[PPE_RSS_HASH_MIX_ENTRIES] = {
		0x13, 0xb, 0x13, 0xb, 0x13, 0xb, 0x13, 0xb, 0x13, 0xb, 0x13
	};
	struct regmap *regmap = ppe_dev->regmap;
	u32 seed = get_random_u32();
	int i;

	regmap_write(regmap, PPE_RSS_HASH_MASK_IPV4,
		     FIELD_PREP(PPE_RSS_HASH_MASK_VAL, 0xfff));
	regmap_write(regmap, PPE_RSS_HASH_SEED_IPV4, seed);
	for (i = 0; i < ARRAY_SIZE(mix_ipv4); i++)
		regmap_update_bits(regmap, PPE_RSS_HASH_MIX_IPV4(i),
				   PPE_RSS_HASH_MIX_VAL, mix_ipv4[i]);

	regmap_write(regmap, PPE_RSS_HASH_MASK,
		     FIELD_PREP(PPE_RSS_HASH_MASK_VAL, 0xfff));
	regmap_write(regmap, PPE_RSS_HASH_SEED, seed);
	for (i = 0; i < ARRAY_SIZE(mix_ipv6); i++)
		regmap_update_bits(regmap, PPE_RSS_HASH_MIX(i),
				   PPE_RSS_HASH_MIX_VAL, mix_ipv6[i]);

	for (i = 0; i < ARRAY_SIZE(fins); i++) {
		u32 val = FIELD_PREP(PPE_RSS_HASH_FIN_INNER, fins[i] & 0x1f) |
			  FIELD_PREP(PPE_RSS_HASH_FIN_OUTER, fins[i] >> 5);

		regmap_write(regmap, PPE_RSS_HASH_FIN_IPV4(i), val);
		regmap_write(regmap, PPE_RSS_HASH_FIN(i), val);
	}
}

static void ppe_config_ctrl_pkt(struct ppe_device *ppe_dev)
{
	/* RFDB_TBL[31]: STP multicast MAC 01:80:c2:00:00:00 */
	regmap_write(ppe_dev->regmap, PPE_RFDB_TBL(31), 0xc2000000);
	regmap_write(ppe_dev->regmap, PPE_RFDB_TBL(31) + 4, 0x00010180);

	/* APP_CTRL[0]: match RFDB profile 31, bypass STP, redirect to CPU */
	regmap_write(ppe_dev->regmap, PPE_APP_CTRL(0), 0x00000003);
	regmap_write(ppe_dev->regmap, PPE_APP_CTRL(0) + 4, 0x00000002);
	regmap_write(ppe_dev->regmap, PPE_APP_CTRL(0) + 8, 0x000093fc);
}

/*
 * Per-port defaults for every PPE port, the CPU port 0 and port 7 included.
 * Learning stays off: every frame goes to the CPU.
 */
static void ppe_config_ports(struct ppe_device *ppe_dev)
{
	const struct ppe_soc_data *soc = ppe_dev->soc;
	u32 port_mask = BIT(soc->num_ports) - 1;
	u32 row[PPE_MRU_MTU_CTRL_WORDS];
	u32 frame_size;
	u32 val;
	int i;

	regmap_write(ppe_dev->regmap, PPE_FDB_OP, 0);

	for (i = 0; i < soc->num_ports; i++) {
		u32 eg_mode = ppe_dev->ports[i] ? PPE_EG_UNMODIFIED :
						  PPE_EG_UNTOUCHED;

		regmap_write(ppe_dev->regmap, PPE_CST_STATE(i),
			     PPE_STP_FORWARDING);

		/*
		 * Frame size limits and the PPE-side RX and TX counters share
		 * one table entry of two words. The entry is read, changed
		 * and written back as a whole, word 0 first: the hardware
		 * takes an entry only when its last word is written, and a
		 * second word read on its own is the one of whichever entry
		 * was read last. qca_ppe wrote word 0 and later changed word
		 * 1 on its own, which only ever reached port 0's entry.
		 */
		regmap_bulk_read(ppe_dev->regmap,
				 PPE_MRU_MTU_CTRL(i, soc->mru_mtu_ctrl_stride),
				 row, ARRAY_SIZE(row));
		/*
		 * The CPU port takes frames of any port, whatever MTU that
		 * port is given later.
		 */
		if (i == QCA_PPE_CPU_PORT)
			frame_size = soc->max_mtu + ETH_HLEN + 2 * VLAN_HLEN;
		else
			frame_size = PPE_DEFAULT_MTU + 2 * VLAN_HLEN;

		row[0] = FIELD_PREP(PPE_MRU_MTU_CTRL_MRU, frame_size) |
			 FIELD_PREP(PPE_MRU_MTU_CTRL_MTU, frame_size);
		row[1] |= PPE_MRU_MTU_CTRL_RX_CNT_EN |
			  PPE_MRU_MTU_CTRL_TX_CNT_EN;
		regmap_bulk_write(ppe_dev->regmap,
				  PPE_MRU_MTU_CTRL(i, soc->mru_mtu_ctrl_stride),
				  row, ARRAY_SIZE(row));

		regmap_update_bits(ppe_dev->regmap, PPE_MC_MTU_CTRL(i),
				   PPE_MC_MTU_CTRL_MTU,
				   FIELD_PREP(PPE_MC_MTU_CTRL_MTU, frame_size));

		/* Only the CPU port's bridge TX gate is open after this */
		val = FIELD_PREP(PPE_BRIDGE_PORT_ISOL, port_mask);
		if (i == QCA_PPE_CPU_PORT)
			val |= PPE_PORT_BRIDGE_CTRL_TXMAC_EN;
		regmap_update_bits(ppe_dev->regmap, PPE_PORT_BRIDGE_CTRL(i),
				   PPE_BRIDGE_NEW_LRN_EN |
				   PPE_BRIDGE_STA_MOVE_EN |
				   PPE_BRIDGE_PORT_ISOL |
				   PPE_PORT_BRIDGE_CTRL_TXMAC_EN,
				   val);

		/* The other PPE-side port counters */
		regmap_update_bits(ppe_dev->regmap, PPE_MC_MTU_CTRL(i),
				   PPE_MC_MTU_CTRL_TX_CNT_EN,
				   PPE_MC_MTU_CTRL_TX_CNT_EN);
		regmap_update_bits(ppe_dev->regmap, PPE_PORT_EG_VLAN(i),
				   PPE_PORT_EG_VLAN_TX_CNT_EN,
				   PPE_PORT_EG_VLAN_TX_CNT_EN);

		/* Leave VLAN tags alone on the way out */
		regmap_update_bits(ppe_dev->regmap, PPE_PORT_EG_VLAN(i),
				   PPE_PORT_EG_VLAN_CTAG_MODE |
				   PPE_PORT_EG_VLAN_STAG_MODE,
				   FIELD_PREP(PPE_PORT_EG_VLAN_CTAG_MODE,
					      eg_mode) |
				   FIELD_PREP(PPE_PORT_EG_VLAN_STAG_MODE,
					      eg_mode));
	}

	for (i = 0; i < PPE_VSI_MAX; i++)
		regmap_write(ppe_dev->regmap, PPE_EG_VSI_TAG(i),
			     PPE_EG_VSI_TAG_UNMODIFIED);

	regmap_update_bits(ppe_dev->regmap, PPE_EG_BRIDGE_CONFIG,
			   PPE_EG_L2_EDIT_EN, PPE_EG_L2_EDIT_EN);
}

/*
 * Keep the ports apart: every port gets a broadcast domain (VSI) of its own
 * whose only other member is the CPU port, unknown unicast, multicast and
 * broadcast go to the CPU only, and nothing is learned. Port N uses VSI N.
 */
static void ppe_config_isolation(struct ppe_device *ppe_dev)
{
	u32 cpu = BIT(QCA_PPE_CPU_PORT);
	int i;

	for (i = 0; i < PPE_VSI_MAX; i++) {
		u32 member = cpu;

		if (i >= 1 && i < ppe_dev->soc->num_ports)
			member |= BIT(i);

		regmap_write(ppe_dev->regmap, PPE_VSI_TBL(i),
			     FIELD_PREP(PPE_VSI_TBL_MEMBER, member) |
			     FIELD_PREP(PPE_VSI_TBL_UUC, cpu) |
			     FIELD_PREP(PPE_VSI_TBL_UMC, cpu) |
			     FIELD_PREP(PPE_VSI_TBL_BC, cpu));
		regmap_write(ppe_dev->regmap, PPE_VSI_TBL(i) + 4, 0);
	}

	/* All three words must be written back for the HW to latch the entry */
	for (i = 1; i < ppe_dev->soc->num_ports; i++) {
		u32 val[3];

		regmap_read(ppe_dev->regmap, PPE_L3_VP_PORT_TBL(i), &val[0]);
		regmap_read(ppe_dev->regmap, PPE_L3_VP_PORT_TBL(i) + 4,
			    &val[1]);
		regmap_read(ppe_dev->regmap, PPE_L3_VP_PORT_TBL(i) + 8,
			    &val[2]);

		val[1] &= ~(PPE_L3_VP_VSI_VALID | PPE_L3_VP_VSI);
		val[1] |= PPE_L3_VP_VSI_VALID | FIELD_PREP(PPE_L3_VP_VSI, i);

		regmap_write(ppe_dev->regmap, PPE_L3_VP_PORT_TBL(i), val[0]);
		regmap_write(ppe_dev->regmap, PPE_L3_VP_PORT_TBL(i) + 4,
			     val[1]);
		regmap_write(ppe_dev->regmap, PPE_L3_VP_PORT_TBL(i) + 8,
			     val[2]);
	}
}

static int ppe_fdb_op_wait(struct ppe_device *ppe_dev, u32 rslt_reg,
			   u32 cmd_id)
{
	u32 val;
	int i;

	for (i = 0; i < 100; i++) {
		regmap_read(ppe_dev->regmap, rslt_reg, &val);
		if (FIELD_GET(PPE_FDB_RSLT_CMD_ID, val) == cmd_id)
			return 0;
		udelay(1);
	}

	return -ETIMEDOUT;
}

static void ppe_fdb_flush(struct ppe_device *ppe_dev)
{
	regmap_write(ppe_dev->regmap, PPE_FDB_OP,
		     FIELD_PREP(PPE_FDB_OP_TYPE, PPE_FDB_OP_FLUSH));

	if (ppe_fdb_op_wait(ppe_dev, PPE_FDB_OP_RSLT, 0))
		dev_warn(ppe_dev->dev,
			 "flushing the address table timed out\n");
}

/* Boot-time PPE configuration. The order is the order qca_ppe used. */
void ppe_hw_config(struct ppe_device *ppe_dev)
{
	int i;

	mutex_lock(&ppe_dev->config_lock);

	ppe_config_tdm(ppe_dev);
	ppe_config_bm(ppe_dev);
	ppe_config_qm(ppe_dev);
	ppe_config_scheduler_l1(ppe_dev);
	ppe_config_scheduler_l0(ppe_dev);
	ppe_config_ring_map(ppe_dev);
	ppe_config_rss_hash(ppe_dev);
	ppe_config_qos(ppe_dev);

	for (i = 0; i < ARRAY_SIZE(ppe_dev->ports); i++)
		if (ppe_dev->ports[i])
			ppe_port_mac_init(ppe_dev->ports[i]);

	/*
	 * No internal loopback port on IPQ807x. qca_ppe wrote the loopback
	 * enable and rate registers of "port 7" at this point and opened that
	 * port's bridge TX gate. qca-ssdk does this only on IPQ60xx, whose
	 * loopback port is port 6, and defines the two registers only for
	 * that chip; on IPQ807x both read back 0 after being written. When
	 * IPQ60xx is added, its loopback port has to be brought up here
	 * again: rate threshold 21, enable with CRC stripping, 100ms, then
	 * the port's bridge TX gate.
	 */

	ppe_config_ctrl_pkt(ppe_dev);
	ppe_config_ports(ppe_dev);
	ppe_config_isolation(ppe_dev);
	ppe_fdb_flush(ppe_dev);

	mutex_unlock(&ppe_dev->config_lock);
}
