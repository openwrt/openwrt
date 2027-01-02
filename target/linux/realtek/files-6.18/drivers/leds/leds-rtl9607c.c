// SPDX-License-Identifier: GPL-2.0-only
/*
 * Realtek RTL9607C hardware LED controller (parallel LED 0..17)
 *
 * The LED controller sits in the switch register block (parent syscon node).
 * Each LED output has a 2-bit force value field in LED_FORCE_VALUE_CFG; the
 * force mode is selected with DATA_LED_CFG[n].CPU_FORCE_MOD and the output is
 * enabled with LED_EN[n] (engine) + IO_LED_EN[n] (pin mux).
 *
 * Register layout comes from the vendor switch SDK (dal_rtl9607c_led.c).
 */

#include <linux/device.h>
#include <linux/leds.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#define RTL9607C_LED_NUM		18

#define RTL9607C_LED_LED_REG		0x1e000
#define   RTL9607C_LED_SEL_MASK		BIT(0)	/* 0: parallel, 1: serial */

#define RTL9607C_DATA_LED_CFG_REG(n)	(0x1e004 + 4 * (n))
#define   RTL9607C_LED_CFG_MASK		GENMASK(20, 16)
#define   RTL9607C_LED_CFG_PON		0x1b
#define   RTL9607C_LED_CPU_FORCE_MOD	BIT(14)

#define RTL9607C_LED_FORCE_VALUE_REG	0x1e054
#define   RTL9607C_LED_FORCE_MASK(n)	(3u << (2 * (n)))
#define   RTL9607C_LED_FORCE_OFF	0
#define   RTL9607C_LED_FORCE_ON		1

#define RTL9607C_LED_EN_REG		0x1e068
#define RTL9607C_IO_LED_EN_REG		0x23010

/* UTP 端口 LED：10/100/500/1000 速率(bit 9-12) + 速率活动(bit 3-6)，取自原厂 board_01_led_init */
#define RTL9607C_LED_CFG_UTP0		1
#define RTL9607C_UTP_LED_EVENTS		0x1e78

struct rtl9607c_led {
	struct led_classdev cdev;
	struct regmap *map;
	unsigned int index;
};

static int rtl9607c_led_force_set(struct rtl9607c_led *led, bool on)
{
	u32 shift = 2 * led->index;
	u32 val = (on ? RTL9607C_LED_FORCE_ON : RTL9607C_LED_FORCE_OFF) << shift;

	return regmap_update_bits(led->map, RTL9607C_LED_FORCE_VALUE_REG,
				  RTL9607C_LED_FORCE_MASK(led->index), val);
}

static int rtl9607c_led_brightness_set(struct led_classdev *cdev,
				       enum led_brightness value)
{
	struct rtl9607c_led *led = container_of(cdev, struct rtl9607c_led, cdev);

	return rtl9607c_led_force_set(led, value != LED_OFF);
}

static int rtl9607c_led_init_hw(struct rtl9607c_led *led)
{
	struct regmap *map = led->map;
	unsigned int idx = led->index;
	int ret;

	/* PON LED type + CPU force mode: LED value controlled by force register */
	ret = regmap_update_bits(map, RTL9607C_DATA_LED_CFG_REG(idx),
				 RTL9607C_LED_CFG_MASK,
				 RTL9607C_LED_CFG_PON << 16);
	if (ret)
		return ret;

	ret = regmap_set_bits(map, RTL9607C_DATA_LED_CFG_REG(idx),
			      RTL9607C_LED_CPU_FORCE_MOD);
	if (ret)
		return ret;

	/* engine enable + pin mux to LED function (same as vendor DAL) */
	ret = regmap_set_bits(map, RTL9607C_LED_EN_REG, BIT(idx));
	if (ret)
		return ret;

	ret = regmap_set_bits(map, RTL9607C_IO_LED_EN_REG, BIT(idx));
	if (ret)
		return ret;

	/* start with LED off, LED core / trigger applies the real state */
	return rtl9607c_led_force_set(led, false);
}

/* 可选的 LAN 口 UTP0..UTP4 端口灯配置：property 给出 5 个 LED 序号 */
static int rtl9607c_led_init_utp(struct device *dev, struct regmap *map)
{
	u32 leds[5];
	int i, ret;

	ret = of_property_count_u32_elems(dev->of_node, "realtek,utp-leds");
	if (ret <= 0)
		return 0;
	if (ret != ARRAY_SIZE(leds)) {
		dev_err(dev, "realtek,utp-leds needs %zu entries\n", ARRAY_SIZE(leds));
		return -EINVAL;
	}
	ret = of_property_read_u32_array(dev->of_node, "realtek,utp-leds",
					 leds, ARRAY_SIZE(leds));
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(leds); i++) {
		unsigned int idx = leds[i];

		if (idx >= RTL9607C_LED_NUM) {
			dev_err(dev, "invalid UTP LED index %u\n", idx);
			return -EINVAL;
		}

		ret = regmap_write(map, RTL9607C_DATA_LED_CFG_REG(idx),
				   ((RTL9607C_LED_CFG_UTP0 + i) << 16) |
				   RTL9607C_UTP_LED_EVENTS);
		if (ret)
			return ret;

		ret = regmap_set_bits(map, RTL9607C_LED_EN_REG, BIT(idx));
		if (ret)
			return ret;

		ret = regmap_set_bits(map, RTL9607C_IO_LED_EN_REG, BIT(idx));
		if (ret)
			return ret;
	}

	return 0;
}

static int rtl9607c_led_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *child;
	struct regmap *map;
	int ret;

	map = syscon_node_to_regmap(dev->parent->of_node);
	if (IS_ERR(map))
		return dev_err_probe(dev, PTR_ERR(map), "failed to get switch regmap\n");

	/* this driver only supports the parallel LED mode */
	ret = regmap_clear_bits(map, RTL9607C_LED_LED_REG, RTL9607C_LED_SEL_MASK);
	if (ret)
		return dev_err_probe(dev, ret, "failed to select parallel LED mode\n");

	ret = rtl9607c_led_init_utp(dev, map);
	if (ret)
		return dev_err_probe(dev, ret, "failed to init UTP LEDs\n");

	for_each_child_of_node(dev->of_node, child) {
		struct led_init_data init_data = {};
		struct rtl9607c_led *led;
		u32 idx;

		ret = of_property_read_u32(child, "reg", &idx);
		if (ret || idx >= RTL9607C_LED_NUM) {
			dev_err(dev, "invalid LED reg in %pOF\n", child);
			of_node_put(child);
			return -EINVAL;
		}

		led = devm_kzalloc(dev, sizeof(*led), GFP_KERNEL);
		if (!led) {
			of_node_put(child);
			return -ENOMEM;
		}
		led->map = map;
		led->index = idx;

		ret = rtl9607c_led_init_hw(led);
		if (ret) {
			dev_err(dev, "failed to init LED %u: %d\n", idx, ret);
			of_node_put(child);
			return ret;
		}

		led->cdev.max_brightness = 1;
		led->cdev.brightness_set_blocking = rtl9607c_led_brightness_set;
		led->cdev.flags = LED_CORE_SUSPENDRESUME;

		init_data.fwnode = &child->fwnode;
		init_data.devicename = "znhe602a";
		init_data.devname_mandatory = true;
		ret = devm_led_classdev_register_ext(dev, &led->cdev, &init_data);
		if (ret) {
			dev_err(dev, "failed to register LED %u: %d\n", idx, ret);
			of_node_put(child);
			return ret;
		}
	}

	return 0;
}

static const struct of_device_id rtl9607c_led_of_match[] = {
	{ .compatible = "realtek,rtl9607c-led" },
	{},
};
MODULE_DEVICE_TABLE(of, rtl9607c_led_of_match);

static struct platform_driver rtl9607c_led_driver = {
	.probe = rtl9607c_led_probe,
	.driver = {
		.name = "rtl9607c-led",
		.of_match_table = rtl9607c_led_of_match,
	},
};
module_platform_driver(rtl9607c_led_driver);

MODULE_AUTHOR("Steve");
MODULE_DESCRIPTION("Realtek RTL9607C hardware LED controller driver");
MODULE_LICENSE("GPL");
