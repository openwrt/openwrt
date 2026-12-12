// SPDX-License-Identifier: GPL-2.0-only
/*
 * Firmware loader for the Realtek RTL8238B PoE PSE controller
 *
 * Some boards (e.g. the Ubiquiti UniFi Switch Flex, hardware revisions with
 * BOM 113-03909 rev >= 50) attach the RTL8238B directly to the host I2C bus
 * instead of placing it behind a PoE MCU. In that configuration the chip
 * comes up without its operating firmware and the host has to download it
 * into the chip RAM after every power-up.
 *
 * The download sequence is:
 *   1. write 00 00 20 39 to register 0x18 (reset into the loader)
 *   2. write 03 00 00 00 to register 0xec (start image upgrade)
 *   3. wait for bit 2 in register 0xec (loader ready)
 *   4. send the whole image as a single I2C write to register 0xf4
 *   5. wait for bit 5 in register 0xec (image accepted)
 *   6. set bit 6 in register 0x88 (switch the GPIO pins to LED function,
 *      which also marks the firmware as loaded until the next power cycle)
 *
 * The image has to be sent in one I2C message, which rules out a userspace
 * implementation through i2c-dev (messages are limited to 8 KiB there).
 *
 * Port and power-budget management is left to userspace (e.g. poemgr), which
 * accesses the chip through i2c-dev. Instantiate the device from userspace
 * once the PSE is powered, and remove it again after the firmware load:
 *
 *   echo rtl8238b-pse 0x20 > /sys/bus/i2c/devices/i2c-0/new_device
 *   echo 0x20 > /sys/bus/i2c/devices/i2c-0/delete_device
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/sysfs.h>

#define RTL8238B_REG_RESET		0x18
#define RTL8238B_REG_ID			0x1b
#define RTL8238B_REG_FW_VERSION		0x41
#define RTL8238B_REG_GPIO		0x88
#define RTL8238B_REG_UPGRADE_CTRL	0xec
#define RTL8238B_REG_UPGRADE_DATA	0xf4

#define RTL8238B_ID_MFR			GENMASK(7, 3)
#define RTL8238B_ID_MFR_REALTEK		7
/*
 * ID register values seen on the RTL8238B: in its loader, and running the
 * UBNT firmware. Other Realtek PSEs answer with the same manufacturer, but
 * need different firmware (Ubiquiti ships separate RTL8238C firmware), so
 * anything else is refused.
 */
#define RTL8238B_ID_LOADER		0x39
#define RTL8238B_ID_RUNNING		0x3a
#define RTL8238B_GPIO_LED_SEL		BIT(6)
#define RTL8238B_UPGRADE_START		0x03
#define RTL8238B_UPGRADE_READY		BIT(2)
#define RTL8238B_UPGRADE_PASS		BIT(5)

#define RTL8238B_TRIGGER_TRIES		3
#define RTL8238B_READY_TIMEOUT_MS	100
#define RTL8238B_PASS_TIMEOUT_MS	1000

#define RTL8238B_DEFAULT_FIRMWARE	"rtl8238b-pse.bin"

struct rtl8238b {
	struct i2c_client *client;
	const char *fw_name;
	struct mutex lock;
};

static int rtl8238b_write_block(struct rtl8238b *priv, u8 reg,
				const u8 *data, u8 len)
{
	return i2c_smbus_write_i2c_block_data(priv->client, reg, len, data);
}

static void rtl8238b_reset(struct rtl8238b *priv)
{
	struct i2c_client *client = priv->client;
	u8 buf[] = { RTL8238B_REG_RESET, 0x00, 0x00, 0x20, 0x39 };
	struct i2c_msg msg = {
		.addr = client->addr,
		.len = sizeof(buf),
		.buf = buf,
	};

	/* The chip may drop off the bus while it resets: ignore a NAK. */
	if (i2c_check_functionality(client->adapter,
				    I2C_FUNC_PROTOCOL_MANGLING))
		msg.flags |= I2C_M_IGNORE_NAK;

	i2c_transfer(client->adapter, &msg, 1);
}

static int rtl8238b_wait_upgrade(struct rtl8238b *priv, u8 mask,
				 unsigned int timeout_ms)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(timeout_ms);
	int val;

	do {
		val = i2c_smbus_read_byte_data(priv->client,
					       RTL8238B_REG_UPGRADE_CTRL);
		if (val >= 0 && (val & mask))
			return 0;
		usleep_range(1000, 2000);
	} while (time_before(jiffies, timeout));

	return val < 0 ? val : -ETIMEDOUT;
}

static int rtl8238b_firmware_loaded(struct rtl8238b *priv)
{
	int val;

	val = i2c_smbus_read_byte_data(priv->client, RTL8238B_REG_GPIO);
	if (val < 0)
		return val;

	return !!(val & RTL8238B_GPIO_LED_SEL);
}

static int rtl8238b_set_led_sel(struct rtl8238b *priv)
{
	u8 gpio[4];
	int ret;

	ret = i2c_smbus_read_i2c_block_data(priv->client, RTL8238B_REG_GPIO,
					    sizeof(gpio), gpio);
	if (ret < 0)
		return ret;
	if (ret != sizeof(gpio))
		return -EIO;

	gpio[0] |= RTL8238B_GPIO_LED_SEL;

	return rtl8238b_write_block(priv, RTL8238B_REG_GPIO, gpio,
				    sizeof(gpio));
}

static int rtl8238b_upload(struct rtl8238b *priv, const struct firmware *fw)
{
	static const u8 start[] = { RTL8238B_UPGRADE_START, 0x00, 0x00, 0x00 };
	struct device *dev = &priv->client->dev;
	int ret = -ETIMEDOUT;
	u8 *buf;
	int i;

	/* i2c_msg.len is 16 bits: a longer image would be cut short silently */
	if (!fw->size || fw->size + 1 > U16_MAX) {
		dev_err(dev, "bad firmware size %zu\n", fw->size);
		return -EINVAL;
	}

	/* Allocate before the reset, so a failure leaves the PSE running */
	buf = kmalloc(fw->size + 1, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	buf[0] = RTL8238B_REG_UPGRADE_DATA;
	memcpy(buf + 1, fw->data, fw->size);

	for (i = 0; i < RTL8238B_TRIGGER_TRIES; i++) {
		rtl8238b_reset(priv);
		msleep(10);

		ret = rtl8238b_write_block(priv, RTL8238B_REG_UPGRADE_CTRL,
					   start, sizeof(start));
		if (ret)
			continue;

		ret = rtl8238b_wait_upgrade(priv, RTL8238B_UPGRADE_READY,
					    RTL8238B_READY_TIMEOUT_MS);
		if (!ret)
			break;
	}
	if (ret) {
		dev_err(dev, "loader did not become ready: %d\n", ret);
		goto out;
	}

	ret = i2c_master_send(priv->client, buf, fw->size + 1);
	if (ret < 0) {
		dev_err(dev, "failed to send firmware image: %d\n", ret);
		goto out;
	}
	if (ret != fw->size + 1) {
		dev_err(dev, "short firmware write: %d of %zu bytes\n", ret,
			fw->size + 1);
		ret = -EIO;
		goto out;
	}

	ret = rtl8238b_wait_upgrade(priv, RTL8238B_UPGRADE_PASS,
				    RTL8238B_PASS_TIMEOUT_MS);
	if (ret) {
		dev_err(dev, "firmware image was not accepted: %d\n", ret);
		goto out;
	}

	ret = rtl8238b_set_led_sel(priv);
	if (ret)
		dev_err(dev, "failed to enable LED function: %d\n", ret);

out:
	kfree(buf);
	return ret;
}

static int rtl8238b_load_firmware(struct rtl8238b *priv, bool force)
{
	struct device *dev = &priv->client->dev;
	const struct firmware *fw;
	int ret;

	mutex_lock(&priv->lock);

	if (!force) {
		ret = rtl8238b_firmware_loaded(priv);
		if (ret < 0)
			goto out;
		if (ret) {
			dev_info(dev, "firmware already running\n");
			ret = 0;
			goto out;
		}
	}

	ret = request_firmware_direct(&fw, priv->fw_name, dev);
	if (ret) {
		dev_err(dev, "failed to load %s: %d\n", priv->fw_name, ret);
		goto out;
	}

	ret = rtl8238b_upload(priv, fw);
	if (!ret)
		dev_info(dev, "loaded %s (%zu bytes), firmware version 0x%02x\n",
			 priv->fw_name, fw->size,
			 i2c_smbus_read_byte_data(priv->client,
						  RTL8238B_REG_FW_VERSION));

	release_firmware(fw);
out:
	mutex_unlock(&priv->lock);
	return ret;
}

static ssize_t firmware_version_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct rtl8238b *priv = dev_get_drvdata(dev);
	int loaded, ver;

	mutex_lock(&priv->lock);
	loaded = rtl8238b_firmware_loaded(priv);
	ver = i2c_smbus_read_byte_data(priv->client, RTL8238B_REG_FW_VERSION);
	mutex_unlock(&priv->lock);

	if (loaded < 0)
		return loaded;
	if (!loaded)
		return sysfs_emit(buf, "none\n");
	if (ver < 0)
		return ver;

	return sysfs_emit(buf, "0x%02x\n", ver);
}
static DEVICE_ATTR_RO(firmware_version);

static ssize_t load_firmware_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct rtl8238b *priv = dev_get_drvdata(dev);
	bool force;
	int ret;

	ret = kstrtobool(buf, &force);
	if (ret)
		return ret;

	ret = rtl8238b_load_firmware(priv, force);

	return ret ? ret : count;
}
static DEVICE_ATTR_WO(load_firmware);

static struct attribute *rtl8238b_attrs[] = {
	&dev_attr_firmware_version.attr,
	&dev_attr_load_firmware.attr,
	NULL
};
ATTRIBUTE_GROUPS(rtl8238b);

static int rtl8238b_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct rtl8238b *priv;
	int id;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C |
				     I2C_FUNC_SMBUS_BYTE_DATA |
				     I2C_FUNC_SMBUS_I2C_BLOCK))
		return -ENODEV;

	id = i2c_smbus_read_byte_data(client, RTL8238B_REG_ID);
	if (id < 0)
		return dev_err_probe(dev, id, "failed to read ID register\n");

	if (FIELD_GET(RTL8238B_ID_MFR, id) != RTL8238B_ID_MFR_REALTEK)
		return dev_err_probe(dev, -ENODEV,
				     "unexpected ID 0x%02x, not an RTL8238B\n",
				     id);

	if (id != RTL8238B_ID_LOADER && id != RTL8238B_ID_RUNNING)
		return dev_err_probe(dev, -ENODEV,
				     "unsupported Realtek PSE revision (ID 0x%02x), refusing to load RTL8238B firmware\n",
				     id);

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->client = client;
	mutex_init(&priv->lock);
	i2c_set_clientdata(client, priv);

	if (device_property_read_string(dev, "firmware-name", &priv->fw_name))
		priv->fw_name = RTL8238B_DEFAULT_FIRMWARE;

	return rtl8238b_load_firmware(priv, false);
}

static const struct i2c_device_id rtl8238b_id[] = {
	{ "rtl8238b-pse" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, rtl8238b_id);

static const struct of_device_id rtl8238b_of_match[] = {
	{ .compatible = "realtek,rtl8238b-pse" },
	{ }
};
MODULE_DEVICE_TABLE(of, rtl8238b_of_match);

static struct i2c_driver rtl8238b_driver = {
	.driver = {
		.name = "rtl8238b-pse",
		.of_match_table = rtl8238b_of_match,
		.dev_groups = rtl8238b_groups,
	},
	.probe = rtl8238b_probe,
	.id_table = rtl8238b_id,
};
module_i2c_driver(rtl8238b_driver);

MODULE_FIRMWARE(RTL8238B_DEFAULT_FIRMWARE);
MODULE_DESCRIPTION("Realtek RTL8238B PSE firmware loader");
MODULE_LICENSE("GPL");
