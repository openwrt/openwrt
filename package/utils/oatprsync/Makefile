#
# Copyright (C) 2026 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=oatprsync
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-or-later
PKG_LICENSE_FILES:=
PKG_MAINTAINER:=AOYAGI Hideyuki <solact@gmail.com>
PKG_FLAGS:=nonshared

include $(INCLUDE_DIR)/package.mk

define Package/oatprsync
  PKGARCH:=all
  SECTION:=utils
  CATEGORY:=Base system
  TITLE:=Client for the OPPO modem OatpRsyncApi/CmdAgent services
  DEPENDS:=+ucode-mod-fs +ucode-mod-socket +ucode-mod-struct
endef

define Package/oatprsync/description
  ucode client for the Thrift services exposed by the SDX55 modem
  firmware of the OPPO CKB01 (SoftBank Air Terminal 5): file
  transfer (OatpRsyncApi), command execution (CmdAgent) and the
  SysDaemon heartbeat.  Replaces the proprietary oatprsync binary.
endef

define Build/Compile
endef

define Package/oatprsync/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) ./files/oatprsync.uc $(1)/usr/sbin/oatprsync
endef

$(eval $(call BuildPackage,oatprsync))
