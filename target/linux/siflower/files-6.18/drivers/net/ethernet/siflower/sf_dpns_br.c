// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS bridge offload.
 *
 * The NPU switches unicast between the Ethernet ports of a VLAN-unaware
 * Linux bridge:
 *
 * - The bridge learns from the frames the NPU hands to the host (unknown
 *   source or destination, broadcast and multicast), and floods them. Its
 *   FDB entries become MAC table entries of their port, and the bridge sees
 *   them as offloaded, externally learned entries.
 * - The NPU marks the MAC table entries it uses, and entries that were not
 *   used for the ageing time of the bridge are removed here, since the bridge
 *   no longer sees the frames.
 * - The L2 isolation table lets the NPU switch between ports of the same
 *   bridge only, and not between two isolated ports.
 *
 * VLAN-aware bridges stay in software.
 */
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/jiffies.h>
#include <linux/list.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <net/switchdev.h>

#include "dpns.h"
#include "sf_dpns_l2.h"

/* the longest time between two ageing passes */
#define DPNS_BR_AGE_PERIOD_MAX	(10 * HZ)

struct dpns_fdb {
	struct list_head node;
	u8 addr[ETH_ALEN];
	unsigned int port;
	int mac;			/* MAC table entry, -1: not offloaded */
	/* learned by the bridge: aged here, not by the bridge */
	bool learned;
	/* not offloaded, and removed from the bridge: aged here */
	bool returned;
	unsigned long last_used;	/* jiffies */
};

struct dpns_br {
	struct dpns_priv *priv;
	struct notifier_block nb;
	struct notifier_block blocking_nb;
	/* FDB changes in the order the bridge made them */
	struct workqueue_struct *wq;
	struct delayed_work age_work;
	struct work_struct isolation_work;
	/* protects fdbs */
	struct mutex lock;
	struct list_head fdbs;
	/* ports with the bridge port flag BR_ISOLATED, RTNL */
	u32 isolated;
	/* ports in the STP state forwarding, RTNL */
	u32 forwarding;
	/* ports offloaded to their bridge, RTNL */
	u32 offloaded;
};

struct dpns_br_work {
	struct work_struct work;
	struct dpns_br *br;
	struct net_device *dev;
	unsigned long event;
	u8 addr[ETH_ALEN];
	bool learned;
};

/* the bridge of @dev if it is one of our ports, in a VLAN-unaware bridge */
static struct net_device *dpns_br_of(struct dpns_priv *priv,
				     struct net_device *dev)
{
	struct net_device *bridge;
	int id = dpns_port_id(dev);

	if (id < 0 || priv->ports[id].dev != dev)
		return NULL;

	bridge = netdev_master_upper_dev_get_rcu(dev);
	if (!bridge || !netif_is_bridge_master(bridge) || br_vlan_enabled(bridge))
		return NULL;

	return bridge;
}

/* let ports of the same bridge reach each other, RTNL */
static void dpns_br_isolation_update(struct dpns_priv *priv)
{
	struct net_device *bridge[DPNS_PHYS_PORTS] = {};
	u32 isolated = priv->br->isolated;
	unsigned int p, q;
	u32 allow;

	ASSERT_RTNL();

	rcu_read_lock();
	for (p = 0; p < DPNS_PHYS_PORTS; p++)
		if (priv->ports[p].dev)
			bridge[p] = dpns_br_of(priv, priv->ports[p].dev);
	rcu_read_unlock();

	for (p = 0; p < DPNS_PHYS_PORTS; p++)
		if (!(priv->br->forwarding & BIT(p)))
			bridge[p] = NULL;

	for (p = 0; p < DPNS_PHYS_PORTS; p++) {
		allow = 0;
		for (q = 0; q < DPNS_PHYS_PORTS; q++) {
			if (q == p || !bridge[p] || bridge[q] != bridge[p])
				continue;
			if (isolated & BIT(p) && isolated & BIT(q))
				continue;
			allow |= BIT(q);
		}
		dpns_se_port_l2_allow(priv, p, allow);
	}
}

static struct dpns_fdb *dpns_fdb_find(struct dpns_br *br, const u8 *addr)
{
	struct dpns_fdb *fdb;

	list_for_each_entry(fdb, &br->fdbs, node)
		if (ether_addr_equal(fdb->addr, addr))
			return fdb;

	return NULL;
}

static void dpns_fdb_free(struct dpns_br *br, struct dpns_fdb *fdb)
{
	dpns_mac_fdb_clear(br->priv, fdb->mac);
	list_del(&fdb->node);
	kfree(fdb);
}

static void dpns_br_notify(unsigned long event, struct net_device *dev,
			   const u8 *addr, bool offloaded)
{
	struct switchdev_notifier_fdb_info info = {
		.addr = addr,
		.offloaded = offloaded,
	};

	call_switchdev_notifiers(event, dev, &info.info, NULL);
}

/* give an offloaded entry back to the bridge */
static void dpns_fdb_return(struct dpns_br *br, struct dpns_fdb *fdb)
{
	struct net_device *dev = br->priv->ports[fdb->port].dev;

	if (fdb->mac <= 0)
		return;
	if (dev)
		dpns_br_notify(fdb->learned ? SWITCHDEV_FDB_DEL_TO_BRIDGE :
			       SWITCHDEV_FDB_OFFLOADED, dev, fdb->addr,
			       fdb->vid, false);
	dpns_fdb_unoffload(br, fdb);
	/* the bridge has no entry left to tell us about */
	fdb->returned = fdb->learned;
	fdb->last_used = jiffies;
}

/*
 * The MAC table has one entry per address for all VLANs. An address the
 * bridge reaches through different ports on different VLANs stays with the
 * bridge on all of them: its entries are kept here, not offloaded, until the
 * bridge removes them or, when they were learned, for the ageing time.
 */
static bool dpns_fdb_conflict(struct dpns_br *br, struct dpns_fdb *fdb,
			      unsigned int port)
{
	struct dpns_fdb *other;
	bool conflict = false;

	list_for_each_entry(other, &br->fdbs, node)
		if (other != fdb && other->port != port &&
		    ether_addr_equal(other->addr, fdb->addr))
			conflict = true;
	if (!conflict)
		return false;

	list_for_each_entry(other, &br->fdbs, node)
		if (ether_addr_equal(other->addr, fdb->addr))
			dpns_fdb_return(br, other);

	return true;
}

static void dpns_br_fdb_add(struct dpns_br *br, struct dpns_br_work *w,
			    unsigned int port)
{
	struct dpns_fdb *fdb = dpns_fdb_find(br, w->addr);
	int ret;

	if (!fdb) {
		fdb = kzalloc(sizeof(*fdb), GFP_KERNEL);
		if (!fdb)
			return;
		ether_addr_copy(fdb->addr, w->addr);
		fdb->mac = -1;
		list_add(&fdb->node, &br->fdbs);
	}

	if (dpns_fdb_conflict(br, fdb, port)) {
		netdev_dbg(w->dev, "FDB entry %pM vid %u not offloaded: on another port on another VLAN\n",
			   w->addr, w->vid);
		fdb->port = port;
		fdb->learned = w->learned;
		fdb->returned = false;
		fdb->last_used = jiffies;
		return;
	}

	ret = dpns_mac_fdb_set(br->priv, w->addr, port);
	if (ret < 0) {
		netdev_dbg(w->dev, "FDB entry %pM not offloaded: %d\n", w->addr, ret);
		if (fdb->mac > 0)
			dpns_mac_fdb_clear(br->priv, fdb->mac);
		list_del(&fdb->node);
		kfree(fdb);
		return;
	}
	fdb->mac = ret;
	fdb->port = port;
	fdb->learned = w->learned;
	fdb->returned = false;
	fdb->last_used = jiffies;

	dpns_br_notify(SWITCHDEV_FDB_OFFLOADED, w->dev, w->addr, true);
	/* the bridge does not see the frames any more: we age the entry */
	if (w->learned)
		dpns_br_notify(SWITCHDEV_FDB_ADD_TO_BRIDGE, w->dev, w->addr, true);
}

static void dpns_br_work_fn(struct work_struct *work)
{
	struct dpns_br_work *w = container_of(work, struct dpns_br_work, work);
	struct dpns_br *br = w->br;
	struct dpns_fdb *fdb;
	int port;

	rtnl_lock();
	mutex_lock(&br->lock);
	port = dpns_port_id(w->dev);
	switch (w->event) {
	case SWITCHDEV_FDB_ADD_TO_DEVICE:
		if (port >= 0)
			dpns_br_fdb_add(br, w, port);
		break;
	case SWITCHDEV_FDB_DEL_TO_DEVICE:
		fdb = dpns_fdb_find(br, w->addr);
		/* not when the address has moved on to another port */
		if (fdb && fdb->port == port)
			dpns_fdb_free(br, fdb);
		break;
	}
	mutex_unlock(&br->lock);
	rtnl_unlock();

	dev_put(w->dev);
	kfree(w);
}

/* FDB changes of the bridge, in atomic context */
static int dpns_br_event(struct notifier_block *nb, unsigned long event,
			 void *ptr)
{
	struct dpns_br *br = container_of(nb, struct dpns_br, nb);
	struct net_device *dev = switchdev_notifier_info_to_dev(ptr);
	struct switchdev_notifier_fdb_info *info = ptr;
	struct dpns_br_work *w;

	if (event != SWITCHDEV_FDB_ADD_TO_DEVICE &&
	    event != SWITCHDEV_FDB_DEL_TO_DEVICE)
		return NOTIFY_DONE;
	/* no VLANs, and not the bridge's own addresses */
	if (info->vid || info->is_local || !dpns_br_of(br->priv, dev))
		return NOTIFY_DONE;

	w = kzalloc(sizeof(*w), GFP_ATOMIC);
	if (!w)
		return NOTIFY_BAD;
	INIT_WORK(&w->work, dpns_br_work_fn);
	w->br = br;
	w->dev = dev;
	w->event = event;
	ether_addr_copy(w->addr, info->addr);
	w->learned = !info->added_by_user;
	dev_hold(dev);
	queue_work(br->wq, &w->work);

	return NOTIFY_DONE;
}

/* port attributes, under RTNL */
static int dpns_br_blocking_event(struct notifier_block *nb,
				  unsigned long event, void *ptr)
{
	struct dpns_br *br = container_of(nb, struct dpns_br, blocking_nb);
	struct net_device *dev = switchdev_notifier_info_to_dev(ptr);
	struct switchdev_notifier_port_attr_info *info = ptr;
	const struct switchdev_attr *attr;
	int port;

	if (event != SWITCHDEV_PORT_ATTR_SET)
		return NOTIFY_DONE;

	attr = info->attr;
	switch (attr->id) {
	case SWITCHDEV_ATTR_ID_PORT_BRIDGE_FLAGS:
		port = dpns_port_id(dev);
		if (port < 0 || br->priv->ports[port].dev != dev)
			return NOTIFY_DONE;
		/* the other flags are the bridge's business */
		info->handled = true;
		if (!(attr->u.brport_flags.mask & BR_ISOLATED))
			return NOTIFY_OK;
		if (attr->u.brport_flags.val & BR_ISOLATED)
			br->isolated |= BIT(port);
		else
			br->isolated &= ~BIT(port);
		dpns_br_isolation_update(br->priv);
		return NOTIFY_OK;
	case SWITCHDEV_ATTR_ID_PORT_STP_STATE:
		port = dpns_port_id(dev);
		if (port < 0 || br->priv->ports[port].dev != dev)
			return NOTIFY_DONE;
		info->handled = true;
		if (attr->u.stp_state == BR_STATE_FORWARDING)
			br->forwarding |= BIT(port);
		else
			br->forwarding &= ~BIT(port);
		dpns_br_isolation_update(br->priv);
		return NOTIFY_OK;
	case SWITCHDEV_ATTR_ID_BRIDGE_AGEING_TIME:
		/* age by the new time from now on */
		if (netif_is_bridge_master(dev))
			mod_delayed_work(br->wq, &br->age_work, 0);
		return NOTIFY_DONE;
	case SWITCHDEV_ATTR_ID_BRIDGE_VLAN_FILTERING:
		/* the bridge applies it after the notification */
		if (netif_is_bridge_master(dev))
			queue_work(br->wq, &br->isolation_work);
		return NOTIFY_DONE;
	default:
		return NOTIFY_DONE;
	}
}

/* remove the entries the NPU has not used for the ageing time */
static void dpns_br_age(struct work_struct *work)
{
	struct dpns_br *br = container_of(to_delayed_work(work), struct dpns_br,
					  age_work);
	unsigned long period = DPNS_BR_AGE_PERIOD_MAX, ageing;
	struct dpns_priv *priv = br->priv;
	struct dpns_fdb *fdb, *tmp;
	struct net_device *dev, *bridge;

	rtnl_lock();
	mutex_lock(&br->lock);
	list_for_each_entry_safe(fdb, tmp, &br->fdbs, node) {
		if (!fdb->learned || (fdb->mac <= 0 && !fdb->returned))
			continue;
		dev = priv->ports[fdb->port].dev;
		bridge = dev ? netdev_master_upper_dev_get(dev) : NULL;
		if (!bridge || !netif_is_bridge_master(bridge))
			continue;

		ageing = clock_t_to_jiffies(br_get_ageing_time(bridge));
		period = min(period, ageing / 2);
		if (dpns_mac_hit(priv, fdb->mac)) {
			fdb->last_used = jiffies;
			continue;
		}
		if (time_before(jiffies, fdb->last_used + ageing))
			continue;

		/* the bridge does not tell us back */
		dpns_br_notify(SWITCHDEV_FDB_DEL_TO_BRIDGE, dev, fdb->addr, false);
		dpns_fdb_free(br, fdb);
	}
	mutex_unlock(&br->lock);
	rtnl_unlock();

	queue_delayed_work(br->wq, &br->age_work, max_t(unsigned long, period, HZ));
}

static void dpns_br_isolation_work(struct work_struct *work)
{
	struct dpns_br *br = container_of(work, struct dpns_br, isolation_work);

	rtnl_lock();
	dpns_br_isolation_update(br->priv);
	rtnl_unlock();
}

/*
 * Offload @dev to its bridge: the bridge replays its FDB entries to us, and
 * removes them when the port leaves. RTNL.
 */
static void dpns_br_join(struct dpns_br *br, struct net_device *dev,
			 unsigned int port, struct netlink_ext_ack *extack)
{
	int err;

	if (br->offloaded & BIT(port))
		return;

	err = switchdev_bridge_port_offload(dev, dev, br->priv, &br->nb,
					    &br->blocking_nb, false, extack);
	if (err) {
		netdev_warn(dev, "bridge port not offloaded: %d\n", err);
		return;
	}
	br->offloaded |= BIT(port);
	if (br_port_flag_is_set(dev, BR_ISOLATED))
		br->isolated |= BIT(port);
}

static void dpns_br_leave(struct dpns_br *br, struct net_device *dev,
			  unsigned int port)
{
	if (!(br->offloaded & BIT(port)))
		return;

	switchdev_bridge_port_unoffload(dev, br->priv, &br->nb, &br->blocking_nb);
	br->offloaded &= ~BIT(port);
	br->isolated &= ~BIT(port);
}

/* netdev events of the Ethernet port @dev, RTNL */
void dpns_br_netdev_event(struct dpns_priv *priv, struct net_device *dev,
			  unsigned long event, void *ptr)
{
	struct netdev_notifier_changeupper_info *info = ptr;
	struct dpns_br *br = priv->br;
	int port = dpns_port_id(dev);

	if (!br || port < 0)
		return;

	switch (event) {
	case NETDEV_PRECHANGEUPPER:
		if (!info->linking && netif_is_bridge_master(info->upper_dev))
			dpns_br_leave(br, dev, port);
		break;
	case NETDEV_CHANGEUPPER:
		if (info->linking && netif_is_bridge_master(info->upper_dev))
			dpns_br_join(br, dev, port, netdev_notifier_info_to_extack(ptr));
		dpns_br_isolation_update(priv);
		break;
	case NETDEV_UNREGISTER:
		dpns_br_leave(br, dev, port);
		dpns_br_isolation_update(priv);
		break;
	}
}

int dpns_br_init(struct dpns_priv *priv)
{
	struct net_device *dev;
	struct dpns_br *br;
	unsigned int p;
	int ret;

	br = devm_kzalloc(priv->dev, sizeof(*br), GFP_KERNEL);
	if (!br)
		return -ENOMEM;
	br->priv = priv;
	INIT_LIST_HEAD(&br->fdbs);
	ret = devm_mutex_init(priv->dev, &br->lock);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&br->age_work, dpns_br_age);
	INIT_WORK(&br->isolation_work, dpns_br_isolation_work);
	br->wq = alloc_ordered_workqueue("dpns_br", 0);
	if (!br->wq)
		return -ENOMEM;
	priv->br = br;

	br->nb.notifier_call = dpns_br_event;
	ret = register_switchdev_notifier(&br->nb);
	if (ret)
		goto err_wq;
	br->blocking_nb.notifier_call = dpns_br_blocking_event;
	ret = register_switchdev_blocking_notifier(&br->blocking_nb);
	if (ret)
		goto err_nb;

	/* ports that are in a bridge already */
	rtnl_lock();
	for (p = 0; p < DPNS_PHYS_PORTS; p++) {
		dev = priv->ports[p].dev;
		if (dev && netif_is_bridge_port(dev))
			dpns_br_join(br, dev, p, NULL);
	}
	dpns_br_isolation_update(priv);
	rtnl_unlock();

	queue_delayed_work(br->wq, &br->age_work, DPNS_BR_AGE_PERIOD_MAX);
	return 0;

err_nb:
	unregister_switchdev_notifier(&br->nb);
err_wq:
	destroy_workqueue(br->wq);
	priv->br = NULL;
	return ret;
}

void dpns_br_exit(struct dpns_priv *priv)
{
	struct dpns_br *br = priv->br;
	struct dpns_fdb *fdb, *tmp;
	struct net_device *dev;
	unsigned int p;

	if (!br)
		return;

	unregister_switchdev_blocking_notifier(&br->blocking_nb);
	unregister_switchdev_notifier(&br->nb);
	cancel_delayed_work_sync(&br->age_work);
	flush_workqueue(br->wq);

	rtnl_lock();
	/* the bridge ages its entries again, and switches in software */
	mutex_lock(&br->lock);
	list_for_each_entry_safe(fdb, tmp, &br->fdbs, node) {
		dev = priv->ports[fdb->port].dev;
		if (dev)
			dpns_br_notify(fdb->learned ? SWITCHDEV_FDB_DEL_TO_BRIDGE :
				       SWITCHDEV_FDB_OFFLOADED, dev, fdb->addr,
				       false);
		dpns_fdb_free(br, fdb);
	}
	mutex_unlock(&br->lock);
	for (p = 0; p < DPNS_PHYS_PORTS; p++) {
		dev = priv->ports[p].dev;
		if (dev)
			dpns_br_leave(br, dev, p);
		dpns_se_port_l2_allow(priv, p, 0);
	}
	rtnl_unlock();

	/* runs what leaving queued */
	destroy_workqueue(br->wq);
	priv->br = NULL;
}
