/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OTTO_L2_H
#define _OTTO_L2_H

#include <linux/bits.h>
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

#define RTL838X_PORT_ISO_CTRL(port)		(0x4100 + ((port) << 2))

#define RTL838X_L2_CTRL_1			(0x3204)
#define RTL839X_L2_CTRL_1			(0x3804)
#define RTL930X_L2_AGE_CTRL			(0x8FDC)
#define RTL931X_L2_AGE_CTRL			(0xC804)
#define RTL838X_L2_PORT_AGING_OUT		(0x3358)
#define RTL839X_L2_PORT_AGING_OUT		(0x3b74)
#define	RTL930X_L2_PORT_AGE_CTRL		(0x8FE0)
#define	RTL931X_L2_PORT_AGE_CTRL		(0xc808)

#define SALRN_PORT_SHIFT(p)			((p % 16) * 2)
#define SALRN_MODE_MASK				0x3
#define SALRN_MODE_HARDWARE			0
#define SALRN_MODE_DISABLED			2

#define RTL930X_L2_PORT_SABLK_CTRL		(0x905c)
#define RTL930X_L2_PORT_DABLK_CTRL		(0x9060)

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
/* Direct bitmasks for 93xx L2_UNKN_UC_FLD registers (not MC table indices). */
#define RTL930X_MC_PMASK_FRONT_PORTS (GENMASK(RTL930X_CPU_PORT - 1, 0))
#define RTL931X_MC_PMASK_FRONT_PORTS (GENMASK_ULL(RTL931X_CPU_PORT - 1, 0))
#define MC_PMASK_ALL_PORTS_IDX		(MAX_MC_PMASKS - 1)
#define MC_PMASK_FRONT_PORTS_IDX	(MAX_MC_PMASKS - 2)
#define MC_PMASK_UNKN_MC_IDX		(MAX_MC_PMASKS - 3)
/* The multicast groups use the portmasks below the ones for flooding */
#define MC_PMASK_GROUPS			MC_PMASK_UNKN_MC_IDX

/* Returns the L2 ageing time in seconds. */
int otto_l2_get_ageing_time(struct otto_dsa_priv *priv);
void otto_l2_port_sync_uc_lm(struct otto_dsa_priv *priv, int port);
int otto_l2_table_init(struct otto_dsa_priv *priv);
u64 otto_l2_read(struct otto_dsa_priv *priv, int idx, struct otto_l2_entry *e);
void otto_l2_write(struct otto_dsa_priv *priv, int idx, struct otto_l2_entry *e);

int otto_l2_find(struct otto_dsa_priv *priv, u64 seed, struct otto_l2_entry *e);
int otto_l2_find_slot(struct otto_dsa_priv *priv, u64 seed, struct otto_l2_entry *e);
bool otto_l2_holds(struct otto_dsa_priv *priv, int idx, u64 seed, struct otto_l2_entry *e);
bool otto_l2_nexthop_reaches(struct otto_dsa_priv *priv, int idx);

u64 otto_l2_838x_hash_seed(u64 mac, u32 vid);
u32 otto_l2_838x_hash_key(struct otto_dsa_priv *priv, u64 seed);
int otto_l2_838x_port_new_salrn(int p);
u64 otto_l2_838x_read_entry_using_hash(u32 hash, u32 pos, struct otto_l2_entry *e);
void otto_l2_838x_write_entry_using_hash(struct otto_dsa_priv *priv,
					 u32 hash, u32 pos, struct otto_l2_entry *e);
u64 otto_l2_838x_read_cam(int idx, struct otto_l2_entry *e);
void otto_l2_838x_write_cam(int idx, struct otto_l2_entry *e);
u64 otto_l2_838x_read_mcast_pmask(int idx);
void otto_l2_838x_write_mcast_pmask(int idx, u64 portmask);
void otto_l2_838x_learning_setup(struct otto_dsa_priv *priv);
void otto_l2_838x_enable_learning(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_838x_set_port_new_sa_trap(struct otto_dsa_priv *priv, int port, bool trap);
void otto_l2_838x_set_uc_lm_act(struct otto_dsa_priv *priv, int port, u32 action);
void otto_l2_838x_enable_flood(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_838x_enable_mcast_flood(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_838x_enable_bcast_flood(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_838x_set_static_move_action(struct otto_dsa_priv *priv,
					 int port, bool forward);
int otto_l2_838x_fast_age(struct otto_dsa_priv *priv, int port, int vid);
int otto_l2_838x_set_ageing_time(struct otto_dsa_priv *priv, unsigned long msec);
u64 otto_l2_839x_hash_seed(u64 mac, u32 vid);
u32 otto_l2_839x_hash_key(struct otto_dsa_priv *priv, u64 seed);
int otto_l2_839x_port_new_salrn(int p);
u64 otto_l2_839x_read_entry_using_hash(u32 hash, u32 pos, struct otto_l2_entry *e);
void otto_l2_839x_write_entry_using_hash(struct otto_dsa_priv *priv,
					 u32 hash, u32 pos, struct otto_l2_entry *e);
u64 otto_l2_839x_read_cam(int idx, struct otto_l2_entry *e);
void otto_l2_839x_write_cam(int idx, struct otto_l2_entry *e);
u64 otto_l2_839x_read_mcast_pmask(int idx);
void otto_l2_839x_write_mcast_pmask(int idx, u64 portmask);
void otto_l2_839x_learning_setup(struct otto_dsa_priv *priv);
void otto_l2_839x_enable_learning(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_839x_set_port_new_sa_trap(struct otto_dsa_priv *priv, int port, bool trap);
void otto_l2_839x_set_uc_lm_act(struct otto_dsa_priv *priv, int port, u32 action);
void otto_l2_839x_enable_flood(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_839x_enable_mcast_flood(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_839x_enable_bcast_flood(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_839x_set_static_move_action(struct otto_dsa_priv *priv,
					 int port, bool forward);
int otto_l2_839x_fast_age(struct otto_dsa_priv *priv, int port, int vid);
int otto_l2_839x_set_ageing_time(struct otto_dsa_priv *priv, unsigned long msec);
int otto_l2_930x_port_new_salrn(int p);
void otto_l2_930x_learning_setup(struct otto_dsa_priv *priv);
void otto_l2_930x_enable_learning(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_930x_set_port_new_sa_trap(struct otto_dsa_priv *priv, int port, bool trap);
void otto_l2_930x_set_uc_lm_act(struct otto_dsa_priv *priv, int port, u32 action);
void otto_l2_930x_enable_flood(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_930x_enable_bcast_flood(struct otto_dsa_priv *priv, int port, bool enable);
u64 otto_l2_930x_hash_seed(u64 mac, u32 vid);
u32 otto_l2_930x_hash_key(struct otto_dsa_priv *priv, u64 seed);
u64 otto_l2_930x_read_entry_using_hash(u32 hash, u32 pos, struct otto_l2_entry *e);
void otto_l2_930x_write_entry_using_hash(struct otto_dsa_priv *priv,
					 u32 hash, u32 pos, struct otto_l2_entry *e);
u64 otto_l2_930x_read_cam(int idx, struct otto_l2_entry *e);
void otto_l2_930x_write_cam(int idx, struct otto_l2_entry *e);
u64 otto_l2_930x_read_mcast_pmask(int idx);
void otto_l2_930x_write_mcast_pmask(int idx, u64 portmask);
int otto_l2_930x_fast_age(struct otto_dsa_priv *priv, int port, int vid);
int otto_l2_930x_set_ageing_time(struct otto_dsa_priv *priv, unsigned long msec);
int otto_l2_931x_port_new_salrn(int p);
u64 otto_l2_931x_hash_seed(u64 mac, u32 vid);
u32 otto_l2_931x_hash_key(struct otto_dsa_priv *priv, u64 seed);
u64 otto_l2_931x_read_entry_using_hash(u32 hash, u32 pos, struct otto_l2_entry *e);
u64 otto_l2_931x_read_cam(int idx, struct otto_l2_entry *e);
void otto_l2_931x_write_cam(int idx, struct otto_l2_entry *e);
void otto_l2_931x_write_entry_using_hash(struct otto_dsa_priv *priv,
					 u32 hash, u32 pos, struct otto_l2_entry *e);
void otto_l2_931x_learning_setup(struct otto_dsa_priv *priv);
void otto_l2_931x_enable_learning(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_931x_set_port_new_sa_trap(struct otto_dsa_priv *priv, int port, bool trap);
void otto_l2_931x_set_uc_lm_act(struct otto_dsa_priv *priv, int port, u32 action);
void otto_l2_931x_enable_flood(struct otto_dsa_priv *priv, int port, bool enable);
void otto_l2_931x_enable_bcast_flood(struct otto_dsa_priv *priv, int port, bool enable);
u64 otto_l2_931x_read_mcast_pmask(int idx);
void otto_l2_931x_write_mcast_pmask(int idx, u64 portmask);
int otto_l2_931x_set_ageing_time(struct otto_dsa_priv *priv, unsigned long msec);
int otto_l2_931x_fast_age(struct otto_dsa_priv *priv, int port, int vid);

#endif /* _OTTO_L2_H */
