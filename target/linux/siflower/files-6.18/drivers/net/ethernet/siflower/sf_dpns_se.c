// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS search engine initialization.
 */
#include <linux/bitfield.h>
#include <linux/iopoll.h>

#include "sf_dpns_se.h"
#include "sf_dpns_table.h"

/* clearing all SE memories takes a few hundred microseconds */
#define DPNS_SE_CLEAR_TIMEOUT_US	10000

/* ingress port table: forward every Ethernet port to the host */
#define IPORT_DEFAULT_PORT		GENMASK(14, 10)
#define IPORT_ACTION			GENMASK(18, 17)
#define  IPORT_ACTION_CPU		1
#define IPORT_VALID			BIT(19)

static int dpns_se_clear(struct dpns_priv *priv)
{
	u32 val;
	int ret;

	dpns_w32(priv, SE_CLR_RAM_CTRL, SE_CLR_RAM_ALL);
	dpns_w32(priv, SE_TCAM_CLR, SE_TCAM_CLR_ALL);

	ret = readl_poll_timeout(priv->ioaddr + SE_CLR_RAM_CTRL, val, !val,
				 10, DPNS_SE_CLEAR_TIMEOUT_US);
	if (ret)
		return ret;

	return readl_poll_timeout(priv->ioaddr + SE_TCAM_CLR, val, !val, 10,
				  DPNS_SE_CLEAR_TIMEOUT_US);
}

static int dpns_se_init_iports(struct dpns_priv *priv)
{
	u32 entry = FIELD_PREP(IPORT_ACTION, IPORT_ACTION_CPU) | IPORT_VALID;
	unsigned int port;
	int ret;

	dpns_rmw(priv, SE_CONFIG0, SE_IPSPL_ZERO_LIMIT, SE_IPORT_TABLE_VALID);
	for (port = 0; port < DPNS_PHYS_PORTS; port++) {
		ret = dpns_table_write(priv, DPNS_TABLE_IVLAN_IPORT, port,
				       &entry, 1);
		if (ret)
			return ret;
	}

	return 0;
}

int dpns_se_init(struct dpns_priv *priv)
{
	int ret;

	ret = dpns_se_clear(priv);
	if (ret)
		return ret;

	/* ARP packets the NPU considers invalid go to the host */
	dpns_rmw(priv, PKT_ERR_STG_CFG2, ARP_REQ_ERR_OP | ARP_REPLY_ERR_OP,
		 ARP_REQ_ERR_UP | ARP_REPLY_ERR_UP);

	return dpns_se_init_iports(priv);
}
