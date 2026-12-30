// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The lanes between the MACs and their PHYs: drivers/net/pcs/pcs-qcom-uniphy.c
 * on the board of ppe_test_hw.c, with the registers of the lanes in memory. The
 * registers and what they hold in each mode are those of Qualcomm's switch
 * driver (qca-ssdk, hppe_uniphy_reg.h and adpt_hppe_uniphy.c).
 */

#include <kunit/static_stub.h>
#include <linux/bitfield.h>
#include <linux/clk-provider.h>
#include <linux/clk.h>
#include <linux/ktime.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pcs/pcs.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include <dt-bindings/net/qcom,ipq5018-uniphy.h>

#include "../../../pcs/pcs-qcom-uniphy.h"
#include "ppe_test_hw.h"

/* Registers of a lane */
#define PPE_TEST_REFCLK		0x074
#define PPE_TEST_CALIB		0x1e0
#define PPE_TEST_MISC2		0x218
#define   PPE_TEST_PHY_MODE	GENMASK(6, 4)
#define PPE_TEST_MODE		0x46c
#define   PPE_TEST_MODE_BITS	(GENMASK(13, 8) | GENMASK(6, 4) | GENMASK(2, 0))
#define PPE_TEST_CH(_ch)	(0x480 + 0x18 * (_ch))
#define   PPE_TEST_CH_SPEED	GENMASK(2, 1)
#define   PPE_TEST_CH_FORCE	BIT(3)
#define   PPE_TEST_CH_AN	BIT(7)
#define   PPE_TEST_CH_ADAPTER	BIT(11)
#define PPE_TEST_STS(_ch)	(0x488 + 0x18 * (_ch))
#define PPE_TEST_LOS		0x570
#define   PPE_TEST_LOS_SFP	GENMASK(8, 6)
#define PPE_TEST_PLL		0x780
#define   PPE_TEST_PLL_RUN	BIT(6)
#define PPE_TEST_LANE_REGS	0x800

/* The XPCS, by the numbers of its registers, 256 of them in a window */
#define PPE_TEST_WINDOW		0x8000
#define PPE_TEST_PAGE_SEL	0x83fc
#define PPE_TEST_WINDOW_END	0x8400
#define PPE_TEST_KR_STS		0x030020
#define PPE_TEST_DIG_CTRL	0x038000
#define   PPE_TEST_USXG		BIT(9)
#define   PPE_TEST_USXG_ADAPTER	BIT(10)
#define PPE_TEST_MII_CTRL	0x1f0000
#define   PPE_TEST_MII_SPEED	(BIT(13) | BIT(6) | BIT(5))
#define   PPE_TEST_MII_FULL	BIT(8)
#define   PPE_TEST_MII_AN	BIT(12)
#define PPE_TEST_AN_CTRL	0x1f8001
#define   PPE_TEST_AN_8BIT	BIT(8)
#define PPE_TEST_AN_STS		0x1f8002

static const u32 ppe_test_xpcs_regs[] = {
	PPE_TEST_KR_STS, PPE_TEST_DIG_CTRL, PPE_TEST_MII_CTRL, PPE_TEST_AN_CTRL,
	PPE_TEST_AN_STS,
};

/* What a boot loader leaves in fields that are not the driver's */
#define PPE_TEST_REST		0xa5a5a5a5

/**
 * struct ppe_test_lane_soc - a chip with such lanes
 * @soc: its switch, or one whose clocks are like its own
 * @name: for messages
 * @compatible: of its lanes
 * @reset_ms: how long the vendor's driver holds each reset
 * @ref: the lanes pass on a clock, and have no XPCS
 */
struct ppe_test_lane_soc {
	const struct ppe_soc *soc;
	const char *name;
	const char *compatible;
	unsigned int reset_ms;
	bool ref;
};

static const struct ppe_test_lane_soc ppe_test_lane_socs[] = {
	{ &ppe_soc_ipq8074, "ipq8074", "qcom,ipq8074-uniphy", 1 },
	{ &ppe_soc_ipq6018, "ipq6018", "qcom,ipq6018-uniphy", 100 },
	{ &ppe_soc_ipq8074, "ipq5018", "qcom,ipq5018-uniphy", 100, true },
};
KUNIT_ARRAY_PARAM_DESC(ppe_test_lane_soc, ppe_test_lane_socs, name);

#define PPE_TEST_LANE_CASE(_name)					\
	KUNIT_CASE_PARAM_ATTR(_name, ppe_test_lane_soc_gen_params,	\
			      { .speed = KUNIT_SPEED_SLOW })

struct ppe_test_lanes;

/**
 * struct ppe_test_lane - a lane as the hardware has it
 * @l: all of them
 * @num: which one
 * @np: its node
 * @pdev: its device
 * @config: what the driver says about its registers
 * @reg: its registers
 * @xpcs: those of ppe_test_xpcs_regs[]
 * @page: page of the XPCS in the window
 * @wait: reads until it is calibrated, unless that has taken long enough
 * @began: when the calibration at hand did
 * @deaf: calibrations that never end, a bit for each of the next ones
 * @stuck: the calibration at hand does not end
 * @refclk: what the boot loader leaves in PPE_TEST_REFCLK
 * @cold: the boot loader leaves it in reset
 * @in_reset: called while it is in reset
 * @clk: for that, its clock output
 * @step: for that, what to do
 * @calibrated: calibrations so far
 * @asked: restarts of the negotiation
 * @adapted: restarts of the adapter between the clocks
 * @rate: rate of the channel's clocks when it last did, both the same
 * @phy: mode of the analog part when it last left its reset
 * @mode: the lane's mode when it last left its reset
 * @since: when each reset began
 * @tick: the same in jiffies, which is what a sleep counts
 * @reads: registers that were read or written
 * @bad: things that would go wrong
 * @why: the first of them
 */
struct ppe_test_lane {
	struct ppe_test_lanes *l;
	unsigned int num;
	struct device_node *np;
	struct platform_device *pdev;
	const struct regmap_config *config;
	u32 reg[PPE_TEST_LANE_REGS / 4];
	u32 xpcs[ARRAY_SIZE(ppe_test_xpcs_regs)];
	u32 page;
	unsigned int wait;
	ktime_t began;
	u32 deaf;
	bool stuck;
	u32 refclk;
	bool cold;
	void (*in_reset)(struct ppe_test_lane *lane);
	struct clk *clk;
	unsigned int step;
	unsigned int calibrated;
	unsigned int asked;
	unsigned int adapted;
	unsigned long rate;
	u32 phy;
	u32 mode;
	ktime_t since[2];
	unsigned long tick[2];
	unsigned int reads;
	unsigned int bad;
	const char *why;
};

/**
 * struct ppe_test_lanes - the lanes of a board
 * @hw: the board
 * @soc: the chip
 * @lane: the lanes. The first one has five channels.
 * @fast: sleeps return at once
 */
struct ppe_test_lanes {
	struct ppe_test_hw *hw;
	const struct ppe_test_lane_soc *soc;
	struct ppe_test_lane lane[PPE_TEST_PCS];
	bool fast;
};

/* The registers */

static void ppe_test_lane_bad(struct ppe_test_lane *lane, const char *why)
{
	if (!lane->bad++)
		lane->why = why;
}

static bool ppe_test_held(const struct ppe_test_lane *lane, bool xpcs)
{
	return lane->l->hw->asserted & BIT(PPE_TEST_RST_LANE + 2 * lane->num + xpcs);
}

static u32 *ppe_test_lane_reg(struct ppe_test_lane *lane, u32 reg)
{
	return &lane->reg[reg / 4];
}

static u32 *ppe_test_xpcs_reg(struct ppe_test_lane *lane, u32 reg)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ppe_test_xpcs_regs); i++)
		if (ppe_test_xpcs_regs[i] == reg)
			return &lane->xpcs[i];

	return NULL;
}

/* The gate of a channel, 1 for the transmit direction */
static struct ppe_test_clk *ppe_test_gate(struct ppe_test_lane *lane,
					  unsigned int ch, unsigned int dir)
{
	unsigned int port = lane->num ? 4 + lane->num : ch + 1;

	return &lane->l->hw->clk[8 * port + 1 + 3 * dir];
}

/* Before it stops, whoever has a gate open behind it has to close it. */
static void ppe_test_lane_stops(struct ppe_test_lane *lane)
{
	struct ppe_test_hw *hw = lane->l->hw;
	unsigned int port, dir;

	for (port = 1; port <= 6; port++)
		for (dir = 0; dir < 2; dir++) {
			const struct ppe_test_clk *gate =
				&hw->clk[8 * port + 1 + 3 * dir];

			if (gate->on && ppe_test_gate_lane(gate) == lane->num)
				ppe_test_lane_bad(lane, "it stops under an open gate");
		}
}

/* Whether it gives a clock now, with its reset as it is about to be */
static void ppe_test_lane_power(struct ppe_test_lane *lane, bool held)
{
	bool on = *ppe_test_lane_reg(lane, PPE_TEST_PLL) & PPE_TEST_PLL_RUN &&
		  !held && !lane->stuck;

	__assign_bit(lane->num, &lane->l->hw->lanes_off, !on);
}

/* A guest that does not run for 100 ms leaves the driver two looks. */
static bool ppe_test_lane_settled(struct ppe_test_lane *lane)
{
	if (lane->wait)
		lane->wait--;

	return !lane->wait || ktime_ms_delta(ktime_get(), lane->began) >= 10;
}

static void ppe_test_lane_calibrate(struct ppe_test_lane *lane)
{
	lane->calibrated++;
	lane->wait = 3;
	lane->began = ktime_get();
	lane->stuck = lane->deaf & 1;
	lane->deaf >>= 1;
}

/*
 * A reset has been held for as long as the vendor holds it. msleep() counts ticks,
 * and those of a guest that did not run for a while follow each other faster:
 * either of the two clocks may say that it was long enough.
 */
static void ppe_test_lane_long(struct ppe_test_lane *lane, unsigned int i)
{
	s64 us = ktime_us_delta(ktime_get(), lane->since[i]);
	unsigned int ms = lane->l->soc->reset_ms;

	if (!lane->l->fast && us < ms * USEC_PER_MSEC &&
	    jiffies - lane->tick[i] < msecs_to_jiffies(ms)) {
		ppe_test_lane_bad(lane, "a reset is too short");
		kunit_info(lane->l->hw->test, "reset %u was held for %lld us\n", i, us);
	}
}

/* An access to a lane without a clock or in reset stops the bus for good. */
static void ppe_test_lane_touch(struct ppe_test_lane *lane)
{
	const struct ppe_test_clk *clk =
		&lane->l->hw->clk[PPE_TEST_CLK_LANE + 2 * lane->num];

	lane->reads++;
	if (!clk[0].on || !clk[1].on)
		ppe_test_lane_bad(lane, "a register without its clocks");
	if (ppe_test_held(lane, false))
		ppe_test_lane_bad(lane, "a register while the lane is in reset");
}

/* The same for the XPCS, whose reset is its own */
static bool ppe_test_xpcs_runs(struct ppe_test_lane *lane)
{
	if (!ppe_test_held(lane, true))
		return true;
	ppe_test_lane_bad(lane, "the XPCS is in reset");

	return false;
}

static u32 *ppe_test_window(struct ppe_test_lane *lane, unsigned int reg)
{
	u32 *at;

	if (!ppe_test_xpcs_runs(lane))
		return NULL;
	at = ppe_test_xpcs_reg(lane, lane->page << 8 |
				     (reg - PPE_TEST_WINDOW) / 4);
	if (!at)
		ppe_test_lane_bad(lane, "a register of the XPCS there is not");

	return at;
}

static int ppe_test_lane_read(void *ctx, unsigned int reg, unsigned int *val)
{
	struct ppe_test_lane *lane = ctx;
	u32 *at;

	ppe_test_lane_touch(lane);
	*val = 0;
	if (reg == PPE_TEST_PAGE_SEL) {
		if (ppe_test_xpcs_runs(lane))
			*val = lane->page;
	} else if (reg >= PPE_TEST_WINDOW) {
		at = ppe_test_window(lane, reg);
		if (at)
			*val = *at;
	} else if (reg >= PPE_TEST_LANE_REGS) {
		ppe_test_lane_bad(lane, "a register there is not");
	} else {
		*val = *ppe_test_lane_reg(lane, reg);
		if (reg == PPE_TEST_CALIB && !lane->stuck &&
		    *ppe_test_lane_reg(lane, PPE_TEST_PLL) & PPE_TEST_PLL_RUN &&
		    ppe_test_lane_settled(lane))
			*val |= BIT(7);
	}

	return 0;
}

static unsigned long ppe_test_gate_rate(struct ppe_test_lane *lane,
					unsigned int ch)
{
	unsigned long rx = clk_hw_get_rate(&ppe_test_gate(lane, ch, 0)->hw);
	unsigned long tx = clk_hw_get_rate(&ppe_test_gate(lane, ch, 1)->hw);

	if (rx != tx)
		ppe_test_lane_bad(lane, "the directions have different clocks");

	return rx;
}

static void ppe_test_lane_pll(struct ppe_test_lane *lane, u32 was, u32 val)
{
	if (was & ~val & PPE_TEST_PLL_RUN) {
		ppe_test_lane_stops(lane);
		lane->since[0] = ktime_get();
		lane->tick[0] = jiffies;
	}
	if (~was & val & PPE_TEST_PLL_RUN) {
		ppe_test_lane_long(lane, 0);
		lane->phy = *ppe_test_lane_reg(lane, PPE_TEST_MISC2);
		ppe_test_lane_calibrate(lane);
	}
	ppe_test_lane_power(lane, ppe_test_held(lane, false));
}

static int ppe_test_lane_write(void *ctx, unsigned int reg, unsigned int val)
{
	struct ppe_test_lane *lane = ctx;
	unsigned int ch;
	u32 *at, was;

	ppe_test_lane_touch(lane);
	if (reg == PPE_TEST_PAGE_SEL) {
		if (ppe_test_xpcs_runs(lane))
			lane->page = val;
		return 0;
	}
	if (reg >= PPE_TEST_WINDOW) {
		at = ppe_test_window(lane, reg);
		if (!at)
			return 0;
		if (at == ppe_test_xpcs_reg(lane, PPE_TEST_DIG_CTRL) &&
		    val & PPE_TEST_USXG_ADAPTER) {
			lane->adapted++;
			lane->rate = ppe_test_gate_rate(lane, 0);
			val &= ~PPE_TEST_USXG_ADAPTER;
		}
		*at = val;
		return 0;
	}
	if (reg >= PPE_TEST_LANE_REGS) {
		ppe_test_lane_bad(lane, "a register there is not");
		return 0;
	}

	at = ppe_test_lane_reg(lane, reg);
	was = *at;
	*at = val;
	if (reg == PPE_TEST_PLL)
		ppe_test_lane_pll(lane, was, val);
	for (ch = 0; ch < 5; ch++) {
		if (reg != PPE_TEST_CH(ch))
			continue;
		lane->asked += !!(~was & val & PPE_TEST_CH_AN);
		if (~was & val & PPE_TEST_CH_ADAPTER) {
			lane->adapted++;
			lane->rate = ppe_test_gate_rate(lane, ch);
		}
	}

	return 0;
}

static const struct regmap_bus ppe_test_lane_bus = {
	.fast_io = true,
	.reg_read = ppe_test_lane_read,
	.reg_write = ppe_test_lane_write,
};

static struct device_node *ppe_test_lane_node(struct ppe_test_lanes *l,
					      unsigned int i)
{
	return l->lane[i].np;
}

/* Called before a reset is asserted or released */
static void ppe_test_lane_reset(struct ppe_test_hw *hw, unsigned int id, bool on)
{
	struct ppe_test_lanes *l = hw->lanes;
	struct ppe_test_lane *lane = &l->lane[id / 2];
	bool xpcs = id % 2;

	if (xpcs) {
		if (!on && ppe_test_held(lane, false))
			ppe_test_lane_bad(lane, "the XPCS starts before the lane");
		return;
	}
	if (on) {
		ppe_test_lane_stops(lane);
		lane->since[1] = ktime_get();
		lane->tick[1] = jiffies;
		if (l->soc->ref)
			*ppe_test_lane_reg(lane, PPE_TEST_REFCLK) = 0;
	}
	if (!on) {
		if (lane->in_reset)
			lane->in_reset(lane);
		ppe_test_lane_long(lane, 1);
		if (!ppe_test_held(lane, true) &&
		    of_property_match_string(ppe_test_lane_node(l, lane->num),
					     "reset-names", "xpcs") >= 0)
			ppe_test_lane_bad(lane, "the XPCS is not in reset");
		lane->mode = *ppe_test_lane_reg(lane, PPE_TEST_MODE);
		ppe_test_lane_calibrate(lane);
	}
	ppe_test_lane_power(lane, on);
}

/* The board */

static struct regmap *ppe_test_lane_regs(struct platform_device *pdev,
					 const struct regmap_config *config)
{
	struct ppe_test_hw *hw = kunit_get_current_test()->priv;
	struct ppe_test_lanes *l = hw->lanes;
	unsigned int i;

	for (i = 0; i < PPE_TEST_PCS; i++)
		if (ppe_test_lane_node(l, i) == pdev->dev.of_node) {
			l->lane[i].config = config;
			return devm_regmap_init(&pdev->dev, &ppe_test_lane_bus,
						&l->lane[i], config);
		}

	return ERR_PTR(-ENODEV);
}

static const char *ppe_test_port_name(struct ppe_test_lanes *l,
				      unsigned int port)
{
	return ppe_test_name(l->hw->test, "ethernet-ports/ethernet-port@%u", port);
}

static void ppe_test_text(struct ppe_test_lanes *l, struct device_node *np,
			  const char *prop, const char *text)
{
	ppe_test_prop(l->hw->test, np, prop, text, text ? strlen(text) + 1 : 0);
}

static void ppe_test_unused(struct ppe_test_lanes *l, unsigned int port)
{
	ppe_test_text(l, ppe_test_node(l->hw, ppe_test_port_name(l, port)),
		      "status", "disabled");
}

/* Connect a port to a channel. What is on the other end is not said. */
static struct device_node *ppe_test_used(struct ppe_test_lanes *l,
					 unsigned int port, unsigned int lane,
					 unsigned int ch, const char *mode)
{
	struct device_node *np = ppe_test_node(l->hw, ppe_test_port_name(l, port));
	const __be32 to[] = {
		cpu_to_be32(ppe_test_lane_node(l, lane)->phandle),
		cpu_to_be32(ch),
	};

	ppe_test_text(l, np, "status", "okay");
	ppe_test_text(l, np, "managed", NULL);
	ppe_test_text(l, np, "phy-mode", mode);
	ppe_test_prop(l->hw->test, np, "pcs-handle", to, sizeof(to));

	return np;
}

static struct phylink_pcs *ppe_test_pcs_get(struct ppe_test_lanes *l,
					    unsigned int port)
{
	struct device_node *np = ppe_test_node(l->hw, ppe_test_port_name(l, port));

	return fwnode_pcs_get(of_fwnode_handle(np), 0);
}

/* The registers, resets and clocks as a boot loader leaves them */
static void ppe_test_lane_fill(struct ppe_test_lane *lane)
{
	unsigned int i, ch, dir;

	for (i = 0; i < ARRAY_SIZE(lane->reg); i++)
		lane->reg[i] = PPE_TEST_REST;
	*ppe_test_lane_reg(lane, PPE_TEST_CALIB) &= ~BIT(7);
	*ppe_test_lane_reg(lane, PPE_TEST_PLL) = 0x2ff;
	*ppe_test_lane_reg(lane, PPE_TEST_REFCLK) = lane->refclk;
	for (ch = 0; ch < 5; ch++) {
		*ppe_test_lane_reg(lane, PPE_TEST_CH(ch)) &= ~PPE_TEST_CH_AN;
		*ppe_test_lane_reg(lane, PPE_TEST_STS(ch)) = 0;
	}
	for (i = 0; i < ARRAY_SIZE(lane->xpcs); i++)
		lane->xpcs[i] = PPE_TEST_REST & ~PPE_TEST_USXG_ADAPTER;
	*ppe_test_xpcs_reg(lane, PPE_TEST_KR_STS) = 0;
	*ppe_test_xpcs_reg(lane, PPE_TEST_AN_STS) = 0;
	lane->l->hw->asserted &= ~(3UL << (PPE_TEST_RST_LANE + 2 * lane->num));
	if (lane->cold) {
		lane->l->hw->asserted |= (lane->l->soc->ref ? 1UL : 3UL) <<
					 (PPE_TEST_RST_LANE + 2 * lane->num);
		*ppe_test_lane_reg(lane, PPE_TEST_PLL) = 0x2bf;
	}
	lane->stuck = false;
	ppe_test_lane_power(lane, lane->cold);
	/* Port 5 is behind the second lane. */
	for (ch = 0; ch < (lane->num ? 1 : 4); ch++)
		for (dir = 0; dir < 2; dir++)
			ppe_test_gate(lane, ch, dir)[2].from = PPE_TEST_LANE;
}

/*
 * Returns whether its driver has taken it. It does that also with a lane that
 * cannot be used, and has no channel to give then.
 */
static bool ppe_test_lane_start(struct ppe_test_lanes *l, unsigned int i)
{
	struct ppe_test_lane *lane = &l->lane[i];
	struct kunit *test = l->hw->test;

	ppe_test_lane_fill(lane);
	lane->calibrated = 0;
	lane->asked = 0;
	lane->adapted = 0;
	lane->reads = 0;
	lane->pdev = of_platform_device_create(ppe_test_lane_node(l, i),
					       ppe_test_name(test, "ppe-lane%u", i),
					       l->hw->dev);
	KUNIT_ASSERT_NOT_NULL(test, lane->pdev);

	return device_is_bound(&lane->pdev->dev);
}

/* Nothing has gone wrong so far, and what has been taken is given back. */
static void ppe_test_lane_check(struct ppe_test_lane *lane, bool bound)
{
	struct ppe_test_hw *hw = lane->l->hw;
	struct kunit *test = hw->test;
	unsigned int i;

	KUNIT_EXPECT_EQ_MSG(test, lane->bad, 0, "lane %u: %s", lane->num,
			    lane->why);
	KUNIT_EXPECT_EQ(test, hw->stuck, 0);
	lane->bad = 0;
	hw->stuck = 0;
	for (i = 0; !bound && i < 2; i++)
		KUNIT_EXPECT_EQ_MSG(test,
				    hw->clk[PPE_TEST_CLK_LANE + 2 * lane->num + i].on,
				    0, "lane %u, clock %u", lane->num, i);
}

static void ppe_test_lane_stop(struct ppe_test_lanes *l, unsigned int i)
{
	struct ppe_test_lane *lane = &l->lane[i];

	if (!lane->pdev)
		return;
	of_platform_device_destroy(&lane->pdev->dev, NULL);
	lane->pdev = NULL;
	ppe_test_lane_check(lane, false);
}

/* The nodes of the lanes for the chip. No port has one if not @used. */
static void ppe_test_lanes_tree(struct ppe_test_lanes *l, bool used)
{
	static const char names[] = "sys\0ahb\0ch0_rx\0ch0_tx\0ref";
	struct ppe_test_hw *hw = l->hw;
	struct kunit *test = hw->test;
	struct device_node *np, *clocks;
	unsigned int i, j;

	clocks = of_get_child_by_name(hw->root, "clocks");
	KUNIT_ASSERT_NOT_NULL(test, clocks);
	of_node_put(clocks);
	for (i = 0; i < PPE_TEST_PCS; i++) {
		const u8 clk[] = {
			PPE_TEST_CLK_LANE + 2 * i, PPE_TEST_CLK_LANE + 2 * i + 1,
			8 * (4 + i) + 1, 8 * (4 + i) + 4, PPE_TEST_CLK_REF,
		};
		__be32 cells[2 * ARRAY_SIZE(clk)];

		np = ppe_test_lane_node(l, i);
		ppe_test_text(l, np, "compatible", l->soc->compatible);
		if (!l->soc->ref)
			continue;
		ppe_test_text(l, np, "reset-names", "soft");
		if (!i)
			continue;
		for (j = 0; j < ARRAY_SIZE(clk); j++) {
			cells[2 * j] = cpu_to_be32(clocks->phandle);
			cells[2 * j + 1] = cpu_to_be32(clk[j]);
		}
		ppe_test_prop(test, np, "clocks", cells, sizeof(cells));
		ppe_test_prop(test, np, "clock-names", names, sizeof(names));
	}

	for_each_child_of_node(hw->root, np)
		if (of_node_name_eq(np, "ethernet-switch") &&
		    np != ppe_test_node(hw, NULL))
			ppe_test_text(l, np, "status", "disabled");
	for (i = 1; !used && i <= hw->soc->gmacs; i++)
		ppe_test_unused(l, i);
}

/* Take back what a test has changed. */
static void ppe_test_lanes_again(struct ppe_test_lanes *l)
{
	ppe_test_props_back(l->hw);
	ppe_test_lanes_tree(l, false);
}

static int ppe_test_lanes_init(struct kunit *test)
{
	struct ppe_test_hw *hw = ppe_test_hw_setup(test, false);
	struct ppe_test_lanes *l;
	unsigned int i;

	l = kunit_kzalloc(test, sizeof(*l), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, l);
	l->hw = hw;
	l->soc = test->param_value;
	for (i = 0; i < PPE_TEST_PCS; i++) {
		struct device_node *np;

		np = of_get_child_by_name(hw->root, ppe_test_name(test, "pcs%u", i));
		KUNIT_ASSERT_NOT_NULL(test, np);
		/* The overlay holds it. */
		of_node_put(np);
		l->lane[i].l = l;
		l->lane[i].num = i;
		l->lane[i].np = np;
	}
	hw->lanes = l;
	hw->lane_reset = ppe_test_lane_reset;
	ppe_test_lanes_tree(l, false);
	kunit_activate_static_stub(test, uniphy_regs, ppe_test_lane_regs);

	return 0;
}

static void ppe_test_lanes_exit(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	unsigned int i;

	if (!hw)
		return;
	ppe_test_hw_remove(hw);
	for (i = 0; hw->lanes && i < PPE_TEST_PCS; i++)
		ppe_test_lane_stop(hw->lanes, i);
	ppe_test_hw_exit(test);
}

/* A mode of a lane, and what its registers hold then */
struct ppe_test_mode {
	phy_interface_t mode;
	const char *name;
	u32 phy;		/* field of PPE_TEST_MISC2 */
	u32 ctrl;		/* PPE_TEST_MODE of a lane with one channel */
	u32 ctrl5;		/* and of one with five, for the first channel */
	unsigned long rate;
	bool one;
	bool five;
	bool xpcs;
};

static const struct ppe_test_mode ppe_test_modes[] = {
	{ PHY_INTERFACE_MODE_PSGMII, "psgmii", 0, 0, BIT(9) | 2 << 4, 125000000,
	  false, true },
	{ PHY_INTERFACE_MODE_QSGMII, "qsgmii", 3, 0, BIT(8) | 2 << 4, 125000000,
	  false, true },
	{ PHY_INTERFACE_MODE_SGMII, "sgmii", 3, BIT(10) | 2 << 4 | BIT(0),
	  2 << 4 | BIT(0), 125000000, true, true },
	{ PHY_INTERFACE_MODE_1000BASEX, "1000base-x", 3, BIT(10), 0, 125000000,
	  true, true },
	{ PHY_INTERFACE_MODE_2500BASEX, "2500base-x", 5,
	  BIT(11) | 2 << 4 | BIT(0), 0, 312500000, true },
	{ PHY_INTERFACE_MODE_USXGMII, "usxgmii", 7, BIT(12), 0, 312500000, true,
	  false, true },
	{ PHY_INTERFACE_MODE_10GBASER, "10gbase-r", 0, BIT(12), 0, 312500000,
	  true, false, true },
};

/* Interfaces that no lane has */
static const char * const ppe_test_no_modes[] = {
	"rgmii", "gmii", "usxgmii-nothing", "5gbase-r", "10g-qxgmii",
};

static bool ppe_test_lane_has(const struct ppe_test_lanes *l, unsigned int lane,
			      const struct ppe_test_mode *m)
{
	if (m->xpcs && l->soc->ref)
		return false;

	return lane ? m->one : m->five;
}

/* The rate a lane gives, as the generators of a channel see it, or 0 */
static unsigned long ppe_test_raw_rate(struct ppe_test_lane *lane,
				       unsigned int ch, unsigned int dir)
{
	struct ppe_test_clk *gen = ppe_test_gate(lane, ch, dir) + 2;
	/* The fifth channel of the first lane is port 5's, too. */
	struct clk_hw *raw = clk_hw_get_parent_by_index(&gen->hw, ch == 4 ?
							PPE_TEST_LANE0 :
							PPE_TEST_LANE);

	return raw ? clk_hw_get_rate(raw) : 0;
}

/*
 * The generators take the lane for a rate that is above the crystal's alone. 0
 * is no rate for the dividers behind them, see ppe_test_div_set_rate().
 */
static bool ppe_test_idle(struct ppe_test_lane *lane, unsigned int ch)
{
	unsigned long rx = ppe_test_raw_rate(lane, ch, 0);

	return rx && rx < 19200000 && ppe_test_raw_rate(lane, ch, 1) == rx;
}

static void ppe_test_lane_expect(struct ppe_test_lane *lane,
				 const struct ppe_test_mode *m, u32 ctrl,
				 const char *what)
{
	struct ppe_test_lanes *l = lane->l;
	struct kunit *test = l->hw->test;
	bool usxgmii = m->mode == PHY_INTERFACE_MODE_USXGMII;

	KUNIT_EXPECT_EQ_MSG(test, lane->phy,
			    (PPE_TEST_REST & ~PPE_TEST_PHY_MODE) | m->phy << 4,
			    "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, lane->mode & PPE_TEST_MODE_BITS, ctrl, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, lane->mode & GENMASK(31, 14),
			    PPE_TEST_REST & GENMASK(31, 14), "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, lane->mode, *ppe_test_lane_reg(lane, PPE_TEST_MODE),
			    "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, *ppe_test_lane_reg(lane, PPE_TEST_PLL), 0x2ff,
			    "%s", what);
	KUNIT_EXPECT_FALSE_MSG(test, ppe_test_held(lane, false), "%s", what);
	if (!l->soc->ref)
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_held(lane, true), !m->xpcs, "%s",
				    what);
	if (!m->xpcs)
		return;
	KUNIT_EXPECT_EQ_MSG(test, !!(*ppe_test_xpcs_reg(lane, PPE_TEST_DIG_CTRL) &
				     PPE_TEST_USXG), usxgmii, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, !!(*ppe_test_xpcs_reg(lane, PPE_TEST_AN_CTRL) &
				     PPE_TEST_AN_8BIT), usxgmii, "%s", what);
}

/* Every mode on both kinds of lanes, with one MAC on each channel */
static void ppe_test_pcs_modes(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	unsigned int i, j, n, ch, dir, port;

	for (i = 0; i < 2; i++)
		for (n = 0; n < ARRAY_SIZE(ppe_test_modes); n++)
			for (ch = 0; ch < (i ? 1 : 5); ch++) {
				const struct ppe_test_mode *m = &ppe_test_modes[n];
				struct ppe_test_lane *lane = &l->lane[i];
				const char *what = ppe_test_name(test, "%s on lane %u, channel %u",
								 m->name, i, ch);
				u32 ctrl = i ? m->ctrl : m->ctrl5;
				struct phylink_pcs *pcs;
				bool can = ppe_test_lane_has(l, i, m);

				/* A lane with SGMII has it on one of three. */
				if (!(m->ctrl5 & GENMASK(9, 8)) && (ch == 2 || ch == 3))
					can = false;
				if (ctrl == m->ctrl5 && !i && !(ctrl & GENMASK(9, 8)))
					ctrl |= ch == 1 ? BIT(1) : ch == 4 ? BIT(2) : 0;

				port = i ? 5 : 1;
				ppe_test_used(l, port, i, ch, m->name);
				KUNIT_EXPECT_TRUE_MSG(test, ppe_test_lane_start(l, i), "%s",
						      what);
				pcs = ppe_test_pcs_get(l, port);
				if (!can) {
					KUNIT_EXPECT_TRUE_MSG(test, IS_ERR(pcs), "%s", what);
					KUNIT_EXPECT_EQ_MSG(test, lane->reads, 0, "%s", what);
					goto next;
				}
				KUNIT_ASSERT_FALSE_MSG(test, IS_ERR(pcs), "%s", what);
				ppe_test_lane_expect(lane, m, ctrl, what);
				/* The PHY trains on what comes out of the probe. */
				KUNIT_EXPECT_EQ_MSG(test, lane->calibrated, 2, "%s", what);
				KUNIT_EXPECT_EQ_MSG(test, *ppe_test_lane_reg(lane, PPE_TEST_LOS) &
						    PPE_TEST_LOS_SFP, 0, "%s", what);
				for (dir = 0; dir < 2; dir++) {
					KUNIT_EXPECT_EQ_MSG(test, ppe_test_raw_rate(lane, ch, dir),
							    m->rate, "%s", what);
					KUNIT_EXPECT_EQ_MSG(test, ppe_test_gate(lane, ch, dir)->on,
							    0, "%s", what);
				}
				for (j = 0; j < ARRAY_SIZE(ppe_test_modes); j++)
					KUNIT_EXPECT_EQ_MSG(test,
							    test_bit(ppe_test_modes[j].mode,
								     pcs->supported_interfaces),
							    ppe_test_lane_has(l, i,
									      &ppe_test_modes[j]),
							    "%s: %s", what,
							    ppe_test_modes[j].name);
				j = pcs->ops->pcs_config(pcs, PHYLINK_PCS_NEG_OUTBAND, m->mode,
							 NULL, true);
				KUNIT_EXPECT_EQ(test, j, 0);
				KUNIT_EXPECT_EQ_MSG(test, lane->calibrated, 2, "%s", what);
next:
				ppe_test_lane_stop(l, i);
				ppe_test_unused(l, port);
			}
}

/* A speed and what it needs, on a lane without or with an XPCS */
static const struct {
	int speed;
	u32 rate;
	u8 code;
	u32 xpcs_rate;
	u32 xpcs;
} ppe_test_speeds[] = {
	{ SPEED_10, 2500000, 0, 1250000, 0 },
	{ SPEED_100, 25000000, 1, 12500000, BIT(13) },
	{ SPEED_1000, 125000000, 2, 125000000, BIT(6) },
	{ SPEED_2500, 312500000, 2, 78125000, BIT(5) },
	{ SPEED_5000, 0, 0, 156250000, BIT(5) | BIT(13) },
	{ SPEED_10000, 0, 0, 312500000, BIT(6) | BIT(13) },
	/* No lane has these. */
	{ SPEED_UNKNOWN }, { 0 }, { SPEED_25000 },
};

static bool ppe_test_mode_speed(const struct ppe_test_mode *m, unsigned int i)
{
	int speed = ppe_test_speeds[i].speed;

	switch (m->mode) {
	case PHY_INTERFACE_MODE_USXGMII:
		return ppe_test_speeds[i].xpcs_rate;
	case PHY_INTERFACE_MODE_10GBASER:
		return speed == SPEED_10000;
	case PHY_INTERFACE_MODE_2500BASEX:
		return speed == SPEED_2500;
	case PHY_INTERFACE_MODE_1000BASEX:
		return speed == SPEED_1000;
	default:
		return ppe_test_speeds[i].rate && speed < SPEED_2500;
	}
}

/*
 * The clocks of a channel at each speed. The clock controller has no divider
 * for 1.25 MHz, the nearest it can do is the crystal's 19.2 MHz by 15 or
 * 24 MHz by 16.
 */
static void ppe_test_pcs_speeds(struct kunit *test)
{
	static const unsigned int negs[] = {
		PHYLINK_PCS_NEG_OUTBAND, PHYLINK_PCS_NEG_INBAND_ENABLED,
		PHYLINK_PCS_NEG_INBAND_DISABLED,
	};
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	unsigned int i, n, s, k;

	for (i = 0; i < 2; i++)
		for (n = 0; n < ARRAY_SIZE(ppe_test_modes); n++) {
			const struct ppe_test_mode *m = &ppe_test_modes[n];
			const struct phylink_pcs_ops *ops;
			struct ppe_test_lane *lane = &l->lane[i];
			unsigned int ch = i ? 0 : 1, port = i ? 5 : 2;
			struct phylink_pcs *pcs;

			if (!ppe_test_lane_has(l, i, m))
				continue;
			ppe_test_used(l, port, i, ch, m->name);
			KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, i));
			pcs = ppe_test_pcs_get(l, port);
			KUNIT_ASSERT_FALSE(test, IS_ERR(pcs));
			ops = pcs->ops;
			KUNIT_ASSERT_EQ(test, ops->pcs_enable(pcs), 0);
			for (k = 0; k < ARRAY_SIZE(negs) * ARRAY_SIZE(ppe_test_speeds); k++) {
				bool forced = negs[k % 3] == PHYLINK_PCS_NEG_INBAND_DISABLED;
				const char *what;
				u32 want, was, now;
				bool can, inband;

				s = k / 3;
				what = ppe_test_name(test, "%s, lane %u, %d Mbit/s, %u",
						     m->name, i, ppe_test_speeds[s].speed,
						     negs[k % 3]);
				can = ppe_test_mode_speed(m, s);
				inband = negs[k % 3] == PHYLINK_PCS_NEG_INBAND_ENABLED;
				/* phylink only asks for what the mode has. */
				if (!can && ppe_test_speeds[s].rate | ppe_test_speeds[s].xpcs_rate)
					continue;
				want = m->xpcs ? ppe_test_speeds[s].xpcs_rate :
						 ppe_test_speeds[s].rate;
				if (want == 1250000)
					want = hw->soc == &ppe_soc_ipq6018 ? 1500000 : 1280000;

				KUNIT_EXPECT_EQ_MSG(test,
						    ops->pcs_config(pcs, negs[k % 3], m->mode, NULL,
								    true), 0, "%s", what);
				was = m->xpcs ? *ppe_test_xpcs_reg(lane, PPE_TEST_MII_CTRL) :
						*ppe_test_lane_reg(lane, PPE_TEST_CH(ch));
				if (m->xpcs)
					KUNIT_EXPECT_EQ_MSG(test, !!(was & PPE_TEST_MII_AN), inband,
							    "%s", what);
				else
					KUNIT_EXPECT_EQ_MSG(test, !!(was & PPE_TEST_CH_FORCE),
							    forced, "%s", what);
				lane->adapted = 0;
				ops->pcs_link_up(pcs, negs[k % 3], m->mode,
						 ppe_test_speeds[s].speed, DUPLEX_FULL);
				now = m->xpcs ? *ppe_test_xpcs_reg(lane, PPE_TEST_MII_CTRL) :
						*ppe_test_lane_reg(lane, PPE_TEST_CH(ch));
				KUNIT_EXPECT_EQ_MSG(test, lane->adapted, can, "%s", what);
				if (!can) {
					KUNIT_EXPECT_EQ_MSG(test, now, was, "%s", what);
					continue;
				}
				KUNIT_EXPECT_EQ_MSG(test, lane->rate, want, "%s", what);
				KUNIT_EXPECT_EQ_MSG(test, ppe_test_gate_rate(lane, ch), want, "%s",
						    what);
				if (m->xpcs)
					was = (was & ~PPE_TEST_MII_SPEED) | PPE_TEST_MII_FULL |
					      ppe_test_speeds[s].xpcs;
				else if (forced)
					FIELD_MODIFY(PPE_TEST_CH_SPEED, &was,
						     ppe_test_speeds[s].code);
				if (!m->xpcs)
					was |= PPE_TEST_CH_ADAPTER;
				KUNIT_EXPECT_EQ_MSG(test, now, was, "%s", what);
			}

			/* The clock controller refuses. */
			for (k = 0; k < 2; k++) {
				ppe_test_gate(lane, ch, k)[1].stuck = true;
				lane->adapted = 0;
				ops->pcs_link_up(pcs, PHYLINK_PCS_NEG_OUTBAND, m->mode,
						 m->xpcs ? SPEED_10000 : SPEED_1000, DUPLEX_FULL);
				KUNIT_EXPECT_EQ(test, lane->adapted, 0);
				ppe_test_gate(lane, ch, k)[1].stuck = false;
			}

			/* Only a lane with a code word can ask for another one. */
			lane->asked = 0;
			ops->pcs_an_restart(pcs);
			KUNIT_EXPECT_EQ_MSG(test, lane->asked, !m->xpcs, "%s", m->name);
			if (!m->xpcs)
				KUNIT_EXPECT_FALSE(test, *ppe_test_lane_reg(lane, PPE_TEST_CH(ch)) &
							 PPE_TEST_CH_AN);
			KUNIT_EXPECT_EQ(test, ops->pcs_inband_caps(pcs, m->mode),
					m->mode == PHY_INTERFACE_MODE_10GBASER ?
					LINK_INBAND_DISABLE :
					LINK_INBAND_DISABLE | LINK_INBAND_ENABLE);
			ops->pcs_disable(pcs);
			ppe_test_lane_stop(l, i);
			ppe_test_unused(l, port);
		}
}

/* What a channel says about its link */
static void ppe_test_pcs_state(struct kunit *test)
{
	static const struct {
		const char *mode;
		u32 sts;		/* of the channel, or of the lane */
		u32 word;		/* of USXGMII */
		int speed;		/* 0 for no link */
		int duplex;
		int pause;
	} at[] = {
		{ "sgmii", 0 },
		{ "sgmii", BIT(6) | 2 << 4 },
		{ "sgmii", BIT(7) | BIT(6), 0, SPEED_10, DUPLEX_FULL },
		{ "sgmii", BIT(7), 0, SPEED_10, DUPLEX_HALF },
		{ "sgmii", BIT(7) | BIT(6) | 1 << 4, 0, SPEED_100, DUPLEX_FULL },
		{ "sgmii", BIT(7) | 1 << 4, 0, SPEED_100, DUPLEX_HALF },
		{ "sgmii", BIT(7) | BIT(6) | 2 << 4, 0, SPEED_1000, DUPLEX_FULL },
		{ "sgmii", BIT(7) | BIT(6) | 2 << 4 | BIT(0), 0, SPEED_1000,
		  DUPLEX_FULL, MLO_PAUSE_RX },
		{ "sgmii", BIT(7) | BIT(6) | 2 << 4 | BIT(1), 0, SPEED_1000,
		  DUPLEX_FULL, MLO_PAUSE_TX },
		{ "sgmii", BIT(7) | BIT(6) | 2 << 4 | 3, 0, SPEED_1000,
		  DUPLEX_FULL, MLO_PAUSE_TXRX_MASK },
		/* A speed that is none */
		{ "sgmii", BIT(7) | BIT(6) | 3 << 4 },
		{ "1000base-x", BIT(7) | BIT(6) | 2 << 4, 0, SPEED_1000, DUPLEX_FULL },
		{ "2500base-x", BIT(7), 0, SPEED_2500, DUPLEX_FULL },
		{ "2500base-x", BIT(7) | 2 << 4 | 3, 0, SPEED_2500, DUPLEX_FULL,
		  MLO_PAUSE_TXRX_MASK },
		{ "2500base-x", BIT(6) | 2 << 4 },
		{ "10gbase-r", 0 },
		{ "10gbase-r", BIT(12), 0, SPEED_10000, DUPLEX_FULL },
		{ "usxgmii", 0, BIT(14) | 3 << 10 },
		{ "usxgmii", BIT(12), BIT(14) | 0 << 10, SPEED_10, DUPLEX_FULL },
		{ "usxgmii", BIT(12), BIT(14) | 1 << 10, SPEED_100, DUPLEX_FULL },
		{ "usxgmii", BIT(12), BIT(14) | 2 << 10, SPEED_1000, DUPLEX_FULL },
		{ "usxgmii", BIT(12), BIT(14) | 3 << 10, SPEED_10000, DUPLEX_FULL },
		{ "usxgmii", BIT(12), BIT(14) | 4 << 10, SPEED_2500, DUPLEX_FULL },
		{ "usxgmii", BIT(12), BIT(14) | 5 << 10, SPEED_5000, DUPLEX_FULL },
		{ "usxgmii", BIT(12), 2 << 10, SPEED_1000, DUPLEX_FULL },
		{ "usxgmii", BIT(12), BIT(14) | 6 << 10 },
		{ "usxgmii", BIT(12), BIT(14) | 7 << 10 },
	};
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	struct ppe_test_lane *lane = &l->lane[1];
	unsigned int i, j, n;

	for (n = 0; n < ARRAY_SIZE(ppe_test_modes); n++) {
		const struct ppe_test_mode *m = &ppe_test_modes[n];
		struct phylink_pcs *pcs;

		if (!ppe_test_lane_has(l, 1, m))
			continue;
		ppe_test_used(l, 5, 1, 0, m->name);
		KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, 1));
		pcs = ppe_test_pcs_get(l, 5);
		KUNIT_ASSERT_FALSE(test, IS_ERR(pcs));
		for (i = 0; i < ARRAY_SIZE(at); i++) {
			bool word = at[i].word && at[i].speed;

			if (strcmp(at[i].mode, m->name))
				continue;
			if (m->xpcs) {
				*ppe_test_xpcs_reg(lane, PPE_TEST_KR_STS) = at[i].sts;
				*ppe_test_xpcs_reg(lane, PPE_TEST_AN_STS) = at[i].word;
			} else {
				*ppe_test_lane_reg(lane, PPE_TEST_STS(0)) = at[i].sts;
			}
			/* A new speed is seen as a link that was away. */
			for (j = 0; j < 3; j++) {
				struct phylink_link_state state = {
					.interface = m->mode, .link = true,
				};
				bool link = at[i].speed && (!word || j);

				pcs->ops->pcs_get_state(pcs, PHYLINK_PCS_NEG_OUTBAND, &state);
				KUNIT_EXPECT_EQ_MSG(test, !!state.link, link, "%s, row %u, %u",
						    m->name, i, j);
				if (!link)
					continue;
				KUNIT_EXPECT_EQ_MSG(test, state.speed, at[i].speed,
						    "%s, row %u", m->name, i);
				KUNIT_EXPECT_EQ_MSG(test, state.duplex, at[i].duplex,
						    "%s, row %u", m->name, i);
				KUNIT_EXPECT_EQ_MSG(test, state.pause, at[i].pause,
						    "%s, row %u", m->name, i);
				if (m->mode == PHY_INTERFACE_MODE_USXGMII)
					KUNIT_EXPECT_EQ(test, !!state.an_complete,
							!!(at[i].word & BIT(14)));
				else if (!m->xpcs)
					KUNIT_EXPECT_TRUE(test, state.an_complete);
			}
		}
		ppe_test_lane_stop(l, 1);
	}
}

/* Several MACs on a lane, or a switch at its other end: the mode stays. */
static void ppe_test_pcs_shared(struct kunit *test)
{
	static const struct {
		const char *mode;
		unsigned int port;	/* the first, on the first channel */
		unsigned int num;
		bool fixed;		/* by a property, port 4 has a node */
	} at[] = {
		{ "psgmii", 1, 5 },
		{ "qsgmii", 1, 4 },
		{ "psgmii", 1, 1, true },
		{ "sgmii", 4, 1 },
		{ "1000base-x", 4, 1 },
	};
	const __be32 link[] = { 0, cpu_to_be32(1), cpu_to_be32(SPEED_1000), 0, 0 };
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	struct ppe_test_lane *lane = &l->lane[0];
	unsigned int i, j, n;

	for (n = 0; n < ARRAY_SIZE(at); n++) {
		phy_interface_t mode = PHY_INTERFACE_MODE_NA;
		struct phylink_pcs *pcs[5];

		for (i = 0; i < at[n].num; i++)
			ppe_test_used(l, at[n].port + i, 0, i, at[n].mode);
		if (at[n].fixed)
			ppe_test_prop(test, ppe_test_node(hw, ppe_test_port_name(l, 1)),
				      "fixed-link", link, sizeof(link));
		KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, 0));
		for (i = 0; i < at[n].num; i++) {
			pcs[i] = ppe_test_pcs_get(l, at[n].port + i);
			KUNIT_ASSERT_FALSE(test, IS_ERR(pcs[i]));
			for (j = 0; j < i; j++)
				KUNIT_EXPECT_PTR_NE(test, pcs[i], pcs[j]);
			for (j = 0; j < ARRAY_SIZE(ppe_test_modes); j++) {
				const struct ppe_test_mode *m = &ppe_test_modes[j];
				bool ours = !strcmp(m->name, at[n].mode);

				if (ours)
					mode = m->mode;
				KUNIT_EXPECT_EQ_MSG(test,
						    test_bit(m->mode,
							     pcs[i]->supported_interfaces),
						    ours, "%s: %s", at[n].mode, m->name);
				KUNIT_EXPECT_EQ_MSG(test,
						    pcs[i]->ops->pcs_config(pcs[i],
									    PHYLINK_PCS_NEG_OUTBAND,
									    m->mode, NULL, true),
						    ours ? 0 : -EINVAL, "%s: %s", at[n].mode,
						    m->name);
			}
		}
		KUNIT_EXPECT_EQ(test, lane->calibrated, 2);

		/* Each channel has its own clocks, and its own link. */
		for (i = 0; i < at[n].num; i++) {
			bool fixed = at[n].fixed || at[n].port + i == 4;
			u32 *ch = ppe_test_lane_reg(lane, PPE_TEST_CH(i));

			KUNIT_EXPECT_EQ(test, !!(*ch & PPE_TEST_CH_FORCE), fixed);
			KUNIT_EXPECT_EQ(test, pcs[i]->ops->pcs_enable(pcs[i]), 0);
			pcs[i]->ops->pcs_link_up(pcs[i], PHYLINK_PCS_NEG_OUTBAND, mode,
						 mode == PHY_INTERFACE_MODE_1000BASEX ?
						 SPEED_1000 : SPEED_100, DUPLEX_FULL);
			KUNIT_EXPECT_EQ(test, *ch & PPE_TEST_CH_SPEED,
					!fixed ? PPE_TEST_REST & PPE_TEST_CH_SPEED :
					mode == PHY_INTERFACE_MODE_1000BASEX ? 2 << 1 : 1 << 1);
			for (j = 0; j < at[n].num; j++) {
				KUNIT_EXPECT_EQ(test, ppe_test_gate(lane, j, 0)->on, j <= i);
				KUNIT_EXPECT_EQ(test, ppe_test_gate(lane, j, 1)->on, j <= i);
				if (j < i)
					KUNIT_EXPECT_EQ(test, ppe_test_gate_rate(lane, j),
							25000000);
			}
			*ppe_test_lane_reg(lane, PPE_TEST_STS(i)) = BIT(7) | BIT(6) | 1 << 4;
			for (j = 0; j < at[n].num; j++) {
				struct phylink_link_state state = { .interface = mode };

				pcs[j]->ops->pcs_get_state(pcs[j], PHYLINK_PCS_NEG_OUTBAND,
							   &state);
				KUNIT_EXPECT_EQ(test, !!state.link, j <= i);
			}
		}
		for (i = 0; i < at[n].num; i++) {
			pcs[i]->ops->pcs_disable(pcs[i]);
			for (j = 0; j < at[n].num; j++)
				KUNIT_EXPECT_EQ(test, ppe_test_gate(lane, j, 0)->on, j > i);
		}
		ppe_test_lane_stop(l, 0);
		ppe_test_lanes_again(l);
	}
}

static int ppe_test_set(struct phylink_pcs *pcs, phy_interface_t mode)
{
	return pcs->ops->pcs_config(pcs, PHYLINK_PCS_NEG_OUTBAND, mode, NULL, true);
}

/* The channel does nothing, whatever phylink asks for. */
static void ppe_test_pcs_dead(struct ppe_test_lane *lane, struct phylink_pcs *pcs,
			      phy_interface_t mode, const char *what)
{
	struct phylink_link_state state = { .interface = mode, .link = true };
	struct kunit *test = lane->l->hw->test;
	unsigned int reads = lane->reads;

	/* It can be asked for its registers, and gives no clock. */
	KUNIT_EXPECT_FALSE_MSG(test, ppe_test_held(lane, false), "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, *ppe_test_lane_reg(lane, PPE_TEST_PLL), 0x2bf,
			    "%s", what);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_idle(lane, 0), "%s", what);
	if (!lane->l->soc->ref)
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_held(lane, true), "%s", what);
	pcs->ops->pcs_get_state(pcs, PHYLINK_PCS_NEG_OUTBAND, &state);
	KUNIT_EXPECT_FALSE_MSG(test, state.link, "%s", what);
	pcs->ops->pcs_an_restart(pcs);
	pcs->ops->pcs_link_up(pcs, PHYLINK_PCS_NEG_OUTBAND, mode, SPEED_1000,
			      DUPLEX_FULL);
	KUNIT_EXPECT_EQ_MSG(test, lane->reads, reads, "%s", what);
}

/* A lane whose nodes are as they are now. It has not been touched if @early. */
static void ppe_test_lane_try(struct ppe_test_lanes *l, unsigned int i, bool gives,
			      bool early, const char *what)
{
	struct ppe_test_lane *lane = &l->lane[i];
	struct kunit *test = l->hw->test;

	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_lane_start(l, i), "%s", what);
	if (early)
		KUNIT_EXPECT_EQ_MSG(test, lane->reads, 0, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, !IS_ERR(ppe_test_pcs_get(l, i ? 5 : 1)), gives,
			    "%s", what);
	ppe_test_lane_stop(l, i);
	ppe_test_lanes_again(l);
}

/* A name in a list of names is another one of the same length. */
static void ppe_test_rename(struct ppe_test_lanes *l, unsigned int i,
			    const char *prop, const char *name)
{
	struct device_node *np = ppe_test_lane_node(l, i);
	const struct property *p = of_find_property(np, prop, NULL);
	int at = of_property_match_string(np, prop, name);
	struct kunit *test = l->hw->test;
	char *names, *s;

	KUNIT_ASSERT_GE(test, at, 0);
	names = kunit_kmalloc(test, p->length, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, names);
	memcpy(names, p->value, p->length);
	for (s = names; at; at--)
		s += strlen(s) + 1;
	*s = '-';
	ppe_test_prop(test, np, prop, names, p->length);
}

/* The channel's clock is one of the board that is something else. */
static void ppe_test_reclock(struct ppe_test_lanes *l, unsigned int i,
			     const char *name, unsigned int clk)
{
	struct device_node *np = ppe_test_lane_node(l, i);
	const struct property *p = of_find_property(np, "clocks", NULL);
	int at = of_property_match_string(np, "clock-names", name);
	struct kunit *test = l->hw->test;
	__be32 *cells;

	KUNIT_ASSERT_GE(test, at, 0);
	cells = kunit_kmalloc(test, p->length, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cells);
	memcpy(cells, p->value, p->length);
	cells[2 * at + 1] = cpu_to_be32(clk);
	ppe_test_prop(test, np, "clocks", cells, p->length);
}

/* Device trees that are wrong, and some that only look so */
static void ppe_test_pcs_trees(struct kunit *test)
{
	static const char * const early[] = { "sys", "ahb", "ch0_rx" };
	static const char names[] = "sys\0ahb\0ch0_rx\0ch0_tx";
	static const struct {
		const char *name;
		u8 clk;
	} clocks[] = {
		{ "ch0_rx", 40 }, { "ch0_tx", 40 }, { "ch0_rx", 49 }, { "ch0_tx", 41 },
	};
	static const char * const modes[][2] = {
		{ "psgmii", "qsgmii" }, { "qsgmii", "psgmii" },
		{ "sgmii", "1000base-x" }, { "sgmii", "psgmii" },
		{ "psgmii", "sgmii" },
		/* These two are for one channel alone. */
		{ "sgmii", "sgmii" }, { "1000base-x", "1000base-x" },
	};
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	struct device_node *np;
	unsigned int i;
	__be32 cells[8];

	for (i = 0; i < ARRAY_SIZE(modes); i++) {
		ppe_test_used(l, 1, 0, 0, modes[i][0]);
		ppe_test_used(l, 2, 0, 1, modes[i][1]);
		ppe_test_lane_try(l, 0, false, true,
				  ppe_test_name(test, "%s and %s", modes[i][0],
						modes[i][1]));
	}

	ppe_test_used(l, 1, 0, 2, "psgmii");
	ppe_test_used(l, 2, 0, 2, "psgmii");
	ppe_test_lane_try(l, 0, false, true, "two on a channel");
	ppe_test_used(l, 1, 0, 5, "psgmii");
	ppe_test_lane_try(l, 0, false, true, "a sixth channel");
	ppe_test_used(l, 5, 1, 1, "sgmii");
	ppe_test_lane_try(l, 1, false, true, "a second channel");

	ppe_test_used(l, 5, 1, 0, NULL);
	ppe_test_lane_try(l, 1, false, true, "no mode");
	for (i = 0; i < ARRAY_SIZE(ppe_test_no_modes); i++) {
		ppe_test_used(l, 5, 1, 0, ppe_test_no_modes[i]);
		ppe_test_lane_try(l, 1, false, true, ppe_test_no_modes[i]);
	}

	for (i = 0; i < ARRAY_SIZE(early); i++) {
		ppe_test_used(l, 5, 1, 0, "sgmii");
		ppe_test_rename(l, 1, "clock-names", early[i]);
		ppe_test_lane_try(l, 1, false, true, early[i]);
	}
	ppe_test_used(l, 5, 1, 0, "sgmii");
	ppe_test_rename(l, 1, "clock-names", "ch0_tx");
	/* The clock output looks at its register before. */
	ppe_test_lane_try(l, 1, false, !l->soc->ref, "ch0_tx");
	ppe_test_used(l, 5, 1, 0, "sgmii");
	ppe_test_rename(l, 1, "reset-names", "soft");
	ppe_test_lane_try(l, 1, false, true, "no reset");
	if (!l->soc->ref) {
		ppe_test_used(l, 5, 1, 0, "sgmii");
		ppe_test_rename(l, 1, "reset-names", "xpcs");
		ppe_test_lane_try(l, 1, true, false, "no XPCS");
		ppe_test_used(l, 5, 1, 0, "usxgmii");
		ppe_test_rename(l, 1, "reset-names", "xpcs");
		ppe_test_lane_try(l, 1, false, true, "USXGMII without an XPCS");
	}

	/* The clock of the MAC, of another lane and of the other direction */
	for (i = 0; i < ARRAY_SIZE(clocks); i++) {
		struct phylink_pcs *pcs;

		ppe_test_used(l, 5, 1, 0, "sgmii");
		ppe_test_reclock(l, 1, clocks[i].name, clocks[i].clk);
		KUNIT_EXPECT_TRUE(test, ppe_test_lane_start(l, 1));
		pcs = ppe_test_pcs_get(l, 5);
		KUNIT_ASSERT_FALSE(test, IS_ERR(pcs));
		ppe_test_pcs_dead(&l->lane[1], pcs, PHY_INTERFACE_MODE_SGMII,
				  clocks[i].name);
		KUNIT_EXPECT_EQ(test, pcs->ops->pcs_enable(pcs), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, PHY_INTERFACE_MODE_SGMII),
				-EINVAL);
		ppe_test_pcs_dead(&l->lane[1], pcs, PHY_INTERFACE_MODE_SGMII,
				  clocks[i].name);
		pcs->ops->pcs_disable(pcs);
		ppe_test_lane_stop(l, 1);
		ppe_test_lanes_again(l);
	}

	/* A gap ends the channels. One is left, and it can do more. */
	ppe_test_used(l, 1, 0, 0, "2500base-x");
	ppe_test_rename(l, 0, "clock-names", "ch1_rx");
	ppe_test_lane_try(l, 0, true, false, "one channel is left");
	ppe_test_used(l, 1, 0, 2, "psgmii");
	ppe_test_rename(l, 0, "clock-names", "ch1_rx");
	ppe_test_lane_try(l, 0, false, true, "a channel after a gap");

	/* Whoever is not there, or names no lane, has no say. */
	ppe_test_used(l, 5, 1, 0, "sgmii");
	ppe_test_used(l, 1, 1, 0, "psgmii");
	ppe_test_unused(l, 1);
	ppe_test_lane_try(l, 1, true, false, "one of two is there");
	ppe_test_used(l, 5, 1, 0, "sgmii");
	np = ppe_test_used(l, 1, 1, 0, "psgmii");
	ppe_test_prop(test, np, "pcs-handle", "\0\0\xff\xff\0\0\0", 8);
	ppe_test_lane_try(l, 1, true, false, "a handle of nothing");
	ppe_test_used(l, 5, 1, 0, "sgmii");
	ppe_test_used(l, 1, 0, 0, "psgmii");
	ppe_test_lane_try(l, 1, true, false, "the other one is on another lane");
	ppe_test_used(l, 1, 1, 0, "psgmii");
	ppe_test_text(l, ppe_test_node(hw, NULL), "status", "disabled");
	ppe_test_lane_try(l, 1, false, true, "a switch that is not there");

	/* The other lane's clock is there only when that one is. */
	ppe_test_used(l, 5, 1, 0, "sgmii");
	np = ppe_test_lane_node(l, 1);
	for (i = 0; i < ARRAY_SIZE(cells); i++)
		cells[i] = cpu_to_be32(i % 2 ? i / 4 : ppe_test_lane_node(l, 0)->phandle);
	ppe_test_prop(test, np, "clocks", cells, sizeof(cells));
	ppe_test_prop(test, np, "clock-names", names, sizeof(names));
	KUNIT_EXPECT_FALSE(test, ppe_test_lane_start(l, 1));
	KUNIT_EXPECT_EQ(test, l->lane[1].reads, 0);
	KUNIT_EXPECT_PTR_EQ(test, ppe_test_pcs_get(l, 5), ERR_PTR(-ENODEV));
}

/*
 * A provider gives the channels that were asked for in the probe and refuses others. As long
 * as there is none, the framework says that.
 */
static void ppe_test_pcs_xlate(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	const __be32 two = cpu_to_be32(2);
	struct phylink_pcs *pcs;
	__be32 to[3] = {};
	struct device_node *np;

	KUNIT_EXPECT_TRUE(test, IS_ERR(ppe_test_pcs_get(l, 1)));
	np = ppe_test_used(l, 1, 0, 1, "psgmii");
	KUNIT_EXPECT_PTR_EQ(test, ppe_test_pcs_get(l, 1), ERR_PTR(-ENODEV));
	KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, 0));
	pcs = ppe_test_pcs_get(l, 1);
	KUNIT_EXPECT_FALSE(test, IS_ERR(pcs));
	KUNIT_EXPECT_PTR_EQ(test, ppe_test_pcs_get(l, 1), pcs);
	ppe_test_used(l, 2, 0, 0, "psgmii");
	KUNIT_EXPECT_PTR_EQ(test, ppe_test_pcs_get(l, 2), ERR_PTR(-EINVAL));
	ppe_test_used(l, 2, 0, 4, "psgmii");
	KUNIT_EXPECT_PTR_EQ(test, ppe_test_pcs_get(l, 2), ERR_PTR(-EINVAL));
	ppe_test_used(l, 2, 0, 5, "psgmii");
	KUNIT_EXPECT_PTR_EQ(test, ppe_test_pcs_get(l, 2), ERR_PTR(-EINVAL));

	to[0] = cpu_to_be32(ppe_test_lane_node(l, 0)->phandle);
	to[1] = cpu_to_be32(1);
	ppe_test_prop(test, ppe_test_lane_node(l, 0), "#pcs-cells", &two,
		      sizeof(two));
	ppe_test_prop(test, np, "pcs-handle", to, sizeof(to));
	KUNIT_EXPECT_PTR_EQ(test, ppe_test_pcs_get(l, 1), ERR_PTR(-EINVAL));
}

/* The gates of a lane were left open. Now they can be closed. */
static void ppe_test_gates_close(struct ppe_test_lane *lane, const char *what)
{
	struct kunit *test = lane->l->hw->test;
	unsigned int ch, dir;

	for (ch = 0; ch < (lane->num ? 1 : 4); ch++)
		for (dir = 0; dir < 2; dir++) {
			struct ppe_test_clk *gate = ppe_test_gate(lane, ch, dir);

			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_gate_runs(gate),
					      "%s: lane %u, channel %u, %s is stuck",
					      what, lane->num, ch, dir ? "tx" : "rx");
			gate->open = false;
		}
}

static void ppe_test_gates_open(struct ppe_test_lane *lane)
{
	unsigned int ch;

	for (ch = 0; ch < (lane->num ? 1 : 4); ch++) {
		ppe_test_gate(lane, ch, 0)->open = true;
		ppe_test_gate(lane, ch, 1)->open = true;
	}
}

/*
 * The boot loader has used every port. A gate that nobody needs is closed at
 * the end of the boot, and one behind a lane that stands still cannot be. The
 * clock framework asks for the source of a clock once, so there is a board for
 * each of the cases.
 */
static void ppe_test_left_open(struct kunit *test, bool used, unsigned int deaf,
			       const char *what)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	unsigned int i;

	for (i = 0; i < 2; i++) {
		struct ppe_test_lane *lane = &l->lane[i];

		if (used)
			ppe_test_used(l, i ? 5 : 1, i, 0, i ? "sgmii" : "psgmii");
		lane->deaf = deaf;
		ppe_test_gates_open(lane);
		KUNIT_EXPECT_TRUE(test, ppe_test_lane_start(l, i));
		ppe_test_gates_close(lane, what);
		ppe_test_lane_stop(l, i);
	}
}

static void ppe_test_pcs_open_unused(struct kunit *test)
{
	ppe_test_left_open(test, false, 0, "not used");
}

static void ppe_test_pcs_open_used(struct kunit *test)
{
	ppe_test_left_open(test, true, 0, "used");
}

static void ppe_test_pcs_open_deaf(struct kunit *test)
{
	ppe_test_left_open(test, true, 1, "not calibrated");
}

static void ppe_test_pcs_open_deaf_late(struct kunit *test)
{
	ppe_test_left_open(test, true, 2, "not calibrated after the reset");
}

/* A lane that nobody uses is left in reset, without a look at its registers. */
static void ppe_test_pcs_unused(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	unsigned int i, r;

	for (i = 0; i < PPE_TEST_PCS; i++) {
		struct ppe_test_lane *lane = &l->lane[i];
		unsigned int rst = PPE_TEST_RST_LANE + 2 * i;

		KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, i));
		KUNIT_EXPECT_EQ(test, lane->reads, 0);
		KUNIT_EXPECT_TRUE(test, ppe_test_held(lane, false));
		KUNIT_EXPECT_EQ(test, ppe_test_held(lane, true), !l->soc->ref);
		KUNIT_EXPECT_EQ(test, hw->clk[PPE_TEST_CLK_LANE + 2 * i].on, 0);
		KUNIT_EXPECT_EQ(test, hw->clk[PPE_TEST_CLK_LANE + 2 * i + 1].on, 0);
		KUNIT_EXPECT_TRUE(test, ppe_test_idle(lane, 0));
		KUNIT_EXPECT_EQ(test, hw->by_zero, 0);
		ppe_test_used(l, 5, i, 0, "sgmii");
		KUNIT_EXPECT_PTR_EQ(test, ppe_test_pcs_get(l, 5), ERR_PTR(-EINVAL));
		ppe_test_unused(l, 5);
		ppe_test_lane_stop(l, i);

		for (r = 0; r < (l->soc->ref ? 1 : 2); r++) {
			hw->rst_fail = BIT(rst + r);
			KUNIT_EXPECT_TRUE(test, ppe_test_lane_start(l, i));
			hw->rst_fail = 0;
			KUNIT_EXPECT_EQ(test, lane->reads, 0);
			ppe_test_lane_stop(l, i);
		}
	}
}

/*
 * The lane is not calibrated, the first or the second time. It stands still
 * until a MAC asks for its mode again, and another lane works.
 */
static void ppe_test_pcs_deaf(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	unsigned int i, p, deaf;

	for (i = 0; i < 2; i++)
		for (deaf = 1; deaf < 3; deaf++) {
			const struct ppe_test_mode *m = &ppe_test_modes[i ? 2 : 0];
			struct ppe_test_lane *lane = &l->lane[i];
			phy_interface_t mode = m->mode;
			const char *what = ppe_test_name(test, "lane %u, %u", i, deaf);
			struct phylink_pcs *pcs, *other;

			for (p = 1; !i && p <= 4; p++)
				ppe_test_used(l, p, 0, p - 1, "psgmii");
			ppe_test_used(l, 5, 1, 0, "sgmii");
			lane->deaf = deaf;
			KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, i));
			KUNIT_EXPECT_EQ_MSG(test, lane->calibrated, deaf, "%s", what);
			pcs = ppe_test_pcs_get(l, i ? 5 : 2);
			KUNIT_ASSERT_FALSE(test, IS_ERR(pcs));
			ppe_test_pcs_dead(lane, pcs, mode, what);

			/* Its clocks wait for the lane. */
			KUNIT_EXPECT_EQ(test, pcs->ops->pcs_enable(pcs), 0);
			KUNIT_EXPECT_EQ(test, ppe_test_gate(lane, !i, 0)->on, 0);
			KUNIT_EXPECT_EQ(test, ppe_test_gate_lane(ppe_test_gate(lane, !i, 0)), -1);
			KUNIT_EXPECT_EQ(test, ppe_test_gate_lane(ppe_test_gate(lane, !i, 1)), -1);
			lane->deaf = deaf;
			KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, mode), -ETIMEDOUT);
			ppe_test_pcs_dead(lane, pcs, mode, what);
			KUNIT_EXPECT_EQ(test, ppe_test_gate(lane, !i, 0)->on, 0);
			lane->calibrated = 0;
			KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, mode), 0);
			KUNIT_EXPECT_EQ(test, lane->calibrated, 2);
			KUNIT_EXPECT_EQ(test, ppe_test_gate(lane, !i, 0)->on, 1);
			KUNIT_EXPECT_EQ(test, ppe_test_gate(lane, !i, 1)->on, 1);
			ppe_test_lane_expect(lane, m, i ? m->ctrl : m->ctrl5, what);
			KUNIT_EXPECT_EQ(test, ppe_test_gate_lane(ppe_test_gate(lane, !i, 0)), i);
			KUNIT_EXPECT_EQ(test, ppe_test_gate_lane(ppe_test_gate(lane, !i, 1)), i);
			KUNIT_EXPECT_EQ(test, ppe_test_gate_rate(lane, !i), 125000000);

			if (!i) {
				/* The other MACs find it at work, and none can change it. */
				other = ppe_test_pcs_get(l, 1);
				KUNIT_ASSERT_FALSE(test, IS_ERR(other));
				KUNIT_EXPECT_EQ(test, ppe_test_set(other, mode), 0);
				KUNIT_EXPECT_EQ(test, -EINVAL,
						ppe_test_set(other, PHY_INTERFACE_MODE_QSGMII));
				KUNIT_EXPECT_EQ(test, lane->calibrated, 2);

				KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, 1));
				other = ppe_test_pcs_get(l, 5);
				KUNIT_ASSERT_FALSE(test, IS_ERR(other));
				ppe_test_lane_expect(&l->lane[1], &ppe_test_modes[2],
						     ppe_test_modes[2].ctrl, "the other");
				KUNIT_EXPECT_EQ(test, other->ops->pcs_enable(other), 0);
				KUNIT_EXPECT_EQ(test, ppe_test_gate(&l->lane[1], 0, 0)->on, 1);
				other->ops->pcs_disable(other);
				ppe_test_lane_stop(l, 1);
			}
			pcs->ops->pcs_disable(pcs);
			KUNIT_EXPECT_EQ(test, ppe_test_gate(lane, !i, 0)->on, 0);
			KUNIT_EXPECT_EQ(test, ppe_test_gate(lane, !i, 1)->on, 0);
			ppe_test_lane_stop(l, i);
			ppe_test_lanes_again(l);
		}
}

static struct clk *ppe_test_lane_clk(struct ppe_test_lanes *l, unsigned int i,
				     unsigned int id)
{
	struct of_phandle_args args = {
		.np = ppe_test_lane_node(l, i), .args_count = 1, .args = { id },
	};

	return of_clk_get_from_provider(&args);
}

/*
 * Somebody else has the lane's clock and does not want another rate. The mode that
 * needs one is refused, and the lane is off like after any other error.
 */
static void ppe_test_pcs_held(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	struct ppe_test_lane *lane = &l->lane[1];
	struct phylink_pcs *pcs;
	struct clk *clk;
	unsigned int i;

	for (i = UNIPHY_CLK_RX; i <= UNIPHY_CLK_TX; i++) {
		ppe_test_used(l, 5, 1, 0, "sgmii");
		KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, 1));
		pcs = ppe_test_pcs_get(l, 5);
		KUNIT_ASSERT_FALSE(test, IS_ERR(pcs));
		clk = ppe_test_lane_clk(l, 1, i);
		KUNIT_ASSERT_FALSE(test, IS_ERR(clk));
		KUNIT_ASSERT_EQ(test, clk_rate_exclusive_get(clk), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, PHY_INTERFACE_MODE_2500BASEX),
				-EBUSY);
		KUNIT_EXPECT_FALSE(test, ppe_test_held(lane, false));
		KUNIT_EXPECT_EQ(test, *ppe_test_lane_reg(lane, PPE_TEST_PLL), 0x2bf);
		clk_rate_exclusive_put(clk);
		KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, PHY_INTERFACE_MODE_2500BASEX), 0);
		KUNIT_EXPECT_EQ(test, clk_get_rate(clk), 312500000);
		KUNIT_EXPECT_EQ(test, pcs->ops->pcs_enable(pcs), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_gate_rate(lane, 0), 312500000);
		pcs->ops->pcs_disable(pcs);
		clk_put(clk);
		ppe_test_lane_stop(l, 1);
		ppe_test_lanes_again(l);
	}
}

/* The clocks of a channel follow phylink, and stop before the lane does. */
static void ppe_test_pcs_enable(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	struct ppe_test_lane *lane = &l->lane[1];
	struct ppe_test_clk *rx = ppe_test_gate(lane, 0, 0);
	struct ppe_test_clk *tx = ppe_test_gate(lane, 0, 1);
	const struct phylink_pcs_ops *ops;
	struct phylink_pcs *pcs;
	unsigned int i;

	ppe_test_used(l, 5, 1, 0, "sgmii");
	KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, 1));
	pcs = ppe_test_pcs_get(l, 5);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pcs));
	ops = pcs->ops;

	/* The MAC asks early for them. */
	KUNIT_EXPECT_TRUE(test, pcs->poll);
	KUNIT_ASSERT_NOT_NULL(test, ops->pcs_pre_init);
	KUNIT_EXPECT_EQ(test, ops->pcs_pre_init(pcs), 0);
	KUNIT_EXPECT_EQ(test, ops->pcs_enable(pcs), 0);
	KUNIT_EXPECT_EQ(test, rx->on, 1);
	KUNIT_EXPECT_EQ(test, tx->on, 1);
	KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, PHY_INTERFACE_MODE_2500BASEX), 0);
	KUNIT_EXPECT_EQ(test, rx->on, 1);
	KUNIT_EXPECT_EQ(test, tx->on, 1);
	KUNIT_EXPECT_EQ(test, ppe_test_gate_rate(lane, 0), 312500000);
	for (i = 0; i < 2; i++) {
		ops->pcs_disable(pcs);
		KUNIT_EXPECT_EQ(test, rx->on, 0);
		KUNIT_EXPECT_EQ(test, tx->on, 0);
	}
	KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, PHY_INTERFACE_MODE_SGMII), 0);
	KUNIT_EXPECT_EQ(test, rx->on, 0);

	/* One of them does not start, at once or after a change of the mode. */
	for (i = 0; i < 2; i++) {
		struct ppe_test_clk *bad = i ? tx : rx;

		bad->dead = true;
		KUNIT_EXPECT_EQ(test, ops->pcs_enable(pcs), -EIO);
		KUNIT_EXPECT_EQ(test, rx->on, 0);
		ops->pcs_disable(pcs);
		KUNIT_EXPECT_EQ(test, rx->on, 0);
		bad->dead = false;
		KUNIT_EXPECT_EQ(test, ops->pcs_enable(pcs), 0);
		bad->dead = true;
		KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, PHY_INTERFACE_MODE_2500BASEX),
				-EIO);
		KUNIT_EXPECT_EQ(test, rx->on, 0);
		KUNIT_EXPECT_EQ(test, tx->on, 0);
		ppe_test_pcs_dead(lane, pcs, PHY_INTERFACE_MODE_2500BASEX, "no clock");
		bad->dead = false;
		ops->pcs_disable(pcs);
		KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, PHY_INTERFACE_MODE_SGMII), 0);
		KUNIT_EXPECT_EQ(test, ops->pcs_enable(pcs), 0);
		KUNIT_EXPECT_EQ(test, rx->on, 1);
		KUNIT_EXPECT_EQ(test, tx->on, 1);
		ops->pcs_disable(pcs);
	}
}

/*
 * MACs have asked for their clocks while the lane did not run. It starts later, but the clock
 * of one channel does not: the others' are given back, those behind it were never on. When it
 * works the next time each MAC has its clocks, for none asks again.
 */
static void ppe_test_pcs_partly(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	struct ppe_test_lane *lane = &l->lane[0];
	struct phylink_pcs *pcs[5];
	unsigned int bad, ch, k;

	for (bad = 0; bad < 2 * ARRAY_SIZE(pcs); bad++) {
		struct ppe_test_clk *gate = ppe_test_gate(lane, bad / 2, bad % 2);

		for (ch = 0; ch < ARRAY_SIZE(pcs); ch++)
			ppe_test_used(l, ch + 1, 0, ch, "psgmii");
		lane->deaf = 1;
		KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, 0));
		for (ch = 0; ch < ARRAY_SIZE(pcs); ch++) {
			pcs[ch] = ppe_test_pcs_get(l, ch + 1);
			KUNIT_ASSERT_FALSE(test, IS_ERR(pcs[ch]));
			KUNIT_EXPECT_EQ(test, pcs[ch]->ops->pcs_enable(pcs[ch]), 0);
		}

		gate->dead = true;
		for (k = 0; k < 2; k++) {
			KUNIT_EXPECT_EQ(test, ppe_test_set(pcs[0], PHY_INTERFACE_MODE_PSGMII),
					-EIO);
			for (ch = 0; ch < 2 * ARRAY_SIZE(pcs); ch++)
				KUNIT_EXPECT_EQ_MSG(test,
						    ppe_test_gate(lane, ch / 2, ch % 2)->on, 0,
						    "clock %u, without %u", ch, bad);
			ppe_test_pcs_dead(lane, pcs[0], PHY_INTERFACE_MODE_PSGMII, "no clock");
		}
		gate->dead = false;
		KUNIT_EXPECT_EQ(test, ppe_test_set(pcs[0], PHY_INTERFACE_MODE_PSGMII), 0);
		for (ch = 0; ch < 2 * ARRAY_SIZE(pcs); ch++)
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_gate(lane, ch / 2, ch % 2)->on, 1,
					    "clock %u, %u works again", ch, bad);

		for (ch = 0; ch < ARRAY_SIZE(pcs); ch++)
			pcs[ch]->ops->pcs_disable(pcs[ch]);
		for (ch = 0; ch < 2 * ARRAY_SIZE(pcs); ch++)
			KUNIT_EXPECT_EQ(test, ppe_test_gate(lane, ch / 2, ch % 2)->on, 0);
		ppe_test_lane_stop(l, 0);
		ppe_test_lanes_again(l);
	}
}

/*
 * The mode of a lane with an SFP cage or a PHY changes with what is plugged in,
 * from each to each. In-band status, which the cage of the RT-AX89X has, too, is
 * no fixed link.
 */
static void ppe_test_pcs_change(struct kunit *test)
{
	const struct ppe_test_mode *m[ARRAY_SIZE(ppe_test_modes)];
	static const struct {
		bool sfp;
		bool managed;
	} props[] = { { true, true }, { true, false }, { false, true } };
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	struct ppe_test_lane *lane = &l->lane[1];
	unsigned int i, j, k, n = 0;
	struct phylink_pcs *pcs;
	struct ppe_test_fail sleep;

	for (i = 0; i < ARRAY_SIZE(ppe_test_modes); i++)
		if (ppe_test_lane_has(l, 1, &ppe_test_modes[i]))
			m[n++] = &ppe_test_modes[i];
	KUNIT_ASSERT_EQ(test, n, l->soc->ref ? 3 : 5);

	ppe_test_fail_start(test, &sleep, PPE_TEST_SLEEP, false, 0, UINT_MAX);
	l->fast = true;
	for (k = 0; k < ARRAY_SIZE(props); k++) {
		struct device_node *np = ppe_test_used(l, 5, 1, 0, m[0]->name);

		if (props[k].sfp)
			ppe_test_text(l, np, "sfp", "a cage");
		if (props[k].managed)
			ppe_test_text(l, np, "managed", "in-band-status");
		KUNIT_EXPECT_TRUE(test, ppe_test_lane_start(l, 1));
		pcs = ppe_test_pcs_get(l, 5);
		if (IS_ERR(pcs)) {
			KUNIT_FAIL(test, "no channel");
			break;
		}
		KUNIT_EXPECT_EQ(test, pcs->ops->pcs_enable(pcs), 0);
		for (i = 0; i < n; i++)
			for (j = 0; j < n; j++) {
				const char *what = ppe_test_name(test, "%s to %s", m[i]->name,
								 m[j]->name);

				KUNIT_EXPECT_EQ_MSG(test, ppe_test_set(pcs, m[i]->mode), 0,
						    "%s", what);
				lane->calibrated = 0;
				KUNIT_EXPECT_EQ_MSG(test, ppe_test_set(pcs, m[j]->mode), 0,
						    "%s", what);
				KUNIT_EXPECT_EQ_MSG(test, lane->calibrated, i == j ? 0 : 2,
						    "%s", what);
				ppe_test_lane_expect(lane, m[j], m[j]->ctrl, what);
				KUNIT_EXPECT_EQ_MSG(test, ppe_test_raw_rate(lane, 0, 0),
						    m[j]->rate, "%s", what);
				KUNIT_EXPECT_EQ_MSG(test, ppe_test_raw_rate(lane, 0, 1),
						    m[j]->rate, "%s", what);
				KUNIT_EXPECT_EQ_MSG(test,
						    *ppe_test_lane_reg(lane, PPE_TEST_LOS),
						    props[k].sfp ?
						    PPE_TEST_REST | PPE_TEST_LOS_SFP :
						    PPE_TEST_REST & ~PPE_TEST_LOS_SFP,
						    "%s", what);
				KUNIT_EXPECT_EQ_MSG(test, ppe_test_gate(lane, 0, 0)->on, 1,
						    "%s", what);
				/* The lane has no such mode, and keeps the one it has. */
				KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, PHY_INTERFACE_MODE_PSGMII),
						-EINVAL);
				ppe_test_lane_expect(lane, m[j], m[j]->ctrl, what);
			}
		pcs->ops->pcs_disable(pcs);
		ppe_test_lane_stop(l, 1);
		ppe_test_lanes_again(l);
	}
	ppe_test_fail_stop(&sleep);
}

/*
 * A reset that does not do as told, in a change of the mode. If the lane's own
 * is not taken off then, a look at a register would stop the bus: none is touched
 * any more.
 */
static void ppe_test_pcs_resets(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	const struct ppe_test_mode *to = &ppe_test_modes[l->soc->ref ? 4 : 5];
	unsigned int i, rst = PPE_TEST_RST_LANE + 2;
	struct ppe_test_lane *lane = &l->lane[1];
	struct phylink_pcs *pcs;

	ppe_test_used(l, 5, 1, 0, "sgmii");
	KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, 1));
	pcs = ppe_test_pcs_get(l, 5);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pcs));
	KUNIT_EXPECT_EQ(test, pcs->ops->pcs_enable(pcs), 0);
	for (i = 0; i < 4; i++) {
		struct phylink_link_state state = { .interface = to->mode, .link = true };
		unsigned long *fault = i < 2 ? &hw->rst_fail : &hw->rst_stay;

		if (i % 2 && l->soc->ref)
			continue;
		*fault = BIT(rst + i % 2);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_set(pcs, to->mode), -EIO, "%u", i);
		KUNIT_EXPECT_EQ(test, ppe_test_gate(lane, 0, 0)->on, 0);
		pcs->ops->pcs_get_state(pcs, PHYLINK_PCS_NEG_OUTBAND, &state);
		KUNIT_EXPECT_FALSE(test, state.link);
		KUNIT_EXPECT_TRUE(test, ppe_test_idle(lane, 0));
		*fault = 0;
		if (i == 2) {
			unsigned int reads = lane->reads;

			KUNIT_EXPECT_NE(test, ppe_test_set(pcs, to->mode), 0);
			KUNIT_EXPECT_EQ(test, lane->reads, reads);
			pcs->ops->pcs_disable(pcs);
			ppe_test_lane_stop(l, 1);
			KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, 1));
			pcs = ppe_test_pcs_get(l, 5);
			KUNIT_ASSERT_FALSE(test, IS_ERR(pcs));
			KUNIT_EXPECT_EQ(test, pcs->ops->pcs_enable(pcs), 0);
			continue;
		}
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_set(pcs, to->mode), 0, "%u", i);
		ppe_test_lane_expect(lane, to, to->ctrl, "after a reset that failed");
		KUNIT_EXPECT_EQ(test, ppe_test_gate(lane, 0, 0)->on, 1);
		KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, PHY_INTERFACE_MODE_SGMII), 0);
	}
	pcs->ops->pcs_disable(pcs);
}

/* The clock that the lane of IPQ5018 passes on to a switch or PHY */
static void ppe_test_pcs_ref(struct kunit *test)
{
	static const struct {
		unsigned long rate;
		unsigned long is;
	} at[] = {
		{ 25000000, 25000000 }, { 50000000, 50000000 },
		{ 1000000, 25000000 }, { 25000001, 50000000 },
		{ 125000000, 50000000 },
	};
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	struct ppe_test_lane *lane = &l->lane[1];
	unsigned int i, half;
	struct phylink_pcs *pcs;
	struct clk *clk;

	for (half = 0; half < 2; half++) {
		ppe_test_used(l, 5, 1, 0, "sgmii");
		/* The boot loader had it stopped, at the full or at half the rate. */
		lane->refclk = half << 1;
		KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, 1));
		KUNIT_EXPECT_FALSE(test, IS_ERR(ppe_test_lane_clk(l, 1, UNIPHY_CLK_RX)));
		KUNIT_EXPECT_FALSE(test, IS_ERR(ppe_test_lane_clk(l, 1, UNIPHY_CLK_TX)));
		clk = ppe_test_lane_clk(l, 1, UNIPHY_CLK_REF);
		if (!l->soc->ref) {
			KUNIT_EXPECT_PTR_EQ(test, clk, ERR_PTR(-EINVAL));
			KUNIT_EXPECT_EQ(test, *ppe_test_lane_reg(lane, PPE_TEST_REFCLK),
					half << 1);
			ppe_test_lane_stop(l, 1);
			continue;
		}
		KUNIT_ASSERT_FALSE(test, IS_ERR(clk));
		/* On, with 1.5 V */
		KUNIT_EXPECT_EQ(test, *ppe_test_lane_reg(lane, PPE_TEST_REFCLK),
				1 << 2 | half << 1 | 1);
		KUNIT_EXPECT_EQ(test, clk_get_rate(clk), half ? 25000000 : 50000000);
		for (i = 0; i < ARRAY_SIZE(at); i++) {
			bool slow = at[i].is == 25000000;

			KUNIT_EXPECT_EQ(test, clk_set_rate(clk, at[i].rate), 0);
			KUNIT_EXPECT_EQ(test, clk_get_rate(clk), at[i].is);
			KUNIT_EXPECT_EQ(test, *ppe_test_lane_reg(lane, PPE_TEST_REFCLK),
					1 << 2 | slow << 1 | 1);
		}
		/* A change of the mode takes it away for no longer than the reset. */
		pcs = ppe_test_pcs_get(l, 5);
		KUNIT_ASSERT_FALSE(test, IS_ERR(pcs));
		KUNIT_EXPECT_EQ(test, clk_set_rate(clk, half ? 50000000 : 25000000), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, PHY_INTERFACE_MODE_2500BASEX), 0);
		KUNIT_EXPECT_EQ(test, *ppe_test_lane_reg(lane, PPE_TEST_REFCLK),
				1 << 2 | !half << 1 | 1);
		/* Nor does a lane that is not calibrated. */
		lane->deaf = 2;
		KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, PHY_INTERFACE_MODE_SGMII),
				-ETIMEDOUT);
		KUNIT_EXPECT_EQ(test, ppe_test_set(pcs, PHY_INTERFACE_MODE_SGMII), 0);
		KUNIT_EXPECT_EQ(test, *ppe_test_lane_reg(lane, PPE_TEST_REFCLK),
				1 << 2 | !half << 1 | 1);
		KUNIT_EXPECT_EQ(test, hw->clk[PPE_TEST_CLK_REF].on, 1);
		clk_put(clk);
		ppe_test_lane_stop(l, 1);
	}
}

/* What another driver can do with the clock output at any time */
enum {
	PPE_TEST_REF_ASK,
	PPE_TEST_REF_OFF,
	PPE_TEST_REF_ON,
	PPE_TEST_REF_HALF,
	PPE_TEST_REF_FULL,
	PPE_TEST_REF_STEPS,
};

static void ppe_test_ref_step(struct ppe_test_lane *lane)
{
	struct kunit *test = lane->l->hw->test;
	struct regmap *regs = dev_get_regmap(&lane->pdev->dev, NULL);
	bool on = lane->step != PPE_TEST_REF_ON;
	unsigned int val;

	KUNIT_EXPECT_EQ(test, clk_hw_is_enabled(__clk_get_hw(lane->clk)), on);
	switch (lane->step) {
	case PPE_TEST_REF_OFF:
		clk_disable(lane->clk);
		KUNIT_EXPECT_FALSE(test, clk_hw_is_enabled(__clk_get_hw(lane->clk)));
		break;
	case PPE_TEST_REF_ON:
		KUNIT_EXPECT_EQ(test, clk_enable(lane->clk), 0);
		KUNIT_EXPECT_TRUE(test, clk_hw_is_enabled(__clk_get_hw(lane->clk)));
		break;
	case PPE_TEST_REF_HALF:
		KUNIT_EXPECT_EQ(test, clk_set_rate(lane->clk, 25000000), 0);
		break;
	case PPE_TEST_REF_FULL:
		KUNIT_EXPECT_EQ(test, clk_set_rate(lane->clk, 50000000), 0);
		break;
	}
	/* Somebody looks at the registers over debugfs. */
	if (ppe_test_held(lane, false)) {
		KUNIT_EXPECT_NE(test, regmap_read(regs, PPE_TEST_MODE, &val), 0);
		KUNIT_EXPECT_NE(test, regmap_read(regs, PPE_TEST_CALIB, &val), 0);
	}
	lane->step = PPE_TEST_REF_STEPS;
}

/*
 * The clock output is used while the lane is in reset, or is not calibrated
 * afterwards. It is what it was asked to be as soon as the lane is back.
 */
static void ppe_test_pcs_ref_reset(struct kunit *test)
{
	/* What is done, and what the register holds then */
	static const struct {
		u8 step;
		u8 val;
	} at[] = {
		{ PPE_TEST_REF_ASK, 1 << 2 | 1 },
		{ PPE_TEST_REF_OFF, 1 << 2 },
		{ PPE_TEST_REF_ON, 1 << 2 | 1 },
		{ PPE_TEST_REF_HALF, 1 << 2 | BIT(1) | 1 },
		{ PPE_TEST_REF_OFF, 1 << 2 | BIT(1) },
		{ PPE_TEST_REF_ON, 1 << 2 | BIT(1) | 1 },
		{ PPE_TEST_REF_FULL, 1 << 2 | 1 },
	};
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	struct ppe_test_lane *lane = &l->lane[1];
	struct phylink_pcs *pcs;
	unsigned int i, deaf;

	if (!l->soc->ref)
		kunit_skip(test, "no clock output");

	ppe_test_used(l, 5, 1, 0, "sgmii");
	lane->refclk = 0;
	KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, 1));
	pcs = ppe_test_pcs_get(l, 5);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pcs));
	lane->clk = ppe_test_lane_clk(l, 1, UNIPHY_CLK_REF);
	KUNIT_ASSERT_FALSE(test, IS_ERR(lane->clk));
	for (deaf = 0; deaf < 3; deaf++)
		for (i = 0; i < ARRAY_SIZE(at); i++) {
			const char *what = ppe_test_name(test, "step %u, %u", i, deaf);
			phy_interface_t to = (i + deaf) % 2 ?
					     PHY_INTERFACE_MODE_SGMII :
					     PHY_INTERFACE_MODE_2500BASEX;

			lane->step = at[i].step;
			lane->deaf = deaf;
			/* Not calibrated after the PLL's reset, it sees no other. */
			if (deaf == 1)
				ppe_test_ref_step(lane);
			else
				lane->in_reset = ppe_test_ref_step;
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_set(pcs, to), deaf ? -ETIMEDOUT : 0,
					    "%s", what);
			lane->in_reset = NULL;
			KUNIT_EXPECT_EQ_MSG(test, lane->step, PPE_TEST_REF_STEPS, "%s", what);
			KUNIT_EXPECT_EQ_MSG(test, *ppe_test_lane_reg(lane, PPE_TEST_REFCLK),
					    at[i].val, "%s", what);
			KUNIT_EXPECT_EQ_MSG(test, clk_get_rate(lane->clk),
					    at[i].val & BIT(1) ? 25000000 : 50000000, "%s",
					    what);
			if (deaf)
				ppe_test_pcs_dead(lane, pcs, to, what);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_set(pcs, to), 0, "%s", what);
			KUNIT_EXPECT_EQ_MSG(test, *ppe_test_lane_reg(lane, PPE_TEST_REFCLK),
					    at[i].val, "%s", what);
		}
	clk_put(lane->clk);
	lane->clk = NULL;
}

/* The boot loader has not used the lane. */
static void ppe_test_pcs_cold(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	unsigned int i;

	for (i = 0; i < 2; i++) {
		const struct ppe_test_mode *m = &ppe_test_modes[i ? 2 : 0];
		struct ppe_test_lane *lane = &l->lane[i];

		lane->cold = true;
		KUNIT_EXPECT_TRUE(test, ppe_test_lane_start(l, i));
		KUNIT_EXPECT_EQ(test, lane->reads, 0);
		ppe_test_lane_stop(l, i);
		ppe_test_used(l, i ? 5 : 1, i, 0, m->name);
		KUNIT_EXPECT_TRUE(test, ppe_test_lane_start(l, i));
		ppe_test_lane_expect(lane, m, i ? m->ctrl : m->ctrl5, m->name);
		ppe_test_lane_stop(l, i);
		hw->rst_stay = BIT(PPE_TEST_RST_LANE + 2 * i);
		KUNIT_EXPECT_TRUE(test, ppe_test_lane_start(l, i));
		KUNIT_EXPECT_EQ(test, lane->reads, 0);
		KUNIT_EXPECT_PTR_EQ(test, ppe_test_pcs_get(l, i ? 5 : 1), ERR_PTR(-EIO));
		hw->rst_stay = 0;
		ppe_test_lane_stop(l, i);
	}
}

/* Every allocation of the probe fails once, and then every one from there on. */
static void ppe_test_pcs_memory(struct kunit *test)
{
	static const unsigned int num[] = { 1, UINT_MAX };
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	struct ppe_test_lane *lane = &l->lane[1];
	const struct ppe_test_mode *m = &ppe_test_modes[l->soc->ref ? 2 : 5];
	struct ppe_test_fail fail, sleep;
	unsigned int i, used, failed = 0;
	struct ppe_test_sites *sites;

	sites = kunit_kzalloc(test, sizeof(*sites), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sites);
	ppe_test_fail_start(test, &sleep, PPE_TEST_SLEEP, false, 0, UINT_MAX);
	l->fast = true;
	for (used = 0; used < 2; used++) {
		if (used)
			ppe_test_used(l, 5, 1, 0, m->name);
		KUNIT_EXPECT_TRUE(test, ppe_test_lane_start(l, 1));
		for (i = 0; i < ARRAY_SIZE(num); i++)
			for (sites->num = 0;;) {
				const int *ref = &hw->clk[PPE_TEST_CLK_REF].on;
				unsigned int hits;
				bool bound, gives;
				int on;

				device_release_driver(&lane->pdev->dev);
				ppe_test_lane_check(lane, false);
				ppe_test_lane_fill(lane);
				on = *ref;
				ppe_test_fail_next(test, &fail, PPE_TEST_SLAB, sites, false,
						   0, num[i]);
				bound = device_attach(&lane->pdev->dev) == 1;
				hits = ppe_test_fail_stop(&fail);
				ppe_test_lane_check(lane, bound);
				gives = !IS_ERR(ppe_test_pcs_get(l, 5));
				failed += used ? !gives : !bound;
				if (!bound) {
					KUNIT_EXPECT_FALSE(test, gives);
					KUNIT_EXPECT_EQ(test, *ref, on);
				}
				if (gives)
					ppe_test_lane_expect(lane, m, m->ctrl, "memory");
				if (!hits) {
					KUNIT_EXPECT_TRUE(test, bound);
					KUNIT_EXPECT_EQ(test, gives, !!used);
					break;
				}
			}
		ppe_test_lane_stop(l, 1);
	}
	ppe_test_fail_stop(&sleep);
	KUNIT_EXPECT_GT(test, failed, 20);
}

/* The switch on its lanes */

/* What a PHY that has a link sends on a channel */
static void ppe_test_lane_word(struct ppe_test_lanes *l, unsigned int port, bool on)
{
	struct ppe_test_lane *lane = &l->lane[port < 5 ? 0 : port - 4];
	bool xpcs = *ppe_test_lane_reg(lane, PPE_TEST_MODE) & BIT(12);

	if (xpcs) {
		*ppe_test_xpcs_reg(lane, PPE_TEST_AN_STS) = BIT(14) | 3 << 10;
		*ppe_test_xpcs_reg(lane, PPE_TEST_KR_STS) = on ? BIT(12) : 0;
	} else {
		*ppe_test_lane_reg(lane, PPE_TEST_STS(port < 5 ? port - 1 : 0)) =
			on ? BIT(7) | BIT(6) | 2 << 4 : 0;
	}
}

static void ppe_test_pcs_ports(struct ppe_test_lanes *l, unsigned int deaf,
			       bool open)
{
	struct ppe_test_hw *hw = l->hw;
	unsigned int i, port, lanes = hw->soc->gmacs - 3;
	struct kunit *test = hw->test;

	/* The switch waits for the last one. */
	for (i = 0; i < PPE_TEST_PCS; i++) {
		KUNIT_EXPECT_EQ(test, ppe_test_hw_probe(hw),
				i && hw->soc->gmacs < 6 && i == 2 ? 0 : -ENODEV);
		ppe_test_hw_remove(hw);
		l->lane[i].deaf = BIT(i) & deaf ? ~0 : 0;
		if (open && i < lanes)
			ppe_test_gates_open(&l->lane[i]);
		KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, i));
	}
	KUNIT_ASSERT_EQ_MSG(test, ppe_test_hw_probe(hw), 0, "without lanes %#x", deaf);

	for (port = 1; port <= hw->soc->gmacs; port++) {
		struct ppe_test_lane *lane = &l->lane[port < 5 ? 0 : port - 4];
		bool works = !(deaf & BIT(lane->num));
		struct net_device *dev = ppe_test_open(hw, port);
		unsigned int ch = port < 5 ? port - 1 : 0;

		ppe_test_lane_word(l, port, true);
		if (port == 1)
			hw->phy[MII_BMSR] = BMSR_LSTATUS;
		if (works)
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(netif_carrier_ok(dev)),
					      "port %u has no link", port);
		else
			ssleep(2);
		KUNIT_EXPECT_EQ_MSG(test, netif_carrier_ok(dev), works, "port %u", port);
		if (works && netif_carrier_ok(dev)) {
			const struct ppe_port *p = netdev_priv(dev);
			unsigned int speed = p->speed, want = SPEED_1000;

			if (port >= 5)
				want = port == 6 || l->soc->ref ? SPEED_2500 : SPEED_10000;
			KUNIT_EXPECT_EQ_MSG(test, speed, want, "port %u", port);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_gate_rate(lane, ch),
					    speed == SPEED_1000 ? 125000000 : 312500000,
					    "port %u", port);
			KUNIT_EXPECT_TRUE(test, ppe_test_mac_on(hw, port));
		}
		ppe_test_lane_word(l, port, false);
		if (port == 1)
			hw->phy[MII_BMSR] = 0;
		if (port != 4)
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(!netif_carrier_ok(dev)),
					      "port %u keeps its link", port);
		ppe_test_close(dev);
		if (works || port < 5)
			continue;

		/* It is tried again whenever the port is opened. */
		lane->deaf = 0;
		dev = ppe_test_open(hw, port);
		ppe_test_lane_word(l, port, true);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(netif_carrier_ok(dev)),
				      "port %u has no link later", port);
		KUNIT_EXPECT_TRUE(test, ppe_test_mac_on(hw, port));
		ppe_test_lane_word(l, port, false);
		ppe_test_close(dev);
	}
	ppe_test_hw_remove(hw);
	for (i = 0; i < PPE_TEST_PCS; i++) {
		if (open && i < lanes)
			ppe_test_gates_close(&l->lane[i], "below the switch");
		ppe_test_lane_stop(l, i);
	}
}

static void ppe_test_pcs_all(struct ppe_test_lanes *l)
{
	ppe_test_props_back(l->hw);
	ppe_test_lanes_tree(l, true);
	if (l->soc->ref)
		ppe_test_text(l, ppe_test_node(l->hw, ppe_test_port_name(l, 5)),
			      "phy-mode", "2500base-x");
}

static void ppe_test_pcs_switch_on(struct kunit *test, bool open)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	unsigned int i;

	ppe_test_pcs_all(l);
	for (i = 0; i < hw->soc->gmacs - 3; i++)
		ppe_test_pcs_ports(l, BIT(i), open);
	ppe_test_pcs_ports(l, 0, open);
}

/* A lane that is not calibrated costs its own ports their link, no others. */
static void ppe_test_pcs_switch(struct kunit *test)
{
	ppe_test_pcs_switch_on(test, false);
}

/* The same after a boot loader that has left all gates open */
static void ppe_test_pcs_switch_open(struct kunit *test)
{
	ppe_test_pcs_switch_on(test, true);
}

/* A lane that never leaves its reset costs its own ports, and no others. */
static void ppe_test_pcs_broken(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	unsigned int i, k, port;

	ppe_test_pcs_all(l);
	for (i = 0; i < hw->soc->gmacs - 3; i++) {
		hw->rst_stay = BIT(PPE_TEST_RST_LANE + 2 * i);
		for (k = 0; k < PPE_TEST_PCS; k++)
			KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, k));
		k = ppe_test_hw_probe(hw);
		KUNIT_EXPECT_EQ_MSG(test, (int)k, 0, "without lane %u", i);
		for (port = 1; !k && port <= hw->soc->gmacs; port++) {
			bool works = (port < 5 ? 0 : port - 4) != i;
			struct net_device *dev;

			KUNIT_EXPECT_EQ_MSG(test, !!hw->ppe->ports[port], works,
					    "port %u without lane %u", port, i);
			if (!works || !hw->ppe->ports[port])
				continue;
			dev = ppe_test_open(hw, port);
			ppe_test_lane_word(l, port, true);
			if (port == 1)
				hw->phy[MII_BMSR] = BMSR_LSTATUS;
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(netif_carrier_ok(dev)),
					      "port %u has no link without lane %u", port, i);
			ppe_test_lane_word(l, port, false);
			if (port == 1)
				hw->phy[MII_BMSR] = 0;
			ppe_test_close(dev);
		}
		ppe_test_hw_remove(hw);
		hw->rst_stay = 0;
		for (k = 0; k < PPE_TEST_PCS; k++)
			ppe_test_lane_stop(l, k);
	}
}

/*
 * Somebody reads the file "registers" of regmap's debugfs. It shows each register that
 * can be read and is not precious, see regmap_printable(). With PSGMII the XPCS is in
 * reset, and a read of its window or of the page there stops the bus.
 */
static void ppe_test_pcs_dump(struct kunit *test)
{
	static const u16 ours[] = {
		PPE_TEST_REFCLK, PPE_TEST_CALIB, PPE_TEST_MISC2, PPE_TEST_MODE, PPE_TEST_CH(0),
		PPE_TEST_STS(0), PPE_TEST_CH(4), PPE_TEST_STS(4), PPE_TEST_LOS, PPE_TEST_PLL,
	};
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_lanes *l = hw->lanes;
	struct ppe_test_lane *lane = &l->lane[0];
	unsigned int i, reg, val, inside = 0;
	const struct regmap_config *config;
	struct regmap *regs;

	ppe_test_used(l, 1, 0, 0, "psgmii");
	KUNIT_ASSERT_TRUE(test, ppe_test_lane_start(l, 0));
	KUNIT_ASSERT_FALSE(test, IS_ERR(ppe_test_pcs_get(l, 1)));
	if (!l->soc->ref)
		KUNIT_ASSERT_TRUE(test, ppe_test_held(lane, true));
	regs = dev_get_regmap(&lane->pdev->dev, NULL);
	config = lane->config;
	KUNIT_ASSERT_NOT_NULL(test, config->precious_table);

	for (i = 0; i < ARRAY_SIZE(ours); i++) {
		KUNIT_EXPECT_EQ_MSG(test, regmap_read(regs, ours[i], &val), 0, "%#x", ours[i]);
		KUNIT_EXPECT_FALSE_MSG(test, regmap_check_range_table(regs, ours[i],
								      config->precious_table),
				       "%#x", ours[i]);
	}
	KUNIT_EXPECT_NE(test, regmap_read(regs, PPE_TEST_WINDOW, &val), 0);
	KUNIT_EXPECT_NE(test, regmap_read(regs, PPE_TEST_PAGE_SEL - 4, &val), 0);
	for (reg = 0; reg <= config->max_register; reg += config->reg_stride) {
		if (!(reg % SZ_64K))
			cond_resched();
		if (!regmap_check_range_table(regs, reg, config->precious_table) &&
		    !regmap_read(regs, reg, &val))
			inside += reg >= PPE_TEST_WINDOW && reg < PPE_TEST_WINDOW_END;
	}
	KUNIT_EXPECT_EQ_MSG(test, inside, 0, "registers of the window");
	ppe_test_lane_check(lane, true);
}

static struct kunit_case ppe_test_pcs_cases[] = {
	PPE_TEST_LANE_CASE(ppe_test_pcs_modes),
	PPE_TEST_LANE_CASE(ppe_test_pcs_speeds),
	PPE_TEST_LANE_CASE(ppe_test_pcs_state),
	PPE_TEST_LANE_CASE(ppe_test_pcs_shared),
	PPE_TEST_LANE_CASE(ppe_test_pcs_trees),
	PPE_TEST_LANE_CASE(ppe_test_pcs_xlate),
	PPE_TEST_LANE_CASE(ppe_test_pcs_unused),
	PPE_TEST_LANE_CASE(ppe_test_pcs_open_unused),
	PPE_TEST_LANE_CASE(ppe_test_pcs_open_used),
	PPE_TEST_LANE_CASE(ppe_test_pcs_open_deaf),
	PPE_TEST_LANE_CASE(ppe_test_pcs_open_deaf_late),
	PPE_TEST_LANE_CASE(ppe_test_pcs_deaf),
	PPE_TEST_LANE_CASE(ppe_test_pcs_held),
	PPE_TEST_LANE_CASE(ppe_test_pcs_enable),
	PPE_TEST_LANE_CASE(ppe_test_pcs_partly),
	PPE_TEST_LANE_CASE(ppe_test_pcs_change),
	PPE_TEST_LANE_CASE(ppe_test_pcs_resets),
	PPE_TEST_LANE_CASE(ppe_test_pcs_ref),
	PPE_TEST_LANE_CASE(ppe_test_pcs_ref_reset),
	PPE_TEST_LANE_CASE(ppe_test_pcs_dump),
	PPE_TEST_LANE_CASE(ppe_test_pcs_cold),
	PPE_TEST_LANE_CASE(ppe_test_pcs_memory),
	PPE_TEST_LANE_CASE(ppe_test_pcs_switch),
	PPE_TEST_LANE_CASE(ppe_test_pcs_switch_open),
	PPE_TEST_LANE_CASE(ppe_test_pcs_broken),
	{}
};

static struct kunit_suite ppe_test_pcs_suite = {
	.name = "qcom-ppe-v1-pcs",
	.init = ppe_test_lanes_init,
	.exit = ppe_test_lanes_exit,
	.test_cases = ppe_test_pcs_cases,
};

kunit_test_suite(ppe_test_pcs_suite);
