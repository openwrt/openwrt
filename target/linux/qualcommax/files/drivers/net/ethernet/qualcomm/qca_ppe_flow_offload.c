// SPDX-License-Identifier: GPL-2.0-or-later OR MIT
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */
/* netfilter flowtable offload for the Qualcomm PPE.
 *
 * The kernel hands us one rule per direction of a connection; each becomes one
 * PPE flow entry, and the two are unrelated as far as this driver is concerned.
 * A rule that rewrites the source address is an SNAT entry, one that rewrites
 * the destination is a DNAT entry, and one that rewrites neither is a plain
 * route. The hardware overlays the SNAT and DNAT fields on the same bits, so a
 * rule that rewrites both is declined and stays in software.
 *
 * Three side tables carry what does not fit in the flow entry: the egress L3
 * interface holds the source MAC and the PPPoE session, the nexthop holds the
 * destination MAC, the egress port, the VLAN tag and the DNAT address, and the
 * public-address table holds the SNAT address. All three are shared between
 * flows that need the same contents and are reference counted.
 */

#include <linux/bitfield.h>
#include <linux/qca_edma.h>
#include <linux/hash.h>
#include <linux/if_pppox.h>
#include <linux/if_vlan.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/ppp_defs.h>
#include <linux/rhashtable.h>
#include <linux/unaligned.h>
#include <net/dsa.h>
#include <net/flow_offload.h>
#include <net/dsfield.h>
#include <net/gso.h>
#include <net/dst_metadata.h>
#include <net/ipv6.h>
#include <linux/netfilter_netdev.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/netfilter/nf_flow_table.h>
#include <net/pkt_cls.h>
#include <net/sch_generic.h>
#include <net/tcp.h>

#include "qca_ppe.h"

struct ppe_flow_data {
	struct ethhdr eth;
	u16 addr_type;
	u8 l4proto;

	__be32 v4_src, v4_dst, v4_src_new, v4_dst_new;
	struct in6_addr v6_src, v6_dst;
	__be16 sport, dport, sport_new, dport_new;

	u16 vlan_id;
	bool vlan_valid;
	u16 ivid;
	u16 pppoe_sid;
	bool pppoe_valid;

	struct net_device *odev;
	/* The profile the entry is given; filled only where the flowtable
	 * reports a priority, and zero means DSCP still decides.
	 */
	u8 priority;
};

struct ppe_flow_entry {
	/* What ppe_flow_xmit() reads, first so that it shares a cache line:
	 * the egress, and the tuple every frame of the flow leaves the PPE
	 * with, after translation, source first.
	 */
	u64 xdev;
	/* The device xdev names, by pointer: set with the index and cleared by
	 * the netdev notifier when the device unregisters, before the grace
	 * period its readers are bound by.
	 */
	struct net_device __rcu *xndev;
	unsigned long ct;
	u16 vid;
	u8 xport;
	u8 dscp;
	union {
		__be32 v4[2];
		struct in6_addr v6[2];
	} addr;
	__be16 port[2];
	u8 proto;
	bool v6;

	struct rhash_head node;
	struct list_head list;
	struct flow_block *block;
	unsigned long cookie;
	u32 index;
	u32 words[PPE_FLOW_ENTRY_WORDS_V6];
	u8 nwords;
	u32 hwords[PPE_HOST_ENTRY_WORDS_V6];
	u8 nhwords;
	u8 profile;
	u8 quiet;
	bool sparse;
	u8 src_if;
	u32 host_index;
	int nexthop;
	int my_mac;
	int l3_if;
	int eg_l3_if;
	int pub_ip;
	int uplink;
	int in_uplink;
	int session;
	struct ppe_vp_flow vpf;
	u8 iport;
	u8 oport;
	u16 ivid;
	u16 ovid;
	u64 packets;
	u64 bytes;
	u64 unread_packets;
	u64 unread_bytes;
	unsigned long last_used;
	struct rcu_head rcu;
};

/* One bound flowtable block. Entries remember which block installed them,
 * because a dying flowtable unbinds from every port before the core flushes
 * its flows - the FLOW_CLS_DESTROY commands never arrive, and the block
 * callback's release, which the core invokes after the last unbind, is the
 * one point where that block's flows are known dead.
 */
struct ppe_flow_block {
	struct list_head list;
	/* NULL from ppe_flow_offload_stop() until a new bind of the block */
	struct qca_ppe_priv *priv;
	struct flow_block *block;
	/* The namespace of the flowtable, which its ingress ifindex is in */
	struct net *net;
};

static const struct rhashtable_params ppe_flow_ht_params = {
	.head_offset = offsetof(struct ppe_flow_entry, node),
	.key_offset = offsetof(struct ppe_flow_entry, cookie),
	.key_len = sizeof(unsigned long),
	.automatic_shrinking = true,
};

/* Reference-counted allocation over one hardware side table. Entries are
 * compared by content so that every flow leaving by the same nexthop, or
 * sourced from the same MAC, shares one slot; without that, the nexthops would
 * run out long before the flow entries do.
 */
static int ppe_res_get(struct ppe_res *tbl, u32 count, const u32 *words,
		       int nwords)
{
	int free_idx = -1;
	u32 i;

	for (i = 0; i < count; i++) {
		if (!tbl[i].refcount) {
			if (free_idx < 0)
				free_idx = i;
			continue;
		}
		if (!memcmp(tbl[i].words, words, nwords * sizeof(*words))) {
			tbl[i].refcount++;
			return i;
		}
	}

	if (free_idx < 0)
		return -ENOSPC;

	memcpy(tbl[free_idx].words, words, nwords * sizeof(*words));
	tbl[free_idx].refcount = 1;

	return free_idx;
}

static bool ppe_res_put(struct ppe_res *tbl, int idx)
{
	if (idx < 0)
		return false;

	return --tbl[idx].refcount == 0;
}

/* The hardware find-or-creates a host entry from the source address, so every
 * flow from one host lands on the same slot and the slot outlives any single
 * flow that referenced it.
 */
static void ppe_host_ref_get(struct qca_ppe_priv *priv, u32 index)
{
	priv->host_ref[index]++;
}

static void ppe_host_ref_put(struct qca_ppe_priv *priv, u32 index)
{
	if (!--priv->host_ref[index])
		ppe_host_del(priv, index);
}

/* The age of the entry in @index, or -ENOENT if the slot no longer holds this
 * flow. Word 0 on its own is not an identity - its host index, protocol and
 * forwarding type are shared by every flow of one client - so a slot the
 * hardware aged out and handed to a sibling would read back as still ours.
 */
static int ppe_flow_entry_age(struct qca_ppe_priv *priv,
			      struct ppe_flow_entry *entry)
{
	u32 w[PPE_FLOW_ENTRY_WORDS_V6];
	u32 age;
	int ret;

	/* Only a read that says the slot is empty means the flow is gone; any
	 * other failure leaves it unknown, and reporting "gone" would strand a
	 * live entry pointing at side-table slots about to be handed on.
	 */
	ret = ppe_flow_entry_read(priv, entry->index, w, entry->nwords);
	if (ret)
		return ret;

	age = FIELD_GET(PPE_FLOW_E_AGE_MASK, w[0]);
	w[0] &= ~PPE_FLOW_E_AGE_MASK;

	if (memcmp(w, entry->words, entry->nwords * sizeof(*w)))
		return -ENOENT;

	return age;
}

static void ppe_tbl_write(struct qca_ppe_priv *priv, u32 reg, const u32 *words,
			  int nwords)
{
	int i;

	for (i = 0; i < nwords; i++)
		regmap_write(priv->regmap, reg + i * 4, words[i]);
}

static void ppe_tbl_clear(struct qca_ppe_priv *priv, u32 reg, int nwords)
{
	int i;

	for (i = 0; i < nwords; i++)
		regmap_write(priv->regmap, reg + i * 4, 0);
}

/* An entry of a multi-word table takes the write to its last word as the
 * commit: a word 0 written on its own is staged and reads back unchanged.
 *
 * MRU is also how an interface is retired: teardown clears the entry, leaving
 * MRU 0, so a frame still matching a flow whose interface is gone fails the
 * MRU check and L3_ROUTE_CTRL decides what happens to it. The driver never
 * writes that register and depends on its reset, which redirects to the CPU;
 * writing it is how teardown would become a black hole.
 */
static void ppe_l3_if_mtu_set(struct qca_ppe_priv *priv, u32 vsi, u32 mtu)
{
	u32 words[PPE_L3_IF_WORDS];
	int i;

	/* A bridge takes an mtu wider than the field holds, and the value that
	 * survives the truncation reads back as a retired interface.
	 */
	mtu = min_t(u32, mtu, FIELD_MAX(PPE_L3_IF_MRU));

	for (i = 0; i < PPE_L3_IF_WORDS; i++)
		regmap_read(priv->regmap, PPE_IN_L3_IF_TBL(vsi) + i * 4,
			    &words[i]);

	words[0] &= ~(PPE_L3_IF_MRU | PPE_L3_IF_MTU);
	words[0] |= FIELD_PREP(PPE_L3_IF_MRU, mtu) |
		    FIELD_PREP(PPE_L3_IF_MTU, mtu);

	ppe_tbl_write(priv, PPE_IN_L3_IF_TBL(vsi), words, PPE_L3_IF_WORDS);
}

/* The egress half of an L3 interface answers the mtu check and nothing else:
 * no route enables and no my-mac bitmap, because no VSI resolves to it.
 */
static void ppe_eg_l3_if_mtu_set(struct qca_ppe_priv *priv, u32 idx, u32 mtu)
{
	u32 words[PPE_L3_IF_WORDS] = {};

	words[0] = FIELD_PREP(PPE_L3_IF_MRU, mtu) |
		   FIELD_PREP(PPE_L3_IF_MTU, mtu);

	ppe_tbl_write(priv, PPE_IN_L3_IF_TBL(idx), words, PPE_L3_IF_WORDS);
}

static void ppe_entry_set_addr6(u32 *words, u32 offset,
				const struct in6_addr *addr)
{
	int i;

	/* The hardware stores the address least significant word first. */
	for (i = 3; i >= 0; i--)
		ppe_entry_set(words, offset + (3 - i) * 32, 32,
			      ntohl(addr->s6_addr32[i]));
}

/* GRE is the one protocol the flowtable offers whose tuple has no ports: the
 * entry keys on the IP protocol instead, which the hardware selects by naming
 * no L4 protocol at all.
 */
static int ppe_flow_proto(u8 l4proto)
{
	switch (l4proto) {
	case IPPROTO_TCP:
		return PPE_FLOW_PROTO_TCP;
	case IPPROTO_UDP:
		return PPE_FLOW_PROTO_UDP;
	case IPPROTO_GRE:
		return PPE_FLOW_PROTO_OTHER;
	default:
		return -EOPNOTSUPP;
	}
}

static int ppe_flow_mangle_eth(const struct flow_action_entry *act,
			       struct ethhdr *eth)
{
	void *dest = (void *)eth + act->mangle.offset;
	const void *src = &act->mangle.val;

	/* The core writes the egress header as mangles at byte offsets into
	 * struct ethhdr, so the destination follows from the offset alone.
	 */
	if (act->mangle.offset > 8)
		return -EOPNOTSUPP;

	if (act->mangle.mask == 0xffff) {
		src += 2;
		dest += 2;
	}

	memcpy(dest, src, act->mangle.mask ? 2 : 4);

	return 0;
}

static int ppe_flow_mangle_ports(const struct flow_action_entry *act,
				 struct ppe_flow_data *data)
{
	u32 val = ntohl(act->mangle.val);

	switch (act->mangle.offset) {
	case 0:
		if (act->mangle.mask == ~htonl(0xffff))
			data->dport_new = cpu_to_be16(val);
		else
			data->sport_new = cpu_to_be16(val >> 16);
		break;
	case 2:
		data->dport_new = cpu_to_be16(val);
		break;
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

static int ppe_flow_mangle_ipv4(const struct flow_action_entry *act,
				struct ppe_flow_data *data)
{
	__be32 *dest;

	switch (act->mangle.offset) {
	case offsetof(struct iphdr, saddr):
		dest = &data->v4_src_new;
		break;
	case offsetof(struct iphdr, daddr):
		dest = &data->v4_dst_new;
		break;
	default:
		return -EOPNOTSUPP;
	}

	memcpy(dest, &act->mangle.val, sizeof(u32));

	return 0;
}

/* An ifindex names a device only within its namespace, and a port can be
 * moved to another one.
 */
static int ppe_flow_port_by_ifindex(struct qca_ppe_priv *priv,
				    const struct net *net, int ifindex)
{
	struct dsa_port *dp;

	dsa_switch_for_each_user_port(dp, &priv->ds)
		if (dp->user && dp->user->ifindex == ifindex &&
		    net_eq(dev_net(dp->user), net))
			return dp->index;

	return -EOPNOTSUPP;
}

/* Whether the uplink's VLAN, if it has one, is the single 802.1Q tag that the
 * switch side builds and matches: the uplink this driver sets up keys on the
 * C-tag VID and pushes a C-tag, and a flow whose tag is another protocol stays
 * in software (ppe_flow_offload_replace()).
 */
static bool ppe_flow_ul_ctag(const struct qca_ppe_priv *priv)
{
	return !priv->ul_vid || priv->ul_tpid == htons(ETH_P_8021Q);
}

/* A flowtable flow ends at the first device of its path with a qdisc or a tc
 * hook, which on a shaped uplink is the WAN's L3 device: the shaper's
 * redirect sits there, in a clsact that ends both directions of the flow.
 * The PPE shapes that uplink's flows itself, through the shaper devices, so
 * such a flow is still built whole in hardware, from the port, VLAN, session
 * and addresses the driver keeps for the uplink; a direction without a
 * shaper is forwarded at line rate (ppe_flow_shape()). Without a shaper of
 * this driver the qdisc on that device is someone else's, and the flow stays
 * in software to pass it. The device is the one ppe_flow_shaper_path()
 * resolves the uplink from.
 */
static bool ppe_flow_uplink_dev(struct qca_ppe_priv *priv, int ifindex)
{
	lockdep_assert_held(&priv->flow_lock);

	return ifindex && ifindex == (priv->uplink_dev ?: priv->ul_shaper) &&
	       priv->ul_port >= 0 && ppe_flow_ul_ctag(priv) &&
	       (priv->ul_shaper || priv->dl_shaper);
}

/* The L3 interface an untagged frame of the port resolves: its VSI's for a
 * bridged port, and for a port outside every bridge an interface of its own,
 * which the port is bound to or, while it carries a tagged uplink, its private
 * untagged VSI names (ppe_port_l3_if_update()).
 */
static u32 ppe_port_l3_if(struct qca_ppe_priv *priv, int port)
{
	if (priv->port_br_dev[port])
		return priv->port_vsi[port];

	return PPE_PORT_L3_IF(port);
}

/* An ingress L3 interface that routes, accepts any of our addresses rather
 * than tracking which MY_MAC entry belongs to which interface (the table only
 * holds our own), and hands an expiring TTL to the CPU.
 */
static void ppe_l3_if_route_init(struct qca_ppe_priv *priv, u32 idx, u32 mtu)
{
	regmap_write(priv->regmap, PPE_IN_L3_IF_TBL(idx),
		     PPE_L3_IF_IPV4_ROUTE_EN | PPE_L3_IF_IPV6_ROUTE_EN);
	regmap_write(priv->regmap, PPE_IN_L3_IF_TBL(idx) + 4,
		     FIELD_PREP(PPE_L3_IF_TTL_EXCEED_CMD,
				PPE_L3_IF_TTL_EXCEED_TO_CPU) |
		     FIELD_PREP(PPE_L3_IF_MAC_BITMAP, GENMASK(7, 0)));
	ppe_l3_if_mtu_set(priv, idx, mtu);
}

/* A VSI's ingress interface, numbered as the VSI, is programmed with the first
 * user and cleared with the last.
 */
static void ppe_l3_if_get(struct qca_ppe_priv *priv, u32 l3_if, u32 mtu)
{
	if (priv->l3_if_ref[l3_if]++)
		return;

	ppe_l3_if_route_init(priv, l3_if, mtu);
	regmap_write(priv->regmap, PPE_L3_VSI_TBL(l3_if),
		     PPE_L3_VSI_IF_VALID | FIELD_PREP(PPE_L3_VSI_IF_INDEX, l3_if));
}

static void ppe_l3_if_put(struct qca_ppe_priv *priv, u32 l3_if)
{
	if (--priv->l3_if_ref[l3_if])
		return;

	regmap_write(priv->regmap, PPE_L3_VSI_TBL(l3_if), 0);
	ppe_tbl_clear(priv, PPE_IN_L3_IF_TBL(l3_if), PPE_L3_IF_WORDS);
}

/**
 * ppe_flow_port_l3_if_init - program a user port's own L3 interface
 * @priv: the switch
 * @port: the user port, outside every bridge
 *
 * The interface stays programmed for the switch's lifetime, so no window
 * exists in which a standalone port's frames resolve another interface;
 * ppe_flow_port_l3_if_mtu() keeps its mtu.
 */
void ppe_flow_port_l3_if_init(struct qca_ppe_priv *priv, int port)
{
	lockdep_assert_held(&priv->vlan_lock);

	ppe_l3_if_route_init(priv, PPE_PORT_L3_IF(port), ETH_DATA_LEN + ETH_HLEN);
	ppe_port_l3_if_set(priv, port, true);
}

/**
 * ppe_flow_port_l3_if_mtu - follow a user port's mtu on its own L3 interface
 * @priv: the switch
 * @port: the user port
 * @mtu: the port's new mtu
 */
void ppe_flow_port_l3_if_mtu(struct qca_ppe_priv *priv, int port, int mtu)
{
	guard(mutex)(&priv->vlan_lock);

	ppe_l3_if_mtu_set(priv, PPE_PORT_L3_IF(port), mtu + ETH_HLEN);
}

static int ppe_flow_ingress_l3_if(struct qca_ppe_priv *priv, int iport,
				  u16 vid);

static unsigned long ppe_port_tagged_uplinks(struct qca_ppe_priv *priv,
					     int port)
{
	unsigned long mask = 0;
	int i;

	for (i = 0; i < PPE_PPPOE_SESSIONS; i++)
		if (priv->uplink[i].ref && priv->uplink[i].port == port &&
		    priv->uplink[i].vid)
			mask |= BIT(i);

	return mask;
}

/**
 * ppe_port_l3_if_update - resolve a port's untagged frames to its interface
 * @priv: the switch
 * @port: the user port
 *
 * A bound port interface (L3_VP_PORT_TBL) wins over the interface of the VSI
 * a VLAN translation rule classifies a frame into, so a bound port would key
 * every frame of its tagged uplinks on its own interface, where none of their
 * flows is. Only the PPPoE session entry, which names its interface, is
 * resolved ahead of it. A standalone port that carries a tagged uplink is
 * therefore unbound, and its untagged frames are classified into a VSI of
 * their own whose L3_VSI_TBL entry names the port's interface: they keep
 * resolving the interface their flows and an untagged PPPoE session are keyed
 * on, and the tagged ones resolve their uplink's. A port without a tagged
 * uplink stays bound in VSI 0 and holds no VSI. While the port stays outside
 * a bridge, each switch-over is ordered so that its untagged frames resolve
 * the port's interface throughout.
 *
 * Return: 0, or -ENOSPC when no VSI is left; the port is then bound, and the
 * frames of its tagged uplinks resolve its own interface.
 */
static int ppe_port_l3_if_update(struct qca_ppe_priv *priv, int port)
{
	bool standalone = !priv->port_br_dev[port];
	bool own = standalone && ppe_port_tagged_uplinks(priv, port);
	u32 vsi = priv->port_untag_vsi[port];
	int ret = 0;

	lockdep_assert_held(&priv->vlan_lock);

	if (own && !vsi) {
		ret = ppe_vsi_alloc(priv);
		if (ret >= 0) {
			vsi = ret;
			ppe_vsi_member_set(priv, vsi,
					   BIT(port) | BIT(QCA_PPE_CPU_PORT));
			regmap_write(priv->regmap, PPE_L3_VSI_TBL(vsi),
				     PPE_L3_VSI_IF_VALID |
				     FIELD_PREP(PPE_L3_VSI_IF_INDEX,
						PPE_PORT_L3_IF(port)));
			ppe_port_vsi_set(priv, port, vsi);
			priv->port_untag_vsi[port] = vsi;
			ret = 0;
		} else {
			own = false;
		}
	}

	ppe_port_l3_if_set(priv, port, standalone && !own);

	if (!own && vsi) {
		ppe_port_vsi_set(priv, port, priv->port_vsi[port]);
		regmap_write(priv->regmap, PPE_L3_VSI_TBL(vsi), 0);
		ppe_vsi_free(priv, vsi);
		priv->port_untag_vsi[port] = 0;
	}

	return ret;
}

static int ppe_uplink_find(struct qca_ppe_priv *priv, int port, u16 vid)
{
	int i;

	for (i = 0; i < PPE_PPPOE_SESSIONS; i++)
		if (priv->uplink[i].ref && priv->uplink[i].port == port &&
		    priv->uplink[i].vid == vid)
			return i;

	return -ENOENT;
}

/* Make an uplink route its ingress traffic in hardware, so the download
 * direction of an offloaded connection reaches the flow lookup on its inner
 * tuple.
 *
 * A dedicated VSI keeps a tagged uplink out of any L2 domain: the ingress VLAN
 * is classified into it with the 802.1Q tag stripped, and the VSI carries a
 * routing L3 interface holding the router's MAC. A frame that misses the flow
 * table is still forwarded to the CPU, with the tag the hardware stripped
 * re-added on that path, so the software stack sees on-wire frames throughout.
 * The MRU leaves room for the tag and a PPPoE header whether or not either is
 * there. An untagged uplink, which only PPPoE makes, has no VSI of its own.
 */
static void ppe_uplink_put(struct qca_ppe_priv *priv, int i);

static int ppe_uplink_get(struct qca_ppe_priv *priv, int port, u16 vid,
			  const u8 *mac, u32 mtu)
{
	u32 words[PPE_MY_MAC_WORDS] = {};
	struct ppe_uplink *up;
	int i, vsi = -1, l3_if, xlt = -1, ret;

	i = ppe_uplink_find(priv, port, vid);
	if (i >= 0) {
		priv->uplink[i].ref++;
		return i;
	}

	for (i = 0; i < PPE_PPPOE_SESSIONS && priv->uplink[i].ref; i++)
		;
	if (i == PPE_PPPOE_SESSIONS)
		return -ENOSPC;
	up = &priv->uplink[i];

	/* The translation rule shares one table with the bridge VLANs, so its
	 * index comes from the allocator they share.
	 */
	if (vid) {
		xlt = ppe_xlt_idx_alloc(priv);
		if (xlt < 0)
			return xlt;
	}

	if (vid) {
		vsi = ppe_vsi_alloc(priv);
		if (vsi < 0) {
			ret = vsi;
			goto err_xlt;
		}
		ppe_vsi_member_set(priv, vsi,
				   BIT(port) | BIT(QCA_PPE_CPU_PORT));
		l3_if = vsi;
	} else {
		/* Nothing tells the port's untagged frames apart, and the
		 * flowtable's key does not say which of its flows came in
		 * over PPPoE: the session routes on the interface the port's
		 * other untagged frames resolve, so that every flow from the
		 * port is keyed on the one interface its frames reach.
		 */
		l3_if = ppe_flow_ingress_l3_if(priv, port, 0);
		if (l3_if < 0)
			return l3_if;
		if (l3_if < PPE_VSI_MAX)
			ppe_l3_if_get(priv, l3_if,
				      priv->port_br_dev[port]->mtu + ETH_HLEN);
	}

	ppe_entry_set(words, PPE_MY_MAC_ADDR_OFF, PPE_MY_MAC_ADDR_LEN,
		      ether_addr_to_u64(mac));
	ppe_entry_set(words, PPE_MY_MAC_VALID_OFF, PPE_MY_MAC_VALID_LEN, 1);
	ret = ppe_res_get(priv->my_mac, PPE_MY_MAC_ENTRIES, words,
			  PPE_MY_MAC_WORDS);
	if (ret < 0)
		goto err_l3_if;
	up->mymac = ret;
	if (priv->my_mac[ret].refcount == 1)
		ppe_tbl_write(priv, PPE_MY_MAC_TBL(ret), words, PPE_MY_MAC_WORDS);

	if (vid) {
		ppe_l3_if_route_init(priv, vsi,
				     mtu + VLAN_ETH_HLEN + PPPOE_SES_HLEN);
		regmap_write(priv->regmap, PPE_L3_VSI_TBL(vsi),
			     PPE_L3_VSI_IF_VALID |
			     FIELD_PREP(PPE_L3_VSI_IF_INDEX, vsi));
	}

	if (vid) {
		/* The L3 stage does not parse through a residual 802.1Q tag:
		 * a PPPoE session is only recognised, and the inner tuple
		 * only reaches the flow lookup, once the rule also strips the
		 * tag. The hardware re-adds it toward the CPU (below), so a
		 * frame that misses the flow table still reaches the software
		 * stack in its on-wire form. Action and re-tag are in place
		 * before the rule goes live.
		 */
		regmap_write(priv->regmap, PPE_XLT_ACTION_TBL(xlt),
			     FIELD_PREP(PPE_XLT_CVID_CMD, PPE_XLT_CVID_DEL));
		regmap_write(priv->regmap, PPE_XLT_ACTION_W1(xlt),
			     PPE_XLT_VSI_CMD | FIELD_PREP(PPE_XLT_VSI, vsi));

		/* An egress translation rule, keyed on the VSI, puts the tag
		 * back on everything leaving toward the CPU port. Nothing else
		 * uses the egress table, so the ingress index names its entry
		 * too rather than needing a second allocator.
		 */
		regmap_write(priv->regmap, PPE_EG_XLT_ACTION(xlt),
			     FIELD_PREP(PPE_EG_XLT_CVID_CMD,
					PPE_EG_XLT_CVID_ADD) |
			     FIELD_PREP(PPE_EG_XLT_CVID, vid));
		regmap_write(priv->regmap, PPE_EG_XLT_ACTION_W1(xlt), 0);
		regmap_write(priv->regmap, PPE_EG_XLT_RULE(xlt),
			     PPE_EG_XLT_VALID |
			     FIELD_PREP(PPE_EG_XLT_PORT_BMP,
					BIT(QCA_PPE_CPU_PORT)) |
			     PPE_EG_XLT_VSI_INCL |
			     FIELD_PREP(PPE_EG_XLT_VSI, vsi) |
			     PPE_EG_XLT_VSI_VALID |
			     FIELD_PREP(PPE_EG_XLT_SKEY_FMT,
					PPE_XLT_SKEY_UNTAGGED));
		regmap_write(priv->regmap, PPE_EG_XLT_RULE_W1(xlt),
			     FIELD_PREP(PPE_EG_XLT_CKEY_FMT,
					PPE_XLT_SKEY_UNTAGGED));

		/* The frame-format fields are match bitmaps: a zero matches no
		 * frame at all. The uplink is single (C-)tagged, so the S-tag
		 * side must accept the untagged format for the rule to hit.
		 */
		regmap_write(priv->regmap, PPE_XLT_RULE_TBL(xlt),
			     PPE_XLT_VALID |
			     FIELD_PREP(PPE_XLT_PORT_BMP, BIT(port)) |
			     FIELD_PREP(PPE_XLT_SKEY_FMT,
					PPE_XLT_SKEY_UNTAGGED));
		regmap_write(priv->regmap, PPE_XLT_RULE_W1(xlt),
			     FIELD_PREP(PPE_XLT_CKEY_FMT_1,
					PPE_XLT_CKEY_TAGGED >> 1) |
			     PPE_XLT_CKEY_VID_INCL |
			     FIELD_PREP(PPE_XLT_CKEY_VID, vid));
		regmap_write(priv->regmap, PPE_XLT_RULE_TBL(xlt) + 8, 0);
	}

	up->ref = 1;
	up->port = port;
	up->vid = vid;
	up->vsi = vsi;
	up->l3_if = l3_if;
	up->xlt = xlt;

	if (vid) {
		ret = ppe_port_l3_if_update(priv, port);
		if (ret) {
			ppe_uplink_put(priv, i);
			return ret;
		}
	}

	return i;

err_l3_if:
	if (vid)
		ppe_vsi_free(priv, vsi);
	else if (l3_if < PPE_VSI_MAX)
		ppe_l3_if_put(priv, l3_if);
err_xlt:
	if (xlt >= 0)
		ppe_xlt_idx_free(priv, &xlt);
	return ret;
}

/* An untagged uplink shares the interface the port's untagged frames resolve,
 * which outlives it: stop terminating PPPoE there once no untagged uplink of a
 * port that resolves it is left.
 */
static void ppe_uplink_pppoe_end(struct qca_ppe_priv *priv,
				 const struct ppe_uplink *up)
{
	u32 w[PPE_L3_IF_WORDS];
	int i;

	for (i = 0; i < PPE_PPPOE_SESSIONS; i++)
		if (priv->uplink[i].ref && !priv->uplink[i].vid &&
		    priv->uplink[i].l3_if == up->l3_if)
			return;

	for (i = 0; i < PPE_L3_IF_WORDS; i++)
		regmap_read(priv->regmap, PPE_IN_L3_IF_TBL(up->l3_if) + i * 4,
			    &w[i]);
	w[1] &= ~PPE_L3_IF_PPPOE_EN;
	ppe_tbl_write(priv, PPE_IN_L3_IF_TBL(up->l3_if), w, PPE_L3_IF_WORDS);
}

static void ppe_uplink_put(struct qca_ppe_priv *priv, int i)
{
	struct ppe_uplink *up = &priv->uplink[i];
	int xlt = up->xlt;

	if (--up->ref)
		return;

	if (xlt >= 0) {
		/* Ingress first: the egress rule is what puts the tag back on
		 * a frame the ingress rule stripped, so taking it down first
		 * would surface stripped frames on the port device. Within the
		 * ingress rule the allocator clears the three key words before
		 * the action's, since a key left live over a zeroed action
		 * blackholes every frame it matches.
		 */
		ppe_xlt_idx_free(priv, &up->xlt);
		regmap_write(priv->regmap, PPE_EG_XLT_RULE(xlt), 0);
		regmap_write(priv->regmap, PPE_EG_XLT_RULE_W1(xlt), 0);
		regmap_write(priv->regmap, PPE_EG_XLT_ACTION(xlt), 0);
		regmap_write(priv->regmap, PPE_EG_XLT_ACTION_W1(xlt), 0);
	}
	if (up->vid) {
		regmap_write(priv->regmap, PPE_L3_VSI_TBL(up->vsi), 0);
		ppe_tbl_clear(priv, PPE_IN_L3_IF_TBL(up->vsi), PPE_L3_IF_WORDS);
	} else {
		ppe_uplink_pppoe_end(priv, up);
		if (up->l3_if < PPE_VSI_MAX)
			ppe_l3_if_put(priv, up->l3_if);
	}
	if (ppe_res_put(priv->my_mac, up->mymac))
		ppe_tbl_clear(priv, PPE_MY_MAC_TBL(up->mymac),
			      PPE_MY_MAC_WORDS);
	if (up->vid) {
		ppe_vsi_free(priv, up->vsi);
		ppe_port_l3_if_update(priv, up->port);
	}
}

/* Recognise a PPPoE session on its uplink, so the header is parsed through to
 * the inner IP. A re-dialled session has a new id and gets an entry of its own;
 * the old one goes with the last flow that used it. The uplink terminates PPPoE
 * from its first session on. Like the kernel's session lookup, the entry
 * matches only frames from the server's address.
 */
static int ppe_pppoe_session_get(struct qca_ppe_priv *priv, int up, u16 sid,
				 const u8 *smac)
{
	int port = priv->uplink[up].port;
	u32 l3_if = priv->uplink[up].l3_if;
	u32 w[PPE_L3_IF_WORDS];
	int i, free = -1;

	for (i = 0; i < PPE_PPPOE_SESSIONS; i++) {
		struct ppe_pppoe_session *s = &priv->pppoe[i];

		if (!s->ref) {
			if (free < 0)
				free = i;
			continue;
		}
		if (s->sid != sid || priv->uplink[s->uplink].port != port ||
		    !ether_addr_equal(s->smac, smac))
			continue;
		/* The same id on another VLAN of the port would match the
		 * same entry.
		 */
		if (s->uplink != up)
			return -ENOSPC;
		s->ref++;
		return i;
	}

	if (free < 0)
		return -ENOSPC;

	for (i = 0; i < PPE_L3_IF_WORDS; i++)
		regmap_read(priv->regmap, PPE_IN_L3_IF_TBL(l3_if) + i * 4,
			    &w[i]);
	w[1] |= PPE_L3_IF_PPPOE_EN;
	ppe_tbl_write(priv, PPE_IN_L3_IF_TBL(l3_if), w, PPE_L3_IF_WORDS);

	priv->pppoe[free].ref = 1;
	priv->pppoe[free].sid = sid;
	priv->pppoe[free].uplink = up;
	ether_addr_copy(priv->pppoe[free].smac, smac);
	regmap_write(priv->regmap, PPE_PPPOE_SESSION(free),
		     FIELD_PREP(PPE_PPPOE_SESSION_ID, sid) |
		     FIELD_PREP(PPE_PPPOE_SESSION_PORT_BMP, BIT(port)) |
		     FIELD_PREP(PPE_PPPOE_SESSION_L3_IF, l3_if));
	regmap_write(priv->regmap, PPE_PPPOE_SESSION_EXT1(free),
		     get_unaligned_be32(smac));
	regmap_write(priv->regmap, PPE_PPPOE_SESSION_EXT(free),
		     PPE_PPPOE_EXT_L3_IF_VALID | PPE_PPPOE_EXT_UC_VALID |
		     PPE_PPPOE_EXT_SMAC_VALID |
		     FIELD_PREP(PPE_PPPOE_EXT_SMAC_LO,
				get_unaligned_be16(smac + 4)));

	return free;
}

static void ppe_pppoe_session_put(struct qca_ppe_priv *priv, int i)
{
	if (--priv->pppoe[i].ref)
		return;

	regmap_write(priv->regmap, PPE_PPPOE_SESSION(i), 0);
	regmap_write(priv->regmap, PPE_PPPOE_SESSION_EXT(i), 0);
	regmap_write(priv->regmap, PPE_PPPOE_SESSION_EXT1(i), 0);
}

/* A port's PVID only classifies while the bridge enforces its VLANs; until
 * then the bridge VLANs are recorded and name no port.
 */
static u16 ppe_port_pvid(struct qca_ppe_priv *priv, int port)
{
	return priv->vlan_filtering & BIT(port) ? priv->port_pvid[port] : 0;
}

/* The L3 interface the ingress classification gives this rule's packets - the
 * routing domain the flow belongs to, and the one ingress identifier its
 * hardware entry can carry. A domain that cannot be named is declined rather
 * than encoded as the bare tuple, which would let the flow forward traffic
 * from another VLAN.
 */
static int ppe_flow_ingress_l3_if(struct qca_ppe_priv *priv, int iport,
				  u16 vid)
{
	struct qca_ppe_vlan_entry *vlan;

	lockdep_assert_held(&priv->vlan_lock);

	/* A VLAN-filtering bridge classifies a tagged frame into its VLAN's
	 * VSI and an untagged one into the PVID's, so the port's own
	 * interface answers only without either.
	 */
	if (!vid)
		vid = ppe_port_pvid(priv, iport);
	if (!vid)
		return ppe_port_l3_if(priv, iport);
	if (!priv->port_br_dev[iport])
		return -EOPNOTSUPP;

	vlan = ppe_vlan_find(priv, priv->port_br_dev[iport], vid);

	return vlan && (vlan->ports & priv->vlan_filtering & BIT(iport)) ?
	       (int)vlan->vsi : -EOPNOTSUPP;
}

/* The L3 interface a flow from this port and tag is keyed on: the uplink's,
 * or the one the port's classification resolves.
 */
static int ppe_flow_src_if(struct qca_ppe_priv *priv, int iport, u16 vid)
{
	int up = vid ? ppe_uplink_find(priv, iport, vid) : -ENOENT;

	return up >= 0 ? priv->uplink[up].l3_if :
			 ppe_flow_ingress_l3_if(priv, iport, vid);
}

/* A VLAN device on a port that no bridge VLAN classifies, such as lan1.20 on a
 * port of its own or on a port of a bridge that does not filter VLANs, routes
 * on an uplink of its own, as the WAN's VLAN does. Its frames are addressed to
 * the device, or to the bridge it is a port of.
 */
static int ppe_flow_vlan_uplink_get(struct qca_ppe_priv *priv, int iport,
				    u16 vid)
{
	struct dsa_port *dp = dsa_to_port(&priv->ds, iport);
	struct net_device *vdev, *br;
	u8 mac[ETH_ALEN];

	rcu_read_lock();
	vdev = __vlan_find_dev_deep_rcu(dp->user, htons(ETH_P_8021Q), vid);
	if (!vdev) {
		rcu_read_unlock();
		return -EOPNOTSUPP;
	}
	br = netif_is_bridge_port(vdev) ?
	     netdev_master_upper_dev_get_rcu(vdev) : NULL;
	ether_addr_copy(mac, (br ?: vdev)->dev_addr);
	rcu_read_unlock();

	return ppe_uplink_get(priv, iport, vid, mac, dp->user->mtu);
}

/* The flow lookup only runs on packets the L3 stage accepted, and nothing in
 * the L2 half of this driver sets that up: the ingress interface has to route,
 * and the frame's destination address has to match a MY_MAC entry. Both are
 * built here from the ports the flow actually uses, and torn down with the last
 * flow that needed them.
 *
 * One ingress L3 interface per VSI is enough, and using the VSI number as its
 * index keeps the two in step without a second allocator. A standalone port's
 * own interface sits above them, at PPE_PORT_L3_IF().
 */
static int ppe_flow_alloc_ingress(struct qca_ppe_priv *priv, int iport,
				  u16 vid, struct ppe_flow_entry *entry)
{
	struct dsa_port *dp = dsa_to_port(&priv->ds, iport);
	u32 words[PPE_MY_MAC_WORDS] = {};
	struct net_device *l3dev;
	int l3_if, ret;

	lockdep_assert_held(&priv->vlan_lock);

	/* An uplink's ingress interface belongs to the uplink, so take a
	 * reference rather than programming anything: a sibling flow going away
	 * must not pull the classification out from under this one. A tag no
	 * bridge VLAN classifies gets an uplink here, before any flow egresses
	 * it. An untagged uplink classifies nothing: its flows take the port's
	 * interface below.
	 */
	ret = vid ? ppe_uplink_find(priv, iport, vid) : -ENOENT;
	if (ret >= 0) {
		priv->uplink[ret].ref++;
	} else if (vid && ppe_flow_ingress_l3_if(priv, iport, vid) < 0) {
		ret = ppe_flow_vlan_uplink_get(priv, iport, vid);
		if (ret < 0)
			return ret;
	}
	if (ret >= 0) {
		entry->in_uplink = ret;
		entry->src_if = priv->uplink[ret].l3_if;
		entry->ivid = vid;
		return 0;
	}

	l3_if = ppe_flow_ingress_l3_if(priv, iport, vid);
	if (l3_if < 0)
		return l3_if;

	entry->src_if = l3_if;
	entry->ivid = vid ? vid : ppe_port_pvid(priv, iport);

	/* The address the packet is sent to is the address of the device that
	 * routes for this port, which is the bridge when there is one. That
	 * pointer is this driver's own, kept in step under this lock; DSA's is
	 * only safe to follow under rtnl, which the flowtable does not hold.
	 */
	l3dev = priv->port_br_dev[iport];
	if (!l3dev)
		l3dev = dp->user;

	ppe_entry_set(words, PPE_MY_MAC_ADDR_OFF, PPE_MY_MAC_ADDR_LEN,
		      ether_addr_to_u64(l3dev->dev_addr));
	ppe_entry_set(words, PPE_MY_MAC_VALID_OFF, PPE_MY_MAC_VALID_LEN, 1);

	ret = ppe_res_get(priv->my_mac, PPE_MY_MAC_ENTRIES, words,
			  PPE_MY_MAC_WORDS);
	if (ret < 0)
		return ret;
	entry->my_mac = ret;
	if (priv->my_mac[ret].refcount == 1)
		ppe_tbl_write(priv, PPE_MY_MAC_TBL(ret), words,
			      PPE_MY_MAC_WORDS);

	/* A port's own interface lives as long as the switch. */
	if (l3_if >= PPE_VSI_MAX)
		return 0;

	entry->l3_if = l3_if;
	ppe_l3_if_get(priv, l3_if, l3dev->mtu + ETH_HLEN);

	return 0;
}

static void ppe_flow_entry_destroy(struct qca_ppe_priv *priv,
				   struct ppe_flow_entry *entry);

/* ppe_flow_xmit() may still hold the entry from its slot, and takes the
 * conntrack from it: both go once every poll that could have found the entry
 * has finished. The conntrack core may be a module: put it through its hook.
 */
static void ppe_flow_entry_free_rcu(struct rcu_head *head)
{
	struct ppe_flow_entry *entry = container_of(head, struct ppe_flow_entry,
						    rcu);

	if (IS_ENABLED(CONFIG_NF_CONNTRACK) && entry->ct)
		nf_conntrack_put(&((struct nf_conn *)(entry->ct & ~1UL))->ct_general);
	kfree(entry);
}

static void ppe_flow_free(struct qca_ppe_priv *priv,
			  struct ppe_flow_entry *entry)
{
	rhashtable_remove_fast(&priv->flow_table, &entry->node,
			       ppe_flow_ht_params);
	list_del(&entry->list);
	ppe_flow_entry_destroy(priv, entry);
	call_rcu(&entry->rcu, ppe_flow_entry_free_rcu);
}

static void ppe_flow_drop(struct qca_ppe_priv *priv,
			  struct ppe_flow_entry *entry)
{
	priv->flow_stale++;
	ppe_flow_free(priv, entry);
}

/* Only flows hold an uplink, so dropping every flow that holds one of @mask
 * releases it, and with it the reference its interface holds.
 */
static void ppe_flow_drop_uplinks(struct qca_ppe_priv *priv, unsigned long mask)
{
	struct ppe_flow_entry *entry, *tmp;

	if (!mask)
		return;

	list_for_each_entry_safe(entry, tmp, &priv->flow_list, list)
		if (entry->uplink >= 0 && mask & BIT(entry->uplink))
			ppe_flow_drop(priv, entry);
}

/**
 * ppe_flow_port_untagged_sync - follow a change of a port's untagged interface
 * @priv: the switch
 * @port: the user port
 *
 * An untagged uplink routes on the interface the port's untagged frames
 * resolved when it was made, and its sessions name that interface. Once a
 * bridge join or leave, a PVID change, a PVID VLAN going away or a change of
 * VLAN filtering makes the port resolve another, the uplink's flows are
 * dropped, which releases the uplink; the flowtable rebuilds what is still
 * live against the interface the port resolves now. Called under flow_lock
 * and vlan_lock, never from a flow's teardown.
 */
void ppe_flow_port_untagged_sync(struct qca_ppe_priv *priv, int port)
{
	int l3_if = ppe_flow_ingress_l3_if(priv, port, 0);
	unsigned long mask = 0;
	int i;

	lockdep_assert_held(&priv->flow_lock);
	lockdep_assert_held(&priv->vlan_lock);

	for (i = 0; i < PPE_PPPOE_SESSIONS; i++) {
		const struct ppe_uplink *up = &priv->uplink[i];

		if (up->ref && up->port == port && !up->vid &&
		    (int)up->l3_if != l3_if)
			mask |= BIT(i);
	}

	ppe_flow_drop_uplinks(priv, mask);
}

/**
 * ppe_flow_port_l3_if_sync - follow a bridge join or leave of a port
 * @priv: the switch
 * @port: the user port
 *
 * Called under flow_lock and vlan_lock, never from a flow's teardown. A port
 * outside every bridge routes its untagged frames on its own interface, and
 * one in a bridge on the bridge's: the flows keyed on the own interface of a
 * port that joined can never match again. They are dropped, and the flowtable
 * reinstalls whatever is still live against the bridge's interface. The
 * port's untagged uplink moves with it (ppe_flow_port_untagged_sync()).
 */
void ppe_flow_port_l3_if_sync(struct qca_ppe_priv *priv, int port)
{
	u32 l3_if = PPE_PORT_L3_IF(port);
	struct ppe_flow_entry *entry, *tmp;

	lockdep_assert_held(&priv->flow_lock);
	lockdep_assert_held(&priv->vlan_lock);

	/* Joining with a private untagged VSI frees it; leaving with a tagged
	 * uplink takes one. When none is left the port is bound, where the
	 * frames of its tagged uplinks would resolve its own interface: their
	 * flows are dropped, and ppe_uplink_get() refuses them until a VSI is
	 * free.
	 */
	if (ppe_port_l3_if_update(priv, port))
		ppe_flow_drop_uplinks(priv,
				      ppe_port_tagged_uplinks(priv, port));

	if (priv->port_br_dev[port])
		list_for_each_entry_safe(entry, tmp, &priv->flow_list, list)
			if (entry->src_if == l3_if)
				ppe_flow_drop(priv, entry);

	ppe_flow_port_untagged_sync(priv, port);
}

/* The ingress L3 interface holds its own MTU and is programmed with the first
 * flow that needs it, so a routing domain whose MTU changes while flows are
 * live keeps being forwarded to the old limit unless the change reaches it.
 */
static void ppe_flow_l3_mtu_set(struct qca_ppe_priv *priv, int port, int mtu)
{
	u32 l3_if;
	int i;

	lockdep_assert_held(&priv->vlan_lock);

	for (i = 0; i < PPE_PPPOE_SESSIONS; i++)
		if (priv->uplink[i].ref && priv->uplink[i].port == port &&
		    priv->uplink[i].vid)
			ppe_l3_if_mtu_set(priv, priv->uplink[i].vsi,
					  mtu + VLAN_ETH_HLEN + PPPOE_SES_HLEN);

	/* A port's own interface follows its mtu in qca_ppe_port_change_mtu(). */
	l3_if = ppe_port_l3_if(priv, port);
	if (l3_if < PPE_VSI_MAX && priv->l3_if_ref[l3_if])
		ppe_l3_if_mtu_set(priv, l3_if, mtu + ETH_HLEN);

	for (i = 0; i < PPE_VSI_MAX; i++) {
		struct qca_ppe_vlan_entry *vlan = &priv->vlans[i];

		if (vlan->br_dev && vlan->ports & BIT(port) &&
		    priv->l3_if_ref[vlan->vsi])
			ppe_l3_if_mtu_set(priv, vlan->vsi, mtu + ETH_HLEN);
	}
}

/* A MAC the entries were built against is changing: it is the address the
 * ingress accepts and the source the egress writes, so neither half can match
 * any more. Drop them and let the flowtable rebuild against the new one. A
 * shaped flow leaves by the CPU port and the shaper sends its frames on to
 * the switch port in xport, so that port is matched too.
 */
static void ppe_flow_drop_port(struct qca_ppe_priv *priv, int port)
{
	struct ppe_flow_entry *entry, *tmp;

	list_for_each_entry_safe(entry, tmp, &priv->flow_list, list)
		if (entry->iport == port || entry->oport == port ||
		    entry->xport == port + 1)
			ppe_flow_drop(priv, entry);
}

/* Whether @q, the root qdisc of @port, is one the host runs rather than one
 * this driver offloads to the port's own shaper: a tbf, an ets or prio, an
 * mqprio it took. The kind counts as well as the handle, since a replace may
 * give a host qdisc the handle of the offloaded one it replaces. A default
 * root (noqueue, or one with no handle) is no qdisc of the user's.
 */
static bool ppe_qdisc_host(struct qca_ppe_priv *priv, int port,
			   const struct Qdisc *q)
{
	const struct ppe_port_shaper *sh = &priv->shaper[port];
	const char *kind = q->ops->id;

	if ((q->flags & TCQ_F_BUILTIN) || !q->handle)
		return false;
	if (!strcmp(kind, "tbf"))
		return q->handle != READ_ONCE(sh->tbf_handle);
	if (!strcmp(kind, "ets") || !strcmp(kind, "prio"))
		return q->handle != READ_ONCE(sh->bands_handle);
	if (!strcmp(kind, "mqprio"))
		return !READ_ONCE(sh->mqprio_users);

	return true;
}

/* A root qdisc the host runs on a switch port, such as the CAKE an SQM script
 * puts on a plain Ethernet WAN, sees only what the port's netdev transmits:
 * a flow the PPE forwards to or from that port would pass it by, so it stays
 * in software, where the flowtable transmits through the port's qdisc.
 *
 * The answer is read from the root the port has. qdisc_graft() changes it with
 * the port's transmit queues deactivated, and destroys the root it replaces
 * before it activates them again, so while they are deactivated (or the port
 * is down) the root the port ends up with and the state its destroy clears are
 * not settled: the flow stays in software then, and the flowtable offers it
 * again with its next packet. ppe_flow_root_qdisc() drops the flows of the
 * port in that interval. The graft reaches the driver only while the port
 * offloads tc (qdisc_offload_graft_helper()); without it no graft can be
 * followed, so none of the port's flows is offloaded.
 */
static bool ppe_port_host_qdisc(struct qca_ppe_priv *priv, int port)
{
	struct dsa_port *dp = dsa_to_port(&priv->ds, port);
	struct net_device *dev;
	bool host;

	lockdep_assert_held(&priv->flow_lock);

	if (!dp || !dp->user)
		return false;
	dev = dp->user;
	if (!tc_can_offload(dev))
		return true;

	rcu_read_lock();
	host = qdisc_tx_is_noop(dev) ||
	       ppe_qdisc_host(priv, port, rcu_dereference(dev->qdisc));
	rcu_read_unlock();

	return host;
}

/* Whether a flow in the table crosses such a port, in or out. */
static bool ppe_flow_entry_host_qdisc(struct qca_ppe_priv *priv,
				      const struct ppe_flow_entry *entry)
{
	if (!entry->vpf.key.vp && ppe_port_host_qdisc(priv, entry->iport))
		return true;
	if (entry->oport != QCA_PPE_CPU_PORT &&
	    ppe_port_host_qdisc(priv, entry->oport))
		return true;

	return entry->xport && ppe_port_host_qdisc(priv, entry->xport - 1);
}

/**
 * ppe_flow_root_qdisc() - follow the root qdisc of a switch port
 * @priv: the switch
 * @port: the port whose root qdisc is grafted
 * @opt: the graft, which the device does not hold yet
 *
 * The flows to and from the port were built for the root qdisc it had, so
 * they are dropped and the flowtable offloads them again under the rule of
 * ppe_port_host_qdisc(). The port's queues are deactivated by now, so no flow
 * of the port is offloaded again before the graft is complete. An ingress
 * qdisc is no root and changes nothing.
 *
 * Return: 0.
 */
int ppe_flow_root_qdisc(struct qca_ppe_priv *priv, int port,
			const struct tc_root_qopt_offload *opt)
{
	if (opt->command != TC_ROOT_GRAFT || opt->ingress)
		return 0;

	ppe_flow_root_gone(priv, port);

	return 0;
}

/**
 * ppe_flow_root_gone() - drop the flows of a port whose root qdisc changed
 * @priv: the switch
 * @port: the port
 *
 * Called on a graft and when an offloaded root (tbf, ets or prio, mqprio)
 * gives up the port's shaper. That destroy normally runs inside the graft,
 * with the port's queues deactivated; one a reference held elsewhere defers
 * past it would otherwise leave flows the root was offloaded for in place
 * under the host root that replaced it.
 */
void ppe_flow_root_gone(struct qca_ppe_priv *priv, int port)
{
	guard(mutex)(&priv->flow_lock);
	guard(mutex)(&priv->vlan_lock);

	ppe_flow_drop_port(priv, port);
}

/* Only the flows of one direction change path when its shaper does: those
 * already handed to a shaper of it, and those it would now take, by the rules
 * of ppe_flow_shape(). A download flow is also taken by the port it enters
 * on: one of an untagged uplink holds no uplink (in_uplink stays -1).
 */
static void ppe_flow_shaper_drop(struct qca_ppe_priv *priv, bool upload)
{
	struct ppe_flow_entry *entry, *tmp;

	lockdep_assert_held(&priv->flow_lock);

	list_for_each_entry_safe(entry, tmp, &priv->flow_list, list) {
		bool hit;

		if (upload)
			hit = entry->xdev & PPE_XDEV_UL ||
			      entry->oport == priv->ul_port ||
			      (entry->oport != QCA_PPE_CPU_PORT &&
			       !priv->port_br_dev[entry->oport]);
		else
			hit = entry->xdev & PPE_XDEV_DL ||
			      entry->in_uplink >= 0 ||
			      entry->iport == priv->ul_port ||
			      !priv->port_br_dev[entry->iport];
		if (hit)
			ppe_flow_drop(priv, entry);
	}
}

/* Find where the uplink device - or, unnamed, the upload shaper's - meets the
 * switch, the way the flowtable resolves a device: down through PPPoE and
 * VLAN to a port of this switch. Without a named uplink, a path that reaches
 * no switch port leaves ul_port at PPE_UL_UNKNOWN. Returns whether it changed.
 *
 * The VLAN is the one the frames carry on the port, as the walk leaves it in
 * the path context: a VLAN device adds its tag, and a VLAN-filtering bridge
 * adds its PVID's tag for a port that is a tagged member of it or takes the
 * tag off for a port that is an untagged one (br_fill_forward_path()). With
 * two tags on the port only the topmost VID and no protocol are recorded, as
 * nothing that builds the uplink's frames puts on more than one tag.
 *
 * The first switch port decides. The path goes on to its conduit, and that of
 * a port of another switch may be a port of this one, which the frames only
 * reach with the other switch's tag. No port of this switch is such an uplink
 * (PPE_UL_NONE), and none is a named uplink that has no path, as a PPPoE
 * session that is down: what another routed port carries is not its traffic.
 */
static bool ppe_flow_shaper_path(struct qca_ppe_priv *priv)
{
	int port = *priv->uplink_name ? PPE_UL_NONE : PPE_UL_UNKNOWN;
	int vid = 0, sid = 0, i;
	u64 h_dest = 0, h_source = 0;
	__be16 tpid = 0;
	struct net_device_path_ctx ctx = {};
	struct net_device_path_stack stack;
	struct dsa_port *dp = NULL;
	struct net_device *dev;
	bool changed;

	lockdep_assert_held(&priv->flow_lock);

	rcu_read_lock();
	i = priv->uplink_dev ?: priv->ul_shaper;
	dev = i ? dev_get_by_index_rcu(&init_net, i) : NULL;
	ctx.dev = dev;
	if (dev && !dev_fill_forward_path(&ctx, &stack)) {
		for (i = 0; i < stack.num_paths && !dp; i++) {
			const struct net_device_path *path = &stack.path[i];

			switch (path->type) {
			case DEV_PATH_PPPOE:
				sid = path->encap.id;
				h_dest = ether_addr_to_u64(path->encap.h_dest);
				break;
			case DEV_PATH_VLAN:
			case DEV_PATH_BRIDGE:
				if (!h_source)
					h_source = ether_addr_to_u64(path->dev->dev_addr);
				break;
			case DEV_PATH_DSA:
				dp = dsa_port_from_netdev((struct net_device *)path->dev);
				port = !IS_ERR(dp) && dp->ds == &priv->ds ?
				       path->dsa.port : PPE_UL_NONE;
				if (!h_source)
					h_source = ether_addr_to_u64(path->dev->dev_addr);
				break;
			default:
				break;
			}
		}
	}
	rcu_read_unlock();

	if (port < 0) {
		sid = 0;
	} else if (ctx.num_vlans) {
		vid = ctx.vlan[0].id;
		tpid = ctx.num_vlans == 1 ? ctx.vlan[0].proto : 0;
	}
	changed = port != priv->ul_port || vid != priv->ul_vid ||
		  tpid != priv->ul_tpid || sid != priv->ul_sid;
	write_seqlock_bh(&priv->ul_seq);
	priv->ul_dev = priv->uplink_dev;
	WRITE_ONCE(priv->ul_port, port);
	priv->ul_vid = vid;
	priv->ul_tpid = tpid;
	priv->ul_sid = sid;
	priv->ul_h_dest = h_dest;
	priv->ul_h_source = h_source;
	write_sequnlock_bh(&priv->ul_seq);

	return changed;
}

/* The flows of the old path go: they hold its port, VLAN or session, or were
 * taken for the uplink's.
 */
static void ppe_flow_shaper_resolve(struct qca_ppe_priv *priv)
{
	if (!ppe_flow_shaper_path(priv))
		return;

	ppe_flow_shaper_drop(priv, true);
	ppe_flow_shaper_drop(priv, false);
}

/* Takes the egress device of a flow handed to the host: its index goes where
 * ppe_flow_xmit() reads the flags beside it, and the device itself where it
 * reads it from. The netdev notifier clears the pointer when the device
 * unregisters, and the entry is in the flow list that it walks by the time the
 * flow lock this is called with is released.
 */
static void ppe_flow_xdev_set(struct qca_ppe_priv *priv,
			      struct ppe_flow_entry *entry, int ifindex)
{
	lockdep_assert_held(&priv->flow_lock);

	entry->xdev = ifindex;
	rcu_read_lock();
	rcu_assign_pointer(entry->xndev,
			   dev_get_by_index_rcu(&init_net, ifindex));
	rcu_read_unlock();
}

/* No flow hands a frame to a device that is unregistering. Frames already on
 * their way to it hold it under RCU, which the unregistration waits out after
 * this notification.
 */
static void ppe_flow_xdev_forget(struct qca_ppe_priv *priv,
				 struct net_device *dev)
{
	struct ppe_flow_entry *entry;

	lockdep_assert_held(&priv->flow_lock);

	list_for_each_entry(entry, &priv->flow_list, list)
		if (rcu_access_pointer(entry->xndev) == dev)
			RCU_INIT_POINTER(entry->xndev, NULL);
}

/* The devices a frame is handed to by the indices that name them: the
 * download shaper and the uplink. Called under the flow lock after either
 * index changed.
 */
static void ppe_flow_ndev_refresh(struct qca_ppe_priv *priv)
{
	int dl = priv->dl_shaper, up = priv->uplink_dev;

	lockdep_assert_held(&priv->flow_lock);

	rcu_read_lock();
	rcu_assign_pointer(priv->dl_ndev,
			   dl ? dev_get_by_index_rcu(&init_net, dl) : NULL);
	rcu_assign_pointer(priv->uplink_ndev,
			   up ? dev_get_by_index_rcu(&init_net, up) : NULL);
	rcu_read_unlock();
}

/* A shaper is named, and the device of that name can go and come back with
 * another ifindex: a PPPoE session that reconnects brings up a new ppp
 * device. While it is gone that direction is not shaped rather than sent
 * to an ifindex that no longer exists, and a device that takes the name
 * becomes the shaper again.
 */
static void ppe_flow_shaper_track(struct qca_ppe_priv *priv,
				  struct net_device *dev, unsigned long event)
{
	int i;

	lockdep_assert_held(&priv->flow_lock);

	if (!net_eq(dev_net(dev), &init_net))
		return;

	for (i = 0; i < 3; i++) {
		bool upload = i == 1, uplink = i == 2;
		int *shaper = uplink ? &priv->uplink_dev :
			      upload ? &priv->ul_shaper : &priv->dl_shaper;
		const char *name = uplink ? priv->uplink_name :
				   upload ? priv->ul_shaper_name :
				   priv->dl_shaper_name;
		int now = *shaper;

		if (!*name)
			continue;

		if (now == dev->ifindex &&
		    (event == NETDEV_UNREGISTER || strcmp(dev->name, name)))
			now = 0;
		else if (event != NETDEV_UNREGISTER && !strcmp(dev->name, name))
			now = dev->ifindex;

		if (now == *shaper) {
			/* A PPPoE device is up before its session is. */
			if ((upload || uplink) && now && now == dev->ifindex &&
			    event == NETDEV_UP)
				ppe_flow_shaper_resolve(priv);
			continue;
		}

		WRITE_ONCE(*shaper, now);
		if (upload || uplink) {
			ppe_flow_shaper_path(priv);
			ppe_flow_shaper_drop(priv, false);
		}
		ppe_flow_shaper_drop(priv, upload || uplink);
	}

	/* On every event: the devices of the names may have changed under an
	 * unchanged index, and a device that is going must not be left behind.
	 */
	ppe_flow_ndev_refresh(priv);
}

/* The device outside the switch whose size bounds the one a flow leaves at, or
 * 0: the one it is handed to, or for an upload the uplink that device hands it
 * on to. A flow whose headers the PPE pushes passes no such device.
 */
static int ppe_flow_size_ifindex(struct qca_ppe_priv *priv,
				 const struct ppe_flow_entry *entry)
{
	int up = READ_ONCE(priv->uplink_dev);

	if (!entry->xdev || (entry->xdev & PPE_XDEV_PUSH))
		return 0;
	if ((entry->xdev & PPE_XDEV_UL) && up)
		return up;

	return entry->xdev & PPE_XDEV_IFINDEX;
}

/* The flows whose egress size was taken from @dev's mtu, by
 * ppe_flow_egress_path(): those leaving by @port, the switch port @dev is (or
 * -1), whether straight out of it or through a shaper that sends them on to
 * it (xport), and those handed to @dev or sent on to it as the uplink.
 */
static void ppe_flow_drop_mtu(struct qca_ppe_priv *priv,
			      struct net_device *dev, int port)
{
	struct ppe_flow_entry *entry, *tmp;
	int ifindex = 0;

	lockdep_assert_held(&priv->flow_lock);

	if (net_eq(dev_net(dev), &init_net))
		ifindex = dev->ifindex;

	list_for_each_entry_safe(entry, tmp, &priv->flow_list, list)
		if ((port >= 0 &&
		     (entry->oport == port || entry->xport == port + 1)) ||
		    (ifindex && ppe_flow_size_ifindex(priv, entry) == ifindex))
			ppe_flow_drop(priv, entry);
}

/* The ports of a switch behind port @dev take their features from the port's
 * vlan_features. Their frames carry that switch's tag behind the addresses,
 * where the EDMA expects the ethertype to find the IP header by and inserts a
 * VLAN tag, so they get no offload that needs either.
 */
static void ppe_port_nested_features(struct qca_ppe_priv *priv,
				     struct net_device *dev)
{
	struct dsa_port *dp = dsa_port_from_netdev(dev);
	struct device_node *cpu_port;

	if (IS_ERR(dp) || dp->ds != &priv->ds)
		return;

	for_each_node_with_property(cpu_port, "ethernet") {
		struct device_node *conduit __free(device_node) =
			of_parse_phandle(cpu_port, "ethernet", 0);

		if (conduit != dp->dn)
			continue;

		dev->vlan_features &= ~(NETIF_F_CSUM_MASK | NETIF_F_GSO_MASK |
					NETIF_F_HW_VLAN_CTAG_TX |
					NETIF_F_HW_VLAN_STAG_TX);
		of_node_put(cpu_port);
		return;
	}
}

/* Each half of the size check follows the device that owns it: the routing
 * domain's MRU follows the device that routes for the port, and the egress size
 * a flow was built with follows the port itself and the device outside the
 * switch it is handed to (ppe_flow_drop_mtu()).
 *
 * Neither can be taken from DSA's port_change_mtu. That runs before the bridge
 * recomputes its own MTU, so a bridged port reads the previous one there, and
 * `ip link set br-lan mtu N` never reaches it at all. By the NETDEV_CHANGEMTU
 * of the device the value belongs to, both have settled - whichever of the two
 * the user set, and however the bridge chose to answer it.
 *
 * The egress size is part of the key that picks the interface entry, and that
 * slot is shared by every flow leaving the same way at the old size, so a live
 * flow cannot be moved to the new one. Drop those and let the flowtable rebuild
 * them against the size it has now.
 */
static int ppe_flow_netdev_event(struct notifier_block *nb, unsigned long event,
				 void *ptr)
{
	struct qca_ppe_priv *priv = container_of(nb, struct qca_ppe_priv,
						 netdev_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	struct dsa_port *dp;
	int i, port;

	if (event == NETDEV_POST_INIT) {
		ppe_port_nested_features(priv, dev);
		return NOTIFY_DONE;
	}

	if (event == NETDEV_REGISTER || event == NETDEV_UNREGISTER ||
	    event == NETDEV_CHANGENAME || event == NETDEV_UP) {
		guard(mutex)(&priv->flow_lock);
		guard(mutex)(&priv->vlan_lock);
		if (event == NETDEV_UNREGISTER)
			ppe_flow_xdev_forget(priv, dev);
		ppe_flow_shaper_track(priv, dev, event);
		return NOTIFY_DONE;
	}

	/* Whether the port offloads tc decides whether its flows may be
	 * offloaded (ppe_port_host_qdisc()); those offloaded before are
	 * rebuilt under the rule it gives now.
	 */
	if (event == NETDEV_FEAT_CHANGE) {
		dp = dsa_port_from_netdev(dev);
		if (!IS_ERR(dp) && dp->ds == &priv->ds)
			ppe_flow_root_gone(priv, dp->index);
		return NOTIFY_DONE;
	}

	if (event != NETDEV_CHANGEMTU && event != NETDEV_CHANGEADDR)
		return NOTIFY_DONE;

	guard(mutex)(&priv->flow_lock);
	guard(mutex)(&priv->vlan_lock);

	/* Reached through the netdev itself rather than by walking the switch:
	 * this notifier is live before the switch is registered, and every
	 * netdev in the system passes through it. An uplink's MY_MAC is the
	 * address of the VLAN device on the port, so that one counts too.
	 */
	if (event == NETDEV_CHANGEADDR && is_vlan_dev(dev))
		dp = dsa_port_from_netdev(vlan_dev_real_dev(dev));
	else
		dp = dsa_port_from_netdev(dev);
	port = !IS_ERR(dp) && dp->ds == &priv->ds ? dp->index : -1;
	if (event == NETDEV_CHANGEADDR) {
		if (port >= 0)
			ppe_flow_drop_port(priv, port);
	} else {
		ppe_flow_drop_mtu(priv, dev, port);
		if (port >= 0 && !priv->port_br_dev[port])
			ppe_flow_l3_mtu_set(priv, port, dev->mtu);
	}

	for (i = 0; i < QCA_PPE_MAX_PORTS; i++) {
		if (priv->port_br_dev[i] != dev)
			continue;

		if (event == NETDEV_CHANGEADDR)
			ppe_flow_drop_port(priv, i);
		else
			ppe_flow_l3_mtu_set(priv, i, dev->mtu);
	}

	return NOTIFY_DONE;
}

static void ppe_flow_free_ingress(struct qca_ppe_priv *priv,
				  struct ppe_flow_entry *entry)
{
	lockdep_assert_held(&priv->vlan_lock);

	if (entry->in_uplink >= 0) {
		ppe_uplink_put(priv, entry->in_uplink);
		return;
	}

	if (entry->l3_if >= 0)
		ppe_l3_if_put(priv, entry->l3_if);

	if (ppe_res_put(priv->my_mac, entry->my_mac))
		ppe_tbl_clear(priv, PPE_MY_MAC_TBL(entry->my_mac),
			      PPE_MY_MAC_WORDS);
}

/**
 * ppe_flow_drop_vp - drop flows that ingress on a virtual port
 * @priv: the switch
 * @vp: the virtual port, or -1 for any
 * @br: the bridge the flows were built for, or NULL for any
 *
 * Both locks held. The flowtable offers again whatever is still live.
 */
void ppe_flow_drop_vp(struct qca_ppe_priv *priv, int vp,
		      const struct net_device *br)
{
	struct ppe_flow_entry *entry, *tmp;

	lockdep_assert_held(&priv->flow_lock);
	lockdep_assert_held(&priv->vlan_lock);

	list_for_each_entry_safe(entry, tmp, &priv->flow_list, list) {
		if (!entry->vpf.key.vp ||
		    (vp >= 0 && entry->vpf.key.vp != vp) ||
		    (br && priv->port_br_dev[entry->iport] != br))
			continue;

		ppe_flow_drop(priv, entry);
	}
}

/* The routing domain a set of flows was built for is going away. Their entries
 * name its VSI as the ingress they match on, and that number is about to be
 * handed to another domain, so they cannot be left behind: they would match the
 * new domain's traffic, and their own teardown would later clear the new
 * owner's L3 interface out from under it. The flowtable reinstalls whatever is
 * still live, against whatever domain it belongs to then.
 */
void ppe_flow_purge_vsi(struct qca_ppe_priv *priv, u32 vsi)
{
	struct ppe_flow_entry *entry, *tmp;
	unsigned long mask = 0;
	int i;

	lockdep_assert_held(&priv->flow_lock);

	list_for_each_entry_safe(entry, tmp, &priv->flow_list, list) {
		if (entry->src_if != vsi)
			continue;

		ppe_flow_drop(priv, entry);
	}

	/* An untagged uplink routing on the VSI's interface holds a reference
	 * on it through its upload flows, which match elsewhere.
	 */
	for (i = 0; i < PPE_PPPOE_SESSIONS; i++)
		if (priv->uplink[i].ref && !priv->uplink[i].vid &&
		    priv->uplink[i].l3_if == vsi)
			mask |= BIT(i);
	ppe_flow_drop_uplinks(priv, mask);
}

/* A flow that ingresses on the uplink's port and VLAN and was installed before
 * the uplink had a classification named the port's plain VSI, and can never
 * match now that one exists. Drop those entries: the flowtable reinstalls
 * whatever is still live.
 */
static void ppe_flow_purge_ingress(struct qca_ppe_priv *priv,
				   const struct ppe_uplink *up)
{
	struct ppe_flow_entry *entry, *tmp;

	list_for_each_entry_safe(entry, tmp, &priv->flow_list, list) {
		if (entry->iport != up->port || entry->ivid != up->vid ||
		    entry->src_if == up->l3_if)
			continue;

		ppe_flow_drop(priv, entry);
	}
}

static void ppe_flow_free_egress(struct qca_ppe_priv *priv,
				 struct ppe_flow_entry *entry)
{
	if (ppe_res_put(priv->nexthop, entry->nexthop))
		ppe_tbl_clear(priv, PPE_IN_NEXTHOP_TBL(entry->nexthop),
			      PPE_NEXTHOP_WORDS);
	if (ppe_res_put(priv->pub_ip, entry->pub_ip))
		regmap_write(priv->regmap, PPE_PUB_IP_TBL(entry->pub_ip), 0);
	if (ppe_res_put(priv->eg_l3_if, entry->eg_l3_if)) {
		ppe_tbl_clear(priv, PPE_EG_L3_IF_TBL(entry->eg_l3_if),
			      PPE_EG_L3_IF_WORDS);
		ppe_tbl_clear(priv, PPE_IN_L3_IF_TBL(entry->eg_l3_if),
			      PPE_L3_IF_WORDS);
	}

	if (entry->session >= 0)
		ppe_pppoe_session_put(priv, entry->session);
	if (entry->uplink >= 0)
		ppe_uplink_put(priv, entry->uplink);
}

static bool ppe_cpu_xmit = true;
module_param_named(cpu_xmit, ppe_cpu_xmit, bool, 0644);
MODULE_PARM_DESC(cpu_xmit,
		 "Route flows to devices outside the switch in hardware and pass them out through the CPU port");

/* A flow out of a device the switch cannot reach, such as a Wi-Fi interface,
 * is still routed by the PPE. Its frames come to the CPU finished, and the
 * driver only queues them on the device. The device has to take Ethernet
 * frames as the nexthop builds them, with no tag or session to push, and be
 * one of the initial namespace, which the transmit side looks its ifindex up
 * in.
 */
static bool ppe_cpu_xmit_ok(const struct ppe_flow_data *data)
{
	return ppe_cpu_xmit && data->odev->type == ARPHRD_ETHER &&
	       !data->vlan_valid && !data->pppoe_valid &&
	       net_eq(dev_net(data->odev), &init_net);
}

/* Whether a flow's side of the switch is the shaped uplink: the port, VLAN
 * and, upstream, the PPPoE session the upload shaper's device sits on. A
 * second routed port, a DMZ or another VLAN on the WAN port is not, and its
 * flows stay in hardware. While no uplink is named and the upload shaper's
 * device leads to no port, any routed port is. With an uplink on another
 * switch, or a named one that is down, none is.
 */
static bool ppe_flow_on_uplink(struct qca_ppe_priv *priv, int port, u16 vid,
			       u16 sid, bool upload)
{
	if (priv->ul_port == PPE_UL_UNKNOWN)
		return !priv->port_br_dev[port];

	/* The VLAN of a flow in hardware is an 802.1Q one: a flow with the
	 * same VID under another protocol is not the uplink's.
	 */
	return port == priv->ul_port && vid == priv->ul_vid &&
	       ppe_flow_ul_ctag(priv) && (!upload || sid == priv->ul_sid);
}

static bool ppe_flow_ul_push(struct qca_ppe_priv *priv);

/* The PPE has no queue that can run CAKE or an L4S AQM: it drops on a
 * buffer count and cannot mark. Where the shaping is done by a qdisc
 * instead, the flows that cross the shaped link still have their lookup,
 * NAT and nexthop done in hardware, and only their frames come to the CPU,
 * finished, to pass the qdisc on the way out: a download flow through the
 * ifb that carries the download qdisc, an upload flow through the uplink
 * device, whose own qdisc, PPPoE and VLAN stack then do the rest. The
 * uplink is where the upload shaper's device meets the switch; a download
 * enters by it. Returns the port the frames leave the switch by.
 */
static int ppe_flow_shape(struct qca_ppe_priv *priv, struct ppe_flow_data *data,
			  struct ppe_flow_entry *entry, int port)
{
	int ul = READ_ONCE(priv->ul_shaper), dl = READ_ONCE(priv->dl_shaper);

	/* The shapers and the uplink are devices of the initial namespace */
	if (!net_eq(dev_net(data->odev), &init_net))
		return port;

	if (ul && port != QCA_PPE_CPU_PORT &&
	    ppe_flow_on_uplink(priv, port,
			       data->vlan_valid ? data->vlan_id : 0,
			       data->pppoe_valid ? data->pppoe_sid : 0, true)) {
		ppe_flow_xdev_set(priv, entry, ul);
		entry->xdev |= PPE_XDEV_UL;
		entry->xport = port + 1;
		entry->vid = data->vlan_valid ? data->vlan_id : 0;
		/* From a virtual port the frame is the host's before the PPE
		 * sees it, so it is shaped then and the PPE sends it on out of
		 * the uplink's port. That takes the driver's own shaper device,
		 * which injects it after the qdisc (ppe_flow_vp_shape()).
		 */
		if (entry->vpf.key.vp && ppe_flow_ul_push(priv)) {
			entry->xdev |= PPE_XDEV_VPQ;
			return port;
		}
		return QCA_PPE_CPU_PORT;
	}

	/* A download to a tagged LAN VLAN comes to the CPU untagged:
	 * ppe_flow_xmit() adds the tag, as the VLAN stack would, whether the
	 * frame then goes through the shaper or straight to its device.
	 */
	if (dl && !data->pppoe_valid &&
	    ppe_flow_on_uplink(priv, entry->iport, data->ivid, 0, false)) {
		if (port != QCA_PPE_CPU_PORT) {
			ppe_flow_xdev_set(priv, entry, data->odev->ifindex);
			entry->xport = port + 1;
		}
		entry->xdev |= PPE_XDEV_DL;
		entry->vid = data->vlan_valid ? data->vlan_id : 0;
		return QCA_PPE_CPU_PORT;
	}

	return port;
}

/* An upload frame arrives NATed, without the conntrack the stack would have
 * attached, so the qdisc could not tell the LAN host behind it: CAKE's nat
 * mode finds the connection by the frame's own tuple, which after NAT is
 * neither of the connection's. The conntrack goes with the frame as it would
 * on the forward path. The entry's reference outlives every poll that found
 * the entry in its slot (ppe_flow_entry_free_rcu()).
 */
static void ppe_flow_ct_attach(const struct ppe_flow_entry *entry,
			       struct sk_buff *skb)
{
	struct nf_conn *ct = (struct nf_conn *)(entry->ct & ~1UL);

	if (ct) {
		nf_conntrack_get(&ct->ct_general);
		nf_ct_set(skb, ct, entry->ct & 1 ? IP_CT_ESTABLISHED_REPLY :
					   IP_CT_ESTABLISHED);
	}
}

/* The flowtable's cookie is the tuple of the offloaded direction. */
static unsigned long ppe_flow_ct_get(unsigned long cookie)
{
	const struct flow_offload_tuple *tuple = (void *)cookie;
	struct flow_offload_tuple_rhash *th;
	struct flow_offload *flow;

	th = container_of(tuple, struct flow_offload_tuple_rhash, tuple);
	flow = container_of(th, struct flow_offload, tuplehash[tuple->dir]);
	nf_conntrack_get(&flow->ct->ct_general);

	return (unsigned long)flow->ct | (tuple->dir == FLOW_OFFLOAD_DIR_REPLY);
}

/* The DSCP a firewall rule stamped into the conntrack mark on the flow's
 * first packets, as act_ctinfo reads it: bit 7 says it is set, bits 0-5 are
 * the value. An offloaded flow's later packets pass no such rule, so its
 * frames are given it when they are handed over.
 */
static u8 ppe_flow_ct_dscp(unsigned long cookie)
{
#if IS_ENABLED(CONFIG_NF_CONNTRACK_MARK)
	const struct flow_offload_tuple *tuple = (void *)cookie;
	struct flow_offload_tuple_rhash *th;
	struct flow_offload *flow;
	u32 mark;

	th = container_of(tuple, struct flow_offload_tuple_rhash, tuple);
	flow = container_of(th, struct flow_offload, tuplehash[tuple->dir]);
	mark = READ_ONCE(flow->ct->mark);
	if (mark & 0x80)
		return 0x80 | (mark & 0x3f);
#endif
	return 0;
}

/* Only the DSCP bits: the ECN field stays as the sender and the path set it. */
static void ppe_flow_dscp_apply(struct sk_buff *skb, u8 dscp)
{
	if (skb->protocol == htons(ETH_P_IP))
		ipv4_change_dsfield(ip_hdr(skb), INET_ECN_MASK, dscp << 2);
	else if (skb->protocol == htons(ETH_P_IPV6))
		ipv6_change_dsfield(ipv6_hdr(skb), INET_ECN_MASK, dscp << 2);
}

/* The DSCP on every segment of a frame list too, whose segments keep their
 * own headers when the qdisc cuts it. A segment whose header is shared with a
 * clone keeps the DSCP it has.
 */
static int ppe_flow_dscp_segs(struct sk_buff *skb, u8 dscp)
{
	unsigned int hlen = skb->protocol == htons(ETH_P_IP) ?
			    sizeof(struct iphdr) : sizeof(struct ipv6hdr);
	struct sk_buff *seg;
	int err;

	err = skb_ensure_writable(skb, skb_network_offset(skb) + hlen);
	if (err)
		return err;
	ppe_flow_dscp_apply(skb, dscp);

	skb_walk_frags(skb, seg) {
		const u8 *nh = skb_network_header(seg);

		/* GRO left each segment's network header where it was */
		if (!seg->network_header || skb_header_cloned(seg) ||
		    nh + hlen > skb_tail_pointer(seg) ||
		    nh[0] >> 4 != (skb->protocol == htons(ETH_P_IP) ? 4 : 6))
			continue;
		if (skb->protocol == htons(ETH_P_IP))
			ipv4_change_dsfield(ip_hdr(seg), INET_ECN_MASK, dscp << 2);
		else
			ipv6_change_dsfield(ipv6_hdr(seg), INET_ECN_MASK,
					    dscp << 2);
	}

	return 0;
}

/* The small-packet rule of the switch classifier, for the egress it cannot
 * reach: a frame to a Wi-Fi client leaves by the CPU port and mac80211 then
 * picks its access category from skb->priority, which nothing on the way from
 * the switch has set. The rule is the switch's own: a frame whose L3 length is
 * at most small_pkt_len, and that is not a TCP segment with PSH, gets
 * small_pkt_prio, here as the direct 802.1d tag cfg80211_classify8021d() reads
 * from 256 to 263. A segment with PSH ends a write of a flow whose others are
 * full size, and in a higher access category it would overtake them.
 */
static void ppe_flow_wifi_prio(struct sk_buff *skb)
{
	unsigned int len = READ_ONCE(ppe_small_pkt_len), l3, off = ETH_HLEN;
	const u8 *nh = skb->data + ETH_HLEN;
	u8 proto;

	if (!len)
		return;

	if (skb->protocol == htons(ETH_P_IP)) {
		const struct iphdr *iph = (const void *)nh;

		l3 = ntohs(iph->tot_len);
		proto = iph->protocol;
		off += iph->ihl * 4;
	} else {
		const struct ipv6hdr *ip6h = (const void *)nh;

		l3 = sizeof(*ip6h) + ntohs(ip6h->payload_len);
		proto = ip6h->nexthdr;
		off += sizeof(*ip6h);
	}

	if (l3 > len)
		return;

	if (proto == IPPROTO_TCP &&
	    (skb_headlen(skb) < off + sizeof(struct tcphdr) ||
	     tcp_flag_byte((const struct tcphdr *)(skb->data + off)) & TCPHDR_PSH))
		return;

	skb->priority = 256 + READ_ONCE(ppe_small_pkt_prio);
}

/* A slot is one pointer, so a poll finds a flow's egress, port, VLAN, DSCP
 * and conntrack together, and none of them change while the entry is in it.
 */
static void ppe_flow_slot_set(struct qca_ppe_priv *priv,
			      struct ppe_flow_entry *entry, u32 index)
{
	rcu_assign_pointer(priv->flow_slot[index], entry);
}

/* Only the entry's own: the hardware may have handed the index on. */
static void ppe_flow_slot_clear(struct qca_ppe_priv *priv,
				struct ppe_flow_entry *entry, u32 index)
{
	if (rcu_access_pointer(priv->flow_slot[index]) == entry)
		RCU_INIT_POINTER(priv->flow_slot[index], NULL);
}

/* The shaper device. It stands where an ifb would, in front of the devices
 * a direction's flows leave by, and carries that direction's qdisc. What the
 * host forwards or sends itself is redirected to it, as to an ifb, and it
 * hands that on to the device the redirect came from, or back to the receive
 * path. A frame the PPE built for a flow is handed to it by ppe_flow_xmit()
 * instead: one for a switch port goes straight into the conduit's ring once
 * the qdisc lets it go, with no other device or qdisc on its way; one for a
 * device outside the switch, such as Wi-Fi, to that device.
 */
struct ppe_shaper {
	struct qca_ppe_priv *priv;
	struct net_device *conduit;
	/* By shaper queue: a frame of the batch the qdisc is handing over went
	 * into the conduit's ring with netdev_xmit_more() set, so the ring's
	 * doorbell is still to ring (ppe_shaper_held_set()).
	 */
	unsigned long held;
};

static const struct net_device_ops ppe_shaper_ops;

static bool ppe_shaper_is(const struct net_device *dev)
{
	return dev->netdev_ops == &ppe_shaper_ops;
}

/* Whether upload flows are built whole by the PPE: their shaper is this
 * driver's device, which sends them to the conduit.
 */
static bool ppe_flow_ul_push(struct qca_ppe_priv *priv)
{
	struct net_device *sh = priv->shaper_dev[1];

	lockdep_assert_held(&priv->flow_lock);

	return sh && priv->ul_shaper == sh->ifindex;
}

/* The driver's shaper devices take the queue wait bits of struct
 * qca_ppe_priv in two halves, download first, a bit per transmit queue.
 */
#define PPE_SHAPER_WAIT_QUEUES	(BITS_PER_LONG / 2)

/* The qdisc offers a refused frame again only once its queue runs, so the
 * queue stops until the conduit's queue @qi has room: the conduit's TX
 * completion or its open then calls ppe_shaper_tx_wake(). The stop is
 * ordered before the look at the conduit's queue, which goes on at once
 * when the room came meanwhile, or when the queue was only frozen for a
 * moment by its lock holder. A device on its way out, no longer the
 * shaper of either direction, is not stopped.
 */
static void ppe_shaper_wait(struct net_device *dev, u16 sq, u16 qi)
{
	struct ppe_shaper *sh = netdev_priv(dev);
	struct qca_ppe_priv *priv = sh->priv;
	struct netdev_queue *txq = netdev_get_tx_queue(dev, sq);
	unsigned int bit = sq;

	if (dev == READ_ONCE(priv->shaper_dev[1]))
		bit += PPE_SHAPER_WAIT_QUEUES;
	else if (dev != READ_ONCE(priv->shaper_dev[0]))
		return;
	if (sq >= PPE_SHAPER_WAIT_QUEUES)
		return;

	set_bit(bit, &priv->shaper_wait);
	netif_tx_stop_queue(txq);
	/* pairs with the smp_mb() in edma_tx_ready() */
	smp_mb();
	if (qca_edma_port_xmit_ready(sh->conduit, qi))
		netif_tx_wake_queue(txq);
}

/**
 * ppe_shaper_tx_wake - the conduit's transmit queue has room again
 * @ds: the switch
 * @queue: the conduit queue
 *
 * Wakes every queue of the driver's shaper devices that stopped for @queue
 * (ppe_shaper_wait()), by the folding ppe_shaper_conduit_xmit() uses now,
 * so that a queue that stopped before the conduit's queues changed in
 * number is woken by the conduit's open that follows the change.
 * Called with bottom halves off; the shaper devices are freed only after
 * an RCU grace period once they are no longer named here.
 */
void ppe_shaper_tx_wake(struct dsa_switch *ds, unsigned int queue)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	unsigned long wait = READ_ONCE(priv->shaper_wait);
	unsigned int d, sq, n, bit;

	if (!wait)
		return;

	for (d = 0; d < ARRAY_SIZE(priv->shaper_dev); d++) {
		struct net_device *dev = READ_ONCE(priv->shaper_dev[d]);
		struct ppe_shaper *sh;

		if (!dev)
			continue;
		sh = netdev_priv(dev);
		n = READ_ONCE(sh->conduit->real_num_tx_queues);
		for (sq = 0; sq < min_t(unsigned int, dev->real_num_tx_queues,
					PPE_SHAPER_WAIT_QUEUES); sq++) {
			bit = d * PPE_SHAPER_WAIT_QUEUES + sq;
			if (!(wait & BIT(bit)) || !n || sq % n != queue)
				continue;
			if (test_and_clear_bit(bit, &priv->shaper_wait))
				netif_tx_wake_queue(netdev_get_tx_queue(dev, sq));
		}
	}
}

/* What ppe_shaper_conduit_xmit() leaves for the end of the batch. A queue
 * past the bits of @held is always taken as holding frames.
 */
static void ppe_shaper_held_set(struct ppe_shaper *sh, u16 sq, bool held)
{
	if (sq >= BITS_PER_LONG)
		return;
	if (held) {
		if (!test_bit(sq, &sh->held))
			set_bit(sq, &sh->held);
	} else if (test_bit(sq, &sh->held)) {
		clear_bit(sq, &sh->held);
	}
}

static bool ppe_shaper_held_take(struct ppe_shaper *sh, u16 sq)
{
	if (sq >= BITS_PER_LONG)
		return true;

	return test_bit(sq, &sh->held) && test_and_clear_bit(sq, &sh->held);
}

/* Into the conduit's ring for switch port @port, as the conduit's own
 * transmit would be called from its qdisc, on the queue of the ring the
 * frame arrived on. A full ring leaves the frame in the shaper's qdisc,
 * which offers it again. With @src, @port is the port the switch takes the
 * frame as received on, which it then looks up and forwards itself.
 */
static netdev_tx_t ppe_shaper_conduit_xmit(struct sk_buff *skb,
					   struct net_device *dev,
					   unsigned int port, bool src)
{
	struct ppe_shaper *sh = netdev_priv(dev);
	struct net_device *conduit = sh->conduit;
	struct netdev_queue *txq;
	unsigned int len = skb->len;
	netdev_tx_t rc;
	u16 qi, sq;

	/* The conduit's transmit picks its ring by the frame's queue mapping,
	 * which has to name the queue locked here: the conduit can have fewer
	 * queues than the shaper. A refused frame goes back to the qdisc with
	 * the shaper's queue it came from.
	 */
	sq = skb_get_queue_mapping(skb);
	qi = sq;
	if (unlikely(qi >= conduit->real_num_tx_queues))
		qi %= conduit->real_num_tx_queues;
	txq = netdev_get_tx_queue(conduit, qi);

	skb->dev = conduit;
	skb_set_queue_mapping(skb, qi);
	__netif_tx_lock(txq, smp_processor_id());
	if (unlikely(netif_xmit_frozen_or_stopped(txq)))
		rc = NETDEV_TX_BUSY;
	else if (src)
		rc = qca_edma_src_port_xmit(skb, conduit, port);
	else
		rc = qca_edma_port_xmit(skb, conduit, port);
	/* The refusal ends the batch. A queue the conduit stopped has had its
	 * doorbell rung; one that is only frozen, or one that refused a
	 * source-port frame behind the frames waiting there for room, may
	 * still hold the batch's earlier frames.
	 */
	if (unlikely(rc == NETDEV_TX_BUSY) && !netif_tx_queue_stopped(txq))
		qca_edma_port_flush(conduit, qi);
	__netif_tx_unlock(txq);

	if (unlikely(rc == NETDEV_TX_BUSY)) {
		ppe_shaper_held_set(sh, sq, false);
		skb->dev = dev;
		skb_set_queue_mapping(skb, sq);
		atomic_inc(&sh->priv->shaper_busy);
		ppe_shaper_wait(dev, sq, qi);
		return NETDEV_TX_BUSY;
	}
	ppe_shaper_held_set(sh, sq, netdev_xmit_more());
	dev_sw_netstats_tx_add(dev, 1, len);

	return NETDEV_TX_OK;
}

/* A frame of a batch that does not go into the conduit's ring rings the
 * doorbell for the frames of the batch before it when it is the last.
 */
static void ppe_shaper_conduit_flush(struct net_device *conduit, u16 qi)
{
	struct netdev_queue *txq;

	if (unlikely(qi >= conduit->real_num_tx_queues))
		qi %= conduit->real_num_tx_queues;
	txq = netdev_get_tx_queue(conduit, qi);

	__netif_tx_lock(txq, smp_processor_id());
	if (!netif_tx_queue_stopped(txq))
		qca_edma_port_flush(conduit, qi);
	__netif_tx_unlock(txq);
}

/* The uplink's path as ppe_flow_shaper_path() last wrote it, for a reader
 * that does not hold flow_lock.
 */
struct ppe_ul_path {
	u64 h_dest;
	u64 h_source;
	int dev;
	int port;
	u16 vid;
	__be16 tpid;
	u16 sid;
};

static void ppe_flow_ul_read(struct qca_ppe_priv *priv, struct ppe_ul_path *ul)
{
	unsigned int seq;

	do {
		seq = read_seqbegin(&priv->ul_seq);
		ul->dev = priv->ul_dev;
		ul->port = priv->ul_port;
		ul->vid = priv->ul_vid;
		ul->tpid = priv->ul_tpid;
		ul->sid = priv->ul_sid;
		ul->h_dest = priv->ul_h_dest;
		ul->h_source = priv->ul_h_source;
	} while (read_seqretry(&priv->ul_seq, seq));
}

/* What the host routed to a PPPoE uplink, redirected here from its egress:
 * built the way the switch builds an offloaded upload frame, with the
 * session, the VLAN tag and the port the uplink's own path resolves to, so
 * that it too goes straight to the conduit rather than through the PPP,
 * PPPoE, VLAN and switch port devices. The tag is the uplink VLAN's own,
 * 802.1Q or 802.1ad. Anything else, a path with two VLANs included, goes the
 * ifb way.
 */
static int ppe_shaper_ul_frame(struct qca_ppe_priv *priv, struct sk_buff *skb,
			       struct net_device *to, struct net_device *conduit)
{
	struct ppe_ul_path ul;
	struct pppoe_hdr *ph;
	struct ethhdr *eth;
	__be16 proto;
	int len;

	ppe_flow_ul_read(priv, &ul);
	if (to->ifindex != ul.dev ||
	    to->type != ARPHRD_PPP || ul.port < 0 || !ul.sid ||
	    (ul.vid && !ul.tpid) || skb_is_gso(skb) ||
	    skb->from_ingress || skb_network_offset(skb))
		return -1;

	if (skb->protocol == htons(ETH_P_IP))
		proto = htons(PPP_IP);
	else if (skb->protocol == htons(ETH_P_IPV6))
		proto = htons(PPP_IPV6);
	else
		return -1;

	if (skb->ip_summed == CHECKSUM_PARTIAL && skb_checksum_help(skb))
		return -1;
	if (skb_cow_head(skb, ETH_HLEN + PPPOE_SES_HLEN +
			 conduit->needed_headroom))
		return -1;

	len = skb->len;
	*(__be16 *)__skb_push(skb, sizeof(proto)) = proto;
	ph = __skb_push(skb, sizeof(*ph));
	ph->ver = 1;
	ph->type = 1;
	ph->code = 0;
	ph->sid = htons(ul.sid);
	ph->length = htons(len + sizeof(proto));
	eth = __skb_push(skb, ETH_HLEN);
	u64_to_ether_addr(ul.h_dest, eth->h_dest);
	u64_to_ether_addr(ul.h_source, eth->h_source);
	eth->h_proto = htons(ETH_P_PPP_SES);
	skb_reset_mac_header(skb);
	skb->protocol = htons(ETH_P_PPP_SES);
	if (ul.vid)
		__vlan_hwaccel_put_tag(skb, ul.tpid, ul.vid);

	return ul.port;
}

static void ppe_shaper_port_set(struct qca_ppe_priv *priv, struct sk_buff *skb,
				unsigned int port)
{
	skb_dst_drop(skb);
	skb_dst_set(skb, dst_clone(&priv->shaper_md[port]->dst));
}

static int ppe_shaper_port_get(struct qca_ppe_priv *priv,
			       const struct sk_buff *skb)
{
	struct metadata_dst *md = skb_metadata_dst(skb);
	u32 port;

	if (!md || md->type != METADATA_HW_PORT_MUX)
		return -1;

	port = md->u.port_info.port_id;
	if (port >= PPE_NUM_PORTS || md != priv->shaper_md[port])
		return -1;

	return port;
}

/* The PPPoE session header of a frame the PPE built for the uplink, behind
 * its C-tag when the tag is in the frame, or NULL.
 */
static struct pppoe_hdr *ppe_shaper_pppoe(struct sk_buff *skb)
{
	unsigned int off = ETH_HLEN;
	__be16 type;

	/* only a frame that starts at its Ethernet header, an IP packet
	 * redirected from the uplink has its network header at the start
	 */
	if (skb_network_offset(skb) < ETH_HLEN + PPPOE_SES_HLEN ||
	    skb_headlen(skb) < ETH_HLEN + VLAN_HLEN + PPPOE_SES_HLEN)
		return NULL;
	type = ((struct ethhdr *)skb->data)->h_proto;
	if (type == htons(ETH_P_8021Q)) {
		type = ((struct vlan_hdr *)(skb->data + off))->h_vlan_encapsulated_proto;
		off += VLAN_HLEN;
	}
	if (type != htons(ETH_P_PPP_SES))
		return NULL;

	return (struct pppoe_hdr *)(skb->data + off);
}

/* A segment of a merged upload carries the session length of the aggregate,
 * which skb_segment_list() copied from its head: each frame gets its own
 * here, before it leaves. Return: false when the frame cannot be written.
 */
static bool ppe_shaper_pppoe_len(struct qca_ppe_priv *priv, struct sk_buff *skb)
{
	struct pppoe_hdr *ph = ppe_shaper_pppoe(skb);
	__be16 len;

	if (!ph)
		return true;
	len = htons(skb->len - ((u8 *)(ph + 1) - skb->data));
	if (ph->length == len)
		return true;

	if (skb_header_cloned(skb)) {
		if (pskb_expand_head(skb, 0, 0, GFP_ATOMIC))
			return false;
		ph = ppe_shaper_pppoe(skb);
	}
	ph->length = len;
	atomic_inc(&priv->shaper_pppoe_len);

	return true;
}

/* A frame for a switch port goes into the conduit's ring by
 * qca_edma_port_xmit(), and a virtual port's upload queued here before the PPE
 * by qca_edma_src_port_xmit(), past the validation the stack gives a frame of
 * the conduit's own. So it is validated here as one: against the conduit's
 * features and its features check, so that a GSO frame the engine cannot cut
 * itself is segmented on the way out of the shaper, as it would be on the
 * way into the conduit. Any other frame is validated again by the device it
 * is handed on to. A merged upload is cut here, by the stack before the
 * transmit, as the qdisc's own split would: whether the engine's segmentation
 * rewrites a PPPoE session's length is not known, so it is not asked to.
 */
static netdev_features_t ppe_shaper_features_check(struct sk_buff *skb,
						   struct net_device *dev,
						   netdev_features_t features)
{
	struct ppe_shaper *sh = netdev_priv(dev);
	struct net_device *conduit = sh->conduit;

	if (skb_is_gso(skb) && ppe_shaper_pppoe(skb))
		features &= ~NETIF_F_GSO_MASK;

	features = vlan_features_check(skb, features);
	if (ppe_shaper_port_get(sh->priv, skb) < 0) {
		/* Only a frame for a switch port is sent as a frame list
		 * whole; any other leaves the shaper as before, cut.
		 */
		features &= ~NETIF_F_GSO_FRAGLIST;
		if (ppe_vp_shaper_port(sh->priv, skb) < 0)
			return features;
	}

	features = netdev_intersect_features(features, conduit->features);
	if (conduit->netdev_ops->ndo_features_check)
		features = conduit->netdev_ops->ndo_features_check(skb, conduit,
								   features);

	return features;
}

/* A frame ppe_flow_xmit() built for a switch port carries this driver's dst
 * for that port, and one a virtual port's flow put here before the PPE the
 * dst of that port (ppe_vp_shaper_port()), which goes into the PPE as
 * received on it; anything else came by a redirect and names the device to
 * hand it on to in skb_iif, as for an ifb, which drops the rest.
 */
static netdev_tx_t __ppe_shaper_xmit(struct sk_buff *skb,
				     struct net_device *dev)
{
	struct ppe_shaper *sh = netdev_priv(dev);
	bool more = netdev_xmit_more();
	struct net_device *to = NULL;
	int port;

	port = ppe_shaper_port_get(sh->priv, skb);
	if (port >= 0) {
		if (unlikely(!ppe_shaper_pppoe_len(sh->priv, skb))) {
			if (!more &&
			    ppe_shaper_held_take(sh, skb_get_queue_mapping(skb)))
				ppe_shaper_conduit_flush(sh->conduit,
							 skb_get_queue_mapping(skb));
			dev_core_stats_tx_dropped_inc(dev);
			kfree_skb(skb);
			return NETDEV_TX_OK;
		}
		return ppe_shaper_conduit_xmit(skb, dev, port, false);
	}

	port = ppe_vp_shaper_port(sh->priv, skb);
	if (port >= 0)
		return ppe_shaper_conduit_xmit(skb, dev, port, true);

	if (skb->redirected)
		to = dev_get_by_index_rcu(dev_net(dev), skb->skb_iif);
	if (unlikely(!to)) {
		if (!more &&
		    ppe_shaper_held_take(sh, skb_get_queue_mapping(skb)))
			ppe_shaper_conduit_flush(sh->conduit,
						 skb_get_queue_mapping(skb));
		dev_core_stats_tx_dropped_inc(dev);
		kfree_skb(skb);
		return NETDEV_TX_OK;
	}

	if (dev == READ_ONCE(sh->priv->shaper_dev[1])) {
		port = ppe_shaper_ul_frame(sh->priv, skb, to, sh->conduit);
		if (port >= 0)
			return ppe_shaper_conduit_xmit(skb, dev, port, false);
	}

	/* more was read on entry: the transmit this frame is handed to
	 * below sets the flag for its own batch. Only a batch that left a
	 * frame in the conduit's ring takes the conduit's locks here.
	 */
	if (!more && ppe_shaper_held_take(sh, skb_get_queue_mapping(skb)))
		ppe_shaper_conduit_flush(sh->conduit,
					 skb_get_queue_mapping(skb));

	/* As an ifb hands a frame on: tc and netfilter are skipped on the
	 * way out, so that the redirect that brought it is not taken again.
	 */
	dev_sw_netstats_tx_add(dev, 1, skb->len);
	skb->redirected = 0;
#ifdef CONFIG_NET_CLS_ACT
	skb->tc_skip_classify = 1;
#endif
	nf_skip_egress(skb, true);
	skb->dev = to;
	skb->skb_iif = dev->ifindex;

	if (skb->from_ingress) {
		skb_pull_rcsum(skb, skb->mac_len);
		netif_rx(skb);
	} else {
		dev_queue_xmit(skb);
	}

	return NETDEV_TX_OK;
}

/* The device counts what its qdisc hands it as received and what it passes
 * on as sent, as an ifb does, so that a tool written for the ifb it stands in
 * for reads the shaped rate from either counter. A frame the conduit refuses
 * goes back to the qdisc and is counted when it comes again.
 */
static netdev_tx_t ppe_shaper_xmit(struct sk_buff *skb, struct net_device *dev)
{
	unsigned int len = skb->len;
	netdev_tx_t rc;

	rc = __ppe_shaper_xmit(skb, dev);
	if (rc == NETDEV_TX_OK)
		dev_sw_netstats_rx_add(dev, len);

	return rc;
}

static const struct net_device_ops ppe_shaper_ops = {
	.ndo_start_xmit = ppe_shaper_xmit,
	.ndo_features_check = ppe_shaper_features_check,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_get_stats64 = dev_get_tstats64,
};

/* The checksum is offered per protocol, as the conduit offers it. A frame
 * for the conduit's ring is validated with the features
 * ppe_shaper_features_check() takes from the conduit, which
 * netif_skb_features() applies as a mask of these: NETIF_F_HW_CSUM here
 * would mask out the conduit's NETIF_F_IP_CSUM and NETIF_F_IPV6_CSUM, so the
 * stack would checksum and segment every such frame in software.
 */
#define PPE_SHAPER_FEATURES	(NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM | \
				 NETIF_F_SG | NETIF_F_FRAGLIST | \
				 NETIF_F_TSO_ECN | NETIF_F_TSO | NETIF_F_TSO6 | \
				 NETIF_F_GSO_ENCAP_ALL | NETIF_F_HIGHDMA | \
				 NETIF_F_HW_VLAN_CTAG_TX | \
				 NETIF_F_HW_VLAN_STAG_TX)

static void ppe_shaper_setup(struct net_device *dev)
{
	dev->netdev_ops = &ppe_shaper_ops;
	ether_setup(dev);
	dev->tx_queue_len = 32;
	dev->features |= PPE_SHAPER_FEATURES;
	/* for a switch port's frame only (ppe_shaper_features_check()) */
	dev->features |= NETIF_F_GSO_FRAGLIST;
	dev->hw_features |= dev->features;
	dev->hw_enc_features |= dev->features;
	dev->vlan_features |= PPE_SHAPER_FEATURES & ~(NETIF_F_HW_VLAN_CTAG_TX |
						      NETIF_F_HW_VLAN_STAG_TX);
	dev->vlan_features |= NETIF_F_GSO_FRAGLIST;
	dev->flags |= IFF_NOARP;
	dev->flags &= ~IFF_MULTICAST;
	dev->priv_flags &= ~IFF_TX_SKB_SHARING;
	dev->lltx = true;
	dev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	netif_keep_dst(dev);
	eth_hw_addr_random(dev);
	dev->needs_free_netdev = true;
	dev->min_mtu = 0;
	dev->max_mtu = 0;
	netif_set_tso_max_size(dev, GSO_MAX_SIZE);
}

static struct net_device *ppe_shaper_create(struct qca_ppe_priv *priv,
					    const char *name)
{
	struct net_device *dev;
	struct ppe_shaper *sh;
	int ret;

	dev = alloc_netdev_mqs(sizeof(*sh), name, NET_NAME_USER,
			       ppe_shaper_setup, num_possible_cpus(), 1);
	if (!dev)
		return ERR_PTR(-ENOMEM);
	sh = netdev_priv(dev);
	sh->priv = priv;
	sh->conduit = dsa_to_port(&priv->ds, QCA_PPE_CPU_PORT)->conduit;

	ret = register_netdev(dev);
	if (ret) {
		free_netdev(dev);
		return ERR_PTR(ret);
	}

	return dev;
}

/* An upload frame the PPE built for the shaper device carries its PPPoE
 * header already; the qdisc classifies and marks by the IP header behind it,
 * which the network header points at. The flow's VLAN tag, @vid, is in the
 * frame or, when the engine took it off on the way to the CPU, added on the
 * way out as the host would.
 */
static bool ppe_flow_push_parse(struct sk_buff *skb, u16 vid)
{
	unsigned int off = ETH_HLEN;
	__be16 type = eth_hdr(skb)->h_proto;

	if (eth_type_vlan(type)) {
		if (skb_headlen(skb) < off + VLAN_HLEN)
			return false;
		type = ((struct vlan_hdr *)(skb->data + off))->h_vlan_encapsulated_proto;
		off += VLAN_HLEN;
	} else if (vid) {
		__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021Q), vid);
	}

	if (type == htons(ETH_P_PPP_SES)) {
		__be16 ppp;

		if (skb_headlen(skb) < off + PPPOE_SES_HLEN)
			return false;
		ppp = *(__be16 *)(skb->data + off + sizeof(struct pppoe_hdr));
		type = ppp == htons(PPP_IP) ? htons(ETH_P_IP) :
		       ppp == htons(PPP_IPV6) ? htons(ETH_P_IPV6) : 0;
		off += PPPOE_SES_HLEN;
	}

	if (type != htons(ETH_P_IP) && type != htons(ETH_P_IPV6))
		return false;

	skb->protocol = type;
	skb_set_network_header(skb, off);
	/* the segmentation of a merged frame copies this much of the head */
	skb_reset_mac_len(skb);

	return true;
}

/* The index in a frame's preheader is all that names its flow, and a frame the
 * PPE routed before its flow's entry was deleted may be read after the index
 * went to another flow. The PPE wrote its flow's translated tuple into it,
 * so a frame whose tuple is not the entry's is another flow's. An IPv6 frame
 * with an extension header is told by its addresses alone. A frame whose
 * headers end before the tuple, or that carries neither IPv4 nor IPv6, is
 * told neither way.
 */
enum ppe_flow_frame {
	PPE_FRAME_OF_FLOW,
	PPE_FRAME_OTHER_FLOW,
	PPE_FRAME_UNPARSED,
};

static enum ppe_flow_frame ppe_flow_frame_of(const struct ppe_flow_entry *entry,
					     const struct sk_buff *skb)
{
	unsigned int len = skb_headlen(skb), off = ETH_HLEN;
	const u8 *d = skb->data;
	const __be16 *ports;
	__be16 type;
	int i;

	if (len < ETH_HLEN)
		return PPE_FRAME_UNPARSED;
	type = ((const struct ethhdr *)d)->h_proto;
	for (i = 0; i < 2 && eth_type_vlan(type); i++) {
		if (len < off + VLAN_HLEN)
			return PPE_FRAME_UNPARSED;
		type = ((const struct vlan_hdr *)(d + off))->h_vlan_encapsulated_proto;
		off += VLAN_HLEN;
	}
	if (type == htons(ETH_P_PPP_SES)) {
		__be16 ppp;

		if (len < off + PPPOE_SES_HLEN)
			return PPE_FRAME_UNPARSED;
		ppp = *(const __be16 *)(d + off + sizeof(struct pppoe_hdr));
		type = ppp == htons(PPP_IP) ? htons(ETH_P_IP) :
		       ppp == htons(PPP_IPV6) ? htons(ETH_P_IPV6) : 0;
		off += PPPOE_SES_HLEN;
	}

	if (type == htons(ETH_P_IP)) {
		const struct iphdr *iph = (const void *)(d + off);

		if (len < off + sizeof(*iph) || iph->ihl < 5)
			return PPE_FRAME_UNPARSED;
		if (entry->v6 || iph->protocol != entry->proto ||
		    iph->saddr != entry->addr.v4[0] ||
		    iph->daddr != entry->addr.v4[1])
			return PPE_FRAME_OTHER_FLOW;
		off += iph->ihl * 4;
	} else if (type == htons(ETH_P_IPV6)) {
		const struct ipv6hdr *ip6h = (const void *)(d + off);

		if (len < off + sizeof(*ip6h))
			return PPE_FRAME_UNPARSED;
		if (!entry->v6 ||
		    !ipv6_addr_equal(&ip6h->saddr, &entry->addr.v6[0]) ||
		    !ipv6_addr_equal(&ip6h->daddr, &entry->addr.v6[1]))
			return PPE_FRAME_OTHER_FLOW;
		if (ip6h->nexthdr != entry->proto)
			return ipv6_ext_hdr(ip6h->nexthdr) ? PPE_FRAME_OF_FLOW :
							     PPE_FRAME_OTHER_FLOW;
		off += sizeof(*ip6h);
	} else {
		return PPE_FRAME_UNPARSED;
	}

	if (entry->proto == IPPROTO_GRE)
		return PPE_FRAME_OF_FLOW;
	if (len < off + sizeof(entry->port))
		return PPE_FRAME_UNPARSED;
	ports = (const __be16 *)(d + off);

	return ports[0] == entry->port[0] && ports[1] == entry->port[1] ?
	       PPE_FRAME_OF_FLOW : PPE_FRAME_OTHER_FLOW;
}

/**
 * ppe_flow_gso - what the egress of a flow takes as one GSO frame
 * @ds: the switch
 * @skb: a frame of the flow, with skb->data at its Ethernet header
 * @flow: the flow index from the frame's receive preheader
 * @gso: filled with the limits of the devices the frame passes
 *
 * ppe_flow_xmit() sends a frame to the flow's device, or into the download
 * shaper in front of it, by dev_queue_xmit(), so a merged frame meets the
 * same qdiscs as a single one, and a qdisc that splits GSO frames splits it
 * into the frames it was made of. The limits are those of the devices the
 * frame passes: the flow's device, or for a download flow the shaper device
 * and what it hands the frame to, which for a switch port behind this
 * driver's own shaper is the conduit, not the flow's device. An upload the
 * PPE built whole for the driver's own upload shaper device takes it with the
 * limits of that device, which cuts it into its frames
 * (ppe_shaper_features_check()) and gives each its own PPPoE length; any
 * other upload flow is not merged: the uplink is shaped per frame. A
 * download for a switch port behind the driver's own shaper device is merged
 * into a frame list (@gso's flist), which the shaper's qdisc cuts back into
 * the frames received, and which the conduit sends whole as one TSO frame.
 *
 * Called from the EDMA NAPI poll.
 *
 * Return: false when the flow has no egress that takes a merged frame, or
 * @skb is not of the flow.
 */
bool ppe_flow_gso(struct dsa_switch *ds, const struct sk_buff *skb, u32 flow,
		  struct qca_edma_gso *gso)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	const struct ppe_flow_entry *entry;
	struct net_device *dev, *shaper;
	u64 xdev;

	if (flow >= priv->data->num_flow_entries)
		return false;
	entry = rcu_dereference_bh(priv->flow_slot[flow]);
	if (!entry || ppe_flow_frame_of(entry, skb) != PPE_FRAME_OF_FLOW)
		return false;
	xdev = entry->xdev;

	dev = rcu_dereference_bh(entry->xndev);
	if (!dev || !netif_running(dev))
		return false;

	gso->flist = false;
	if ((xdev & (PPE_XDEV_UL | PPE_XDEV_PUSH | PPE_XDEV_VPQ)) ==
	    (PPE_XDEV_UL | PPE_XDEV_PUSH)) {
		if (!ppe_shaper_is(dev))
			return false;
		gso->features = dev->features;
		gso->max_segs = dev->gso_max_segs;
		gso->max_size = dev->gso_max_size;
		return true;
	}
	if (xdev & (PPE_XDEV_UL | PPE_XDEV_PUSH))
		return false;

#if IS_ENABLED(CONFIG_CFG80211_HEADERS)
	/* The segments of a frame that ppe_flow_wifi_prio() ranks by its own
	 * length would be ranked by the length of the whole.
	 */
	if (dev->ieee80211_ptr &&
	    skb->len - ETH_HLEN <= READ_ONCE(ppe_small_pkt_len))
		return false;
#endif

	gso->features = dev->features;
	gso->max_segs = dev->gso_max_segs;
	gso->max_size = dev->gso_max_size;

	if (xdev & PPE_XDEV_DL) {
		shaper = rcu_dereference_bh(priv->dl_ndev);
		if (shaper && netif_running(shaper)) {
			/* as ppe_flow_xmit() and ppe_shaper_xmit() send it */
			if (entry->xport && ppe_shaper_is(shaper)) {
				struct ppe_shaper *sh = netdev_priv(shaper);

				dev = sh->conduit;
				gso->features = dev->features;
				gso->max_segs = dev->gso_max_segs;
				gso->max_size = dev->gso_max_size;
			}
			gso->features &= shaper->features;
			gso->max_segs = min(gso->max_segs, shaper->gso_max_segs);
			gso->max_size = min(gso->max_size, shaper->gso_max_size);
			/* The shaper's qdisc may cut the frame; whole, it goes
			 * into the conduit's ring, which sends a frame list as
			 * one TSO frame.
			 */
			gso->flist = entry->xport && ppe_shaper_is(shaper) &&
				     (gso->features & NETIF_F_GSO_FRAGLIST);
		}
	}

	return true;
}

/**
 * ppe_flow_xmit - send a frame the PPE routed to the CPU port for a flow
 * @ds: the switch
 * @skb: the frame, with skb->data at its Ethernet header
 * @flow: the flow index from the frame's receive preheader
 *
 * The flow's egress is a device outside the switch, or behind a software
 * shaper. The frame arrives finished, so it goes straight out. Called from
 * the EDMA NAPI poll.
 *
 * Return: false, with @skb untouched, when the index names no flow with such
 * an egress or a flow the frame is not of; true once @skb has been sent or
 * freed.
 */
bool ppe_flow_xmit(struct dsa_switch *ds, struct sk_buff *skb, u32 flow)
{
	struct qca_ppe_priv *priv = ds_to_priv(ds);
	struct net_device *dev, *shaper, *uplink;
	const struct ppe_flow_entry *entry;
	enum ppe_flow_frame match;
	u64 xdev;
	int up;
	u8 xport;

	if (flow >= priv->data->num_flow_entries)
		return false;
	entry = rcu_dereference_bh(priv->flow_slot[flow]);
	if (!entry)
		return false;
	match = ppe_flow_frame_of(entry, skb);
	if (unlikely(match != PPE_FRAME_OF_FLOW)) {
		atomic_inc(match == PPE_FRAME_OTHER_FLOW ?
			   &priv->flow_xmit_other_flow :
			   &priv->flow_xmit_unparsed);
		return false;
	}
	xdev = entry->xdev;

	dev = rcu_dereference_bh(entry->xndev);
	if (unlikely(!dev || !netif_running(dev)))
		goto drop;

	/* An upload shaper may sit on an ifb in front of the uplink, as the
	 * download one does: the frame is then built for the uplink and the
	 * ifb hands it on there once its qdisc lets it go. A frame the PPE
	 * built whole needs no uplink.
	 */
	uplink = dev;
	up = READ_ONCE(priv->uplink_dev);
	if ((xdev & (PPE_XDEV_UL | PPE_XDEV_PUSH)) == PPE_XDEV_UL && up &&
	    up != dev->ifindex) {
		uplink = rcu_dereference_bh(priv->uplink_ndev);
		if (unlikely(!uplink || !netif_running(uplink)))
			goto drop;
	}

	/* What the egress classifies on - tc, the Wi-Fi access category -
	 * reads the IP header and the flow hash, so both are set as the
	 * receive path would have. The flow index is unique per flow.
	 */
	skb->dev = dev;
	skb_reset_mac_header(skb);
	skb_set_network_header(skb, ETH_HLEN);
	skb->protocol = eth_hdr(skb)->h_proto;
	skb_set_hash(skb, hash_32(flow, 32), PKT_HASH_TYPE_L4);

	if (xdev & PPE_XDEV_PUSH) {
		if (unlikely(!ppe_flow_push_parse(skb, entry->vid)))
			goto drop;
	} else if ((xdev & PPE_XDEV_UL) && uplink->type != ARPHRD_ETHER) {
		/* An uplink that is not Ethernet, PPPoE's ppp device, takes
		 * the IP packet and builds its own link header.
		 */
		__skb_pull(skb, ETH_HLEN);
		skb_reset_network_header(skb);
		skb_reset_mac_header(skb);
	}

	/* an aggregate's frame list keeps a header per segment */
	if (entry->dscp && ppe_flow_dscp_segs(skb, entry->dscp & 0x3f))
		goto drop;

	if ((xdev & PPE_XDEV_PUSH) && skb_is_gso(skb)) {
		atomic_inc(&priv->flow_ul_aggs);
		atomic_add(skb_shinfo(skb)->gso_segs, &priv->flow_ul_agg_segs);
	}

#if IS_ENABLED(CONFIG_CFG80211_HEADERS)
	if (dev->ieee80211_ptr)
		ppe_flow_wifi_prio(skb);
#endif

	xport = entry->xport;

	/* Into the download shaper the way act_mirred sends an egress frame
	 * to an ifb: the ifb sends it on to skb_iif once its qdisc lets it go.
	 * The driver's own shaper device sends a frame for a switch port to
	 * the conduit instead. A shaper that has gone away leaves the frame
	 * unshaped, not lost. The LAN VLAN tag is the egress's, so the frame
	 * carries it either way.
	 */
	if (xdev & PPE_XDEV_DL) {
		if (entry->vid)
			__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021Q),
					       entry->vid);
		shaper = rcu_dereference_bh(priv->dl_ndev);
		if (likely(shaper && netif_running(shaper))) {
			skb->dev = shaper;
			if (xport && ppe_shaper_is(shaper)) {
				ppe_shaper_port_set(priv, skb, xport - 1);
			} else {
				skb->skb_iif = dev->ifindex;
				skb_set_redirected(skb, false);
			}
		} else {
			atomic_inc(&priv->flow_shaper_miss);
		}
	} else if (xdev & PPE_XDEV_UL) {
		ppe_flow_ct_attach(entry, skb);
		if (xdev & PPE_XDEV_PUSH) {
			if (unlikely(!xport))
				goto drop;
			ppe_shaper_port_set(priv, skb, xport - 1);
		} else if (uplink != dev) {
			skb->skb_iif = uplink->ifindex;
			skb_set_redirected(skb, false);
		}
	}

	dev_queue_xmit(skb);
	return true;

drop:
	atomic_inc(&priv->flow_xmit_drop);
	kfree_skb(skb);
	return true;
}

/**
 * ppe_flow_vp_shape - queue a virtual port's upload frame in the upload qdisc
 * @priv: the switch
 * @f: the flow the frame belongs to, found under RCU
 * @skb: the frame, with skb->data at its network header and its Ethernet
 *	header in front
 * @md: the virtual port's dst (ppe_vp_shaper_port())
 *
 * The frame of a flow ppe_flow_shape() gave PPE_XDEV_VPQ goes into the upload
 * shaper's qdisc as it arrived, and from there into the PPE as received on its
 * virtual port, which looks it up, translates it, adds PPPoE and VLAN and sends
 * it out of the uplink's port. Before the qdisc it is given what a frame of
 * the same connection on the host's path has there, so that the qdisc keys
 * both alike: the connection's conntrack, for CAKE's nat mode to see the
 * station; the DSCP of the conntrack mark; and the queue and hash the host's
 * frame gets. A host frame reaches the shaper through the uplink's single
 * transmit queue, which resets the queue mapping, and keeps the receive hash;
 * CAKE takes that hash as the flow's unless conntrack changed its keys, which
 * is the case for a translated frame. This frame is not translated yet, so
 * its hash is kept for the transmit queue but not offered to CAKE as an L4
 * one, which makes CAKE hash the conntrack's keys for it as well. An IPv6 or
 * an untranslated IPv4 frame keeps the hash CAKE takes for the host's frame.
 *
 * A frame longer than the uplink's MTU is left to the host's path, which
 * fragments it or answers it: the PPE would hand it back after the qdisc, and
 * the host's path would queue it a second time. Called from the virtual
 * port's ingress hook, under RCU.
 *
 * Return: what was done with @skb, see enum ppe_vp_shape.
 */
enum ppe_vp_shape ppe_flow_vp_shape(struct qca_ppe_priv *priv,
				    const struct ppe_vp_flow *f,
				    struct sk_buff *skb,
				    struct metadata_dst *md)
{
	const struct ppe_flow_entry *entry =
		container_of(f, struct ppe_flow_entry, vpf);
	struct net_device *dev, *up;
	unsigned int mtu;

	dev = rcu_dereference(entry->xndev);
	if (unlikely(!dev || !netif_running(dev) || !ppe_shaper_is(dev))) {
		atomic_inc(&priv->flow_shaper_miss);
		return PPE_VP_SHAPE_PPE;
	}

	up = rcu_dereference(priv->uplink_ndev);
	mtu = up ? READ_ONCE(up->mtu) : 0;
	if (mtu && (skb_is_gso(skb) ? !skb_gso_validate_network_len(skb, mtu) :
				      skb->len > mtu))
		return PPE_VP_SHAPE_HOST;

	if (entry->dscp && ppe_flow_dscp_segs(skb, entry->dscp & 0x3f))
		return PPE_VP_SHAPE_HOST;

	if (!skb_get_nfct(skb))
		ppe_flow_ct_attach(entry, skb);

	if (!entry->v6 &&
	    (entry->addr.v4[0] != f->key.addr.v4[0] ||
	     entry->addr.v4[1] != f->key.addr.v4[1] ||
	     entry->port[0] != f->key.port[0] ||
	     entry->port[1] != f->key.port[1]) && skb->l4_hash) {
		skb->l4_hash = 0;
		skb->sw_hash = 1;
	}
	skb_set_queue_mapping(skb, 0);

	__skb_push(skb, ETH_HLEN);
	skb_dst_drop(skb);
	skb_dst_set(skb, dst_clone(&md->dst));
	skb->dev = dev;
	dev_queue_xmit(skb);

	return PPE_VP_SHAPE_QUEUED;
}

/* Flows already handed over keep the DSCP they were built with, so a change
 * rebuilds them.
 */
void ppe_flow_ct_dscp_set(struct qca_ppe_priv *priv, bool on)
{
	guard(mutex)(&priv->flow_lock);
	guard(mutex)(&priv->vlan_lock);

	if (priv->ct_dscp == on)
		return;
	priv->ct_dscp = on;
	ppe_flow_shaper_drop(priv, false);
	ppe_flow_shaper_drop(priv, true);
}

void ppe_flow_uplink_get(struct qca_ppe_priv *priv, char *name)
{
	guard(mutex)(&priv->flow_lock);

	strscpy(name, priv->uplink_name, IFNAMSIZ);
}

/* Name the WAN's L3 device, or clear it with an empty name. It decides which
 * flows are the shaped ones in both directions, so the flows of both are
 * rebuilt.
 */
int ppe_flow_uplink_set(struct qca_ppe_priv *priv, const char *name)
{
	struct net_device *dev;
	int ifindex = 0;

	if (*name) {
		dev = dev_get_by_name(&init_net, name);
		if (!dev)
			return -ENODEV;
		ifindex = dev->ifindex;
		dev_put(dev);
	}

	guard(mutex)(&priv->flow_lock);
	guard(mutex)(&priv->vlan_lock);

	WRITE_ONCE(priv->uplink_dev, ifindex);
	strscpy(priv->uplink_name, name, IFNAMSIZ);
	ppe_flow_ndev_refresh(priv);
	ppe_flow_shaper_path(priv);
	ppe_flow_shaper_drop(priv, false);
	ppe_flow_shaper_drop(priv, true);

	return 0;
}

void ppe_flow_shaper_get(struct qca_ppe_priv *priv, bool upload, char *name)
{
	guard(mutex)(&priv->flow_lock);

	strscpy(name, upload ? priv->ul_shaper_name : priv->dl_shaper_name,
		IFNAMSIZ);
}

/* Name the device whose qdisc shapes one direction, or clear it with an
 * empty name. A name no device has yet gets the driver's own shaper device,
 * which goes again once the direction is cleared or named another device.
 * The flows of that direction already in the table were built for the old
 * path, so they are dropped and the flowtable offloads them again on the new
 * one.
 */
int ppe_flow_shaper_set(struct qca_ppe_priv *priv, bool upload,
			const char *name)
{
	struct net_device *dev, *own = NULL, *old;
	int ifindex = 0;

	if (*name) {
		dev = dev_get_by_name(&init_net, name);
		if (!dev) {
			own = ppe_shaper_create(priv, name);
			if (IS_ERR(own))
				return PTR_ERR(own);
			dev = own;
			dev_hold(dev);
		}
		ifindex = dev->ifindex;
		dev_put(dev);
	}

	scoped_guard(mutex, &priv->flow_lock) {
		guard(mutex)(&priv->vlan_lock);

		old = priv->shaper_dev[upload];
		if (old && old->ifindex == ifindex)
			old = NULL;
		else
			WRITE_ONCE(priv->shaper_dev[upload], own);

		if (upload) {
			WRITE_ONCE(priv->ul_shaper, ifindex);
			strscpy(priv->ul_shaper_name, name, IFNAMSIZ);
			/* The uplink decides which downloads are shaped as well. */
			ppe_flow_shaper_path(priv);
			ppe_flow_shaper_drop(priv, false);
		} else {
			WRITE_ONCE(priv->dl_shaper, ifindex);
			strscpy(priv->dl_shaper_name, name, IFNAMSIZ);
			ppe_flow_ndev_refresh(priv);
		}

		ppe_flow_shaper_drop(priv, upload);
	}

	/* Frames on their way to it found it by ifindex under RCU, which the
	 * unregistration waits out.
	 */
	if (old)
		unregister_netdev(old);

	return 0;
}

/* One path's egress L3 interface and nexthop words: out of @port with the
 * headers pushed in hardware (@push), or handed over through the CPU port for
 * the host to build them. Returns the egress interface index.
 */
static int ppe_flow_egress_path(struct qca_ppe_priv *priv,
				struct ppe_flow_data *data,
				struct ppe_flow_entry *entry, int port,
				int nh_port, bool push, bool snat, bool dnat,
				u32 *nh)
{
	const struct flow_offload_tuple *tuple = (void *)entry->cookie;
	u32 words[PPE_NEXTHOP_WORDS] = {};
	struct dsa_port *odp;
	int eg_l3_if, ifindex, ret;
	u32 eg_mtu;
	u64 mac;

	mac = ether_addr_to_u64(data->eth.h_source);
	ppe_entry_set(words, PPE_EG_L3_IF_MAC_OFF, PPE_EG_L3_IF_MAC_LEN, mac);
	if (data->pppoe_valid && push) {
		ppe_entry_set(words, PPE_EG_L3_IF_SESSION_OFF,
			      PPE_EG_L3_IF_SESSION_LEN, data->pppoe_sid);
		ppe_entry_set(words, PPE_EG_L3_IF_PPPOE_EN_OFF,
			      PPE_EG_L3_IF_PPPOE_EN_LEN, 1);
	}
	/* The size a routed frame leaves at. The hardware compares the length of
	 * the IP packet with it, without any header in front, and sends a larger
	 * one to the CPU. A pppoe session header the nexthop pushes rides inside
	 * the port's mtu rather than on top of it. The route may allow less than
	 * the port. The size joins the key because two interfaces sharing a
	 * source address need separate entries when they do not share a size.
	 */
	odp = dsa_to_port(&priv->ds, port);
	eg_mtu = odp->user->mtu -
		 (data->pppoe_valid && push ? PPPOE_SES_HLEN : 0);
	eg_mtu = min_t(u32, eg_mtu, tuple->mtu);
	/* A flow handed to a host device leaves at that device's size: the
	 * uplink's, which for PPPoE is under the port's, or for a flow routed
	 * out of the CPU port the size of the device outside the switch, not
	 * that of the conduit standing for the port. A larger frame then takes
	 * the host's path, which fragments it or answers with ICMP.
	 */
	ifindex = ppe_flow_size_ifindex(priv, entry);
	if (ifindex) {
		struct net_device *ul;

		rcu_read_lock();
		ul = dev_get_by_index_rcu(&init_net, ifindex);
		if (ul)
			eg_mtu = min_t(u32, eg_mtu, ul->mtu);
		rcu_read_unlock();
	}
	words[PPE_EG_L3_IF_WORDS] = eg_mtu;

	/* An L3 interface is one index with an ingress half and an egress half.
	 * ppe_flow_alloc_ingress() keys the ingress half by VSI or by port, so
	 * an egress interface allocated below PPE_L3_IF_FIXED would answer the
	 * size check out of some VSI's or port's ingress mtu, or overwrite it.
	 * Allocating above that range is what keeps the two halves from
	 * sharing an entry.
	 */
	ret = ppe_res_get(priv->eg_l3_if + PPE_L3_IF_FIXED,
			  PPE_EG_L3_IF_ENTRIES - PPE_L3_IF_FIXED, words,
			  PPE_EG_L3_IF_WORDS + 1);
	if (ret < 0)
		return ret;
	eg_l3_if = ret + PPE_L3_IF_FIXED;
	if (priv->eg_l3_if[eg_l3_if].refcount == 1) {
		ppe_tbl_write(priv, PPE_EG_L3_IF_TBL(eg_l3_if), words,
			      PPE_EG_L3_IF_WORDS);
		ppe_eg_l3_if_mtu_set(priv, eg_l3_if, eg_mtu);
	}

	memset(nh, 0, PPE_NEXTHOP_WORDS * sizeof(*nh));
	/* Type selects how the port field is read: as a physical port (1) or,
	 * left at 0, as a VSI whose FDB resolves the port. The egress port is
	 * known exactly here, so name it directly; left at 0 the port number
	 * would be read as a VSI.
	 */
	ppe_entry_set(nh, PPE_NEXTHOP_TYPE_OFF, PPE_NEXTHOP_TYPE_LEN,
		      PPE_NEXTHOP_TYPE_PORT);
	ppe_entry_set(nh, PPE_NEXTHOP_PORT_OFF, PPE_NEXTHOP_PORT_LEN, nh_port);
	ppe_entry_set(nh, PPE_NEXTHOP_POST_L3_IF_OFF,
		      PPE_NEXTHOP_POST_L3_IF_LEN, eg_l3_if);
	if (data->vlan_valid && push) {
		ppe_entry_set(nh, PPE_NEXTHOP_CTAG_FMT_OFF,
			      PPE_NEXTHOP_CTAG_FMT_LEN, 1);
		ppe_entry_set(nh, PPE_NEXTHOP_CVID_OFF,
			      PPE_NEXTHOP_CVID_LEN, data->vlan_id);
	}
	if (snat)
		ppe_entry_set(nh, PPE_NEXTHOP_PUB_IP_IDX_OFF,
			      PPE_NEXTHOP_PUB_IP_IDX_LEN, entry->pub_ip);
	ppe_entry_set(nh, PPE_NEXTHOP_MAC_OFF, PPE_NEXTHOP_MAC_LEN,
		      ether_addr_to_u64(data->eth.h_dest));
	if (dnat)
		ppe_entry_set(nh, PPE_NEXTHOP_DNAT_IP_OFF,
			      PPE_NEXTHOP_DNAT_IP_LEN, ntohl(data->v4_dst_new));

	return eg_l3_if;
}

/* Build the egress L3 interface, nexthop and public-address entries this rule
 * needs, and program any that were not already in use by another flow.
 */
static int ppe_flow_alloc_egress(struct qca_ppe_priv *priv,
				 struct ppe_flow_data *data, bool snat,
				 bool dnat, struct ppe_flow_entry *entry)
{
	u32 words[PPE_NEXTHOP_WORDS] = {};
	struct dsa_port *odp;
	int port, nh_port, ret;
	bool push;

	port = ppe_flow_port_by_ifindex(priv, dev_net(data->odev),
					data->odev->ifindex);
	if (port < 0 && ppe_cpu_xmit_ok(data)) {
		port = QCA_PPE_CPU_PORT;
		ppe_flow_xdev_set(priv, entry, data->odev->ifindex);
	}
	if (port < 0)
		return port;
	odp = dsa_to_port(&priv->ds, port);

	/* A flow handed to a shaper leaves the switch by the CPU port with its
	 * link headers still to be built by the host: an upload's PPPoE and
	 * VLAN by the uplink device, a download's LAN VLAN tag by
	 * ppe_flow_xmit(). An upload keeps the uplink below, which is what
	 * lets its reverse offload.
	 */
	nh_port = ppe_flow_shape(priv, data, entry, port);
	push = !(entry->xdev & (PPE_XDEV_UL | PPE_XDEV_DL));
	if ((entry->xdev & PPE_XDEV_UL) && ppe_flow_ul_push(priv)) {
		push = true;
		entry->xdev |= PPE_XDEV_PUSH;
	}

	entry->oport = nh_port;
	/* An untagged egress is credited to the port's PVID VLAN, the one an
	 * untagged frame on that port belongs to.
	 */
	entry->ovid = data->vlan_valid && !(entry->xdev & PPE_XDEV_UL) ?
		      data->vlan_id :
		      ppe_port_pvid(priv, nh_port);

	if (snat) {
		u32 pub = ntohl(data->v4_src_new);

		ret = ppe_res_get(priv->pub_ip, PPE_PUB_IP_ENTRIES, &pub, 1);
		if (ret < 0)
			goto err;
		entry->pub_ip = ret;
		if (priv->pub_ip[ret].refcount == 1)
			regmap_write(priv->regmap, PPE_PUB_IP_TBL(ret), pub);
	}

	ret = ppe_flow_egress_path(priv, data, entry, port, nh_port, push,
				   snat, dnat, words);
	if (ret < 0)
		goto err;
	entry->eg_l3_if = ret;

	ret = ppe_res_get(priv->nexthop, priv->data->num_nexthop_entries, words,
			  PPE_NEXTHOP_WORDS);
	if (ret < 0)
		goto err;
	entry->nexthop = ret;
	if (priv->nexthop[ret].refcount == 1)
		ppe_tbl_write(priv, PPE_IN_NEXTHOP_TBL(ret), words,
			      PPE_NEXTHOP_WORDS);

	/* The reverse of a flow that egresses PPPoE, or a VLAN of a port no
	 * bridge classifies, arrives the same way on this port; set the port up
	 * to route it so that direction offloads too.
	 */
	if (data->pppoe_valid ||
	    (data->vlan_valid && !priv->port_br_dev[port])) {
		ret = ppe_uplink_get(priv, port,
				     data->vlan_valid ? data->vlan_id : 0,
				     data->eth.h_source, odp->user->mtu);
		if (ret < 0)
			goto err;
		entry->uplink = ret;
	}

	if (data->pppoe_valid) {
		ret = ppe_pppoe_session_get(priv, entry->uplink,
					    data->pppoe_sid, data->eth.h_dest);
		if (ret < 0)
			goto err;
		entry->session = ret;
	}

	if (entry->uplink >= 0 && priv->uplink[entry->uplink].ref == 1)
		ppe_flow_purge_ingress(priv, &priv->uplink[entry->uplink]);

	return 0;

err:
	ppe_flow_free_egress(priv, entry);
	return ret;
}

/* The counters are cumulative and narrower than u64 - 32-bit packets, 40-bit
 * bytes - so the deltas are computed in the counters' own widths to survive
 * wraparound.
 */
static u32 ppe_flow_counter_delta(struct qca_ppe_priv *priv,
				  struct ppe_flow_entry *entry, u64 *bytes)
{
	u64 packets, total;
	u32 pkts;

	ppe_flow_counter_read(priv, entry->index, &packets, &total);
	pkts = (u32)(packets - entry->packets);
	*bytes = (total - entry->bytes) & PPE_FLOW_CNT_BYTES;
	entry->packets = packets;
	entry->bytes = total;

	return pkts;
}

static void ppe_flow_dev_add(struct net_device *dev, bool rx, u32 pkts,
			     u64 bytes)
{
	local_bh_disable();
	if (is_vlan_dev(dev)) {
		struct vlan_pcpu_stats *s;

		s = this_cpu_ptr(vlan_dev_priv(dev)->vlan_pcpu_stats);
		u64_stats_update_begin(&s->syncp);
		u64_stats_add(rx ? &s->rx_packets : &s->tx_packets, pkts);
		u64_stats_add(rx ? &s->rx_bytes : &s->tx_bytes, bytes);
		u64_stats_update_end(&s->syncp);
	} else if (netif_is_bridge_master(dev)) {
		struct pcpu_sw_netstats *s = this_cpu_ptr(dev->tstats);

		u64_stats_update_begin(&s->syncp);
		u64_stats_add(rx ? &s->rx_packets : &s->tx_packets, pkts);
		u64_stats_add(rx ? &s->rx_bytes : &s->tx_bytes, bytes);
		u64_stats_update_end(&s->syncp);
	}
	local_bh_enable();
}

static void ppe_flow_account_side(struct qca_ppe_priv *priv, int port,
				  u16 vid, bool rx, u32 pkts, u64 bytes)
{
	struct net_device *dev = priv->port_br_dev[port];

	if (dev)
		ppe_flow_dev_add(dev, rx, pkts, bytes);
	else
		dev = dsa_to_port(&priv->ds, port)->user;

	if (dev && vid) {
		dev = __vlan_find_dev_deep_rcu(dev, htons(ETH_P_8021Q), vid);
		if (dev)
			ppe_flow_dev_add(dev, rx, pkts, bytes);
	}
}

/* What the hardware forwarded never crossed the software interfaces on the
 * way: the bridge a port is in and the VLAN interface of the VLAN the frame
 * carries, received on the ingress side and sent on the egress side. Their
 * counters get the flow's deltas so they read as without offload. The port
 * itself is left alone; its MIB already counts the frames.
 *
 * A delta can be read only once, because the read moves the baseline, so the
 * flowtable is answered from what this banks rather than from the counter.
 *
 * The bridge pointer is written under the flow lock by the bridge join and
 * leave ops, and a VLAN interface is found under RCU rather than held.
 */
static void ppe_flow_account(struct qca_ppe_priv *priv,
			     struct ppe_flow_entry *entry, u32 pkts, u64 bytes)
{
	lockdep_assert_held(&priv->flow_lock);

	if (!pkts)
		return;

	entry->unread_packets += pkts;
	entry->unread_bytes += bytes;

	rcu_read_lock();
	ppe_flow_account_side(priv, entry->iport, entry->ivid, true, pkts,
			      bytes);
	ppe_flow_account_side(priv, entry->oport, entry->ovid, false, pkts,
			      bytes);
	rcu_read_unlock();
}

/* Both locks: the release below reaches the VLAN side, and a routing domain
 * going away destroys flows with that lock already held, so taking it here
 * would be the same task asking for it twice.
 */
static void ppe_flow_entry_destroy(struct qca_ppe_priv *priv,
				   struct ppe_flow_entry *entry)
{
	u64 bytes;
	int age;

	lockdep_assert_held(&priv->flow_lock);
	lockdep_assert_held(&priv->vlan_lock);

	/* Delete by index - the key does not have to be restaged. Only a read
	 * that says the slot belongs to another flow is a reason not to: the
	 * hardware removes an idle entry on its own and may have handed the
	 * slot on, but a read that failed leaves it unknown, and leaving a live
	 * entry pointing at side tables about to be reused is the worse half of
	 * that trade.
	 */
	ppe_vp_flow_del(priv, &entry->vpf);
	age = ppe_flow_entry_age(priv, entry);
	if (age >= 0) {
		u32 pkts = ppe_flow_counter_delta(priv, entry, &bytes);

		ppe_flow_account(priv, entry, pkts, bytes);
	}
	/* The delete stops new frames, and the frames already routed keep
	 * finding the entry until the clear; under flow_lock no other flow
	 * takes the index in between.
	 */
	if (age != -ENOENT)
		ppe_flow_entry_delete(priv, entry->index);
	ppe_flow_slot_clear(priv, entry, entry->index);
	ppe_host_ref_put(priv, entry->host_index);
	ppe_flow_free_egress(priv, entry);
	ppe_flow_free_ingress(priv, entry);
}

/* Encode the flow entry and its host half. The key is always the tuple as the
 * packet arrives: the destination address in the flow entry, the source address
 * in the host entry.
 */
static void ppe_flow_encode(struct ppe_flow_data *data, bool v6, bool snat,
			    bool dnat, u32 nexthop, u32 src_if, u32 *fw,
			    u32 *hw)
{
	u32 fwd;

	ppe_entry_set(fw, PPE_FLOW_E_VALID_OFF, PPE_FLOW_E_VALID_LEN, 1);

	/* The key is a bare 5-tuple otherwise, so the same addresses on two
	 * VLANs - or on two ports that route separately - would alias. The
	 * ingress L3 interface is the one ingress identifier the entry can
	 * hold; a packet that resolves another one misses to the CPU.
	 */
	ppe_entry_set(fw, PPE_FLOW_E_SRC_IF_VALID_OFF,
		      PPE_FLOW_E_SRC_IF_VALID_LEN, 1);
	ppe_entry_set(fw, PPE_FLOW_E_SRC_IF_OFF, PPE_FLOW_E_SRC_IF_LEN, src_if);
	ppe_entry_set(fw, PPE_FLOW_E_TYPE_OFF, PPE_FLOW_E_TYPE_LEN, v6);
	ppe_entry_set(fw, PPE_FLOW_E_PROTO_OFF, PPE_FLOW_E_PROTO_LEN,
		      ppe_flow_proto(data->l4proto));
	ppe_entry_set(fw, PPE_FLOW_E_AGE_OFF, PPE_FLOW_E_AGE_LEN,
		      PPE_FLOW_AGE_MAX);
	ppe_entry_set(fw, PPE_FLOW_E_PRI_PROFILE_OFF,
		      PPE_FLOW_E_PRI_PROFILE_LEN, data->priority);

	fwd = snat ? PPE_FLOW_FWD_SNAT : dnat ? PPE_FLOW_FWD_DNAT :
						PPE_FLOW_FWD_ROUTE;
	ppe_entry_set(fw, PPE_FLOW_E_FWD_TYPE_OFF, PPE_FLOW_E_FWD_TYPE_LEN, fwd);
	ppe_entry_set(fw, PPE_FLOW_E_NEXTHOP_OFF, PPE_FLOW_E_NEXTHOP_LEN,
		      nexthop);
	if (snat)
		ppe_entry_set(fw, PPE_FLOW_E_NEW_PORT_OFF,
			      PPE_FLOW_E_NEW_PORT_LEN, ntohs(data->sport_new));
	else if (dnat)
		ppe_entry_set(fw, PPE_FLOW_E_NEW_PORT_OFF,
			      PPE_FLOW_E_NEW_PORT_LEN, ntohs(data->dport_new));

	if (ppe_flow_proto(data->l4proto) == PPE_FLOW_PROTO_OTHER) {
		ppe_entry_set(fw, PPE_FLOW_E_IP_PROTO_OFF,
			      PPE_FLOW_E_IP_PROTO_LEN, data->l4proto);
	} else {
		ppe_entry_set(fw, PPE_FLOW_E_SPORT_OFF, PPE_FLOW_E_SPORT_LEN,
			      ntohs(data->sport));
		ppe_entry_set(fw, PPE_FLOW_E_DPORT_OFF, PPE_FLOW_E_DPORT_LEN,
			      ntohs(data->dport));
	}

	ppe_entry_set(hw, PPE_HOST_E_VALID_OFF, PPE_HOST_E_VALID_LEN, 1);

	if (v6) {
		ppe_entry_set_addr6(fw, PPE_FLOW_E_IPV6_OFF, &data->v6_dst);
		ppe_entry_set(hw, PPE_HOST_E_KEY_TYPE_OFF,
			      PPE_HOST_E_KEY_TYPE_LEN, PPE_HOST_KEY_IPV6);
		ppe_entry_set_addr6(hw, PPE_HOST_E_IPV6_OFF, &data->v6_src);
	} else {
		ppe_entry_set(fw, PPE_FLOW_E_IPV4_OFF, PPE_FLOW_E_IPV4_LEN,
			      ntohl(data->v4_dst));
		ppe_entry_set(hw, PPE_HOST_E_KEY_TYPE_OFF,
			      PPE_HOST_E_KEY_TYPE_LEN, PPE_HOST_KEY_IPV4);
		ppe_entry_set(hw, PPE_HOST_E_IPV4_OFF, PPE_HOST_E_IPV4_LEN,
			      ntohl(data->v4_src));
	}
}

static int ppe_flow_reject(struct qca_ppe_priv *priv, enum ppe_flow_reject why)
{
	priv->flow_reject[why]++;

	return -EOPNOTSUPP;
}

static int ppe_flow_offload_replace(struct ppe_flow_block *fb,
				    struct flow_cls_offload *f)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(f);
	struct qca_ppe_priv *priv = fb->priv;
	u32 fw[PPE_FLOW_ENTRY_WORDS_V6] = {};
	u32 hw[PPE_HOST_ENTRY_WORDS_V6] = {};
	struct ppe_flow_entry *entry;
	struct ppe_flow_data data = {};
	struct flow_action_entry *act;
	bool snat, dnat, v6, uplink_in = false;
	int i, ret, nfw, nhw, iport;
	u8 vp = 0;

	guard(mutex)(&priv->flow_lock);
	guard(mutex)(&priv->vlan_lock);

	/* A session that pppd attaches to a ppp device that is up already, as
	 * its demand option does, changes the path without a netdev event.
	 */
	if (priv->ul_shaper || priv->dl_shaper)
		ppe_flow_shaper_resolve(priv);

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC))
		return ppe_flow_reject(priv, PPE_REJECT_KEY);

	{
		struct flow_match_meta match;

		flow_rule_match_meta(rule, &match);
		/* The index is the flowtable's, in the flowtable's namespace,
		 * and the uplink device is one of the initial namespace. A
		 * flow that did not arrive on a switch port, Wi-Fi included,
		 * has no source port to match.
		 */
		iport = ppe_flow_port_by_ifindex(priv, fb->net,
						 match.key->ingress_ifindex);
		if (iport < 0 && net_eq(fb->net, &init_net) &&
		    ppe_flow_uplink_dev(priv, match.key->ingress_ifindex)) {
			iport = priv->ul_port;
			data.ivid = priv->ul_vid;
			uplink_in = true;
		}
		/* A bridge port outside the switch is classified into the
		 * bridge's VSI by its virtual port, as the switch's own are.
		 * Virtual ports are devices of the initial namespace.
		 */
		if (iport < 0 && net_eq(fb->net, &init_net)) {
			int vport;

			if (!ppe_vp_ingress(priv, match.key->ingress_ifindex,
					    &vport, &vp))
				iport = vport;
		}
		if (iport < 0)
			return ppe_flow_reject(priv, PPE_REJECT_INGRESS_PORT);
	}

	/* A virtual port has the bridge's VSI and no VLAN classification, so a
	 * flow from one is only that of a bridge that does not filter, with no
	 * tag in its key.
	 */
	if (vp && (priv->vlan_filtering & BIT(iport) ||
		   flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN)))
		return ppe_flow_reject(priv, PPE_REJECT_INGRESS_VLAN);

	/* An ingress tag is matched by the VSI it is classified into - the
	 * uplink's tag on a PPPoE port, a bridge VLAN the port is a member
	 * of - never by the tag itself, which the hardware key cannot hold.
	 * A tag this driver has no classification for, and a second tag,
	 * stay in software.
	 */
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CVLAN))
		return ppe_flow_reject(priv, PPE_REJECT_INGRESS_VLAN);
	if (!uplink_in && flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN)) {
		struct flow_match_vlan match;

		flow_rule_match_vlan(rule, &match);
		if (match.key->vlan_tpid != htons(ETH_P_8021Q))
			return ppe_flow_reject(priv, PPE_REJECT_INGRESS_VLAN);
		data.ivid = match.key->vlan_id;
	}

	/* A replace for a cookie already held is the kernel refreshing a flow
	 * whose packets it saw in the software path. If the hardware entry is
	 * intact and its port still classifies into the VSI it is keyed on, the
	 * refresh is a no-op. Otherwise the hardware has lost it or no longer
	 * matches it - a bridge join or a PVID change moves the port - and this
	 * is the moment to reinstall, or the flow would stay in software until
	 * the entry ages out.
	 */
	entry = rhashtable_lookup_fast(&priv->flow_table, &f->cookie,
				       ppe_flow_ht_params);
	if (entry) {
		if (entry->src_if == ppe_flow_src_if(priv, iport, data.ivid) &&
		    entry->vpf.key.vp == vp &&
		    !ppe_flow_entry_host_qdisc(priv, entry) &&
		    ppe_flow_entry_age(priv, entry) >= 0)
			return 0;

		priv->flow_reinstalled++;
		ppe_flow_free(priv, entry);
	}

	if (!vp && ppe_port_host_qdisc(priv, iport))
		return ppe_flow_reject(priv, PPE_REJECT_HOST_QDISC);

	{
		struct flow_match_control match;

		flow_rule_match_control(rule, &match);
		if (flow_rule_has_control_flags(match.mask->flags,
						f->common.extack))
			return ppe_flow_reject(priv, PPE_REJECT_KEY);
		data.addr_type = match.key->addr_type;
	}

	{
		struct flow_match_basic match;

		flow_rule_match_basic(rule, &match);
		data.l4proto = match.key->ip_proto;
	}

	if (ppe_flow_proto(data.l4proto) < 0 ||
	    (vp && data.l4proto != IPPROTO_TCP && data.l4proto != IPPROTO_UDP))
		return ppe_flow_reject(priv, PPE_REJECT_PROTO);

	/* The entry matches any flags; a flag the rule excludes is only
	 * honoured if its exception takes it to the CPU.
	 */
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_TCP)) {
		struct flow_match_tcp match;

		flow_rule_match_tcp(rule, &match);
		if (match.key->flags & match.mask->flags ||
		    match.mask->flags & ~htons(PPE_FLOW_TCP_TRAP))
			return ppe_flow_reject(priv, PPE_REJECT_KEY);
	}

	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_MANGLE:
			if (act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_ETH)
				ret = ppe_flow_mangle_eth(act, &data.eth);
			else
				ret = 0;
			if (ret)
				return ppe_flow_reject(priv, PPE_REJECT_ACTION);
			break;
		case FLOW_ACTION_REDIRECT:
			data.odev = act->dev;
			break;
		case FLOW_ACTION_CSUM:
			break;
		case FLOW_ACTION_VLAN_PUSH:
			if (data.vlan_valid ||
			    act->vlan.proto != htons(ETH_P_8021Q))
				return ppe_flow_reject(priv, PPE_REJECT_ACTION);
			data.vlan_id = act->vlan.vid;
			data.vlan_valid = true;
			break;
		case FLOW_ACTION_VLAN_POP:
			/* Routed egress rebuilds the L2 header from the
			 * nexthop, which sheds the ingress encapsulation on
			 * its own.
			 */
			break;
		case FLOW_ACTION_PRIORITY:
			/* A priority the profiles cannot hold, such as the
			 * 802.1d tags of 256 and up that Wi-Fi stamps take,
			 * leaves the flow to DSCP: refusing it would send the
			 * whole flow to the CPU for the sake of its queue.
			 */
			if (act->priority <= PPE_QOS_MAX_PRI)
				data.priority = act->priority;
			break;
		case FLOW_ACTION_PPPOE_PUSH:
			if (data.pppoe_valid)
				return ppe_flow_reject(priv, PPE_REJECT_ACTION);
			data.pppoe_sid = act->pppoe.sid;
			data.pppoe_valid = true;
			break;
		default:
			return ppe_flow_reject(priv, PPE_REJECT_ACTION);
		}
	}

	/* Only a device that is not a switch port: a plain port uplink keeps
	 * its VLAN devices, such as IPTV's, on the port's own path.
	 */
	if (data.odev && net_eq(dev_net(data.odev), &init_net) &&
	    ppe_flow_port_by_ifindex(priv, &init_net, data.odev->ifindex) < 0 &&
	    ppe_flow_uplink_dev(priv, data.odev->ifindex)) {
		struct dsa_port *dp = dsa_to_port(&priv->ds, priv->ul_port);

		if (data.vlan_valid || data.pppoe_valid || !dp->user)
			return ppe_flow_reject(priv, PPE_REJECT_ACTION);

		data.odev = dp->user;
		data.vlan_id = priv->ul_vid;
		data.vlan_valid = !!priv->ul_vid;
		data.pppoe_sid = priv->ul_sid;
		data.pppoe_valid = !!priv->ul_sid;
		/* The L3 device of a PPPoE uplink has no link addresses: the
		 * frame goes to the session's peer from the port's own.
		 */
		if (data.pppoe_valid) {
			u64_to_ether_addr(priv->ul_h_dest, data.eth.h_dest);
			u64_to_ether_addr(priv->ul_h_source, data.eth.h_source);
		}
	}

	if (!data.odev || !is_valid_ether_addr(data.eth.h_source) ||
	    !is_valid_ether_addr(data.eth.h_dest))
		return ppe_flow_reject(priv, PPE_REJECT_L2);

	i = ppe_flow_port_by_ifindex(priv, dev_net(data.odev),
				     data.odev->ifindex);
	if (i >= 0 && ppe_port_host_qdisc(priv, i))
		return ppe_flow_reject(priv, PPE_REJECT_HOST_QDISC);

	switch (data.addr_type) {
	case FLOW_DISSECTOR_KEY_IPV4_ADDRS: {
		struct flow_match_ipv4_addrs match;

		flow_rule_match_ipv4_addrs(rule, &match);
		data.v4_src = match.key->src;
		data.v4_dst = match.key->dst;
		v6 = false;
		break;
	}
	case FLOW_DISSECTOR_KEY_IPV6_ADDRS: {
		struct flow_match_ipv6_addrs match;

		flow_rule_match_ipv6_addrs(rule, &match);
		data.v6_src = match.key->src;
		data.v6_dst = match.key->dst;
		v6 = true;
		break;
	}
	default:
		return ppe_flow_reject(priv, PPE_REJECT_KEY);
	}

	if (ppe_flow_proto(data.l4proto) != PPE_FLOW_PROTO_OTHER) {
		struct flow_match_ports match;

		if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS))
			return ppe_flow_reject(priv, PPE_REJECT_KEY);

		flow_rule_match_ports(rule, &match);
		data.sport = match.key->src;
		data.dport = match.key->dst;
	}

	data.v4_src_new = data.v4_src;
	data.v4_dst_new = data.v4_dst;
	data.sport_new = data.sport;
	data.dport_new = data.dport;

	flow_action_for_each(i, act, &rule->action) {
		if (act->id != FLOW_ACTION_MANGLE)
			continue;

		switch (act->mangle.htype) {
		case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
			ret = ppe_flow_mangle_ipv4(act, &data);
			break;
		case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
		case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
			ret = ppe_flow_mangle_ports(act, &data);
			break;
		case FLOW_ACT_MANGLE_HDR_TYPE_IP6:
			/* The IPv6 flow entry has no L4 port rewrite fields and
			 * the nexthop's NAT address is 32 bits wide, so IPv6
			 * address translation cannot be expressed at all.
			 */
			return ppe_flow_reject(priv, PPE_REJECT_NAT_IPV6);
		default:
			ret = 0;
			break;
		}
		if (ret)
			return ppe_flow_reject(priv, PPE_REJECT_ACTION);
	}

	snat = data.v4_src_new != data.v4_src || data.sport_new != data.sport;
	dnat = data.v4_dst_new != data.v4_dst || data.dport_new != data.dport;

	/* SNAT and DNAT share the same bits of the flow entry, so a rule that
	 * needs both - a hairpinned connection - has no hardware expression.
	 */
	if (snat && dnat)
		return ppe_flow_reject(priv, PPE_REJECT_NAT_BOTH);

	if (v6 && (snat || dnat))
		return ppe_flow_reject(priv, PPE_REJECT_NAT_IPV6);

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return -ENOMEM;

	entry->cookie = f->cookie;
	entry->block = fb->block;
	entry->nexthop = -1;
	entry->eg_l3_if = -1;
	entry->pub_ip = -1;
	entry->my_mac = -1;
	entry->l3_if = -1;
	entry->uplink = -1;
	entry->in_uplink = -1;
	entry->session = -1;
	entry->iport = iport;
	entry->proto = data.l4proto;
	entry->port[0] = data.sport_new;
	entry->port[1] = data.dport_new;
	entry->v6 = v6;
	if (v6) {
		entry->addr.v6[0] = data.v6_src;
		entry->addr.v6[1] = data.v6_dst;
	} else {
		entry->addr.v4[0] = data.v4_src_new;
		entry->addr.v4[1] = data.v4_dst_new;
	}

	ret = ppe_flow_alloc_ingress(priv, iport, data.ivid, entry);
	if (ret) {
		priv->flow_reject[ret == -EOPNOTSUPP ? PPE_REJECT_INGRESS_VLAN :
				  PPE_REJECT_RESOURCE]++;
		goto err_free;
	}

	/* ppe_flow_shape() tells a virtual port's flow by it. */
	entry->vpf.key.vp = vp;
	ret = ppe_flow_alloc_egress(priv, &data, snat, dnat, entry);
	if (ret) {
		priv->flow_reject[ret == -ENOSPC ? PPE_REJECT_RESOURCE :
				  PPE_REJECT_EGRESS_PORT]++;
		goto err_ingress;
	}

	/* A flow that would leave through the CPU for a device outside the
	 * switch gains nothing from a trip through the PPE: the frame comes
	 * back to be queued on the host's interface, as it was received.
	 */
	if (vp && entry->xdev && !(entry->xdev & PPE_XDEV_UL)) {
		priv->flow_reject[PPE_REJECT_VP_EGRESS]++;
		ret = -EOPNOTSUPP;
		goto err_egress;
	}

	/* The tuple as the frame arrives, which the egress half of the flow
	 * has already rewritten in the entry.
	 */
	if (vp) {
		struct ppe_vp_key *key = &entry->vpf.key;

		entry->vpf.shaped = !!(entry->xdev & PPE_XDEV_VPQ);
		key->proto = data.l4proto;
		key->v6 = v6;
		key->port[0] = data.sport;
		key->port[1] = data.dport;
		if (v6) {
			key->addr.v6[0] = data.v6_src;
			key->addr.v6[1] = data.v6_dst;
		} else {
			key->addr.v4[0] = data.v4_src;
			key->addr.v4[1] = data.v4_dst;
		}
	}

	ppe_flow_encode(&data, v6, snat, dnat, entry->nexthop, entry->src_if,
			fw, hw);

	nfw = v6 ? PPE_FLOW_ENTRY_WORDS_V6 : PPE_FLOW_ENTRY_WORDS_V4;
	nhw = v6 ? PPE_HOST_ENTRY_WORDS_V6 : PPE_HOST_ENTRY_WORDS_V4;

	ret = ppe_flow_op(priv, PPE_TBL_OP_ADD, fw, nfw, hw, nhw, &entry->index,
			  &entry->host_index);
	if (ret) {
		priv->flow_reject[PPE_REJECT_HW_OP]++;
		goto err_egress;
	}

	ppe_host_ref_get(priv, entry->host_index);
	if (entry->xdev & PPE_XDEV_UL)
		entry->ct = ppe_flow_ct_get(f->cookie);
	if (entry->xdev && priv->ct_dscp)
		entry->dscp = ppe_flow_ct_dscp(f->cookie);
	if (entry->xdev)
		ppe_flow_slot_set(priv, entry, entry->index);

	/* The hardware writes the host index it resolved into the entry and
	 * counts the age down from there, so the stored image carries the one
	 * and drops the other for readbacks to compare equal.
	 */
	memcpy(entry->words, fw, nfw * sizeof(*fw));
	entry->nwords = nfw;
	memcpy(entry->hwords, hw, nhw * sizeof(*hw));
	entry->nhwords = nhw;
	entry->profile = data.priority;
	entry->words[0] = (fw[0] | entry->host_index << PPE_FLOW_E_HOST_IDX_OFF) &
			  ~PPE_FLOW_E_AGE_MASK;

	/* The counter survives the entry that filled it, so a recycled slot has
	 * to start from zero rather than from the previous flow's total.
	 */
	ppe_flow_counter_clear(priv, entry->index);
	entry->last_used = jiffies;

	ret = rhashtable_insert_fast(&priv->flow_table, &entry->node,
				     ppe_flow_ht_params);
	if (ret)
		goto err_hw;

	list_add_tail(&entry->list, &priv->flow_list);
	priv->flow_offloaded++;
	ppe_vp_flow_add(priv, &entry->vpf);

	return 0;

err_hw:
	ppe_flow_entry_delete(priv, entry->index);
	ppe_flow_slot_clear(priv, entry, entry->index);
	ppe_host_ref_put(priv, entry->host_index);
err_egress:
	ppe_flow_free_egress(priv, entry);
err_ingress:
	ppe_flow_free_ingress(priv, entry);
err_free:
	call_rcu(&entry->rcu, ppe_flow_entry_free_rcu);

	return ret;
}

static int ppe_flow_offload_destroy(struct qca_ppe_priv *priv,
				    struct flow_cls_offload *f)
{
	struct ppe_flow_entry *entry;

	guard(mutex)(&priv->flow_lock);
	guard(mutex)(&priv->vlan_lock);

	entry = rhashtable_lookup_fast(&priv->flow_table, &f->cookie,
				       ppe_flow_ht_params);
	if (!entry) {
		priv->flow_destroy_miss++;
		return -ENOENT;
	}

	ppe_flow_free(priv, entry);

	return 0;
}

static int ppe_flow_offload_stats(struct qca_ppe_priv *priv,
				  struct flow_cls_offload *f)
{
	struct ppe_flow_entry *entry;
	int age;

	guard(mutex)(&priv->flow_lock);

	entry = rhashtable_lookup_fast(&priv->flow_table, &f->cookie,
				       ppe_flow_ht_params);
	if (!entry)
		return -ENOENT;

	/* The hit counter does not advance for every forwarding type, but any
	 * hit rewinds the entry's age to its maximum while the hardware
	 * decrements it once per aging period - so an entry still at maximum
	 * age was used within the last period, which is all the flowtable's
	 * idle detection needs. The comparison excludes an entry whose slot
	 * the hardware has aged out and handed to another flow.
	 */
	age = ppe_flow_entry_age(priv, entry);
	if (age >= 0) {
		u64 bytes;
		u32 pkts = ppe_flow_counter_delta(priv, entry, &bytes);

		/* What the sparse work has not yet read, so that the answer
		 * is as current as the counter.
		 */
		ppe_flow_account(priv, entry, pkts, bytes);
		if (entry->unread_packets || age == PPE_FLOW_AGE_MAX)
			entry->last_used = jiffies;
	}

	flow_stats_update(&f->stats, entry->unread_bytes, entry->unread_packets,
			  0, entry->last_used, FLOW_ACTION_HW_STATS_DELAYED);
	entry->unread_packets = 0;
	entry->unread_bytes = 0;

	return 0;
}

/* Guards the blocks, their priv and ft_stopped. Taken before flow_lock. */
static DEFINE_MUTEX(ppe_block_lock);
static LIST_HEAD(ppe_block_list);

static int ppe_flow_block_cb(enum tc_setup_type type, void *type_data,
			     void *cb_priv)
{
	struct flow_cls_offload *cls = type_data;
	struct ppe_flow_block *fb = cb_priv;
	struct qca_ppe_priv *priv;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	guard(mutex)(&ppe_block_lock);

	priv = fb->priv;
	if (!priv)
		return -EOPNOTSUPP;

	switch (cls->command) {
	case FLOW_CLS_REPLACE:
		return ppe_flow_offload_replace(fb, cls);
	case FLOW_CLS_DESTROY:
		return ppe_flow_offload_destroy(priv, cls);
	case FLOW_CLS_STATS:
		return ppe_flow_offload_stats(priv, cls);
	default:
		return -EOPNOTSUPP;
	}
}

static void ppe_flow_block_flush(struct qca_ppe_priv *priv,
				 struct flow_block *block)
{
	struct ppe_flow_entry *entry, *tmp;

	guard(mutex)(&priv->flow_lock);
	guard(mutex)(&priv->vlan_lock);

	list_for_each_entry_safe(entry, tmp, &priv->flow_list, list)
		if (entry->block == block)
			ppe_flow_free(priv, entry);
}

static void ppe_flow_block_release(void *cb_priv)
{
	struct ppe_flow_block *fb = cb_priv;

	scoped_guard(mutex, &ppe_block_lock) {
		list_del(&fb->list);
		if (fb->priv)
			ppe_flow_block_flush(fb->priv, fb->block);
	}

	kfree(fb);
}

/* Every user port of the switch binds the same flowtable block, so it is shared
 * and reference counted rather than refused as busy. It is identified by the
 * device, which stays the same over an unbind of the driver.
 */
int ppe_setup_ft_block(struct qca_ppe_priv *priv,
		       struct flow_block_offload *f)
{
	struct device *dev = priv->ds.dev;
	struct flow_block_cb *block_cb;
	struct ppe_flow_block *fb;

	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	guard(mutex)(&ppe_block_lock);

	block_cb = flow_block_cb_lookup(f->block, ppe_flow_block_cb, dev);

	switch (f->command) {
	case FLOW_BLOCK_BIND:
		if (priv->ft_stopped)
			return -EOPNOTSUPP;

		if (block_cb) {
			fb = block_cb->cb_priv;
			fb->priv = priv;
			flow_block_cb_incref(block_cb);
			return 0;
		}

		fb = kzalloc(sizeof(*fb), GFP_KERNEL);
		if (!fb)
			return -ENOMEM;
		fb->priv = priv;
		fb->block = f->block;
		fb->net = f->net;

		block_cb = flow_block_cb_alloc(ppe_flow_block_cb, dev, fb,
					       ppe_flow_block_release);
		if (IS_ERR(block_cb)) {
			kfree(fb);
			return PTR_ERR(block_cb);
		}

		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, f);
		list_add_tail(&fb->list, &ppe_block_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		if (!block_cb)
			return -ENOENT;

		if (!flow_block_cb_decref(block_cb))
			flow_block_cb_remove(block_cb, f);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/* No flowtable reaches the switch once this returns, and no flow is left. Needs
 * the switch's ports, which freeing a flow looks up to count its last packets.
 */
void ppe_flow_offload_stop(struct qca_ppe_priv *priv)
{
	struct ppe_flow_entry *entry, *tmp;
	struct ppe_flow_block *fb;

	guard(mutex)(&ppe_block_lock);

	priv->ft_stopped = true;
	list_for_each_entry(fb, &ppe_block_list, list)
		if (fb->priv == priv)
			fb->priv = NULL;

	guard(mutex)(&priv->flow_lock);
	guard(mutex)(&priv->vlan_lock);

	list_for_each_entry_safe(entry, tmp, &priv->flow_list, list)
		ppe_flow_free(priv, entry);
}

/* A shared queue gives a sparse flow the loss rate the bulk imposes on it,
 * and a flow that sends a few packets a second recovers a lost one by a
 * retransmission timer, not by the next packet: a speed test's latency
 * probe stalls for hundreds of milliseconds while the download it measures
 * is unharmed. The hardware has no queue per flow, but a flow entry names a
 * priority profile the classifier ranks above every other source, so a flow
 * the counters show to be sparse is moved to the list the scheduler serves
 * ahead of the band, inside the band's shaper, and back the moment it is
 * not. A flow is sparse after ten periods under the packet count, one
 * second, which a TCP flow that is ramping never spends; a promoted flow
 * that bursts is demoted at the end of the period it burst in.
 */
#define PPE_SPARSE_PERIOD_MS	100
#define PPE_SPARSE_PKTS		8
#define PPE_SPARSE_QUIET	10

/* A flow that is not ranked in a shaped queue has nothing to be promoted to,
 * so its counter is read once in this many periods, each flow in the period
 * its slot number falls in, rather than in every one. What it moved is
 * banked a little later and the deltas stay exact; the flowtable's stats
 * request and the removal of the flow read the counter themselves.
 */
#define PPE_SPARSE_SLICES	10

static bool ppe_sparse_flows = true;
module_param_named(sparse_flows, ppe_sparse_flows, bool, 0644);
MODULE_PARM_DESC(sparse_flows,
		 "Serve flows of under 80 packets a second ahead of a shaped port's bulk queue");

/* The entry is replaced rather than rewritten in place: an IPv6 entry's
 * words are spread over two slots in a layout only the op engine holds. The
 * host entry is the same one, found again by its key; the counter starts
 * over with the new slot, and so does everything derived from it.
 */
static int ppe_flow_profile_set(struct qca_ppe_priv *priv,
				struct ppe_flow_entry *entry, u8 profile)
{
	u32 w[PPE_FLOW_ENTRY_WORDS_V6];
	u32 index, host_index, pkts;
	u64 bytes;
	int ret;

	lockdep_assert_held(&priv->flow_lock);

	/* The hardware ages an idle entry out and hands its slot on, and a
	 * flow under the count is the likeliest to have been; a delete by
	 * index would then take the sibling's entry.
	 */
	ret = ppe_flow_entry_age(priv, entry);
	if (ret < 0)
		return ret;

	pkts = ppe_flow_counter_delta(priv, entry, &bytes);
	ppe_flow_account(priv, entry, pkts, bytes);

	/* The stored image carries the host index and no age; an add is
	 * staged the way the encoder stages it, at full age and with no host
	 * index, for the hardware to write the one it resolves.
	 */
	memcpy(w, entry->words, entry->nwords * sizeof(*w));
	w[0] = (w[0] & ~PPE_FLOW_E_HOST_IDX_MASK) |
	       FIELD_PREP(PPE_FLOW_E_AGE_MASK, PPE_FLOW_AGE_MAX);
	ppe_entry_clear(w, PPE_FLOW_E_PRI_PROFILE_OFF,
			PPE_FLOW_E_PRI_PROFILE_LEN);
	ppe_entry_set(w, PPE_FLOW_E_PRI_PROFILE_OFF, PPE_FLOW_E_PRI_PROFILE_LEN,
		      profile);

	ret = ppe_flow_entry_delete(priv, entry->index);
	if (ret)
		return ret;
	ppe_flow_slot_clear(priv, entry, entry->index);

	ret = ppe_flow_op(priv, PPE_TBL_OP_ADD, w, entry->nwords,
			  entry->hwords, entry->nhwords, &index, &host_index);
	if (ret)
		return ret;
	/* The re-added entry may sit in another slot, and its frames name it. */
	if (entry->xdev)
		ppe_flow_slot_set(priv, entry, index);

	if (host_index != entry->host_index) {
		ppe_host_ref_get(priv, host_index);
		ppe_host_ref_put(priv, entry->host_index);
		entry->host_index = host_index;
	}
	memcpy(entry->words, w, entry->nwords * sizeof(*w));
	entry->words[0] = (w[0] | host_index << PPE_FLOW_E_HOST_IDX_OFF) &
			  ~PPE_FLOW_E_AGE_MASK;
	entry->index = index;
	ppe_flow_counter_clear(priv, index);
	entry->packets = 0;
	entry->bytes = 0;

	return 0;
}

static void ppe_sparse_work(struct work_struct *work)
{
	struct qca_ppe_priv *priv = container_of(work, struct qca_ppe_priv,
						 sparse_work.work);
	struct ppe_flow_entry *entry;
	u32 pkts, delta, tick;
	bool shaped;

	mutex_lock(&priv->flow_lock);
	tick = priv->sparse_tick++;
	list_for_each_entry(entry, &priv->flow_list, list) {
		u64 bytes;

		/* The list is a queue of a shaped user port, so only a flow
		 * that leaves by one has a use for it. Anywhere else the profile
		 * buys nothing and costs the flow the DSCP its ACL rule writes,
		 * which the switch stops applying once the flow's profile
		 * outranks the ACL.
		 */
		shaped = entry->oport != QCA_PPE_CPU_PORT &&
			 ppe_port_shaped(priv, entry->oport);

		/* A promoted flow is looked at every period, so that it is
		 * demoted at the end of the one it burst in.
		 */
		if ((!shaped || !ppe_sparse_flows) && !entry->sparse &&
		    (entry->index + tick) % PPE_SPARSE_SLICES)
			continue;

		regmap_read(priv->regmap, PPE_IN_FLOW_CNT_TBL(entry->index),
			    &pkts);
		delta = pkts - (u32)entry->packets;

		/* The age read costs the entry's words and only a flow that
		 * moved has anything to attribute, so it is taken on the
		 * delta rather than every period.
		 */
		if (delta && ppe_flow_entry_age(priv, entry) >= 0) {
			u32 acct = ppe_flow_counter_delta(priv, entry, &bytes);

			ppe_flow_account(priv, entry, acct, bytes);
		}

		if (delta > PPE_SPARSE_PKTS || !ppe_sparse_flows || !shaped) {
			entry->quiet = 0;
			if (entry->sparse &&
			    !ppe_flow_profile_set(priv, entry, entry->profile)) {
				entry->sparse = false;
				priv->flow_sparse_demoted++;
			}
			continue;
		}

		if (entry->sparse)
			continue;
		if (entry->quiet < PPE_SPARSE_QUIET) {
			entry->quiet++;
			continue;
		}
		if (!ppe_flow_profile_set(priv, entry, PPE_QOS_SPARSE_PRI)) {
			entry->sparse = true;
			priv->flow_sparse_promoted++;
		}
	}
	mutex_unlock(&priv->flow_lock);

	schedule_delayed_work(&priv->sparse_work,
			      msecs_to_jiffies(PPE_SPARSE_PERIOD_MS));
}

static void ppe_shaper_md_free(struct qca_ppe_priv *priv)
{
	int i;

	/* A frame still queued holds its own reference. */
	for (i = 0; i < PPE_NUM_PORTS; i++) {
		if (priv->shaper_md[i])
			dst_release(&priv->shaper_md[i]->dst);
		priv->shaper_md[i] = NULL;
	}
}

static int ppe_shaper_md_alloc(struct qca_ppe_priv *priv)
{
	int i;

	for (i = 0; i < PPE_NUM_PORTS; i++) {
		struct metadata_dst *md;

		md = metadata_dst_alloc(0, METADATA_HW_PORT_MUX, GFP_KERNEL);
		if (!md) {
			ppe_shaper_md_free(priv);
			return -ENOMEM;
		}
		md->u.port_info.port_id = i;
		priv->shaper_md[i] = md;
	}

	return 0;
}

int ppe_flow_offload_init(struct qca_ppe_priv *priv)
{
	struct device *dev = priv->ds.dev;
	int ret;

	priv->eg_l3_if = devm_kcalloc(dev, PPE_EG_L3_IF_ENTRIES,
				      sizeof(*priv->eg_l3_if), GFP_KERNEL);
	priv->pub_ip = devm_kcalloc(dev, PPE_PUB_IP_ENTRIES,
				    sizeof(*priv->pub_ip), GFP_KERNEL);
	priv->nexthop = devm_kcalloc(dev, priv->data->num_nexthop_entries,
				     sizeof(*priv->nexthop), GFP_KERNEL);
	priv->host_ref = devm_kcalloc(dev, priv->data->num_host_entries,
				      sizeof(*priv->host_ref), GFP_KERNEL);
	priv->my_mac = devm_kcalloc(dev, PPE_MY_MAC_ENTRIES,
				    sizeof(*priv->my_mac), GFP_KERNEL);
	priv->flow_slot = devm_kcalloc(dev, priv->data->num_flow_entries,
				       sizeof(*priv->flow_slot), GFP_KERNEL);
	priv->ul_port = PPE_UL_UNKNOWN;
	seqlock_init(&priv->ul_seq);
	if (!priv->eg_l3_if || !priv->pub_ip || !priv->nexthop ||
	    !priv->host_ref || !priv->my_mac || !priv->flow_slot)
		return -ENOMEM;

	INIT_LIST_HEAD(&priv->flow_list);

	ret = ppe_shaper_md_alloc(priv);
	if (ret)
		return ret;

	ret = rhashtable_init(&priv->flow_table, &ppe_flow_ht_params);
	if (ret) {
		ppe_shaper_md_free(priv);
		return ret;
	}

	priv->netdev_nb.notifier_call = ppe_flow_netdev_event;
	ret = register_netdevice_notifier(&priv->netdev_nb);
	if (ret) {
		rhashtable_destroy(&priv->flow_table);
		ppe_shaper_md_free(priv);
		return ret;
	}

	INIT_DELAYED_WORK(&priv->sparse_work, ppe_sparse_work);
	schedule_delayed_work(&priv->sparse_work,
			      msecs_to_jiffies(PPE_SPARSE_PERIOD_MS));

	return 0;
}

void ppe_flow_offload_exit(struct qca_ppe_priv *priv)
{
	int i;

	unregister_netdevice_notifier(&priv->netdev_nb);
	cancel_delayed_work_sync(&priv->sparse_work);
	/* The entries' callbacks are code of this module. */
	rcu_barrier();

	rhashtable_destroy(&priv->flow_table);

	for (i = 0; i < ARRAY_SIZE(priv->shaper_dev); i++) {
		struct net_device *dev = priv->shaper_dev[i];

		/* the conduit's completion looks it up (ppe_shaper_tx_wake()) */
		WRITE_ONCE(priv->shaper_dev[i], NULL);
		if (dev)
			unregister_netdev(dev);
	}

	ppe_shaper_md_free(priv);
}
