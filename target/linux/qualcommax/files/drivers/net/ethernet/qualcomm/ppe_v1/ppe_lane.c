// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Interfaces of other devices as ports of the switch, those for Wi-Fi above all.
 * Every one that takes redirected XDP frames has a port number, which addresses and
 * flows name as their destination. A frame for it comes in on the host's rings and
 * is redirected. The bridge and the routes do not see it, for the switch has done
 * their work.
 *
 * In the other direction their driver asks for every frame that it has received
 * whether the switch knows the way, and hands it over then. It enters the switch as
 * if it had arrived at the port of that number.
 */

#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/export.h>
#include <linux/hash.h>
#include <linux/hashtable.h>
#include <linux/if_arp.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/netdevice.h>
#include <linux/netfilter.h>
#include <linux/netfilter_bridge.h>
#include <linux/rtnetlink.h>
#include <linux/soc/qcom/ppe.h>
#include <net/sch_generic.h>
#include <net/xdp.h>

#include "ppe_edma.h"
#include "ppe_flow.h"
#include "ppe_l2.h"
#include "ppe_port.h"
#include "ppe_queue.h"

/* The interfaces of all switches. It changes under the RTNL. */
static DEFINE_HASHTABLE(ppe_lane_table, 5);

/*
 * An answer: the address in question, the interface, whether it is about a sender,
 * the way as from ppe_way(), and the second it was given in
 */
#define PPE_ANSWER_ADDR		GENMASK_ULL(47, 0)
#define PPE_ANSWER_LANE		GENMASK_ULL(55, 48)
#define PPE_ANSWER_SENDER	BIT_ULL(56)
#define PPE_ANSWER_WAY		GENMASK_ULL(60, 57)
#define PPE_ANSWER_TIME		GENMASK_ULL(63, 61)

static struct ppe_lane *ppe_lane_of(const struct net_device *dev)
{
	struct ppe_lane *l;

	hash_for_each_possible_rcu(ppe_lane_table, l, node, (unsigned long)dev,
				   lockdep_rtnl_is_held())
		if (rcu_access_pointer(l->dev) == dev)
			return l;

	return NULL;
}

/**
 * ppe_lane_find() - find the port number of an interface
 * @ppe: the packet engine
 * @dev: the interface
 *
 * Return: the number, or 0 if it has no lane.
 */
u8 ppe_lane_find(const struct ppe *ppe, const struct net_device *dev)
{
	const struct ppe_lane *l;

	guard(rcu)();

	l = ppe_lane_of(dev);

	return l && l->ppe == ppe ? l->number : 0;
}

static void ppe_lane_add(struct ppe *ppe, struct net_device *dev)
{
	struct ppe_lane *l;
	int n;

	n = ppe_res_get(ppe, PPE_RES_VPORT, 1, 1, "interface");
	if (n < 0)
		return;
	if (ppe_edma_get(ppe)) {
		ppe_res_put(ppe, PPE_RES_VPORT, n, 1);
		return;
	}
	ppe_host_name(ppe, n);

	l = &ppe->lanes[n];
	l->ppe = ppe;
	l->number = n;
	l->forwarding = false;
	rcu_assign_pointer(l->dev, dev);
	hash_add_rcu(ppe_lane_table, &l->node, (unsigned long)dev);

	/* The bridge names the addresses behind it once more. */
	ppe_l2_resync(ppe);
}

static void ppe_lane_del(struct ppe *ppe, u8 number)
{
	struct ppe_lane *l = &ppe->lanes[number];

	hash_del_rcu(&l->node);
	RCU_INIT_POINTER(l->dev, NULL);
	ppe_l2_lane_leave(ppe, number);
	ppe_flow_lane_leave(ppe, number);
	synchronize_net();
	ppe_edma_put(ppe);
	ppe_res_put(ppe, PPE_RES_VPORT, number, 1);
}

static int ppe_lane_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct ppe *ppe = container_of(nb, struct ppe, lane_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	bool wanted;
	u8 number;

	switch (event) {
	case NETDEV_UP:
	case NETDEV_XDP_FEAT_CHANGE:
		/* Those without hardware do not save anything by it. */
		wanted = netif_running(dev) && dev->type == ARPHRD_ETHER &&
			 dev->dev.parent && dev->netdev_ops->ndo_xdp_xmit &&
			 dev->xdp_features & NETDEV_XDP_ACT_NDO_XMIT;
		break;
	case NETDEV_GOING_DOWN:
	case NETDEV_UNREGISTER:
		wanted = false;
		break;
	case NETDEV_CHANGEUPPER:
	case NETDEV_CHANGEADDR:
		if (netif_is_bridge_master(dev) || ppe_lane_find(ppe, dev))
			ppe_l2_resync(ppe);
		return NOTIFY_DONE;
	default:
		return NOTIFY_DONE;
	}

	number = ppe_lane_find(ppe, dev);
	if (wanted && !number)
		ppe_lane_add(ppe, dev);
	else if (!wanted && number)
		ppe_lane_del(ppe, number);

	return NOTIFY_DONE;
}

/**
 * ppe_lane_again() - where the second round of a flow begins
 * @ppe: the packet engine
 * @end: to be filled in, as the end of the first round as well
 *
 * An entry of the switch translates one address of a packet. A flow between two
 * devices of the LAN by the router's public address needs both, so it has two entries.
 * The first one sends its frames to a port number behind which there is nothing but
 * the way back into the switch.
 *
 * Return: 0, or -ENOSPC if there was no number or domain left for it.
 */
int ppe_lane_again(const struct ppe *ppe, struct ppe_l2_end *end)
{
	const struct ppe_lane *l;

	for_each_ppe_lane(ppe, l) {
		if (!l->again || !l->own)
			continue;
		*end = (struct ppe_l2_end) {
			.port = PPE_PORT_CPU,
			.ports = BIT(PPE_PORT_CPU),
			.dst = l - ppe->lanes,
			.vsi = l->own,
		};
		return 0;
	}

	return -ENOSPC;
}

/**
 * ppe_lane_out() - where packets to a group enter the switch, once they are routed
 * @ppe: the packet engine
 * @dev: interface that they leave by. The RTNL is held.
 *
 * Return: the port number, or 0 if none is left or the switch does not know @dev.
 */
u8 ppe_lane_out(struct ppe *ppe, struct net_device *dev)
{
	struct ppe_lane *l, *free = NULL;

	if (is_vlan_dev(dev) && vlan_dev_vlan_proto(dev) != htons(ETH_P_8021Q))
		return 0;

	for_each_ppe_lane(ppe, l) {
		if (!l->group)
			continue;
		if (rcu_access_pointer(l->out) == dev)
			return l->to || l->vsi ? l->number : 0;
		if (!rcu_access_pointer(l->out) && !free)
			free = l;
	}
	if (!free)
		return 0;
	rcu_assign_pointer(free->out, dev);
	ppe_l2_lanes_sync(ppe);
	if (free->to || free->vsi)
		return free->number;
	ppe_lane_out_put(ppe, dev);

	return 0;
}

/**
 * ppe_lane_out_put() - an interface is no longer one that packets are routed to
 * @ppe: the packet engine
 * @dev: the interface. The RTNL is held, and no route leads there.
 */
void ppe_lane_out_put(struct ppe *ppe, const struct net_device *dev)
{
	struct ppe_lane *l;

	for_each_ppe_lane(ppe, l) {
		if (!l->group || rcu_access_pointer(l->out) != dev)
			continue;
		RCU_INIT_POINTER(l->out, NULL);
		ppe_l2_lanes_sync(ppe);
		synchronize_net();
	}
}

/**
 * ppe_lane_sync() - look at the bridges again
 * @ppe: the packet engine. The RTNL is held.
 */
void ppe_lane_sync(struct ppe *ppe)
{
	const struct ppe_res *r = &ppe->res[PPE_RES_VPORT];
	struct net_device *dev;
	unsigned int i;

	for (i = r->base; i < r->base + r->count; i++) {
		dev = rtnl_dereference(ppe->lanes[i].dev);
		if (dev)
			WRITE_ONCE(ppe->lanes[i].forwarding,
				   br_port_get_stp_state(dev) ==
				   BR_STATE_FORWARDING);
	}
	ppe_l2_lanes_sync(ppe);
}

/*
 * Does the interface want the tag that the host gets? Return an error if the bridge
 * would not let the VLAN out there.
 */
static int ppe_lane_tagged(const struct net_device *dev, u16 vid)
{
	struct bridge_vlan_info vlan;
	const struct net_device *br;

	br = netdev_master_upper_dev_get_rcu((struct net_device *)dev);
	if (!br || !netif_is_bridge_master(br) || !br_vlan_enabled(br))
		return 1;
	if (br_vlan_get_info_rcu(dev, vid, &vlan))
		return -ENOENT;

	return !(vlan.flags & BRIDGE_VLAN_INFO_UNTAGGED);
}

/* Is there anything on the interface that has to see what is sent there? */
static bool ppe_lane_hooked(const struct net_device *dev)
{
#ifdef CONFIG_NET_XGRESS
	if (rcu_access_pointer(dev->tcx_egress))
		return true;
#endif
#ifdef CONFIG_NETFILTER_EGRESS
	if (rcu_access_pointer(dev->nf_hooks_egress))
		return true;
#endif
	return rcu_dereference(netdev_get_tx_queue(dev, 0)->qdisc)->enqueue;
}

/* Does netfilter see what the bridge forwards? */
static bool ppe_bridge_hooked(const struct net_device *dev)
{
#if IS_ENABLED(CONFIG_NETFILTER_FAMILY_BRIDGE)
	const struct netns_nf *nf = &dev_net(dev)->nf;

	return rcu_access_pointer(nf->hooks_bridge[NF_BR_PRE_ROUTING]) ||
	       rcu_access_pointer(nf->hooks_bridge[NF_BR_FORWARD]) ||
	       rcu_access_pointer(nf->hooks_bridge[NF_BR_POST_ROUTING]);
#else
	return false;
#endif
}

/* May the switch send bridged frames to the interface in place of the bridge? */
static bool ppe_lane_bridges(const struct ppe_lane *l,
			     const struct net_device *dev)
{
	return READ_ONCE(l->forwarding) && !ppe_bridge_hooked(dev) &&
	       !br_port_flag_is_set(dev, BR_ISOLATED | BR_VLAN_TUNNEL);
}

/**
 * ppe_lane_takes() - can a frame be redirected to an interface?
 * @ppe: the packet engine
 * @number: port number that the switch has sent it to
 * @ph: its preheader
 * @len: its length
 * @bridged: it was bridged from a port of the switch, and not routed
 *
 * Return: false if there is no such interface, the frame is to have a tag there, or
 * the stack has to look at it.
 */
bool ppe_lane_takes(const struct ppe *ppe, u8 number, const __le32 *ph,
		    unsigned int len, bool bridged)
{
	unsigned int src = FIELD_GET(EDMA_PH_PORT, le32_to_cpu(ph[1]));
	const struct ppe_lane *l = &ppe->lanes[number];
	const struct net_device *dev = rcu_dereference(l->dev);
	u16 vid = le32_to_cpu(ph[3]) & VLAN_VID_MASK;
	u32 tags = le32_to_cpu(ph[2]);

	if (l->again)
		return true;
	if (!dev || tags & EDMA_PH_STAG || ppe_lane_hooked(dev) ||
	    len > READ_ONCE(dev->mtu) + VLAN_ETH_HLEN)
		return false;
	if (bridged && !ppe_lane_bridges(l, dev))
		return false;

	if (!(tags & EDMA_PH_CTAG))
		vid = 0;
	else if (!vid)
		return false;	/* only a priority, which the stack keeps */
	if (bridged && src < PPE_PORTS && ppe->ports[src]) {
		const struct ppe_port *port = netdev_priv(ppe->ports[src]);

		if (READ_ONCE(port->bridged) & PPE_BRIDGED_WAITS)
			return false;
		/* The port puts frames without a tag in this one. */
		if (!(tags & EDMA_PH_CTAG))
			vid = READ_ONCE(port->pvid);
	}

	return !vid || !ppe_lane_tagged(dev, vid);
}

/**
 * ppe_lane_xmit() - redirect frames to an interface
 * @ppe: the packet engine
 * @number: its port number
 * @frames: the frames
 * @n: their number
 */
void ppe_lane_xmit(struct ppe *ppe, u8 number, struct xdp_frame **frames, int n)
{
	struct net_device *dev = rcu_dereference(ppe->lanes[number].dev);
	int sent = 0;

	if (ppe->lanes[number].again || ppe->lanes[number].group) {
		ppe_xdp_send(ppe, number, READ_ONCE(ppe->lanes[number].vid),
			     PPE_WAY_ANY, frames, n);
		return;
	}
	if (likely(dev))
		sent = dev->netdev_ops->ndo_xdp_xmit(dev, n, frames,
						     XDP_XMIT_FLUSH);

	for (sent = max(sent, 0); sent < n; sent++)
		xdp_return_frame_rx_napi(frames[sent]);
}

/**
 * ppe_lane_send() - send a routed frame that is not redirected
 * @ppe: the packet engine
 * @number: port number that the switch has sent it to
 * @skb: the frame from its first byte on
 * @tagged: it has a C-tag
 * @tci: that one
 */
void ppe_lane_send(struct ppe *ppe, u8 number, struct sk_buff *skb, bool tagged,
		   u16 tci)
{
	struct net_device *dev = rcu_dereference(ppe->lanes[number].dev);
	int tag = 0;

	if (dev && tagged)
		tag = ppe_lane_tagged(dev, tci & VLAN_VID_MASK);
	if (unlikely(!dev || tag < 0 || !is_skb_forwardable(dev, skb))) {
		dev_kfree_skb_any(skb);
		return;
	}
	if (tag)
		__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021Q), tci);

	skb->dev = dev;
	skb_reset_mac_header(skb);
	skb_set_network_header(skb, ETH_HLEN);
	skb->protocol = eth_hdr(skb)->h_proto;
	dev_queue_xmit(skb);
}

/* Is there anything on the interface that has to see what arrives there? */
static bool ppe_lane_hooked_in(const struct net_device *dev)
{
#ifdef CONFIG_NETFILTER_INGRESS
	const struct nf_hook_entries *e = rcu_dereference(dev->nf_hooks_ingress);
	unsigned int i;

	/* A flowtable would do nothing that the switch does not do. */
	for (i = 0; e && i < e->num_hook_entries; i++)
		if (nf_hook_entries_get_hook_ops(e)[i]->hook_ops_type !=
		    NF_HOOK_OP_NFT_FT)
			return true;
#endif
#ifdef CONFIG_NET_XGRESS
	if (rcu_access_pointer(dev->tcx_ingress))
		return true;
#endif
	if (rcu_access_pointer(dev->xdp_prog))
		return true;

	return rcu_access_pointer(dev->rx_handler) && !netif_is_bridge_port(dev);
}

/**
 * qcom_ppe_rx_find() - can frames that an interface receives go to the switch?
 * @dev: the interface
 *
 * Call it, and what is below, in the softirq that receives, for each batch of frames and
 * under rcu_read_lock().
 *
 * Return: what to ask for each of the frames then, or NULL.
 */
struct ppe_lane *qcom_ppe_rx_find(const struct net_device *dev)
{
	struct ppe_lane *l;

	l = ppe_lane_of(dev);
	if (!l || !READ_ONCE(l->vsi) || READ_ONCE(l->ppe->edma->closed) ||
	    ppe_lane_hooked_in(dev))
		return NULL;
	if (netif_is_bridge_port(dev) &&
	    (!READ_ONCE(l->forwarding) ||
	     br_port_flag_is_set(dev, BR_PORT_LOCKED | BR_PORT_MAB |
				      BR_VLAN_TUNNEL)))
		return NULL;

	return l;
}
EXPORT_SYMBOL_GPL(qcom_ppe_rx_find);

/**
 * ppe_way() - how do the frames for a port leave?
 * @ppe: the packet engine
 * @number: number of the port, or of what else frames can be for
 *
 * A port that is full stops the ring that its frames come from. What waits for it in
 * the switch is gone in less than a millisecond at 1 Gbit/s, but takes ten times as
 * long or more on a slower link. So the frames for such a port are sent by its own ring
 * and keep no others waiting.
 *
 * Return: PPE_WAY_ANY, or that and the number of the port if it is a slow one.
 */
int ppe_way(const struct ppe *ppe, unsigned int number)
{
	const struct ppe_port *port;
	int speed;

	if (number >= PPE_PORTS || !ppe->ports[number])
		return PPE_WAY_ANY;

	port = netdev_priv(ppe->ports[number]);
	speed = READ_ONCE(port->speed);

	return speed && speed < SPEED_1000 ? PPE_WAY_ANY + number : PPE_WAY_ANY;
}

static int ppe_lane_ask(struct ppe_lane *l, const u8 *addr, bool sender)
{
	const struct net_device *dev;
	struct ppe *ppe = l->ppe;
	const struct ppe_res *r = &ppe->res[PPE_RES_VPORT];
	u8 vsi = READ_ONCE(l->vsi);
	struct ppe_fdb e;

	if (ppe_fdb_find(ppe, addr, vsi, &e) || e.dst_type != PPE_DST_PORT)
		return 0;
	if (sender) {
		if (e.dst != l->number)
			return 0;
		ppe_l2_addr_seen(ppe, addr, vsi);
		return PPE_WAY_ANY;
	}
	if (e.dst == PPE_PORT_CPU || e.dst == l->number)
		return 0;
	if (e.dst >= r->base && e.dst < r->base + r->count) {
		dev = rcu_dereference(ppe->lanes[e.dst].dev);
		if (!dev || ppe_lane_hooked(dev) ||
		    !ppe_lane_bridges(&ppe->lanes[e.dst], dev))
			return 0;
	}

	return ppe_way(ppe, e.dst);
}

/*
 * Is a sender behind the interface, or a receiver behind another port of the switch, and
 * how do its frames leave? Its table of addresses knows. An answer is good for a second.
 * A wrong one does no harm: what the switch cannot forward it gives back, and what it
 * could forward the bridge can too.
 */
static int ppe_lane_knows(struct ppe_lane *l, const u8 *addr, bool sender)
{
	u64 key, now, was, *answer;

	key = ether_addr_to_u64(addr) |
	      FIELD_PREP(PPE_ANSWER_LANE, l->number) |
	      (sender ? PPE_ANSWER_SENDER : 0);
	now = key | FIELD_PREP(PPE_ANSWER_TIME, jiffies / HZ % 8);
	answer = &l->ppe->answers[hash_64(key, ilog2(PPE_LANE_ANSWERS))];
	was = READ_ONCE(*answer);
	if (unlikely((was & ~PPE_ANSWER_WAY) != now)) {
		was = now | FIELD_PREP(PPE_ANSWER_WAY,
				       ppe_lane_ask(l, addr, sender));
		WRITE_ONCE(*answer, was);
	}

	return FIELD_GET(PPE_ANSWER_WAY, was);
}

/**
 * qcom_ppe_rx_takes() - can a received frame go to the switch?
 * @lane: where it was received, from qcom_ppe_rx_find()
 * @data: the frame, from its Ethernet header on
 * @len: its length
 *
 * The caller answers for it that the sender was allowed to send it: that it is
 * authorised, and that the frame was encrypted if it has a key.
 *
 * Return: how the frame leaves, if it may be given to qcom_ppe_rx(), or 0 if the network
 * stack has to get it.
 */
int qcom_ppe_rx_takes(struct ppe_lane *lane, const void *data, unsigned int len)
{
	const struct ethhdr *eth = data;
	const struct net_device *dev;

	if ((eth->h_proto != htons(ETH_P_IP) &&
	     eth->h_proto != htons(ETH_P_IPV6)) ||
	    len < ETH_HLEN + sizeof(struct iphdr) ||
	    is_multicast_ether_addr(eth->h_dest))
		return 0;
	if (READ_ONCE(lane->bridged) && !ppe_lane_knows(lane, eth->h_source, true))
		return 0;
	if (ether_addr_to_u64(eth->h_dest) == READ_ONCE(lane->router))
		return ppe_flow_may(lane->ppe, data, len);
	/* It may have gone since qcom_ppe_rx_find(). */
	dev = rcu_dereference(lane->dev);
	if (!dev || !READ_ONCE(lane->bridged) ||
	    br_port_flag_is_set(dev, BR_ISOLATED) || ppe_bridge_hooked(dev))
		return 0;

	return ppe_lane_knows(lane, eth->h_dest, false);
}
EXPORT_SYMBOL_GPL(qcom_ppe_rx_takes);

/**
 * qcom_ppe_rx() - give received frames to the switch
 * @lane: where they were received, from qcom_ppe_rx_find()
 * @way: how they leave, from qcom_ppe_rx_takes(). It is the same for all of them.
 * @frames: the frames, each in one buffer
 * @n: their number
 *
 * They are gone for the caller. Their pages go back to the pool when they have been
 * sent. What the switch cannot forward comes back into the stack as received by the
 * interface.
 */
void qcom_ppe_rx(struct ppe_lane *lane, int way, struct xdp_frame **frames, int n)
{
	int sent = ppe_xdp_send(lane->ppe, lane->number, READ_ONCE(lane->vid), way,
				frames, n);
	struct net_device *dev;

	if (likely(sent == n))
		return;

	dev = rcu_dereference(lane->dev);
	for (; dev && sent < n; sent++)
		dev_core_stats_rx_dropped_inc(dev);
}
EXPORT_SYMBOL_GPL(qcom_ppe_rx);

/* A number that no interface has. Without it, what it is for stays in software. */
static struct ppe_lane *ppe_lane_reserve(struct ppe *ppe, const char *what)
{
	int n = ppe_res_get(ppe, PPE_RES_VPORT, 1, 1, what);

	if (n < 0)
		return NULL;
	ppe_host_name(ppe, n);
	ppe->lanes[n].ppe = ppe;
	ppe->lanes[n].number = n;

	return &ppe->lanes[n];
}

static void ppe_lanes_free(struct ppe *ppe)
{
	const struct ppe_res *r = &ppe->res[PPE_RES_VPORT];
	struct ppe_lane *l;
	unsigned int i;

	rtnl_lock();
	for (i = r->base; i < r->base + r->count; i++) {
		l = &ppe->lanes[i];
		if (rcu_access_pointer(l->dev))
			ppe_lane_del(ppe, i);
		else if (l->again || l->group)
			ppe_res_put(ppe, PPE_RES_VPORT, i, 1);
		l->again = false;
		l->group = false;
	}
	ppe_l2_lanes_sync(ppe);
	rtnl_unlock();
}

int ppe_lane_init(struct ppe *ppe)
{
	struct ppe_lane *l;
	unsigned int i;
	int ret;

	l = ppe_lane_reserve(ppe, "second round");
	if (l)
		l->again = true;
	for (i = 0; i < PPE_LANE_GROUPS; i++) {
		l = ppe_lane_reserve(ppe, "routed groups");
		if (l)
			l->group = true;
	}
	ppe_l2_lanes_sync(ppe);
	ppe->lane_nb.notifier_call = ppe_lane_event;

	ret = register_netdevice_notifier(&ppe->lane_nb);
	if (ret)
		ppe_lanes_free(ppe);

	return ret;
}

void ppe_lane_exit(struct ppe *ppe)
{
	unregister_netdevice_notifier(&ppe->lane_nb);
	ppe_lanes_free(ppe);
}
