include $(TOPDIR)/rules.mk

BOARD:=airoha
BOARDNAME:=Airoha
SUBTARGETS:=en7580 en7523 an7552 an7581 an7583
FEATURES:=dt dt-overlay squashfs nand ramdisk gpio

KERNEL_PATCHVER:=6.18

include $(INCLUDE_DIR)/target.mk
DEFAULT_PACKAGES += \
	kmod-leds-gpio kmod-gpio-button-hotplug nand-utils \
	xpon-agent

$(eval $(call BuildTarget))
