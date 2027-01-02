// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Gennaro Cimmino <gcimmino@rayonra.net>
 */

#include <linux/mutex.h>
#include <linux/regmap.h>
#include <net/dsa.h>

#include "otto_dsa.h"
#include "otto_iso.h"

#define RTL838X_PORT_ISO_CTRL			(0x4100)
#define RTL839X_PORT_ISO_CTRL			(0x1400)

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

/* The CPU port reaches the ports that are enabled */
void otto_iso_cpu_port_sync(struct otto_dsa_priv *priv)
{
	u64 ports = 0;

	for (int i = 0; i <= priv->r->cpu_port; i++)
		if (priv->ports[i].enable)
			ports |= BIT_ULL(i);

	priv->iso->set(priv, priv->r->cpu_port, ports);
}

/* Registers, with one word for the ports or two */
static void otto_iso_83xx_set(struct otto_dsa_priv *priv, int source, u64 dest_matrix)
{
	/* The isolation mask also applies to frames routed in hardware, which
	 * may have to leave through the port they came in on. The SDK keeps a
	 * port in its own mask; a bridged frame is still not sent back out of
	 * its ingress port.
	 */
	u64 ports = dest_matrix | BIT_ULL(source);
	u32 row[] = { upper_32_bits(ports), lower_32_bits(ports) };
	int words = DIV_ROUND_UP(priv->r->cpu_port + 1, 32);

	regmap_bulk_write(priv->map, priv->iso->port_ctrl + source * words * 4,
			  &row[2 - words], words);
}

/* A table, with the ports in the upper bits of a row */
static void otto_iso_93xx_set(struct otto_dsa_priv *priv, int source, u64 dest_matrix)
{
	u64 ports = dest_matrix << priv->iso->table_shift;
	u32 row[] = { upper_32_bits(ports), lower_32_bits(ports) };
	int words = DIV_ROUND_UP(priv->r->cpu_port + 1, 32);

	otto_table_write_bytes(priv->iso->table, source, &row[2 - words], words * 4);
}

const struct otto_iso_cfg otto_iso_838x_cfg = {
	.port_ctrl = RTL838X_PORT_ISO_CTRL,
	.set = otto_iso_83xx_set,
};

const struct otto_iso_cfg otto_iso_839x_cfg = {
	.port_ctrl = RTL839X_PORT_ISO_CTRL,
	.set = otto_iso_83xx_set,
};

const struct otto_iso_cfg otto_iso_930x_cfg = {
	.set = otto_iso_93xx_set,
	.table = RTL9300_TBL_PORT_ISO_CTRL,
	.table_shift = 3,
};

const struct otto_iso_cfg otto_iso_931x_cfg = {
	.set = otto_iso_93xx_set,
	.table = RTL9310_TBL_PORT_ISO_CTRL,
	.table_shift = 7,
};
