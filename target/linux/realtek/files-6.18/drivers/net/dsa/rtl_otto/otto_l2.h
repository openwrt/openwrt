/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OTTO_L2_H
#define _OTTO_L2_H

#include <linux/bits.h>
#include <linux/soc/realtek/otto_table.h>
#include <linux/types.h>

struct otto_dsa_priv;
struct otto_l2_entry;

/* Hardware encodings for L2 action fields. 83xx fields are 2 bits, so only
 * the values 0-3 are valid there. 93xx fields are 3 bits.
 */
enum otto_l2_action {
	OTTO_L2_ACTION_FORWARD = 0,
	OTTO_L2_ACTION_DROP = 1,
	OTTO_L2_ACTION_TRAP2CPU = 2,
	OTTO_L2_ACTION_COPY2CPU = 3,
	OTTO_L2_ACTION_TRAP2MASTER = 4,
	OTTO_L2_ACTION_COPY2MASTER = 5,
};

#define RTL930X_L2_PORT_DABLK_CTRL		(0x9060)
#define RTL930X_L2_PORT_SABLK_CTRL		(0x905c)

/* ToDo: MAX_MC_GROUPS could be increased
 * 838x/839x/930x/931x -> 8192/16384/16384/32768 entries (priv->l2_hash_rows)
 * They are shared with unicast entries
 */
#define MAX_MC_GROUPS 512
/* ToDo: MAX_MC_PMASKS could be increased
 * 838x/839x/930x/931x -> 512/4096/1024/4096 entries
 */
#define MAX_MC_PMASKS 512
#define RTL838X_MC_PMASK_ALL_PORTS (GENMASK(RTL838X_CPU_PORT, 0))
#define RTL930X_MC_PMASK_ALL_PORTS (GENMASK(RTL930X_CPU_PORT, 0))
#define RTL931X_MC_PMASK_ALL_PORTS (GENMASK_ULL(RTL931X_CPU_PORT, 0))
#define MC_PMASK_ALL_PORTS_IDX		(MAX_MC_PMASKS - 1)
#define MC_PMASK_FRONT_PORTS_IDX	(MAX_MC_PMASKS - 2)
#define MC_PMASK_UNKN_MC_IDX		(MAX_MC_PMASKS - 3)
/* The multicast groups use the portmasks below the ones for flooding */
#define MC_PMASK_GROUPS			MC_PMASK_UNKN_MC_IDX

struct otto_l2_cfg {
	u8 bucket_size;
	/* An L3 next hop can name a CAM entry by its L2 index */
	bool cam_nexthop;
	enum otto_table_id cam_tbl;
	int ctrl_1;
	bool high_res_age;
	u32 port_action_bits;	/* Bits per port in SA and move action registers */
	u32 port_aging_out;
	u32 port_mv_act;
	u32 port_new_sa_fwd;
	u32 port_static_mv_act;
	u32 self_mac_trap_ctrl;
	u32 trk_static_mv_act;
	enum otto_table_id uc_tbl;

	void (*enable_bcast_flood)(struct otto_dsa_priv *priv, int port, bool enable);
	void (*enable_flood)(struct otto_dsa_priv *priv, int port, bool enable);
	void (*enable_learning)(struct otto_dsa_priv *priv, int port, bool enable);
	void (*enable_mcast_flood)(struct otto_dsa_priv *priv, int port, bool enable);
	int (*fast_age)(struct otto_dsa_priv *priv, int port, int vid);
	u32 (*hash_key)(struct otto_dsa_priv *priv, u64 seed);
	u64 (*hash_seed)(u64 mac, u32 vid);
	void (*learning_setup)(struct otto_dsa_priv *priv);
	int (*port_new_salrn)(int port);
	u64 (*read_cam)(struct otto_dsa_priv *priv, int idx, struct otto_l2_entry *e);
	u64 (*read_entry_using_hash)(struct otto_dsa_priv *priv,
				     u32 hash, u32 pos, struct otto_l2_entry *e);
	int (*read_mcast_pmask)(int idx, u64 *portmask);
	int (*set_ageing_time)(struct otto_dsa_priv *priv, unsigned long msec);
	void (*set_uc_lm_act)(struct otto_dsa_priv *priv, int port, u32 action);
	void (*write_cam)(struct otto_dsa_priv *priv, int idx, struct otto_l2_entry *e);
	void (*write_entry_using_hash)(struct otto_dsa_priv *priv,
				       u32 hash, u32 pos, struct otto_l2_entry *e);
	void (*write_mcast_pmask)(int idx, u64 portmask);
};

extern const struct otto_l2_cfg otto_l2_838x_cfg;
extern const struct otto_l2_cfg otto_l2_839x_cfg;
extern const struct otto_l2_cfg otto_l2_930x_cfg;
extern const struct otto_l2_cfg otto_l2_931x_cfg;

/* Returns the L2 ageing time in seconds. */
int otto_l2_get_ageing_time(struct otto_dsa_priv *priv);
void otto_l2_port_set_salrn(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_port_sync_uc_lm(struct otto_dsa_priv *priv, int port);
void otto_l2_port_action_set(struct otto_dsa_priv *priv, u32 reg, int port,
			     enum otto_l2_action action);
int otto_l2_table_init(struct otto_dsa_priv *priv);
u64 otto_l2_read(struct otto_dsa_priv *priv, int idx, struct otto_l2_entry *e);
void otto_l2_write(struct otto_dsa_priv *priv, int idx, struct otto_l2_entry *e);

int otto_l2_find(struct otto_dsa_priv *priv, u64 seed, struct otto_l2_entry *e);
int otto_l2_find_slot(struct otto_dsa_priv *priv, u64 seed, struct otto_l2_entry *e);
bool otto_l2_holds(struct otto_dsa_priv *priv, int idx, u64 seed, struct otto_l2_entry *e);
bool otto_l2_nexthop_reaches(struct otto_dsa_priv *priv, int idx);
void otto_l2_83xx_flood_setup(struct otto_dsa_priv *priv);

#endif /* _OTTO_L2_H */
