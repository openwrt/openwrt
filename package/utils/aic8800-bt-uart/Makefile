include $(TOPDIR)/rules.mk

PKG_NAME:=aic8800-bt-uart
PKG_RELEASE:=1

PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/aic8800-bt-uart
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=AICSemi AIC8800 Bluetooth UART binding
  DEPENDS:=+kmod-btaic
  PKGARCH:=all
endef

define Package/aic8800-bt-uart/description
  Hotplug handler that binds btaic to the AIC8800D80 Bluetooth
  controller of the device tree once the Wi-Fi driver has loaded the
  Bluetooth firmware, and unbinds it when the Wi-Fi PHY goes away.
endef

define Build/Compile
endef

define Package/aic8800-bt-uart/install
	$(INSTALL_DIR) $(1)/etc/hotplug.d/ieee80211
	$(INSTALL_BIN) ./files/aic8800-bt-uart.hotplug \
		$(1)/etc/hotplug.d/ieee80211/20-aic8800-bt-uart
endef

$(eval $(call BuildPackage,aic8800-bt-uart))
