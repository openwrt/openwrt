#
# Copyright (C) 2014 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=linux-firmware
PKG_VERSION:=20261124
PKG_RELEASE:=5

PKG_SOURCE_URL:=@KERNEL/linux/kernel/firmware
PKG_SOURCE:=$(PKG_NAME)-$(PKG_VERSION).tar.xz
PKG_HASH:=2cabe10253005f55bf4bbc0ebb25c0964d66f7c4121ffa47853ff1e70ea1aa54

PKG_MAINTAINER:=Felix Fietkau <nbd@nbd.name>

SCAN_DEPS = *.mk

include $(INCLUDE_DIR)/package.mk

RSTRIP:=:
STRIP:=:

define Package/firmware-default
  SECTION:=firmware
  CATEGORY:=Firmware
  URL:=https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git
  TITLE:=$(1)
  DEPENDS:=$(2)
  LICENSE_CMD:=$(SCRIPT_DIR)/whence-licenses.sh $(if $(CONFIG_BUILDBOT),,--strict) $(PKG_BUILD_DIR)
  $(if $(3),PKGFLAGS:=$(3))
endef

define Build/Compile

endef

# Staged whenever this package builds, so a bootloader that embeds the
# blob needs only a build dependency, not the firmware package
ifneq ($(CONFIG_TARGET_mediatek_filogic),)
define Build/InstallDev
	$(INSTALL_DIR) $(STAGING_DIR_IMAGE)
	cat \
		$(PKG_BUILD_DIR)/airoha/EthMD32.dm.bin \
		$(PKG_BUILD_DIR)/airoha/EthMD32.DSP.bin \
		> $(STAGING_DIR_IMAGE)/EthMD32.bin
endef
endif

include $(wildcard ./*.mk)
#$(eval $(call BuildPackage,linux-firmware))
