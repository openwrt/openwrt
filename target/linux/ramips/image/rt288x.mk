#
# RT288X Profiles
#

DEFAULT_SOC := rt2880

define Device/belkin_f5d8235-v1
  IMAGE_SIZE := 7872k
  DEVICE_VENDOR := Belkin
  DEVICE_MODEL := F5D8235
  DEVICE_VARIANT := V1
  DEVICE_PACKAGES := kmod-switch-rtl8366s kmod-usb-ohci kmod-usb-ohci-pci \
	kmod-usb2 kmod-usb2-pci kmod-usb-ledtrig-usbport
  SUPPORTED_DEVICES += f5d8235-v1
endef
TARGET_DEVICES += belkin_f5d8235-v1
