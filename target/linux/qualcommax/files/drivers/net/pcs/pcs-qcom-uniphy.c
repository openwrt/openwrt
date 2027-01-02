// SPDX-License-Identifier: GPL-2.0-only
/*
 * PCS of Qualcomm's UNIPHY SerDes in IPQ5018, IPQ6018 and IPQ8074
 *
 * A UNIPHY is one SerDes lane with one channel or five. The PHY or switch at
 * the other end trains on the lane as it starts, so the lane gets its mode in
 * the probe, before a MAC driver can find the PCS and attach a PHY.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/pcs/pcs-provider.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <kunit/static_stub.h>

#include <dt-bindings/net/qcom,ipq5018-uniphy.h>

#include "pcs-qcom-uniphy.h"

/* IPQ5018: clock output for the PHY or switch */
#define UNIPHY_REFCLK			0x074
#define   UNIPHY_REFCLK_EN		BIT(0)
#define   UNIPHY_REFCLK_HALF		BIT(1)
#define   UNIPHY_REFCLK_DRIVE		GENMASK(3, 2)
#define     UNIPHY_REFCLK_1V5		1
#define UNIPHY_CALIB			0x1e0
#define   UNIPHY_CALIB_DONE		BIT(7)
#define UNIPHY_MISC2			0x218
#define   UNIPHY_MISC2_PHY_MODE		GENMASK(6, 4)
#define UNIPHY_MODE_CTRL		0x46c
#define   UNIPHY_MODE_AN_STANDARD	BIT(0)
#define   UNIPHY_MODE_SGMII_CH1		BIT(1)
#define   UNIPHY_MODE_SGMII_CH4		BIT(2)
#define   UNIPHY_MODE_CH0_25M		GENMASK(6, 4)
#define   UNIPHY_MODE_CH0_MAC		FIELD_PREP_CONST(UNIPHY_MODE_CH0_25M, 2)
#define   UNIPHY_MODE_QSGMII		BIT(8)
#define   UNIPHY_MODE_PSGMII		BIT(9)
#define   UNIPHY_MODE_SGMII		BIT(10)
#define   UNIPHY_MODE_SGMII_PLUS	BIT(11)
#define   UNIPHY_MODE_XPCS		BIT(12)
#define   UNIPHY_MODE_ALL		(GENMASK(13, 8) | GENMASK(6, 0))
#define UNIPHY_CH_CTRL(ch)		(0x480 + (ch) * 0x18)
#define   UNIPHY_CH_SPEED		GENMASK(2, 1)
#define   UNIPHY_CH_FORCE		BIT(3)
#define   UNIPHY_CH_AN_RESTART		BIT(7)
#define   UNIPHY_CH_ADAPTER_RUN		BIT(11)
#define UNIPHY_CH_STS(ch)		(0x488 + (ch) * 0x18)
#define   UNIPHY_CH_STS_RX_PAUSE	BIT(0)
#define   UNIPHY_CH_STS_TX_PAUSE	BIT(1)
#define   UNIPHY_CH_STS_SPEED		GENMASK(5, 4)
#define   UNIPHY_CH_STS_FULL		BIT(6)
#define   UNIPHY_CH_STS_LINK		BIT(7)
#define UNIPHY_LINK_DETECT		0x570
#define   UNIPHY_LINK_DETECT_LOS	GENMASK(8, 6)
#define UNIPHY_PLL_RESET		0x780
#define   UNIPHY_PLL_RUN		BIT(6)

/* The registers of the XPCS are behind a window that shows one page of them. */
#define UNIPHY_XPCS_WINDOW		0x8000
#define UNIPHY_XPCS_PAGE		0x83fc
#define UNIPHY_XPCS_PAGE_SIZE		0x400
#define XPCS_BASE			0x800000
#define XPCS(csr)			(XPCS_BASE + (csr) * 4)
#define XPCS_KR_STS1			XPCS(0x030020)
#define   XPCS_KR_STS1_LINK		BIT(12)
#define XPCS_DIG_CTRL1			XPCS(0x038000)
#define   XPCS_USXG_EN			BIT(9)
#define   XPCS_USXG_ADAPTER_RESET	BIT(10)
#define XPCS_MII_CTRL			XPCS(0x1f0000)
#define   XPCS_MII_SPEED		(BIT(13) | BIT(6) | BIT(5))
#define   XPCS_MII_FULL			BIT(8)
#define   XPCS_MII_AN_EN		BIT(12)
#define XPCS_MII_AN_CTRL		XPCS(0x1f8001)
#define   XPCS_MII_AN_8BIT		BIT(8)
#define XPCS_MII_AN_STS			XPCS(0x1f8002)
#define   XPCS_USXG_AN_SPEED		GENMASK(12, 10)
#define   XPCS_USXG_AN_LINK		BIT(14)
#define XPCS_LAST			XPCS(0x1fffff)

#define UNIPHY_CHANNELS			5
/* Below the crystal, which the clock controller then takes for the gates. */
#define UNIPHY_IDLE_RATE		1000000
#define UNIPHY_CALIB_TIMEOUT_US		(100 * USEC_PER_MSEC)

enum { UNIPHY_RX, UNIPHY_TX, UNIPHY_CLKS };

/**
 * struct uniphy_soc - what differs between the SoCs
 * @reset_ms: length of each reset of the lane
 * @ref: the lane has a clock output, and its reset clears that register
 */
struct uniphy_soc {
	unsigned int reset_ms;
	bool ref;
};

/**
 * struct uniphy_speed - a speed of a channel
 * @speed: in Mbit/s
 * @code: speed field of the channel or speed bits of the XPCS
 * @word: speed in the USXGMII code word
 * @rate: clock of the channel
 */
struct uniphy_speed {
	int speed;
	u16 code;
	u8 word;
	unsigned long rate;
};

/**
 * struct uniphy_mode - a mode of the lane
 * @interface: what phylink calls it
 * @phy: mode of the analog part
 * @ctrl: UNIPHY_MODE_CTRL
 * @rate: clock that the lane gives to the clock controller
 * @single: for a lane with one channel
 * @multi: for a lane with five channels
 */
struct uniphy_mode {
	phy_interface_t interface;
	u8 phy;
	u16 ctrl;
	unsigned long rate;
	bool single;
	bool multi;
};

/**
 * struct uniphy_channel - a channel of the lane and its MAC
 * @pcs: what phylink holds
 * @uniphy: the lane
 * @clks: clocks between the channel and its MAC
 * @index: number of the channel
 * @speed: last speed of the USXGMII code word
 * @used: a device tree node refers to the channel
 * @fixed: the other end is a switch and sends no code word
 * @sfp: the other end is an SFP cage
 * @on: phylink has enabled the channel
 */
struct uniphy_channel {
	struct phylink_pcs pcs;
	struct uniphy *uniphy;
	struct clk_bulk_data clks[UNIPHY_CLKS];
	unsigned int index;
	int speed;
	bool used;
	bool fixed;
	bool sfp;
	bool on;
};

/**
 * struct uniphy_clk - a clock that the lane gives to the clock controller
 * @hw: clock framework's part
 * @clk: handle to set the rate with
 * @rate: UNIPHY_IDLE_RATE while the lane is not running
 */
struct uniphy_clk {
	struct clk_hw hw;
	struct clk *clk;
	unsigned long rate;
};

/**
 * struct uniphy - a lane
 * @dev: its device
 * @soc: what differs between the SoCs
 * @regs: registers of the lane and, in pages, of the XPCS
 * @soft: reset of the digital part
 * @xpcs: reset of the XPCS, NULL without one
 * @raw: receive and transmit clock
 * @ref: clock output
 * @lock: of @mode and of the channels' @on
 * @mode: the running mode, NULL while the lane does not run
 * @locked: the mode stays: several MACs share the lane, or the other end is a
 *	switch that has trained on it
 * @error: why the lane has no channels to give, 0 if it has
 * @num: number of channels
 * @ch: the channels
 *
 * Each MAC's phylink serialises its own calls, but the MACs of one lane do not
 * know of each other. Without @lock @mode may be read: a lane that is started
 * has none before the registers can be used.
 */
struct uniphy {
	struct device *dev;
	const struct uniphy_soc *soc;
	struct regmap *regs;
	struct reset_control *soft;
	struct reset_control *xpcs;
	struct uniphy_clk raw[UNIPHY_CLKS];
	struct clk_hw ref;
	struct mutex lock;
	const struct uniphy_mode *mode;
	bool locked;
	int error;
	unsigned int num;
	struct uniphy_channel ch[] __counted_by(num);
};

static const struct uniphy_mode uniphy_modes[] = {
	{
		.interface = PHY_INTERFACE_MODE_PSGMII,
		.ctrl = UNIPHY_MODE_PSGMII | UNIPHY_MODE_CH0_MAC,
		.rate = 125000000,
		.multi = true,
	}, {
		.interface = PHY_INTERFACE_MODE_QSGMII,
		.phy = 3,
		.ctrl = UNIPHY_MODE_QSGMII | UNIPHY_MODE_CH0_MAC,
		.rate = 125000000,
		.multi = true,
	}, {
		.interface = PHY_INTERFACE_MODE_SGMII,
		.phy = 3,
		.ctrl = UNIPHY_MODE_SGMII | UNIPHY_MODE_CH0_MAC |
			UNIPHY_MODE_AN_STANDARD,
		.rate = 125000000,
		.single = true,
		.multi = true,
	}, {
		.interface = PHY_INTERFACE_MODE_1000BASEX,
		.phy = 3,
		.ctrl = UNIPHY_MODE_SGMII,
		.rate = 125000000,
		.single = true,
		.multi = true,
	}, {
		.interface = PHY_INTERFACE_MODE_2500BASEX,
		.phy = 5,
		.ctrl = UNIPHY_MODE_SGMII_PLUS | UNIPHY_MODE_CH0_MAC |
			UNIPHY_MODE_AN_STANDARD,
		.rate = 312500000,
		.single = true,
	}, {
		.interface = PHY_INTERFACE_MODE_USXGMII,
		.phy = 7,
		.ctrl = UNIPHY_MODE_XPCS,
		.rate = 312500000,
		.single = true,
	}, {
		.interface = PHY_INTERFACE_MODE_10GBASER,
		.ctrl = UNIPHY_MODE_XPCS,
		.rate = 312500000,
		.single = true,
	},
};

/* 2500BASE-X has its speed from the mode, its channel stays at the code of 1000. */
static const struct uniphy_speed uniphy_speeds[] = {
	{ SPEED_10,	0,	0,	2500000 },
	{ SPEED_100,	1,	0,	25000000 },
	{ SPEED_1000,	2,	0,	125000000 },
	{ SPEED_2500,	2,	0,	312500000 },
	{ }
};

static const struct uniphy_speed uniphy_xpcs_speeds[] = {
	{ SPEED_10,	0,			0,	1250000 },
	{ SPEED_100,	BIT(13),		1,	12500000 },
	{ SPEED_1000,	BIT(6),			2,	125000000 },
	{ SPEED_2500,	BIT(5),			4,	78125000 },
	{ SPEED_5000,	BIT(13) | BIT(5),	5,	156250000 },
	{ SPEED_10000,	BIT(13) | BIT(6),	3,	312500000 },
	{ }
};

static bool uniphy_mode_is_xpcs(const struct uniphy_mode *mode)
{
	return mode->ctrl & UNIPHY_MODE_XPCS;
}

static bool uniphy_has_mode(const struct uniphy *u,
			    const struct uniphy_mode *mode)
{
	if (uniphy_mode_is_xpcs(mode) && !u->xpcs)
		return false;

	return u->num > 1 ? mode->multi : mode->single;
}

static const struct uniphy_mode *uniphy_mode_find(const struct uniphy *u,
						  phy_interface_t interface)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(uniphy_modes); i++)
		if (uniphy_modes[i].interface == interface &&
		    uniphy_has_mode(u, &uniphy_modes[i]))
			return &uniphy_modes[i];

	return NULL;
}

/* The clocks towards the clock controller */

static struct uniphy_clk *to_uniphy_clk(struct clk_hw *hw)
{
	return container_of(hw, struct uniphy_clk, hw);
}

static unsigned long uniphy_raw_recalc_rate(struct clk_hw *hw,
					    unsigned long parent_rate)
{
	return to_uniphy_clk(hw)->rate;
}

/* The rate comes from this driver, and it knows what the mode gives. */
static int uniphy_raw_determine_rate(struct clk_hw *hw,
				     struct clk_rate_request *req)
{
	return 0;
}

static int uniphy_raw_set_rate(struct clk_hw *hw, unsigned long rate,
			       unsigned long parent_rate)
{
	to_uniphy_clk(hw)->rate = rate;

	return 0;
}

static const struct clk_ops uniphy_raw_ops = {
	.recalc_rate = uniphy_raw_recalc_rate,
	.determine_rate = uniphy_raw_determine_rate,
	.set_rate = uniphy_raw_set_rate,
};

static struct regmap *uniphy_ref_regs(struct clk_hw *hw)
{
	return container_of(hw, struct uniphy, ref)->regs;
}

static int uniphy_ref_enable(struct clk_hw *hw)
{
	return regmap_update_bits(uniphy_ref_regs(hw), UNIPHY_REFCLK,
				  UNIPHY_REFCLK_EN | UNIPHY_REFCLK_DRIVE,
				  UNIPHY_REFCLK_EN |
				  FIELD_PREP(UNIPHY_REFCLK_DRIVE,
					     UNIPHY_REFCLK_1V5));
}

static void uniphy_ref_disable(struct clk_hw *hw)
{
	regmap_clear_bits(uniphy_ref_regs(hw), UNIPHY_REFCLK, UNIPHY_REFCLK_EN);
}

static int uniphy_ref_is_enabled(struct clk_hw *hw)
{
	return regmap_test_bits(uniphy_ref_regs(hw), UNIPHY_REFCLK,
				UNIPHY_REFCLK_EN);
}

static unsigned long uniphy_ref_recalc_rate(struct clk_hw *hw,
					    unsigned long parent_rate)
{
	bool half = regmap_test_bits(uniphy_ref_regs(hw), UNIPHY_REFCLK,
				     UNIPHY_REFCLK_HALF) == 1;

	return half ? parent_rate / 2 : parent_rate;
}

static int uniphy_ref_determine_rate(struct clk_hw *hw,
				     struct clk_rate_request *req)
{
	req->rate = req->rate <= req->best_parent_rate / 2 ?
		    req->best_parent_rate / 2 : req->best_parent_rate;

	return 0;
}

static int uniphy_ref_set_rate(struct clk_hw *hw, unsigned long rate,
			       unsigned long parent_rate)
{
	return regmap_assign_bits(uniphy_ref_regs(hw), UNIPHY_REFCLK,
				  UNIPHY_REFCLK_HALF, rate < parent_rate);
}

static const struct clk_ops uniphy_ref_ops = {
	.enable = uniphy_ref_enable,
	.disable = uniphy_ref_disable,
	.is_enabled = uniphy_ref_is_enabled,
	.recalc_rate = uniphy_ref_recalc_rate,
	.determine_rate = uniphy_ref_determine_rate,
	.set_rate = uniphy_ref_set_rate,
};

static int uniphy_raw_register(struct uniphy *u)
{
	static const char * const names[] = { "rx", "tx" };
	unsigned int i;
	int ret;

	for (i = 0; i < UNIPHY_CLKS; i++) {
		struct uniphy_clk *raw = &u->raw[i];
		struct clk_init_data init = { .ops = &uniphy_raw_ops };

		/* Not idle, or setting that rate would change nothing. */
		raw->rate = 125000000;
		init.name = devm_kasprintf(u->dev, GFP_KERNEL, "%s_%s",
					   dev_name(u->dev), names[i]);
		if (!init.name)
			return -ENOMEM;
		raw->hw.init = &init;
		ret = devm_clk_hw_register(u->dev, &raw->hw);
		if (ret)
			return ret;
		raw->clk = devm_clk_hw_get_clk(u->dev, &raw->hw, NULL);
		if (IS_ERR(raw->clk))
			return PTR_ERR(raw->clk);
	}

	return 0;
}

static int uniphy_ref_register(struct uniphy *u)
{
	const struct clk_parent_data parent = { .fw_name = "ref" };
	struct clk_init_data init = {
		.ops = &uniphy_ref_ops,
		.parent_data = &parent,
		.num_parents = 1,
	};

	init.name = devm_kasprintf(u->dev, GFP_KERNEL, "%s_ref",
				   dev_name(u->dev));
	if (!init.name)
		return -ENOMEM;
	u->ref.init = &init;

	return devm_clk_hw_register(u->dev, &u->ref);
}

static int uniphy_clk_provider(struct uniphy *u, bool ref)
{
	struct clk_hw_onecell_data *data;
	unsigned int num = ref ? UNIPHY_CLK_REF + 1 : UNIPHY_CLK_TX + 1;

	data = devm_kzalloc(u->dev, struct_size(data, hws, num), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->num = num;
	data->hws[UNIPHY_CLK_RX] = &u->raw[UNIPHY_RX].hw;
	data->hws[UNIPHY_CLK_TX] = &u->raw[UNIPHY_TX].hw;
	if (ref)
		data->hws[UNIPHY_CLK_REF] = &u->ref;

	return devm_of_clk_add_hw_provider(u->dev, of_clk_hw_onecell_get, data);
}

/*
 * A channel's clock is a gate behind a divider behind a generator, and only the
 * generator can choose the lane as its source. The boot loader may have left it
 * on another one, which clk_set_rate() keeps if the rate fits.
 */
static int uniphy_clk_source(struct clk *clk, struct clk *raw)
{
	while ((clk = clk_get_parent(clk)))
		if (clk_has_parent(clk, raw))
			return clk_set_parent(clk, raw);

	return -EINVAL;
}

static int uniphy_channel_source(struct uniphy_channel *ch)
{
	struct uniphy_clk *raw = ch->uniphy->raw;
	int ret;

	ret = uniphy_clk_source(ch->clks[UNIPHY_RX].clk, raw[UNIPHY_RX].clk) ?:
	      uniphy_clk_source(ch->clks[UNIPHY_TX].clk, raw[UNIPHY_TX].clk);
	if (ret)
		dev_err(ch->uniphy->dev,
			"channel %u: no clock from the lane: %pe\n",
			ch->index, ERR_PTR(ret));

	return ret;
}

static int uniphy_raw_rate(struct uniphy *u, unsigned long rate)
{
	return clk_set_rate(u->raw[UNIPHY_RX].clk, rate) ?:
	       clk_set_rate(u->raw[UNIPHY_TX].clk, rate);
}

/* The lane */

static int uniphy_calibrated(struct uniphy *u, const struct uniphy_mode *mode)
{
	u32 val;
	int ret;

	ret = regmap_read_poll_timeout(u->regs, UNIPHY_CALIB, val,
				       val & UNIPHY_CALIB_DONE, USEC_PER_MSEC,
				       UNIPHY_CALIB_TIMEOUT_US);
	if (ret)
		dev_err(u->dev, "no calibration in %lu ms, mode %s\n",
			UNIPHY_CALIB_TIMEOUT_US / USEC_PER_MSEC,
			phy_modes(mode->interface));

	return ret;
}

/* On a lane with five channels SGMII names its channel, and none for 0. */
static u32 uniphy_mode_ctrl(const struct uniphy *u,
			    const struct uniphy_mode *mode)
{
	u32 ctrl = mode->ctrl;

	if (u->num == 1 || !(ctrl & UNIPHY_MODE_SGMII))
		return ctrl;

	ctrl &= ~UNIPHY_MODE_SGMII;
	if (u->ch[1].used)
		ctrl |= UNIPHY_MODE_SGMII_CH1;
	else if (u->ch[4].used)
		ctrl |= UNIPHY_MODE_SGMII_CH4;

	return ctrl;
}

/* Of the first @num channels, those that phylink has turned on */
static void uniphy_channels_stop(struct uniphy *u, unsigned int num)
{
	while (num--)
		if (u->ch[num].on)
			clk_bulk_disable_unprepare(UNIPHY_CLKS,
						   u->ch[num].clks);
}

static void uniphy_lane_stop(struct uniphy *u)
{
	if (u->mode)
		uniphy_channels_stop(u, u->num);
	u->mode = NULL;
	uniphy_raw_rate(u, UNIPHY_IDLE_RATE);
}

static int uniphy_lane_start(struct uniphy *u, const struct uniphy_mode *mode)
{
	unsigned int i;
	int ret;

	ret = uniphy_raw_rate(u, mode->rate);
	for (i = 0; !ret && i < u->num; i++)
		if (u->ch[i].used)
			ret = uniphy_channel_source(&u->ch[i]);
	if (ret)
		return ret;

	for (i = 0; i < u->num; i++) {
		if (!u->ch[i].on)
			continue;
		ret = clk_bulk_prepare_enable(UNIPHY_CLKS, u->ch[i].clks);
		if (ret) {
			uniphy_channels_stop(u, i);
			return ret;
		}
	}
	u->mode = mode;

	return 0;
}

/*
 * An access to a register of a lane in soft reset stops the bus of the SoC. The
 * clock framework and debugfs can come at any time, so only the cache answers
 * meanwhile. It has the clock output's register, which the reset clears.
 */
static int uniphy_soft_reset(struct uniphy *u)
{
	int ret;

	regcache_cache_only(u->regs, true);
	ret = reset_control_assert(u->soft);
	if (ret) {
		regcache_cache_only(u->regs, false);
		return ret;
	}
	fsleep(u->soc->reset_ms * USEC_PER_MSEC);
	ret = reset_control_deassert(u->soft);
	if (ret)
		return ret;
	regcache_mark_dirty(u->regs);
	regcache_cache_only(u->regs, false);

	return 0;
}

/**
 * uniphy_lane_set_mode() - bring the lane up in a mode
 * @u: the lane
 * @mode: the mode
 *
 * After an error the lane's PLL is off.
 *
 * Return: 0 or a negative error code.
 */
static int uniphy_lane_set_mode(struct uniphy *u,
				const struct uniphy_mode *mode)
{
	bool usxgmii = mode->interface == PHY_INTERFACE_MODE_USXGMII;
	bool sfp = false;
	unsigned int i;
	int ret;

	for (i = 0; i < u->num; i++)
		sfp |= u->ch[i].sfp;

	uniphy_lane_stop(u);
	regmap_update_bits(u->regs, UNIPHY_MISC2, UNIPHY_MISC2_PHY_MODE,
			   FIELD_PREP(UNIPHY_MISC2_PHY_MODE, mode->phy));
	regmap_clear_bits(u->regs, UNIPHY_PLL_RESET, UNIPHY_PLL_RUN);
	fsleep(u->soc->reset_ms * USEC_PER_MSEC);
	regmap_set_bits(u->regs, UNIPHY_PLL_RESET, UNIPHY_PLL_RUN);
	fsleep(u->soc->reset_ms * USEC_PER_MSEC);
	ret = uniphy_calibrated(u, mode) ?: reset_control_assert(u->xpcs);
	if (ret)
		goto err_stop;

	regmap_update_bits(u->regs, UNIPHY_MODE_CTRL, UNIPHY_MODE_ALL,
			   uniphy_mode_ctrl(u, mode));
	regmap_assign_bits(u->regs, UNIPHY_LINK_DETECT, UNIPHY_LINK_DETECT_LOS,
			   sfp);

	ret = uniphy_soft_reset(u);
	if (ret)
		goto err_stop;
	/* The clock output comes back even if the lane does not. */
	ret = uniphy_calibrated(u, mode);
	ret = regcache_sync(u->regs) ?: ret ?: uniphy_lane_start(u, mode);
	if (ret)
		goto err_stop;
	if (!uniphy_mode_is_xpcs(mode))
		return 0;

	ret = reset_control_deassert(u->xpcs);
	if (ret)
		goto err_stop;
	regmap_assign_bits(u->regs, XPCS_DIG_CTRL1, XPCS_USXG_EN, usxgmii);
	regmap_assign_bits(u->regs, XPCS_MII_AN_CTRL, XPCS_MII_AN_8BIT,
			   usxgmii);

	return 0;

err_stop:
	uniphy_lane_stop(u);
	reset_control_assert(u->xpcs);
	regmap_clear_bits(u->regs, UNIPHY_PLL_RESET, UNIPHY_PLL_RUN);

	return ret;
}

/* What phylink calls */

static struct uniphy_channel *to_uniphy_channel(struct phylink_pcs *pcs)
{
	return container_of(pcs, struct uniphy_channel, pcs);
}

static unsigned int uniphy_pcs_inband_caps(struct phylink_pcs *pcs,
					   phy_interface_t interface)
{
	if (interface == PHY_INTERFACE_MODE_10GBASER)
		return LINK_INBAND_DISABLE;

	return LINK_INBAND_DISABLE | LINK_INBAND_ENABLE;
}

/* Clocks of a lane that is in reset stand still, uniphy_lane_start() has them. */
static int uniphy_pcs_enable(struct phylink_pcs *pcs)
{
	struct uniphy_channel *ch = to_uniphy_channel(pcs);
	int ret;

	guard(mutex)(&ch->uniphy->lock);

	if (ch->on)
		return 0;

	if (ch->uniphy->mode) {
		ret = clk_bulk_prepare_enable(UNIPHY_CLKS, ch->clks);
		if (ret) {
			dev_err(ch->uniphy->dev, "channel %u: no clocks: %pe\n",
				ch->index, ERR_PTR(ret));
			return ret;
		}
	}
	ch->on = true;

	return 0;
}

/* phylink calls this after an uniphy_pcs_enable() that failed, too. */
static void uniphy_pcs_disable(struct phylink_pcs *pcs)
{
	struct uniphy_channel *ch = to_uniphy_channel(pcs);

	guard(mutex)(&ch->uniphy->lock);

	if (!ch->on)
		return;

	if (ch->uniphy->mode)
		clk_bulk_disable_unprepare(UNIPHY_CLKS, ch->clks);
	ch->on = false;
}

static void uniphy_channel_state(struct uniphy_channel *ch,
				 struct phylink_link_state *state)
{
	u32 val, code;

	regmap_read(ch->uniphy->regs, UNIPHY_CH_STS(ch->index), &val);
	code = FIELD_GET(UNIPHY_CH_STS_SPEED, val);
	state->link = val & UNIPHY_CH_STS_LINK && code <= 2;
	state->an_complete = state->link;
	if (!state->link)
		return;

	if (state->interface == PHY_INTERFACE_MODE_2500BASEX) {
		state->speed = SPEED_2500;
		state->duplex = DUPLEX_FULL;
	} else {
		state->speed = uniphy_speeds[code].speed;
		state->duplex = val & UNIPHY_CH_STS_FULL ? DUPLEX_FULL :
							   DUPLEX_HALF;
	}
	state->pause = (val & UNIPHY_CH_STS_RX_PAUSE ? MLO_PAUSE_RX : 0) |
		       (val & UNIPHY_CH_STS_TX_PAUSE ? MLO_PAUSE_TX : 0);
}

/*
 * The link is that of the lane: not every PHY sets the link bit of the code
 * word. A PHY can also have its link before it has put the new speed into the
 * code word, and phylink takes a speed only when a link comes up. So a change
 * of speed is reported as a link that was down in between.
 */
static void uniphy_xpcs_state(struct uniphy_channel *ch,
			      struct phylink_link_state *state)
{
	const struct uniphy_speed *s;
	u32 val, word;

	regmap_read(ch->uniphy->regs, XPCS_KR_STS1, &val);
	state->link = !!(val & XPCS_KR_STS1_LINK);
	if (!state->link)
		return;

	state->duplex = DUPLEX_FULL;
	if (state->interface == PHY_INTERFACE_MODE_10GBASER) {
		state->speed = SPEED_10000;
		return;
	}

	regmap_read(ch->uniphy->regs, XPCS_MII_AN_STS, &val);
	word = FIELD_GET(XPCS_USXG_AN_SPEED, val);
	for (s = uniphy_xpcs_speeds; s->speed; s++)
		if (s->word == word)
			break;
	state->an_complete = !!(val & XPCS_USXG_AN_LINK);
	state->speed = s->speed;
	state->link = s->speed && s->speed == ch->speed;
	ch->speed = s->speed;
}

static void uniphy_pcs_get_state(struct phylink_pcs *pcs, unsigned int neg_mode,
				 struct phylink_link_state *state)
{
	struct uniphy_channel *ch = to_uniphy_channel(pcs);
	const struct uniphy_mode *mode = ch->uniphy->mode;

	if (!mode)
		state->link = false;
	else if (uniphy_mode_is_xpcs(mode))
		uniphy_xpcs_state(ch, state);
	else
		uniphy_channel_state(ch, state);
}

/*
 * PHYs send their code word although phylink calls them out of band, and a
 * channel that is forced receives nothing from them. A switch sends none.
 */
static bool uniphy_channel_forced(const struct uniphy_channel *ch,
				  unsigned int neg_mode)
{
	return ch->fixed || neg_mode == PHYLINK_PCS_NEG_INBAND_DISABLED;
}

static int uniphy_lane_change(struct uniphy *u, const struct uniphy_mode *mode)
{
	guard(mutex)(&u->lock);

	if (mode == u->mode)
		return 0;
	/* Nobody has trained on a lane that did not start. */
	if (u->locked && u->mode)
		return -EINVAL;

	return uniphy_lane_set_mode(u, mode);
}

static int uniphy_pcs_config(struct phylink_pcs *pcs, unsigned int neg_mode,
			     phy_interface_t interface,
			     const unsigned long *advertising,
			     bool permit_pause_to_mac)
{
	struct uniphy_channel *ch = to_uniphy_channel(pcs);
	struct uniphy *u = ch->uniphy;
	const struct uniphy_mode *mode;
	int ret;

	mode = uniphy_mode_find(u, interface);
	if (!mode)
		return -EINVAL;

	ret = uniphy_lane_change(u, mode);
	if (ret)
		return ret;

	if (uniphy_mode_is_xpcs(mode))
		return regmap_assign_bits(u->regs, XPCS_MII_CTRL,
					  XPCS_MII_AN_EN,
					  neg_mode ==
					  PHYLINK_PCS_NEG_INBAND_ENABLED);

	return regmap_assign_bits(u->regs, UNIPHY_CH_CTRL(ch->index),
				  UNIPHY_CH_FORCE,
				  uniphy_channel_forced(ch, neg_mode));
}

static void uniphy_pcs_an_restart(struct phylink_pcs *pcs)
{
	struct uniphy_channel *ch = to_uniphy_channel(pcs);
	struct uniphy *u = ch->uniphy;

	if (!u->mode || uniphy_mode_is_xpcs(u->mode))
		return;

	regmap_set_bits(u->regs, UNIPHY_CH_CTRL(ch->index),
			UNIPHY_CH_AN_RESTART);
	regmap_clear_bits(u->regs, UNIPHY_CH_CTRL(ch->index),
			  UNIPHY_CH_AN_RESTART);
}

static void uniphy_pcs_link_up(struct phylink_pcs *pcs, unsigned int neg_mode,
			       phy_interface_t interface, int speed, int duplex)
{
	struct uniphy_channel *ch = to_uniphy_channel(pcs);
	unsigned int ctrl = UNIPHY_CH_CTRL(ch->index);
	struct uniphy *u = ch->uniphy;
	const struct uniphy_speed *s;
	bool xpcs;

	if (!u->mode)
		return;

	xpcs = uniphy_mode_is_xpcs(u->mode);
	for (s = xpcs ? uniphy_xpcs_speeds : uniphy_speeds; s->speed; s++)
		if (s->speed == speed)
			break;
	if (!s->speed ||
	    clk_set_rate(ch->clks[UNIPHY_RX].clk, s->rate) ||
	    clk_set_rate(ch->clks[UNIPHY_TX].clk, s->rate)) {
		dev_err(u->dev, "channel %u: no clock for %d Mbit/s\n",
			ch->index, speed);
		return;
	}

	/* The adapter between the clocks starts again at the new rate. */
	if (xpcs) {
		regmap_update_bits(u->regs, XPCS_MII_CTRL,
				   XPCS_MII_SPEED | XPCS_MII_FULL,
				   s->code | XPCS_MII_FULL);
		regmap_set_bits(u->regs, XPCS_DIG_CTRL1,
				XPCS_USXG_ADAPTER_RESET);
		return;
	}

	if (uniphy_channel_forced(ch, neg_mode))
		regmap_update_bits(u->regs, ctrl, UNIPHY_CH_SPEED,
				   FIELD_PREP(UNIPHY_CH_SPEED, s->code));
	regmap_clear_bits(u->regs, ctrl, UNIPHY_CH_ADAPTER_RUN);
	regmap_set_bits(u->regs, ctrl, UNIPHY_CH_ADAPTER_RUN);
}

/* A MAC that needs its receive clock for a reset asks with pcs_pre_init(). */
static const struct phylink_pcs_ops uniphy_pcs_ops = {
	.pcs_inband_caps	= uniphy_pcs_inband_caps,
	.pcs_pre_init		= uniphy_pcs_enable,
	.pcs_enable		= uniphy_pcs_enable,
	.pcs_disable		= uniphy_pcs_disable,
	.pcs_get_state		= uniphy_pcs_get_state,
	.pcs_config		= uniphy_pcs_config,
	.pcs_an_restart		= uniphy_pcs_an_restart,
	.pcs_link_up		= uniphy_pcs_link_up,
};

/* The probe */

/* A port of a switch or a MAC that is turned off in the device tree or above */
static bool uniphy_node_available(struct device_node *np)
{
	struct device_node *n;

	for (n = of_node_get(np); n; n = of_get_next_parent(n))
		if (!of_device_is_available(n)) {
			of_node_put(n);
			return false;
		}

	return true;
}

/* As phylink sees it: of_phy_is_fixed_link() is true for in-band status, too. */
static bool uniphy_node_fixed(struct device_node *np)
{
	struct device_node *fixed __free(device_node) =
		of_get_child_by_name(np, "fixed-link");

	return fixed || of_property_present(np, "fixed-link");
}

/* Take what a MAC's node says about the lane, and compare it with the others'. */
static int uniphy_consumer_add(struct uniphy *u, struct device_node *np,
			       unsigned int index, phy_interface_t *lane)
{
	const struct uniphy_mode *m;
	struct uniphy_channel *ch;
	phy_interface_t mode;
	int ret;

	ret = of_get_phy_mode(np, &mode);
	if (ret)
		return dev_err_probe(u->dev, ret, "%pOF has no phy-mode\n", np);
	if (index >= u->num || u->ch[index].used)
		return dev_err_probe(u->dev, -EINVAL,
				     "%pOF: channel %u is taken or missing\n",
				     np, index);
	m = uniphy_mode_find(u, mode);
	if (!m || (m->ctrl & UNIPHY_MODE_SGMII && index > 1 && index < 4))
		return dev_err_probe(u->dev, -EINVAL,
				     "%pOF: channel %u cannot do %s\n", np,
				     index, phy_modes(mode));
	if (*lane != PHY_INTERFACE_MODE_NA) {
		if (*lane != mode ||
		    (mode != PHY_INTERFACE_MODE_PSGMII &&
		     mode != PHY_INTERFACE_MODE_QSGMII))
			return dev_err_probe(u->dev, -EINVAL,
					     "%pOF wants %s on a lane with %s\n",
					     np, phy_modes(mode),
					     phy_modes(*lane));
		u->locked = true;
	}
	*lane = mode;

	ch = &u->ch[index];
	ch->used = true;
	ch->fixed = uniphy_node_fixed(np);
	ch->sfp = of_property_present(np, "sfp");
	u->locked |= ch->fixed;

	return 0;
}

static int uniphy_consumers(struct uniphy *u, phy_interface_t *lane)
{
	struct device_node *np;
	int ret;

	*lane = PHY_INTERFACE_MODE_NA;
	for_each_node_with_property(np, "pcs-handle") {
		struct of_phandle_args args;

		if (!uniphy_node_available(np) ||
		    of_parse_phandle_with_args(np, "pcs-handle", "#pcs-cells",
					       0, &args))
			continue;
		of_node_put(args.np);
		if (args.np != u->dev->of_node)
			continue;

		ret = uniphy_consumer_add(u, np, args.args[0], lane);
		if (ret) {
			of_node_put(np);
			return ret;
		}
	}

	return 0;
}

static int uniphy_channel_init(struct uniphy_channel *ch, phy_interface_t lane)
{
	static const char * const names[] = { "rx", "tx" };
	struct uniphy *u = ch->uniphy;
	unsigned int i;

	ch->pcs.ops = &uniphy_pcs_ops;
	ch->pcs.poll = true;
	if (u->locked)
		__set_bit(lane, ch->pcs.supported_interfaces);
	else
		for (i = 0; i < ARRAY_SIZE(uniphy_modes); i++)
			if (uniphy_has_mode(u, &uniphy_modes[i]))
				__set_bit(uniphy_modes[i].interface,
					  ch->pcs.supported_interfaces);

	for (i = 0; i < UNIPHY_CLKS; i++) {
		ch->clks[i].id = devm_kasprintf(u->dev, GFP_KERNEL, "ch%u_%s",
						ch->index, names[i]);
		if (!ch->clks[i].id)
			return -ENOMEM;
	}

	return devm_clk_bulk_get(u->dev, UNIPHY_CLKS, ch->clks);
}

static struct phylink_pcs *uniphy_xlate(struct fwnode_reference_args *spec,
					void *data)
{
	struct uniphy *u = data;

	if (u->error)
		return ERR_PTR(u->error);
	if (spec->nargs != 1 || spec->args[0] >= u->num ||
	    !u->ch[spec->args[0]].used)
		return ERR_PTR(-EINVAL);

	return &u->ch[spec->args[0]].pcs;
}

static const struct regmap_range_cfg uniphy_ranges[] = {
	{
		.range_min = XPCS_BASE,
		.range_max = XPCS_LAST,
		.selector_reg = UNIPHY_XPCS_PAGE,
		.selector_mask = GENMASK(12, 0),
		.window_start = UNIPHY_XPCS_WINDOW,
		.window_len = UNIPHY_XPCS_PAGE_SIZE,
	},
};

static const struct regmap_range uniphy_read_range[] = {
	regmap_reg_range(UNIPHY_REFCLK, UNIPHY_REFCLK),
	regmap_reg_range(UNIPHY_CALIB, UNIPHY_CALIB),
	regmap_reg_range(UNIPHY_MISC2, UNIPHY_MISC2),
	regmap_reg_range(UNIPHY_MODE_CTRL, UNIPHY_MODE_CTRL),
	regmap_reg_range(UNIPHY_CH_CTRL(0), UNIPHY_CH_STS(UNIPHY_CHANNELS - 1)),
	regmap_reg_range(UNIPHY_LINK_DETECT, UNIPHY_LINK_DETECT),
	regmap_reg_range(UNIPHY_PLL_RESET, UNIPHY_PLL_RESET),
	regmap_reg_range(UNIPHY_XPCS_PAGE, UNIPHY_XPCS_PAGE),
	regmap_reg_range(XPCS_BASE, XPCS_LAST),
};

static const struct regmap_access_table uniphy_read_table = {
	.yes_ranges = uniphy_read_range,
	.n_yes_ranges = ARRAY_SIZE(uniphy_read_range),
};

/* A dump of the registers leaves these out: a read in reset stops the bus. */
static const struct regmap_range uniphy_xpcs_range[] = {
	regmap_reg_range(UNIPHY_XPCS_PAGE, UNIPHY_XPCS_PAGE),
	regmap_reg_range(XPCS_BASE, XPCS_LAST),
};

static const struct regmap_access_table uniphy_xpcs_table = {
	.yes_ranges = uniphy_xpcs_range,
	.n_yes_ranges = ARRAY_SIZE(uniphy_xpcs_range),
};

static bool uniphy_volatile_reg(struct device *dev, unsigned int reg)
{
	return reg != UNIPHY_REFCLK;
}

static const struct regmap_config uniphy_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = XPCS_LAST,
	.ranges = uniphy_ranges,
	.num_ranges = ARRAY_SIZE(uniphy_ranges),
	.rd_table = &uniphy_read_table,
	.precious_table = &uniphy_xpcs_table,
	.volatile_reg = uniphy_volatile_reg,
	.cache_type = REGCACHE_MAPLE,
};

/* A KUnit test has the registers in memory. */
VISIBLE_IF_KUNIT struct regmap *
uniphy_regs(struct platform_device *pdev, const struct regmap_config *config)
{
	void __iomem *base;

	KUNIT_STATIC_STUB_REDIRECT(uniphy_regs, pdev, config);

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return ERR_CAST(base);

	return devm_regmap_init_mmio(&pdev->dev, base, config);
}
EXPORT_SYMBOL_IF_KUNIT(uniphy_regs);

static unsigned int uniphy_num_channels(struct device_node *np)
{
	char name[sizeof("ch0_rx")];
	unsigned int n;

	for (n = 0; n < UNIPHY_CHANNELS; n++) {
		snprintf(name, sizeof(name), "ch%u_rx", n);
		if (of_property_match_string(np, "clock-names", name) < 0)
			break;
	}

	return n;
}

static int uniphy_bus_clocks(struct uniphy *u)
{
	struct clk *clk;

	clk = devm_clk_get_enabled(u->dev, "sys");
	if (IS_ERR(clk))
		return dev_err_probe(u->dev, PTR_ERR(clk), "no sys clock\n");
	clk = devm_clk_get_enabled(u->dev, "ahb");
	if (IS_ERR(clk))
		return dev_err_probe(u->dev, PTR_ERR(clk), "no ahb clock\n");

	return 0;
}

static void uniphy_ref_stop(void *ref)
{
	clk_disable_unprepare(ref);
}

static int uniphy_ref_start(struct uniphy *u)
{
	struct clk *ref = devm_clk_hw_get_clk(u->dev, &u->ref, NULL);
	int ret;

	ret = PTR_ERR_OR_ZERO(ref) ?: clk_prepare_enable(ref);
	if (ret)
		return dev_err_probe(u->dev, ret, "no clock output\n");

	return devm_add_action_or_reset(u->dev, uniphy_ref_stop, ref);
}

static int uniphy_init(struct platform_device *pdev, struct uniphy *u)
{
	struct device *dev = u->dev;
	phy_interface_t lane;
	unsigned int i;
	int ret;

	if (!u->num)
		return dev_err_probe(dev, -EINVAL, "no channel clocks\n");

	u->soft = devm_reset_control_get_exclusive(dev, "soft");
	if (IS_ERR(u->soft))
		return dev_err_probe(dev, PTR_ERR(u->soft), "no soft reset\n");
	u->xpcs = devm_reset_control_get_optional_exclusive(dev, "xpcs");
	if (IS_ERR(u->xpcs))
		return dev_err_probe(dev, PTR_ERR(u->xpcs), "no xpcs reset\n");

	ret = uniphy_consumers(u, &lane);
	if (ret)
		return ret;
	ret = uniphy_raw_register(u);
	if (ret)
		return ret;

	/*
	 * Nobody uses the lane. The boot loader may have left gates open behind
	 * it, and a gate closes only while its clock runs. At the idle rate the
	 * clock controller has another source for them, then the lane can stop.
	 */
	if (lane == PHY_INTERFACE_MODE_NA)
		return uniphy_clk_provider(u, false) ?:
		       uniphy_raw_rate(u, UNIPHY_IDLE_RATE) ?:
		       reset_control_assert(u->xpcs) ?:
		       reset_control_assert(u->soft);

	u->regs = uniphy_regs(pdev, &uniphy_regmap_config);
	if (IS_ERR(u->regs))
		return PTR_ERR(u->regs);
	ret = uniphy_bus_clocks(u) ?: reset_control_deassert(u->soft);
	if (ret)
		return ret;
	if (u->soc->ref) {
		ret = uniphy_ref_register(u);
		if (ret)
			return ret;
	}

	ret = uniphy_clk_provider(u, u->soc->ref);
	if (ret)
		return ret;
	for (i = 0; i < u->num; i++) {
		if (!u->ch[i].used)
			continue;
		ret = uniphy_channel_init(&u->ch[i], lane);
		if (ret)
			return ret;
	}

	/*
	 * A lane that does not start costs its own ports the link, no others:
	 * the clock controller has it at the idle rate by now.
	 */
	uniphy_lane_set_mode(u, uniphy_mode_find(u, lane));

	return u->soc->ref ? uniphy_ref_start(u) : 0;
}

static int uniphy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	unsigned int i, num;
	struct uniphy *u;

	num = uniphy_num_channels(dev->of_node);
	u = devm_kzalloc(dev, struct_size(u, ch, num), GFP_KERNEL);
	if (!u)
		return -ENOMEM;

	u->num = num;
	u->dev = dev;
	u->soc = of_device_get_match_data(dev);
	mutex_init(&u->lock);
	for (i = 0; i < num; i++) {
		u->ch[i].uniphy = u;
		u->ch[i].index = i;
	}

	/* A MAC would wait for ever for a lane that is not there. */
	u->error = uniphy_init(pdev, u);
	if (u->error == -EPROBE_DEFER)
		return u->error;

	return PTR_ERR_OR_ZERO(devm_fwnode_pcs_add_provider(dev,
							    dev_fwnode(dev),
							    uniphy_xlate, u));
}

/*
 * Reset times: Qualcomm's qca-ssdk, adpt_hppe_uniphy.c for IPQ8074,
 * adpt_cppe_uniphy.c for IPQ6018 and adpt_mp_uniphy.c for IPQ5018.
 */
static const struct uniphy_soc uniphy_ipq5018 = {
	.reset_ms = 100,
	.ref = true,
};

static const struct uniphy_soc uniphy_ipq6018 = {
	.reset_ms = 100,
};

static const struct uniphy_soc uniphy_ipq8074 = {
	.reset_ms = 1,
};

static const struct of_device_id uniphy_of_match[] = {
	{ .compatible = "qcom,ipq5018-uniphy", .data = &uniphy_ipq5018 },
	{ .compatible = "qcom,ipq6018-uniphy", .data = &uniphy_ipq6018 },
	{ .compatible = "qcom,ipq8074-uniphy", .data = &uniphy_ipq8074 },
	{ }
};

/* A second probe would restart a lane that its PHY or switch has trained on. */
static struct platform_driver uniphy_driver = {
	.probe = uniphy_probe,
	.driver = {
		.name = "qcom-uniphy-pcs",
		.of_match_table = uniphy_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(uniphy_driver);
