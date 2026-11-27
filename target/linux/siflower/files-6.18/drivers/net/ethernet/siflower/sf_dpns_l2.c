// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS L2 MAC table and L3 interface table.
 *
 * The NPU looks up the destination MAC address of every packet in one MAC
 * table of 2048 entries. An entry gives the egress ports and whether the
 * packet goes on to the L3 (NAT) stage: the router's own addresses point to
 * the host port with L3 enabled. Routed (NAT) entries refer to the entry of
 * the next hop by its number, the hardware takes the destination address
 * from there.
 *
 * Entries are found through ten hash sub-tables of decreasing size, spread
 * over two hash tables. A sub-table slot holds an entry number (0 = empty);
 * sub-table i is indexed by CRC-16 (polynomial i % 2) of the MAC address.
 *
 * The L3 interface table holds the source MAC address and VLAN of routed
 * packets.
 *
 * Entries are shared and reference counted; the driver is the only writer.
 */
#include <linux/bitops.h>
#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/slab.h>

#include "dpns.h"
#include "sf_dpns_l2.h"
#include "sf_dpns_table.h"

#define DPNS_L2_SUB_TABLES	10
/* the first three sub-tables are in hash table 0, the others in hash table 1 */
#define DPNS_L2_HASH1_FIRST	3

static const u8 dpns_l2_hash_bits[DPNS_L2_SUB_TABLES] = {
	10, 9, 9, 8, 8, 7, 7, 7, 6, 6
};

static const u16 dpns_crc16_poly[] = {
	0x1021, 0x8005, 0xa097, 0x8bb7, 0xc867, 0x3d65, 0x0589, 0x509d,
};

/* CRC-16, MSB first, initial value 0, with one of the polynomials above */
u16 dpns_crc16(const void *buf, size_t len, unsigned int poly)
{
	const u8 *p = buf;
	u16 crc = 0;
	int i;

	while (len--) {
		crc ^= *p++ << 8;
		for (i = 0; i < 8; i++)
			crc = crc & 0x8000 ? crc << 1 ^ dpns_crc16_poly[poly] :
					     crc << 1;
	}

	return crc;
}

/*
 * Software slot numbers: 0-2047 are hash table 0, 2048-3071 hash table 1.
 * Returns the slot of @addr in sub-table @sub.
 */
static unsigned int dpns_l2_hash_slot(const u8 *addr, unsigned int sub)
{
	unsigned int i, base = sub < DPNS_L2_HASH1_FIRST ? 0 : 2048;
	u16 crc = dpns_crc16(addr, ETH_ALEN, sub % 2);

	for (i = sub < DPNS_L2_HASH1_FIRST ? 0 : DPNS_L2_HASH1_FIRST; i < sub; i++)
		base += BIT(dpns_l2_hash_bits[i]);

	return base + (crc & (BIT(dpns_l2_hash_bits[sub]) - 1));
}

static int dpns_l2_slot_write(struct dpns_priv *priv, unsigned int slot,
			      u32 index)
{
	if (slot < 2048)
		return dpns_table_write(priv, DPNS_TABLE_L2_HASH0, slot, &index, 1);

	return dpns_table_write(priv, DPNS_TABLE_L2_HASH1, slot - 2048, &index, 1);
}

/* write entry @index from @mac, or clear it with @mac NULL */
static int dpns_mac_write(struct dpns_priv *priv, const struct dpns_mac *mac,
			  unsigned int index)
{
	u32 data[DPNS_MAC_WORDS] = {};

	if (mac) {
		DPNS_SET(data, MAC_DA_CML, DPNS_CML_FORWARD);
		DPNS_SET(data, MAC_SA_CML, DPNS_CML_FORWARD);
		DPNS_SET(data, MAC_L3_EN, mac->host);
		DPNS_SET(data, MAC_PORTS, mac->ports);
		DPNS_SET(data, MAC_ADDR, ether_addr_to_u64(mac->addr));
		DPNS_SET(data, MAC_VALID, 1);
	}

	return dpns_table_write(priv, DPNS_TABLE_L2_MAC, index, data,
				DPNS_MAC_WORDS);
}

static struct dpns_mac *dpns_mac_find(struct dpns_l2 *l2, const u8 *addr)
{
	u64 key = ether_addr_to_u64(addr);
	struct dpns_mac *mac;

	hash_for_each_possible(l2->macs, mac, node, key)
		if (ether_addr_equal(mac->addr, addr))
			return mac;

	return NULL;
}

/*
 * Get the MAC table entry of @addr, reached through @ports, creating it if
 * needed. @host marks the router's own addresses: such packets go to the
 * host port and through the L3 stage. Returns the entry number.
 */
int dpns_mac_get(struct dpns_priv *priv, const u8 *addr, u32 ports, bool host)
{
	struct dpns_l2 *l2 = priv->l2;
	struct dpns_mac *mac;
	unsigned int i, slot;
	int index, ret;

	if (!is_valid_ether_addr(addr))
		return -EINVAL;

	mutex_lock(&l2->lock);
	mac = dpns_mac_find(l2, addr);
	if (mac) {
		/* one entry per address: refuse a second, different use */
		if (mac->ports != ports || mac->host != host) {
			ret = -EBUSY;
			goto out;
		}
		mac->refs++;
		ret = mac->index;
		goto out;
	}

	for (index = 1; index < DPNS_MAC_ENTRIES; index++)
		if (!l2->mac[index])
			break;
	for (i = 0; i < DPNS_L2_SUB_TABLES; i++) {
		slot = dpns_l2_hash_slot(addr, i);
		if (!test_bit(slot, l2->slot_used))
			break;
	}
	if (index == DPNS_MAC_ENTRIES || i == DPNS_L2_SUB_TABLES) {
		ret = -ENOSPC;
		goto out;
	}

	mac = kzalloc(sizeof(*mac), GFP_KERNEL);
	if (!mac) {
		ret = -ENOMEM;
		goto out;
	}
	ether_addr_copy(mac->addr, addr);
	mac->ports = ports;
	mac->host = host;
	mac->refs = 1;
	mac->index = index;
	mac->slot = slot;

	/* the entry must be complete before the lookup can find it */
	ret = dpns_mac_write(priv, mac, index);
	if (!ret)
		ret = dpns_l2_slot_write(priv, slot, index);
	if (ret) {
		kfree(mac);
		goto out;
	}
	l2->mac[index] = mac;
	set_bit(slot, l2->slot_used);
	hash_add(l2->macs, &mac->node, ether_addr_to_u64(addr));
	ret = index;
out:
	mutex_unlock(&l2->lock);
	return ret;
}

void dpns_mac_put(struct dpns_priv *priv, int index)
{
	struct dpns_l2 *l2 = priv->l2;
	struct dpns_mac *mac;

	if (index <= 0 || index >= DPNS_MAC_ENTRIES)
		return;

	mutex_lock(&l2->lock);
	mac = l2->mac[index];
	if (WARN_ON(!mac) || --mac->refs)
		goto out;

	/* unreachable first, then the entry */
	dpns_l2_slot_write(priv, mac->slot, 0);
	dpns_mac_write(priv, NULL, index);
	clear_bit(mac->slot, l2->slot_used);
	hash_del(&mac->node);
	l2->mac[index] = NULL;
	kfree(mac);
out:
	mutex_unlock(&l2->lock);
}

static int dpns_intf_write(struct dpns_priv *priv, unsigned int index,
			   const struct dpns_intf *intf)
{
	u32 data[DPNS_INTF_WORDS] = {};

	if (intf) {
		DPNS_SET(data, INTF_OVID, intf->vid);
		DPNS_SET(data, INTF_SMAC, ether_addr_to_u64(intf->smac));
		DPNS_SET(data, INTF_NO_TUNNEL, 1);
		DPNS_SET(data, INTF_NO_PPPOE, 1);
		DPNS_SET(data, INTF_VALID, 1);
	}

	return dpns_table_write(priv, DPNS_TABLE_INTF, index, data,
				DPNS_INTF_WORDS);
}

/* get the interface entry for routed packets sent from @smac on VLAN @vid */
int dpns_intf_get(struct dpns_priv *priv, const u8 *smac, u16 vid)
{
	struct dpns_l2 *l2 = priv->l2;
	struct dpns_intf *intf;
	int i, free = -1, ret;

	mutex_lock(&l2->lock);
	for (i = 0; i < DPNS_INTF_ENTRIES; i++) {
		intf = &l2->intf[i];
		if (!intf->refs) {
			if (free < 0)
				free = i;
			continue;
		}
		if (intf->vid == vid && ether_addr_equal(intf->smac, smac)) {
			intf->refs++;
			ret = i;
			goto out;
		}
	}

	ret = -ENOSPC;
	if (free < 0)
		goto out;

	intf = &l2->intf[free];
	ether_addr_copy(intf->smac, smac);
	intf->vid = vid;
	ret = dpns_intf_write(priv, free, intf);
	if (ret)
		goto out;
	intf->refs = 1;
	ret = free;
out:
	mutex_unlock(&l2->lock);
	return ret;
}

void dpns_intf_put(struct dpns_priv *priv, int index)
{
	struct dpns_l2 *l2 = priv->l2;

	if (index < 0 || index >= DPNS_INTF_ENTRIES)
		return;

	mutex_lock(&l2->lock);
	if (!WARN_ON(!l2->intf[index].refs) && !--l2->intf[index].refs)
		dpns_intf_write(priv, index, NULL);
	mutex_unlock(&l2->lock);
}

int dpns_l2_init(struct dpns_priv *priv)
{
	priv->l2 = devm_kzalloc(priv->dev, sizeof(*priv->l2), GFP_KERNEL);
	if (!priv->l2)
		return -ENOMEM;

	hash_init(priv->l2->macs);
	return devm_mutex_init(priv->dev, &priv->l2->lock);
}

/* all users are gone: free what is left (the hardware is reset anyway) */
void dpns_l2_exit(struct dpns_priv *priv)
{
	struct dpns_l2 *l2 = priv->l2;
	unsigned int i;

	for (i = 0; i < DPNS_MAC_ENTRIES; i++) {
		WARN_ON_ONCE(l2->mac[i]);
		kfree(l2->mac[i]);
		l2->mac[i] = NULL;
	}
}
