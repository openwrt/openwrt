// SPDX-License-Identifier: GPL-2.0-or-later

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/mdio.h>

#include "pcs-rtl-otto.h"

#define RTPCS_838X_CPU_PORT			28
#define RTPCS_838X_SERDES_CNT			6
#define RTPCS_839X_CPU_PORT			52
#define RTPCS_839X_SERDES_CNT			14

static struct rtpcs_serdes *rtpcs_sds_get_odd(struct rtpcs_serdes *sds)
{
	u32 odd_sds = sds->id | 1;
	return &sds->ctrl->serdes[odd_sds];
}

/* RTL83XX */

static void rtpcs_83xx_sds_soft_reset(struct rtpcs_serdes *sds)
{
	rtpcs_sds_write_mask(sds, PAGE_SDS, SDS_REG03, RTL83XX_SOFT_RST, RTL83XX_SOFT_RST);
	rtpcs_sds_write_mask(sds, PAGE_SDS, SDS_REG03, RTL83XX_SOFT_RST, 0);
}

/* RTL838X */

/* RTL838X SDS_MODE_SEL field values */
static const s16 rtpcs_838x_sds_hw_mode_vals[RTPCS_SDS_MODE_MAX] = {
	[0 ... RTPCS_SDS_MODE_MAX - 1]	= -1,
	[RTPCS_SDS_MODE_1000BASEX]	= 0x4,
	[RTPCS_SDS_MODE_SGMII]		= 0x2,
	[RTPCS_SDS_MODE_QSGMII]		= 0x6,
};

static void rtpcs_838x_sds_patch_qsgmii(struct rtpcs_serdes *sds)
{
	bool is_even = (rtpcs_sds_get_even(sds) == sds);

	rtpcs_sds_write(sds, PAGE_SDS_EXT, 0x3, 0xf46d);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 0x2, 0x85fa);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 0x6, 0x20d8);

	rtpcs_sds_write(sds, PAGE_SDS_EXT, 10, is_even ? 0x58c7 : 0x80c7);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 17, is_even ? 0xb7c9 : 0x4208);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 18, is_even ? 0xab8e : 0xc208);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 11, 0x482);
	if (is_even)
		rtpcs_sds_write(sds, PAGE_SDS_EXT, 19, 0x24ab);

	rtpcs_sds_write(sds, PAGE_FIB, 25, 0x303);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 14, 0xfcc2);
}

static void rtpcs_838x_sds_patch_fiber(struct rtpcs_serdes *sds)
{
	bool is_even = rtpcs_sds_get_even(sds) == sds;

	rtpcs_sds_write(sds, PAGE_SDS_EXT, 2, 0x85fa);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 3, 0x00);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 4, 0xdccc);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 5, 0x00);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 6, is_even ? 0x20d8 : 0x3600);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 7, 0x03);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 8, 0x79aa);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 9, 0x8c64);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 10, 0xc3);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 11, 0x1482);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 17, 0xb7c9);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 18, 0xab8e);
	rtpcs_sds_write(sds, PAGE_FIB, 24, 0x14aa);
	rtpcs_sds_write(sds, PAGE_FIB, 25, 0x303);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 14, 0xf002);
	rtpcs_sds_write(sds, PAGE_FIB, 27, 0x4bf);
}

static void rtpcs_838x_sds_fill_caps(struct rtpcs_serdes *sds)
{
	__set_bit(RTPCS_SDS_MODE_OFF, sds->supported_modes);

	if (sds->id <= 4)
		__set_bit(RTPCS_SDS_MODE_QSGMII, sds->supported_modes);

	if (sds->id >= 4) {
		__set_bit(RTPCS_SDS_MODE_SGMII, sds->supported_modes);
		__set_bit(RTPCS_SDS_MODE_1000BASEX, sds->supported_modes);
	}
}

static int rtpcs_838x_sds_power(struct rtpcs_serdes *sds, bool power_on)
{
	u8 sds_id = sds->id;
	int ret;
	u8 val;

	val = power_on ? 0 : BIT(sds_id);

	ret = regmap_write_bits(sds->ctrl->map, RTPCS_838X_SDS_CFG_REG, BIT(sds_id), val);
	if (ret)
		return ret;

	if (sds_id >= 4)
		ret = regmap_write_bits(sds->ctrl->map, RTPCS_838X_SDS_CFG_REG,
					BIT(sds_id) << 2, val << 2); /* SDS*_PHY_MODE */

	return ret;
}

static int rtpcs_838x_sds_deactivate(struct rtpcs_serdes *sds)
{
	int ret;

	ret = rtpcs_838x_sds_power(sds, false);
	if (ret)
		return ret;

	ret = rtpcs_sds_write_mask(sds, PAGE_SDS, SDS_REG00,
				   RTL838X_SDS_EN_RX | RTL838X_SDS_EN_TX, 0);
	if (ret)
		return ret;

	return rtpcs_sds_write_mask(sds, PAGE_FIB, MII_BMCR, BMCR_PDOWN, BMCR_PDOWN);
}

static int rtpcs_838x_sds_activate(struct rtpcs_serdes *sds)
{
	int ret;

	rtpcs_83xx_sds_soft_reset(sds);

	ret = rtpcs_sds_write_mask(sds, PAGE_FIB, MII_BMCR, BMCR_PDOWN, 0);
	if (ret)
		return ret;

	ret = rtpcs_sds_write_mask(sds, PAGE_SDS, SDS_REG00,
				   RTL838X_SDS_EN_RX | RTL838X_SDS_EN_TX,
				   RTL838X_SDS_EN_RX | RTL838X_SDS_EN_TX);
	if (ret)
		return ret;

	return rtpcs_838x_sds_power(sds, true);
}

static int rtpcs_838x_sds_set_mode(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode,
				   enum rtpcs_sds_usxgmii_submode submode)
{
	u8 int_mode_shift, int_mode_val;
	int ret;

	ret = rtpcs_sds_set_swcore_mode(sds, hw_mode);
	if (ret)
		return ret;

	if (sds->id < 4)
		return 0;

	int_mode_shift = (sds->id == 5) ? 3 : 0;
	switch (hw_mode) {
	case RTPCS_SDS_MODE_1000BASEX:
		int_mode_val = 0x1;
		break;
	case RTPCS_SDS_MODE_SGMII:
		int_mode_val = 0x2;
		break;
	case RTPCS_SDS_MODE_QSGMII:
		int_mode_val = 0x5;
		break;
	default:
		return -EINVAL;
	}

	return regmap_write_bits(sds->ctrl->map, RTPCS_838X_INT_MODE_CTRL,
				 0x7 << int_mode_shift, int_mode_val << int_mode_shift);
}

static int rtpcs_838x_sds_config_hw_mode(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode)
{
	struct rtpcs_ctrl *ctrl = sds->ctrl;
	u8 sds_id = sds->id;

	rtpcs_sds_write(sds, PAGE_SDS, 1, 0xf00);
	usleep_range(1000, 2000);
	rtpcs_sds_write(sds, PAGE_SDS, 2, 0x7060);
	usleep_range(1000, 2000);

	if (sds_id >= 4) {
		rtpcs_sds_write(sds, PAGE_FIB, 30, 0x71e);
		usleep_range(1000, 2000);
		rtpcs_sds_write(sds, PAGE_SDS, 4, 0x74d);
		usleep_range(1000, 2000);
	}

	switch (hw_mode) {
	case RTPCS_SDS_MODE_1000BASEX:
		rtpcs_838x_sds_patch_fiber(sds);
		break;
	case RTPCS_SDS_MODE_QSGMII:
		rtpcs_838x_sds_patch_qsgmii(sds);
		break;
	default:
		break;
	}

	if (sds_id < 2) {
		/*
		 * These settings have to match to make QSGMII working.
		 * Testing showed that both variants work:
		 *   - CKREFBUF_S0S1 = 0xf + REG_CML_SEL = 0x1
		 *   - CKREFBUF_S0S1 = 0x0 + REG_CML_SEL = 0x0
		 */

		/* CKREFBUF_S0S1 */
		regmap_write_bits(ctrl->map, RTPCS_838X_PLL_CML_CTRL, 0xf, 0xf);
		rtpcs_sds_write_mask(sds, PAGE_SDS_EXT, SDS_EXT_REG03,
				     RTL838X_REG_CML_SEL, RTL838X_REG_CML_SEL);
	}

	rtpcs_sds_write(sds, PAGE_SDS_EXT, 0x9, 0x8e64);
	rtpcs_sds_write(sds, PAGE_SDS_EXT, 0x9, 0x8c64);

	return 0;
}

static int rtpcs_838x_sds_probe(struct rtpcs_serdes *sds)
{
	u8 lsb = (5 - sds->id) * 5;
	int ret;

	sds->type = RTPCS_SDS_TYPE_5G;

	rtpcs_838x_sds_fill_caps(sds);

	/*
	 * SDS_MODE_SEL packs 5-bit fields in reverse order: SDS 0 at [25:29],
	 * SDS 5 at [0:4].
	 */
	ret = rtpcs_sds_alloc_field(sds, &sds->swcore_regs.mode,
				    RTPCS_838X_SDS_MODE_SEL, lsb, lsb + 4);
	if (ret)
		return ret;

	INIT_DELAYED_WORK(&sds->linkmon_work, rtpcs_sds_linkmon_work_handler);

	return devm_add_action_or_reset(sds->ctrl->dev, rtpcs_sds_cancel_rx_work, sds);
}

static int rtpcs_838x_init(struct rtpcs_ctrl *ctrl)
{
	int ret;

	/* power off and reset all SerDes */
	ret = regmap_write(ctrl->map, RTPCS_838X_SDS_CFG_REG, 0x3f);
	if (ret)
		return ret;

	return regmap_write(ctrl->map, RTPCS_838X_RST_GLB_CTRL_0, 0x10); /* SW_SERDES_RST */
}

/* The SDK trusts the QSGMII lane sync only from the second and third of three reads */
static int rtpcs_838x_sds_rx_link_status(struct rtpcs_serdes *sds)
{
	int val;

	if (sds->hw_mode != RTPCS_SDS_MODE_QSGMII)
		return -EOPNOTSUPP;

	for (int i = 0; i < 3; i++) {
		val = rtpcs_sds_read(sds, PAGE_SDS_EXT, SDS_EXT_REG29);
		if (val < 0)
			return val;
		if (i && (val & RTL838X_QSG_LINK_STS) != RTL838X_QSG_LINK_STS)
			return 0;
	}

	return 1;
}

/* The SerDes reset of the SDK's QSGMII watchdog */
static int rtpcs_838x_sds_rx_recover(struct rtpcs_serdes *sds)
{
	static const u16 ext0_seq[] = { 0x4040, 0x4740, 0x47c0, 0x4000 };
	int ret;

	ret = rtpcs_sds_write_mask(sds, PAGE_SDS_EXT, SDS_EXT_REG09,
				   RTL838X_RX_EN_SELF, RTL838X_RX_EN_SELF);
	if (!ret)
		ret = rtpcs_sds_write_mask(sds, PAGE_SDS_EXT, SDS_EXT_REG09,
					   RTL838X_RX_EN_SELF, 0);
	for (int i = 0; !ret && i < ARRAY_SIZE(ext0_seq); i++)
		ret = rtpcs_sds_write(sds, PAGE_SDS_EXT, 0x0, ext0_seq[i]);
	if (ret)
		return ret;

	rtpcs_83xx_sds_soft_reset(sds);

	ret = rtpcs_sds_write_mask(sds, PAGE_SDS, SDS_REG00,
				   RTL838X_SDS_EN_RX | RTL838X_SDS_EN_TX, 0);
	if (!ret)
		ret = rtpcs_sds_write_mask(sds, PAGE_SDS, SDS_REG00,
					   RTL838X_SDS_EN_RX | RTL838X_SDS_EN_TX,
					   RTL838X_SDS_EN_RX | RTL838X_SDS_EN_TX);
	if (ret)
		return ret;

	rtpcs_sds_arm_linkmon(sds);
	return 0;
}

static int rtpcs_838x_sds_post_config(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode)
{
	if (hw_mode == RTPCS_SDS_MODE_QSGMII)
		rtpcs_sds_arm_linkmon(sds);

	/*
	 * Run a switch queue reset after the first start of a SerDes. This recovers ports that
	 * were already connected during boot and will not pass traffic. Sometimes the bug can
	 * be seen in registers INGR_DBG_REG0-INGR_DBG_REG2 but this is quite erratic. The SDK
	 * seems to have no issues because it starts all SerDes then PHYs and runs a queue reset
	 * finally during NIC start.
	 *
	 * Of course this is totally wrong here and should be part of the DSA driver. But
	 * implementing it over there requires more tricks than this (e.g. delayed work).
	 */
	if (!sds->first_start)
		return 0;

	return regmap_write(sds->ctrl->map, RTPCS_838X_RST_GLB_CTRL_0, 0x4);
}

/* RTL839X */

static const s16 rtpcs_839x_sds_hw_mode_vals[RTPCS_SDS_MODE_MAX] = {
	[0 ... RTPCS_SDS_MODE_MAX - 1]  = -1,
	[RTPCS_SDS_MODE_OFF]            = 0x0,
	[RTPCS_SDS_MODE_100BASEX]       = 0x8,
	[RTPCS_SDS_MODE_1000BASEX]      = 0x7,
	[RTPCS_SDS_MODE_SGMII]          = 0x7,
	[RTPCS_SDS_MODE_QSGMII]         = 0x6,
};

static void rtpcs_839x_sds_reset(struct rtpcs_serdes *sds)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	struct rtpcs_serdes *odd_sds = rtpcs_sds_get_odd(sds);

	/* FIXME: The reset sequence seems to break some of the 5G SerDes
	 * though the SDK is calling it for all SerDes during init. Until
	 * this is solved, skip reset.
	 */
	if (sds->type == RTPCS_SDS_TYPE_5G)
		return;

	if (sds->type == RTPCS_SDS_TYPE_10G) {
		rtpcs_sds_write_bits(odd_sds, PAGE_ANA_10G_EXT, 0x1d, 3, 0, 0x5);
		msleep(500);
		rtpcs_sds_write_bits(odd_sds, PAGE_ANA_10G_EXT, 0x1d, 3, 0, 0xf);
		rtpcs_sds_write_bits(odd_sds, PAGE_ANA_10G_EXT, 0x1d, 3, 0, 0x0);

		rtpcs_sds_write_bits(even_sds, PAGE_ANA_10G, 0x10, 3, 3, 0x0);
		rtpcs_sds_write_bits(even_sds, PAGE_ANA_10G_EXT, 0x0, 15, 15, 0x1);
		msleep(100);
		rtpcs_sds_write_bits(even_sds, PAGE_ANA_10G_EXT, 0x0, 15, 15, 0x0);
	} else {
		rtpcs_sds_write(odd_sds, PAGE_ANA_1G2_EXT, 0x1, 0x0050);
		rtpcs_sds_write(odd_sds, PAGE_ANA_1G2_EXT, 0x1, 0x00f0);
		rtpcs_sds_write(odd_sds, PAGE_ANA_1G2_EXT, 0x1, 0x0000);

		rtpcs_sds_write_bits(sds, PAGE_ANA_1G2, 0x14, 0, 0, 0x0);
		rtpcs_sds_write_bits(sds, PAGE_ANA_1G2, 0x14, 9, 9, 0x1);
		msleep(100);
		rtpcs_sds_write_bits(sds, PAGE_ANA_1G2, 0x14, 9, 9, 0x0);
	}

	rtpcs_83xx_sds_soft_reset(even_sds);
	rtpcs_83xx_sds_soft_reset(odd_sds);
}

static void rtpcs_839x_sds_fill_caps(struct rtpcs_serdes *sds)
{
	__set_bit(RTPCS_SDS_MODE_OFF, sds->supported_modes);

	if (sds->id <= 12)
		__set_bit(RTPCS_SDS_MODE_QSGMII, sds->supported_modes);

	if (sds->id >= 12) {
		__set_bit(RTPCS_SDS_MODE_SGMII, sds->supported_modes);
		__set_bit(RTPCS_SDS_MODE_100BASEX, sds->supported_modes);
		__set_bit(RTPCS_SDS_MODE_1000BASEX, sds->supported_modes);
	}
}

static int rtpcs_839x_sds_probe(struct rtpcs_serdes *sds)
{
	u8 id = sds->id;
	bool is_even = id % 2 == 0;
	u8 lsb = (id % 8) * 4;
	int ret;

	ret = rtpcs_sds_alloc_field(sds, &sds->swcore_regs.mode,
				    RTPCS_839X_MAC_SERDES_IF_CTRL + (id / 8) * 4,
				    lsb, lsb + 3);
	if (ret)
		return ret;

	if (id == 8 || id == 9 || id == 12 || id == 13)
		sds->type = RTPCS_SDS_TYPE_10G;
	else
		sds->type = RTPCS_SDS_TYPE_5G;

	rtpcs_839x_sds_fill_caps(sds);

	/*
	 * This function is quite "mystic". It has been taken over from the vendor SDK function
	 * rtl839x_serdes_patch_init(). There is not much documentation about it but one could
	 * lookup the fields from the field headers. The 5G SerDes seem to work out of the box
	 * so only setup the 10G SerDes for now.
	 */
	if (sds->type == RTPCS_SDS_TYPE_5G)
		return 0;

	/* Part 1: register setup */
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x0, 0x5800);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x1, 0x4000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x2, is_even ? 0x5400 : 0x5000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x3, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x4, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x5, 0x4000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x6, 0x4000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x7, 0xffff);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x8, 0xffff);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x9, 0x806f);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0xa, 0x0004);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0xb, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0xc, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0xd, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0xe, 0x0a00);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0xf, 0x2000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x10, 0xf00e);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x11, is_even ? 0xf04a : 0xfdab);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x12, is_even ? 0x97b3 : 0x96ea);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x13, 0x5318);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x14, 0x0f03);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x15, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x16, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x17, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x18, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x19, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x1a, 0xffff);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x1b, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x1c, 0x1203);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x1d, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x1e, 0xa052);
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x1f, 0x9a00);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x0, 0x00f5);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x1, 0xf000);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x2, is_even ? 0x41ff : 0x4079);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x3, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x4, is_even ? 0x39ff : 0x93fa);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x5, 0x3340);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x6, is_even ? 0x40aa : 0x4280);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x7, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x8, 0x801f);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x9, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0xa, 0x619c);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0xb, 0xffed);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0xc, 0x29ff);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0xd, 0x29ff);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0xe, is_even ? 0x4e10 : 0x4c50);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0xf, is_even ? 0x4e10 : 0x4c50);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x10, 0x0000);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x11, 0x0000);
	rtpcs_sds_write(sds, PAGE_SDS, 0xc, 0x08ec);
	if (!is_even)
		rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x1f, 0x003f);

	/* Part 2: register bit patching (contains some "reset flips") */
	rtpcs_sds_write_bits(sds, PAGE_SDS, 0x7, 14, 14, 0x0001);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x9, 15, 0, 0x417f);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x1c, 9, 9, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x1c, 12, 10, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x1c, 5, 3, 0x0005);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x1c, 8, 6, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x1c, 2, 0, 0x0002);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x1, 15, 0, 0xc440);
	if (is_even)
		rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x6, 3, 3, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x5, 15, 0, 0x8000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x6, 15, 0, 0x8000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0xa, 15, 0, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x1e, 15, 0, 0x0002);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x1f, 15, 0, 0xbe00);
	if (is_even) {
		rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0xe, 10, 10, 0x0000);
		rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0xf, 10, 10, 0x0000);
		rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0xe, 14, 14, 0x0000);
		rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0xf, 14, 14, 0x0000);
	}
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x10, 5, 5, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x9, 8, 8, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x3, 15, 12, 0x000f);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x1f, 13, 12, 0x0003);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x1f, 11, 9, 0x0007);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x1, 15, 15, 0x0001);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x1, 14, 14, 0x0001);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x1, 13, 13, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x1, 12, 12, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x1, 11, 9, 0x0002);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x1, 8, 6, 0x0002);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x1, 5, 3, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x1, 2, 0, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0xc, 9, 9, 0x0001);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0xd, 9, 9, 0x0001);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x8, 5, 5, 0x0001);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x8, 6, 6, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x1c, 15, 15, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x10, 15, 12, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x13, 4, 4, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x13, 9, 9, 0x0000);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x13, 3, 0, 0x0008);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0x13, 8, 5, 0x0008);

	return 0;
}

static int rtpcs_839x_init(struct rtpcs_ctrl *ctrl)
{
	/* reset all SerDes once after patching has been applied before */
	for (int sds_id = 0; sds_id < ctrl->cfg->serdes_count; sds_id += 2)
		rtpcs_839x_sds_reset(&ctrl->serdes[sds_id]);

	return 0;
}

static int rtpcs_839x_sds_deactivate(struct rtpcs_serdes *sds)
{
	return rtpcs_sds_write_mask(sds, PAGE_FIB, MII_BMCR, BMCR_PDOWN, BMCR_PDOWN);
}

static int rtpcs_839x_sds_activate(struct rtpcs_serdes *sds)
{
	rtpcs_839x_sds_reset(sds);
	return rtpcs_sds_write_mask(sds, PAGE_FIB, MII_BMCR, BMCR_PDOWN, 0);
}

static int rtpcs_839x_sds_config_hw_mode(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode)
{
	/* TODO: proper setup of 100Base-X, 1000Base-X and SGMII needed */
	if (hw_mode == RTPCS_SDS_MODE_100BASEX ||
	    hw_mode == RTPCS_SDS_MODE_1000BASEX ||
	    hw_mode == RTPCS_SDS_MODE_SGMII)
		dev_warn(sds->ctrl->dev,
			 "SerDes %u: mode setup is incomplete; relying on bootloader pre-setup\n",
			 sds->id);

	return 0;
}

static int rtpcs_839x_sds_set_mode(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode,
				   enum rtpcs_sds_usxgmii_submode submode)
{
	/* USXGMII not supported, thus no submode handling */
	return rtpcs_sds_set_swcore_mode(sds, hw_mode);
}

static const struct rtpcs_sds_ops rtpcs_838x_sds_ops = {
	.read			= rtpcs_generic_sds_op_read,
	.write			= rtpcs_generic_sds_op_write,
	.write_mask		= rtpcs_generic_sds_op_write_mask,
	.set_autoneg		= rtpcs_generic_sds_set_autoneg,
	.restart_autoneg	= rtpcs_generic_sds_restart_autoneg,
	.deactivate		= rtpcs_838x_sds_deactivate,
	.activate		= rtpcs_838x_sds_activate,
	.config_hw_mode		= rtpcs_838x_sds_config_hw_mode,
	.set_hw_mode		= rtpcs_838x_sds_set_mode,
	.post_config		= rtpcs_838x_sds_post_config,
	.rx_link_status		= rtpcs_838x_sds_rx_link_status,
	.rx_recover		= rtpcs_838x_sds_rx_recover,
};

const struct rtpcs_config rtpcs_838x_cfg = {
	.cpu_port		= RTPCS_838X_CPU_PORT,
	.mac_link_dup_sts	= RTPCS_838X_MAC_LINK_DUP_STS,
	.mac_link_spd_sts	= RTPCS_838X_MAC_LINK_SPD_STS,
	.mac_link_spd_bits	= RTPCS_83XX_MAC_LINK_SPD_BITS,
	.mac_link_sts		= RTPCS_838X_MAC_LINK_STS,
	.mac_rx_pause_sts	= RTPCS_838X_MAC_RX_PAUSE_STS,
	.mac_tx_pause_sts	= RTPCS_838X_MAC_TX_PAUSE_STS,
	.serdes_count		= RTPCS_838X_SERDES_CNT,
	.pcs_ops		= &rtpcs_pcs_ops,
	.sds_ops		= &rtpcs_838x_sds_ops,
	.phy_page		= PAGE_FIB,
	.sds_hw_mode_vals	= rtpcs_838x_sds_hw_mode_vals,
	.init			= rtpcs_838x_init,
	.sds_probe		= rtpcs_838x_sds_probe,
};

static const struct rtpcs_sds_ops rtpcs_839x_sds_ops = {
	.read			= rtpcs_generic_sds_op_read,
	.write			= rtpcs_generic_sds_op_write,
	.write_mask		= rtpcs_generic_sds_op_write_mask,
	.set_autoneg		= rtpcs_generic_sds_set_autoneg,
	.restart_autoneg	= rtpcs_generic_sds_restart_autoneg,
	.deactivate		= rtpcs_839x_sds_deactivate,
	.activate		= rtpcs_839x_sds_activate,
	.config_hw_mode		= rtpcs_839x_sds_config_hw_mode,
	.set_hw_mode		= rtpcs_839x_sds_set_mode,
};

const struct rtpcs_config rtpcs_839x_cfg = {
	.cpu_port		= RTPCS_839X_CPU_PORT,
	.mac_link_dup_sts	= RTPCS_839X_MAC_LINK_DUP_STS,
	.mac_link_spd_sts	= RTPCS_839X_MAC_LINK_SPD_STS,
	.mac_link_spd_bits	= RTPCS_83XX_MAC_LINK_SPD_BITS,
	.mac_link_sts		= RTPCS_839X_MAC_LINK_STS,
	.mac_rx_pause_sts	= RTPCS_839X_MAC_RX_PAUSE_STS,
	.mac_tx_pause_sts	= RTPCS_839X_MAC_TX_PAUSE_STS,
	.serdes_count		= RTPCS_839X_SERDES_CNT,
	.pcs_ops		= &rtpcs_pcs_ops,
	.sds_ops		= &rtpcs_839x_sds_ops,
	.phy_page		= PAGE_FIB,
	.sds_hw_mode_vals	= rtpcs_839x_sds_hw_mode_vals,
	.init			= rtpcs_839x_init,
	.sds_probe		= rtpcs_839x_sds_probe,
};
