/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_REGS_H__
#define __PPE_REGS_H__

#include <linux/bitfield.h>
#include <linux/bits.h>

/*
 * Every table and register the driver configures or counts with:
 * name, address, entries, distance of two entries, words of an entry, words
 * written per entry, kind. An entry takes effect with the write of its last
 * word. The classifier's entries do so with the last word of their slot, which
 * is longer than what is implemented.
 *
 * PPE_CFG entries have a shadow, which is what an entry is changed from.
 * PPE_CNT entries are counters or state that the hardware changes.
 *
 * The numbers are those of IPQ8074; struct ppe_soc names what differs.
 */
#define PPE_TABLES(T) \
	/* Global */ \
	T(CLK_GATE,         0x000008,    1, 0x0004,  1,  1, PPE_CFG) \
	T(PORT_MUX,         0x000010,    1, 0x0004,  1,  1, PPE_CFG) \
	T(LPI_ENABLE,       0x000400,    1, 0x0004,  1,  1, PPE_CFG) \
	T(LPI_TIMER,        0x000404,    6, 0x0004,  1,  1, PPE_CFG) \
	T(LPI_1US,          0x000430,    1, 0x0004,  1,  1, PPE_CFG) \
	/* MACs; the index is the MAC, port - 1 for a GMAC and port - 5 for an XGMAC */ \
	T(GMAC_ENABLE,      0x001000,    6, 0x0200,  1,  1, PPE_CFG) \
	T(GMAC_SPEED,       0x001004,    6, 0x0200,  1,  1, PPE_CFG) \
	T(GMAC_CTRL2,       0x001018,    6, 0x0200,  1,  1, PPE_CFG) \
	T(GMAC_DBG_CTRL,    0x00101c,    6, 0x0200,  1,  1, PPE_CFG) \
	T(GMAC_JUMBO,       0x001030,    6, 0x0200,  1,  1, PPE_CFG) \
	T(GMAC_MIB_CTRL,    0x001034,    6, 0x0200,  1,  1, PPE_CFG) \
	T(LPBK_ENABLE,      0x001a00,    0, 0x0200,  1,  1, PPE_CFG) \
	T(LPBK_PPS,         0x001a0c,    0, 0x0200,  1,  1, PPE_CFG) \
	T(PORT_PARSING,     0x002000,    8, 0x0004,  1,  1, PPE_CFG) \
	T(XGMAC_TX_CONF,    0x003000,    2, 0x4000,  1,  1, PPE_CFG) \
	T(XGMAC_RX_CONF,    0x003004,    2, 0x4000,  1,  1, PPE_CFG) \
	T(XGMAC_FILTER,     0x003008,    2, 0x4000,  1,  1, PPE_CFG) \
	T(XGMAC_WATCHDOG,   0x00300c,    2, 0x4000,  1,  1, PPE_CFG) \
	T(XGMAC_TX_FC,      0x003070,    2, 0x4000,  1,  1, PPE_CFG) \
	T(XGMAC_RX_FC,      0x003090,    2, 0x4000,  1,  1, PPE_CFG) \
	/* Ingress parser, receive scheduling and VLAN */ \
	T(L4_EXCEP_FLAGS,   0x002028,    4, 0x0004,  1,  1, PPE_CFG) \
	T(ACL_UDF,          0x002038,   12, 0x0004,  1,  1, PPE_CFG) \
	T(TRUNK_HASH,       0x002068,    1, 0x0004,  1,  1, PPE_CFG) \
	T(PRX_TDM_CTRL,     0x00b000,    1, 0x0004,  1,  1, PPE_CFG) \
	T(PRX_TDM,          0x00c000,  128, 0x0010,  1,  1, PPE_CFG) \
	T(PORT_VLAN_CFG,    0x00f050,    8, 0x0004,  1,  1, PPE_CFG) \
	T(XLT_RULE,         0x011000,   64, 0x0010,  3,  3, PPE_CFG) \
	T(XLT_ACTION,       0x013000,   64, 0x0010,  2,  2, PPE_CFG) \
	T(SERVICE,          0x015000,  256, 0x0010,  2,  2, PPE_CFG) \
	/* Egress editor */ \
	T(EG_VSI_TAG,       0x020000,   32, 0x0004,  1,  1, PPE_CFG) \
	T(EG_XLT_RULE,      0x020200,   64, 0x0008,  2,  2, PPE_CFG) \
	T(PORT_EG_VLAN,     0x020420,    8, 0x0004,  1,  1, PPE_CFG) \
	T(EG_BRIDGE,        0x026000,    1, 0x0004,  1,  1, PPE_CFG) \
	T(EG_XLT_ACTION,    0x02d000,   64, 0x0008,  2,  2, PPE_CFG) \
	T(EG_L3_IF,         0x02e000,  256, 0x0010,  3,  3, PPE_CFG) \
	/* Bridge and classifier actions */ \
	T(AGE_TIMER,        0x060034,    1, 0x0004,  1,  1, PPE_CFG) \
	T(L2_GLOBAL,        0x060038,    1, 0x0004,  1,  1, PPE_CFG) \
	T(MIRROR,           0x060040,    1, 0x0004,  1,  1, PPE_CFG) \
	T(TRUNK_FILTER,     0x060050,    2, 0x0004,  1,  1, PPE_CFG) \
	T(TRUNK_MEMBER,     0x060060,    2, 0x0004,  1,  1, PPE_CFG) \
	T(CST_STATE,        0x060100,    8, 0x0004,  1,  1, PPE_CFG) \
	T(PORT_BRIDGE,      0x060300,    8, 0x0004,  1,  1, PPE_CFG) \
	T(LEARN_LIMIT,      0x060400,    8, 0x0004,  1,  1, PPE_CFG) \
	T(LEARNED,          0x060500,    8, 0x0004,  1,  1, PPE_CNT) \
	T(PORT_TRUNK,       0x060600,    8, 0x0004,  1,  1, PPE_CFG) \
	T(PORT_IN_FORWARD,  0x060700,    8, 0x0004,  1,  1, PPE_CFG) \
	T(PORT_MIRROR,      0x060800,    8, 0x0004,  1,  1, PPE_CFG) \
	T(PORT_QOS,         0x060900,    8, 0x0010,  1,  1, PPE_CFG) \
	T(MC_MTU,           0x060a00,    8, 0x0004,  1,  1, PPE_CFG) \
	T(PCP_QOS0,         0x060b00,   16, 0x0004,  1,  1, PPE_CFG) \
	T(PCP_QOS1,         0x060c00,   16, 0x0004,  1,  1, PPE_CFG) \
	T(FLOW_QOS0,        0x060d00,   32, 0x0004,  1,  1, PPE_CFG) \
	T(FLOW_QOS1,        0x060e00,   32, 0x0004,  1,  1, PPE_CFG) \
	T(RFDB,             0x061000,   32, 0x0008,  2,  2, PPE_CFG) \
	T(APP_CTRL,         0x061400,   32, 0x0010,  3,  3, PPE_CFG) \
	T(VSI,              0x061800,   32, 0x0010,  2,  2, PPE_CFG) \
	T(DSCP_QOS0,        0x062000,   64, 0x0010,  1,  1, PPE_CFG) \
	T(DSCP_QOS1,        0x062800,   64, 0x0010,  1,  1, PPE_CFG) \
	T(MRU_MTU,          0x063000,  256, 0x0008,  2,  2, PPE_CFG) \
	T(L2_SERVICE,       0x064000,  256, 0x0010,  1,  1, PPE_CFG) \
	T(ACL_ACTION,       0x068000,  512, 0x0020,  5,  8, PPE_CFG) \
	/* IPQ6018: priorities by flow, TOS byte and VLAN tag */ \
	T(PRIO_MAP,         0x080000,    0, 0x0010,  2,  2, PPE_CFG) \
	/* Classifier rules and hash */ \
	T(ACL_RULE,         0x0b0000,  512, 0x0010,  3,  4, PPE_CFG) \
	T(ACL_MASK,         0x0b2000,  512, 0x0010,  2,  4, PPE_CFG) \
	T(ACL_EXT1,         0x0b4000,   64, 0x0004,  1,  1, PPE_CFG) \
	T(ACL_EXT2,         0x0b4100,   64, 0x0004,  1,  1, PPE_CFG) \
	T(ACL_EXT4,         0x0b4200,   64, 0x0004,  1,  1, PPE_CFG) \
	T(RSS_MASK,         0x0b4318,    1, 0x0004,  1,  1, PPE_CFG) \
	T(RSS_SEED,         0x0b431c,    1, 0x0004,  1,  1, PPE_CFG) \
	T(RSS_MIX,          0x0b4320,   11, 0x0004,  1,  1, PPE_CFG) \
	T(RSS_FIN,          0x0b4350,    5, 0x0004,  1,  1, PPE_CFG) \
	T(RSS_MASK_V4,      0x0b4380,    1, 0x0004,  1,  1, PPE_CFG) \
	T(RSS_SEED_V4,      0x0b4384,    1, 0x0004,  1,  1, PPE_CFG) \
	T(RSS_MIX_V4,       0x0b4390,    5, 0x0004,  1,  1, PPE_CFG) \
	T(RSS_FIN_V4,       0x0b43b0,    5, 0x0004,  1,  1, PPE_CFG) \
	/* Policer and counters */ \
	T(CMPST_LEN,        0x100000,    8, 0x0004,  1,  1, PPE_CFG) \
	T(DROP_BYPASS,      0x100020,    1, 0x0004,  1,  1, PPE_CFG) \
	T(METER_SLOT,       0x100040,    1, 0x0004,  1,  1, PPE_CFG) \
	T(ACL_METER,        0x104000,  512, 0x0010,  4,  4, PPE_CFG) \
	T(ACL_METER_CREDIT, 0x108000,  512, 0x0010,  2,  2, PPE_CNT) \
	T(PORT_METER,       0x10c000,    8, 0x0010,  4,  4, PPE_CFG) \
	T(PORT_METER_CREDIT, 0x10d000,    8, 0x0010,  2,  2, PPE_CNT) \
	T(PORT_METER_CNT,   0x10e000,   24, 0x0010,  3,  3, PPE_CNT) \
	T(ACL_METER_CNT,    0x110000, 1536, 0x0010,  3,  3, PPE_CNT) \
	T(FLOW_CNT,         0x120000, 4096, 0x0010,  3,  3, PPE_CNT) \
	T(L3_IF_CNT,        0x140000,  512, 0x0020,  5,  5, PPE_CNT) \
	T(CODE_CNT,         0x160000, 1280, 0x0010,  3,  3, PPE_CNT) \
	T(ACL_CNT,          0x174000,  512, 0x0010,  3,  3, PPE_CNT) \
	T(VLAN_CNT,         0x178000,   64, 0x0010,  3,  3, PPE_CNT) \
	T(VSI_CNT,          0x17c000,   32, 0x0020,  5,  5, PPE_CNT) \
	T(PORT_TX_DROP_CNT, 0x17d000,    8, 0x0010,  3,  3, PPE_CNT) \
	T(VP_TX_DROP_CNT,   0x17e000,  256, 0x0010,  3,  3, PPE_CNT) \
	T(EG_VSI_CNT,       0x020600,   32, 0x0010,  3,  3, PPE_CNT) \
	T(PORT_TX_CNT,      0x020900,    8, 0x0010,  3,  3, PPE_CNT) \
	T(VP_TX_CNT,        0x021000,  256, 0x0010,  3,  3, PPE_CNT) \
	T(QUEUE_TX_CNT,     0x024000,  300, 0x0010,  3,  3, PPE_CNT) \
	/* Routing */ \
	T(MY_MAC,           0x200000,    8, 0x0008,  2,  2, PPE_CFG) \
	T(L3_VSI,           0x200040,   32, 0x0004,  1,  1, PPE_CFG) \
	T(FLOW_CTRL1,       0x20036c,    3, 0x0004,  1,  1, PPE_CFG) \
	T(PUB_IP,           0x200378,   16, 0x0004,  1,  1, PPE_CFG) \
	T(L3_ROUTE_CTRL,    0x200344,    1, 0x0004,  1,  1, PPE_CFG) \
	T(L3_EXCEP_CMD,     0x200544,   72, 0x0004,  1,  1, PPE_CFG) \
	T(L3_EXCEP_ROUTE,   0x200664,   72, 0x0004,  1,  1, PPE_CFG) \
	T(L3_EXCEP_L2,      0x200784,   72, 0x0004,  1,  1, PPE_CFG) \
	T(L3_EXCEP_FLOW,    0x2009c4,   72, 0x0004,  1,  1, PPE_CFG) \
	T(PPPOE_SESSION,    0x200c20,   16, 0x0004,  1,  1, PPE_CFG) \
	T(PPPOE_EXT,        0x200c60,   16, 0x0004,  1,  1, PPE_CFG) \
	T(PPPOE_EXT1,       0x200ca0,   16, 0x0004,  1,  1, PPE_CFG) \
	T(L3_PORT,          0x201000,  256, 0x0010,  3,  3, PPE_CFG) \
	T(IN_L3_IF,         0x202000,  256, 0x0008,  2,  2, PPE_CFG) \
	T(HOST_FLAT,        0x220000, 6144, 0x0010,  3,  3, PPE_CNT) \
	T(FLOW_FLAT,        0x240000, 4096, 0x0020,  5,  5, PPE_CNT) \
	T(NEXTHOP,          0x260000, 2560, 0x0010,  4,  4, PPE_CFG) \
	T(FLOW_CTRL0,       0x200368,    1, 0x0004,  1,  1, PPE_CFG) \
	/* Scheduler and shapers */ \
	T(TM_TDM_DEPTH,     0x400000,    1, 0x0004,  1,  1, PPE_CFG) \
	T(IPG_PRE_LEN,      0x400008,    1, 0x0004,  1,  1, PPE_CFG) \
	T(SHP_SLOT_L0,      0x400010,    1, 0x0004,  1,  1, PPE_CFG) \
	T(SHP_SLOT_L1,      0x400014,    1, 0x0004,  1,  1, PPE_CFG) \
	T(SHP_SLOT_PORT,    0x400018,    1, 0x0004,  1,  1, PPE_CFG) \
	T(L0_FLOW_MAP,      0x402000,  300, 0x0010,  1,  1, PPE_CFG) \
	T(L0_C_SP,          0x404000,  512, 0x0010,  1,  1, PPE_CFG) \
	T(L0_E_SP,          0x406000,  512, 0x0010,  1,  1, PPE_CFG) \
	T(L0_PORT_MAP,      0x408000,  300, 0x0010,  1,  1, PPE_CFG) \
	T(L0_CREDIT,        0x41a000,  300, 0x0010,  2,  2, PPE_CNT) \
	T(L0_SHAPER,        0x41c000,  300, 0x0010,  3,  3, PPE_CFG) \
	T(RING_QUEUE_MAP,   0x42a000,   24, 0x0040, 10, 10, PPE_CFG) \
	T(DEQ_DIS,          0x430000,  300, 0x0010,  1,  1, PPE_CFG) \
	T(L1_FLOW_MAP,      0x440000,   64, 0x0010,  1,  1, PPE_CFG) \
	T(L1_C_SP,          0x442000,   64, 0x0010,  1,  1, PPE_CFG) \
	T(L1_E_SP,          0x444000,   64, 0x0010,  1,  1, PPE_CFG) \
	T(L1_PORT_MAP,      0x446000,   64, 0x0010,  1,  1, PPE_CFG) \
	T(L1_CREDIT,        0x45c000,   64, 0x0010,  2,  2, PPE_CNT) \
	T(L1_SHAPER,        0x45e000,   64, 0x0010,  3,  3, PPE_CFG) \
	T(PORT_SHAPER_SIGN, 0x470000,    8, 0x0010,  1,  1, PPE_CNT) \
	T(PORT_CREDIT,      0x472000,    8, 0x0010,  1,  1, PPE_CNT) \
	T(PORT_SHAPER,      0x474000,    8, 0x0010,  2,  2, PPE_CFG) \
	T(PSCH_TDM,         0x47a000,  128, 0x0010,  1,  1, PPE_CFG) \
	/* Buffer manager */ \
	T(BM_FC_MODE,       0x600100,   15, 0x0004,  1,  1, PPE_CFG) \
	T(BM_GROUP,         0x600180,   15, 0x0004,  1,  1, PPE_CFG) \
	T(BM_CNT,           0x6001c0,   15, 0x0004,  1,  1, PPE_CNT) \
	T(BM_REACT_CNT,     0x600240,   15, 0x0004,  1,  1, PPE_CNT) \
	T(BM_GROUP_CNT,     0x600280,    4, 0x0004,  1,  1, PPE_CNT) \
	T(BM_SHARED,        0x600290,    4, 0x0004,  1,  1, PPE_CFG) \
	T(BM_PORT_FC,       0x601000,   15, 0x0010,  2,  2, PPE_CFG) \
	T(BM_DROP_CNT,      0x00e000,   30, 0x0010,  3,  3, PPE_CNT) \
	T(PRX_DROP_CNT,     0x00b024,    8, 0x0004,  1,  1, PPE_CNT) \
	/* Queue manager */ \
	T(MCAST_PRI_MAP,    0x800100,  128, 0x0004,  1,  1, PPE_CFG) \
	T(UCAST_MAP,        0x810000, 3072, 0x0010,  1,  1, PPE_CFG) \
	T(UCAST_HASH_MAP,   0x830000, 4096, 0x0010,  1,  1, PPE_CFG) \
	T(UCAST_PRI_MAP,    0x842000,  256, 0x0010,  1,  1, PPE_CFG) \
	T(AC_UNI,           0x848000,  256, 0x0010,  4,  4, PPE_CFG) \
	T(AC_MUL,           0x84a000,   44, 0x0010,  3,  3, PPE_CFG) \
	T(AC_GRP,           0x84c000,    4, 0x0010,  3,  3, PPE_CFG) \
	T(AC_UNI_CNT,       0x84e000,  256, 0x0010,  1,  1, PPE_CNT) \
	T(AC_MUL_CNT,       0x852000,   44, 0x0010,  1,  1, PPE_CNT) \
	T(AC_GRP_CNT,       0x854000,    4, 0x0010,  1,  1, PPE_CNT) \
	T(ENQ_DIS,          0x85c000,  300, 0x0010,  1,  1, PPE_CFG) \
	T(QUEUE_HEAD,       0x86c000,  256, 0x0010,  1,  1, PPE_CNT) \
	T(FRAME,            0x9c0000, 2048, 0x0040,  5,  5, PPE_CNT) \
	T(UNI_DROP_CNT,     0x9e0000, 1536, 0x0010,  3,  3, PPE_CNT) \
	T(MUL_DROP_CNT,     0x9f0000, 2048, 0x0010,  3,  3, PPE_CNT)

/* Fields of the entries of one word. The longer ones are in ppe_fields.h. */

/* CLK_GATE */
#define PPE_CLK_GATE_QM			BIT(4)

/* PORT_MUX on IPQ807x */
#define PPE_MUX_HPPE_PORT4_PCS0		BIT(0)
#define PPE_MUX_HPPE_PORT5_PCS		GENMASK(2, 1)
#define PPE_MUX_HPPE_PORT5_GMAC		BIT(3)
#define PPE_MUX_HPPE_PORT6_PCS2		BIT(4)
#define PPE_MUX_HPPE_PORT6_GMAC		BIT(5)
/* and on IPQ60xx */
#define PPE_MUX_CPPE_PORT3_PCS		GENMASK(1, 0)
#define PPE_MUX_CPPE_PORT5_PCS		GENMASK(5, 4)
#define PPE_MUX_CPPE_PORT5_XGMAC	BIT(6)
#define PPE_MUX_CPPE_PCS0_CH4		BIT(7)

/* LPI_TIMER, in microseconds of LPI_1US cycles */
#define PPE_LPI_WAKE			GENMASK(15, 0)
#define PPE_LPI_SLEEP			GENMASK(31, 16)

/* GMAC_ENABLE */
#define PPE_GMAC_RX_EN			BIT(0)
#define PPE_GMAC_TX_EN			BIT(1)
#define PPE_GMAC_DUPLEX			BIT(4)
#define PPE_GMAC_RX_FC			BIT(5)
#define PPE_GMAC_TX_FC			BIT(6)
/* GMAC_SPEED: 0 is 10 Mbit/s, 1 is 100, 2 is 1000 and 2500 */
#define PPE_GMAC_SPEED			GENMASK(1, 0)
/* GMAC_CTRL2 */
#define PPE_GMAC_CRS_SEL		BIT(6)
#define PPE_GMAC_MAX_FRAME		GENMASK(21, 8)
#define PPE_GMAC_TX_THRESHOLD		GENMASK(27, 24)
/* GMAC_DBG_CTRL */
#define PPE_GMAC_HIGH_IPG		GENMASK(15, 8)
/* GMAC_MIB_CTRL */
#define PPE_GMAC_MIB_EN			BIT(0)
/* LPBK_ENABLE, LPBK_PPS */
#define PPE_LPBK_EN			BIT(0)
#define PPE_LPBK_CRC_STRIP		BIT(3)
#define PPE_LPBK_PPS_THRESHOLD		GENMASK(8, 0)

/* XGMAC_TX_CONF */
#define PPE_XGMAC_TX_EN			BIT(0)
#define PPE_XGMAC_NO_JABBER		BIT(16)
#define PPE_XGMAC_SPEED			GENMASK(30, 29)
#define   PPE_XGMAC_SPEED_10000		0
#define   PPE_XGMAC_SPEED_5000		1
#define   PPE_XGMAC_SPEED_2500		2
#define   PPE_XGMAC_SPEED_1000		3
#define PPE_XGMAC_USXGMII		BIT(31)
/* XGMAC_RX_CONF */
#define PPE_XGMAC_RX_EN			BIT(0)
#define PPE_XGMAC_PAD_STRIP		BIT(1)
#define PPE_XGMAC_CRC_STRIP		BIT(2)
#define PPE_XGMAC_LEN_CHECK		BIT(6)
#define PPE_XGMAC_NO_WATCHDOG		BIT(7)
#define PPE_XGMAC_LOOPBACK		BIT(10)
/* XGMAC_FILTER */
#define PPE_XGMAC_PROMISC		BIT(0)
#define PPE_XGMAC_PASS_CONTROL		GENMASK(7, 6)
#define PPE_XGMAC_RECEIVE_ALL		BIT(31)
/* XGMAC_WATCHDOG */
#define PPE_XGMAC_WATCHDOG_LIMIT	GENMASK(3, 0)
#define PPE_XGMAC_WATCHDOG_EN		BIT(8)
/* XGMAC_TX_FC, XGMAC_RX_FC */
#define PPE_XGMAC_TX_FC_EN		BIT(1)
#define PPE_XGMAC_TX_FC_TIME		GENMASK(31, 16)
#define PPE_XGMAC_RX_FC_EN		BIT(0)

/* Counters of the MACs, 32 or 64 bits wide. Reading one does not clear it. */
#define PPE_GMAC_MIB(port, off)		(0x001000 + ((port) - 1) * 0x200 + (off))
#define PPE_XGMAC_MIB(port, off)	(0x003000 + ((port) - 5) * 0x4000 + (off))

/* PRX_TDM_CTRL, PRX_TDM */
#define PPE_TDM_DEPTH			GENMASK(7, 0)
#define PPE_TDM_EN			BIT(31)
#define PPE_TDM_SLOT			GENMASK(4, 0)
#define PPE_TDM_SLOT_VALID		BIT(5)

/* SERVICE, word 0 */
#define PPE_SERVICE_NO_FLOW_LOOKUP	BIT(5)
#define PPE_SERVICE_NO_FLOW_ACTION	BIT(6)
#define PPE_SERVICE_NO_FLOW_SERVICE	BIT(14)

/* L2_SERVICE: steps of the bridge that a frame passes by */
#define PPE_L2_SERVICE_NO_EG_VLAN	GENMASK(8, 6)
#define PPE_L2_SERVICE_NO_FDB		GENMASK(10, 9)
#define PPE_L2_SERVICE_NO_SOURCE_CHECK	BIT(11)
#define PPE_L2_SERVICE_NO_TRAP		BIT(12)
#define PPE_L2_SERVICE_NO_FORWARD	BIT(13)
#define PPE_L2_SERVICE_NO_STP		GENMASK(15, 14)
#define PPE_L2_SERVICE_NO_PORT_FILTER	BIT(16)
#define PPE_L2_SERVICE_NO_ISOLATION	BIT(21)

/* XLT_RULE and EG_XLT_RULE, the tags a rule takes */
#define PPE_FMT_UNTAGGED		1
#define PPE_FMT_PRIO_TAGGED		2
#define PPE_FMT_TAGGED			4
#define PPE_FMT_ANY			7
/* XLT_ACTION and EG_XLT_ACTION, what they do to a tag */
#define PPE_XLT_VID_SET			1
#define PPE_XLT_VID_DEL			2
/* PORT_VLAN_CFG: a frame that no rule has taken, with or without a tag */
#define PPE_VLAN_MISS_CMD		GENMASK(6, 5)
/* ACL_UDF: a place behind the start of the frame, in steps of two bytes */
#define PPE_UDF_AT			GENMASK(13, 8)
/* MIRROR: the ports that get copies of what arrives and of what leaves */
#define PPE_MIRROR_IN			GENMASK(5, 0)
#define PPE_MIRROR_OUT			GENMASK(13, 8)

/* PORT_MIRROR */
#define PPE_PORT_MIRROR_OUT		BIT(1)

/* PORT_METER, kinds of frames */
#define PPE_METER_UNKNOWN_UNICAST	BIT(1)
#define PPE_METER_BROADCAST		BIT(4)

/*
 * EG_VSI_TAG, two bits per port, with the values of PPE_EG_TAG_*. By default a port
 * and the host get a frame as the switch has changed it.
 */
#define PPE_EG_VSI_TAG_DEFAULT		0xaaaa
#define   PPE_EG_TAG_UNTAGGED		0
#define   PPE_EG_TAG_TAGGED		1
/* PORT_PARSING */
#define PPE_PARSING_CORE		BIT(0)
/* PORT_EG_VLAN, EG_BRIDGE */
#define PPE_EG_VLAN_CORE		BIT(0)
#define PPE_EG_VLAN_CTAG		GENMASK(2, 1)
#define PPE_EG_VLAN_STAG		GENMASK(4, 3)
#define   PPE_EG_TAG_UNMODIFIED		2
#define PPE_EG_VLAN_BY_VSI		BIT(5)
#define PPE_EG_VLAN_COUNT		BIT(8)
#define PPE_EG_BRIDGE_EDIT		BIT(1)
#define PPE_EG_BRIDGE_QUEUE_COUNT	BIT(2)

/* How a table finds the place of a key */
#define PPE_HASH_CRC10			0
#define PPE_HASH_XOR			1

/* L2_GLOBAL */
#define PPE_L2_HASH0			GENMASK(1, 0)
#define PPE_L2_HASH1			GENMASK(3, 2)
#define PPE_L2_LEARN			BIT(6)
#define PPE_L2_AGE			BIT(7)
#define PPE_AGE_TIMER_MAX		GENMASK(19, 0)
/* What happens to a frame, in every table that decides about it */
#define PPE_CMD_FORWARD			0
#define PPE_CMD_DROP			1
#define PPE_CMD_COPY			2
#define PPE_CMD_TO_CPU			3
/* CODE_CNT: 256 for what the host gets, then eight ports for every reason to drop */
#define PPE_CODE_DROPS			256
/* QUEUE_HEAD */
#define PPE_QUEUE_EMPTY			BIT(0)
#define PPE_QUEUE_FIRST			GENMASK(22, 12)
/* CST_STATE */
#define PPE_CST_DISABLED		0
#define PPE_CST_BLOCKING		1
#define PPE_CST_LEARNING		2
#define PPE_CST_FORWARDING		3
/* LEARN_LIMIT */
#define PPE_LEARN_LIMIT			GENMASK(11, 0)
#define PPE_LEARN_LIMIT_EN		BIT(12)
/* TRUNK_HASH */
#define PPE_TRUNK_HASH_DA		BIT(1)
#define PPE_TRUNK_HASH_SA		BIT(2)
#define PPE_TRUNK_HASH_SIP		BIT(3)
#define PPE_TRUNK_HASH_DIP		BIT(4)
#define PPE_TRUNK_HASH_SPORT		BIT(5)
#define PPE_TRUNK_HASH_DPORT		BIT(6)
/* PORT_TRUNK */
#define PPE_TRUNK_EN			BIT(0)
#define PPE_TRUNK_ID			BIT(1)
/* PORT_IN_FORWARD: a frame may leave by the port it came in by */
#define PPE_IN_FORWARD_BACK		BIT(0)
/* PORT_BRIDGE */
#define PPE_BRIDGE_LEARN		BIT(0)
#define PPE_BRIDGE_NEW_CMD		GENMASK(2, 1)
#define PPE_BRIDGE_MOVE_LEARN		BIT(3)
#define PPE_BRIDGE_MOVE_CMD		GENMASK(5, 4)
#define PPE_BRIDGE_ISOLATION		GENMASK(15, 8)
#define PPE_BRIDGE_TX_EN		BIT(16)
/*
 * PORT_QOS: which of two tables are looked up, and the source of a frame's priority with
 * the highest number wins
 */
#define PPE_QOS_PCP_GROUP		BIT(0)
#define PPE_QOS_DSCP_GROUP		BIT(1)
#define PPE_QOS_PREC_DSCP		GENMASK(5, 3)
#define PPE_QOS_PREC_PCP		GENMASK(8, 6)
#define PPE_QOS_PREC_PREHEADER		GENMASK(11, 9)
#define PPE_QOS_PREC_FLOW		GENMASK(14, 12)
#define PPE_QOS_PREC_ACL		GENMASK(17, 15)
/* PCP_QOS, DSCP_QOS, FLOW_QOS */
#define PPE_QOS_PRIO			GENMASK(7, 4)
/*
 * PRIO_MAP: an entry for each flow, then two groups of the TOS bytes, then two of what a
 * tag has above its VLAN. One that is not enabled leaves the priority to the others.
 */
#define PPE_PRIO_MAP_TOS(_group)	(2048 + 256 * (_group))
#define PPE_PRIO_MAP_TAG(_group)	(2560 + 16 * (_group))
#define PPE_PRIO_MAP_EN			BIT(23)
#define PPE_PRIO_MAP_PRIO		GENMASK(27, 24)
/* MC_MTU */
#define PPE_MC_MTU			GENMASK(13, 0)
#define PPE_MC_MTU_CMD			GENMASK(15, 14)
#define PPE_MC_MTU_COUNT		BIT(16)

/* TM_TDM_DEPTH, PSCH_TDM */
#define PPE_PSCH_DEQUEUE		GENMASK(3, 0)
#define PPE_PSCH_ENQUEUE		GENMASK(7, 4)
#define PPE_PSCH_IDLE_PORTS		GENMASK(15, 8)
/* L0_FLOW_MAP */
#define PPE_L0_NODE			GENMASK(5, 0)
#define PPE_L0_C_PRIO			GENMASK(8, 6)
#define PPE_L0_E_PRIO			GENMASK(11, 9)
#define PPE_L0_C_WEIGHT			GENMASK(21, 12)
#define PPE_L0_E_WEIGHT			GENMASK(31, 22)
/* Lists of the scheduler that a queue with packets is in */
#define PPE_L0_LISTS(queue)		(0x424000 + (queue) * 0x10)
#define   PPE_L0_LISTS_ANY		GENMASK(2, 0)
/* L1_FLOW_MAP */
#define PPE_L1_PORT			GENMASK(3, 0)
#define PPE_L1_C_PRIO			GENMASK(6, 4)
#define PPE_L1_E_PRIO			GENMASK(9, 7)
#define PPE_L1_C_WEIGHT			GENMASK(19, 10)
#define PPE_L1_E_WEIGHT			GENMASK(29, 20)

/* UCAST_MAP, by source profile and what names the destination */
#define PPE_UCAST_PROFILE		GENMASK(3, 0)
#define PPE_UCAST_QUEUE			GENMASK(11, 4)
#define PPE_UCAST_BY_PORT(src, port)	((src) << 8 | (port))
#define PPE_UCAST_BY_CODE(src, code)	(0x400 | (src) << 8 | (code))

/* AC_UNI_CNT and AC_GRP_CNT */
#define PPE_AC_UNI_PENDING		GENMASK(11, 0)
#define PPE_AC_GRP_PENDING		GENMASK(15, 4)

/* Bytes that a shaper counts for a frame beside itself: preamble and gap */
#define PPE_IPG_PRE_DEFAULT		20
#define PPE_IPG_PRE_MAX			31

/* The queue manager drops what a queue holds, one queue per command. */
#define PPE_QM_FLUSH			0x800000
#define   PPE_FLUSH_QUEUE		GENMASK(8, 0)
#define   PPE_FLUSH_OK			BIT(10)
#define   PPE_FLUSH_PORT		GENMASK(23, 21)
#define   PPE_FLUSH_BUSY		BIT(31)

/* L3_VSI, the interface of a domain. Each has the one with its own number. */
#define PPE_L3_VSI_VALID		BIT(0)
#define PPE_L3_VSI_IF			GENMASK(8, 1)

/*
 * L4_EXCEP_FLAGS, two patterns in each. A TCP frame is special if it has the
 * flags of one of them, of those in its mask, and each has them for a mask of 0.
 */
#define PPE_TCP_PATTERN			GENMASK(5, 0)
#define PPE_TCP_PATTERN_MASK		GENMASK(13, 8)
#define PPE_TCP_PATTERN_SHIFT		16
#define PPE_TCP_PATTERNS		8

/* FLOW_CTRL0. Entries grow old by a timer, which stands still at 0. */
#define PPE_FLOW_ENABLE			BIT(0)
#define PPE_FLOW_HASH0			GENMASK(2, 1)
#define PPE_FLOW_HASH1			GENMASK(4, 3)
#define PPE_FLOW_WAYS			4	/* rows per hash */
#define PPE_FLOW_AGE_TIMER		GENMASK(20, 5)
/*
 * FLOW_CTRL1, one per kind of frame: TCP, UDP and others, with six bits for each
 * of five directions
 */
#define PPE_FLOW_DIRS			5
#define PPE_FLOW_DIR_BITS		6
#define PPE_FLOW_MISS_CMD		GENMASK(1, 0)
#define PPE_FLOW_SKIP_FRAGMENTS		BIT(2)
#define PPE_FLOW_SKIP_SPECIAL		BIT(3)
#define PPE_FLOW_SWAP_KEY		BIT(5)
#define   PPE_FLOW_DIR_TUNNEL		2

/* L3_ROUTE_CTRL, the second word of what the SDK calls so */
#define PPE_ROUTE_MISS_CMD		GENMASK(1, 0)

/* The entry of FLOW_CNT: frames, and bytes in 40 bits */
#define PPE_FLOW_CNT_BYTES		GENMASK_ULL(39, 0)

/* PPPOE_SESSION, PPPOE_EXT and PPPOE_EXT1: the session, whose it is */
#define PPE_PPPOE_ID			GENMASK(15, 0)
#define PPE_PPPOE_PORTS			GENMASK(23, 16)
#define PPE_PPPOE_L3_IF			GENMASK(31, 24)
#define PPE_PPPOE_L3_IF_VALID		BIT(0)
#define PPE_PPPOE_UNICAST		BIT(2)
#define PPE_PPPOE_BY_MAC		BIT(3)
#define PPE_PPPOE_MAC_LOW		GENMASK(31, 16)

/*
 * Command engines: a command number goes in with the operation and comes back
 * with the result.
 */
#define PPE_FDB_OP			0x060008
#define PPE_FDB_RD_OP			0x060010
#define PPE_FDB_RSLT			0x060020
#define PPE_FDB_RD_RSLT			0x060030
#define PPE_FDB_RD_RSLT_DATA		0x060200
#define PPE_FDB_OP_DATA			0x060230
#define PPE_FDB_RD_OP_DATA		0x060260

#define PPE_FLOW_OP			0x2003b8
#define PPE_FLOW_HOST_OP		0x2003bc
#define PPE_FLOW_OP_DATA		0x2003c0
#define PPE_FLOW_HOST_OP_DATA		0x2003e4
#define PPE_FLOW_RSLT			0x20040c
#define PPE_FLOW_RD_OP			0x200414
#define PPE_FLOW_RD_RSLT		0x200468
#define PPE_FLOW_RD_RSLT_DATA		0x200470
#define PPE_HOST_OP			0x2004bc
#define PPE_HOST_OP_DATA		0x2004c0
#define PPE_HOST_RSLT			0x2004e8

#define PPE_OP_ID			GENMASK(3, 0)
#define PPE_OP_TYPE			GENMASK(7, 5)
#define   PPE_OP_ADD			0
#define   PPE_OP_DEL			1
#define   PPE_OP_GET			2
#define   PPE_OP_FDB_FLUSH		4
#define PPE_OP_HASH_BLOCKS		GENMASK(9, 8)
#define PPE_OP_BY_INDEX			BIT(10)
#define PPE_FDB_OP_INDEX		GENMASK(21, 11)
#define PPE_FLOW_OP_WITH_HOST		BIT(11)
#define PPE_FLOW_OP_INDEX		GENMASK(23, 12)
#define PPE_HOST_OP_INDEX		GENMASK(23, 11)
#define PPE_FLOW_HOST_OP_HASH_BLOCKS	GENMASK(1, 0)

#define PPE_RSLT_ID			GENMASK(3, 0)
#define PPE_RSLT_FAIL			BIT(4)
#define PPE_FLOW_RSLT_INDEX		GENMASK(16, 5)
#define PPE_FLOW_RSLT_COUNT		GENMASK(20, 17)
#define PPE_HOST_RSLT_INDEX		GENMASK(17, 5)
#define PPE_HOST_RSLT_COUNT		GENMASK(21, 18)

/*
 * EDMA, the engine that moves frames between memory and the switch's CPU port.
 * It is configured from scratch at every start and has no shadow. A ring number
 * is that of the hardware.
 */
#define PPE_EDMA			0xb00000

#define EDMA_PORT_CTRL			(PPE_EDMA + 0x0004)
#define   EDMA_PORT_PAD_EN		BIT(0)
#define   EDMA_PORT_EN			BIT(1)
#define EDMA_TXDESC2CMPL_MAP(ring)	(PPE_EDMA + 0x000c + (ring) / 10 * 4)
#define EDMA_RXDESC2FILL_MAP(ring)	(PPE_EDMA + 0x0018 + (ring) / 10 * 4)
#define   EDMA_RING_MAP_SHIFT(ring)	((ring) % 10 * 3)
#define EDMA_DMAR_CTRL			(PPE_EDMA + 0x0048)
#define   EDMA_DMAR_BURST_LEN		BIT(3)
#define   EDMA_DMAR_TXDATA		GENMASK(8, 4)
#define   EDMA_DMAR_TXDESC		GENMASK(11, 9)
#define   EDMA_DMAR_RXFILL		GENMASK(14, 12)
#define EDMA_AXIW_CTRL			(PPE_EDMA + 0x0050)
#define   EDMA_AXIW_MAX_WR_SIZE_EN	BIT(10)
#define EDMA_LOOPBACK_CTRL		(PPE_EDMA + 0x0058)	/* a bit per ring */
#define   EDMA_LOOPBACK_EN		BIT(24)
/* What the chip is, see ppe_devlink_info() */
#define PPE_SWITCH_ID			0x000000
#define   PPE_SWITCH_ID_REV		GENMASK(7, 0)
#define   PPE_SWITCH_ID_CHIP		GENMASK(15, 8)

#define EDMA_MISC_INT_STAT		(PPE_EDMA + 0x005c)
#define EDMA_MISC_INT_MASK		(PPE_EDMA + 0x0060)

#define EDMA_TXDESC(ring)		(PPE_EDMA + 0x1000 + (ring) * 0x1000)
#define   EDMA_TXDESC_BA		0x00
#define   EDMA_TXDESC_PROD		0x04
#define   EDMA_TXDESC_CONS		0x08
#define   EDMA_TXDESC_SIZE		0x0c
#define   EDMA_TXDESC_CTRL		0x10
#define     EDMA_TXDESC_EN		BIT(0)
#define     EDMA_TXDESC_FC_GROUP	GENMASK(3, 1)

#define EDMA_RXFILL(ring)		(PPE_EDMA + 0x29000 + (ring) * 0x1000)
#define   EDMA_RXFILL_BA		0x00
#define   EDMA_RXFILL_PROD		0x04
#define   EDMA_RXFILL_CONS		0x08
#define   EDMA_RXFILL_SIZE		0x0c
#define     EDMA_RXFILL_BUF_SIZE	GENMASK(29, 16)	/* else the entry says it */
#define   EDMA_RXFILL_FC		0x14
#define   EDMA_RXFILL_CTRL		0x1c
#define     EDMA_RXFILL_EN		BIT(0)
#define EDMA_RXFILL_INT_MASK(ring)	(PPE_EDMA + 0x31004 + (ring) * 0x1000)

#define EDMA_RXDESC(ring)		(PPE_EDMA + 0x39000 + (ring) * 0x1000)
#define   EDMA_RXDESC_BA		0x00
#define   EDMA_RXDESC_PROD		0x04
#define   EDMA_RXDESC_CONS		0x08
#define   EDMA_RXDESC_SIZE		0x0c
#define     EDMA_RXDESC_PL_OFFSET	GENMASK(24, 16)
#define   EDMA_RXDESC_FC		0x10
#define     EDMA_FC_OFF			GENMASK(10, 0)
#define     EDMA_FC_ON			GENMASK(22, 12)
#define   EDMA_RXDESC_UGT		0x14
#define   EDMA_RXDESC_CTRL		0x18
#define     EDMA_RXDESC_EN		BIT(0)
#define     EDMA_RXDESC_CTAG_STRIP	BIT(2)
#define     EDMA_RXDESC_BUF_ADDR	BIT(4)	/* else 0 in place of it */
#define     EDMA_RXDESC_LOOP		BIT(5)
#define EDMA_RXDESC_INT(ring)		(PPE_EDMA + 0x49000 + (ring) * 0x1000)

/* Completion rings and their interrupts are at an address of the SoC's. */
#define   EDMA_TXCMPL_BA		0x00
#define   EDMA_TXCMPL_PROD		0x04
#define   EDMA_TXCMPL_CONS		0x08
#define   EDMA_TXCMPL_SIZE		0x0c
#define   EDMA_TXCMPL_UGT		0x10
#define   EDMA_TXCMPL_CTRL		0x14
#define     EDMA_TXCMPL_OPAQUE		0
#define     EDMA_TXCMPL_BUF_ADDR	1

#define   EDMA_INT_STAT			0x00
#define   EDMA_INT_MASK			0x04
#define     EDMA_INT_RX			BIT(0)
#define     EDMA_INT_TX			GENMASK(1, 0)
#define   EDMA_INT_TIMER		0x08
#define     EDMA_INT_TIMER_CYCLES	128
#define   EDMA_INT_CTRL			0x0c
#define     EDMA_INT_MODERATE		BIT(1)

#define EDMA_INDEX			GENMASK(15, 0)

/* Receive ring of a switch queue, four bits each */
#define EDMA_QUEUE_RING(queue)		(PPE_EDMA + 0x5a000 + (queue) / 8 * 4)
#define   EDMA_QUEUE_RING_SHIFT(queue)	((queue) % 8 * 4)
#define EDMA_QUEUE_RING_REGS		64

/* What a ring has carried: frames, then the bytes in two words */
#define EDMA_RX_CNT(ring)		(PPE_EDMA + 0x5a200 + (ring) * 0x10)
#define EDMA_TX_CNT(ring)		(PPE_EDMA + 0x74000 + (ring) * 0x10)

#endif
