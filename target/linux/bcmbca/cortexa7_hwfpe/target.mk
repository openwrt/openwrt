# SPDX-License-Identifier: GPL-2.0-only

BOARDNAME:=Cortex-A7, hard float (BCM6755)
CPU_TYPE:=cortex-a7
CPU_SUBTYPE:=neon-vfpv4
FEATURES+=fpu squashfs
KERNELNAME:=Image
DEFAULT_PACKAGES+=kmod-leds-gpio

define Target/Description
	Build firmware images for Broadcom BCA routers with BCM47622 family
	SoCs, such as the BCM6755, booted by CFE. All their Cortex-A7 cores
	have VFPv4 and NEON.
endef
