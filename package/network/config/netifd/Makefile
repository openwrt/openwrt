include $(TOPDIR)/rules.mk

PKG_NAME:=netifd
PKG_RELEASE:=3

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL=$(PROJECT_GIT)/project/netifd.git
PKG_SOURCE_DATE:=2026-12-23
PKG_SOURCE_VERSION:=58202c3dcd34f5dab9e9ecc60ef82adcbae29d36
PKG_MIRROR_HASH:=6d2ab78ac2d335498af157c08020f2c1e156cd0f7331f7e66c4efd8381a8f4f8
PKG_MAINTAINER:=Felix Fietkau <nbd@nbd.name>

PKG_LICENSE:=GPL-2.0
PKG_LICENSE_FILES:=

PKG_BUILD_FLAGS:=lto

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/cmake.mk

define Package/netifd
  SECTION:=base
  CATEGORY:=Base system
  DEPENDS:=+libuci +libnl-tiny +libubus +ubus +ubusd +jshn +libubox +libudebug \
	+ucode +ucode-mod-fs \
	+NETIFD_UCODE:ucode-mod-ubus +NETIFD_UCODE:ucode-mod-uloop \
	+NETIFD_UCODE:ucode-mod-uci
  TITLE:=OpenWrt Network Interface Configuration Daemon
endef

PKG_CONFIG_DEPENDS += CONFIG_NETIFD_UCODE

define Package/netifd/config
	config NETIFD_UCODE
		bool "Enable embedded ucode support"
		default y
		help
		  Enable embedded ucode VM, wireless setup, and protocol handler
		  support in netifd.
endef

define Package/netifd/conffiles
/etc/udhcpc.user
/etc/udhcpc.user.d/
endef

TARGET_CFLAGS += \
	-I$(STAGING_DIR)/usr/include/libnl-tiny \
	-I$(STAGING_DIR)/usr/include

CMAKE_OPTIONS += \
	-DLIBNL_LIBS=-lnl-tiny \
	-DDEBUG=1 \
	-DUCODE=$(if $(CONFIG_NETIFD_UCODE),ON,OFF)

define Package/netifd/install
	$(INSTALL_DIR) $(1)/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/netifd $(1)/sbin/
	$(CP) ./files/* $(1)/
	$(INSTALL_DIR) $(1)/etc/udhcpc.user.d/
	$(CP) \
		$(PKG_BUILD_DIR)/scripts/utils.sh \
		$(PKG_BUILD_DIR)/scripts/netifd-proto.sh \
		$(1)/lib/netifd/
endef

$(eval $(call BuildPackage,netifd))
