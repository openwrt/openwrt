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

const struct otto_dsa_cfg otto_dsa_931x_cfg = {
	.switch_ops = &rtldsa_93xx_switch_ops,
	.phylink_mac_ops = &otto_mac_93xx_phylink_ops,
	.l2_bucket_size = 8,
	.num_lag_ids = 16,
	.cpu_port = RTL931X_CPU_PORT,
	.l2_uc_tbl = RTL9310_TBL_L2_UC,
	.l2_cam_tbl = RTL9310_TBL_L2_CAM_UC,
	.traffic_enable = rtl931x_traffic_enable,
	.traffic_disable = rtl931x_traffic_disable,
	.traffic_set = rtl931x_traffic_set,
	.l2_ctrl_1 = RTL931X_L2_AGE_CTRL,
	.l2_port_aging_out = RTL931X_L2_PORT_AGE_CTRL,
	.l2_port_action_bits = 3,
	.l2_port_new_sa_fwd = RTL931X_L2_PORT_NEW_SA_FWD,
	.l2_port_mv_act = RTL931X_L2_PORT_MV_ACT,
	.set_ageing_time = otto_l2_931x_set_ageing_time,
	.isr_glb_src = RTL931X_ISR_GLB_SRC,
	.isr_port_link_sts_chg = RTL931X_ISR_PORT_LINK_STS_CHG,
	.imr_port_link_sts_chg = RTL931X_IMR_PORT_LINK_STS_CHG,
	/* imr_glb does not exist on RTL931X */
	.port_ignore = 0x3f,
	.vlan_tables_read = otto_vlan_931x_tables_read,
	.vlan_set_tagged = otto_vlan_931x_set_tagged,
	.vlan_set_untagged = otto_vlan_931x_set_untagged,
	.vlan_profile_dump = otto_vlan_931x_profile_dump,
	.vlan_profile_setup = otto_vlan_931x_profile_setup,
	.vlan_fwd_on_inner = otto_vlan_931x_port_forward_on_inner,
	.vlan_port_aft = RTL931X_VLAN_PORT_AFT,
	.vlan_port_igr_fltr = RTL931X_VLAN_PORT_IGR_FLTR,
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
	.led = &otto_led_931x_cfg,
	.mirror = &otto_mirror_931x_cfg,
	.pie = &otto_pie_931x_cfg,
	.qos = &otto_qos_931x_cfg,
	.stats = &otto_stats_931x_cfg,
	.stp = &otto_stp_931x_cfg,
	.l2_port_new_salrn = otto_l2_931x_port_new_salrn,
	.port_rate_police_add = otto_tc_931x_port_rate_police_add,
	.port_rate_police_del = otto_tc_931x_port_rate_police_del,
	.print_matrix = rtldsa_931x_print_matrix,
	.vlan_port_keep_tag_set = otto_vlan_931x_port_keep_tag_set,
	.vlan_port_tag_ctrl = RTL931X_VLAN_PORT_TAG_CTRL_BASE,
	.vlan_port_tag_keep = RTL931X_VLAN_PORT_TAG_KEEP,
	.vlan_port_pvid_set = otto_vlan_931x_port_pvid_set,
	.trk_mbr_ctr = otto_lag_931x_trk_mbr_ctr,
	.rma_bpdu_fld_pmask = RTL931X_RMA_BPDU_FLD_PMSK,
	.vlan_set_egr_filter = otto_vlan_931x_set_egr_filter,
	.l2_hash_key = otto_l2_931x_hash_key,
	.l2_hash_seed = otto_l2_931x_hash_seed,
	.l2_learning_setup = otto_l2_931x_learning_setup,
	.l2_enable_bcast_flood = otto_l2_931x_enable_bcast_flood,
	.l2_enable_flood = otto_l2_931x_enable_flood,
	.l2_enable_learning = otto_l2_931x_enable_learning,
	.l2_fast_age = otto_l2_931x_fast_age,
	.l2_read_cam = otto_l2_931x_read_cam,
	.l2_read_entry_using_hash = otto_l2_931x_read_entry_using_hash,
	.l2_read_mcast_pmask = otto_l2_931x_read_mcast_pmask,
	.l2_set_uc_lm_act = otto_l2_931x_set_uc_lm_act,
	.l2_write_cam = otto_l2_931x_write_cam,
	.l2_write_entry_using_hash = otto_l2_931x_write_entry_using_hash,
	.l2_write_mcast_pmask = otto_l2_931x_write_mcast_pmask,
	.set_receive_management_action = rtldsa_931x_set_receive_management_action,
	.tc_egress_shaper_set = otto_tc_931x_egress_shaper_set,
	.tc_max_burst = U16_MAX,
	.sflow_ctrl = RTL931X_SFLOW_CTRL,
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
