// SPDX-License-Identifier: GPL-2.0
/*
 * Broadcom BCA external interrupt controller
 *
 * The peripheral block of BCA SoCs such as the BCM6755 has eight external
 * interrupt lines, each wired to its own GIC SPI. A mux connects each line to
 * a GPIO pin. For a level, the SPI follows the pin. An edge is latched, also
 * while the line is disabled, and holds the SPI high until it is cleared by
 * writing 1 to its bit in EXTINTR_CLEAR, which leaves the other lines alone.
 *
 * The domain hwirq is the GPIO pin number. A free line is routed to the pin
 * when an interrupt is allocated, so consumers use the pin number as with any
 * other GPIO interrupt controller and don't have to know about the lines.
 *
 * The register block starts at the ExtIrqCtrl register.
 */

#include <linux/bitmap.h>
#include <linux/bitops.h>
#include <linux/cleanup.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>

/* One bit per line in each field. SENSE set: active high or rising edge */
#define EXTINTR_CTRL			0x00
#define  EXTINTR_CTRL_SENSE(l)		BIT(8 + (l))
#define  EXTINTR_CTRL_BOTH_EDGE(l)	BIT(16 + (l))
#define  EXTINTR_CTRL_LEVEL(l)		BIT(24 + (l))
/* Write 1 to clear a latched edge, to enable or to disable a line */
#define EXTINTR_CLEAR			0x0c
#define EXTINTR_MASK_SET		0x14
#define EXTINTR_MASK_CLEAR		0x18
/* 4 bits per line in each, the line's pin is SEL1 * 16 + SEL0 */
#define EXTINTR_MUX_SEL0		0x24
#define EXTINTR_MUX_SEL1		0x28

#define EXTINTR_NR_LINES		8
/* Mux value of an unused line, no SoC has that many GPIO pins */
#define EXTINTR_PIN_NONE		255

/**
 * struct bcmbca_ext_intc - External interrupt controller
 * @base:	Register block
 * @lock:	Protects EXTINTR_CTRL, which set_type() changes in atomic context
 * @used:	Lines that are routed to a pin
 * @parents:	The GIC interrupt of each line
 *
 * @used and the mux registers are only changed by the domain's alloc() and
 * free() callbacks, which the irqdomain core serializes with the root domain's
 * mutex, and by probe() before the domain exists.
 */
struct bcmbca_ext_intc {
	void __iomem		*base;
	raw_spinlock_t		lock;
	DECLARE_BITMAP(used, EXTINTR_NR_LINES);
	struct irq_fwspec	parents[EXTINTR_NR_LINES];
};

static unsigned int bcmbca_ext_line(struct irq_data *d)
{
	return (uintptr_t)irq_data_get_irq_chip_data(d);
}

static void bcmbca_ext_ack(struct irq_data *d)
{
	struct bcmbca_ext_intc *intc = d->domain->host_data;

	writel(BIT(bcmbca_ext_line(d)), intc->base + EXTINTR_CLEAR);
}

static int bcmbca_ext_retrigger(struct irq_data *d)
{
	/*
	 * An edge that arrived while the interrupt was disabled is still
	 * latched and keeps the SPI asserted, so the GIC raises it again when
	 * it is unmasked. Retriggering it at the GIC as well would deliver it
	 * twice.
	 */
	return 1;
}

static int bcmbca_ext_set_type(struct irq_data *d, unsigned int type)
{
	struct bcmbca_ext_intc *intc = d->domain->host_data;
	unsigned int l = bcmbca_ext_line(d);
	u32 mask = EXTINTR_CTRL_SENSE(l) | EXTINTR_CTRL_BOTH_EDGE(l) |
		   EXTINTR_CTRL_LEVEL(l);
	u32 val;
	int ret;

	switch (type) {
	case IRQ_TYPE_LEVEL_HIGH:
		val = EXTINTR_CTRL_LEVEL(l) | EXTINTR_CTRL_SENSE(l);
		break;
	case IRQ_TYPE_LEVEL_LOW:
		val = EXTINTR_CTRL_LEVEL(l);
		break;
	case IRQ_TYPE_EDGE_RISING:
		val = EXTINTR_CTRL_SENSE(l);
		break;
	case IRQ_TYPE_EDGE_FALLING:
		val = 0;
		break;
	case IRQ_TYPE_EDGE_BOTH:
		val = EXTINTR_CTRL_BOTH_EDGE(l);
		break;
	default:
		return -EINVAL;
	}

	/* The line drives its SPI high for every type */
	ret = irq_chip_set_type_parent(d, IRQ_TYPE_LEVEL_HIGH);
	if (ret < 0)
		return ret;

	scoped_guard(raw_spinlock_irqsave, &intc->lock) {
		val |= readl(intc->base + EXTINTR_CTRL) & ~mask;
		writel(val, intc->base + EXTINTR_CTRL);
	}

	/*
	 * Drop what the old configuration latched. The read makes sure that
	 * the clear has reached the block before the GIC is unmasked.
	 */
	bcmbca_ext_ack(d);
	readl(intc->base + EXTINTR_CTRL);

	if (type & IRQ_TYPE_LEVEL_MASK)
		irq_set_handler_locked(d, handle_fasteoi_irq);
	else
		irq_set_handler_locked(d, handle_fasteoi_ack_irq);

	return 0;
}

static const struct irq_chip bcmbca_ext_chip = {
	.name			= "bcmbca-ext",
	.irq_ack		= bcmbca_ext_ack,
	.irq_eoi		= irq_chip_eoi_parent,
	.irq_mask		= irq_chip_mask_parent,
	.irq_unmask		= irq_chip_unmask_parent,
	.irq_set_type		= bcmbca_ext_set_type,
	.irq_set_affinity	= irq_chip_set_affinity_parent,
	.irq_retrigger		= bcmbca_ext_retrigger,
	.flags			= IRQCHIP_SET_TYPE_MASKED |
				  IRQCHIP_SKIP_SET_WAKE |
				  IRQCHIP_MASK_ON_SUSPEND,
};

static void bcmbca_ext_route(struct bcmbca_ext_intc *intc, unsigned int line,
			     unsigned int pin)
{
	u32 mask = GENMASK(3, 0) << (line * 4);
	u32 val;

	val = readl(intc->base + EXTINTR_MUX_SEL0) & ~mask;
	writel(val | (pin % 16) << (line * 4), intc->base + EXTINTR_MUX_SEL0);
	val = readl(intc->base + EXTINTR_MUX_SEL1) & ~mask;
	writel(val | (pin / 16) << (line * 4), intc->base + EXTINTR_MUX_SEL1);
}

static void bcmbca_ext_release(struct bcmbca_ext_intc *intc, unsigned int line)
{
	writel(BIT(line), intc->base + EXTINTR_MASK_CLEAR);
	bcmbca_ext_route(intc, line, EXTINTR_PIN_NONE);
	__clear_bit(line, intc->used);
}

static int bcmbca_ext_alloc(struct irq_domain *domain, unsigned int virq,
			    unsigned int nr_irqs, void *arg)
{
	struct bcmbca_ext_intc *intc = domain->host_data;
	unsigned int type, line;
	irq_hw_number_t pin;
	int ret;

	if (WARN_ON(nr_irqs != 1))
		return -EINVAL;

	ret = irq_domain_translate_twocell(domain, arg, &pin, &type);
	if (ret)
		return ret;
	if (pin >= EXTINTR_PIN_NONE || type == IRQ_TYPE_NONE)
		return -EINVAL;

	line = find_first_zero_bit(intc->used, EXTINTR_NR_LINES);
	if (line >= EXTINTR_NR_LINES)
		return -ENOSPC;

	ret = irq_domain_alloc_irqs_parent(domain, virq, 1, &intc->parents[line]);
	if (ret)
		return ret;

	irq_domain_set_hwirq_and_chip(domain, virq, pin, &bcmbca_ext_chip,
				      (void *)(uintptr_t)line);
	__set_bit(line, intc->used);
	bcmbca_ext_route(intc, line, pin);
	writel(BIT(line), intc->base + EXTINTR_MASK_SET);

	return 0;
}

static void bcmbca_ext_free(struct irq_domain *domain, unsigned int virq,
			    unsigned int nr_irqs)
{
	struct irq_data *d = irq_domain_get_irq_data(domain, virq);

	bcmbca_ext_release(domain->host_data, bcmbca_ext_line(d));
	irq_domain_free_irqs_common(domain, virq, nr_irqs);
}

static const struct irq_domain_ops bcmbca_ext_domain_ops = {
	.translate	= irq_domain_translate_twocell,
	.alloc		= bcmbca_ext_alloc,
	.free		= bcmbca_ext_free,
};

static int bcmbca_ext_probe(struct platform_device *pdev,
			    struct device_node *parent)
{
	struct device_node *np = pdev->dev.of_node;
	struct irq_domain *parent_domain, *domain;
	struct bcmbca_ext_intc *intc;
	unsigned int i;

	parent_domain = irq_find_host(parent);
	if (!parent_domain)
		return -EPROBE_DEFER;

	if (of_irq_count(np) != EXTINTR_NR_LINES)
		return dev_err_probe(&pdev->dev, -EINVAL, "need %u interrupts\n",
				     EXTINTR_NR_LINES);

	intc = devm_kzalloc(&pdev->dev, sizeof(*intc), GFP_KERNEL);
	if (!intc)
		return -ENOMEM;
	raw_spin_lock_init(&intc->lock);

	intc->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(intc->base))
		return PTR_ERR(intc->base);

	/* One parent interrupt per line, in line order */
	for (i = 0; i < EXTINTR_NR_LINES; i++) {
		struct of_phandle_args args;
		int ret;

		ret = of_irq_parse_one(np, i, &args);
		if (ret)
			return ret;
		if (args.np != parent) {
			of_node_put(args.np);
			return dev_err_probe(&pdev->dev, -EINVAL,
					     "interrupt %u has another parent\n", i);
		}
		of_phandle_args_to_fwspec(args.np, args.args, args.args_count,
					  &intc->parents[i]);
		of_node_put(args.np);
	}

	/* Disable and disconnect all lines */
	for (i = 0; i < EXTINTR_NR_LINES; i++)
		bcmbca_ext_release(intc, i);

	domain = irq_domain_create_hierarchy(parent_domain, 0, EXTINTR_PIN_NONE,
					     of_fwnode_handle(np),
					     &bcmbca_ext_domain_ops, intc);
	if (!domain)
		return -ENOMEM;

	return 0;
}

IRQCHIP_PLATFORM_DRIVER_BEGIN(bcmbca_ext)
IRQCHIP_MATCH("brcm,bcm6755-ext-intc", bcmbca_ext_probe)
IRQCHIP_PLATFORM_DRIVER_END(bcmbca_ext)
MODULE_DESCRIPTION("Broadcom BCA external interrupt controller");
MODULE_LICENSE("GPL");
