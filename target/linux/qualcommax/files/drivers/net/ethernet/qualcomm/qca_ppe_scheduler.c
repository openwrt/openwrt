// SPDX-License-Identifier: GPL-2.0-or-later OR MIT

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <net/dcbnl.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>
#include <net/pkt_sched.h>
#include <net/red.h>

#include "qca_ppe.h"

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

/* CPPE (IPQ60xx) port scheduler TDM -- 50 entries */
const struct psch_tdm_entry cppe_psch_tdm[] = {
	{ TDM_PORT_CPU, TDM_PORT_FAB_1 },
	{ TDM_PORT_PHY_3, TDM_PORT_CPU },
	{ TDM_PORT_FAB_1, TDM_PORT_FAB_0 },
	{ TDM_PORT_CPU, TDM_PORT_PHY_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_FAB_1 },
	{ TDM_PORT_PHY_1, TDM_PORT_CPU },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_4 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_0 },
	{ TDM_PORT_PHY_4, TDM_PORT_FAB_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_CPU },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_7 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_0 },
	{ TDM_PORT_PHY_7, TDM_PORT_FAB_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_CPU },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_2 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_1 },
	{ TDM_PORT_PHY_2, TDM_PORT_FAB_0 },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_4 },
	{ TDM_PORT_FAB_0, TDM_PORT_CPU },
	{ TDM_PORT_PHY_4, TDM_PORT_FAB_1 },
	{ TDM_PORT_CPU, TDM_PORT_PHY_7 },
	{ TDM_PORT_FAB_1, TDM_PORT_FAB_0 },
	{ TDM_PORT_PHY_7, TDM_PORT_CPU },
	{ TDM_PORT_FAB_0, TDM_PORT_FAB_1 },
	{ TDM_PORT_CPU, TDM_PORT_PHY_3 },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_4 },
	{ TDM_PORT_PHY_3, TDM_PORT_CPU },
	{ TDM_PORT_PHY_4, TDM_PORT_FAB_1 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_0 },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_CPU },
	{ TDM_PORT_PHY_1, TDM_PORT_FAB_1 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_0 },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_7 },
	{ TDM_PORT_FAB_0, TDM_PORT_CPU },
	{ TDM_PORT_PHY_7, TDM_PORT_FAB_1 },
	{ TDM_PORT_CPU, TDM_PORT_PHY_4 },
	{ TDM_PORT_FAB_1, TDM_PORT_FAB_0 },
	{ TDM_PORT_PHY_4, TDM_PORT_FAB_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_CPU },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_2 },
	{ TDM_PORT_CPU, TDM_PORT_FAB_0 },
	{ TDM_PORT_PHY_2, TDM_PORT_FAB_1 },
	{ TDM_PORT_FAB_0, TDM_PORT_CPU },
	{ TDM_PORT_FAB_1, TDM_PORT_PHY_7 },
	{ TDM_PORT_CPU, TDM_PORT_PHY_4 },
	{ TDM_PORT_PHY_7, TDM_PORT_FAB_1 },
	{ TDM_PORT_PHY_4, TDM_PORT_FAB_0 },
	{ TDM_PORT_FAB_1, TDM_PORT_CPU },
	{ TDM_PORT_FAB_0, TDM_PORT_PHY_3 },
};

/* HPPE (IPQ807x) port scheduler TDM -- 50 entries
 * Source: ssdk_hppe.c port_schedulerTDM_PORT_CPU_tbl[]
 */
const struct psch_tdm_entry hppe_psch_tdm[] = {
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

/* CPPE buffer manager TDM -- 96 entries */
const struct bm_tdm_entry cppe_bm_tdm[] = {
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_4, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_4, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_2, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_3, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_4, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_4, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_1, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_4, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_2, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_3, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
	{ TDM_PORT_CPU, TDM_DIR_INGRESS },
	{ TDM_PORT_CPU, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_4, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_0, TDM_DIR_EGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_INGRESS },
	{ TDM_PORT_FAB_1, TDM_DIR_EGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_INGRESS },
	{ TDM_PORT_PHY_7, TDM_DIR_EGRESS },
};

/* HPPE buffer manager TDM -- 96 entries
 * Source: ssdk_hppe.c port_tdmTDM_PORT_CPU_tbl[]
 */
const struct bm_tdm_entry hppe_bm_tdm[] = {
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

static void ppe_tdm_init(struct qca_ppe_priv *priv)
{
	const struct ppe_data *data = priv->data;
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

		regmap_write(priv->regmap, PPE_TM_PSCH_TDM(i),
			     FIELD_PREP(PPE_PSCH_ENS_PORT_BMP, bmp) |
			     FIELD_PREP(PPE_PSCH_ENS_PORT, psch[i].en_port) |
			     FIELD_PREP(PPE_PSCH_DES_PORT, psch[i].de_port));

		prev_de_port = psch[i].de_port;
	}

	regmap_write(priv->regmap, PPE_TM_TDM_DEPTH,
		     FIELD_PREP(PPE_TM_TDM_DEPTH_MASK, psch_num));

	for (i = 0; i < bm_num; i++)
		regmap_write(priv->regmap, PPE_PRX_TDM_CFG(i),
			     FIELD_PREP(PPE_TDM_PORT_NUM, bm[i].port) |
			     FIELD_PREP(PPE_TDM_DIR, bm[i].dir) |
			     PPE_TDM_VALID);

	regmap_write(priv->regmap, PPE_PRX_TDM_CTRL,
		     FIELD_PREP(PPE_TDM_DEPTH, bm_num) |
		     PPE_TDM_EN);
}

static void ppe_bm_init(struct qca_ppe_priv *priv)
{
	const struct ppe_data *d = priv->data;
	int i;

	for (i = 0; i < PPE_BM_PORTS; i++) {
		bool fc_en = (i < PPE_BM_PHY_START || i > d->bm_phy_end);

		regmap_write(priv->regmap, PPE_BM_FC_MODE(i),
			     fc_en ? PPE_BM_FC_EN : 0);
		regmap_write(priv->regmap, PPE_BM_GROUP_ID(i), 0);
	}

	regmap_write(priv->regmap, PPE_BM_SHARED_GRP(0),
		     FIELD_PREP(PPE_BM_SHARED_LIMIT, d->bm_group_buf));

	for (i = 0; i < PPE_BM_PORTS; i++) {
		u16 react;
		u32 w0, w1;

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

		regmap_write(priv->regmap, PPE_BM_PORT_FC_W0(i), w0);
		regmap_write(priv->regmap, PPE_BM_PORT_FC_W1(i), w1);
	}
}

static void ppe_qm_map_set(struct qca_ppe_priv *priv, u32 index,
			   u8 queue_base, u8 profile)
{
	regmap_write(priv->regmap, PPE_QM_UCAST_MAP(index),
		     FIELD_PREP(PPE_QM_PROFILE_ID, profile) |
		     FIELD_PREP(PPE_QM_QUEUE_ID, queue_base));
}

static const u8 port_queue_base[PPE_NUM_PORTS] = {
	0, 144, 160, 176, 192, 208, 224, 240,
};

/* A unicast queue's admission control is four words that take effect on the
 * last one, so the whole entry goes back every time.
 */
static void ppe_ac_uni_write(struct qca_ppe_priv *priv, u32 queue, u32 w0)
{
	const u16 *g = priv->gred_gap[queue];
	u32 w1 = 0, w2 = 0;

	/* A red holds its queues at a static limit of its own, under the group
	 * and force setting the queue is given here. Colour blind, every frame
	 * is green and green's gap alone sets where early drop starts; a gred
	 * turns colour on and places yellow and red below green.
	 */
	if (priv->red_max[queue]) {
		w0 &= ~(PPE_AC_SHARED_DYNAMIC | PPE_AC_SHARED_CEILING |
			PPE_AC_COLOR_AWARE);
		w0 |= PPE_AC_WRED_EN |
		      FIELD_PREP(PPE_AC_SHARED_CEILING, priv->red_max[queue]);
		w1 = FIELD_PREP(PPE_AC_GAP_GRN_MIN, priv->red_gap[queue]);
	}
	if (priv->red_max[queue] && test_bit(queue, priv->gred_queues)) {
		w0 |= PPE_AC_COLOR_AWARE;
		w1 |= FIELD_PREP(PPE_AC_GAP_YEL_MAX, g[0]) |
		      FIELD_PREP(PPE_AC_GAP_YEL_MIN_LO, g[1]);
		w2 = FIELD_PREP(PPE_AC_GAP_YEL_MIN_HI, g[1] >> 10) |
		     FIELD_PREP(PPE_AC_GAP_RED_MAX, g[2]) |
		     FIELD_PREP(PPE_AC_GAP_RED_MIN, g[3]);
	}

	regmap_write(priv->regmap, PPE_QM_AC_UNI_W0(queue), w0);
	regmap_write(priv->regmap, PPE_QM_AC_UNI_W1(queue), w1);
	regmap_write(priv->regmap, PPE_QM_AC_UNI_W2(queue), w2);
	regmap_write(priv->regmap, PPE_QM_AC_UNI_W3(queue),
		     FIELD_PREP(PPE_AC_GRN_RESUME_OFF, 36));
}

/* The configuration a queue keeps, as opposed to the AQM's squeeze of it. */
static void ppe_ac_uni_set(struct qca_ppe_priv *priv, u32 queue, u32 w0)
{
	priv->ac_w0[queue] = w0;
	ppe_ac_uni_write(priv, queue, w0);
}

static u32 ppe_ac_uni_default(struct qca_ppe_priv *priv)
{
	return PPE_AC_EN | PPE_AC_SHARED_DYNAMIC |
	       FIELD_PREP(PPE_AC_SHARED_WEIGHT, 4) |
	       FIELD_PREP(PPE_AC_SHARED_CEILING, priv->data->qm_ceiling);
}

/* An unshaped switch port is a bottleneck whenever a faster port feeds it, and
 * unless the faster link negotiated pause its bursts land in one hashed queue.
 * At the probe default that queue takes about an eighth of what is free, some
 * 220 buffers, and a single TCP flow from a 5G port into a 1G one tail-drops
 * there down to 400 Mbit/s. A queue may instead take half of the group: with
 * weight 6 and that ceiling the same flow runs at line rate, measured on
 * IPQ8074, and the dynamic share still divides the group between several
 * congested queues.
 */
static u32 ppe_ac_uni_port_default(struct qca_ppe_priv *priv)
{
	return PPE_AC_EN | PPE_AC_SHARED_DYNAMIC |
	       FIELD_PREP(PPE_AC_SHARED_WEIGHT, 6) |
	       FIELD_PREP(PPE_AC_SHARED_CEILING, priv->data->qm_total_buf / 2);
}

static void ppe_qm_init(struct qca_ppe_priv *priv)
{
	const struct ppe_data *d = priv->data;
	int i, pri;

	ppe_qm_map_set(priv, QM_SERVICE_CODE_OFFSET + 2, 0, 0);
	ppe_qm_map_set(priv, QM_SERVICE_CODE_OFFSET + 3, 128, 8);
	ppe_qm_map_set(priv, QM_SERVICE_CODE_OFFSET + 4, 128, 8);
	ppe_qm_map_set(priv, QM_SERVICE_CODE_OFFSET + 5, 0, 0);
	ppe_qm_map_set(priv, QM_SERVICE_CODE_OFFSET + 6, 0, 0);
	ppe_qm_map_set(priv, QM_SERVICE_CODE_OFFSET + 7, 240, 0);

	for (i = 0; i < PPE_NUM_PORTS; i++)
		ppe_qm_map_set(priv, QM_VP_PORT_OFFSET + i,
			       port_queue_base[i], i);

	for (i = 0; i < PPE_NUM_PORTS; i++) {
		for (pri = 0; pri < 16; pri++) {
			/* Three bands per port. The hash offset is added to the
			 * class for every packet, so a class must be as wide as
			 * the spread or the smear crosses into the next, and
			 * the third band is the second scheduler node's queues.
			 * l0_port0[] and ppe_l0_scheduler_init() put each band
			 * a strict priority above the one below, which is what
			 * the small-frame classifier in the ACL needs to be
			 * worth anything: without it every priority shares one
			 * queue, and a frame on its way to a Wi-Fi client waits
			 * behind whatever bulk that queue is holding.
			 *
			 * Priorities eight and up select the third band. No
			 * classifier resolves there on its own - the DSCP and
			 * PCP tables map below eight unless told otherwise -
			 * so the band carries exactly the traffic a rule names
			 * into it, and a shaper on it then governs that
			 * traffic and nothing else (cpu_port_rate on the CPU
			 * port).
			 */
			u8 cls = min(pri / PPE_FLOW_SPREAD_QUEUES, 2) *
				 PPE_FLOW_SPREAD_QUEUES;

			/* From PPE_QOS_SPARSE_PRI up: the fourth list, past
			 * the three bands on a user port. The CPU port has
			 * none - no flow entry egresses there - so a rule
			 * that marks that high keeps the third band and its
			 * shaper.
			 */
			if (i && pri >= PPE_QOS_SPARSE_PRI)
				cls = 3 * PPE_FLOW_SPREAD_QUEUES;

			if (i) {
				regmap_write(priv->regmap,
					     PPE_QM_UCAST_PRI_MAP(i * 16 + pri),
					     FIELD_PREP(PPE_QM_PRI_CLASS, cls));
				continue;
			}

			/* Profiles 0 and 15 both resolve to the CPU port. */
			regmap_write(priv->regmap,
				     PPE_QM_UCAST_PRI_MAP(pri),
				     FIELD_PREP(PPE_QM_PRI_CLASS, cls));
			regmap_write(priv->regmap,
				     PPE_QM_UCAST_PRI_MAP(15 * 16 + pri),
				     FIELD_PREP(PPE_QM_PRI_CLASS, cls));
		}
	}

	/* The 5-tuple hash picks the queue inside a band on every port; profile
	 * id equals port id. On the CPU port the EDMA driver maps the four
	 * queues of a band onto its receive rings. Profiles 14/15 (CPU code,
	 * point offload) stay collapsed to offset 0 below.
	 */
	for (i = 0; i < PPE_NUM_PORTS; i++) {
		int h;

		for (h = 0; h < 256; h++)
			regmap_write(priv->regmap,
				     PPE_QM_UCAST_HASH_MAP(i * 256 + h),
				     h % PPE_FLOW_SPREAD_QUEUES);
	}

	for (i = 0; i < 256; i++) {
		regmap_write(priv->regmap, PPE_QM_UCAST_HASH_MAP(15 * 256 + i), 0);
		regmap_write(priv->regmap, PPE_QM_UCAST_HASH_MAP(14 * 256 + i), 0);
	}

	ppe_qm_map_set(priv, QM_CPU_CODE_OFFSET + 101,
		       port_queue_base[0] + 0, 0);

	for (i = 0; i < PPE_MAX_SERVICE_CODES; i++) {
		u32 idx = QM_SERVICE_CODE_OFFSET + (1 << 8) + i;

		if (i == 3 || i == 4)
			ppe_qm_map_set(priv, idx, 128, 8);
		else
			ppe_qm_map_set(priv, idx, 0, 0);
	}

	for (i = 0; i < PPE_MAX_CPU_CODES; i++)
		ppe_qm_map_set(priv, QM_CPU_CODE_OFFSET + (1 << 8) + i, 0, 0);

	for (i = 0; i < PPE_NUM_PORTS; i++)
		ppe_qm_map_set(priv, QM_VP_PORT_OFFSET + (1 << 8) + i,
			       port_queue_base[i], i);

	for (i = PPE_NUM_PORTS; i < PPE_MAX_VPORT; i++)
		ppe_qm_map_set(priv, QM_VP_PORT_OFFSET + (1 << 8) + i, 0, 0);

	/* The CPU port owns every queue below the first user port's base. */
	for (i = 0; i < PPE_L0_UCAST_QUEUES; i++)
		ppe_ac_uni_set(priv, i, i < port_queue_base[1] ?
				  ppe_ac_uni_default(priv) :
				  ppe_ac_uni_port_default(priv));

	/* A multicast queue's limit is a static threshold, not the unicast
	 * queues' dynamic share, so its ceiling field carries the green
	 * threshold and the colour gaps under it are unused.
	 */
	for (i = 0; i < PPE_L0_QUEUES - PPE_L0_UCAST_QUEUES; i++) {
		regmap_write(priv->regmap, PPE_QM_AC_MUL_W0(i),
			     PPE_AC_MUL_EN |
			     FIELD_PREP(PPE_AC_MUL_CEILING, d->qm_green_max));
		regmap_write(priv->regmap, PPE_QM_AC_MUL_W1(i), 0);
		regmap_write(priv->regmap, PPE_QM_AC_MUL_W2(i),
			     FIELD_PREP(PPE_AC_MUL_GRN_RESUME_OFF, 36));
	}

	regmap_write(priv->regmap, PPE_QM_AC_GRP_W0(0), 0);
	regmap_write(priv->regmap, PPE_QM_AC_GRP_W1(0),
		     FIELD_PREP(PPE_AC_GRP_LIMIT, d->qm_total_buf));
	regmap_write(priv->regmap, PPE_QM_AC_GRP_W2(0), 0);

	regmap_update_bits(priv->regmap, PPE_EG_BRIDGE_CONFIG,
			   PPE_EG_QUEUE_CNT_EN, PPE_EG_QUEUE_CNT_EN);
}

/* The two buffer accountings a frame passes. On ingress the buffer manager
 * admits it against one of four shared groups, on egress the queue manager
 * holds it against one of four admission control groups, and both count in
 * PPE_BM_BUF_SIZE buffers. Those eight groups are the devlink pools, ingress
 * first.
 *
 * A switch port's ingress is one BM port, PPE_BM_PHY_START + port - 1 as
 * qca-ssdk's PHY_PORT_TO_BM_PORT() has it and as the TX pause setup uses it,
 * with one group and one dynamic weight: that is its single ingress traffic
 * class and its port threshold. Its egress classes are its unicast queues,
 * each in one group with a weight of its own, so a port has no egress
 * threshold. Occupancy is read at a snapshot; the counters report only the
 * current value, so the maximum is the largest value a snapshot has seen.
 */
static int ppe_port_bm(struct qca_ppe_priv *priv, int port)
{
	int bm = PPE_BM_PHY_START + port - 1;

	return port && bm <= priv->data->bm_phy_end ? bm : -EOPNOTSUPP;
}

int qca_ppe_devlink_sb_setup(struct dsa_switch *ds)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);

	/* The queue manager's group limit is what the vendor calls the total
	 * buffer number, and no source states the buffer memory any other way.
	 */
	return devlink_sb_register(ds->devlink, PPE_DEVLINK_SB,
				   priv->data->qm_total_buf * PPE_BM_BUF_SIZE,
				   PPE_BM_SHARED_GROUPS,
				   FIELD_MAX(PPE_AC_GRP_ID) + 1, 1,
				   PPE_SB_EGRESS_TCS);
}

/* A pool the port is not bound to reads as a threshold of zero; devlink dumps
 * every port against every pool and fails the whole dump on an error.
 */
int qca_ppe_devlink_sb_port_pool_get(struct dsa_switch *ds, int port,
				     unsigned int sb_index, u16 pool_index,
				     u32 *p_threshold)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	int bm = ppe_port_bm(priv, port);
	u32 grp, w[2];

	*p_threshold = 0;
	if (bm < 0 || pool_index >= PPE_BM_SHARED_GROUPS)
		return 0;

	regmap_read(priv->regmap, PPE_BM_GROUP_ID(bm), &grp);
	/* The entry is staged: a word read alone returns another entry's. */
	regmap_bulk_read(priv->regmap, PPE_BM_PORT_FC_W0(bm), w, 2);
	if (grp == pool_index)
		*p_threshold = FIELD_GET(PPE_BM_WEIGHT, w[1]);

	return 0;
}

int qca_ppe_devlink_sb_port_pool_set(struct dsa_switch *ds, int port,
				     unsigned int sb_index, u16 pool_index,
				     u32 threshold,
				     struct netlink_ext_ack *extack)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	int bm = ppe_port_bm(priv, port);
	u32 grp, w[2];

	if (bm < 0 || pool_index >= PPE_BM_SHARED_GROUPS) {
		NL_SET_ERR_MSG_MOD(extack, "only a switch port's ingress has a port threshold");
		return -EOPNOTSUPP;
	}

	regmap_read(priv->regmap, PPE_BM_GROUP_ID(bm), &grp);
	if (grp != pool_index) {
		NL_SET_ERR_MSG_MOD(extack, "the port is not bound to this pool");
		return -EINVAL;
	}

	if (threshold > FIELD_MAX(PPE_BM_WEIGHT)) {
		NL_SET_ERR_MSG_MOD(extack, "the dynamic weight is 0 to 7");
		return -EINVAL;
	}

	/* The entry commits on its second word, so both go back together. */
	regmap_bulk_read(priv->regmap, PPE_BM_PORT_FC_W0(bm), w, 2);
	w[1] &= ~PPE_BM_WEIGHT;
	w[1] |= FIELD_PREP(PPE_BM_WEIGHT, threshold);
	regmap_write(priv->regmap, PPE_BM_PORT_FC_W0(bm), w[0]);
	regmap_write(priv->regmap, PPE_BM_PORT_FC_W1(bm), w[1]);

	return 0;
}

int qca_ppe_devlink_sb_tc_pool_bind_get(struct dsa_switch *ds, int port,
					unsigned int sb_index, u16 tc_index,
					enum devlink_sb_pool_type pool_type,
					u16 *p_pool_index, u32 *p_threshold)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	u32 val;

	if (pool_type == DEVLINK_SB_POOL_TYPE_EGRESS) {
		regmap_read(priv->regmap,
			    PPE_QM_AC_UNI_W0(port_queue_base[port] + tc_index),
			    &val);
		*p_pool_index = PPE_BM_SHARED_GROUPS +
				FIELD_GET(PPE_AC_GRP_ID, val);
		*p_threshold = FIELD_GET(PPE_AC_SHARED_WEIGHT, val);
		return 0;
	}

	*p_pool_index = 0;
	*p_threshold = 0;
	if (ppe_port_bm(priv, port) < 0)
		return 0;

	regmap_read(priv->regmap, PPE_BM_GROUP_ID(ppe_port_bm(priv, port)),
		    &val);
	*p_pool_index = val;

	return qca_ppe_devlink_sb_port_pool_get(ds, port, sb_index, val,
						p_threshold);
}

/* The driver assigns the queues' groups itself - a shaped port's queues move
 * to a group of their own - so only the ingress binding can be moved.
 */
int qca_ppe_devlink_sb_tc_pool_bind_set(struct dsa_switch *ds, int port,
					unsigned int sb_index, u16 tc_index,
					enum devlink_sb_pool_type pool_type,
					u16 pool_index, u32 threshold,
					struct netlink_ext_ack *extack)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	int bm = ppe_port_bm(priv, port);

	if (pool_type == DEVLINK_SB_POOL_TYPE_EGRESS || bm < 0) {
		NL_SET_ERR_MSG_MOD(extack, "only a switch port's ingress class can be bound");
		return -EOPNOTSUPP;
	}

	if (pool_index >= PPE_BM_SHARED_GROUPS) {
		NL_SET_ERR_MSG_MOD(extack, "an ingress class binds to an ingress pool");
		return -EINVAL;
	}

	if (threshold > FIELD_MAX(PPE_BM_WEIGHT)) {
		NL_SET_ERR_MSG_MOD(extack, "the dynamic weight is 0 to 7");
		return -EINVAL;
	}

	regmap_write(priv->regmap, PPE_BM_GROUP_ID(bm), pool_index);

	return qca_ppe_devlink_sb_port_pool_set(ds, port, sb_index, pool_index,
						threshold, extack);
}

static void ppe_sb_occ_take(struct ppe_sb_occ *o, u32 cur)
{
	o->cur = cur;
	o->max = max(o->max, cur);
}

int qca_ppe_devlink_sb_occ_snapshot(struct dsa_switch *ds,
				    unsigned int sb_index)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	int port, tc, bm;
	u32 val;

	for (port = 0; port < PPE_NUM_PORTS; port++) {
		bm = ppe_port_bm(priv, port);
		if (bm >= 0) {
			regmap_read(priv->regmap, PPE_BM_PORT_CNT(bm), &val);
			ppe_sb_occ_take(&priv->sb_occ_ing[port],
					FIELD_GET(PPE_BM_PORT_CNT_VAL, val));
		}
		for (tc = 0; tc < PPE_SB_EGRESS_TCS; tc++) {
			regmap_read(priv->regmap,
				    PPE_QM_AC_UNI_CNT(port_queue_base[port] + tc),
				    &val);
			ppe_sb_occ_take(&priv->sb_occ_eg[port][tc],
					FIELD_GET(PPE_AC_UNI_PEND_CNT, val));
		}
	}

	return 0;
}

int qca_ppe_devlink_sb_occ_max_clear(struct dsa_switch *ds,
				     unsigned int sb_index)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	int port, tc;

	for (port = 0; port < PPE_NUM_PORTS; port++) {
		priv->sb_occ_ing[port].max = priv->sb_occ_ing[port].cur;
		for (tc = 0; tc < PPE_SB_EGRESS_TCS; tc++)
			priv->sb_occ_eg[port][tc].max =
				priv->sb_occ_eg[port][tc].cur;
	}

	return 0;
}

int qca_ppe_devlink_sb_occ_tc_port_bind_get(struct dsa_switch *ds, int port,
					    unsigned int sb_index, u16 tc_index,
					    enum devlink_sb_pool_type pool_type,
					    u32 *p_cur, u32 *p_max)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	const struct ppe_sb_occ *o;

	if (pool_type == DEVLINK_SB_POOL_TYPE_EGRESS)
		o = &priv->sb_occ_eg[port][tc_index];
	else
		o = &priv->sb_occ_ing[port];

	*p_cur = o->cur * PPE_BM_BUF_SIZE;
	*p_max = o->max * PPE_BM_BUF_SIZE;

	return 0;
}

/* A port's share of a pool: its ingress if bound there, or the sum of its
 * queues in that admission group.
 */
int qca_ppe_devlink_sb_occ_port_pool_get(struct dsa_switch *ds, int port,
					 unsigned int sb_index, u16 pool_index,
					 u32 *p_cur, u32 *p_max)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	int bm = ppe_port_bm(priv, port);
	u32 val, cur = 0, max = 0;
	int tc;

	if (pool_index < PPE_BM_SHARED_GROUPS) {
		if (bm >= 0) {
			regmap_read(priv->regmap, PPE_BM_GROUP_ID(bm), &val);
			if (val == pool_index) {
				cur = priv->sb_occ_ing[port].cur;
				max = priv->sb_occ_ing[port].max;
			}
		}
	} else {
		for (tc = 0; tc < PPE_SB_EGRESS_TCS; tc++) {
			regmap_read(priv->regmap,
				    PPE_QM_AC_UNI_W0(port_queue_base[port] + tc),
				    &val);
			if (FIELD_GET(PPE_AC_GRP_ID, val) !=
			    pool_index - PPE_BM_SHARED_GROUPS)
				continue;
			cur += priv->sb_occ_eg[port][tc].cur;
			max += priv->sb_occ_eg[port][tc].max;
		}
	}

	*p_cur = cur * PPE_BM_BUF_SIZE;
	*p_max = max * PPE_BM_BUF_SIZE;

	return 0;
}

int qca_ppe_devlink_sb_pool_get(struct dsa_switch *ds, unsigned int sb_index,
				u16 pool_index,
				struct devlink_sb_pool_info *pool_info)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	u32 val, w[PPE_AC_GRP_WORDS];

	if (pool_index < PPE_BM_SHARED_GROUPS) {
		regmap_read(priv->regmap, PPE_BM_SHARED_GRP(pool_index), &val);
		val = FIELD_GET(PPE_BM_SHARED_LIMIT, val);
		pool_info->pool_type = DEVLINK_SB_POOL_TYPE_INGRESS;
	} else {
		/* Reading the first word is what selects the entry the
		 * others read back.
		 */
		if (regmap_bulk_read(priv->regmap,
				     PPE_QM_AC_GRP_W0(pool_index -
						      PPE_BM_SHARED_GROUPS),
				     w, ARRAY_SIZE(w)))
			return -EIO;
		val = FIELD_GET(PPE_AC_GRP_LIMIT, w[1]);
		pool_info->pool_type = DEVLINK_SB_POOL_TYPE_EGRESS;
	}

	pool_info->size = val * PPE_BM_BUF_SIZE;
	pool_info->cell_size = PPE_BM_BUF_SIZE;
	/* What both blocks give a member of a group at probe. The queue
	 * manager swaps a shaped port's queues to a ceiling of their own,
	 * which is a per queue property this per pool field cannot carry.
	 */
	pool_info->threshold_type = DEVLINK_SB_THRESHOLD_TYPE_DYNAMIC;

	return 0;
}

int qca_ppe_devlink_sb_pool_set(struct dsa_switch *ds, unsigned int sb_index,
				u16 pool_index, u32 size,
				enum devlink_sb_threshold_type threshold_type,
				struct netlink_ext_ack *extack)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	u32 bufs = DIV_ROUND_UP(size, PPE_BM_BUF_SIZE);
	u32 w[PPE_AC_GRP_WORDS];

	if (threshold_type != DEVLINK_SB_THRESHOLD_TYPE_DYNAMIC) {
		NL_SET_ERR_MSG_MOD(extack, "a group is shared dynamically or not at all");
		return -EOPNOTSUPP;
	}

	if (pool_index < PPE_BM_SHARED_GROUPS) {
		if (bufs > FIELD_MAX(PPE_BM_SHARED_LIMIT)) {
			NL_SET_ERR_MSG_MOD(extack, "larger than the buffer manager's group limit field");
			return -EINVAL;
		}

		regmap_write(priv->regmap, PPE_BM_SHARED_GRP(pool_index),
			     FIELD_PREP(PPE_BM_SHARED_LIMIT, bufs));

		return 0;
	}

	pool_index -= PPE_BM_SHARED_GROUPS;

	/* Groups 1-3 belong to ppe_ac_grp_get(), which sizes each from the
	 * classes of the shaped ports it hands it to; group 0 has no other
	 * writer after ppe_qm_init().
	 */
	if (pool_index) {
		NL_SET_ERR_MSG_MOD(extack, "the group is sized by the shaped ports given it");
		return -EOPNOTSUPP;
	}

	if (bufs > FIELD_MAX(PPE_AC_GRP_LIMIT)) {
		NL_SET_ERR_MSG_MOD(extack, "larger than the queue manager's group limit field");
		return -EINVAL;
	}

	/* The group entry takes effect on the write to its last word, so the
	 * whole entry goes back with only its limit changed.
	 */
	if (regmap_bulk_read(priv->regmap, PPE_QM_AC_GRP_W0(pool_index), w,
			     ARRAY_SIZE(w)))
		return -EIO;

	w[1] &= ~PPE_AC_GRP_LIMIT;
	w[1] |= FIELD_PREP(PPE_AC_GRP_LIMIT, bufs);

	regmap_write(priv->regmap, PPE_QM_AC_GRP_W0(pool_index), w[0]);
	regmap_write(priv->regmap, PPE_QM_AC_GRP_W1(pool_index), w[1]);
	regmap_write(priv->regmap, PPE_QM_AC_GRP_W2(pool_index), w[2]);

	return 0;
}

struct l1_cfg {
	u8 index;
	u8 port;
	u8 pri;
	u8 drr;
};

static const struct l1_cfg l1_cfg[] = {
	{  0, 0, 0,  0 },
	{  1, 0, 1,  1 },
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

static void ppe_l1_scheduler_init(struct qca_ppe_priv *priv)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(l1_cfg); i++) {
		const struct l1_cfg *c = &l1_cfg[i];
		u32 sp_idx;

		regmap_write(priv->regmap, PPE_TM_L1_FLOW_MAP(c->index),
			     FIELD_PREP(PPE_L1_SP_ID, c->port) |
			     FIELD_PREP(PPE_L1_C_PRI, c->pri) |
			     FIELD_PREP(PPE_L1_E_PRI, c->pri) |
			     FIELD_PREP(PPE_L1_C_DRR_WT, 1) |
			     FIELD_PREP(PPE_L1_E_DRR_WT, 1));

		sp_idx = c->port * 8 + c->pri;
		regmap_write(priv->regmap, PPE_TM_L1_C_SP(sp_idx),
			     FIELD_PREP(PPE_L1_SP_DRR_ID, c->drr));

		regmap_write(priv->regmap, PPE_TM_L1_E_SP(sp_idx),
			     FIELD_PREP(PPE_L1_SP_DRR_ID, c->drr));

		regmap_write(priv->regmap, PPE_TM_L1_PORT_MAP(c->index),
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

/* The CPU port's bands are four queues each, one DRR node per band: queues 0
 * to 3 at the bottom, queues 4 to 7 a strict priority above, and queues 8 to
 * 11 on the port's second L1 node, which sits above the first.
 */
static const struct l0_cfg l0_port0[] = {
	{   0, 0, 0, 0, 0, 0, 0 }, {   1, 0, 0, 0, 0, 0, 0 },
	{   2, 0, 0, 0, 0, 0, 0 }, {   3, 0, 0, 0, 0, 0, 0 },
	{   8, 0, 1, 0, 4, 0, 4 }, {   9, 0, 1, 0, 4, 0, 4 },
	{  10, 0, 1, 0, 4, 0, 4 }, {  11, 0, 1, 0, 4, 0, 4 },
	{ 256, 0, 0, 0, 0, 0, 0 }, { 260, 0, 0, 0, 0, 0, 0 },
	{   4, 0, 0, 1, 1, 1, 1 }, {   5, 0, 0, 1, 1, 1, 1 },
	{   6, 0, 0, 1, 1, 1, 1 }, {   7, 0, 0, 1, 1, 1, 1 },
	{ 257, 0, 0, 1, 1, 1, 1 }, { 261, 0, 0, 1, 1, 1, 1 },
	{ 258, 0, 0, 2, 2, 2, 2 }, { 262, 0, 0, 2, 2, 2, 2 },
	{ 259, 0, 0, 3, 3, 3, 3 }, { 263, 0, 0, 3, 3, 3, 3 },
};

static void ppe_l0_entry_write(struct qca_ppe_priv *priv, const struct l0_cfg *c)
{
	u32 sp_idx;

	regmap_write(priv->regmap, PPE_TM_L0_FLOW_MAP(c->queue),
		     FIELD_PREP(PPE_L0_SP_ID, c->sp) |
		     FIELD_PREP(PPE_L0_C_PRI, c->cpri) |
		     FIELD_PREP(PPE_L0_E_PRI, c->epri) |
		     FIELD_PREP(PPE_L0_C_DRR_WT, 1) |
		     FIELD_PREP(PPE_L0_E_DRR_WT, 1));

	sp_idx = c->sp * 8 + c->cpri;
	regmap_write(priv->regmap, PPE_TM_L0_C_SP(sp_idx),
		     FIELD_PREP(PPE_L0_SP_DRR_ID, c->cdrr));

	sp_idx = c->sp * 8 + c->epri;
	regmap_write(priv->regmap, PPE_TM_L0_E_SP(sp_idx),
		     FIELD_PREP(PPE_L0_SP_DRR_ID, c->edrr));

	regmap_write(priv->regmap, PPE_TM_L0_PORT_MAP(c->queue),
		     FIELD_PREP(PPE_L0_PORT_NUM, c->port));
}

struct port_l0_params {
	u16 ucast_base;
	u8 ucast_count;
	u16 mcast_base;
	u8 mcast_count;
	u8 sp_base;
	u8 cdrr_base;
	u8 port;
};

static const struct port_l0_params port_l0[] = {
	{ 144, 16, 272, 4, 36,  48, 1 },
	{ 160, 16, 276, 4, 40,  64, 2 },
	{ 176, 16, 280, 4, 44,  80, 3 },
	{ 192, 16, 284, 4, 48,  96, 4 },
	{ 208, 16, 288, 4, 52, 112, 5 },
	{ 224, 16, 292, 4, 56, 128, 6 },
	{ 240, 16, 296, 1, 60, 144, 7 },
};

static const struct port_l0_params *ppe_port_l0(int port)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(port_l0); i++)
		if (port_l0[i].port == port)
			return &port_l0[i];

	return NULL;
}

static void ppe_l0_scheduler_init(struct qca_ppe_priv *priv)
{
	int i, j;

	for (i = 0; i < ARRAY_SIZE(l0_port0); i++)
		ppe_l0_entry_write(priv, &l0_port0[i]);

	for (i = 0; i < ARRAY_SIZE(port_l0); i++) {
		const struct port_l0_params *p = &port_l0[i];
		u16 bases[] = { p->ucast_base, p->mcast_base };
		u8 counts[] = { p->ucast_count, p->mcast_count };
		int k;

		/* Multicast queues take the port's top unicast slots, not
		 * 0..mcast_count-1: sharing a slot puts two queues on one DRR
		 * node, whose credit rotation can latch and freeze both until
		 * the node is rebuilt. The top slots idle unless skb->priority
		 * selects them, at the cost of sitting on the port's second SP,
		 * which puts flooding above best-effort unicast.
		 */
		for (k = 0; k < 2; k++) {
			for (j = 0; j < counts[k]; j++) {
				int slot = k ? p->ucast_count - counts[k] + j : j;
				int pri = slot % PPE_MAX_SP_PRI;
				struct l0_cfg c;

				/* The three bands: queues of one band share one
				 * (SP, priority) and therefore one DRR list -
				 * the same layout the CPU port's RSS spread
				 * uses - draining round-robin at equal weight,
				 * so a hash bucket is served at no less than
				 * its share of the port. Band two sits a
				 * priority above band one; band three is the
				 * second node's, under the mcast slots that
				 * share that node.
				 */
				if (!k && slot < 3 * PPE_FLOW_SPREAD_QUEUES)
					pri = slot / PPE_FLOW_SPREAD_QUEUES == 1 ?
					      PPE_FLOW_SPREAD_QUEUES : 0;

				c = (struct l0_cfg) {
					.queue = bases[k] + j,
					.port = p->port,
					.sp = p->sp_base + slot / PPE_MAX_SP_PRI,
					.cpri = pri,
					.cdrr = p->cdrr_base + slot,
					.epri = pri,
					.edrr = p->cdrr_base + slot,
				};

				ppe_l0_entry_write(priv, &c);
			}
		}

		/* A fourth list, for the flows the driver finds sparse: the
		 * port's remaining unicast queues, on the download band's node
		 * one priority above it, so the band's shaper covers them and
		 * the scheduler serves them first. The band's queues wrote
		 * their ids in turn to one register that holds the last, so
		 * the earlier ones are unreferenced, and the list takes one.
		 */
		for (j = 3 * PPE_FLOW_SPREAD_QUEUES; j < p->ucast_count; j++) {
			struct l0_cfg c = {
				.queue = p->ucast_base + j,
				.port = p->port,
				.sp = p->sp_base + 1,
				.cpri = 1,
				.cdrr = p->cdrr_base + 2 * PPE_FLOW_SPREAD_QUEUES,
				.epri = 1,
				.edrr = p->cdrr_base + 2 * PPE_FLOW_SPREAD_QUEUES,
			};

			ppe_l0_entry_write(priv, &c);
		}

		/* Which multicast queue the port floods a frame onto is the
		 * frame's internal priority, clamped to the queues the port
		 * has: left at reset every priority resolves to the first.
		 */
		for (j = 0; j < 16; j++)
			regmap_write(priv->regmap,
				     PPE_QM_MCAST_PRI_MAP(p->port, j),
				     min_t(u8, j, p->mcast_count - 1));
	}
}

static void ppe_queues_gate(struct qca_ppe_priv *priv, u16 base, u8 count,
			    bool en)
{
	int i;

	for (i = 0; i < count; i++) {
		regmap_write(priv->regmap, PPE_QM_ENQ_OPR(base + i),
			     en ? 0 : PPE_ENQ_DISABLE);
		regmap_write(priv->regmap, PPE_TM_DEQ_DIS(base + i),
			     en ? 0 : PPE_DEQ_DIS);
	}
}

/* The flush is refused unless the queue's enqueue is already stopped; the
 * vendor stops its dequeue with it.
 */
static void ppe_queue_flush(struct qca_ppe_priv *priv, int port, u16 queue)
{
	u32 val;
	int ret;

	regmap_update_bits(priv->regmap, PPE_QM_FLUSH_CFG,
			   PPE_FLUSH_QID | PPE_FLUSH_DST_PORT |
			   PPE_FLUSH_ALL_QUEUES | PPE_FLUSH_BUSY,
			   FIELD_PREP(PPE_FLUSH_QID, queue) |
			   FIELD_PREP(PPE_FLUSH_DST_PORT, port) |
			   PPE_FLUSH_BUSY);

	ret = regmap_read_poll_timeout(priv->regmap, PPE_QM_FLUSH_CFG, val,
				       !(val & PPE_FLUSH_BUSY), 10, 10000);
	if (ret || !(val & PPE_FLUSH_STATUS))
		dev_warn(priv->ds.dev, "port %d: queue %u did not flush\n",
			 port, queue);
}

/* What a port that goes down leaves behind: the frames already queued for it
 * stay charged to its admission group, and with the fabric gated nothing
 * dequeues them. Stop each of the port's queues at both ends and flush it, and
 * the buffers come back at once; port_enable is what reopens the gates.
 */
void ppe_port_queues_enable(struct qca_ppe_priv *priv, int port, bool en)
{
	const struct port_l0_params *p = NULL;
	int i;

	p = ppe_port_l0(port);
	if (!p)
		return;

	ppe_queues_gate(priv, p->ucast_base, p->ucast_count, en);
	ppe_queues_gate(priv, p->mcast_base, p->mcast_count, en);

	if (en)
		return;

	/* The vendor drops the QM clock gate around its own flush to
	 * accelerate it, and restores it after.
	 */
	regmap_clear_bits(priv->regmap, PPE_CLK_GATING_CTRL,
			  PPE_QM_CLK_GATE_EN);

	for (i = 0; i < p->ucast_count; i++)
		ppe_queue_flush(priv, port, p->ucast_base + i);
	for (i = 0; i < p->mcast_count; i++)
		ppe_queue_flush(priv, port, p->mcast_base + i);

	regmap_set_bits(priv->regmap, PPE_CLK_GATING_CTRL, PPE_QM_CLK_GATE_EN);
}

struct ppe_qstats {
	struct qca_ppe_priv *priv;
	u8 **names;
	struct qca_ppe_mib_stats *st;
	int n;
};

/* The packet counts are 32 bits and the byte counts 40, and both wrap, so each
 * is folded at its own width like the MAC MIB.
 */
static __printf(4, 5) void ppe_qstat(struct ppe_qstats *q, u32 reg, bool bytes,
				     const char *fmt, ...)
{
	struct qca_ppe_mib_stats *s;
	u32 w[PPE_CNT_WORDS];
	va_list args;
	u64 cur;

	if (q->names) {
		char name[ETH_GSTRING_LEN];

		va_start(args, fmt);
		vsnprintf(name, sizeof(name), fmt, args);
		va_end(args);
		ethtool_puts(q->names, name);
	} else if (q->st &&
		   !regmap_bulk_read(q->priv->regmap, reg, w, ARRAY_SIZE(w))) {
		s = &q->st[q->n];
		cur = bytes ? ppe_entry_get(w, 32, 40) : w[0];
		s->total += (cur - s->last) &
			    (bytes ? GENMASK_ULL(39, 0) : U32_MAX);
		s->last = cur;
	}

	q->n++;
}

/* The frames a port's queues dropped on egress, as a 32-bit sum for the caller
 * to fold.
 */
u32 ppe_port_queue_drops(struct qca_ppe_priv *priv, int port)
{
	const struct port_l0_params *p = NULL;
	u32 w[PPE_CNT_WORDS], tx = 0;
	int i, t;

	p = ppe_port_l0(port);
	if (!p)
		return 0;

	for (i = 0; i < p->ucast_count; i++)
		for (t = 0; t < PPE_UNI_DROP_TYPES; t++) {
			regmap_bulk_read(priv->regmap,
					 PPE_QM_UNI_DROP_CNT(p->ucast_base + i,
							     t),
					 w, ARRAY_SIZE(w));
			tx += w[0];
		}
	for (i = 0; i < p->mcast_count; i++)
		for (t = 0; t < PPE_MUL_DROP_TYPES; t++) {
			regmap_bulk_read(priv->regmap,
					 PPE_QM_MUL_DROP_CNT(port, i, t),
					 w, ARRAY_SIZE(w));
			tx += w[0];
		}

	return tx;
}

/* A port's queue-side counters for ethtool -S: what each of its queues sent
 * and dropped by colour and, for a user port, what the buffer manager turned
 * away on ingress and the colours its meter painted. With @names it lists
 * them, with @st it folds them; it returns how many there are either way.
 */
int ppe_port_qstats(struct qca_ppe_priv *priv, int port, u8 **names,
		    struct qca_ppe_mib_stats *st)
{
	static const struct port_l0_params cpu = {
		.ucast_count = PPE_CPU_UCAST_QUEUES,
		.mcast_base = 256,
		.mcast_count = PPE_MUL_QUEUES_PORT,
	};
	static const char * const colour[] = { "green", "yellow", "red" };
	struct ppe_qstats q = { .priv = priv, .names = names, .st = st };
	const struct port_l0_params *p = port ? ppe_port_l0(port) : &cpu;
	int bm = PPE_BM_PHY_START + port - 1;
	int i, c;

	if (!p)
		return 0;

	for (i = 0; i < p->ucast_count; i++) {
		u32 queue = p->ucast_base + i;

		ppe_qstat(&q, PPE_QUEUE_TX_CNT_TBL(queue), false,
			  "tx_queue_%d_packets", i);
		ppe_qstat(&q, PPE_QUEUE_TX_CNT_TBL(queue), true,
			  "tx_queue_%d_bytes", i);
		for (c = 0; c < ARRAY_SIZE(colour); c++)
			ppe_qstat(&q, PPE_QM_UNI_DROP_CNT(queue, c), false,
				  "tx_queue_%d_wred_drop_%s", i, colour[c]);
		for (c = 0; c < ARRAY_SIZE(colour); c++)
			ppe_qstat(&q, PPE_QM_UNI_DROP_CNT(queue,
							  ARRAY_SIZE(colour) + c),
				  false, "tx_queue_%d_drop_%s", i, colour[c]);
	}

	for (i = 0; i < p->mcast_count; i++) {
		u32 queue = p->mcast_base + i;

		ppe_qstat(&q, PPE_QUEUE_TX_CNT_TBL(queue), false,
			  "tx_mcast_queue_%d_packets", i);
		ppe_qstat(&q, PPE_QUEUE_TX_CNT_TBL(queue), true,
			  "tx_mcast_queue_%d_bytes", i);
		for (c = 0; c < ARRAY_SIZE(colour); c++)
			ppe_qstat(&q, PPE_QM_MUL_DROP_CNT(port, i, c), false,
				  "tx_mcast_queue_%d_drop_%s", i, colour[c]);
	}

	if (!port)
		return q.n;

	if (bm <= priv->data->bm_phy_end) {
		ppe_qstat(&q, PPE_BM_DROP_STAT(bm), false, "rx_bm_drop");
		ppe_qstat(&q, PPE_BM_DROP_STAT(bm + PPE_BM_PORTS), false,
			  "rx_bm_fc_drop");
	}

	for (c = 0; c < ARRAY_SIZE(colour); c++)
		ppe_qstat(&q, PPE_PORT_METER_CNT(port, c), false,
			  "rx_police_%s", colour[c]);

	return q.n;
}

static void ppe_edma_ring_map_init(struct qca_ppe_priv *priv)
{
	int i;

	regmap_write(priv->regmap, PPE_TM_RING_Q_MAP(0), 0xf);
	for (i = 1; i < 10; i++)
		regmap_write(priv->regmap, PPE_TM_RING_Q_MAP(0) + i * 4, 0);

	regmap_write(priv->regmap, PPE_TM_RING_Q_MAP(3), 0xf0);
	for (i = 1; i < 10; i++)
		regmap_write(priv->regmap, PPE_TM_RING_Q_MAP(3) + i * 4, 0);

	regmap_write(priv->regmap, PPE_TM_RING_Q_MAP(1), 0xf00);
	for (i = 1; i < 10; i++)
		regmap_write(priv->regmap, PPE_TM_RING_Q_MAP(1) + i * 4, 0);

	for (i = 0; i < 10; i++)
		regmap_write(priv->regmap, PPE_TM_RING_Q_MAP(2) + i * 4, 0);
	regmap_write(priv->regmap, PPE_TM_RING_Q_MAP(2) + 4 * 4, 0xffff);
}

/* The precedence fields live in a register of their own on IPQ8074 and in the
 * second word of the port's MRU/MTU entry on IPQ6018, in a different order.
 * One lookup names the register and every field so that no caller has to know
 * which generation it is on.
 */
struct ppe_qos_prec {
	u32 reg;
	u32 dscp, pcp, preheader, flow, acl;
};

static struct ppe_qos_prec ppe_qos_prec(struct qca_ppe_priv *priv, int port)
{
	if (priv->data->type == PPE_TYPE_IPQ6018)
		return (struct ppe_qos_prec){
			.reg = PPE_MRU_MTU_CTRL(port,
					priv->data->mru_mtu_ctrl_stride) + 4,
			.dscp = PPE_MRU_QOS_DSCP_PREC,
			.pcp = PPE_MRU_QOS_PCP_PREC,
			.preheader = PPE_MRU_QOS_PREHEADER_PREC,
			.flow = PPE_MRU_QOS_FLOW_PREC,
			.acl = PPE_MRU_QOS_ACL_PREC,
		};

	return (struct ppe_qos_prec){
		.reg = PPE_PORT_QOS_CTRL(port),
		.dscp = PPE_QOS_DSCP_PREC,
		.pcp = PPE_QOS_PCP_PREC,
		.preheader = PPE_QOS_PREHEADER_PREC,
		.flow = PPE_QOS_FLOW_PREC,
		.acl = PPE_QOS_ACL_PREC,
	};
}

/* Which classifier decides a packet's priority is a precedence order per port,
 * and DCB's apptrust is that order in the other direction: the selectors a user
 * lists, most trusted first. Only the two this hardware can be told about are
 * offered - PCP and DSCP - and the classifiers a user cannot name keep the
 * ranking the driver gave them at probe.
 */
static const u8 ppe_apptrust_sel[] = { DCB_APP_SEL_PCP, IEEE_8021QAZ_APP_SEL_DSCP };

#define PPE_QOS_GROUP		0

static int ppe_apptrust_prec(struct qca_ppe_priv *priv, int port, u8 sel)
{
	struct ppe_qos_prec p = ppe_qos_prec(priv, port);
	u32 val, mask;

	regmap_read(priv->regmap, p.reg, &val);
	mask = sel == IEEE_8021QAZ_APP_SEL_DSCP ? p.dscp : p.pcp;

	return field_get(mask, val);
}

int qca_ppe_port_get_apptrust(struct dsa_switch *ds, int port, u8 *sel,
			      int *nsel)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	int dscp, pcp;

	dscp = ppe_apptrust_prec(priv, port, IEEE_8021QAZ_APP_SEL_DSCP);
	pcp = ppe_apptrust_prec(priv, port, DCB_APP_SEL_PCP);

	*nsel = 2;
	sel[0] = dscp > pcp ? IEEE_8021QAZ_APP_SEL_DSCP : DCB_APP_SEL_PCP;
	sel[1] = dscp > pcp ? DCB_APP_SEL_PCP : IEEE_8021QAZ_APP_SEL_DSCP;

	return 0;
}

int qca_ppe_port_set_apptrust(struct dsa_switch *ds, int port, const u8 *sel,
			      int nsel)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	struct ppe_qos_prec p = ppe_qos_prec(priv, port);
	u32 dscp = 0, pcp = 0;
	int i, j;

	/* A precedence of zero is a rank and not an off switch: measured, a port
	 * whose DSCP precedence is zero classifies by DSCP exactly as it does at
	 * one. This generation can order the two and cannot take either out of
	 * the running, so a list that leaves one out is refused rather than
	 * answered with a port that still trusts it.
	 */
	if (nsel != ARRAY_SIZE(ppe_apptrust_sel)) {
		dev_err(priv->ds.dev,
			"port %d: both selectors have to be listed; this hardware ranks them and cannot untrust one\n",
			port);
		return -EOPNOTSUPP;
	}

	/* Most trusted first. The two keep the band the other classifiers leave
	 * them - ACL, preheader and flow sit above both - so ordering them is a
	 * choice between one and zero rather than a rank that could collide.
	 */
	for (i = 0; i < nsel; i++) {
		for (j = 0; j < ARRAY_SIZE(ppe_apptrust_sel); j++)
			if (sel[i] == ppe_apptrust_sel[j])
				break;
		if (j == ARRAY_SIZE(ppe_apptrust_sel))
			return -EOPNOTSUPP;

		if (sel[i] == IEEE_8021QAZ_APP_SEL_DSCP)
			dscp = i ? 0 : 1;
		else
			pcp = i ? 0 : 1;
	}

	regmap_update_bits(priv->regmap, p.reg, p.dscp | p.pcp,
			   field_prep(p.dscp, dscp) | field_prep(p.pcp, pcp));

	return 0;
}

/* One DSCP table serves every port - the hardware has two of them and selects
 * between them per port, which is not the per-port mapping DCB describes, so
 * the driver keeps every port on the same one and tells DSA the mapping is
 * global.
 */
int qca_ppe_port_get_dscp_prio(struct dsa_switch *ds, int port, u8 dscp)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	u32 val;

	regmap_read(priv->regmap, PPE_DSCP_QOS_GROUP(PPE_QOS_GROUP, dscp),
		    &val);

	return FIELD_GET(PPE_QOS_INFO_PRI, val);
}

int qca_ppe_port_add_dscp_prio(struct dsa_switch *ds, int port, u8 dscp,
			       u8 prio)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);

	if (prio > PPE_QOS_MAX_PRI)
		return -ERANGE;

	regmap_update_bits(priv->regmap,
			   PPE_DSCP_QOS_GROUP(PPE_QOS_GROUP, dscp),
			   PPE_QOS_INFO_PRI,
			   FIELD_PREP(PPE_QOS_INFO_PRI, prio));

	return 0;
}

/* `dcb app replace` adds the new entry before deleting the old one, so a delete
 * naming a priority the table no longer holds is that ordering and not a
 * request to undo anything.
 */
int qca_ppe_port_del_dscp_prio(struct dsa_switch *ds, int port, u8 dscp,
			       u8 prio)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);

	if (qca_ppe_port_get_dscp_prio(ds, port, dscp) != prio)
		return 0;

	regmap_update_bits(priv->regmap,
			   PPE_DSCP_QOS_GROUP(PPE_QOS_GROUP, dscp),
			   PPE_QOS_INFO_PRI, 0);

	return 0;
}

/* Which classifier's internal priority wins when several offer one: the flow
 * table first, then the CPU preheader, ACL, DSCP and last a VLAN's PCP.
 */
static void ppe_qos_init(struct qca_ppe_priv *priv)
{
	int i;

	for (i = 0; i < PPE_NUM_PORTS; i++) {
		struct ppe_qos_prec p = ppe_qos_prec(priv, i);

		regmap_update_bits(priv->regmap, p.reg,
				   p.dscp | p.pcp | p.preheader | p.flow |
				   p.acl,
				   field_prep(p.flow, 4) |
				   field_prep(p.preheader, 3) |
				   field_prep(p.acl, 2) |
				   field_prep(p.dscp, 1) |
				   field_prep(p.pcp, 0));
	}

	/* Trusting PCP is only meaningful if the map behind it says something:
	 * it resets to zero, which would resolve every tagged frame to priority
	 * 0 and, because the classifier outranks DSCP once trusted, stop DSCP
	 * deciding as well. The table is indexed by PCP << 1 | DEI.
	 */
	for (i = 0; i < PPE_PCP_QOS_ENTRIES; i++)
		regmap_write(priv->regmap, PPE_PCP_QOS_GROUP(0, i),
			     FIELD_PREP(PPE_QOS_INFO_PRI, i >> 1));

	/* A flow entry names a profile, not a priority, so give the profiles
	 * the identity mapping and let the entry carry the number itself.
	 * Profile 0 is left at priority 0: it is what an entry given no
	 * priority holds, and leaving it there is what lets DSCP still decide
	 * those. The sparse list sits above the bands and takes its own.
	 */
	for (i = 1; i <= PPE_QOS_MAX_PRI; i++)
		regmap_write(priv->regmap, PPE_FLOW_QOS_GROUP(0, i),
			     FIELD_PREP(PPE_QOS_INFO_PRI, i));
	regmap_write(priv->regmap, PPE_FLOW_QOS_GROUP(0, PPE_QOS_SPARSE_PRI),
		     FIELD_PREP(PPE_QOS_INFO_PRI, PPE_QOS_SPARSE_PRI));
}

const struct psch_tdm_data cppe_psch_tdm_data = {
	.entries = cppe_psch_tdm,
	.num = ARRAY_SIZE(cppe_psch_tdm),
};

const struct psch_tdm_data hppe_psch_tdm_data = {
	.entries = hppe_psch_tdm,
	.num = ARRAY_SIZE(hppe_psch_tdm),
};

const struct bm_tdm_data cppe_bm_tdm_data = {
	.entries = cppe_bm_tdm,
	.num = ARRAY_SIZE(cppe_bm_tdm),
};

const struct bm_tdm_data hppe_bm_tdm_data = {
	.entries = hppe_bm_tdm,
	.num = ARRAY_SIZE(hppe_bm_tdm),
};

/* Out of reset the mask, seed and mix stages are zero, and the hash then
 * puts every flow in one bucket. The seed is fixed so that a flow keeps its
 * bucket across a reboot.
 */
static void ppe_rss_hash_init(struct qca_ppe_priv *priv)
{
	static const u32 mix[5] = { 0x13, 0xb, 0x13, 0xb, 0x13 };
	static const u32 fin[5] = { 0x205, 0x264, 0x227, 0x245, 0x201 };
	int i;

	regmap_write(priv->regmap, PPE_RSS_HASH_MASK, 0xfff);
	regmap_write(priv->regmap, PPE_RSS_HASH_SEED, 0x5eedc0de);
	for (i = 0; i < 11; i++)
		regmap_write(priv->regmap, PPE_RSS_HASH_MIX(i), mix[i % 2]);
	for (i = 0; i < 5; i++)
		regmap_write(priv->regmap, PPE_RSS_HASH_FIN(i), fin[i]);

	regmap_write(priv->regmap, PPE_RSS_HASH_MASK_IPV4, 0xfff);
	regmap_write(priv->regmap, PPE_RSS_HASH_SEED_IPV4, 0x5eedc0de);
	for (i = 0; i < 5; i++)
		regmap_write(priv->regmap, PPE_RSS_HASH_MIX_IPV4(i), mix[i]);
	for (i = 0; i < 5; i++)
		regmap_write(priv->regmap, PPE_RSS_HASH_FIN_IPV4(i), fin[i]);
}

/* Rate limiting. The port shaper meters what leaves a port and the port policer
 * meters what arrives on it; both are in the hardware datapath, which is the
 * whole point once a flow is offloaded and no qdisc on this box ever sees it
 * again.
 *
 * Both encode a rate the same way: a refresh count added to a token bucket once
 * every slot_time * 8 PPE clocks, in units of 1/token_unit byte, with the burst
 * as a bucket depth in units of 65536/token_unit bytes. The token unit is not a
 * choice to expose - the finest one whose two fields still hold the request is
 * the one that gets programmed, exactly as qca-ssdk picks it.
 */
#define PPE_SHAPER_SLOT		8
#define PPE_TOKEN_UNIT_MAX	16384
#define PPE_BUCKET_UNIT		65536
/* 12 byte inter-packet gap plus the 8 byte preamble and start delimiter: what
 * the wire costs per frame that the shaper is not otherwise shown.
 */
#define PPE_IPG_PREAMBLE_LEN	20

/* Every period the PPE derives from its own clock - the shaper and policer
 * refresh below - is wrong by whatever the board clocks the block at, so read
 * the rate rather than assuming one.
 */
unsigned long ppe_clk_rate(struct qca_ppe_priv *priv)
{
	return clk_get_rate(priv->ppe_clk);
}

int ppe_token_bucket(unsigned long clk, u32 slot, u64 rate_bps, u32 burst,
		     u32 cir_max, u32 cbs_max, u32 *cir, u32 *cbs)
{
	int sel;

	/* The refresh count is a u64 product, and a rate large enough to wrap
	 * it comes back out as a small one the loop would accept. Such a rate
	 * is out of range at every unit, so refuse it here rather than let it
	 * arrive as a plausible answer.
	 */
	if (rate_bps > div64_ul(U64_MAX, PPE_TOKEN_UNIT_MAX * (u64)slot))
		return -ERANGE;

	for (sel = 0; sel < 8; sel++) {
		u32 unit = PPE_TOKEN_UNIT_MAX >> (2 * sel);
		u64 c = div64_ul(rate_bps * unit * slot, clk);
		u64 b = mul_u32_u32(burst, unit) / PPE_BUCKET_UNIT;

		if (c > cir_max || b > cbs_max)
			continue;
		if (!c || !b)
			return -ERANGE;

		*cir = c;
		*cbs = b;
		return sel;
	}

	return -ERANGE;
}

/* A meter in packet mode charges a frame 128 times what byte mode charges a
 * byte, at every token unit, so a packet rate is programmed as the byte rate
 * of 128-byte frames. Returns 1 for packet mode, 0 for byte mode.
 */
#define PPE_METER_FRAME_BYTES	128

int ppe_police_rate(const struct flow_action_police *p, u64 *rate_bps,
		    u32 *burst)
{
	if (!p->rate_pkt_ps) {
		*rate_bps = p->rate_bytes_ps * BITS_PER_BYTE;
		*burst = p->burst;
		return 0;
	}

	if (p->rate_pkt_ps > U32_MAX ||
	    p->burst_pkt > U32_MAX / PPE_METER_FRAME_BYTES)
		return -ERANGE;

	*rate_bps = p->rate_pkt_ps * PPE_METER_FRAME_BYTES * BITS_PER_BYTE;
	*burst = p->burst_pkt * PPE_METER_FRAME_BYTES;
	return 1;
}

/* What one full frame costs on the wire for this port, which is what a token
 * bucket has to be able to hold and what a queue's floor is counted in.
 */
static u32 ppe_port_frame_len(struct qca_ppe_priv *priv, int port)
{
	struct dsa_port *dp = priv->ds.setup ?
			      dsa_to_port(&priv->ds, port) : NULL;
	struct net_device *dev = dp ? dp->user : NULL;

	return (dev ? dev->mtu : ETH_DATA_LEN) + ETH_HLEN + ETH_FCS_LEN;
}

#define PPE_AC_TARGET_US	1000
/* A queue that is the bottleneck cannot be shorter than a handful of full
 * frames and still keep a single flow at the rate it was shaped to: measured
 * on IPQ8074 under a 20 Mbit/s ceiling, two frames' worth of buffers costs a
 * third of the rate and eight frames' worth costs nothing. A frame is whatever
 * the port carries, so a jumbo port gets a jumbo floor.
 */
#define PPE_AC_MIN_FRAMES	8

/* The CPU port's third band: the queues priorities eight and up select
 * (ppe_qm_init()), on the L1 node cpu_port_rate shapes.
 */
#define PPE_CPU_PORT_DL_QUEUE	(2 * PPE_FLOW_SPREAD_QUEUES)
#define PPE_CPU_PORT_DL_NODE	1

static u32 ppe_ac_bufs(struct qca_ppe_priv *priv, int port, u64 rate_bps,
		       u32 limit, u32 ceiling)
{
	u32 bufs, min_bufs;

	min_bufs = DIV_ROUND_UP(ppe_port_frame_len(priv, port) *
				PPE_AC_MIN_FRAMES, PPE_BM_BUF_SIZE);

	if (limit)
		bufs = limit / PPE_BM_BUF_SIZE;
	else
		bufs = div64_u64(rate_bps * PPE_AC_TARGET_US,
				 BITS_PER_BYTE * PPE_BM_BUF_SIZE *
				 (u64)USEC_PER_SEC);

	return clamp_t(u32, bufs, min_bufs, ceiling);
}

static u32 ppe_ac_uni_static(struct qca_ppe_priv *priv, int port, u64 rate_bps,
			     u32 limit, u32 ceiling)
{
	return PPE_AC_EN | PPE_AC_FORCE_AC_EN |
	       FIELD_PREP(PPE_AC_SHARED_WEIGHT, 4) |
	       FIELD_PREP(PPE_AC_SHARED_CEILING,
			  ppe_ac_bufs(priv, port, rate_bps, limit, ceiling));
}

/* A static limit per queue gives a flow only the share of the depth its hash
 * queue holds, and a single TCP flow at a long RTT needs the whole depth: at
 * 50 Mbit/s and 92 ms a quarter of 50 ms of queue carries 26-31 Mbit/s of one
 * flow, the same 50 ms shared by the four queues 43-44. A bottleneck's queues
 * therefore share one admission group, sized to the depth asked for, and each
 * may take the largest dynamic share of what is free in it: about two thirds
 * when it holds the group alone, while together they stay within the group.
 * Group 0 keeps the unshaped queues, which leaves three groups; a bottleneck
 * that finds none splits its depth into static per-queue limits.
 *
 * A shaped port is a bottleneck of its own. The rate-limited classes of
 * several ports at the same depth are one: each carries a share of the same
 * download, such as every LAN port's download band below one WAN rate, so
 * their queues share a group, and the three groups go further.
 */
#define PPE_AC_GRP_PORT		0
#define PPE_AC_GRP_RATE		1

static u8 ppe_ac_grp_get(struct qca_ppe_priv *priv, int port, int kind,
			 u32 bufs)
{
	struct ppe_ac_grp *g = priv->ac_grp;
	u8 grp, cur = 0, free = 0;

	for (grp = 1; grp < PPE_AC_GROUPS; grp++)
		if (g[grp].kind == kind && (g[grp].ports & BIT(port)))
			cur = grp;

	/* A port's own group keeps its index across a change of depth. */
	if (cur && (kind == PPE_AC_GRP_PORT || g[cur].bufs == bufs) && bufs)
		goto write;

	if (cur && !(g[cur].ports &= ~BIT(port)))
		g[cur].bufs = 0;
	cur = 0;
	if (!bufs)
		return 0;

	for (grp = 1; grp < PPE_AC_GROUPS; grp++) {
		if (!g[grp].ports) {
			free = free ?: grp;
			continue;
		}
		if (kind == PPE_AC_GRP_RATE && g[grp].kind == kind &&
		    g[grp].bufs == bufs) {
			g[grp].ports |= BIT(port);
			return grp;
		}
	}
	if (!free)
		return 0;

	cur = free;
	g[cur].kind = kind;
	g[cur].ports = BIT(port);
write:
	g[cur].bufs = bufs;
	grp = cur;
	regmap_write(priv->regmap, PPE_QM_AC_GRP_W0(grp), 0);
	regmap_write(priv->regmap, PPE_QM_AC_GRP_W1(grp),
		     FIELD_PREP(PPE_AC_GRP_LIMIT, bufs));
	regmap_write(priv->regmap, PPE_QM_AC_GRP_W2(grp), 0);

	return grp;
}

static u32 ppe_ac_uni_bufs(u32 bufs)
{
	return PPE_AC_EN | PPE_AC_FORCE_AC_EN |
	       FIELD_PREP(PPE_AC_SHARED_WEIGHT, 4) |
	       FIELD_PREP(PPE_AC_SHARED_CEILING, bufs);
}

static u32 ppe_ac_uni_shared(struct qca_ppe_priv *priv, u8 grp, u32 bufs)
{
	return PPE_AC_EN | PPE_AC_FORCE_AC_EN | PPE_AC_SHARED_DYNAMIC |
	       FIELD_PREP(PPE_AC_GRP_ID, grp) |
	       FIELD_PREP(PPE_AC_SHARED_WEIGHT, FIELD_MAX(PPE_AC_SHARED_WEIGHT)) |
	       FIELD_PREP(PPE_AC_SHARED_CEILING, bufs);
}

/* A shaped port is the bottleneck by construction, so the standing queue lives
 * on its queues. Left as every queue is configured at probe - a dynamic limit
 * clamped at the SoC's ceiling, whose overrun asserts flow control rather than
 * dropping - the queue settles wherever the dynamic limit lands and the ceiling
 * has no effect at all: measured on IPQ8074 it holds around 250 buffers at any
 * ceiling from 400 down to 48. Enforcing the limit by dropping is what makes it
 * bind, and the depth to bind at is the one tbf carries in its limit, falling
 * back to one millisecond of the rate.
 */
static void __ppe_port_queue_limit_set(struct qca_ppe_priv *priv, int port)
{
	struct ppe_port_shaper *sh = &priv->shaper[port];
	u32 qbufs[PPE_QOS_MAX_PRI + 1] = {}, rate_bufs = 0, port_bufs = 0;
	const struct port_l0_params *p = NULL;
	u8 rate_grp, port_grp;
	int i, nport = 0;
	u32 w0;

	w0 = sh->rate_bps ? ppe_ac_uni_static(priv, port, sh->rate_bps,
					      sh->limit,
					      priv->data->qm_ceiling) :
			    ppe_ac_uni_port_default(priv);

	/* The CPU port owns every queue below the first user port's base, laid
	 * out by l0_port0[] rather than port_l0[]. The band cpu_port_rate
	 * shapes is a bottleneck the way a shaped port is, and without this it
	 * keeps the dynamic limit every queue is probed with - which the
	 * comment above this function explains does not bind.
	 */
	if (port == QCA_PPE_CPU_PORT) {
		u32 def = ppe_ac_uni_default(priv);

		/* Each band queue takes a quarter of the depth, as on a user
		 * port.
		 */
		w0 = sh->rate_bps ?
		     ppe_ac_uni_static(priv, port, sh->rate_bps,
				       sh->limit / PPE_FLOW_SPREAD_QUEUES,
				       priv->data->qm_ceiling) : def;

		for (i = 0; i < port_l0[0].ucast_base; i++)
			ppe_ac_uni_set(priv, i,
				       i >= PPE_CPU_PORT_DL_QUEUE &&
				       i < PPE_CPU_PORT_DL_QUEUE +
				       PPE_FLOW_SPREAD_QUEUES ? w0 : def);
		ppe_pause_update(priv);
		return;
	}

	p = ppe_port_l0(port);
	if (!p)
		return;

	for (i = 0; i < p->ucast_count; i++) {
		u64 rate = i < ARRAY_SIZE(sh->queue_rate) ? sh->queue_rate[i] : 0;

		/* A queue given a ceiling of its own is a bottleneck the same
		 * way a shaped port is, and a tighter one, so the standing
		 * queue forms there and is sized from that rate instead: ten
		 * milliseconds of it for each queue of the class, as the port
		 * the host is behind is given.
		 */
		if (rate) {
			qbufs[i] = ppe_ac_bufs(priv, port, rate,
					       div_u64(rate * 10,
						       BITS_PER_BYTE * 1000),
					       priv->data->qm_ceiling);
			rate_bufs += qbufs[i];
		} else if (sh->rate_bps) {
			nport++;
		}
	}

	/* Twelve class depths at the ceiling are more than the queue manager
	 * has buffers and more than a group's limit field holds.
	 */
	rate_bufs = min_t(u32, rate_bufs, priv->data->qm_total_buf);

	if (sh->rate_bps && nport)
		port_bufs = ppe_ac_bufs(priv, port, sh->rate_bps, sh->limit,
					PPE_FLOW_SPREAD_QUEUES *
					priv->data->qm_ceiling);

	rate_grp = ppe_ac_grp_get(priv, port, PPE_AC_GRP_RATE, rate_bufs);
	port_grp = ppe_ac_grp_get(priv, port, PPE_AC_GRP_PORT, port_bufs);

	for (i = 0; i < p->ucast_count; i++) {
		u64 rate = i < ARRAY_SIZE(sh->queue_rate) ? sh->queue_rate[i] : 0;
		u32 w = w0;

		if (rate)
			w = rate_grp ? ppe_ac_uni_shared(priv, rate_grp,
							 rate_bufs) :
				       ppe_ac_uni_bufs(qbufs[i]);
		else if (sh->rate_bps)
			w = port_grp ? ppe_ac_uni_shared(priv, port_grp,
							 port_bufs) :
				       ppe_ac_uni_bufs(DIV_ROUND_UP(port_bufs,
								    nport));

		ppe_ac_uni_set(priv, p->ucast_base + i, w);
	}

	ppe_pause_update(priv);
}

/* Whether the switch shapes a port's egress: a rate on the port or on any of
 * its bands.
 */
bool ppe_port_shaped(struct qca_ppe_priv *priv, int port)
{
	struct ppe_port_shaper *sh = &priv->shaper[port];
	int i;

	if (READ_ONCE(sh->rate_bps))
		return true;
	for (i = 0; i < ARRAY_SIZE(sh->queue_rate); i++)
		if (READ_ONCE(sh->queue_rate[i]))
			return true;

	return false;
}

/* A shaper's queue is where SQM drops, and a port that pauses its link when
 * its ingress buffers fill moves that queue into the device on the other end
 * instead: the client on an upload, the modem on a download. While anything on
 * the switch is shaped, no port asks its link to pause.
 */
void ppe_pause_update(struct qca_ppe_priv *priv)
{
	static DEFINE_MUTEX(lock);
	bool shaped = false;
	int port, bm;

	guard(mutex)(&lock);

	for (port = 0; port < PPE_NUM_PORTS; port++)
		shaped |= ppe_port_shaped(priv, port);

	for (port = 1; port < PPE_NUM_PORTS; port++) {
		bm = PPE_BM_PHY_START + port - 1;
		if (bm <= priv->data->bm_phy_end)
			regmap_write(priv->regmap, PPE_BM_FC_MODE(bm),
				     priv->port_tx_pause[port] && !shaped ?
				     PPE_BM_FC_EN : 0);
	}
}

/* The queue manager drops a frame only on arrival, against a limit in
 * buffers, so it can bound a queue but cannot tell a standing queue from a
 * burst: a limit deep enough for one flow over a long path is a standing
 * queue of that depth for every flow that fills it. CoDel tells them apart by
 * how long the queue has stayed above its target delay, and a shaped queue's
 * delay is its backlog over the rate it drains at, both of which the host
 * knows. So the host runs CoDel's control law on the counters and acts the
 * one way the hardware allows: when the law calls for a drop, each busy queue
 * of the bottleneck has its limit lowered to one frame under its depth for a
 * tick, which drops what arrives until the queue has sent that frame, and is
 * put back on the next. No packet reaches the host; a tick reads one register
 * per watched queue.
 *
 * The law runs once per bottleneck, on the backlog of all the queues that
 * share its shaper: that is the delay a frame entering any of them sees, and
 * one hashed queue's own depth swings too far between ticks to hold a state.
 * Every busy queue is squeezed at once because each holds different flows,
 * and a drop has to reach the flows that are filling the bottleneck.
 *
 * Ticks run only while a watched queue holds a full frame, and every
 * PPE_AQM_IDLE_MS otherwise.
 */
#define PPE_AQM_IDLE_MS		20

static uint ppe_aqm_tick_us = 2000;
module_param_named(aqm_tick_us, ppe_aqm_tick_us, uint, 0644);
MODULE_PARM_DESC(aqm_tick_us,
		 "Period of the queue AQM while a shaped queue is backlogged, 0 disables it");

static uint ppe_aqm_target_us = 5000;
module_param_named(aqm_target_us, ppe_aqm_target_us, uint, 0644);
MODULE_PARM_DESC(aqm_target_us, "Queue delay the AQM holds a shaped queue to");

static uint ppe_aqm_interval_us = 100000;
module_param_named(aqm_interval_us, ppe_aqm_interval_us, uint, 0644);
MODULE_PARM_DESC(aqm_interval_us,
		 "How long a shaped queue may stay above the target before the AQM drops");

/* A negative @group opens a new group for the queue, so that every group the
 * tick walks has a queue and a rate. Returns the group the queue went to, or
 * @group when it was not added.
 */
static int ppe_aqm_add(struct ppe_aqm *a, u16 queue, int group, u64 rate_bps,
		       u32 frame_len)
{
	struct ppe_aqm_queue *q;

	if (a->nqueues == PPE_AQM_QUEUES)
		return group;

	if (group < 0) {
		if (a->ngroups == PPE_AQM_GROUPS)
			return group;
		group = a->ngroups++;
		a->g[group] = (struct ppe_aqm_group){
			.rate_bps = rate_bps,
		};
	}

	q = &a->q[a->nqueues++];
	*q = (struct ppe_aqm_queue){
		.queue = queue,
		.group = group,
		.frame_bufs = DIV_ROUND_UP(frame_len, PPE_BM_BUF_SIZE),
	};

	return group;
}

/* Put every squeezed queue back to its configured limit. */
static void ppe_aqm_release(struct qca_ppe_priv *priv)
{
	struct ppe_aqm *a = &priv->aqm;
	int i;

	for (i = 0; i < a->nqueues; i++) {
		if (!a->q[i].squeezed)
			continue;
		ppe_ac_uni_write(priv, a->q[i].queue,
				 priv->ac_w0[a->q[i].queue]);
		a->q[i].squeezed = false;
	}
}

/* Which queues are bottlenecks follows from the shapers, so the list is
 * rebuilt whenever a queue's limit is. A queue with a red of its own is the
 * red's, and the sparse list never builds a standing queue.
 */
static void ppe_aqm_rebuild(struct qca_ppe_priv *priv)
{
	struct ppe_aqm *a = &priv->aqm;
	struct dsa_port *dp;
	int i, j, g = -1;

	lockdep_assert_held(&a->lock);

	ppe_aqm_release(priv);
	a->nqueues = 0;
	a->ngroups = 0;

	if (priv->shaper[QCA_PPE_CPU_PORT].rate_bps)
		for (i = 0; i < PPE_FLOW_SPREAD_QUEUES; i++)
			g = ppe_aqm_add(a, PPE_CPU_PORT_DL_QUEUE + i, g,
					priv->shaper[QCA_PPE_CPU_PORT].rate_bps,
					ppe_port_frame_len(priv,
							   QCA_PPE_CPU_PORT));

	/* Before the switch registers and after it goes, there is no tree. DSA
	 * leaves a pointer to the freed one in ds.dst.
	 */
	if (!priv->ds.setup)
		goto out;

	dsa_switch_for_each_user_port(dp, &priv->ds) {
		int port = dp->index, port_group = -1;
		struct ppe_port_shaper *sh = &priv->shaper[port];
		const struct port_l0_params *p = ppe_port_l0(port);
		u32 frame = ppe_port_frame_len(priv, port);

		if (!p)
			continue;

		/* A band's queues drain through its class's node when it has
		 * a rate, and through the port's shaper otherwise.
		 */
		for (j = 0; j < 3; j++) {
			u16 first = j * PPE_FLOW_SPREAD_QUEUES;
			u64 rate = sh->queue_rate[first];

			g = -1;
			if (!rate) {
				if (!sh->rate_bps)
					continue;
				rate = sh->rate_bps;
				g = port_group;
			}

			for (i = first; i < first + PPE_FLOW_SPREAD_QUEUES &&
			     i < p->ucast_count; i++)
				if (!priv->red_max[p->ucast_base + i])
					g = ppe_aqm_add(a, p->ucast_base + i,
							g, rate, frame);

			if (!sh->queue_rate[first])
				port_group = g;
		}
	}

out:
	wake_up(&a->wait);
}

static void ppe_port_queue_limit_set(struct qca_ppe_priv *priv, int port)
{
	guard(mutex)(&priv->aqm.lock);

	__ppe_port_queue_limit_set(priv, port);
	ppe_aqm_rebuild(priv);
}

static u64 ppe_aqm_control_law(u64 t, u32 count)
{
	/* interval / sqrt(count), with eight fractional bits in the root */
	return t + div_u64((u64)ppe_aqm_interval_us * NSEC_PER_USEC * 256,
			   int_sqrt((unsigned long)count << 16));
}

/* Drop what arrives at each busy queue of group @g until it has sent one
 * frame. CoDel leaves a queue of one frame alone, and so does a limit that
 * could not drop without emptying it.
 */
static void ppe_aqm_squeeze(struct qca_ppe_priv *priv, u8 g, const u32 *depth)
{
	struct ppe_aqm *a = &priv->aqm;
	int i;

	for (i = 0; i < a->nqueues; i++) {
		struct ppe_aqm_queue *q = &a->q[i];

		if (q->group != g || depth[i] <= 2 * q->frame_bufs)
			continue;

		ppe_ac_uni_write(priv, q->queue,
				 ppe_ac_uni_bufs(depth[i] - q->frame_bufs));
		q->squeezed = true;
		q->squeezes++;
		a->squeezes++;
	}
	a->g[g].drops++;
}

static bool ppe_aqm_tick(struct qca_ppe_priv *priv, u64 now)
{
	u32 gsum[PPE_AQM_GROUPS] = {}, depth[PPE_AQM_QUEUES], val;
	u32 gframe[PPE_AQM_GROUPS] = {};
	struct ppe_aqm *a = &priv->aqm;
	u64 target = (u64)ppe_aqm_target_us * NSEC_PER_USEC;
	u64 interval = (u64)ppe_aqm_interval_us * NSEC_PER_USEC;
	bool busy = false;
	int i;

	for (i = 0; i < a->nqueues; i++) {
		struct ppe_aqm_queue *q = &a->q[i];

		regmap_read(priv->regmap, PPE_QM_AC_UNI_CNT(q->queue), &val);
		depth[i] = FIELD_GET(PPE_AC_UNI_PEND_CNT, val);
		gsum[q->group] += depth[i];
		gframe[q->group] = q->frame_bufs;
		busy |= depth[i] >= q->frame_bufs;

		if (q->squeezed) {
			ppe_ac_uni_write(priv, q->queue, priv->ac_w0[q->queue]);
			q->squeezed = false;
		}
	}

	for (i = 0; i < a->ngroups; i++) {
		struct ppe_aqm_group *g = &a->g[i];
		u64 delay;
		bool ok;

		delay = div64_u64((u64)gsum[i] * PPE_BM_BUF_SIZE * BITS_PER_BYTE *
				  NSEC_PER_SEC, g->rate_bps);

		if (delay < target || gsum[i] <= gframe[i]) {
			g->first_above = 0;
			g->dropping = false;
			continue;
		}

		if (!g->first_above) {
			g->first_above = now + interval;
			continue;
		}
		ok = now >= g->first_above;

		if (g->dropping) {
			if (!ok) {
				g->dropping = false;
			} else if (now >= g->drop_next) {
				ppe_aqm_squeeze(priv, i, depth);
				g->count++;
				g->drop_next = ppe_aqm_control_law(g->drop_next,
								   g->count);
			}
		} else if (ok) {
			u32 delta = g->count - g->lastcount;

			ppe_aqm_squeeze(priv, i, depth);
			g->dropping = true;
			/* Resume near the rate that last held the queue, as
			 * CoDel does when it re-enters the dropping state soon.
			 */
			g->count = delta > 1 &&
				   now - g->drop_next < 16 * interval ?
				   delta : 1;
			g->lastcount = g->count;
			g->drop_next = ppe_aqm_control_law(now, g->count);
		}
	}

	return busy;
}

/* Wait out a tick. The thread is asleep, not blocked on anything, so it sleeps
 * in TASK_IDLE: usleep_range() and msleep() sleep in TASK_UNINTERRUPTIBLE, which
 * counts as one task on the load average for as long as any queue is watched.
 * A wakeup ends the sleep early, where usleep_range() and msleep() sleep on
 * until the time is up, so kthread_stop() does not wait out a tick.
 */
static void ppe_aqm_sleep(u64 us, u64 slack_us)
{
	ktime_t t = us * NSEC_PER_USEC;

	set_current_state(TASK_IDLE);
	if (kthread_should_stop()) {
		__set_current_state(TASK_RUNNING);
		return;
	}
	schedule_hrtimeout_range(&t, slack_us * NSEC_PER_USEC, HRTIMER_MODE_REL);
}

static int ppe_aqm_thread(void *data)
{
	struct qca_ppe_priv *priv = data;
	struct ppe_aqm *a = &priv->aqm;

	while (!kthread_should_stop()) {
		uint tick = READ_ONCE(ppe_aqm_tick_us);
		bool busy = false;
		u64 now;

		/* The period is a module parameter nothing announces a change
		 * of, so an idle wait looks again every second.
		 */
		if (!READ_ONCE(a->nqueues) || !tick) {
			scoped_guard(mutex, &a->lock)
				ppe_aqm_release(priv);
			wait_event_interruptible_timeout(a->wait,
							 kthread_should_stop() ||
							 (READ_ONCE(a->nqueues) &&
							  READ_ONCE(ppe_aqm_tick_us)), HZ);
			continue;
		}

		scoped_guard(mutex, &a->lock) {
			now = ktime_get_ns();
			busy = ppe_aqm_tick(priv, now);
			a->ticks++;
			a->busy_ns += ktime_get_ns() - now;
		}

		if (busy)
			ppe_aqm_sleep(tick, tick / 8);
		else
			ppe_aqm_sleep(PPE_AQM_IDLE_MS * USEC_PER_MSEC,
				      PPE_AQM_IDLE_MS * USEC_PER_MSEC / 8);
	}

	guard(mutex)(&a->lock);
	ppe_aqm_release(priv);
	a->nqueues = 0;

	return 0;
}

int ppe_aqm_show(struct seq_file *s, void *unused)
{
	struct qca_ppe_priv *priv = s->private;
	struct ppe_aqm *a = &priv->aqm;
	int i;

	guard(mutex)(&a->lock);

	seq_printf(s, "ticks %llu squeezes %llu busy_ns %llu target_us %u interval_us %u tick_us %u\n",
		   a->ticks, a->squeezes, a->busy_ns, ppe_aqm_target_us,
		   ppe_aqm_interval_us, ppe_aqm_tick_us);
	for (i = 0; i < a->ngroups; i++) {
		const struct ppe_aqm_group *g = &a->g[i];

		seq_printf(s, "group %2u rate %llu drops %llu count %u%s\n", i,
			   g->rate_bps, g->drops, g->count,
			   g->dropping ? " dropping" : "");
	}
	for (i = 0; i < a->nqueues; i++) {
		const struct ppe_aqm_queue *q = &a->q[i];

		seq_printf(s, "queue %3u group %2u squeezes %llu\n", q->queue,
			   q->group, q->squeezes);
	}

	return 0;
}

/* A rate of zero takes the shaper down. Its credit goes with it: a bucket left
 * negative from the old rate would hold the port off for as long as it takes
 * the new one to refill it.
 */
static int ppe_port_shaper_set(struct qca_ppe_priv *priv, int port,
			       u64 rate_bps, u32 burst)
{
	u32 cir = 0, cbs = 0;
	unsigned long clk;
	int sel = 0;

	if (rate_bps) {
		clk = ppe_clk_rate(priv);
		if (!clk)
			return -ENODEV;

		sel = ppe_token_bucket(clk, PPE_SHAPER_SLOT, rate_bps, burst,
				       FIELD_MAX(PPE_PSCH_SHP_CIR),
				       FIELD_MAX(PPE_PSCH_SHP_CBS),
				       &cir, &cbs);
		if (sel < 0) {
			dev_err(priv->ds.dev,
				"port %d: %llu bit/s burst %u bytes is outside the shaper's range\n",
				port, rate_bps, burst);
			return sel;
		}
	}

	regmap_write(priv->regmap, PPE_TM_PSCH_SHP_CFG_W0(port),
		     FIELD_PREP(PPE_PSCH_SHP_CIR, cir) |
		     FIELD_PREP(PPE_PSCH_SHP_CBS, cbs));
	regmap_write(priv->regmap, PPE_TM_PSCH_SHP_CFG_W1(port),
		     FIELD_PREP(PPE_PSCH_SHP_TOKEN_UNIT, sel) |
		     (rate_bps ? PPE_PSCH_SHP_EN : 0));

	if (!rate_bps) {
		regmap_write(priv->regmap, PPE_TM_PSCH_SHP_CREDIT(port), 0);
		regmap_write(priv->regmap, PPE_TM_PSCH_SHP_SIGN(port), 0);
	}

	priv->shaper[port].rate_bps = rate_bps;
	if (!rate_bps)
		priv->shaper[port].limit = 0;
	ppe_port_queue_limit_set(priv, port);

	return 0;
}

/* Metering mode 1 is RFC 2697: one rate, one bucket, and everything the
 * committed burst cannot hold is red. Leaving the excess burst at zero is what
 * makes red mean "over the rate" rather than "over the excess rate", and red is
 * dropped by the reset value of the violate command.
 */
static int ppe_port_policer_set(struct qca_ppe_priv *priv, int port,
				u64 rate_bps, u32 burst, bool pkt)
{
	u32 cir = 0, cbs = 0;
	unsigned long clk;
	int sel = 0;

	if (rate_bps) {
		clk = ppe_clk_rate(priv);
		if (!clk)
			return -ENODEV;

		sel = ppe_token_bucket(clk, PPE_POLICER_SLOT, rate_bps, burst,
				       FIELD_MAX(PPE_METER_CIR_HI) << 3 |
				       FIELD_MAX(PPE_METER_CIR_LO),
				       FIELD_MAX(PPE_METER_CBS),
				       &cir, &cbs);
		if (sel < 0) {
			dev_err(priv->ds.dev,
				"port %d: %llu bit/s burst %u bytes is outside the policer's range\n",
				port, rate_bps, burst);
			return sel;
		}
	}

	/* The entry spans four words and takes effect on the last one, so it is
	 * written in address order like every other multi-word PPE table.
	 */
	regmap_write(priv->regmap, PPE_PORT_METER_W0(port),
		     (rate_bps ? PPE_METER_EN : 0) |
		     PPE_METER_MODE |
		     FIELD_PREP(PPE_METER_FRAME_TYPE,
				FIELD_MAX(PPE_METER_FRAME_TYPE)) |
		     FIELD_PREP(PPE_METER_TOKEN_UNIT, sel) |
		     (pkt ? PPE_METER_UNIT : 0) |
		     FIELD_PREP(PPE_METER_CBS, cbs) |
		     FIELD_PREP(PPE_METER_CIR_LO, cir));
	regmap_write(priv->regmap, PPE_PORT_METER_W1(port),
		     FIELD_PREP(PPE_METER_CIR_HI, cir >> 3));
	regmap_write(priv->regmap, PPE_PORT_METER_W2(port), 0);
	regmap_write(priv->regmap, PPE_PORT_METER_W3(port), 0);

	/* Credit outlives the rate that filled it: what a re-armed meter would
	 * spend on its first frames was bought at a rate the port has lost.
	 */
	if (!rate_bps) {
		regmap_write(priv->regmap, PPE_PORT_METER_CRDT(port), 0);
		regmap_write(priv->regmap, PPE_PORT_METER_CRDT(port) + 0x4, 0);
	}

	return 0;
}

int qca_ppe_port_policer_add(struct dsa_switch *ds, int port,
			     const struct flow_action_police *policer,
			     struct netlink_ext_ack *extack)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	u64 rate_bps;
	u32 burst;
	int pkt;

	/* One rate, one burst, drop on red is all this meter has. Everything
	 * else the police action can carry is refused rather than dropped on
	 * the floor: a filter that asked for pass on exceed and got drop
	 * would report offloaded and police something other than what it says.
	 */
	if (!policer->rate_bytes_ps == !policer->rate_pkt_ps ||
	    policer->peakrate_bytes_ps || policer->avrate ||
	    policer->exceed.act_id != FLOW_ACTION_DROP ||
	    (policer->notexceed.act_id != FLOW_ACTION_PIPE &&
	     policer->notexceed.act_id != FLOW_ACTION_ACCEPT)) {
		NL_SET_ERR_MSG_MOD(extack, "the meter is one byte or packet rate, one burst and drop on red");
		return -EOPNOTSUPP;
	}

	pkt = ppe_police_rate(policer, &rate_bps, &burst);
	if (pkt < 0) {
		NL_SET_ERR_MSG_MOD(extack, "the rate and burst are outside the meter's range");
		return pkt;
	}

	/* The meter counts the frame the port puts on the wire, so a link
	 * layer the filter wants accounted on top of it goes in the port's
	 * compensation length, which already carries the checksum.
	 */
	if (ETH_FCS_LEN + policer->overhead > FIELD_MAX(PPE_CMPST_LENGTH)) {
		NL_SET_ERR_MSG_MOD(extack, "larger than the port's compensation length field");
		return -EOPNOTSUPP;
	}

	regmap_write(priv->regmap, PPE_POLICER_CMPST_LEN(port),
		     FIELD_PREP(PPE_CMPST_LENGTH,
				ETH_FCS_LEN + policer->overhead));

	return ppe_port_policer_set(priv, port, rate_bps, burst, pkt);
}

void qca_ppe_port_policer_del(struct dsa_switch *ds, int port)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);

	regmap_write(priv->regmap, PPE_POLICER_CMPST_LEN(port),
		     FIELD_PREP(PPE_CMPST_LENGTH, ETH_FCS_LEN));
	ppe_port_policer_set(priv, port, 0, 0, false);
}

/* The counters a shaped port can answer with are the MAC's own transmit MIB and
 * the port's egress drop counter, which is where the queue limit above lands.
 * They are free-running, so what tc is handed is the delta since it last asked.
 */
static void ppe_port_tx_counters(struct qca_ppe_priv *priv, int port,
				 u64 *bytes, u32 *pkts, u32 *drops)
{
	regmap_read(priv->regmap, PPE_PORT_TX_DROP_CNT(port), drops);

	*bytes = ppe_mib_read(priv, port, PPE_MIB_TXBYTE_L);
	*pkts = ppe_mib_read(priv, port, PPE_MIB_TXUNI) +
		ppe_mib_read(priv, port, PPE_MIB_TXBROAD) +
		ppe_mib_read(priv, port, PPE_MIB_TXMULTI);
}

/* What the host sent through the port's qdisc, which counts it itself. */
static void ppe_port_host_tx(struct qca_ppe_priv *priv, int port, u64 *bytes,
			     u64 *pkts)
{
	struct net_device *dev = dsa_to_port(&priv->ds, port)->user;
	struct rtnl_link_stats64 sw = {};

	if (dev)
		dev_fetch_sw_netstats(&sw, dev->tstats);
	*bytes = sw.tx_bytes;
	*pkts = sw.tx_packets;
}

static void ppe_port_shaper_base(struct qca_ppe_priv *priv, int port)
{
	struct ppe_port_shaper *sh = &priv->shaper[port];

	ppe_port_tx_counters(priv, port, &sh->base_bytes, &sh->base_pkts,
			     &sh->base_drops);
	ppe_port_host_tx(priv, port, &sh->base_host_bytes,
			 &sh->base_host_pkts);
	sh->base_backlog = 0;
}

static u32 ppe_port_backlog(struct qca_ppe_priv *priv, int port)
{
	const struct port_l0_params *p = NULL;
	u32 val, bufs = 0;
	int i;

	p = ppe_port_l0(port);
	if (!p)
		return 0;

	for (i = 0; i < p->ucast_count; i++) {
		regmap_read(priv->regmap, PPE_QM_AC_UNI_CNT(p->ucast_base + i),
			    &val);
		bufs += FIELD_GET(PPE_AC_UNI_PEND_CNT, val);
	}
	for (i = 0; i < p->mcast_count; i++) {
		regmap_read(priv->regmap,
			    PPE_QM_AC_MUL_CNT(p->mcast_base + i -
					      PPE_L0_UCAST_QUEUES), &val);
		bufs += FIELD_GET(PPE_AC_MUL_PEND_CNT, val);
	}

	return bufs * PPE_BM_BUF_SIZE;
}

static void ppe_port_shaper_stats(struct qca_ppe_priv *priv, int port,
				  struct tc_qopt_offload_stats *stats)
{
	struct ppe_port_shaper *sh = &priv->shaper[port];
	u64 bytes, host_bytes, host_pkts, db, dhb;
	u32 pkts, drops, backlog, dp, dhp;

	ppe_port_tx_counters(priv, port, &bytes, &pkts, &drops);
	ppe_port_host_tx(priv, port, &host_bytes, &host_pkts);

	/* The qdisc's backlog is a gauge the software path also moves. */
	backlog = ppe_port_backlog(priv, port);
	stats->qstats->backlog += backlog - sh->base_backlog;
	sh->base_backlog = backlog;

	/* The packet and drop counters are 32 bits wide and wrap, so their
	 * deltas are taken in their own width. The MAC also sends what the
	 * host put through the qdisc, which the qdisc has counted already; a
	 * host frame the switch dropped is in the host's count and not the
	 * MAC's, so the difference is floored at zero.
	 */
	db = bytes - sh->base_bytes;
	dp = pkts - sh->base_pkts;
	dhb = host_bytes - sh->base_host_bytes;
	dhp = host_pkts - sh->base_host_pkts;
	_bstats_update(stats->bstats, db > dhb ? db - dhb : 0,
		       dp > dhp ? dp - dhp : 0);
	stats->qstats->drops += (u32)(drops - sh->base_drops);

	sh->base_bytes = bytes;
	sh->base_pkts = pkts;
	sh->base_drops = drops;
	sh->base_host_bytes = host_bytes;
	sh->base_host_pkts = host_pkts;
}

/* The port scheduler serves the port's queues strictly, so a class that never
 * runs dry starves every class below it, and the only thing on this silicon
 * that can bound one is a shaper on the scheduler node the class hangs off.
 * mqprio is where a class names a rate, and it names the queues the class
 * spans as well, which is the choice the hardware offers: a class of one queue
 * is that queue's own L0 node, and a class spanning every queue an L1 node
 * serves is that node. Both at once is a tree, which is what htb offload is
 * for, and nothing here has asked for one.
 */
#define PPE_L0_SHAPER_SLOT	300
#define PPE_L1_SHAPER_SLOT	64

/* A node offers its parent two inputs, committed and excess, and arming the
 * committed bucket alone is not a ceiling: the excess input carries whatever
 * the committed bucket refuses, unmetered, at the same priority, so the node
 * passes line rate with its committed credit pegged negative. A ceiling alone
 * is both buckets - the rate in the committed one and the excess one armed
 * empty. A floor is the committed bucket and a ceiling above it the excess
 * one holding the difference; a floor alone leaves the excess unmetered. The
 * two buckets share one token unit, the one the faster of them needs.
 *
 * The port serves every committed input ahead of every excess one, so where
 * any sibling has a floor, a class without one must send only as excess
 * (@floor): its committed bucket armed empty, its ceiling in the excess one.
 */
static int ppe_node_shaper_words(unsigned long clk, u32 slot, u64 min_bps,
				 u64 max_bps, u32 burst, bool floor, u32 *w)
{
	u64 c = floor ? min_bps : min_bps ?: max_bps;
	u64 e = max_bps && (floor || min_bps) ? max_bps - min_bps : 0;
	u32 hi, lo, bs;
	int sel = 0;

	memset(w, 0, 3 * sizeof(*w));
	if (!c && !e) {
		if (floor)
			w[2] = PPE_SHP_C_EN;
		return 0;
	}

	sel = ppe_token_bucket(clk, slot, max(c, e), burst,
			       FIELD_MAX(PPE_SHP_CIR), FIELD_MAX(PPE_SHP_CBS),
			       &hi, &bs);
	if (sel < 0)
		return sel;

	lo = div64_ul(min(c, e) * (PPE_TOKEN_UNIT_MAX >> (2 * sel)) * slot,
		      clk);
	if (min(c, e) && !lo)
		return -ERANGE;

	w[0] = FIELD_PREP(PPE_SHP_CIR, c >= e ? hi : lo) |
	       FIELD_PREP(PPE_SHP_CBS, bs);
	if (e)
		w[1] = FIELD_PREP(PPE_SHP_CIR, c >= e ? lo : hi) |
		       FIELD_PREP(PPE_SHP_CBS, bs);
	w[2] = FIELD_PREP(PPE_SHP_TOKEN_UNIT, sel) | PPE_SHP_C_EN |
	       (max_bps ? PPE_SHP_E_EN : 0);

	return 0;
}

static int ppe_node_shaper_set(struct qca_ppe_priv *priv, u32 cfg, u32 credit,
			       u32 slot, u64 min_bps, u64 rate_bps, u32 burst,
			       bool floor)
{
	unsigned long clk = 0;
	u32 w[3];
	int ret;

	if (min_bps || rate_bps) {
		clk = ppe_clk_rate(priv);
		if (!clk)
			return -ENODEV;
	}

	ret = ppe_node_shaper_words(clk, slot, min_bps, rate_bps, burst, floor,
				    w);
	if (ret)
		return ret;

	regmap_write(priv->regmap, cfg, w[0]);
	regmap_write(priv->regmap, cfg + 0x4, w[1]);
	regmap_write(priv->regmap, cfg + 0x8, w[2]);

	/* Credit outlives the rate that filled it, and a bucket left negative
	 * holds the node off until the new rate has refilled it.
	 */
	regmap_write(priv->regmap, credit, 0);
	regmap_write(priv->regmap, credit + 0x4, 0);

	return 0;
}

static int ppe_l1_node(int port, u8 group)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(l1_cfg); i++)
		if (l1_cfg[i].port == port && l1_cfg[i].pri == group)
			return l1_cfg[i].index;

	return -ENOENT;
}

static void ppe_port_shapers_clear(struct qca_ppe_priv *priv,
				   const struct port_l0_params *p)
{
	struct ppe_port_shaper *sh = &priv->shaper[p->port];
	int i, node;

	for (i = 0; i < p->ucast_count; i++)
		ppe_node_shaper_set(priv, PPE_TM_L0_SHP_CFG(p->ucast_base + i),
				    PPE_TM_L0_SHP_CREDIT(p->ucast_base + i),
				    PPE_L0_SHAPER_SLOT, 0, 0, 0, false);

	for (i = 0; (node = ppe_l1_node(p->port, i)) >= 0; i++)
		ppe_node_shaper_set(priv, PPE_TM_L1_SHP_CFG(node),
				    PPE_TM_L1_SHP_CREDIT(node),
				    PPE_L1_SHAPER_SLOT, 0, 0, 0, false);

	memset(sh->queue_rate, 0, sizeof(sh->queue_rate));
	ppe_port_queue_limit_set(priv, p->port);
}

/* A sender's bursts leave a class's queues empty between them, and a bucket of
 * one frame forfeits every token that accrues while they are: measured on
 * IPQ8074, a class shaped to 305 Mbit/s carried 226-268 Mbit/s of a TCP
 * download with one frame of burst and 278-284 Mbit/s with ten milliseconds
 * of its rate, with the same latency under load. Ten milliseconds is also the
 * burst cpu_port_rate gets.
 */
static u32 ppe_class_burst(struct qca_ppe_priv *priv, int port,
			   const struct ppe_class_shaper *c)
{
	u64 bps = max(c->min_bps, c->rate_bps);

	return max_t(u64, ppe_port_frame_len(priv, port),
		     div_u64(bps * 10, BITS_PER_BYTE * 1000));
}

/* Where a class's rate goes: one queue's own node, or the node a whole group of
 * them hangs off. Nothing is programmed from here - the caller wants every
 * class checked before any of them is committed.
 */
static int ppe_class_node(int port, u16 base, u16 offset, u16 count,
			  struct ppe_class_shaper *out)
{
	u8 group, span;
	int node;

	if (count == 1) {
		out->cfg = PPE_TM_L0_SHP_CFG(base + offset);
		out->credit = PPE_TM_L0_SHP_CREDIT(base + offset);
		out->slot = PPE_L0_SHAPER_SLOT;
		return 0;
	}

	/* The queues an L1 node serves are decided at probe: PPE_MAX_SP_PRI of
	 * them, less what the priority ceiling takes off the last node. A class
	 * that spans part of a node has no shaper of its own to be given.
	 */
	group = offset / PPE_MAX_SP_PRI;
	span = min_t(u8, PPE_MAX_SP_PRI,
		     PPE_QOS_MAX_PRI + 1 - group * PPE_MAX_SP_PRI);
	node = ppe_l1_node(port, group);

	if (node < 0 || offset % PPE_MAX_SP_PRI || count != span)
		return -EINVAL;

	out->cfg = PPE_TM_L1_SHP_CFG(node);
	out->credit = PPE_TM_L1_SHP_CREDIT(node);
	out->slot = PPE_L1_SHAPER_SLOT;

	return 0;
}

int qca_ppe_setup_tc_mqprio(struct qca_ppe_priv *priv, int port,
			    struct tc_mqprio_qopt_offload *qopt)
{
	struct ppe_class_shaper prog[PPE_QOS_MAX_PRI + 1] = { };
	const struct tc_mqprio_qopt *q = &qopt->qopt;
	struct net_device *dev = dsa_to_port(&priv->ds, port)->user;
	const struct port_l0_params *p = NULL;
	unsigned long clk;
	bool floor = false;
	int i, tc;

	p = ppe_port_l0(port);
	if (!p)
		return -EOPNOTSUPP;

	/* A replacing qdisc programs the port before the one it replaces is
	 * destroyed, and that removal names no qdisc, so it must not undo the
	 * replacement.
	 */
	if (qopt->preemptible_tcs) {
		NL_SET_ERR_MSG_MOD(qopt->extack,
				   "the port has no frame preemption");
		return -EOPNOTSUPP;
	}

	if (!q->num_tc && priv->shaper[port].mqprio_users > 1) {
		priv->shaper[port].mqprio_users--;
		return 0;
	}

	/* Nothing below touches the hardware: a request that turns out to be
	 * unbuildable half way through would otherwise leave the port with its
	 * shapers already cleared under a qdisc the qdisc layer keeps.
	 */
	if (q->num_tc > PPE_QOS_MAX_PRI + 1) {
		dev_err(priv->ds.dev,
			"port %d: %u classes, the port has %d priorities to give\n",
			port, q->num_tc, PPE_QOS_MAX_PRI + 1);
		return -EINVAL;
	}

	clk = ppe_clk_rate(priv);
	if (q->num_tc && !clk)
		return -ENODEV;

	/* Which queue a packet leaves on is the internal priority a classifier
	 * gave it, never the class the transmit queue it came from belongs to:
	 * the priority selects a band and the flow hash a queue in it
	 * (ppe_qm_init()). A map whose class does not own the whole band its
	 * priority selects describes something this hardware will not do.
	 */
	for (i = 0; q->num_tc && i <= PPE_QOS_MAX_PRI; i++) {
		u16 first = min(i / PPE_FLOW_SPREAD_QUEUES, 2) *
			    PPE_FLOW_SPREAD_QUEUES;

		tc = q->prio_tc_map[i];

		if (tc >= q->num_tc || first < q->offset[tc] ||
		    first + PPE_FLOW_SPREAD_QUEUES >
		    q->offset[tc] + q->count[tc]) {
			dev_err(priv->ds.dev,
				"port %d: priority %d is mapped to class %d, which does not own queues %u-%u\n",
				port, i, tc, first,
				first + PPE_FLOW_SPREAD_QUEUES - 1);
			return -EINVAL;
		}
	}

	for (tc = 0; tc < q->num_tc; tc++)
		floor |= !!qopt->min_rate[tc];

	for (tc = 0; tc < q->num_tc; tc++) {
		u16 offset = q->offset[tc], count = q->count[tc];
		u32 w[3];

		if (ppe_class_node(port, p->ucast_base, offset, count,
				   &prog[tc])) {
			dev_err(priv->ds.dev,
				"port %d: class %d spans queues %u..%u, which is not a scheduler node; a class is one queue or all of a node's\n",
				port, tc, offset, offset + count - 1);
			return -EINVAL;
		}

		prog[tc].min_bps = qopt->min_rate[tc] * BITS_PER_BYTE;
		prog[tc].rate_bps = qopt->max_rate[tc] * BITS_PER_BYTE;
		if (prog[tc].rate_bps &&
		    prog[tc].min_bps > prog[tc].rate_bps) {
			dev_err(priv->ds.dev,
				"port %d: class %d has a floor above its ceiling\n",
				port, tc);
			return -EINVAL;
		}

		if (ppe_node_shaper_words(clk, prog[tc].slot, prog[tc].min_bps,
					  prog[tc].rate_bps,
					  ppe_class_burst(priv, port, &prog[tc]),
					  floor, w)) {
			dev_err(priv->ds.dev,
				"port %d: class %d rate is outside the shaper's range\n",
				port, tc);
			return -ERANGE;
		}
	}

	ppe_port_shapers_clear(priv, p);
	netdev_reset_tc(dev);

	if (!q->num_tc) {
		if (priv->shaper[port].mqprio_users)
			ppe_flow_root_gone(priv, port);
		priv->shaper[port].mqprio_users = 0;
		return 0;
	}

	for (tc = 0; tc < q->num_tc; tc++) {
		if (!floor && !prog[tc].min_bps && !prog[tc].rate_bps)
			continue;

		ppe_node_shaper_set(priv, prog[tc].cfg, prog[tc].credit,
				    prog[tc].slot, prog[tc].min_bps,
				    prog[tc].rate_bps,
				    ppe_class_burst(priv, port, &prog[tc]), floor);

		for (i = q->offset[tc]; i < q->offset[tc] + q->count[tc]; i++)
			priv->shaper[port].queue_rate[i] = prog[tc].rate_bps;
	}

	ppe_port_queue_limit_set(priv, port);

	/* Asking for the offload hands the driver the transmit queue mapping
	 * as well, which the qdisc otherwise sets itself.
	 */
	netdev_set_num_tc(dev, q->num_tc);
	for (tc = 0; tc < q->num_tc; tc++)
		netdev_set_tc_queue(dev, tc, q->count[tc], q->offset[tc]);
	priv->shaper[port].mqprio_users++;

	return 0;
}

/* mqprio leaves it to the driver to check that the classes name a sane set of
 * queues unless the driver says otherwise; there is nothing here the core does
 * not check better, so ask it to.
 */
int qca_ppe_tc_query_caps(struct tc_query_caps_base *base)
{
	struct tc_mqprio_caps *caps = base->caps;

	if (base->type != TC_SETUP_QDISC_MQPRIO)
		return -EOPNOTSUPP;

	caps->validate_queue_counts = true;

	return 0;
}

/* The port's unicast scheduler is three strict bands built at probe and not
 * reconfigurable: priorities eight and up at the top, the classified
 * priorities under them, best-effort below both, and the queues inside a band
 * a hash spread served round robin rather than a ladder of their own. ETS and
 * prio are how that shape is expressed to tc, which numbers bands from the
 * top, so the top band is band 0. A shape this hardware cannot give is refused
 * rather than quietly flattened into one it can.
 */
#define PPE_QOS_BANDS		3

static int ppe_qos_bands_set(struct qca_ppe_priv *priv, int port, u32 handle,
			     unsigned int bands, const u8 *priomap)
{
	struct ppe_port_shaper *sh = &priv->shaper[port];
	unsigned int i;

	if (bands != PPE_QOS_BANDS) {
		dev_err(priv->ds.dev,
			"port %d: %u bands, this scheduler is fixed at %d\n",
			port, bands, PPE_QOS_BANDS);
		return -EINVAL;
	}

	/* The priomap the qdisc fills in when the user gave none puts every
	 * priority on the last band, which is an absence of an opinion rather
	 * than a different one.
	 */
	for (i = 0; i < TC_PRIO_MAX + 1; i++)
		if (priomap[i] != bands - 1)
			break;

	if (i < TC_PRIO_MAX + 1) {
		for (i = 0; i < TC_PRIO_MAX + 1; i++) {
			/* The band split ppe_qm_init gives a user port. */
			u8 band = PPE_QOS_BANDS - 1 -
				  min_t(unsigned int,
					i / PPE_FLOW_SPREAD_QUEUES,
					PPE_QOS_BANDS - 1);

			if (priomap[i] == band)
				continue;

			dev_err(priv->ds.dev,
				"port %d: priority %u is mapped to band %u; this scheduler is fixed and gives it band %u\n",
				port, i, priomap[i], band);
			return -EOPNOTSUPP;
		}
	}

	sh->bands_handle = handle;
	ppe_port_shaper_base(priv, port);

	return 0;
}

/* A child of an offloaded band is offloaded only if it is the band's tbf or
 * red.
 */
static int ppe_band_graft(struct ppe_port_shaper *sh, u32 handle, u8 band,
			  u32 child)
{
	if (handle != sh->bands_handle || band >= PPE_QOS_BANDS || !child ||
	    (child != sh->red[band].handle &&
	     (band || child != sh->band_tbf.handle)))
		return -EOPNOTSUPP;

	return 0;
}

/* The two lower bands as DRR under a strict top band. They share one L1 node
 * as two priorities, and a weight per queue would split a band's share by how
 * many of its hash queues are busy, so the middle band moves to one of the
 * two spare L1 nodes of the four qca-ssdk's port_scheduler_resource gives a
 * port, at the bottom band's priority: the two nodes then share the port's
 * DRR list and the quanta become their weights. Zero weights move it back.
 */
static void ppe_bands_drr_set(struct qca_ppe_priv *priv,
			      const struct port_l0_params *p, u32 mid, u32 low)
{
	u32 max_q = max(mid, low), spare = p->sp_base + 2;
	u32 wm = 1, wl = 1;
	int i;

	if (mid) {
		wm = max_t(u32, 1, DIV_ROUND_CLOSEST_ULL((u64)mid *
			   FIELD_MAX(PPE_L1_C_DRR_WT), max_q));
		wl = max_t(u32, 1, DIV_ROUND_CLOSEST_ULL((u64)low *
			   FIELD_MAX(PPE_L1_C_DRR_WT), max_q));

		regmap_write(priv->regmap, PPE_TM_L1_FLOW_MAP(spare),
			     FIELD_PREP(PPE_L1_SP_ID, p->port) |
			     FIELD_PREP(PPE_L1_C_DRR_WT, wm) |
			     FIELD_PREP(PPE_L1_E_DRR_WT, wm));
		regmap_write(priv->regmap, PPE_TM_L1_PORT_MAP(spare),
			     FIELD_PREP(PPE_L1_PORT_NUM, p->port));
	}

	regmap_update_bits(priv->regmap, PPE_TM_L1_FLOW_MAP(p->sp_base),
			   PPE_L1_C_DRR_WT | PPE_L1_E_DRR_WT,
			   FIELD_PREP(PPE_L1_C_DRR_WT, wl) |
			   FIELD_PREP(PPE_L1_E_DRR_WT, wl));

	for (i = PPE_FLOW_SPREAD_QUEUES; i < 2 * PPE_FLOW_SPREAD_QUEUES; i++) {
		u8 pri = mid ? 0 : PPE_FLOW_SPREAD_QUEUES;
		struct l0_cfg c = {
			.queue = p->ucast_base + i,
			.port = p->port,
			.sp = mid ? spare : p->sp_base,
			.cpri = pri,
			.cdrr = p->cdrr_base + i,
			.epri = pri,
			.edrr = p->cdrr_base + i,
		};

		ppe_l0_entry_write(priv, &c);
	}
}

int qca_ppe_setup_tc_ets(struct qca_ppe_priv *priv, int port,
			 struct tc_ets_qopt_offload *qopt)
{
	const u32 *quanta = qopt->replace_params.quanta;
	struct ppe_port_shaper *sh = &priv->shaper[port];
	const struct port_l0_params *p = NULL;
	int ret;

	if (qopt->parent != TC_H_ROOT)
		return -EOPNOTSUPP;

	p = ppe_port_l0(port);

	switch (qopt->command) {
	case TC_ETS_REPLACE:
		/* The top band's node also carries the multicast queues and
		 * cannot join a DRR list, so it must be strict. Under it the
		 * lower two bands are strict or DRR, at any quanta.
		 */
		if (quanta[0]) {
			dev_err(priv->ds.dev,
				"port %d: the top band has to be strict; only the lower two bands can be DRR\n",
				port);
			return -EOPNOTSUPP;
		}

		ret = ppe_qos_bands_set(priv, port, qopt->handle,
					qopt->replace_params.bands,
					qopt->replace_params.priomap);
		if (ret || !p)
			return ret;

		if (!quanta[0] && quanta[1]) {
			ppe_bands_drr_set(priv, p, quanta[1], quanta[2]);
			sh->drr_handle = qopt->handle;
		} else if (sh->drr_handle) {
			ppe_bands_drr_set(priv, p, 0, 0);
			sh->drr_handle = 0;
		}
		return 0;
	case TC_ETS_DESTROY:
		if (qopt->handle == sh->bands_handle) {
			sh->bands_handle = 0;
			ppe_flow_root_gone(priv, port);
		}
		if (p && qopt->handle == sh->drr_handle) {
			ppe_bands_drr_set(priv, p, 0, 0);
			sh->drr_handle = 0;
		}
		return 0;
	case TC_ETS_STATS:
		if (!sh->bands_handle || qopt->handle != sh->bands_handle)
			return -EOPNOTSUPP;
		ppe_port_shaper_stats(priv, port, &qopt->stats);
		return 0;
	case TC_ETS_GRAFT:
		return ppe_band_graft(sh, qopt->handle, qopt->graft_params.band,
				      qopt->graft_params.child_handle);
	default:
		return -EOPNOTSUPP;
	}
}

int qca_ppe_setup_tc_prio(struct qca_ppe_priv *priv, int port,
			  struct tc_prio_qopt_offload *qopt)
{
	struct ppe_port_shaper *sh = &priv->shaper[port];

	if (qopt->parent != TC_H_ROOT)
		return -EOPNOTSUPP;

	switch (qopt->command) {
	case TC_PRIO_REPLACE:
		return ppe_qos_bands_set(priv, port, qopt->handle,
					 qopt->replace_params.bands,
					 qopt->replace_params.priomap);
	case TC_PRIO_DESTROY:
		if (qopt->handle == sh->bands_handle) {
			sh->bands_handle = 0;
			ppe_flow_root_gone(priv, port);
		}
		return 0;
	case TC_PRIO_STATS:
		if (!sh->bands_handle || qopt->handle != sh->bands_handle)
			return -EOPNOTSUPP;
		ppe_port_shaper_stats(priv, port, &qopt->stats);
		return 0;
	case TC_PRIO_GRAFT:
		return ppe_band_graft(sh, qopt->handle, qopt->graft_params.band,
				      qopt->graft_params.child_handle);
	default:
		return -EOPNOTSUPP;
	}
}

/* A tbf under the top band of an offloaded ets or prio is that band's L1 node
 * shaper, which also carries the sparse list and the port's multicast queues.
 * The other two bands are four hash queues each on L0 nodes of their own,
 * under one L1 node they share, so no single bucket holds either of them.
 */
static void ppe_queues_counters(struct qca_ppe_priv *priv, u16 base, u8 count,
				u64 *bytes, u32 *pkts, u32 *early, u32 *pdrop,
				u32 *backlog);

static int ppe_band_tbf(struct qca_ppe_priv *priv, int port,
			struct tc_tbf_qopt_offload *qopt)
{
	struct ppe_port_shaper *sh = &priv->shaper[port];
	u16 offset = 2 * PPE_FLOW_SPREAD_QUEUES;
	const struct port_l0_params *p = NULL;
	struct ppe_class_shaper prog;
	u64 rate = 0;
	int i, ret;

	p = ppe_port_l0(port);
	if (!p || ppe_class_node(port, p->ucast_base, offset,
				 PPE_FLOW_SPREAD_QUEUES, &prog))
		return -EOPNOTSUPP;

	switch (qopt->command) {
	case TC_TBF_REPLACE:
		if (!sh->bands_handle ||
		    qopt->parent != TC_H_MAKE(sh->bands_handle, 1)) {
			dev_err(priv->ds.dev,
				"port %d: a tbf is offloaded only on the top band of the port's ets or prio\n",
				port);
			return -EOPNOTSUPP;
		}

		rate = qopt->replace_params.rate.rate_bytes_ps * BITS_PER_BYTE;
		ret = ppe_node_shaper_set(priv, prog.cfg, prog.credit,
					  prog.slot, 0, rate,
					  max(qopt->replace_params.max_size,
					      ppe_port_frame_len(priv, port)),
					  false);
		if (ret) {
			dev_err(priv->ds.dev,
				"port %d: %llu bit/s is outside the band shaper's range\n",
				port, rate);
			return ret;
		}

		sh->band_tbf = (struct ppe_red){ .handle = qopt->handle };
		ppe_queues_counters(priv, p->ucast_base + offset,
				    2 * PPE_FLOW_SPREAD_QUEUES,
				    &sh->band_tbf.base_bytes,
				    &sh->band_tbf.base_pkts,
				    &sh->band_tbf.base_early,
				    &sh->band_tbf.base_pdrop,
				    &sh->band_tbf.base_backlog);
		sh->band_tbf.base_drops = sh->band_tbf.base_early +
					  sh->band_tbf.base_pdrop;
		sh->band_tbf.base_backlog = 0;
		break;
	case TC_TBF_DESTROY:
		if (!sh->band_tbf.handle || qopt->handle != sh->band_tbf.handle)
			return 0;

		ppe_node_shaper_set(priv, prog.cfg, prog.credit, prog.slot, 0,
				    0, 0, false);
		sh->band_tbf.handle = 0;
		break;
	case TC_TBF_STATS: {
		struct ppe_red *t = &sh->band_tbf;
		u32 pkts, early, pdrop, backlog;
		u64 bytes;

		if (!t->handle || qopt->handle != t->handle)
			return -EOPNOTSUPP;
		/* The band's node serves its hash queues and the sparse list. */
		ppe_queues_counters(priv, p->ucast_base + offset,
				    2 * PPE_FLOW_SPREAD_QUEUES, &bytes, &pkts,
				    &early, &pdrop, &backlog);
		_bstats_update(qopt->stats.bstats,
			       (bytes - t->base_bytes) & GENMASK_ULL(39, 0),
			       pkts - t->base_pkts);
		qopt->stats.qstats->drops += early + pdrop - t->base_drops;
		qopt->stats.qstats->backlog += backlog - t->base_backlog;
		t->base_bytes = bytes;
		t->base_pkts = pkts;
		t->base_drops = early + pdrop;
		t->base_backlog = backlog;
		return 0;
	}
	default:
		return -EOPNOTSUPP;
	}

	for (i = offset; i < offset + PPE_FLOW_SPREAD_QUEUES; i++)
		sh->queue_rate[i] = rate;
	ppe_port_queue_limit_set(priv, port);

	return 0;
}

/* What a range of a port's unicast queues has sent, dropped early, dropped
 * outright and is holding. The sums wrap at the width of the counters summed,
 * so a delta taken at that width is still exact.
 */
static void ppe_queues_counters(struct qca_ppe_priv *priv, u16 base, u8 count,
				u64 *bytes, u32 *pkts, u32 *early, u32 *pdrop,
				u32 *backlog)
{
	u32 w[PPE_CNT_WORDS], val;
	int i, t;

	*bytes = 0;
	*pkts = *early = *pdrop = *backlog = 0;

	for (i = base; i < base + count; i++) {
		regmap_bulk_read(priv->regmap, PPE_QUEUE_TX_CNT_TBL(i), w,
				 ARRAY_SIZE(w));
		*pkts += w[0];
		*bytes += ppe_entry_get(w, 32, 40);

		for (t = 0; t < PPE_UNI_DROP_TYPES; t++) {
			regmap_bulk_read(priv->regmap,
					 PPE_QM_UNI_DROP_CNT(i, t), w,
					 ARRAY_SIZE(w));
			if (t < PPE_UNI_DROP_TYPES / 2)
				*early += w[0];
			else
				*pdrop += w[0];
		}

		regmap_read(priv->regmap, PPE_QM_AC_UNI_CNT(i), &val);
		*backlog += FIELD_GET(PPE_AC_UNI_PEND_CNT, val) *
			    PPE_BM_BUF_SIZE;
	}
}

/* Where a red sits decides which queues it holds: all of the port's, under the
 * root or a root tbf, or one band's, under an offloaded ets or prio. tc
 * numbers bands from the top, and the top band's node also carries the
 * sparse list.
 */
static int ppe_red_scope(struct ppe_port_shaper *sh,
			 const struct port_l0_params *p, u32 parent,
			 u8 *first, u8 *count)
{
	u32 band = TC_H_MIN(parent) - 1;

	/* A tbf has one child, named by its handle or by its class 1. */
	if (parent == TC_H_ROOT ||
	    (sh->tbf_handle && TC_H_MAJ(parent) == sh->tbf_handle &&
	     TC_H_MIN(parent) <= 1)) {
		*first = 0;
		*count = p->ucast_count;
		return PPE_QOS_BANDS;
	}

	if (!sh->bands_handle || TC_H_MAJ(parent) != sh->bands_handle ||
	    band >= PPE_QOS_BANDS)
		return -EOPNOTSUPP;

	*first = (PPE_QOS_BANDS - 1 - band) * PPE_FLOW_SPREAD_QUEUES;
	*count = band ? PPE_FLOW_SPREAD_QUEUES : p->ucast_count - *first;

	return band;
}

/* A red over all of the port's queues takes the bands' as well. It is offloaded
 * before the ets or prio it replaces is destroyed, and with it that one's band
 * reds, which find their slot by handle: they are forgotten here, their queues
 * left to the new red, so that their destroy clears nothing it programmed.
 */
static void ppe_red_bands_forget(struct ppe_port_shaper *sh, int scope)
{
	int i;

	if (scope != PPE_QOS_BANDS)
		return;

	for (i = 0; i < PPE_QOS_BANDS; i++)
		sh->red[i].handle = 0;
}

static void ppe_red_queues_set(struct qca_ppe_priv *priv,
			       const struct port_l0_params *p,
			       const struct ppe_red *red, u16 max, u16 gap,
			       const u16 *colour)
{
	int i, q;

	/* The AQM thread rewrites a queue it squeezed from these fields. */
	guard(mutex)(&priv->aqm.lock);

	for (i = red->first; i < red->first + red->count; i++) {
		q = p->ucast_base + i;
		priv->red_max[q] = max;
		priv->red_gap[q] = gap;
		if (colour) {
			memcpy(priv->gred_gap[q], colour,
			       sizeof(priv->gred_gap[q]));
			set_bit(q, priv->gred_queues);
		} else {
			clear_bit(q, priv->gred_queues);
		}
	}

	__ppe_port_queue_limit_set(priv, p->port);
	ppe_aqm_rebuild(priv);
}

/* The queue manager's WRED: a static limit per queue and a gap below it where
 * early drop starts, compared against the queue's depth in buffers. Its drop
 * probability is not programmable, and it cannot mark.
 */
static int qca_ppe_setup_tc_red(struct qca_ppe_priv *priv, int port,
				struct tc_red_qopt_offload *qopt)
{
	struct ppe_port_shaper *sh = &priv->shaper[port];
	const struct port_l0_params *p = NULL;
	u32 pkts, early, pdrop, backlog, max, min;
	struct ppe_red *red = NULL;
	u8 first, count;
	int i, scope;
	u64 bytes;

	p = ppe_port_l0(port);
	if (!p)
		return -EOPNOTSUPP;

	for (i = 0; i < PPE_RED_SCOPES; i++)
		if (sh->red[i].handle && sh->red[i].handle == qopt->handle)
			red = &sh->red[i];

	switch (qopt->command) {
	case TC_RED_REPLACE:
		if (qopt->set.is_ecn || qopt->set.is_nodrop) {
			dev_err(priv->ds.dev,
				"port %d: the queue manager drops and cannot mark\n",
				port);
			return -EOPNOTSUPP;
		}

		dev_info_once(priv->ds.dev,
			      "red: the early drop probability is fixed in hardware; probability is ignored\n");

		scope = ppe_red_scope(sh, p, qopt->parent, &first, &count);
		if (scope < 0) {
			dev_err(priv->ds.dev,
				"port %d: a red is offloaded at the root, under a root tbf or under a band of an offloaded ets or prio\n",
				port);
			return scope;
		}

		max = DIV_ROUND_CLOSEST(qopt->set.max, PPE_BM_BUF_SIZE);
		min = DIV_ROUND_CLOSEST(qopt->set.min, PPE_BM_BUF_SIZE);
		if (!max || max > FIELD_MAX(PPE_AC_SHARED_CEILING)) {
			dev_err(priv->ds.dev,
				"port %d: a red max of %u bytes is outside the queue limit's range\n",
				port, qopt->set.max);
			return -ERANGE;
		}

		if (red && red != &sh->red[scope])
			ppe_red_queues_set(priv, p, red, 0, 0, NULL);
		ppe_red_bands_forget(sh, scope);

		red = &sh->red[scope];
		*red = (struct ppe_red){
			.handle = qopt->handle,
			.first = first,
			.count = count,
		};
		ppe_queues_counters(priv, p->ucast_base + first, count,
				    &red->base_bytes, &red->base_pkts,
				    &red->base_early, &red->base_pdrop,
				    &backlog);
		red->base_drops = red->base_early + red->base_pdrop;
		ppe_red_queues_set(priv, p, red, max, max - min, NULL);
		return 0;
	case TC_RED_DESTROY:
		if (!red)
			return 0;
		ppe_red_queues_set(priv, p, red, 0, 0, NULL);
		red->handle = 0;
		return 0;
	case TC_RED_STATS:
		if (!red)
			return -EOPNOTSUPP;
		ppe_queues_counters(priv, p->ucast_base + red->first,
				    red->count, &bytes, &pkts, &early, &pdrop,
				    &backlog);
		_bstats_update(qopt->stats.bstats,
			       (bytes - red->base_bytes) & GENMASK_ULL(39, 0),
			       pkts - red->base_pkts);
		qopt->stats.qstats->drops += early + pdrop - red->base_drops;
		qopt->stats.qstats->backlog += backlog - red->base_backlog;
		red->base_bytes = bytes;
		red->base_pkts = pkts;
		red->base_drops = early + pdrop;
		red->base_backlog = backlog;
		return 0;
	case TC_RED_XSTATS:
		if (!red)
			return -EOPNOTSUPP;
		ppe_queues_counters(priv, p->ucast_base + red->first,
				    red->count, &bytes, &pkts, &early, &pdrop,
				    &backlog);
		qopt->xstats->prob_drop += early - red->base_early;
		qopt->xstats->pdrop += pdrop - red->base_pdrop;
		red->base_early = early;
		red->base_pdrop = pdrop;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/* GRED in WRED mode on the same queues a red takes: the queue manager compares
 * every colour against the one queue depth, with green's limit as the queue's
 * and yellow and red held below it. DP 0, 1 and 2 are green, yellow and red,
 * which an ingress flower classid sets.
 */
static int ppe_gred_colours(struct qca_ppe_priv *priv, int port,
			    const struct tc_gred_qopt_offload_params *set,
			    u16 *max, u16 *gap, u16 *colour)
{
	u32 cmax[3], cmin[3];
	int i, d;

	if (!set->wred_on || set->dp_cnt > 3 ||
	    !set->tab[set->dp_def].present) {
		dev_err(priv->ds.dev,
			"port %d: a gred is offloaded in WRED mode (grio, equal priorities) with up to three DPs\n",
			port);
		return -EOPNOTSUPP;
	}

	for (i = 0; i < 3; i++) {
		d = i < set->dp_cnt && set->tab[i].present ? i : set->dp_def;
		if (set->tab[d].is_ecn) {
			dev_err(priv->ds.dev,
				"port %d: the queue manager drops and cannot mark\n",
				port);
			return -EOPNOTSUPP;
		}
		cmax[i] = DIV_ROUND_CLOSEST(set->tab[d].max, PPE_BM_BUF_SIZE);
		cmin[i] = DIV_ROUND_CLOSEST(set->tab[d].min, PPE_BM_BUF_SIZE);
	}

	if (!cmax[0] || cmax[0] > FIELD_MAX(PPE_AC_SHARED_CEILING) ||
	    cmax[1] > cmax[0] || cmax[2] > cmax[0]) {
		dev_err(priv->ds.dev,
			"port %d: green's max has to be the largest and within the queue limit's range\n",
			port);
		return -ERANGE;
	}

	*max = cmax[0];
	*gap = cmax[0] - cmin[0];
	colour[0] = cmax[0] - cmax[1];
	colour[1] = cmax[0] - cmin[1];
	colour[2] = cmax[0] - cmax[2];
	colour[3] = cmax[0] - cmin[2];

	return 0;
}

static void ppe_gred_dp_drops(struct qca_ppe_priv *priv,
			      const struct port_l0_params *p,
			      const struct ppe_red *red, u32 *drops)
{
	u32 w[PPE_CNT_WORDS];
	int i, c;

	drops[0] = drops[1] = drops[2] = 0;
	for (i = red->first; i < red->first + red->count; i++)
		for (c = 0; c < 3; c++) {
			regmap_bulk_read(priv->regmap,
					 PPE_QM_UNI_DROP_CNT(p->ucast_base + i, c),
					 w, ARRAY_SIZE(w));
			drops[c] += w[0];
			regmap_bulk_read(priv->regmap,
					 PPE_QM_UNI_DROP_CNT(p->ucast_base + i,
							     3 + c),
					 w, ARRAY_SIZE(w));
			drops[c] += w[0];
		}
}

static int qca_ppe_setup_tc_gred(struct qca_ppe_priv *priv, int port,
				 struct tc_gred_qopt_offload *qopt)
{
	struct ppe_port_shaper *sh = &priv->shaper[port];
	const struct port_l0_params *p = NULL;
	struct ppe_red *red = NULL;
	u16 max, gap, colour[4];
	u32 drops[3];
	u8 first, count;
	int i, scope, ret;

	p = ppe_port_l0(port);
	if (!p)
		return -EOPNOTSUPP;

	for (i = 0; i < PPE_RED_SCOPES; i++)
		if (sh->red[i].handle && sh->red[i].handle == qopt->handle)
			red = &sh->red[i];

	switch (qopt->command) {
	case TC_GRED_REPLACE:
		ret = ppe_gred_colours(priv, port, &qopt->set, &max, &gap,
				       colour);
		if (ret)
			return ret;

		scope = ppe_red_scope(sh, p, qopt->parent, &first, &count);
		if (scope < 0) {
			dev_err(priv->ds.dev,
				"port %d: a gred is offloaded at the root, under a root tbf or under a band of an offloaded ets or prio\n",
				port);
			return scope;
		}

		if (red && red != &sh->red[scope])
			ppe_red_queues_set(priv, p, red, 0, 0, NULL);
		ppe_red_bands_forget(sh, scope);

		red = &sh->red[scope];
		*red = (struct ppe_red){
			.handle = qopt->handle,
			.first = first,
			.count = count,
			.gred = true,
		};
		ppe_gred_dp_drops(priv, p, red, red->base_dp_drops);
		ppe_red_queues_set(priv, p, red, max, gap, colour);
		return 0;
	case TC_GRED_DESTROY:
		if (!red)
			return 0;
		ppe_red_queues_set(priv, p, red, 0, 0, NULL);
		red->handle = 0;
		return 0;
	case TC_GRED_STATS:
		if (!red || !red->gred)
			return -EOPNOTSUPP;
		ppe_gred_dp_drops(priv, p, red, drops);
		for (i = 0; i < 3; i++) {
			qopt->stats.qstats[i].drops += drops[i] -
						       red->base_dp_drops[i];
			red->base_dp_drops[i] = drops[i];
		}
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/* tbf keeps its limit as that of the bfifo it puts behind the shaper, which
 * is in place when the offload is replaced. Once another child is grafted in
 * its place tbf no longer applies a limit, and a change of the qdisc keeps
 * the depth the port already has.
 */
static u32 ppe_tbf_limit(struct qca_ppe_priv *priv, int port,
			 struct tc_tbf_qopt_offload *qopt)
{
	struct Qdisc *sch = container_of(qopt->replace_params.qstats,
					 struct Qdisc, qstats);
	struct Qdisc *child = sch->ops->cl_ops->leaf(sch, 1);

	if (child->ops == &bfifo_qdisc_ops)
		return READ_ONCE(child->limit);

	return qopt->handle == priv->shaper[port].tbf_handle ?
	       priv->shaper[port].limit : 0;
}

/* The port shaper meters everything the port sends, which is a root tbf. The
 * qdisc's overhead, mpu and linklayer are not carried into the hardware, which
 * meters the frame it puts on the wire including preamble, inter-packet gap
 * and CRC.
 */
int qca_ppe_setup_tc_tbf(struct qca_ppe_priv *priv, int port,
			 struct tc_tbf_qopt_offload *qopt)
{
	int ret;

	if (qopt->parent != TC_H_ROOT)
		return ppe_band_tbf(priv, port, qopt);

	switch (qopt->command) {
	case TC_TBF_REPLACE: {
		/* The qdisc's own limit is the depth it wants behind the
		 * shaper, and the queue limit is taken from it, so it is in
		 * place before the rate is programmed and put back if the
		 * rate is refused.
		 */
		u32 limit = priv->shaper[port].limit;

		priv->shaper[port].limit = ppe_tbf_limit(priv, port, qopt);
		ret = ppe_port_shaper_set(priv, port,
					  qopt->replace_params.rate.rate_bytes_ps *
					  BITS_PER_BYTE,
					  qopt->replace_params.max_size);
		if (ret) {
			priv->shaper[port].limit = limit;
			return ret;
		}

		priv->shaper[port].tbf_handle = qopt->handle;
		ppe_port_shaper_base(priv, port);
		return 0;
	}
	case TC_TBF_DESTROY:
		/* A replacement's destroy arrives after the new qdisc has
		 * already programmed the shaper, so only the qdisc that owns
		 * the rate may take it down.
		 */
		if (qopt->handle != priv->shaper[port].tbf_handle)
			return 0;

		priv->shaper[port].tbf_handle = 0;
		ret = ppe_port_shaper_set(priv, port, 0, 0);
		ppe_flow_root_gone(priv, port);
		return ret;
	case TC_TBF_STATS:
		if (!priv->shaper[port].tbf_handle ||
		    qopt->handle != priv->shaper[port].tbf_handle)
			return -EOPNOTSUPP;
		ppe_port_shaper_stats(priv, port, &qopt->stats);
		return 0;
	case TC_TBF_GRAFT:
		if (!qopt->child_handle || qopt->handle !=
		    priv->shaper[port].tbf_handle ||
		    qopt->child_handle !=
		    priv->shaper[port].red[PPE_QOS_BANDS].handle)
			return -EOPNOTSUPP;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

int qca_ppe_setup_tc(struct dsa_switch *ds, int port, enum tc_setup_type type,
		     void *type_data)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);

	switch (type) {
	case TC_SETUP_FT:
		return ppe_setup_ft_block(priv, type_data);
	case TC_SETUP_ROOT_QDISC:
		return ppe_flow_root_qdisc(priv, port, type_data);
	case TC_SETUP_QDISC_TBF:
		return qca_ppe_setup_tc_tbf(priv, port, type_data);
	case TC_SETUP_QDISC_ETS:
		return qca_ppe_setup_tc_ets(priv, port, type_data);
	case TC_SETUP_QDISC_PRIO:
		return qca_ppe_setup_tc_prio(priv, port, type_data);
	case TC_SETUP_QDISC_MQPRIO:
		return qca_ppe_setup_tc_mqprio(priv, port, type_data);
	case TC_SETUP_QDISC_RED:
		return qca_ppe_setup_tc_red(priv, port, type_data);
	case TC_SETUP_QDISC_GRED:
		return qca_ppe_setup_tc_gred(priv, port, type_data);
	case TC_QUERY_CAPS:
		return qca_ppe_tc_query_caps(type_data);
	default:
		return -EOPNOTSUPP;
	}
}

/* Both token buckets refresh on a period the hardware keeps in its own
 * register, and the policer's comes up at zero, which is no period at all. The
 * preamble and gap the shaper never sees are added back from a third register,
 * shared by every shaper in the block; the policer has a compensation of its
 * own, per port, which the vendor sets to the frame checksum alone.
 */
static void ppe_rate_limit_init(struct qca_ppe_priv *priv)
{
	int i;

	regmap_write(priv->regmap, PPE_TM_SHP_SLOT_PORT,
		     FIELD_PREP(PPE_PORT_SHP_SLOT_TIME, PPE_SHAPER_SLOT));
	regmap_write(priv->regmap, PPE_TM_SHP_SLOT_L0,
		     FIELD_PREP(PPE_SHP_SLOT_TIME, PPE_L0_SHAPER_SLOT));
	regmap_write(priv->regmap, PPE_TM_SHP_SLOT_L1,
		     FIELD_PREP(PPE_SHP_SLOT_TIME, PPE_L1_SHAPER_SLOT));
	regmap_write(priv->regmap, PPE_TM_IPG_PRE_LEN,
		     FIELD_PREP(PPE_IPG_PRE_LEN, PPE_IPG_PREAMBLE_LEN));
	regmap_write(priv->regmap, PPE_POLICER_TIME_SLOT,
		     FIELD_PREP(PPE_POLICER_SLOT_TIME, PPE_POLICER_SLOT));

	/* A frame already marked for drop is never forwarded, so metering it
	 * would spend the port's tokens on bandwidth nothing receives.
	 */
	regmap_write(priv->regmap, PPE_POLICER_DROP_BYPASS, PPE_DROP_BYPASS_EN);

	for (i = 0; i < priv->data->num_ports; i++)
		regmap_write(priv->regmap, PPE_POLICER_CMPST_LEN(i),
			     FIELD_PREP(PPE_CMPST_LENGTH, ETH_FCS_LEN));
}

/* The port every packet on its way to the host leaves by, and the only one with
 * no netdev of its own: DSA gives a qdisc to the user ports and nothing to this
 * one, so neither a tbf nor an mqprio can name it. A frame bound for a Wi-Fi
 * client leaves here, which makes this the only queue in the switch that can
 * hold that traffic - a meter on the arriving port is the alternative, and a
 * meter drops where this delays.
 *
 * What is shaped is the port's third band, the queue priorities eight and up
 * select (ppe_qm_init()): the traffic a rule marks into it, which is a routed
 * download when the rule is on the uplink, and nothing else. A bridged
 * transfer to a Wi-Fi client crosses this port unmarked and is not held.
 */
static int ppe_cpu_port_dl_set(struct qca_ppe_priv *priv, u64 rate_bps)
{
	struct ppe_port_shaper *sh = &priv->shaper[QCA_PPE_CPU_PORT];
	u32 depth = div_u64(rate_bps * 10, BITS_PER_BYTE * 1000);
	int ret;

	/* A user port's queue depth comes from its tbf limit. Nothing can put a
	 * tbf on this port, so the depth is the driver's to choose, and it is
	 * chosen the same way: ten milliseconds of the rate, which
	 * ppe_port_queue_limit_set() then clamps to the four queues' worth of
	 * admission a user port's download band gets. One millisecond - what a
	 * shaped port falls back to with no limit - is too shallow to hold a
	 * flow at the rate it was shaped to.
	 *
	 * The burst is the same ten milliseconds a user port's class gets
	 * (ppe_class_burst()): this port drains only as fast as the host takes
	 * frames off the ring, and a bucket of one frame forgets every token
	 * that accrues between two of the host's visits.
	 */
	ret = ppe_node_shaper_set(priv, PPE_TM_L1_SHP_CFG(PPE_CPU_PORT_DL_NODE),
				  PPE_TM_L1_SHP_CREDIT(PPE_CPU_PORT_DL_NODE),
				  PPE_L1_SHAPER_SLOT, 0, rate_bps, depth, false);
	if (ret)
		return ret;

	sh->rate_bps = rate_bps;
	sh->limit = depth;
	ppe_port_queue_limit_set(priv, QCA_PPE_CPU_PORT);

	return 0;
}

static int ppe_cpu_port_rate_get(struct devlink *dl, u32 id,
				 struct devlink_param_gset_ctx *ctx)
{
	struct qca_ppe_priv *priv = ds_to_priv(dsa_devlink_to_ds(dl));

	ctx->val.vu32 = div_u64(priv->shaper[QCA_PPE_CPU_PORT].rate_bps, 1000);
	return 0;
}

static int ppe_cpu_port_rate_set(struct devlink *dl, u32 id,
				 struct devlink_param_gset_ctx *ctx,
				 struct netlink_ext_ack *extack)
{
	struct qca_ppe_priv *priv = ds_to_priv(dsa_devlink_to_ds(dl));

	return ppe_cpu_port_dl_set(priv, (u64)ctx->val.vu32 * 1000);
}

enum {
	PPE_DEVLINK_PARAM_CPU_PORT_RATE = DEVLINK_PARAM_GENERIC_ID_MAX + 1,
	PPE_DEVLINK_PARAM_DL_SHAPER,
	PPE_DEVLINK_PARAM_UL_SHAPER,
	PPE_DEVLINK_PARAM_CT_DSCP,
	PPE_DEVLINK_PARAM_UPLINK,
};

static int ppe_uplink_param_get(struct devlink *dl, u32 id,
				struct devlink_param_gset_ctx *ctx)
{
	struct qca_ppe_priv *priv = ds_to_priv(dsa_devlink_to_ds(dl));

	ppe_flow_uplink_get(priv, ctx->val.vstr);
	return 0;
}

static int ppe_uplink_param_set(struct devlink *dl, u32 id,
				struct devlink_param_gset_ctx *ctx,
				struct netlink_ext_ack *extack)
{
	struct qca_ppe_priv *priv = ds_to_priv(dsa_devlink_to_ds(dl));

	return ppe_flow_uplink_set(priv, ctx->val.vstr);
}

static int ppe_ct_dscp_get(struct devlink *dl, u32 id,
			   struct devlink_param_gset_ctx *ctx)
{
	struct qca_ppe_priv *priv = ds_to_priv(dsa_devlink_to_ds(dl));

	ctx->val.vbool = READ_ONCE(priv->ct_dscp);
	return 0;
}

static int ppe_ct_dscp_set(struct devlink *dl, u32 id,
			   struct devlink_param_gset_ctx *ctx,
			   struct netlink_ext_ack *extack)
{
	struct qca_ppe_priv *priv = ds_to_priv(dsa_devlink_to_ds(dl));

	ppe_flow_ct_dscp_set(priv, ctx->val.vbool);
	return 0;
}

static int ppe_shaper_get(struct devlink *dl, u32 id,
			  struct devlink_param_gset_ctx *ctx)
{
	struct qca_ppe_priv *priv = ds_to_priv(dsa_devlink_to_ds(dl));

	ppe_flow_shaper_get(priv, id == PPE_DEVLINK_PARAM_UL_SHAPER,
			    ctx->val.vstr);
	return 0;
}

static int ppe_shaper_set(struct devlink *dl, u32 id,
			  struct devlink_param_gset_ctx *ctx,
			  struct netlink_ext_ack *extack)
{
	struct qca_ppe_priv *priv = ds_to_priv(dsa_devlink_to_ds(dl));

	return ppe_flow_shaper_set(priv, id == PPE_DEVLINK_PARAM_UL_SHAPER,
				   ctx->val.vstr);
}

static int ppe_shaper_validate(struct devlink *dl, u32 id,
			       union devlink_param_value val,
			       struct netlink_ext_ack *extack)
{
	if (strnlen(val.vstr, sizeof(val.vstr)) >= IFNAMSIZ) {
		NL_SET_ERR_MSG_MOD(extack, "not a device name");
		return -EINVAL;
	}

	return 0;
}

/* cpu_port_rate in kbit/s, 0 disables. dl_shaper and ul_shaper name the
 * devices whose qdiscs shape offloaded flows (ppe_flow_shape()), empty for
 * none. ct_dscp gives the frames handed to them the DSCP stamped into their
 * conntrack mark (ppe_flow_ct_dscp()). uplink names the WAN's L3 device,
 * which tells the shaped flows from the rest (ppe_flow_on_uplink()).
 */
static const struct devlink_param ppe_params[] = {
	DEVLINK_PARAM_DRIVER(PPE_DEVLINK_PARAM_CPU_PORT_RATE, "cpu_port_rate",
			     DEVLINK_PARAM_TYPE_U32,
			     BIT(DEVLINK_PARAM_CMODE_RUNTIME),
			     ppe_cpu_port_rate_get, ppe_cpu_port_rate_set, NULL),
	DEVLINK_PARAM_DRIVER(PPE_DEVLINK_PARAM_DL_SHAPER, "dl_shaper",
			     DEVLINK_PARAM_TYPE_STRING,
			     BIT(DEVLINK_PARAM_CMODE_RUNTIME),
			     ppe_shaper_get, ppe_shaper_set,
			     ppe_shaper_validate),
	DEVLINK_PARAM_DRIVER(PPE_DEVLINK_PARAM_UL_SHAPER, "ul_shaper",
			     DEVLINK_PARAM_TYPE_STRING,
			     BIT(DEVLINK_PARAM_CMODE_RUNTIME),
			     ppe_shaper_get, ppe_shaper_set,
			     ppe_shaper_validate),
	DEVLINK_PARAM_DRIVER(PPE_DEVLINK_PARAM_CT_DSCP, "ct_dscp",
			     DEVLINK_PARAM_TYPE_BOOL,
			     BIT(DEVLINK_PARAM_CMODE_RUNTIME),
			     ppe_ct_dscp_get, ppe_ct_dscp_set, NULL),
	DEVLINK_PARAM_DRIVER(PPE_DEVLINK_PARAM_UPLINK, "uplink",
			     DEVLINK_PARAM_TYPE_STRING,
			     BIT(DEVLINK_PARAM_CMODE_RUNTIME),
			     ppe_uplink_param_get, ppe_uplink_param_set,
			     ppe_shaper_validate),
};

void ppe_scheduler_unready(struct qca_ppe_priv *priv)
{
	devlink_params_unregister(priv->ds.devlink, ppe_params,
				  ARRAY_SIZE(ppe_params));
}

/* The shaper goes with the driver, so the switch is left the way it was found. */
void ppe_scheduler_exit(struct qca_ppe_priv *priv)
{
	if (!IS_ERR_OR_NULL(priv->aqm.task))
		kthread_stop(priv->aqm.task);
	ppe_cpu_port_dl_set(priv, 0);
}

void ppe_scheduler_init(struct qca_ppe_priv *priv)
{
	mutex_init(&priv->aqm.lock);
	init_waitqueue_head(&priv->aqm.wait);
	ppe_tdm_init(priv);
	ppe_bm_init(priv);
	ppe_qm_init(priv);
	ppe_l1_scheduler_init(priv);
	ppe_l0_scheduler_init(priv);
	ppe_edma_ring_map_init(priv);
	ppe_qos_init(priv);
	ppe_rss_hash_init(priv);
	ppe_rate_limit_init(priv);

	priv->aqm.task = kthread_run(ppe_aqm_thread, priv, "ppe_aqm");
	if (IS_ERR(priv->aqm.task))
		dev_err(priv->ds.dev, "no AQM thread: %pe\n", priv->aqm.task);
}

int ppe_scheduler_ready(struct qca_ppe_priv *priv)
{
	return devlink_params_register(priv->ds.devlink, ppe_params,
				       ARRAY_SIZE(ppe_params));
}
