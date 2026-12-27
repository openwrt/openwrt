# SPDX-License-Identifier: GPL-2.0-only

define Device/thwc_ufi003
	DEVICE_VENDOR := THWC
	DEVICE_MODEL := UFI003 (MB V02)
	DEVICE_DTS := msm8916-thwc-ufi003
	SUPPORTED_DEVICES += ufi003,mb-v02
	DEVICE_PACKAGES := kmod-fs-vfat kmod-nls-cp437 kmod-nls-iso8859-1
	CMDLINE := earlycon console=tty0 console=ttyMSM0,115200 root=/dev/mmcblk0p14 rootfstype=squashfs rootwait
endef
TARGET_DEVICES += thwc_ufi003
