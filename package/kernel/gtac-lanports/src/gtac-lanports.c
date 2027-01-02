// SPDX-License-Identifier: GPL-2.0-only
/*
 * Separate network devices for LAN 3, 4, 7 and 8 of the Asus GT-AC5300
 *
 * Those sockets belong to a BCM53134S switch behind the "sw" port of the
 * BCM4908's own switch. Stacked Broadcom tags don't work, so the BCM53134S is
 * told to give every socket its own VLAN on the link to the CPU, and this
 * module turns each VLAN into a network device with that socket's link state.
 * Removing the module makes the chip a plain switch again.
 */
#define pr_fmt(fmt) "gtac-lanports: " fmt

#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/mdio.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/phy.h>
#include <linux/rtnetlink.h>
#include <linux/workqueue.h>
#include <net/dsa.h>
#include <net/switchdev.h>

#define PSEUDO_PHY	30
#define NPORTS		4
#define CPU_PORTS	(BIT(5) | BIT(8))	/* either may be the uplink */
#define ALL_PORTS	0x1ff
#define VID_BASE	3000

#define PAGE_STAT	0x01
#define  STAT_LINK	0x00
#define  STAT_SPEED	0x04
#define  STAT_DUPLEX	0x08
#define PAGE_MGMT	0x02
#define  MGMT_ID	0x30
#define PAGE_VTBL	0x05
#define  VTBL_CMD	0x80
#define   VTBL_START	BIT(7)
#define  VTBL_INDEX	0x81
#define  VTBL_ENTRY	0x83
#define PAGE_PVLAN	0x31
#define PAGE_VLAN	0x34
#define  VLAN_CTRL0	0x00
#define   VC0_VLAN_EN	BIT(7)
#define  VLAN_PVID(p)	(0x10 + 2 * (p))

static const char * const names[NPORTS] = { "lan8", "lan7", "lan4", "lan3" };

struct lanport {
	int port;
	int speed;
	int duplex;
};

static struct mii_bus *bus;
static struct net_device *uplink;
static struct net_device *ports[NPORTS];
static struct delayed_work poll_work;
static u16 old_vlan_ctrl;

/* Switch registers through the MDIO pseudo PHY; the bus lock must be held */
static int sw_op(u8 page, u8 reg, u16 op)
{
	int i, v;

	v = __mdiobus_write(bus, PSEUDO_PHY, 0x10, (page << 8) | 1);
	if (v)
		return v;
	v = __mdiobus_write(bus, PSEUDO_PHY, 0x11, (reg << 8) | op);
	if (v)
		return v;
	for (i = 0; i < 10; i++) {
		v = __mdiobus_read(bus, PSEUDO_PHY, 0x11);
		if (v < 0)
			return v;
		if (!(v & 3))
			return 0;
		usleep_range(10, 100);
	}
	return -ETIMEDOUT;
}

static int sw_read(u8 page, u8 reg, int words, u32 *val)
{
	int err, v;

	mutex_lock(&bus->mdio_lock);
	err = sw_op(page, reg, 2);
	*val = 0;
	while (!err && words--) {
		v = __mdiobus_read(bus, PSEUDO_PHY, 0x18 + words);
		if (v < 0)
			err = v;
		else
			*val = (*val << 16) | v;
	}
	mutex_unlock(&bus->mdio_lock);

	return err;
}

static int sw_write(u8 page, u8 reg, int words, u32 val)
{
	int err = 0, i;

	mutex_lock(&bus->mdio_lock);
	for (i = 0; !err && i < words; i++)
		err = __mdiobus_write(bus, PSEUDO_PHY, 0x18 + i,
				      (val >> (16 * i)) & 0xffff);
	if (!err)
		err = sw_op(page, reg, 1);
	mutex_unlock(&bus->mdio_lock);

	return err;
}

static int sw_set_vlan(u16 vid, u32 members, u32 untagged)
{
	int err, i;
	u32 v;

	err = sw_write(PAGE_VTBL, VTBL_INDEX, 1, vid);
	if (!err)
		err = sw_write(PAGE_VTBL, VTBL_ENTRY, 2,
			       members | (untagged << 9));
	if (!err)
		err = sw_write(PAGE_VTBL, VTBL_CMD, 1, VTBL_START);
	for (i = 0; !err && i < 10; i++) {
		err = sw_read(PAGE_VTBL, VTBL_CMD, 1, &v);
		if (!err && !(v & VTBL_START))
			return 0;
		usleep_range(100, 200);
	}

	return err ?: -ETIMEDOUT;
}

static void sw_restore(void)
{
	int i;

	sw_write(PAGE_VLAN, VLAN_CTRL0, 1, old_vlan_ctrl);
	for (i = 0; i < NPORTS; i++) {
		sw_write(PAGE_PVLAN, 2 * i, 1, ALL_PORTS);
		sw_write(PAGE_VLAN, VLAN_PVID(i), 1, 1);
	}
}

static int sw_split(void)
{
	int err = 0, i;

	for (i = 0; !err && i < NPORTS; i++) {
		err = sw_set_vlan(VID_BASE + i, BIT(i) | CPU_PORTS, BIT(i));
		if (!err)
			err = sw_write(PAGE_VLAN, VLAN_PVID(i), 1, VID_BASE + i);
		if (!err)
			err = sw_write(PAGE_PVLAN, 2 * i, 1, BIT(i) | CPU_PORTS);
	}
	if (!err)
		err = sw_write(PAGE_VLAN, VLAN_CTRL0, 1,
			       old_vlan_ctrl | VC0_VLAN_EN);
	if (err)
		sw_restore();

	return err;
}

static netdev_tx_t lanport_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct lanport *lp = netdev_priv(dev);
	unsigned int len = skb->len;

	/* Keep a VLAN tag set by the user inside ours */
	if (skb_vlan_tag_present(skb)) {
		skb = __vlan_hwaccel_push_inside(skb);
		if (!skb)
			goto dropped;
	}
	/* The switch needs a full size frame after it removes our tag */
	if (skb_put_padto(skb, VLAN_ETH_ZLEN))
		goto dropped;

	__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021Q), VID_BASE + lp->port);
	skb->dev = uplink;
	if (likely(dev_queue_xmit(skb) == NET_XMIT_SUCCESS)) {
		dev_sw_netstats_tx_add(dev, 1, len);
		return NETDEV_TX_OK;
	}
dropped:
	dev_core_stats_tx_dropped_inc(dev);
	return NETDEV_TX_OK;
}

static rx_handler_result_t uplink_rx(struct sk_buff **pskb)
{
	struct sk_buff *skb = *pskb;
	struct net_device *dev;
	unsigned int idx;

	if (!skb_vlan_tag_present(skb) || skb->pkt_type == PACKET_LOOPBACK)
		return RX_HANDLER_PASS;
	idx = skb_vlan_tag_get_id(skb) - VID_BASE;
	if (idx >= NPORTS)
		return RX_HANDLER_PASS;
	dev = ports[idx];
	if (!dev || !(dev->flags & IFF_UP)) {
		kfree_skb(skb);
		return RX_HANDLER_CONSUMED;
	}

	skb = skb_share_check(skb, GFP_ATOMIC);
	if (!skb)
		return RX_HANDLER_CONSUMED;
	*pskb = skb;
	__vlan_hwaccel_clear_tag(skb);
	skb->dev = dev;
	dev_sw_netstats_rx_add(dev, skb->len + ETH_HLEN);

	return RX_HANDLER_ANOTHER;
}

/*
 * The BCM4908's switch must not learn addresses on the uplink. If it does, it sends
 * replies from its own ports straight to the uplink, which they may not reach, and
 * devices on LAN 3, 4, 7 and 8 lose contact with those on the other sockets.
 */
static int uplink_open(void)
{
	struct switchdev_brport_flags flags = { .mask = BR_LEARNING };
	struct dsa_port *dp = dsa_port_from_netdev(uplink);
	const struct dsa_switch_ops *ops;
	int err;

	if (uplink->flags & IFF_UP)
		return 0;
	err = dev_open(uplink, NULL);
	if (err || IS_ERR(dp))
		return err;

	ops = dp->ds->ops;
	if (ops->port_bridge_flags &&
	    ops->port_bridge_flags(dp->ds, dp->index, flags, NULL))
		netdev_warn(uplink, "could not turn off address learning\n");
	if (ops->port_fast_age)
		ops->port_fast_age(dp->ds, dp->index);

	return 0;
}

static int lanport_open(struct net_device *dev)
{
	/* Nobody else looks after the uplink: netifd closes it when it starts */
	return uplink_open();
}

static int lanport_stop(struct net_device *dev)
{
	return 0;
}

static const struct net_device_ops lanport_ops = {
	.ndo_open = lanport_open,
	.ndo_stop = lanport_stop,
	.ndo_start_xmit = lanport_xmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

static int lanport_get_ksettings(struct net_device *dev,
				 struct ethtool_link_ksettings *cmd)
{
	struct lanport *lp = netdev_priv(dev);

	cmd->base.port = PORT_TP;
	cmd->base.phy_address = lp->port;
	cmd->base.autoneg = AUTONEG_ENABLE;
	cmd->base.speed = netif_carrier_ok(dev) ? lp->speed : SPEED_UNKNOWN;
	cmd->base.duplex = netif_carrier_ok(dev) ? lp->duplex : DUPLEX_UNKNOWN;

	return 0;
}

static void lanport_get_drvinfo(struct net_device *dev,
				struct ethtool_drvinfo *info)
{
	strscpy(info->driver, "gtac-lanports", sizeof(info->driver));
}

static const struct ethtool_ops lanport_ethtool_ops = {
	.get_link = ethtool_op_get_link,
	.get_link_ksettings = lanport_get_ksettings,
	.get_drvinfo = lanport_get_drvinfo,
};

static void lanport_setup(struct net_device *dev)
{
	ether_setup(dev);
	dev->netdev_ops = &lanport_ops;
	dev->ethtool_ops = &lanport_ethtool_ops;
	dev->priv_flags |= IFF_NO_QUEUE;
	dev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	dev->needed_headroom = VLAN_HLEN;
	dev->needs_free_netdev = true;
}

/* Closing the CPU port or the uplink itself must not leave our ports dead */
static void keep_uplink_open(void)
{
	int i;

	if (uplink->flags & IFF_UP || !rtnl_trylock())
		return;
	for (i = 0; i < NPORTS; i++) {
		if (!(ports[i]->flags & IFF_UP))
			continue;
		if (!uplink_open())
			netdev_info(uplink, "was switched off, on again\n");
		break;
	}
	rtnl_unlock();
}

static void poll_links(struct work_struct *work)
{
	static const int speeds[] = { SPEED_10, SPEED_100, SPEED_1000, SPEED_UNKNOWN };
	u32 link, speed, duplex;
	int i;

	if (!sw_read(PAGE_STAT, STAT_LINK, 1, &link) &&
	    !sw_read(PAGE_STAT, STAT_SPEED, 2, &speed) &&
	    !sw_read(PAGE_STAT, STAT_DUPLEX, 1, &duplex)) {
		for (i = 0; i < NPORTS; i++) {
			struct lanport *lp = netdev_priv(ports[i]);
			bool up = link & BIT(i);

			lp->speed = speeds[(speed >> (2 * i)) & 3];
			lp->duplex = duplex & BIT(i) ? DUPLEX_FULL : DUPLEX_HALF;
			if (up == netif_carrier_ok(ports[i]))
				continue;
			if (up) {
				netif_carrier_on(ports[i]);
				netdev_info(ports[i], "link up, %d Mbit/s\n", lp->speed);
			} else {
				netif_carrier_off(ports[i]);
				netdev_info(ports[i], "link down\n");
			}
		}
	}
	keep_uplink_open();
	schedule_delayed_work(&poll_work, HZ);
}

static void remove_ports(void)
{
	int i;

	for (i = 0; i < NPORTS; i++) {
		if (ports[i])
			unregister_netdevice(ports[i]);
	}
}

static int __init lanports_init(void)
{
	struct lanport *lp;
	int err, i;
	u32 v;

	if (!of_machine_is_compatible("asus,gt-ac5300"))
		return -ENODEV;

	bus = mdio_find_bus("800c05c0.mdio--1");
	if (!bus)
		return -ENODEV;
	uplink = dev_get_by_name(&init_net, "sw");
	if (!uplink) {
		err = -ENODEV;
		goto err_bus;
	}

	err = sw_read(PAGE_MGMT, MGMT_ID, 2, &v);
	if (!err && v != 0x5075)
		err = -ENODEV;
	if (!err)
		err = sw_read(PAGE_VLAN, VLAN_CTRL0, 1, &v);
	if (err)
		goto err_uplink;
	old_vlan_ctrl = v & 0xff & ~VC0_VLAN_EN;

	rtnl_lock();
	for (i = 0; i < NPORTS; i++) {
		ports[i] = alloc_netdev(sizeof(*lp), names[i], NET_NAME_PREDICTABLE,
					lanport_setup);
		if (!ports[i]) {
			err = -ENOMEM;
			goto err_ports;
		}
		lp = netdev_priv(ports[i]);
		lp->port = i;
		lp->speed = SPEED_UNKNOWN;
		lp->duplex = DUPLEX_UNKNOWN;
		eth_hw_addr_set(ports[i], uplink->dev_addr);
		SET_NETDEV_DEV(ports[i], uplink->dev.parent);
		netif_carrier_off(ports[i]);
		err = register_netdevice(ports[i]);
		if (err) {
			free_netdev(ports[i]);
			ports[i] = NULL;
			goto err_ports;
		}
	}
	/* Fails if "sw" is still part of a bridge */
	err = netdev_rx_handler_register(uplink, uplink_rx, NULL);
	if (err)
		goto err_ports;
	if (uplink->flags & IFF_UP)
		dev_close(uplink);
	err = uplink_open();
	if (err)
		goto err_handler;
	dev_set_promiscuity(uplink, 1);
	rtnl_unlock();

	err = sw_split();
	if (err) {
		rtnl_lock();
		dev_set_promiscuity(uplink, -1);
		goto err_handler;
	}

	INIT_DELAYED_WORK(&poll_work, poll_links);
	schedule_delayed_work(&poll_work, 0);
	pr_info("LAN 3, 4, 7 and 8 are separate now\n");

	return 0;

err_handler:
	netdev_rx_handler_unregister(uplink);
err_ports:
	remove_ports();
	rtnl_unlock();
err_uplink:
	dev_put(uplink);
err_bus:
	put_device(&bus->dev);
	pr_err("not started: %d\n", err);
	return err;
}
module_init(lanports_init);

static void __exit lanports_exit(void)
{
	cancel_delayed_work_sync(&poll_work);
	sw_restore();
	rtnl_lock();
	dev_set_promiscuity(uplink, -1);
	netdev_rx_handler_unregister(uplink);
	remove_ports();
	rtnl_unlock();
	dev_put(uplink);
	put_device(&bus->dev);
}
module_exit(lanports_exit);

MODULE_DESCRIPTION("Separate LAN 3, 4, 7 and 8 on the Asus GT-AC5300");
MODULE_LICENSE("GPL");
