// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * avm_fon - PCM/TDM block of the Lantiq xRX200 (VR9) as used on the AVM
 * FRITZ!Box 7360 SL: the SoC is TDM slave of the SC14441, six 16 bit slots
 * per 125 us frame, one interrupt per frame, no DMA.
 *
 * Register behaviour determined by analysing the vendor firmware for
 * interoperability and by measurements; no vendor code.
 */
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/slab.h>

#include "avm_fon.h"

/* PCM block registers */
#define PCM_CTRLR		0x00	/* receive ready interrupt enable, per slot */
#define PCM_CTRLX		0x04	/* transmit interrupt enables */
#define PCM_STATR		0x08	/* receive ready flags, per slot */
#define PCM_FREQ		0x10
#define  PCM_FREQ_EN		BIT(5)	/* 0: DCL from frequency detection (slave) */
#define PCM_CFG			0x14
#define  PCM_CFG_EN		BIT(15)	/* interface enable */
#define  PCM_CFG_DS		BIT(14)	/* double buffer, optimised for data */
#define  PCM_CFG_XO		GENMASK(10, 8)	/* tx offset from FSC, data periods */
#define  PCM_CFG_DCK		BIT(7)	/* double clock */
#define  PCM_CFG_XS		BIT(6)	/* tx start edge */
#define  PCM_CFG_RS		BIT(5)	/* rx sample edge */
#define  PCM_CFG_ND		BIT(4)	/* no drive */
#define  PCM_CFG_SF		BIT(3)	/* shift frame */
#define  PCM_CFG_RO		GENMASK(2, 0)	/* rx offset from FSC, data periods */
#define PCM_EN			0x18	/* slot enable */
#define PCM_MODE		0x20	/* 1: 16 bit slot */
#define PCM_SLOT_CFG(i)		(0x28 + 4 * (i))
#define  PCM_SLOT_RTS		GENMASK(23, 16)	/* rx time slot, 8 bit units */
#define  PCM_SLOT_XTS		GENMASK(7, 0)	/* tx time slot, 8 bit units */
#define PCM_SLOT_DATA(i)	(0x68 + 4 * (i))	/* two stage rx/tx registers */

#define PCM_CFG_FIELDS	(PCM_CFG_EN | PCM_CFG_DS | PCM_CFG_XO | PCM_CFG_DCK | PCM_CFG_XS | \
			 PCM_CFG_RS | PCM_CFG_ND | PCM_CFG_SF | PCM_CFG_RO)
/* slave, single clock, tx/rx one data period after FSC, data double buffer */
#define PCM_CFG_VALUE	(PCM_CFG_EN | PCM_CFG_DS | FIELD_PREP(PCM_CFG_XO, 1) | \
			 FIELD_PREP(PCM_CFG_RO, 1))

/* the receive ready flag of the last slot marks a complete frame */
#define PCM_RR_FRAME		BIT(AVM_FON_NSLOTS - 1)
/* frames handled per interrupt at most (normally one) */
#define PCM_FRAMES_PER_IRQ	4

#define START_POLL_MS		250	/* waiting for the chip firmware upload */
#define START_POLL_MAX		480	/* give up after 120 s */
#define LINK_CHECK_MS		100	/* frames must arrive within this time */
#define LINE_PROBE_MS		210	/* duration of the presence probe word */

/*
 * The kernel runs with CONFIG_SWAP_IO_SPACE, readl()/writel() would swap
 * the bytes of these native endian SoC registers.
 */
static inline u32 pcm_r(struct avm_fon_dev *fd, u32 reg)
{
	return __raw_readl(fd->regs + reg);
}

static inline void pcm_w(struct avm_fon_dev *fd, u32 reg, u32 val)
{
	__raw_writel(val, fd->regs + reg);
}

static irqreturn_t avm_fon_pcm_irq(int irq, void *data)
{
	struct avm_fon_dev *fd = data;
	u16 rx[AVM_FON_NSLOTS];
	unsigned int i, n = 0;

	/*
	 * The level handler acks the controller while the ready flag is still
	 * set, so every frame is followed by a second interrupt with nothing
	 * to do.  Leave that one quickly; the data registers are only read
	 * when the frame is flagged.
	 */
	if (!(pcm_r(fd, PCM_STATR) & PCM_RR_FRAME))
		return IRQ_NONE;

	do {
		for (i = 0; i < AVM_FON_NSLOTS; i++) {
			pcm_w(fd, PCM_SLOT_DATA(i), fd->tx[i]);
			rx[i] = pcm_r(fd, PCM_SLOT_DATA(i));
		}
		avm_fon_fxs_frame(fd, rx, fd->tx);
	} while (++n < PCM_FRAMES_PER_IRQ && (pcm_r(fd, PCM_STATR) & PCM_RR_FRAME));

	return IRQ_HANDLED;
}

/* Configure the block: slave mode, six 16 bit slots at time slots 0, 2, .. 10. */
static void avm_fon_pcm_setup(struct avm_fon_dev *fd)
{
	unsigned int i;
	u32 v;

	pcm_w(fd, PCM_CFG, pcm_r(fd, PCM_CFG) | PCM_CFG_EN);
	pcm_w(fd, PCM_FREQ, pcm_r(fd, PCM_FREQ) & ~PCM_FREQ_EN);
	v = pcm_r(fd, PCM_CFG);
	pcm_w(fd, PCM_CFG, (v & ~PCM_CFG_FIELDS) | PCM_CFG_VALUE);
	pcm_w(fd, PCM_EN, 0);
	pcm_w(fd, PCM_MODE, 0);
	pcm_w(fd, PCM_CTRLR, 0);
	pcm_w(fd, PCM_CTRLX, 0);
	for (i = 0; i < AVM_FON_NSLOTS; i++) {
		u32 ts = 2 * i;

		pcm_w(fd, PCM_EN, pcm_r(fd, PCM_EN) | BIT(i));
		pcm_w(fd, PCM_MODE, pcm_r(fd, PCM_MODE) | BIT(i));
		pcm_w(fd, PCM_SLOT_CFG(i),
		      FIELD_PREP(PCM_SLOT_RTS, ts) | FIELD_PREP(PCM_SLOT_XTS, ts));
	}
	usleep_range(1000, 2000);
}

static void avm_fon_pcm_off(struct avm_fon_dev *fd)
{
	pcm_w(fd, PCM_EN, 0);
	pcm_w(fd, PCM_CFG, pcm_r(fd, PCM_CFG) & ~PCM_CFG_EN);
}

/* Stop the frame interrupt and switch the block off; process context. */
static void avm_fon_pcm_stop(struct avm_fon_dev *fd)
{
	pcm_w(fd, PCM_CTRLR, 0);
	disable_irq(fd->irq);
	avm_fon_pcm_off(fd);
}

static int avm_fon_pcm_link_up(struct avm_fon_dev *fd)
{
	struct device *dev = fd->dev;
	u64 frames;
	u16 status;
	int ret;

	avm_fon_pcm_setup(fd);
	/* the presence probe of the line interface the vendor firmware does */
	avm_fon_fxs_reset(fd, FXS_CTRL_PROBE, fd->tx);
	enable_irq(fd->irq);
	pcm_w(fd, PCM_CTRLR, PCM_RR_FRAME);

	msleep(LINK_CHECK_MS);
	avm_fon_fxs_snapshot(fd, &frames, &status);
	if (!frames) {
		dev_err(dev, "no TDM frames from the line chip\n");
		ret = -EIO;
		goto err;
	}
	msleep(LINE_PROBE_MS - LINK_CHECK_MS);
	avm_fon_fxs_snapshot(fd, &frames, &status);
	avm_fon_fxs_set_ctrl(fd, FXS_CTRL_IDLE);
	dev_info(dev, "line up: %llu frames in %u ms, status word 0x%04x (%s)\n",
		 frames, LINE_PROBE_MS, status,
		 (status & FXS_STAT_ONHOOK) ? "on-hook" : "off-hook");

	ret = avm_fon_fxs_register(fd);
	if (ret) {
		dev_err(dev, "cannot register character devices: %d\n", ret);
		goto err;
	}
	fd->link_up = true;
	return 0;

err:
	avm_fon_pcm_stop(fd);
	return ret;
}

static void avm_fon_pcm_start_work(struct work_struct *work)
{
	struct avm_fon_dev *fd = container_of(to_delayed_work(work), struct avm_fon_dev,
					      start_work);
	int state = avm_sc14441_state(fd->chip_np);

	if (state == -EPROBE_DEFER) {
		if (++fd->start_polls < START_POLL_MAX)
			schedule_delayed_work(&fd->start_work, msecs_to_jiffies(START_POLL_MS));
		else
			dev_warn(fd->dev, "line chip did not come up, port disabled\n");
		return;
	}
	if (state == -ENOENT) {
		dev_warn(fd->dev, "line chip firmware not installed, port disabled\n");
		return;
	}
	if (state == -ENODATA) {
		dev_warn(fd->dev, "line chip has no valid calibration, port disabled\n");
		return;
	}
	if (state) {
		dev_warn(fd->dev, "line chip failed to start (%d), port disabled\n", state);
		return;
	}
	avm_fon_pcm_link_up(fd);
}

/* Returns 0 if the loader device is bound, -EPROBE_DEFER otherwise. */
static int avm_fon_pcm_link_chip(struct avm_fon_dev *fd)
{
	struct platform_device *chip;
	struct device_link *link;
	int ret = 0;

	chip = of_find_device_by_node(fd->chip_np);
	if (!chip)
		return -EPROBE_DEFER;
	if (!device_is_bound(&chip->dev)) {
		ret = -EPROBE_DEFER;
	} else {
		/* unbinding the loader resets the chip: unbind this driver first */
		link = device_link_add(fd->dev, &chip->dev, DL_FLAG_AUTOREMOVE_CONSUMER);
		if (!link)
			ret = -EINVAL;
	}
	put_device(&chip->dev);
	return ret;
}

static int avm_fon_pcm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct avm_fon_dev *fd;
	struct clk *clk;
	int ret;

	fd = avm_fon_alloc(dev);
	if (!fd)
		return -ENOMEM;
	INIT_DELAYED_WORK(&fd->start_work, avm_fon_pcm_start_work);

	fd->chip_np = of_parse_phandle(dev->of_node, "avm,sc14441", 0);
	if (!fd->chip_np) {
		ret = dev_err_probe(dev, -ENODEV, "missing avm,sc14441 phandle\n");
		goto err_put;
	}
	ret = avm_fon_pcm_link_chip(fd);
	if (ret) {
		dev_err_probe(dev, ret, "line chip loader not available\n");
		goto err_node;
	}

	fd->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(fd->regs)) {
		ret = PTR_ERR(fd->regs);
		goto err_node;
	}
	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk)) {
		ret = dev_err_probe(dev, PTR_ERR(clk), "cannot enable clock\n");
		goto err_node;
	}
	fd->irq = platform_get_irq_byname(pdev, "rx");
	if (fd->irq < 0) {
		ret = fd->irq;
		goto err_node;
	}
	/* Interrupt stays off until the link is started */
	pcm_w(fd, PCM_CTRLR, 0);
	ret = request_irq(fd->irq, avm_fon_pcm_irq, IRQF_NO_AUTOEN, dev_name(dev), fd);
	if (ret) {
		dev_err_probe(dev, ret, "cannot request interrupt\n");
		goto err_node;
	}

	platform_set_drvdata(pdev, fd);
	schedule_delayed_work(&fd->start_work, 0);
	return 0;

err_node:
	of_node_put(fd->chip_np);
err_put:
	avm_fon_put(fd);
	return ret;
}

static void avm_fon_pcm_remove(struct platform_device *pdev)
{
	struct avm_fon_dev *fd = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&fd->start_work);
	/* stops ringing: the next frame carries the rest word */
	avm_fon_fxs_unregister(fd);
	if (fd->link_up) {
		usleep_range(1000, 2000);
		avm_fon_pcm_stop(fd);
		fd->link_up = false;
	}
	free_irq(fd->irq, fd);
	of_node_put(fd->chip_np);
	avm_fon_put(fd);
}

static const struct of_device_id avm_fon_pcm_of_match[] = {
	{ .compatible = "avm,fritz7360sl-fon" },
	{ }
};
MODULE_DEVICE_TABLE(of, avm_fon_pcm_of_match);

struct platform_driver avm_fon_pcm_driver = {
	.probe = avm_fon_pcm_probe,
	.remove = avm_fon_pcm_remove,
	.driver = {
		.name = "avm-fon-pcm",
		.of_match_table = avm_fon_pcm_of_match,
	},
};
