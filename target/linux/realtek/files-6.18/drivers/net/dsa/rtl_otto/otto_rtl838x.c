// SPDX-License-Identifier: GPL-2.0-only

#include <asm/mach-rtl-otto/mach-rtl-otto.h>
#include <linux/etherdevice.h>
#include <linux/iopoll.h>
#include <linux/regmap.h>
#include <net/nexthop.h>

#include "otto_lag.h"
#include "otto_led.h"
#include "otto_l2.h"
#include "otto_l3.h"
#include "otto_pie.h"
#include "otto_qos.h"
#include "otto_mirror.h"
#include "otto_mac.h"
#include "otto_dsa.h"
#include "otto_stats.h"
#include "otto_vlan.h"
#include "otto_rma.h"
#include "otto_stp.h"

#define RTL838X_PORT_ISO_CTRL(port)		(0x4100 + ((port) << 2))

/* Switch interrupts */
#define RTL838X_IMR_GLB				(0x1100)
#define RTL838X_IMR_PORT_LINK_STS_CHG		(0x1104)
#define RTL838X_ISR_GLB_SRC			(0x1148)
#define RTL838X_ISR_PORT_LINK_STS_CHG		(0x114C)

static u32 rtl838x_read_debug_reg(struct otto_dsa_priv *priv, u32 reg)
{
	u32 val;

	if (regmap_read(priv->map, reg, &val))
		return 0;
	return val;
}

static void rtldsa_838x_print_matrix(struct otto_dsa_priv *priv)
{
	for (int i = 0; i < 28; i += 8)
		pr_debug("> %8x %8x %8x %8x %8x %8x %8x %8x\n",
			 rtl838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 0)),
			 rtl838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 1)),
			 rtl838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 2)),
			 rtl838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 3)),
			 rtl838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 4)),
			 rtl838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 5)),
			 rtl838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 6)),
			 rtl838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 7)));
	pr_debug("CPU_PORT> %8x\n", rtl838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(28)));
}

static inline int rtl838x_port_iso_ctrl(int p)
{
	return RTL838X_PORT_ISO_CTRL(p);
}

static void rtl838x_traffic_set(struct otto_dsa_priv *priv, int source, u64 dest_matrix)
{
	/* As on RTL839x: a frame routed in hardware may have to leave through
	 * the port it came in on, and the isolation mask applies to it.
	 */
	regmap_write(priv->map, rtl838x_port_iso_ctrl(source), (u32)dest_matrix | BIT(source));
}

static void rtl838x_traffic_enable(struct otto_dsa_priv *priv, int source, int dest)
{
	regmap_write_bits(priv->map, rtl838x_port_iso_ctrl(source), BIT(dest), BIT(dest));
}

static void rtl838x_traffic_disable(struct otto_dsa_priv *priv, int source, int dest)
{
	regmap_write_bits(priv->map, rtl838x_port_iso_ctrl(source), BIT(dest), 0);
}

const struct otto_dsa_cfg otto_dsa_838x_cfg = {
	.switch_ops = &rtldsa_83xx_switch_ops,
	.cpu_port = RTL838X_CPU_PORT,
	.traffic_enable = rtl838x_traffic_enable,
	.traffic_disable = rtl838x_traffic_disable,
	.traffic_set = rtl838x_traffic_set,
	.isr_glb_src = RTL838X_ISR_GLB_SRC,
	.isr_port_link_sts_chg = RTL838X_ISR_PORT_LINK_STS_CHG,
	.imr_port_link_sts_chg = RTL838X_IMR_PORT_LINK_STS_CHG,
	.imr_glb = RTL838X_IMR_GLB,
	.port_ignore = 0x1f,
	.l2 = &otto_l2_838x_cfg,
	.lag = &otto_lag_838x_cfg,
	.mac = &otto_mac_838x_cfg,
	.led = &otto_led_838x_cfg,
	.mirror = &otto_mirror_838x_cfg,
	.pie = &otto_pie_838x_cfg,
	.qos = &otto_qos_838x_cfg,
	.stats = &otto_stats_838x_cfg,
	.rma = &otto_rma_838x_cfg,
	.stp = &otto_stp_838x_cfg,
	.vlan = &otto_vlan_838x_cfg,
	.print_matrix = rtldsa_838x_print_matrix,
};
