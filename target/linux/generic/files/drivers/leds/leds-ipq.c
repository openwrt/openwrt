// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm IPQ4019/IPQ8074 LED controller.
 *
 * Copyright (c) 2026 Qingfang Deng <qingfang.deng@linux.dev>
 */

#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/leds.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/types.h>

#define IPQ_LEDC_REGS			12
#define IPQ_LEDC_CG(n)			((n) * 4)

/*
 * CG0 selects the operating mode. Bit 0 enables the serial clock.
 * Both period and compare fields interpret zero values as FIELD_MAX + 1.
 * Direct mode and the blink timers operate independently of bit 0.
 */
#define IPQ_LEDC_CLK_ENABLE		BIT(0)
#define IPQ_LEDC_MODE			GENMASK(2, 1)
#define IPQ_LEDC_MODE_DIRECT		0
#define IPQ_LEDC_MODE_BURST		1
#define IPQ_LEDC_MODE_CONTINUOUS	2
#define IPQ_LEDC_CLK_PERIOD		GENMASK(16, 3)
#define IPQ_LEDC_CLK_COMPARE		GENMASK(30, 17)
#define IPQ_LEDC_CLK_PERIOD_MAX		(FIELD_MAX(IPQ_LEDC_CLK_PERIOD) + 1)

/* CG1 through CG3 have six source selectors each. CG4 has five. */
#define IPQ_LEDC_SOURCE_OUTPUTS		23
#define IPQ_LEDC_SOURCE_REG(n)		(1 + (n) / 6)
#define IPQ_LEDC_SOURCE_SHIFT(n)	(((n) % 6) * 5)
#define IPQ_LEDC_SOURCE_MASK		GENMASK(4, 0)

/* IPQ4019 radio CORE_SW_OUTPUT bits 0 and 1. */
#define IPQ_LEDC_WIFI_2G_0		0
#define IPQ_LEDC_WIFI_2G_1		1
#define IPQ_LEDC_WIFI_5G_0		2
#define IPQ_LEDC_WIFI_5G_1		3

/* Each IPQ4019 ESS port supplies three programmable, active-low LED signals. */
#define IPQ_LEDC_ESS_PORT1_LED0		4
#define IPQ_LEDC_ESS_PORT1_LED1		5
#define IPQ_LEDC_ESS_PORT1_LED2		6
#define IPQ_LEDC_ESS_PORT2_LED0		7
#define IPQ_LEDC_ESS_PORT2_LED1		8
#define IPQ_LEDC_ESS_PORT2_LED2		9
#define IPQ_LEDC_ESS_PORT3_LED0		10
#define IPQ_LEDC_ESS_PORT3_LED1		11
#define IPQ_LEDC_ESS_PORT3_LED2		12
#define IPQ_LEDC_ESS_PORT4_LED0		13
#define IPQ_LEDC_ESS_PORT4_LED1		14
#define IPQ_LEDC_ESS_PORT4_LED2		15
#define IPQ_LEDC_ESS_PORT5_LED0		16
#define IPQ_LEDC_ESS_PORT5_LED1		17
#define IPQ_LEDC_ESS_PORT5_LED2		18
#define IPQ_LEDC_ESS_FIRST		IPQ_LEDC_ESS_PORT1_LED0
#define IPQ_LEDC_ESS_LAST		IPQ_LEDC_ESS_PORT5_LED2

#define IPQ_LEDC_BLINK0			19
#define IPQ_LEDC_BLINK1			20
#define IPQ_LEDC_BLINK2			21
#define IPQ_LEDC_BLINK3			22

/* Source IDs 23-31 are reserved and drive LOW on IPQ4019. */
#define IPQ_LEDC_LAST_SOURCE		((int)IPQ_LEDC_SOURCE_MASK)

/*
 * CG5, CG6 and CG7 each contain one bit per serial output.
 * CG5 gates the selected native signal.
 * CG6 ORs a software level into the signal.
 * CG7 inverts the resulting serial level.
 * serial[n] = ((native[n] & CG5[n]) | CG6[n]) ^ CG7[n]
 *
 * Direct mode ignores these registers.
 */
#define IPQ_LEDC_OUTPUTS		32

/* CG8 controls the clock polarity, frame length, strobe and frame interval. */
#define IPQ_LEDC_CLK_INVERT		BIT(0)
#define IPQ_LEDC_FRAME_LENGTH		GENMASK(5, 1)
#define IPQ_LEDC_STROBE_SLOT		GENMASK(10, 6)
#define IPQ_LEDC_STROBE_INVERT		BIT(11)
#define IPQ_LEDC_INTERVAL		GENMASK(29, 12)
#define IPQ_LEDC_INTERVAL_SCALE		16U
/* A burst needs three serial clock periods beyond the data length. */
#define IPQ_LEDC_BURST_OVERHEAD		3U

/*
 * CG9 has one byte per generator. Within that byte, bits [4:1] hold the
 * frequency code F and bits [7:5] hold the duty code D.
 *
 * For F = 0..6 and D = 0..4, the nominal HIGH percentages in code order
 * are 50, 25, 33, 67 and 75. F selects the percentage when F = 0..4.
 * D selects it when F = 5 or 6.
 *
 * Let count = 6400 >> F and percent be the HIGH percentage (25 for 25%).
 * One blink period lasts count - 1 CG10 ticks. The phase lengths are
 *
 *     high_ticks = (count * percent) / 100 - 1
 *     low_ticks  = (count - 1) - high_ticks
 *
 * Division rounds down. CG7 can invert the level on serial outputs.
 */
#define IPQ_LEDC_BLINKS			4
#define IPQ_LEDC_BLINK_SHIFT(n)		((n) * 8)
#define IPQ_LEDC_BLINK_MASK		GENMASK(7, 0)
#define IPQ_LEDC_BLINK_ENABLE		BIT(0)
#define IPQ_LEDC_BLINK_FREQ		GENMASK(4, 1)
#define IPQ_LEDC_BLINK_DUTY		GENMASK(7, 5)

/*
 * CG10 supplies the shared blink tick. B is the period count in CG10[15:0].
 * Q is the compare count in CG10[31:16].
 *
 * When Q < B, one tick spans B + 1 reference clock cycles. At fixed B,
 * increasing Q by one delays the tick by one reference clock cycle.
 * When Q >= B, all four generators hold their counters and output levels.
 */
#define IPQ_LEDC_BLINK_PERIOD		GENMASK(15, 0)
#define IPQ_LEDC_BLINK_COMPARE		GENMASK(31, 16)
#define IPQ_LEDC_BLINK_TICKS		6400U
#define IPQ_LEDC_BLINK_DIV_MAX		(FIELD_MAX(IPQ_LEDC_BLINK_PERIOD) + 1)
/* Longest single blink phase, in reference clock cycles. */
#define IPQ_LEDC_MAX_PHASE_TICKS	(IPQ_LEDC_BLINK_TICKS / 2 * IPQ_LEDC_BLINK_DIV_MAX)

/*
 * On IPQ4019, CG11 selects data (0), clock (1), strobe (2) or LOW (3)
 * in serial modes. Direct mode bypasses CG11.
 */
#define IPQ_LEDC_PINS_4019		12
#define IPQ_LEDC_PINS_8074		3
#define IPQ_LEDC_PIN_SELECT		GENMASK(25, 0)
#define IPQ_LEDC_PIN_MASK		3U
#define IPQ_LEDC_PIN_DATA		0U
#define IPQ_LEDC_PIN_CLOCK		1U
#define IPQ_LEDC_PIN_STROBE		2U

#define IPQ_LEDC_PHASE_TOLERANCE_DIV	20U	/* 5% of the requested phase */

static const u8 ipq_ledc_blink_percent[] = { 50, 25, 33, 67, 75 };

static const struct of_device_id ipq_ledc_of_match[] = {
	{ .compatible = "qcom,ipq4019-ledc", .data = (void *)IPQ_LEDC_PINS_4019 },
	{ .compatible = "qcom,ipq8074-ledc", .data = (void *)IPQ_LEDC_PINS_8074 },
	{ }
};
MODULE_DEVICE_TABLE(of, ipq_ledc_of_match);

struct ipq_ledc {
	void __iomem *base;
	spinlock_t serial_lock;
	unsigned long blink_claimed;
	u32 blink_divider;
	u32 rate;
};

struct ipq_led {
	struct led_classdev cdev;
	struct device_node *node;
	struct ipq_ledc *ledc;
	unsigned int index;
	/* -1 means no generator; otherwise the hardware index is 0..3. */
	int blink;
};

struct ipq_ledc_config {
	struct ipq_led *leds[IPQ_LEDC_OUTPUTS];
	unsigned int num_leds;
	u32 clock_hz;
	u32 frame_us;
	u32 num_outputs;
	u32 num_pins;
	u32 data_pin;
	u32 clock_pin;
	u32 strobe_pin;
	u32 strobe_slot;
	u32 active_low;
	bool clock_inverted;
	bool strobe_enabled;
	bool strobe_inverted;
};

static void ipq_ledc_update_bits(struct ipq_ledc *ledc, unsigned int cg,
				 u32 mask, u32 value)
{
	void __iomem *reg = ledc->base + IPQ_LEDC_CG(cg);
	u32 old = readl(reg);
	u32 val = (old & ~mask) | (value & mask);

	if (val != old)
		writel(val, reg);
}

static void ipq_ledc_blink_config(struct ipq_ledc *ledc, unsigned int blink,
				u8 config)
{
	void __iomem *reg = ledc->base + IPQ_LEDC_CG(9);
	u32 shift = IPQ_LEDC_BLINK_SHIFT(blink);
	u32 val = readl(reg);
	u8 old = val >> shift;

	/* Repeated throughput updates must not restart an unchanged pattern. */
	if (config == old)
		return;

	/* Restart on a shorter period to avoid waiting for a 16-bit counter wrap. */
	if ((old & config & IPQ_LEDC_BLINK_ENABLE) &&
	    (config & IPQ_LEDC_BLINK_FREQ) > (old & IPQ_LEDC_BLINK_FREQ))
		writel(val & ~(IPQ_LEDC_BLINK_ENABLE << shift), reg);

	val &= ~(IPQ_LEDC_BLINK_MASK << shift);
	writel(val | ((u32)config << shift), reg);
}

/* Each active generator has one output owner. */
static void ipq_ledc_blink_stop(struct ipq_led *led)
{
	struct ipq_ledc *ledc = led->ledc;

	if (led->blink < 0)
		return;

	ipq_ledc_blink_config(ledc, led->blink, 0);
	__clear_bit(led->blink, &ledc->blink_claimed);
	led->blink = -1;
}

static void ipq_ledc_output_set(struct ipq_led *led, bool on)
{
	struct ipq_ledc *ledc = led->ledc;
	u32 mask = BIT(led->index);

	if (led->blink >= 0) {
		ipq_ledc_update_bits(ledc, 5, mask, 0);
		ipq_ledc_blink_stop(led);
	}
	ipq_ledc_update_bits(ledc, 6, mask, on ? mask : 0);
}

static void ipq_ledc_connect_source(struct ipq_led *led, unsigned int source)
{
	struct ipq_ledc *ledc = led->ledc;
	u32 shift = IPQ_LEDC_SOURCE_SHIFT(led->index);
	u32 mask = BIT(led->index);

	ipq_ledc_update_bits(ledc, IPQ_LEDC_SOURCE_REG(led->index),
			     IPQ_LEDC_SOURCE_MASK << shift, source << shift);
	ipq_ledc_update_bits(ledc, 6, mask, 0);
	ipq_ledc_update_bits(ledc, 5, mask, mask);
}

static void ipq_ledc_release(void *data)
{
	struct ipq_led *led = data;

	guard(spinlock_irqsave)(&led->ledc->serial_lock);
	ipq_ledc_output_set(led, false);
}

static void ipq_led_brightness_set(struct led_classdev *cdev,
				   enum led_brightness brightness)
{
	struct ipq_led *led = container_of(cdev, struct ipq_led, cdev);

	guard(spinlock_irqsave)(&led->ledc->serial_lock);
	ipq_ledc_output_set(led, brightness != LED_OFF);
}

static void ipq_ledc_set_blink_divider(struct ipq_ledc *ledc, u32 divider)
{
	u32 period = divider - 1;

	writel(FIELD_PREP(IPQ_LEDC_BLINK_PERIOD, period) |
	       FIELD_PREP(IPQ_LEDC_BLINK_COMPARE, period / 2),
	       ledc->base + IPQ_LEDC_CG(10));
	ledc->blink_divider = divider;
}

struct ipq_ledc_blink {
	u32 divider;
	u16 on;
	u16 off;
	u8 freq;
	u8 duty;
};

/* Match both phases within 5%, keeping an already shared clock fixed. */
static int ipq_ledc_blink_find(u32 on, u32 off, u32 divider,
			     struct ipq_ledc_blink *blink)
{
	u64 best_error = U64_MAX;
	u32 on_tol = on / IPQ_LEDC_PHASE_TOLERANCE_DIV;
	u32 off_tol = off / IPQ_LEDC_PHASE_TOLERANCE_DIV;
	unsigned int freq, duty;

	for (freq = 0; freq <= 6; freq++) {
		unsigned int duties = freq < 5 ? 1 : 5;
		u32 ticks = IPQ_LEDC_BLINK_TICKS >> freq;

		for (duty = 0; duty < duties; duty++) {
			u32 percent = ipq_ledc_blink_percent[freq < 5 ? freq : duty];
			u32 high = ticks * percent / 100 - 1;
			u32 low = ticks - 1 - high;
			u32 lower, upper, div, diff_on, diff_off;
			u64 error;

			/* Intersect both phase tolerances before choosing a divider. */
			lower = max(DIV_ROUND_UP(on - on_tol, high),
				    DIV_ROUND_UP(off - off_tol, low));
			upper = min((on + on_tol) / high, (off + off_tol) / low);
			lower = max(lower, 2U);
			upper = min_t(u32, upper, IPQ_LEDC_BLINK_DIV_MAX);
			if (lower > upper)
				continue;
			div = divider ?: clamp_t(u32,
				DIV_ROUND_CLOSEST(on + off, ticks - 1), lower, upper);
			if (div < lower || div > upper)
				continue;

			diff_on = abs_diff(div * high, on);
			diff_off = abs_diff(div * low, off);
			/* Compare the larger relative phase error without division. */
			error = max((u64)diff_on * off, (u64)diff_off * on);
			if (error >= best_error)
				continue;
			best_error = error;
			blink->divider = div;
			blink->on = high;
			blink->off = low;
			blink->freq = freq;
			blink->duty = duty;
		}
	}

	return best_error == U64_MAX ? -EINVAL : 0;
}

static int ipq_led_blink_set(struct led_classdev *cdev,
			      unsigned long *delay_on, unsigned long *delay_off)
{
	struct ipq_led *led = container_of(cdev, struct ipq_led, cdev);
	struct ipq_ledc *ledc = led->ledc;
	struct ipq_ledc_blink timing;
	unsigned long on = *delay_on, off = *delay_off;
	u32 max_ticks = IPQ_LEDC_MAX_PHASE_TICKS;
	u32 max_delay;
	u8 config;
	bool retune;
	int blink, ret;

	guard(spinlock_irqsave)(&ledc->serial_lock);
	if (!on && !off)
		on = off = 250;

	/* Allow a phase to run 5% short. The matcher checks the exact tick bounds. */
	max_ticks += max_ticks / (IPQ_LEDC_PHASE_TOLERANCE_DIV - 1);
	max_delay = DIV_ROUND_UP_ULL((u64)max_ticks * MSEC_PER_SEC, ledc->rate);
	if (!on || !off || on > max_delay || off > max_delay) {
		ret = -EINVAL;
		goto fallback;
	}
	on = DIV_ROUND_CLOSEST_ULL((u64)on * ledc->rate, MSEC_PER_SEC);
	off = DIV_ROUND_CLOSEST_ULL((u64)off * ledc->rate, MSEC_PER_SEC);

	blink = led->blink;
	ret = ipq_ledc_blink_find(on, off, ledc->blink_divider, &timing);
	if (ret) {
		unsigned long others = ledc->blink_claimed;

		if (!ledc->blink_divider)
			goto fallback;
		ret = ipq_ledc_blink_find(on, off, 0, &timing);
		if (ret)
			goto fallback;
		/* Another owner pins CG10, but this request can run by itself. */
		if (blink >= 0)
			others &= ~BIT(blink);
		if (others) {
			ret = -EBUSY;
			goto fallback;
		}
	}
	retune = timing.divider != ledc->blink_divider;

	if (blink < 0) {
		blink = find_first_zero_bit(&ledc->blink_claimed, IPQ_LEDC_BLINKS);
		if (blink == IPQ_LEDC_BLINKS) {
			ret = -EBUSY;
			goto fallback;
		}
	}

	config = IPQ_LEDC_BLINK_ENABLE | FIELD_PREP(IPQ_LEDC_BLINK_FREQ, timing.freq) |
		 FIELD_PREP(IPQ_LEDC_BLINK_DUTY, timing.duty);
	__set_bit(blink, &ledc->blink_claimed);
	led->blink = blink;
	if (retune)
		ipq_ledc_set_blink_divider(ledc, timing.divider);
	ipq_ledc_blink_config(ledc, blink, config);
	ipq_ledc_connect_source(led, IPQ_LEDC_BLINK0 + blink);

	/* Round each phase separately, including for repeat requests. */
	*delay_on = DIV_ROUND_CLOSEST_ULL((u64)timing.on * timing.divider * MSEC_PER_SEC,
					ledc->rate);
	*delay_off = DIV_ROUND_CLOSEST_ULL((u64)timing.off * timing.divider * MSEC_PER_SEC,
					 ledc->rate);
	return 0;

fallback:
	/* Stop the old pattern before LED core starts its software timer. */
	ipq_ledc_output_set(led, false);
	return ret;
}

static void ipq_led_init_callbacks(struct ipq_led *led)
{
	led->cdev.max_brightness = 1;
	led->cdev.brightness_set = ipq_led_brightness_set;
	if (led->index < IPQ_LEDC_SOURCE_OUTPUTS)
		led->cdev.blink_set = ipq_led_blink_set;
}

static u32 ipq_ledc_route_pin(u32 select, u32 pin, u32 signal)
{
	u32 shift = pin * 2;

	return (select & ~(IPQ_LEDC_PIN_MASK << shift)) | (signal << shift);
}

static int ipq_ledc_configure(struct ipq_ledc *ledc,
			      const struct ipq_ledc_config *config, u32 *init)
{
	u64 period, interval, frame_ticks;
	u32 pin_select = IPQ_LEDC_PIN_SELECT;
	u32 mode = IPQ_LEDC_MODE_BURST;

	memset(init, 0, IPQ_LEDC_REGS * sizeof(*init));

	if (!config->clock_hz ||
	    config->data_pin >= config->num_pins || config->clock_pin >= config->num_pins ||
	    config->data_pin == config->clock_pin)
		return -EINVAL;
	if (config->strobe_enabled &&
	    (config->strobe_pin >= config->num_pins ||
	     config->strobe_pin == config->data_pin ||
	     config->strobe_pin == config->clock_pin ||
	     config->strobe_slot >= config->num_outputs))
		return -EINVAL;

	period = DIV_ROUND_CLOSEST_ULL(ledc->rate, config->clock_hz);
	if (period < 2 || period > IPQ_LEDC_CLK_PERIOD_MAX)
		return -ERANGE;
	frame_ticks = DIV_ROUND_CLOSEST_ULL((u64)ledc->rate * config->frame_us,
					  USEC_PER_SEC);
	interval = DIV_ROUND_CLOSEST_ULL(frame_ticks, IPQ_LEDC_INTERVAL_SCALE * period);
	if (interval > FIELD_MAX(IPQ_LEDC_INTERVAL) + 1)
		return -ERANGE;
	if (IPQ_LEDC_INTERVAL_SCALE * interval < config->num_outputs + IPQ_LEDC_BURST_OVERHEAD) {
		mode = IPQ_LEDC_MODE_CONTINUOUS;
		/* Continuous transfers ignore the frame interval counter. */
		interval = 1;
	}

	/* Leave unused serial pins at selector 3. */
	pin_select = ipq_ledc_route_pin(pin_select, config->data_pin, IPQ_LEDC_PIN_DATA);
	pin_select = ipq_ledc_route_pin(pin_select, config->clock_pin, IPQ_LEDC_PIN_CLOCK);
	if (config->strobe_enabled)
		pin_select = ipq_ledc_route_pin(pin_select, config->strobe_pin, IPQ_LEDC_PIN_STROBE);

	/* Start with no native paths, overrides or running blink generators. */
	init[0] = IPQ_LEDC_CLK_ENABLE | FIELD_PREP(IPQ_LEDC_MODE, mode) |
		  FIELD_PREP(IPQ_LEDC_CLK_PERIOD, period & FIELD_MAX(IPQ_LEDC_CLK_PERIOD)) |
		  FIELD_PREP(IPQ_LEDC_CLK_COMPARE, period / 2);
	init[7] = config->active_low;
	init[8] = FIELD_PREP(IPQ_LEDC_FRAME_LENGTH, config->num_outputs % IPQ_LEDC_OUTPUTS) |
		  FIELD_PREP(IPQ_LEDC_INTERVAL, interval & FIELD_MAX(IPQ_LEDC_INTERVAL));
	if (config->clock_inverted)
		init[8] |= IPQ_LEDC_CLK_INVERT;
	if (config->strobe_enabled) {
		init[8] |= FIELD_PREP(IPQ_LEDC_STROBE_SLOT, config->strobe_slot);
		if (config->strobe_inverted)
			init[8] |= IPQ_LEDC_STROBE_INVERT;
	}
	init[11] = pin_select;
	return 0;
}

static int ipq_ledc_parse_config(struct device *dev, struct ipq_ledc_config *config)
{
	struct device_node *np = dev->of_node;
	int ret;

	config->num_pins = (uintptr_t)device_get_match_data(dev);
	ret = of_property_read_u32(np, "qcom,serial-clock-pin", &config->clock_pin);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "qcom,serial-clock-hz", &config->clock_hz);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "qcom,serial-frame-interval-us", &config->frame_us);
	if (ret && ret != -EINVAL)
		return ret;
	ret = of_property_read_u32(np, "qcom,serial-shift-bits", &config->num_outputs);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "qcom,serial-data-pin", &config->data_pin);
	if (ret)
		return ret;
	config->clock_inverted = of_property_read_bool(np, "qcom,serial-clock-idle-high");

	ret = of_property_read_u32(np, "qcom,serial-strobe-pin", &config->strobe_pin);
	if (ret && ret != -EINVAL)
		return ret;
	config->strobe_enabled = !ret;
	config->strobe_inverted = of_property_read_bool(np, "qcom,serial-strobe-active-low");
	ret = of_property_read_u32(np, "qcom,serial-strobe-slot", &config->strobe_slot);
	if (config->strobe_enabled && ret)
		return ret;
	if (!config->strobe_enabled && (ret != -EINVAL || config->strobe_inverted))
		return -EINVAL;

	if (!config->num_outputs || config->num_outputs > IPQ_LEDC_OUTPUTS)
		return -EINVAL;

	return 0;
}

static void ipq_led_put_nodes(struct device *dev, void *res)
{
	struct ipq_led *led = res;

	of_node_put(led->node);
}

static int ipq_ledc_parse_leds(struct device *dev, struct ipq_ledc_config *config)
{
	unsigned long described = 0;
	int ret;

	/* Validate every LED before changing any controller or pad settings. */
	for_each_available_child_of_node_scoped(dev->of_node, child) {
		bool active_low = of_property_read_bool(child, "active-low");
		struct ipq_led *led;
		u32 index;

		ret = of_property_read_u32(child, "reg", &index);
		if (ret || index >= config->num_outputs ||
		    __test_and_set_bit(index, &described))
			return -EINVAL;
		if (active_low) {
			if (of_property_read_bool(child, "active-high"))
				return -EINVAL;
			config->active_low |= BIT(index);
		}

		led = devres_alloc(ipq_led_put_nodes, sizeof(*led), GFP_KERNEL);
		if (!led)
			return -ENOMEM;
		led->node = of_node_get(child);
		led->index = index;
		led->blink = -1;
		if (led_init_default_state_get(of_fwnode_handle(child)) == LEDS_DEFSTATE_ON)
			led->cdev.brightness = 1;
		devres_add(dev, led);
		config->leds[config->num_leds++] = led;
	}
	return 0;
}

static void ipq_ledc_disable(void *data)
{
	struct ipq_ledc *ledc = data;
	u32 val = readl(ledc->base + IPQ_LEDC_CG(0));

	writel(val & ~IPQ_LEDC_CLK_ENABLE, ledc->base + IPQ_LEDC_CG(0));
}

static void ipq_ledc_hw_init(struct ipq_ledc *ledc, const u32 *init)
{
	unsigned int i;

	/* CG7 maps software zero to each output's inactive electrical level. */
	writel(init[0] & ~IPQ_LEDC_CLK_ENABLE, ledc->base + IPQ_LEDC_CG(0));
	/* CG9 disables all generators. blink_set programs CG10 on demand. */
	for (i = 1; i <= 9; i++)
		writel(init[i], ledc->base + IPQ_LEDC_CG(i));
	writel(init[11], ledc->base + IPQ_LEDC_CG(11));
	/* Do not shift partially initialized source, polarity or timing values. */
	writel(init[0], ledc->base + IPQ_LEDC_CG(0));
}

static int ipq_ledc_register_leds(struct device *dev, void __iomem *base, u32 rate)
{
	struct ipq_ledc_config config = { };
	struct ipq_ledc *ledc;
	u32 init[IPQ_LEDC_REGS];
	int ret;

	ledc = devm_kzalloc(dev, sizeof(*ledc), GFP_KERNEL);
	if (!ledc)
		return -ENOMEM;

	ledc->base = base;
	ledc->rate = rate;
	ret = ipq_ledc_parse_config(dev, &config);
	if (ret)
		return dev_err_probe(dev, ret, "invalid LED configuration\n");
	ret = ipq_ledc_parse_leds(dev, &config);
	if (ret)
		return dev_err_probe(dev, ret, "cannot prepare LEDs\n");
	ret = ipq_ledc_configure(ledc, &config, init);
	if (ret)
		return dev_err_probe(dev, ret, "LED configuration out of range\n");

	spin_lock_init(&ledc->serial_lock);
	ipq_ledc_hw_init(ledc, init);
	ret = devm_add_action_or_reset(dev, ipq_ledc_disable, ledc);
	if (ret)
		return ret;

	for (unsigned int i = 0; i < config.num_leds; i++) {
		struct ipq_led *led = config.leds[i];
		struct led_init_data init_data = { .fwnode = of_fwnode_handle(led->node) };

		led->ledc = ledc;
		ret = devm_add_action_or_reset(dev, ipq_ledc_release, led);
		if (ret)
			return ret;

		ipq_led_init_callbacks(led);
		if (led->cdev.brightness) {
			guard(spinlock_irqsave)(&ledc->serial_lock);

			ipq_ledc_output_set(led, true);
		}
		ret = devm_led_classdev_register_ext(dev, &led->cdev, &init_data);
		if (ret)
			return ret;
	}

	return 0;
}

static int ipq_ledc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	void __iomem *base;
	unsigned long rate;
	struct clk *clk;
	int ret;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return PTR_ERR(clk);
	ret = devm_clk_rate_exclusive_get(dev, clk);
	if (ret)
		return ret;
	rate = clk_get_rate(clk);
	if (rate < MSEC_PER_SEC || rate > U32_MAX)
		return -EINVAL;

	return ipq_ledc_register_leds(dev, base, rate);
}

static struct platform_driver ipq_ledc_driver = {
	.probe = ipq_ledc_probe,
	.driver = {
		.name = "ipq-ledc",
		.of_match_table = ipq_ledc_of_match,
	},
};
module_platform_driver(ipq_ledc_driver);

MODULE_DESCRIPTION("Qualcomm IPQ4019/IPQ8074 LED controller");
MODULE_LICENSE("GPL");
