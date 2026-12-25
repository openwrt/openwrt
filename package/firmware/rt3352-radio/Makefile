# SPDX-License-Identifier: GPL-2.0-or-later

include $(TOPDIR)/rules.mk

PKG_NAME:=rt3352-radio
PKG_VERSION:=1
PKG_RELEASE:=1

PKG_MAINTAINER:=Josef H.B. Schneider <git@netpage.dk>
PKG_LICENSE:=GPL-2.0-or-later
PKG_LICENSE_FILES:=
PKG_FLAGS:=nonshared

PKG_CONFIG_DEPENDS:= \
	CONFIG_RT3352_RADIO_AIRTIME_LIMIT \
	CONFIG_RT3352_RADIO_AIRTIME_PERCENT

include $(INCLUDE_DIR)/package.mk

define Package/rt3352-radio-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=Free firmware for RT3352 radios behind Ethernet
  DEPENDS:=@mipsel
endef

define Package/rt3352-radio-firmware/description
  Firmware for boards whose 2.4 GHz radio is a RT3352 SoC of its own, for
  example the Asus RT-N65U. It gives the rt2800eth driver access to the
  registers of the radio and carries the frames. Built from source.
endef

define Package/rt3352-radio-firmware/config
config RT3352_RADIO_AIRTIME_LIMIT
	bool "Limit sustained transmit airtime"
	depends on PACKAGE_rt3352-radio-firmware
	default y
	help
	  Pace the 2.4 GHz radio to reduce signal loss and disconnects under
	  sustained load on the RT-N65U. Without it the radio can go silent.

config RT3352_RADIO_AIRTIME_PERCENT
	int "Target transmit airtime (%)"
	depends on RT3352_RADIO_AIRTIME_LIMIT
	range 1 99
	default 80
	help
	  Target share of time spent transmitting across all four queues.
	  Lower values keep a stronger signal under load, but send less.
	  Short bursts and frames already in the radio can exceed the target.
endef

define Build/Compile
	+$(MAKE) -C $(PKG_BUILD_DIR) CROSS="$(TARGET_CROSS)" VERSION="$(PKG_VERSION)" \
		AIRTIME_PERCENT="$(if $(filter y,$(CONFIG_RT3352_RADIO_AIRTIME_LIMIT)),$(CONFIG_RT3352_RADIO_AIRTIME_PERCENT))"
endef

define Package/rt3352-radio-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/rt3352-radio-*.bin $(1)/lib/firmware/
endef

$(eval $(call BuildPackage,rt3352-radio-firmware))
