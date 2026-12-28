// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS search engine initialization.
 *
 * The NPU is set up as a router pipeline: every packet of an Ethernet port
 * goes through the VLAN, L2, L3/NAT and egress VLAN stages. Until entries are
 * added nothing matches there, and the packets end up at the host port as
 * they would without the NPU: the MAC table is empty (unknown destinations
 * go to the host) and the NAT tables are empty (no translation).
 */
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/iopoll.h>

#include "sf_dpns_se.h"
#include "sf_dpns_table.h"

/* clearing all SE memories takes a few hundred microseconds */
#define DPNS_SE_CLEAR_TIMEOUT_US	10000

/* ingress port table */
#define IPORT_VT_EN			BIT(4)
#define IPORT_DEFAULT_PORT		GENMASK(14, 10)
#define IPORT_CML			GENMASK(16, 15)
#define  IPORT_CML_NO_LEARNING		2
#define IPORT_ACTION			GENMASK(18, 17)
#define  IPORT_ACTION_FWD		2
#define IPORT_VALID			BIT(19)

/* egress VLAN action entries: 2 bits per tag case, see evlan_act_entry() */
#define EVACT_NONE			0
#define EVACT_REPLACE_INTF		1	/* VID of the L3 interface */
#define EVACT_REPLACE_XLT		2	/* VID of the translation entry */
#define EVACT_DEL			3
#define EVACT_IDX_XLT			0
#define EVACT_IDX_UNTAG			1
#define EVACT_IDX_INTF			2
#define EVACT_IDX_QINQ			3
#define EVACT_IDX_UNTAG_PTR		56	/* untagged ports of the VLAN */
#define EVACT_DEL_ALL			0x0fffffff

/*
 * egress VLAN translation entry, one per port: match the VID (or any VID) of
 * packets leaving the port, apply an action with the new VIDs of the entry
 */
#define EVXLT_WORDS			3
#define EVXLT_VALID_OFS			0
#define EVXLT_VALID_LEN			1
#define EVXLT_OLD_IVID_ANY_OFS		1
#define EVXLT_OLD_IVID_ANY_LEN		1
#define EVXLT_OLD_OVID_ANY_OFS		2
#define EVXLT_OLD_OVID_ANY_LEN		1
#define EVXLT_ACTION_OFS		4
#define EVXLT_ACTION_LEN		6
#define EVXLT_NEW_IVID_OFS		16
#define EVXLT_NEW_IVID_LEN		12
#define EVXLT_NEW_OVID_OFS		28
#define EVXLT_NEW_OVID_LEN		12
#define EVXLT_OLD_OVID_OFS		52
#define EVXLT_OLD_OVID_LEN		12
#define EVXLT_OPORT_OFS			64
#define EVXLT_OPORT_LEN			5

/* egress VLAN lookup entry 0: VID 0, every port a member */
#define EVLKP_WORDS			3
#define EVLKP_VALID_OFS			0
#define EVLKP_VALID_LEN			1
#define EVLKP_STP_OFS			4	/* 2 bits per port 0-9, 3 = forward */
#define EVLKP_STP_LEN			20
#define EVLKP_PORTS_OFS			51
#define EVLKP_PORTS_LEN			27

/*
 * L2 isolation entry: egress ports allowed for L2 forwarding. Entry 32 + p
 * applies to IPv4 packets from port p, entry p to all others. Routed (NAT)
 * packets are not restricted by it.
 */
#define L2ISO_WORDS			2
#define L2ISO_ALLOW_OFS			0
#define L2ISO_ALLOW_LEN			27
#define L2ISO_OFFLOAD_OFS		27
#define L2ISO_OFFLOAD_LEN		27
#define L2ISO_ENTRIES			64
#define L2ISO_PORT(p)			(p)
#define L2ISO_PORT_IP4(p)		(32 + (p))

#define DPNS_ALL_PORTS			GENMASK(DPNS_PORTS - 1, 0)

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

static void dpns_se_init_regs(struct dpns_priv *priv)
{
	u32 clk = clk_get_rate(priv->clk);

	/*
	 * port and port VLAN tables, 64 entry VLAN lookup/translation tables,
	 * VID 0 = any
	 */
	dpns_rmw(priv, SE_CONFIG0,
		 SE_IVLKP_CFG_DISABLE | SE_IVLKP_CFG_ENTR_MINUS1 |
		 SE_IVXLT_CFG_DISABLE | SE_IVXLT_CFG_ENTR_MINUS1 |
		 SE_IPSPL_ZERO_LIMIT,
		 SE_L2_VID_ZERO_MODE | SE_IPORT_TABLE_VALID |
		 SE_PORTBV_TABLE_VALID |
		 FIELD_PREP(SE_IVLKP_CFG_ENTR_MINUS1, 63) |
		 FIELD_PREP(SE_IVXLT_CFG_ENTR_MINUS1, 63));
	/* MAC hash sub-tables alternate between CRC-16 polynomials 0 and 1 */
	dpns_w32(priv, SE_CONFIG1, SE_UNUC_SPL_CNT_MODE | 0x08208208);
	/* egress VLAN tables, TPID tables, L3 interface and MAC tables */
	dpns_rmw(priv, SE_CONFIG2,
		 SE_EVXLT_CFG_DIS | SE_EVXLT_CFG_ENTR_MINUS1 |
		 SE_EVLKP_CFG_DIS_TB | SE_EVLKP_CFG_ENTR_MINUS1 |
		 SE_L2_AGE_CLR_AFTER_RD | SE_L2_SEG_NUM_MINUS1,
		 SE_EVACT_TABLE_VALID | SE_PTPID_TABLE_VALID |
		 SE_OTPID_TABLE_VALID | SE_INTF_TABLE_VALID |
		 SE_MAC_TABLE_VALID | SE_MACSPL_MODE |
		 FIELD_PREP(SE_EVXLT_CFG_ENTR_MINUS1, 63) |
		 FIELD_PREP(SE_EVLKP_CFG_ENTR_MINUS1, 63) |
		 FIELD_PREP(SE_L2_SEG_NUM_MINUS1, 9));
	/* MAC rate limiter period: one second */
	dpns_w32(priv, SE_SPL_CONFIG0, clk - 1);
	dpns_w32(priv, SE_TCAM_BLK_CONFIG0,
		 SE_TCAM_BLK_CFG(0, SE_TCAM_VFP) |
		 SE_TCAM_BLK_CFG(1, SE_TCAM_L3UC) |
		 SE_TCAM_BLK_CFG(2, SE_TCAM_L3MC) |
		 SE_TCAM_BLK_CFG(3, SE_TCAM_IACL) |
		 SE_TCAM_BLK_CFG(4, SE_TCAM_EACL));

	/*
	 * no VID 0 lookup, VLAN filtering mode 2; unknown VLANs, ports outside
	 * the VLAN and unknown destinations to the host
	 */
	/* port VLANs of VLAN-aware bridge ports, see dpns_se_port_pvid() */
	dpns_rmw(priv, NPU_IVLAN_VID_MPP_CFG, 0, IVLAN_VID_PORT_BASED_EN);
	dpns_rmw(priv, NPU_IVLAN_LKP_MPP_CFG1,
		 IVLAN_LKP_OVID0_EN | IVLAN_LKP_PFM_MODE,
		 FIELD_PREP(IVLAN_LKP_PFM_MODE, 2) | IVLAN_LKP_VLAN_MISS_UP |
		 IVLAN_LKP_PORT_MISS_UP | IVLAN_LKP_DA_MISS_UP);
	/* routed packets: a VID 0 tag means "no tag" */
	dpns_rmw(priv, NPU_EVLAN_ACT_CFG3,
		 EVLAN_L2_FWD_OVID_CFG | EVLAN_L2_FWD_IVID_CFG,
		 FIELD_PREP(EVLAN_L2_FWD_OVID_CFG, 5) |
		 FIELD_PREP(EVLAN_L2_FWD_IVID_CFG, 2) |
		 EVLAN_L3_FWD_OVID0_DEL | EVLAN_L3_FWD_IVID0_DEL);
	/* the multicast destination rewrite of the ARP stage is broken */
	dpns_rmw(priv, NPU_ARP_MPP_CFG, ARP_MC_DMAC_REPLACE_EN, 0);
	/* routed multicast: source-specific groups only, no L2 fallback */
	dpns_rmw(priv, NPU_L3_MPP_CFG, L3_MC_USE_L2_EN | L3_ASM_EN, L3_SSM_EN);
	/* look up broadcast destinations; unauthenticated 802.1X to the host */
	dpns_rmw(priv, NPU_L2_MPP_CFG2, 0, L2_BCAST_DA_SRCH | L2_X_UNAUTH_FORCE_UP);
	/* modify stage and FIFO thresholds that avoid TMU drops on back pressure */
	dpns_w32(priv, NPU_MODIFY_CORE_CFG, 0x17666);
	dpns_w32(priv, NPU_MODIFY_MHDRSD_CFG12_15, 0x3d3d3d3d);
	dpns_rmw(priv, NPU_EACL_MPP_CFG0, EACL_FIFO_AFULL_THRESH, 0x6661);
}

/* action entry fields, by tags of the packet: single outer, double */
#define EVACT_SOT_ITAG			2
#define EVACT_SOT_PRI_OTAG		4
#define EVACT_SOT_OTAG			6
#define EVACT_DT_PRI_OTAG		12
#define EVACT_DT_OTAG			14

static u32 evlan_act_entry(unsigned int single, unsigned int pri_single,
			   unsigned int dbl, unsigned int pri_dbl)
{
	return single << EVACT_SOT_OTAG | pri_single << EVACT_SOT_PRI_OTAG |
	       dbl << EVACT_DT_OTAG | pri_dbl << EVACT_DT_PRI_OTAG;
}

/*
 * Routed packets leaving @port: with @tagged, they get the VLAN tag of their
 * L3 interface (none for VID 0), otherwise all tags are removed.
 */
int dpns_se_port_tagged(struct dpns_priv *priv, unsigned int port, bool tagged)
{
	u32 xlt[EVXLT_WORDS] = {};

	DPNS_SET(xlt, EVXLT_VALID, 1);
	DPNS_SET(xlt, EVXLT_OLD_IVID_ANY, 1);
	DPNS_SET(xlt, EVXLT_OLD_OVID_ANY, 1);
	DPNS_SET(xlt, EVXLT_ACTION, tagged ? EVACT_IDX_INTF : EVACT_IDX_UNTAG);
	DPNS_SET(xlt, EVXLT_OPORT, port);

	return dpns_table_write(priv, DPNS_TABLE_EVLAN_XLT, port, xlt,
				EVXLT_WORDS);
}

/*
 * QinQ on @port: routed packets leaving it with the tag @cvid of their L3
 * interface get the outer tag @svid in front of it. Other packets miss the
 * entry and are not translated.
 */
int dpns_se_port_qinq(struct dpns_priv *priv, unsigned int port, u16 svid,
		      u16 cvid)
{
	u32 xlt[EVXLT_WORDS] = {};

	DPNS_SET(xlt, EVXLT_VALID, 1);
	DPNS_SET(xlt, EVXLT_OLD_IVID_ANY, 1);
	DPNS_SET(xlt, EVXLT_ACTION, EVACT_IDX_QINQ);
	DPNS_SET(xlt, EVXLT_NEW_IVID, cvid);
	DPNS_SET(xlt, EVXLT_NEW_OVID, svid);
	DPNS_SET(xlt, EVXLT_OLD_OVID, cvid);
	DPNS_SET(xlt, EVXLT_OPORT, port);

	return dpns_table_write(priv, DPNS_TABLE_EVLAN_XLT, port, xlt,
				EVXLT_WORDS);
}

static int dpns_se_init_tables(struct dpns_priv *priv)
{
	u32 iport = IPORT_VT_EN | IPORT_VALID |
		    FIELD_PREP(IPORT_DEFAULT_PORT, DPNS_HOST_PORT) |
		    FIELD_PREP(IPORT_CML, IPORT_CML_NO_LEARNING) |
		    FIELD_PREP(IPORT_ACTION, IPORT_ACTION_FWD);
	u32 tpid = ETH_P_8021Q, ptpid = ETH_P_8021Q << 16 | ETH_P_8021Q;
	u32 lkp[EVLKP_WORDS] = {}, iso[L2ISO_WORDS] = {};
	u32 act;
	unsigned int port, i;
	int ret = 0;

	for (port = 0; port <= DPNS_HOST_PORT && !ret; port++) {
		ret = dpns_table_write(priv, DPNS_TABLE_IVLAN_IPORT, port, &iport, 1);
		if (!ret)
			ret = dpns_table_write(priv, DPNS_TABLE_EVLAN_OTPID, port, &tpid, 1);
		if (!ret)
			ret = dpns_table_write(priv, DPNS_TABLE_EVLAN_TPID, port, &ptpid, 1);
	}
	if (ret)
		return ret;

	act = evlan_act_entry(EVACT_REPLACE_XLT, EVACT_REPLACE_XLT, EVACT_NONE,
			      EVACT_NONE);
	ret = dpns_table_write(priv, DPNS_TABLE_EVLAN_ACT, EVACT_IDX_XLT, &act, 1);
	if (ret)
		return ret;
	act = EVACT_DEL_ALL;
	ret = dpns_table_write(priv, DPNS_TABLE_EVLAN_ACT, EVACT_IDX_UNTAG, &act, 1);
	if (ret)
		return ret;
	act = evlan_act_entry(EVACT_REPLACE_INTF, EVACT_REPLACE_XLT, EVACT_NONE,
			      EVACT_NONE);
	ret = dpns_table_write(priv, DPNS_TABLE_EVLAN_ACT, EVACT_IDX_INTF, &act, 1);
	if (ret)
		return ret;
	/* single tagged: outer tag and inner tag from the translation entry */
	act = EVACT_REPLACE_XLT << EVACT_SOT_OTAG |
	      EVACT_REPLACE_XLT << EVACT_SOT_ITAG;
	ret = dpns_table_write(priv, DPNS_TABLE_EVLAN_ACT, EVACT_IDX_QINQ, &act, 1);
	if (ret)
		return ret;
	act = EVACT_DEL_ALL;
	ret = dpns_table_write(priv, DPNS_TABLE_EVLAN_ACT, EVACT_IDX_UNTAG_PTR, &act, 1);
	if (ret)
		return ret;

	/* untagged ports: packets leave without tags */
	for (port = 0; port < DPNS_PHYS_PORTS; port++) {
		ret = dpns_se_port_tagged(priv, port, false);
		if (ret)
			return ret;
	}

	DPNS_SET(lkp, EVLKP_VALID, 1);
	DPNS_SET(lkp, EVLKP_STP, GENMASK(EVLKP_STP_LEN - 1, 0));
	DPNS_SET(lkp, EVLKP_PORTS, DPNS_ALL_PORTS);
	ret = dpns_table_write(priv, DPNS_TABLE_EVLAN_LKP, 0, lkp, EVLKP_WORDS);
	if (ret)
		return ret;

	/* no L2 forwarding between the ports until they share a bridge */
	DPNS_SET(iso, L2ISO_OFFLOAD, DPNS_ALL_PORTS);
	DPNS_SET(iso, L2ISO_ALLOW, DPNS_ALL_PORTS);
	for (i = 0; i < L2ISO_PORT_IP4(0) && !ret; i++)
		ret = dpns_table_write(priv, DPNS_TABLE_L2_ISOLATION, i, iso,
				       L2ISO_WORDS);
	for (i = L2ISO_PORT_IP4(0); i < L2ISO_ENTRIES && !ret; i++)
		ret = dpns_se_port_l2_allow(priv, i - L2ISO_PORT_IP4(0), 0);

	return ret;
}

/* let the NPU switch packets from @port to @ports (and to the host) */
/* port based VLAN entry: the tag added to untagged and priority tagged packets */
#define IVPBV_WORDS			2
#define IVPBV_UNTAGGED_ACT_OFS		6
#define IVPBV_UNTAGGED_ACT_LEN		2
#define IVPBV_PRIO_ACT_OFS		22
#define IVPBV_PRIO_ACT_LEN		2
#define IVPBV_IVID_OFS			38
#define IVPBV_IVID_LEN			12
#define IVPBV_OVID_OFS			50
#define IVPBV_OVID_LEN			12
#define IVPBV_VALID_OFS			63
#define IVPBV_VALID_LEN			1
#define IVPBV_ACT_REPLACE		1
#define IVPBV_ACT_ADD			2

/*
 * Untagged and priority tagged packets received on @port belong to VLAN
 * @pvid (a VLAN-aware bridge port), none for 0.
 */
int dpns_se_port_pvid(struct dpns_priv *priv, unsigned int port, u16 pvid)
{
	u32 pbv[IVPBV_WORDS] = {};

	if (pvid) {
		DPNS_SET(pbv, IVPBV_UNTAGGED_ACT, IVPBV_ACT_ADD);
		DPNS_SET(pbv, IVPBV_PRIO_ACT, IVPBV_ACT_REPLACE);
		DPNS_SET(pbv, IVPBV_IVID, pvid);
		DPNS_SET(pbv, IVPBV_OVID, pvid);
		DPNS_SET(pbv, IVPBV_VALID, 1);
	}

	return dpns_table_write(priv, DPNS_TABLE_IVLAN_PBV, port, pbv,
				IVPBV_WORDS);
}

int dpns_se_port_l2_allow(struct dpns_priv *priv, unsigned int port, u32 ports)
{
	u32 iso[L2ISO_WORDS] = {};
	int ret;

	DPNS_SET(iso, L2ISO_OFFLOAD, DPNS_ALL_PORTS);
	DPNS_SET(iso, L2ISO_ALLOW, ports | BIT(DPNS_HOST_PORT));
	ret = dpns_table_write(priv, DPNS_TABLE_L2_ISOLATION,
			       L2ISO_PORT_IP4(port), iso, L2ISO_WORDS);
	/* the host sends to any port */
	if (!ret && port < DPNS_HOST_PORT)
		ret = dpns_table_write(priv, DPNS_TABLE_L2_ISOLATION,
				       L2ISO_PORT(port), iso, L2ISO_WORDS);

	return ret;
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

	dpns_se_init_regs(priv);
	return dpns_se_init_tables(priv);
}
