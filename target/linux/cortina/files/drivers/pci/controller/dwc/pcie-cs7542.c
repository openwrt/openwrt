// SPDX-License-Identifier: GPL-2.0
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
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
#include <linux/reboot.h>
#include <linux/reset.h>
#include <linux/slab.h>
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
	struct device_node	*perst_provider;
	struct reset_control	*perst;
	bool			perst_deasserted;
};

struct cortina_pcie_link {
	struct device		*dev;
	struct clk		*clk;
	struct phy		*phy;
	struct reset_control	*reset;
	struct cortina_pcie_port	port;
	u8			msi_cap;
	bool			lost;
};

struct cortina_pcie {
	struct dw_pcie		pci;
	void __iomem		*app;
	struct cortina_pcie_link *link;
	/* Only used by probe unwind and removal, never by a port reset. */
	bool			park_link;
	bool			removing;
	bool			in_reset;
	bool			monitor_link;
	int			irq;
	bool			msi_ready;
	bool			link_lost;
	bool			physical_link_lost;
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

/*
 * Both Wi-Fi ports on Almond+ share PERST# with the USB host.
 * Keep one slot per Wi-Fi port. Parked links hold no mappings,
 * IRQs, or PCI objects from their previous host binding.
 */
static DEFINE_MUTEX(parked_link_lock);
static struct cortina_pcie_link *parked_links[2];
static bool stopping;

/* The last assert and the first deassert can drive the same GPIO. */
static DEFINE_MUTEX(perst_lock);

static int cortina_pcie_link_serdes(struct device *dev)
{
	struct device_node *np __free(device_node) = of_parse_phandle(dev->of_node, "phys", 0);

	if (!of_device_is_available(np) || !of_device_is_compatible(np, "cortina,cs7542-serdes"))
		return dev_err_probe(dev, -EINVAL, "missing CS7542 SerDes\n");

	struct device *serdes __free(put_device) =
		bus_find_device_by_of_node(&platform_bus_type, np);

	if (!serdes)
		return -EPROBE_DEFER;

	/*
	 * The SerDes is a separate platform device. Wait for its device
	 * lock here. Contention alone does not trigger deferred probing.
	 * Unbind can drop this lock while detaching consumers.
	 */
	guard(device)(serdes);
	if (!device_link_supplier_ready(serdes))
		return -EPROBE_DEFER;

	if (!device_link_add(dev, serdes, DL_FLAG_AUTOREMOVE_CONSUMER))
		return dev_err_probe(dev, -EINVAL, "cannot link SerDes provider\n");

	return 0;
}

static bool cortina_pcie_keep_link(struct cortina_pcie *cp)
{
	return cp->index < ARRAY_SIZE(parked_links) &&
	       of_machine_is_compatible("securifi,almondplus");
}

static int cortina_pcie_port_init(struct cortina_pcie *cp, bool retained)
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
	value = readl(cp->app + APP_INT_STATUS);
	if (retained)
		value &= ~INT_LINK_DOWN;
	writel(value, cp->app + APP_INT_STATUS);
	return 0;
}

/* Check the latch last so a recovered link cannot hide a prior loss. */
static bool cortina_pcie_link_active(struct cortina_pcie *cp)
{
	lockdep_assert_held(&cp->lock);

	if (!(readl(cp->app + APP_PM_STATUS) & APP_LINK_ACTIVE))
		return false;

	return !cp->monitor_link ||
		!(readl(cp->app + APP_INT_STATUS) & INT_LINK_DOWN);
}

/* Start monitoring only once the link has actually trained. */
static bool cortina_pcie_monitor_link(struct cortina_pcie *cp)
{
	u32 mask;

	lockdep_assert_held(&cp->lock);

	if (!cp->monitor_link) {
		/* Ignore stale events from first training, never a retained loss. */
		writel(INT_LINK_DOWN, cp->app + APP_INT_STATUS);
		if (!cortina_pcie_link_active(cp))
			return false;
		cp->monitor_link = true;
	}

	mask = readl(cp->app + APP_INT_ENABLE) | INT_LINK_DOWN;
	writel(mask, cp->app + APP_INT_ENABLE);
	return true;
}

static bool cortina_pcie_link_up(struct dw_pcie *pci)
{
	struct cortina_pcie *cp = to_cortina_pcie(pci);

	guard(raw_spinlock_irqsave)(&cp->lock);
	if (cp->link_lost || cp->resetting)
		return false;

	/* A rescan may be the first observation of a working link. */
	if (!cp->monitor_link && !cortina_pcie_monitor_link(cp))
		return false;

	return cortina_pcie_link_active(cp);
}

static enum dw_pcie_ltssm cortina_pcie_get_ltssm(struct dw_pcie *pci)
{
	struct cortina_pcie *cp = to_cortina_pcie(pci);

	guard(raw_spinlock_irqsave)(&cp->lock);
	if (cp->resetting || cp->link_lost)
		return DW_PCIE_LTSSM_UNKNOWN;

	/* A lost, previously trained link is not an empty slot. */
	if (cp->monitor_link && !cortina_pcie_link_active(cp))
		return DW_PCIE_LTSSM_UNKNOWN;

	return FIELD_GET(APP_LTSSM_STATE, readl(cp->app + APP_PM_STATUS));
}

static void cortina_pcie_assert_perst(struct cortina_pcie_link *link)
{
	struct cortina_pcie_port *port = &link->port;
	int ret;

	guard(mutex)(&perst_lock);
	if (!port->perst_deasserted)
		return;

	ret = reset_control_assert(port->perst);
	if (ret)
		dev_warn(link->dev, "failed to assert PERST#: %d\n", ret);
	else
		port->perst_deasserted = false;
}

static int cortina_pcie_deassert_perst(struct cortina_pcie_port *port)
{
	int ret;

	guard(mutex)(&perst_lock);
	if (!port->perst || port->perst_deasserted)
		return 0;

	ret = reset_control_deassert(port->perst);
	if (!ret)
		port->perst_deasserted = true;

	return ret;
}

static int cortina_pcie_train_link(struct cortina_pcie *cp)
{
	u32 value;
	int ret;

	ret = cortina_pcie_deassert_perst(&cp->link->port);
	if (ret)
		return ret;

	msleep(PCIE_RESET_CONFIG_WAIT_MS);

	value = readl(cp->app + APP_CORE_CONFIG);
	value |= CORE_CFG_LTSSM_EN | CORE_CFG_AXI_UR_MASK;
	writel(value, cp->app + APP_CORE_CONFIG);
	return 0;
}

static int cortina_pcie_start_link(struct dw_pcie *pci)
{
	struct cortina_pcie *cp = to_cortina_pcie(pci);

	/* Never retrain a retained link after a physical disconnect. */
	if (cp->monitor_link)
		return -ENOLINK;

	return cortina_pcie_train_link(cp);
}

static void cortina_pcie_disable_ltssm(struct cortina_pcie *cp)
{
	u32 value;

	guard(raw_spinlock_irqsave)(&cp->lock);
	if (cp->in_reset)
		return;

	value = readl(cp->app + APP_INT_ENABLE) & ~INT_LINK_DOWN;
	writel(value, cp->app + APP_INT_ENABLE);
	value = readl(cp->app + APP_CORE_CONFIG);
	writel(value & ~CORE_CFG_LTSSM_EN, cp->app + APP_CORE_CONFIG);
}

static void cortina_pcie_stop_link(struct dw_pcie *pci)
{
	struct cortina_pcie *cp = to_cortina_pcie(pci);

	/*
	 * Host teardown reaches stop_link after the last rescan. A failed
	 * first probe may also have trained the endpoint before unwinding.
	 */
	if (cortina_pcie_keep_link(cp)) {
		guard(raw_spinlock_irqsave)(&cp->lock);

		cp->park_link = cp->link_lost || cp->monitor_link ||
				cortina_pcie_monitor_link(cp);
	}

	if (!cp->park_link)
		cortina_pcie_disable_ltssm(cp);
}

static irqreturn_t cortina_pcie_irq_handler(int irq, void *data)
{
	struct cortina_pcie *cp = data;
	u32 status, clear;
	int i;

	raw_spin_lock(&cp->lock);
	if (cp->in_reset) {
		raw_spin_unlock(&cp->lock);
		return IRQ_NONE;
	}
	status = readl(cp->app + APP_INT_STATUS);
	status &= readl(cp->app + APP_INT_ENABLE);
	if (!status) {
		raw_spin_unlock(&cp->lock);
		return IRQ_NONE;
	}
	/* Leave INTx latched until the child can handle the assertion. */
	clear = status & ~(INT_LINK_UP | INT_INTX_ASSERT_MASK);
	if (status & INT_LINK_DOWN)
		clear |= INT_LINK_UP;
	writel(clear, cp->app + APP_INT_STATUS);
	if (status & INT_LINK_DOWN) {
		/* Block configuration access even across a retained rebind. */
		cp->physical_link_lost = true;
		WRITE_ONCE(cp->link_lost, true);
		writel(0, cp->app + APP_INT_ENABLE);
	}
	raw_spin_unlock(&cp->lock);

	if (status & INT_LINK_DOWN) {
		dev_warn_ratelimited(cp->pci.dev, "link lost, configuration access blocked\n");
		return IRQ_HANDLED;
	}

	if (status & INT_ERR_MASK)
		dev_err_ratelimited(cp->pci.dev, "port %d: PCIe error, status %#x\n",
				    cp->index, status);

	for (i = 0; i < PCI_NUM_INTX; i++)
		if (status & INT_INTX_ASSERT(i))
			generic_handle_domain_irq(cp->intx_domain, i);
	if ((status & INT_MSI) && READ_ONCE(cp->msi_ready))
		dw_handle_msi_irq(&cp->pci.pp);

	return IRQ_HANDLED;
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

static void cortina_intx_ack(struct irq_data *d)
{
	struct cortina_pcie *cp = irq_data_get_irq_chip_data(d);
	unsigned long flags;

	/*
	 * handle_level_irq() masks and acknowledges even a lazily disabled
	 * line. Keep the assertion pending in hardware in that case, since
	 * the IRQ core does not replay level interrupts on enable.
	 */
	if (irqd_irq_disabled(d))
		return;

	raw_spin_lock_irqsave(&cp->lock, flags);
	if (!cp->resetting && !cp->link_lost)
		writel(INT_INTX_ASSERT(d->hwirq), cp->app + APP_INT_STATUS);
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
	.irq_ack	= cortina_intx_ack,
	.irq_mask	= cortina_intx_mask,
	.irq_unmask	= cortina_intx_unmask,
};

static int cortina_pcie_intx_map(struct irq_domain *domain, unsigned int irq,
				 irq_hw_number_t hwirq)
{
	irq_set_status_flags(irq, IRQ_LEVEL);
	irq_set_chip_and_handler(irq, &cortina_intx_chip, handle_level_irq);
	irq_set_chip_data(irq, domain->host_data);
	return 0;
}

static const struct irq_domain_ops cortina_intx_domain_ops = {
	.map = cortina_pcie_intx_map,
	.xlate = pci_irqd_intx_xlate,
};

static int cortina_pcie_irq_domain_init(struct irq_domain *domain)
{
	struct cortina_pcie *cp = domain->host_data;
	int ret;

	cp->intx_domain = domain;
	/* The parent dispatches child interrupts in hard IRQ context. */
	ret = request_irq(cp->irq, cortina_pcie_irq_handler, IRQF_NO_THREAD,
			  dev_name(cp->pci.dev), cp);
	if (ret)
		cp->intx_domain = NULL;

	return ret;
}

static void cortina_pcie_irq_domain_exit(struct irq_domain *domain)
{
	struct cortina_pcie *cp = domain->host_data;
	unsigned int i;

	free_irq(cp->irq, cp);
	for (i = 0; i < PCI_NUM_INTX; i++)
		irq_dispose_mapping(irq_find_mapping(domain, i));
}

static int cortina_pcie_init_irq_domain(struct cortina_pcie *cp)
{
	struct device *dev = cp->pci.dev;
	struct irq_domain_info info = {
		.size		= PCI_NUM_INTX,
		.hwirq_max	= PCI_NUM_INTX,
		.ops		= &cortina_intx_domain_ops,
		.host_data	= cp,
		.init		= cortina_pcie_irq_domain_init,
		.exit		= cortina_pcie_irq_domain_exit,
	};
	struct irq_domain *domain;
	struct device_node *intc __free(device_node) =
		of_get_child_by_name(dev->of_node, "interrupt-controller");

	if (!of_device_is_available(intc))
		return dev_err_probe(dev, -ENODEV, "no available interrupt-controller\n");

	info.fwnode = of_fwnode_handle(intc);
	domain = irq_domain_instantiate(&info);
	if (IS_ERR(domain))
		return dev_err_probe(dev, PTR_ERR(domain), "cannot initialize INTx domain\n");
	return 0;
}

static bool cortina_pcie_valid_access(int where, int size)
{
	if (where < 0)
		return false;

	/* Only naturally aligned byte, halfword and word accesses are valid. */
	if (size != 1 && size != 2 && size != 4)
		return false;

	return IS_ALIGNED(where, size);
}

static int cortina_pcie_rd_own_conf(struct pci_bus *bus, unsigned int devfn,
				    int where, int size, u32 *val)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(bus->sysdata);
	struct cortina_pcie *cp = to_cortina_pcie(pci);
	unsigned long flags;
	int ret;

	PCI_SET_ERROR_RESPONSE(val);
	if (devfn != PCI_DEVFN(0, 0))
		return PCIBIOS_DEVICE_NOT_FOUND;
	if (!cortina_pcie_valid_access(where, size))
		return PCIBIOS_BAD_REGISTER_NUMBER;
	raw_spin_lock_irqsave(&cp->lock, flags);
	if (cp->link_lost || cp->dbi_blocked) {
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

	if (devfn != PCI_DEVFN(0, 0))
		return PCIBIOS_DEVICE_NOT_FOUND;
	if (!cortina_pcie_valid_access(where, size))
		return PCIBIOS_BAD_REGISTER_NUMBER;
	raw_spin_lock_irqsave(&cp->lock, flags);
	if (cp->link_lost || cp->dbi_blocked)
		ret = PCIBIOS_DEVICE_NOT_FOUND;
	else if (where >= RC_CFG_LIMIT || size > RC_CFG_LIMIT - where)
		ret = PCIBIOS_SUCCESSFUL;
	/* Only reset_root_port can restore DBI access after a bus reset. */
	else if (where <= PCI_BRIDGE_CONTROL && where + size > PCI_BRIDGE_CONTROL &&
		 (val >> (8 * (PCI_BRIDGE_CONTROL - where))) & PCI_BRIDGE_CTL_BUS_RESET)
		ret = PCIBIOS_SET_FAILED;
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

static void cortina_pcie_program_msi(struct dw_pcie_rp *pp, bool new_domain)
{
	struct cortina_pcie *cp = to_cortina_pcie(to_dw_pcie_from_pp(pp));
	unsigned long flags;
	u32 ctrl, offset;

	raw_spin_lock_irqsave(&pp->lock, flags);
	for (ctrl = 0; ctrl < pp->num_vectors / MAX_MSI_IRQS_PER_CTRL; ctrl++) {
		offset = ctrl * MSI_REG_CTRL_BLOCK_SIZE;
		dw_pcie_writel_dbi(&cp->pci, PCIE_MSI_INTR0_MASK + offset,
				   pp->irq_mask[ctrl]);
		/* A retained receiver may still have events from the old domain. */
		if (new_domain)
			dw_pcie_writel_dbi(&cp->pci, PCIE_MSI_INTR0_STATUS + offset, ~0);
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
	u16 reg = cp->link->msi_cap + PCI_MSI_FLAGS;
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

static int cortina_pcie_block_dbi(struct cortina_pcie *cp)
{
	guard(raw_spinlock_irqsave)(&cp->lock);

	cp->dbi_blocked = true;
	if (cortina_pcie_link_active(cp))
		return 0;

	cp->physical_link_lost = true;
	return -ENOLINK;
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
	bool in_reset = false;
	unsigned long flags;
	u32 mask, status, buses;
	u16 control;
	int ret;

	mutex_lock(&cp->reset_lock);
	/* An untrained port must stay available for a later rescan. */
	if (cp->removing || !cortina_pcie_link_up(pci)) {
		ret = -ENOLINK;
		goto unlock_reset;
	}

	/* Save the live bridge windows before resetting the controller. */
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

	disable_irq(cp->irq);
	/* Drain in-flight PCI config access before resetting the DBI aperture. */
	saved_ops = pci_bus_set_ops(root->bus, &cortina_reset_pci_ops);
	ret = cortina_pcie_block_dbi(cp);
	if (ret)
		goto finish;

	buses = readl(pci->dbi_base + PCI_PRIMARY_BUS);
	control = readw(pci->dbi_base + PCI_BRIDGE_CONTROL);
	writew(control | PCI_BRIDGE_CTL_BUS_RESET,
	       pci->dbi_base + PCI_BRIDGE_CONTROL);
	/* PCI requires at least 1 ms assertion time for secondary bus reset. */
	usleep_range(2000, 3000);
	writew(control & ~PCI_BRIDGE_CTL_BUS_RESET,
	       pci->dbi_base + PCI_BRIDGE_CONTROL);

	cortina_pcie_disable_ltssm(cp);
	ret = reset_control_assert(cp->link->reset);
	if (ret)
		goto finish;
	in_reset = true;
	usleep_range(10000, 12000);
	ret = reset_control_deassert(cp->link->reset);
	if (ret)
		goto finish;
	usleep_range(10000, 12000);
	in_reset = false;

	cortina_pcie_disable_ltssm(cp);
	ret = cortina_pcie_port_init(cp, false);
	if (ret)
		goto finish;
	/* Internal DBI is ready. External config stays blocked until link-up. */
	raw_spin_lock_irqsave(&cp->lock, flags);
	cp->dbi_blocked = false;
	raw_spin_unlock_irqrestore(&cp->lock, flags);
	ret = dw_pcie_setup_rc(pp);
	if (ret)
		goto finish;

	/* Replace the DWC defaults before reopening configuration access. */
	writel(buses, pci->dbi_base + PCI_PRIMARY_BUS);

	if (cp->msi_ready) {
		cortina_pcie_program_msi(pp, false);
		cortina_pcie_enable_msi_receiver(cp);
	}

	/* Discard only the events caused by the intentional reset. */
	writel(INT_LINK_DOWN | INT_LINK_UP, cp->app + APP_INT_STATUS);
	ret = cortina_pcie_train_link(cp);
	if (ret)
		goto finish;
	ret = readl_poll_timeout(cp->app + APP_PM_STATUS, status,
				 status & APP_LINK_ACTIVE,
				 USEC_PER_MSEC, USEC_PER_SEC);
finish:
	raw_spin_lock_irqsave(&cp->lock, flags);
	cp->in_reset = in_reset;
	if (!ret) {
		cp->monitor_link = true;
		if (cp->link_lost || !cortina_pcie_link_active(cp)) {
			cp->physical_link_lost = true;
			ret = -ENOLINK;
		}
	}
	if (ret) {
		cp->link->lost = true;
		WRITE_ONCE(cp->link_lost, true);
	}
	cp->dbi_blocked = false;
	raw_spin_unlock_irqrestore(&cp->lock, flags);

	/*
	 * Use the normal Root Port ops to restore the bridge windows.
	 * Keep downstream accesses and the parent IRQ blocked until then.
	 */
	pci_bus_set_ops(root->bus, saved_ops);
	if (!ret)
		pci_restore_state(root);

	raw_spin_lock_irqsave(&cp->lock, flags);
	if (!ret && (cp->link_lost || !cortina_pcie_link_active(cp))) {
		cp->physical_link_lost = true;
		cp->link->lost = true;
		WRITE_ONCE(cp->link_lost, true);
		ret = -ENOLINK;
	}
	WRITE_ONCE(cp->resetting, false);
	if (!ret)
		writel(mask | INT_LINK_DOWN | cp->intx_enabled, cp->app + APP_INT_ENABLE);
	raw_spin_unlock_irqrestore(&cp->lock, flags);
	enable_irq(cp->irq);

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

	guard(mutex)(&cp->reset_lock);
	guard(raw_spinlock_irqsave)(&cp->lock);
	if (cp->link_lost || !cortina_pcie_monitor_link(cp))
		return;

	if (!cortina_pcie_link_active(cp)) {
		cp->physical_link_lost = true;
		WRITE_ONCE(cp->link_lost, true);
		writel(0, cp->app + APP_INT_ENABLE);
	}
}

static bool cortina_pcie_msi_overlap(struct list_head *ranges, u64 addr)
{
	struct resource_entry *win;

	resource_list_for_each_entry(win, ranges) {
		if (resource_type(win->res) == IORESOURCE_MEM &&
		    addr >= win->res->start - win->offset &&
		    addr <= win->res->end - win->offset)
			return true;
	}

	return false;
}

static int cortina_pcie_msi_init(struct dw_pcie_rp *pp)
{
	struct cortina_pcie *cp = to_cortina_pcie(to_dw_pcie_from_pp(pp));
	u64 msi_addr = APP_MSI_BUS_BASE + cp->index * APP_PORT_STRIDE;
	bool setup_receiver = !cp->link->msi_cap;
	unsigned long flags;
	u32 mask;
	int ret;

	/*
	 * iMSI-RX matches the PCI bus address before AXI translation. Keep the
	 * vendor-reserved bus token; it is not a CPU/DMA destination address.
	 */
	if (cortina_pcie_msi_overlap(&pp->bridge->windows, msi_addr) ||
	    cortina_pcie_msi_overlap(&pp->bridge->dma_ranges, msi_addr))
		return dev_err_probe(cp->pci.dev, -EINVAL, "MSI token overlaps a PCI window\n");

	/* The capability is hidden once per physical link, before enumeration. */
	if (setup_receiver)
		cp->link->msi_cap = dw_pcie_find_capability(&cp->pci, PCI_CAP_ID_MSI);
	if (!cp->link->msi_cap)
		return dev_err_probe(cp->pci.dev, -ENODEV, "missing MSI receiver gate\n");

	/* The application IRQ handles MSI and INTx together. */
	pp->msi_irq[0] = -ENODEV;
	ret = dw_pcie_msi_host_init(pp);
	if (ret)
		return ret;

	pp->msi_data = msi_addr;
	/* This custom hook owns setup and teardown of the shared receiver. */
	cortina_pcie_program_msi(pp, true);
	if (setup_receiver)
		cortina_pcie_enable_msi_receiver(cp);
	raw_spin_lock_irqsave(&cp->lock, flags);
	WRITE_ONCE(cp->msi_ready, true);
	if (!cp->link_lost) {
		mask = readl(cp->app + APP_INT_ENABLE) | INT_MSI;
		writel(mask, cp->app + APP_INT_ENABLE);
	}
	raw_spin_unlock_irqrestore(&cp->lock, flags);
	return 0;
}

static void cortina_pcie_quiesce(struct cortina_pcie *cp)
{
	/* Serialize with config/DBI MMIO and prevent interrupt re-enables. */
	guard(raw_spinlock_irqsave)(&cp->lock);
	WRITE_ONCE(cp->link_lost, true);
	if (cp->in_reset)
		return;

	if (cp->park_link)
		cp->link->lost |= cp->physical_link_lost || !cortina_pcie_link_active(cp);
	writel(0, cp->app + APP_INT_ENABLE);
	readl(cp->app + APP_INT_ENABLE);
}

static void cortina_pcie_host_deinit(struct dw_pcie_rp *pp)
{
	struct cortina_pcie *cp = to_cortina_pcie(to_dw_pcie_from_pp(pp));

	/* Endpoints have stopped; drain the shared IRQ before freeing domains. */
	cortina_pcie_quiesce(cp);
	synchronize_irq(cp->irq);
	if (cp->msi_ready) {
		WRITE_ONCE(cp->msi_ready, false);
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
static bool cortina_pcie_dbi_accessible(struct dw_pcie *pci, void __iomem *base,
					u32 reg, size_t size)
{
	struct cortina_pcie *cp = to_cortina_pcie(pci);

	lockdep_assert_held(&cp->lock);
	if (cp->link_lost || cp->dbi_blocked)
		return false;

	/* Only the standard configuration window has the 512-byte limit. */
	if (base != pci->dbi_base || reg >= DWC_PRIVATE_REG_BASE)
		return true;

	if (reg >= RC_CFG_LIMIT)
		return false;

	return size <= RC_CFG_LIMIT - reg;
}

static u32 cortina_pcie_read_dbi(struct dw_pcie *pci, void __iomem *base,
				 u32 reg, size_t size)
{
	struct cortina_pcie *cp = to_cortina_pcie(pci);
	unsigned long flags;
	u32 value = 0;

	/* Zero also makes the iATU enable poll fail after link loss. */
	raw_spin_lock_irqsave(&cp->lock, flags);
	if (cortina_pcie_dbi_accessible(pci, base, reg, size))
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
	if (cortina_pcie_dbi_accessible(pci, base, reg, size))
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

static void cortina_pcie_free_link(struct cortina_pcie_link *link)
{
	reset_control_put(link->port.perst);
	of_node_put(link->port.perst_provider);
	if (!IS_ERR_OR_NULL(link->phy))
		phy_put(link->dev, link->phy);
	if (!IS_ERR_OR_NULL(link->reset))
		reset_control_put(link->reset);
	if (!IS_ERR_OR_NULL(link->clk))
		clk_put(link->clk);
	put_device(link->dev);
	kfree(link);
}

static void cortina_pcie_power_off(struct cortina_pcie_link *link)
{
	cortina_pcie_assert_perst(link);
	reset_control_assert(link->reset);
	phy_power_off(link->phy);
	phy_exit(link->phy);
	clk_disable_unprepare(link->clk);
}

static void cortina_pcie_drop_link(struct cortina_pcie_link *link)
{
	cortina_pcie_power_off(link);
	cortina_pcie_free_link(link);
}

static void cortina_pcie_release_link(struct cortina_pcie *cp)
{
	if (!cp->park_link) {
		cortina_pcie_free_link(cp->link);
		return;
	}

	scoped_guard(mutex, &parked_link_lock) {
		if (!stopping) {
			parked_links[cp->index] = cp->link;
			return;
		}
	}

	cortina_pcie_drop_link(cp->link);
}

static struct cortina_pcie_link *
cortina_pcie_take_parked_link(unsigned int index, struct device *dev)
{
	struct cortina_pcie_link *link;

	guard(mutex)(&parked_link_lock);
	link = parked_links[index];
	if (!link || link->dev != dev)
		return NULL;

	parked_links[index] = NULL;
	return link;
}

static void cortina_pcie_drop_parked_links(struct device *dev)
{
	struct cortina_pcie_link *link;
	unsigned int i;

	/*
	 * Serialize the entire release with supplier unbind. A concurrent
	 * reboot must finish using the PHY before its provider goes away.
	 */
	guard(mutex)(&parked_link_lock);
	if (!dev)
		stopping = true;

	for (i = 0; i < ARRAY_SIZE(parked_links); i++) {
		link = parked_links[i];
		if (!link)
			continue;
		if (dev && link->dev != dev && link->phy->dev.parent != dev &&
		    (!link->port.perst_provider || link->port.perst_provider != dev_of_node(dev)))
			continue;

		parked_links[i] = NULL;
		cortina_pcie_drop_link(link);
	}
}

static int cortina_pcie_parse_port(struct cortina_pcie *cp)
{
	struct device *dev = cp->pci.dev;
	struct reset_control *perst;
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

		perst = of_reset_control_get_shared(node, NULL);
		if (IS_ERR(perst))
			return dev_err_probe(dev, PTR_ERR(perst), "PERST# reset\n");

		cp->link->port.perst = perst;
		cp->link->port.perst_provider = of_parse_phandle(node, "reset-gpios", 0);
	}

	if (!found)
		return dev_err_probe(dev, -ENODEV, "missing Root Port node\n");

	return 0;
}

static int cortina_pcie_register_host(struct cortina_pcie *cp)
{
	struct dw_pcie *pci = &cp->pci;
	struct device *dev = pci->dev;
	int ret;

	if (cp->park_link) {
		if (cp->link->lost || !cortina_pcie_link_up(pci)) {
			cp->link->lost = true;
			return dev_err_probe(dev, -ENOLINK, "link lost, endpoint reset needed\n");
		}
		goto setup_host;
	}

	cp->link->clk = clk_get(dev, NULL);
	if (IS_ERR(cp->link->clk))
		return dev_err_probe(dev, PTR_ERR(cp->link->clk), "controller clock\n");

	cp->link->reset = reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(cp->link->reset))
		return dev_err_probe(dev, PTR_ERR(cp->link->reset), "controller reset\n");

	cp->link->phy = phy_get(dev, NULL);
	if (IS_ERR(cp->link->phy))
		return dev_err_probe(dev, PTR_ERR(cp->link->phy), "SerDes\n");

	ret = cortina_pcie_parse_port(cp);
	if (ret)
		return ret;

	/* Hold the endpoint and core in reset while stabilizing the PHY. */
	ret = reset_control_assert(cp->link->reset);
	if (ret)
		return ret;

	ret = clk_prepare_enable(cp->link->clk);
	if (ret)
		return ret;

	ret = phy_init(cp->link->phy);
	if (ret)
		goto disable_clk;

	ret = phy_set_mode(cp->link->phy, PHY_MODE_PCIE);
	if (ret)
		goto exit_phy;

	ret = phy_power_on(cp->link->phy);
	if (ret)
		goto exit_phy;

	/* The controller has remained asserted throughout PHY setup. */
	usleep_range(10000, 12000);
	ret = reset_control_deassert(cp->link->reset);
	if (ret)
		goto power_off;
	usleep_range(10000, 12000);

	writel(0, cp->app + APP_INT_ENABLE);
	cortina_pcie_disable_ltssm(cp);
	writel(readl(cp->app + APP_INT_STATUS), cp->app + APP_INT_STATUS);

setup_host:
	ret = cortina_pcie_port_init(cp, cp->monitor_link);
	if (ret)
		goto setup_failed;

	ret = cortina_pcie_init_irq_domain(cp);
	if (ret)
		goto setup_failed;

	/* A retained link is already live when the PCI scan starts. */
	writel(INT_ERR_MASK | (cp->monitor_link ? INT_LINK_DOWN : 0),
	       cp->app + APP_INT_ENABLE);
	pci->pp.ops = &cortina_pcie_host_ops;
	ret = dw_pcie_host_init(&pci->pp);
	if (ret)
		goto remove_irq_domain;

	if (cp->park_link) {
		/* A reset can start as soon as the root port is visible. */
		mutex_lock(&cp->reset_lock);
		if (!cortina_pcie_link_up(pci)) {
			cp->link->lost = true;
			cp->removing = true;
			ret = -ENOLINK;
		}
		mutex_unlock(&cp->reset_lock);
		if (ret) {
			dw_pcie_host_deinit(&pci->pp);
			goto remove_irq_domain;
		}
		dev_info(dev, "registered host on retained link\n");
	}
	return 0;

remove_irq_domain:
	cortina_pcie_quiesce(cp);
	irq_domain_remove(cp->intx_domain);
setup_failed:
	if (cp->park_link)
		return dev_err_probe(dev, ret, "retained host initialization\n");
power_off:
	cortina_pcie_power_off(cp->link);
	goto report;
exit_phy:
	phy_exit(cp->link->phy);
disable_clk:
	clk_disable_unprepare(cp->link->clk);
report:
	return dev_err_probe(dev, ret, "host initialization\n");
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
	if (!res || resource_size(res) < APP_CFG_WINDOW_LEN ||
	    res->start > U32_MAX - (APP_CFG_WINDOW_LEN - 1))
		return dev_err_probe(dev, -EINVAL, "invalid DBI window\n");
	cp->dbi_phys = res->start;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "config");
	if (!res || resource_size(res) != PCI_CFG_SPACE_EXP_SIZE ||
	    upper_32_bits(res->end))
		return dev_err_probe(dev, -EINVAL, "invalid config window\n");

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "app");
	if (!res || resource_size(res) < APP_CFG_END + sizeof(u32) ||
	    res->start < APP_PHYS_BASE ||
	    (res->start - APP_PHYS_BASE) % APP_PORT_STRIDE ||
	    (res->start - APP_PHYS_BASE) / APP_PORT_STRIDE >= 3)
		return -EINVAL;

	cp->app = devm_ioremap_resource(dev, res);
	if (IS_ERR(cp->app))
		return PTR_ERR(cp->app);

	cp->index = (res->start - APP_PHYS_BASE) / APP_PORT_STRIDE;
	mutex_init(&cp->reset_lock);
	raw_spin_lock_init(&cp->lock);
	cp->irq = platform_get_irq(pdev, 0);
	if (cp->irq < 0)
		return cp->irq;

	ret = cortina_pcie_link_serdes(dev);
	if (ret)
		return dev_err_probe(dev, ret, "SerDes supplier unavailable\n");

	if (cortina_pcie_keep_link(cp))
		cp->link = cortina_pcie_take_parked_link(cp->index, dev);

	if (cp->link) {
		cp->park_link = true;
		cp->monitor_link = true;
	} else {
		cp->link = kzalloc(sizeof(*cp->link), GFP_KERNEL);
		if (!cp->link)
			return -ENOMEM;
		cp->link->dev = get_device(dev);
	}

	ret = cortina_pcie_register_host(cp);
	if (ret) {
		/* Return the link while the SerDes dependency is still active. */
		cortina_pcie_release_link(cp);
		return ret;
	}

	platform_set_drvdata(pdev, cp);
	return 0;
}

static void cortina_pcie_remove(struct platform_device *pdev)
{
	struct cortina_pcie *cp = platform_get_drvdata(pdev);

	/* Let an active reset finish, then reject new ones during removal. */
	scoped_guard(mutex, &cp->reset_lock)
		cp->removing = true;

	dw_pcie_host_deinit(&cp->pci.pp);
	irq_domain_remove(cp->intx_domain);
	if (!cp->park_link)
		cortina_pcie_power_off(cp->link);
	cortina_pcie_release_link(cp);
}

static void cortina_pcie_shutdown(struct platform_device *pdev)
{
	struct cortina_pcie *cp = platform_get_drvdata(pdev);

	guard(mutex)(&cp->reset_lock);
	cortina_pcie_quiesce(cp);
	/* Drain child configuration cycles after blocking new ones. */
	pci_bus_set_ops(cp->pci.pp.bridge->bus, &cortina_reset_pci_ops);
	disable_irq(cp->irq);
	cortina_pcie_disable_ltssm(cp);
	cortina_pcie_assert_perst(cp->link);
	reset_control_assert(cp->link->reset);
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

static int cortina_pcie_bus_notify(struct notifier_block *nb,
				   unsigned long action, void *data)
{
	if (action == BUS_NOTIFY_UNBIND_DRIVER || action == BUS_NOTIFY_REMOVED_DEVICE)
		cortina_pcie_drop_parked_links(data);
	return NOTIFY_DONE;
}

static int cortina_pcie_reboot_notify(struct notifier_block *nb,
				      unsigned long action, void *data)
{
	cortina_pcie_drop_parked_links(NULL);
	return NOTIFY_DONE;
}

static struct notifier_block cortina_pcie_bus_nb = {
	.notifier_call = cortina_pcie_bus_notify,
};

static struct notifier_block cortina_pcie_reboot_nb = {
	.notifier_call = cortina_pcie_reboot_notify,
};

static int __init cortina_pcie_init(void)
{
	int ret;

	ret = bus_register_notifier(&platform_bus_type, &cortina_pcie_bus_nb);
	if (ret)
		return ret;
	ret = register_reboot_notifier(&cortina_pcie_reboot_nb);
	if (ret)
		goto unregister_bus;
	ret = platform_driver_register(&cortina_pcie_driver);
	if (ret)
		goto unregister_reboot;
	return 0;

unregister_reboot:
	unregister_reboot_notifier(&cortina_pcie_reboot_nb);
	cortina_pcie_drop_parked_links(NULL);
unregister_bus:
	bus_unregister_notifier(&platform_bus_type, &cortina_pcie_bus_nb);
	return ret;
}
module_init(cortina_pcie_init);

static void __exit cortina_pcie_exit(void)
{
	platform_driver_unregister(&cortina_pcie_driver);
	unregister_reboot_notifier(&cortina_pcie_reboot_nb);
	cortina_pcie_drop_parked_links(NULL);
	bus_unregister_notifier(&platform_bus_type, &cortina_pcie_bus_nb);
}
module_exit(cortina_pcie_exit);

MODULE_AUTHOR("Fil Dunsky <filipp.dunsky@gmail.com>");
MODULE_DESCRIPTION("Cortina Systems CS7542 PCIe host controller");
MODULE_LICENSE("GPL");
