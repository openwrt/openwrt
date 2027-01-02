# SPDX-License-Identifier: GPL-2.0-only

define KernelPackage/pcie-bcm4908
  SUBMENU:=$(OTHER_MENU)
  TITLE:=Broadcom BCM4908 PCIe host controller
  DEPENDS:=@TARGET_bcm4908
  KCONFIG:=CONFIG_PCIE_BCM4908
  FILES:=$(LINUX_DIR)/drivers/pci/controller/pcie-bcm4908.ko
  AUTOLOAD:=$(call AutoProbe,pcie-bcm4908)
endef

define KernelPackage/pcie-bcm4908/description
  PCIe root complexes of the BCM4908, which connect the Wi-Fi chips.
endef

$(eval $(call KernelPackage,pcie-bcm4908))
