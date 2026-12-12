include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_VERSION:=2024.07
PKG_MAINTAINER:=Pavlos Tsoukalas <pavlos.tsoukalas.yj@renesas.com>
PKG_BUILD_DEPENDS:=(TARGET_renesas):arm-trusted-firmware-tools/host
PKG_SOURCE_URL:=https://github.com/renesas-rz/renesas-u-boot-cip.git
PKG_SOURCE_PROTO:=git
PKG_SOURCE_VERSION:=013e59f7aebc067f1018ab51c53563ab2854366c
PKG_SOURCE:=u-boot-$(PKG_VERSION)-$(PKG_SOURCE_VERSION).tar.zst
PKG_MIRROR_HASH:=069fdff3106d645878d804b3942193f13e4878a48ecbd56387dbe2b60b71345d

include $(INCLUDE_DIR)/u-boot.mk
include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/host-build.mk

define U-Boot/Default
  BUILD_TARGET:=renesas
  UBOOT_IMAGE:=u-boot.fip
  HIDDEN:=1
  FIP_COMPRESS:=
  UBOOT_CUSTOMIZE_CONFIG := \
      --disable ENV_IS_IN_MMC \
      --enable ENV_IS_IN_SPI_FLASH \
      --set-val ENV_OFFSET 0x120000 \
      --set-val ENV_SIZE 0x10000 \
      --set-val ENV_SECT_SIZE 0x10000 \
      --disable ENV_SECT_SIZE_AUTO \
      --set-val ENV_SPI_BUS 0 \
      --set-val ENV_SPI_CS 0 \
      --set-val ENV_SPI_MAX_HZ 1000000 \
      --set-val ENV_SPI_MODE 0x0 \
      --disable ENV_SPI_EARLY \
      --set-val ENV_ADDR 0x0
endef

define U-Boot/smarc-rzg2l
  NAME:=Renesas SMARC-RZG2L
  BUILD_SUBTARGET:=rzg2lx
  BUILD_DEVICES:=smarc-rzg2l
  UBOOT_CONFIG:=smarc-rzg2l
  BL2_SOC:=smarc-rzg2l
  DEPENDS:=+trusted-firmware-a-smarc-rzg2l
endef

UBOOT_TARGETS := \
	smarc-rzg2l \

ifdef CONFIG_TARGET_renesas
UBOOT_MAKE_FLAGS += $(UBOOT_IMAGE:.fip=.bin)
endif

define Build/fip-image
	$(if $(FIP_COMPRESS),\
		xz -f -e -k -9 -C crc32 $(STAGING_DIR_IMAGE)/$(if $(BL2_SOC),$(BL2_SOC),$(BUILD_SUBTARGET))-bl31.bin ;\
		xz -f -e -k -9 -C crc32 $(PKG_BUILD_DIR)/u-boot.bin
	)
	$(STAGING_DIR_HOST)/bin/fiptool create \
		--soc-fw $(STAGING_DIR_IMAGE)/$(if $(BL2_SOC),$(BL2_SOC),$(BUILD_SUBTARGET))-bl31.bin$(if $(FIP_COMPRESS),.xz) \
		--nt-fw $(PKG_BUILD_DIR)/u-boot.bin$(if $(FIP_COMPRESS),.xz) \
		$(PKG_BUILD_DIR)/u-boot.fip
endef

define Build/Configure
	$(call Build/Configure/U-Boot)
	sed -i 's/CONFIG_ENV_OFFSET=0xFFFE0000/CONFIG_ENV_OFFSET=0xF0000/' $(PKG_BUILD_DIR)/.config
	sed -i 's/CONFIG_ENV_SIZE=0x20000/CONFIG_ENV_SIZE=0x10000/' $(PKG_BUILD_DIR)/.config
	sed -i 's/CONFIG_SYS_MMC_ENV_PART=2/CONFIG_SYS_MMC_ENV_PART=0/' $(PKG_BUILD_DIR)/.config
	sed -i 's/# CONFIG_CMD_PART is not set/CONFIG_CMD_PART=y/' $(PKG_BUILD_DIR)/.config
endef

define Build/Compile
	$(call Build/Compile/U-Boot)
ifeq ($(UBOOT_IMAGE),u-boot.fip)
	$(call Build/fip-image)
endif
endef

ifdef CONFIG_TARGET_renesas
define Package/u-boot/install
endef
endif

define Build/InstallDev
	$(INSTALL_DIR) $(STAGING_DIR_IMAGE)
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/$(UBOOT_IMAGE) $(STAGING_DIR_IMAGE)/$(BUILD_VARIANT)-$(UBOOT_IMAGE)
endef

$(eval $(call BuildPackage/U-Boot))
