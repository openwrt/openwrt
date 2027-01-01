/*
 * B53 PHY Fixup call
 *
 * Copyright (C) 2013 Jonas Gorski <jogo@openwrt.org>
 *
 * SPDX-License-Identifier: ISC
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/phy.h>

#define B53_PSEUDO_PHY	0x1e /* Register Access Pseudo PHY */

#define B53_BRCM_OUI_1	0x0143bc00
#define B53_BRCM_OUI_2	0x03625c00
#define B53_BRCM_OUI_3	0x00406300

static int b53_phy_fixup(struct phy_device *dev)
{
	struct mii_bus *bus = dev->mdio.bus;
	u32 phy_id;

	if (dev->mdio.addr != B53_PSEUDO_PHY)
		return 0;

	/* read the first port's id */
	phy_id = mdiobus_read(bus, 0, 2) << 16;
	phy_id |= mdiobus_read(bus, 0, 3);

	if ((phy_id & 0xfffffc00) == B53_BRCM_OUI_1 ||
	    (phy_id & 0xfffffc00) == B53_BRCM_OUI_2 ||
	    (phy_id & 0xffffff00) == B53_BRCM_OUI_3) {
		dev->phy_id = phy_id;
	}

	return 0;
}

static int __init b53_phy_fixup_register(void)
{
	return phy_register_fixup_for_id("MATCH ANY PHY", b53_phy_fixup);
}

subsys_initcall(b53_phy_fixup_register);
