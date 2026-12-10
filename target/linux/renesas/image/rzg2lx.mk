# SPDX-License-Identifier: GPL-2.0-only
#

# FIT will be loaded at 0x48080000.
KERNEL_LOADADDR := 0x48080000

define Device/smarc-rzg2l
  DEVICE_MODEL := SMARC-RZG2L
  SOC := r9a07g044l2
  UBOOT_DEVICE_NAME := smarc-rzg2l
  SUPPORTED_DEVICES := renesas,smarc-rzg2l
endef
TARGET_DEVICES += smarc-rzg2l
