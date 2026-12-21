# SPDX-License-Identifier: GPL-2.0-only

define KernelPackage/drm-exynos
  SUBMENU:=$(VIDEO_MENU)
  TITLE:=Samsung Exynos DRM support
  DEPENDS:=@TARGET_exynos +kmod-drm-display-helper +kmod-drm-kms-helper
  KCONFIG:=CONFIG_DRM_EXYNOS \
	CONFIG_DRM_EXYNOS_MIXER=y \
	CONFIG_DRM_EXYNOS_HDMI=y \
	CONFIG_DRM_EXYNOS_FIMD=n \
	CONFIG_DRM_EXYNOS5433_DECON=n \
	CONFIG_DRM_EXYNOS7_DECON=n \
	CONFIG_DRM_EXYNOS_VIDI=n \
	CONFIG_DRM_EXYNOS_DPI=n \
	CONFIG_DRM_EXYNOS_DSI=n \
	CONFIG_DRM_EXYNOS_DP=n \
	CONFIG_DRM_EXYNOS_MIC=n \
	CONFIG_DRM_EXYNOS_G2D=n \
	CONFIG_DRM_EXYNOS_FIMC=n \
	CONFIG_DRM_EXYNOS_ROTATOR=n \
	CONFIG_DRM_EXYNOS_SCALER=n \
	CONFIG_DRM_EXYNOS_GSC=n
  FILES:=$(LINUX_DIR)/drivers/gpu/drm/exynos/exynosdrm.ko
  AUTOLOAD:=$(call AutoProbe,exynosdrm)
endef

define KernelPackage/drm-exynos/description
  Direct Rendering Manager (DRM) support for the HDMI output of
  Samsung Exynos4 SoCs
endef

$(eval $(call KernelPackage,drm-exynos))


define KernelPackage/sound-soc-odroid
  TITLE:=Hardkernel ODROID sound support
  KCONFIG:= \
	CONFIG_SND_SOC_SAMSUNG \
	CONFIG_SND_SAMSUNG_I2S \
	CONFIG_SND_SOC_ODROID \
	CONFIG_SND_SOC_MAX98090 \
	CONFIG_SND_SAMSUNG_PCM=n \
	CONFIG_SND_SAMSUNG_SPDIF=n \
	CONFIG_SND_SOC_SAMSUNG_SMDK_WM8994=n \
	CONFIG_SND_SOC_SAMSUNG_SMDK_SPDIF=n \
	CONFIG_SND_SOC_SMDK_WM8994_PCM=n \
	CONFIG_SND_SOC_SNOW=n \
	CONFIG_SND_SOC_ARNDALE=n \
	CONFIG_SND_SOC_SAMSUNG_TM2_WM5110=n \
	CONFIG_SND_SOC_SAMSUNG_ARIES_WM8994=n \
	CONFIG_SND_SOC_SAMSUNG_MIDAS_WM1811=n
  FILES:= \
	$(LINUX_DIR)/sound/soc/samsung/snd-soc-s3c-dma.ko \
	$(LINUX_DIR)/sound/soc/samsung/snd-soc-i2s.ko \
	$(LINUX_DIR)/sound/soc/samsung/snd-soc-idma.ko \
	$(LINUX_DIR)/sound/soc/samsung/snd-soc-odroid.ko \
	$(LINUX_DIR)/sound/soc/codecs/snd-soc-max98090.ko
  AUTOLOAD:=$(call AutoLoad,56,snd-soc-s3c-dma snd-soc-idma snd-soc-i2s snd-soc-max98090 snd-soc-odroid)
  DEPENDS:=@TARGET_exynos +kmod-sound-soc-core +kmod-sound-soc-hdmi-codec +kmod-drm-exynos
  $(call AddDepends/sound)
endef

define KernelPackage/sound-soc-odroid/description
  Support for the headphone output, the microphone and the HDMI audio
  of the Hardkernel ODROID-U2, ODROID-U3 and ODROID-X2
endef

$(eval $(call KernelPackage,sound-soc-odroid))
