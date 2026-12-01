define KernelPackage/leds-turris-1x
  SUBMENU:=$(LEDS_MENU)
  TITLE:=LED support for CZ.NIC's Turris 1.x
  DEPENDS:=@TARGET_mpc85xx_p2020
  KCONFIG:=CONFIG_LEDS_TURRIS_1X
  FILES:=$(LINUX_DIR)/drivers/leds/leds-turris-1x.ko
  AUTOLOAD:=$(call AutoProbe,leds-turris-1x)
endef

define KernelPackage/leds-turris-1x/description
  This option enables support for the RGB LEDs on the front panel of the
  CZ.NIC Turris 1.x routers, which are driven by the on-board CPLD.
endef

$(eval $(call KernelPackage,leds-turris-1x))

define KernelPackage/p1023-fman-im
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=Freescale QorIQ P1023 FMan v2 Independent Mode Ethernet driver
  DEPENDS:=@TARGET_mpc85xx_p1020 +fman-ucode-p1023
  KCONFIG:=CONFIG_FSL_P1023_FMAN_IM
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/freescale/p1023_fman_im.ko
  AUTOLOAD:=$(call AutoProbe,p1023_fman_im)
endef

define KernelPackage/p1023-fman-im/description
  Kernel module for the Freescale QorIQ P1023 Frame Manager (FMan v2)
  operating in Independent Mode with dTSEC0 RGMII MAC and dynamic
  firmware loading via /lib/firmware/fsl_fman_ucode_p1023.bin.
endef

$(eval $(call KernelPackage,p1023-fman-im))
