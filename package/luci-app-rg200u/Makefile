include $(TOPDIR)/rules.mk

PKG_NAME:=luci-app-rg200u
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=MIT
PKG_MAINTAINER:=NRadio C8-660 firmware maintainers
PKGARCH:=all

include $(INCLUDE_DIR)/package.mk

define Package/luci-app-rg200u
  SECTION:=luci
  CATEGORY:=LuCI
  SUBMENU:=3. Applications
  TITLE:=LuCI support for Quectel RG200U-CN modem
  DEPENDS:=+luci-base +rg200u
endef

define Package/luci-app-rg200u/description
  LuCI web interface for managing the Quectel RG200U-CN 5G module:
  status, signal, SIM, APN dialing, USB/NAT modes and an AT console.
endef

define Build/Compile
endef

define Package/luci-app-rg200u/install
	$(INSTALL_DIR) $(1)/www/luci-static/resources/view
	$(INSTALL_DATA) ./htdocs/luci-static/resources/view/rg200u.js $(1)/www/luci-static/resources/view/rg200u.js
	$(INSTALL_DIR) $(1)/usr/share/luci/menu.d
	$(INSTALL_DATA) ./root/usr/share/luci/menu.d/luci-app-rg200u.json $(1)/usr/share/luci/menu.d/luci-app-rg200u.json
	$(INSTALL_DIR) $(1)/usr/share/rpcd/acl.d
	$(INSTALL_DATA) ./root/usr/share/rpcd/acl.d/luci-app-rg200u.json $(1)/usr/share/rpcd/acl.d/luci-app-rg200u.json
endef

$(eval $(call BuildPackage,luci-app-rg200u))
