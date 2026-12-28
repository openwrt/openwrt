# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=qhypstub
PKG_RELEASE:=1

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/msm8916-mainline/qhypstub.git
PKG_SOURCE_DATE:=2022-10-15
PKG_SOURCE_VERSION:=fca3c513b6fb5e5b8fabae21dac1f4a5c0b51bc6
PKG_MIRROR_HASH:=2ea0efa16aa08304fe7c1700283317c5f938398934f57f656f2e5cb0b7ea5ea1

PKG_MAINTAINER:=Yoonji Park <koreapyj@dcmys.kr>
PKG_LICENSE:=GPL-2.0-only
PKG_LICENSE_FILES:=COPYING

PKG_BUILD_DEPENDS:=qtestsign/host
PKG_FLAGS:=nonshared

include $(INCLUDE_DIR)/package.mk

define Package/qhypstub
  SECTION:=boot
  CATEGORY:=Boot Loaders
  TITLE:=Minimal hypervisor stub for MSM8916
  URL:=https://github.com/msm8916-mainline/qhypstub
  DEPENDS:=@TARGET_qualcommsd
  HIDDEN:=1
endef

define Package/qhypstub/description
 Replacement for the Qualcomm hypervisor firmware on MSM8916 that allows a
 64-bit bootloader to be started directly in EL2. The image is only
 test-signed and works only on devices with firmware secure boot disabled.
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) CROSS_COMPILE="$(TARGET_CROSS)" qhypstub.elf
	$(STAGING_DIR_HOST)/bin/qtestsign hyp -o $(PKG_BUILD_DIR)/qhypstub.mbn \
		$(PKG_BUILD_DIR)/qhypstub.elf
endef

define Package/qhypstub/install
endef

define Build/InstallDev
	$(INSTALL_DIR) $(STAGING_DIR_IMAGE)
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/qhypstub.mbn $(STAGING_DIR_IMAGE)/qhypstub.mbn
endef

$(eval $(call BuildPackage,qhypstub))
