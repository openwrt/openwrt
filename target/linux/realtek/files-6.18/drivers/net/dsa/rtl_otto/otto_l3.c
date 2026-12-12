// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Gennaro Cimmino <gcimmino@rayonra.net>
 * Assisted-by: Claude:claude-opus-5, Claude:claude-opus-5-5
 */

/*
 * Layer 3 unicast routing offload for the Realtek Otto switches
 *
 * The driver follows the kernel's routes through the FIB notifier and its
 * neighbours through the netevent notifier, and mirrors the routes whose
 * gateway sits behind a switch port into the switch, which then routes their
 * packets without the CPU. Only the local and main tables are taken.
 *
 * Hardware logic. The families route in one of two ways (use_l3_tables in
 * struct otto_l3_config):
 * - RTL930x matches the destination in its own tables: a host table of single
 *   addresses and a prefix table, which answers with the lowest matching row
 *   rather than the longest prefix. A packet whose destination MAC hits a
 *   router MAC entry is routed. The entry it matches either traps it to the
 *   CPU or points at a next hop entry, which names the gateway's entry in the
 *   L2 table, for its MAC and port, and an egress interface with the VLAN,
 *   source MAC and MTU to route with.
 * - RTL838x and RTL839x hold no destination in their route table, only the
 *   gateway's MAC. A PIE rule matches the destination prefix and points at
 *   the gateway's L2 entry, or redirects to the CPU port. Of the rules that
 *   match, the one at the lowest index acts.
 *
 * Driver logic on RTL930x. IPv4 /32 routes go to the host table, all others,
 * IPv6 /128 included, to the prefix table. A route takes its entry as soon as
 * it is added, trapping to the CPU, and forwards once the gateway's neighbour
 * is resolved and its MAC is learnt on a port. It traps again when the
 * neighbour goes away. A destination the switch must not forward itself - an
 * address of the box, an on-link prefix, a route the hardware cannot carry -
 * gets a trapping entry too, so that no shorter prefix in hardware forwards
 * it. The prefix rows of each family form one block, longest prefix first,
 * and a catch-all row below each block hands lookup misses to the CPU, which
 * the hardware would otherwise drop. Policy rules under which the kernel's
 * lookup for a forwarded packet is not local, then main, turn the forwarding
 * entries of that family into traps until those rules are gone. An event the
 * driver could not take, for want of memory, has the routes flushed and the
 * FIB replayed.
 *
 * Driver logic on RTL839x. The PIE rules L3 keeps for itself are the prefix
 * rows, and every route takes one, in the same order and with the same traps.
 * A route forwards once the gateway's neighbour is resolved and the switch
 * holds an L2 entry for its MAC. A trapping rule only takes frames addressed
 * to one of the switch's MACs, so a frame for another station goes its way. A
 * destination no rule matches needs no catch-all: its frames are addressed to
 * the switch, which traps them. The switch's MACs (ROUTING_SA_CTRL) are both
 * the source MACs a routed frame leaves with and the MACs whose frames are
 * routed: entry 0 is the switch's own, and a device with a MAC of its own
 * takes another for as long as a route out of it holds one, its on-link
 * prefix included.
 *
 * State per family:
 * - RTL930x: IPv4 and IPv6 unicast routes through a gateway are forwarded.
 *   The prefix table has 512 rows shared by both families; an IPv6 entry
 *   takes three, and at most two start in every eight rows. The driver takes
 *   up to 1536 host routes. Trapped to the CPU: addresses of the box, on-link
 *   prefixes, blackhole, unreachable and prohibit routes, routes through a
 *   device outside the switch, a nexthop object or a lightweight tunnel,
 *   multipath routes, IPv4 routes for one DSCP value and, for IPv6,
 *   source-specific and RA-learnt routes.
 *   Default routes have no entry, so their packets reach the CPU through the
 *   catch-all rows. Multicast routing is not offloaded, and all egress
 *   interfaces share one 1536 byte MTU. The programmed state is shown in
 *   debugfs, under realtek_otto_l3.
 * - RTL839x: IPv4 and IPv6 unicast routes through a gateway are forwarded,
 *   through the last 512 ingress PIE rules, after the ingress ACL ones, with
 *   the MAC of the device they go out of. IPv4 rules run up from the second
 *   rule, IPv6 ones down from the last. Up to 15 MACs besides the switch's
 *   own are taken; a route out of a device whose MAC finds no entry traps. A
 *   route counts its packets from when its gateway resolves, while a counter
 *   is free. Trapped to the CPU: the same routes as on RTL930x. An event the
 *   driver could not take is not replayed.
 * - RTL838x: route table accessors only. FIB and neighbour events are ignored.
 * - RTL931x: IPv4 and IPv6 unicast routes through a gateway are
 *   forwarded, through the same tables as the RTL930x but a different
 *   interface model: one index names a row in both L3_IGR_INTF and
 *   L3_EGR_INTF, the source MAC lives in the egress row, L3_ROUTER_MAC
 *   matches on the interface index and a next hop names an L2 row that
 *   carries the gateway MAC itself. An IPv6 prefix entry takes three
 *   rows. Host routes use table 0 of the exact match table only.
 *   Trapped to the CPU: the same routes as on RTL930x. Multicast and
 *   IPv6 host routes are not offloaded. The programmed state is shown
 *   in debugfs, under realtek_otto_l3.
 */

#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/if_vlan.h>
#include <linux/inet.h>
#include <linux/inetdevice.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>
#include <net/arp.h>
#include <net/fib_notifier.h>
#include <net/ip6_fib.h>
#include <net/ndisc.h>
#include <net/netevent.h>
#include <net/nexthop.h>
#include <uapi/linux/rtnetlink.h>

#include "otto_fdb.h"
#include "otto_l2.h"
#include "otto_l3.h"
#include "otto_pie.h"
#include "otto_dsa.h"
#include "otto_stats.h"

/* Route entry types */
#define ROUTE_TYPE_IP4UC	0
#define ROUTE_TYPE_IP4MC	1
#define ROUTE_TYPE_IP6UC	2
#define ROUTE_TYPE_IP6MC	3

/* Route actions */
#define ROUTE_ACT_FORWARD	0
#define ROUTE_ACT_TRAP2CPU	1
#define ROUTE_ACT_COPY2CPU	2
#define ROUTE_ACT_DROP		3

/* Next hop destination that traps to the CPU instead of naming an L2 entry */
#define NEXTHOP_TRAP2CPU	0x7ffe

/* Route kinds */
#define ROUTE_PREFIX		0
#define ROUTE_HOST		1

/* L3 Routing */
#define RTL839X_ROUTING_SA_CTRL			0x6afc
#define RTL839X_ROUTING_EXCPT_CTRL		0x100c
#define RTL930X_L3_HOST_TBL_CTRL		(0xAB48)
#define RTL930X_L3_IPUC_ROUTE_CTRL		(0xAB4C)
#define RTL930X_L3_IP6UC_ROUTE_CTRL		(0xAB50)
#define RTL930X_L3_IPMC_ROUTE_CTRL		(0xAB54)
#define RTL930X_L3_IP6MC_ROUTE_CTRL		(0xAB58)
#define RTL930X_L3_IP_MTU_CTRL(i)		(0xAB5C + ((i >> 1) << 2))
#define RTL930X_L3_IP6_MTU_CTRL(i)		(0xAB6C + ((i >> 1) << 2))
#define RTL930X_L3_HW_LU_KEY_CTRL		(0xAC9C)
#define RTL930X_L3_HW_LU_KEY_IP_CTRL		(0xACA0)
#define RTL930X_L3_HW_LU_CTRL			(0xACC0)
#define RTL930X_L3_IP_ROUTE_CTRL		0xab44

#define DEFAULT_MTU 1536
#define L3_EGRESS_DMACS 2048
#define ROUTE_MTU_ID 1
#define FLOW_MTU_ID 2

static bool otto_l3_fasttrack(struct otto_dsa_priv *priv)
{
	return priv->l3_ctrl && READ_ONCE(priv->l3_ctrl->fasttrack);
}

struct otto_l3_net_event_work {
	struct work_struct work;
	struct otto_l3_ctrl *ctrl;
	u64 mac;
	struct in6_addr gw_addr;
	int ifindex;
	bool valid;
	u8 type;
};

struct otto_l3_fib_event_work {
	struct work_struct work;
	struct otto_l3_ctrl *ctrl;
	union {
		struct fib_entry_notifier_info fen_info;
		struct fib6_entry_notifier_info fen6_info;
		struct fib_rule_notifier_info fr_info;
	};
	unsigned int members;
	unsigned long event;
};

struct otto_l3_walk_data {
	struct otto_l3_ctrl *ctrl;
	int port;
};

static int otto_l3_838x_route_write(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_route *rt)
{
	u32 data[2] = { rt->nh.gw >> 32, rt->nh.gw };

	return otto_table_write(RTL8380_TBL_ROUTING, idx, &data);
}

/* A ROUTING row holds a gateway's MAC and the switch MAC entry to route with
 * (SW_MAC_IDX). The routes through one gateway out of one device share a row,
 * the way RTL930x routes share a DMAC entry: the L2 entry of the gateway names
 * one row, whichever route claimed it.
 */
static int otto_l3_839x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
				 struct otto_l3_dmac *dmac)
{
	u32 data[2];
	u64 v;
	int err;

	err = otto_table_read(RTL8390_TBL_ROUTING, idx, &data);
	v = (u64)data[0] << 32 | data[1];
	dmac->mac = v >> 16;
	dmac->smac_id = (v >> 12) & 0xf;

	return err;
}

static int otto_l3_839x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
				 const struct otto_l3_dmac *dmac)
{
	u32 data[2] = { dmac->mac >> 16, dmac->mac << 16 | (dmac->smac_id & 0xf) << 12 };

	return otto_table_write(RTL8390_TBL_ROUTING, idx, &data);
}

/* An entry of the switch's own MACs: SA_47_32 in the low half of the first
 * word, SA_31_0 in the second (Realtek GPL SDK, rtk_cypress_regField_list.c)
 */
static int otto_l3_839x_get_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 hi = 0, lo = 0;
	int err;

	err = regmap_read(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8, &hi);
	if (err)
		return err;
	err = regmap_read(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8 + 4, &lo);
	if (err)
		return err;

	*mac = (u64)(hi & 0xffff) << 32 | lo;

	return 0;
}

static int otto_l3_839x_set_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int err;

	err = regmap_write(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8, mac >> 32);
	if (err)
		return err;

	return regmap_write(priv->map, RTL839X_ROUTING_SA_CTRL + idx * 8 + 4, mac);
}

/* The prefix rows of an RTL839x are the PIE rules L3 keeps for itself. A rule
 * matches the destination prefix. One that forwards points at the gateway's
 * L2 entry, which names the ROUTING row holding the gateway's MAC. One that
 * traps redirects to the CPU port, and only frames addressed to one of the
 * switch's MACs (SWITCHMAC): a frame for another station with the same
 * destination goes its way. Without a route, the row is cleared.
 */
static int otto_l3_839x_route_write(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_route *rt)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct pie_rule pr = {};
	int err;

	/* The rows otto_l3_route_place() hands out stay below MAX_ROUTES */
	BUILD_BUG_ON(MAX_ROUTES > RTL839X_PIE_L3_RULES);

	if (rt && rt->attr.valid) {
		pr.valid = true;
		if (rt->attr.type == ROUTE_TYPE_IP6UC) {
			struct in6_addr ones;

			memset(&ones, 0xff, sizeof(ones));
			pr.is_ipv6 = true;
			pr.dip6 = rt->dst_ip6;
			ipv6_addr_prefix(&pr.dip6_m, &ones, rt->prefix_len);
			pr.frame_type = 3;	/* IPv6 */
		} else {
			pr.dip = rt->dst_ip;
			pr.dip_m = inet_make_mask(rt->prefix_len);
			/* The DIP fields hold part of an IPv6 destination as well */
			pr.frame_type = 2;	/* IPv4 */
		}
		pr.frame_type_m = 0x3;
		pr.fwd_sel = true;

		if (rt->attr.action == ROUTE_ACT_FORWARD) {
			pr.fwd_act = PIE_ACT_ROUTE_UC;
			pr.fwd_data = rt->nh.l2_id;
		} else {
			pr.fwd_act = PIE_ACT_REDIRECT_TO_PORT;
			pr.fwd_data = priv->r->cpu_port;
			pr.dmac_hit_sw = true;
			pr.dmac_hit_sw_m = true;
		}

		if (rt->pr.packet_cntr >= 0) {
			pr.log_sel = true;
			pr.log_data = rt->pr.packet_cntr;
		}
	}

	err = otto_pie_839x_l3_rule_write(priv, idx, &pr);
	if (err)
		dev_err(ctrl->dev, "L3 rule %d not written: %d\n", idx, err);

	return err;
}

/* A rule holds nothing its route does not, and counts its packets apart from
 * it, so a move writes the routes again at their new rows. The routes still
 * name the rows they leave. The ranges overlap by one row per insertion or
 * removal, so the copy runs away from the direction of travel. A rule that
 * was not written may be half written, so a failed write leaves the block
 * half shifted wherever it happens.
 */
static int otto_l3_839x_route_rows_move(struct otto_l3_ctrl *ctrl, int dst, int src, int count)
{
	for (int n = 0; n < count; n++) {
		int i = dst > src ? count - 1 - n : n;
		struct otto_l3_route *q, *at = NULL;

		list_for_each_entry(q, &ctrl->routes_list, list) {
			if (!q->is_host_route && q->row == src + i) {
				at = q;
				break;
			}
		}

		if (otto_l3_839x_route_write(ctrl, dst + i, at))
			return -EIO;
	}

	return 0;
}

/* An RTL839x PIE rule matches a whole IPv6 destination, in any row */
static int otto_l3_839x_v6_slot_to_row(struct otto_l3_ctrl *ctrl, int slot)
{
	return MAX_ROUTES - 1 - slot;
}

static int otto_l3_839x_v6_row_to_slot(struct otto_l3_ctrl *ctrl, int row)
{
	return MAX_ROUTES - 1 - row;
}

/* The rule otto_l3_839x_route_write() wrote for the route, read back: its
 * destination and mask, and where it sends the frame
 */
static int otto_l3_839x_route_matches(struct otto_l3_ctrl *ctrl, int row,
				      struct otto_l3_route *rt)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	bool fwd = rt->attr.action == ROUTE_ACT_FORWARD;
	struct pie_rule pr;
	int err;

	err = otto_pie_839x_l3_rule_read(priv, row, &pr);
	if (err)
		return err;

	if (!pr.valid || !pr.fwd_sel ||
	    pr.fwd_act != (fwd ? PIE_ACT_ROUTE_UC : PIE_ACT_REDIRECT_TO_PORT) ||
	    pr.fwd_data != (fwd ? rt->nh.l2_id : priv->r->cpu_port))
		return 0;

	if (rt->attr.type == ROUTE_TYPE_IP6UC) {
		struct in6_addr ones, mask;

		memset(&ones, 0xff, sizeof(ones));
		ipv6_addr_prefix(&mask, &ones, rt->prefix_len);
		return pr.frame_type == 3 && ipv6_addr_equal(&pr.dip6, &rt->dst_ip6) &&
		       ipv6_addr_equal(&pr.dip6_m, &mask);
	}

	return pr.frame_type == 2 && pr.dip == rt->dst_ip &&
	       pr.dip_m == inet_make_mask(rt->prefix_len);
}

static int otto_l3_839x_setup_port_macs(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct net_device *dev;
	int err;
	u64 mac;

	/* Configure the switch's own MAC addresses used when routing packets */
	dev_dbg(ctrl->dev, "got port %08x\n", (u32)priv->ports[priv->r->cpu_port].dp);
	dev = priv->ports[priv->r->cpu_port].dp->user;
	mac = ether_addr_to_u64(dev->dev_addr);

	/* Entry 0 is the switch's own MAC, the others wait for a device with a
	 * MAC of its own (otto_l3_switch_mac_get())
	 */
	ctrl->switch_macs[0] = mac;
	err = otto_l3_839x_set_smac(ctrl, 0, mac);
	for (int i = 1; i < MAX_SWITCH_MACS && !err; i++)
		err = otto_l3_839x_set_smac(ctrl, i, SWITCH_MAC_FREE);

	return err;
}

static int otto_l3_839x_setup(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int err;

	err = otto_l3_839x_setup_port_macs(ctrl);
	if (err)
		return err;

	/* A routed packet whose TTL runs out goes to the CPU, which answers
	 * it with Time Exceeded, instead of being dropped. IP4_TTL_EXECEED,
	 * bits 3:2: 0 drop, 1 forward, 2 trap (Realtek GPL SDK,
	 * dal_cypress_trap.c).
	 */
	err = regmap_write_bits(priv->map, RTL839X_ROUTING_EXCPT_CTRL, 0x3 << 2, 2 << 2);
	if (err)
		return err;

	/* The same for an IPv6 packet whose hop limit runs out, answered with
	 * Time Exceeded: IP6_HL_EXCEED, bits 9:8.
	 */
	err = regmap_write_bits(priv->map, RTL839X_ROUTING_EXCPT_CTRL, 0x3 << 8, 2 << 8);
	if (err)
		return err;

	/* A packet routed through a gateway whose L2 entry has aged out goes
	 * to the CPU alone. Forwarded, the default, it is routed and reaches
	 * the CPU as well, which routes it a second time. ROUTING_AGE, bits
	 * 15:14, same encoding.
	 */
	return regmap_write_bits(priv->map, RTL839X_ROUTING_EXCPT_CTRL, 0x3 << 14, 2 << 14);
}

static u32 otto_l3_930x_hash4(u32 ip, int algorithm)
{
	u32 s0, s1, pH;
	u32 rows[4];
	u32 hash;

	rows[0] = HASH_PICK(ip, 27, 5);
	rows[1] = HASH_PICK(ip, 18, 9);
	rows[2] = HASH_PICK(ip, 9, 9);
	rows[3] = HASH_PICK(ip, 0, 9);

	if (!algorithm) {
		hash = rows[0] ^ rows[1] ^ rows[2] ^ rows[3];
	} else {
		s0 = rows[0] + rows[1] + rows[2];
		s1 = (s0 & 0x1ff) + ((s0 & (0x1ff << 9)) >> 9);
		pH = (s1 & 0x1ff) + ((s1 & (0x1ff << 9)) >> 9);
		hash = pH ^ rows[3];
	}
	return hash;
}

/* The SDK folds the upper 96 address bits into nine-bit XOR chunks.
 * The low 32 bits use the IPv4 hash, including its end-around-carry variant.
 */
static u32 otto_l3_930x_hash6(const struct in6_addr *ip, int algorithm)
{
	const u8 *bytes = ip->s6_addr;
	u32 hash = bytes[0] >> 6;
	unsigned int bit, byte;
	u32 word;

	for (bit = 2; bit < 96; bit += 9) {
		byte = bit / 8;
		word = bytes[byte] << 8;
		if (byte + 1 < 12)
			word |= bytes[byte + 1];
		hash ^= (word >> (7 - bit % 8)) & 0x1ff;
	}
	return hash ^ otto_l3_930x_hash4(be32_to_cpu(ip->s6_addr32[3]), algorithm);
}

/*
 * Get the Destination-MAC of an L3 egress interface or the Source MAC for routed packets
 * from the SoC's L3_EGR_INTF_MAC table. Indexes 0-2047 are DMACs, 2048+ are SMACs
 */
static int otto_l3_930x_get_egress_mac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac)
{
	u32 data[2];
	int err;

	err = otto_table_read(RTL9300_TBL_L3_EGR_INTF_MAC, idx, &data);
	*mac = (u64)data[0] << 32 | data[1];

	return err;
}

/* Set the Destination-MAC of a route or the Source MAC of an L3 egress interface
 * in the SoC's L3_EGR_INTF_MAC table. Indexes 0-2047 are DMACs, 2048+ are SMACs
 */
static int otto_l3_930x_set_egress_mac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac)
{
	u32 data[2] = { mac >> 32, mac };

	dev_dbg(ctrl->dev, "setting index %d to %016llx\n", idx, mac);
	return otto_table_write(RTL9300_TBL_L3_EGR_INTF_MAC, idx, &data);
}

/* The egress interface of a next hop names the source MAC, not its DMAC */
static int otto_l3_930x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
				 struct otto_l3_dmac *dmac)
{
	dmac->smac_id = 0;

	return otto_l3_930x_get_egress_mac(ctrl, idx, &dmac->mac);
}

static int otto_l3_930x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
				 const struct otto_l3_dmac *dmac)
{
	return otto_l3_930x_set_egress_mac(ctrl, idx, dmac->mac);
}

static int otto_l3_930x_get_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac)
{
	return otto_l3_930x_get_egress_mac(ctrl, L3_EGRESS_DMACS + idx, mac);
}

static int otto_l3_930x_set_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac)
{
	return otto_l3_930x_set_egress_mac(ctrl, L3_EGRESS_DMACS + idx, mac);
}

/* Decode a host route entry fetched into @data. Returns false unless it is a
 * valid unicast entry; valid is set for any entry, type for any valid one.
 */
static bool otto_l3_930x_host_route_decode(const u32 *data, struct otto_l3_route *rt)
{
	u32 v = data[0];

	rt->attr.valid = !!(v & BIT(31));
	if (!rt->attr.valid)
		return false;
	rt->attr.type = (v >> 29) & 0x3;
	switch (rt->attr.type) {
	case ROUTE_TYPE_IP4UC:
		rt->dst_ip = data[4];
		break;
	case ROUTE_TYPE_IP6UC:
		ipv6_addr_set(&rt->dst_ip6,
			      data[1], data[2],
			      data[3], data[4]);
		break;
	default:
		return false;
	}

	rt->attr.hit = !!(v & BIT(20));
	rt->attr.dst_null = !!(v & BIT(19));
	rt->attr.action = (v >> 17) & 3;
	rt->nh.id = (v >> 6) & 0x7ff;
	rt->attr.ttl_dec = !!(v & BIT(5));
	rt->attr.ttl_check = !!(v & BIT(4));
	rt->attr.qos_as = !!(v & BIT(3));
	rt->attr.qos_prio =  v & 0x7;

	return true;
}

/* Read a host route entry from the table using its index. Only IPv4 and IPv6 unicast supported */
static int otto_l3_930x_host_route_read(struct otto_l3_ctrl *ctrl, int idx,
					struct otto_l3_route *rt)
{
	/* Only the unicast layout is handled below */
	u32 data[5];
	int err;

	idx = ((idx / 6) * 8) + (idx % 6);

	err = otto_table_read(RTL9300_TBL_L3_HOST_ROUTE_IPUC, idx, &data);
	if (err)
		return err;
	if (!otto_l3_930x_host_route_decode(data, rt)) {
		if (rt->attr.valid)
			dev_warn(ctrl->dev, "route type not supported\n");
		return 0;
	}

	dev_dbg(ctrl->dev, "index %d is valid: %d\n", idx, rt->attr.valid);
	dev_dbg(ctrl->dev, "next_hop: %d, hit: %d, action :%d, ttl_dec %d, ttl_check %d, dst_null %d\n",
		rt->nh.id, rt->attr.hit, rt->attr.action, rt->attr.ttl_dec, rt->attr.ttl_check,
		rt->attr.dst_null);
	dev_dbg(ctrl->dev, "Destination: %pI4\n", &rt->dst_ip);

	return 0;
}

/* Write a host route entry from the table using its index. Only unicast routes supported */
static int otto_l3_930x_host_route_write(struct otto_l3_ctrl *ctrl, int idx,
					 struct otto_l3_route *rt)
{
	/* Only the unicast layout is handled below */
	u32 data[5];
	u32 v;

	idx = ((idx / 6) * 8) + (idx % 6);

	dev_dbg(ctrl->dev, "index %d is valid: %d\n", idx, rt->attr.valid);
	dev_dbg(ctrl->dev, "next_hop: %d, hit: %d, action :%d, ttl_dec %d, ttl_check %d, dst_null %d\n",
		rt->nh.id, rt->attr.hit, rt->attr.action, rt->attr.ttl_dec, rt->attr.ttl_check,
		rt->attr.dst_null);
	dev_dbg(ctrl->dev, "GW: %pI4, prefix_len: %d\n", &rt->dst_ip, rt->prefix_len);

	v = rt->attr.valid ? BIT(31) : 0;
	v |= (rt->attr.type & 0x3) << 29;
	v |= rt->attr.hit ? BIT(20) : 0;
	v |= rt->attr.dst_null ? BIT(19) : 0;
	v |= (rt->attr.action & 0x3) << 17;
	v |= (rt->nh.id & 0x7ff) << 6;
	v |= rt->attr.ttl_dec ? BIT(5) : 0;
	v |= rt->attr.ttl_check ? BIT(4) : 0;
	v |= rt->attr.qos_as ? BIT(3) : 0;
	v |= rt->attr.qos_prio & 0x7;

	data[0] = v;
	switch (rt->attr.type) {
	case ROUTE_TYPE_IP4UC:
		data[1] = 0;
		data[2] = 0;
		data[3] = 0;
		data[4] = rt->dst_ip;
		break;
	case ROUTE_TYPE_IP6UC:
		data[1] = rt->dst_ip6.s6_addr32[0];
		data[2] = rt->dst_ip6.s6_addr32[1];
		data[3] = rt->dst_ip6.s6_addr32[2];
		data[4] = rt->dst_ip6.s6_addr32[3];
		break;
	case ROUTE_TYPE_IP4MC:
	case ROUTE_TYPE_IP6MC:
		dev_warn(ctrl->dev, "route type not supported\n");
		return -EOPNOTSUPP;
	}

	return otto_table_write(RTL9300_TBL_L3_HOST_ROUTE_IPUC, idx, &data);
}

/* Slots one entry occupies, by type: IPv4 unicast, IPv4 multicast, IPv6
 * unicast, IPv6 multicast. They come from the SDK allocator rather than from
 * the entry size, which does not imply them.
 */
static const u8 otto_l3_930x_slot_widths[] = { 1, 2, 3, 6 };

/* Return a logical slot, -ENOENT for a missing route, or -ENOSPC if full. */
static int otto_l3_930x_find_slot(struct otto_l3_ctrl *ctrl, struct otto_l3_route *rt, bool must_exist)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int slot_width, algorithm, addr, idx, err, width;
	struct otto_l3_route route_entry;
	u32 hash, occupied, mask, v;

	slot_width = otto_l3_930x_slot_widths[rt->attr.type & 0x3];

	for (int t = 0; t < 2; t++) {
		err = regmap_read(priv->map, RTL930X_L3_HOST_TBL_CTRL, &v);
		if (err)
			return err;
		algorithm = (v >> (2 + t)) & 0x1;
		hash = rt->attr.type == ROUTE_TYPE_IP6UC ?
			otto_l3_930x_hash6(&rt->dst_ip6, algorithm) :
			otto_l3_930x_hash4(rt->dst_ip, algorithm);
		occupied = 0;

		/* Walk entry boundaries, not continuation slots: IPv6 unicast
		 * occupies slots 0..2 or 3..5, and multicast can also span slots.
		 * A free starting slot alone does not make the whole group free.
		 */
		for (int slot = 0; slot < 6; slot += width) {
			addr = (t << 12) | ((hash & 0x1ff) << 3) | slot;
			idx = (addr / 8) * 6 + addr % 8;
			err = otto_l3_930x_host_route_read(ctrl, idx, &route_entry);
			if (err)
				return err;
			width = route_entry.attr.valid ?
				otto_l3_930x_slot_widths[route_entry.attr.type] : 1;
			if (!route_entry.attr.valid) {
				/* A single-slot entry fits in the first free slot,
				 * so there is no need to read the rest of the bucket.
				 */
				if (!must_exist && slot_width == 1)
					return (addr / 8) * 6 + addr % 8;
				continue;
			}
			occupied |= ((1U << width) - 1) << slot;
			if (!must_exist || route_entry.attr.type != rt->attr.type)
				continue;
			if (rt->attr.type == ROUTE_TYPE_IP4UC && route_entry.dst_ip == rt->dst_ip)
				return idx;
			if (rt->attr.type == ROUTE_TYPE_IP6UC &&
			    ipv6_addr_equal(&route_entry.dst_ip6, &rt->dst_ip6))
				return idx;
		}
		if (must_exist)
			continue;
		for (int slot = 0; slot + slot_width <= 6; slot += slot_width) {
			mask = ((1U << slot_width) - 1) << slot;
			if (occupied & mask)
				continue;
			addr = (t << 12) | ((hash & 0x1ff) << 3) | slot;
			return (addr / 8) * 6 + addr % 8;
		}
	}

	return must_exist ? -ENOENT : -ENOSPC;
}

/*
 * Reads a MAC entry for L3 termination as entry point for routing from the hardware table.
 * idx is the index into the L3_ROUTER_MAC table
 */
static void otto_l3_930x_get_router_mac(struct otto_l3_ctrl *ctrl,
					u32 idx, struct otto_l3_router_mac *m)
{
	u32 data[7];
	u32 v, w;

	otto_table_read(RTL9300_TBL_L3_ROUTER_MAC, idx, &data);
	v = data[0];
	w = data[3];
	m->valid = !!(v & BIT(20));
	if (!m->valid)
		return;

	m->p_type = !!(v & BIT(19));
	m->p_id = (v >> 13) & 0x3f;  /* trunk id of port */
	m->vid = v & 0xfff;
	m->vid_mask = w & 0xfff;
	m->action = data[6] & 0x7;
	m->mac_mask = ((u64)(data[4] & 0xffff) << 32) | data[5];
	m->mac = ((((u64)data[1]) << 32) & 0xffffffffffffULL) | data[2];
	/* Bits L3_INTF and BMSK_L3_INTF are 0 */
}

/*
 * Writes a MAC entry for L3 termination as entry point for routing into the hardware table
 * idx is the index into the L3_ROUTER_MAC table
 */
static void otto_l3_930x_set_router_mac(struct otto_l3_ctrl *ctrl,
					u32 idx, struct otto_l3_router_mac *m)
{
	u32 data[7];
	u32 v, w;

	v = m->valid ? BIT(20) : 0; /* port type is 0: individual */
	v |= (m->p_id & 0x3f) << 13;
	v |= (m->vid & 0xfff); /* Set the interface_id to the vlan id */

	w = m->vid_mask;
	w |= (m->p_id_mask & 0x3f) << 13;

	data[0] = v;
	data[3] = w;

	/* Set MAC address, L3_INTF (bit 12 in register 1) needs to be 0 */
	data[2] = (u32)(m->mac);
	data[1] = m->mac >> 32;

	/* Set MAC address mask, BMSK_L3_INTF (bit 12 in register 5) needs to be 0 */
	data[4] = (u32)(m->mac_mask >> 32);
	data[5] = (u32)m->mac_mask;

	data[6] = m->action & 0x7;

	dev_dbg(ctrl->dev, "writing index %d: %08x %08x %08x %08x %08x %08x %08x\n", idx,
		 data[0], data[1], data[2], data[3], data[4], data[5], data[6]);
	otto_table_write(RTL9300_TBL_L3_ROUTER_MAC, idx, &data);
}

/* Destination MAC and L3 egress interface ID of a nexthop entry from the SoC's L3_NEXTHOP table */
static void otto_l3_930x_get_nexthop(struct otto_l3_ctrl *ctrl,
				     int idx, u16 *dmac_id, u16 *interface)
{
	u32 v;

	otto_table_read(RTL9300_TBL_L3_NEXTHOP, idx, &v);

	*dmac_id = (v >> 7) & 0x7fff;
	*interface = v & 0x7f;
}

/*
 * Set the destination MAC and L3 egress interface ID for a nexthop entry in the SoC's L3_NEXTHOP
 * table. The nexthop entry is identified by idx. dmac_id is the reference to the L2 entry in the
 * L2 forwarding table, special values are
 * 0x7ffe: TRAP2CPU
 * 0x7ffd: TRAP2MASTERCPU
 * 0x7fff: DMAC_ID_DROP
 */
static int otto_l3_930x_set_nexthop(struct otto_l3_ctrl *ctrl,
				    int idx, u16 dmac_id, u16 interface)
{
	u32 v = ((dmac_id & 0x7fff) << 7) | (interface & 0x7f);

	dev_dbg(ctrl->dev, "Writing to L3_NEXTHOP table, index %d, dmac_id %d, interface %d\n",
		idx, dmac_id, interface);

	dev_dbg(ctrl->dev, "value at index 0: %08x\n", v);
	return otto_table_write(RTL9300_TBL_L3_NEXTHOP, idx, &v);
}

/* Prefix length of an IPv6 mask, i.e. how many leading bits are set */
static int otto_l3_930x_mask6_len(const struct in6_addr *mask)
{
	int len = 0;

	for (int i = 0; i < 4; i++) {
		u32 word = ntohl(mask->s6_addr32[i]);

		if (word == 0xffffffff) {
			len += 32;
			continue;
		}

		return len + 32 - fls(~word);
	}

	return len;
}

/* Decode a prefix route entry fetched into @data. Returns false unless it is
 * a valid unicast entry; valid is set for any entry, type for any valid one.
 */
static bool otto_l3_930x_route_decode(const u32 *data, struct otto_l3_route *rt)
{
	bool host_route, default_route;
	struct in6_addr ip6_m;
	u32 v;

	rt->attr.valid = !!(data[0] & BIT(31));
	if (!rt->attr.valid)
		return false;

	rt->attr.type = (data[0] >> 29) & 0x3;

	v = data[10];
	host_route = !!(v & BIT(21));
	default_route = !!(v & BIT(20));
	rt->prefix_len = -1;

	switch (rt->attr.type) {
	case ROUTE_TYPE_IP4UC:
		rt->dst_ip = data[4];
		if (host_route)
			rt->prefix_len = 32;
		else if (default_route)
			rt->prefix_len = 0;
		else
			rt->prefix_len = inet_mask_len(data[9]);
		break;
	case ROUTE_TYPE_IP6UC:
		ipv6_addr_set(&rt->dst_ip6,
			      data[1], data[2],
			      data[3], data[4]);
		ipv6_addr_set(&ip6_m,
			      data[6], data[7],
			      data[8], data[9]);
		if (host_route)
			rt->prefix_len = 128;
		else if (default_route)
			rt->prefix_len = 0;
		else
			rt->prefix_len = otto_l3_930x_mask6_len(&ip6_m);
		break;
	default:
		return false;
	}

	rt->attr.hit = !!(v & BIT(22));
	rt->attr.action = (v >> 18) & 3;
	rt->nh.id = (v >> 7) & 0x7ff;
	rt->attr.ttl_dec = !!(v & BIT(6));
	rt->attr.ttl_check = !!(v & BIT(5));
	rt->attr.dst_null = !!(v & BIT(4));
	rt->attr.qos_as = !!(v & BIT(3));
	rt->attr.qos_prio =  v & 0x7;

	return true;
}

static int otto_l3_930x_route_matches(struct otto_l3_ctrl *ctrl, int row,
				      struct otto_l3_route *rt)
{
	struct otto_l3_route entry;
	u32 data[11];
	int err;

	err = otto_table_read(RTL9300_TBL_L3_PREFIX_ROUTE_IPUC, row, &data);
	if (err)
		return err;

	/* The next hop index a row carries is the one the route wrote: its
	 * own id once its gateway answered, and zero on a row that only
	 * traps, which the SDK keeps for exactly that. Comparing it with the
	 * route's own next hop tells two routes for one destination apart,
	 * whatever their action. A row that is not unicast decodes as none.
	 */
	if (!otto_l3_930x_route_decode(data, &entry) || entry.attr.type != rt->attr.type ||
	    entry.prefix_len != rt->prefix_len || entry.nh.id != rt->nh.id)
		return 0;

	if (rt->attr.type == ROUTE_TYPE_IP6UC)
		return ipv6_addr_equal(&entry.dst_ip6, &rt->dst_ip6);

	return entry.dst_ip == rt->dst_ip;
}

static void otto_l3_930x_net6_mask(int prefix_len, struct in6_addr *ip6_m)
{
	int o = prefix_len >> 3;
	int b = prefix_len & 0x7;

	memset(ip6_m, 0, sizeof(*ip6_m));
	memset(ip6_m->s6_addr, 0xff, o);
	if (b)
		ip6_m->s6_addr[o] = 0xff00 >> b;
}

/* Load the destination of a unicast route into the key of the hardware lookup */
static int otto_l3_930x_lookup_key_write(struct otto_l3_ctrl *ctrl, struct otto_l3_route *rt)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 key[4] = {};
	int err;

	err = regmap_write_bits(priv->map, RTL930X_L3_HW_LU_KEY_CTRL, 0x3 << 19,
				rt->attr.type << 19);
	if (err)
		return err;

	if (rt->attr.type) { /* IPv6 */
		struct in6_addr ip6;

		ipv6_addr_prefix(&ip6, &rt->dst_ip6, rt->prefix_len);
		for (int i = 0; i < 4; i++)
			key[i] = (__force u32)ip6.s6_addr32[i];
	} else { /* IPv4 */
		key[3] = rt->dst_ip & inet_make_mask(rt->prefix_len);
		dev_dbg(ctrl->dev, "searching for %pI4\n", &key[3]);
	}

	for (int i = 0; i < 4; i++) {
		err = regmap_write(priv->map, RTL930X_L3_HW_LU_KEY_IP_CTRL + (i << 2), key[i]);
		if (err)
			return err;
	}

	return 0;
}

/*
 * Look up the index of a prefix route in the routing table CAM for unicast IPv4/6 routes
 * using hardware offload. A lookup whose registers cannot be accessed did not
 * complete, and returns -ETIMEDOUT like one that times out.
 */
static int otto_l3_930x_route_lookup_hw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *rt)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 v;

	if (rt->attr.type == ROUTE_TYPE_IP4MC || rt->attr.type == ROUTE_TYPE_IP6MC)
		return -1;

	if (otto_l3_930x_lookup_key_write(ctrl, rt))
		return -ETIMEDOUT;

	/* Execute CAM lookup in SoC */
	if (regmap_write(priv->map, RTL930X_L3_HW_LU_CTRL, BIT(15)))
		return -ETIMEDOUT;

	/* Wait until execute bit clears and result is ready */
	if (regmap_read_poll_timeout(priv->map, RTL930X_L3_HW_LU_CTRL, v, !(v & BIT(15)),
				     20, 10000))
		return -ETIMEDOUT;

	dev_dbg(ctrl->dev, "found: %d, index: %d\n", !!(v & BIT(14)), v & 0x1ff);

	/* Test if search successful (BIT 14 set) */
	if (v & BIT(14))
		return v & 0x1ff;

	return -1;
}

/* Move count prefix route rows from src to dst. The rows are copied as they
 * are: re-encoding them would rebuild the entries from driver state, which
 * does not carry the hit bit, and would lose the multicast rows the driver
 * cannot decode. Returns -EAGAIN when no row was written and the table is as
 * it was, and -EIO when the block may be half shifted.
 */
static int otto_l3_930x_route_rows_move(struct otto_l3_ctrl *ctrl, int dst, int src, int count)
{
	u32 data[11];
	int handle, err = 0;

	handle = otto_table_acquire(RTL9300_TBL_L3_PREFIX_ROUTE_IPUC);
	if (handle < 0) {
		dev_err(ctrl->dev, "cannot move prefix route rows: %d\n", handle);
		return -EAGAIN;
	}

	/* The ranges overlap by one row per insertion or removal, so the copy
	 * runs away from the direction of travel. A read that fails hands back
	 * a cleared buffer, so a row is only written once its source is in.
	 */
	for (int n = 0; n < count; n++) {
		int i = dst > src ? count - 1 - n : n;
		bool unread;

		err = __otto_table_read(handle, src + i, &data);
		unread = err;
		if (!err)
			err = __otto_table_write(handle, dst + i, &data);
		if (err) {
			dev_err(ctrl->dev, "prefix route row %d not moved to %d: %d\n",
				src + i, dst + i, err);
			err = unread && !n ? -EAGAIN : -EIO;
			break;
		}
	}

	otto_table_release(handle);

	return err;
}

/* On RTL930x an IPv6 prefix route is matched over three consecutive rows, and
 * only rows 0 and 3 of every eight can hold the first of the three, so two rows
 * in every eight start no route at all. The last row one may start at is four
 * below the last row of the table. The IPv6 rows therefore run downwards from
 * there against the IPv4 rows, which run upwards from FIRST_PREFIX_ROW (Realtek
 * GPL SDK, dal_longan_l3.c: L3_ROUTE_TBL_USED, IS_L3_ROUTE_IPV6_IDX_VALID and
 * L3_ROUTE_IPV6_IDX_MAX).
 */
#define V6_PREFIX_ROWS		3
#define FIRST_V6_ROW		(MAX_ROUTES - 1 - 4)

static int otto_l3_930x_v6_slot_to_row(struct otto_l3_ctrl *ctrl, int slot)
{
	return FIRST_V6_ROW - (slot / 2) * 8 - (slot % 2) * V6_PREFIX_ROWS;
}

static int otto_l3_930x_v6_row_to_slot(struct otto_l3_ctrl *ctrl, int row)
{
	return 2 * (FIRST_V6_ROW / 8 - row / 8) + (row % 8 ? 0 : 1);
}

/* Write a prefix route into the routing table CAM at position idx
 * Currently only IPv4 and IPv6 unicast routes are supported
 */
static int otto_l3_930x_route_write(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_route *rt)
{
	struct in6_addr ip6_m;
	u32 data[11];
	u32 v, ip4_m;

	dev_dbg(ctrl->dev, "%s\n", __func__);
	dev_dbg(ctrl->dev, "index %d is valid: %d\n", idx, rt->attr.valid);
	dev_dbg(ctrl->dev, "nexthop: %d, hit: %d, action :%d, ttl_dec %d, ttl_check %d, dst_null %d\n",
		rt->nh.id, rt->attr.hit, rt->attr.action,
		rt->attr.ttl_dec, rt->attr.ttl_check, rt->attr.dst_null);
	dev_dbg(ctrl->dev, "GW: %pI4, prefix_len: %d\n", &rt->dst_ip, rt->prefix_len);

	v = rt->attr.valid ? BIT(31) : 0;
	v |= (rt->attr.type & 0x3) << 29;
	data[0] = v;

	v = rt->attr.hit ? BIT(22) : 0;
	v |= (rt->attr.action & 0x3) << 18;
	v |= (rt->nh.id & 0x7ff) << 7;
	v |= rt->attr.ttl_dec ? BIT(6) : 0;
	v |= rt->attr.ttl_check ? BIT(5) : 0;
	v |= rt->attr.dst_null ? BIT(4) : 0;
	v |= rt->attr.qos_as ? BIT(3) : 0;
	v |= rt->attr.qos_prio & 0x7;
	v |= rt->prefix_len == 0 ? BIT(20) : 0; /* set default route bit */

	/* set bit mask for entry type always to 0x3 */
	data[5] = 0x3 << 29;

	switch (rt->attr.type) {
	case ROUTE_TYPE_IP4UC:
		data[1] = 0;
		data[2] = 0;
		data[3] = 0;
		data[4] = rt->dst_ip;

		v |= rt->prefix_len == 32 ? BIT(21) : 0; /* set host-route bit */
		ip4_m = inet_make_mask(rt->prefix_len);
		data[6] = 0;
		data[7] = 0;
		data[8] = 0;
		data[9] = ip4_m;
		break;
	case ROUTE_TYPE_IP6UC:
		data[1] = rt->dst_ip6.s6_addr32[0];
		data[2] = rt->dst_ip6.s6_addr32[1];
		data[3] = rt->dst_ip6.s6_addr32[2];
		data[4] = rt->dst_ip6.s6_addr32[3];

		v |= rt->prefix_len == 128 ? BIT(21) : 0; /* set host-route bit */

		otto_l3_930x_net6_mask(rt->prefix_len, &ip6_m);

		data[6] = ip6_m.s6_addr32[0];
		data[7] = ip6_m.s6_addr32[1];
		data[8] = ip6_m.s6_addr32[2];
		data[9] = ip6_m.s6_addr32[3];
		break;
	case ROUTE_TYPE_IP4MC:
	case ROUTE_TYPE_IP6MC:
		dev_warn(ctrl->dev, "route type not supported\n");
		return -EOPNOTSUPP;
	}
	data[10] = v;

	dev_dbg(ctrl->dev, "%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
		 data[0], data[1], data[2], data[3], data[4], data[5],
		 data[6], data[7], data[8], data[9], data[10]);

	return otto_table_write(RTL9300_TBL_L3_PREFIX_ROUTE_IPUC, idx, &data);
}

static int otto_l3_port_lower_walk(struct net_device *lower, struct netdev_nested_priv *_priv)
{
	struct otto_l3_walk_data *data = (struct otto_l3_walk_data *)_priv->data;
	struct otto_dsa_priv *priv = data->ctrl->priv;
	struct otto_l3_ctrl *ctrl = data->ctrl;
	int ret = 0;
	int index;

	index = rtl83xx_port_is_under(lower, priv);
	data->port = index;
	if (index >= 0) {
		dev_dbg(ctrl->dev, "Found DSA-port, index %d\n", index);
		ret = 1;
	}

	return ret;
}

static int otto_l3_port_dev_lower_find(struct net_device *dev, struct otto_l3_ctrl *ctrl)
{
	struct otto_l3_walk_data data;
	struct netdev_nested_priv _priv;

	data.ctrl = ctrl;
	data.port = -EINVAL;
	_priv.data = (void *)&data;

	netdev_walk_all_lower_dev(dev, otto_l3_port_lower_walk, &_priv);

	return data.port;
}

/* On the RTL93xx, an L3 termination endpoint MAC address on which the router waits
 * for packets to be routed needs to be allocated.
 */
static int otto_l3_alloc_router_mac(struct otto_l3_ctrl *ctrl, u64 mac)
{
	struct otto_l3_router_mac m;
	int free_mac = -1;

	mutex_lock(ctrl->lock);
	for (int i = 0; i < MAX_ROUTER_MACS; i++) {
		ctrl->cfg->get_router_mac(ctrl, i, &m);
		if (free_mac < 0 && !m.valid) {
			free_mac = i;
			continue;
		}
		if (m.valid && m.mac == mac) {
			free_mac = i;
			break;
		}
	}

	if (free_mac < 0) {
		dev_err(ctrl->dev, "No free router MACs, cannot offload\n");
		mutex_unlock(ctrl->lock);
		return -1;
	}

	/* Written whole rather than field by field, because the scan above left
	 * m holding whatever the last entry it read did, and a mask carried
	 * over from another entry narrows what this one matches. p_mask is the
	 * one that bites: on a family that programs it, such as the RTL931x, a
	 * leftover 1 turns "any port" into a particular port type. Nothing
	 * clears L3_ROUTER_MAC at setup, so the leftover can be the
	 * bootloader's.
	 */
	m = (struct otto_l3_router_mac){
		.valid = true,
		.mac = mac,
		.p_type = 0,		/* An individual port, not a trunk port */
		.p_mask = false,	/* ... and do not match on that at all */
		.p_id = 0x3f,		/* Listen on any port */
		.p_id_mask = 0,
		.vid = 0,		/* Listen on any VLAN... */
		.vid_mask = 0,		/* ... so mask needs to be 0 */
		.mac_mask = 0xffffffffffffULL,	/* Exact match of the interface MAC */
		.action = ROUTE_ACT_FORWARD,	/* Route the packet */
	};
	ctrl->cfg->set_router_mac(ctrl, free_mac, &m);
	set_bit(free_mac, ctrl->router_mac_bm);

	mutex_unlock(ctrl->lock);

	return 0;
}

/* A device a router MAC follows, see otto_l3_router_mac_sync() */
struct otto_l3_rmac_dev {
	struct list_head list;
	int ifindex;
};

/* A port of a bridge, bond or team receives for its master, not on a MAC of
 * its own. Its master link changes before NETDEV_CHANGEUPPER, its port flags
 * only around that event.
 */
static bool otto_l3_router_mac_receiver(struct net_device *dev)
{
	struct net_device *master = netdev_master_upper_dev_get(dev);

	return dev->addr_len == ETH_ALEN &&
	       !(master && (netif_is_bridge_master(master) || netif_is_lag_master(master)));
}

static bool otto_l3_router_mac_tracked(struct otto_l3_ctrl *ctrl, int ifindex)
{
	struct otto_l3_rmac_dev *d;

	list_for_each_entry(d, &ctrl->rmac_devs, list)
		if (d->ifindex == ifindex)
			return true;

	return false;
}

/* Remembers every device that has this MAC, whether a route went out of it or
 * it only receives on the entry, so that the entry follows each of them
 */
static int otto_l3_router_mac_track(struct otto_l3_ctrl *ctrl, u64 mac)
{
	struct otto_l3_rmac_dev *d;
	struct net_device *dev;

	for_each_netdev(&init_net, dev) {
		if (!otto_l3_router_mac_receiver(dev) || ether_addr_to_u64(dev->dev_addr) != mac ||
		    otto_l3_router_mac_tracked(ctrl, dev->ifindex))
			continue;

		d = kzalloc(sizeof(*d), GFP_KERNEL);
		if (!d) {
			dev_err(ctrl->dev, "cannot remember %s for router MAC %pM\n",
				dev->name, dev->dev_addr);
			return -ENOMEM;
		}

		d->ifindex = dev->ifindex;
		list_add_tail(&d->list, &ctrl->rmac_devs);
	}

	return 0;
}

/* Called under RTNL, from the FIB work */
static int otto_l3_router_mac_get(struct otto_l3_ctrl *ctrl, struct net_device *ndev)
{
	u64 mac = ether_addr_to_u64(ndev->dev_addr);

	if (otto_l3_alloc_router_mac(ctrl, mac))
		return -ENOSPC;

	return otto_l3_router_mac_track(ctrl, mac);
}

/* A router MAC is what makes the switch route what arrives on that MAC, so it
 * follows the devices that have the MAC rather than the routes out of them.
 * Every device found with the MAC of an entry this driver wrote, the one a
 * route gave it to or any other receiving on it, is remembered: as long as it
 * exists, its current MAC keeps an entry, whatever routes or ports it has
 * left, and an entry none of them has the MAC of is written back invalid.
 * Called under RTNL, as the FIB work that gives them is.
 */
static void otto_l3_router_mac_sync(struct otto_l3_ctrl *ctrl, bool may_free)
{
	struct otto_l3_rmac_dev *d, *tmp;
	bool have[MAX_ROUTER_MACS] = {};
	u64 macs[MAX_ROUTER_MACS];
	struct otto_l3_router_mac m;
	struct net_device *dev;
	int n = 0, i, k;
	u64 mac;

	/* Remember whatever has the MAC of an entry now. One that could not be
	 * remembered may still receive on it, so nothing is freed then.
	 */
	mutex_lock(ctrl->lock);
	for_each_set_bit(i, ctrl->router_mac_bm, MAX_ROUTER_MACS) {
		ctrl->cfg->get_router_mac(ctrl, i, &m);
		if (m.valid && otto_l3_router_mac_track(ctrl, m.mac)) {
			mutex_unlock(ctrl->lock);
			return;
		}
	}
	mutex_unlock(ctrl->lock);

	list_for_each_entry_safe(d, tmp, &ctrl->rmac_devs, list) {
		dev = __dev_get_by_index(&init_net, d->ifindex);
		if (!dev) {
			list_del(&d->list);
			kfree(d);
			continue;
		}

		/* A bridge with no port left may have no MAC: it gets one back
		 * with its first port, and the entry with it
		 */
		if (!is_valid_ether_addr(dev->dev_addr) || !otto_l3_router_mac_receiver(dev))
			continue;

		mac = ether_addr_to_u64(dev->dev_addr);
		for (k = 0; k < n && macs[k] != mac; k++)
			;
		if (k < n)
			continue;

		if (n == MAX_ROUTER_MACS) {
			dev_warn_once(ctrl->dev, "more MACs in use than router MACs, table left as is\n");
			return;
		}
		macs[n++] = mac;
	}

	mutex_lock(ctrl->lock);
	for_each_set_bit(i, ctrl->router_mac_bm, MAX_ROUTER_MACS) {
		ctrl->cfg->get_router_mac(ctrl, i, &m);
		for (k = 0; m.valid && k < n && macs[k] != m.mac; k++)
			;
		if (m.valid && k < n) {
			have[k] = true;
			continue;
		}
		if (!may_free)
			continue;

		dev_dbg(ctrl->dev, "freeing router MAC %d\n", i);
		memset(&m, 0, sizeof(m));
		ctrl->cfg->set_router_mac(ctrl, i, &m);
		clear_bit(i, ctrl->router_mac_bm);
	}
	mutex_unlock(ctrl->lock);

	/* A device that changed its MAC gets an entry for the new one */
	for (k = 0; k < n; k++)
		if (!have[k])
			otto_l3_alloc_router_mac(ctrl, macs[k]);
}

/* Read back an egress interface descriptor, the layout written below. */
static void otto_l3_930x_get_egress_intf(struct otto_l3_ctrl *ctrl, int idx,
					 struct otto_l3_intf *intf)
{
	u32 data[2];

	otto_table_read(RTL9300_TBL_L3_EGR_INTF, idx & 0x7f, &data);

	intf->vid = (data[0] >> 9) & 0xfff;
	intf->smac_idx = (data[0] >> 3) & 0x3f;
	intf->ip4_mtu_id = data[0] & 0x7;

	intf->ip6_mtu_id = (data[1] >> 28) & 0x7;
	intf->ttl_scope = (data[1] >> 20) & 0xff;
	intf->hl_scope = (data[1] >> 12) & 0xff;
	intf->ip4_icmp_redirect = (data[1] >> 9) & 0x7;
	intf->ip6_icmp_redirect = (data[1] >> 6) & 0x7;
	intf->ip4_pbr_icmp_redirect = (data[1] >> 3) & 0x7;
	intf->ip6_pbr_icmp_redirect = data[1] & 0x7;
}

/*
 * Sets up an egress interface for L3 actions Actions for ip4/6_icmp_redirect, ip4/6_pbr_icmp_redirect are:
 * 0: FORWARD, 1: DROP, 2: TRAP2CPU, 3: COPY2CPU, 4: TRAP2MASTERCPU, 5: COPY2MASTERCPU,  6: HARDDROP
 * idx is the index in the HW interface table: idx < 0x80
 */
static int otto_l3_930x_set_egress_intf(struct otto_l3_ctrl *ctrl, int idx,
					struct otto_l3_intf *intf)
{
	u32 data[2];

	data[0] = (intf->vid & 0xfff) << 9;
	data[0] |= (intf->smac_idx & 0x3f) << 3;
	data[0] |= (intf->ip4_mtu_id & 0x7);

	data[1] = (intf->ip6_mtu_id & 0x7) << 28;
	data[1] |= (intf->ttl_scope & 0xff) << 20;
	data[1] |= (intf->hl_scope & 0xff) << 12;
	data[1] |= (intf->ip4_icmp_redirect & 0x7) << 9;
	data[1] |= (intf->ip6_icmp_redirect & 0x7) << 6;
	data[1] |= (intf->ip4_pbr_icmp_redirect & 0x7) << 3;
	data[1] |= (intf->ip6_pbr_icmp_redirect & 0x7);

	dev_dbg(ctrl->dev, "writing to index %d: %08x %08x\n", idx, data[0], data[1]);
	return otto_table_write(RTL9300_TBL_L3_EGR_INTF, idx & 0x7f, &data);
}

static void otto_l3_930x_dump_route_ctrl(struct otto_dsa_priv *priv)
{
	u32 ipuc = 0, ipmc = 0, ip6uc = 0, ip6mc = 0;

	regmap_read(priv->map, RTL930X_L3_IPUC_ROUTE_CTRL, &ipuc);
	regmap_read(priv->map, RTL930X_L3_IPMC_ROUTE_CTRL, &ipmc);
	regmap_read(priv->map, RTL930X_L3_IP6UC_ROUTE_CTRL, &ip6uc);
	regmap_read(priv->map, RTL930X_L3_IP6MC_ROUTE_CTRL, &ip6mc);

	pr_debug("L3_IPUC_ROUTE_CTRL %08x, IPMC_ROUTE %08x, IP6UC_ROUTE %08x, IP6MC_ROUTE %08x\n",
		 ipuc, ipmc, ip6uc, ip6mc);
}

/* Configure L3 routing settings of the device:
 * - MTUs
 * - Egress interface
 * - The router's MAC address on which routed packets are expected
 * - MAC addresses used as source macs of routed packets
 */
static int otto_l3_930x_setup(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int uncleared = 0;
	u32 v = 0;
	int err;

	/* Setup MTU with id 0 for default interface */
	for (int i = 0; i < MAX_INTF_MTUS; i++)
		priv->intf_mtu_count[i] = priv->intf_mtus[i] = 0;

	priv->intf_mtu_count[0] = 0; /* Needs to stay forever */
	priv->intf_mtus[0] = DEFAULT_MTU;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP_MTU_CTRL(0), 0xffff, DEFAULT_MTU);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP6_MTU_CTRL(0), 0xffff, DEFAULT_MTU);
	if (err)
		return err;
	priv->intf_mtus[1] = DEFAULT_MTU;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP_MTU_CTRL(0), 0xffff0000,
				DEFAULT_MTU << 16);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP6_MTU_CTRL(0), 0xffff0000,
				DEFAULT_MTU << 16);
	if (err)
		return err;

	err = regmap_write_bits(priv->map, RTL930X_L3_IP_MTU_CTRL(1), 0xffff, DEFAULT_MTU);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP6_MTU_CTRL(1), 0xffff, DEFAULT_MTU);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP_MTU_CTRL(1), 0xffff0000,
				DEFAULT_MTU << 16);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_IP6_MTU_CTRL(1), 0xffff0000,
				DEFAULT_MTU << 16);
	if (err)
		return err;

	/* Clear all source port MACs. One that cannot be cleared is only
	 * logged: a failed setup fails the switch probe.
	 */
	for (int i = 0; i < MAX_SMACS; i++)
		if (otto_l3_930x_set_smac(ctrl, i, 0))
			uncleared++;
	if (uncleared)
		dev_err(ctrl->dev, "%d source MACs not cleared\n", uncleared);

	/* Configure the default L3 hash algorithm: selection 0 = 0, selection 1 = 1 */
	err = regmap_write_bits(priv->map, RTL930X_L3_HOST_TBL_CTRL, BIT(2), 0);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_HOST_TBL_CTRL, BIT(3), BIT(3));
	if (err)
		return err;

	otto_l3_930x_dump_route_ctrl(priv);
	/* A packet whose hop count runs out is answered, not dropped: the
	 * action for it is TTL_FAIL_ACT at bit 17 and HL_FAIL_ACT at bit
	 * 21, two bits each, and the Realtek GPL SDK lists the values as
	 * drop, trap to CPU, trap to master CPU in that order
	 * (dal_longan_l3.c, _actIpucRouteCtrlTtlFail and
	 * _actIp6ucRouteCtrlHlFail).
	 */
	err = regmap_write(priv->map, RTL930X_L3_IPUC_ROUTE_CTRL, 0x00022001);
	if (err)
		return err;
	err = regmap_write(priv->map, RTL930X_L3_IP6UC_ROUTE_CTRL, 0x00214581);
	if (err)
		return err;
	err = regmap_write(priv->map, RTL930X_L3_IPMC_ROUTE_CTRL, 0x00000501);
	if (err)
		return err;
	err = regmap_write(priv->map, RTL930X_L3_IP6MC_ROUTE_CTRL, 0x00012881);
	if (err)
		return err;

	otto_l3_930x_dump_route_ctrl(priv);

	/* Trap non-ip traffic to the CPU-port (e.g. ARP so we stay reachable) */
	err = regmap_write_bits(priv->map, RTL930X_L3_IP_ROUTE_CTRL, 0x3 << 8, 0x1 << 8);
	if (err)
		return err;
	regmap_read(priv->map, RTL930X_L3_IP_ROUTE_CTRL, &v);
	pr_debug("L3_IP_ROUTE_CTRL %08x\n", v);

	/* PORT_ISO_RESTRICT_ROUTE_CTRL? */

	/* Do not use prefix route 0 because of HW limitations */
	set_bit(0, ctrl->route_use_bm);

	return 0;
}

static int otto_l3_alloc_egress_intf(struct otto_l3_ctrl *ctrl, u64 mac, int vlan,
				    u8 mtu_id)
{
	struct otto_l3_intf intf = {};
	int free_mac = -1, err;
	u64 m;

	/* A family with no egress interface table has none to hand out, and
	 * every caller already copes with not getting one. The RTL838x and
	 * RTL839x are in that position: they route with the source MAC of the
	 * device and a PIE rule, with nothing an index could name. Neither
	 * reaches this today, because otto_l3_fib_add_v4() and _v6() only ask
	 * under cfg->set_router_mac and otto_l3_flow_nexthop_get() only under
	 * cfg->set_nexthop, which neither sets, and the source MAC sync skips a
	 * route whose interface id stayed negative. Say so rather than depend
	 * on that staying true.
	 */
	if (!ctrl->cfg->set_egress_intf)
		return -EOPNOTSUPP;

	mutex_lock(ctrl->lock);
	for (int i = 0; i < MAX_SMACS; i++) {
		/* A source MAC that cannot be read is neither free nor a match */
		if (ctrl->cfg->get_smac(ctrl, i, &m))
			continue;
		if (free_mac < 0 && !m) {
			free_mac = i;
			continue;
		}
		if (m == mac && ctrl->interfaces[i].vid == vlan &&
		    ctrl->interfaces[i].ip4_mtu_id == mtu_id) {
			dev_dbg(ctrl->dev, "reusing egress interface %d for VLAN %d\n",
				i, vlan);
			ctrl->intf_refs[i]++;
			mutex_unlock(ctrl->lock);
			return i;
		}
	}

	if (free_mac < 0) {
		dev_err(ctrl->dev, "No free egress interface, cannot offload\n");
		mutex_unlock(ctrl->lock);
		return -ENOSPC;
	}

	/* Set up default egress interface 1 */
	intf.vid = vlan;
	intf.smac_idx = free_mac;
	intf.ip4_mtu_id = intf.ip6_mtu_id = mtu_id;
	intf.ttl_scope = 1; /* TTL */
	intf.hl_scope = 1;  /* Hop Limit */
	intf.ip4_icmp_redirect = intf.ip6_icmp_redirect = 2;  /* FORWARD */
	intf.ip4_pbr_icmp_redirect = intf.ip6_pbr_icmp_redirect = 2; /* FORWARD; */
	dev_dbg(ctrl->dev, "new egress interface %d for VLAN %d\n", free_mac, vlan);
	err = ctrl->cfg->set_egress_intf(ctrl, free_mac, &intf);
	if (err) {
		mutex_unlock(ctrl->lock);
		return err;
	}
	ctrl->interfaces[free_mac] = intf;

	/* An interface whose source MAC was not written stays free */
	err = ctrl->cfg->set_smac(ctrl, free_mac, mac);
	if (err) {
		dev_err(ctrl->dev, "source MAC of egress interface %d not written: %d\n",
			free_mac, err);
		mutex_unlock(ctrl->lock);
		return err;
	}
	ctrl->intf_refs[free_mac]++;

	mutex_unlock(ctrl->lock);

	return free_mac;
}

/* Row 0 is not used, see otto_l3_930x_setup(). */
#define FIRST_PREFIX_ROW	1

/* Rows a move copies for one IPv6 prefix entry, where a single access reads and
 * writes the whole of it. A family whose entry spans several rows says so with
 * v6_move_rows.
 */
#define V6_MOVE_ROWS		1

static int otto_l3_v6_move_rows(struct otto_l3_ctrl *ctrl)
{
	return ctrl->cfg->v6_move_rows ? : V6_MOVE_ROWS;
}

static int otto_l3_v6_row(struct otto_l3_ctrl *ctrl, int slot)
{
	return ctrl->cfg->v6_slot_to_row(ctrl, slot);
}

static int otto_l3_v6_slot(struct otto_l3_ctrl *ctrl, int row)
{
	return ctrl->cfg->v6_row_to_slot(ctrl, row);
}

/* The programmed prefix routes of one address family sit in one dense block,
 * longest prefix first, because the hardware answers a lookup with the lowest
 * matching row rather than the most specific one. A lookup carries the entry
 * type, so a block is only ever matched against its own family.
 */
static int otto_l3_prefix_rows(struct otto_l3_ctrl *ctrl, u8 type, int min_pref_len)
{
	struct otto_l3_route *q;
	int n = 0;

	list_for_each_entry(q, &ctrl->routes_list, list) {
		if (!q->is_host_route && q->row >= 0 &&
		    q->attr.type == type && q->prefix_len >= min_pref_len)
			n++;
	}

	return n;
}

/* A row move that fails partway leaves the block half shifted: some rows have
 * moved, and the list still names the rows they were at. Every placement and
 * every compaction after that is computed from those names, so the next route
 * placed lands on a row that still holds a live one, and the copy an
 * interrupted move left behind goes on forwarding after the route that made it
 * is gone. The mover reports no progress to renumber from, and the engine that
 * failed is the only way to undo it, so the table is declared unusable and left
 * as it is: what is in it keeps working and can still be removed, and nothing
 * new is placed until the driver is loaded again.
 */
static void otto_l3_rows_stale(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
			       int row)
{
	if (ctrl->prefix_rows_stale)
		return;

	ctrl->prefix_rows_stale = true;
	dev_err(ctrl->dev,
		"prefix route %d: row %d not moved, no prefix route will be placed again\n",
		r->id, row);
}

/* Open the row this route belongs at, pushing everything below it down. */
static int otto_l3_route_place(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	int below, rows, row, last, v6_rows, err;
	struct otto_l3_route *q;

	if (!ctrl->cfg->route_rows_move)
		return r->id;

	if (ctrl->prefix_rows_stale)
		return -1;

	/* The local table is looked up before main, so its entries go ahead of
	 * main's of the same length: the hardware answers with the first row
	 * that matches.
	 */
	below = otto_l3_prefix_rows(ctrl, r->attr.type,
				    r->prefix_len + (r->tb_id == RT_TABLE_LOCAL));
	rows = otto_l3_prefix_rows(ctrl, r->attr.type, 0);

	if (r->attr.type == ROUTE_TYPE_IP6UC) {
		int v4_rows = otto_l3_prefix_rows(ctrl, ROUTE_TYPE_IP4UC, 0);

		if (otto_l3_v6_row(ctrl, rows) < FIRST_PREFIX_ROW + v4_rows) {
			dev_err(ctrl->dev, "prefix route table full, %d IPv4 and %d IPv6 routes\n",
				v4_rows, rows);
			return -1;
		}

		/* Deepest first, so a route is only written over a slot the
		 * route that held it has already left. Once one slot has
		 * moved, a failure leaves the block half shifted whatever the
		 * failing move wrote itself.
		 */
		for (int s = rows - 1; s >= rows - below; s--) {
			err = ctrl->cfg->route_rows_move(ctrl, otto_l3_v6_row(ctrl, s + 1),
							 otto_l3_v6_row(ctrl, s),
							 otto_l3_v6_move_rows(ctrl));
			if (err) {
				if (err == -EIO || s < rows - 1)
					otto_l3_rows_stale(ctrl, r, otto_l3_v6_row(ctrl, s));
				return -1;
			}
		}

		row = otto_l3_v6_row(ctrl, rows - below);

		list_for_each_entry(q, &ctrl->routes_list, list)
			if (!q->is_host_route && q->attr.type == r->attr.type &&
			    q->row >= FIRST_PREFIX_ROW && q->row <= row)
				q->row = otto_l3_v6_row(ctrl, otto_l3_v6_slot(ctrl, q->row) + 1);

		return row;
	}

	v6_rows = otto_l3_prefix_rows(ctrl, ROUTE_TYPE_IP6UC, 0);
	row = FIRST_PREFIX_ROW + below;
	last = FIRST_PREFIX_ROW + rows;

	if (last >= MAX_ROUTES || (v6_rows && otto_l3_v6_row(ctrl, v6_rows - 1) <= last)) {
		dev_err(ctrl->dev, "prefix route table full, %d IPv4 and %d IPv6 routes\n",
			rows, v6_rows);
		return -1;
	}

	if (row < last) {
		/* A move that fails partway leaves the block half shifted, and
		 * the rows the list names would no longer be the rows that hold
		 * them. One that wrote nothing leaves the table as it was.
		 */
		err = ctrl->cfg->route_rows_move(ctrl, row + 1, row, last - row);
		if (err) {
			if (err == -EIO)
				otto_l3_rows_stale(ctrl, r, row);
			return -1;
		}

		list_for_each_entry(q, &ctrl->routes_list, list)
			if (!q->is_host_route && q->attr.type == r->attr.type &&
			    q->row >= row)
				q->row++;
	}

	return row;
}

/* Close the row this route leaves behind, pulling everything below it up. */
static void otto_l3_route_compact(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route *q;
	int rows, last;

	if (!ctrl->cfg->route_rows_move || r->row < FIRST_PREFIX_ROW ||
	    ctrl->prefix_rows_stale)
		return;

	rows = otto_l3_prefix_rows(ctrl, r->attr.type, 0);

	/* The leaving row is already invalid, so even a move that wrote nothing
	 * leaves a hole in the block that the row count cannot see.
	 */
	if (r->attr.type == ROUTE_TYPE_IP6UC) {
		int slot = otto_l3_v6_slot(ctrl, r->row);

		last = otto_l3_v6_row(ctrl, rows - 1);
		if (slot >= rows - 1)
			return;

		for (int s = slot + 1; s < rows; s++)
			if (ctrl->cfg->route_rows_move(ctrl,
						       otto_l3_v6_row(ctrl, s - 1),
						       otto_l3_v6_row(ctrl, s),
						       otto_l3_v6_move_rows(ctrl))) {
				otto_l3_rows_stale(ctrl, r, otto_l3_v6_row(ctrl, s));
				return;
			}

		list_for_each_entry(q, &ctrl->routes_list, list)
			if (!q->is_host_route && q->attr.type == r->attr.type &&
			    q->row >= FIRST_PREFIX_ROW && q->row < r->row)
				q->row = otto_l3_v6_row(ctrl, otto_l3_v6_slot(ctrl, q->row) - 1);
	} else {
		last = FIRST_PREFIX_ROW + rows - 1;
		if (r->row >= last)
			return;

		if (ctrl->cfg->route_rows_move(ctrl, r->row, r->row + 1, last - r->row)) {
			otto_l3_rows_stale(ctrl, r, r->row);
			return;
		}

		list_for_each_entry(q, &ctrl->routes_list, list)
			if (!q->is_host_route && q->attr.type == r->attr.type &&
			    q->row > r->row)
				q->row--;
	}

	/* The tail now holds a copy of the row the block has pulled up. */
	r->attr.valid = false;
	if (ctrl->cfg->route_write(ctrl, last, r))
		otto_l3_rows_stale(ctrl, r, last);
}

/* %pI4 and %pI6c take arguments of different types, so a message that can
 * name either builds its destination first.
 */
static const char *otto_l3_route_dst(struct otto_l3_route *r, char *buf, size_t len)
{
	if (r->attr.type == ROUTE_TYPE_IP6UC)
		snprintf(buf, len, "%pI6c/%d", &r->dst_ip6, r->prefix_len);
	else
		snprintf(buf, len, "%pI4/%d", &r->dst_ip, r->prefix_len);

	return buf;
}

static void otto_l3_fib4_flags_set(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
				   bool offload, bool trap, bool failed)
{
	struct fib_rt_info fri = {
		.fi = r->fi,
		.tb_id = r->tb_id,
		.dst = cpu_to_be32(r->dst_ip),
		.dst_len = r->prefix_len,
		.dscp = r->dscp,
		.type = r->fib_type,
		.offload = offload,
		.trap = trap,
		.offload_failed = failed,
	};

	if (r->fi)
		fib_alias_hw_flags_set(&init_net, &fri);
}

static void otto_l3_fib4_info_failed(struct fib_entry_notifier_info *info)
{
	struct fib_rt_info fri = {
		.fi = info->fi,
		.tb_id = info->tb_id,
		.dst = cpu_to_be32(info->dst),
		.dst_len = info->dst_len,
		.dscp = info->dscp,
		.type = info->type,
		.offload_failed = true,
	};

	fib_alias_hw_flags_set(&init_net, &fri);
}

static void otto_l3_fib4_trap_report(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	bool in_hw = r->is_host_route ? ctrl->cfg->find_slot(ctrl, r, true) >= 0 :
					r->row >= FIRST_PREFIX_ROW;

	otto_l3_fib4_flags_set(ctrl, r, false, in_hw, !in_hw);
}

/* Put a route into whichever table will take it: a free slot in the exact
 * match table while its bucket has room, a prefix row otherwise. Whether the
 * route belongs in hardware at all is otto_l3_route_install()'s question, not
 * this one's.
 */
static int otto_l3_route_place_hw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	int slot, err;

	if (r->is_host_route) {
		slot = ctrl->cfg->find_slot(ctrl, r, true);
		if (slot == -ENOENT)
			slot = ctrl->cfg->find_slot(ctrl, r, false);
		if (slot >= 0) {
			dev_dbg(ctrl->dev, "Got slot for route: %d\n", slot);
			return ctrl->cfg->host_route_write(ctrl, slot, r);
		}

		/* A bucket that could not be read is an error to report, not a
		 * full one to route around
		 */
		if (slot != -ENOSPC)
			return slot;

		/* The exact match table holds six entries per hash bucket and
		 * the hash is a fold of the destination, so a seventh address
		 * landing on one bucket has nowhere to go there. The prefix
		 * table matches a full length address as well as any other, it
		 * just costs a row, so place it there rather than leave the
		 * route in software. Once it has one it stops being a host
		 * route in every sense except which pool its id came from -
		 * not before, or a route that found neither a slot nor a row
		 * would never look in the exact match table again.
		 *
		 * It stays there for as long as it lives, even once a slot in
		 * its bucket frees up again. Nothing is wrong with the route
		 * while it does - the prefix table matches it exactly - it
		 * just costs a row that the exact match table could have held.
		 * Migrating it back would mean watching every host route
		 * teardown for a bucket that someone else overflowed, to save
		 * a row in a table that has 512 of them; the trade did not
		 * look worth the moving parts. The consequence is that which
		 * table an address ends up in depends on the order routes
		 * arrived in, so do not read it as a property of the address.
		 */
		dev_dbg(ctrl->dev, "hash bucket full for %pI4, taking a prefix row instead\n",
			&r->dst_ip);
	}

	if (r->row < 0) {
		r->row = otto_l3_route_place(ctrl, r);
		r->row_reserved = r->row >= FIRST_PREFIX_ROW;
	}
	if (r->row < 0) {
		dev_err(ctrl->dev, "no row for prefix route %s\n",
			otto_l3_route_dst(r, dst, sizeof(dst)));
		return -ENOSPC;
	}

	r->is_host_route = false;
	err = ctrl->cfg->route_write(ctrl, r->row, r);
	if (!err)
		r->row_reserved = false;
	return err;
}

/* The host table holds one entry per address, and the local table is looked up
 * before main: while an address is the switch's own, the entry is the local
 * route's, and a host route from main for that address keeps out of it.
 *
 * Whether a route is one of those that compete for the single exact match
 * entry an address has. is_host_route is the wrong way to ask that: a route
 * that found its hash bucket full is placed in the prefix table and clears
 * that flag, yet it is still the same address and still competes.
 *
 * Only IPv4 full length routes reach the exact match table - every IPv6 path
 * allocates a prefix route - so a /128 is deliberately not included here. Its
 * local and main rows coexist in the prefix table, where placement already
 * puts the local one first.
 */
static bool otto_l3_wants_host_entry(struct otto_l3_ctrl *ctrl,
				     const struct otto_l3_route *r)
{
	return ctrl->cfg->host_route_write && r->attr.type == ROUTE_TYPE_IP4UC &&
	       r->prefix_len == 32;
}

static bool otto_l3_same_dst(const struct otto_l3_route *a,
			     const struct otto_l3_route *b)
{
	if (a->attr.type != b->attr.type)
		return false;

	return a->attr.type == ROUTE_TYPE_IP6UC ?
	       ipv6_addr_equal(&a->dst_ip6, &b->dst_ip6) : a->dst_ip == b->dst_ip;
}

/* The two sides of this are deliberately different questions.
 *
 * r is passed over only when it has no entry of its own to maintain, which is
 * what is_host_route says and not what otto_l3_wants_host_entry() says: a route
 * that fell back owns a prefix row, and every caller dispatches on that same
 * flag right below, so calling such a route shadowed here would leave its row
 * to nobody - neither written, nor rewritten, nor cleared on the way out.
 *
 * q is any local route that competes for the address, in whichever table it
 * ended up, because the exact match table is consulted before the prefix TCAM:
 * an entry r took there would override a local route sitting in a prefix row.
 */
static bool otto_l3_host_shadowed(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route *q;

	if (!r->is_host_route || r->tb_id == RT_TABLE_LOCAL)
		return false;

	list_for_each_entry(q, &ctrl->routes_list, list)
		if (q != r && q->tb_id == RT_TABLE_LOCAL &&
		    otto_l3_wants_host_entry(ctrl, q) && otto_l3_same_dst(q, r))
			return true;

	return false;
}

/* The address is the switch's no longer: a host route from main for it gets
 * the entry back, as it last wrote it.
 *
 * Only a route still waiting for that entry is given it, which is again
 * is_host_route and not otto_l3_wants_host_entry(): one that fell back to the
 * prefix table has a row of its own, and writing a slot for it too would leave
 * one route in both tables, with only the row maintained and only the slot
 * looked at.
 *
 * The entry it was kept out of may be gone by the time it is offered: the
 * bucket can have filled with other addresses while the route sat in software.
 * It is placed rather than written, so that it takes a prefix row in that case
 * instead of staying out of hardware for the rest of its life.
 */
static void otto_l3_host_unshadow(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	struct otto_l3_route *q;
	int err;

	list_for_each_entry(q, &ctrl->routes_list, list) {
		if (q == r || q->tb_id == RT_TABLE_LOCAL || !q->attr.valid ||
		    !q->is_host_route || !otto_l3_same_dst(q, r))
			continue;

		err = otto_l3_route_place_hw(ctrl, q);
		if (err) {
			dev_err(ctrl->dev, "%s has the address to itself but could not be placed: %d\n",
				otto_l3_route_dst(q, dst, sizeof(dst)), err);
			otto_l3_fib4_flags_set(ctrl, q, false, false, true);
			return;
		}

		q->hw_forward = q->attr.action == ROUTE_ACT_FORWARD;
		otto_l3_fib4_flags_set(ctrl, q, q->attr.action == ROUTE_ACT_FORWARD,
				       q->attr.action != ROUTE_ACT_FORWARD, false);
		return;
	}
}

static bool otto_l3_fwd_off(struct otto_l3_ctrl *ctrl, u8 type)
{
	return type == ROUTE_TYPE_IP6UC ? ctrl->v6_fwd_off : ctrl->v4_fwd_off;
}

/* The kernel looks the local table up whole before main, so a local prefix
 * shorter than a host address (AnyIP: ip route add local ... table local)
 * takes the destinations of a longer main route inside it, which the switch,
 * longest prefix first, would forward.
 */
static bool otto_l3_local_covers(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route *q;

	if (r->tb_id == RT_TABLE_LOCAL)
		return false;

	list_for_each_entry(q, &ctrl->routes_list, list) {
		if (q->attr.type != r->attr.type || q->tb_id != RT_TABLE_LOCAL ||
		    q->prefix_len >= r->prefix_len)
			continue;
		if (r->attr.type == ROUTE_TYPE_IP4UC &&
		    !((q->dst_ip ^ r->dst_ip) & inet_make_mask(q->prefix_len)))
			return true;
		if (r->attr.type == ROUTE_TYPE_IP6UC &&
		    ipv6_prefix_equal(&q->dst_ip6, &r->dst_ip6, q->prefix_len))
			return true;
	}

	return false;
}

/* The hardware search keys on the masked destination, so a shorter prefix that
 * covers the same address answers as well. The SDK reads the entry back and
 * compares it with the route it asked for before touching it.
 */
static int otto_l3_route_matches(struct otto_l3_ctrl *ctrl, int row, struct otto_l3_route *r)
{
	if (row < FIRST_PREFIX_ROW)
		return 0;

	return ctrl->cfg->route_matches(ctrl, row, r);
}

/* Once the rows are not where the list says, the row a prefix route was given
 * may hold another route by now. A route whose row no longer reads back as it,
 * or cannot be read, is left as it is, so that nothing is written over the
 * other one; a route whose row still does is updated as before, and its
 * removal still finds it.
 */
static bool otto_l3_row_frozen(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	return ctrl->prefix_rows_stale && !r->is_host_route && r->row >= FIRST_PREFIX_ROW &&
	       otto_l3_route_matches(ctrl, r->row, r) != 1;
}

/* Writes a route to its host slot or prefix row, taking a free slot or placing
 * a row when it has none yet. A host route that a local route shadows keeps out
 * of the entry, and nothing is written for it.
 */
static int otto_l3_route_install(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	if (otto_l3_host_shadowed(ctrl, r)) {
		dev_dbg(ctrl->dev, "%pI4 is an address of the switch, its entry stays\n",
			&r->dst_ip);
		return 0;
	}

	return otto_l3_route_place_hw(ctrl, r);
}

/* Writes what a route now says where it already is */
static void otto_l3_route_rewrite(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	int slot;

	if (otto_l3_host_shadowed(ctrl, r))
		return;

	if (r->is_host_route) {
		slot = ctrl->cfg->find_slot(ctrl, r, true);
		if (slot >= 0)
			ctrl->cfg->host_route_write(ctrl, slot, r);
	} else if (r->row >= FIRST_PREFIX_ROW) {
		ctrl->cfg->route_write(ctrl, r->row, r);
	}
}

static bool otto_l3_dmac_equal(const struct otto_l3_dmac *a, const struct otto_l3_dmac *b)
{
	return a->mac == b->mac && a->smac_id == b->smac_id;
}

/* Routes through one gateway share its L2 entry, and that names a single
 * DMAC entry, whichever route claimed it first. So the entry is held per MAC,
 * and on RTL839x per switch MAC entry too, by every route through it, the way
 * the SDK holds it (_dal_longan_l3_dmacEntry_alloc()), not per route: a route
 * that goes leaves it to the others. A route holds one at most, and there are
 * no more routes than entries. Entry 0 stays unused, as it did while route 0,
 * which is never allocated, named it.
 */
static int otto_l3_dmac_get(struct otto_l3_ctrl *ctrl, const struct otto_l3_dmac *dmac)
{
	int i, unused = -1, err;

	mutex_lock(ctrl->lock);

	for (i = 1; i < MAX_DMACS; i++) {
		if (ctrl->dmac_refs[i] && otto_l3_dmac_equal(&ctrl->dmacs[i], dmac))
			break;
		if (unused < 0 && !ctrl->dmac_refs[i])
			unused = i;
	}

	if (i == MAX_DMACS) {
		i = unused;
		if (i < 0) {
			i = -ENOSPC;
			goto out;
		}

		/* An entry whose write failed stays free */
		err = ctrl->cfg->set_dmac(ctrl, i, dmac);
		if (err) {
			i = err;
			goto out;
		}
		ctrl->dmacs[i] = *dmac;
	}

	ctrl->dmac_refs[i]++;
out:
	mutex_unlock(ctrl->lock);

	return i;
}

static void otto_l3_dmac_put(struct otto_l3_ctrl *ctrl, int idx)
{
	if (!ctrl->cfg->set_dmac || idx < 0)
		return;

	mutex_lock(ctrl->lock);
	ctrl->dmac_refs[idx]--;
	mutex_unlock(ctrl->lock);
}

/* On RTL839x the source MACs a routed frame leaves with are also the MACs
 * whose frames are routed. Entry 0 is the switch's own; each other MAC a route
 * goes out of a device with, its on-link prefix and its addresses included,
 * takes an entry while a route holds it, so a device with a MAC of its own
 * routes what arrives on it while it has an address. Devices with one MAC
 * share its entry. An entry no route holds any more goes back to the unused
 * value, after the ROUTING rows that named it, which the routes held too.
 */
static int otto_l3_switch_mac_get(struct otto_l3_ctrl *ctrl, u64 mac)
{
	int i, unused = -1, err;

	if (mac == ctrl->switch_macs[0])
		return 0;

	mutex_lock(ctrl->lock);

	for (i = 1; i < MAX_SWITCH_MACS; i++) {
		if (ctrl->switch_mac_refs[i] && ctrl->switch_macs[i] == mac)
			break;
		if (unused < 0 && !ctrl->switch_mac_refs[i])
			unused = i;
	}

	if (i == MAX_SWITCH_MACS) {
		i = unused;
		if (i < 0) {
			mutex_unlock(ctrl->lock);
			return -ENOSPC;
		}

		/* An entry whose write failed stays free */
		err = ctrl->cfg->set_smac(ctrl, i, mac);
		if (err) {
			mutex_unlock(ctrl->lock);
			return err;
		}
		ctrl->switch_macs[i] = mac;
	}

	ctrl->switch_mac_refs[i]++;
	mutex_unlock(ctrl->lock);

	return i;
}

static void otto_l3_switch_mac_put(struct otto_l3_ctrl *ctrl, int idx)
{
	if (idx <= 0)
		return;

	mutex_lock(ctrl->lock);
	if (!--ctrl->switch_mac_refs[idx] &&
	    ctrl->cfg->set_smac(ctrl, idx, SWITCH_MAC_FREE))
		dev_err(ctrl->dev, "switch MAC entry %d not freed\n", idx);
	mutex_unlock(ctrl->lock);
}

/* A route the switch cannot route keeps to the CPU, its next hop as it was */
static void otto_l3_route_trap_sw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	if (r->attr.action == ROUTE_ACT_TRAP2CPU || otto_l3_row_frozen(ctrl, r))
		return;

	r->attr.action = ROUTE_ACT_TRAP2CPU;
	r->attr.ttl_dec = false;
	r->attr.ttl_check = false;
	r->hw_forward = false;
	otto_l3_route_rewrite(ctrl, r);
}

/* A gateway's L2 entry names one ROUTING row, which on RTL839x also names the
 * switch MAC entry. Two devices with different MACs on one VLAN reach a
 * gateway through the same L2 entry, but each with a row of its own: the
 * routes forwarding through the entry keep it.
 */
static bool otto_l3_l2_entry_taken(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
				   const struct otto_l3_dmac *key)
{
	struct otto_l3_route *q;

	list_for_each_entry(q, &ctrl->routes_list, list)
		if (q != r && q->attr.action == ROUTE_ACT_FORWARD && q->nh.mac == key->mac &&
		    q->nh.rvid == r->nh.rvid && q->nh.dmac_id >= 0 &&
		    !otto_l3_dmac_equal(&ctrl->dmacs[q->nh.dmac_id], key))
			return true;

	return false;
}

static void otto_l3_route_update_hw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
				    u64 mac)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	bool trapped = r->attr.action == ROUTE_ACT_TRAP2CPU;
	int old_dmac = r->nh.dmac_id;
	struct otto_l3_dmac key = { .mac = mac };
	bool first = !r->nh.mac;
	bool no_port, no_l2, trap, shadowed;
	int old_sa = -1, sa;
	bool new_sa = false;
	int dmac = r->id;

	if (otto_l3_row_frozen(ctrl, r))
		return;

	dev_dbg(ctrl->dev, "setting up fwding: gw %pI6c, mac %016llx\n",
		&r->gw_ip, mac);

	dev_dbg(ctrl->dev, "route %d to %s\n",
		r->id, otto_l3_route_dst(r, dst, sizeof(dst)));

	/* A route that forwards and gets a new gateway MAC traps while its
	 * next hop moves over, or it would forward through the L2 entry
	 * otto_fdb_nexthop_add() releases.
	 */
	if (!first && mac != r->nh.mac && r->attr.action == ROUTE_ACT_FORWARD) {
		r->attr.action = ROUTE_ACT_TRAP2CPU;
		r->attr.ttl_dec = false;
		r->attr.ttl_check = false;
		otto_l3_route_rewrite(ctrl, r);
	}

	/* An RTL839x route routes with the switch MAC entry of its device's
	 * MAC. One without, or whose device took another MAC, takes one here,
	 * and gives the old one up only with the ROUTING row that names it.
	 * With none free it keeps to the CPU, its next hop untouched.
	 */
	if (ctrl->cfg->smac_per_route &&
	    (r->switch_mac_id < 0 || ctrl->switch_macs[r->switch_mac_id] != r->switch_mac)) {
		sa = otto_l3_switch_mac_get(ctrl, r->switch_mac);
		if (sa < 0) {
			otto_l3_route_trap_sw(ctrl, r);
			otto_l3_fib4_trap_report(ctrl, r);
			return;
		}
		old_sa = r->switch_mac_id;
		r->switch_mac_id = sa;
		new_sa = true;
	}

	/* An RTL839x ROUTING row also names the switch MAC entry */
	if (r->switch_mac_id > 0)
		key.smac_id = r->switch_mac_id;

	if (ctrl->cfg->set_dmac) {
		dmac = otto_l3_dmac_get(ctrl, &key);
		if (dmac < 0) {
			dev_err(ctrl->dev, "no DMAC entry for %016llx: %d\n", mac, dmac);
			goto undo_sa;
		}
	}

	if (ctrl->cfg->smac_per_route && otto_l3_l2_entry_taken(ctrl, r, &key)) {
		if (!r->l2_taken) {
			if (r->attr.type == ROUTE_TYPE_IP4UC)
				dev_info(ctrl->dev, "gateway %pI4 also reached from another MAC on VLAN %d, routing %s in software\n",
					 &r->gw_ip.s6_addr32[3], r->nh.rvid,
					 otto_l3_route_dst(r, dst, sizeof(dst)));
			else
				dev_info(ctrl->dev, "gateway %pI6c also reached from another MAC on VLAN %d, routing %s in software\n",
					 &r->gw_ip, r->nh.rvid,
					 otto_l3_route_dst(r, dst, sizeof(dst)));
		}
		r->l2_taken = true;
		otto_l3_dmac_put(ctrl, dmac);
		otto_l3_route_trap_sw(ctrl, r);
		otto_l3_fib4_trap_report(ctrl, r);
		goto undo_sa;
	}

	r->l2_taken = false;
	r->hw_forward = false;
	r->nh.mac = r->nh.gw = mac;
	r->nh.port = priv->r->port_ignore;
	r->nh.id = r->id;
	r->nh.dmac_id = dmac;

	/* Update ROUTING table: map gateway-mac and switch-mac id to route id */
	no_l2 = otto_fdb_nexthop_add(priv, &r->nh);

	/* The route names its gateway's entry now, through its L2 entry, and
	 * the old row gave up the switch MAC entry it named
	 */
	otto_l3_dmac_put(ctrl, old_dmac);
	otto_l3_switch_mac_put(ctrl, old_sa);

	/* A next hop with no port delivers the frame twice, so where the
	 * route entry can trap, let the CPU route it alone until an update
	 * brings one, the way otto_l3_fib_add_v4() treats a host route
	 * with no gateway. A family that routes through a PIE rule keeps
	 * the rule it had.
	 */
	no_port = ctrl->cfg->use_l3_tables &&
		  r->nh.port == priv->r->port_ignore;
	if ((no_port || no_l2) && (first || !trapped)) {
		if (r->attr.type == ROUTE_TYPE_IP4UC)
			dev_dbg(ctrl->dev, "no port for %pI4, routing %s in software\n",
				&r->gw_ip.s6_addr32[3], otto_l3_route_dst(r, dst, sizeof(dst)));
		else
			dev_dbg(ctrl->dev, "no port for %pI6c, routing %s in software\n",
				&r->gw_ip, otto_l3_route_dst(r, dst, sizeof(dst)));
	}

	trap = no_port || no_l2 || otto_l3_fwd_off(ctrl, r->attr.type) ||
	       otto_l3_local_covers(ctrl, r);

	r->attr.valid = true;
	r->attr.action = trap ? ROUTE_ACT_TRAP2CPU : ROUTE_ACT_FORWARD;
	r->attr.hit = false; /* Reset route-used indicator */

	/* Forwarding a packet is what makes this a hop, and a hop
	 * spends one of the packet's. The two bits are what the SDK
	 * asks for on an entry it creates with no flags of its own.
	 * A route that traps does not forward, so it keeps them clear.
	 */
	r->attr.ttl_dec = !trap;
	r->attr.ttl_check = !trap;

	/* The next hop is in place before the entry that points at it */
	if (ctrl->cfg->set_nexthop)
		ctrl->cfg->set_nexthop(ctrl, r->nh.id, r->nh.l2_id, r->nh.if_id);

	/* A PIE rule counts the packets of its route while a counter is free,
	 * from zero: the counter may still hold the count of its last user.
	 */
	if (!ctrl->cfg->use_l3_tables && r->pr.packet_cntr < 0) {
		r->pr.packet_cntr = otto_stats_packet_cntr_alloc(priv);
		if (r->pr.packet_cntr >= 0) {
			dev_dbg(ctrl->dev, "Using packet counter %d\n", r->pr.packet_cntr);
			scoped_guard(mutex, &priv->reg_mutex)
				priv->r->packet_cntr_clear(priv, r->pr.packet_cntr);
		}
	}

	if (otto_l3_route_install(ctrl, r)) {
		otto_l3_fib4_flags_set(ctrl, r, false, false, true);
		return;
	}

	shadowed = otto_l3_host_shadowed(ctrl, r);
	otto_l3_fib4_flags_set(ctrl, r, !trap && !shadowed, trap || shadowed, false);
	r->hw_forward = !trap && !shadowed;
	return;

undo_sa:
	if (new_sa) {
		otto_l3_switch_mac_put(ctrl, r->switch_mac_id);
		r->switch_mac_id = old_sa;
	}
}

/* The hardware would go on forwarding to the address the gateway last
 * answered from. The CPU resolves it again or reports it unreachable, and the
 * next update with a valid neighbour gives the route back.
 */
static void otto_l3_route_trap_hw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	int slot = r->row;

	if (r->attr.action == ROUTE_ACT_TRAP2CPU || otto_l3_row_frozen(ctrl, r))
		return;

	/* What the route says is what the next write of it puts in hardware */
	r->attr.action = ROUTE_ACT_TRAP2CPU;
	r->attr.ttl_dec = false;
	r->attr.ttl_check = false;
	r->hw_forward = false;

	if (r->is_host_route)
		slot = ctrl->cfg->find_slot(ctrl, r, true);

	otto_l3_fib4_flags_set(ctrl, r, false, slot >= 0, slot < 0);

	/* Not in the hardware, so nothing forwards to the old address */
	if (slot < 0)
		return;

	if (r->attr.type == ROUTE_TYPE_IP4UC)
		dev_dbg(ctrl->dev, "no valid neighbour for %pI4, routing %s in software\n",
			&r->gw_ip.s6_addr32[3], otto_l3_route_dst(r, dst, sizeof(dst)));
	else
		dev_dbg(ctrl->dev, "no valid neighbour for %pI6c, routing %s in software\n",
			&r->gw_ip, otto_l3_route_dst(r, dst, sizeof(dst)));

	otto_l3_route_rewrite(ctrl, r);
}

static void otto_l3_fib6_flags_report(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	bool trap;

	if (!IS_REACHABLE(CONFIG_IPV6) || !r->f6i)
		return;

	/* A route takes its row when it is added, so one still without a
	 * row is one that could not be placed.
	 */
	trap = r->attr.action == ROUTE_ACT_TRAP2CPU;
	if (r->row >= FIRST_PREFIX_ROW)
		fib6_info_hw_flags_set(&init_net, r->f6i, !trap, trap, false);
	else
		fib6_info_hw_flags_set(&init_net, r->f6i, false, false, true);
}

/* Updates an L3 next hop entry in the ROUTING table */
static int otto_l3_nexthop_update(struct otto_l3_ctrl *ctrl, u8 type, int ifindex,
				  const struct in6_addr *gw, u64 mac, bool valid)
{
	struct otto_l3_route *r;
	bool known = false;

	/* A route with no gateway keeps the unspecified address in its place,
	 * and a neighbour can be added for that address by hand. It is the
	 * gateway of no route, and must not turn the row of one that traps
	 * into a row forwarding to its MAC.
	 */
	if (type == ROUTE_TYPE_IP4UC ? !gw->s6_addr32[3] : ipv6_addr_any(gw))
		return -ENOENT;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (!ipv6_addr_equal(&r->gw_ip, gw))
			continue;

		known = true;

		/* An IPv4 gateway written v4-mapped is a valid IPv6 one, so
		 * the address alone does not say whose route this is.
		 */
		if (r->attr.type != type || r->gw_ifindex != ifindex)
			continue;

		if (valid && r->hw_forward && r->nh.mac == mac &&
		    otto_fdb_nexthop_current(ctrl->priv, &r->nh))
			continue;

		if (valid)
			otto_l3_route_update_hw(ctrl, r, mac);
		else
			otto_l3_route_trap_hw(ctrl, r);
	}

	if (!known)
		return -ENOENT;

	/* An address of one family can be written as an address of the other,
	 * so a neighbour of the wrong family reaches this far without having
	 * placed anything, and has nothing to report.
	 */
	if (type != ROUTE_TYPE_IP6UC)
		return 0;

	/* Reporting the offload allocates and can send a netlink message. It
	 * takes no lock of its own, so unlike the FIB work this path needs no
	 * rtnl. The FIB notifier is registered on init_net, which is where
	 * every route here comes from.
	 */
	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->gw_ifindex == ifindex && ipv6_addr_equal(&r->gw_ip, gw))
			otto_l3_fib6_flags_report(ctrl, r);
	}

	return 0;
}

static int otto_l3_port_gw_resolve(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
				   struct net_device *dev, struct neigh_table *tbl,
				   const struct in6_addr *gw)
{
	/* An ARP neighbour is keyed on four bytes, which in a v4-mapped
	 * address are the last word of it.
	 */
	const void *key = tbl == &arp_tbl ? (const void *)&gw->s6_addr32[3] : gw;
	struct neighbour *n = neigh_lookup(tbl, key, dev);
	int err = 0;
	u64 mac;

	if (!n) {
		n = neigh_create(tbl, key, dev);
		if (IS_ERR(n))
			return PTR_ERR(n);
	}

	/* If the neigh is already resolved, then go ahead and
	 * install the entry, otherwise start the resolution.
	 */
	if (n->nud_state & NUD_VALID) {
		read_lock_bh(&n->lock);
		mac = ether_addr_to_u64(n->ha);
		read_unlock_bh(&n->lock);
		dev_dbg(ctrl->dev, "resolved mac: %016llx\n", mac);
		otto_l3_route_update_hw(ctrl, r, mac);
		otto_l3_fib6_flags_report(ctrl, r);
	} else {
		dev_dbg(ctrl->dev, "need to wait\n");
		neigh_event_send(n, NULL);
	}

	neigh_release(n);

	return err;
}

static struct otto_l3_route *otto_l3_route_find(struct otto_l3_ctrl *ctrl, u32 tb_id, u8 type,
						u32 dst_ip, const struct in6_addr *dst_ip6,
						int prefix_len)
{
	struct otto_l3_route *r;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->tb_id != tb_id || r->attr.type != type ||
		    r->prefix_len != prefix_len)
			continue;

		switch (type) {
		case ROUTE_TYPE_IP4UC:
			if (r->dst_ip == dst_ip)
				return r;
			break;
		case ROUTE_TYPE_IP6UC:
			if (ipv6_addr_equal(&r->dst_ip6, dst_ip6))
				return r;
			break;
		}
	}

	return NULL;
}

/* One source of the source-specific routes a trap row stands for */
struct otto_l3_route_src {
	struct list_head list;
	struct in6_addr addr;
	int plen;
	unsigned int members;
};

/* Drops a hold on an egress interface, and frees one no route holds any
 * more by zeroing its source MAC, which is what otto_l3_alloc_egress_intf()
 * takes for a free one.
 */
static void otto_l3_intf_put(struct otto_l3_ctrl *ctrl, int if_id)
{
	mutex_lock(ctrl->lock);

	if (if_id >= 0 && !--ctrl->intf_refs[if_id] && ctrl->cfg->set_smac(ctrl, if_id, 0))
		dev_err(ctrl->dev, "egress interface %d not freed\n", if_id);

	mutex_unlock(ctrl->lock);
}

/* The PIE rule has already been removed, so no packet can use this next hop.
 * Reset its stale contents before returning the row and shared resources.
 */
static void otto_l3_flow_nexthop_release(struct otto_l3_ctrl *ctrl,
					 struct otto_l3_nexthop *nh)
{
	int err;

	if (nh->id < MAX_ROUTES || nh->id >= MAX_ROUTES + MAX_HOST_ROUTES)
		return;

	mutex_lock(ctrl->lock);
	err = ctrl->cfg->set_nexthop(ctrl, nh->id, NEXTHOP_TRAP2CPU, 0);
	mutex_unlock(ctrl->lock);
	if (err)
		dev_warn(ctrl->dev, "unused flow next hop %u not reset: %d\n", nh->id, err);

	otto_fdb_nexthop_del(ctrl->priv, nh);
	otto_l3_intf_put(ctrl, nh->if_id);
	otto_l3_dmac_put(ctrl, nh->dmac_id);
	clear_bit(nh->id - MAX_ROUTES, ctrl->host_route_use_bm);
	memset(nh, 0, sizeof(*nh));
	nh->if_id = -1;
	nh->dmac_id = -1;
}

/* A flow owns a next-hop row without installing any destination route. This
 * also handles on-link hosts and default routes, which the FIB offload traps.
 * RTNL protects the output port topology; resource_lock serializes allocations
 * against the FIB and neighbour workers and flow deletion, which needs no RTNL.
 */
int otto_l3_flow_nexthop_get(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh,
			     u64 smac, u64 dmac, u16 vlan, int port)
{
	struct otto_l3_dmac key = { .mac = dmac };
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;
	struct otto_l2_entry e = {};
	u8 mac[ETH_ALEN];
	int idx, err;

	ASSERT_RTNL();
	if (!otto_l3_fasttrack(priv) || !ctrl->cfg->set_nexthop)
		return -EOPNOTSUPP;
	if (port < 0 || port >= priv->ds->num_ports || !dsa_is_user_port(priv->ds, port) ||
	    (priv->lagmembers & BIT_ULL(port)) || vlan >= VLAN_VID_MASK ||
	    smac >> 48 || dmac >> 48)
		return -EOPNOTSUPP;
	u64_to_ether_addr(smac, mac);
	if (!is_valid_ether_addr(mac))
		return -EINVAL;
	u64_to_ether_addr(dmac, mac);
	if (!is_valid_ether_addr(mac))
		return -EINVAL;

	mutex_lock(&ctrl->resource_lock);
	memset(nh, 0, sizeof(*nh));
	nh->if_id = -1;
	nh->dmac_id = -1;
	mutex_lock(ctrl->lock);
	idx = find_first_zero_bit(ctrl->host_route_use_bm, MAX_HOST_ROUTES);
	if (idx < MAX_HOST_ROUTES)
		set_bit(idx, ctrl->host_route_use_bm);
	mutex_unlock(ctrl->lock);
	if (idx == MAX_HOST_ROUTES) {
		err = -ENOSPC;
		goto unlock;
	}
	nh->id = MAX_ROUTES + idx;
	nh->mac = nh->gw = dmac;
	nh->rvid = vlan;
	nh->if_id = otto_l3_alloc_egress_intf(ctrl, smac, vlan, FLOW_MTU_ID);
	if (nh->if_id < 0) {
		err = nh->if_id;
		goto release;
	}
	nh->dmac_id = otto_l3_dmac_get(ctrl, &key);
	if (nh->dmac_id < 0) {
		err = nh->dmac_id;
		goto release;
	}
	err = otto_fdb_nexthop_add(priv, nh);
	if (err)
		goto release;

	/* The hardware, rather than a CPU-port fallback, must have learnt the
	 * neighbour on exactly the physical port selected by the flowtable.
	 */
	mutex_lock(ctrl->lock);
	if (!otto_l2_holds(priv, nh->l2_id, nh->l2_seed, &e) || !e.next_hop ||
	    e.port != port || e.is_trunk || e.stack_dev || e.block_da || e.suspended) {
		err = -EAGAIN;
	} else {
		err = ctrl->cfg->set_nexthop(ctrl, nh->id, nh->l2_id, nh->if_id);
	}
	mutex_unlock(ctrl->lock);
	if (err)
		goto release;
	mutex_unlock(&ctrl->resource_lock);
	return 0;

release:
	otto_l3_flow_nexthop_release(ctrl, nh);
unlock:
	mutex_unlock(&ctrl->resource_lock);
	return err;
}

void otto_l3_flow_nexthop_put(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh)
{
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;

	if (!ctrl)
		return;
	mutex_lock(&ctrl->resource_lock);
	otto_l3_flow_nexthop_release(ctrl, nh);
	mutex_unlock(&ctrl->resource_lock);
}

static void otto_l3_route_put_intf(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	otto_l3_intf_put(ctrl, r->nh.if_id);
}

/* A main route inside the local prefix @info names */
static bool otto_l3_route_inside(struct otto_l3_route *r, struct fib_notifier_info *info)
{
	struct fib_entry_notifier_info *fen;
	struct fib6_info *rt;

	if (r->tb_id == RT_TABLE_LOCAL)
		return false;

	if (info->family == AF_INET) {
		fen = container_of(info, struct fib_entry_notifier_info, info);
		return r->attr.type == ROUTE_TYPE_IP4UC && r->prefix_len > fen->dst_len &&
		       !((r->dst_ip ^ fen->dst) & inet_make_mask(fen->dst_len));
	}

	rt = container_of(info, struct fib6_entry_notifier_info, info)->rt;
	return r->attr.type == ROUTE_TYPE_IP6UC && r->prefix_len > rt->fib6_dst.plen &&
	       ipv6_prefix_equal(&r->dst_ip6, &rt->fib6_dst.addr, rt->fib6_dst.plen);
}

struct otto_l3_egress_work {
	struct work_struct work;
	struct otto_l3_ctrl *ctrl;
	int ifindex;
};

/* Whether a route goes through a gateway; an IPv4 one is kept v4-mapped */
static bool otto_l3_route_has_gw(const struct otto_l3_route *r)
{
	if (r->attr.type == ROUTE_TYPE_IP4UC)
		return r->gw_ip.s6_addr32[3];

	return !ipv6_addr_any(&r->gw_ip);
}

/* Whether an entry other than @skip holds @mac */
static bool otto_l3_switch_mac_held(struct otto_l3_ctrl *ctrl, u64 mac, int skip)
{
	if (mac == ctrl->switch_macs[0])
		return true;

	for (int i = 1; i < MAX_SWITCH_MACS; i++)
		if (i != skip && ctrl->switch_mac_refs[i] && ctrl->switch_macs[i] == mac)
			return true;

	return false;
}

/* An RTL839x device that took a new MAC routes with it. A switch MAC entry
 * that only routes out of the device hold takes the new MAC where it is, and
 * the ROUTING rows naming it follow. Routes on any other entry move: one
 * without a gateway names no row and moves now; one through a gateway traps
 * and moves in otto_l3_route_update_hw(), with its row, once the resolve
 * asked for here brings its gateway back.
 */
static void otto_l3_switch_mac_sync(struct otto_l3_ctrl *ctrl, struct net_device *dev, u64 mac)
{
	struct otto_l3_route *r;
	bool none = false;
	int old;

	/* An entry keeps to one MAC, so it is only rewritten where no other
	 * entry has the new one
	 */
	for (int k = 1; k < MAX_SWITCH_MACS; k++) {
		unsigned int n = 0;

		list_for_each_entry(r, &ctrl->routes_list, list)
			if (r->gw_ifindex == dev->ifindex && r->switch_mac_id == k)
				n++;

		if (n && n == ctrl->switch_mac_refs[k] && !otto_l3_switch_mac_held(ctrl, mac, k)) {
			/* One not rewritten keeps the old MAC, and the
			 * routes below move off it
			 */
			mutex_lock(ctrl->lock);
			if (!ctrl->cfg->set_smac(ctrl, k, mac))
				ctrl->switch_macs[k] = mac;
			mutex_unlock(ctrl->lock);
		}
	}

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->gw_ifindex != dev->ifindex)
			continue;

		r->switch_mac = mac;
		old = r->switch_mac_id;
		if (old >= 0 && ctrl->switch_macs[old] == mac)
			continue;

		if (otto_l3_route_has_gw(r)) {
			otto_l3_route_trap_sw(ctrl, r);
			continue;
		}

		otto_l3_switch_mac_put(ctrl, old);
		r->switch_mac_id = otto_l3_switch_mac_get(ctrl, mac);
		none |= r->switch_mac_id < 0;
	}

	if (none)
		dev_err(ctrl->dev, "no switch MAC entry free for %pM, routes out of %s stay in software\n",
			dev->dev_addr, dev->name);

	list_for_each_entry(r, &ctrl->routes_list, list)
		if (r->gw_ifindex == dev->ifindex && otto_l3_route_has_gw(r) &&
		    r->attr.action == ROUTE_ACT_TRAP2CPU)
			otto_l3_port_gw_resolve(ctrl, r, dev, IS_REACHABLE(CONFIG_IPV6) &&
						r->attr.type == ROUTE_TYPE_IP6UC ?
						&nd_tbl : &arp_tbl, &r->gw_ip);
}

/* Whether every hold on an egress interface is a route out of this device */
static bool otto_l3_intf_only_dev(struct otto_l3_ctrl *ctrl, int if_id, int ifindex)
{
	struct otto_l3_route *r;
	unsigned int n = 0;

	list_for_each_entry(r, &ctrl->routes_list, list)
		if (r->nh.if_id == if_id && r->gw_ifindex == ifindex)
			n++;

	return n == ctrl->intf_refs[if_id];
}

/* Routes out of a device that took a new MAC go out with that one as source:
 * each moves to an egress interface carrying it, and the next hop it has
 * programmed moves with it. This runs on the queue the neighbour work runs on,
 * which writes the same next hops, and under RTNL, as the FIB work does.
 */
static void otto_l3_egress_sync(struct work_struct *work)
{
	struct otto_l3_egress_work *ew = container_of(work, struct otto_l3_egress_work, work);
	struct otto_l3_ctrl *ctrl = ew->ctrl;
	struct otto_l3_route *r;
	struct net_device *dev;
	bool kept = false;
	int if_id, old;
	u64 mac, m;

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);

	/* A source MAC of zero is how a free interface is told apart */
	dev = __dev_get_by_index(&init_net, ew->ifindex);
	if (!dev || !is_valid_ether_addr(dev->dev_addr))
		goto out;

	mac = ether_addr_to_u64(dev->dev_addr);

	if (ctrl->cfg->smac_per_route) {
		otto_l3_switch_mac_sync(ctrl, dev, mac);
		goto out;
	}

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->gw_ifindex != dev->ifindex || r->nh.if_id < 0)
			continue;

		old = r->nh.if_id;
		if (!ctrl->cfg->get_smac(ctrl, old, &m) && m == mac)
			continue;

		/* An interface that only routes out of this device takes the
		 * new MAC where it is, which needs no free one
		 */
		if (otto_l3_intf_only_dev(ctrl, old, dev->ifindex)) {
			mutex_lock(ctrl->lock);
			if (ctrl->cfg->set_smac(ctrl, old, mac))
				kept = true;
			mutex_unlock(ctrl->lock);
			continue;
		}

		if_id = otto_l3_alloc_egress_intf(ctrl, mac, r->nh.rvid,
					       ctrl->interfaces[old].ip4_mtu_id);
		if (if_id < 0) {
			kept = true;
			continue;
		}

		r->nh.if_id = if_id;
		if (if_id != old && r->nh.gw && ctrl->cfg->set_nexthop)
			ctrl->cfg->set_nexthop(ctrl, r->nh.id, r->nh.l2_id, r->nh.if_id);
		otto_l3_intf_put(ctrl, old);
	}

	if (kept)
		dev_err(ctrl->dev, "routes out of %s keep their old source MAC\n", dev->name);

out:
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
	kfree(ew);
}

static void otto_l3_egress_sync_request(struct otto_l3_ctrl *ctrl, struct net_device *dev)
{
	struct otto_l3_egress_work *ew;

	ew = kzalloc(sizeof(*ew), GFP_KERNEL);
	if (!ew) {
		dev_err(ctrl->dev, "routes out of %s keep their old source MAC\n", dev->name);
		return;
	}

	INIT_WORK(&ew->work, otto_l3_egress_sync);
	ew->ctrl = ctrl;
	ew->ifindex = dev->ifindex;
	queue_work(ctrl->priv->wq, &ew->work);
}

static int otto_l3_netdev_notifier(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct otto_l3_ctrl *ctrl = container_of(nb, struct otto_l3_ctrl, nd_nb);

	if (!net_eq(dev_net(netdev_notifier_info_to_dev(ptr)), &init_net))
		return NOTIFY_DONE;

	/* RTL839x keeps no router MAC table: the routes hold its switch MACs */
	if (!ctrl->cfg->set_router_mac) {
		if (event == NETDEV_CHANGEADDR)
			otto_l3_egress_sync_request(ctrl, netdev_notifier_info_to_dev(ptr));
		return NOTIFY_DONE;
	}

	switch (event) {
	case NETDEV_CHANGEUPPER:
		/* A port joins or leaves its master. One joining a bridge stops
		 * counting before the bridge, which may take its MAC, sends its
		 * NETDEV_CHANGEADDR: free nothing here.
		 */
		otto_l3_router_mac_sync(ctrl, false);
		break;
	case NETDEV_CHANGEADDR:
		otto_l3_router_mac_sync(ctrl, true);
		otto_l3_egress_sync_request(ctrl, netdev_notifier_info_to_dev(ptr));
		break;
	case NETDEV_REGISTER:	/* it may come with the MAC of an entry */
	case NETDEV_UNREGISTER:
		otto_l3_router_mac_sync(ctrl, true);
		break;
	}

	return NOTIFY_DONE;
}

static void otto_l3_route_free(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route_src *s, *tmp;

	list_for_each_entry_safe(s, tmp, &r->srcs, list)
		kfree(s);

	/* On RTL930x a prefix route's id is also the next hop row it routes
	 * through, which a row left in hardware may still name while the rows
	 * are stale. Whether to keep the id is therefore a question about the
	 * table the route was in, not about the pool the id came from: a host
	 * route that fell back owns a prefix row like any other, and
	 * otto_l3_route_teardown() keeps that row's next hop for this reason.
	 */
	if (r->is_host_route || !ctrl->prefix_rows_stale) {
		if (r->host_id)
			clear_bit(r->id - MAX_ROUTES, ctrl->host_route_use_bm);
		else
			clear_bit(r->id, ctrl->route_use_bm);
	}

	if (IS_REACHABLE(CONFIG_IPV6) && r->f6i) {
		fib6_info_hw_flags_set(&init_net, r->f6i, false, false, false);
		fib6_info_release(r->f6i);
	}

	if (r->fi) {
		otto_l3_fib4_flags_set(ctrl, r, false, false, false);
		fib_info_put(r->fi);
	}

	list_del(&r->list);
	kfree(r);
}

static void otto_l3_route_remove(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	int id;
	int found;

	if (otto_l3_host_shadowed(ctrl, r)) {
		/* The entry for the address is the local route's */
	} else if (r->is_host_route) {
		id = ctrl->cfg->find_slot(ctrl, r, true);
		if (id >= 0) {
			dev_dbg(ctrl->dev, "Got id for host route: %d\n", id);
			r->attr.valid = false;
			ctrl->cfg->host_route_write(ctrl, id, r);
		} else {
			dev_err(ctrl->dev, "Host route %pI4 was not in hardware\n",
				&r->dst_ip);
		}
	} else {
		/* If there is a HW representation of the route, delete it */
		if (r->row >= FIRST_PREFIX_ROW) {
			/* Placement reserved this slot even if the initial write
			 * failed. It may hold an old row's duplicate, or a write
			 * that completed late. Clear it before closing the gap;
			 * a completed table write also drains preceding commands.
			 * Once rows are stale, only the readback path below can
			 * establish which row still belongs to this route.
			 */
			if (r->row_reserved && !ctrl->prefix_rows_stale) {
				r->attr.valid = false;
				if (ctrl->cfg->route_write(ctrl, r->row, r)) {
					otto_l3_rows_stale(ctrl, r, r->row);
					return;
				}
				r->row_reserved = false;
				otto_l3_route_compact(ctrl, r);
				return;
			}

			/* The route was written at the row we recorded, and one
			 * that could not be placed has none. A row is only
			 * cleared while it reads back as the route; where the
			 * hardware looks a route up, ask it when the route is not
			 * where we put it.
			 */
			id = r->row;
			found = otto_l3_route_matches(ctrl, id, r);
			if (!found && ctrl->cfg->route_lookup_hw) {
				id = ctrl->cfg->route_lookup_hw(ctrl, r);
				if (id != -ETIMEDOUT)
					found = otto_l3_route_matches(ctrl, id, r);
			}
			if (!found && id >= FIRST_PREFIX_ROW) {
				dev_err(ctrl->dev, "prefix route %s: row %d holds another route\n",
					otto_l3_route_dst(r, dst, sizeof(dst)), id);
				id = -1;
			}

			if (found > 0) {
				dev_dbg(ctrl->dev, "Got id for prefix route: %d\n", id);
				r->attr.valid = false;
				ctrl->cfg->route_write(ctrl, id, r);
			} else if (id == -ETIMEDOUT) {
				/* The route may still hold a row that the block,
				 * counted from the list, will no longer include
				 */
				ctrl->prefix_rows_stale = true;
				dev_err(ctrl->dev,
					"prefix route %s: hardware lookup timed out, no prefix route will be placed again\n",
					otto_l3_route_dst(r, dst, sizeof(dst)));
			} else if (found < 0) {
				/* A row that could not be read may hold the route:
				 * it stays as it is, and so do the egress interface,
				 * DMAC and switch MAC entries it names
				 */
				ctrl->prefix_rows_stale = true;
				dev_err(ctrl->dev,
					"prefix route %s: row %d not read: %d, no prefix route will be placed again\n",
					otto_l3_route_dst(r, dst, sizeof(dst)), id, found);
			} else {
				dev_err(ctrl->dev, "prefix route %s was not in hardware\n",
					otto_l3_route_dst(r, dst, sizeof(dst)));
			}

			/* The block closes up over the row the route was
			 * really at, which is not always the one recorded.
			 */
			r->row = id;
			otto_l3_route_compact(ctrl, r);
		}
	}

	/* A local route hands the address's exact match entry back whichever
	 * table it was itself living in: one that fell back to a prefix row
	 * still kept a main host route for the same address out of that entry,
	 * so it has to be the one to say the address is free again.
	 */
	if (r->tb_id == RT_TABLE_LOCAL && !r->replaced &&
	    otto_l3_wants_host_entry(ctrl, r)) {
		/* The block has closed up over this route's row, so it must
		 * not be counted when the main route is placed, or that one
		 * lands a row too low, behind shorter prefixes.
		 */
		r->row = -1;
		otto_l3_host_unshadow(ctrl, r);
	}
}

static void otto_l3_route_teardown(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_dsa_priv *priv = ctrl->priv;

	/* What forwards through the route goes before the next hop it forwards
	 * to
	 */
	otto_l3_route_remove(ctrl, r);

	/* Once the rows are not where the list says, after a failed move, a
	 * lookup that timed out or a row that could not be read, the row of a
	 * prefix route may still be in hardware, and so may a copy a failed
	 * move left behind. Everything such a row routes through stays for
	 * good: its gateway's L2 entry, its packet counter, its egress
	 * interface, its gateway's DMAC entry and its switch MAC entry, and
	 * otto_l3_route_free() keeps its id.
	 */
	if (r->is_host_route || !ctrl->prefix_rows_stale) {
		otto_fdb_nexthop_del(priv, &r->nh);

		dev_dbg(ctrl->dev, "releasing packet counter %d\n", r->pr.packet_cntr);
		otto_stats_packet_cntr_free(priv, r->pr.packet_cntr);

		otto_l3_route_put_intf(ctrl, r);
		otto_l3_dmac_put(ctrl, r->nh.dmac_id);
		otto_l3_switch_mac_put(ctrl, r->switch_mac_id);
	}

	otto_l3_route_free(ctrl, r);
}

static struct otto_l3_route *otto_l3_route_alloc(struct otto_l3_ctrl *ctrl,
						 const struct in6_addr *gw, int kind)
{
	bool host = kind == ROUTE_HOST;
	unsigned long *use_bm = host ? ctrl->host_route_use_bm : ctrl->route_use_bm;
	int size = host ? MAX_HOST_ROUTES : MAX_ROUTES;
	struct otto_l3_route *r;
	int idx;

	mutex_lock(ctrl->lock);

	idx = find_first_zero_bit(use_bm, size);
	if (idx >= size) {
		dev_err(ctrl->dev, "%s route table full, %d entries in use\n",
			host ? "host" : "prefix", size);
		mutex_unlock(ctrl->lock);
		return NULL;
	}
	dev_dbg(ctrl->dev, "id: %d, gw %pI6c\n", idx, gw);

	r = kzalloc(sizeof(*r), GFP_KERNEL);
	if (!r) {
		mutex_unlock(ctrl->lock);
		return NULL;
	}

	/* We require a unique route ID irrespective of whether it is a prefix or host
	 * route (on RTL93xx) as we use this ID to associate a next-hop entry
	 */
	r->id = host ? idx + MAX_ROUTES : idx;
	r->row = -1;	/* no row until placed, which a host route only needs
			 * if its bucket turns out to be full
			 */
	r->gw_ip = *gw;
	r->pr.packet_cntr = -1;
	r->nh.if_id = -1;
	r->nh.dmac_id = -1;
	r->switch_mac_id = -1;
	r->is_host_route = host;
	r->host_id = host;
	INIT_LIST_HEAD(&r->srcs);

	list_add_tail(&r->list, &ctrl->routes_list);
	set_bit(idx, use_bm);

	mutex_unlock(ctrl->lock);

	return r;
}

static int otto_l3_fib_check_v4(struct otto_l3_ctrl *ctrl,
				struct fib_entry_notifier_info *info,
				enum fib_event_type event)
{
	struct net_device *ndev = fib_info_nh(info->fi, 0)->fib_nh_dev;
	int vlan = is_vlan_dev(ndev) ? vlan_dev_vlan_id(ndev) : 0;
	struct fib_nh *nh = fib_info_nh(info->fi, 0);
	char gw_message[32] = "";

	if (nh->fib_nh_gw4)
		snprintf(gw_message, sizeof(gw_message), "via %pI4 ", &nh->fib_nh_gw4);

	dev_dbg(ctrl->dev, "%s IPv4 route %pI4/%d %s(VLAN %d, MAC %pM)\n",
		event == FIB_EVENT_ENTRY_ADD ? "add" : "delete",
		&info->dst, info->dst_len, gw_message, vlan, ndev->dev_addr);

	if ((info->type == RTN_BROADCAST) || ipv4_is_loopback(info->dst) || !info->dst) {
		dev_dbg(ctrl->dev, "skip loopback/broadcast addresses and default routes\n");
		return -EINVAL;
	}

	return 0;
}

/* A route this driver leaves out still has to keep a shorter prefix in
 * hardware from forwarding its traffic, so it gets an entry that traps: a /32
 * in the host table where there is one, anything else a row of its own. The
 * default route gets none, since its row would match every destination; what
 * nothing else matches reaches the CPU through the catch-all row, or on
 * RTL839x as a frame addressed to the switch.
 *
 * @failed is for a route the hardware was asked to carry and could not: it
 * still traps, and reports the failure alongside the trap.
 */
static void otto_l3_fib_trap_v4(struct otto_l3_ctrl *ctrl, struct fib_entry_notifier_info *info,
				bool failed)
{
	struct otto_l3_route *route;
	struct in6_addr gw;

	if (!info->dst_len)
		return;

	ipv6_addr_set_v4mapped(0, &gw);
	route = otto_l3_route_alloc(ctrl, &gw,
				    info->dst_len == 32 && ctrl->cfg->host_route_write ?
				    ROUTE_HOST : ROUTE_PREFIX);
	if (!route) {
		dev_err(ctrl->dev, "no row to trap %pI4/%d\n", &info->dst, info->dst_len);
		otto_l3_fib4_info_failed(info);
		return;
	}

	route->dst_ip = info->dst;
	route->prefix_len = info->dst_len;
	route->tb_id = info->tb_id;
	route->attr.type = ROUTE_TYPE_IP4UC;
	route->attr.action = ROUTE_ACT_TRAP2CPU;
	route->attr.valid = true;
	route->fi = info->fi;
	fib_info_hold(route->fi);
	route->dscp = info->dscp;
	route->fib_type = info->type;

	if (otto_l3_route_install(ctrl, route)) {
		/* Placement may already have shifted other routes. Keep its
		 * reserved row in the count until removal can close the gap.
		 */
		if (route->row < FIRST_PREFIX_ROW)
			otto_l3_route_free(ctrl, route);
		otto_l3_fib4_info_failed(info);
		return;
	}

	otto_l3_fib4_flags_set(ctrl, route, false, true, failed);
}

static void otto_l3_route_trap_new(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	r->attr.valid = true;
	r->attr.action = ROUTE_ACT_TRAP2CPU;

	if (otto_l3_route_install(ctrl, r))
		otto_l3_fib4_flags_set(ctrl, r, false, false, true);
	else
		otto_l3_fib4_flags_set(ctrl, r, false, true, false);
}

static int otto_l3_fib_add_v4(struct otto_l3_ctrl *ctrl, struct fib_entry_notifier_info *info)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct otto_l3_route *route;
	struct net_device *ndev;
	struct in6_addr gw;
	struct fib_nh *nh;
	int port, vlan;
	bool host;

	/* A route through a nexthop object has no nexthop array to read, a
	 * blackhole, unreachable or prohibit route has no device behind its
	 * nexthop, a route with a lightweight tunnel (seg6, MPLS) needs the
	 * CPU to encapsulate what the hardware would forward bare, a multipath
	 * route would be forwarded through its first next hop alone, and a route
	 * for one DSCP value would carry every other value too, since the entry
	 * matches on the destination only. None is offloaded, but any can
	 * replace a route that is.
	 */
	if (info->fi->nh || !fib_info_nh(info->fi, 0)->fib_nh_dev ||
	    fib_info_nh(info->fi, 0)->fib_nh_lws || fib_info_num_path(info->fi) > 1 ||
	    info->dscp) {
		dev_dbg(ctrl->dev,
			"route not offloaded: no device, nexthop object, tunnel, ECMP or DSCP\n");
		route = otto_l3_route_find(ctrl, info->tb_id, ROUTE_TYPE_IP4UC, info->dst,
					   NULL, info->dst_len);
		if (route) {
			route->replaced = true;
			otto_l3_route_teardown(ctrl, route);
		}
		otto_l3_fib_trap_v4(ctrl, info, false);
		return 0;
	}

	nh = fib_info_nh(info->fi, 0);
	ndev = nh->fib_nh_dev;
	vlan = is_vlan_dev(ndev) ? vlan_dev_vlan_id(ndev) : 0;

	if (otto_l3_fib_check_v4(ctrl, info, FIB_EVENT_ENTRY_ADD))
		return 0;

	/* Every add that reaches the driver arrives as a replace, so a route
	 * for this destination may already be programmed. Take it out first,
	 * before anything can turn the new one down: deleting the programmed
	 * route arrives as a replace too, carrying its successor.
	 */
	route = otto_l3_route_find(ctrl, info->tb_id, ROUTE_TYPE_IP4UC, info->dst, NULL,
				   info->dst_len);
	if (route) {
		dev_dbg(ctrl->dev, "replacing route %pI4/%d, id %d\n",
			&info->dst, info->dst_len, route->id);
		/* A route to the same destination takes the entry over: a
		 * main /32 kept out of it stays out while it changes hands
		 */
		route->replaced = true;
		otto_l3_route_teardown(ctrl, route);
	}

	/* A route through a device outside the switch is the CPU's, and so is
	 * an address of the box on such a device. Neither is a failure:
	 * otto_l3_fib_trap_v4() gives the destination a row that traps, so the
	 * CPU gets the traffic. An address put straight on a port rather than
	 * on a bridge over it looks like this, which every boot does before the
	 * bridge exists.
	 */
	port = otto_l3_port_dev_lower_find(ndev, ctrl);
	if (port < 0) {
		dev_dbg(ctrl->dev, "no switch port under %s, trapping instead\n",
			ndev->name);
		otto_l3_fib_trap_v4(ctrl, info, false);
		return -ENODEV;
	}

	/* Allocate route or host-route entry (if hardware supports this) */
	ipv6_addr_set_v4mapped(nh->fib_nh_gw4, &gw);
	route = otto_l3_route_alloc(ctrl, &gw,
				    info->dst_len == 32 && ctrl->cfg->host_route_write ?
				    ROUTE_HOST : ROUTE_PREFIX);

	if (route)
		dev_dbg(ctrl->dev, "route allocated for gw %pI4\n", &nh->fib_nh_gw4);
	else {
		dev_err(ctrl->dev, "could not allocate a route for gw %pI4\n",
			&nh->fib_nh_gw4);
		otto_l3_fib4_info_failed(info);
		return -ENOSPC;
	}

	/* Whether this was allocated for the exact match table, which is what
	 * the two tests further down mean. otto_l3_route_install() clears
	 * is_host_route when a full hash bucket sends the route to the prefix
	 * table instead, so reading the flag after that answers a different
	 * question - and would hand the route to otto_l3_route_trap_new() for a
	 * second install.
	 */
	host = route->is_host_route;

	route->dst_ip = info->dst;
	route->prefix_len = info->dst_len;
	route->tb_id = info->tb_id;
	route->attr.type = ROUTE_TYPE_IP4UC;
	route->fi = info->fi;
	fib_info_hold(route->fi);
	route->dscp = info->dscp;
	route->fib_type = info->type;
	route->nh.rvid = vlan;
	route->gw_ifindex = ndev->ifindex;

	if (ctrl->cfg->smac_per_route) {
		route->switch_mac = ether_addr_to_u64(ndev->dev_addr);
		route->switch_mac_id = otto_l3_switch_mac_get(ctrl, route->switch_mac);
		if (route->switch_mac_id < 0)
			dev_err(ctrl->dev, "no switch MAC entry free for %pM, %pI4/%d stays in software\n",
				ndev->dev_addr, &info->dst, info->dst_len);
	}

	if (ctrl->cfg->set_router_mac) {
		u64 mac = ether_addr_to_u64(ndev->dev_addr);

		dev_dbg(ctrl->dev, "Local route and router MAC %pM\n", ndev->dev_addr);
		if (otto_l3_router_mac_get(ctrl, ndev))
			goto out_free_rt;

		/* vid = 0: Do not care about VID */
		route->nh.if_id = otto_l3_alloc_egress_intf(ctrl, mac, vlan, ROUTE_MTU_ID);
		if (route->nh.if_id < 0)
			goto out_free_rmac;

		if (!nh->fib_nh_gw4 && host) {
			route->nh.mac = mac;
			route->nh.port = priv->r->port_ignore;
			route->attr.valid = true;
			route->attr.action = ROUTE_ACT_TRAP2CPU;
			route->attr.type = ROUTE_TYPE_IP4UC;

			if (otto_l3_route_install(ctrl, route))
				goto out_free_rt;

			otto_l3_fib4_flags_set(ctrl, route, false, true, false);
		}
	}

	/* Until the gateway answers, or for good where there is none, a shorter
	 * prefix in hardware would forward this destination. The route takes
	 * its entry now, trapping to the CPU, and otto_l3_route_update_hw()
	 * turns it into a forwarding one once the gateway resolves. The next
	 * hop index stays zero until then, as on any entry that only traps.
	 */
	if (nh->fib_nh_gw4 || !host)
		otto_l3_route_trap_new(ctrl, route);

	/* We need to resolve the mac address of the GW */
	if (nh->fib_nh_gw4)
		otto_l3_port_gw_resolve(ctrl, route, ndev, &arp_tbl, &gw);

	return 0;

out_free_rmac:
out_free_rt:
	/* The destination is left without an entry of its own, and the table
	 * answers with the lowest matching row, so a shorter prefix already in
	 * hardware would pick these packets up and forward them to its own
	 * gateway. Give the destination a row that traps instead, which is what
	 * every other route the hardware cannot carry gets.
	 *
	 * A host route that fell back to the prefix table may already have a
	 * row reserved and the block shifted for it. Freeing it would leave the
	 * block one row off from what the list counts, so it is removed like
	 * any placed route, which clears the row and closes the gap.
	 */
	if (route->row >= FIRST_PREFIX_ROW) {
		otto_l3_route_teardown(ctrl, route);
	} else {
		otto_l3_route_put_intf(ctrl, route);
		otto_l3_switch_mac_put(ctrl, route->switch_mac_id);
		otto_l3_route_free(ctrl, route);
	}
	otto_l3_fib_trap_v4(ctrl, info, true);
	return 0;
}

static int otto_l3_fib_del_v4(struct otto_l3_ctrl *ctrl, struct fib_entry_notifier_info *info)
{
	struct otto_l3_route *route;
	struct in6_addr gw;
	struct fib_nh *nh;

	/* A route through a nexthop object, without a device, with a
	 * lightweight tunnel, with several paths or for one DSCP value holds at
	 * most a trap entry
	 */
	if (info->fi->nh || !fib_info_nh(info->fi, 0)->fib_nh_dev ||
	    fib_info_nh(info->fi, 0)->fib_nh_lws || fib_info_num_path(info->fi) > 1 ||
	    info->dscp) {
		route = otto_l3_route_find(ctrl, info->tb_id, ROUTE_TYPE_IP4UC, info->dst,
					   NULL, info->dst_len);
		if (route)
			otto_l3_route_teardown(ctrl, route);
		return 0;
	}

	nh = fib_info_nh(info->fi, 0);

	if (otto_l3_fib_check_v4(ctrl, info, FIB_EVENT_ENTRY_DEL))
		return 0;

	/* The entry that traps for a route left out carries no gateway,
	 * whatever gateway the route itself names
	 */
	route = otto_l3_route_find(ctrl, info->tb_id, ROUTE_TYPE_IP4UC, info->dst, NULL,
				   info->dst_len);
	if (route && !route->gw_ip.s6_addr32[3]) {
		otto_l3_route_teardown(ctrl, route);
		return 0;
	}

	ipv6_addr_set_v4mapped(nh->fib_nh_gw4, &gw);

	if (!route || !ipv6_addr_equal(&route->gw_ip, &gw)) {
		dev_err(ctrl->dev, "no route %pI4/%d via %pI4\n",
			&info->dst, info->dst_len, &nh->fib_nh_gw4);
		return -ENOENT;
	}
	dev_dbg(ctrl->dev, "found a route with id %d, nh-id %d\n",
		route->id, route->nh.id);

	otto_l3_route_teardown(ctrl, route);

	return 0;
}

/* A route that carries a nexthop object keeps its next hop elsewhere, and its
 * next hop array is not allocated behind it at all, so nothing that reads
 * one may run before the object itself has been ruled out.
 *
 * The members are the ones the notifier counted. The route's own sibling
 * count is read later, and a member deleted in between has had it cleared,
 * so it would pass for a route of its own.
 */
static int otto_l3_fib_check_v6(struct otto_l3_ctrl *ctrl, struct fib6_info *rt,
				unsigned int members)
{
	dev_dbg(ctrl->dev, "IPv6 route %pI6c/%d, type %d, flags %x, members %u\n",
		&rt->fib6_dst.addr, rt->fib6_dst.plen, rt->fib6_type,
		rt->fib6_flags, members);

	if (rt->nh)
		return -EOPNOTSUPP;

	if (rt->fib6_src.plen || members > 1)
		return -EOPNOTSUPP;

	if (rt->fib6_type != RTN_UNICAST || rt->fib6_flags & RTF_REJECT)
		return -EOPNOTSUPP;

	/* Routers advertise these, and the kernel picks among them at lookup
	 * time, with no event when its pick changes
	 */
	if (rt->fib6_flags & RTF_ADDRCONF)
		return -EOPNOTSUPP;

	/* A row for the default route matches every destination no more
	 * specific row holds, and the destinations this driver leaves out are
	 * exactly the ones it does not know what to do with - a prefix that is
	 * on-link somewhere else among them. Sending those to the gateway is
	 * worse than trapping them, which is what the catch-all row does with
	 * them.
	 */
	if (ipv6_addr_any(&rt->fib6_dst.addr) || ipv6_addr_loopback(&rt->fib6_dst.addr))
		return -EOPNOTSUPP;

	if (rt->fib6_nh->fib_nh_gw_family != AF_INET6)
		return -EOPNOTSUPP;

	/* The hardware would forward bare what the tunnel has to encapsulate */
	if (rt->fib6_nh->fib_nh_lws)
		return -EOPNOTSUPP;

	return 0;
}

/* An address of the switch itself has no gateway to resolve, and the hardware
 * keeps no notion of its own addresses: the router MAC table it terminates on
 * carries no IP at all. Without a row that traps them, packets to one of those
 * addresses are looked up as routes, miss, and are dropped - which is what the
 * IPUC_ROUTING_LOOKUP_MISS drop counter counts. The IPv4 path writes the same
 * kind of entry, into the host route table.
 *
 * An address the box holds on several devices at once - the link-local of a
 * bridge is also the link-local of its VLAN interfaces and of the conduit -
 * reaches the driver once, for whichever of them the kernel made the leaf of
 * that destination. That device is not necessarily one of ours, so which
 * device holds an address says nothing about whether it has to be trapped:
 * every address of the box does, and each costs an entry, which on RTL930x
 * is three rows.
 */
static int otto_l3_fib_trap_v6(struct otto_l3_ctrl *ctrl, struct fib6_info *rt,
			       unsigned int members)
{
	struct net_device *ndev = rt->nh ? NULL : rt->fib6_nh->fib_nh_dev;
	struct otto_l3_route *route;
	int err;

	/* While a copy of the address remains the kernel replaces the entry
	 * rather than deleting it, so a row already trapping here is the row
	 * this event asks for. Any other row for the destination belongs to
	 * the route this one replaces: an address of the switch arrives before
	 * the replace path in otto_l3_fib_add_v6() has taken that out.
	 */
	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (route && ipv6_addr_any(&route->gw_ip)) {
		route->members = members;
		goto router_mac;
	}
	if (route)
		otto_l3_route_teardown(ctrl, route);

	route = otto_l3_route_alloc(ctrl, &in6addr_any, ROUTE_PREFIX);
	if (!route) {
		dev_err(ctrl->dev, "no row to trap %pI6c/%d\n",
			&rt->fib6_dst.addr, rt->fib6_dst.plen);
		return -ENOSPC;
	}

	route->dst_ip6 = rt->fib6_dst.addr;
	route->prefix_len = rt->fib6_dst.plen;
	route->tb_id = rt->fib6_table->tb6_id;
	route->attr.type = ROUTE_TYPE_IP6UC;
	route->attr.action = ROUTE_ACT_TRAP2CPU;
	route->attr.valid = true;
	route->members = members;

	/* An address or an on-link prefix on one of our devices holds the
	 * switch MAC entry of that device, as on IPv4. An IPv6-only device with
	 * a MAC of its own may have no other route to take one, and frames to
	 * that MAC would miss the trap rules, which match on the switch's MACs.
	 */
	if (ctrl->cfg->smac_per_route && ndev && !rt->fib6_nh->fib_nh_gw_family &&
	    otto_l3_port_dev_lower_find(ndev, ctrl) >= 0) {
		route->gw_ifindex = ndev->ifindex;
		route->switch_mac = ether_addr_to_u64(ndev->dev_addr);
		route->switch_mac_id = otto_l3_switch_mac_get(ctrl, route->switch_mac);
		if (route->switch_mac_id < 0)
			dev_err(ctrl->dev, "no switch MAC entry free for %pM, %pI6c/%d stays in software\n",
				ndev->dev_addr, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	}

	/* The next hop index stays zero, which is what the hardware reads as
	 * "no next hop" on a route that only traps.
	 */
	err = otto_l3_route_install(ctrl, route);
	if (err) {
		otto_l3_route_teardown(ctrl, route);
		return err;
	}
	dev_dbg(ctrl->dev, "%pI6c/%d trapped at row %d\n",
		&rt->fib6_dst.addr, rt->fib6_dst.plen, route->row);

router_mac:
	/* Connected prefixes and local addresses may be the only routes on an
	 * IPv6-only interface: defaults and RA gateways are not offloaded.
	 * Register its routing endpoint only after the trap is installed,
	 * including when this route already traps. The MAC follows receiving
	 * devices, independently of route lifetime. Without it the switch does
	 * not route what arrives on this device, but the trap is still needed
	 * for what arrives on any other router MAC, so keep it on failure.
	 */
	if (ctrl->cfg->set_router_mac && ndev && !rt->fib6_nh->fib_nh_gw_family &&
	    otto_l3_port_dev_lower_find(ndev, ctrl) >= 0 &&
	    otto_l3_router_mac_get(ctrl, ndev))
		dev_warn(ctrl->dev, "no router MAC for %s, the switch does not route what arrives on it\n",
			 ndev->name);

	return 0;
}

static int otto_l3_fib_add_v6_local(struct otto_l3_ctrl *ctrl, struct fib6_info *rt)
{
	if (rt->nh || ipv6_addr_loopback(&rt->fib6_dst.addr))
		return 0;

	return otto_l3_fib_trap_v6(ctrl, rt, 1);
}

static int otto_l3_fib_del_v6_local(struct otto_l3_ctrl *ctrl, struct fib6_info *rt)
{
	struct otto_l3_route *route;

	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (!route)
		return 0;

	otto_l3_route_teardown(ctrl, route);

	return 0;
}

static struct otto_l3_route_src *otto_l3_route_src_find(struct otto_l3_route *r,
							 const struct rt6key *src)
{
	struct otto_l3_route_src *s;

	list_for_each_entry(s, &r->srcs, list)
		if (s->plen == src->plen && ipv6_addr_equal(&s->addr, &src->addr))
			return s;

	return NULL;
}

/* A source that could not be tracked is still a route the row stands for */
static bool otto_l3_route_has_srcs(struct otto_l3_route *r)
{
	return !list_empty(&r->srcs) || r->srcs_incomplete;
}

/* Probe holds the work disabled until the FIB notifier is in place, and a
 * work that is disabled does not queue: the request is noted first, for probe
 * to find once it has enabled the work.
 */
static void otto_l3_resync_request(struct otto_l3_ctrl *ctrl)
{
	WRITE_ONCE(ctrl->resync_wanted, true);
	smp_mb(); /* pairs with the one after enable_delayed_work() in probe */
	queue_delayed_work(system_long_wq, &ctrl->resync_work, 0);
}

/* A source-specific route matches only the packets from its source, and the
 * hardware matches on the destination alone, so the destination traps for as
 * long as one of them remains. The trap row counts the members of each source
 * apart, and those of the route without a source in its own members: each
 * delete names one source, and only empties its own count.
 */
static int otto_l3_fib_add_v6_src(struct otto_l3_ctrl *ctrl, struct fib6_info *rt,
				  unsigned int members)
{
	struct otto_l3_route_src *s;
	struct otto_l3_route *route;
	unsigned int plain = 0;
	int err;

	if (!rt->fib6_dst.plen || rt->fib6_type == RTN_MULTICAST)
		return 0;

	/* A row that forwards here is the route without a source, which the
	 * trap row stands for from now on
	 */
	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (route && !ipv6_addr_any(&route->gw_ip)) {
		dev_info(ctrl->dev, "route %pI6c/%d is no longer offloaded\n",
			 &rt->fib6_dst.addr, rt->fib6_dst.plen);
		otto_l3_route_teardown(ctrl, route);
		route = NULL;
		plain = 1;
	}

	if (!route) {
		err = otto_l3_fib_trap_v6(ctrl, rt, plain);
		if (err)
			return err;
		route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
					   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
		if (!route)
			return -ENOENT;
	}

	s = otto_l3_route_src_find(route, &rt->fib6_src);
	if (!s) {
		s = kzalloc(sizeof(*s), GFP_KERNEL);
		if (!s) {
			/* The row keeps trapping whatever the list says; a replay
			 * builds the list again
			 */
			route->srcs_incomplete = true;
			dev_err(ctrl->dev, "%pI6c/%d from %pI6c/%d: no memory to track the source\n",
				&rt->fib6_dst.addr, rt->fib6_dst.plen,
				&rt->fib6_src.addr, rt->fib6_src.plen);
			otto_l3_resync_request(ctrl);
			return -ENOMEM;
		}
		s->addr = rt->fib6_src.addr;
		s->plen = rt->fib6_src.plen;
		list_add_tail(&s->list, &route->srcs);
	}
	s->members = members;

	return 0;
}

static int otto_l3_fib_del_v6_src(struct otto_l3_ctrl *ctrl, struct fib6_info *rt,
				  unsigned int members)
{
	struct otto_l3_route_src *s;
	struct otto_l3_route *route;

	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (!route || !ipv6_addr_any(&route->gw_ip))
		return 0;

	s = otto_l3_route_src_find(route, &rt->fib6_src);
	if (!s)
		return 0;

	if (s->members > members) {
		s->members -= members;
		return 0;
	}

	list_del(&s->list);
	kfree(s);

	if (!otto_l3_route_has_srcs(route) && !route->members)
		otto_l3_route_teardown(ctrl, route);

	return 0;
}

/* A destination with no row of its own misses the route lookup, and the miss
 * is a drop the hardware gives no way to change: the Realtek GPL SDK carries a
 * lookup miss action in the multicast route controls and in neither of the
 * unicast ones (rtk_longan_regField_list.c, L3_IP6MC_ROUTE_CTRL against
 * L3_IP6UC_ROUTE_CTRL). The router MAC matches on any port and any VLAN, so
 * that drop takes every IP frame addressed to the switch whose destination
 * this driver did not program - an on-link prefix among them, since a route
 * with no gateway to resolve is never offloaded.
 *
 * One row below the whole block catches them and hands them to the CPU, which
 * is what the box does with the offload off. It forwards nothing, so it needs
 * no next hop: index zero is what the hardware reads as "no next hop" on a
 * route that only traps. The block is ordered longest prefix first and the
 * hardware answers with the lowest matching row, so a destination that has a
 * row of its own is answered by that row and never reaches this one.
 *
 * It is not a route the kernel knows about: table id zero is not a table the
 * kernel hands out, so no FIB event finds it and takes it away.
 */
static int otto_l3_add_catch_all(struct otto_l3_ctrl *ctrl, u8 type)
{
	struct otto_l3_route *route;
	int err;

	route = otto_l3_route_alloc(ctrl, &in6addr_any, ROUTE_PREFIX);
	if (!route)
		return -ENOSPC;

	route->attr.type = type;
	route->attr.action = ROUTE_ACT_TRAP2CPU;
	route->attr.valid = true;

	route->row = otto_l3_route_place(ctrl, route);
	if (route->row < FIRST_PREFIX_ROW) {
		otto_l3_route_teardown(ctrl, route);
		return -ENOSPC;
	}

	err = ctrl->cfg->route_write(ctrl, route->row, route);
	if (err) {
		otto_l3_route_teardown(ctrl, route);
		return err;
	}

	return 0;
}

static int otto_l3_fib_add_v6(struct otto_l3_ctrl *ctrl, struct fib6_entry_notifier_info *info,
			      unsigned int members)
{
	struct fib6_info *rt = info->rt;
	struct otto_l3_route *route;
	struct net_device *ndev;
	const struct in6_addr *gw;
	bool dropped = false;
	int vlan, port, err;

	/* The kernel joins the subnet-router anycast address of every prefix
	 * shorter than a /127 and names its route RTN_ANYCAST, so that one is
	 * an address of the switch as much as the RTN_LOCAL ones are.
	 */
	if (rt->fib6_type == RTN_LOCAL || rt->fib6_type == RTN_ANYCAST)
		return otto_l3_fib_add_v6_local(ctrl, rt);

	if (rt->fib6_src.plen)
		return otto_l3_fib_add_v6_src(ctrl, rt, members);

	/* Every add that reaches the driver arrives as a replace, and a replace
	 * is the only word the kernel sends when the route that was programmed
	 * for this destination goes away. Take that one out before deciding
	 * anything about the one replacing it, or a route this driver will not
	 * take keeps the old row forwarding. A row that also stands for
	 * source-specific routes stays, and traps for this one too.
	 */
	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (route && otto_l3_route_has_srcs(route)) {
		route->members = members;
		return 0;
	}
	if (route) {
		dropped = !ipv6_addr_any(&route->gw_ip);
		otto_l3_route_teardown(ctrl, route);
	}

	if (otto_l3_fib_check_v6(ctrl, rt, members))
		goto not_offloaded;

	gw = &rt->fib6_nh->fib_nh_gw6;
	ndev = rt->fib6_nh->fib_nh_dev;

	port = otto_l3_port_dev_lower_find(ndev, ctrl);
	if (port < 0)
		goto not_offloaded;

	vlan = is_vlan_dev(ndev) ? vlan_dev_vlan_id(ndev) : 0;

	route = otto_l3_route_alloc(ctrl, gw, ROUTE_PREFIX);
	if (!route) {
		dev_err(ctrl->dev, "could not allocate a route for gw %pI6c\n", gw);
		goto out_failed;
	}

	route->dst_ip6 = rt->fib6_dst.addr;
	route->prefix_len = rt->fib6_dst.plen;
	route->tb_id = rt->fib6_table->tb6_id;
	route->attr.type = ROUTE_TYPE_IP6UC;
	route->nh.rvid = vlan;
	route->gw_ifindex = ndev->ifindex;

	if (ctrl->cfg->smac_per_route) {
		route->switch_mac = ether_addr_to_u64(ndev->dev_addr);
		route->switch_mac_id = otto_l3_switch_mac_get(ctrl, route->switch_mac);
		if (route->switch_mac_id < 0)
			dev_err(ctrl->dev, "no switch MAC entry free for %pM, %pI6c/%d stays in software\n",
				ndev->dev_addr, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	}

	if (ctrl->cfg->set_router_mac) {
		u64 mac = ether_addr_to_u64(ndev->dev_addr);

		if (otto_l3_router_mac_get(ctrl, ndev))
			goto out_failed;

		route->nh.if_id = otto_l3_alloc_egress_intf(ctrl, mac, vlan, ROUTE_MTU_ID);
		if (route->nh.if_id < 0)
			goto out_failed;
	}

	route->f6i = rt;
	fib6_info_hold(rt);

	/* Until the gateway answers, a shorter prefix in hardware would still
	 * forward this destination. The route takes its row now, trapping to
	 * the CPU, which resolves the gateway. otto_l3_port_gw_resolve() for a
	 * gateway already resolved, otherwise otto_l3_nexthop_update() once it
	 * answers, turns the row into a forwarding one and reports the offload.
	 * The next hop index stays zero until then, as on any row that traps.
	 */
	route->attr.action = ROUTE_ACT_TRAP2CPU;
	route->attr.valid = true;
	route->row = otto_l3_route_place(ctrl, route);
	if (route->row < 0) {
		fib6_info_hw_flags_set(&init_net, rt, false, false, true);
	} else {
		ctrl->cfg->route_write(ctrl, route->row, route);
		fib6_info_hw_flags_set(&init_net, rt, false, true, false);
	}

	otto_l3_port_gw_resolve(ctrl, route, ndev, &nd_tbl, gw);

	return 0;

not_offloaded:
	/* A replace is also how the kernel says a programmed route is gone, so
	 * this is where a destination stops being forwarded by hardware.
	 */
	if (dropped)
		dev_info(ctrl->dev, "route %pI6c/%d is no longer offloaded\n",
			 &rt->fib6_dst.addr, rt->fib6_dst.plen);

	/* A shorter prefix in hardware would still match this destination and
	 * forward it, whatever this route says - a blackhole or a gateway
	 * the switch cannot reach. A row of its own traps it to the CPU, which
	 * routes it as the kernel does. The default route gets none: that row
	 * would match every destination.
	 */
	if (rt->fib6_dst.plen && rt->fib6_type != RTN_MULTICAST)
		return otto_l3_fib_trap_v6(ctrl, rt, members);

	return 0;

out_failed:
	/* As on the IPv4 side: with no entry of its own the destination is
	 * answered by whatever shorter prefix sits above it, so it gets a
	 * trapping row rather than nothing.
	 */
	if (route)
		otto_l3_route_teardown(ctrl, route);

	err = otto_l3_fib_trap_v6(ctrl, rt, members);

	/* The trap helper reports nothing. The offload did fail, and the route
	 * traps only if the helper could place its row.
	 */
	fib6_info_hw_flags_set(&init_net, rt, false, !err, true);

	return err;
}

static int otto_l3_fib_del_v6(struct otto_l3_ctrl *ctrl, struct fib6_entry_notifier_info *info,
			      unsigned int members)
{
	struct fib6_info *rt = info->rt;
	struct otto_l3_route *route;

	if (rt->fib6_type == RTN_LOCAL || rt->fib6_type == RTN_ANYCAST)
		return otto_l3_fib_del_v6_local(ctrl, rt);

	if (rt->fib6_src.plen)
		return otto_l3_fib_del_v6_src(ctrl, rt, members);

	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);

	/* A route left out of the offload holds at most the row trapping it.
	 * A multipath route keeps that row until its last member is gone: a
	 * delete names only the members that leave. The row stays while it
	 * also stands for source-specific routes.
	 */
	if (route && ipv6_addr_any(&route->gw_ip)) {
		if (route->members > members)
			route->members -= members;
		else if (otto_l3_route_has_srcs(route))
			route->members = 0;
		else
			otto_l3_route_teardown(ctrl, route);
		return 0;
	}

	if (otto_l3_fib_check_v6(ctrl, rt, members))
		return 0;

	/* Several FIB entries can share a destination and differ only in their
	 * gateway, and a delete arrives for one of them with its sibling count
	 * already cleared, so the gateway is what says whether this is the
	 * route that was programmed.
	 */
	if (!route || !ipv6_addr_equal(&route->gw_ip, &rt->fib6_nh->fib_nh_gw6)) {
		/* Most IPv6 routes are never offloaded, so this is the ordinary
		 * case rather than a failure.
		 */
		dev_dbg(ctrl->dev, "no route %pI6c/%d via %pI6c\n",
			&rt->fib6_dst.addr, rt->fib6_dst.plen,
			&rt->fib6_nh->fib_nh_gw6);
		return 0;
	}

	otto_l3_route_teardown(ctrl, route);

	return 0;
}

/* A dscp selector the rule was given explicitly, 0 included, is kept in the
 * family's own part of the rule, which only the family's callbacks see; its
 * fill callback reports one as FRA_DSCP. A rule that cannot be read out counts
 * as having one.
 */
static bool otto_l3_rule_dscp(struct fib_rules_ops *ops, struct fib_rule *rule)
{
	struct fib_rule_hdr *frh;
	struct sk_buff *skb;
	bool dscp = true;

	skb = alloc_skb(sizeof(*frh) + ops->nlmsg_payload(rule), GFP_KERNEL);
	if (!skb)
		return true;

	frh = skb_put_zero(skb, sizeof(*frh));
	if (!ops->fill(rule, skb, frh))
		dscp = nla_find((struct nlattr *)(frh + 1), skb->len - sizeof(*frh), FRA_DSCP);

	consume_skb(skb);

	return dscp;
}

static bool otto_l3_rule_default(struct fib_rules_ops *ops, struct fib_rule *rule,
				 int family)
{
	bool def = false;

	/* The kernel's own test leaves the protocol and the mark mask out */
	if (rule->ip_proto || rule->mark_mask)
		return false;
#if IS_ENABLED(CONFIG_IP_MULTIPLE_TABLES)
	if (family == AF_INET)
		def = fib4_rule_default(rule);
#endif
#if IS_REACHABLE(CONFIG_IPV6) && IS_ENABLED(CONFIG_IPV6_MULTIPLE_TABLES)
	if (family == AF_INET6)
		def = fib6_rule_default(rule);
#endif
	return def && !otto_l3_rule_dscp(ops, rule);
}

/* The switch looks a destination up in one table, so it forwards the way the
 * kernel does only while the kernel's lookup for a forwarded packet is the
 * local table, then main. A rule ahead of main may send the packet elsewhere,
 * and so does a main rule that is missing or takes only some packets. A rule
 * after main only sees what main has no route for, and no row forwards that
 * either. A rule that only matches what the switch sends itself never sees a
 * forwarded packet.
 */
static bool otto_l3_rules_allow(int family)
{
	struct fib_rules_ops *ops = NULL;
	struct fib_rule *rule;
	bool main_seen = false;
	u32 main_pref = 0;

#if IS_ENABLED(CONFIG_IP_MULTIPLE_TABLES)
	if (family == AF_INET)
		ops = init_net.ipv4.rules_ops;
#endif
#if IS_REACHABLE(CONFIG_IPV6) && IS_ENABLED(CONFIG_IPV6_MULTIPLE_TABLES)
	if (family == AF_INET6)
		ops = init_net.ipv6.fib6_rules_ops;
#endif
	/* Without policy routing the lookup is local, then main */
	if (!ops)
		return true;

	/* Sorted by priority, and changed only under rtnl, which is held */
	list_for_each_entry(rule, &ops->rules_list, list) {
		if (main_seen) {
			if (rule->pref == main_pref)
				return false;
			break;
		}

		if (otto_l3_rule_default(ops, rule, family)) {
			if (rule->table == RT_TABLE_MAIN) {
				main_seen = true;
				main_pref = rule->pref;
			} else if (rule->table != RT_TABLE_LOCAL) {
				return false;
			}
			continue;
		}

		if (rule->iifindex == LOOPBACK_IFINDEX && !(rule->flags & FIB_RULE_INVERT))
			continue;

		return false;
	}

	return main_seen;
}

static void otto_l3_rules_check(struct otto_l3_ctrl *ctrl, int family)
{
	u8 type = family == AF_INET6 ? ROUTE_TYPE_IP6UC : ROUTE_TYPE_IP4UC;
	bool *off = family == AF_INET6 ? &ctrl->v6_fwd_off : &ctrl->v4_fwd_off;
	struct neigh_table *tbl = &arp_tbl;
	struct otto_l3_route *r;
	struct net_device *dev;

	if (otto_l3_rules_allow(family) != *off)
		return;

	*off = !*off;
	dev_info(ctrl->dev, "%s forwarding offload %s by the policy rules\n",
		 family == AF_INET6 ? "IPv6" : "IPv4", *off ? "suspended" : "resumed");

	if (family == AF_INET6) {
		if (!IS_REACHABLE(CONFIG_IPV6))
			return;
		tbl = &nd_tbl;
	}

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->attr.type != type || !r->tb_id)
			continue;

		if (*off) {
			if (r->attr.action != ROUTE_ACT_FORWARD || otto_l3_row_frozen(ctrl, r))
				continue;
			r->attr.action = ROUTE_ACT_TRAP2CPU;
			r->attr.ttl_dec = false;
			r->attr.ttl_check = false;
			r->hw_forward = false;
			otto_l3_route_rewrite(ctrl, r);
			otto_l3_fib4_trap_report(ctrl, r);
			if (IS_REACHABLE(CONFIG_IPV6) && r->f6i && r->row >= FIRST_PREFIX_ROW)
				fib6_info_hw_flags_set(&init_net, r->f6i, false, true, false);
			continue;
		}

		/* Back to forwarding the way a neighbour update brings a route
		 * back: through the gateway, if it still answers
		 */
		if (ipv6_addr_any(&r->gw_ip) ||
		    (type == ROUTE_TYPE_IP4UC && !r->gw_ip.s6_addr32[3]))
			continue;
		dev = __dev_get_by_index(&init_net, r->gw_ifindex);
		if (dev)
			otto_l3_port_gw_resolve(ctrl, r, dev, tbl, &r->gw_ip);
	}
}

/* A main route inside a local prefix that came or went decides again whether
 * it forwards, the way the policy rules bring a route back: through its
 * gateway, if it still answers.
 */
static void otto_l3_local_prefix_check(struct otto_l3_ctrl *ctrl, struct fib_notifier_info *info)
{
	struct neigh_table *tbl = &arp_tbl;
	struct fib_entry_notifier_info *fen;
	struct otto_l3_route *r;
	struct net_device *dev;
	struct fib6_info *rt;
	int len, host = 32;
	u32 tb_id;

	if (info->family == AF_INET) {
		fen = container_of(info, struct fib_entry_notifier_info, info);
		tb_id = fen->tb_id;
		len = fen->dst_len;
	} else {
		if (!IS_REACHABLE(CONFIG_IPV6))
			return;
		rt = container_of(info, struct fib6_entry_notifier_info, info)->rt;
		tb_id = rt->fib6_table->tb6_id;
		len = rt->fib6_dst.plen;
		host = 128;
		tbl = &nd_tbl;
	}

	if (tb_id != RT_TABLE_LOCAL || len >= host)
		return;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (!otto_l3_route_inside(r, info) || ipv6_addr_any(&r->gw_ip) ||
		    (r->attr.type == ROUTE_TYPE_IP4UC && !r->gw_ip.s6_addr32[3]))
			continue;
		dev = __dev_get_by_index(&init_net, r->gw_ifindex);
		if (dev)
			otto_l3_port_gw_resolve(ctrl, r, dev, tbl, &r->gw_ip);
	}
}

static void otto_l3_fib_event_work_do(struct work_struct *work)
{
	struct otto_l3_fib_event_work *fib_work =
		container_of(work, struct otto_l3_fib_event_work, work);
	struct otto_l3_ctrl *ctrl = fib_work->ctrl;
	struct fib_rule *rule;
	int err;

	/* Protect internal structures from changes */
	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	dev_dbg(ctrl->dev, "doing work, event %ld\n", fib_work->event);
	switch (fib_work->event) {
	case FIB_EVENT_ENTRY_ADD:
	case FIB_EVENT_ENTRY_REPLACE:
	case FIB_EVENT_ENTRY_APPEND:
		err = otto_l3_fib_add_v4(ctrl, &fib_work->fen_info);
		/* A route the driver will not take is not a failure, and it
		 * says so with -ENODEV or -EOPNOTSUPP: the destination gets a
		 * row that traps and the CPU routes it. Anything else means
		 * the hardware would not take what the driver did want.
		 */
		if (err && err != -ENODEV && err != -EOPNOTSUPP)
			dev_err(ctrl->dev, "fib_add() failed: %d\n", err);
		else if (err)
			dev_dbg(ctrl->dev, "route left to the CPU: %d\n", err);

		otto_l3_local_prefix_check(ctrl, &fib_work->fen_info.info);
		fib_info_put(fib_work->fen_info.fi);
		break;
	case FIB_EVENT_ENTRY_DEL:
		err = otto_l3_fib_del_v4(ctrl, &fib_work->fen_info);
		if (err)
			dev_err(ctrl->dev, "fib_del() failed\n");

		otto_l3_local_prefix_check(ctrl, &fib_work->fen_info.info);
		fib_info_put(fib_work->fen_info.fi);
		break;
	case FIB_EVENT_RULE_ADD:
	case FIB_EVENT_RULE_DEL:
		rule = fib_work->fr_info.rule;
		otto_l3_rules_check(ctrl, fib_work->fr_info.info.family);
		fib_rule_put(rule);
		break;
	}
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
	kfree(fib_work);
}

static void otto_l3_fib6_event_work_do(struct work_struct *work)
{
	struct otto_l3_fib_event_work *fib_work =
		container_of(work, struct otto_l3_fib_event_work, work);
	struct otto_l3_ctrl *ctrl = fib_work->ctrl;
	int err = 0;

	/* Protect internal structures from changes */
	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	switch (fib_work->event) {
	case FIB_EVENT_ENTRY_REPLACE:
	case FIB_EVENT_ENTRY_APPEND:
		err = otto_l3_fib_add_v6(ctrl, &fib_work->fen6_info, fib_work->members);
		otto_l3_local_prefix_check(ctrl, &fib_work->fen6_info.info);
		break;
	case FIB_EVENT_ENTRY_DEL:
		err = otto_l3_fib_del_v6(ctrl, &fib_work->fen6_info, fib_work->members);
		otto_l3_local_prefix_check(ctrl, &fib_work->fen6_info.info);
		break;
	}
	if (err)
		dev_err(ctrl->dev, "FIB6 event %ld failed: %d\n", fib_work->event, err);
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();

	fib6_info_release(fib_work->fen6_info.rt);
	kfree(fib_work);
}


/* The switch has a single routing table. A route from any table but these two
 * would be written to it as if the kernel looked it up for every packet.
 */
static bool otto_l3_fib_table_ok(struct otto_l3_ctrl *ctrl, unsigned long event, u32 tb_id)
{
	if (tb_id == RT_TABLE_MAIN || tb_id == RT_TABLE_LOCAL)
		return true;

	if (event != FIB_EVENT_ENTRY_DEL)
		dev_warn_ratelimited(ctrl->dev, "routes in table %u are not offloaded\n", tb_id);

	return false;
}

/* Called with rcu_read_lock() */
static int otto_l3_fib_notifier(struct notifier_block *this, unsigned long event, void *ptr)
{
	struct otto_l3_ctrl *ctrl = container_of(this, struct otto_l3_ctrl, fib_nb);
	struct otto_dsa_priv *priv = ctrl->priv;
	struct otto_l3_fib_event_work *fib_work;
	struct fib_notifier_info *info = ptr;

	if (info->family != AF_INET && info->family != AF_INET6)
		return NOTIFY_DONE;

	/* ignore FIB events for HW with missing L3 offloading implementation */
	if (!ctrl->cfg->setup)
		return NOTIFY_DONE;

	fib_work = kzalloc(sizeof(*fib_work), GFP_ATOMIC);
	if (!fib_work) {
		otto_l3_resync_request(ctrl);
		return NOTIFY_BAD;
	}

	fib_work->ctrl = ctrl;
	fib_work->event = event;

	switch (event) {
	case FIB_EVENT_ENTRY_ADD:
	case FIB_EVENT_ENTRY_REPLACE:
	case FIB_EVENT_ENTRY_APPEND:
	case FIB_EVENT_ENTRY_DEL:
		dev_dbg(ctrl->dev, "FIB_ENTRY ADD/DEL, event %ld\n", event);
		if (info->family == AF_INET) {
			struct fib_entry_notifier_info *fen_info = ptr;

			if (!otto_l3_fib_table_ok(ctrl, event, fen_info->tb_id)) {
				kfree(fib_work);
				return NOTIFY_DONE;
			}

			if (fen_info->fi->fib_nh_is_v6) {
				NL_SET_ERR_MSG_MOD(info->extack,
						   "IPv6 gateway with IPv4 route is not supported");
				kfree(fib_work);
				return notifier_from_errno(-EINVAL);
			}

			memcpy(&fib_work->fen_info, ptr, sizeof(fib_work->fen_info));
			/* Take referece on fib_info to prevent it from being
			 * freed while work is queued. Release it afterwards.
			 */
			fib_info_hold(fib_work->fen_info.fi);
			INIT_WORK(&fib_work->work, otto_l3_fib_event_work_do);
		} else if (info->family == AF_INET6 && IS_REACHABLE(CONFIG_IPV6)) {
			struct fib6_entry_notifier_info *fen6_info = ptr;

			if (!otto_l3_fib_table_ok(ctrl, event, fen6_info->rt->fib6_table->tb6_id)) {
				kfree(fib_work);
				return NOTIFY_DONE;
			}

			memcpy(&fib_work->fen6_info, ptr, sizeof(fib_work->fen6_info));
			fib6_info_hold(fib_work->fen6_info.rt);
			INIT_WORK(&fib_work->work, otto_l3_fib6_event_work_do);

			/* An add carries the route with every sibling it has by
			 * now, which only this moment still counts: the work runs
			 * later. A delete names the members that left, already
			 * unlinked from the others.
			 */
			if (event == FIB_EVENT_ENTRY_DEL)
				fib_work->members = fib_work->fen6_info.nsiblings + 1;
			else
				fib_work->members = READ_ONCE(fib_work->fen6_info.rt->fib6_nsiblings) + 1;
		} else {
			kfree(fib_work);
			return NOTIFY_DONE;
		}
		break;

	case FIB_EVENT_RULE_ADD:
	case FIB_EVENT_RULE_DEL:
		dev_dbg(ctrl->dev, "FIB_RULE ADD/DEL, event: %ld\n", event);
		memcpy(&fib_work->fr_info, ptr, sizeof(fib_work->fr_info));
		fib_rule_get(fib_work->fr_info.rule);
		INIT_WORK(&fib_work->work, otto_l3_fib_event_work_do);
		break;
	default:
		kfree(fib_work);
		return NOTIFY_DONE;
	}

	queue_work(priv->wq, &fib_work->work);

	return NOTIFY_DONE;
}

static void otto_l3_net_event_work_do(struct work_struct *work)
{
	struct otto_l3_net_event_work *net_work =
		container_of(work, struct otto_l3_net_event_work, work);

	mutex_lock(&net_work->ctrl->resource_lock);
	otto_l3_nexthop_update(net_work->ctrl, net_work->type, net_work->ifindex,
			       &net_work->gw_addr, net_work->mac, net_work->valid);
	mutex_unlock(&net_work->ctrl->resource_lock);

	kfree(net_work);
}

/* nd_tbl exists only where IPv6 is built in, or is a module this driver
 * can reach
 */
static bool otto_l3_is_nd_tbl(const struct neigh_table *tbl)
{
	return IS_REACHABLE(CONFIG_IPV6) && tbl == &nd_tbl;
}

static int otto_l3_netevent_notifier(struct notifier_block *this, unsigned long event, void *ptr)
{
	struct otto_l3_ctrl *ctrl = container_of(this, struct otto_l3_ctrl, ne_nb);
	struct otto_dsa_priv *priv = ctrl->priv;
	struct otto_l3_net_event_work *net_work;
	struct neighbour *n = ptr;
	struct net_device *dev;
	int port;

	switch (event) {
	case NETEVENT_NEIGH_UPDATE:
		/* ignore events for HW with missing L3 offloading implementation */
		if (!ctrl->cfg->setup)
			return NOTIFY_DONE;

		if (n->tbl != &arp_tbl && !otto_l3_is_nd_tbl(n->tbl))
			return NOTIFY_DONE;

		dev = n->dev;

		/* Every route here comes from init_net, the only namespace the FIB
		 * notifier follows, and an ifindex is only unique within one
		 */
		if (!net_eq(dev_net(dev), &init_net))
			return NOTIFY_DONE;

		port = otto_l3_port_dev_lower_find(dev, ctrl);
		if (port < 0) {
			dev_dbg(ctrl->dev, "Neighbour not on a switch port, not updating\n");
			return NOTIFY_DONE;
		}

		net_work = kzalloc(sizeof(*net_work), GFP_ATOMIC);
		if (!net_work) {
			otto_l3_resync_request(ctrl);
			return NOTIFY_BAD;
		}

		INIT_WORK(&net_work->work, otto_l3_net_event_work_do);
		net_work->ctrl = ctrl;

		/* A neighbour taken out of the table is marked dead, and keeps a
		 * NUD_VALID state if it had one
		 */
		read_lock_bh(&n->lock);
		net_work->valid = (n->nud_state & NUD_VALID) && !n->dead;
		net_work->mac = ether_addr_to_u64(n->ha);
		read_unlock_bh(&n->lock);
		net_work->ifindex = dev->ifindex;
		if (n->tbl == &arp_tbl) {
			ipv6_addr_set_v4mapped(*(__be32 *)n->primary_key,
					       &net_work->gw_addr);
			net_work->type = ROUTE_TYPE_IP4UC;
		} else {
			net_work->gw_addr = *(struct in6_addr *)n->primary_key;
			net_work->type = ROUTE_TYPE_IP6UC;
		}

		dev_dbg(ctrl->dev, "updating neighbour on port %d, mac %016llx\n",
			port, net_work->mac);
		queue_work(priv->wq, &net_work->work);
		break;
	}

	return NOTIFY_DONE;
}

/* debugfs dump of the RTL930x L3 route tables (realtek_otto_l3/routes,
 * realtek_otto_l3/clear_route_hits). Requested on issue #25129; RTL930x
 * only, since the other families' L3 tables have different layouts and are
 * not decoded here.
 *
 * Both tables are reached through OTTO_REG_9300_1, the same access register
 * as every other L3 table, so only one of the two is ever held at a time
 * (otto_table_acquire() takes a mutex per register, not per table).
 *
 * Rows are decoded by otto_l3_930x_host_route_decode() and
 * otto_l3_930x_route_decode(), the decoders the route readers use.
 */

static const char * const otto_l3_930x_dump_type_name[4] = {
	"ip4uc", "ip4mc", "ip6uc", "ip6mc",
};

/* Indexed by ROUTE_ACT_*; multicast entries never reach this, so it is only
 * ever indexed with a value produced by the unicast decoders.
 */
static const char * const otto_l3_930x_dump_action_name[4] = {
	[ROUTE_ACT_FORWARD]  = "fwd",
	[ROUTE_ACT_TRAP2CPU] = "trap",
	[ROUTE_ACT_COPY2CPU] = "copy",
	[ROUTE_ACT_DROP]     = "drop",
};

/* Rows one entry of the prefix route table covers, by type: IPv4 unicast,
 * IPv4 multicast, IPv6 unicast, IPv6 multicast. The rows behind the first
 * read back as entries of their own, so anything walking the table has to
 * step over them. The multicast pair is the Realtek GPL SDK's
 * (dal_longan_l3.h: LONGAN_L3_ROUTE_IPMC_WIDTH_IPV4 and _IPV6); nothing here
 * programs a multicast entry, and the walk has to step over one it meets all
 * the same.
 */
static const u8 otto_l3_930x_prefix_widths[] = { 1, 2, V6_PREFIX_ROWS, 8 };

/* One valid entry, where it sits and the route it holds. Multicast entries
 * (type 1 and 3) only carry what word 0 says (valid, type, hence width): no
 * field position beyond that is in this driver or in the GPL SDK excerpts it
 * was written against, so decoded stays false and the dump prints '-' for
 * the rest.
 */
struct otto_l3_930x_dump_rec {
	bool is_prefix;
	bool decoded;
	u32 addr;
	u32 idx;
	u8 width;
	struct otto_l3_route rt;
};

/* Decode a host route row already fetched into @data (words 0-4 of the
 * RTL9300_TBL_L3_HOST_ROUTE_IPMC layout). Returns false if the row is not
 * valid.
 */
static bool otto_l3_930x_dump_decode_host(const u32 *data, u32 addr,
					  struct otto_l3_930x_dump_rec *rec)
{
	memset(rec, 0, sizeof(*rec));
	rec->decoded = otto_l3_930x_host_route_decode(data, &rec->rt);
	if (!rec->rt.attr.valid)
		return false;

	rec->addr = addr;
	rec->idx = (addr / 8) * 6 + (addr % 8);
	rec->width = otto_l3_930x_slot_widths[rec->rt.attr.type];
	if (rec->decoded)
		rec->rt.prefix_len = rec->rt.attr.type == ROUTE_TYPE_IP4UC ? 32 : 128;

	return true;
}

/* Decode a prefix route row already fetched into @data (words 0-10 of the
 * RTL9300_TBL_L3_PREFIX_ROUTE_IPMC layout). Returns false if not valid.
 */
static bool otto_l3_930x_dump_decode_prefix(const u32 *data, u32 addr,
					    struct otto_l3_930x_dump_rec *rec)
{
	memset(rec, 0, sizeof(*rec));
	rec->decoded = otto_l3_930x_route_decode(data, &rec->rt);
	if (!rec->rt.attr.valid)
		return false;

	rec->is_prefix = true;
	rec->addr = addr;
	rec->idx = addr;
	rec->width = otto_l3_930x_prefix_widths[rec->rt.attr.type];

	return true;
}

static const char *otto_l3_930x_dump_ttl_label(bool dec, bool chk)
{
	if (dec && chk)
		return "chk,dec";
	if (chk)
		return "chk";
	if (dec)
		return "dec";
	return "-";
}

static void otto_l3_930x_dump_print(struct seq_file *m, const struct otto_l3_930x_dump_rec *r)
{
	char nh_id[8] = "-", dst_null[8] = "-", ttl[8] = "-", qos[8] = "-";
	char hash[8] = "-", slot[8] = "-", hit[8] = "-", action[8] = "-";
	char dest[INET6_ADDRSTRLEN + sizeof("/128")] = "-";

	if (!r->is_prefix) {
		snprintf(hash, sizeof(hash), "%u", (r->addr >> 3) & 0x1ff);
		snprintf(slot, sizeof(slot), "%u", r->addr & 7);
	}

	if (r->decoded) {
		const struct otto_l3_route *rt = &r->rt;

		snprintf(hit, sizeof(hit), "%d", rt->attr.hit);
		snprintf(action, sizeof(action), "%s",
			 otto_l3_930x_dump_action_name[rt->attr.action]);
		snprintf(nh_id, sizeof(nh_id), "%u", rt->nh.id);
		snprintf(dst_null, sizeof(dst_null), "%d", rt->attr.dst_null);
		snprintf(ttl, sizeof(ttl), "%s",
			 otto_l3_930x_dump_ttl_label(rt->attr.ttl_dec, rt->attr.ttl_check));
		if (rt->attr.qos_as)
			snprintf(qos, sizeof(qos), "%u", rt->attr.qos_prio);

		if (rt->attr.type == ROUTE_TYPE_IP6UC)
			snprintf(dest, sizeof(dest), "%pI6c/%d", &rt->dst_ip6, rt->prefix_len);
		else
			snprintf(dest, sizeof(dest), "%pI4/%d", &rt->dst_ip, rt->prefix_len);
	}

	seq_printf(m, "%-7s%5u 0x%04x %4s %4s %5u 1 %-6s%4s %-48s %-7s%5s %4s %-8s %s\n",
		   r->is_prefix ? "prefix" : "host", r->idx, r->addr, hash, slot, r->width,
		   otto_l3_930x_dump_type_name[r->rt.attr.type], hit, dest, action, nh_id, dst_null,
		   ttl, qos);
}

/* Sweep both tables in one call. A per-row seq_file iterator cannot do this
 * safely: seq_read_iter() advances the position past a row and then skips
 * its show() whenever the output buffer fills, which loses that row for good
 * because the position no longer identifies it. single_open() renders the
 * whole dump in one pass.
 */
static int otto_l3_930x_dump_show(struct seq_file *m, void *v)
{
	struct otto_l3_ctrl *ctrl = m->private;
	struct otto_l3_930x_dump_rec rec;
	unsigned int mc_seen = 0;
	u32 prefix_data[20];
	u32 host_data[11];
	unsigned int n;
	int handle;
	int rows;
	u32 addr;

	seq_puts(m, "TABLE    IDX   ADDR HASH SLOT WIDTH V TYPE   HIT DESTINATION                                      ACTION NH_ID NULL TTL      QOS\n");

	rows = otto_table_rows(RTL9300_TBL_L3_HOST_ROUTE_IPMC);
	if (rows < 0)
		return rows;

	handle = otto_table_acquire(RTL9300_TBL_L3_HOST_ROUTE_IPMC);
	if (handle < 0)
		return handle;

	for (addr = 0, n = 0; addr < rows; n++) {
		if (!(n % 64))
			cond_resched();

		if ((addr & 7) >= 6) { /* unused address, no logical slot maps here */
			addr++;
			continue;
		}

		__otto_table_read(handle, addr, &host_data);
		if (!otto_l3_930x_dump_decode_host(host_data, addr, &rec)) {
			addr++;
			continue;
		}

		if (!rec.decoded)
			mc_seen++;

		otto_l3_930x_dump_print(m, &rec);
		addr += rec.width;
	}

	otto_table_release(handle);

	rows = otto_table_rows(RTL9300_TBL_L3_PREFIX_ROUTE_IPMC);
	if (rows < 0)
		return rows;

	handle = otto_table_acquire(RTL9300_TBL_L3_PREFIX_ROUTE_IPMC);
	if (handle < 0)
		return handle;

	for (addr = 0, n = 0; addr < rows; n++) {
		if (!(n % 64))
			cond_resched();

		__otto_table_read(handle, addr, &prefix_data);
		if (!otto_l3_930x_dump_decode_prefix(prefix_data, addr, &rec)) {
			addr++;
			continue;
		}

		if (!rec.decoded)
			mc_seen++;

		otto_l3_930x_dump_print(m, &rec);
		addr += rec.width;
	}

	otto_table_release(handle);

	/* Report once per read, not once per attempt: seq_file re-runs show()
	 * on a larger buffer until the whole dump fits, and only the run that
	 * fits has not overflowed.
	 */
	if (mc_seen && !seq_has_overflowed(m))
		dev_notice(ctrl->dev,
			   "routes: %u multicast entries printed as type only, field layout not implemented\n",
			   mc_seen);

	return 0;
}

static int otto_l3_930x_route_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, otto_l3_930x_dump_show, inode->i_private);
}

static const struct file_operations otto_l3_930x_route_fops = {
	.owner   = THIS_MODULE,
	.open    = otto_l3_930x_route_open,
	.read    = seq_read,
	.llseek  = seq_lseek,
	.release = single_release,
};

/* The chain a routed packet follows once the route table has matched. The next
 * hop names both halves of what the packet becomes: a DMAC entry in the L2
 * table, which carries the destination MAC and the port it leaves by, and an
 * egress interface, which carries the VLAN it is sent into and the source MAC
 * it is sent with. A route that matches and still does not forward is broken at
 * one of these, and none of it can be read back anywhere else.
 */
static int otto_l3_930x_nexthop_show(struct seq_file *m, void *v)
{
	struct otto_l3_ctrl *ctrl = m->private;
	struct otto_dsa_priv *priv = ctrl->priv;
	int rows;

	seq_puts(m,
		 "NH_ID DMAC_IDX INTF  VID SMAC              V NH STATIC TRK PORT MAC               RVID NH_RID\n");

	rows = otto_table_rows(RTL9300_TBL_L3_NEXTHOP);
	if (rows < 0)
		return rows;

	for (int idx = 0; idx < rows; idx++) {
		struct otto_l2_entry e = {};
		struct otto_l3_intf egr = {};
		u16 dmac_idx, intf;
		u8 smac[ETH_ALEN];
		u64 sa;

		if (!(idx % 64))
			cond_resched();

		ctrl->cfg->get_nexthop(ctrl, idx, &dmac_idx, &intf);
		if (!dmac_idx && !intf)
			continue;

		ctrl->cfg->get_egress_intf(ctrl, intf, &egr);
		if (ctrl->cfg->get_smac(ctrl, egr.smac_idx, &sa)) {
			seq_printf(m, "%5d %8d %4d %4d %17s", idx, dmac_idx, intf, egr.vid, "-");
		} else {
			u64_to_ether_addr(sa, smac);
			seq_printf(m, "%5d %8d %4d %4d %pM", idx, dmac_idx, intf, egr.vid, smac);
		}

		/* The field also carries the three values that name an action
		 * instead of an entry, and they are all above the table.
		 */
		if (dmac_idx >= priv->l2_rows) {
			seq_printf(m, " %s\n",
				   dmac_idx == 0x7fff ? "drop" :
				   dmac_idx == 0x7ffe ? "trap to CPU" :
				   dmac_idx == 0x7ffd ? "trap to master CPU" :
				   "out of the L2 table");
			continue;
		}

		otto_l2_read(priv, dmac_idx, &e);
		if (!e.valid) {
			seq_puts(m, " 0  -      -   -    -                 -    -      -\n");
			continue;
		}

		seq_printf(m, " %d %2d %6d %3d %4d %pM %4d %6d\n",
			   e.valid, e.next_hop, e.is_static, e.is_trunk, e.port,
			   e.mac, e.rvid, e.nh_route_id);
	}

	return 0;
}

static int otto_l3_930x_nexthop_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, otto_l3_930x_nexthop_show, inode->i_private);
}

static const struct file_operations otto_l3_930x_nexthop_fops = {
	.owner   = THIS_MODULE,
	.open    = otto_l3_930x_nexthop_open,
	.read    = seq_read,
	.llseek  = seq_lseek,
	.release = single_release,
};

/* The L3 termination endpoints: only a frame whose destination MAC matches a
 * valid entry here reaches the route tables, and the action of that entry
 * decides what becomes of it. Print every valid entry decoded and raw.
 */
static int otto_l3_930x_router_mac_dump(struct otto_l3_ctrl *ctrl, struct seq_file *s)
{
	u32 data[7];
	u8 mac[ETH_ALEN], mask[ETH_ALEN];
	int err = 0;

	for (int row = 0; row < MAX_ROUTER_MACS; row++) {
		err = otto_table_read(RTL9300_TBL_L3_ROUTER_MAC, row, &data);
		if (err) {
			seq_printf(s, "router_mac %d read_error %d\n", row, err);
			break;
		}
		if (!(data[0] & BIT(20)))
			continue;
		u64_to_ether_addr(((u64)(data[1] & 0xffff) << 32) | data[2], mac);
		u64_to_ether_addr(((u64)(data[4] & 0xffff) << 32) | data[5], mask);
		seq_printf(s, "router_mac %d mac %pM mask %pM action %u port_type %u ",
			   row, mac, mask, data[6] & 7, !!(data[0] & BIT(19)));
		seq_printf(s, "port %u port_type_mask %u port_mask %02x vid %u vid_mask %03x raw",
			   (data[0] >> 13) & 0x3f, !!(data[3] & BIT(19)),
			   (data[3] >> 13) & 0x3f, data[0] & 0xfff, data[3] & 0xfff);
		for (unsigned int i = 0; i < ARRAY_SIZE(data); i++)
			seq_printf(s, " %08x", data[i]);
		seq_putc(s, '\n');
	}
	return err;
}

/* Every router MAC update holds the register lock */
static int otto_l3_router_mac_show(struct seq_file *m, void *v)
{
	struct otto_l3_ctrl *ctrl = m->private;
	int err;

	mutex_lock(ctrl->lock);
	err = ctrl->cfg->router_mac_dump(ctrl, m);
	mutex_unlock(ctrl->lock);
	return err;
}
DEFINE_SHOW_ATTRIBUTE(otto_l3_router_mac);

/* Clear the HIT bit of every valid unicast entry in the host route table by
 * read-modify-write. Read through the unicast view so the write covers the
 * entry and nothing else, the way the vendor SDK rewrites it through its own
 * typed setter. Multicast entries are left untouched: their HIT bit position
 * is not verified, and they do not fit this view anyway.
 *
 * Step by the width of the entry, not by one address: the allocator reserves
 * width consecutive slots per entry and only the first is ever written, so
 * what the others read back is not a defined entry. Decoding one and writing
 * it back would put that content into a slot reserved for a real entry.
 */
static int otto_l3_930x_clear_hit_host(unsigned int *cleared, unsigned int *skipped_mc)
{
	struct otto_l3_930x_dump_rec rec;
	u32 data[5];
	int handle;
	int rows;
	u32 addr;

	rows = otto_table_rows(RTL9300_TBL_L3_HOST_ROUTE_IPUC);
	if (rows < 0)
		return rows;

	handle = otto_table_acquire(RTL9300_TBL_L3_HOST_ROUTE_IPUC);
	if (handle < 0)
		return handle;

	for (addr = 0; addr < rows;) {
		if ((addr & 7) >= 6) {
			addr++;
			continue;
		}

		__otto_table_read(handle, addr, &data);
		if (!otto_l3_930x_dump_decode_host(data, addr, &rec)) {
			addr++;
			continue;
		}

		if (!rec.decoded) {
			(*skipped_mc)++;
		} else if (rec.rt.attr.hit) {
			data[0] &= ~BIT(20);
			__otto_table_write(handle, addr, &data);
			(*cleared)++;
		}

		addr += rec.width;
	}

	otto_table_release(handle);

	return 0;
}

/* Same as otto_l3_930x_clear_hit_host(), for the prefix route table. */
static int otto_l3_930x_clear_hit_prefix(unsigned int *cleared, unsigned int *skipped_mc)
{
	struct otto_l3_930x_dump_rec rec;
	u32 data[11];
	int handle;
	int rows;
	u32 addr;

	rows = otto_table_rows(RTL9300_TBL_L3_PREFIX_ROUTE_IPUC);
	if (rows < 0)
		return rows;

	handle = otto_table_acquire(RTL9300_TBL_L3_PREFIX_ROUTE_IPUC);
	if (handle < 0)
		return handle;

	for (addr = 0; addr < rows;) {
		__otto_table_read(handle, addr, &data);
		if (!otto_l3_930x_dump_decode_prefix(data, addr, &rec)) {
			addr++;
			continue;
		}

		if (!rec.decoded) {
			(*skipped_mc)++;
		} else if (rec.rt.attr.hit) {
			data[10] &= ~BIT(22);
			__otto_table_write(handle, addr, &data);
			(*cleared)++;
		}

		addr += rec.width;
	}

	otto_table_release(handle);

	return 0;
}

static ssize_t otto_l3_930x_clear_hit_write(struct file *filp, const char __user *buf,
					    size_t count, loff_t *ppos)
{
	struct otto_l3_ctrl *ctrl = filp->private_data;
	unsigned int cleared = 0, skipped_mc = 0;
	int err;

	if (*ppos)
		return -EINVAL;

	err = otto_l3_930x_clear_hit_host(&cleared, &skipped_mc);
	if (!err)
		err = otto_l3_930x_clear_hit_prefix(&cleared, &skipped_mc);
	if (err) {
		dev_err(ctrl->dev, "clear_route_hits: could not take the table: %d\n", err);
		return err;
	}

	dev_info(ctrl->dev, "clear_route_hits: cleared %u entries\n", cleared);
	if (skipped_mc)
		dev_notice(ctrl->dev,
			   "clear_route_hits: left %u multicast entries untouched, HIT bit position not implemented\n",
			   skipped_mc);

	return count;
}

static const struct file_operations otto_l3_930x_clear_hit_fops = {
	.owner = THIS_MODULE,
	.open  = simple_open,
	.write = otto_l3_930x_clear_hit_write,
};

/* An RTL839x routes through PIE rules: each one matches a destination prefix
 * and forwards to the L2 entry of its gateway, and that entry names the
 * ROUTING table row holding the gateway MAC. A rule that traps redirects to the
 * CPU port instead.
 */
static int otto_l3_839x_route_show(struct seq_file *m, void *v)
{
	struct otto_l3_ctrl *ctrl = m->private;
	struct otto_dsa_priv *priv = ctrl->priv;
	int rows = RTL839X_PIE_L3_RULES;

	seq_puts(m,
		 " PIE DESTINATION                                      L2_IDX V NH PORT MAC               RVID ROUTE GATEWAY           MAC_ID  PACKETS\n");

	for (int idx = 0; idx < rows; idx++) {
		char dst[INET6_ADDRSTRLEN + sizeof("/128")];
		struct otto_l2_entry e = {};
		struct otto_l3_dmac dmac;
		struct pie_rule pr;
		u8 gw[ETH_ALEN];

		if (!(idx % 64))
			cond_resched();

		otto_pie_839x_l3_rule_read(priv, idx, &pr);
		if (!pr.valid || !pr.fwd_sel || (pr.fwd_act != PIE_ACT_ROUTE_UC &&
						 pr.fwd_act != PIE_ACT_REDIRECT_TO_PORT))
			continue;

		if (pr.is_ipv6)
			snprintf(dst, sizeof(dst), "%pI6c/%d", &pr.dip6,
				 otto_l3_930x_mask6_len(&pr.dip6_m));
		else
			snprintf(dst, sizeof(dst), "%pI4/%d", &pr.dip, inet_mask_len(pr.dip_m));

		if (pr.fwd_act == PIE_ACT_REDIRECT_TO_PORT) {
			seq_printf(m, "%4d %-48s   trap", RTL839X_PIE_L3_FIRST + idx, dst);
			seq_puts(m, " -  -    -                 -    -     -                 -      -");
			goto packets;
		}

		seq_printf(m, "%4d %-48s %6d", RTL839X_PIE_L3_FIRST + idx, dst, pr.fwd_data);

		otto_l2_read(priv, pr.fwd_data, &e);
		if (!e.valid) {
			seq_puts(m, " 0  -    -                 -    -     -                 -      -");
		} else {
			seq_printf(m, " %d %2d %4d %pM %4d", e.valid, e.next_hop, e.port, e.mac, e.rvid);

			if (e.next_hop && ctrl->cfg->get_dmac(ctrl, e.nh_route_id, &dmac)) {
				seq_printf(m, " %5d %17s %6s", e.nh_route_id, "-", "-");
			} else if (e.next_hop) {
				u64_to_ether_addr(dmac.mac, gw);
				seq_printf(m, " %5d %pM %6d", e.nh_route_id, gw, dmac.smac_id);
			} else {
				seq_puts(m, "     -                 -      -");
			}
		}

packets:
		if (pr.log_sel)
			seq_printf(m, " %8u\n", priv->r->packet_cntr_read(priv, pr.log_data));
		else
			seq_puts(m, "        -\n");
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(otto_l3_839x_route);

static void otto_l3_dbgfs_remove(void *data)
{
	debugfs_remove_recursive(data);
}

#define OTTO_L3_DBG_ROOT_DIR	"realtek_otto_l3"

/* A second switch would find the name taken and log the warning below
 * rather than share the tree, since the directory is tied to @dev's
 * devm lifetime.
 */
static struct dentry *otto_l3_dbgfs_root(struct otto_l3_ctrl *ctrl)
{
	struct device *dev = ctrl->dev;
	struct dentry *root;

	root = debugfs_create_dir(OTTO_L3_DBG_ROOT_DIR, NULL);
	if (IS_ERR(root)) {
		/* -ENODEV is a kernel built without debugfs, not a failure */
		if (PTR_ERR(root) != -ENODEV)
			dev_warn(dev, "could not create %s debugfs directory\n",
				 OTTO_L3_DBG_ROOT_DIR);
		return NULL;
	}

	if (devm_add_action_or_reset(dev, otto_l3_dbgfs_remove, root))
		return NULL;

	return root;
}

static void otto_l3_839x_dbgfs_init(struct otto_l3_ctrl *ctrl)
{
	struct dentry *root = otto_l3_dbgfs_root(ctrl);

	if (root)
		debugfs_create_file("routes", 0400, root, ctrl, &otto_l3_839x_route_fops);
}

static void otto_l3_930x_dbgfs_init(struct otto_l3_ctrl *ctrl)
{
	struct dentry *root = otto_l3_dbgfs_root(ctrl);

	if (!root)
		return;

	debugfs_create_file("routes", 0400, root, ctrl, &otto_l3_930x_route_fops);
	debugfs_create_file("nexthops", 0400, root, ctrl, &otto_l3_930x_nexthop_fops);
	debugfs_create_file("router_macs", 0400, root, ctrl, &otto_l3_router_mac_fops);
	debugfs_create_file("clear_route_hits", 0200, root, ctrl, &otto_l3_930x_clear_hit_fops);
}

const struct otto_l3_config otto_l3_838x_cfg = {
	.route_write = otto_l3_838x_route_write,
};

const struct otto_l3_config otto_l3_839x_cfg = {
	.smac_per_route = true,
	.get_dmac = otto_l3_839x_get_dmac,
	.set_dmac = otto_l3_839x_set_dmac,
	.get_smac = otto_l3_839x_get_smac,
	.set_smac = otto_l3_839x_set_smac,
	.route_rows_move = otto_l3_839x_route_rows_move,
	.v6_slot_to_row = otto_l3_839x_v6_slot_to_row,
	.v6_row_to_slot = otto_l3_839x_v6_row_to_slot,
	.route_matches = otto_l3_839x_route_matches,
	.route_write = otto_l3_839x_route_write,
	.setup = otto_l3_839x_setup,
	.dbgfs_init = otto_l3_839x_dbgfs_init,
};

const struct otto_l3_config otto_l3_930x_cfg = {
	.use_l3_tables = true,
	.find_slot = otto_l3_930x_find_slot,
	.get_egress_intf = otto_l3_930x_get_egress_intf,
	.get_smac = otto_l3_930x_get_smac,
	.set_smac = otto_l3_930x_set_smac,
	.get_dmac = otto_l3_930x_get_dmac,
	.set_dmac = otto_l3_930x_set_dmac,
	.set_egress_intf = otto_l3_930x_set_egress_intf,
	.host_route_write = otto_l3_930x_host_route_write,
	.get_router_mac = otto_l3_930x_get_router_mac,
	.set_router_mac = otto_l3_930x_set_router_mac,
	.get_nexthop = otto_l3_930x_get_nexthop,
	.set_nexthop = otto_l3_930x_set_nexthop,
	.route_lookup_hw = otto_l3_930x_route_lookup_hw,
	.route_rows_move = otto_l3_930x_route_rows_move,
	.v6_slot_to_row = otto_l3_930x_v6_slot_to_row,
	.v6_row_to_slot = otto_l3_930x_v6_row_to_slot,
	.route_matches = otto_l3_930x_route_matches,
	.route_write = otto_l3_930x_route_write,
	.setup = otto_l3_930x_setup,
	.dbgfs_init = otto_l3_930x_dbgfs_init,
	.router_mac_dump = otto_l3_930x_router_mac_dump,
};

/* The RTL931x L3 block. These addresses, the sizes of the register arrays and
 * the table descriptors in otto_table.c come from the Realtek GPL SDK's own
 * metadata rather than from its code: rtk_mango_reg_list[] and
 * rtk_mango_table_list[] describe every register and table as plain data. The
 * same extraction run against rtk_longan_reg_list[] reproduces all eleven
 * RTL930x addresses defined above, which is what says it is being read right.
 */
#define RTL931X_L3_IP_ROUTE_CTRL		0xf000
#define RTL931X_L3_HOST_TBL_CTRL		0xf004
#define RTL931X_L3_IPUC_ROUTE_CTRL		0xf008
#define RTL931X_L3_IP6UC_ROUTE_CTRL		0xf00c
#define RTL931X_L3_INTF_IP_MTU(i)		(0xf1e0 + ((i) << 2))
#define RTL931X_L3_INTF_IP6_MTU(i)		(0xf220 + ((i) << 2))

/* Entries in each MTU table. The RTL930x holds two MTUs per register and has
 * eight; the RTL931x has one per register and sixteen.
 */
#define RTL931X_L3_INTF_MTUS			16

/* The MTU itself is 14 bits of its register, not 16: the rest is the reserved
 * field above it, which every one of them reads as zero.
 */
#define RTL931X_L3_MTU_MASK			0x3fff

/* The RTL931x L3 block.
 *
 * It routes with the same set of tables as the RTL930x but a different
 * interface model, so none of the accessors below is a copy of its RTL930x
 * counterpart:
 *
 *  - one index names a row in BOTH L3_IGR_INTF and L3_EGR_INTF. The ingress
 *    row carries the per-interface routing enables and the VRF the route
 *    entries are compared against, the egress row the VID and source MAC, so
 *    allocating an interface writes both halves.
 *  - the source MAC sits in the egress interface row itself rather than in a
 *    separate table reached through an index, so an interface's source MAC
 *    index is the interface's own index.
 *  - L3_ROUTER_MAC matches on the interface index, not on the VLAN.
 *  - an ingress VLAN reaches its interface through VLAN table field 4.
 *  - there is no DMAC table: a next hop names an L2 row, and that row carries
 *    the gateway MAC inline, which is why .set_dmac stays unset.
 *
 * Field offsets are the SDK's own numbering - a bit position counted from the
 * least significant bit of the LAST word of a row - which is why the
 * accessors go through otto_l3_931x_fset()/fget() instead of open-coded
 * shifts, and why a field is named once as an offset and a width.
 *
 * Confirmed on an S1300WP: a prefix route forwards, with the source MAC
 * replaced by the interface's and the destination by the gateway's.
 *
 * Unicast only, v4 and v6. An IPv6 prefix entry spans three CONSECUTIVE rows,
 * the same shape as on the RTL930x, but it takes three accesses rather than
 * one: this prefix table is 6 words wide against the RTL930x's 11, too narrow
 * for a 128 bit address and its mask, so row N goes through
 * L3_PREFIX_ROUTE_IPUC - an IPv6 entry's first row IS the IPv4 layout, and
 * carries the VRF, the action and the next hop - while N+1 and N+2 go through
 * _IP6UC_1 and _2, three views of one table picked by what the row holds. The
 * address and mask are cut 4, 6 and 6 bytes across the three.
 *
 * One limitation, deliberate:
 *  - multicast is not offloaded. An IPMC entry is two rows and an IP6MC one
 *    six, through their own views, and neither is implemented or tested.
 *  - the VLAN to interface mapping lives in a row vlan.c owns, and the two
 *    agree: struct otto_vlan_info carries if_id, otto_vlan_931x_tables_read()
 *    and otto_vlan_931x_set_tagged() decode and re-encode the same bits this
 *    writes, and the VLAN add and delete paths read-modify-write through them
 *    under the same priv->reg_mutex this holds. So the mapping survives VLAN
 *    reconfiguration and the two writers are serialised. The one path that
 *    clears it is otto_vlan_setup(), which runs once at switch probe before
 *    any L3 interface exists.
 */

/* A field of a row, as an offset and a width. Named once and passed as a
 * single macro argument, so a call site reads as the field it touches.
 */

/* L3_EGR_INTF, 4 words */
#define RTL931X_EGR_VID			116, 12
#define RTL931X_EGR_MAC			68, 48
#define RTL931X_EGR_MTU4		64, 4
#define RTL931X_EGR_MTU6		60, 4
#define RTL931X_EGR_TTL_SCOPE		52, 8
#define RTL931X_EGR_HL_SCOPE		44, 8
#define RTL931X_EGR_ICMP4_REDIRECT	41, 3
#define RTL931X_EGR_ICMP6_REDIRECT	38, 3
#define RTL931X_EGR_PBR4_REDIRECT	35, 3
#define RTL931X_EGR_PBR6_REDIRECT	32, 3

/* L3_IGR_INTF, 2 words. An interface routes only the families its ingress row
 * enables, and dal_mango_l3_intf_create() leaves the row zero apart from the
 * VRF, so without them an interface exists and does not route. Setting them is
 * what the vendor application does straight after creating an interface, and
 * only on this chip: inos_ifksdk.ko, HalL3AddIterfaceOfAll(), behind
 * hsl_931x_chip_sdk_get(), calling rtk_l3_intfCtrl_set() with control types 1
 * and 3. The RTL930x has no equivalent call, which is why there was nothing to
 * carry over from otto_l3_930x_setup().
 *
 * Those two are not the two unicast families. That firmware does not route
 * IPv6 at all - it never enables IPv6 unicast globally, and the single IPv6
 * symbol it imports is an L2 multicast one - so neither type it sets can be an
 * IPv6 enable. Control type n is bit 56 - n, and the four are the families in
 * pairs: IPv4 unicast, IPv6 unicast, IPv4 multicast, IPv6 multicast. The
 * vendor's 1 and 3 are then the two IPv4 families, which is what it routes.
 * Measured: with type 2 clear an IPv6 route matches and no frame leaves, with
 * it set the frame forwards, and type 4 makes no difference either way. So the
 * driver sets the two unicast enables and leaves multicast alone, having no
 * multicast routes to offload.
 */
#define RTL931X_IGR_VRF			56, 8
#define RTL931X_IGR_IP4UC_ROUTE_EN	55, 1
#define RTL931X_IGR_IP6UC_ROUTE_EN	54, 1

/* L3_ROUTER_MAC, 5 words. A TCAM: every key comes with a mask, a read gives
 * back a don't-care bit as zero, and so a row is only ever written whole.
 *
 * Its mask block is NOT simply the fields below the keys. The keys fill bits
 * 93..159 and their masks mirror them contiguously at 21..86 - 48 + 10 + 7 + 1
 * bits, in the same order - which puts the port type's mask at bit 86. The two
 * one bit fields at 92 and 91 are further keys, masked from bits 20 and 19,
 * and the SDK writes all four as zero. Taking the first field below the keys
 * for the port type's mask lands on one of those instead, which reads back
 * consistently and compares nothing. The pairing is f1<->f7, f2<->f8, f3<->f9,
 * f4<->f10, confirmed against the struct offsets _dal_mango_l3_macEntry_set()
 * writes each field from.
 *
 * The action here is not encoded like a route's. This field takes the SDK's
 * identity action list, where 1 is DROP and 2 is TRAP2CPU, while a route entry
 * takes [0, 2, 3, 1], which is what ROUTE_ACT_* matches. Both agree on 0 for
 * FORWARD and the generic code only ever asks for FORWARD, so nothing is
 * mis-encoded today - but ROUTE_ACT_TRAP2CPU written here would mean DROP.
 */
#define RTL931X_RMAC_VALID		159, 1
#define RTL931X_RMAC_PTYPE		158, 1
#define RTL931X_RMAC_PORT		151, 7
#define RTL931X_RMAC_INTF		141, 10
#define RTL931X_RMAC_MAC		93, 48
#define RTL931X_RMAC_PTYPE_MASK		86, 1
#define RTL931X_RMAC_PORT_MASK		79, 7
#define RTL931X_RMAC_INTF_MASK		69, 10
#define RTL931X_RMAC_MAC_MASK		21, 48
#define RTL931X_RMAC_ACTION		12, 3

/* L3_NEXTHOP, 1 word */
#define RTL931X_NH_L2_ID		16, 16
#define RTL931X_NH_INTF			6, 10

/* VLAN, 4 words: the interface an ingress VLAN routes through, the field
 * dal_mango_vlan_intfId_set() writes.
 */
#define RTL931X_VLAN_INTF_ID		52, 10

/* The VRF every interface and every route uses. The route entries compare it
 * against the ingress interface's with a full mask, as the vendor does, so the
 * two have to agree; nothing here offers more than one.
 */
#define RTL931X_L3_VRF			0

/* The SDK never uses interface 0: rtk_l3_intfCtrl_set() refuses it outright,
 * and a VLAN row naming no interface reads as zero, so an interface there
 * would catch every VLAN that has not been mapped. The driver's interface
 * indices therefore start at hardware interface 1.
 */
#define RTL931X_L3_INTF_ROW(idx)	((idx) + 1)

/* Set a field in a table row held as @words big endian words, where bit 0 is
 * the least significant bit of the last word, which is how the SDK counts.
 * One bit at a time: the fields straddle words and nothing here is hot.
 */
static void otto_l3_931x_fset(u32 *data, int words, u16 lsb, u16 len, u64 val)
{
	for (u16 i = 0; i < len; i++) {
		u16 bit = lsb + i;
		int w = words - 1 - bit / 32;

		/* A field that does not fit the row it is named for is a wrong
		 * offset or width in the tables above, transcribed by hand, and
		 * a quietly dropped bit there is a route the hardware matches
		 * on something else. Say so rather than write part of it.
		 */
		if (WARN_ONCE(w < 0, "otto_l3: bit %u of a field is past a %d word row\n",
			      bit, words))
			return;
		if (val & BIT_ULL(i))
			data[w] |= BIT(bit % 32);
		else
			data[w] &= ~BIT(bit % 32);
	}
}

/* The same field, read back out of @data */
static u64 otto_l3_931x_fget(const u32 *data, int words, u16 lsb, u16 len)
{
	u64 val = 0;

	for (u16 i = 0; i < len; i++) {
		u16 bit = lsb + i;
		int w = words - 1 - bit / 32;

		if (WARN_ONCE(w < 0, "otto_l3: bit %u of a field is past a %d word row\n",
			      bit, words))
			return val;
		if (data[w] & BIT(bit % 32))
			val |= BIT_ULL(i);
	}

	return val;
}

/* Point an ingress VLAN at the interface it routes through. Only that field of
 * the row is touched, because the row belongs to vlan.c.
 */
static int otto_l3_931x_vlan_intf_set(struct otto_l3_ctrl *ctrl, u16 vid, int row)
{
	u32 data[4];
	int err;

	/* A device that is not a VLAN device is offered as VLAN 0, and VLAN row
	 * 0 is reserved - otto_vlan_setup() keeps it for itself and every
	 * port's initial PVID names it, so pointing it at an interface would
	 * aim every untagged frame on the switch at that one. Such a device
	 * routes through the default ingress interface instead, which setup()
	 * enables for exactly this.
	 */
	if (!vid)
		return 0;

	err = otto_table_read(RTL9310_TBL_VLAN, vid, &data);
	if (err)
		return err;

	otto_l3_931x_fset(data, 4, RTL931X_VLAN_INTF_ID, row);

	return otto_table_write(RTL9310_TBL_VLAN, vid, &data);
}

/* Give up a VLAN's mapping, but only while it is still this interface's. Two
 * interfaces can carry the same VID - otto_l3_alloc_egress_intf() reuses one
 * only when the source MAC, the VLAN and the MTU all match - and the VLAN row
 * names whichever of them wrote it last. Releasing it without looking would
 * leave that VID's routed ingress traffic on interface 0, which is the default
 * ingress interface and not what the frame should be routed by.
 */
static int otto_l3_931x_vlan_intf_clear(struct otto_l3_ctrl *ctrl, u16 vid, int row)
{
	u32 data[4];
	int err;

	if (!vid)
		return 0;

	err = otto_table_read(RTL9310_TBL_VLAN, vid, &data);
	if (err)
		return err;

	if (otto_l3_931x_fget(data, 4, RTL931X_VLAN_INTF_ID) != row)
		return 0;

	otto_l3_931x_fset(data, 4, RTL931X_VLAN_INTF_ID, 0);

	return otto_table_write(RTL9310_TBL_VLAN, vid, &data);
}

static void otto_l3_931x_get_egress_intf(struct otto_l3_ctrl *ctrl, int idx,
					 struct otto_l3_intf *intf)
{
	u32 data[4];

	memset(intf, 0, sizeof(*intf));
	if (otto_table_read(RTL9310_TBL_L3_EGR_INTF, RTL931X_L3_INTF_ROW(idx), &data))
		return;

	intf->vid = otto_l3_931x_fget(data, 4, RTL931X_EGR_VID);
	intf->ip4_mtu_id = otto_l3_931x_fget(data, 4, RTL931X_EGR_MTU4);
	intf->ip6_mtu_id = otto_l3_931x_fget(data, 4, RTL931X_EGR_MTU6);
	intf->ttl_scope = otto_l3_931x_fget(data, 4, RTL931X_EGR_TTL_SCOPE);
	intf->hl_scope = otto_l3_931x_fget(data, 4, RTL931X_EGR_HL_SCOPE);
	intf->ip4_icmp_redirect = otto_l3_931x_fget(data, 4, RTL931X_EGR_ICMP4_REDIRECT);
	intf->ip6_icmp_redirect = otto_l3_931x_fget(data, 4, RTL931X_EGR_ICMP6_REDIRECT);
	intf->ip4_pbr_icmp_redirect = otto_l3_931x_fget(data, 4, RTL931X_EGR_PBR4_REDIRECT);
	intf->ip6_pbr_icmp_redirect = otto_l3_931x_fget(data, 4, RTL931X_EGR_PBR6_REDIRECT);
	/* The source MAC is a field of this row, so it is reached by this index */
	intf->smac_idx = idx;
}

/* Write both halves of an interface, and the mapping that takes an ingress
 * VLAN to it. The source MAC is left as it is: otto_l3_931x_set_smac() owns
 * that field and otto_l3_alloc_egress_intf() writes it right after this.
 */
static int otto_l3_931x_set_egress_intf(struct otto_l3_ctrl *ctrl, int idx,
					struct otto_l3_intf *intf)
{
	int row = RTL931X_L3_INTF_ROW(idx);
	u32 igr[2] = {};
	u32 data[4];
	int err;

	err = otto_table_read(RTL9310_TBL_L3_EGR_INTF, row, &data);
	if (err)
		goto release;

	otto_l3_931x_fset(data, 4, RTL931X_EGR_VID, intf->vid);
	otto_l3_931x_fset(data, 4, RTL931X_EGR_MTU4, intf->ip4_mtu_id);
	otto_l3_931x_fset(data, 4, RTL931X_EGR_MTU6, intf->ip6_mtu_id);

	/* The TTL and hop limit scopes and the four redirect actions are left
	 * at zero rather than taking the values otto_l3_alloc_egress_intf()
	 * asks for, which are the RTL930x's.
	 *
	 * Those six fields are the one part of this row whose meaning is
	 * inferred: the SDK metadata gives their offsets and widths, and which
	 * is which comes from two 8 bit fields and four 3 bit fields appearing
	 * in the same descending order as on the RTL930x, not from anything
	 * read out of the SDK's code. Writing a guessed action into the wrong
	 * field could drop or trap a frame that should be forwarded.
	 *
	 * Zero is both the safe value and the proven one. The vendor
	 * application creates an interface by calling rtk_l3_intf_t_init() and
	 * then setting the VID and the MAC and nothing else (inos_ifksdk.ko,
	 * HalL3AddIterfaceOfAll()), and the hand programmed row these fields
	 * were cleared in is the one that forwarded on an S1300WP. In a six
	 * value Realtek action list zero is also FORWARD, the benign choice.
	 *
	 * None of them is needed to route. Identify them and this comment goes
	 * away; until then the row the driver writes is the row that was
	 * measured.
	 */
	otto_l3_931x_fset(data, 4, RTL931X_EGR_TTL_SCOPE, 0);
	otto_l3_931x_fset(data, 4, RTL931X_EGR_HL_SCOPE, 0);
	otto_l3_931x_fset(data, 4, RTL931X_EGR_ICMP4_REDIRECT, 0);
	otto_l3_931x_fset(data, 4, RTL931X_EGR_ICMP6_REDIRECT, 0);
	otto_l3_931x_fset(data, 4, RTL931X_EGR_PBR4_REDIRECT, 0);
	otto_l3_931x_fset(data, 4, RTL931X_EGR_PBR6_REDIRECT, 0);

	err = otto_table_write(RTL9310_TBL_L3_EGR_INTF, row, &data);
	if (err)
		goto release;

	otto_l3_931x_fset(igr, 2, RTL931X_IGR_VRF, RTL931X_L3_VRF);
	otto_l3_931x_fset(igr, 2, RTL931X_IGR_IP4UC_ROUTE_EN, 1);
	otto_l3_931x_fset(igr, 2, RTL931X_IGR_IP6UC_ROUTE_EN, 1);

	err = otto_table_write(RTL9310_TBL_L3_IGR_INTF, row, &igr);
	if (err)
		goto release;

	err = otto_l3_931x_vlan_intf_set(ctrl, intf->vid, row);
	if (err)
		goto release;

	return 0;

release:
	/* An interface is three writes - egress row, ingress row, VLAN mapping
	 * - and any of them failing leaves one that cannot route. Clear what
	 * went in so no half programmed row is left behind, and report, so the
	 * allocator leaves the index free rather than marking it taken with a
	 * source MAC.
	 */
	dev_err(ctrl->dev, "interface %d for VLAN %d not programmed: %d\n",
		idx, intf->vid, err);
	memset(data, 0, sizeof(data));
	otto_table_write(RTL9310_TBL_L3_EGR_INTF, row, &data);
	memset(igr, 0, sizeof(igr));
	otto_table_write(RTL9310_TBL_L3_IGR_INTF, row, &igr);
	otto_l3_931x_vlan_intf_clear(ctrl, intf->vid, row);

	return err;
}

/* The source MAC of an interface, a field of its egress row */
static int otto_l3_931x_get_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac)
{
	u32 data[4];
	int err;

	err = otto_table_read(RTL9310_TBL_L3_EGR_INTF, RTL931X_L3_INTF_ROW(idx), &data);
	if (err)
		return err;

	*mac = otto_l3_931x_fget(data, 4, RTL931X_EGR_MAC);

	return 0;
}

static int otto_l3_931x_set_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac)
{
	int row = RTL931X_L3_INTF_ROW(idx);
	u32 data[4];
	int err;

	err = otto_table_read(RTL9310_TBL_L3_EGR_INTF, row, &data);
	if (err)
		return err;

	/* A zero source MAC is how otto_l3_intf_put() releases an interface and
	 * how otto_l3_alloc_egress_intf() recognises a free one, so it is also
	 * the only notice this chip gets that the other two halves have to go.
	 * Leaving them would keep the old VLAN routing through a row about to
	 * be handed to another VLAN with another source MAC.
	 */
	if (!mac) {
		u16 vid = otto_l3_931x_fget(data, 4, RTL931X_EGR_VID);
		u32 igr[2] = {};

		if (otto_table_write(RTL9310_TBL_L3_IGR_INTF, row, &igr))
			dev_err(ctrl->dev, "ingress interface %d not cleared\n", idx);
		if (otto_l3_931x_vlan_intf_clear(ctrl, vid, row))
			dev_err(ctrl->dev, "VLAN %d still names interface %d\n",
				vid, idx);
	}

	otto_l3_931x_fset(data, 4, RTL931X_EGR_MAC, mac);

	return otto_table_write(RTL9310_TBL_L3_EGR_INTF, row, &data);
}

/* A router MAC entry: the MACs a frame has to be addressed to for the routing
 * lookup to run on it.
 *
 * vid and vid_mask carry the L3 INTERFACE index here, not a VLAN, because that
 * is what the field matches on this chip. The generic code only ever asks for
 * any VLAN - value and mask both zero - which is also any interface, and a
 * rewrite round-trips whatever a read gave back, so no VLAN id is ever
 * compared against an interface index.
 */
static void otto_l3_931x_get_router_mac(struct otto_l3_ctrl *ctrl, u32 idx,
					struct otto_l3_router_mac *m)
{
	u32 data[5];

	memset(m, 0, sizeof(*m));
	if (otto_table_read(RTL9310_TBL_L3_ROUTER_MAC, idx, &data))
		return;

	m->valid = otto_l3_931x_fget(data, 5, RTL931X_RMAC_VALID);
	if (!m->valid)
		return;

	m->p_type = otto_l3_931x_fget(data, 5, RTL931X_RMAC_PTYPE);
	m->p_mask = otto_l3_931x_fget(data, 5, RTL931X_RMAC_PTYPE_MASK);
	m->p_id = otto_l3_931x_fget(data, 5, RTL931X_RMAC_PORT);
	m->p_id_mask = otto_l3_931x_fget(data, 5, RTL931X_RMAC_PORT_MASK);
	m->vid = otto_l3_931x_fget(data, 5, RTL931X_RMAC_INTF);
	m->vid_mask = otto_l3_931x_fget(data, 5, RTL931X_RMAC_INTF_MASK);
	m->mac = otto_l3_931x_fget(data, 5, RTL931X_RMAC_MAC);
	m->mac_mask = otto_l3_931x_fget(data, 5, RTL931X_RMAC_MAC_MASK);
	m->action = otto_l3_931x_fget(data, 5, RTL931X_RMAC_ACTION);
}

static void otto_l3_931x_set_router_mac(struct otto_l3_ctrl *ctrl, u32 idx,
					struct otto_l3_router_mac *m)
{
	u32 data[5] = {};
	int err;

	/* Built from zero and written in one access: this is a TCAM, so setting
	 * a key and then its mask would read the key back as zeros in between
	 * and write those zeros out again, leaving an entry that matches
	 * nothing and routes nothing.
	 *
	 * Each key goes in masked. A bit the mask does not select is a
	 * don't-care the hardware ignores, so this changes no match - but the
	 * generic code asks for "any port" as port 0x3f with a zero mask, and
	 * leaving that value in the row would make it differ from the row that
	 * was measured forwarding on an S1300WP over bits nothing compares.
	 * Masking keeps what the driver writes identical to what was proven.
	 */
	otto_l3_931x_fset(data, 5, RTL931X_RMAC_VALID, m->valid);
	otto_l3_931x_fset(data, 5, RTL931X_RMAC_PTYPE, m->p_type && m->p_mask);
	otto_l3_931x_fset(data, 5, RTL931X_RMAC_PTYPE_MASK, m->p_mask);
	otto_l3_931x_fset(data, 5, RTL931X_RMAC_PORT, m->p_id & m->p_id_mask);
	otto_l3_931x_fset(data, 5, RTL931X_RMAC_PORT_MASK, m->p_id_mask);
	otto_l3_931x_fset(data, 5, RTL931X_RMAC_INTF, m->vid & m->vid_mask);
	otto_l3_931x_fset(data, 5, RTL931X_RMAC_INTF_MASK, m->vid_mask);
	otto_l3_931x_fset(data, 5, RTL931X_RMAC_MAC, m->mac & m->mac_mask);
	otto_l3_931x_fset(data, 5, RTL931X_RMAC_MAC_MASK, m->mac_mask);
	otto_l3_931x_fset(data, 5, RTL931X_RMAC_ACTION, m->action);

	dev_dbg(ctrl->dev, "router MAC %d: %08x %08x %08x %08x %08x\n", idx,
		data[0], data[1], data[2], data[3], data[4]);

	err = otto_table_write(RTL9310_TBL_L3_ROUTER_MAC, idx, &data);
	if (err)
		dev_err(ctrl->dev, "router MAC %d not written: %d\n", idx, err);
}

/* The L2 row a next hop forwards through, and the interface it leaves by.
 * There is no DMAC table on this chip: @dmac_id is an L2 row, or one of the
 * reserved values 0xffff drop, 0xfffe trap to CPU, 0xfffd trap to the master
 * CPU and 0xfffc unresolved.
 *
 * There is no matching reader. Hardware interface 0 is the fallback ingress
 * and not an interface the driver allocates, so it has no driver index to map
 * back to, and a getter that cannot invert its setter is a trap - the one in
 * the router MAC table cost a long debugging detour. Nothing in the generic
 * code calls .get_nexthop, so none is provided.
 */
static int otto_l3_931x_set_nexthop(struct otto_l3_ctrl *ctrl, int idx,
				    u16 dmac_id, u16 interface)
{
	u32 v = 0;
	int err;

	otto_l3_931x_fset(&v, 1, RTL931X_NH_L2_ID, dmac_id);
	otto_l3_931x_fset(&v, 1, RTL931X_NH_INTF, RTL931X_L3_INTF_ROW(interface));

	dev_dbg(ctrl->dev, "next hop %d: L2 row %d out of interface %d: %08x\n",
		idx, dmac_id, interface, v);

	err = otto_table_write(RTL9310_TBL_L3_NEXTHOP, idx, &v);
	if (err)
		dev_err(ctrl->dev, "next hop %d not written: %d\n", idx, err);

	return err;
}

/* L3_PREFIX_ROUTE_IPUC, 6 words, a TCAM like the router MAC table. The values
 * written into each field are the vendor's, read out of the struct
 * dal_mango_l3_route_add() fills and mapped through the table_field_set()
 * calls of __dal_mango_l3_routeEntry_set().
 */
#define RTL931X_RT_VALID		191, 1
#define RTL931X_RT_FORMAT		190, 1
#define RTL931X_RT_TYPE			188, 2
#define RTL931X_RT_VRF			180, 8
#define RTL931X_RT_DIP			148, 32
#define RTL931X_RT_FORMAT_MASK		138, 1
#define RTL931X_RT_TYPE_MASK		136, 2
#define RTL931X_RT_VRF_MASK		128, 8
#define RTL931X_RT_DIP_MASK		96, 32
#define RTL931X_RT_HOST_ROUTE		86, 1
#define RTL931X_RT_DEFAULT_ROUTE	85, 1
#define RTL931X_RT_ACTION		81, 3
#define RTL931X_RT_ECMP			80, 1
#define RTL931X_RT_NEXTHOP		67, 13
#define RTL931X_RT_TTL_DEC		66, 1
#define RTL931X_RT_TTL_CHECK		65, 1
/* Set by the hardware when the row matches, and held until something writes it
 * back clear - which is how the RTL930x clears its own. Measured on an
 * S1300WP: it latches on a forwarding match, a write of zero clears it, and
 * traffic sets it again. The two addresses in every eight the table does not
 * implement also read it set, so it means nothing on a row never written.
 */
#define RTL931X_RT_HIT			27, 1

/* The second and third row of an IPv6 unicast prefix entry. They hold nothing
 * but a validity key and 48 bits each of address and mask extension: the row
 * at N+1 carries bytes 4..9 of each and the one at N+2 bytes 10..15, the first
 * four bytes being in the IPv4-shaped row at N.
 *
 * The SDK describes them as a narrower four word view of the same table, and
 * that view's bit b IS this six word row's bit b + 64 - both number a field
 * from the last word of the row, so four fewer words shifts every offset by
 * two words. Which is why the view's validity key, format selector and type
 * land exactly on RTL931X_RT_VALID, RT_FORMAT and RT_TYPE, as a TCAM needs
 * them to: whatever format a row is in, the selector that says so has to sit
 * in a fixed place. So the only fields an extension row needs of its own are
 * the two wide ones, and it is written through the ordinary six word view -
 * which matters, because a four word write would drive only four of the six
 * data registers of a window that reads and writes through the same six, and
 * commit the other two holding whatever the previous access left there.
 */
#define RTL931X_RT6_ADDR		140, 48
#define RTL931X_RT6_ADDR_MASK		88, 48

/* Both route tables implement six of every eight addresses: a row congruent to
 * 6 or 7 mod 8 refuses every write and reads back with only its last field
 * set. Row numbers in this driver are logical and this is the physical address
 * they land at, the mapping the SDK uses for the RTL930x host table and which
 * on this chip the prefix table needs as well.
 */
#define RTL931X_L3_ROUTE_ROW(r)		(((r) / 6) * 8 + ((r) % 6))

/* An IPv6 address or mask as the three rows of an entry cut it up: bytes 0..3
 * in the first, then 4..9 and 10..15. Taken a byte at a time so the order is
 * the address's own and not the host's.
 */
static u64 otto_l3_931x_v6_slice(const struct in6_addr *a, int first, int len)
{
	u64 v = 0;

	for (int i = 0; i < len; i++)
		v = (v << 8) | a->s6_addr[first + i];

	return v;
}

static void otto_l3_931x_v6_unslice(struct in6_addr *a, int first, int len, u64 v)
{
	for (int i = len - 1; i >= 0; i--) {
		a->s6_addr[first + i] = v & 0xff;
		v >>= 8;
	}
}

/* Build one extension row: its keys, and the 48 bit slice of the address and
 * of the mask that it holds.
 */
static void otto_l3_931x_v6_ext_row(u32 *data, const struct otto_l3_route *rt,
				    const struct in6_addr *addr,
				    const struct in6_addr *mask, int first)
{
	memset(data, 0, 6 * sizeof(*data));

	otto_l3_931x_fset(data, 6, RTL931X_RT_VALID, rt->attr.valid);
	otto_l3_931x_fset(data, 6, RTL931X_RT_FORMAT, 0);
	otto_l3_931x_fset(data, 6, RTL931X_RT_FORMAT_MASK, 1);
	otto_l3_931x_fset(data, 6, RTL931X_RT_TYPE, rt->attr.type);
	otto_l3_931x_fset(data, 6, RTL931X_RT_TYPE_MASK, 0x3);
	otto_l3_931x_fset(data, 6, RTL931X_RT6_ADDR,
			  otto_l3_931x_v6_slice(addr, first, 6));
	otto_l3_931x_fset(data, 6, RTL931X_RT6_ADDR_MASK,
			  otto_l3_931x_v6_slice(mask, first, 6));
}

/* Decode a prefix route row. Returns false unless it holds a valid IPv4
 * unicast route; valid is set for any row, type for any valid one.
 *
 * Must only ever be given an entry's FIRST row. An IPv6 entry's extension
 * rows carry their own validity key, and it sits on the very bits this reads
 * as RTL931X_RT_VALID, RT_FORMAT and RT_TYPE - deliberately, because a TCAM
 * needs its format selector in a fixed place. So an extension row decodes
 * here as a perfectly good IPv6 route whose address is a slice of another
 * one's. Every caller passes r->row, and there is no .route_lookup_hw to hand
 * back an arbitrary row, which is the only reason that is safe.
 *
 * Five fields are left alone. The vendor writes its flag bits 3 and 6 into the
 * one bit fields at 84 and 64, never writes the three bit field at 61 or the
 * nine bit field at 87, and which of the driver's attributes those are has not
 * been established. Nothing in this driver sets dst_null, qos_as or qos_prio,
 * so they stay clear either way, and leaving them undecoded keeps a guess out
 * of what a row is compared against.
 */
static bool otto_l3_931x_route_decode(const u32 *data, struct otto_l3_route *rt)
{
	rt->attr.valid = otto_l3_931x_fget(data, 6, RTL931X_RT_VALID);
	if (!rt->attr.valid)
		return false;

	/* The format selector is compared with a full mask on every row this
	 * driver writes, so a row in another format is not one of ours however
	 * its type bits happen to read - and type 0 is IPv4 unicast, so without
	 * this a foreign row would decode as one.
	 */
	if (otto_l3_931x_fget(data, 6, RTL931X_RT_FORMAT))
		return false;

	rt->attr.type = otto_l3_931x_fget(data, 6, RTL931X_RT_TYPE);
	if (rt->attr.type != ROUTE_TYPE_IP4UC && rt->attr.type != ROUTE_TYPE_IP6UC)
		return false;

	if (rt->attr.type == ROUTE_TYPE_IP6UC) {
		/* Only the first four bytes of the address and of the mask are
		 * in this row; otto_l3_931x_route_read() fetches the rest.
		 */
		memset(&rt->dst_ip6, 0, sizeof(rt->dst_ip6));
		otto_l3_931x_v6_unslice(&rt->dst_ip6, 0, 4,
					otto_l3_931x_fget(data, 6, RTL931X_RT_DIP));
		rt->prefix_len = otto_l3_931x_fget(data, 6, RTL931X_RT_HOST_ROUTE) ? 128 :
				 otto_l3_931x_fget(data, 6, RTL931X_RT_DEFAULT_ROUTE) ? 0 : -1;
	} else {
		rt->dst_ip = otto_l3_931x_fget(data, 6, RTL931X_RT_DIP);

		if (otto_l3_931x_fget(data, 6, RTL931X_RT_HOST_ROUTE))
			rt->prefix_len = 32;
		else if (otto_l3_931x_fget(data, 6, RTL931X_RT_DEFAULT_ROUTE))
			rt->prefix_len = 0;
		else
			rt->prefix_len = inet_mask_len(otto_l3_931x_fget(data, 6,
									RTL931X_RT_DIP_MASK));
	}

	rt->attr.action = otto_l3_931x_fget(data, 6, RTL931X_RT_ACTION);
	rt->nh.id = otto_l3_931x_fget(data, 6, RTL931X_RT_NEXTHOP);
	rt->attr.ttl_dec = otto_l3_931x_fget(data, 6, RTL931X_RT_TTL_DEC);
	rt->attr.ttl_check = otto_l3_931x_fget(data, 6, RTL931X_RT_TTL_CHECK);

	rt->attr.hit = otto_l3_931x_fget(data, 6, RTL931X_RT_HIT);

	return true;
}

/* Read a whole prefix entry at logical @row. An IPv6 one is three rows: this
 * takes the address and mask extensions out of the two above it, and the
 * prefix length from the assembled mask, which is why the decoder leaves it
 * at -1 for IPv6.
 */
static int otto_l3_931x_route_read(struct otto_l3_ctrl *ctrl, int row,
				   struct otto_l3_route *rt)
{
	struct in6_addr mask = {};
	u32 data[6];
	int err;

	err = otto_table_read(RTL9310_TBL_L3_PREFIX_ROUTE_IPUC,
			      RTL931X_L3_ROUTE_ROW(row), &data);
	if (err)
		return err;

	if (!otto_l3_931x_route_decode(data, rt))
		return 0;

	if (rt->attr.type != ROUTE_TYPE_IP6UC)
		return 1;

	otto_l3_931x_v6_unslice(&mask, 0, 4,
				otto_l3_931x_fget(data, 6, RTL931X_RT_DIP_MASK));

	for (int i = 0; i < V6_PREFIX_ROWS - 1; i++) {
		u32 x[6];

		err = otto_table_read(RTL9310_TBL_L3_PREFIX_ROUTE_IPUC,
				      RTL931X_L3_ROUTE_ROW(row + 1 + i), &x);
		if (err)
			return err;

		/* Each row of the three carries its own keys, so a triple a
		 * failed write left half rewritten is not an entry. Say so
		 * rather than hand back an address made of two routes.
		 */
		if (!otto_l3_931x_fget(x, 6, RTL931X_RT_VALID) ||
		    otto_l3_931x_fget(x, 6, RTL931X_RT_FORMAT) ||
		    otto_l3_931x_fget(x, 6, RTL931X_RT_TYPE) != rt->attr.type)
			return 0;

		otto_l3_931x_v6_unslice(&rt->dst_ip6, 4 + i * 6, 6,
					otto_l3_931x_fget(x, 6, RTL931X_RT6_ADDR));
		otto_l3_931x_v6_unslice(&mask, 4 + i * 6, 6,
					otto_l3_931x_fget(x, 6, RTL931X_RT6_ADDR_MASK));
	}

	if (rt->prefix_len < 0)
		rt->prefix_len = otto_l3_930x_mask6_len(&mask);

	return 1;
}

static int otto_l3_931x_route_matches(struct otto_l3_ctrl *ctrl, int row,
				      struct otto_l3_route *rt)
{
	struct otto_l3_route entry = {};
	int err;

	err = otto_l3_931x_route_read(ctrl, row, &entry);
	if (err < 0)
		return err;

	/* The next hop a row carries is the one its route wrote, so comparing
	 * it tells two routes for one destination apart whatever their action,
	 * as on the RTL930x. A row this driver cannot place decodes as none.
	 */
	if (!err || entry.attr.type != rt->attr.type ||
	    entry.prefix_len != rt->prefix_len || entry.nh.id != rt->nh.id)
		return 0;

	if (rt->attr.type == ROUTE_TYPE_IP6UC)
		return ipv6_addr_equal(&entry.dst_ip6, &rt->dst_ip6);

	return entry.dst_ip == rt->dst_ip;
}

/* Write a prefix route at logical row @idx, IPv4 or IPv6 unicast. */
static int otto_l3_931x_route_write(struct otto_l3_ctrl *ctrl, int idx,
				    struct otto_l3_route *rt)
{
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	bool v6 = rt->attr.type == ROUTE_TYPE_IP6UC;
	struct in6_addr mask6 = {}, dst6 = {};
	u32 data[6] = {};
	u32 dip, dip_mask, v;
	int err;

	if (rt->attr.type != ROUTE_TYPE_IP4UC && !v6) {
		dev_dbg(ctrl->dev, "route type %d not offloaded on this chip\n",
			rt->attr.type);
		return -EOPNOTSUPP;
	}

	if (v6) {
		otto_l3_930x_net6_mask(rt->prefix_len, &mask6);
		/* Masked for the same reason the IPv4 destination is: a TCAM
		 * read gives a don't-care key bit back as zero, so a row
		 * written with host bits set would not compare equal to itself
		 * read back and route_matches() would call it another route.
		 */
		for (int i = 0; i < 4; i++)
			dst6.s6_addr32[i] = rt->dst_ip6.s6_addr32[i] &
					    mask6.s6_addr32[i];
		dip = otto_l3_931x_v6_slice(&dst6, 0, 4);
		dip_mask = otto_l3_931x_v6_slice(&mask6, 0, 4);
	} else {
		dip_mask = inet_make_mask(rt->prefix_len);
		dip = rt->dst_ip & dip_mask;
	}

	dev_dbg(ctrl->dev, "route row %d: %s valid %d action %d next hop %d\n",
		idx, otto_l3_route_dst(rt, dst, sizeof(dst)), rt->attr.valid,
		rt->attr.action, rt->nh.id);

	/* Written whole, in one access: a TCAM read gives back a don't-care bit
	 * as zero, so setting a key and then its mask erases the key.
	 */
	otto_l3_931x_fset(data, 6, RTL931X_RT_VALID, rt->attr.valid);

	/* The three keys the vendor compares with a full mask, and their
	 * values: entry format 0, entry type, and the single VRF.
	 */
	otto_l3_931x_fset(data, 6, RTL931X_RT_FORMAT, 0);
	otto_l3_931x_fset(data, 6, RTL931X_RT_FORMAT_MASK, 1);
	otto_l3_931x_fset(data, 6, RTL931X_RT_TYPE, rt->attr.type);
	otto_l3_931x_fset(data, 6, RTL931X_RT_TYPE_MASK, 0x3);
	otto_l3_931x_fset(data, 6, RTL931X_RT_VRF, RTL931X_L3_VRF);
	otto_l3_931x_fset(data, 6, RTL931X_RT_VRF_MASK, 0xff);

	/* Masked, like the keys above. A FIB destination arrives masked
	 * already, so this changes no match, but it keeps a row the driver
	 * writes identical to one it would write back from a decoded row.
	 * For IPv6 these are the first four bytes; the rest go in the two
	 * extension rows below.
	 */
	otto_l3_931x_fset(data, 6, RTL931X_RT_DIP, dip);
	otto_l3_931x_fset(data, 6, RTL931X_RT_DIP_MASK, dip_mask);

	/* A full length prefix and a default route are flagged rather than
	 * left to the mask, which is how the vendor writes them
	 */
	otto_l3_931x_fset(data, 6, RTL931X_RT_HOST_ROUTE,
			  rt->prefix_len == (v6 ? 128 : 32));
	otto_l3_931x_fset(data, 6, RTL931X_RT_DEFAULT_ROUTE, rt->prefix_len == 0);

	otto_l3_931x_fset(data, 6, RTL931X_RT_ACTION, rt->attr.action);
	otto_l3_931x_fset(data, 6, RTL931X_RT_ECMP, 0);
	otto_l3_931x_fset(data, 6, RTL931X_RT_NEXTHOP, rt->nh.id);
	otto_l3_931x_fset(data, 6, RTL931X_RT_TTL_DEC, rt->attr.ttl_dec);
	otto_l3_931x_fset(data, 6, RTL931X_RT_TTL_CHECK, rt->attr.ttl_check);
	otto_l3_931x_fset(data, 6, RTL931X_RT_HIT, rt->attr.hit);

	if (!v6) {
		err = otto_table_write(RTL9310_TBL_L3_PREFIX_ROUTE_IPUC,
				       RTL931X_L3_ROUTE_ROW(idx), &data);
		goto out;
	}

	/* The row at idx is the one an entry is matched on, so the other two
	 * are only ever live while it is valid. Clear it first, whatever this
	 * write is for: the row need not be free beforehand - a placement
	 * shifts the block and leaves a stale but still valid copy of its
	 * neighbour exactly here - so without this, a failure between the two
	 * extension writes would leave three valid rows holding one new
	 * address slice and two old ones, an entry for a destination that
	 * exists nowhere, forwarding to whatever next hop the stale row names.
	 */
	v = data[0];
	data[0] = 0;
	err = otto_table_write(RTL9310_TBL_L3_PREFIX_ROUTE_IPUC,
			       RTL931X_L3_ROUTE_ROW(idx), &data);
	data[0] = v;
	if (err)
		goto out;

	for (int i = 0; i < V6_PREFIX_ROWS - 1; i++) {
		u32 x[6];

		otto_l3_931x_v6_ext_row(x, rt, &dst6, &mask6, 4 + i * 6);
		err = otto_table_write(RTL9310_TBL_L3_PREFIX_ROUTE_IPUC,
				       RTL931X_L3_ROUTE_ROW(idx + 1 + i), &x);
		if (err)
			goto out;
	}

	/* and last the row that makes the entry match at all */
	if (rt->attr.valid)
		err = otto_table_write(RTL9310_TBL_L3_PREFIX_ROUTE_IPUC,
				       RTL931X_L3_ROUTE_ROW(idx), &data);
out:
	/* No caller looks at this, and for IPv6 a failure part way through
	 * leaves rows the driver believes it owns, so say so here.
	 */
	if (err)
		dev_err(ctrl->dev, "route row %d not written for %s: %d\n", idx,
			otto_l3_route_dst(rt, dst, sizeof(dst)), err);

	return err;
}

/* Move @count prefix route rows from logical @src to logical @dst. The rows
 * are copied as they are rather than re-encoded, for the reasons
 * otto_l3_930x_route_rows_move() gives. The hardware has an engine for this -
 * L3_ENTRY_MV_CTRL and L3_ENTRY_MV_PARAM, which is what the vendor drives -
 * but a copy through the table interface needs no new protocol and is what the
 * RTL930x does. Returns -EAGAIN when no row was written and the table is as it
 * was, and -EIO when the block may be half shifted.
 */
static int otto_l3_931x_route_rows_move(struct otto_l3_ctrl *ctrl, int dst,
					int src, int count)
{
	int handle, err = 0;
	u32 data[6];

	handle = otto_table_acquire(RTL9310_TBL_L3_PREFIX_ROUTE_IPUC);
	if (handle < 0) {
		dev_err(ctrl->dev, "cannot move prefix route rows: %d\n", handle);
		return -EAGAIN;
	}

	/* The ranges overlap by one row per insertion or removal, so the copy
	 * runs away from the direction of travel.
	 */
	for (int n = 0; n < count; n++) {
		int i = dst > src ? count - 1 - n : n;
		bool unread;

		err = __otto_table_read(handle, RTL931X_L3_ROUTE_ROW(src + i), &data);
		unread = err;
		if (!err)
			err = __otto_table_write(handle, RTL931X_L3_ROUTE_ROW(dst + i),
						 &data);
		if (err) {
			dev_err(ctrl->dev, "prefix route row %d not moved to %d: %d\n",
				src + i, dst + i, err);
			err = unread && !n ? -EAGAIN : -EIO;
			break;
		}
	}

	otto_table_release(handle);

	return err;
}

/* The three rows of an IPv6 entry have to be PHYSICALLY consecutive, and six
 * of every eight addresses are implemented, so a triple may not straddle a
 * group. In logical row numbers a group is six rows, physically consecutive
 * within itself, which leaves two places per group for a triple: offsets 0 and
 * 3. The IPv6 entries run downwards from the top of the table against the IPv4
 * ones running up, as on the RTL930x, so slot 0 is the highest triple that
 * fits and the first row of the last whole group is the top of it.
 *
 * Restricting a triple to offset 0 or 3 is this driver's choice, not the
 * vendor's: dal_mango_l3_route_add places them densely, three rows at a time
 * from the top with no alignment, so the hardware wants three consecutive
 * addresses and nothing more. Six of every eight addresses existing is what
 * the step-1 read-only dump measured on this silicon, and under that the
 * alignment is what keeps a triple's three rows consecutive.
 *
 * The row this reports is the BOTTOM of a triple, which the IPv4 bound check
 * in otto_l3_route_place() depends on: it compares the deepest IPv6 slot's row
 * against the highest row IPv4 would reach, and a triple runs upwards from
 * what is reported here.
 */
#define RTL931X_V6_ROWS_PER_GROUP	6
#define RTL931X_FIRST_V6_ROW		(((MAX_ROUTES / RTL931X_V6_ROWS_PER_GROUP) - 1) * \
					 RTL931X_V6_ROWS_PER_GROUP + V6_PREFIX_ROWS)

static int otto_l3_931x_v6_slot_to_row(struct otto_l3_ctrl *ctrl, int slot)
{
	return RTL931X_FIRST_V6_ROW - (slot / 2) * RTL931X_V6_ROWS_PER_GROUP -
	       (slot % 2) * V6_PREFIX_ROWS;
}

static int otto_l3_931x_v6_row_to_slot(struct otto_l3_ctrl *ctrl, int row)
{
	return 2 * ((RTL931X_FIRST_V6_ROW - row) / RTL931X_V6_ROWS_PER_GROUP) +
	       (row % RTL931X_V6_ROWS_PER_GROUP ? 0 : 1);
}

/* L3_HOST_ROUTE_IPUC, 4 words. The exact match half of the routing lookup: a
 * hash table rather than a TCAM, so there are no mask fields and a row is an
 * ordinary read-modify-write. Its tail is the same sub-structure as the prefix
 * table's, which is what pins the meanings - in the vendor's internal entry the
 * two sit 0x60 apart, host +0x5c..+0x7c against prefix +0xbc..+0xdc.
 *
 * Against the RTL930x host entry: the VRF and the format selector are part of
 * the key here, the destination is not at the bottom of the row, the action is
 * three bits rather than two and the next hop thirteen rather than eleven,
 * there is an ECMP select bit between them, and the hit bit sits far below
 * everything else because the row shares it with the other formats it can hold.
 */
#define RTL931X_HR_VALID		127, 1
#define RTL931X_HR_FORMAT		126, 1
#define RTL931X_HR_TYPE			124, 2
#define RTL931X_HR_VRF			116, 8
#define RTL931X_HR_DIP			84, 32
#define RTL931X_HR_DST_NULL		74, 1
#define RTL931X_HR_ACTION		71, 3
#define RTL931X_HR_ECMP			70, 1
#define RTL931X_HR_NEXTHOP		57, 13
#define RTL931X_HR_TTL_DEC		56, 1
#define RTL931X_HR_TTL_CHECK		55, 1
#define RTL931X_HR_QOS_AS		54, 1
#define RTL931X_HR_QOS_PRIO		51, 3
#define RTL931X_HR_HIT			15, 1

/* Buckets in one of the two hash tables, and rows in one bucket. The SDK's
 * 12288 entries are 2 * 1024 * 6, which is what says the hash is ten bits wide
 * here where the RTL930x uses nine. The table descriptor counts the addresses
 * those entries sit at, six of every eight, so it reads 16384.
 */
#define RTL931X_HOST_BUCKETS		1024
#define RTL931X_HOST_SLOTS		6

/* Logical row of a slot, the index _dal_mango_l3_hostEntry_alloc() hands back:
 * physical is (table << 13 | bucket << 3 | slot) and the table implements six
 * of every eight addresses, so the logical index collapses to this.
 */
#define RTL931X_HOST_ROW(tbl, bucket, slot) \
	((((tbl) * RTL931X_HOST_BUCKETS) + (bucket)) * RTL931X_HOST_SLOTS + (slot))

/* One row of the exact match table. @idx is a logical row, the index the
 * vendor allocator hands back; the table implements six addresses in every
 * eight like the prefix table, so it goes through the same mapping.
 *
 * Not a TCAM, so unlike a route row this one carries no masks and could be
 * written a field at a time. It is still written whole, because a host entry
 * is only ever placed in a free slot or cleared out of its own.
 */
static int otto_l3_931x_host_row_write(struct otto_l3_ctrl *ctrl, int idx,
				       struct otto_l3_route *rt)
{
	u32 data[4] = {};

	if (rt->attr.type != ROUTE_TYPE_IP4UC) {
		dev_dbg(ctrl->dev, "host route type %d not offloaded on this chip\n",
			rt->attr.type);
		return -EOPNOTSUPP;
	}

	otto_l3_931x_fset(data, 4, RTL931X_HR_VALID, rt->attr.valid);

	/* The three the lookup compares besides the destination: entry format
	 * 0, entry type, and the single VRF. All three are part of the key
	 * here, so all three are part of what the hash is taken over.
	 */
	otto_l3_931x_fset(data, 4, RTL931X_HR_FORMAT, 0);
	otto_l3_931x_fset(data, 4, RTL931X_HR_TYPE, rt->attr.type);
	otto_l3_931x_fset(data, 4, RTL931X_HR_VRF, RTL931X_L3_VRF);
	otto_l3_931x_fset(data, 4, RTL931X_HR_DIP, rt->dst_ip);

	otto_l3_931x_fset(data, 4, RTL931X_HR_DST_NULL, rt->attr.dst_null);
	otto_l3_931x_fset(data, 4, RTL931X_HR_ACTION, rt->attr.action);
	otto_l3_931x_fset(data, 4, RTL931X_HR_ECMP, 0);
	otto_l3_931x_fset(data, 4, RTL931X_HR_NEXTHOP, rt->nh.id);
	otto_l3_931x_fset(data, 4, RTL931X_HR_TTL_DEC, rt->attr.ttl_dec);
	otto_l3_931x_fset(data, 4, RTL931X_HR_TTL_CHECK, rt->attr.ttl_check);
	otto_l3_931x_fset(data, 4, RTL931X_HR_QOS_AS, rt->attr.qos_as);
	otto_l3_931x_fset(data, 4, RTL931X_HR_QOS_PRIO, rt->attr.qos_prio);
	otto_l3_931x_fset(data, 4, RTL931X_HR_HIT, rt->attr.hit);

	return otto_table_write(RTL9310_TBL_L3_HOST_ROUTE_IPUC,
				RTL931X_L3_ROUTE_ROW(idx), &data);
}

/* What one row of the exact match table holds */
struct otto_l3_931x_host_row {
	bool valid;
	u8 type;
	u32 dip;
	bool hit;
};

static int otto_l3_931x_host_row_read(struct otto_l3_ctrl *ctrl, int idx,
				      struct otto_l3_931x_host_row *h)
{
	u32 data[4];
	int err;

	err = otto_table_read(RTL9310_TBL_L3_HOST_ROUTE_IPUC,
			      RTL931X_L3_ROUTE_ROW(idx), &data);
	if (err)
		return err;

	h->valid = otto_l3_931x_fget(data, 4, RTL931X_HR_VALID);
	h->type = otto_l3_931x_fget(data, 4, RTL931X_HR_TYPE);
	h->dip = otto_l3_931x_fget(data, 4, RTL931X_HR_DIP);
	h->hit = otto_l3_931x_fget(data, 4, RTL931X_HR_HIT);

	return 0;
}

/* The bucket the hardware picks for a destination: the address folded into ten
 * bit groups from the bottom and XORed together, which is the RTL930x's hash
 * widened from nine bits to ten. The VRF plays no part at VRF 0, the only one
 * this driver uses.
 *
 * Measured on an S1300WP rather than read off the vendor code, which folds four
 * words of its own host structure and chops two of them at different bit
 * offsets - one bitstream in ten bit groups, not something to take apart field
 * by field. Instead one destination is written into slot 0 of all 1024 buckets
 * of table 0, so that whichever bucket the lookup picks it finds the entry
 * there and latches that row's hit bit, and the bucket is read back. Filling
 * every bucket is what takes the hash out of the experiment: the only thing the
 * answer can depend on is which bucket was chosen.
 *
 * Against a base of 10.88.88.5, which hashes to 694, flipping one address bit
 * gives that bit's contribution to the hash. All 32 were measured and every one
 * came back as 1 << (bit % 10), which is this fold and no other.
 */
static u32 otto_l3_931x_host_hash4(u32 dip)
{
	return (dip & 0x3ff) ^ ((dip >> 10) & 0x3ff) ^ ((dip >> 20) & 0x3ff) ^
	       (dip >> 30);
}

/* The row a host route belongs in: the one already holding it when @must_exist,
 * otherwise a free one in its bucket. Negative when the bucket is full, which
 * leaves the route to the prefix table or to the CPU.
 *
 * Table 0 only. There are two, and the vendor gives them different hash
 * algorithms - L3_HOST_TBL_CTRL bit 2 clear for this one, bit 3 set for the
 * other - so that a key colliding in one need not collide in the other. Only
 * the algorithm this table uses has been measured, and a wrong bucket in the
 * other table would be worse than not having it: the row would be written
 * somewhere the lookup never reads, and the route would silently never match.
 * Table 0 alone is 1024 buckets of six, well past the 512 rows the prefix
 * table has to share for everything else.
 */
static int otto_l3_931x_find_slot(struct otto_l3_ctrl *ctrl,
				  struct otto_l3_route *rt, bool must_exist)
{
	u32 bucket;
	int err;

	if (rt->attr.type != ROUTE_TYPE_IP4UC)
		return -EOPNOTSUPP;

	bucket = otto_l3_931x_host_hash4(rt->dst_ip);

	for (int slot = 0; slot < RTL931X_HOST_SLOTS; slot++) {
		struct otto_l3_931x_host_row h;
		int row = RTL931X_HOST_ROW(0, bucket, slot);

		/* A row that could not be read is an error, not a bucket that
		 * is full or an entry that is missing: the caller must not go
		 * on to take a prefix row for a route that may well be here.
		 */
		err = otto_l3_931x_host_row_read(ctrl, row, &h);
		if (err)
			return err;

		if (must_exist) {
			if (h.valid && h.type == ROUTE_TYPE_IP4UC &&
			    h.dip == rt->dst_ip)
				return row;
		} else if (!h.valid) {
			return row;
		}
	}

	/* The two answers the generic layer tells apart: the entry is not
	 * here, or there is no room for it
	 */
	return must_exist ? -ENOENT : -ENOSPC;
}

static int otto_l3_931x_host_route_write(struct otto_l3_ctrl *ctrl, int idx,
					 struct otto_l3_route *rt)
{
	int err = otto_l3_931x_host_row_write(ctrl, idx, rt);

	/* Returned, so the route is marked as failed rather than believed to
	 * be in hardware, and said here too: the callers turn the return into
	 * FIB flags and log nothing themselves.
	 */
	if (err)
		dev_err(ctrl->dev, "host route row %d not written for %pI4: %d\n",
			idx, &rt->dst_ip, err);

	return err;
}

/* Exception actions, as the hardware numbers them. The SDK does not write a
 * logical action into these fields: it converts one through a per-field list
 * with rt_util_actListIndex_get(), so the number in the register is an index
 * into that list and means nothing without it.
 *
 * The TTL-fail field of L3_IPUC_ROUTE_CTRL and the non-IP field of
 * L3_IP_ROUTE_CTRL both convert through [DROP, TRAP2CPU, TRAP2MASTERCPU] -
 * byte for byte the list the RTL930x uses for the same two fields, which is
 * what lets otto_l3_930x_setup()'s choice of value carry over. Read out of the
 * SDK's own tables rather than guessed.
 *
 * Not every list carries over. The four entry lists on bits 0..3 of
 * L3_IP_ROUTE_CTRL are [HARDDROP, TRAP2CPU, TRAP2MASTERCPU, DROP] here against
 * [DROP, TRAP2CPU, TRAP2MASTERCPU, FORWARD] on the RTL930x, so the same number
 * means a different thing. Those are left at their reset value.
 */
#define RTL931X_L3_ACT_TRAP2CPU			1
#define RTL931X_L3_IPUC_TTL_FAIL_ACT		GENMASK(17, 16)
#define RTL931X_L3_IP6UC_HL_FAIL_ACT		GENMASK(21, 20)
#define RTL931X_L3_NON_IP_ACT			GENMASK(11, 10)

#define RTL931X_ALE_L3_MISC_CTRL		0xf2e8

/* What dal_mango_l3_init() leaves in L3_NEXTHOP row 0 */
#define RTL931X_L3_NH_UNRESOLVED		0xfffc

/* Bring the L3 block up: what dal_mango_l3_init() programs, the MTUs, an empty
 * interface table, and IPv4 and IPv6 unicast routing enabled.
 */
static int otto_l3_931x_setup(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 ip, ipuc, ip6uc, misc;
	int uncleared = 0, err;
	u32 nh = 0;

	/* Every MTU profile holds the default, as on RTL930x: routes name
	 * ROUTE_MTU_ID, and nothing here changes a profile at run time. The
	 * hardware compares the value against the IP total length, not the
	 * frame, so a device's own MTU would be the stricter value; that is
	 * left for a change of its own, made for both families at once.
	 */
	memset(priv->intf_mtu_count, 0, sizeof(priv->intf_mtu_count));
	memset(priv->intf_mtus, 0, sizeof(priv->intf_mtus));
	priv->intf_mtus[0] = DEFAULT_MTU;
	priv->intf_mtus[1] = DEFAULT_MTU;

	for (int i = 0; i < RTL931X_L3_INTF_MTUS; i++) {
		err = regmap_write_bits(priv->map, RTL931X_L3_INTF_IP_MTU(i),
					RTL931X_L3_MTU_MASK, DEFAULT_MTU);
		if (err)
			return err;
		err = regmap_write_bits(priv->map, RTL931X_L3_INTF_IP6_MTU(i),
					RTL931X_L3_MTU_MASK, DEFAULT_MTU);
		if (err)
			return err;
	}

	/* An unresolved next hop in row 0, which is what dal_mango_l3_init()
	 * leaves there: a route pointing at it drops rather than forwards to
	 * whatever row 0 happens to name.
	 *
	 * Logged, not returned: a non-zero return from here becomes a failed
	 * switch probe, which costs every port on the box. A table that was
	 * merely busy is not worth that, and the other table writes here follow
	 * the same rule. A register that cannot be accessed fails the setup, as
	 * it does on RTL930x.
	 */
	otto_l3_931x_fset(&nh, 1, RTL931X_NH_L2_ID, RTL931X_L3_NH_UNRESOLVED);
	if (otto_table_write(RTL9310_TBL_L3_NEXTHOP, 0, &nh))
		dev_err(ctrl->dev,
			"next hop row 0 not marked unresolved, a route pointing at it may forward\n");

	/* Clear both halves of every interface the driver can allocate, so a
	 * free one reads as free. One that cannot be cleared is only logged: a
	 * failed setup fails the switch probe.
	 */
	for (int i = 0; i < MAX_SMACS; i++) {
		int row = RTL931X_L3_INTF_ROW(i);
		u32 egr[4] = {};
		u32 igr[2] = {};

		if (otto_table_write(RTL9310_TBL_L3_EGR_INTF, row, &egr) ||
		    otto_table_write(RTL9310_TBL_L3_IGR_INTF, row, &igr))
			uncleared++;
	}
	if (uncleared)
		dev_err(ctrl->dev, "%d L3 interfaces not cleared\n", uncleared);

	/* A frame is routed only if the interface it arrives on allows it, and
	 * the interface it arrives on is the one its ingress VLAN names. A VLAN
	 * that names none reads as interface 0, which is where every VLAN
	 * without an egress interface of its own lands - the driver allocates
	 * those for the VLANs routes leave by, which need not be the VLANs
	 * traffic arrives on. So interface 0 carries the enables too, as the
	 * ingress any unmapped VLAN falls back to. Its egress half stays empty:
	 * an egress interface is chosen by a next hop, never by a VLAN, and the
	 * driver allocates those from interface 1 up.
	 *
	 * This is the one part of the sequence not exercised on silicon. The
	 * per-interface enables were confirmed on interfaces 1 and 2, with the
	 * ingress VLAN mapped to interface 1; whether interface 0 gates an
	 * unmapped VLAN the same way follows from the model but has not been
	 * measured.
	 */
	scoped_guard(mutex, ctrl->lock) {
		u32 igr[2] = {};

		otto_l3_931x_fset(igr, 2, RTL931X_IGR_VRF, RTL931X_L3_VRF);
		otto_l3_931x_fset(igr, 2, RTL931X_IGR_IP4UC_ROUTE_EN, 1);
		otto_l3_931x_fset(igr, 2, RTL931X_IGR_IP6UC_ROUTE_EN, 1);
		if (otto_table_write(RTL9310_TBL_L3_IGR_INTF, 0, &igr))
			dev_err(ctrl->dev,
				"default ingress interface not written, a VLAN with no interface will not route\n");
	}

	/* The two fields dal_mango_l3_init() sets, and the host table hash
	 * algorithm it picks: bit 3 set, bit 2 clear, the same choice
	 * otto_l3_930x_setup() makes.
	 */
	err = regmap_write_bits(priv->map, RTL931X_ALE_L3_MISC_CTRL,
				BIT(7) | 0x3f, BIT(7) | 0x3f);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL931X_L3_HOST_TBL_CTRL,
				BIT(3) | BIT(2), BIT(3));
	if (err)
		return err;

	/* Unicast routing on for both families */
	err = regmap_write_bits(priv->map, RTL931X_L3_IPUC_ROUTE_CTRL, BIT(0), BIT(0));
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL931X_L3_IP6UC_ROUTE_CTRL, BIT(0), BIT(0));
	if (err)
		return err;

	/* A packet whose hop count runs out is answered rather than dropped,
	 * and so is one that reaches a router MAC without being IP - ARP among
	 * them, which is how the box stays reachable through a routed port.
	 * Both default to DROP here.
	 */
	err = regmap_write_bits(priv->map, RTL931X_L3_IPUC_ROUTE_CTRL,
				RTL931X_L3_IPUC_TTL_FAIL_ACT,
				FIELD_PREP(RTL931X_L3_IPUC_TTL_FAIL_ACT,
					   RTL931X_L3_ACT_TRAP2CPU));
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL931X_L3_IP6UC_ROUTE_CTRL,
				RTL931X_L3_IP6UC_HL_FAIL_ACT,
				FIELD_PREP(RTL931X_L3_IP6UC_HL_FAIL_ACT,
					   RTL931X_L3_ACT_TRAP2CPU));
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL931X_L3_IP_ROUTE_CTRL,
				RTL931X_L3_NON_IP_ACT,
				FIELD_PREP(RTL931X_L3_NON_IP_ACT,
					   RTL931X_L3_ACT_TRAP2CPU));
	if (err)
		return err;

	if (!regmap_read(priv->map, RTL931X_L3_IP_ROUTE_CTRL, &ip) &&
	    !regmap_read(priv->map, RTL931X_L3_IPUC_ROUTE_CTRL, &ipuc) &&
	    !regmap_read(priv->map, RTL931X_L3_IP6UC_ROUTE_CTRL, &ip6uc) &&
	    !regmap_read(priv->map, RTL931X_ALE_L3_MISC_CTRL, &misc))
		dev_dbg(ctrl->dev, "L3_IP_ROUTE_CTRL %08x, IPUC %08x, IP6UC %08x, ALE_L3_MISC_CTRL %08x\n",
			ip, ipuc, ip6uc, misc);

	/* Route id 0 is never handed out, which keeps next hop row 0 the
	 * unresolved sentinel written above: a route's id is its next hop row.
	 */
	set_bit(0, ctrl->route_use_bm);

	return 0;
}

/* Clear the hit bit of every prefix route row that carries one, so that
 * reading the rows again says which routes have matched since. The RTL930x has
 * the same file and clears its bit the same way, by writing the row back
 * without it.
 *
 * Only the MAX_ROUTES rows the driver places routes in are walked, the same way
 * the RTL930x walks only its own. The table's address space is far larger - it
 * overlays the flow table - and a row beyond the block is not this driver's to
 * read, let alone to write back; going through the logical row mapping also
 * leaves out the two addresses in every eight that are not implemented, which
 * read the bit set. An IPv6 entry's two extension rows are walked like any
 * other: the bit sits below everything their layout describes and
 * otto_l3_931x_v6_ext_row() writes those words as zero, so they never report a
 * hit and nothing is written to them.
 */
static ssize_t otto_l3_931x_clear_hit_write(struct file *filp, const char __user *buf,
					    size_t count, loff_t *ppos)
{
	struct otto_l3_ctrl *ctrl = filp->private_data;
	unsigned int cleared = 0;
	int handle, rows;

	if (*ppos)
		return -EINVAL;

	rows = otto_table_rows(RTL9310_TBL_L3_PREFIX_ROUTE_IPUC);
	if (rows < 0)
		return rows;

	handle = otto_table_acquire(RTL9310_TBL_L3_PREFIX_ROUTE_IPUC);
	if (handle < 0) {
		dev_err(ctrl->dev, "clear_route_hits: could not take the table: %d\n",
			handle);
		return handle;
	}

	for (int row = 0; row < MAX_ROUTES; row++) {
		int addr = RTL931X_L3_ROUTE_ROW(row);
		u32 data[6];

		if (addr >= rows)
			break;
		if (__otto_table_read(handle, addr, &data))
			continue;
		if (!otto_l3_931x_fget(data, 6, RTL931X_RT_VALID) ||
		    !otto_l3_931x_fget(data, 6, RTL931X_RT_HIT))
			continue;

		otto_l3_931x_fset(data, 6, RTL931X_RT_HIT, 0);
		if (!__otto_table_write(handle, addr, &data))
			cleared++;
	}

	otto_table_release(handle);

	dev_info(ctrl->dev, "clear_route_hits: cleared %u entries\n", cleared);

	return count;
}

static const struct file_operations otto_l3_931x_clear_hit_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = otto_l3_931x_clear_hit_write,
	.llseek = default_llseek,
};

static void otto_l3_931x_dbgfs_init(struct otto_l3_ctrl *ctrl)
{
	struct dentry *root = otto_l3_dbgfs_root(ctrl);

	if (!root)
		return;

	debugfs_create_file("clear_route_hits", 0200, root, ctrl,
			    &otto_l3_931x_clear_hit_fops);
}

/* With .setup in place the FIB and neighbour notifiers are live and this
 * config programs the switch. See the RTL931x L3 section above for the
 * interface model, and for what is deliberately left unset.
 */
const struct otto_l3_config otto_l3_931x_cfg = {
	.get_egress_intf = otto_l3_931x_get_egress_intf,
	.set_egress_intf = otto_l3_931x_set_egress_intf,
	.get_smac = otto_l3_931x_get_smac,
	.set_smac = otto_l3_931x_set_smac,
	.get_router_mac = otto_l3_931x_get_router_mac,
	.set_router_mac = otto_l3_931x_set_router_mac,
	.set_nexthop = otto_l3_931x_set_nexthop,
	.use_l3_tables = true,
	.v6_move_rows = V6_PREFIX_ROWS,
	.route_rows_move = otto_l3_931x_route_rows_move,
	.v6_slot_to_row = otto_l3_931x_v6_slot_to_row,
	.v6_row_to_slot = otto_l3_931x_v6_row_to_slot,
	.route_matches = otto_l3_931x_route_matches,
	.route_write = otto_l3_931x_route_write,
	.find_slot = otto_l3_931x_find_slot,
	.host_route_write = otto_l3_931x_host_route_write,
	.setup = otto_l3_931x_setup,
	.dbgfs_init = otto_l3_931x_dbgfs_init,
	/* No .set_dmac: a next hop names an L2 row, and that row carries the
	 * gateway MAC itself, so there is no DMAC table to allocate from.
	 *
	 * No .route_lookup_hw: L3_HW_LU_* exists and the SDK never drives it,
	 * so its protocol is unverified. The driver finds its own rows.
	 */
};

static const struct of_device_id otto_l3_of_ids[] = {
	{ .compatible = "realtek,rtl8380-switch", .data = &otto_l3_838x_cfg, },
	{ .compatible = "realtek,rtl8392-switch", .data = &otto_l3_839x_cfg, },
	{ .compatible = "realtek,rtl9301-switch", .data = &otto_l3_930x_cfg, },
	{ .compatible = "realtek,rtl9311-switch", .data = &otto_l3_931x_cfg, },
	{ /* sentinel */ }
};

void otto_l3_remove(struct otto_dsa_priv *priv)
{
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;
	struct otto_l3_rmac_dev *d, *dtmp;
	struct otto_l3_route *r, *tmp;

	/* A replay would register the FIB notifier again */
	disable_delayed_work_sync(&ctrl->resync_work);
	/* DSA fast ages the ports again as it takes them down */
	disable_work_sync(&ctrl->fast_age_work);

	if (ctrl->nd_nb.notifier_call) {
		unregister_netdevice_notifier(&ctrl->nd_nb);
		ctrl->nd_nb.notifier_call = NULL;
	}
	if (ctrl->ne_nb.notifier_call) {
		unregister_netevent_notifier(&ctrl->ne_nb);
		ctrl->ne_nb.notifier_call = NULL;
	}
	if (ctrl->fib_nb.notifier_call) {
		unregister_fib_notifier(&init_net, &ctrl->fib_nb);
		ctrl->fib_nb.notifier_call = NULL;
	}

	/* Unregistering stops new events, not the work already queued, and that
	 * work walks this list. Wait for it before touching the list here: the
	 * queue is single threaded, which is what lets the rest of the driver
	 * walk it with no lock at all.
	 */
	flush_workqueue(priv->wq);

	/* Nothing takes a route out now, and a FIB entry one still names would
	 * be kept alive by it.
	 */
	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	list_for_each_entry_safe(r, tmp, &ctrl->routes_list, list)
		otto_l3_route_free(ctrl, r);
	list_for_each_entry_safe(d, dtmp, &ctrl->rmac_devs, list) {
		list_del(&d->list);
		kfree(d);
	}
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

struct otto_l3_flush_work {
	struct work_struct work;
	struct otto_l3_ctrl *ctrl;
};

static void otto_l3_fib_flush_work_do(struct work_struct *work)
{
	struct otto_l3_flush_work *fw = container_of(work, struct otto_l3_flush_work, work);
	struct otto_l3_ctrl *ctrl = fw->ctrl;
	struct otto_l3_route *r, *tmp;

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	list_for_each_entry_safe(r, tmp, &fw->ctrl->routes_list, list)
		if (r->tb_id)
			otto_l3_route_teardown(fw->ctrl, r);
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

/* A dump that raced a change to the FIB leaves programmed what it saw, and the
 * events in between never arrived. The kernel unregisters the notifier, calls
 * this and dumps again, so every route the last dump brought goes - all but
 * the catch-all rows, which no table owns - once the work it queued has run.
 * The teardown runs on the same single threaded queue, so nothing else walks
 * the routes meanwhile.
 */
static void otto_l3_fib_dump_flush(struct notifier_block *nb)
{
	struct otto_l3_ctrl *ctrl = container_of(nb, struct otto_l3_ctrl, fib_nb);
	struct otto_l3_flush_work fw = { .ctrl = ctrl };

	INIT_WORK_ONSTACK(&fw.work, otto_l3_fib_flush_work_do);
	queue_work(ctrl->priv->wq, &fw.work);
	flush_work(&fw.work);
	destroy_work_on_stack(&fw.work);
}

/* An event the notifiers had no memory to queue is lost, and with it what it
 * would have changed: a deleted route or a neighbour gone can stay forwarding.
 * Take every route out and have the kernel replay the FIB, as when the notifier
 * is first registered. The stale entry forwards until the flush, which waits
 * for the work already queued; from there until the replay has brought the
 * routes back, the catch-all rows trap what comes.
 */
static void otto_l3_resync_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(to_delayed_work(work), struct otto_l3_ctrl,
						 resync_work);
	int err;

	WRITE_ONCE(ctrl->resync_wanted, false);
	if (!ctrl->resync_delay)
		dev_warn(ctrl->dev, "an L3 event could not be queued, replaying the FIB\n");
	unregister_fib_notifier(&init_net, &ctrl->fib_nb);
	otto_l3_fib_dump_flush(&ctrl->fib_nb);

	err = register_fib_notifier(&init_net, &ctrl->fib_nb, otto_l3_fib_dump_flush, NULL);
	if (!err) {
		ctrl->resync_delay = 0;
		return;
	}

	/* A dump that failed half way is not flushed by the kernel */
	otto_l3_fib_dump_flush(&ctrl->fib_nb);

	/* Memory may still be short, or a route the notifier refuses may have come
	 * in while it was away: try again, less and less often
	 */
	ctrl->resync_delay = clamp(2 * ctrl->resync_delay, HZ, 64 * HZ);
	dev_err(ctrl->dev, "FIB replay failed: %d, routes stay in software, next try in %us\n",
		err, ctrl->resync_delay / HZ);
	mod_delayed_work(system_long_wq, &ctrl->resync_work, ctrl->resync_delay);
}

/* A fast age takes the next hops among the learnt entries of a port out of the
 * table on RTL839x, while their routes go on naming the rows, and the switch
 * may learn another address into one. Place such routes again, as an update of
 * their neighbour would: one whose gateway is not learnt again yet traps until
 * the next update. RTL930x keeps the rows, with no port, and still delivers
 * through them.
 */
static void otto_l3_fast_age_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(work, struct otto_l3_ctrl, fast_age_work);
	struct otto_l3_route *r;

	guard(mutex)(&ctrl->resource_lock);

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->attr.action != ROUTE_ACT_FORWARD ||
		    otto_fdb_nexthop_present(ctrl->priv, &r->nh))
			continue;

		otto_l3_route_update_hw(ctrl, r, r->nh.mac);
		otto_l3_fib6_flags_report(ctrl, r);
	}
}

/* The switch has dropped learnt entries. DSA fast ages ports before
 * otto_l3_probe() is done and after otto_l3_remove(), with the work off.
 */
void otto_l3_fast_aged(struct otto_dsa_priv *priv)
{
	/* Pairs with the release in otto_l3_probe() */
	struct otto_l3_ctrl *ctrl = smp_load_acquire(&priv->l3_ctrl);

	if (ctrl)
		queue_work(priv->wq, &ctrl->fast_age_work);
}

int otto_l3_probe(struct device *dev, struct otto_dsa_priv *priv)
{
	const struct of_device_id *match;
	struct otto_l3_ctrl *ctrl;
	int err;

	ctrl = devm_kzalloc(dev, sizeof(struct otto_l3_ctrl), GFP_KERNEL);
	if (!ctrl)
		return -ENOMEM;
	ctrl->priv = priv;
	ctrl->dev = priv->dev;
	/* For now share the register access lock with the DSA driver */
	ctrl->lock = &priv->reg_mutex;
	mutex_init(&ctrl->resource_lock);
	/* Until the FIB notifier is in place there is nothing to replay */
	INIT_DELAYED_WORK(&ctrl->resync_work, otto_l3_resync_work_do);
	disable_delayed_work(&ctrl->resync_work);
	/* Nor any route a fast age could leave behind */
	INIT_WORK(&ctrl->fast_age_work, otto_l3_fast_age_work_do);
	disable_work(&ctrl->fast_age_work);
	/* otto_l3_fast_aged() finds the controller, its work set up, from here on */
	smp_store_release(&priv->l3_ctrl, ctrl);

	match = of_match_node(otto_l3_of_ids, dev->of_node);
	if (!match)
		return dev_err_probe(dev, -EINVAL, "No compatible configuration found\n");
	ctrl->cfg = match->data;

	if (ctrl->cfg->set_dmac) {
		ctrl->dmacs = devm_kcalloc(dev, MAX_DMACS, sizeof(*ctrl->dmacs), GFP_KERNEL);
		ctrl->dmac_refs = devm_kcalloc(dev, MAX_DMACS, sizeof(*ctrl->dmac_refs),
					       GFP_KERNEL);
		if (!ctrl->dmacs || !ctrl->dmac_refs)
			return -ENOMEM;
	}

	if (ctrl->cfg->setup) {
		err = ctrl->cfg->setup(ctrl);
		if (err)
			return dev_err_probe(dev, err, "device specific L3 setup failed\n");
	}

	INIT_LIST_HEAD(&ctrl->routes_list);
	INIT_LIST_HEAD(&ctrl->rmac_devs);

	/* Before the notifiers, so no destination is dropped in the window
	 * where the tables are live and the routes have not arrived yet.
	 */
	if (ctrl->cfg->use_l3_tables && otto_l3_add_catch_all(ctrl, ROUTE_TYPE_IP6UC))
		dev_err(dev, "no row for the IPv6 catch-all, destinations without one will be dropped\n");

	if (ctrl->cfg->use_l3_tables && otto_l3_add_catch_all(ctrl, ROUTE_TYPE_IP4UC))
		dev_err(dev, "no row for the IPv4 catch-all, destinations without one will be dropped\n");

	/* Before the first route can forward */
	enable_work(&ctrl->fast_age_work);

	/*
	 * Register netevent notifier callback to catch notifications about neighboring changes
	 * to update nexthop entries for L3 routing.
	 */
	ctrl->ne_nb.notifier_call = otto_l3_netevent_notifier;
	err = register_netevent_notifier(&ctrl->ne_nb);
	if (err) {
		ctrl->ne_nb.notifier_call = NULL;
		otto_l3_remove(priv);
		return dev_err_probe(dev, err, "Failed to register netevent notifier\n");
	}

	if (ctrl->cfg->set_router_mac || ctrl->cfg->smac_per_route) {
		ctrl->nd_nb.notifier_call = otto_l3_netdev_notifier;
		err = register_netdevice_notifier(&ctrl->nd_nb);
		if (err) {
			ctrl->nd_nb.notifier_call = NULL;
			otto_l3_remove(priv);
			return dev_err_probe(dev, err, "Failed to register netdevice notifier\n");
		}
	}

	/*
	 * Register Forwarding Information Base notifier to offload routes where possible. Only
	 * FIBs pointing to our own netdevs are programmed into the device.
	 */
	ctrl->fib_nb.notifier_call = otto_l3_fib_notifier;
	err = register_fib_notifier(&init_net, &ctrl->fib_nb, otto_l3_fib_dump_flush, NULL);
	if (err) {
		ctrl->fib_nb.notifier_call = NULL;
		otto_l3_remove(priv);
		return dev_err_probe(dev, err, "Failed to register fib event notifier\n");
	}
	/* Only the L3 tables trap while the routes are away */
	if (ctrl->cfg->use_l3_tables) {
		enable_delayed_work(&ctrl->resync_work);
		smp_mb(); /* pairs with the one in otto_l3_resync_request() */
		if (READ_ONCE(ctrl->resync_wanted))
			queue_delayed_work(system_long_wq, &ctrl->resync_work, 0);
	}

	if (ctrl->cfg->dbgfs_init)
		ctrl->cfg->dbgfs_init(ctrl);

	return 0;
}
