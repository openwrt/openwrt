# SPDX-License-Identifier: GPL-2.0-only

define Device/alphion_asee-1447
  SOC := rtl9607
  DEVICE_VENDOR := Alphion
  DEVICE_MODEL := ASEE-1447
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  KERNEL_SIZE := 10m
  IMAGE_SIZE := 25m
  $(Device/kernel-lzma)
  KERNEL := $$(KERNEL) | check-size $$(KERNEL_SIZE)
  IMAGE/sysupgrade.bin := append-rootfs | pad-rootfs | sysupgrade-tar rootfs=$$$$@ | append-metadata
endef
TARGET_DEVICES += alphion_asee-1447

define Device/bt-pon_bt-g711ax
  SOC := rtl9607
  DEVICE_VENDOR := BT-PON
  DEVICE_MODEL := BT-G711AX
  KERNEL_SIZE := 10m
  IMAGE_SIZE := 25m
  $(Device/kernel-lzma)
  IMAGE/sysupgrade.bin := append-rootfs | pad-rootfs | sysupgrade-tar rootfs=$$$$@ | append-metadata
endef
TARGET_DEVICES += bt-pon_bt-g711ax

define Device/buffalo_wsr-1500ax2s
  SOC := rtl8198d
  DEVICE_VENDOR := Buffalo
  DEVICE_MODEL := WSR-1500AX2S
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  KERNEL_SIZE := 6144k
  $(Device/kernel-lzma)
  KERNEL := $$(KERNEL) | check-size $$(KERNEL_SIZE)
  IMAGE/sysupgrade.bin := append-rootfs | pad-rootfs | sysupgrade-tar rootfs=$$$$@ | append-metadata
endef
TARGET_DEVICES += buffalo_wsr-1500ax2s

define Device/eltex_rg-5520
  SOC := rtl8198d
  DEVICE_VENDOR := Eltex
  DEVICE_MODEL := RG-5520
  KERNEL_SIZE := 10m
  IMAGE_SIZE := 30m
  $(Device/kernel-lzma)
  IMAGE/sysupgrade.bin := append-rootfs | pad-rootfs | sysupgrade-tar rootfs=$$$$@ | append-metadata
endef
TARGET_DEVICES += eltex_rg-5520

define Device/tcl_t20-pro
  SOC := rtl8198d
  DEVICE_VENDOR := TCL
  DEVICE_MODEL := T20 Pro
  DEVICE_PACKAGES := kmod-rtw89-8852ae wpad-basic-mbedtls t20pro-calibration
  KERNEL_SIZE := 16m
  IMAGE_SIZE := 104m
  $(Device/kernel-lzma)
  KERNEL := $$(KERNEL) | check-size $$(KERNEL_SIZE)
  IMAGE/sysupgrade.bin := sysupgrade-tar | check-size | append-metadata
endef
TARGET_DEVICES += tcl_t20-pro
