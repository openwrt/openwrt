include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=wt69p3
PKG_RELEASE:=1
PKG_MAINTAINER:=Lutz Müller <github@topfrose.de>
PKG_LICENSE:=GPL-2.0-or-later
PKG_LICENSE_FILES:=

include $(INCLUDE_DIR)/package.mk

define KernelPackage/wt69p3
  SUBMENU:=Other modules
  TITLE:=Weltrend WT69P3 / WT6703F System Management MCU MFD core driver
  DEPENDS:=@TARGET_mvebu_cortexa9 +kmod-mfd
  KCONFIG:= \
	  CONFIG_PM=y \
	  CONFIG_SERIAL_DEV_BUS=y \
	  CONFIG_SERIAL_DEV_CTRL_TTYPORT=y
  FILES:=$(PKG_BUILD_DIR)/wt69p3.ko
  AUTOLOAD:=$(call AutoProbe,wt69p3)
endef

define KernelPackage/wt69p3/description
Core serdev MFD driver for the Weltrend WT69P3 and WT6703F external
microcontroller units handling UART framing, shutdown, wake-on-LAN, and
auto-power-recovery.
endef

define KernelPackage/wt69p3-hwmon
  SUBMENU:=Hardware Monitoring Support
  TITLE:=Weltrend WT69P3 board temperature hwmon driver
  DEPENDS:=+kmod-wt69p3 +kmod-hwmon-core
  FILES:=$(PKG_BUILD_DIR)/wt69p3-hwmon.ko
  AUTOLOAD:=$(call AutoProbe,wt69p3-hwmon)
endef

define KernelPackage/wt69p3-hwmon/description
Hardware monitoring driver exposing the chassis temperature sensor and
fan tachometer/PWM controls attached to the Weltrend WT69P3 and WT6703F
microcontrollers.
endef

define KernelPackage/rtc-wt69p3
  SUBMENU:=Other modules
  TITLE:=Weltrend WT69P3 RTC driver
  DEPENDS:=+kmod-wt69p3
  KCONFIG:=CONFIG_RTC_CLASS=y
  FILES:=$(PKG_BUILD_DIR)/rtc-wt69p3.ko
  AUTOLOAD:=$(call AutoProbe,rtc-wt69p3)
endef

define KernelPackage/rtc-wt69p3/description
Real-time clock and alarm driver for the Weltrend WT69P3 and WT6703F
microcontrollers.
endef

define KernelPackage/leds-wt69p3
  SUBMENU:=LED modules
  TITLE:=Weltrend WT69P3 multicolor power LED driver
  DEPENDS:=+kmod-wt69p3 +kmod-ledtrig-pattern
  KCONFIG:=CONFIG_LEDS_CLASS_MULTICOLOR=y
  FILES:=$(PKG_BUILD_DIR)/leds-wt69p3.ko
  AUTOLOAD:=$(call AutoProbe,leds-wt69p3)
endef

define KernelPackage/leds-wt69p3/description
Multicolor LED and hardware pattern driver for the power LED
controlled by the Weltrend WT69P3 and WT6703F microcontrollers.
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,wt69p3))
$(eval $(call KernelPackage,wt69p3-hwmon))
$(eval $(call KernelPackage,rtc-wt69p3))
$(eval $(call KernelPackage,leds-wt69p3))
