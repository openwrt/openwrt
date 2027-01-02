# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

ARCH:=riscv64
BOARD:=spacemit
BOARDNAME:=SpacemiT RISC-V
SUBTARGETS:=k1
FEATURES:=boot-part emmc erofs fpu legacy-sdcard rootfs-part separate_ramdisk usbgadget

KERNEL_PATCHVER:=6.18

include $(INCLUDE_DIR)/target.mk

DEFAULT_PACKAGES += \
	f2fsck \
	kmod-fs-f2fs \
	kmod-gpio-button-hotplug \
	kmod-leds-gpio \
	mkf2fs

$(eval $(call BuildTarget))
