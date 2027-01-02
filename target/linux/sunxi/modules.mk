# SPDX-License-Identifier: GPL-2.0-only
#
# Copyright (C) 2013-2016 OpenWrt.org

define KernelPackage/mfd-ac100
    SUBMENU:=$(OTHER_MENU)
    TITLE:=X-Powers AC100 MFD support
    DEPENDS:=@TARGET_sunxi
    KCONFIG:= \
	CONFIG_MFD_AC100
    FILES:=$(LINUX_DIR)/drivers/mfd/ac100.ko
    AUTOLOAD:=$(call AutoLoad,50,ac100)
endef

define KernelPackage/mfd-ac100/description
 Support for the X-Powers AC100 RTC/audio chip
endef

$(eval $(call KernelPackage,mfd-ac100))

define KernelPackage/rtc-ac100
    SUBMENU:=$(OTHER_MENU)
    TITLE:=X-Powers AC100 RTC support
    DEPENDS:=@TARGET_sunxi +kmod-mfd-ac100
    $(call AddDepends/rtc)
    KCONFIG:= \
	CONFIG_RTC_DRV_AC100 \
	CONFIG_RTC_CLASS=y
    FILES:=$(LINUX_DIR)/drivers/rtc/rtc-ac100.ko
    AUTOLOAD:=$(call AutoLoad,50,rtc-ac100)
endef

define KernelPackage/rtc-ac100/description
 Support for the X-Powers AC100 RTC
endef

$(eval $(call KernelPackage,rtc-ac100))

define KernelPackage/rtc-sunxi
    SUBMENU:=$(OTHER_MENU)
    TITLE:=Sunxi SoC built-in RTC support
    DEPENDS:=@(TARGET_sunxi&&RTC_SUPPORT)
    KCONFIG:= \
	CONFIG_RTC_DRV_SUNXI \
	CONFIG_RTC_CLASS=y
    FILES:=$(LINUX_DIR)/drivers/rtc/rtc-sunxi.ko
    AUTOLOAD:=$(call AutoLoad,50,rtc-sunxi)
endef

define KernelPackage/rtc-sunxi/description
 Support for the AllWinner sunXi SoC's onboard RTC
endef

$(eval $(call KernelPackage,rtc-sunxi))

define KernelPackage/sunxi-ir
    SUBMENU:=$(OTHER_MENU)
    TITLE:=Sunxi SoC built-in IR support
    DEPENDS:=@(TARGET_sunxi&&RTC_SUPPORT) +kmod-rc-core
    KCONFIG:= \
	CONFIG_MEDIA_SUPPORT=y \
	CONFIG_IR_SUNXI
    FILES:=$(LINUX_DIR)/drivers/media/rc/sunxi-cir.ko
    AUTOLOAD:=$(call AutoLoad,50,sunxi-cir)
endef

define KernelPackage/sunxi-ir/description
 Support for the AllWinner sunXi SoC's onboard IR
endef

$(eval $(call KernelPackage,sunxi-ir))

define KernelPackage/ata-sunxi
    TITLE:=AllWinner sunXi AHCI SATA support
    SUBMENU:=$(BLOCK_MENU)
    DEPENDS:=@TARGET_sunxi +kmod-ata-ahci-platform +kmod-scsi-core
    KCONFIG:=CONFIG_AHCI_SUNXI
    FILES:=$(LINUX_DIR)/drivers/ata/ahci_sunxi.ko
    AUTOLOAD:=$(call AutoLoad,41,ahci_sunxi,1)
endef

define KernelPackage/ata-sunxi/description
 SATA support for the AllWinner sunXi SoC's onboard AHCI SATA
endef

$(eval $(call KernelPackage,ata-sunxi))

define KernelPackage/sun4i-emac
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=AllWinner EMAC Ethernet support
  DEPENDS:=@TARGET_sunxi +kmod-of-mdio +kmod-libphy
  KCONFIG:=CONFIG_SUN4I_EMAC
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/allwinner/sun4i-emac.ko
  AUTOLOAD:=$(call AutoProbe,sun4i-emac)
endef

$(eval $(call KernelPackage,sun4i-emac))

define KernelPackage/phy-xpowers-acx00
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=X-Powers AC200/AC300 Ethernet PHY support
  DEPENDS:=@TARGET_sunxi_cortexa53 +kmod-libphy +kmod-phy-package
  KCONFIG:=CONFIG_XPOWERS_ACX00_PHY
  FILES:=$(LINUX_DIR)/drivers/net/phy/xpowers/xpowers-acx00.ko
  AUTOLOAD:=$(call AutoLoad,18,xpowers-acx00,1)
endef

define KernelPackage/phy-xpowers-acx00/description
  Fast Ethernet PHY of the X-Powers AC200 and AC300 companion chips,
  which are co-packaged with some Allwinner H6 and H616 SoCs.
endef

$(eval $(call KernelPackage,phy-xpowers-acx00))

define KernelPackage/pwm-sun8i
  SUBMENU:=$(OTHER_MENU)
  TITLE:=Allwinner H616 PWM support
  DEPENDS:=@TARGET_sunxi_cortexa53
  KCONFIG:=CONFIG_PWM_SUN8I
  FILES:=$(LINUX_DIR)/drivers/pwm/pwm-sun8i.ko
  AUTOLOAD:=$(call AutoProbe,pwm-sun8i,1)
endef

define KernelPackage/pwm-sun8i/description
  PWM controller of the Allwinner H616, whose channel bypass outputs
  also serve as clocks, for example for the co-packaged Ethernet PHY.
endef

$(eval $(call KernelPackage,pwm-sun8i))

define KernelPackage/tm16xx
  SUBMENU:=$(OTHER_MENU)
  TITLE:=TM16xx LED display controller core
  HIDDEN:=1
  DEPENDS:=@TARGET_sunxi +kmod-input-core +kmod-input-matrixkmap \
	+kmod-line-display
  KCONFIG:=CONFIG_TM16XX
  FILES:=$(LINUX_DIR)/drivers/auxdisplay/tm16xx.ko
  AUTOLOAD:=$(call AutoProbe,tm16xx)
endef

define KernelPackage/tm16xx/description
  Core of the drivers for the TM16xx-compatible LED matrix display
  controllers found in the front panels of TV boxes.
endef

$(eval $(call KernelPackage,tm16xx))

define KernelPackage/tm16xx-spi
  SUBMENU:=$(OTHER_MENU)
  TITLE:=TM16xx SPI LED display controller support
  DEPENDS:=@TARGET_sunxi +kmod-tm16xx
  KCONFIG:=CONFIG_TM16XX_SPI
  FILES:=$(LINUX_DIR)/drivers/auxdisplay/tm16xx_spi.ko
  AUTOLOAD:=$(call AutoProbe,tm16xx_spi)
endef

define KernelPackage/tm16xx-spi/description
  TM1618, TM1620, TM1628, TM1638, FD620, FD628, AiP1618, AiP1628 and
  PT6964 LED display controllers on a 3-wire SPI bus.
endef

$(eval $(call KernelPackage,tm16xx-spi))

define KernelPackage/tm16xx-i2c
  SUBMENU:=$(OTHER_MENU)
  TITLE:=TM16xx I2C LED display controller support
  DEPENDS:=@TARGET_sunxi +kmod-i2c-core +kmod-tm16xx
  KCONFIG:=CONFIG_TM16XX_I2C
  FILES:=$(LINUX_DIR)/drivers/auxdisplay/tm16xx_i2c.ko
  AUTOLOAD:=$(call AutoProbe,tm16xx_i2c)
endef

define KernelPackage/tm16xx-i2c/description
  TM1650, FD650, FD655, FD6551, AiP650 and HBS658 LED display
  controllers on a 2-wire I2C bus.
endef

$(eval $(call KernelPackage,tm16xx-i2c))

define KernelPackage/sound-soc-sunxi
  TITLE:=AllWinner built-in SoC sound support
  KCONFIG:=CONFIG_SND_SUN4I_CODEC
  FILES:=$(LINUX_DIR)/sound/soc/sunxi/sun4i-codec.ko
  AUTOLOAD:=$(call AutoLoad,65,sun4i-codec)
  DEPENDS:=@TARGET_sunxi +kmod-sound-soc-core
  $(call AddDepends/sound)
endef

define KernelPackage/sound-soc-sunxi/description
  Kernel support for AllWinner built-in SoC audio
endef

$(eval $(call KernelPackage,sound-soc-sunxi))

define KernelPackage/sound-soc-sunxi-spdif
  TITLE:=Allwinner A10 SPDIF Support
  KCONFIG:=CONFIG_SND_SUN4I_SPDIF
  FILES:=$(LINUX_DIR)/sound/soc/sunxi/sun4i-spdif.ko
  AUTOLOAD:=$(call AutoLoad,65,sun4i-spdif)
  DEPENDS:=@TARGET_sunxi +kmod-sound-soc-spdif
  $(call AddDepends/sound)
endef

define KernelPackage/sound-soc-sunxi-spdif/description
  Kernel support for Allwinner A10 SPDIF Support
endef

$(eval $(call KernelPackage,sound-soc-sunxi-spdif))

define KernelPackage/sound-soc-sunxi-ahub
  TITLE:=Allwinner H616 Audio Hub support
  KCONFIG:=CONFIG_SND_SUN50I_H616_AHUB
  FILES:=$(LINUX_DIR)/sound/soc/sunxi/sun50i-h616-ahub.ko
  AUTOLOAD:=$(call AutoProbe,sun50i-h616-ahub)
  DEPENDS:=@TARGET_sunxi_cortexa53 +kmod-sound-soc-core
  $(call AddDepends/sound)
endef

define KernelPackage/sound-soc-sunxi-ahub/description
  Audio Hub of the Allwinner H616, which provides the I2S interfaces
  and the audio link to the HDMI transmitter.
endef

$(eval $(call KernelPackage,sound-soc-sunxi-ahub))

define KernelPackage/phy-sun6i-mipi-dphy
  SUBMENU:=$(VIDEO_MENU)
  TITLE:=Allwinner MIPI D-PHY support
  DEPENDS:=@TARGET_sunxi +kmod-phy-mipi-dphy
  KCONFIG:=CONFIG_PHY_SUN6I_MIPI_DPHY
  FILES:=$(LINUX_DIR)/drivers/phy/allwinner/phy-sun6i-mipi-dphy.ko
  AUTOLOAD:=$(call AutoProbe,phy-sun6i-mipi-dphy,1)
endef

define KernelPackage/phy-sun6i-mipi-dphy/description
  MIPI D-PHY of the Allwinner A31 and later SoCs, which serves the MIPI
  DSI transmitter and the MIPI CSI-2 receiver.
endef

$(eval $(call KernelPackage,phy-sun6i-mipi-dphy))

define KernelPackage/sound-soc-sunxi-i2s
  TITLE:=Allwinner I2S support
  KCONFIG:=CONFIG_SND_SUN4I_I2S
  FILES:=$(LINUX_DIR)/sound/soc/sunxi/sun4i-i2s.ko
  AUTOLOAD:=$(call AutoProbe,sun4i-i2s)
  DEPENDS:=@TARGET_sunxi +kmod-sound-soc-core
  $(call AddDepends/sound)
endef

define KernelPackage/sound-soc-sunxi-i2s/description
  Kernel support for the I2S and PCM controllers of Allwinner SoCs
endef

$(eval $(call KernelPackage,sound-soc-sunxi-i2s))

define KernelPackage/drm-sun4i
  SUBMENU:=$(VIDEO_MENU)
  TITLE:=Allwinner display engine DRM support
  DEPENDS:=@TARGET_sunxi video-support +kmod-drm-kms-helper \
	+kmod-drm-dma-helper \
	+PACKAGE_kmod-drm-sun8i-mixer:kmod-drm-sun8i-tcon-top
  KCONFIG:=CONFIG_DRM_SUN4I
  FILES:= \
	$(LINUX_DIR)/drivers/gpu/drm/sun4i/sun4i-drm.ko \
	$(LINUX_DIR)/drivers/gpu/drm/sun4i/sun4i-tcon.ko \
	$(LINUX_DIR)/drivers/gpu/drm/sun4i/sun4i_tv.ko \
	$(LINUX_DIR)/drivers/gpu/drm/sun4i/sun6i_drc.ko \
	$(if $(CONFIG_DRM_SUN4I_BACKEND),$(LINUX_DIR)/drivers/gpu/drm/sun4i/sun4i-frontend.ko)
  AUTOLOAD:=$(call AutoProbe,sun4i-drm sun4i-tcon sun4i_tv sun6i_drc \
	$(if $(CONFIG_DRM_SUN4I_BACKEND),sun4i-frontend),1)
endef

define KernelPackage/drm-sun4i/description
  Direct Rendering Manager (DRM) support for the display engine of
  Allwinner SoCs with its TCON timing controllers, the TV encoder and
  the dynamic range controller, and the Display Engine 1.0 frontend
  where the backend is built.
endef

$(eval $(call KernelPackage,drm-sun4i))

define KernelPackage/drm-sun4i-backend
  SUBMENU:=$(VIDEO_MENU)
  TITLE:=Allwinner Display Engine 1.0 backend support
  DEPENDS:=@TARGET_sunxi @arm +kmod-drm-sun4i
  KCONFIG:=CONFIG_DRM_SUN4I_BACKEND
  FILES:=$(LINUX_DIR)/drivers/gpu/drm/sun4i/sun4i-backend.ko
  AUTOLOAD:=$(call AutoProbe,sun4i-backend,1)
endef

define KernelPackage/drm-sun4i-backend/description
  Backend of the original Allwinner Display Engine, which blends the
  layers and feeds a TCON on the A10, A13, A20, A23, A31 and A33. The
  frontend, which scales them, is built along with the display engine
  core.
endef

$(eval $(call KernelPackage,drm-sun4i-backend))

define KernelPackage/drm-sun4i-hdmi
  SUBMENU:=$(VIDEO_MENU)
  TITLE:=Allwinner A10/A20/A31 HDMI support
  DEPENDS:=@TARGET_sunxi @arm +kmod-drm-sun4i +kmod-drm-display-helper
  KCONFIG:= \
	CONFIG_DRM_SUN4I_HDMI \
	CONFIG_DRM_SUN4I_HDMI_CEC=n
  FILES:=$(LINUX_DIR)/drivers/gpu/drm/sun4i/sun4i-drm-hdmi.ko
  AUTOLOAD:=$(call AutoProbe,sun4i-drm-hdmi,1)
endef

define KernelPackage/drm-sun4i-hdmi/description
  HDMI controller of the Allwinner A10, A10s, A20 and A31.
endef

$(eval $(call KernelPackage,drm-sun4i-hdmi))

define KernelPackage/drm-sun6i-dsi
  SUBMENU:=$(VIDEO_MENU)
  TITLE:=Allwinner MIPI DSI support
  DEPENDS:=@TARGET_sunxi +kmod-drm-sun4i +kmod-phy-sun6i-mipi-dphy \
	+kmod-drm-mipi-dsi +kmod-lib-crc-ccitt
  KCONFIG:=CONFIG_DRM_SUN6I_DSI
  FILES:=$(LINUX_DIR)/drivers/gpu/drm/sun4i/sun6i_mipi_dsi.ko
  AUTOLOAD:=$(call AutoProbe,sun6i_mipi_dsi,1)
endef

define KernelPackage/drm-sun6i-dsi/description
  MIPI DSI transmitter of the Allwinner A31, A64 and A100.
endef

$(eval $(call KernelPackage,drm-sun6i-dsi))

define KernelPackage/drm-sun8i-tcon-top
  SUBMENU:=$(VIDEO_MENU)
  TITLE:=Allwinner TCON TOP support
  HIDDEN:=1
  DEPENDS:=@TARGET_sunxi
  KCONFIG:=CONFIG_DRM_SUN8I_TCON_TOP
  FILES:=$(LINUX_DIR)/drivers/gpu/drm/sun4i/sun8i_tcon_top.ko
  AUTOLOAD:=$(call AutoProbe,sun8i_tcon_top,1)
endef

define KernelPackage/drm-sun8i-tcon-top/description
  Allwinner TCON TOP, which routes the mixers, TCONs and HDMI of the
  R40, H6 and H616 display pipelines.
endef

$(eval $(call KernelPackage,drm-sun8i-tcon-top))

define KernelPackage/drm-sun8i-mixer
  SUBMENU:=$(VIDEO_MENU)
  TITLE:=Allwinner Display Engine 2.0 and 3.x mixer support
  DEPENDS:=@TARGET_sunxi +kmod-drm-sun4i +kmod-drm-sun8i-tcon-top
  KCONFIG:=CONFIG_DRM_SUN8I_MIXER
  FILES:=$(LINUX_DIR)/drivers/gpu/drm/sun4i/sun8i-mixer.ko
  AUTOLOAD:=$(call AutoProbe,sun8i-mixer,1)
endef

define KernelPackage/drm-sun8i-mixer/description
  Mixer and planes of the Allwinner Display Engine 2.0, 3.0, 3.3 and
  3.52, which blend the layers and feed a TCON.
endef

$(eval $(call KernelPackage,drm-sun8i-mixer))

define KernelPackage/drm-sun8i-dw-hdmi
  SUBMENU:=$(VIDEO_MENU)
  TITLE:=Allwinner DesignWare HDMI support
  DEPENDS:=@TARGET_sunxi +kmod-drm-sun4i +kmod-drm-dw-hdmi \
	+PACKAGE_kmod-drm-sun8i-mixer:kmod-drm-sun8i-tcon-top
  KCONFIG:=CONFIG_DRM_SUN8I_DW_HDMI
  FILES:=$(LINUX_DIR)/drivers/gpu/drm/sun4i/sun8i-drm-hdmi.ko
  AUTOLOAD:=$(call AutoProbe,sun8i-drm-hdmi,1)
endef

define KernelPackage/drm-sun8i-dw-hdmi/description
  Allwinner glue and HDMI PHY drivers for the Synopsys DesignWare HDMI
  transmitter of SoCs with a Display Engine 2.0 or later.
endef

$(eval $(call KernelPackage,drm-sun8i-dw-hdmi))

define KernelPackage/video-sunxi-cedrus
  TITLE:=Allwinner Cedrus video decoder support
  DEPENDS:=@TARGET_sunxi +kmod-video-mem2mem +kmod-video-dma-contig \
	+kmod-video-v4l2-vp9
  KCONFIG:= \
	CONFIG_STAGING_MEDIA=y \
	CONFIG_MEDIA_CONTROLLER_REQUEST_API=y \
	CONFIG_VIDEO_SUNXI=y \
	CONFIG_VIDEO_SUNXI_CEDRUS
  FILES:=$(LINUX_DIR)/drivers/staging/media/sunxi/cedrus/sunxi-cedrus.ko
  AUTOLOAD:=$(call AutoProbe,sunxi-cedrus)
  $(call AddDepends/video)
endef

define KernelPackage/video-sunxi-cedrus/description
  Stateless V4L2 decoder driver for the Allwinner video engine, which
  decodes MPEG-2, H.264, HEVC, VP8 and VP9 depending on the SoC.
endef

$(eval $(call KernelPackage,video-sunxi-cedrus))
