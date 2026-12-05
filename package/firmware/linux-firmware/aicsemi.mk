Package/aic8800d80-firmware = $(call Package/firmware-default,AICSemi AIC8800D80 firmware,,LICENSES/LICENSE.aic)
define Package/aic8800d80-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/aic/aic8800d80
	$(INSTALL_DATA) \
		$(PKG_BUILD_DIR)/aic/aic8800d80/aic_userconfig_8800d80.txt \
		$(PKG_BUILD_DIR)/aic/aic8800d80/fmacfw_8800d80_u02.bin \
		$(PKG_BUILD_DIR)/aic/aic8800d80/fw_adid_8800d80_u02.bin \
		$(PKG_BUILD_DIR)/aic/aic8800d80/fw_patch_8800d80_u02.bin \
		$(PKG_BUILD_DIR)/aic/aic8800d80/fw_patch_table_8800d80_u02.bin \
		$(1)/lib/firmware/aic/aic8800d80
endef

$(eval $(call BuildPackage,aic8800d80-firmware))
