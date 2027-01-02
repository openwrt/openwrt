/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * PPE register definitions for IPQ807x.
 * Carried over from qca_ppe.h.
 */

#ifndef __IPQ807X_PPE_REGS_H
#define __IPQ807X_PPE_REGS_H

#include <linux/bitfield.h>
#include <linux/bits.h>

#define QCA_PPE_CPU_PORT	0

/* --- Global --- */
#define PPE_PORT_MUX_CTRL		0x10

/* HPPE (IPQ807x) PORT_MUX_CTRL bit layout */
#define   HPPE_PORT4_PCS_SEL		BIT(0)
#define   HPPE_PORT5_PCS_SEL		GENMASK(2, 1)
#define   HPPE_PORT5_GMAC_SEL		BIT(3)
#define   HPPE_PORT6_PCS_SEL		BIT(4)
#define   HPPE_PORT6_GMAC_SEL		BIT(5)
#define   HPPE_PORT4_PCS0		1
#define   HPPE_PORT5_PCS0		1
#define   HPPE_PORT5_PCS1		2
#define   HPPE_PORT6_PCS2		1
#define   HPPE_PORT5_GMAC_SEL_GMAC	1
#define   HPPE_PORT6_GMAC_SEL_GMAC	1

/* --- MAC CSR (base 0x001000) --- */
#define PPE_MAC_CSR_BASE		0x001000

#define PPE_GMAC_ENABLE(gmac)		(PPE_MAC_CSR_BASE + (gmac) * 0x200)
#define   PPE_MAC_ENABLE_RXMAC_EN	BIT(0)
#define   PPE_MAC_ENABLE_TXMAC_EN	BIT(1)
#define   PPE_MAC_ENABLE_DUPLEX		BIT(4)
#define   PPE_MAC_ENABLE_RX_FLOW_EN	BIT(5)
#define   PPE_MAC_ENABLE_TX_FLOW_EN	BIT(6)

#define PPE_GMAC_SPEED(gmac) \
	(PPE_MAC_CSR_BASE + (gmac) * 0x200 + 0x4)
#define   PPE_GMAC_SPEED_MASK		GENMASK(1, 0)

#define PPE_GMAC_CTRL2(gmac) \
	(PPE_MAC_CSR_BASE + (gmac) * 0x200 + 0x18)
#define   PPE_GMAC_CTRL2_MAXFR		GENMASK(21, 8)
#define   PPE_GMAC_CTRL2_CRS_SEL	BIT(6)
#define   PPE_GMAC_CTRL2_TX_THD	GENMASK(27, 24)

#define PPE_GMAC_DBG_CTRL(gmac)	(PPE_MAC_CSR_BASE + (gmac) * 0x200 + 0x1c)
#define   PPE_GMAC_DBG_CTRL_HIHG_IPG	GENMASK(15, 8)

#define PPE_GMAC_JUMBO_SIZE(gmac) \
	(PPE_MAC_CSR_BASE + (gmac) * 0x200 + 0x30)

#define PPE_GMAC_MIB_CTRL(gmac)	(PPE_MAC_CSR_BASE + (gmac) * 0x200 + 0x34)
#define   PPE_MIB_EN			BIT(0)

#define PPE_GMAC_MIB(gmac, off)	(PPE_MAC_CSR_BASE + (gmac) * 0x200 + (off))
#define   PPE_MIB_RXBROAD		0x40
#define   PPE_MIB_RXPAUSE		0x44
#define   PPE_MIB_RXMULTI		0x48
#define   PPE_MIB_RXFCSERR		0x4c
#define   PPE_MIB_RXALIGNERR		0x50
#define   PPE_MIB_RXRUNT		0x54
#define   PPE_MIB_RXFRAG		0x58
#define   PPE_MIB_RXJUMBOFCSERR	0x5c
#define   PPE_MIB_RXJUMBOALIGNERR	0x60
#define   PPE_MIB_RXPKT64		0x64
#define   PPE_MIB_RXPKT65TO127		0x68
#define   PPE_MIB_RXPKT128TO255	0x6c
#define   PPE_MIB_RXPKT256TO511	0x70
#define   PPE_MIB_RXPKT512TO1023	0x74
#define   PPE_MIB_RXPKT1024TO1518	0x78
#define   PPE_MIB_RXPKT1519TOX		0x7c
#define   PPE_MIB_RXTOOLONG		0x80
#define   PPE_MIB_RXGOODBYTE_L		0x84
#define   PPE_MIB_RXBADBYTE_L		0x8c
#define   PPE_MIB_RXUNI		0x94
#define   PPE_MIB_TXBROAD		0xa0
#define   PPE_MIB_TXPAUSE		0xa4
#define   PPE_MIB_TXMULTI		0xa8
#define   PPE_MIB_TXUNDERRUN		0xac
#define   PPE_MIB_TXPKT64		0xb0
#define   PPE_MIB_TXPKT65TO127		0xb4
#define   PPE_MIB_TXPKT128TO255	0xb8
#define   PPE_MIB_TXPKT256TO511	0xbc
#define   PPE_MIB_TXPKT512TO1023	0xc0
#define   PPE_MIB_TXPKT1024TO1518	0xc4
#define   PPE_MIB_TXPKT1519TOX		0xc8
#define   PPE_MIB_TXBYTE_L		0xcc
#define   PPE_MIB_TXCOLLISIONS		0xd4
#define   PPE_MIB_TXABORTCOL		0xd8
#define   PPE_MIB_TXMULTICOL		0xdc
#define   PPE_MIB_TXSINGLECOL		0xe0
#define   PPE_MIB_TXEXCESSIVEDEFER	0xe4
#define   PPE_MIB_TXDEFER		0xe8
#define   PPE_MIB_TXLATECOL		0xec
#define   PPE_MIB_TXUNI		0xf0

/* --- XGMAC (base 0x003000) --- */
#define PPE_MAC_XGMAC_CSR_BASE		0x003000

/*
 * MMC block: transmit counters from 0x800, receive from 0x900. Which offset
 * answers for which GMAC counter is in the MIB table in qca_ppe_main.c.
 */
#define PPE_XGMAC_MIB(xgmac, off)	(PPE_MAC_XGMAC_CSR_BASE + \
					 (xgmac) * 0x4000 + (off))

#define PPE_XGMAC_TX_CONF(xgmac) \
	(PPE_MAC_XGMAC_CSR_BASE + (xgmac) * 0x4000)
#define   PPE_XGMAC_TX_ENABLE		BIT(0)
#define   PPE_XGMAC_JABBER_DISABLE	BIT(16) /* Called JD */
#define   PPE_XGMAC_SPEED_SELECT	GENMASK(30, 29)
#define     PPE_XGMAC_SPEED_SELECT_10000 \
	FIELD_PREP_CONST(PPE_XGMAC_SPEED_SELECT, 0x0)
#define     PPE_XGMAC_SPEED_SELECT_5000 \
	FIELD_PREP_CONST(PPE_XGMAC_SPEED_SELECT, 0x1)
#define     PPE_XGMAC_SPEED_SELECT_2500 \
	FIELD_PREP_CONST(PPE_XGMAC_SPEED_SELECT, 0x2)
#define     PPE_XGMAC_SPEED_SELECT_1000 \
	FIELD_PREP_CONST(PPE_XGMAC_SPEED_SELECT, 0x3)
#define   PPE_XGMAC_USXGMII_SELECT	BIT(31)

#define PPE_XGMAC_RX_CONF(xgmac) \
	(PPE_MAC_XGMAC_CSR_BASE + (xgmac) * 0x4000 + 0x4)
#define   PPE_XGMAC_RX_ENABLE		BIT(0)
#define   PPE_XGMAC_AUTO_CRC_STRIP	BIT(1) /* Called ACS */
#define   PPE_XGMAC_CRC_STRIP_TYPE	BIT(2) /* Called CST */
#define   PPE_XGMAC_GMII_MPLS_LAYER_CK	BIT(6) /* Called GMPSLCE */
#define   PPE_XGMAC_WATCHDOG_DISABLE	BIT(7) /* Called WD */
#define   PPE_XGMAC_LOOPBACK		BIT(10) /* Called LM */
#define   PPE_XGMAC_GIANT_SIZE_LIMIT	GENMASK(29, 16) /* Called GPSL */

#define PPE_XGMAC_PACKET_FILTER(xgmac) \
	(PPE_MAC_XGMAC_CSR_BASE + (xgmac) * 0x4000 + 0x8)
#define   PPE_XGMAC_PROMISCUOUS		BIT(0) /* Called PR */
#define   PPE_XGMAC_PASS_CONTROL_FRAME	GENMASK(7, 6) /* Called PCF */
#define   PPE_XGMAC_RATE_ADAPTATION	BIT(31) /* Called RA */

#define PPE_XGMAC_WATCHDOG_TIMEOUT(xgmac) \
	(PPE_MAC_XGMAC_CSR_BASE + (xgmac) * 0x4000 + 0xc)
#define   PPE_XGMAC_WATCHDOG_THRESHOLD	GENMASK(3, 0)
#define   PPE_XGMAC_WATCHDOG_ENABLE	BIT(8)

#define PPE_XGMAC_TX_FLOW_CTRL(xgmac) \
	(PPE_MAC_XGMAC_CSR_BASE + (xgmac) * 0x4000 + 0x70)
#define   PPE_XGMAC_TX_FLOW_ENABLE	BIT(1)
#define   PPE_XGMAC_PAUSE_TIME		GENMASK(31, 16)

#define PPE_XGMAC_RX_FLOW_CTRL(xgmac) \
	(PPE_MAC_XGMAC_CSR_BASE + (xgmac) * 0x4000 + 0x90)
#define   PPE_XGMAC_RX_FLOW_ENABLE	BIT(0)

/* --- PRX (base 0x00b000) --- */
#define PPE_PRX_BASE			0x00b000

#define PPE_PRX_TDM_CTRL		(PPE_PRX_BASE + 0x0)
#define   PPE_TDM_DEPTH		GENMASK(7, 0)
#define   PPE_TDM_EN			BIT(31)

#define PPE_PRX_TDM_CFG(i)		(PPE_PRX_BASE + 0x1000 + (i) * 0x10)
#define   PPE_TDM_PORT_NUM		GENMASK(3, 0)
#define   PPE_TDM_DIR			BIT(4)
#define   PPE_TDM_VALID		BIT(5)

/* --- PTX (base 0x020000) --- */
#define PPE_PTX_BASE			0x020000

#define PPE_EG_VSI_TAG(vsi)		(PPE_PTX_BASE + (vsi) * 0x4)
#define   PPE_EG_VSI_TAG_UNMODIFIED	0xaaaa

#define PPE_EG_BRIDGE_CONFIG		(PPE_PTX_BASE + 0x6000)
#define   PPE_EG_L2_EDIT_EN		BIT(1)
#define   PPE_EG_QUEUE_CNT_EN		BIT(2)

#define PPE_PORT_EG_VLAN(port)		(PPE_PTX_BASE + 0x420 + (port) * 0x4)
#define   PPE_PORT_EG_VLAN_CTAG_MODE	GENMASK(2, 1)
#define   PPE_PORT_EG_VLAN_STAG_MODE	GENMASK(4, 3)
#define   PPE_PORT_EG_VLAN_TX_CNT_EN	BIT(8)

#define PPE_EG_UNTOUCHED		3

/* --- L2 (base 0x060000) --- */
#define PPE_L2_BASE			0x060000

#define PPE_FDB_OP			(PPE_L2_BASE + 0x8)
#define PPE_FDB_OP_RSLT			(PPE_L2_BASE + 0x20)

#define PPE_CST_STATE(port)		(PPE_L2_BASE + 0x100 + (port) * 0x4)
#define   PPE_STP_FORWARDING		3

#define PPE_PORT_BRIDGE_CTRL(port)	(PPE_L2_BASE + 0x300 + (port) * 0x4)
#define   PPE_BRIDGE_NEW_LRN_EN	BIT(0)
#define   PPE_BRIDGE_STA_MOVE_EN	BIT(3)
#define   PPE_BRIDGE_PORT_ISOL		GENMASK(15, 8)
#define   PPE_PORT_BRIDGE_CTRL_TXMAC_EN	BIT(16)

#define PPE_PORT_QOS_CTRL(port)		(PPE_L2_BASE + 0x900 + (port) * 0x10)
#define   PPE_PORT_QOS_PCP_GRP		BIT(0)
#define   PPE_PORT_QOS_DSCP_GRP		BIT(1)
#define   PPE_PORT_QOS_FLOW_GRP		BIT(2)
#define   PPE_PORT_QOS_DSCP_PREC	GENMASK(5, 3)
#define   PPE_PORT_QOS_PCP_PREC		GENMASK(8, 6)
#define   PPE_PORT_QOS_PREHEADER_PREC	GENMASK(11, 9)
#define   PPE_PORT_QOS_FLOW_PREC	GENMASK(14, 12)
#define   PPE_PORT_QOS_ACL_PREC		GENMASK(17, 15)

#define PPE_MC_MTU_CTRL(port)		(PPE_L2_BASE + 0xa00 + (port) * 0x4)
#define   PPE_MC_MTU_CTRL_MTU		GENMASK(13, 0)
#define   PPE_MC_MTU_CTRL_TX_CNT_EN	BIT(16)

#define PPE_RFDB_TBL(idx)		(PPE_L2_BASE + 0x1000 + (idx) * 0x8)

#define PPE_APP_CTRL(idx)		(PPE_L2_BASE + 0x1400 + (idx) * 0x10)

#define PPE_VSI_TBL(vsi)		(PPE_L2_BASE + 0x1800 + (vsi) * 0x10)
#define   PPE_VSI_TBL_MEMBER		GENMASK(7, 0)
#define   PPE_VSI_TBL_UUC		GENMASK(15, 8)
#define   PPE_VSI_TBL_UMC		GENMASK(23, 16)
#define   PPE_VSI_TBL_BC		GENMASK(31, 24)

#define PPE_MRU_MTU_CTRL(port, stride) \
	(PPE_L2_BASE + 0x3000 + (port) * (stride))
#define   PPE_MRU_MTU_CTRL_WORDS	2
#define   PPE_MRU_MTU_CTRL_MRU		GENMASK(13, 0)
#define   PPE_MRU_MTU_CTRL_MTU		GENMASK(29, 16)
#define   PPE_MRU_MTU_CTRL_RX_CNT_EN	BIT(0)
#define   PPE_MRU_MTU_CTRL_TX_CNT_EN	BIT(1)

/* --- L3 (base 0x200000) --- */
#define PPE_L3_BASE			0x200000

#define PPE_L3_VP_PORT_TBL(port)	(PPE_L3_BASE + 0x1000 + (port) * 0x10)
#define   PPE_L3_VP_VSI_VALID		BIT(9)
#define   PPE_L3_VP_VSI		GENMASK(14, 10)

/* --- Traffic Manager (base 0x400000) --- */
#define PPE_TM_BASE			0x400000

#define PPE_TM_TDM_DEPTH		(PPE_TM_BASE + 0x0)
#define   PPE_TM_TDM_DEPTH_MASK	GENMASK(7, 0)

#define PPE_TM_L0_FLOW_MAP(i)		(PPE_TM_BASE + 0x2000 + (i) * 0x10)
#define   PPE_L0_SP_ID			GENMASK(5, 0)
#define   PPE_L0_C_PRI			GENMASK(8, 6)
#define   PPE_L0_E_PRI			GENMASK(11, 9)
#define   PPE_L0_C_DRR_WT		GENMASK(21, 12)
#define   PPE_L0_E_DRR_WT		GENMASK(31, 22)

#define PPE_TM_L0_C_SP(i)		(PPE_TM_BASE + 0x4000 + (i) * 0x10)
#define PPE_TM_L0_E_SP(i)		(PPE_TM_BASE + 0x6000 + (i) * 0x10)
#define   PPE_L0_SP_DRR_ID		GENMASK(7, 0)

#define PPE_TM_L0_PORT_MAP(i)		(PPE_TM_BASE + 0x8000 + (i) * 0x10)
#define   PPE_L0_PORT_NUM		GENMASK(3, 0)

#define PPE_TM_RING_Q_MAP(r)		(PPE_TM_BASE + 0x2a000 + (r) * 0x40)
#define   PPE_RING_Q_MAP_WORDS		10

#define PPE_TM_L1_FLOW_MAP(i)		(PPE_TM_BASE + 0x40000 + (i) * 0x10)
#define   PPE_L1_SP_ID			GENMASK(3, 0)
#define   PPE_L1_C_PRI			GENMASK(6, 4)
#define   PPE_L1_E_PRI			GENMASK(9, 7)
#define   PPE_L1_C_DRR_WT		GENMASK(19, 10)
#define   PPE_L1_E_DRR_WT		GENMASK(29, 20)

#define PPE_TM_L1_C_SP(i)		(PPE_TM_BASE + 0x42000 + (i) * 0x10)
#define PPE_TM_L1_E_SP(i)		(PPE_TM_BASE + 0x44000 + (i) * 0x10)
#define   PPE_L1_SP_DRR_ID		GENMASK(5, 0)

#define PPE_TM_L1_PORT_MAP(i)		(PPE_TM_BASE + 0x46000 + (i) * 0x10)
#define   PPE_L1_PORT_NUM		GENMASK(3, 0)

#define PPE_TM_PSCH_TDM(i)		(PPE_TM_BASE + 0x7a000 + (i) * 0x10)
#define   PPE_PSCH_DES_PORT		GENMASK(3, 0)
#define   PPE_PSCH_ENS_PORT		GENMASK(7, 4)
#define   PPE_PSCH_ENS_PORT_BMP	GENMASK(15, 8)

/* --- Buffer Manager (base 0x600000) --- */
/*
 * How the hash that spreads flows over the CPU port's queues is worked out:
 * one set for IPv6 and one for IPv4. Same addresses as on IPQ9574.
 */
#define PPE_RSS_HASH_MASK		0xb4318
#define PPE_RSS_HASH_SEED		0xb431c
#define PPE_RSS_HASH_MIX(i)		(0xb4320 + (i) * 0x4)
#define   PPE_RSS_HASH_MIX_ENTRIES	11
#define PPE_RSS_HASH_FIN(i)		(0xb4350 + (i) * 0x4)
#define   PPE_RSS_HASH_FIN_ENTRIES	5
#define PPE_RSS_HASH_MASK_IPV4		0xb4380
#define PPE_RSS_HASH_SEED_IPV4		0xb4384
#define PPE_RSS_HASH_MIX_IPV4(i)	(0xb4390 + (i) * 0x4)
#define   PPE_RSS_HASH_MIX_IPV4_ENTRIES	5
#define PPE_RSS_HASH_FIN_IPV4(i)	(0xb43b0 + (i) * 0x4)
#define   PPE_RSS_HASH_MASK_VAL		GENMASK(20, 0)
#define   PPE_RSS_HASH_MIX_VAL		GENMASK(4, 0)
#define   PPE_RSS_HASH_FIN_INNER	GENMASK(4, 0)
#define   PPE_RSS_HASH_FIN_OUTER	GENMASK(9, 5)

#define PPE_BM_BASE			0x600000

#define PPE_BM_FC_MODE(i)		(PPE_BM_BASE + 0x100 + (i) * 0x4)
#define   PPE_BM_FC_EN			BIT(0)

#define PPE_BM_GROUP_ID(i)		(PPE_BM_BASE + 0x180 + (i) * 0x4)

#define PPE_BM_SHARED_GRP(g)		(PPE_BM_BASE + 0x290 + (g) * 0x4)
#define   PPE_BM_SHARED_LIMIT		GENMASK(10, 0)

#define PPE_BM_PORT_FC_W0(i)		(PPE_BM_BASE + 0x1000 + (i) * 0x10)
#define PPE_BM_PORT_FC_W1(i) \
	(PPE_BM_BASE + 0x1000 + (i) * 0x10 + 0x4)
#define   PPE_BM_REACT_LIMIT		GENMASK(8, 0)
#define   PPE_BM_RESUME_OFF		GENMASK(28, 18)
#define   PPE_BM_CEILING_LO		GENMASK(31, 29)
#define   PPE_BM_CEILING_HI		GENMASK(7, 0)
#define   PPE_BM_WEIGHT		GENMASK(10, 8)
#define   PPE_BM_DYNAMIC		BIT(11)

/* --- Queue Manager (base 0x800000) --- */
#define PPE_QM_BASE			0x800000

/*
 * What each unicast queue dropped: six counters for a queue, the frames in
 * the first word of each, 32 bits wide and not cleared by reading
 */
#define PPE_QM_UNI_DROP_COUNTERS	6
#define PPE_QM_UNI_DROP_CNT(q, i) \
	(PPE_QM_BASE + 0x1e0000 + \
	 ((q) * PPE_QM_UNI_DROP_COUNTERS + (i)) * 0x10)
#define PPE_QM_UCAST_MAP(i)		(PPE_QM_BASE + 0x10000 + (i) * 0x10)
#define   PPE_QM_PROFILE_ID		GENMASK(3, 0)
#define   PPE_QM_QUEUE_ID		GENMASK(11, 4)

#define PPE_QM_UCAST_HASH_MAP(i)	(PPE_QM_BASE + 0x30000 + (i) * 0x10)
#define   PPE_QM_HASH_CLASS		GENMASK(3, 0)

#define PPE_QM_UCAST_PRI_MAP(i)	(PPE_QM_BASE + 0x42000 + (i) * 0x10)
#define   PPE_QM_PRI_CLASS		GENMASK(3, 0)

#define PPE_QM_AC_UNI_W0(i)		(PPE_QM_BASE + 0x48000 + (i) * 0x10)
#define PPE_QM_AC_UNI_W1(i) \
	(PPE_QM_BASE + 0x48000 + (i) * 0x10 + 0x4)
#define PPE_QM_AC_UNI_W2(i) \
	(PPE_QM_BASE + 0x48000 + (i) * 0x10 + 0x8)
#define PPE_QM_AC_UNI_W3(i) \
	(PPE_QM_BASE + 0x48000 + (i) * 0x10 + 0xc)
#define   PPE_AC_EN			BIT(0)
#define   PPE_AC_SHARED_DYNAMIC	BIT(17)
#define   PPE_AC_SHARED_WEIGHT		GENMASK(20, 18)
#define   PPE_AC_SHARED_CEILING	GENMASK(31, 21)
#define   PPE_AC_GRN_RESUME_OFF	GENMASK(23, 13)

#define PPE_QM_AC_MUL_W0(i)		(PPE_QM_BASE + 0x4a000 + (i) * 0x10)
#define PPE_QM_AC_MUL_W1(i) \
	(PPE_QM_BASE + 0x4a000 + (i) * 0x10 + 0x4)
#define PPE_QM_AC_MUL_W2(i) \
	(PPE_QM_BASE + 0x4a000 + (i) * 0x10 + 0x8)
#define   PPE_AC_MUL_EN		BIT(0)
#define   PPE_AC_MUL_CEILING		GENMASK(26, 16)
#define   PPE_AC_MUL_GRN_MAX_LO	GENMASK(31, 27)
#define   PPE_AC_MUL_GRN_MAX_HI	GENMASK(5, 0)
#define   PPE_AC_MUL_GRN_RESUME_HI	GENMASK(17, 11)

#define PPE_QM_AC_GRP_W0(g)		(PPE_QM_BASE + 0x4c000 + (g) * 0x10)
#define PPE_QM_AC_GRP_W1(g) \
	(PPE_QM_BASE + 0x4c000 + (g) * 0x10 + 0x4)
#define PPE_QM_AC_GRP_W2(g) \
	(PPE_QM_BASE + 0x4c000 + (g) * 0x10 + 0x8)
#define   PPE_AC_GRP_LIMIT		GENMASK(14, 4)

/* --- FDB fields --- */
#define PPE_FDB_OP_TYPE			GENMASK(7, 5)

#define PPE_FDB_RSLT_CMD_ID		GENMASK(3, 0)

/* --- Constants --- */
#define PPE_NUM_PORTS			8
#define PPE_MAX_SP_PRI			8
#define PPE_L0_QUEUES			300
#define PPE_L0_UCAST_QUEUES		256

#define PPE_BM_PORTS			15
#define PPE_BM_PHY_START		8

#define PPE_VSI_MAX			32
#define PPE_DEFAULT_MTU			1514
#define PPE_MAX_FRAME_SIZE		12288

#define PPE_FDB_OP_FLUSH		4

#define PPE_EG_UNMODIFIED		2

#define PPE_MAX_SERVICE_CODES		256
#define PPE_MAX_CPU_CODES		256
#define PPE_MAX_VPORT			256

#define QM_VP_PORT_OFFSET		0
#define QM_CPU_CODE_OFFSET		1024
#define QM_SERVICE_CODE_OFFSET		2048

#endif /* __IPQ807X_PPE_REGS_H */
