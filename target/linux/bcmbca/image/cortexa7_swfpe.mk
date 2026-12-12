# SPDX-License-Identifier: GPL-2.0-only

define Device/bcm6846
  DEVICE_DTS_DIR := $(DTS_DIR)/broadcom
  KERNEL_NAME := zImage
  KERNEL := kernel-bin | append-dtb | bcm6846-boot-bundle
  KERNEL_INITRAMFS := kernel-bin | append-dtb
  KERNEL_INITRAMFS_SUFFIX := -zImage
  KERNEL_DEPENDS = $$(BCMBCA_CFERAM) $(CFE_IMAGE)
  FILESYSTEMS := ubifs
  # 2012 PEBs less the kernel reservation and UBI/metadata overhead.
  # This is an upper bound; mkfs.ubifs produces a compact, growing filesystem.
  MKUBIFS_OPTS := -m 2048 -e 126976 -c 1880
  IMAGES := factory.y3 sysupgrade.bin
  IMAGE/factory.y3 := bcm6846-factory
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef

define Device/genexis_xg6846b
  $(Device/bcm6846)
  DEVICE_VENDOR := Genexis
  DEVICE_MODEL := XG6846B
  DEVICE_DTS := bcm6846-genexis-xg6846b
  # Supply the original board's CFE RAM stage; it is also needed on sysupgrade.
  BCMBCA_CFERAM := $(DL_DIR)/genexis-xg6846b-cferam.000
endef
TARGET_DEVICES += genexis_xg6846b
