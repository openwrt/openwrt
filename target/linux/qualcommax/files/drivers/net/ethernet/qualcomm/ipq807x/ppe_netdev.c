// SPDX-License-Identifier: GPL-2.0-or-later OR MIT
/*
 * The Linux side of one PPE port: its network device.
 */

#include <linux/array_size.h>
#include <linux/compiler.h>
#include <linux/cpumask.h>
#include <linux/dev_printk.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/etherdevice.h>
#include <linux/if.h>
#include <linux/if_ether.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/phy.h>
#include <linux/phylink.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/types.h>

#include "edma.h"
#include "edma_regs.h"
#include "ppe.h"

/*
 * Get one packet ready for the EDMA: one piece of memory that is the
 * driver's alone, long enough for the hardware, with room in front for the
 * pre-header. Then it goes into the TX ring of its TX queue.
 *
 * When this returns NETDEV_TX_OK the packet is the driver's: it has been
 * freed here or will be when its completion comes. NETDEV_TX_BUSY comes from
 * edma_xmit() alone, when the TX ring is full: the packet is not in the
 * ring, the driver keeps no pointer to it and does not free it, and the
 * stack sends it again as far as it has been prepared here.
 */
static netdev_tx_t ppe_netdev_xmit(struct sk_buff *skb,
				   struct net_device *netdev)
{
	struct ppe_port *port = netdev_priv(netdev);
	struct ppe_device *ppe_dev = port->ppe_dev;
	unsigned int queue = skb_get_queue_mapping(skb);

	if (skb->len < ETH_HLEN)
		goto drop;

	if (skb_linearize(skb))
		goto drop;

	/* skb_put_padto() frees the packet when it cannot pad it */
	if (skb_put_padto(skb, ppe_dev->soc->edma_tx_min_size)) {
		edma_tx_flush(ppe_dev, netdev, queue);
		DEV_STATS_INC(netdev, tx_dropped);
		return NETDEV_TX_OK;
	}

	if (skb_cow_head(skb, EDMA_PREHDR_SIZE))
		goto drop;

	/* A full TX ring stops this packet's TX queue in there */
	return edma_xmit(ppe_dev, netdev, skb);

drop:
	/* The packets of this run that are in the ring already still go out */
	edma_tx_flush(ppe_dev, netdev, queue);
	dev_kfree_skb_any(skb);
	DEV_STATS_INC(netdev, tx_dropped);

	return NETDEV_TX_OK;
}

/*
 * The link is only worked on between open and stop: phylink_start() runs the
 * interface configuration and then waits for the PHY, phylink_stop() takes
 * the link down first.
 *
 * The rings are not the port's alone to stop, and they keep going: packets
 * of this port that are in a TX ring when it stops are sent or dropped by
 * the PPE and reported as sent a little later, and what is noted on the TX
 * queues for byte queue limits is left as it is, so that those late
 * completions still find their packets accounted for.
 */
static int ppe_netdev_open(struct net_device *netdev)
{
	struct ppe_port *port = netdev_priv(netdev);

	netif_tx_start_all_queues(netdev);
	phylink_start(port->phylink);

	return 0;
}

static int ppe_netdev_stop(struct net_device *netdev)
{
	struct ppe_port *port = netdev_priv(netdev);

	phylink_stop(port->phylink);
	netif_tx_disable(netdev);

	return 0;
}

/*
 * Only the PPE's frame size limits of this port change. The RX buffers stay
 * as they are: a frame longer than one is spread over several by the
 * hardware.
 */
static int ppe_netdev_change_mtu(struct net_device *netdev, int new_mtu)
{
	struct ppe_port *port = netdev_priv(netdev);
	int ret;

	ret = ppe_port_set_maxframe(port, new_mtu);
	if (ret)
		return ret;

	WRITE_ONCE(netdev->mtu, new_mtu);

	return 0;
}

static int ppe_netdev_eth_ioctl(struct net_device *netdev, struct ifreq *ifr,
				int cmd)
{
	struct ppe_port *port = netdev_priv(netdev);

	return phylink_mii_ioctl(port->phylink, ifr, cmd);
}

static const struct net_device_ops ppe_netdev_ops = {
	.ndo_open = ppe_netdev_open,
	.ndo_stop = ppe_netdev_stop,
	.ndo_eth_ioctl = ppe_netdev_eth_ioctl,
	.ndo_start_xmit = ppe_netdev_xmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_change_mtu = ppe_netdev_change_mtu,
	.ndo_get_stats64 = ppe_stats_get_stats64,
};

/*
 * Create the port's phylink and attach the PHY its node names. Phylink
 * can attach a PCS later. Propagate PHY probe deferral before touching
 * the PPE hardware.
 */
static int ppe_netdev_phylink_create(struct ppe_port *port)
{
	struct device *dev = port->ppe_dev->dev;
	phy_interface_t interface;
	struct phylink *phylink;
	int ret;

	ret = of_get_phy_mode(port->np, &interface);
	if (ret)
		return dev_err_probe(dev, ret, "port %d: no phy-mode\n",
				     port->port_id);

	ret = ppe_port_phylink_config(port);
	if (ret)
		return dev_err_probe(dev, ret, "port %d: cannot get the PCS\n",
				     port->port_id);

	phylink = phylink_create(&port->phylink_config,
				 of_fwnode_handle(port->np), interface,
				 &ppe_port_phylink_mac_ops);
	if (IS_ERR(phylink))
		return dev_err_probe(dev, PTR_ERR(phylink),
				     "port %d: cannot create phylink\n",
				     port->port_id);

	ret = phylink_of_phy_connect(phylink, port->np, 0);
	if (ret) {
		phylink_destroy(phylink);
		return dev_err_probe(dev, ret,
				     "port %d: cannot attach the PHY\n",
				     port->port_id);
	}

	port->phylink = phylink;

	return 0;
}

/*
 * Allocate the netdev of one port. The name comes from the port node's
 * "label"; the address from the port node, or a random one if it has none.
 */
static int ppe_netdev_alloc(struct ppe_device *ppe_dev, struct device_node *np)
{
	int name_type = NET_NAME_ENUM;
	const char *name = "eth%d";
	struct net_device *netdev;
	struct ppe_port *port;
	u32 port_id;
	int num_txq;
	int ret;

	ret = of_property_read_u32(np, "reg", &port_id);
	if (ret)
		return dev_err_probe(ppe_dev->dev, ret,
				     "%pOF: no port number\n", np);

	if (port_id < 1 || port_id > ppe_dev->soc->num_gmacs ||
	    ppe_dev->ports[port_id])
		return dev_err_probe(ppe_dev->dev, -EINVAL,
				     "%pOF: bad port number %u\n", np, port_id);

	if (!of_property_read_string(np, "label", &name))
		name_type = NET_NAME_PREDICTABLE;

	/* A TX queue for each of the port's TX rings */
	num_txq = port_id >= ppe_dev->soc->first_xgmac_port ?
		  ppe_dev->tx_rings_xgmac : ppe_dev->soc->edma_tx_rings_gmac;

	netdev = alloc_netdev_mqs(sizeof(*port), name, name_type, ether_setup,
				  num_txq, 1);
	if (!netdev)
		return -ENOMEM;

	port = netdev_priv(netdev);
	port->ppe_dev = ppe_dev;
	port->netdev = netdev;
	port->np = of_node_get(np);
	port->port_id = port_id;
	port->num_txq = num_txq;

	ret = ppe_stats_alloc(port);
	if (ret) {
		of_node_put(port->np);
		free_netdev(netdev);
		return ret;
	}

	SET_NETDEV_DEV(netdev, ppe_dev->dev);
	netdev->dev.of_node = np;
	netdev->netdev_ops = &ppe_netdev_ops;
	netdev->ethtool_ops = &ppe_ethtool_ops;
	netdev->stat_ops = &ppe_stats_queue_ops;
	netdev->needed_headroom = EDMA_PREHDR_SIZE;
	netdev->max_mtu = ppe_dev->soc->max_mtu;

	ret = of_get_ethdev_address(np, netdev);
	if (ret == -EPROBE_DEFER) {
		kfree(port->mib);
		of_node_put(port->np);
		free_netdev(netdev);
		return ret;
	}
	if (ret)
		eth_hw_addr_random(netdev);

	ret = ppe_netdev_phylink_create(port);
	if (ret) {
		kfree(port->mib);
		of_node_put(port->np);
		free_netdev(netdev);
		return ret;
	}

	ppe_dev->ports[port_id] = port;

	return 0;
}

/*
 * Every port has TX rings of its own. The hardware has more of them for the
 * host than a board's ports need at the lower count, but not always enough
 * to give every port with a 10G MAC the higher one. So the board's ports are
 * counted first: the ports with a 10G MAC get the higher count if the rings
 * go round that way, else the same as the others. Then the rings are dealt
 * out by port number, from the host's lowest ring up. On this SoC, with
 * rings 10 to 23 for the host and a board with ports 2 to 6: ports 2, 3 and 4
 * have rings 10 to 15, two each, port 5 has 16 to 19 and port 6 has 20 to 23.
 */
int ppe_netdev_alloc_all(struct ppe_device *ppe_dev)
{
	const struct ppe_soc_data *soc = ppe_dev->soc;
	int num_xgmac = 0, num_gmac = 0;
	struct device_node *ports_np;
	int host_rings;
	u32 port_id;
	int ret = 0;
	int ring, i;

	host_rings = soc->edma_num_txdesc_rings - soc->edma_tx_ring_first;

	ports_np = of_get_child_by_name(ppe_dev->dev->of_node,
					"ethernet-ports");
	if (!ports_np)
		return dev_err_probe(ppe_dev->dev, -ENODEV,
				     "no ethernet-ports node\n");

	for_each_available_child_of_node_scoped(ports_np, np) {
		if (of_property_read_u32(np, "reg", &port_id))
			continue;

		if (port_id >= soc->first_xgmac_port)
			num_xgmac++;
		else
			num_gmac++;
	}

	ppe_dev->tx_rings_xgmac = soc->edma_tx_rings_xgmac;
	if (num_gmac * soc->edma_tx_rings_gmac +
	    num_xgmac * soc->edma_tx_rings_xgmac > host_rings)
		ppe_dev->tx_rings_xgmac = soc->edma_tx_rings_gmac;

	for_each_available_child_of_node_scoped(ports_np, np) {
		ret = ppe_netdev_alloc(ppe_dev, np);
		if (ret)
			break;
	}

	of_node_put(ports_np);

	ring = soc->edma_tx_ring_first;
	for (i = 0; !ret && i < ARRAY_SIZE(ppe_dev->ports); i++) {
		if (!ppe_dev->ports[i])
			continue;

		ppe_dev->ports[i]->tx_ring_base = ring;
		ring += ppe_dev->ports[i]->num_txq;
	}

	if (!ret && ring > soc->edma_num_txdesc_rings)
		ret = dev_err_probe(ppe_dev->dev, -EINVAL,
				    "more ports than there are TX rings for\n");

	if (ret)
		ppe_netdev_destroy_all(ppe_dev);

	return ret;
}

/*
 * Tell the stack which CPUs send on which TX queue of a port: the CPUs are
 * dealt out over the queues in turn. With as many CPUs as queues every CPU
 * has a queue, and with it a TX ring, to itself; with more, several share
 * one.
 */
static void ppe_netdev_xps_set(struct ppe_port *port)
{
	cpumask_var_t mask;
	int cpu, queue;

	if (!zalloc_cpumask_var(&mask, GFP_KERNEL))
		return;

	for (queue = 0; queue < port->num_txq; queue++) {
		cpumask_clear(mask);
		for_each_possible_cpu(cpu)
			if (cpu % port->num_txq == queue)
				cpumask_set_cpu(cpu, mask);

		netif_set_xps_queue(port->netdev, mask, queue);
	}

	free_cpumask_var(mask);
}

/*
 * A registered netdev can be opened and can send at once. When one of them
 * cannot be registered the ones before it are taken back here, so that the
 * caller is free to take the EDMA down.
 */
int ppe_netdev_register_all(struct ppe_device *ppe_dev)
{
	int ret;
	int i;

	for (i = 0; i < ARRAY_SIZE(ppe_dev->ports); i++) {
		struct ppe_port *port = ppe_dev->ports[i];

		if (!port)
			continue;

		ret = ppe_devlink_port_register(port);
		if (ret) {
			ppe_netdev_unregister_all(ppe_dev);
			return dev_err_probe(ppe_dev->dev, ret,
					     "port %d: cannot register devlink port\n",
					     port->port_id);
		}

		ret = register_netdev(port->netdev);
		if (ret) {
			ppe_devlink_port_unregister(port);
			ppe_netdev_unregister_all(ppe_dev);
			return dev_err_probe(ppe_dev->dev, ret,
					     "port %d: cannot register netdev\n",
					     port->port_id);
		}

		port->registered = true;
		netif_carrier_off(port->netdev);
		ppe_netdev_xps_set(port);
	}

	return 0;
}

/* After this no port sends or is opened any more: the EDMA may go. */
void ppe_netdev_unregister_all(struct ppe_device *ppe_dev)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(ppe_dev->ports); i++) {
		struct ppe_port *port = ppe_dev->ports[i];

		if (!port || !port->registered)
			continue;

		unregister_netdev(port->netdev);
		port->registered = false;
		ppe_devlink_port_unregister(port);
	}
}

void ppe_netdev_destroy_all(struct ppe_device *ppe_dev)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(ppe_dev->ports); i++) {
		struct ppe_port *port = ppe_dev->ports[i];

		if (!port)
			continue;

		rtnl_lock();
		phylink_disconnect_phy(port->phylink);
		rtnl_unlock();
		phylink_destroy(port->phylink);

		kfree(port->mib);
		of_node_put(port->np);
		free_netdev(port->netdev);
		ppe_dev->ports[i] = NULL;
	}
}
