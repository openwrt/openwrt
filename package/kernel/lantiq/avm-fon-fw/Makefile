# SPDX-License-Identifier: GPL-2.0-or-later

include $(TOPDIR)/rules.mk

PKG_NAME:=avm-fon-fw
PKG_RELEASE:=1

PKG_MAINTAINER:=Matthias P. Walther <matthiaspeterw@aol.com>
PKG_LICENSE:=GPL-2.0-or-later
PKG_LICENSE_FILES:=LICENSE

PKG_FLAGS:=nonshared

include $(INCLUDE_DIR)/package.mk

define Package/avm-fon-fw-installer
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=AVM FRITZ!Box 7360 SL FON port firmware installer
  DEPENDS:=@TARGET_lantiq_xrx200 +kmod-avm-fon
endef

define Package/avm-fon-fw-installer/description
  Extracts the firmware of the Dialog SC14441 chip, which drives the
  analogue phone port of the AVM FRITZ!Box 7360 SL, from an official
  FRITZ!OS update image and installs it to /lib/firmware.
  The firmware is proprietary and not included; run
  avm_fon_fw_install.sh on the device to fetch and install it.
endef

define Build/Prepare
	$(INSTALL_DIR) $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
		$(TARGET_CONFIGURE_OPTS) \
		CFLAGS="$(TARGET_CFLAGS)" \
		LDFLAGS="$(TARGET_LDFLAGS)"
endef

define Package/avm-fon-fw-installer/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/avm_fon_fw_cutter $(1)/usr/sbin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/avm_fon_fw_install.sh $(1)/usr/sbin/
endef

$(eval $(call BuildPackage,avm-fon-fw-installer))
