/******************************************************************************
**
** FILE NAME    : ifxmips_pci_common.h
** PROJECT      : IFX UEIP
** MODULES      : PCI subsystem
**
** DATE         : 30 June 2009
** AUTHOR       : Lei Chuanhua
** DESCRIPTION  : PCIe Root Complex Driver
** COPYRIGHT    :       Copyright (c) 2009
**                      Infineon Technologies AG
**                      Am Campeon 1-12, 85579 Neubiberg, Germany
**
** SPDX-License-Identifier: GPL-2.0-or-later
**
** HISTORY
** $Version $Date        $Author         $Comment
** 0.0.1    30 June,2009  Lei Chuanhua    Initial version
*******************************************************************************/

#ifndef IFXMIPS_PCI_COMMON_H
#define IFXMIPS_PCI_COMMON_H
/*!
 \defgroup IFX_PCI_COM  IFX PCI/PCIe common parts for OS integration
 \brief  PCI/PCIe common parts
*/

/*!
 \defgroup IFX_PCI_COM_OS OS APIs
 \ingroup IFX_PCI_COM
 \brief PCI/PCIe bus driver OS interface functions
*/
/*!
  \file ifxmips_pci_common.h
  \ingroup IFX_PCI_COM
  \brief PCI/PCIe bus driver common OS header file
*/
#define IFX_PCI_CONST const
#ifdef CONFIG_IFX_PCI
extern int ifx_pci_bios_map_irq(IFX_PCI_CONST struct pci_dev *dev, u8 slot, u8 pin);
extern int ifx_pci_bios_plat_dev_init(struct pci_dev *dev);
#endif /* COFNIG_IFX_PCI */

#ifdef CONFIG_PCIE_LANTIQ
extern int ifx_pcie_bios_map_irq(IFX_PCI_CONST struct pci_dev *dev, u8 slot, u8 pin);
extern int ifx_pcie_bios_plat_dev_init(struct pci_dev *dev);
#endif

#endif /* IFXMIPS_PCI_COMMON_H */
