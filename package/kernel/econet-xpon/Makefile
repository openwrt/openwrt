include $(TOPDIR)/rules.mk

PKG_NAME:=econet-xpon
PKG_RELEASE:=1

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/cjdelisle/econet_xpon.git
PKG_MIRROR_HASH:=69c7bbd9c2f07c6019d278b85a553ddb88b035b2e9515115f2d903de2e5fa9b5
PKG_SOURCE_DATE:=2026-12-03
PKG_SOURCE_VERSION:=dd2a99b9a57e58040ae3a1a693b0a17ba9445912

PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=Caleb James DeLisle <cjd@cjdns.fr>
PKG_LICENSE_FILES:=LICENSE

include $(INCLUDE_DIR)/kernel.mk
include $(INCLUDE_DIR)/package.mk

define KernelPackage/econet-xpon
  SUBMENU:=Network Devices
  TITLE:=EcoNet EN751221 xPON Fiber Driver
  DEPENDS:=@TARGET_econet +kmod-econet-eth
  FILES:=$(PKG_BUILD_DIR)/econet-xpon.ko $(PKG_BUILD_DIR)/xpon.ko $(PKG_BUILD_DIR)/xpon-omci.ko
  AUTOLOAD:=$(call AutoLoad,91,xpon-omci xpon econet-xpon)
endef

define KernelPackage/econet-xpon/description
  Out-of-tree xPON driver for EcoNet EN751221 devices.
endef

define Build/Prepare
	$(call Build/Prepare/Default)
endef

define Build/Compile
	$(KERNEL_MAKE) M=$(PKG_BUILD_DIR) modules
endef

$(eval $(call KernelPackage,econet-xpon))
