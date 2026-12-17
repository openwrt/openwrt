// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/platform_device.h>
#include <linux/rtc.h>
#include <linux/bcd.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/timekeeping.h>

#define DRV_NAME	"cs75xx-rtc"

#define G2_RTC_RTCCON		0x00
#define G2_RTC_RTCCON_STARTB	BIT(0)
#define G2_RTC_RTCCON_RTCEN	BIT(1)
#define G2_RTC_RTCCON_CLKRST	BIT(2)
#define G2_RTC_RTCCON_OSCEN	BIT(3)

#define G2_RTC_RTCSEC		0x24
#define G2_RTC_RTCMIN		0x28
#define G2_RTC_RTCHOUR		0x2c
#define G2_RTC_RTCDATE		0x30
#define G2_RTC_RTCDAY		0x34
#define G2_RTC_RTCMON		0x38
#define G2_RTC_RTCYEAR		0x3c
struct g2_rtc {
	void __iomem		*base;
	struct rtc_device	*rtc;
};

static u32 g2_rtc_readl(struct g2_rtc *p, unsigned int addr)
{
	return readl(p->base + addr);
}

static u8 g2_rtc_readb(struct g2_rtc *p, unsigned int addr)
{
	return readl(p->base + addr) & 0xff;
}

static void g2_rtc_update_bits(struct g2_rtc *p, unsigned int addr, u32 mask, u32 val)
{
	u32 reg = g2_rtc_readl(p, addr);

	writel((reg & ~mask) | (val & mask), p->base + addr);
}

static bool g2_rtc_valid_bcd(u8 sec, u8 min, u8 hour, u8 day, u8 mon, u32 year)
{
	if (!bcd_is_valid(sec) || !bcd_is_valid(min) || !bcd_is_valid(hour))
		return false;

	if (!bcd_is_valid(day) || !bcd_is_valid(mon))
		return false;

	/* The year and century occupy separate BCD bytes. */
	return bcd_is_valid(year & 0xff) && bcd_is_valid(year >> 8);
}

static bool g2_rtc_valid_calendar(const struct rtc_time *tm)
{
	if (tm->tm_year < -1900 || tm->tm_year > 9999 - 1900)
		return false;

	/* Check the month before indexing the month length table. */
	if ((unsigned int)tm->tm_mon >= 12)
		return false;

	if (tm->tm_mday < 1 || tm->tm_mday > rtc_month_days(tm->tm_mon, tm->tm_year + 1900))
		return false;

	return (unsigned int)tm->tm_hour < 24 &&
	       (unsigned int)tm->tm_min < 60 &&
	       (unsigned int)tm->tm_sec < 60;
}

static int g2_rtc_gettime(struct device *dev, struct rtc_time *tm)
{
	struct g2_rtc *p = dev_get_drvdata(dev);
	u32 year;
	u8 sec, min, hour, day, mon;
	int retry;

	/* Clearing RTCEN does not stop the calendar counter. */
	if (g2_rtc_readb(p, G2_RTC_RTCCON) & G2_RTC_RTCCON_CLKRST)
		return -EINVAL;

	for (retry = 0; retry < 3; retry++) {
		time64_t start = ktime_get_seconds();

		sec = g2_rtc_readb(p, G2_RTC_RTCSEC);
		min = g2_rtc_readb(p, G2_RTC_RTCMIN);
		hour = g2_rtc_readb(p, G2_RTC_RTCHOUR);
		day = g2_rtc_readb(p, G2_RTC_RTCDATE);
		mon = g2_rtc_readb(p, G2_RTC_RTCMON);
		year = g2_rtc_readl(p, G2_RTC_RTCYEAR) & 0xffff;
		/* Retry if the counter advanced while reading the calendar. */
		/* A preempted reader can miss a whole turn of the seconds field. */
		if (sec != g2_rtc_readb(p, G2_RTC_RTCSEC) || ktime_get_seconds() != start)
			continue;

		if (!g2_rtc_valid_bcd(sec, min, hour, day, mon, year))
			return -EINVAL;

		tm->tm_sec = bcd2bin(sec);
		tm->tm_min = bcd2bin(min);
		tm->tm_hour = bcd2bin(hour);
		tm->tm_mday = bcd2bin(day);
		tm->tm_mon = bcd2bin(mon) - 1;
		tm->tm_year = bcd2bin(year & 0xff) + bcd2bin(year >> 8) * 100 - 1900;
		if (!g2_rtc_valid_calendar(tm))
			return -EINVAL;

		/* The core remaps early years before validating them. */
		if (tm->tm_year >= 70)
			rtc_time64_to_tm(rtc_tm_to_time64(tm), tm);
		return 0;
	}

	return -EAGAIN;
}

static int g2_rtc_settime(struct device *dev, struct rtc_time *tm)
{
	struct g2_rtc *p = dev_get_drvdata(dev);
	int year;

	/* The core can shift the requested date into the hardware range. */
	if (!g2_rtc_valid_calendar(tm))
		return -EINVAL;
	year = tm->tm_year + 1900;

	g2_rtc_update_bits(p, G2_RTC_RTCCON,
			   G2_RTC_RTCCON_CLKRST | G2_RTC_RTCCON_RTCEN | G2_RTC_RTCCON_STARTB,
			   G2_RTC_RTCCON_RTCEN | G2_RTC_RTCCON_STARTB);

	writel(bin2bcd(tm->tm_sec), p->base + G2_RTC_RTCSEC);
	writel(bin2bcd(tm->tm_min), p->base + G2_RTC_RTCMIN);
	writel(bin2bcd(tm->tm_hour), p->base + G2_RTC_RTCHOUR);
	writel(bin2bcd(tm->tm_mday), p->base + G2_RTC_RTCDATE);
	writel(bin2bcd(tm->tm_mon + 1), p->base + G2_RTC_RTCMON);
	g2_rtc_update_bits(p, G2_RTC_RTCYEAR, 0xffff,
			   (bin2bcd(year / 100) << 8) | bin2bcd(year % 100));

	g2_rtc_update_bits(p, G2_RTC_RTCCON, G2_RTC_RTCCON_STARTB, 0);

	return 0;
}

static const struct rtc_class_ops g2_rtcops = {
	.read_time		= g2_rtc_gettime,
	.set_time		= g2_rtc_settime,
};

static int g2_rtc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	struct g2_rtc *p;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	p->base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(p->base))
		return PTR_ERR(p->base);
	if (resource_size(res) < G2_RTC_RTCYEAR + sizeof(u32))
		return dev_err_probe(dev, -EINVAL, "RTC register window too small\n");

	platform_set_drvdata(pdev, p);

	p->rtc = devm_rtc_allocate_device(dev);
	if (IS_ERR(p->rtc))
		return PTR_ERR(p->rtc);
	p->rtc->ops = &g2_rtcops;
	clear_bit(RTC_FEATURE_UPDATE_INTERRUPT, p->rtc->features);
	p->rtc->range_min = RTC_TIMESTAMP_BEGIN_0000;
	p->rtc->range_max = RTC_TIMESTAMP_END_9999;

	return devm_rtc_register_device(p->rtc);
}

static const struct of_device_id cs75xx_rtc_of_match_table[] = {
	{ .compatible = "cortina,cs7542-rtc" },
	{}
};
MODULE_DEVICE_TABLE(of, cs75xx_rtc_of_match_table);

static struct platform_driver g2_rtc_driver = {
	.probe		= g2_rtc_probe,
	.driver		= {
		.name	= DRV_NAME,
		.of_match_table = cs75xx_rtc_of_match_table,
	},
};
module_platform_driver(g2_rtc_driver);

MODULE_AUTHOR("Fil Dunsky <filipp.dunsky@gmail.com>");
MODULE_DESCRIPTION("Cortina CS75xx RTC driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:cs75xx-rtc");
