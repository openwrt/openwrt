# SPDX-License-Identifier: GPL-2.0-or-later
#
# Copyright (C) 2026 Matthias P. Walther <matthiaspeterw@aol.com>

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=avm-fon
PKG_RELEASE:=1

PKG_MAINTAINER:=Matthias P. Walther <matthiaspeterw@aol.com>
PKG_LICENSE:=GPL-2.0-or-later
PKG_LICENSE_FILES:=LICENSE

include $(INCLUDE_DIR)/package.mk

define KernelPackage/avm-fon
  SECTION:=sys
  CATEGORY:=Kernel modules
  SUBMENU:=Voice Support
  TITLE:=FXS port driver for AVM FRITZ!Box Fon WLAN 7360 SL
  DEPENDS:=@TARGET_lantiq_xrx200
  FILES:=$(PKG_BUILD_DIR)/avm_fon.ko
  AUTOLOAD:=$(call AutoProbe,avm_fon)
endef

define KernelPackage/avm-fon/description
  Boots the SC14441 DECT/analog front-end chip and exposes the analog
  telephone port (hook state, ring control, 8 kHz A-law audio) through
  /dev/avm_fon and /dev/avm_fon_ev. The chip firmware is not part of this
  package, install it with avm-fon-fw-installer.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(KERNEL_MAKE) M=$(PKG_BUILD_DIR) modules
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include
	$(CP) $(PKG_BUILD_DIR)/uapi/avm_fon.h $(1)/usr/include/
endef

$(eval $(call KernelPackage,avm-fon))
