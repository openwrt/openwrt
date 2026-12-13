#
# Copyright (C) 2022 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=bridger
PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL=https://github.com/nbd168/bridger
PKG_SOURCE_DATE:=2026-11-22
PKG_SOURCE_VERSION:=8c0806b72d3fc69a1c3a020ee98e9ecdbeca07c6
PKG_MIRROR_HASH:=d46b5b0c7584003b01fffc27cd9ca74f06caf0d46194c8b777c7b55a376adfba

PKG_LICENSE:=GPL-2.0
PKG_MAINTAINER:=Felix Fietkau <nbd@nbd.name>

PKG_BUILD_DEPENDS:=bpf-headers

PKG_BUILD_PARALLEL:=1

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/cmake.mk
include $(INCLUDE_DIR)/bpf.mk
include $(INCLUDE_DIR)/nls.mk

define Package/bridger
  SECTION:=utils
  CATEGORY:=Base system
  TITLE:=Bridge forwarding accelerator
  DEPENDS:=+libbpf +libubox +libubus +libudebug +libnl-tiny +kmod-sched-core +kmod-sched-flower +kmod-sched-bpf +kmod-sched-act-vlan +BRIDGER_CLIENT_BRIDGE:kmod-tun $(BPF_DEPENDS)
endef

define Package/bridger/config
config BRIDGER_CLIENT_BRIDGE
	bool "Client bridge for stations without 4-address mode"
	depends on PACKAGE_bridger
	default y
	help
	  Connects a Wi-Fi station without WDS to a bridge through MAC
	  address translation. Enable it per station with the wifi-iface
	  option client_bridge.
endef

PKG_CONFIG_DEPENDS += CONFIG_BRIDGER_CLIENT_BRIDGE

TARGET_CFLAGS += \
	-I$(STAGING_DIR)/usr/include/libnl-tiny \
	-I$(STAGING_DIR)/usr/include

CMAKE_OPTIONS += \
	-DLIBNL_LIBS=-lnl-tiny \
	-DNL_UDEBUG=ON \
	-DMAT_SUPPORT=$(if $(CONFIG_BRIDGER_CLIENT_BRIDGE),ON,OFF)

define Build/Compile
	$(call CompileBPF,$(PKG_BUILD_DIR)/bridger-bpf.c)
	$(if $(CONFIG_BRIDGER_CLIENT_BRIDGE),$(call CompileBPF,$(PKG_BUILD_DIR)/bridger-mat-bpf.c))
	$(Build/Compile/Default)
endef

define Package/bridger/install
	$(INSTALL_DIR) \
		$(1)/etc/config \
		$(1)/etc/init.d \
		$(1)/lib/bpf \
		$(1)/usr/sbin
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/bridger-bpf.o $(1)/lib/bpf
	$(if $(CONFIG_BRIDGER_CLIENT_BRIDGE),$(INSTALL_DATA) $(PKG_BUILD_DIR)/bridger-mat-bpf.o $(1)/lib/bpf)
	$(INSTALL_BIN) \
		$(PKG_INSTALL_DIR)/usr/bin/bridger \
		$(1)/usr/sbin/
	$(INSTALL_DATA) ./files/bridger.conf $(1)/etc/config/bridger
	$(INSTALL_BIN) ./files/bridger.init $(1)/etc/init.d/bridger
endef

$(eval $(call BuildPackage,bridger))
