// SPDX-License-Identifier: GPL-2.0
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/irqdomain.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_pci.h>
#include <linux/pci.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/resource.h>

#include "../../pci.h"

#include "pcie-designware.h"

#define APP_INT_STATUS		0x00
#define APP_INT_ENABLE		0x04
#define APP_CORE_CONFIG		0x1c
#define APP_PM_STATUS		0x20
#define APP_LINK_ACTIVE		BIT(18)
#define APP_LTSSM_STATE		GENMASK(9, 4)
#define APP_CFG_START		0x80
#define APP_CFG_END		0x84

#define INT_INTX_ASSERT(x)	BIT((x) * 2)
#define INT_INTX_ASSERT_MASK	(BIT(0) | BIT(2) | BIT(4) | BIT(6))
#define INT_MSI			BIT(8)
#define INT_LINK_UP		BIT(9)
#define INT_RADM_NONFATAL_ERR	BIT(12)
#define INT_RADM_FATAL_ERR	BIT(13)
#define INT_GM_COMPOSER_ERR	BIT(16)
#define INT_RADMX_COMPOSER_ERR	BIT(17)
#define INT_ELASTIC_OVF		BIT(18)
#define INT_ELASTIC_UNF		BIT(19)
#define INT_LINK_DOWN		BIT(22)
#define INT_ERR_MASK		(INT_RADM_NONFATAL_ERR | INT_RADM_FATAL_ERR | \
				 INT_GM_COMPOSER_ERR | \
				 INT_RADMX_COMPOSER_ERR | \
				 INT_ELASTIC_OVF | INT_ELASTIC_UNF)

#define CORE_CFG_LTSSM_EN	BIT(0)
#define CORE_CFG_AXI_UR_MASK	BIT(5)

#define APP_PORT_STRIDE		0x400
#define APP_PHYS_BASE		0xF00A0000
#define APP_CFG_WINDOW_LEN	0x1000
#define APP_MSI_BUS_BASE	0xf00a00c0
#define APP_CFG_POLL_US		10
#define APP_CFG_TIMEOUT_US	10000
#define RC_CFG_LIMIT		0x200
#define DWC_PRIVATE_REG_BASE	0x700

struct cortina_pcie_port {
	struct gpio_desc	*perst;
};

struct cortina_pcie {
	struct dw_pcie		pci;
	void __iomem		*app;
	struct clk		*clk;
	struct phy		*phy;
	struct reset_control	*reset;
	struct cortina_pcie_port	port;
	int			irq;
	u8			msi_cap;
	bool			msi_ready;
	bool			link_lost;
	bool			resetting;
	bool			dbi_blocked;
	u32			intx_enabled;
	struct irq_domain	*intx_domain;
	/* Serialize state snapshots and controller resets. */
	struct mutex		reset_lock;
	raw_spinlock_t		lock;
	resource_size_t		dbi_phys;
	int			index;
};

#define to_cortina_pcie(x)	container_of((x), struct cortina_pcie, pci)

static int cortina_pcie_port_init(struct cortina_pcie *cp)
{
	u32 value;
	int ret;

	writel(cp->dbi_phys, cp->app + APP_CFG_START);
	writel(cp->dbi_phys + APP_CFG_WINDOW_LEN - 1, cp->app + APP_CFG_END);
	ret = readl_poll_timeout(cp->app + APP_CFG_END, value,
				 value == cp->dbi_phys + APP_CFG_WINDOW_LEN - 1,
				 APP_CFG_POLL_US, APP_CFG_TIMEOUT_US);
	if (ret)
		return ret;
	writel(0, cp->app + APP_INT_ENABLE);
	writel(readl(cp->app + APP_INT_STATUS), cp->app + APP_INT_STATUS);
	return 0;
}

/* APP remains accessible after link loss, unlike the DBI port debug bank. */
static bool cortina_pcie_link_up(struct dw_pcie *pci)
{
	struct cortina_pcie *cp = to_cortina_pcie(pci);

	return !READ_ONCE(cp->link_lost) && !READ_ONCE(cp->resetting) &&
	       !!(readl(cp->app + APP_PM_STATUS) & APP_LINK_ACTIVE);
}

static enum dw_pcie_ltssm cortina_pcie_get_ltssm(struct dw_pcie *pci)
{
	struct cortina_pcie *cp = to_cortina_pcie(pci);

	return FIELD_GET(APP_LTSSM_STATE, readl(cp->app + APP_PM_STATUS));
}

static int cortina_pcie_start_link(struct dw_pcie *pci)
{
	struct cortina_pcie *cp = to_cortina_pcie(pci);
	u32 value;

	/* DesignWare calls this after programming the Root Port. */
	gpiod_set_value_cansleep(cp->port.perst, 0);
	msleep(PCIE_RESET_CONFIG_WAIT_MS);

	value = readl(cp->app + APP_CORE_CONFIG);
	value |= CORE_CFG_LTSSM_EN | CORE_CFG_AXI_UR_MASK;
	writel(value, cp->app + APP_CORE_CONFIG);
	return 0;
}

static void cortina_pcie_stop_link(struct dw_pcie *pci)
{
	struct cortina_pcie *cp = to_cortina_pcie(pci);
	unsigned long flags;
	u32 value;

	raw_spin_lock_irqsave(&cp->lock, flags);
	value = readl(cp->app + APP_INT_ENABLE) & ~INT_LINK_DOWN;
	writel(value, cp->app + APP_INT_ENABLE);
	value = readl(cp->app + APP_CORE_CONFIG);
	writel(value & ~CORE_CFG_LTSSM_EN, cp->app + APP_CORE_CONFIG);
	raw_spin_unlock_irqrestore(&cp->lock, flags);
}

static void cortina_pcie_irq_handler(struct irq_desc *desc)
{
	struct cortina_pcie *cp = irq_desc_get_handler_data(desc);
	struct irq_chip *chip = irq_desc_get_chip(desc);
	u32 status, clear;
	int i;

	chained_irq_enter(chip, desc);

	raw_spin_lock(&cp->lock);
	status = readl(cp->app + APP_INT_STATUS);
	status &= readl(cp->app + APP_INT_ENABLE);
	clear = status & ~INT_LINK_UP;
	if (status & INT_LINK_DOWN)
		clear |= INT_LINK_UP;
	writel(clear, cp->app + APP_INT_STATUS);
	if (status & INT_LINK_DOWN) {
		/* Stop configuration access until the controller is reprobed. */
		WRITE_ONCE(cp->link_lost, true);
		writel(0, cp->app + APP_INT_ENABLE);
	}
	raw_spin_unlock(&cp->lock);

	if (status & INT_LINK_DOWN) {
		dev_warn_ratelimited(cp->pci.dev, "link lost; controller reprobe required\n");
		goto out;
	}

	if (status & INT_ERR_MASK)
		dev_err_ratelimited(cp->pci.dev, "port %d: PCIe error, status %#x\n",
				    cp->index, status);

	for (i = 0; i < PCI_NUM_INTX; i++)
		if (status & INT_INTX_ASSERT(i))
			generic_handle_domain_irq(cp->intx_domain, i);
	if ((status & INT_MSI) && cp->msi_ready)
		dw_handle_msi_irq(&cp->pci.pp);

out:
	chained_irq_exit(chip, desc);
}

static void cortina_intx_mask(struct irq_data *d)
{
	struct cortina_pcie *cp = irq_data_get_irq_chip_data(d);
	u32 bit = INT_INTX_ASSERT(d->hwirq);
	unsigned long flags;

	raw_spin_lock_irqsave(&cp->lock, flags);
	cp->intx_enabled &= ~bit;
	if (!cp->resetting && !cp->link_lost)
		writel(readl(cp->app + APP_INT_ENABLE) & ~bit,
		       cp->app + APP_INT_ENABLE);
	raw_spin_unlock_irqrestore(&cp->lock, flags);
}

static void cortina_intx_unmask(struct irq_data *d)
{
	struct cortina_pcie *cp = irq_data_get_irq_chip_data(d);
	u32 bit = INT_INTX_ASSERT(d->hwirq);
	unsigned long flags;

	raw_spin_lock_irqsave(&cp->lock, flags);
	cp->intx_enabled |= bit;
	/* Do not undo link-loss or teardown masking from an INTx callback. */
	if (!cp->resetting && !cp->link_lost)
		writel(readl(cp->app + APP_INT_ENABLE) | bit,
		       cp->app + APP_INT_ENABLE);
	raw_spin_unlock_irqrestore(&cp->lock, flags);
}

static struct irq_chip cortina_intx_chip = {
	.name		= "cortina-INTx",
	.irq_mask	= cortina_intx_mask,
	.irq_unmask	= cortina_intx_unmask,
};

static int cortina_pcie_intx_map(struct irq_domain *domain, unsigned int irq,
				 irq_hw_number_t hwirq)
{
	irq_set_chip_and_handler(irq, &cortina_intx_chip, handle_level_irq);
	irq_set_chip_data(irq, domain->host_data);
	return 0;
}

static const struct irq_domain_ops cortina_intx_domain_ops = {
	.map = cortina_pcie_intx_map,
	.xlate = pci_irqd_intx_xlate,
};

static int cortina_pcie_init_irq_domain(struct cortina_pcie *cp)
{
	struct device *dev = cp->pci.dev;
	struct device_node *intc;
	struct fwnode_handle *fwnode;

	intc = of_get_child_by_name(dev->of_node, "interrupt-controller");
	if (!intc)
		return dev_err_probe(dev, -ENODEV, "no interrupt-controller child\n");

	fwnode = of_fwnode_handle(intc);
	cp->intx_domain = irq_domain_create_linear(fwnode, PCI_NUM_INTX,
						   &cortina_intx_domain_ops, cp);
	of_node_put(intc);
	if (!cp->intx_domain)
		return dev_err_probe(dev, -ENOMEM, "cannot create INTx domain\n");
	return 0;
}

static int cortina_pcie_rd_own_conf(struct pci_bus *bus, unsigned int devfn,
				    int where, int size, u32 *val)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(bus->sysdata);
	struct cortina_pcie *cp = to_cortina_pcie(pci);
	unsigned long flags;
	int ret;

	PCI_SET_ERROR_RESPONSE(val);
	if (PCI_SLOT(devfn))
		return PCIBIOS_DEVICE_NOT_FOUND;
	if (where < 0 || (size != 1 && size != 2 && size != 4) ||
	    (where & (size - 1)))
		return PCIBIOS_BAD_REGISTER_NUMBER;
	raw_spin_lock_irqsave(&cp->lock, flags);
	if (cp->link_lost || cp->resetting) {
		ret = PCIBIOS_DEVICE_NOT_FOUND;
	} else if (where >= RC_CFG_LIMIT || size > RC_CFG_LIMIT - where) {
		*val = 0;
		ret = PCIBIOS_SUCCESSFUL;
	} else {
		ret = pci_generic_config_read(bus, devfn, where, size, val);
	}
	raw_spin_unlock_irqrestore(&cp->lock, flags);
	return ret;
}

static int cortina_pcie_wr_own_conf(struct pci_bus *bus, unsigned int devfn,
				    int where, int size, u32 val)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(bus->sysdata);
	struct cortina_pcie *cp = to_cortina_pcie(pci);
	unsigned long flags;
	int ret;

	if (PCI_SLOT(devfn))
		return PCIBIOS_DEVICE_NOT_FOUND;
	if (where < 0 || (size != 1 && size != 2 && size != 4) ||
	    (where & (size - 1)))
		return PCIBIOS_BAD_REGISTER_NUMBER;
	raw_spin_lock_irqsave(&cp->lock, flags);
	if (cp->link_lost || cp->resetting)
		ret = PCIBIOS_DEVICE_NOT_FOUND;
	else if (where >= RC_CFG_LIMIT || size > RC_CFG_LIMIT - where)
		ret = PCIBIOS_SUCCESSFUL;
	else
		ret = pci_generic_config_write(bus, devfn, where, size, val);
	raw_spin_unlock_irqrestore(&cp->lock, flags);
	return ret;
}

static struct pci_ops cortina_own_pci_ops = {
	.map_bus	= dw_pcie_own_conf_map_bus,
	.read		= cortina_pcie_rd_own_conf,
	.write		= cortina_pcie_wr_own_conf,
};

static void __iomem *cortina_reset_map_bus(struct pci_bus *bus,
					   unsigned int devfn, int where)
{
	return NULL;
}

static struct pci_ops cortina_reset_pci_ops = {
	.map_bus	= cortina_reset_map_bus,
	.read		= pci_generic_config_read,
	.write		= pci_generic_config_write,
};

static void cortina_pcie_program_msi(struct dw_pcie_rp *pp)
{
	struct cortina_pcie *cp = to_cortina_pcie(to_dw_pcie_from_pp(pp));
	unsigned long flags;
	u32 ctrl, offset;

	raw_spin_lock_irqsave(&pp->lock, flags);
	for (ctrl = 0; ctrl < pp->num_vectors / MAX_MSI_IRQS_PER_CTRL; ctrl++) {
		offset = ctrl * MSI_REG_CTRL_BLOCK_SIZE;
		dw_pcie_writel_dbi(&cp->pci, PCIE_MSI_INTR0_MASK + offset,
				   pp->irq_mask[ctrl]);
		dw_pcie_writel_dbi(&cp->pci, PCIE_MSI_INTR0_ENABLE + offset,
				   ~0);
	}
	dw_pcie_writel_dbi(&cp->pci, PCIE_MSI_ADDR_LO, lower_32_bits(pp->msi_data));
	dw_pcie_writel_dbi(&cp->pci, PCIE_MSI_ADDR_HI, upper_32_bits(pp->msi_data));
	raw_spin_unlock_irqrestore(&pp->lock, flags);
}

static void cortina_pcie_enable_msi_receiver(struct cortina_pcie *cp)
{
	struct dw_pcie *pci = &cp->pci;
	u16 reg = cp->msi_cap + PCI_MSI_FLAGS;
	u16 flags;

	/*
	 * The Root Port MSI Enable bit gates the receiver. Keep the receiver
	 * enabled and hide the capability so the PCI core does not clear it
	 * during enumeration or allocate Root Port interrupts from it.
	 */
	flags = dw_pcie_readw_dbi(pci, reg);
	dw_pcie_writew_dbi(pci, reg, flags | PCI_MSI_FLAGS_ENABLE);
	dw_pcie_remove_capability(pci, PCI_CAP_ID_MSI);
	dw_pcie_remove_capability(pci, PCI_CAP_ID_MSIX);
}

/*
 * A standard hot reset can leave the CS7542 DBI aperture inaccessible
 * until the controller is reset, even after APP reports Link Active.
 * Send the downstream reset and reinitialize only this controller.
 */
static int cortina_pcie_reset_root_port(struct pci_host_bridge *bridge,
					struct pci_dev *root)
{
	struct dw_pcie_rp *pp = bridge->bus->sysdata;
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct cortina_pcie *cp = to_cortina_pcie(pci);
	struct pci_ops *saved_ops;
	unsigned long flags;
	u32 mask, status;
	u16 control;
	int ret;

	mutex_lock(&cp->reset_lock);
	if (READ_ONCE(cp->link_lost)) {
		ret = -ENOLINK;
		goto unlock_reset;
	}

	/* The PCI core restores the Root Port state after the callback. */
	ret = pci_save_state(root);
	if (ret)
		goto unlock_reset;

	raw_spin_lock_irqsave(&cp->lock, flags);
	if (cp->link_lost) {
		raw_spin_unlock_irqrestore(&cp->lock, flags);
		ret = -ENOLINK;
		goto unlock_reset;
	}
	WRITE_ONCE(cp->resetting, true);
	mask = readl(cp->app + APP_INT_ENABLE) & ~INT_INTX_ASSERT_MASK;
	writel(0, cp->app + APP_INT_ENABLE);
	readl(cp->app + APP_INT_ENABLE);
	raw_spin_unlock_irqrestore(&cp->lock, flags);

	synchronize_irq(cp->irq);
	/* Drain in-flight PCI config access before resetting the DBI aperture. */
	saved_ops = pci_bus_set_ops(root->bus, &cortina_reset_pci_ops);
	raw_spin_lock_irqsave(&cp->lock, flags);
	cp->dbi_blocked = true;
	raw_spin_unlock_irqrestore(&cp->lock, flags);
	if (!(readl(cp->app + APP_PM_STATUS) & APP_LINK_ACTIVE)) {
		ret = -ENOLINK;
		goto finish;
	}
	control = readw(pci->dbi_base + PCI_BRIDGE_CONTROL);
	writew(control | PCI_BRIDGE_CTL_BUS_RESET,
	       pci->dbi_base + PCI_BRIDGE_CONTROL);
	/* PCI requires at least 1 ms assertion time for secondary bus reset. */
	usleep_range(2000, 3000);
	writew(control & ~PCI_BRIDGE_CTL_BUS_RESET,
	       pci->dbi_base + PCI_BRIDGE_CONTROL);

	cortina_pcie_stop_link(pci);
	ret = reset_control_assert(cp->reset);
	if (ret)
		goto finish;
	usleep_range(10000, 12000);
	ret = reset_control_deassert(cp->reset);
	if (ret)
		goto finish;
	usleep_range(10000, 12000);

	cortina_pcie_stop_link(pci);
	ret = cortina_pcie_port_init(cp);
	if (ret)
		goto finish;
	/* Internal DBI is ready. External config stays blocked until link-up. */
	raw_spin_lock_irqsave(&cp->lock, flags);
	cp->dbi_blocked = false;
	raw_spin_unlock_irqrestore(&cp->lock, flags);
	ret = dw_pcie_setup_rc(pp);
	if (ret)
		goto finish;

	if (cp->msi_ready) {
		cortina_pcie_program_msi(pp);
		cortina_pcie_enable_msi_receiver(cp);
	}

	ret = cortina_pcie_start_link(pci);
	if (ret)
		goto finish;
	ret = readl_poll_timeout(cp->app + APP_PM_STATUS, status,
				 status & APP_LINK_ACTIVE,
				 USEC_PER_MSEC, USEC_PER_SEC);
finish:
	pci_bus_set_ops(root->bus, saved_ops);
	raw_spin_lock_irqsave(&cp->lock, flags);
	if (!ret) {
		writel(INT_LINK_DOWN | INT_LINK_UP, cp->app + APP_INT_STATUS);
		if (cp->link_lost ||
		    !(readl(cp->app + APP_PM_STATUS) & APP_LINK_ACTIVE))
			ret = -ENOLINK;
	}
	if (ret)
		WRITE_ONCE(cp->link_lost, true);
	cp->dbi_blocked = false;
	WRITE_ONCE(cp->resetting, false);
	if (!ret)
		writel(mask | cp->intx_enabled, cp->app + APP_INT_ENABLE);
	raw_spin_unlock_irqrestore(&cp->lock, flags);

unlock_reset:
	mutex_unlock(&cp->reset_lock);
	return ret;
}

static int cortina_pcie_host_init(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);

	if (pp->ecam_enabled)
		return dev_err_probe(pci->dev, -EOPNOTSUPP, "ECAM is unsupported\n");

	pp->bridge->ops = &cortina_own_pci_ops;
	pp->bridge->reset_root_port = cortina_pcie_reset_root_port;
	return 0;
}

static void cortina_pcie_host_post_init(struct dw_pcie_rp *pp)
{
	struct cortina_pcie *cp = to_cortina_pcie(to_dw_pcie_from_pp(pp));
	unsigned long flags;
	u32 mask;

	guard(mutex)(&cp->reset_lock);

	/* Ignore Link Down events latched during initial link training. */
	raw_spin_lock_irqsave(&cp->lock, flags);
	writel(INT_LINK_DOWN, cp->app + APP_INT_STATUS);
	if (!cp->link_lost && (readl(cp->app + APP_PM_STATUS) & APP_LINK_ACTIVE)) {
		mask = readl(cp->app + APP_INT_ENABLE) | INT_LINK_DOWN;
		writel(mask, cp->app + APP_INT_ENABLE);
	}
	raw_spin_unlock_irqrestore(&cp->lock, flags);
}

static int cortina_pcie_msi_init(struct dw_pcie_rp *pp)
{
	struct cortina_pcie *cp = to_cortina_pcie(to_dw_pcie_from_pp(pp));
	struct resource_entry *win;
	u64 msi_addr = APP_MSI_BUS_BASE + cp->index * APP_PORT_STRIDE;
	u32 mask;
	int ret;

	/*
	 * iMSI-RX matches the PCI bus address before AXI translation. Keep the
	 * vendor-reserved bus token; it is not a CPU/DMA destination address.
	 */
	resource_list_for_each_entry(win, &pp->bridge->windows) {
		if (resource_type(win->res) == IORESOURCE_MEM &&
		    msi_addr >= win->res->start - win->offset &&
		    msi_addr <= win->res->end - win->offset)
			return dev_err_probe(cp->pci.dev, -EINVAL,
					     "MSI token overlaps a PCI memory window\n");
	}

	cp->msi_cap = dw_pcie_find_capability(&cp->pci, PCI_CAP_ID_MSI);
	if (!cp->msi_cap)
		return dev_err_probe(cp->pci.dev, -ENODEV, "missing MSI receiver gate\n");

	/* The application IRQ multiplexes MSI and INTx; chain it once. */
	pp->msi_irq[0] = -ENODEV;
	ret = dw_pcie_msi_host_init(pp);
	if (ret)
		return ret;

	pp->msi_data = msi_addr;
	/* This custom hook owns setup and teardown of the shared receiver. */
	cortina_pcie_program_msi(pp);
	cortina_pcie_enable_msi_receiver(cp);
	cp->msi_ready = true;
	mask = readl(cp->app + APP_INT_ENABLE) | INT_MSI;
	writel(mask, cp->app + APP_INT_ENABLE);
	return 0;
}

static void cortina_pcie_quiesce(struct cortina_pcie *cp)
{
	unsigned long flags;

	/* Serialize with config/DBI MMIO and prevent interrupt re-enables. */
	raw_spin_lock_irqsave(&cp->lock, flags);
	WRITE_ONCE(cp->link_lost, true);
	writel(0, cp->app + APP_INT_ENABLE);
	readl(cp->app + APP_INT_ENABLE);
	raw_spin_unlock_irqrestore(&cp->lock, flags);
	/* The custom chained handler can still be dispatching MSI or INTx. */
	synchronize_irq(cp->irq);
}

static void cortina_pcie_remove_irq_domain(struct cortina_pcie *cp)
{
	unsigned int i;

	irq_set_chained_handler_and_data(cp->irq, NULL, NULL);
	synchronize_irq(cp->irq);
	for (i = 0; i < PCI_NUM_INTX; i++)
		irq_dispose_mapping(irq_find_mapping(cp->intx_domain, i));
	irq_domain_remove(cp->intx_domain);
}

static void cortina_pcie_host_deinit(struct dw_pcie_rp *pp)
{
	struct cortina_pcie *cp = to_cortina_pcie(to_dw_pcie_from_pp(pp));

	/* Endpoints have stopped; drain the shared IRQ before freeing domains. */
	cortina_pcie_quiesce(cp);
	if (cp->msi_ready) {
		cp->msi_ready = false;
		dw_pcie_free_msi(pp);
		pp->irq_domain = NULL;
	}
}

static const struct dw_pcie_host_ops cortina_pcie_host_ops = {
	.init		= cortina_pcie_host_init,
	.post_init	= cortina_pcie_host_post_init,
	.deinit		= cortina_pcie_host_deinit,
	.msi_init	= cortina_pcie_msi_init,
};

/*
 * Standard RC configuration above 512 bytes wedges the CS7542 bus.
 * The DesignWare private register bank at 0x700 remains accessible.
 * The lock serializes MMIO against the link-loss IRQ latch, not against
 * physical link loss itself. The latch is a conservative no-retrain
 * policy, not evidence that the RC requires a live downstream link.
 */
static u32 cortina_pcie_read_dbi(struct dw_pcie *pci, void __iomem *base,
				 u32 reg, size_t size)
{
	struct cortina_pcie *cp = to_cortina_pcie(pci);
	unsigned long flags;
	u32 value = 0;

	/* Zero also makes the iATU enable poll fail after link loss. */
	raw_spin_lock_irqsave(&cp->lock, flags);
	if (!cp->link_lost && !cp->dbi_blocked &&
	    !(base == pci->dbi_base && reg < DWC_PRIVATE_REG_BASE &&
	      reg + size > RC_CFG_LIMIT))
		dw_pcie_read(base + reg, size, &value);
	raw_spin_unlock_irqrestore(&cp->lock, flags);
	return value;
}

static void cortina_pcie_write_dbi(struct dw_pcie *pci, void __iomem *base,
				   u32 reg, size_t size, u32 value)
{
	struct cortina_pcie *cp = to_cortina_pcie(pci);
	unsigned long flags;

	raw_spin_lock_irqsave(&cp->lock, flags);
	if (!cp->link_lost && !cp->dbi_blocked &&
	    !(base == pci->dbi_base && reg < DWC_PRIVATE_REG_BASE &&
	      reg + size > RC_CFG_LIMIT))
		dw_pcie_write(base + reg, size, value);
	raw_spin_unlock_irqrestore(&cp->lock, flags);
}

static const struct dw_pcie_ops cortina_dw_pcie_ops = {
	.read_dbi = cortina_pcie_read_dbi,
	.write_dbi = cortina_pcie_write_dbi,
	.link_up = cortina_pcie_link_up,
	.get_ltssm = cortina_pcie_get_ltssm,
	.start_link = cortina_pcie_start_link,
	.stop_link = cortina_pcie_stop_link,
};

static void cortina_pcie_power_off(struct cortina_pcie *cp)
{
	gpiod_set_value_cansleep(cp->port.perst, 1);
	reset_control_assert(cp->reset);
	phy_power_off(cp->phy);
	phy_exit(cp->phy);
	clk_disable_unprepare(cp->clk);
}

static int cortina_pcie_parse_port(struct cortina_pcie *cp)
{
	struct device *dev = cp->pci.dev;
	struct gpio_desc *perst;
	struct fwnode_handle *fwnode;
	bool found = false;

	/* CS7542 has one Root Port per controller; keep PERST# per port. */
	for_each_available_child_of_node_scoped(dev->of_node, node) {
		if (!of_device_is_compatible(node, "pciclass,0604"))
			continue;
		if (found || of_pci_get_devfn(node) != 0)
			return dev_err_probe(dev, -EINVAL,
					     "expected one Root Port at devfn 0\n");
		found = true;
		/* A port without PERST# must also work with GPIOLIB disabled. */
		if (!of_find_property(node, "reset-gpios", NULL))
			continue;

		fwnode = of_fwnode_handle(node);
		perst = devm_fwnode_gpiod_get(dev, fwnode, "reset",
					      GPIOD_OUT_HIGH, "PERST#");
		if (IS_ERR(perst)) {
			if (PTR_ERR(perst) != -ENOENT)
				return dev_err_probe(dev,
						     PTR_ERR(perst),
						     "PERST# GPIO\n");
			perst = NULL;
		}
		cp->port.perst = perst;
	}

	if (!found)
		return dev_err_probe(dev, -ENODEV, "missing Root Port node\n");

	return 0;
}

static int cortina_pcie_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cortina_pcie *cp;
	struct dw_pcie *pci;
	struct resource *res;
	int ret;

	cp = devm_kzalloc(dev, sizeof(*cp), GFP_KERNEL);
	if (!cp)
		return -ENOMEM;

	pci = &cp->pci;
	pci->dev = dev;
	pci->ops = &cortina_dw_pcie_ops;
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "dbi");
	if (!res)
		return -EINVAL;

	cp->dbi_phys = res->start;
	cp->app = devm_platform_ioremap_resource_byname(pdev, "app");
	if (IS_ERR(cp->app))
		return PTR_ERR(cp->app);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "app");
	if (res->start < APP_PHYS_BASE ||
	    (res->start - APP_PHYS_BASE) % APP_PORT_STRIDE ||
	    (res->start - APP_PHYS_BASE) / APP_PORT_STRIDE >= 3)
		return -EINVAL;

	cp->index = (res->start - APP_PHYS_BASE) / APP_PORT_STRIDE;
	mutex_init(&cp->reset_lock);
	raw_spin_lock_init(&cp->lock);
	cp->clk = devm_clk_get(dev, NULL);
	if (IS_ERR(cp->clk))
		return dev_err_probe(dev, PTR_ERR(cp->clk), "controller clock\n");

	cp->reset = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(cp->reset))
		return dev_err_probe(dev, PTR_ERR(cp->reset), "controller reset\n");

	cp->phy = devm_phy_get(dev, NULL);
	if (IS_ERR(cp->phy))
		return dev_err_probe(dev, PTR_ERR(cp->phy), "SerDes\n");

	ret = cortina_pcie_parse_port(cp);
	if (ret)
		return ret;

	cp->irq = platform_get_irq(pdev, 0);
	if (cp->irq < 0)
		return cp->irq;

	/* Hold the endpoint and core in reset while stabilizing the PHY. */
	ret = reset_control_assert(cp->reset);
	if (ret)
		return ret;

	ret = clk_prepare_enable(cp->clk);
	if (ret)
		return ret;

	ret = phy_init(cp->phy);
	if (ret)
		goto disable_clk;

	ret = phy_set_mode(cp->phy, PHY_MODE_PCIE);
	if (ret)
		goto exit_phy;

	ret = phy_power_on(cp->phy);
	if (ret)
		goto exit_phy;

	/* The controller has remained asserted throughout PHY setup. */
	usleep_range(10000, 12000);
	ret = reset_control_deassert(cp->reset);
	if (ret)
		goto power_off;
	usleep_range(10000, 12000);

	writel(0, cp->app + APP_INT_ENABLE);
	cortina_pcie_stop_link(pci);
	writel(readl(cp->app + APP_INT_STATUS), cp->app + APP_INT_STATUS);
	ret = cortina_pcie_port_init(cp);
	if (ret)
		goto power_off;

	ret = cortina_pcie_init_irq_domain(cp);
	if (ret)
		goto power_off;

	irq_set_chained_handler_and_data(cp->irq, cortina_pcie_irq_handler, cp);
	writel(INT_ERR_MASK, cp->app + APP_INT_ENABLE);
	pci->pp.ops = &cortina_pcie_host_ops;
	ret = dw_pcie_host_init(&pci->pp);
	if (ret)
		goto remove_irq_domain;

	platform_set_drvdata(pdev, cp);
	return 0;

remove_irq_domain:
	cortina_pcie_quiesce(cp);
	cortina_pcie_remove_irq_domain(cp);
power_off:
	gpiod_set_value_cansleep(cp->port.perst, 1);
	reset_control_assert(cp->reset);
	phy_power_off(cp->phy);
exit_phy:
	phy_exit(cp->phy);
disable_clk:
	reset_control_assert(cp->reset);
	clk_disable_unprepare(cp->clk);
	return dev_err_probe(dev, ret, "host initialization\n");
}

static void cortina_pcie_remove(struct platform_device *pdev)
{
	struct cortina_pcie *cp = platform_get_drvdata(pdev);

	dw_pcie_host_deinit(&cp->pci.pp);
	cortina_pcie_remove_irq_domain(cp);
	cortina_pcie_power_off(cp);
}

static void cortina_pcie_shutdown(struct platform_device *pdev)
{
	struct cortina_pcie *cp = platform_get_drvdata(pdev);

	guard(mutex)(&cp->reset_lock);
	cortina_pcie_quiesce(cp);
	cortina_pcie_stop_link(&cp->pci);
	gpiod_set_value_cansleep(cp->port.perst, 1);
	reset_control_assert(cp->reset);
}

static const struct of_device_id cortina_pcie_of_match[] = {
	{ .compatible = "cortina,cs7542-pcie" },
	{ }
};
MODULE_DEVICE_TABLE(of, cortina_pcie_of_match);

static struct platform_driver cortina_pcie_driver = {
	.probe = cortina_pcie_probe,
	.remove = cortina_pcie_remove,
	.shutdown = cortina_pcie_shutdown,
	.driver = {
		.name = "cs7542-pcie",
		.of_match_table = cortina_pcie_of_match,
	},
};
module_platform_driver(cortina_pcie_driver);

MODULE_DESCRIPTION("Cortina Systems CS7542 PCIe host controller");
MODULE_LICENSE("GPL");
