# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

ARCH:=arm
BOARD:=bcmbca
BOARDNAME:=Broadcom Broadband Carrier Access
FEATURES:=gpio nand
CPU_TYPE:=cortex-a7
SUBTARGETS:=cortexa7_hwfpe cortexa7_swfpe

KERNEL_PATCHVER:=6.18
KERNELNAME:=zImage dtbs

define Target/Description
	Build firmware images for Broadcom BCA (Broadband Carrier Access)
	ARM SoC based routers booted by CFE. The subtargets follow the CPU
	cores of the SoCs and whether all of these cores have an FPU.
endef

include $(INCLUDE_DIR)/target.mk
include $(TOPDIR)/target/linux/bcmbca/kernel.mk

DEFAULT_PACKAGES += kmod-gpio-button-hotplug ubi-utils

$(eval $(call BuildTarget))
