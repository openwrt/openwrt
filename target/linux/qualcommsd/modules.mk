# SPDX-License-Identifier: GPL-2.0-only

define KernelPackage/btqcomsmd
  SUBMENU:=$(BLUETOOTH_MENU)
  TITLE:=Qualcomm WCNSS SMD Bluetooth HCI support
  DEPENDS:=@TARGET_qualcommsd +kmod-bluetooth
  KCONFIG:=CONFIG_BT_QCOMSMD CONFIG_BT_QCA
  FILES:= \
	$(LINUX_DIR)/drivers/bluetooth/btqca.ko \
	$(LINUX_DIR)/drivers/bluetooth/btqcomsmd.ko
  AUTOLOAD:=$(call AutoProbe,btqca btqcomsmd)
endef

define KernelPackage/btqcomsmd/description
 Kernel support for the Bluetooth controller of Qualcomm WCNSS (WCN36xx)
 on MSM8916/MSM8909 class SoCs, attached through SMD channels
endef

$(eval $(call KernelPackage,btqcomsmd))
