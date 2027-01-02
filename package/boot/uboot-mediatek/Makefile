include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_VERSION:=2026.07
PKG_RELEASE:=7
PKG_HASH:=78e8bfc382fe388f9b55aa1daf8c563522a037779b5d4c349d1415e381f1243e
PKG_BUILD_DEPENDS:=!(TARGET_ramips||TARGET_mediatek_mt7623):arm-trusted-firmware-tools/host
PKG_PARALLEL_VARIANTS:=1
# Boards that drive the MT7987 built-in 2.5G PHY link its firmware into U-Boot,
# so the blobs linux-firmware stages have to exist before this package builds.
PKG_BUILD_DEPENDS+= PACKAGE_mt7987-2p5g-phy-firmware:linux-firmware
# The VX830v second-stage U-Boot carries the EN8811H firmware
PKG_BUILD_DEPENDS+= PACKAGE_u-boot-mt7986_tplink_vx830v:linux-firmware

ifdef CONFIG_TARGET_ramips
UBOOT_USE_INTREE_DTC:=1
endif

include $(INCLUDE_DIR)/u-boot.mk
include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/host-build.mk

MT7621_LOWLEVEL_PRELOADER_URL:=https://raw.githubusercontent.com/mtk-openwrt/mt7621-lowlevel-preloader/a03b07c60bf1ba4add9b671d32caa102fe948180/

define Download/mt7621-stage-sram
  FILE:=mt7621_stage_sram.bin
  URL:=$(MT7621_LOWLEVEL_PRELOADER_URL)
  HASH:=1dda68aa089f0ff262e01539b990dea478952e9fb68bcc0a8cd6f76f0135c62e
endef

define Download/mt7621-stage-sram-noprint
  FILE:=mt7621_stage_sram_noprint.bin
  URL:=$(MT7621_LOWLEVEL_PRELOADER_URL)
  HASH:=8ee419275144fc298e9444d413d98e965a55d283152a74ea6a1f8de79eb516b6
endef

ifdef CONFIG_TARGET_ramips_mt7621
ifdef CONFIG_DEBUG
$(eval $(call Download,mt7621-stage-sram))
else
$(eval $(call Download,mt7621-stage-sram-noprint))
endif
endif

define U-Boot/Default
  BUILD_TARGET:=mediatek
  UBOOT_IMAGE:=u-boot-mtk.bin
  HIDDEN:=1
endef

define U-Boot/mt7620_rfb
  NAME:=MT7620 Reference Board
  UBOOT_CONFIG:=mt7620_rfb
  BUILD_DEVICES:=ralink_mt7620a-evb
  BUILD_TARGET:=ramips
  BUILD_SUBTARGET:=mt7620
  UBOOT_IMAGE:=u-boot-with-spl.bin
endef

define U-Boot/mt7620_mt7530_rfb
  NAME:=MT7620+MT7530 Reference Board
  UBOOT_CONFIG:=mt7620_mt7530_rfb
  BUILD_DEVICES:=ralink_mt7620a-mt7530-evb
  BUILD_TARGET:=ramips
  BUILD_SUBTARGET:=mt7620
  UBOOT_IMAGE:=u-boot-with-spl.bin
endef

define U-Boot/mt7621_rfb
  NAME:=MT7621 Reference Board
  UBOOT_CONFIG:=mt7621_rfb
  BUILD_DEVICES:=mediatek_mt7621-eval-board
  BUILD_TARGET:=ramips
  BUILD_SUBTARGET:=mt7621
  UBOOT_IMAGE:=u-boot-mt7621.bin
endef

define U-Boot/mt7621_nand_rfb
  NAME:=MT7621 Reference Board (NAND)
  UBOOT_CONFIG:=mt7621_nand_rfb
  BUILD_DEVICES:=mediatek_mt7621-eval-board
  BUILD_TARGET:=ramips
  BUILD_SUBTARGET:=mt7621
  UBOOT_IMAGE:=u-boot-mt7621.bin
endef

define U-Boot/mt7621_zbtlink_zbt-wg3526-16m
  NAME:=Zbtlink ZBT-WG3526-16m
  UBOOT_CONFIG:=mt7621_zbtlink_zbt-wg3526-16m
  BUILD_DEVICES:=zbtlink_zbt-wg3526-16m
  BUILD_TARGET:=ramips
  BUILD_SUBTARGET:=mt7621
  UBOOT_IMAGE:=u-boot-mt7621.bin
endef

define U-Boot/mt7622_rfb1
  NAME:=MT7622 Reference Board 1
  UBOOT_CONFIG:=mt7622_rfb
  BUILD_DEVICES:=mediatek_mt7622-rfb1 mediatek_mt7622-rfb1-ubi
  BUILD_SUBTARGET:=mt7622
endef

define U-Boot/mt7622_linksys_e8450
  NAME:=Linksys E8450
  UBOOT_CONFIG:=mt7622_linksys_e8450
  BUILD_DEVICES:=linksys_e8450-ubi
  BUILD_SUBTARGET:=mt7622
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=snand-ubi
  BL2_DDRBLOB:=1
  DEPENDS:=+trusted-firmware-a-mt7622-snand-ubi-1ddr
endef

define U-Boot/mt7622_bananapi_bpi-r64-emmc
  NAME:=BananaPi R64 (eMMC)
  UBOOT_CONFIG:=mt7622_bananapi_bpi-r64-emmc
  BUILD_DEVICES:=bananapi_bpi-r64
  BUILD_SUBTARGET:=mt7622
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_DDRBLOB:=2
  DEPENDS:=+trusted-firmware-a-mt7622-emmc-2ddr
endef

define U-Boot/mt7622_bananapi_bpi-r64-sdmmc
  NAME:=BananaPi R64 (SDMMC)
  UBOOT_CONFIG:=mt7622_bananapi_bpi-r64-sdmmc
  BUILD_DEVICES:=bananapi_bpi-r64
  BUILD_SUBTARGET:=mt7622
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=sdmmc
  BL2_DDRBLOB:=2
  DEPENDS:=+trusted-firmware-a-mt7622-sdmmc-2ddr
endef

define U-Boot/mt7622_bananapi_bpi-r64-snand
  NAME:=BananaPi R64 (SNAND)
  UBOOT_CONFIG:=mt7622_bananapi_bpi-r64-snand
  BUILD_DEVICES:=bananapi_bpi-r64
  BUILD_SUBTARGET:=mt7622
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=snand-ubi
  BL2_DDRBLOB:=2
  DEPENDS:=+trusted-firmware-a-mt7622-snand-ubi-2ddr
endef

define U-Boot/mt7622_ubnt_unifi-6-lr-v1
  NAME:=Ubiquiti UniFi 6 LR
  UBOOT_CONFIG:=mt7622_ubnt_unifi-6-lr-v1
  BUILD_DEVICES:=ubnt_unifi-6-lr-v1-ubootmod
  BUILD_SUBTARGET:=mt7622
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=nor
  BL2_DDRBLOB:=2
  DEPENDS:=+trusted-firmware-a-mt7622-nor-2ddr
  FIP_COMPRESS:=1
endef

define U-Boot/mt7622_ubnt_unifi-6-lr-v2
  NAME:=Ubiquiti UniFi 6 LR v2
  UBOOT_CONFIG:=mt7622_ubnt_unifi-6-lr-v2
  BUILD_DEVICES:=ubnt_unifi-6-lr-v2-ubootmod
  BUILD_SUBTARGET:=mt7622
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=nor
  BL2_DDRBLOB:=2
  DEPENDS:=+trusted-firmware-a-mt7622-nor-2ddr
  FIP_COMPRESS:=1
endef

define U-Boot/mt7622_ubnt_unifi-6-lr-v3
  NAME:=Ubiquiti UniFi 6 LR v3
  UBOOT_CONFIG:=mt7622_ubnt_unifi-6-lr-v3
  BUILD_DEVICES:=ubnt_unifi-6-lr-v3-ubootmod
  BUILD_SUBTARGET:=mt7622
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=nor
  BL2_DDRBLOB:=2
  DEPENDS:=+trusted-firmware-a-mt7622-nor-2ddr
  FIP_COMPRESS:=1
endef

define U-Boot/mt7622_xiaomi_redmi-router-ax6s-ubi-loader
  NAME:=Xiaomi Redmi Router AX6S (as UBI loader)
  UBOOT_CONFIG:=mt7622_xiaomi_redmi-router-ax6s-ubi-loader
  BUILD_DEVICES:=xiaomi_redmi-router-ax6s
  BUILD_SUBTARGET:=mt7622
  UBOOT_IMAGE:=u-boot.bin
endef

define U-Boot/mt7623a_unielec_u7623
  NAME:=UniElec U7623 (mt7623)
  BUILD_DEVICES:=unielec_u7623-02
  BUILD_SUBTARGET:=mt7623
  UBOOT_CONFIG:=mt7623a_unielec_u7623_02
endef

define U-Boot/mt7623n_bpir2
  NAME:=Banana Pi R2 (mt7623)
  BUILD_DEVICES:=bananapi_bpi-r2
  BUILD_SUBTARGET:=mt7623
  UBOOT_IMAGE:=u-boot.bin
  UBOOT_CONFIG:=mt7623n_bpir2
endef

define U-Boot/mt7628_rfb
  NAME:=MT7628 Reference Board
  BUILD_DEVICES:=mediatek_mt7628an-eval-board
  BUILD_TARGET:=ramips
  BUILD_SUBTARGET:=mt76x8
  UBOOT_CONFIG:=mt7628_rfb
  UBOOT_IMAGE:=u-boot-with-spl.bin
endef

define U-Boot/mt7628_ravpower_rp-wd009
  NAME:=RAVPower RP-WD009
  BUILD_TARGET:=ramips
  BUILD_DEVICES:=ravpower_rp-wd009
  BUILD_SUBTARGET:=mt76x8
  UBOOT_CONFIG:=ravpower-rp-wd009-ram
  UBOOT_IMAGE:=u-boot.bin
endef

define U-Boot/mt7629_rfb
  NAME:=MT7629 Reference Board
  BUILD_SUBTARGET:=mt7629
  BUILD_DEVICES:=mediatek_mt7629-rfb
  UBOOT_CONFIG:=mt7629_rfb
endef

define U-Boot/mt7981_abt_asr3000
  NAME:=ABT ASR3000
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=abt_asr3000
  UBOOT_CONFIG:=mt7981_abt_asr3000
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_bazis-ax3000wm
  NAME:=BAZIS AX3000WM
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bazis_ax3000wm
  UBOOT_CONFIG:=mt7981_bazis_ax3000wm
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_cmcc_a10
  NAME:=CMCC A10
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cmcc_a10-ubootmod
  UBOOT_CONFIG:=mt7981_cmcc_a10
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_cmcc_rax3000m-emmc-ddr3
  NAME:=CMCC RAX3000M
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cmcc_rax3000m
  UBOOT_CONFIG:=mt7981_cmcc_rax3000m-emmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-emmc-ddr3-1866
endef

define U-Boot/mt7981_cmcc_rax3000m-emmc-ddr4
  NAME:=CMCC RAX3000M
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cmcc_rax3000m
  UBOOT_CONFIG:=mt7981_cmcc_rax3000m-emmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7981-emmc-ddr4
endef

define U-Boot/mt7981_cmcc_rax3000m-nand-ddr3
  NAME:=CMCC RAX3000M
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cmcc_rax3000m
  UBOOT_CONFIG:=mt7981_cmcc_rax3000m-nand
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3-1866
endef

define U-Boot/mt7981_cmcc_rax3000m-nand-ddr4
  NAME:=CMCC RAX3000M
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cmcc_rax3000m
  UBOOT_CONFIG:=mt7981_cmcc_rax3000m-nand
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr4
endef

define U-Boot/mt7981_cmcc_rax3000m-ubi-ddr3
  NAME:=CMCC RAX3000M (DDR3, UBI)
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cmcc_rax3000m
  UBOOT_CONFIG:=mt7981_cmcc_rax3000m-ubi
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ubi-ddr3-1866
endef

define U-Boot/mt7981_cmcc_rax3000m-ubi-ddr4
  NAME:=CMCC RAX3000M (DDR4, UBI)
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cmcc_rax3000m
  UBOOT_CONFIG:=mt7981_cmcc_rax3000m-ubi
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ubi-ddr4
endef

define U-Boot/mt7981_comfast_cf-wa933-ubi
  NAME:=COMFAST CF-WA933 (UBI)
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=comfast_cf-wa933-ubi
  UBOOT_CONFIG:=mt7981_comfast_cf-wa933-ubi
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ubi-ddr3-1866
endef

define U-Boot/mt7981_comfast_cf-wr632ax
  NAME:=COMFAST CF-WR632AX
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=comfast_cf-wr632ax-ubootmod
  UBOOT_CONFIG:=mt7981_comfast_cf-wr632ax
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3-1866
endef

define U-Boot/mt7981_comfast_cf-wr632ax-ubi
  NAME:=COMFAST CF-WR632AX (UBI)
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=comfast_cf-wr632ax-ubi
  UBOOT_CONFIG:=mt7981_comfast_cf-wr632ax-ubi
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ubi-ddr3-1866
endef

define U-Boot/mt7981_creatlentem_clt-r30b1-ubi
  NAME:=CreatLentem CLT-R30B1 (UBI)
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=creatlentem_clt-r30b1-ubi
  UBOOT_CONFIG:=mt7981_creatlentem_clt-r30b1-ubi
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ubi-ddr3-1866
endef

define U-Boot/mt7981_cudy_m3000-v1
  NAME:=Cudy M3000 v1/v2
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cudy_m3000-v1-ubootmod
  UBOOT_CONFIG:=mt7981_cudy_m3000-v1
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=cudy
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-cudy-ddr3
endef

define U-Boot/mt7981_cudy_m3000-v2-yt8821
  NAME:=Cudy M3000 v2 with Motorcomm YT8821
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cudy_m3000-v2-yt8821-ubootmod
  UBOOT_CONFIG:=mt7981_cudy_m3000-v2-yt8821
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=cudy
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-cudy-ddr3
endef

define U-Boot/mt7981_cudy_tr3000-v1
  NAME:=Cudy TR3000 v1
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cudy_tr3000-v1-ubootmod
  UBOOT_CONFIG:=mt7981_cudy_tr3000-v1
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=cudy-ddr3
  BL2_SOC:=mt7981
  DEPENDS:=+trusted-firmware-a-mt7981-cudy-ddr3
endef

define U-Boot/mt7981_cudy_wbr3000uax-v1
  NAME:=Cudy WBR3000UAX v1
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cudy_wbr3000uax-v1-ubootmod
  UBOOT_CONFIG:=mt7981_cudy_wbr3000uax-v1
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=cudy-ddr3
  BL2_SOC:=mt7981
  DEPENDS:=+trusted-firmware-a-mt7981-cudy-ddr3
endef

define U-Boot/mt7981_cudy_wr3000e-v1
  NAME:=Cudy WR3000E v1
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cudy_wr3000e-v1-ubootmod
  UBOOT_CONFIG:=mt7981_cudy_wr3000e-v1
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=cudy
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-cudy-ddr3
endef

define U-Boot/mt7981_cudy_wr3000s-v1
  NAME:=Cudy WR3000S v1
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cudy_wr3000s-v1-ubootmod
  UBOOT_CONFIG:=mt7981_cudy_wr3000s-v1
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=cudy
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-cudy-ddr3
endef

define U-Boot/mt7981_cudy_wr3000h-v1
  NAME:=Cudy WR3000H v1
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cudy_wr3000h-v1-ubootmod
  UBOOT_CONFIG:=mt7981_cudy_wr3000h-v1
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=cudy
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-cudy-ddr3
endef

define U-Boot/mt7981_cudy_wr3000p-v1
  NAME:=Cudy WR3000P v1
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=cudy_wr3000p-v1-ubootmod
  UBOOT_CONFIG:=mt7981_cudy_wr3000p-v1
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=cudy
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7981-cudy-ddr4
endef

define U-Boot/mt7981_gatonetworks_gdsp
  NAME:=GatoNetworks GDSP
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=gatonetworks_gdsp
  UBOOT_CONFIG:=mt7981_gatonetworks_gdsp
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=nor
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-nor-ddr3
  FIP_COMPRESS:=1
endef

define U-Boot/mt7981_glinet_gl-mt2500
  NAME:=GL.iNet GL-MT2500
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=glinet_gl-mt2500
  UBOOT_CONFIG:=mt7981_glinet_gl-mt2500
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7981-emmc-ddr4
endef

define U-Boot/mt7981_glinet_gl-x3000
  NAME:=GL.iNet GL-X3000
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=glinet_gl-x3000
  UBOOT_CONFIG:=mt7981_glinet_gl-x3000
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7981-emmc-ddr4
endef

define U-Boot/mt7981_glinet_gl-xe3000
  NAME:=GL.iNet GL-XE3000
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=glinet_gl-xe3000
  UBOOT_CONFIG:=mt7981_glinet_gl-x3000
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7981-emmc-ddr4
endef

define U-Boot/mt7981_globitel_bt-r320
  NAME:=Globitel BT-R320
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=globitel_bt-r320
  UBOOT_CONFIG:=mt7981_globitel_bt-r320
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7981-emmc-ddr4
endef

define U-Boot/mt7981_h3c_magic-nx30-pro
  NAME:=H3C Magic NX30 Pro
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=h3c_magic-nx30-pro
  UBOOT_CONFIG:=mt7981_h3c_magic-nx30-pro
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_imou_hx21
  NAME:=Imou HX21
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=imou_hx21
  UBOOT_CONFIG:=mt7981_imou_hx21
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_jcg_q30-pro
  NAME:=JCG Q30 PRO
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=jcg_q30-pro
  UBOOT_CONFIG:=mt7981_jcg_q30-pro
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_keenetic_kn-1012
  NAME:=Keenetic KN-1012 (chainload)
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=keenetic_kn-1012 netcraze_nc-1012
  DEFAULT:=y if (TARGET_mediatek_filogic_Default || IB \
	|| TARGET_mediatek_filogic_DEVICE_keenetic_kn-1012 \
	|| TARGET_mediatek_filogic_DEVICE_netcraze_nc-1012 \
	|| TARGET_DEVICE_mediatek_filogic_DEVICE_keenetic_kn-1012 \
	|| TARGET_DEVICE_mediatek_filogic_DEVICE_netcraze_nc-1012)
  UBOOT_CONFIG:=mt7981_keenetic_kn-1012
  UBOOT_IMAGE:=u-boot.bin
endef

define U-Boot/mt7981_konka_komi-a31
  NAME:=Konka KOMI A31
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=konka_komi-a31
  UBOOT_CONFIG:=mt7981_konka_komi-a31
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_mercusys_mr85x
  NAME:=MERCUSYS MR85X (UBI)
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mercusys_mr85x-ubi
  UBOOT_CONFIG:=mt7981_mercusys_mr85x
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ubi-ddr3-1866
endef

define U-Boot/mt7981_netis_eap930-v1
  NAME:=netis EAP930 V1
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=netis_eap930-v1
  UBOOT_CONFIG:=mt7981_netis_eap930-v1
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_netis_n6-v2
  NAME:=netis N6 V2
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=netis_n6-v2
  UBOOT_CONFIG:=mt7981_netis_n6-v2
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3-1866
endef

define U-Boot/mt7981_netis_nx30v2
  NAME:=netis NX30 V2
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=netis_nx30v2
  UBOOT_CONFIG:=mt7981_netis_nx30v2
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_netis_nx31
  NAME:=netis NX31
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=netis_nx31
  UBOOT_CONFIG:=mt7981_netis_nx31
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_netis_nx32u
  NAME:=netis NX32U
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=netis_nx32u
  UBOOT_CONFIG:=mt7981_netis_nx32u
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_nokia_ea0326gmp
  NAME:=Nokia EA0326GMP
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=nokia_ea0326gmp
  UBOOT_CONFIG:=mt7981_nokia_ea0326gmp
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_openwrt_one-snand
  NAME:=OpenWrt One NAND
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=openwrt_one
  UBOOT_CONFIG:=mt7981_openwrt-one-spi-nand
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ubi-ddr4
endef

define U-Boot/mt7981_openwrt_one-nor
  NAME:=OpenWrt One NOR
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=openwrt_one
  UBOOT_CONFIG:=mt7981_openwrt-one-nor
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=nor
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr4
  FIP_COMPRESS:=1
  DEPENDS:=+trusted-firmware-a-mt7981-nor-ddr4
endef

define U-Boot/mt7981_oray_pgy-x1pro
  NAME:=Oray PGY-X1Pro
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=oray_pgy-x1pro
  UBOOT_CONFIG:=mt7981_oray_pgy-x1pro
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3-1866
endef

define U-Boot/mt7981_rfb-spim-nand
  NAME:=MT7981 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7981-rfb
  UBOOT_CONFIG:=mt7981_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_rfb-emmc
  NAME:=MT7981 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7981-rfb
  UBOOT_CONFIG:=mt7981_emmc_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-emmc-ddr3
endef

define U-Boot/mt7981_rfb-nor
  NAME:=MT7981 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7981-rfb
  UBOOT_CONFIG:=mt7981_nor_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=nor
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-nor-ddr3
endef

define U-Boot/mt7981_rfb-sd
  NAME:=MT7981 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7981-rfb
  UBOOT_CONFIG:=mt7981_sd_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=sdmmc
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-sdmmc-ddr3
endef

define U-Boot/mt7981_rfb-snfi
  NAME:=MT7981 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7981-rfb
  UBOOT_CONFIG:=mt7981_snfi_nand_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=snand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-snand-ddr3
endef

define U-Boot/mt7981_routerich_ax3000
  NAME:=Routerich AX3000
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=routerich_ax3000-ubootmod
  UBOOT_CONFIG:=mt7981_routerich_ax3000
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_qihoo_360t7
  NAME:=Qihoo 360T7
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=qihoo_360t7
  UBOOT_CONFIG:=mt7981_qihoo-360t7
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3-1866
endef

define U-Boot/mt7981_qihoo_360t7-ubi
  NAME:=Qihoo 360T7 (UBI)
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=qihoo_360t7-ubi
  UBOOT_CONFIG:=mt7981_qihoo-360t7-ubi
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ubi-ddr3-1866
endef

define U-Boot/mt7981_snr_snr-cpe-ax2
  NAME:=SNR SNR-CPE-AX2
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=snr_snr-cpe-ax2
  UBOOT_CONFIG:=mt7981_snr_snr-cpe-ax2
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_teralink_tl3020-256mb
  NAME:=Teralink TL3020 256mb
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=teralink_tl3020-256mb
  UBOOT_CONFIG:=mt7981_teralink_tl3020-256mb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3-1866
endef

define U-Boot/mt7981_wavlink_wl-wnt100x3
  NAME:=WAVLINK WL-WNT100X3
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=wavlink_wl-wnt100x3-ubootmod
  UBOOT_CONFIG:=mt7981_wavlink_wl-wnt100x3
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3-1866
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3-1866
endef

define U-Boot/mt7981_xiaomi_mi-router-ax3000t
  NAME:=Xiaomi Router AX3000T
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=xiaomi_mi-router-ax3000t-ubootmod
  UBOOT_CONFIG:=mt7981_xiaomi_mi-router-ax3000t
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7981_xiaomi_mi-router-wr30u
  NAME:=Xiaomi Router WR30U
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=xiaomi_mi-router-wr30u-ubootmod
  UBOOT_CONFIG:=mt7981_xiaomi_mi-router-wr30u
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7981
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7981-spim-nand-ddr3
endef

define U-Boot/mt7986_rfb
  NAME:=MT7986 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7986-rfb
  UBOOT_CONFIG:=mt7986_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=sdmmc
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-sdmmc-ddr4
endef

define U-Boot/mt7986_acer_predator-w6x
  NAME:=Acer Predator Connect W6x
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=acer_predator-w6x-ubootmod
  UBOOT_CONFIG:=mt7986_acer_predator-w6x
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ddr4
endef

define U-Boot/mt7986_asus_rt-ax59u
  NAME:=ASUS RT-AX59U
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=asus_rt-ax59u-ubi
  UBOOT_CONFIG:=mt7986_asus_rt-ax59u
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi-1m
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ubi-1m-ddr4
endef

define U-Boot/mt7986_bananapi_bpi-r3-emmc
  NAME:=BananaPi BPi-R3
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r3
  UBOOT_CONFIG:=mt7986a_bpi-r3-emmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-emmc-ddr4
endef

define U-Boot/mt7986_bananapi_bpi-r3-sdmmc
  NAME:=BananaPi BPi-R3
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r3
  UBOOT_CONFIG:=mt7986a_bpi-r3-sd
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=sdmmc
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-sdmmc-ddr4
endef

define U-Boot/mt7986_bananapi_bpi-r3-snand
  NAME:=BananaPi BPi-R3
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r3
  UBOOT_CONFIG:=mt7986a_bpi-r3-snand
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ubi-ddr4
endef

define U-Boot/mt7986_bananapi_bpi-r3-nor
  NAME:=BananaPi BPi-R3
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r3
  UBOOT_CONFIG:=mt7986a_bpi-r3-nor
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=nor
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-nor-ddr4
  FIP_COMPRESS:=1
endef

define U-Boot/mt7986_bananapi_bpi-r3-mini-emmc
  NAME:=BananaPi BPi-R3 Mini
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r3-mini
  UBOOT_CONFIG:=mt7986a_bpi-r3-mini-emmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-emmc-ddr4
endef

define U-Boot/mt7986_bananapi_bpi-r3-mini-snand
  NAME:=BananaPi BPi-R3 Mini
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r3-mini
  UBOOT_CONFIG:=mt7986a_bpi-r3-mini-snand
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ubi-ddr4
endef

define U-Boot/mt7986_glinet_gl-mt6000
  NAME:=GL.iNet GL-MT6000
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=glinet_gl-mt6000
  UBOOT_CONFIG:=mt7986a_glinet_gl-mt6000
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-emmc-ddr4
endef

define U-Boot/mt7986_jdcloud_re-cp-03
  NAME:=JDCloud RE-CP-03
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=jdcloud_re-cp-03
  UBOOT_CONFIG:=mt7986a_jdcloud_re-cp-03
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-emmc-ddr4
endef

define U-Boot/mt7986_mercusys_h90x-v1
  NAME:=MERCUSYS Halo H90X v1
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mercusys_h90x-v1-ubi
  UBOOT_CONFIG:=mt7986_mercusys_h90x-v1
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ubi-ddr3
endef

define U-Boot/mt7986_mercusys_mr90x-v1
  NAME:=MERCUSYS MR90X v1
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mercusys_mr90x-v1-ubi
  UBOOT_CONFIG:=mt7986_mercusys_mr90x-v1
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ubi-ddr3
endef

define U-Boot/mt7986_netcore_n60
  NAME:=Netcore N60
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=netcore_n60
  UBOOT_CONFIG:=mt7986_netcore_n60
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ddr3
endef

define U-Boot/mt7986_netcore_n60-pro
  NAME:=Netcore N60 Pro
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=netcore_n60-pro
  UBOOT_CONFIG:=mt7986_netcore_n60-pro
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ddr4
endef

define U-Boot/mt7986_tplink_tl-xdr4288
  NAME:=TP-LINK TL-XDR4288
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=tplink_tl-xdr4288
  UBOOT_CONFIG:=mt7986_tplink_tl-xdr4288
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ddr3
endef

define U-Boot/mt7986_tplink_tl-xdr6086
  NAME:=TP-LINK TL-XDR6086
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=tplink_tl-xdr6086
  UBOOT_CONFIG:=mt7986_tplink_tl-xdr6086
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ddr3
endef

define U-Boot/mt7986_tplink_tl-xdr6088
  NAME:=TP-LINK TL-XDR6088
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=tplink_tl-xdr6088
  UBOOT_CONFIG:=mt7986_tplink_tl-xdr6088
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ddr3
endef

define U-Boot/mt7986_tplink_tl-xtr8488
  NAME:=TP-LINK TL-XTR8488
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=tplink_tl-xtr8488
  UBOOT_CONFIG:=mt7986_tplink_tl-xtr8488
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ddr4
endef

define U-Boot/mt7986_tplink_vx830v
  NAME:=TP-Link VX830v (chainload)
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=tplink_vx830v
  DEFAULT:=y if (TARGET_mediatek_filogic_Default || IB \
	|| TARGET_mediatek_filogic_DEVICE_tplink_vx830v \
	|| TARGET_DEVICE_mediatek_filogic_DEVICE_tplink_vx830v)
  UBOOT_CONFIG:=mt7986_tplink_vx830v
  UBOOT_IMAGE:=u-boot.bin
endef

define U-Boot/mt7986_xiaomi_redmi-router-ax6000
  NAME:=Xiaomi Redmi AX6000
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=xiaomi_redmi-router-ax6000-ubootmod
  UBOOT_CONFIG:=mt7986_xiaomi_redmi-ax6000
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-ddr4
endef

define U-Boot/mt7986_zyxel_ex5601-t0
  NAME:=Zyxel EX5601-T0
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=zyxel_ex5601-t0-ubootmod
  UBOOT_CONFIG:=mt7986_zyxel_ex5601-t0
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-4k
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-4k-ddr4
endef

define U-Boot/mt7986_zyxel_wx5600-t0
  NAME:=Zyxel WX5600-T0
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=zyxel_wx5600-t0-ubootmod
  UBOOT_CONFIG:=mt7986_zyxel_wx5600-t0
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-4k
  BL2_SOC:=mt7986
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7986-spim-nand-4k-ddr3
endef

define U-Boot/mt7987_bananapi_bpi-r4-lite-emmc
  NAME:=BananaPi BPi-R4 Lite
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-lite
  UBOOT_CONFIG:=mt7987a_bpi-r4-lite-emmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7987
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7987-emmc-comb
endef

define U-Boot/mt7987_bananapi_bpi-r4-lite-sdmmc
  NAME:=BananaPi BPi-R4 Lite
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-lite
  UBOOT_CONFIG:=mt7987a_bpi-r4-lite-sd
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=sdmmc
  BL2_SOC:=mt7987
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7987-sdmmc-comb
endef

define U-Boot/mt7987_bananapi_bpi-r4-lite-snand
  NAME:=BananaPi BPi-R4 Lite
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-lite
  UBOOT_CONFIG:=mt7987a_bpi-r4-lite-snand
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand2-ubi
  BL2_SOC:=mt7987
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7987-spim-nand2-ubi-comb
endef

define U-Boot/mt7987_bananapi_bpi-r4-lite-nor
  NAME:=BananaPi BPi-R4 Lite
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-lite
  UBOOT_CONFIG:=mt7987a_bpi-r4-lite-nor
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=nor
  BL2_SOC:=mt7987
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7987-nor-comb
  FIP_COMPRESS:=1
endef

define U-Boot/mt7987_glinet_gl-be10000
  NAME:=GL.iNet GL-BE10000
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=glinet_gl-be10000-ubootmod
  UBOOT_CONFIG:=mt7987a_glinet_gl-be10000
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand2-4k-ubi
  BL2_SOC:=mt7987
  BL2_DDRTYPE:=comb-be10000
  DEPENDS:=+trusted-firmware-a-mt7987-spim-nand2-4k-ubi-comb-be10000 +mt7987-2p5g-phy-firmware
endef

define U-Boot/mt7987_rfb-emmc
  NAME:=MT7987 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7987a-rfb
  UBOOT_CONFIG:=mt7987_emmc_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7987
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7987-emmc-comb
endef

define U-Boot/mt7987_rfb-spim-nand
  NAME:=MT7987 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7987a-rfb
  UBOOT_CONFIG:=mt7987_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand0-ubi
  BL2_SOC:=mt7987
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7987-spim-nand0-ubi-comb
endef

define U-Boot/mt7987_rfb-sd
  NAME:=MT7987 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7987a-rfb
  UBOOT_CONFIG:=mt7987_sd_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=sdmmc
  BL2_SOC:=mt7987
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7987-sdmmc-comb
endef

define U-Boot/mt7987_routerich_be7200
  NAME:=Routerich BE7200
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=routerich_be7200
  UBOOT_CONFIG:=mt7987a_routerich_be7200
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand0
  BL2_SOC:=mt7987
  DEPENDS:=+trusted-firmware-a-mt7987-spim-nand0
endef

define U-Boot/mt7988_arcadyan_mozart
  NAME:=Arcadyan Mozart
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=arcadyan_mozart
  UBOOT_CONFIG:=mt7988a_arcadyan_mozart
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-emmc-comb
endef

define U-Boot/mt7988_asus_zenwifi-bt8
  NAME:=Asus ZenWiFi BT8
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=asus_zenwifi-bt8-ubootmod
  UBOOT_CONFIG:=mt7988a_asus_zenwifi-bt8
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7988-spim-nand-ubi-ddr4
endef

define U-Boot/mt7988_bananapi_bpi-r4-emmc
  NAME:=BananaPi BPi-R4
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4
  UBOOT_CONFIG:=mt7988a_bananapi_bpi-r4-emmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-emmc-comb +trusted-firmware-a-mt7988-emmc-comb-4bg
endef

define U-Boot/mt7988_bananapi_bpi-r4-sdmmc
  NAME:=BananaPi BPi-R4
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4
  UBOOT_CONFIG:=mt7988a_bananapi_bpi-r4-sdmmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=sdmmc
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-sdmmc-comb +trusted-firmware-a-mt7988-sdmmc-comb-4bg
endef

define U-Boot/mt7988_bananapi_bpi-r4-snand
  NAME:=BananaPi BPi-R4
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4
  UBOOT_CONFIG:=mt7988a_bananapi_bpi-r4-snand
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-spim-nand-ubi-comb +trusted-firmware-a-mt7988-spim-nand-ubi-comb-4bg
endef

define U-Boot/mt7988_bananapi_bpi-r4-poe-emmc
  NAME:=BananaPi BPi-R4 2.5GE
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-poe
  UBOOT_CONFIG:=mt7988a_bananapi_bpi-r4-poe-emmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-emmc-comb +trusted-firmware-a-mt7988-emmc-comb-4bg
endef

define U-Boot/mt7988_bananapi_bpi-r4-poe-sdmmc
  NAME:=BananaPi BPi-R4 2.5GE
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-poe
  UBOOT_CONFIG:=mt7988a_bananapi_bpi-r4-poe-sdmmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=sdmmc
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-sdmmc-comb +trusted-firmware-a-mt7988-sdmmc-comb-4bg
endef

define U-Boot/mt7988_bananapi_bpi-r4-poe-snand
  NAME:=BananaPi BPi-R4 2.5GE
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-poe
  UBOOT_CONFIG:=mt7988a_bananapi_bpi-r4-poe-snand
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-spim-nand-ubi-comb +trusted-firmware-a-mt7988-spim-nand-ubi-comb-4bg
endef

define U-Boot/mt7988_bananapi_bpi-r4-pro-4e-emmc
  NAME:=BananaPi BPi-R4 Pro 4E
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-pro-4e
  UBOOT_CONFIG:=mt7988a_bananapi_bpi-r4-pro-4e-emmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-emmc-comb
endef

define U-Boot/mt7988_bananapi_bpi-r4-pro-4e-sdmmc
  NAME:=BananaPi BPi-R4 Pro 4E
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-pro-4e
  UBOOT_CONFIG:=mt7988a_bananapi_bpi-r4-pro-4e-sdmmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=sdmmc
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-sdmmc-comb
endef

define U-Boot/mt7988_bananapi_bpi-r4-pro-4e-snand
  NAME:=BananaPi BPi-R4 Pro 4E
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-pro-4e
  UBOOT_CONFIG:=mt7988a_bananapi_bpi-r4-pro-4e-snand
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-spim-nand-ubi-comb
endef

define U-Boot/mt7988_bananapi_bpi-r4-pro-8x-emmc
  NAME:=BananaPi BPi-R4 Pro 8X
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-pro-8x
  UBOOT_CONFIG:=mt7988a_bananapi_bpi-r4-pro-8x-emmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-emmc-comb +trusted-firmware-a-mt7988-emmc-comb-4bg
endef

define U-Boot/mt7988_bananapi_bpi-r4-pro-8x-sdmmc
  NAME:=BananaPi BPi-R4 Pro 8X
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-pro-8x
  UBOOT_CONFIG:=mt7988a_bananapi_bpi-r4-pro-8x-sdmmc
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=sdmmc
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-sdmmc-comb +trusted-firmware-a-mt7988-sdmmc-comb-4bg
endef

define U-Boot/mt7988_bananapi_bpi-r4-pro-8x-snand
  NAME:=BananaPi BPi-R4 Pro 8X
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=bananapi_bpi-r4-pro-8x
  UBOOT_CONFIG:=mt7988a_bananapi_bpi-r4-pro-8x-snand
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-spim-nand-ubi-comb +trusted-firmware-a-mt7988-spim-nand-ubi-comb-4bg
endef

define U-Boot/mt7988_glinet_gl-be14000
  NAME:=GL.iNet GL-BE14000
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=glinet_gl-be14000
  UBOOT_CONFIG:=mt7988a_glinet_gl-be14000
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb-be14000
  DEPENDS:=+trusted-firmware-a-mt7988-emmc-comb-be14000
endef

define U-Boot/mt7988_rfb-spim-nand
  NAME:=MT7988 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7988a-rfb
  UBOOT_CONFIG:=mt7988_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-spim-nand-comb +trusted-firmware-a-mt7988-spim-nand-ubi-comb
endef

define U-Boot/mt7988_rfb-snand
  NAME:=MT7988 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7988a-rfb
  UBOOT_CONFIG:=mt7988_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=snand
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-snand-comb
endef

define U-Boot/mt7988_rfb-nor
  NAME:=MT7988 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7988a-rfb
  UBOOT_CONFIG:=mt7988_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=nor
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-nor-comb
  FIP_COMPRESS:=1
endef

define U-Boot/mt7988_rfb-emmc
  NAME:=MT7988 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7988a-rfb
  UBOOT_CONFIG:=mt7988_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=emmc
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-emmc-comb
endef

define U-Boot/mt7988_rfb-sd
  NAME:=MT7988 Reference Board
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=mediatek_mt7988a-rfb
  UBOOT_CONFIG:=mt7988_sd_rfb
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=sdmmc
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=comb
  DEPENDS:=+trusted-firmware-a-mt7988-sdmmc-comb
endef

define U-Boot/mt7988_tplink_be450
  NAME:=TP-Link BE450 (UBI)
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=tplink_be450-ubi
  UBOOT_CONFIG:=mt7988d_tplink_be450
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand-ubi
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7988-spim-nand-ubi-ddr4
endef

define U-Boot/mt7988_tplink_tl-7dr7230-v1
  NAME:=TP-Link TL-7DR7230 v1
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=tplink_tl-7dr7230-v1
  UBOOT_CONFIG:=mt7988_tplink_tl-7dr7230-v1
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7988-spim-nand-ddr4
endef

define U-Boot/mt7988_tplink_tl-7dr7230-v2
  NAME:=TP-Link TL-7DR7230 v2
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=tplink_tl-7dr7230-v2
  UBOOT_CONFIG:=mt7988_tplink_tl-7dr7230-v2
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=ddr3
  DEPENDS:=+trusted-firmware-a-mt7988-spim-nand-ddr3
endef

define U-Boot/mt7988_tplink_tl-7dr7250-v1
  NAME:=TP-Link TL-7DR7250 v1
  BUILD_SUBTARGET:=filogic
  BUILD_DEVICES:=tplink_tl-7dr7250-v1
  UBOOT_CONFIG:=mt7988_tplink_tl-7dr7250-v1
  UBOOT_IMAGE:=u-boot.fip
  BL2_BOOTDEV:=spim-nand
  BL2_SOC:=mt7988
  BL2_DDRTYPE:=ddr4
  DEPENDS:=+trusted-firmware-a-mt7988-spim-nand-ddr4
endef

UBOOT_TARGETS := \
	mt7620_mt7530_rfb \
	mt7620_rfb \
	mt7621_nand_rfb \
	mt7621_rfb \
	mt7621_zbtlink_zbt-wg3526-16m \
	mt7622_bananapi_bpi-r64-emmc \
	mt7622_bananapi_bpi-r64-sdmmc \
	mt7622_bananapi_bpi-r64-snand \
	mt7622_linksys_e8450 \
	mt7622_rfb1 \
	mt7622_ubnt_unifi-6-lr-v1 \
	mt7622_ubnt_unifi-6-lr-v2 \
	mt7622_ubnt_unifi-6-lr-v3 \
	mt7622_xiaomi_redmi-router-ax6s-ubi-loader \
	mt7623n_bpir2 \
	mt7623a_unielec_u7623 \
	mt7628_rfb \
	mt7628_ravpower_rp-wd009 \
	mt7629_rfb \
	mt7981_abt_asr3000 \
	mt7981_bazis-ax3000wm \
	mt7981_cmcc_a10 \
	mt7981_cmcc_rax3000m-emmc-ddr3 \
	mt7981_cmcc_rax3000m-emmc-ddr4 \
	mt7981_cmcc_rax3000m-nand-ddr3 \
	mt7981_cmcc_rax3000m-nand-ddr4 \
	mt7981_cmcc_rax3000m-ubi-ddr3 \
	mt7981_cmcc_rax3000m-ubi-ddr4 \
	mt7981_comfast_cf-wa933-ubi \
	mt7981_comfast_cf-wr632ax \
	mt7981_comfast_cf-wr632ax-ubi \
	mt7981_creatlentem_clt-r30b1-ubi \
	mt7981_cudy_m3000-v1 \
	mt7981_cudy_m3000-v2-yt8821 \
	mt7981_cudy_tr3000-v1 \
	mt7981_cudy_wbr3000uax-v1 \
	mt7981_cudy_wr3000e-v1 \
	mt7981_cudy_wr3000s-v1 \
	mt7981_cudy_wr3000h-v1 \
	mt7981_cudy_wr3000p-v1 \
	mt7981_gatonetworks_gdsp \
	mt7981_glinet_gl-mt2500 \
	mt7981_glinet_gl-x3000 \
	mt7981_glinet_gl-xe3000 \
	mt7981_globitel_bt-r320 \
	mt7981_h3c_magic-nx30-pro \
	mt7981_imou_hx21 \
	mt7981_jcg_q30-pro \
	mt7981_keenetic_kn-1012 \
	mt7981_konka_komi-a31 \
	mt7981_mercusys_mr85x \
	mt7981_netis_eap930-v1 \
	mt7981_netis_n6-v2 \
	mt7981_netis_nx30v2 \
	mt7981_netis_nx31 \
	mt7981_netis_nx32u \
	mt7981_nokia_ea0326gmp \
	mt7981_openwrt_one-snand \
	mt7981_openwrt_one-nor \
	mt7981_oray_pgy-x1pro \
	mt7981_rfb-spim-nand \
	mt7981_rfb-emmc \
	mt7981_rfb-nor \
	mt7981_rfb-sd \
	mt7981_rfb-snfi \
	mt7981_routerich_ax3000 \
	mt7981_qihoo_360t7 \
	mt7981_qihoo_360t7-ubi \
	mt7981_snr_snr-cpe-ax2 \
	mt7981_teralink_tl3020-256mb \
	mt7981_wavlink_wl-wnt100x3 \
	mt7981_xiaomi_mi-router-ax3000t \
	mt7981_xiaomi_mi-router-wr30u \
	mt7986_acer_predator-w6x \
	mt7986_asus_rt-ax59u \
	mt7986_bananapi_bpi-r3-emmc \
	mt7986_bananapi_bpi-r3-sdmmc \
	mt7986_bananapi_bpi-r3-snand \
	mt7986_bananapi_bpi-r3-nor \
	mt7986_bananapi_bpi-r3-mini-emmc \
	mt7986_bananapi_bpi-r3-mini-snand \
	mt7986_glinet_gl-mt6000 \
	mt7986_jdcloud_re-cp-03 \
	mt7986_mercusys_h90x-v1 \
	mt7986_mercusys_mr90x-v1 \
	mt7986_netcore_n60 \
	mt7986_netcore_n60-pro \
	mt7986_tplink_tl-xdr4288 \
	mt7986_tplink_tl-xdr6086 \
	mt7986_tplink_tl-xdr6088 \
	mt7986_tplink_tl-xtr8488 \
	mt7986_tplink_vx830v \
	mt7986_xiaomi_redmi-router-ax6000 \
	mt7986_zyxel_ex5601-t0 \
	mt7986_zyxel_wx5600-t0 \
	mt7986_rfb \
	mt7987_bananapi_bpi-r4-lite-emmc \
	mt7987_bananapi_bpi-r4-lite-sdmmc \
	mt7987_bananapi_bpi-r4-lite-snand \
	mt7987_bananapi_bpi-r4-lite-nor \
	mt7987_glinet_gl-be10000 \
	mt7987_rfb-emmc \
	mt7987_rfb-sd \
	mt7987_rfb-spim-nand \
	mt7987_routerich_be7200 \
	mt7988_arcadyan_mozart \
	mt7988_asus_zenwifi-bt8 \
	mt7988_bananapi_bpi-r4-emmc \
	mt7988_bananapi_bpi-r4-sdmmc \
	mt7988_bananapi_bpi-r4-snand \
	mt7988_bananapi_bpi-r4-poe-emmc \
	mt7988_bananapi_bpi-r4-poe-sdmmc \
	mt7988_bananapi_bpi-r4-poe-snand \
	mt7988_bananapi_bpi-r4-pro-4e-emmc \
	mt7988_bananapi_bpi-r4-pro-4e-sdmmc \
	mt7988_bananapi_bpi-r4-pro-4e-snand \
	mt7988_bananapi_bpi-r4-pro-8x-emmc \
	mt7988_bananapi_bpi-r4-pro-8x-sdmmc \
	mt7988_bananapi_bpi-r4-pro-8x-snand \
	mt7988_glinet_gl-be14000 \
	mt7988_rfb-spim-nand \
	mt7988_rfb-snand \
	mt7988_rfb-nor \
	mt7988_rfb-emmc \
	mt7988_rfb-sd \
	mt7988_tplink_be450 \
	mt7988_tplink_tl-7dr7230-v1 \
	mt7988_tplink_tl-7dr7230-v2 \
	mt7988_tplink_tl-7dr7250-v1

UBOOT_CUSTOMIZE_CONFIG := \
	--disable TOOLS_KWBIMAGE \
	--disable TOOLS_LIBCRYPTO \
	--disable TOOLS_MKEFICAPSULE

ifdef CONFIG_TARGET_mediatek
UBOOT_MAKE_FLAGS += $(UBOOT_IMAGE:.fip=.bin)
endif

FIP_BL31=$(STAGING_DIR_IMAGE)/$(if $(BL2_SOC),$(BL2_SOC),$(BUILD_SUBTARGET))-$(BL2_BOOTDEV)-$(if $(BL2_DDRTYPE),$(BL2_DDRTYPE)-)$(if $(BL2_DDRBLOB),$(BL2_DDRBLOB)ddr-)bl31.bin

# Stock second-stage layout: legacy standalone uImage, entry at TEXT_BASE.
# The EN8811H firmware follows U-Boot at 2 MiB, clear of its early stack.
define Build/vx830v-chainload
	[ "$$$$(wc -c < $(STAGING_DIR_IMAGE)/EthMD32.bin)" -eq $$$$(( 0x24000 )) ] || { \
		echo "EthMD32.bin is not the 0x24000 bytes U-Boot loads" >&2; \
		false; \
	}
	[ "$$$$(wc -c < $(PKG_BUILD_DIR)/u-boot.bin)" -le $$$$(( 0x180000 )) ] || { \
		echo "u-boot.bin overlaps the EN8811H firmware" >&2; \
		false; \
	}
	dd if=$(PKG_BUILD_DIR)/u-boot.bin of=$(PKG_BUILD_DIR)/u-boot-fw.bin \
		bs=2M count=1 conv=sync 2>/dev/null
	cat $(STAGING_DIR_IMAGE)/EthMD32.bin >> $(PKG_BUILD_DIR)/u-boot-fw.bin
	mkimage -A arm -O u-boot -T standalone -C none -n "seconduboot" \
		-a 0x41e00000 -e 0x41e00000 \
		-d $(PKG_BUILD_DIR)/u-boot-fw.bin $(PKG_BUILD_DIR)/u-boot-chainload.bin
endef

define Build/fip-image
	$(if $(FIP_COMPRESS),\
		xz -e -9 -C crc32 -c $(FIP_BL31) > $(PKG_BUILD_DIR)/bl31.bin.xz ;\
		xz -f -e -k -9 -C crc32 $(PKG_BUILD_DIR)/u-boot.bin \
	)
	$(STAGING_DIR_HOST)/bin/fiptool create \
		--soc-fw $(if $(FIP_COMPRESS),$(PKG_BUILD_DIR)/bl31.bin.xz,$(FIP_BL31)) \
		--nt-fw $(PKG_BUILD_DIR)/u-boot.bin$(if $(FIP_COMPRESS),.xz) \
		$(PKG_BUILD_DIR)/u-boot.fip
endef

ifdef CONFIG_TARGET_ramips_mt7621
define Build/Prepare
	$(call Build/Prepare/Default)
ifdef CONFIG_DEBUG
	$(CP) $(DL_DIR)/mt7621_stage_sram.bin $(PKG_BUILD_DIR)/
else
	$(CP) $(DL_DIR)/mt7621_stage_sram_noprint.bin $(PKG_BUILD_DIR)/mt7621_stage_sram.bin
endif
endef
endif

# incbin'd by board/mediatek, so they must exist before the build
ifeq ($(BUILD_VARIANT),mt7987_glinet_gl-be10000)
define Build/Prepare
	$(call Build/Prepare/Default)
	$(CP) $(STAGING_DIR_IMAGE)/i2p5ge-phy-pmb.bin \
		$(STAGING_DIR_IMAGE)/i2p5ge-phy-DSPBitTb.bin \
		$(PKG_BUILD_DIR)/board/mediatek/mt7987/
	$(CP) ./files/openwrt_logo.bmp $(PKG_BUILD_DIR)/board/mediatek/common/
endef
endif

ifeq ($(BUILD_VARIANT),mt7988_glinet_gl-be14000)
define Build/Prepare
	$(call Build/Prepare/Default)
	$(CP) ./files/openwrt_logo.bmp $(PKG_BUILD_DIR)/board/mediatek/common/
endef
endif

define Build/Compile
	$(call Build/Compile/U-Boot)
ifeq ($(UBOOT_IMAGE),u-boot.fip)
	$(call Build/fip-image)
endif
ifeq ($(BUILD_VARIANT),mt7986_tplink_vx830v)
	$(call Build/vx830v-chainload)
endif
endef

# don't stage files to bindir, let target/linux/mediatek/image/*.mk do that
ifdef CONFIG_TARGET_mediatek
define Package/u-boot/install
endef
endif

define Build/InstallDev
	$(INSTALL_DIR) $(STAGING_DIR_IMAGE)
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/$(UBOOT_IMAGE) $(STAGING_DIR_IMAGE)/$(BUILD_VARIANT)-$(UBOOT_IMAGE)
ifeq ($(BUILD_VARIANT),mt7986_tplink_vx830v)
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/u-boot-chainload.bin $(STAGING_DIR_IMAGE)/$(BUILD_VARIANT)-u-boot-chainload.bin
endif
endef

$(eval $(call BuildPackage/U-Boot))

# The fip contains BL31 from trusted-firmware-a, so build it again if that
# changed.
ifeq ($(DUMP)$(UBOOT_IMAGE),u-boot.fip)
$(STAMP_BUILT): $(wildcard $(FIP_BL31))
endif
