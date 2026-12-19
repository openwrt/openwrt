# SPDX-License-Identifier: GPL-2.0-only

define KernelPackage/ipq807x-eth
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=Qualcomm IPQ807x Ethernet driver (PPE and EDMA)
  DEPENDS:=@TARGET_qualcommax_ipq807x
  KCONFIG:=CONFIG_QCOM_IPQ807X_ETH
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/qualcomm/ipq807x/ipq807x-eth.ko
  AUTOLOAD:=$(call AutoLoad,18,ipq807x-eth,1)
endef

define KernelPackage/ipq807x-eth/description
  Ethernet driver for the Qualcomm IPQ807x SoCs. One driver manages the
  packet processing engine (PPE) and its Ethernet DMA (EDMA) and registers
  one network device per front-panel port.
endef

$(eval $(call KernelPackage,ipq807x-eth))
