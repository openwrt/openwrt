// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>
#include <linux/regmap.h>
#include <net/dsa.h>

#include "otto_dsa.h"
#include "otto_storm.h"

#define RTL930X_STORM_LB_PPS_CTRL		0x8a68
#define RTL930X_STORM_PORT_BC_CTRL		0x8c50
#define RTL930X_STORM_PORT_BC_LB_RST		0x8d38
#define RTL930X_STORM_PORT_CTRL			0x8a6c
#define RTL930X_STORM_PORT_MC_CTRL		0x8b60
#define RTL930X_STORM_PORT_UC_CTRL		0x8a70

#define RTL931X_STORM_LB_PPS_CTRL		0xb008
#define RTL931X_STORM_PORT_BC_CTRL		0xb3c4
#define RTL931X_STORM_PORT_BC_LB_RST		0xb58c
#define RTL931X_STORM_PORT_CTRL			0xb00c
#define RTL931X_STORM_PORT_MC_CTRL		0xb1ec
#define RTL931X_STORM_PORT_UC_CTRL		0xb014

#define RTL931X_SYS_CLK_SEL			  GENMASK(14, 13)
#define RTL931X_SYS_CLK_SEL_325MHZ		  1
#define RTL931X_SYS_CLK_SEL_175MHZ		  2

#define RTL93XX_STORM_LB_PPS_CTRL_TICK		  GENMASK(15, 4)
#define RTL93XX_STORM_LB_PPS_CTRL_TKN		  GENMASK(3, 0)

#define RTL93XX_STORM_PORT_TYPE_CTRL(base, port)  ((base) + (port) * 8)
#define RTL93XX_STORM_CTRL_ENABLE		  BIT(24)
#define RTL93XX_STORM_CTRL_RATE			  GENMASK(23, 0)
#define RTL93XX_STORM_PORT_TYPE_BURST(base, port) ((base) + (port) * 8 + 4)
#define RTL93XX_STORM_CTRL_BURST		  GENMASK(15, 0)

#define RTL93XX_STORM_PORT_MASK(base, port)	  ((base) + (port) / 32 * 4)

static void otto_storm_93xx_init(struct otto_dsa_priv *priv, u32 tick)
{
	const struct otto_storm_cfg *cfg = priv->storm;
	struct dsa_port *dp;

	regmap_write(priv->map, cfg->lb_pps_ctrl,
		     FIELD_PREP(RTL93XX_STORM_LB_PPS_CTRL_TICK, tick) |
		     FIELD_PREP(RTL93XX_STORM_LB_PPS_CTRL_TKN, 1));

	dsa_switch_for_each_user_port(dp, priv->ds) {
		regmap_clear_bits(priv->map,
				  RTL93XX_STORM_PORT_TYPE_CTRL(cfg->port_uc_ctrl, dp->index),
				  RTL93XX_STORM_CTRL_ENABLE);
		regmap_clear_bits(priv->map,
				  RTL93XX_STORM_PORT_TYPE_CTRL(cfg->port_mc_ctrl, dp->index),
				  RTL93XX_STORM_CTRL_ENABLE);
		regmap_clear_bits(priv->map,
				  RTL93XX_STORM_PORT_TYPE_CTRL(cfg->port_bc_ctrl, dp->index),
				  RTL93XX_STORM_CTRL_ENABLE);
	}
}

static void otto_storm_930x_init(struct otto_dsa_priv *priv)
{
	otto_storm_93xx_init(priv, 16);
}

static void otto_storm_931x_init(struct otto_dsa_priv *priv)
{
	u32 tick, val = 0;

	regmap_read(priv->map, RTL931X_MAC_L2_GLOBAL_CTRL2, &val);

	switch (FIELD_GET(RTL931X_SYS_CLK_SEL, val)) {
	case RTL931X_SYS_CLK_SEL_325MHZ:
		tick = 77;
		break;
	case RTL931X_SYS_CLK_SEL_175MHZ:
		tick = 42;
		break;
	default:
		tick = 39;
		break;
	}

	otto_storm_93xx_init(priv, tick);
}

static int otto_storm_93xx_bcast_set(struct otto_dsa_priv *priv, int port, u32 rate, u32 burst)
{
	const struct otto_storm_cfg *cfg = priv->storm;
	u32 ctrl = RTL93XX_STORM_PORT_TYPE_CTRL(cfg->port_bc_ctrl, port);
	int err;

	if (!rate)
		return regmap_clear_bits(priv->map, ctrl, RTL93XX_STORM_CTRL_ENABLE);

	err = regmap_clear_bits(priv->map, RTL93XX_STORM_PORT_MASK(cfg->port_ctrl, port),
				BIT(port % 32));
	if (!err)
		err = regmap_write(priv->map,
				   RTL93XX_STORM_PORT_TYPE_BURST(cfg->port_bc_ctrl, port),
				   FIELD_PREP(RTL93XX_STORM_CTRL_BURST, burst));
	if (!err)
		err = regmap_write(priv->map, ctrl,
				   RTL93XX_STORM_CTRL_ENABLE |
				   FIELD_PREP(RTL93XX_STORM_CTRL_RATE, rate));
	if (!err)
		err = regmap_write(priv->map, RTL93XX_STORM_PORT_MASK(cfg->port_bc_lb_rst, port),
				   BIT(port % 32));
	if (err)
		regmap_clear_bits(priv->map, ctrl, RTL93XX_STORM_CTRL_ENABLE);

	return err;
}

const struct otto_storm_cfg otto_storm_930x_cfg = {
	.lb_pps_ctrl = RTL930X_STORM_LB_PPS_CTRL,
	.max_burst = RTL93XX_STORM_CTRL_BURST,
	.max_rate = RTL93XX_STORM_CTRL_RATE,
	.milli_pkts = 1014,
	.port_bc_ctrl = RTL930X_STORM_PORT_BC_CTRL,
	.port_bc_lb_rst = RTL930X_STORM_PORT_BC_LB_RST,
	.port_ctrl = RTL930X_STORM_PORT_CTRL,
	.port_mc_ctrl = RTL930X_STORM_PORT_MC_CTRL,
	.port_uc_ctrl = RTL930X_STORM_PORT_UC_CTRL,

	.bcast_set = otto_storm_93xx_bcast_set,
	.init = otto_storm_930x_init,
};

const struct otto_storm_cfg otto_storm_931x_cfg = {
	.lb_pps_ctrl = RTL931X_STORM_LB_PPS_CTRL,
	.max_burst = RTL93XX_STORM_CTRL_BURST,
	.max_rate = RTL93XX_STORM_CTRL_RATE,
	.milli_pkts = 994,
	.port_bc_ctrl = RTL931X_STORM_PORT_BC_CTRL,
	.port_bc_lb_rst = RTL931X_STORM_PORT_BC_LB_RST,
	.port_ctrl = RTL931X_STORM_PORT_CTRL,
	.port_mc_ctrl = RTL931X_STORM_PORT_MC_CTRL,
	.port_uc_ctrl = RTL931X_STORM_PORT_UC_CTRL,

	.bcast_set = otto_storm_93xx_bcast_set,
	.init = otto_storm_931x_init,
};
