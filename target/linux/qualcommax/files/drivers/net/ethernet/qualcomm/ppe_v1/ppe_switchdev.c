// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * What the bridge, bonds and VLAN interfaces tell the switch. Each event
 * changes the state in struct ppe_l2 and has ppe_l2_apply() carry it out.
 */

#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/rtnetlink.h>
#include <net/switchdev.h>

#include "ppe_flow.h"
#include "ppe_port.h"
#include "ppe_tc.h"

/* What of a bridge port's flags the switch can do */
#define PPE_BR_FLAGS		(BR_LEARNING | BR_FLOOD | BR_MCAST_FLOOD | \
				 BR_BCAST_FLOOD | BR_ISOLATED | \
				 BR_PORT_LOCKED | BR_PORT_MAB)
/* Flags the bridge acts on for every frame, so it has to see them all */
#define PPE_BR_FLAGS_SOFT	(BR_HAIRPIN_MODE | BR_MULTICAST_TO_UNICAST | \
				 BR_PROXYARP | BR_PROXYARP_WIFI | \
				 BR_NEIGH_SUPPRESS | BR_NEIGH_VLAN_SUPPRESS)

/* Finding things. The callers hold the layer 2 lock or the RTNL. */

/*
 * The switch's ports behind a port of the bridge. A device that is not the
 * switch's has none: it is behind the host.
 */
static u8 ppe_brport_ports(struct ppe *ppe, const struct net_device *brport)
{
	struct ppe_port *port;
	u8 ports = 0;

	for_each_ppe_port(ppe, port)
		if (port->l2.br && port->l2.brport == brport)
			ports |= BIT(port->id);

	return ports;
}

static struct ppe_vlan *ppe_vlan_find(const struct ppe_bridge *b, u16 vid)
{
	struct ppe_vlan *v;

	list_for_each_entry(v, &b->vlans, list)
		if (v->vid == vid)
			return v;

	return NULL;
}

static struct ppe_vlan *ppe_vlan_get(struct ppe_bridge *b, u16 vid)
{
	struct ppe_vlan *v = ppe_vlan_find(b, vid);

	if (v)
		return v;

	v = kzalloc_obj(*v, GFP_ATOMIC);
	if (!v)
		return NULL;
	v->vid = vid;
	v->vsi = -1;
	v->rule = -1;
	v->rule_pvid = -1;
	list_add_tail(&v->list, &b->vlans);

	return v;
}

static struct ppe_addr *ppe_addr_find(const struct ppe_bridge *b, const u8 *mac,
				      u16 vid)
{
	struct ppe_addr *a;

	list_for_each_entry(a, &b->addrs, list)
		if (a->vid == vid && ether_addr_equal(a->mac, mac))
			return a;

	return NULL;
}

static struct ppe_addr *ppe_addr_get(struct ppe_bridge *b, const u8 *mac,
				     u16 vid)
{
	struct ppe_addr *a = ppe_addr_find(b, mac, vid);

	if (a)
		return a;

	a = kzalloc_obj(*a, GFP_ATOMIC);
	if (!a)
		return NULL;
	ether_addr_copy(a->mac, mac);
	a->vid = vid;
	a->group = is_multicast_ether_addr(mac);
	list_add_tail(&a->list, &b->addrs);

	return a;
}

/* The entry of a VLAN interface, one that no other port has claimed, or a new one */
static struct ppe_upper *ppe_upper_get(struct ppe *ppe, u16 vid, bool stag,
				       u8 ports)
{
	struct ppe_upper *u;

	list_for_each_entry(u, &ppe->l2->uppers, list)
		if (u->vid == vid && u->stag == stag && !u->ports &&
		    u->was & ports)
			return u;

	u = kzalloc_obj(*u, GFP_ATOMIC);
	if (!u)
		return NULL;
	u->vid = vid;
	u->stag = stag;
	u->rule = -1;
	list_add_tail(&u->list, &ppe->l2->uppers);

	return u;
}

/* A VLAN cannot be the bridge's and an interface's on one port. */
static bool ppe_vlan_clash(struct ppe *ppe, const struct ppe_bridge *b)
{
	const struct ppe_upper *u;
	const struct ppe_vlan *v;

	if (!b->filtering)
		return false;

	list_for_each_entry(u, &ppe->l2->uppers, list) {
		v = ppe_vlan_find(b, u->vid);
		if (!u->stag && v && v->ports & u->ports)
			return true;
	}

	return false;
}

static int ppe_no_room(struct netlink_ext_ack *extack, int err)
{
	if (err == -ENOSPC)
		NL_SET_ERR_MSG_MOD(extack, "the switch has no room for another VLAN");
	if (err == -EBUSY)
		NL_SET_ERR_MSG_MOD(extack, "the port has an interface for this VLAN");

	return err;
}

/* Bridge events: flags and states */

static bool ppe_stp_learns(u8 state)
{
	return state == BR_STATE_LEARNING || state == BR_STATE_FORWARDING;
}

static int ppe_attr_port(struct ppe_port *port, const struct switchdev_attr *attr)
{
	struct ppe *ppe = port->ppe;
	bool forget = false;
	unsigned long was;

	spin_lock_bh(&ppe->l2->lock);

	switch (attr->id) {
	case SWITCHDEV_ATTR_ID_PORT_STP_STATE:
		forget = ppe_stp_learns(port->l2.stp) &&
			 !ppe_stp_learns(attr->u.stp_state);
		port->l2.stp = attr->u.stp_state;
		break;
	case SWITCHDEV_ATTR_ID_PORT_BRIDGE_FLAGS:
		was = port->l2.flags;
		port->l2.flags &= ~attr->u.brport_flags.mask;
		port->l2.flags |= attr->u.brport_flags.val &
				  attr->u.brport_flags.mask;
		forget = (was & ~port->l2.flags & BR_LEARNING) ||
			 (port->l2.flags & ~was & BR_PORT_LOCKED);
		break;
	default:
		/* It is in port->l2.router already. */
		if (attr->u.mrouter)
			port->l2.br->routers |= BIT(port->id);
		else
			port->l2.br->routers &= ~BIT(port->id);
		break;
	}

	/* None of this takes room in the switch. */
	ppe_l2_apply(ppe);
	ppe_l2_unlock(ppe);
	if (forget)
		ppe_l2_forget(port);

	return 0;
}

static int ppe_filtering_set(struct ppe *ppe, struct ppe_bridge *b, bool on)
{
	bool was = b->filtering;
	int ret;

	b->filtering = on;
	ret = ppe_vlan_clash(ppe, b) ? -EBUSY : ppe_l2_apply(ppe);
	if (ret) {
		b->filtering = was;
		ppe_l2_apply(ppe);
	}

	return ret;
}

static int ppe_attr_bridge(struct ppe *ppe, struct ppe_bridge *b,
			   const struct switchdev_attr *attr)
{
	const struct ppe_vlan *v;
	unsigned int vlans = 0;
	bool resync = false;
	int ret = 0;

	if (attr->id == SWITCHDEV_ATTR_ID_BRIDGE_VLAN_FILTERING &&
	    attr->u.vlan_filtering) {
		scoped_guard(spinlock_bh, &ppe->l2->lock)
			list_for_each_entry(v, &b->vlans, list)
				vlans++;
		ppe_l2_make_room(ppe, vlans);
	}

	spin_lock_bh(&ppe->l2->lock);

	switch (attr->id) {
	case SWITCHDEV_ATTR_ID_BRIDGE_VLAN_FILTERING:
		ret = ppe_filtering_set(ppe, b, attr->u.vlan_filtering);
		ppe->l2->spare = PPE_VSI_SPARE;
		break;
	case SWITCHDEV_ATTR_ID_BRIDGE_AGEING_TIME:
		b->ageing = DIV_ROUND_UP(attr->u.ageing_time, USER_HZ);
		ppe_l2_apply(ppe);
		break;
	case SWITCHDEV_ATTR_ID_BRIDGE_MC_DISABLED:
		resync = !b->snooping && !attr->u.mc_disabled;
		b->snooping = !attr->u.mc_disabled;
		b->queriers = 0;
		ppe_l2_apply(ppe);
		mod_delayed_work(system_percpu_wq, &ppe->l2->poll, 0);
		break;
	default:
		b->host_router = b->host_router || attr->u.mrouter;
		ppe_l2_apply(ppe);
		break;
	}
	ppe->l2->resync |= resync;

	ppe_l2_unlock(ppe);
	if (resync)
		schedule_work(&ppe->l2->work);

	return ret;
}

static int ppe_attr_set(struct net_device *dev, const void *ctx,
			const struct switchdev_attr *attr,
			struct netlink_ext_ack *extack)
{
	struct ppe_port *port = netdev_priv(dev);
	struct ppe_bridge *b = port->l2.br;

	if (ctx && ctx != port)
		return 0;

	/* It is told once, also while the bridge does without the switch. */
	if (attr->id == SWITCHDEV_ATTR_ID_PORT_MROUTER &&
	    attr->orig_dev == (port->l2.lag ? port->l2.lag->dev : dev))
		port->l2.router = attr->u.mrouter;

	/*
	 * The switch may not be able to do what comes now, or be able again. The
	 * bridge then does it alone, with every frame, or no longer.
	 */
	switch (attr->id) {
	case SWITCHDEV_ATTR_ID_PORT_PRE_BRIDGE_FLAGS:
	case SWITCHDEV_ATTR_ID_BRIDGE_VLAN_FILTERING:
	case SWITCHDEV_ATTR_ID_BRIDGE_VLAN_PROTOCOL:
	case SWITCHDEV_ATTR_ID_BRIDGE_MST:
		schedule_work(&port->ppe->l2->work);
		break;
	default:
		break;
	}
	if (!b)
		return -EOPNOTSUPP;

	switch (attr->id) {
	case SWITCHDEV_ATTR_ID_PORT_STP_STATE:
	case SWITCHDEV_ATTR_ID_PORT_BRIDGE_FLAGS:
	case SWITCHDEV_ATTR_ID_PORT_MROUTER:
		if (attr->orig_dev != port->l2.brport)
			return -EOPNOTSUPP;
		return ppe_attr_port(port, attr);
	case SWITCHDEV_ATTR_ID_PORT_PRE_BRIDGE_FLAGS:
		if (attr->orig_dev != port->l2.brport)
			return -EOPNOTSUPP;
		return 0;
	case SWITCHDEV_ATTR_ID_BRIDGE_VLAN_FILTERING:
	case SWITCHDEV_ATTR_ID_BRIDGE_AGEING_TIME:
	case SWITCHDEV_ATTR_ID_BRIDGE_MC_DISABLED:
	case SWITCHDEV_ATTR_ID_BRIDGE_MROUTER:
		if (attr->orig_dev != b->dev)
			return -EOPNOTSUPP;
		return ppe_no_room(extack, ppe_attr_bridge(port->ppe, b, attr));
	default:
		return -EOPNOTSUPP;
	}
}

/*
 * A multicast router behind the host is not forgotten while the bridge has
 * ports of the switch: how many there are is not known.
 */
static int ppe_attr_event(struct ppe *ppe,
			  struct switchdev_notifier_port_attr_info *info)
{
	struct net_device *dev = info->info.dev;
	struct ppe_bridge *b;

	if (info->attr->id == SWITCHDEV_ATTR_ID_PORT_STP_STATE &&
	    !ppe_brport_ports(ppe, dev))
		schedule_work(&ppe->l2->work);

	if (info->attr->id == SWITCHDEV_ATTR_ID_PORT_MROUTER &&
	    info->attr->u.mrouter && !ppe_brport_ports(ppe, dev)) {
		guard(spinlock_bh)(&ppe->l2->lock);
		b = ppe_bridge_of(ppe, dev);
		if (b && !b->host_router) {
			b->host_router = true;
			ppe_l2_apply(ppe);
		}
	}

	return switchdev_handle_port_attr_set(dev, info, ppe_port_check,
					      ppe_attr_set);
}

/* Bridge events: VLANs */

static int ppe_vlan_add(struct ppe *ppe, struct ppe_bridge *b, u8 ports,
			const struct switchdev_obj_port_vlan *obj)
{
	struct ppe_vlan *v, *w, *old = NULL;
	struct ppe_vlan was;
	int ret;

	v = ppe_vlan_get(b, obj->vid);
	if (!v)
		return -ENOMEM;
	was = *v;

	if (!ports) {
		v->host = true;
		v->seen_host = true;
		return ppe_l2_apply(ppe);
	}

	v->ports |= ports;
	v->untagged &= ~ports;
	if (obj->flags & BRIDGE_VLAN_INFO_UNTAGGED)
		v->untagged |= ports;

	/* The bridge names the new VLAN for untagged frames, not the old one. */
	v->pvid &= ~ports;
	if (obj->flags & BRIDGE_VLAN_INFO_PVID) {
		list_for_each_entry(w, &b->vlans, list) {
			if (!(w->pvid & ports))
				continue;
			w->pvid &= ~ports;
			old = w;
		}
		v->pvid |= ports;
	}

	ret = ppe_vlan_clash(ppe, b) ? -EBUSY : ppe_l2_apply(ppe);
	if (!ret)
		return 0;

	v->ports = was.ports;
	v->untagged = was.untagged;
	v->pvid = was.pvid;
	if (old)
		old->pvid |= ports;
	ppe_l2_apply(ppe);

	return ret;
}

static void ppe_vlan_del(struct ppe *ppe, struct ppe_bridge *b, u8 ports,
			 u16 vid)
{
	struct ppe_vlan *v = ppe_vlan_find(b, vid);
	int vsi;

	if (!v)
		return;

	vsi = v->vsi;
	v->ports &= ~ports;
	v->untagged &= ~ports;
	v->pvid &= ~ports;
	ppe_l2_apply(ppe);

	/* What was learned there goes with the ports. */
	if (vsi >= 0) {
		ppe->l2->left |= BIT(vsi);
		ppe->l2->left_ports = ports;
	}
}

/*
 * Bridge events: multicast groups. One address can stand for several groups, or
 * for one with several senders, and the bridge names none of them when it takes
 * one away. What is left is found out by asking for all of them.
 */
static int ppe_group_add(struct ppe *ppe, struct ppe_bridge *b, u8 ports,
			 const struct switchdev_obj_port_mdb *obj)
{
	struct ppe_addr *a = ppe_addr_get(b, obj->addr, obj->vid);

	if (!a)
		return -ENOMEM;

	a->ports |= ports;
	a->seen_ports |= ports;
	if (!ports) {
		a->host = true;
		a->seen_host = true;
	}
	ppe_l2_addr_apply(ppe, b, a);

	return 0;
}

static int ppe_obj_event(struct ppe *ppe, bool add,
			 struct switchdev_notifier_port_obj_info *info)
{
	const struct switchdev_obj *obj = info->obj;
	struct net_device *dev = info->info.dev;
	struct ppe_l2 *l2 = ppe->l2;
	bool resync = false, later = false;
	struct ppe_bridge *b;
	int ret = 0;
	u8 ports;

	if (obj->id != SWITCHDEV_OBJ_ID_PORT_VLAN &&
	    obj->id != SWITCHDEV_OBJ_ID_PORT_MDB &&
	    obj->id != SWITCHDEV_OBJ_ID_HOST_MDB)
		return 0;

	/* A port that leaves takes all of its state along. */
	if (!add && info->info.ctx)
		return 0;

	if (add && obj->id == SWITCHDEV_OBJ_ID_PORT_VLAN)
		ppe_l2_make_room(ppe, 1);

	spin_lock_bh(&l2->lock);

	b = ppe_bridge_of(ppe, obj->orig_dev);
	if (!b)
		goto out;
	ports = ppe_brport_ports(ppe, obj->orig_dev);

	/* The event for the host's groups comes once per port. */
	if (obj->id == SWITCHDEV_OBJ_ID_HOST_MDB)
		ports = 0;
	else if (dev != obj->orig_dev)
		goto out;

	if (!add && (!ports || obj->id != SWITCHDEV_OBJ_ID_PORT_VLAN))
		resync = true;
	else if (!add)
		ppe_vlan_del(ppe, b, ports, SWITCHDEV_OBJ_PORT_VLAN(obj)->vid);
	else if (obj->id == SWITCHDEV_OBJ_ID_PORT_VLAN)
		ret = ppe_vlan_add(ppe, b, ports, SWITCHDEV_OBJ_PORT_VLAN(obj));
	else
		ret = ppe_group_add(ppe, b, ports, SWITCHDEV_OBJ_PORT_MDB(obj));
	l2->resync |= resync;
	/* The bridge is asked for the PVID of others, and stores it after this. */
	later = resync || (add && !ports);

	/* What is not the switch's is not handled: the stack does it. */
	if (ports)
		info->handled = true;
out:
	ppe_l2_unlock(ppe);
	if (later)
		schedule_work(&l2->work);

	return ppe_no_room(info->info.extack, ret);
}

/* Bridge events: addresses */

/* Addresses in the switch that hosts behind a port of the bridge can have made up */
static unsigned int ppe_addrs_behind(const struct ppe_bridge *b, int ifindex)
{
	const struct ppe_addr *a;
	unsigned int n = 0;

	list_for_each_entry(a, &b->addrs, list)
		n += a->learned && a->ifindex == ifindex;

	return n;
}

static void ppe_crowd_add(struct ppe_bridge *b, int ifindex)
{
	struct ppe_crowd *c;

	list_for_each_entry(c, &b->crowds, list)
		if (c->ifindex == ifindex)
			return;
	c = kzalloc_obj(*c, GFP_ATOMIC);
	if (!c)
		return;
	c->ifindex = ifindex;
	list_add(&c->list, &b->crowds);
}

/*
 * A bridge has one entry for an address, and an entry that moves is taken away
 * first. What the bridge learned at a port of the switch, the switch has
 * learned too. Of what it learned at another port the switch gets PPE_LEARN_MAX, and
 * floods frames to the others, to the host as well.
 */
static void ppe_fdb_event(struct ppe *ppe, bool add,
			  const struct switchdev_notifier_fdb_info *info)
{
	bool learned = switchdev_fdb_is_dynamically_learned(info);
	struct net_device *dev = info->info.dev;
	struct ppe_l2 *l2 = ppe->l2;
	struct ppe_bridge *b;
	struct ppe_addr *a;
	u8 ports;

	if (is_multicast_ether_addr(info->addr) || (!add && info->info.ctx))
		return;

	guard(spinlock_bh)(&l2->lock);

	b = ppe_bridge_of(ppe, dev);
	if (!b)
		return;
	ports = ppe_brport_ports(ppe, dev);

	a = ppe_addr_find(b, info->addr, info->vid);
	if (!add || (ports && learned)) {
		if (!a)
			return;
		a->ports = 0;
		a->host = false;
		ppe_l2_addr_apply(ppe, b, a);
		ppe_l2_addr_free(a);
		return;
	}

	if (!a && learned &&
	    ppe_addrs_behind(b, dev->ifindex) >= PPE_LEARN_MAX) {
		/* It can have been behind a port of the switch before. */
		ppe_l2_addr_drop(ppe, b, info->addr, info->vid);
		ppe_crowd_add(b, dev->ifindex);
		schedule_delayed_work(&l2->silent, PPE_SILENT_LOOK);
		return;
	}
	if (!a)
		a = ppe_addr_get(b, info->addr, info->vid);
	if (!a)
		return;
	a->learned = learned;
	a->ifindex = dev->ifindex;
	a->ports = ports;
	a->host = !ports;
	a->lane = ports ? 0 : ppe_lane_find(ppe, dev);
	a->told = !ports;
	a->user = info->added_by_user;
	if (a->user) {
		a->sent = false;
		a->ours = false;
	}
	ppe_l2_addr_apply(ppe, b, a);
	if (ports)
		schedule_work(&l2->work);
}

/* Asking the bridge, and telling it */

static void ppe_bridge_resync(struct ppe *ppe, struct ppe_bridge *b)
{
	struct ppe_l2 *l2 = ppe->l2;
	struct notifier_block *addrs = &l2->atomic_nb;
	struct net_device *lower;
	struct list_head *iter;
	struct ppe_vlan *v;
	struct ppe_addr *a;

	scoped_guard(spinlock_bh, &l2->lock) {
		list_for_each_entry(v, &b->vlans, list)
			v->seen_host = !v->vid;
		list_for_each_entry(a, &b->addrs, list) {
			a->seen_ports = 0;
			a->seen_host = false;
		}
	}

	/* Every port lists all addresses of the bridge. Once is enough. */
	netdev_for_each_lower_dev(b->dev, lower, iter) {
		if (switchdev_bridge_port_replay(lower, lower, NULL, addrs,
						 &l2->blocking_nb, NULL))
			netdev_dbg(lower, "the bridge did not list everything\n");
		addrs = NULL;
	}

	spin_lock_bh(&l2->lock);
	list_for_each_entry(v, &b->vlans, list)
		v->host = v->seen_host;
	list_for_each_entry(a, &b->addrs, list) {
		if (!a->group)
			continue;
		a->ports = a->seen_ports;
		a->host = a->seen_host;
	}
	ppe_l2_apply(ppe);
	ppe_l2_unlock(ppe);
}

static struct ppe_addr *ppe_addr_untold(struct ppe *ppe)
{
	struct ppe_bridge *b;
	struct ppe_addr *a;

	list_for_each_entry(b, &ppe->l2->bridges, list)
		list_for_each_entry(a, &b->addrs, list)
			if (!a->group && !a->told && a->hw.valid)
				return a;

	return NULL;
}

/* The bridge sends its events with a lock held that this takes. */
static bool ppe_bridge_tell(struct ppe *ppe)
{
	struct switchdev_notifier_fdb_info info = { .offloaded = true };
	struct net_device *brport = NULL;
	struct ppe_addr *a;
	u8 mac[ETH_ALEN];

	scoped_guard(spinlock_bh, &ppe->l2->lock) {
		a = ppe_addr_untold(ppe);
		if (!a)
			return false;
		a->told = true;
		ether_addr_copy(mac, a->mac);
		info.vid = a->vid;
		if (a->ports)
			brport = ppe_port_next(ppe, __ffs(a->ports))->l2.brport;
	}

	info.addr = mac;
	if (brport)
		call_switchdev_notifiers(SWITCHDEV_FDB_OFFLOADED, brport,
					 &info.info, NULL);

	return true;
}

static struct ppe_addr *ppe_addr_unheard(struct ppe *ppe, struct ppe_bridge **br,
					 bool *rest)
{
	struct ppe_bridge *b;
	struct ppe_addr *a;

	list_for_each_entry(b, &ppe->l2->bridges, list)
		list_for_each_entry(a, &b->addrs, list) {
			if (!a->lane || !(a->sent || a->ours))
				continue;
			*br = b;
			if (a->sent ||
			    time_after(jiffies, a->used + b->ageing * HZ))
				return a;
			*rest = true;
		}

	return NULL;
}

/*
 * The bridge does not see what the switch gets straight from an interface of another
 * device, and would forget who sends there. It leaves such an address to the switch,
 * which takes it away when nobody has used it for the bridge's ageing time.
 */
static bool ppe_bridge_refresh(struct ppe *ppe, bool *rest)
{
	struct switchdev_notifier_fdb_info info = { .offloaded = true };
	unsigned long event = SWITCHDEV_FDB_ADD_TO_BRIDGE;
	struct net_device *dev;
	struct ppe_bridge *b;
	struct ppe_addr *a;
	u8 mac[ETH_ALEN];

	scoped_guard(spinlock_bh, &ppe->l2->lock) {
		a = ppe_addr_unheard(ppe, &b, rest);
		if (!a)
			return false;
		dev = rtnl_dereference(ppe->lanes[a->lane].dev);
		ether_addr_copy(mac, a->mac);
		info.vid = a->vid;
		if (a->sent) {
			a->sent = false;
			a->ours = true;
			*rest = true;
		} else {
			event = SWITCHDEV_FDB_DEL_TO_BRIDGE;
			a->lane = 0;
			a->host = false;
			ppe_l2_addr_apply(ppe, b, a);
			ppe_l2_addr_free(a);
		}
	}

	info.addr = mac;
	if (dev)
		call_switchdev_notifiers(event, dev, &info.info, NULL);

	return true;
}

/*
 * A bridge tells of an address once. Those that the switch had no room for it gets when
 * half of the others behind their port have gone, and not with each that goes: who makes
 * up addresses would keep the bridge busy.
 */
static bool ppe_bridge_has_room(struct ppe_l2 *l2, struct ppe_bridge *b, bool *rest)
{
	struct ppe_crowd *c, *tmp;
	bool room = false;

	guard(spinlock_bh)(&l2->lock);

	list_for_each_entry_safe(c, tmp, &b->crowds, list) {
		if (ppe_addrs_behind(b, c->ifindex) > PPE_LEARN_MAX / 2) {
			*rest = true;
			continue;
		}
		list_del(&c->list);
		kfree(c);
		room = true;
	}

	return room;
}

static void ppe_l2_silent(struct work_struct *work)
{
	struct ppe_l2 *l2 = container_of(to_delayed_work(work), struct ppe_l2,
					 silent);
	struct ppe_bridge *b;
	bool rest = false;

	rtnl_lock();
	while (ppe_bridge_refresh(l2->ppe, &rest))
		;
	list_for_each_entry(b, &l2->bridges, list)
		if (ppe_bridge_has_room(l2, b, &rest))
			ppe_bridge_resync(l2->ppe, b);
	rtnl_unlock();

	if (rest)
		schedule_delayed_work(&l2->silent, PPE_SILENT_LOOK);
}

/* Joining and leaving */

/*
 * The bridge takes the addresses of a port of its own away before that leaves.
 * Those still here are at a bond that stays, without ports of the switch.
 */
static void ppe_port_leave(struct ppe_port *port)
{
	struct ppe *ppe = port->ppe;
	struct net_device *brport = port->l2.brport;
	struct ppe_bridge *b = port->l2.br;
	u8 mask = ~BIT(port->id);
	struct ppe_vlan *v;
	struct ppe_addr *a;
	bool last;

	spin_lock_bh(&ppe->l2->lock);
	b->ports &= mask;
	b->routers &= mask;
	list_for_each_entry(v, &b->vlans, list) {
		v->ports &= mask;
		v->untagged &= mask;
		v->pvid &= mask;
	}
	list_for_each_entry(a, &b->addrs, list) {
		a->ports &= mask;
		if (!a->group && !a->ports) {
			a->host = true;
			a->told = true;
		}
	}
	port->l2.br = NULL;
	port->l2.brport = NULL;
	port->l2.flags = 0;
	last = !ppe_brport_ports(ppe, brport);
	/* The bridge tells of a router once. Behind a port it keeps, it is the host's. */
	b->host_router |= last && port->l2.router;
	ppe_l2_apply(ppe);
	ppe_l2_unlock(ppe);

	if (last)
		ppe_l2_forget(port);
}

static void ppe_bridge_leave(struct ppe_port *port)
{
	struct ppe_l2 *l2 = port->ppe->l2;

	if (!port->l2.br)
		return;

	switchdev_bridge_port_unoffload(port->l2.brport, port, &l2->atomic_nb,
					&l2->blocking_nb);
	ppe_port_leave(port);
}

static struct ppe_bridge *ppe_bridge_new(struct net_device *dev)
{
	struct ppe_bridge *b = kzalloc_obj(*b);
	struct ppe_vlan *v;

	if (!b)
		return NULL;

	b->dev = dev;
	b->filtering = br_vlan_enabled(dev);
	b->snooping = br_multicast_enabled(dev);
	b->host_router = br_multicast_router(dev);
	b->ageing = DIV_ROUND_UP(br_get_ageing_time(dev), USER_HZ);
	INIT_LIST_HEAD(&b->vlans);
	INIT_LIST_HEAD(&b->addrs);
	INIT_LIST_HEAD(&b->crowds);

	v = ppe_vlan_get(b, 0);
	if (!v) {
		kfree(b);
		return NULL;
	}
	v->host = true;

	return b;
}

static unsigned long ppe_brport_flags(struct net_device *brport)
{
	unsigned long flags = 0, all = PPE_BR_FLAGS | PPE_BR_FLAGS_SOFT;
	unsigned int i;

	for_each_set_bit(i, &all, BITS_PER_LONG)
		if (br_port_flag_is_set(brport, BIT(i)))
			flags |= BIT(i);

	return flags;
}

/* What the switch cannot do the bridge does itself, with every frame. */
static bool ppe_bridge_can(struct net_device *brport, struct net_device *dev)
{
	u16 proto;

	if (br_vlan_enabled(dev) &&
	    (br_vlan_get_proto(dev, &proto) || proto != ETH_P_8021Q))
		return false;

	return !br_mst_enabled(dev) &&
	       !(ppe_brport_flags(brport) & PPE_BR_FLAGS_SOFT);
}

static int ppe_bridge_join(struct ppe_port *port, struct net_device *brport,
			   struct net_device *dev,
			   struct netlink_ext_ack *extack)
{
	struct ppe *ppe = port->ppe;
	struct ppe_l2 *l2 = ppe->l2;
	struct ppe_bridge *b, *new = NULL;
	bool router;
	int ret;

	ASSERT_RTNL();

	if (!ppe_bridge_can(brport, dev))
		return -EOPNOTSUPP;

	b = ppe_bridge_find(ppe, dev);
	if (!b) {
		new = ppe_bridge_new(dev);
		if (!new)
			return -ENOMEM;
		b = new;
	}
	ppe_l2_make_room(ppe, 1);
	router = br_multicast_has_router_adjacent(brport, ETH_P_IP) ||
		 br_multicast_has_router_adjacent(brport, ETH_P_IPV6);

	spin_lock_bh(&l2->lock);
	if (new) {
		new->host_router |= router;
		list_add_tail(&new->list, &l2->bridges);
	}
	b->ports |= BIT(port->id);
	if (port->l2.router)
		b->routers |= BIT(port->id);
	ppe_vlan_find(b, 0)->ports |= BIT(port->id);
	port->l2.stp = br_port_get_stp_state(brport);
	port->l2.flags = ppe_brport_flags(brport);
	port->l2.brport = brport;
	port->l2.br = b;
	ret = ppe_l2_apply(ppe);
	ppe_l2_unlock(ppe);
	if (ret)
		goto err;

	ret = switchdev_bridge_port_offload(brport, port->dev, port,
					    &l2->atomic_nb, &l2->blocking_nb,
					    false, extack);
	if (ret)
		goto err;

	/* Groups behind the bridge's other ports are not listed to a new one. */
	ppe_l2_resync(ppe);
	mod_delayed_work(system_percpu_wq, &l2->poll, 0);

	return 0;

err:
	ppe_port_leave(port);

	return ppe_no_room(extack, ret);
}

/* What a bridge wants of its ports may have become possible, or impossible. */
static void ppe_ports_rejoin(struct ppe *ppe)
{
	struct net_device *brport, *dev;
	struct ppe_port *port;
	bool can;

	for_each_ppe_port(ppe, port) {
		brport = port->l2.lag ? port->l2.lag->dev : port->dev;
		dev = netdev_master_upper_dev_get(brport);
		if (!dev || !netif_is_bridge_master(dev))
			continue;
		can = ppe_bridge_can(brport, dev);
		if (port->l2.br && !can) {
			ppe_bridge_leave(port);
			/* Who was learned behind it is behind the host now. */
			scoped_guard(spinlock_bh, &ppe->l2->lock)
				ppe->l2->resync = true;
		} else if (!port->l2.br && can) {
			ppe_bridge_join(port, brport, dev, NULL);
		}
	}
}

static void ppe_l2_poll(struct work_struct *work)
{
	struct ppe_l2 *l2 = container_of(to_delayed_work(work), struct ppe_l2,
					 poll);
	bool again = false, change = false;
	struct net_device *brport;
	struct ppe_bridge *b;
	u8 queriers;

	spin_lock_bh(&l2->lock);
	list_for_each_entry(b, &l2->bridges, list) {
		if (!b->snooping || !b->ports)
			continue;
		brport = ppe_port_next(l2->ppe, __ffs(b->ports))->l2.brport;
		queriers = 0;
		if (br_multicast_has_querier_anywhere(brport, ETH_P_IP))
			queriers |= PPE_QUERIER_V4;
		if (br_multicast_has_querier_anywhere(brport, ETH_P_IPV6))
			queriers |= PPE_QUERIER_V6;
		change |= queriers != b->queriers;
		b->queriers = queriers;
		again = true;
	}
	if (change)
		ppe_l2_apply(l2->ppe);
	ppe_l2_unlock(l2->ppe);

	/* The bridge does not say when it changes. */
	if (again)
		schedule_delayed_work(&l2->poll, HZ);
}

static void ppe_l2_work(struct work_struct *work)
{
	struct ppe_l2 *l2 = container_of(work, struct ppe_l2, work);
	struct ppe_bridge *b;
	bool resync;

	rtnl_lock();

	ppe_ports_rejoin(l2->ppe);
	ppe_lane_sync(l2->ppe);

	scoped_guard(spinlock_bh, &l2->lock) {
		resync = l2->resync;
		l2->resync = false;
	}
	if (resync)
		list_for_each_entry(b, &l2->bridges, list)
			ppe_bridge_resync(l2->ppe, b);

	while (ppe_bridge_tell(l2->ppe))
		;

	rtnl_unlock();
}

/*
 * The parser hashes whole header fields, so a policy that names others has no
 * equivalent.
 */
static u32 ppe_lag_hash(enum netdev_lag_hash hash)
{
	switch (hash) {
	case NETDEV_LAG_HASH_L2:
		return PPE_TRUNK_HASH_DA | PPE_TRUNK_HASH_SA;
	case NETDEV_LAG_HASH_L23:
		return PPE_TRUNK_HASH_DA | PPE_TRUNK_HASH_SA |
		       PPE_TRUNK_HASH_SIP | PPE_TRUNK_HASH_DIP;
	case NETDEV_LAG_HASH_L34:
		return PPE_TRUNK_HASH_SIP | PPE_TRUNK_HASH_DIP |
		       PPE_TRUNK_HASH_SPORT | PPE_TRUNK_HASH_DPORT;
	default:
		return 0;
	}
}

static int ppe_lag_join(struct ppe_port *port, struct net_device *dev,
			const struct netdev_lag_upper_info *info)
{
	struct ppe *ppe = port->ppe;
	const struct ppe_port *other;
	struct ppe_lag *lag = NULL;
	struct net_device *lower;
	struct list_head *iter;
	unsigned int i;
	bool backup;
	u32 hash = 0;
	u8 ports;

	if (!info)
		return -EOPNOTSUPP;
	/* What leaves by a port of another device has to go through the kernel. */
	netdev_for_each_lower_dev(dev, lower, iter)
		if (!ppe_l2_ports_of(ppe, lower))
			return -EOPNOTSUPP;
	backup = info->tx_type == NETDEV_LAG_TX_TYPE_ACTIVEBACKUP;
	if (info->tx_type == NETDEV_LAG_TX_TYPE_HASH)
		hash = ppe_lag_hash(info->hash_type);
	if (!backup && !hash)
		return -EOPNOTSUPP;

	for (i = 0; i < PPE_LAGS; i++) {
		struct ppe_lag *l = &ppe->l2->lags[i];

		/* One register has the fields for both. */
		if (l->dev && l->dev != dev && l->hash && hash &&
		    l->hash != hash)
			return -EOPNOTSUPP;
		if (l->dev == dev || (!l->dev && !lag))
			lag = l;
	}
	if (!lag)
		return -EOPNOTSUPP;

	spin_lock_bh(&ppe->l2->lock);
	ports = lag->ports;
	lag->dev = dev;
	lag->hash = hash;
	lag->backup = backup;
	lag->ports |= BIT(port->id);
	/* A router behind the bond is behind each of its ports. */
	port->l2.router = false;
	for_each_ppe_port(ppe, other)
		if (other->l2.lag == lag)
			port->l2.router = other->l2.router;
	port->l2.lag = lag;
	port->l2.lag_tx = false;
	ppe_l2_apply(ppe);
	ppe_l2_unlock(ppe);
	ppe_flow_drop(ppe, ports);
	ppe_tc_flows(ppe);

	return 0;
}

static void ppe_lag_leave(struct ppe_port *port)
{
	struct ppe *ppe = port->ppe;
	struct ppe_lag *lag = port->l2.lag;
	u8 ports;

	if (!lag)
		return;

	spin_lock_bh(&ppe->l2->lock);
	ports = lag->ports;
	port->l2.lag = NULL;
	port->l2.router = false;
	lag->ports &= ~BIT(port->id);
	if (!lag->ports) {
		lag->dev = NULL;
		lag->hash = 0;
		lag->backup = false;
	}
	ppe_l2_apply(ppe);
	ppe_l2_unlock(ppe);
	ppe_flow_drop(ppe, ports);
	ppe_tc_flows(ppe);
}

static void ppe_lag_change(struct ppe_port *port,
			   const struct netdev_lag_lower_state_info *info)
{
	struct ppe *ppe = port->ppe;

	if (!port->l2.lag || !info)
		return;

	spin_lock_bh(&ppe->l2->lock);
	port->l2.lag_tx = info->link_up && info->tx_enabled;
	ppe_l2_apply(ppe);
	ppe_l2_unlock(ppe);
}

/* VLAN interfaces */

static bool ppe_dev_has_vlan(struct net_device *dev,
			     const struct net_device *vlan)
{
	struct net_device *upper;
	struct list_head *iter;

	netdev_for_each_upper_dev_rcu(dev, upper, iter)
		if (is_vlan_dev(upper) &&
		    vlan_dev_vlan_id(upper) == vlan_dev_vlan_id(vlan) &&
		    vlan_dev_vlan_proto(upper) == vlan_dev_vlan_proto(vlan))
			return true;

	return false;
}

/*
 * The frames of a VLAN that has an interface on a port, or on the port's bond,
 * are not the bridge's.
 */
static int ppe_vlan_dev_sync(struct ppe *ppe, const struct net_device *vlan)
{
	bool stag = vlan_dev_vlan_proto(vlan) == htons(ETH_P_8021AD);
	u16 vid = vlan_dev_vlan_id(vlan);
	struct ppe_l2 *l2 = ppe->l2;
	struct ppe_port *port;
	struct ppe_bridge *b;
	struct ppe_upper *u;
	u8 done = 0, ports;
	int ret = 0;

	ASSERT_RTNL();

	spin_lock_bh(&l2->lock);
	list_for_each_entry(u, &l2->uppers, list) {
		u->was = u->ports;
		if (u->vid == vid && u->stag == stag)
			u->ports = 0;
	}
	for_each_ppe_port(ppe, port) {
		if (done & BIT(port->id))
			continue;
		if (port->l2.lag && ppe_dev_has_vlan(port->l2.lag->dev, vlan))
			ports = port->l2.lag->ports;
		else if (ppe_dev_has_vlan(port->dev, vlan))
			ports = BIT(port->id);
		else
			continue;
		done |= ports;
		u = ppe_upper_get(ppe, vid, stag, ports);
		if (!u) {
			ret = -ENOMEM;
			break;
		}
		u->ports = ports;
	}
	list_for_each_entry(b, &l2->bridges, list)
		if (ppe_vlan_clash(ppe, b))
			ret = ret ?: -EBUSY;
	if (!ret)
		ret = ppe_l2_apply(ppe);
	if (ret) {
		list_for_each_entry(u, &l2->uppers, list)
			u->ports = u->was;
		ppe_l2_apply(ppe);
	}
	ppe_l2_unlock(ppe);

	return ret;
}

/* The VLAN interfaces of a bond that a port has joined or left */
static int ppe_lag_vlans_sync(struct ppe *ppe, struct net_device *lag)
{
	struct net_device *upper;
	struct list_head *iter;
	int ret, err = 0;

	netdev_for_each_upper_dev_rcu(lag, upper, iter) {
		if (!is_vlan_dev(upper))
			continue;
		ret = ppe_vlan_dev_sync(ppe, upper);
		err = err ?: ret;
	}

	return err;
}

static void ppe_upper_leave(struct ppe *ppe, u8 ports, struct net_device *upper)
{
	struct ppe_port *port;

	for_each_ppe_port(ppe, port) {
		if (!(ports & BIT(port->id)))
			continue;
		if (netif_is_bridge_master(upper)) {
			ppe_bridge_leave(port);
		} else if (port->l2.lag && port->l2.lag->dev == upper) {
			ppe_bridge_leave(port);
			ppe_lag_leave(port);
			ppe_lag_vlans_sync(ppe, upper);
		}
	}
}

static int ppe_upper_join(struct ppe *ppe, struct net_device *dev,
			  struct netdev_notifier_changeupper_info *info,
			  struct netlink_ext_ack *extack)
{
	struct net_device *upper = info->upper_dev;
	u8 ports = ppe_l2_ports_of(ppe, dev);
	struct ppe_port *port;
	int ret = 0;

	if (ports && is_vlan_dev(upper))
		return ppe_no_room(extack, ppe_vlan_dev_sync(ppe, upper));

	/* A bond with a port of another device is not one of the switch any more. */
	if (!ports && netif_is_lag_master(upper) && ppe_l2_ports_of(ppe, upper)) {
		ppe_upper_leave(ppe, ppe_l2_ports_of(ppe, upper), upper);
		ret = -EOPNOTSUPP;
	}

	for_each_ppe_port(ppe, port) {
		if (!(ports & BIT(port->id)))
			continue;
		if (netif_is_bridge_master(upper)) {
			ret = ppe_bridge_join(port, dev, upper, extack);
		} else if (netif_is_lag_master(upper) && port->dev == dev) {
			ret = ppe_lag_join(port, upper, info->upper_info);
			if (!ret)
				ret = ppe_no_room(extack,
						  ppe_lag_vlans_sync(ppe, upper));
			if (!ret && netif_is_bridge_port(upper))
				ret = ppe_bridge_join(port, upper,
						      netdev_master_upper_dev_get(upper),
						      extack);
		}
		if (ret && ret != -EOPNOTSUPP) {
			ppe_upper_leave(ppe, ports, upper);
			return ret;
		}
	}

	/* Every frame goes to the host then, as from any other device. */
	if (ret)
		NL_SET_ERR_MSG_WEAK_MOD(extack,
					"the switch cannot do this, the kernel does");

	return 0;
}

/* Notifiers */

/**
 * ppe_l2_resync() - ask the bridges for everything they know, a little later
 * @ppe: the packet engine
 */
void ppe_l2_resync(struct ppe *ppe)
{
	scoped_guard(spinlock_bh, &ppe->l2->lock)
		ppe->l2->resync = true;
	schedule_work(&ppe->l2->work);
}

static int ppe_netdev_event(struct notifier_block *nb, unsigned long event,
			    void *ptr)
{
	struct ppe_l2 *l2 = container_of(nb, struct ppe_l2, netdev_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	struct netdev_notifier_changelowerstate_info *lower = ptr;
	struct netdev_notifier_changeupper_info *upper = ptr;
	int ret = 0;

	switch (event) {
	case NETDEV_PRECHANGEUPPER:
		if (!upper->linking)
			ppe_upper_leave(l2->ppe, ppe_l2_ports_of(l2->ppe, dev),
					upper->upper_dev);
		break;
	case NETDEV_CHANGEUPPER:
		if (upper->linking)
			ret = ppe_upper_join(l2->ppe, dev, upper,
					     netdev_notifier_info_to_extack(ptr));
		else if (is_vlan_dev(upper->upper_dev) &&
			 ppe_l2_ports_of(l2->ppe, dev))
			ppe_vlan_dev_sync(l2->ppe, upper->upper_dev);
		break;
	case NETDEV_CHANGELOWERSTATE:
		if (ppe_port_check(dev))
			ppe_lag_change(netdev_priv(dev),
				       lower->lower_state_info);
		break;
	}

	return notifier_from_errno(ret);
}

static int ppe_atomic_event(struct notifier_block *nb, unsigned long event,
			    void *ptr)
{
	struct ppe_l2 *l2 = container_of(nb, struct ppe_l2, atomic_nb);

	switch (event) {
	case SWITCHDEV_FDB_ADD_TO_DEVICE:
	case SWITCHDEV_FDB_DEL_TO_DEVICE:
		ppe_fdb_event(l2->ppe, event == SWITCHDEV_FDB_ADD_TO_DEVICE,
			      ptr);
		break;
	case SWITCHDEV_PORT_ATTR_SET:
		return notifier_from_errno(ppe_attr_event(l2->ppe, ptr));
	}

	return NOTIFY_DONE;
}

static int ppe_blocking_event(struct notifier_block *nb, unsigned long event,
			      void *ptr)
{
	struct ppe_l2 *l2 = container_of(nb, struct ppe_l2, blocking_nb);
	int ret;

	switch (event) {
	case SWITCHDEV_PORT_OBJ_ADD:
	case SWITCHDEV_PORT_OBJ_DEL:
		ret = ppe_obj_event(l2->ppe, event == SWITCHDEV_PORT_OBJ_ADD,
				    ptr);
		return notifier_from_errno(ret);
	case SWITCHDEV_PORT_ATTR_SET:
		return notifier_from_errno(ppe_attr_event(l2->ppe, ptr));
	}

	return NOTIFY_DONE;
}

/**
 * ppe_switchdev_init() - listen to bridges
 * @ppe: the packet engine, whose ports are not registered yet
 *
 * Return: 0 or an error of the notifier chains.
 */
int ppe_switchdev_init(struct ppe *ppe)
{
	struct ppe_l2 *l2 = ppe->l2;
	int ret;

	INIT_WORK(&l2->work, ppe_l2_work);
	INIT_DELAYED_WORK(&l2->poll, ppe_l2_poll);
	INIT_DELAYED_WORK(&l2->silent, ppe_l2_silent);
	l2->netdev_nb.notifier_call = ppe_netdev_event;
	l2->atomic_nb.notifier_call = ppe_atomic_event;
	l2->blocking_nb.notifier_call = ppe_blocking_event;

	ret = register_switchdev_notifier(&l2->atomic_nb);
	if (ret)
		return ret;
	ret = register_switchdev_blocking_notifier(&l2->blocking_nb);
	if (ret)
		goto err_atomic;
	ret = register_netdevice_notifier(&l2->netdev_nb);
	if (ret)
		goto err_blocking;

	return 0;

err_blocking:
	unregister_switchdev_blocking_notifier(&l2->blocking_nb);
err_atomic:
	unregister_switchdev_notifier(&l2->atomic_nb);

	return ret;
}

/* The ports are gone, and with them every bridge's state. */
void ppe_switchdev_exit(struct ppe *ppe)
{
	struct ppe_l2 *l2 = ppe->l2;

	unregister_netdevice_notifier(&l2->netdev_nb);
	unregister_switchdev_blocking_notifier(&l2->blocking_nb);
	unregister_switchdev_notifier(&l2->atomic_nb);
	cancel_delayed_work_sync(&l2->poll);
	cancel_delayed_work_sync(&l2->silent);
	cancel_work_sync(&l2->work);
}
