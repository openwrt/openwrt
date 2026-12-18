# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=sfwifi
PKG_RELEASE:=1
PKG_MAINTAINER:=Naresh Solanki <naresh.solanki.2011@gmail.com>
PKG_LICENSE:=MIT
PKG_LICENSE_FILES:=LICENSE

include $(INCLUDE_DIR)/package.mk

define KernelPackage/sfwifi
  SUBMENU:=Wireless Drivers
  TITLE:=Siflower SF19A2890 WiFi driver
  DEPENDS:=@TARGET_siflower_sf19a2890 +kmod-cfg80211 +sfwifi-firmware \
	+@DRIVER_11AC_SUPPORT
  FILES:= \
	$(PKG_BUILD_DIR)/rf/sf16a18_rf.ko \
	$(PKG_BUILD_DIR)/startcore/startcore.ko \
	$(PKG_BUILD_DIR)/fmac/sf16a18_fmac.ko
  # No AUTOLOAD: the chain must load in order, with memory compacted
  # before the fmac's large DMA pools. files/sfwifi.init does that.
endef

define KernelPackage/sfwifi/description
  Siflower SF19A2890 dual-band FullMAC WiFi driver (vendor sf_smac:
  sf16a18_rf, startcore, sf16a18_fmac). Depends on sfwifi-firmware for
  the LMAC firmware and RF configuration under /lib/firmware.
endef

NOSTDINC_FLAGS := \
	$(KERNEL_NOSTDINC_FLAGS) \
	-I$(PKG_BUILD_DIR) \
	-I$(STAGING_DIR)/usr/include/mac80211-backport/uapi \
	-I$(STAGING_DIR)/usr/include/mac80211-backport \
	-I$(STAGING_DIR)/usr/include/mac80211/uapi \
	-I$(STAGING_DIR)/usr/include/mac80211 \
	-include backport/autoconf.h \
	-include backport/backport.h

SFWIFI_MAKE_OPTS := \
	CONFIG_SF16A18_WIFI_RF=m \
	CONFIG_SF16A18_WIFI_MAC_HOST_OFFLOAD=m \
	CONFIG_SF16A18_WIFI_FULL_MAC=m

define Build/Compile
	+$(KERNEL_MAKE) $(PKG_JOBS) M="$(PKG_BUILD_DIR)" \
		NOSTDINC_FLAGS="$(NOSTDINC_FLAGS)" \
		$(SFWIFI_MAKE_OPTS) modules
endef

define KernelPackage/sfwifi/install
	$(INSTALL_DIR) $(1)/etc/init.d $(1)/etc/hotplug.d/net
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/usr/libexec/platform
	$(INSTALL_BIN) ./files/sfwifi.init $(1)/etc/init.d/sfwifi
	$(INSTALL_BIN) ./files/sf-wifi-wd.init $(1)/etc/init.d/sf-wifi-wd
	$(INSTALL_BIN) ./files/sf-wifi-wd $(1)/usr/sbin/sf-wifi-wd
	$(INSTALL_DATA) ./files/sfwifi-rps.hotplug \
		$(1)/etc/hotplug.d/net/25-sfwifi-rps
	$(INSTALL_BIN) ./files/packet-steering.sh \
		$(1)/usr/libexec/platform/packet-steering.sh
endef

$(eval $(call KernelPackage,sfwifi))
