# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

ARCH:=aarch64
BOARD:=qualcommsd
BOARDNAME:=Qualcomm Snapdragon
FEATURES:=squashfs emmc fpu usbgadget
KERNELNAME:=Image
SUBTARGETS:=msm8916

KERNEL_PATCHVER:=6.18

include $(INCLUDE_DIR)/target.mk

DEFAULT_PACKAGES += \
	kmod-gpio-button-hotplug \
	mkf2fs kmod-fs-f2fs

$(eval $(call BuildTarget))
