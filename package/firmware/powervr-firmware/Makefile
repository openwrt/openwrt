# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=powervr-firmware
PKG_SOURCE_DATE:=2026-04-15
PKG_SOURCE_VERSION:=8a58f81883f7be458daa34e418cc4079f995b279
PKG_VERSION:=$(subst -,.,$(PKG_SOURCE_DATE))~$(call version_abbrev,$(PKG_SOURCE_VERSION))
PKG_RELEASE:=1

PKG_SOURCE:=linux-firmware-$(PKG_SOURCE_VERSION)-powervr.tar.gz
PKG_SOURCE_URL:=https://gitlab.freedesktop.org/imagination/linux-firmware/-/archive/$(PKG_SOURCE_VERSION)
PKG_SOURCE_URL_FILE:=linux-firmware-$(PKG_SOURCE_VERSION).tar.gz?path=powervr
PKG_HASH:=223990c4d8060ad01cfeafa47559b26f9a1b12269fdaea2242aac30d7224724e

PKG_LICENSE_SOURCE:=LICENSE.powervr-$(PKG_SOURCE_VERSION)

PKG_MAINTAINER:=Daniel Golle <daniel@makrotopia.org>
PKG_LICENSE:=LicenseRef-LICENSE.powervr
PKG_LICENSE_FILES:=LICENSE.powervr

include $(INCLUDE_DIR)/package.mk

TAR_OPTIONS+=--strip-components 1
TAR_CMD=$(HOST_TAR) -C $(1) $(TAR_OPTIONS)

define Download/powervr-license
  URL:=https://gitlab.freedesktop.org/imagination/linux-firmware/-/raw/$(PKG_SOURCE_VERSION)
  URL_FILE:=LICENSE.powervr
  FILE:=$(PKG_LICENSE_SOURCE)
  HASH:=1c9aa6bd6703a7ce1cdb879542fa1d8aca115a327bd819b193c971de9c53f402
endef
$(eval $(call Download,powervr-license))

define Package/powervr-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=Imagination PowerVR Rogue GPU firmware
  URL:=https://gitlab.freedesktop.org/imagination/linux-firmware
  PKGARCH:=all
endef

define Package/powervr-firmware/description
  Firmware images for the Imagination PowerVR Rogue GPUs supported by
  the powervr DRM driver, as published by Imagination Technologies.
endef

define Build/Prepare
	$(call Build/Prepare/Default)
	$(CP) $(DL_DIR)/$(PKG_LICENSE_SOURCE) $(PKG_BUILD_DIR)/LICENSE.powervr
endef

define Build/Compile
endef

define Package/powervr-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/powervr
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/powervr/rogue_*.fw $(1)/lib/firmware/powervr/
endef

$(eval $(call BuildPackage,powervr-firmware))
