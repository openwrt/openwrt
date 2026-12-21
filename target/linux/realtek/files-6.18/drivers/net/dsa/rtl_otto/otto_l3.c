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
 * packets without the CPU. A directly connected IPv6 unicast /128 or
 * IPv4 unicast /32 can use the destination itself as the next hop. Only
 * the local and main tables are taken.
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
 * entries of that family into traps until those rules are gone, and so do
 * forwarding sysctls under which the kernel would not forward a packet that
 * came in through the switch (net.ipv4.ip_forward and the per-device IPv4
 * forwarding, net.ipv6.conf.all.forwarding, force_forwarding and
 * disable_ipv6). An event the driver could not take, for want of memory, has
 * the routes flushed and the FIB replayed.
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
 *   up to 1536 host routes. Trapped to the CPU: own and broadcast IPs, on-link
 *   prefixes, blackhole, unreachable and prohibit routes, routes through a
 *   device outside the switch, a nexthop object or a lightweight tunnel,
 *   multipath routes, IPv4 routes for one DSCP value or with an MTU of their
 *   own and, for IPv6, source-specific and RA-learnt routes and those with a
 *   locked MTU.
 *   Default routes have no entry, so their packets reach the CPU through the
 *   catch-all rows. Multicast routing is not offloaded, and all egress
 *   interfaces share one 1536 byte MTU. The programmed state is shown in
 *   debugfs, under realtek_otto_l3.
 * - RTL839x: IPv4 and IPv6 unicast routes through a gateway are forwarded,
 *   through the last 512 ingress PIE rules, after the ingress ACL ones, with
 *   the MAC of the device they go out of. IPv4 rules run up from the third
 *   rule, IPv6 ones down from the last. Up to 15 MACs besides the switch's
 *   own are taken; a route out of a device whose MAC finds no entry traps. A
 *   route counts its packets from when its gateway resolves, while a counter
 *   is free. The first pair of rules traps routed traffic during FIB replay,
 *   until the queued updates have reached hardware.
 * - RTL838x: as RTL839x, through the 512 PIE rules of the last two logical
 *   blocks, but all routes leave with the one switch MAC: a route out of a
 *   device with another MAC stays in software.
 * - RTL931x: not supported. FIB and neighbour events are ignored.
 */

#include <linux/debugfs.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/inet.h>
#include <linux/inetdevice.h>
#include <linux/jhash.h>
#include <linux/net.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <net/addrconf.h>
#include <net/arp.h>
#include <net/fib_notifier.h>
#include <net/ip6_fib.h>
#include <net/ndisc.h>
#include <net/netevent.h>
#include <net/nexthop.h>
#include <net/sock.h>
#include <uapi/linux/rtnetlink.h>

#include "otto_fdb.h"
#include "otto_l3.h"
#include "otto_l3flow.h"
#include "otto_l3pie.h"
#include "otto_l3tbl.h"
#include "otto_pie.h"
#include "otto_dsa.h"
#include "otto_vlan.h"

/* L3 Routing */
#define RTL838X_ROUTING_EXCPT_CTRL		0x3374
#define RTL839X_ROUTING_EXCPT_CTRL		0x100c

/* Whether ordinary routes forward in hardware right now. route_offload is what
 * was requested; offload stays suspended if that mode change failed.
 */
bool otto_l3_route_offloaded(struct otto_l3_ctrl *ctrl)
{
	return READ_ONCE(ctrl->route_offload) && !READ_ONCE(ctrl->offload_suspended);
}

/* Whether packets of this route may either trap or still forward in hardware,
 * see otto_l3tbl_mode_set(). A route that traps by itself does so in any case.
 */
static bool otto_l3_route_unknown(struct otto_l3_ctrl *ctrl, const struct otto_l3_route *r)
{
	return READ_ONCE(ctrl->offload_unknown) && r->attr.action == ROUTE_ACT_FORWARD;
}

struct otto_l3_net_event_work {
	struct work_struct work;
	struct otto_l3_ctrl *ctrl;
	struct neighbour *n;	/* held until the work has run */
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
	bool ipv6;
	bool dump;	/* IPv4 only: the route was there already, nothing has changed */
};

struct otto_l3_walk_data {
	struct otto_l3_ctrl *ctrl;
	int port;
};

/* A replay cannot repair a partial move: even a complete FIB dump does
 * not tell us where the stale hardware entries are.
 */
void otto_l3_mark_stale(struct otto_l3_ctrl *ctrl)
{
	ctrl->prefix_rows_stale = true;
	otto_l3pie_guard_set(ctrl, FIB_GUARD_BOTH);
}

/* Probe holds the work disabled through the first replay attempt, and a
 * work that is disabled does not queue: the request is noted first, for probe
 * to find once it has enabled the work.
 */
void otto_l3_resync_request(struct otto_l3_ctrl *ctrl, unsigned long delay)
{
	WRITE_ONCE(ctrl->resync_wanted, true);
	smp_mb(); /* pairs with the one after enable_delayed_work() in probe */
	queue_delayed_work(system_long_wq, &ctrl->resync_work, delay);
}

/* Prefix length of an IPv6 mask, i.e. how many leading bits are set */
int otto_l3_mask6_len(const struct in6_addr *mask)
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

static int otto_l3_port_lower_walk(struct net_device *lower, struct netdev_nested_priv *_priv)
{
	struct otto_l3_walk_data *data = (struct otto_l3_walk_data *)_priv->data;
	struct otto_dsa_priv *priv = data->ctrl->priv;
	struct otto_l3_ctrl *ctrl = data->ctrl;
	int ret = 0;
	int index;

	index = otto_dsa_port_from_netdev(lower, priv);
	data->port = index;
	if (index >= 0) {
		dev_dbg(ctrl->dev, "Found DSA-port, index %d\n", index);
		ret = 1;
	}

	return ret;
}

int otto_l3_port_dev_lower_find(struct net_device *dev, struct otto_l3_ctrl *ctrl)
{
	struct otto_l3_walk_data data;
	struct netdev_nested_priv _priv;

	data.ctrl = ctrl;
	data.port = -EINVAL;
	_priv.data = (void *)&data;

	netdev_walk_all_lower_dev(dev, otto_l3_port_lower_walk, &_priv);

	return data.port;
}

/* The port @dev is, or is a VLAN device of. Such a device reaches its hosts
 * through that port alone.
 */
int otto_l3_port_dev_find(struct net_device *dev, struct otto_l3_ctrl *ctrl)
{
	return otto_dsa_port_from_netdev(is_vlan_dev(dev) ? vlan_dev_real_dev(dev) : dev,
					 ctrl->priv);
}

/* One access at an entry's first row reads or writes the whole entry, so a
 * move copies that row alone
 */
#define V6_MOVE_ROWS		1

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

	otto_l3_mark_stale(ctrl);
	dev_err(ctrl->dev,
		"prefix route %d: row %d not moved, no prefix route will be placed again\n",
		r->id, row);
}

/* Open the row this route belongs at, pushing everything below it down. */
int otto_l3_route_place(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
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
			if (ctrl->cfg->fib_guard)
				ctrl->prefix_full |= FIB_GUARD_V6;
			dev_err_ratelimited(ctrl->dev, "prefix table full: %d IPv4, %d IPv6\n",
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
							 otto_l3_v6_row(ctrl, s), V6_MOVE_ROWS);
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

	if (last >= ctrl->cfg->prefix_rows ||
	    (v6_rows && otto_l3_v6_row(ctrl, v6_rows - 1) <= last)) {
		if (ctrl->cfg->fib_guard)
			ctrl->prefix_full |= FIB_GUARD_V4;
		dev_err_ratelimited(ctrl->dev, "prefix table full: %d IPv4, %d IPv6\n",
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
			if (ctrl->cfg->route_rows_move(ctrl, otto_l3_v6_row(ctrl, s - 1),
						       otto_l3_v6_row(ctrl, s), V6_MOVE_ROWS)) {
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

void otto_l3_fib4_flags_set(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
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

	if (offload && ((ctrl->guard_want | ctrl->guard_dirty) & FIB_GUARD_V4)) {
		fri.offload = false;
		fri.offload_failed = !!(ctrl->guard_dirty & FIB_GUARD_V4);
		fri.trap = !fri.offload_failed;
	}
	if (!otto_l3_route_offloaded(ctrl) && fri.offload) {
		fri.offload = false;
		fri.trap = true;
	}
	if (fri.trap && otto_l3_route_unknown(ctrl, r)) {
		fri.trap = false;
		fri.offload_failed = true;
	}
	if (r->fi)
		fib_alias_hw_flags_set(&init_net, &fri);
}

static void otto_l3_fib4_info_failed(struct otto_l3_ctrl *ctrl,
				     struct fib_entry_notifier_info *info)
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

	otto_l3pie_fib_failed(ctrl, ROUTE_TYPE_IP4UC);
	fib_alias_hw_flags_set(&init_net, &fri);
}

void otto_l3_fib4_trap_report(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	bool in_hw = r->is_host_route ? ctrl->cfg->find_slot(ctrl, r, true) >= 0 :
					r->row >= FIRST_PREFIX_ROW;

	otto_l3_fib4_flags_set(ctrl, r, false, in_hw, !in_hw);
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
		    q->is_host_route || q->prefix_len >= r->prefix_len)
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
bool otto_l3_row_frozen(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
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
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	int err;

	if (r->is_host_route)
		return otto_l3tbl_host_install(ctrl, r);

	if (r->row < 0) {
		r->row = otto_l3_route_place(ctrl, r);
		r->row_reserved = r->row >= FIRST_PREFIX_ROW;
	}
	if (r->row < 0) {
		otto_l3pie_fib_failed(ctrl, r->attr.type);
		dev_err_ratelimited(ctrl->dev, "no row for prefix route %s\n",
				    otto_l3_route_dst(r, dst, sizeof(dst)));
		return -ENOSPC;
	}

	err = ctrl->cfg->route_write(ctrl, r->row, r);
	if (!err)
		r->row_reserved = false;
	return err;
}

/* Writes what a route now says where it already is */
int otto_l3_route_rewrite(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	if (r->is_host_route)
		return otto_l3tbl_host_rewrite(ctrl, r);

	if (r->row >= FIRST_PREFIX_ROW) {
		return ctrl->cfg->route_write(ctrl, r->row, r);
	}

	return 0;
}

/* Has a route trap to the CPU, where it is in hardware already, and for its
 * next write otherwise. A route whose entry is not written goes back to what
 * was last written of it, but for hw_forward: isolation_work, where a family
 * has it, or the next update of its neighbour tries again.
 */
int otto_l3_route_trap(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	struct otto_l3_route_attr attr = r->attr;
	int err;

	r->attr.action = ROUTE_ACT_TRAP2CPU;
	r->attr.ttl_dec = false;
	r->attr.ttl_check = false;
	r->hw_forward = false;

	err = otto_l3_route_rewrite(ctrl, r);
	if (err) {
		r->attr = attr;
		dev_err(ctrl->dev, "route %s not trapped: %d\n",
			otto_l3_route_dst(r, dst, sizeof(dst)), err);
		if (!ctrl->prefix_rows_stale)
			queue_delayed_work(ctrl->priv->wq, &ctrl->isolation_work, 5 * HZ);
	}

	return err;
}

bool otto_l3_dmac_equal(const struct otto_l3_dmac *a, const struct otto_l3_dmac *b)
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
int otto_l3_dmac_get(struct otto_l3_ctrl *ctrl, const struct otto_l3_dmac *dmac)
{
	int i, unused = -1, err;

	mutex_lock(ctrl->lock);

	for (i = 1; i < ctrl->cfg->n_dmacs; i++) {
		if (ctrl->dmac_refs[i] && otto_l3_dmac_equal(&ctrl->dmacs[i], dmac))
			break;
		if (unused < 0 && !ctrl->dmac_refs[i])
			unused = i;
	}

	if (i == ctrl->cfg->n_dmacs) {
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

void otto_l3_dmac_put(struct otto_l3_ctrl *ctrl, int idx)
{
	if (!ctrl->cfg->set_dmac || idx < 0)
		return;

	mutex_lock(ctrl->lock);
	ctrl->dmac_refs[idx]--;
	mutex_unlock(ctrl->lock);
}

/* A route the switch cannot route keeps to the CPU, its next hop as it was */
int otto_l3_route_trap_sw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	if (r->attr.action == ROUTE_ACT_TRAP2CPU || otto_l3_row_frozen(ctrl, r))
		return 0;

	return otto_l3_route_trap(ctrl, r);
}

/* Between two looks for the L2 entries that routes wait for */
#define OTTO_L3_L2_WAIT		(2 * HZ)

void otto_l3_route_update_hw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
			     u64 mac)
{
	struct otto_dsa_priv *priv = ctrl->priv;
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	bool trapped = r->attr.action == ROUTE_ACT_TRAP2CPU;
	struct otto_l3_route_attr attr;
	int old_dmac = r->nh.dmac_id;
	struct otto_l3_dmac key = { .mac = mac };
	bool first = !r->nh.fdb.mac;
	bool no_port, no_l2, trap, shadowed;
	int old_sa = -1, sa;
	bool new_sa = false;
	int dmac = r->id;

	/* Stop waiting for the old address, also when the new one does not get in */
	if (mac != r->nh.fdb.mac)
		r->l2_wait = false;

	/* Its VID is gone: it keeps to the CPU until the bridge has one again */
	if (otto_l3_row_frozen(ctrl, r) || r->vid_lost)
		return;

	dev_dbg(ctrl->dev, "setting up fwding: gw %pI6c, mac %016llx\n",
		&r->gw_ip, mac);

	dev_dbg(ctrl->dev, "route %d to %s\n",
		r->id, otto_l3_route_dst(r, dst, sizeof(dst)));

	/* A route that forwards and gets a new gateway MAC traps while its
	 * next hop moves over, or it would forward through the L2 entry
	 * otto_fdb_nexthop_add() releases. One that cannot keeps its next hop.
	 */
	if (!first && mac != r->nh.fdb.mac && r->attr.action == ROUTE_ACT_FORWARD &&
	    otto_l3_route_trap(ctrl, r))
		return;

	/* An RTL839x route routes with the switch MAC entry of its device's
	 * MAC. One without, or whose device took another MAC, takes one here,
	 * and gives the old one up only with the ROUTING row that names it.
	 */
	if (ctrl->cfg->smac_per_route &&
	    (r->switch_mac_id < 0 || ctrl->switch_macs[r->switch_mac_id] != r->switch_mac)) {
		sa = otto_l3pie_switch_mac_get(ctrl, r->switch_mac);
		if (sa < 0)
			goto wait;
		old_sa = r->switch_mac_id;
		r->switch_mac_id = sa;
		new_sa = true;
	}

	/* An RTL839x ROUTING row also names the switch MAC entry */
	if (r->switch_mac_id > 0)
		key.smac_id = r->switch_mac_id;

	if (ctrl->cfg->smac_per_route && otto_l3pie_l2_entry_conflicts(ctrl, r, &key)) {
		if (!r->l2_taken) {
			if (r->attr.type == ROUTE_TYPE_IP4UC)
				dev_info(ctrl->dev, "gateway %pI4 also reached from another MAC on VLAN %d, routing %s in software\n",
					 &r->gw_ip.s6_addr32[3], r->nh.fdb.rvid,
					 otto_l3_route_dst(r, dst, sizeof(dst)));
			else
				dev_info(ctrl->dev, "gateway %pI6c also reached from another MAC on VLAN %d, routing %s in software\n",
					 &r->gw_ip, r->nh.fdb.rvid,
					 otto_l3_route_dst(r, dst, sizeof(dst)));
		}
		r->l2_taken = true;
		goto wait;
	}

	if (ctrl->cfg->set_dmac) {
		dmac = otto_l3_dmac_get(ctrl, &key);
		if (dmac < 0) {
			dev_err(ctrl->dev, "no DMAC entry for %016llx: %d\n", mac, dmac);
			goto undo_sa;
		}
	}

	r->l2_taken = false;
	r->hw_forward = false;
	r->nh.fdb.mac = r->nh.gw = mac;
	r->nh.fdb.port = priv->r->port_ignore;
	r->nh.id = r->id;
	r->nh.dmac_id = dmac;

	/* Update ROUTING table: map gateway-mac and switch-mac id to route id */
	no_l2 = otto_fdb_nexthop_add(priv, &r->nh.fdb, r->gw_port, r->nh.dmac_id);

	/* The route names its gateway's entry now, through its L2 entry, and
	 * the old row gave up the switch MAC entry it named
	 */
	otto_l3_dmac_put(ctrl, old_dmac);
	otto_l3pie_switch_mac_put(ctrl, old_sa);

	/* A next hop with no port delivers the frame twice, so where the
	 * route entry can trap, let the CPU route it alone until an update
	 * brings one. A family that routes through a PIE rule keeps the
	 * rule it had.
	 */
	no_port = ctrl->cfg->use_l3_tables &&
		  r->nh.fdb.port == priv->r->port_ignore;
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

	/* Nothing tells the driver when the switch learns the gateway, as after
	 * its route moved to another VID: look for its entry again
	 */
	if (no_l2)
		queue_delayed_work(priv->wq, &ctrl->l2_wait_work, OTTO_L3_L2_WAIT);
	r->l2_wait = no_l2;

	attr = r->attr;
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
		ctrl->cfg->set_nexthop(ctrl, r->nh.id, r->nh.fdb.l2_id, r->nh.if_id);

	if (!ctrl->cfg->use_l3_tables)
		otto_l3pie_counter_get(ctrl, r);

	if (otto_l3_route_install(ctrl, r)) {
		/* Back to what was last written of the route */
		r->attr = attr;
		otto_l3_fib4_flags_set(ctrl, r, false, false, true);
		return;
	}

	shadowed = otto_l3tbl_host_shadowed(ctrl, r);
	otto_l3_fib4_flags_set(ctrl, r, !trap && !shadowed, trap || shadowed, false);
	r->hw_forward = otto_l3_route_offloaded(ctrl) && !trap && !shadowed;
	return;

wait:
	/* Nobody tells when the routes in its way are gone: keep to the CPU, and try again.
	 * RTL838x has only the switch's own MAC, no route can give up another.
	 */
	if (ctrl->cfg->n_switch_macs > 1) {
		r->nh.fdb.mac = mac;
		r->l2_wait = true;
		queue_delayed_work(priv->wq, &ctrl->l2_wait_work, OTTO_L3_L2_WAIT);
	}
	if (!otto_l3_route_trap_sw(ctrl, r))
		otto_l3_fib4_trap_report(ctrl, r);
undo_sa:
	if (new_sa) {
		otto_l3pie_switch_mac_put(ctrl, r->switch_mac_id);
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

	/* The gateway is gone: learning its old address must not bring the route back */
	r->l2_wait = false;

	if (r->attr.action == ROUTE_ACT_TRAP2CPU || otto_l3_row_frozen(ctrl, r))
		return;

	if (r->is_host_route)
		slot = ctrl->cfg->find_slot(ctrl, r, true);

	if (otto_l3_route_trap(ctrl, r))
		return;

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
}

void otto_l3_fib6_flags_report(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	bool trap;

	if (!IS_REACHABLE(CONFIG_IPV6) || !r->f6i)
		return;

	/* A route takes its row when it is added, so one still without a
	 * row is one that could not be placed.
	 */
	trap = !otto_l3_route_offloaded(ctrl) || r->attr.action == ROUTE_ACT_TRAP2CPU ||
	       (ctrl->guard_want & FIB_GUARD_V6);
	if (r->row >= FIRST_PREFIX_ROW && !(ctrl->guard_dirty & FIB_GUARD_V6) &&
	    !otto_l3_route_unknown(ctrl, r))
		fib6_info_hw_flags_set(&init_net, r->f6i, !trap, trap, false);
	else
		fib6_info_hw_flags_set(&init_net, r->f6i, false, false, true);
}

/* An IPv4 gateway is stored as a v4-mapped address, so even 0.0.0.0
 * has a nonzero prefix. For IPv6 all 128 bits count.
 */
static bool otto_l3_gateway_present(u8 type, const struct in6_addr *gw)
{
	if (type == ROUTE_TYPE_IP4UC)
		return gw->s6_addr32[3] != 0;

	return !ipv6_addr_any(gw);
}

/* Whether a route goes through a gateway; an IPv4 one is kept v4-mapped */
bool otto_l3_route_has_gateway(const struct otto_l3_route *r)
{
	return otto_l3_gateway_present(r->attr.type, &r->gw_ip);
}

static void otto_l3_port_gw_resolve(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
				    struct net_device *dev)
{
	const struct in6_addr *gw = &r->gw_ip;
	struct neigh_table *tbl;
	struct neighbour *n;
	const void *key;
	u64 mac;

	if (r->attr.type == ROUTE_TYPE_IP4UC) {
		/* ARP uses only the last word of the v4-mapped address. */
		tbl = &arp_tbl;
		key = &gw->s6_addr32[3];
	} else {
		if (!IS_REACHABLE(CONFIG_IPV6))
			return;
		tbl = &nd_tbl;
		key = gw;
	}

	n = neigh_lookup(tbl, key, dev);
	if (!n) {
		n = neigh_create(tbl, key, dev);
		if (IS_ERR(n))
			return;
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
	}

	/* Also a resolved one: if it is stale already, this has it probed */
	neigh_event_send(n, NULL);
	neigh_release(n);
}

/* Resolve an existing route again with RTNL and resource_lock held. */
void otto_l3_route_refresh_gateway(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct net_device *dev;

	if (!otto_l3_route_has_gateway(r))
		return;

	dev = __dev_get_by_index(&init_net, r->gw_ifindex);
	if (dev)
		otto_l3_port_gw_resolve(ctrl, r, dev);
}

static u32 otto_l3_gw_hash(u8 type, int ifindex, const struct in6_addr *gw)
{
	return jhash_3words(ipv6_addr_hash(gw), ifindex, type, 0);
}

/* Have the updates of its gateway find @r, whose type, gateway and device are known by now */
void otto_l3_route_hash_gw(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	hash_del(&r->gw_node);
	hash_add(ctrl->gw_routes, &r->gw_node,
		 otto_l3_gw_hash(r->attr.type, r->gw_ifindex, &r->gw_ip));
}

/* An IPv4 gateway written v4-mapped is a valid IPv6 one, so the address alone
 * does not say whose route this is.
 */
static bool otto_l3_route_is_via(const struct otto_l3_route *r, u8 type, int ifindex,
				 const struct in6_addr *gw)
{
	return r->attr.type == type && r->gw_ifindex == ifindex &&
	       ipv6_addr_equal(&r->gw_ip, gw);
}

/* Updates an L3 next hop entry in the ROUTING table */
static int otto_l3_nexthop_update(struct otto_l3_ctrl *ctrl, u8 type, int ifindex,
				  const struct in6_addr *gw, u64 mac, bool valid)
{
	u32 hash = otto_l3_gw_hash(type, ifindex, gw);
	struct otto_l3_route *r;
	bool known = false;

	/* A route with no gateway keeps the unspecified address in its place,
	 * and a neighbour can be added for that address by hand. It is the
	 * gateway of no route, and must not turn the row of one that traps
	 * into a row forwarding to its MAC.
	 */
	if (!otto_l3_gateway_present(type, gw))
		return -ENOENT;

	hash_for_each_possible(ctrl->gw_routes, r, gw_node, hash) {
		if (!otto_l3_route_is_via(r, type, ifindex, gw))
			continue;

		known = true;

		if (valid && r->hw_forward && r->nh.fdb.mac == mac &&
		    otto_fdb_nexthop_current(ctrl->priv, &r->nh.fdb))
			continue;

		if (valid)
			otto_l3_route_update_hw(ctrl, r, mac);
		else
			otto_l3_route_trap_hw(ctrl, r);
	}

	if (!known)
		return -ENOENT;

	/* Only an IPv6 route has a FIB entry to report on from here */
	if (type != ROUTE_TYPE_IP6UC)
		return 0;

	/* Reporting the offload allocates and can send a netlink message. It
	 * takes no lock of its own, so unlike the FIB work this path needs no
	 * rtnl. The FIB notifier is registered on init_net, which is where
	 * every route here comes from.
	 */
	hash_for_each_possible(ctrl->gw_routes, r, gw_node, hash) {
		if (otto_l3_route_is_via(r, type, ifindex, gw))
			otto_l3_fib6_flags_report(ctrl, r);
	}

	return 0;
}

/* A port that left a bridge or a LAG learns no more, so the learnt entry its
 * forwarding routes go through would age out, and the bridge may move an
 * entry written for a port that is alone to one of its own ports. Placing the
 * routes again writes the entry of a port that is alone, or traps the route.
 */
static void otto_l3_port_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(work, struct otto_l3_ctrl, port_work);
	u64 ports = atomic64_xchg(&ctrl->ports_changed, 0);
	int n_ports = ctrl->priv->ds->num_ports;
	struct otto_l3_route *r;

	mutex_lock(&ctrl->resource_lock);
	list_for_each_entry(r, &ctrl->routes_list, list) {
		bool hit = (r->gw_port >= 0 && (ports & BIT_ULL(r->gw_port))) ||
			   (r->nh.fdb.port < n_ports && (ports & BIT_ULL(r->nh.fdb.port)));

		if (!hit || !r->attr.valid || r->attr.action != ROUTE_ACT_FORWARD)
			continue;

		otto_l3_route_update_hw(ctrl, r, r->nh.fdb.mac);
		if (r->attr.type == ROUTE_TYPE_IP6UC)
			otto_l3_fib6_flags_report(ctrl, r);
	}
	mutex_unlock(&ctrl->resource_lock);
}

/* Place the forwarding routes through @port again. Called with reg_mutex held,
 * which placing a route takes itself.
 */
void otto_l3_port_changed(struct otto_dsa_priv *priv, int port)
{
	/* Pairs with the release in otto_l3_probe() */
	struct otto_l3_ctrl *ctrl = smp_load_acquire(&priv->l3_ctrl);

	if (!ctrl)
		return;

	atomic64_or(BIT_ULL(port), &ctrl->ports_changed);
	queue_work(priv->wq, &ctrl->port_work);
}

static void otto_l3_route_flags_report(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	if (r->attr.type == ROUTE_TYPE_IP6UC)
		otto_l3_fib6_flags_report(ctrl, r);
	else if (r->attr.action == ROUTE_ACT_TRAP2CPU)
		otto_l3_fib4_trap_report(ctrl, r);
}

static int otto_l3_fib_add_v4(struct otto_l3_ctrl *ctrl, struct fib_entry_notifier_info *info);
static int otto_l3_fib_add_v6(struct otto_l3_ctrl *ctrl, struct fib6_entry_notifier_info *info,
			      unsigned int members);
static bool otto_l3_route_has_srcs(struct otto_l3_route *r);

static struct net_device *otto_l3_route_fib_dev(struct otto_l3_route *r)
{
	if (r->attr.type == ROUTE_TYPE_IP6UC)
		return r->f6i && !r->f6i->nh ? r->f6i->fib6_nh->fib_nh_dev : NULL;

	return r->fi && !r->fi->nh ? fib_info_nh(r->fi, 0)->fib_nh_dev : NULL;
}

/* A route of the FIB to hand to the add path again, as the FIB does on a replace */
struct otto_l3_offer {
	struct list_head list;
	struct fib_entry_notifier_info v4;
	struct fib6_info *f6i;		/* NULL for an IPv4 route */
};

/* That takes the route out and puts in a new one, and may move others, so it has
 * to wait until the walk over the routes is done. A row that also stands for
 * source-specific routes is left alone.
 */
static void otto_l3_route_offer_collect(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r,
					struct list_head *offers)
{
	struct otto_l3_offer *o;

	if (otto_l3_route_has_srcs(r))
		return;

	o = kzalloc(sizeof(*o), GFP_KERNEL | __GFP_NOWARN);
	if (!o) {
		dev_err(ctrl->dev, "no memory to offer a route again, it stays in software\n");
		return;
	}

	if (r->attr.type == ROUTE_TYPE_IP6UC) {
		o->f6i = r->f6i;
		fib6_info_hold(o->f6i);
	} else {
		o->v4.dst = r->dst_ip;
		o->v4.dst_len = r->prefix_len;
		o->v4.dscp = r->dscp;
		o->v4.type = r->fib_type;
		o->v4.tb_id = r->tb_id;
		o->v4.fi = r->fi;
		fib_info_hold(o->v4.fi);
	}

	r->waits_for_dev = false;
	list_add_tail(&o->list, offers);
}

static void otto_l3_offers_add(struct otto_l3_ctrl *ctrl, struct list_head *offers)
{
	struct otto_l3_offer *o, *tmp;

	list_for_each_entry_safe(o, tmp, offers, list) {
		if (o->f6i) {
			struct fib6_entry_notifier_info info = { .rt = o->f6i };

			if (otto_l3_fib_add_v6(ctrl, &info, 1))
				otto_l3pie_fib_failed(ctrl, ROUTE_TYPE_IP6UC);
			fib6_info_release(o->f6i);
		} else {
			otto_l3_fib_add_v4(ctrl, &o->v4);
			fib_info_put(o->v4.fi);
		}
		kfree(o);
	}
}

/* A bridge's frames move to another VID when it turns VLAN filtering on or
 * off, and when it gives its reserved VID back and takes one again, while a
 * next hop entry is found by MAC and VID. A route through the bridge traps
 * while its next hop moves to the new VID, and stays with the CPU where there
 * is none: a VLAN upper of a bridge without VLAN filtering, or a bridge the
 * switch does not offload. On RTL930x the egress interface holds the VID as
 * well: a route from the FIB is added again there, and one from a neighbour
 * stays with the CPU until its VID is back. A route the FIB gave while its
 * device had no switch port or VID is added again once it has both.
 */
static void otto_l3_bridge_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(work, struct otto_l3_ctrl, bridge_work);
	struct otto_l3_route *r;
	LIST_HEAD(offers);

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	list_for_each_entry(r, &ctrl->routes_list, list) {
		struct net_device *dev;
		int vid;

		if (!r->attr.valid || otto_l3_row_frozen(ctrl, r))
			continue;

		if (r->waits_for_dev) {
			dev = otto_l3_route_fib_dev(r);
			if (dev && otto_l3_port_dev_lower_find(dev, ctrl) >= 0 &&
			    otto_vlan_l3_vid(ctrl->priv, dev) >= 0)
				otto_l3_route_offer_collect(ctrl, r, &offers);
			continue;
		}

		/* An on-link IPv4 prefix still follows VID changes. Its
		 * v4-mapped 0.0.0.0 is distinct from the IPv6 address ::.
		 */
		if (!r->gw_ifindex || ipv6_addr_any(&r->gw_ip))
			continue;

		dev = __dev_get_by_index(&init_net, r->gw_ifindex);
		if (!dev)
			continue;

		vid = otto_vlan_l3_vid(ctrl->priv, dev);
		if (vid == r->nh.fdb.rvid && !r->vid_lost)
			continue;

		/* Nothing places it in the old VID again, also when the trap fails */
		r->vid_lost = true;
		if (r->attr.action == ROUTE_ACT_FORWARD && otto_l3_route_trap(ctrl, r))
			continue;

		if (vid >= 0 && (vid == r->nh.fdb.rvid || !ctrl->cfg->use_l3_tables)) {
			r->vid_lost = false;
			r->nh.fdb.rvid = vid;
			/* Its gateway may have changed while the route kept to the CPU */
			otto_l3_route_refresh_gateway(ctrl, r);
		} else if (vid >= 0 && (r->fi || r->f6i)) {
			otto_l3_route_offer_collect(ctrl, r, &offers);
		}
		otto_l3_route_flags_report(ctrl, r);
	}
	otto_l3_offers_add(ctrl, &offers);
	otto_l3synth_request(ctrl);
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

/* Write the routes again whose PIE rule leaves out other ports now, as a port
 * joined or left a bridge, changed BR_ISOLATED, or came up or went down. Only
 * queues the work, so it may be called with reg_mutex held.
 */
void otto_l3_isolation_changed(struct otto_dsa_priv *priv)
{
	/* Pairs with the release in otto_l3_probe() */
	struct otto_l3_ctrl *ctrl = smp_load_acquire(&priv->l3_ctrl);

	/* At once, also while the work waits to try again */
	if (ctrl)
		mod_delayed_work(priv->wq, &ctrl->isolation_work, 0);
}

/* The VLAN filtering of a bridge, or the bridges of the ports, changed */
void otto_l3_bridge_changed(struct otto_dsa_priv *priv)
{
	/* Pairs with the release in otto_l3_probe() */
	struct otto_l3_ctrl *ctrl = smp_load_acquire(&priv->l3_ctrl);

	if (ctrl)
		queue_work(priv->wq, &ctrl->bridge_work);
}

static struct otto_l3_route *otto_l3_route_find(struct otto_l3_ctrl *ctrl, u32 tb_id, u8 type,
						u32 dst_ip, const struct in6_addr *dst_ip6,
						int prefix_len)
{
	struct otto_l3_route *r;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->synthesized || r->tb_id != tb_id || r->attr.type != type ||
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

static void otto_l3_egress_sync(struct work_struct *work)
{
	struct otto_l3_egress_work *ew = container_of(work, struct otto_l3_egress_work, work);
	struct otto_l3_ctrl *ctrl = ew->ctrl;
	struct net_device *dev;
	u64 mac;

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);

	/* A source MAC of zero is how a free interface is told apart */
	dev = __dev_get_by_index(&init_net, ew->ifindex);
	if (!dev || !is_valid_ether_addr(dev->dev_addr))
		goto out;

	mac = ether_addr_to_u64(dev->dev_addr);

	if (ctrl->cfg->smac_per_route)
		otto_l3pie_switch_mac_sync(ctrl, dev, mac);
	else
		otto_l3tbl_egress_sync(ctrl, dev, mac);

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

static void otto_l3_fib6_put(struct otto_l3_route *r)
{
	if (!IS_REACHABLE(CONFIG_IPV6) || !r->f6i)
		return;

	fib6_info_hw_flags_set(&init_net, r->f6i, false, false, false);
	fib6_info_release(r->f6i);
	r->f6i = NULL;
}

static void otto_l3_route_free(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_l3_route_src *s, *tmp;

	list_for_each_entry_safe(s, tmp, &r->srcs, list)
		kfree(s);

	/* On RTL930x a prefix route's id is also the next hop row it routes
	 * through, which a row left in hardware may still name while the rows
	 * are stale
	 */
	if (r->is_host_route)
		clear_bit(r->id - MAX_ROUTES, ctrl->host_route_use_bm);
	else if (!ctrl->prefix_rows_stale)
		clear_bit(r->id, ctrl->route_use_bm);

	otto_l3_fib6_put(r);

	if (r->fi) {
		otto_l3_fib4_flags_set(ctrl, r, false, false, false);
		fib_info_put(r->fi);
	}

	if (r->synthesized)
		list_del(&r->synth_list);
	hash_del(&r->gw_node);
	list_del(&r->list);
	kfree(r);
}

static void otto_l3_route_remove(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	char dst[INET6_ADDRSTRLEN + sizeof("/128")];
	int id;
	int found;

	if (r->is_host_route) {
		otto_l3tbl_host_remove(ctrl, r);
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
				if (ctrl->cfg->fib_guard)
					otto_l3_mark_stale(ctrl);
				dev_err(ctrl->dev, "prefix route %s: row %d holds another route\n",
					otto_l3_route_dst(r, dst, sizeof(dst)), id);
				id = -1;
			}

			if (found > 0) {
				dev_dbg(ctrl->dev, "Got id for prefix route: %d\n", id);
				r->attr.valid = false;
				if (ctrl->cfg->route_write(ctrl, id, r)) {
					/* What is left of the row stays where it is */
					otto_l3_rows_stale(ctrl, r, id);
					return;
				}
			} else if (id == -ETIMEDOUT) {
				/* The route may still hold a row that the block,
				 * counted from the list, will no longer include
				 */
				otto_l3_mark_stale(ctrl);
				dev_err(ctrl->dev,
					"prefix route %s: hardware lookup timed out, no prefix route will be placed again\n",
					otto_l3_route_dst(r, dst, sizeof(dst)));
			} else if (found < 0) {
				/* A row that could not be read may hold the route:
				 * it stays as it is, and so do the egress interface,
				 * DMAC and switch MAC entries it names
				 */
				otto_l3_mark_stale(ctrl);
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
}

/* Give back what a route that is out of the hardware forwarded through, and free it */
void otto_l3_route_release(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	struct otto_dsa_priv *priv = ctrl->priv;

	/* Once the rows are not where the list says, after a failed move, a
	 * lookup that timed out or a row that could not be read, the row of a
	 * prefix route may still be in hardware, and so may a copy a failed
	 * move left behind. Everything such a row routes through stays for
	 * good: its gateway's L2 entry, its packet counter, its egress
	 * interface, its gateway's DMAC entry and its switch MAC entry, and
	 * otto_l3_route_free() keeps its id.
	 */
	if (r->is_host_route || !ctrl->prefix_rows_stale) {
		otto_fdb_nexthop_del(priv, &r->nh.fdb);

		otto_l3pie_counter_put(ctrl, r);

		otto_l3tbl_route_intf_put(ctrl, r);
		otto_l3_dmac_put(ctrl, r->nh.dmac_id);
		otto_l3pie_switch_mac_put(ctrl, r->switch_mac_id);
	}

	otto_l3_route_free(ctrl, r);
}

void otto_l3_route_teardown(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	otto_l3synth_parent_gone(ctrl, r);

	/* What forwards through the route goes before the next hop it forwards
	 * to
	 */
	otto_l3_route_remove(ctrl, r);
	otto_l3_route_release(ctrl, r);
}

struct otto_l3_route *otto_l3_route_alloc(struct otto_l3_ctrl *ctrl,
					  const struct in6_addr *gw, int kind)
{
	bool host = kind == ROUTE_HOST;
	unsigned long *use_bm = host ? ctrl->host_route_use_bm : ctrl->route_use_bm;
	int size = host ? MAX_HOST_ROUTES : MAX_ROUTES;
	struct otto_l3_route *r;
	int idx;

	if (host && bitmap_full(use_bm, size))
		otto_l3synth_make_room(ctrl);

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
	r->row = -1;	/* no row until placed; a host route never has one */
	r->gw_ip = *gw;
	r->packet_cntr = -1;
	r->nh.if_id = -1;
	r->nh.dmac_id = -1;
	r->switch_mac_id = -1;
	r->host_slot = -1;
	r->gw_port = -1;
	r->is_host_route = host;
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

	if (ipv4_is_loopback(info->dst) || !info->dst) {
		dev_dbg(ctrl->dev, "skip loopback addresses and default routes\n");
		return -EINVAL;
	}

	return 0;
}

/* A route this driver leaves out still has to keep a shorter prefix in
 * hardware from forwarding its traffic, so it gets an entry that traps: a /32
 * in the host table where there is one, anything else a row of its own. The
 * default route gets none, since its row would match every destination; what
 * nothing else matches reaches the CPU through the catch-all row, or on
 * RTL839x as a frame addressed to the switch. Returns the trapping route.
 */
static struct otto_l3_route *otto_l3_fib_trap_v4(struct otto_l3_ctrl *ctrl,
						 struct fib_entry_notifier_info *info)
{
	struct otto_l3_route *route;
	struct in6_addr gw;

	if (!info->dst_len)
		return NULL;

	ipv6_addr_set_v4mapped(0, &gw);
	route = otto_l3_route_alloc(ctrl, &gw,
				    info->dst_len == 32 && ctrl->cfg->host_route_write ?
				    ROUTE_HOST : ROUTE_PREFIX);
	if (!route) {
		dev_err(ctrl->dev, "no row to trap %pI4/%d\n", &info->dst, info->dst_len);
		otto_l3_fib4_info_failed(ctrl, info);
		return NULL;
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
		otto_l3_fib4_info_failed(ctrl, info);
		return NULL;
	}

	otto_l3_fib4_flags_set(ctrl, route, false, true, false);

	return route;
}

/* A route through a nexthop object has no nexthop array to read, a
 * blackhole, unreachable or prohibit route has no device behind its
 * nexthop, a route with a lightweight tunnel (seg6, MPLS) needs the
 * CPU to encapsulate what the hardware would forward bare, a multipath
 * route would be forwarded through its first next hop alone, an IPv6
 * gateway cannot be resolved with ARP like the others, and a route
 * for one DSCP value would carry every other value too, since the entry
 * matches on the destination only. The MTU of a route limits what Linux
 * forwards through it, and the hardware does not look at it. None is
 * offloaded, and at most an entry that traps stands for it.
 */
static bool otto_l3_fib_v4_requires_cpu(const struct fib_entry_notifier_info *info)
{
	struct fib_info *fi = info->fi;

	return fi->nh || !fib_info_nh(fi, 0)->fib_nh_dev || fib_info_nh(fi, 0)->fib_nh_lws ||
	       fib_info_num_path(fi) > 1 || fi->fib_nh_is_v6 || info->dscp || fi->fib_mtu;
}

/* A link-scope /32 has just one ARP neighbour. Keep connected prefixes and
 * addresses of the switch on the CPU.
 */
static __be32 otto_l3_fib_v4_nexthop(const struct fib_entry_notifier_info *info,
				     const struct fib_nh *nh)
{
	__be32 dst = htonl(info->dst);

	if (nh->fib_nh_gw_family || nh->fib_nh_gw4)
		return nh->fib_nh_gw4;

	if (info->tb_id != RT_TABLE_MAIN || info->type != RTN_UNICAST ||
	    info->dst_len != 32 || info->fi->fib_scope != RT_SCOPE_LINK)
		return 0;

	if (ipv4_is_multicast(dst) || ipv4_is_lbcast(dst) ||
	    ipv4_is_loopback(dst) || ipv4_is_linklocal_169(dst))
		return 0;

	return dst;
}

static int otto_l3_route_trap_new(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	int err;

	r->attr.valid = true;
	r->attr.action = ROUTE_ACT_TRAP2CPU;

	err = otto_l3_route_install(ctrl, r);
	if (!err)
		otto_l3_fib4_flags_set(ctrl, r, false, true, false);

	return err;
}

static int otto_l3_fib_add_v4(struct otto_l3_ctrl *ctrl, struct fib_entry_notifier_info *info)
{
	struct otto_l3_route *route;
	struct net_device *ndev;
	int port, vlan, err;
	struct in6_addr gw;
	struct fib_nh *nh;
	bool skip;

	/* A route left out can replace one that is offloaded */
	if (otto_l3_fib_v4_requires_cpu(info)) {
		dev_dbg(ctrl->dev,
			"route not offloaded: no device, nexthop object, tunnel, ECMP, IPv6 gateway, DSCP or MTU\n");
		route = otto_l3_route_find(ctrl, info->tb_id, ROUTE_TYPE_IP4UC, info->dst,
					   NULL, info->dst_len);
		if (route) {
			route->replaced = true;
			otto_l3_route_teardown(ctrl, route);
		}
		otto_l3_fib_trap_v4(ctrl, info);
		return 0;
	}

	nh = fib_info_nh(info->fi, 0);
	ndev = nh->fib_nh_dev;
	vlan = otto_vlan_l3_vid(ctrl->priv, ndev);
	skip = otto_l3_fib_check_v4(ctrl, info, FIB_EVENT_ENTRY_ADD);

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
		 * main /32 kept out of it stays out while it changes hands.
		 * One the driver skips does not, so that the main /32 gets it.
		 */
		route->replaced = !skip;
		otto_l3_route_teardown(ctrl, route);
	}

	/* To the table this is a delete, which 1 tells the caller. An old
	 * route that found no row is not in the list, so assume there was one.
	 */
	if (skip)
		return !!info->dst_len;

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
		route = otto_l3_fib_trap_v4(ctrl, info);
		if (route)
			route->waits_for_dev = true;
		return -ENODEV;
	}

	/* A device whose frames the switch forwards in no VID of its own */
	if (vlan < 0) {
		dev_dbg(ctrl->dev, "no VID to route through %s in, trapping instead\n",
			ndev->name);
		route = otto_l3_fib_trap_v4(ctrl, info);
		if (route)
			route->waits_for_dev = true;
		return -EOPNOTSUPP;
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
		otto_l3_fib4_info_failed(ctrl, info);
		return -ENOSPC;
	}

	route->dst_ip = info->dst;
	route->prefix_len = info->dst_len;
	route->tb_id = info->tb_id;
	route->attr.type = ROUTE_TYPE_IP4UC;
	route->fi = info->fi;
	fib_info_hold(route->fi);
	route->dscp = info->dscp;
	route->fib_type = info->type;
	route->nh.fdb.rvid = vlan;
	route->gw_ifindex = ndev->ifindex;
	route->gw_port = otto_l3_port_dev_find(ndev, ctrl);
	otto_l3_route_hash_gw(ctrl, route);

	if (ctrl->cfg->smac_per_route)
		otto_l3pie_route_mac_get(ctrl, route, ndev);

	if (ctrl->cfg->set_router_mac) {
		dev_dbg(ctrl->dev, "Local route and router MAC %pM\n", ndev->dev_addr);
		if (otto_l3tbl_route_intf_get(ctrl, route, ndev, vlan))
			goto out_free_rt;
	}

	/* Until the gateway answers, or for good where there is none, a shorter
	 * prefix in hardware would forward this destination. The route takes
	 * its entry now, trapping to the CPU, and otto_l3_route_update_hw()
	 * turns it into a forwarding one once the gateway resolves. The next
	 * hop index stays zero until then, as on any entry that only traps.
	 */
	err = otto_l3_route_trap_new(ctrl, route);
	if (err) {
		if (route->is_host_route ||
		    (ctrl->cfg->fib_guard && route->row < FIRST_PREFIX_ROW))
			goto out_free_rt;
		otto_l3_fib4_flags_set(ctrl, route, false, false, true);
	}

	/* Publish a direct neighbour only after the trap is in place.
	 * A failed placement or write must not let an ARP notification
	 * turn this route into a forwarding entry.
	 */
	if (!nh->fib_nh_gw4 && !err) {
		route->gw_ip.s6_addr32[3] = otto_l3_fib_v4_nexthop(info, nh);
		otto_l3_route_hash_gw(ctrl, route);
	}

	if (otto_l3_route_has_gateway(route))
		otto_l3_port_gw_resolve(ctrl, route, ndev);

	return 0;

out_free_rt:
	otto_l3tbl_route_intf_put(ctrl, route);
	otto_l3pie_switch_mac_put(ctrl, route->switch_mac_id);
	otto_l3_route_free(ctrl, route);
	otto_l3_fib4_info_failed(ctrl, info);
	return 0;
}

/* A delete can free a prefix row or withdraw a prefix that never got
 * one. Report either case so the worker can retry a full table, but
 * leave ignored routes and rows still in use out of the retry path.
 */
static bool otto_l3_fib_del_v4(struct otto_l3_ctrl *ctrl,
			       struct fib_entry_notifier_info *info)
{
	struct otto_l3_route *route;
	struct in6_addr gw;
	struct fib_nh *nh;

	if (otto_l3_fib_v4_requires_cpu(info)) {
		route = otto_l3_route_find(ctrl, info->tb_id, ROUTE_TYPE_IP4UC, info->dst,
					   NULL, info->dst_len);
		if (!route)
			return ctrl->prefix_full & FIB_GUARD_V4;
		otto_l3_route_teardown(ctrl, route);
		return true;
	}

	nh = fib_info_nh(info->fi, 0);

	if (otto_l3_fib_check_v4(ctrl, info, FIB_EVENT_ENTRY_DEL))
		return false;

	/* The entry that traps for a route left out carries no gateway,
	 * whatever gateway the route itself names
	 */
	route = otto_l3_route_find(ctrl, info->tb_id, ROUTE_TYPE_IP4UC, info->dst, NULL,
				   info->dst_len);
	if (route && !otto_l3_route_has_gateway(route)) {
		otto_l3_route_teardown(ctrl, route);
		return true;
	}

	ipv6_addr_set_v4mapped(otto_l3_fib_v4_nexthop(info, nh), &gw);

	if (!route || !ipv6_addr_equal(&route->gw_ip, &gw)) {
		dev_err(ctrl->dev, "no route %pI4/%d via %pI4\n",
			&info->dst, info->dst_len, &gw.s6_addr32[3]);
		return !route && (ctrl->prefix_full & FIB_GUARD_V4);
	}

	/* A direct /32 keeps the same next hop when it moves to another
	 * device. Ignore a late delete for the old device.
	 */
	if (!nh->fib_nh_gw_family && route->gw_ifindex != nh->fib_nh_dev->ifindex) {
		dev_dbg(ctrl->dev, "ignoring stale delete for %pI4/%d on ifindex %d\n",
			&info->dst, info->dst_len, nh->fib_nh_dev->ifindex);
		return false;
	}

	dev_dbg(ctrl->dev, "found a route with id %d, nh-id %d\n",
		route->id, route->nh.id);

	otto_l3_route_teardown(ctrl, route);

	return true;
}

/* Call after excluding nexthop objects. A directly connected host has
 * exactly one neighbour to resolve, the destination itself. A connected
 * prefix cannot be represented by a single hardware next hop.
 */
static const struct in6_addr *otto_l3_fib_v6_nexthop(const struct fib6_info *rt)
{
	const struct in6_addr *dst = &rt->fib6_dst.addr;

	if (rt->fib6_nh->fib_nh_gw_family == AF_INET6)
		return &rt->fib6_nh->fib_nh_gw6;

	if (!rt->fib6_nh->fib_nh_gw_family && rt->fib6_dst.plen == 128 &&
	    ipv6_addr_type(dst) == IPV6_ADDR_UNICAST)
		return dst;

	return NULL;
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

	/* Linux enforces a locked route MTU when forwarding IPv6. Trap
	 * the route so the kernel can send ICMPv6 Packet Too Big.
	 */
	if (fib6_metric_locked(rt, RTAX_MTU))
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

	if (!otto_l3_fib_v6_nexthop(rt))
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
	if (route && !otto_l3_route_has_gateway(route)) {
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
		otto_l3pie_route_mac_get(ctrl, route, ndev);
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
	    otto_l3tbl_router_mac_get(ctrl, ndev))
		dev_warn(ctrl->dev, "no router MAC for %s, the switch does not route what arrives on it\n",
			 ndev->name);

	return 0;
}

static bool otto_l3_route_has_srcs(struct otto_l3_route *r);

/* A row that traps for a single FIB entry holds it and reports rt_trap on it,
 * as on IPv4, and clears the flag when it goes. One that stands for several
 * entries, the members of a multipath route or source-specific routes,
 * reports on none: it holds none of them, so it could not clear the flag.
 */
static void otto_l3_trap6_report(struct otto_l3_ctrl *ctrl, struct fib6_info *rt)
{
	struct otto_l3_route *r;
	bool one;

	r = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
			       0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (!r || otto_l3_route_has_gateway(r))
		return;

	one = r->members == 1 && !otto_l3_route_has_srcs(r);
	if (!one || r->f6i != rt)
		otto_l3_fib6_put(r);
	if (!one)
		return;

	if (!r->f6i) {
		fib6_info_hold(rt);
		r->f6i = rt;
	}
	otto_l3_fib6_flags_report(ctrl, r);
}

static int otto_l3_fib_add_v6_local(struct otto_l3_ctrl *ctrl, struct fib6_info *rt)
{
	int err;

	if (rt->nh || ipv6_addr_loopback(&rt->fib6_dst.addr))
		return 0;

	err = otto_l3_fib_trap_v6(ctrl, rt, 1);
	if (!err)
		otto_l3_trap6_report(ctrl, rt);

	return err;
}

static bool otto_l3_fib_del_v6_local(struct otto_l3_ctrl *ctrl, struct fib6_info *rt)
{
	struct otto_l3_route *route;

	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (!route)
		return !rt->nh && !ipv6_addr_loopback(&rt->fib6_dst.addr) &&
		       (ctrl->prefix_full & FIB_GUARD_V6);

	otto_l3_route_teardown(ctrl, route);

	return true;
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
	if (route && otto_l3_route_has_gateway(route)) {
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

	/* The row stands for more than the one entry it may hold */
	otto_l3_fib6_put(route);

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
			otto_l3_resync_request(ctrl, 0);
			return -ENOMEM;
		}
		s->addr = rt->fib6_src.addr;
		s->plen = rt->fib6_src.plen;
		list_add_tail(&s->list, &route->srcs);
	}
	s->members = members;

	return 0;
}

static bool otto_l3_fib_del_v6_src(struct otto_l3_ctrl *ctrl, struct fib6_info *rt,
				   unsigned int members)
{
	struct otto_l3_route_src *s;
	struct otto_l3_route *route;

	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (!route)
		return rt->fib6_type != RTN_MULTICAST && (ctrl->prefix_full & FIB_GUARD_V6);
	if (otto_l3_route_has_gateway(route))
		return false;

	s = otto_l3_route_src_find(route, &rt->fib6_src);
	if (!s)
		return false;

	if (s->members > members) {
		s->members -= members;
		return false;
	}

	list_del(&s->list);
	kfree(s);

	if (otto_l3_route_has_srcs(route) || route->members)
		return false;

	otto_l3_route_teardown(ctrl, route);
	return true;
}

static int otto_l3_fib_add_v6(struct otto_l3_ctrl *ctrl, struct fib6_entry_notifier_info *info,
			      unsigned int members)
{
	bool dropped = false, waits = false;
	struct fib6_info *rt = info->rt;
	struct otto_l3_route *route;
	const struct in6_addr *gw;
	struct net_device *ndev;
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
		dropped = otto_l3_route_has_gateway(route);
		otto_l3_route_teardown(ctrl, route);
	}

	if (otto_l3_fib_check_v6(ctrl, rt, members))
		goto not_offloaded;

	gw = otto_l3_fib_v6_nexthop(rt);
	ndev = rt->fib6_nh->fib_nh_dev;

	/* Without a switch port or a VID under its device a route waits for
	 * them in a row that traps
	 */
	waits = true;
	port = otto_l3_port_dev_lower_find(ndev, ctrl);
	if (port < 0)
		goto not_offloaded;

	vlan = otto_vlan_l3_vid(ctrl->priv, ndev);
	if (vlan < 0)
		goto not_offloaded;
	waits = false;

	route = otto_l3_route_alloc(ctrl, gw, ROUTE_PREFIX);
	if (!route) {
		dev_err(ctrl->dev, "could not allocate a route for gw %pI6c\n", gw);
		fib6_info_hw_flags_set(&init_net, rt, false, false, true);
		return -ENOSPC;
	}

	route->dst_ip6 = rt->fib6_dst.addr;
	route->prefix_len = rt->fib6_dst.plen;
	route->tb_id = rt->fib6_table->tb6_id;
	route->attr.type = ROUTE_TYPE_IP6UC;
	route->nh.fdb.rvid = vlan;
	route->gw_ifindex = ndev->ifindex;
	route->gw_port = otto_l3_port_dev_find(ndev, ctrl);
	otto_l3_route_hash_gw(ctrl, route);

	if (ctrl->cfg->smac_per_route)
		otto_l3pie_route_mac_get(ctrl, route, ndev);

	if (ctrl->cfg->set_router_mac && otto_l3tbl_route_intf_get(ctrl, route, ndev, vlan))
		goto out_trap;

	/* Until the gateway answers, a shorter prefix in hardware would still
	 * forward this destination. The route takes its row now, trapping to
	 * the CPU, which resolves the gateway. otto_l3_port_gw_resolve() for a
	 * gateway already resolved, otherwise otto_l3_nexthop_update() once it
	 * answers, turns the row into a forwarding one and reports the offload.
	 * The next hop index stays zero until then, as on any row that traps.
	 */
	route->attr.action = ROUTE_ACT_TRAP2CPU;
	route->attr.valid = true;
	err = otto_l3_route_install(ctrl, route);
	if (err) {
		otto_l3_route_teardown(ctrl, route);
		fib6_info_hw_flags_set(&init_net, rt, false, false, true);
		return err;
	}

	route->f6i = rt;
	fib6_info_hold(rt);
	fib6_info_hw_flags_set(&init_net, rt, false, true, false);
	otto_l3_port_gw_resolve(ctrl, route, ndev);

	return 0;

out_trap:
	/* A trap needs neither a router MAC nor an egress interface. Release
	 * the unfinished route before allocating the trap in its place.
	 */
	otto_l3_route_teardown(ctrl, route);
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
	if (!rt->fib6_dst.plen || rt->fib6_type == RTN_MULTICAST)
		return 0;

	err = otto_l3_fib_trap_v6(ctrl, rt, members);
	if (err) {
		if (members == 1)
			fib6_info_hw_flags_set(&init_net, rt, false, false, true);
		return err;
	}

	otto_l3_trap6_report(ctrl, rt);
	if (!waits || members != 1)
		return 0;

	/* The row holds the FIB entry now, to offer the route again */
	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);
	if (route && route->f6i == rt)
		route->waits_for_dev = true;

	return 0;
}

static bool otto_l3_fib_del_v6(struct otto_l3_ctrl *ctrl,
			       struct fib6_entry_notifier_info *info,
			       unsigned int members)
{
	struct fib6_info *rt = info->rt;
	struct otto_l3_route *route;
	const struct in6_addr *gw;

	if (rt->fib6_type == RTN_LOCAL || rt->fib6_type == RTN_ANYCAST)
		return otto_l3_fib_del_v6_local(ctrl, rt);

	if (rt->fib6_src.plen)
		return otto_l3_fib_del_v6_src(ctrl, rt, members);

	route = otto_l3_route_find(ctrl, rt->fib6_table->tb6_id, ROUTE_TYPE_IP6UC,
				   0, &rt->fib6_dst.addr, rt->fib6_dst.plen);

	if (!route)
		return rt->fib6_type != RTN_MULTICAST && (ctrl->prefix_full & FIB_GUARD_V6);

	/* A route left out of the offload holds at most the row trapping it.
	 * A multipath route keeps that row until its last member is gone: a
	 * delete names only the members that leave. The row stays while it
	 * also stands for source-specific routes.
	 */
	if (!otto_l3_route_has_gateway(route)) {
		if (route->members > members) {
			route->members -= members;
			return false;
		}
		if (otto_l3_route_has_srcs(route)) {
			route->members = 0;
			return false;
		}
		otto_l3_route_teardown(ctrl, route);
		return true;
	}

	if (otto_l3_fib_check_v6(ctrl, rt, members))
		return false;

	/* A delete arrives with the sibling count already cleared. Match the
	 * next hop. For direct host routes this is always the destination,
	 * so check the output device too.
	 */
	gw = otto_l3_fib_v6_nexthop(rt);
	if (!ipv6_addr_equal(&route->gw_ip, gw) ||
	    (!rt->fib6_nh->fib_nh_gw_family &&
	     route->gw_ifindex != rt->fib6_nh->fib_nh_dev->ifindex)) {
		/* Most IPv6 routes are never offloaded, so this is the ordinary
		 * case rather than a failure.
		 */
		dev_dbg(ctrl->dev, "no route %pI6c/%d via %pI6c\n",
			&rt->fib6_dst.addr, rt->fib6_dst.plen, gw);
		return false;
	}

	otto_l3_route_teardown(ctrl, route);
	return true;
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

/* A device the switch may route packets from, as the kernel sees them come
 * in: a switch port, or a device on top of one, whose packets no bridge or
 * LAG takes over. Called with rtnl held.
 */
static bool otto_l3_fwd_ingress(struct otto_l3_ctrl *ctrl, struct net_device *dev)
{
	if (netif_is_bridge_port(dev) || netif_is_lag_port(dev))
		return false;

	return otto_dsa_port_from_netdev(dev, ctrl->priv) >= 0 ||
	       otto_l3_port_dev_lower_find(dev, ctrl) >= 0;
}

/* Whether the switch may route packets that come in through a VRF, which the
 * kernel looks up in the table of the VRF. Called with rtnl held.
 */
static bool otto_l3_vrf_ingress(struct otto_l3_ctrl *ctrl)
{
	struct net_device *dev;

	for_each_netdev(&init_net, dev)
		if (netif_is_l3_slave(dev) && otto_l3_fwd_ingress(ctrl, dev))
			return true;

	return false;
}

/* The switch looks a destination up in one table, so it forwards the way the
 * kernel does only while the kernel's lookup for a forwarded packet is the
 * local table, then main. A rule ahead of main may send the packet elsewhere,
 * and so does a main rule that is missing or takes only some packets. A rule
 * after main only sees what main has no route for, and no row forwards that
 * either. A rule that only matches what the switch sends itself never sees a
 * forwarded packet. The l3mdev rule, which the kernel adds with the first VRF
 * and leaves behind, only matches packets of a VRF, so of the forwarded ones
 * those that come in through one.
 */
static bool otto_l3_rules_allow(int family, bool vrf_ingress)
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

		if (rule->l3mdev && !(rule->flags & FIB_RULE_INVERT) && !vrf_ingress)
			continue;

		return false;
	}

	return main_seen;
}

static void otto_l3_fwd_report(struct otto_l3_ctrl *ctrl, int family)
{
	bool v6 = family == AF_INET6;
	bool rules = v6 ? ctrl->v6_rules_off : ctrl->v4_rules_off;
	bool sysctl = v6 ? ctrl->v6_sysctl_off : ctrl->v4_sysctl_off;
	const char *fam = v6 ? "IPv6" : "IPv4";

	if (!(v6 ? ctrl->v6_fwd_off : ctrl->v4_fwd_off))
		dev_info(ctrl->dev, "Realtek Otto %s routing offload activated\n", fam);
	else if (rules && sysctl)
		dev_info(ctrl->dev,
			 "Realtek Otto %s routing offload deactivated (policy rules, forwarding sysctls)\n",
			 fam);
	else
		dev_info(ctrl->dev, "Realtek Otto %s routing offload deactivated (%s)\n", fam,
			 rules ? "policy rules" : "forwarding sysctls");
}

/* Forwarding of @family stays in software while the policy rules or the
 * forwarding sysctls say so. When that changes, the forwarding rows of the
 * family turn into traps, or back. Called with rtnl and resource_lock held.
 */
static void otto_l3_fwd_apply(struct otto_l3_ctrl *ctrl, int family)
{
	u8 type = family == AF_INET6 ? ROUTE_TYPE_IP6UC : ROUTE_TYPE_IP4UC;
	bool *off = family == AF_INET6 ? &ctrl->v6_fwd_off : &ctrl->v4_fwd_off;
	struct otto_l3_route *r;
	bool want;

	if (family == AF_INET6)
		want = ctrl->v6_rules_off || ctrl->v6_sysctl_off;
	else
		want = ctrl->v4_rules_off || ctrl->v4_sysctl_off;
	if (want == *off)
		return;

	*off = want;

	if (family == AF_INET6 && !IS_REACHABLE(CONFIG_IPV6))
		return;
	if (ctrl->fwd_reported)
		otto_l3_fwd_report(ctrl, family);

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->attr.type != type || !r->tb_id)
			continue;

		if (*off) {
			if (r->attr.action != ROUTE_ACT_FORWARD || otto_l3_row_frozen(ctrl, r))
				continue;
			if (otto_l3_route_trap(ctrl, r))
				continue;
			otto_l3_fib4_trap_report(ctrl, r);
			if (IS_REACHABLE(CONFIG_IPV6) && r->f6i && r->row >= FIRST_PREFIX_ROW)
				fib6_info_hw_flags_set(&init_net, r->f6i, false, true, false);
			continue;
		}

		/* Back to forwarding the way a neighbour update brings a route
		 * back: through the gateway, if it still answers
		 */
		otto_l3_route_refresh_gateway(ctrl, r);
	}
}

static void otto_l3_rules_check(struct otto_l3_ctrl *ctrl, int family, bool vrf_ingress)
{
	bool *rules_off = family == AF_INET6 ? &ctrl->v6_rules_off : &ctrl->v4_rules_off;

	if (otto_l3_rules_allow(family, vrf_ingress) != *rules_off)
		return;

	*rules_off = !*rules_off;
	dev_dbg(ctrl->dev, "%s policy rules %s routing offload\n",
		family == AF_INET6 ? "IPv6" : "IPv4", *rules_off ? "block" : "allow");
	otto_l3_fwd_apply(ctrl, family);
}

/* The kernel looks up what comes in through a device in the table of its VRF
 * as soon as the device is linked to it. It is marked before that, so stop the
 * offload then. To start it again can wait for fwd_work. Called with rtnl held.
 */
static void otto_l3_vrf_check(struct otto_l3_ctrl *ctrl)
{
	if (!otto_l3_vrf_ingress(ctrl))
		return;

	mutex_lock(&ctrl->resource_lock);
	otto_l3_rules_check(ctrl, AF_INET, true);
	if (IS_REACHABLE(CONFIG_IPV6))
		otto_l3_rules_check(ctrl, AF_INET6, true);
	mutex_unlock(&ctrl->resource_lock);
}

static int otto_l3_netdev_notifier(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct otto_l3_ctrl *ctrl = container_of(nb, struct otto_l3_ctrl, nd_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);

	if (!net_eq(dev_net(dev), &init_net))
		return NOTIFY_DONE;

	/* Which devices count for the forwarding sysctls and the l3mdev rule
	 * depends on bridge, LAG and VRF membership, which changes without a
	 * netconf message. A device that joins a VRF stops the offload right
	 * here. For the rest the worker looks once the change is complete and
	 * the port flags are final.
	 * IPv4 settings written through RTNETLINK (IFLA_INET_CONF) send no
	 * netconf message either, only NETDEV_CHANGE, and only while the device
	 * is up: NETDEV_UP covers what changed while it was down. A device, or
	 * its in_device or inet6_dev, coming or going is reported through
	 * netconf as well; those events are only a safety net.
	 */
	switch (event) {
	case NETDEV_PRECHANGEUPPER:	/* the change may still fail */
	case NETDEV_CHANGEUPPER:
		otto_l3_vrf_check(ctrl);
		fallthrough;
	case NETDEV_CHANGE:
	case NETDEV_UP:
	case NETDEV_REGISTER:
	case NETDEV_UNREGISTER:
	case NETDEV_CHANGEMTU:
		queue_work(ctrl->priv->wq, &ctrl->fwd_work);
		break;
	}

	/* The rest only for the chips that use it */
	if (!ctrl->cfg->set_router_mac && !ctrl->cfg->smac_per_route)
		return NOTIFY_DONE;

	/* A VLAN upper or a bridge coming up or going down, or a port joining
	 * a LAG, changes what the tag gate lets through
	 */
	if (event == NETDEV_CHANGEUPPER ||
	    ((is_vlan_dev(dev) || netif_is_bridge_master(dev)) &&
	     (event == NETDEV_UP || event == NETDEV_DOWN)))
		otto_l3_isolation_changed(ctrl->priv);

	/* RTL83xx keep no router MAC table: the routes hold their switch MACs */
	if (ctrl->cfg->set_router_mac)
		otto_l3tbl_router_mac_event(ctrl, event);
	if (event == NETDEV_CHANGEADDR)
		otto_l3_egress_sync_request(ctrl, dev);

	otto_l3synth_request(ctrl);

	return NOTIFY_DONE;
}

/* Runs after the FIB notifier's replay on the ordered workqueue, so the
 * policy rules it brings are in by then
 */
static void otto_l3_fwd_report_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(work, struct otto_l3_ctrl, fwd_report_work);

	mutex_lock(&ctrl->resource_lock);
	otto_l3_fwd_report(ctrl, AF_INET);
	if (IS_REACHABLE(CONFIG_IPV6))
		otto_l3_fwd_report(ctrl, AF_INET6);
	ctrl->fwd_reported = true;
	mutex_unlock(&ctrl->resource_lock);
}

static void otto_l3_sysctl_set(struct otto_l3_ctrl *ctrl, int family, struct net_device *dev,
			       const char *why)
{
	bool *sysctl_off = family == AF_INET6 ? &ctrl->v6_sysctl_off : &ctrl->v4_sysctl_off;
	const char *fam = family == AF_INET6 ? "IPv6" : "IPv4";

	if (!!dev == *sysctl_off)
		return;

	*sysctl_off = !!dev;
	if (dev)
		dev_dbg(ctrl->dev, "%s forwarding sysctls block routing offload: %s %s\n", fam,
			dev->name, why);
	else
		dev_dbg(ctrl->dev, "%s forwarding sysctls allow routing offload\n", fam);
	otto_l3_fwd_apply(ctrl, family);
}

/* The kernel forwards an IPv4 packet only if the device it came in on has an
 * in_device with forwarding on (net.ipv4.ip_forward sets it on all of them).
 * It drops any IPv6 packet from a device without an inet6_dev or with IPv6
 * disabled, and forwards one only if net.ipv6.conf.all.forwarding is on, or
 * force_forwarding on the device it came in on. The switch's rules cannot
 * tell those devices apart, so it forwards a family only while the kernel
 * would forward from every device the switch may route from. Called with
 * rtnl and resource_lock held.
 */
static void otto_l3_sysctl_check(struct otto_l3_ctrl *ctrl)
{
	struct net_device *dev, *v4_dev = NULL, *v6_dev = NULL;
	const char *v4_why = NULL, *v6_why = NULL;
#if IS_REACHABLE(CONFIG_IPV6)
	bool v6_all = READ_ONCE(init_net.ipv6.devconf_all->forwarding);
#endif

	for_each_netdev(&init_net, dev) {
		struct in_device *in_dev;

		if (v4_dev && (v6_dev || !IS_REACHABLE(CONFIG_IPV6)))
			break;
		if (!otto_l3_fwd_ingress(ctrl, dev))
			continue;

		in_dev = __in_dev_get_rtnl(dev);
		if (!v4_dev && !in_dev) {
			v4_dev = dev;
			v4_why = "has no in_device";
		} else if (!v4_dev && !IN_DEV_FORWARD(in_dev)) {
			v4_dev = dev;
			v4_why = "has forwarding 0";
		}
#if IS_REACHABLE(CONFIG_IPV6)
		if (!v6_dev) {
			struct inet6_dev *idev = __in6_dev_get(dev);

			if (!idev) {
				v6_dev = dev;
				v6_why = "has no inet6_dev";
			} else if (READ_ONCE(idev->cnf.disable_ipv6)) {
				v6_dev = dev;
				v6_why = "has IPv6 disabled";
			} else if (!v6_all && !READ_ONCE(idev->cnf.force_forwarding)) {
				v6_dev = dev;
				v6_why = "has no force_forwarding and all.forwarding is 0";
			}
		}
#endif
	}

	otto_l3_sysctl_set(ctrl, AF_INET, v4_dev, v4_why);
	otto_l3_sysctl_set(ctrl, AF_INET6, v6_dev, v6_why);
}

#define OTTO_L3_NETCONF_BUDGET	1024	/* receives per run of fwd_work */

static void otto_l3_fwd_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(work, struct otto_l3_ctrl, fwd_work);
	struct kvec vec;
	struct msghdr msg;
	char buf[NLMSG_HDRLEN];
	bool changed = false;
	bool vrf_ingress;
	int err, i;

	/* Only that something changed matters, not what. Empty the queue before
	 * looking, so a change after the look queues the work again; the
	 * receive also clears the congestion that an overflow left behind.
	 */
	for (i = 0; i < OTTO_L3_NETCONF_BUDGET; i++) {
		memset(&msg, 0, sizeof(msg));
		vec.iov_base = buf;
		vec.iov_len = sizeof(buf);
		err = kernel_recvmsg(ctrl->netconf_sock, &msg, &vec, 1, sizeof(buf),
				     MSG_DONTWAIT | MSG_TRUNC);
		if (err < 0 && err != -ENOBUFS)
			break;
		changed = true;
	}
	/* Messages left behind would keep a congested socket refusing new ones */
	if (i == OTTO_L3_NETCONF_BUDGET)
		queue_work(ctrl->priv->wq, &ctrl->fwd_work);

	/* Outside resource_lock: the flow controller takes it inside its own */
	if (changed)
		otto_l3flow_flush_sysctl(ctrl->priv);

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	otto_l3_sysctl_check(ctrl);
	/* A device may have left a VRF */
	vrf_ingress = otto_l3_vrf_ingress(ctrl);
	otto_l3_rules_check(ctrl, AF_INET, vrf_ingress);
	if (IS_REACHABLE(CONFIG_IPV6))
		otto_l3_rules_check(ctrl, AF_INET6, vrf_ingress);
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

static void otto_l3_netconf_data_ready(struct sock *sk)
{
	struct otto_l3_ctrl *ctrl = sk->sk_user_data;

	queue_work(ctrl->priv->wq, &ctrl->fwd_work);
}

/* No notifier tells the kernel's own code of a forwarding sysctl changing,
 * only an RTM_NEWNETCONF to netlink listeners, sent under rtnl. Listen to
 * those.
 */
static int otto_l3_netconf_open(struct otto_l3_ctrl *ctrl)
{
	struct sockaddr_nl snl = {
		.nl_family = AF_NETLINK,
		.nl_groups = BIT(RTNLGRP_IPV4_NETCONF - 1) | BIT(RTNLGRP_IPV6_NETCONF - 1),
	};
	struct socket *sock;
	int err;

	err = sock_create_kern(&init_net, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, &sock);
	if (err)
		return err;

	/* Before the bind, which starts the messages. A message that cannot be
	 * cloned for this socket comes only as sk_error_report: netlink_overrun()
	 * sets ENOBUFS and marks the socket congested, which refuses every later
	 * message until a receive empties the queue, so queue the work for that
	 * too.
	 */
	write_lock_bh(&sock->sk->sk_callback_lock);
	sock->sk->sk_user_data = ctrl;
	sock->sk->sk_data_ready = otto_l3_netconf_data_ready;
	sock->sk->sk_error_report = otto_l3_netconf_data_ready;
	write_unlock_bh(&sock->sk->sk_callback_lock);

	err = kernel_bind(sock, (struct sockaddr *)&snl, sizeof(snl));
	if (err) {
		sock_release(sock);
		return err;
	}

	ctrl->netconf_sock = sock;
	return 0;
}

/* The release takes the socket out of the groups once no broadcast is
 * delivering to it, so nothing queues the work after it.
 */
static void otto_l3_netconf_close(struct otto_l3_ctrl *ctrl)
{
	if (!ctrl->netconf_sock)
		return;

	sock_release(ctrl->netconf_sock);
	ctrl->netconf_sock = NULL;
}

#if IS_REACHABLE(CONFIG_IPV6)
/* A change of disable_ipv6 reaches neither netconf nor the netdevice
 * notifier: dev_disable_change() calls addrconf_notify() directly. Turning
 * IPv6 off removes the device's addresses, turning it on adds its link-local
 * one, so look again when an address comes or goes. Atomic context.
 */
static int otto_l3_inet6addr_notifier(struct notifier_block *nb, unsigned long event,
				      void *ptr)
{
	struct otto_l3_ctrl *ctrl = container_of(nb, struct otto_l3_ctrl, inet6addr_nb);
	struct inet6_ifaddr *ifa = ptr;

	if (!net_eq(dev_net(ifa->idev->dev), &init_net))
		return NOTIFY_DONE;

	if (event == NETDEV_UP || event == NETDEV_DOWN)
		queue_work(ctrl->priv->wq, &ctrl->fwd_work);

	return NOTIFY_DONE;
}
#endif

/* A main route inside a local prefix that came or went decides again whether
 * it forwards, the way the policy rules bring a route back: through its
 * gateway, if it still answers.
 */
static void otto_l3_local_prefix_check(struct otto_l3_ctrl *ctrl, struct fib_notifier_info *info)
{
	struct fib_entry_notifier_info *fen;
	struct otto_l3_route *r;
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
	}

	if (tb_id != RT_TABLE_LOCAL || len >= host)
		return;

	list_for_each_entry(r, &ctrl->routes_list, list)
		if (otto_l3_route_inside(r, info))
			otto_l3_route_refresh_gateway(ctrl, r);
}

/* A delete in either family can free a shared row. A delete in the
 * affected family can also withdraw the missing prefix itself without
 * freeing a row. Coalesce a burst into one delayed dump. The dump only
 * adds routes, so another full table cannot start a retry loop.
 */
static void otto_l3_prefix_deleted(struct otto_l3_ctrl *ctrl, u8 type)
{
	if (!ctrl->prefix_full || ctrl->prefix_rows_stale)
		return;

	if (!(ctrl->prefix_full & otto_l3_guard_bit(type)) &&
	    otto_l3_prefix_rows(ctrl, ROUTE_TYPE_IP4UC, 0) +
	    otto_l3_prefix_rows(ctrl, ROUTE_TYPE_IP6UC, 0) >=
	    ctrl->cfg->prefix_rows - FIRST_PREFIX_ROW)
		return;

	/* A live delete can follow the dump onto the queue before the
	 * worker drains it. This is a capacity change, not a lost event.
	 */
	if (ctrl->replaying)
		ctrl->prefix_changed = true;
	else
		otto_l3_resync_request(ctrl, HZ);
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
		err = otto_l3synth_prefix_changed(ctrl, &fib_work->fen_info.info);
		if (!err)
			err = otto_l3_fib_add_v4(ctrl, &fib_work->fen_info);
		/* A route the driver will not take is not a failure, and it
		 * says so with -ENODEV or -EOPNOTSUPP: the destination gets a
		 * row that traps and the CPU routes it. Anything else means
		 * the hardware would not take what the driver did want.
		 */
		if (err > 0 && !fib_work->dump)
			otto_l3_prefix_deleted(ctrl, ROUTE_TYPE_IP4UC);
		else if (err < 0 && err != -ENODEV && err != -EOPNOTSUPP)
			dev_err(ctrl->dev, "fib_add() failed: %d\n", err);
		else if (err < 0)
			dev_dbg(ctrl->dev, "route left to the CPU: %d\n", err);

		otto_l3_local_prefix_check(ctrl, &fib_work->fen_info.info);
		fib_info_put(fib_work->fen_info.fi);
		break;
	case FIB_EVENT_ENTRY_DEL:
		otto_l3synth_prefix_changed(ctrl, &fib_work->fen_info.info);
		if (otto_l3_fib_del_v4(ctrl, &fib_work->fen_info) && fib_work->fen_info.dst_len)
			otto_l3_prefix_deleted(ctrl, ROUTE_TYPE_IP4UC);

		otto_l3_local_prefix_check(ctrl, &fib_work->fen_info.info);
		fib_info_put(fib_work->fen_info.fi);
		break;
	case FIB_EVENT_RULE_ADD:
	case FIB_EVENT_RULE_DEL:
		rule = fib_work->fr_info.rule;
		otto_l3_rules_check(ctrl, fib_work->fr_info.info.family,
				    otto_l3_vrf_ingress(ctrl));
		fib_rule_put(rule);
		break;
	}
	otto_l3synth_request(ctrl);
	otto_l3pie_lookup_finish(ctrl, &fib_work->ipv6);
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
		err = otto_l3synth_prefix_changed(ctrl, &fib_work->fen6_info.info);
		if (!err)
			err = otto_l3_fib_add_v6(ctrl, &fib_work->fen6_info, fib_work->members);
		otto_l3_local_prefix_check(ctrl, &fib_work->fen6_info.info);
		break;
	case FIB_EVENT_ENTRY_DEL:
		otto_l3synth_prefix_changed(ctrl, &fib_work->fen6_info.info);
		if (otto_l3_fib_del_v6(ctrl, &fib_work->fen6_info, fib_work->members) &&
		    fib_work->fen6_info.rt->fib6_dst.plen)
			otto_l3_prefix_deleted(ctrl, ROUTE_TYPE_IP6UC);
		otto_l3_local_prefix_check(ctrl, &fib_work->fen6_info.info);
		break;
	}
	if (err) {
		otto_l3pie_fib_failed(ctrl, ROUTE_TYPE_IP6UC);
		dev_err_ratelimited(ctrl->dev, "FIB6 event %ld failed: %d\n",
				    fib_work->event, err);
	}
	otto_l3synth_request(ctrl);
	otto_l3pie_lookup_finish(ctrl, &fib_work->ipv6);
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
		otto_l3pie_lookup_lost(ctrl, info->family == AF_INET6);
		otto_l3_resync_request(ctrl, 0);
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

			memcpy(&fib_work->fen_info, ptr, sizeof(fib_work->fen_info));
			/* Take referece on fib_info to prevent it from being
			 * freed while work is queued. Release it afterwards.
			 */
			fib_info_hold(fib_work->fen_info.fi);
			fib_work->dump = READ_ONCE(ctrl->fib_dump_task) == current;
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

	fib_work->ipv6 = info->family == AF_INET6;
	otto_l3pie_lookup_hold(ctrl, fib_work->ipv6);
	queue_work(priv->wq, &fib_work->work);

	return NOTIFY_DONE;
}

static void otto_l3_net_event_work_do(struct work_struct *work)
{
	struct otto_l3_net_event_work *net_work =
		container_of(work, struct otto_l3_net_event_work, work);
	int err;

	mutex_lock(&net_work->ctrl->resource_lock);
	err = otto_l3_nexthop_update(net_work->ctrl, net_work->type, net_work->ifindex,
				     &net_work->gw_addr, net_work->mac, net_work->valid);
	otto_l3synth_request(net_work->ctrl);
	mutex_unlock(&net_work->ctrl->resource_lock);

	/* The CPU sees none of the frames the switch routes, so the kernel
	 * takes the gateway of a route for an idle neighbour, stops probing
	 * it once it is stale, and its L2 entry ages out. Report it as used,
	 * whether there is traffic or not: a stale neighbour is then probed.
	 * One that does not answer is left alone, and its routes trap. With
	 * NTF_EXT_VALIDATED it does not fail but becomes stale again, and is
	 * probed for as long as it has a route, as it would be with traffic
	 * through the CPU.
	 */
	if (!err && net_work->valid)
		neigh_event_send(net_work->n, NULL);

	neigh_release(net_work->n);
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
			otto_l3pie_lookup_lost(ctrl, otto_l3_is_nd_tbl(n->tbl));
			otto_l3_resync_request(ctrl, 0);
			return NOTIFY_BAD;
		}

		INIT_WORK(&net_work->work, otto_l3_net_event_work_do);
		net_work->ctrl = ctrl;
		net_work->n = neigh_clone(n);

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

static void otto_l3_dbgfs_remove(void *data)
{
	debugfs_remove_recursive(data);
}

#define OTTO_L3_DBG_ROOT_DIR	"realtek_otto_l3"

/* A second switch would find the name taken and log the warning below
 * rather than share the tree, since the directory is tied to @dev's
 * devm lifetime.
 */
struct dentry *otto_l3_dbgfs_root(struct otto_l3_ctrl *ctrl)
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

const struct otto_l3_config otto_l3_838x_cfg = {
	.fib_lookup = otto_pie_83xx_l3_lookup,
	.fib_replay = true,
	.fib_guard = otto_l3pie_fib_guard,
	.smac_per_route = true,
	.n_switch_macs = 1,
	.get_dmac = otto_l3pie_838x_get_dmac,
	.set_dmac = otto_l3pie_838x_set_dmac,
	.n_dmacs = 512,
	.route_rows_move = otto_l3pie_route_rows_move,
	.v6_slot_to_row = otto_l3pie_v6_slot_to_row,
	.v6_row_to_slot = otto_l3pie_v6_row_to_slot,
	.route_matches = otto_l3pie_route_matches,
	.route_write = otto_l3pie_route_write,
	.prefix_rows = PIE_ROUTE_ROWS,
	.excpt_ctrl = RTL838X_ROUTING_EXCPT_CTRL,
	.setup = otto_l3pie_setup,
	.dbgfs_init = otto_l3pie_dbgfs_init,
};

const struct otto_l3_config otto_l3_839x_cfg = {
	.fib_lookup = otto_pie_83xx_l3_lookup,
	.fib_replay = true,
	.fib_guard = otto_l3pie_fib_guard,
	.smac_per_route = true,
	.n_switch_macs = MAX_SWITCH_MACS,
	.get_dmac = otto_l3pie_839x_get_dmac,
	.set_dmac = otto_l3pie_839x_set_dmac,
	.n_dmacs = MAX_DMACS,
	.get_smac = otto_l3pie_839x_get_smac,
	.set_smac = otto_l3pie_839x_set_smac,
	.route_rows_move = otto_l3pie_route_rows_move,
	.v6_slot_to_row = otto_l3pie_v6_slot_to_row,
	.v6_row_to_slot = otto_l3pie_v6_row_to_slot,
	.route_matches = otto_l3pie_route_matches,
	.route_write = otto_l3pie_route_write,
	.prefix_rows = PIE_ROUTE_ROWS,
	.excpt_ctrl = RTL839X_ROUTING_EXCPT_CTRL,
	.setup = otto_l3pie_setup,
	.dbgfs_init = otto_l3pie_dbgfs_init,
};

const struct otto_l3_config otto_l3_930x_cfg = {
	.use_l3_tables = true,
	.fib_replay = true,
	.find_slot = otto_l3tbl_930x_find_host_slot,
	.get_egress_intf = otto_l3tbl_930x_get_egress_intf,
	.get_smac = otto_l3tbl_930x_get_smac,
	.set_smac = otto_l3tbl_930x_set_smac,
	.get_dmac = otto_l3tbl_930x_get_dmac,
	.set_dmac = otto_l3tbl_930x_set_dmac,
	.n_dmacs = MAX_DMACS,
	.set_egress_intf = otto_l3tbl_930x_set_egress_intf,
	.host_route_write = otto_l3tbl_930x_host_route_write,
	.get_router_mac = otto_l3tbl_930x_get_router_mac,
	.set_router_mac = otto_l3tbl_930x_set_router_mac,
	.get_nexthop = otto_l3tbl_930x_get_nexthop,
	.set_nexthop = otto_l3tbl_930x_set_nexthop,
	.route_lookup_hw = otto_l3tbl_930x_route_lookup_hw,
	.route_rows_move = otto_l3tbl_930x_route_rows_move,
	.v6_slot_to_row = otto_l3tbl_930x_v6_slot_to_row,
	.v6_row_to_slot = otto_l3tbl_930x_v6_row_to_slot,
	.route_matches = otto_l3tbl_930x_route_matches,
	.route_write = otto_l3tbl_930x_route_write,
	.prefix_rows = MAX_ROUTES,
	.setup = otto_l3tbl_930x_setup,
	.dbgfs_init = otto_l3tbl_930x_dbgfs_init,
	.router_mac_dump = otto_l3tbl_930x_router_mac_dump,
	.offload_suspend = otto_l3tbl_930x_offload_suspend,
	.offload_resume = otto_l3tbl_930x_offload_resume,
	.routes_clear = otto_l3tbl_930x_routes_clear,
	.cpu_nh_setup = otto_l3tbl_930x_cpu_nh_setup,
	.flow_mtu_setup = otto_l3tbl_930x_flow_mtu_setup,
	.synth_hosts = MAX_HOST_ROUTES,
	.synth_room = otto_l3tbl_synth_room,
	.synth_prepare = otto_l3tbl_route_intf_get,
	.synth_clear = otto_l3tbl_synth_clear,
	.synth_used = otto_l3tbl_930x_synth_used,
};

const struct otto_l3_config otto_l3_931x_cfg = {
};

static const struct of_device_id otto_l3_of_ids[] = {
	{ .compatible = "realtek,rtl8380-switch", .data = &otto_l3_838x_cfg, },
	{ .compatible = "realtek,rtl8392-switch", .data = &otto_l3_839x_cfg, },
	{ .compatible = "realtek,rtl9301-switch", .data = &otto_l3_930x_cfg, },
	{ .compatible = "realtek,rtl9311-switch", .data = &otto_l3_931x_cfg, },
	{ /* sentinel */ }
};

enum otto_l3_devlink_param_id {
	OTTO_L3_DEVLINK_PARAM_ID_BASE = DEVLINK_PARAM_GENERIC_ID_MAX,
	OTTO_L3_DEVLINK_PARAM_ID_ROUTE_OFFLOAD,
	OTTO_L3_DEVLINK_PARAM_ID_HOST_SYNTHESIS,
	OTTO_L3_DEVLINK_PARAM_ID_FLOW_OFFLOAD,
};

static const struct devlink_param otto_l3_devlink_params[] = {
	DSA_DEVLINK_PARAM_DRIVER(OTTO_L3_DEVLINK_PARAM_ID_ROUTE_OFFLOAD,
				 "l3_route_offload", DEVLINK_PARAM_TYPE_U8,
				 BIT(DEVLINK_PARAM_CMODE_RUNTIME)),
	DSA_DEVLINK_PARAM_DRIVER(OTTO_L3_DEVLINK_PARAM_ID_HOST_SYNTHESIS,
				 "l3_host_synthesis", DEVLINK_PARAM_TYPE_BOOL,
				 BIT(DEVLINK_PARAM_CMODE_RUNTIME)),
	DSA_DEVLINK_PARAM_DRIVER(OTTO_L3_DEVLINK_PARAM_ID_FLOW_OFFLOAD,
				 "l3_flow_offload", DEVLINK_PARAM_TYPE_U8,
				 BIT(DEVLINK_PARAM_CMODE_RUNTIME)),
};

/* What a parameter of otto_l3tbl_mode_set() reads. Only the first two can be
 * written. The others are what a failed change leaves behind until a later one
 * succeeds. They differ from both values that can be written, as iproute2 does
 * not send a value that it has just read.
 */
enum otto_l3_offload_state {
	OTTO_L3_OFFLOAD_DISABLED,
	OTTO_L3_OFFLOAD_ENABLED,
	OTTO_L3_OFFLOAD_SUSPENDED,	/* all routed packets trap */
	OTTO_L3_OFFLOAD_UNKNOWN,	/* some may still forward in hardware */
};

static u8 otto_l3_offload_state(struct otto_l3_ctrl *ctrl, bool enabled)
{
	if (READ_ONCE(ctrl->offload_unknown))
		return OTTO_L3_OFFLOAD_UNKNOWN;
	if (READ_ONCE(ctrl->offload_suspended))
		return OTTO_L3_OFFLOAD_SUSPENDED;

	return enabled ? OTTO_L3_OFFLOAD_ENABLED : OTTO_L3_OFFLOAD_DISABLED;
}

/* A failed change can also leave the routes as they were, set up for flows, while
 * no flow is accepted. The same goes for a hardware error in the PIE. That reads
 * as suspended too, so that both values can be written.
 */
static u8 otto_l3_flow_offload_state(struct otto_l3_ctrl *ctrl)
{
	u8 state = otto_l3_offload_state(ctrl, otto_l3flow_enabled(ctrl->priv));

	if (state == OTTO_L3_OFFLOAD_DISABLED && READ_ONCE(ctrl->fasttrack))
		return OTTO_L3_OFFLOAD_SUSPENDED;

	return state;
}

/* Switch flowtable offload. Off is kept even if the change fails, and on only once
 * it succeeds: a later write of l3_route_offload must not turn on flow offload that
 * was not on.
 */
static int otto_l3_flow_offload_set(struct otto_l3_ctrl *ctrl, bool enabled)
{
	int err = otto_l3tbl_mode_set(ctrl, enabled, ctrl->route_offload);

	if (!err || !enabled)
		ctrl->flow_offload = enabled;

	return err;
}

int otto_l3_devlink_param_get(struct dsa_switch *ds, u32 id, struct devlink_param_gset_ctx *ctx)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;

	switch (id) {
	case OTTO_L3_DEVLINK_PARAM_ID_ROUTE_OFFLOAD:
		ctx->val.vu8 = otto_l3_offload_state(ctrl, READ_ONCE(ctrl->route_offload));
		return 0;
	case OTTO_L3_DEVLINK_PARAM_ID_HOST_SYNTHESIS:
		ctx->val.vbool = READ_ONCE(ctrl->synthesize);
		return 0;
	case OTTO_L3_DEVLINK_PARAM_ID_FLOW_OFFLOAD:
		ctx->val.vu8 = otto_l3_flow_offload_state(ctrl);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

int otto_l3_devlink_param_set(struct dsa_switch *ds, u32 id, struct devlink_param_gset_ctx *ctx)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;
	int err;

	rtnl_lock();
	switch (id) {
	case OTTO_L3_DEVLINK_PARAM_ID_ROUTE_OFFLOAD:
		if (ctx->val.vu8 > OTTO_L3_OFFLOAD_ENABLED)
			err = -EINVAL;
		else
			err = otto_l3tbl_mode_set(ctrl, ctrl->flow_offload,
						  ctx->val.vu8 == OTTO_L3_OFFLOAD_ENABLED);
		break;
	case OTTO_L3_DEVLINK_PARAM_ID_HOST_SYNTHESIS:
		err = otto_l3synth_set(ctrl, ctx->val.vbool);
		break;
	case OTTO_L3_DEVLINK_PARAM_ID_FLOW_OFFLOAD:
		if (ctx->val.vu8 > OTTO_L3_OFFLOAD_ENABLED)
			err = -EINVAL;
		else
			err = otto_l3_flow_offload_set(ctrl,
						       ctx->val.vu8 == OTTO_L3_OFFLOAD_ENABLED);
		break;
	default:
		err = -EOPNOTSUPP;
		break;
	}
	rtnl_unlock();

	return err;
}

/* The parameters exist only while the L3 state and the flow controller do:
 * devlink serializes their accesses with registration and removal through its
 * instance lock.
 */
int otto_l3_devlink_register(struct otto_dsa_priv *priv)
{
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;
	int err;

	if (!ctrl->cfg->offload_suspend)
		return 0;

	err = dsa_devlink_params_register(priv->ds, otto_l3_devlink_params,
					  ARRAY_SIZE(otto_l3_devlink_params));
	ctrl->devlink_registered = !err;

	return err;
}

/* Takes the devlink instance lock, which nests outside RTNL */
static void otto_l3_devlink_unregister(struct otto_dsa_priv *priv)
{
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;

	if (!ctrl->devlink_registered)
		return;

	dsa_devlink_params_unregister(priv->ds, otto_l3_devlink_params,
				      ARRAY_SIZE(otto_l3_devlink_params));
	ctrl->devlink_registered = false;
}

void otto_l3_remove(struct otto_dsa_priv *priv)
{
	struct otto_l3_ctrl *ctrl = priv->l3_ctrl;
	struct otto_l3_route *r, *tmp;

	otto_l3_devlink_unregister(priv);

	otto_l3synth_stop(ctrl);
	/* A replay would register the FIB notifier again */
	disable_delayed_work_sync(&ctrl->resync_work);
	disable_delayed_work_sync(&ctrl->guard_work);
	disable_work_sync(&ctrl->fwd_report_work);
	/* No work once the socket is gone, and none queued after this */
	disable_work_sync(&ctrl->fwd_work);
	otto_l3_netconf_close(ctrl);
	/* DSA fast ages the ports again as it takes them down */
	disable_work_sync(&ctrl->fast_age_work);
	disable_work_sync(&ctrl->port_work);
	disable_work_sync(&ctrl->bridge_work);
	disable_delayed_work_sync(&ctrl->l2_wait_work);
	disable_delayed_work_sync(&ctrl->isolation_work);

	if (ctrl->nd_nb.notifier_call) {
		unregister_netdevice_notifier(&ctrl->nd_nb);
		ctrl->nd_nb.notifier_call = NULL;
	}
#if IS_REACHABLE(CONFIG_IPV6)
	if (ctrl->inet6addr_nb.notifier_call) {
		unregister_inet6addr_notifier(&ctrl->inet6addr_nb);
		ctrl->inet6addr_nb.notifier_call = NULL;
	}
#endif
	otto_l3pie_unregister_notifier(ctrl);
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
	otto_l3pie_guard_set(ctrl, 0);
	otto_l3tbl_router_mac_cleanup(ctrl);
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
	/* The walk below cannot have the hosts under a route go with it. If one
	 * stays, so do the routes, and the replay replaces them one by one.
	 */
	if (otto_l3synth_purge(ctrl))
		goto unlock;

	list_for_each_entry_safe(r, tmp, &fw->ctrl->routes_list, list)
		if (r->tb_id)
			otto_l3_route_teardown(fw->ctrl, r);

	otto_l3pie_lookup_reset(ctrl);

	/* Only the next dump counts. A stale row stays pinned separately. */
	ctrl->replay_failed = 0;
	ctrl->prefix_full = 0;
	ctrl->prefix_changed = false;
unlock:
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

static int otto_l3_fib_register(struct otto_l3_ctrl *ctrl)
{
	int err;

	ctrl->fib_nb.notifier_call = otto_l3_fib_notifier;
	/* The dump comes from this task, a change of an IPv4 route from another */
	WRITE_ONCE(ctrl->fib_dump_task, current);
	err = register_fib_notifier(&init_net, &ctrl->fib_nb, otto_l3_fib_dump_flush, NULL);
	WRITE_ONCE(ctrl->fib_dump_task, NULL);
	if (err)
		ctrl->fib_nb.notifier_call = NULL;

	return err;
}

/* Recover lost events by asking the kernel for a complete dump. RTL930x
 * has catch-all rows. On RTL83xx no route may be flushed until the PIE
 * guards have been verified, including on a retry after registration failed.
 */
static void otto_l3_resync_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(to_delayed_work(work), struct otto_l3_ctrl,
						 resync_work);
	int err;

	WRITE_ONCE(ctrl->resync_wanted, false);
	err = otto_l3pie_replay_begin(ctrl);
	if (err)
		goto retry;

	if (ctrl->fib_nb.notifier_call) {
		unregister_fib_notifier(&init_net, &ctrl->fib_nb);
		ctrl->fib_nb.notifier_call = NULL;
	}
	otto_l3_fib_dump_flush(&ctrl->fib_nb);

	err = otto_l3_fib_register(ctrl);
	if (err) {
		/* The kernel does not flush a dump that failed halfway. */
		otto_l3_fib_dump_flush(&ctrl->fib_nb);
		goto retry;
	}

	err = otto_l3pie_replay_end(ctrl);
	if (!err) {
		ctrl->resync_delay = 0;
		return;
	}

retry:
	/* Memory may still be short, or a route the notifier refuses may have come
	 * in while it was away: try again, less and less often
	 */
	ctrl->resync_delay = clamp(2 * ctrl->resync_delay, HZ, 64 * HZ);
	dev_err(ctrl->dev, "FIB replay failed: %d, next try in %us\n",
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
		/* Without hw_forward its trap was not written, see otto_l3_route_trap() */
		if (r->attr.action != ROUTE_ACT_FORWARD || !r->hw_forward ||
		    otto_fdb_nexthop_current(ctrl->priv, &r->nh.fdb))
			continue;

		otto_l3_route_update_hw(ctrl, r, r->nh.fdb.mac);
		otto_l3_fib6_flags_report(ctrl, r);
	}
}

/* Place the routes again whose gateway the switch has learnt, or whose entry is
 * free, since they had to trap for want of it. While any still wait, look again
 * every two seconds.
 */
static void otto_l3_l2_wait_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(to_delayed_work(work), struct otto_l3_ctrl,
						  l2_wait_work);
	struct otto_l3_route *r, *miss = NULL;
	bool waiting = false;

	guard(mutex)(&ctrl->resource_lock);

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (!r->l2_wait)
			continue;

		if (!r->attr.valid || r->vid_lost) {
			r->l2_wait = false;
			continue;
		}

		/* The routes of a gateway mostly follow each other: look once if it is missing */
		if (otto_l3_row_frozen(ctrl, r) ||
		    (miss && miss->nh.fdb.mac == r->nh.fdb.mac &&
		     miss->nh.fdb.rvid == r->nh.fdb.rvid && miss->gw_port == r->gw_port &&
		     miss->switch_mac == r->switch_mac)) {
			waiting = true;
			continue;
		}

		if (otto_fdb_nexthop_ready(ctrl->priv, &r->nh.fdb, r->gw_port)) {
			otto_l3_route_update_hw(ctrl, r, r->nh.fdb.mac);
			otto_l3_fib6_flags_report(ctrl, r);
		}
		if (r->l2_wait) {
			miss = r;
			waiting = true;
		}
	}

	if (waiting)
		queue_delayed_work(ctrl->priv->wq, &ctrl->l2_wait_work, OTTO_L3_L2_WAIT);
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
	otto_l3pie_guard_work_init(ctrl);
	INIT_DELAYED_WORK(&ctrl->resync_work, otto_l3_resync_work_do);
	disable_delayed_work(&ctrl->resync_work);
	/* Nor any route a fast age or a port left alone could leave behind */
	INIT_WORK(&ctrl->fast_age_work, otto_l3_fast_age_work_do);
	disable_work(&ctrl->fast_age_work);
	INIT_WORK(&ctrl->port_work, otto_l3_port_work_do);
	disable_work(&ctrl->port_work);
	INIT_WORK(&ctrl->bridge_work, otto_l3_bridge_work_do);
	disable_work(&ctrl->bridge_work);
	INIT_DELAYED_WORK(&ctrl->l2_wait_work, otto_l3_l2_wait_work_do);
	disable_delayed_work(&ctrl->l2_wait_work);
	err = otto_l3pie_isolation_init(ctrl);
	if (err)
		return err;
	otto_l3synth_init(ctrl);
	INIT_WORK(&ctrl->fwd_report_work, otto_l3_fwd_report_work_do);
	INIT_WORK(&ctrl->fwd_work, otto_l3_fwd_work_do);
	disable_work(&ctrl->fwd_work);
	/* otto_l3_fast_aged() and the other work callers find the controller from here on */
	smp_store_release(&priv->l3_ctrl, ctrl);

	match = of_match_node(otto_l3_of_ids, dev->of_node);
	if (!match)
		return dev_err_probe(dev, -EINVAL, "No compatible configuration found\n");
	ctrl->cfg = match->data;
	ctrl->route_offload = true;
	if (ctrl->cfg->fib_lookup) {
		err = otto_l3pie_guards_init(ctrl);
		if (err)
			return err;
	}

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
	hash_init(ctrl->gw_routes);
	INIT_LIST_HEAD(&ctrl->rmac_devs);

	if (ctrl->cfg->use_l3_tables)
		otto_l3tbl_catchalls_init(ctrl);

	/* Before the first route can forward */
	enable_work(&ctrl->fast_age_work);
	enable_work(&ctrl->port_work);
	enable_work(&ctrl->bridge_work);
	enable_delayed_work(&ctrl->l2_wait_work);
	if (!ctrl->cfg->use_l3_tables && ctrl->cfg->route_write) {
		enable_delayed_work(&ctrl->isolation_work);
		/* The tag gate, for what came before the work was on */
		queue_delayed_work(priv->wq, &ctrl->isolation_work, 0);
	}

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

	/* On every chip: it also tells the forwarding check of topology changes */
	ctrl->nd_nb.notifier_call = otto_l3_netdev_notifier;
	err = register_netdevice_notifier(&ctrl->nd_nb);
	if (err) {
		ctrl->nd_nb.notifier_call = NULL;
		otto_l3_remove(priv);
		return dev_err_probe(dev, err, "Failed to register netdevice notifier\n");
	}

#if IS_REACHABLE(CONFIG_IPV6)
	ctrl->inet6addr_nb.notifier_call = otto_l3_inet6addr_notifier;
	err = register_inet6addr_notifier(&ctrl->inet6addr_nb);
	if (err) {
		ctrl->inet6addr_nb.notifier_call = NULL;
		otto_l3_remove(priv);
		return dev_err_probe(dev, err, "Failed to register inet6addr notifier\n");
	}
#endif

	err = otto_l3pie_register_notifier(ctrl);
	if (err) {
		otto_l3_remove(priv);
		return dev_err_probe(dev, err, "Failed to register switchdev notifier\n");
	}

	/* Before the FIB notifier, so that no route forwards in hardware while
	 * the kernel would not forward. Without the socket the driver cannot
	 * follow the sysctls, and keeps all forwarding in software.
	 */
	err = otto_l3_netconf_open(ctrl);
	if (err) {
		dev_err(dev, "cannot follow the forwarding sysctls (%d), forwarding stays in software\n",
			err);
		ctrl->v4_sysctl_off = ctrl->v6_sysctl_off = true;
		ctrl->v4_fwd_off = ctrl->v6_fwd_off = true;
	} else {
		/* A message since the bind could not queue the work yet */
		enable_and_queue_work(priv->wq, &ctrl->fwd_work);
		rtnl_lock();
		mutex_lock(&ctrl->resource_lock);
		otto_l3_sysctl_check(ctrl);
		mutex_unlock(&ctrl->resource_lock);
		rtnl_unlock();
	}

	/*
	 * Register Forwarding Information Base notifier to offload routes where possible. Only
	 * FIBs pointing to our own netdevs are programmed into the device.
	 */
	err = otto_l3pie_replay_begin(ctrl);
	if (!err) {
		err = otto_l3_fib_register(ctrl);
		if (err) {
			otto_l3_remove(priv);
			return dev_err_probe(dev, err, "Failed to register fib event notifier\n");
		}
		err = otto_l3pie_replay_end(ctrl);
	}
	queue_work(priv->wq, &ctrl->fwd_report_work);
	if (err)
		otto_l3_resync_request(ctrl, 0);

	if (ctrl->cfg->fib_replay) {
		enable_delayed_work(&ctrl->resync_work);
		smp_mb(); /* pairs with the one in otto_l3_resync_request() */
		if (READ_ONCE(ctrl->resync_wanted))
			queue_delayed_work(system_long_wq, &ctrl->resync_work, 0);
	}

	if (ctrl->cfg->dbgfs_init)
		ctrl->cfg->dbgfs_init(ctrl);

	return 0;
}
