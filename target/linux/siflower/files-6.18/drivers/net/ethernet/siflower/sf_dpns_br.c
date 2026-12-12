// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS bridge offload.
 *
 * The NPU switches unicast between the Ethernet ports of a Linux bridge:
 *
 * - The bridge learns from the frames the NPU hands to the host (unknown
 *   source or destination, broadcast and multicast), and floods them. Its
 *   FDB entries become MAC table entries of their port, and the bridge sees
 *   them as offloaded, externally learned entries.
 * - The NPU marks the MAC table entries it uses, and entries that were not
 *   used for the ageing time of the bridge are removed here, since the bridge
 *   no longer sees the frames.
 * - The L2 isolation table lets the NPU switch between ports of the same
 *   bridge only, not between two isolated ports, and not to or from a port
 *   the bridge does not forward on (STP).
 * - In a VLAN-aware bridge, the VLANs of a port are NPU VLAN entries with the
 *   port as a member, untagged where the bridge sends them untagged, and its
 *   PVID is the port VLAN of untagged packets. Packets of VLANs the port is
 *   not a member of go to the host, which drops them. FDB entries of all
 *   VLANs of an address share one MAC table entry for any VLAN, since the
 *   NPU hashes the address only: the address is expected on one port.
 * - With multicast snooping, the groups of the bridge (MDB) become MAC table
 *   entries of their group address with the member ports and the ports that
 *   lead to a multicast router. The host port is added when the host needs
 *   the packets: it is a member or a multicast router, or the bridge has
 *   ports outside the NPU. The NPU hands the host a copy, which the bridge
 *   does not forward again to the ports of the NPU. Group reports keep
 *   reaching the host, since the NPU hands it IP packets with options (the
 *   Router Alert of IGMP and MLD). Packets the NPU may not forward to all
 *   ports of their entry (isolation, STP) go to the host.
 */
#include <linux/bitmap.h>
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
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
	u16 vid;
	unsigned int port;
	int mac;			/* MAC table entry, -1: not offloaded */
	/* learned by the bridge: aged here, not by the bridge */
	bool learned;
	/* not offloaded, and removed from the bridge: aged here */
	bool returned;
	unsigned long last_used;	/* jiffies */
};

/* VLANs of a bridge port */
struct dpns_br_vlans {
	DECLARE_BITMAP(member, VLAN_N_VID);
	DECLARE_BITMAP(untagged, VLAN_N_VID);
	u16 pvid;
};

/* a multicast group address of a bridge, by its MAC address */
struct dpns_mdb {
	struct list_head node;
	struct net_device *bridge;
	u8 addr[ETH_ALEN];
	u16 vid;
	/*
	 * groups of the address on each port: IP groups share MAC addresses,
	 * and so do the sources of a group
	 */
	unsigned int ports[DPNS_PHYS_PORTS];
	/* host membership, notified through each offloaded port */
	unsigned int host[DPNS_PHYS_PORTS];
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
	/* ports that lead to a multicast router, RTNL */
	u32 mrouter;
	/* multicast groups of the bridges, RTNL */
	struct list_head mdbs;
	/* VLANs of the ports in their bridge, and in the NPU; RTNL */
	struct dpns_br_vlans vlans[DPNS_PHYS_PORTS];
	struct dpns_br_vlans hw[DPNS_PHYS_PORTS];
	/* MAC table entries read for ageing, and used, in one pass */
	DECLARE_BITMAP(age_read, DPNS_MAC_ENTRIES);
	DECLARE_BITMAP(age_hit, DPNS_MAC_ENTRIES);
};

struct dpns_br_work {
	struct work_struct work;
	struct dpns_br *br;
	struct net_device *dev;
	unsigned long event;
	u8 addr[ETH_ALEN];
	u16 vid;
	bool learned;
};

/* the bridge of @dev if it is one of our ports */
static struct net_device *dpns_br_of(struct dpns_priv *priv,
				     struct net_device *dev)
{
	struct net_device *bridge;
	int id = dpns_port_id(dev);

	if (id < 0 || priv->ports[id].dev != dev)
		return NULL;

	bridge = netdev_master_upper_dev_get_rcu(dev);
	if (!bridge || !netif_is_bridge_master(bridge))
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

/* the entry of @addr on VLAN @vid, or on any VLAN for a negative @vid */
static struct dpns_fdb *dpns_fdb_find(struct dpns_br *br, const u8 *addr,
				      int vid)
{
	struct dpns_fdb *fdb;

	list_for_each_entry(fdb, &br->fdbs, node)
		if (ether_addr_equal(fdb->addr, addr) &&
		    (vid < 0 || fdb->vid == vid))
			return fdb;

	return NULL;
}

/* another offloaded entry of the address of @fdb, on any VLAN */
static bool dpns_fdb_shared(struct dpns_br *br, const struct dpns_fdb *fdb)
{
	struct dpns_fdb *other;

	list_for_each_entry(other, &br->fdbs, node)
		if (other != fdb && other->mac > 0 &&
		    ether_addr_equal(other->addr, fdb->addr))
			return true;

	return false;
}

/* remove @fdb from the MAC table; it stays in the list */
static void dpns_fdb_unoffload(struct dpns_br *br, struct dpns_fdb *fdb)
{
	if (fdb->mac <= 0)
		return;
	/* the MAC table entry stays while another VLAN has the address */
	if (!dpns_fdb_shared(br, fdb))
		dpns_mac_fdb_clear(br->priv, fdb->mac);
	fdb->mac = -1;
}

static void dpns_fdb_free(struct dpns_br *br, struct dpns_fdb *fdb)
{
	dpns_fdb_unoffload(br, fdb);
	list_del(&fdb->node);
	kfree(fdb);
}

static void dpns_br_notify(unsigned long event, struct net_device *dev,
			   const u8 *addr, u16 vid, bool offloaded)
{
	struct switchdev_notifier_fdb_info info = {
		.addr = addr,
		.vid = vid,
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
	struct dpns_fdb *fdb = dpns_fdb_find(br, w->addr, w->vid);
	int ret;

	if (!fdb) {
		fdb = kzalloc(sizeof(*fdb), GFP_KERNEL);
		if (!fdb)
			return;
		ether_addr_copy(fdb->addr, w->addr);
		fdb->vid = w->vid;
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
		netdev_dbg(w->dev, "FDB entry %pM vid %u not offloaded: %d\n",
			   w->addr, w->vid, ret);
		/* an entry we offloaded before: the bridge takes it back */
		if (fdb->mac > 0)
			dpns_br_notify(fdb->learned ? SWITCHDEV_FDB_DEL_TO_BRIDGE :
				       SWITCHDEV_FDB_OFFLOADED, w->dev, w->addr,
				       w->vid, false);
		dpns_fdb_free(br, fdb);
		return;
	}
	fdb->mac = ret;
	fdb->port = port;
	fdb->learned = w->learned;
	fdb->returned = false;
	fdb->last_used = jiffies;

	dpns_br_notify(SWITCHDEV_FDB_OFFLOADED, w->dev, w->addr, w->vid, true);
	/* the bridge does not see the frames any more: we age the entry */
	if (w->learned)
		dpns_br_notify(SWITCHDEV_FDB_ADD_TO_BRIDGE, w->dev, w->addr,
			       w->vid, true);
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
		fdb = dpns_fdb_find(br, w->addr, w->vid);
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
	/* not the bridge's own addresses */
	if (info->is_local || !dpns_br_of(br->priv, dev))
		return NOTIFY_DONE;

	w = kzalloc(sizeof(*w), GFP_ATOMIC);
	if (!w)
		return NOTIFY_BAD;
	INIT_WORK(&w->work, dpns_br_work_fn);
	w->br = br;
	w->dev = dev;
	w->event = event;
	ether_addr_copy(w->addr, info->addr);
	w->vid = info->vid;
	w->learned = !info->added_by_user;
	dev_hold(dev);
	queue_work(br->wq, &w->work);

	return NOTIFY_DONE;
}

/*
 * Give @port the NPU VLANs it has in its bridge while it is offloaded to a
 * VLAN-aware bridge, none otherwise. RTNL.
 */
static void dpns_br_vlan_sync(struct dpns_br *br, unsigned int port)
{
	struct dpns_br_vlans *want = &br->vlans[port], *hw = &br->hw[port];
	struct dpns_priv *priv = br->priv;
	struct net_device *dev = priv->ports[port].dev, *bridge = NULL;
	unsigned int vid;
	bool aware, untagged;
	u16 pvid;
	int err;

	ASSERT_RTNL();

	rcu_read_lock();
	if (dev && br->offloaded & BIT(port))
		bridge = dpns_br_of(priv, dev);
	aware = bridge && br_vlan_enabled(bridge);
	rcu_read_unlock();

	/* the port VLAN first, before its VLAN goes */
	pvid = aware && test_bit(want->pvid, hw->member) ? want->pvid : 0;
	if (pvid != hw->pvid && !dpns_se_port_pvid(priv, port, pvid))
		hw->pvid = pvid;

	for_each_set_bit(vid, hw->member, VLAN_N_VID) {
		if (aware && test_bit(vid, want->member))
			continue;
		if (vid == hw->pvid && !dpns_se_port_pvid(priv, port, 0))
			hw->pvid = 0;
		dpns_vlan_put(priv, vid, port);
		__clear_bit(vid, hw->member);
		__clear_bit(vid, hw->untagged);
	}
	if (!aware)
		return;

	for_each_set_bit(vid, want->member, VLAN_N_VID) {
		if (!test_bit(vid, hw->member)) {
			err = dpns_vlan_get(priv, vid, port);
			if (err) {
				netdev_warn(dev, "VLAN %u not offloaded: %d\n",
					    vid, err);
				continue;
			}
			__set_bit(vid, hw->member);
		}
		untagged = test_bit(vid, want->untagged);
		if (untagged != test_bit(vid, hw->untagged) &&
		    !dpns_vlan_untagged(priv, vid, port, untagged))
			__assign_bit(vid, hw->untagged, untagged);
	}

	pvid = test_bit(want->pvid, hw->member) ? want->pvid : 0;
	if (pvid != hw->pvid && !dpns_se_port_pvid(priv, port, pvid))
		hw->pvid = pvid;
}

/* a VLAN of a port in its bridge, under RTNL */
static int dpns_br_port_vlan(struct dpns_br *br, unsigned long event,
			     struct switchdev_notifier_port_obj_info *info)
{
	struct net_device *dev = switchdev_notifier_info_to_dev(&info->info);
	const struct switchdev_obj_port_vlan *vlan;
	struct dpns_br_vlans *v;
	int port = dpns_port_id(dev);

	if (info->obj->id != SWITCHDEV_OBJ_ID_PORT_VLAN || port < 0 ||
	    br->priv->ports[port].dev != dev)
		return NOTIFY_DONE;

	vlan = SWITCHDEV_OBJ_PORT_VLAN(info->obj);
	if (vlan->vid >= VLAN_N_VID)
		return NOTIFY_DONE;
	v = &br->vlans[port];
	info->handled = true;

	if (event == SWITCHDEV_PORT_OBJ_ADD) {
		__set_bit(vlan->vid, v->member);
		__assign_bit(vlan->vid, v->untagged,
			     vlan->flags & BRIDGE_VLAN_INFO_UNTAGGED);
		if (vlan->flags & BRIDGE_VLAN_INFO_PVID)
			v->pvid = vlan->vid;
		else if (v->pvid == vlan->vid)
			v->pvid = 0;
	} else {
		__clear_bit(vlan->vid, v->member);
		__clear_bit(vlan->vid, v->untagged);
		if (v->pvid == vlan->vid)
			v->pvid = 0;
	}

	/* the bridge stays in charge: best effort */
	dpns_br_vlan_sync(br, port);
	return NOTIFY_OK;
}

/*
 * The ports offloaded to @bridge that the NPU forwards multicast to; @other is
 * set when the bridge has ports outside the NPU, or ports that get multicast
 * as unicast. RTNL.
 */
static u32 dpns_mdb_bridge_ports(struct dpns_br *br, struct net_device *bridge,
				 bool *other)
{
	struct net_device *lower;
	struct list_head *iter;
	u32 ports = 0;
	int p;

	*other = false;
	netdev_for_each_lower_dev(bridge, lower, iter) {
		p = dpns_port_id(lower);
		if (p >= 0 && br->priv->ports[p].dev == lower &&
		    br->offloaded & BIT(p) &&
		    !br_port_flag_is_set(lower, BR_MULTICAST_TO_UNICAST))
			ports |= BIT(p);
		else
			*other = true;
	}

	return ports;
}

/* the ports the NPU forwards the groups @m of its bridge to, RTNL */
static u32 dpns_mdb_ports(struct dpns_br *br, const struct dpns_mdb *m)
{
	u32 bridge_ports, ports = 0;
	bool host;
	int p;

	if (!br_multicast_enabled(m->bridge))
		return 0;

	bridge_ports = dpns_mdb_bridge_ports(br, m->bridge, &host);
	if (br_multicast_router(m->bridge))
		host = true;
	for (p = 0; p < DPNS_PHYS_PORTS; p++) {
		if (!(bridge_ports & BIT(p)))
			continue;
		if (m->ports[p])
			ports |= BIT(p);
		if (m->host[p])
			host = true;
	}
	ports |= br->mrouter & bridge_ports;
	if (host)
		ports |= BIT(DPNS_HOST_PORT);

	return ports;
}

/* the NPU entry of @addr on VLAN @vid, from the groups of all bridges, RTNL */
static int dpns_mdb_sync(struct dpns_br *br, const u8 *addr, u16 vid)
{
	struct dpns_mdb *m;
	u32 ports = 0;
	int err;

	list_for_each_entry(m, &br->mdbs, node)
		if (m->vid == vid && ether_addr_equal(m->addr, addr))
			ports |= dpns_mdb_ports(br, m);
	/* without an entry, the host gets the packets just the same */
	if (ports == BIT(DPNS_HOST_PORT))
		ports = 0;

	err = dpns_mac_mdb_set(br->priv, addr, vid, ports);
	if (err)
		dev_dbg(br->priv->dev, "MDB entry %pM vid %u not offloaded: %d\n",
			addr, vid, err);

	return err;
}

/* the groups of @bridge, or of all bridges, after a change of it, RTNL */
static void dpns_mdb_sync_bridge(struct dpns_br *br,
				 const struct net_device *bridge)
{
	struct dpns_mdb *m;

	list_for_each_entry(m, &br->mdbs, node)
		if (!bridge || m->bridge == bridge)
			dpns_mdb_sync(br, m->addr, m->vid);
}

static bool dpns_mdb_unused(const struct dpns_mdb *m)
{
	return !memchr_inv(m->ports, 0, sizeof(m->ports)) &&
	       !memchr_inv(m->host, 0, sizeof(m->host));
}

/* a multicast group of a port or of the host, under RTNL */
static int dpns_br_port_mdb(struct dpns_br *br, unsigned long event,
			    struct switchdev_notifier_port_obj_info *info)
{
	struct net_device *dev = switchdev_notifier_info_to_dev(&info->info);
	const struct switchdev_obj_port_mdb *mdb;
	struct net_device *bridge;
	struct dpns_mdb *m;
	unsigned int *refs;
	int port, err;

	port = dpns_port_id(dev);
	if (port < 0 || br->priv->ports[port].dev != dev)
		return NOTIFY_DONE;
	bridge = netdev_master_upper_dev_get(dev);
	if (!bridge || !netif_is_bridge_master(bridge))
		return NOTIFY_DONE;

	mdb = SWITCHDEV_OBJ_PORT_MDB(info->obj);
	info->handled = true;
	list_for_each_entry(m, &br->mdbs, node)
		if (m->bridge == bridge && m->vid == mdb->vid &&
		    ether_addr_equal(m->addr, mdb->addr))
			goto found;
	if (event != SWITCHDEV_PORT_OBJ_ADD)
		return NOTIFY_OK;
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return notifier_from_errno(-ENOMEM);
	m->bridge = bridge;
	ether_addr_copy(m->addr, mdb->addr);
	m->vid = mdb->vid;
	list_add(&m->node, &br->mdbs);

found:
	refs = info->obj->id == SWITCHDEV_OBJ_ID_HOST_MDB ? &m->host[port] :
							     &m->ports[port];
	if (event == SWITCHDEV_PORT_OBJ_ADD)
		(*refs)++;
	else if (*refs)
		(*refs)--;

	err = dpns_mdb_sync(br, m->addr, m->vid);
	if (dpns_mdb_unused(m)) {
		list_del(&m->node);
		kfree(m);
	}

	/* the bridge marks the group of the port offloaded, or failed */
	if (event == SWITCHDEV_PORT_OBJ_ADD &&
	    info->obj->id == SWITCHDEV_OBJ_ID_PORT_MDB)
		return notifier_from_errno(err);
	return NOTIFY_OK;
}

/* the multicast state of @dev changed: a port of ours, or a bridge; RTNL */
static void dpns_mdb_changed(struct dpns_br *br, struct net_device *dev)
{
	if (netif_is_bridge_master(dev)) {
		dpns_mdb_sync_bridge(br, dev);
		return;
	}
	dev = netdev_master_upper_dev_get(dev);
	if (dev && netif_is_bridge_master(dev))
		dpns_mdb_sync_bridge(br, dev);
}

/* a device outside the NPU joined or left @bridge, RTNL */
void dpns_br_upper_event(struct dpns_priv *priv, struct net_device *bridge)
{
	if (priv->br && netif_is_bridge_master(bridge))
		dpns_mdb_sync_bridge(priv->br, bridge);
}

/* port attributes and objects, under RTNL */
static int dpns_br_blocking_event(struct notifier_block *nb,
				  unsigned long event, void *ptr)
{
	struct dpns_br *br = container_of(nb, struct dpns_br, blocking_nb);
	struct net_device *dev = switchdev_notifier_info_to_dev(ptr);
	struct switchdev_notifier_port_attr_info *info = ptr;
	const struct switchdev_attr *attr;
	int port;

	if (event == SWITCHDEV_PORT_OBJ_ADD || event == SWITCHDEV_PORT_OBJ_DEL) {
		struct switchdev_notifier_port_obj_info *obj = ptr;

		if (obj->obj->id == SWITCHDEV_OBJ_ID_PORT_MDB ||
		    obj->obj->id == SWITCHDEV_OBJ_ID_HOST_MDB)
			return dpns_br_port_mdb(br, event, obj);
		return dpns_br_port_vlan(br, event, ptr);
	}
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
		if (attr->u.brport_flags.mask & BR_MULTICAST_TO_UNICAST)
			dpns_mdb_changed(br, dev);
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
	case SWITCHDEV_ATTR_ID_PORT_MROUTER:
		port = dpns_port_id(dev);
		if (port < 0 || br->priv->ports[port].dev != dev)
			return NOTIFY_DONE;
		info->handled = true;
		if (attr->u.mrouter)
			br->mrouter |= BIT(port);
		else
			br->mrouter &= ~BIT(port);
		dpns_mdb_changed(br, dev);
		return NOTIFY_OK;
	case SWITCHDEV_ATTR_ID_BRIDGE_MROUTER:
	case SWITCHDEV_ATTR_ID_BRIDGE_MC_DISABLED:
		/* read from the bridge, which has applied it by now */
		if (netif_is_bridge_master(dev))
			dpns_mdb_changed(br, dev);
		return NOTIFY_DONE;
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
	/* the hit bit clears when read: once per entry for all its VLANs */
	bitmap_zero(br->age_read, DPNS_MAC_ENTRIES);
	list_for_each_entry_safe(fdb, tmp, &br->fdbs, node) {
		if (!fdb->learned || (fdb->mac <= 0 && !fdb->returned))
			continue;
		dev = priv->ports[fdb->port].dev;
		bridge = dev ? netdev_master_upper_dev_get(dev) : NULL;
		if (!bridge || !netif_is_bridge_master(bridge))
			continue;

		ageing = clock_t_to_jiffies(br_get_ageing_time(bridge));
		period = min(period, ageing / 2);
		if (fdb->returned) {
			if (time_after_eq(jiffies, fdb->last_used + ageing))
				dpns_fdb_free(br, fdb);
			continue;
		}
		if (!__test_and_set_bit(fdb->mac, br->age_read))
			__assign_bit(fdb->mac, br->age_hit,
				     dpns_mac_hit(priv, fdb->mac));
		if (test_bit(fdb->mac, br->age_hit)) {
			fdb->last_used = jiffies;
			continue;
		}
		if (time_before(jiffies, fdb->last_used + ageing))
			continue;

		/* the bridge does not tell us back */
		dpns_br_notify(SWITCHDEV_FDB_DEL_TO_BRIDGE, dev, fdb->addr,
			       fdb->vid, false);
		dpns_fdb_free(br, fdb);
	}
	mutex_unlock(&br->lock);
	rtnl_unlock();

	queue_delayed_work(br->wq, &br->age_work, max_t(unsigned long, period, HZ));
}

/* VLAN filtering of a bridge changed: VLANs and isolation of all ports */
static void dpns_br_isolation_work(struct work_struct *work)
{
	struct dpns_br *br = container_of(work, struct dpns_br, isolation_work);
	unsigned int p;

	rtnl_lock();
	for (p = 0; p < DPNS_PHYS_PORTS; p++)
		dpns_br_vlan_sync(br, p);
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
	if (br_port_get_stp_state(dev) == BR_STATE_FORWARDING)
		br->forwarding |= BIT(port);
	/* the VLANs and groups replayed while offloading */
	dpns_br_vlan_sync(br, port);
	dpns_mdb_changed(br, dev);
}

static void dpns_br_leave(struct dpns_br *br, struct net_device *dev,
			  unsigned int port)
{
	if (!(br->offloaded & BIT(port)))
		return;

	switchdev_bridge_port_unoffload(dev, br->priv, &br->nb, &br->blocking_nb);
	br->offloaded &= ~BIT(port);
	br->isolated &= ~BIT(port);
	br->forwarding &= ~BIT(port);
	br->mrouter &= ~BIT(port);
	dpns_br_vlan_sync(br, port);
	dpns_mdb_changed(br, dev);
	memset(&br->vlans[port], 0, sizeof(br->vlans[port]));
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
		/* the bridge the port left */
		if (!info->linking && netif_is_bridge_master(info->upper_dev))
			dpns_mdb_sync_bridge(br, info->upper_dev);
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
	INIT_LIST_HEAD(&br->mdbs);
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
	struct dpns_mdb *m, *next;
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
		dpns_fdb_return(br, fdb);
		dpns_fdb_free(br, fdb);
	}
	mutex_unlock(&br->lock);
	for (p = 0; p < DPNS_PHYS_PORTS; p++) {
		dev = priv->ports[p].dev;
		if (dev)
			dpns_br_leave(br, dev, p);
		dpns_se_port_l2_allow(priv, p, 0);
	}
	/* groups of ports that left were removed while leaving */
	list_for_each_entry_safe(m, next, &br->mdbs, node) {
		dpns_mac_mdb_set(priv, m->addr, m->vid, 0);
		list_del(&m->node);
		kfree(m);
	}
	rtnl_unlock();

	/* runs what leaving queued */
	destroy_workqueue(br->wq);
	priv->br = NULL;
}
