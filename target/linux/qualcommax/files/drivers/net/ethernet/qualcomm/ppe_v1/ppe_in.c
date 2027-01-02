// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * ppe-in0 stands for what an uplink receives. Its qdisc is the shaper of the way
 * down. The switch does that for the flows it forwards. A frame for the host
 * passes the qdisc on its way from the ring to the stack.
 *
 * The frames are put together to larger ones after that and not before: the
 * qdisc sees what is on the line, and the stack has less to do.
 */

#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>

#include "ppe_port.h"
#include "ppe_tc.h"

/* Frames that may wait for the stack. The others stay in the qdisc. */
#define PPE_IN_QUEUE		256

/**
 * struct ppe_in - the private part of ppe-in0
 * @dev: the device
 * @ppe: the packet engine
 * @port: port whose frames pass, under the RTNL
 * @queue: frames that have left the qdisc
 * @napi: gives them to the stack
 */
struct ppe_in {
	struct net_device *dev;
	struct ppe *ppe;
	struct ppe_port *port;
	struct sk_buff_head queue;
	struct napi_struct napi;
};

/* A frame of the port, as the stack would get it. It goes on as if redirected. */
void ppe_in_take(struct net_device *dev, struct sk_buff *skb)
{
	skb_reset_network_header(skb);
	skb_reset_mac_len(skb);
	skb_push_rcsum(skb, ETH_HLEN);
	skb->skb_iif = skb->dev->ifindex;
	skb->dev = dev;
	skb_set_redirected(skb, true);
	dev_queue_xmit(skb);
}

/* A rule in software would redirect the frame again. It is not to see it. */
static void ppe_in_hide(const struct ppe_in *in, struct sk_buff *skb)
{
#ifdef CONFIG_NET_XGRESS
	const struct ppe_port *port = netdev_priv(skb->dev);

	skb->tc_skip_classify = !ppe_port_check(skb->dev) ||
				rcu_access_pointer(port->in) != in->dev;
#endif
}

static bool ppe_in_back(struct ppe_in *in, struct sk_buff *skb)
{
	struct net_device *dev;

	dev = dev_get_by_index_rcu(dev_net(in->dev), skb->skb_iif);
	if (!dev)
		return false;

	skb_reset_redirect(skb);
	skb->dev = dev;
	ppe_in_hide(in, skb);
	skb_pull_rcsum(skb, skb->mac_len);

	return true;
}

static int ppe_in_poll(struct napi_struct *napi, int budget)
{
	struct ppe_in *in = container_of(napi, struct ppe_in, napi);
	struct sk_buff *skb;
	int done;

	guard(rcu)();

	for (done = 0; done < budget; done++) {
		skb = skb_dequeue(&in->queue);
		if (!skb)
			break;
		dev_sw_netstats_rx_add(in->dev, skb->len);
		if (unlikely(!ppe_in_back(in, skb))) {
			dev_core_stats_rx_dropped_inc(in->dev);
			dev_kfree_skb_any(skb);
			continue;
		}
		napi_gro_receive(napi, skb);
	}

	if (netif_queue_stopped(in->dev) &&
	    skb_queue_len_lockless(&in->queue) <= PPE_IN_QUEUE / 2)
		netif_wake_queue(in->dev);
	if (done < budget)
		napi_complete_done(napi, done);

	return done;
}

static netdev_tx_t ppe_in_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct ppe_in *in = netdev_priv(dev);

	/* What the host itself sends here has nowhere to go. */
	if (unlikely(!skb_is_redirected(skb) || !skb->from_ingress ||
		     !skb->skb_iif)) {
		dev_core_stats_tx_dropped_inc(dev);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	dev_sw_netstats_tx_add(dev, 1, skb->len);
	skb_queue_tail(&in->queue, skb);
	/* The poll after that wakes it. */
	if (skb_queue_len_lockless(&in->queue) >= PPE_IN_QUEUE)
		netif_stop_queue(dev);
	napi_schedule(&in->napi);

	return NETDEV_TX_OK;
}

/**
 * ppe_in_attach() - have a port's frames pass the device, or no port's
 * @dev: ppe-in0
 * @port: the port, or NULL
 */
void ppe_in_attach(struct net_device *dev, struct ppe_port *port)
{
	struct ppe_in *in = netdev_priv(dev);
	struct ppe_port *was = in->port;

	ASSERT_RTNL();

	if (was == port)
		return;
	if (was)
		RCU_INIT_POINTER(was->in, NULL);
	in->port = port;
	if (port && netif_running(dev))
		rcu_assign_pointer(port->in, dev);
}

static int ppe_in_open(struct net_device *dev)
{
	struct ppe_in *in = netdev_priv(dev);

	napi_enable(&in->napi);
	netif_start_queue(dev);
	if (in->port)
		rcu_assign_pointer(in->port->in, dev);

	return 0;
}

static int ppe_in_stop(struct net_device *dev)
{
	struct ppe_in *in = netdev_priv(dev);

	if (in->port) {
		RCU_INIT_POINTER(in->port->in, NULL);
		synchronize_net();
	}
	napi_disable(&in->napi);
	skb_queue_purge(&in->queue);

	return 0;
}

static int ppe_in_setup_tc(struct net_device *dev, enum tc_setup_type type,
			   void *data)
{
	struct ppe_in *in = netdev_priv(dev);

	return ppe_tc_setup(in->ppe, PPE_SHAPE_DOWN, NULL, type, data);
}

static int ppe_in_set_features(struct net_device *dev,
			       netdev_features_t features)
{
	struct ppe_in *in = netdev_priv(dev);

	ppe_tc_features(in->ppe, PPE_SHAPE_DOWN, NULL,
			dev->features ^ features, features);

	return 0;
}

static const struct net_device_ops ppe_in_ops = {
	.ndo_open		= ppe_in_open,
	.ndo_stop		= ppe_in_stop,
	.ndo_start_xmit		= ppe_in_xmit,
	.ndo_setup_tc		= ppe_in_setup_tc,
	.ndo_set_features	= ppe_in_set_features,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_set_mac_address	= eth_mac_addr,
};

static void ppe_in_setup(struct net_device *dev)
{
	ether_setup(dev);
	dev->netdev_ops = &ppe_in_ops;
	dev->needs_free_netdev = true;
	dev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	dev->lltx = true;
	dev->flags |= IFF_NOARP;
	dev->flags &= ~IFF_MULTICAST;
	dev->priv_flags &= ~IFF_TX_SKB_SHARING;
	netif_keep_dst(dev);
	eth_hw_addr_random(dev);

	/* Frames go on as they are, whatever is still to be done to them. */
	dev->hw_features = NETIF_F_SG | NETIF_F_FRAGLIST | NETIF_F_HW_CSUM |
			   NETIF_F_GSO_SOFTWARE | NETIF_F_GSO_PPPOE |
			   NETIF_F_HIGHDMA |
			   NETIF_F_HW_VLAN_CTAG_TX | NETIF_F_HW_VLAN_STAG_TX |
			   NETIF_F_HW_TC;
	dev->features = dev->hw_features;
	dev->max_mtu = 0;
	netif_set_tso_max_size(dev, GSO_MAX_SIZE);
}

/**
 * ppe_in_create() - register ppe-in0
 * @ppe: the packet engine
 *
 * Return: the device or an error pointer.
 */
struct net_device *ppe_in_create(struct ppe *ppe)
{
	struct net_device *dev;
	struct ppe_in *in;
	int ret;

	dev = alloc_netdev(sizeof(*in), "ppe-in%d", NET_NAME_ENUM,
			   ppe_in_setup);
	if (!dev)
		return ERR_PTR(-ENOMEM);

	SET_NETDEV_DEV(dev, ppe->dev);
	in = netdev_priv(dev);
	in->dev = dev;
	in->ppe = ppe;
	skb_queue_head_init(&in->queue);
	netif_napi_add(dev, &in->napi, ppe_in_poll);

	ret = register_netdev(dev);
	if (ret) {
		free_netdev(dev);
		return ERR_PTR(ret);
	}

	return dev;
}
