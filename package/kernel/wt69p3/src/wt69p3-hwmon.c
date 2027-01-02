// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Hardware monitoring driver for the Weltrend WT69P3 System Management MCU.
 */

#include <linux/array_size.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/unaligned.h>

#include "wt69p3.h"

struct wt69p3_hwmon {
	struct wt69p3 *mcu;
	bool has_fan;
	u8 pwm;
};

/* NTC thermistor ADC-to-Celsius lookup table (indices 0..186 -> 116..0 °C) */
static const u8 wt69p3_temp_table[] = {
	0x74, 0x73, 0x72, 0x71, 0x70, 0x6f, 0x6e, 0x6d,
	0x6c, 0x6b, 0x6a, 0x69, 0x68, 0x67, 0x66, 0x65,
	0x64, 0x63, 0x62, 0x61, 0x60, 0x5f, 0x5e, 0x5d,
	0x5c, 0x5b, 0x5a, 0x59, 0x58, 0x57, 0x56, 0x55,
	0x54, 0x53, 0x52, 0x51, 0x50, 0x4f, 0x4e, 0x4d,
	0x4c, 0x4b, 0x4a, 0x49, 0x48, 0x47, 0x46, 0x45,
	0x44, 0x43, 0x42, 0x41, 0x41, 0x40, 0x3f, 0x3e,
	0x3e, 0x3d, 0x3d, 0x3c, 0x3b, 0x3a, 0x3a, 0x39,
	0x38, 0x38, 0x37, 0x36, 0x36, 0x35, 0x34, 0x34,
	0x33, 0x33, 0x32, 0x31, 0x31, 0x30, 0x30, 0x2f,
	0x2f, 0x2e, 0x2e, 0x2d, 0x2c, 0x2c, 0x2b, 0x2b,
	0x2a, 0x2a, 0x29, 0x29, 0x28, 0x28, 0x27, 0x27,
	0x27, 0x26, 0x26, 0x25, 0x25, 0x24, 0x24, 0x23,
	0x23, 0x22, 0x22, 0x21, 0x21, 0x21, 0x20, 0x20,
	0x1f, 0x1f, 0x1e, 0x1e, 0x1e, 0x1d, 0x1d, 0x1c,
	0x1c, 0x1b, 0x1b, 0x1b, 0x1b, 0x1a, 0x19, 0x19,
	0x19, 0x18, 0x18, 0x17, 0x17, 0x16, 0x16, 0x16,
	0x15, 0x15, 0x14, 0x14, 0x14, 0x13, 0x13, 0x12,
	0x12, 0x12, 0x11, 0x11, 0x10, 0x10, 0x10, 0x0f,
	0x0f, 0x0e, 0x0e, 0x0e, 0x0d, 0x0d, 0x0c, 0x0c,
	0x0c, 0x0b, 0x0b, 0x0a, 0x0a, 0x09, 0x09, 0x09,
	0x08, 0x08, 0x07, 0x07, 0x07, 0x06, 0x06, 0x05,
	0x05, 0x04, 0x04, 0x04, 0x03, 0x03, 0x02, 0x02,
	0x01, 0x01, 0x00,
};

static int wt69p3_read_temp(struct wt69p3 *mcu, long *val)
{
	static const u8 temp_cmd[WT69P3_CMD_LEN] = WT69P3_CMD(
			WT69P3_GRP_SYS, WT69P3_SYS_TEMP, 0x00, 0x00, 0x00);
	u8 reply[WT69P3_CMD_LEN];
	int ret;

	ret = wt69p3_query_cmd(mcu, temp_cmd, sizeof(temp_cmd),
			       reply, sizeof(reply));
	if (ret < WT69P3_CMD_LEN)
		return ret < 0 ? ret : -EIO;

	if (reply[0] != WT69P3_FRAME_START ||
	    reply[1] != WT69P3_GRP_SYS ||
	    reply[2] != WT69P3_SYS_TEMP ||
	    reply[3] != 0x00 ||
	    reply[5] == 0 ||
	    reply[5] >= ARRAY_SIZE(wt69p3_temp_table) ||
	    reply[6] != WT69P3_FRAME_END)
		return -EIO;

	*val = (long)wt69p3_temp_table[reply[5]] * 1000;

	return 0;
}

static int wt69p3_read_rpm(struct wt69p3 *mcu, long *val)
{
	static const u8 fan_cmd[WT69P3_CMD_LEN] = WT69P3_CMD(
			WT69P3_GRP_FAN, WT69P3_FAN_GET_TACH, 0x00, 0x00, 0x00);
	u8 reply[WT69P3_CMD_LEN];
	int raw;
	int ret;

	ret = wt69p3_query_cmd(mcu, fan_cmd, sizeof(fan_cmd),
			       reply, sizeof(reply));
	if (ret < WT69P3_CMD_LEN)
		return ret < 0 ? ret : -EIO;

	if (reply[0] != WT69P3_FRAME_START ||
	    reply[1] != WT69P3_GRP_FAN ||
	    reply[2] != WT69P3_FAN_GET_TACH ||
	    reply[6] != WT69P3_FRAME_END)
		return -EIO;

	raw = get_unaligned_be16(&reply[4]);
	*val = raw ? 300000L / raw : 0;

	return 0;
}

static int wt69p3_set_pwm(struct wt69p3_hwmon *priv, u8 pwm)
{
	const u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(
			WT69P3_GRP_FAN, WT69P3_FAN_SET_PWM, pwm, 0x00, 0x00);
	int ret;

	ret = wt69p3_write_cmd(priv->mcu, cmd, sizeof(cmd));
	if (!ret)
		priv->pwm = pwm;

	return ret;
}

static umode_t wt69p3_hwmon_is_visible(const void *drvdata,
				       enum hwmon_sensor_types type,
				       u32 attr, int channel)
{
	const struct wt69p3_hwmon *priv = drvdata;

	switch (type) {
	case hwmon_temp:
		return 0444;
	case hwmon_fan:
		return priv->has_fan ? 0444 : 0;
	case hwmon_pwm:
		return priv->has_fan ? 0644 : 0;
	default:
		return 0;
	}
}

static int wt69p3_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			     u32 attr, int channel, long *val)
{
	struct wt69p3_hwmon *priv = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_temp:
		if (attr != hwmon_temp_input)
			return -EOPNOTSUPP;
		return wt69p3_read_temp(priv->mcu, val);
	case hwmon_fan:
		if (!priv->has_fan || attr != hwmon_fan_input)
			return -EOPNOTSUPP;
		return wt69p3_read_rpm(priv->mcu, val);
	case hwmon_pwm:
		if (!priv->has_fan || attr != hwmon_pwm_input)
			return -EOPNOTSUPP;
		*val = priv->pwm;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int wt69p3_hwmon_write(struct device *dev, enum hwmon_sensor_types type,
			      u32 attr, int channel, long val)
{
	struct wt69p3_hwmon *priv = dev_get_drvdata(dev);

	if (!priv->has_fan || type != hwmon_pwm || attr != hwmon_pwm_input ||
	    val < 0 || val > 255)
		return -EOPNOTSUPP;

	return wt69p3_set_pwm(priv, val);
}

static int wt69p3_hwmon_read_string(struct device *dev,
				    enum hwmon_sensor_types type,
				    u32 attr, int channel, const char **str)
{
	if (type == hwmon_temp && attr == hwmon_temp_label && channel == 0) {
		*str = "Chassis";
		return 0;
	}

	return -EOPNOTSUPP;
}

static const struct hwmon_channel_info * const wt69p3_hwmon_info[] = {
	HWMON_CHANNEL_INFO(chip, HWMON_C_REGISTER_TZ),
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_LABEL),
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT),
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT),
	NULL
};

static const struct hwmon_ops wt69p3_hwmon_ops = {
	.is_visible = wt69p3_hwmon_is_visible,
	.read = wt69p3_hwmon_read,
	.write = wt69p3_hwmon_write,
	.read_string = wt69p3_hwmon_read_string,
};

static const struct hwmon_chip_info wt69p3_chip_info = {
	.ops = &wt69p3_hwmon_ops,
	.info = wt69p3_hwmon_info,
};

static int wt69p3_hwmon_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct wt69p3 *mcu = dev_get_drvdata(pdev->dev.parent);
	struct wt69p3_hwmon *priv;
	struct device *hwmon_dev;

	if (!mcu)
		return -ENODEV;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->mcu = mcu;
	priv->has_fan = (bool)device_get_match_data(dev);

	hwmon_dev = devm_hwmon_device_register_with_info(dev, "wt69p3",
							 priv, &wt69p3_chip_info,
							 NULL);
	return PTR_ERR_OR_ZERO(hwmon_dev);
}

static const struct of_device_id wt69p3_hwmon_of_match[] = {
	{ .compatible = "weltrend,wt69p3-hwmon", .data = (void *)false },
	{ .compatible = "weltrend,wt6703f-hwmon", .data = (void *)true },
	{ }
};
MODULE_DEVICE_TABLE(of, wt69p3_hwmon_of_match);

static struct platform_driver wt69p3_hwmon_driver = {
	.probe = wt69p3_hwmon_probe,
	.driver = {
		.name = "wt69p3-hwmon",
		.of_match_table = wt69p3_hwmon_of_match,
	},
};
module_platform_driver(wt69p3_hwmon_driver);

MODULE_ALIAS("platform:wt69p3-hwmon");
MODULE_AUTHOR("Lutz Müller <github@topfrose.de>");
MODULE_DESCRIPTION("Weltrend WT69P3 / WT6703F hardware monitoring driver");
MODULE_LICENSE("GPL");
