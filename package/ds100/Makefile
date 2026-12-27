include $(TOPDIR)/rules.mk

PKG_NAME:=ds100
PKG_VERSION:=1.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKGARCH:=all

include $(INCLUDE_DIR)/package.mk

define Package/ds100
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=Dinstar DS100 board support
endef

define Package/ds100/description
  Dinstar DS100 board helpers: cellular modem power-key sequencing,
  default hostname/timezone, and the initial LuCI/SSH root password.
endef

define Build/Compile
endef

define Package/ds100/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) ./files/usr/sbin/ds100-modem-power $(1)/usr/sbin/ds100-modem-power
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/ds100-modem $(1)/etc/init.d/ds100-modem
	$(INSTALL_DIR) $(1)/etc
	$(INSTALL_DATA) ./files/etc/ds100-release $(1)/etc/ds100-release
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) ./files/etc/uci-defaults/50-ds100-defaults $(1)/etc/uci-defaults/50-ds100-defaults
	$(INSTALL_BIN) ./files/etc/uci-defaults/60-ds100-wireless $(1)/etc/uci-defaults/60-ds100-wireless
	$(INSTALL_BIN) ./files/etc/uci-defaults/99-ds100-root-password $(1)/etc/uci-defaults/99-ds100-root-password
endef

$(eval $(call BuildPackage,ds100))
