include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=msm720-cpld
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_LICENSE_FILES:=
PKG_MAINTAINER:=Marek Figielski <marek@vanilla.pl>

include $(INCLUDE_DIR)/package.mk

define KernelPackage/msm720-cpld
  SUBMENU:=Other modules
  TITLE:=HP MSM720 board CPLD (LEDs, buttons, SFP)
  DEPENDS:=@TARGET_mpc85xx_p1020 +kmod-input-core +kmod-i2c-mux
  FILES:=$(PKG_BUILD_DIR)/msm720-cpld.ko
  AUTOLOAD:=$(call AutoLoad,30,msm720-cpld)
endef

define KernelPackage/msm720-cpld/install
	$(INSTALL_DIR) $(1)/usr/libexec $(1)/etc/hotplug.d/i2c $(1)/etc/init.d
	$(INSTALL_BIN) ./files/msm720-sfp $(1)/usr/libexec/msm720-sfp
	$(INSTALL_DATA) ./files/msm720-sfp.hotplug $(1)/etc/hotplug.d/i2c/30-msm720-sfp
	$(INSTALL_BIN) ./files/msm720-sfp.init $(1)/etc/init.d/msm720-sfp
endef

define Build/Compile
	$(KERNEL_MAKE) M=$(PKG_BUILD_DIR) modules
endef

define KernelPackage/msm720-cpld/description
 Driver for the HP MSM720 (J9694A) board CPLD at i2c 0x70: front-panel LEDs
 (Power, Spd, Fdx, Act, Test, Locator, Fault) as GPIOs, the port LED mode,
 the LED Mode / Clear buttons, SFP slot presence (ports 5/6, uevent + sysfs)
 and an i2c mux for the two module EEPROMs (i2c-0 0x50/0x51, one bus per slot).
 Includes the SFP hotplug/boot scripts that set the combo port media
 (via kmod-msm720-poncat2 sfp_media) and enable the module's transmitter.
 Loaded after the switch driver.
endef

$(eval $(call KernelPackage,msm720-cpld))
