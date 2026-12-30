#
# Copyright (C) 2011 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

MFD_MENU:=MultiFunction Device (MFD) Support
WATCHDOG_MENU:=Watchdog Timer Support

define KernelPackage/leds-hasivo-mcu
  SUBMENU:=$(LEDS_MENU)
  TITLE:=Hasivo switch PoE LED MCU support
  KCONFIG:=CONFIG_LEDS_HASIVO_MCU
  FILES:=$(LINUX_DIR)/drivers/leds/leds-hasivo-mcu.ko
  DEPENDS:=@TARGET_realtek +kmod-i2c-core +kmod-regmap-i2c
  AUTOLOAD:=$(call AutoProbe,leds-hasivo-mcu,1)
endef

define KernelPackage/leds-hasivo-mcu/description
 LED driver for the microcontroller that drives the PoE LEDs on many
 Hasivo / Horaco network switches.
endef

$(eval $(call KernelPackage,leds-hasivo-mcu))

define KernelPackage/mfd-hasivo-mgmt-mcu
  SUBMENU:=$(MFD_MENU)
  TITLE:=Hasivo switch management MCU support
  KCONFIG:= \
	CONFIG_MFD_HASIVO_MGMT_MCU \
	CONFIG_MFD_SIMPLE_MFD_I2C
  FILES:=$(LINUX_DIR)/drivers/mfd/simple-mfd-i2c.ko
  DEPENDS:=@TARGET_realtek +kmod-mfd +kmod-regmap-i2c
  AUTOLOAD:=$(call AutoLoad,19,simple-mfd-i2c,1)
endef

define KernelPackage/mfd-hasivo-mgmt-mcu/description
 Core support for the management MCU found on many Hasivo network
 switches, through the simple MFD I2C driver. The MCU is a board
 watchdog and also reads the board temperatures and drives the fan.
 The watchdog and hwmon drivers are separate packages.
endef

$(eval $(call KernelPackage,mfd-hasivo-mgmt-mcu))

define KernelPackage/hasivo-mcu-wdt
  SUBMENU:=$(WATCHDOG_MENU)
  TITLE:=Hasivo switch management MCU watchdog
  KCONFIG:=CONFIG_HASIVO_MCU_WATCHDOG
  FILES:=$(LINUX_DIR)/drivers/watchdog/hasivo_mcu_wdt.ko
  DEPENDS:=@TARGET_realtek +kmod-mfd-hasivo-mgmt-mcu
  AUTOLOAD:=$(call AutoLoad,20,hasivo_mcu_wdt,1)
endef

define KernelPackage/hasivo-mcu-wdt/description
 Watchdog driver for the management MCU found on many Hasivo / Horaco
 network switches. The MCU resets the board unless the host pings it.
 The driver arms the MCU at probe, and the watchdog core pings it every
 2 seconds until user space opens the watchdog device.
endef

$(eval $(call KernelPackage,hasivo-mcu-wdt))

define KernelPackage/mfd-hasivo-stc8
  SUBMENU:=$(MFD_MENU)
  TITLE:=Hasivo STC8 microcontroller support
  KCONFIG:=CONFIG_MFD_HASIVO_STC8
  FILES:=$(LINUX_DIR)/drivers/mfd/hasivo-stc8-mfd.ko
  DEPENDS:=@TARGET_realtek +kmod-mfd +kmod-regmap-i2c
  AUTOLOAD:=$(call AutoLoad,19,hasivo-stc8-mfd,1)
endef

define KernelPackage/mfd-hasivo-stc8/description
 Kernel module for Hasivo STC8 microcontroller support
endef

$(eval $(call KernelPackage,mfd-hasivo-stc8))

define KernelPackage/hwmon-hasivo-mcu
  SUBMENU:=$(HWMON_MENU)
  TITLE:=Hasivo switch management MCU hwmon driver
  KCONFIG:=CONFIG_SENSORS_HASIVO_MCU
  FILES:=$(LINUX_DIR)/drivers/hwmon/hasivo-mcu-hwmon.ko
  DEPENDS:=@TARGET_realtek +kmod-mfd-hasivo-mgmt-mcu +kmod-hwmon-core
  AUTOLOAD:=$(call AutoProbe,hasivo-mcu-hwmon,1)
endef

define KernelPackage/hwmon-hasivo-mcu/description
 Hardware monitoring driver for the management MCU found on many
 Hasivo / Horaco network switches. Reports the CPU and system
 temperatures and controls the fan (automatic or manual on/off).
endef

$(eval $(call KernelPackage,hwmon-hasivo-mcu))
