# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk

CFE_IMAGE := $(CURDIR)/bcmbca-cfe-image.py

# BCMBCA_CFERAM is the CFE RAM stage (cferam.000) of the board's stock
# firmware. It isn't shipped with OpenWrt, each device names the file it
# has to be extracted to.
DEVICE_VARS += BCMBCA_CFERAM CFE_DTB_NAME CFE_WFI_CHIP_ID CFE_WFI_FLASH_TYPE

include $(TOPDIR)/target/linux/bcmbca/kernel.mk

define Build/bcm6846-boot-bundle
	$(STAGING_DIR_HOST)/bin/python3 $(CFE_IMAGE) boot \
		--kernel $@ --dtb $(KDIR)/image-$(DEVICE_DTS).dtb \
		--cferam $(BCMBCA_CFERAM) --output $@.new
	mv $@.new $@
endef

define Build/bcm6846-factory
	$(STAGING_DIR_HOST)/bin/python3 $(CFE_IMAGE) ubi \
		--kernel $(IMAGE_KERNEL) --rootfs $(IMAGE_ROOTFS) \
		--ubinize $(STAGING_DIR_HOST)/bin/ubinize --output $@.ubi
	$(STAGING_DIR_HOST)/bin/y3-image -i $@.ubi -o $@ \
		-c 6846 -m PANTHER -a 'all arm_xscale' \
		-r 'OpenWrt-$(VERSION_NUMBER)' -u GNX -g '$(REVISION)'
	rm $@.ubi
endef

# Boot-file volume content of a firmware slot: cferam.000, vmlinux.lz and
# the DTB.
define Build/cfe-bootfs
	$(CFE_IMAGE) bootfs --kernel $@ --elf $(KDIR)/vmlinux.elf \
		--dtb $(KDIR)/image-$(DEVICE_DTS).dtb --dtb-name $(CFE_DTB_NAME) \
		--cferam $(BCMBCA_CFERAM) -o $@
endef

# Raw pureUBI image of one firmware slot (uncommitted METADATA)
define Build/cfe-ubi
	$(CFE_IMAGE) slot-ubi --bootfs $(IMAGE_KERNEL) --rootfs $(IMAGE_ROOTFS) \
		--peb-size $(BLOCKSIZE:%k=%KiB) --page-size $(PAGESIZE) -o $@
endef

# WFI tag for CFE rescue (TFTP and web) and the stock web UI
# (version 0x5732 is "normal", flag 0x2 "secure BootROM")
define Build/cfe-wfi-tag
	$(TOPDIR)/scripts/cfe-wfi-tag.py --little-endian \
		--input-file $@ --output-file $@.new \
		--version 0x5732 --chip-id $(CFE_WFI_CHIP_ID) \
		--flash-type $(CFE_WFI_FLASH_TYPE) --flags 0x2
	mv $@.new $@
endef

define Device/Default
  PROFILES := Default
endef

include $(SUBTARGET).mk

$(eval $(call BuildImage))
