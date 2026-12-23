define Build/fit-inline-rootfs
	rm -f $@.dtb $@.kernel
	cp $@ $@.kernel
	cp $(word 2,$(1)) $@.dtb
	cp $@.kernel $@
	$(call Build/fit-its,$(word 1,$(1)) $@.dtb with-rootfs)
	$(call Build/fit-image,$(word 1,$(1)) $@.dtb with-rootfs)
	kernel_size="$$(stat -c%s $@.kernel)"; \
	rootfs_offset="$$(grep -oba hsqs $@ | \
		awk -F: -v limit="$$kernel_size" '$$1 >= limit {print $$1; exit}')"; \
	[ -n "$$rootfs_offset" ] || { echo "Failed to locate SquashFS in $@"; exit 1; }; \
	pad="$$(( (4096 - ($$rootfs_offset % 4096)) % 4096 ))"; \
	cp $(word 2,$(1)) $@.dtb; \
	dd if=/dev/zero bs=1 count="$$pad" >> $@.dtb 2>/dev/null; \
	cp $@.kernel $@; \
	$(call Build/fit-its,$(word 1,$(1)) $@.dtb with-rootfs)
	$(call Build/fit-image,$(word 1,$(1)) $@.dtb with-rootfs)
	kernel_size="$$(stat -c%s $@.kernel)"; \
	rootfs_offset="$$(grep -oba hsqs $@ | \
		awk -F: -v limit="$$kernel_size" '$$1 >= limit {print $$1; exit}')"; \
	[ "$$(( $$rootfs_offset % 4096 ))" -eq 0 ] || { echo "SquashFS is misaligned in $@"; exit 1; }; \
	rm -f $@.dtb $@.kernel
endef

define Device/iodata_wn-7d36qr
	$(call Device/FitImageLzma)
	$(call Device/UbiFit)
	DEVICE_VENDOR := I-O DATA
	DEVICE_MODEL := WN-7D36QR
	DEVICE_DTS := ipq5332-iodata-wn-7d36qr
	# Stock U-Boot 2016.01 bootipq asks the kernel FIT for config@mi04.1-c2.
	DEVICE_DTS_CONFIG := config@mi04.1-c2
	SOC := ipq5332
	SUPPORTED_DEVICES += iodata,wn-7d36qr
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	KERNEL_INSTALL := 1
	KERNEL_SIZE := 6096k
	# rootfs MTD partition is 0x33c0000 (51.75 MiB); rootfs_1 is the fallback.
	IMAGE_SIZE := 52992k
	NAND_SIZE := 128m
	DEVICE_PACKAGES := kmod-ath12k ipq-wifi-iodata_wn-7d36qr \
		kmod-phy-realtek kmod-qrtr-smd
endef
TARGET_DEVICES += iodata_wn-7d36qr
