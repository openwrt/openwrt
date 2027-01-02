// SPDX-License-Identifier: GPL-2.0-or-later

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/mdio.h>
#include <linux/phy/phy-common-props.h>

#include "pcs-rtl-otto.h"

#define RTPCS_930X_RXCAL_START_MS		200
#define RTPCS_930X_CPU_PORT			28
#define RTPCS_930X_SERDES_CNT			12

static int rtpcs_sds_apply_config(struct rtpcs_serdes *sds,
				  const struct rtpcs_sds_config *config, size_t count)
{
	int ret;

	for (size_t i = 0; i < count; i++) {
		ret = rtpcs_sds_write(sds, config[i].page, config[i].reg, config[i].data);
		if (ret)
			return ret;
	}
	return 0;
}

/* RTL930X */

/* This mapping is not coherent so it cannot be expressed arithmetically */
static const struct reg_field rtpcs_930x_swcore_mode_fields[RTPCS_930X_SERDES_CNT] = {
	[0]  = REG_FIELD(RTPCS_930X_SDS_MODE_SEL_0,  0,  4),
	[1]  = REG_FIELD(RTPCS_930X_SDS_MODE_SEL_0,  6, 10),
	[2]  = REG_FIELD(RTPCS_930X_SDS_MODE_SEL_0, 12, 16),
	[3]  = REG_FIELD(RTPCS_930X_SDS_MODE_SEL_0, 18, 22),
	[4]  = REG_FIELD(RTPCS_930X_SDS_MODE_SEL_1,  0,  4),
	[5]  = REG_FIELD(RTPCS_930X_SDS_MODE_SEL_1,  6, 10),
	[6]  = REG_FIELD(RTPCS_930X_SDS_MODE_SEL_1, 12, 16),
	[7]  = REG_FIELD(RTPCS_930X_SDS_MODE_SEL_1, 18, 22),
	[8]  = REG_FIELD(RTPCS_930X_SDS_MODE_SEL_2,  0,  4),
	[9]  = REG_FIELD(RTPCS_930X_SDS_MODE_SEL_2,  6, 10),
	[10] = REG_FIELD(RTPCS_930X_SDS_MODE_SEL_3,  0,  4),
	[11] = REG_FIELD(RTPCS_930X_SDS_MODE_SEL_3,  6, 10),
};

static const struct reg_field rtpcs_930x_usxgmii_submode_fields[] = {
	[0] = REG_FIELD(RTPCS_930X_SDS_SUBMODE_CTRL_0,  0,  4),
	[1] = REG_FIELD(RTPCS_930X_SDS_SUBMODE_CTRL_0,  5,  9),
	[2] = REG_FIELD(RTPCS_930X_SDS_SUBMODE_CTRL_1,  0,  4),
	[3] = REG_FIELD(RTPCS_930X_SDS_SUBMODE_CTRL_1,  5,  9),
	[4] = REG_FIELD(RTPCS_930X_SDS_SUBMODE_CTRL_1, 10, 14),
	[5] = REG_FIELD(RTPCS_930X_SDS_SUBMODE_CTRL_1, 15, 19),
	[6] = REG_FIELD(RTPCS_930X_SDS_SUBMODE_CTRL_1, 20, 24),
	[7] = REG_FIELD(RTPCS_930X_SDS_SUBMODE_CTRL_1, 25, 29),
};

static const struct rtpcs_sds_tx_config rtpcs_930x_sds_tx_config_1g = {
	.pre_amp = 0x1, .main_amp = 0x9, .post_amp = 0x1, .impedance = 0x8
};

static const struct rtpcs_sds_tx_config rtpcs_930x_sds_tx_config_2g5 = {
	.main_amp = 0x9, .post_amp = 0x8, .impedance = 0x8
};

static const struct rtpcs_sds_tx_config rtpcs_930x_sds_tx_config_10g = {
	.main_amp = 0x10, .impedance = 0x8
};

/*
 * PHY-attached 10G-class links (XSGMII, USXGMII): weaker than the fiber/DAC
 * value above since the far-end PHY equalizes on its own. main_amp reuses
 * the 1G/2.5G fiber override's value, also the vendor SDK's genuine-fiber
 * (non-DAC) 10G value; a non-adaptive receiver needing no more than this
 * should be a safe upper bound for a PHY that equalizes on top.
 */
static const struct rtpcs_sds_tx_config rtpcs_930x_sds_tx_config_phy = {
	.main_amp = 0x9, .impedance = 0x8
};

/*
 * RTL930X needs a special mapping from logic SerDes ID to physical SerDes ID,
 * which takes the page into account. This applies to most of read/write calls.
 */
static int rtpcs_930x_sds_get_phys_sds_id(int sds_id, int page)
{
	if (sds_id == 3 && page < PAGE_TGR_STD_0)
		return 10;

	return sds_id;
}

static int rtpcs_930x_sds_get_xsgmii_link(struct rtpcs_serdes *sds)
{
	int phys_sds_id, val, i;

	if (sds->id != 2 && sds->id != 3)
		return -EOPNOTSUPP;

	phys_sds_id = rtpcs_930x_sds_get_phys_sds_id(sds->id, PAGE_SDS_EXT);
	for (i = 0; i < 2; i++) {
		val = __rtpcs_sds_read_raw(sds->ctrl, phys_sds_id + i,
					   PAGE_SDS_EXT, SDS_EXT_REG29, 15, 0);
		if (val < 0)
			return val;
		if ((val & RTL93XX_XSG_LINK_STS) != RTL93XX_XSG_LINK_STS)
			return 0;
	}

	return 1;
}

static int rtpcs_930x_sds_op_read(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
				  int bithigh, int bitlow)
{
	int sds_id = rtpcs_930x_sds_get_phys_sds_id(sds->id, page);

	return __rtpcs_sds_read_raw(sds->ctrl, sds_id, page, regnum, bithigh, bitlow);
}

static int rtpcs_930x_sds_op_write(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
				   int bithigh, int bitlow, u16 value)
{
	int sds_id = rtpcs_930x_sds_get_phys_sds_id(sds->id, page);

	return __rtpcs_sds_write_raw(sds->ctrl, sds_id, page, regnum, bithigh, bitlow, value);
}

static int rtpcs_930x_sds_op_write_mask(struct rtpcs_serdes *sds, enum rtpcs_page page,
					int regnum, u16 mask, u16 value)
{
	int sds_id = rtpcs_930x_sds_get_phys_sds_id(sds->id, page);

	return __rtpcs_sds_write_mask(sds->ctrl, sds_id, page, regnum, mask, value);
}

static int rtpcs_930x_sds_op_xsg_write_mask(struct rtpcs_serdes *sds, enum rtpcs_page page,
					    int regnum, u16 mask, u16 value)
{
	int phys_sds_id, ret;

	if ((sds->id != 2 && sds->id != 3) || page >= PAGE_TGR_STD_0)
		return -ENOTSUPP;

	phys_sds_id = rtpcs_930x_sds_get_phys_sds_id(sds->id, page);
	ret = __rtpcs_sds_write_mask(sds->ctrl, phys_sds_id, page, regnum, mask, value);
	if (ret)
		return ret;

	return __rtpcs_sds_write_mask(sds->ctrl, phys_sds_id + 1, page, regnum, mask, value);
}

static void rtpcs_930x_sds_rx_reset(struct rtpcs_serdes *sds,
				    enum rtpcs_sds_mode hw_mode)
{
	enum rtpcs_page page;

	switch (hw_mode) {
	case RTPCS_SDS_MODE_1000BASEX:
	case RTPCS_SDS_MODE_XSGMII:
	case RTPCS_SDS_MODE_USXGMII:
	case RTPCS_SDS_MODE_10GBASER:
		break;
	default:
		return;
	}

	page = rtpcs_93xx_sds_get_cmu_page(hw_mode);

	rtpcs_sds_write_mask(sds, page, ANA_RATE_REG21, RTL930X_RX_EN_SELF,
			     RTL930X_RX_EN_SELF);
	usleep_range(5000, 6000);
	rtpcs_sds_write_mask(sds, page, ANA_RATE_REG21, RTL930X_RX_EN_SELF, 0);
}

static int rtpcs_930x_sds_get_pll_select(struct rtpcs_serdes *sds, enum rtpcs_sds_pll_type *pll)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	u16 value_mask;
	int pll_sel;

	value_mask = (sds == even_sds) ? RTL93XX_FRC_LC_MODE_VAL_EVEN :
					 RTL93XX_FRC_LC_MODE_VAL_ODD;
	pll_sel = rtpcs_sds_read(even_sds, PAGE_ANA_MISC, ANA_MISC_REG18);
	if (pll_sel < 0)
		return pll_sel;

	*pll = (enum rtpcs_sds_pll_type)!!(pll_sel & value_mask);
	return 0;
}

static int rtpcs_930x_sds_set_pll_select(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode,
					 enum rtpcs_sds_pll_type pll)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	u16 force_mask, value_mask, val;

	force_mask = (sds == even_sds) ? RTL93XX_FRC_LC_MODE_EVEN :
					 RTL93XX_FRC_LC_MODE_ODD;
	value_mask = (sds == even_sds) ? RTL93XX_FRC_LC_MODE_VAL_EVEN :
					 RTL93XX_FRC_LC_MODE_VAL_ODD;
	val = force_mask;
	if (pll == RTPCS_SDS_PLL_TYPE_LC)
		val |= value_mask;

	return rtpcs_sds_write_mask(even_sds, PAGE_ANA_MISC, ANA_MISC_REG18,
				    force_mask | value_mask, val);
}

static int rtpcs_930x_sds_reset_cmu(struct rtpcs_serdes *sds, enum rtpcs_sds_pll_type pll)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	u16 enable_mask = (pll == RTPCS_SDS_PLL_TYPE_LC) ?
			  RTL930X_FRC_CMU_EN_LC_VAL : RTL930X_FRC_CMU_EN_RING_VAL;
	u16 force_mask = (pll == RTPCS_SDS_PLL_TYPE_LC) ?
			 RTL930X_FRC_CMU_EN_LC_ON : RTL930X_FRC_CMU_EN_RING_ON;
	const u16 reset_sequence[] = {
		force_mask | enable_mask,
		force_mask,
		force_mask | enable_mask,
		enable_mask,
	};
	int i, ret;

	/* Toggle the selected CMU after changing the PLL speed. */
	for (i = 0; i < ARRAY_SIZE(reset_sequence); i++) {
		ret = rtpcs_sds_write_mask(even_sds, PAGE_ANA_COM, ANA_COM_REG11,
					   force_mask | enable_mask, reset_sequence[i]);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int rtpcs_930x_sds_wait_clock_ready(struct rtpcs_serdes *sds)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	int i, ready, ret, ready_cnt = 0;
	u16 clk_ready_mask;

	/*
	 * While reconfiguring a SerDes it might take some time until its clock is in sync with
	 * the PLL. During that timespan the ready signal might toggle randomly. According to
	 * GPL sources it is enough to verify that 3 consecutive clock ready checks say "ok".
	 */

	clk_ready_mask = (sds == even_sds) ? RTL930X_CLK_READY_EVEN_LANE :
					     RTL930X_CLK_READY_ODD_LANE;
	for (i = 0; i < 20; i++) {
		usleep_range(10000, 15000);

		ret = rtpcs_sds_write_mask(even_sds, PAGE_WDIG, WDIG_REG02,
					   RTL93XX_DBGO_SEL_0, RTL93XX_DBGO_SEL_0_RX_STATUS);
		if (ret)
			return ret;

		ready = rtpcs_sds_read(even_sds, PAGE_WDIG, WDIG_REG20);
		if (ready < 0)
			return ready;

		ready_cnt = (ready & clk_ready_mask) ? ready_cnt + 1 : 0;
		if (ready_cnt >= 3)
			return 0;
	}

	return -EBUSY;
}

static void rtpcs_930x_sds_reset_state_machine(struct rtpcs_serdes *sds)
{
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG02, RTL93XX_SM_RESET,
			     RTL93XX_SM_RESET);
	usleep_range(10000, 20000);
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG02, RTL93XX_SM_RESET, 0);
	usleep_range(10000, 20000);
}

static int rtpcs_930x_sds_init_state_machine(struct rtpcs_serdes *sds,
					     enum rtpcs_sds_mode hw_mode)
{
	int link, loopback, cnt = 20, ret;

	if (hw_mode != RTPCS_SDS_MODE_10GBASER)
		return 0;
	/*
	 * After a SerDes mode change it takes some time until the frontend state machine
	 * works properly for 10G. To verify operation readyness run a connection check via
	 * loopback.
	 */
	ret = rtpcs_sds_read(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG01);
	if (ret < 0)
		return ret;

	loopback = ret & RTL93XX_AFE_LPK;
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG01, RTL93XX_AFE_LPK,
			     RTL93XX_AFE_LPK);

	ret = -EBUSY;
	while (cnt-- && ret) {
		rtpcs_930x_sds_reset_state_machine(sds);

		link = rtpcs_93xx_sds_10gr_link_status(sds, NULL);
		if (link < 0) {
			ret = link;
			break;
		}
		if (link)
			ret = 0;
	}

	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG01, RTL93XX_AFE_LPK, loopback);
	rtpcs_930x_sds_reset_state_machine(sds);
	return ret;
}

static int rtpcs_930x_sds_set_mode(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode,
				   enum rtpcs_sds_usxgmii_submode submode)
{
	int ret;

	switch (hw_mode) {
	case RTPCS_SDS_MODE_SGMII:
	case RTPCS_SDS_MODE_100BASEX:
	case RTPCS_SDS_MODE_1000BASEX:
	case RTPCS_SDS_MODE_2500BASEX:
	case RTPCS_SDS_MODE_10GBASER:
		ret = rtpcs_93xx_sds_set_mode_override(sds, hw_mode);
		break;

	default:
		ret = rtpcs_93xx_sds_set_swcore_mode(sds, hw_mode, submode);
		break;
	}
	if (ret)
		return ret;

	if (sds->type == RTPCS_SDS_TYPE_10G && hw_mode != RTPCS_SDS_MODE_OFF &&
	    rtpcs_930x_sds_wait_clock_ready(sds))
		dev_err(sds->ctrl->dev, "SerDes %d could not sync clock\n", sds->id);

	if (rtpcs_930x_sds_init_state_machine(sds, hw_mode))
		dev_err(sds->ctrl->dev, "SerDes %d could not reset state machine\n", sds->id);

	return 0;
}

static int rtpcs_930x_sds_deactivate(struct rtpcs_serdes *sds)
{
	int ret;

	/* Power down the SerDes core analog block. */
	ret = rtpcs_93xx_sds_set_analog_power_down(sds, true);
	if (ret)
		return ret;

	ret = rtpcs_93xx_sds_set_swcore_mode(sds, RTPCS_SDS_MODE_OFF, RTPCS_SDS_USXGMII_SM_NONE);
	if (ret)
		return ret;

	/* Power down the 1G PHY block. */
	ret = rtpcs_sds_write_mask(sds, PAGE_FIB, MII_BMCR, BMCR_PDOWN, BMCR_PDOWN);
	if (ret)
		return ret;

	/* Power down the 10G PHY block. */
	return rtpcs_sds_write_mask(sds, PAGE_TGR_STD_0, MII_BMCR, BMCR_PDOWN, BMCR_PDOWN);
}

static int rtpcs_930x_sds_activate(struct rtpcs_serdes *sds)
{
	int ret;

	/* Power up the SerDes core analog block and reset its RX path. */
	ret = rtpcs_93xx_sds_set_analog_power_down(sds, false);
	if (ret)
		return ret;

	rtpcs_930x_sds_rx_reset(sds, sds->hw_mode);

	/* Release any inherited BER-notify override. */
	ret = rtpcs_sds_write_mask(sds, PAGE_ANA_MISC, ANA_MISC_REG02,
				   RTL930X_FRC_BER_NOTIFY_ON, 0);
	if (ret)
		return ret;

	/* Power up the 1G PHY block. */
	ret = rtpcs_sds_write_mask(sds, PAGE_FIB, MII_BMCR, BMCR_PDOWN, 0);
	if (ret)
		return ret;

	/* Power up the 10G PHY block. */
	return rtpcs_sds_write_mask(sds, PAGE_TGR_STD_0, MII_BMCR, BMCR_PDOWN, 0);
}

static int rtpcs_930x_sds_tx_config(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode,
				    const struct rtpcs_sds_tx_config *tx_conf)
{
	enum rtpcs_page page;
	u16 mask, val;
	int ret;

	ret = rtpcs_93xx_sds_get_cmu_page(hw_mode);
	if (ret < 0)
		return ret;

	/* TX config happens on extended CMU page */
	page = ret + 1;

	ret = rtpcs_sds_write_mask(sds, page, ANA_RATE_EXT_REG24, RTL930X_TX_IMPEDANCE,
				   FIELD_PREP(RTL930X_TX_IMPEDANCE, tx_conf->impedance));

	if (!ret)
		ret = rtpcs_sds_write_mask(sds, page, ANA_RATE_EXT_REG01, RTL930X_TX_PRE_AMP,
					   FIELD_PREP(RTL930X_TX_PRE_AMP, tx_conf->pre_amp));
	if (!ret)
		ret = rtpcs_sds_write_mask(sds, page, ANA_RATE_EXT_REG06, RTL930X_TX_POST_AMP,
					   FIELD_PREP(RTL930X_TX_POST_AMP, tx_conf->post_amp));

	if (ret)
		return ret;

	mask = RTL930X_TX_MAIN_AMP | RTL930X_TX_PRE_AMP_EN | RTL930X_TX_POST_AMP_EN;
	val = FIELD_PREP(RTL930X_TX_MAIN_AMP, tx_conf->main_amp) |
	      (tx_conf->pre_amp ? RTL930X_TX_PRE_AMP_EN : 0) |
	      (tx_conf->post_amp ? RTL930X_TX_POST_AMP_EN : 0);
	return rtpcs_sds_write_mask(sds, page, ANA_RATE_EXT_REG07, mask, val);
}

static int rtpcs_930x_sds_rxeq_set_debug(struct rtpcs_serdes *sds, unsigned int debug_sel)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	int ret;

	ret = rtpcs_sds_write_mask(even_sds, PAGE_WDIG, WDIG_REG02, RTL93XX_DBGO_SEL_0,
				   (sds == even_sds) ? RTL930X_DBGO_SEL_0_RXEQ_EVEN_LANE
						     : RTL930X_DBGO_SEL_0_RXEQ_ODD_LANE);
	if (ret < 0)
		return ret;

	ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG21, RTL930X_RX_EN_TEST,
				   RTL930X_RX_EN_TEST);
	if (ret < 0)
		return ret;

	return rtpcs_sds_write_mask(sds, PAGE_ANA_COM, ANA_COM_REG06,
				    RTL930X_RX_DEBUG_SEL,
				    FIELD_PREP(RTL930X_RX_DEBUG_SEL, debug_sel));
}

static int rtpcs_930x_sds_rxeq_dcvs_set_adapt(struct rtpcs_serdes *sds, unsigned int dcvs_id,
					      bool enable)
{
	u8 reg[6] = { 0x1e, 0x1e, 0x1e, 0x1e, 0x01, 0x02 };
	u8 bit[6] = { 14, 13, 12, 11, 15, 11 };

	if (dcvs_id > 5)
		return -EINVAL;

	return rtpcs_sds_write_bits(sds, PAGE_ANA_10G, reg[dcvs_id], bit[dcvs_id],
				    bit[dcvs_id], enable ? 0x0 : 0x1);
}

static int rtpcs_930x_sds_rxeq_dcvs_set_coef(struct rtpcs_serdes *sds, unsigned int dcvs_id,
					     int dcvs_coef)
{
	u8 reg[6] = { 0x1c, 0x1d, 0x1d, 0x1d, 0x02, 0x11 };
	u8 lbit[6] = { 0, 11, 6, 1, 6, 0 };
	if (dcvs_id > 5)
		return -EINVAL;

	return rtpcs_sds_write_bits(sds, PAGE_ANA_10G, reg[dcvs_id], lbit[dcvs_id] + 4,
				    lbit[dcvs_id], rtpcs_sign_mag_encode(dcvs_coef, 4));
}

static int rtpcs_930x_sds_rxeq_leq_set_adapt(struct rtpcs_serdes *sds, bool enable)
{
	int ret;

	ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG24,
				   RTL930X_RXEQ_LEQ_MANUAL_EN,
				   enable ? 0 : RTL930X_RXEQ_LEQ_MANUAL_EN);
	if (!ret && enable)
		msleep(100);

	return ret;
}

static int rtpcs_930x_sds_rxeq_leq_set_coef(struct rtpcs_serdes *sds, unsigned int leq_gray,
					    unsigned int offset)
{
	int ret;

	ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG23,
				   RTL930X_RXEQ_LEQ_OFFSET,
				   FIELD_PREP(RTL930X_RXEQ_LEQ_OFFSET, offset));
	if (ret < 0)
		return ret;

	return rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG22,
				    RTL930X_RXEQ_LEQ_INIT_GRAY,
				    FIELD_PREP(RTL930X_RXEQ_LEQ_INIT_GRAY, leq_gray));
}

static int rtpcs_930x_sds_rxeq_leq_get_coef(struct rtpcs_serdes *sds)
{
	int bin, gray, manual, ret;

	ret = rtpcs_930x_sds_rxeq_set_debug(sds, RTL930X_RX_DEBUG_SEL_LEQ);
	if (ret < 0)
		return ret;
	usleep_range(1000, 2000);

	ret = rtpcs_sds_read(sds, PAGE_WDIG, WDIG_REG20);
	if (ret < 0)
		return ret;

	gray = FIELD_GET(RTL93XX_RXEQ_COEF_LEQ_GRAY, ret);
	bin = rtpcs_gray_to_binary(gray);

	ret = rtpcs_sds_read(sds, PAGE_ANA_10G, ANA_RATE_REG24);
	if (ret < 0)
		return ret;

	manual = FIELD_GET(RTL930X_RXEQ_LEQ_MANUAL_EN, ret);

	dev_dbg(sds->ctrl->dev, "SerDes %u: LEQ gray: %d, LEQ bin: %d, LEQ manual: %u\n",
		sds->id, gray, bin, manual);
	return bin;
}

static int rtpcs_930x_sds_rxeq_vth_set_adapt(struct rtpcs_serdes *sds, bool enable)
{
	return rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG15, RTL930X_LOAD_IN_INIT_VTH,
				    enable ? 0 : RTL930X_LOAD_IN_INIT_VTH);
}

static int rtpcs_930x_sds_rxeq_vth_set_value(struct rtpcs_serdes *sds, unsigned int vth_p,
					     unsigned int vth_n)
{
	u16 val;

	val = FIELD_PREP(RTL930X_VTHP_INIT, vth_p) | FIELD_PREP(RTL930X_VTHN_INIT, vth_n);

	return rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG19,
				    RTL930X_VTHP_INIT | RTL930X_VTHN_INIT, val);
}

static int rtpcs_930x_sds_rxeq_vth_get(struct rtpcs_serdes *sds, unsigned int *vth_p,
				       unsigned int *vth_n)
{
	int manual, ret, val;

	ret = rtpcs_930x_sds_rxeq_set_debug(sds, RTL930X_RX_DEBUG_SEL_COEF);
	if (ret < 0)
		return ret;

	ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G_EXT, ANA_RATE_EXT_REG12,
				   RTL930X_RX_COEF_SEL,
				   FIELD_PREP(RTL930X_RX_COEF_SEL, RTL930X_RX_COEF_SEL_VTH));
	if (ret < 0)
		return ret;
	usleep_range(1000, 2000);

	val = rtpcs_sds_read(sds, PAGE_WDIG, WDIG_REG20);
	if (val < 0)
		return val;

	*vth_p = FIELD_GET(RTL930X_RXEQ_COEF_VTHP, val);
	*vth_n = FIELD_GET(RTL930X_RXEQ_COEF_VTHN, val);

	val = rtpcs_sds_read(sds, PAGE_ANA_10G, ANA_RATE_REG15);
	if (val < 0)
		return val;

	manual = FIELD_GET(RTL930X_LOAD_IN_INIT_VTH, val);

	dev_dbg(sds->ctrl->dev, "SerDes %u: vth_p = %d, vth_n = %d, manual = %d\n",
		sds->id, *vth_p, *vth_n, manual);
	return 0;
}

static int rtpcs_930x_sds_rxeq_tap_set_adapt(struct rtpcs_serdes *sds, unsigned int tap_id,
					     bool enable)
{
	if (tap_id > 4)
		return -EINVAL;

	return rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG15,
				    RTL930X_LOAD_IN_INIT_TAP(tap_id),
				    enable ? 0 : RTL930X_LOAD_IN_INIT_TAP(tap_id));
}

static int rtpcs_930x_sds_rxeq_tap_set_value(struct rtpcs_serdes *sds, unsigned int tap_id,
					     int tap_even, int tap_odd)
{
	int ret = 0;

	if (tap_id > 4)
		return -EINVAL;

	switch (tap_id) {
	case 0:
		ret = rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x03, 5, 0,
					   rtpcs_sign_mag_encode(tap_even, 5));
		break;
	case 1:
		ret = rtpcs_sds_write_bits(sds, PAGE_ANA_COM, 0x07, 6, 5,
					   (tap_even < 0) << 1 | (tap_odd < 0));
		if (!ret)
			ret = rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x09, 11, 6,
						   abs(tap_even) & GENMASK(4, 0));
		if (!ret)
			ret = rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, ANA_RATE_EXT_REG18, 5, 0,
						   abs(tap_odd) & GENMASK(4, 0));
		break;
	case 2:
		ret = rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x09, 5, 0,
					   rtpcs_sign_mag_encode(tap_even, 5));
		if (!ret)
			ret = rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x0a, 11, 6,
						   rtpcs_sign_mag_encode(tap_odd, 5));
		break;
	case 3:
		ret = rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x0a, 5, 0,
					   rtpcs_sign_mag_encode(tap_even, 5));
		if (!ret)
			ret = rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x06, 5, 0,
						   rtpcs_sign_mag_encode(tap_odd, 5));
		break;
	case 4:
		ret = rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x01, 5, 0,
					   rtpcs_sign_mag_encode(tap_even, 5));
		if (!ret)
			ret = rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x06, 11, 6,
						   rtpcs_sign_mag_encode(tap_odd, 5));
		break;
	default:
		break;
	}

	return ret;
}

static int rtpcs_930x_sds_rxeq_tap_get(struct rtpcs_serdes *sds, unsigned int tap_id,
				       int *tap_even, int *tap_odd)
{
	struct device *dev = sds->ctrl->dev;
	int ret, val;

	ret = rtpcs_930x_sds_rxeq_set_debug(sds, RTL930X_RX_DEBUG_SEL_COEF);
	if (ret < 0)
		return ret;

	ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G_EXT, ANA_RATE_EXT_REG12,
				   RTL930X_RX_COEF_SEL,
				   FIELD_PREP(RTL930X_RX_COEF_SEL,
					      RTL930X_RX_COEF_SEL_TAP_EVEN(tap_id)));
	if (ret < 0)
		return ret;
	usleep_range(1000, 2000);

	val = rtpcs_sds_read(sds, PAGE_WDIG, WDIG_REG20);
	if (val < 0)
		return val;

	*tap_even = rtpcs_sign_mag_decode(FIELD_GET(RTL93XX_RXEQ_COEF_TAPX, val), 5);
	dev_dbg(dev, "SerDes %u: tap%d even coefficient = %d\n", sds->id, tap_id, *tap_even);

	if (tap_id > 0) {
		ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G_EXT, ANA_RATE_EXT_REG12,
					   RTL930X_RX_COEF_SEL,
					   FIELD_PREP(RTL930X_RX_COEF_SEL,
						      RTL930X_RX_COEF_SEL_TAP_ODD(tap_id)));
		if (ret < 0)
			return ret;

		val = rtpcs_sds_read(sds, PAGE_WDIG, WDIG_REG20);
		if (val < 0)
			return val;

		*tap_odd = rtpcs_sign_mag_decode(FIELD_GET(RTL93XX_RXEQ_COEF_TAPX, val), 5);
		dev_dbg(dev, "SerDes %u: tap%u odd coefficient = %d\n", sds->id, tap_id, *tap_odd);
	}

	val = rtpcs_sds_read(sds, PAGE_ANA_10G, ANA_RATE_REG15);
	if (val < 0)
		return val;

	val = !!(val & RTL930X_LOAD_IN_INIT_TAP(tap_id));
	dev_dbg(dev, "SerDes %u: tap%u manual = %d\n", sds->id, tap_id, val);
	return 0;
}

static bool rtpcs_930x_sds_is_dac(struct rtpcs_serdes *sds)
{
	return sds->attachment == RTPCS_SDS_ATTACH_DAC_SHORT ||
	       sds->attachment == RTPCS_SDS_ATTACH_DAC_LONG;
}

static void rtpcs_930x_sds_rxcal_init(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode)
{
	bool fiber = sds->attachment == RTPCS_SDS_ATTACH_FIBER;
	bool dac = rtpcs_930x_sds_is_dac(sds);
	int tap0_init_val = 0x1f; /* initial DFE TAP0 */
	int vth_min = 0x1;

	/* Clear some seeds and bits */
	rtpcs_sds_write(sds, PAGE_TGR_PRO_0, 0, 0);

	/* FGCAL */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x01, 14, 14, 0x00);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x1c, 10, 5, 0x20); /* offset_ini */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x02, 0, 0, 0x01); /* z0_ok */

	/* DCVS */
	for (int i = 0; i <= 5; i++) {
		rtpcs_930x_sds_rxeq_dcvs_set_coef(sds, i, 0);
		rtpcs_930x_sds_rxeq_dcvs_set_adapt(sds, i, true);
	}

	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x00, 3, 0, 0x0f); /* z0_ok_X */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x04, 7, 6, 0x03);

	/* LEQ (Linear Equalization) */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, ANA_RATE_REG22, 14, 8, 0x00); /* FILTER_OUT */

	/* DFE (Decision Feedback Equalizer) TAPs */
	rtpcs_930x_sds_rxeq_tap_set_value(sds, 0, tap0_init_val, 0);
	rtpcs_930x_sds_rxeq_tap_set_value(sds, 1, 0, 0);
	rtpcs_930x_sds_rxeq_tap_set_value(sds, 2, 0, 0);
	rtpcs_930x_sds_rxeq_tap_set_value(sds, 3, 0, 0);
	rtpcs_930x_sds_rxeq_tap_set_value(sds, 4, 0, 0);

	/* VTH (Voltage Threshold) */
	rtpcs_930x_sds_rxeq_vth_set_value(sds, 0x07, 0x07);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x0b, 5, 3, vth_min);

	/* load DFE initial value */
	rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG15,
			     RTL930X_LOAD_IN_INIT_ALL, RTL930X_LOAD_IN_INIT_ALL);

	/* disable LEQ training, enable DFE clock */
	rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG23,
			     RTL930X_RXEQ_LEQ_HOLD | RTL930X_RXEQ_LEQ_OFFSET, 0);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x0c,  8,  8, 0x00); /* MAXHOLD_EN */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x0b,  4,  4, 0x01); /* dfe_adapt_eqen */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x12, 14, 14, 0x00); /* start_timer_en */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x02, 15, 15, 0x00); /* hold_timer_en */

	/* offset cali setting */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x0f, 15, 14, 0x03); /* cali_en */

	/* LEQ and DFE setting */

	if (hw_mode == RTPCS_SDS_MODE_10GBASER) {
		/*
		 * Written for every attachment, as the module may have been replaced.
		 * The SDK has 0x0a for a DAC, which leaves block errors; 0x14 is measured.
		 */
		rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x03, 13, 8,
				     fiber ? 0x1f : dac ? 0x14 : 0x0a);
		rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x00, 13, 13, fiber);
	}

	/* REG0_LEQ_DC_GAIN, 0x01 for short DACs */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, ANA_RATE_REG22, 3, 2, 0x02); /* LEQ_DC_GAIN */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x0f, 6, 0, 0x5f); /* dfe_adapt_en */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x05, 7, 2, 0x1f); /* dfe_adapt_en2 */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x19, 9, 5, 0x1f); /* leq_min */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x0b, 15, 9, 0x3c); /* gray_en */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x0b, 1, 0, 0x03); /* dfe_adapt_mode */
}

static void rtpcs_930x_sds_rxcal_fgcal(struct rtpcs_serdes *sds)
{
	u32 fgcal_binary, offset_range;
	int ret;

	rtpcs_930x_sds_rx_reset(sds, RTPCS_SDS_MODE_10GBASER);

	/* Gray config endis to 1 */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x02, 2, 2, 0x01);

	/* ForegroundOffsetCal_Manual(auto mode) */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x01, 14, 14, 0x00);

	rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG21, RTL930X_RX_RUN, 0);
	rtpcs_930x_sds_rx_reset(sds, RTPCS_SDS_MODE_10GBASER);

	for (int run = 0; run < 10; run++) {
		ret = rtpcs_930x_sds_rxeq_set_debug(sds, RTL930X_RX_DEBUG_SEL_COEF);
		if (ret < 0)
			return;

		ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G_EXT, ANA_RATE_EXT_REG12,
					   RTL930X_RX_COEF_SEL,
					   FIELD_PREP(RTL930X_RX_COEF_SEL,
						      RTL930X_RX_COEF_SEL_FGCAL_BIN));
		if (ret < 0)
			return;

		ret = rtpcs_sds_read(sds, PAGE_WDIG, WDIG_REG20);
		if (ret < 0)
			return;

		fgcal_binary = FIELD_GET(RTL930X_RXCAL_FGCAL_BIN, ret);
		if (fgcal_binary <= 60 && fgcal_binary >= 3)
			break;

		dev_dbg(sds->ctrl->dev, "SerDes %u: fgcal_binary = %d\n",
			sds->id, fgcal_binary);

		ret = rtpcs_sds_read(sds, PAGE_ANA_10G, ANA_RATE_REG21);
		if (ret < 0)
			return;

		offset_range = FIELD_GET(RTL930X_RXCAL_OFFSET_RANGE, ret);
		if (offset_range == FIELD_MAX(RTL930X_RXCAL_OFFSET_RANGE)) {
			dev_dbg(sds->ctrl->dev,
				"SerDes %u: Foreground Calibration result marginal!\n", sds->id);
			break;
		}

		offset_range++;
		rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG21,
				     RTL930X_RXCAL_OFFSET_RANGE,
				     FIELD_PREP(RTL930X_RXCAL_OFFSET_RANGE, offset_range));

		rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG21, RTL930X_RX_RUN, 0);
		rtpcs_930x_sds_rx_reset(sds, RTPCS_SDS_MODE_10GBASER);
	}
}

__always_unused
static void rtpcs_930x_sds_rxcal_leq_adapt_lock(struct rtpcs_serdes *sds)
{
	/*
	 * SDK dacLongCableOffset / eqHoldEnable from rtl9300_rxCaliConf_serdes/phy_myParam.
	 * These distinguish direct SerDes connections (DAC, fiber SFP — no external PHY in
	 * the signal path) from PHY-attached ports (PCB traces to an external PHY). On
	 * PHY-attached ports the PHY handles its own equalization, so the SerDes LEQ is left
	 * in auto-adapt and no correction offset is needed.
	 */
	bool direct_serdes = sds->attachment == RTPCS_SDS_ATTACH_FIBER ||
			     sds->attachment == RTPCS_SDS_ATTACH_DAC_SHORT ||
			     sds->attachment == RTPCS_SDS_ATTACH_DAC_LONG;
	u32 sum10 = 0, avg10;
	int i, val;

	/* 1.3.1: release LEQ auto-adapt, let it settle from zero */
	if (!direct_serdes)
		rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0xc, 8, 8, 0x0);
	rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG23, RTL930X_RXEQ_LEQ_HOLD, 0);
	rtpcs_930x_sds_rxeq_leq_set_adapt(sds, true);

	/* 1.3.2: sample the auto-adapted LEQ value 10 times over ~100ms */
	for (i = 0; i < 10; i++) {
		val = rtpcs_930x_sds_rxeq_leq_get_coef(sds);
		if (val < 0)
			return;

		sum10 += val;
		usleep_range(10000, 11000);
	}

	/* rounded average of where auto-adapt settled */
	avg10 = DIV_ROUND_CLOSEST(sum10, 10);

	/*
	 * Empirical correction based on attachment type.
	 * Direct SerDes connections get a base offset of +3; DAC cables add further
	 * correction for their attenuation. PHY-attached needs none.
	 */
	switch (sds->attachment) {
	case RTPCS_SDS_ATTACH_FIBER:
		avg10 += 3;
		break;
	case RTPCS_SDS_ATTACH_DAC_SHORT:
		avg10 += 4;	/* base 3 + 1 for short DAC */
		break;
	case RTPCS_SDS_ATTACH_DAC_LONG:
		avg10 += 6;	/* base 3 + 3 for long DAC */
		break;
	default:
		break;
	}

	dev_dbg(sds->ctrl->dev, "SerDes %u: LEQ adapt sum10=%u, avg10=%u\n", sds->id,
		sum10, avg10);

	/* lock LEQ at corrected value for direct SerDes; PHY-attached stays in auto-adapt */
	if (direct_serdes) {
		rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG23, RTL930X_RXEQ_LEQ_HOLD,
				     RTL930X_RXEQ_LEQ_HOLD);
		rtpcs_930x_sds_rxeq_leq_set_adapt(sds, false);
		rtpcs_930x_sds_rxeq_leq_set_coef(sds, avg10, 0);
	}

	dev_dbg(sds->ctrl->dev, "SerDes %u: LEQ = %u\n", sds->id,
		rtpcs_930x_sds_rxeq_leq_get_coef(sds));
}

static void rtpcs_930x_sds_rxcal_vth_tap0_adapt_lock(struct rtpcs_serdes *sds)
{
	unsigned int vth_p, vth_n;
	int tap0;

	rtpcs_930x_sds_rxeq_vth_set_adapt(sds, true);
	rtpcs_930x_sds_rxeq_tap_set_adapt(sds, 0, true);
	msleep(200);

	if (rtpcs_930x_sds_rxeq_vth_get(sds, &vth_p, &vth_n) < 0)
		return;
	rtpcs_930x_sds_rxeq_vth_set_value(sds, vth_p, vth_n);
	rtpcs_930x_sds_rxeq_vth_set_adapt(sds, false);

	msleep(100);

	if (rtpcs_930x_sds_rxeq_tap_get(sds, 0, &tap0, NULL) < 0)
		return;
	rtpcs_930x_sds_rxeq_tap_set_value(sds, 0, tap0, 0);
	rtpcs_930x_sds_rxeq_tap_set_adapt(sds, 0, false);
}

static void rtpcs_930x_sds_rxeq_dfe_taps_adapt(struct rtpcs_serdes *sds)
{
	for (int i = 1; i <= 4; i++)
		rtpcs_930x_sds_rxeq_tap_set_adapt(sds, i, true);

	msleep(30);
}

static void rtpcs_930x_sds_rxeq_dfe_disable(struct rtpcs_serdes *sds)
{
	for (int i = 1; i <= 4; i++) {
		rtpcs_930x_sds_rxeq_tap_set_value(sds, i, 0, 0);
		rtpcs_930x_sds_rxeq_tap_set_adapt(sds, i, false);
	}

	usleep_range(10000, 11000);
}

/*
 * TAP0 was locked while the other TAPs were held at 0. On a DAC it may have run to
 * its limit then, which leaves block errors. With the others adapted it settles lower.
 */
static int rtpcs_930x_sds_rxcal_tap0_readapt(struct rtpcs_serdes *sds)
{
	int tap0, ret;

	ret = rtpcs_930x_sds_rxeq_tap_set_adapt(sds, 0, true);
	if (ret < 0)
		return ret;
	msleep(100);

	ret = rtpcs_930x_sds_rxeq_tap_get(sds, 0, &tap0, NULL);
	if (ret < 0)
		return ret;

	ret = rtpcs_930x_sds_rxeq_tap_set_value(sds, 0, tap0, 0);
	if (ret < 0)
		return ret;

	return rtpcs_930x_sds_rxeq_tap_set_adapt(sds, 0, false);
}

static int rtpcs_930x_sds_check_calibration(struct rtpcs_serdes *sds,
					    enum rtpcs_sds_mode hw_mode)
{
	u32 errors1, errors2;
	int link, ret;

	rtpcs_93xx_sds_sym_err_clear(sds, hw_mode);
	rtpcs_93xx_sds_sym_err_clear(sds, hw_mode);

	ret = rtpcs_93xx_sds_sym_err_get(sds, hw_mode);
	if (ret < 0)
		return ret;
	errors1 = ret;

	usleep_range(1000, 2000);
	ret = rtpcs_93xx_sds_sym_err_get(sds, hw_mode);
	if (ret < 0)
		return ret;
	errors2 = ret;

	dev_dbg(sds->ctrl->dev, "SerDes %u: RX calibration symbol errors %u -> %u\n",
		sds->id, errors1, errors2);

	link = rtpcs_93xx_sds_rx_link_status(sds);
	if (link < 0) {
		dev_err(sds->ctrl->dev, "SerDes %u: RX link-status read failed: %d\n",
			sds->id, link);
		return link;
	}
	if (!link) {
		dev_dbg(sds->ctrl->dev, "SerDes %u: RX link down after calibration (mode=%u, attempt=%u/%u)\n",
			sds->id, hw_mode, sds->rxcal_tries, RTPCS_RXCAL_MAX_TRIES);
		return -ENOLINK;
	}

	switch (hw_mode) {
	case RTPCS_SDS_MODE_XSGMII:
		if ((errors2 - errors1 > RTPCS_RXCAL_XSG_MAX_ERR_DELTA) ||
		    (errors1 >= RTPCS_RXCAL_XSG_ERR_SATURATION) ||
		    (errors2 >= RTPCS_RXCAL_XSG_ERR_SATURATION)) {
			dev_dbg(sds->ctrl->dev, "SerDes %u: XSGMII errors %u -> %u, delta=%u (max %u), saturation=%#x\n",
				sds->id, errors1, errors2, errors2 - errors1,
				RTPCS_RXCAL_XSG_MAX_ERR_DELTA, RTPCS_RXCAL_XSG_ERR_SATURATION);
			return -EIO;
		}
		break;
	default:
		if (errors2 > 0) {
			dev_dbg(sds->ctrl->dev, "SerDes %u: symbol errors %u (expected 0)\n",
				sds->id, errors2);
			return -EIO;
		}
		break;
	}

	return 0;
}

static int rtpcs_930x_sds_rx_calibrate(struct rtpcs_serdes *sds)
{
	bool latch_sts;
	int ret;

	rtpcs_930x_sds_rxcal_init(sds, sds->hw_mode);
	rtpcs_930x_sds_rxcal_fgcal(sds);
	rtpcs_930x_sds_rxcal_vth_tap0_adapt_lock(sds);

	if (sds->hw_mode == RTPCS_SDS_MODE_10GBASER) {
		rtpcs_930x_sds_rxeq_dfe_taps_adapt(sds);
		msleep(20);

		ret = rtpcs_93xx_sds_10gr_link_status(sds, &latch_sts);
		if (ret >= 0) {
			usleep_range(1000, 2000);
			ret = rtpcs_93xx_sds_10gr_link_status(sds, &latch_sts);
		}
		if (ret < 0) {
			dev_err(sds->ctrl->dev, "SerDes %u: RX link-status read failed: %d\n",
				sds->id, ret);
			return ret;
		}
		if (latch_sts) {
			dev_dbg(sds->ctrl->dev, "SerDes %u: RX calibration repeating VTH/TAP0 adaptation\n",
				sds->id);
			rtpcs_930x_sds_rxeq_dfe_disable(sds);
			rtpcs_930x_sds_rxcal_vth_tap0_adapt_lock(sds);
			rtpcs_930x_sds_rxeq_dfe_taps_adapt(sds);
		}

		if (rtpcs_930x_sds_is_dac(sds)) {
			ret = rtpcs_930x_sds_rxcal_tap0_readapt(sds);
			if (ret < 0)
				return ret;
		}
	}

	msleep(50);
	return rtpcs_930x_sds_check_calibration(sds, sds->hw_mode);
}

static int rtpcs_930x_sds_config_polarity(struct rtpcs_serdes *sds, unsigned int tx_pol,
					  unsigned int rx_pol)
{
	u8 rx_val = (rx_pol == PHY_POL_INVERT) ? 1 : 0;
	u8 tx_val = (tx_pol == PHY_POL_INVERT) ? 1 : 0;
	u16 val;
	int ret;

	/* 10GR */
	val = FIELD_PREP(RTL93XX_TGR2_CFG_INV_HSO, tx_val) |
	      FIELD_PREP(RTL93XX_TGR2_CFG_INV_HSI, rx_val);
	ret = rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG02,
				   RTL93XX_TGR2_CFG_INV_HSO | RTL93XX_TGR2_CFG_INV_HSI, val);
	if (ret)
		return ret;

	/* 1G */
	val = FIELD_PREP(RTL_OTTO_INV_HSI, rx_val) | FIELD_PREP(RTL_OTTO_INV_HSO, tx_val);
	return rtpcs_sds_write_mask(sds, PAGE_SDS, SDS_REG00,
				    RTL_OTTO_INV_HSI | RTL_OTTO_INV_HSO, val);
}

static const struct rtpcs_sds_config rtpcs_930x_sds_cfg_ana_com[] = {
	{PAGE_ANA_COM, 0x03, 0x8206}, {PAGE_ANA_COM, 0x05, 0x40B0},
	{PAGE_ANA_COM, 0x06, 0x0010}, {PAGE_ANA_COM, 0x07, 0xF09F},
	{PAGE_ANA_COM, 0x0A, 0x0003}, {PAGE_ANA_COM, 0x0B, 0x0005},
	{PAGE_ANA_COM, 0x0C, 0x0007}, {PAGE_ANA_COM, 0x0D, 0x6009},
	{PAGE_ANA_COM, 0x0E, 0x0000}, {PAGE_ANA_COM, 0x0F, 0x0008}
};

static const struct rtpcs_sds_config rtpcs_930x_sds_cfg_ana_1g[] = {
	{PAGE_ANA_1G2, 0x00, 0x0668}, {PAGE_ANA_1G2, 0x02, 0xD020},
	{PAGE_ANA_1G2, 0x06, 0xC000}, {PAGE_ANA_1G2, 0x0B, 0x1892},
	{PAGE_ANA_1G2, 0x0F, 0xFFDF}, {PAGE_ANA_1G2, 0x12, 0x03C4},
	{PAGE_ANA_1G2, 0x13, 0x027F}, {PAGE_ANA_1G2, 0x14, 0x1311},
	{PAGE_ANA_1G2, 0x16, 0x00C9}, {PAGE_ANA_1G2, 0x17, 0xA100},
	{PAGE_ANA_1G2, 0x1A, 0x0001}, {PAGE_ANA_1G2, 0x1C, 0x0400},
	{PAGE_ANA_1G2_EXT, 0x00, 0x820F}, {PAGE_ANA_1G2_EXT, 0x01, 0x0300},
	{PAGE_ANA_1G2_EXT, 0x02, 0x1017}, {PAGE_ANA_1G2_EXT, 0x03, 0xFFDF},
	{PAGE_ANA_1G2_EXT, 0x05, 0x7F7C}, {PAGE_ANA_1G2_EXT, 0x07, 0x8100},
	{PAGE_ANA_1G2_EXT, 0x08, 0x0001}, {PAGE_ANA_1G2_EXT, 0x09, 0xFFD4},
	{PAGE_ANA_1G2_EXT, 0x0A, 0x7C2F}, {PAGE_ANA_1G2_EXT, 0x0E, 0x003F},
	{PAGE_ANA_1G2_EXT, 0x0F, 0x0121}, {PAGE_ANA_1G2_EXT, 0x10, 0x0020},
	{PAGE_ANA_1G2_EXT, 0x11, 0x8840}
};

static const struct rtpcs_sds_config rtpcs_930x_sds_cfg_ana_3g[] = {
	{PAGE_ANA_3G1, 0x00, 0x0668}, {PAGE_ANA_3G1, 0x02, 0xD020},
	{PAGE_ANA_3G1, 0x06, 0xC000}, {PAGE_ANA_3G1, 0x0B, 0x1892},
	{PAGE_ANA_3G1, 0x0F, 0xFFDF}, {PAGE_ANA_3G1, 0x12, 0x01C4},
	{PAGE_ANA_3G1, 0x13, 0x027F}, {PAGE_ANA_3G1, 0x14, 0x1311},
	{PAGE_ANA_3G1, 0x16, 0x00C9}, {PAGE_ANA_3G1, 0x17, 0xA100},
	{PAGE_ANA_3G1, 0x1A, 0x0001}, {PAGE_ANA_3G1, 0x1C, 0x0400},
	{PAGE_ANA_3G1_EXT, 0x00, 0x820F}, {PAGE_ANA_3G1_EXT, 0x01, 0x0300},
	{PAGE_ANA_3G1_EXT, 0x02, 0x1017}, {PAGE_ANA_3G1_EXT, 0x03, 0xFFDF},
	{PAGE_ANA_3G1_EXT, 0x05, 0x7F7C}, {PAGE_ANA_3G1_EXT, 0x07, 0x8100},
	{PAGE_ANA_3G1_EXT, 0x08, 0x0001}, {PAGE_ANA_3G1_EXT, 0x09, 0xFFD4},
	{PAGE_ANA_3G1_EXT, 0x0A, 0x7C2F}, {PAGE_ANA_3G1_EXT, 0x0E, 0x003F},
	{PAGE_ANA_3G1_EXT, 0x0F, 0x0121}, {PAGE_ANA_3G1_EXT, 0x10, 0x0020},
	{PAGE_ANA_3G1_EXT, 0x11, 0x8840},
};

static const struct rtpcs_sds_config rtpcs_930x_sds_cfg_ana_10g[] = {
	{PAGE_ANA_10G, 0x00, 0xA668}, {PAGE_ANA_10G, 0x01, 0x2088},
	{PAGE_ANA_10G, 0x02, 0xD020}, {PAGE_ANA_10G, 0x06, 0xC000},
	{PAGE_ANA_10G, 0x0B, 0x1892}, {PAGE_ANA_10G, 0x0F, 0xFFDF},
	{PAGE_ANA_10G, 0x11, 0x8280}, {PAGE_ANA_10G, 0x12, 0x0044},
	{PAGE_ANA_10G, 0x13, 0x027F}, {PAGE_ANA_10G, 0x14, 0x1311},
	{PAGE_ANA_10G, 0x17, 0xA100}, {PAGE_ANA_10G, 0x1A, 0x0001},
	{PAGE_ANA_10G, 0x1C, 0x0400},
	{PAGE_ANA_10G_EXT, 0x00, 0x820F}, {PAGE_ANA_10G_EXT, 0x01, 0x0300},
	{PAGE_ANA_10G_EXT, 0x02, 0x1217}, {PAGE_ANA_10G_EXT, 0x03, 0xFFDF},
	{PAGE_ANA_10G_EXT, 0x05, 0x7F7C}, {PAGE_ANA_10G_EXT, 0x07, 0x80C4},
	{PAGE_ANA_10G_EXT, 0x08, 0x0001}, {PAGE_ANA_10G_EXT, 0x09, 0xFFD4},
	{PAGE_ANA_10G_EXT, 0x0A, 0x7C2F}, {PAGE_ANA_10G_EXT, 0x0E, 0x003F},
	{PAGE_ANA_10G_EXT, 0x0F, 0x0121}, {PAGE_ANA_10G_EXT, 0x10, 0x0020},
	{PAGE_ANA_10G_EXT, 0x11, 0x8840},
};

static const struct rtpcs_sds_config rtpcs_930x_sds_cfg_usxgmii_xsgmii[] = {
	{PAGE_ANA_10G, 0x12, 0x0484},
	{PAGE_ANA_10G_EXT, 0x02, 0x1017}, {PAGE_ANA_10G_EXT, 0x07, 0x8104}
};

static const struct rtpcs_sds_config rtpcs_930x_sds_cfg_5g_qsgmii[] = {
	{PAGE_ANA_COM, 0x00, 0x3C91}, {PAGE_ANA_COM, 0x02, 0xB602},
	{PAGE_ANA_COM, 0x07, 0xFA66}, {PAGE_ANA_COM, 0x0A, 0xDF40},
	{PAGE_ANA_5G0, 0x02, 0x35A1}, {PAGE_ANA_5G0, 0x03, 0x6960},
};

static const struct rtpcs_sds_config rtpcs_930x_sds_cfg_final_even[] = {
	{PAGE_ANA_5G0_EXT, 0x13, 0x0050}, {PAGE_ANA_5G0_EXT, 0x18, 0x8E88},
	{PAGE_ANA_5G0_EXT, 0x19, 0x4902}, {PAGE_ANA_5G0_EXT, 0x1D, 0x2501},

	{PAGE_ANA_6G2_EXT, 0x13, 0x0050}, {PAGE_ANA_6G2_EXT, 0x17, 0x4109},
	{PAGE_ANA_6G2_EXT, 0x18, 0x8E88}, {PAGE_ANA_6G2_EXT, 0x19, 0x4902},
	{PAGE_ANA_6G2_EXT, 0x1C, 0x1109}, {PAGE_ANA_6G2_EXT, 0x1D, 0x2641},

	{PAGE_ANA_10G_EXT, 0x13, 0x0050}, {PAGE_ANA_10G_EXT, 0x18, 0x8E88},
	{PAGE_ANA_10G_EXT, 0x19, 0x4902}, {PAGE_ANA_10G_EXT, 0x1D, 0x66E1},
};

static const struct rtpcs_sds_config rtpcs_930x_sds_cfg_final_odd[] = {
	{PAGE_ANA_5G0_EXT, 0x13, 0x3D87}, {PAGE_ANA_5G0_EXT, 0x14, 0x3108},
	{PAGE_ANA_6G2_EXT, 0x13, 0x3C87}, {PAGE_ANA_6G2_EXT, 0x14, 0x1808}
};

static int rtpcs_930x_sds_config_hw_mode(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode)
{
	bool is_xsgmii = (hw_mode == RTPCS_SDS_MODE_XSGMII);
	bool is_even_sds = (sds == rtpcs_sds_get_even(sds));
	int ret;

	if (hw_mode == RTPCS_SDS_MODE_QSGMII) {
		if (sds->type != RTPCS_SDS_TYPE_5G)
			return -ENOTSUPP;

		ret = rtpcs_sds_apply_config(sds, rtpcs_930x_sds_cfg_5g_qsgmii,
					     ARRAY_SIZE(rtpcs_930x_sds_cfg_5g_qsgmii));
		if (ret < 0)
			return ret;

		goto config_cmu;
	}

	if (hw_mode != RTPCS_SDS_MODE_USXGMII) {
		if (is_xsgmii)
			rtpcs_sds_xsg_write(sds, PAGE_SDS, 0x0E, 0x3053);
		else {
			rtpcs_sds_write(sds, PAGE_SDS, 0x0E, 0x3053);
			rtpcs_sds_write(sds, PAGE_SDS_EXT, 0x14, 0x0100);
		}
	}

	ret = rtpcs_sds_apply_config(sds, rtpcs_930x_sds_cfg_ana_com,
				     ARRAY_SIZE(rtpcs_930x_sds_cfg_ana_com));
	if (ret < 0)
		return ret;

	switch (hw_mode) {
	case RTPCS_SDS_MODE_100BASEX:
	case RTPCS_SDS_MODE_1000BASEX:
	case RTPCS_SDS_MODE_SGMII:
		ret = rtpcs_sds_apply_config(sds, rtpcs_930x_sds_cfg_ana_1g,
					     ARRAY_SIZE(rtpcs_930x_sds_cfg_ana_1g));
		if (ret < 0)
			return ret;

		break;

	case RTPCS_SDS_MODE_10GBASER:
		rtpcs_sds_write(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG13, 0x0F00);
		rtpcs_sds_write(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG00, 0x0000);
		rtpcs_sds_write(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG01, 0xC800);

		ret = rtpcs_sds_apply_config(sds, rtpcs_930x_sds_cfg_ana_10g,
					     ARRAY_SIZE(rtpcs_930x_sds_cfg_ana_10g));
		if (ret < 0)
			return ret;

		rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x14, 0xE008);
		break;

	case RTPCS_SDS_MODE_2500BASEX:
		ret = rtpcs_sds_apply_config(sds, rtpcs_930x_sds_cfg_ana_3g,
					     ARRAY_SIZE(rtpcs_930x_sds_cfg_ana_3g));
		if (ret < 0)
			return ret;

		break;

	case RTPCS_SDS_MODE_XSGMII:
	case RTPCS_SDS_MODE_USXGMII:
		ret = rtpcs_sds_apply_config(sds, rtpcs_930x_sds_cfg_ana_10g,
					     ARRAY_SIZE(rtpcs_930x_sds_cfg_ana_10g));
		if (ret < 0)
			return ret;

		ret = rtpcs_sds_apply_config(sds, rtpcs_930x_sds_cfg_usxgmii_xsgmii,
					     ARRAY_SIZE(rtpcs_930x_sds_cfg_usxgmii_xsgmii));
		if (ret < 0)
			return ret;

		if (!is_xsgmii)
			rtpcs_93xx_sds_usxgmii_config(sds);
		break;

	default:
		return 0;
	}

	if (is_even_sds)
		ret = rtpcs_sds_apply_config(sds, rtpcs_930x_sds_cfg_final_even,
					     ARRAY_SIZE(rtpcs_930x_sds_cfg_final_even));
	else
		ret = rtpcs_sds_apply_config(sds, rtpcs_930x_sds_cfg_final_odd,
					     ARRAY_SIZE(rtpcs_930x_sds_cfg_final_odd));

	if (ret < 0)
		return ret;

	if (hw_mode == RTPCS_SDS_MODE_10GBASER && is_even_sds)
		rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x1D, 0x76E1);

config_cmu:
	ret = rtpcs_93xx_sds_config_cmu(sds, hw_mode);
	if (ret < 0) {
		dev_err(sds->ctrl->dev,
			"SerDes %d could not configure PLL for mode %d: %d\n",
			sds->id, hw_mode, ret);
		return ret;
	}

	return 0;
}

static int rtpcs_930x_sds_config_attachment(struct rtpcs_serdes *sds,
					    enum rtpcs_sds_attachment attachment,
					    enum rtpcs_sds_mode hw_mode)
{
	const struct rtpcs_sds_tx_config *tx_cfg;
	enum rtpcs_sds_pll_speed speed;
	int ret;

	if (sds->type != RTPCS_SDS_TYPE_10G)
		return 0;

	ret = rtpcs_sds_select_pll_speed(hw_mode, &speed);
	if (ret < 0)
		return ret;

	/*
	 * dal_longan_construct_mac_default_10gmedia_fiber: vendor sets this
	 * for any 10G-class port regardless of attachment, despite the
	 * name; 0 matches this register's hardware reset default.
	 */
	ret = rtpcs_sds_write_bits(sds, PAGE_WDIG, 11, 1, 1, speed == RTPCS_SDS_PLL_SPD_10000);
	if (ret < 0)
		return ret;

	switch (speed) {
	case RTPCS_SDS_PLL_SPD_1000:
		tx_cfg = &rtpcs_930x_sds_tx_config_1g;
		break;
	case RTPCS_SDS_PLL_SPD_2500:
		tx_cfg = &rtpcs_930x_sds_tx_config_2g5;
		break;
	case RTPCS_SDS_PLL_SPD_10000:
		/* PHY-attached links need less drive than direct module connections. */
		tx_cfg = (attachment == RTPCS_SDS_ATTACH_PHY) ? &rtpcs_930x_sds_tx_config_phy
							      : &rtpcs_930x_sds_tx_config_10g;
		break;
	default:
		return -EOPNOTSUPP;
	}

	return rtpcs_930x_sds_tx_config(sds, hw_mode, tx_cfg);
}

static int rtpcs_930x_sds_post_config(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode)
{
	if (sds->attachment == RTPCS_SDS_ATTACH_NONE)
		return 0;
	if (hw_mode != RTPCS_SDS_MODE_10GBASER &&
	    hw_mode != RTPCS_SDS_MODE_XSGMII &&
	    hw_mode != RTPCS_SDS_MODE_USXGMII)
		return 0;

	WRITE_ONCE(sds->rx_phase, RTPCS_RX_PHASE_CALIBRATION);
	rtpcs_930x_sds_rxcal_init(sds, hw_mode);

	dev_dbg(sds->ctrl->dev, "SerDes %u: arming RX calibration for mode %u\n",
		sds->id, hw_mode);
	rtpcs_93xx_sds_arm_rxcal(sds, RTPCS_930X_RXCAL_START_MS);
	return 0;
}

static int rtpcs_930x_sds_probe(struct rtpcs_serdes *sds)
{
	struct device *dev = sds->ctrl->dev;
	struct regmap *map = sds->ctrl->map;
	u8 id = sds->id;

	if (id < 2)
		sds->type = RTPCS_SDS_TYPE_5G;
	else if (id <= 9)
		sds->type = RTPCS_SDS_TYPE_10G;
	else
		sds->type = RTPCS_SDS_TYPE_UNKNOWN;

	rtpcs_93xx_sds_fill_caps(sds);

	sds->swcore_regs.mode = devm_regmap_field_alloc(dev, map,
							rtpcs_930x_swcore_mode_fields[id]);
	if (IS_ERR(sds->swcore_regs.mode))
		return PTR_ERR(sds->swcore_regs.mode);

	/* submode only for 10G SerDes (id 2-9) */
	if (sds->type == RTPCS_SDS_TYPE_10G) {
		sds->swcore_regs.usxgmii_submode =
			devm_regmap_field_alloc(dev, map,
						rtpcs_930x_usxgmii_submode_fields[id - 2]);
		if (IS_ERR(sds->swcore_regs.usxgmii_submode))
			return PTR_ERR(sds->swcore_regs.usxgmii_submode);
	}

	INIT_DELAYED_WORK(&sds->cali_work, rtpcs_93xx_rx_cali_work_handler);
	INIT_DELAYED_WORK(&sds->linkmon_work, rtpcs_sds_linkmon_work_handler);

	return devm_add_action_or_reset(dev, rtpcs_sds_cancel_rx_work, sds);
}

static const struct rtpcs_sds_ops rtpcs_930x_sds_ops = {
	.read			= rtpcs_930x_sds_op_read,
	.write			= rtpcs_930x_sds_op_write,
	.write_mask		= rtpcs_930x_sds_op_write_mask,
	.xsg_write_mask		= rtpcs_930x_sds_op_xsg_write_mask,
	.get_xsgmii_link	= rtpcs_930x_sds_get_xsgmii_link,
	.rx_calibrate		= rtpcs_930x_sds_rx_calibrate,
	.rx_link_status		= rtpcs_93xx_sds_rx_link_status,
	.rx_recover		= rtpcs_93xx_sds_rx_recover,
	.set_autoneg		= rtpcs_93xx_sds_set_autoneg,
	.restart_autoneg	= rtpcs_generic_sds_restart_autoneg,
	.get_pll_select		= rtpcs_930x_sds_get_pll_select,
	.set_pll_select		= rtpcs_930x_sds_set_pll_select,
	.reset_cmu		= rtpcs_930x_sds_reset_cmu,
	.set_power_down		= rtpcs_93xx_sds_set_analog_power_down,
	.config_polarity	= rtpcs_930x_sds_config_polarity,
	.deactivate		= rtpcs_930x_sds_deactivate,
	.activate		= rtpcs_930x_sds_activate,
	.config_hw_mode		= rtpcs_930x_sds_config_hw_mode,
	.set_hw_mode		= rtpcs_930x_sds_set_mode,
	.config_attachment	= rtpcs_930x_sds_config_attachment,
	.post_config		= rtpcs_930x_sds_post_config,
	.power_off		= rtpcs_93xx_sds_power_off,
};

const struct rtpcs_config rtpcs_930x_cfg = {
	.cpu_port		= RTPCS_930X_CPU_PORT,
	.mac_link_dup_sts	= RTPCS_930X_MAC_LINK_DUP_STS,
	.mac_link_spd_sts	= RTPCS_930X_MAC_LINK_SPD_STS,
	.mac_link_spd_bits	= RTPCS_93XX_MAC_LINK_SPD_BITS,
	.mac_link_sts		= RTPCS_930X_MAC_LINK_STS,
	.mac_rx_pause_sts	= RTPCS_930X_MAC_RX_PAUSE_STS,
	.mac_tx_pause_sts	= RTPCS_930X_MAC_TX_PAUSE_STS,
	.serdes_count		= RTPCS_930X_SERDES_CNT,
	.pcs_ops		= &rtpcs_pcs_ops,
	.sds_ops		= &rtpcs_930x_sds_ops,
	.phy_page		= PAGE_FIB,
	.sym_err_page		= PAGE_SDS_EXT,
	.sds_hw_mode_vals	= rtpcs_93xx_sds_hw_mode_vals,
	.init			= rtpcs_93xx_init,
	.sds_probe		= rtpcs_930x_sds_probe,
};
