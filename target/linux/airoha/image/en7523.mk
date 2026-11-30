#
# EN7523 Profile
#

define Device/airoha_en7523-evb
  $(Device/FitImage)
  DEVICE_VENDOR := Airoha
  DEVICE_MODEL := EN7523 Evaluation Board
  DEVICE_DTS := en7523-evb
endef
TARGET_DEVICES += airoha_en7523-evb

define Device/askey_rtf8225vw
  $(Device/Uboot-FitImage)
  DEVICE_VENDOR := Askey
  DEVICE_MODEL := RTF8225VW
  DEVICE_PACKAGES += hostapd-mbedtls wpa-supplicant-mbedtls \
                     kmod-mt7915e kmod-mt7915-firmware \
                     airoha-en7571-firmware airoha-en7523-kite-npu-firmware
endef
TARGET_DEVICES += askey_rtf8225vw
