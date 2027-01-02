# SPDX-License-Identifier: GPL-2.0-only
ARCH:=aarch64
SUBTARGET:=rtl933x
CPU_TYPE:=cortex-a53
BOARD:=realtek
BOARDNAME:=Realtek ARM RTL933X
FEATURES:=fpu ramdisk source-only

KERNELNAME:=Image

define Target/Description
	Build firmware images for Realtek RTL933x based boards.
endef
