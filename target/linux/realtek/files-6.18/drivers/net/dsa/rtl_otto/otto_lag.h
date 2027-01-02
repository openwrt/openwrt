/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OTTO_LAG_H
#define _OTTO_LAG_H

#include <linux/types.h>

struct dsa_lag;
struct dsa_switch;
struct netdev_lag_upper_info;
struct netlink_ext_ack;
struct otto_l2_entry;
struct otto_dsa_priv;
struct otto_lag_93xx_entry;

#define MAX_LAGS 16

struct otto_lag_cfg {
	u8 num_lag_ids;
	/* The hash setup supports layer3+4 bonds using the L4 port bits. */
	bool offload_l34;
	int trk_ctrl;
	int trk_hash_ctrl;
	/* Only transmitting members enter the trunk mask. Keep the others
	 * blocked in hardware STP.
	 */
	bool tx_uses_member_mask;

	void (*fill_data)(u32 data[], struct otto_lag_93xx_entry *e);
	void (*prepare_fdb)(struct otto_l2_entry *e, int lag_group);
	int (*set_distribution_algorithm)(struct otto_dsa_priv *priv, int group,
					  int algoidx, u32 algomask);
	void (*set_local_group_id)(struct otto_dsa_priv *priv, int local_group,
				   int global_group, bool valid);
	void (*set_local_port2group)(struct otto_dsa_priv *priv, int group,
				     int port, bool valid);
	void (*set_port2group)(int group, int port, bool valid);
	int (*set_port_members)(struct otto_dsa_priv *priv, int group, u64 members,
				struct netdev_lag_upper_info *info);
	int (*setup_algomask)(struct otto_dsa_priv *priv, int group,
			      struct netdev_lag_upper_info *info);
	void (*switch_init)(struct otto_dsa_priv *priv);
	void (*sync_tables)(struct otto_dsa_priv *priv);
	int (*table)(void);
	int (*trk_mbr_ctr)(int group);
	void (*write_data)(u32 data[], struct otto_lag_93xx_entry *e);
};

extern const struct otto_lag_cfg otto_lag_838x_cfg;
extern const struct otto_lag_cfg otto_lag_839x_cfg;
extern const struct otto_lag_cfg otto_lag_930x_cfg;
extern const struct otto_lag_cfg otto_lag_931x_cfg;

int otto_lag_find_group_from_port(struct otto_dsa_priv *priv, int port);
int otto_lag_port_change(struct dsa_switch *ds, int port);
int otto_lag_port_join(struct dsa_switch *ds, int port, struct dsa_lag lag,
		       struct netdev_lag_upper_info *info,
		       struct netlink_ext_ack *extack);
int otto_lag_port_leave(struct dsa_switch *ds, int port, struct dsa_lag lag);

#endif /* _OTTO_LAG_H */
