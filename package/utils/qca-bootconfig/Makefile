# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=qca-bootconfig
PKG_RELEASE:=1

PKG_MAINTAINER:=Samuele Barella <samuele.barella@unwired.at>
PKG_LICENSE:=GPL-2.0-only
PKG_LICENSE_FILES:=

include $(INCLUDE_DIR)/package.mk

define Package/qca-bootconfig
  SECTION:=utils
  CATEGORY:=Base system
  TITLE:=Utility for handling the QCA dual-boot info (0:BOOTCONFIG)
endef

define Package/qca-bootconfig/description
 Reads and changes the QCA dual-boot info in 0:BOOTCONFIG and
 0:BOOTCONFIG1, which selects the active firmware slot on IPQ40xx
 boards with the QSDK U-Boot, such as the Teltonika RUTX series.
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
		CC="$(TARGET_CC)" \
		CFLAGS="$(TARGET_CFLAGS) $(TARGET_CPPFLAGS)" \
		LDFLAGS="$(TARGET_LDFLAGS)"
endef

define Package/qca-bootconfig/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/qca-bootconfig $(1)/usr/sbin/
endef

$(eval $(call BuildPackage,qca-bootconfig))
