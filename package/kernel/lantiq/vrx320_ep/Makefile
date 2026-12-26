#
# Copyright (C) 2026 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=vrx320_ep
PKG_VERSION:=2.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=David Woodhouse <dwmw2@infradead.org>

include $(INCLUDE_DIR)/package.mk

define KernelPackage/vrx320-ep
  SECTION:=sys
  CATEGORY:=Kernel modules
  SUBMENU:=Network Devices
  TITLE:=VRX320 SmartPHY PCIe EP Support
  DEPENDS:=@(TARGET_ipq806x||TARGET_intel_mips||TARGET_lantiq)
  AUTOLOAD:=$(call AutoLoad,26,ltq_vrx320)
  FILES:=$(PKG_BUILD_DIR)/ltq_vrx320.ko
endef

define KernelPackage/vrx320-ep/description
  Lantiq VRX320 (VR10/xRX320 SmartPHY) PCIe endpoint address mapping driver.
  Provides the ltq_pcie_ep_* API consumed by the MEI and TC drivers.
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include/vrx320
	$(CP) $(PKG_BUILD_DIR)/ltq_vrx320.h $(1)/usr/include/vrx320/
	$(CP) $(PKG_BUILD_DIR)/lantiq_pcie.h $(1)/usr/include/vrx320/
endef

define Build/Compile
	$(KERNEL_MAKE) \
		M="$(PKG_BUILD_DIR)" \
		ccflags-y="-I$(PKG_BUILD_DIR)" \
		modules
endef

$(eval $(call KernelPackage,vrx320-ep))
