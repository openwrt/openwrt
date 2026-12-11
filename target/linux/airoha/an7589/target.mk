ARCH:=aarch64
SUBTARGET:=an7589
BOARDNAME:=AN7589
CPU_TYPE:=cortex-a73
KERNELNAME:=Image dtbs
FEATURES+=pwm source-only

DEFAULT_PACKAGES += \
	kmod-leds-gpio kmod-gpio-button-hotplug uboot-envtools

define Target/Description
	Build firmware images for Airoha an7589 ARM based boards.
endef
