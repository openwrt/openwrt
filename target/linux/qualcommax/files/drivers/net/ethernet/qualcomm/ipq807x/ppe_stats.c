// SPDX-License-Identifier: GPL-2.0-or-later OR MIT
/*
 * Counters of the ports of the IPQ807x packet processing engine: what the
 * MACs and the PPE count, and how it is handed to the stack.
 */

#include <linux/array_size.h>
#include <linux/container_of.h>
#include <linux/errno.h>
#include <linux/ethtool.h>
#include <linux/jiffies.h>
#include <linux/netdevice.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>
#include <net/netdev_queues.h>

#include "ppe.h"
#include "ppe_regs.h"

#define PPE_STATS_INTERVAL	(30 * HZ)
/*
 * A counter of 32 bits that counts frames goes round in 289 seconds at the
 * soonest: 10G of the shortest frames
 */
#define PPE_STATS_LATE		(289 * HZ)

/*
 * Each counter as both MACs express it: the GMAC offset and word count, then
 * the XGMAC MMC offset and word count, or 0 where the XGMAC has no
 * equivalent. The XGMAC lumps 1519-and-up into its 1024-to-max bin and counts
 * no collisions, no alignment error and no bad receive bytes. The table is
 * qca_ppe's.
 */
static const struct {
	u16 gmac;
	u8 gmac_words;
	u16 xgmac;
	u8 xgmac_words;
} ppe_mib[] = {
	{ PPE_MIB_RXBROAD, 1, 0x918, 2 },
	{ PPE_MIB_RXPAUSE, 1, 0x988, 2 },
	{ PPE_MIB_RXMULTI, 1, 0x920, 2 },
	{ PPE_MIB_RXFCSERR, 1, 0x928, 2 },
	{ PPE_MIB_RXALIGNERR, 1, 0, 0 },
	{ PPE_MIB_RXRUNT, 1, 0x938, 1 },
	{ PPE_MIB_RXFRAG, 1, 0x930, 1 },
	{ PPE_MIB_RXJUMBOFCSERR, 1, 0x934, 1 },
	{ PPE_MIB_RXJUMBOALIGNERR, 1, 0, 0 },
	{ PPE_MIB_RXPKT64, 1, 0x940, 2 },
	{ PPE_MIB_RXPKT65TO127, 1, 0x948, 2 },
	{ PPE_MIB_RXPKT128TO255, 1, 0x950, 2 },
	{ PPE_MIB_RXPKT256TO511, 1, 0x958, 2 },
	{ PPE_MIB_RXPKT512TO1023, 1, 0x960, 2 },
	{ PPE_MIB_RXPKT1024TO1518, 1, 0x968, 2 },
	{ PPE_MIB_RXPKT1519TOX, 1, 0, 0 },
	{ PPE_MIB_RXTOOLONG, 1, 0x93c, 1 },
	{ PPE_MIB_RXGOODBYTE_L, 2, 0x910, 2 },
	{ PPE_MIB_RXBADBYTE_L, 2, 0, 0 },
	{ PPE_MIB_RXUNI, 1, 0x970, 2 },
	{ PPE_MIB_TXBROAD, 1, 0x874, 2 },
	{ PPE_MIB_TXPAUSE, 1, 0x894, 2 },
	{ PPE_MIB_TXMULTI, 1, 0x86c, 2 },
	{ PPE_MIB_TXUNDERRUN, 1, 0x87c, 2 },
	{ PPE_MIB_TXPKT64, 1, 0x834, 2 },
	{ PPE_MIB_TXPKT65TO127, 1, 0x83c, 2 },
	{ PPE_MIB_TXPKT128TO255, 1, 0x844, 2 },
	{ PPE_MIB_TXPKT256TO511, 1, 0x84c, 2 },
	{ PPE_MIB_TXPKT512TO1023, 1, 0x854, 2 },
	{ PPE_MIB_TXPKT1024TO1518, 1, 0x85c, 2 },
	{ PPE_MIB_TXPKT1519TOX, 1, 0, 0 },
	{ PPE_MIB_TXBYTE_L, 2, 0x814, 2 },
	{ PPE_MIB_TXCOLLISIONS, 1, 0, 0 },
	{ PPE_MIB_TXABORTCOL, 1, 0, 0 },
	{ PPE_MIB_TXMULTICOL, 1, 0, 0 },
	{ PPE_MIB_TXSINGLECOL, 1, 0, 0 },
	{ PPE_MIB_TXEXCESSIVEDEFER, 1, 0, 0 },
	{ PPE_MIB_TXDEFER, 1, 0, 0 },
	{ PPE_MIB_TXLATECOL, 1, 0, 0 },
	{ PPE_MIB_TXUNI, 1, 0x864, 2 },
};

int ppe_stats_alloc(struct ppe_port *port)
{
	spin_lock_init(&port->stats_lock);
	port->mib_rebase = true;
	port->mib = kzalloc_objs(*port->mib, ARRAY_SIZE(ppe_mib));

	return port->mib ? 0 : -ENOMEM;
}

/*
 * Bring the port's totals up to date. The GMAC keeps most counters in one
 * 32-bit register, which wraps; a total takes the difference since the last
 * reading at the width of the register. After the port changed to its other
 * MAC there is no difference to take: the reading is only noted. The same
 * goes for as long as mib_rebase is set, which is from before a reset of the
 * port, which clears the counters, until the reset is over. The caller holds
 * the port's stats_lock.
 */
void ppe_stats_update(struct ppe_port *port)
{
	unsigned int qbase = ppe_port_ucast_queue_base(port->port_id);
	const struct ppe_soc_data *soc = port->ppe_dev->soc;
	struct regmap *regmap = port->ppe_dev->regmap;
	unsigned int reg, words;
	bool xgmac, rebase;
	u32 lo, hi;
	int i, j;
	u64 cur;

	xgmac = port->xgmac_in_use;
	rebase = port->mib_rebase || xgmac != port->mib_xgmac;

	/*
	 * The work that reads every 30 seconds is not promised to run on
	 * time. A total is only right if the counter went round less than
	 * once between two readings; say so when that cannot be told.
	 */
	if (port->stats_read_once &&
	    time_after(jiffies, port->stats_read_at + PPE_STATS_LATE))
		port->stats_read_late++;
	port->stats_read_at = jiffies;
	port->stats_read_once = true;

	for (i = 0; i < ARRAY_SIZE(ppe_mib); i++) {
		if (xgmac) {
			reg = PPE_XGMAC_MIB(port->port_id -
					    soc->first_xgmac_port,
					    ppe_mib[i].xgmac);
			words = ppe_mib[i].xgmac_words;
		} else {
			reg = PPE_GMAC_MIB(port->port_id - 1, ppe_mib[i].gmac);
			words = ppe_mib[i].gmac_words;
		}

		if (!words)
			continue;

		hi = 0;
		regmap_read(regmap, reg, &lo);
		if (words > 1)
			regmap_read(regmap, reg + 4, &hi);
		cur = (u64)hi << 32 | lo;

		if (!rebase)
			port->mib[i].total += words > 1 ?
					      cur - port->mib[i].last :
					      (u32)(cur - port->mib[i].last);
		port->mib[i].last = cur;
	}

	port->mib_xgmac = xgmac;

	/* What the PPE dropped in each of the port's unicast queues */
	for (i = 0; i < PPE_PORT_UCAST_QUEUES; i++) {
		for (j = 0; j < PPE_QM_UNI_DROP_COUNTERS; j++) {
			regmap_read(regmap, PPE_QM_UNI_DROP_CNT(qbase + i, j),
				    &lo);
			port->qdrop_total[i] +=
				(u32)(lo - port->qdrop_last[i][j]);
			port->qdrop_last[i][j] = lo;
		}
	}
}

void ppe_stats_work(struct work_struct *work)
{
	struct ppe_device *ppe_dev = container_of(to_delayed_work(work),
						  struct ppe_device,
						  stats_work);
	struct ppe_port *port;
	int i;

	for (i = 0; i < ARRAY_SIZE(ppe_dev->ports); i++) {
		port = ppe_dev->ports[i];
		if (!port)
			continue;

		spin_lock_bh(&port->stats_lock);
		ppe_stats_update(port);
		spin_unlock_bh(&port->stats_lock);
	}

	schedule_delayed_work(&ppe_dev->stats_work, PPE_STATS_INTERVAL);
}

/* A counter's total, by its GMAC offset */
static u64 ppe_stats_mib_total(struct ppe_port *port, unsigned int gmac)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(ppe_mib); i++)
		if (ppe_mib[i].gmac == gmac)
			return port->mib[i].total;

	return 0;
}

void ppe_stats_get_stats64(struct net_device *netdev,
			   struct rtnl_link_stats64 *s)
{
	struct ppe_port *port = netdev_priv(netdev);
	u64 qdrop = 0;
	int i;

	spin_lock_bh(&port->stats_lock);
	ppe_stats_update(port);

	s->rx_packets = ppe_stats_mib_total(port, PPE_MIB_RXUNI) +
			ppe_stats_mib_total(port, PPE_MIB_RXMULTI) +
			ppe_stats_mib_total(port, PPE_MIB_RXBROAD);
	s->tx_packets = ppe_stats_mib_total(port, PPE_MIB_TXUNI) +
			ppe_stats_mib_total(port, PPE_MIB_TXMULTI) +
			ppe_stats_mib_total(port, PPE_MIB_TXBROAD);
	s->rx_bytes = ppe_stats_mib_total(port, PPE_MIB_RXGOODBYTE_L);
	s->tx_bytes = ppe_stats_mib_total(port, PPE_MIB_TXBYTE_L);
	s->multicast = ppe_stats_mib_total(port, PPE_MIB_RXMULTI);

	s->rx_crc_errors = ppe_stats_mib_total(port, PPE_MIB_RXFCSERR) +
			   ppe_stats_mib_total(port, PPE_MIB_RXJUMBOFCSERR);
	s->rx_frame_errors =
		ppe_stats_mib_total(port, PPE_MIB_RXALIGNERR) +
		ppe_stats_mib_total(port, PPE_MIB_RXJUMBOALIGNERR);
	s->rx_length_errors = ppe_stats_mib_total(port, PPE_MIB_RXRUNT) +
			      ppe_stats_mib_total(port, PPE_MIB_RXFRAG) +
			      ppe_stats_mib_total(port, PPE_MIB_RXTOOLONG);
	s->rx_errors = s->rx_crc_errors + s->rx_frame_errors +
		       s->rx_length_errors;

	s->tx_fifo_errors = ppe_stats_mib_total(port, PPE_MIB_TXUNDERRUN);
	s->tx_aborted_errors = ppe_stats_mib_total(port, PPE_MIB_TXABORTCOL);
	s->tx_window_errors = ppe_stats_mib_total(port, PPE_MIB_TXLATECOL);
	s->tx_errors = s->tx_fifo_errors + s->tx_aborted_errors +
		       s->tx_window_errors;

	s->collisions = ppe_stats_mib_total(port, PPE_MIB_TXCOLLISIONS);

	/* What the PPE dropped on the port's way out ... */
	for (i = 0; i < PPE_PORT_UCAST_QUEUES; i++)
		qdrop += port->qdrop_total[i];

	spin_unlock_bh(&port->stats_lock);

	/* ... and what the driver itself threw away */
	s->rx_dropped = DEV_STATS_READ(port->netdev, rx_dropped);
	s->tx_dropped = DEV_STATS_READ(port->netdev, tx_dropped) + qdrop;
}

/*
 * The MAC's counters the stack has a place of its own for: the pause frames,
 * the IEEE 802.3 MAC counters and the RMON counters.
 */
void ppe_stats_get_pause_stats(struct net_device *netdev,
			       struct ethtool_pause_stats *s)
{
	struct ppe_port *port = netdev_priv(netdev);

	spin_lock_bh(&port->stats_lock);
	ppe_stats_update(port);

	s->tx_pause_frames = ppe_stats_mib_total(port, PPE_MIB_TXPAUSE);
	s->rx_pause_frames = ppe_stats_mib_total(port, PPE_MIB_RXPAUSE);

	spin_unlock_bh(&port->stats_lock);
}

void ppe_stats_get_eth_mac_stats(struct net_device *netdev,
				 struct ethtool_eth_mac_stats *s)
{
	struct ppe_port *port = netdev_priv(netdev);

	spin_lock_bh(&port->stats_lock);
	ppe_stats_update(port);

	s->SingleCollisionFrames =
		ppe_stats_mib_total(port, PPE_MIB_TXSINGLECOL);
	s->MultipleCollisionFrames =
		ppe_stats_mib_total(port, PPE_MIB_TXMULTICOL);
	s->FrameCheckSequenceErrors =
		ppe_stats_mib_total(port, PPE_MIB_RXFCSERR);
	s->AlignmentErrors = ppe_stats_mib_total(port, PPE_MIB_RXALIGNERR);
	s->OctetsTransmittedOK = ppe_stats_mib_total(port, PPE_MIB_TXBYTE_L);
	s->FramesWithDeferredXmissions =
		ppe_stats_mib_total(port, PPE_MIB_TXDEFER);
	s->LateCollisions = ppe_stats_mib_total(port, PPE_MIB_TXLATECOL);
	s->FramesAbortedDueToXSColls =
		ppe_stats_mib_total(port, PPE_MIB_TXABORTCOL);
	s->FramesLostDueToIntMACXmitError =
		ppe_stats_mib_total(port, PPE_MIB_TXUNDERRUN);
	s->OctetsReceivedOK =
		ppe_stats_mib_total(port, PPE_MIB_RXGOODBYTE_L);
	s->MulticastFramesXmittedOK =
		ppe_stats_mib_total(port, PPE_MIB_TXMULTI);
	s->BroadcastFramesXmittedOK =
		ppe_stats_mib_total(port, PPE_MIB_TXBROAD);
	s->FramesWithExcessiveDeferral =
		ppe_stats_mib_total(port, PPE_MIB_TXEXCESSIVEDEFER);
	s->MulticastFramesReceivedOK =
		ppe_stats_mib_total(port, PPE_MIB_RXMULTI);
	s->BroadcastFramesReceivedOK =
		ppe_stats_mib_total(port, PPE_MIB_RXBROAD);
	s->FrameTooLongErrors = ppe_stats_mib_total(port, PPE_MIB_RXTOOLONG);

	spin_unlock_bh(&port->stats_lock);
}

/*
 * The frames by length. A port that can use the XGMAC has one bin from 1024
 * bytes up: the XGMAC does not count 1519 and up apart.
 */
static const struct ethtool_rmon_hist_range ppe_rmon_ranges[] = {
	{ 0, 64 },
	{ 65, 127 },
	{ 128, 255 },
	{ 256, 511 },
	{ 512, 1023 },
	{ 1024, 1518 },
	{ 1519, PPE_MAX_FRAME_SIZE },
	{}
};

static const struct ethtool_rmon_hist_range ppe_rmon_ranges_xgmac[] = {
	{ 0, 64 },
	{ 65, 127 },
	{ 128, 255 },
	{ 256, 511 },
	{ 512, 1023 },
	{ 1024, PPE_MAX_FRAME_SIZE },
	{}
};

void ppe_stats_get_rmon_stats(struct net_device *netdev,
			      struct ethtool_rmon_stats *s,
			      const struct ethtool_rmon_hist_range **ranges)
{
	struct ppe_port *port = netdev_priv(netdev);
	bool xgmac;

	xgmac = port->port_id >= port->ppe_dev->soc->first_xgmac_port;

	spin_lock_bh(&port->stats_lock);
	ppe_stats_update(port);

	s->undersize_pkts = ppe_stats_mib_total(port, PPE_MIB_RXRUNT);
	s->oversize_pkts = ppe_stats_mib_total(port, PPE_MIB_RXTOOLONG);
	s->fragments = ppe_stats_mib_total(port, PPE_MIB_RXFRAG);
	s->jabbers = ppe_stats_mib_total(port, PPE_MIB_RXJUMBOFCSERR) +
		     ppe_stats_mib_total(port, PPE_MIB_RXJUMBOALIGNERR);

	s->hist[0] = ppe_stats_mib_total(port, PPE_MIB_RXPKT64);
	s->hist[1] = ppe_stats_mib_total(port, PPE_MIB_RXPKT65TO127);
	s->hist[2] = ppe_stats_mib_total(port, PPE_MIB_RXPKT128TO255);
	s->hist[3] = ppe_stats_mib_total(port, PPE_MIB_RXPKT256TO511);
	s->hist[4] = ppe_stats_mib_total(port, PPE_MIB_RXPKT512TO1023);
	s->hist_tx[0] = ppe_stats_mib_total(port, PPE_MIB_TXPKT64);
	s->hist_tx[1] = ppe_stats_mib_total(port, PPE_MIB_TXPKT65TO127);
	s->hist_tx[2] = ppe_stats_mib_total(port, PPE_MIB_TXPKT128TO255);
	s->hist_tx[3] = ppe_stats_mib_total(port, PPE_MIB_TXPKT256TO511);
	s->hist_tx[4] = ppe_stats_mib_total(port, PPE_MIB_TXPKT512TO1023);
	if (xgmac) {
		s->hist[5] =
			ppe_stats_mib_total(port, PPE_MIB_RXPKT1024TO1518) +
			ppe_stats_mib_total(port, PPE_MIB_RXPKT1519TOX);
		s->hist_tx[5] =
			ppe_stats_mib_total(port, PPE_MIB_TXPKT1024TO1518) +
			ppe_stats_mib_total(port, PPE_MIB_TXPKT1519TOX);
	} else {
		s->hist[5] =
			ppe_stats_mib_total(port, PPE_MIB_RXPKT1024TO1518);
		s->hist[6] = ppe_stats_mib_total(port, PPE_MIB_RXPKT1519TOX);
		s->hist_tx[5] =
			ppe_stats_mib_total(port, PPE_MIB_TXPKT1024TO1518);
		s->hist_tx[6] =
			ppe_stats_mib_total(port, PPE_MIB_TXPKT1519TOX);
	}

	spin_unlock_bh(&port->stats_lock);

	*ranges = xgmac ? ppe_rmon_ranges_xgmac : ppe_rmon_ranges;
}

/*
 * ethtool -S: what the stack has no place of its own for. Of the MAC's
 * counters that is four; then what the driver counts for each RX ring and
 * each TX completion ring, which all ports share; what the PPE dropped in
 * each of the port's unicast queues; and how often the counters were read
 * too late. The MAC's other counters are in the groups above, and what is
 * counted for each TX queue is in struct netdev_queue_stats_tx.
 */
static const struct {
	u16 gmac;
	const char *name;
} ppe_mib_private[] = {
	{ PPE_MIB_RXUNI, "rx_unicast" },
	{ PPE_MIB_TXUNI, "tx_unicast" },
	{ PPE_MIB_RXBADBYTE_L, "rx_bad_bytes" },
	{ PPE_MIB_TXCOLLISIONS, "tx_collisions" },
};

int ppe_stats_get_sset_count(struct net_device *netdev, int sset)
{
	struct ppe_port *port = netdev_priv(netdev);
	struct edma *edma = &port->ppe_dev->edma;

	if (sset != ETH_SS_STATS)
		return -EOPNOTSUPP;

	return ARRAY_SIZE(ppe_mib_private) + edma->num_rx * 5 +
	       edma->num_txcmpl + PPE_PORT_UCAST_QUEUES + 1;
}

void ppe_stats_get_strings(struct net_device *netdev, u32 sset, u8 *data)
{
	struct ppe_port *port = netdev_priv(netdev);
	int i;

	if (sset != ETH_SS_STATS)
		return;

	for (i = 0; i < ARRAY_SIZE(ppe_mib_private); i++)
		ethtool_puts(&data, ppe_mib_private[i].name);

	for (i = 0; i < port->ppe_dev->edma.num_rx; i++) {
		ethtool_sprintf(&data, "rx_ring%d_packets", i);
		ethtool_sprintf(&data, "rx_ring%d_no_buffer", i);
		ethtool_sprintf(&data, "rx_ring%d_frame_error", i);
		ethtool_sprintf(&data, "rx_ring%d_bad_page", i);
		ethtool_sprintf(&data, "rx_ring%d_fill_empty", i);
	}

	for (i = 0; i < port->ppe_dev->edma.num_txcmpl; i++)
		ethtool_sprintf(&data, "tx_cmpl%d_no_packet", i);

	for (i = 0; i < PPE_PORT_UCAST_QUEUES; i++)
		ethtool_sprintf(&data, "ppe_queue%d_drop", i);

	ethtool_puts(&data, "stats_read_late");
}

void ppe_stats_get_ethtool_stats(struct net_device *netdev,
				 struct ethtool_stats *stats, u64 *data)
{
	struct ppe_port *port = netdev_priv(netdev);
	struct edma *edma = &port->ppe_dev->edma;
	u64 qdrop[PPE_PORT_UCAST_QUEUES];
	u64 late;
	int i;

	spin_lock_bh(&port->stats_lock);
	ppe_stats_update(port);
	for (i = 0; i < ARRAY_SIZE(ppe_mib_private); i++)
		*data++ = ppe_stats_mib_total(port, ppe_mib_private[i].gmac);
	for (i = 0; i < PPE_PORT_UCAST_QUEUES; i++)
		qdrop[i] = port->qdrop_total[i];
	late = port->stats_read_late;
	spin_unlock_bh(&port->stats_lock);

	for (i = 0; i < edma->num_rx; i++) {
		*data++ = edma->rxdesc[i].rx_packets;
		*data++ = edma->rxdesc[i].rx_nobuf;
		*data++ = edma->rxdesc[i].rx_frame_err;
		*data++ = edma->rxdesc[i].rx_bad_page;
		*data++ = edma->rxdesc[i].rx_fill_empty;
	}

	for (i = 0; i < edma->num_txcmpl; i++)
		*data++ = edma->txcmpl[i].tx_no_packet;

	for (i = 0; i < PPE_PORT_UCAST_QUEUES; i++)
		*data++ = qdrop[i];

	*data++ = late;
}

/*
 * What the stack has a place of its own for, for each queue: how many packets
 * went into a TX queue and how often it was stopped and woken. A port's TX
 * queue is a TX ring of its own.
 * The RX rings belong to no port, so there is nothing to say for a port's RX
 * queue; the stack asks all the same.
 */
static void ppe_stats_get_queue_stats_rx(struct net_device *netdev, int idx,
					 struct netdev_queue_stats_rx *stats)
{
}

static void ppe_stats_get_queue_stats_tx(struct net_device *netdev, int idx,
					 struct netdev_queue_stats_tx *stats)
{
	struct ppe_port *port = netdev_priv(netdev);

	stats->packets = port->tx_ring_packets[idx];
	stats->stop = port->tx_ring_stopped[idx];
	stats->wake = port->tx_ring_woken[idx] + port->tx_ring_rewoken[idx];
}

static void ppe_stats_get_base_stats(struct net_device *netdev,
				     struct netdev_queue_stats_rx *rx,
				     struct netdev_queue_stats_tx *tx)
{
	tx->packets = 0;
	tx->stop = 0;
	tx->wake = 0;
}

const struct netdev_stat_ops ppe_stats_queue_ops = {
	.get_queue_stats_rx = ppe_stats_get_queue_stats_rx,
	.get_queue_stats_tx = ppe_stats_get_queue_stats_tx,
	.get_base_stats = ppe_stats_get_base_stats,
};
