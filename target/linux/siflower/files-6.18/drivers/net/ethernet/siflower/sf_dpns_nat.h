/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Siflower SF21 DPNS NAT engine registers and table layouts.
 */
#ifndef __SF_DPNS_NAT_H__
#define __SF_DPNS_NAT_H__

#include <linux/bits.h>
#include <linux/sizes.h>

/* NAT pipeline stage */
#define NPU_NAT_PKT_TYPE_IGNORE		0x000004

#define  NAT_IGNORE_MCAST_SNAT		BIT(1)
#define  NAT_IGNORE_MCAST_DNAT		BIT(2)
#define NPU_NAT_IPV6_MASK_LEN67_HOST_MODE 0x0000bc
#define  NAT_V6LF_MODE_SET		BIT(29)
#define  NAT_V4LF_MODE_SET		BIT(28)
#define  NAT_TCP_HNAT_MODE		GENMASK(26, 24)
#define  NAT_UDP_HNAT_MODE		GENMASK(21, 19)

/*
 * WAN table: the ingress port and VLAN of the WAN side. Packets from there are
 * looked up in the DNAT tables, all others in the SNAT tables. 18-bit entries
 * packed back to back; entries 0-7 for IPv4.
 */
#define SE_WAN_TB(x)			(0x1800c0 + 4 * (x))
#define  WAN_ENTRY_BITS			18
#define  WAN_ENTRY_PORT			GENMASK(4, 0)
#define  WAN_ENTRY_VID			GENMASK(16, 5)
#define  WAN_ENTRY_VALID		BIT(17)
#define DPNS_NAT_WAN4_NUM		8

/* NAT search engine */
#define SE_NAT_CONFIG0			0x188004
#define  SE_NAT_DNAT_SUB_TB_VALID	GENMASK(31, 24)
#define  SE_NAT_SNAT_SUB_TB_VALID	GENMASK(23, 16)
#define  SE_NAT_ELKP_V6_ACS_TIMES	GENMASK(14, 13)
#define  SE_NAT_ELKP_V4_ACS_TIMES	GENMASK(12, 11)
#define  SE_NAT_ELKP_TABLE_SIZE		GENMASK(10, 9)
#define  SE_NAT_VISIT_CLR_AFTER_RD	BIT(8)
#define  SE_NAT_DIS_DDR_LKP		BIT(6)
#define  SE_NAT_UDP_HNAT_MODE		GENMASK(2, 0)
#define SE_NAT_CONFIG1			0x188008
#define  SE_NAT_V6LF_EN			BIT(31)
#define  SE_NAT_V4LF_EN			BIT(30)
#define  SE_NAT_V4LF_MODE		GENMASK(29, 27)
#define  SE_NAT_TCP_HNAT_MODE		GENMASK(26, 24)
#define  SE_NAT_HASH_POLY_SEL_ALL	GENMASK(23, 0)
#define  SE_NAT_HASH_POLY_SEL(i, p)	((p) << (3 * (i)))
#define SE_NAT_DNAT_BASE		0x188010
#define SE_NAT_SNAT_BASE		0x188014
#define SE_NAT_CONFIG5			0x188018
#define  SE_NAT_SPL_CMPT_LEN		GENMASK(26, 21)
#define  SE_NAT_V6LF_MODE		GENMASK(14, 12)
#define  SE_NAT_MIB_MODE		GENMASK(11, 8)
#define  SE_NAT_SPL_CNT_MODE		GENMASK(4, 3)
#define  SE_NAT_SPL_SOURCE		GENMASK(1, 0)
#define   SE_NAT_SPL_SHARED		3
#define SE_NAT_CONFIG6			0x18801c
#define SE_NAT_CLR			0x188024
#define  SE_NAT_CLR_ALL			GENMASK(10, 0)

#define SE_NAT_TB_OP			0x18803c
#define  SE_NAT_TB_OP_BUSY		BIT(31)
#define  SE_NAT_TB_OP_WR		BIT(24)
#define  SE_NAT_TB_OP_REQ_ID		GENMASK(19, 16)
#define  SE_NAT_TB_OP_REQ_ADDR		GENMASK(12, 0)
#define SE_NAT_TB_WRDATA(x)		(0x188040 + 4 * (x))
#define SE_NAT_TB_RDDATA(x)		(0x188080 + 4 * (x))

/* "visited" bits, one per NAT id, cleared when read */
#define SE_NAT_VISIT(x)			(0x189000 + 4 * (x))

enum dpns_nat_table_id {
	DPNS_NAT_DNAT_HASH0	= 0,
	DPNS_NAT_DNAT_HASH1	= 1,
	DPNS_NAT_SNAT_HASH0	= 2,
	DPNS_NAT_SNAT_HASH1	= 3,
	DPNS_NAT_NAPT0		= 4,
	DPNS_NAT_NAPT1		= 5,
	DPNS_NAT_RT_IP0		= 8,
	DPNS_NAT_RT_IP1		= 9,
};

/* NAPT translation modes of SE_NAT_CONFIG0/1 */
#define DPNS_HNAT_SYMMETRIC		1

/*
 * The internal NAPT table has 4096 rows of two entries. A hash table entry
 * holds a row number, 0 meaning "empty", so row 0 is never used.
 */
#define DPNS_NAPT_ROWS			4096
#define DPNS_NAPT_ENTRIES		(2 * DPNS_NAPT_ROWS)
#define DPNS_NAT_IDS			32768
#define DPNS_NAT_VISIT_REGS		(DPNS_NAT_IDS / 32)

/*
 * router (public) addresses: IPv4 in RAM 0 and 1 (indexes 0-7, one RAM per
 * entry of a row), IPv6 in RAM 1 (indexes 8-15)
 */
#define DPNS_NAT_RT_IP4_NUM		8
#define DPNS_NAT_RT_IP6_BASE		8
#define DPNS_NAT_RT_IP6_NUM		8

/*
 * Each direction has 8 hash sub-tables: 3 in the 8K entry "hash0" table and
 * 5 in the 4K entry "hash1" table. Sub-table i uses CRC-16 polynomial i.
 */
#define DPNS_NAT_SUB_TABLES		8
#define DPNS_NAT_HASH0_SIZE		0x2000

/* LF (routing without NAT) lookup key: the full 5-tuple */
#define DPNS_LF_MODE_FULL		7

/* NAPT entry, IPv6: a whole row (table NAPT01), 14 words */
#define DPNS_NAT_NAPT01			6
#define NAPT6_WORDS			14
#define NAPT6_PUBLIC_IP_OFS		0	/* 128 bits, least significant first */
#define NAPT6_PUBLIC_PORT_OFS		128
#define NAPT6_PRIVATE_IP_OFS		144
#define NAPT6_PRIVATE_PORT_OFS		272
#define NAPT6_RT_IP_INDEX_OFS		288
#define NAPT6_RT_PORT_OFS		292
#define NAPT6_L4_UDP_OFS		308
#define NAPT6_VALID_OFS			309
#define NAPT6_SRTMAC_OFS		310
#define NAPT6_DRTMAC_OFS		316
#define NAPT6_PRIMAC_OFS		322
#define NAPT6_PUBMAC_OFS		333
#define NAPT6_STAT_EN_OFS		348
#define NAPT6_STAT_INDEX_OFS		349
#define NAPT6_SOPORT_OFS		367
#define NAPT6_DOPORT_OFS		372
#define NAPT6_V6_OFS			377

/* NAPT entry, IPv4 (6 words): bit offset and width of each field */
#define NAPT4_WORDS			6
#define NAPT4_PUBLIC_IP_OFS		0
#define NAPT4_PUBLIC_IP_LEN		32
#define NAPT4_PUBLIC_PORT_OFS		32
#define NAPT4_PUBLIC_PORT_LEN		16
#define NAPT4_PRIVATE_IP_OFS		48
#define NAPT4_PRIVATE_IP_LEN		32
#define NAPT4_PRIVATE_PORT_OFS		80
#define NAPT4_PRIVATE_PORT_LEN		16
#define NAPT4_RT_IP_INDEX_OFS		96
#define NAPT4_RT_IP_INDEX_LEN		4
#define NAPT4_RT_PORT_OFS		100
#define NAPT4_RT_PORT_LEN		16
#define NAPT4_L4_UDP_OFS		116
#define NAPT4_L4_UDP_LEN		1
#define NAPT4_VALID_OFS			117
#define NAPT4_VALID_LEN			1
#define NAPT4_SRTMAC_OFS		118
#define NAPT4_SRTMAC_LEN		6
#define NAPT4_DRTMAC_OFS		124
#define NAPT4_DRTMAC_LEN		6
#define NAPT4_PRIMAC_OFS		130
#define NAPT4_PRIMAC_LEN		11
#define NAPT4_PUBMAC_OFS		141
#define NAPT4_PUBMAC_LEN		11
#define NAPT4_STAT_EN_OFS		156
#define NAPT4_STAT_EN_LEN		1
#define NAPT4_STAT_INDEX_OFS		157
#define NAPT4_STAT_INDEX_LEN		9
#define NAPT4_SOPORT_OFS		175
#define NAPT4_SOPORT_LEN		5
#define NAPT4_DOPORT_OFS		180
#define NAPT4_DOPORT_LEN		5

/*
 * External NAPT tables in DDR, one per direction: 2 MiB of 64-byte rows, each
 * with two 32-byte IPv4 entries. Row i of the single sub-table is CRC-16
 * (polynomial 1) of the 5-tuple, modulo the number of rows. External entries
 * use NAT ids from DPNS_NAPT_ENTRIES up.
 */
#define DPNS_ELKP_SIZE_2M		2
#define DPNS_ELKP_BYTES			SZ_2M
#define DPNS_ELKP_ROWS			(DPNS_ELKP_BYTES / 64)
#define DPNS_ELKP_POLY			1

/* external NAPT entry, IPv4 (8 words) */
#define ENAPT4_WORDS			8
#define ENAPT4_PUBLIC_IP_OFS		0
#define ENAPT4_PUBLIC_IP_LEN		32
#define ENAPT4_PUBLIC_PORT_OFS		32
#define ENAPT4_PUBLIC_PORT_LEN		16
#define ENAPT4_PRIVATE_IP_OFS		48
#define ENAPT4_PRIVATE_IP_LEN		32
#define ENAPT4_PRIVATE_PORT_OFS		80
#define ENAPT4_PRIVATE_PORT_LEN		16
#define ENAPT4_RT_IP_OFS		96
#define ENAPT4_RT_IP_LEN		32
#define ENAPT4_RT_PORT_OFS		128
#define ENAPT4_RT_PORT_LEN		16
#define ENAPT4_L4_UDP_OFS		144
#define ENAPT4_L4_UDP_LEN		1
#define ENAPT4_VALID_OFS		145
#define ENAPT4_VALID_LEN		1
#define ENAPT4_RTMAC_OFS		146
#define ENAPT4_RTMAC_LEN		6
#define ENAPT4_PRIMAC_OFS		152
#define ENAPT4_PRIMAC_LEN		11
#define ENAPT4_PUBMAC_OFS		163
#define ENAPT4_PUBMAC_LEN		11
#define ENAPT4_STAT_EN_OFS		178
#define ENAPT4_STAT_EN_LEN		1
#define ENAPT4_STAT_INDEX_OFS		179
#define ENAPT4_STAT_INDEX_LEN		9
#define ENAPT4_NAT_ID_OFS		197
#define ENAPT4_NAT_ID_LEN		16
#define ENAPT4_OPORT_OFS		213
#define ENAPT4_OPORT_LEN		5
#define ENAPT4_DUMMY_OFS		251	/* set to all ones, as the vendor driver does */
#define ENAPT4_DUMMY_LEN		5
/* the word holding the valid bit, written last */
#define ENAPT4_VALID_WORD		(ENAPT4_VALID_OFS / 32)

/* per-flow counter pairs in the NPU MIB RAM, cleared when read */
#define DPNS_NAT_MIB_PAIRS		512
#define NPU_MIB_FLOW(x)			(0x381000 + 4 * (x))

#endif /* __SF_DPNS_NAT_H__ */
