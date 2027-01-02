DEVICE_VARS += TPLINK_HWID TPLINK_HWREV TPLINK_FLASHLAYOUT TPLINK_HEADER_VERSION

define Build/spi-loader-okli-compile
	rm -rf $@.spi-loader-okli
	$(CP) spi-loader $@.spi-loader-okli
	$(MAKE) -C $@.spi-loader-okli \
		CROSS_COMPILE="$(TARGET_CROSS)" CONFIG="$(DEVICE_NAME)"
	cp "$@.spi-loader-okli/out/uImage" "$@"
	rm -rf $@.spi-loader-okli
endef

define Build/spi-loader-okli
	cat $(KDIR)/loader-$(1) "$@" > "$@.new"
	mv "$@.new" "$@"
endef

# The WatchGuard U-Boot loads uImage_t30 and t30.dtb from an ext2
# filesystem on partition 3. Pin the UUID and hash seed and make the
# files owned by root, so the image is reproducible.
WATCHGUARD_T30_BOOTFS_UUID = $(patsubst %00,%03,$(IMG_PART_DISKGUID))

define Build/watchguard-t30-bootfs
	rm -rf $@.bootdir $@.bootfs $@.cmds
	mkdir -p $@.bootdir
	$(CP) $@ $@.bootdir/uImage_t30
	$(CP) $(KDIR)/image-$(DEVICE_DTS).dtb $@.bootdir/t30.dtb
	SOURCE_DATE_EPOCH=$(SOURCE_DATE_EPOCH) $(STAGING_DIR_HOST)/bin/mkfs.ext2 \
		-q -F -U $(WATCHGUARD_T30_BOOTFS_UUID) \
		-E hash_seed=$(WATCHGUARD_T30_BOOTFS_UUID) \
		-d $@.bootdir $@.bootfs 32768
	( cd $@.bootdir && find . -mindepth 1 \
		-printf 'set_inode_field /%P uid 0\nset_inode_field /%P gid 0\n' ) > $@.cmds
	SOURCE_DATE_EPOCH=$(SOURCE_DATE_EPOCH) $(STAGING_DIR_HOST)/bin/debugfs \
		-w -f $@.cmds $@.bootfs > /dev/null
	mv $@.bootfs $@
	rm -rf $@.bootdir $@.cmds
endef

# p1 is unused; it keeps the boot partition at p3 for the WatchGuard U-Boot.
define Build/watchguard-t30-sdcard
	dd if=/dev/zero of=$@.p1 bs=1M count=2 2> /dev/null
	SIGNATURE="$(IMG_PART_SIGNATURE)" \
	./gen_mpc85xx_sdcard_img.sh $@ \
		83 2 $@.p1 \
		83 64 $(IMAGE_ROOTFS) \
		83 32 $(IMAGE_KERNEL)
	rm -f $@.p1
endef

define Device/aerohive_br200-wp
  DEVICE_VENDOR := Aerohive
  DEVICE_MODEL := BR200-WP
  DEVICE_PACKAGES := kmod-dsa-qca8k kmod-crypto-hw-talitos
  BLOCKSIZE := 128k
  KERNEL_NAME := simpleImage.br200-wp
  KERNEL := kernel-bin | uImage none
  KERNEL_INITRAMFS := kernel-bin | uImage none
  KERNEL_ENTRY := 0x3000000
  KERNEL_LOADADDR := 0x3000000
  KERNEL_SIZE := 8m
  IMAGES := fdt.bin sysupgrade.bin
  IMAGE/fdt.bin := append-dtb
  IMAGE/sysupgrade.bin := append-dtb | pad-to 256k | check-size 256k | \
	append-uImage-fakehdr ramdisk | pad-to 256k | check-size 512k | \
	append-rootfs | pad-rootfs $$(BLOCKSIZE) | pad-to 41216k | check-size 41216k | \
	append-kernel | append-metadata
  IMAGE_SIZE = 63m
endef
TARGET_DEVICES += aerohive_br200-wp

define Device/enterasys_ws-ap3715i
  DEVICE_VENDOR := Enterasys
  DEVICE_MODEL := WS-AP3715i
  DEVICE_PACKAGES := kmod-phy-at803x kmod-crypto-hw-caam
  BLOCKSIZE := 64k
  KERNEL_NAME := simpleImage.ws-ap3715i
  KERNEL_ENTRY := 0x3000000
  KERNEL_LOADADDR := 0x3000000
  KERNEL = kernel-bin | libdeflate-gzip | uImage gzip
  IMAGES := sysupgrade.bin
  IMAGE/sysupgrade.bin := append-kernel | append-rootfs | pad-rootfs | append-metadata
endef
TARGET_DEVICES += enterasys_ws-ap3715i

define Device/tplink_tl-wdr4900-v1
  DEVICE_VENDOR := TP-Link
  DEVICE_MODEL := TL-WDR4900
  DEVICE_VARIANT := v1
  DEVICE_COMPAT_VERSION := 1.1
  DEVICE_COMPAT_MESSAGE := Config cannot be migrated from swconfig to DSA
  DEVICE_PACKAGES := kmod-usb-ledtrig-usbport kmod-dsa-qca8k kmod-crypto-aes-ppc-spe
  TPLINK_HEADER_VERSION := 1
  TPLINK_HWID := 0x49000001
  TPLINK_HWREV := 1
  TPLINK_FLASHLAYOUT := 16Mppc
  KERNEL_NAME := simpleImage.tl-wdr4900-v1
  KERNEL_INITRAMFS :=
  KERNEL := kernel-bin | uImage none -M 0x4f4b4c49 | spi-loader-okli $(1)
  KERNEL_ENTRY := 0x3000000
  KERNEL_LOADADDR := 0x3000000
  SUPPORTED_DEVICES += tl-wdr4900-v1
  COMPILE := loader-$(1)
  COMPILE/loader-$(1) := spi-loader-okli-compile
  ARTIFACTS := fdt.bin
  ARTIFACT/fdt.bin := append-dtb
  IMAGES := factory.bin sysupgrade.bin
  IMAGE/sysupgrade.bin := tplink-v1-image sysupgrade | append-metadata
  IMAGE/factory.bin := tplink-v1-image factory
endef
TARGET_DEVICES += tplink_tl-wdr4900-v1

define Device/watchguard_firebox-t10
  DEVICE_VENDOR := Watchguard
  DEVICE_MODEL := Firebox T10
  DEVICE_ALT0_VENDOR := Watchguard
  DEVICE_ALT0_MODEL := Firebox T10-W
  DEVICE_PACKAGES := kmod-rtc-s35390a kmod-eeprom-at24 kmod-phy-at803x \
	kmod-crypto-hw-caam
  # This boot loader doesn't reliably boot an uncompressed image,
  # therefore resort to gzipping the already compressed zImage
  KERNEL = kernel-bin | libdeflate-gzip | fit gzip $(KDIR)/image-$$(DEVICE_DTS).dtb
  KERNEL_NAME := zImage.la3000000
  KERNEL_ENTRY := 0x3000000
  KERNEL_LOADADDR := 0x3000000
  KERNEL_SIZE := 5m
  IMAGES := sysupgrade.bin
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef
TARGET_DEVICES += watchguard_firebox-t10

define Device/watchguard_firebox-t15
  DEVICE_VENDOR := Watchguard
  DEVICE_MODEL := Firebox T15
  DEVICE_ALT0_VENDOR := Watchguard
  DEVICE_ALT0_MODEL := Firebox T15-W
  DEVICE_PACKAGES := kmod-rtc-s35390a kmod-eeprom-at24 kmod-phy-at803x \
	kmod-crypto-hw-caam
  # This boot loader doesn't reliably boot an uncompressed image,
  # therefore resort to gzipping the already compressed zImage
  KERNEL = kernel-bin | libdeflate-gzip | fit gzip $(KDIR)/image-$$(DEVICE_DTS).dtb
  KERNEL_NAME := zImage.la3000000
  KERNEL_ENTRY := 0x3000000
  KERNEL_LOADADDR := 0x3000000
  KERNEL_SIZE := 5m
  IMAGES := sysupgrade.bin
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef
TARGET_DEVICES += watchguard_firebox-t15

define Device/watchguard_firebox-t30
  DEVICE_DTS_DIR := $(DTS_DIR)/fsl
  DEVICE_VENDOR := Watchguard
  DEVICE_MODEL := Firebox T30
  DEVICE_ALT0_VENDOR := Watchguard
  DEVICE_ALT0_MODEL := Firebox T30-W
  DEVICE_PACKAGES := ath10k-firmware-qca988x-ct block-mount e2fsprogs \
    kmod-ath10k-ct kmod-dsa-mv88e6xxx kmod-fs-ext4 kmod-loop \
    kmod-rtc-s35390a kmod-usb-storage kmod-crypto-hw-talitos
  FILESYSTEMS := squashfs
  KERNEL = kernel-bin | uImage none | watchguard-t30-bootfs
  KERNEL_INITRAMFS := kernel-bin | uImage none
  KERNEL_NAME := zImage.la3000000
  KERNEL_ENTRY := 0x3000000
  KERNEL_LOADADDR := 0x3000000
  IMAGES := factory.img.gz sysupgrade.bin
  IMAGE/factory.img.gz := watchguard-t30-sdcard | libdeflate-gzip
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef
TARGET_DEVICES += watchguard_firebox-t30

define Device/sophos_red-15w-rev1
  DEVICE_VENDOR := Sophos
  DEVICE_MODEL := RED 15w
  DEVICE_VARIANT := Rev.1
  DEVICE_PACKAGES := kmod-phy-realtek kmod-crypto-hw-caam
  # Original firmware uses a dedicated DTB-partition.
  # The bootloader however supports FIT-images.
  KERNEL = kernel-bin | libdeflate-gzip | fit gzip $(KDIR)/image-$$(DEVICE_DTS).dtb
  IMAGES := sysupgrade.bin
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef
TARGET_DEVICES += sophos_red-15w-rev1
