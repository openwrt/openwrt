/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Siflower SF21 DPNS L2 MAC table, L3 interface table and VLAN tables.
 */
#ifndef __SF_DPNS_L2_H__
#define __SF_DPNS_L2_H__

#include <linux/bits.h>
#include <linux/hashtable.h>
#include <linux/if_ether.h>
#include <linux/mutex.h>
#include <linux/types.h>

struct dpns_priv;

/* ports in the VLAN tables: the Ethernet ports */
#define DPNS_VLAN_PORTS			6

/* MAC table entry (5 words): bit offset and width of each field */
#define DPNS_MAC_WORDS			5
#define MAC_AGE_EN_OFS			21
#define MAC_AGE_EN_LEN			1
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

/* hit bits of entries with ageing on, one per entry; written 0 to clear */
#define SE_MAC_AGE(n)			(0x198000 + 4 * (n))

/*
 * L3 interface entry: source MAC and VLAN of routed packets (2 of 4 words).
 * On a WAN interface the encapsulation bits select the header the NPU adds
 * (PPPoE: the entry of the same number in the modify header table); other
 * interfaces have both set.
 */
#define DPNS_INTF_WORDS			4
#define DPNS_INTF_ENTRIES		64
#define INTF_OVID_OFS			0
#define INTF_OVID_LEN			12
#define INTF_SMAC_OFS			12
#define INTF_SMAC_LEN			48
#define INTF_TUNNEL_OFS			60
#define INTF_TUNNEL_LEN			1
#define INTF_PPPOE_OFS			61
#define INTF_PPPOE_LEN			1
#define INTF_WAN_OFS			62
#define INTF_WAN_LEN			1
#define INTF_VALID_OFS			63
#define INTF_VALID_LEN			1

/* modify header entry of a PPPoE interface: the PPPoE and PPP headers */
#define DPNS_MODHDR_WORDS		2
#define MODHDR_PPP_PROTO_OFS		0
#define MODHDR_PPP_PROTO_LEN		16
#define MODHDR_PPPOE_SID_OFS		32
#define MODHDR_PPPOE_SID_LEN		16
#define MODHDR_PPPOE_VERTYPE_OFS	56
#define MODHDR_PPPOE_VERTYPE_LEN	8
#define DPNS_PPPOE_VERTYPE		0x11

/*
 * Ingress VLAN lookup entry (3 words): member ports of a VLAN. Packets of
 * VLANs without an entry, or from ports outside it, go to the host.
 */
#define DPNS_IVLKP_WORDS		3
#define IVLKP_VALID_OFS			0
#define IVLKP_VALID_LEN			1
#define IVLKP_PFM_OFS			2	/* port filtering mode */
#define IVLKP_PFM_LEN			2
#define IVLKP_IPMC6_OFS			4
#define IVLKP_IPMC6_LEN			1
#define IVLKP_IPMC4_OFS			5
#define IVLKP_IPMC4_LEN			1
#define IVLKP_MISS_TO_CPU_OFS		6	/* unknown destination */
#define IVLKP_MISS_TO_CPU_LEN		1
#define IVLKP_STP_OFS			10	/* 2 bits per port 0-9, 3 = forward */
#define IVLKP_STP_LEN			20
#define IVLKP_PORTS_OFS			30
#define IVLKP_PORTS_LEN			27
#define IVLKP_VID_OFS			57
#define IVLKP_VID_LEN			12

/* egress VLAN lookup entry (3 words): member and untagged ports */
#define DPNS_EVLKP_WORDS		3
#define EVLKP_VALID_OFS			0
#define EVLKP_VALID_LEN			1
#define EVLKP_STP_OFS			4
#define EVLKP_STP_LEN			20
#define EVLKP_UNTAGGED_OFS		24
#define EVLKP_UNTAGGED_LEN		27
#define EVLKP_PORTS_OFS			51
#define EVLKP_PORTS_LEN			27
#define EVLKP_VID_OFS			78
#define EVLKP_VID_LEN			12

/* VLAN entries 1-63 of both lookup tables; egress entry 0 is VID 0 */
#define DPNS_VLAN_ENTRIES		64

struct dpns_mac {
	struct hlist_node node;
	u8 addr[ETH_ALEN];
	u16 vid;
	u32 ports;
	bool host;
	/* a bridge FDB entry: its port comes from the bridge, ageing on */
	bool fdb;
	/* users besides the FDB */
	unsigned int refs;
	u16 index;
	/* slot in the L2 hash tables, see dpns_l2_hash_slot() */
	u16 slot;
};

/* PPPoE session of an interface: none */
#define DPNS_NO_PPPOE			-1

struct dpns_intf {
	u8 smac[ETH_ALEN];
	u16 vid;
	int pppoe_sid;
	u16 ppp_proto;
	unsigned int refs;
};

struct dpns_vlan {
	u16 vid;
	/* users per port; the entry is valid while any port has one */
	unsigned int refs[DPNS_VLAN_PORTS];
	/* ports that send the VLAN untagged (bridge VLANs) */
	u32 untagged;
};

struct dpns_l2 {
	/* protects the tables and the software state below */
	struct mutex lock;
	DECLARE_HASHTABLE(macs, 8);
	struct dpns_mac *mac[DPNS_MAC_ENTRIES];
	unsigned long slot_used[BITS_TO_LONGS(3072)];
	struct dpns_intf intf[DPNS_INTF_ENTRIES];
	struct dpns_vlan vlan[DPNS_VLAN_ENTRIES];
	/* VLAN entries per port: tagged ports get the tag of the interface */
	unsigned int port_vlans[DPNS_VLAN_PORTS];
	/* the one QinQ pair of a port: outer tag @svid added in front of @cvid */
	struct {
		u16 svid;
		u16 cvid;
		unsigned int refs;
	} qinq[DPNS_VLAN_PORTS];
};

int dpns_l2_init(struct dpns_priv *priv);
void dpns_l2_exit(struct dpns_priv *priv);
int dpns_mac_get(struct dpns_priv *priv, const u8 *addr, u16 vid, u32 ports,
		 bool host);
void dpns_mac_put(struct dpns_priv *priv, int index);
int dpns_mac_fdb_set(struct dpns_priv *priv, const u8 *addr, unsigned int port);
void dpns_mac_fdb_clear(struct dpns_priv *priv, int index);
bool dpns_mac_hit(struct dpns_priv *priv, int index);
int dpns_mac_mdb_set(struct dpns_priv *priv, const u8 *addr, u16 vid,
		     u32 ports);
int dpns_intf_get(struct dpns_priv *priv, const u8 *smac, u16 vid,
		  int pppoe_sid, u16 ppp_proto);
void dpns_intf_put(struct dpns_priv *priv, int index);
int dpns_vlan_get(struct dpns_priv *priv, u16 vid, unsigned int port);
void dpns_vlan_put(struct dpns_priv *priv, u16 vid, unsigned int port);
int dpns_vlan_untagged(struct dpns_priv *priv, u16 vid, unsigned int port,
		       bool untagged);
int dpns_qinq_get(struct dpns_priv *priv, unsigned int port, u16 svid,
		  u16 cvid);
void dpns_qinq_put(struct dpns_priv *priv, unsigned int port);
u16 dpns_crc16(const void *buf, size_t len, unsigned int poly);

#endif /* __SF_DPNS_L2_H__ */
