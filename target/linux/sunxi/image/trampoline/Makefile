# SPDX-License-Identifier: GPL-2.0-only

LOADER := $(O)/trampoline-loader.bin
OBJ := $(O)/trampoline.o

all: $(LOADER)

$(OBJ): trampoline.S
	$(TARGET_CROSS)gcc $(KERNEL_ADDR:%=-DKERNEL_ADDR=%) $(DTB_ADDR:%=-DDTB_ADDR=%) \
		-c -o $@ $<

$(LOADER): $(OBJ)
	$(TARGET_CROSS)objcopy -O binary -j .text $< $@

clean:
	rm -f $(OBJ) $(LOADER)
