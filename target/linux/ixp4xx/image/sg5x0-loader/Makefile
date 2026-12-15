# SPDX-License-Identifier: GPL-2.0-only
#
# Second stage loader for SnapGear SG5x0 boards. The addresses are verified on
# the SG580 only.
#
# The boot loader copies only the first 1 MB behind the image header to RAM.
# This loader sits in front of the kernel, fetches the rest of it from flash
# and starts it. The output holds the image header, the loader and the kernel,
# and goes to the start of the "image" partition.
#
# Variables:
#   KERNEL    zImage with appended device tree (absolute path)
#   OUTPUT    file to create (absolute path)
#   MAX_SIZE  space reserved for the output; linking fails if it is larger
#   SOURCE    flash: take the rest of the kernel from flash (default)
#             ram:   the whole file is in RAM already. Use this to try a
#                    kernel with the serial option of the recovery menu,
#                    without writing to flash.
#
# To build the RAM variant by hand, from the top of the tree:
#   make -C target/linux/ixp4xx/image/sg5x0-loader SOURCE=ram \
#	CROSS_COMPILE=<toolchain>/bin/armeb-openwrt-linux- \
#	KERNEL=<zImage+dtb> OUTPUT=<file>

CROSS_COMPILE	:= armeb-openwrt-linux-
KERNEL		:=
OUTPUT		:=
MAX_SIZE	:= 0xec0000
SOURCE		:= flash

ifeq ($(filter flash ram,$(SOURCE)),)
$(error SOURCE must be "flash" or "ram")
endif

CFLAGS		:= -march=armv5te -marm -mbig-endian -nostdlib -nostartfiles \
		   -static -Wall -DSOURCE_$(SOURCE) -DKERNEL_FILE='"$(KERNEL)"'
LDFLAGS		:= -Wl,-T,src/loader.lds -Wl,--build-id=none \
		   -Wl,--defsym=MAX_SIZE=$(MAX_SIZE)

.PHONY: all

all:
	$(CROSS_COMPILE)gcc $(CFLAGS) $(LDFLAGS) -o $(OUTPUT) src/loader.S
	# Convert the file in place
	$(CROSS_COMPILE)objcopy -O binary $(OUTPUT)
