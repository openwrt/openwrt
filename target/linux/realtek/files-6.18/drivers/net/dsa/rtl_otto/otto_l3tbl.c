// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Gennaro Cimmino <gcimmino@rayonra.net>
 * Assisted-by: Claude:claude-opus-5, Claude:claude-opus-5-5
 */

/* Table-based IPv4 and IPv6 routing on RTL93xx. */

#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/inet.h>
#include <linux/inetdevice.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <net/ipv6.h>
#include <net/net_namespace.h>
#include <net/route.h>

#include "otto_dsa.h"
#include "otto_fdb.h"
#include "otto_l2.h"
#include "otto_l3.h"
#include "otto_l3tbl.h"
#include "otto_lag.h"
#include "otto_vlan.h"

#define HASH_PICK(val, lsb, len) ((val & (((1 << len) - 1) << lsb)) >> lsb)

/* Router MAC actions, which are encoded differently */
#define ROUTER_MAC_ACT_FORWARD	0
#define ROUTER_MAC_ACT_TRAP2CPU	2

/* Next hop destination that traps to the CPU instead of naming an L2 entry */
#define NEXTHOP_TRAP2CPU	0x7ffe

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

/* Words 0 and 6 of an L3_ROUTER_MAC entry */
#define RTL930X_ROUTER_MAC_VALID		BIT(20)
#define RTL930X_ROUTER_MAC_ACT			GENMASK(2, 0)

#define DEFAULT_MTU 1536
#define L3_EGRESS_DMACS 2048
#define ROUTE_MTU_ID 1
#define FLOW_MTU_ID 2
#define CPU_NH_ID (MAX_ROUTES + MAX_HOST_ROUTES - 2)
#define CPU_NH_INTF 127

/* Explicit FIB traps can preempt force-PBR. CPU-only routing uses the
 * CPU-action next hop instead, so a policy rule can still route a packet.
 */
static bool otto_l3tbl_route_uses_cpu_nh(struct otto_l3_ctrl *ctrl,
					 const struct otto_l3_route_attr *attr)
{
	return (attr->type == ROUTE_TYPE_IP4UC || attr->type == ROUTE_TYPE_IP6UC) &&
	       (attr->action == ROUTE_ACT_FORWARD || attr->action == ROUTE_ACT_TRAP2CPU) &&
	       !ctrl->route_offload;
}

static u16 otto_l3tbl_route_nexthop_id(struct otto_l3_ctrl *ctrl, const struct otto_l3_route *rt)
{
	return otto_l3tbl_route_uses_cpu_nh(ctrl, &rt->attr) ? CPU_NH_ID : rt->nh.id;
}

static void otto_l3tbl_prepare_route_attrs(struct otto_l3_ctrl *ctrl,
					   struct otto_l3_route_attr *attr)
{
	if (!otto_l3tbl_route_uses_cpu_nh(ctrl, attr))
		return;
	attr->action = ROUTE_ACT_FORWARD;
	attr->dst_null = false;
	attr->ttl_dec = false;
	attr->ttl_check = false;
}

static bool otto_l3tbl_fasttrack_enabled(struct otto_dsa_priv *priv)
{
	return priv->l3_ctrl && READ_ONCE(priv->l3_ctrl->fasttrack);
}

static u32 otto_l3tbl_930x_host_hash4(u32 ip, int algorithm)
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
static u32 otto_l3tbl_930x_host_hash6(const struct in6_addr *ip, int algorithm)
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
	return hash ^ otto_l3tbl_930x_host_hash4(be32_to_cpu(ip->s6_addr32[3]), algorithm);
}

/*
 * Get the Destination-MAC of an L3 egress interface or the Source MAC for routed packets
 * from the SoC's L3_EGR_INTF_MAC table. Indexes 0-2047 are DMACs, 2048+ are SMACs
 */
static int otto_l3tbl_930x_get_egress_mac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac)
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
static int otto_l3tbl_930x_set_egress_mac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac)
{
	u32 data[2] = { mac >> 32, mac };

	dev_dbg(ctrl->dev, "setting index %d to %016llx\n", idx, mac);
	return otto_table_write(RTL9300_TBL_L3_EGR_INTF_MAC, idx, &data);
}

/* The egress interface of a next hop names the source MAC, not its DMAC */
int otto_l3tbl_930x_get_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     struct otto_l3_dmac *dmac)
{
	dmac->smac_id = 0;

	return otto_l3tbl_930x_get_egress_mac(ctrl, idx, &dmac->mac);
}

int otto_l3tbl_930x_set_dmac(struct otto_l3_ctrl *ctrl, u32 idx,
			     const struct otto_l3_dmac *dmac)
{
	return otto_l3tbl_930x_set_egress_mac(ctrl, idx, dmac->mac);
}

int otto_l3tbl_930x_get_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 *mac)
{
	return otto_l3tbl_930x_get_egress_mac(ctrl, L3_EGRESS_DMACS + idx, mac);
}

int otto_l3tbl_930x_set_smac(struct otto_l3_ctrl *ctrl, u32 idx, u64 mac)
{
	return otto_l3tbl_930x_set_egress_mac(ctrl, L3_EGRESS_DMACS + idx, mac);
}

/* Decode a host route entry fetched into @data. Returns false unless it is a
 * valid unicast entry; valid is set for any entry, type for any valid one.
 */
static bool otto_l3tbl_930x_host_route_decode(const u32 *data, struct otto_l3_route *rt)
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
static int otto_l3tbl_930x_host_route_read(struct otto_l3_ctrl *ctrl, int idx,
					   struct otto_l3_route *rt)
{
	/* Only the unicast layout is handled below */
	u32 data[5];
	int err;

	idx = ((idx / 6) * 8) + (idx % 6);

	err = otto_table_read(RTL9300_TBL_L3_HOST_ROUTE_IPUC, idx, &data);
	if (err)
		return err;
	if (!otto_l3tbl_930x_host_route_decode(data, rt)) {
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
int otto_l3tbl_930x_host_route_write(struct otto_l3_ctrl *ctrl, int idx,
				     struct otto_l3_route *rt)
{
	/* Only the unicast layout is handled below */
	struct otto_l3_route_attr attr = rt->attr;
	u32 data[5];
	u32 v;

	otto_l3tbl_prepare_route_attrs(ctrl, &attr);

	idx = ((idx / 6) * 8) + (idx % 6);

	dev_dbg(ctrl->dev, "index %d is valid: %d\n", idx, rt->attr.valid);
	dev_dbg(ctrl->dev, "next_hop: %d, hit: %d, action :%d, ttl_dec %d, ttl_check %d, dst_null %d\n",
		rt->nh.id, rt->attr.hit, rt->attr.action, rt->attr.ttl_dec, rt->attr.ttl_check,
		rt->attr.dst_null);
	dev_dbg(ctrl->dev, "GW: %pI4, prefix_len: %d\n", &rt->dst_ip, rt->prefix_len);

	v = rt->attr.valid ? BIT(31) : 0;
	v |= (rt->attr.type & 0x3) << 29;
	v |= rt->attr.hit ? BIT(20) : 0;
	v |= attr.dst_null ? BIT(19) : 0;
	v |= (attr.action & 0x3) << 17;
	v |= (otto_l3tbl_route_nexthop_id(ctrl, rt) & 0x7ff) << 6;
	v |= attr.ttl_dec ? BIT(5) : 0;
	v |= attr.ttl_check ? BIT(4) : 0;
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
static const u8 otto_l3tbl_930x_slot_widths[] = { 1, 2, 3, 6 };

/* Return a logical slot, -ENOENT for a missing route, or -ENOSPC if full. */
int otto_l3tbl_930x_find_host_slot(struct otto_l3_ctrl *ctrl,
				   struct otto_l3_route *rt, bool must_exist)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int slot_width, algorithm, addr, idx, err, width;
	struct otto_l3_route route_entry;
	u32 hash, occupied, mask, v;

	slot_width = otto_l3tbl_930x_slot_widths[rt->attr.type & 0x3];

	for (int t = 0; t < 2; t++) {
		err = regmap_read(priv->map, RTL930X_L3_HOST_TBL_CTRL, &v);
		if (err)
			return err;
		algorithm = (v >> (2 + t)) & 0x1;
		hash = rt->attr.type == ROUTE_TYPE_IP6UC ?
			otto_l3tbl_930x_host_hash6(&rt->dst_ip6, algorithm) :
			otto_l3tbl_930x_host_hash4(rt->dst_ip, algorithm);
		occupied = 0;

		/* Walk entry boundaries, not continuation slots: IPv6 unicast
		 * occupies slots 0..2 or 3..5, and multicast can also span slots.
		 * A free starting slot alone does not make the whole group free.
		 */
		for (int slot = 0; slot < 6; slot += width) {
			addr = (t << 12) | ((hash & 0x1ff) << 3) | slot;
			idx = (addr / 8) * 6 + addr % 8;
			err = otto_l3tbl_930x_host_route_read(ctrl, idx, &route_entry);
			if (err)
				return err;
			width = route_entry.attr.valid ?
				otto_l3tbl_930x_slot_widths[route_entry.attr.type] : 1;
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
 * Writes a MAC entry for L3 termination as entry point for routing into the hardware table
 * idx is the index into the L3_ROUTER_MAC table
 */
int otto_l3tbl_930x_set_router_mac(struct otto_l3_ctrl *ctrl, u32 idx,
				   const struct otto_l3tbl_router_mac *m)
{
	u32 data[7];

	/* What to match, L3_INTF (bit 12 of data[0]) needs to be 0 */
	data[0] = m->valid ? BIT(20) : 0;
	data[0] |= m->p_type ? BIT(19) : 0;
	data[0] |= (m->p_id & 0x3f) << 13;
	data[0] |= m->vid & 0xfff;
	data[1] = (u32)((m->mac >> 32) & 0xffff);
	data[2] = (u32)m->mac;

	/* The masks of it, BMSK_L3_INTF (bit 12 of data[3]) needs to be 0 */
	data[3] = m->p_mask ? BIT(19) : 0;
	data[3] |= (m->p_id_mask & 0x3f) << 13;
	data[3] |= m->vid_mask & 0xfff;
	data[4] = (u32)((m->mac_mask >> 32) & 0xffff);
	data[5] = (u32)m->mac_mask;

	data[6] = m->action & 0x7;

	dev_dbg(ctrl->dev, "writing index %d: %08x %08x %08x %08x %08x %08x %08x\n", idx,
		 data[0], data[1], data[2], data[3], data[4], data[5], data[6]);
	return otto_table_write(RTL9300_TBL_L3_ROUTER_MAC, idx, &data);
}

/* Destination MAC and L3 egress interface ID of a nexthop entry from the SoC's L3_NEXTHOP table */
void otto_l3tbl_930x_get_nexthop(struct otto_l3_ctrl *ctrl,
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
int otto_l3tbl_930x_set_nexthop(struct otto_l3_ctrl *ctrl,
				int idx, u16 dmac_id, u16 interface)
{
	u32 v = ((dmac_id & 0x7fff) << 7) | (interface & 0x7f);

	dev_dbg(ctrl->dev, "Writing to L3_NEXTHOP table, index %d, dmac_id %d, interface %d\n",
		idx, dmac_id, interface);

	dev_dbg(ctrl->dev, "value at index 0: %08x\n", v);
	return otto_table_write(RTL9300_TBL_L3_NEXTHOP, idx, &v);
}

/* Decode a prefix route entry fetched into @data. Returns false unless it is
 * a valid unicast entry; valid is set for any entry, type for any valid one.
 */
static bool otto_l3tbl_930x_route_decode(const u32 *data, struct otto_l3_route *rt)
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
			rt->prefix_len = otto_l3_mask6_len(&ip6_m);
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

int otto_l3tbl_930x_route_matches(struct otto_l3_ctrl *ctrl, int row,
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
	 * whatever their action. Unicast rows routed through the CPU instead
	 * name the reserved CPU next hop; compare the encoded next hop.
	 * A row that is not unicast decodes as none.
	 */
	if (!otto_l3tbl_930x_route_decode(data, &entry) || entry.attr.type != rt->attr.type ||
	    entry.prefix_len != rt->prefix_len ||
	    entry.nh.id != otto_l3tbl_route_nexthop_id(ctrl, rt))
		return 0;

	if (rt->attr.type == ROUTE_TYPE_IP6UC)
		return ipv6_addr_equal(&entry.dst_ip6, &rt->dst_ip6);

	return entry.dst_ip == rt->dst_ip;
}

static void otto_l3tbl_930x_ipv6_mask(int prefix_len, struct in6_addr *ip6_m)
{
	int o = prefix_len >> 3;
	int b = prefix_len & 0x7;

	memset(ip6_m, 0, sizeof(*ip6_m));
	memset(ip6_m->s6_addr, 0xff, o);
	if (b)
		ip6_m->s6_addr[o] = 0xff00 >> b;
}

/* Load the destination of a unicast route into the key of the hardware lookup */
static int otto_l3tbl_930x_lookup_key_write(struct otto_l3_ctrl *ctrl, struct otto_l3_route *rt)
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
int otto_l3tbl_930x_route_lookup_hw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *rt)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	u32 v;

	if (rt->attr.type == ROUTE_TYPE_IP4MC || rt->attr.type == ROUTE_TYPE_IP6MC)
		return -1;

	if (otto_l3tbl_930x_lookup_key_write(ctrl, rt))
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
int otto_l3tbl_930x_route_rows_move(struct otto_l3_ctrl *ctrl, int dst, int src, int count)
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

int otto_l3tbl_930x_v6_slot_to_row(struct otto_l3_ctrl *ctrl, int slot)
{
	return FIRST_V6_ROW - (slot / 2) * 8 - (slot % 2) * V6_PREFIX_ROWS;
}

int otto_l3tbl_930x_v6_row_to_slot(struct otto_l3_ctrl *ctrl, int row)
{
	return 2 * (FIRST_V6_ROW / 8 - row / 8) + (row % 8 ? 0 : 1);
}

/* Write a prefix route into the routing table CAM at position idx
 * Currently only IPv4 and IPv6 unicast routes are supported
 */
int otto_l3tbl_930x_route_write(struct otto_l3_ctrl *ctrl, int idx, struct otto_l3_route *rt)
{
	struct otto_l3_route_attr attr = rt->attr;
	struct in6_addr ip6_m;
	u32 data[11];
	u32 v, ip4_m;

	otto_l3tbl_prepare_route_attrs(ctrl, &attr);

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
	v |= (attr.action & 0x3) << 18;
	v |= (otto_l3tbl_route_nexthop_id(ctrl, rt) & 0x7ff) << 7;
	v |= attr.ttl_dec ? BIT(6) : 0;
	v |= attr.ttl_check ? BIT(5) : 0;
	v |= attr.dst_null ? BIT(4) : 0;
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

		otto_l3tbl_930x_ipv6_mask(rt->prefix_len, &ip6_m);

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

/* Writes a router MAC entry back invalid. One that could not be written may
 * still be in the hardware, and stays marked in router_mac_bm.
 */
static int otto_l3tbl_router_mac_clear(struct otto_l3_ctrl *ctrl, int idx)
{
	const struct otto_l3tbl_router_mac none = {};
	int err;

	lockdep_assert_held(ctrl->lock);

	ctrl->rmac_have[idx].valid = false;
	set_bit(idx, ctrl->router_mac_bm);
	err = ctrl->cfg->set_router_mac(ctrl, idx, &none);
	if (!err)
		clear_bit(idx, ctrl->router_mac_bm);

	return err;
}

/* A port of a bridge, bond or team receives for its master, not on a MAC of
 * its own. Its master link changes before NETDEV_CHANGEUPPER, its port flags
 * only around that event.
 */
static bool otto_l3tbl_router_mac_receiver(struct net_device *dev)
{
	struct net_device *master = netdev_master_upper_dev_get(dev);

	return dev->addr_len == ETH_ALEN &&
	       !(master && (netif_is_bridge_master(master) || netif_is_lag_master(master)));
}

/* Whether @dev is up and receives frames on its own MAC. Routes are only taken
 * from init_net, and a VLAN upper may be in another namespace than its port.
 */
static bool otto_l3tbl_router_mac_takes(struct net_device *dev)
{
	return (dev->flags & IFF_UP) && net_eq(dev_net(dev), &init_net) &&
	       is_valid_ether_addr(dev->dev_addr) && otto_l3tbl_router_mac_receiver(dev);
}

/* Whether two entries match the same frames. The action does not count: a mode
 * change rewrites that of every entry in place.
 */
static bool otto_l3tbl_router_mac_same(const struct otto_l3tbl_router_mac *a,
				       const struct otto_l3tbl_router_mac *b)
{
	return a->mac == b->mac && a->vid == b->vid && a->vid_mask == b->vid_mask &&
	       a->p_type == b->p_type && a->p_mask == b->p_mask &&
	       a->p_id == b->p_id && a->p_id_mask == b->p_id_mask;
}

/* Route what arrives for the MAC of @dev from where @from says, its VID and
 * port. The VID always has to match. The CPU routes what finds no entry. The
 * caller holds resource_lock until the entry is written, so that no mode change
 * comes in between.
 */
static int otto_l3tbl_router_mac_want(struct otto_l3_ctrl *ctrl, int n,
				      const struct net_device *dev,
				      const struct otto_l3tbl_router_mac *from)
{
	struct otto_l3tbl_router_mac m = *from;

	lockdep_assert_held(&ctrl->resource_lock);

	m.valid = true;
	m.vid_mask = VLAN_VID_MASK;
	m.mac = ether_addr_to_u64(dev->dev_addr);
	m.mac_mask = 0xffffffffffffULL;
	/* Route the packet, unless a mode change keeps routing on the CPU */
	m.action = READ_ONCE(ctrl->offload_suspended) ? ROUTER_MAC_ACT_TRAP2CPU :
							ROUTER_MAC_ACT_FORWARD;

	for (int i = 0; i < n; i++)
		if (otto_l3tbl_router_mac_same(&ctrl->rmac_want[i], &m))
			return n;

	if (n == MAX_ROUTER_MACS) {
		dev_warn_once(ctrl->dev,
			      "router MAC table full, more interfaces are routed by the CPU\n");
		return n;
	}

	ctrl->rmac_want[n] = m;

	return n + 1;
}

/* Whether ports of another bridge are in @vid as well. An entry for the VID
 * would match their frames too. Reads the VLAN table, so it may sleep.
 */
static bool otto_l3tbl_vid_has_other_bridge(struct otto_l3_ctrl *ctrl,
					    const struct net_device *br, u16 vid)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct otto_vlan_info info;

	guard(mutex)(ctrl->lock);
	priv->vlan->tables_read(vid, &info);

	/* Fail closed: a failed read leaves no members, but @br is one */
	if (!info.member_ports)
		info.member_ports = ~0ULL;

	return otto_vlan_has_other_bridge(priv->ds, info.member_ports, br);
}

/* A bridge with VLAN filtering passes a VLAN it is a member of to its upper for
 * that VLAN, where the frames leave tagged to it, or to itself, where untagged.
 * As in otto_l3pie_gate_collect(), of the latter only its PVID is looked up. All
 * its other VLANs are only bridged and get no entry.
 */
static int otto_l3tbl_router_mac_collect_bridge(struct otto_l3_ctrl *ctrl, int n,
						struct net_device *br)
{
	const u16 untagged = BRIDGE_VLAN_INFO_BRENTRY | BRIDGE_VLAN_INFO_UNTAGGED;
	struct otto_l3tbl_router_mac from = {};
	struct bridge_vlan_info info;
	struct net_device *upper;
	struct list_head *iter;
	u16 proto, vid;

	if (otto_l3tbl_router_mac_takes(br) && !br_vlan_get_pvid(br, &vid) &&
	    vid && vid < OTTO_VLAN_RSV_START && !br_vlan_get_info(br, vid, &info) &&
	    (info.flags & untagged) == untagged &&
	    !otto_l3tbl_vid_has_other_bridge(ctrl, br, vid)) {
		from.vid = vid;
		n = otto_l3tbl_router_mac_want(ctrl, n, br, &from);
	}

	if (br_vlan_get_proto(br, &proto))
		return n;

	/* RTNL protects the list, and the VLAN table read may sleep */
	netdev_for_each_upper_dev_rcu(br, upper, iter) {
		if (!is_vlan_dev(upper) || vlan_dev_vlan_proto(upper) != htons(proto) ||
		    !otto_l3tbl_router_mac_takes(upper))
			continue;

		vid = vlan_dev_vlan_id(upper);
		if (!vid || vid >= OTTO_VLAN_RSV_START || br_vlan_get_info(br, vid, &info) ||
		    (info.flags & untagged) != BRIDGE_VLAN_INFO_BRENTRY ||
		    otto_l3tbl_vid_has_other_bridge(ctrl, br, vid))
			continue;

		from.vid = vid;
		n = otto_l3tbl_router_mac_want(ctrl, n, upper, &from);
	}

	return n;
}

/* Whether @dev has an 802.1Q upper for VID 0. Linux passes the priority-tagged
 * frames to it, up or not, but the PIE cannot tell them from untagged ones.
 */
static bool otto_l3tbl_has_vlan0_upper(struct net_device *dev)
{
	struct net_device *upper;
	struct list_head *iter;

	netdev_for_each_upper_dev_rcu(dev, upper, iter)
		if (is_vlan_dev(upper) && vlan_dev_vlan_proto(upper) == htons(ETH_P_8021Q) &&
		    !vlan_dev_vlan_id(upper))
			return true;

	return false;
}

/* Whether @dp, or a port that shares its router MACs, is one of @ports */
static bool otto_l3tbl_shares_with(struct dsa_port *dp, u64 ports)
{
	struct net_device *br = dsa_port_bridge_dev_get(dp);
	struct net_device *lag = dsa_port_lag_dev_get(dp);
	struct dsa_port *other;

	dsa_switch_for_each_user_port(other, dp->ds)
		if ((ports & BIT_ULL(other->index)) &&
		    (other == dp || (br && dsa_port_bridge_dev_get(other) == br) ||
		     (lag && dsa_port_lag_dev_get(other) == lag)))
			return true;

	return false;
}

/* The tag gate matches the ingress port through SPM. Where nobody has verified that
 * this holds the port of a LAG member, a rule might miss its frames while the router
 * MAC still matches. So no router MAC that needs the gate may cover such a member.
 */
static bool otto_l3tbl_gate_sees(struct otto_l3_ctrl *ctrl, struct dsa_port *dp)
{
	struct otto_dsa_priv *priv = ctrl->priv;

	return priv->pie->spm_tells_lag_members || !otto_l3tbl_shares_with(dp, priv->lagmembers);
}

/* The device that receives the frames of a port outside of a bridge: the LAG it
 * is in, or the port itself. NULL where the CPU has to route them all: in a
 * bridge that is not offloaded, with an upper for VID 0, or in an offloaded LAG
 * the tag gate may not see.
 */
static struct net_device *otto_l3tbl_router_mac_port_dev(struct otto_l3_ctrl *ctrl,
							 struct dsa_port *dp)
{
	struct net_device *master = netdev_master_upper_dev_get(dp->user);
	struct net_device *dev = dp->user;

	if (master && netif_is_lag_master(master))
		dev = master;

	if (!otto_l3tbl_router_mac_receiver(dev) || otto_l3tbl_has_vlan0_upper(dev) ||
	    !otto_l3tbl_gate_sees(ctrl, dp))
		return NULL;

	return dev;
}

/* Whether @upper, on top of such a device, takes the frames with its 802.1Q tag */
static bool otto_l3tbl_router_mac_takes_vlan(struct net_device *upper)
{
	return is_vlan_dev(upper) && vlan_dev_vlan_proto(upper) == htons(ETH_P_8021Q) &&
	       otto_l3tbl_router_mac_takes(upper);
}

/* Whether the switch may route for @br, the bridge of @dp without VLAN filtering.
 * Not for an 802.1ad one: its ports parse the outer tag too, and the tag gate would
 * let a frame with only that one through as untagged. Nor with an upper for VID 0,
 * or with an offloaded LAG in it that the gate may not see.
 */
static bool otto_l3tbl_unaware_bridge_takes(struct otto_l3_ctrl *ctrl, struct dsa_port *dp,
					    struct net_device *br)
{
	return !ctrl->priv->ports[dp->index].qinq && otto_l3tbl_router_mac_takes(br) &&
	       !otto_l3tbl_has_vlan0_upper(br) && otto_l3tbl_gate_sees(ctrl, dp);
}

/* A standalone port puts all its frames into VID 0, tagged or not, and so do
 * the ports of a LAG outside of a bridge. Only the port, or the trunk of an
 * offloaded LAG, tells them from the frames of the other ones. Which tag they
 * came with is left to the tag gate.
 */
static int otto_l3tbl_router_mac_collect_port(struct otto_l3_ctrl *ctrl, int n,
					      struct dsa_port *dp)
{
	int group = otto_lag_find_group_from_port(ctrl->priv, dp->index);
	const struct otto_l3tbl_router_mac from = {
		.p_type = group >= 0,
		.p_mask = true,
		.p_id = group >= 0 ? group : dp->index,
		.p_id_mask = 0x3f,
	};
	struct net_device *dev = otto_l3tbl_router_mac_port_dev(ctrl, dp);
	struct net_device *upper;
	struct list_head *iter;

	if (!dev)
		return n;

	if (otto_l3tbl_router_mac_takes(dev))
		n = otto_l3tbl_router_mac_want(ctrl, n, dev, &from);

	netdev_for_each_upper_dev_rcu(dev, upper, iter)
		if (otto_l3tbl_router_mac_takes_vlan(upper))
			n = otto_l3tbl_router_mac_want(ctrl, n, upper, &from);

	return n;
}

/* The MACs Linux routes on, in rmac_want, each only with the VID, and where that
 * says too little the port, on which its device receives. Uppers other than
 * direct VLAN ones, such as macvlans, are left to the CPU, and so is what needs
 * the tag gate where that is not in place for all of its ports: @unsafe_ports are
 * those without. Called under RTNL.
 */
static int otto_l3tbl_router_mac_collect(struct otto_l3_ctrl *ctrl, u64 unsafe_ports)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct otto_l3tbl_router_mac from = {};
	struct net_device *br;
	struct dsa_port *dp;
	unsigned int num;
	int n = 0;

	ASSERT_RTNL();

	dsa_switch_for_each_user_port(dp, priv->ds) {
		if (!priv->ports[dp->index].bridged) {
			if (!otto_l3tbl_shares_with(dp, unsafe_ports))
				n = otto_l3tbl_router_mac_collect_port(ctrl, n, dp);
			continue;
		}

		br = dsa_port_bridge_dev_get(dp);
		if (!br || !otto_fdb_first_bridge_port(priv->ds, dp, br) ||
		    !otto_l3tbl_router_mac_receiver(br))
			continue;

		if (priv->ports[dp->index].vlan_filtering) {
			n = otto_l3tbl_router_mac_collect_bridge(ctrl, n, br);
			continue;
		}

		/* All frames of the bridge are in its reserved VID */
		num = dsa_port_bridge_num_get(dp);
		if (num >= OTTO_DSA_MAX_BRIDGES || !priv->bridge_vid[num] ||
		    !otto_l3tbl_unaware_bridge_takes(ctrl, dp, br) ||
		    otto_l3tbl_shares_with(dp, unsafe_ports))
			continue;

		from.vid = priv->bridge_vid[num];
		n = otto_l3tbl_router_mac_want(ctrl, n, br, &from);
	}

	return n;
}

/* Whether a valid one of the @n entries in @table matches the same frames as @m */
static bool otto_l3tbl_router_mac_in(const struct otto_l3tbl_router_mac *table, int n,
				     const struct otto_l3tbl_router_mac *m)
{
	for (int i = 0; i < n; i++)
		if (table[i].valid && otto_l3tbl_router_mac_same(&table[i], m))
			return true;

	return false;
}

/* Clears the router MACs that are not among the first @n of rmac_want, and those
 * in an unknown state. The others are not touched.
 */
static int otto_l3tbl_router_mac_prune(struct otto_l3_ctrl *ctrl, int n)
{
	int i, ret, err = 0;

	guard(mutex)(ctrl->lock);

	for_each_set_bit(i, ctrl->router_mac_bm, MAX_ROUTER_MACS) {
		if (ctrl->rmac_have[i].valid &&
		    otto_l3tbl_router_mac_in(ctrl->rmac_want, n, &ctrl->rmac_have[i]))
			continue;

		ret = otto_l3tbl_router_mac_clear(ctrl, i);
		err = err ?: ret;
	}

	return err;
}

/* Writes those of the first @n of rmac_want that the table does not hold yet. An
 * entry that could not be written is in an unknown state: it stays marked in
 * router_mac_bm without a valid rmac_have, and the next run clears it.
 */
static int otto_l3tbl_router_mac_add(struct otto_l3_ctrl *ctrl, int n)
{
	int i, ret, err = 0;

	guard(mutex)(ctrl->lock);

	for (int k = 0; k < n; k++) {
		if (otto_l3tbl_router_mac_in(ctrl->rmac_have, MAX_ROUTER_MACS,
					     &ctrl->rmac_want[k]))
			continue;

		i = find_first_zero_bit(ctrl->router_mac_bm, MAX_ROUTER_MACS);
		if (i >= MAX_ROUTER_MACS)
			return err ?: -ENOSPC;

		/* A write that fails may still reach the hardware */
		set_bit(i, ctrl->router_mac_bm);
		ctrl->rmac_have[i].valid = false;
		ret = ctrl->cfg->set_router_mac(ctrl, i, &ctrl->rmac_want[k]);
		if (!ret)
			ctrl->rmac_have[i] = ctrl->rmac_want[k];
		err = err ?: ret;
	}

	return err;
}

/* A rule of the tag gate is for a MAC in bits 63:16 of its key. With this bit it is
 * only for the frames with a tag that has a VID, not for those with a priority tag.
 */
#define OTTO_L3TBL_GATE_TAGGED	BIT_ULL(12)

static u64 otto_l3tbl_gate_key(const struct net_device *dev, u64 tag)
{
	return ether_addr_to_u64(dev->dev_addr) << 16 | tag;
}

/* IPv4 and IPv6 frames. The router MACs are only looked up after the VACL phase, so
 * match the MAC itself. In that phase the tag is still the one the frame came with.
 */
static void otto_l3tbl_gate_match(const struct otto_pie_set_rule *r, struct pie_rule *pr)
{
	pr->phase = PHASE_VACL;
	pr->frame_type = 2;
	pr->frame_type_m = 2;
	u64_to_ether_addr(r->key >> 16, pr->dmac);
	eth_broadcast_addr(pr->dmac_m);
	if (r->key & OTTO_L3TBL_GATE_TAGGED) {
		pr->itag_exist = true;
		pr->itag_exist_m = true;
		pr->itag_fmt = false;
		pr->itag_fmt_m = true;
	}
}

/* A VID to let through: the rule does nothing, but the trap no longer sees the frame */
static void otto_l3tbl_gate_fill(struct otto_dsa_priv *priv, const struct otto_pie_set_rule *r,
				 struct pie_rule *pr)
{
	otto_l3tbl_gate_match(r, pr);
	pr->itag = r->key & VLAN_VID_MASK;
	pr->itag_m = VLAN_VID_MASK;
}

/* Bypasses nothing, so that a frame tc has dropped stays dropped */
static void otto_l3tbl_gate_trap_fill(struct otto_dsa_priv *priv,
				      const struct otto_pie_set_rule *r, struct pie_rule *pr)
{
	otto_l3tbl_gate_match(r, pr);
	pr->fwd_sel = true;
	pr->fwd_act = PIE_ACT_REDIRECT_TO_PORT;
	pr->fwd_data = priv->r->cpu_port;
}

/* Trap the frames to the MAC of @dev, all or only the tagged ones. Returns the port
 * if there is no room for the rule.
 */
static u64 otto_l3tbl_gate_trap(struct otto_l3_ctrl *ctrl, const struct dsa_port *dp,
				const struct net_device *dev, u64 tagged)
{
	u64 port = BIT_ULL(dp->index);

	if (!otto_pie_set_want(&ctrl->gate_traps, otto_l3tbl_gate_key(dev, tagged), 0, port))
		return 0;

	dev_warn_once(ctrl->dev, "tag gate full, ports with more MACs route through the CPU\n");

	return port;
}

/* A standalone port, or its LAG, takes the untagged frames to its own MAC, and an
 * 802.1Q upper those with its VID to the upper's MAC. Let the latter through, and
 * trap the other tagged frames to the MAC of the port. Where an upper has another
 * MAC, or the port itself does not route, trap all other frames to that MAC.
 */
static u64 otto_l3tbl_gate_collect_port(struct otto_l3_ctrl *ctrl, struct dsa_port *dp)
{
	struct net_device *dev = otto_l3tbl_router_mac_port_dev(ctrl, dp);
	struct net_device *upper;
	struct list_head *iter;
	u64 untrapped = 0, key;
	bool takes;

	if (!dev)
		return 0;

	takes = otto_l3tbl_router_mac_takes(dev);
	if (takes)
		untrapped |= otto_l3tbl_gate_trap(ctrl, dp, dev, OTTO_L3TBL_GATE_TAGGED);

	netdev_for_each_upper_dev_rcu(dev, upper, iter) {
		if (!otto_l3tbl_router_mac_takes_vlan(upper))
			continue;

		key = otto_l3tbl_gate_key(upper, OTTO_L3TBL_GATE_TAGGED | vlan_dev_vlan_id(upper));
		if (otto_pie_set_want(&ctrl->gate, key, 0, BIT_ULL(dp->index)))
			dev_warn_once(ctrl->dev,
				      "tag gate full, more VLANs on the switch's ports go through the CPU\n");
		if (!takes || !ether_addr_equal(upper->dev_addr, dev->dev_addr))
			untrapped |= otto_l3tbl_gate_trap(ctrl, dp, upper, 0);
	}

	return untrapped;
}

/* As otto_l3pie_gate_collect(), but only for what the router MACs do not tell
 * apart. On a bridge with VLAN filtering they match the VID, so its ports need no
 * gate. All frames of a bridge without it are in one VID: the untagged ones are
 * the bridge's, the tagged ones at most those of a VLAN upper of it, which the
 * switch does not route. Each rule names a MAC, so that frames that are only
 * bridged pass the gate. Returns the ports whose traps do not all fit. Called
 * under RTNL.
 */
static u64 otto_l3tbl_gate_collect(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	struct net_device *br;
	struct dsa_port *dp;
	u64 untrapped = 0;

	ASSERT_RTNL();

	ctrl->gate.n = 0;
	ctrl->gate_traps.n = 0;
	dsa_switch_for_each_user_port(dp, priv->ds) {
		if (!priv->ports[dp->index].bridged) {
			untrapped |= otto_l3tbl_gate_collect_port(ctrl, dp);
			continue;
		}

		br = dsa_port_bridge_dev_get(dp);
		if (br && !priv->ports[dp->index].vlan_filtering &&
		    otto_l3tbl_unaware_bridge_takes(ctrl, dp, br))
			untrapped |= otto_l3tbl_gate_trap(ctrl, dp, br, OTTO_L3TBL_GATE_TAGGED);
	}

	return untrapped;
}

/* Clears the router MACs no device receives on any more, and those that need a rule
 * of the tag gate which is yet to be written or taken away: they may still be wanted,
 * but not without it. Writes neither new router MACs nor the gate. @untrapped are the
 * ports the gate has no room for, @stale those whose rules change. Returns how many
 * entries of rmac_want may be there with the gate as it is, or an error if one could
 * not be cleared.
 */
static int otto_l3tbl_router_mac_prune_needed(struct otto_l3_ctrl *ctrl, u64 *untrapped,
					      u64 *stale)
{
	int n, err;

	*untrapped = otto_l3tbl_gate_collect(ctrl);
	*stale = otto_pie_set_stale_ports(&ctrl->gate) |
		 otto_pie_set_stale_ports(&ctrl->gate_traps);

	n = otto_l3tbl_router_mac_collect(ctrl, *untrapped | *stale);
	err = otto_l3tbl_router_mac_prune(ctrl, n);

	return err ?: n;
}

/* A router MAC is what makes the switch route what arrives on that MAC, so the
 * table follows the devices Linux receives on rather than the routes. The ones to
 * go are cleared first and make room for the new ones, and those that stay are
 * not touched.
 *
 * None is there without the tag gate it needs. Where that changes, the CPU routes
 * until it is written, and as long as that fails. The order of the rules does not
 * matter then. While a router MAC cannot be cleared, the gate stays as it is.
 * Called under RTNL and resource_lock.
 */
int otto_l3tbl_router_mac_sync(struct otto_l3_ctrl *ctrl)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	int n, err, gate_err = 0;
	u64 untrapped, stale;

	n = otto_l3tbl_router_mac_prune_needed(ctrl, &untrapped, &stale);
	if (n < 0) {
		err = n;
		goto out;
	}

	if (stale) {
		gate_err = otto_pie_set_sync(priv, &ctrl->gate_traps) ?:
			   otto_pie_set_sync(priv, &ctrl->gate);
		if (gate_err)
			dev_err(ctrl->dev, "tag gate not written, its ports route through the CPU: %d\n",
				gate_err);
		else
			n = otto_l3tbl_router_mac_collect(ctrl, untrapped);
	}

	err = otto_l3tbl_router_mac_add(ctrl, n);
out:
	if (err)
		dev_err(ctrl->dev, "router MACs not written: %d\n", err);

	return err ?: gate_err;
}

/* Read back an egress interface descriptor, the layout written below. */
void otto_l3tbl_930x_get_egress_intf(struct otto_l3_ctrl *ctrl, int idx,
				     struct otto_l3tbl_intf *intf)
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

/* Set an egress interface (idx < 0x80). Longan's ICMP redirect action fields
 * encode 0: TRAP2CPU, 1: DROP, 2: FORWARD, 3: COPY2CPU, 4: TRAP2MASTERCPU,
 * 5: COPY2MASTERCPU. This applies to both IP families and the PBR fields.
 */
int otto_l3tbl_930x_set_egress_intf(struct otto_l3_ctrl *ctrl, int idx,
				    struct otto_l3tbl_intf *intf)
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

static void otto_l3tbl_930x_dump_route_ctrl(struct otto_dsa_priv *priv)
{
	u32 ipuc = 0, ipmc = 0, ip6uc = 0, ip6mc = 0;

	regmap_read(priv->map, RTL930X_L3_IPUC_ROUTE_CTRL, &ipuc);
	regmap_read(priv->map, RTL930X_L3_IPMC_ROUTE_CTRL, &ipmc);
	regmap_read(priv->map, RTL930X_L3_IP6UC_ROUTE_CTRL, &ip6uc);
	regmap_read(priv->map, RTL930X_L3_IP6MC_ROUTE_CTRL, &ip6mc);

	pr_debug("L3_IPUC_ROUTE_CTRL %08x, IPMC_ROUTE %08x, IP6UC_ROUTE %08x, IP6MC_ROUTE %08x\n",
		 ipuc, ipmc, ip6uc, ip6mc);
}

/* A warm boot or an earlier driver can leave routes outside our software
 * lists. Clear them before rebuilding the current software routes.
 */
int otto_l3tbl_930x_routes_clear(struct otto_l3_ctrl *ctrl)
{
	const enum otto_table_id tables[] = {
		RTL9300_TBL_L3_HOST_ROUTE_IPUC,
		RTL9300_TBL_L3_PREFIX_ROUTE_IPUC,
	};
	u32 host_empty[5] = {};
	u32 prefix_empty[11] = {};
	int handle, rows, err;

	for (int i = 0; i < ARRAY_SIZE(tables); i++) {
		rows = otto_table_rows(tables[i]);
		if (rows < 0)
			return rows;
		handle = otto_table_acquire(tables[i]);
		if (handle < 0)
			return handle;
		for (int row = 0; row < rows; row++) {
			if (!i && (row & 7) >= 6)
				continue;
			if (!i)
				err = __otto_table_write(handle, row, &host_empty);
			else
				err = __otto_table_write(handle, row, &prefix_empty);
			if (err) {
				otto_table_release(handle);
				return err;
			}
			if (!(row % 64))
				cond_resched();
		}
		otto_table_release(handle);
	}
	return 0;
}

/* Longan nextHop_create() supports CPU-action next hops for normal routes,
 * encoding DMAC_IDX = 0x7ffe. Reserve its nonzero null-interface CPU next-hop
 * ID while routes may use it. Interface 127 is outside the interface
 * allocator (0..63); the null destination never uses its rewrite fields.
 * Check every transfer before allowing a FIB entry to reference this fallback.
 */
int otto_l3tbl_930x_cpu_nh_setup(struct otto_l3_ctrl *ctrl)
{
	u32 intf[2] = { ROUTE_MTU_ID, ROUTE_MTU_ID << 28 };
	u32 next = (NEXTHOP_TRAP2CPU << 7) | CPU_NH_INTF;
	u32 intf_read[2], next_read;
	int err;

	BUILD_BUG_ON(CPU_NH_ID < MAX_ROUTES || CPU_NH_ID >= MAX_ROUTES + MAX_HOST_ROUTES);
	BUILD_BUG_ON(CPU_NH_INTF < MAX_SMACS);
	err = otto_table_write(RTL9300_TBL_L3_EGR_INTF, CPU_NH_INTF, &intf);
	if (err)
		return err;
	err = otto_table_read(RTL9300_TBL_L3_EGR_INTF, CPU_NH_INTF, &intf_read);
	if (err)
		return err;
	if ((intf_read[0] & GENMASK(20, 0)) != intf[0] ||
	    (intf_read[1] & GENMASK(30, 0)) != intf[1])
		return -EIO;
	err = otto_table_write(RTL9300_TBL_L3_NEXTHOP, CPU_NH_ID, &next);
	if (err)
		return err;
	err = otto_table_read(RTL9300_TBL_L3_NEXTHOP, CPU_NH_ID, &next_read);
	if (err)
		return err;
	return (next_read & GENMASK(21, 0)) == next ? 0 : -EIO;
}

/* Configure L3 routing settings of the device:
 * - MTUs
 * - Egress interface
 * - The router's MAC address on which routed packets are expected
 * - MAC addresses used as source macs of routed packets
 */
int otto_l3tbl_930x_setup(struct otto_l3_ctrl *ctrl)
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
		if (otto_l3tbl_930x_set_smac(ctrl, i, 0))
			uncleared++;
	if (uncleared)
		dev_err(ctrl->dev, "%d source MACs not cleared\n", uncleared);

	/* Likewise all router MACs: an entry of the bootloader would route too */
	uncleared = 0;
	mutex_lock(ctrl->lock);
	for (int i = 0; i < MAX_ROUTER_MACS; i++)
		if (otto_l3tbl_router_mac_clear(ctrl, i))
			uncleared++;
	mutex_unlock(ctrl->lock);
	if (uncleared)
		dev_err(ctrl->dev, "%d router MACs not cleared\n", uncleared);

	/* Configure the default L3 hash algorithm: selection 0 = 0, selection 1 = 1 */
	err = regmap_write_bits(priv->map, RTL930X_L3_HOST_TBL_CTRL, BIT(2), 0);
	if (err)
		return err;
	err = regmap_write_bits(priv->map, RTL930X_L3_HOST_TBL_CTRL, BIT(3), BIT(3));
	if (err)
		return err;

	otto_l3tbl_930x_dump_route_ctrl(priv);
	/* A packet whose hop count runs out is answered, not dropped: the
	 * action for it is TTL_FAIL_ACT at bit 17 and HL_FAIL_ACT at bit
	 * 21, two bits each, and the Realtek GPL SDK lists the values as
	 * drop, trap to CPU, trap to master CPU in that order
	 * (dal_longan_l3.c, _actIpucRouteCtrlTtlFail and
	 * _actIp6ucRouteCtrlHlFail). Packets with IPv4 options or a hop-by-hop
	 * header go to the CPU as well: HDR_OPT_ACT, bits 14:12, and HBH_ACT,
	 * bits 12:10, count 0 drop, 1 trap to CPU, 2 route
	 * (_actIpucRouteCtrlHdrOpt and _actIp6ucRouteCtrlHbh).
	 */
	err = regmap_write(priv->map, RTL930X_L3_IPUC_ROUTE_CTRL, 0x00021001);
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

	otto_l3tbl_930x_dump_route_ctrl(priv);

	/* Trap non-ip traffic to the CPU-port (e.g. ARP so we stay reachable) */
	err = regmap_write_bits(priv->map, RTL930X_L3_IP_ROUTE_CTRL, 0x3 << 8, 0x1 << 8);
	if (err)
		return err;
	regmap_read(priv->map, RTL930X_L3_IP_ROUTE_CTRL, &v);
	pr_debug("L3_IP_ROUTE_CTRL %08x\n", v);

	/* PORT_ISO_RESTRICT_ROUTE_CTRL? */

	/* Do not use prefix route 0 because of HW limitations */
	set_bit(0, ctrl->route_use_bm);

	return otto_pie_set_init(priv, &ctrl->gate, OTTO_PIE_GATE, otto_l3tbl_gate_fill) ?:
	       otto_pie_set_init(priv, &ctrl->gate_traps, OTTO_PIE_GATE_TRAP,
				 otto_l3tbl_gate_trap_fill);
}

static int otto_l3tbl_alloc_egress_intf(struct otto_l3_ctrl *ctrl, u64 mac, int vlan,
				    u8 mtu_id)
{
	struct otto_l3tbl_intf intf = {};
	int free_mac = -1, err;
	u64 m;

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

/* A device that took another MAC, went down or goes away no longer receives on
 * its router MACs. Clear them before the event is over, or the switch would go
 * on routing to them until isolation_work has run. Only clear: that work writes
 * the new ones, and clears again what could not be cleared here. It writes the tag
 * gate as well, so clear the router MACs that need another one too: a port that
 * took another MAC may have left the old one to a VLAN upper, and the old gate
 * lets untagged frames to it through. Called under RTNL, with the change already
 * made to the device, and takes resource_lock.
 */
void otto_l3tbl_router_mac_prune_stale(struct otto_l3_ctrl *ctrl)
{
	u64 untrapped, stale;

	guard(mutex)(&ctrl->resource_lock);
	otto_l3tbl_router_mac_prune_needed(ctrl, &untrapped, &stale);
}

void otto_l3tbl_router_mac_cleanup(struct otto_l3_ctrl *ctrl)
{
	int i, uncleared = 0;

	/* Without the driver nothing may be routed */
	mutex_lock(ctrl->lock);
	for_each_set_bit(i, ctrl->router_mac_bm, MAX_ROUTER_MACS)
		if (otto_l3tbl_router_mac_clear(ctrl, i))
			uncleared++;
	mutex_unlock(ctrl->lock);

	/* A router MAC that is still there needs the tag gate */
	if (uncleared) {
		dev_err(ctrl->dev, "%d router MACs not cleared\n", uncleared);
		return;
	}

	/* RTL83xx keep theirs: it is not for router MACs */
	if (!ctrl->cfg->set_router_mac)
		return;

	ctrl->gate.n = 0;
	ctrl->gate_traps.n = 0;
	if (otto_pie_set_sync(ctrl->priv, &ctrl->gate) ||
	    otto_pie_set_sync(ctrl->priv, &ctrl->gate_traps))
		dev_err(ctrl->dev, "tag gate not cleared\n");
}

/* The host table holds one entry per address, and the local table is looked up
 * before main: while an address is the switch's own, the entry is the local
 * route's, and a host route from main for that address keeps out of it.
 */
bool otto_l3tbl_host_shadowed(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route *q;

	if (!r->is_host_route || r->tb_id == RT_TABLE_LOCAL)
		return false;

	list_for_each_entry(q, &ctrl->routes_list, list)
		if (q != r && q->is_host_route && q->tb_id == RT_TABLE_LOCAL &&
		    q->attr.type == r->attr.type && q->dst_ip == r->dst_ip)
			return true;

	return false;
}

/* A local route just took the entry of its address: a host route from main for
 * it keeps what it last wrote in memory, for otto_l3tbl_host_unshadow(), and
 * reports that its traffic traps now.
 */
static void otto_l3tbl_host_shadow(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route *q;

	list_for_each_entry(q, &ctrl->routes_list, list) {
		if (q == r || !q->is_host_route || q->tb_id == RT_TABLE_LOCAL ||
		    q->attr.type != r->attr.type || q->dst_ip != r->dst_ip ||
		    !q->attr.valid)
			continue;

		q->hw_forward = false;
		otto_l3_fib4_flags_set(ctrl, q, false, true, false);
	}
}

/* The address is the switch's no longer: a host route from main for it gets
 * the entry back, as it last wrote it
 */
static void otto_l3tbl_host_unshadow(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route *q;
	int slot;

	list_for_each_entry(q, &ctrl->routes_list, list) {
		if (q == r || !q->is_host_route || q->tb_id == RT_TABLE_LOCAL ||
		    q->attr.type != r->attr.type || q->dst_ip != r->dst_ip ||
		    !q->attr.valid)
			continue;

		slot = ctrl->cfg->find_slot(ctrl, q, false);
		if (slot >= 0 && !ctrl->cfg->host_route_write(ctrl, slot, q)) {
			q->hw_forward = otto_l3_route_offloaded(ctrl) &&
					q->attr.action == ROUTE_ACT_FORWARD;
			otto_l3_fib4_flags_set(ctrl, q, q->attr.action == ROUTE_ACT_FORWARD,
					       q->attr.action != ROUTE_ACT_FORWARD, false);
		} else {
			q->hw_forward = false;
			otto_l3_fib4_flags_set(ctrl, q, false, false, true);
		}
		return;
	}
}

int otto_l3tbl_host_install(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	int slot, err;

	if (otto_l3tbl_host_shadowed(ctrl, r)) {
		dev_dbg(ctrl->dev, "%pI4 is an address of the switch, its entry stays\n",
			&r->dst_ip);
		return 0;
	}

	slot = ctrl->cfg->find_slot(ctrl, r, true);
	if (slot == -ENOENT)
		slot = ctrl->cfg->find_slot(ctrl, r, false);
	if (slot == -ENOSPC)
		dev_err(ctrl->dev, "no slot for host route %pI4\n", &r->dst_ip);
	if (slot < 0)
		return slot;

	dev_dbg(ctrl->dev, "Got slot for route: %d\n", slot);
	err = ctrl->cfg->host_route_write(ctrl, slot, r);
	if (!err && r->tb_id == RT_TABLE_LOCAL)
		otto_l3tbl_host_shadow(ctrl, r);
	return err;
}

int otto_l3tbl_host_rewrite(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	int slot;

	if (otto_l3tbl_host_shadowed(ctrl, r))
		return 0;

	slot = ctrl->cfg->find_slot(ctrl, r, true);
	if (slot >= 0)
		return ctrl->cfg->host_route_write(ctrl, slot, r);
	if (slot != -ENOENT)
		return slot;

	return 0;
}

void otto_l3tbl_host_remove(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	int id;

	if (otto_l3tbl_host_shadowed(ctrl, r)) {
		/* The entry for the address is the local route's */
		return;
	}

	id = ctrl->cfg->find_slot(ctrl, r, true);
	if (id >= 0) {
		dev_dbg(ctrl->dev, "Got id for host route: %d\n", id);
		r->attr.valid = false;
		ctrl->cfg->host_route_write(ctrl, id, r);
	} else {
		dev_err(ctrl->dev, "Host route %pI4 was not in hardware\n",
			&r->dst_ip);
	}

	if (r->tb_id == RT_TABLE_LOCAL && !r->replaced)
		otto_l3tbl_host_unshadow(ctrl, r);
}

/* Drops a hold on an egress interface, and frees one no route holds any
 * more by zeroing its source MAC, which is what otto_l3tbl_alloc_egress_intf()
 * takes for a free one.
 */
static void otto_l3tbl_intf_put(struct otto_l3_ctrl *ctrl, int if_id)
{
	mutex_lock(ctrl->lock);

	if (if_id >= 0 && !--ctrl->intf_refs[if_id] && ctrl->cfg->set_smac(ctrl, if_id, 0))
		dev_err(ctrl->dev, "egress interface %d not freed\n", if_id);

	mutex_unlock(ctrl->lock);
}

/* The PIE rule has already been removed, so no packet can use this next hop.
 * Reset its stale contents before returning the row and shared resources.
 */
static void otto_l3tbl_flow_nexthop_release(struct otto_l3_ctrl *ctrl,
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

	otto_fdb_nexthop_del(ctrl->priv, &nh->fdb);
	otto_l3tbl_intf_put(ctrl, nh->if_id);
	otto_l3_dmac_put(ctrl, nh->dmac_id);
	clear_bit(nh->id - MAX_ROUTES, ctrl->host_route_use_bm);
	memset(nh, 0, sizeof(*nh));
	nh->if_id = -1;
	nh->dmac_id = -1;
}

/* A flow owns a next-hop row without installing any destination route. This
 * also handles on-link IPv4 hosts and default routes, which the FIB offload traps.
 * RTNL protects the output port topology; resource_lock serializes allocations
 * against the FIB and neighbour workers and flow deletion, which needs no RTNL.
 */
int otto_l3tbl_flow_nexthop_get(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh,
				u64 smac, u64 dmac, u16 vlan, int port)
{
	struct otto_l3_dmac key = { .mac = dmac };
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;
	struct otto_l2_entry e = {};
	u8 mac[ETH_ALEN];
	int idx, err;

	ASSERT_RTNL();
	if (!otto_l3tbl_fasttrack_enabled(priv) || !ctrl->cfg->set_nexthop)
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
	nh->fdb.mac = nh->gw = dmac;
	nh->fdb.rvid = vlan;
	nh->if_id = otto_l3tbl_alloc_egress_intf(ctrl, smac, vlan, FLOW_MTU_ID);
	if (nh->if_id < 0) {
		err = nh->if_id;
		goto release;
	}
	nh->dmac_id = otto_l3_dmac_get(ctrl, &key);
	if (nh->dmac_id < 0) {
		err = nh->dmac_id;
		goto release;
	}
	err = otto_fdb_nexthop_add(priv, &nh->fdb, port, nh->dmac_id);
	if (err)
		goto release;

	/* The entry, rather than a CPU-port fallback, must name the neighbour
	 * on exactly the physical port selected by the flowtable.
	 */
	mutex_lock(ctrl->lock);
	if (!otto_l2_holds(priv, nh->fdb.l2_id, nh->fdb.l2_seed, &e) || !e.next_hop ||
	    e.port != port || e.is_trunk || e.stack_dev || e.block_da || e.suspended) {
		err = -EAGAIN;
	} else {
		err = ctrl->cfg->set_nexthop(ctrl, nh->id, nh->fdb.l2_id, nh->if_id);
	}
	mutex_unlock(ctrl->lock);
	if (err)
		goto release;
	mutex_unlock(&ctrl->resource_lock);
	return 0;

release:
	otto_l3tbl_flow_nexthop_release(ctrl, nh);
unlock:
	mutex_unlock(&ctrl->resource_lock);
	return err;
}

void otto_l3tbl_flow_nexthop_put(struct otto_dsa_priv *priv, struct otto_l3_nexthop *nh)
{
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;

	if (!ctrl)
		return;
	mutex_lock(&ctrl->resource_lock);
	otto_l3tbl_flow_nexthop_release(ctrl, nh);
	mutex_unlock(&ctrl->resource_lock);
}

void otto_l3tbl_route_intf_put(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	otto_l3tbl_intf_put(ctrl, r->nh.if_id);
}

/* Whether every hold on an egress interface is a route out of this device */
static bool otto_l3tbl_intf_exclusive_to_dev(struct otto_l3_ctrl *ctrl, int if_id, int ifindex)
{
	struct otto_l3_route *r;
	unsigned int n = 0;

	list_for_each_entry(r, &ctrl->routes_list, list)
		if (r->nh.if_id == if_id && r->gw_ifindex == ifindex)
			n++;

	return n == ctrl->intf_refs[if_id];
}

int otto_l3tbl_route_intf_get(struct otto_l3_ctrl *ctrl, struct otto_l3_route *route,
			      struct net_device *ndev, int vlan)
{
	u64 mac = ether_addr_to_u64(ndev->dev_addr);

	/* vid = 0: Do not care about VID */
	route->nh.if_id = otto_l3tbl_alloc_egress_intf(ctrl, mac, vlan, ROUTE_MTU_ID);
	return route->nh.if_id < 0 ? route->nh.if_id : 0;
}

/* Routes out of a device that took a new MAC go out with that one as source:
 * each moves to an egress interface carrying it, and the next hop it has
 * programmed moves with it. This runs on the queue the neighbour work runs on,
 * which writes the same next hops, and under RTNL, as the FIB work does.
 */
void otto_l3tbl_egress_sync(struct otto_l3_ctrl *ctrl, struct net_device *dev, u64 mac)
{
	struct otto_l3_route *r;
	bool kept = false;
	int if_id, old;
	u64 m;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->gw_ifindex != dev->ifindex || r->nh.if_id < 0)
			continue;

		old = r->nh.if_id;
		if (!ctrl->cfg->get_smac(ctrl, old, &m) && m == mac)
			continue;

		/* An interface that only routes out of this device takes the
		 * new MAC where it is, which needs no free one
		 */
		if (otto_l3tbl_intf_exclusive_to_dev(ctrl, old, dev->ifindex)) {
			mutex_lock(ctrl->lock);
			if (ctrl->cfg->set_smac(ctrl, old, mac))
				kept = true;
			mutex_unlock(ctrl->lock);
			continue;
		}

		if_id = otto_l3tbl_alloc_egress_intf(ctrl, mac, r->nh.fdb.rvid,
					       ctrl->interfaces[old].ip4_mtu_id);
		if (if_id < 0) {
			kept = true;
			continue;
		}

		r->nh.if_id = if_id;
		if (if_id != old && r->nh.gw && ctrl->cfg->set_nexthop)
			ctrl->cfg->set_nexthop(ctrl, r->nh.id, r->nh.fdb.l2_id, r->nh.if_id);
		otto_l3tbl_intf_put(ctrl, old);
	}

	if (kept)
		dev_err(ctrl->dev, "routes out of %s keep their old source MAC\n", dev->name);
}

/* A destination with no row of its own misses the route lookup, and the miss
 * is a drop the hardware gives no way to change: the Realtek GPL SDK carries a
 * lookup miss action in the multicast route controls and in neither of the
 * unicast ones (rtk_longan_regField_list.c, L3_IP6MC_ROUTE_CTRL against
 * L3_IP6UC_ROUTE_CTRL). The router MACs match on every interface Linux routes
 * on, so that drop takes every IP frame addressed to one of them whose
 * destination this driver did not program, including on-link prefixes too
 * broad to resolve to a single neighbour.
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
static int otto_l3tbl_catchall_add(struct otto_l3_ctrl *ctrl, u8 type)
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

void otto_l3tbl_catchalls_init(struct otto_l3_ctrl *ctrl)
{
	struct device *dev = ctrl->dev;

	/* Before the notifiers, so no destination is dropped in the window
	 * where the tables are live and the routes have not arrived yet.
	 */
	if (otto_l3tbl_catchall_add(ctrl, ROUTE_TYPE_IP6UC))
		dev_err(dev, "no row for the IPv6 catch-all, destinations without one will be dropped\n");

	if (otto_l3tbl_catchall_add(ctrl, ROUTE_TYPE_IP4UC))
		dev_err(dev, "no row for the IPv4 catch-all, destinations without one will be dropped\n");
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
 * Rows are decoded by otto_l3tbl_930x_host_route_decode() and
 * otto_l3tbl_930x_route_decode(), the decoders the route readers use.
 */

static const char * const otto_l3tbl_930x_dump_type_name[4] = {
	"ip4uc", "ip4mc", "ip6uc", "ip6mc",
};

/* Indexed by ROUTE_ACT_*; multicast entries never reach this, so it is only
 * ever indexed with a value produced by the unicast decoders.
 */
static const char * const otto_l3tbl_930x_dump_action_name[4] = {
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
static const u8 otto_l3tbl_930x_prefix_widths[] = { 1, 2, V6_PREFIX_ROWS, 8 };

/* One valid entry, where it sits and the route it holds. Multicast entries
 * (type 1 and 3) only carry what word 0 says (valid, type, hence width): no
 * field position beyond that is in this driver or in the GPL SDK excerpts it
 * was written against, so decoded stays false and the dump prints '-' for
 * the rest.
 */
struct otto_l3tbl_930x_dump_record {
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
static bool otto_l3tbl_930x_dump_decode_host(const u32 *data, u32 addr,
					     struct otto_l3tbl_930x_dump_record *rec)
{
	memset(rec, 0, sizeof(*rec));
	rec->decoded = otto_l3tbl_930x_host_route_decode(data, &rec->rt);
	if (!rec->rt.attr.valid)
		return false;

	rec->addr = addr;
	rec->idx = (addr / 8) * 6 + (addr % 8);
	rec->width = otto_l3tbl_930x_slot_widths[rec->rt.attr.type];
	if (rec->decoded)
		rec->rt.prefix_len = rec->rt.attr.type == ROUTE_TYPE_IP4UC ? 32 : 128;

	return true;
}

/* Decode a prefix route row already fetched into @data (words 0-10 of the
 * RTL9300_TBL_L3_PREFIX_ROUTE_IPMC layout). Returns false if not valid.
 */
static bool otto_l3tbl_930x_dump_decode_prefix(const u32 *data, u32 addr,
					       struct otto_l3tbl_930x_dump_record *rec)
{
	memset(rec, 0, sizeof(*rec));
	rec->decoded = otto_l3tbl_930x_route_decode(data, &rec->rt);
	if (!rec->rt.attr.valid)
		return false;

	rec->is_prefix = true;
	rec->addr = addr;
	rec->idx = addr;
	rec->width = otto_l3tbl_930x_prefix_widths[rec->rt.attr.type];

	return true;
}

static const char *otto_l3tbl_930x_dump_ttl_label(bool dec, bool chk)
{
	if (dec && chk)
		return "chk,dec";
	if (chk)
		return "chk";
	if (dec)
		return "dec";
	return "-";
}

/* Find the next hops that send their packets to the CPU. They share an access
 * register with the route tables, so read them before acquiring one of those.
 */
static void otto_l3tbl_930x_dump_cpu_nexthops(struct otto_l3_ctrl *ctrl, unsigned long *cpu_nh)
{
	u16 dmac_idx, intf;

	for (int idx = 0; idx < MAX_ROUTES + MAX_HOST_ROUTES; idx++) {
		if (!(idx % 64))
			cond_resched();

		ctrl->cfg->get_nexthop(ctrl, idx, &dmac_idx, &intf);
		__assign_bit(idx, cpu_nh, dmac_idx == NEXTHOP_TRAP2CPU);
	}
}

static void otto_l3tbl_930x_dump_print(struct seq_file *m,
				       const struct otto_l3tbl_930x_dump_record *r,
				       const unsigned long *cpu_nh)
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
		snprintf(action, sizeof(action), "%s%s",
			 otto_l3tbl_930x_dump_action_name[rt->attr.action],
			 rt->attr.action == ROUTE_ACT_FORWARD &&
			 test_bit(rt->nh.id, cpu_nh) ? "*" : "");
		snprintf(nh_id, sizeof(nh_id), "%u", rt->nh.id);
		snprintf(dst_null, sizeof(dst_null), "%d", rt->attr.dst_null);
		snprintf(ttl, sizeof(ttl), "%s",
			 otto_l3tbl_930x_dump_ttl_label(rt->attr.ttl_dec, rt->attr.ttl_check));
		if (rt->attr.qos_as)
			snprintf(qos, sizeof(qos), "%u", rt->attr.qos_prio);

		if (rt->attr.type == ROUTE_TYPE_IP6UC)
			snprintf(dest, sizeof(dest), "%pI6c/%d", &rt->dst_ip6, rt->prefix_len);
		else
			snprintf(dest, sizeof(dest), "%pI4/%d", &rt->dst_ip, rt->prefix_len);
	}

	seq_printf(m, "%-7s%5u 0x%04x %4s %4s %5u 1 %-6s%4s %-48s %-7s%5s %4s %-8s %s\n",
		   r->is_prefix ? "prefix" : "host", r->idx, r->addr, hash, slot, r->width,
		   otto_l3tbl_930x_dump_type_name[r->rt.attr.type], hit, dest, action,
		   nh_id, dst_null, ttl, qos);
}

/* Sweep both tables in one call. A per-row seq_file iterator cannot do this
 * safely: seq_read_iter() advances the position past a row and then skips
 * its show() whenever the output buffer fills, which loses that row for good
 * because the position no longer identifies it. single_open() renders the
 * whole dump in one pass.
 */
static int otto_l3tbl_930x_dump_show(struct seq_file *m, void *v)
{
	DECLARE_BITMAP(cpu_nh, MAX_ROUTES + MAX_HOST_ROUTES);
	struct otto_l3_ctrl *ctrl = m->private;
	struct otto_l3tbl_930x_dump_record rec;
	unsigned int mc_seen = 0;
	u32 prefix_data[20];
	u32 host_data[11];
	unsigned int n;
	int handle;
	int rows;
	u32 addr;

	otto_l3tbl_930x_dump_cpu_nexthops(ctrl, cpu_nh);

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
		if (!otto_l3tbl_930x_dump_decode_host(host_data, addr, &rec)) {
			addr++;
			continue;
		}

		if (!rec.decoded)
			mc_seen++;

		otto_l3tbl_930x_dump_print(m, &rec, cpu_nh);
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
		if (!otto_l3tbl_930x_dump_decode_prefix(prefix_data, addr, &rec)) {
			addr++;
			continue;
		}

		if (!rec.decoded)
			mc_seen++;

		otto_l3tbl_930x_dump_print(m, &rec, cpu_nh);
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

static int otto_l3tbl_930x_route_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, otto_l3tbl_930x_dump_show, inode->i_private);
}

static const struct file_operations otto_l3tbl_930x_route_fops = {
	.owner   = THIS_MODULE,
	.open    = otto_l3tbl_930x_route_open,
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
static int otto_l3tbl_930x_nexthop_show(struct seq_file *m, void *v)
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
		struct otto_l3tbl_intf egr = {};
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

static int otto_l3tbl_930x_nexthop_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, otto_l3tbl_930x_nexthop_show, inode->i_private);
}

static const struct file_operations otto_l3tbl_930x_nexthop_fops = {
	.owner   = THIS_MODULE,
	.open    = otto_l3tbl_930x_nexthop_open,
	.read    = seq_read,
	.llseek  = seq_lseek,
	.release = single_release,
};

/* The L3 termination endpoints: only a frame whose destination MAC matches a
 * valid entry here reaches the route tables, and the action of that entry
 * decides what becomes of it. Print every valid entry decoded and raw.
 */
int otto_l3tbl_930x_router_mac_dump(struct otto_l3_ctrl *ctrl, struct seq_file *s)
{
	u32 data[7];
	u8 mac[ETH_ALEN], mask[ETH_ALEN];
	int err = 0;

	seq_printf(s, "offload_suspended %u\noffload_unknown %u\n",
		   ctrl->offload_suspended, ctrl->offload_unknown);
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

/* Every router MAC update holds the register lock, and every mode change the
 * resource lock as well.
 */
static int otto_l3tbl_router_mac_show(struct seq_file *m, void *v)
{
	struct otto_l3_ctrl *ctrl = m->private;
	int err;

	mutex_lock(&ctrl->resource_lock);
	mutex_lock(ctrl->lock);
	err = ctrl->cfg->router_mac_dump(ctrl, m);
	mutex_unlock(ctrl->lock);
	mutex_unlock(&ctrl->resource_lock);
	return err;
}
DEFINE_SHOW_ATTRIBUTE(otto_l3tbl_router_mac);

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
static int otto_l3tbl_930x_clear_hit_host(unsigned int *cleared, unsigned int *skipped_mc)
{
	struct otto_l3tbl_930x_dump_record rec;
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
		if (!otto_l3tbl_930x_dump_decode_host(data, addr, &rec)) {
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

/* Same as otto_l3tbl_930x_clear_hit_host(), for the prefix route table. */
static int otto_l3tbl_930x_clear_hit_prefix(unsigned int *cleared, unsigned int *skipped_mc)
{
	struct otto_l3tbl_930x_dump_record rec;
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
		if (!otto_l3tbl_930x_dump_decode_prefix(data, addr, &rec)) {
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

static ssize_t otto_l3tbl_930x_clear_hit_write(struct file *filp, const char __user *buf,
					       size_t count, loff_t *ppos)
{
	struct otto_l3_ctrl *ctrl = filp->private_data;
	unsigned int cleared = 0, skipped_mc = 0;
	int err;

	if (*ppos)
		return -EINVAL;

	err = otto_l3tbl_930x_clear_hit_host(&cleared, &skipped_mc);
	if (!err)
		err = otto_l3tbl_930x_clear_hit_prefix(&cleared, &skipped_mc);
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

static const struct file_operations otto_l3tbl_930x_clear_hit_fops = {
	.owner = THIS_MODULE,
	.open  = simple_open,
	.write = otto_l3tbl_930x_clear_hit_write,
};

void otto_l3tbl_930x_dbgfs_init(struct otto_l3_ctrl *ctrl)
{
	struct dentry *root = otto_l3_dbgfs_root(ctrl);

	if (!root)
		return;

	debugfs_create_file("routes", 0400, root, ctrl, &otto_l3tbl_930x_route_fops);
	debugfs_create_file("nexthops", 0400, root, ctrl, &otto_l3tbl_930x_nexthop_fops);
	debugfs_create_file("router_macs", 0400, root, ctrl, &otto_l3tbl_router_mac_fops);
	debugfs_create_file("clear_route_hits", 0200, root, ctrl, &otto_l3tbl_930x_clear_hit_fops);
}

/* Router MACs have no hardware-updated fields. Compare implemented bits only:
 * key VALID/type/port/interface, MAC, their masks, and the three-bit action.
 */
static bool otto_l3tbl_930x_mode_mac_equal(const u32 *a, const u32 *b)
{
	const u32 masks[7] = {
		GENMASK(20, 0), GENMASK(15, 0), U32_MAX, GENMASK(19, 0),
		GENMASK(15, 0), U32_MAX, RTL930X_ROUTER_MAC_ACT,
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(masks); i++)
		if ((a[i] ^ b[i]) & masks[i])
			return false;
	return true;
}

static int otto_l3tbl_930x_mode_mac_write(int row, const u32 *words)
{
	u32 data[7], check[7];
	int err;

	memcpy(data, words, sizeof(data));
	err = otto_table_write(RTL9300_TBL_L3_ROUTER_MAC, row, &data);
	if (err)
		return err;
	err = otto_table_read(RTL9300_TBL_L3_ROUTER_MAC, row, &check);
	if (err)
		return err;
	return otto_l3tbl_930x_mode_mac_equal(data, check) ? 0 : -EIO;
}

int otto_l3tbl_930x_offload_suspend(struct otto_l3_ctrl *ctrl)
{
	u32 data[7];
	int err;

	/* Snapshot every original action before changing the first entry. A
	 * failed transaction retains this snapshot for a later retry.
	 */
	if (!ctrl->offload_suspended) {
		for (int i = 0; i < MAX_ROUTER_MACS; i++) {
			err = otto_table_read(RTL9300_TBL_L3_ROUTER_MAC, i,
					      &ctrl->suspended_router_macs[i]);
			if (err)
				return err;
		}
		WRITE_ONCE(ctrl->offload_suspended, true);
	}
	for (int i = 0; i < MAX_ROUTER_MACS; i++) {
		err = otto_table_read(RTL9300_TBL_L3_ROUTER_MAC, i, &data);
		if (err)
			return err;
		if (!(data[0] & RTL930X_ROUTER_MAC_VALID))
			continue;
		data[6] = (data[6] & ~RTL930X_ROUTER_MAC_ACT) | ROUTER_MAC_ACT_TRAP2CPU;
		err = otto_l3tbl_930x_mode_mac_write(i, data);
		if (err)
			return err;
	}
	return 0;
}

int otto_l3tbl_930x_offload_resume(struct otto_l3_ctrl *ctrl)
{
	u32 data[7], saved[7];
	int err;

	if (!ctrl->offload_suspended)
		return 0;
	for (int i = 0; i < MAX_ROUTER_MACS; i++) {
		err = otto_table_read(RTL9300_TBL_L3_ROUTER_MAC, i, &data);
		if (err)
			return err;
		if (!(data[0] & RTL930X_ROUTER_MAC_VALID))
			continue;
		memcpy(saved, ctrl->suspended_router_macs[i], sizeof(saved));
		/* New router MACs created while suspended are ordinary routing
		 * endpoints. Preserve a prior action only for the same entry.
		 */
		saved[6] = data[6] & ~RTL930X_ROUTER_MAC_ACT;
		data[6] &= ~RTL930X_ROUTER_MAC_ACT;
		if (otto_l3tbl_930x_mode_mac_equal(data, saved))
			data[6] |= ctrl->suspended_router_macs[i][6] & RTL930X_ROUTER_MAC_ACT;
		err = otto_l3tbl_930x_mode_mac_write(i, data);
		if (err)
			return err;
	}
	WRITE_ONCE(ctrl->offload_suspended, false);
	return 0;
}

static bool otto_l3tbl_catchalls_present(struct otto_l3_ctrl *ctrl)
{
	struct otto_l3_route *r;
	unsigned int found = 0;

	list_for_each_entry(r, &ctrl->routes_list, list)
		if (!r->tb_id && !r->prefix_len && r->row >= FIRST_PREFIX_ROW)
			found |= BIT(r->attr.type);
	return (found & (BIT(ROUTE_TYPE_IP4UC) | BIT(ROUTE_TYPE_IP6UC))) ==
		(BIT(ROUTE_TYPE_IP4UC) | BIT(ROUTE_TYPE_IP6UC));
}

/* Called with offload suspended, as this clears the route tables. Rebuild from
 * current route objects, not a snapshot taken at the previous mode change:
 * FIB and neighbour events keep those objects current in either mode.
 */
static int otto_l3tbl_mode_rebuild(struct otto_l3_ctrl *ctrl)
{
	struct otto_l3_route *r;
	int err, slot;

	err = ctrl->cfg->routes_clear(ctrl);
	if (err)
		return err;
	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->is_host_route || r->row < FIRST_PREFIX_ROW)
			continue;
		err = ctrl->cfg->route_write(ctrl, r->row, r);
		if (err)
			return err;
	}
	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (!r->is_host_route || otto_l3tbl_host_shadowed(ctrl, r))
			continue;
		slot = ctrl->cfg->find_slot(ctrl, r, false);
		/* Its bucket is full. Leave the route out, as when it is added:
		 * otto_l3tbl_mode_report() flags it.
		 */
		if (slot == -ENOSPC)
			continue;
		if (slot < 0)
			return slot;
		err = ctrl->cfg->host_route_write(ctrl, slot, r);
		if (err)
			return err;
	}

	/* The fast age work passes over routes that do not forward in
	 * hardware. Place again, as it would, every forwarding route whose
	 * gateway entry changed while routing went through the CPU.
	 */
	if (!ctrl->route_offload)
		return 0;
	list_for_each_entry(r, &ctrl->routes_list, list)
		if (r->attr.action == ROUTE_ACT_FORWARD &&
		    !otto_fdb_nexthop_current(ctrl->priv, &r->nh.fdb))
			otto_l3_route_update_hw(ctrl, r, r->nh.fdb.mac);

	return 0;
}

static void otto_l3tbl_mode_report(struct otto_l3_ctrl *ctrl)
{
	struct otto_l3_route *r;
	bool in_hw;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		in_hw = r->is_host_route ? !otto_l3tbl_host_shadowed(ctrl, r) &&
			ctrl->cfg->find_slot(ctrl, r, true) >= 0 : r->row >= FIRST_PREFIX_ROW;
		r->hw_forward = in_hw && otto_l3_route_offloaded(ctrl) &&
				r->attr.action == ROUTE_ACT_FORWARD;
		if (r->attr.type == ROUTE_TYPE_IP4UC)
			otto_l3_fib4_flags_set(ctrl, r, r->hw_forward,
					    in_hw && !r->hw_forward, !in_hw);
		else if (IS_REACHABLE(CONFIG_IPV6) && r->attr.type == ROUTE_TYPE_IP6UC)
			otto_l3_fib6_flags_report(ctrl, r);
	}
}

/* Reserve the next hop that sends routed packets to the CPU, if the family uses
 * one. It must be valid before any route may name it.
 */
static int otto_l3tbl_cpu_nh_get(struct otto_l3_ctrl *ctrl)
{
	if (!ctrl->cfg->cpu_nh_setup)
		return 0;

	set_bit(CPU_NH_ID - MAX_ROUTES, ctrl->host_route_use_bm);
	ctrl->cpu_nh_reserved = true;

	return ctrl->cfg->cpu_nh_setup(ctrl);
}

static void otto_l3tbl_cpu_nh_put(struct otto_l3_ctrl *ctrl)
{
	if (!ctrl->cpu_nh_reserved)
		return;

	clear_bit(CPU_NH_ID - MAX_ROUTES, ctrl->host_route_use_bm);
	ctrl->cpu_nh_reserved = false;
}

/* Switch whether ordinary routes forward in hardware. Called under RTNL, never
 * under resource_lock.
 */
int otto_l3tbl_mode_set(struct otto_l3_ctrl *ctrl, bool route_offload)
{
	bool retry;
	int err;

	ASSERT_RTNL();
	if (!ctrl->offload_suspended && ctrl->route_offload == route_offload)
		return 0;

	mutex_lock(&ctrl->resource_lock);
	if (ctrl->prefix_rows_stale || !otto_l3tbl_catchalls_present(ctrl)) {
		err = -EAGAIN;
		goto unlock;
	}
	if (!route_offload && ctrl->cfg->cpu_nh_setup && !ctrl->cpu_nh_reserved &&
	    test_bit(CPU_NH_ID - MAX_ROUTES, ctrl->host_route_use_bm)) {
		err = -EBUSY;
		goto unlock;
	}
	retry = ctrl->offload_suspended;
	err = ctrl->cfg->offload_suspend(ctrl);
	if (err) {
		/* After a failed transition the tables may match neither mode:
		 * keep offload suspended. Otherwise no FIB entry has changed,
		 * so restore the old mode's forwarding where possible.
		 */
		if (!retry && ctrl->cfg->offload_resume(ctrl))
			goto recover;
		goto unlock;
	}
	WRITE_ONCE(ctrl->offload_unknown, false);
	WRITE_ONCE(ctrl->route_offload, route_offload);
	if (!route_offload) {
		err = otto_l3tbl_cpu_nh_get(ctrl);
		if (err)
			goto suspended;
	}
	err = otto_l3tbl_mode_rebuild(ctrl);
	if (err)
		goto suspended;
	err = ctrl->cfg->offload_resume(ctrl);
	if (err)
		goto recover;
	if (route_offload)
		otto_l3tbl_cpu_nh_put(ctrl);
	otto_l3tbl_mode_report(ctrl);
	goto unlock;

recover:
	/* Some packets trap while others may forward in hardware: trap them all
	 * again. If that fails too, it is not known which do.
	 */
	WRITE_ONCE(ctrl->offload_unknown, !!ctrl->cfg->offload_suspend(ctrl));
suspended:
	/* Keep offload suspended, and the CPU next hop if it is reserved, until
	 * a later write succeeds.
	 */
	otto_l3tbl_mode_report(ctrl);
	if (ctrl->offload_unknown)
		dev_err(ctrl->dev, "L3 mode transition failed (%d), some packets may still be routed in hardware\n",
			err);
	else
		dev_err(ctrl->dev, "L3 mode transition failed (%d), routing stays on the CPU\n",
			err);
unlock:
	mutex_unlock(&ctrl->resource_lock);
	return err;
}
