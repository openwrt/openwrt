// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Tests of the ports on a board in memory: probe and removal, links, MACs,
 * counters and ethtool.
 */

#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/irqdomain.h>
#include <linux/kmsg_dump.h>
#include <linux/mount.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <linux/sockios.h>
#include <linux/uio.h>
#include <net/netdev_queues.h>
#include <net/netdev_lock.h>

#include "ppe_test_hw.h"

static u32 ppe_test_reg(struct ppe_test_hw *hw, enum ppe_tbl_id id, u32 i)
{
	return *ppe_model_entry(hw->m, id, i);
}

static bool ppe_test_queues_closed(struct ppe_test_hw *hw,
				   const struct ppe_port_queues *q)
{
	unsigned int i, n = 0;

	for (i = 0; i < 8; i++)
		n += ppe_test_reg(hw, PPE_TBL_ENQ_DIS, q->set.first + i) & 1;

	return n == 8;
}

/* What each speed and interface needs of the MAC, and its queues */
static void ppe_test_link_modes(struct kunit *test)
{
	static const struct {
		u8 port;
		int speed;
		int duplex;
		int pause;
		bool xgmac;
		u32 conf;		/* speed fields of the MAC */
	} mode[] = {
		{ 2, 10, DUPLEX_FULL, 0, false, 0 },
		{ 2, 10, DUPLEX_HALF, 0, false, 0 },
		{ 2, 100, DUPLEX_FULL, 0, false, 1 },
		{ 2, 1000, DUPLEX_FULL, MLO_PAUSE_TXRX_MASK, false, 2 },
		{ 2, 1000, DUPLEX_FULL, MLO_PAUSE_TX, false, 2 },
		{ 2, 1000, DUPLEX_FULL, MLO_PAUSE_RX, false, 2 },
		{ 5, 10, DUPLEX_FULL, 0, true, PPE_XGMAC_SPEED_1000 },
		{ 5, 100, DUPLEX_FULL, 0, true, PPE_XGMAC_SPEED_1000 },
		{ 5, 1000, DUPLEX_FULL, 0, true, PPE_XGMAC_SPEED_1000 },
		{ 5, 2500, DUPLEX_FULL, 0, true, PPE_XGMAC_SPEED_2500 },
		{ 5, 2500, DUPLEX_FULL, MLO_PAUSE_TX, true, PPE_XGMAC_SPEED_2500 },
		{ 5, 2500, DUPLEX_FULL, MLO_PAUSE_RX, true, PPE_XGMAC_SPEED_2500 },
		{ 5, 5000, DUPLEX_FULL, 0, true, PPE_XGMAC_SPEED_5000 },
		{ 5, 10000, DUPLEX_FULL, MLO_PAUSE_TXRX_MASK, true,
		  PPE_XGMAC_SPEED_10000 },
		{ 6, 2500, DUPLEX_FULL, 0, true, PPE_XGMAC_SPEED_2500 },
	};
	struct ppe_test_hw *hw = test->priv;
	unsigned int i, p;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	for (p = 2; p <= hw->ppe->soc->gmacs; p++)
		ppe_test_open(hw, p);

	for (i = 0; i < ARRAY_SIZE(mode); i++) {
		struct ppe_ac_uni ac;
		struct ppe_port *port;
		unsigned int ceiling;
		u32 en, bridge;

		p = mode[i].port;
		if (p > hw->ppe->soc->gmacs)
			continue;
		port = netdev_priv(hw->ppe->ports[p]);
		ppe_test_link(hw, p, mode[i].speed, mode[i].duplex, mode[i].pause);
		KUNIT_EXPECT_EQ(test, port->speed, mode[i].speed);
		KUNIT_EXPECT_EQ(test, port->xgmac, mode[i].xgmac);

		if (mode[i].xgmac) {
			u32 tx = ppe_test_reg(hw, PPE_TBL_XGMAC_TX_CONF, p - 5);

			KUNIT_EXPECT_EQ(test, FIELD_GET(PPE_XGMAC_SPEED, tx),
					mode[i].conf);
			KUNIT_EXPECT_EQ(test, !!(tx & PPE_XGMAC_USXGMII),
					p == 5 && mode[i].speed >= 2500);
			KUNIT_EXPECT_TRUE(test, tx & PPE_XGMAC_TX_EN);
			KUNIT_EXPECT_TRUE(test, ppe_test_reg(hw, PPE_TBL_XGMAC_RX_CONF,
							     p - 5) & PPE_XGMAC_RX_EN);
			KUNIT_EXPECT_EQ(test, !!(ppe_test_reg(hw, PPE_TBL_XGMAC_TX_FC,
							      p - 5) &
						 PPE_XGMAC_TX_FC_EN),
					!!(mode[i].pause & MLO_PAUSE_TX));
			KUNIT_EXPECT_EQ(test, !!(ppe_test_reg(hw, PPE_TBL_XGMAC_RX_FC,
							      p - 5) &
						 PPE_XGMAC_RX_FC_EN),
					!!(mode[i].pause & MLO_PAUSE_RX));
		} else {
			en = ppe_test_reg(hw, PPE_TBL_GMAC_ENABLE, p - 1);
			KUNIT_EXPECT_EQ(test, ppe_test_reg(hw, PPE_TBL_GMAC_SPEED,
							   p - 1) & PPE_GMAC_SPEED,
					mode[i].conf);
			KUNIT_EXPECT_EQ(test, en, PPE_GMAC_RX_EN | PPE_GMAC_TX_EN |
					(mode[i].duplex ? PPE_GMAC_DUPLEX : 0) |
					(mode[i].pause & MLO_PAUSE_TX ? PPE_GMAC_TX_FC : 0) |
					(mode[i].pause & MLO_PAUSE_RX ? PPE_GMAC_RX_FC : 0));
		}
		KUNIT_EXPECT_EQ(test, ppe_test_reg(hw, PPE_TBL_BM_FC_MODE, 7 + p),
				!!(mode[i].pause & MLO_PAUSE_TX));

		bridge = ppe_test_reg(hw, PPE_TBL_PORT_BRIDGE, p);
		KUNIT_EXPECT_TRUE(test, bridge & PPE_BRIDGE_TX_EN);
		KUNIT_EXPECT_FALSE(test, ppe_test_queues_closed(hw, &port->queues));
		ppe_entry_get(hw->ppe, AC_UNI, port->queues.set.first, ac_uni, &ac);
		ceiling = clamp_t(unsigned int, mode[i].speed * 625 / 256,
				  2 * DIV_ROUND_UP(1522, 256),
				  hw->ppe->soc->queue_ceiling);
		KUNIT_EXPECT_EQ(test, ac.ceiling, ceiling);

		ppe_test_no_link(hw, p);
		KUNIT_EXPECT_FALSE(test, ppe_test_reg(hw, PPE_TBL_PORT_BRIDGE, p) &
					 PPE_BRIDGE_TX_EN);
		KUNIT_EXPECT_TRUE(test, ppe_test_queues_closed(hw, &port->queues));
		KUNIT_EXPECT_EQ(test, port->speed, 0);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(!ppe_test_reg(hw, PPE_TBL_BM_FC_MODE,
								    7 + p)));
		if (mode[i].xgmac)
			KUNIT_EXPECT_FALSE(test, ppe_test_reg(hw, PPE_TBL_XGMAC_TX_CONF,
							      p - 5) & PPE_XGMAC_TX_EN);
		else
			KUNIT_EXPECT_FALSE(test, ppe_test_reg(hw, PPE_TBL_GMAC_ENABLE,
							      p - 1) &
						 (PPE_GMAC_RX_EN | PPE_GMAC_TX_EN));
	}

	for (p = 2; p <= hw->ppe->soc->gmacs; p++)
		ppe_test_close(hw->ppe->ports[p]);
	KUNIT_EXPECT_EQ(test, hw->ppe->edma->users, 0);
	KUNIT_EXPECT_EQ(test, ppe_tbl_verify(hw->ppe, NULL), 0);
}

/* A speed that no MAC has: what is written is one it has. */
static void ppe_test_link_unknown(struct kunit *test)
{
	static const int speeds[] = { SPEED_UNKNOWN, 14000 };
	static const u8 ports[] = { 2, 5, 6 };
	struct ppe_test_hw *hw = test->priv;
	unsigned int i, j, p;
	u32 val;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	for (i = 0; i < ARRAY_SIZE(ports); i++) {
		struct ppe_port *port;
		struct net_device *dev;

		p = ports[i];
		if (p > hw->soc->gmacs)
			continue;
		dev = ppe_test_open(hw, p);
		port = netdev_priv(dev);
		for (j = 0; j < ARRAY_SIZE(speeds); j++) {
			ppe_test_link(hw, p, speeds[j], DUPLEX_FULL, 0);
			if (port->xgmac) {
				val = ppe_test_reg(hw, PPE_TBL_XGMAC_TX_CONF, p - 5);
				KUNIT_EXPECT_EQ(test, FIELD_GET(PPE_XGMAC_SPEED, val),
						PPE_XGMAC_SPEED_1000);
			} else {
				val = ppe_test_reg(hw, PPE_TBL_GMAC_SPEED, p - 1);
				KUNIT_EXPECT_LE(test, val & PPE_GMAC_SPEED, 2);
			}
			KUNIT_EXPECT_EQ(test, ppe_model_sends(hw->m, p), p);
		}
		ppe_test_close(dev);
	}
}

/* A port with a PHY: autonegotiation, EEE, and the link that never comes */
static void ppe_test_phy(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ethtool_link_ksettings ks = {};
	struct ethtool_keee eee = {};
	const struct ethtool_ops *ops;
	struct net_device *dev;
	struct mii_ioctl_data *mii;
	struct ppe_port *port;
	struct ifreq ifr = {};
	u32 lpi;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	hw->phy[MII_BMSR] = BMSR_LSTATUS;
	dev = ppe_test_open(hw, 1);
	ops = dev->ethtool_ops;
	port = netdev_priv(dev);
	KUNIT_ASSERT_TRUE(test, ppe_test_wait(netif_carrier_ok(dev)));
	KUNIT_EXPECT_EQ(test, port->speed, SPEED_1000);

	rtnl_lock();
	KUNIT_EXPECT_EQ(test, ops->get_link_ksettings(dev, &ks), 0);
	KUNIT_EXPECT_EQ(test, ks.base.speed, SPEED_1000);
	KUNIT_EXPECT_EQ(test, ops->get_eee(dev, &eee), 0);
	KUNIT_EXPECT_TRUE(test, eee.eee_enabled);
	KUNIT_EXPECT_TRUE(test, eee.eee_active);
	rtnl_unlock();

	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_reg(hw, PPE_TBL_LPI_ENABLE, 0) &
					      BIT(0)));
	KUNIT_EXPECT_EQ(test, ppe_test_reg(hw, PPE_TBL_LPI_1US, 0), 300);
	lpi = ppe_test_reg(hw, PPE_TBL_LPI_TIMER, 0);
	KUNIT_EXPECT_EQ(test, FIELD_GET(PPE_LPI_WAKE, lpi), 32);
	KUNIT_EXPECT_EQ(test, FIELD_GET(PPE_LPI_SLEEP, lpi), 256);

	rtnl_lock();
	eee.tx_lpi_timer = 100000;
	KUNIT_EXPECT_EQ(test, ops->set_eee(dev, &eee), 0);
	rtnl_unlock();
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(FIELD_GET(PPE_LPI_SLEEP,
							ppe_test_reg(hw, PPE_TBL_LPI_TIMER,
								     0)) == 0xffff));
	rtnl_lock();
	eee.eee_enabled = false;
	KUNIT_EXPECT_EQ(test, ops->set_eee(dev, &eee), 0);
	rtnl_unlock();
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(!(ppe_test_reg(hw, PPE_TBL_LPI_ENABLE, 0) &
						BIT(0))));

	rtnl_lock();
	mii = if_mii(&ifr);
	KUNIT_EXPECT_EQ(test, dev->netdev_ops->ndo_eth_ioctl(dev, &ifr, SIOCGMIIPHY),
			0);
	mii->reg_num = MII_PHYSID1;
	KUNIT_EXPECT_EQ(test, dev->netdev_ops->ndo_eth_ioctl(dev, &ifr, SIOCGMIIREG),
			0);
	KUNIT_EXPECT_EQ(test, mii->val_out, 0x1234);
	KUNIT_EXPECT_EQ(test, ops->nway_reset(dev), 0);
	rtnl_unlock();

	hw->phy[MII_BMSR] = 0;
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(!netif_carrier_ok(dev)));
	ppe_test_close(dev);
}

/*
 * A port asks its link partner for pause frames only when it is told to, and
 * then uses them. On a fixed link the device tree decides.
 */
static void ppe_test_pause(struct kunit *test)
{
	struct ethtool_pauseparam pause = { .autoneg = 1 };
	struct ppe_test_hw *hw = test->priv;
	const u32 fc = PPE_GMAC_TX_FC | PPE_GMAC_RX_FC;
	const u16 adv = ADVERTISE_PAUSE_CAP | ADVERTISE_PAUSE_ASYM;
	const struct ethtool_ops *ops;
	struct net_device *dev;
	unsigned int i, fixed = 0;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	rtnl_lock();
	for (i = 1; i <= hw->ppe->soc->gmacs; i++) {
		struct ethtool_link_ksettings ks = {};
		const unsigned long *says;

		dev = hw->ppe->ports[i];
		ops = dev->ethtool_ops;
		KUNIT_EXPECT_EQ(test, ops->get_link_ksettings(dev, &ks), 0);
		if (ops->set_pauseparam(dev, &pause) == -EOPNOTSUPP) {
			fixed++;
			continue;
		}
		says = ks.link_modes.advertising;
		KUNIT_EXPECT_FALSE_MSG(test, linkmode_test_bit(ETHTOOL_LINK_MODE_Pause_BIT, says),
				       "port %u", i);
		KUNIT_EXPECT_FALSE_MSG(test,
				       linkmode_test_bit(ETHTOOL_LINK_MODE_Asym_Pause_BIT, says),
				       "port %u", i);
	}
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, fixed, 1);

	hw->phy[MII_BMSR] = BMSR_LSTATUS;
	dev = ppe_test_open(hw, 1);
	ops = dev->ethtool_ops;
	KUNIT_ASSERT_TRUE(test, ppe_test_wait(netif_carrier_ok(dev)));
	KUNIT_ASSERT_TRUE(test, ppe_test_wait(ppe_test_mac_on(hw, 1)));
	KUNIT_EXPECT_EQ(test, hw->phy[MII_ADVERTISE] & adv, 0);
	KUNIT_EXPECT_EQ(test, ppe_test_reg(hw, PPE_TBL_GMAC_ENABLE, 0) & fc, 0);
	KUNIT_EXPECT_EQ(test, ppe_test_reg(hw, PPE_TBL_BM_FC_MODE, 8), 0);

	for (i = 0; i < 2; i++) {
		pause.rx_pause = !i;
		pause.tx_pause = !i;
		rtnl_lock();
		KUNIT_EXPECT_EQ(test, ops->set_pauseparam(dev, &pause), 0);
		rtnl_unlock();
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_reg(hw, PPE_TBL_BM_FC_MODE,
								   8) == !i));
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(netif_carrier_ok(dev)));
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_mac_on(hw, 1)));
		KUNIT_EXPECT_EQ(test, hw->phy[MII_ADVERTISE] & ADVERTISE_PAUSE_CAP,
				i ? 0 : ADVERTISE_PAUSE_CAP);
		KUNIT_EXPECT_EQ(test, ppe_test_reg(hw, PPE_TBL_GMAC_ENABLE, 0) & fc,
				i ? 0 : fc);
	}

	hw->phy[MII_BMSR] = 0;
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(!netif_carrier_ok(dev)));
	ppe_test_close(dev);

	dev = ppe_test_open(hw, 4);
	KUNIT_ASSERT_TRUE(test, ppe_test_wait(ppe_test_mac_on(hw, 4)));
	KUNIT_EXPECT_EQ(test, ppe_test_reg(hw, PPE_TBL_GMAC_ENABLE, 3) & fc, fc);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_reg(hw, PPE_TBL_BM_FC_MODE, 11)));
	ppe_test_close(dev);
}

/*
 * Counters: every one of both MACs, wrapping, across a change of the MAC and a
 * reset
 */
static u64 ppe_test_stat(struct kunit *test, const char *names, unsigned int n,
			 const u64 *data, const char *name)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		if (!strncmp(names + i * ETH_GSTRING_LEN, name, ETH_GSTRING_LEN))
			return data[i];
	KUNIT_FAIL(test, "there is no %s", name);

	return 0;
}

static void ppe_test_counters(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct rtnl_link_stats64 s = {};
	const struct ethtool_ops *ops;
	struct net_device *dev;
	unsigned int i, n;
	struct ppe_port *port;
	struct ppe_rxq *q;
	u64 *data, sum;
	char *names;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dev = hw->ppe->ports[2];
	port = netdev_priv(dev);
	ops = dev->ethtool_ops;
	n = ops->get_sset_count(dev, ETH_SS_STATS);
	KUNIT_ASSERT_GT(test, n, PPE_MIB_COUNT);
	KUNIT_EXPECT_EQ(test, ops->get_sset_count(dev, ETH_SS_TEST), -EOPNOTSUPP);
	names = kunit_kcalloc(test, n, ETH_GSTRING_LEN, GFP_KERNEL);
	data = kunit_kcalloc(test, n, sizeof(*data), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, names);
	KUNIT_ASSERT_NOT_NULL(test, data);
	ops->get_strings(dev, ETH_SS_STATS, names);
	ops->get_strings(dev, ETH_SS_TEST, NULL);
	for (i = 0; i < n; i++)
		KUNIT_EXPECT_NE_MSG(test, names[i * ETH_GSTRING_LEN], 0, "%u", i);

	/* Each counter of the slower MAC by its place, one word or two */
	for (i = 0x40; i <= 0xf0; i += 4)
		ppe_model_poke(hw->m, PPE_GMAC_MIB(2, i), 0xfffffff0);
	ops->get_ethtool_stats(dev, NULL, data);
	for (i = 0x40; i <= 0xf0; i += 4)
		ppe_model_poke(hw->m, PPE_GMAC_MIB(2, i), i);
	ops->get_ethtool_stats(dev, NULL, data);
	KUNIT_EXPECT_EQ(test, data[PPE_MIB_RX_BROADCAST], 0x100000000ULL + 0x40);
	KUNIT_EXPECT_EQ(test, data[PPE_MIB_RX_UNICAST], 0x100000000ULL + 0x94);
	KUNIT_EXPECT_EQ(test, data[PPE_MIB_TX_UNICAST], 0x100000000ULL + 0xf0);
	KUNIT_EXPECT_EQ(test, data[PPE_MIB_RX_BYTES], 0x0000008800000084ULL);
	KUNIT_EXPECT_EQ(test, data[PPE_MIB_TX_BYTES], 0x000000d0000000ccULL);

	dev->netdev_ops->ndo_get_stats64(dev, &s);
	KUNIT_EXPECT_EQ(test, s.rx_packets, data[PPE_MIB_RX_UNICAST] +
			data[PPE_MIB_RX_MULTICAST] + data[PPE_MIB_RX_BROADCAST]);
	KUNIT_EXPECT_EQ(test, s.tx_packets, data[PPE_MIB_TX_UNICAST] +
			data[PPE_MIB_TX_MULTICAST] + data[PPE_MIB_TX_BROADCAST]);
	/* if_link.h: without the FCS, which the MAC counts */
	KUNIT_EXPECT_EQ(test, s.rx_bytes, data[PPE_MIB_RX_BYTES] - s.rx_packets * ETH_FCS_LEN);
	KUNIT_EXPECT_EQ(test, s.tx_bytes, data[PPE_MIB_TX_BYTES] - s.tx_packets * ETH_FCS_LEN);
	KUNIT_EXPECT_EQ(test, s.collisions, data[PPE_MIB_TX_COLLISIONS]);
	KUNIT_EXPECT_EQ(test, s.rx_errors, s.rx_crc_errors + s.rx_frame_errors +
			s.rx_length_errors);
	KUNIT_EXPECT_EQ(test, s.tx_errors, s.tx_fifo_errors + s.tx_aborted_errors +
			s.tx_window_errors);

	/* What the rings count: this port's to send, and all to receive */
	for (i = 0; i < port->num_txq; i++) {
		port->txq[i]->errors = 1 + i;
		port->txq[i]->resync = 10 + i;
	}
	for (i = 0, sum = 0; i < PPE_RX_RINGS; i++) {
		q = &hw->ppe->edma->rxq[i];
		q->no_buf = 100 + i;
		q->no_skb = 200 + i;
		q->no_port = 300 + i;
		q->no_frame = 400 + i;
		q->lost_buf = 500 + i;
		q->bad_buf = 600 + i;
		q->no_flow = 700 + i;
		q->flooded = 800 + i;
		q->back.packets = 900 + i;
		sum += i;
	}
	hw->ppe->edma->txq[PPE_LANE_RING]->marked = 5;
	hw->ppe->edma->txq[PPE_LANE_RING]->dropped = 6;
	/* Two of the port, one of another, and one that somebody has entered */
	for (i = 0; i < 4; i++) {
		struct ppe_fdb e = {
			.valid = 1, .mac = 0x020000001000 + i, .vsi = 1, .dst_type = PPE_DST_PORT,
			.dst = i == 2 ? 3 : 2, .age = i == 3 ? PPE_FDB_AGE_STATIC : 1,
		};

		ppe_pack_fdb(hw->m->fdb[i], &e);
	}
	ops->get_ethtool_stats(dev, NULL, data);
	i = port->num_txq * (port->num_txq - 1) / 2;
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "tx_ring_error"),
			port->num_txq + i);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "tx_ring_resync"),
			10 * port->num_txq + i);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "host_rx_no_buffer"),
			100 * PPE_RX_RINGS + sum);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "host_rx_no_skb"),
			200 * PPE_RX_RINGS + sum);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "host_rx_no_port"),
			300 * PPE_RX_RINGS + sum);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "host_rx_incomplete"),
			400 * PPE_RX_RINGS + sum);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "host_rx_lost_buffer"),
			500 * PPE_RX_RINGS + sum);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "host_rx_bad_buffer"),
			600 * PPE_RX_RINGS + sum);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "host_rx_no_flow"),
			700 * PPE_RX_RINGS + sum);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "wifi_rx_flooded"),
			800 * PPE_RX_RINGS + sum);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "wifi_rx_returned"),
			900 * PPE_RX_RINGS + sum);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "wifi_rx_ecn_marked"), 5);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "wifi_rx_aqm_dropped"), 6);
	KUNIT_EXPECT_EQ(test, ppe_test_stat(test, names, n, data, "learned_addresses"), 2);
	memset(hw->m->fdb, 0, 4 * sizeof(hw->m->fdb[0]));

	/* A reset of the MAC takes the counters, and the sums stay. */
	ppe_test_open(hw, 2);
	ppe_test_link(hw, 2, SPEED_1000, DUPLEX_FULL, 0);
	ppe_model_poke(hw->m, PPE_GMAC_MIB(2, 0x94), 5);
	sum = data[PPE_MIB_RX_UNICAST];
	ops->get_ethtool_stats(dev, NULL, data);
	KUNIT_EXPECT_EQ(test, data[PPE_MIB_RX_UNICAST], sum + 5);

	/* The switch's own drops, and those of the port's queues */
	*ppe_model_entry(hw->m, PPE_TBL_PRX_DROP_CNT, 2) = 3;
	*ppe_model_entry(hw->m, PPE_TBL_PORT_TX_DROP_CNT, 2) = 4;
	*ppe_model_entry(hw->m, PPE_TBL_UNI_DROP_CNT, port->queues.set.first * 6 + 7) = 6;
	*ppe_model_entry(hw->m, PPE_TBL_MUL_DROP_CNT, 2 * 256 + 5) = 10;
	dev->netdev_ops->ndo_get_stats64(dev, &s);
	KUNIT_EXPECT_EQ(test, s.rx_dropped, 3);
	KUNIT_EXPECT_EQ(test, s.tx_dropped, 4 + 6 + 10);
	ppe_test_close(dev);

	/* Port 5 changes to its other MAC and keeps what the first one counted. */
	dev = ppe_test_open(hw, 5);
	ppe_model_poke(hw->m, PPE_GMAC_MIB(5, 0x94), 7);
	ops->get_ethtool_stats(dev, NULL, data);
	KUNIT_EXPECT_EQ(test, data[PPE_MIB_RX_UNICAST], 7);
	ppe_test_link(hw, 5, SPEED_10000, DUPLEX_FULL, 0);
	for (i = 0x814; i <= 0x9a8; i += 4)
		ppe_model_poke(hw->m, PPE_XGMAC_MIB(5, i), i);
	ops->get_ethtool_stats(dev, NULL, data);
	KUNIT_EXPECT_EQ(test, data[PPE_MIB_RX_UNICAST], 7 + 0x0000097400000970ULL);
	KUNIT_EXPECT_EQ(test, data[PPE_MIB_TX_BYTES], 0x0000081800000814ULL);
	KUNIT_EXPECT_EQ(test, data[PPE_MIB_RX_RUNT], 0x938);
	KUNIT_EXPECT_EQ(test, data[PPE_MIB_TX_COLLISIONS], 0);
	ppe_test_close(dev);
}

/* The groups with standard names, for both MACs */
static void ppe_test_groups(struct kunit *test)
{
	const struct ethtool_rmon_hist_range *ranges;
	struct ppe_test_hw *hw = test->priv;
	unsigned int p, i;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	for (p = 2; p <= hw->ppe->soc->gmacs; p += 3) {
		struct net_device *dev = ppe_test_open(hw, p);
		const struct ethtool_ops *ops = dev->ethtool_ops;
		struct ethtool_eth_mac_stats mac;
		struct ethtool_eth_ctrl_stats ctrl;
		struct ethtool_pause_stats pause;
		struct ethtool_rmon_stats rmon;
		struct ppe_port *port = netdev_priv(dev);
		u64 sum = 0;
		const u64 *m = port->mib.total;

		ppe_test_link(hw, p, SPEED_1000, DUPLEX_FULL, 0);
		for (i = 0x40; i <= 0xf0; i += 4)
			ppe_model_poke(hw->m, PPE_GMAC_MIB(p, i), i);
		for (i = 0x814; port->xgmac && i <= 0x9a8; i += 4)
			ppe_model_poke(hw->m, PPE_XGMAC_MIB(p, i), i);

		memset(&mac, 0xff, sizeof(mac));
		memset(&ctrl, 0xff, sizeof(ctrl));
		memset(&pause, 0xff, sizeof(pause));
		memset(&rmon, 0xff, sizeof(rmon));
		ops->get_eth_mac_stats(dev, &mac);
		ops->get_eth_ctrl_stats(dev, &ctrl);
		ops->get_pause_stats(dev, &pause);
		ops->get_rmon_stats(dev, &rmon, &ranges);

		KUNIT_EXPECT_EQ(test, mac.FramesReceivedOK, m[PPE_MIB_RX_UNICAST] +
				m[PPE_MIB_RX_MULTICAST] + m[PPE_MIB_RX_BROADCAST]);
		KUNIT_EXPECT_EQ(test, mac.OctetsTransmittedOK, m[PPE_MIB_TX_BYTES]);
		KUNIT_EXPECT_EQ(test, mac.SingleCollisionFrames, port->xgmac ?
				ETHTOOL_STAT_NOT_SET : m[PPE_MIB_TX_SINGLE_COLLISION]);
		KUNIT_EXPECT_EQ(test, ctrl.MACControlFramesReceived,
				m[PPE_MIB_RX_PAUSE]);
		KUNIT_EXPECT_EQ(test, ctrl.MACControlFramesTransmitted,
				m[PPE_MIB_TX_PAUSE]);
		KUNIT_EXPECT_EQ(test, pause.rx_pause_frames, m[PPE_MIB_RX_PAUSE]);
		KUNIT_EXPECT_EQ(test, pause.tx_pause_frames, m[PPE_MIB_TX_PAUSE]);
		for (i = 0; ranges[i].high; i++)
			sum += rmon.hist[i];
		KUNIT_EXPECT_EQ(test, i, 6);
		KUNIT_EXPECT_EQ(test, sum, m[PPE_MIB_RX_64] + m[PPE_MIB_RX_127] +
				m[PPE_MIB_RX_255] + m[PPE_MIB_RX_511] +
				m[PPE_MIB_RX_1023] + m[PPE_MIB_RX_1518] +
				m[PPE_MIB_RX_MAX]);
		KUNIT_EXPECT_EQ(test, rmon.hist_tx[5], m[PPE_MIB_TX_1518] +
				m[PPE_MIB_TX_MAX]);
		KUNIT_EXPECT_EQ(test, rmon.hist[6], ETHTOOL_STAT_NOT_SET);
		ppe_test_close(dev);
	}
}

static void ppe_test_rings(struct kunit *test)
{
	static const struct {
		u32 rx, tx;
		int ret;
	} size[] = {
		{ 256, 512, 0 }, { 512, 512, 0 }, { 512, 1024, 0 }, { 4096, 4096, 0 },
		{ 256, 256, 0 }, { 128, 512, -EINVAL }, { 512, 128, -EINVAL },
		{ 384, 512, -EINVAL }, { 512, 768, -EINVAL },
	};
	struct ppe_test_hw *hw = test->priv;
	struct ethtool_ringparam r = {};
	const struct ethtool_ops *ops;
	struct net_device *dev;
	unsigned int i, up;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dev = hw->ppe->ports[2];
	ops = dev->ethtool_ops;

	for (up = 0; up < 2; up++) {
		if (up)
			ppe_test_open(hw, 2);
		for (i = 0; i < ARRAY_SIZE(size); i++) {
			unsigned int before = hw->m->edma.resets;
			struct ethtool_ringparam was = {};
			struct netlink_ext_ack ack = {};
			bool same;

			ops->get_ringparam(dev, &was, NULL, NULL);
			same = was.rx_pending == size[i].rx &&
			       was.tx_pending == size[i].tx;
			r.rx_pending = size[i].rx;
			r.tx_pending = size[i].tx;
			rtnl_lock();
			KUNIT_EXPECT_EQ(test, ops->set_ringparam(dev, &r, NULL, &ack),
					size[i].ret);
			rtnl_unlock();
			KUNIT_EXPECT_EQ(test, !!ack._msg, !!size[i].ret);
			KUNIT_EXPECT_EQ(test, hw->m->edma.resets > before,
					up && !same && !size[i].ret);
			ops->get_ringparam(dev, &r, NULL, NULL);
			KUNIT_EXPECT_EQ(test, r.rx_pending,
					size[i].ret ? was.rx_pending : size[i].rx);
			KUNIT_EXPECT_EQ(test, r.tx_pending,
					size[i].ret ? was.tx_pending : size[i].tx);
			KUNIT_EXPECT_EQ(test, r.rx_max_pending, PPE_RING_MAX);
			KUNIT_EXPECT_EQ(test, r.tx_max_pending, PPE_RING_MAX);
		}
	}
	ppe_test_close(dev);
}

static void ppe_test_coalesce(struct kunit *test)
{
	static const struct {
		u32 usecs, frames;
		int ret;
	} c[] = {
		{ 30, 32, 0 }, { 0, 1, 0 }, { 1000, 65536, 0 }, { 27961, 2, 0 },
		{ 0, 2, -EINVAL }, { 10, 0, -EINVAL }, { 10, 65537, -EINVAL },
		{ 27962, 2, -EINVAL }, { U32_MAX, 2, -EINVAL },
	};
	struct ppe_test_hw *hw = test->priv;
	const struct ethtool_ops *ops;
	struct net_device *dev;
	unsigned int i, up;
	u32 txint, reg;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dev = hw->ppe->ports[2];
	ops = dev->ethtool_ops;
	txint = hw->ppe->soc->edma.txint + 0x1000;

	for (up = 0; up < 2; up++) {
		if (up)
			ppe_test_open(hw, 2);
		for (i = 0; i < ARRAY_SIZE(c) * 2; i++) {
			const typeof(c[0]) *v = &c[i / 2];
			struct ethtool_coalesce ec = {
				.rx_coalesce_usecs = 30,
				.rx_max_coalesced_frames = 32,
				.tx_coalesce_usecs = 100,
				.tx_max_coalesced_frames = 32,
			};
			struct netlink_ext_ack ack = {};

			if (i % 2) {
				ec.tx_coalesce_usecs = v->usecs;
				ec.tx_max_coalesced_frames = v->frames;
			} else {
				ec.rx_coalesce_usecs = v->usecs;
				ec.rx_max_coalesced_frames = v->frames;
			}
			KUNIT_EXPECT_EQ_MSG(test, ops->set_coalesce(dev, &ec, NULL, &ack),
					    v->ret, "%u us %u", v->usecs, v->frames);
			if (v->ret)
				continue;

			memset(&ec, 0, sizeof(ec));
			ops->get_coalesce(dev, &ec, NULL, NULL);
			KUNIT_EXPECT_EQ(test, i % 2 ? ec.tx_coalesce_usecs :
						      ec.rx_coalesce_usecs, v->usecs);
			KUNIT_EXPECT_EQ(test, i % 2 ? ec.tx_max_coalesced_frames :
						      ec.rx_max_coalesced_frames,
					v->frames);
			if (!up)
				continue;
			/* A tick is 128 clocks of 300 MHz. */
			reg = i % 2 ? txint : EDMA_RXDESC_INT(15);
			KUNIT_EXPECT_EQ(test, ppe_rd(hw->ppe, reg + EDMA_INT_TIMER),
					DIV_ROUND_CLOSEST(v->usecs * 300, 128));
			reg = i % 2 ? hw->ppe->soc->edma.txcmpl + 0x1000 + EDMA_TXCMPL_UGT :
				      EDMA_RXDESC(15) + EDMA_RXDESC_UGT;
			KUNIT_EXPECT_EQ(test, ppe_rd(hw->ppe, reg), v->frames - 1);
		}
	}
	ppe_test_close(dev);
}

static void ppe_test_moderation(struct ppe_test_hw *hw, const struct ppe_rxq *q, u32 usecs,
				u32 frames)
{
	KUNIT_EXPECT_EQ_MSG(hw->test, ppe_rd(hw->ppe, EDMA_RXDESC_INT(q->desc_id) + EDMA_INT_TIMER),
			    DIV_ROUND_CLOSEST(usecs * 300, 128), "ring %u, %u us", q->idx, usecs);
	KUNIT_EXPECT_EQ_MSG(hw->test, ppe_rd(hw->ppe, EDMA_RXDESC(q->desc_id) + EDMA_RXDESC_UGT),
			    frames - 1, "ring %u, %u us", q->idx, usecs);
}

/* Lines of the kernel's log about a port whose addresses are too many */
static unsigned int ppe_test_full_said(const struct net_device *dev)
{
	struct kmsg_dump_iter iter;
	unsigned int n = 0;
	char line[256];
	size_t len;

	kmsg_dump_rewind(&iter);
	while (kmsg_dump_get_line(&iter, false, line, sizeof(line) - 1, &len)) {
		line[len] = '\0';
		n += strstr(line, "no more are learned") && strstr(line, dev->name);
	}

	return n;
}

/*
 * When the switch learns no more addresses behind a port it is said once, and once more if it
 * comes to that again after there was room.
 */
static void ppe_test_learned(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_port *port[2];
	unsigned int i, step, max, said;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	for (i = 0; i < 2; i++)
		port[i] = netdev_priv(hw->ppe->ports[2 + i]);
	/* The driver looks from time to time, and here only when it is asked to. */
	cancel_delayed_work_sync(&hw->ppe->mib_work);
	max = ppe_test_reg(hw, PPE_TBL_LEARN_LIMIT, 2);
	KUNIT_EXPECT_TRUE(test, max & PPE_LEARN_LIMIT_EN);
	max = FIELD_GET(PPE_LEARN_LIMIT, max);
	KUNIT_ASSERT_LT(test, max, PPE_FDB_ENTRIES);

	said = ppe_test_full_said(port[0]->dev);
	for (i = 0; i < max; i++) {
		struct ppe_fdb e = {
			.valid = 1, .mac = 0x020000001000 + i, .vsi = 1, .dst_type = PPE_DST_PORT,
			.dst = 2, .age = 1,
		};

		ppe_pack_fdb(hw->m->fdb[i], &e);
	}
	for (step = 0; step < 6; step++) {
		/* One less, and one more again */
		if (step == 0 || step == 3)
			hw->m->fdb[max - 1][1] &= ~PPE_MODEL_FDB_VALID;
		else
			hw->m->fdb[max - 1][1] |= PPE_MODEL_FDB_VALID;
		ppe_port_learned_check(port[0]);
		ppe_port_learned_check(port[1]);
		KUNIT_EXPECT_EQ(test, ppe_port_learned(port[0]), max - (step == 0 || step == 3));
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_full_said(port[0]->dev) - said,
				    !step ? 0 : step < 4 ? 1 : 2, "step %u", step);
		KUNIT_EXPECT_EQ(test, ppe_test_full_said(port[1]->dev), 0);
	}
	memset(hw->m->fdb, 0, max * sizeof(hw->m->fdb[0]));
}

/*
 * Each ring chooses one of five times by what it receives. With a quarter of it filled it
 * has its interrupt at once.
 */
static void ppe_test_adaptive(struct kunit *test)
{
	static const u16 usecs[] = { 8, 64, 128, 256, 512 };
	struct ppe_test_hw *hw = test->priv;
	struct ethtool_coalesce ec = {};
	struct netlink_ext_ack ack = {};
	const struct ethtool_ops *ops;
	struct net_device *dev;
	struct ppe_rxq *q;
	unsigned int i;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dev = ppe_test_open(hw, 2);
	ops = dev->ethtool_ops;
	ops->get_coalesce(dev, &ec, NULL, NULL);
	KUNIT_EXPECT_TRUE(test, ec.use_adaptive_rx_coalesce);
	for (i = 0; i < PPE_RX_RINGS * ARRAY_SIZE(usecs); i++) {
		q = &hw->ppe->edma->rxq[i % PPE_RX_RINGS];
		q->dim.state = DIM_APPLY_NEW_PROFILE;
		q->dim.profile_ix = i / PPE_RX_RINGS;
		schedule_work(&q->dim.work);
		flush_work(&q->dim.work);
		KUNIT_EXPECT_EQ(test, q->dim.state, DIM_START_MEASURE);
		ppe_test_moderation(hw, q, usecs[i / PPE_RX_RINGS], q->ring.size / 4);
	}

	for (i = 0; i < PPE_RX_RINGS; i++)
		hw->ppe->edma->rxq[i].dim.profile_ix = i;
	ec.use_adaptive_rx_coalesce = false;
	ec.rx_coalesce_usecs = 40;
	ec.rx_max_coalesced_frames = 20;
	KUNIT_EXPECT_EQ(test, ops->set_coalesce(dev, &ec, NULL, &ack), 0);
	for (i = 0; i < PPE_RX_RINGS; i++)
		ppe_test_moderation(hw, &hw->ppe->edma->rxq[i], 40, 20);
	ec.use_adaptive_rx_coalesce = true;
	KUNIT_EXPECT_EQ(test, ops->set_coalesce(dev, &ec, NULL, &ack), 0);
	for (i = 0; i < PPE_RX_RINGS; i++) {
		q = &hw->ppe->edma->rxq[i];
		ppe_test_moderation(hw, q, usecs[i], q->ring.size / 4);
	}
	ppe_test_close(dev);
}

/* The ring a frame for the host goes to, as the switch would find it */
static unsigned int ppe_test_host_ring(struct ppe_test_hw *hw, u32 idx, u8 hash,
				       u8 prio)
{
	u32 map = ppe_test_reg(hw, PPE_TBL_UCAST_MAP, idx);
	unsigned int queue = FIELD_GET(PPE_UCAST_QUEUE, map);
	unsigned int profile = FIELD_GET(PPE_UCAST_PROFILE, map);

	queue += ppe_test_reg(hw, PPE_TBL_UCAST_PRI_MAP, profile * 16 + prio);
	queue += ppe_test_reg(hw, PPE_TBL_UCAST_HASH_MAP, profile * 256 + hash);

	return 15 - (ppe_rd(hw->ppe, EDMA_QUEUE_RING(queue)) >>
		     EDMA_QUEUE_RING_SHIFT(queue) & 0xf);
}

static void ppe_test_rss(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ethtool_rxfh_param p = {};
	struct netlink_ext_ack ack = {};
	struct ethtool_channels ch = {};
	const struct ethtool_ops *ops;
	unsigned int i, n, prio, ring;
	struct net_device *dev;
	u32 *indir;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dev = ppe_test_open(hw, 2);
	ops = dev->ethtool_ops;
	indir = kunit_kcalloc(test, PPE_RX_TABLE, sizeof(*indir), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, indir);
	KUNIT_ASSERT_EQ(test, ops->get_rxfh_indir_size(dev), PPE_RX_TABLE);

	/* Channels: the table follows their number, on every port. */
	rtnl_lock();
	for (n = 4; n; n--) {
		ops->get_channels(dev, &ch);
		KUNIT_EXPECT_EQ(test, ch.max_rx, 4);
		KUNIT_EXPECT_EQ(test, ch.max_tx, 4);
		ch.rx_count = n;
		ch.tx_count = n;
		netdev_lock_ops(dev);
		KUNIT_EXPECT_EQ(test, ops->set_channels(dev, &ch), 0);
		netdev_unlock_ops(dev);
		KUNIT_EXPECT_EQ(test, dev->real_num_tx_queues, n);
		KUNIT_EXPECT_EQ(test, hw->ppe->ports[1]->real_num_rx_queues, n);
		KUNIT_EXPECT_EQ(test, hw->ppe->ports[1]->real_num_tx_queues, 4);
		KUNIT_EXPECT_EQ(test, ops->get_rx_ring_count(dev), n);
		for (i = 0; i < 256; i++)
			KUNIT_EXPECT_EQ(test, ppe_test_host_ring(hw,
								 PPE_UCAST_BY_PORT(0, 0),
								 i, i % 16), i % n);
	}
	ch.rx_count = 0;
	KUNIT_EXPECT_EQ(test, ops->set_channels(dev, &ch), -EINVAL);
	ch.rx_count = 4;
	ch.tx_count = 0;
	KUNIT_EXPECT_EQ(test, ops->set_channels(dev, &ch), -EINVAL);
	ch.tx_count = 4;
	KUNIT_EXPECT_EQ(test, ops->set_channels(dev, &ch), 0);
	rtnl_unlock();

	/* A table of the administrator's, used for every way to the host */
	for (n = 0; n < 3; n++) {
		p.indir = indir;
		for (i = 0; i < PPE_RX_TABLE; i++)
			indir[i] = (i / (n + 1) + n) % 4;
		KUNIT_EXPECT_EQ(test, ops->set_rxfh(dev, &p, &ack), 0);
		for (i = 0; i < 256; i++)
			for (prio = 0; prio < 16; prio += 5) {
				unsigned int want = (i / (n + 1) + n) % 4;

				ring = ppe_test_host_ring(hw, PPE_UCAST_BY_PORT(3, 0), i, prio);
				KUNIT_ASSERT_EQ(test, ring, want);
				ring = ppe_test_host_ring(hw, PPE_UCAST_BY_CODE(1, 200), i, prio);
				KUNIT_ASSERT_EQ(test, ring, want);
			}
		memset(indir, 0xff, PPE_RX_TABLE * sizeof(*indir));
		KUNIT_EXPECT_EQ(test, ops->get_rxfh(dev, &p), 0);
		for (i = 0; i < PPE_RX_TABLE; i++)
			KUNIT_ASSERT_EQ(test, indir[i], (i / (n + 1) + n) % 4);
		KUNIT_EXPECT_EQ(test, p.hfunc, ETH_RSS_HASH_UNKNOWN);
	}
	p.indir = NULL;
	KUNIT_EXPECT_EQ(test, ops->get_rxfh(dev, &p), 0);
	KUNIT_EXPECT_EQ(test, ops->set_rxfh(dev, &p, &ack), 0);
	p.hfunc = ETH_RSS_HASH_TOP;
	KUNIT_EXPECT_EQ(test, ops->set_rxfh(dev, &p, &ack), -EOPNOTSUPP);
	KUNIT_EXPECT_NOT_NULL(test, ack._msg);
	ack._msg = NULL;
	p.hfunc = ETH_RSS_HASH_NO_CHANGE;
	p.key = (u8 *)indir;
	KUNIT_EXPECT_EQ(test, ops->set_rxfh(dev, &p, &ack), -EOPNOTSUPP);
	KUNIT_EXPECT_NOT_NULL(test, ack._msg);

	/*
	 * The administrator's table survives a change of the channels. It names the last ring,
	 * so there can be none without that.
	 */
	rtnl_lock();
	for (n = 1; n < 5; n++) {
		ch.rx_count = n;
		ch.tx_count = 2;
		KUNIT_EXPECT_EQ(test, ops->set_channels(dev, &ch), n < 4 ? -EINVAL : 0);
		KUNIT_EXPECT_EQ(test, dev->real_num_rx_queues, 4);
		KUNIT_EXPECT_EQ(test, dev->real_num_tx_queues, n < 4 ? 4 : 2);
		for (i = 0; i < 256; i++)
			KUNIT_EXPECT_EQ(test, ppe_test_host_ring(hw, PPE_UCAST_BY_PORT(0, 0), i,
								 0), (i / 3 + 2) % 4);
	}

	/* One that names two rings stays also when there are more. */
	p.key = NULL;
	p.indir = indir;
	for (i = 0; i < PPE_RX_TABLE; i++)
		indir[i] = i / 3 % 2;
	KUNIT_EXPECT_EQ(test, ops->set_rxfh(dev, &p, &ack), 0);
	for (n = 2; n < 5; n++) {
		ch.rx_count = n;
		KUNIT_EXPECT_EQ(test, ops->set_channels(dev, &ch), 0);
		KUNIT_EXPECT_EQ(test, dev->real_num_rx_queues, n);
		for (i = 0; i < 256; i++)
			KUNIT_EXPECT_EQ(test, ppe_test_host_ring(hw, PPE_UCAST_BY_PORT(0, 0), i,
								 0), i / 3 % 2);
	}

	/* That of "ethtool -X default" follows the number again. */
	p.key = NULL;
	p.indir = indir;
	for (i = 0; i < PPE_RX_TABLE; i++)
		indir[i] = ethtool_rxfh_indir_default(i, 4);
	KUNIT_EXPECT_EQ(test, ops->set_rxfh(dev, &p, &ack), 0);
	for (n = 2; n < 5; n++) {
		ch.rx_count = n;
		KUNIT_EXPECT_EQ(test, ops->set_channels(dev, &ch), 0);
		KUNIT_EXPECT_EQ(test, dev->real_num_rx_queues, n);
		for (i = 0; i < 256; i++)
			KUNIT_EXPECT_EQ(test, ppe_test_host_ring(hw, PPE_UCAST_BY_PORT(0, 0), i,
								 0), i % n);
	}
	rtnl_unlock();
	ppe_test_close(dev);

	/* No port is open, and nothing can be on its way. */
	p.key = NULL;
	p.indir = indir;
	for (i = 0; i < PPE_RX_TABLE; i++)
		indir[i] = i % 3;
	KUNIT_EXPECT_EQ(test, ops->set_rxfh(dev, &p, &ack), 0);
	ppe_test_open(hw, 2);
	for (i = 0; i < PPE_RX_TABLE; i++)
		KUNIT_EXPECT_EQ(test, ppe_test_host_ring(hw, PPE_UCAST_BY_PORT(0, 0), i, 0), i % 3);
	ppe_test_close(dev);
}

/* All ports have the queues that the table uses, whatever fails on the way. */
static void ppe_test_channels_even(struct ppe_test_hw *hw, unsigned int num,
				   const char *what)
{
	unsigned int i;

	for (i = 1; i < PPE_PORTS; i++)
		if (hw->ppe->ports[i])
			KUNIT_EXPECT_EQ_MSG(hw->test,
					    hw->ppe->ports[i]->real_num_rx_queues,
					    num, "port %u %s", i, what);
	/* The RTNL is held, so no assertion may end the test here. */
	for (i = 0; i < PPE_RX_TABLE; i++)
		if (ppe_test_host_ring(hw, PPE_UCAST_BY_PORT(0, 0), i, 0) != i % num)
			break;
	KUNIT_EXPECT_EQ_MSG(hw->test, i, PPE_RX_TABLE, "%s", what);
}

static void ppe_test_channels_memory(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	const struct ethtool_ops *ops;
	unsigned int n, hits, failed = 0;
	struct ppe_test_fail fail;
	struct net_device *dev;
	int ret;

	/* One port is not there. */
	ppe_test_prop(test, ppe_test_node(hw, "ethernet-ports/ethernet-port@3"), "status",
		      "disabled", sizeof("disabled"));
	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dev = ppe_test_open(hw, 2);
	ops = dev->ethtool_ops;
	rtnl_lock();
	for (n = 0;; n++) {
		struct ethtool_channels ch = { .rx_count = 2, .tx_count = 2 };

		KUNIT_EXPECT_EQ(test, ops->set_channels(dev, &ch), 0);
		ppe_test_channels_even(hw, 2, "with two");
		ch.rx_count = 4;
		ch.tx_count = 4;
		ppe_test_fail_start(test, &fail, PPE_TEST_SLAB, false, n, 1);
		ret = ops->set_channels(dev, &ch);
		hits = ppe_test_fail_stop(&fail);
		ppe_test_channels_even(hw, ret ? 2 : 4, "after a try");
		KUNIT_EXPECT_EQ(test, dev->real_num_tx_queues, ret ? 2 : 4);
		KUNIT_EXPECT_EQ(test, ops->set_channels(dev, &ch), 0);
		ppe_test_channels_even(hw, 4, "with four");
		if (!hits)
			break;
		failed += !!ret;
		if (ret)
			KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
	}
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_GE(test, failed, 2 * (hw->soc->gmacs - 1));
	rtnl_unlock();
	ppe_test_close(dev);
	ppe_test_hw_remove(hw);
	ppe_test_props_back(hw);
}

/* The upper word of a counter changes between the two readings of the lower one. */
struct ppe_test_carry {
	struct ppe_model *m;
	u32 reg;
	unsigned int reads;
};

static bool ppe_test_carry(void *arg, u32 reg, u32 *val)
{
	struct ppe_test_carry *c = arg;

	/* The first reading of it is before 2^32 frames, the others after. */
	if (reg != c->reg)
		return false;
	*val = c->reads++ ? 1 : 0;

	return true;
}

static void ppe_test_counter_carry(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_carry c = {};
	struct rtnl_link_stats64 s = {};
	struct net_device *dev;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dev = ppe_test_open(hw, 2);
	c.reg = PPE_GMAC_MIB(2, 0x88);
	ppe_model_poke(hw->m, PPE_GMAC_MIB(2, 0x84), 0x10);
	hw->m->peek_arg = &c;
	/* As ppe_test_lie() */
	smp_store_release(&hw->m->peek, ppe_test_carry);
	dev->netdev_ops->ndo_get_stats64(dev, &s);
	ppe_test_lie(hw->m, NULL);
	KUNIT_EXPECT_EQ(test, c.reads, 4);
	KUNIT_EXPECT_EQ(test, s.rx_bytes, 0x100000010ULL);
	ppe_test_close(dev);
}

/*
 * Frames can come in by any of the 256 port numbers, not only by those of the ports. Each lets
 * the longest frame through and counts it, for the flow and for the domain.
 */
static void ppe_test_port_numbers(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_mru_mtu e;
	unsigned int i;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	KUNIT_EXPECT_EQ(test, hw->ppe->tbl[PPE_TBL_MRU_MTU].count, 256);
	for (i = 0; i < 256; i++) {
		ppe_unpack_mru_mtu(ppe_model_entry(hw->m, PPE_TBL_MRU_MTU, i), &e);
		KUNIT_EXPECT_GE_MSG(test, e.mru, ETH_FRAME_LEN, "number %u", i);
		KUNIT_EXPECT_GE_MSG(test, e.mtu, ETH_FRAME_LEN, "number %u", i);
		/* Those of the ports follow the MTU of the interface. */
		if (i >= PPE_PORTS) {
			KUNIT_EXPECT_EQ_MSG(test, e.mru, 12288, "number %u", i);
			KUNIT_EXPECT_EQ_MSG(test, e.mtu, 12288, "number %u", i);
		}
		KUNIT_EXPECT_EQ_MSG(test, e.mru_cmd, PPE_CMD_TO_CPU, "number %u", i);
		KUNIT_EXPECT_EQ_MSG(test, e.mtu_cmd, PPE_CMD_DROP, "number %u", i);
		KUNIT_EXPECT_EQ_MSG(test, e.rx_count, 1, "number %u", i);
		KUNIT_EXPECT_EQ_MSG(test, e.tx_count, 1, "number %u", i);
	}
}

static void ppe_test_misc_ops(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	const struct ethtool_ops *ops;
	struct ethtool_pauseparam pause = {};
	struct ethtool_wolinfo wol = {};
	struct ethtool_link_ksettings ks = {};
	struct ethtool_regs regs = {};
	struct net_device *dev;
	unsigned int before, i, len;
	struct ppe_test_fail fail;
	struct ppe_mru_mtu e;
	struct irq_desc *desc;
	u32 flags, *data;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dev = ppe_test_open(hw, 2);
	ops = dev->ethtool_ops;
	ppe_test_link(hw, 2, SPEED_1000, DUPLEX_FULL, 0);

	/* Registers: pairs of address and content */
	for (i = 1; i <= hw->ppe->soc->gmacs; i++) {
		struct net_device *d = hw->ppe->ports[i];

		len = ops->get_regs_len(d);
		KUNIT_ASSERT_GT(test, len, 0);
		data = kunit_kzalloc(test, len + 4, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, data);
		data[len / 4] = 0x12345678;
		ops->get_regs(d, &regs, data);
		KUNIT_EXPECT_EQ(test, data[len / 4], 0x12345678);
		KUNIT_EXPECT_NE(test, data[len / 4 - 2], 0);
		KUNIT_EXPECT_EQ(test, data[0], hw->ppe->tbl[PPE_TBL_GMAC_ENABLE].base +
				(i - 1) * hw->ppe->tbl[PPE_TBL_GMAC_ENABLE].stride);
	}
	KUNIT_EXPECT_EQ(test, regs.version, 1);

	/* Reset */
	before = hw->m->edma.resets;
	flags = ETH_RESET_DMA | ETH_RESET_PHY;
	KUNIT_EXPECT_EQ(test, ops->reset(dev, &flags), 0);
	KUNIT_EXPECT_EQ(test, flags, ETH_RESET_PHY);
	KUNIT_EXPECT_GT(test, hw->m->edma.resets, before);
	KUNIT_EXPECT_EQ(test, ops->reset(dev, &flags), -EOPNOTSUPP);
	before = hw->m->edma.resets;
	flags = ETH_RESET_DMA;
	ppe_test_fail_start(test, &fail, PPE_TEST_SLAB, false, 0, 1);
	i = ops->reset(dev, &flags);
	KUNIT_EXPECT_EQ(test, ppe_test_fail_stop(&fail), 1);
	KUNIT_EXPECT_EQ(test, (int)i, -ENOMEM);
	KUNIT_EXPECT_EQ(test, flags, ETH_RESET_DMA);
	KUNIT_EXPECT_EQ(test, hw->m->edma.resets, before);

	rtnl_lock();
	KUNIT_EXPECT_EQ(test, ops->get_link(dev), 1);
	KUNIT_EXPECT_EQ(test, ops->get_link_ksettings(dev, &ks), 0);
	ops->set_link_ksettings(dev, &ks);
	ops->get_pauseparam(dev, &pause);
	KUNIT_EXPECT_EQ(test, ops->set_pauseparam(dev, &pause), 0);
	ops->get_wol(dev, &wol);
	KUNIT_EXPECT_EQ(test, wol.supported, 0);
	KUNIT_EXPECT_NE(test, ops->set_wol(dev, &wol), 0);

	/* MTU */
	KUNIT_EXPECT_EQ(test, dev->max_mtu, 12288 - 4 - 14 - 8);
	KUNIT_EXPECT_EQ(test, dev_set_mtu(dev, 9000), 0);
	ppe_entry_get(hw->ppe, MRU_MTU, 2, mru_mtu, &e);
	KUNIT_EXPECT_EQ(test, e.mru, 9022);
	KUNIT_EXPECT_EQ(test, e.mtu, 9022);
	KUNIT_EXPECT_EQ(test, e.mru_cmd, PPE_CMD_TO_CPU);
	KUNIT_EXPECT_EQ(test, e.mtu_cmd, PPE_CMD_DROP);
	KUNIT_EXPECT_EQ(test, FIELD_GET(PPE_MC_MTU,
					ppe_test_reg(hw, PPE_TBL_MC_MTU, 2)), 9022);
	KUNIT_EXPECT_EQ(test, dev_set_mtu(dev, dev->max_mtu), 0);
	KUNIT_EXPECT_NE(test, dev_set_mtu(dev, dev->max_mtu + 1), 0);
	rtnl_unlock();

	dev->netdev_ops->ndo_tx_timeout(dev, 1);

	/* An error of the engine is reported and masked. */
	ppe_model_edma_error(hw->m, BIT(3));
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(hw->ppe->edma->misc[3]) == 1));
	KUNIT_EXPECT_FALSE(test, ppe_rd(hw->ppe, EDMA_MISC_INT_MASK) & BIT(3));
	KUNIT_EXPECT_TRUE(test, ppe_rd(hw->ppe, EDMA_MISC_INT_MASK));

	/* One without a cause, or with a masked one, is somebody else's. */
	desc = irq_to_desc(irq_find_mapping(hw->irqs, PPE_TEST_IRQ_MISC));
	KUNIT_ASSERT_NOT_NULL(test, desc);
	ppe_test_hw_sync(hw);
	before = desc->irqs_unhandled;
	hw->m->edma.irq(hw->m->edma.irq_data, PPE_MODEL_IRQ_MISC, 0);
	ppe_test_hw_sync(hw);
	KUNIT_EXPECT_EQ(test, desc->irqs_unhandled, before + 1);
	KUNIT_EXPECT_EQ(test, hw->ppe->edma->misc[3], 1);
	ppe_test_close(dev);
}

/* Ports may be open or closed when the machine restarts. */
static void ppe_test_power(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct net_device *dev;
	struct ppe_port *port;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dev = ppe_test_open(hw, 2);
	port = netdev_priv(dev);
	ppe_test_link(hw, 2, SPEED_1000, DUPLEX_FULL, 0);

	to_platform_driver(hw->pdev->dev.driver)->shutdown(hw->pdev);
	KUNIT_EXPECT_FALSE(test, netif_running(dev));
	KUNIT_EXPECT_EQ(test, ppe_rd(hw->ppe, EDMA_PORT_CTRL), 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_queues_closed(hw, &port->queues));
	KUNIT_EXPECT_TRUE(test, hw->asserted & BIT(1));
	rtnl_lock();
	netdev_rx_handler_unregister(dev);
	rtnl_unlock();
}

/*
 * Each queue has its own numbers, and those of the queues that are switched off are in
 * the base, so that the sum of all never goes down. What is not counted is left alone.
 */
static void ppe_test_queue_stats(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	const struct netdev_stat_ops *ops;
	struct netdev_queue_stats_rx rx, rx_sum = {};
	struct netdev_queue_stats_tx tx, tx_sum = {};
	struct net_device *dev;
	struct ppe_port *port;
	unsigned int i, on;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dev = hw->ppe->ports[2];
	port = netdev_priv(dev);
	ops = dev->stat_ops;
	KUNIT_ASSERT_NOT_NULL(test, ops);
	for (i = 0; i < PPE_RX_RINGS; i++) {
		port->rx_stats[i] = (struct ppe_rx_stats) {
			.packets = 1ULL << (32 + i), .bytes = 2ULL << (32 + i),
			.csum_ok = 3 << 2 * i, .csum_sum = 5 << 3 * i, .csum_none = 7 << 3 * i,
		};
		memset(&rx, 0xff, sizeof(rx));
		ops->get_queue_stats_rx(dev, i, &rx);
		KUNIT_EXPECT_EQ(test, rx.packets, 1ULL << (32 + i));
		KUNIT_EXPECT_EQ(test, rx.bytes, 2ULL << (32 + i));
		KUNIT_EXPECT_EQ(test, rx.csum_unnecessary, 3 << 2 * i);
		KUNIT_EXPECT_EQ(test, rx.csum_complete, 5 << 3 * i);
		KUNIT_EXPECT_EQ(test, rx.csum_none, 7 << 3 * i);
		KUNIT_EXPECT_EQ(test, rx.hw_gro_packets, U64_MAX);
		KUNIT_EXPECT_EQ(test, rx.alloc_fail, U64_MAX);
	}
	for (i = 0; i < PPE_QUEUES; i++) {
		port->tx_stats[i] = (struct ppe_tx_stats) {
			.packets = 11ULL << (32 + i), .bytes = 13ULL << (32 + i),
			.tso_packets = 17 << 3 * i, .tso_bytes = 19 << 4 * i,
		};
		memset(&tx, 0xff, sizeof(tx));
		ops->get_queue_stats_tx(dev, i, &tx);
		KUNIT_EXPECT_EQ(test, tx.packets, 11ULL << (32 + i));
		KUNIT_EXPECT_EQ(test, tx.bytes, 13ULL << (32 + i));
		KUNIT_EXPECT_EQ(test, tx.hw_gso_packets, 17 << 3 * i);
		KUNIT_EXPECT_EQ(test, tx.hw_gso_bytes, 19 << 4 * i);
		KUNIT_EXPECT_EQ(test, tx.csum_none, U64_MAX);
		KUNIT_EXPECT_EQ(test, tx.hw_drops, U64_MAX);
	}

	for (on = PPE_QUEUES; on; on--) {
		rtnl_lock();
		netdev_lock_ops(dev);
		i = netif_set_real_num_queues(dev, on, on);
		netdev_unlock_ops(dev);
		rtnl_unlock();
		KUNIT_ASSERT_EQ(test, i, 0);
		memset(&rx, 0xff, sizeof(rx));
		memset(&tx, 0xff, sizeof(tx));
		ops->get_base_stats(dev, &rx, &tx);
		KUNIT_EXPECT_EQ(test, rx.hw_gro_packets, U64_MAX);
		KUNIT_EXPECT_EQ(test, tx.hw_drops, U64_MAX);
		memset(&rx_sum, 0, sizeof(rx_sum));
		memset(&tx_sum, 0, sizeof(tx_sum));
		for (i = on; i < PPE_QUEUES; i++) {
			rx_sum.packets += port->rx_stats[i].packets;
			rx_sum.bytes += port->rx_stats[i].bytes;
			rx_sum.csum_unnecessary += port->rx_stats[i].csum_ok;
			rx_sum.csum_complete += port->rx_stats[i].csum_sum;
			rx_sum.csum_none += port->rx_stats[i].csum_none;
			tx_sum.packets += port->tx_stats[i].packets;
			tx_sum.bytes += port->tx_stats[i].bytes;
			tx_sum.hw_gso_packets += port->tx_stats[i].tso_packets;
			tx_sum.hw_gso_bytes += port->tx_stats[i].tso_bytes;
		}
		KUNIT_EXPECT_EQ(test, rx.packets, rx_sum.packets);
		KUNIT_EXPECT_EQ(test, rx.bytes, rx_sum.bytes);
		KUNIT_EXPECT_EQ(test, rx.csum_unnecessary, rx_sum.csum_unnecessary);
		KUNIT_EXPECT_EQ(test, rx.csum_complete, rx_sum.csum_complete);
		KUNIT_EXPECT_EQ(test, rx.csum_none, rx_sum.csum_none);
		KUNIT_EXPECT_EQ(test, tx.packets, tx_sum.packets);
		KUNIT_EXPECT_EQ(test, tx.bytes, tx_sum.bytes);
		KUNIT_EXPECT_EQ(test, tx.hw_gso_packets, tx_sum.hw_gso_packets);
		KUNIT_EXPECT_EQ(test, tx.hw_gso_bytes, tx_sum.hw_gso_bytes);
	}
}

/* Read a file of debugfs as a program would. Returns its length. */
static ssize_t ppe_test_debugfs_read(struct kunit *test, struct dentry *dentry,
				     char *to, size_t len)
{
	struct kvec vec = { .iov_base = to, .iov_len = len - 1 };
	struct file_system_type *type = get_fs_type("debugfs");
	struct iov_iter iter;
	struct kiocb iocb;
	struct file *file;
	struct path path;
	ssize_t n;

	KUNIT_ASSERT_NOT_NULL(test, type);
	path.dentry = dentry;
	path.mnt = kern_mount(type);
	put_filesystem(type);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, path.mnt);
	file = dentry_open(&path, O_RDONLY, current_cred());
	if (IS_ERR(file)) {
		kern_unmount(path.mnt);
		KUNIT_FAIL_AND_ABORT(test, "the file does not open");
	}

	init_sync_kiocb(&iocb, file);
	iov_iter_kvec(&iter, ITER_DEST, &vec, 1, vec.iov_len);
	n = seq_read_iter(&iocb, &iter);
	fput(file);
	flush_delayed_fput();
	kern_unmount(path.mnt);
	to[max_t(ssize_t, n, 0)] = '\0';

	return n;
}

/* The file "verify" has a line per entry that is not what the driver wrote. */
static void ppe_test_verify(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	char *is = kunit_kmalloc(test, PAGE_SIZE, GFP_KERNEL);
	struct dentry *dir, *file;
	const struct ppe_tbl *t;
	const char *want;
	u32 *w;

	if (!IS_ENABLED(CONFIG_DEBUG_FS))
		kunit_skip(test, "needs CONFIG_DEBUG_FS");
	KUNIT_ASSERT_NOT_NULL(test, is);
	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dir = debugfs_lookup("qcom-ppe", NULL);
	KUNIT_ASSERT_NOT_NULL(test, dir);
	file = debugfs_lookup("verify", dir);
	dput(dir);
	KUNIT_ASSERT_NOT_NULL(test, file);
	KUNIT_EXPECT_EQ(test, d_inode(file)->i_mode & 0777, 0400);

	KUNIT_EXPECT_EQ(test, ppe_test_debugfs_read(test, file, is, PAGE_SIZE), 0);

	/* The last entry of the first table with one word per entry */
	for (t = hw->ppe->tbl; t->kind != PPE_CFG || t->words != 1; t++)
		KUNIT_ASSERT_LT(test, t - hw->ppe->tbl, PPE_TBL_COUNT - 1);
	w = ppe_model_entry(hw->m, t - hw->ppe->tbl, t->count - 1);
	*w ^= 0x01000200;
	want = ppe_test_name(test, "%s %u: %02x %02x %02x %02x, written %02x %02x %02x %02x\n",
			     t->name, t->count - 1, *w & 0xff, *w >> 8 & 0xff,
			     *w >> 16 & 0xff, *w >> 24, *w & 0xff,
			     (*w >> 8 & 0xff) ^ 2, *w >> 16 & 0xff, *w >> 24 ^ 1);
	KUNIT_EXPECT_EQ(test, ppe_test_debugfs_read(test, file, is, PAGE_SIZE),
			strlen(want));
	KUNIT_EXPECT_STREQ(test, is, want);
	*w ^= 0x01000200;
	KUNIT_EXPECT_EQ(test, ppe_test_debugfs_read(test, file, is, PAGE_SIZE), 0);
	dput(file);

	/* What the other two say is tested where flows and shapers are. */
	dir = debugfs_lookup("qcom-ppe", NULL);
	KUNIT_ASSERT_NOT_NULL(test, dir);
	file = debugfs_lookup("flows", dir);
	KUNIT_EXPECT_GT(test, ppe_test_debugfs_read(test, file, is, PAGE_SIZE), 0);
	KUNIT_EXPECT_TRUE(test, strstarts(is, "flows 0, peak 0, evicted 0\n"));
	dput(file);
	file = debugfs_lookup("shaper", dir);
	KUNIT_EXPECT_GE(test, ppe_test_debugfs_read(test, file, is, PAGE_SIZE), 0);
	KUNIT_EXPECT_NULL(test, strstr(is, "client"));
	dput(file);
	dput(dir);

	ppe_test_hw_remove(hw);
	dir = debugfs_lookup("qcom-ppe", NULL);
	KUNIT_EXPECT_NULL(test, dir);
	dput(dir);
}

/* The file "resources" says for each kind who has what, and how many it ever were. */
static void ppe_test_resources(struct kunit *test)
{
	static const char one[] = "one test", other[] = "another";
	struct ppe_test_hw *hw = test->priv;
	unsigned int len = 4 * PAGE_SIZE, i, lines, count;
	char *is = kunit_kmalloc(test, len, GFP_KERNEL);
	struct dentry *dir, *file;
	const char *want;
	char *line, *at;
	int got[4];

	if (!IS_ENABLED(CONFIG_DEBUG_FS))
		kunit_skip(test, "needs CONFIG_DEBUG_FS");
	KUNIT_ASSERT_NOT_NULL(test, is);
	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dir = debugfs_lookup("qcom-ppe", NULL);
	KUNIT_ASSERT_NOT_NULL(test, dir);
	file = debugfs_lookup("resources", dir);
	dput(dir);
	KUNIT_ASSERT_NOT_NULL(test, file);

	/* Nobody has one of these without a shaper. */
	count = hw->ppe->res[PPE_RES_XLT_LOOP].count;
	KUNIT_ASSERT_EQ(test, ppe_res_used(hw->ppe, PPE_RES_XLT_LOOP), 0);
	got[0] = ppe_res_get(hw->ppe, PPE_RES_XLT_LOOP, 2, 1, one);
	got[1] = ppe_res_get(hw->ppe, PPE_RES_XLT_LOOP, 1, 1, other);
	got[2] = ppe_res_get(hw->ppe, PPE_RES_XLT_LOOP, 1, 1, other);
	got[3] = ppe_res_get(hw->ppe, PPE_RES_XLT_LOOP, 1, 1, one);
	for (i = 0; i < ARRAY_SIZE(got); i++)
		KUNIT_ASSERT_GE(test, got[i], 0);
	ppe_res_put(hw->ppe, PPE_RES_XLT_LOOP, got[1], 1);

	KUNIT_ASSERT_GT(test, ppe_test_debugfs_read(test, file, is, len), 0);
	want = ppe_test_name(test,
			     "4 of %u, peak 5: %u one test %u another %u one test",
			     count, got[0], got[2], got[3]);
	for (at = is, lines = 0, i = 0; (line = strsep(&at, "\n")) && *line; lines++) {
		unsigned int used, all, peak;
		char name[24];

		KUNIT_EXPECT_EQ_MSG(test, sscanf(line, "%23s %u of %u, peak %u:", name, &used,
						 &all, &peak), 4, "%s", line);
		KUNIT_EXPECT_LE_MSG(test, used, peak, "%s", line);
		KUNIT_EXPECT_LE_MSG(test, peak, all, "%s", line);
		if (!strstr(line, one))
			continue;
		i++;
		KUNIT_EXPECT_STREQ(test, strchr(line, ' ') + 1, want);
	}
	KUNIT_EXPECT_EQ(test, i, 1);
	KUNIT_EXPECT_EQ(test, lines, PPE_RES_COUNT);
	ppe_res_put(hw->ppe, PPE_RES_XLT_LOOP, got[0], 2);
	ppe_res_put(hw->ppe, PPE_RES_XLT_LOOP, got[2], 1);
	ppe_res_put(hw->ppe, PPE_RES_XLT_LOOP, got[3], 1);
	KUNIT_ASSERT_GT(test, ppe_test_debugfs_read(test, file, is, len), 0);
	want = ppe_test_name(test, " 0 of %u, peak 5:\n", count);
	KUNIT_EXPECT_NOT_NULL(test, strstr(is, want));
	dput(file);
	ppe_test_hw_remove(hw);
}

static struct kunit_case ppe_test_port_cases[] = {
	PPE_TEST_CASE(ppe_test_verify),
	PPE_TEST_CASE(ppe_test_resources),
	PPE_TEST_CASE(ppe_test_link_modes),
	PPE_TEST_CASE(ppe_test_link_unknown),
	PPE_TEST_CASE(ppe_test_phy),
	PPE_TEST_CASE(ppe_test_pause),
	PPE_TEST_CASE(ppe_test_counters),
	PPE_TEST_CASE(ppe_test_counter_carry),
	PPE_TEST_CASE(ppe_test_queue_stats),
	PPE_TEST_CASE(ppe_test_groups),
	PPE_TEST_CASE(ppe_test_rings),
	PPE_TEST_CASE(ppe_test_coalesce),
	PPE_TEST_CASE(ppe_test_adaptive),
	PPE_TEST_CASE(ppe_test_learned),
	PPE_TEST_CASE(ppe_test_rss),
	PPE_TEST_CASE(ppe_test_channels_memory),
	PPE_TEST_CASE(ppe_test_port_numbers),
	PPE_TEST_CASE(ppe_test_misc_ops),
	PPE_TEST_CASE(ppe_test_power),
	{}
};

static struct kunit_suite ppe_test_port_suite = {
	.name = "qcom-ppe-v1-port",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_port_cases,
};

kunit_test_suite(ppe_test_port_suite);
