# SPDX-License-Identifier: GPL-2.0-or-later
#
# Copyright (C) 2026 Marco Mata
#
# Pre-kernel SMP & L2-cache bootstrap loader for Cisco Aironet AP3G2 (P1023).
# Prepended directly ahead of the OpenWrt simpleImage so ROMMON enters _start
# at LOADER_LOADADDR and jumps cleanly to WRAPPER_ENTRY (KERNEL_LOADADDR)
# without binary-patching the wrapper.

CC              := $(CROSS_COMPILE)gcc
LD              := $(CROSS_COMPILE)ld
OBJCOPY         := $(CROSS_COMPILE)objcopy

LOADER_LOADADDR ?= 0x02ffe000
WRAPPER_ENTRY   ?= 0x03000000
BOOTPG_PHYS     ?= 0x0ff00000

ASFLAGS         := -ffreestanding -fno-pic -Wa,-me500 \
		   -DBOOTPG_PHYS=$(BOOTPG_PHYS) \
		   -DWRAPPER_ENTRY=$(WRAPPER_ENTRY)

OUTDIR          := out

all: $(OUTDIR)/cisco-smp-loader.bin

$(OUTDIR):
	@mkdir -p $@

$(OUTDIR)/bootpg.o: bootpg.S | $(OUTDIR)
	$(CC) $(ASFLAGS) -c -o $@ $<

$(OUTDIR)/bootpg.elf: $(OUTDIR)/bootpg.o bootpg.lds
	$(LD) -static -T bootpg.lds -o $@ $<

$(OUTDIR)/bootpg.bin: $(OUTDIR)/bootpg.elf
	$(OBJCOPY) -O binary $< $@

$(OUTDIR)/shim.o: shim.S $(OUTDIR)/bootpg.bin | $(OUTDIR)
	$(CC) $(ASFLAGS) -Wa,-I$(OUTDIR) -c -o $@ $<

$(OUTDIR)/shim.elf: $(OUTDIR)/shim.o shim.lds
	$(LD) -static -T shim.lds -Ttext $(LOADER_LOADADDR) -o $@ $<

$(OUTDIR)/cisco-smp-loader.bin: $(OUTDIR)/shim.elf
	$(OBJCOPY) -O binary --pad-to=$(WRAPPER_ENTRY) $< $@

clean:
	rm -rf $(OUTDIR)

.PHONY: all clean
