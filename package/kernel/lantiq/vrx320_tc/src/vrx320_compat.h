/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Compat shims for building the vendor VRX320 TC driver against
 * modern kernels (6.x).  Injected into every unit via -include.
 */
#ifndef _VRX320_COMPAT_H
#define _VRX320_COMPAT_H

#include <linux/io.h>
#include <linux/interrupt.h>

/*
 * Legacy ARM DMA helpers, removed from mainline.  All buffers this
 * driver converts live in coherent/identity-mapped lowmem on IPQ806x,
 * where the DMA address equals the physical address.
 */
#ifndef virt_to_dma
#define virt_to_dma(dev, vaddr)	virt_to_phys((void *)(vaddr))
#endif
#ifndef dma_to_virt
#define dma_to_virt(dev, daddr)	phys_to_virt((unsigned long)(daddr))
#endif

#ifndef IRQF_DISABLED
#define IRQF_DISABLED 0
#endif

/*
 * The vendor code allocated descriptor rings with the long-removed
 * NULL-device pci_alloc_consistent().  Route it to dma_alloc_coherent()
 * against the VRX320 PCI device exported by the EP driver.
 */
#include <linux/dma-mapping.h>
extern struct device *vrx320_dma_dev;
#define pci_alloc_consistent(hwdev, size, dma_handle) \
	dma_alloc_coherent(vrx320_dma_dev, size, dma_handle, GFP_KERNEL)
#define pci_free_consistent(hwdev, size, vaddr, dma_handle) \
	dma_free_coherent(vrx320_dma_dev, size, vaddr, dma_handle)

/*
 * The vendor code also passes a NULL device to the streaming DMA API,
 * which the kernel no longer accepts.  Use the VRX320 PCI device there
 * too.
 */
static inline struct device *vrx320_dma_fix_dev(struct device *dev)
{
	return dev ? dev : vrx320_dma_dev;
}

#undef dma_map_single
#define dma_map_single(dev, ptr, size, dir) \
	dma_map_single_attrs(vrx320_dma_fix_dev(dev), ptr, size, dir, 0)
#undef dma_unmap_single
#define dma_unmap_single(dev, addr, size, dir) \
	dma_unmap_single_attrs(vrx320_dma_fix_dev(dev), addr, size, dir, 0)
#define dma_sync_single_for_cpu(dev, addr, size, dir) \
	(dma_sync_single_for_cpu)(vrx320_dma_fix_dev(dev), addr, size, dir)
#define dma_sync_single_for_device(dev, addr, size, dir) \
	(dma_sync_single_for_device)(vrx320_dma_fix_dev(dev), addr, size, dir)

#endif /* _VRX320_COMPAT_H */
