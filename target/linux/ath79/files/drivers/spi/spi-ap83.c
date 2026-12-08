// SPDX-License-Identifier: GPL-2.0-only
/*
 * SPI controller driver for the Atheros AP83-040 reference board
 *
 * Copyright (C) 2009 Gabor Juhos <juhosg@openwrt.org>
 *
 * On the AP83-040 the Vitesse VSC7385 switch is managed over an SPI bus
 * that has no controller of its own:
 *
 *  - SCK and MOSI are flash bus address lines (A23 and A22 of the flash
 *    window). They are set by reading from the flash window at an address
 *    that has the wanted levels on those lines; the bus keeps the levels
 *    until the next flash access.
 *  - CS and MISO are SoC GPIOs.
 *
 * Any flash access while CS is asserted would clock garbage into the
 * switch. The whole message is therefore sent with preemption disabled.
 * The flash is never accessed from interrupt context, so on a
 * uniprocessor kernel nothing else can touch the flash during a message.
 *
 * Device tree properties:
 *  - compatible: "atheros,ap83-spi"
 *  - reg: the flash window, at least 16 MiB
 *  - cs-gpios: the chip select GPIO
 *  - miso-gpios: the MISO GPIO
 *
 * Based on the ar71xx ap83-spi driver.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/preempt.h>
#include <linux/spi/spi.h>

#define AP83_SPI_SCK		BIT(23)
#define AP83_SPI_MOSI		BIT(22)
#define AP83_SPI_WINDOW_SIZE	(AP83_SPI_SCK | AP83_SPI_MOSI | 0x4)

#define AP83_SPI_MAX_HZ		25000000

struct ap83_spi {
	void __iomem		*base;
	struct gpio_desc	*cs;
	struct gpio_desc	*miso;
};

static inline void ap83_spi_set_lines(struct ap83_spi *sp, bool sck, bool mosi)
{
	u32 addr = 0;

	if (sck)
		addr |= AP83_SPI_SCK;
	if (mosi)
		addr |= AP83_SPI_MOSI;

	/* The read puts the address on the bus, its data is not needed */
	__raw_readl(sp->base + addr);
}

/* SPI mode 0, MSB first */
static u8 ap83_spi_txrx_byte(struct ap83_spi *sp, u8 tx, unsigned int nsecs)
{
	u8 rx = 0;
	int bit;

	for (bit = 7; bit >= 0; bit--) {
		bool mosi = tx & BIT(bit);

		ap83_spi_set_lines(sp, false, mosi);
		ndelay(nsecs);
		ap83_spi_set_lines(sp, true, mosi);
		ndelay(nsecs);
		rx = (rx << 1) | !!gpiod_get_value(sp->miso);
	}
	ap83_spi_set_lines(sp, false, false);

	return rx;
}

static void ap83_spi_txrx(struct ap83_spi *sp, struct spi_transfer *xfer)
{
	unsigned int nsecs = DIV_ROUND_UP(NSEC_PER_SEC / 2, xfer->speed_hz);
	const u8 *tx = xfer->tx_buf;
	u8 *rx = xfer->rx_buf;
	unsigned int i;
	u8 val;

	for (i = 0; i < xfer->len; i++) {
		val = ap83_spi_txrx_byte(sp, tx ? tx[i] : 0, nsecs);
		if (rx)
			rx[i] = val;
	}
}

static void ap83_spi_delay(struct spi_delay *delay, struct spi_transfer *xfer)
{
	int ns = spi_delay_to_ns(delay, xfer);

	/* Preemption is disabled, so never sleep here */
	if (ns > 0)
		ndelay(ns);
}

static int ap83_spi_transfer_one_message(struct spi_controller *ctlr,
					 struct spi_message *msg)
{
	struct ap83_spi *sp = spi_controller_get_devdata(ctlr);
	struct spi_transfer *xfer;

	preempt_disable();

	ap83_spi_set_lines(sp, false, false);
	gpiod_set_value(sp->cs, 1);

	list_for_each_entry(xfer, &msg->transfers, transfer_list) {
		ap83_spi_txrx(sp, xfer);
		msg->actual_length += xfer->len;

		ap83_spi_delay(&xfer->delay, xfer);

		if (xfer->cs_change &&
		    !list_is_last(&xfer->transfer_list, &msg->transfers)) {
			gpiod_set_value(sp->cs, 0);
			ap83_spi_delay(&xfer->cs_change_delay, xfer);
			ap83_spi_set_lines(sp, false, false);
			gpiod_set_value(sp->cs, 1);
		}
	}

	gpiod_set_value(sp->cs, 0);

	preempt_enable();

	msg->status = 0;
	spi_finalize_current_message(ctlr);

	return 0;
}

static int ap83_spi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct spi_controller *ctlr;
	struct resource *res;
	struct ap83_spi *sp;

	ctlr = devm_spi_alloc_host(dev, sizeof(*sp));
	if (!ctlr)
		return -ENOMEM;

	sp = spi_controller_get_devdata(ctlr);

	/*
	 * The window overlaps the flash, which has already claimed it, so
	 * map it without requesting the region.
	 */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < AP83_SPI_WINDOW_SIZE)
		return dev_err_probe(dev, -EINVAL, "invalid flash window\n");

	sp->base = devm_ioremap(dev, res->start, resource_size(res));
	if (!sp->base)
		return -ENOMEM;

	sp->cs = devm_gpiod_get(dev, "cs", GPIOD_OUT_LOW);
	if (IS_ERR(sp->cs))
		return dev_err_probe(dev, PTR_ERR(sp->cs),
				     "failed to get CS GPIO\n");

	sp->miso = devm_gpiod_get(dev, "miso", GPIOD_IN);
	if (IS_ERR(sp->miso))
		return dev_err_probe(dev, PTR_ERR(sp->miso),
				     "failed to get MISO GPIO\n");

	/* Messages run with preemption disabled */
	if (gpiod_cansleep(sp->cs) || gpiod_cansleep(sp->miso))
		return dev_err_probe(dev, -EINVAL,
				     "CS and MISO GPIOs must not sleep\n");

	device_set_node(&ctlr->dev, dev_fwnode(dev));
	ctlr->bus_num = -1;
	ctlr->num_chipselect = 1;
	ctlr->mode_bits = 0;
	ctlr->bits_per_word_mask = SPI_BPW_MASK(8);
	ctlr->max_speed_hz = AP83_SPI_MAX_HZ;
	ctlr->transfer_one_message = ap83_spi_transfer_one_message;

	return devm_spi_register_controller(dev, ctlr);
}

static const struct of_device_id ap83_spi_of_match[] = {
	{ .compatible = "atheros,ap83-spi" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ap83_spi_of_match);

static struct platform_driver ap83_spi_driver = {
	.probe = ap83_spi_probe,
	.driver = {
		.name = "ap83-spi",
		.of_match_table = ap83_spi_of_match,
	},
};
module_platform_driver(ap83_spi_driver);

MODULE_DESCRIPTION("Atheros AP83-040 SPI controller driver");
MODULE_LICENSE("GPL");
