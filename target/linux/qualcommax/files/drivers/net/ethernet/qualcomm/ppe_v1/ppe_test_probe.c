// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Tests of the probe on a board in memory: what a device tree can hold, and
 * everything that can fail on the way. Whatever happens, nothing is left.
 */

#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/interrupt.h>
#include <linux/irqdomain.h>
#include <linux/mii.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include "ppe_test_hw.h"

/* One change of the device tree */
struct ppe_test_edit {
	const char *node;	/* below the switch, NULL for its own */
	const char *prop;
	const void *value;	/* NULL takes the property away */
	int len;
};

#define PPE_TEST_PORT(_n)	"ethernet-ports/ethernet-port@" #_n
#define PPE_TEST_STR(_s)	(_s), sizeof(_s)

static void ppe_test_edit(struct ppe_test_hw *hw, const struct ppe_test_edit *e)
{
	ppe_test_prop(hw->test, ppe_test_node(hw, e->node), e->prop, e->value,
		      e->len);
}

static struct device_node *ppe_test_port_node(struct ppe_test_hw *hw, unsigned int port)
{
	return ppe_test_node(hw, ppe_test_name(hw->test, "ethernet-ports/ethernet-port@%u",
					       port));
}

/* A copy of a property's value, for as long as the test runs */
static void *ppe_test_dup(struct kunit *test, const struct property *p)
{
	void *copy = kunit_kmalloc(test, p->length, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, copy);

	return memcpy(copy, p->value, p->length);
}

/* A cell of a property of a node below the switch. The others stay. */
static void ppe_test_cell(struct ppe_test_hw *hw, const char *node,
			  const char *prop, unsigned int i, u32 val)
{
	struct device_node *np = ppe_test_node(hw, node);
	const struct property *p = of_find_property(np, prop, NULL);
	__be32 *cells;

	KUNIT_ASSERT_NOT_NULL(hw->test, p);
	KUNIT_ASSERT_LT(hw->test, i, p->length / sizeof(*cells));
	cells = ppe_test_dup(hw->test, p);
	cells[i] = cpu_to_be32(val);
	ppe_test_prop(hw->test, np, prop, cells, p->length);
}

static u32 ppe_test_phandle(struct ppe_test_hw *hw, const char *name)
{
	struct device_node *np = of_get_child_by_name(hw->root, name);
	u32 phandle;

	KUNIT_ASSERT_NOT_NULL(hw->test, np);
	phandle = np->phandle;
	of_node_put(np);
	KUNIT_ASSERT_NE(hw->test, phandle, 0);

	return phandle;
}

/* The probe fails for good or, if @binds, does without. */
static void ppe_test_try(struct ppe_test_hw *hw, bool binds, const char *what)
{
	KUNIT_EXPECT_EQ_MSG(hw->test, ppe_test_hw_probe(hw), binds ? 0 : -ENODEV,
			    "%s", what);
	ppe_test_hw_remove(hw);
}

static bool ppe_test_tx_en(struct ppe_test_hw *hw, unsigned int port)
{
	return *ppe_model_entry(hw->m, PPE_TBL_PORT_BRIDGE, port) &
	       PPE_BRIDGE_TX_EN;
}

/*
 * How many of the ports in @set have a second transmit ring. Those can that are faster
 * than 2.5 Gbit/s: every port, the loop and the interfaces of other devices have one of
 * the rings that can complete.
 */
static unsigned int ppe_test_second_rings(struct ppe_test_hw *hw, unsigned int set)
{
	int left = hw->soc->edma.txcmpl_rings - hweight32(set) - 2;

	return clamp(left, 0, (int)hweight32(set & (BIT(5) | BIT(6))));
}

/* No ring has two owners, whatever ports a board has. */
static void ppe_test_probe_rings(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	unsigned int set, i, j;

	for (set = 2; set < BIT(hw->soc->gmacs + 1); set += 2) {
		unsigned long used = BIT(PPE_LOOP_RING) | BIT(PPE_LANE_RING);
		unsigned int second = 0;

		for (i = 1; i <= hw->soc->gmacs; i++)
			if (!(set & BIT(i)))
				ppe_test_prop(test, ppe_test_port_node(hw, i), "status",
					      PPE_TEST_STR("disabled"));
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_hw_probe(hw), 0, "ports %#x", set);
		for (i = 1; i <= hw->soc->gmacs; i++) {
			struct ppe_port *port;

			KUNIT_ASSERT_EQ(test, !!hw->ppe->ports[i], !!(set & BIT(i)));
			if (!(set & BIT(i)))
				continue;
			port = netdev_priv(hw->ppe->ports[i]);
			KUNIT_EXPECT_TRUE_MSG(test, port->num_txq == 1 ||
					      (i > 4 && port->num_txq == 2),
					      "port %u of %#x", i, set);
			second += port->num_txq - 1;
			for (j = 0; j < port->num_txq; j++) {
				unsigned int id = port->txq[j]->id;

				KUNIT_EXPECT_LT(test, id, hw->soc->edma.txcmpl_rings);
				KUNIT_EXPECT_FALSE_MSG(test, __test_and_set_bit(id, &used),
						       "ring %u for port %u of %#x", id, i, set);
			}
		}
		KUNIT_EXPECT_EQ_MSG(test, second, ppe_test_second_rings(hw, set),
				    "ports %#x", set);
		ppe_test_hw_remove(hw);
		ppe_test_props_back(hw);
	}
}

/* Bind and unbind, with every port there and none open. */
static void ppe_test_probe(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	unsigned int i, n, mode;

	for (n = 0; n < 2; n++) {
		KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
		KUNIT_EXPECT_EQ(test, hw->ppe->clk_rate, 300000000);
		KUNIT_EXPECT_EQ(test, hw->ppe->edma->clk_rate, 300000000);
		for (i = 1; i <= hw->ppe->soc->gmacs; i++) {
			struct net_device *dev = hw->ppe->ports[i];
			struct ppe_port *port;

			KUNIT_ASSERT_NOT_NULL_MSG(test, dev, "port %u", i);
			port = netdev_priv(dev);
			KUNIT_EXPECT_EQ(test, port->id, i);
			KUNIT_EXPECT_EQ(test, dev->dev_port, i - 1);
			KUNIT_EXPECT_TRUE(test, is_valid_ether_addr(dev->dev_addr));
			KUNIT_EXPECT_PTR_EQ(test,
					    rcu_access_pointer(hw->ppe->rx_dev[i]),
					    dev);
			KUNIT_EXPECT_FALSE(test, netif_carrier_ok(dev));
			KUNIT_EXPECT_LT(test, ppe_model_sends(hw->m, i), 0);
			KUNIT_EXPECT_FALSE(test, ppe_test_tx_en(hw, i));
			/* No port has these pins. */
			for (mode = 0; mode < PHY_INTERFACE_MODE_MAX; mode++)
				if (test_bit(mode, port->phylink_config.supported_interfaces))
					KUNIT_EXPECT_FALSE(test, mode <= PHY_INTERFACE_MODE_GMII ||
							   phy_interface_mode_is_rgmii(mode));
			KUNIT_EXPECT_EQ(test, hw->clk[8 * i].on, 1);
			KUNIT_EXPECT_EQ(test, hw->clk[8 * i + 1].on, 1);
			KUNIT_EXPECT_EQ(test, hw->clk[8 * i + 4].on, 1);
		}
		/* The one that is wired to itself has no link to wait for. */
		if (hw->soc->loop_port)
			KUNIT_EXPECT_TRUE(test, ppe_test_tx_en(hw, hw->soc->loop_port));
		KUNIT_EXPECT_STREQ(test, hw->ppe->ports[1]->name, "ppe-test1");
		KUNIT_EXPECT_MEMEQ(test, hw->ppe->ports[1]->dev_addr,
				   ((const u8[]){ 2, 0, 0, 0, 0, 1 }), ETH_ALEN);
		KUNIT_EXPECT_EQ(test, ppe_tbl_verify(hw->ppe, NULL), 0);
		ppe_test_hw_remove(hw);
	}
}

/* Properties that are not there, or name something that is not */
static void ppe_test_probe_broken(struct kunit *test)
{
	static const struct {
		struct ppe_test_edit e;
		bool binds;
	} broken[] = {
		{ { NULL, "clocks" } },
		{ { NULL, "clock-names" } },
		{ { NULL, "resets" } },
		{ { NULL, "reg" } },
		{ { "ethernet-dma", "clocks" } },
		{ { "ethernet-dma", "clock-names", PPE_TEST_STR("sys\0nil") } },
		{ { "ethernet-dma", "clock-names", PPE_TEST_STR("nil\0apb") } },
		{ { "ethernet-dma", "resets" } },
		{ { "ethernet-dma", "interrupts" } },
		{ { "ethernet-dma", "interrupt-names" } },
		{ { PPE_TEST_PORT(2), "reg" } },
		{ { PPE_TEST_PORT(2), "phy-mode" } },
		{ { PPE_TEST_PORT(2), "clocks" } },
		{ { PPE_TEST_PORT(2), "clock-names",
		    PPE_TEST_STR("nil\0rx\0tx") } },
		{ { PPE_TEST_PORT(2), "clock-names",
		    PPE_TEST_STR("mac\0nil\0tx") } },
		{ { PPE_TEST_PORT(2), "clock-names",
		    PPE_TEST_STR("mac\0rx\0nil") } },
		{ { PPE_TEST_PORT(2), "resets" } },
		{ { PPE_TEST_PORT(2), "pcs-handle" }, true },
		{ { PPE_TEST_PORT(2), "phy-mode", PPE_TEST_STR("10gbase-r") } },
		{ { PPE_TEST_PORT(2), "phy-mode", PPE_TEST_STR("rgmii-id") } },
		{ { PPE_TEST_PORT(3), "label", PPE_TEST_STR("ppe-test2") } },
		{ { PPE_TEST_PORT(2), "label" }, true },
		{ { PPE_TEST_PORT(2), "status", PPE_TEST_STR("disabled") }, true },
	};
	struct ppe_test_hw *hw = test->priv;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(broken); i++) {
		const struct ppe_test_edit *e = &broken[i].e;

		ppe_test_edit(hw, e);
		ppe_test_try(hw, broken[i].binds,
			     ppe_test_name(test, "%s %s %s", e->node ?: "",
					   e->prop,
					   (const char *)e->value ?: "-"));
		ppe_test_props_back(hw);
	}
	KUNIT_EXPECT_EQ(test, ppe_test_hw_probe(hw), 0);
}

/* A node that is not there: the engine's, that of the ports, and all ports */
static void ppe_test_probe_nodes(struct kunit *test)
{
	static const char * const nodes[] = { "ethernet-dma", "ethernet-ports" };
	struct ppe_test_hw *hw = test->priv;
	const unsigned int gmacs = hw->soc->gmacs;
	static const __be32 none;
	struct device_node *pcs;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(nodes); i++) {
		struct device_node *np = ppe_test_node(hw, nodes[i]);
		const char *name = np->full_name;

		/* Found by its name. A node cannot go without its children. */
		np->full_name = "other";
		ppe_test_try(hw, false, nodes[i]);
		np->full_name = name;
	}

	for (i = 1; i <= gmacs; i++)
		ppe_test_prop(test, ppe_test_port_node(hw, i), "status",
			      PPE_TEST_STR("disabled"));
	ppe_test_try(hw, false, "no port");
	ppe_test_props_back(hw);
	ppe_test_try(hw, true, "all ports");

	/* A PCS with a single lane may need no number for it. */
	pcs = of_find_node_by_phandle(ppe_test_phandle(hw, "pcs1"));
	KUNIT_ASSERT_NOT_NULL(test, pcs);
	ppe_test_prop(test, pcs, "#pcs-cells", &none, sizeof(none));
	of_node_put(pcs);
	ppe_test_try(hw, true, "a lane without a number");
	ppe_test_props_back(hw);
}

/* Port numbers the chip does not have, or that two nodes have */
static void ppe_test_probe_ports(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	const u32 bad[] = { 0, hw->soc->gmacs + 1, 1, 3, 255 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		ppe_test_cell(hw, PPE_TEST_PORT(2), "reg", 0, bad[i]);
		ppe_test_try(hw, false, ppe_test_name(test, "port %u", bad[i]));
	}
}

/*
 * A port without a PHY that answers is left out. The first of the others has the
 * receive rings then.
 */
static void ppe_test_probe_without_phy(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct net_device *dev;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	KUNIT_EXPECT_NULL(test, hw->ppe->ports[1]);
	KUNIT_EXPECT_NULL(test, rcu_access_pointer(hw->ppe->rx_dev[1]));
	dev = hw->ppe->ports[2];
	KUNIT_ASSERT_NOT_NULL(test, dev);
	KUNIT_EXPECT_PTR_EQ(test, hw->ppe->edma->rxq[0].napi.dev, dev);
	ppe_test_open(hw, 2);
	ppe_test_link(hw, 2, SPEED_1000, DUPLEX_FULL, 0);
	ppe_test_close(dev);
}

/* A clock that does not run */
static void ppe_test_probe_clocks(struct kunit *test)
{
	static const u8 dead[] = { 0, 1, 2, 3, 4, 5, 16, 17, 20 };
	struct ppe_test_hw *hw = test->priv;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(dead); i++) {
		hw->clk[dead[i]].dead = true;
		ppe_test_try(hw, false, ppe_test_name(test, "clock %u", dead[i]));
		hw->clk[dead[i]].dead = false;
	}

	ppe_test_try(hw, true, "all clocks");
}

static irqreturn_t ppe_test_no_irq(int irq, void *data)
{
	return IRQ_NONE;
}

/* Each interrupt, not in the device tree or taken by somebody else */
static void ppe_test_probe_irqs(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct device_node *np = ppe_test_node(hw, "ethernet-dma");
	unsigned int gmacs = hw->soc->gmacs, tx = gmacs;
	const struct property *p = of_find_property(np, "interrupt-names", NULL);
	unsigned int i, irq, at;
	char *names;

	tx += ppe_test_second_rings(hw, BIT(gmacs + 1) - 2);
	for (i = 0; i < tx + 5; i++) {
		const char *name = i < tx ? ppe_test_name(test, "txcmpl_%u", i) :
				   i < tx + 4 ? ppe_test_name(test, "rxdesc_%u",
							      12 + i - tx) :
						"misc";

		at = i < tx ? i : i < tx + 4 ? 44 + i - tx : 63;
		irq = irq_create_mapping(hw->irqs, at);
		KUNIT_ASSERT_NE(test, irq, 0);
		KUNIT_ASSERT_EQ(test, request_irq(irq, ppe_test_no_irq, 0, "test",
						  hw), 0);
		ppe_test_try(hw, false, ppe_test_name(test, "%s is taken", name));
		free_irq(irq, hw);

		names = ppe_test_dup(test, p);
		for (at = 0; strcmp(names + at, name);) {
			at += strlen(names + at) + 1;
			KUNIT_ASSERT_LT(test, at, p->length);
		}
		names[at] = 'x';
		ppe_test_prop(test, np, "interrupt-names", names, p->length);
		ppe_test_try(hw, false, ppe_test_name(test, "no %s", name));
		names[at] = name[0];
		ppe_test_prop(test, np, "interrupt-names", names, p->length);
		p = of_find_property(np, "interrupt-names", NULL);
	}
	ppe_test_try(hw, true, "all interrupts");
}

/* A port whose PCS will never be there stays away, whichever it is, and the others come. */
static void ppe_test_probe_without(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	unsigned int i, port, last = hw->soc->gmacs;
	struct net_device *dev;

	for (i = 1; i <= last; i++) {
		const char *node = ppe_test_name(test, "%s%u", "ethernet-ports/ethernet-port@", i);

		/* The lane has no such channel. */
		ppe_test_cell(hw, node, "pcs-handle", 1, PPE_TEST_PCS_CHANNELS);
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_hw_probe(hw), 0, "without port %u", i);
		KUNIT_EXPECT_EQ(test, ppe_ports_wait(hw->ppe), 0);
		for (port = 1; port <= last; port++) {
			KUNIT_EXPECT_EQ_MSG(test, !!hw->ppe->ports[port], port != i,
					    "port %u without port %u", port, i);
			if (port == i || !hw->ppe->ports[port])
				continue;
			dev = ppe_test_open(hw, port);
			/* The first one has a PHY, and the fourth a fixed link. */
			if (port != 1 && port != 4)
				ppe_test_link(hw, port, port == 6 ? SPEED_2500 : SPEED_1000,
					      DUPLEX_FULL, 0);
			if (port != 1)
				KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(ppe_test_tx_en(hw, port)),
						      "port %u without port %u", port, i);
			ppe_test_close(dev);
		}
		ppe_test_hw_remove(hw);
		ppe_test_cell(hw, node, "pcs-handle", 1, i < 5 ? i - 1 : 0);
	}
	ppe_test_try(hw, true, "all ports");
}

/*
 * Wait for what is not there yet: the PCS, and the address in a memory. The
 * switch is not touched before.
 */
static void ppe_test_probe_later(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	const __be32 clks = cpu_to_be32(ppe_test_phandle(hw, "clocks"));
	const u32 pcs = ppe_test_phandle(hw, "pcs0");
	const __be32 one = cpu_to_be32(1);
	struct device_node *np;
	unsigned int i;

	/* Nobody has registered this one, for the first or for another port. */
	np = of_get_child_by_name(hw->root, "clocks");
	KUNIT_ASSERT_NOT_NULL(test, np);
	ppe_test_prop(test, np, "#pcs-cells", &one, sizeof(one));
	of_node_put(np);
	for (i = 1; i <= hw->soc->gmacs; i++) {
		const char *node = ppe_test_name(test, "%s%u",
						 "ethernet-ports/ethernet-port@", i);

		KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
		KUNIT_EXPECT_EQ(test, ppe_ports_wait(hw->ppe), 0);
		ppe_test_cell(hw, node, "pcs-handle", 0, be32_to_cpu(clks));
		KUNIT_EXPECT_EQ(test, ppe_ports_wait(hw->ppe), -EPROBE_DEFER);
		ppe_test_hw_remove(hw);

		KUNIT_EXPECT_EQ(test, ppe_test_hw_probe(hw), -ENODEV);
		KUNIT_EXPECT_TRUE(test, !hw->m || !hw->m->writes);
		ppe_test_hw_remove(hw);

		/* Nobody waits for the PCS of a port that is not used. */
		ppe_test_prop(test, ppe_test_node(hw, node), "status",
			      PPE_TEST_STR("disabled"));
		ppe_test_try(hw, true, "a port that is not used");
		ppe_test_prop(test, ppe_test_node(hw, node), "status",
			      PPE_TEST_STR("okay"));
		ppe_test_cell(hw, node, "pcs-handle", 0,
			      i < 5 ? pcs :
			      ppe_test_phandle(hw, i == 5 ? "pcs1" : "pcs2"));
	}

	ppe_test_prop(test, ppe_test_node(hw, PPE_TEST_PORT(2)), "nvmem-cells",
		      &clks, sizeof(clks));
	ppe_test_prop(test, ppe_test_node(hw, PPE_TEST_PORT(2)),
		      "nvmem-cell-names", PPE_TEST_STR("mac-address"));
	ppe_test_try(hw, !IS_ENABLED(CONFIG_NVMEM), "no memory yet");
	ppe_test_prop(test, ppe_test_node(hw, PPE_TEST_PORT(2)), "nvmem-cells",
		      NULL, 0);
	ppe_test_try(hw, true, "all there");
}

/*
 * Which PCS and which MAC a port gets, by its interface. The numbers are fields
 * of PORT_MUX_CTRL in Qualcomm's switch driver.
 */
static void ppe_test_probe_mux(struct kunit *test)
{
	static const struct {
		const struct ppe_soc *soc;
		u8 port;
		const char *mode;
		const char *pcs;
		u8 channel;
		int speed;
		u32 mask;
		u32 mux;
		bool xgmac;
		bool fixed;		/* a link without signalling */
	} at[] = {
		/* port 5: PCS in bits 1 and 2, its slow MAC in bit 3 */
		{ &ppe_soc_ipq8074, 5, "usxgmii", "pcs1", 0, 10000, 0xe,
		  2 << 1, true },
		{ &ppe_soc_ipq8074, 5, "10gbase-r", "pcs1", 0, 10000, 0xe,
		  2 << 1, true },
		{ &ppe_soc_ipq8074, 5, "2500base-x", "pcs1", 0, 2500, 0xe,
		  2 << 1, true },
		{ &ppe_soc_ipq8074, 5, "2500base-x", "pcs1", 0, 2500, 0xe,
		  2 << 1 | BIT(3), false, true },
		{ &ppe_soc_ipq8074, 5, "sgmii", "pcs1", 0, 1000, 0xe,
		  2 << 1 | BIT(3), false },
		{ &ppe_soc_ipq8074, 5, "psgmii", "pcs0", 4, 1000, 0xe,
		  1 << 1 | BIT(3), false },
		{ &ppe_soc_ipq8074, 2, "qsgmii", "pcs0", 1, 1000, 0, 0, false },
		/* port 6: bits 4 and 5 */
		{ &ppe_soc_ipq8074, 6, "usxgmii", "pcs2", 0, 5000, 0x30,
		  BIT(4), true },
		{ &ppe_soc_ipq8074, 6, "sgmii", "pcs2", 0, 1000, 0x30,
		  BIT(4) | BIT(5), false },
		{ &ppe_soc_ipq8074, 6, "1000base-x", "pcs2", 0, 1000, 0x30,
		  BIT(4) | BIT(5), false },
		/* port 4: bit 0, whatever the interface */
		{ &ppe_soc_ipq8074, 4, NULL, "pcs0", 3, 0, 0x1, 1, false },
		{ &ppe_soc_ipq8074, 4, "sgmii", "pcs0", 3, 0, 0x1, 1, false },
		{ &ppe_soc_ipq8074, 4, "psgmii", "pcs0", 3, 0, 0x1, 1, false },
		{ &ppe_soc_ipq8074, 4, "qsgmii", "pcs0", 3, 0, 0x1, 1, false },
		/* port 5: PCS in bits 4 and 5, its fast MAC in bit 6 */
		{ &ppe_soc_ipq6018, 5, "usxgmii", "pcs1", 0, 10000, 0x70,
		  1 << 4 | BIT(6), true },
		{ &ppe_soc_ipq6018, 5, "2500base-x", "pcs1", 0, 2500, 0x70,
		  1 << 4 | BIT(6), true },
		{ &ppe_soc_ipq6018, 5, "2500base-x", "pcs1", 0, 2500, 0x70,
		  1 << 4, false, true },
		{ &ppe_soc_ipq6018, 5, "sgmii", "pcs1", 0, 1000, 0x70,
		  1 << 4, false },
		/* port 3: PCS in bits 0 and 1, the fifth channel in bit 7 */
		{ &ppe_soc_ipq6018, 3, NULL, "pcs0", 4, 1000, 0x83,
		  1 | BIT(7), false },
		{ &ppe_soc_ipq6018, 3, NULL, "pcs0", 2, 1000, 0x83, 0, false },
		/* port 4: bits 2 and 3 stay as they are after the reset */
		{ &ppe_soc_ipq6018, 4, "sgmii", "pcs0", 3, 0, 0xc, 0, false },
		{ &ppe_soc_ipq6018, 4, "psgmii", "pcs0", 3, 0, 0xc, 0, false },
		{ &ppe_soc_ipq6018, 4, "qsgmii", "pcs0", 3, 0, 0xc, 0, false },
		/* What boards have besides, see tools/ppe-boards.py */
		{ &ppe_soc_ipq8074, 1, "sgmii", "pcs0", 0, 0, 0, 0, false },
		{ &ppe_soc_ipq8074, 1, "psgmii", "pcs0", 0, 0, 0, 0, false },
		{ &ppe_soc_ipq8074, 1, "qsgmii", "pcs0", 0, 0, 0, 0, false },
		{ &ppe_soc_ipq8074, 2, "psgmii", "pcs0", 1, 1000, 0, 0, false },
		{ &ppe_soc_ipq8074, 3, "psgmii", "pcs0", 2, 1000, 0, 0, false },
		{ &ppe_soc_ipq8074, 3, "qsgmii", "pcs0", 2, 1000, 0, 0, false },
		{ &ppe_soc_ipq8074, 6, "2500base-x", "pcs2", 0, 2500, 0x30,
		  BIT(4) | BIT(5), false, true },
		{ &ppe_soc_ipq6018, 1, "psgmii", "pcs0", 0, 0, 0, 0, false },
		{ &ppe_soc_ipq6018, 1, "qsgmii", "pcs0", 0, 0, 0, 0, false },
		{ &ppe_soc_ipq6018, 2, "psgmii", "pcs0", 1, 1000, 0, 0, false },
		{ &ppe_soc_ipq6018, 2, "qsgmii", "pcs0", 1, 1000, 0, 0, false },
		{ &ppe_soc_ipq6018, 3, "psgmii", "pcs0", 2, 1000, 0x83, 0, false },
		{ &ppe_soc_ipq6018, 3, "qsgmii", "pcs0", 2, 1000, 0x83, 0, false },
		{ &ppe_soc_ipq6018, 3, "psgmii", "pcs0", 4, 1000, 0x83,
		  1 | BIT(7), false },
		{ &ppe_soc_ipq6018, 5, "psgmii", "pcs0", 4, 1000, 0xf0, 0, false },
	};
	struct ppe_test_hw *hw = test->priv;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(at); i++) {
		const char *node = ppe_test_name(test, "%s%u",
						 "ethernet-ports/ethernet-port@",
						 at[i].port);
		const char *what = ppe_test_name(test, "port %u %s", at[i].port,
						 at[i].mode ?: "");
		const __be32 link[] = {
			0, cpu_to_be32(1), cpu_to_be32(at[i].speed), 0, 0,
		};
		struct net_device *dev;
		struct ppe_port *port;

		if (at[i].soc != hw->soc)
			continue;
		if (at[i].mode)
			ppe_test_prop(test, ppe_test_node(hw, node), "phy-mode",
				      at[i].mode, strlen(at[i].mode) + 1);
		ppe_test_cell(hw, node, "pcs-handle", 0,
			      ppe_test_phandle(hw, at[i].pcs));
		ppe_test_cell(hw, node, "pcs-handle", 1, at[i].channel);
		if (at[i].fixed) {
			ppe_test_prop(test, ppe_test_node(hw, node), "managed",
				      NULL, 0);
			ppe_test_prop(test, ppe_test_node(hw, node), "fixed-link",
				      link, sizeof(link));
		}
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_hw_probe(hw), 0, "%s", what);

		dev = ppe_test_open(hw, at[i].port);
		port = netdev_priv(dev);
		hw->port_pcs[at[i].port] =
			&hw->pcs[at[i].pcs[3] - '0'][at[i].channel];
		if (at[i].speed) {
			if (at[i].fixed)
				KUNIT_EXPECT_TRUE(test,
						  ppe_test_wait(netif_carrier_ok(dev)));
			else
				ppe_test_link(hw, at[i].port, at[i].speed,
					      DUPLEX_FULL, 0);
			KUNIT_EXPECT_EQ_MSG(test, port->speed, at[i].speed, "%s",
					    what);
			KUNIT_EXPECT_EQ_MSG(test, port->xgmac, at[i].xgmac, "%s",
					    what);
			KUNIT_EXPECT_EQ(test, ppe_model_sends(hw->m, at[i].port),
					at[i].port);
			KUNIT_EXPECT_EQ_MSG(test,
					    !!(*ppe_model_entry(hw->m, PPE_TBL_GMAC_ENABLE,
								at[i].port - 1) &
					       PPE_GMAC_TX_EN), !at[i].xgmac, "%s", what);
			if (at[i].port >= 5)
				KUNIT_EXPECT_EQ_MSG(test,
						    !!(*ppe_model_entry(hw->m,
								PPE_TBL_XGMAC_TX_CONF,
								at[i].port - 5) &
						       PPE_XGMAC_TX_EN), at[i].xgmac,
						    "%s", what);
		}
		/* These interfaces have no low power idle. */
		if (at[i].mode && (!strcmp(at[i].mode, "usxgmii") ||
				   !strcmp(at[i].mode, "10gbase-r")))
			KUNIT_EXPECT_EQ(test, port->phylink_config.lpi_capabilities, 0);
		else if (at[i].mode && strcmp(at[i].mode, "1000base-x"))
			KUNIT_EXPECT_NE(test, port->phylink_config.lpi_capabilities, 0);
		KUNIT_EXPECT_EQ_MSG(test, *ppe_model_entry(hw->m, PPE_TBL_PORT_MUX,
							   0) & at[i].mask,
				    at[i].mux, "%s", what);
		if (at[i].speed && !at[i].fixed)
			ppe_test_no_link(hw, at[i].port);
		ppe_test_close(dev);
		hw->port_pcs[at[i].port] = NULL;
		ppe_test_hw_remove(hw);
		ppe_test_props_back(hw);
	}
}

/*
 * Every allocation of the probe fails once, and then every one from there on.
 * What the kernel can do without does not count as a failure of the probe.
 */
static void ppe_test_probe_memory(struct kunit *test)
{
	static const unsigned int num[] = { 1, UINT_MAX };
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_fail fail, sleep;
	unsigned int what, i, failed = 0;
	struct ppe_test_sites *sites;

	sites = kunit_kzalloc(test, sizeof(*sites), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sites);
	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	ppe_test_fail_start(test, &sleep, PPE_TEST_SLEEP, false, 0, UINT_MAX);
	for (what = PPE_TEST_SLAB; what <= PPE_TEST_PAGE; what++)
		for (i = 0; i < ARRAY_SIZE(num); i++)
			for (sites->num = 0;;) {
				unsigned int hits;
				int ret;

				ppe_test_hw_unbind(hw);
				ppe_test_fail_next(test, &fail, what, sites,
						   false, 0, num[i]);
				ret = ppe_test_hw_bind(hw);
				hits = ppe_test_fail_stop(&fail);
				if (!hits) {
					KUNIT_EXPECT_EQ(test, ret, 0);
					break;
				}
				if (ret) {
					failed++;
					continue;
				}
				KUNIT_EXPECT_EQ(test,
						ppe_tbl_verify(hw->ppe, NULL), 0);
			}
	ppe_test_fail_stop(&sleep);
	KUNIT_EXPECT_GT(test, failed, 100);
}

/* The host or a port gets no queues. What the others have is given back. */
static void ppe_test_probe_queues(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	unsigned int failed = 0;
	int ret;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	hw->taken = hw->ppe->res[PPE_RES_QUEUE].count;
	ppe_test_hw_remove(hw);
	for (;; hw->taken -= 4) {
		ret = ppe_test_hw_probe(hw);
		if (!ret)
			break;
		failed++;
		/* What the platform's bus makes of an error is -ENODEV. */
		KUNIT_ASSERT_EQ(test, ret, -ENODEV);
		KUNIT_ASSERT_GT(test, hw->taken, 4);
		ppe_test_hw_remove(hw);
	}
	/* A set for the host and one for each port, of eight queues at least */
	KUNIT_EXPECT_GE(test, failed, 2 * (1 + hw->soc->gmacs));
	KUNIT_EXPECT_EQ(test, ppe_tbl_verify(hw->ppe, NULL), 0);
	ppe_test_hw_remove(hw);
	hw->taken = 0;
}

static void ppe_test_probe_no_phy(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;

	ppe_test_cell(hw, PPE_TEST_PORT(1), "phy-handle", 0,
		      ppe_test_phandle(hw, "clocks"));
	ppe_test_probe_without_phy(test);
}

/* The PHY is on the bus, but cannot be set up. */
static void ppe_test_probe_bad_phy(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;

	hw->phy_dead = true;
	ppe_test_probe_without_phy(test);
}

static struct kunit_case ppe_test_probe_cases[] = {
	PPE_TEST_CASE(ppe_test_probe),
	PPE_TEST_CASE(ppe_test_probe_rings),
	PPE_TEST_CASE(ppe_test_probe_broken),
	PPE_TEST_CASE(ppe_test_probe_nodes),
	PPE_TEST_CASE(ppe_test_probe_ports),
	PPE_TEST_CASE(ppe_test_probe_no_phy),
	PPE_TEST_CASE(ppe_test_probe_bad_phy),
	PPE_TEST_CASE(ppe_test_probe_clocks),
	PPE_TEST_CASE(ppe_test_probe_irqs),
	PPE_TEST_CASE(ppe_test_probe_without),
	PPE_TEST_CASE(ppe_test_probe_later),
	PPE_TEST_CASE(ppe_test_probe_mux),
	PPE_TEST_CASE(ppe_test_probe_queues),
	PPE_TEST_CASE(ppe_test_probe_memory),
	{}
};

static struct kunit_suite ppe_test_probe_suite = {
	.name = "qcom-ppe-v1-probe",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_probe_cases,
};

kunit_test_suite(ppe_test_probe_suite);
