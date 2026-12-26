// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS Ethernet ports.
 *
 * The NPU removes the outer tag of frames with two 802.1Q tags before it
 * hands them to the host, so such frames reach Linux with the inner tag only
 * and miss the VLAN-in-VLAN devices they belong to. For every port, the
 * outer/inner VID pairs of its stacked VLAN devices are tracked here, and an
 * RX handler puts the outer tag back in front of the inner one.
 */
#include <linux/if_vlan.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/rcupdate.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>

#include "dpns.h"
#include "sfxgmac-ext.h"

#define DPNS_QINQ_MAX		16

struct dpns_qinq_map {
	struct rcu_head rcu;
	unsigned int count;
	struct {
		u16 svid;
		u16 cvid;
	} pair[DPNS_QINQ_MAX];
};

/* the port number of an Ethernet port of this SoC, or -ENODEV */
int dpns_port_id(const struct net_device *dev)
{
	const struct gmac_common *gmac;

	if (!dev->dev.parent ||
	    !of_device_is_compatible(dev->dev.parent->of_node, "siflower,sf21-xgmac"))
		return -ENODEV;

	gmac = netdev_priv(dev);
	return gmac->id < DPNS_PHYS_PORTS ? gmac->id : -ENODEV;
}

static rx_handler_result_t dpns_qinq_rx(struct sk_buff **pskb)
{
	struct sk_buff *skb = *pskb;
	struct dpns_port *port = rcu_dereference(skb->dev->rx_handler_data);
	const struct dpns_qinq_map *map = rcu_dereference(port->qinq);
	unsigned int i;
	u16 vid;

	/* reached only when no VLAN device of the port took the frame */
	if (!map || !skb_vlan_tag_present(skb) ||
	    skb->vlan_proto != htons(ETH_P_8021Q))
		return RX_HANDLER_PASS;

	vid = skb_vlan_tag_get_id(skb);
	for (i = 0; i < map->count; i++)
		if (map->pair[i].cvid == vid)
			break;
	if (i == map->count)
		return RX_HANDLER_PASS;

	skb = skb_share_check(skb, GFP_ATOMIC);
	if (!skb)
		return RX_HANDLER_CONSUMED;
	*pskb = skb;

	/* data points behind the MAC header here; skb_vlan_push() needs it */
	skb_push_rcsum(skb, skb->mac_len);
	if (skb_vlan_push(skb, htons(ETH_P_8021Q), map->pair[i].svid)) {
		kfree_skb(skb);
		return RX_HANDLER_CONSUMED;
	}
	skb_pull_rcsum(skb, skb->mac_len);
	skb_reset_mac_len(skb);

	return RX_HANDLER_ANOTHER;
}

/* collect the 802.1Q-in-802.1Q devices stacked on @dev (RTNL held) */
static void dpns_qinq_collect(struct net_device *dev, struct dpns_qinq_map *map)
{
	struct net_device *outer, *inner;
	struct list_head *i1, *i2;
	unsigned int n;

	map->count = 0;
	rcu_read_lock();
	netdev_for_each_upper_dev_rcu(dev, outer, i1) {
		if (!is_vlan_dev(outer) ||
		    vlan_dev_vlan_proto(outer) != htons(ETH_P_8021Q))
			continue;
		netdev_for_each_upper_dev_rcu(outer, inner, i2) {
			if (!is_vlan_dev(inner) ||
			    vlan_dev_vlan_proto(inner) != htons(ETH_P_8021Q))
				continue;
			if (map->count == DPNS_QINQ_MAX)
				goto out;
			for (n = 0; n < map->count; n++)
				if (map->pair[n].cvid == vlan_dev_vlan_id(inner))
					break;
			if (n < map->count) {
				netdev_warn(dev, "inner VLAN %u used under several outer VLANs: %u.%u ignored\n",
					    vlan_dev_vlan_id(inner),
					    vlan_dev_vlan_id(outer),
					    vlan_dev_vlan_id(inner));
				continue;
			}
			map->pair[map->count].svid = vlan_dev_vlan_id(outer);
			map->pair[map->count].cvid = vlan_dev_vlan_id(inner);
			map->count++;
		}
	}
out:
	rcu_read_unlock();
}

static void dpns_port_update(struct dpns_port *port, bool gone)
{
	struct dpns_qinq_map *map = NULL, *old;
	int ret;

	ASSERT_RTNL();

	if (!gone) {
		map = kzalloc(sizeof(*map), GFP_KERNEL);
		if (map) {
			dpns_qinq_collect(port->dev, map);
			if (!map->count) {
				kfree(map);
				map = NULL;
			}
		}
	}

	if (map && !port->rx_handler) {
		ret = netdev_rx_handler_register(port->dev, dpns_qinq_rx, port);
		if (ret) {
			if (!port->rx_busy_warned)
				netdev_warn(port->dev, "QinQ not handled: RX handler busy (%d)\n",
					    ret);
			port->rx_busy_warned = true;
			kfree(map);
			map = NULL;
		} else {
			port->rx_handler = true;
		}
	}

	old = rtnl_dereference(port->qinq);
	rcu_assign_pointer(port->qinq, map);
	if (!map && port->rx_handler) {
		netdev_rx_handler_unregister(port->dev);
		port->rx_handler = false;
	}
	if (old)
		kfree_rcu(old, rcu);
}

/* qdiscs to the traffic manager and NPU counters while we drive the port, RTNL */
static void dpns_port_tc(struct dpns_port *port, bool on)
{
	struct gmac_common *gmac = netdev_priv(port->dev);

	gmac->npu = on ? port->priv : NULL;
	gmac->npu_setup_tc = on ? dpns_tmu_setup_tc : NULL;
	gmac->npu_get_stats = on ? dpns_port_get_stats : NULL;
}

static struct net_device *dpns_bottom_dev(struct net_device *dev)
{
	while (is_vlan_dev(dev))
		dev = vlan_dev_priv(dev)->real_dev;
	return dev;
}

static int dpns_netdev_event(struct notifier_block *nb, unsigned long event,
			     void *ptr)
{
	struct dpns_priv *priv = container_of(nb, struct dpns_priv, netdev_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	struct net_device *bottom = dpns_bottom_dev(dev);
	struct dpns_port *port;
	int id;

	id = dpns_port_id(bottom);
	/*
	 * the bridge multicast offload depends on the ports we do not offload:
	 * other devices, and VLAN devices of our ports
	 */
	if (event == NETDEV_CHANGEUPPER && (id < 0 || dev != bottom)) {
		struct netdev_notifier_changeupper_info *info = ptr;

		dpns_br_upper_event(priv, info->upper_dev);
	}
	if (id < 0)
		return NOTIFY_DONE;
	port = &priv->ports[id];

	/* bridge membership, before the port is forgotten on unregister */
	if (dev == bottom && port->dev)
		dpns_br_netdev_event(priv, dev, event, ptr);

	switch (event) {
	case NETDEV_REGISTER:
		if (dev == bottom) {
			port->dev = dev;
			dpns_port_tc(port, true);
		}
		break;
	case NETDEV_UNREGISTER:
		if (dev == bottom) {
			dpns_port_tc(port, false);
			dpns_port_update(port, true);
			port->dev = NULL;
			break;
		}
		fallthrough;
	case NETDEV_UP:
	case NETDEV_DOWN:
	case NETDEV_CHANGEUPPER:
		if (port->dev)
			dpns_port_update(port, false);
		break;
	}

	return NOTIFY_DONE;
}

int dpns_ports_init(struct dpns_priv *priv)
{
	unsigned int i;

	for (i = 0; i < DPNS_PHYS_PORTS; i++)
		priv->ports[i].priv = priv;

	/* replays NETDEV_REGISTER and NETDEV_UP for existing devices */
	priv->netdev_nb.notifier_call = dpns_netdev_event;
	return register_netdevice_notifier(&priv->netdev_nb);
}

void dpns_ports_exit(struct dpns_priv *priv)
{
	/* replays NETDEV_UNREGISTER, which drops the RX handlers */
	unregister_netdevice_notifier(&priv->netdev_nb);
}
