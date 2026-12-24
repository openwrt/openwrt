// SPDX-License-Identifier: GPL-2.0-only
/* Realtek RTL838X Ethernet MDIO interface driver
 *
 * Copyright (C) 2020 B. Koblitz
 */

#include <linux/module.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/ethtool_netlink.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/phy.h>
#include <linux/netdevice.h>
#include <linux/firmware.h>
#include <linux/crc32.h>
#include <linux/sfp.h>
#include <linux/mii.h>
#include <linux/mdio.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include "../phylib.h"

/*
 * Realtek PHYs have three special page registers. Register 31 (page select) switches the
 * register pages and gives access to special registers that are mapped into register
 * range 16-24. Register 30 (extended page select) does basically the same. It especially
 * grants access to special internal data like fibre, copper or serdes setup. Register
 * 29 is a write only companion of register 30. As it flips back to 0 and register 30
 * shows the original write content it should be avoided at all cost.
 */
#define RTL821x_PAGE_SELECT		0x1f
#define RTL821x_EXT_PAGE_SELECT		0x1e

#define RTL8XXX_PAGE_MAIN		0x0000
#define RTL821X_PAGE_PORT		0x0266
#define RTL821X_PAGE_POWER		0x0a40
#define RTL821X_PAGE_GPHY		0x0a42
#define RTL821X_PAGE_MAC		0x0a43
#define RTL821X_PAGE_EEE_ABLE		0x0a5c
#define RTL821X_PAGE_EEE_ADV		0x0a5d
#define RTL821X_PAGE_STATE		0x0b80
#define RTL821X_PAGE_PATCH		0x0b82
#define RTL821X_MAC_SDS_PAGE(sds, page)	(0x404 + (sds) * 0x20 + (page))

#define RTL_PHYSR			MII_RESV2
#define RTL_PHYSR_MDI			BIT(1)	/* else MDI-X */
#define RTL_PHYSR_DUPLEX		BIT(3)
#define RTL_PHYSR_SPEEDL		GENMASK(5, 4)
#define RTL_PHYSR_SPEEDH		GENMASK(10, 9)
#define RTL_PHYSR_MASTER		BIT(11)
#define RTL_PHYSR_SPEED_MASK		(RTL_PHYSR_SPEEDL | RTL_PHYSR_SPEEDH)

#define RTL821X_SRAM_ADDR		0x1b
#define RTL821X_SRAM_DATA		0x1c

#define RTL821X_PHYCR1			0x18
#define RTL821X_PHYCR1_ALDPS_ENABLE	BIT(2)
#define RTL821X_PHYCR1_MDI_MANUAL	BIT(9)
#define RTL821X_PHYCR1_MDI		BIT(8)	/* with MDI_MANUAL, else MDI-X */
#define RTL821X_PHYCR2			0x19
#define RTL821X_PHYCR2_PHY_EEE_ENABLE	BIT(5)

/* Clause 45 EEE registers in the pages RTL821X_PAGE_EEE_ABLE and RTL821X_PAGE_EEE_ADV */
#define RTL821X_EEE_ABLE		0x12	/* MDIO_PCS_EEE_ABLE */
#define RTL821X_EEE_ADV			0x10	/* MDIO_AN_EEE_ADV */
#define RTL821X_EEE_LPABLE		0x11	/* MDIO_AN_EEE_LPABLE */

#define RTL821X_MEDIA_PAGE_AUTO		0
#define RTL821X_MEDIA_PAGE_COPPER	1
#define RTL821X_MEDIA_PAGE_FIBRE	3
#define RTL821X_MEDIA_PAGE_INTERNAL	8

#define RTL8214FC_MEDIA_COPPER		BIT(11)

#define RTL8214FC_FIBRE_TX_PAGE		0x260
#define RTL8214FC_FIBRE_TX_CTRL		0x14
#define RTL8214FC_FIBRE_TX_DIS_INV	GENMASK(13, 10)

#define RTL8214FC_FIBRE_RX_PAGE		0x0c
#define RTL8214FC_FIBRE_RX_CTRL		0x16
#define RTL8214FC_FIBRE_RX_RESET	BIT(15)

/* Revision 0 is rev A */
#define RTL8218D_PAGE_CHIP_INFO		0x327
#define RTL8218D_CHIP_INFO		0x15
#define RTL8218D_CHIP_INFO_ID		GENMASK(9, 7)
#define RTL8218D_CHIP_INFO_REV		GENMASK(5, 0)

/* The chip setup sets this bit of the SerDes 0 control, a reset of the chip clears it */
#define RTL8218D_PAGE_SDS0		0x400
#define RTL8218D_SDS_CTRL		0x10
#define RTL8218D_SDS_CTRL_SETUP		BIT(8)

/* As often as the vendor SDK checks for a reset */
#define RTL8218D_RESET_POLL_MS		3000

#define PHY_ID_RTL8214C			0x001cc942
#define PHY_ID_RTL8218B_E		0x001cc980
#define PHY_ID_RTL8214_OR_8218		0x001cc981
#define PHY_ID_RTL8218D			0x001cc983
#define PHY_ID_RTL8218E			0x001cc984
#define PHY_ID_RTL8218B_I		0x001cca40
#define PHY_ID_RTL8214QF		0x001ccab0

/* These PHYs share the same id (0x001cc981) */
#define PHY_IS_NOT_RTL821X		0
#define PHY_IS_RTL8214FC		1
#define PHY_IS_RTL8214FB		2
#define PHY_IS_RTL8218B_E		3

struct rtl821x_shared_priv {
	int base_addr;
	unsigned long ports;	/* the PHYs that joined, by their offset from base_addr */
	bool setup_done;	/* the package has been set up (RTL8214QF, RTL8218D) */
	u8 rev;			/* the chip revision (RTL8218D) */
	bool is_qsgmii;		/* the MAC side mode of the chip (RTL8218D) */
	bool watch;		/* a reset of the chip can be told, look for one (RTL8218D) */
	bool setup_lost;	/* a reset has undone the setup (RTL8218D) */
	unsigned long reinit;	/* the ports to set up again after a reset (RTL8218D) */
	unsigned long status_failed;	/* the ports whose last status read failed (RTL8218D) */
};

struct rtl8218d_priv {
	struct phy_device *phydev;	/* the first port, which sets the chip up */
	struct delayed_work reset_work;
};

struct rtl8214fc_priv {
	struct phy_device *phydev;
	struct delayed_work fibre_rx_work;
	atomic_t link_down_latched;
};

/*
 * Joins the package of up to @phys PHYs of @phydev: that of its ethernet-phy-package node or,
 * without one and unless @require_package, that at the address aligned to @phys.
 */
static int rtl821x_package_join(struct phy_device *phydev, unsigned int phys,
				bool require_package)
{
	struct device *dev = &phydev->mdio.dev;
	struct device_node *parent __free(device_node) = of_get_parent(dev->of_node);
	struct rtl821x_shared_priv *shared_priv;
	u32 addr = phydev->mdio.addr;
	u32 base_addr = addr & ~(phys - 1);
	int ret;

	if (of_node_name_eq(parent, "ethernet-phy-package")) {
		ret = of_property_read_u32(parent, "reg", &base_addr);
		if (ret)
			return dev_err_probe(dev, ret, "Missing or invalid PHY package reg\n");

		if (addr < base_addr || addr - base_addr >= phys)
			return dev_err_probe(dev, -EINVAL,
					     "Invalid %u-port PHY package base %u for PHY %u\n",
					     phys, base_addr, addr);
	} else if (require_package) {
		return dev_err_probe(dev, -EINVAL, "PHY must be in an ethernet-phy-package node\n");
	}

	ret = devm_phy_package_join(dev, phydev, base_addr, sizeof(*shared_priv));
	if (ret)
		return dev_err_probe(dev, ret, "Failed to join PHY package\n");

	shared_priv = phy_package_get_priv(phydev);
	shared_priv->base_addr = base_addr;
	set_bit(addr - base_addr, &shared_priv->ports);

	return 0;
}

static inline struct phy_device *get_package_phy(struct phy_device *phydev, int port)
{
	struct rtl821x_shared_priv *shared_priv = phy_package_get_priv(phydev);

	return mdiobus_get_phy(phydev->mdio.bus, shared_priv->base_addr + port);
}

static inline struct phy_device *get_base_phy(struct phy_device *phydev)
{
	return get_package_phy(phydev, 0);
}

/* The PHY at the base address of its package, as joined, sets up the whole package */
static inline bool rtl821x_is_package_base(struct phy_device *phydev)
{
	struct rtl821x_shared_priv *shared_priv = phy_package_get_priv(phydev);

	return phydev->mdio.addr == shared_priv->base_addr;
}

static int rtl821x_match_phy_device(struct phy_device *phydev)
{
	int oldpage, oldxpage, chip_mode, chip_cfg_mode;
	struct mii_bus *bus = phydev->mdio.bus;
	int addr = phydev->mdio.addr & ~3;

	if (phydev->phy_id == PHY_ID_RTL8218B_E)
		return PHY_IS_RTL8218B_E;

	if (phydev->phy_id != PHY_ID_RTL8214_OR_8218)
		return PHY_IS_NOT_RTL821X;

	/*
	 * RTL8214FC and RTL8218B are the same PHYs with different configurations. That info is
	 * stored in the first PHY of the package. In all known configurations packages start at
	 * bus addresses that are multiples of four. Avoid paged access as this is not available
	 * during detection.
	 */

	oldpage = mdiobus_read(bus, addr, RTL821x_PAGE_SELECT);
	oldxpage = mdiobus_read(bus, addr, RTL821x_EXT_PAGE_SELECT);

	mdiobus_write(bus, addr, RTL821x_EXT_PAGE_SELECT, 0x8);
	mdiobus_write(bus, addr, RTL821x_PAGE_SELECT, 0x278);
	mdiobus_write(bus, addr, 0x12, 0x455);
	mdiobus_write(bus, addr, RTL821x_PAGE_SELECT, 0x260);
	chip_mode = mdiobus_read(bus, addr, 0x12);
	dev_dbg(&phydev->mdio.dev, "got RTL8218B/RTL8214Fx chip mode %04x\n", chip_mode);

	mdiobus_write(bus, addr, RTL821x_EXT_PAGE_SELECT, oldxpage);
	mdiobus_write(bus, addr, RTL821x_PAGE_SELECT, oldpage);

	/* no values while reading the 5th port during 5-8th port detection of RTL8218B */
	if (!chip_mode)
		return PHY_IS_RTL8218B_E;

	chip_cfg_mode = (chip_mode >> 4) & 0xf;
	chip_mode &= 0xf;

	if (chip_mode == 0xd || chip_mode == 0xf)
		return PHY_IS_RTL8218B_E;

	if (chip_mode == 0x4 || chip_mode == 0x6)
		return PHY_IS_RTL8214FC;

	if (chip_mode != 0xc && chip_mode != 0xe)
		return PHY_IS_NOT_RTL821X;

	if (chip_cfg_mode == 0x4 || chip_cfg_mode == 0x6)
		return PHY_IS_RTL8214FC;

	return PHY_IS_RTL8214FB;
}

static int rtl8218b_ext_match_phy_device(struct phy_device *phydev,
					 const struct phy_driver *phydrv)
{
	return rtl821x_match_phy_device(phydev) == PHY_IS_RTL8218B_E;
}

static int rtl8214fc_match_phy_device(struct phy_device *phydev,
				      const struct phy_driver *phydrv)
{
	return rtl821x_match_phy_device(phydev) == PHY_IS_RTL8214FC;
}

static int rtl821x_read_page(struct phy_device *phydev)
{
	return __phy_read(phydev, RTL821x_PAGE_SELECT);
}

static int rtl821x_write_page(struct phy_device *phydev, int page)
{
	return __phy_write(phydev, RTL821x_PAGE_SELECT, page);
}

/* Paged access with the MDIO bus already locked, e.g. by phy_save_page() */
static int __rtl821x_read_paged(struct phy_device *phydev, int page, u32 regnum)
{
	int ret;

	ret = rtl821x_write_page(phydev, page);
	if (ret < 0)
		return ret;

	return __phy_read(phydev, regnum);
}

static int __rtl821x_write_paged(struct phy_device *phydev, int page, u32 regnum, u16 val)
{
	int ret;

	ret = rtl821x_write_page(phydev, page);
	if (ret < 0)
		return ret;

	return __phy_write(phydev, regnum, val);
}

static int __rtl821x_modify_paged(struct phy_device *phydev, int page, u32 regnum,
				  u16 mask, u16 set)
{
	int ret;

	ret = rtl821x_write_page(phydev, page);
	if (ret < 0)
		return ret;

	return __phy_modify(phydev, regnum, mask, set);
}

/* Like struct reg_sequence of regmap */
struct rtl821x_reg_sequence {
	u16 page;
	u16 reg;
	u16 val;
};

/* Like regmap_multi_reg_write(), with the MDIO bus already locked */
static int __rtl821x_multi_reg_write(struct phy_device *phydev,
				     const struct rtl821x_reg_sequence *regs, int num_regs)
{
	int ret;

	for (int i = 0; i < num_regs; i++) {
		ret = __rtl821x_write_paged(phydev, regs[i].page, regs[i].reg, regs[i].val);
		if (ret < 0)
			return ret;
	}

	return 0;
}

static bool __rtl8214fc_media_is_fibre(struct phy_device *phydev)
{
	struct phy_device *basephy = get_base_phy(phydev);
	static int regs[] = {16, 19, 20, 21};
	int reg = regs[phydev->mdio.addr & 3];
	int oldpage, oldxpage, val;

	oldpage = __phy_read(basephy, RTL821x_PAGE_SELECT);
	oldxpage = __phy_read(basephy, RTL821x_EXT_PAGE_SELECT);

	__phy_write(basephy, RTL821x_EXT_PAGE_SELECT, RTL821X_MEDIA_PAGE_INTERNAL);
	__phy_write(basephy, RTL821x_PAGE_SELECT, RTL821X_PAGE_PORT);
	val = __phy_read(basephy, reg);

	__phy_write(basephy, RTL821x_EXT_PAGE_SELECT, oldxpage);
	__phy_write(basephy, RTL821x_PAGE_SELECT, oldpage);

	return !(val & RTL8214FC_MEDIA_COPPER);
}

static bool rtl8214fc_media_is_fibre(struct phy_device *phydev)
{
	int ret;

	phy_lock_mdio_bus(phydev);
	ret = __rtl8214fc_media_is_fibre(phydev);
	phy_unlock_mdio_bus(phydev);

	return ret;
}

static void rtl8214fc_power_set(struct phy_device *phydev, int port, bool on)
{
	int page = port == PORT_FIBRE ? RTL821X_MEDIA_PAGE_FIBRE : RTL821X_MEDIA_PAGE_COPPER;
	int pdown = on ? 0 : BMCR_PDOWN;
	int oldpage, oldxpage;

	phydev_info(phydev, "power %s %s\n", on ? "on" : "off",
		    port == PORT_FIBRE ? "fibre" : "copper");

	/* Hold the bus lock for the whole sequence. On the base port, other ports
	 * change the page registers in between (__rtl8214fc_media_is_fibre()), and
	 * a stale oldxpage would leave the port stuck on the internal page.
	 */
	phy_lock_mdio_bus(phydev);
	oldxpage = __phy_read(phydev, RTL821x_EXT_PAGE_SELECT);
	oldpage = __phy_read(phydev, RTL821x_PAGE_SELECT);
	__phy_write(phydev, RTL821x_EXT_PAGE_SELECT, page);
	__phy_write(phydev, RTL821x_PAGE_SELECT, RTL821X_PAGE_POWER);
	__phy_modify(phydev, 0x10, BMCR_PDOWN, pdown);
	__phy_write(phydev, RTL821x_PAGE_SELECT, oldpage);
	__phy_write(phydev, RTL821x_EXT_PAGE_SELECT, oldxpage);
	phy_unlock_mdio_bus(phydev);
}

static int rtl8214fc_suspend(struct phy_device *phydev)
{
	rtl8214fc_power_set(phydev, PORT_TP, false);
	rtl8214fc_power_set(phydev, PORT_FIBRE, false);

	return 0;
}

static int rtl8214fc_resume(struct phy_device *phydev)
{
	bool set_fibre = rtl8214fc_media_is_fibre(phydev);

	rtl8214fc_power_set(phydev, PORT_TP, !set_fibre);
	rtl8214fc_power_set(phydev, PORT_FIBRE, set_fibre);

	return 0;
}

static void rtl8214fc_media_set(struct phy_device *phydev, bool set_fibre)
{
	struct phy_device *basephy = get_base_phy(phydev);
	int copper = set_fibre ? 0 : RTL8214FC_MEDIA_COPPER;
	static int regs[] = {16, 19, 20, 21};
	int reg = regs[phydev->mdio.addr & 3];
	int oldpage, oldxpage;

	phydev_info(phydev, "switch to %s\n", set_fibre ? "fibre" : "copper");

	/* Hold the bus lock for the same reason as in rtl8214fc_power_set() */
	phy_lock_mdio_bus(phydev);
	oldxpage = __phy_read(basephy, RTL821x_EXT_PAGE_SELECT);
	oldpage = __phy_read(basephy, RTL821x_PAGE_SELECT);
	__phy_write(basephy, RTL821x_EXT_PAGE_SELECT, RTL821X_MEDIA_PAGE_INTERNAL);
	__phy_write(basephy, RTL821x_PAGE_SELECT, RTL821X_PAGE_PORT);
	__phy_modify(basephy, reg, RTL8214FC_MEDIA_COPPER, copper);
	__phy_write(basephy, RTL821x_PAGE_SELECT, oldpage);
	__phy_write(basephy, RTL821x_EXT_PAGE_SELECT, oldxpage);
	phy_unlock_mdio_bus(phydev);

	if (!phydev->suspended) {
		rtl8214fc_power_set(phydev, PORT_TP, !set_fibre);
		rtl8214fc_power_set(phydev, PORT_FIBRE, set_fibre);
	}
}

static int rtl821x_set_tunable(struct phy_device *phydev,
			       struct ethtool_tunable *tuna, const void *data)
{
	u16 val;

	if (tuna->id != ETHTOOL_PHY_EDPD)
		return -EOPNOTSUPP;

	/* Link down power saving (ALDPS) of a copper port, on by default */
	switch (*(const u16 *)data) {
	case ETHTOOL_PHY_EDPD_DFLT_TX_MSECS:
		val = RTL821X_PHYCR1_ALDPS_ENABLE;
		break;
	case ETHTOOL_PHY_EDPD_DISABLE:
		val = 0;
		break;
	default:
		return -EINVAL;
	}

	return phy_modify_paged(phydev, RTL821X_PAGE_MAC, RTL821X_PHYCR1,
				RTL821X_PHYCR1_ALDPS_ENABLE, val);
}

static int rtl821x_get_tunable(struct phy_device *phydev,
			       struct ethtool_tunable *tuna, void *data)
{
	int val;

	if (tuna->id != ETHTOOL_PHY_EDPD)
		return -EOPNOTSUPP;

	val = phy_read_paged(phydev, RTL821X_PAGE_MAC, RTL821X_PHYCR1);
	if (val < 0)
		return val;

	*(u16 *)data = val & RTL821X_PHYCR1_ALDPS_ENABLE ?
		       ETHTOOL_PHY_EDPD_DFLT_TX_MSECS : ETHTOOL_PHY_EDPD_DISABLE;
	return 0;
}

static int rtl8214fc_set_tunable(struct phy_device *phydev,
				 struct ethtool_tunable *tuna, const void *data)
{
	/*
	 * The RTL8214FC driver usually detects insertion of SFP modules and automatically toggles
	 * between copper and fiber. There may be cases where the user wants to switch the port on
	 * demand. Usually ethtool offers to change the port of a multiport network card with
	 * "ethtool -s lan25 port fibre/tp" if the driver supports it. This does not work for
	 * attached phys. For more details see phy_ethtool_ksettings_set(). To avoid patching the
	 * kernel misuse the phy downshift tunable to offer that feature. For this use
	 * "ethtool --set-phy-tunable lan25 downshift on/off".
	 */
	if (tuna->id != ETHTOOL_PHY_DOWNSHIFT)
		return rtl821x_set_tunable(phydev, tuna, data);

	rtl8214fc_media_set(phydev, !rtl8214fc_media_is_fibre(phydev));
	return 0;
}

static int rtl8214fc_get_tunable(struct phy_device *phydev,
				 struct ethtool_tunable *tuna, void *data)
{
	if (tuna->id != ETHTOOL_PHY_DOWNSHIFT)
		return rtl821x_get_tunable(phydev, tuna, data);

	/* The media of the port, see rtl8214fc_set_tunable() */
	*(u8 *)data = rtl8214fc_media_is_fibre(phydev);
	return 0;
}

static int rtl8214fc_get_features(struct phy_device *phydev)
{
	int ret = 0;

	ret = genphy_read_abilities(phydev);
	if (ret)
		return ret;
	/*
	 * The RTL8214FC only advertises TP capabilities in the standard registers. This is
	 * independent from what fibre/copper combination is currently activated. For now just
	 * announce the superset of all possible features.
	 */
	linkmode_set_bit(ETHTOOL_LINK_MODE_1000baseX_Full_BIT, phydev->supported);
	linkmode_set_bit(ETHTOOL_LINK_MODE_100baseFX_Full_BIT, phydev->supported);
	linkmode_set_bit(ETHTOOL_LINK_MODE_FIBRE_BIT, phydev->supported);

	return 0;
}

/* Crossover state of a copper port, known only with link */
static int rtl821x_read_mdix(struct phy_device *phydev)
{
	int ret;

	phydev->mdix = ETH_TP_MDI_INVALID;
	if (!phydev->link)
		return 0;

	ret = phy_read_paged(phydev, RTL821X_PAGE_MAC, RTL_PHYSR);
	if (ret < 0)
		return ret;

	phydev->mdix = ret & RTL_PHYSR_MDI ? ETH_TP_MDI : ETH_TP_MDI_X;

	return 0;
}

static int rtl8214fc_read_status(struct phy_device *phydev)
{
	struct rtl8214fc_priv *priv = phydev->priv;
	bool changed;
	int ret;

	phydev->mdix = ETH_TP_MDI_INVALID;
	if (rtl8214fc_media_is_fibre(phydev)) {
		phydev->port = PORT_FIBRE;
		ret = genphy_c37_read_status(phydev, &changed);
	} else {
		phydev->port = PORT_TP;
		ret = genphy_read_status(phydev);
		if (!ret)
			ret = rtl821x_read_mdix(phydev);
	}

	/* Report a latched drop consumed by the recovery worker. */
	if (!ret && atomic_xchg(&priv->link_down_latched, 0))
		phydev->link = 0;

	return ret;
}

/*
 * RTL8214QF: quad 1000BASE-X fibre PHY with clause 37 registers, documented with a QSGMII
 * interface. Two of them can also share one XSGMII SerDes, as on the Acorid GLS7700-24F8G-4X: the
 * primary carries all eight ports to the switch, the secondary reaches it through the primary
 * (secondary SerDes S0 to primary S1). Each chip is described in a PHY package node; coupled chips
 * share one of eight ports, the secondary at its base address and the primary 4 above. Only that
 * setup is tested. Pages: 0x1xx SerDes S0, 0x3xx S1, 0x400-0x7ff the SerDes of ports 0-3.
 * Undocumented registers follow the vendor SDK.
 */
#define RTL8214QF_PORTS			4
#define RTL8214QF_PACKAGE_CHIPS		2
#define RTL8214QF_PACKAGE_PORTS		(RTL8214QF_PACKAGE_CHIPS * RTL8214QF_PORTS)

#define RTL8214QF_CHIP_MODE		0x11	/* page 0 */
#define   RTL8214QF_CHIP_MODE_MASK	GENMASK(3, 0)
#define   RTL8214QF_CHIP_MODE_SECONDARY	0xb
#define   RTL8214QF_CHIP_MODE_PRIMARY	0xd

/*
 * Write-only. The vendor SDK writes 6 to finish the setup of a chip; it also (re)trains the link
 * between coupled chips, which no SerDes reset does once the link failed to train.
 */
#define RTL8214QF_SDS_START		0x15	/* page 1 */
#define   RTL8214QF_SDS_START_ALL	0x6

#define RTL8214QF_PAGE_S0_STATUS	0x107
#define RTL8214QF_PAGE_S1_STATUS	0x307
#define RTL8214QF_SDS_STATUS		0x15
#define   RTL8214QF_SDS_STATUS_SYNC	GENMASK(8, 0)	/* all XSGMII channels in sync */

/* The link between coupled chips is in sync within about 100 ms of a start */
#define RTL8214QF_LINK_SYNC_POLL_US	(10 * USEC_PER_MSEC)
#define RTL8214QF_LINK_SYNC_TIMEOUT_US	(500 * USEC_PER_MSEC)

#define RTL8214QF_PAGE_FIBRE_CTRL	0x5
#define RTL8214QF_FIBRE_CTRL(port)	(0x14 + (port))
#define   RTL8214QF_FIBRE_CTRL_HOLD	BIT(14)

#define RTL8214QF_PAGE_S0_CTRL		0x180
#define RTL8214QF_S0_RESET		0x10
#define   RTL8214QF_S0_RESET_STEP1	0x0400
#define   RTL8214QF_S0_RESET_STEP2	0x0c00

#define RTL8214QF_PORT_PAGE(port, page)	(0x400 + (port) * 0x100 + (page))
#define RTL8214QF_PORT_RX_ERR_PAGE	0x04
#define RTL8214QF_PORT_RX_ERR		0x10
#define RTL8214QF_PORT_SDS_PAGE		0x80
#define RTL8214QF_PORT_SDS_CTRL		0x12
#define   RTL8214QF_PORT_SDS_RESET	BIT(10)
#define RTL8214QF_PORT_RX_PAGE		0x91
#define RTL8214QF_PORT_RX_CTRL		0x10
#define   RTL8214QF_PORT_RX_RESET	BIT(9)

/*
 * Net effect of the vendor SDK patch sequence, measured by register dumps after a cold power-on
 * and after the vendor firmware setup: the changes common to all chips, and those of a primary
 * only. Registers that ignore writes are left out. Without it autonegotiation never completes.
 */
static const struct rtl821x_reg_sequence rtl8214qf_init_common[] = {
	{ 0x000, 23, 0x2000 }, { 0x001, 17, 0x0001 }, { 0x001, 22, 0x5800 },
	{ 0x103, 20, 0xc000 }, { 0x17c, 18, 0x0016 }, { 0x184, 16, 0xe150 },
	{ 0x184, 18, 0x1ca4 }, { 0x184, 19, 0x4612 }, { 0x184, 21, 0x420d },
	{ 0x189, 20, 0x2527 }, { 0x18b, 16, 0x3e48 }, { 0x18b, 22, 0x7ffa },
	{ 0x18d, 17, 0xffd0 }, { 0x18d, 19, 0x7c17 }, { 0x18d, 20, 0x002d },
	{ 0x18e, 20, 0x8389 }, { 0x18e, 21, 0x3f89 }, { 0x196, 20, 0x8294 },
	{ 0x196, 21, 0x3e94 }, { 0x1a8, 19, 0xf000 }, { 0x1a9, 23, 0xbfdf },
	{ 0x1aa, 18, 0x2100 }, { 0x1aa, 20, 0x1378 }, { 0x1ab, 22, 0x07fa },
	{ 0x1ac, 18, 0x114f }, { 0x1ac, 21, 0x787c }, { 0x1ae, 20, 0x8294 },
	{ 0x1ae, 21, 0x3e94 }, { 0x1af, 16, 0x8107 }, { 0x1af, 17, 0x8107 },
	{ 0x1af, 21, 0x0019 }, { 0x1af, 22, 0xf0e0 }, { 0x1b9, 20, 0x2527 },
	{ 0x1bb, 16, 0x3e48 }, { 0x1bb, 22, 0x7ffa }, { 0x1bd, 17, 0xffd0 },
	{ 0x1bd, 19, 0x7c17 }, { 0x1bd, 20, 0x002d }, { 0x1be, 20, 0x8389 },
	{ 0x1be, 21, 0x3f89 }, { 0x384, 21, 0x420d }, { 0x38e, 20, 0x8389 },
	{ 0x38e, 21, 0x3f89 }, { 0x396, 20, 0x8294 }, { 0x396, 21, 0x3e94 },
	{ 0x3a8, 19, 0xf000 }, { 0x3a9, 23, 0xbfdf }, { 0x3aa, 18, 0x2100 },
	{ 0x3aa, 20, 0x1378 }, { 0x3ab, 22, 0x07fa }, { 0x3ac, 18, 0x114f },
	{ 0x3ac, 21, 0x787c }, { 0x3ae, 20, 0x8294 }, { 0x3ae, 21, 0x3e94 },
	{ 0x3af, 16, 0x8107 }, { 0x3af, 17, 0x8107 }, { 0x3af, 21, 0x0019 },
	{ 0x3af, 22, 0xf0e0 }, { 0x3be, 20, 0x8389 }, { 0x3be, 21, 0x3f89 },
	{ 0x400, 16, 0x1503 }, { 0x400, 20, 0x074d }, { 0x488, 19, 0x5cd8 },
	{ 0x489, 20, 0xe002 }, { 0x490, 19, 0x5cd8 }, { 0x491, 20, 0xe002 },
	{ 0x500, 16, 0x1503 }, { 0x500, 20, 0x074d }, { 0x588, 19, 0x5cd8 },
	{ 0x589, 20, 0xe002 }, { 0x590, 19, 0x5cd8 }, { 0x591, 20, 0xe002 },
	{ 0x600, 16, 0x1503 }, { 0x600, 20, 0x074d }, { 0x688, 19, 0x5cd8 },
	{ 0x689, 20, 0xe002 }, { 0x690, 19, 0x5cd8 }, { 0x691, 20, 0xe002 },
	{ 0x700, 16, 0x1503 }, { 0x700, 20, 0x074d }, { 0x788, 19, 0x5cd8 },
	{ 0x789, 20, 0xe002 }, { 0x790, 19, 0x5cd8 }, { 0x791, 20, 0xe002 },
};

static const struct rtl821x_reg_sequence rtl8214qf_init_primary[] = {
	{ 0x389, 20, 0x2527 }, { 0x38b, 16, 0x3e48 }, { 0x38b, 22, 0x7ffa },
	{ 0x38d, 17, 0xffd0 }, { 0x38d, 19, 0x7c17 }, { 0x38d, 20, 0x002d },
	{ 0x3b9, 20, 0x2527 }, { 0x3bb, 16, 0x3e48 }, { 0x3bb, 22, 0x7ffa },
	{ 0x3bd, 17, 0xffd0 }, { 0x3bd, 19, 0x7c17 }, { 0x3bd, 20, 0x002d },
};

/* Vendor SDK phy_8214qf_fiberRx_reset(); releases the reset and hold also on errors */
static int __rtl8214qf_fibre_rx_reset(struct phy_device *base, int port)
{
	int rx_page = RTL8214QF_PORT_PAGE(port, RTL8214QF_PORT_RX_PAGE);
	int ctrl, ret, err;

	ctrl = __rtl821x_read_paged(base, RTL8214QF_PAGE_FIBRE_CTRL, RTL8214QF_FIBRE_CTRL(port));
	if (ctrl < 0)
		return ctrl;

	/* The hold is only ever set here */
	ctrl &= ~RTL8214QF_FIBRE_CTRL_HOLD;

	ret = __rtl821x_write_paged(base, RTL8214QF_PAGE_FIBRE_CTRL, RTL8214QF_FIBRE_CTRL(port),
				    ctrl | RTL8214QF_FIBRE_CTRL_HOLD);
	if (!ret)
		ret = __rtl821x_modify_paged(base, rx_page, RTL8214QF_PORT_RX_CTRL, 0,
					     RTL8214QF_PORT_RX_RESET);

	/* A failed write may still have taken effect */
	err = __rtl821x_modify_paged(base, rx_page, RTL8214QF_PORT_RX_CTRL,
				     RTL8214QF_PORT_RX_RESET, 0);
	if (!ret)
		ret = err;

	err = __rtl821x_write_paged(base, RTL8214QF_PAGE_FIBRE_CTRL, RTL8214QF_FIBRE_CTRL(port),
				    ctrl);
	if (!ret)
		ret = err;
	if (ret < 0)
		return ret;

	return __rtl821x_write_paged(base, RTL8214QF_PORT_PAGE(port, RTL8214QF_PORT_RX_ERR_PAGE),
				     RTL8214QF_PORT_RX_ERR, 0);
}

/* Vendor SDK reset of SerDes S0; released also on errors */
static int __rtl8214qf_s0_reset(struct phy_device *base)
{
	int ret, err;

	ret = __rtl821x_write_paged(base, RTL8214QF_PAGE_S0_CTRL, RTL8214QF_S0_RESET,
				    RTL8214QF_S0_RESET_STEP1);
	if (!ret)
		ret = __rtl821x_write_paged(base, RTL8214QF_PAGE_S0_CTRL, RTL8214QF_S0_RESET,
					    RTL8214QF_S0_RESET_STEP2);

	err = __rtl821x_write_paged(base, RTL8214QF_PAGE_S0_CTRL, RTL8214QF_S0_RESET, 0);
	if (!ret)
		ret = err;

	return ret;
}

/* Vendor SDK _phy_8214qf_serdes_reset(); released also on errors */
static int __rtl8214qf_port_sds_reset(struct phy_device *base, int port)
{
	int page = RTL8214QF_PORT_PAGE(port, RTL8214QF_PORT_SDS_PAGE);
	int ret, err;

	ret = __rtl821x_modify_paged(base, page, RTL8214QF_PORT_SDS_CTRL, 0,
				     RTL8214QF_PORT_SDS_RESET);
	if (!ret)
		usleep_range(1000, 2000);

	err = __rtl821x_modify_paged(base, page, RTL8214QF_PORT_SDS_CTRL,
				     RTL8214QF_PORT_SDS_RESET, 0);
	if (!ret)
		ret = err;
	if (ret < 0)
		return ret;

	return __rtl8214qf_fibre_rx_reset(base, port);
}

static int __rtl8214qf_start(struct phy_device *chip)
{
	return __rtl821x_write_paged(chip, 1, RTL8214QF_SDS_START, RTL8214QF_SDS_START_ALL);
}

static int __rtl8214qf_chip_mode(struct phy_device *chip)
{
	int mode = __rtl821x_read_paged(chip, RTL8XXX_PAGE_MAIN, RTL8214QF_CHIP_MODE);

	return mode < 0 ? mode : FIELD_GET(RTL8214QF_CHIP_MODE_MASK, mode);
}

static int __rtl8214qf_chip_init(struct phy_device *chip, int mode)
{
	int ret;

	ret = __rtl821x_multi_reg_write(chip, rtl8214qf_init_common,
					ARRAY_SIZE(rtl8214qf_init_common));
	if (ret < 0)
		return ret;

	if (mode != RTL8214QF_CHIP_MODE_SECONDARY) {
		ret = __rtl821x_multi_reg_write(chip, rtl8214qf_init_primary,
						ARRAY_SIZE(rtl8214qf_init_primary));
		if (ret < 0)
			return ret;
	}

	ret = __rtl8214qf_s0_reset(chip);
	if (ret < 0)
		return ret;

	ret = __rtl8214qf_start(chip);
	if (ret < 0)
		return ret;

	for (int port = 0; port < RTL8214QF_PORTS; port++) {
		ret = __rtl8214qf_port_sds_reset(chip, port);
		if (ret < 0)
			return ret;
	}

	return 0;
}

/* Powers @ports of the package of @base down; @down records those it has powered down */
static int __rtl8214qf_ports_power_down(struct phy_device *base, unsigned long ports,
					unsigned long *down)
{
	unsigned int port;
	int ret;

	for_each_set_bit(port, &ports, RTL8214QF_PACKAGE_PORTS) {
		ret = __mdiobus_modify_changed(base->mdio.bus, base->mdio.addr + port, MII_BMCR,
					       BMCR_PDOWN, BMCR_PDOWN);
		if (ret < 0)
			return ret;
		if (ret)
			*down |= BIT(port);
	}

	return 0;
}

static int __rtl8214qf_ports_power_up(struct phy_device *base, unsigned long down)
{
	unsigned int port;
	int ret = 0, err;

	for_each_set_bit(port, &down, RTL8214QF_PACKAGE_PORTS) {
		err = __mdiobus_modify(base->mdio.bus, base->mdio.addr + port, MII_BMCR,
				       BMCR_PDOWN, 0);
		if (!ret)
			ret = err;
	}

	return ret;
}

/* Returns 1 if both ends of the link between coupled chips are in sync, 0 if not, or an error */
static int __rtl8214qf_link_synced(struct phy_device *secondary, struct phy_device *primary)
{
	int s0, s1;

	s0 = __rtl821x_read_paged(secondary, RTL8214QF_PAGE_S0_STATUS, RTL8214QF_SDS_STATUS);
	if (s0 < 0)
		return s0;

	s1 = __rtl821x_read_paged(primary, RTL8214QF_PAGE_S1_STATUS, RTL8214QF_SDS_STATUS);
	if (s1 < 0)
		return s1;

	return (s0 & s1 & RTL8214QF_SDS_STATUS_SYNC) == RTL8214QF_SDS_STATUS_SYNC;
}

/* Returns 1 once the link between coupled chips is in sync, 0 if it is not in time, or an error */
static int __rtl8214qf_link_wait(struct phy_device *secondary, struct phy_device *primary)
{
	int ret, synced;

	ret = read_poll_timeout(__rtl8214qf_link_synced, synced, synced != 0,
				RTL8214QF_LINK_SYNC_POLL_US, RTL8214QF_LINK_SYNC_TIMEOUT_US, false,
				secondary, primary);

	return ret == -ETIMEDOUT ? 0 : ret ?: synced;
}

struct rtl8214qf_chip {
	struct phy_device *phydev;	/* its first port */
	int mode;
};

/*
 * Sets up the chips of the package of @base. Coupled chips, a secondary and a primary, are set up
 * with the ports of the package powered down, as their link only trains reliably while no port
 * receives a signal.
 */
static int __rtl8214qf_setup(struct phy_device *base)
{
	struct rtl821x_shared_priv *shared_priv = phy_package_get_priv(base);
	struct rtl8214qf_chip chips[RTL8214QF_PACKAGE_CHIPS] = { { .phydev = base } };
	unsigned long down = 0;
	int n = 1, ret, err;
	bool coupled;

	/* The secondary of coupled chips is at the base, the primary 4 ports above */
	if (shared_priv->ports & GENMASK(RTL8214QF_PACKAGE_PORTS - 1, RTL8214QF_PORTS)) {
		if (!(shared_priv->ports & BIT(RTL8214QF_PORTS))) {
			phydev_err(base, "first port of the second RTL8214QF of the package is missing\n");
			return -ENODEV;
		}

		chips[1].phydev = get_package_phy(base, RTL8214QF_PORTS);
		n = 2;
	}

	for (int i = 0; i < n; i++) {
		ret = __rtl8214qf_chip_mode(chips[i].phydev);
		if (ret < 0)
			goto out;
		chips[i].mode = ret;
	}

	coupled = n == RTL8214QF_PACKAGE_CHIPS &&
		  chips[0].mode == RTL8214QF_CHIP_MODE_SECONDARY &&
		  chips[1].mode == RTL8214QF_CHIP_MODE_PRIMARY;
	if (n == RTL8214QF_PACKAGE_CHIPS && !coupled)
		phydev_warn(base, "RTL8214QF chip modes %#x and %#x are not of coupled chips\n",
			    chips[0].mode, chips[1].mode);

	if (coupled) {
		ret = __rtl8214qf_ports_power_down(base, shared_priv->ports, &down);
		if (ret)
			goto out;
	}

	for (int i = 0; i < n; i++) {
		ret = __rtl8214qf_chip_init(chips[i].phydev, chips[i].mode);
		if (ret)
			goto out;
	}

	if (coupled) {
		ret = __rtl8214qf_link_wait(chips[0].phydev, chips[1].phydev);
		if (ret < 0)
			goto out;
		if (!ret)
			phydev_err(base, "RTL8214QF pair link did not train\n");
	}
	ret = 0;

out:
	/* Leave the chips at page 0, where phylib expects their registers */
	for (int i = 0; i < n; i++) {
		err = rtl821x_write_page(chips[i].phydev, RTL8XXX_PAGE_MAIN);
		if (!ret)
			ret = err;
	}

	err = __rtl8214qf_ports_power_up(base, down);
	if (!ret)
		ret = err;

	return ret;
}

/* The fibre side of a port runs 1000BASE-X only; a module may support faster modes too */
static int rtl8214qf_sfp_insert(void *upstream, const struct sfp_eeprom_id *id)
{
	struct phy_device *phydev = upstream;
	const struct sfp_module_caps *caps = sfp_get_module_caps(phydev->sfp_bus);

	if (!linkmode_test_bit(ETHTOOL_LINK_MODE_1000baseX_Full_BIT, caps->link_modes)) {
		phydev_err(phydev, "SFP module without 1000BASE-X is not supported\n");
		return -EINVAL;
	}

	/* phylink sets the module rate only for cages it drives; 1000BASE-X signals at 1.25 GBd */
	sfp_upstream_set_signal_rate(phydev->sfp_bus, 1250);

	return 0;
}

static const struct sfp_upstream_ops rtl8214qf_sfp_ops = {
	.attach = phy_sfp_attach,
	.detach = phy_sfp_detach,
	.module_insert = rtl8214qf_sfp_insert,
};

static int rtl8214qf_probe(struct phy_device *phydev)
{
	int ret;

	ret = rtl821x_package_join(phydev, RTL8214QF_PACKAGE_PORTS, true);
	if (ret)
		return ret;

	phydev->port = PORT_FIBRE;

	return phy_sfp_probe(phydev, &rtl8214qf_sfp_ops);
}

/*
 * The chips of a package are set up once, through its first port, under one bus lock. Only success
 * is recorded, so the next port retries after an error. The chips must not be reset later on.
 */
static int rtl8214qf_config_init(struct phy_device *phydev)
{
	struct rtl821x_shared_priv *shared_priv = phy_package_get_priv(phydev);
	struct phy_device *base = get_base_phy(phydev);
	int ret = 0;

	if (!base || base->shared != phydev->shared) {
		phydev_err(phydev, "first port of the RTL8214QF package is missing\n");
		return -ENODEV;
	}

	phy_lock_mdio_bus(phydev);
	if (!shared_priv->setup_done) {
		ret = __rtl8214qf_setup(base);
		if (ret)
			phydev_err(phydev, "RTL8214QF setup failed: %d\n", ret);
		shared_priv->setup_done = !ret;
	}
	phy_unlock_mdio_bus(phydev);

	return ret;
}

static int rtl8214qf_get_features(struct phy_device *phydev)
{
	linkmode_set_bit(ETHTOOL_LINK_MODE_1000baseX_Full_BIT, phydev->supported);
	linkmode_set_bit(ETHTOOL_LINK_MODE_Autoneg_BIT, phydev->supported);
	linkmode_set_bit(ETHTOOL_LINK_MODE_FIBRE_BIT, phydev->supported);
	linkmode_set_bit(ETHTOOL_LINK_MODE_Pause_BIT, phydev->supported);
	linkmode_set_bit(ETHTOOL_LINK_MODE_Asym_Pause_BIT, phydev->supported);

	return 0;
}

static int rtl8214qf_read_status(struct phy_device *phydev)
{
	bool changed;

	return genphy_c37_read_status(phydev, &changed);
}

/* Returns 1 if the crossover mode of the copper side changed, 0 if not, or an error */
static int rtl821x_config_mdix(struct phy_device *phydev)
{
	u16 val;

	switch (phydev->mdix_ctrl) {
	case ETH_TP_MDI:
		val = RTL821X_PHYCR1_MDI_MANUAL | RTL821X_PHYCR1_MDI;
		break;
	case ETH_TP_MDI_X:
		val = RTL821X_PHYCR1_MDI_MANUAL;
		break;
	case ETH_TP_MDI_AUTO:
		val = 0;
		break;
	default:
		return 0;
	}

	return phy_modify_paged_changed(phydev, RTL821X_PAGE_MAC, RTL821X_PHYCR1,
					RTL821X_PHYCR1_MDI_MANUAL | RTL821X_PHYCR1_MDI, val);
}

static int rtl821x_config_aneg(struct phy_device *phydev)
{
	int ret;

	ret = rtl821x_config_mdix(phydev);
	if (ret < 0)
		return ret;

	return __genphy_config_aneg(phydev, ret);
}

static int rtl8214fc_config_aneg(struct phy_device *phydev)
{
	if (rtl8214fc_media_is_fibre(phydev)) {
		if (linkmode_test_bit(ETHTOOL_LINK_MODE_100baseT_Full_BIT, phydev->advertising)) {
			linkmode_clear_bit(ETHTOOL_LINK_MODE_100baseT_Full_BIT, phydev->advertising);
			linkmode_set_bit(ETHTOOL_LINK_MODE_100baseFX_Full_BIT, phydev->advertising);
		}
		return genphy_c37_config_aneg(phydev);
	}

	return rtl821x_config_aneg(phydev);
}

/*
 * The RTL821x keep the EEE registers of clause 45 also in pages, which the bus accesses like
 * any other. Through clause 45 the RTL8214FC does not report its 1000BASE-T ability.
 */
static int rtl821x_read_mmd(struct phy_device *phydev, int devnum, u16 regnum)
{
	int oldpage, page, ret, err;
	u32 reg;

	if (devnum == MDIO_MMD_PCS && regnum == MDIO_PCS_EEE_ABLE) {
		page = RTL821X_PAGE_EEE_ABLE;
		reg = RTL821X_EEE_ABLE;
	} else if (devnum == MDIO_MMD_AN && regnum == MDIO_AN_EEE_ADV) {
		page = RTL821X_PAGE_EEE_ADV;
		reg = RTL821X_EEE_ADV;
	} else if (devnum == MDIO_MMD_AN && regnum == MDIO_AN_EEE_LPABLE) {
		page = RTL821X_PAGE_EEE_ADV;
		reg = RTL821X_EEE_LPABLE;
	} else {
		return -EOPNOTSUPP;
	}

	oldpage = rtl821x_read_page(phydev);
	if (oldpage < 0)
		return oldpage;

	ret = __rtl821x_read_paged(phydev, page, reg);
	err = rtl821x_write_page(phydev, oldpage);

	return ret < 0 || err >= 0 ? ret : err;
}

static int rtl821x_write_mmd(struct phy_device *phydev, int devnum, u16 regnum, u16 val)
{
	int oldpage, ret, err;

	/* The ability and the link partner ability are read only */
	if (devnum != MDIO_MMD_AN || regnum != MDIO_AN_EEE_ADV)
		return -EOPNOTSUPP;

	oldpage = rtl821x_read_page(phydev);
	if (oldpage < 0)
		return oldpage;

	ret = __rtl821x_write_paged(phydev, RTL821X_PAGE_EEE_ADV, RTL821X_EEE_ADV, val);
	err = rtl821x_write_page(phydev, oldpage);

	return ret < 0 || err >= 0 ? ret : err;
}

static int rtl8214fc_read_mmd(struct phy_device *phydev, int devnum, u16 regnum)
{
	if (__rtl8214fc_media_is_fibre(phydev))
		return -EOPNOTSUPP;

	return rtl821x_read_mmd(phydev, devnum, regnum);
}

static int rtl8214fc_write_mmd(struct phy_device *phydev, int devnum, u16 regnum, u16 val)
{
	if (__rtl8214fc_media_is_fibre(phydev))
		return -EOPNOTSUPP;

	return rtl821x_write_mmd(phydev, devnum, regnum, val);
}

static int rtl8214fc_sfp_insert(void *upstream, const struct sfp_eeprom_id *id)
{
	struct phy_device *phydev = upstream;
	const struct sfp_module_caps *caps;
	phy_interface_t iface;

	caps = sfp_get_module_caps(phydev->sfp_bus);
	iface = sfp_select_interface(phydev->sfp_bus, caps->link_modes);

	phydev_info(phydev, "%s SFP module inserted\n", phy_modes(iface));

	rtl8214fc_media_set(phydev, true);

	return 0;
}

static void rtl8214fc_fibre_rx_work(struct work_struct *work)
{
	struct rtl8214fc_priv *priv = container_of(work, struct rtl8214fc_priv,
						   fibre_rx_work.work);
	int oldpage, oldxpage = -1, err, ret = 0;
	struct phy_device *phydev = priv->phydev;

	oldpage = phy_save_page(phydev);
	if (oldpage < 0 || !__rtl8214fc_media_is_fibre(phydev))
		goto restore;

	oldxpage = __phy_read(phydev, RTL821x_EXT_PAGE_SELECT);
	if (oldxpage < 0) {
		ret = oldxpage;
		goto restore;
	}

	ret = __phy_read(phydev, MII_BMSR);
	if (ret < 0 || (ret & BMSR_LSTATUS))
		goto restore;

	/* Preserve the latched low for phylib */
	atomic_set(&priv->link_down_latched, 1);

	ret = __phy_read(phydev, MII_BMSR);
	if (ret < 0 || (ret & BMSR_LSTATUS))
		goto restore;

	ret = __phy_write(phydev, RTL821x_EXT_PAGE_SELECT, RTL821X_MEDIA_PAGE_FIBRE);
	if (ret < 0)
		goto restore;

	ret = rtl821x_write_page(phydev, RTL8214FC_FIBRE_RX_PAGE);
	if (ret < 0)
		goto restore;

	ret = __phy_set_bits(phydev, RTL8214FC_FIBRE_RX_CTRL, RTL8214FC_FIBRE_RX_RESET);
	msleep(100);
	err = __phy_clear_bits(phydev, RTL8214FC_FIBRE_RX_CTRL, RTL8214FC_FIBRE_RX_RESET);
	if (!ret)
		ret = err;
restore:
	if (oldxpage >= 0) {
		err = __phy_write(phydev, RTL821x_EXT_PAGE_SELECT, oldxpage);
		if (ret >= 0)
			ret = err;
	}
	ret = phy_restore_page(phydev, oldpage, ret);
	if (ret < 0)
		phydev_warn(phydev, "fiber RX recovery failed: %d\n", ret);
}

static void rtl8214fc_cancel_fibre_rx_work(void *data)
{
	struct rtl8214fc_priv *priv = data;

	cancel_delayed_work_sync(&priv->fibre_rx_work);
}

static void rtl8214fc_sfp_link_up(void *upstream)
{
	struct phy_device *phydev = upstream;
	struct rtl8214fc_priv *priv = phydev->priv;

	mod_delayed_work(system_power_efficient_wq, &priv->fibre_rx_work,
			 msecs_to_jiffies(500));
}

static void rtl8214fc_sfp_link_down(void *upstream)
{
	struct phy_device *phydev = upstream;

	rtl8214fc_cancel_fibre_rx_work(phydev->priv);
}

static void rtl8214fc_sfp_detach(void *upstream, struct sfp_bus *bus)
{
	rtl8214fc_sfp_link_down(upstream);
	phy_sfp_detach(upstream, bus);
}

static void rtl8214fc_sfp_remove(void *upstream)
{
	struct phy_device *phydev = upstream;

	rtl8214fc_sfp_link_down(upstream);
	rtl8214fc_media_set(phydev, false);
}

static const struct sfp_upstream_ops rtl8214fc_sfp_ops = {
	.attach = phy_sfp_attach,
	.detach = rtl8214fc_sfp_detach,
	.link_up = rtl8214fc_sfp_link_up,
	.link_down = rtl8214fc_sfp_link_down,
	.module_insert = rtl8214fc_sfp_insert,
	.module_remove = rtl8214fc_sfp_remove,
};

static int rtl8214c_phy_probe(struct phy_device *phydev)
{
	return rtl821x_package_join(phydev, 4, false);
}

static int rtl8218x_phy_probe(struct phy_device *phydev)
{
	return rtl821x_package_join(phydev, 8, false);
}

static int rtl8218b_phy_probe(struct phy_device *phydev)
{
	phydev->mdix_ctrl = ETH_TP_MDI_AUTO;

	return rtl8218x_phy_probe(phydev);
}

static int rtl821x_config_init(struct phy_device *phydev)
{
	/* Disable PHY-mode EEE so LPI is passed to the MAC */
	phy_modify_paged(phydev, RTL821X_PAGE_MAC, RTL821X_PHYCR2,
			 RTL821X_PHYCR2_PHY_EEE_ENABLE, 0);

	return 0;
}

static int rtl8218e_config_init(struct phy_device *phydev)
{
	int oldpage, oldxpage, val;
	bool is_xsgmii;

	rtl821x_config_init(phydev);

	phy_lock_mdio_bus(phydev);
	if (!phy_package_init_once(phydev))
		goto unlock;

	oldpage = __phy_package_read(phydev, 0, RTL821x_PAGE_SELECT);
	oldxpage = __phy_package_read(phydev, 0, RTL821x_EXT_PAGE_SELECT);

	__phy_package_write(phydev, 0, RTL821x_EXT_PAGE_SELECT, RTL821X_MEDIA_PAGE_INTERNAL);
	__phy_package_write(phydev, 0, RTL821x_PAGE_SELECT, 0x260);
	is_xsgmii = (__phy_package_read(phydev, 0, 0x12) & 0xf0) == 0xb0;

	/* QSGMII configuration is currently not supported. */
	if (!is_xsgmii)
		goto restore;

	/* Apply the minimal vendor XSGMII configuration, undocumented magic. */
	__phy_package_write(phydev, 0, RTL821x_PAGE_SELECT, 0x4b8);
	__phy_package_write(phydev, 0, 0x10, 0x8714);
	__phy_package_write(phydev, 0, 0x12, 0x7230);
	__phy_package_write(phydev, 0, RTL821x_PAGE_SELECT, 0x4be);
	__phy_package_write(phydev, 0, 0x16, 0x1000);
	__phy_package_write(phydev, 0, RTL821x_PAGE_SELECT, 0x4bf);
	__phy_package_write(phydev, 0, 0x11, 0x7000);
	__phy_package_write(phydev, 0, 0x16, 0x0042);
	__phy_package_write(phydev, 0, RTL821x_PAGE_SELECT, 0x4ba);
	__phy_package_write(phydev, 0, 0x14, 0x9d04);

	/* Reset SerDes 0. */
	__phy_package_write(phydev, 0, RTL821x_PAGE_SELECT, 0x400);
	__phy_package_write(phydev, 0, 0x10, 0x1700);
	__phy_package_write(phydev, 0, 0x10, 0x1703);

	/* Disable XSGMII autonegotiation on both MAC-side channel groups. */
	val = __phy_package_read(phydev, 0, 0x12);
	__phy_package_write(phydev, 0, 0x12, (val & ~GENMASK(9, 8)) | BIT(8));
	__phy_package_write(phydev, 0, RTL821x_PAGE_SELECT, 0x500);
	val = __phy_package_read(phydev, 0, 0x12);
	__phy_package_write(phydev, 0, 0x12, (val & ~GENMASK(9, 8)) | BIT(8));

restore:
	__phy_package_write(phydev, 0, RTL821x_EXT_PAGE_SELECT, oldxpage);
	__phy_package_write(phydev, 0, RTL821x_PAGE_SELECT, oldpage);
unlock:
	phy_unlock_mdio_bus(phydev);

	return 0;
}

/*
 * Reads what the chip is. Only before its first setup: a later one can catch the chip in the reset
 * it recovers from, where it returns garbage. Expects the MDIO bus locked and the internal media
 * page selected.
 */
static int __rtl8218d_chip_identify(struct phy_device *base)
{
	struct rtl821x_shared_priv *shared_priv = phy_package_get_priv(base);
	int chip_info, mode;

	chip_info = __rtl821x_read_paged(base, RTL8218D_PAGE_CHIP_INFO, RTL8218D_CHIP_INFO);
	if (chip_info < 0)
		return chip_info;

	mode = __rtl821x_read_paged(base, 0x260, 0x12);
	if (mode < 0)
		return mode;

	shared_priv->rev = FIELD_GET(RTL8218D_CHIP_INFO_REV, chip_info);
	shared_priv->is_qsgmii = (mode & 0xf0) == 0xd0;

	pr_info("RTL8218D (chip_id=%lu, rev_id=%u) on port %d running in %s mode\n",
		FIELD_GET(RTL8218D_CHIP_INFO_ID, chip_info), shared_priv->rev, base->mdio.addr,
		shared_priv->is_qsgmii ? "QSGMII" : "XSGMII");

	return 0;
}

/*
 * The RTL8218D has two MAC (aka SoC side) operation modes. Either dual QSGMII or single XSGMII
 * (Realtek proprietary) link. The mode is usually configured via strapping pins CHIP_MODE1/2.
 * For the moment offer a configuration that at least works for RTL93xx devices. This sequence
 * even "revives" a PHY that has been hard reset with
 *
 *	phy_write(phydev, 0x1e, 0x8);
 *	phy_write_paged(phydev, 0x262, 0x10, 0x1);
 *
 * Expects the MDIO bus locked and the internal media page selected.
 */
static int __rtl8218d_chip_init(struct phy_device *base)
{
	struct rtl821x_shared_priv *shared_priv = phy_package_get_priv(base);
	int ret;

	if (shared_priv->is_qsgmii) {
		for (int sds = 0; sds < 2; sds++) {
			/* unknown amplification value */
			ret = __rtl821x_modify_paged(base, 0x4a8 + sds * 0x100, 0x12, BIT(3), 0);
			if (ret < 0)
				return ret;
			/* main amplification */
			ret = __rtl821x_modify_paged(base, 0x4ab + sds * 0x100, 0x16, 0x3e0, 0x1e0);
			if (ret < 0)
				return ret;
			/* unknown LCCMU value */
			ret = __rtl821x_write_paged(base, 0x4ac + sds * 0x100, 0x15, 0x4380);
			if (ret < 0)
				return ret;
		}
	} else {
		/* serdes 0/1 disable auto negotiation */
		ret = __rtl821x_modify_paged(base, 0x400, 0x12, 0, BIT(8));
		if (ret < 0)
			return ret;
		ret = __rtl821x_modify_paged(base, 0x500, 0x12, 0, BIT(8));
		if (ret < 0)
			return ret;
		/* unknown eye configuration */
		ret = __rtl821x_modify_paged(base, 0x4b8, 0x12, BIT(3), 0);
		if (ret < 0)
			return ret;
	}

	/* reset serdes 0 */
	ret = __rtl821x_write_paged(base, 0x400, 0x10, 0x1700);
	if (ret < 0)
		return ret;
	ret = __rtl821x_write_paged(base, 0x400, 0x10, 0x1703);
	if (ret < 0)
		return ret;

	/* reset serdes 1 */
	ret = __rtl821x_write_paged(base, 0x500, 0x10, 0x1400);
	if (ret < 0)
		return ret;

	return __rtl821x_write_paged(base, 0x500, 0x10, 0x1403);
}

/* Returns 1 if the setup of the chip is in place, 0 if a reset has undone it, or an error */
static int __rtl8218d_setup_kept(struct phy_device *base)
{
	int ret;

	ret = __rtl821x_read_paged(base, RTL8218D_PAGE_SDS0, RTL8218D_SDS_CTRL);

	return ret < 0 ? ret : !!(ret & RTL8218D_SDS_CTRL_SETUP);
}

/*
 * Sets the chip up unless its setup is in place; the next attempt retries after an error. The ports
 * of a chip that has been reset are marked to set up again. A chip whose first setup does not stick
 * cannot be told from a reset one, so it is set up only once. Expects the MDIO bus locked and the
 * internal media page selected.
 */
static int __rtl8218d_setup(struct phy_device *base)
{
	struct rtl821x_shared_priv *shared_priv = phy_package_get_priv(base);
	unsigned int port;
	int ret;

	if (shared_priv->setup_done) {
		if (!shared_priv->watch)
			return 0;

		ret = __rtl8218d_setup_kept(base);
		if (ret)
			return min(ret, 0);

		shared_priv->setup_done = false;
		shared_priv->setup_lost = true;
	}

	if (!shared_priv->setup_lost) {
		ret = __rtl8218d_chip_identify(base);
		if (ret)
			return ret;
	}

	ret = __rtl8218d_chip_init(base);
	if (ret)
		return ret;

	if (shared_priv->setup_lost) {
		phydev_warn(base, "RTL8218D has been reset, set it up again\n");
		shared_priv->setup_lost = false;
		for_each_set_bit(port, &shared_priv->ports, 8)
			set_bit(port, &shared_priv->reinit);
	} else {
		ret = __rtl8218d_setup_kept(base);
		if (ret < 0)
			return ret;
		if (!ret)
			phydev_warn(base, "RTL8218D setup does not stick, not watched for a reset\n");
		shared_priv->watch = ret;
	}
	shared_priv->setup_done = true;

	return 0;
}

/*
 * __rtl8218d_setup() through the first port of the chip, under one bus lock. The pages are set and
 * not restored: what a chip in reset returns must not be written back.
 */
static int rtl8218d_setup(struct phy_device *base)
{
	int ret, err;

	phy_lock_mdio_bus(base);
	ret = __phy_write(base, RTL821x_EXT_PAGE_SELECT, RTL821X_MEDIA_PAGE_INTERNAL);
	if (!ret)
		ret = __rtl8218d_setup(base);

	err = __phy_write(base, RTL821x_EXT_PAGE_SELECT, RTL821X_MEDIA_PAGE_AUTO);
	if (!ret)
		ret = err;

	err = rtl821x_write_page(base, RTL8XXX_PAGE_MAIN);
	if (!ret)
		ret = err;
	phy_unlock_mdio_bus(base);

	return ret;
}

/*
 * A reset of the chip leaves its ports powered down and its MAC side without the setup, so they
 * pass no traffic until it is set up again. The vendor SDK polls for that, and so does the first
 * port of the chip. Each port then sets itself up again, see rtl8218d_reinit().
 */
static void rtl8218d_reset_work(struct work_struct *work)
{
	struct rtl8218d_priv *priv = container_of(work, struct rtl8218d_priv, reset_work.work);
	struct phy_device *base = priv->phydev;
	int ret;

	ret = rtl8218d_setup(base);
	if (ret)
		phydev_err(base, "RTL8218D reset check failed: %d\n", ret);

	queue_delayed_work(system_freezable_power_efficient_wq, &priv->reset_work,
			   msecs_to_jiffies(RTL8218D_RESET_POLL_MS));
}

/* The port tuning of the vendor SDK for rev B chips, from _phy_8218d_bConf_init(); undocumented */
static const struct rtl821x_reg_sequence rtl8218d_b_port_regs[] = {
	{ 0xbc1, 18, 0x0004 }, { 0xbc1, 19, 0x0077 }, { 0xbc1, 20, 0x9a00 },
	{ 0xa42, 22, 0x0f10 }, { 0xbcd, 21, 0x6666 },
};

static const u16 rtl8218d_b_port_sram[][2] = {
	{ 0x8010, 0xfff7 }, { 0x830f, 0x0606 }, { 0x8311, 0x0606 }, { 0x809a, 0x009c },
	{ 0x80ac, 0x0384 }, { 0x8069, 0x0824 }, { 0x8071, 0x0824 }, { 0x80bd, 0x7070 },
	{ 0x8095, 0x700e },
};

/* Sets up a port of a chip that has been set up */
static int rtl8218d_port_init(struct phy_device *phydev)
{
	struct rtl821x_shared_priv *shared_priv = phy_package_get_priv(phydev);
	int oldpage, ret;

	ret = rtl821x_config_init(phydev);
	if (ret || !shared_priv->rev)
		return ret;

	oldpage = phy_save_page(phydev);
	if (oldpage < 0)
		return phy_restore_page(phydev, oldpage, oldpage);

	ret = __rtl821x_multi_reg_write(phydev, rtl8218d_b_port_regs,
					ARRAY_SIZE(rtl8218d_b_port_regs));
	if (!ret)
		ret = __rtl821x_modify_paged(phydev, 0xa80, 22, GENMASK(13, 12),
					     FIELD_PREP(GENMASK(13, 12), 2));
	for (int i = 0; !ret && i < ARRAY_SIZE(rtl8218d_b_port_sram); i++) {
		ret = __phy_write(phydev, RTL821X_SRAM_ADDR, rtl8218d_b_port_sram[i][0]);
		if (!ret)
			ret = __phy_write(phydev, RTL821X_SRAM_DATA, rtl8218d_b_port_sram[i][1]);
	}

	return phy_restore_page(phydev, oldpage, ret);
}

/*
 * Sets the port up again if its chip has been reset; a port that runs also negotiates anew.
 * The mark stays after an error, so the next call retries.
 */
static int rtl8218d_reinit(struct phy_device *phydev, bool running)
{
	struct rtl821x_shared_priv *shared_priv = phy_package_get_priv(phydev);
	unsigned int port = phydev->mdio.addr - shared_priv->base_addr;
	int ret;

	if (!test_and_clear_bit(port, &shared_priv->reinit))
		return 0;

	ret = rtl8218d_port_init(phydev);
	if (!ret && running) {
		ret = genphy_resume(phydev);
		if (!ret)
			ret = genphy_config_aneg(phydev);
	}
	if (ret)
		set_bit(port, &shared_priv->reinit);

	return ret;
}

/*
 * The first port to come up sets the chip up, through the first port of the chip, which then
 * watches it for a reset. The setup also reads the revision, which the setup of the port needs.
 */
static int rtl8218d_config_init(struct phy_device *phydev)
{
	struct rtl821x_shared_priv *shared_priv = phy_package_get_priv(phydev);
	struct phy_device *base = get_base_phy(phydev);
	struct rtl8218d_priv *priv;
	int ret;

	if (!base || base->shared != phydev->shared) {
		phydev_warn(phydev, "first port of the RTL8218D package is missing, chip not set up\n");
		return rtl821x_config_init(phydev);
	}

	ret = rtl8218d_setup(base);
	if (ret)
		return ret;

	priv = base->priv;
	if (shared_priv->watch)
		queue_delayed_work(system_freezable_power_efficient_wq, &priv->reset_work,
				   msecs_to_jiffies(RTL8218D_RESET_POLL_MS));

	return rtl8218d_port_init(phydev);
}

/*
 * An error returned here stops the polling. A failed setup is retried on the next poll, and so is
 * one failed status read: it can catch the chip in a reset, before the first port notices it.
 */
static int rtl8218d_read_status(struct phy_device *phydev)
{
	struct rtl821x_shared_priv *shared_priv = phy_package_get_priv(phydev);
	unsigned int port = phydev->mdio.addr - shared_priv->base_addr;
	int ret;

	ret = rtl8218d_reinit(phydev, true);
	if (ret)
		dev_warn_ratelimited(&phydev->mdio.dev,
				     "RTL8218D port setup after a reset failed: %d\n", ret);

	ret = genphy_read_status(phydev);
	if (!ret) {
		clear_bit(port, &shared_priv->status_failed);
		return 0;
	}

	if (test_and_set_bit(port, &shared_priv->status_failed)) {
		clear_bit(port, &shared_priv->status_failed);
		return ret;
	}

	dev_warn_ratelimited(&phydev->mdio.dev,
			     "RTL8218D port status read failed: %d, retrying\n", ret);
	phydev->link = 0;

	return 0;
}

/* phylib negotiates after a resume anyway */
static int rtl8218d_resume(struct phy_device *phydev)
{
	int ret;

	ret = rtl8218d_reinit(phydev, false);
	if (ret)
		return ret;

	return genphy_resume(phydev);
}

static int rtl8218d_probe(struct phy_device *phydev)
{
	struct rtl8218d_priv *priv;
	int ret;

	ret = rtl821x_package_join(phydev, 8, false);
	if (ret || !rtl821x_is_package_base(phydev))
		return ret;

	priv = devm_kzalloc(&phydev->mdio.dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->phydev = phydev;
	phydev->priv = priv;
	INIT_DELAYED_WORK(&priv->reset_work, rtl8218d_reset_work);

	return 0;
}

/* Not by devm: the work must stop before phylib unbinds the driver */
static void rtl8218d_remove(struct phy_device *phydev)
{
	struct rtl8218d_priv *priv = phydev->priv;

	if (priv)
		cancel_delayed_work_sync(&priv->reset_work);
}

static void rtl8218b_cmu_reset(struct phy_device *phydev, int reset_id)
{
	int bitpos = reset_id * 2;

	/* CMU seems to have 8 pairs of reset bits that always work the same way */
	phy_modify_paged(phydev, 0x467, 0x14, 0, BIT(bitpos));
	phy_modify_paged(phydev, 0x467, 0x14, 0, BIT(bitpos + 1));
	phy_write_paged(phydev, 0x467, 0x14, 0x0);
}

static int rtl8218b_config_init(struct phy_device *phydev)
{
	int oldpage, oldxpage;

	rtl821x_config_init(phydev);

	if (!rtl821x_is_package_base(phydev))
		return 0;
	/*
	 * Realtek provides two ways of initializing the PHY package. Either by U-Boot or via
	 * vendor software and SDK. In case U-Boot setup is missing, run basic configuration
	 * so that ports at least get link up and pass traffic.
	 */

	oldpage = phy_read(phydev, RTL821x_PAGE_SELECT);
	oldxpage = phy_read(phydev, RTL821x_EXT_PAGE_SELECT);
	phy_write(phydev, RTL821x_EXT_PAGE_SELECT, 0x8);

	/* activate 32/40 bit redundancy algorithm for first MAC serdes */
	phy_modify_paged(phydev, RTL821X_MAC_SDS_PAGE(0, 1), 0x14, 0, BIT(3));
	/* magic CMU setting for stable connectivity of first MAC serdes */
	phy_write_paged(phydev, 0x462, 0x15, 0x6e58);
	/* magic setting for rate select 10G full */
	phy_write_paged(phydev, 0x464, 0x15, 0x202a);
	/* magic setting for variable gain amplifier */
	phy_modify_paged(phydev, 0x464, 0x12, 0, 0x1f80);
	/* magic setting for equalizer of second MAC serdes */
	phy_write_paged(phydev, RTL821X_MAC_SDS_PAGE(1, 8), 0x12, 0x2020);
	/* unknown magic for second MAC serdes */
	phy_write_paged(phydev, RTL821X_MAC_SDS_PAGE(1, 9), 0x11, 0xc014);
	rtl8218b_cmu_reset(phydev, 0);

	for (int sds = 0; sds < 2; sds++) {
		/* disable ring PLL for serdes 2+3 */
		phy_modify_paged(phydev, RTL821X_MAC_SDS_PAGE(sds + 1, 8), 0x11, BIT(15), 0);
		/* force negative clock edge */
		phy_modify_paged(phydev, RTL821X_MAC_SDS_PAGE(sds, 0), 0x17, 0, BIT(14));
		rtl8218b_cmu_reset(phydev, 5 + sds);
		/* soft reset */
		phy_modify_paged(phydev, RTL821X_MAC_SDS_PAGE(sds, 0), 0x13, 0, BIT(6));
		phy_modify_paged(phydev, RTL821X_MAC_SDS_PAGE(sds, 0), 0x13, BIT(6), 0);
	}

	phy_write(phydev, RTL821x_EXT_PAGE_SELECT, oldxpage);
	phy_write(phydev, RTL821x_PAGE_SELECT, oldpage);

	return 0;
}

static int rtl8214fc_phy_probe(struct phy_device *phydev)
{
	struct device *dev = &phydev->mdio.dev;
	static int regs[] = {16, 19, 20, 21};
	struct rtl8214fc_priv *priv;
	int ret;

	ret = rtl821x_package_join(phydev, 4, false);
	if (ret)
		return ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->phydev = phydev;
	phydev->priv = priv;
	phydev->mdix_ctrl = ETH_TP_MDI_AUTO;
	INIT_DELAYED_WORK(&priv->fibre_rx_work, rtl8214fc_fibre_rx_work);
	ret = devm_add_action_or_reset(dev, rtl8214fc_cancel_fibre_rx_work, priv);
	if (ret)
		return ret;

	/*
	 * Normally phy_probe() only initializes PHY structures and setup is run in
	 * config_init(). The RTL8214FC needs configuration before SFP probing while
	 * the preferred media is still copper. This way all SFP events (even before
	 * the first config_init()) will find a consistent port state.
	 */

	/* Step 1 - package setup: Due to similar design reuse RTL8218B coding */
	ret = rtl8218b_config_init(phydev);
	if (ret)
		return ret;

	if (rtl821x_is_package_base(phydev)) {
		/* Force all ports to copper */
		phy_write(phydev, RTL821x_EXT_PAGE_SELECT, RTL821X_MEDIA_PAGE_INTERNAL);
		for (int port = 0; port < 4; port++)
			phy_modify_paged(phydev, 0x266, regs[port], 0, GENMASK(11, 10));

		/* Deassert TX_DISABLE while the fibre side is powered. */
		phy_modify_paged(phydev, RTL8214FC_FIBRE_TX_PAGE, RTL8214FC_FIBRE_TX_CTRL,
				 RTL8214FC_FIBRE_TX_DIS_INV, 0);
	}

	/* Step 2 - port setup */
	phy_write(phydev, RTL821x_EXT_PAGE_SELECT, RTL821X_MEDIA_PAGE_FIBRE);
	/* set fiber SerDes RX to negative edge */
	phy_modify_paged(phydev, 0x8, 0x17, 0, BIT(14));
	/* auto negotiation disable link on */
	phy_modify_paged(phydev, 0x8, 0x14, 0, BIT(2));
	/* disable fiber 100MBit */
	phy_modify_paged(phydev, 0x8, 0x11, BIT(5), 0);
	phy_write(phydev, RTL821x_EXT_PAGE_SELECT, RTL821X_MEDIA_PAGE_AUTO);

	/* Disable EEE */
	phy_write_paged(phydev, RTL821X_PAGE_EEE_ADV, RTL821X_EEE_ADV, 0);

	return phy_sfp_probe(phydev, &rtl8214fc_sfp_ops);
}

/* rtlgen_decode_physr() and rtlgen_read_status() are copies from realtek_main.c */
static void rtlgen_decode_physr(struct phy_device *phydev, int val)
{
	/* bit 3
	 * 0: Half Duplex
	 * 1: Full Duplex
	 */
	if (val & RTL_PHYSR_DUPLEX)
		phydev->duplex = DUPLEX_FULL;
	else
		phydev->duplex = DUPLEX_HALF;

	switch (val & RTL_PHYSR_SPEED_MASK) {
	case 0x0000:
		phydev->speed = SPEED_10;
		break;
	case 0x0010:
		phydev->speed = SPEED_100;
		break;
	case 0x0020:
		phydev->speed = SPEED_1000;
		break;
	case 0x0200:
		phydev->speed = SPEED_10000;
		break;
	case 0x0210:
		phydev->speed = SPEED_2500;
		break;
	case 0x0220:
		phydev->speed = SPEED_5000;
		break;
	default:
		break;
	}

	/* bit 11
	 * 0: Slave Mode
	 * 1: Master Mode
	 */
	if (phydev->speed >= 1000) {
		if (val & RTL_PHYSR_MASTER)
			phydev->master_slave_state = MASTER_SLAVE_STATE_MASTER;
		else
			phydev->master_slave_state = MASTER_SLAVE_STATE_SLAVE;
	} else {
		phydev->master_slave_state = MASTER_SLAVE_STATE_UNSUPPORTED;
	}
}

static int rtlgen_read_status(struct phy_device *phydev)
{
	int ret, val;

	ret = genphy_read_status(phydev);
	if (ret < 0)
		return ret;

	if (!phydev->link)
		return 0;

	val = phy_read(phydev, RTL_PHYSR);
	if (val < 0)
		return val;

	rtlgen_decode_physr(phydev, val);

	return 0;
}

static int rtl821x_read_status(struct phy_device *phydev)
{
	int ret;

	ret = rtlgen_read_status(phydev);
	if (ret)
		return ret;

	return rtl821x_read_mdix(phydev);
}

/*
 * Cable test (RTCT) of the RTL8218B family, as in the vendor SDK. It only runs with the link down,
 * so the PHY is forced to 1000/Full without autonegotiation first; phylib restarts
 * autonegotiation when the test is done.
 */
#define RTL821X_RTCT_CTRL		0x11	/* page RTL821X_PAGE_GPHY */
#define   RTL821X_RTCT_START		BIT(0)
#define   RTL821X_RTCT_PAIRS		GENMASK(7, 4)
#define   RTL821X_RTCT_DONE		BIT(15)

/* The status bits are laid out as on the RTL8224 */
#define RTL821X_RTCT_STATUS(pair)	(0x802a + (pair) * 4)	/* SRAM */
#define   RTL821X_RTCT_CROSS_SHORT	BIT(7)
#define   RTL821X_RTCT_PAIR_DONE	BIT(6)
#define   RTL821X_RTCT_OK		BIT(5)
#define   RTL821X_RTCT_SHORT		BIT(4)
#define   RTL821X_RTCT_OPEN		BIT(3)
#define   RTL821X_RTCT_MISMATCH		GENMASK(2, 1)
#define   RTL821X_RTCT_LINE_DRIVER	BIT(0)	/* seen with the link partner off */
#define RTL821X_RTCT_LENGTH(pair)	(0x802c + (pair) * 4)	/* SRAM */
#define   RTL821X_RTCT_LENGTH_MASK	GENMASK(13, 0)		/* in units of 1.25 cm */

#define RTL821X_LINK_DOWN_POLL_US	(10 * USEC_PER_MSEC)
#define RTL821X_LINK_DOWN_TIMEOUT_US	USEC_PER_SEC

static int rtl821x_sram_read(struct phy_device *phydev, u16 addr)
{
	int oldpage, ret = 0;

	oldpage = phy_select_page(phydev, RTL821X_PAGE_GPHY);
	if (oldpage >= 0) {
		ret = __phy_write(phydev, RTL821X_SRAM_ADDR, addr);
		if (!ret)
			ret = __phy_read(phydev, RTL821X_SRAM_DATA);
	}

	return phy_restore_page(phydev, oldpage, ret);
}

/* phylib does not restart autonegotiation when the start fails, so BMCR is restored then */
static int rtl821x_cable_test_start(struct phy_device *phydev)
{
	int bmcr, bmsr, ret;

	bmcr = phy_read(phydev, MII_BMCR);
	if (bmcr < 0)
		return bmcr;

	ret = phy_write(phydev, MII_BMCR, (bmcr & ~(BMCR_ANENABLE | BMCR_SPEED100 | BMCR_SPEED10)) |
			BMCR_SPEED1000 | BMCR_FULLDPLX);
	if (ret)
		return ret;

	ret = phy_read_poll_timeout(phydev, MII_BMSR, bmsr, !(bmsr & BMSR_LSTATUS),
				    RTL821X_LINK_DOWN_POLL_US, RTL821X_LINK_DOWN_TIMEOUT_US, true);
	if (!ret)
		ret = phy_modify_paged(phydev, RTL821X_PAGE_GPHY, RTL821X_RTCT_CTRL,
				       RTL821X_RTCT_DONE, RTL821X_RTCT_START | RTL821X_RTCT_PAIRS);
	if (ret)
		phy_write(phydev, MII_BMCR, bmcr);

	return ret;
}

static int rtl821x_cable_test_result(int status)
{
	if (!(status & RTL821X_RTCT_PAIR_DONE))
		return ETHTOOL_A_CABLE_RESULT_CODE_UNSPEC;
	if (status & RTL821X_RTCT_SHORT)
		return ETHTOOL_A_CABLE_RESULT_CODE_SAME_SHORT;
	if (status & RTL821X_RTCT_CROSS_SHORT)
		return ETHTOOL_A_CABLE_RESULT_CODE_CROSS_SHORT;
	if (status & (RTL821X_RTCT_OPEN | RTL821X_RTCT_LINE_DRIVER))
		return ETHTOOL_A_CABLE_RESULT_CODE_OPEN;
	if (status & RTL821X_RTCT_MISMATCH)
		return ETHTOOL_A_CABLE_RESULT_CODE_IMPEDANCE_MISMATCH;
	if (status & RTL821X_RTCT_OK)
		return ETHTOOL_A_CABLE_RESULT_CODE_OK;

	return ETHTOOL_A_CABLE_RESULT_CODE_UNSPEC;
}

static int rtl821x_cable_test_report_pair(struct phy_device *phydev, unsigned int pair,
					  unsigned int channel)
{
	int status, length, result, ret;

	status = rtl821x_sram_read(phydev, RTL821X_RTCT_STATUS(channel));
	if (status < 0)
		return status;

	result = rtl821x_cable_test_result(status);
	ret = ethnl_cable_test_result(phydev, pair, result);
	if (ret || result == ETHTOOL_A_CABLE_RESULT_CODE_OK ||
	    result == ETHTOOL_A_CABLE_RESULT_CODE_UNSPEC)
		return ret;

	length = rtl821x_sram_read(phydev, RTL821X_RTCT_LENGTH(channel));
	if (length < 0)
		return length;

	return ethnl_cable_test_fault_length(phydev, pair,
					     FIELD_GET(RTL821X_RTCT_LENGTH_MASK, length) * 5 / 4);
}

static int __rtl821x_cable_test_get_status(struct phy_device *phydev, bool *finished,
					   bool mdix_order)
{
	int ret;

	*finished = false;

	ret = phy_read_paged(phydev, RTL821X_PAGE_GPHY, RTL821X_RTCT_CTRL);
	if (ret < 0 || !(ret & RTL821X_RTCT_DONE))
		return min(ret, 0);

	*finished = true;

	for (int pair = ETHTOOL_A_CABLE_PAIR_A; pair <= ETHTOOL_A_CABLE_PAIR_D; pair++) {
		ret = rtl821x_cable_test_report_pair(phydev, pair, mdix_order ? pair ^ 1 : pair);
		if (ret)
			return ret;
	}

	return 0;
}

static int rtl821x_cable_test_get_status(struct phy_device *phydev, bool *finished)
{
	return __rtl821x_cable_test_get_status(phydev, finished, false);
}

/*
 * The internal RTL8218B numbers its channels in MDI-X order, whatever the MDI setting:
 * channel 0 is on pins 3/6 (pair B of 1000BASE-T), 1 on 1/2 (A), 2 on 7/8 (D), 3 on 4/5 (C).
 */
static int rtl8218b_int_cable_test_get_status(struct phy_device *phydev, bool *finished)
{
	return __rtl821x_cable_test_get_status(phydev, finished, true);
}

/* The test is of the copper side; a combo port must use copper */
static int rtl8214fc_cable_test_start(struct phy_device *phydev)
{
	if (rtl8214fc_media_is_fibre(phydev))
		return -EOPNOTSUPP;

	return rtl821x_cable_test_start(phydev);
}

static struct phy_driver rtl83xx_phy_driver[] = {
	{
		PHY_ID_MATCH_EXACT(PHY_ID_RTL8214C),
		.name		= "Realtek RTL8214C",
		.features	= PHY_GBIT_FEATURES,
		.probe		= rtl8214c_phy_probe,
		.read_page	= rtl821x_read_page,
		.write_page	= rtl821x_write_page,
		.suspend	= genphy_suspend,
		.resume		= genphy_resume,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_RTL8214QF),
		.name		= "Realtek RTL8214QF",
		.config_aneg	= genphy_c37_config_aneg,
		.config_init	= rtl8214qf_config_init,
		.get_features	= rtl8214qf_get_features,
		.probe		= rtl8214qf_probe,
		.read_page	= rtl821x_read_page,
		.read_status	= rtl8214qf_read_status,
		.resume		= genphy_resume,
		.suspend	= genphy_suspend,
		.write_page	= rtl821x_write_page,
	},
	{
		.match_phy_device = rtl8214fc_match_phy_device,
		.name		= "Realtek RTL8214FC",
		.cable_test_get_status = rtl821x_cable_test_get_status,
		.cable_test_start = rtl8214fc_cable_test_start,
		.config_aneg	= rtl8214fc_config_aneg,
		.flags		= PHY_POLL_CABLE_TEST,
		.get_features	= rtl8214fc_get_features,
		.get_tunable    = rtl8214fc_get_tunable,
		.probe		= rtl8214fc_phy_probe,
		.read_mmd	= rtl8214fc_read_mmd,
		.read_page	= rtl821x_read_page,
		.read_status    = rtl8214fc_read_status,
		.resume		= rtl8214fc_resume,
		.set_tunable	= rtl8214fc_set_tunable,
		.suspend	= rtl8214fc_suspend,
		.write_mmd	= rtl8214fc_write_mmd,
		.write_page	= rtl821x_write_page,
	},
	{
		.match_phy_device = rtl8218b_ext_match_phy_device,
		.name		= "Realtek RTL8218B (external)",
		.config_init	= rtl8218b_config_init,
		.features	= PHY_GBIT_FEATURES,
		.probe		= rtl8218x_phy_probe,
		.read_mmd	= rtl821x_read_mmd,
		.read_page	= rtl821x_read_page,
		.resume		= genphy_resume,
		.suspend	= genphy_suspend,
		.write_mmd	= rtl821x_write_mmd,
		.write_page	= rtl821x_write_page,
	},
	{
		PHY_ID_MATCH_MODEL(PHY_ID_RTL8218B_I),
		.name		= "Realtek RTL8218B (internal)",
		.cable_test_get_status = rtl8218b_int_cable_test_get_status,
		.cable_test_start = rtl821x_cable_test_start,
		.config_aneg	= rtl821x_config_aneg,
		.config_init	= rtl821x_config_init,
		.features	= PHY_GBIT_FEATURES,
		.flags		= PHY_POLL_CABLE_TEST,
		.get_tunable	= rtl821x_get_tunable,
		.probe		= rtl8218b_phy_probe,
		.read_mmd	= rtl821x_read_mmd,
		.read_page	= rtl821x_read_page,
		.read_status	= rtl821x_read_status,
		.resume		= genphy_resume,
		.set_tunable	= rtl821x_set_tunable,
		.suspend	= genphy_suspend,
		.write_mmd	= rtl821x_write_mmd,
		.write_page	= rtl821x_write_page,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_RTL8218D),
		.name		= "REALTEK RTL8218D",
		.config_init	= rtl8218d_config_init,
		.features	= PHY_GBIT_FEATURES,
		.probe		= rtl8218d_probe,
		.read_mmd	= rtl821x_read_mmd,
		.read_page	= rtl821x_read_page,
		.read_status	= rtl8218d_read_status,
		.remove		= rtl8218d_remove,
		.resume		= rtl8218d_resume,
		.suspend	= genphy_suspend,
		.write_mmd	= rtl821x_write_mmd,
		.write_page	= rtl821x_write_page,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_RTL8218E),
		.name		= "REALTEK RTL8218E",
		.config_init	= rtl8218e_config_init,
		.features	= PHY_GBIT_FEATURES,
		.probe		= rtl8218x_phy_probe,
		.read_mmd	= rtl821x_read_mmd,
		.read_page	= rtl821x_read_page,
		.resume		= genphy_resume,
		.suspend	= genphy_suspend,
		.write_mmd	= rtl821x_write_mmd,
		.write_page	= rtl821x_write_page,
	},
};

module_phy_driver(rtl83xx_phy_driver);

static const struct mdio_device_id __maybe_unused rtl83xx_tbl[] = {
	{ PHY_ID_MATCH_MODEL(PHY_ID_RTL8214_OR_8218) },
	{ }
};

MODULE_DEVICE_TABLE(mdio, rtl83xx_tbl);

MODULE_AUTHOR("B. Koblitz");
MODULE_DESCRIPTION("RTL83xx PHY driver");
MODULE_LICENSE("GPL");
