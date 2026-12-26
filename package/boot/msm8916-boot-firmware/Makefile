# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=msm8916-boot-firmware
PKG_VERSION:=176
PKG_RELEASE:=1

PKG_SOURCE:=dragonboard-410c-bootloader-emmc-linux-$(PKG_VERSION).zip
# mirror, the release is no longer served by Linaro
PKG_SOURCE_URL:=https://github.com/boardport/linaro-releases/releases/download/db410c-rescue-21.12/
PKG_HASH:=a37c4e82a970ae2350fcfc7180559caf1dc3928e7c169316fe4ab899b7d305ad

PKG_MAINTAINER:=Yoonji Park <koreapyj@dcmys.kr>
PKG_LICENSE:=LicenseRef-QTI-binary-redistribution
PKG_LICENSE_FILES:=LICENSE
PKG_FLAGS:=nonshared

PKG_BUILD_DIR:=$(BUILD_DIR)/dragonboard-410c-bootloader-emmc-linux-$(PKG_VERSION)

include $(INCLUDE_DIR)/package.mk

define Package/msm8916-boot-firmware
  SECTION:=boot
  CATEGORY:=Boot Loaders
  TITLE:=Qualcomm MSM8916 tz and sbl1 firmware
  URL:=https://www.96boards.org/documentation/consumer/dragonboard/dragonboard410c/
  DEPENDS:=@TARGET_qualcommsd
  HIDDEN:=1
endef

define Package/msm8916-boot-firmware/description
 Binary tz and sbl1 firmware images for the Qualcomm MSM8916 SoC, taken
 unmodified from the DragonBoard 410c bootloader release 176. The license
 text is staged together with the images. They are only staged for the image
 build, nothing is installed on the device.
endef

define Build/Compile
endef

define Package/msm8916-boot-firmware/install
endef

define Build/InstallDev
	$(INSTALL_DIR) $(STAGING_DIR_IMAGE)
	$(foreach f,tz sbl1, \
		$(INSTALL_DATA) $(PKG_BUILD_DIR)/$(f).mbn \
			$(STAGING_DIR_IMAGE)/msm8916-$(f).mbn;)
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/LICENSE $(STAGING_DIR_IMAGE)/msm8916-boot-firmware-LICENSE.txt
endef

$(eval $(call BuildPackage,msm8916-boot-firmware))
