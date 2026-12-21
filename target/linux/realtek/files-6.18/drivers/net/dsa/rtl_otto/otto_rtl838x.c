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
#include "otto_tc.h"
#include "otto_vlan.h"
#include "otto_rma.h"
#include "otto_stp.h"

/* Switch interrupts */
#define RTL838X_IMR_GLB				(0x1100)
#define RTL838X_IMR_PORT_LINK_STS_CHG		(0x1104)
#define RTL838X_ISR_GLB_SRC			(0x1148)
#define RTL838X_ISR_PORT_LINK_STS_CHG		(0x114C)

const struct otto_dsa_cfg otto_dsa_838x_cfg = {
	.switch_ops = &rtldsa_83xx_switch_ops,
	.cpu_port = RTL838X_CPU_PORT,
	.isr_glb_src = RTL838X_ISR_GLB_SRC,
	.isr_port_link_sts_chg = RTL838X_ISR_PORT_LINK_STS_CHG,
	.imr_port_link_sts_chg = RTL838X_IMR_PORT_LINK_STS_CHG,
	.imr_glb = RTL838X_IMR_GLB,
	.port_ignore = 0x1f,
	.iso = &otto_iso_838x_cfg,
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
	.tc = &otto_tc_838x_cfg,
	.vlan = &otto_vlan_838x_cfg,
};
