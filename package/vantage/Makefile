# SPDX-License-Identifier: GPL-2.0-only
#
# Compatibility metapackage for the bare "vantage" entry in the requested
# default package list. Upstream Vantage is published as the LuCI dashboard
# (luci-app-vantage) and theme (luci-theme-vantage); there is no package
# literally named "vantage" in the public OpenWrt or Vantage feeds.

include $(TOPDIR)/rules.mk

PKG_NAME:=vantage
PKG_VERSION:=1.4.1
PKG_RELEASE:=1
PKG_LICENSE:=GPL-3.0-or-later

include $(INCLUDE_DIR)/package.mk

define Package/vantage
  SECTION:=luci
  CATEGORY:=LuCI
  TITLE:=Vantage dashboard and theme (metapackage)
  DEPENDS:=+luci-app-vantage +luci-theme-vantage
  PKGARCH:=all
endef

define Package/vantage/description
  Installs the Vantage live dashboard and LuCI theme together.
  The actual implementations are provided by luci-app-vantage and
  luci-theme-vantage from https://github.com/anothaDev/luci-theme-vantage.
endef

define Build/Compile
endef

define Package/vantage/install
	true
endef

$(eval $(call BuildPackage,vantage))
