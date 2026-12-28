# SPDX-License-Identifier: GPL-2.0-or-later
#
# Userspace fan governor for the Weltrend WT6703F/WT69P3 system-management
# MCU hwmon interface. Requires kmod-wt69p3 + kmod-wt69p3-hwmon and the Gen2
# device-tree wiring (openwrt PR #26584). The init script guards itself:
# on boards without the MCU hwmon the service stays idle.

include $(TOPDIR)/rules.mk

PKG_NAME:=wt69p3-fancontrol
PKG_VERSION:=1.0
PKG_RELEASE:=1

PKG_MAINTAINER:=Chen Kaiming <kamiru079@gmail.com>
PKG_LICENSE:=GPL-2.0-or-later
PKG_LICENSE_FILES:=LICENSE

include $(INCLUDE_DIR)/package.mk

define Package/wt69p3-fancontrol
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=Fan control for WD My Cloud Gen2 MCU (WT6703F) hwmon
  DEPENDS:=+hdparm
endef

define Package/wt69p3-fancontrol/description
 Userspace temperature-based fan governor for the Weltrend WT6703F system
 management MCU hwmon interface exposed by kmod-wt69p3-hwmon (openwrt PR
 #26584). Implements Western Digital's own thermal policy, decoded from the
 vendor firmware's /etc/wd/BVBZ-thermal.xml (My Cloud EX2 Ultra): a three-source
 state machine (SoC, chassis thermistor, spinning disks) driving a delta-25 PWM
 grid, with fan-off when everything stays cool (vendor decrement limit="0").
 Adds field-proven safety: per-unit stall-floor adaptation with full-speed
 restrike kicks, fail-safe full speed on unreadable sensors, full speed during
 RAID resync, and standby disks are never woken. Boards without the MCU hwmon
 are detected at start and left untouched.
endef

define Package/wt69p3-fancontrol/conffiles
/etc/config/wt69p3-fancontrol
endef

define Package/wt69p3-fancontrol/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) ./files/wt69p3-fancontrol $(1)/usr/sbin/wt69p3-fancontrol
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/wt69p3-fancontrol.init $(1)/etc/init.d/wt69p3-fancontrol
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/wt69p3-fancontrol.config $(1)/etc/config/wt69p3-fancontrol
endef

define Build/Compile
	# nothing to compile
endef

$(eval $(call BuildPackage,wt69p3-fancontrol))
