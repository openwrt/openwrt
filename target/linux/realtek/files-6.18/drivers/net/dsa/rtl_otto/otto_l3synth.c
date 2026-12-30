// SPDX-License-Identifier: GPL-2.0-only

/* Host routes for the neighbours of on-link prefixes.
 *
 * The kernel has a route for an on-link prefix, but none for each neighbour
 * under it, so the row of the prefix traps and the CPU routes to all of them.
 * With the devlink parameter l3_host_synthesis on, the driver adds a host route
 * of its own for every neighbour that has resolved.
 *
 * Such a host is in routes_list like the routes of the FIB, so all that
 * follows a gateway, a port or a VID covers it too. It names the route of its
 * prefix as parent and goes away with it. A scan adds and withdraws hosts: it
 * runs a second after an event that may matter and every five seconds.
 *
 * A host nobody sends to is withdrawn once its neighbour is stale, and comes
 * back when the kernel uses the neighbour again.
 *
 * This file decides which neighbours get a host route and for how long. What
 * the hardware needs for one is up to the family: see the synth_ callbacks in
 * struct otto_l3_config.
 */

#include <linux/etherdevice.h>
#include <linux/inetdevice.h>
#include <linux/jiffies.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <net/addrconf.h>
#include <net/arp.h>
#include <net/fib_notifier.h>
#include <net/ip6_fib.h>
#include <net/ip6_route.h>
#include <net/ip_fib.h>
#include <net/ndisc.h>

#include "otto_dsa.h"
#include "otto_fdb.h"
#include "otto_l3.h"
#include "otto_l3synth.h"
#include "otto_vlan.h"

#define OTTO_L3SYNTH_INTERVAL	(5 * HZ)
#define OTTO_L3SYNTH_DELAY	HZ

/* Linux fragments or answers a packet that exceeds the MTU of the device it
 * goes out of. The hardware has one limit for all of them, above this one, so
 * hosts behind a smaller MTU stay with the CPU.
 */
#define OTTO_L3SYNTH_MIN_MTU	ETH_DATA_LEN

/* Withdraw a host. While its entry cannot be cleared it keeps its next hop,
 * which the entry still names, and a later scan tries again.
 */
static int otto_l3synth_host_del(struct otto_l3_ctrl *ctrl, struct otto_l3_route *r)
{
	int err;

	err = ctrl->cfg->synth_clear(ctrl, r);
	if (err)
		return err;

	otto_l3_route_release(ctrl, r);

	return 0;
}

/* Withdraw all hosts. Returns the first error, after trying every one. */
int otto_l3synth_purge(struct otto_l3_ctrl *ctrl)
{
	struct otto_l3_route *r, *tmp;
	int err, first_err = 0;

	list_for_each_entry_safe(r, tmp, &ctrl->synth_routes, synth_list) {
		err = otto_l3synth_host_del(ctrl, r);
		if (err && !first_err)
			first_err = err;
	}

	return first_err;
}

/* A route of the kernel found no room: the hosts make way for it, and the next
 * scan adds those that still fit. Returns whether there were any.
 */
bool otto_l3synth_make_room(struct otto_l3_ctrl *ctrl)
{
	if (list_empty(&ctrl->synth_routes))
		return false;

	otto_l3synth_purge(ctrl);
	otto_l3synth_request(ctrl);

	return true;
}

/* The route of a prefix goes away, and so do the hosts under it. One that
 * cannot be withdrawn is left without a parent, for the scan to try again.
 */
void otto_l3synth_parent_gone(struct otto_l3_ctrl *ctrl, struct otto_l3_route *parent)
{
	struct otto_l3_route *r, *tmp;

	list_for_each_entry_safe(r, tmp, &ctrl->synth_routes, synth_list)
		if (r->parent == parent && otto_l3synth_host_del(ctrl, r))
			r->parent = NULL;
}

/* Whether a change of the route in @info can change how the kernel routes to
 * the host. The longest prefix wins, so a route shorter than the prefix of the
 * host does not, except in the local table, which is looked up first.
 */
static bool otto_l3synth_host_affected(struct otto_l3_route *r, struct fib_notifier_info *info)
{
	int len = r->parent ? r->parent->prefix_len : 0;
	struct fib_entry_notifier_info *fen;
	struct fib6_info *rt;

	if (info->family == AF_INET) {
		fen = container_of(info, struct fib_entry_notifier_info, info);
		return r->attr.type == ROUTE_TYPE_IP4UC &&
		       (fen->tb_id == RT_TABLE_LOCAL || fen->dst_len >= len) &&
		       !((r->dst_ip ^ fen->dst) & be32_to_cpu(inet_make_mask(fen->dst_len)));
	}

	rt = container_of(info, struct fib6_entry_notifier_info, info)->rt;
	return r->attr.type == ROUTE_TYPE_IP6UC &&
	       (rt->fib6_table->tb6_id == RT_TABLE_LOCAL || rt->fib6_dst.plen >= len) &&
	       ipv6_prefix_equal(&r->dst_ip6, &rt->fib6_dst.addr, rt->fib6_dst.plen);
}

/* The driver is about to handle an event for a route. Withdraw the hosts it may
 * affect first: one of them may hold the entry the route needs, or hide the
 * route. The next scan adds those that still qualify. After an error no route
 * may be added, but one can still be deleted, as that needs no entry.
 */
int otto_l3synth_prefix_changed(struct otto_l3_ctrl *ctrl, struct fib_notifier_info *info)
{
	struct otto_l3_route *r, *tmp;
	int err;

	list_for_each_entry_safe(r, tmp, &ctrl->synth_routes, synth_list) {
		if (!otto_l3synth_host_affected(r, info))
			continue;

		err = otto_l3synth_host_del(ctrl, r);
		if (err) {
			/* The route must not take over the entry of a host that
			 * is still to be withdrawn: have the FIB replayed
			 */
			otto_l3_resync_request(ctrl, HZ);
			return err;
		}
	}

	return 0;
}

static struct otto_l3_route *otto_l3synth_parent4(struct otto_l3_ctrl *ctrl,
						  struct net_device *dev, __be32 address)
{
	struct otto_l3_route *parent = NULL, *r;
	struct flowi4 fl4 = { .daddr = address };
	u32 ip = be32_to_cpu(address), mask;
	struct fib_result res;

	if (ctrl->v4_fwd_off || READ_ONCE(dev->mtu) < OTTO_L3SYNTH_MIN_MTU ||
	    ipv4_is_zeronet(address) || ipv4_is_loopback(address) ||
	    ipv4_is_multicast(address) || ipv4_is_lbcast(address))
		return NULL;

	/* The lookup of the kernel rules out local and broadcast addresses and
	 * more specific routes, those the driver could not offload included
	 */
	rcu_read_lock();
	if (fib_lookup(&init_net, &fl4, &res, FIB_LOOKUP_NOREF) || res.type != RTN_UNICAST)
		goto out;

	/* It leaves out routes for a DSCP value. A host route would also take
	 * the traffic of a more specific one, which has to reach the CPU.
	 */
	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->synthesized || r->attr.type != ROUTE_TYPE_IP4UC || !r->dscp ||
		    r->prefix_len <= res.prefixlen)
			continue;
		mask = be32_to_cpu(inet_make_mask(r->prefix_len));
		if ((ip & mask) == r->dst_ip)
			goto out;
	}

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->synthesized || !r->fi || r->fi != res.fi || r->tb_id != RT_TABLE_MAIN ||
		    r->attr.type != ROUTE_TYPE_IP4UC || r->fib_type != RTN_UNICAST ||
		    !r->attr.valid || r->row < FIRST_PREFIX_ROW || r->gw_ip.s6_addr32[3] ||
		    r->prefix_len <= 0 || r->prefix_len >= 32 || r->prefix_len != res.prefixlen ||
		    r->gw_ifindex != dev->ifindex || r->dscp)
			continue;
		mask = be32_to_cpu(inet_make_mask(r->prefix_len));
		if ((ip & mask) != r->dst_ip)
			continue;
		if (r->prefix_len < 31 && (ip == r->dst_ip || ip == (r->dst_ip | ~mask)))
			continue;
		parent = r;
		break;
	}
out:
	rcu_read_unlock();
	return parent;
}

/* Only an ordinary IPv6 unicast address without a scope may become a host.
 * That leaves out the reserved anycast addresses of RFC 2526 and all addresses
 * of the box, also tentative and optimistic ones the FIB does not have yet.
 */
static struct otto_l3_route *otto_l3synth_parent6(struct otto_l3_ctrl *ctrl,
						  struct net_device *dev,
						  const struct in6_addr *address)
{
	struct otto_l3_route *parent = NULL, *r;
	struct flowi6 fl6 = { .daddr = *address };
	struct inet6_dev *idev;
	struct dst_entry *dst;
	struct fib6_info *f6i;
	struct rt6_info *rt;

	if (ctrl->v6_fwd_off || ipv6_addr_type(address) != IPV6_ADDR_UNICAST ||
	    (address->s6_addr32[2] == cpu_to_be32(0xfdffffff) &&
	     (address->s6_addr32[3] & cpu_to_be32(0xffffff80)) == cpu_to_be32(0xffffff80)) ||
	    ipv6_chk_addr_and_flags(&init_net, address, NULL, true, 0, 0))
		return NULL;

	rcu_read_lock();
	/* IPv6 has an MTU of its own, which can be below that of the device */
	idev = __in6_dev_get(dev);
	if (!idev || READ_ONCE(idev->cnf.mtu6) < OTTO_L3SYNTH_MIN_MTU)
		goto unlock;

	/* The lookup below has no source address, but a host route would match
	 * whatever the source is. So no source-specific prefix may cover it.
	 */
	list_for_each_entry(r, &ctrl->routes_list, list)
		if (!r->synthesized && r->attr.type == ROUTE_TYPE_IP6UC &&
		    (r->srcs_incomplete || !list_empty(&r->srcs)) &&
		    ipv6_prefix_equal(address, &r->dst_ip6, r->prefix_len))
			goto unlock;

	/* This lookup is exported, which a modular IPv6 needs. The route it
	 * returns may carry a redirect, so check that it is still on-link
	 * through the device of the neighbour.
	 */
	dst = ip6_route_lookup(&init_net, &fl6, NULL, 0);
	if (dst->error || dst->dev != dev)
		goto put;
	rt = dst_rt6_info(dst);
	f6i = rcu_dereference(rt->from);
	if (!f6i || f6i->nh || f6i->fib6_type != RTN_UNICAST ||
	    f6i->fib6_src.plen || f6i->fib6_nsiblings || fib6_check_expired(f6i) ||
	    (f6i->fib6_flags & RTF_REJECT) || (rt->rt6i_flags & RTF_GATEWAY) ||
	    f6i->fib6_nh->fib_nh_dev != dev || f6i->fib6_nh->fib_nh_gw_family ||
	    f6i->fib6_nh->fib_nh_lws || fib6_metric_locked(f6i, RTAX_MTU))
		goto put;

	list_for_each_entry(r, &ctrl->routes_list, list) {
		if (r->synthesized || r->f6i != f6i || r->attr.type != ROUTE_TYPE_IP6UC ||
		    r->tb_id != RT_TABLE_MAIN || !r->attr.valid || r->row < FIRST_PREFIX_ROW ||
		    !ipv6_addr_any(&r->gw_ip) || r->members != 1 ||
		    r->prefix_len <= 0 || r->prefix_len >= 128 ||
		    !ipv6_prefix_equal(address, &r->dst_ip6, r->prefix_len))
			continue;
		/* A /127 has no subnet-router anycast address, see RFC 6164 */
		if (r->prefix_len < 127 && ipv6_addr_equal(address, &r->dst_ip6))
			continue;
		parent = r;
		break;
	}
put:
	dst_release(dst);
unlock:
	rcu_read_unlock();
	return parent;
}

/* The route of the on-link prefix through which the kernel reaches the
 * neighbour, or NULL when it may have no host route
 */
static struct otto_l3_route *otto_l3synth_parent(struct otto_l3_ctrl *ctrl, struct neighbour *n)
{
	if (!netif_running(n->dev) || !net_eq(dev_net(n->dev), &init_net))
		return NULL;

	if (n->tbl == &arp_tbl)
		return otto_l3synth_parent4(ctrl, n->dev, *(__be32 *)n->primary_key);
	if (IS_REACHABLE(CONFIG_IPV6) && n->tbl == &nd_tbl)
		return otto_l3synth_parent6(ctrl, n->dev, (struct in6_addr *)n->primary_key);

	return NULL;
}

static struct neigh_table *otto_l3synth_table(u8 type)
{
	if (type == ROUTE_TYPE_IP4UC)
		return &arp_tbl;
	if (IS_REACHABLE(CONFIG_IPV6) && type == ROUTE_TYPE_IP6UC)
		return &nd_tbl;

	return NULL;
}

/* Whether the neighbour has a MAC to route to, and which */
static bool otto_l3synth_neigh_mac(struct neighbour *n, u64 *mac)
{
	bool valid;

	read_lock_bh(&n->lock);
	valid = !n->dead && (n->nud_state & NUD_VALID) && is_valid_ether_addr(n->ha);
	*mac = ether_addr_to_u64(n->ha);
	read_unlock_bh(&n->lock);

	return valid;
}

/* Whether nobody has sent to the host for as long as the kernel keeps a stale
 * neighbour. While the neighbour is not stale the next scan would only add the
 * host again.
 */
static bool otto_l3synth_host_idle(struct otto_l3_route *r, struct neighbour *n)
{
	return (READ_ONCE(n->nud_state) & NUD_STALE) &&
	       time_after(jiffies, r->last_used + NEIGH_VAR(n->parms, GC_STALETIME));
}

/* Withdraw the hosts that no longer qualify, and follow the MAC of the others.
 * This looks at every host, whatever the scan for new ones has room for.
 */
static void otto_l3synth_hosts_check(struct otto_l3_ctrl *ctrl)
{
	struct otto_l3_route *r, *tmp;
	struct neigh_table *table;
	struct net_device *dev;
	struct neighbour *n;
	const void *key;
	bool used;
	u64 mac;

	list_for_each_entry_safe(r, tmp, &ctrl->synth_routes, synth_list) {
		used = ctrl->cfg->synth_used(ctrl, r);
		if (used)
			r->last_used = jiffies;

		dev = __dev_get_by_index(&init_net, r->gw_ifindex);
		table = otto_l3synth_table(r->attr.type);
		key = r->attr.type == ROUTE_TYPE_IP4UC ?
			(const void *)&r->gw_ip.s6_addr32[3] : &r->gw_ip;
		n = dev && table ? neigh_lookup(table, key, dev) : NULL;

		/* A host whose device moved to another VID is added again */
		if (!n || !otto_l3synth_neigh_mac(n, &mac) || r->vid_lost ||
		    otto_vlan_l3_vid(ctrl->priv, dev) != r->nh.fdb.rvid ||
		    !r->parent || otto_l3synth_parent(ctrl, n) != r->parent ||
		    otto_l3synth_host_idle(r, n)) {
			otto_l3synth_host_del(ctrl, r);
		} else {
			if (!r->hw_forward || r->nh.fdb.mac != mac ||
			    !otto_fdb_nexthop_current(ctrl->priv, &r->nh.fdb))
				otto_l3_route_update_hw(ctrl, r, mac);
			/* The kernel does not see the traffic the switch
			 * routes: tell it that the neighbour is in use, so that
			 * it keeps it and probes it when it is stale
			 */
			if (used)
				neigh_event_send(n, NULL);
		}

		if (n)
			neigh_release(n);
	}
}

static void otto_l3synth_host_add(struct otto_l3_ctrl *ctrl, struct neighbour *n, u8 type)
{
	struct otto_l3_route *parent, *r;
	struct net_device *dev = n->dev;
	struct in6_addr gw;
	int vid;
	u64 mac;

	if (!ctrl->cfg->synth_room(ctrl))
		return;

	if (type == ROUTE_TYPE_IP4UC)
		ipv6_addr_set_v4mapped(*(__be32 *)n->primary_key, &gw);
	else
		gw = *(struct in6_addr *)n->primary_key;
	list_for_each_entry(r, &ctrl->synth_routes, synth_list)
		if (r->attr.type == type && r->gw_ifindex == dev->ifindex &&
		    ipv6_addr_equal(&r->gw_ip, &gw))
			return;

	vid = otto_vlan_l3_vid(ctrl->priv, dev);
	if (vid < 0)
		return;
	parent = otto_l3synth_parent(ctrl, n);
	if (!parent || !otto_l3synth_neigh_mac(n, &mac))
		return;

	r = otto_l3_route_alloc(ctrl, &gw,
				ctrl->cfg->host_route_write ? ROUTE_HOST : ROUTE_PREFIX);
	if (!r)
		return;

	r->synthesized = true;
	r->parent = parent;
	r->last_used = jiffies;
	list_add_tail(&r->synth_list, &ctrl->synth_routes);
	r->dst_ip = be32_to_cpu(gw.s6_addr32[3]);
	r->dst_ip6 = gw;
	r->prefix_len = type == ROUTE_TYPE_IP4UC ? 32 : 128;
	r->tb_id = RT_TABLE_MAIN;
	r->fib_type = RTN_UNICAST;
	r->gw_ifindex = dev->ifindex;
	r->gw_port = otto_l3_port_dev_find(dev, ctrl);
	r->nh.fdb.rvid = vid;
	r->attr.type = type;
	r->attr.action = ROUTE_ACT_TRAP2CPU;
	otto_l3_route_hash_gw(ctrl, r);

	if (ctrl->cfg->synth_prepare(ctrl, r, dev, vid)) {
		otto_l3_route_release(ctrl, r);
		return;
	}

	/* This leaves the entry invalid if it could not be written */
	otto_l3_route_update_hw(ctrl, r, mac);
	if (!r->attr.valid)
		otto_l3synth_host_del(ctrl, r);
}

/* neigh_for_each() holds a spinlock, so it only collects the neighbours, and no
 * more than there can be hosts. Some of them may turn out not to qualify, so the
 * next scan goes on with those behind them.
 */
struct otto_l3synth_neighs {
	struct otto_l3_ctrl *ctrl;
	struct neighbour **entries;
	unsigned int count;
	unsigned int skip;	/* earlier scans had these */
	bool more;		/* there was no room for all */
};

static void otto_l3synth_collect(struct neighbour *n, void *data)
{
	struct otto_l3synth_neighs *neighs = data;
	u64 mac;

	/* A neighbour on another device must not use up the room. A stale one
	 * is not in use: the kernel probes it when it is.
	 */
	if (!net_eq(dev_net(n->dev), &init_net) ||
	    otto_l3_port_dev_lower_find(n->dev, neighs->ctrl) < 0 ||
	    (READ_ONCE(n->nud_state) & NUD_STALE) || !otto_l3synth_neigh_mac(n, &mac))
		return;

	if (neighs->skip) {
		neighs->skip--;
		return;
	}

	if (neighs->count >= neighs->ctrl->cfg->synth_hosts) {
		neighs->more = true;
		return;
	}

	neigh_hold(n);
	neighs->entries[neighs->count++] = n;
}

static void otto_l3synth_scan(struct otto_l3_ctrl *ctrl)
{
	static const u8 types[OTTO_L3SYNTH_FAMILIES] = { ROUTE_TYPE_IP4UC, ROUTE_TYPE_IP6UC };
	struct otto_l3synth_neighs neighs = { .ctrl = ctrl };
	struct neigh_table *table;
	unsigned int i, t;

	if (!otto_l3_route_offloaded(ctrl) || !ctrl->synthesize || ctrl->prefix_rows_stale) {
		otto_l3synth_purge(ctrl);
		return;
	}

	otto_l3synth_hosts_check(ctrl);

	neighs.entries = kcalloc(ctrl->cfg->synth_hosts, sizeof(*neighs.entries), GFP_KERNEL);
	if (!neighs.entries)
		return;

	/* One pass per family, so that ARP entries leave room for ND ones */
	for (t = 0; t < ARRAY_SIZE(types); t++) {
		table = otto_l3synth_table(types[t]);
		if (!table)
			continue;

		neighs.count = 0;
		neighs.skip = ctrl->synth_start[t];
		neighs.more = false;
		neigh_for_each(table, otto_l3synth_collect, &neighs);
		ctrl->synth_start[t] = neighs.more ? ctrl->synth_start[t] + neighs.count : 0;
		for (i = 0; i < neighs.count; i++) {
			otto_l3synth_host_add(ctrl, neighs.entries[i], types[t]);
			neigh_release(neighs.entries[i]);
		}
	}

	kfree(neighs.entries);
}

static void otto_l3synth_work_do(struct work_struct *work)
{
	struct otto_l3_ctrl *ctrl = container_of(to_delayed_work(work), struct otto_l3_ctrl,
						 synth_work);

	rtnl_lock();
	mutex_lock(&ctrl->resource_lock);
	WRITE_ONCE(ctrl->synth_requested, false);
	otto_l3synth_scan(ctrl);
	if (ctrl->synthesize && ctrl->route_offload)
		queue_delayed_work(system_long_wq, &ctrl->synth_work, OTTO_L3SYNTH_INTERVAL);
	mutex_unlock(&ctrl->resource_lock);
	rtnl_unlock();
}

/* Have the hosts looked at soon. Does nothing while the parameter is off. A
 * scan takes a while with many hosts, so a burst of requests gets a single one.
 * Only the first request sets the time: the others must not put it off. Callers
 * hold RTNL or resource_lock, as the scan does when it takes the request.
 */
void otto_l3synth_request(struct otto_l3_ctrl *ctrl)
{
	if (!READ_ONCE(ctrl->synthesize) || READ_ONCE(ctrl->synth_requested))
		return;

	WRITE_ONCE(ctrl->synth_requested, true);
	mod_delayed_work(system_long_wq, &ctrl->synth_work, OTTO_L3SYNTH_DELAY);
}

/* Turn l3_host_synthesis on or off. On an error it stays on. */
int otto_l3synth_set(struct otto_l3_ctrl *ctrl, bool enabled)
{
	int err = 0;

	ASSERT_RTNL();

	if (enabled && !ctrl->cfg->synth_room)
		return -EOPNOTSUPP;

	mutex_lock(&ctrl->resource_lock);
	if (!enabled)
		err = otto_l3synth_purge(ctrl);
	if (!err)
		WRITE_ONCE(ctrl->synthesize, enabled);
	mutex_unlock(&ctrl->resource_lock);

	otto_l3synth_request(ctrl);

	return err;
}

void otto_l3synth_init(struct otto_l3_ctrl *ctrl)
{
	INIT_LIST_HEAD(&ctrl->synth_routes);
	INIT_DELAYED_WORK(&ctrl->synth_work, otto_l3synth_work_do);
}

/* For good: later requests do nothing */
void otto_l3synth_stop(struct otto_l3_ctrl *ctrl)
{
	disable_delayed_work_sync(&ctrl->synth_work);
}
