// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The physical ports: devices, MACs and links. Frames reach a port from the
 * switch through a gate that is open only while its MAC runs, and wait in
 * queues that are open only while it has a link.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/if_vlan.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/pcs/pcs.h>
#include <linux/reset.h>
#include <linux/rtnetlink.h>
#include <net/netdev_lock.h>

#include "ppe_flow.h"
#include "ppe_port.h"
#include "ppe_tc.h"

/* The first port that has a MAC for 10 Gbit/s too */
#define PPE_XGMAC_PORT		5

/* Longest time a PHY takes to leave low power, 30 us for 100BASE-TX */
#define PPE_LPI_WAKE_US		32

static struct ppe_port *ppe_phylink_port(struct phylink_config *config)
{
	return netdev_priv(to_net_dev(config->dev));
}

/* MACs */

/*
 * The switch hands frames to a MAC only through an open gate. If it does so
 * while the MAC's clock changes, the port sends nothing again until a reset.
 */
static void ppe_port_gate(struct ppe_port *port, bool open)
{
	ppe_reg_update(port->ppe, PPE_TBL_PORT_BRIDGE, port->id,
		       PPE_BRIDGE_TX_EN, open ? PPE_BRIDGE_TX_EN : 0);
}

static void ppe_gmac_enable(struct ppe_port *port, bool on)
{
	ppe_reg_update(port->ppe, PPE_TBL_GMAC_ENABLE, port->id - 1,
		       PPE_GMAC_RX_EN | PPE_GMAC_TX_EN,
		       on ? PPE_GMAC_RX_EN | PPE_GMAC_TX_EN : 0);
}

static void ppe_xgmac_enable(struct ppe_port *port, bool on)
{
	unsigned int mac = port->id - PPE_XGMAC_PORT;

	ppe_reg_update(port->ppe, PPE_TBL_XGMAC_TX_CONF, mac, PPE_XGMAC_TX_EN,
		       on ? PPE_XGMAC_TX_EN : 0);
	ppe_reg_update(port->ppe, PPE_TBL_XGMAC_RX_CONF, mac, PPE_XGMAC_RX_EN,
		       on ? PPE_XGMAC_RX_EN : 0);
}

/*
 * The transmitter of this MAC keeps what it cannot send. Turn it back into the
 * receiver, which is off, to get rid of that.
 */
static void ppe_xgmac_drain(struct ppe_port *port)
{
	unsigned int mac = port->id - PPE_XGMAC_PORT;

	ppe_reg_update(port->ppe, PPE_TBL_XGMAC_RX_CONF, mac,
		       PPE_XGMAC_LOOPBACK | PPE_XGMAC_RX_EN,
		       PPE_XGMAC_LOOPBACK);
	fsleep(1000);
	ppe_reg_update(port->ppe, PPE_TBL_XGMAC_RX_CONF, mac,
		       PPE_XGMAC_LOOPBACK, 0);
}

static void ppe_gmac_link(struct ppe_port *port, int speed, int duplex,
			  bool tx_pause, bool rx_pause)
{
	unsigned int mac = port->id - 1;
	u32 val = 0;

	ppe_reg_update(port->ppe, PPE_TBL_GMAC_SPEED, mac, PPE_GMAC_SPEED,
		       FIELD_PREP(PPE_GMAC_SPEED, speed >= SPEED_1000 ? 2 :
						  speed == SPEED_100));
	if (duplex == DUPLEX_FULL)
		val |= PPE_GMAC_DUPLEX;
	if (tx_pause)
		val |= PPE_GMAC_TX_FC;
	if (rx_pause)
		val |= PPE_GMAC_RX_FC;
	ppe_reg_update(port->ppe, PPE_TBL_GMAC_ENABLE, mac,
		       PPE_GMAC_DUPLEX | PPE_GMAC_TX_FC | PPE_GMAC_RX_FC, val);
}

static void ppe_xgmac_link(struct ppe_port *port, phy_interface_t interface,
			   int speed, bool tx_pause, bool rx_pause)
{
	unsigned int mac = port->id - PPE_XGMAC_PORT;
	struct ppe *ppe = port->ppe;
	u32 val;

	switch (speed) {
	case SPEED_10000:
		val = PPE_XGMAC_SPEED_10000;
		break;
	case SPEED_5000:
		val = PPE_XGMAC_SPEED_5000;
		break;
	case SPEED_2500:
		val = PPE_XGMAC_SPEED_2500;
		break;
	default:
		val = PPE_XGMAC_SPEED_1000;
		break;
	}
	val = FIELD_PREP(PPE_XGMAC_SPEED, val);
	if (speed >= SPEED_2500 && interface != PHY_INTERFACE_MODE_2500BASEX)
		val |= PPE_XGMAC_USXGMII;

	ppe_reg_update(ppe, PPE_TBL_XGMAC_TX_CONF, mac,
		       PPE_XGMAC_SPEED | PPE_XGMAC_USXGMII, val);
	ppe_reg_update(ppe, PPE_TBL_XGMAC_RX_CONF, mac,
		       PPE_XGMAC_PAD_STRIP | PPE_XGMAC_CRC_STRIP,
		       PPE_XGMAC_PAD_STRIP | PPE_XGMAC_CRC_STRIP);
	ppe_reg_update(ppe, PPE_TBL_XGMAC_TX_FC, mac, PPE_XGMAC_TX_FC_EN,
		       tx_pause ? PPE_XGMAC_TX_FC_EN : 0);
	ppe_reg_update(ppe, PPE_TBL_XGMAC_RX_FC, mac, PPE_XGMAC_RX_FC_EN,
		       rx_pause ? PPE_XGMAC_RX_FC_EN : 0);
}

static void ppe_xgmac_init(struct ppe *ppe, unsigned int mac)
{
	ppe_reg_update(ppe, PPE_TBL_XGMAC_TX_CONF, mac, PPE_XGMAC_NO_JABBER,
		       PPE_XGMAC_NO_JABBER);
	ppe_reg_update(ppe, PPE_TBL_XGMAC_RX_CONF, mac,
		       PPE_XGMAC_LEN_CHECK | PPE_XGMAC_NO_WATCHDOG,
		       PPE_XGMAC_LEN_CHECK);
	ppe_reg_update(ppe, PPE_TBL_XGMAC_FILTER, mac,
		       PPE_XGMAC_PROMISC | PPE_XGMAC_PASS_CONTROL |
		       PPE_XGMAC_RECEIVE_ALL,
		       PPE_XGMAC_PROMISC |
		       FIELD_PREP(PPE_XGMAC_PASS_CONTROL, 2) |
		       PPE_XGMAC_RECEIVE_ALL);
	/* Frames of more than 13 KiB are cut. */
	ppe_reg_update(ppe, PPE_TBL_XGMAC_WATCHDOG, mac,
		       PPE_XGMAC_WATCHDOG_EN | PPE_XGMAC_WATCHDOG_LIMIT,
		       PPE_XGMAC_WATCHDOG_EN |
		       FIELD_PREP(PPE_XGMAC_WATCHDOG_LIMIT, 0xb));
	ppe_reg_update(ppe, PPE_TBL_XGMAC_TX_FC, mac, PPE_XGMAC_TX_FC_TIME,
		       PPE_XGMAC_TX_FC_TIME);
}

static void ppe_macs_init(struct ppe *ppe)
{
	unsigned int i;

	for (i = 0; i < ppe->soc->gmacs; i++) {
		ppe_reg_update(ppe, PPE_TBL_GMAC_CTRL2, i,
			       PPE_GMAC_MAX_FRAME | PPE_GMAC_CRS_SEL |
			       PPE_GMAC_TX_THRESHOLD,
			       FIELD_PREP(PPE_GMAC_MAX_FRAME, PPE_MAX_FRAME) |
			       FIELD_PREP(PPE_GMAC_TX_THRESHOLD, 1));
		ppe_reg_update(ppe, PPE_TBL_GMAC_DBG_CTRL, i, PPE_GMAC_HIGH_IPG,
			       FIELD_PREP(PPE_GMAC_HIGH_IPG, 12));
		ppe_reg_set(ppe, PPE_TBL_GMAC_JUMBO, i, PPE_MAX_FRAME);
		ppe_reg_set(ppe, PPE_TBL_GMAC_MIB_CTRL, i, PPE_GMAC_MIB_EN);
	}
	for (i = 0; i < ppe->soc->xgmacs; i++)
		ppe_xgmac_init(ppe, i);

	/* A port that is wired to itself has no link to wait for. */
	if (ppe->soc->loop_port) {
		ppe_reg_update(ppe, PPE_TBL_LPBK_PPS, 0, PPE_LPBK_PPS_THRESHOLD,
			       FIELD_PREP(PPE_LPBK_PPS_THRESHOLD, 21));
		ppe_reg_set(ppe, PPE_TBL_LPBK_ENABLE, 0,
			    PPE_LPBK_EN | PPE_LPBK_CRC_STRIP);
		msleep(100);
		ppe_reg_update(ppe, PPE_TBL_PORT_BRIDGE, ppe->soc->loop_port,
			       PPE_BRIDGE_TX_EN, PPE_BRIDGE_TX_EN);
	}
}

/* Links */

/* 2500BASE-X with in-band signalling works on the faster MAC only. */
static bool ppe_mac_is_xgmac(unsigned int mode, phy_interface_t interface)
{
	switch (interface) {
	case PHY_INTERFACE_MODE_2500BASEX:
		return phylink_autoneg_inband(mode);
	case PHY_INTERFACE_MODE_USXGMII:
	case PHY_INTERFACE_MODE_10GBASER:
		return true;
	default:
		return false;
	}
}

/* The faster MAC has no half duplex. */
static unsigned long ppe_mac_get_caps(struct phylink_config *config,
				      phy_interface_t interface)
{
	if (interface == PHY_INTERFACE_MODE_USXGMII)
		return config->mac_capabilities & ~(MAC_10HD | MAC_100HD);

	return config->mac_capabilities;
}

static int ppe_mac_prepare(struct phylink_config *config, unsigned int mode,
			   phy_interface_t interface)
{
	struct ppe_port *port = ppe_phylink_port(config);

	port->ppe->soc->mux(port->ppe, port->id, port->channel, interface,
			    ppe_mac_is_xgmac(mode, interface));

	return 0;
}

static void ppe_mac_config(struct phylink_config *config, unsigned int mode,
			   const struct phylink_link_state *state)
{
	struct ppe_port *port = ppe_phylink_port(config);

	/* The reset clears the counters. */
	scoped_guard(spinlock_bh, &port->mib.lock) {
		ppe_mib_fold(port);
		port->mib.hold = true;
	}

	reset_control_assert(port->rst);
	msleep(150);
	reset_control_deassert(port->rst);

	scoped_guard(spinlock_bh, &port->mib.lock) {
		ppe_mib_fold(port);
		port->mib.hold = false;
	}
}

static void ppe_mac_link_down(struct phylink_config *config, unsigned int mode,
			      phy_interface_t interface)
{
	struct ppe_port *port = ppe_phylink_port(config);

	/*
	 * What the MAC was given has to leave before it stops, or the port's
	 * scheduler hangs. The time is that of Qualcomm's switch driver.
	 */
	ppe_port_gate(port, false);
	msleep(10);
	ppe_port_queues_open(port->ppe, &port->queues, false);
	WRITE_ONCE(port->speed, 0);

	if (ppe_mac_is_xgmac(mode, interface)) {
		ppe_xgmac_drain(port);
		ppe_xgmac_enable(port, false);
	} else {
		ppe_gmac_enable(port, false);
	}
	ppe_port_pause(port->ppe, port->id, false);
	ppe_l2_link(port, 0);
}

static void ppe_mac_link_up(struct phylink_config *config,
			    struct phy_device *phy, unsigned int mode,
			    phy_interface_t interface, int speed, int duplex,
			    bool tx_pause, bool rx_pause)
{
	struct ppe_port *port = ppe_phylink_port(config);
	bool xgmac = ppe_mac_is_xgmac(mode, interface);

	/* Finish with the counters of one MAC and start with the other's. */
	scoped_guard(spinlock_bh, &port->mib.lock) {
		ppe_mib_fold(port);
		port->xgmac = xgmac;
		ppe_mib_fold(port);
	}

	if (xgmac)
		ppe_xgmac_link(port, interface, speed, tx_pause, rx_pause);
	else
		ppe_gmac_link(port, speed, duplex, tx_pause, rx_pause);
	ppe_port_pause(port->ppe, port->id, tx_pause);

	if (xgmac)
		ppe_xgmac_enable(port, true);
	else
		ppe_gmac_enable(port, true);

	WRITE_ONCE(port->speed, speed);
	ppe_port_queues_limit(port->ppe, &port->queues, speed,
			      ppe_port_frame(port->dev->mtu));
	ppe_l2_link(port, speed);
	ppe_port_queues_open(port->ppe, &port->queues, true);
	ppe_port_gate(port, true);
}

static int ppe_mac_enable_tx_lpi(struct phylink_config *config, u32 timer,
				 bool tx_clk_stop)
{
	struct ppe_port *port = ppe_phylink_port(config);
	struct ppe *ppe = port->ppe;

	ppe_reg_set(ppe, PPE_TBL_LPI_1US, 0, ppe->clk_rate / USEC_PER_SEC);
	ppe_reg_set(ppe, PPE_TBL_LPI_TIMER, port->id - 1,
		    FIELD_PREP(PPE_LPI_WAKE, PPE_LPI_WAKE_US) |
		    FIELD_PREP(PPE_LPI_SLEEP,
			       min(timer, FIELD_MAX(PPE_LPI_SLEEP))));
	ppe_reg_update(ppe, PPE_TBL_LPI_ENABLE, 0, BIT(port->id - 1),
		       BIT(port->id - 1));

	return 0;
}

static void ppe_mac_disable_tx_lpi(struct phylink_config *config)
{
	struct ppe_port *port = ppe_phylink_port(config);

	ppe_reg_update(port->ppe, PPE_TBL_LPI_ENABLE, 0, BIT(port->id - 1), 0);
}

static const struct phylink_mac_ops ppe_mac_ops = {
	.mac_get_caps		= ppe_mac_get_caps,
	.mac_prepare		= ppe_mac_prepare,
	.mac_config		= ppe_mac_config,
	.mac_link_down		= ppe_mac_link_down,
	.mac_link_up		= ppe_mac_link_up,
	.mac_enable_tx_lpi	= ppe_mac_enable_tx_lpi,
	.mac_disable_tx_lpi	= ppe_mac_disable_tx_lpi,
};

static int ppe_port_fill_pcs(struct phylink_config *config,
			     struct phylink_pcs **pcs, unsigned int n)
{
	pcs[0] = ppe_phylink_port(config)->pcs;

	return 0;
}

static void ppe_port_caps(struct ppe_port *port, phy_interface_t mode)
{
	struct phylink_config *c = &port->phylink_config;
	unsigned long *modes = c->supported_interfaces;
	bool fast = port->id >= PPE_XGMAC_PORT;

	c->dev = &port->dev->dev;
	c->type = PHYLINK_NETDEV;
	c->mac_capabilities = MAC_SYM_PAUSE | MAC_ASYM_PAUSE | MAC_10 |
			      MAC_100 | MAC_1000FD;
	__set_bit(PHY_INTERFACE_MODE_PSGMII, modes);
	__set_bit(PHY_INTERFACE_MODE_SGMII, modes);
	if (fast) {
		c->mac_capabilities |= MAC_2500FD | MAC_5000FD | MAC_10000FD;
		__set_bit(PHY_INTERFACE_MODE_1000BASEX, modes);
		__set_bit(PHY_INTERFACE_MODE_2500BASEX, modes);
		__set_bit(PHY_INTERFACE_MODE_USXGMII, modes);
		__set_bit(PHY_INTERFACE_MODE_10GBASER, modes);
	} else {
		__set_bit(PHY_INTERFACE_MODE_QSGMII, modes);
	}

	phy_interface_copy(c->pcs_interfaces, modes);
	c->num_possible_pcs = 1;
	c->fill_available_pcs = ppe_port_fill_pcs;

	__set_bit(PHY_INTERFACE_MODE_QSGMII, c->lpi_interfaces);
	__set_bit(PHY_INTERFACE_MODE_PSGMII, c->lpi_interfaces);
	__set_bit(PHY_INTERFACE_MODE_SGMII, c->lpi_interfaces);
	if (fast)
		__set_bit(PHY_INTERFACE_MODE_2500BASEX, c->lpi_interfaces);

	/*
	 * phylink has the PHY offer EEE by the capabilities alone, whatever
	 * the interface to it can do.
	 */
	if (!test_bit(mode, c->lpi_interfaces))
		return;
	c->lpi_capabilities = MAC_100FD | MAC_1000FD | (fast ? MAC_2500FD : 0);
	c->lpi_timer_default = 256;
	c->eee_enabled_default = true;
}

/* Devices */

static void ppe_port_set_frame(struct ppe_port *port, unsigned int frame)
{
	struct ppe *ppe = port->ppe;
	struct ppe_mru_mtu e;

	ppe_entry_get(ppe, MRU_MTU, port->id, mru_mtu, &e);
	e.mru = frame;
	e.mtu = frame;
	ppe_entry_set(ppe, MRU_MTU, port->id, mru_mtu, &e);
	ppe_reg_update(ppe, PPE_TBL_MC_MTU, port->id, PPE_MC_MTU,
		       FIELD_PREP(PPE_MC_MTU, frame));
	if (port->speed)
		ppe_port_queues_limit(ppe, &port->queues, port->speed, frame);
}

static int ppe_port_open(struct net_device *dev)
{
	struct ppe_port *port = netdev_priv(dev);
	int ret;

	ret = ppe_edma_get(port->ppe);
	if (ret)
		return ret;

	phylink_start(port->phylink);
	netif_tx_start_all_queues(dev);

	return 0;
}

static int ppe_port_stop(struct net_device *dev)
{
	struct ppe_port *port = netdev_priv(dev);
	unsigned int i;

	netif_tx_disable(dev);
	phylink_stop(port->phylink);

	/* The switch drops what the rings still hold. */
	for (i = 0; i < port->num_txq; i++)
		if (!ppe_edma_tx_idle(port->txq[i]))
			netdev_warn(dev, "transmit ring %u does not empty\n", i);
	ppe_edma_put(port->ppe);

	return 0;
}

static int ppe_port_change_mtu(struct net_device *dev, int mtu)
{
	if (!ppe_tc_mtu(netdev_priv(dev), mtu)) {
		netdev_err(dev, "too large for the shaper of what comes in\n");
		return -EBUSY;
	}

	WRITE_ONCE(dev->mtu, mtu);
	ppe_port_set_frame(netdev_priv(dev), ppe_port_frame(mtu));

	return 0;
}

static int ppe_port_ioctl(struct net_device *dev, struct ifreq *ifr, int cmd)
{
	struct ppe_port *port = netdev_priv(dev);

	return phylink_mii_ioctl(port->phylink, ifr, cmd);
}

/* Say where the ring stands. A reset would only hide why. */
static void ppe_port_tx_timeout(struct net_device *dev, unsigned int queue)
{
	struct ppe_port *port = netdev_priv(dev);
	struct ppe_txq *q = port->txq[queue % port->num_txq];
	struct ppe *ppe = port->ppe;
	u32 desc = EDMA_TXDESC(q->id);
	u32 cmpl = ppe->soc->edma.txcmpl + q->id * 0x1000;

	netdev_err(dev, "queue %u: head %u tail %u, ring %u at %u of %u, completed %u of %u, buffers held %#x\n",
		   queue, READ_ONCE(q->head) & (q->ring.size - 1),
		   READ_ONCE(q->tail) & (q->ring.size - 1), q->id,
		   ppe_rd(ppe, desc + EDMA_TXDESC_CONS),
		   ppe_rd(ppe, desc + EDMA_TXDESC_PROD),
		   ppe_rd(ppe, cmpl + EDMA_TXCMPL_CONS),
		   ppe_rd(ppe, cmpl + EDMA_TXCMPL_PROD),
		   ppe_rd(ppe, ppe->tbl[PPE_TBL_BM_CNT].base +
			       q->group * ppe->tbl[PPE_TBL_BM_CNT].stride));
	ppe_devlink_silent(ppe);
}

static int ppe_port_setup_tc(struct net_device *dev, enum tc_setup_type type,
			     void *data)
{
	struct ppe_port *port = netdev_priv(dev);

	switch (type) {
	case TC_SETUP_FT:
		return ppe_flow_setup(port->ppe, data);
	default:
		return ppe_tc_setup(port->ppe, PPE_SHAPE_UP, port, type, data);
	}
}

static netdev_features_t ppe_port_fix_features(struct net_device *dev,
					       netdev_features_t features)
{
	return ppe_tc_fix_features(netdev_priv(dev), features);
}

static int ppe_port_set_features(struct net_device *dev,
				 netdev_features_t features)
{
	struct ppe_port *port = netdev_priv(dev);

	ppe_tc_features(port->ppe, PPE_SHAPE_UP, port,
			dev->features ^ features, features);

	return 0;
}

static const struct net_device_ops ppe_netdev_ops = {
	.ndo_open		= ppe_port_open,
	.ndo_stop		= ppe_port_stop,
	.ndo_start_xmit		= ppe_tx_xmit,
	.ndo_features_check	= ppe_tx_features,
	.ndo_change_mtu		= ppe_port_change_mtu,
	.ndo_set_mac_address	= eth_mac_addr,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_eth_ioctl		= ppe_port_ioctl,
	.ndo_get_stats64	= ppe_port_stats64,
	.ndo_tx_timeout		= ppe_port_tx_timeout,
	.ndo_fdb_dump		= ppe_l2_fdb_dump,
	.ndo_setup_tc		= ppe_port_setup_tc,
	.ndo_fix_features	= ppe_port_fix_features,
	.ndo_set_features	= ppe_port_set_features,
};

bool ppe_port_check(const struct net_device *dev)
{
	return dev->netdev_ops == &ppe_netdev_ops;
}

static int ppe_port_pcs(struct ppe_port *port, struct device_node *np)
{
	struct of_phandle_args args;
	int ret;

	ret = of_parse_phandle_with_args(np, "pcs-handle", "#pcs-cells", 0,
					 &args);
	if (ret)
		return ret;
	port->channel = args.args_count ? args.args[0] : 0;
	of_node_put(args.np);

	port->pcs = fwnode_pcs_get(of_fwnode_handle(np), 0);

	return PTR_ERR_OR_ZERO(port->pcs);
}

/* The PCS sets their rate. */
static int ppe_port_clocks(struct ppe_port *port, struct device_node *np)
{
	static const char * const names[] = { "mac", "rx", "tx" };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		struct clk *clk = ppe_child_clk(port->ppe, np, names[i]);

		if (IS_ERR(clk))
			return PTR_ERR(clk);
	}

	return 0;
}

/*
 * The rings that complete what is sent are few. Every port has the one of its
 * number less one, the loop has one and so have the interfaces of other devices.
 * What is left is for the ports that are faster than 2.5 Gbit/s, so that two cores can
 * send.
 */
static void ppe_ports_spare_rings(struct ppe *ppe, struct device_node *np)
{
	u32 spare = GENMASK(ppe->soc->edma.txcmpl_rings - 1, 0), id;

	spare &= ~(BIT(PPE_LOOP_RING) | BIT(PPE_LANE_RING));
	for_each_available_child_of_node_scoped(np, child)
		if (!of_property_read_u32(child, "reg", &id) && id &&
		    id <= ppe->soc->gmacs)
			spare &= ~BIT(id - 1);
	ppe->edma->spare = spare;
}

static int ppe_port_rings_add(struct ppe_port *port)
{
	u32 *spare = &port->ppe->edma->spare;
	u8 rings[2] = { port->id - 1 };
	unsigned int i, n = 1;

	if (port->id >= PPE_XGMAC_PORT && *spare) {
		rings[n++] = __ffs(*spare);
		*spare &= *spare - 1;
	}

	for (i = 0; i < n; i++) {
		struct ppe_txq *q;

		q = ppe_edma_tx_add(port->ppe, port->dev, port->id, rings[i],
				    i, n);
		if (IS_ERR(q))
			return PTR_ERR(q);
		port->txq[i] = q;
		port->num_txq = i + 1;
	}

	return 0;
}

static void ppe_port_rings_del(struct ppe_port *port)
{
	while (port->num_txq)
		ppe_edma_tx_del(port->txq[--port->num_txq]);
}

static void ppe_port_features(struct net_device *dev)
{
	dev->hw_features = NETIF_F_SG | NETIF_F_HW_CSUM | NETIF_F_TSO |
			   NETIF_F_TSO6 | NETIF_F_GSO_ACCECN |
			   NETIF_F_GSO_PPPOE | NETIF_F_FRAGLIST |
			   NETIF_F_GSO_FRAGLIST | NETIF_F_RXCSUM |
			   NETIF_F_RXHASH | NETIF_F_HW_VLAN_CTAG_RX |
			   NETIF_F_HW_VLAN_CTAG_TX | NETIF_F_HW_VLAN_STAG_TX |
			   NETIF_F_HW_TC;
	dev->features = dev->hw_features | NETIF_F_NTUPLE;
	dev->vlan_features = dev->hw_features & ~(NETIF_F_HW_TC |
						  NETIF_F_HW_VLAN_CTAG_RX |
						  NETIF_F_HW_VLAN_CTAG_TX |
						  NETIF_F_HW_VLAN_STAG_TX);
	dev->needed_headroom = EDMA_PREHEADER;
	/*
	 * The switch hands over what no port has learned, and the stack looks
	 * at the address.
	 */
	dev->priv_flags |= IFF_UNICAST_FLT | IFF_LIVE_ADDR_CHANGE;
	dev->max_mtu = PPE_MAX_FRAME - ETH_FCS_LEN - ppe_port_frame(0);
	dev->watchdog_timeo = 5 * HZ;
}

static void ppe_port_del(struct ppe_port *port)
{
	struct ppe *ppe = port->ppe;

	if (port->phylink) {
		rtnl_lock();
		phylink_disconnect_phy(port->phylink);
		rtnl_unlock();
		phylink_destroy(port->phylink);
	}
	ppe_port_rings_del(port);
	reset_control_put(port->rst);
	ppe_port_queues_free(ppe, &port->queues);
	ppe_l2_port_del(port);
	ppe_devlink_port_del(port);
	ppe->ports[port->id] = NULL;
	free_netdev(port->dev);
}

static int ppe_port_add(struct ppe *ppe, struct device_node *np)
{
	struct ethtool_pauseparam pause = { .autoneg = 1 };
	const char *name = of_get_property(np, "label", NULL);
	phy_interface_t mode;
	struct ppe_port *port;
	struct net_device *dev;
	u32 id;
	int ret;

	ret = of_property_read_u32(np, "reg", &id) ?:
	      of_get_phy_mode(np, &mode);
	if (ret)
		return dev_err_probe(ppe->dev, ret, "%pOF: no reg or phy-mode\n",
				     np);
	if (!id || id > ppe->soc->gmacs || ppe->ports[id])
		return dev_err_probe(ppe->dev, -EINVAL, "%pOF: no such port\n",
				     np);

	dev = alloc_netdev_mqs(sizeof(*port), name ?: "eth%d",
			       name ? NET_NAME_PREDICTABLE : NET_NAME_ENUM,
			       ether_setup, PPE_QUEUES, PPE_RX_RINGS);
	if (!dev)
		return -ENOMEM;

	SET_NETDEV_DEV(dev, ppe->dev);
	device_set_node(&dev->dev, of_fwnode_handle(np));
	dev->dev_port = id - 1;
	dev->netdev_ops = &ppe_netdev_ops;
	dev->ethtool_ops = &ppe_ethtool_ops;
	dev->stat_ops = &ppe_stat_ops;
	ppe_port_features(dev);
	/*
	 * The engine starts its polls, which locks this device, for a Wi-Fi interface
	 * too, whose own lock may be held. It may do so before this one is registered.
	 */
	netdev_lockdep_set_classes(dev);

	port = netdev_priv(dev);
	port->ppe = ppe;
	port->dev = dev;
	port->id = id;
	spin_lock_init(&port->mib.lock);
	ppe_dcb_init(port);

	ret = ppe_qdisc_init(port) ?:
	      ppe_port_queues_alloc(ppe, &port->queues, id, "port");
	if (ret) {
		free_netdev(dev);
		return ret;
	}
	ppe->ports[id] = dev;

	ret = ppe_devlink_port_add(port);
	if (ret)
		goto err;

	ret = of_get_ethdev_address(np, dev);
	if (ret == -EPROBE_DEFER)
		goto err;
	if (ret)
		eth_hw_addr_random(dev);

	ret = ppe_port_pcs(port, np);
	if (ret) {
		dev_err_probe(ppe->dev, ret, "port %u: no PCS\n", id);
		ret = -ENODEV;
		goto err;
	}
	ret = ppe_port_clocks(port, np);
	if (ret)
		goto err;

	port->rst = of_reset_control_get_exclusive(np, NULL);
	if (IS_ERR(port->rst)) {
		ret = dev_err_probe(ppe->dev, PTR_ERR(port->rst),
				    "port %u: no reset\n", id);
		goto err;
	}

	ret = ppe_port_rings_add(port);
	if (ret)
		goto err;

	ppe_port_caps(port, mode);
	port->phylink = phylink_create(&port->phylink_config,
				       of_fwnode_handle(np), mode,
				       &ppe_mac_ops);
	if (IS_ERR(port->phylink)) {
		ret = dev_err_probe(ppe->dev, PTR_ERR(port->phylink),
				    "port %u: no link management\n", id);
		port->phylink = NULL;
		goto err;
	}

	ret = phylink_of_phy_connect(port->phylink, np, 0);
	if (ret) {
		dev_err_probe(ppe->dev, ret, "port %u: no PHY\n", id);
		ret = -ENODEV;
		goto err;
	}

	/*
	 * A port that a slow link partner has paused holds buffers that all
	 * ports share. On a fixed link the device tree decides.
	 */
	rtnl_lock();
	phylink_ethtool_set_pauseparam(port->phylink, &pause);
	rtnl_unlock();

	ppe_port_set_frame(port, ppe_port_frame(dev->mtu));
	netif_carrier_off(dev);

	return 0;

err:
	ppe_port_del(port);

	return ret;
}

/* Which poll serves which queue, for the netlink dump */
static void ppe_port_napi_names(struct ppe_port *port, bool rx)
{
	unsigned int i;

	for (i = 0; i < PPE_QUEUES; i++)
		netif_queue_set_napi(port->dev, i, NETDEV_QUEUE_TYPE_TX,
				     &port->txq[i % port->num_txq]->napi);
	for (i = 0; rx && i < PPE_RX_RINGS; i++)
		netif_queue_set_napi(port->dev, i, NETDEV_QUEUE_TYPE_RX,
				     &port->ppe->edma->rxq[i].napi);
}

/**
 * ppe_ports_exit() - take the ports away
 * @ppe: the packet engine
 */
void ppe_ports_exit(struct ppe *ppe)
{
	struct net_device *dev;
	struct ppe_port *port;
	unsigned int i;

	/* The first port owns the receive polls, so it goes last. */
	for (i = PPE_PORTS - 1; i; i--) {
		dev = ppe->ports[i];
		if (!dev || dev->reg_state != NETREG_REGISTERED)
			continue;
		RCU_INIT_POINTER(ppe->rx_dev[i], NULL);
		unregister_netdev(dev);
	}

	ppe_edma_lane_del(ppe);
	ppe_edma_rx_del(ppe);
	while ((port = ppe_port_next(ppe, 1)))
		ppe_port_del(port);
}

/* Each CPU sends by a queue of its own. */
void ppe_port_steer(struct ppe_port *port)
{
	unsigned int i;

	for (i = 0; i < PPE_QUEUES; i++)
		netif_set_xps_queue(port->dev,
				    cpumask_of(cpumask_local_spread(i, NUMA_NO_NODE)),
				    i);
}

/**
 * ppe_ports_init() - make a device of every port in the device tree
 * @ppe: the packet engine, with its DMA engine found
 *
 * A port whose PCS or PHY does not answer is left out: one that is broken must
 * not take the others away.
 *
 * Return: 0 or an error.
 */
int ppe_ports_init(struct ppe *ppe)
{
	struct ppe_port *port, *first;
	struct device_node *np;
	int ret;

	ppe_macs_init(ppe);

	np = of_get_child_by_name(ppe->dev->of_node, "ethernet-ports");
	if (!np)
		return dev_err_probe(ppe->dev, -EINVAL,
				     "no node ethernet-ports\n");

	ppe_ports_spare_rings(ppe, np);
	for_each_available_child_of_node_scoped(np, child) {
		ret = ppe_port_add(ppe, child);
		if (ret && ret != -ENODEV) {
			of_node_put(np);
			goto err;
		}
	}
	of_node_put(np);

	first = ppe_port_next(ppe, 1);
	if (!first)
		return dev_err_probe(ppe->dev, -ENODEV, "no ports\n");

	ret = ppe_edma_rx_add(ppe, first->dev) ?:
	      ppe_edma_lane_add(ppe, first->dev);
	if (ret)
		goto err;

	for_each_ppe_port(ppe, port) {
		ppe_port_napi_names(port, port == first);
		ret = register_netdev(port->dev);
		if (ret) {
			dev_err_probe(ppe->dev, ret, "port %u: no device\n",
				      port->id);
			goto err;
		}
		rcu_assign_pointer(ppe->rx_dev[port->id], port->dev);
		ppe_port_steer(port);
	}

	return 0;

err:
	ppe_ports_exit(ppe);

	return ret;
}

/* Close all ports, before a reboot or another kernel. */
void ppe_ports_close(struct ppe *ppe)
{
	struct ppe_port *port;

	rtnl_lock();
	for_each_ppe_port(ppe, port) {
		netif_device_detach(port->dev);
		dev_close(port->dev);
	}
	rtnl_unlock();
}

/**
 * ppe_ports_wait() - look whether every port's PCS is there
 * @ppe: the packet engine
 *
 * This comes before the reset of the switch, which a probe that waits for the
 * PCS would repeat.
 *
 * Return: 0 or -EPROBE_DEFER.
 */
int ppe_ports_wait(struct ppe *ppe)
{
	struct device_node *np;
	int ret = 0;

	np = of_get_child_by_name(ppe->dev->of_node, "ethernet-ports");
	for_each_available_child_of_node_scoped(np, child) {
		if (fwnode_pcs_get(of_fwnode_handle(child), 0) ==
		    ERR_PTR(-ENODEV)) {
			ret = -EPROBE_DEFER;
			break;
		}
	}
	of_node_put(np);

	return ret;
}
