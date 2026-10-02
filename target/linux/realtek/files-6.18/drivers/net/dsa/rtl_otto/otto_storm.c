// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>
#include <linux/regmap.h>
#include <net/dsa.h>

#include "otto_dsa.h"
#include "otto_storm.h"

#define RTL930X_STORM_LB_PPS_CTRL		0x8A68
#define RTL930X_STORM_LB_PPS_CTRL_TICK		GENMASK(15, 4)
#define RTL930X_STORM_LB_PPS_CTRL_TKN		GENMASK(3, 0)
#define RTL930X_STORM_PORT_CTRL			0x8A6C
#define RTL930X_STORM_PORT_CTRL_BYTES(port)	BIT(port)
#define RTL930X_STORM_PORT_UC_CTRL(port)	(0x8A70 + ((port) * 8))
#define RTL930X_STORM_PORT_MC_CTRL(port)	(0x8B60 + ((port) * 8))
#define RTL930X_STORM_PORT_BC_CTRL(port)	(0x8C50 + ((port) * 8))
#define RTL930X_STORM_PORT_BC_BURST(port)	(0x8C54 + ((port) * 8))
#define RTL930X_STORM_PORT_BC_LB_RST		0x8D38
#define RTL930X_STORM_PORT_BC_LB_RST_PORT(port)	BIT(port)
#define RTL930X_STORM_CTRL_ENABLE		BIT(24)
#define RTL930X_STORM_CTRL_RATE			GENMASK(23, 0)
#define RTL930X_STORM_CTRL_BURST		GENMASK(15, 0)

void otto_storm_930x_init(struct otto_dsa_priv *priv)
{
	struct dsa_port *dp;

	regmap_write(priv->map, RTL930X_STORM_LB_PPS_CTRL,
		     FIELD_PREP(RTL930X_STORM_LB_PPS_CTRL_TICK, 16) |
		     FIELD_PREP(RTL930X_STORM_LB_PPS_CTRL_TKN, 1));

	dsa_switch_for_each_user_port(dp, priv->ds) {
		regmap_clear_bits(priv->map, RTL930X_STORM_PORT_UC_CTRL(dp->index),
				  RTL930X_STORM_CTRL_ENABLE);
		regmap_clear_bits(priv->map, RTL930X_STORM_PORT_MC_CTRL(dp->index),
				  RTL930X_STORM_CTRL_ENABLE);
		regmap_clear_bits(priv->map, RTL930X_STORM_PORT_BC_CTRL(dp->index),
				  RTL930X_STORM_CTRL_ENABLE);
	}
}

int otto_storm_930x_bcast_set(struct otto_dsa_priv *priv, int port, u32 rate, u32 burst)
{
	int err;

	if (!rate)
		return regmap_clear_bits(priv->map, RTL930X_STORM_PORT_BC_CTRL(port),
					 RTL930X_STORM_CTRL_ENABLE);

	err = regmap_clear_bits(priv->map, RTL930X_STORM_PORT_CTRL,
				RTL930X_STORM_PORT_CTRL_BYTES(port));
	if (!err)
		err = regmap_write(priv->map, RTL930X_STORM_PORT_BC_BURST(port),
				   FIELD_PREP(RTL930X_STORM_CTRL_BURST, burst));
	if (!err)
		err = regmap_write(priv->map, RTL930X_STORM_PORT_BC_CTRL(port),
				   RTL930X_STORM_CTRL_ENABLE |
				   FIELD_PREP(RTL930X_STORM_CTRL_RATE, rate));
	if (!err)
		err = regmap_write(priv->map, RTL930X_STORM_PORT_BC_LB_RST,
				   RTL930X_STORM_PORT_BC_LB_RST_PORT(port));
	if (err)
		regmap_clear_bits(priv->map, RTL930X_STORM_PORT_BC_CTRL(port),
				  RTL930X_STORM_CTRL_ENABLE);

	return err;
}
