# SPDX-License-Identifier: GPL-2.0-only

include ./common.mk

define Device/d-link_dgs-1250-52xmp
  SOC := rtl9311
  DEVICE_VENDOR := D-Link
  DEVICE_MODEL := DGS-1250-52XMP
  IMAGE_SIZE := 24576k
  DEVICE_PACKAGES := kmod-eeprom-at24 kmod-pse-realtek-mcu-uart
  $(Device/kernel-lzma)
endef
TARGET_DEVICES += d-link_dgs-1250-52xmp

define Device/draytek_g2540xs
  SOC := rtl9311
  DEVICE_VENDOR := DrayTek
  DEVICE_MODEL := VigorSwitch G2540xs
  IMAGE_SIZE := 31232k
  DEVICE_PACKAGES += kmod-hwmon-adt7475
  $(Device/kernel-lzma)
endef
TARGET_DEVICES += draytek_g2540xs

define Device/hasivo_f5800w-12s-plus
  SOC := rtl9313
  DEVICE_VENDOR := Hasivo
  DEVICE_MODEL := F5800W-12S+
  IMAGE_SIZE := 29696k
  DEVICE_PACKAGES := kmod-hasivo-mcu-wdt kmod-hasivo-mcu-sensor kmod-rtc-pcf8563
  $(Device/kernel-lzma)
endef
TARGET_DEVICES += hasivo_f5800w-12s-plus

define Device/hasivo_s1300wp-8xgt-4s-plus
  SOC := rtl9313
  DEVICE_VENDOR := Hasivo
  DEVICE_MODEL := S1300WP-8XGT-4S+
  IMAGE_SIZE := 29696k
  DEVICE_PACKAGES := kmod-phy-realtek kmod-rtc-pcf8563 rtl826x-firmware \
		     kmod-hasivo-mcu-wdt kmod-hasivo-mcu-sensor kmod-pse-hasivo-hs104 \
		     kmod-mfd-hasivo-stc8
  $(Device/kernel-lzma)
endef
TARGET_DEVICES += hasivo_s1300wp-8xgt-4s-plus

define Device/hasivo_s5800w-24gt-6s-plus
  SOC := rtl9313
  UIMAGE_MAGIC := 0x93000000
  DEVICE_VENDOR := Hasivo
  DEVICE_MODEL := S5800W-24GT-6S+
  IMAGE_SIZE := 14848k
  $(Device/kernel-lzma)
  IMAGES += factory.bin
  IMAGE/factory.bin := append-kernel | append-rootfs | pad-rootfs | check-size
endef
TARGET_DEVICES += hasivo_s5800w-24gt-6s-plus

define Device/horaco_zx-swtgw2c48ns
  SOC := rtl9313
  DEVICE_VENDOR := Horaco
  DEVICE_MODEL := ZX-SWTGW2C48NS
  DEVICE_ALT0_VENDOR := HRUI
  DEVICE_ALT0_MODEL := HR-SWTGW2C48NS
  DEVICE_ALT1_VENDOR := SODOLA
  DEVICE_ALT1_MODEL := SL-SWTGW2C48NS
  DEVICE_PACKAGES := rtl826x-firmware kmod-hwmon-adt7475
  IMAGE_SIZE := 28672k
  UIMAGE_MAGIC := 0x83800000
  $(Device/kernel-lzma)
  IMAGES += factory.bin
  IMAGE/factory.bin := \
	append-kernel | \
	pad-to 64k | \
	append-rootfs | \
	pad-rootfs | \
	check-size
endef
TARGET_DEVICES += horaco_zx-swtgw2c48ns

define Device/mokerlink_10gt080m
  SOC := rtl9313
  DEVICE_VENDOR := MokerLink
  DEVICE_MODEL := 10GT080M
  IMAGE_SIZE := 14336k
  DEVICE_PACKAGES := kmod-phy-realtek rtl826x-firmware
  UIMAGE_MAGIC := 0x83800000
  $(Device/kernel-lzma)
endef
TARGET_DEVICES += mokerlink_10gt080m

define Device/piolink_tifront-cs2310gx
  SOC := rtl9311
  DEVICE_VENDOR := PIOLINK
  DEVICE_MODEL := TiFRONT CS2310GX
  IMAGE_SIZE := 29696k
  DEVICE_PACKAGES := kmod-hwmon-adt7475
  $(Device/kernel-lzma)
endef
TARGET_DEVICES += piolink_tifront-cs2310gx

define Device/plasmacloud-common
  SOC := rtl9312
  UIMAGE_MAGIC := 0x93100000
  DEVICE_VENDOR := Plasma Cloud
  IMAGE_SIZE := 13376k
  BLOCKSIZE := 64k
  DEVICE_PACKAGES := kmod-hwmon-adt7475
  KERNEL_INITRAMFS := \
    kernel-bin | \
    append-dtb | \
    lzma | \
    uImage lzma
  KERNEL := kernel-bin | append-dtb | lzma | uImage lzma | pad-to $$(BLOCKSIZE)
  IMAGES += factory.bin
  IMAGE/factory.bin := append-kernel | append-rootfs | pad-rootfs | check-size
  IMAGE/sysupgrade.bin := append-rootfs | pad-rootfs | sysupgrade-tar rootfs=$$$$@ | append-metadata
endef

define Device/plasmacloud_esx28
  $(Device/plasmacloud-common)
  DEVICE_MODEL := ESX28
endef
TARGET_DEVICES += plasmacloud_esx28

define Device/plasmacloud_psx28
  $(Device/plasmacloud-common)
  DEVICE_MODEL := PSX28
  DEVICE_PACKAGES += kmod-pse-realtek-mcu-i2c
endef
TARGET_DEVICES += plasmacloud_psx28

define Device/sirivision_sr-st31212f
  SOC := rtl9313
  UIMAGE_MAGIC := 0x93000000
  DEVICE_VENDOR := Sirivision
  DEVICE_MODEL := SR-ST31212F
  IMAGE_SIZE := 13312k
  $(Device/kernel-lzma)
endef
TARGET_DEVICES += sirivision_sr-st31212f

define Device/ubnt_usw-pro-xg-10-poe
  SOC := rtl9313
  DEVICE_VENDOR := Ubiquiti
  DEVICE_MODEL := UniFi USW Pro XG 10 PoE
  IMAGE_SIZE := 30272k
  DEVICE_PACKAGES := rtl826x-firmware kmod-hwmon-adt7475 kmod-pse-realtek-mcu-i2c
  $(Device/kernel-lzma)
endef
TARGET_DEVICES += ubnt_usw-pro-xg-10-poe

define Device/ubnt_usw-pro-xg-8-poe
  SOC := rtl9313
  DEVICE_VENDOR := Ubiquiti
  DEVICE_MODEL := UniFi USW Pro XG 8 PoE
  IMAGE_SIZE := 30272k
  DEVICE_PACKAGES := rtl826x-firmware kmod-hwmon-adt7475 kmod-pse-realtek-mcu-i2c
  $(Device/kernel-lzma)
endef
TARGET_DEVICES += ubnt_usw-pro-xg-8-poe

define Device/xikestor_sks8300-12x-v1
  SOC := rtl9313
  DEVICE_VENDOR := XikeStor
  DEVICE_MODEL := SKS8300-12X
  DEVICE_VARIANT := V1
  BLOCKSIZE := 64k
  KERNEL_SIZE := 8192k
  IMAGE_SIZE := 30720k
  IMAGE/sysupgrade.bin := pad-extra 256 | append-kernel | xikestor-nosimg | \
        jffs2 nos.img -e 4KiB -x lzma | pad-to $$$$(KERNEL_SIZE) | \
        append-rootfs | pad-rootfs | append-metadata | check-size
endef
TARGET_DEVICES += xikestor_sks8300-12x-v1

define Device/xikestor_sks8300-12x-v2
  SOC := rtl9313
  DEVICE_VENDOR := XikeStor
  DEVICE_MODEL := SKS8300-12X
  DEVICE_VARIANT := V2
  IMAGE_SIZE := 13312k
  DEVICE_PACKAGES := kmod-hwmon-max6650 kmod-hwmon-lm75 kmod-thermal
  IMAGE/sysupgrade.bin := pad-extra 16 | append-kernel | pad-to 64k | \
	append-rootfs | pad-rootfs | append-metadata | check-size
  $(Device/kernel-lzma)
endef
TARGET_DEVICES += xikestor_sks8300-12x-v2

define Device/zyxel_xgs2220-30hp
  SOC := rtl9311
  DEVICE_VENDOR := Zyxel
  DEVICE_MODEL := XGS2220-30HP
  DEVICE_PACKAGES := kmod-hwmon-lm85 kmod-hwmon-gpiofan kmod-i2c-mux-pca954x \
	kmod-pse-realtek-mcu-uart kmod-seg-led-gpio
  FLASH_ADDR := 0xb4290000
  IMAGE_SIZE := 30208k
  ZYNFW_ALIGN := 0x10000
  $(Device/zyxel_zynos)
endef
TARGET_DEVICES += zyxel_xgs2220-30hp

define Device/zyxel_xs1930
  SOC := rtl9313
  DEVICE_PACKAGES := kmod-hwmon-lm85 kmod-hwmon-gpiofan
  FLASH_ADDR := 0xb4280000
  IMAGE_SIZE := 31808k
  ZYNFW_ALIGN := 0x10000
  $(Device/zyxel_zynos)
endef

define Device/zyxel_xs1930-10
  DEVICE_MODEL := XS1930-10
  $(Device/zyxel_xs1930)
endef
TARGET_DEVICES += zyxel_xs1930-10

define Device/zyxel_xs1930-12f
  DEVICE_MODEL := XS1930-12F
  $(Device/zyxel_xs1930)
endef
TARGET_DEVICES += zyxel_xs1930-12f

define Device/zyxel_xs1930-12hp
  DEVICE_MODEL := XS1930-12HP
  $(Device/zyxel_xs1930)
  DEVICE_PACKAGES += kmod-pse-realtek-mcu-i2c
endef
TARGET_DEVICES += zyxel_xs1930-12hp
