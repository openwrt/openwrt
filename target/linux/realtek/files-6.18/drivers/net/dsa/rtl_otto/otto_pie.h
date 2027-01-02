/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OTTO_PIE_H
#define _OTTO_PIE_H

#include <linux/soc/realtek/otto_common.h>
#include <linux/soc/realtek/otto_table.h>
#include <linux/types.h>

/* PIE actions */
#define PIE_ACT_COPY_TO_PORT	2
#define PIE_ACT_REDIRECT_TO_PORT 4
#define PIE_ACT_ROUTE_UC	6
#define PIE_ACT_VID_ASSIGN	0

#define PIE_BLOCK_SIZE 128
#define PIE_ROW(block, i)	((block) * PIE_BLOCK_SIZE + (i))
#define PIE_BLOCK_TEMPLATES 3	/* templates a block selects at most */
#define MAX_PIE_ENTRIES (18 * PIE_BLOCK_SIZE)
#define MAX_COUNTERS 2048
#define MAX_PIE_METERS 256

/* The rows for routes of a family that routes through the PIE */
#define PIE_L3_RULES		512

/* Fasttrack can reserve blocks 3..15; blocks 0..2 always remain with tc */
#define RTL930X_PIE_FLOW_FIRST	(3 * PIE_BLOCK_SIZE)
#define RTL930X_PIE_FLOW_END	(16 * PIE_BLOCK_SIZE)

struct pie_rule;
struct otto_dsa_priv;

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
};

/* What the rows are for that tc does not get */
enum otto_pie_region {
	OTTO_PIE_GATE_SHUT,	/* tag gate: all to the CPU while one of its rules is missing */
	OTTO_PIE_GATE,		/* VLANs that Linux routes go on to the routes */
	OTTO_PIE_GATE_TRAP,	/* and the others to the CPU */
	OTTO_PIE_HOLD,		/* temporary traps, a block for each IP family */
	OTTO_PIE_ROUTE,
	OTTO_PIE_REGIONS
};

/* Drops what exceeds the rate once the burst is used up, both in units of the switch */
struct otto_pie_meter {
	u32 rate;
	u32 burst;
	bool packets;	/* counts packets, not bytes */
};

/* The meters that rules can send their frames through */
struct otto_pie_meter_cfg {
	int n;			/* 0 without */
	u32 max_rate;
	u32 max_burst;
	u32 rate_bytes;		/* bytes per second in a unit of the rate */
	u32 burst_bytes;	/* bytes in a unit of the burst */
	/* Replaces all of a meter and resets its buckets */
	int (*write)(struct otto_dsa_priv *priv, int idx, const struct otto_pie_meter *meter);
};

struct otto_pie_cfg {
	int n_blocks;
	int tc_blocks;	/* blocks searched for tc rules, from block 0 */
	int group_blocks;	/* blocks that form a logical block */
	int flow_first;		/* first entry flow offload can reserve, 0 for none */
	bool rule_id_is_log_counter;	/* PIE rule ID doubles as the LOG counter ID */
	bool cls_flower;		/* Supports ingress tc flower offload */
	bool spm_tells_lag_members;	/* SPM holds the physical port, SPN the LAG */
	bool l4_type_from_l4;		/* IP fragments after the first have no FRAME_TYPE_L4 */
	/* What only this family needs, the end of otto_pie_init() */
	int (*setup)(struct otto_dsa_priv *priv);
	/* The template of a block that covers a row */
	int (*rule_template)(struct otto_dsa_priv *priv, const struct pie_rule *pr, int block);
	/* Fills in all but the used rows and the failed state. A family without
	 * it has no TC debugfs.
	 */
	void (*tc_block_status)(struct otto_dsa_priv *priv, int block,
				struct otto_pie_tc_block *b);

	const u8 *templates;	/* n_fields of enum otto_pie_field for each */
	int n_fields;
	bool icmp_in_sport;	/* ICMP type and code are in the field of the L4 source port */
	u32 blk_tmplte_ctrl;	/* register of block 0 that selects its templates */
	const u8 *block_templates;	/* n_blocks times block_n_templates numbers of templates */
	int block_n_templates;	/* templates a block selects */
	int tmplte_bits;	/* bits per template in that register */
	enum otto_table_id table;	/* the rows */
	int entry_words;	/* 32 bit words of a row */
	int data_bit;		/* bit of the row where the value of field 0 starts, 16 bits each */
	int mask_bit;		/* the same for the masks, not at the start of a word everywhere */
	bool icmp_swab;		/* ICMP type and code are swapped */
	u32 blk_lookup_ctrl;	/* register with a bit for each block that turns its lookup on */
	u32 clr_ctrl;		/* register that empties rows */
	int clr_to_shift;	/* where the last row is in it */
	bool clr_lookup_off;	/* the lookup of the blocks has to be off for that */
	u32 port_lookup_ctrl;	/* register of port 0 that turns the lookup of its frames on */
	u32 blk_pwr_ctrl;	/* register with a bit for each block that powers it on */
	u32 meter_glb_ctrl;	/* register whose bit 0 includes the gap between frames in metering */

	/* What a row has besides the fields of a template. Only RTL83xx reads rows. */
	void (*write_fixed_fields)(u32 r[], struct pie_rule *pr);
	int (*write_action)(u32 r[], struct pie_rule *pr);
	void (*read_fixed_fields)(u32 r[], struct pie_rule *pr);
	int (*read_action)(u32 r[], struct pie_rule *pr);

	struct {
		u16 first;	/* row */
		u16 n;		/* 0 without */
	} regions[OTTO_PIE_REGIONS];

	struct otto_pie_meter_cfg meter;
};

/* What happens to the frames of @key, say a VLAN, that come in on @ports */
struct otto_pie_set_rule {
	u64 ports;	/* none: no rule, all bits: after an error nobody knows */
	u32 key;	/* a set has one rule for each */
	u16 val;
	struct otto_pie_set_rule *match;	/* the one wanted in this row, or its row */
};

/* Rules that keep a region as it is wanted, see otto_pie_set_sync(). No frame may need the
 * order of two of them. The caller locks.
 */
struct otto_pie_set {
	enum otto_pie_region region;
	int max;		/* rows */
	/* Adds to @pr, which has the ports, what else it matches and what it does */
	void (*fill)(struct otto_dsa_priv *priv, const struct otto_pie_set_rule *r,
		     struct pie_rule *pr);
	struct otto_pie_set_rule *have;	/* by row */
	struct otto_pie_set_rule *want;	/* from otto_pie_set_want() */
	int n;			/* of them, 0 to begin anew */
};

extern const struct otto_pie_cfg otto_pie_838x_cfg;
extern const struct otto_pie_cfg otto_pie_839x_cfg;
extern const struct otto_pie_cfg otto_pie_930x_cfg;
extern const struct otto_pie_cfg otto_pie_931x_cfg;

int otto_pie_init(struct otto_dsa_priv *priv);
int otto_pie_83xx_l3_lookup(struct otto_dsa_priv *priv, u8 families);
int otto_pie_region_read(struct otto_dsa_priv *priv, enum otto_pie_region region, int i,
			 struct pie_rule *pr);
int otto_pie_region_write(struct otto_dsa_priv *priv, enum otto_pie_region region, int i,
			  struct pie_rule *pr);
int otto_pie_set_init(struct otto_dsa_priv *priv, struct otto_pie_set *set,
		      enum otto_pie_region region,
		      void (*fill)(struct otto_dsa_priv *priv, const struct otto_pie_set_rule *r,
				   struct pie_rule *pr));
int otto_pie_set_want(struct otto_pie_set *set, u32 key, u16 val, u64 ports);
int otto_pie_set_grow(struct otto_dsa_priv *priv, struct otto_pie_set *set);
int otto_pie_set_shrink(struct otto_dsa_priv *priv, struct otto_pie_set *set);
int otto_pie_set_sync(struct otto_dsa_priv *priv, struct otto_pie_set *set);

int otto_pie_rule_rows(const struct pie_rule *pr);
bool otto_pie_rule_needs_pair(const struct pie_rule *pr);
bool otto_pie_rule_fits(struct otto_dsa_priv *priv, const struct pie_rule *pr, int idx);
int otto_pie_rule_install(struct otto_dsa_priv *priv, struct pie_rule *pr, int idx);
int otto_pie_rule_clear(struct otto_dsa_priv *priv, int idx, int rows);
int otto_pie_meter_get(struct otto_dsa_priv *priv, const struct otto_pie_meter *meter);
void otto_pie_meter_put(struct otto_dsa_priv *priv, int idx);
void otto_pie_tc_status(struct otto_dsa_priv *priv, struct otto_pie_tc_status *status);
int otto_pie_930x_flow_reserve(struct otto_dsa_priv *priv);
void otto_pie_930x_flow_release(struct otto_dsa_priv *priv);

#endif /* _OTTO_PIE_H */
