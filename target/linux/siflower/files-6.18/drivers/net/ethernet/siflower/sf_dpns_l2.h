/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Siflower SF21 DPNS L2 MAC table and L3 interface table.
 */
#ifndef __SF_DPNS_L2_H__
#define __SF_DPNS_L2_H__

#include <linux/bits.h>
#include <linux/hashtable.h>
#include <linux/if_ether.h>
#include <linux/mutex.h>
#include <linux/types.h>

struct dpns_priv;

/* MAC table entry (5 words): bit offset and width of each field */
#define DPNS_MAC_WORDS			5
#define MAC_DA_CML_OFS			22
#define MAC_DA_CML_LEN			2
#define MAC_SA_CML_OFS			24
#define MAC_SA_CML_LEN			2
#define MAC_L3_EN_OFS			26
#define MAC_L3_EN_LEN			1
#define MAC_PORTS_OFS			41
#define MAC_PORTS_LEN			27
#define MAC_ADDR_OFS			68
#define MAC_ADDR_LEN			48
#define MAC_VID_OFS			116
#define MAC_VID_LEN			12
#define MAC_VALID_OFS			129
#define MAC_VALID_LEN			1

/* what to do with a packet whose source or destination is the entry */
#define DPNS_CML_DROP			0
#define DPNS_CML_TO_CPU			1
#define DPNS_CML_FORWARD		2

/* entry 0 is not used: hash table slots hold an entry number, 0 = empty */
#define DPNS_MAC_ENTRIES		2048

/* L3 interface entry: source MAC and VLAN of routed packets (2 of 4 words) */
#define DPNS_INTF_WORDS			4
#define DPNS_INTF_ENTRIES		64
#define INTF_OVID_OFS			0
#define INTF_OVID_LEN			12
#define INTF_SMAC_OFS			12
#define INTF_SMAC_LEN			48
/* no tunnel header, no PPPoE header (set for plain Ethernet) */
#define INTF_NO_TUNNEL_OFS		60
#define INTF_NO_TUNNEL_LEN		1
#define INTF_NO_PPPOE_OFS		61
#define INTF_NO_PPPOE_LEN		1
#define INTF_WAN_OFS			62
#define INTF_WAN_LEN			1
#define INTF_VALID_OFS			63
#define INTF_VALID_LEN			1

struct dpns_mac {
	struct hlist_node node;
	u8 addr[ETH_ALEN];
	u32 ports;
	bool host;
	unsigned int refs;
	u16 index;
	/* slot in the L2 hash tables, see dpns_l2_hash_slot() */
	u16 slot;
};

struct dpns_intf {
	u8 smac[ETH_ALEN];
	u16 vid;
	unsigned int refs;
};

struct dpns_l2 {
	/* protects the tables and the software state below */
	struct mutex lock;
	DECLARE_HASHTABLE(macs, 8);
	struct dpns_mac *mac[DPNS_MAC_ENTRIES];
	unsigned long slot_used[BITS_TO_LONGS(3072)];
	struct dpns_intf intf[DPNS_INTF_ENTRIES];
};

int dpns_l2_init(struct dpns_priv *priv);
void dpns_l2_exit(struct dpns_priv *priv);
int dpns_mac_get(struct dpns_priv *priv, const u8 *addr, u32 ports, bool host);
void dpns_mac_put(struct dpns_priv *priv, int index);
int dpns_intf_get(struct dpns_priv *priv, const u8 *smac, u16 vid);
void dpns_intf_put(struct dpns_priv *priv, int index);
u16 dpns_crc16(const void *buf, size_t len, unsigned int poly);

#endif /* __SF_DPNS_L2_H__ */
