DTS_DIR := $(DTS_DIR)/qcom

define Device/msm8916-common
	SOC := msm8916
	ARTIFACTS := edl.tar.gz
	ARTIFACT/edl.tar.gz := edl-package
	DEVICE_PACKAGES := rmtfs uqmi kmod-wcn36xx wpad-basic-mbedtls usbgadget \
		kmod-usb-gadget-ncm kmod-usb-gadget-serial uboot-envtools
endef

define Device/yiming_uz801-v3
	$(call Device/msm8916-common)
	DEVICE_VENDOR := Yiming
	DEVICE_MODEL := UZ801
	DEVICE_VARIANT := v3
	DEVICE_DTS := msm8916-yiming-uz801v3-openwrt
	EDL_GPT := yiming_uz801-v3.gpt
	EDL_DISK_SECTORS := 7634944
	# With the stock sbl1 the SoC resets when the modem starts
	EDL_SBL1 := msm8916-sbl1.mbn
endef
TARGET_DEVICES += yiming_uz801-v3

define Device/zhiboxin_zbx002
	$(call Device/msm8916-common)
	DEVICE_VENDOR := Zhiboxin
	DEVICE_MODEL := ZBX002
	DEVICE_DTS := msm8916-zhiboxin-zbx002
	DEVICE_PACKAGES += kmod-btqcomsmd
	EDL_GPT := zhiboxin_zbx002.gpt
	EDL_DISK_SECTORS := 7634944
endef
TARGET_DEVICES += zhiboxin_zbx002
