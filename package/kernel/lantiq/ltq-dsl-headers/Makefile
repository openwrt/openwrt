# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=ltq-dsl-headers
PKG_RELEASE:=1

PKG_MAINTAINER:=David Woodhouse <dwmw2@infradead.org>
PKG_LICENSE:=GPL-2.0-or-later
PKG_LICENSE_FILES:=src/lantiq_atm.h src/lantiq_ptm.h

include $(INCLUDE_DIR)/package.mk

define Package/ltq-dsl-headers
  SECTION:=sys
  CATEGORY:=Kernel modules
  SUBMENU:=Network Devices
  TITLE:=Lantiq DSL MEI/TC interface headers
  BUILDONLY:=1
endef

define Package/ltq-dsl-headers/description
  The lantiq_atm.h and lantiq_ptm.h headers describing the interface
  between the Lantiq DSL MEI drivers and the ATM/PTM TC drivers:
  showtime notifications and the OAM/erb cell paths. The interface is
  private to these out-of-tree drivers, so the headers live here
  rather than in a kernel patch.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
endef

define Build/Compile
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include
	$(CP) ./src/lantiq_atm.h $(1)/usr/include/
	$(CP) ./src/lantiq_ptm.h $(1)/usr/include/
endef

$(eval $(call BuildPackage,ltq-dsl-headers))
