/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_PORT_H__
#define __PPE_PORT_H__

#include <linux/if_vlan.h>
#include <linux/netdevice.h>
#include <linux/phylink.h>
#include <net/devlink.h>

#include "ppe_edma.h"
#include "ppe_l2.h"
#include "ppe_queue.h"

struct phylink_pcs;
struct ethtool_ops;
struct netdev_stat_ops;
struct reset_control;

/* The longest frame the MACs take, checksum included */
#define PPE_MAX_FRAME		12288

enum ppe_mib_id {
	PPE_MIB_RX_BROADCAST,
	PPE_MIB_RX_PAUSE,
	PPE_MIB_RX_MULTICAST,
	PPE_MIB_RX_FCS,
	PPE_MIB_RX_ALIGN,
	PPE_MIB_RX_RUNT,
	PPE_MIB_RX_FRAGMENT,
	PPE_MIB_RX_JUMBO_FCS,
	PPE_MIB_RX_JUMBO_ALIGN,
	PPE_MIB_RX_64,
	PPE_MIB_RX_127,
	PPE_MIB_RX_255,
	PPE_MIB_RX_511,
	PPE_MIB_RX_1023,
	PPE_MIB_RX_1518,
	PPE_MIB_RX_MAX,
	PPE_MIB_RX_TOO_LONG,
	PPE_MIB_RX_BYTES,
	PPE_MIB_RX_BAD_BYTES,
	PPE_MIB_RX_UNICAST,
	PPE_MIB_TX_BROADCAST,
	PPE_MIB_TX_PAUSE,
	PPE_MIB_TX_MULTICAST,
	PPE_MIB_TX_UNDERRUN,
	PPE_MIB_TX_64,
	PPE_MIB_TX_127,
	PPE_MIB_TX_255,
	PPE_MIB_TX_511,
	PPE_MIB_TX_1023,
	PPE_MIB_TX_1518,
	PPE_MIB_TX_MAX,
	PPE_MIB_TX_BYTES,
	PPE_MIB_TX_COLLISIONS,
	PPE_MIB_TX_ABORT_COLLISION,
	PPE_MIB_TX_MULTI_COLLISION,
	PPE_MIB_TX_SINGLE_COLLISION,
	PPE_MIB_TX_EXCESSIVE_DEFER,
	PPE_MIB_TX_DEFER,
	PPE_MIB_TX_LATE_COLLISION,
	PPE_MIB_TX_UNICAST,
	PPE_MIB_TX_LPI_USEC,
	PPE_MIB_TX_LPI_COUNT,
	PPE_MIB_RX_LPI_USEC,
	PPE_MIB_RX_LPI_COUNT,
	PPE_MIB_MAC_COUNT,
	/* counted by the switch: before a frame is taken in, and at the exit */
	PPE_MIB_RX_DROP = PPE_MIB_MAC_COUNT,
	PPE_MIB_TX_DROP,
	PPE_MIB_TX_QUEUE_DROP,
	PPE_MIB_COUNT
};

/**
 * struct ppe_mib - a port's counters, continued where the hardware's wrap
 * @lock: covers all of it
 * @total: sums since the port exists
 * @last: what the hardware showed when it was read last
 * @xgmac: the MAC that @last is from
 * @hold: the MAC is being reset. Its counters give no difference.
 */
struct ppe_mib {
	spinlock_t lock;
	u64 total[PPE_MIB_COUNT];
	u64 last[PPE_MIB_COUNT];
	bool xgmac;
	bool hold;
};

/*
 * What the switch does for a port's bridge: it forwards, but no frames with an
 * S-tag, or none to groups that nobody has joined.
 */
#define PPE_BRIDGED		BIT(0)
#define PPE_BRIDGED_NO_STAG	BIT(1)
#define PPE_BRIDGED_NO_GROUP	BIT(2)
#define PPE_BRIDGED_WAITS	BIT(3)	/* the bond does not receive by it */

/**
 * struct ppe_port - a physical port
 * @ppe: the packet engine
 * @dev: its device
 * @dl: the port as devlink sees it
 * @txq: its transmit rings
 * @num_txq: their number. The device's queues take turns at them.
 * @id: number of the port
 * @bridged: PPE_BRIDGED_*
 * @pvid: VLAN of its frames without a tag in a bridge that filters, or 0
 * @xgmac: the MAC in use is the one for up to 10 Gbit/s
 * @channel: channel of the PCS
 * @speed: of the link, 0 without one
 * @tx_stats: by queue of the device
 * @rx_stats: by receive ring
 * @phylink: link management
 * @phylink_config: what the MACs can do
 * @pcs: what is behind the MACs
 * @rst: resets of the MACs
 * @queues: in the switch
 * @l2: its part in a bridge
 * @full: it has learned as many addresses as it may
 * @in: ppe-in0, if its frames pass there before the stack gets them
 * @qd: qdiscs that the switch may do
 * @mib: counters of the MACs
 * @trust_dscp: rank of the DSCP for a frame's priority, 0 if it does not count
 * @trust_pcp: the same for the priority of the VLAN tag
 */
struct ppe_port {
	struct ppe *ppe;
	struct net_device *dev;
	struct devlink_port dl;
	struct ppe_txq *txq[2];
	u8 num_txq;
	u8 id;
	u8 bridged;
	u16 pvid;
	bool xgmac;
	u8 channel;
	int speed;
	struct ppe_tx_stats tx_stats[PPE_QUEUES];
	struct ppe_rx_stats rx_stats[PPE_RX_RINGS];
	struct phylink *phylink;
	struct phylink_config phylink_config;
	struct phylink_pcs *pcs;
	struct reset_control *rst;
	struct ppe_port_queues queues;
	struct ppe_port_l2 l2;
	bool full;
	struct net_device __rcu *in;
	struct ppe_qd *qd;
	struct ppe_mib mib;
	u8 trust_dscp;
	u8 trust_pcp;
};

#ifdef CONFIG_DCB
void ppe_dcb_init(struct ppe_port *port);
bool ppe_dcb_usual(struct ppe *ppe);
#else
static inline void ppe_dcb_init(struct ppe_port *port)
{
}

static inline bool ppe_dcb_usual(struct ppe *ppe)
{
	return true;
}
#endif

int ppe_devlink_port_add(struct ppe_port *port);
void ppe_devlink_port_del(struct ppe_port *port);

int ppe_ports_init(struct ppe *ppe);
void ppe_ports_exit(struct ppe *ppe);
void ppe_ports_close(struct ppe *ppe);
int ppe_ports_wait(struct ppe *ppe);
void ppe_port_steer(struct ppe_port *port);

/* The first port from a number on, NULL if there is none */
static inline struct ppe_port *ppe_port_next(const struct ppe *ppe,
					     unsigned int id)
{
	for (; id < PPE_PORTS; id++)
		if (ppe->ports[id])
			return netdev_priv(ppe->ports[id]);

	return NULL;
}

#define for_each_ppe_port(_ppe, _port)					\
	for (_port = ppe_port_next(_ppe, 1); _port;			\
	     _port = ppe_port_next(_ppe, (_port)->id + 1))

/* The longest frame of a port with this MTU. Two tags do not count. */
static inline unsigned int ppe_port_frame(int mtu)
{
	return mtu + ETH_HLEN + 2 * VLAN_HLEN;
}

/* ppe_l2.c */

bool ppe_port_check(const struct net_device *dev);
unsigned int ppe_port_learned(const struct ppe_port *port);
void ppe_port_learned_check(struct ppe_port *port);

/* ppe_trap.c */

/* Reasons to drop a frame that count by port */
#define PPE_PORT_TRAPS		12

void ppe_trap_names(u8 **data);
void ppe_trap_counts(const struct ppe_port *port, u64 *data);
int ppe_trap_enter(struct devlink *devlink, const struct devlink_trap *trap,
		   void *ctx);
void ppe_trap_leave(struct devlink *devlink, const struct devlink_trap *trap,
		    void *ctx);
int ppe_trap_set_action(struct devlink *devlink, const struct devlink_trap *trap,
			enum devlink_trap_action action,
			struct netlink_ext_ack *extack);
int ppe_trap_drops(struct devlink *devlink, const struct devlink_trap *trap,
		   u64 *drops);
int ppe_traps_register(struct ppe *ppe, struct devlink *devlink);
void ppe_traps_unregister(struct devlink *devlink);

/* ppe_ethtool.c */

extern const struct ethtool_ops ppe_ethtool_ops;
extern const struct netdev_stat_ops ppe_stat_ops;

void ppe_mib_fold(struct ppe_port *port);
void ppe_mib_rx(struct ppe_port *port, u64 *frames, u64 *bytes);
void ppe_mib_start(struct ppe *ppe);
void ppe_mib_stop(struct ppe *ppe);
void ppe_port_stats64(struct net_device *dev, struct rtnl_link_stats64 *s);

#endif
