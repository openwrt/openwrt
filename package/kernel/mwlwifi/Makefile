#
# Copyright (C) 2014-2016 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=mwlwifi
PKG_RELEASE:=5

PKG_LICENSE:=ISC
PKG_LICENSE_FILES:=

PKG_SOURCE_URL:=https://github.com/kaloz/mwlwifi
PKG_SOURCE_PROTO:=git
PKG_SOURCE_DATE:=2025-02-06
PKG_SOURCE_VERSION:=db97edf20fadea2617805006f5230665fadc6a8c
PKG_MIRROR_HASH:=b5464cf6d57d87f6ce5f13bd2320c7e7e671a3152a74f4ef004382f898b89ecf

PKG_MAINTAINER:=Imre Kaloz <kaloz@openwrt.org>
PKG_BUILD_PARALLEL:=1
PKG_FLAGS:=nonshared
PKG_CONFIG_DEPENDS += CONFIG_MWLWIFI_8864_CSA_FIX CONFIG_MWLWIFI_8864_BEACON_RATES

include $(INCLUDE_DIR)/kernel.mk
include $(INCLUDE_DIR)/package.mk

define KernelPackage/mwlwifi
  SUBMENU:=Wireless Drivers
  TITLE:=Marvell 88W8864/88W8897/88W8964/88W8997 wireless driver
  DEPENDS:=+kmod-mac80211 +@DRIVER_11AC_SUPPORT @PCI_SUPPORT @TARGET_mvebu
  FILES:=$(PKG_BUILD_DIR)/mwlwifi.ko
  AUTOLOAD:=$(call AutoLoad,50,mwlwifi)
endef

define KernelPackage/mwlwifi/config
  config MWLWIFI_8864_CSA_FIX
    bool "Experimental 88W8864 first-beacon VHT fix"
    depends on PACKAGE_mwlwifi-firmware-88w8864
    default n
    help
      Build a locally modified 7.2.9.27 RAM firmware image to update VHT
      Operation before the first beacon after a firmware channel switch.
      Unknown input firmware is rejected. This does not change radar
      detection. See package/kernel/mwlwifi/firmware/README.md.

  config MWLWIFI_8864_BEACON_RATES
    bool "Use OFDM basic beacon rate when 2.4 GHz legacy rates are disabled"
    depends on PACKAGE_mwlwifi-firmware-88w8864
    default n
    help
      For a 2.4 GHz BSS advertising no CCK rates, use its lowest OFDM
      basic rate. Any CCK support preserves the original 1 Mbit/s rate.
      This follows the rates advertised by hostapd, including legacy_rates,
      custom basic_rate/supported_rates and cell_density settings.
      The 5 GHz path is unchanged. This is not beacon_rate UCI support.
endef

ifneq ($(filter y,$(CONFIG_MWLWIFI_8864_CSA_FIX) $(CONFIG_MWLWIFI_8864_BEACON_RATES)),)
define Build/FirmwareFixups
	$(STAGING_DIR_HOST)/bin/python3 $(CURDIR)/firmware/build-fixups.py \
		$(if $(filter y,$(CONFIG_MWLWIFI_8864_BEACON_RATES)),--beacon-rates) $(if $(filter y,$(CONFIG_MWLWIFI_8864_CSA_FIX)),,--beacon-only) \
		--cc "$(TARGET_CC)" --objcopy "$(TARGET_CROSS)objcopy" \
		--nm "$(TARGET_CROSS)nm" \
		$(PKG_BUILD_DIR)/bin/firmware/88W8864.bin \
		$(PKG_BUILD_DIR)/bin/firmware/88W8864-fixed.bin
endef
endif

NOSTDINC_FLAGS := \
	$(KERNEL_NOSTDINC_FLAGS) \
	-I$(PKG_BUILD_DIR) \
	-I$(STAGING_DIR)/usr/include/mac80211-backport/uapi \
	-I$(STAGING_DIR)/usr/include/mac80211-backport \
	-I$(STAGING_DIR)/usr/include/mac80211/uapi \
	-I$(STAGING_DIR)/usr/include/mac80211 \
	-include backport/backport.h \
	-Wno-unused-result

define Build/Compile
	+$(KERNEL_MAKE) $(PKG_JOBS) \
		M="$(PKG_BUILD_DIR)" \
		NOSTDINC_FLAGS="$(NOSTDINC_FLAGS)" \
		modules
	$(call Build/FirmwareFixups)
endef

define Package/mwlwifi-firmware-default
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=Marvell $(1) firmware
  DEPENDS:=+kmod-mwlwifi @TARGET_mvebu
endef

define Package/mwlwifi-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware
	$(INSTALL_DIR) $(1)/lib/firmware/mwlwifi
	$(CP) $(PKG_BUILD_DIR)/bin/firmware/$(2) $(1)/lib/firmware/mwlwifi/
	$(CP) $(PKG_BUILD_DIR)/bin/firmware/Marvell_license.txt $(1)/lib/firmware/mwlwifi/$(2).Marvell_license.txt
endef

define Package/mwlwifi-firmware-88w8864
$(call Package/mwlwifi-firmware-default,88W8864)
endef

define Package/mwlwifi-firmware-88w8864/install
	$(call Package/mwlwifi-firmware/install,$(1),88W8864.bin)
	$(if $(filter y,$(CONFIG_MWLWIFI_8864_CSA_FIX) $(CONFIG_MWLWIFI_8864_BEACON_RATES)),$(INSTALL_DATA) $(PKG_BUILD_DIR)/bin/firmware/88W8864-fixed.bin $(1)/lib/firmware/mwlwifi/88W8864.bin)
endef

define Package/mwlwifi-firmware-88w8897
$(call Package/mwlwifi-firmware-default,88W8897)
endef

define Package/mwlwifi-firmware-88w8897/install
	$(call Package/mwlwifi-firmware/install,$(1),88W8897.bin)
endef

define Package/mwlwifi-firmware-88w8964
$(call Package/mwlwifi-firmware-default,88W8964)
endef

define Package/mwlwifi-firmware-88w8964/install
	$(call Package/mwlwifi-firmware/install,$(1),88W8964.bin)
endef

define Package/mwlwifi-firmware-88w8997
$(call Package/mwlwifi-firmware-default,88W8997)
endef

define Package/mwlwifi-firmware-88w8997/install
	$(call Package/mwlwifi-firmware/install,$(1),88W8997.bin)
endef

$(eval $(call KernelPackage,mwlwifi))
$(eval $(call BuildPackage,mwlwifi-firmware-88w8864))
$(eval $(call BuildPackage,mwlwifi-firmware-88w8897))
$(eval $(call BuildPackage,mwlwifi-firmware-88w8964))
$(eval $(call BuildPackage,mwlwifi-firmware-88w8997))
