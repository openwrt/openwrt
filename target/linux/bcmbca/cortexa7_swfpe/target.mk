# SPDX-License-Identifier: GPL-2.0-only

BOARDNAME:=Cortex-A7, soft float (BCM6846)
CPU_TYPE:=cortex-a7
FEATURES+=ramdisk ubifs
DEFAULT_PACKAGES+=bcmbca-utils

define Target/Description
	Build firmware for Broadcom BCM6846 routers with CFE.
	The BCM6846 has an FPU in CPU0 only, so this subtarget uses soft float.
endef
