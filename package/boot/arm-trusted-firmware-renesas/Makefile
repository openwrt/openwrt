# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=arm-trusted-firmware-renesas
PKG_RELEASE:=1
PKG_MAINTAINER:=Pavlos Tsoukalas <pavlos.tsoukalas.yj@renesas.com>

PKG_VERSION:=2.10
PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/renesas-rz/rzg_trusted-firmware-a
PKG_SOURCE_VERSION:=26356f1dd8ca6d1b1b3aa5b92aba476ba970acfb
PKG_SOURCE:=arm-trusted-firmware-renesas-$(PKG_VERSION)-$(PKG_SOURCE_VERSION).tar.zst
PKG_MIRROR_HASH:=478663315143f26cdf7d5f23ddcf0311baae26caa0cccceb7ef4c9282b8937dd

include $(INCLUDE_DIR)/kernel.mk
include $(INCLUDE_DIR)/trusted-firmware-a.mk
include $(INCLUDE_DIR)/package.mk

define Trusted-Firmware-A/Default
  BUILD_TARGET:=renesas
  TFA_IMAGE:=bl2.bin bl31.bin
  BOARD:=
  TRUSTED_BOARD_BOOT:=0
  COT:=
  RZ_FIRMWARE_UPDATE:=0
  SPD:=
  LOG_LEVEL:=20
endef

define Trusted-Firmware-A/smarc-rzg2l
  NAME:=Renesas SMARC-RZ/G2L
  PLAT:=g2l
  #BOARD:=smarc_2
  BOARD:=smarc_pmic_2
endef

TFA_TARGETS:= \
	smarc-rzg2l \

TFA_MAKE_FLAGS += \
	BOARD=$(BOARD) \
	TRUSTED_BOARD_BOOT=$(TRUSTED_BOARD_BOOT) \
	RZ_FIRMWARE_UPDATE=$(RZ_FIRMWARE_UPDATE) \
	LOG_LEVEL=$(LOG_LEVEL) \
	$(if $(SOC_TYPE),SOC_TYPE=$(SOC_TYPE)) \
	$(if $(SPI_FLASH),SPI_FLASH=$(SPI_FLASH)) \
	all

define Package/trusted-firmware-a/install
	$(INSTALL_DIR) $(STAGING_DIR_IMAGE)
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/build/$(PLAT)/release/bl2.bin $(STAGING_DIR_IMAGE)/$(BUILD_VARIANT)-bl2.img
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/build/$(PLAT)/release/bl31.bin $(STAGING_DIR_IMAGE)/$(BUILD_VARIANT)-bl31.bin
	@echo -e "\e[31mCreating bootparams.bin\e[0m"
	$(CURDIR)/create_boot_params.sh $(PKG_BUILD_DIR)/build/$(PLAT)/release/bl2.bin
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/build/$(PLAT)/release/bl2_bp.bin $(STAGING_DIR_IMAGE)/$(BUILD_VARIANT)-bl2_bp.img
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/build/$(PLAT)/release/bootparams.bin $(STAGING_DIR_IMAGE)/$(BUILD_VARIANT)-bootparams.img

endef

$(eval $(call BuildPackage/Trusted-Firmware-A))
