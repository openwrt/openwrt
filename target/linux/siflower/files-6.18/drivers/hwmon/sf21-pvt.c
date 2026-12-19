// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 process, voltage and temperature (PVT) monitor
 *
 * The block has a temperature sensor and a voltage monitor with 16
 * selectable inputs. A conversion result is latched in the status register
 * of the sensor together with a ready flag.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/hwmon.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/reset.h>

#define PVT_TS_CTRL		0x00
#define PVT_VM_CTRL		0x04
#define PVT_TS_STATUS		0x0c
#define PVT_VM_STATUS		0x10
#define PVT_IRQ_CTRL		0x18

/* control registers of both sensors */
#define PVT_CTRL_PD		BIT(0)
#define PVT_CTRL_RUN		BIT(1)
#define PVT_CTRL_CLOAD		BIT(2)
#define PVT_TS_AN_EN		BIT(3)
#define PVT_CTRL_AN_SEL		GENMASK(11, 8)
#define PVT_CTRL_CFG		GENMASK(23, 16)
#define PVT_VM_CHANNEL		GENMASK(31, 24)

/* status registers */
#define PVT_STATUS_RDY		BIT(16)
#define PVT_TS_DOUT		GENMASK(11, 0)
#define PVT_VM_DOUT		GENMASK(13, 0)

#define PVT_VM_CHANNELS		16
#define PVT_TIMEOUT_US		100000

/* settling times of the voltage monitor around an input switch */
#define PVT_VM_STOP_MS		20
#define PVT_VM_SETTLE_MS	100

/*
 * One conversion at a time, as the voltage input is a shared setting: the
 * hwmon core serializes the read callbacks.
 */
struct sf21_pvt {
	void __iomem *base;
};

static void sf21_pvt_rmw(struct sf21_pvt *pvt, u32 reg, u32 clr, u32 set)
{
	u32 val = readl(pvt->base + reg);

	writel((val & ~clr) | set, pvt->base + reg);
}

/*
 * Temperature in millidegrees Celsius from the sensor output code, with
 * the calibration of the Siflower reference design.
 */
static long sf21_pvt_temp(u32 code)
{
	long t;

	t = (4274000 + 2005 * ((long)code * 10000 / 4094 - 5000) - 16 * 6000) / 100;

	return (t + 25000) * 915 / 1000 - 15000;
}

/* Voltage in millivolts from the monitor output code */
static long sf21_pvt_volt(u32 code)
{
	s64 n = div_s64(6 * (s64)code * 100000, 16384) - 3 * 100000 / 16384 - 100000;

	return div_s64(121160 / 5 * n * 2, 10000000);
}

static int sf21_pvt_read_temp(struct sf21_pvt *pvt, long *val)
{
	u32 status;
	int ret;

	/* the result is read with the sensor stopped */
	sf21_pvt_rmw(pvt, PVT_TS_CTRL, PVT_CTRL_RUN, 0);
	ret = readl_poll_timeout(pvt->base + PVT_TS_STATUS, status,
				 status & PVT_STATUS_RDY, 100, PVT_TIMEOUT_US);
	sf21_pvt_rmw(pvt, PVT_TS_CTRL, 0, PVT_CTRL_RUN);
	if (ret)
		return ret;

	*val = sf21_pvt_temp(FIELD_GET(PVT_TS_DOUT, status));

	return 0;
}

static int sf21_pvt_read_in(struct sf21_pvt *pvt, int channel, long *val)
{
	u32 status;
	int ret;

	sf21_pvt_rmw(pvt, PVT_VM_CTRL, PVT_CTRL_RUN, 0);
	msleep(PVT_VM_STOP_MS);

	/* the input selection is taken over while CLOAD is set */
	sf21_pvt_rmw(pvt, PVT_VM_CTRL, 0, PVT_CTRL_CLOAD);
	sf21_pvt_rmw(pvt, PVT_VM_CTRL,
		     PVT_CTRL_AN_SEL | PVT_CTRL_CFG | PVT_VM_CHANNEL,
		     FIELD_PREP(PVT_VM_CHANNEL, channel));
	sf21_pvt_rmw(pvt, PVT_VM_CTRL, PVT_CTRL_CLOAD, 0);
	sf21_pvt_rmw(pvt, PVT_VM_STATUS, PVT_STATUS_RDY, 0);
	msleep(PVT_VM_SETTLE_MS);

	/* one conversion */
	sf21_pvt_rmw(pvt, PVT_VM_CTRL, 0, PVT_CTRL_RUN);
	sf21_pvt_rmw(pvt, PVT_VM_CTRL, PVT_CTRL_RUN, 0);
	ret = readl_poll_timeout(pvt->base + PVT_VM_STATUS, status,
				 status & PVT_STATUS_RDY, 10, PVT_TIMEOUT_US);
	if (ret)
		return ret;

	*val = sf21_pvt_volt(FIELD_GET(PVT_VM_DOUT, status));

	return 0;
}

static int sf21_pvt_read(struct device *dev, enum hwmon_sensor_types type,
			 u32 attr, int channel, long *val)
{
	struct sf21_pvt *pvt = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_temp:
		return sf21_pvt_read_temp(pvt, val);
	case hwmon_in:
		return sf21_pvt_read_in(pvt, channel, val);
	default:
		return -EOPNOTSUPP;
	}
}

static const struct hwmon_channel_info * const sf21_pvt_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT),
	HWMON_CHANNEL_INFO(in,
			   HWMON_I_INPUT, HWMON_I_INPUT, HWMON_I_INPUT,
			   HWMON_I_INPUT, HWMON_I_INPUT, HWMON_I_INPUT,
			   HWMON_I_INPUT, HWMON_I_INPUT, HWMON_I_INPUT,
			   HWMON_I_INPUT, HWMON_I_INPUT, HWMON_I_INPUT,
			   HWMON_I_INPUT, HWMON_I_INPUT, HWMON_I_INPUT,
			   HWMON_I_INPUT),
	NULL
};

static const struct hwmon_ops sf21_pvt_ops = {
	.visible = 0444,
	.read = sf21_pvt_read,
};

static const struct hwmon_chip_info sf21_pvt_chip_info = {
	.ops = &sf21_pvt_ops,
	.info = sf21_pvt_info,
};

static void sf21_pvt_assert_reset(void *data)
{
	reset_control_assert(data);
}

static int sf21_pvt_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct reset_control *rst;
	struct device *hwmon;
	struct sf21_pvt *pvt;
	struct clk *clk;
	int ret;

	pvt = devm_kzalloc(dev, sizeof(*pvt), GFP_KERNEL);
	if (!pvt)
		return -ENOMEM;

	pvt->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(pvt->base))
		return PTR_ERR(pvt->base);

	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "failed to enable the clock\n");

	rst = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst), "failed to get the reset\n");

	/* power both sensors up and stop them while the block is in reset */
	reset_control_assert(rst);
	sf21_pvt_rmw(pvt, PVT_TS_CTRL, PVT_CTRL_PD | PVT_CTRL_CLOAD | PVT_CTRL_RUN, 0);
	sf21_pvt_rmw(pvt, PVT_VM_CTRL, PVT_CTRL_PD | PVT_CTRL_CLOAD | PVT_CTRL_RUN, 0);
	ret = reset_control_deassert(rst);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, sf21_pvt_assert_reset, rst);
	if (ret)
		return ret;

	/* no threshold interrupts */
	writel(0, pvt->base + PVT_IRQ_CTRL);

	/* temperature sensor: default configuration, converting continuously */
	sf21_pvt_rmw(pvt, PVT_TS_CTRL, 0, PVT_CTRL_CLOAD);
	sf21_pvt_rmw(pvt, PVT_TS_CTRL, PVT_TS_AN_EN | PVT_CTRL_AN_SEL | PVT_CTRL_CFG, 0);
	sf21_pvt_rmw(pvt, PVT_TS_CTRL, PVT_CTRL_CLOAD, 0);
	sf21_pvt_rmw(pvt, PVT_TS_CTRL, 0, PVT_CTRL_RUN);

	hwmon = devm_hwmon_device_register_with_info(dev, "sf21_pvt", pvt,
						     &sf21_pvt_chip_info, NULL);

	return PTR_ERR_OR_ZERO(hwmon);
}

static const struct of_device_id sf21_pvt_of_match[] = {
	{ .compatible = "siflower,sf21-pvt" },
	{ }
};
MODULE_DEVICE_TABLE(of, sf21_pvt_of_match);

static struct platform_driver sf21_pvt_driver = {
	.probe = sf21_pvt_probe,
	.driver = {
		.name = "sf21-pvt",
		.of_match_table = sf21_pvt_of_match,
	},
};
module_platform_driver(sf21_pvt_driver);

MODULE_DESCRIPTION("Siflower SF21 PVT monitor driver");
MODULE_LICENSE("GPL");
