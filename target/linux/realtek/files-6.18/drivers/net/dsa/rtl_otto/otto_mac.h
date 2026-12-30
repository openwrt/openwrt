/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_MAC_H
#define _OTTO_MAC_H

#include <linux/phy.h>
#include <linux/types.h>

/* RTL838x stops at what its datasheet gives, below the vendor SDK value */
#define RTL838X_MAX_FRAME			10000
#define RTL839X_MAX_FRAME			12288
#define RTL930X_MAX_FRAME			12288
#define RTL931X_MAX_FRAME			12288

struct dsa_switch;
struct ethtool_keee;
struct otto_dsa_priv;
struct phylink_config;

enum rtldsa_mac_link_state_source {
	RTLDSA_MAC_LINK_STATE_SOURCE_PCS,
	RTLDSA_MAC_LINK_STATE_SOURCE_PHY,
};

struct otto_mac_force_mode_cfg {
	u32 duplex_mask;
	u32 fc_force_en_mask;
	u32 force_en_mask;
	u32 link_up_mask;
	u32 media_mask;
	u32 rx_pause_mask;
	u32 speed_mask;
	u32 tx_pause_mask;
};

/* Use max_len_ctrl for a switch-wide limit or max_len_reg for per-port
 * limits. Write the mirror register too if max_len_ctrl_dup is set.
 * A zero max_frame disables MTU changes. Call EEE hooks with reg_mutex held.
 * The driver can set up EEE on the ports below eee_ports only.
 */
struct otto_mac_cfg {
	unsigned long capabilities;
	int eee_ports;
	struct otto_mac_force_mode_cfg force_mode;
	u32 force_mode_eee_mask;
	int link_sts;
	int max_frame;
	int max_len_ctrl;
	int max_len_ctrl_dup;
	const struct phylink_mac_ops *phylink_ops;

	int (*force_mode_ctrl)(int port);
	void (*init_eee)(struct otto_dsa_priv *priv, bool enable);
	int (*link_state_source_set)(struct otto_dsa_priv *priv, int port,
				     enum rtldsa_mac_link_state_source source,
				     phy_interface_t interface);
	int (*max_len_reg)(int port);
	int (*port_ctrl)(int port);
	void (*set_eee)(struct otto_dsa_priv *priv, int port, bool enable);
};

void otto_mac_phylink_get_caps(struct dsa_switch *ds, int port,
			       struct phylink_config *config);
int otto_mac_port_max_mtu(struct dsa_switch *ds, int port);
int otto_mac_port_change_mtu(struct dsa_switch *ds, int port, int new_mtu);
bool otto_mac_support_eee(struct dsa_switch *ds, int port);
int otto_mac_set_eee(struct dsa_switch *ds, int port, struct ethtool_keee *e);

extern const struct otto_mac_cfg otto_mac_838x_cfg;
extern const struct otto_mac_cfg otto_mac_839x_cfg;
extern const struct otto_mac_cfg otto_mac_930x_cfg;
extern const struct otto_mac_cfg otto_mac_931x_cfg;

#endif /* _OTTO_MAC_H */
