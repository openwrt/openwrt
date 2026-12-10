# SPDX-License-Identifier: GPL-2.0-only
#
# Copyright (c) 2025 ImmortalWrt.org

include $(TOPDIR)/rules.mk

PKG_NAME:=aic8800
PKG_RELEASE:=1

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/radxa-pkg/aic8800.git
PKG_SOURCE_DATE:=2026-12-14
PKG_SOURCE_VERSION:=d0b8883ce132d1d80b81ba1677a62ddf1f1d2cd9
PKG_MIRROR_HASH:=610e55a7aa3b8166426df7a87350e73a3109693328851ba92eb83db0fa01b45c

PKG_LICENSE:=GPL-2.0-only
PKG_BUILD_PARALLEL:=1

include $(INCLUDE_DIR)/kernel.mk
include $(INCLUDE_DIR)/package.mk

AIC8800_SDIO_DIR:=$(PKG_BUILD_DIR)/src/SDIO/driver_fw

define KernelPackage/aic8800-sdio-uartbt
  SUBMENU:=Wireless Drivers
  TITLE:=AICSemi AIC8800 SDIO Wi-Fi support, Bluetooth over UART
  URL:=https://github.com/radxa-pkg/aic8800
  DEPENDS:=+kmod-cfg80211 +kmod-mmc +aic8800d80-firmware +aic8800-bt-uart \
	+@DRIVER_11AC_SUPPORT +@DRIVER_11AX_SUPPORT
  FILES:= \
	$(AIC8800_SDIO_DIR)/driver/aic8800/aic8800_bsp/aic8800_bsp.ko \
	$(AIC8800_SDIO_DIR)/driver/aic8800/aic8800_fdrv/aic8800_fdrv.ko
  AUTOLOAD:=$(call AutoProbe,aic8800_bsp aic8800_fdrv)
endef

define KernelPackage/aic8800-sdio-uartbt/description
  FullMAC cfg80211 driver for the SDIO variants of the AICSemi AIC8800
  family of Wi-Fi 6 and Bluetooth combo chips, loading the AIC8800D80
  firmware of linux-firmware. The driver sets the Bluetooth controller
  up for HCI over the UART it is wired to, at 1.5 Mbit/s with hardware
  flow control.
endef

NOSTDINC_FLAGS:= \
	$(KERNEL_NOSTDINC_FLAGS) \
	-I$(PKG_BUILD_DIR) \
	-I$(STAGING_DIR)/usr/include/mac80211-backport/uapi \
	-I$(STAGING_DIR)/usr/include/mac80211-backport \
	-I$(STAGING_DIR)/usr/include/mac80211/uapi \
	-I$(STAGING_DIR)/usr/include/mac80211 \
	-include backport/autoconf.h \
	-include backport/backport.h \
	-Wno-error=missing-prototypes

define Build/Compile
	+$(KERNEL_MAKE) $(PKG_JOBS) \
		M="$(AIC8800_SDIO_DIR)/driver/aic8800" \
		NOSTDINC_FLAGS="$(NOSTDINC_FLAGS)" \
		CONFIG_AIC_FW_PATH="/lib/firmware/aic/aic8800d80" \
		CONFIG_AIC8800_BTLPM_SUPPORT=n \
		CONFIG_SDIO_BT=n \
		modules
endef

$(eval $(call KernelPackage,aic8800-sdio-uartbt))
