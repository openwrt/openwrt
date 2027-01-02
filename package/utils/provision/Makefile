# Copyright (C) 2025 OpenWrt.org
#
# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=provision
PKG_RELEASE:=2

PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=Felix Fietkau <nbd@nbd.name>

include $(INCLUDE_DIR)/package.mk

define Package/provision
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=Utility for managing device provisioning data
  DEPENDS:=+ucode +ucode-mod-fs +ucode-mod-struct
endef

define Build/Compile
	:
endef

define Package/provision/install
	$(CP) ./files/* $(1)/
endef

$(eval $(call BuildPackage,provision))
