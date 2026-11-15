// SPDX-License-Identifier: GPL-2.0-only

#include <asm/mach-rtl-otto/mach-rtl-otto.h>
#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/inetdevice.h>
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
#include "otto_storm.h"
#include "otto_tc.h"
#include "otto_vlan.h"
#include "otto_stp.h"

#define RTL930X_VLAN_PORT_AFT			(0x8260)

#define RTL930X_PRI_SEL_PORT_PRI(p)		(0x9AE8 + (((p) / 10) * 4))

#define RTL930X_SFLOW_CTRL			(0xBEA0)

#define RTL930X_TRK_HASH_CTRL			(0x9F80)
#define RTL930X_TRK_CTRL			(0x9F88)

#define RTL930X_RMA_BPDU_FLD_PMSK		(0x9F18)

#define RTL930X_IMR_GLB				(0xC628)
#define RTL930X_IMR_PORT_LINK_STS_CHG		(0xC62C)
#define RTL930X_ISR_GLB				(0xC658)
#define RTL930X_ISR_PORT_LINK_STS_CHG		(0xC660)

#define RTL930X_LED_GLB_CTRL			(0xCC00)

#define RTL930X_RMA_BPDU_CTRL			(0x9E7C)

#define RTL930X_RMA_PTP_CTRL			(0x9E88)

#define RTL930X_RMA_LLDP_CTRL			(0x9EFC)

#define RTL930X_RMA_EAPOL_CTRL			(0x9F08)
#define RTL930X_SPCL_TRAP_PORT_CTRL		(0xA1A0)

/* Port LED Control */
#define RTL930X_LED_PORT_NUM_CTRL(p)		(0xCC04 + (((p >> 4) << 2)))
#define RTL930X_LED_SET0_0_CTRL			(0xCC28)
#define RTL930X_LED_PORT_COPR_SET_SEL_CTRL(p)	(0xCC2C + (((p >> 4) << 2)))
#define RTL930X_LED_PORT_FIB_SET_SEL_CTRL(p)	(0xCC34 + (((p >> 4) << 2)))
#define RTL930X_LED_PORT_COPR_MASK_CTRL		(0xCC3C)
#define RTL930X_LED_PORT_FIB_MASK_CTRL		(0xCC40)
#define RTL930X_LED_PORT_COMBO_MASK_CTRL	(0xCC44)
#define RTL930X_LED_PORT_MASK			GENMASK(RTL930X_CPU_PORT - 1, 0)

#define RTL930X_LED_GLB_ACTIVE_LOW				BIT(22)
#define RTL930X_LED_CLK_SEL_MASK				GENMASK(17, 16)
#define RTL930X_LED_CLK_SEL_800NS				0
#define RTL930X_LED_CLK_SEL_400NS				1
#define RTL930X_LED_CLK_SEL_200NS				2
#define RTL930X_LED_CLK_SEL_100NS				3

#define RTL930X_LED_SETX_0_CTRL(x) (RTL930X_LED_SET0_0_CTRL - (x * 8))
#define RTL930X_LED_SETX_1_CTRL(x) (RTL930X_LED_SETX_0_CTRL(x) - 4)

/* get register for given set and led in the set */
#define RTL930X_LED_SETX_LEDY(x, y) (RTL930X_LED_SETX_0_CTRL(x) - 4 * (y / 2))

/* get shift for given led in any set */
#define RTL930X_LED_SET_LEDX_SHIFT(x) (16 * (x % 2))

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

static void rtldsa_930x_set_receive_management_action(struct otto_dsa_priv *priv,
						int port, rma_ctrl_t type,
						action_type_t action)
{
	u32 shift;
	u32 value;
	u32 reg;

	/* hack for value mapping */
	if (type == GRATARP && action == COPY2CPU)
		action = TRAP2MASTERCPU;

	/* PTP doesn't allow to flood to all ports */
	if (action == FLOODALL &&
	    (type == PTP || type == PTP_UDP || type == PTP_ETH2)) {
		pr_warn("%s: Port flooding not supported for PTP\n", __func__);
		return;
	}

	switch (action) {
	case FORWARD:
		value = 0;
		break;
	case DROP:
		value = 1;
		break;
	case TRAP2CPU:
		value = 2;
		break;
	case TRAP2MASTERCPU:
		value = 3;
		break;
	case FLOODALL:
		value = 4;
		break;
	default:
		return;
	}

	switch (type) {
	case BPDU:
		reg = RTL930X_RMA_BPDU_CTRL + (port / 10) * 4;
		shift = (port % 10) * 3;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 2, shift), value << shift);
		break;
	case PTP:
		reg = RTL930X_RMA_PTP_CTRL + port * 4;

		/* udp */
		regmap_write_bits(priv->map, reg, GENMASK(3, 2), value << 2);

		/* eth2 */
		regmap_write_bits(priv->map, reg, GENMASK(1, 0), value);
		break;
	case PTP_UDP:
		reg = RTL930X_RMA_PTP_CTRL + port * 4;
		regmap_write_bits(priv->map, reg, GENMASK(3, 2), value << 2);
		break;
	case PTP_ETH2:
		reg = RTL930X_RMA_PTP_CTRL + port * 4;
		regmap_write_bits(priv->map, reg, GENMASK(1, 0), value);
		break;
	case LLDP:
		reg = RTL930X_RMA_LLDP_CTRL + (port / 10) * 4;
		shift = (port % 10) * 3;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 2, shift), value << shift);
		break;
	case EAPOL:
		reg = RTL930X_RMA_EAPOL_CTRL + (port / 10) * 4;
		shift = (port % 10) * 3;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 2, shift), value << shift);
		break;
	case GRATARP:
		/* The two-bit action field cannot encode FLOODALL (4). */
		if (value > 3) {
			pr_warn("%s: Port flooding not supported for GRATARP\n", __func__);
			return;
		}
		reg = RTL930X_SPCL_TRAP_PORT_CTRL + (port / 16) * 4;
		shift = (port % 16) * 2;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 1, shift), value << shift);
		break;
	}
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

static void rtldsa_930x_led_get_forced(const struct device_node *node,
				       const u8 leds_in_set[4],
				       u8 forced_leds_per_port[RTL930X_CPU_PORT])
{
	DECLARE_BITMAP(mask, RTL930X_CPU_PORT);
	unsigned int port;
	char set_str[36];
	u32 pm;

	for (u8 set = 0; set < 4; set++) {
		snprintf(set_str, sizeof(set_str), "realtek,led-set%d-force-port-mask", set);
		if (of_property_read_u32(node, set_str, &pm))
			continue;

		bitmap_from_arr32(mask, &pm, RTL930X_CPU_PORT);

		for_each_set_bit(port, mask, RTL930X_CPU_PORT)
			forced_leds_per_port[port] = leds_in_set[set];
	}
}

static void rtl930x_led_init(struct otto_dsa_priv *priv)
{
	u8 forced_leds_per_port[RTL930X_CPU_PORT] = {};
	struct device_node *node;
	struct device *dev = priv->dev;
	u8 leds_in_set[4] = {};
	u32 led_mode = 1;
	u32 clk_freq;
	u32 pm = 0;
	u32 pm_copper, pm_fiber, pm_combo;
	int ret;

	node = of_find_compatible_node(NULL, NULL, "realtek,rtl9300-leds");
	if (!node) {
		dev_dbg(dev, "No compatible LED node found\n");
		return;
	}

	ret = of_property_read_u32(node, "clock-frequency", &clk_freq);
	if (!ret) {
		u8 clk_sel;

		switch (clk_freq) {
		case 10000000:
			clk_sel = RTL930X_LED_CLK_SEL_100NS;
			break;
		case 5000000:
			clk_sel = RTL930X_LED_CLK_SEL_200NS;
			break;
		case 1250000:
			clk_sel = RTL930X_LED_CLK_SEL_800NS;
			break;
		default:
			dev_warn(dev, "invalid LED clock frequency, falling back to default\n");
			fallthrough;
		case 2500000:
			clk_sel = RTL930X_LED_CLK_SEL_400NS;
			break;
		}

		regmap_write_bits(priv->map, RTL930X_LED_GLB_CTRL, RTL930X_LED_CLK_SEL_MASK,
				  FIELD_PREP(RTL930X_LED_CLK_SEL_MASK, clk_sel));
	}

	for (int set = 0; set < 4; set++) {
		char set_name[16] = {0};
		u32 set_config[4];
		int leds_in_this_set = 0;

		/* Reset LED set configuration */
		regmap_write(priv->map, RTL930X_LED_SETX_0_CTRL(set), 0);
		regmap_write(priv->map, RTL930X_LED_SETX_1_CTRL(set), 0);

		/* Each LED set has (up to) 4 LEDs, and each LED is configured
		 * with 16 bits. So each 32 bit register holds configuration for
		 * 2 LEDs. Therefore, each set requires 2 registers for
		 * configuring all 4 LEDs.
		 */
		snprintf(set_name, sizeof(set_name), "led_set%d", set);
		leds_in_this_set = of_property_count_u32_elems(node, set_name);

		if (leds_in_this_set <= 0 || leds_in_this_set > ARRAY_SIZE(set_config)) {
			if (leds_in_this_set != -EINVAL) {
				dev_err(dev, "%s invalid, skipping this set, leds_in_this_set=%d, should be (0, %d]\n",
					set_name, leds_in_this_set, ARRAY_SIZE(set_config));
			}

			continue;
		}

		dev_info(dev, "%s has %d LEDs configured\n", set_name, leds_in_this_set);
		leds_in_set[set] = leds_in_this_set;

		if (of_property_read_u32_array(node, set_name, set_config, leds_in_this_set))
			break;

		/* Write configuration for selected LEDs */
		for (int i = 0, led = leds_in_this_set - 1; led >= 0; led--, i++) {
			regmap_write_bits(priv->map, RTL930X_LED_SETX_LEDY(set, led),
					  GENMASK(15, 0) << RTL930X_LED_SET_LEDX_SHIFT(led),
					  (0xffff & set_config[i]) << RTL930X_LED_SET_LEDX_SHIFT(led));
		}
	}

	rtldsa_930x_led_get_forced(node, leds_in_set, forced_leds_per_port);

	for (int i = 0; i < priv->r->cpu_port; i++) {
		int pos = (i << 1) % 32;
		u32 set;

		regmap_write_bits(priv->map, RTL930X_LED_PORT_FIB_SET_SEL_CTRL(i),
				  GENMASK(1, 0) << pos, 0);
		regmap_write_bits(priv->map, RTL930X_LED_PORT_COPR_SET_SEL_CTRL(i),
				  GENMASK(1, 0) << pos, 0);

		if (!priv->ports[i].phy && !priv->ports[i].has_pcs && !(forced_leds_per_port[i]))
			continue;

		if (forced_leds_per_port[i] > 0)
			priv->ports[i].leds_on_this_port = forced_leds_per_port[i];

		/* 0x0 = 1 led, 0x1 = 2 leds, 0x2 = 3 leds, 0x3 = 4 leds per port */
		regmap_write_bits(priv->map, RTL930X_LED_PORT_NUM_CTRL(i), GENMASK(1, 0) << pos,
				  (((u32)priv->ports[i].leds_on_this_port - 1) & 0x3) << pos);

		pm |= BIT(i);

		set = priv->ports[i].led_set;
		regmap_write_bits(priv->map, RTL930X_LED_PORT_COPR_SET_SEL_CTRL(i),
				  GENMASK(1, 0) << pos, (set & 0x3) << pos);
		set = priv->ports[i].led_set_fiber;
		regmap_write_bits(priv->map, RTL930X_LED_PORT_FIB_SET_SEL_CTRL(i),
				  GENMASK(1, 0) << pos, (set & 0x3) << pos);
	}

	/* Set LED mode */
	of_property_read_u32(node, "realtek,led-mode", &led_mode);
	regmap_write_bits(priv->map, RTL930X_LED_GLB_CTRL, GENMASK(1, 0), led_mode & 0x3);

	/* Set LED active state */
	if (of_property_read_bool(node, "active-low"))
		regmap_write_bits(priv->map, RTL930X_LED_GLB_CTRL, RTL930X_LED_GLB_ACTIVE_LOW, 0);
	else
		regmap_write_bits(priv->map, RTL930X_LED_GLB_CTRL, RTL930X_LED_GLB_ACTIVE_LOW,
				  RTL930X_LED_GLB_ACTIVE_LOW);

	/*
	 * The port type masks (copper LEDs, fiber LEDs, LEDs shared by both media) define the
	 * layout of the serial LED chain. Bits beyond the last port are ignored.
	 */
	pm_copper = pm;
	pm_fiber = pm;
	pm_combo = pm;
	of_property_read_u32(node, "realtek,led-copper-port-mask", &pm_copper);
	of_property_read_u32(node, "realtek,led-fiber-port-mask", &pm_fiber);
	of_property_read_u32(node, "realtek,led-combo-port-mask", &pm_combo);
	pm_copper &= RTL930X_LED_PORT_MASK;
	pm_fiber &= RTL930X_LED_PORT_MASK;
	pm_combo &= RTL930X_LED_PORT_MASK;
	regmap_write(priv->map, RTL930X_LED_PORT_COPR_MASK_CTRL, pm_copper);
	regmap_write(priv->map, RTL930X_LED_PORT_FIB_MASK_CTRL, pm_fiber);
	regmap_write(priv->map, RTL930X_LED_PORT_COMBO_MASK_CTRL, pm_combo);

	for (int i = 0; i < 24; i++)
		dev_dbg(dev, "%08x: %08x\n", 0xbb00cc00 + i * 4,
			rtl930x_read_debug_reg(priv, 0xcc00 + i * 4));
}

const struct otto_dsa_cfg otto_dsa_930x_cfg = {
	.switch_ops = &rtldsa_93xx_switch_ops,
	.phylink_mac_ops = &otto_mac_93xx_phylink_ops,
	.stp_init = otto_stp_930x_init,
	.l2_bucket_size = 8,
	.n_mst = 64,
	.num_lag_ids = 16,
	.cpu_port = RTL930X_CPU_PORT,
	.l2_uc_tbl = RTL9300_TBL_L2_UC,
	.l2_cam_tbl = RTL9300_TBL_L2_CAM_UC,
	.l2_cam_nexthop = true,
	.stat_port_rst = RTL930X_STAT_PORT_RST,
	.stat_rst = RTL930X_STAT_RST,
	.stat_port_std_mib = RTL930X_STAT_PORT_MIB_CNTR,
	.stat_port_prv_mib = RTL930X_STAT_PORT_PRVTE_CNTR,
	.mib_desc = &otto_stats_930x_mib_desc,
	.drop_desc = &otto_stats_930x_drop_desc,
	.stat_counters_lock = otto_stats_counters_lock_register,
	.stat_counters_unlock = otto_stats_counters_unlock_register,
	.stat_update_counters_atomically = otto_stats_update_counters_atomically,
	.stat_counter_poll_interval = OTTO_STATS_COUNTERS_POLL_INTERVAL,
	.traffic_enable = rtl930x_traffic_enable,
	.traffic_disable = rtl930x_traffic_disable,
	.traffic_set = rtl930x_traffic_set,
	.l2_ctrl_1 = RTL930X_L2_AGE_CTRL,
	.l2_port_aging_out = RTL930X_L2_PORT_AGE_CTRL,
	.set_ageing_time = otto_l2_930x_set_ageing_time,
	.isr_glb_src = RTL930X_ISR_GLB,
	.isr_port_link_sts_chg = RTL930X_ISR_PORT_LINK_STS_CHG,
	.imr_port_link_sts_chg = RTL930X_IMR_PORT_LINK_STS_CHG,
	.imr_glb = RTL930X_IMR_GLB,
	.n_counters = 2048,
	.n_pie_blocks = 16,
	.pie_rule_id_is_log_counter = true,
	.pie_cls_flower = true,
	.port_ignore = 0x3f,
	.vlan_tables_read = otto_vlan_930x_tables_read,
	.vlan_set_tagged = otto_vlan_930x_set_tagged,
	.vlan_set_untagged = otto_vlan_930x_set_untagged,
	.vlan_profile_get = otto_vlan_930x_profile_get,
	.vlan_profile_dump = otto_vlan_930x_profile_dump,
	.vlan_profile_setup = otto_vlan_930x_profile_setup,
	.vlan_port_aft = RTL930X_VLAN_PORT_AFT,
	.vlan_port_igr_fltr = RTL930X_VLAN_PORT_IGR_FLTR,
	.vlan_fwd_on_inner = otto_vlan_930x_port_forward_on_inner,
	.vlan_qinq_setup = otto_vlan_930x_qinq_setup,
	.vlan_port_qinq_set = otto_vlan_930x_port_qinq_set,
	.vlan_set_egr_filter = otto_vlan_930x_set_egr_filter,
	.stp_get = otto_stp_930x_get,
	.stp_set = otto_stp_930x_set,
	.mac_link_sts = RTL930X_MAC_LINK_STS,
	.mac_force_mode = {
		.force_en_mask = RTL930X_FORCE_EN,
		.fc_force_en_mask = RTL930X_MAC_FORCE_FC_EN,
		.link_up_mask = RTL930X_FORCE_LINK_EN,
		.duplex_mask = RTL930X_DUPLEX_MODE,
		.speed_mask = RTL930X_SPEED_MASK,
		.tx_pause_mask = RTL930X_TX_PAUSE_EN,
		.rx_pause_mask = RTL930X_RX_PAUSE_EN,
		.media_mask = RTL930X_MEDIA_SEL,
	},
	.mac_force_mode_eee_mask = RTL930X_MAC_FORCE_EEE_MASK,
	.mac_force_mode_ctrl = otto_mac_930x_force_mode_ctrl,
	.mac_link_state_source_set = otto_mac_930x_link_state_source_set,
	.mac_port_ctrl = otto_mac_930x_port_ctrl,
	.mac_capabilities = MAC_ASYM_PAUSE | MAC_SYM_PAUSE | MAC_10 | MAC_100 |
			    MAC_1000FD | MAC_2500FD | MAC_5000FD | MAC_10000FD,
	.mac_max_len_reg = otto_mac_930x_max_len_reg,
	.max_frame = RTL930X_MAX_FRAME,
	.mirror_get_config = otto_mirror_930x_get_config,
	.l2_port_new_salrn = otto_l2_930x_port_new_salrn,
	.port_rate_police_add = otto_tc_930x_port_rate_police_add,
	.port_rate_police_del = otto_tc_930x_port_rate_police_del,
	.print_matrix = rtldsa_930x_print_matrix,
	.vlan_port_keep_tag_set = otto_vlan_930x_port_keep_tag_set,
	.vlan_port_pvidmode_set = otto_vlan_930x_port_pvid_mode_set,
	.vlan_port_pvid_set = otto_vlan_930x_port_pvid_set,
	.trk_mbr_ctr = otto_lag_930x_trk_mbr_ctr,
	.rma_bpdu_fld_pmask = RTL930X_RMA_BPDU_FLD_PMSK,
	.mac_set_eee = otto_mac_930x_set_eee,
	.l2_hash_seed = otto_l2_930x_hash_seed,
	.l2_hash_key = otto_l2_930x_hash_key,
	.pie_init = otto_pie_930x_init,
	.pie_rule_write = otto_pie_930x_rule_write,
	.pie_rule_add = otto_pie_930x_rule_add,
	.pie_rule_rm = otto_pie_930x_rule_rm,
	.l2_learning_setup = otto_l2_930x_learning_setup,
	.packet_cntr_read = otto_stats_930x_packet_cntr_read,
	.packet_cntr_clear = otto_stats_930x_packet_cntr_clear,
	.led_init = rtl930x_led_init,
	.l2_enable_bcast_flood = otto_l2_930x_enable_bcast_flood,
	.l2_enable_flood = otto_l2_930x_enable_flood,
	.l2_enable_learning = otto_l2_930x_enable_learning,
	.l2_fast_age = otto_l2_930x_fast_age,
	.l2_read_cam = otto_l2_930x_read_cam,
	.l2_read_entry_using_hash = otto_l2_930x_read_entry_using_hash,
	.l2_read_mcast_pmask = otto_l2_930x_read_mcast_pmask,
	.l2_set_port_new_sa_trap = otto_l2_930x_set_port_new_sa_trap,
	.l2_set_uc_lm_act = otto_l2_930x_set_uc_lm_act,
	.l2_write_cam = otto_l2_930x_write_cam,
	.l2_write_entry_using_hash = otto_l2_930x_write_entry_using_hash,
	.l2_write_mcast_pmask = otto_l2_930x_write_mcast_pmask,
	.set_receive_management_action = rtldsa_930x_set_receive_management_action,
	.qos_queue_sched_set = otto_qos_930x_queue_sched_set,
	.qos_red_set = otto_qos_930x_red_set,
	.qos_queue_drops_update = otto_qos_930x_queue_drops_update,
	.tc_egress_shaper_set = otto_tc_930x_egress_shaper_set,
	.tc_max_burst = U16_MAX - RTL930X_MAX_FRAME,
	.sflow_ctrl = RTL930X_SFLOW_CTRL,
	.storm_init = otto_storm_930x_init,
	.storm_bcast_set = otto_storm_930x_bcast_set,
	.storm_milli_pkts = 1014,
	.storm_max_rate = GENMASK(23, 0),
	.storm_max_burst = U16_MAX,
	.qos_init = otto_qos_930x_init,
	.pri_sel_port_pri = RTL930X_PRI_SEL_PORT_PRI(0),
	.pri_sel_remap_dscp = RTL930X_REMAP_DSCP(0),
	.pri_sel_port_tbl_idx = RTL930X_PORT_TBL_IDX_CTRL(0),
	.trk_ctrl = RTL930X_TRK_CTRL,
	.trk_hash_ctrl = RTL930X_TRK_HASH_CTRL,
	.prepare_lag_fdb = otto_lag_93xx_prepare_fdb,
	.lag_switch_init = otto_lag_93xx_switch_init,
	.lag_set_port_members = otto_lag_93xx_set_port_members,
	.lag_set_distribution_algorithm = otto_lag_93xx_set_distribution_algorithm,
	.lag_set_local_group_id = otto_lag_930x_set_local_group_id,
	.lag_write_data = otto_lag_930x_write_data,
	.lag_fill_data = otto_lag_930x_fill_data,
	.lag_set_local_port2group = otto_lag_930x_set_local_port2group,
	.lag_set_port2group = otto_lag_930x_set_port2group,
	.lag_sync_tables = otto_lag_930x_sync_tables,
	.lag_table = otto_lag_930x_table,
};
