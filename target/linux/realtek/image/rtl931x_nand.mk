# SPDX-License-Identifier: GPL-2.0-only

include ./common.mk

define Device/linksys_lgs352
  $(Device/uimage-rt-loader)
  SOC := rtl9311
  IMAGE_SIZE := 29696k
  KERNEL_SIZE := 10240k
  DEVICE_VENDOR := Linksys
  DEVICE_PACKAGES += kmod-hwmon-lm63
  BELKIN_MODEL := BKS-RTL93xx
  BELKIN_HEADER := 0x07600001
  PAGESIZE := 2048
  BLOCKSIZE := 128k
  UBINIZE_OPTS := -E 5
  KERNEL := \
	$$(KERNEL) | \
	pad-to $$(BLOCKSIZE)
  IMAGE/sysupgrade.bin := \
	append-rootfs | \
	pad-rootfs | \
	sysupgrade-tar rootfs=$$$$@ | \
	append-metadata
endef

define Device/linksys_lgs352c
  $(Device/linksys_lgs352)
  DEVICE_MODEL := LGS352C
  LINKSYS_MODEL := 60422050
endef
TARGET_DEVICES += linksys_lgs352c

define Device/linksys_lgs352mpc-v2
  $(Device/linksys_lgs352)
  DEVICE_MODEL := LGS352MPC
  DEVICE_VARIANT := v2
  DEVICE_PACKAGES += kmod-pse-realtek-mcu-i2c
  LINKSYS_MODEL := 60422070
endef
TARGET_DEVICES += linksys_lgs352mpc-v2
