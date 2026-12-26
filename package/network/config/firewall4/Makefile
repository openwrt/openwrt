#
# Copyright (C) 2021 Jo-Philipp Wich <jo@mein.io>
#

include $(TOPDIR)/rules.mk

PKG_NAME:=firewall4
PKG_RELEASE:=1

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL=$(PROJECT_GIT)/project/firewall4.git
PKG_SOURCE_DATE:=2026-12-23
PKG_SOURCE_VERSION:=59a9db83258a532563e12eb61baac54f839d6634
PKG_MIRROR_HASH:=c5936688be5d203ec96037c0b0eb35389835b9b5e6decf2ccd7c9fc69d8f282d
PKG_MAINTAINER:=
PKG_LICENSE:=ISC

include $(INCLUDE_DIR)/package.mk

define Package/firewall4
  SECTION:=net
  CATEGORY:=Base system
  TITLE:=OpenWrt 4th gen firewall
  DEPENDS:= \
	+kmod-nft-core +kmod-nft-fib +kmod-nft-offload \
	+kmod-nft-nat \
	+nftables-json \
	+ucode +ucode-mod-fs +ucode-mod-ubus +ucode-mod-uci
  EXTRA_DEPENDS:=ucode (>=2022.03.22)
  PROVIDES:=uci-firewall
  DEFAULT_VARIANT:=1
endef

define Package/firewall4/description
 This package provides an nftables-based implementation of the UCI firewall
 sharing the same configuration format.
endef

define Package/firewall4/conffiles
/etc/config/firewall
/etc/nftables.d/
endef

define Package/firewall4/install
	$(CP) -a $(PKG_BUILD_DIR)/root/* $(1)/
	$(if $(wildcard ./files/firewall.config),
		$(INSTALL_CONF) ./files/firewall.config $(1)/etc/config/firewall
	)
endef

define Build/Compile
endef

$(eval $(call BuildPackage,firewall4))
