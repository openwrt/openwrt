define Device/mikrotik_nand
	DEVICE_VENDOR := MikroTik
	KERNEL_NAME := vmlinux
	KERNEL_INITRAMFS := kernel-bin | append-dtb-elf
	KERNEL := kernel-bin | append-dtb-elf | package-kernel-ubifs | \
		ubinize-kernel
	IMAGES := sysupgrade.bin
	IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef

define Device/mikrotik_rb3011uias-rm
	$(call Device/mikrotik_nand)
	DEVICE_MODEL := RB3011UiAS-RM
	SOC := qcom-ipq8064
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	KERNEL_UBIFS_OPTS = -m $$(PAGESIZE) -e 124KiB -c $$(PAGESIZE) -x none
	DEVICE_PACKAGES := -kmod-ath10k-ct -wpad-basic-mbedtls \
		-kmod-ata-ahci -kmod-ata-ahci-platform \
		kmod-i2c-gpio kmod-sfp kmod-spi-dev i2c-tools \
		kmod-usb-storage kmod-usb-storage-uas block-mount \
		kmod-fs-ext4 kmod-fs-vfat e2fsprogs dosfstools
	SUPPORTED_DEVICES += mikrotik,rb3011
endef
TARGET_DEVICES += mikrotik_rb3011uias-rm
