// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Gennaro Cimmino <gcimmino@rayonra.net>
 */

#include <linux/mutex.h>
#include <linux/regmap.h>
#include <net/dsa.h>

#include "otto_dsa.h"
#include "otto_iso.h"
#include "otto_l3.h"

#define RTL838X_PORT_ISO_CTRL(port)		(0x4100 + ((port) << 2))
#define RTL839X_PORT_ISO_CTRL(port)		(0x1400 + ((port) << 3))

void otto_iso_update_port_member(struct otto_dsa_priv *priv, int port,
				 const struct net_device *bridge_dev, bool join)
				 __must_hold(&priv->reg_mutex)
{
	struct dsa_port *dp = dsa_to_port(priv->ds, port);
	struct otto_dsa_port *p = &priv->ports[port];
	struct dsa_port *cpu_dp = dp->cpu_dp;
	u64 port_mask = BIT_ULL(cpu_dp->index);
	struct otto_dsa_port *other_p;
	struct dsa_port *other_dp;
	int other_port;
	bool isolated;

	dsa_switch_for_each_user_port(other_dp, priv->ds) {
		other_port = other_dp->index;
		other_p = &priv->ports[other_port];

		if (dp == other_dp)
			continue;

		if (!dsa_port_offloads_bridge_dev(other_dp, bridge_dev))
			continue;

		isolated = p->isolated && other_p->isolated;

		if (join && !isolated) {
			port_mask |= BIT_ULL(other_port);
			other_p->pm |= BIT_ULL(port);
		} else {
			other_p->pm &= ~BIT_ULL(port);
		}

		if (other_p->enable)
			priv->iso->set(priv, other_port, other_p->pm);
	}

	p->pm = port_mask;

	if (p->enable)
		priv->iso->set(priv, port, port_mask);

	otto_l3_isolation_changed(priv);
}

/* The port isolation mask of an RTL838x or RTL839x applies to frames routed in
 * hardware as well, and nothing lets a route bypass it (RTL930x has
 * PORT_ISO_RESTRICT_ROUTE_CTRL for that). A frame routed out of @port from a
 * port whose mask does not hold it is dropped: a port outside its bridge, or
 * an isolated port when @port is isolated too, otto_iso_update_port_member().
 * The switch moves a learnt gateway to another port of its bridge without the
 * driver hearing of it, so for a bridge port this holds for all enabled ports
 * of the bridge. A port that is not enabled receives nothing and is left out.
 */
u64 otto_iso_83xx_ingress_blocked(struct otto_dsa_priv *priv, int port)
{
	const struct net_device *br = NULL;
	struct dsa_port *dp;
	u64 targets = BIT_ULL(port);
	u64 blocked = 0;

	/* The masks change under reg_mutex, and a u64 is two loads on these CPUs */
	guard(mutex)(&priv->reg_mutex);

	if (port < priv->ds->num_ports)
		br = priv->ports[port].bridge_dev;
	if (br)
		dsa_switch_for_each_user_port(dp, priv->ds)
			if (priv->ports[dp->index].enable &&
			    priv->ports[dp->index].bridge_dev == br)
				targets |= BIT_ULL(dp->index);

	dsa_switch_for_each_user_port(dp, priv->ds) {
		struct otto_dsa_port *p = &priv->ports[dp->index];
		u64 others = targets & ~BIT_ULL(dp->index);

		if (p->enable && (p->pm & others) != others)
			blocked |= BIT_ULL(dp->index);
	}

	return blocked;
}

static u32 otto_iso_838x_read_debug_reg(struct otto_dsa_priv *priv, u32 reg)
{
	u32 val;

	if (regmap_read(priv->map, reg, &val))
		return 0;
	return val;
}

static void otto_iso_838x_print_matrix(struct otto_dsa_priv *priv)
{
	for (int i = 0; i < 28; i += 8)
		pr_debug("> %8x %8x %8x %8x %8x %8x %8x %8x\n",
			 otto_iso_838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 0)),
			 otto_iso_838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 1)),
			 otto_iso_838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 2)),
			 otto_iso_838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 3)),
			 otto_iso_838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 4)),
			 otto_iso_838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 5)),
			 otto_iso_838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 6)),
			 otto_iso_838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(i + 7)));
	pr_debug("CPU_PORT> %8x\n", otto_iso_838x_read_debug_reg(priv, RTL838X_PORT_ISO_CTRL(28)));
}

static inline int otto_iso_838x_port_iso_ctrl(int p)
{
	return RTL838X_PORT_ISO_CTRL(p);
}

static void otto_iso_838x_set(struct otto_dsa_priv *priv, int source, u64 dest_matrix)
{
	/* As on RTL839x: a frame routed in hardware may have to leave through
	 * the port it came in on, and the isolation mask applies to it.
	 */
	regmap_write(priv->map, otto_iso_838x_port_iso_ctrl(source), (u32)dest_matrix | BIT(source));
}

static void otto_iso_838x_enable(struct otto_dsa_priv *priv, int source, int dest)
{
	regmap_write_bits(priv->map, otto_iso_838x_port_iso_ctrl(source), BIT(dest), BIT(dest));
}

static void otto_iso_838x_disable(struct otto_dsa_priv *priv, int source, int dest)
{
	regmap_write_bits(priv->map, otto_iso_838x_port_iso_ctrl(source), BIT(dest), 0);
}

static u64 otto_iso_839x_read_debug_matrix(struct otto_dsa_priv *priv, int port)
{
	u32 v[2];

	if (regmap_bulk_read(priv->map, RTL839X_PORT_ISO_CTRL(port), v, ARRAY_SIZE(v)))
		return 0;
	return ((u64)v[0] << 32) | v[1];
}

static void otto_iso_839x_print_matrix(struct otto_dsa_priv *priv)
{
	for (int i = 0; i < 52; i += 4)
		pr_debug("> %16llx %16llx %16llx %16llx\n",
			 otto_iso_839x_read_debug_matrix(priv, i + 0),
			 otto_iso_839x_read_debug_matrix(priv, i + 1),
			 otto_iso_839x_read_debug_matrix(priv, i + 2),
			 otto_iso_839x_read_debug_matrix(priv, i + 3));
	pr_debug("CPU_PORT> %16llx\n", otto_iso_839x_read_debug_matrix(priv, 52));
}

static inline int otto_iso_839x_port_iso_ctrl(int p)
{
	return RTL839X_PORT_ISO_CTRL(p);
}

static void otto_iso_839x_set(struct otto_dsa_priv *priv, int source, u64 dest_matrix)
{
	u64 ports = dest_matrix | BIT_ULL(source);
	u32 reg = otto_iso_839x_port_iso_ctrl(source);

	/* The isolation mask also applies to frames routed in hardware, which
	 * may have to leave through the port they came in on. The SDK keeps a
	 * port in its own mask; a bridged frame is still not sent back out of
	 * its ingress port.
	 */
	regmap_write(priv->map, reg, upper_32_bits(ports));
	regmap_write(priv->map, reg + 4, lower_32_bits(ports));
}

static void otto_iso_839x_enable(struct otto_dsa_priv *priv, int source, int dest)
{
	u64 mask = BIT_ULL(dest);
	u32 reg = otto_iso_839x_port_iso_ctrl(source);

	regmap_write_bits(priv->map, reg, upper_32_bits(mask), upper_32_bits(mask));
	regmap_write_bits(priv->map, reg + 4, lower_32_bits(mask), lower_32_bits(mask));
}

static void otto_iso_839x_disable(struct otto_dsa_priv *priv, int source, int dest)
{
	u64 mask = BIT_ULL(dest);
	u32 reg = otto_iso_839x_port_iso_ctrl(source);

	regmap_write_bits(priv->map, reg, upper_32_bits(mask), 0);
	regmap_write_bits(priv->map, reg + 4, lower_32_bits(mask), 0);
}

static void otto_iso_930x_print_matrix(struct otto_dsa_priv *priv)
{
	int tbl = otto_table_acquire(RTL9300_TBL_PORT_ISO_CTRL);
	u32 v;

	for (int i = 0; i < 29; i++) {
		__otto_table_read(tbl, i, &v);
		pr_debug("> %08x\n", v);
	}
	otto_table_release(tbl);
}

/* Enable traffic between a source port and a destination port matrix */
static void otto_iso_930x_set(struct otto_dsa_priv *priv, int source, u64 dest_matrix)
{
	u32 v = dest_matrix << 3;

	otto_table_write(RTL9300_TBL_PORT_ISO_CTRL, source, &v);
}

static void otto_iso_930x_enable(struct otto_dsa_priv *priv, int source, int dest)
{
	int tbl = otto_table_acquire(RTL9300_TBL_PORT_ISO_CTRL);
	u32 v;

	__otto_table_read(tbl, source, &v);
	v |= BIT(dest + 3);
	__otto_table_write(tbl, source, &v);
	otto_table_release(tbl);
}

static void otto_iso_930x_disable(struct otto_dsa_priv *priv, int source, int dest)
{
	int tbl = otto_table_acquire(RTL9300_TBL_PORT_ISO_CTRL);
	u32 v;

	__otto_table_read(tbl, source, &v);
	v &= ~BIT(dest + 3);
	__otto_table_write(tbl, source, &v);
	otto_table_release(tbl);
}

static void otto_iso_931x_print_matrix(struct otto_dsa_priv *priv)
{
	int tbl = otto_table_acquire(RTL9310_TBL_PORT_ISO_CTRL);
	u32 v[2];

	for (int i = 0; i < 64; i++) {
		__otto_table_read(tbl, i, &v);
		pr_debug("> %08x %08x\n", v[0], v[1]);
	}
	otto_table_release(tbl);
}

/* Enable traffic between a source port and a destination port matrix */
static void otto_iso_931x_set(struct otto_dsa_priv *priv, int source, u64 dest_matrix)
{
	u32 buf[2] = { dest_matrix >> (32 - 7), dest_matrix << 7 };

	otto_table_write(RTL9310_TBL_PORT_ISO_CTRL, source, &buf);
}

/* The ternary below only ever selects word 0 or 1, whatever dest is */
static void otto_iso_931x_enable(struct otto_dsa_priv *priv, int source, int dest)
{
	int tbl = otto_table_acquire(RTL9310_TBL_PORT_ISO_CTRL);
	int idx = (dest + 7) / 32 ? 0 : 1;
	u32 buf[2];

	__otto_table_read(tbl, source, &buf);
	buf[idx] |= BIT((dest + 7) % 32);
	__otto_table_write(tbl, source, &buf);
	otto_table_release(tbl);
}

static void otto_iso_931x_disable(struct otto_dsa_priv *priv, int source, int dest)
{
	int tbl = otto_table_acquire(RTL9310_TBL_PORT_ISO_CTRL);
	int idx = (dest + 7) / 32 ? 0 : 1;
	u32 buf[2];

	__otto_table_read(tbl, source, &buf);
	buf[idx] &= ~BIT((dest + 7) % 32);
	__otto_table_write(tbl, source, &buf);
	otto_table_release(tbl);
}

const struct otto_iso_cfg otto_iso_838x_cfg = {
	.disable = otto_iso_838x_disable,
	.enable = otto_iso_838x_enable,
	.print_matrix = otto_iso_838x_print_matrix,
	.set = otto_iso_838x_set,
};

const struct otto_iso_cfg otto_iso_839x_cfg = {
	.disable = otto_iso_839x_disable,
	.enable = otto_iso_839x_enable,
	.print_matrix = otto_iso_839x_print_matrix,
	.set = otto_iso_839x_set,
};

const struct otto_iso_cfg otto_iso_930x_cfg = {
	.disable = otto_iso_930x_disable,
	.enable = otto_iso_930x_enable,
	.print_matrix = otto_iso_930x_print_matrix,
	.set = otto_iso_930x_set,
};

const struct otto_iso_cfg otto_iso_931x_cfg = {
	.disable = otto_iso_931x_disable,
	.enable = otto_iso_931x_enable,
	.print_matrix = otto_iso_931x_print_matrix,
	.set = otto_iso_931x_set,
};
