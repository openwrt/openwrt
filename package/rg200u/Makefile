include $(TOPDIR)/rules.mk

PKG_NAME:=rg200u
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=MIT
PKG_MAINTAINER:=NRadio C8-660 firmware maintainers
PKGARCH:=all

include $(INCLUDE_DIR)/package.mk

define Package/rg200u
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Quectel RG200U-CN 5G modem management tools
  DEPENDS:=+kmod-usb-serial-option
endef

define Package/rg200u/description
  CLI tools, hotplug support and first-boot setup for the Quectel RG200U-CN
  5G module on the NRadio C8-660. Provides AT-command access, APN and data
  call control, USB/NAT mode switching and DHCP interface binding.
endef

define Package/rg200u/conffiles
/etc/config/rg200u
endef

define Build/Compile
endef

define Package/rg200u/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) ./files/usr/bin/rg200u-ctl $(1)/usr/bin/rg200u-ctl
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/etc/config/rg200u $(1)/etc/config/rg200u
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/rg200u $(1)/etc/init.d/rg200u
	$(INSTALL_DIR) $(1)/etc/hotplug.d/net
	$(INSTALL_BIN) ./files/etc/hotplug.d/net/99-rg200u $(1)/etc/hotplug.d/net/99-rg200u
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) ./files/etc/uci-defaults/90-rg200u $(1)/etc/uci-defaults/90-rg200u
	$(INSTALL_BIN) ./files/etc/uci-defaults/99-rg200u-root-password $(1)/etc/uci-defaults/99-rg200u-root-password
endef

$(eval $(call BuildPackage,rg200u))
