# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk

define Build/Compile
	$(CP) $(LINUX_DIR)/COPYING $(KDIR)/COPYING.linux
endef

define Build/aboot-img
	$(STAGING_DIR_HOST)/bin/python3 $(CURDIR)/mkbootimg.py \
		--kernel $@ \
		--pagesize 2048 \
		--base 0x10000000 \
		--cmdline "$(CMDLINE)" \
		-o $@.new
	mv $@.new $@
endef

define Device/Default
	KERNEL_NAME := Image
	KERNEL = kernel-bin | libdeflate-gzip | append-dtb | aboot-img
	KERNEL_INITRAMFS = kernel-bin | libdeflate-gzip | append-dtb | aboot-img
	IMAGES := boot.img rootfs.img sysupgrade.bin
	IMAGE/boot.img := append-kernel
	IMAGE/rootfs.img := append-rootfs
	IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
	DEVICE_DTS_DIR := $(DTS_DIR)/qcom
	CMDLINE := earlycon console=ttyMSM0,115200 rw
endef

include $(SUBTARGET).mk

$(eval $(call BuildImage))
