# Copyright (C) 2010-2012 OpenWrt.org
#
# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=6to4
PKG_RELEASE:=14
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/6to4
  SECTION:=net
  CATEGORY:=Network
  DEPENDS:=@IPV6 +kmod-sit
  TITLE:=IPv6-to-IPv4 configuration support
  MAINTAINER:=
  PKGARCH:=all
endef

define Package/6to4/description
Provides support for 6to4 tunnels in /etc/config/network.
Refer to https://openwrt.org/docs/guide-user/base-system/basic-networking
configuration details.
endef

define Build/Compile
endef

define Build/Configure
endef

define Package/6to4/install
	$(INSTALL_DIR) $(1)/lib/netifd/proto
	$(INSTALL_BIN) ./files/6to4.sh $(1)/lib/netifd/proto/6to4.sh
endef

$(eval $(call BuildPackage,6to4))
