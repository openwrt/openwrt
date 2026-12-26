include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=msm720-poncat2
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_LICENSE_FILES:=
PKG_MAINTAINER:=Marek Figielski <marek@vanilla.pl>

include $(INCLUDE_DIR)/package.mk

define KernelPackage/msm720-poncat2
  SUBMENU:=Other modules
  TITLE:=HP MSM720 PONCat2 (98DX3133) switch management over SMI
  DEPENDS:=@TARGET_mpc85xx_p1020
  FILES:=$(PKG_BUILD_DIR)/msm720-poncat2.ko
  AUTOLOAD:=$(call AutoLoad,25,msm720-poncat2,1)
endef

define Build/Compile
	$(KERNEL_MAKE) M=$(PKG_BUILD_DIR) modules
endef

define KernelPackage/msm720-poncat2/description
 Driver for the HP MSM720 (J9694A) PONCat2 (Marvell 98DX3133) switch over SMI:
 splits the ports into isolated groups from the DT (hpe,port-group-N) and then
 enables forwarding. Loaded at boot, before the network starts. Also sets the
 media (1000base-x / sgmii / default) of combo ports 5/6 via sysfs sfp_media.
endef

$(eval $(call KernelPackage,msm720-poncat2))
