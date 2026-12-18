# SPDX-License-Identifier: GPL-2.0-only
#
# Firmware and runtime configuration for the Siflower SF19A2890 WiFi
# driver (vendor sf_smac, packaged as kmod-sfwifi), from Siflower's
# MIT-licensed 1806 SDK: the a28fullmask variant, with the LMAC firmware
# from a28fullmask/memory-opt/. files/sf_rf_expa_config.ini holds the
# Tenda AC10 V5's external PA control values, from its original firmware.
#
# The driver requests the .bin blobs as "siflower/<name>" or by bare
# name, and the .ini configs relative to /lib/firmware.

include $(TOPDIR)/rules.mk

PKG_NAME:=sfwifi-firmware
# Firmware vintage: Siflower 1806 SDK (openwrt-18.06 based)
PKG_VERSION:=2018.06
PKG_RELEASE:=1

PKG_MAINTAINER:=Naresh Solanki <naresh.solanki.2011@gmail.com>
PKG_LICENSE:=MIT
PKG_LICENSE_FILES:=LICENSE

PKG_FLAGS:=nonshared

include $(INCLUDE_DIR)/package.mk

SDK_COMMIT:=d5c6ffd0a992b2dea9bd18aa6f76043ee1ef6957
SDK_URL:=https://raw.githubusercontent.com/BPI-SINOVOIP/BPI-WiFi5-Siflower/$(SDK_COMMIT)/openwrt-18.06/package/kernel/sf_smac/config
SDK_PREFIX:=$(PKG_NAME)-$(PKG_VERSION)-

# 1: directory below SDK_URL, 2: file name, 3: sha256
define SdkFile
SDK_FILES+=$(2)
define Download/$(2)
  URL:=$(SDK_URL)$(1)
  URL_FILE:=$(2)
  FILE:=$(SDK_PREFIX)$(2)
  HASH:=$(3)
endef
$$(eval $$(call Download,$(2)))
endef

$(eval $(call SdkFile,/a28fullmask,agcram.bin,84232168ceb503756d5c391426c7001a269e1629ec0ba6ec76eb4d2abbc4a6d7))
$(eval $(call SdkFile,/a28fullmask,agcram_24g.bin,3d7e55115062c367515526de39fba95f05377462c27226473a37ed2e744d262e))
$(eval $(call SdkFile,/a28fullmask,ldpcram.bin,d969369391a2a928d1f5ea8531c51efcf0f0cc9827f7c07bd5a791f5e2497711))
$(eval $(call SdkFile,/a28fullmask,rf_default_reg.bin,066a59112c119738ef0bac169a0074193ec032fdf4c1b3141c89a8d5dfa20232))
$(eval $(call SdkFile,/a28fullmask/1.13.001,rf_pmem.bin,4d7ce9a76cadbb0c1c79e47cc7924f6805af2fa3a29f451025cd089b273de320))
$(eval $(call SdkFile,/a28fullmask/memory-opt,sf1688_hb_fmac.bin,1c3e56db51527661dac410f971f8c69e0b33856bdc2a4cd0c4fbcc86062d49cd))
$(eval $(call SdkFile,/a28fullmask/memory-opt,sf1688_lb_fmac.bin,656309b75795b45dd8dd3a3f7c94177a8a8993cb3689f49079362e5b972c10ae))
$(eval $(call SdkFile,/a28fullmask,default_hb_txpower_table.ini,19cc19a84e7e9df8c594853f4fec5a737cd79ffb21b702435dc6c2151b95f532))
$(eval $(call SdkFile,/a28fullmask,default_hb_txpower_table_expa.ini,a7645b0d7a5ba44e35732e2ef788c519bbe599f05a71b468ee12f88da2a16119))
$(eval $(call SdkFile,/a28fullmask,default_hb_txpower_table_expa_low_power.ini,acf675d38945169b9b36a98ceaa38a47570f4c5e804143a7634737033ba7c02c))
$(eval $(call SdkFile,/a28fullmask,default_lb_txpower_table.ini,be7e568f0ef7db672956d02fa80eaaaf3881cc79bf8d536821d88ee52b71b944))
$(eval $(call SdkFile,/a28fullmask,default_lb_txpower_table_expa.ini,07918fe66f2f91ff7b6717ef91b8fc1f1cd936d2860d433f05cf38a4354e5be6))
$(eval $(call SdkFile,/a28fullmask,dig_gaintable.ini,3c592ceec6450bc6f0bc751efdde4b00909f594cbff6bb900c727ead8a183f60))
$(eval $(call SdkFile,/a28fullmask,dig_gaintable_expa.ini,4ad4fee3a6d1bce42dc65d15fb9d111ff87253b5636f3287bdc743e996e8ccfb))
$(eval $(call SdkFile,/a28fullmask,rf_gain_table.ini,696c15967eb73d27aa3a32a6a5ee6c1188e3f018edc9c5b3411509c19eabea2a))
$(eval $(call SdkFile,/a28fullmask,rf_trx_path.ini,2c07cbd6dc4c0e6a46ca2ba516b8fcb524a3e44f3348905b2049d721df794234))
$(eval $(call SdkFile,/a28fullmask,temperature_control.ini,96517eb1124218993cacf2d03559ad996fc7069782771ea28050bb575bce4e7a))
$(eval $(call SdkFile,/cali_table,txp_offset_sleepmode_low.ini,a681e7c45a4449b2b0b8d3b95615da64b3226a043fbed5af38ddc57d4d228708))
$(eval $(call SdkFile,/cali_table,txp_offset_sleepmode_low_second.ini,1c2101b4fbe8c25d30141552ee76b067bd0485ebe5cb6bd0c0059026c76782c5))
$(eval $(call SdkFile,,siwifi_aetnensis.ini,6765c540937568ed158c41fa5ff524e9bd89b4693deb1242ed6da46a07b5a669))
$(eval $(call SdkFile,,siwifi_settings.ini,04c9cae1f55f5c08127c6c12c335b7751308bf5adab373a7b785ad4b2318ef4e))

define Package/sfwifi-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=Siflower SF19A2890 WiFi firmware
  DEPENDS:=@TARGET_siflower_sf19a2890
endef

define Package/sfwifi-firmware/description
  LMAC (SFDSP) firmware, AGC/LDPC RAM images, RF firmware and runtime
  configuration files for the Siflower SF19A2890 FullMAC WiFi driver
  (sfwifi / kmod-sfwifi).
endef

define Build/Compile
endef

define Package/sfwifi-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/siflower
	$(INSTALL_DATA) ./files/sf_rf_expa_config.ini $(1)/lib/firmware/
	$(foreach f,$(filter %.ini,$(SDK_FILES)), \
		$(INSTALL_DATA) $(DL_DIR)/$(SDK_PREFIX)$(f) $(1)/lib/firmware/$(f); \
	)
	$(foreach f,$(filter %.bin,$(SDK_FILES)), \
		$(INSTALL_DATA) $(DL_DIR)/$(SDK_PREFIX)$(f) $(1)/lib/firmware/siflower/$(f); \
		$(LN) siflower/$(f) $(1)/lib/firmware/$(f); \
	)
endef

$(eval $(call BuildPackage,sfwifi-firmware))
