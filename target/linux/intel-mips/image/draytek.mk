# SPDX-License-Identifier: GPL-2.0-only
#
# Image rules for the DrayTek Vigor166, a GRX350 board that boots from a
# 16 MiB SPI NOR flash. Its boot loader is a U-Boot derivative, so the kernel
# is an ordinary legacy uImage and not AVM's EVA container. The load address
# and the entry point are the SoC's and come from seale.mk.

define Device/draytek_vigor166
  DEVICE_VENDOR := DrayTek
  DEVICE_MODEL := Vigor166
  SOC := xrx500
  # Kept n like the other boards of this target: it is not upstream.
  DEFAULT := n
  DEVICE_DTS := draytek_vigor166
  KERNEL := kernel-bin | append-dtb | lzma | uImage lzma
  # Not compressed. With the root file system inside, the kernel is far
  # beyond the 8 MiB that a bootm of this boot loader's age can be expected
  # to unpack, and an uncompressed image only has to be moved. Loaded with
  # tftpboot to 0x804fffc0, the payload already sits at 0x80500000.
  KERNEL_INITRAMFS := kernel-bin | append-dtb | uImage none
  # The boot loader's command reads this much from the start of the firmware
  # partition and hands it to bootm.
  KERNEL_SIZE := 7744k
  # The firmware partition is the 15 MiB behind the boot loader, its
  # environment and the vendor's configuration blocks.
  BLOCKSIZE := 64k
  IMAGE_SIZE := 15360k
  IMAGES := sysupgrade.bin
  IMAGE/sysupgrade.bin := append-kernel | pad-to $$$$(BLOCKSIZE) | \
	append-rootfs | pad-rootfs | check-size | append-metadata
  # The four lamps of the panel hang off GPIOs of the SoC. The DSL chip is
  # a VRX618 on PCIe: kernel drivers and the daemon that runs the line.
  DEVICE_PACKAGES := kmod-dsa-lantiq-gswip-xrx500 xrx500-phy11g-firmware \
	pciutils kmod-leds-gpio kmod-vrx619-dsl vrx618-dsl-control
endef
TARGET_DEVICES += draytek_vigor166
