# SPDX-License-Identifier: GPL-2.0-only

define Device/bcm47622
  DEVICE_DTS_DIR := ../dts
  KERNEL_DEPENDS = $$(wildcard ../dts/$$(DEVICE_DTS).dts) $$(BCMBCA_CFERAM) $(CFE_IMAGE)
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
  $(Device/bcm47622)
  DEVICE_VENDOR := ASUS
  DEVICE_MODEL := RT-AX55
  DEVICE_DTS := bcm6755-asus-rt-ax55
  BCMBCA_CFERAM := $(DL_DIR)/asus-rt-ax55-cferam.000
  # Leaves CFE its 8 spare good blocks and room for bad ones in the 408
  # block firmware slot
  IMAGE_SIZE := 50432k
endef
TARGET_DEVICES += asus_rt-ax55
