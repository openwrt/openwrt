// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Real-time clock driver for the Weltrend WT69P3 System Management MCU.
 */

#include <linux/array_size.h>
#include <linux/bcd.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/rtc.h>

#include "wt69p3.h"

struct wt69p3_rtc {
	struct wt69p3 *mcu;
	struct rtc_device *rtc;
	struct notifier_block nb;
};

static int wt69p3_rtc_notify(struct notifier_block *nb,
			     unsigned long event, void *data)
{
	struct wt69p3_rtc *priv = container_of(nb, struct wt69p3_rtc, nb);

	if (event == WT69P3_EVT_RTC_ALARM) {
		rtc_update_irq(priv->rtc, 1, RTC_AF | RTC_IRQF);
		return NOTIFY_OK;
	}

	return NOTIFY_DONE;
}

static void wt69p3_rtc_unregister_notifier(void *data)
{
	struct wt69p3_rtc *priv = data;

	wt69p3_unregister_notifier(priv->mcu, &priv->nb);
}

static int wt69p3_rtc_read_time(struct device *dev, struct rtc_time *tm)
{
	struct wt69p3_rtc *priv = dev_get_drvdata(dev);
	static const u8 rtc_read_cmd[WT69P3_CMD_LEN] = WT69P3_CMD(
			WT69P3_GRP_RTC, WT69P3_RTC_READ,
			WT69P3_RTC_DIR_READ, 0x01, 0x00);
	u8 reply[WT69P3_RTC_READ_REPLY_LEN];
	int ret;

	ret = wt69p3_query_cmd(priv->mcu, rtc_read_cmd, sizeof(rtc_read_cmd),
			       reply, sizeof(reply));
	if (ret < WT69P3_RTC_READ_REPLY_LEN)
		return ret < 0 ? ret : -EIO;

	if (reply[0] != WT69P3_FRAME_START ||
	    reply[1] != WT69P3_GRP_RTC ||
	    reply[2] != WT69P3_RTC_READ ||
	    reply[3] != WT69P3_RTC_DIR_READ ||
	    reply[4] != 0x01 ||
	    reply[WT69P3_RTC_READ_REPLY_LEN - 1] != WT69P3_FRAME_END)
		return -EIO;

	tm->tm_sec  = bcd2bin(reply[5]);
	tm->tm_min  = bcd2bin(reply[6]);
	tm->tm_hour = bcd2bin(reply[7]);
	tm->tm_wday = bcd2bin(reply[8]) % 7;
	tm->tm_mday = bcd2bin(reply[9]);
	tm->tm_mon  = bcd2bin(reply[10]) - 1;
	tm->tm_year = bcd2bin(reply[11]) + 100;

	return rtc_valid_tm(tm);
}

static int wt69p3_rtc_read_alarm(struct device *dev, struct rtc_wkalrm *alrm)
{
	struct wt69p3_rtc *priv = dev_get_drvdata(dev);
	struct wt69p3_reg_val fields[] = {
		{ .reg = WT69P3_RTC_ALARM_SEC },
		{ .reg = WT69P3_RTC_ALARM_MIN },
		{ .reg = WT69P3_RTC_ALARM_HOUR },
		{ .reg = WT69P3_RTC_ALARM_MDAY },
		{ .reg = WT69P3_RTC_ALARM_MON },
		{ .reg = WT69P3_RTC_ALARM_FLAG },
	};
	struct rtc_time now;
	int ret;

	ret = wt69p3_rtc_read_time(dev, &now);
	if (ret)
		return ret;

	ret = wt69p3_rtc_read_regs(priv->mcu, fields, ARRAY_SIZE(fields));
	if (ret)
		return ret;

	alrm->time.tm_sec  = bcd2bin(fields[0].val);
	alrm->time.tm_min  = bcd2bin(fields[1].val);
	alrm->time.tm_hour = bcd2bin(fields[2].val);
	alrm->time.tm_mday = bcd2bin(fields[3].val);
	alrm->time.tm_mon  = bcd2bin(fields[4].val) - 1;
	alrm->time.tm_year = now.tm_year;
	if (rtc_tm_to_time64(&alrm->time) < rtc_tm_to_time64(&now))
		alrm->time.tm_year++;
	alrm->enabled = !!(fields[5].val & 0x01);
	alrm->pending = 0;

	return rtc_valid_tm(&alrm->time);
}

static int wt69p3_rtc_set_alarm(struct device *dev, struct rtc_wkalrm *alrm)
{
	struct wt69p3_rtc *priv = dev_get_drvdata(dev);
	const struct wt69p3_reg_val fields[] = {
		{ WT69P3_RTC_ALARM_SEC,  bin2bcd(alrm->time.tm_sec) },
		{ WT69P3_RTC_ALARM_MIN,  bin2bcd(alrm->time.tm_min) },
		{ WT69P3_RTC_ALARM_HOUR, bin2bcd(alrm->time.tm_hour) },
		{ WT69P3_RTC_ALARM_MDAY, bin2bcd(alrm->time.tm_mday) },
		{ WT69P3_RTC_ALARM_MON,  bin2bcd(alrm->time.tm_mon + 1) },
		{ WT69P3_RTC_ALARM_EN,   alrm->enabled ? 0x01 : 0x00 },
	};

	return wt69p3_rtc_write_regs(priv->mcu, fields, ARRAY_SIZE(fields));
}

static int wt69p3_rtc_set_time(struct device *dev, struct rtc_time *tm)
{
	struct wt69p3_rtc *priv = dev_get_drvdata(dev);
	const struct wt69p3_reg_val fields[] = {
		{ WT69P3_RTC_YEAR,  bin2bcd(tm->tm_year - 100) },
		{ WT69P3_RTC_MON,   bin2bcd(tm->tm_mon + 1) },
		{ WT69P3_RTC_MDAY,  bin2bcd(tm->tm_mday) },
		{ WT69P3_RTC_WDAY,  bin2bcd(tm->tm_wday) },
		{ WT69P3_RTC_HOUR,  bin2bcd(tm->tm_hour) },
		{ WT69P3_RTC_MIN,   bin2bcd(tm->tm_min) },
		{ WT69P3_RTC_SEC,   bin2bcd(tm->tm_sec) },
		{ WT69P3_RTC_THSEC, 0x00 },
	};
	struct rtc_wkalrm alrm;
	bool restore_alarm;
	int ret;

	if (tm->tm_year < 100 || tm->tm_year > 199)
		return -EINVAL;

	restore_alarm = !wt69p3_rtc_read_alarm(dev, &alrm) && alrm.enabled;

	ret = wt69p3_rtc_write_regs(priv->mcu, fields, ARRAY_SIZE(fields));
	if (ret)
		return ret;

	if (restore_alarm)
		return wt69p3_rtc_set_alarm(dev, &alrm);

	return 0;
}

static int wt69p3_rtc_alarm_irq_enable(struct device *dev, unsigned int enabled)
{
	struct wt69p3_rtc *priv = dev_get_drvdata(dev);
	u8 cmd[WT69P3_CMD_LEN] = WT69P3_CMD(WT69P3_GRP_RTC, WT69P3_RTC_ALARM_EN,
			WT69P3_RTC_DIR_WRITE, 0x01, enabled ? 0x01 : 0x00);

	return wt69p3_write_cmd(priv->mcu, cmd, sizeof(cmd));
}

static const struct rtc_class_ops wt69p3_rtc_ops = {
	.read_time        = wt69p3_rtc_read_time,
	.set_time         = wt69p3_rtc_set_time,
	.read_alarm       = wt69p3_rtc_read_alarm,
	.set_alarm        = wt69p3_rtc_set_alarm,
	.alarm_irq_enable = wt69p3_rtc_alarm_irq_enable,
};

static int wt69p3_rtc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct wt69p3 *mcu = dev_get_drvdata(dev->parent);
	struct wt69p3_rtc *priv;
	int ret;

	if (!mcu)
		return -ENODEV;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->mcu = mcu;
	platform_set_drvdata(pdev, priv);

	priv->rtc = devm_rtc_allocate_device(dev);
	if (IS_ERR(priv->rtc))
		return PTR_ERR(priv->rtc);

	priv->rtc->ops = &wt69p3_rtc_ops;
	set_bit(RTC_FEATURE_ALARM, priv->rtc->features);
	priv->rtc->range_min = RTC_TIMESTAMP_BEGIN_2000;
	priv->rtc->range_max = RTC_TIMESTAMP_END_2099;

	if (of_property_read_bool(dev->of_node, "wakeup-source")) {
		ret = devm_device_init_wakeup(dev);
		if (ret)
			return ret;
	}

	ret = devm_rtc_register_device(priv->rtc);
	if (ret)
		return ret;

	priv->nb.notifier_call = wt69p3_rtc_notify;
	ret = wt69p3_register_notifier(mcu, &priv->nb);
	if (ret)
		return ret;

	return devm_add_action_or_reset(dev, wt69p3_rtc_unregister_notifier,
					  priv);
}

static const struct of_device_id wt69p3_rtc_of_match[] = {
	{ .compatible = "weltrend,wt69p3-rtc" },
	{ }
};
MODULE_DEVICE_TABLE(of, wt69p3_rtc_of_match);

static struct platform_driver wt69p3_rtc_driver = {
	.probe = wt69p3_rtc_probe,
	.driver = {
		.name = "wt69p3-rtc",
		.of_match_table = wt69p3_rtc_of_match,
	},
};
module_platform_driver(wt69p3_rtc_driver);

MODULE_ALIAS("platform:wt69p3-rtc");
MODULE_AUTHOR("Lutz Müller <github@topfrose.de>");
MODULE_DESCRIPTION("Weltrend WT69P3 RTC driver");
MODULE_LICENSE("GPL");
