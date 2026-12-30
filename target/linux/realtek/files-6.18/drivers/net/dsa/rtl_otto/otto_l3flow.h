/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OTTO_L3FLOW_H
#define _OTTO_L3FLOW_H

#include <linux/netdevice.h>

struct dsa_switch;
struct otto_dsa_priv;
struct otto_l3_nexthop;
struct pie_rule;
struct seq_file;

/* How a family forwards the connections of flowtables */
struct otto_l3flow_cfg {
	/* Reserve the rows of the rules, and give them back */
	int (*setup)(struct otto_dsa_priv *priv);
	int (*cleanup)(struct otto_dsa_priv *priv);
	/* No rule is left after an error */
	int (*rule_add)(struct otto_dsa_priv *priv, struct pie_rule *pr);
	void (*rule_rm)(struct otto_dsa_priv *priv, struct pie_rule *pr);
	/* The next hop of frames to station @dmac at @port, sent by @smac.
	 * Get needs RTNL. Put does not, and comes after rule_rm.
	 */
	int (*nexthop_get)(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh, u64 smac,
			   u64 dmac, u16 vid, int port);
	void (*nexthop_put)(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh);
	/* What the switch has for a rule, or for all of them without one. Can be left out. */
	int (*dump)(struct otto_dsa_priv *priv, struct seq_file *s, const struct pie_rule *pr);
};

extern const struct otto_l3flow_cfg otto_l3flow_930x_cfg;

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
