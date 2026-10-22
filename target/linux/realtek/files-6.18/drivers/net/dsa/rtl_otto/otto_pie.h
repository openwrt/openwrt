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

/* Fasttrack uses blocks 2..15 as VACL; blocks 0..1 retain priority for tc.
 * Blocks 2..9 hold IPv4 rows; blocks 10..15 hold IPv6 row pairs.
 */
#define RTL930X_PIE_FLOW_FIRST	(2 * PIE_BLOCK_SIZE)
#define RTL930X_PIE_FLOW6_FIRST	(10 * PIE_BLOCK_SIZE)
#define RTL930X_PIE_FLOW_END	(16 * PIE_BLOCK_SIZE)

struct pie_rule;
struct otto_dsa_priv;
struct seq_file;

struct otto_pie_cfg {
	int n_blocks;
	bool rule_id_is_log_counter;	/* PIE rule ID doubles as the LOG counter ID */
	bool cls_flower;		/* Supports ingress tc flower offload */
	int (*init)(struct otto_dsa_priv *priv);
	int (*rule_add)(struct otto_dsa_priv *priv, struct pie_rule *pr);
	void (*rule_rm)(struct otto_dsa_priv *priv, struct pie_rule *pr);

	/* RTL83xx L3 and tag gate */
	int l3_first;	/* first of the entries kept for L3 routes */
	int gate_rules;	/* entries before those, kept for the tag gate */
	int (*rule_read)(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
	int (*rule_write)(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
	int (*rule_install)(struct otto_dsa_priv *priv, struct pie_rule *pr, int idx);
};

extern const struct otto_pie_cfg otto_pie_838x_cfg;
extern const struct otto_pie_cfg otto_pie_839x_cfg;
extern const struct otto_pie_cfg otto_pie_930x_cfg;
extern const struct otto_pie_cfg otto_pie_931x_cfg;

int otto_pie_83xx_l3_rule_read(struct otto_dsa_priv *priv, int row, struct pie_rule *pr);
int otto_pie_83xx_l3_rule_write(struct otto_dsa_priv *priv, int row, struct pie_rule *pr);
int otto_pie_83xx_gate_rule_write(struct otto_dsa_priv *priv, int i, struct pie_rule *pr);

struct otto_pie_tc_block {
	u16 used;
	u8 phase;
	u8 templates[2];
	bool lookup;
	bool reserved;
};

struct otto_pie_tc_status {
	struct otto_pie_tc_block blocks[16];
	bool flow_reserved;
	bool flow_failed;
};

void otto_pie_839x_rule_dump(struct pie_rule *pr);
void otto_pie_930x_rule_dump_raw(u32 r[]);
void otto_pie_930x_tc_status(struct otto_dsa_priv *priv, struct otto_pie_tc_status *status);
int otto_pie_930x_flow_init(struct otto_dsa_priv *priv);
int otto_pie_930x_flow_cleanup(struct otto_dsa_priv *priv);
int otto_pie_930x_flow_dump(struct otto_dsa_priv *priv, struct seq_file *s,
			  const struct pie_rule *pr);
int otto_pie_930x_flow_rule_add(struct otto_dsa_priv *priv, struct pie_rule *pr);
void otto_pie_930x_flow_rule_rm(struct otto_dsa_priv *priv, struct pie_rule *pr);

#endif /* _OTTO_PIE_H */
