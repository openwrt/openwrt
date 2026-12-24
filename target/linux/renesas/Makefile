# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

BOARD := renesas
BOARDNAME := Renesas
FEATURES += ext4 audio usb usbgadget display gpio fpu rootfs-part boot-part squashfs jffs2
SUBTARGETS := rzg2lx
KERNEL_PATCHVER := 6.18

define Target/Description
	Build firmware image for Renesas RZ SoC devices.
endef

include $(INCLUDE_DIR)/target.mk

DEFAULT_PACKAGES += uboot-envtools block-mount f2fs-tools parted partx-utils e2fsprogs mkf2fs kmod-gpio-button-hotplug fstools kmod-fs-jffs2 kmod-mtd-rw kmod-fs-squashfs mtd

KERNELNAME:=Image dtbs

$(eval $(call BuildTarget))
