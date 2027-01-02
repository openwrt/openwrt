#
# Copyright (C) 2006-2020 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#
include $(TOPDIR)/rules.mk

PKG_NAME:=firmware-utils
PKG_RELEASE:=1

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL=https://github.com/dangowrt/firmware-utils.git
PKG_SOURCE_DATE:=2026-12-10
PKG_SOURCE_VERSION:=a22b91a884f8e69eee420953e7237d0b9452bc74
PKG_MIRROR_HASH:=023fa71ee1b029a778f72eb6b94d4b89e33487e13c70a26b8e0f583251c02e71

include $(INCLUDE_DIR)/host-build.mk
include $(INCLUDE_DIR)/cmake.mk

$(eval $(call HostBuild))
