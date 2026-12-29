ARCH:=mipsel
SUBTARGET:=sf19a2890
BOARDNAME:=Siflower SF19A2890 based boards
FEATURES+=fpu low_mem small_flash source-only
CPU_TYPE:=24kc
CPU_SUBTYPE:=24kf

DEFAULT_PACKAGES += \
	kmod-sfa28-wifi \
	wpad-basic-mbedtls

KERNELNAME:=vmlinux

define Target/Description
	Build firmware images for Siflower SF19A2890 based boards.
endef
