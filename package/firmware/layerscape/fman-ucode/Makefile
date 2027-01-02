#
# Copyright (C) 2016 Jiang Yutang <jiangyutang1978@gmail.com>
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=fman-ucode
PKG_VERSION:=6.18.2.1.0.0
PKG_RELEASE:=2

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/nxp-qoriq/qoriq-fm-ucode
PKG_SOURCE_VERSION:=lf-6.18.2-1.0.0
PKG_MIRROR_HASH:=155b74a390c8eefc7767b68993eb41cf04ac6d578ae53eb82cff40a1c1251375

PKG_FLAGS:=nonshared

include $(INCLUDE_DIR)/package.mk

define Package/layerscape-fman
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=NXP FMan ucode
  DEPENDS:=@TARGET_layerscape||TARGET_qoriq
  DEFAULT:=y if TARGET_layerscape_armv8_64b||TARGET_qoriq
  HIDDEN:=1
endef

define Package/fman-ucode-p1023
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=NXP QorIQ P1023 FMan v2 microcode
  DEPENDS:=@TARGET_mpc85xx_p1020
endef

define Package/fman-ucode-p1023/description
  Freescale/NXP QorIQ P1023 Frame Manager (FMan v2) RISC microcode
  (version 160.0.18 for P1023 r1.1) installed to /lib/firmware for
  dynamic loading by the P1023 FMan driver.
endef

define Build/Compile
endef

define Build/InstallDev
	$(INSTALL_DIR) $(STAGING_DIR_IMAGE)
	$(CP) $(PKG_BUILD_DIR)/fsl_fman_ucode_ls1043_r1.1_106_4_18.bin \
		$(STAGING_DIR_IMAGE)/fsl_ls1043a-rdb-fman.bin
	$(CP) $(PKG_BUILD_DIR)/fsl_fman_ucode_ls1046_r1.0_106_4_18.bin \
		$(STAGING_DIR_IMAGE)/fsl_ls1046a-rdb-fman.bin
	$(CP) $(PKG_BUILD_DIR)/fsl_fman_ucode_t4240_r2.0_106_4_18.bin \
		$(STAGING_DIR_IMAGE)/fsl_t4240-rdb-fman.bin
endef

define Package/fman-ucode-p1023/install
	$(INSTALL_DIR) $(1)/lib/firmware
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/fsl_fman_ucode_p1023_r1.1_160_0_18.bin \
		$(1)/lib/firmware/fsl_fman_ucode_p1023.bin
endef

$(eval $(call BuildPackage,layerscape-fman))
$(eval $(call BuildPackage,fman-ucode-p1023))
