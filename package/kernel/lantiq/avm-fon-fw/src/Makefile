# SPDX-License-Identifier: GPL-2.0-or-later

PROG := avm_fon_fw_cutter
SRCS := avm_fon_fw_cutter.c LzmaDec.c

CFLAGS ?= -O2
CFLAGS += -Wall

all: $(PROG)

$(PROG): $(SRCS) LzmaDec.h 7zTypes.h Compiler.h Precomp.h
	$(CC) $(CFLAGS) $(LDFLAGS) $(SRCS) -o $@

clean:
	rm -f $(PROG)

.PHONY: all clean
