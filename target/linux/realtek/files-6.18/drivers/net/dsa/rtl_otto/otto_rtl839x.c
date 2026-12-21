// SPDX-License-Identifier: GPL-2.0-only

#include <asm/mach-rtl-otto/mach-rtl-otto.h>
#include <linux/etherdevice.h>
#include <linux/regmap.h>

#include "otto_lag.h"
#include "otto_l2.h"
#include "otto_l3.h"
#include "otto_pie.h"
#include "otto_qos.h"
#include "otto_mirror.h"
#include "otto_mac.h"
#include "otto_dsa.h"
#include "otto_stats.h"
#include "otto_tc.h"
#include "otto_vlan.h"
#include "otto_rma.h"
#include "otto_stp.h"

#define RTL839X_IMR_GLB				(0x0064)
#define RTL839X_IMR_PORT_LINK_STS_CHG		(0x0068)
#define RTL839X_ISR_GLB_SRC			(0x009c)
#define RTL839X_ISR_PORT_LINK_STS_CHG		(0x00a0)

const struct otto_dsa_cfg otto_dsa_839x_cfg = {
	.switch_ops = &rtldsa_83xx_switch_ops,
	.cpu_port = RTL839X_CPU_PORT,
	.isr_glb_src = RTL839X_ISR_GLB_SRC,
	.isr_port_link_sts_chg = RTL839X_ISR_PORT_LINK_STS_CHG,
	.imr_port_link_sts_chg = RTL839X_IMR_PORT_LINK_STS_CHG,
	.imr_glb = RTL839X_IMR_GLB,
	.port_ignore = 0x3f,
	.iso = &otto_iso_839x_cfg,
	.l2 = &otto_l2_839x_cfg,
	.lag = &otto_lag_839x_cfg,
	.mac = &otto_mac_839x_cfg,
	.mirror = &otto_mirror_839x_cfg,
	.pie = &otto_pie_839x_cfg,
	.qos = &otto_qos_839x_cfg,
	.stats = &otto_stats_839x_cfg,
	.rma = &otto_rma_839x_cfg,
	.stp = &otto_stp_839x_cfg,
	.tc = &otto_tc_839x_cfg,
	.vlan = &otto_vlan_839x_cfg,
};
