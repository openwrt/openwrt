# SPDX-License-Identifier: GPL-2.0-only
#
# Control daemon for the MaxLinear VRX618/VRX619 DSL chips. It replaces the
# vendors' proprietary daemons: everything it needs to talk to the firmware
# is the ioctl interface of the open PMI driver.
#
# The firmware of the chip is not part of this package and cannot be: it is
# proprietary and not redistributable. It has to be taken out of a vendor's
# firmware image.

include $(TOPDIR)/rules.mk

PKG_NAME:=vrx618-dsl-control
PKG_RELEASE:=1

PKG_LICENSE:=GPL-2.0-only
PKG_BUILD_DEPENDS:=vrx619-dsl

include $(INCLUDE_DIR)/package.mk

define Package/vrx618-dsl-control
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Control daemon for VRX618/VRX619 DSL chips
  DEPENDS:=@TARGET_intel_mips +kmod-vrx619-dsl
endef

define Package/vrx618-dsl-control/description
  vrx618d brings a DSL line on a VRX618/VRX619 up and keeps it up: it lets
  the driver load the firmware, configures and activates the line, tells the
  datapath when the line is in showtime and activates the line again after
  it was lost. The state of the line is available as "ubus call dsl metrics".

  The firmware files xcpe_fw.bin and aca_fw.bin are not included. They have
  to be taken out of a vendor's firmware image and put into
  /lib/firmware/09AA by the user.
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra -D_GNU_SOURCE \
		-I$(STAGING_DIR)/usr/include/vrx619-dsl \
		-o $(PKG_BUILD_DIR)/vrx618d $(PKG_BUILD_DIR)/vrx618d.c $(TARGET_LDFLAGS)
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra -D_GNU_SOURCE \
		-I$(STAGING_DIR)/usr/include/vrx619-dsl \
		-o $(PKG_BUILD_DIR)/vrx618stat $(PKG_BUILD_DIR)/vrx618stat.c $(TARGET_LDFLAGS)
endef

define Package/vrx618-dsl-control/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d $(1)/usr/lib/vrx618-dsl $(1)/usr/libexec/rpcd
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/vrx618d $(1)/usr/sbin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/vrx618stat $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/vrx618-dsl.init $(1)/etc/init.d/vrx618-dsl
	$(INSTALL_BIN) ./files/run.sh $(1)/usr/lib/vrx618-dsl/
	$(INSTALL_BIN) ./files/dsl.rpcd $(1)/usr/libexec/rpcd/dsl
endef

$(eval $(call BuildPackage,vrx618-dsl-control))
