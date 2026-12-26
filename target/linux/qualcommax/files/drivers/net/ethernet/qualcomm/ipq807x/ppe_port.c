// SPDX-License-Identifier: GPL-2.0-or-later OR MIT
/*
 * The hardware side of one PPE port: its clocks, its reset line and its MAC.
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/container_of.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/ethtool.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pcs/pcs.h>
#include <linux/phy.h>
#include <linux/phylink.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/types.h>

#include "ppe.h"
#include "ppe_regs.h"

/*
 * Get the clocks and the reset line described in the port's node and turn the
 * clocks on. The reset line is only taken here, not toggled.
 */
int ppe_port_clk_enable(struct ppe_port *port)
{
	struct device *dev = port->ppe_dev->dev;
	int ret;

	port->mac_clk = devm_get_clk_from_child(dev, port->np, "mac");
	if (IS_ERR(port->mac_clk))
		return dev_err_probe(dev, PTR_ERR(port->mac_clk),
				     "port %d: no MAC clock\n", port->port_id);

	port->rx_clk = devm_get_clk_from_child(dev, port->np, "rx");
	if (IS_ERR(port->rx_clk))
		return dev_err_probe(dev, PTR_ERR(port->rx_clk),
				     "port %d: no RX clock\n", port->port_id);

	port->tx_clk = devm_get_clk_from_child(dev, port->np, "tx");
	if (IS_ERR(port->tx_clk))
		return dev_err_probe(dev, PTR_ERR(port->tx_clk),
				     "port %d: no TX clock\n", port->port_id);

	port->rst = of_reset_control_get_exclusive(port->np, NULL);
	if (IS_ERR(port->rst)) {
		ret = PTR_ERR(port->rst);
		port->rst = NULL;
		return dev_err_probe(dev, ret, "port %d: no reset line\n",
				     port->port_id);
	}

	ret = clk_prepare_enable(port->mac_clk);
	if (ret)
		goto err_rst;

	ret = clk_prepare_enable(port->rx_clk);
	if (ret)
		goto err_mac;

	ret = clk_prepare_enable(port->tx_clk);
	if (ret)
		goto err_rx;

	return 0;

err_rx:
	clk_disable_unprepare(port->rx_clk);
err_mac:
	clk_disable_unprepare(port->mac_clk);
err_rst:
	reset_control_put(port->rst);
	port->rst = NULL;
	return ret;
}

void ppe_port_clk_disable(struct ppe_port *port)
{
	clk_disable_unprepare(port->tx_clk);
	clk_disable_unprepare(port->rx_clk);
	clk_disable_unprepare(port->mac_clk);
	reset_control_put(port->rst);
	port->rst = NULL;
}

/*
 * Settings every GMAC gets: frame size limits, inter-packet gap and the MAC's
 * own counters. Written at boot, and again after every port reset.
 */
void ppe_port_mac_init(struct ppe_port *port)
{
	struct regmap *regmap = port->ppe_dev->regmap;
	int gmac = port->port_id - 1;

	regmap_update_bits(regmap, PPE_GMAC_CTRL2(gmac),
			   PPE_GMAC_CTRL2_MAXFR | PPE_GMAC_CTRL2_CRS_SEL |
			   PPE_GMAC_CTRL2_TX_THD,
			   FIELD_PREP(PPE_GMAC_CTRL2_MAXFR,
				      PPE_MAX_FRAME_SIZE) |
			   FIELD_PREP(PPE_GMAC_CTRL2_TX_THD, 1));

	regmap_update_bits(regmap, PPE_GMAC_DBG_CTRL(gmac),
			   PPE_GMAC_DBG_CTRL_HIHG_IPG,
			   FIELD_PREP(PPE_GMAC_DBG_CTRL_HIHG_IPG, 0xc));

	regmap_write(regmap, PPE_GMAC_JUMBO_SIZE(gmac), PPE_MAX_FRAME_SIZE);

	regmap_write(regmap, PPE_GMAC_MIB_CTRL(gmac), PPE_MIB_EN);
}

/*
 * Set the longest frame the PPE lets in and out of the port for an MTU: the
 * MTU, the Ethernet header and two VLAN tags. The limits sit in a table entry
 * of two words, which is read, changed and written back as a whole, word 0
 * first: the hardware takes an entry only when its last word is written.
 *
 * A change that cannot be made in full is not made: when the entry or the
 * limit for multicast frames that follows it cannot be written, the entry is
 * written back as it was read. The caller leaves the netdev's MTU as it is
 * then.
 */
int ppe_port_set_maxframe(struct ppe_port *port, int mtu)
{
	u32 frame_size = mtu + ETH_HLEN + 2 * VLAN_HLEN;
	struct ppe_device *ppe_dev = port->ppe_dev;
	u32 reg = PPE_MRU_MTU_CTRL(port->port_id,
				   ppe_dev->soc->mru_mtu_ctrl_stride);
	struct regmap *regmap = ppe_dev->regmap;
	u32 old[PPE_MRU_MTU_CTRL_WORDS];
	u32 row[PPE_MRU_MTU_CTRL_WORDS];
	int ret;

	mutex_lock(&ppe_dev->config_lock);

	ret = regmap_bulk_read(regmap, reg, old, ARRAY_SIZE(old));
	if (ret)
		goto out;

	memcpy(row, old, sizeof(row));
	row[0] &= ~(PPE_MRU_MTU_CTRL_MRU | PPE_MRU_MTU_CTRL_MTU);
	row[0] |= FIELD_PREP(PPE_MRU_MTU_CTRL_MRU, frame_size) |
		  FIELD_PREP(PPE_MRU_MTU_CTRL_MTU, frame_size);
	ret = regmap_bulk_write(regmap, reg, row, ARRAY_SIZE(row));
	if (!ret)
		ret = regmap_update_bits(regmap, PPE_MC_MTU_CTRL(port->port_id),
					 PPE_MC_MTU_CTRL_MTU,
					 FIELD_PREP(PPE_MC_MTU_CTRL_MTU,
						    frame_size));

	/*
	 * The multicast limit is the last thing written: when that fails it
	 * still holds what it held, and only the entry has to go back.
	 */
	if (ret && regmap_bulk_write(regmap, reg, old, ARRAY_SIZE(old)))
		dev_err(ppe_dev->dev,
			"port %d: frame size limits could not be put back\n",
			port->port_id);

out:
	mutex_unlock(&ppe_dev->config_lock);

	return ret;
}

/*
 * ------------------------------------------------------------------------
 * The link: what phylink asks the MAC side to do.
 *
 * None of this takes the configuration lock. The functions below write
 * registers of their own port, and phylink calls them one at a time for a
 * port; the registers shared between ports (the mux register and the bridge
 * control registers) are only changed with regmap_update_bits().
 * ------------------------------------------------------------------------
 */

static int ppe_port_fill_available_pcs(struct phylink_config *config,
				       struct phylink_pcs **available_pcs,
				       unsigned int num_possible_pcs)
{
	struct ppe_port *port = container_of(config, struct ppe_port,
					     phylink_config);

	return fwnode_phylink_pcs_parse(of_fwnode_handle(port->np),
					available_pcs, num_possible_pcs);
}

/*
 * Tell phylink what this port can do: ports with only a GMAC go up to 1G,
 * ports that also have an XGMAC up to 10G. The PCS comes from the port
 * node's "pcs-handle". Count the references here so phylink can also
 * attach a PCS whose driver probes later.
 */
int ppe_port_phylink_config(struct ppe_port *port)
{
	struct phylink_config *config = &port->phylink_config;

	config->dev = &port->netdev->dev;
	config->type = PHYLINK_NETDEV;

	config->num_possible_pcs =
		fwnode_phylink_pcs_count(of_fwnode_handle(port->np));
	if (!config->num_possible_pcs)
		return -ENODEV;

	config->fill_available_pcs = ppe_port_fill_available_pcs;

	config->mac_capabilities = MAC_1000FD | MAC_100FD | MAC_10FD |
				   MAC_SYM_PAUSE | MAC_ASYM_PAUSE;

	__set_bit(PHY_INTERFACE_MODE_PSGMII, config->supported_interfaces);
	__set_bit(PHY_INTERFACE_MODE_SGMII, config->supported_interfaces);

	if (port->port_id >= port->ppe_dev->soc->first_xgmac_port) {
		config->mac_capabilities |= MAC_10000FD | MAC_5000FD |
					    MAC_2500FD;

		__set_bit(PHY_INTERFACE_MODE_1000BASEX,
			  config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_2500BASEX,
			  config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_USXGMII,
			  config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_10GBASER,
			  config->supported_interfaces);
	} else {
		__set_bit(PHY_INTERFACE_MODE_QSGMII,
			  config->supported_interfaces);
	}

	phy_interface_copy(config->pcs_interfaces,
			   config->supported_interfaces);

	return 0;
}

/* Does this way of connecting MAC and PHY run over the XGMAC? */
static bool ppe_port_uses_xgmac(unsigned int mode, phy_interface_t interface)
{
	switch (interface) {
	case PHY_INTERFACE_MODE_2500BASEX:
		/* In-band signalling is only there on the XGMAC */
		return phylink_autoneg_inband(mode);
	case PHY_INTERFACE_MODE_USXGMII:
	case PHY_INTERFACE_MODE_10GBASER:
		return true;
	default:
		return false;
	}
}

/*
 * First step of an interface change: point the port at the right PCS and the
 * right MAC, before phylink configures the PCS. Ports 1 to 3 have nothing to
 * choose and port 4 has only one answer.
 */
static int ppe_port_mac_prepare(struct phylink_config *config,
				unsigned int mode, phy_interface_t interface)
{
	struct ppe_port *port = container_of(config, struct ppe_port,
					     phylink_config);
	u32 mask, val;

	switch (port->port_id) {
	case 4:
		/*
		 * Port 4 always sits on PCS 0, whatever the interface: qca-ssdk
		 * writes this bit as 1 in both places it sets it.
		 */
		mask = HPPE_PORT4_PCS_SEL;
		val = FIELD_PREP(HPPE_PORT4_PCS_SEL, HPPE_PORT4_PCS0);
		break;
	case 5:
		mask = HPPE_PORT5_PCS_SEL | HPPE_PORT5_GMAC_SEL;
		switch (interface) {
		case PHY_INTERFACE_MODE_QSGMII:
		case PHY_INTERFACE_MODE_PSGMII:
			val = FIELD_PREP(HPPE_PORT5_PCS_SEL, HPPE_PORT5_PCS0) |
			      FIELD_PREP(HPPE_PORT5_GMAC_SEL,
					 HPPE_PORT5_GMAC_SEL_GMAC);
			break;
		case PHY_INTERFACE_MODE_SGMII:
		case PHY_INTERFACE_MODE_1000BASEX:
			val = FIELD_PREP(HPPE_PORT5_PCS_SEL, HPPE_PORT5_PCS1) |
			      FIELD_PREP(HPPE_PORT5_GMAC_SEL,
					 HPPE_PORT5_GMAC_SEL_GMAC);
			break;
		case PHY_INTERFACE_MODE_2500BASEX:
			val = FIELD_PREP(HPPE_PORT5_PCS_SEL, HPPE_PORT5_PCS1);
			if (!ppe_port_uses_xgmac(mode, interface))
				val |= FIELD_PREP(HPPE_PORT5_GMAC_SEL,
						  HPPE_PORT5_GMAC_SEL_GMAC);
			break;
		case PHY_INTERFACE_MODE_10GBASER:
		case PHY_INTERFACE_MODE_USXGMII:
			val = FIELD_PREP(HPPE_PORT5_PCS_SEL, HPPE_PORT5_PCS1);
			break;
		default:
			return 0;
		}
		break;
	case 6:
		mask = HPPE_PORT6_PCS_SEL | HPPE_PORT6_GMAC_SEL;
		val = FIELD_PREP(HPPE_PORT6_PCS_SEL, HPPE_PORT6_PCS2);
		switch (interface) {
		case PHY_INTERFACE_MODE_SGMII:
		case PHY_INTERFACE_MODE_1000BASEX:
			val |= FIELD_PREP(HPPE_PORT6_GMAC_SEL,
					  HPPE_PORT6_GMAC_SEL_GMAC);
			break;
		case PHY_INTERFACE_MODE_2500BASEX:
			if (!ppe_port_uses_xgmac(mode, interface))
				val |= FIELD_PREP(HPPE_PORT6_GMAC_SEL,
						  HPPE_PORT6_GMAC_SEL_GMAC);
			break;
		case PHY_INTERFACE_MODE_10GBASER:
		case PHY_INTERFACE_MODE_USXGMII:
			break;
		default:
			return 0;
		}
		break;
	default:
		return 0;
	}

	regmap_update_bits(port->ppe_dev->regmap, PPE_PORT_MUX_CTRL, mask, val);

	return 0;
}

/*
 * Settings the XGMAC keeps whatever the speed: no jabber limit, take every
 * frame, how pause frames are handled, the watchdog and the pause time.
 */
static void ppe_port_xgmac_init(struct ppe_port *port)
{
	int xgmac = port->port_id - port->ppe_dev->soc->first_xgmac_port;
	struct regmap *regmap = port->ppe_dev->regmap;

	regmap_set_bits(regmap, PPE_XGMAC_TX_CONF(xgmac),
			PPE_XGMAC_JABBER_DISABLE);

	/*
	 * GMPSLCE makes the MAC take the longest frame it lets in from GPSL;
	 * left at 0 that is 1518 bytes. Like the GMAC's, the MAC's limit is
	 * the longest frame the PPE can carry: the limit that follows the
	 * MTU is the PPE's, see ppe_port_set_maxframe().
	 */
	regmap_update_bits(regmap, PPE_XGMAC_RX_CONF(xgmac),
			   PPE_XGMAC_GMII_MPLS_LAYER_CK |
			   PPE_XGMAC_WATCHDOG_DISABLE |
			   PPE_XGMAC_GIANT_SIZE_LIMIT,
			   PPE_XGMAC_GMII_MPLS_LAYER_CK |
			   FIELD_PREP(PPE_XGMAC_GIANT_SIZE_LIMIT,
				      PPE_MAX_FRAME_SIZE));

	regmap_update_bits(regmap, PPE_XGMAC_PACKET_FILTER(xgmac),
			   PPE_XGMAC_PROMISCUOUS |
			   PPE_XGMAC_PASS_CONTROL_FRAME |
			   PPE_XGMAC_RATE_ADAPTATION,
			   PPE_XGMAC_PROMISCUOUS |
			   FIELD_PREP(PPE_XGMAC_PASS_CONTROL_FRAME, 0x2) |
			   PPE_XGMAC_RATE_ADAPTATION);

	regmap_update_bits(regmap, PPE_XGMAC_WATCHDOG_TIMEOUT(xgmac),
			   PPE_XGMAC_WATCHDOG_ENABLE |
			   PPE_XGMAC_WATCHDOG_THRESHOLD,
			   PPE_XGMAC_WATCHDOG_ENABLE |
			   FIELD_PREP(PPE_XGMAC_WATCHDOG_THRESHOLD, 0xb));

	regmap_update_bits(regmap, PPE_XGMAC_TX_FLOW_CTRL(xgmac),
			   PPE_XGMAC_PAUSE_TIME,
			   FIELD_PREP(PPE_XGMAC_PAUSE_TIME, 0xffff));
}

/*
 * Second step of an interface change. The link is down here: the MAC is off
 * and the port's bridge TX gate is closed, so the reset cuts nothing off.
 *
 * The port is reset first and the MAC settings are written afterwards.
 * Whether the reset returns those settings to their defaults is not known;
 * written in this order they are right either way.
 */
static void ppe_port_mac_config(struct phylink_config *config,
				unsigned int mode,
				const struct phylink_link_state *state)
{
	struct ppe_port *port = container_of(config, struct ppe_port,
					     phylink_config);

	/*
	 * The reset clears the MAC's counters. Take what they hold first.
	 * From here until the reset is over a reading only notes where the
	 * counters stand: one made in between would otherwise take the drop
	 * to zero for a counter that has wrapped.
	 */
	spin_lock_bh(&port->stats_lock);
	ppe_stats_update(port);
	port->mib_rebase = true;
	spin_unlock_bh(&port->stats_lock);

	/*
	 * phylink has no way to be told that a register could not be
	 * written here: what the writes below return is not looked at.
	 */
	reset_control_assert(port->rst);
	msleep(150);
	reset_control_deassert(port->rst);

	ppe_port_mac_init(port);

	if (ppe_port_uses_xgmac(mode, state->interface))
		ppe_port_xgmac_init(port);

	spin_lock_bh(&port->stats_lock);
	ppe_stats_update(port);
	port->mib_rebase = false;
	spin_unlock_bh(&port->stats_lock);
}

/*
 * The port's RX and TX clocks follow the speed. A speed the interface cannot
 * run at leaves the clocks alone.
 */
static void ppe_port_clk_rate_set(struct ppe_port *port,
				  phy_interface_t interface, int speed)
{
	unsigned long rate = 0;

	switch (interface) {
	case PHY_INTERFACE_MODE_USXGMII:
	case PHY_INTERFACE_MODE_10GBASER:
		switch (speed) {
		case SPEED_10:
			rate = 1250000;
			break;
		case SPEED_100:
			rate = 12500000;
			break;
		case SPEED_1000:
			rate = 125000000;
			break;
		case SPEED_2500:
			rate = 78125000;
			break;
		case SPEED_5000:
			rate = 156250000;
			break;
		case SPEED_10000:
			rate = 312500000;
			break;
		}
		break;
	default:
		switch (speed) {
		case SPEED_10:
			rate = 2500000;
			break;
		case SPEED_100:
			rate = 25000000;
			break;
		case SPEED_1000:
			rate = 125000000;
			break;
		case SPEED_2500:
			rate = 312500000;
			break;
		}
		break;
	}

	if (!rate)
		return;

	clk_set_rate(port->rx_clk, rate);
	clk_set_rate(port->tx_clk, rate);
}

/*
 * What qca-ssdk does when a USXGMII port comes up at another speed than the
 * last time: reset the port's MAC (150ms held, 150ms after), write back the
 * settings the MAC keeps whatever the speed, wait 10ms. The MAC is off and
 * the port's bridge TX gate is closed here, so the reset cuts nothing off.
 *
 * As much is written back as after the reset in ppe_port_mac_config(), for
 * the same reason.
 */
static void ppe_port_speed_change_reset(struct ppe_port *port)
{
	/* The reset clears the MAC's counters, see ppe_port_mac_config() */
	spin_lock_bh(&port->stats_lock);
	ppe_stats_update(port);
	port->mib_rebase = true;
	spin_unlock_bh(&port->stats_lock);

	reset_control_assert(port->rst);
	msleep(150);
	reset_control_deassert(port->rst);
	msleep(150);

	ppe_port_mac_init(port);
	ppe_port_xgmac_init(port);

	msleep(10);

	spin_lock_bh(&port->stats_lock);
	ppe_stats_update(port);
	port->mib_rebase = false;
	spin_unlock_bh(&port->stats_lock);
}

static void ppe_port_gmac_link_up(struct ppe_port *port, int speed, int duplex,
				  bool tx_pause, bool rx_pause)
{
	struct regmap *regmap = port->ppe_dev->regmap;
	int gmac = port->port_id - 1;
	u32 val = 0;

	switch (speed) {
	case SPEED_100:
		val = 1;
		break;
	case SPEED_1000:
	case SPEED_2500:
		val = 2;
		break;
	}
	regmap_update_bits(regmap, PPE_GMAC_SPEED(gmac), PPE_GMAC_SPEED_MASK,
			   FIELD_PREP(PPE_GMAC_SPEED_MASK, val));

	val = 0;
	if (duplex == DUPLEX_FULL)
		val |= PPE_MAC_ENABLE_DUPLEX;
	if (tx_pause)
		val |= PPE_MAC_ENABLE_TX_FLOW_EN;
	if (rx_pause)
		val |= PPE_MAC_ENABLE_RX_FLOW_EN;
	regmap_update_bits(regmap, PPE_GMAC_ENABLE(gmac),
			   PPE_MAC_ENABLE_DUPLEX | PPE_MAC_ENABLE_TX_FLOW_EN |
			   PPE_MAC_ENABLE_RX_FLOW_EN, val);
}

static void ppe_port_xgmac_link_up(struct ppe_port *port,
				   phy_interface_t interface, int speed,
				   bool tx_pause, bool rx_pause)
{
	int xgmac = port->port_id - port->ppe_dev->soc->first_xgmac_port;
	struct regmap *regmap = port->ppe_dev->regmap;
	u32 val;

	switch (speed) {
	case SPEED_10:
	case SPEED_100:
	case SPEED_1000:
		val = PPE_XGMAC_SPEED_SELECT_1000;
		break;
	case SPEED_2500:
		val = PPE_XGMAC_SPEED_SELECT_2500;
		break;
	case SPEED_5000:
		val = PPE_XGMAC_SPEED_SELECT_5000;
		break;
	case SPEED_10000:
		val = PPE_XGMAC_SPEED_SELECT_10000;
		break;
	default:
		return;
	}

	if ((interface == PHY_INTERFACE_MODE_USXGMII ||
	     interface == PHY_INTERFACE_MODE_10GBASER) && speed >= SPEED_2500)
		val |= PPE_XGMAC_USXGMII_SELECT;

	regmap_update_bits(regmap, PPE_XGMAC_TX_CONF(xgmac),
			   PPE_XGMAC_SPEED_SELECT | PPE_XGMAC_USXGMII_SELECT,
			   val);

	regmap_write_bits(regmap, PPE_XGMAC_RX_CONF(xgmac),
			  PPE_XGMAC_AUTO_CRC_STRIP | PPE_XGMAC_CRC_STRIP_TYPE,
			  PPE_XGMAC_AUTO_CRC_STRIP | PPE_XGMAC_CRC_STRIP_TYPE);

	/*
	 * qca_ppe put the RX enable bit into the TX register here, which
	 * left sending pause frames off for good.
	 */
	regmap_write_bits(regmap, PPE_XGMAC_TX_FLOW_CTRL(xgmac),
			  PPE_XGMAC_TX_FLOW_ENABLE,
			  tx_pause ? PPE_XGMAC_TX_FLOW_ENABLE : 0);

	regmap_write_bits(regmap, PPE_XGMAC_RX_FLOW_CTRL(xgmac),
			  PPE_XGMAC_RX_FLOW_ENABLE,
			  rx_pause ? PPE_XGMAC_RX_FLOW_ENABLE : 0);
}

/* Turn the MAC the port is using on or off, TX and RX together. */
static void ppe_port_mac_enable(struct ppe_port *port, bool xgmac, bool enable)
{
	struct regmap *regmap = port->ppe_dev->regmap;
	int index;

	if (xgmac) {
		index = port->port_id - port->ppe_dev->soc->first_xgmac_port;
		regmap_update_bits(regmap, PPE_XGMAC_TX_CONF(index),
				   PPE_XGMAC_TX_ENABLE,
				   enable ? PPE_XGMAC_TX_ENABLE : 0);
		regmap_update_bits(regmap, PPE_XGMAC_RX_CONF(index),
				   PPE_XGMAC_RX_ENABLE,
				   enable ? PPE_XGMAC_RX_ENABLE : 0);
	} else {
		index = port->port_id - 1;
		regmap_update_bits(regmap, PPE_GMAC_ENABLE(index),
				   PPE_MAC_ENABLE_TXMAC_EN |
				   PPE_MAC_ENABLE_RXMAC_EN,
				   enable ? PPE_MAC_ENABLE_TXMAC_EN |
					    PPE_MAC_ENABLE_RXMAC_EN : 0);
	}
}

/* The port's bridge TX gate: whether the PPE may send packets to the port. */
static void ppe_port_bridge_tx_set(struct ppe_port *port, bool enable)
{
	regmap_update_bits(port->ppe_dev->regmap,
			   PPE_PORT_BRIDGE_CTRL(port->port_id),
			   PPE_PORT_BRIDGE_CTRL_TXMAC_EN,
			   enable ? PPE_PORT_BRIDGE_CTRL_TXMAC_EN : 0);
}

/*
 * Let out what is still in an XGMAC's egress path by looping the transmitter
 * back for a moment, as qca-ssdk does on link down. RX goes off in the same
 * write, so nothing looped back is taken in.
 */
static void ppe_port_xgmac_drain(struct ppe_port *port)
{
	int xgmac = port->port_id - port->ppe_dev->soc->first_xgmac_port;
	struct regmap *regmap = port->ppe_dev->regmap;

	regmap_update_bits(regmap, PPE_XGMAC_RX_CONF(xgmac),
			   PPE_XGMAC_LOOPBACK | PPE_XGMAC_RX_ENABLE,
			   PPE_XGMAC_LOOPBACK);
	usleep_range(1000, 2000);
	regmap_clear_bits(regmap, PPE_XGMAC_RX_CONF(xgmac), PPE_XGMAC_LOOPBACK);
}

/* Is this an interface the MAC side knows how to bring up? */
static bool ppe_port_interface_known(phy_interface_t interface)
{
	switch (interface) {
	case PHY_INTERFACE_MODE_SGMII:
	case PHY_INTERFACE_MODE_QSGMII:
	case PHY_INTERFACE_MODE_PSGMII:
	case PHY_INTERFACE_MODE_1000BASEX:
	case PHY_INTERFACE_MODE_2500BASEX:
	case PHY_INTERFACE_MODE_USXGMII:
	case PHY_INTERFACE_MODE_10GBASER:
		return true;
	default:
		return false;
	}
}

/*
 * Link up. The PCS has done its part already. The order here: clocks, then
 * the MAC's speed, then the MAC itself, and the bridge TX gate last, so that
 * the PPE only starts sending to a MAC that is running at the new speed.
 *
 * A USXGMII port that comes up at another speed than the last time has its
 * MAC reset between the clocks and the MAC's speed. Without that, the XGMAC
 * took in frames with a bad FCS in the first seconds after going from 1G
 * back to 10G.
 */
static void ppe_port_mac_link_up(struct phylink_config *config,
				 struct phy_device *phy, unsigned int mode,
				 phy_interface_t interface, int speed,
				 int duplex, bool tx_pause, bool rx_pause)
{
	struct ppe_port *port = container_of(config, struct ppe_port,
					     phylink_config);
	bool xgmac = ppe_port_uses_xgmac(mode, interface);

	/*
	 * phylink has no way to be told that a register could not be
	 * written here: what the writes below return is not looked at.
	 */
	if (!ppe_port_interface_known(interface))
		return;

	/* These three need a port that has an XGMAC. The gate stays closed. */
	if ((interface == PHY_INTERFACE_MODE_2500BASEX ||
	     interface == PHY_INTERFACE_MODE_USXGMII ||
	     interface == PHY_INTERFACE_MODE_10GBASER) &&
	    port->port_id < port->ppe_dev->soc->first_xgmac_port)
		return;

	ppe_port_clk_rate_set(port, interface, speed);

	if (interface == PHY_INTERFACE_MODE_USXGMII &&
	    speed != port->mac_speed)
		ppe_port_speed_change_reset(port);
	port->mac_speed = speed;

	/*
	 * The counters are read from the MAC the link is on. Take what the
	 * MAC the port leaves has counted, then note where the one it arrives
	 * on stands, now, while that MAC is still off: left to the next
	 * reading, everything it counts until then would be lost.
	 */
	spin_lock_bh(&port->stats_lock);
	ppe_stats_update(port);
	port->xgmac_in_use = xgmac;
	ppe_stats_update(port);
	spin_unlock_bh(&port->stats_lock);

	if (xgmac)
		ppe_port_xgmac_link_up(port, interface, speed, tx_pause,
				       rx_pause);
	else
		ppe_port_gmac_link_up(port, speed, duplex, tx_pause, rx_pause);

	/*
	 * Whether the PPE's buffer manager asks the MAC to send pause frames
	 * when the port's buffers fill up, as negotiated. Set before the MAC
	 * lets the first frame in.
	 */
	regmap_update_bits(port->ppe_dev->regmap,
			   PPE_BM_FC_MODE(PPE_BM_PHY_START + port->port_id - 1),
			   PPE_BM_FC_EN, tx_pause ? PPE_BM_FC_EN : 0);

	ppe_port_mac_enable(port, xgmac, true);
	ppe_port_bridge_tx_set(port, true);
}

/*
 * Link down. The gate closes first, then 10ms for what is already on its way
 * out (the time qca-ssdk waits), then the MAC goes off.
 */
static void ppe_port_mac_link_down(struct phylink_config *config,
				   unsigned int mode,
				   phy_interface_t interface)
{
	struct ppe_port *port = container_of(config, struct ppe_port,
					     phylink_config);
	bool xgmac = ppe_port_uses_xgmac(mode, interface);

	/*
	 * phylink has no way to be told that a register could not be
	 * written here: what the writes below return is not looked at.
	 */
	ppe_port_bridge_tx_set(port, false);
	msleep(10);

	if (!ppe_port_interface_known(interface))
		return;

	if (xgmac)
		ppe_port_xgmac_drain(port);

	ppe_port_mac_enable(port, xgmac, false);
}

/*
 * No LPI. These two exist so that phylink sees a MAC that implements LPI with
 * no speed it supports it at, which makes it turn EEE off at the PHY. They
 * are never called.
 */
static int ppe_port_mac_enable_tx_lpi(struct phylink_config *config, u32 timer,
				      bool tx_clk_stop)
{
	return 0;
}

static void ppe_port_mac_disable_tx_lpi(struct phylink_config *config)
{
}

const struct phylink_mac_ops ppe_port_phylink_mac_ops = {
	.mac_prepare		= ppe_port_mac_prepare,
	.mac_config		= ppe_port_mac_config,
	.mac_link_down		= ppe_port_mac_link_down,
	.mac_link_up		= ppe_port_mac_link_up,
	.mac_enable_tx_lpi	= ppe_port_mac_enable_tx_lpi,
	.mac_disable_tx_lpi	= ppe_port_mac_disable_tx_lpi,
};
