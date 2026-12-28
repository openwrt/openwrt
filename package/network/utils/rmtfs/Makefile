# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=rmtfs
PKG_RELEASE:=1

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/linux-msm/rmtfs.git
PKG_SOURCE_DATE:=2026-06-23
PKG_SOURCE_VERSION:=b30a3eb38f9af283f18dbd3c7755653efc52c094
PKG_MIRROR_HASH:=5c4d404f78a9c870f0d5db74fd2d9492ef1e808f4a31b41f627b12728f29cd05

PKG_MAINTAINER:=Yoonji Park <koreapyj@dcmys.kr>
PKG_LICENSE:=BSD-3-Clause
PKG_LICENSE_FILES:=LICENSE

PKG_BUILD_FLAGS:=gc-sections

include $(INCLUDE_DIR)/package.mk

define Package/rmtfs
  SECTION:=net
  CATEGORY:=Network
  SUBMENU:=WWAN
  TITLE:=Qualcomm remote filesystem service
  URL:=https://github.com/linux-msm/rmtfs
  DEPENDS:=+libqrtr +libpthread
endef

define Package/rmtfs/description
  Remote filesystem service for the modem of Qualcomm SoCs. It serves the
  modem's EFS storage (the modemst1, modemst2, fsc and fsg partitions) over
  QRTR, using the shared memory region exposed as /dev/qcom_rmtfs_mem1.
  The init script also lets it boot the modem remoteproc once the service
  is published. The partitions are found by label in sysfs, so neither udev
  nor libudev is needed.
endef

# -DANDROID selects the shared memory lookup that does not need libudev
MAKE_FLAGS += \
	CFLAGS="$(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -DANDROID -Wall" \
	LDFLAGS="$(TARGET_LDFLAGS) -lqrtr -lpthread"

define Package/rmtfs/install
	$(INSTALL_DIR) $(1)/usr/bin $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/rmtfs $(1)/usr/bin/
	$(INSTALL_BIN) ./files/rmtfs.init $(1)/etc/init.d/rmtfs
endef

$(eval $(call BuildPackage,rmtfs))
