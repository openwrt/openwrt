// SPDX-License-Identifier: GPL-2.0-only
# Kernel makefile for the RTL9303 TL-ST2008 chassis fan controller.
#
# Built unconditionally (obj-m) so it can be compiled as an out-of-tree OpenWrt
# package module via "make -C $(LINUX_DIR) M=... modules". For an in-tree build
# instead, switch to obj-$(CONFIG_RTL9303_FAN) and wire Kconfig accordingly.
rtl9303-fan-y := rtl9303_fan.o
obj-m += rtl9303-fan.o