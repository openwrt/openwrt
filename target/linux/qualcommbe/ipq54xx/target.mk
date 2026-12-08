SUBTARGET:=ipq54xx
BOARDNAME:=Qualcomm Atheros IPQ54xx
CPU_TYPE:=cortex-a55
DEFAULT_PACKAGES += -kmod-qcom-ppe

define Target/Description
	Build firmware images for Qualcomm Atheros IPQ54xx based boards.
endef
