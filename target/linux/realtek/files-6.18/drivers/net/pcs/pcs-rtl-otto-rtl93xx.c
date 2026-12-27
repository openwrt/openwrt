// SPDX-License-Identifier: GPL-2.0-or-later

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/mdio.h>
#include <linux/property.h>

#include "pcs-rtl-otto.h"

int rtpcs_sds_select_pll_speed(enum rtpcs_sds_mode hw_mode, enum rtpcs_sds_pll_speed *speed)
{
	switch (hw_mode) {
	case RTPCS_SDS_MODE_100BASEX:
	case RTPCS_SDS_MODE_1000BASEX:
	case RTPCS_SDS_MODE_SGMII:
	case RTPCS_SDS_MODE_QSGMII:
		*speed = RTPCS_SDS_PLL_SPD_1000;
		break;
	case RTPCS_SDS_MODE_2500BASEX:
		*speed = RTPCS_SDS_PLL_SPD_2500;
		break;
	case RTPCS_SDS_MODE_10GBASER:
	case RTPCS_SDS_MODE_XSGMII:
	case RTPCS_SDS_MODE_USXGMII:
		*speed = RTPCS_SDS_PLL_SPD_10000;
		break;
	default:
		return -ENOTSUPP;
	}

	return 0;
}

static struct rtpcs_serdes *rtpcs_sds_get_neighbor(struct rtpcs_serdes *sds)
{
	u32 nb_sds = sds->id ^ 1;
	return &sds->ctrl->serdes[nb_sds];
}

u32 rtpcs_gray_to_binary(u32 gray_code)
{
	u32 binary = gray_code;

	gray_code &= 0x1f; /* only lower 5 bits */
	while (gray_code >>= 1)
		binary ^= gray_code;

	return binary;
}

unsigned int rtpcs_sign_mag_encode(int val, unsigned int sign_bit)
{
	return (val < 0 ? BIT(sign_bit) : 0) | (abs(val) & GENMASK(sign_bit - 1, 0));
}

int rtpcs_sign_mag_decode(unsigned int val, unsigned int sign_bit)
{
	int mag = val & GENMASK(sign_bit - 1, 0);

	return (val & BIT(sign_bit)) ? -mag : mag;
}

/* RTL93XX */

/* forward mapping: enum rtpcs_sds_mode, -1 = unsupported */
const s16 rtpcs_93xx_sds_hw_mode_vals[RTPCS_SDS_MODE_MAX] = {
	[0 ... RTPCS_SDS_MODE_MAX - 1]		= -1,
	[RTPCS_SDS_MODE_OFF]			= RTPCS_93XX_SDS_MODE_OFF,
	[RTPCS_SDS_MODE_SGMII]			= RTPCS_93XX_SDS_MODE_SGMII,
	[RTPCS_SDS_MODE_100BASEX]		= RTPCS_93XX_SDS_MODE_100BASEX,
	[RTPCS_SDS_MODE_1000BASEX]		= RTPCS_93XX_SDS_MODE_1000BASEX,
	[RTPCS_SDS_MODE_2500BASEX]		= RTPCS_93XX_SDS_MODE_2500BASEX,
	[RTPCS_SDS_MODE_10GBASER]		= RTPCS_93XX_SDS_MODE_10GBASER,
	[RTPCS_SDS_MODE_QSGMII]			= RTPCS_93XX_SDS_MODE_QSGMII,
	[RTPCS_SDS_MODE_XSGMII]			= RTPCS_93XX_SDS_MODE_XSGMII,
	[RTPCS_SDS_MODE_USXGMII]		= RTPCS_93XX_SDS_MODE_USXGMII,
};

int rtpcs_93xx_sds_set_analog_power_down(struct rtpcs_serdes *sds, bool down)
{
	int power_down, rx_enable;

	power_down = down ? RTL93XX_FRC_PDOWN_FORCE_DOWN : RTL93XX_FRC_PDOWN_UNFORCED;
	rx_enable = down ? RTL93XX_FRC_RX_EN_FORCE_OFF : RTL93XX_FRC_RX_EN_FORCE_ON;

	return rtpcs_sds_write_mask(sds, PAGE_ANA_MISC, ANA_MISC_REG00,
				    RTL93XX_FRC_PDOWN | RTL93XX_FRC_RX_EN,
				    power_down | rx_enable);
}

/* Caller holds ctrl->lock across channel selection and counter access. */
int rtpcs_93xx_sds_sym_err_get(struct rtpcs_serdes *sds,
			       enum rtpcs_sds_mode hw_mode)
{
	enum rtpcs_page page = sds->ctrl->cfg->sym_err_page;
	u32 value;
	int ret;

	if (hw_mode == RTPCS_SDS_MODE_USXGMII &&
	    sds->usxgmii_submode == RTPCS_SDS_USXGMII_SM_10GQXGMII) {
		/* No counter is known for QXGMII; calibration relies on link status. */
		return 0;
	}

	if (hw_mode == RTPCS_SDS_MODE_10GBASER ||
	    (hw_mode == RTPCS_SDS_MODE_USXGMII &&
	     sds->usxgmii_submode == RTPCS_SDS_USXGMII_SM_10GSXGMII)) {
		ret = rtpcs_sds_read(sds, PAGE_TGR_STD_1, TGR_STD_1_REG01);
		if (ret < 0)
			return ret;

		return FIELD_GET(GENMASK(7, 0), ret);
	}

	switch (hw_mode) {
	case RTPCS_SDS_MODE_QSGMII:
	case RTPCS_SDS_MODE_XSGMII:
		/* ALL_SYMBOLERR_CNT_NEW */
		ret = rtpcs_sds_read(sds, page, SDS_EXT_REG01);
		if (ret < 0)
			return ret;

		value = FIELD_GET(GENMASK(15, 8), ret) << 16;

		ret = rtpcs_sds_read(sds, page, SDS_EXT_REG00);
		if (ret < 0)
			return ret;

		return value | ret;
	case RTPCS_SDS_MODE_100BASEX:
	case RTPCS_SDS_MODE_1000BASEX:
	case RTPCS_SDS_MODE_2500BASEX:
	case RTPCS_SDS_MODE_SGMII:
	case RTPCS_SDS_MODE_USXGMII:
		/* MUX_SYMBOLERR_CNT_NEW, channel 0 */
		ret = rtpcs_sds_write_mask(sds, page, SDS_EXT_REG24, GENMASK(2, 0), 0);
		if (ret < 0)
			return ret;

		ret = rtpcs_sds_read(sds, page, SDS_EXT_REG03);
		if (ret < 0)
			return ret;

		value = FIELD_GET(GENMASK(15, 8), ret) << 16;

		ret = rtpcs_sds_read(sds, page, SDS_EXT_REG02);
		if (ret < 0)
			return ret;

		return value | ret;
	default:
		return -EINVAL;
	}
}

void rtpcs_93xx_sds_sym_err_clear(struct rtpcs_serdes *sds,
				  enum rtpcs_sds_mode hw_mode)
{
	enum rtpcs_page page = sds->ctrl->cfg->sym_err_page;
	int channels;

	switch (hw_mode) {
	case RTPCS_SDS_MODE_USXGMII:
		if (sds->usxgmii_submode != RTPCS_SDS_USXGMII_SM_10GSXGMII) {
			channels = 1;
			break;
		}
		fallthrough;
	case RTPCS_SDS_MODE_10GBASER:
		/* Discard the read-to-clear 10G block-error count. */
		rtpcs_sds_read(sds, PAGE_TGR_STD_1, TGR_STD_1_REG01);
		return;
	case RTPCS_SDS_MODE_SGMII:
	case RTPCS_SDS_MODE_XSGMII:
		for (int channel = 0; channel < 4; channel++) {
			rtpcs_sds_xsg_write_mask(sds, PAGE_SDS_EXT, 0x18, GENMASK(2, 0), channel);
			rtpcs_sds_xsg_write_mask(sds, PAGE_SDS_EXT, 0x3, GENMASK(15, 8), 0x0);
			rtpcs_sds_xsg_write(sds, PAGE_SDS_EXT, 0x2, 0x0);
		}

		rtpcs_sds_xsg_write(sds, PAGE_SDS_EXT, 0x0, 0x0);
		rtpcs_sds_xsg_write_mask(sds, PAGE_SDS_EXT, 0x1, GENMASK(15, 8), 0x0);
		return;
	case RTPCS_SDS_MODE_QSGMII:
		channels = 4;
		break;
	case RTPCS_SDS_MODE_100BASEX:
	case RTPCS_SDS_MODE_1000BASEX:
	case RTPCS_SDS_MODE_2500BASEX:
		channels = 1;
		break;
	default:
		return;
	}

	for (int channel = 0; channel < channels; channel++) {
		rtpcs_sds_write_bits(sds, page, 0x18, 2, 0, channel);
		rtpcs_sds_write_bits(sds, page, 0x3, 15, 8, 0x0);
		rtpcs_sds_write_bits(sds, page, 0x2, 15, 0, 0x0);
	}

	if (channels > 1) {
		rtpcs_sds_write_bits(sds, page, 0x0, 15, 0, 0x0);
		rtpcs_sds_write_bits(sds, page, 0x1, 15, 8, 0x0);
	}
}

static int rtpcs_93xx_sds_rxcal_ready(struct rtpcs_serdes *sds)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	u16 rx_idle_mask;
	int ret;

	switch (sds->hw_mode) {
	case RTPCS_SDS_MODE_10GBASER:
	case RTPCS_SDS_MODE_USXGMII:
	case RTPCS_SDS_MODE_XSGMII:
		break;
	default:
		return -EOPNOTSUPP;
	}

	rx_idle_mask = (sds == even_sds) ? RTL93XX_RX_IDLE_EVEN_LANE : RTL93XX_RX_IDLE_ODD_LANE;
	ret = rtpcs_sds_write_mask(even_sds, PAGE_WDIG, WDIG_REG02,
				   RTL93XX_DBGO_SEL_0, RTL93XX_DBGO_SEL_0_RX_STATUS);
	if (ret < 0)
		return ret;

	ret = rtpcs_sds_read(even_sds, PAGE_WDIG, WDIG_REG20);
	if (ret < 0)
		return ret;
	ret = !!(ret & rx_idle_mask);
	dev_dbg(sds->ctrl->dev, "SerDes %u: RX readiness: mode=%u RX_IDLE=%d (%s)\n",
		sds->id, sds->hw_mode, ret, ret ? "waiting" : "ready");
	return !ret;
}

int rtpcs_93xx_sds_10gr_link_status(struct rtpcs_serdes *sds, bool *latch_sts)
{
	int latch, link;

	/* Retain the SDK's double read of the RX link register. */
	link = rtpcs_sds_read(sds, PAGE_TGR_STD_1, TGR_STD_1_REG00);
	if (link < 0)
		return link;

	link = rtpcs_sds_read(sds, PAGE_TGR_STD_1, TGR_STD_1_REG00);
	if (link < 0)
		return link;

	/* Reading latched status clears any recorded link loss. */
	latch = rtpcs_sds_read(sds, PAGE_TGR_STD_0, TGR_STD_0_REG01);
	if (latch < 0)
		return latch;

	if (latch_sts)
		*latch_sts = !!(latch & RTL93XX_RX_LINK_LATCH);

	return (link & RTL93XX_10GBASE_R_T_RX_LINK) == RTL93XX_10GBASE_R_T_RX_LINK;
}

/* Caller holds ctrl->lock to serialize mode changes and SerDes access. */
int rtpcs_93xx_sds_rx_link_status(struct rtpcs_serdes *sds)
{
	switch (sds->hw_mode) {
	case RTPCS_SDS_MODE_10GBASER:
	case RTPCS_SDS_MODE_USXGMII:
		return rtpcs_93xx_sds_10gr_link_status(sds, NULL);
	case RTPCS_SDS_MODE_XSGMII:
		return sds->ops->get_xsgmii_link(sds);
	default:
		return -EOPNOTSUPP;
	}
}

/* Restore the baseline and calibrate again; calibration rearms the monitor */
int rtpcs_93xx_sds_rx_recover(struct rtpcs_serdes *sds)
{
	return sds->ops->post_config(sds, sds->hw_mode);
}

int rtpcs_93xx_sds_set_autoneg(struct rtpcs_serdes *sds, unsigned int neg_mode,
			       const unsigned long *advertising)
{
	u16 an_en, en_val;

	switch (sds->hw_mode) {
	case RTPCS_SDS_MODE_XSGMII:
		en_val = (neg_mode == PHYLINK_PCS_NEG_INBAND_ENABLED) ?
			 RTL93XX_SDS_FRC_AN_UNFORCED : RTL93XX_SDS_FRC_AN_FORCE_OFF;

		return rtpcs_sds_xsg_write_mask(sds, PAGE_SDS, SDS_REG02,
						RTL93XX_SDS_FRC_AN, en_val);

	case RTPCS_SDS_MODE_USXGMII:
		/* forced USXGMII link not supported yet, always turn on USXGMII-AN */
		an_en = RTL93XX_CFG_QHSG_AN_EN_CH0 | RTL93XX_CFG_QHSG_AN_EN_CH1 |
			RTL93XX_CFG_QHSG_AN_EN_CH2 | RTL93XX_CFG_QHSG_AN_EN_CH3;
		return rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_1, TGR_PRO_1_REG17,
					    an_en, an_en);

	default:
		return rtpcs_generic_sds_set_autoneg(sds, neg_mode, advertising);
	}
}

void rtpcs_93xx_sds_usxgmii_config(struct rtpcs_serdes *sds)
{
	u32 am_period = 0xa4;

	/*
	 * USXGMII and QHSGMII presumably share a functional block, hence the
	 * QHSG-named controls used here.
	 */

	/* undocumented; part of USXGMII patch sequences in the SDK */
	rtpcs_sds_write(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG00, 0x0000);
	rtpcs_sds_write(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG13, 0x0F00);
	rtpcs_sds_write(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG29, 0x0600);

	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_1, TGR_PRO_1_REG06,
			     RTL93XX_CFG_QHSG_TXCFG_MAC_CH0, 0x1401);
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_1, TGR_PRO_1_REG08,
			     RTL93XX_CFG_QHSG_TXCFG_MAC_CH1, 0x1401);
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_1, TGR_PRO_1_REG10,
			     RTL93XX_CFG_QHSG_TXCFG_MAC_CH2, 0x1401);
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_1, TGR_PRO_1_REG12,
			     RTL93XX_CFG_QHSG_TXCFG_MAC_CH3, 0x1401);

	/* USXGMII AN mode */
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_1, TGR_PRO_1_REG16, RTL93XX_CFG_QHSG_AN_OPC,
			     RTL93XX_CFG_QHSG_AN_OPC_STD);

	/* The suitable alignment-marker period depends on the PHY, set it on both ends */
	fwnode_property_read_u32(sds->fwnode, "realtek,usxgmii-am-period", &am_period);
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG18, RTL93XX_CFG_AM_INSERT_PERIOD,
			     am_period);

	/* Clear alignment-marker configuration registers. */
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG19,
			     RTL93XX_CFG_AM0_M1 | RTL93XX_CFG_AM0_M0, 0x0);
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG20,
			     RTL93XX_CFG_AM1_M0 | RTL93XX_CFG_AM0_M2, 0x0);
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG21,
			     RTL93XX_CFG_AM1_M2 | RTL93XX_CFG_AM1_M1, 0x0);
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG22,
			     RTL93XX_CFG_AM2_M1 | RTL93XX_CFG_AM2_M0, 0x0);
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG23,
			     RTL93XX_CFG_AM3_M0 | RTL93XX_CFG_AM2_M2, 0x0);
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG24,
			     RTL93XX_CFG_AM3_M2 | RTL93XX_CFG_AM3_M1, 0x0);

	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG14, RTL93XX_USXG_AN_TABLE,
			     RTL93XX_USXG_AN_TABLE);
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG29,
			     RTL93XX_USXG_SYNC_HEADER,
			     FIELD_PREP(RTL93XX_USXG_SYNC_HEADER, 0x1));

	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG03, RTL93XX_CFG_EEE_EN,
			     RTL93XX_CFG_EEE_EN);
}

int rtpcs_93xx_init(struct rtpcs_ctrl *ctrl)
{
	u32 model_info = 0;
	int rl_vid, val;

	regmap_read(ctrl->map, RTPCS_93XX_MODEL_NAME_INFO, &model_info);
	if (model_info & BIT(4))
		dev_warn(ctrl->dev, "ES chip variants may not work properly!\n");

	val = 0xa0000; /* CHIP_INFO_EN */
	regmap_write(ctrl->map, RTPCS_93XX_CHIP_INFO, val);
	regmap_read(ctrl->map, RTPCS_93XX_CHIP_INFO, &val);
	rl_vid = FIELD_GET(GENMASK(31, 28), val);

	if (rl_vid & BIT(0))
		ctrl->chip_version = RTPCS_CHIP_V2;

	val = 0;
	regmap_write(ctrl->map, RTPCS_93XX_CHIP_INFO, val);

	dev_dbg(ctrl->dev, "chip_version %u\n", ctrl->chip_version + 1);
	return 0;
}

static int rtpcs_93xx_sds_get_pll_config(struct rtpcs_serdes *sds, enum rtpcs_sds_pll_type pll,
					 enum rtpcs_sds_pll_speed *speed)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	int speed_val;

	/*
	 * PLL config is shared between adjacent SerDes in the even lane. Each SerDes defines
	 * what PLL it needs (ring or LC) while the PLL itself stores the current speed.
	 */

	speed_val = rtpcs_sds_read(even_sds, PAGE_ANA_MISC, ANA_MISC_REG18);
	if (speed_val < 0)
		return speed_val;

	if (pll == RTPCS_SDS_PLL_TYPE_LC)
		speed_val = FIELD_GET(RTL93XX_FRC_CMU_SPD_LC_VAL, speed_val);
	else
		speed_val = FIELD_GET(RTL93XX_FRC_CMU_SPD_RING_VAL, speed_val);
	*speed = (enum rtpcs_sds_pll_speed)speed_val;
	return 0;
}

static int rtpcs_93xx_sds_set_pll_config(struct rtpcs_serdes *sds, enum rtpcs_sds_pll_type pll,
					 enum rtpcs_sds_pll_speed speed)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	u16 mask, val;
	int ret;

	if (speed >= RTPCS_SDS_PLL_SPD_END)
		return -EINVAL;

	if (pll >= RTPCS_SDS_PLL_TYPE_END)
		return -EINVAL;

	if ((pll == RTPCS_SDS_PLL_TYPE_RING) && (speed == RTPCS_SDS_PLL_SPD_10000))
		return -EINVAL;

	/*
	 * A SerDes clock can either be taken from the low speed ring PLL or the high speed
	 * LC PLL. As it is unclear if disabling PLLs has any positive or negative effect,
	 * always activate both.
	 */
	mask = RTL93XX_FRC_CMU_EN_LC | RTL93XX_FRC_CMU_EN_RING;
	val = RTL93XX_FRC_CMU_EN_LC_FORCE_ON | RTL93XX_FRC_CMU_EN_RING_FORCE_ON;
	ret = rtpcs_sds_write_mask(even_sds, PAGE_ANA_MISC, ANA_MISC_REG18, mask, val);
	if (ret < 0)
		return ret;

	if (pll == RTPCS_SDS_PLL_TYPE_LC) {
		mask = RTL93XX_FRC_CMU_SPD_LC_ON | RTL93XX_FRC_CMU_SPD_LC_VAL;
		val = RTL93XX_FRC_CMU_SPD_LC_ON |
		      FIELD_PREP(RTL93XX_FRC_CMU_SPD_LC_VAL, speed);
	} else {
		mask = RTL93XX_FRC_CMU_SPD_RING_ON | RTL93XX_FRC_CMU_SPD_RING_VAL;
		val = RTL93XX_FRC_CMU_SPD_RING_ON |
		      FIELD_PREP(RTL93XX_FRC_CMU_SPD_RING_VAL, speed);
	}
	ret = rtpcs_sds_write_mask(even_sds, PAGE_ANA_MISC, ANA_MISC_REG18, mask, val);
	if (ret < 0)
		return ret;

	if (sds->ops->reset_cmu)
		ret = sds->ops->reset_cmu(sds, pll);

	return ret;
}

/* Override switch-core mode selection through the SerDes-local mode field. */
int rtpcs_93xx_sds_set_mode_override(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode)
{
	u16 prg_val;
	int raw;

	if (hw_mode >= RTPCS_SDS_MODE_MAX)
		return -EINVAL;

	raw = sds->ctrl->cfg->sds_hw_mode_vals[hw_mode];
	if (raw < 0)
		return -EOPNOTSUPP;

	prg_val = FIELD_PREP(RTL93XX_FRC_SDS_MD_VAL, raw) | RTL93XX_FRC_SDS_MD_ON;
	return rtpcs_sds_write_mask(sds, PAGE_WDIG, WDIG_REG09,
				    RTL93XX_FRC_SDS_MD_VAL | RTL93XX_FRC_SDS_MD_ON, prg_val);
}

static int rtpcs_93xx_sds_reconfigure_to_pll(struct rtpcs_serdes *sds,
					     enum rtpcs_sds_pll_type pll)
{
	enum rtpcs_sds_usxgmii_submode submode = sds->usxgmii_submode;
	enum rtpcs_sds_mode hw_mode = sds->hw_mode;
	enum rtpcs_sds_pll_speed speed;
	enum rtpcs_sds_pll_type old_pll;
	int power_ret, ret;

	if (pll >= RTPCS_SDS_PLL_TYPE_END)
		return -EINVAL;

	/* CMU allocation only requests migration to the other PLL. */
	old_pll = pll == RTPCS_SDS_PLL_TYPE_LC ? RTPCS_SDS_PLL_TYPE_RING : RTPCS_SDS_PLL_TYPE_LC;

	ret = rtpcs_93xx_sds_get_pll_config(sds, old_pll, &speed);
	if (ret < 0)
		return ret;

	ret = sds->ops->set_power_down(sds, true);
	if (ret < 0)
		return ret;

	/* Temporarily force the local SerDes OFF while reconfiguring the PLL. */
	ret = rtpcs_93xx_sds_set_mode_override(sds, RTPCS_SDS_MODE_OFF);
	if (ret < 0)
		goto out_power_up;

	rtpcs_sds_set_cached_mode(sds, RTPCS_SDS_MODE_OFF, RTPCS_SDS_USXGMII_SM_NONE);

	ret = rtpcs_93xx_sds_set_pll_config(sds, pll, speed);
	if (ret < 0)
		goto out_power_up;

	ret = sds->ops->set_pll_select(sds, hw_mode, pll);
	if (ret < 0)
		goto out_power_up;

	ret = rtpcs_sds_set_hw_mode(sds, hw_mode, submode);

out_power_up:
	power_ret = sds->ops->set_power_down(sds, false);

	return ret < 0 ? ret : power_ret;
}

int rtpcs_93xx_sds_config_cmu(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode)
{
	struct rtpcs_serdes *nb_sds = rtpcs_sds_get_neighbor(sds);
	enum rtpcs_sds_pll_speed speed, neighbor_speed;
	enum rtpcs_sds_pll_type pll, neighbor_pll;
	bool speed_changed = true;
	int ret;

	/*
	 * A SerDes pair on RTL93xx is driven by a shared CMU with two PLLs:
	 *
	 * - a low speed ring PLL which can generate signals of 1.25G and 3.125G for link
	 *   speeds of 1G/2.5G
	 * - a high speed LC PLL which can additionally generate a 10.3125G signal for
	 *   10G link speeds
	 *
	 * To drive the pair at different speeds, each SerDes must use its own PLL and we
	 * must wisely assign the PLLs to the SerDes based on their needs. The logic boils
	 * down to the following rules:
	 *
	 * - use ring PLL for slow 1G speeds
	 * - use LC PLL for fast 10G speeds
	 * - for 2.5G prefer ring over LC PLL
	 *
	 * For the case that we want to configure 10G speed but the LC PLL is already used
	 * by the neighbor SerDes and running with a slower speed, there's no way to avoid
	 * reconfiguration. The neighbor SerDes is reconfigured online to the ring PLL.
	 */

	if (hw_mode == RTPCS_SDS_MODE_OFF)
		return 0;

	ret = rtpcs_sds_select_pll_speed(hw_mode, &speed);
	if (ret < 0)
		return ret;

	if (nb_sds->hw_mode == RTPCS_SDS_MODE_OFF) {
		pll = (speed == RTPCS_SDS_PLL_SPD_10000) ? RTPCS_SDS_PLL_TYPE_LC
							 : RTPCS_SDS_PLL_TYPE_RING;
		goto pll_setup;
	}

	ret = nb_sds->ops->get_pll_select(nb_sds, &neighbor_pll);
	if (ret < 0)
		return ret;

	ret = rtpcs_93xx_sds_get_pll_config(nb_sds, neighbor_pll, &neighbor_speed);
	if (ret < 0)
		return ret;

	if (speed == neighbor_speed) {
		speed_changed = false;
		pll = neighbor_pll;
	} else if (neighbor_pll == RTPCS_SDS_PLL_TYPE_RING)
		pll = RTPCS_SDS_PLL_TYPE_LC;
	else if (speed == RTPCS_SDS_PLL_SPD_10000) {
		dev_info(sds->ctrl->dev,
			 "SerDes %d needs LC PLL, reconfigure SDS %d to use ring PLL\n",
			 sds->id, nb_sds->id);

		ret = rtpcs_93xx_sds_reconfigure_to_pll(nb_sds, RTPCS_SDS_PLL_TYPE_RING);
		if (ret < 0)
			return ret;

		pll = RTPCS_SDS_PLL_TYPE_LC;
	} else
		pll = RTPCS_SDS_PLL_TYPE_RING;

pll_setup:
	if (speed_changed) {
		ret = rtpcs_93xx_sds_set_pll_config(sds, pll, speed);
		if (ret < 0)
			return ret;
	}

	ret = sds->ops->set_pll_select(sds, hw_mode, pll);
	if (ret < 0)
		return ret;

	dev_dbg(sds->ctrl->dev, "SerDes %d using %s PLL for mode %d\n", sds->id,
		pll == RTPCS_SDS_PLL_TYPE_LC ? "LC" : "ring", hw_mode);
	return ret;
}

int rtpcs_93xx_sds_power_off(struct rtpcs_serdes *sds)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	struct rtpcs_serdes *nb_sds = rtpcs_sds_get_neighbor(sds);
	int ret;

	ret = sds->ops->deactivate(sds);
	if (ret)
		return ret;

	/* Release the shared CMU if both lanes of the pair are off. */
	if (nb_sds->hw_mode == RTPCS_SDS_MODE_OFF)
		return rtpcs_sds_write_mask(even_sds, PAGE_ANA_MISC, ANA_MISC_REG18,
					    RTL93XX_FRC_CMU_EN_LC | RTL93XX_FRC_CMU_EN_RING, 0);

	return 0;
}

static const s16 rtpcs_93xx_sds_usxgmii_submodes[RTPCS_SDS_USXGMII_SM_MAX] = {
	[RTPCS_SDS_USXGMII_SM_NONE]       = -1,
	[RTPCS_SDS_USXGMII_SM_10GSXGMII]  = RTPCS_93XX_SDS_USXGMII_SUBMODE_10GSX,
	[RTPCS_SDS_USXGMII_SM_10GDXGMII]  = RTPCS_93XX_SDS_USXGMII_SUBMODE_10GDX,
	[RTPCS_SDS_USXGMII_SM_10GQXGMII]  = RTPCS_93XX_SDS_USXGMII_SUBMODE_10GQX,
	[RTPCS_SDS_USXGMII_SM_5GSXGMII]   = RTPCS_93XX_SDS_USXGMII_SUBMODE_5GSX,
	[RTPCS_SDS_USXGMII_SM_5GDXGMII]   = RTPCS_93XX_SDS_USXGMII_SUBMODE_5GDX,
	[RTPCS_SDS_USXGMII_SM_2_5GSXGMII] = RTPCS_93XX_SDS_USXGMII_SUBMODE_2_5GSX,
};

int rtpcs_93xx_sds_apply_usxgmii_submode(struct rtpcs_serdes *sds,
					 enum rtpcs_sds_usxgmii_submode submode)
{
	s16 val = rtpcs_93xx_sds_usxgmii_submodes[submode];

	if (val < 0)
		return 0;

	if (!sds->swcore_regs.usxgmii_submode)
		return -EOPNOTSUPP;

	return regmap_field_write(sds->swcore_regs.usxgmii_submode, val);
}

int rtpcs_93xx_sds_set_swcore_mode(struct rtpcs_serdes *sds,
				   enum rtpcs_sds_mode hw_mode,
				   enum rtpcs_sds_usxgmii_submode submode)
{
	int ret;

	if (hw_mode != RTPCS_SDS_MODE_OFF) {
		ret = rtpcs_sds_write_mask(sds, PAGE_WDIG, WDIG_REG09,
					   RTL93XX_FRC_SDS_MD_ON, 0);
		if (ret)
			return ret;
	}

	ret = rtpcs_sds_set_swcore_mode(sds, hw_mode);
	if (ret)
		return ret;
	msleep(10);

	if (hw_mode == RTPCS_SDS_MODE_OFF)
		return rtpcs_93xx_sds_set_mode_override(sds, RTPCS_SDS_MODE_OFF);

	return rtpcs_93xx_sds_apply_usxgmii_submode(sds, submode);
}

void rtpcs_93xx_sds_fill_caps(struct rtpcs_serdes *sds)
{
	__set_bit(RTPCS_SDS_MODE_OFF, sds->supported_modes);

	switch (sds->type) {
	case RTPCS_SDS_TYPE_5G:
		__set_bit(RTPCS_SDS_MODE_QSGMII, sds->supported_modes);
		break;
	case RTPCS_SDS_TYPE_10G:
		__set_bit(RTPCS_SDS_MODE_SGMII, sds->supported_modes);
		__set_bit(RTPCS_SDS_MODE_XSGMII, sds->supported_modes);
		__set_bit(RTPCS_SDS_MODE_USXGMII, sds->supported_modes);

		__set_bit(RTPCS_SDS_MODE_100BASEX, sds->supported_modes);
		__set_bit(RTPCS_SDS_MODE_1000BASEX, sds->supported_modes);
		__set_bit(RTPCS_SDS_MODE_2500BASEX, sds->supported_modes);
		__set_bit(RTPCS_SDS_MODE_10GBASER, sds->supported_modes);
		break;
	case RTPCS_SDS_TYPE_UNKNOWN:
	default:
		break;
	}
}

int rtpcs_93xx_sds_get_cmu_page(enum rtpcs_sds_mode hw_mode)
{
	switch (hw_mode) {
	case RTPCS_SDS_MODE_SGMII:
	case RTPCS_SDS_MODE_100BASEX:
	case RTPCS_SDS_MODE_1000BASEX:
		return PAGE_ANA_1G2;
	case RTPCS_SDS_MODE_2500BASEX:
		return PAGE_ANA_3G1;
	case RTPCS_SDS_MODE_QSGMII:
		return PAGE_ANA_5G0;
	case RTPCS_SDS_MODE_XSGMII:
	case RTPCS_SDS_MODE_USXGMII:
	case RTPCS_SDS_MODE_10GBASER:
		return PAGE_ANA_10G;
	default:
		return -EOPNOTSUPP;
	}
}

void rtpcs_93xx_sds_arm_rxcal(struct rtpcs_serdes *sds, unsigned int delay_ms)
{
	lockdep_assert_held(&sds->ctrl->lock);

	sds->rxcal_tries = 0;
	WRITE_ONCE(sds->rx_phase, RTPCS_RX_PHASE_CALIBRATION);
	mod_delayed_work(system_dfl_wq, &sds->cali_work, msecs_to_jiffies(delay_ms));
}

void rtpcs_93xx_rx_cali_work_handler(struct work_struct *work)
{
	struct rtpcs_serdes *sds;
	int ret;

	sds = container_of(to_delayed_work(work), struct rtpcs_serdes, cali_work);

	mutex_lock(&sds->ctrl->lock);
	dev_dbg(sds->ctrl->dev,
		"SerDes %u: RX calibration worker entered, mode=%u phase=%u\n",
		sds->id, sds->hw_mode, sds->rx_phase);
	if (sds->rx_phase != RTPCS_RX_PHASE_CALIBRATION)
		goto unlock;

	ret = rtpcs_93xx_sds_rxcal_ready(sds);
	if (ret < 0)
		dev_err_ratelimited(sds->ctrl->dev, "SerDes %u: RX calibration readiness check failed: %d\n",
				    sds->id, ret);
	if (ret <= 0) {
		queue_delayed_work(system_dfl_wq, &sds->cali_work,
				   msecs_to_jiffies(RTPCS_RXCAL_POLL_MS));
		goto unlock;
	}

	sds->rxcal_tries++;
	ret = sds->ops->rx_calibrate(sds);
	dev_dbg(sds->ctrl->dev, "SerDes %u: RX calibration attempt %u/%u returned %d\n",
		sds->id, sds->rxcal_tries, RTPCS_RXCAL_MAX_TRIES, ret);
	if (ret < 0) {
		if (sds->rxcal_tries < RTPCS_RXCAL_MAX_TRIES) {
			queue_delayed_work(system_dfl_wq, &sds->cali_work,
					   msecs_to_jiffies(RTPCS_RXCAL_RETRY_MS));
			goto unlock;
		}
		dev_warn(sds->ctrl->dev, "SerDes %u: RX calibration did not pass after %u attempts: %d\n",
			 sds->id, sds->rxcal_tries, ret);
	}
	rtpcs_sds_arm_linkmon(sds);
unlock:
	mutex_unlock(&sds->ctrl->lock);
}
