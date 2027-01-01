# Copyright (C) 2008-2010 OpenWrt.org
#
# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=ubnt-ledbar
PKG_RELEASE:=2
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/leds-ubnt-ledbar
  SUBMENU:=LED modules
  TITLE:=Ubiquiti UniFi 6 LR LED support
  FILES:= \
	$(PKG_BUILD_DIR)/leds-ubnt-ledbar.ko
  AUTOLOAD:=$(call AutoProbe,leds-ubnt-ledbar,1)
  DEPENDS:=@TARGET_mediatek_mt7622||TARGET_ramips_mt7621 +kmod-i2c-core
endef

define KernelPackage/leds-ubnt-ledbar/description
  LED support for some Ubiquiti UniFi access points.
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,leds-ubnt-ledbar))
