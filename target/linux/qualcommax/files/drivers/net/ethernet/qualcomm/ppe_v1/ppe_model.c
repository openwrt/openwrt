// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The registers of the packet engine in memory, for tests on a PC. The model
 * behaves as measured on IPQ8074: the entries of a table share one latch, word
 * 0 fetches and the last word commits, and an engine queues its results and
 * drops the oldest when it is read. It counts what a correct driver never
 * does.
 */

#include <linux/bitfield.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "ppe_model.h"
#include "ppe_queue.h"

/*
 * Words of an entry, where it is more than one: the fields of its union in
 * Qualcomm's switch driver (qca-ssdk, hppe_*_reg.h). The hardware takes an entry
 * with the last of them, whatever the driver believes its length to be.
 */
static const struct {
	u16 tbl;
	u8 words;
} ppe_model_len[] = {
	{ PPE_TBL_XLT_RULE, 3 },
	{ PPE_TBL_XLT_ACTION, 2 },
	{ PPE_TBL_SERVICE, 2 },
	{ PPE_TBL_EG_XLT_RULE, 2 },
	{ PPE_TBL_EG_XLT_ACTION, 2 },
	{ PPE_TBL_EG_L3_IF, 3 },
	{ PPE_TBL_RFDB, 2 },
	{ PPE_TBL_APP_CTRL, 3 },
	{ PPE_TBL_VSI, 2 },
	{ PPE_TBL_MRU_MTU, 2 },
	{ PPE_TBL_PRIO_MAP, 2 },
	{ PPE_TBL_ACL_ACTION, 5 },
	{ PPE_TBL_ACL_RULE, 3 },
	{ PPE_TBL_ACL_MASK, 2 },
	{ PPE_TBL_ACL_METER, 4 },
	{ PPE_TBL_ACL_METER_CREDIT, 2 },
	{ PPE_TBL_PORT_METER, 4 },
	{ PPE_TBL_PORT_METER_CREDIT, 2 },
	{ PPE_TBL_PORT_METER_CNT, 3 },
	{ PPE_TBL_ACL_METER_CNT, 3 },
	{ PPE_TBL_FLOW_CNT, 3 },
	{ PPE_TBL_L3_IF_CNT, 5 },
	{ PPE_TBL_CODE_CNT, 3 },
	{ PPE_TBL_ACL_CNT, 3 },
	{ PPE_TBL_VLAN_CNT, 3 },
	{ PPE_TBL_VSI_CNT, 5 },
	{ PPE_TBL_PORT_TX_DROP_CNT, 3 },
	{ PPE_TBL_VP_TX_DROP_CNT, 3 },
	{ PPE_TBL_EG_VSI_CNT, 3 },
	{ PPE_TBL_PORT_TX_CNT, 3 },
	{ PPE_TBL_VP_TX_CNT, 3 },
	{ PPE_TBL_QUEUE_TX_CNT, 3 },
	{ PPE_TBL_MY_MAC, 2 },
	{ PPE_TBL_L3_PORT, 3 },
	{ PPE_TBL_IN_L3_IF, 2 },
	/* An IPv4 address; other kinds of entries are longer. */
	{ PPE_TBL_HOST_FLAT, 3 },
	{ PPE_TBL_FLOW_FLAT, 5 },
	{ PPE_TBL_NEXTHOP, 4 },
	{ PPE_TBL_L0_CREDIT, 2 },
	{ PPE_TBL_L0_SHAPER, 3 },
	{ PPE_TBL_RING_QUEUE_MAP, 10 },
	{ PPE_TBL_L1_CREDIT, 2 },
	{ PPE_TBL_L1_SHAPER, 3 },
	{ PPE_TBL_PORT_SHAPER, 2 },
	{ PPE_TBL_BM_PORT_FC, 2 },
	{ PPE_TBL_BM_DROP_CNT, 3 },
	{ PPE_TBL_AC_UNI, 4 },
	{ PPE_TBL_AC_MUL, 3 },
	{ PPE_TBL_AC_GRP, 3 },
	{ PPE_TBL_FRAME, 5 },
	{ PPE_TBL_UNI_DROP_CNT, 3 },
	{ PPE_TBL_MUL_DROP_CNT, 3 },
};

static bool ppe_model_in(u32 reg, u32 base, unsigned int words, u32 *word)
{
	if (reg < base || reg >= base + words * sizeof(u32))
		return false;
	*word = (reg - base) / sizeof(u32);

	return true;
}

/*
 * Tables that IPQ8074 and IPQ6018 do not both have, or not with as many entries: those numbers,
 * and the bytes between two entries if they differ. Of qca-ssdk: hppe_*_reg.h and cppe_*_reg.h
 * as they are built for each chip, and the places in adpt_hppe_*.c that ask for the chip. What
 * the driver believes does not count.
 */
static const struct {
	u16 tbl;
	u16 count[2];
	u16 stride[2];
} ppe_model_chips[] = {
	{ PPE_TBL_GMAC_ENABLE, { 6, 5 } },
	{ PPE_TBL_GMAC_SPEED, { 6, 5 } },
	{ PPE_TBL_GMAC_CTRL2, { 6, 5 } },
	{ PPE_TBL_GMAC_DBG_CTRL, { 6, 5 } },
	{ PPE_TBL_GMAC_JUMBO, { 6, 5 } },
	{ PPE_TBL_GMAC_MIB_CTRL, { 6, 5 } },
	{ PPE_TBL_LPBK_ENABLE, { 0, 1 } },
	{ PPE_TBL_LPBK_PPS, { 0, 1 } },
	{ PPE_TBL_XGMAC_TX_CONF, { 2, 1 } },
	{ PPE_TBL_XGMAC_RX_CONF, { 2, 1 } },
	{ PPE_TBL_XGMAC_FILTER, { 2, 1 } },
	{ PPE_TBL_XGMAC_WATCHDOG, { 2, 1 } },
	{ PPE_TBL_XGMAC_TX_FC, { 2, 1 } },
	{ PPE_TBL_XGMAC_RX_FC, { 2, 1 } },
	{ PPE_TBL_PORT_IN_FORWARD, { 8, 0 } },
	{ PPE_TBL_PORT_QOS, { 8, 0 } },
	{ PPE_TBL_PCP_QOS0, { 16, 0 } },
	{ PPE_TBL_PCP_QOS1, { 16, 0 } },
	{ PPE_TBL_FLOW_QOS0, { 32, 0 } },
	{ PPE_TBL_FLOW_QOS1, { 32, 0 } },
	{ PPE_TBL_DSCP_QOS0, { 64, 0 } },
	{ PPE_TBL_DSCP_QOS1, { 64, 0 } },
	{ PPE_TBL_MRU_MTU, { 256, 256 }, { 0x8, 0x10 } },
	{ PPE_TBL_PRIO_MAP, { 0, 2592 } },
	{ PPE_TBL_FLOW_CNT, { 4096, 2048 } },
	{ PPE_TBL_FLOW_FLAT, { 4096, 2048 } },
	{ PPE_TBL_HOST_FLAT, { 6144, 768 } },
	{ PPE_TBL_NEXTHOP, { 2560, 768 } },
};

static bool ppe_model_has(const struct ppe_model *m, const struct ppe_tbl *t, u32 entry)
{
	bool cppe = ppe_model_is_cppe(m);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ppe_model_chips); i++)
		if (ppe_model_chips[i].tbl == t - m->ppe->tbl)
			return entry < ppe_model_chips[i].count[cppe] &&
			       (!ppe_model_chips[i].stride[cppe] ||
				ppe_model_chips[i].stride[cppe] == t->stride);

	return true;
}

static struct ppe_tbl *ppe_model_find(struct ppe_model *m, u32 reg, u32 *entry,
				      u32 *word)
{
	struct ppe_tbl *t;
	u32 off;

	for (t = m->ppe->tbl; t < m->ppe->tbl + PPE_TBL_COUNT; t++) {
		if (reg < t->base || reg >= t->base + t->count * t->stride)
			continue;
		off = (reg - t->base) % t->stride;
		if (off >= max(t->slot, m->words[t - m->ppe->tbl]) * sizeof(u32))
			continue;
		*entry = (reg - t->base) / t->stride;
		*word = off / sizeof(u32);
		return ppe_model_has(m, t, *entry) ? t : NULL;
	}

	return NULL;
}

u32 *ppe_model_entry(struct ppe_model *m, enum ppe_tbl_id id, u32 i)
{
	return m->mem[id] + i * m->words[id];
}

static void ppe_model_post(struct ppe_model *m, struct ppe_model_queue *q,
			   u32 rslt, const u32 *data, unsigned int words)
{
	unsigned int i;

	if (m->lose_ops) {
		m->lose_ops--;
		if (!m->late)
			return;
	}

	i = q->head++ % PPE_MODEL_RESULTS;
	q->e[i].rslt = rslt;
	memset(q->e[i].data, 0, sizeof(q->e[i].data));
	if (data)
		memcpy(q->e[i].data, data, words * sizeof(u32));
	/* A late result comes when the driver has given up on it. */
	q->wait = m->late && !m->lose_ops ? U32_MAX : m->delay;
	if (m->late)
		m->late = false;
}

static u32 ppe_model_result(struct ppe_model *m, struct ppe_model_queue *q)
{
	if (q->head == q->tail)
		return q->last;
	if (q->wait) {
		q->wait--;
		return q->last;
	}
	q->last = q->e[q->tail++ % PPE_MODEL_RESULTS].rslt;

	return q->last;
}

/* The entry of an address in a domain, or as -1 - n the one it would get */
int ppe_model_fdb_slot(struct ppe_model *m, const u32 *key)
{
	int i, empty = -1;

	for (i = 0; i < PPE_FDB_ENTRIES; i++) {
		const u32 *w = m->fdb[i];

		if (!(w[1] & PPE_MODEL_FDB_VALID)) {
			if (empty < 0)
				empty = i;
			continue;
		}
		if (w[0] == key[0] && !((w[1] ^ key[1]) & PPE_MODEL_FDB_KEY))
			return i;
	}

	return empty < 0 ? -PPE_FDB_ENTRIES - 1 : -empty - 1;
}

static bool ppe_model_full(struct ppe_model *m)
{
	if (!m->fail_ops)
		return false;
	m->fail_ops--;

	return true;
}

static void ppe_model_fdb_cmd(struct ppe_model *m, u32 cmd)
{
	u32 rslt = FIELD_GET(PPE_OP_ID, cmd);
	int i = ppe_model_fdb_slot(m, m->reg.fdb);

	switch (FIELD_GET(PPE_OP_TYPE, cmd)) {
	case PPE_OP_ADD:
		if (i < 0)
			i = -i - 1;
		if (ppe_model_full(m) || i == PPE_FDB_ENTRIES)
			rslt |= PPE_RSLT_FAIL;
		else
			memcpy(m->fdb[i], m->reg.fdb, sizeof(m->reg.fdb));
		break;
	case PPE_OP_DEL:
		if (i < 0)
			rslt |= PPE_RSLT_FAIL;
		else
			memset(m->fdb[i], 0, sizeof(m->fdb[i]));
		break;
	case PPE_OP_FDB_FLUSH:
		memset(m->fdb, 0, PPE_FDB_ENTRIES * sizeof(*m->fdb));
		break;
	}

	ppe_model_post(m, &m->fdb_wr, rslt, NULL, 0);
}

static void ppe_model_fdb_rd_cmd(struct ppe_model *m, u32 cmd)
{
	u32 rslt = FIELD_GET(PPE_OP_ID, cmd);
	int i;

	i = cmd & PPE_OP_BY_INDEX ? FIELD_GET(PPE_FDB_OP_INDEX, cmd) :
				    ppe_model_fdb_slot(m, m->reg.fdb_rd);

	ppe_model_post(m, &m->fdb_rd, rslt, i < 0 ? NULL : m->fdb[i],
		       PPE_WORDS_fdb);
}

/**
 * ppe_model_flow_group() - which eight entries a hash finds for a flow
 * @m: the model
 * @e: the flow. An IPv4 address is the last word of @e->daddr.
 * @hash: 0 for CRC10, 1 for XOR, as qca-ssdk names them in fal_flow.h
 *
 * Worked out from the entries that an IPQ8074 gave to random flows, more than 2700 of IPv4 and
 * 1400 of IPv6 with each setting: all of them fit. The polynomial is
 * x^10 + x^9 + x^5 + x^4 + x + 1. What the CRC begins with is not known, only what that comes to
 * in the end. That of an IPQ6018 is assumed to be the same, without the bits that its smaller
 * table has no room for.
 *
 * Return: the number of the group.
 */
unsigned int ppe_model_flow_group(const struct ppe_model *m, const struct ppe_flow6 *e,
				  unsigned int hash)
{
	const unsigned int groups = m->ppe->tbl[PPE_TBL_FLOW_FLAT].count / 8;
	const unsigned int end = e->v6 ? 128 : 32;
	const struct {
		u32 val;
		u16 at;
	} part[] = {
		{ e->host, 64 }, { e->daddr[0], 96 }, { e->v6 ? e->daddr[1] : 0, 128 },
		{ e->v6 ? e->daddr[2] : 0, 160 }, { e->v6 ? e->daddr[3] : 0, 192 },
		{ e->proto, 96 + end }, { hash && e->v6, 102 + end }, { e->sport, 144 + end },
		{ e->dport, 160 + end },
	};
	DECLARE_BITMAP(key, 320) = {};
	unsigned int i, k, sum = 0;

	for (i = 0; i < ARRAY_SIZE(part); i++)
		for (k = 0; k < 32; k++)
			if (part[i].val & BIT(k))
				__set_bit(part[i].at + k, key);
	if (hash) {
		for_each_set_bit(i, key, 320)
			sum ^= BIT(i % 10);
		return sum % groups;
	}

	sum = 0;
	for (i = 320; i--; )
		sum = (sum << 1 ^ ((sum >> 9 ^ test_bit(i, key)) & 1 ? 0x233 : 0)) & 0x3ff;

	return (sum ^ (e->v6 ? 0x1fe : 0x1cd)) % groups;
}

/* The flow in the form for both versions */
static void ppe_model_flow_key(const u32 *flow, struct ppe_flow6 *e)
{
	struct ppe_flow4 e4;

	ppe_unpack_flow6(flow, e);
	if (e->v6)
		return;
	ppe_unpack_flow4(flow, &e4);
	e->daddr[0] = e4.daddr;
	e->sport = e4.sport;
	e->dport = e4.dport;
}

/*
 * The entry that a new flow gets, or -1. Each hash has one half of its group. The dumps have
 * 1644 entries in the first half and 1270 in the second, as if the one with more room is
 * taken, and the first of two alike.
 */
static int ppe_model_flow_place(struct ppe_model *m, const u32 *flow, u16 host)
{
	unsigned int flows = m->ppe->tbl[PPE_TBL_FLOW_FLAT].count;
	u32 ctrl = *ppe_model_entry(m, PPE_TBL_FLOW_CTRL0, 0);
	unsigned int hash[] = { ctrl >> 1 & 3, ctrl >> 3 & 3 };
	unsigned int h, i, first, room, most = 0;
	struct ppe_flow6 e;
	int at = -1, slot = -1;

	ppe_model_flow_key(flow, &e);
	e.host = host;
	for (i = 0; m->flow_any && i < flows; i += 1 + e.v6)
		if (!(m->flow[i][0] & BIT(0)) && !(m->flow[i + e.v6][0] & BIT(0)))
			return i;
	for (h = 0; !m->flow_any && h < 2; h++) {
		first = 8 * ppe_model_flow_group(m, &e, hash[h]) + 4 * h;
		for (i = 4, room = 0; i; ) {
			i -= 1 + e.v6;
			if (!(m->flow[first + i][0] & BIT(0)) &&
			    !(m->flow[first + i + e.v6][0] & BIT(0))) {
				room++;
				at = first + i;
			}
		}
		if (room > most) {
			most = room;
			slot = at;
		}
	}

	return slot;
}

/* The slot of a source, or as -1 - n the one it would get */
int ppe_model_host_slot(struct ppe_model *m, bool v6, const u32 *host)
{
	unsigned int hosts = m->ppe->tbl[PPE_TBL_HOST_FLAT].count, i;
	int empty = -1 - hosts;

	for (i = 0; i < hosts; i++) {
		if (m->host[i][0] == host[0] &&
		    !memcmp(m->host[i], host,
			    (v6 ? PPE_WORDS_host6 : PPE_WORDS_host4) * sizeof(u32)))
			return i;
		if (empty == -1 - (int)hosts && !(m->host[i][0] & BIT(0)))
			empty = -1 - (int)i;
	}

	return empty;
}

static bool ppe_model_flow_same(const u32 *a, const u32 *b, u16 host)
{
	struct ppe_flow6 x, y;

	/* Most are of another source. */
	if (FIELD_GET(GENMASK(15, 3), a[0]) != host)
		return false;

	/* The address comes after everything an IPv4 flow has. */
	ppe_unpack_flow6(a, &x);
	ppe_unpack_flow6(b, &y);
	if (x.v6 != y.v6 || x.proto != y.proto || x.host != host ||
	    x.src_if_valid != y.src_if_valid || x.src_if != y.src_if ||
	    x.sport != y.sport || x.dport != y.dport)
		return false;
	if (x.v6)
		return !memcmp(x.daddr, y.daddr, sizeof(x.daddr));

	return FIELD_GET(GENMASK(31, 12), a[2]) == FIELD_GET(GENMASK(31, 12), b[2]) &&
	       FIELD_GET(GENMASK(11, 0), a[3]) == FIELD_GET(GENMASK(11, 0), b[3]);
}

static void ppe_model_flow_cmd(struct ppe_model *m, u32 cmd)
{
	unsigned int flows = m->ppe->tbl[PPE_TBL_FLOW_FLAT].count;
	unsigned int hosts = m->ppe->tbl[PPE_TBL_HOST_FLAT].count;
	u32 rslt = FIELD_GET(PPE_OP_ID, cmd) | FIELD_PREP(PPE_FLOW_RSLT_COUNT, 1);
	bool v6 = m->reg.flow[0] & BIT(1);
	bool add = FIELD_GET(PPE_OP_TYPE, cmd) == PPE_OP_ADD;
	int slot = -1, host = -1, i;

	if (cmd & PPE_OP_BY_INDEX) {
		slot = FIELD_GET(PPE_FLOW_OP_INDEX, cmd);
		if (!(m->flow[slot][0] & BIT(0)))
			slot = -1;
		goto run;
	}

	host = ppe_model_host_slot(m, v6, m->reg.host);
	if (host < 0 && add && -1 - host < hosts)
		host = -1 - host;
	for (i = 0; host >= 0 && i < flows; i++)
		if ((m->flow[i][0] & BIT(0)) &&
		    ppe_model_flow_same(m->flow[i], m->reg.flow, host)) {
			slot = i;
			break;
		}

run:
	switch (FIELD_GET(PPE_OP_TYPE, cmd)) {
	case PPE_OP_ADD:
		if (slot < 0 && host >= 0)
			slot = ppe_model_flow_place(m, m->reg.flow, host);
		/* The source of a flow that gets no entry does not stay either. */
		if (ppe_model_full(m) || slot < 0 || host < 0) {
			slot = -1;
			break;
		}
		memcpy(m->host[host], m->reg.host, sizeof(m->reg.host));
		memcpy(m->flow[slot], m->reg.flow, sizeof(m->reg.flow));
		FIELD_MODIFY(GENMASK(15, 3), &m->flow[slot][0], host);
		if (v6)
			memcpy(m->flow[slot + 1], m->flow[slot],
			       sizeof(m->reg.flow));
		break;
	case PPE_OP_DEL:
		if (slot < 0)
			break;
		v6 = m->flow[slot][0] & BIT(1);
		if (v6)
			slot &= ~1;
		memset(m->flow[slot], 0, (1 + v6) * sizeof(*m->flow));
		break;
	}

	if (slot < 0)
		rslt |= PPE_RSLT_FAIL;
	else
		rslt |= FIELD_PREP(PPE_FLOW_RSLT_INDEX, slot);
	ppe_model_post(m, &m->flow_wr, rslt, NULL, 0);
}

static void ppe_model_flow_rd_cmd(struct ppe_model *m, u32 cmd)
{
	u32 rslt = FIELD_GET(PPE_OP_ID, cmd) | FIELD_PREP(PPE_FLOW_RSLT_COUNT, 1);
	u32 i = FIELD_GET(PPE_FLOW_OP_INDEX, cmd);

	if (!(m->flow[i][0] & BIT(0)))
		rslt |= PPE_RSLT_FAIL;
	ppe_model_post(m, &m->flow_rd, rslt, m->flow[i], PPE_WORDS_flow6);
}

static void ppe_model_host_cmd(struct ppe_model *m, u32 cmd)
{
	u32 rslt = FIELD_GET(PPE_OP_ID, cmd) | FIELD_PREP(PPE_HOST_RSLT_COUNT, 1);
	u32 i = FIELD_GET(PPE_HOST_OP_INDEX, cmd);
	int slot;

	if (FIELD_GET(PPE_OP_TYPE, cmd) == PPE_OP_ADD) {
		/* The kind of a source is above its valid bit, 2 for IPv6. */
		slot = ppe_model_host_slot(m, (m->reg.host_op[0] >> 1 & 3) == 2, m->reg.host_op);
		if (slot < 0)
			slot = -1 - slot;
		if (ppe_model_full(m) || slot == m->ppe->tbl[PPE_TBL_HOST_FLAT].count) {
			rslt |= PPE_RSLT_FAIL;
		} else {
			memcpy(m->host[slot], m->reg.host_op, sizeof(m->reg.host_op));
			rslt |= FIELD_PREP(GENMASK(17, 5), slot);
		}
	} else if (m->host[i][0] & BIT(0)) {
		memset(m->host[i], 0, sizeof(m->host[i]));
	} else {
		rslt |= PPE_RSLT_FAIL;
	}
	ppe_model_post(m, &m->host_wr, rslt, NULL, 0);
}

static bool ppe_model_engine_write(struct ppe_model *m, u32 reg, u32 val)
{
	u32 i;

	if (ppe_model_in(reg, PPE_FDB_OP_DATA, PPE_WORDS_fdb, &i))
		m->reg.fdb[i] = val;
	else if (ppe_model_in(reg, PPE_FDB_RD_OP_DATA, PPE_WORDS_fdb, &i))
		m->reg.fdb_rd[i] = val;
	else if (ppe_model_in(reg, PPE_FLOW_OP_DATA, PPE_WORDS_flow6, &i))
		m->reg.flow[i] = val;
	else if (ppe_model_in(reg, PPE_FLOW_HOST_OP_DATA, PPE_WORDS_host6, &i))
		m->reg.host[i] = val;
	else if (ppe_model_in(reg, PPE_HOST_OP_DATA, PPE_WORDS_host6, &i))
		m->reg.host_op[i] = val;
	else if (reg == PPE_FDB_OP)
		ppe_model_fdb_cmd(m, val);
	else if (reg == PPE_FDB_RD_OP)
		ppe_model_fdb_rd_cmd(m, val);
	else if (reg == PPE_FLOW_OP)
		ppe_model_flow_cmd(m, val);
	else if (reg == PPE_FLOW_RD_OP)
		ppe_model_flow_rd_cmd(m, val);
	else if (reg == PPE_HOST_OP)
		ppe_model_host_cmd(m, val);
	else if (reg != PPE_FLOW_HOST_OP)
		return false;

	return true;
}

static bool ppe_model_is_mib(struct ppe_model *m, u32 reg)
{
	const struct ppe_soc *soc = m->ppe->soc;
	unsigned int port;

	for (port = 1; port <= soc->gmacs; port++) {
		if (reg >= PPE_GMAC_MIB(port, 0x40) &&
		    reg <= PPE_GMAC_MIB(port, 0xf0))
			return true;
		if (port >= 5 && port < 5 + soc->xgmacs &&
		    reg >= PPE_XGMAC_MIB(port, 0x814) &&
		    reg <= PPE_XGMAC_MIB(port, 0x9a8))
			return true;
	}

	return false;
}

/* Set a counter of a MAC. */
void ppe_model_poke(struct ppe_model *m, u32 reg, u32 val)
{
	WARN_ON(!ppe_model_is_mib(m, reg));
	WRITE_ONCE(m->mib[reg / 4], val);
}

static void ppe_model_flush(struct ppe_model *m, u32 val)
{
	unsigned int queue = FIELD_GET(PPE_FLUSH_QUEUE, val);
	bool gated = *ppe_model_entry(m, PPE_TBL_CLK_GATE, 0) & PPE_CLK_GATE_QM;
	bool open = !*ppe_model_entry(m, PPE_TBL_ENQ_DIS, queue);
	u32 port = *ppe_model_entry(m, PPE_TBL_L0_PORT_MAP, queue);

	m->flushes++;
	if (gated || open || port != FIELD_GET(PPE_FLUSH_PORT, val))
		m->flush_bad++;

	/*
	 * The driver limits the time and not the reads, so that a guest that
	 * stands still may leave it only one more.
	 */
	m->flush = val;
	m->flush_wait = !!m->delay;
	if (m->flush_lose) {
		m->flush_lose--;
		m->flush_wait = U32_MAX;
	}
	if (queue < PPE_UCAST_QUEUES)
		ppe_model_queue_empty(m, queue);
}

static u32 ppe_model_flush_read(struct ppe_model *m)
{
	if (m->flush_wait) {
		if (m->flush_wait != U32_MAX)
			m->flush_wait--;
		return m->flush;
	}
	m->flush &= ~PPE_FLUSH_BUSY;
	if (m->flush_fail)
		m->flush_fail--;
	else
		m->flush |= PPE_FLUSH_OK;

	return m->flush;
}

/*
 * Registers that are not 0 after a reset: their defaults in Qualcomm's switch
 * driver (qca-ssdk, hppe_*_reg.h). @own are bits this driver has a value of its
 * own for: sizes, cycles of its clock, the pauses that were negotiated, and what
 * that driver changes too.
 */
static const struct {
	u16 tbl;
	u32 val;
	u32 own;
} ppe_model_rst[] = {
	{ PPE_TBL_CLK_GATE, 0xffffffff, BIT(4) },
	{ PPE_TBL_LPI_TIMER, 0x01000020 },
	{ PPE_TBL_LPI_1US, 0x00000177, ~0 },
	{ PPE_TBL_GMAC_ENABLE, 0x00000010, BIT(4) },
	{ PPE_TBL_GMAC_CTRL2, 0x0c271c40, GENMASK(27, 24) | GENMASK(21, 8) | BIT(6) },
	{ PPE_TBL_GMAC_DBG_CTRL, 0x80701040, GENMASK(15, 8) },
	{ PPE_TBL_GMAC_JUMBO, 0x0000271c, ~0 },
	{ PPE_TBL_XGMAC_TX_CONF, 0x04000000 },
	{ PPE_TBL_XGMAC_TX_FC, 0x00000002, BIT(1) },
	{ PPE_TBL_XGMAC_RX_FC, 0x0000080e },
	{ PPE_TBL_PRX_TDM_CTRL, 0x80000050, GENMASK(7, 0) },
	{ PPE_TBL_EG_VSI_TAG, 0x0000aaaa, ~0 },
	{ PPE_TBL_PORT_EG_VLAN, 0x00000034, BIT(5) },
	{ PPE_TBL_L2_GLOBAL, 0x000000c0 },
	{ PPE_TBL_CST_STATE, 0x00000003, ~0 },
	{ PPE_TBL_PORT_BRIDGE, 0x0002ff09, GENMASK(15, 8) | GENMASK(5, 0) },
	{ PPE_TBL_MC_MTU, 0x000005ea, ~0 },
	{ PPE_TBL_TM_TDM_DEPTH, 0x00000028, ~0 },
	{ PPE_TBL_SHP_SLOT_L0, 0x0000012c, ~0 },
	{ PPE_TBL_SHP_SLOT_L1, 0x00000040, ~0 },
	{ PPE_TBL_SHP_SLOT_PORT, 0x00000008, ~0 },
	{ PPE_TBL_QUEUE_HEAD, PPE_QUEUE_EMPTY },
};

/* Bits of a reset that writing @val takes away */
static u32 ppe_model_lost(u32 tbl, u32 val)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ppe_model_rst); i++)
		if (ppe_model_rst[i].tbl == tbl)
			return ppe_model_rst[i].val & ~val & ~ppe_model_rst[i].own;

	return 0;
}

static void ppe_model_store(struct ppe_model *m, u32 reg, u32 val)
{
	struct ppe_model_latch *l;
	struct ppe_tbl *t;
	u32 entry, word;
	u8 words;

	guard(spinlock_irqsave)(&m->lock);
	m->writes++;

	if (ppe_model_engine_write(m, reg, val) ||
	    ppe_model_edma_write(m, reg, val))
		return;
	if (reg == PPE_QM_FLUSH) {
		ppe_model_flush(m, val);
		return;
	}

	t = ppe_model_find(m, reg, &entry, &word);
	if (!t) {
		m->unknown++;
		return;
	}

	l = &m->wr[t - m->ppe->tbl];
	if (word != l->next || (word && entry != l->entry))
		m->torn++;
	l->entry = entry;
	l->next = (word + 1) % t->slot;
	words = m->words[t - m->ppe->tbl];
	if (word < words)
		l->w[word] = val;
	if (word != words - 1)
		return;

	if (!m->filled)
		m->cleared[t - m->ppe->tbl] |= ppe_model_lost(t - m->ppe->tbl,
							      l->w[0]);
	/*
	 * Seen on an IPQ8074: a queue in which something waits stops with all others
	 * of its node if its guaranteed part goes to another list.
	 */
	if (t - m->ppe->tbl == PPE_TBL_L0_FLOW_MAP &&
	    (*ppe_model_entry(m, PPE_TBL_L0_FLOW_MAP, entry) ^ l->w[0]) & PPE_L0_C_PRIO &&
	    entry < PPE_UCAST_QUEUES && *ppe_model_entry(m, PPE_TBL_AC_UNI_CNT, entry))
		m->sched_bad++;
	/* A frame that comes now would get half of each. */
	if (t - m->ppe->tbl == PPE_TBL_XLT_ACTION && !m->filled &&
	    *ppe_model_entry(m, PPE_TBL_XLT_RULE, entry) & BIT(0) &&
	    memcmp(ppe_model_entry(m, PPE_TBL_XLT_ACTION, entry), l->w,
		   words * sizeof(u32)))
		m->rule_bad++;
	/* A flow takes over what is written with the last word, as read back. */
	memcpy(t - m->ppe->tbl == PPE_TBL_FLOW_FLAT ? m->flow[entry] :
	       ppe_model_entry(m, t - m->ppe->tbl, entry), l->w,
	       words * sizeof(u32));
	if (ppe_model_lists(t - m->ppe->tbl) &&
	    !ppe_model_list_ok(m, t - m->ppe->tbl, entry))
		m->sched_bad++;
}

void ppe_model_write(struct ppe_model *m, u32 reg, u32 val)
{
	ppe_model_store(m, reg, val);
	/* What the host has sent into the switch goes its way. */
	if (!skb_queue_empty_lockless(&m->again) || READ_ONCE(m->given))
		ppe_model_queues_run(m);
	if (m->wrote)
		m->wrote(m->wrote_arg, reg);
}

static bool ppe_model_engine_read(struct ppe_model *m, u32 reg, u32 *val)
{
	struct ppe_model_queue *q;
	u32 i;

	if (ppe_model_in(reg, PPE_FDB_RD_RSLT_DATA, PPE_WORDS_fdb, &i)) {
		q = &m->fdb_rd;
		*val = q->e[q->tail % PPE_MODEL_RESULTS].data[i];
	} else if (ppe_model_in(reg, PPE_FLOW_RD_RSLT_DATA, PPE_WORDS_flow6, &i)) {
		/* These stay until the next result. */
		q = &m->flow_rd;
		*val = q->e[(q->tail - 1) % PPE_MODEL_RESULTS].data[i];
	} else if (reg == PPE_FDB_RSLT) {
		*val = ppe_model_result(m, &m->fdb_wr);
	} else if (reg == PPE_FDB_RD_RSLT) {
		*val = ppe_model_result(m, &m->fdb_rd);
	} else if (reg == PPE_FLOW_RSLT) {
		*val = ppe_model_result(m, &m->flow_wr);
	} else if (reg == PPE_FLOW_RD_RSLT) {
		*val = ppe_model_result(m, &m->flow_rd);
	} else if (reg == PPE_HOST_RSLT) {
		*val = ppe_model_result(m, &m->host_wr);
	} else {
		return false;
	}

	return true;
}

u32 ppe_model_read(struct ppe_model *m, u32 reg)
{
	/* What it needs is there when it is. */
	bool (*peek)(void *arg, u32 reg, u32 *val) = smp_load_acquire(&m->peek);
	struct ppe_model_latch *l;
	struct ppe_tbl *t;
	u32 entry, word, val;

	if (peek && peek(m->peek_arg, reg, &val))
		return val;

	guard(spinlock_irqsave)(&m->lock);

	if (ppe_model_engine_read(m, reg, &val) ||
	    ppe_model_edma_read(m, reg, &val))
		return val;
	if (reg == PPE_QM_FLUSH)
		return ppe_model_flush_read(m);
	/* SWITCH_ID of Qualcomm's qca-ssdk: the chip above its revision */
	if (reg == 0)
		return m->id;
	if (ppe_model_is_mib(m, reg))
		return m->mib[reg / 4];
	if (reg >= PPE_L0_LISTS(0) && reg < PPE_L0_LISTS(m->ppe->tbl[PPE_TBL_AC_UNI_CNT].count)) {
		entry = (reg - PPE_L0_LISTS(0)) / 0x10;
		return *ppe_model_entry(m, PPE_TBL_AC_UNI_CNT, entry) && m->lost != entry;
	}

	t = ppe_model_find(m, reg, &entry, &word);
	if (!t || word >= m->words[t - m->ppe->tbl]) {
		m->unknown++;
		return 0;
	}

	l = &m->rd[t - m->ppe->tbl];
	if (!word) {
		const u32 *w = ppe_model_entry(m, t - m->ppe->tbl, entry);

		if (t - m->ppe->tbl == PPE_TBL_AC_GRP_CNT && entry < ARRAY_SIZE(m->looks))
			m->looks[entry]++;

		if (t - m->ppe->tbl == PPE_TBL_FLOW_FLAT)
			w = m->flow[entry];
		else if (t - m->ppe->tbl == PPE_TBL_HOST_FLAT)
			w = m->host[entry];
		else if (t - m->ppe->tbl == PPE_TBL_LEARNED)
			*ppe_model_entry(m, PPE_TBL_LEARNED, entry) =
				ppe_model_learned(m, ppe_model_source(m, entry));
		memcpy(l->w, w, m->words[t - m->ppe->tbl] * sizeof(u32));
		l->entry = entry;
	} else if (entry != l->entry || word != l->next) {
		m->torn++;
	}
	l->next = word + 1;
	if (t - m->ppe->tbl != PPE_TBL_FLOW_CNT)
		return l->w[word];

	val = ppe_model_entry(m, PPE_TBL_FLOW_CNT, entry)[word];
	if (m->between[word])
		ppe_model_flow_count(m, entry, m->between[word]);

	return val;
}

/*
 * What a reset of the block leaves: empty engines, and in the tables their
 * defaults, or @fill to have something of it everywhere.
 */
void ppe_model_reset(struct ppe_model *m, u8 fill)
{
	unsigned int i, j;

	guard(spinlock_irqsave)(&m->lock);

	for (i = 0; i < PPE_TBL_COUNT; i++)
		if (m->mem[i])
			memset(m->mem[i], fill, m->ppe->tbl[i].count *
			       m->words[i] * sizeof(u32));
	m->filled = fill;
	for (i = 0; !fill && i < ARRAY_SIZE(ppe_model_rst); i++)
		for (j = 0; j < m->ppe->tbl[ppe_model_rst[i].tbl].count; j++)
			*ppe_model_entry(m, ppe_model_rst[i].tbl, j) =
				ppe_model_rst[i].val;
	memset(m->wr, 0, sizeof(m->wr));
	memset(m->rd, 0, sizeof(m->rd));
	memset(m->fdb, 0, PPE_FDB_ENTRIES * sizeof(*m->fdb));
	memset(m->flow, 0, m->ppe->tbl[PPE_TBL_FLOW_FLAT].count *
	       sizeof(*m->flow));
	memset(m->host, 0, m->ppe->tbl[PPE_TBL_HOST_FLAT].count *
	       sizeof(*m->host));
	memset(&m->fdb_wr, 0, sizeof(m->fdb_wr));
	memset(&m->fdb_rd, 0, sizeof(m->fdb_rd));
	memset(&m->flow_wr, 0, sizeof(m->flow_wr));
	memset(&m->flow_rd, 0, sizeof(m->flow_rd));
	memset(&m->host_wr, 0, sizeof(m->host_wr));
	memset(m->metered, 0, sizeof(m->metered));
	memset(m->rule_metered, 0, sizeof(m->rule_metered));
	__skb_queue_purge(&m->wait);
}

/* The tables of @ppe are set up already. */
struct ppe_model *ppe_model_create(struct ppe *ppe)
{
	struct ppe_model *m;
	int i;

	m = kzalloc_obj(*m);
	if (!m)
		return NULL;
	m->ppe = ppe;
	spin_lock_init(&m->lock);
	m->lost = -1;
	__skb_queue_head_init(&m->wait);
	__skb_queue_head_init(&m->again);
	__skb_queue_head_init(&m->copies);
	if (ppe_model_edma_create(m))
		goto err;

	memset(m->words, 1, sizeof(m->words));
	for (i = 0; i < ARRAY_SIZE(ppe_model_len); i++)
		m->words[ppe_model_len[i].tbl] = ppe_model_len[i].words;
	for (i = 0; i < PPE_TBL_COUNT; i++) {
		if (!ppe->tbl[i].count)
			continue;
		m->mem[i] = kvcalloc(ppe->tbl[i].count * m->words[i],
				     sizeof(u32), GFP_KERNEL);
		if (!m->mem[i])
			goto err;
	}

	m->mib = kvcalloc(PPE_XGMAC_MIB(7, 0) / 4, sizeof(*m->mib), GFP_KERNEL);
	m->fdb = kvcalloc(PPE_FDB_ENTRIES, sizeof(*m->fdb), GFP_KERNEL);
	m->flow = kvcalloc(ppe->tbl[PPE_TBL_FLOW_FLAT].count, sizeof(*m->flow),
			   GFP_KERNEL);
	m->host = kvcalloc(ppe->tbl[PPE_TBL_HOST_FLAT].count, sizeof(*m->host),
			   GFP_KERNEL);
	if (!m->mib || !m->fdb || !m->flow || !m->host)
		goto err;
	ppe_model_reset(m, 0);

	return m;

err:
	ppe_model_destroy(m);

	return NULL;
}

void ppe_model_destroy(struct ppe_model *m)
{
	int i;

	for (i = 0; i < PPE_TBL_COUNT; i++)
		kvfree(m->mem[i]);
	kvfree(m->fdb);
	kvfree(m->flow);
	kvfree(m->host);
	kvfree(m->mib);
	__skb_queue_purge(&m->wait);
	__skb_queue_purge(&m->again);
	__skb_queue_purge(&m->copies);
	ppe_model_edma_destroy(m);
	kfree(m);
}
