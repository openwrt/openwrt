# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=rtl8238b-pse
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_LICENSE_FILES:=
PKG_MAINTAINER:=James Sweeney <github@jmspswny.com>

include $(INCLUDE_DIR)/package.mk

define KernelPackage/rtl8238b-pse
  SUBMENU:=Other modules
  TITLE:=Realtek RTL8238B PSE firmware loader
  DEPENDS:=+kmod-i2c-core
  FILES:=$(PKG_BUILD_DIR)/rtl8238b-pse.ko
  AUTOLOAD:=$(call AutoProbe,rtl8238b-pse)
  KCONFIG:=
endef

define KernelPackage/rtl8238b-pse/description
 Downloads the operating firmware into a Realtek RTL8238B PoE PSE
 controller that is attached directly to the host I2C bus, as found on
 later hardware revisions of the Ubiquiti UniFi Switch Flex.
 The firmware image (rtl8238b-pse.bin) is not distributed with OpenWrt.
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,rtl8238b-pse))
