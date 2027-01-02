// SPDX-License-Identifier: GPL-2.0-or-later

#include <linux/bitfield.h>
#include <linux/jiffies.h>
#include <linux/mdio.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/pcs/pcs-provider.h>
#include <linux/phy/phy-common-props.h>
#include <linux/platform_device.h>
#include <linux/property.h>

#include "pcs-rtl-otto.h"

static int rtpcs_sds_to_mmd(enum rtpcs_page sds_page, int sds_regnum)
{
	return (sds_page << 8) + sds_regnum;
}

/* Raw SerDes-ID accessors for implementing register operations. */

int __rtpcs_sds_read_raw(struct rtpcs_ctrl *ctrl, int sds_id, enum rtpcs_page page,
			 int regnum, int bithigh, int bitlow)
{
	int mmd_regnum = rtpcs_sds_to_mmd(page, regnum);
	u16 mask;
	int val;

	if (WARN_ON(bithigh < bitlow))
		return -EINVAL;

	mask = GENMASK(bithigh, bitlow);
	val = mdiobus_c45_read(ctrl->bus, sds_id, MDIO_MMD_VEND1, mmd_regnum);
	if (val < 0)
		return val;

	return (val & mask) >> bitlow;
}

int __rtpcs_sds_write_mask(struct rtpcs_ctrl *ctrl, int sds_id, enum rtpcs_page page,
			   int regnum, u16 mask, u16 set)
{
	int mmd_regnum = rtpcs_sds_to_mmd(page, regnum);

	if (mask == 0xffff)
		return mdiobus_c45_write(ctrl->bus, sds_id, MDIO_MMD_VEND1, mmd_regnum, set);

	return mdiobus_c45_modify(ctrl->bus, sds_id, MDIO_MMD_VEND1, mmd_regnum, mask, set);
}

int __rtpcs_sds_write_raw(struct rtpcs_ctrl *ctrl, int sds_id, enum rtpcs_page page,
			  int regnum, int bithigh, int bitlow, u16 value)
{
	u16 mask, set;

	if (WARN_ON(bithigh < bitlow))
		return -EINVAL;

	if (bithigh == 15 && bitlow == 0)
		return __rtpcs_sds_write_mask(ctrl, sds_id, page, regnum, 0xffff, value);

	mask = GENMASK(bithigh, bitlow);
	set = (value << bitlow) & mask;
	return __rtpcs_sds_write_mask(ctrl, sds_id, page, regnum, mask, set);
}

/* Generic implementations, if no special behavior is needed */

int rtpcs_generic_sds_op_read(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			      int bithigh, int bitlow)
{
	return __rtpcs_sds_read_raw(sds->ctrl, sds->id, page, regnum, bithigh, bitlow);
}

int rtpcs_generic_sds_op_write(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			       int bithigh, int bitlow, u16 value)
{
	return __rtpcs_sds_write_raw(sds->ctrl, sds->id, page, regnum, bithigh, bitlow, value);
}

int rtpcs_generic_sds_op_write_mask(struct rtpcs_serdes *sds, enum rtpcs_page page,
				    int regnum, u16 mask, u16 value)
{
	return __rtpcs_sds_write_mask(sds->ctrl, sds->id, page, regnum, mask, value);
}

/* Convenience helpers */

int rtpcs_sds_write_bits(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			 int bithigh, int bitlow, u16 value)
{
	return sds->ops->write(sds, page, regnum, bithigh, bitlow, value);
}

int rtpcs_sds_write_mask(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			 u16 mask, u16 value)
{
	return sds->ops->write_mask(sds, page, regnum, mask, value);
}

int rtpcs_sds_read(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum)
{
	return sds->ops->read(sds, page, regnum, 15, 0);
}

int rtpcs_sds_write(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum, u16 value)
{
	return sds->ops->write(sds, page, regnum, 15, 0, value);
}

int rtpcs_sds_xsg_write_mask(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			     u16 mask, u16 value)
{
	if (!sds->ops->xsg_write_mask)
		return -ENOTSUPP;

	return sds->ops->xsg_write_mask(sds, page, regnum, mask, value);
}

int rtpcs_sds_xsg_write(struct rtpcs_serdes *sds, enum rtpcs_page page, int regnum,
			u16 value)
{
	return rtpcs_sds_xsg_write_mask(sds, page, regnum, 0xffff, value);
}

/* Other helpers */

struct rtpcs_serdes *rtpcs_sds_get_even(struct rtpcs_serdes *sds)
{
	u32 even_sds = sds->id & ~1;
	return &sds->ctrl->serdes[even_sds];
}

static int rtpcs_regmap_read_bits(struct rtpcs_ctrl *ctrl, int base, int bithigh, int bitlow)
{
	int offset = base + (bitlow / 32) * 4;
	int bits = bithigh + 1 - bitlow;
	int shift = bitlow % 32;
	int value;

	regmap_read(ctrl->map, offset, &value);
	value = (value >> shift) & (BIT(bits) - 1);

	return value;
}

static struct rtpcs_link *rtpcs_phylink_pcs_to_link(struct phylink_pcs *pcs)
{
	return container_of(pcs, struct rtpcs_link, pcs);
}

static int rtpcs_sds_select_hw_mode(struct rtpcs_serdes *sds, phy_interface_t if_mode,
				    enum rtpcs_sds_mode *hw_mode,
				    enum rtpcs_sds_usxgmii_submode *submode)
{
	u8 n_links = sds->num_of_links;

	*submode = RTPCS_SDS_USXGMII_SM_NONE;

	if (!n_links) {
		*hw_mode = RTPCS_SDS_MODE_OFF;
		return 0;
	}

	switch (if_mode) {
	case PHY_INTERFACE_MODE_NA:
		*hw_mode = RTPCS_SDS_MODE_OFF;
		break;
	case PHY_INTERFACE_MODE_100BASEX:
		*hw_mode = RTPCS_SDS_MODE_100BASEX;
		break;
	case PHY_INTERFACE_MODE_1000BASEX:
		*hw_mode = RTPCS_SDS_MODE_1000BASEX;
		break;
	case PHY_INTERFACE_MODE_2500BASEX:
		*hw_mode = RTPCS_SDS_MODE_2500BASEX;
		break;
	case PHY_INTERFACE_MODE_10GBASER:
		*hw_mode = RTPCS_SDS_MODE_10GBASER;
		break;
	case PHY_INTERFACE_MODE_SGMII:
		*hw_mode = RTPCS_SDS_MODE_SGMII;
		break;
	case PHY_INTERFACE_MODE_QSGMII:
		*hw_mode = RTPCS_SDS_MODE_QSGMII;
		break;
	case PHY_INTERFACE_MODE_USXGMII:
		if (n_links == 1) {
			*hw_mode = RTPCS_SDS_MODE_USXGMII;
			*submode = RTPCS_SDS_USXGMII_SM_10GSXGMII;
		} else if (n_links == 2) {
			*hw_mode = RTPCS_SDS_MODE_USXGMII;
			*submode = RTPCS_SDS_USXGMII_SM_10GDXGMII;
		} else if (n_links <= 4) {
			*hw_mode = RTPCS_SDS_MODE_USXGMII;
			*submode = RTPCS_SDS_USXGMII_SM_10GQXGMII;
		} else if (n_links <= 8) {
			*hw_mode = RTPCS_SDS_MODE_XSGMII;
		}

		break;
	case PHY_INTERFACE_MODE_10G_QXGMII:
		*hw_mode = RTPCS_SDS_MODE_USXGMII;
		*submode = RTPCS_SDS_USXGMII_SM_10GQXGMII;
		break;
	default:
		return -EOPNOTSUPP;
	}

	if (!test_bit(*hw_mode, sds->supported_modes))
		return -EOPNOTSUPP;

	return 0;
}

static enum rtpcs_sds_attachment
rtpcs_media_attachment(const struct phylink_media *media)
{
	switch (media->type) {
	case PHYLINK_MEDIA_NONE:
		return RTPCS_SDS_ATTACH_NONE;
	case PHYLINK_MEDIA_UNSPEC:
	case PHYLINK_MEDIA_PHY:
		return RTPCS_SDS_ATTACH_PHY;
	case PHYLINK_MEDIA_DAC_PASSIVE:
		/* An unspecified length uses the long-cable profile. */
		return media->cable_len_m && media->cable_len_m < 3 ?
			RTPCS_SDS_ATTACH_DAC_SHORT : RTPCS_SDS_ATTACH_DAC_LONG;
	default:
		/* Active cables and optics use the ordinary module profile. */
		return RTPCS_SDS_ATTACH_FIBER;
	}
}

int rtpcs_generic_sds_set_autoneg(struct rtpcs_serdes *sds, unsigned int neg_mode,
				  const unsigned long *advertising)
{
	enum rtpcs_page phy_page = sds->ctrl->cfg->phy_page;
	u16 bmcr, adv, adv_old, speed;
	bool changed = false;
	int ret;

	if ((sds->hw_mode == RTPCS_SDS_MODE_1000BASEX) ||
	    (sds->hw_mode == RTPCS_SDS_MODE_2500BASEX)) {
		adv = ADVERTISE_1000XFULL;
		if (linkmode_test_bit(ETHTOOL_LINK_MODE_Pause_BIT, advertising))
			adv |= ADVERTISE_1000XPAUSE;
		if (linkmode_test_bit(ETHTOOL_LINK_MODE_Asym_Pause_BIT, advertising))
			adv |= ADVERTISE_1000XPSE_ASYM;

		ret = rtpcs_sds_read(sds, phy_page, MII_ADVERTISE);
		if (ret < 0)
			return ret;

		adv_old = ret;
		if (adv != adv_old) {
			changed = true;
			ret = rtpcs_sds_write(sds, phy_page, MII_ADVERTISE, adv);
			if (ret < 0)
				return ret;
		}
	}

	bmcr = neg_mode == PHYLINK_PCS_NEG_INBAND_ENABLED ? BMCR_ANENABLE : 0;
	if (sds->hw_mode == RTPCS_SDS_MODE_100BASEX)
		bmcr = 0;

	ret = rtpcs_sds_write_mask(sds, phy_page, MII_BMCR, BMCR_ANENABLE, bmcr);
	if (ret < 0)
		return ret;

	if (sds->hw_mode == RTPCS_SDS_MODE_100BASEX)
		speed = BMCR_SPEED100;
	else if (sds->hw_mode == RTPCS_SDS_MODE_1000BASEX && !bmcr)
		speed = BMCR_SPEED1000;
	else
		return changed;

	ret = rtpcs_sds_write_mask(sds, phy_page, MII_BMCR,
				   BMCR_SPEED1000 | BMCR_SPEED100, speed);
	if (ret < 0)
		return ret;

	return changed;
}

void rtpcs_generic_sds_restart_autoneg(struct rtpcs_serdes *sds)
{
	rtpcs_sds_write_mask(sds, sds->ctrl->cfg->phy_page, MII_BMCR,
			     BMCR_ANRESTART, BMCR_ANRESTART);
}

int rtpcs_sds_alloc_field(struct rtpcs_serdes *sds, struct regmap_field **dst,
			  u32 reg, u8 lsb, u8 msb)
{
	struct reg_field rf = REG_FIELD(reg, lsb, msb);

	*dst = devm_regmap_field_alloc(sds->ctrl->dev, sds->ctrl->map, rf);
	return PTR_ERR_OR_ZERO(*dst);
}

int rtpcs_sds_set_swcore_mode(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode)
{
	const struct rtpcs_config *cfg = sds->ctrl->cfg;
	int val, ret;

	if (hw_mode >= RTPCS_SDS_MODE_MAX)
		return -EINVAL;

	val = cfg->sds_hw_mode_vals[hw_mode];
	if (val < 0)
		return -EOPNOTSUPP;

	ret = regmap_field_write(sds->swcore_regs.mode, val);
	if (ret)
		return ret;

	if (sds->swcore_regs.mode_force)
		return regmap_field_write(sds->swcore_regs.mode_force, 1);

	return 0;
}

/* Caller holds ctrl->lock, including when invalidating state during shutdown. */
void rtpcs_sds_set_cached_mode(struct rtpcs_serdes *sds,
			       enum rtpcs_sds_mode hw_mode,
			       enum rtpcs_sds_usxgmii_submode submode)
{
	sds->hw_mode = hw_mode;
	sds->usxgmii_submode = submode;
}

int rtpcs_sds_set_hw_mode(struct rtpcs_serdes *sds, enum rtpcs_sds_mode hw_mode,
			  enum rtpcs_sds_usxgmii_submode submode)
{
	int ret;

	lockdep_assert_held(&sds->ctrl->lock);

	ret = sds->ops->set_hw_mode(sds, hw_mode, submode);
	if (ret)
		return ret;

	rtpcs_sds_set_cached_mode(sds, hw_mode, submode);

	return 0;
}

/* RX link monitor */

static bool rtpcs_sds_has_enabled_links(struct rtpcs_serdes *sds)
{
	lockdep_assert_held(&sds->ctrl->lock);

	for (int i = 0; i < RTPCS_MAX_LINKS_PER_SDS; i++)
		if (sds->link[i] && sds->link[i]->enabled)
			return true;

	return false;
}

void rtpcs_sds_arm_linkmon(struct rtpcs_serdes *sds)
{
	struct rtpcs_link *link;

	lockdep_assert_held(&sds->ctrl->lock);

	sds->rxmon_down = 0;
	WRITE_ONCE(sds->rx_phase, RTPCS_RX_PHASE_MONITORING);
	dev_dbg(sds->ctrl->dev, "SerDes %u: RX link monitor armed\n", sds->id);
	mod_delayed_work(system_dfl_wq, &sds->linkmon_work,
			 msecs_to_jiffies(RTPCS_RXMON_POLL_MS));

	/* Request a fresh link-state read after the batch, whether it passed or not. */
	for (int i = 0; i < RTPCS_MAX_LINKS_PER_SDS; i++) {
		link = sds->link[i];
		if (link && link->enabled)
			phylink_pcs_change(&link->pcs, true);
	}
}

void rtpcs_sds_linkmon_work_handler(struct work_struct *work)
{
	struct rtpcs_serdes *sds;
	int link, ret;

	sds = container_of(to_delayed_work(work), struct rtpcs_serdes, linkmon_work);

	mutex_lock(&sds->ctrl->lock);
	if (sds->rx_phase != RTPCS_RX_PHASE_MONITORING)
		goto unlock;

	/* A SerDes without power_off stays up when its links are disabled; leave it alone then. */
	if (!rtpcs_sds_has_enabled_links(sds)) {
		sds->rxmon_down = 0;
		goto rearm;
	}

	link = sds->ops->rx_link_status(sds);
	if (link < 0) {
		sds->rxmon_down = 0;
		dev_err_ratelimited(sds->ctrl->dev, "SerDes %u: RX link monitor read failed: %d\n",
				    sds->id, link);
		goto rearm;
	}
	if (link) {
		if (sds->rxmon_down)
			dev_dbg(sds->ctrl->dev, "SerDes %u: RX link recovered during debounce\n",
				sds->id);
		sds->rxmon_down = 0;
		goto rearm;
	}

	/* Saturate the debounce count while waiting for the recovery deadline. */
	if (sds->rxmon_down < RTPCS_RXMON_DOWN_SAMPLES) {
		sds->rxmon_down++;
		dev_dbg(sds->ctrl->dev, "SerDes %u: RX link down, sample %u/%u\n",
			sds->id, sds->rxmon_down, RTPCS_RXMON_DOWN_SAMPLES);
	}
	if (sds->rxmon_down < RTPCS_RXMON_DOWN_SAMPLES ||
	    time_before64(get_jiffies_64(), sds->rxmon_recovery_after))
		goto rearm;

	dev_dbg(sds->ctrl->dev, "SerDes %u: RX link loss confirmed, recovering\n", sds->id);
	ret = sds->ops->rx_recover(sds);
	sds->rxmon_recovery_after = get_jiffies_64() +
				    msecs_to_jiffies(RTPCS_RXMON_RECOVERY_MS);
	if (!ret)
		goto unlock;

	/* A successful recovery rearms the monitor; after a failure, poll on and retry. */
	dev_err_ratelimited(sds->ctrl->dev, "SerDes %u: RX link recovery failed: %d\n",
			    sds->id, ret);

rearm:
	queue_delayed_work(system_dfl_wq, &sds->linkmon_work,
			   msecs_to_jiffies(RTPCS_RXMON_POLL_MS));
unlock:
	mutex_unlock(&sds->ctrl->lock);
}

void rtpcs_sds_cancel_rx_work(void *data)
{
	struct rtpcs_serdes *sds = data;

	scoped_guard(mutex, &sds->ctrl->lock) {
		WRITE_ONCE(sds->rx_phase, RTPCS_RX_PHASE_IDLE);
		sds->rxmon_recovery_after = 0;
	}

	/* Unused work items remain zeroed in the SerDes allocation. */
	if (sds->cali_work.work.func)
		cancel_delayed_work_sync(&sds->cali_work);
	if (sds->linkmon_work.work.func)
		cancel_delayed_work_sync(&sds->linkmon_work);
}

/* Common functions */

static int rtpcs_sds_config_polarity(struct rtpcs_serdes *sds, phy_interface_t if_mode)
{
	unsigned int rx_pol, tx_pol;
	int ret;

	if (!sds->fwnode)
		return 0;

	ret = phy_get_manual_rx_polarity(sds->fwnode, phy_modes(if_mode), &rx_pol);
	if (ret < 0)
		return ret;

	ret = phy_get_manual_tx_polarity(sds->fwnode, phy_modes(if_mode), &tx_pol);
	if (ret < 0)
		return ret;

	if (!sds->ops->config_polarity) {
		if (tx_pol != PHY_POL_NORMAL || rx_pol != PHY_POL_NORMAL)
			dev_warn(sds->ctrl->dev,
				 "Polarity change requested but not supported\n");
		return 0;
	}

	return sds->ops->config_polarity(sds, tx_pol, rx_pol);
}

static void rtpcs_pcs_get_state_mac(struct rtpcs_link *link,
				    struct phylink_link_state *state)
{
	struct rtpcs_ctrl *ctrl = link->ctrl;
	int port = link->port;
	int linkup, speed;

	/* Read MAC side link twice */
	for (int i = 0; i < 2; i++)
		linkup = rtpcs_regmap_read_bits(ctrl, ctrl->cfg->mac_link_sts, port, port);

	if (!linkup)
		return;

	state->link = 1;
	state->duplex = rtpcs_regmap_read_bits(ctrl, ctrl->cfg->mac_link_dup_sts, port, port);

	speed = rtpcs_regmap_read_bits(ctrl, ctrl->cfg->mac_link_spd_sts,
				       ctrl->cfg->mac_link_spd_bits * (port + 1) - 1,
				       ctrl->cfg->mac_link_spd_bits * port);
	switch (speed) {
	case RTPCS_SPEED_10:
		state->speed = SPEED_10;
		break;
	case RTPCS_SPEED_100:
		state->speed = SPEED_100;
		break;
	case RTPCS_SPEED_1000:
		state->speed = SPEED_1000;
		break;
	case RTPCS_SPEED_10000:
		state->speed = SPEED_10000;
		break;
	case RTPCS_SPEED_2500:
		state->speed = SPEED_2500;
		break;
	case RTPCS_SPEED_5000:
		state->speed = SPEED_5000;
		break;
	default:
		dev_err(ctrl->dev, "Port %d: unknown MAC speed encoding %d\n", port, speed);
		state->link = 0;
		return;
	}

	if (rtpcs_regmap_read_bits(ctrl, ctrl->cfg->mac_rx_pause_sts, port, port))
		state->pause |= MLO_PAUSE_RX;
	if (rtpcs_regmap_read_bits(ctrl, ctrl->cfg->mac_tx_pause_sts, port, port))
		state->pause |= MLO_PAUSE_TX;
}

/*
 * Decode PCS state from the SerDes clause-37 / Cisco-SGMII MII regs at page 0x2.
 * Used for SGMII, 1000BASE-X and 2500BASE-X where the standard phylink helper applies.
 */
static void rtpcs_pcs_get_state_c37(struct rtpcs_serdes *sds, unsigned int neg_mode,
				    struct phylink_link_state *state)
{
	const struct rtpcs_config *cfg = sds->ctrl->cfg;
	int bmsr, lpa;

	/* BMSR link status may be latched low; the second read is current state. */
	bmsr = rtpcs_sds_read(sds, cfg->phy_page, MII_BMSR);
	if (bmsr < 0)
		return;
	bmsr = rtpcs_sds_read(sds, cfg->phy_page, MII_BMSR);
	if (bmsr < 0)
		return;

	lpa = rtpcs_sds_read(sds, cfg->phy_page, MII_LPA);
	if (lpa < 0)
		return;

	phylink_mii_c22_pcs_decode_state(state, neg_mode, bmsr, lpa);
}

static void rtpcs_pcs_get_state_10gr(struct rtpcs_serdes *sds,
				     struct phylink_link_state *state)
{
	bool latch_sts;
	int link;

	/* PCS RX link status instead of the MAC mirror. */
	link = rtpcs_93xx_sds_10gr_link_status(sds, &latch_sts);
	if (link <= 0 || !latch_sts)
		return;

	state->link = 1;
	state->speed = SPEED_10000;
	state->duplex = DUPLEX_FULL;
}

/* Decode the Clause 37 and 10GBase-R modes directly, use the MAC-side mirror otherwise. */
static void rtpcs_pcs_get_state(struct phylink_pcs *pcs, unsigned int neg_mode,
				struct phylink_link_state *state)
{
	struct rtpcs_link *link = rtpcs_phylink_pcs_to_link(pcs);
	struct rtpcs_ctrl *ctrl = link->ctrl;
	struct rtpcs_serdes *sds = link->sds;

	state->link = 0;
	/* Forced SGMII parameters are supplied by phylink out of band. */
	if (state->interface != PHY_INTERFACE_MODE_SGMII ||
	    neg_mode == PHYLINK_PCS_NEG_INBAND_ENABLED) {
		state->speed = SPEED_UNKNOWN;
		state->duplex = DUPLEX_UNKNOWN;
		state->pause &= ~(MLO_PAUSE_RX | MLO_PAUSE_TX);
	}

	if (READ_ONCE(sds->rx_phase) == RTPCS_RX_PHASE_CALIBRATION)
		return;

	mutex_lock(&ctrl->lock);
	if (sds->rx_phase == RTPCS_RX_PHASE_CALIBRATION)
		goto unlock;

	switch (sds->hw_mode) {
	case RTPCS_SDS_MODE_SGMII:
	case RTPCS_SDS_MODE_1000BASEX:
	case RTPCS_SDS_MODE_2500BASEX:
		rtpcs_pcs_get_state_c37(sds, neg_mode, state);
		break;
	case RTPCS_SDS_MODE_10GBASER:
		rtpcs_pcs_get_state_10gr(sds, state);
		break;
	default:
		rtpcs_pcs_get_state_mac(link, state);
		break;
	}
unlock:
	mutex_unlock(&ctrl->lock);
}

static int rtpcs_pcs_enable(struct phylink_pcs *pcs)
{
	struct rtpcs_link *link = rtpcs_phylink_pcs_to_link(pcs);

	scoped_guard(mutex, &link->ctrl->lock)
		link->enabled = true;

	return 0;
}

static void rtpcs_pcs_disable(struct phylink_pcs *pcs)
{
	struct rtpcs_link *link = rtpcs_phylink_pcs_to_link(pcs);
	struct rtpcs_ctrl *ctrl = link->ctrl;
	struct rtpcs_serdes *sds = link->sds;
	bool power_off;
	int ret;

	scoped_guard(mutex, &ctrl->lock) {
		link->enabled = false;
		power_off = sds->ops->power_off && !rtpcs_sds_has_enabled_links(sds);
	}
	if (!power_off)
		return;

	rtpcs_sds_cancel_rx_work(sds);

	scoped_guard(mutex, &ctrl->lock) {
		if (rtpcs_sds_has_enabled_links(sds))
			return;

		ret = sds->ops->power_off(sds);
		rtpcs_sds_set_cached_mode(sds, RTPCS_SDS_MODE_OFF, RTPCS_SDS_USXGMII_SM_NONE);
		if (ret < 0)
			dev_err(ctrl->dev, "SerDes %u: failed to power off: %d\n", sds->id, ret);
		else
			dev_info(ctrl->dev, "SerDes %u powered down\n", sds->id);
	}
}

static void rtpcs_pcs_an_restart(struct phylink_pcs *pcs)
{
	struct rtpcs_link *link = rtpcs_phylink_pcs_to_link(pcs);
	struct rtpcs_ctrl *ctrl = link->ctrl;
	struct rtpcs_serdes *sds = link->sds;

	mutex_lock(&ctrl->lock);
	sds->ops->restart_autoneg(sds);
	mutex_unlock(&ctrl->lock);
}

static int rtpcs_sds_reconfigure_attachment(struct rtpcs_serdes *sds)
{
	int power_ret, ret;

	if (!sds->ops->config_attachment || sds->hw_mode == RTPCS_SDS_MODE_OFF)
		return 0;

	/* Preserve the interface mode while changing the analog attachment settings. */
	ret = sds->ops->set_power_down(sds, true);
	if (ret < 0)
		return ret;

	ret = sds->ops->config_attachment(sds, sds->attachment, sds->hw_mode);
	power_ret = sds->ops->set_power_down(sds, false);

	return ret < 0 ? ret : power_ret;
}

static int rtpcs_pcs_config(struct phylink_pcs *pcs, unsigned int neg_mode,
			    phy_interface_t interface, const unsigned long *advertising,
			    bool permit_pause_to_mac, const struct phylink_media *media)
{
	struct rtpcs_link *link = rtpcs_phylink_pcs_to_link(pcs);
	enum rtpcs_sds_usxgmii_submode submode;
	bool mode_changed, attachment_changed;
	struct rtpcs_ctrl *ctrl = link->ctrl;
	struct rtpcs_serdes *sds = link->sds;
	enum rtpcs_sds_attachment attachment;
	enum rtpcs_sds_mode hw_mode;
	int changed, ret;

	if (sds->num_of_links == 1) {
		attachment = rtpcs_media_attachment(media);
		scoped_guard(mutex, &ctrl->lock)
			attachment_changed = sds->attachment != attachment ||
					     link->media_generation != media->generation;
	} else {
		if (media->type == PHYLINK_MEDIA_NONE) {
			link->media_generation = media->generation;
			return 0;
		}
		attachment = RTPCS_SDS_ATTACH_PHY;
		attachment_changed = false;
	}
	if (attachment_changed || attachment == RTPCS_SDS_ATTACH_NONE) {
		rtpcs_sds_cancel_rx_work(sds);
		scoped_guard(mutex, &ctrl->lock)
			sds->attachment = attachment;
	}

	/* Media removal only stops attachment work; do not reactivate the lane. */
	if (attachment == RTPCS_SDS_ATTACH_NONE) {
		link->media_generation = media->generation;
		return 0;
	}

	ret = rtpcs_sds_select_hw_mode(sds, interface, &hw_mode, &submode);
	if (ret < 0) {
		dev_err(ctrl->dev, "SerDes %u doesn't support %s mode\n", sds->id,
			phy_modes(interface));
		return -EOPNOTSUPP;
	}

	scoped_guard(mutex, &ctrl->lock) {
		mode_changed = sds->hw_mode != hw_mode || sds->usxgmii_submode != submode;
		if (mode_changed || attachment_changed) {
			/* invalidating run due to configuration change */
			WRITE_ONCE(sds->rx_phase, RTPCS_RX_PHASE_IDLE);
			sds->rxmon_down = 0;
		}

		if (mode_changed) {
			ret = rtpcs_sds_config_polarity(sds, interface);
			if (ret < 0) {
				dev_err(ctrl->dev, "failed to configure polarity of SerDes %u\n",
					sds->id);
				return ret;
			}

			ret = sds->ops->deactivate(sds);
			if (ret < 0)
				return ret;

			ret = sds->ops->config_hw_mode(sds, hw_mode);
			if (ret < 0)
				return ret;

			if (sds->ops->config_attachment && hw_mode != RTPCS_SDS_MODE_OFF) {
				ret = sds->ops->config_attachment(sds, sds->attachment, hw_mode);
				if (ret < 0)
					return ret;
			}

			ret = rtpcs_sds_set_hw_mode(sds, hw_mode, submode);
			if (ret < 0)
				return ret;

			ret = sds->ops->activate(sds);
			if (ret < 0)
				return ret;
		} else if (attachment_changed) {
			ret = rtpcs_sds_reconfigure_attachment(sds);
			if (ret < 0)
				return ret;
		} else {
			dev_dbg(ctrl->dev, "SerDes %u already in mode %s, no change\n",
				sds->id, phy_modes(interface));
		}

		changed = sds->ops->set_autoneg(sds, neg_mode, advertising);
		if (changed < 0)
			return changed;

		if (mode_changed || attachment_changed) {
			if (sds->ops->post_config) {
				ret = sds->ops->post_config(sds, hw_mode);
				if (ret < 0)
					return ret;
			}

			sds->first_start = false;

			dev_info(ctrl->dev, "SerDes %u configured for %s mode\n",
				 sds->id, phy_modes(interface));
		}
	}
	link->media_generation = media->generation;

	/*
	 * Calibration completion may not generate a MAC link IRQ.
	 * Forced SGMII links also require polling instead of MAC link IRQs.
	 */
	pcs->poll = hw_mode == RTPCS_SDS_MODE_10GBASER ||
		    hw_mode == RTPCS_SDS_MODE_USXGMII ||
		    hw_mode == RTPCS_SDS_MODE_XSGMII ||
		    (interface == PHY_INTERFACE_MODE_SGMII &&
		     neg_mode == PHYLINK_PCS_NEG_INBAND_ENABLED);

	return changed || attachment_changed;
}

static void rtpcs_mdio_bus_put(void *data)
{
	struct mii_bus *mdio_bus = data;

	put_device(&mdio_bus->dev);
}

static struct mii_bus *rtpcs_find_mdio_bus(struct rtpcs_ctrl *ctrl)
{
	struct device_node *mdio_np;
	struct mii_bus *mdio_bus;
	int ret;

	mdio_np = of_parse_phandle(ctrl->dev->of_node, "mdio-parent-bus", 0);
	if (!mdio_np)
		return ERR_PTR(dev_err_probe(ctrl->dev, -ENODEV, "MDIO parent bus not found\n"));

	if (!of_device_is_available(mdio_np)) {
		of_node_put(mdio_np);
		return ERR_PTR(dev_err_probe(ctrl->dev, -ENODEV, "MDIO parent bus not usable\n"));
	}

	mdio_bus = of_mdio_find_bus(mdio_np);
	of_node_put(mdio_np);
	if (!mdio_bus)
		return ERR_PTR(dev_err_probe(ctrl->dev, -EPROBE_DEFER,
					     "MDIO parent bus not (yet) active\n"));

	ret = devm_add_action_or_reset(ctrl->dev, rtpcs_mdio_bus_put, mdio_bus);
	if (ret)
		return ERR_PTR(ret);

	return mdio_bus;
}

static void rtpcs_sds_put_fwnode(void *data)
{
	struct rtpcs_serdes *sds = data;

	fwnode_handle_put(sds->fwnode);
}

static struct rtpcs_serdes *rtpcs_find_serdes(struct rtpcs_ctrl *ctrl,
					      struct fwnode_handle *fwnode)
{
	for (int i = 0; i < ctrl->cfg->serdes_count; i++) {
		if (ctrl->serdes[i].fwnode == fwnode)
			return &ctrl->serdes[i];
	}
	return NULL;
}

/*
 * Map each (SerDes, link index) to its MAC port through pcs-handle properties.
 * The port number indexes the MAC link-status registers.
 */
static int rtpcs_map_links(struct device *dev, struct rtpcs_ctrl *ctrl)
{
	struct fwnode_handle *fw_dev = dev_fwnode(dev);
	struct fwnode_handle *fw_switch, *fw_ports;
	int ret = 0;

	fw_switch = fwnode_get_parent(fw_dev);
	if (!fw_switch)
		return -ENODEV;

	fw_ports = fwnode_get_named_child_node(fw_switch, "ethernet-ports");
	if (!fw_ports) {
		ret = dev_err_probe(dev, -ENODEV, "%pfwP missing ethernet-ports\n",
				    fw_switch);
		goto put_switch;
	}

	fwnode_for_each_child_node_scoped(fw_ports, fw_port) {
		struct fwnode_reference_args args;
		struct rtpcs_serdes *sds;
		int link_idx;
		u32 pn;

		if (fwnode_property_read_u32(fw_port, "reg", &pn))
			continue;

		if (fwnode_property_get_reference_args(fw_port, "pcs-handle", "#pcs-cells",
						       -1, 0, &args))
			continue;

		link_idx = args.args[0];
		sds = rtpcs_find_serdes(ctrl, args.fwnode);
		fwnode_handle_put(args.fwnode);
		if (!sds)
			continue;

		if (link_idx >= RTPCS_MAX_LINKS_PER_SDS) {
			ret = dev_err_probe(dev, -ERANGE,
					    "%pfwP: pcs-handle link %d exceeds max %u\n",
					    fw_port, link_idx, RTPCS_MAX_LINKS_PER_SDS);
			break;
		}

		if (sds->link_port[link_idx] >= 0) {
			ret = dev_err_probe(dev, -EEXIST,
					    "%pfwP: sds%u link %d already assigned to port %d\n",
					    fw_port, sds->id, link_idx,
					    sds->link_port[link_idx]);
			break;
		}

		sds->link_port[link_idx] = pn;
		sds->num_of_links++;
	}

	fwnode_handle_put(fw_ports);
put_switch:
	fwnode_handle_put(fw_switch);
	return ret;
}

static void rtpcs_free_links(void *data)
{
	struct rtpcs_ctrl *ctrl = data;

	for (int i = 0; i < ctrl->cfg->serdes_count; i++)
		for (int j = 0; j < RTPCS_MAX_LINKS_PER_SDS; j++)
			kfree(ctrl->serdes[i].link[j]);
}

static struct phylink_pcs *rtpcs_pcs_get(struct fwnode_reference_args *pcsspec, void *data)
{
	struct rtpcs_serdes *sds = data;
	struct rtpcs_link *link;
	unsigned int link_idx;
	struct device *dev;

	dev = sds->ctrl->dev;
	if (!pcsspec->nargs) {
		dev_err(dev, "invalid number of cells in 'pcs' property\n");
		return ERR_PTR(-EINVAL);
	}

	link_idx = pcsspec->args[0];
	if (link_idx >= RTPCS_MAX_LINKS_PER_SDS)
		return ERR_PTR(-EINVAL);

	if (sds->link_port[link_idx] < 0) {
		dev_err(dev, "sds %u link %d not associated with any port\n",
			sds->id, link_idx);
		return ERR_PTR(-ENODEV);
	}

	scoped_guard(mutex, &sds->ctrl->lock) {
		if (!sds->link[link_idx]) {
			link = kzalloc(sizeof(*link), GFP_KERNEL);
			if (!link)
				return ERR_PTR(-ENOMEM);

			link->ctrl = sds->ctrl;
			link->port = sds->link_port[link_idx];
			link->sds = sds;
			link->pcs.ops = sds->ctrl->cfg->pcs_ops;
			link->pcs.media_teardown = true;

			sds->link[link_idx] = link;
		}

		return &sds->link[link_idx]->pcs;
	}
}

static int rtpcs_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct device *dev = &pdev->dev;
	struct rtpcs_serdes *sds;
	struct rtpcs_ctrl *ctrl;
	u32 sds_id;
	int i, ret;

	ctrl = devm_kzalloc(dev, sizeof(*ctrl), GFP_KERNEL);
	if (!ctrl)
		return -ENOMEM;

	ret = devm_mutex_init(dev, &ctrl->lock);
	if (ret)
		return ret;

	ctrl->dev = dev;
	ctrl->cfg = device_get_match_data(ctrl->dev);
	ctrl->map = syscon_node_to_regmap(np->parent);
	if (IS_ERR(ctrl->map))
		return PTR_ERR(ctrl->map);

	ctrl->bus = rtpcs_find_mdio_bus(ctrl);
	if (IS_ERR(ctrl->bus))
		return PTR_ERR(ctrl->bus);

	/* Registered before RX cleanup so lazy link objects outlive RX work. */
	ret = devm_add_action_or_reset(dev, rtpcs_free_links, ctrl);
	if (ret)
		return ret;

	for (i = 0; i < ctrl->cfg->serdes_count; i++) {
		sds = &ctrl->serdes[i];

		sds->ctrl = ctrl;
		sds->attachment = RTPCS_SDS_ATTACH_PHY;
		sds->first_start = true;
		sds->id = i;
		sds->ops = ctrl->cfg->sds_ops;
		for (int j = 0; j < RTPCS_MAX_LINKS_PER_SDS; j++)
			sds->link_port[j] = -1;

		ret = ctrl->cfg->sds_probe(sds);
		if (ret)
			return ret;
	}

	device_for_each_child_node_scoped(dev, child) {
		ret = fwnode_property_read_u32(child, "reg", &sds_id);
		if (ret)
			return ret;

		if (sds_id >= ctrl->cfg->serdes_count)
			return -EINVAL;

		sds = &ctrl->serdes[sds_id];
		sds->fwnode = fwnode_handle_get(child);
		ret = devm_add_action_or_reset(dev, rtpcs_sds_put_fwnode, sds);
		if (ret)
			return ret;
	}

	ret = rtpcs_map_links(dev, ctrl);
	if (ret)
		return ret;

	if (ctrl->cfg->init) {
		ret = ctrl->cfg->init(ctrl);
		if (ret)
			return ret;
	}

	platform_set_drvdata(pdev, ctrl);

	for (i = 0; i < ctrl->cfg->serdes_count; i++) {
		struct fwnode_pcs_provider *provider;

		sds = &ctrl->serdes[i];
		if (!sds->fwnode)
			continue;

		provider = devm_fwnode_pcs_add_provider(dev, sds->fwnode,
							rtpcs_pcs_get, sds);
		if (IS_ERR(provider))
			return dev_err_probe(dev, PTR_ERR(provider), "Failed to add PCS provider\n");
	}

	dev_info(dev, "Realtek PCS driver initialized\n");
	return 0;
}

const struct phylink_pcs_ops rtpcs_pcs_ops = {
	.pcs_enable		= rtpcs_pcs_enable,
	.pcs_disable		= rtpcs_pcs_disable,
	.pcs_an_restart		= rtpcs_pcs_an_restart,
	.pcs_config		= rtpcs_pcs_config,
	.pcs_get_state		= rtpcs_pcs_get_state,
};

static const struct of_device_id rtpcs_of_match[] = {
	{ .compatible = "realtek,rtl8380-pcs", .data = &rtpcs_838x_cfg },
	{ .compatible = "realtek,rtl8392-pcs", .data = &rtpcs_839x_cfg },
	{ .compatible = "realtek,rtl9301-pcs", .data = &rtpcs_930x_cfg },
	{ .compatible = "realtek,rtl9311-pcs", .data = &rtpcs_931x_cfg },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, rtpcs_of_match);

static struct platform_driver rtpcs_driver = {
	.driver = {
		.name = "realtek-otto-pcs",
		.of_match_table = rtpcs_of_match
	},
	.probe = rtpcs_probe,
};
module_platform_driver(rtpcs_driver);

MODULE_AUTHOR("Markus Stockhausen <markus.stockhausen@gmx.de>");
MODULE_AUTHOR("Jonas Jelonek <jelonek.jonas@gmail.com>");
MODULE_DESCRIPTION("Realtek Otto SerDes PCS driver");
MODULE_LICENSE("GPL v2");
