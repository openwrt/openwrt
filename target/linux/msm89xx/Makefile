# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

ARCH:=aarch64
BOARD:=msm89xx
BOARDNAME:=Qualcomm Snapdragon 410/615 (MSM89xx)
FEATURES:=ext4 usb usbgadget gpio fpu rootfs-part boot-part squashfs ramdisk
SUBTARGETS:=msm8916

KERNEL_PATCHVER:=6.18
KERNELNAME:=Image

include $(INCLUDE_DIR)/target.mk

DEFAULT_PACKAGES += \
	e2fsprogs \
	mkf2fs \
	partx-utils \
	kmod-gpio-button-hotplug \
	kmod-qcom-rproc \
	kmod-qcom-rproc-wcnss \
	kmod-qcom-rproc-modem \
	kmod-rpmsg-wwan-ctrl \
	kmod-bam-dmux \
	kmod-wcn36xx \
	wpad-basic-mbedtls

$(eval $(call BuildTarget))
