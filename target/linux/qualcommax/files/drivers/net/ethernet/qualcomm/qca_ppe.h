/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */

#ifndef __QCA_PPE_H
#define __QCA_PPE_H

#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/cleanup.h>
#include <linux/mutex.h>
#include <linux/units.h>
#include <linux/regmap.h>
#include <linux/rhashtable.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <linux/io.h>
#include <net/dsa.h>

#define QCA_PPE_MAX_PORTS		8
#define QCA_PPE_CPU_PORT		0
/* One VSI per bridge; VSI 0 carries the standalone ports, the last one what no
 * VLAN of a filtering port takes.
 */
#define QCA_PPE_MAX_BRIDGES		(PPE_VSI_MAX - 2)

/* Flow table op engine */
#define PPE_TBL_OP_ADD		0
#define PPE_TBL_OP_DEL		1
#define PPE_TBL_OP_GET		2
#define PPE_TBL_OP_FLUSH	3
#define PPE_FLOW_HASH_BLOCKS	3

#define PPE_FLOW_ENTRY_WORDS_V4	5
#define PPE_FLOW_ENTRY_WORDS_V6	9
#define PPE_HOST_ENTRY_WORDS_V4	3
#define PPE_HOST_ENTRY_WORDS_V6	5

/* The two-bit age field is loaded at its maximum and counts down. */
#define PPE_FLOW_AGE_MAX	3

/* Flow control is configured per packet type and per direction. */
#define PPE_FLOW_PKT_TYPES	3
#define PPE_FLOW_MISS_FORWARD	0

/* Age unit 0 counts seconds, which the hardware derives from the clock rate
 * programmed into PPE_FLOW_CLK_FREQ_MHZ.
 */
#define PPE_FLOW_AGE_UNIT_SEC	0
#define PPE_FLOW_AGE_SECS	60

/* Forward types of a flow entry, as the hardware numbers them. */
#define PPE_FLOW_FWD_FORWARD	0
#define PPE_FLOW_FWD_SNAT	1
#define PPE_FLOW_FWD_DNAT	2
#define PPE_FLOW_FWD_ROUTE	3
#define PPE_FLOW_FWD_BRIDGE	4
#define PPE_FLOW_FWD_DROP	5
#define PPE_FLOW_FWD_TO_CPU	6

/* Protocol encoding of a flow entry's two-bit protocol field. */
#define PPE_FLOW_PROTO_OTHER	0
#define PPE_FLOW_PROTO_TCP	1
#define PPE_FLOW_PROTO_UDP	2

/* --- Global --- */
#define PPE_SWITCH_ID			0x0
#define   PPE_SWITCH_ID_REV		GENMASK(7, 0)
#define   PPE_SWITCH_ID_DEV		GENMASK(15, 8)

#define PPE_CLK_GATING_CTRL		0x8
#define   PPE_QM_CLK_GATE_EN		BIT(4)

/* GMAC LPI: an enable bit per port from port 1, a wake and an idle timer per
 * port in microseconds, and the PPE clock cycles that make a microsecond.
 * qca-ssdk uses the same layout for IPQ807x and IPQ60xx.
 */
#define PPE_LPI_ENABLE			0x400
#define PPE_LPI_PORT_TIMER(port)	(0x400 + (port) * 0x4)
#define   PPE_LPI_WAKEUP_TIMER		GENMASK(15, 0)
#define   PPE_LPI_SLEEP_TIMER		GENMASK(31, 16)
#define PPE_LPI_1US_CNT			0x430

#define PPE_PORT_MUX_CTRL		0x10

/* CPPE (IPQ60xx) PORT_MUX_CTRL bit layout */
#define   CPPE_PORT3_PCS_SEL		GENMASK(1, 0)
#define   CPPE_PORT5_PCS_SEL		GENMASK(5, 4)
#define   CPPE_PORT5_GMAC_SEL		BIT(6)
#define   CPPE_PCS0_CH4_SEL		BIT(7)
#define   CPPE_PORT3_PCS0_CH4		1
#define   CPPE_PORT5_PCS1_CH0		1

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

#define PPE_LPBK_ENABLE(gmac)		(PPE_MAC_CSR_BASE + (gmac) * 0x200)
#define   PPE_LPBK_EN			BIT(0)
#define   PPE_LPBK_CRC_STRIP_EN		BIT(3)

#define PPE_GMAC_SPEED(gmac)		(PPE_MAC_CSR_BASE + (gmac) * 0x200 + 0x4)
#define   PPE_GMAC_SPEED_MASK		GENMASK(1, 0)

#define PPE_LPBK_PPS_CTRL(gmac)		(PPE_MAC_CSR_BASE + (gmac) * 0x200 + 0x0c)
#define   PPE_LPBK_PPS_THRESHOLD	GENMASK(8, 0)

#define PPE_GMAC_CTRL2(gmac)		(PPE_MAC_CSR_BASE + (gmac) * 0x200 + 0x18)
#define   PPE_GMAC_CTRL2_MAXFR		GENMASK(21, 8)
#define   PPE_GMAC_CTRL2_CRS_SEL	BIT(6)
#define   PPE_GMAC_CTRL2_TX_THD		GENMASK(27, 24)

#define PPE_GMAC_DBG_CTRL(gmac)		(PPE_MAC_CSR_BASE + (gmac) * 0x200 + 0x1c)
#define   PPE_GMAC_DBG_CTRL_HIHG_IPG	GENMASK(15, 8)

#define PPE_GMAC_JUMBO_SIZE(gmac)	(PPE_MAC_CSR_BASE + (gmac) * 0x200 + 0x30)

#define PPE_GMAC_MIB_CTRL(gmac)		(PPE_MAC_CSR_BASE + (gmac) * 0x200 + 0x34)
#define   PPE_MIB_EN			BIT(0)
#define   PPE_MIB_RD_CLR		BIT(2)

#define PPE_GMAC_MIB(gmac, off)		(PPE_MAC_CSR_BASE + (gmac) * 0x200 + (off))
#define   PPE_MIB_RXBROAD		0x40
#define   PPE_MIB_RXPAUSE		0x44
#define   PPE_MIB_RXMULTI		0x48
#define   PPE_MIB_RXFCSERR		0x4c
#define   PPE_MIB_RXALIGNERR		0x50
#define   PPE_MIB_RXRUNT		0x54
#define   PPE_MIB_RXFRAG		0x58
#define   PPE_MIB_RXJUMBOFCSERR		0x5c
#define   PPE_MIB_RXJUMBOALIGNERR	0x60
#define   PPE_MIB_RXPKT64		0x64
#define   PPE_MIB_RXPKT65TO127		0x68
#define   PPE_MIB_RXPKT128TO255		0x6c
#define   PPE_MIB_RXPKT256TO511		0x70
#define   PPE_MIB_RXPKT512TO1023	0x74
#define   PPE_MIB_RXPKT1024TO1518	0x78
#define   PPE_MIB_RXPKT1519TOX		0x7c
#define   PPE_MIB_RXTOOLONG		0x80
#define   PPE_MIB_RXGOODBYTE_L		0x84
#define   PPE_MIB_RXGOODBYTE_H		0x88
#define   PPE_MIB_RXBADBYTE_L		0x8c
#define   PPE_MIB_RXBADBYTE_H		0x90
#define   PPE_MIB_RXUNI			0x94
#define   PPE_MIB_TXBROAD		0xa0
#define   PPE_MIB_TXPAUSE		0xa4
#define   PPE_MIB_TXMULTI		0xa8
#define   PPE_MIB_TXUNDERRUN		0xac
#define   PPE_MIB_TXPKT64		0xb0
#define   PPE_MIB_TXPKT65TO127		0xb4
#define   PPE_MIB_TXPKT128TO255		0xb8
#define   PPE_MIB_TXPKT256TO511		0xbc
#define   PPE_MIB_TXPKT512TO1023	0xc0
#define   PPE_MIB_TXPKT1024TO1518	0xc4
#define   PPE_MIB_TXPKT1519TOX		0xc8
#define   PPE_MIB_TXBYTE_L		0xcc
#define   PPE_MIB_TXBYTE_H		0xd0
#define   PPE_MIB_TXCOLLISIONS		0xd4
#define   PPE_MIB_TXABORTCOL		0xd8
#define   PPE_MIB_TXMULTICOL		0xdc
#define   PPE_MIB_TXSINGLECOL		0xe0
#define   PPE_MIB_TXEXCESSIVEDEFER	0xe4
#define   PPE_MIB_TXDEFER		0xe8
#define   PPE_MIB_TXLATECOL		0xec
#define   PPE_MIB_TXUNI			0xf0

/* --- XGMAC (base 0x003000) --- */
#define PPE_MAC_XGMAC_CSR_BASE		0x003000

/* MMC block: transmit counters from 0x800, receive from 0x900. Which offset
 * answers for which GMAC counter is in the MIB table in qca_ppe_main.c.
 */
#define PPE_XGMAC_MIB(xgmac, off)	(PPE_MAC_XGMAC_CSR_BASE + \
					 (xgmac) * 0x4000 + (off))

#define PPE_XGMAC_TX_CONF(xgmac)	(PPE_MAC_XGMAC_CSR_BASE + (xgmac) * 0x4000)
#define   PPE_XGMAC_TX_ENABLE		BIT(0)
#define   PPE_XGMAC_JABBER_DISABLE	BIT(16) /* Called JD */
#define   PPE_XGMAC_SPEED_SELECT	GENMASK(30, 29)
#define     PPE_XGMAC_SPEED_SELECT_10000 FIELD_PREP_CONST(PPE_XGMAC_SPEED_SELECT, 0x0)
#define     PPE_XGMAC_SPEED_SELECT_5000	FIELD_PREP_CONST(PPE_XGMAC_SPEED_SELECT, 0x1)
#define     PPE_XGMAC_SPEED_SELECT_2500	FIELD_PREP_CONST(PPE_XGMAC_SPEED_SELECT, 0x2)
#define     PPE_XGMAC_SPEED_SELECT_1000	FIELD_PREP_CONST(PPE_XGMAC_SPEED_SELECT, 0x3)
#define   PPE_XGMAC_USXGMII_SELECT	BIT(31)

#define PPE_XGMAC_RX_CONF(xgmac)	(PPE_MAC_XGMAC_CSR_BASE + (xgmac) * 0x4000 + 0x4)
#define   PPE_XGMAC_RX_ENABLE		BIT(0)
#define   PPE_XGMAC_AUTO_CRC_STRIP	BIT(1) /* Called ACS */
#define   PPE_XGMAC_CRC_STRIP_TYPE	BIT(2) /* Called CST */
#define   PPE_XGMAC_GMII_MPLS_LAYER_CK	BIT(6) /* Called GMPSLCE */
#define   PPE_XGMAC_WATCHDOG_DISABLE	BIT(7) /* Called WD */
#define   PPE_XGMAC_LOOPBACK		BIT(10) /* Called LM */

#define PPE_XGMAC_PACKET_FILTER(xgmac)	(PPE_MAC_XGMAC_CSR_BASE + (xgmac) * 0x4000 + 0x8)
#define   PPE_XGMAC_PROMISCUOUS		BIT(0) /* Called PR */
#define   PPE_XGMAC_PASS_CONTROL_FRAME	GENMASK(7, 6) /* Called PCF */
#define   PPE_XGMAC_RATE_ADAPTATION	BIT(31) /* Called RA */

#define PPE_XGMAC_WATCHDOG_TIMEOUT(xgmac) (PPE_MAC_XGMAC_CSR_BASE + (xgmac) * 0x4000 + 0xc)
#define   PPE_XGMAC_WATCHDOG_THRESHOLD	GENMASK(3, 0)
#define   PPE_XGMAC_WATCHDOG_ENABLE	BIT(8)

#define PPE_XGMAC_TX_FLOW_CTRL(xgmac)	(PPE_MAC_XGMAC_CSR_BASE + (xgmac) * 0x4000 + 0x70)
#define   PPE_XGMAC_TX_FLOW_ENABLE	BIT(1)
#define   PPE_XGMAC_PAUSE_TIME		GENMASK(31, 16)

#define PPE_XGMAC_RX_FLOW_CTRL(xgmac)	(PPE_MAC_XGMAC_CSR_BASE + (xgmac) * 0x4000 + 0x90)
#define   PPE_XGMAC_RX_FLOW_ENABLE	BIT(0)

/* --- PRX (base 0x00b000) --- */
#define PPE_PRX_BASE			0x00b000

#define PPE_PRX_TDM_CTRL		(PPE_PRX_BASE + 0x0)
#define   PPE_TDM_DEPTH			GENMASK(7, 0)
#define   PPE_TDM_EN			BIT(31)

#define PPE_PRX_DROP_CNT(port)		(PPE_PRX_BASE + 0x24 + (port) * 0x4)

#define PPE_PRX_TDM_CFG(i)		(PPE_PRX_BASE + 0x1000 + (i) * 0x10)
#define   PPE_TDM_PORT_NUM		GENMASK(3, 0)
#define   PPE_TDM_DIR			BIT(4)
#define   PPE_TDM_VALID			BIT(5)

/* --- IPR: the ingress parser (base 0x002000; 0x1e0000 only on APPE) --- */
#define PPE_IPR_BASE			0x002000

/* Eight TCP flag patterns, two to a register; a packet whose flags match a
 * pattern under its mask raises exception PPE_EXCEP_TCP_FLAGS(n).
 */
#define PPE_L4_EXCEP_TCP_FLAGS(n)	(PPE_IPR_BASE + 0x28 + (n) / 2 * 0x4)
#define   PPE_L4_EXCEP_FLAGS		GENMASK(5, 0)
#define   PPE_L4_EXCEP_MASK		GENMASK(13, 8)
#define   PPE_L4_EXCEP_SLOT_SHIFT	16

/* One register for both trunk groups, and in the parser rather than beside the
 * trunk member tables in L2.
 */
#define PPE_TRUNK_HASH_FIELD		(PPE_IPR_BASE + 0x68)
#define   PPE_TRUNK_HASH_MAC_DA		BIT(1)
#define   PPE_TRUNK_HASH_MAC_SA		BIT(2)
#define   PPE_TRUNK_HASH_SIP		BIT(3)
#define   PPE_TRUNK_HASH_DIP		BIT(4)
#define   PPE_TRUNK_HASH_L4_SPORT	BIT(5)
#define   PPE_TRUNK_HASH_L4_DPORT	BIT(6)

/* The ACL's user-defined fields: four 16-bit windows per packet class, each
 * at an even offset from the L2, L3 or L4 header.
 */
#define PPE_ACL_UDF_CTRL(cls, w)	(PPE_IPR_BASE + 0x38 + \
					 ((cls) * PPE_ACL_UDF_WINDOWS + (w)) * 4)
#define   PPE_ACL_UDF_CLASSES		3	/* non-IP, IPv4, IPv6 */
#define   PPE_ACL_UDF_WINDOWS		4
#define   PPE_ACL_UDF_BASE		GENMASK(1, 0)	/* L2, L3, L4 */
#define   PPE_ACL_UDF_OFFSET		GENMASK(13, 8)	/* 2-byte units */

#define PPE_IPR_PKT_CNT(port)		(PPE_IPR_BASE + 0x80 + (port) * 0x4)
#define PPE_IPR_BYTE_LO(port)		(PPE_IPR_BASE + 0xa0 + (port) * 0x4)
#define PPE_IPR_BYTE_HI(port)		(PPE_IPR_BASE + 0xc0 + (port) * 0x4)

/* --- Ingress VLAN (base 0x00f000) --- */
#define PPE_IVLAN_BASE			0x00f000

#define PPE_PORT_DEF_VID(port)		(PPE_IVLAN_BASE + 0x10 + (port) * 0x4)
#define   PPE_PORT_DEF_CVID		GENMASK(27, 16)
#define   PPE_PORT_DEF_CVID_EN		BIT(28)

#define PPE_PORT_VLAN_CFG(port)		(PPE_IVLAN_BASE + 0x50 + (port) * 0x4)
#define   PPE_VLAN_XLT_MISS_FWD		GENMASK(6, 5)

#define PPE_XLT_RULE_TBL(idx)		(PPE_IVLAN_BASE + 0x2000 + (idx) * 0x10)
#define   PPE_XLT_VALID			BIT(0)
#define   PPE_XLT_PORT_BMP		GENMASK(8, 1)
#define   PPE_XLT_SKEY_FMT		GENMASK(11, 9)
#define   PPE_XLT_SKEY_UNTAGGED		1
#define   PPE_XLT_CKEY_FMT_0		BIT(31)

#define PPE_XLT_RULE_W1(idx)		(PPE_IVLAN_BASE + 0x2000 + (idx) * 0x10 + 0x4)
#define   PPE_XLT_CKEY_FMT_1		GENMASK(1, 0)
#define   PPE_XLT_CKEY_VID_INCL		BIT(2)
#define   PPE_XLT_CKEY_VID		GENMASK(14, 3)

#define PPE_XLT_ACTION_TBL(idx)		(PPE_IVLAN_BASE + 0x4000 + (idx) * 0x10)
#define   PPE_XLT_CVID_CMD		GENMASK(16, 15)
#define   PPE_XLT_CVID			GENMASK(28, 17)

#define PPE_XLT_ACTION_W1(idx)		(PPE_IVLAN_BASE + 0x4000 + (idx) * 0x10 + 0x4)
#define   PPE_XLT_VSI_CMD		BIT(11)
#define   PPE_XLT_VSI			GENMASK(16, 12)

/* Per service code: the ingress stages a frame carrying the code skips. */
#define PPE_SERVICE_TBL(sc)		(PPE_IVLAN_BASE + 0x6000 + (sc) * 0x10)
#define   PPE_SC_BYP_FLOW_LOOKUP	BIT(5)
#define   PPE_SC_BYP_FLOW_ACTION	BIT(6)
#define   PPE_SC_BYP_FLOW_SERVICE_CODE	BIT(14)

/* --- PTX (base 0x020000) --- */
#define PPE_PTX_BASE			0x020000

#define PPE_EG_VSI_TAG(vsi)		(PPE_PTX_BASE + (vsi) * 0x4)
#define   PPE_EG_VSI_TAG_UNMODIFIED	0xaaaa

#define PPE_EG_XLT_RULE(idx)		(PPE_PTX_BASE + 0x200 + (idx) * 0x8)
#define   PPE_EG_XLT_VALID		BIT(0)
#define   PPE_EG_XLT_PORT_BMP		GENMASK(8, 1)
#define   PPE_EG_XLT_VSI_INCL		BIT(9)
#define   PPE_EG_XLT_VSI		GENMASK(14, 10)
#define   PPE_EG_XLT_VSI_VALID		BIT(15)
#define   PPE_EG_XLT_SKEY_FMT		GENMASK(18, 16)

#define PPE_EG_XLT_RULE_W1(idx)		(PPE_PTX_BASE + 0x200 + (idx) * 0x8 + 0x4)
#define   PPE_EG_XLT_CKEY_FMT		GENMASK(8, 6)

#define PPE_EG_XLT_ACTION(idx)		(PPE_PTX_BASE + 0xd000 + (idx) * 0x8)
#define   PPE_EG_XLT_CVID_CMD		GENMASK(16, 15)
#define   PPE_EG_XLT_CVID		GENMASK(28, 17)
#define   PPE_EG_XLT_CVID_ADD		1

#define PPE_EG_XLT_ACTION_W1(idx)	(PPE_PTX_BASE + 0xd000 + (idx) * 0x8 + 0x4)

/* What left the egress editor, per VSI, per physical port and per virtual
 * port, and what the whole stage took in and put out.
 */
#define PPE_EG_VSI_CNT_TBL(v)		(PPE_PTX_BASE + 0x600 + (v) * 0x10)
#define PPE_PORT_TX_CNT_TBL(p)		(PPE_PTX_BASE + 0x900 + (p) * 0x10)
#define PPE_VP_TX_CNT_TBL(v)		(PPE_PTX_BASE + 0x1000 + (v) * 0x10)
#define PPE_EPE_DBG_IN_CNT		(PPE_PTX_BASE + 0x6054)
#define PPE_EPE_DBG_OUT_CNT		(PPE_PTX_BASE + 0x6070)

#define PPE_QUEUE_TX_CNT_TBL(q)		(PPE_PTX_BASE + 0x4000 + (q) * 0x10)

#define PPE_EG_BRIDGE_CONFIG		(PPE_PTX_BASE + 0x6000)
#define   PPE_EG_L2_EDIT_EN		BIT(1)
#define   PPE_EG_QUEUE_CNT_EN		BIT(2)

#define PPE_PORT_EG_VLAN(port)		(PPE_PTX_BASE + 0x420 + (port) * 0x4)
#define   PPE_PORT_EG_VLAN_CTAG_MODE	GENMASK(2, 1)
#define   PPE_PORT_EG_VLAN_STAG_MODE	GENMASK(4, 3)
#define   PPE_PORT_EG_VSI_TAG_EN	BIT(5)
#define   PPE_PORT_EG_VLAN_TX_CNT_EN	BIT(8)

#define PPE_EG_UNTOUCHED		3

/* Flows of one class spread across this many queues of their egress port by
 * the packet's RSS hash: fixed-bucket fair queueing in silicon. Two bands
 * per port - bulk at the bottom, the classified priorities above - each
 * hash-spread, DRR-fair inside, strict priority between them.
 */
#define PPE_FLOW_SPREAD_QUEUES		4

/* --- RSS hash (in the IPO block): unprogrammed, the 5-tuple hash is
 * degenerate and every flow lands in one bucket.
 */
#define PPE_RSS_HASH_MASK		(0x0b0000 + 0x4318)
#define PPE_RSS_HASH_SEED		(0x0b0000 + 0x431c)
#define PPE_RSS_HASH_MIX(i)		(0x0b0000 + 0x4320 + (i) * 0x4)
#define PPE_RSS_HASH_FIN(i)		(0x0b0000 + 0x4350 + (i) * 0x4)
#define PPE_RSS_HASH_MASK_IPV4		(0x0b0000 + 0x4380)
#define PPE_RSS_HASH_SEED_IPV4		(0x0b0000 + 0x4384)
#define PPE_RSS_HASH_MIX_IPV4(i)	(0x0b0000 + 0x4390 + (i) * 0x4)
#define PPE_RSS_HASH_FIN_IPV4(i)	(0x0b0000 + 0x43b0 + (i) * 0x4)

/* --- ACL: rules and masks in the IPO block, actions beside the L2 tables,
 * hit counters in the ingress policer ---
 * A rule, its mask and its action share one flat index. The 512 indices are
 * 64 hardware lists of eight: a rule whose key is wider than one entry takes
 * several entries of one list and the list's RULE_EXT bits merge them into a
 * single match. A rule whose RANGE_EN is set compares one of its fields
 * against a range - that field's mask slot carries the maximum, the rest of
 * the mask stays a mask - and must sit at an even index. There is no valid
 * bit and no global enable: a rule with an empty source bitmap matches
 * nothing, one with ports in it is live.
 */
#define PPE_ACL_LISTS			64
#define PPE_ACL_LIST_ENTRIES		8

#define PPE_ACL_RULE(i)			(0x0b0000 + (i) * 0x10)
/* 3 implemented words in a 4-word slot; whole slots are written so the
 * latch on the slot's last word always fires (same for the mask below).
 * Words 0 and 1 carry a 53-bit key whose fields belong to the rule type.
 */
#define   PPE_ACL_RULE_WORDS		4
#define   PPE_ACL_MAC_HI		GENMASK(15, 0)	/* w1: bytes 1-0 */
#define   PPE_ACL_CVID			GENMASK(11, 0)	/* w0; range min */
#define   PPE_ACL_CPCP			GENMASK(18, 16)	/* w0 */
#define   PPE_ACL_CDEI			BIT(19)		/* w0 */
#define   PPE_ACL_CTAG_FMT		GENMASK(6, 4)	/* w1 */
#define   PPE_ACL_STAG_FMT		GENMASK(9, 7)	/* w1 */
/* The tag-format fields hold one frame format, not a bitmap of the formats a
 * key accepts: a key naming both the tagged and the priority-tagged encoding
 * matches neither.
 */
#define     PPE_ACL_TAG_UNTAGGED	1
#define     PPE_ACL_TAG_TAGGED		4
#define   PPE_ACL_L2_PROT		GENMASK(31, 16)	/* w0 */
#define   PPE_ACL_PPPOE_SID		GENMASK(15, 0)	/* w1 */
/* A UDF rule's three 16-bit slots run from bit 0 of w0; each has a valid
 * bit, and two bits name the packet class.
 */
#define   PPE_ACL_UDF_VALID(slot)	BIT(16 + (slot))	/* w1 */
#define   PPE_ACL_UDF_IS_IPV6		BIT(19)		/* w1 */
#define   PPE_ACL_UDF_IS_IP		BIT(20)		/* w1 */
#define   PPE_ACL_IP_PORT		GENMASK(15, 0)	/* w0: L4 or ICMP */
#define   PPE_ACL_IP_LO			GENMASK(31, 16)	/* w0 */
#define   PPE_ACL_IP_HI			GENMASK(15, 0)	/* w1 */
#define   PPE_ACL_L3_PKT_TYPE		GENMASK(19, 17)	/* w1 */
#define     PPE_ACL_PKT_TYPE_ARP	5
#define   PPE_ACL_L3_LEN		GENMASK(15, 0)	/* w0; range min */
#define   PPE_ACL_L3_PROT		GENMASK(23, 16)	/* w0 */
#define   PPE_ACL_L3_DSCP		GENMASK(31, 24)	/* w0 */
#define   PPE_ACL_FIRST_FRAG		BIT(0)		/* w1 */
#define   PPE_ACL_TCP_FLAGS		GENMASK(6, 1)	/* w1 */
#define   PPE_ACL_L3_TTL		GENMASK(9, 8)	/* w1: 0, 1, 255, other */
#define     PPE_ACL_TTL_255		2
#define   PPE_ACL_L3_FRAG		BIT(16)		/* w1 */
#define   PPE_ACL_IS_IPV6		BIT(17)		/* w1 */
#define   PPE_ACL_RANGE_EN		BIT(21)		/* w1 */
#define   PPE_ACL_RULE_TYPE		GENMASK(26, 23)	/* w1 */
#define     PPE_ACL_TYPE_MAC_DA		0
#define     PPE_ACL_TYPE_MAC_SA		1
#define     PPE_ACL_TYPE_VLAN		2
#define     PPE_ACL_TYPE_L2MISC		3
#define     PPE_ACL_TYPE_IPV4_DIP	4
#define     PPE_ACL_TYPE_IPV4_SIP	5
#define     PPE_ACL_TYPE_IPV6_DIP0	6	/* +1, +2 for the rest */
#define     PPE_ACL_TYPE_IPV6_SIP0	9
#define     PPE_ACL_TYPE_IPMISC		12
#define     PPE_ACL_TYPE_UDF0		13	/* windows 0-2 */
#define     PPE_ACL_TYPE_UDF1		14	/* windows 1-3 */
#define   PPE_ACL_SRC_TYPE		GENMASK(28, 27)	/* w1 */
#define     PPE_ACL_SRC_PORT_BMP	0
#define   PPE_ACL_SRC_LO		GENMASK(31, 29)	/* w1: ports 0-2 */
#define   PPE_ACL_SRC_HI		GENMASK(4, 0)	/* w2: ports 3-7 */
#define   PPE_ACL_RULE_PRI		GENMASK(13, 5)	/* w2 */
#define PPE_ACL_MASK(i)			(0x0b2000 + (i) * 0x10)
#define   PPE_ACL_MASK_WORDS		4	/* 2 implemented; same field layout
						 * as the rule, and under RANGE_EN
						 * the ranged field's slot carries
						 * its maximum
						 */
/* One register per hardware list, one bit per mergeable pair of its entries:
 * EXT1 merges (0,1) (2,3) (4,5) (6,7), EXT2 merges (0,2) (4,6), EXT4 (0,4).
 * No other pairing exists, which is what limits a wide rule's placement.
 */
#define PPE_ACL_RULE_EXT1(l)		(0x0b4000 + (l) * 0x4)
#define PPE_ACL_RULE_EXT2(l)		(0x0b4100 + (l) * 0x4)
#define PPE_ACL_RULE_EXT4(l)		(0x0b4200 + (l) * 0x4)
#define PPE_ACL_ACTION(i)		(0x068000 + (i) * 0x20)
/* 5 implemented words in an 8-word slot; the entry latches on the write to
 * the slot's last word, so all 8 are written.
 */
#define   PPE_ACL_ACTION_WORDS		8
#define   PPE_ACL_DEST_CHANGE_EN	BIT(0)		/* word 0 */
#define   PPE_ACL_FWD_CMD		GENMASK(2, 1)	/* word 0 */
#define     PPE_ACL_FWD_FORWARD		0
#define     PPE_ACL_FWD_DROP		1
#define     PPE_ACL_FWD_RDT_CPU		3
/* The destination that replaces the one the lookup found: a twelve-bit
 * value under a two-bit type.
 */
#define   PPE_ACL_DEST_VALUE		GENMASK(14, 3)	/* word 0 */
#define   PPE_ACL_DEST_TYPE		GENMASK(16, 15)	/* word 0 */
#define     PPE_ACL_DEST_PORT_BMP	3
#define   PPE_ACL_MIRROR_EN		BIT(17)		/* word 0 */
#define   PPE_ACL_DSCP_TC_CHANGE_EN	BIT(14)		/* word 2 */
#define   PPE_ACL_DSCP_TC		GENMASK(22, 15)	/* word 2 */
#define   PPE_ACL_PRI_CHANGE_EN		BIT(3)		/* word 3 */
#define   PPE_ACL_PRI			GENMASK(7, 4)	/* word 3 */
#define   PPE_ACL_INT_DP_CHANGE_EN	BIT(8)		/* word 3 */
#define   PPE_ACL_INT_DP		GENMASK(10, 9)	/* word 3 */
#define   PPE_ACL_POLICER_EN		BIT(11)		/* word 3 */
#define   PPE_ACL_POLICER_INDEX		GENMASK(20, 12)	/* word 3 */
#define   PPE_ACL_QID_EN		BIT(21)		/* word 3 */
#define   PPE_ACL_QID			GENMASK(29, 22)	/* word 3 */
/* The tag edit spans the action words and the C-tag priority straddles a word
 * boundary, so these are written by bit offset.
 */
#define   PPE_ACL_ACT_CVID_EN_OFF	64
#define   PPE_ACL_ACT_CTAG_FMT_OFF	65
#define   PPE_ACL_ACT_CVID_OFF		66
#define   PPE_ACL_ACT_VID_LEN		12
#define   PPE_ACL_ACT_CPCP_EN_OFF	93
#define   PPE_ACL_ACT_CPCP_OFF		94
#define   PPE_ACL_ACT_PCP_LEN		3
#define   PPE_ACL_ACT_EN_LEN		1
/* The one-bit tag format beside each change enable: the frame leaves carrying
 * the tag, or leaves without it.
 */
#define     PPE_ACL_ACT_TAG_KEEP	1
/* The counters live in the ingress policer block, not the IPO: the vendor
 * reaches them at its 0x100000 base plus the table's own 0x74000. Packets in
 * word 0, the low 32 bits of the byte count in word 1, its top 8 in word 2.
 */
#define PPE_ACL_CNT(i)			(0x174000 + (i) * 0x10)
#define   PPE_ACL_CNT_ENTRIES		512
#define   PPE_ACL_CNT_WORDS		3
/* Read-only, and counting whether or not any rule is installed. */
#define PPE_ACL_GLB_HIT_CNT		(0x0b0000 + 0x430c)
#define PPE_ACL_GLB_MISS_CNT		(0x0b0000 + 0x4310)
#define PPE_ACL_GLB_BYPASS_CNT		(0x0b0000 + 0x4314)

/* --- L2 (base 0x060000) --- */
#define PPE_L2_BASE			0x060000

#define PPE_FDB_OP			(PPE_L2_BASE + 0x8)
#define PPE_FDB_RD_OP			(PPE_L2_BASE + 0x10)
#define PPE_FDB_OP_RSLT			(PPE_L2_BASE + 0x20)
#define PPE_FDB_RD_OP_RSLT		(PPE_L2_BASE + 0x30)

#define PPE_AGE_TIMER			(PPE_L2_BASE + 0x34)
#define   PPE_AGE_TIMER_MASK		GENMASK(19, 0)

#define PPE_L2_GLOBAL_CONF		(PPE_L2_BASE + 0x38)
#define   PPE_L2_LRN_EN			BIT(6)
#define   PPE_L2_AGE_EN			BIT(7)

#define PPE_CST_STATE(port)		(PPE_L2_BASE + 0x100 + (port) * 0x4)
#define   PPE_STP_DISABLED		0
#define   PPE_STP_BLOCKING		1
#define   PPE_STP_LEARNING		2
#define   PPE_STP_FORWARDING		3
#define   PPE_STP_STATE_MASK		GENMASK(1, 0)

#define PPE_FDB_RD_RSLT_DATA0		(PPE_L2_BASE + 0x200)
#define PPE_FDB_RD_RSLT_DATA1		(PPE_L2_BASE + 0x204)
#define PPE_FDB_RD_RSLT_DATA2		(PPE_L2_BASE + 0x208)

#define PPE_FDB_OP_DATA0		(PPE_L2_BASE + 0x230)
#define PPE_FDB_OP_DATA1		(PPE_L2_BASE + 0x234)
#define PPE_FDB_OP_DATA2		(PPE_L2_BASE + 0x238)

#define PPE_FDB_RD_OP_DATA0		(PPE_L2_BASE + 0x260)
#define PPE_FDB_RD_OP_DATA1		(PPE_L2_BASE + 0x264)
#define PPE_FDB_RD_OP_DATA2		(PPE_L2_BASE + 0x268)

#define PPE_MIRROR_ANALYZER		(PPE_L2_BASE + 0x40)
#define   PPE_MIRROR_IN_ANALYZER	GENMASK(5, 0)
#define   PPE_MIRROR_EG_ANALYZER	GENMASK(13, 8)

#define PPE_PORT_MIRROR(port)		(PPE_L2_BASE + 0x800 + (port) * 0x4)
#define   PPE_PORT_MIRROR_IN_EN		BIT(0)
#define   PPE_PORT_MIRROR_EG_EN		BIT(1)

#define PPE_PORT_BRIDGE_CTRL(port)	(PPE_L2_BASE + 0x300 + (port) * 0x4)
#define   PPE_BRIDGE_NEW_LRN_EN		BIT(0)
#define   PPE_BRIDGE_NEW_ADDR_CMD	GENMASK(2, 1)
#define   PPE_BRIDGE_STA_MOVE_EN	BIT(3)
#define   PPE_BRIDGE_STA_MOVE_CMD	GENMASK(5, 4)
#define     PPE_BRIDGE_CMD_RDT_CPU	3
#define   PPE_BRIDGE_LRN_EN		(PPE_BRIDGE_NEW_LRN_EN | \
					 PPE_BRIDGE_STA_MOVE_EN)
#define   PPE_BRIDGE_PORT_ISOL		GENMASK(15, 8)
#define   PPE_PORT_BRIDGE_CTRL_TXMAC_EN	BIT(16)

/* The bitmap a frame arriving on a member of this group may not leave by. */
#define PPE_TRUNK_FILTER(g)		(PPE_L2_BASE + 0x50 + (g) * 0x4)
#define   PPE_TRUNK_FILTER_MEMBERS	GENMASK(7, 0)

/* Eight hash buckets, each holding the id of the port that bucket sends to. */
#define PPE_TRUNK_MEMBER(g)		(PPE_L2_BASE + 0x60 + (g) * 0x4)
#define PPE_TRUNK_MEMBER_SLOTS		8
#define PPE_TRUNK_MEMBER_SLOT_SHIFT	4

#define PPE_PORT_TRUNK_ID(port)		(PPE_L2_BASE + 0x600 + (port) * 0x4)
#define   PPE_PORT_TRUNK_EN		BIT(0)
#define   PPE_PORT_TRUNK_GROUP		BIT(1)

#define PPE_MC_MTU_CTRL(port)		(PPE_L2_BASE + 0xa00 + (port) * 0x4)
#define   PPE_MC_MTU_CTRL_MTU		GENMASK(13, 0)
#define   PPE_MC_MTU_CTRL_MTU_CMD	GENMASK(15, 14)
#define   PPE_MC_MTU_CTRL_TX_CNT_EN	BIT(16)

#define PPE_RFDB_TBL(idx)		(PPE_L2_BASE + 0x1000 + (idx) * 0x8)

#define PPE_APP_CTRL(idx)		(PPE_L2_BASE + 0x1400 + (idx) * 0x10)
/* First word: RFDB profiles 0-29, one bit each. */
#define   PPE_APP_CTRL_VALID		BIT(0)
#define   PPE_APP_CTRL_RFDB_INCL	BIT(1)
#define   PPE_APP_CTRL_RFDB_BMP		GENMASK(31, 2)
/* Second word. */
#define   PPE_APP_CTRL_PROTO_INCL	BIT(2)
#define   PPE_APP_CTRL_PROTO_BMP	GENMASK(28, 3)
#define     PPE_APP_PROTO_IGMP		BIT(2)
#define     PPE_APP_PROTO_MLD		BIT(6)
/* Fields in the third 32-bit word of APP_CTRL. */
#define   PPE_APP_CTRL_PORT_BITMAP_EN	BIT(2)
#define   PPE_APP_CTRL_PORT_BITMAP	GENMASK(10, 3)
#define   PPE_APP_CTRL_VLAN_FLTR_BYP	BIT(11)
#define   PPE_APP_CTRL_STP_BYPASS	BIT(12)
#define   PPE_APP_CTRL_CMD		GENMASK(16, 15)
#define   PPE_APP_CTRL_REDIRECT_CPU	3

#define PPE_PORT_QOS_CTRL(p)		(PPE_L2_BASE + 0x900 + (p) * 0x10)
#define   PPE_QOS_DSCP_PREC		GENMASK(5, 3)
#define   PPE_QOS_PCP_PREC		GENMASK(8, 6)
#define   PPE_QOS_PREHEADER_PREC	GENMASK(11, 9)
#define   PPE_QOS_FLOW_PREC		GENMASK(14, 12)
#define   PPE_QOS_ACL_PREC		GENMASK(17, 15)

#define PPE_PCP_QOS_GROUP(g, pcp)	(PPE_L2_BASE + 0xb00 + (g) * 0x100 + \
					 (pcp) * 0x4)
#define PPE_PCP_QOS_ENTRIES		16
#define PPE_FLOW_QOS_GROUP(g, prof)	(PPE_L2_BASE + 0xd00 + (g) * 0x100 + \
					 (prof) * 0x4)
#define PPE_DSCP_QOS_GROUP(g, dscp)	(PPE_L2_BASE + 0x2000 + (g) * 0x800 + \
					 (dscp) * 0x10)
#define   PPE_QOS_INFO_PCP		GENMASK(2, 0)
#define   PPE_QOS_INFO_DEI		BIT(3)
#define   PPE_QOS_INFO_PRI		GENMASK(7, 4)
#define   PPE_QOS_INFO_DSCP		GENMASK(13, 8)
#define   PPE_QOS_INFO_DP		GENMASK(15, 14)

/* The highest priority a classifier may give a packet. The priorities above
 * select the sparse list (PPE_QOS_SPARSE_PRI), which only the driver assigns.
 */
#define PPE_QOS_MAX_PRI			11
/* The internal priority of a flow the driver has found sparse: the list a
 * port's scheduler serves ahead of its download band, on the band's node.
 */
#define PPE_QOS_SPARSE_PRI		12

#define PPE_VSI_TBL(vsi)		(PPE_L2_BASE + 0x1800 + (vsi) * 0x10)
#define   PPE_VSI_TBL_MEMBER		GENMASK(7, 0)
#define   PPE_VSI_TBL_UUC		GENMASK(15, 8)
#define   PPE_VSI_TBL_UMC		GENMASK(23, 16)
#define   PPE_VSI_TBL_BC		GENMASK(31, 24)
#define   PPE_VSI_TBL_NEW_ADDR_LRN_EN	BIT(0)
#define   PPE_VSI_TBL_STA_MOVE_LRN_EN	BIT(3)

#define PPE_MRU_MTU_CTRL(port, stride)	(PPE_L2_BASE + 0x3000 + (port) * (stride))
#define   PPE_MRU_MTU_CTRL_MRU		GENMASK(13, 0)
#define   PPE_MRU_MTU_CTRL_MRU_CMD	GENMASK(15, 14)
#define   PPE_MRU_MTU_CTRL_MTU		GENMASK(29, 16)
#define   PPE_MRU_MTU_CTRL_MTU_CMD	GENMASK(31, 30)
#define     PPE_SIZE_CMD_DROP		1
#define     PPE_SIZE_CMD_RDT_TO_CPU	3
#define   PPE_MRU_MTU_CTRL_RX_CNT_EN	BIT(0)
#define   PPE_MRU_MTU_CTRL_TX_CNT_EN	BIT(1)
/* IPQ6018 field positions, in the second word of the port's MRU/MTU entry. */
#define   PPE_MRU_QOS_PREHEADER_PREC	GENMASK(10, 8)
#define   PPE_MRU_QOS_PCP_PREC		GENMASK(13, 11)
#define   PPE_MRU_QOS_DSCP_PREC		GENMASK(16, 14)
#define   PPE_MRU_QOS_FLOW_PREC		GENMASK(19, 17)
#define   PPE_MRU_QOS_ACL_PREC		GENMASK(22, 20)

/* --- L3 (base 0x200000) --- */
#define PPE_L3_BASE			0x200000

#define PPE_L3_VP_PORT_TBL(port)	(PPE_L3_BASE + 0x1000 + (port) * 0x10)
/* A port's own L3 interface, in the first word, taken ahead of the one the
 * VSI names (L3_VSI_TBL), also for a frame a VLAN translation rule puts in
 * another VSI; only a PPPoE session entry resolves ahead of it.
 */
#define   PPE_L3_VP_L3_IF_VALID		BIT(0)
#define   PPE_L3_VP_L3_IF		GENMASK(8, 1)
#define   PPE_L3_VP_VSI_VALID		BIT(9)
#define   PPE_L3_VP_VSI			GENMASK(14, 10)

#define PPE_PPPOE_SESSION(i)		(PPE_L3_BASE + 0xc20 + (i) * 0x4)
#define   PPE_PPPOE_SESSION_ID		GENMASK(15, 0)
#define   PPE_PPPOE_SESSION_PORT_BMP	GENMASK(23, 16)
#define   PPE_PPPOE_SESSION_L3_IF	GENMASK(31, 24)
#define PPE_PPPOE_SESSION_EXT(i)	(PPE_L3_BASE + 0xc60 + (i) * 0x4)
#define   PPE_PPPOE_EXT_L3_IF_VALID	BIT(0)
#define   PPE_PPPOE_EXT_UC_VALID	BIT(2)
#define   PPE_PPPOE_EXT_SMAC_VALID	BIT(3)
#define   PPE_PPPOE_EXT_SMAC_LO		GENMASK(31, 16)
/* The top four bytes of the server address, the low two are in EXT. */
#define PPE_PPPOE_SESSION_EXT1(i)	(PPE_L3_BASE + 0xca0 + (i) * 0x4)

#define PPE_MY_MAC_TBL(i)		(PPE_L3_BASE + (i) * 0x8)
#define   PPE_MY_MAC_ENTRIES		8
#define   PPE_MY_MAC_WORDS		2
#define   PPE_MY_MAC_ADDR_OFF		0
#define   PPE_MY_MAC_ADDR_LEN		48
#define   PPE_MY_MAC_VALID_OFF		48
#define   PPE_MY_MAC_VALID_LEN		1

#define PPE_L3_VSI_TBL(vsi)		(PPE_L3_BASE + 0x40 + (vsi) * 0x4)
#define   PPE_L3_VSI_IF_VALID		BIT(0)
#define   PPE_L3_VSI_IF_INDEX		GENMASK(8, 1)

/* Per exception: what happens to the frame, and whether the exception is
 * raised at all for a packet that hit a routed flow entry.
 */
#define PPE_L3_EXCEPTIONS		72
#define PPE_EXCEP_TCP_FLAGS(n)		(46 + (n))
/* The TCP flags trapped from offloaded flows, one pattern each. */
#define PPE_FLOW_TCP_TRAP		(TCPHDR_FIN | TCPHDR_SYN | TCPHDR_RST)
#define PPE_L3_EXCEP_CMD(e)		(PPE_L3_BASE + 0x544 + (e) * 0x4)
#define   PPE_L3_EXCEP_ACTION		GENMASK(1, 0)
#define     PPE_L3_EXCEP_RDT_TO_CPU	3
#define PPE_L3_EXCEP_L3_FLOW_EN(e)	(PPE_L3_BASE + 0x9c4 + (e) * 0x4)

#define PPE_FLOW_CTRL0			(PPE_L3_BASE + 0x368)
#define   PPE_FLOW_EN			BIT(0)
#define   PPE_FLOW_HASH_MODE0		GENMASK(2, 1)
#define   PPE_FLOW_HASH_MODE1		GENMASK(4, 3)
#define   PPE_FLOW_AGE_TIMER		GENMASK(20, 5)
#define   PPE_FLOW_AGE_TIMER_UNIT	GENMASK(22, 21)
#define   PPE_FLOW_CLK_FREQ_MHZ		GENMASK(31, 23)

/* One register per packet type, five six-bit direction groups per register. */
#define PPE_FLOW_CTRL1(type)		(PPE_L3_BASE + 0x36c + (type) * 0x4)
#define   PPE_FLOW_CTRL1_DIRS		5
#define   PPE_FLOW_CTRL1_DIR_BITS	6
#define   PPE_FLOW_MISS_ACTION		GENMASK(1, 0)
#define   PPE_FLOW_DIR_WAN_TO_LAN	2
#define   PPE_FLOW_FRAG_BYPASS		BIT(2)
#define   PPE_FLOW_ALL_BYPASS		BIT(4)
#define   PPE_FLOW_KEY_SEL		BIT(5)

#define PPE_PUB_IP_TBL(i)		(PPE_L3_BASE + 0x378 + (i) * 0x4)
#define   PPE_PUB_IP_ENTRIES		16

#define PPE_FLOW_TBL_OP			(PPE_L3_BASE + 0x3b8)
#define   PPE_FLOW_OP_CMD_ID		GENMASK(3, 0)
#define   PPE_FLOW_OP_TYPE		GENMASK(7, 5)
#define   PPE_FLOW_OP_HASH_BLOCK	GENMASK(9, 8)
#define   PPE_FLOW_OP_INDEX_MODE	BIT(10)
#define   PPE_FLOW_OP_HOST_EN		BIT(11)
#define   PPE_FLOW_OP_ENTRY_IDX		GENMASK(23, 12)

#define PPE_FLOW_HOST_TBL_OP		(PPE_L3_BASE + 0x3bc)
#define   PPE_FLOW_HOST_OP_HASH_BLOCK	GENMASK(1, 0)
#define   PPE_FLOW_HOST_OP_ENTRY_IDX	GENMASK(14, 2)

#define PPE_FLOW_TBL_OP_DATA(i)		(PPE_L3_BASE + 0x3c0 + (i) * 0x4)
#define PPE_FLOW_HOST_TBL_OP_DATA(i)	(PPE_L3_BASE + 0x3e4 + (i) * 0x4)

/* Reading the result register consumes it: read once, keep the value. */
#define PPE_FLOW_TBL_OP_RSLT		(PPE_L3_BASE + 0x40c)
#define   PPE_FLOW_RSLT_CMD_ID		GENMASK(3, 0)
#define   PPE_FLOW_RSLT_FAIL		BIT(4)
#define   PPE_FLOW_RSLT_ENTRY_IDX	GENMASK(16, 5)
#define   PPE_FLOW_RSLT_VALID_CNT	GENMASK(20, 17)

#define PPE_FLOW_HOST_TBL_OP_RSLT	(PPE_L3_BASE + 0x410)
#define   PPE_FLOW_HOST_RSLT_ENTRY_IDX	GENMASK(12, 0)

#define PPE_FLOW_TBL_RD_OP		(PPE_L3_BASE + 0x414)
#define PPE_FLOW_HOST_TBL_RD_OP		(PPE_L3_BASE + 0x418)
#define PPE_FLOW_TBL_RD_OP_DATA(i)	(PPE_L3_BASE + 0x41c + (i) * 0x4)
#define PPE_FLOW_HOST_TBL_RD_OP_DATA(i)	(PPE_L3_BASE + 0x440 + (i) * 0x4)
#define PPE_FLOW_TBL_RD_OP_RSLT		(PPE_L3_BASE + 0x468)
#define PPE_FLOW_HOST_TBL_RD_OP_RSLT	(PPE_L3_BASE + 0x46c)
#define PPE_FLOW_TBL_RD_RSLT_DATA(i)	(PPE_L3_BASE + 0x470 + (i) * 0x4)

#define PPE_HOST_TBL_OP			(PPE_L3_BASE + 0x4bc)
#define   PPE_HOST_OP_CMD_ID		GENMASK(3, 0)
#define   PPE_HOST_OP_TYPE		GENMASK(7, 5)
#define   PPE_HOST_OP_HASH_BLOCK	GENMASK(9, 8)
#define   PPE_HOST_OP_INDEX_MODE	BIT(10)
#define   PPE_HOST_OP_ENTRY_IDX		GENMASK(23, 11)
#define PPE_HOST_TBL_OP_DATA(i)		(PPE_L3_BASE + 0x4c0 + (i) * 0x4)
#define PPE_HOST_TBL_OP_RSLT		(PPE_L3_BASE + 0x4e8)
#define   PPE_HOST_RSLT_CMD_ID		GENMASK(3, 0)
#define   PPE_HOST_RSLT_FAIL		BIT(4)
#define   PPE_HOST_RSLT_ENTRY_IDX	GENMASK(17, 5)
#define   PPE_HOST_RSLT_VALID_CNT	GENMASK(21, 18)

#define PPE_IN_L3_IF_TBL(i)		(PPE_L3_BASE + 0x2000 + (i) * 0x8)
#define   PPE_L3_IF_WORDS		2
#define   PPE_L3_IF_MRU			GENMASK(13, 0)
#define   PPE_L3_IF_MTU			GENMASK(27, 14)
#define   PPE_L3_IF_TTL_DEC_BYPASS	BIT(28)
#define   PPE_L3_IF_IPV4_ROUTE_EN	BIT(29)
#define   PPE_L3_IF_IPV6_ROUTE_EN	BIT(30)
#define   PPE_L3_IF_ICMP_TRIGGER_EN	BIT(31)
/* Second word of the entry. */
#define   PPE_L3_IF_TTL_EXCEED_CMD	GENMASK(1, 0)
#define     PPE_L3_IF_TTL_EXCEED_TO_CPU	3
#define   PPE_L3_IF_TTL_EXCEED_DEACCEL	BIT(2)
#define   PPE_L3_IF_MAC_BITMAP		GENMASK(10, 3)
#define   PPE_L3_IF_PPPOE_EN		BIT(11)

#define PPE_HOST_TBL(i)			(PPE_L3_BASE + 0x20000 + (i) * 0x10)
#define   PPE_HOST_E_VALID_OFF		0
#define   PPE_HOST_E_VALID_LEN		1
#define   PPE_HOST_E_KEY_TYPE_OFF	1
#define   PPE_HOST_E_KEY_TYPE_LEN	2
#define   PPE_HOST_E_IPV6_OFF		22
#define   PPE_HOST_E_IPV4_OFF		32
#define   PPE_HOST_E_IPV4_LEN		32
#define   PPE_HOST_KEY_IPV4		0
#define   PPE_HOST_KEY_IPV6		2
#define PPE_IN_FLOW_TBL(i)		(PPE_L3_BASE + 0x40000 + (i) * 0x20)
/* Flow entry fields, as bit offset and width within the entry's words. The
 * IPv4 and IPv6 forms agree up to the address: the ports sit at the same place
 * and only the address offset differs.
 */
#define   PPE_FLOW_E_VALID_OFF		0
#define   PPE_FLOW_E_VALID_LEN		1
#define   PPE_FLOW_E_TYPE_OFF		1
#define   PPE_FLOW_E_TYPE_LEN		1
#define   PPE_FLOW_E_HOST_IDX_OFF	3
#define   PPE_FLOW_E_HOST_IDX_LEN	13
#define   PPE_FLOW_E_HOST_IDX_MASK	GENMASK(15, 3)
#define   PPE_FLOW_E_PROTO_OFF		16
#define   PPE_FLOW_E_PROTO_LEN		2
#define   PPE_FLOW_E_AGE_OFF		18
#define   PPE_FLOW_E_AGE_LEN		2
#define   PPE_FLOW_E_AGE_MASK		GENMASK(19, 18)
#define   PPE_FLOW_E_SRC_IF_VALID_OFF	20
#define   PPE_FLOW_E_SRC_IF_VALID_LEN	1
#define   PPE_FLOW_E_SRC_IF_OFF		21
#define   PPE_FLOW_E_SRC_IF_LEN		8
#define   PPE_FLOW_E_FWD_TYPE_OFF	29
#define   PPE_FLOW_E_FWD_TYPE_LEN	3
#define   PPE_FLOW_E_NEXTHOP_OFF	32
#define   PPE_FLOW_E_NEXTHOP_LEN	12
#define   PPE_FLOW_E_NEW_PORT_OFF	44
#define   PPE_FLOW_E_NEW_PORT_LEN	16
#define   PPE_FLOW_E_IPV4_OFF		76
#define   PPE_FLOW_E_IPV4_LEN		32
#define   PPE_FLOW_E_SPORT_OFF		108
#define   PPE_FLOW_E_SPORT_LEN		16
#define   PPE_FLOW_E_DPORT_OFF		124
#define   PPE_FLOW_E_DPORT_LEN		16
/* A protocol the two-bit field cannot name keys on the IP protocol instead,
 * in the bits the source port holds for one that can.
 */
#define   PPE_FLOW_E_IP_PROTO_OFF	108
#define   PPE_FLOW_E_IP_PROTO_LEN	8
#define   PPE_FLOW_E_IPV6_OFF		140
#define   PPE_FLOW_E_PRI_PROFILE_OFF	63
#define   PPE_FLOW_E_PRI_PROFILE_LEN	5

#define   PPE_FLOW_E_TYPE_IPV6		BIT(1)
#define PPE_IN_NEXTHOP_TBL(i)		(PPE_L3_BASE + 0x60000 + (i) * 0x10)
#define   PPE_NEXTHOP_WORDS		4
#define   PPE_NEXTHOP_TYPE_OFF		0
#define   PPE_NEXTHOP_TYPE_LEN		1
#define   PPE_NEXTHOP_TYPE_PORT		1
#define   PPE_NEXTHOP_PORT_OFF		1
#define   PPE_NEXTHOP_PORT_LEN		8
#define   PPE_NEXTHOP_POST_L3_IF_OFF	9
#define   PPE_NEXTHOP_POST_L3_IF_LEN	8
#define   PPE_NEXTHOP_CTAG_FMT_OFF	31
#define   PPE_NEXTHOP_CTAG_FMT_LEN	1
#define   PPE_NEXTHOP_CVID_OFF		32
#define   PPE_NEXTHOP_CVID_LEN		12
#define   PPE_NEXTHOP_PUB_IP_IDX_OFF	44
#define   PPE_NEXTHOP_PUB_IP_IDX_LEN	4
#define   PPE_NEXTHOP_MAC_OFF		48
#define   PPE_NEXTHOP_MAC_LEN		48
#define   PPE_NEXTHOP_DNAT_IP_OFF	96
#define   PPE_NEXTHOP_DNAT_IP_LEN	32

/* Egress L3 interface: source MAC and PPPoE session, in the PTX block. */
#define PPE_EG_L3_IF_TBL(i)		(PPE_PTX_BASE + 0xe000 + (i) * 0x10)
#define   PPE_EG_L3_IF_ENTRIES		256
#define   PPE_EG_L3_IF_WORDS		3
#define   PPE_EG_L3_IF_MAC_OFF		0
#define   PPE_EG_L3_IF_MAC_LEN		48
#define   PPE_EG_L3_IF_SESSION_OFF	48
#define   PPE_EG_L3_IF_SESSION_LEN	16
#define   PPE_EG_L3_IF_PPPOE_EN_OFF	64
#define   PPE_EG_L3_IF_PPPOE_EN_LEN	1

/* --- Ingress policer (base 0x100000) --- */
#define PPE_POLICER_BASE		0x100000

#define PPE_IN_FLOW_CNT_TBL(i)		(PPE_POLICER_BASE + 0x20000 + (i) * 0x10)
#define   PPE_FLOW_CNT_WORDS		3
#define   PPE_FLOW_CNT_BYTES_HI		GENMASK(7, 0)
#define   PPE_FLOW_CNT_BYTES		GENMASK_ULL(39, 0)

/* The counter tables that carry a drop pair are five words: packets and bytes,
 * then the same pair again for what was dropped.
 */
#define PPE_CNT_DROP_WORDS		5
#define PPE_CNT_DROP_OFF		72

#define PPE_RT_IF_CNT_TBL(i)		(PPE_POLICER_BASE + 0x40000 + (i) * 0x20)
#define   PPE_RT_IF_CNT_ENTRIES		512

#define PPE_POLICER_CMPST_LEN(p)	(PPE_POLICER_BASE + (p) * 0x4)
#define   PPE_CMPST_LENGTH		GENMASK(4, 0)

#define PPE_POLICER_DROP_BYPASS		(PPE_POLICER_BASE + 0x20)
#define   PPE_DROP_BYPASS_EN		BIT(0)

/* One table counts both why a frame was sent to the CPU and why one was
 * dropped: the first 256 entries are CPU codes, the rest are a drop code per
 * port, eight ports to a code.
 */
#define PPE_DROP_CPU_CNT_TBL(i)		(PPE_POLICER_BASE + 0x60000 + (i) * 0x10)
#define   PPE_CPU_CODE_ENTRIES		256
#define   PPE_DROP_CODE_PORTS		8
#define   PPE_DROP_CPU_ENTRIES		1280

/* One entry per VSI: what the L2 stage saw and what it discarded, and the
 * VLAN-tagged frames classified into it.
 */
#define PPE_VLAN_CNT_TBL(v)		(PPE_POLICER_BASE + 0x78000 + (v) * 0x10)
#define PPE_PRE_L2_CNT_TBL(v)		(PPE_POLICER_BASE + 0x7c000 + (v) * 0x20)

#define PPE_POLICER_TIME_SLOT		(PPE_POLICER_BASE + 0x40)
#define   PPE_POLICER_SLOT_TIME		GENMASK(9, 0)
/* The refresh period every meter in the block shares, in units of 8 PPE
 * clocks, as ppe_rate_limit_init programs it.
 */
#define PPE_POLICER_SLOT		600

/* One meter per classifier rule, bound by the rule's action. The fields are
 * the port meter's in a different order and without its frame-type filter,
 * and the two words past the rate carry the exceed and violate actions: left
 * at zero, a violation drops.
 */
#define PPE_ACL_METER(i)		(PPE_POLICER_BASE + 0x4000 + (i) * 0x10)
#define   PPE_ACL_METER_ENTRIES		512
#define   PPE_ACL_METER_EN		BIT(0)		/* word 0 */
#define   PPE_ACL_METER_MODE		BIT(3)		/* word 0 */
#define   PPE_ACL_METER_TOKEN_UNIT	GENMASK(6, 4)	/* word 0 */
#define   PPE_ACL_METER_UNIT		BIT(7)		/* word 0: packets */
#define   PPE_ACL_METER_CBS		GENMASK(23, 8)	/* word 0 */
#define   PPE_ACL_METER_CIR_LO		GENMASK(31, 24)	/* word 0 */
#define   PPE_ACL_METER_CIR_HI		GENMASK(9, 0)	/* word 1 */

/* The meter's token buckets, committed and excess, two words that commit on
 * the second - the port meter's table one block over, per meter index.
 */
#define PPE_ACL_METER_CRDT(i)		(PPE_POLICER_BASE + 0x8000 + (i) * 0x10)

/* Green, yellow and red counters per meter, laid out like PPE_ACL_CNT. */
#define PPE_ACL_METER_CNT(i, c)		(PPE_POLICER_BASE + 0x10000 + \
					 ((i) * 3 + (c)) * 0x10)
#define   PPE_METER_CNT_RED		2

#define PPE_PORT_METER_W0(p)		(PPE_POLICER_BASE + 0xc000 + (p) * 0x10)
#define   PPE_METER_EN			BIT(0)
#define   PPE_METER_FRAME_TYPE		GENMASK(6, 2)
#define   PPE_METER_MODE		BIT(8)
#define   PPE_METER_TOKEN_UNIT		GENMASK(11, 9)
#define   PPE_METER_UNIT		BIT(12)
#define   PPE_METER_CBS			GENMASK(28, 13)
#define   PPE_METER_CIR_LO		GENMASK(31, 29)
#define PPE_PORT_METER_W1(p)		(PPE_POLICER_BASE + 0xc000 + (p) * 0x10 + 0x4)
#define   PPE_METER_CIR_HI		GENMASK(14, 0)
#define PPE_PORT_METER_W2(p)		(PPE_POLICER_BASE + 0xc000 + (p) * 0x10 + 0x8)
#define PPE_PORT_METER_W3(p)		(PPE_POLICER_BASE + 0xc000 + (p) * 0x10 + 0xc)

/* The meter's token buckets, committed and excess, one entry per port and two
 * words wide, the second of which commits it.
 */
#define PPE_PORT_METER_CRDT(p)		(PPE_POLICER_BASE + 0xd000 + (p) * 0x10)

#define PPE_PORT_TX_DROP_CNT(p)	(PPE_POLICER_BASE + 0x7d000 + (p) * 0x10)
#define PPE_VP_TX_DROP_CNT(v)		(PPE_POLICER_BASE + 0x7e000 + (v) * 0x10)

#define PPE_PORT_METER_CNT(p, c)	(PPE_POLICER_BASE + 0xe000 + \
					 ((p) * 3 + (c)) * 0x10)

/* --- Traffic Manager (base 0x400000) --- */
#define PPE_TM_BASE			0x400000

#define PPE_TM_TDM_DEPTH		(PPE_TM_BASE + 0x0)
#define   PPE_TM_TDM_DEPTH_MASK		GENMASK(7, 0)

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

#define PPE_TM_DEQ_DIS(q)		(PPE_TM_BASE + 0x30000 + (q) * 0x10)
#define   PPE_DEQ_DIS			BIT(0)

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
#define   PPE_PSCH_ENS_PORT_BMP		GENMASK(15, 8)

#define PPE_TM_IPG_PRE_LEN		(PPE_TM_BASE + 0x8)
#define   PPE_IPG_PRE_LEN		GENMASK(4, 0)

#define PPE_TM_SHP_SLOT_PORT		(PPE_TM_BASE + 0x18)
#define   PPE_PORT_SHP_SLOT_TIME	GENMASK(11, 0)

#define PPE_TM_SHP_SLOT_L0		(PPE_TM_BASE + 0x10)
#define PPE_TM_SHP_SLOT_L1		(PPE_TM_BASE + 0x14)
#define   PPE_SHP_SLOT_TIME		GENMASK(11, 0)

/* A scheduler node's shaper is two token buckets in one entry, committed and
 * excess, one per input the node offers its parent, and each has its own
 * enable. W0 is the committed rate and depth, W1 the excess pair in the same
 * two fields, W2 the units and the enables. The credit entry is one bucket per
 * input as well, which is why clearing it takes both of its words.
 */
#define PPE_TM_L0_SHP_CREDIT(q)		(PPE_TM_BASE + 0x1a000 + (q) * 0x10)
#define PPE_TM_L0_SHP_CFG(q)		(PPE_TM_BASE + 0x1c000 + (q) * 0x10)
#define PPE_TM_L1_SHP_CREDIT(n)		(PPE_TM_BASE + 0x5c000 + (n) * 0x10)
#define PPE_TM_L1_SHP_CFG(n)		(PPE_TM_BASE + 0x5e000 + (n) * 0x10)
#define   PPE_SHP_CIR			GENMASK(17, 0)
#define   PPE_SHP_CBS			GENMASK(31, 18)
#define   PPE_SHP_TOKEN_UNIT		GENMASK(2, 0)
#define   PPE_SHP_METER_UNIT		BIT(3)
#define   PPE_SHP_C_EN			BIT(4)
#define   PPE_SHP_E_EN			BIT(5)

#define PPE_TM_PSCH_SHP_SIGN(p)	(PPE_TM_BASE + 0x70000 + (p) * 0x10)
#define PPE_TM_PSCH_SHP_CREDIT(p)	(PPE_TM_BASE + 0x72000 + (p) * 0x10)

#define PPE_TM_PSCH_SHP_CFG_W0(p)	(PPE_TM_BASE + 0x74000 + (p) * 0x10)
#define   PPE_PSCH_SHP_CIR		GENMASK(17, 0)
#define   PPE_PSCH_SHP_CBS		GENMASK(31, 18)
#define PPE_TM_PSCH_SHP_CFG_W1(p)	(PPE_TM_BASE + 0x74000 + (p) * 0x10 + 0x4)
#define   PPE_PSCH_SHP_TOKEN_UNIT	GENMASK(2, 0)
#define   PPE_PSCH_SHP_METER_UNIT	BIT(3)
#define   PPE_PSCH_SHP_EN		BIT(4)

/* --- Buffer Manager (base 0x600000) --- */
#define PPE_BM_BASE			0x600000

#define PPE_BM_FC_MODE(i)		(PPE_BM_BASE + 0x100 + (i) * 0x4)
#define   PPE_BM_FC_EN			BIT(0)

#define PPE_BM_GROUP_ID(i)		(PPE_BM_BASE + 0x180 + (i) * 0x4)

#define PPE_BM_SHARED_GRP(g)		(PPE_BM_BASE + 0x290 + (g) * 0x4)
#define   PPE_BM_SHARED_LIMIT		GENMASK(10, 0)

/* Live occupancy, in buffers: what a BM port is holding, and what it was
 * holding after it asked the link to pause.
 */
#define PPE_BM_PORT_CNT(i)		(PPE_BM_BASE + 0x1c0 + (i) * 0x4)
#define   PPE_BM_PORT_CNT_VAL		GENMASK(10, 0)
#define PPE_BM_PORT_REACT_CNT(i)	(PPE_BM_BASE + 0x240 + (i) * 0x4)
#define   PPE_BM_PORT_REACT_CNT_VAL	GENMASK(8, 0)
#define PPE_BM_SHARED_GRP_CNT(g)	(PPE_BM_BASE + 0x280 + (g) * 0x4)
#define   PPE_BM_SHARED_GRP_CNT_VAL	GENMASK(10, 0)
/* The buffer manager has four shared groups. */
#define   PPE_BM_SHARED_GROUPS		4

/* Ingress drops live in the PRX block, not the BM's own: one entry per BM port
 * for a buffer overload and a second, PPE_BM_PORTS higher, for a drop the flow
 * control caused.
 */
#define PPE_BM_DROP_STAT(i)		(PPE_PRX_BASE + 0x3000 + (i) * 0x10)

#define PPE_BM_PORT_FC_W0(i)		(PPE_BM_BASE + 0x1000 + (i) * 0x10)
#define PPE_BM_PORT_FC_W1(i)		(PPE_BM_BASE + 0x1000 + (i) * 0x10 + 0x4)
#define   PPE_BM_REACT_LIMIT		GENMASK(8, 0)
#define   PPE_BM_RESUME_FLOOR		GENMASK(17, 9)
#define   PPE_BM_RESUME_OFF		GENMASK(28, 18)
#define   PPE_BM_CEILING_LO		GENMASK(31, 29)
#define   PPE_BM_CEILING_HI		GENMASK(7, 0)
#define   PPE_BM_WEIGHT			GENMASK(10, 8)
#define   PPE_BM_DYNAMIC		BIT(11)
#define   PPE_BM_PREALLOC		GENMASK(22, 12)

/* --- Queue Manager (base 0x800000) --- */
#define PPE_QM_BASE			0x800000

/* Draining a queue: the gate that stops it filling, and the flush that hands
 * its buffers back to the group. FLUSH_BUSY is written to start the flush and
 * the hardware clears it; FLUSH_STATUS says whether it worked.
 */
#define PPE_QM_FLUSH_CFG		(PPE_QM_BASE + 0x0)
#define   PPE_FLUSH_QID			GENMASK(8, 0)
#define   PPE_FLUSH_STATUS		BIT(10)
#define   PPE_FLUSH_DST_PORT		GENMASK(23, 21)
#define   PPE_FLUSH_ALL_QUEUES		BIT(24)
#define   PPE_FLUSH_BUSY		BIT(31)

#define PPE_QM_ENQ_OPR(q)		(PPE_QM_BASE + 0x5c000 + (q) * 0x10)
#define   PPE_ENQ_DISABLE		BIT(0)

#define PPE_QM_UCAST_MAP(i)		(PPE_QM_BASE + 0x10000 + (i) * 0x10)
#define   PPE_QM_PROFILE_ID		GENMASK(3, 0)
#define   PPE_QM_QUEUE_ID		GENMASK(11, 4)

#define PPE_QM_UCAST_HASH_MAP(i)	(PPE_QM_BASE + 0x30000 + (i) * 0x10)
#define   PPE_QM_HASH_CLASS		GENMASK(3, 0)

#define PPE_QM_UCAST_PRI_MAP(i)		(PPE_QM_BASE + 0x42000 + (i) * 0x10)
#define   PPE_QM_PRI_CLASS		GENMASK(3, 0)

#define PPE_QM_MCAST_PRI_MAP(p, i)	(PPE_QM_BASE + 0x100 + (p) * 0x40 + \
					 (i) * 0x4)

#define PPE_QM_AC_UNI_W0(i)		(PPE_QM_BASE + 0x48000 + (i) * 0x10)
#define PPE_QM_AC_UNI_W1(i)		(PPE_QM_BASE + 0x48000 + (i) * 0x10 + 0x4)
#define PPE_QM_AC_UNI_W2(i)		(PPE_QM_BASE + 0x48000 + (i) * 0x10 + 0x8)
#define PPE_QM_AC_UNI_W3(i)		(PPE_QM_BASE + 0x48000 + (i) * 0x10 + 0xc)
#define   PPE_AC_EN			BIT(0)
#define   PPE_AC_WRED_EN		BIT(1)
/* The vendor calls this FORCE_AC_EN and the in-kernel ppe driver calls it
 * FC_EN; measured, it is what makes the limit bind. A queue held to twelve
 * buffers under a 20 Mbit/s ceiling passes 5 Mbit/s with this set and the
 * ceiling's full rate with it clear, so clear means the limit is advisory.
 * The vendor leaves it clear, and so does this driver until a port is shaped.
 */
#define   PPE_AC_FORCE_AC_EN		BIT(2)
#define   PPE_AC_COLOR_AWARE		BIT(3)
#define   PPE_AC_GRP_ID			GENMASK(5, 4)
#define PPE_AC_GROUPS			4
#define   PPE_AC_SHARED_DYNAMIC		BIT(17)
#define   PPE_AC_SHARED_WEIGHT		GENMASK(20, 18)
#define   PPE_AC_SHARED_CEILING		GENMASK(31, 21)
/* W1: how far below the limit a green frame starts to be dropped early. */
#define   PPE_AC_GAP_GRN_MIN		GENMASK(10, 0)
/* The yellow and red limits and early-drop starts, as gaps below the green
 * limit; the yellow start straddles W1 and W2.
 */
#define   PPE_AC_GAP_YEL_MAX		GENMASK(21, 11)
#define   PPE_AC_GAP_YEL_MIN_LO		GENMASK(31, 22)
#define   PPE_AC_GAP_YEL_MIN_HI		BIT(0)		/* W2 */
#define   PPE_AC_GAP_RED_MAX		GENMASK(11, 1)	/* W2 */
#define   PPE_AC_GAP_RED_MIN		GENMASK(22, 12)	/* W2 */
#define   PPE_AC_GRN_RESUME_OFF		GENMASK(23, 13)

#define PPE_QM_AC_MUL_W0(i)		(PPE_QM_BASE + 0x4a000 + (i) * 0x10)
#define PPE_QM_AC_MUL_W1(i)		(PPE_QM_BASE + 0x4a000 + (i) * 0x10 + 0x4)
#define PPE_QM_AC_MUL_W2(i)		(PPE_QM_BASE + 0x4a000 + (i) * 0x10 + 0x8)
#define   PPE_AC_MUL_EN			BIT(0)
#define   PPE_AC_MUL_CEILING		GENMASK(26, 16)
#define   PPE_AC_MUL_GRN_RESUME_OFF	GENMASK(17, 7)

/* Live occupancy, in buffers: what a queue is holding right now rather than
 * what has passed through it.
 */
#define PPE_QM_AC_UNI_CNT(q)		(PPE_QM_BASE + 0x4e000 + (q) * 0x10)
#define   PPE_AC_UNI_PEND_CNT		GENMASK(11, 0)
#define PPE_QM_AC_MUL_CNT(q)		(PPE_QM_BASE + 0x52000 + (q) * 0x10)
#define   PPE_AC_MUL_PEND_CNT		GENMASK(12, 0)
#define PPE_QM_AC_GRP_CNT(g)		(PPE_QM_BASE + 0x54000 + (g) * 0x10)
#define   PPE_AC_GRP_PEND_CNT		GENMASK(15, 0)
#define   PPE_AC_GRP_ALLOC_USED		GENMASK(31, 16)

/* Per-queue drops, one entry per drop reason and colour. A unicast queue has
 * WRED and forced drops for each of the three colours; a multicast queue only
 * the forced ones, and its table is one block per port.
 */
#define PPE_QM_UNI_DROP_CNT(q, t)	(PPE_QM_BASE + 0x1e0000 + \
					 ((q) * PPE_UNI_DROP_TYPES + (t)) * 0x10)
#define   PPE_UNI_DROP_TYPES		6
#define PPE_QM_MUL_DROP_CNT(p, q, t)	(PPE_QM_BASE + 0x1f0000 + \
					 (p) * 0x1000 + \
					 ((q) * PPE_MUL_DROP_TYPES + (t)) * 0x10)
#define   PPE_MUL_DROP_TYPES		3
/* The CPU port has sixteen multicast queues, every other port four. */
#define   PPE_MUL_QUEUES_CPU		16
#define   PPE_MUL_QUEUES_PORT		4

#define PPE_QM_AC_GRP_W0(g)		(PPE_QM_BASE + 0x4c000 + (g) * 0x10)
#define PPE_QM_AC_GRP_W1(g)		(PPE_QM_BASE + 0x4c000 + (g) * 0x10 + 0x4)
#define PPE_QM_AC_GRP_W2(g)		(PPE_QM_BASE + 0x4c000 + (g) * 0x10 + 0x8)
#define   PPE_AC_GRP_WORDS		3
#define   PPE_AC_GRP_LIMIT		GENMASK(14, 4)
#define   PPE_AC_GRP_PALLOC		GENMASK(26, 16)

/* --- FDB fields --- */
#define PPE_FDB_OP_CMD_ID		GENMASK(3, 0)
#define PPE_FDB_OP_TYPE			GENMASK(7, 5)
#define PPE_FDB_OP_HASH_BLOCK		GENMASK(9, 8)
#define PPE_FDB_OP_MODE			BIT(10)
#define PPE_FDB_OP_ENTRY_IDX		GENMASK(21, 11)

#define PPE_FDB_RSLT_CMD_ID		GENMASK(3, 0)

#define PPE_FDB_DATA1_VALID		BIT(16)
#define PPE_FDB_DATA1_LKP_VALID		BIT(17)
#define PPE_FDB_DATA1_VSI		GENMASK(22, 18)
#define PPE_FDB_DATA1_DST_LO		GENMASK(31, 23)

#define PPE_FDB_DATA2_DST_HI		GENMASK(2, 0)
#define PPE_FDB_DATA2_DST_TYPE		GENMASK(4, 3)
#define PPE_FDB_DATA2_HIT_AGE		GENMASK(10, 9)

/* --- Constants --- */
#define PPE_NUM_PORTS			8
#define PPE_MAX_SP_PRI			8
#define PPE_L0_QUEUES			300
#define PPE_L0_UCAST_QUEUES		256
/* The CPU port's unicast queues the L0 scheduler serves (l0_port0[]). */
#define PPE_CPU_UCAST_QUEUES		12
/* First unicast queue of a user port. */
#define PPE_PORT_UCAST_BASE		144

#define PPE_BM_BUF_SIZE			256
#define PPE_BM_PORTS			15
#define PPE_BM_PHY_START		8

#define PPE_VSI_MAX			32
#define PPE_VSI_NO_VLAN			(PPE_VSI_MAX - 1)
#define PPE_VSI_INVALID			U32_MAX
/* The ingress L3 interfaces: one per VSI, numbered as the VSI, then one per
 * port for a port outside every bridge. Egress interfaces are allocated above.
 */
#define PPE_PORT_L3_IF(port)		(PPE_VSI_MAX + (port))
#define PPE_L3_IF_FIXED			PPE_PORT_L3_IF(QCA_PPE_MAX_PORTS)
#define PPE_DEFAULT_MTU			1514
#define PPE_MAX_FRAME_SIZE		12288
#define PPE_AGE_UNIT_MS			8000

#define PPE_FDB_TBL_NUM			2048
#define PPE_FDB_OP_ADD			0
#define PPE_FDB_OP_DEL			1
#define PPE_FDB_OP_GET			2
#define PPE_FDB_DST_PORT		2
#define PPE_FDB_DST_PORTMAP		3
/* A trunk is named in the destination field of an ordinary port entry: the two
 * trunk ids continue the destination numbering above the physical ports, so the
 * type stays PPE_FDB_DST_PORT. The base is the encoding's, not a port count.
 */
#define PPE_FDB_DST_TRUNK(g)		(32 + (g))
#define PPE_FDB_AGE_STATIC		3
#define PPE_FDB_OP_FLUSH		4

#define PPE_TRUNK_GROUPS		2

#define PPE_XLT_TBL_NUM			64
#define PPE_XLT_NO_VLAN			(PPE_XLT_TBL_NUM - 1)
#define PPE_XLT_MISS_DROP		1
#define PPE_XLT_CVID_ADDORREPLACE	1
#define PPE_XLT_CVID_DEL		2
#define PPE_XLT_CKEY_PRIO_TAGGED	2
#define PPE_XLT_CKEY_TAGGED		4

#define PPE_EG_UNTAGGED			0
#define PPE_EG_TAGGED			1
#define PPE_EG_UNMODIFIED		2

#define PPE_MAX_SERVICE_CODES		256
#define PPE_MAX_CPU_CODES		256
#define PPE_MAX_VPORT			256

#define QM_VP_PORT_OFFSET		0
#define QM_CPU_CODE_OFFSET		1024
#define QM_SERVICE_CODE_OFFSET		2048

struct psch_tdm_data {
	const struct psch_tdm_entry *entries;
	int num;
};

struct bm_tdm_data {
	const struct bm_tdm_entry *entries;
	int num;
};

enum ppe_type {
	PPE_TYPE_IPQ6018,
	PPE_TYPE_IPQ8074,
};

struct ppe_data {
	enum ppe_type type;
	u8 num_ports;
	u8 num_gmacs;
	u8 mru_mtu_ctrl_stride;
	u8 loopback_port;
	/* First of the virtual source ports a CPU-injected frame can carry, up
	 * to PPE_MAX_VPORT; zero where the injection has not been tried.
	 */
	u8 first_vport;
	u8 bm_phy_end;
	u8 bm_internal_start;
	u16 bm_group_buf;
	u16 bm_ceiling;
	u16 qm_total_buf;
	u16 qm_ceiling;
	u16 qm_green_max;
	u16 num_flow_entries;
	u16 num_host_entries;
	u16 num_nexthop_entries;
	const struct psch_tdm_data *psch_tdm;
	const struct bm_tdm_data *bm_tdm;
};

/* Why a flow was not offloaded. Counted so that "it stayed in software" can be
 * answered without a kernel rebuild.
 */
enum ppe_flow_reject {
	PPE_REJECT_INGRESS_PORT,
	PPE_REJECT_INGRESS_VLAN,
	PPE_REJECT_KEY,
	PPE_REJECT_PROTO,
	PPE_REJECT_ACTION,
	PPE_REJECT_L2,
	PPE_REJECT_EGRESS_PORT,
	PPE_REJECT_VP_EGRESS,
	PPE_REJECT_NAT_BOTH,
	PPE_REJECT_NAT_IPV6,
	PPE_REJECT_RESOURCE,
	PPE_REJECT_HW_OP,
	PPE_REJECT_HOST_QDISC,
	PPE_REJECT_MAX,
};

/* One slot of a reference-counted hardware side table. */
struct ppe_res {
	u32 words[PPE_NEXTHOP_WORDS];
	int refcount;
};

/* An uplink routes on a VSI of its own, separate from the L2 bridge, so its
 * download direction reaches the flow lookup: one per port and VLAN, shared by
 * every flow and PPPoE session over it. A session names the uplink's VSI as
 * its L3 interface; the hardware tells sessions apart by id and port alone.
 */
#define PPE_PPPOE_SESSIONS		16

struct ppe_uplink {
	u16 ref;
	u16 vid;
	u8 port;
	/* No VSI of its own when untagged */
	s8 vsi;
	s8 mymac;
	/* The interface its frames route on and its sessions name */
	u8 l3_if;
	int xlt;
};

struct ppe_pppoe_session {
	u16 ref;
	u16 sid;
	u8 smac[ETH_ALEN];
	u8 uplink;
};

struct qca_ppe_bridge_vsi {
	struct net_device *br_dev;
	u32 vsi;
	int refcount;
};

struct qca_ppe_vlan_entry {
	struct net_device *br_dev;
	u16 vid;
	u32 vsi;
	u8 ports;
	u8 pvid_ports;
	int xlt_idx;
	int xlt_pvid_idx;
};

/* What a counter has reached, and the raw register value that total was last
 * brought up to date from.
 */
struct qca_ppe_mib_stats {
	u64 total;
	u64 last;
};

/* A packet-and-byte counter table entry: 32-bit packets, then 40-bit bytes. */
#define PPE_CNT_WORDS			3

/* The queue-side ethtool counters of a user port at most: eight for each of
 * its sixteen unicast queues, five for each multicast queue, two buffer
 * manager drops and three meter colours.
 */
#define PPE_QSTATS_MAX			(16 * 8 + PPE_MUL_QUEUES_PORT * 5 + 2 + 3)

/* A traffic class's rate and the scheduler node that will carry it, worked out
 * before any of it is programmed.
 */
struct ppe_class_shaper {
	u32 cfg;
	u32 credit;
	u32 slot;
	u64 min_bps;
	u64 rate_bps;
};

/* An offloaded red: the port's unicast queues it holds, and the counters its
 * last stats reads saw.
 */
struct ppe_red {
	u32 handle;
	u8 first;
	u8 count;
	u64 base_bytes;
	u32 base_pkts;
	u32 base_drops;
	u32 base_backlog;
	u32 base_early;
	u32 base_pdrop;
	u32 base_dp_drops[3];
	bool gred;
};

/* One red per band of an offloaded ets or prio, and one for the whole port. */
#define PPE_RED_SCOPES			4

/* A port's offloaded qdisc state, kept so that a stats read can be a delta and
 * its queues can be resized without the rate being asked for again.
 */
struct ppe_port_shaper {
	u32 tbf_handle;
	u32 bands_handle;
	struct ppe_red band_tbf;
	u32 drr_handle;
	u32 limit;
	u64 rate_bps;
	u64 queue_rate[PPE_QOS_MAX_PRI + 1];
	struct ppe_red red[PPE_RED_SCOPES];
	u64 base_bytes;
	u32 base_pkts;
	u32 base_drops;
	u32 base_backlog;
	u64 base_host_bytes;
	u64 base_host_pkts;
	/* Offloaded mqprio qdiscs on the port: two while a replacement is
	 * installed and the qdisc it replaces not yet gone.
	 */
	u8 mqprio_users;
};

#define PPE_SB_EGRESS_TCS	16

/* The queues the AQM watches: every hashed queue of a shaped user port and the
 * CPU port's download band.
 */
#define PPE_AQM_QUEUES		128
/* a port's own shaper and one per band, and the CPU port's band */
#define PPE_AQM_GROUPS		(3 * PPE_NUM_PORTS + 1)

/* One queue under the AQM and the bottleneck group it drains through. */
struct ppe_aqm_queue {
	u16 queue;
	u8 group;
	u8 frame_bufs;
	u64 squeezes;
	bool squeezed;
};

/* A bottleneck: the queues that share one shaper, its rate, and CoDel's
 * state for the delay a frame entering any of them sees, in nanoseconds.
 */
struct ppe_aqm_group {
	u64 rate_bps;
	u64 first_above;
	u64 drop_next;
	u32 count;
	u32 lastcount;
	u64 drops;
	bool dropping;
};

struct ppe_aqm {
	struct task_struct *task;
	wait_queue_head_t wait;
	/* Guards the queue list and every write of a unicast queue's
	 * admission control, which the AQM shares with the qdisc offloads.
	 */
	struct mutex lock;
	u16 nqueues;
	u8 ngroups;
	struct ppe_aqm_queue q[PPE_AQM_QUEUES];
	struct ppe_aqm_group g[PPE_AQM_GROUPS];
	u64 ticks;
	u64 squeezes;
	u64 busy_ns;
};

struct ppe_sb_occ {
	u32 cur;
	u32 max;
};

struct ppe_flow_entry;

struct ppe_vp;

/* The tuple a frame of a flow arrives with, and the virtual port it arrives
 * on: what the flow can be told by before the PPE has touched it. Zero in
 * every byte a short address or a missing field leaves, so the key compares
 * and hashes whole.
 */
struct ppe_vp_key {
	union {
		__be32 v4[2];
		struct in6_addr v6[2];
	} addr;
	__be16 port[2];
	u8 proto;
	u8 v6;
	u8 vp;
	u8 pad;
};

/* A flow offloaded with a virtual port as its ingress. @key.vp is zero for
 * every other flow. @hold and @pass are jiffies, zero when unset: until @hold
 * the flow's frames take the host's path, because the PPE just returned one;
 * from @pass the bridge is taught the flow's source address by a frame of its
 * own, to keep what only the host sees of a flow, the bridge's address entry,
 * alive. @shaped says the flow's frames wait in the upload shaper's qdisc
 * before the PPE routes them (ppe_flow_vp_shape()); it is set before the flow
 * is added and not changed after.
 */
struct ppe_vp_flow {
	struct hlist_node node;
	unsigned long hold;
	unsigned long pass;
	struct ppe_vp_key key;
	bool shaped;
};

/* The flow a CPU last found for a frame, with the table's generation it was
 * found in: while that is still the table's, no flow has come or gone since,
 * and a frame of the same tuple is that flow's.
 */
struct ppe_vp_cache {
	struct ppe_vp_key key;
	struct ppe_vp_flow *f;
	unsigned int gen;
};

struct qca_ppe_priv {
	struct dsa_switch ds;
	struct regmap *regmap;
	const struct ppe_data *data;
	spinlock_t fdb_lock;
	u32 fdb_cmd_id;
	u32 fdb_rd_cmd_id;
	/* Guards the flow tables and the operation engine that reaches them. */
	struct mutex flow_lock;
	u32 flow_cmd_id;
	struct rhashtable flow_table;
	struct list_head flow_list;
	bool ft_stopped;
	struct ppe_res *eg_l3_if;
	struct ppe_res *pub_ip;
	struct ppe_res *nexthop;
	struct ppe_res *my_mac;
	u16 *host_ref;
	/* Per flow index: the flow whose frames the PPE routes to the CPU
	 * port for ppe_flow_xmit() to send on, NULL for none. An entry is
	 * freed, and its conntrack put, only a grace period after it left
	 * its slot.
	 */
	struct ppe_flow_entry __rcu **flow_slot;
	atomic_t flow_xmit_drop;
	/* frames whose index names a flow whose tuple they do not carry,
	 * and frames whose headers end before the tuple
	 */
	atomic_t flow_xmit_other_flow;
	atomic_t flow_xmit_unparsed;
	/* frames meant for the download shaper that found no device to pass */
	atomic_t flow_shaper_miss;
	/* merged uploads handed to the shaper, their segments, and frames the
	 * shaper gave their own PPPoE length
	 */
	atomic_t flow_ul_aggs;
	atomic_t flow_ul_agg_segs;
	atomic_t shaper_pppoe_len;
	/* The shaper devices this driver created for a direction, download
	 * first, NULL for none, and how often one found the conduit's queue
	 * full and left the frame in its qdisc.
	 */
	struct net_device *shaper_dev[2];
	/* What marks a frame ppe_flow_xmit() built for a switch port to the
	 * shaper device it passes, by port: a dst only this driver holds.
	 */
	struct metadata_dst *shaper_md[PPE_NUM_PORTS];
	atomic_t shaper_busy;
	/* The queues of the shaper devices stopped for a conduit queue that
	 * refused a frame, download device in the low half
	 * (ppe_shaper_wait()); cleared by ppe_shaper_tx_wake().
	 */
	unsigned long shaper_wait;
	bool ct_dscp;
	/* The software shapers offloaded flows are handed to: the ifb carrying
	 * the download qdisc and the uplink device carrying the upload one, by
	 * ifindex and by the name they were set by. Zero is none. Written under
	 * flow_lock, read locklessly on the receive path.
	 */
	int dl_shaper;
	int ul_shaper;
	/* The devices dl_shaper and uplink_dev name, so that a frame handed to
	 * them does not look them up by ifindex. Set under flow_lock with the
	 * index, and cleared by the netdev notifier before the device goes.
	 */
	struct net_device __rcu *dl_ndev;
	struct net_device __rcu *uplink_ndev;
	char dl_shaper_name[IFNAMSIZ];
	char ul_shaper_name[IFNAMSIZ];
	/* The WAN's L3 device, named apart from the shapers so that its path
	 * is known when only the download is shaped; zero for none, when the
	 * upload shaper's device stands in for it.
	 */
	int uplink_dev;
	char uplink_name[IFNAMSIZ];
	/* Where the uplink device meets the switch: the port, and the VLAN and
	 * PPPoE session on it, zero for none. ul_port is PPE_UL_UNKNOWN when no
	 * uplink is named and the upload shaper's device leads to no port, and
	 * PPE_UL_NONE when the uplink is on another switch or a named one has no
	 * path. ul_tpid is the VLAN's protocol, zero when the port carries more
	 * than one tag. ul_dev is the uplink_dev the path was resolved for, zero
	 * when the upload shaper's device stood in. Written under flow_lock and
	 * ul_seq.
	 */
	int ul_dev;
	int ul_port;
	u16 ul_vid;
	__be16 ul_tpid;
	u16 ul_sid;
	/* The PPPoE peer's address and the uplink's own, as u64, for upload
	 * frames the shaper device builds itself.
	 */
	u64 ul_h_dest;
	u64 ul_h_source;
	/* Lets the shaper's transmit path, which does not take flow_lock, read
	 * the uplink's path above as one.
	 */
	seqlock_t ul_seq;
	u16 l3_if_ref[PPE_VSI_MAX];
	struct ppe_uplink uplink[PPE_PPPOE_SESSIONS];
	struct ppe_pppoe_session pppoe[PPE_PPPOE_SESSIONS];
	u32 flow_reject[PPE_REJECT_MAX];
	u32 flow_offloaded;
	u32 flow_reinstalled;
	u32 flow_destroy_miss;
	u32 flow_stale;
	u32 flow_sparse_promoted;
	u32 flow_sparse_demoted;
	u32 sparse_tick;
	/* Guards the VSI, translation-index and bridge-VLAN state, and the
	 * read-modify-write an MDB update makes of an FDB entry. The switchdev
	 * ops reach it under rtnl, the FDB and MDB work from a workqueue that
	 * holds none. Taken after flow_lock wherever both are needed.
	 */
	struct mutex vlan_lock;
	/* Free entries of every ACL hardware list. Guarded by its own lock
	 * because the small-packet module parameters reach the table from a
	 * writer that holds no rtnl.
	 */
	u8 acl_free[PPE_ACL_LISTS];
	DECLARE_BITMAP(acl_meter_used, PPE_ACL_METER_ENTRIES);
	struct list_head acl_rules;
	struct mutex acl_lock;
	u32 acl_udf_ctrl[PPE_ACL_UDF_CLASSES][PPE_ACL_UDF_WINDOWS];
	u32 acl_udf_refs[PPE_ACL_UDF_CLASSES][PPE_ACL_UDF_WINDOWS];
	/* Indexed by direction: egress 0, ingress 1. */
	u8 mirror_port[2];
	u16 mirror_ref[2];
	u8 mirror_dir_ref[QCA_PPE_MAX_PORTS][2];
	struct ppe_port_shaper shaper[QCA_PPE_MAX_PORTS];
	/* the pause each port's link resolved, which shaping overrides */
	bool port_tx_pause[PPE_NUM_PORTS];
	/* Each egress admission group's kind, depth in buffers and ports; a
	 * group with no port is free.
	 */
	struct ppe_ac_grp {
		u8 kind;
		u8 ports;
		u32 bufs;
	} ac_grp[PPE_AC_GROUPS];
	struct ppe_sb_occ sb_occ_ing[PPE_NUM_PORTS];
	struct ppe_sb_occ sb_occ_eg[PPE_NUM_PORTS][PPE_SB_EGRESS_TCS];
	/* A red's static limit and early drop gap per unicast queue, in
	 * buffers; a limit of zero is a queue with no red.
	 */
	u16 red_max[PPE_L0_UCAST_QUEUES];
	u16 red_gap[PPE_L0_UCAST_QUEUES];
	/* GRED: yellow max/min and red max/min gaps; zero for a colour-blind red. */
	u16 gred_gap[PPE_L0_UCAST_QUEUES][4];
	DECLARE_BITMAP(gred_queues, PPE_L0_UCAST_QUEUES);
	/* Each unicast queue's admission control word 0 as configured, which a
	 * queue the AQM squeezed returns to.
	 */
	u32 ac_w0[PPE_L0_UCAST_QUEUES];
	struct ppe_aqm aqm;
	struct dentry *debugfs;
	struct devlink_region *regions[3];
	DECLARE_BITMAP(vsi_bitmap, PPE_VSI_MAX);
	DECLARE_BITMAP(xlt_bitmap, PPE_XLT_TBL_NUM);
	/* The VSI each port is bound to, 0 outside a bridge. */
	u32 port_vsi[QCA_PPE_MAX_PORTS];
	/* The VSI a standalone port's untagged frames are classified into
	 * while it carries a tagged uplink, 0 while it has none.
	 */
	u8 port_untag_vsi[QCA_PPE_MAX_PORTS];
	/* The member mask each VSI was last programmed with, so a bridge flag
	 * that narrows a flood class can reprogram every VSI it reaches.
	 */
	u32 vsi_member[PPE_VSI_MAX];
	unsigned long port_brflags[QCA_PPE_MAX_PORTS];
	u32 port_isolated;
	/* Member and transmitting-member masks of each trunk group, and the
	 * hash fields the one global register is programmed with. Written from
	 * the LAG ops under rtnl and read wherever a VSI is programmed.
	 */
	u8 trunk_members[PPE_TRUNK_GROUPS];
	u8 trunk_tx[PPE_TRUNK_GROUPS];
	/* The groups an active-backup bond owns, one bit each. */
	u8 trunk_backup;
	u32 trunk_hash;
	struct qca_ppe_bridge_vsi bridges[QCA_PPE_MAX_BRIDGES];
	struct qca_ppe_vlan_entry vlans[PPE_VSI_MAX];
	struct net_device *port_br_dev[QCA_PPE_MAX_PORTS];
	u32 vlan_filtering;
	struct notifier_block netdev_nb;
	/* Virtual source ports of non-switch bridge ports, by port number;
	 * written under both locks.
	 */
	struct ppe_vp __rcu *vp[PPE_MAX_VPORT];
	unsigned int vp_next;
	struct hlist_head *vp_hash;
	u32 vp_hash_mask;
	/* Counts the flows added to and removed from vp_hash, under flow_lock;
	 * read without it, with the per-CPU cache of the last flow found.
	 */
	unsigned int vp_gen;
	struct ppe_vp_cache __percpu *vp_cache;
	bool vp_stopped;
	struct notifier_block vp_nb;
	u16 port_pvid[QCA_PPE_MAX_PORTS];
	struct clk *ppe_clk;
	struct clk *port_rx_clk[QCA_PPE_MAX_PORTS];
	struct clk *port_tx_clk[QCA_PPE_MAX_PORTS];
	struct reset_control *port_rst[QCA_PPE_MAX_PORTS];
	bool port_xgmac[QCA_PPE_MAX_PORTS];
	bool mib_xgmac[QCA_PPE_MAX_PORTS];
	bool mib_rebase[QCA_PPE_MAX_PORTS];
	struct qca_ppe_mib_stats *port_mib;
	struct qca_ppe_mib_stats *port_qstats;
	/* Guards port_mib, port_qstats, port_xgmac, mib_xgmac and mib_rebase; get_stats64
	 * takes it in atomic context, so it is never a mutex.
	 */
	spinlock_t mib_lock;
	struct delayed_work mib_work;
	struct delayed_work sparse_work;
};

extern const struct psch_tdm_data cppe_psch_tdm_data;
extern const struct psch_tdm_data hppe_psch_tdm_data;

extern const struct bm_tdm_data cppe_bm_tdm_data;
extern const struct bm_tdm_data hppe_bm_tdm_data;

/* Set or read a field of a multi-word hardware table entry. Such a field
 * straddles 32-bit boundaries, so neither can be expressed with FIELD_PREP.
 */
static inline void ppe_entry_clear(u32 *words, u32 offset, u32 len)
{
	u32 i;

	for (i = offset; i < offset + len; i++)
		words[i / 32] &= ~BIT(i % 32);
}

static inline void ppe_entry_set(u32 *words, u32 offset, u32 len, u64 val)
{
	u32 word = offset / 32;
	u32 bit = offset % 32;

	val &= (len >= 64) ? U64_MAX : (1ULL << len) - 1;

	words[word] |= (u32)(val << bit);
	if (bit + len > 32)
		words[word + 1] |= (u32)(val >> (32 - bit));
	if (bit + len > 64)
		words[word + 2] |= (u32)(val >> (64 - bit));
}

static inline u64 ppe_entry_get(const u32 *words, u32 offset, u32 len)
{
	u32 word = offset / 32;
	u32 bit = offset % 32;
	u64 val = words[word] >> bit;

	if (bit + len > 32)
		val |= (u64)words[word + 1] << (32 - bit);

	return len >= 64 ? val : val & ((1ULL << len) - 1);
}

static inline struct qca_ppe_priv *ds_to_priv(struct dsa_switch *ds)
{
	return container_of(ds, struct qca_ppe_priv, ds);
}

u64 ppe_mib_read(struct qca_ppe_priv *priv, int port, unsigned int off);

struct tc_tbf_qopt_offload;
struct tc_ets_qopt_offload;
struct tc_prio_qopt_offload;
struct tc_query_caps_base;
struct tc_mqprio_qopt_offload;
struct flow_cls_offload;

/* The PPE has one buffer memory, so one devlink shared buffer describes it. */
#define PPE_DEVLINK_SB		0

void ppe_scheduler_init(struct qca_ppe_priv *priv);
int ppe_scheduler_ready(struct qca_ppe_priv *priv);
void ppe_scheduler_unready(struct qca_ppe_priv *priv);
void ppe_scheduler_exit(struct qca_ppe_priv *priv);
void ppe_port_queues_enable(struct qca_ppe_priv *priv, int port, bool en);
bool ppe_port_shaped(struct qca_ppe_priv *priv, int port);
void ppe_pause_update(struct qca_ppe_priv *priv);
u32 ppe_port_queue_drops(struct qca_ppe_priv *priv, int port);
struct seq_file;
int ppe_aqm_show(struct seq_file *s, void *unused);
int ppe_port_qstats(struct qca_ppe_priv *priv, int port, u8 **names,
		    struct qca_ppe_mib_stats *st);
int qca_ppe_setup_tc(struct dsa_switch *ds, int port, enum tc_setup_type type,
		     void *type_data);
int qca_ppe_devlink_sb_setup(struct dsa_switch *ds);
int qca_ppe_devlink_sb_pool_get(struct dsa_switch *ds, unsigned int sb_index,
				u16 pool_index,
				struct devlink_sb_pool_info *pool_info);
int qca_ppe_devlink_sb_pool_set(struct dsa_switch *ds, unsigned int sb_index,
				u16 pool_index, u32 size,
				enum devlink_sb_threshold_type threshold_type,
				struct netlink_ext_ack *extack);
int qca_ppe_devlink_sb_port_pool_get(struct dsa_switch *ds, int port,
				     unsigned int sb_index, u16 pool_index,
				     u32 *p_threshold);
int qca_ppe_devlink_sb_port_pool_set(struct dsa_switch *ds, int port,
				     unsigned int sb_index, u16 pool_index,
				     u32 threshold,
				     struct netlink_ext_ack *extack);
int qca_ppe_devlink_sb_tc_pool_bind_get(struct dsa_switch *ds, int port,
					unsigned int sb_index, u16 tc_index,
					enum devlink_sb_pool_type pool_type,
					u16 *p_pool_index, u32 *p_threshold);
int qca_ppe_devlink_sb_tc_pool_bind_set(struct dsa_switch *ds, int port,
					unsigned int sb_index, u16 tc_index,
					enum devlink_sb_pool_type pool_type,
					u16 pool_index, u32 threshold,
					struct netlink_ext_ack *extack);
int qca_ppe_devlink_sb_occ_snapshot(struct dsa_switch *ds,
				    unsigned int sb_index);
int qca_ppe_devlink_sb_occ_max_clear(struct dsa_switch *ds,
				     unsigned int sb_index);
int qca_ppe_devlink_sb_occ_port_pool_get(struct dsa_switch *ds, int port,
					 unsigned int sb_index, u16 pool_index,
					 u32 *p_cur, u32 *p_max);
int qca_ppe_devlink_sb_occ_tc_port_bind_get(struct dsa_switch *ds, int port,
					    unsigned int sb_index, u16 tc_index,
					    enum devlink_sb_pool_type pool_type,
					    u32 *p_cur, u32 *p_max);
int qca_ppe_port_get_dscp_prio(struct dsa_switch *ds, int port, u8 dscp);
int qca_ppe_port_add_dscp_prio(struct dsa_switch *ds, int port, u8 dscp,
			       u8 prio);
int qca_ppe_port_del_dscp_prio(struct dsa_switch *ds, int port, u8 dscp,
			       u8 prio);
int qca_ppe_port_get_apptrust(struct dsa_switch *ds, int port, u8 *sel,
			      int *nsel);
int qca_ppe_port_set_apptrust(struct dsa_switch *ds, int port, const u8 *sel,
			      int nsel);
int qca_ppe_setup_tc_tbf(struct qca_ppe_priv *priv, int port,
			 struct tc_tbf_qopt_offload *qopt);
int qca_ppe_setup_tc_ets(struct qca_ppe_priv *priv, int port,
			 struct tc_ets_qopt_offload *qopt);
int qca_ppe_setup_tc_prio(struct qca_ppe_priv *priv, int port,
			  struct tc_prio_qopt_offload *qopt);
int qca_ppe_tc_query_caps(struct tc_query_caps_base *base);
int qca_ppe_setup_tc_mqprio(struct qca_ppe_priv *priv, int port,
			    struct tc_mqprio_qopt_offload *qopt);
int qca_ppe_port_mirror_add(struct dsa_switch *ds, int port,
			    struct dsa_mall_mirror_tc_entry *mirror,
			    bool ingress, struct netlink_ext_ack *extack);
void qca_ppe_port_mirror_del(struct dsa_switch *ds, int port,
			     struct dsa_mall_mirror_tc_entry *mirror);
int qca_ppe_port_policer_add(struct dsa_switch *ds, int port,
			     const struct flow_action_police *policer,
			     struct netlink_ext_ack *extack);
void qca_ppe_port_policer_del(struct dsa_switch *ds, int port);
int ppe_token_bucket(unsigned long clk, u32 slot, u64 rate_bps, u32 burst,
		     u32 cir_max, u32 cbs_max, u32 *cir, u32 *cbs);
int ppe_police_rate(const struct flow_action_police *p, u64 *rate_bps,
		    u32 *burst);

int ppe_vsi_alloc(struct qca_ppe_priv *priv);
void ppe_vsi_free(struct qca_ppe_priv *priv, u32 vsi);
void ppe_vsi_member_set(struct qca_ppe_priv *priv, u32 vsi, u32 portmask);

int ppe_xlt_idx_alloc(struct qca_ppe_priv *priv);
void ppe_xlt_idx_free(struct qca_ppe_priv *priv, int *idx);
struct qca_ppe_vlan_entry *ppe_vlan_find(struct qca_ppe_priv *priv,
					 struct net_device *br_dev, u16 vid);

int qca_ppe_vlan_setup(struct dsa_switch *ds);
int qca_ppe_port_vlan_filtering(struct dsa_switch *ds, int port,
				bool vlan_filtering,
				struct netlink_ext_ack *extack);
int qca_ppe_port_vlan_add(struct dsa_switch *ds, int port,
			  const struct switchdev_obj_port_vlan *vlan,
			  struct netlink_ext_ack *extack);
int qca_ppe_port_vlan_del(struct dsa_switch *ds, int port,
			  const struct switchdev_obj_port_vlan *vlan);

void ppe_flow_init(struct qca_ppe_priv *priv);
int ppe_flow_op(struct qca_ppe_priv *priv, u32 op_type,
		const u32 *entry, int nentry, const u32 *host, int nhost,
		u32 *index, u32 *host_index);
int ppe_host_del(struct qca_ppe_priv *priv, u32 index);
int ppe_flow_entry_read(struct qca_ppe_priv *priv, u32 index, u32 *words,
			int nwords);
void ppe_flow_counter_read(struct qca_ppe_priv *priv, u32 index, u64 *packets,
			   u64 *bytes);
void ppe_flow_counter_clear(struct qca_ppe_priv *priv, u32 index);
int ppe_flow_entry_delete(struct qca_ppe_priv *priv, u32 index);
void ppe_flow_debugfs_init(struct qca_ppe_priv *priv);

unsigned long ppe_clk_rate(struct qca_ppe_priv *priv);
void ppe_debugfs_init(struct qca_ppe_priv *priv);
void ppe_debugfs_exit(struct qca_ppe_priv *priv);

/* The small-packet rule's length and priority, which the hardware rule and the
 * stamp of a frame handed to Wi-Fi share.
 */
extern ushort ppe_small_pkt_len;
extern ushort ppe_small_pkt_prio;

void ppe_acl_init(struct qca_ppe_priv *priv);
void ppe_acl_exit(struct qca_ppe_priv *priv);
int qca_ppe_cls_flower_add(struct dsa_switch *ds, int port,
			   struct flow_cls_offload *cls, bool ingress);
int qca_ppe_cls_flower_del(struct dsa_switch *ds, int port,
			   struct flow_cls_offload *cls, bool ingress);
int qca_ppe_cls_flower_stats(struct dsa_switch *ds, int port,
			     struct flow_cls_offload *cls, bool ingress);
int qca_ppe_set_rxnfc(struct dsa_switch *ds, int port,
		      struct ethtool_rxnfc *nfc);
int qca_ppe_get_rxnfc(struct dsa_switch *ds, int port,
		      struct ethtool_rxnfc *nfc, u32 *rule_locs);
int ppe_mirror_analyzer_get(struct qca_ppe_priv *priv, int to_port);
void ppe_mirror_analyzer_put(struct qca_ppe_priv *priv);
struct flow_block_offload;

int ppe_setup_ft_block(struct qca_ppe_priv *priv,
		       struct flow_block_offload *f);
int ppe_flow_offload_init(struct qca_ppe_priv *priv);
void ppe_flow_offload_stop(struct qca_ppe_priv *priv);
bool ppe_flow_xmit(struct dsa_switch *ds, struct sk_buff *skb, u32 flow);
void ppe_shaper_tx_wake(struct dsa_switch *ds, unsigned int queue);
struct qca_edma_gso;
bool ppe_flow_gso(struct dsa_switch *ds, const struct sk_buff *skb, u32 flow,
		  struct qca_edma_gso *gso);
void ppe_flow_shaper_get(struct qca_ppe_priv *priv, bool upload, char *name);
void ppe_flow_ct_dscp_set(struct qca_ppe_priv *priv, bool on);
void ppe_flow_uplink_get(struct qca_ppe_priv *priv, char *name);
int ppe_flow_uplink_set(struct qca_ppe_priv *priv, const char *name);
struct tc_root_qopt_offload;
int ppe_flow_root_qdisc(struct qca_ppe_priv *priv, int port,
			const struct tc_root_qopt_offload *opt);
void ppe_flow_root_gone(struct qca_ppe_priv *priv, int port);
int ppe_flow_shaper_set(struct qca_ppe_priv *priv, bool upload,
			const char *name);

/* Values of ul_port that name no port of this switch. */
#define PPE_UL_UNKNOWN		(-1)
#define PPE_UL_NONE		(-2)

/* An ifindex takes all of an int, so the flags go above it. */
#define PPE_XDEV_IFINDEX	GENMASK_ULL(31, 0)
/* The PPE built the frame's link headers, PPPoE and VLAN included. */
#define PPE_XDEV_PUSH		BIT_ULL(32)
#define PPE_XDEV_DL		BIT_ULL(33)
#define PPE_XDEV_UL		BIT_ULL(34)
/* An upload from a virtual port that the upload shaper's qdisc holds before
 * the PPE: the nexthop is the uplink's port, with the headers pushed.
 */
#define PPE_XDEV_VPQ		BIT_ULL(35)

/* What ppe_flow_vp_shape() did with a frame. */
enum ppe_vp_shape {
	PPE_VP_SHAPE_QUEUED,	/* in the shaper's qdisc, the frame is gone */
	PPE_VP_SHAPE_HOST,	/* untouched, for the host's path */
	PPE_VP_SHAPE_PPE,	/* untouched, no shaper: straight to the PPE */
};

enum ppe_vp_shape ppe_flow_vp_shape(struct qca_ppe_priv *priv,
				    const struct ppe_vp_flow *f,
				    struct sk_buff *skb,
				    struct metadata_dst *md);
void ppe_flow_purge_vsi(struct qca_ppe_priv *priv, u32 vsi);
void ppe_flow_port_l3_if_sync(struct qca_ppe_priv *priv, int port);
void ppe_flow_port_untagged_sync(struct qca_ppe_priv *priv, int port);
void ppe_flow_port_l3_if_init(struct qca_ppe_priv *priv, int port);
void ppe_flow_port_l3_if_mtu(struct qca_ppe_priv *priv, int port, int mtu);
void ppe_flow_drop_vp(struct qca_ppe_priv *priv, int vp,
		      const struct net_device *br);
void ppe_flow_offload_exit(struct qca_ppe_priv *priv);

struct qca_ppe_bridge_vsi *bridge_vsi_find(struct qca_ppe_priv *priv,
					   struct net_device *br_dev);
void ppe_port_vsi_set(struct qca_ppe_priv *priv, int port, u32 vsi);
void ppe_port_l3_if_set(struct qca_ppe_priv *priv, int port, bool valid);
void ppe_port_mru_mtu_set(struct qca_ppe_priv *priv, int port, u32 frame_size);

int ppe_vp_init(struct qca_ppe_priv *priv);
void ppe_vp_stop(struct qca_ppe_priv *priv);
void ppe_vp_exit(struct qca_ppe_priv *priv);
void ppe_vp_bridge_up(struct qca_ppe_priv *priv, struct net_device *br_dev);
void ppe_vp_bridge_down(struct qca_ppe_priv *priv, struct net_device *br_dev);
void ppe_vp_debugfs_init(struct qca_ppe_priv *priv);
int ppe_vp_ingress(struct qca_ppe_priv *priv, int ifindex, int *port, u8 *id);
void ppe_vp_flow_add(struct qca_ppe_priv *priv, struct ppe_vp_flow *f);
void ppe_vp_flow_del(struct qca_ppe_priv *priv, struct ppe_vp_flow *f);
bool ppe_vp_rx(struct dsa_switch *ds, struct sk_buff *skb, u32 port);
int ppe_vp_shaper_port(struct qca_ppe_priv *priv, const struct sk_buff *skb);

#endif
