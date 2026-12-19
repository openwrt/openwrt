#
# Copyright (C) 2006-2026 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#
include $(TOPDIR)/rules.mk

PKG_NAME:=lzma
PKG_VERSION:=26.06
PKG_CPE_ID:=cpe:/a:7-zip:7-zip
PKG_LICENSE:=LGPL-2.1-or-later
PKG_LICENSE_FILES:=DOC/License.txt DOC/copying.txt

PKG_SOURCE:=7z$(subst .,,$(PKG_VERSION))-src.tar.xz
PKG_SOURCE_URL:=https://github.com/ip7z/7zip/releases/download/$(PKG_VERSION)
PKG_HASH:=a4e374c8f864f51df48c2cfd0e1413ec3b2ea030deae852d6a655402ebb61ac4

HOST_BUILD_PARALLEL:=1

HOST_MAKE_PATH:=CPP/7zip/Bundles/LzmaCon

include $(INCLUDE_DIR)/host-build.mk

TAR_OPTIONS := -C $(HOST_BUILD_DIR) $(TAR_OPTIONS)

HOST_MAKE_FLAGS += -f makefile.gcc \
	CFLAGS_WARN_WALL="-Wall -Wextra"

define Host/Install
	$(INSTALL_DIR) $(STAGING_DIR_HOST)/bin
	$(INSTALL_BIN) $(HOST_BUILD_DIR)/$(HOST_MAKE_PATH)/_o/lzma $(STAGING_DIR_HOST)/bin/lzma
endef

define Host/Clean
	rm -f $(STAGING_DIR_HOST)/bin/lzma
endef

$(eval $(call HostBuild))
