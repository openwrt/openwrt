/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_ISO_H
#define _OTTO_ISO_H

#include <linux/soc/realtek/otto_table.h>
#include <linux/types.h>

struct net_device;
struct otto_dsa_priv;

struct otto_iso_cfg {
	void (*set)(struct otto_dsa_priv *priv, int source, u64 dest_matrix);
	u32 port_ctrl;			/* RTL83xx */
	enum otto_table_id table;	/* RTL93xx */
	u8 table_shift;
};

extern const struct otto_iso_cfg otto_iso_838x_cfg;
extern const struct otto_iso_cfg otto_iso_839x_cfg;
extern const struct otto_iso_cfg otto_iso_930x_cfg;
extern const struct otto_iso_cfg otto_iso_931x_cfg;

u64 otto_iso_83xx_ingress_blocked(struct otto_dsa_priv *priv, int port);

void otto_iso_cpu_port_sync(struct otto_dsa_priv *priv);

/* Caller must hold priv->reg_mutex. */
void otto_iso_update_port_member(struct otto_dsa_priv *priv, int port,
				 const struct net_device *bridge_dev, bool join);

#endif /* _OTTO_ISO_H */
