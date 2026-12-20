// SPDX-License-Identifier: GPL-2.0-only

#include <asm/mach-rtl-otto/mach-rtl-otto.h>
#include <linux/etherdevice.h>
#include <linux/inetdevice.h>
#include <linux/regmap.h>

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
#include "otto_storm.h"
#include "otto_tc.h"
#include "otto_vlan.h"
#include "otto_rma.h"
#include "otto_stp.h"

#define RTL930X_VLAN_PORT_AFT			(0x8260)

#define RTL930X_SFLOW_CTRL			(0xBEA0)

#define RTL930X_IMR_GLB				(0xC628)
#define RTL930X_IMR_PORT_LINK_STS_CHG		(0xC62C)
#define RTL930X_ISR_GLB				(0xC658)
#define RTL930X_ISR_PORT_LINK_STS_CHG		(0xC660)

static void rtldsa_930x_print_matrix(struct otto_dsa_priv *priv)
{
	int tbl = otto_table_acquire(RTL9300_TBL_PORT_ISO_CTRL);
	u32 v;

	for (int i = 0; i < 29; i++) {
		__otto_table_read(tbl, i, &v);
		pr_debug("> %08x\n", v);
	}
	otto_table_release(tbl);
}

/* Enable traffic between a source port and a destination port matrix */
static void rtl930x_traffic_set(struct otto_dsa_priv *priv, int source, u64 dest_matrix)
{
	u32 v = dest_matrix << 3;

	otto_table_write(RTL9300_TBL_PORT_ISO_CTRL, source, &v);
}

static void rtl930x_traffic_enable(struct otto_dsa_priv *priv, int source, int dest)
{
	int tbl = otto_table_acquire(RTL9300_TBL_PORT_ISO_CTRL);
	u32 v;

	__otto_table_read(tbl, source, &v);
	v |= BIT(dest + 3);
	__otto_table_write(tbl, source, &v);
	otto_table_release(tbl);
}

static void rtl930x_traffic_disable(struct otto_dsa_priv *priv, int source, int dest)
{
	int tbl = otto_table_acquire(RTL9300_TBL_PORT_ISO_CTRL);
	u32 v;

	__otto_table_read(tbl, source, &v);
	v &= ~BIT(dest + 3);
	__otto_table_write(tbl, source, &v);
	otto_table_release(tbl);
}

static u32 rtl930x_read_debug_reg(struct otto_dsa_priv *priv, u32 reg)
{
	u32 val;

	if (regmap_read(priv->map, reg, &val))
		return 0;
	return val;
}

void rtl9300_dump_debug(struct otto_dsa_priv *priv)
{
	u16 r = RTL930X_STAT_PRVTE_DROP_COUNTER0;

	for (int i = 0; i < 10; i++) {
		pr_debug("# %d %08x %08x %08x %08x %08x %08x %08x %08x\n", i * 8,
			 rtl930x_read_debug_reg(priv, r),
			 rtl930x_read_debug_reg(priv, r + 4),
			 rtl930x_read_debug_reg(priv, r + 8),
			 rtl930x_read_debug_reg(priv, r + 12),
			 rtl930x_read_debug_reg(priv, r + 16),
			 rtl930x_read_debug_reg(priv, r + 20),
			 rtl930x_read_debug_reg(priv, r + 24),
			 rtl930x_read_debug_reg(priv, r + 28));
		r += 32;
	}
	pr_debug("# %08x %08x %08x %08x %08x\n",
		 rtl930x_read_debug_reg(priv, r),
		 rtl930x_read_debug_reg(priv, r + 4),
		 rtl930x_read_debug_reg(priv, r + 8),
		 rtl930x_read_debug_reg(priv, r + 12),
		 rtl930x_read_debug_reg(priv, r + 16));
	rtldsa_930x_print_matrix(priv);
	pr_debug("RTL930X_L2_PORT_SABLK_CTRL: %08x, RTL930X_L2_PORT_DABLK_CTRL %08x\n",
		 rtl930x_read_debug_reg(priv, RTL930X_L2_PORT_SABLK_CTRL),
		 rtl930x_read_debug_reg(priv, RTL930X_L2_PORT_DABLK_CTRL));
}

const struct otto_dsa_cfg otto_dsa_930x_cfg = {
	.switch_ops = &rtldsa_93xx_switch_ops,
	.cpu_port = RTL930X_CPU_PORT,
	.traffic_enable = rtl930x_traffic_enable,
	.traffic_disable = rtl930x_traffic_disable,
	.traffic_set = rtl930x_traffic_set,
	.isr_glb_src = RTL930X_ISR_GLB,
	.isr_port_link_sts_chg = RTL930X_ISR_PORT_LINK_STS_CHG,
	.imr_port_link_sts_chg = RTL930X_IMR_PORT_LINK_STS_CHG,
	.imr_glb = RTL930X_IMR_GLB,
	.port_ignore = 0x3f,
	.vlan_tables_read = otto_vlan_930x_tables_read,
	.vlan_set_tagged = otto_vlan_930x_set_tagged,
	.vlan_set_untagged = otto_vlan_930x_set_untagged,
	.vlan_profile_dump = otto_vlan_930x_profile_dump,
	.vlan_profile_setup = otto_vlan_930x_profile_setup,
	.vlan_port_aft = RTL930X_VLAN_PORT_AFT,
	.vlan_port_igr_fltr = RTL930X_VLAN_PORT_IGR_FLTR,
	.vlan_fwd_on_inner = otto_vlan_930x_port_forward_on_inner,
	.vlan_qinq_setup = otto_vlan_930x_qinq_setup,
	.vlan_port_qinq_set = otto_vlan_930x_port_qinq_set,
	.vlan_set_egr_filter = otto_vlan_930x_set_egr_filter,
	.l2 = &otto_l2_930x_cfg,
	.lag = &otto_lag_930x_cfg,
	.led = &otto_led_930x_cfg,
	.mac = &otto_mac_930x_cfg,
	.mirror = &otto_mirror_930x_cfg,
	.pie = &otto_pie_930x_cfg,
	.qos = &otto_qos_930x_cfg,
	.stats = &otto_stats_930x_cfg,
	.storm = &otto_storm_930x_cfg,
	.rma = &otto_rma_930x_cfg,
	.stp = &otto_stp_930x_cfg,
	.port_rate_police_add = otto_tc_930x_port_rate_police_add,
	.port_rate_police_del = otto_tc_930x_port_rate_police_del,
	.print_matrix = rtldsa_930x_print_matrix,
	.vlan_port_keep_tag_set = otto_vlan_930x_port_keep_tag_set,
	.vlan_port_tag_ctrl = RTL930X_VLAN_PORT_TAG_STS_CTRL_BASE,
	.vlan_port_tag_keep = RTL930X_VLAN_PORT_TAG_KEEP,
	.vlan_port_pvid_set = otto_vlan_930x_port_pvid_set,
	.tc_egress_shaper_set = otto_tc_930x_egress_shaper_set,
	.tc_max_burst = U16_MAX - RTL930X_MAX_FRAME,
	.sflow_ctrl = RTL930X_SFLOW_CTRL,
};
