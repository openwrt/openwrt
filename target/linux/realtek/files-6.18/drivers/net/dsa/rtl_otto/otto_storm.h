/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_STORM_H
#define _OTTO_STORM_H

#include <linux/types.h>

struct otto_dsa_priv;

struct otto_storm_cfg {
	u32 max_burst;
	u32 max_rate;
	u32 milli_pkts;

	int (*bcast_set)(struct otto_dsa_priv *priv, int port, u32 rate, u32 burst);
	void (*init)(struct otto_dsa_priv *priv);
};

extern const struct otto_storm_cfg otto_storm_930x_cfg;

#endif /* _OTTO_STORM_H */
