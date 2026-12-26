// SPDX-License-Identifier: GPL-2.0-or-later

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/mdio.h>
#include <linux/phy/phy-common-props.h>

#include "pcs-rtl-otto.h"

#define RTPCS_931X_RXCAL_START_MS		50
#define RTPCS_931X_CPU_PORT			56
#define RTPCS_931X_SERDES_CNT			14
#define RTPCS_931X_MUX_CHANNELS			4

/* RTL931X */

static int rtpcs_931x_sds_get_xsgmii_link(struct rtpcs_serdes *sds)
{
	enum rtpcs_page page;
	int val;

	for (int i = 0; i < 2; i++) {
		page = i ? DIGI_2(PAGE_SDS_EXT) : DIGI_1(PAGE_SDS_EXT);
		val = rtpcs_sds_read(sds, page, SDS_EXT_REG29);
		if (val < 0)
			return val;
		if ((val & RTL93XX_XSG_LINK_STS) != RTL93XX_XSG_LINK_STS)
			return 0;
	}

	return 1;
}

/*
 * The SerDes MDIO driver maps page regions to different background SerDes.
 * 0x00 - 0x3f	analog SDS
 * 0x40 - 0x7f	digital SDS 1
 * 0x80 - 0xbf	digital SDS 2
 *
 * An XSG write operates on digital SDS 1 and digital SDS 2. Map that to the
 * page ranges accordingly.
 */
static int rtpcs_931x_sds_op_xsg_write_mask(struct rtpcs_serdes *sds, enum rtpcs_page page,
					    int regnum, u16 mask, u16 value)
{
	int ret;

	ret = __rtpcs_sds_write_mask(sds->ctrl, sds->id, DIGI_1(page), regnum, mask, value);
	if (ret)
		return ret;

	return __rtpcs_sds_write_mask(sds->ctrl, sds->id, DIGI_2(page), regnum, mask, value);
}

/* Hold the controller mutex across shared debug selection and readback. */
static int rtpcs_931x_sds_rxeq_set_debug(struct rtpcs_serdes *sds, unsigned int dbg_sel)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	int ret;

	ret = rtpcs_sds_write_mask(even_sds, PAGE_WDIG, WDIG_REG02, RTL93XX_DBGO_SEL_0,
				   (sds == even_sds) ? RTL931X_DBGO_SEL_0_RXEQ_EVEN_LANE
						     : RTL931X_DBGO_SEL_0_RXEQ_ODD_LANE);
	if (ret < 0)
		return ret;

	ret = rtpcs_sds_write_bits(sds, PAGE_ANA_COM, 0x0, 2, 2, 0x1);
	if (ret < 0)
		return ret;

	return rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG21,
				    RTL931X_RX_DEBUG_SEL,
				    FIELD_PREP(RTL931X_RX_DEBUG_SEL, dbg_sel));
}

static int rtpcs_931x_sds_rxeq_leq_set_adapt(struct rtpcs_serdes *sds, bool enable)
{
	return rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG13,
				    RTL931X_RXEQ_LEQ_MANUAL_EN,
				    enable ? 0 : RTL931X_RXEQ_LEQ_MANUAL_EN);
}

static int rtpcs_931x_sds_rxeq_leq_set_coef(struct rtpcs_serdes *sds, unsigned int gain)
{
	return rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG13,
				    RTL931X_RXEQ_LEQ_INIT,
				    FIELD_PREP(RTL931X_RXEQ_LEQ_INIT, gain));
}

static int rtpcs_931x_sds_rxeq_leq_get_coef(struct rtpcs_serdes *sds)
{
	int ret, gray;

	ret = rtpcs_931x_sds_rxeq_set_debug(sds, RTL931X_RX_DEBUG_SEL_LEQ);
	if (ret < 0)
		return ret;
	usleep_range(1000, 2000);

	gray = rtpcs_sds_read(sds, PAGE_WDIG, WDIG_REG20);
	if (gray < 0)
		return gray;

	return rtpcs_gray_to_binary(FIELD_GET(RTL93XX_RXEQ_COEF_LEQ_GRAY, gray));
}

static int rtpcs_931x_sds_rxeq_tap_get(struct rtpcs_serdes *sds, unsigned int tap_id,
				       int *tap_even, int *tap_odd)
{
	int ret, val;
	u16 sel;

	if (tap_id > 4)
		return -EINVAL;

	ret = rtpcs_931x_sds_rxeq_set_debug(sds, RTL931X_RX_DEBUG_SEL_COEF);
	if (ret < 0)
		return ret;

	sel = FIELD_PREP(RTL931X_RX_COEF_SEL, RTL931X_RX_COEF_SEL_TAP_EVEN(tap_id));
	ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG20, RTL931X_RX_COEF_SEL, sel);
	if (ret < 0)
		return ret;
	usleep_range(1000, 2000);

	val = rtpcs_sds_read(sds, PAGE_WDIG, WDIG_REG20);
	if (val < 0)
		return val;

	*tap_even = rtpcs_sign_mag_decode(FIELD_GET(RTL93XX_RXEQ_COEF_TAPX, val), 5);

	if (tap_id > 0) {
		sel = FIELD_PREP(RTL931X_RX_COEF_SEL, RTL931X_RX_COEF_SEL_TAP_ODD(tap_id));
		ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG20,
					   RTL931X_RX_COEF_SEL, sel);
		if (ret < 0)
			return ret;
		usleep_range(1000, 2000);

		val = rtpcs_sds_read(sds, PAGE_WDIG, WDIG_REG20);
		if (val < 0)
			return val;

		*tap_odd = rtpcs_sign_mag_decode(FIELD_GET(RTL93XX_RXEQ_COEF_TAPX, val), 5);
	}

	return 0;
}

static int rtpcs_931x_sds_rxeq_tap_set_value(struct rtpcs_serdes *sds, unsigned int tap_id,
					     int tap_even, int tap_odd)
{
	u16 even_val, odd_val;
	enum rtpcs_page page;
	int reg;

	even_val = FIELD_PREP(RTL931X_TAPX_INIT_EVEN, rtpcs_sign_mag_encode(tap_even, 5));

	if (tap_id == 0)
		return rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG28,
					    RTL931X_TAPX_INIT_EVEN, even_val);

	switch (tap_id) {
	case 1:
		page = PAGE_ANA_10G;
		reg = ANA_RATE_REG29;
		break;
	case 2:
		page = PAGE_ANA_10G;
		reg = ANA_RATE_REG31;
		break;
	case 3:
		page = PAGE_ANA_10G_EXT;
		reg = ANA_RATE_EXT_REG00;
		break;
	case 4:
		page = PAGE_ANA_10G_EXT;
		reg = ANA_RATE_EXT_REG01;
		break;
	default:
		return -EINVAL;
	}

	odd_val = FIELD_PREP(RTL931X_TAPX_INIT_ODD, rtpcs_sign_mag_encode(tap_odd, 5));

	return rtpcs_sds_write_mask(sds, page, reg,
				    RTL931X_TAPX_INIT_ODD | RTL931X_TAPX_INIT_EVEN,
				    odd_val | even_val);
}

static int rtpcs_931x_sds_rxeq_tap_set_adapt(struct rtpcs_serdes *sds, unsigned int tap_id,
					     bool enable)
{
	if (tap_id > 4)
		return -EINVAL;

	return rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG15,
				    RTL931X_LOAD_IN_INIT_TAP(tap_id),
				    enable ? 0 : RTL931X_LOAD_IN_INIT_TAP(tap_id));
}

static int rtpcs_931x_sds_rxeq_vth_set_value(struct rtpcs_serdes *sds, unsigned int vth_p,
					     unsigned int vth_n)
{
	u16 val;

	val = FIELD_PREP(RTL931X_VTHP_INIT, vth_p) | FIELD_PREP(RTL931X_VTHN_INIT, vth_n);

	return rtpcs_sds_write_mask(sds, PAGE_ANA_10G_EXT, ANA_RATE_EXT_REG18,
				    RTL931X_VTHP_INIT | RTL931X_VTHN_INIT, val);
}

static int rtpcs_931x_sds_rxeq_vth_set_adapt(struct rtpcs_serdes *sds, bool enable)
{
	return rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG15, RTL931X_LOAD_IN_INIT_VTH,
				    enable ? 0 : RTL931X_LOAD_IN_INIT_VTH);
}

static int rtpcs_931x_sds_rxeq_vth_get(struct rtpcs_serdes *sds, unsigned int *vth_p,
				       unsigned int *vth_n)
{
	int ret, val;

	ret = rtpcs_931x_sds_rxeq_set_debug(sds, RTL931X_RX_DEBUG_SEL_COEF);
	if (ret < 0)
		return ret;

	ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG20, RTL931X_RX_COEF_SEL,
				   FIELD_PREP(RTL931X_RX_COEF_SEL, RTL931X_RX_COEF_SEL_VTH));
	if (ret < 0)
		return ret;
	usleep_range(1000, 2000);

	val = rtpcs_sds_read(sds, PAGE_WDIG, WDIG_REG20);
	if (val < 0)
		return val;

	*vth_p = FIELD_GET(RTL931X_RXEQ_COEF_VTHP, val);
	*vth_n = FIELD_GET(RTL931X_RXEQ_COEF_VTHN, val);
	return 0;
}

/* Restore the default calibration selection and manual LEQ/DFE baseline. */
static int rtpcs_931x_sds_rxcal_init(struct rtpcs_serdes *sds)
{
	rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG14,
			     RTL931X_RXCAL_SEL, RTL931X_RXCAL_SEL_DEFAULT);

	rtpcs_931x_sds_rxeq_leq_set_adapt(sds, false);
	rtpcs_931x_sds_rxeq_leq_set_coef(sds, 0);
	/* bits [1:0] are undocumented but part of the known-good reset value */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, ANA_RATE_REG13, 1, 0, 0x0);

	/* Force manual mode before loading coefficients so adaptation cannot overwrite them. */
	rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG15,
			     RTL931X_LOAD_IN_INIT_ALL, RTL931X_LOAD_IN_INIT_ALL);

	rtpcs_931x_sds_rxeq_tap_set_value(sds, 0, 0x1e, 0);
	rtpcs_931x_sds_rxeq_tap_set_value(sds, 1, 0, 0);
	rtpcs_931x_sds_rxeq_tap_set_value(sds, 2, 0, 0);
	rtpcs_931x_sds_rxeq_tap_set_value(sds, 3, 0, 0);
	rtpcs_931x_sds_rxeq_tap_set_value(sds, 4, 0, 0);

	rtpcs_931x_sds_rxeq_vth_set_value(sds, 0xa, 0xa);
	/* bits [15:12] and [3:0] are undocumented but part of the known-good reset value */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, ANA_RATE_EXT_REG18, 15, 12, 0x0);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, ANA_RATE_EXT_REG18, 3, 0, 0xa);

	return 0;
}

static int rtpcs_931x_sds_set_clock_enabled(struct rtpcs_serdes *sds, bool enabled)
{
	u32 en_val = enabled ? 0 : RTPCS_931X_GATED_SDS_CLK(sds->id);

	return regmap_write_bits(sds->ctrl->map,
				 RTPCS_931X_PS_SERDES_OFF_MODE_CTRL_ADDR,
				 RTPCS_931X_GATED_SDS_CLK(sds->id), en_val);
}

static int rtpcs_931x_sds_set_power_down(struct rtpcs_serdes *sds, bool down)
{
	int ret;

	ret = rtpcs_93xx_sds_set_analog_power_down(sds, down);
	if (ret)
		return ret;

	return rtpcs_931x_sds_set_clock_enabled(sds, !down);
}

static int rtpcs_931x_sds_set_mode(struct rtpcs_serdes *sds,
				   enum rtpcs_sds_mode hw_mode,
				   enum rtpcs_sds_usxgmii_submode submode)
{
	int ret;

	if (hw_mode == RTPCS_SDS_MODE_OFF || hw_mode == RTPCS_SDS_MODE_XSGMII)
		return rtpcs_93xx_sds_set_swcore_mode(sds, hw_mode, submode);

	switch (hw_mode) {
	case RTPCS_SDS_MODE_SGMII:
	case RTPCS_SDS_MODE_100BASEX:
	case RTPCS_SDS_MODE_1000BASEX:
	case RTPCS_SDS_MODE_10GBASER:
		rtpcs_93xx_sds_sym_err_clear(sds, hw_mode);
		break;
	default:
		break;
	}

	ret = rtpcs_93xx_sds_set_swcore_mode(sds, RTPCS_SDS_MODE_OFF, RTPCS_SDS_USXGMII_SM_NONE);
	if (ret)
		return ret;

	ret = rtpcs_93xx_sds_set_mode_override(sds, hw_mode);
	if (ret)
		return ret;

	return rtpcs_93xx_sds_apply_usxgmii_submode(sds, submode);
}

static int rtpcs_931x_sds_deactivate(struct rtpcs_serdes *sds)
{
	int ret;

	ret = rtpcs_93xx_sds_set_analog_power_down(sds, true);
	if (ret)
		return ret;

	ret = rtpcs_sds_write_mask(sds, DIGI_1(PAGE_WDIG), WDIG_REG01, RTL931X_STOP_GLI_CLK,
				   RTL931X_STOP_GLI_CLK);
	if (ret)
		return ret;

	ret = rtpcs_931x_sds_set_clock_enabled(sds, false);
	if (ret)
		return ret;

	return rtpcs_931x_sds_set_mode(sds, RTPCS_SDS_MODE_OFF, RTPCS_SDS_USXGMII_SM_NONE);
}

static int rtpcs_931x_sds_activate(struct rtpcs_serdes *sds)
{
	int ret;

	if (sds->hw_mode != RTPCS_SDS_MODE_USXGMII &&
	    sds->hw_mode != RTPCS_SDS_MODE_10GBASER) {
		ret = rtpcs_sds_write_mask(sds, DIGI_1(PAGE_WDIG), WDIG_REG01,
					   RTL931X_STOP_GLI_CLK, 0x0);
		if (ret)
			return ret;
	}

	ret = rtpcs_93xx_sds_set_analog_power_down(sds, false);
	if (ret)
		return ret;

	return rtpcs_931x_sds_set_clock_enabled(sds, true);
}

static void rtpcs_931x_sds_10g_ana_pre(struct rtpcs_serdes *sds)
{
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x12, 0x2740);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x0, 15, 12, 0x0);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x2, 0x2010);
}

static void rtpcs_931x_sds_10g_ana_post(struct rtpcs_serdes *sds)
{
	rtpcs_sds_write(sds, PAGE_ANA_10G, 0x12, 0x27c0);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G_EXT, 0x0, 15, 12, 0xc);
	rtpcs_sds_write(sds, PAGE_ANA_10G_EXT, 0x2, 0x6010);
}

static void rtpcs_931x_sds_rx_reset(struct rtpcs_serdes *sds)
{
	if (sds->type != RTPCS_SDS_TYPE_10G)
		return;

	rtpcs_931x_sds_10g_ana_pre(sds);
	rtpcs_sds_write_mask(sds, PAGE_ANA_MISC, ANA_MISC_REG00, RTL93XX_FRC_RX_EN,
			     RTL93XX_FRC_RX_EN_FORCE_OFF);

	rtpcs_931x_sds_10g_ana_post(sds);
	rtpcs_sds_write_mask(sds, PAGE_ANA_MISC, ANA_MISC_REG00, RTL93XX_FRC_RX_EN,
			     RTL93XX_FRC_RX_EN_FORCE_ON);
	msleep(50);
}

/*
 * rtpcs_931x_sds_rxcal_leq_adapt() - RX calibration for PHY-attached ports.
 *
 * Vendor SDK: _phy_rtl9310_leq_adapt(). Used whenever the port has an
 * external PHY attached, regardless of hw_mode - the PHY performs its own
 * equalization, so this only resets LEQ and releases it back into
 * auto-adapt. No TAP/VTH involvement.
 */
static int rtpcs_931x_sds_rxcal_leq_adapt(struct rtpcs_serdes *sds)
{
	rtpcs_931x_sds_rxeq_leq_set_coef(sds, 0);
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, ANA_RATE_REG13, 1, 0, 0x0);   /* undocumented */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, ANA_RATE_REG13, 13, 13, 0x0); /* undocumented */

	/* Disable DFE auto-adaptation on the 5G analog block. */
	rtpcs_sds_write_mask(sds, PAGE_ANA_5G0, ANA_RATE_REG15,
			     RTL931X_LOAD_IN_INIT_ALL, RTL931X_LOAD_IN_INIT_ALL);

	rtpcs_931x_sds_rxeq_leq_set_adapt(sds, false);
	rtpcs_931x_sds_rx_reset(sds);
	rtpcs_931x_sds_rxeq_leq_set_adapt(sds, true);
	msleep(100);

	dev_dbg(sds->ctrl->dev, "SerDes %u LEQ = %#x\n", sds->id,
		rtpcs_931x_sds_rxeq_leq_get_coef(sds));

	return 0;
}

/*
 * rtpcs_931x_sds_rxcal_fiber_adapt() - RX calibration for 10G fiber.
 *
 * Only used for 10GBase-R fiber; calibration not needed for fiber running
 * on slower speeds.
 *
 * Deviates from the vendor SDK's retry shape which is considerably tighter
 * (3 symbol error rechecks, 150ms delay, exact-0 target). symErr's field
 * (8 bits wide) has been observed reading a saturated 0xff right after
 * rx_reset(), which looks like "link hasn't relocked yet" rather than a
 * genuine error count. Thus, recheck more times with more patience per
 * check instead (no reset in between, so a settling link isn't interrupted),
 * and tolerate a small nonzero symbol-error count rather than requiring
 * exactly 0.
 */
static int rtpcs_931x_sds_rxcal_fiber_adapt(struct rtpcs_serdes *sds)
{
	unsigned int vth_p = 0, vth_n = 0, sum_p = 0, sum_n = 0;
	int i, link = 0, samples = 0, symerr = -1;
	struct device *dev = sds->ctrl->dev;

	/* per-port calibration offset in the SDK, kept 0 here */
	rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0xc, 14, 10, 0x0);

	/* let VTH + TAP0 auto-adapt run and settle before sampling/forcing values */
	rtpcs_931x_sds_rxeq_tap_set_adapt(sds, 0, true);
	rtpcs_931x_sds_rxeq_vth_set_adapt(sds, true);
	msleep(200);

	/* average several samples instead of trusting one possibly-noisy read */
	for (i = 0; i < 10; i++) {
		unsigned int p, n;

		if (rtpcs_931x_sds_rxeq_vth_get(sds, &p, &n) == 0) {
			sum_p += p;
			sum_n += n;
			samples++;
		}
		usleep_range(10000, 11000);
	}

	if (samples > 0) {
		vth_p = DIV_ROUND_CLOSEST(sum_p, samples);
		vth_n = DIV_ROUND_CLOSEST(sum_n, samples);
	} else {
		/* fallback baseline */
		vth_p = vth_n = 0xa;
		dev_warn(dev, "SerDes %u failed to read auto-adapted VTH\n", sds->id);
	}

	dev_dbg(dev, "SerDes %u VTH = %#x/%#x\n", sds->id, vth_p, vth_n);

	rtpcs_931x_sds_rxeq_tap_set_value(sds, 0, 31, 0);
	rtpcs_931x_sds_rxeq_tap_set_adapt(sds, 0, false);
	rtpcs_931x_sds_rxeq_vth_set_value(sds, vth_p, vth_n);
	rtpcs_931x_sds_rxeq_vth_set_adapt(sds, false);

	rtpcs_931x_sds_rx_reset(sds);

	/* let DFE TAP1-4 auto-adapt continuously */
	for (i = 1; i <= 4; i++)
		rtpcs_931x_sds_rxeq_tap_set_adapt(sds, i, true);

	for (i = 0; i < 8; i++) {
		rtpcs_93xx_sds_sym_err_clear(sds, RTPCS_SDS_MODE_10GBASER);
		msleep(300);
		symerr = rtpcs_93xx_sds_sym_err_get(sds, RTPCS_SDS_MODE_10GBASER);
		if (symerr < 0) {
			dev_err(dev, "SerDes %u: RX calibration symbol-error read failed: %d\n",
				sds->id, symerr);
			return symerr;
		}
		link = rtpcs_93xx_sds_10gr_link_status(sds, NULL);
		if (link < 0) {
			dev_err(dev, "SerDes %u: RX calibration link-status read failed: %d\n",
				sds->id, link);
			return link;
		}

		/*
		 * symErr also reads 0 with no signal at all, not just a clean
		 * link - don't trust it without link confirming there's
		 * actually something being decoded.
		 */
		if (link && symerr <= 5) {
			dev_dbg(dev, "SerDes %u fiber RX calibration OK (check %d, symErr=0x%x)\n",
				sds->id, i + 1, symerr);
			return 0;
		}
	}

	dev_warn(dev, "SerDes %u fiber RX calibration failed after %d checks: linkUp=%d symErr=0x%x\n",
		 sds->id, i, link, symerr);
	return link ? -EIO : -ENOLINK;
}

/*
 * rtpcs_931x_sds_rxcal_dac_adapt() - RX calibration for 10G DAC.
 *
 * LEQ and DFE TAP1-4 remain adaptive, while VTH is selected using the
 * adapted TAP0 value and TAP0 is finally forced to 31. Run the sweep
 * before requiring link, so a cable needing VTH/TAP0 training can acquire
 * it. Only a stable, clean receive interval qualifies; the worker restores
 * the baseline on failure.
 */
static int rtpcs_931x_sds_rxcal_dac_adapt(struct rtpcs_serdes *sds)
{
	int i, leq = 0, link = 0, ret, symerr = -1, tap0, vth = 0xa;
	struct device *dev = sds->ctrl->dev;
	bool latch_sts = false;

	dev_dbg(dev, "SerDes %u DAC RX calibration...\n", sds->id);

	/* Undocumented setting applied before releasing LEQ adaptation. */
	ret = rtpcs_sds_write_bits(sds, PAGE_ANA_10G, ANA_RATE_REG13, 13, 13, 0x0);
	if (ret < 0)
		return ret;

	rtpcs_931x_sds_rx_reset(sds);

	ret = rtpcs_931x_sds_rxeq_leq_set_adapt(sds, true);
	if (ret < 0)
		return ret;
	msleep(200);

	for (i = 5; i <= 10; i++) {
		ret = rtpcs_931x_sds_rxeq_vth_set_value(sds, i, i);
		if (ret < 0)
			return ret;

		ret = rtpcs_931x_sds_rxeq_tap_set_adapt(sds, 0, true);
		if (ret < 0)
			return ret;

		/* Allow TAP0 adaptation to settle before readback. */
		usleep_range(5000, 6000);
		ret = rtpcs_931x_sds_rxeq_tap_get(sds, 0, &tap0, NULL);
		if (ret < 0)
			return ret;

		vth = i;
		dev_dbg(dev, "SerDes %u DAC VTH = %#x, TAP0 = %d\n", sds->id, vth, tap0);
		if (tap0 >= 15 && tap0 <= 31)
			break;
	}

	ret = rtpcs_931x_sds_rxeq_tap_set_value(sds, 0, 31, 0);
	if (ret < 0)
		return ret;
	ret = rtpcs_931x_sds_rxeq_tap_set_adapt(sds, 0, false);
	if (ret < 0)
		return ret;

	rtpcs_931x_sds_rx_reset(sds);

	/* Keep DFE TAP1-4 adapting continuously. */
	for (i = 1; i <= 4; i++) {
		ret = rtpcs_931x_sds_rxeq_tap_set_adapt(sds, i, true);
		if (ret < 0)
			return ret;
	}

	/* Clear historical latched-low status before the first observation window. */
	ret = rtpcs_93xx_sds_10gr_link_status(sds, NULL);
	if (ret < 0)
		return ret;

	for (i = 0; i < 8; i++) {
		rtpcs_93xx_sds_sym_err_clear(sds, RTPCS_SDS_MODE_10GBASER);
		msleep(300);
		symerr = rtpcs_93xx_sds_sym_err_get(sds, RTPCS_SDS_MODE_10GBASER);
		if (symerr < 0)
			return symerr;

		link = rtpcs_93xx_sds_10gr_link_status(sds, &latch_sts);
		if (link < 0)
			return link;

		leq = rtpcs_931x_sds_rxeq_leq_get_coef(sds);
		if (leq < 0)
			return leq;

		dev_dbg(dev,
			"SerDes %u DAC check %d: linkUp=%d latch_sts=%d LEQ=%d symErr=0x%x\n",
			sds->id, i + 1, link, latch_sts, leq, symerr);
		if (latch_sts && link && leq < 20 && symerr <= 5) {
			dev_dbg(dev,
				"SerDes %u DAC RX calibration OK: LEQ=%#x VTH=%#x\n",
				sds->id, leq, vth);
			return 0;
		}
	}

	dev_dbg(dev,
		"SerDes %u DAC RX calibration did not pass: linkUp=%d latch_sts=%d LEQ=%d symErr=0x%x\n",
		sds->id, link, latch_sts, leq, symerr);
	return link ? -EIO : -ENOLINK;
}

static int rtpcs_931x_sds_get_pll_select(struct rtpcs_serdes *sds, enum rtpcs_sds_pll_type *pll)
{
	int cmu_page, pll_sel;

	cmu_page = rtpcs_93xx_sds_get_cmu_page(sds->hw_mode);
	if (cmu_page < 0)
		return cmu_page;

	pll_sel = rtpcs_sds_read(sds, cmu_page, ANA_RATE_REG07);
	if (pll_sel < 0)
		return pll_sel;

	*pll = (enum rtpcs_sds_pll_type)FIELD_GET(RTL931X_CMU_SEL, pll_sel);
	return 0;
}

static int rtpcs_931x_sds_set_pll_select(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode,
					 enum rtpcs_sds_pll_type pll)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	u16 force_mask, value_mask, val;
	int cmu_page, ret;

	cmu_page = rtpcs_93xx_sds_get_cmu_page(hw_mode);
	if (cmu_page < 0)
		return cmu_page;

	/*
	 * Preserve the SDK's shared frc_lc_mode controls; their role on RTL931x
	 * is unclear. The actual PLL selector is in the per-lane CMU page.
	 */
	force_mask = (sds == even_sds) ? RTL93XX_FRC_LC_MODE_EVEN :
					 RTL93XX_FRC_LC_MODE_ODD;
	value_mask = (sds == even_sds) ? RTL93XX_FRC_LC_MODE_VAL_EVEN :
					 RTL93XX_FRC_LC_MODE_VAL_ODD;
	val = force_mask;
	if (pll == RTPCS_SDS_PLL_TYPE_LC)
		val |= value_mask;

	ret = rtpcs_sds_write_mask(even_sds, PAGE_ANA_MISC, ANA_MISC_REG18,
				   force_mask | value_mask, val);
	if (ret < 0)
		return ret;

	return rtpcs_sds_write_mask(sds, cmu_page, ANA_RATE_REG07, RTL931X_CMU_SEL,
				    FIELD_PREP(RTL931X_CMU_SEL, pll));
}

static int rtpcs_931x_sds_config_polarity(struct rtpcs_serdes *sds, unsigned int tx_pol,
					  unsigned int rx_pol)
{
	u8 rx_val = (rx_pol == PHY_POL_INVERT) ? 1 : 0;
	u8 tx_val = (tx_pol == PHY_POL_INVERT) ? 1 : 0;
	u32 val;
	int ret;

	/* 10gr_*_inv */
	val = FIELD_PREP(RTL93XX_TGR2_CFG_INV_HSO, tx_val) |
	      FIELD_PREP(RTL93XX_TGR2_CFG_INV_HSI, rx_val);
	ret = rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG02,
				   RTL93XX_TGR2_CFG_INV_HSO | RTL93XX_TGR2_CFG_INV_HSI, val);
	if (ret)
		return ret;

	/* xsg_*_inv */
	val = FIELD_PREP(RTL_OTTO_INV_HSI, rx_val) | FIELD_PREP(RTL_OTTO_INV_HSO, tx_val);
	return rtpcs_sds_xsg_write_mask(sds, PAGE_SDS, SDS_REG00,
					RTL_OTTO_INV_HSI | RTL_OTTO_INV_HSO, val);
}

static const struct rtpcs_sds_tx_config rtpcs_931x_sds_tx_cfg_v1[] = {
	{ .pre_amp = 0x00, .main_amp = 0x10, .post_amp = 0x06 },
	{ .pre_amp = 0x00, .main_amp = 0x10, .post_amp = 0x06 },
	{ .pre_amp = 0x00, .main_amp = 0x10 },
	{ .pre_amp = 0x00, .main_amp = 0x10 },
	{ .pre_amp = 0x00, .main_amp = 0x10 },
	{ .pre_amp = 0x00, .main_amp = 0x10 },
	{ .pre_amp = 0x03, .main_amp = 0x0d },
	{ .pre_amp = 0x03, .main_amp = 0x0d },
	{ .pre_amp = 0x03, .main_amp = 0x0d },
	{ .pre_amp = 0x03, .main_amp = 0x0d },
	{ .pre_amp = 0x03, .main_amp = 0x0f },
	{ .pre_amp = 0x03, .main_amp = 0x0f },
};
static const struct rtpcs_sds_tx_config rtpcs_931x_sds_tx_cfg_v2[] = {
	{ .pre_amp = 0x00, .main_amp = 0x0e, .post_amp = 0x03 },
	{ .pre_amp = 0x00, .main_amp = 0x0e },
	{ .pre_amp = 0x00, .main_amp = 0x10 },
	{ .pre_amp = 0x00, .main_amp = 0x0c },
	{ .pre_amp = 0x00, .main_amp = 0x0b },
	{ .pre_amp = 0x03, .main_amp = 0x09 },
	{ .pre_amp = 0x03, .main_amp = 0x09 },
	{ .pre_amp = 0x03, .main_amp = 0x0b },
	{ .pre_amp = 0x03, .main_amp = 0x0d },
	{ .pre_amp = 0x00, .main_amp = 0x0d },
	{ .pre_amp = 0x03, .main_amp = 0x0e },
	{ .pre_amp = 0x03, .main_amp = 0x0e, .post_amp = 0x02 },
};
static const struct rtpcs_sds_tx_config rtpcs_931x_sds_tx_cfg_sdac = { /* short DACs */
	.pre_amp = 0x00, .main_amp = 0x1a, .post_amp = 0x04
};
static const struct rtpcs_sds_tx_config rtpcs_931x_sds_tx_cfg_ldac = { /* long DACs */
	.pre_amp = 0x00, .main_amp = 0x10, .post_amp = 0x14
};

static int rtpcs_931x_sds_config_tx_amps(struct rtpcs_serdes *sds, u8 pre_amp, u8 main_amp,
					 u8 post_amp)
{
	u16 cfg_val, en_val = 0;
	int ret;

	cfg_val = FIELD_PREP(RTL931X_POST_AMP, post_amp) |
		  FIELD_PREP(RTL931X_MAIN_AMP, main_amp) |
		  FIELD_PREP(RTL931X_PRE_AMP, pre_amp);
	ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG01,
				   RTL931X_POST_AMP | RTL931X_MAIN_AMP | RTL931X_PRE_AMP, cfg_val);
	if (ret < 0)
		return ret;

	/* enable/disable pre + post amp, main amp has no enable bit so seems always active */
	if (post_amp)
		en_val |= RTL931X_POST_AMP_EN;
	if (pre_amp)
		en_val |= RTL931X_PRE_AMP_EN;

	return rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG00,
				    RTL931X_POST_AMP_EN | RTL931X_PRE_AMP_EN, en_val);
}

static int rtpcs_931x_sds_config_attachment(struct rtpcs_serdes *sds,
					    enum rtpcs_sds_attachment attachment,
					    enum rtpcs_sds_mode hw_mode)
{
	struct rtpcs_serdes *even_sds = rtpcs_sds_get_even(sds);
	const struct rtpcs_sds_tx_config *tx_cfg;
	bool use_dac_tuning, is_10g_mode;
	int ret;

	if (sds->type != RTPCS_SDS_TYPE_10G)
		return 0;

	is_10g_mode = hw_mode == RTPCS_SDS_MODE_10GBASER ||
		      hw_mode == RTPCS_SDS_MODE_XSGMII ||
		      hw_mode == RTPCS_SDS_MODE_USXGMII;

	rtpcs_sds_write_mask(sds, PAGE_ANA_MISC, ANA_MISC_REG00, RTL93XX_FRC_CMU_EN,
			     RTL93XX_FRC_CMU_EN_FORCE_ON);
	rtpcs_sds_write_mask(sds, PAGE_ANA_MISC, ANA_MISC_REG00, RTL93XX_FRC_V2ANALOG,
			     RTL93XX_FRC_V2ANALOG_FORCE_OFF);

	if (is_10g_mode) {
		rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG14,
				     RTL931X_RXCAL_SEL, RTL931X_RXCAL_SEL_DEFAULT);

		rtpcs_931x_sds_10g_ana_pre(sds);

		rtpcs_sds_write_bits(sds, PAGE_ANA_10G, 0xf, 5, 0,
				     (attachment == RTPCS_SDS_ATTACH_FIBER) ? 0x2 : 0x4);
	}

	rtpcs_sds_write_bits(sds, PAGE_ANA_5G0, 0x12, 7, 6, 0x1);

	/* DAC-specific tuning is only defined for 10GBase-R. */
	use_dac_tuning = hw_mode == RTPCS_SDS_MODE_10GBASER &&
			 (attachment == RTPCS_SDS_ATTACH_DAC_SHORT ||
			  attachment == RTPCS_SDS_ATTACH_DAC_LONG);

	rtpcs_sds_write(sds, PAGE_ANA_COM, 0x19, use_dac_tuning ? 0xf0a5 : 0xf0f0);
	rtpcs_sds_write_mask(sds, PAGE_TGR_PRO_0, TGR_PRO_0_REG13, RTL93XX_CFG_LINKDW_SEL,
			     use_dac_tuning ? RTL93XX_CFG_LINKDW_SEL_DAC :
					      RTL93XX_CFG_LINKDW_SEL_NON_DAC);

	if (is_10g_mode) {
		if (use_dac_tuning)
			tx_cfg = (attachment == RTPCS_SDS_ATTACH_DAC_SHORT) ?
				 &rtpcs_931x_sds_tx_cfg_sdac : &rtpcs_931x_sds_tx_cfg_ldac;
		else if (sds->ctrl->chip_version == RTPCS_CHIP_V2)
			tx_cfg = &rtpcs_931x_sds_tx_cfg_v2[sds->id - 2];
		else
			tx_cfg = &rtpcs_931x_sds_tx_cfg_v1[sds->id - 2];

		rtpcs_sds_write(even_sds, PAGE_ANA_10G, 0x8,
				use_dac_tuning ? 0x02a0 : 0x0294);

		ret = rtpcs_931x_sds_config_tx_amps(sds, tx_cfg->pre_amp, tx_cfg->main_amp,
						    tx_cfg->post_amp);
		if (ret)
			return ret;

		rtpcs_931x_sds_10g_ana_post(sds);
	}

	rtpcs_sds_write_mask(sds, PAGE_ANA_MISC, ANA_MISC_REG00, RTL93XX_FRC_V2ANALOG,
			     RTL93XX_FRC_V2ANALOG_UNFORCED);
	rtpcs_sds_write_bits(sds, PAGE_ANA_5G0, 0x12, 7, 6, 0x3);

	rtpcs_sds_write_mask(sds, PAGE_ANA_MISC, ANA_MISC_REG00, RTL93XX_FRC_CMU_EN,
			     RTL93XX_FRC_CMU_EN_FORCE_OFF);
	rtpcs_sds_write_mask(sds, PAGE_ANA_MISC, ANA_MISC_REG00, RTL93XX_FRC_CMU_EN,
			     RTL93XX_FRC_CMU_EN_FORCE_ON);

	/* clear pending SerDes RX idle interrupt flag */
	return regmap_write_bits(sds->ctrl->map, RTPCS_931X_ISR_SERDES_RXIDLE,
				 BIT(sds->id - 2), BIT(sds->id - 2));
}

static int rtpcs_931x_sds_rx_calibrate(struct rtpcs_serdes *sds)
{
	int ret;

	if (sds->hw_mode != RTPCS_SDS_MODE_XSGMII)
		rtpcs_931x_sds_rxcal_init(sds);

	switch (sds->attachment) {
	case RTPCS_SDS_ATTACH_PHY:
		ret = rtpcs_931x_sds_rxcal_leq_adapt(sds);
		break;

	case RTPCS_SDS_ATTACH_FIBER:
		ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG14,
					   RTL931X_RXCAL_SEL, RTL931X_RXCAL_SEL_FIBER);
		if (ret < 0) {
			dev_err(sds->ctrl->dev, "SerDes %u: RX calibration selection failed: %d\n",
				sds->id, ret);
			break;
		}
		ret = rtpcs_931x_sds_rxcal_fiber_adapt(sds);
		break;

	case RTPCS_SDS_ATTACH_DAC_SHORT:
	case RTPCS_SDS_ATTACH_DAC_LONG:
		ret = rtpcs_sds_write_mask(sds, PAGE_ANA_10G, ANA_RATE_REG14,
					   RTL931X_RXCAL_SEL, RTL931X_RXCAL_SEL_DAC);
		if (ret < 0) {
			dev_err(sds->ctrl->dev, "SerDes %u: DAC RX calibration selection failed: %d\n",
				sds->id, ret);
			break;
		}
		ret = rtpcs_931x_sds_rxcal_dac_adapt(sds);
		break;

	default:
		return -EOPNOTSUPP;
	}

	if (ret < 0 && sds->hw_mode != RTPCS_SDS_MODE_XSGMII)
		rtpcs_931x_sds_rxcal_init(sds);
	return ret;
}

/* Apply acquisition defaults and defer calibration until RX is ready. */
static int rtpcs_931x_sds_post_config(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode)
{
	bool needs_rxcal;

	if (sds->type != RTPCS_SDS_TYPE_10G || sds->attachment == RTPCS_SDS_ATTACH_NONE)
		return 0;
	if (hw_mode != RTPCS_SDS_MODE_10GBASER &&
	    hw_mode != RTPCS_SDS_MODE_XSGMII &&
	    hw_mode != RTPCS_SDS_MODE_USXGMII)
		return 0;

	needs_rxcal = sds->attachment == RTPCS_SDS_ATTACH_PHY ||
		      hw_mode == RTPCS_SDS_MODE_10GBASER;
	if (needs_rxcal)
		WRITE_ONCE(sds->rx_phase, RTPCS_RX_PHASE_CALIBRATION);

	if (hw_mode != RTPCS_SDS_MODE_XSGMII)
		rtpcs_931x_sds_rxcal_init(sds);

	if (!needs_rxcal)
		return 0;

	rtpcs_93xx_sds_arm_rxcal(sds, RTPCS_931X_RXCAL_START_MS);

	return 0;
}

static int rtpcs_931x_sds_config_hw_mode(struct rtpcs_serdes *sds,
					 enum rtpcs_sds_mode hw_mode)
{
	switch (hw_mode) {
	case RTPCS_SDS_MODE_OFF:
		break;

	case RTPCS_SDS_MODE_100BASEX:
	case RTPCS_SDS_MODE_1000BASEX:
		rtpcs_sds_write_mask(sds, DIGI_1(PAGE_FIB_EXT), FIB_EXT_REG19,
				     RTL931X_CFG_TX_MODE, 0);
		rtpcs_sds_write_mask(sds, DIGI_1(PAGE_SDS), SDS_REG04,
				     RTL931X_CFG_EN_LINK_FIB1G,
				     hw_mode == RTPCS_SDS_MODE_1000BASEX ?
				     RTL931X_CFG_EN_LINK_FIB1G : 0);
		break;

	case RTPCS_SDS_MODE_2500BASEX:
		rtpcs_sds_write_bits(sds, DIGI_1(PAGE_SDS_EXT), 0x14, 8, 8, 1);
		break;

	case RTPCS_SDS_MODE_10GBASER:
		/* configure 10GR fiber mode=1 */
		rtpcs_sds_write_bits(sds, PAGE_WDIG, 0xb, 1, 1, 1);
		break;

	case RTPCS_SDS_MODE_SGMII:
		rtpcs_sds_write_bits(sds, PAGE_ANA_1G2, 0x9, 15, 15, 0);
		break;

	case RTPCS_SDS_MODE_XSGMII:
		rtpcs_sds_xsg_write_mask(sds, PAGE_SDS, 0xe, BIT(12), BIT(12));
		break;

	case RTPCS_SDS_MODE_USXGMII:
		rtpcs_93xx_sds_usxgmii_config(sds);
		break;

	case RTPCS_SDS_MODE_QSGMII:
	default:
		return -ENOTSUPP;
	}

	return rtpcs_93xx_sds_config_cmu(sds, hw_mode);
}

/*
 * RTL931x MAC groups follow the SerDes and must be enabled before link-up
 * to avoid link failures or packet corruption, especially with USXGMII/XSGMII.
 * Enable all groups; unused MACs/reserved bits are harmless. Initialization
 * lives here because the DSA driver has no SerDes awareness.
 */
static int rtpcs_931x_init_mac_groups(struct rtpcs_ctrl *ctrl)
{
	static const u32 mac_group_regs[] = {
		RTPCS_931X_MAC_GROUP0_1_CTRL,
		RTPCS_931X_MAC_GROUP2_3_CTRL,
		RTPCS_931X_MAC_GROUP4_CTRL,
		RTPCS_931X_MAC_GROUP5_CTRL,
		RTPCS_931X_MAC_GROUP6_7_CTRL,
		RTPCS_931X_MAC_GROUP8_11_CTRL,
	};
	int ret;

	for (int i = 0; i < ARRAY_SIZE(mac_group_regs); i++) {
		ret = regmap_write(ctrl->map, mac_group_regs[i], 0xffffffff);
		if (ret)
			return ret;
	}

	return 0;
}

struct rtpcs_931x_mux_config {
	u64 ports;
	u32 mux0;
	u32 mux1;
};

static const struct rtpcs_931x_mux_config rtpcs_931x_qxgmii_mux[] = {
	[2] = {
		.ports = BIT_ULL(4) | BIT_ULL(5),
		.mux0 = RTPCS_931X_P4_GMII_SEL_SDS2_CH2 | RTPCS_931X_P5_GMII_SEL_SDS2_CH3,
		.mux1 = RTPCS_931X_SDS2_CH2_GMII_SEL_MAC4 | RTPCS_931X_SDS2_CH3_GMII_SEL_MAC5,
	},
	[3] = {
		.ports = BIT_ULL(12) | BIT_ULL(13),
		.mux0 = RTPCS_931X_P12_GMII_SEL_SDS3_CH2 | RTPCS_931X_P13_GMII_SEL_SDS3_CH3,
		.mux1 = RTPCS_931X_SDS3_CH2_GMII_SEL_MAC12 | RTPCS_931X_SDS3_CH3_GMII_SEL_MAC13,
	},
	[4] = {
		.ports = BIT_ULL(20) | BIT_ULL(21),
		.mux0 = RTPCS_931X_P20_GMII_SEL_SDS4_CH2 | RTPCS_931X_P21_GMII_SEL_SDS4_CH3,
		.mux1 = RTPCS_931X_SDS4_CH2_GMII_SEL_MAC20 | RTPCS_931X_SDS4_CH3_GMII_SEL_MAC21,
	},
	[5] = {
		.ports = BIT_ULL(28) | BIT_ULL(29),
		.mux0 = RTPCS_931X_P28_GMII_SEL_SDS5_CH2 | RTPCS_931X_P29_GMII_SEL_SDS5_CH3,
		.mux1 = RTPCS_931X_SDS5_CH2_GMII_SEL_MAC28 | RTPCS_931X_SDS5_CH3_GMII_SEL_MAC29,
	},
	[6] = {
		.ports = BIT_ULL(36) | BIT_ULL(37),
		.mux0 = RTPCS_931X_P36_GMII_SEL_SDS6_CH2 | RTPCS_931X_P37_GMII_SEL_SDS6_CH3,
		.mux1 = RTPCS_931X_SDS6_CH2_GMII_SEL_MAC36 | RTPCS_931X_SDS6_CH3_GMII_SEL_MAC37,
	},
	[7] = {
		.ports = BIT_ULL(44) | BIT_ULL(45),
		.mux0 = RTPCS_931X_P44_GMII_SEL_SDS7_CH2 | RTPCS_931X_P45_GMII_SEL_SDS7_CH3,
		.mux1 = RTPCS_931X_SDS7_CH2_GMII_SEL_MAC44 | RTPCS_931X_SDS7_CH3_GMII_SEL_MAC45,
	},
	[8] = {
		.ports = BIT_ULL(50),
		.mux1 = RTPCS_931X_P50_GMII_SEL_SDS8_CH2,
	},
	[9] = {
		.ports = BIT_ULL(42) | BIT_ULL(43) | BIT_ULL(46) | BIT_ULL(47),
		.mux0 = RTPCS_931X_P42_GMII_SEL_SDS9_CH0 | RTPCS_931X_P43_GMII_SEL_SDS9_CH1 |
			RTPCS_931X_P46_GMII_SEL_SDS9_CH2 | RTPCS_931X_P47_GMII_SEL_SDS9_CH3,
		.mux1 = RTPCS_931X_SDS9_CH0_GMII_SEL_MAC42,
	},
};

static int rtpcs_931x_init_mux(struct rtpcs_ctrl *ctrl)
{
	u32 mux0 = 0, mux1 = 0;
	int ret;

	for (int i = 2; i < ARRAY_SIZE(rtpcs_931x_qxgmii_mux); i++) {
		const struct rtpcs_931x_mux_config *config = &rtpcs_931x_qxgmii_mux[i];

		for (int j = 0; j < RTPCS_931X_MUX_CHANNELS; j++) {
			int port = ctrl->serdes[i].link_port[j];

			if (port < 0 || port >= RTPCS_931X_CPU_PORT ||
			    !(config->ports & BIT_ULL(port)))
				continue;

			mux0 |= config->mux0;
			mux1 |= config->mux1;
			break;
		}
	}

	ret = regmap_write(ctrl->map, RTPCS_931X_SERDES_MUX_CTRL_0, mux0);
	if (ret)
		return ret;

	return regmap_update_bits(ctrl->map, RTPCS_931X_SERDES_MUX_CTRL_1,
				  RTPCS_931X_SERDES_MUX_CTRL_1_FIELDS, mux1);
}

static int rtpcs_931x_sds_probe(struct rtpcs_serdes *sds)
{
	u32 base = RTPCS_931X_SERDES_MODE_CTRL + 4 * (sds->id >> 2);
	struct device *dev = sds->ctrl->dev;
	u8 lsb = (sds->id & 3) * 8;
	int ret;

	if (sds->id >= 2)
		sds->type = RTPCS_SDS_TYPE_10G;
	else
		sds->type = RTPCS_SDS_TYPE_UNKNOWN;

	rtpcs_93xx_sds_fill_caps(sds);

	/*
	 * Width is 7 bits (lsb..lsb+6) so every switch-core mode write also clears
	 * bit 5 (FEC enable) and bit 6 (10G speedup). These are mode-dependent
	 * and not yet programmed here; keeping them cleared matches the
	 * original 8-bit-wide write behaviour.
	 */
	ret = rtpcs_sds_alloc_field(sds, &sds->swcore_regs.mode,
				    base, lsb, lsb + 6);
	if (ret)
		return ret;

	ret = rtpcs_sds_alloc_field(sds, &sds->swcore_regs.mode_force,
				    base, lsb + 7, lsb + 7);
	if (ret)
		return ret;

	/*
	 * USXGMII submode is packed at 5 bits per SerDes for IDs 2..13,
	 * six entries per 32-bit word, non-straddling.
	 */
	if (sds->type == RTPCS_SDS_TYPE_10G) {
		u8 submode_lsb = ((sds->id - 2) % 6) * 5;

		ret = rtpcs_sds_alloc_field(sds, &sds->swcore_regs.usxgmii_submode,
					    RTPCS_931X_SDS_USXGMII_SUBMODE + ((sds->id - 2) / 6) * 4,
					    submode_lsb, submode_lsb + 4);
		if (ret)
			return ret;
	}

	INIT_DELAYED_WORK(&sds->cali_work, rtpcs_93xx_rx_cali_work_handler);
	INIT_DELAYED_WORK(&sds->linkmon_work, rtpcs_sds_linkmon_work_handler);

	return devm_add_action_or_reset(dev, rtpcs_sds_cancel_rx_work, sds);
}

static int rtpcs_931x_init(struct rtpcs_ctrl *ctrl)
{
	int ret;

	ret = rtpcs_931x_init_mac_groups(ctrl);
	if (ret < 0)
		return ret;

	ret = rtpcs_931x_init_mux(ctrl);
	if (ret < 0)
		return ret;

	return rtpcs_93xx_init(ctrl);
}

static const struct rtpcs_sds_ops rtpcs_931x_sds_ops = {
	.read			= rtpcs_generic_sds_op_read,
	.write			= rtpcs_generic_sds_op_write,
	.write_mask		= rtpcs_generic_sds_op_write_mask,
	.xsg_write_mask		= rtpcs_931x_sds_op_xsg_write_mask,
	.get_xsgmii_link	= rtpcs_931x_sds_get_xsgmii_link,
	.rx_calibrate		= rtpcs_931x_sds_rx_calibrate,
	.rx_link_status		= rtpcs_93xx_sds_rx_link_status,
	.rx_recover		= rtpcs_93xx_sds_rx_recover,
	.set_autoneg		= rtpcs_93xx_sds_set_autoneg,
	.restart_autoneg	= rtpcs_generic_sds_restart_autoneg,
	.get_pll_select		= rtpcs_931x_sds_get_pll_select,
	.set_pll_select		= rtpcs_931x_sds_set_pll_select,
	.set_power_down		= rtpcs_931x_sds_set_power_down,
	.config_polarity	= rtpcs_931x_sds_config_polarity,
	.deactivate		= rtpcs_931x_sds_deactivate,
	.activate		= rtpcs_931x_sds_activate,
	.config_hw_mode		= rtpcs_931x_sds_config_hw_mode,
	.set_hw_mode		= rtpcs_931x_sds_set_mode,
	.config_attachment	= rtpcs_931x_sds_config_attachment,
	.post_config		= rtpcs_931x_sds_post_config,
	.power_off		= rtpcs_93xx_sds_power_off,
};

const struct rtpcs_config rtpcs_931x_cfg = {
	.cpu_port		= RTPCS_931X_CPU_PORT,
	.mac_link_dup_sts	= RTPCS_931X_MAC_LINK_DUP_STS,
	.mac_link_spd_sts	= RTPCS_931X_MAC_LINK_SPD_STS,
	.mac_link_spd_bits	= RTPCS_93XX_MAC_LINK_SPD_BITS,
	.mac_link_sts		= RTPCS_931X_MAC_LINK_STS,
	.mac_rx_pause_sts	= RTPCS_931X_MAC_RX_PAUSE_STS,
	.mac_tx_pause_sts	= RTPCS_931X_MAC_TX_PAUSE_STS,
	.serdes_count		= RTPCS_931X_SERDES_CNT,
	.pcs_ops		= &rtpcs_pcs_ops,
	.sds_ops		= &rtpcs_931x_sds_ops,
	.phy_page		= DIGI_1(PAGE_FIB),
	.sym_err_page		= DIGI_1(PAGE_SDS_EXT),
	.sds_hw_mode_vals	= rtpcs_93xx_sds_hw_mode_vals,
	.init			= rtpcs_931x_init,
	.sds_probe		= rtpcs_931x_sds_probe,
};
