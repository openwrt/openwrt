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
#include "otto_stp.h"

#define RTL930X_VLAN_PORT_AFT			(0x8260)

#define RTL930X_SFLOW_CTRL			(0xBEA0)

#define RTL930X_TRK_HASH_CTRL			(0x9F80)
#define RTL930X_TRK_CTRL			(0x9F88)

#define RTL930X_RMA_BPDU_FLD_PMSK		(0x9F18)

#define RTL930X_IMR_GLB				(0xC628)
#define RTL930X_IMR_PORT_LINK_STS_CHG		(0xC62C)
#define RTL930X_ISR_GLB				(0xC658)
#define RTL930X_ISR_PORT_LINK_STS_CHG		(0xC660)

#define RTL930X_RMA_BPDU_CTRL			(0x9E7C)

#define RTL930X_RMA_PTP_CTRL			(0x9E88)

#define RTL930X_RMA_LLDP_CTRL			(0x9EFC)

#define RTL930X_RMA_EAPOL_CTRL			(0x9F08)
#define RTL930X_SPCL_TRAP_PORT_CTRL		(0xA1A0)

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

const struct otto_dsa_cfg otto_dsa_930x_cfg = {
	.switch_ops = &rtldsa_93xx_switch_ops,
	.phylink_mac_ops = &otto_mac_93xx_phylink_ops,
	.l2_bucket_size = 8,
	.num_lag_ids = 16,
	.cpu_port = RTL930X_CPU_PORT,
	.l2_uc_tbl = RTL9300_TBL_L2_UC,
	.l2_cam_tbl = RTL9300_TBL_L2_CAM_UC,
	.l2_cam_nexthop = true,
	.traffic_enable = rtl930x_traffic_enable,
	.traffic_disable = rtl930x_traffic_disable,
	.traffic_set = rtl930x_traffic_set,
	.l2_ctrl_1 = RTL930X_L2_AGE_CTRL,
	.l2_port_aging_out = RTL930X_L2_PORT_AGE_CTRL,
	.l2_port_action_bits = 3,
	.l2_port_new_sa_fwd = RTL930X_L2_PORT_NEW_SA_FWD,
	.l2_port_mv_act = RTL930X_L2_PORT_MV_ACT,
	.set_ageing_time = otto_l2_930x_set_ageing_time,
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
	.led = &otto_led_930x_cfg,
	.mirror = &otto_mirror_930x_cfg,
	.pie = &otto_pie_930x_cfg,
	.qos = &otto_qos_930x_cfg,
	.stats = &otto_stats_930x_cfg,
	.storm = &otto_storm_930x_cfg,
	.stp = &otto_stp_930x_cfg,
	.l2_port_new_salrn = otto_l2_930x_port_new_salrn,
	.port_rate_police_add = otto_tc_930x_port_rate_police_add,
	.port_rate_police_del = otto_tc_930x_port_rate_police_del,
	.print_matrix = rtldsa_930x_print_matrix,
	.vlan_port_keep_tag_set = otto_vlan_930x_port_keep_tag_set,
	.vlan_port_tag_ctrl = RTL930X_VLAN_PORT_TAG_STS_CTRL_BASE,
	.vlan_port_tag_keep = RTL930X_VLAN_PORT_TAG_KEEP,
	.vlan_port_pvid_set = otto_vlan_930x_port_pvid_set,
	.trk_mbr_ctr = otto_lag_930x_trk_mbr_ctr,
	.rma_bpdu_fld_pmask = RTL930X_RMA_BPDU_FLD_PMSK,
	.mac_set_eee = otto_mac_930x_set_eee,
	.l2_hash_seed = otto_l2_930x_hash_seed,
	.l2_hash_key = otto_l2_930x_hash_key,
	.l2_learning_setup = otto_l2_930x_learning_setup,
	.l2_enable_bcast_flood = otto_l2_930x_enable_bcast_flood,
	.l2_enable_flood = otto_l2_930x_enable_flood,
	.l2_enable_learning = otto_l2_930x_enable_learning,
	.l2_fast_age = otto_l2_930x_fast_age,
	.l2_read_cam = otto_l2_930x_read_cam,
	.l2_read_entry_using_hash = otto_l2_930x_read_entry_using_hash,
	.l2_read_mcast_pmask = otto_l2_930x_read_mcast_pmask,
	.l2_set_uc_lm_act = otto_l2_930x_set_uc_lm_act,
	.l2_write_cam = otto_l2_930x_write_cam,
	.l2_write_entry_using_hash = otto_l2_930x_write_entry_using_hash,
	.l2_write_mcast_pmask = otto_l2_930x_write_mcast_pmask,
	.set_receive_management_action = rtldsa_930x_set_receive_management_action,
	.tc_egress_shaper_set = otto_tc_930x_egress_shaper_set,
	.tc_max_burst = U16_MAX - RTL930X_MAX_FRAME,
	.sflow_ctrl = RTL930X_SFLOW_CTRL,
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
