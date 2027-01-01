# Copyright (C) 2025 OpenWrt.org
#
# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=cli
PKG_RELEASE:=15

PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=Felix Fietkau <nbd@nbd.name>

include $(INCLUDE_DIR)/package.mk

define Package/cli
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=OpenWrt CLI
  DEPENDS:=+ucode +ucode-mod-uline \
	+ucode-mod-ubus +ucode-mod-uloop \
	+ucode-mod-fs +ucode-mod-rtnl
endef

define Build/Compile
	:
endef

define Package/cli/install
	$(CP) ./files/* $(1)/
endef

$(eval $(call BuildPackage,cli))
