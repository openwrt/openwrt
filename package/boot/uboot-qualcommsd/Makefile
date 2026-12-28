# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_VERSION:=2026.10
PKG_RELEASE:=1
PKG_HASH:=3f856da3cbbc93af51ff95fde18588a348b4a26723b01d9841e999d988481015

PKG_MAINTAINER:=Yoonji Park <koreapyj@dcmys.kr>

PKG_BUILD_DEPENDS:=qtestsign/host

include $(INCLUDE_DIR)/u-boot.mk
include $(INCLUDE_DIR)/package.mk

define U-Boot/Default
  BUILD_TARGET:=qualcommsd
  BUILD_SUBTARGET:=msm8916
  UBOOT_IMAGE:=u-boot.elf
  DEPENDS:=+PACKAGE_u-boot-$(1):qhypstub +PACKAGE_u-boot-$(1):msm8916-boot-firmware
  HIDDEN:=1
endef

define U-Boot/yiming_uz801-v3
  NAME:=Yiming UZ801 v3
  BUILD_DEVICES:=yiming_uz801-v3
  UBOOT_CONFIG:=dragonboard410c msm8916-openwrt msm8916-yiming-uz801-v3
endef

define U-Boot/zhiboxin_zbx002
  NAME:=Zhiboxin ZBX002
  BUILD_DEVICES:=zhiboxin_zbx002
  UBOOT_CONFIG:=dragonboard410c msm8916-openwrt msm8916-zhiboxin-zbx002
endef

UBOOT_TARGETS := \
	yiming_uz801-v3 \
	zhiboxin_zbx002

UBOOT_CUSTOMIZE_CONFIG := \
	--disable TOOLS_KWBIMAGE \
	--disable TOOLS_LIBCRYPTO \
	--disable TOOLS_MKEFICAPSULE

define Build/Prepare
	$(call Build/Prepare/Default)
	$(CP) ./files/* $(PKG_BUILD_DIR)/
endef

# sbl1 only loads a signed MBN; the test signature needs secure boot disabled
define Build/Compile
	$(call Build/Compile/U-Boot)
	$(STAGING_DIR_HOST)/bin/qtestsign aboot -o $(PKG_BUILD_DIR)/u-boot.mbn \
		$(PKG_BUILD_DIR)/u-boot.elf
endef

define Build/InstallDev
	$(INSTALL_DIR) $(STAGING_DIR_IMAGE)
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/u-boot.mbn \
		$(STAGING_DIR_IMAGE)/u-boot-$(BUILD_VARIANT).mbn
endef

define Package/u-boot/install/default
endef

$(eval $(call BuildPackage/U-Boot))
