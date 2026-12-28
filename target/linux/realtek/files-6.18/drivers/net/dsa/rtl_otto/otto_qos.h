/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_QOS_H
#define _OTTO_QOS_H

#include <linux/types.h>

struct dsa_switch;
struct otto_dsa_priv;
struct tc_red_qopt_offload_params;

struct otto_qos_cfg {
	int pri_sel_port_pri;
	int pri_sel_port_tbl_idx;
	int pri_sel_remap_dscp;

	void (*init)(struct otto_dsa_priv *priv);
	void (*queue_drops_update)(struct otto_dsa_priv *priv, int port);
	void (*queue_sched_set)(struct otto_dsa_priv *priv, int port, int queue, u32 weight,
				bool strict);
	int (*red_set)(struct otto_dsa_priv *priv, int port,
		       const struct tc_red_qopt_offload_params **p);
};

extern const struct otto_qos_cfg otto_qos_838x_cfg;
extern const struct otto_qos_cfg otto_qos_839x_cfg;
extern const struct otto_qos_cfg otto_qos_930x_cfg;
extern const struct otto_qos_cfg otto_qos_931x_cfg;

u32 otto_qos_838x_get_egress_rate(struct otto_dsa_priv *priv, int port);
int otto_qos_838x_set_egress_rate(struct otto_dsa_priv *priv, int port, u32 rate);
u32 otto_qos_839x_get_egress_rate(struct otto_dsa_priv *priv, int port);
int otto_qos_839x_set_egress_rate(struct otto_dsa_priv *priv, int port, u32 rate);

void otto_qos_queue_sched_reset(struct otto_dsa_priv *priv, int port);

void otto_qos_setup(struct dsa_switch *ds);
void otto_qos_init(struct otto_dsa_priv *priv);
int otto_qos_port_get_default_prio(struct dsa_switch *ds, int port);
int otto_qos_port_set_default_prio(struct dsa_switch *ds, int port, u8 prio);
int otto_qos_port_get_dscp_prio(struct dsa_switch *ds, int port, u8 dscp);
int otto_qos_port_add_dscp_prio(struct dsa_switch *ds, int port, u8 dscp, u8 prio);
int otto_qos_port_del_dscp_prio(struct dsa_switch *ds, int port, u8 dscp, u8 prio);
int otto_qos_port_get_apptrust(struct dsa_switch *ds, int port, u8 *sel, int *nsel);
int otto_qos_port_set_apptrust(struct dsa_switch *ds, int port, const u8 *sel, int nsel);

#endif /* _OTTO_QOS_H */
