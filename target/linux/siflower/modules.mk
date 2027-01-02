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

define KernelPackage/dsa-mt7530
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=MediaTek MT7530/MT7531 switch DSA support
  DEPENDS:=@TARGET_siflower_sf19a2890 +kmod-dsa +kmod-regmap-core
  KCONFIG:= \
	CONFIG_NET_DSA_MT7530 \
	CONFIG_NET_DSA_MT7530_MDIO \
	CONFIG_NET_DSA_MT7530_MMIO=n \
	CONFIG_NET_DSA_TAG_MTK \
	CONFIG_NET_DSA_TAG_MTK_8021Q \
	CONFIG_MEDIATEK_GE_PHY \
	CONFIG_MTK_NET_PHYLIB \
	CONFIG_PCS_MTK_LYNXI
  FILES:= \
	$(LINUX_DIR)/drivers/net/dsa/mt7530.ko \
	$(LINUX_DIR)/drivers/net/dsa/mt7530-mdio.ko \
	$(LINUX_DIR)/net/dsa/tag_mtk.ko \
	$(LINUX_DIR)/net/dsa/tag_mtk_8021q.ko \
	$(LINUX_DIR)/drivers/net/pcs/pcs-mtk-lynxi.ko \
	$(LINUX_DIR)/drivers/net/phy/mediatek/mtk-phy-lib.ko \
	$(LINUX_DIR)/drivers/net/phy/mediatek/mtk-ge.ko
  # mtk-ge drives the switch's internal gigabit PHYs (EEE workaround, DSP
  # tuning); load it before mt7530-mdio registers them, or the generic PHY
  # driver binds. mt7530-mdio also needs pcs-mtk-lynxi.
  AUTOLOAD:=$(call AutoLoad,44,mtk-phy-lib mtk-ge pcs-mtk-lynxi tag_mtk tag_mtk_8021q mt7530 mt7530-mdio,1)
endef

define KernelPackage/dsa-mt7530/description
  DSA kernel modules for the MediaTek MT7530/MT7531 Ethernet switch chips
  (MDIO-attached). Bundles the MTK and MTK 802.1Q tag drivers, the LynxI PCS
  helper that mt7530-mdio hard-depends on, and the MediaTek GE PHY driver and
  PHY library for the switch's internal gigabit PHYs.
endef

$(eval $(call KernelPackage,dsa-mt7530))
