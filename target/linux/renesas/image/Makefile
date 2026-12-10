# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk

DEVICE_VARS += UBOOT_DEVICE_NAME

define Build/Compile
	$(CP) $(LINUX_DIR)/COPYING $(KDIR)/COPYING.linux
endef

### Image scripts ###
define Build/boot-common
	# This creates a new folder copies the dtb and the kernel image
	rm -fR $@.boot
	mkdir -p $@.boot
	$(CP) $(IMAGE_KERNEL) $@.boot/kernel.img
endef

define Build/boot-script-envvar
	# Make an U-boot image and copy it to the boot partition
        mkimage -A arm -O linux -T script -C none -a 0 -e 0 -d $(if $(1),$(1),$(DEVICE_VARIANT)).bootscript $@.boot/boot.scr
	# Create environment variables binary
	mkenvimage -s 0x10000 envvar -o $@.boot/envvar.bin
endef

define Build/smarc-rzg2lx-img
	# Creates the final SD/eMMC images,
	# combining boot partition, root partition as well as the u-boot bootloader

	# Generate a new partition table in $@
	# BL2 expects the FIP to be located at sector 128 on the MMC storage
	# 1M alignment to make sure BL2 and FIP can be allocated
	PADDING=1 $(SCRIPT_DIR)/gen_image_generic.sh \
		$@ \
		$(CONFIG_TARGET_KERNEL_PARTSIZE) $@.boot \
		$(CONFIG_TARGET_ROOTFS_PARTSIZE) $(IMAGE_ROOTFS) \
		1024
endef

### eMMC / SD card ###
#define Build/firmware
#	# Copy boot parameters, BL2 and FIP (BL31 / u-boot) at sectors 1, 8 and 128 respectively
#	dd if="$(STAGING_DIR_IMAGE)"/$(UBOOT_DEVICE_NAME)-bootparams.img of="$@" seek=1 conv=notrunc
#	dd if="$(STAGING_DIR_IMAGE)"/$(UBOOT_DEVICE_NAME)-bl2.img of="$@" seek=8 conv=notrunc
#	dd if="$(STAGING_DIR_IMAGE)"/$(UBOOT_DEVICE_NAME)-u-boot.fip of="$@" seek=128 conv=notrunc
#	# Copy environment variables binary at sector 1920
#	dd if=$@.boot/envvar.bin of="$@" seek=1920 conv=notrunc
#endef

### qSPI ###
define Build/firmware
	# Reserve the bootloader partitions before the kernel at 0x140000.
	dd if=$@ of=$@.new bs=$(BLOCKSIZE) seek=320
	mv $@.new $@
	dd if="$(STAGING_DIR_IMAGE)"/$(UBOOT_DEVICE_NAME)-bl2_bp.img of="$@" seek=0 conv=notrunc
	# Write image at offset 0x20000 using BLOCKSIZE blocks
	dd if="$(STAGING_DIR_IMAGE)"/$(UBOOT_DEVICE_NAME)-u-boot.fip of="$@" bs=$(BLOCKSIZE) seek=32 conv=notrunc
	# Copy environment variables binary at offset 0x120000.
	dd if=$@.boot/envvar.bin of="$@" bs=$(BLOCKSIZE) seek=288 conv=notrunc
endef

### Devices ###
define Device/Default
  DEVICE_VENDOR := Renesas
  PROFILES := Default
  KERNEL = kernel-bin | lzma | fit lzma $$(DTS_DIR)/$$(DEVICE_DTS).dtb
  IMAGES := sysupgrade.img factory.img full-qspi.img
  DEVICE_DTS = renesas/$$(SOC)-smarc
  DEVICE_VARIANT := qspi
  KERNEL_SIZE := 8192k
  IMAGE_SIZE := 16384k
  BLOCKSIZE := 4k
  IMAGE/factory.img := boot-common | append-kernel | pad-to $$(KERNEL_SIZE) | append-rootfs | pad-rootfs | check-size $$(IMAGE_SIZE)
  #IMAGE/sysupgrade.img.gz := boot-common | boot-script-envvar | smarc-rzg2lx-img | gzip | append-metadata
  IMAGE/sysupgrade.img := boot-common | append-kernel | pad-to $$(KERNEL_SIZE) | append-rootfs | pad-rootfs | check-size $$(IMAGE_SIZE) | append-metadata
  IMAGE/full-qspi.img := boot-common | append-kernel | pad-to $$(KERNEL_SIZE) | append-rootfs | pad-rootfs | check-size $$(IMAGE_SIZE) | boot-script-envvar | firmware
endef

include $(SUBTARGET).mk

$(eval $(call BuildImage))
