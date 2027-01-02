# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=gtac-lanports
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_LICENSE_FILES:=
PKG_MAINTAINER:=Daniel Boos <danielboos37@gmail.com>

include $(INCLUDE_DIR)/package.mk

define KernelPackage/gtac-lanports
  SUBMENU:=Network Devices
  TITLE:=Separate LAN 3/4/7/8 on the Asus GT-AC5300
  DEPENDS:=@TARGET_bcm4908
  FILES:=$(PKG_BUILD_DIR)/gtac-lanports.ko
  AUTOLOAD:=$(call AutoProbe,gtac-lanports)
endef

define Build/Compile
	$(KERNEL_MAKE) M=$(PKG_BUILD_DIR) modules
endef

$(eval $(call KernelPackage,gtac-lanports))
