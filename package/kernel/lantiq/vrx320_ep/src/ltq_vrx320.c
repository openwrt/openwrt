/*
 *  This program is free software; you can redistribute it and/or modify it
 *  under the terms of the GNU General Public License version 2 as published
 *  by the Free Software Foundation.
 *
 *  Copyright (C) 2011~2013 Lei Chuanhua <chuanhua.lei@lantiq.com>
 */
/*!
  \defgroup VRX320_INTERNAL Internal functions
  \ingroup VRX320
  \brief IFX PCIe EP internal driver functions
*/

/*!
  \defgroup VRX320_OS OS APIs
  \ingroup VRX320
  \brief IFX PCIe EP OS APIs for driver interface
*/

/*!
   \file ltqmips_pcie_ep_vrx320.c
   \ingroup VRX320
   \brief SmartPHY PCIe EP address mapping driver source file
*/
#include <linux/module.h>
#include <linux/init.h>
#include <linux/types.h>
#include <linux/atomic.h>
#include <linux/uaccess.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <linux/pci_regs.h>
#include <linux/slab.h>
#include <linux/dma-mapping.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/msi.h>

#include "lantiq_pcie.h"
#include "ltq_vrx320.h"
#include "ltq_wrapper.h"

#define ltq_vrx320_r32    ltq_r32
#define ltq_vrx320_w32    ltq_w32
#define MS(_v, _f)  (((_v) & (_f)) >> _f##_S)
#define SM(_v, _f)  (((_v) << _f##_S) & (_f))

#define LTQ_EP_DBG

#define VRX320_DRV_VERSION "2.0.0 "
const char vrx320_driver_version[] = VRX320_DRV_VERSION;

static struct pcie_ep_info g_pcie_ep_info;
static const char ltq_pcie_driver_name[] = "ltq_pcie";
static DEFINE_SPINLOCK(pcie_ep_lock);
static int cards_found;

/*
 * DMA-capable device for consumers (TC driver descriptor rings) that
 * previously used the old NULL-device pci_alloc_consistent() API.
 */
struct device *vrx320_dma_dev;
EXPORT_SYMBOL_GPL(vrx320_dma_dev);

/*
 * The modem sends its MSI through its outbound address translation, as a
 * write to the MSI address taken as an internal address. The outbound
 * window gives it the memory of the host at
 * PCIE_EP_OUTBOUND_INTERNAL_BASE + bus address, so the address in its MSI
 * capability has to be the internal one, like the address of any other
 * memory it is to write to.
 *
 * Put an MSI parent domain between the device and the MSI domain of the
 * host bridge, which composes the message of the host and then moves its
 * address into the window. Everything else is passed on.
 */
#ifdef CONFIG_PCI_MSI
struct vrx320_msi {
	struct device *dev;
	struct irq_domain *domain;
	struct irq_domain *parent;
	struct fwnode_handle *fwnode;
	const struct msi_parent_ops *parent_ops;
	struct msi_parent_ops ops;
};

static void vrx320_msi_compose_msg(struct irq_data *d, struct msi_msg *msg)
{
	struct irq_data *parent = d->parent_data;

	parent->chip->irq_compose_msi_msg(parent, msg);

	/* Only bus addresses which the window covers are translated */
	if (!msg->address_hi && msg->address_lo < PCIE_EP_OUTBOUND_MEMSIZE)
		msg->address_lo += PCIE_EP_OUTBOUND_INTERNAL_BASE;
}

static struct irq_chip vrx320_msi_chip = {
	.name			= "VRX320-MSI",
	.irq_mask		= irq_chip_mask_parent,
	.irq_unmask		= irq_chip_unmask_parent,
	.irq_ack		= irq_chip_ack_parent,
	.irq_set_affinity	= irq_chip_set_affinity_parent,
	.irq_compose_msi_msg	= vrx320_msi_compose_msg,
#ifdef CONFIG_SMP
	.irq_pre_redirect	= irq_chip_pre_redirect_parent,
#endif
};

static int vrx320_msi_domain_alloc(struct irq_domain *domain,
				   unsigned int virq, unsigned int nr_irqs,
				   void *arg)
{
	unsigned int i;
	int ret;

	ret = irq_domain_alloc_irqs_parent(domain, virq, nr_irqs, arg);
	if (ret)
		return ret;

	for (i = 0; i < nr_irqs; i++) {
		struct irq_data *parent =
			irq_domain_get_irq_data(domain->parent, virq + i);

		irq_domain_set_hwirq_and_chip(domain, virq + i, parent->hwirq,
					      &vrx320_msi_chip,
					      domain->host_data);
	}

	return 0;
}

static const struct irq_domain_ops vrx320_msi_domain_ops = {
	.alloc	= vrx320_msi_domain_alloc,
	.free	= irq_domain_free_irqs_common,
};

static bool vrx320_msi_init_dev_msi_info(struct device *dev,
					 struct irq_domain *domain,
					 struct irq_domain *real_parent,
					 struct msi_domain_info *info)
{
	struct vrx320_msi *msi = domain->host_data;

	return msi->parent_ops->init_dev_msi_info(dev, domain, real_parent,
						  info);
}

static void vrx320_msi_domain_release(void *data)
{
	struct vrx320_msi *msi = data;

	dev_set_msi_domain(msi->dev, msi->parent);
	irq_domain_remove(msi->domain);
	irq_domain_free_fwnode(msi->fwnode);
}

static int vrx320_msi_domain_setup(struct pci_dev *pdev)
{
	struct irq_domain *parent = dev_get_msi_domain(&pdev->dev);
	struct irq_domain_info info = { };
	struct vrx320_msi *msi;

	if (!parent || !irq_domain_is_msi_parent(parent) ||
	    !parent->msi_parent_ops ||
	    !parent->msi_parent_ops->init_dev_msi_info)
		return -ENODEV;

	msi = devm_kzalloc(&pdev->dev, sizeof(*msi), GFP_KERNEL);
	if (!msi)
		return -ENOMEM;

	msi->dev = &pdev->dev;
	msi->parent = parent;
	msi->parent_ops = parent->msi_parent_ops;
	msi->ops = *parent->msi_parent_ops;
	msi->ops.prefix = "VRX320-";
	msi->ops.init_dev_msi_info = vrx320_msi_init_dev_msi_info;

	msi->fwnode = irq_domain_alloc_named_fwnode("VRX320-MSI");
	if (!msi->fwnode)
		return -ENOMEM;

	info.fwnode = msi->fwnode;
	info.ops = &vrx320_msi_domain_ops;
	info.host_data = msi;
	info.parent = parent;

	msi->domain = msi_create_parent_irq_domain(&info, &msi->ops);
	if (!msi->domain) {
		irq_domain_free_fwnode(msi->fwnode);
		return -ENOMEM;
	}

	dev_set_msi_domain(&pdev->dev, msi->domain);

	/*
	 * Added before the first MSI is allocated, so that it is released
	 * after the MSI domain of the device itself.
	 */
	return devm_add_action_or_reset(&pdev->dev, vrx320_msi_domain_release,
					msi);
}
#else /* !CONFIG_PCI_MSI */
/*
 * Without MSI support there is no parent domain to stack on, and the
 * vector allocation below fails anyway. Probing fails on such kernels.
 */
static int vrx320_msi_domain_setup(struct pci_dev *pdev)
{
	return -ENODEV;
}
#endif

int ltq_pcie_ep_dev_num_get(int *dev_num)
{
	if ((g_pcie_ep_info.dev_num <= 0)
		|| (g_pcie_ep_info.dev_num > IFX_PCIE_EP_MAX_NUM)) {
		return -EIO;
	}

	*dev_num = g_pcie_ep_info.dev_num;
	return 0;
}
EXPORT_SYMBOL_GPL(ltq_pcie_ep_dev_num_get);

int ltq_pcie_ep_dev_info_req(int dev_idx, ltq_pcie_ep_int_module_t module,
			ltq_pcie_ep_dev_t *dev)
{
	int i;

	if ((dev_idx < 0) || (dev_idx >= IFX_PCIE_EP_MAX_NUM)) {
		pr_err("%s invalid device index %d\n",
			__func__, dev_idx);
		return -EIO;
	}

	spin_lock(&pcie_ep_lock);
	if (!g_pcie_ep_info.pcie_ep[dev_idx].membase) {
		spin_unlock(&pcie_ep_lock);
		pr_err("%s no device at index %d\n", __func__, dev_idx);
		return -EIO;
	}

	if (atomic_read(&g_pcie_ep_info.pcie_ep[dev_idx].refcnt) >=
		PCIE_EP_MAX_REFCNT) {
		spin_unlock(&pcie_ep_lock);
		pr_err("%s mismatch request/release module usage\n",
			__func__);
		return -EIO;
	}

	switch (module) {
	case IFX_PCIE_EP_INT_PPE:
		dev->irq = g_pcie_ep_info.pcie_ep[dev_idx].irq_base;
		break;

	case IFX_PCIE_EP_INT_MEI:
		dev->irq = g_pcie_ep_info.pcie_ep[dev_idx].irq_base + 1;
		break;

	case IFX_PCIE_EP_INT_DYING_GASP:
	case IFX_PCIE_EP_INT_EDMA:
	case IFX_PCIE_EP_INT_FPI_BCU:
	case IFX_PCIE_EP_INT_ARC_LED0:
	case IFX_PCIE_EP_INT_ARC_LED1:
		dev->irq = g_pcie_ep_info.pcie_ep[dev_idx].irq_base + 2;
		break;

	case IFX_PCIE_EP_INT_DMA:
		dev->irq =
			g_pcie_ep_info.pcie_ep[dev_idx].irq_base + 3;

		break;

	default:
		dev->irq = g_pcie_ep_info.pcie_ep[dev_idx].irq_base;
		break;
	}

	dev->device_id = g_pcie_ep_info.pcie_ep[dev_idx].device_id;
	dev->membase = g_pcie_ep_info.pcie_ep[dev_idx].membase;
	dev->phy_membase = g_pcie_ep_info.pcie_ep[dev_idx].phy_membase;
	dev->peer_num = g_pcie_ep_info.pcie_ep[dev_idx].peer_num;
	for (i = 0; i < dev->peer_num; i++) {
		dev->peer_membase[i] =
			g_pcie_ep_info.pcie_ep[dev_idx].peer_membase[i];
		dev->peer_phy_membase[i] =
			g_pcie_ep_info.pcie_ep[dev_idx].peer_phy_membase[i];
	}
	atomic_inc(&g_pcie_ep_info.pcie_ep[dev_idx].refcnt);
	spin_unlock(&pcie_ep_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(ltq_pcie_ep_dev_info_req);

int ltq_pcie_ep_dev_info_release(int dev_idx)
{
	if ((dev_idx < 0) || (dev_idx >= IFX_PCIE_EP_MAX_NUM)) {
		pr_err("%s invalid device index %d\n",
			__func__, dev_idx);
		return -EIO;
	}

	spin_lock(&pcie_ep_lock);
	if (atomic_read(&g_pcie_ep_info.pcie_ep[dev_idx].refcnt) <= 0) {
		spin_unlock(&pcie_ep_lock);
		pr_err("%s mismatch request/release module usage\n",
			__func__);
		return -EIO;
	}
	atomic_dec(&g_pcie_ep_info.pcie_ep[dev_idx].refcnt);
	spin_unlock(&pcie_ep_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(ltq_pcie_ep_dev_info_release);

static const struct pci_device_id ltq_pcie_id_table[] = {
	{ PCI_DEVICE(0x1bef, 0x0020) }, /* VRX320 SmartPHY */
	{ PCI_DEVICE(0x1bef, 0x0100) }, /* VRX318 SmartPHY */
	{0},
};

#ifdef LTQ_EP_DBG
static void ltq_pcie_iatu_dump(struct pci_dev *pdev, int outbound)
{
	u32 val;

	switch (outbound) {
	case 0:
		/* Inbound iATU0 */
		pci_read_config_dword(pdev, PCIE_PL_IATU_VIEWPORT, &val);
		val &= ~PCIE_PL_IATU_REGION_IDX;
		/* Inbound, region0 */
		val |= PCIE_PL_IATU_REGION_INBOUND |
			SM(PCIE_PL_IATU_REGION0, PCIE_PL_IATU_REGION_IDX);
		pci_write_config_dword(pdev, PCIE_PL_IATU_VIEWPORT, val);
		break;
	case 1:
	default:
		pci_read_config_dword(pdev, PCIE_PL_IATU_VIEWPORT, &val);
		val &= ~PCIE_PL_IATU_REGION_IDX;
		/* Outbound, region1 */
		val &= ~PCIE_PL_IATU_REGION_INBOUND;
		val |= SM(PCIE_PL_IATU_REGION0, PCIE_PL_IATU_REGION_IDX);
		pci_write_config_dword(pdev, PCIE_PL_IATU_VIEWPORT, val);
		break;
	}
	pr_info("iATU %s\n", outbound ? "Outbound" : "Inbound");
	pci_read_config_dword(pdev, PCIE_PL_IATU_VIEWPORT, &val);
	pr_info("PCIE_PL_IATU_VIEWPORT: %08x\n", val);
	pci_read_config_dword(pdev, PCIE_PL_IATU_REGION_LOWER_BASE_ADDR, &val);
	pr_info("PCIE_PL_IATU_REGION_LOWER_BASE_ADDR: %08x\n", val);
	pci_read_config_dword(pdev, PCIE_PL_IATU_REGION_UPPER_BASE_ADDR, &val);
	pr_info("PCIE_PL_IATU_REGION_UPPER_BASE_ADDR: %08x\n", val);
	pci_read_config_dword(pdev, PCIE_PL_IATU_REGION_LIMIT, &val);
	pr_info("PCIE_PL_IATU_REGION_LIMIT: %08x\n", val);
	pci_read_config_dword(pdev, PCIE_PL_IATU_REGION_LOWER_TARGET_ADDR,
			&val);
	pr_info("PCIE_PL_IATU_REGION_LOWER_TARGET_ADDR: %08x\n", val);
	pci_read_config_dword(pdev, PCIE_PL_IATU_REGION_UPPER_TARGET_ADDR,
			&val);
	pr_info("PCIE_PL_IATU_REGION_UPPER_TARGET_ADDR: %08x\n", val);
	pci_read_config_dword(pdev, PCIE_PL_IATU_REGION_CTRL1, &val);
	pr_info("PCIE_PL_IATU_REGION_CTRL1: %08x\n", val);
	pci_read_config_dword(pdev, PCIE_PL_IATU_REGION_CTRL2, &val);
	pr_info("PCIE_PL_IATU_REGION_CTRL2: %08x\n", val);
}
#endif /* LTQ_EP_DBG */

/**
 * \fn  static void  ltq_pcie_iatu_setup(struct pci_dev *pdev)
 *
 * \brief  This function configures smartPHY PCIe EP inbound address
 *         translation iATU0 and Outbound address translation <iATU1>.
 *         Detailed information, please refer to related design
 *         documentation.
 *
 * \param  dev      PCI device to configure
 * \return none
 *
 * \ingroup IFX_PCIE_EP_VRX320_INTERNAL
 */
static void ltq_pcie_iatu_setup(struct pci_dev *pdev)
{
	u32 val;

	/* Inbound iATU0 */
	pci_read_config_dword(pdev, PCIE_PL_IATU_VIEWPORT, &val);
	val &= ~PCIE_PL_IATU_REGION_IDX;
	/* Inbound, region0 */
	val |= PCIE_PL_IATU_REGION_INBOUND | SM(PCIE_PL_IATU_REGION0,
		PCIE_PL_IATU_REGION_IDX);
	pci_write_config_dword(pdev, PCIE_PL_IATU_VIEWPORT, val);

	/* BAR match used, there is no need to configure
	 * base and limit register
	 */
	pci_write_config_dword(pdev, PCIE_PL_IATU_REGION_LOWER_TARGET_ADDR,
		(u32) PCIE_EP_INBOUND_INTERNAL_BASE);

	pci_write_config_dword(pdev, PCIE_PL_IATU_REGION_UPPER_TARGET_ADDR, 0);

	pci_write_config_dword(pdev, PCIE_PL_IATU_REGION_CTRL1, 0);
	/* Inbound BAR match, BAR0 used only */
	val = PCIE_PL_IATU_REGION_MATCH_EN | PCIE_PL_IATU_REGION_EN |
		SM(PCIE_PL_IATU_REGION_BAR0, PCIE_PL_IATU_REGION_BAR);
	pci_write_config_dword(pdev, PCIE_PL_IATU_REGION_CTRL2, val);

	/* Outbound iATU1 */
	pci_read_config_dword(pdev, PCIE_PL_IATU_VIEWPORT, &val);
	val &= ~PCIE_PL_IATU_REGION_IDX;
	/* Outbound, region0 */
	val &= ~PCIE_PL_IATU_REGION_INBOUND;
	val |= SM(PCIE_PL_IATU_REGION0, PCIE_PL_IATU_REGION_IDX);
	pci_write_config_dword(pdev, PCIE_PL_IATU_VIEWPORT, val);

	/* 32 bit only, base address  */
	pci_write_config_dword(pdev, PCIE_PL_IATU_REGION_LOWER_BASE_ADDR,
		(u32) PCIE_EP_OUTBOUND_INTERNAL_BASE);
	pci_write_config_dword(pdev, PCIE_PL_IATU_REGION_UPPER_BASE_ADDR,
		0);

	/* Region limit from phymem to phymem + memsize -1 */
	pci_write_config_dword(pdev, PCIE_PL_IATU_REGION_LIMIT,
		(u32) PCIE_EP_OUTBOUND_INTERNAL_BASE +
		PCIE_EP_OUTBOUND_MEMSIZE - 1);

	/* Mapped to 0x00000000 ~ 0x7FFFFFFF, total 2GB */
	pci_write_config_dword(pdev, PCIE_PL_IATU_REGION_LOWER_TARGET_ADDR, 0);

	pci_write_config_dword(pdev, PCIE_PL_IATU_REGION_UPPER_TARGET_ADDR, 0);

	pci_write_config_dword(pdev, PCIE_PL_IATU_REGION_CTRL1, 0);
	/* Outbound, address match */
	val = PCIE_PL_IATU_REGION_EN;
	pci_write_config_dword(pdev, PCIE_PL_IATU_REGION_CTRL2, val);

#ifdef LTQ_EP_DBG
	ltq_pcie_iatu_dump(pdev, 0); /* Inbound */
	ltq_pcie_iatu_dump(pdev, 1); /* Outbound */
#endif /* LTQ_EP_DBG */
}

/**
 * \fn  static int ltq_pcie_probe(struct pci_dev *pdev,
 *	const struct pci_device_id *id)
 *
 * \brief This function initializes an adapter identified by
 *	  a pci_dev structure. The OS initialization, configuring
 *	  of the adapter private structure.
 *
 * \param  pdev     PCI device information struct
 * \param  id       entry in ltq_pcie_id_table
 * \return 0        OK
 * \return -ENODEV  Failed to initialize an adapter identified by pci_dev
 *
 * \ingroup IFX_PCIE_EP_VRX320_OS
 */
static int
ltq_pcie_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	int i;
	int j;
	int k;
	unsigned long phymem;
	void __iomem *mem;
	size_t memsize;
	int nvec, err;
	struct pcie_ep_adapter *adapter;
	int peer_num;
	u32 reg;

	err = pci_enable_device(pdev);
	if (err)
		return err;

	/* XXX 32-bit addressing only */
	if (dma_set_mask(&pdev->dev, DMA_BIT_MASK(32))) {
		pr_err("%s: 32-bit DMA not available\n",
			__func__);
		goto bad;
	}

	pci_set_master(pdev);

	/* Physical address */
	phymem = pci_resource_start(pdev, 0); /* BAR zero */
	memsize = pci_resource_len(pdev, 0);
	if (!request_mem_region(phymem, memsize, ltq_pcie_driver_name)) {
		pr_err("%s: cannot reserve PCI memory region\n",
			__func__);
		goto bad;
	}

	/* Virtual address */
	mem = ioremap(phymem, memsize);
	if (!mem) {
		pr_err("%s: cannot remap PCI memory region\n",
			__func__);
		goto bad1;
	}

	adapter = kmalloc(sizeof(struct pcie_ep_adapter), GFP_KERNEL);
	if (adapter == NULL)
		goto err_mem;

	pci_set_drvdata(pdev, adapter);

	err = vrx320_msi_domain_setup(pdev);
	if (err) {
		dev_err(&pdev->dev, "no MSI domain to translate the MSI address: %d\n",
			err);
		goto err_msi;
	}

	/*
	 * The consumers are handed fixed offsets from vector 0 (PPE 0,
	 * MEI 1, miscellaneous 2, DMA 3), so a partial allocation would
	 * leave them on vectors which were never allocated.
	 */
	nvec = pci_alloc_irq_vectors(pdev, PCIE_EP_DEFAULT_MSI_VECTOR,
				     PCIE_EP_DEFAULT_MSI_VECTOR, PCI_IRQ_MSI);
	if (nvec < 0) {
		pr_err("%s: Failed to enable MSI interrupts for the device error code: %d\n",
			__func__, nvec);
		goto err_msi;
	}

	/* Enough information to configure address translation */
	ltq_pcie_iatu_setup(pdev);

	adapter->pdev = pdev;
	adapter->device_id = pdev->device;
	adapter->mem = mem;
	adapter->phy_mem = phymem;
	adapter->memsize = memsize;
	adapter->msi_nvec = nvec;
	adapter->irq_base = pci_irq_vector(pdev, 0);
	if (!vrx320_dma_dev)
		vrx320_dma_dev = &pdev->dev;
	/* EMI control stuff */
	reg = ltq_vrx320_r32(adapter->mem + PCIE_EP_IF_CLK);
	reg |= PCIE_EP_IF_CLK_NO_36MHZ_CLKOUT;
	ltq_vrx320_w32(reg, adapter->mem + PCIE_EP_IF_CLK);

	reg = ltq_vrx320_r32(adapter->mem + PCIE_EP_P0_ALTSEL1);
	reg &= ~PCIE_EP_P0_ALTSEL1_PIN1_SET;
	ltq_vrx320_w32(reg, adapter->mem + PCIE_EP_P0_ALTSEL1);

	spin_lock(&pcie_ep_lock);
	/*
	 * Scan for a free slot rather than taking the live card count as
	 * the index: after an unbind of a lower-numbered card the count
	 * also names the slot of a card which is still live.
	 */
	for (i = 0; i < IFX_PCIE_EP_MAX_NUM; i++)
		if (!g_pcie_ep_info.pcie_ep[i].membase)
			break;
	if (i == IFX_PCIE_EP_MAX_NUM) {
		spin_unlock(&pcie_ep_lock);
		pr_err("%s no free device slot\n", __func__);
		pci_free_irq_vectors(pdev);
		goto err_msi;
	}
	adapter->card_num = i; /* Logical index */
	cards_found++;
	g_pcie_ep_info.dev_num = cards_found; /* Existing cards */
	atomic_set(&g_pcie_ep_info.pcie_ep[adapter->card_num].refcnt, 0);
	g_pcie_ep_info.pcie_ep[adapter->card_num].card_idx =
		adapter->card_num;
	g_pcie_ep_info.pcie_ep[adapter->card_num].membase = adapter->mem;
	g_pcie_ep_info.pcie_ep[adapter->card_num].phy_membase =
		adapter->phy_mem;
	g_pcie_ep_info.pcie_ep[adapter->card_num].memsize =
		adapter->memsize;
	g_pcie_ep_info.pcie_ep[adapter->card_num].irq_base =
		adapter->irq_base;
	g_pcie_ep_info.pcie_ep[adapter->card_num].irq_num =
		adapter->msi_nvec;
	g_pcie_ep_info.pcie_ep[adapter->card_num].device_id =
		adapter->device_id;

	/* More cards supported, exchange address information
	 * For example, suppose three cards dected.
	 * 0, <1, 2>
	 * 1, <0, 2>
	 * 2, <0, 1>
	 * For four cards detected
	 * 0, <1, 2, 3>
	 * 1, <0, 2, 3>
	 * 2, <0, 1, 3>
	 * 3, <0, 1, 2>
	 * and etc
	 */
	if (cards_found > 1) {
		peer_num = cards_found - 1;
		for (i = 0; i < IFX_PCIE_EP_MAX_NUM; i++) {
			if (!g_pcie_ep_info.pcie_ep[i].membase)
				continue;
			k = 0;
			g_pcie_ep_info.pcie_ep[i].peer_num = peer_num;
			for (j = 0; j < IFX_PCIE_EP_MAX_NUM; j++) {
				if (j == i ||
				    !g_pcie_ep_info.pcie_ep[j].membase)
					continue;
				g_pcie_ep_info.pcie_ep[i].peer_membase[k] =
					g_pcie_ep_info.pcie_ep[j].membase;
				g_pcie_ep_info.pcie_ep[i].peer_phy_membase[k] =
					g_pcie_ep_info.pcie_ep[j].phy_membase;
				g_pcie_ep_info.pcie_ep[i].peer_memsize[k] =
					g_pcie_ep_info.pcie_ep[j].memsize;
				k++;
			}
		}
	}
	spin_unlock(&pcie_ep_lock);

#ifdef LTQ_EP_DBG
	pr_info("Total cards found %d\n", cards_found);
	/* Dump detailed debug information */
	for (i = 0; i < IFX_PCIE_EP_MAX_NUM; i++) {
		if (!g_pcie_ep_info.pcie_ep[i].membase)
			continue;
		pr_info("card %d attached\n",
			g_pcie_ep_info.pcie_ep[i].card_idx);
		pr_info("irq base %d irq numbers %d\n",
			g_pcie_ep_info.pcie_ep[i].irq_base,
			g_pcie_ep_info.pcie_ep[i].irq_num);
		pr_info("its own phy membase  0x%08x virtual membase 0x%p size 0x%08zx\n",
			g_pcie_ep_info.pcie_ep[i].phy_membase,
			g_pcie_ep_info.pcie_ep[i].membase,
			g_pcie_ep_info.pcie_ep[i].memsize);
		if (cards_found > 1) {
			for (j = 0; j < g_pcie_ep_info.pcie_ep[i].peer_num;
				j++)
				pr_info("its peer phy membase 0x%08x virtual membase 0x%p size 0x%08zx\n",
				g_pcie_ep_info.pcie_ep[i].peer_phy_membase[j],
				g_pcie_ep_info.pcie_ep[i].peer_membase[j],
				g_pcie_ep_info.pcie_ep[i].peer_memsize[j]);
		}
	}
#endif /* LTQ_EP_DBG */
	return 0;
err_msi:
	kfree(adapter);
err_mem:
	iounmap(mem);
bad1:
	release_mem_region(phymem, memsize);
bad:
	pci_disable_device(pdev);
	return -ENODEV;
}

/**
 * \fn  static void ltq_pcie_remove(struct pci_dev *pdev)
 *
 * \brief  This function is called by the PCI subsystem to alert the driver
 *         that it should release a PCI device because the driver is going
 *         to be removed from memory.
 *
 * \param  pdev     PCI device information struct
 * \return none
 *
 * \ingroup IFX_PCIE_EP_VRX320_OS
 */
static void ltq_pcie_remove(struct pci_dev *pdev)
{
	struct pcie_ep_adapter *adapter =
		(struct pcie_ep_adapter *) pci_get_drvdata(pdev);

	/* Release the slot so that a re-probe does not run off the array */
	spin_lock(&pcie_ep_lock);
	if (atomic_read(&g_pcie_ep_info.pcie_ep[adapter->card_num].refcnt)
		!= 0) {
		spin_unlock(&pcie_ep_lock);
		pr_err("%s still being used, can't remove\n",
			__func__);
		return;
	}
	memset((void *)&g_pcie_ep_info.pcie_ep[adapter->card_num], 0,
	       sizeof(g_pcie_ep_info.pcie_ep[0]));
	cards_found--;
	g_pcie_ep_info.dev_num = cards_found;
	spin_unlock(&pcie_ep_lock);

	if (vrx320_dma_dev == &pdev->dev)
		vrx320_dma_dev = NULL;

	iounmap(adapter->mem);
	release_mem_region(adapter->phy_mem, adapter->memsize);
	pci_free_irq_vectors(pdev);
	pci_disable_device(pdev);
	kfree(adapter);
	adapter = NULL;
}

MODULE_DEVICE_TABLE(pci, ltq_pcie_id_table);

static struct pci_driver ltq_pcie_driver = {
	.name = (char *) ltq_pcie_driver_name,
	.id_table = ltq_pcie_id_table,
	.probe = ltq_pcie_probe,
	.remove = ltq_pcie_remove,
	/* PM not supported */
	/* AER is controlled by RC */
};

module_pci_driver(ltq_pcie_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Chuanhua.Lei@lantiq.com");
MODULE_DESCRIPTION("Lantiq SmartPHY PCIe EP address mapping driver");


