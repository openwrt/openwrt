// SPDX-License-Identifier: GPL-2.0-only
/*
 * Driver for the STM32 based I2C GPIO expander ("R2EC") found on earlier
 * hardware revisions of the Teltonika RUTX series.
 *
 * Based on the r2ec driver from the Teltonika RUTX GPL sources,
 * written by Jokubas Maciulaitis <jokubas.maciulaitis@teltonika.lt>.
 */

#include <linux/delay.h>
#include <linux/gpio/driver.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/mutex.h>

#define TLT_STM32_NGPIO			37
#define TLT_STM32_INIT_RETRIES		10
#define TLT_STM32_APP_POLLS		40
#define TLT_STM32_APP_POLL_MS		50
#define TLT_STM32_CMD_TRIES		3

/* Frame: version, length (le16), command, payload..., crc8 */
#define TLT_STM32_HDR_LEN		4
#define TLT_STM32_MAX_PAYLOAD		2
#define TLT_STM32_RSP_LEN		11

#define TLT_STM32_PROTO_V1		0x01
#define TLT_STM32_PROTO_V2		0x02

#define TLT_STM32_CMD_GPIO		0x06
#define TLT_STM32_CMD_PROTO		0xfc
#define TLT_STM32_CMD_BOOT		0xfe

#define TLT_STM32_PROTO_GET_SUPPORTED	0x03

#define TLT_STM32_BOOT_START_APP	0x03
#define TLT_STM32_BOOT_STATE		0xfd

#define TLT_STM32_STATE_NO_IMAGE	0x17
#define TLT_STM32_STATE_BOOT_STARTED	0x18
#define TLT_STM32_STATE_WDT_RESET	0x1b
#define TLT_STM32_STATE_APP_FAIL	0x99
#define TLT_STM32_STATE_HARD_FAULT	0x9a
#define TLT_STM32_STATE_APP_STARTED	0xfc
#define TLT_STM32_STATE_NO_DATA		0xff

#define TLT_STM32_STATUS_ACK		0x7d

#define TLT_STM32_GPIO_HIGH		0x1e
#define TLT_STM32_GPIO_LOW		0x9f

#define TLT_STM32_GPIO_SET_LOW		0x00
#define TLT_STM32_GPIO_SET_HIGH		0x01
#define TLT_STM32_GPIO_GET		0x02
#define TLT_STM32_GPIO_DIR_OUT		0x04
#define TLT_STM32_GPIO_DIR_IN		0x05

struct tlt_stm32 {
	struct gpio_chip chip;
	struct i2c_client *client;
	/* serialises request/response sequences on the bus */
	struct mutex lock;
	u8 proto;
};

/* Not a standard CRC-8: the polynomial is applied before the shift. */
static u8 tlt_stm32_crc8(const u8 *data, size_t len)
{
	u8 crc = 0xff;
	size_t i;
	int bit;

	for (i = 0; i < len; i++) {
		crc ^= data[i];
		for (bit = 0; bit < 8; bit++)
			crc = (crc & 0x80) ? (crc ^ 0xd5) << 1 : crc << 1;
	}

	return crc;
}

static int tlt_stm32_send(struct i2c_client *client, u8 version, u8 cmd,
			  const u8 *payload, size_t len)
{
	u8 buf[TLT_STM32_HDR_LEN + TLT_STM32_MAX_PAYLOAD + 1];
	size_t size = TLT_STM32_HDR_LEN + len + 1;
	int ret;

	if (len > TLT_STM32_MAX_PAYLOAD)
		return -EINVAL;

	buf[0] = version;
	/* length counts command, payload and crc */
	buf[1] = (len + 2) & 0xff;
	buf[2] = (len + 2) >> 8;
	buf[3] = cmd;
	memcpy(&buf[TLT_STM32_HDR_LEN], payload, len);
	buf[size - 1] = tlt_stm32_crc8(buf, size - 1);

	ret = i2c_master_send(client, buf, size);
	if (ret < 0)
		return ret;

	return ret == size ? 0 : -EIO;
}

static int tlt_stm32_recv(struct i2c_client *client, u8 *buf, size_t len)
{
	int retries = 10;
	int ret;
	u8 crc;

	do {
		ret = i2c_master_recv(client, buf, len);
		if (ret != -ETIMEDOUT)
			break;
		msleep(10);
	} while (retries--);

	if (ret < 0)
		return ret;
	if (ret != len)
		return -EIO;

	if (len != TLT_STM32_RSP_LEN)
		return 0;

	/* 0xff in the first payload byte: no data available */
	if (buf[3] == 0xff)
		return -ENODATA;

	crc = tlt_stm32_crc8(buf, len - 1);
	if (crc == buf[len - 1])
		return 0;

	/*
	 * Some firmware versions send the checksum as the first byte and a
	 * zero in place of the checksum. Drop the first byte in that case.
	 */
	if (!buf[len - 1]) {
		dev_dbg(&client->dev, "applying checksum quirk\n");
		memmove(buf, buf + 1, len - 1);
		return 0;
	}

	dev_err(&client->dev, "checksum mismatch: %*ph\n", (int)len, buf);

	return -EBADMSG;
}

/*
 * The expander doesn't answer while it switches from the bootloader to the
 * application firmware, poll the boot state until the application reports
 * that it is running.
 */
static int tlt_stm32_wait_app(struct tlt_stm32 *priv)
{
	struct i2c_client *client = priv->client;
	int i, ret;
	u8 data;

	for (i = 0; i < TLT_STM32_APP_POLLS; i++) {
		msleep(TLT_STM32_APP_POLL_MS);

		data = TLT_STM32_BOOT_STATE;
		ret = tlt_stm32_send(client, priv->proto, TLT_STM32_CMD_BOOT,
				     &data, 1);
		if (!ret)
			ret = tlt_stm32_recv(client, &data, 1);
		if (!ret && data == TLT_STM32_STATE_APP_STARTED)
			return 0;
	}

	dev_err(&client->dev, "application firmware did not start\n");

	return -ETIMEDOUT;
}

/*
 * Query the protocol version, then make sure the expander runs its
 * application firmware and not the bootloader.
 */
static int tlt_stm32_init_hw(struct tlt_stm32 *priv)
{
	struct i2c_client *client = priv->client;
	u8 rsp[TLT_STM32_RSP_LEN] = { };
	u8 data;
	int ret;

	data = TLT_STM32_PROTO_GET_SUPPORTED;
	ret = tlt_stm32_send(client, TLT_STM32_PROTO_V1, TLT_STM32_CMD_PROTO,
			     &data, 1);
	if (ret)
		return ret;

	/* older firmware needs a delay between request and response */
	msleep(10);

	ret = tlt_stm32_recv(client, rsp, sizeof(rsp));
	if (ret)
		return ret;

	priv->proto = rsp[4];
	if (priv->proto != TLT_STM32_PROTO_V1 &&
	    priv->proto != TLT_STM32_PROTO_V2) {
		dev_dbg(&client->dev, "unknown protocol %u, using v1\n",
			priv->proto);
		priv->proto = TLT_STM32_PROTO_V1;
	}

	data = TLT_STM32_BOOT_STATE;
	ret = tlt_stm32_send(client, priv->proto, TLT_STM32_CMD_BOOT, &data, 1);
	if (ret)
		return ret;

	ret = tlt_stm32_recv(client, &data, 1);
	if (ret)
		return ret;

	switch (data) {
	case TLT_STM32_STATE_APP_STARTED:
		return 0;
	case TLT_STM32_STATE_NO_IMAGE:
		dev_err(&client->dev, "no application firmware\n");
		return -ENODEV;
	case TLT_STM32_STATE_BOOT_STARTED:
	case TLT_STM32_STATE_WDT_RESET:
	case TLT_STM32_STATE_APP_FAIL:
	case TLT_STM32_STATE_HARD_FAULT:
	case TLT_STM32_STATE_NO_DATA:
		break;
	default:
		dev_warn(&client->dev, "unexpected boot state 0x%02x\n", data);
		break;
	}

	data = TLT_STM32_BOOT_START_APP;
	ret = tlt_stm32_send(client, priv->proto, TLT_STM32_CMD_BOOT, &data, 1);
	if (ret)
		return ret;

	ret = tlt_stm32_recv(client, &data, 1);
	if (ret)
		return ret;

	if (data != TLT_STM32_STATUS_ACK && data != TLT_STM32_STATE_NO_DATA) {
		dev_err(&client->dev, "start application not acknowledged (0x%02x)\n",
			data);
		return -EIO;
	}

	return tlt_stm32_wait_app(priv);
}

/* GPIO commands are not acknowledged, retry if the transfer fails */
static int tlt_stm32_gpio_cmd(struct tlt_stm32 *priv, unsigned int offset,
			      u8 op)
{
	u8 payload[2] = { offset, op };
	int tries = TLT_STM32_CMD_TRIES;
	int ret;

	do {
		ret = tlt_stm32_send(priv->client, TLT_STM32_PROTO_V2,
				     TLT_STM32_CMD_GPIO, payload,
				     sizeof(payload));
		if (!ret)
			return 0;
		usleep_range(1000, 2000);
	} while (--tries);

	dev_err_ratelimited(&priv->client->dev,
			    "gpio %u: command 0x%02x failed: %d\n",
			    offset, op, ret);

	return ret;
}

static int tlt_stm32_get(struct gpio_chip *chip, unsigned int offset)
{
	struct tlt_stm32 *priv = gpiochip_get_data(chip);
	u8 payload[2] = { offset, TLT_STM32_GPIO_GET };
	u8 state;
	int ret;

	mutex_lock(&priv->lock);
	ret = tlt_stm32_send(priv->client, TLT_STM32_PROTO_V2,
			     TLT_STM32_CMD_GPIO, payload, sizeof(payload));
	if (!ret)
		ret = tlt_stm32_recv(priv->client, &state, 1);
	mutex_unlock(&priv->lock);

	if (ret)
		return ret;

	switch (state) {
	case TLT_STM32_GPIO_HIGH:
		return 1;
	case TLT_STM32_GPIO_LOW:
		return 0;
	default:
		return -EIO;
	}
}

static int tlt_stm32_set(struct gpio_chip *chip, unsigned int offset,
			 int value)
{
	struct tlt_stm32 *priv = gpiochip_get_data(chip);
	int ret;

	mutex_lock(&priv->lock);
	ret = tlt_stm32_gpio_cmd(priv, offset, value ? TLT_STM32_GPIO_SET_HIGH :
						       TLT_STM32_GPIO_SET_LOW);
	mutex_unlock(&priv->lock);

	return ret;
}

static int tlt_stm32_direction_input(struct gpio_chip *chip,
				     unsigned int offset)
{
	struct tlt_stm32 *priv = gpiochip_get_data(chip);
	int ret;

	mutex_lock(&priv->lock);
	ret = tlt_stm32_gpio_cmd(priv, offset, TLT_STM32_GPIO_DIR_IN);
	mutex_unlock(&priv->lock);

	return ret;
}

static int tlt_stm32_direction_output(struct gpio_chip *chip,
				      unsigned int offset, int value)
{
	struct tlt_stm32 *priv = gpiochip_get_data(chip);
	int ret;

	mutex_lock(&priv->lock);
	ret = tlt_stm32_gpio_cmd(priv, offset, TLT_STM32_GPIO_DIR_OUT);
	if (!ret)
		ret = tlt_stm32_gpio_cmd(priv, offset,
					 value ? TLT_STM32_GPIO_SET_HIGH :
						 TLT_STM32_GPIO_SET_LOW);
	mutex_unlock(&priv->lock);

	return ret;
}

static int tlt_stm32_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct tlt_stm32 *priv;
	int retries = TLT_STM32_INIT_RETRIES;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->client = client;

	ret = devm_mutex_init(dev, &priv->lock);
	if (ret)
		return ret;

	while (true) {
		ret = tlt_stm32_init_hw(priv);
		if (!ret || ret == -ENODEV || !--retries)
			break;
		dev_dbg(dev, "init failed (%d), retrying\n", ret);
		msleep(500);
	}
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialise expander\n");

	dev_info(dev, "protocol v%u\n", priv->proto);

	priv->chip.label = dev_name(dev);
	priv->chip.parent = dev;
	priv->chip.owner = THIS_MODULE;
	priv->chip.base = -1;
	priv->chip.ngpio = TLT_STM32_NGPIO;
	priv->chip.can_sleep = true;
	priv->chip.get = tlt_stm32_get;
	priv->chip.set = tlt_stm32_set;
	priv->chip.direction_input = tlt_stm32_direction_input;
	priv->chip.direction_output = tlt_stm32_direction_output;

	return devm_gpiochip_add_data(dev, &priv->chip, priv);
}

static const struct i2c_device_id tlt_stm32_id[] = {
	{ "stm32v1" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, tlt_stm32_id);

static const struct of_device_id tlt_stm32_of_match[] = {
	{ .compatible = "tlt,stm32v1" },
	{ }
};
MODULE_DEVICE_TABLE(of, tlt_stm32_of_match);

static struct i2c_driver tlt_stm32_driver = {
	.driver = {
		.name = "gpio-tlt-stm32",
		.of_match_table = tlt_stm32_of_match,
	},
	.probe = tlt_stm32_probe,
	.id_table = tlt_stm32_id,
};
module_i2c_driver(tlt_stm32_driver);

MODULE_DESCRIPTION("Teltonika STM32 I2C GPIO expander driver");
MODULE_LICENSE("GPL");
