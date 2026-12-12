include $(TOPDIR)/rules.mk

PKG_DISTNAME:=u-boot
PKG_VERSION:=2026.10
PKG_RELEASE:=7

PKG_SOURCE:=$(PKG_DISTNAME)-$(PKG_VERSION).tar.bz2
PKG_SOURCE_URL:= \
	https://git.u-boot-project.org/u-boot/u-boot/-/releases/v$(PKG_VERSION)/downloads
PKG_URL:=https://docs.u-boot-project.org/en/latest/
PKG_HASH:=3f856da3cbbc93af51ff95fde18588a348b4a26723b01d9841e999d988481015
PKG_BUILD_DIR:=$(BUILD_DIR)/$(PKG_DISTNAME)-v$(PKG_VERSION)

PKG_BUILD_DEPENDS:=fstools UBOOT_TOOLS_FIT_SIGNATURE:openssl
PKG_CONFIG_DEPENDS:=CONFIG_UBOOT_TOOLS_FIT_SIGNATURE

PKG_LICENSE:=GPL-2.0 GPL-2.0+
PKG_LICENSE_FILES:=Licenses/README

PKG_BUILD_PARALLEL:=1
#PKG_FLAGS:=nonshared # Use PKGFLAGS instead of PKG_FLAGS for per-binary flags

include $(INCLUDE_DIR)/package.mk

define Package/dumpimage
	SECTION:=utils
	CATEGORY:=Utilities
	SUBMENU:=Boot Loaders
	DEPENDS:=+UBOOT_TOOLS_FIT_SIGNATURE:libopenssl
	TITLE:=dumpimage lists and extracts data from U-Boot images.
endef

define Package/dumpimage/description
	dumpimage lists and extracts data from U-Boot images.
	If -l is specified, dumpimage lists the components in
	image.Otherwise, dumpimage extracts the component at
	position to outfile.
endef

define Package/fit-check-sign
	SECTION:=utils
	CATEGORY:=Utilities
	SUBMENU:=Boot Loaders
	DEPENDS:=+UBOOT_TOOLS_FIT_SIGNATURE:libopenssl
	TITLE:=verify uImage.FIT
endef

define Package/fit-check-sign/config
	config UBOOT_TOOLS_FIT_SIGNATURE
		bool "Verify signatures"
		depends on PACKAGE_fit-check-sign
		help
		  Build fit_check_sign with OpenSSL's libcrypto to verify the
		  signatures of a uImage.FIT with the public keys given by -k.
		  Without it only the hashes are checked and any signature is
		  accepted. dumpimage is built from the same objects and then
		  depends on libopenssl as well.
endef

define Package/fit-check-sign/description
	fit_check_sign validates uImage.FIT hashes and signatures
endef

define Package/uboot-envtools
	SECTION:=utils
	CATEGORY:=Utilities
	SUBMENU:=Boot Loaders
	PKGFLAGS+=nonshared
	TITLE:=read/modify U-Boot bootloader environment
endef

define Package/uboot-envtools/description
	This package includes tools to read and modify U-Boot
	bootloader environment.
endef

define Package/uboot-envtools/conffiles
	/etc/config/ubootenv
	/etc/fw_env.config
	/etc/fw_sys.config
endef

define Build/Configure
	$(call Build/Compile/Default,tools-only_defconfig)

	$(PKG_BUILD_DIR)/scripts/config \
		--file $(PKG_BUILD_DIR)/.config \
		--disable TOOLS_KWBIMAGE \
		$(if $(CONFIG_UBOOT_TOOLS_FIT_SIGNATURE),,--disable TOOLS_LIBCRYPTO) \
		--disable TOOLS_MKEFICAPSULE
endef

MAKE_FLAGS += \
	ARCH="sandbox" \
	TARGET_CFLAGS="$(TARGET_CFLAGS)" \
	TARGET_LDFLAGS="$(TARGET_LDFLAGS)" \
	NO_PYTHON=1 \
	V=$(if $(findstring c,$(OPENWRT_VERBOSE)),1,)

define Build/Compile

ifneq ($(CONFIG_PACKAGE_uboot-envtools),)
	$(call Build/Compile/Default,envtools)
endif
ifneq ($(CONFIG_PACKAGE_dumpimage)$(CONFIG_PACKAGE_fit-check-sign),)
	$(call Build/Compile/Default,cross_tools)
endif

endef

define Package/dumpimage/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/tools/dumpimage $(1)/usr/bin
endef

define Package/fit-check-sign/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/tools/fit_check_sign $(1)/usr/bin
endef

define Package/uboot-envtools/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/tools/env/fw_printenv $(1)/usr/sbin
	$(LN) fw_printenv $(1)/usr/sbin/fw_setenv
	$(INSTALL_BIN) ./uboot-envtools/files/fw_printsys $(1)/usr/sbin
	$(INSTALL_BIN) ./uboot-envtools/files/fw_setsys $(1)/usr/sbin
	$(INSTALL_BIN) ./uboot-envtools/files/fw_loadenv $(1)/usr/sbin
	$(INSTALL_DIR) $(1)/etc/board.d
	$(INSTALL_DATA) ./uboot-envtools/files/fw_defaults $(1)/etc/board.d/05_fw_defaults
	$(INSTALL_DIR) $(1)/lib
	$(INSTALL_DATA) ./uboot-envtools/files/uboot-envtools.sh $(1)/lib
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(if $(wildcard ./uboot-envtools/files/$(BOARD)_$(SUBTARGET)), \
		$(INSTALL_DATA) ./uboot-envtools/files/$(BOARD)_$(SUBTARGET) \
		$(1)/etc/uci-defaults/30_uboot-envtools, \
		$(if $(wildcard ./uboot-envtools/files/$(BOARD)), \
			$(INSTALL_DATA) ./uboot-envtools/files/$(BOARD) \
			$(1)/etc/uci-defaults/30_uboot-envtools \
		) \
	)
endef

$(eval $(call BuildPackage,dumpimage))
$(eval $(call BuildPackage,fit-check-sign))
$(eval $(call BuildPackage,uboot-envtools))
