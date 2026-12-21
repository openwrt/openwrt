/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OTTO_L3FLOW_H
#define _OTTO_L3FLOW_H

#include <linux/netdevice.h>

struct dsa_switch;
struct otto_dsa_priv;

int otto_l3flow_init(struct otto_dsa_priv *priv);
void otto_l3flow_cleanup(struct otto_dsa_priv *priv);
void otto_l3flow_flush_all(struct otto_dsa_priv *priv);
void otto_l3flow_flush_sysctl(struct otto_dsa_priv *priv);
/* Runtime transitions hold RTNL, but no L3 resource or hardware locks. */
int otto_l3flow_prepare(struct otto_dsa_priv *priv);
int otto_l3flow_set_enabled(struct otto_dsa_priv *priv, bool enabled);
bool otto_l3flow_enabled(struct otto_dsa_priv *priv);
int otto_l3flow_setup_tc(struct dsa_switch *ds, int port,
			 enum tc_setup_type type, void *type_data);

#endif
