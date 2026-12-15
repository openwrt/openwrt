/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OTTO_PIE_H
#define _OTTO_PIE_H

#include <linux/soc/realtek/otto_common.h>
#include <linux/types.h>

/* PIE actions */
#define PIE_ACT_COPY_TO_PORT	2
#define PIE_ACT_REDIRECT_TO_PORT 4
#define PIE_ACT_ROUTE_UC	6
#define PIE_ACT_VID_ASSIGN	0

#define PIE_BLOCK_SIZE 128
#define MAX_PIE_ENTRIES (18 * PIE_BLOCK_SIZE)
#define MAX_COUNTERS 2048

/* The entries a family that routes through the PIE keeps for L3, from l3_first on */
#define PIE_L3_RULES		512

/* L3's rules are the last four of the RTL839x ingress blocks 0-8, after the
 * ingress ACL ones: the lower block wins the forwarding decision, and tc
 * ingress comes before routing.
 */
#define RTL839X_PIE_CUTLINE	9

struct pie_rule;
struct otto_dsa_priv;

struct otto_pie_cfg {
	int l3_first;	/* first of the entries kept for L3 routes */
	int gate_rules;	/* entries before those, kept for the tag gate */
	int (*rule_read)(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
	int (*rule_write)(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
	int (*rule_install)(struct otto_dsa_priv *priv, struct pie_rule *pr, int idx);
};

extern const struct otto_pie_cfg otto_pie_838x_cfg;
extern const struct otto_pie_cfg otto_pie_839x_cfg;

int otto_pie_83xx_l3_rule_read(struct otto_dsa_priv *priv, int row, struct pie_rule *pr);
int otto_pie_83xx_l3_rule_write(struct otto_dsa_priv *priv, int row, struct pie_rule *pr);
int otto_pie_83xx_gate_rule_write(struct otto_dsa_priv *priv, int i, struct pie_rule *pr);
int otto_pie_838x_init(struct otto_dsa_priv *priv);
int otto_pie_838x_rule_add(struct otto_dsa_priv *priv, struct pie_rule *pr);
void otto_pie_838x_rule_rm(struct otto_dsa_priv *priv, struct pie_rule *pr);

int otto_pie_839x_init(struct otto_dsa_priv *priv);
int otto_pie_839x_rule_add(struct otto_dsa_priv *priv, struct pie_rule *pr);
void otto_pie_839x_rule_rm(struct otto_dsa_priv *priv, struct pie_rule *pr);
void otto_pie_839x_rule_dump(struct pie_rule *pr);

int otto_pie_930x_init(struct otto_dsa_priv *priv);
int otto_pie_930x_rule_write(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
int otto_pie_930x_rule_add(struct otto_dsa_priv *priv, struct pie_rule *pr);
void otto_pie_930x_rule_rm(struct otto_dsa_priv *priv, struct pie_rule *pr);
void otto_pie_930x_rule_dump_raw(u32 r[]);

int otto_pie_931x_init(struct otto_dsa_priv *priv);
int otto_pie_931x_rule_write(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
int otto_pie_931x_rule_add(struct otto_dsa_priv *priv, struct pie_rule *pr);
void otto_pie_931x_rule_rm(struct otto_dsa_priv *priv, struct pie_rule *pr);

#endif /* _OTTO_PIE_H */
