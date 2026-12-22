# RouterBOOT only loads ELF files, so wrap the zImage and its DTB in one
define Build/zimage-to-elf
	$(TARGET_CROSS)ld -n -z noexecstack --format=binary -Tdata=0 -e 0 \
		-o $@.new $@
	mv $@.new $@
endef

define Device/checkpoint_l-71
	DEVICE_VENDOR := Check Point
	DEVICE_MODEL := L-71
	DEVICE_DTS := alpine-checkpoint-l71
	KERNEL := kernel-bin | append-dtb | uImage none
	KERNEL_INITRAMFS := kernel-bin | append-dtb | uImage none
	KERNEL_LOADADDR := 0x8000
	KERNEL_NAME := zImage
	KERNEL_SIZE := 16384k
	BLOCKSIZE := 256k
	PAGESIZE := 4096
	DEVICE_PACKAGES := \
		kmod-dsa-mv88e6xxx \
		kmod-gpio-pca953x \
		kmod-hwmon-nct7802 \
		kmod-i2c-designware-platform \
		kmod-phy-marvell \
		kmod-rtc-ds1307 \
		kmod-usb3 \
		kmod-usb-ledtrig-usbport \
		kmod-usb-storage \
		kmod-usb-xhci-pci-renesas
endef
TARGET_DEVICES += checkpoint_l-71

define Device/checkpoint_l-71w
	DEVICE_VENDOR := Check Point
	DEVICE_MODEL := L-71W
	DEVICE_DTS := alpine-checkpoint-l71w
	KERNEL := kernel-bin | append-dtb | uImage none
	KERNEL_INITRAMFS := kernel-bin | append-dtb | uImage none
	KERNEL_LOADADDR := 0x8000
	KERNEL_NAME := zImage
	KERNEL_SIZE := 16384k
	BLOCKSIZE := 256k
	PAGESIZE := 4096
	DEVICE_PACKAGES := \
		ath10k-firmware-qca988x \
		kmod-ath10k \
		kmod-dsa-mv88e6xxx \
		kmod-gpio-pca953x \
		kmod-hwmon-nct7802 \
		kmod-i2c-designware-platform \
		kmod-phy-marvell \
		kmod-rtc-ds1307 \
		kmod-usb3 \
		kmod-usb-ledtrig-usbport \
		kmod-usb-storage \
		kmod-usb-xhci-pci-renesas \
		wpad-basic-mbedtls
endef
TARGET_DEVICES += checkpoint_l-71w

define Device/checkpoint_l-72
	DEVICE_VENDOR := Check Point
	DEVICE_MODEL := L-72
	DEVICE_DTS := alpine-checkpoint-l72
	KERNEL := kernel-bin | append-dtb | uImage none
	KERNEL_INITRAMFS := kernel-bin | append-dtb | uImage none
	KERNEL_LOADADDR := 0x8000
	KERNEL_NAME := zImage
	KERNEL_SIZE := 16384k
	BLOCKSIZE := 256k
	PAGESIZE := 4096
	DEVICE_PACKAGES := \
		kmod-gpio-pca953x \
		kmod-gpio-pcf857x \
		kmod-hwmon-nct7802 \
		kmod-i2c-designware-platform \
		kmod-phy-marvell \
		kmod-rtc-ds1307 \
		kmod-sfp \
		kmod-usb3 \
		kmod-usb-ledtrig-usbport \
		kmod-usb-storage \
		kmod-usb-xhci-pci-renesas
endef
TARGET_DEVICES += checkpoint_l-72

define Device/mikrotik_rb1100ahx4
	DEVICE_VENDOR := MikroTik
	DEVICE_MODEL := RB1100AHx4
	DEVICE_ALT0_VENDOR := MikroTik
	DEVICE_ALT0_MODEL := RB1100AHx4
	DEVICE_ALT0_VARIANT := Dude Edition (RB1100Dx4)
	DEVICE_DTS := alpine-mikrotik-rb1100ahx4
	KERNEL := kernel-bin | append-dtb | zimage-to-elf | \
		package-kernel-ubifs | ubinize-kernel
	KERNEL_INITRAMFS := kernel-bin | append-dtb | zimage-to-elf
	KERNEL_NAME := zImage
	KERNEL_SIZE := 20480k
	KERNEL_UBIFS_OPTS = -m $$(PAGESIZE) -e 124KiB -c $$(PAGESIZE) -x none
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	DEVICE_PACKAGES := \
		-uboot-envtools \
		kmod-dsa-rtl8365mb \
		kmod-gpio-beeper
endef
TARGET_DEVICES += mikrotik_rb1100ahx4

define Device/mikrotik_rb4011igs-rm
	DEVICE_VENDOR := MikroTik
	DEVICE_MODEL := RB4011iGS+RM
	DEVICE_DTS := alpine-mikrotik-rb4011igs-rm
	KERNEL := kernel-bin | append-dtb | zimage-to-elf | \
		package-kernel-ubifs | ubinize-kernel
	KERNEL_INITRAMFS := kernel-bin | append-dtb | zimage-to-elf
	KERNEL_NAME := zImage
	KERNEL_SIZE := 20480k
	KERNEL_UBIFS_OPTS = -m $$(PAGESIZE) -e 124KiB -c $$(PAGESIZE) -x none
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	DEVICE_PACKAGES := \
		-uboot-envtools \
		kmod-dsa-rtl8365mb \
		kmod-i2c-gpio \
		kmod-sfp
endef
TARGET_DEVICES += mikrotik_rb4011igs-rm

define Device/netgear_r9000
	DEVICE_VENDOR := NETGEAR
	DEVICE_MODEL := Nighthawk X10 R9000
	DEVICE_ALT0_VENDOR := NETGEAR
	DEVICE_ALT0_MODEL := Nighthawk Pro Gaming XR700
	DEVICE_DTS := alpine-netgear-r9000
	KERNEL := kernel-bin | append-dtb | uImage none
	KERNEL_INITRAMFS := kernel-bin | append-dtb | uImage none
	KERNEL_LOADADDR := 0x8000
	KERNEL_NAME := zImage
	KERNEL_SIZE := 32768k
	KERNEL_SUFFIX := -uImage
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	UBINIZE_OPTS := -E 5
	SUPPORTED_DEVICES += netgear,xr700
	NETGEAR_BOARD_ID := R9000
	NETGEAR_HW_ID := 29765235+0+512+1024+4x4+4x4
	IMAGES += factory.img
	IMAGE/factory.img := append-string -e '\xff\xff\xff\xff' | append-kernel | \
		pad-offset $$$$(BLOCKSIZE) 64 | append-uImage-fakehdr filesystem | \
		pad-to $$$$(KERNEL_SIZE) | append-ubi | netgear-dni
	IMAGE/sysupgrade.bin := append-string -e '\xff\xff\xff\xff' | append-kernel | \
		pad-offset $$$$(BLOCKSIZE) 64 | append-uImage-fakehdr filesystem | \
		sysupgrade-tar kernel=$$$$@ | append-metadata
	DEVICE_PACKAGES := \
		ath10k-firmware-qca9984 \
		kmod-ath10k \
		kmod-dsa-qca8k \
		kmod-gpio-pca953x \
		kmod-hwmon-g762 \
		kmod-i2c-designware-platform \
		kmod-mdio-gpio \
		kmod-usb3 \
		kmod-usb-ledtrig-usbport \
		kmod-usb-storage \
		wpad-basic-mbedtls
endef
TARGET_DEVICES += netgear_r9000
