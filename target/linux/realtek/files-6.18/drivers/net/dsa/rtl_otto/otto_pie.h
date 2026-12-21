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

/* Flow offload uses blocks 3..15 as VACL; blocks 0..2 retain priority for tc.
 * Blocks 3..8 hold IPv4 rows; blocks 9..15 hold IPv6 row pairs.
 */
#define RTL930X_PIE_FLOW_FIRST	(3 * PIE_BLOCK_SIZE)
#define RTL930X_PIE_FLOW6_FIRST	(9 * PIE_BLOCK_SIZE)
#define RTL930X_PIE_FLOW_END	(16 * PIE_BLOCK_SIZE)

struct pie_rule;
struct otto_dsa_priv;
struct seq_file;

/* What debugfs shows of a PIE block */
struct otto_pie_tc_block {
	u16 used;
	u8 templates[2];
	bool ingress;
	bool flow;	/* flow offload can reserve it */
	bool iacl;	/* in the IACL phase, not in the VACL phase */
	bool lookup;
	bool failed;	/* out of service until reprobe */
};

struct otto_pie_tc_status {
	struct otto_pie_tc_block blocks[MAX_PIE_ENTRIES / PIE_BLOCK_SIZE];
	int n_blocks;
	bool flow_reserved;
	bool flow_failed;
};

struct otto_pie_cfg {
	int n_blocks;
	bool rule_id_is_log_counter;	/* PIE rule ID doubles as the LOG counter ID */
	bool cls_flower;		/* Supports ingress tc flower offload */
	int (*init)(struct otto_dsa_priv *priv);
	int (*rule_add)(struct otto_dsa_priv *priv, struct pie_rule *pr);
	void (*rule_rm)(struct otto_dsa_priv *priv, struct pie_rule *pr);
	/* Fills in all but the used rows and the failed state. A family without
	 * it has no TC debugfs.
	 */
	void (*tc_block_status)(struct otto_dsa_priv *priv, int block,
				struct otto_pie_tc_block *b);

	/* RTL83xx L3 and tag gate */
	int l3_first;	/* first of the entries kept for L3 routes */
	int hold_rules;	/* temporary per-family traps before the routes */
	int gate_rules;	/* tag gate before the traps and routes */
	int (*rule_read)(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
	int (*rule_write)(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
	int (*rule_install)(struct otto_dsa_priv *priv, struct pie_rule *pr, int idx);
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

void otto_pie_tc_status(struct otto_dsa_priv *priv, struct otto_pie_tc_status *status);
void otto_pie_839x_rule_dump(struct pie_rule *pr);
void otto_pie_930x_rule_dump_raw(u32 r[]);
int otto_pie_930x_flow_reserve(struct otto_dsa_priv *priv);
void otto_pie_930x_flow_release(struct otto_dsa_priv *priv);
int otto_pie_930x_flow_init(struct otto_dsa_priv *priv);
int otto_pie_930x_flow_cleanup(struct otto_dsa_priv *priv);
int otto_pie_930x_flow_dump(struct otto_dsa_priv *priv, struct seq_file *s,
			  const struct pie_rule *pr);
int otto_pie_930x_flow_rule_add(struct otto_dsa_priv *priv, struct pie_rule *pr);
void otto_pie_930x_flow_rule_rm(struct otto_dsa_priv *priv, struct pie_rule *pr);

#endif /* _OTTO_PIE_H */
