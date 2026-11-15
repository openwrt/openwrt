// SPDX-License-Identifier: GPL-2.0-only

#include <asm/mach-rtl-otto/mach-rtl-otto.h>
#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/regmap.h>

#include "otto_lag.h"
#include "otto_l2.h"
#include "otto_pie.h"
#include "otto_qos.h"
#include "otto_mirror.h"
#include "otto_mac.h"
#include "otto_dsa.h"
#include "otto_stats.h"
#include "otto_tc.h"
#include "otto_vlan.h"
#include "otto_stp.h"

#define RTL931X_TRK_HASH_CTRL			(0xBA70)
#define RTL931X_TRK_CTRL			(0xBA78)

#define RTL931X_RMA_BPDU_FLD_PMSK		(0x8950)

#define RTL931X_VLAN_PORT_AFT			(0x9400)

#define RTL931X_SFLOW_CTRL			(0x8400)

/* IMR_GLB does not exit on RTL931X */
#define RTL931X_IMR_PORT_LINK_STS_CHG		(0x126C)
#define RTL931X_ISR_GLB_SRC			(0x12B4)
#define RTL931X_ISR_PORT_LINK_STS_CHG		(0x12B8)

#define RTL931X_RMA_BPDU_CTRL			(0x881C)

#define RTL931X_RMA_PTP_CTRL			(0x8834)

#define RTL931X_RMA_LLDP_CTRL			(0x8918)

#define RTL931X_RMA_EAPOL_CTRL			(0x8930)
#define RTL931X_TRAP_ARP_GRAT_PORT_ACT		(0x8C04)

#define RTL931X_LED_PORT_NUM_CTRL(p)		(0x0604 + (((p >> 4) << 2)))
#define RTL931X_LED_SET0_0_CTRL			(0x0630)
#define RTL931X_LED_PORT_COPR_SET_SEL_CTRL(p)	(0x0634 + (((p >> 4) << 2)))
#define RTL931X_LED_PORT_FIB_SET_SEL_CTRL(p)	(0x0644 + (((p >> 4) << 2)))
#define RTL931X_LED_PORT_COPR_MASK_CTRL		(0x0654)
#define RTL931X_LED_PORT_FIB_MASK_CTRL		(0x065c)
#define RTL931X_LED_PORT_COMBO_MASK_CTRL	(0x0664)
#define RTL931X_LED_PORT_MASK			GENMASK_ULL(RTL931X_CPU_PORT - 1, 0)

#define RTL931X_LED_GLB_ACTIVE_LOW BIT(21)

#define RTL931X_LED_SETX_0_CTRL(x) (RTL931X_LED_SET0_0_CTRL - (x * 8))
#define RTL931X_LED_SETX_1_CTRL(x) (RTL931X_LED_SETX_0_CTRL(x) - 4)

/* get register for given set and led in the set */
#define RTL931X_LED_SETX_LEDY(x, y) (RTL931X_LED_SETX_0_CTRL(x) - 4 * (y / 2))

/* get shift for given led in any set */
#define RTL931X_LED_SET_LEDX_SHIFT(x) (16 * (x % 2))

#define RTL931X_LED_CLK_SEL_MASK				GENMASK(16, 15)
#define RTL931X_LED_CLK_SEL_800NS				0
#define RTL931X_LED_CLK_SEL_400NS				1
#define RTL931X_LED_CLK_SEL_200NS				2
#define RTL931X_LED_CLK_SEL_100NS				3

static void rtldsa_931x_print_matrix(struct otto_dsa_priv *priv)
{
	int tbl = otto_table_acquire(RTL9310_TBL_PORT_ISO_CTRL);
	u32 v[2];

	for (int i = 0; i < 64; i++) {
		__otto_table_read(tbl, i, &v);
		pr_debug("> %08x %08x\n", v[0], v[1]);
	}
	otto_table_release(tbl);
}

static void rtldsa_931x_set_receive_management_action(struct otto_dsa_priv *priv,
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
		reg = RTL931X_RMA_BPDU_CTRL + (port / 10) * 4;
		shift = (port % 10) * 3;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 2, shift), value << shift);
		break;
	case PTP:
		reg = RTL931X_RMA_PTP_CTRL + port * 4;

		/* udp */
		regmap_write_bits(priv->map, reg, GENMASK(3, 2), value << 2);

		/* eth2 */
		regmap_write_bits(priv->map, reg, GENMASK(1, 0), value);
		break;
	case PTP_UDP:
		reg = RTL931X_RMA_PTP_CTRL + port * 4;
		regmap_write_bits(priv->map, reg, GENMASK(3, 2), value << 2);
		break;
	case PTP_ETH2:
		reg = RTL931X_RMA_PTP_CTRL + port * 4;
		regmap_write_bits(priv->map, reg, GENMASK(1, 0), value);
		break;
	case LLDP:
		reg = RTL931X_RMA_LLDP_CTRL + (port / 10) * 4;
		shift = (port % 10) * 3;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 2, shift), value << shift);
		break;
	case EAPOL:
		reg = RTL931X_RMA_EAPOL_CTRL + (port / 10) * 4;
		shift = (port % 10) * 3;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 2, shift), value << shift);
		break;
	case GRATARP:
		/* The two-bit action field cannot encode FLOODALL (4). */
		if (value > 3)
			return;
		reg = RTL931X_TRAP_ARP_GRAT_PORT_ACT + (port / 16) * 4;
		shift = (port % 16) * 2;
		regmap_write_bits(priv->map, reg, GENMASK(shift + 1, shift), value << shift);
		break;
	}
}

/* Enable traffic between a source port and a destination port matrix */
static void rtl931x_traffic_set(struct otto_dsa_priv *priv, int source, u64 dest_matrix)
{
	u32 buf[2] = { dest_matrix >> (32 - 7), dest_matrix << 7 };

	otto_table_write(RTL9310_TBL_PORT_ISO_CTRL, source, &buf);
}

/* The ternary below only ever selects word 0 or 1, whatever dest is */
static void rtl931x_traffic_enable(struct otto_dsa_priv *priv, int source, int dest)
{
	int tbl = otto_table_acquire(RTL9310_TBL_PORT_ISO_CTRL);
	int idx = (dest + 7) / 32 ? 0 : 1;
	u32 buf[2];

	__otto_table_read(tbl, source, &buf);
	buf[idx] |= BIT((dest + 7) % 32);
	__otto_table_write(tbl, source, &buf);
	otto_table_release(tbl);
}

static void rtl931x_traffic_disable(struct otto_dsa_priv *priv, int source, int dest)
{
	int tbl = otto_table_acquire(RTL9310_TBL_PORT_ISO_CTRL);
	int idx = (dest + 7) / 32 ? 0 : 1;
	u32 buf[2];

	__otto_table_read(tbl, source, &buf);
	buf[idx] &= ~BIT((dest + 7) % 32);
	__otto_table_write(tbl, source, &buf);
	otto_table_release(tbl);
}

static void rtldsa_931x_led_get_forced(const struct device_node *node,
				       const u8 leds_in_set[4],
				       u8 forced_leds_per_port[RTL931X_CPU_PORT])
{
	DECLARE_BITMAP(mask, RTL931X_CPU_PORT);
	unsigned int port;
	char set_str[36];
	u64 pm;

	for (u8 set = 0; set < 4; set++) {
		snprintf(set_str, sizeof(set_str), "realtek,led-set%d-force-port-mask", set);
		if (of_property_read_u64(node, set_str, &pm))
			continue;

		bitmap_from_arr64(mask, &pm, RTL931X_CPU_PORT);

		for_each_set_bit(port, mask, RTL931X_CPU_PORT)
			forced_leds_per_port[port] = leds_in_set[set];
	}
}

static u32 rtl931x_read_debug_reg(struct otto_dsa_priv *priv, u32 reg)
{
	u32 val;

	if (regmap_read(priv->map, reg, &val))
		return 0;
	return val;
}

static void rtldsa_931x_led_init(struct otto_dsa_priv *priv)
{
	u8 forced_leds_per_port[RTL931X_CPU_PORT] = {};
	u64 pm_copper = 0, pm_fiber = 0, pm_combo;
	struct device *dev = priv->dev;
	struct device_node *node;
	u8 leds_in_set[4] = {};
	u32 led_mode = 1;
	u32 clk_freq;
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
			clk_sel = RTL931X_LED_CLK_SEL_100NS;
			break;
		case 5000000:
			clk_sel = RTL931X_LED_CLK_SEL_200NS;
			break;
		case 1250000:
			clk_sel = RTL931X_LED_CLK_SEL_800NS;
			break;
		default:
			dev_warn(dev, "invalid LED clock frequency, falling back to default\n");
			fallthrough;
		case 2500000:
			clk_sel = RTL931X_LED_CLK_SEL_400NS;
			break;
		}

		regmap_write_bits(priv->map, RTL931X_LED_GLB_CTRL, RTL931X_LED_CLK_SEL_MASK,
				  FIELD_PREP(RTL931X_LED_CLK_SEL_MASK, clk_sel));
	}

	for (int set = 0; set < 4; set++) {
		char set_name[16] = {0};
		u32 set_config[4];
		int leds_in_this_set = 0;

		/* Reset LED set configuration */
		regmap_write(priv->map, RTL931X_LED_SETX_0_CTRL(set), 0);
		regmap_write(priv->map, RTL931X_LED_SETX_1_CTRL(set), 0);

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
			regmap_write_bits(priv->map, RTL931X_LED_SETX_LEDY(set, led),
					  GENMASK(15, 0) << RTL931X_LED_SET_LEDX_SHIFT(led),
					  (0xffff & set_config[i]) << RTL931X_LED_SET_LEDX_SHIFT(led));
		}
	}

	rtldsa_931x_led_get_forced(node, leds_in_set, forced_leds_per_port);

	for (int i = 0; i < priv->r->cpu_port; i++) {
		int pos = (i << 1) % 32;
		u32 set;

		regmap_write_bits(priv->map, RTL931X_LED_PORT_FIB_SET_SEL_CTRL(i),
				  GENMASK(1, 0) << pos, 0);
		regmap_write_bits(priv->map, RTL931X_LED_PORT_COPR_SET_SEL_CTRL(i),
				  GENMASK(1, 0) << pos, 0);

		/* Skip port if not present (auto-detect) or not in forced mask */
		if (!priv->ports[i].phy && !priv->ports[i].has_pcs && !(forced_leds_per_port[i]))
			continue;

		if (forced_leds_per_port[i] > 0)
			priv->ports[i].leds_on_this_port = forced_leds_per_port[i];

		/* 0x0 = 1 led, 0x1 = 2 leds, 0x2 = 3 leds, 0x3 = 4 leds per port */
		regmap_write_bits(priv->map, RTL931X_LED_PORT_NUM_CTRL(i), GENMASK(1, 0) << pos,
				  (((u32)priv->ports[i].leds_on_this_port - 1) & 0x3) << pos);

		if (priv->ports[i].phy)
			pm_copper |= BIT_ULL(i);
		else
			pm_fiber |= BIT_ULL(i);

		set = priv->ports[i].led_set;
		regmap_write_bits(priv->map, RTL931X_LED_PORT_COPR_SET_SEL_CTRL(i),
				  GENMASK(1, 0) << pos, (set & 0x3) << pos);
		set = priv->ports[i].led_set_fiber;
		regmap_write_bits(priv->map, RTL931X_LED_PORT_FIB_SET_SEL_CTRL(i),
				  GENMASK(1, 0) << pos, (set & 0x3) << pos);
	}

	/* LED interface: 1 = serial (default), 2 = single-colour scan, 3 = bi-colour scan */
	of_property_read_u32(node, "realtek,led-mode", &led_mode);
	if (led_mode < 1 || led_mode > 3) {
		dev_warn(dev, "invalid realtek,led-mode %u, using serial\n", led_mode);
		led_mode = 1;
	}
	regmap_write_bits(priv->map, RTL931X_LED_GLB_CTRL, GENMASK(1, 0), led_mode);

	if (of_property_read_bool(node, "active-low"))
		regmap_write_bits(priv->map, RTL931X_LED_GLB_CTRL, RTL931X_LED_GLB_ACTIVE_LOW, 0);
	else
		regmap_write_bits(priv->map, RTL931X_LED_GLB_CTRL, RTL931X_LED_GLB_ACTIVE_LOW,
				  RTL931X_LED_GLB_ACTIVE_LOW);

	/* Port type masks, see rtl930x_led_init() */
	pm_combo = pm_copper | pm_fiber;
	of_property_read_u64(node, "realtek,led-copper-port-mask", &pm_copper);
	of_property_read_u64(node, "realtek,led-fiber-port-mask", &pm_fiber);
	of_property_read_u64(node, "realtek,led-combo-port-mask", &pm_combo);
	pm_copper &= RTL931X_LED_PORT_MASK;
	pm_fiber &= RTL931X_LED_PORT_MASK;
	pm_combo &= RTL931X_LED_PORT_MASK;
	regmap_write(priv->map, RTL931X_LED_PORT_COPR_MASK_CTRL, lower_32_bits(pm_copper));
	regmap_write(priv->map, RTL931X_LED_PORT_COPR_MASK_CTRL + 4, upper_32_bits(pm_copper));
	regmap_write(priv->map, RTL931X_LED_PORT_FIB_MASK_CTRL, lower_32_bits(pm_fiber));
	regmap_write(priv->map, RTL931X_LED_PORT_FIB_MASK_CTRL + 4, upper_32_bits(pm_fiber));
	regmap_write(priv->map, RTL931X_LED_PORT_COMBO_MASK_CTRL, lower_32_bits(pm_combo));
	regmap_write(priv->map, RTL931X_LED_PORT_COMBO_MASK_CTRL + 4, upper_32_bits(pm_combo));

	for (int i = 0; i < 32; i++)
		dev_dbg(dev, "%08x: %08x\n", 0xbb000600 + i * 4,
			 rtl931x_read_debug_reg(priv, 0x0600 + i * 4));
}

const struct otto_dsa_cfg otto_dsa_931x_cfg = {
	.switch_ops = &rtldsa_93xx_switch_ops,
	.phylink_mac_ops = &otto_mac_93xx_phylink_ops,
	.stp_init = otto_stp_931x_init,
	.l2_bucket_size = 8,
	.n_mst = 128,
	.num_lag_ids = 16,
	.cpu_port = RTL931X_CPU_PORT,
	.l2_uc_tbl = RTL9310_TBL_L2_UC,
	.l2_cam_tbl = RTL9310_TBL_L2_CAM_UC,
	.stat_port_rst = RTL931X_STAT_PORT_RST,
	.stat_rst = RTL931X_STAT_RST,
	.stat_port_std_mib = 0,  /* Not defined */
	.mib_desc = &otto_stats_931x_mib_desc,
	.drop_desc = &otto_stats_931x_drop_desc,
	.stat_port_table_read = otto_stats_931x_port_table_read,
	.stat_counters_lock = otto_stats_counters_lock_table,
	.stat_counters_unlock = otto_stats_counters_unlock_table,
	.stat_counter_poll_interval = OTTO_STATS_COUNTERS_FAST_POLL_INTERVAL,
	.traffic_enable = rtl931x_traffic_enable,
	.traffic_disable = rtl931x_traffic_disable,
	.traffic_set = rtl931x_traffic_set,
	.l2_ctrl_1 = RTL931X_L2_AGE_CTRL,
	.l2_port_aging_out = RTL931X_L2_PORT_AGE_CTRL,
	.set_ageing_time = otto_l2_931x_set_ageing_time,
	.isr_glb_src = RTL931X_ISR_GLB_SRC,
	.isr_port_link_sts_chg = RTL931X_ISR_PORT_LINK_STS_CHG,
	.imr_port_link_sts_chg = RTL931X_IMR_PORT_LINK_STS_CHG,
	/* imr_glb does not exist on RTL931X */
	.n_counters = 2048,
	.n_pie_blocks = 16,
	.port_ignore = 0x3f,
	.vlan_tables_read = otto_vlan_931x_tables_read,
	.vlan_set_tagged = otto_vlan_931x_set_tagged,
	.vlan_set_untagged = otto_vlan_931x_set_untagged,
	.vlan_profile_get = otto_vlan_931x_profile_get,
	.vlan_profile_dump = otto_vlan_931x_profile_dump,
	.vlan_profile_setup = otto_vlan_931x_profile_setup,
	.vlan_fwd_on_inner = otto_vlan_931x_port_forward_on_inner,
	.vlan_port_aft = RTL931X_VLAN_PORT_AFT,
	.vlan_port_igr_fltr = RTL931X_VLAN_PORT_IGR_FLTR,
	.stp_get = otto_stp_931x_get,
	.stp_set = otto_stp_931x_set,
	.mac_force_mode = {
		.force_en_mask = RTL931X_FORCE_LINK_EN |
				 RTL931X_FORCE_DUPLEX_EN |
				 RTL931X_FORCE_SPEED_EN,
		.fc_force_en_mask = RTL931X_MAC_FORCE_FC_EN,
		.link_up_mask = RTL931X_FORCE_LINK,
		.duplex_mask = RTL931X_DUPLEX_MODE,
		.speed_mask = RTL931X_SPEED_MASK,
		.tx_pause_mask = RTL931X_TX_PAUSE_EN,
		.rx_pause_mask = RTL931X_RX_PAUSE_EN,
	},
	.mac_force_mode_ctrl = otto_mac_931x_force_mode_ctrl,
	.mac_force_mode_eee_mask = RTL931X_MAC_FORCE_EEE_MASK,
	.mac_set_eee = otto_mac_931x_set_eee,
	.mac_link_state_source_set = otto_mac_931x_link_state_source_set,
	.mac_link_sts = RTL931X_MAC_LINK_STS,
	.mac_port_ctrl = otto_mac_931x_port_ctrl,
	.mac_capabilities = MAC_ASYM_PAUSE | MAC_SYM_PAUSE | MAC_10 | MAC_100 |
			    MAC_1000FD | MAC_2500FD | MAC_5000FD | MAC_10000FD,
	.mac_max_len_reg = otto_mac_931x_max_len_reg,
	.max_frame = RTL931X_MAX_FRAME,
	.mirror_get_config = otto_mirror_931x_get_config,
	.l2_port_new_salrn = otto_l2_931x_port_new_salrn,
	.port_rate_police_add = otto_tc_931x_port_rate_police_add,
	.port_rate_police_del = otto_tc_931x_port_rate_police_del,
	.print_matrix = rtldsa_931x_print_matrix,
	.vlan_port_keep_tag_set = otto_vlan_931x_port_keep_tag_set,
	.vlan_port_pvidmode_set = otto_vlan_931x_port_pvid_mode_set,
	.vlan_port_pvid_set = otto_vlan_931x_port_pvid_set,
	.trk_mbr_ctr = otto_lag_931x_trk_mbr_ctr,
	.rma_bpdu_fld_pmask = RTL931X_RMA_BPDU_FLD_PMSK,
	.vlan_set_egr_filter = otto_vlan_931x_set_egr_filter,
	.l2_hash_key = otto_l2_931x_hash_key,
	.l2_hash_seed = otto_l2_931x_hash_seed,
	.pie_init = otto_pie_931x_init,
	.pie_rule_write = otto_pie_931x_rule_write,
	.pie_rule_add = otto_pie_931x_rule_add,
	.pie_rule_rm = otto_pie_931x_rule_rm,
	.l2_learning_setup = otto_l2_931x_learning_setup,
	.led_init = rtldsa_931x_led_init,
	.l2_enable_bcast_flood = otto_l2_931x_enable_bcast_flood,
	.l2_enable_flood = otto_l2_931x_enable_flood,
	.l2_enable_learning = otto_l2_931x_enable_learning,
	.l2_fast_age = otto_l2_931x_fast_age,
	.l2_read_cam = otto_l2_931x_read_cam,
	.l2_read_entry_using_hash = otto_l2_931x_read_entry_using_hash,
	.l2_read_mcast_pmask = otto_l2_931x_read_mcast_pmask,
	.l2_set_port_new_sa_trap = otto_l2_931x_set_port_new_sa_trap,
	.l2_set_uc_lm_act = otto_l2_931x_set_uc_lm_act,
	.l2_write_cam = otto_l2_931x_write_cam,
	.l2_write_entry_using_hash = otto_l2_931x_write_entry_using_hash,
	.l2_write_mcast_pmask = otto_l2_931x_write_mcast_pmask,
	.set_receive_management_action = rtldsa_931x_set_receive_management_action,
	.qos_queue_sched_set = otto_qos_931x_queue_sched_set,
	.qos_queue_drops_update = otto_qos_931x_queue_drops_update,
	.qos_red_set = otto_qos_931x_red_set,
	.tc_egress_shaper_set = otto_tc_931x_egress_shaper_set,
	.tc_max_burst = U16_MAX,
	.sflow_ctrl = RTL931X_SFLOW_CTRL,
	.qos_init = otto_qos_931x_init,
	.trk_ctrl = RTL931X_TRK_CTRL,
	.trk_hash_ctrl = RTL931X_TRK_HASH_CTRL,
	.prepare_lag_fdb = otto_lag_93xx_prepare_fdb,
	.lag_switch_init = otto_lag_93xx_switch_init,
	.lag_set_port_members = otto_lag_93xx_set_port_members,
	.lag_set_distribution_algorithm = otto_lag_93xx_set_distribution_algorithm,
	.lag_set_local_group_id = otto_lag_931x_set_local_group_id,
	.lag_write_data = otto_lag_931x_write_data,
	.lag_fill_data = otto_lag_931x_fill_data,
	.lag_set_local_port2group = otto_lag_931x_set_local_port2group,
	.lag_set_port2group = otto_lag_931x_set_port2group,
	.lag_sync_tables = otto_lag_931x_sync_tables,
	.lag_table = otto_lag_931x_table,
};
