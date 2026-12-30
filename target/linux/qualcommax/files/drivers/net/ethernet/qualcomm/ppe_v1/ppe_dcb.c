// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * What DCB calls the APP table: the priority of a frame by its DSCP or by the priority
 * of its VLAN tag, and which of the two decides. The switch has one table of each for all
 * ports, so an entry for one port is there for the others too.
 */

#include <linux/dcbnl.h>
#include <linux/if_vlan.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <net/dcbnl.h>

#include "ppe.h"
#include "ppe_port.h"
#include "ppe_queue.h"
#include "ppe_shape.h"
#include "ppe_tc.h"

/* As DCB numbers them, those with the DEI come behind the others. */
#define PPE_PCP_DEI		(PPE_PCPS / 2)

/* Rank of what counts most */
#define PPE_TRUST_FIRST		2

static int ppe_dcb_check(const struct dcb_app *app)
{
	if (app->selector != IEEE_8021QAZ_APP_SEL_DSCP &&
	    app->selector != DCB_APP_SEL_PCP)
		return -EOPNOTSUPP;
	if (app->protocol >= (app->selector == DCB_APP_SEL_PCP ? PPE_PCPS : PPE_DSCPS))
		return -EINVAL;

	return app->priority < IEEE_8021QAZ_MAX_TCS ? 0 : -ERANGE;
}

/*
 * An entry has come or gone. With more than one for the same mark the highest priority
 * counts, but dcb_ieee_getapp_mask() tells only the one that came last.
 */
static void ppe_dcb_apply(struct ppe *ppe, const struct dcb_app *app, bool add)
{
	bool pcp = app->selector == DCB_APP_SEL_PCP;
	u8 *prios = pcp ? &ppe->pcp_prios[app->protocol] :
			  &ppe->dscp_prios[app->protocol];
	int prio;

	if (add)
		*prios |= BIT(app->priority);
	else
		*prios &= ~BIT(app->priority);
	prio = *prios ? ppe_kernel_prio(fls(*prios) - 1) : -1;

	if (pcp) {
		ppe_pcp_prio_set(ppe, app->protocol % PPE_PCP_DEI,
				 app->protocol / PPE_PCP_DEI, prio);
		return;
	}
	ppe_dscp_prio_set(ppe, app->protocol, prio);
	ppe_rule_dscp_prio(ppe, app->protocol);
}

/**
 * ppe_dcb_usual() - does the DSCP decide, and as it does without DCB?
 * @ppe: the packet engine
 *
 * The shaper needs that. DCB changes nothing of it while there is one.
 *
 * Return: true if so.
 */
bool ppe_dcb_usual(struct ppe *ppe)
{
	const struct ppe_port *port;

	for_each_ppe_port(ppe, port)
		if (port->trust_dscp != PPE_TRUST_FIRST)
			return false;

	return !memchr_inv(ppe->dscp_prios, 0, sizeof(ppe->dscp_prios));
}

static int ppe_dcb_setapp(struct net_device *dev, struct dcb_app *app)
{
	struct ppe_port *port = netdev_priv(dev);
	struct ppe *ppe = port->ppe;
	unsigned int i;
	int ret;

	ret = ppe_dcb_check(app);
	if (ret)
		return ret;
	if (app->selector == IEEE_8021QAZ_APP_SEL_DSCP && ppe_shape_active(ppe))
		return -EBUSY;
	ret = dcb_ieee_setapp(dev, app);
	if (ret)
		return ret;
	for (i = 0; i < PPE_PORTS; i++) {
		if (!ppe->ports[i] || ppe->ports[i] == dev)
			continue;
		ret = dcb_ieee_setapp(ppe->ports[i], app);
		if (ret)
			goto undo;
	}
	ppe_dcb_apply(ppe, app, true);

	return 0;

undo:
	while (i--)
		if (ppe->ports[i] && ppe->ports[i] != dev)
			dcb_ieee_delapp(ppe->ports[i], app);
	dcb_ieee_delapp(dev, app);

	return ret;
}

static int ppe_dcb_delapp(struct net_device *dev, struct dcb_app *app)
{
	struct ppe_port *port = netdev_priv(dev);
	struct ppe *ppe = port->ppe;
	unsigned int i;
	int ret;

	ret = dcb_ieee_delapp(dev, app);
	if (ret)
		return ret;
	for (i = 0; i < PPE_PORTS; i++)
		if (ppe->ports[i] && ppe->ports[i] != dev)
			dcb_ieee_delapp(ppe->ports[i], app);
	ppe_dcb_apply(ppe, app, false);

	return 0;
}

/*
 * The switch looks up a frame without a tag as one with priority 0. If tags came first,
 * the DSCP of such a frame would never count.
 */
static int ppe_dcb_setapptrust(struct net_device *dev, u8 *sel, int n)
{
	struct ppe_port *port = netdev_priv(dev);
	u8 dscp = 0, pcp = 0;
	int i;

	for (i = 0; i < n; i++) {
		if (sel[i] == IEEE_8021QAZ_APP_SEL_DSCP && !dscp)
			dscp = PPE_TRUST_FIRST - i;
		else if (sel[i] == DCB_APP_SEL_PCP && !pcp)
			pcp = PPE_TRUST_FIRST - i;
		else
			return -EOPNOTSUPP;
	}
	if (dscp && pcp > dscp)
		return -EOPNOTSUPP;
	if (dscp != PPE_TRUST_FIRST && ppe_shape_active(port->ppe))
		return -EBUSY;
	port->trust_dscp = dscp;
	port->trust_pcp = pcp;
	ppe_prio_trust(port->ppe, port->id, dscp, pcp);

	return 0;
}

static int ppe_dcb_getapptrust(struct net_device *dev, u8 *sel, int *n)
{
	const struct ppe_port *port = netdev_priv(dev);
	u8 rank;

	*n = 0;
	for (rank = PPE_TRUST_FIRST; rank; rank--) {
		if (port->trust_dscp == rank)
			sel[(*n)++] = IEEE_8021QAZ_APP_SEL_DSCP;
		if (port->trust_pcp == rank)
			sel[(*n)++] = DCB_APP_SEL_PCP;
	}

	return 0;
}

/* Without this DCB would only take a note of it. */
static int ppe_dcb_setrewr(struct net_device *dev, struct dcb_app *app)
{
	return -EOPNOTSUPP;
}

static const struct dcbnl_rtnl_ops ppe_dcbnl_ops = {
	.ieee_setapp = ppe_dcb_setapp,
	.ieee_delapp = ppe_dcb_delapp,
	.dcbnl_setapptrust = ppe_dcb_setapptrust,
	.dcbnl_getapptrust = ppe_dcb_getapptrust,
	.dcbnl_setrewr = ppe_dcb_setrewr,
};

void ppe_dcb_init(struct ppe_port *port)
{
	port->dev->dcbnl_ops = &ppe_dcbnl_ops;
	port->trust_dscp = PPE_TRUST_FIRST;
	port->trust_pcp = PPE_TRUST_FIRST - 1;
}
