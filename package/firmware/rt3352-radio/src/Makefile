# SPDX-License-Identifier: GPL-2.0-or-later
CROSS ?= mipsel-openwrt-linux-musl-
VERSION ?= unknown
CFLAGS = -Os -march=24kc -EL -mno-abicalls -fno-pic -G0 -ffreestanding -nostdlib -msoft-float \
	-fno-builtin -fno-stack-protector -fno-strict-aliasing -Wall -Wextra -Werror
ifneq ($(AIRTIME_PERCENT),)
  CFLAGS += -DAIRTIME_PERCENT=$(AIRTIME_PERCENT)
endif
# the driver looks for the version of the protocol that it speaks
BIN := rt3352-radio-$(shell awk '$$2 == "INIC_VERSION" { print $$3 }' proto.h).bin
$(BIN): fw.raw mkimg.py
	python3 mkimg.py $< $@ $(VERSION)
fw.raw: fw.elf
	$(CROSS)objcopy -O binary $< $@
# Recompile this single translation unit when the build flags change.
.PHONY: FORCE
FORCE:
fw.elf: start.S main.c proto.h fw.lds FORCE
	$(CROSS)gcc $(CFLAGS) -Wl,-T,fw.lds,--build-id=none -o $@ start.S main.c
clean:
	rm -f fw.elf fw.raw rt3352-radio-*.bin
