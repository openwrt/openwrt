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

/* Fasttrack can reserve blocks 3..15; blocks 0..2 always remain with tc */
#define RTL930X_PIE_FLOW_FIRST	(3 * PIE_BLOCK_SIZE)
#define RTL930X_PIE_FLOW_END	(16 * PIE_BLOCK_SIZE)

struct pie_rule;
struct otto_dsa_priv;

struct otto_pie_cfg {
	int n_blocks;
	int tc_blocks;	/* blocks searched for tc rules, from block 0 */
	int group_blocks;	/* blocks that form a logical block */
	int flow_first;		/* first entry flow offload can reserve, 0 for none */
	bool rule_id_is_log_counter;	/* PIE rule ID doubles as the LOG counter ID */
	bool cls_flower;		/* Supports ingress tc flower offload */
	int (*init)(struct otto_dsa_priv *priv);
	/* The template of a block that covers a rule, and writing a rule to an entry */
	int (*rule_template)(struct otto_dsa_priv *priv, struct pie_rule *pr, int block);
	int (*rule_install)(struct otto_dsa_priv *priv, struct pie_rule *pr, int idx);

	/* RTL83xx L3 and tag gate */
	int l3_first;	/* first of the entries kept for L3 routes */
	int hold_rules;	/* temporary per-family traps before the routes */
	int gate_rules;	/* tag gate before the traps and routes */
	int (*rule_read)(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
	int (*rule_write)(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
};

extern const struct otto_pie_cfg otto_pie_838x_cfg;
extern const struct otto_pie_cfg otto_pie_839x_cfg;
extern const struct otto_pie_cfg otto_pie_930x_cfg;
extern const struct otto_pie_cfg otto_pie_931x_cfg;

int otto_pie_838x_l3_lookup(struct otto_dsa_priv *priv, u8 families);
int otto_pie_839x_l3_lookup(struct otto_dsa_priv *priv, u8 families);
int otto_pie_83xx_l3_rule_read(struct otto_dsa_priv *priv, int row, struct pie_rule *pr);
int otto_pie_83xx_l3_rule_write(struct otto_dsa_priv *priv, int row, struct pie_rule *pr);
int otto_pie_83xx_gate_rule_write(struct otto_dsa_priv *priv, int i, struct pie_rule *pr);
int otto_pie_rule_clear(struct otto_dsa_priv *priv, int idx);

void otto_pie_839x_rule_dump(struct pie_rule *pr);
void otto_pie_930x_rule_dump_raw(u32 r[]);
int otto_pie_930x_flow_reserve(struct otto_dsa_priv *priv);
void otto_pie_930x_flow_release(struct otto_dsa_priv *priv);

#endif /* _OTTO_PIE_H */
