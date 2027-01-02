// SPDX-License-Identifier: GPL-2.0
/*
 * Cortina CS75xx (Goldengate) true random number generator
 *
 * The block is an Elliptic TRNG: control at 0x00, interrupt status at 0x04,
 * interrupt enable at 0x08 and four data words from 0x10. A new value is
 * requested with GEN_NEW and is ready when the DONE status bit is set.
 * The vendor driver also sets bit 5 of the GLOBAL_SCRATCH register before
 * using the block, so does this one.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/hw_random.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/xarray.h>

#define TRNG_CTRL		0x00
#define TRNG_CTRL_GEN_NEW	BIT(0)
#define TRNG_CTRL_RESEED	BIT(31)
#define TRNG_IRQ_STAT		0x04
#define TRNG_IRQ_EN		0x08
#define TRNG_IRQ_DONE		BIT(27)
#define TRNG_DATA		0x10
#define TRNG_WORDS		4

#define GLOBAL_JTAG_ID		0x00
#define GLOBAL_JTAG_ID_SOC	GENMASK(15, 12)
#define GLOBAL_JTAG_ID_CS7542_A1	8

#define GLOBAL_SCRATCH		0xc0
#define GLOBAL_SCRATCH_TRNG	BIT(5)

#define TRNG_POLL_US		10
#define TRNG_TIMEOUT_US		10000

struct cs75xx_trng {
	struct hwrng rng;
	void __iomem *base;
	struct regmap *global;
	/* Serialize system sleep with hwrng reads and source changes. */
	struct mutex lock;
	bool active;
	bool needs_reseed;
	bool suspended;
	bool pending;
	unsigned long addr;
};

/*
 * Claim the MMIO region before looking here and release it last. A marker
 * left by a previous owner means that a command still needs its DONE.
 * Reserve it at probe so removal does not need to allocate memory.
 */
static DEFINE_XARRAY(cs75xx_trng_claims);

static int cs75xx_trng_issue(struct cs75xx_trng *t, u32 command)
{
	/* A timed-out command must keep its marker across driver removal. */
	if (!try_module_get(THIS_MODULE))
		return -ENODEV;

	writel(TRNG_IRQ_DONE, t->base + TRNG_IRQ_STAT);
	writel(command, t->base + TRNG_CTRL);
	t->pending = true;
	return 0;
}

static void cs75xx_trng_ack(struct cs75xx_trng *t)
{
	writel(TRNG_IRQ_DONE, t->base + TRNG_IRQ_STAT);
	t->pending = false;
	module_put(THIS_MODULE);
}

static int cs75xx_trng_wait(struct cs75xx_trng *t)
{
	u32 val;
	int ret;

	if (!t->pending)
		return 0;

	ret = readl_poll_timeout(t->base + TRNG_IRQ_STAT, val,
				 val & TRNG_IRQ_DONE, TRNG_POLL_US, TRNG_TIMEOUT_US);
	if (ret)
		return ret;

	cs75xx_trng_ack(t);
	return 0;
}

static int cs75xx_trng_reseed(struct cs75xx_trng *t)
{
	int ret;

	ret = regmap_set_bits(t->global, GLOBAL_SCRATCH, GLOBAL_SCRATCH_TRNG);
	if (ret)
		return ret;

	/* A timed-out command can still complete after a source change. */
	ret = cs75xx_trng_wait(t);
	if (ret)
		return ret;

	writel(0, t->base + TRNG_IRQ_EN);
	ret = cs75xx_trng_issue(t, TRNG_CTRL_RESEED);
	if (ret)
		return ret;

	return cs75xx_trng_wait(t);
}

static int cs75xx_trng_init(struct hwrng *rng)
{
	struct cs75xx_trng *t = container_of(rng, struct cs75xx_trng, rng);
	int ret;

	guard(mutex)(&t->lock);
	if (t->suspended)
		return -EBUSY;

	ret = cs75xx_trng_reseed(t);
	t->active = !ret;
	t->needs_reseed = false;
	return ret;
}

static void cs75xx_trng_cleanup(struct hwrng *rng)
{
	struct cs75xx_trng *t = container_of(rng, struct cs75xx_trng, rng);

	guard(mutex)(&t->lock);
	t->active = false;
	if (cs75xx_trng_wait(t))
		pr_warn("%s: command still pending on deselection\n", rng->name);
}

/* Also covers a failed init, for which hwrng never calls cleanup. */
static void cs75xx_trng_drain(void *data)
{
	struct cs75xx_trng *t = data;

	if (cs75xx_trng_wait(t)) {
		pr_warn("%s: command still pending on removal\n", t->rng.name);
		return;
	}

	xa_erase(&cs75xx_trng_claims, t->addr);
}

static int cs75xx_trng_read(struct hwrng *rng, void *buf, size_t max, bool wait)
{
	struct cs75xx_trng *t = container_of(rng, struct cs75xx_trng, rng);
	u32 data[TRNG_WORDS];
	size_t done = 0;
	int i, ret = 0;

	guard(mutex)(&t->lock);
	if (t->suspended)
		return -EBUSY;
	if (!t->active)
		return -EIO;

	/* The hwrng core keeps the source selected after a resume error. */
	if (t->needs_reseed) {
		if (!wait)
			return 0;

		ret = cs75xx_trng_reseed(t);
		if (ret)
			return ret;
		t->needs_reseed = false;
	}

	while (done < max) {
		size_t n = min(max - done, sizeof(data));

		if (!t->pending) {
			ret = cs75xx_trng_issue(t, TRNG_CTRL_GEN_NEW);
			if (ret)
				break;
		}

		if (wait) {
			ret = cs75xx_trng_wait(t);
			if (ret)
				break;
		} else {
			if (!(readl(t->base + TRNG_IRQ_STAT) & TRNG_IRQ_DONE))
				break;
			cs75xx_trng_ack(t);
		}

		for (i = 0; i < TRNG_WORDS; i++)
			data[i] = readl(t->base + TRNG_DATA + 4 * i);
		memcpy((u8 *)buf + done, data, n);
		done += n;

		if (!wait)
			break;
	}

	memzero_explicit(data, sizeof(data));
	return done ? (int)done : ret;
}

static int cs75xx_trng_suspend(struct device *dev)
{
	struct cs75xx_trng *t = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&t->lock);
	ret = cs75xx_trng_wait(t);
	if (ret)
		return ret;

	t->suspended = true;
	return 0;
}

static int cs75xx_trng_resume(struct device *dev)
{
	struct cs75xx_trng *t = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&t->lock);
	t->suspended = false;
	if (!t->active)
		return 0;

	ret = cs75xx_trng_reseed(t);
	t->needs_reseed = ret != 0;
	return ret;
}

static void cs75xx_trng_shutdown(struct platform_device *pdev)
{
	struct cs75xx_trng *t = platform_get_drvdata(pdev);

	guard(mutex)(&t->lock);
	t->suspended = true;
	if (cs75xx_trng_wait(t))
		dev_warn(&pdev->dev, "command still pending at shutdown\n");
}

static DEFINE_SIMPLE_DEV_PM_OPS(cs75xx_trng_pm_ops, cs75xx_trng_suspend, cs75xx_trng_resume);

/* A0 ring reseeding is affected by vendor erratum 28891. Do not replace
 * the entropy source with the vendor's RTC/timer-derived nonce workaround.
 */
static int cs75xx_trng_check_revision(struct device *dev, struct regmap *global)
{
	u32 id;
	int ret;

	ret = regmap_read(global, GLOBAL_JTAG_ID, &id);
	if (ret)
		return dev_err_probe(dev, ret, "cannot read SoC revision\n");

	if (FIELD_GET(GLOBAL_JTAG_ID_SOC, id) != GLOBAL_JTAG_ID_CS7542_A1)
		return dev_err_probe(dev, -ENODEV,
				     "hardware reseeding requires CS7542 A1\n");

	return 0;
}

static int cs75xx_trng_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	struct cs75xx_trng *t;
	void *previous;
	int ret;

	t = devm_kzalloc(dev, sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start > ULONG_MAX || !IS_ALIGNED(res->start, sizeof(u32)) ||
	    resource_size(res) < TRNG_DATA + TRNG_WORDS * sizeof(u32))
		return dev_err_probe(dev, -EINVAL, "invalid register window\n");

	t->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(t->base))
		return PTR_ERR(t->base);

	t->global = syscon_regmap_lookup_by_phandle(dev->of_node,
						    "cortina,syscon");
	if (IS_ERR(t->global))
		return dev_err_probe(dev, PTR_ERR(t->global),
				     "cannot get global control regmap\n");

	ret = cs75xx_trng_check_revision(dev, t->global);
	if (ret)
		return ret;

	ret = devm_mutex_init(dev, &t->lock);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, t);
	t->rng.name = dev_name(dev);
	t->rng.init = cs75xx_trng_init;
	t->rng.cleanup = cs75xx_trng_cleanup;
	t->rng.read = cs75xx_trng_read;
	/* No measured entropy estimate. Zero would select the maximum. */
	t->rng.quality = 1;

	t->addr = res->start;
	previous = xa_store(&cs75xx_trng_claims, t->addr, xa_mk_value(1), GFP_KERNEL);
	if (xa_is_err(previous))
		return xa_err(previous);
	t->pending = previous;

	/* Release in reverse order, after the last hwrng user is gone. */
	ret = devm_add_action_or_reset(dev, cs75xx_trng_drain, t);
	if (ret)
		return ret;

	return devm_hwrng_register(dev, &t->rng);
}

static const struct of_device_id cs75xx_trng_of_match[] = {
	{ .compatible = "cortina,cs7542-trng" },
	{ }
};
MODULE_DEVICE_TABLE(of, cs75xx_trng_of_match);

static struct platform_driver cs75xx_trng_driver = {
	.probe = cs75xx_trng_probe,
	.shutdown = cs75xx_trng_shutdown,
	.driver = {
		.name = "cs75xx-trng",
		.of_match_table = cs75xx_trng_of_match,
		.pm = pm_sleep_ptr(&cs75xx_trng_pm_ops),
	},
};
module_platform_driver(cs75xx_trng_driver);

MODULE_AUTHOR("Fil Dunsky <filipp.dunsky@gmail.com>");
MODULE_DESCRIPTION("Cortina CS75xx TRNG driver");
MODULE_LICENSE("GPL");
