# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=gpio-tlt-stm32
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_LICENSE_FILES:=
PKG_MAINTAINER:=Samuele Barella <samuele.barella@unwired.at>

include $(INCLUDE_DIR)/package.mk

define KernelPackage/gpio-tlt-stm32
  SUBMENU:=GPIO support
  TITLE:=Teltonika STM32 I2C GPIO expander
  DEPENDS:=@GPIO_SUPPORT @TARGET_ipq40xx
  FILES:=$(PKG_BUILD_DIR)/gpio-tlt-stm32.ko
  AUTOLOAD:=$(call AutoLoad,30,gpio-tlt-stm32,1)
  KCONFIG:=
endef

define KernelPackage/gpio-tlt-stm32/description
  Driver for the STM32 based I2C GPIO expander ("R2EC") found on
  earlier hardware revisions of the Teltonika RUTX series. It drives
  the LEDs and the modem/SIM control lines.
endef

EXTRA_KCONFIG:= \
	CONFIG_GPIO_TLT_STM32=m

EXTRA_CFLAGS:= \
	$(patsubst CONFIG_%, -DCONFIG_%=1, $(patsubst %=m,%,$(filter %=m,$(EXTRA_KCONFIG)))) \
	$(patsubst CONFIG_%, -DCONFIG_%=1, $(patsubst %=y,%,$(filter %=y,$(EXTRA_KCONFIG)))) \

define Build/Compile
	$(KERNEL_MAKE) \
		M="$(PKG_BUILD_DIR)" \
		EXTRA_CFLAGS="$(EXTRA_CFLAGS)" \
		$(EXTRA_KCONFIG) \
		modules
endef

$(eval $(call KernelPackage,gpio-tlt-stm32))
