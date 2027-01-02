define KernelPackage/phy-sf19a2890-usb
  TITLE:=Siflower SF19A2890 USB 2.0 PHY Driver
  KCONFIG:=CONFIG_PHY_SF19A2890_USB
  DEPENDS:=@TARGET_siflower_sf19a2890
  SUBMENU:=$(USB_MENU)
  FILES:=$(LINUX_DIR)/drivers/phy/siflower/phy-sf19a2890-usb.ko
  AUTOLOAD:=$(call AutoLoad,45,phy-sf19a2890-usb,1)
endef

define KernelPackage/phy-sf19a2890-usb/description
  Support for Siflower SF19A2890 USB 2.0 PHY connected to the USB
  controller.
endef

$(eval $(call KernelPackage,phy-sf19a2890-usb))

define KernelPackage/phy-sf21-usb
  TITLE:=Siflower SF21 USB 2.0 PHY Driver
  KCONFIG:=CONFIG_PHY_SF21_USB
  DEPENDS:=@TARGET_siflower_sf21
  SUBMENU:=$(USB_MENU)
  FILES:=$(LINUX_DIR)/drivers/phy/siflower/phy-sf21-usb.ko
  AUTOLOAD:=$(call AutoLoad,45,phy-sf21-usb,1)
endef

define KernelPackage/phy-sf21-usb/description
  Support for Siflower SF21 USB 2.0 PHY connected to the USB
  controller.
endef

$(eval $(call KernelPackage,phy-sf21-usb))


define KernelPackage/crypto-hw-siflower
  TITLE:=Siflower SF21 hardware crypto engine
  DEPENDS:=@TARGET_siflower_sf21 \
	+kmod-crypto-aead +kmod-crypto-ctr +kmod-crypto-gcm +kmod-crypto-ccm \
	+kmod-crypto-hash +kmod-crypto-md5 +kmod-crypto-sha1 \
	+kmod-crypto-sha256 +kmod-crypto-sha512
  KCONFIG:= \
	CONFIG_CRYPTO_HW=y \
	CONFIG_CRYPTO_DEV_SIFLOWER
  FILES:=$(LINUX_DIR)/drivers/crypto/siflower/sf_crypto.ko
  AUTOLOAD:=$(call AutoProbe,sf_crypto)
  $(call AddDepends/crypto)
endef

define KernelPackage/crypto-hw-siflower/description
  Hardware crypto engine of the Siflower SF21A6826 and SF21H8898.
  It offloads AES-CTR, AES-GCM, AES-CCM decryption, MD5, SHA-1 and
  SHA-2.
endef

define KernelPackage/crypto-hw-siflower/config
  if PACKAGE_kmod-crypto-hw-siflower
	config KERNEL_CRYPTO_DEV_SIFLOWER_DEBUG
		bool "Tuning options for the crypto engine"
		help
		  Adds module parameters for experiments: sysbus_mode (also in
		  debugfs) for other DMA bus settings, some of which have been
		  seen to corrupt data without any error; ccm_encrypt and
		  gcm_window to send CCM encryption and GCM encryptions of 145
		  to 152 and decryptions of 161 to 168 bytes to the engine,
		  which fails now and then (CCM encryption has reset the board);
		  ccm_split=0 and tag_split=0 to run CCM encryption and
		  short-tag GCM/CCM decryption all in software instead of with
		  the engine's CTR; sw_overflow=1 to run AES requests in
		  software when the engine's queue is full, instead of failing
		  them; dump=0 to log a fault's descriptors at debug level;
		  replay=0 to fail the requests an engine reset catches instead
		  of sending them again; long_aes to send AES packets past the
		  length limits to the engine; rx_max and tx_max to set the
		  largest output and input buffers; sha1_chan and sha512_chan to
		  run SHA-1 or SHA-384/512 on another channel; aes_chans to
		  spread AES over several channels; ctr_pad=0 to stop padding
		  CTR input; sw_faster=0 to send requests that software does
		  faster to the engine too; wb_check for packets the engine runs
		  in the wrong mode; and a debugfs file to reset the engine.
		  If unsure, say N.
  endif
endef

$(eval $(call KernelPackage,crypto-hw-siflower))
