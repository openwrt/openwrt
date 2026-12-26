// SPDX-License-Identifier: GPL-2.0-only
/*
 * RTL9303 / TP-Link TL-ST2008 (and TL-ST5008) chassis fan controller.
 *
 * Faithful OpenWrt port of the stock TP-Link fan-control algorithm that was
 * reverse-engineered from the stock firmware (libplatform core):
 *
 *   - Temperature source: external I2C temperature sensor of the LM75 family
 *     at address 0x49 on the RTL9303 I2C master #1 controller (register block
 *     0x36c; stock physical window 0xB800036C, OpenWrt 0x1B00036C). The stock
 *     routine adSysTemperStatusGet() re-writes the sensor address into its I2C
 *     device slot on every call, then reads register 0 three times and averages
 *     the first bytes -> integer degrees Celsius.
 *
 *   - Fan outputs: two fans on GPIO expander-less SoC pins PB7 (GPIO 15) and
 *     PC0 (GPIO 16), driven through the PABCD_DIR/PABCD_DAT registers
 *     (0xB8003308 / 0xB800330C) and **active low** (a logical "1" pulls the
 *     pin low and switches the fan on). In Linux terms these are ordinary
 *     gpio0 lines declared GPIO_ACTIVE_LOW, so gpiod_set_value(desc, 1) == fan
 *     ON, gpiod_set_value(desc, 0) == fan OFF. There is no PWM: the fans are
 *     simply switched on/off at four discrete "levels".
 *
 *   - Tachometer: fan pulse input on PB2 (GPIO 10).
 *
 * Stock fan curve (adFanTask, polled every 40 s; adFanInit forces level 4 at
 * boot). Levels map to (fan0, fan1) as: L1=(0,0) L2=(0,1) L3=(1,0) L4=(1,1):
 *
 *     T <  45 C            -> both fans OFF
 *     45..49 C             -> hold (keep previous state)
 *     50..54 C             -> L2: fan0 OFF, fan1 ON
 *     55..59 C             -> hold
 *     60..64 C             -> L3: fan0 ON,  fan1 OFF
 *     65..69 C             -> hold
 *     T >= 70 C            -> L4: both fans ON
 *
 * The driver binds to the temperature-sensor device-tree node (an I2C client),
 * reads the sensor itself (LM75 protocol) and also owns the fan/tach GPIOs, so
 * it is fully self-contained and does not depend on the lm75 driver. It
 * registers a hwmon device exposing temp1_input (sensor) and fan1_input
 * (tachometer RPM).
 *
 * Device tree example:
 *
 *   &i2c_mst1 {
 *       status = "okay";
 *       i2c0: i2c@0 {
 *           reg = <0>;                 // SDA line (verify empirically!)
 *           #address-cells = <1>;
 *           #size-cells = <0>;
 *
 *           fan-temp@49 {
 *               compatible = "tplink,tl-st2008-fan";
 *               reg = <0x49>;
 *               fan0-gpios = <&gpio0 15 GPIO_ACTIVE_LOW>;
 *               fan1-gpios = <&gpio0 16 GPIO_ACTIVE_LOW>;
 *               tach-gpios = <&gpio0 10 GPIO_ACTIVE_LOW>;
 *               pulses-per-revolution = <2>;
 *           };
 *       };
 *   };
 */

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/gpio/consumer.h>
#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <linux/workqueue.h>
#include <linux/interrupt.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/kernel.h>
#include <linux/errno.h>

#define DRV_NAME	"rtl9303-fan"
#define DRV_VERSION	"1.0"

/* LM75-family temperature register (stock reads reg 0 = temperature MSB). */
#define LM75_REG_TEMP	0x00

/* Stock thresholds, degrees Celsius (adFanTask). */
#define TEMP_OFF_MAX	45	/* T <  45 -> fans off          */
#define TEMP_L2_MIN	50	/* 50..54      -> L2 (fan1 only) */
#define TEMP_L3_MIN	60	/* 60..64      -> L3 (fan0 only) */
#define TEMP_L4_MIN	70	/* >= 70       -> L4 (both)      */

/* Stock poll period: adFanTask does usleep(40000000) == 40 s. */
#define POLL_INTERVAL_MS	(40 * 1000)
/* Give the I2C bus/sensor a moment to settle before the first read. */
#define FIRST_POLL_DELAY_MS	1000

/* Number of sensor samples averaged per poll (stock reads 3 times). */
#define TEMP_SAMPLES	3

/* Fan speed levels -> (fan0, fan1); 1 = ON, 0 = OFF (stock adFanSpeedSet). */
enum fan_level {
	FAN_LEVEL_OFF = 1,	/* L1: fan0 off, fan1 off */
	FAN_LEVEL_L2,		/* L2: fan0 off, fan1 on  */
	FAN_LEVEL_L3,		/* L3: fan0 on,  fan1 off */
	FAN_LEVEL_L4,		/* L4: fan0 on,  fan1 on  */
};

struct rtl9303_fan {
	struct i2c_client		*client;
	struct gpio_desc		*fan0;
	struct gpio_desc		*fan1;
	struct gpio_desc		*tach;
	struct device			*hwmon_dev;
	struct mutex			lock;
	struct delayed_work		work;

	int				temp_c;	/* last temperature, deg C */
	int				fan0_on;	/* current fan0 state */
	int				fan1_on;	/* current fan1 state */

	unsigned int			ppr;	/* tach pulses per revolution */
	atomic_t			tach_ticks;	/* raw tach edge count */
	int				tach_rpm;	/* computed RPM */
};

static inline void rtl9303_fan_set_state(struct rtl9303_fan *fan,
					 int fan0, int fan1)
{
	/*
	 * GPIO_ACTIVE_LOW in the device tree means gpiod_set_value(desc, 1)
	 * drives the pin low == fan ON, matching the stock active-low logic
	 * directly (stock val=1 -> fan on).
	 */
	gpiod_set_value_cansleep(fan->fan0, fan0);
	gpiod_set_value_cansleep(fan->fan1, fan1);
	fan->fan0_on = fan0;
	fan->fan1_on = fan1;
}

/*
 * Read the temperature the same way the stock firmware does: sample register 0
 * TEMP_SAMPLES times and average the (sign-extended) first bytes. Returns the
 * temperature in degrees Celsius, or a negative errno on I2C failure.
 */
static int rtl9303_fan_read_temp(struct rtl9303_fan *fan)
{
	int sum = 0;
	int i;

	for (i = 0; i < TEMP_SAMPLES; i++) {
		int b = i2c_smbus_read_byte_data(fan->client, LM75_REG_TEMP);

		if (b < 0)
			return b;
		/*
		 * Register 0 holds the upper byte of the 9-bit LM75 result;
		 * for the positive range this is the integer degree value.
		 * Sign-extend so sub-zero readings stay sane.
		 */
		sum += (s8)(u8)b;
	}

	return sum / TEMP_SAMPLES;
}

/*
 * Apply the stock curve. Sets the fan outputs according to the reverse
 * engineered adFanTask() state machine and returns the level applied, or 0
 * when the temperature falls inside a "hold" band (state left unchanged).
 *
 *   T <  45      -> L1 both off
 *   45..49       -> hold
 *   50..54       -> L2 fan0 off, fan1 on
 *   55..59       -> hold
 *   60..64       -> L3 fan0 on,  fan1 off
 *   65..69       -> hold
 *   T >= 70      -> L4 both on
 */
static int rtl9303_fan_apply_curve(struct rtl9303_fan *fan, int temp)
{
	if (temp < TEMP_OFF_MAX) {
		rtl9303_fan_set_state(fan, 0, 0);	/* <45: both off */
		return FAN_LEVEL_OFF;
	} else if (temp < TEMP_L2_MIN) {
		return 0;				/* 45..49: hold */
	} else if (temp < 55) {
		rtl9303_fan_set_state(fan, 0, 1);	/* 50..54: L2 */
		return FAN_LEVEL_L2;
	} else if (temp < TEMP_L3_MIN) {
		return 0;				/* 55..59: hold */
	} else if (temp < 65) {
		rtl9303_fan_set_state(fan, 1, 0);	/* 60..64: L3 */
		return FAN_LEVEL_L3;
	} else if (temp < TEMP_L4_MIN) {
		return 0;				/* 65..69: hold */
	} else {
		rtl9303_fan_set_state(fan, 1, 1);	/* >=70: L4 */
		return FAN_LEVEL_L4;
	}
}

static void rtl9303_fan_update_tach(struct rtl9303_fan *fan)
{
	unsigned int ticks;
	unsigned long long rpm;

	ticks = atomic_xchg(&fan->tach_ticks, 0);
	if (ticks == 0 || fan->ppr == 0) {
		fan->tach_rpm = 0;
		return;
	}

	/*
	 * ticks accumulated over POLL_INTERVAL_MS milliseconds; each revolution
	 * produces `ppr` ticks. RPM = ticks * 60000 / (ppr * interval_ms).
	 * do_div() needs a 32-bit divisor; ppr * 40000 fits comfortably.
	 */
	rpm = (unsigned long long)ticks * 60000ULL;
	do_div(rpm, (u32)(fan->ppr * POLL_INTERVAL_MS));
	fan->tach_rpm = (int)rpm;
}

static void rtl9303_fan_work(struct work_struct *work)
{
	struct rtl9303_fan *fan = container_of(to_delayed_work(work),
					       struct rtl9303_fan, work);
	int temp;

	mutex_lock(&fan->lock);

	temp = rtl9303_fan_read_temp(fan);
	if (temp < 0) {
		dev_err_ratelimited(&fan->client->dev,
				    "failed to read temperature (%d)\n", temp);
		/* Keep current fan state on read error (stock also holds). */
	} else {
		fan->temp_c = temp;
		rtl9303_fan_apply_curve(fan, temp);
	}

	rtl9303_fan_update_tach(fan);

	mutex_unlock(&fan->lock);

	schedule_delayed_work(&fan->work,
			      msecs_to_jiffies(POLL_INTERVAL_MS));
}

static irqreturn_t rtl9303_fan_tach_irq(int irq, void *data)
{
	struct rtl9303_fan *fan = data;

	atomic_inc(&fan->tach_ticks);
	return IRQ_HANDLED;
}

static umode_t rtl9303_fan_attr_is_visible(struct kobject *kobj,
					   struct attribute *attr, int idx)
{
	return 0444;
}

static ssize_t temp1_input_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct rtl9303_fan *fan = dev_get_drvdata(dev);
	int temp;

	mutex_lock(&fan->lock);
	temp = fan->temp_c;
	mutex_unlock(&fan->lock);

	return sysfs_emit(buf, "%d\n", temp * 1000);
}

static ssize_t fan1_input_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct rtl9303_fan *fan = dev_get_drvdata(dev);
	int rpm;

	mutex_lock(&fan->lock);
	rpm = fan->tach_rpm;
	mutex_unlock(&fan->lock);

	return sysfs_emit(buf, "%d\n", rpm);
}

static DEVICE_ATTR_RO(temp1_input);
static DEVICE_ATTR_RO(fan1_input);

static ssize_t fan_state_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct rtl9303_fan *fan = dev_get_drvdata(dev);
	int f0, f1;

	mutex_lock(&fan->lock);
	f0 = fan->fan0_on;
	f1 = fan->fan1_on;
	mutex_unlock(&fan->lock);

	return sysfs_emit(buf, "%d %d\n", f0, f1);
}
static DEVICE_ATTR_RO(fan_state);

static struct attribute *rtl9303_fan_attrs[] = {
	&dev_attr_temp1_input.attr,
	&dev_attr_fan1_input.attr,
	&dev_attr_fan_state.attr,
	NULL,
};

static const struct attribute_group rtl9303_fan_attr_group = {
	.is_visible = rtl9303_fan_attr_is_visible,
	.attrs = rtl9303_fan_attrs,
};

static const struct attribute_group *rtl9303_fan_groups[] = {
	&rtl9303_fan_attr_group,
	NULL,
};

static int rtl9303_fan_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct rtl9303_fan *fan;
	struct device_node *np = dev->of_node;
	u32 ppr = 2;
	int irq;
	int ret;

	fan = devm_kzalloc(dev, sizeof(*fan), GFP_KERNEL);
	if (!fan)
		return -ENOMEM;

	fan->client = client;
	i2c_set_clientdata(client, fan);
	mutex_init(&fan->lock);
	fan->ppr = ppr;

	of_property_read_u32(np, "pulses-per-revolution", &ppr);
	if (ppr == 0)
		ppr = 2;
	fan->ppr = ppr;

	/* Fan outputs: request as outputs, start de-asserted (fan off). */
	fan->fan0 = devm_gpiod_get(dev, "fan0", GPIOD_OUT_LOW);
	if (IS_ERR(fan->fan0))
		return dev_err_probe(dev, PTR_ERR(fan->fan0),
				     "failed to get fan0 gpio\n");
	fan->fan1 = devm_gpiod_get(dev, "fan1", GPIOD_OUT_LOW);
	if (IS_ERR(fan->fan1))
		return dev_err_probe(dev, PTR_ERR(fan->fan1),
				     "failed to get fan1 gpio\n");

	/*
	 * Stock adFanInit() forces level 4 (both fans ON) at boot before the
	 * control thread starts, so do the same for a safe default.
	 */
	rtl9303_fan_set_state(fan, 1, 1);

	/* Tachometer input (optional). */
	fan->tach = devm_gpiod_get_optional(dev, "tach", GPIOD_IN);
	if (IS_ERR(fan->tach))
		return dev_err_probe(dev, PTR_ERR(fan->tach),
				     "failed to get tach gpio\n");
	if (fan->tach) {
		irq = gpiod_to_irq(fan->tach);
		if (irq >= 0) {
			ret = devm_request_irq(dev, irq,
					       rtl9303_fan_tach_irq,
					       IRQF_TRIGGER_FALLING,
					       dev_name(dev), fan);
			if (ret)
				dev_warn(dev,
					 "tach irq request failed (%d), RPM disabled\n",
					 ret);
		} else {
			dev_warn(dev, "no tach irq, RPM disabled\n");
		}
	}

	/* hwmon: temperature + tachometer + fan state. */
	fan->hwmon_dev = hwmon_device_register_with_groups(
					dev, DRV_NAME, fan,
					rtl9303_fan_groups);
	if (IS_ERR(fan->hwmon_dev))
		return dev_err_probe(dev, PTR_ERR(fan->hwmon_dev),
				     "failed to register hwmon\n");

	dev_info(dev,
		 "RTL9303 fan controller probed: sensor @0x%02x, poll %d ms, ppr %u\n",
		 client->addr, POLL_INTERVAL_MS, fan->ppr);

	/* First poll shortly after boot, then every 40 s (stock cadence). */
	INIT_DELAYED_WORK(&fan->work, rtl9303_fan_work);
	schedule_delayed_work(&fan->work,
			      msecs_to_jiffies(FIRST_POLL_DELAY_MS));

	return 0;
}

static void rtl9303_fan_remove(struct i2c_client *client)
{
	struct rtl9303_fan *fan = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&fan->work);
	hwmon_device_unregister(fan->hwmon_dev);

	/* Leave fans in a safe state (both on) like the stock boot default. */
	rtl9303_fan_set_state(fan, 1, 1);
}

static const struct of_device_id rtl9303_fan_of_match[] = {
	{ .compatible = "tplink,tl-st2008-fan" },
	{ }
};
MODULE_DEVICE_TABLE(of, rtl9303_fan_of_match);

static struct i2c_driver rtl9303_fan_driver = {
	.driver = {
		.name = DRV_NAME,
		.of_match_table = rtl9303_fan_of_match,
	},
	.probe = rtl9303_fan_probe,
	.remove = rtl9303_fan_remove,
};
module_i2c_driver(rtl9303_fan_driver);

MODULE_DESCRIPTION("RTL9303 TL-ST2008/TL-ST5008 chassis fan controller (stock algorithm)");
MODULE_AUTHOR("Reverse-engineered from stock TP-Link firmware");
MODULE_LICENSE("GPL");
MODULE_VERSION(DRV_VERSION);