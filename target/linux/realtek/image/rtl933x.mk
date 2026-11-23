# SPDX-License-Identifier: GPL-2.0-only

define Device/Default
  PROFILES = Default
  KERNEL_NAME := Image
  KERNEL_LOADADDR := 0x19000000
  KERNEL_ENTRY := 0x19000000
  KERNEL = kernel-bin | libdeflate-gzip | \
	fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  KERNEL_INITRAMFS = kernel-bin | libdeflate-gzip | \
	fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd
  KERNEL_SUFFIX := .itb
  KERNEL_INITRAMFS_SUFFIX := .itb
  DEVICE_DTS_DIR := ../dts
  DEVICE_DTS_CONFIG := rtl9330
  DEVICE_DTS_LOADADDR := 0x18f00000
  IMAGES :=
endef
