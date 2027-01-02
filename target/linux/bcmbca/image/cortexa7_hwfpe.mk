# SPDX-License-Identifier: GPL-2.0-only

define Device/bcm6755
  SOC := bcm6755
  DEVICE_DTS_DIR := ../dts
  KERNEL_DEPENDS = $$(wildcard ../dts/$$(DEVICE_DTS).dts) $$(CFE_RAM_FILE) $(CFE_IMAGE)
  # Needs the vendor cferam.000, which buildbots don't have
  DEFAULT := n
  KERNEL_NAME := Image
  # 4 MiB dictionary, as in the vendor kernels
  KERNEL := kernel-bin | lzma -d22 | cfe-bootfs
  FILESYSTEMS := squashfs
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  IMAGES := factory.bin sysupgrade.bin
  IMAGE/factory.bin := cfe-ubi | cfe-wfi-tag | check-size
  IMAGE/sysupgrade.bin := cfe-ubi | append-metadata | check-size
  # CFE tries "<boardId>.dtb" first and falls back to this
  CFE_DTB_NAME := 947622.dtb
  CFE_WFI_CHIP_ID := 0x47622
  # NAND with 128 KiB blocks
  CFE_WFI_FLASH_TYPE := 3
endef

define Device/asus_rt-ax55
  $(Device/bcm6755)
  DEVICE_VENDOR := ASUS
  DEVICE_MODEL := RT-AX55
  # cferam.000 of the stock firmware 3.0.0.4.386_53370
  CFE_RAM_SHA256 := 25d323fe50ed59f2b2f62096dabae93c563b39a8f2123bf005155d6fa250dc06
  # Leaves CFE its 8 spare good blocks and room for bad ones in the 408
  # block firmware slot
  IMAGE_SIZE := 50432k
endef
TARGET_DEVICES += asus_rt-ax55
