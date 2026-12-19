# SPDX-License-Identifier: GPL-2.0-only
define Device/tplink_archer-ax50-v1
  DEVICE_VENDOR := TP-Link
  DEVICE_MODEL := Archer AX50
  DEVICE_VARIANT := v1
  DEVICE_DTS := grx500_tplink_archer-ax50-v1
  # Avoid the stock bootloader LZMA delay during watchdog-guarded RAM boot.
  KERNEL_INITRAMFS := kernel-bin | append-dtb | uImage none
  IMAGES :=
endef
TARGET_DEVICES += tplink_archer-ax50-v1
