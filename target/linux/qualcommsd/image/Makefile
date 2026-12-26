# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk

# Boot chain and partition table, written through EDL:
#   EDL_GPT           partition layout in gpt/
#   EDL_DISK_SECTORS  eMMC size in 512 byte sectors
#   EDL_SBL1          replacement for the stock sbl1, optional
DEVICE_VARS += EDL_DISK_SECTORS EDL_GPT EDL_SBL1

# <file in $(STAGING_DIR_IMAGE)>:<file in the archive>
EDL_BLOBS = \
	msm8916-tz.mbn:tz.mbn \
	qhypstub.mbn:hyp.mbn \
	u-boot-$(DEVICE_NAME).mbn:aboot.mbn \
	msm8916-boot-firmware-LICENSE.txt:LICENSE.msm8916-boot-firmware.txt \
	$(if $(EDL_SBL1),$(EDL_SBL1):sbl1.mbn)

define Build/edl-package
	$(if $(EDL_GPT),,$(error $(DEVICE_NAME): EDL_GPT is not set))
	$(if $(EDL_DISK_SECTORS),,$(error $(DEVICE_NAME): EDL_DISK_SECTORS is not set))
	rm -rf $@.edl
	mkdir -p $@.edl
	for blob in $(EDL_BLOBS); do \
		src="$(STAGING_DIR_IMAGE)/$${blob%%:*}"; \
		[ -f "$$src" ] || { \
			echo "$(DEVICE_NAME): $$src not found, is u-boot-$(DEVICE_NAME) selected?" >&2; \
			exit 1; \
		}; \
		$(CP) "$$src" "$@.edl/$${blob#*:}" || exit 1; \
	done
	$(CURDIR)/edl-gpt.py $(CURDIR)/gpt/$(EDL_GPT) $(EDL_DISK_SECTORS) $@.edl
	$(CURDIR)/edl-rawprogram.sh $@.edl $(CURDIR)/gpt/$(EDL_GPT) $(EDL_DISK_SECTORS) \
		$(if $(EDL_SBL1),sbl1.mbn sbl1) \
		tz.mbn tz hyp.mbn hyp aboot.mbn aboot
	chmod 0644 $@.edl/*
	$(TAR) -C $@.edl -cf $@.tar --sort=name --numeric-owner --owner=0 --group=0 \
		--mode=go-w $(if $(SOURCE_DATE_EPOCH),--mtime="@$(SOURCE_DATE_EPOCH)") .
	$(STAGING_DIR_HOST)/bin/gzip -n -9 -c $@.tar > $@
	rm -rf $@.tar $@.edl
endef

define Device/Default
	PROFILES := Default
	# DEVICE_VARS without a default keep the value of the previous device
	EDL_GPT :=
	EDL_DISK_SECTORS :=
	EDL_SBL1 :=
	DEVICE_DTS_DIR := ../dts
	KERNEL_NAME := Image
	KERNEL_LOADADDR := 0x80080000
	KERNEL_SUFFIX := -boot.itb
	KERNEL = kernel-bin | libdeflate-gzip | \
		fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb | pad-to 4k | check-size 16m
	IMAGES := boot.itb rootfs.img sysupgrade.bin
	IMAGE/boot.itb := append-kernel
	# the zeroed tail keeps stale data from being taken for an overlay
	IMAGE/rootfs.img := append-rootfs | pad-to 64k | pad-extra 1M
	IMAGE/sysupgrade.bin := append-rootfs | pad-to 64k | \
		sysupgrade-tar rootfs=$$$$@ | append-metadata
endef

include $(SUBTARGET).mk

$(eval $(call BuildImage))
