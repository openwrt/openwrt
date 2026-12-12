# SPDX-License-Identifier: GPL-2.0-only

define Device/zyxel_keenetic-giga-ii
  SOC := rt6855a
  IMAGE_SIZE := 14976k
  DEVICE_VENDOR := Zyxel
  DEVICE_MODEL := Keenetic Giga II
  IMAGES += factory.bin
  IMAGE/factory.bin := $$(sysupgrade_bin) | pad-to $$$$(BLOCKSIZE) | \
	check-size | \
	zyimage -d 0x6215 -v "ZyXEL Keenetic Giga II"
  DEVICE_PACKAGES := kmod-rt2800-pci kmod-switch-rtl8367b \
	kmod-usb2 kmod-usb-ohci kmod-usb-storage \
	kmod-usb-ledtrig-usbport \
	rt2800-pci-firmware
endef
TARGET_DEVICES += zyxel_keenetic-giga-ii

# NDMS U-Boot jumps to ih_ep after decompressing the kernel. Kernel/CopyImage
# puts .elf before the optional per-device rootfs suffix of the input file.
# Resolve the entry at recipe expansion time, when the matching ELF exists.
define Build/keenetic-ii-uImage
	$(foreach KERNEL_ENTRY,$(or $(shell \
		LC_ALL=C $(KERNEL_CROSS)readelf -h "$(basename $<).elf$(suffix $<)" | \
		awk '/Entry point address:/ && $$NF ~ /^0x[[:xdigit:]]+$$/ { print $$NF; exit }'), \
		$(error Cannot determine the kernel entry point for $<)), \
		$(call Build/uImage,$(1)))
endef

define Device/zyxel_keenetic-ii
  SOC := rt6855a
  IMAGE_SIZE := 14976k
  DEVICE_VENDOR := Zyxel
  DEVICE_MODEL := Keenetic II
  KERNEL := $(KERNEL_DTB) | keenetic-ii-uImage lzma
  IMAGES += factory.bin
  IMAGE/factory.bin := $$(sysupgrade_bin) | pad-to $$$$(BLOCKSIZE) | \
	check-size | \
	zyimage -d 0x5215 -v "ZyXEL Keenetic II"
  DEVICE_PACKAGES := kmod-rt2800-pci \
	kmod-usb2 kmod-usb-ohci kmod-usb-storage \
	kmod-usb-ledtrig-usbport \
	rt2800-pci-firmware
endef
TARGET_DEVICES += zyxel_keenetic-ii
