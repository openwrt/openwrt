// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Statistics and what ethtool can see and set. The receive rings, their table
 * and the size of all rings are the same for every port.
 */

#include <linux/ethtool.h>
#include <linux/if_vlan.h>
#include <net/netdev_queues.h>

#include "ppe_port.h"
#include "ppe_tc.h"

/*
 * Often enough for a 32-bit counter of the smallest frames at 10 Gbit/s, which
 * wraps after 288 seconds
 */
#define PPE_MIB_INTERVAL	(30 * HZ)

/*
 * A counter in each MAC: its offset and how many words it has. The faster MAC
 * has no collisions and puts all frames from 1024 bytes on into one count.
 */
static const struct {
	const char name[ETH_GSTRING_LEN];
	u16 gmac;
	u8 gmac_words;
	u16 xgmac;
	u8 xgmac_words;
} ppe_mib[PPE_MIB_MAC_COUNT] = {
	[PPE_MIB_RX_BROADCAST] = { "rx_broadcast", 0x40, 1, 0x918, 2 },
	[PPE_MIB_RX_PAUSE] = { "rx_pause", 0x44, 1, 0x988, 2 },
	[PPE_MIB_RX_MULTICAST] = { "rx_multicast", 0x48, 1, 0x920, 2 },
	[PPE_MIB_RX_FCS] = { "rx_fcs_error", 0x4c, 1, 0x928, 2 },
	[PPE_MIB_RX_ALIGN] = { "rx_align_error", 0x50, 1, 0, 0 },
	[PPE_MIB_RX_RUNT] = { "rx_runt", 0x54, 1, 0x938, 1 },
	[PPE_MIB_RX_FRAGMENT] = { "rx_fragment", 0x58, 1, 0x930, 1 },
	[PPE_MIB_RX_JUMBO_FCS] = { "rx_jumbo_fcs_error", 0x5c, 1, 0x934, 1 },
	[PPE_MIB_RX_JUMBO_ALIGN] = { "rx_jumbo_align_error", 0x60, 1, 0, 0 },
	[PPE_MIB_RX_64] = { "rx_64byte", 0x64, 1, 0x940, 2 },
	[PPE_MIB_RX_127] = { "rx_65_127byte", 0x68, 1, 0x948, 2 },
	[PPE_MIB_RX_255] = { "rx_128_255byte", 0x6c, 1, 0x950, 2 },
	[PPE_MIB_RX_511] = { "rx_256_511byte", 0x70, 1, 0x958, 2 },
	[PPE_MIB_RX_1023] = { "rx_512_1023byte", 0x74, 1, 0x960, 2 },
	[PPE_MIB_RX_1518] = { "rx_1024_1518byte", 0x78, 1, 0x968, 2 },
	[PPE_MIB_RX_MAX] = { "rx_1519_maxbyte", 0x7c, 1, 0, 0 },
	[PPE_MIB_RX_TOO_LONG] = { "rx_too_long", 0x80, 1, 0x93c, 1 },
	[PPE_MIB_RX_BYTES] = { "rx_good_bytes", 0x84, 2, 0x910, 2 },
	[PPE_MIB_RX_BAD_BYTES] = { "rx_bad_bytes", 0x8c, 2, 0, 0 },
	[PPE_MIB_RX_UNICAST] = { "rx_unicast", 0x94, 1, 0x970, 2 },
	[PPE_MIB_TX_BROADCAST] = { "tx_broadcast", 0xa0, 1, 0x874, 2 },
	[PPE_MIB_TX_PAUSE] = { "tx_pause", 0xa4, 1, 0x894, 2 },
	[PPE_MIB_TX_MULTICAST] = { "tx_multicast", 0xa8, 1, 0x86c, 2 },
	[PPE_MIB_TX_UNDERRUN] = { "tx_underrun", 0xac, 1, 0x87c, 2 },
	[PPE_MIB_TX_64] = { "tx_64byte", 0xb0, 1, 0x834, 2 },
	[PPE_MIB_TX_127] = { "tx_65_127byte", 0xb4, 1, 0x83c, 2 },
	[PPE_MIB_TX_255] = { "tx_128_255byte", 0xb8, 1, 0x844, 2 },
	[PPE_MIB_TX_511] = { "tx_256_511byte", 0xbc, 1, 0x84c, 2 },
	[PPE_MIB_TX_1023] = { "tx_512_1023byte", 0xc0, 1, 0x854, 2 },
	[PPE_MIB_TX_1518] = { "tx_1024_1518byte", 0xc4, 1, 0x85c, 2 },
	[PPE_MIB_TX_MAX] = { "tx_1519_maxbyte", 0xc8, 1, 0, 0 },
	[PPE_MIB_TX_BYTES] = { "tx_bytes", 0xcc, 2, 0x814, 2 },
	[PPE_MIB_TX_COLLISIONS] = { "tx_collisions", 0xd4, 1, 0, 0 },
	[PPE_MIB_TX_ABORT_COLLISION] = { "tx_abort_collision", 0xd8, 1, 0, 0 },
	[PPE_MIB_TX_MULTI_COLLISION] = { "tx_multi_collision", 0xdc, 1, 0, 0 },
	[PPE_MIB_TX_SINGLE_COLLISION] = { "tx_single_collision", 0xe0, 1, 0, 0 },
	[PPE_MIB_TX_EXCESSIVE_DEFER] = { "tx_excessive_defer", 0xe4, 1, 0, 0 },
	[PPE_MIB_TX_DEFER] = { "tx_defer", 0xe8, 1, 0, 0 },
	[PPE_MIB_TX_LATE_COLLISION] = { "tx_late_collision", 0xec, 1, 0, 0 },
	[PPE_MIB_TX_UNICAST] = { "tx_unicast", 0xf0, 1, 0x864, 2 },
	[PPE_MIB_TX_LPI_USEC] = { "tx_lpi_usec", 0, 0, 0x8a4, 1 },
	[PPE_MIB_TX_LPI_COUNT] = { "tx_lpi_count", 0, 0, 0x8a8, 1 },
	[PPE_MIB_RX_LPI_USEC] = { "rx_lpi_usec", 0, 0, 0x9a4, 1 },
	[PPE_MIB_RX_LPI_COUNT] = { "rx_lpi_count", 0, 0, 0x9a8, 1 },
};

static const char ppe_mib_switch_names[][ETH_GSTRING_LEN] = {
	"rx_switch_drop",
	"tx_switch_drop",
	"tx_queue_drop",
};

/* Counts of the DMA engine. The first ones are of the port's own rings. */
static const char ppe_ring_names[][ETH_GSTRING_LEN] = {
	"tx_ring_error",
	"tx_ring_resync",
	"host_rx_no_buffer",
	"host_rx_no_skb",
	"host_rx_no_port",
	"host_rx_incomplete",
	"host_rx_lost_buffer",
	"host_rx_bad_buffer",
	"host_rx_no_flow",
	"wifi_rx_flooded",
	"wifi_rx_returned",
	"wifi_rx_ecn_marked",
	"wifi_rx_aqm_dropped",
};

static u64 ppe_mib_read(const struct ppe_port *port, unsigned int i,
			unsigned int *words)
{
	struct ppe *ppe = port->ppe;
	u32 reg, lo, hi;

	if (port->xgmac) {
		*words = ppe_mib[i].xgmac_words;
		reg = PPE_XGMAC_MIB(port->id, ppe_mib[i].xgmac);
	} else {
		*words = ppe_mib[i].gmac_words;
		reg = PPE_GMAC_MIB(port->id, ppe_mib[i].gmac);
	}
	if (!*words)
		return 0;

	if (*words == 1)
		return ppe_rd(ppe, reg);

	/* The lower word may carry into the upper one in between. */
	do {
		hi = ppe_rd(ppe, reg + 4);
		lo = ppe_rd(ppe, reg);
	} while (ppe_rd(ppe, reg + 4) != hi);

	return (u64)hi << 32 | lo;
}

/**
 * ppe_mib_fold() - add what was counted since the last time
 * @port: the port, with its counters locked
 *
 * A difference means something only between two readings of one MAC that ran
 * in between. After a change of the MAC or a reset the reading is where the
 * next difference starts.
 */
void ppe_mib_fold(struct ppe_port *port)
{
	bool rebase = port->mib.hold || port->mib.xgmac != port->xgmac;
	struct ppe *ppe = port->ppe;
	struct ppe_mib *m = &port->mib;
	u32 w[PPE_TBL_MAX_WORDS];
	unsigned int i, words;
	u64 now;

	lockdep_assert_held(&m->lock);

	for (i = 0; i < PPE_MIB_MAC_COUNT; i++) {
		now = ppe_mib_read(port, i, &words);
		if (!words)
			continue;
		if (!rebase)
			m->total[i] += words == 1 ? (u32)(now - m->last[i]) :
						    now - m->last[i];
		m->last[i] = now;
	}
	m->xgmac = port->xgmac;

	for (; i < PPE_MIB_COUNT; i++) {
		if (i == PPE_MIB_TX_QUEUE_DROP) {
			w[0] = ppe_port_queues_drops(ppe, &port->queues);
		} else {
			ppe_tbl_read(ppe, i == PPE_MIB_RX_DROP ?
					  PPE_TBL_PRX_DROP_CNT :
					  PPE_TBL_PORT_TX_DROP_CNT,
				     port->id, w);
		}
		m->total[i] += (u32)(w[0] - m->last[i]);
		m->last[i] = w[0];
	}
}

static void ppe_mib_work(struct work_struct *work)
{
	struct ppe *ppe = container_of(to_delayed_work(work), struct ppe,
				       mib_work);
	unsigned int i;

	for (i = 1; i < PPE_PORTS; i++) {
		struct ppe_port *port;

		if (!ppe->ports[i])
			continue;
		port = netdev_priv(ppe->ports[i]);
		ppe_port_learned_check(port);
		guard(spinlock_bh)(&port->mib.lock);
		ppe_mib_fold(port);
	}
	ppe_rule_fold(ppe);
	ppe_trap_fold(ppe);

	schedule_delayed_work(&ppe->mib_work, PPE_MIB_INTERVAL);
}

/* While the ports exist */
void ppe_mib_start(struct ppe *ppe)
{
	INIT_DELAYED_WORK(&ppe->mib_work, ppe_mib_work);
	schedule_delayed_work(&ppe->mib_work, PPE_MIB_INTERVAL);
}

void ppe_mib_stop(struct ppe *ppe)
{
	cancel_delayed_work_sync(&ppe->mib_work);
}

/* Counters as of now. The caller holds the lock while it uses them. */
static const u64 *ppe_mib_now(struct ppe_port *port)
{
	ppe_mib_fold(port);

	return port->mib.total;
}

static u64 ppe_mib_rx_frames(const u64 *m)
{
	return m[PPE_MIB_RX_UNICAST] + m[PPE_MIB_RX_MULTICAST] +
	       m[PPE_MIB_RX_BROADCAST];
}

/* Good frames that a port has received, and their bytes */
void ppe_mib_rx(struct ppe_port *port, u64 *frames, u64 *bytes)
{
	const u64 *m;

	guard(spinlock_bh)(&port->mib.lock);
	m = ppe_mib_now(port);
	*frames = ppe_mib_rx_frames(m);
	*bytes = m[PPE_MIB_RX_BYTES];
}

void ppe_port_stats64(struct net_device *dev, struct rtnl_link_stats64 *s)
{
	struct ppe_port *port = netdev_priv(dev);
	const u64 *m;

	/* Frames the driver itself had to drop */
	netdev_stats_to_stats64(s, &dev->stats);

	guard(spinlock_bh)(&port->mib.lock);
	m = ppe_mib_now(port);

	s->rx_packets = ppe_mib_rx_frames(m);
	s->tx_packets = m[PPE_MIB_TX_UNICAST] + m[PPE_MIB_TX_MULTICAST] +
			m[PPE_MIB_TX_BROADCAST];
	/* The MAC counts the checksum at the end of each frame, too. */
	s->rx_bytes = m[PPE_MIB_RX_BYTES] - s->rx_packets * ETH_FCS_LEN;
	s->tx_bytes = m[PPE_MIB_TX_BYTES] - s->tx_packets * ETH_FCS_LEN;
	s->multicast = m[PPE_MIB_RX_MULTICAST];

	s->rx_crc_errors = m[PPE_MIB_RX_FCS] + m[PPE_MIB_RX_JUMBO_FCS];
	s->rx_frame_errors = m[PPE_MIB_RX_ALIGN] + m[PPE_MIB_RX_JUMBO_ALIGN];
	s->rx_length_errors = m[PPE_MIB_RX_RUNT] + m[PPE_MIB_RX_FRAGMENT] +
			      m[PPE_MIB_RX_TOO_LONG];
	s->rx_errors = s->rx_crc_errors + s->rx_frame_errors +
		       s->rx_length_errors;

	s->tx_fifo_errors = m[PPE_MIB_TX_UNDERRUN];
	s->tx_aborted_errors = m[PPE_MIB_TX_ABORT_COLLISION];
	s->tx_window_errors = m[PPE_MIB_TX_LATE_COLLISION];
	s->tx_errors = s->tx_fifo_errors + s->tx_aborted_errors +
		       s->tx_window_errors;
	s->collisions = m[PPE_MIB_TX_COLLISIONS];

	s->rx_dropped += m[PPE_MIB_RX_DROP];
	s->tx_dropped += m[PPE_MIB_TX_DROP] + m[PPE_MIB_TX_QUEUE_DROP];
}

/* What neither MAC counts is left alone, which reports it as unknown. */
static void ppe_get_eth_mac_stats(struct net_device *dev,
				  struct ethtool_eth_mac_stats *s)
{
	struct ppe_port *port = netdev_priv(dev);
	const u64 *m;

	guard(spinlock_bh)(&port->mib.lock);
	m = ppe_mib_now(port);

	s->FramesTransmittedOK = m[PPE_MIB_TX_UNICAST] +
				 m[PPE_MIB_TX_MULTICAST] +
				 m[PPE_MIB_TX_BROADCAST];
	s->FramesReceivedOK = m[PPE_MIB_RX_UNICAST] +
			      m[PPE_MIB_RX_MULTICAST] +
			      m[PPE_MIB_RX_BROADCAST];
	s->OctetsTransmittedOK = m[PPE_MIB_TX_BYTES];
	s->OctetsReceivedOK = m[PPE_MIB_RX_BYTES];
	s->MulticastFramesXmittedOK = m[PPE_MIB_TX_MULTICAST];
	s->BroadcastFramesXmittedOK = m[PPE_MIB_TX_BROADCAST];
	s->MulticastFramesReceivedOK = m[PPE_MIB_RX_MULTICAST];
	s->BroadcastFramesReceivedOK = m[PPE_MIB_RX_BROADCAST];
	s->FrameCheckSequenceErrors = m[PPE_MIB_RX_FCS];
	s->FrameTooLongErrors = m[PPE_MIB_RX_TOO_LONG];
	s->FramesLostDueToIntMACXmitError = m[PPE_MIB_TX_UNDERRUN];
	if (port->xgmac)
		return;

	s->AlignmentErrors = m[PPE_MIB_RX_ALIGN];
	s->SingleCollisionFrames = m[PPE_MIB_TX_SINGLE_COLLISION];
	s->MultipleCollisionFrames = m[PPE_MIB_TX_MULTI_COLLISION];
	s->LateCollisions = m[PPE_MIB_TX_LATE_COLLISION];
	s->FramesAbortedDueToXSColls = m[PPE_MIB_TX_ABORT_COLLISION];
	s->FramesWithDeferredXmissions = m[PPE_MIB_TX_DEFER];
	s->FramesWithExcessiveDeferral = m[PPE_MIB_TX_EXCESSIVE_DEFER];
}

static void ppe_get_eth_ctrl_stats(struct net_device *dev,
				   struct ethtool_eth_ctrl_stats *s)
{
	struct ppe_port *port = netdev_priv(dev);
	const u64 *m;

	guard(spinlock_bh)(&port->mib.lock);
	m = ppe_mib_now(port);

	s->MACControlFramesTransmitted = m[PPE_MIB_TX_PAUSE];
	s->MACControlFramesReceived = m[PPE_MIB_RX_PAUSE];
}

static void ppe_get_pause_stats(struct net_device *dev,
				struct ethtool_pause_stats *s)
{
	struct ppe_port *port = netdev_priv(dev);
	const u64 *m;

	guard(spinlock_bh)(&port->mib.lock);
	m = ppe_mib_now(port);

	s->tx_pause_frames = m[PPE_MIB_TX_PAUSE];
	s->rx_pause_frames = m[PPE_MIB_RX_PAUSE];
}

static const struct ethtool_rmon_hist_range ppe_rmon_ranges[] = {
	{    0,   64 },
	{   65,  127 },
	{  128,  255 },
	{  256,  511 },
	{  512, 1023 },
	{ 1024, PPE_MAX_FRAME },
	{}
};

static void ppe_get_rmon_stats(struct net_device *dev,
			       struct ethtool_rmon_stats *s,
			       const struct ethtool_rmon_hist_range **ranges)
{
	struct ppe_port *port = netdev_priv(dev);
	const u64 *m;
	unsigned int i;

	*ranges = ppe_rmon_ranges;

	guard(spinlock_bh)(&port->mib.lock);
	m = ppe_mib_now(port);

	s->undersize_pkts = m[PPE_MIB_RX_RUNT];
	s->oversize_pkts = m[PPE_MIB_RX_TOO_LONG];
	s->fragments = m[PPE_MIB_RX_FRAGMENT];
	s->jabbers = m[PPE_MIB_RX_JUMBO_FCS];
	for (i = 0; i < 6; i++) {
		s->hist[i] = m[PPE_MIB_RX_64 + i];
		s->hist_tx[i] = m[PPE_MIB_TX_64 + i];
	}
	s->hist[5] += m[PPE_MIB_RX_MAX];
	s->hist_tx[5] += m[PPE_MIB_TX_MAX];
}

static int ppe_get_sset_count(struct net_device *dev, int set)
{
	if (set != ETH_SS_STATS)
		return -EOPNOTSUPP;

	return PPE_MIB_COUNT + ARRAY_SIZE(ppe_ring_names) + 1 + PPE_PORT_TRAPS;
}

static void ppe_get_strings(struct net_device *dev, u32 set, u8 *data)
{
	unsigned int i;

	if (set != ETH_SS_STATS)
		return;

	for (i = 0; i < PPE_MIB_MAC_COUNT; i++)
		ethtool_puts(&data, ppe_mib[i].name);
	for (i = 0; i < ARRAY_SIZE(ppe_mib_switch_names); i++)
		ethtool_puts(&data, ppe_mib_switch_names[i]);
	for (i = 0; i < ARRAY_SIZE(ppe_ring_names); i++)
		ethtool_puts(&data, ppe_ring_names[i]);
	ethtool_puts(&data, "learned_addresses");
	ppe_trap_names(&data);
}

static void ppe_get_ethtool_stats(struct net_device *dev,
				  struct ethtool_stats *stats, u64 *data)
{
	struct ppe_port *port = netdev_priv(dev);
	struct ppe_edma *e = port->ppe->edma;
	const struct ppe_txq *lanes = e->txq[PPE_LANE_RING];
	unsigned int i;

	scoped_guard(spinlock_bh, &port->mib.lock)
		memcpy(data, ppe_mib_now(port), sizeof(port->mib.total));
	data += PPE_MIB_COUNT;

	memset(data, 0, ARRAY_SIZE(ppe_ring_names) * sizeof(*data));
	for (i = 0; i < port->num_txq; i++) {
		data[0] += READ_ONCE(port->txq[i]->errors);
		data[1] += READ_ONCE(port->txq[i]->resync);
		data[11] += READ_ONCE(port->txq[i]->marked);
		data[12] += READ_ONCE(port->txq[i]->dropped);
	}
	for (i = 0; i < PPE_RX_RINGS; i++) {
		const struct ppe_rxq *q = &e->rxq[i];

		data[2] += READ_ONCE(q->no_buf);
		data[3] += READ_ONCE(q->no_skb);
		data[4] += READ_ONCE(q->no_port);
		data[5] += READ_ONCE(q->no_frame);
		data[6] += READ_ONCE(q->lost_buf);
		data[7] += READ_ONCE(q->bad_buf);
		data[8] += READ_ONCE(q->no_flow);
		data[9] += READ_ONCE(q->flooded);
		data[10] += READ_ONCE(q->back.packets);
	}
	if (lanes) {
		data[11] += READ_ONCE(lanes->marked);
		data[12] += READ_ONCE(lanes->dropped);
	}
	data += ARRAY_SIZE(ppe_ring_names);

	*data++ = ppe_port_learned(port);
	ppe_trap_counts(port, data);
}

/* Statistics by queue, of the frames the host handles */

static void ppe_get_queue_stats_rx(struct net_device *dev, int i,
				   struct netdev_queue_stats_rx *s)
{
	const struct ppe_port *port = netdev_priv(dev);
	const struct ppe_rx_stats *r = &port->rx_stats[i];

	s->packets = READ_ONCE(r->packets);
	s->bytes = READ_ONCE(r->bytes);
	s->csum_unnecessary = READ_ONCE(r->csum_ok);
	s->csum_complete = READ_ONCE(r->csum_sum);
	s->csum_none = READ_ONCE(r->csum_none);
}

static void ppe_get_queue_stats_tx(struct net_device *dev, int i,
				   struct netdev_queue_stats_tx *s)
{
	const struct ppe_port *port = netdev_priv(dev);
	const struct ppe_tx_stats *t = &port->tx_stats[i];

	s->packets = READ_ONCE(t->packets);
	s->bytes = READ_ONCE(t->bytes);
	s->hw_gso_packets = READ_ONCE(t->tso_packets);
	s->hw_gso_bytes = READ_ONCE(t->tso_bytes);
}

/* Queues that are switched off keep what they counted. */
static void ppe_get_base_stats(struct net_device *dev,
			       struct netdev_queue_stats_rx *rx,
			       struct netdev_queue_stats_tx *tx)
{
	struct netdev_queue_stats_rx r;
	struct netdev_queue_stats_tx t;
	unsigned int i;

	rx->packets = 0;
	rx->bytes = 0;
	rx->csum_unnecessary = 0;
	rx->csum_complete = 0;
	rx->csum_none = 0;
	for (i = dev->real_num_rx_queues; i < PPE_RX_RINGS; i++) {
		ppe_get_queue_stats_rx(dev, i, &r);
		rx->packets += r.packets;
		rx->bytes += r.bytes;
		rx->csum_unnecessary += r.csum_unnecessary;
		rx->csum_complete += r.csum_complete;
		rx->csum_none += r.csum_none;
	}

	tx->packets = 0;
	tx->bytes = 0;
	tx->hw_gso_packets = 0;
	tx->hw_gso_bytes = 0;
	for (i = dev->real_num_tx_queues; i < PPE_QUEUES; i++) {
		ppe_get_queue_stats_tx(dev, i, &t);
		tx->packets += t.packets;
		tx->bytes += t.bytes;
		tx->hw_gso_packets += t.hw_gso_packets;
		tx->hw_gso_bytes += t.hw_gso_bytes;
	}
}

const struct netdev_stat_ops ppe_stat_ops = {
	.get_queue_stats_rx	= ppe_get_queue_stats_rx,
	.get_queue_stats_tx	= ppe_get_queue_stats_tx,
	.get_base_stats		= ppe_get_base_stats,
};

/* Rings */

static void ppe_get_ringparam(struct net_device *dev,
			      struct ethtool_ringparam *ring,
			      struct kernel_ethtool_ringparam *kernel_ring,
			      struct netlink_ext_ack *extack)
{
	const struct ppe_port *port = netdev_priv(dev);

	ring->rx_max_pending = PPE_RING_MAX;
	ring->tx_max_pending = PPE_RING_MAX;
	ring->rx_pending = port->ppe->edma->rx_size;
	ring->tx_pending = port->ppe->edma->tx_size;
}

static int ppe_set_ringparam(struct net_device *dev,
			     struct ethtool_ringparam *ring,
			     struct kernel_ethtool_ringparam *kernel_ring,
			     struct netlink_ext_ack *extack)
{
	struct ppe_port *port = netdev_priv(dev);
	struct ppe_edma *e = port->ppe->edma;

	if (!is_power_of_2(ring->rx_pending) ||
	    !is_power_of_2(ring->tx_pending) ||
	    ring->rx_pending < PPE_RING_MIN ||
	    ring->tx_pending < PPE_RING_MIN) {
		NL_SET_ERR_MSG_FMT_MOD(extack,
				       "a ring has a power of two entries, %u or more",
				       PPE_RING_MIN);
		return -EINVAL;
	}
	if (ring->rx_pending == e->rx_size && ring->tx_pending == e->tx_size)
		return 0;

	return ppe_edma_restart(port->ppe, ring->rx_pending, ring->tx_pending);
}

static int ppe_get_coalesce(struct net_device *dev, struct ethtool_coalesce *ec,
			    struct kernel_ethtool_coalesce *kernel_ec,
			    struct netlink_ext_ack *extack)
{
	const struct ppe_port *port = netdev_priv(dev);

	ec->use_adaptive_rx_coalesce = port->ppe->edma->rx_dim;
	ec->rx_coalesce_usecs = port->ppe->edma->rx_coal.usecs;
	ec->rx_max_coalesced_frames = port->ppe->edma->rx_coal.frames;
	ec->tx_coalesce_usecs = port->txq[0]->coal.usecs;
	ec->tx_max_coalesced_frames = port->txq[0]->coal.frames;

	return 0;
}

static int ppe_set_coalesce(struct net_device *dev, struct ethtool_coalesce *ec,
			    struct kernel_ethtool_coalesce *kernel_ec,
			    struct netlink_ext_ack *extack)
{
	struct ppe_coalesce rx = {
		.usecs = ec->rx_coalesce_usecs,
		.frames = ec->rx_max_coalesced_frames,
	};
	struct ppe_coalesce tx = {
		.usecs = ec->tx_coalesce_usecs,
		.frames = ec->tx_max_coalesced_frames,
	};
	struct ppe_port *port = netdev_priv(dev);
	unsigned int i;

	if (!ppe_edma_coalesce_ok(port->ppe, &rx) ||
	    !ppe_edma_coalesce_ok(port->ppe, &tx)) {
		NL_SET_ERR_MSG_MOD(extack,
				   "1 to 65536 frames, more than one only with a time, and a time the timer can count");
		return -EINVAL;
	}

	ppe_edma_coalesce_rx(port->ppe, &rx, ec->use_adaptive_rx_coalesce);
	for (i = 0; i < port->num_txq; i++)
		ppe_edma_coalesce_tx(port->txq[i], &tx);

	return 0;
}

static void ppe_get_channels(struct net_device *dev, struct ethtool_channels *c)
{
	c->max_rx = PPE_RX_RINGS;
	c->max_tx = PPE_QUEUES;
	c->rx_count = dev->real_num_rx_queues;
	c->tx_count = dev->real_num_tx_queues;
}

static void ppe_table_set(struct ppe *ppe, const u8 *table)
{
	memcpy(ppe->edma->table, table, sizeof(ppe->edma->table));
	ppe_host_table_set(ppe, table);
}

/*
 * Receive rings are switched off by a table that does not name them. More queues can
 * fail and fewer cannot, so those to send come first if there will be more.
 */
static int ppe_set_channels(struct net_device *dev, struct ethtool_channels *c)
{
	struct ppe_port *port = netdev_priv(dev);
	unsigned int i, was = dev->real_num_rx_queues;
	unsigned int tx = dev->real_num_tx_queues;
	struct ppe *ppe = port->ppe;
	int ret;

	if (!c->rx_count || !c->tx_count)
		return -EINVAL;
	/* The core knows only the table that was set by this port. */
	for (i = 0; ppe->edma->table_user && i < PPE_RX_TABLE; i++)
		if (ppe->edma->table[i] >= c->rx_count)
			return -EINVAL;

	if (c->tx_count > tx) {
		ret = netif_set_real_num_tx_queues(dev, c->tx_count);
		if (ret)
			return ret;
	}

	if (c->rx_count != was) {
		for (i = 1; i < PPE_PORTS; i++) {
			if (!ppe->ports[i])
				continue;
			ret = netif_set_real_num_rx_queues(ppe->ports[i],
							   c->rx_count);
			if (ret)
				goto err;
		}
		if (!ppe->edma->table_user) {
			u8 table[PPE_RX_TABLE];

			for (i = 0; i < PPE_RX_TABLE; i++)
				table[i] = i % c->rx_count;
			ppe_table_set(ppe, table);
		}
	}

	return netif_set_real_num_tx_queues(dev, c->tx_count);

err:
	while (--i)
		if (ppe->ports[i])
			netif_set_real_num_rx_queues(ppe->ports[i], was);
	netif_set_real_num_tx_queues(dev, tx);

	return ret;
}

static int ppe_get_rxnfc(struct net_device *dev, struct ethtool_rxnfc *nfc,
			 u32 *locs)
{
	return ppe_rule_get_rxnfc(netdev_priv(dev), nfc, locs);
}

static int ppe_set_rxnfc(struct net_device *dev, struct ethtool_rxnfc *nfc)
{
	return ppe_rule_set_rxnfc(netdev_priv(dev), nfc);
}

static u32 ppe_get_rx_ring_count(struct net_device *dev)
{
	return dev->real_num_rx_queues;
}

static u32 ppe_get_rxfh_indir_size(struct net_device *dev)
{
	return PPE_RX_TABLE;
}

/* The switch's hash is its own. It has no name here and its key is not free. */
static int ppe_get_rxfh(struct net_device *dev, struct ethtool_rxfh_param *p)
{
	const struct ppe_port *port = netdev_priv(dev);
	unsigned int i;

	p->hfunc = ETH_RSS_HASH_UNKNOWN;
	for (i = 0; p->indir && i < PPE_RX_TABLE; i++)
		p->indir[i] = port->ppe->edma->table[i];

	return 0;
}

static int ppe_set_rxfh(struct net_device *dev, struct ethtool_rxfh_param *p,
			struct netlink_ext_ack *extack)
{
	struct ppe_port *port = netdev_priv(dev);
	u8 table[PPE_RX_TABLE];
	bool user = false;
	unsigned int i;

	if (p->key || p->hfunc != ETH_RSS_HASH_NO_CHANGE) {
		NL_SET_ERR_MSG_MOD(extack, "only the table can be changed");
		return -EOPNOTSUPP;
	}
	if (!p->indir)
		return 0;

	/* The default one follows the number of queues again. */
	for (i = 0; i < PPE_RX_TABLE; i++) {
		table[i] = p->indir[i];
		user |= table[i] != i % dev->real_num_rx_queues;
	}
	ppe_table_set(port->ppe, table);
	port->ppe->edma->table_user = user;

	return 0;
}

static int ppe_reset(struct net_device *dev, u32 *flags)
{
	struct ppe_port *port = netdev_priv(dev);
	struct ppe_edma *e = port->ppe->edma;
	int ret;

	if (!(*flags & ETH_RESET_DMA))
		return -EOPNOTSUPP;

	ret = ppe_edma_restart(port->ppe, e->rx_size, e->tx_size);
	if (!ret)
		*flags &= ~ETH_RESET_DMA;

	return ret;
}

/* Registers, as pairs of an address and what is there */

static const struct {
	u8 id;
	u8 first;		/* port that has the first entry */
} ppe_port_tables[] = {
	{ PPE_TBL_GMAC_ENABLE, 1 },
	{ PPE_TBL_GMAC_SPEED, 1 },
	{ PPE_TBL_GMAC_CTRL2, 1 },
	{ PPE_TBL_LPI_TIMER, 1 },
	{ PPE_TBL_XGMAC_TX_CONF, 5 },
	{ PPE_TBL_XGMAC_RX_CONF, 5 },
	{ PPE_TBL_XGMAC_FILTER, 5 },
	{ PPE_TBL_XGMAC_TX_FC, 5 },
	{ PPE_TBL_XGMAC_RX_FC, 5 },
	{ PPE_TBL_CST_STATE, 0 },
	{ PPE_TBL_PORT_BRIDGE, 0 },
	{ PPE_TBL_PORT_TRUNK, 0 },
	{ PPE_TBL_PORT_MIRROR, 0 },
	{ PPE_TBL_PORT_QOS, 0 },
	{ PPE_TBL_MC_MTU, 0 },
	{ PPE_TBL_MRU_MTU, 0 },
	{ PPE_TBL_PORT_VLAN_CFG, 0 },
	{ PPE_TBL_PORT_EG_VLAN, 0 },
	{ PPE_TBL_L3_PORT, 0 },
	{ PPE_TBL_PORT_METER, 0 },
	{ PPE_TBL_PORT_SHAPER, 0 },
};

static bool ppe_port_entry(const struct ppe_port *port, unsigned int i,
			   const struct ppe_tbl **t, u32 *entry)
{
	*t = &port->ppe->tbl[ppe_port_tables[i].id];
	*entry = port->id - ppe_port_tables[i].first;

	return port->id >= ppe_port_tables[i].first && *entry < (*t)->count;
}

static int ppe_get_regs_len(struct net_device *dev)
{
	const struct ppe_port *port = netdev_priv(dev);
	const struct ppe_tbl *t;
	unsigned int i, n = 0;
	u32 entry;

	for (i = 0; i < ARRAY_SIZE(ppe_port_tables); i++)
		if (ppe_port_entry(port, i, &t, &entry))
			n += t->words;

	return n * 2 * sizeof(u32);
}

static void ppe_get_regs(struct net_device *dev, struct ethtool_regs *regs,
			 void *data)
{
	const struct ppe_port *port = netdev_priv(dev);
	u32 w[PPE_TBL_MAX_WORDS], *p = data, entry;
	const struct ppe_tbl *t;
	unsigned int i, j;

	regs->version = 1;
	for (i = 0; i < ARRAY_SIZE(ppe_port_tables); i++) {
		if (!ppe_port_entry(port, i, &t, &entry))
			continue;
		ppe_tbl_read(port->ppe, ppe_port_tables[i].id, entry, w);
		for (j = 0; j < t->words; j++) {
			*p++ = t->base + entry * t->stride + j * sizeof(u32);
			*p++ = w[j];
		}
	}
}

/* Link */

static int ppe_nway_reset(struct net_device *dev)
{
	struct ppe_port *port = netdev_priv(dev);

	return phylink_ethtool_nway_reset(port->phylink);
}

static int ppe_get_link_ksettings(struct net_device *dev,
				  struct ethtool_link_ksettings *cmd)
{
	struct ppe_port *port = netdev_priv(dev);

	return phylink_ethtool_ksettings_get(port->phylink, cmd);
}

static int ppe_set_link_ksettings(struct net_device *dev,
				  const struct ethtool_link_ksettings *cmd)
{
	struct ppe_port *port = netdev_priv(dev);

	return phylink_ethtool_ksettings_set(port->phylink, cmd);
}

static void ppe_get_pauseparam(struct net_device *dev,
			       struct ethtool_pauseparam *pause)
{
	struct ppe_port *port = netdev_priv(dev);

	phylink_ethtool_get_pauseparam(port->phylink, pause);
}

static int ppe_set_pauseparam(struct net_device *dev,
			      struct ethtool_pauseparam *pause)
{
	struct ppe_port *port = netdev_priv(dev);

	return phylink_ethtool_set_pauseparam(port->phylink, pause);
}

static int ppe_get_eee(struct net_device *dev, struct ethtool_keee *eee)
{
	struct ppe_port *port = netdev_priv(dev);

	return phylink_ethtool_get_eee(port->phylink, eee);
}

static int ppe_set_eee(struct net_device *dev, struct ethtool_keee *eee)
{
	struct ppe_port *port = netdev_priv(dev);

	return phylink_ethtool_set_eee(port->phylink, eee);
}

static void ppe_get_wol(struct net_device *dev, struct ethtool_wolinfo *wol)
{
	struct ppe_port *port = netdev_priv(dev);

	phylink_ethtool_get_wol(port->phylink, wol);
}

static int ppe_set_wol(struct net_device *dev, struct ethtool_wolinfo *wol)
{
	struct ppe_port *port = netdev_priv(dev);

	return phylink_ethtool_set_wol(port->phylink, wol);
}

const struct ethtool_ops ppe_ethtool_ops = {
	.supported_coalesce_params = ETHTOOL_COALESCE_USECS |
				     ETHTOOL_COALESCE_MAX_FRAMES |
				     ETHTOOL_COALESCE_USE_ADAPTIVE_RX,
	.get_link		= ethtool_op_get_link,
	.get_ts_info		= ethtool_op_get_ts_info,
	.nway_reset		= ppe_nway_reset,
	.get_link_ksettings	= ppe_get_link_ksettings,
	.set_link_ksettings	= ppe_set_link_ksettings,
	.get_pauseparam		= ppe_get_pauseparam,
	.set_pauseparam		= ppe_set_pauseparam,
	.get_eee		= ppe_get_eee,
	.set_eee		= ppe_set_eee,
	.get_wol		= ppe_get_wol,
	.set_wol		= ppe_set_wol,
	.get_sset_count		= ppe_get_sset_count,
	.get_strings		= ppe_get_strings,
	.get_ethtool_stats	= ppe_get_ethtool_stats,
	.get_eth_mac_stats	= ppe_get_eth_mac_stats,
	.get_eth_ctrl_stats	= ppe_get_eth_ctrl_stats,
	.get_rmon_stats		= ppe_get_rmon_stats,
	.get_pause_stats	= ppe_get_pause_stats,
	.get_ringparam		= ppe_get_ringparam,
	.set_ringparam		= ppe_set_ringparam,
	.get_coalesce		= ppe_get_coalesce,
	.set_coalesce		= ppe_set_coalesce,
	.get_channels		= ppe_get_channels,
	.set_channels		= ppe_set_channels,
	.get_rxnfc		= ppe_get_rxnfc,
	.set_rxnfc		= ppe_set_rxnfc,
	.get_rx_ring_count	= ppe_get_rx_ring_count,
	.get_rxfh_indir_size	= ppe_get_rxfh_indir_size,
	.get_rxfh		= ppe_get_rxfh,
	.set_rxfh		= ppe_set_rxfh,
	.reset			= ppe_reset,
	.get_regs_len		= ppe_get_regs_len,
	.get_regs		= ppe_get_regs,
};
