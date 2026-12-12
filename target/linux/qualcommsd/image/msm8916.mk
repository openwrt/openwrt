DTS_DIR := $(DTS_DIR)/qcom

define Device/msm8916-common
	SOC := msm8916
	ARTIFACTS := edl.tar.gz
	ARTIFACT/edl.tar.gz := edl-package
	DEVICE_PACKAGES := rmtfs uqmi kmod-wcn36xx wpad-basic-mbedtls usbgadget \
		kmod-usb-gadget-ncm kmod-usb-gadget-serial uboot-envtools
endef
