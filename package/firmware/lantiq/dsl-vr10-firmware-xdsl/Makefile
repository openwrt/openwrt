# SPDX-License-Identifier: GPL-2.0-or-later
#
# VR10 (VRX320) xDSL PHY firmware, extracted at build time from the
# Netgear D7800 stock firmware image (the same blobs the stock firmware
# ships in /lib/firmware).

include $(TOPDIR)/rules.mk

PKG_NAME:=dsl-vr10-firmware-xdsl
# Decimalised from firmware version 07.07.0B.05.00.07
PKG_VERSION:=7.7.11.5.0.7
PKG_RELEASE:=1

NETGEAR_FW_VERSION:=V1.0.1.68
NETGEAR_FW_NAME:=D7800_FW_$(NETGEAR_FW_VERSION)

PKG_SOURCE:=$(NETGEAR_FW_NAME).zip
PKG_SOURCE_URL:=https://www.downloads.netgear.com/files/GDC/D7800/
PKG_HASH:=ab6b2c57356db41700bb779e20910a91ae0224461855b0206ea5b00c81bc59f3

PKG_FLAGS:=nonshared
PKG_LICENSE:=LicenseRef-Proprietary
PKG_MAINTAINER:=David Woodhouse <dwmw2@infradead.org>
PKG_BUILD_DIR:=$(BUILD_DIR)/$(PKG_NAME)-$(PKG_VERSION)

include $(INCLUDE_DIR)/package.mk

FW_BLOB:=dsl_vr10_firmware_xdsl-07.07.0B.05.00.07_07.07.05.04.00.01.bin
FW_BLOB_B:=dsl_vr10_firmware_xdsl-07.07.03.03.00.07_07.07.01.0C.00.02.bin

define Package/dsl-vr10-firmware-xdsl
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=VRX320 / VR10 CPE xDSL Annex A and B firmware
  DEPENDS:=@(TARGET_ipq806x||TARGET_intel_mips||TARGET_lantiq) @!BUILDBOT
endef

define Package/dsl-vr10-firmware-xdsl/description
  VRX320 / VR10 CPE VDSL and ADSL Annex A and B firmware, extracted from the
  Netgear D7800 $(NETGEAR_FW_VERSION) stock firmware image.
endef

define Build/Prepare
	rm -rf $(PKG_BUILD_DIR)
	mkdir -p $(PKG_BUILD_DIR)
	unzip -o -d $(PKG_BUILD_DIR) $(DL_DIR)/$(PKG_SOURCE) D7800-$(NETGEAR_FW_VERSION).img
	# The image is a DNI header + squashfs root; find the squashfs
	# offset and pull the firmware blob out of it.
	cd $(PKG_BUILD_DIR) && \
		off=$$$$(python3 -c "import sys; d=open('D7800-$(NETGEAR_FW_VERSION).img','rb').read(); print(d.find(b'hsqs'))") && \
		tail -c +$$$$((off + 1)) D7800-$(NETGEAR_FW_VERSION).img > rootfs.sqsh && \
		$(STAGING_DIR_HOST)/bin/unsquashfs4 -q -d sqfs rootfs.sqsh \
			"lib/firmware/$(FW_BLOB)" "lib/firmware/$(FW_BLOB_B)" && \
		cp sqfs/lib/firmware/$(FW_BLOB) sqfs/lib/firmware/$(FW_BLOB_B) .
endef

define Build/Compile
endef

define Package/dsl-vr10-firmware-xdsl/install
	$(INSTALL_DIR) $(1)/lib/firmware/
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/$(FW_BLOB) $(1)/lib/firmware/
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/$(FW_BLOB_B) $(1)/lib/firmware/
	ln -s $(FW_BLOB) $(1)/lib/firmware/lantiq-vr10-a.bin
	ln -s $(FW_BLOB_B) $(1)/lib/firmware/lantiq-vr10-b.bin
endef

$(eval $(call BuildPackage,dsl-vr10-firmware-xdsl))
