#
# Copyright (C) 2026 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=vrx320_tc
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=David Woodhouse <dwmw2@infradead.org>

include $(INCLUDE_DIR)/package.mk

define KernelPackage/vrx320-tc-ptm
  SECTION:=sys
  CATEGORY:=Kernel modules
  SUBMENU:=Network Devices
  TITLE:=VRX320 PTM TC driver (VDSL)
  DEPENDS:=@(TARGET_ipq806x||TARGET_intel_mips||TARGET_lantiq) +kmod-vrx320-ep
  AUTOLOAD:=$(call AutoLoad,49,lantiq_vrx320_e1)
  FILES:=$(PKG_BUILD_DIR)/lantiq_vrx320_e1.ko
endef

define KernelPackage/vrx320-tc-ptm/description
  Lantiq VRX320 SmartPHY PTM (EFM/VDSL) TC datapath driver, including
  G.993.5 vectoring error-sample support.
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include/net/
	$(CP) $(PKG_BUILD_DIR)/include/net/ppa_stack_al.h $(1)/usr/include/net/
	$(CP) $(PKG_BUILD_DIR)/include/net/ppa_api_common.h $(1)/usr/include/net/
	$(CP) $(PKG_BUILD_DIR)/include/linux/lantiq_atm.h $(1)/usr/include/
	$(CP) $(PKG_BUILD_DIR)/include/linux/lantiq_ptm.h $(1)/usr/include/
endef

define Build/Compile
	$(KERNEL_MAKE) \
		M="$(PKG_BUILD_DIR)" \
		modules
endef

$(eval $(call KernelPackage,vrx320-tc-ptm))
