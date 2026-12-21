// SPDX-License-Identifier: GPL-2.0-only

#include <asm/mach-rtl-otto/mach-rtl-otto.h>
#include <linux/etherdevice.h>
#include <linux/regmap.h>

#include "otto_lag.h"
#include "otto_led.h"
#include "otto_l2.h"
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

#define RTL931X_SFLOW_CTRL			(0x8400)

/* IMR_GLB does not exit on RTL931X */
#define RTL931X_IMR_PORT_LINK_STS_CHG		(0x126C)
#define RTL931X_ISR_GLB_SRC			(0x12B4)
#define RTL931X_ISR_PORT_LINK_STS_CHG		(0x12B8)

const struct otto_dsa_cfg otto_dsa_931x_cfg = {
	.switch_ops = &rtldsa_93xx_switch_ops,
	.cpu_port = RTL931X_CPU_PORT,
	.isr_glb_src = RTL931X_ISR_GLB_SRC,
	.isr_port_link_sts_chg = RTL931X_ISR_PORT_LINK_STS_CHG,
	.imr_port_link_sts_chg = RTL931X_IMR_PORT_LINK_STS_CHG,
	/* imr_glb does not exist on RTL931X */
	.port_ignore = 0x3f,
	.iso = &otto_iso_931x_cfg,
	.l2 = &otto_l2_931x_cfg,
	.lag = &otto_lag_931x_cfg,
	.led = &otto_led_931x_cfg,
	.mac = &otto_mac_931x_cfg,
	.mirror = &otto_mirror_931x_cfg,
	.pie = &otto_pie_931x_cfg,
	.qos = &otto_qos_931x_cfg,
	.stats = &otto_stats_931x_cfg,
	.rma = &otto_rma_931x_cfg,
	.stp = &otto_stp_931x_cfg,
	.vlan = &otto_vlan_931x_cfg,
	.port_rate_police_add = otto_tc_931x_port_rate_police_add,
	.port_rate_police_del = otto_tc_931x_port_rate_police_del,
	.tc_egress_shaper_set = otto_tc_931x_egress_shaper_set,
	.tc_max_burst = U16_MAX,
	.sflow_ctrl = RTL931X_SFLOW_CTRL,
};
