# amd-ucode.img is generated, so WHENCE does not list it
define Package/amd64-microcode
  $(call Package/firmware-default,AMD64 CPU microcode,@TARGET_x86)
  LICENSE:=LicenseRef-LICENSE.amd-ucode
  LICENSE_CMD:=
  LICENSE_FILES:=LICENSES/LICENSE.amd-ucode
endef

define Package/amd64-microcode/install
	$(INSTALL_DIR) $(1)/boot
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/amd-ucode.img $(1)/boot/amd-ucode.img
endef

$(eval $(call BuildPackage,amd64-microcode))

Package/amdgpu-firmware = $(call Package/firmware-default,AMDGPU Video Driver firmware)
define Package/amdgpu-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/amdgpu
	$(CP) \
		$(PKG_BUILD_DIR)/amdgpu/*.bin \
		$(1)/lib/firmware/amdgpu
endef

$(eval $(call BuildPackage,amdgpu-firmware))

Package/radeon-firmware = $(call Package/firmware-default,Radeon Video Driver firmware)
define Package/radeon-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/radeon
	$(CP) \
		$(PKG_BUILD_DIR)/radeon/*.bin \
		$(1)/lib/firmware/radeon
endef

$(eval $(call BuildPackage,radeon-firmware))
