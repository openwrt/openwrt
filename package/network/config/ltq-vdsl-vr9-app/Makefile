# Copyright (C) 2010 OpenWrt.org
# Copyright (C) 2015-2016 Lantiq Beteiligungs GmbH & Co KG.
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=ltq-vdsl-vr9-app
PKG_VERSION:=4.17.18.6
PKG_RELEASE:=9
PKG_BASE_NAME:=dsl_cpe_control
PKG_SOURCE:=$(PKG_BASE_NAME)_vrx-$(PKG_VERSION).tar.gz
PKG_SOURCE_URL:=@OPENWRT
PKG_HASH:=da8bb929526a61aea0e153ef524331fcd472a1ebbc6d88ca017735a4f82ece02
PKG_BUILD_DIR:=$(KERNEL_BUILD_DIR)/$(if $(BUILD_VARIANT),$(PKG_NAME)-$(BUILD_VARIANT)/)$(PKG_BASE_NAME)-$(PKG_VERSION)
PKG_LICENSE:=BSD-2-Clause

PKG_BUILD_DEPENDS:=ltq-vdsl-vr9

PKG_FLAGS:=nonshared
PKG_FIXUP:=autoreconf

include $(INCLUDE_DIR)/package.mk

define Package/ltq-vdsl-vr9-app
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Lantiq VDSL userland tool
  VARIANT:=vr9
  DEPENDS:=@(TARGET_lantiq_xrx200||TARGET_lantiq_xrx200_legacy) +libpthread +librt +ltq-dsl-base +libubox +libubus
  PROVIDES:=ltq-dsl-app
endef

define Package/ltq-vdsl-vr9-app/description
  Userland tool needed to control Lantiq VDSL CPE
endef

define Package/ltq-vdsl-vr10-app
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Lantiq VDSL userland tool (VRX320/VRX318 over PCIe)
  VARIANT:=vr10
  DEPENDS:=@(TARGET_ipq806x||TARGET_intel_mips||TARGET_lantiq) +libpthread +librt +ltq-dsl-base +libubox +libubus
  CONFLICTS:=ltq-vdsl-vr9-app
  PROVIDES:=ltq-dsl-app
endef

define Package/ltq-vdsl-vr10-app/description
  Userland tool needed to control Lantiq VDSL CPE, built for the
  VRX320/VRX318 SmartPHY modems attached by PCIe
endef

# ltq-vdsl-vr9-app uses a header provided by the MEI driver which has some
# conditionals.
#
# Define them here with the default values they would get in the MEI driver,
# have the same view on both sides.
#
# If you change them, you need to change them for the ltq-vdsl-vr9-app as well
VDSL_APP_CFLAGS = \
	-DMAX_CLI_PIPES=1 \
	-DMEI_SUPPORT_DEBUG_STREAMS=1 \
	-DMEI_SUPPORT_OPTIMIZED_FW_DL=1

ifeq ($(BUILD_VARIANT),vr10)
VDSL_APP_DEVICE:=vr10_320
else
VDSL_APP_DEVICE:=vr9
endif

CONFIGURE_ARGS += \
	--enable-vrx \
	--enable-vrx-device=$(VDSL_APP_DEVICE) \
	--enable-driver-include="-I$(STAGING_DIR)/usr/include/drv_vdsl_cpe_api" \
	--enable-device-driver-include="-I$(STAGING_DIR)/usr/include/vdsl/" \
	--enable-ifxos \
	--enable-ifxos-include="-I$(STAGING_DIR)/usr/include/ifxos" \
	--enable-ifxos-library="-I$(STAGING_DIR)/usr/lib" \
	--enable-add-appl-cflags="$(VDSL_APP_CFLAGS)"  \
	--enable-debug \
	--disable-dti \
	--with-channels-per-line="1"

CONFIGURE_ARGS += \
	--enable-model=full \
	--enable-dsl-ceoc=no
#CONFIGURE_ARGS += --enable-model=lite
#CONFIGURE_ARGS += --enable-model=footprint
#CONFIGURE_ARGS += --enable-model=typical
#CONFIGURE_ARGS += --enable-model=debug

define Package/ltq-vdsl-vr9-app/install
	$(INSTALL_DIR) $(1)/etc/init.d $(1)/sbin $(1)/etc/hotplug.d/dsl
	$(INSTALL_BIN) ./files/dsl_control $(1)/etc/init.d/
	$(INSTALL_BIN) ./files/10_atm.sh $(1)/etc/hotplug.d/dsl
	$(INSTALL_BIN) ./files/10_ptm.sh $(1)/etc/hotplug.d/dsl

	$(INSTALL_BIN) $(PKG_BUILD_DIR)/src/dsl_cpe_control $(1)/sbin/vdsl_cpe_control
	$(INSTALL_BIN) ./files/dsl_cpe_pipe.sh $(1)/sbin/
endef

Package/ltq-vdsl-vr10-app/install=$(Package/ltq-vdsl-vr9-app/install)

$(eval $(call BuildPackage,ltq-vdsl-vr9-app))
$(eval $(call BuildPackage,ltq-vdsl-vr10-app))
