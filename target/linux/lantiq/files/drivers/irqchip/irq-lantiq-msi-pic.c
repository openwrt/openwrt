// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lantiq MSI Programmable Interrupt Controller.
 *
 * The xRX200/xRX300 PCIe root complexes cannot terminate MSI writes
 * themselves. This block snoops memory writes to a dedicated AHB
 * window (the "msi" resource), matches the 16-bit message data
 * against a 16-entry table, and raises one of up to 8 ICU interrupt
 * lines per matching entry.
 *
 * Copyright (C) 2021 Martin Blumenstingl <martin.blumenstingl@googlemail.com>
 * Copyright (C) 2026 David Woodhouse <dwmw2@infradead.org>
 *
 * Based on Martin Blumenstingl's irq-lantiq-msi-pic.c from his
 * lantiq-pcie-20220602 branch, itself based on the vendor (UGW) BSP
 * for the xRX500 SoC (Copyright (C) 2018 Intel Corporation).
 *
 * Reworked to stack on the in-tree non-hierarchical lantiq ICU domain
 * by taking the PIC's output lines as ordinary chained interrupts
 * (the pcie-altera-msi.c pattern), and to program the PIC table at
 * allocation time so that the PCI core's default irq_write_msi_msg
 * still writes the endpoint's MSI capability.
 */

#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/clk.h>
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/irqdomain.h>
#include <linux/msi.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#define LANTIQ_MSI_PIC_TABLE(n)			(0x4 * (n))
#define LANTIQ_MSI_PIC_TABLE_INT_DISABLE	BIT(31)
#define LANTIQ_MSI_PIC_TABLE_INT_LINE		GENMASK(30, 28)
#define LANTIQ_MSI_PIC_TABLE_MSG_ADDR		GENMASK(27, 16)
#define LANTIQ_MSI_PIC_TABLE_MSG_DATA		GENMASK(15, 0)

#define LANTIQ_MSI_PIC_ENDIAN			0x40
#define LANTIQ_MSI_PIC_ENDIAN_LITTLE		0
#define LANTIQ_MSI_PIC_ENDIAN_BIG		BIT(0)

#define LANTIQ_MSI_PIC_TABLE_SZ			16
#define LANTIQ_MSI_NUM_LINES			8

/* Keep the low bits clear: multi-MSI modifies them to pick a vector */
#define LANTIQ_MSI_BASE_DATA			0x4ae0

struct ltq_msi_pic;

struct ltq_msi_pic_line {
	struct ltq_msi_pic	*priv;
	unsigned int		virq;
	u8			idx;
};

struct ltq_msi_pic {
	void __iomem		*pic_base;
	phys_addr_t		msi_addr;
	struct irq_domain	*inner_domain;
	struct irq_domain	*msi_domain;
	raw_spinlock_t		lock;
	int			nr_lines;
	bool			hw_ready;
	struct ltq_msi_pic_line	lines[LANTIQ_MSI_NUM_LINES];
	DECLARE_BITMAP(used, LANTIQ_MSI_PIC_TABLE_SZ);
};

/* Single instance; the deferred clock/hw init needs to find it */
static struct ltq_msi_pic *ltq_msi_pic;

static void ltq_msi_pic_write_entry(struct ltq_msi_pic *priv,
				    unsigned int hwirq, u32 val)
{
	iowrite32be(val, priv->pic_base + LANTIQ_MSI_PIC_TABLE(hwirq));
}

static void ltq_msi_pic_set_enabled(struct ltq_msi_pic *priv,
				    unsigned int hwirq, bool enable)
{
	unsigned long flags;
	u32 tmp;

	raw_spin_lock_irqsave(&priv->lock, flags);

	tmp = ioread32be(priv->pic_base + LANTIQ_MSI_PIC_TABLE(hwirq));

	if (enable)
		tmp &= ~LANTIQ_MSI_PIC_TABLE_INT_DISABLE;
	else
		tmp |= LANTIQ_MSI_PIC_TABLE_INT_DISABLE;

	ltq_msi_pic_write_entry(priv, hwirq, tmp);

	raw_spin_unlock_irqrestore(&priv->lock, flags);
}

/* Top (PCI/MSI) irq chip */

static void ltq_msi_pic_msi_mask(struct irq_data *data)
{
	pci_msi_mask_irq(data);
	irq_chip_mask_parent(data);
}

static void ltq_msi_pic_msi_unmask(struct irq_data *data)
{
	pci_msi_unmask_irq(data);
	irq_chip_unmask_parent(data);
}

static struct irq_chip ltq_msi_pic_msi_chip = {
	.name		= "MSI-PIC",
	.irq_mask	= ltq_msi_pic_msi_mask,
	.irq_unmask	= ltq_msi_pic_msi_unmask,
};

static struct msi_domain_info ltq_msi_pic_domain_info = {
	.flags	= MSI_FLAG_USE_DEF_DOM_OPS | MSI_FLAG_USE_DEF_CHIP_OPS |
		  MSI_FLAG_PCI_MSIX | MSI_FLAG_MULTI_PCI_MSI |
		  MSI_FLAG_NO_AFFINITY,
	.chip	= &ltq_msi_pic_msi_chip,
};

/* Bottom (PIC table entry) irq chip */

static void ltq_msi_pic_bottom_mask(struct irq_data *data)
{
	struct ltq_msi_pic *priv = irq_data_get_irq_chip_data(data);

	ltq_msi_pic_set_enabled(priv, data->hwirq, false);
}

static void ltq_msi_pic_bottom_unmask(struct irq_data *data)
{
	struct ltq_msi_pic *priv = irq_data_get_irq_chip_data(data);

	ltq_msi_pic_set_enabled(priv, data->hwirq, true);
}

static void ltq_msi_pic_compose_msi_msg(struct irq_data *data,
					struct msi_msg *msg)
{
	struct ltq_msi_pic *priv = irq_data_get_irq_chip_data(data);

	msg->address_hi = upper_32_bits(priv->msi_addr);
	msg->address_lo = lower_32_bits(priv->msi_addr);
	msg->data = LANTIQ_MSI_BASE_DATA + data->hwirq;
}

static struct irq_chip ltq_msi_pic_bottom_chip = {
	.name			= "MSI-PIC-b",
	.irq_mask		= ltq_msi_pic_bottom_mask,
	.irq_unmask		= ltq_msi_pic_bottom_unmask,
	.irq_compose_msi_msg	= ltq_msi_pic_compose_msi_msg,
};

static int ltq_msi_pic_domain_alloc(struct irq_domain *domain,
				    unsigned int virq,
				    unsigned int nr_irqs, void *args)
{
	struct ltq_msi_pic *priv = domain->host_data;
	unsigned long flags;
	int pos, i;
	u32 val;

	/*
	 * The PIC is clock-gated and uninitialised until
	 * ltq_msi_pic_hw_init() has run.
	 */
	if (!priv->hw_ready)
		return -ENODEV;

	raw_spin_lock_irqsave(&priv->lock, flags);
	pos = bitmap_find_free_region(priv->used, priv->nr_lines,
				      get_count_order(nr_irqs));
	if (pos < 0) {
		raw_spin_unlock_irqrestore(&priv->lock, flags);
		return -ENOSPC;
	}

	/*
	 * Program the table entries up front (still disabled; unmask
	 * flips the disable bit). This must match what
	 * ltq_msi_pic_compose_msi_msg() tells the PCI core to put in
	 * the endpoint's MSI capability.
	 */
	for (i = 0; i < nr_irqs; i++) {
		val = LANTIQ_MSI_PIC_TABLE_INT_DISABLE |
		      FIELD_PREP(LANTIQ_MSI_PIC_TABLE_INT_LINE, pos + i) |
		      FIELD_PREP(LANTIQ_MSI_PIC_TABLE_MSG_ADDR,
				 priv->msi_addr >> 12) |
		      FIELD_PREP(LANTIQ_MSI_PIC_TABLE_MSG_DATA,
				 LANTIQ_MSI_BASE_DATA + pos + i);
		ltq_msi_pic_write_entry(priv, pos + i, val);
	}
	raw_spin_unlock_irqrestore(&priv->lock, flags);

	for (i = 0; i < nr_irqs; i++)
		irq_domain_set_info(domain, virq + i, pos + i,
				    &ltq_msi_pic_bottom_chip, priv,
				    handle_simple_irq, NULL, NULL);

	return 0;
}

static void ltq_msi_pic_domain_free(struct irq_domain *domain,
				    unsigned int virq, unsigned int nr_irqs)
{
	struct irq_data *data = irq_domain_get_irq_data(domain, virq);
	struct ltq_msi_pic *priv = irq_data_get_irq_chip_data(data);
	unsigned long flags;
	int i;

	raw_spin_lock_irqsave(&priv->lock, flags);
	for (i = 0; i < nr_irqs; i++)
		ltq_msi_pic_write_entry(priv, data->hwirq + i,
					LANTIQ_MSI_PIC_TABLE_INT_DISABLE);

	bitmap_release_region(priv->used, data->hwirq,
			      get_count_order(nr_irqs));
	raw_spin_unlock_irqrestore(&priv->lock, flags);
}

static const struct irq_domain_ops ltq_msi_pic_domain_ops = {
	.alloc	= ltq_msi_pic_domain_alloc,
	.free	= ltq_msi_pic_domain_free,
};

/*
 * One ICU line per PIC table entry in use, 1:1, nothing to poll:
 * just hand the matching inner-domain interrupt on.
 */
static void ltq_msi_pic_cascade(struct irq_desc *desc)
{
	struct ltq_msi_pic_line *line = irq_desc_get_handler_data(desc);
	struct irq_chip *chip = irq_desc_get_chip(desc);

	chained_irq_enter(chip, desc);
	generic_handle_domain_irq(line->priv->inner_domain, line->idx);
	chained_irq_exit(chip, desc);
}

static int __init ltq_msi_pic_of_init(struct device_node *node,
				      struct device_node *parent)
{
	struct ltq_msi_pic *priv;
	struct resource res;
	int i, ret, virq;

	priv = kzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	raw_spin_lock_init(&priv->lock);

	priv->pic_base = of_iomap(node, 0);
	if (!priv->pic_base) {
		pr_err("%pOF: failed to map the PIC registers\n", node);
		ret = -ENOMEM;
		goto err_free;
	}

	ret = of_address_to_resource(node, 1, &res);
	if (ret) {
		pr_err("%pOF: failed to get the MSI window\n", node);
		goto err_unmap;
	}
	priv->msi_addr = res.start;

	priv->nr_lines = of_irq_count(node);
	if (priv->nr_lines < 1 || priv->nr_lines > LANTIQ_MSI_NUM_LINES) {
		pr_err("%pOF: invalid number of interrupt lines (%d)\n",
		       node, priv->nr_lines);
		ret = -EINVAL;
		goto err_unmap;
	}

	priv->inner_domain = irq_domain_create_linear(NULL, priv->nr_lines,
						      &ltq_msi_pic_domain_ops,
						      priv);
	if (!priv->inner_domain) {
		pr_err("%pOF: failed to create the inner IRQ domain\n", node);
		ret = -ENOMEM;
		goto err_unmap;
	}

	priv->msi_domain = pci_msi_create_irq_domain(of_fwnode_handle(node),
						     &ltq_msi_pic_domain_info,
						     priv->inner_domain);
	if (!priv->msi_domain) {
		pr_err("%pOF: failed to create the MSI IRQ domain\n", node);
		ret = -ENOMEM;
		goto err_remove_inner;
	}

	for (i = 0; i < priv->nr_lines; i++) {
		virq = irq_of_parse_and_map(node, i);
		if (!virq) {
			pr_err("%pOF: failed to map ICU interrupt %d\n",
			       node, i);
			ret = -EINVAL;
			goto err_unmap_lines;
		}

		priv->lines[i].priv = priv;
		priv->lines[i].idx = i;
		priv->lines[i].virq = virq;
		irq_set_chained_handler_and_data(virq, ltq_msi_pic_cascade,
						 &priv->lines[i]);
	}

	/*
	 * No MMIO access yet: the PMU gate for this block is a clock
	 * that only gets registered at plat_time_init(), after
	 * init_IRQ(). ltq_msi_pic_hw_init() finishes the job before
	 * the PCIe RC driver probes at arch_initcall time.
	 */
	ltq_msi_pic = priv;

	pr_info("%pOF: %d MSI vectors, window at %pa\n", node,
		priv->nr_lines, &priv->msi_addr);

	return 0;

err_unmap_lines:
	while (--i >= 0) {
		irq_set_chained_handler_and_data(priv->lines[i].virq,
						 NULL, NULL);
		irq_dispose_mapping(priv->lines[i].virq);
	}
	irq_domain_remove(priv->msi_domain);
err_remove_inner:
	irq_domain_remove(priv->inner_domain);
err_unmap:
	iounmap(priv->pic_base);
err_free:
	kfree(priv);
	return ret;
}

/*
 * Keep the root port itself on INTx: if portdrv enables MSI on it,
 * the DWC core terminates inbound writes matching the root bridge
 * MSI capability address instead of forwarding them to the AHB,
 * and it wastes a PIC vector.
 */
static void ltq_msi_pic_quirk_rc_no_msi(struct pci_dev *pdev)
{
	if (ltq_msi_pic && pci_is_root_bus(pdev->bus) &&
	    pdev->hdr_type == PCI_HEADER_TYPE_BRIDGE)
		pdev->no_msi = 1;
}
DECLARE_PCI_FIXUP_EARLY(0x1bef, PCI_ANY_ID, ltq_msi_pic_quirk_rc_no_msi);

static int __init ltq_msi_pic_hw_init(void)
{
	struct ltq_msi_pic *priv = ltq_msi_pic;
	struct clk *clk;
	int i;

	if (!priv)
		return 0;

	/*
	 * The PMU gate is registered against the PCIe RC device name,
	 * not ours; take it the same way the RC driver takes its own
	 * gates.
	 */
	clk = clk_get_sys("1d900000.pcie", "msi");
	if (IS_ERR(clk)) {
		pr_err("lantiq-msi-pic: failed to get the PMU clock gate\n");
		return PTR_ERR(clk);
	}
	clk_enable(clk);

	/*
	 * Inbound (EP to AHB) traffic passes the RCU AHB byte-swapper
	 * (IFX_RCU_AHB_BE_PCIE_M, always enabled by the RC driver), so
	 * the PIC sees the message data byte-swapped from PCIe wire
	 * order and must be told to interpret it big-endian.
	 */
	iowrite32be(LANTIQ_MSI_PIC_ENDIAN_BIG,
		    priv->pic_base + LANTIQ_MSI_PIC_ENDIAN);

	for (i = 0; i < LANTIQ_MSI_PIC_TABLE_SZ; i++)
		ltq_msi_pic_write_entry(priv, i,
					LANTIQ_MSI_PIC_TABLE_INT_DISABLE);

	priv->hw_ready = true;

	return 0;
}
postcore_initcall(ltq_msi_pic_hw_init);

IRQCHIP_DECLARE(lantiq_msi_pic_xrx200, "lantiq,xrx200-msi-pic",
		ltq_msi_pic_of_init);
IRQCHIP_DECLARE(lantiq_msi_pic_xrx300, "lantiq,xrx300-msi-pic",
		ltq_msi_pic_of_init);
