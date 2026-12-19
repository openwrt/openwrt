LEDS_MENU:=LED modules

define KernelPackage/leds-reset
  SUBMENU:=$(LEDS_MENU)
  TITLE:=reset controller LED support
  DEPENDS:= @TARGET_ath79
  KCONFIG:=CONFIG_LEDS_RESET=m
  FILES:=$(LINUX_DIR)/drivers/leds/leds-reset.ko
  AUTOLOAD:=$(call AutoLoad,60,leds-reset,1)
endef

define KernelPackage/leds-reset/description
 Kernel module for LEDs on reset lines
endef

$(eval $(call KernelPackage,leds-reset))

define KernelPackage/spi-ap83
  SUBMENU:=SPI Support
  TITLE:=Atheros AP83-040 SPI controller
  DEPENDS:=@TARGET_ath79
  KCONFIG:=CONFIG_SPI_AP83
  FILES:=$(LINUX_DIR)/drivers/spi/spi-ap83.ko
  AUTOLOAD:=$(call AutoProbe,spi-ap83)
endef

define KernelPackage/spi-ap83/description
 Kernel module for the switch SPI bus of the Atheros AP83-040 reference
 board, which uses flash bus address lines for SCK and MOSI.
endef

$(eval $(call KernelPackage,spi-ap83))
