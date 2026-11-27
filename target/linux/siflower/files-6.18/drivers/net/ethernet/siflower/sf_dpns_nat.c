// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS NAT44 offload through the netfilter flowtable.
 *
 * The NPU keeps one NAPT entry per connection that serves both directions:
 * the private (LAN) address and port, the public (remote) one and the
 * router's (translated) one, plus, for each direction, the egress port, the
 * L2 entry of the next hop and the L3 interface (source MAC). Packets find
 * the entry through a hash of their 5-tuple in the SNAT (LAN to WAN) or the
 * DNAT (WAN to LAN) hash tables.
 *
 * The flowtable offloads a connection as two independent rules, one per
 * direction. A rule that rewrites the source becomes the SNAT half of an
 * entry, a rule that rewrites the destination the DNAT half; both rules
 * of a connection describe the same private/public/router triple, which is
 * the key the halves are paired by.
 *
 * Routed IPv6 (no translation, "LF" in the NPU) uses one entry per
 * direction, in the SNAT tables: an IPv6 entry takes a whole NAPT row.
 * Packets only reach the NAT stage when their source MAC is in the MAC
 * table, which holds when both directions are offloaded: the next hop of
 * one is the source of the other.
 *
 * Entries go to the internal NAPT table (8190 entries) and, once it is full,
 * to the external tables in DDR (24576 more). Up to 512 entries get a
 * hardware counter pair; the others only report activity.
 */
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/iopoll.h>
#include <linux/ip.h>
#include <linux/jiffies.h>
#include <linux/netdevice.h>
#include <linux/ppp_defs.h>
#include <linux/rhashtable.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <net/flow_offload.h>
#include <net/ipv6.h>
#include <net/pkt_cls.h>

#include "dpns.h"
#include "sf_dpns_l2.h"
#include "sf_dpns_nat.h"
#include "sf_dpns_table.h"

#define DPNS_NAT_TIMEOUT_US	1000

enum dpns_nat_dir {
	DPNS_SNAT,		/* private -> public, source rewritten */
	DPNS_DNAT,		/* public -> router, destination rewritten */
};

/*
 * the connection a NAPT entry translates, in network byte order; IPv4
 * addresses are in the last word, as in the hashed 5-tuple
 */
struct dpns_nat_key {
	struct in6_addr private_ip;
	struct in6_addr public_ip;
	struct in6_addr router_ip;
	__be16 private_port;
	__be16 public_port;
	__be16 router_port;
	u8 proto;
	u8 flags;
#define DPNS_KEY_V6		BIT(0)
#define DPNS_KEY_LF		BIT(1)	/* routed, one direction */
};

#define V4(a)			((a).s6_addr32[3])

struct dpns_nat_block;

/* one direction of an entry, i.e. one offloaded flowtable rule */
struct dpns_nat_half {
	struct rhash_head node;
	unsigned long cookie;
	struct dpns_nat_entry *entry;
	struct dpns_nat_block *block;
	struct list_head flush;
	/* resources taken; NAT44 halves are in hardware once both are ready */
	bool ready;
	bool active;		/* in hardware */
	/* hash table slot (internal) or DDR entry (external), reserved */
	u16 slot;
	s16 nexthop;		/* L2 entry of the next hop */
	s16 router_mac;		/* L2 entry of our source MAC (L3 for the reply) */
	s8 intf;
	s8 wan;			/* WAN table entry of the ingress (DNAT) */
	u8 oport;
	s8 in_port;
	/* VLANs of the ingress and egress, 0 = untagged; svid: QinQ outer */
	u16 in_vid;
	u16 in_svid;
	u16 out_vid;
	u16 out_svid;
};

struct dpns_nat_entry {
	struct rhash_head node;
	struct dpns_nat_key key;
	u16 nat_id;		/* internal: row << 1 | entry of the row */
	bool ext;		/* in the external (DDR) tables */
	s16 mib;		/* counter pair, or -1 */
	u8 rt_ip;		/* router IP RAM index */
	struct dpns_nat_half half[2];
};

/* the flowtable a rule was offloaded from */
struct dpns_nat_block {
	struct dpns_priv *priv;
	struct flow_block *block;
};

struct dpns_nat {
	/* serializes everything below and the NAT table window */
	struct mutex lock;
	struct rhashtable entries;
	struct rhashtable halves;
	/* our flowtable callbacks, for the flow block core */
	struct list_head block_cb_list;
	unsigned long id_used[BITS_TO_LONGS(DPNS_NAPT_ENTRIES)];
	/* hash table slots: 0-8191 hash0, 8192-12287 hash1, per direction */
	unsigned long slot_used[2][BITS_TO_LONGS(DPNS_NAT_HASH0_SIZE + 4096)];
	unsigned long mib_used[BITS_TO_LONGS(DPNS_NAT_MIB_PAIRS)];
	/* external tables, per direction, and the NAT ids of their entries */
	__le32 *ddr[2];
	dma_addr_t ddr_dma[2];
	unsigned long ddr_used[2][BITS_TO_LONGS(2 * DPNS_ELKP_ROWS)];
	unsigned long ext_id_used[BITS_TO_LONGS(DPNS_NAT_IDS - DPNS_NAPT_ENTRIES)];
	/* visited bits read from the clear-on-read hardware registers */
	u32 visited[DPNS_NAT_VISIT_REGS];
	struct {
		struct in6_addr addr;
		unsigned int refs;
	} rt_ip[DPNS_NAT_RT_IP4_NUM + DPNS_NAT_RT_IP6_NUM];
	struct {
		u8 port;
		u16 vid;
		unsigned int refs;
	} wan[DPNS_NAT_WAN4_NUM];
	unsigned int halves_active;
};

static const struct rhashtable_params dpns_nat_entry_params = {
	.key_len = sizeof(struct dpns_nat_key),
	.key_offset = offsetof(struct dpns_nat_entry, key),
	.head_offset = offsetof(struct dpns_nat_entry, node),
	.automatic_shrinking = true,
};

static const struct rhashtable_params dpns_nat_half_params = {
	.key_len = sizeof(unsigned long),
	.key_offset = offsetof(struct dpns_nat_half, cookie),
	.head_offset = offsetof(struct dpns_nat_half, node),
	.automatic_shrinking = true,
};

/* sub-table i of a direction: slot range and CRC-16 polynomial i */
static const u16 dpns_nat_sub_base[DPNS_NAT_SUB_TABLES] = {
	0x0000, 0x1000, 0x1800,				/* hash0 */
	0x2000, 0x2400, 0x2800, 0x2c00, 0x2e00,		/* hash1 */
};

static const u16 dpns_nat_sub_mask[DPNS_NAT_SUB_TABLES] = {
	0xfff, 0x7ff, 0x7ff, 0x3ff, 0x3ff, 0x3ff, 0x1ff, 0x1ff,
};

static int dpns_nat_op(struct dpns_priv *priv, u32 op)
{
	u32 val;
	int ret;

	dpns_w32(priv, SE_NAT_TB_OP, op);
	ret = readl_poll_timeout(priv->ioaddr + SE_NAT_TB_OP, val,
				 !(val & SE_NAT_TB_OP_BUSY), 0,
				 DPNS_NAT_TIMEOUT_US);
	if (ret)
		dev_err_ratelimited(priv->dev, "NAT table access %#x timed out\n",
				    op);
	return ret;
}

static int dpns_nat_write(struct dpns_priv *priv, unsigned int table,
			  unsigned int index, const u32 *data,
			  unsigned int words)
{
	unsigned int i;

	for (i = 0; i < words; i++)
		dpns_w32(priv, SE_NAT_TB_WRDATA(i), data[i]);

	return dpns_nat_op(priv, SE_NAT_TB_OP_WR |
			   FIELD_PREP(SE_NAT_TB_OP_REQ_ID, table) |
			   FIELD_PREP(SE_NAT_TB_OP_REQ_ADDR, index));
}

static int dpns_nat_slot_write(struct dpns_priv *priv, enum dpns_nat_dir dir,
			       unsigned int slot, u32 row)
{
	unsigned int table;

	if (slot < DPNS_NAT_HASH0_SIZE)
		table = dir == DPNS_SNAT ? DPNS_NAT_SNAT_HASH0 : DPNS_NAT_DNAT_HASH0;
	else
		table = dir == DPNS_SNAT ? DPNS_NAT_SNAT_HASH1 : DPNS_NAT_DNAT_HASH1;

	return dpns_nat_write(priv, table, slot % DPNS_NAT_HASH0_SIZE, &row, 1);
}

/* the 5-tuple the hardware hashes, as packets of @dir carry it */
struct dpns_nat_hash_tuple {
	u8 proto;
	__be16 sport;
	struct in6_addr sip;
	__be16 dport;
	struct in6_addr dip;
} __packed;

static void dpns_nat_hash_tuple(const struct dpns_nat_key *key,
				enum dpns_nat_dir dir,
				struct dpns_nat_hash_tuple *t)
{
	memset(t, 0, sizeof(*t));
	t->proto = key->proto == IPPROTO_UDP;
	if (dir == DPNS_SNAT) {
		t->sport = key->private_port;
		t->sip = key->private_ip;
		t->dport = key->public_port;
		t->dip = key->public_ip;
	} else {
		t->sport = key->public_port;
		t->sip = key->public_ip;
		t->dport = key->router_port;
		t->dip = key->router_ip;
	}
}

/* find a free hash slot for @dir of @entry */
static int dpns_nat_hash_slot(struct dpns_nat *nat,
			      const struct dpns_nat_entry *entry,
			      enum dpns_nat_dir dir)
{
	struct dpns_nat_hash_tuple t;
	unsigned int i, slot;

	dpns_nat_hash_tuple(&entry->key, dir, &t);
	for (i = 0; i < DPNS_NAT_SUB_TABLES; i++) {
		slot = dpns_nat_sub_base[i] +
		       (dpns_crc16(&t, sizeof(t), i) & dpns_nat_sub_mask[i]);
		if (!test_bit(slot, nat->slot_used[dir]))
			return slot;
	}

	return -ENOSPC;
}

/* find a free DDR entry for @dir of @entry: one row, two entries */
static int dpns_nat_ddr_slot(struct dpns_nat *nat,
			     const struct dpns_nat_entry *entry,
			     enum dpns_nat_dir dir)
{
	struct dpns_nat_hash_tuple t;
	unsigned int slot;

	dpns_nat_hash_tuple(&entry->key, dir, &t);
	slot = 2 * (dpns_crc16(&t, sizeof(t), DPNS_ELKP_POLY) % DPNS_ELKP_ROWS);
	if (!test_bit(slot, nat->ddr_used[dir]))
		return slot;
	if (!test_bit(slot + 1, nat->ddr_used[dir]))
		return slot + 1;

	return -ENOSPC;
}

/* write @dir of external entry @e to its DDR entry, or clear it */
static void dpns_nat_ddr_write(struct dpns_priv *priv,
			       const struct dpns_nat_entry *e,
			       enum dpns_nat_dir dir)
{
	const struct dpns_nat_half *h = &e->half[dir];
	__le32 *dst = priv->nat->ddr[dir] + h->slot * ENAPT4_WORDS;
	u32 data[ENAPT4_WORDS] = {};
	unsigned int i;

	if (!h->active) {
		/* invalid first */
		WRITE_ONCE(dst[ENAPT4_VALID_WORD], 0);
		dma_wmb();
		for (i = 0; i < ENAPT4_WORDS; i++)
			WRITE_ONCE(dst[i], 0);
		return;
	}

	DPNS_SET(data, ENAPT4_PUBLIC_IP, be32_to_cpu(V4(e->key.public_ip)));
	DPNS_SET(data, ENAPT4_PUBLIC_PORT, be16_to_cpu(e->key.public_port));
	DPNS_SET(data, ENAPT4_PRIVATE_IP, be32_to_cpu(V4(e->key.private_ip)));
	DPNS_SET(data, ENAPT4_PRIVATE_PORT, be16_to_cpu(e->key.private_port));
	DPNS_SET(data, ENAPT4_RT_IP, be32_to_cpu(V4(e->key.router_ip)));
	DPNS_SET(data, ENAPT4_RT_PORT, be16_to_cpu(e->key.router_port));
	DPNS_SET(data, ENAPT4_L4_UDP, e->key.proto == IPPROTO_UDP);
	DPNS_SET(data, ENAPT4_VALID, 1);
	DPNS_SET(data, ENAPT4_RTMAC, h->intf);
	if (dir == DPNS_SNAT)
		DPNS_SET(data, ENAPT4_PUBMAC, h->nexthop);
	else
		DPNS_SET(data, ENAPT4_PRIMAC, h->nexthop);
	if (e->mib >= 0) {
		DPNS_SET(data, ENAPT4_STAT_EN, 1);
		DPNS_SET(data, ENAPT4_STAT_INDEX, e->mib);
	}
	DPNS_SET(data, ENAPT4_NAT_ID, e->nat_id);
	DPNS_SET(data, ENAPT4_OPORT, h->oport);
	DPNS_SET(data, ENAPT4_DUMMY, GENMASK(ENAPT4_DUMMY_LEN - 1, 0));

	/* the entry is complete before it becomes valid */
	for (i = 0; i < ENAPT4_WORDS; i++)
		if (i != ENAPT4_VALID_WORD)
			WRITE_ONCE(dst[i], cpu_to_le32(data[i]));
	dma_wmb();
	WRITE_ONCE(dst[ENAPT4_VALID_WORD], cpu_to_le32(data[ENAPT4_VALID_WORD]));
}

static void dpns_nat_ip6_set(u32 *data, unsigned int offset,
			     const struct in6_addr *addr)
{
	unsigned int i;

	for (i = 0; i < 4; i++)
		dpns_field_set(data, offset + 32 * i, 32,
			       be32_to_cpu(addr->s6_addr32[3 - i]));
}

/* an IPv6 (routed) entry: the whole row, SNAT direction only */
static int dpns_nat_entry6_write(struct dpns_priv *priv,
				 const struct dpns_nat_entry *e)
{
	const struct dpns_nat_half *h = &e->half[DPNS_SNAT];
	u32 data[NAPT6_WORDS] = {};

	if (h->active) {
		dpns_nat_ip6_set(data, NAPT6_PUBLIC_IP_OFS, &e->key.public_ip);
		dpns_field_set(data, NAPT6_PUBLIC_PORT_OFS, 16,
			       be16_to_cpu(e->key.public_port));
		dpns_nat_ip6_set(data, NAPT6_PRIVATE_IP_OFS, &e->key.private_ip);
		dpns_field_set(data, NAPT6_PRIVATE_PORT_OFS, 16,
			       be16_to_cpu(e->key.private_port));
		dpns_field_set(data, NAPT6_RT_IP_INDEX_OFS, 4, e->rt_ip);
		dpns_field_set(data, NAPT6_RT_PORT_OFS, 16,
			       be16_to_cpu(e->key.router_port));
		dpns_field_set(data, NAPT6_L4_UDP_OFS, 1,
			       e->key.proto == IPPROTO_UDP);
		dpns_field_set(data, NAPT6_VALID_OFS, 1, 1);
		dpns_field_set(data, NAPT6_SRTMAC_OFS, 6, h->intf);
		dpns_field_set(data, NAPT6_PUBMAC_OFS, 11, h->nexthop);
		if (e->mib >= 0) {
			dpns_field_set(data, NAPT6_STAT_EN_OFS, 1, 1);
			dpns_field_set(data, NAPT6_STAT_INDEX_OFS, 9, e->mib);
		}
		dpns_field_set(data, NAPT6_SOPORT_OFS, 5, h->oport);
		dpns_field_set(data, NAPT6_V6_OFS, 1, 1);
	}

	return dpns_nat_write(priv, DPNS_NAT_NAPT01, e->nat_id >> 1, data,
			      NAPT6_WORDS);
}

static int dpns_nat_entry_write(struct dpns_priv *priv,
				const struct dpns_nat_entry *e)
{
	const struct dpns_nat_half *s = &e->half[DPNS_SNAT];
	const struct dpns_nat_half *d = &e->half[DPNS_DNAT];
	u32 data[NAPT4_WORDS] = {};

	if (e->key.flags & DPNS_KEY_V6)
		return dpns_nat_entry6_write(priv, e);

	if (s->active || d->active) {
		DPNS_SET(data, NAPT4_PUBLIC_IP, be32_to_cpu(V4(e->key.public_ip)));
		DPNS_SET(data, NAPT4_PUBLIC_PORT, be16_to_cpu(e->key.public_port));
		DPNS_SET(data, NAPT4_PRIVATE_IP, be32_to_cpu(V4(e->key.private_ip)));
		DPNS_SET(data, NAPT4_PRIVATE_PORT, be16_to_cpu(e->key.private_port));
		DPNS_SET(data, NAPT4_RT_IP_INDEX, e->rt_ip);
		DPNS_SET(data, NAPT4_RT_PORT, be16_to_cpu(e->key.router_port));
		DPNS_SET(data, NAPT4_L4_UDP, e->key.proto == IPPROTO_UDP);
		DPNS_SET(data, NAPT4_VALID, 1);
		if (e->mib >= 0) {
			DPNS_SET(data, NAPT4_STAT_EN, 1);
			DPNS_SET(data, NAPT4_STAT_INDEX, e->mib);
		}
	}
	if (s->active) {
		DPNS_SET(data, NAPT4_SRTMAC, s->intf);
		DPNS_SET(data, NAPT4_PUBMAC, s->nexthop);
		DPNS_SET(data, NAPT4_SOPORT, s->oport);
	}
	if (d->active) {
		DPNS_SET(data, NAPT4_DRTMAC, d->intf);
		DPNS_SET(data, NAPT4_PRIMAC, d->nexthop);
		DPNS_SET(data, NAPT4_DOPORT, d->oport);
	}

	return dpns_nat_write(priv, e->nat_id & 1 ? DPNS_NAT_NAPT1 : DPNS_NAT_NAPT0,
			      e->nat_id >> 1, data, NAPT4_WORDS);
}

static int dpns_nat_rt_ip_get(struct dpns_priv *priv,
			      const struct in6_addr *addr, bool v6)
{
	struct dpns_nat *nat = priv->nat;
	unsigned int first = v6 ? DPNS_NAT_RT_IP6_BASE : 0;
	unsigned int num = v6 ? DPNS_NAT_RT_IP6_NUM : DPNS_NAT_RT_IP4_NUM;
	int i, free = -1, ret;
	u32 val[4];

	for (i = first; i < first + num; i++) {
		if (nat->rt_ip[i].refs && ipv6_addr_equal(&nat->rt_ip[i].addr, addr)) {
			nat->rt_ip[i].refs++;
			return i;
		}
		if (!nat->rt_ip[i].refs && free < 0)
			free = i;
	}
	if (free < 0)
		return -ENOSPC;

	if (v6) {
		/* least significant word first */
		for (i = 0; i < 4; i++)
			val[i] = be32_to_cpu(addr->s6_addr32[3 - i]);
		ret = dpns_nat_write(priv, DPNS_NAT_RT_IP1, free, val, 4);
	} else {
		/* the two entries of a row look up their address in RAM 0 and 1 */
		val[0] = be32_to_cpu(addr->s6_addr32[3]);
		ret = dpns_nat_write(priv, DPNS_NAT_RT_IP0, free, val, 1);
		if (!ret)
			ret = dpns_nat_write(priv, DPNS_NAT_RT_IP1, free, val, 1);
	}
	if (ret)
		return ret;

	nat->rt_ip[free].addr = *addr;
	nat->rt_ip[free].refs = 1;
	return free;
}

static void dpns_nat_rt_ip_put(struct dpns_priv *priv, unsigned int index)
{
	struct dpns_nat *nat = priv->nat;

	if (!WARN_ON(!nat->rt_ip[index].refs))
		nat->rt_ip[index].refs--;
}

static void dpns_nat_wan_write(struct dpns_priv *priv, unsigned int i,
			       u32 entry)
{
	unsigned int bit = i * WAN_ENTRY_BITS;
	u64 val, mask = GENMASK_ULL(WAN_ENTRY_BITS - 1, 0) << bit % 32;
	unsigned int reg = bit / 32;

	val = dpns_r32(priv, SE_WAN_TB(reg)) |
	      (u64)dpns_r32(priv, SE_WAN_TB(reg + 1)) << 32;
	val = (val & ~mask) | (u64)entry << bit % 32;
	dpns_w32(priv, SE_WAN_TB(reg), lower_32_bits(val));
	dpns_w32(priv, SE_WAN_TB(reg + 1), upper_32_bits(val));
}

/* mark the ingress of DNAT packets, port @port and VLAN @vid, as WAN */
static int dpns_nat_wan_get(struct dpns_priv *priv, unsigned int port, u16 vid)
{
	struct dpns_nat *nat = priv->nat;
	int i, free = -1;

	for (i = 0; i < DPNS_NAT_WAN4_NUM; i++) {
		if (nat->wan[i].refs && nat->wan[i].port == port &&
		    nat->wan[i].vid == vid) {
			nat->wan[i].refs++;
			return i;
		}
		if (!nat->wan[i].refs && free < 0)
			free = i;
	}
	if (free < 0)
		return -ENOSPC;

	nat->wan[free].port = port;
	nat->wan[free].vid = vid;
	nat->wan[free].refs = 1;
	dpns_nat_wan_write(priv, free, FIELD_PREP(WAN_ENTRY_PORT, port) |
				       FIELD_PREP(WAN_ENTRY_VID, vid) |
				       WAN_ENTRY_VALID);
	return free;
}

static void dpns_nat_wan_put(struct dpns_priv *priv, int i)
{
	struct dpns_nat *nat = priv->nat;

	if (i < 0 || WARN_ON(!nat->wan[i].refs) || --nat->wan[i].refs)
		return;

	dpns_nat_wan_write(priv, i, 0);
}

/* clear a counter pair: reading a packet counter clears it */
static void dpns_nat_mib_clear(struct dpns_priv *priv, unsigned int pair)
{
	mutex_lock(&priv->mib_lock);
	dpns_r32(priv, NPU_MIB_FLOW(2 * pair));
	dpns_r32(priv, NPU_MIB_FLOW(2 * pair + 1));
	mutex_unlock(&priv->mib_lock);
}

static struct dpns_nat_entry *dpns_nat_entry_get(struct dpns_priv *priv,
						 const struct dpns_nat_key *key)
{
	bool v6 = key->flags & DPNS_KEY_V6;
	struct dpns_nat *nat = priv->nat;
	struct dpns_nat_entry *e;
	int id, ret;

	e = rhashtable_lookup_fast(&nat->entries, key, dpns_nat_entry_params);
	if (e)
		return e;

	/* NAT ids 0 and 1 are row 0, which the hash tables cannot point to */
	if (v6) {
		/* a whole row, internal tables only */
		for (id = 2; id < DPNS_NAPT_ENTRIES; id += 2)
			if (!test_bit(id, nat->id_used) &&
			    !test_bit(id + 1, nat->id_used))
				break;
		if (id >= DPNS_NAPT_ENTRIES)
			return ERR_PTR(-ENOSPC);
	} else {
		id = find_next_zero_bit(nat->id_used, DPNS_NAPT_ENTRIES, 2);
	}
	if (id >= DPNS_NAPT_ENTRIES) {
		id = find_first_zero_bit(nat->ext_id_used,
					 DPNS_NAT_IDS - DPNS_NAPT_ENTRIES);
		if (id >= DPNS_NAT_IDS - DPNS_NAPT_ENTRIES)
			return ERR_PTR(-ENOSPC);
		id += DPNS_NAPT_ENTRIES;
	}

	e = kzalloc(sizeof(*e), GFP_KERNEL);
	if (!e)
		return ERR_PTR(-ENOMEM);
	e->key = *key;
	e->nat_id = id;
	e->ext = id >= DPNS_NAPT_ENTRIES;
	e->half[DPNS_SNAT].entry = e;
	e->half[DPNS_DNAT].entry = e;

	ret = dpns_nat_rt_ip_get(priv, &key->router_ip, v6);
	if (ret < 0)
		goto err_free;
	e->rt_ip = ret;

	e->mib = find_first_zero_bit(nat->mib_used, DPNS_NAT_MIB_PAIRS);
	if (e->mib < DPNS_NAT_MIB_PAIRS) {
		set_bit(e->mib, nat->mib_used);
		dpns_nat_mib_clear(priv, e->mib);
	} else {
		e->mib = -1;
	}

	ret = rhashtable_insert_fast(&nat->entries, &e->node,
				     dpns_nat_entry_params);
	if (ret)
		goto err_put;
	if (e->ext) {
		set_bit(id - DPNS_NAPT_ENTRIES, nat->ext_id_used);
	} else {
		set_bit(id, nat->id_used);
		if (v6)
			set_bit(id + 1, nat->id_used);
	}
	nat->visited[id / 32] &= ~BIT(id % 32);

	return e;

err_put:
	if (e->mib >= 0)
		clear_bit(e->mib, nat->mib_used);
	dpns_nat_rt_ip_put(priv, e->rt_ip);
err_free:
	kfree(e);
	return ERR_PTR(ret);
}

/* free @e once neither direction uses it */
static void dpns_nat_entry_put(struct dpns_priv *priv, struct dpns_nat_entry *e)
{
	struct dpns_nat *nat = priv->nat;

	if (e->half[DPNS_SNAT].ready || e->half[DPNS_DNAT].ready)
		return;

	rhashtable_remove_fast(&nat->entries, &e->node, dpns_nat_entry_params);
	if (e->ext) {
		clear_bit(e->nat_id - DPNS_NAPT_ENTRIES, nat->ext_id_used);
	} else {
		clear_bit(e->nat_id, nat->id_used);
		if (e->key.flags & DPNS_KEY_V6)
			clear_bit(e->nat_id + 1, nat->id_used);
	}
	if (e->mib >= 0)
		clear_bit(e->mib, nat->mib_used);
	dpns_nat_rt_ip_put(priv, e->rt_ip);
	kfree(e);
}

static void dpns_nat_half_release(struct dpns_priv *priv,
				  struct dpns_nat_half *h)
{
	if (h->in_vid)
		dpns_vlan_put(priv, h->in_vid, h->in_port);
	if (h->in_svid)
		dpns_vlan_put(priv, h->in_svid, h->in_port);
	if (h->out_vid)
		dpns_vlan_put(priv, h->out_vid, h->oport);
	if (h->out_svid) {
		dpns_qinq_put(priv, h->oport);
		dpns_vlan_put(priv, h->out_svid, h->oport);
	}
	if (h->router_mac > 0)
		dpns_mac_put(priv, h->router_mac);
	if (h->nexthop > 0)
		dpns_mac_put(priv, h->nexthop);
	if (h->intf >= 0)
		dpns_intf_put(priv, h->intf);
	dpns_nat_wan_put(priv, h->wan);
}

/* what a flowtable rule asks for, parsed */
struct dpns_nat_rule {
	struct dpns_nat_key key;
	enum dpns_nat_dir dir;
	int in_port;
	struct net_device *out;
	u8 h_dest[ETH_ALEN];
	u8 h_source[ETH_ALEN];
	/* VLANs, 0 = none; QinQ: svid is the outer tag, vid the inner one */
	u16 in_vid;
	u16 in_svid;
	u16 out_vid;
	u16 out_svid;
	int pppoe_sid;		/* PPPoE session added on egress */
};

/* apply a 32-bit mangle action to a header copy: @mask keeps bits */
static int dpns_nat_mangle(void *hdr, size_t size,
			   const struct flow_action_entry *act)
{
	u32 word;

	if (act->mangle.offset > size - sizeof(word))
		return -EOPNOTSUPP;

	memcpy(&word, hdr + act->mangle.offset, sizeof(word));
	word = (word & act->mangle.mask) | (act->mangle.val & ~act->mangle.mask);
	memcpy(hdr + act->mangle.offset, &word, sizeof(word));
	return 0;
}

/* the port packets of a rule arrive at, or -ENODEV */
static int dpns_nat_in_port(struct net *net, int ifindex)
{
	struct net_device *dev;
	int port = -ENODEV;

	rcu_read_lock();
	dev = dev_get_by_index_rcu(net, ifindex);
	if (dev)
		port = dpns_port_id(dev);
	rcu_read_unlock();

	return port;
}

static int dpns_nat_parse(struct flow_cls_offload *f, struct dpns_nat_rule *r)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(f);
	struct flow_match_control control;
	struct flow_match_meta meta;
	struct flow_match_ports ports;
	struct flow_match_basic basic;
	const struct flow_action_entry *act;
	/* mangle actions write 32-bit words: room for the last one */
	u8 eth[ETH_HLEN + 2] = {};
	struct in6_addr saddr = {}, daddr = {};
	struct iphdr ip = {};
	__be16 l4[2];
	bool v6, src, dst;
	int i, ret, pops = 0, pushes = 0;
	u16 push[2];

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS))
		return -EOPNOTSUPP;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ENC_CONTROL))
		return -EOPNOTSUPP;

	/* up to two 802.1Q tags, the outer one in the VLAN key */
	r->in_vid = 0;
	r->in_svid = 0;
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN)) {
		struct flow_match_vlan vlan;

		flow_rule_match_vlan(rule, &vlan);
		if (vlan.key->vlan_tpid != htons(ETH_P_8021Q) ||
		    !vlan.key->vlan_id)
			return -EOPNOTSUPP;
		r->in_vid = vlan.key->vlan_id;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CVLAN)) {
		struct flow_match_vlan vlan;

		flow_rule_match_cvlan(rule, &vlan);
		if (!r->in_vid || vlan.key->vlan_tpid != htons(ETH_P_8021Q) ||
		    !vlan.key->vlan_id)
			return -EOPNOTSUPP;
		r->in_svid = r->in_vid;
		r->in_vid = vlan.key->vlan_id;
	}

	flow_rule_match_basic(rule, &basic);
	if (basic.key->ip_proto != IPPROTO_TCP &&
	    basic.key->ip_proto != IPPROTO_UDP)
		return -EOPNOTSUPP;

	flow_rule_match_control(rule, &control);
	switch (control.key->addr_type) {
	case FLOW_DISSECTOR_KEY_IPV4_ADDRS: {
		struct flow_match_ipv4_addrs addrs;

		flow_rule_match_ipv4_addrs(rule, &addrs);
		V4(saddr) = addrs.key->src;
		V4(daddr) = addrs.key->dst;
		v6 = false;
		break;
	}
	case FLOW_DISSECTOR_KEY_IPV6_ADDRS: {
		struct flow_match_ipv6_addrs addrs;

		flow_rule_match_ipv6_addrs(rule, &addrs);
		saddr = addrs.key->src;
		daddr = addrs.key->dst;
		v6 = true;
		break;
	}
	default:
		return -EOPNOTSUPP;
	}

	flow_rule_match_meta(rule, &meta);
	flow_rule_match_ports(rule, &ports);
	ip.saddr = V4(saddr);
	ip.daddr = V4(daddr);
	l4[0] = ports.key->src;
	l4[1] = ports.key->dst;

	r->out = NULL;
	r->pppoe_sid = DPNS_NO_PPPOE;
	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_MANGLE:
			switch (act->mangle.htype) {
			case FLOW_ACT_MANGLE_HDR_TYPE_ETH:
				ret = dpns_nat_mangle(eth, sizeof(eth), act);
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
				ret = v6 ? -EOPNOTSUPP :
				      dpns_nat_mangle(&ip, sizeof(ip), act);
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
			case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
				ret = dpns_nat_mangle(l4, sizeof(l4), act);
				break;
			default:
				/* including IPv6 translation (NAT66) */
				ret = -EOPNOTSUPP;
			}
			if (ret)
				return ret;
			break;
		case FLOW_ACTION_REDIRECT:
			r->out = act->dev;
			break;
		case FLOW_ACTION_VLAN_POP:
			pops++;
			break;
		case FLOW_ACTION_VLAN_PUSH:
			/* outer tag first */
			if (pushes == ARRAY_SIZE(push) ||
			    act->vlan.proto != htons(ETH_P_8021Q) || !act->vlan.vid)
				return -EOPNOTSUPP;
			push[pushes++] = act->vlan.vid;
			break;
		case FLOW_ACTION_PPPOE_PUSH:
			if (r->pppoe_sid != DPNS_NO_PPPOE)
				return -EOPNOTSUPP;
			r->pppoe_sid = act->pppoe.sid;
			break;
		case FLOW_ACTION_CSUM:
		case FLOW_ACTION_PRIORITY:
			break;
		default:
			return -EOPNOTSUPP;
		}
	}
	/* the matched tags are the ones removed */
	if (!r->out || pops != !!r->in_vid + !!r->in_svid)
		return -EOPNOTSUPP;
	r->out_vid = pushes ? push[pushes - 1] : 0;
	r->out_svid = pushes == 2 ? push[0] : 0;

	src = ip.saddr != V4(saddr) || l4[0] != ports.key->src;
	dst = ip.daddr != V4(daddr) || l4[1] != ports.key->dst;
	/*
	 * IPv4: NAT in one direction (routing without NAT would need the NPU
	 * in IPv4 LF mode, which excludes NAT44); IPv6: routing only
	 */
	if (v6 ? src || dst : src == dst)
		return -EOPNOTSUPP;

	r->in_port = dpns_nat_in_port(dev_net(r->out), meta.key->ingress_ifindex);

	memset(&r->key, 0, sizeof(r->key));
	r->key.proto = basic.key->ip_proto;
	if (v6) {
		/* routed: "private" is the source, nothing is translated */
		r->dir = DPNS_SNAT;
		r->key.flags = DPNS_KEY_V6 | DPNS_KEY_LF;
		r->key.private_ip = saddr;
		r->key.private_port = ports.key->src;
		r->key.public_ip = daddr;
		r->key.public_port = ports.key->dst;
		r->key.router_ip = saddr;
		r->key.router_port = ports.key->src;
	} else if (src) {
		r->dir = DPNS_SNAT;
		r->key.private_ip = saddr;
		r->key.private_port = ports.key->src;
		r->key.public_ip = daddr;
		r->key.public_port = ports.key->dst;
		V4(r->key.router_ip) = ip.saddr;
		r->key.router_port = l4[0];
	} else {
		r->dir = DPNS_DNAT;
		r->key.public_ip = saddr;
		r->key.public_port = ports.key->src;
		r->key.router_ip = daddr;
		r->key.router_port = ports.key->dst;
		V4(r->key.private_ip) = ip.daddr;
		r->key.private_port = l4[1];
	}
	ether_addr_copy(r->h_dest, eth);
	ether_addr_copy(r->h_source, eth + ETH_ALEN);

	return 0;
}

/* put a ready half into the hardware */
static int dpns_nat_half_add(struct dpns_priv *priv, struct dpns_nat_entry *e,
			     enum dpns_nat_dir dir)
{
	struct dpns_nat_half *h = &e->half[dir];
	struct dpns_nat *nat = priv->nat;
	int ret;

	h->active = true;
	if (e->ext) {
		dpns_nat_ddr_write(priv, e, dir);
		nat->halves_active++;
		return 0;
	}

	/* entry first, then the hash slot that makes it reachable */
	ret = dpns_nat_entry_write(priv, e);
	if (!ret)
		ret = dpns_nat_slot_write(priv, dir, h->slot, e->nat_id >> 1);
	if (ret) {
		h->active = false;
		dpns_nat_entry_write(priv, e);
		return ret;
	}
	nat->halves_active++;
	return 0;
}

/* take a half out of the hardware */
static void dpns_nat_half_del(struct dpns_priv *priv, struct dpns_nat_entry *e,
			      enum dpns_nat_dir dir)
{
	struct dpns_nat_half *h = &e->half[dir];

	if (!h->active)
		return;

	if (e->ext) {
		h->active = false;
		dpns_nat_ddr_write(priv, e, dir);
	} else {
		/* unreachable first, then the entry */
		dpns_nat_slot_write(priv, dir, h->slot, 0);
		h->active = false;
		dpns_nat_entry_write(priv, e);
	}
	priv->nat->halves_active--;
}

/* free what a ready half holds, and the entry once it is unused */
static void dpns_nat_half_free(struct dpns_priv *priv, struct dpns_nat_half *h)
{
	struct dpns_nat_entry *e = h->entry;
	enum dpns_nat_dir dir = h - e->half;
	struct dpns_nat *nat = priv->nat;

	if (h->ready)
		clear_bit(h->slot, e->ext ? nat->ddr_used[dir] : nat->slot_used[dir]);
	dpns_nat_half_release(priv, h);
	memset(h, 0, sizeof(*h));
	h->entry = e;
	dpns_nat_entry_put(priv, e);
}

/* take the L2, L3 interface, VLAN and WAN entries a half needs */
static int dpns_nat_half_resources(struct dpns_priv *priv,
				   struct dpns_nat_half *h,
				   const struct dpns_nat_rule *r)
{
	bool v6 = r->key.flags & DPNS_KEY_V6;
	int ret;

	h->nexthop = dpns_mac_get(priv, r->h_dest, r->out_vid, BIT(h->oport),
				  false);
	if (h->nexthop < 0)
		return h->nexthop;
	h->router_mac = dpns_mac_get(priv, r->h_source, 0,
				     BIT(DPNS_HOST_PORT), true);
	if (h->router_mac < 0)
		return h->router_mac;
	ret = dpns_intf_get(priv, r->h_source, r->out_vid, r->pppoe_sid,
			    v6 ? PPP_IPV6 : PPP_IP);
	if (ret < 0)
		return ret;
	h->intf = ret;

	if (r->out_vid) {
		ret = dpns_vlan_get(priv, r->out_vid, h->oport);
		if (ret)
			return ret;
		h->out_vid = r->out_vid;
	}
	/* QinQ: the inner VLAN is routed like a plain one */
	if (r->out_svid) {
		ret = dpns_vlan_get(priv, r->out_svid, h->oport);
		if (ret)
			return ret;
		ret = dpns_qinq_get(priv, h->oport, r->out_svid, r->out_vid);
		if (ret) {
			dpns_vlan_put(priv, r->out_svid, h->oport);
			return ret;
		}
		h->out_svid = r->out_svid;
	}
	if (r->in_vid) {
		if (r->in_port < 0)
			return -EOPNOTSUPP;
		h->in_port = r->in_port;
		ret = dpns_vlan_get(priv, r->in_vid, r->in_port);
		if (ret)
			return ret;
		h->in_vid = r->in_vid;
	}
	if (r->in_svid) {
		ret = dpns_vlan_get(priv, r->in_svid, r->in_port);
		if (ret)
			return ret;
		h->in_svid = r->in_svid;
	}

	/* DNAT packets are recognized by the port and VLAN they arrive at */
	if (r->dir == DPNS_DNAT) {
		if (r->in_port < 0)
			return -EOPNOTSUPP;
		ret = dpns_nat_wan_get(priv, r->in_port, r->in_vid);
		if (ret < 0)
			return ret;
		h->wan = ret;
	}

	return 0;
}

static int dpns_nat_replace(struct dpns_nat_block *nb, struct flow_cls_offload *f)
{
	struct dpns_priv *priv = nb->priv;
	struct dpns_nat *nat = priv->nat;
	struct dpns_nat_half *h, *other;
	struct dpns_nat_entry *e;
	struct dpns_nat_rule r;
	int port, ret;

	ret = dpns_nat_parse(f, &r);
	if (ret)
		return ret;

	port = dpns_port_id(r.out);
	if (port < 0)
		return -EOPNOTSUPP;

	mutex_lock(&nat->lock);
	if (rhashtable_lookup_fast(&nat->halves, &f->cookie,
				   dpns_nat_half_params)) {
		ret = -EEXIST;
		goto out;
	}

	e = dpns_nat_entry_get(priv, &r.key);
	if (IS_ERR(e)) {
		ret = PTR_ERR(e);
		goto out;
	}
	h = &e->half[r.dir];
	other = &e->half[!r.dir];
	if (h->ready) {
		/* the same connection through another rule */
		ret = -EEXIST;
		goto out;
	}

	h->cookie = f->cookie;
	h->block = nb;
	INIT_LIST_HEAD(&h->flush);
	h->oport = port;
	h->intf = -1;
	h->wan = -1;
	ret = dpns_nat_half_resources(priv, h, &r);
	if (ret)
		goto err_free;

	ret = e->ext ? dpns_nat_ddr_slot(nat, e, r.dir) :
		       dpns_nat_hash_slot(nat, e, r.dir);
	if (ret < 0)
		goto err_free;
	h->slot = ret;

	ret = rhashtable_insert_fast(&nat->halves, &h->node,
				     dpns_nat_half_params);
	if (ret)
		goto err_free;
	h->ready = true;
	set_bit(h->slot, e->ext ? nat->ddr_used[r.dir] : nat->slot_used[r.dir]);

	/*
	 * A NAT44 connection goes into the hardware with both directions or
	 * not at all: alone, one direction would bypass what the host does
	 * with the other (a PPPoE session the NPU cannot add, for example).
	 */
	if (!(e->key.flags & DPNS_KEY_LF) && !other->ready)
		goto out;

	ret = dpns_nat_half_add(priv, e, r.dir);
	if (!ret && other->ready && !other->active) {
		ret = dpns_nat_half_add(priv, e, !r.dir);
		if (ret)
			dpns_nat_half_del(priv, e, r.dir);
	}
	if (ret) {
		rhashtable_remove_fast(&nat->halves, &h->node,
				       dpns_nat_half_params);
		goto err_free;
	}
	goto out;

err_free:
	dpns_nat_half_free(priv, h);
out:
	mutex_unlock(&nat->lock);
	return ret;
}

static void dpns_nat_half_remove(struct dpns_priv *priv, struct dpns_nat_half *h)
{
	struct dpns_nat_entry *e = h->entry;

	lockdep_assert_held(&priv->nat->lock);

	dpns_nat_half_del(priv, e, h - e->half);
	rhashtable_remove_fast(&priv->nat->halves, &h->node,
			       dpns_nat_half_params);
	dpns_nat_half_free(priv, h);
}

static int dpns_nat_destroy(struct dpns_priv *priv, struct flow_cls_offload *f)
{
	struct dpns_nat *nat = priv->nat;
	struct dpns_nat_half *h;
	int ret = 0;

	mutex_lock(&nat->lock);
	h = rhashtable_lookup_fast(&nat->halves, &f->cookie,
				   dpns_nat_half_params);
	if (h)
		dpns_nat_half_remove(priv, h);
	else
		ret = -ENOENT;
	mutex_unlock(&nat->lock);

	return ret;
}

/* has the entry been hit since the last call? */
static bool dpns_nat_visited(struct dpns_priv *priv, unsigned int nat_id)
{
	u32 *word = &priv->nat->visited[nat_id / 32];
	u32 bit = BIT(nat_id % 32);
	bool used;

	/* reading clears the bits of 32 ids: keep those of the others */
	*word |= dpns_r32(priv, SE_NAT_VISIT(nat_id / 32));
	used = *word & bit;
	*word &= ~bit;

	return used;
}

static int dpns_nat_stats(struct dpns_priv *priv, struct flow_cls_offload *f)
{
	struct dpns_nat *nat = priv->nat;
	struct dpns_nat_entry *e;
	struct dpns_nat_half *h;
	u64 pkts = 0, bytes = 0;
	bool used;

	mutex_lock(&nat->lock);
	h = rhashtable_lookup_fast(&nat->halves, &f->cookie,
				   dpns_nat_half_params);
	if (!h) {
		mutex_unlock(&nat->lock);
		return -ENOENT;
	}
	e = h->entry;
	used = dpns_nat_visited(priv, e->nat_id);

	if (e->mib >= 0) {
		/* counter 2n counts the DNAT direction, 2n + 1 the SNAT one */
		mutex_lock(&priv->mib_lock);
		pkts = dpns_r32(priv, NPU_MIB_FLOW(2 * e->mib + (h == &e->half[DPNS_SNAT])));
		bytes = dpns_r32(priv, NPU_MIB_NCI_RD_DATA2) |
			(u64)dpns_r32(priv, NPU_MIB_NCI_RD_DATA3) << 32;
		mutex_unlock(&priv->mib_lock);
	}
	mutex_unlock(&nat->lock);

	/* the counters include the Ethernet header, conntrack counts IP */
	bytes = bytes > pkts * ETH_HLEN ? bytes - pkts * ETH_HLEN : 0;
	if (pkts || used)
		flow_stats_update(&f->stats, bytes, pkts, 0, get_jiffies_64(),
				  FLOW_ACTION_HW_STATS_DELAYED);

	return 0;
}

static int dpns_nat_cb(enum tc_setup_type type, void *type_data, void *cb_priv)
{
	struct dpns_nat_block *nb = cb_priv;
	struct flow_cls_offload *f = type_data;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	switch (f->command) {
	case FLOW_CLS_REPLACE:
		return dpns_nat_replace(nb, f);
	case FLOW_CLS_DESTROY:
		return dpns_nat_destroy(nb->priv, f);
	case FLOW_CLS_STATS:
		return dpns_nat_stats(nb->priv, f);
	default:
		return -EOPNOTSUPP;
	}
}

/*
 * Remove the entries of a flowtable (or all with @nb NULL): the kernel
 * unbinds a flowtable that goes away (nftables table replaced) without
 * destroying its offloaded rules first.
 */
static void dpns_nat_flush(struct dpns_priv *priv, struct dpns_nat_block *nb)
{
	struct dpns_nat *nat = priv->nat;
	struct dpns_nat_half *h, *tmp;
	struct rhashtable_iter iter;
	unsigned int n = 0;
	LIST_HEAD(list);

	mutex_lock(&nat->lock);
	rhashtable_walk_enter(&nat->halves, &iter);
	rhashtable_walk_start(&iter);
	while ((h = rhashtable_walk_next(&iter))) {
		/* a resize can return entries twice */
		if (IS_ERR(h) || (nb && h->block != nb) || !list_empty(&h->flush))
			continue;
		list_add_tail(&h->flush, &list);
	}
	rhashtable_walk_stop(&iter);
	rhashtable_walk_exit(&iter);

	list_for_each_entry_safe(h, tmp, &list, flush) {
		list_del(&h->flush);
		dpns_nat_half_remove(priv, h);
		n++;
	}
	mutex_unlock(&nat->lock);

	if (n)
		dev_dbg(priv->dev, "flowtable gone, %u NAT entries removed\n", n);
}

static void dpns_nat_block_release(void *cb_priv)
{
	struct dpns_nat_block *nb = cb_priv;

	dpns_nat_flush(nb->priv, nb);
	kfree(nb);
}

static int dpns_nat_lower_is_port(struct net_device *dev,
				  struct netdev_nested_priv *priv)
{
	return dpns_port_id(dev) >= 0;
}

/* devices whose packets pass through our ports: ports, VLANs, bridges */
static bool dpns_nat_dev_ok(struct net_device *dev)
{
	struct netdev_nested_priv unused = {};
	bool ok;

	while (is_vlan_dev(dev))
		dev = vlan_dev_real_dev(dev);
	if (dpns_port_id(dev) >= 0)
		return true;
	if (!netif_is_bridge_master(dev))
		return false;

	rcu_read_lock();
	ok = netdev_walk_all_lower_dev_rcu(dev, dpns_nat_lower_is_port, &unused);
	rcu_read_unlock();

	return ok;
}

static int dpns_nat_setup_ft(struct dpns_priv *priv, struct net_device *dev,
			     struct Qdisc *sch, struct flow_block_offload *f,
			     void *data, void (*cleanup)(struct flow_block_cb *))
{
	struct flow_block_cb *block_cb;
	struct dpns_nat_block *nb;

	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	f->driver_block_list = &priv->nat->block_cb_list;
	/*
	 * one callback per flowtable, however many of our devices it has; a
	 * flowtable that exists when we load is bound once, without its block
	 */
	block_cb = f->block ? flow_block_cb_lookup(f->block, dpns_nat_cb, priv) :
			      NULL;

	switch (f->command) {
	case FLOW_BLOCK_BIND:
		if (block_cb) {
			flow_block_cb_incref(block_cb);
			return 0;
		}
		nb = kzalloc(sizeof(*nb), GFP_KERNEL);
		if (!nb)
			return -ENOMEM;
		nb->priv = priv;
		nb->block = f->block;
		block_cb = flow_indr_block_cb_alloc(dpns_nat_cb, priv, nb,
						    dpns_nat_block_release, f,
						    dev, sch, data, priv, cleanup);
		if (IS_ERR(block_cb)) {
			kfree(nb);
			return PTR_ERR(block_cb);
		}
		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list, &priv->nat->block_cb_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		if (!block_cb)
			return -ENOENT;
		if (flow_block_cb_decref(block_cb))
			return 0;
		flow_indr_block_cb_remove(block_cb, f);
		list_del(&block_cb->driver_list);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int dpns_nat_setup_indr(struct net_device *dev, struct Qdisc *sch,
			       void *cb_priv, enum tc_setup_type type,
			       void *type_data, void *data,
			       void (*cleanup)(struct flow_block_cb *))
{
	if (type != TC_SETUP_FT || !dev || !dpns_nat_dev_ok(dev))
		return -EOPNOTSUPP;

	return dpns_nat_setup_ft(cb_priv, dev, sch, type_data, data, cleanup);
}

void dpns_nat_show(struct dpns_priv *priv, struct seq_file *s)
{
	static const char * const dir_name[] = { "snat", "dnat" };
	struct dpns_nat *nat = priv->nat;
	struct rhashtable_iter iter;
	struct dpns_nat_half *h;
	struct dpns_nat_entry *e;

	if (!nat)
		return;

	mutex_lock(&nat->lock);
	rhashtable_walk_enter(&nat->halves, &iter);
	rhashtable_walk_start(&iter);
	while ((h = rhashtable_walk_next(&iter))) {
		if (IS_ERR(h))
			continue;
		e = h->entry;
		if (e->key.flags & DPNS_KEY_V6)
			seq_printf(s, "route6 id %u %s [%pI6c]:%u [%pI6c]:%u",
				   e->nat_id,
				   e->key.proto == IPPROTO_UDP ? "udp" : "tcp",
				   &e->key.private_ip,
				   be16_to_cpu(e->key.private_port),
				   &e->key.public_ip,
				   be16_to_cpu(e->key.public_port));
		else
			seq_printf(s, "%s id %u %s %pI4:%u %pI4:%u %pI4:%u",
				   dir_name[h - e->half], e->nat_id,
				   e->key.proto == IPPROTO_UDP ? "udp" : "tcp",
				   &V4(e->key.private_ip),
				   be16_to_cpu(e->key.private_port),
				   &V4(e->key.router_ip),
				   be16_to_cpu(e->key.router_port),
				   &V4(e->key.public_ip),
				   be16_to_cpu(e->key.public_port));
		seq_printf(s, " port %u nexthop %d intf %d mib %d%s", h->oport,
			   h->nexthop, h->intf, e->mib, e->ext ? " ddr" : "");
		if (h->in_vid || h->out_vid)
			seq_printf(s, " vlan %u.%u/%u.%u", h->in_svid, h->in_vid,
				   h->out_svid, h->out_vid);
		seq_puts(s, h->active ? "\n" : " waiting\n");
	}
	rhashtable_walk_stop(&iter);
	rhashtable_walk_exit(&iter);
	mutex_unlock(&nat->lock);
}

static void dpns_nat_hw_init(struct dpns_priv *priv)
{
	u32 clk = clk_get_rate(priv->clk);

	dpns_w32(priv, SE_NAT_CLR, SE_NAT_CLR_ALL);

	/* multicast is never translated */
	dpns_rmw(priv, NPU_NAT_PKT_TYPE_IGNORE, 0,
		 NAT_IGNORE_MCAST_SNAT | NAT_IGNORE_MCAST_DNAT);
	/*
	 * symmetric NAPT: entries match the full 5-tuple of both directions;
	 * IPv4 is translated, IPv6 routed (LF)
	 */
	dpns_rmw(priv, NPU_NAT_IPV6_MASK_LEN67_HOST_MODE,
		 NAT_TCP_HNAT_MODE | NAT_UDP_HNAT_MODE | NAT_V4LF_MODE_SET,
		 FIELD_PREP(NAT_TCP_HNAT_MODE, DPNS_HNAT_SYMMETRIC) |
		 FIELD_PREP(NAT_UDP_HNAT_MODE, DPNS_HNAT_SYMMETRIC) |
		 NAT_V6LF_MODE_SET);
	/*
	 * all internal hash sub-tables, external tables of 2 MiB with one
	 * sub-table, visited bits cleared when read
	 */
	dpns_w32(priv, SE_NAT_DNAT_BASE, lower_32_bits(priv->nat->ddr_dma[DPNS_DNAT]));
	dpns_w32(priv, SE_NAT_SNAT_BASE, lower_32_bits(priv->nat->ddr_dma[DPNS_SNAT]));
	dpns_rmw(priv, SE_NAT_CONFIG0,
		 SE_NAT_UDP_HNAT_MODE | SE_NAT_ELKP_V4_ACS_TIMES |
		 SE_NAT_ELKP_V6_ACS_TIMES | SE_NAT_ELKP_TABLE_SIZE |
		 SE_NAT_DIS_DDR_LKP,
		 SE_NAT_DNAT_SUB_TB_VALID | SE_NAT_SNAT_SUB_TB_VALID |
		 SE_NAT_VISIT_CLR_AFTER_RD |
		 FIELD_PREP(SE_NAT_ELKP_TABLE_SIZE, DPNS_ELKP_SIZE_2M) |
		 FIELD_PREP(SE_NAT_UDP_HNAT_MODE, DPNS_HNAT_SYMMETRIC));
	dpns_rmw(priv, SE_NAT_CONFIG1,
		 SE_NAT_V4LF_EN | SE_NAT_TCP_HNAT_MODE | SE_NAT_HASH_POLY_SEL_ALL,
		 SE_NAT_V6LF_EN |
		 FIELD_PREP(SE_NAT_TCP_HNAT_MODE, DPNS_HNAT_SYMMETRIC) |
		 SE_NAT_HASH_POLY_SEL(0, 0) | SE_NAT_HASH_POLY_SEL(1, 1) |
		 SE_NAT_HASH_POLY_SEL(2, 2) | SE_NAT_HASH_POLY_SEL(3, 3) |
		 SE_NAT_HASH_POLY_SEL(4, 4) | SE_NAT_HASH_POLY_SEL(5, 5) |
		 SE_NAT_HASH_POLY_SEL(6, 6) | SE_NAT_HASH_POLY_SEL(7, 7));
	/* counter pairs per entry (mode 1), shared rate limiter, LF full 5-tuple */
	dpns_rmw(priv, SE_NAT_CONFIG5,
		 SE_NAT_SPL_CMPT_LEN | SE_NAT_MIB_MODE | SE_NAT_SPL_CNT_MODE |
		 SE_NAT_SPL_SOURCE | SE_NAT_V6LF_MODE,
		 FIELD_PREP(SE_NAT_V6LF_MODE, DPNS_LF_MODE_FULL) |
		 FIELD_PREP(SE_NAT_SPL_CMPT_LEN, 24) |
		 FIELD_PREP(SE_NAT_MIB_MODE, 1) |
		 FIELD_PREP(SE_NAT_SPL_SOURCE, SE_NAT_SPL_SHARED));
	/* rate limiter period: one second */
	dpns_w32(priv, SE_NAT_CONFIG6, clk - 1);
}

int dpns_nat_init(struct dpns_priv *priv)
{
	struct dpns_nat *nat;
	int i, ret;

	nat = devm_kzalloc(priv->dev, sizeof(*nat), GFP_KERNEL);
	if (!nat)
		return -ENOMEM;
	ret = devm_mutex_init(priv->dev, &nat->lock);
	if (ret)
		return ret;
	INIT_LIST_HEAD(&nat->block_cb_list);

	/* the NPU takes 32-bit table addresses */
	ret = dma_set_mask_and_coherent(priv->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	for (i = 0; i < 2; i++) {
		nat->ddr[i] = dmam_alloc_coherent(priv->dev, DPNS_ELKP_BYTES,
						  &nat->ddr_dma[i], GFP_KERNEL);
		if (!nat->ddr[i])
			return -ENOMEM;
	}

	ret = rhashtable_init(&nat->entries, &dpns_nat_entry_params);
	if (ret)
		return ret;
	ret = rhashtable_init(&nat->halves, &dpns_nat_half_params);
	if (ret)
		goto err_entries;

	priv->nat = nat;
	dpns_nat_hw_init(priv);

	ret = flow_indr_dev_register(dpns_nat_setup_indr, priv);
	if (ret)
		goto err_halves;

	return 0;

err_halves:
	priv->nat = NULL;
	rhashtable_destroy(&nat->halves);
err_entries:
	rhashtable_destroy(&nat->entries);
	return ret;
}

void dpns_nat_exit(struct dpns_priv *priv)
{
	struct dpns_nat *nat = priv->nat;

	/*
	 * unbinds all flowtables, which removes their entries: the core finds
	 * our flowtable callbacks by their release function
	 */
	flow_indr_dev_unregister(dpns_nat_setup_indr, priv,
				 dpns_nat_block_release);
	dpns_nat_flush(priv, NULL);
	WARN_ON(atomic_read(&nat->entries.nelems));
	/* the DDR tables are freed after us */
	dpns_rmw(priv, SE_NAT_CONFIG0, 0, SE_NAT_DIS_DDR_LKP);
	rhashtable_destroy(&nat->halves);
	rhashtable_destroy(&nat->entries);
	priv->nat = NULL;
}
