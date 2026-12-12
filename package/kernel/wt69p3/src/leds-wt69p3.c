// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Multicolor LED driver for the Weltrend WT69P3 System Management MCU.
 */

#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/led-class-multicolor.h>
#include <linux/leds.h>
#include <linux/minmax.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/property.h>

#include "wt69p3.h"

#define WT69P3_PWM_LIMIT		255
#define WT69P3_PWM_COUNT_SECTOR		5 /* 51 steps per ramp, <= pwm_limit */
#define WT69P3_PWM_STEPS		(WT69P3_PWM_LIMIT / WT69P3_PWM_COUNT_SECTOR)

struct wt69p3_led {
	struct wt69p3 *mcu;
	struct mutex lock;
	struct led_classdev_mc mc_cdev;
	struct mc_subled subleds[WT69P3_LED_MAX];
};

static inline struct wt69p3_led *to_wt69p3_led(struct led_classdev *cdev)
{
	return container_of(lcdev_to_mccdev(cdev), struct wt69p3_led, mc_cdev);
}

static unsigned int wt69p3_led_active_channel(struct wt69p3_led *led)
{
	unsigned int active = WT69P3_LED_BLUE;
	int i;

	for (i = 0; i < led->mc_cdev.num_colors; i++) {
		if (!led->subleds[i].intensity)
			continue;

		switch (led->subleds[i].channel) {
		case WT69P3_LED_RED:
			return WT69P3_LED_RED;
		case WT69P3_LED_YELLOW:
			active = WT69P3_LED_YELLOW;
			break;
		case WT69P3_LED_BLUE:
			if (active != WT69P3_LED_YELLOW)
				active = WT69P3_LED_BLUE;
			break;
		}
	}

	return active;
}

static int wt69p3_led_write_mode(struct wt69p3_led *led, u8 mode)
{
	u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(WT69P3_CMD_PWR_LED, 0x00,
					    0x00, 0x00, 0x01);
	unsigned int color;

	guard(mutex)(&led->lock);

	color = wt69p3_led_active_channel(led);
	cmd[3] = (mode << 4) | BIT(color);

	return wt69p3_write_cmd(led->mcu, cmd, sizeof(cmd));
}

static int wt69p3_led_set(struct led_classdev *led_cdev,
			  enum led_brightness brightness)
{
	struct wt69p3_led *led = to_wt69p3_led(led_cdev);

	led_mc_calc_color_components(&led->mc_cdev, brightness);

	return wt69p3_led_write_mode(led, brightness ?
			WT69P3_LED_MODE_ON : WT69P3_LED_MODE_OFF);
}

/*
 * The MCU blink mode uses a fixed 500 ms on / 500 ms off period; return
 * -EINVAL for other rates so the LED core falls back to software blinking.
 */
static int wt69p3_led_blink_set(struct led_classdev *led_cdev,
				unsigned long *delay_on,
				unsigned long *delay_off)
{
	struct wt69p3_led *led = to_wt69p3_led(led_cdev);

	if (*delay_on == 0 && *delay_off == 0) {
		*delay_on = 500;
		*delay_off = 500;
	}

	if (*delay_on == 500 && *delay_off == 500)
		return wt69p3_led_write_mode(led, WT69P3_LED_MODE_BLINK);

	return -EINVAL;
}

static int wt69p3_led_pattern_set(struct led_classdev *led_cdev,
				  struct led_pattern *pattern, u32 len,
				  int repeat)
{
	struct wt69p3_led *led = to_wt69p3_led(led_cdev);
	u32 half_period_ms;
	u8 delay_10ms;
	bool is_blue;
	int ret;

	/*
	 * Accept only continuous symmetric breathing ramps:
	 *   "0 <t> 1 <t>" (len == 2) or "0 <t> 1 <t> 0 0" (len == 3)
	 *
	 * Mode 0x04 ignores the color mask in the MCU firmware and only
	 * drives the PWM engine wired to the blue channel; yellow and red
	 * are GPIO-only, so return -EINVAL to let ledtrig-pattern emulate
	 * them in software.
	 */
	if (repeat != -1 || (len != 2 && len != 3))
		return -EINVAL;

	if (pattern[0].brightness != LED_OFF ||
	    pattern[1].brightness != led_cdev->max_brightness ||
	    pattern[0].delta_t == 0 ||
	    pattern[0].delta_t != pattern[1].delta_t)
		return -EINVAL;

	if (len == 3 && (pattern[2].brightness != LED_OFF ||
			 pattern[2].delta_t != 0))
		return -EINVAL;

	scoped_guard(mutex, &led->lock) {
		is_blue = wt69p3_led_active_channel(led) == WT69P3_LED_BLUE;
	}
	if (!is_blue)
		return -EINVAL;

	/*
	 * Program 51 ramp steps (255 / 5) via 0x27 before enabling mode 0x04;
	 * the MCU firmware also inserts a fixed 1000 ms peak hold (100 * 10 ms).
	 */
	half_period_ms = pattern[0].delta_t;
	delay_10ms = clamp_t(u32,
			     DIV_ROUND_CLOSEST(half_period_ms,
					       WT69P3_PWM_STEPS * 10),
			     1, 255);
	const u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(
		WT69P3_CMD_PWM_SPEED, 0x00,
		WT69P3_PWM_LIMIT, WT69P3_PWM_COUNT_SECTOR, delay_10ms);

	ret = wt69p3_write_cmd(led->mcu, cmd, sizeof(cmd));
	if (ret)
		return ret;

	return wt69p3_led_write_mode(led, WT69P3_LED_MODE_BREATH);
}

static int wt69p3_led_pattern_clear(struct led_classdev *led_cdev)
{
	struct wt69p3_led *led = to_wt69p3_led(led_cdev);

	return wt69p3_led_write_mode(led, WT69P3_LED_MODE_OFF);
}

static int wt69p3_leds_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct wt69p3 *mcu = dev_get_drvdata(dev->parent);
	int ret;

	if (!mcu)
		return -ENODEV;

	device_for_each_child_node_scoped(dev, child) {
		struct led_init_data init_data = { .fwnode = child };
		enum led_default_state state = led_init_default_state_get(child);
		struct led_classdev *cdev;
		struct wt69p3_led *led;
		int num_colors = 0;

		led = devm_kzalloc(dev, sizeof(*led), GFP_KERNEL);
		if (!led)
			return -ENOMEM;

		led->mcu = mcu;
		ret = devm_mutex_init(dev, &led->lock);
		if (ret)
			return ret;

		fwnode_for_each_child_node_scoped(child, sub) {
			u32 reg, color;

			if (num_colors >= WT69P3_LED_MAX)
				break;

			if (fwnode_property_read_u32(sub, "reg", &reg) ||
			    reg >= WT69P3_LED_MAX)
				continue;

			if (fwnode_property_read_u32(sub, "color", &color))
				continue;

			led->subleds[num_colors].color_index = color;
			led->subleds[num_colors].channel = reg;
			/* MCU powers up with the blue channel active by default */
			led->subleds[num_colors].intensity =
				(color == LED_COLOR_ID_BLUE) ? 1 : 0;
			num_colors++;
		}

		if (!num_colors)
			continue;

		led->mc_cdev.num_colors = num_colors;
		led->mc_cdev.subled_info = led->subleds;

		cdev = &led->mc_cdev.led_cdev;
		cdev->max_brightness = 1;
		cdev->brightness_set_blocking = wt69p3_led_set;
		cdev->blink_set = wt69p3_led_blink_set;
		cdev->pattern_set = wt69p3_led_pattern_set;
		cdev->pattern_clear = wt69p3_led_pattern_clear;

		switch (state) {
		case LEDS_DEFSTATE_ON:
		case LEDS_DEFSTATE_KEEP:
			cdev->brightness = 1;
			break;
		case LEDS_DEFSTATE_OFF:
		default:
			cdev->brightness = LED_OFF;
			break;
		}

		ret = devm_led_classdev_multicolor_register_ext(dev,
								&led->mc_cdev,
								&init_data);
		if (ret)
			return ret;

		if (state != LEDS_DEFSTATE_KEEP)
			wt69p3_led_set(cdev, cdev->brightness);
	}

	return 0;
}

static const struct of_device_id wt69p3_leds_of_match[] = {
	{ .compatible = "weltrend,wt69p3-leds" },
	{ .compatible = "weltrend,wt6703f-leds" },
	{ }
};
MODULE_DEVICE_TABLE(of, wt69p3_leds_of_match);

static struct platform_driver wt69p3_leds_driver = {
	.probe = wt69p3_leds_probe,
	.driver = {
		.name = "wt69p3-leds",
		.of_match_table = wt69p3_leds_of_match,
	},
};
module_platform_driver(wt69p3_leds_driver);

MODULE_ALIAS("platform:wt69p3-leds");
MODULE_AUTHOR("Lutz Müller <github@topfrose.de>");
MODULE_DESCRIPTION("Weltrend WT69P3 multicolor LED driver");
MODULE_LICENSE("GPL");
