define Device/wallys_dr5424s
	$(call Device/FitImage)
	DEVICE_VENDOR := Wallys
	DEVICE_MODEL := DR5424S
	DEVICE_DTS := ipq5424-wallys-dr5424s
	DEVICE_DTS_CONFIG := config-rdp466
	SOC := ipq5424
	KERNEL_LOADADDR := 0x81000000
	KERNEL_INSTALL := 1
	IMAGE_SIZE := 92160k
	FILESYSTEMS/sysupgrade.bin := squashfs
	IMAGE/sysupgrade.bin += | check-size
	DEVICE_PACKAGES := kmod-ath12k ath12k-firmware-ipq5424 \
		ath12k-firmware-qcn9274 \
		ipq-wifi-wallys_dr5424s
endef
TARGET_DEVICES += wallys_dr5424s
