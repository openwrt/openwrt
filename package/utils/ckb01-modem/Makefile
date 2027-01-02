#
# Copyright (C) 2026 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=ckb01-modem
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-or-later
PKG_LICENSE_FILES:=
PKG_MAINTAINER:=AOYAGI Hideyuki <solact@gmail.com>
PKG_FLAGS:=nonshared

include $(INCLUDE_DIR)/package.mk

define Package/ckb01-modem
  PKGARCH:=all
  SECTION:=utils
  CATEGORY:=Base system
  TITLE:=OPPO CKB01 SDX55 modem heartbeat and MAC provisioning
  DEPENDS:=@TARGET_qualcommax_ipq807x +oatprsync
endef

define Package/ckb01-modem/description
  Runs the oatprsync heartbeat daemon, which sends SysDaemon
  HeartBeatSignal requests to the SDX55 modem of the OPPO CKB01
  (SoftBank Air Terminal 5) over the MHI IP_SW0 channel so that
  the modem watchdog does not force-reboot the AP; no listener
  is needed.  A uci-defaults script also fetches the stock
  MAC addresses from the modem (/data/devbak/DeviceMacData),
  which are not stored on the AP side, on first boot and
  stores them in the network and wireless configuration.
endef

define Build/Compile
endef

define Package/ckb01-modem/install
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/ckb01-modem.init $(1)/etc/init.d/ckb01-modem
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) ./files/99-ckb01-mac $(1)/etc/uci-defaults/99-ckb01-mac
endef

$(eval $(call BuildPackage,ckb01-modem))
