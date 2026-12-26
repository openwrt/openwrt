# SPDX-License-Identifier: GPL-2.0-only
#
# OpenWrt package makefile for the RTL9303 TL-ST2008 chassis fan controller.
#
# Out-of-tree kernel module built against the target kernel; the pattern
# follows package/kernel/r8125/Makefile from OpenWrt master (kernel 6.18).
# The kernel.mk include alone does NOT create the package targets — the
# BuildPackage machinery comes from package.mk (KernelPackage expands to
# BuildPackage,kmod-<name>), hence both includes are required.
#
# Runtime deps are all builtin in the realtek/rtl930x kernel config
# (CONFIG_I2C_RTL9300=y, CONFIG_HWMON=y, CONFIG_GPIO_REALTEK_OTTO=y),
# so no kmod-* dependencies are needed here.

include $(TOPDIR)/rules.mk

PKG_NAME:=rtl9303-fan
PKG_VERSION:=1.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=art0181 <art0181@yandex.ru>

include $(INCLUDE_DIR)/kernel.mk
include $(INCLUDE_DIR)/package.mk

define KernelPackage/rtl9303-fan
  TITLE:=RTL9303 TL-ST2008/TL-ST5008 chassis fan controller
  DEPENDS:=@TARGET_realtek_rtl930x
  FILES:=$(PKG_BUILD_DIR)/rtl9303-fan.ko
  AUTOLOAD:=$(call AutoProbe,rtl9303-fan)
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	+$(KERNEL_MAKE) $(PKG_JOBS) \
		M="$(PKG_BUILD_DIR)" \
		modules
endef

$(eval $(call KernelPackage,rtl9303-fan))