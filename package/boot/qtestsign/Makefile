# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=qtestsign
PKG_RELEASE:=1

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/msm8916-mainline/qtestsign.git
PKG_SOURCE_DATE:=2026-07-10
PKG_SOURCE_VERSION:=0eef3b552b1ada848f22bad38ab2e40407307c5b
PKG_MIRROR_HASH:=059b3d3a59d02d8600f5f0f0a83af1140b57f045fd4e74e71a9916104a3a6ef1

PKG_MAINTAINER:=Yoonji Park <koreapyj@dcmys.kr>
PKG_LICENSE:=GPL-2.0-only BSD-3-Clause
PKG_LICENSE_FILES:=COPYING

PKG_HOST_ONLY:=1

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/host-build.mk

define Package/qtestsign
  SECTION:=boot
  CATEGORY:=Boot Loaders
  TITLE:=Qualcomm MBN test signing tool
  URL:=https://github.com/msm8916-mainline/qtestsign
  BUILDONLY:=1
endef

$(eval $(call TestHostCommand,python3-cryptography, \
	Please install the Python3 cryptography module, \
	$(STAGING_DIR_HOST)/bin/python3 -c 'import cryptography'))

define Host/Compile
endef

# qtestsign.py imports the "mbn" package from its own directory
define Host/Install
	$(INSTALL_DIR) $(STAGING_DIR_HOST)/lib/qtestsign/mbn $(STAGING_DIR_HOST)/bin
	$(INSTALL_BIN) $(HOST_BUILD_DIR)/qtestsign.py $(STAGING_DIR_HOST)/lib/qtestsign/
	$(INSTALL_DATA) $(HOST_BUILD_DIR)/mbn/*.py $(STAGING_DIR_HOST)/lib/qtestsign/mbn/
	$(LN) ../lib/qtestsign/qtestsign.py $(STAGING_DIR_HOST)/bin/qtestsign
endef

define Host/Clean
	rm -rf $(STAGING_DIR_HOST)/lib/qtestsign
	rm -f $(STAGING_DIR_HOST)/bin/qtestsign
endef

$(eval $(call BuildPackage,qtestsign))
$(eval $(call HostBuild))
