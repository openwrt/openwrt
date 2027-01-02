// SPDX-License-Identifier: GPL-2.0-or-later OR MIT
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */
/* Routed and NAT flow offload for the Qualcomm PPE.
 *
 * The PPE matches a packet's 5-tuple against a hashed flow table and, on a hit,
 * forwards it in hardware. The key is split across two tables: the flow entry
 * carries the destination address, the L4 ports and the protocol, while the
 * source address lives in the host table and the flow entry only references its
 * index. Which of the two addresses goes where when a packet is looked up is
 * a per-direction hardware choice (PPE_FLOW_KEY_SEL); every entry is staged
 * the same way here, and the one direction group that looks up with the
 * opposite orientation - WAN-to-LAN, where tunnel-terminated ingress lands -
 * gets its KEY_SEL flipped to match in ppe_flow_init().
 *
 * Entries are placed by the hardware hash rather than by the driver: an add
 * stages the entry in the op registers, and the hardware picks the slot, writes
 * the host index into the entry itself, and reports both back.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/qca_edma.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>
#include <net/tcp.h>

#include "qca_ppe.h"

#define PPE_FLOW_OP_RETRIES	1000

/* The result register reports how many results are queued and a read pops one,
 * so the value has to be captured on the poll that sees it, not re-read after.
 */
static int ppe_flow_op_wait(struct qca_ppe_priv *priv, u32 rslt_reg,
			    u32 cmd_id, u32 *rslt)
{
	u32 val;
	int i;

	for (i = 0; i < PPE_FLOW_OP_RETRIES; i++) {
		regmap_read(priv->regmap, rslt_reg, &val);
		if (FIELD_GET(PPE_FLOW_RSLT_VALID_CNT, val) &&
		    FIELD_GET(PPE_FLOW_RSLT_CMD_ID, val) == cmd_id) {
			*rslt = val;
			return 0;
		}
		udelay(1);
	}

	return -ETIMEDOUT;
}

static u32 ppe_flow_next_cmd_id(struct qca_ppe_priv *priv)
{
	priv->flow_cmd_id = (priv->flow_cmd_id + 1) & PPE_FLOW_RSLT_CMD_ID;

	return priv->flow_cmd_id;
}

/* Add, delete or look up one flow entry by key. @host carries the source
 * address half of the key and is staged alongside, so that an add creates both
 * halves and binds them in one command. On success @index and @host_index name
 * the slots the hardware chose.
 */
int ppe_flow_op(struct qca_ppe_priv *priv, u32 op_type,
		const u32 *entry, int nentry, const u32 *host, int nhost,
		u32 *index, u32 *host_index)
{
	u32 cmd_id, rslt, val;
	int ret, i;

	lockdep_assert_held(&priv->flow_lock);

	for (i = 0; i < nhost; i++)
		regmap_write(priv->regmap, PPE_FLOW_HOST_TBL_OP_DATA(i),
			     host[i]);
	regmap_write(priv->regmap, PPE_FLOW_HOST_TBL_OP,
		     FIELD_PREP(PPE_FLOW_HOST_OP_HASH_BLOCK,
				PPE_FLOW_HASH_BLOCKS));

	for (i = 0; i < nentry; i++)
		regmap_write(priv->regmap, PPE_FLOW_TBL_OP_DATA(i), entry[i]);

	cmd_id = ppe_flow_next_cmd_id(priv);
	regmap_write(priv->regmap, PPE_FLOW_TBL_OP,
		     FIELD_PREP(PPE_FLOW_OP_CMD_ID, cmd_id) |
		     FIELD_PREP(PPE_FLOW_OP_TYPE, op_type) |
		     FIELD_PREP(PPE_FLOW_OP_HASH_BLOCK, PPE_FLOW_HASH_BLOCKS) |
		     PPE_FLOW_OP_HOST_EN);

	ret = ppe_flow_op_wait(priv, PPE_FLOW_TBL_OP_RSLT, cmd_id, &rslt);
	if (ret)
		return ret;

	if (rslt & PPE_FLOW_RSLT_FAIL)
		return -ENOENT;

	if (index)
		*index = FIELD_GET(PPE_FLOW_RSLT_ENTRY_IDX, rslt);

	/* The host result register is a queue that fills on its own schedule,
	 * so it may not yet - or no longer - hold this command's result. What
	 * binds the flow to its host entry is the host index the hardware
	 * wrote into the flow entry itself; read it from there.
	 */
	if (index && host_index) {
		regmap_read(priv->regmap, PPE_IN_FLOW_TBL(*index), &val);
		*host_index = ppe_entry_get(&val, PPE_FLOW_E_HOST_IDX_OFF,
					    PPE_FLOW_E_HOST_IDX_LEN);
	}

	return 0;
}

/* Read one entry back by index. An IPv6 entry spans two of the flat table's
 * slots and the hardware distributes its words across them, so the flat mapping
 * cannot be used to read an entry of either family with one layout — the op
 * engine returns the words as they were staged.
 */
int ppe_flow_entry_read(struct qca_ppe_priv *priv, u32 index, u32 *words,
			int nwords)
{
	u32 cmd_id, rslt;
	int ret, i;

	lockdep_assert_held(&priv->flow_lock);

	cmd_id = ppe_flow_next_cmd_id(priv);
	regmap_write(priv->regmap, PPE_FLOW_TBL_RD_OP,
		     FIELD_PREP(PPE_FLOW_OP_CMD_ID, cmd_id) |
		     FIELD_PREP(PPE_FLOW_OP_TYPE, PPE_TBL_OP_GET) |
		     FIELD_PREP(PPE_FLOW_OP_HASH_BLOCK, PPE_FLOW_HASH_BLOCKS) |
		     PPE_FLOW_OP_INDEX_MODE |
		     FIELD_PREP(PPE_FLOW_OP_ENTRY_IDX, index));

	ret = ppe_flow_op_wait(priv, PPE_FLOW_TBL_RD_OP_RSLT, cmd_id, &rslt);
	if (ret)
		return ret;

	if (rslt & PPE_FLOW_RSLT_FAIL)
		return -ENOENT;

	for (i = 0; i < nwords; i++)
		regmap_read(priv->regmap, PPE_FLOW_TBL_RD_RSLT_DATA(i),
			    &words[i]);

	return 0;
}

/* Delete one flow entry by the index the hardware assigned it, so the key does
 * not have to be kept and restaged just to remove it.
 */
int ppe_flow_entry_delete(struct qca_ppe_priv *priv, u32 index)
{
	u32 cmd_id, rslt;
	int ret;

	lockdep_assert_held(&priv->flow_lock);

	cmd_id = ppe_flow_next_cmd_id(priv);
	regmap_write(priv->regmap, PPE_FLOW_TBL_OP,
		     FIELD_PREP(PPE_FLOW_OP_CMD_ID, cmd_id) |
		     FIELD_PREP(PPE_FLOW_OP_TYPE, PPE_TBL_OP_DEL) |
		     FIELD_PREP(PPE_FLOW_OP_HASH_BLOCK, PPE_FLOW_HASH_BLOCKS) |
		     PPE_FLOW_OP_INDEX_MODE |
		     FIELD_PREP(PPE_FLOW_OP_ENTRY_IDX, index));

	ret = ppe_flow_op_wait(priv, PPE_FLOW_TBL_OP_RSLT, cmd_id, &rslt);
	if (ret)
		return ret;

	return (rslt & PPE_FLOW_RSLT_FAIL) ? -ENOENT : 0;
}

/* A host entry is visible in the flat mapping but a valid one cannot be cleared
 * by writing zeroes there, so removal goes through the host op engine.
 */
int ppe_host_del(struct qca_ppe_priv *priv, u32 index)
{
	u32 cmd_id, val;
	int i;

	lockdep_assert_held(&priv->flow_lock);

	cmd_id = ppe_flow_next_cmd_id(priv);
	regmap_write(priv->regmap, PPE_HOST_TBL_OP,
		     FIELD_PREP(PPE_HOST_OP_CMD_ID, cmd_id) |
		     FIELD_PREP(PPE_HOST_OP_TYPE, PPE_TBL_OP_DEL) |
		     FIELD_PREP(PPE_HOST_OP_HASH_BLOCK, PPE_FLOW_HASH_BLOCKS) |
		     PPE_HOST_OP_INDEX_MODE |
		     FIELD_PREP(PPE_HOST_OP_ENTRY_IDX, index));

	for (i = 0; i < PPE_FLOW_OP_RETRIES; i++) {
		regmap_read(priv->regmap, PPE_HOST_TBL_OP_RSLT, &val);
		if (FIELD_GET(PPE_HOST_RSLT_VALID_CNT, val) &&
		    FIELD_GET(PPE_HOST_RSLT_CMD_ID, val) == cmd_id)
			return (val & PPE_HOST_RSLT_FAIL) ? -ENOENT : 0;
		udelay(1);
	}

	return -ETIMEDOUT;
}

void ppe_flow_counter_read(struct qca_ppe_priv *priv, u32 index, u64 *packets,
			   u64 *bytes)
{
	u32 lo, hi, hi2;

	regmap_read(priv->regmap, PPE_IN_FLOW_CNT_TBL(index), &lo);
	*packets = lo;

	/* 40-bit byte counter. Re-read on a carry between the two halves so a
	 * count crossing the low word's boundary is not torn by 1 << 32.
	 */
	regmap_read(priv->regmap, PPE_IN_FLOW_CNT_TBL(index) + 8, &hi);
	do {
		hi2 = hi;
		regmap_read(priv->regmap, PPE_IN_FLOW_CNT_TBL(index) + 4, &lo);
		regmap_read(priv->regmap, PPE_IN_FLOW_CNT_TBL(index) + 8, &hi);
	} while (hi != hi2);
	*bytes = lo | ((u64)FIELD_GET(PPE_FLOW_CNT_BYTES_HI, hi) << 32);
}

/* Deleting an entry does not reset its counter, so a slot has to be cleared
 * when it is handed to a new flow rather than when the old one goes away.
 */
void ppe_flow_counter_clear(struct qca_ppe_priv *priv, u32 index)
{
	int i;

	for (i = 0; i < PPE_FLOW_CNT_WORDS; i++)
		regmap_write(priv->regmap, PPE_IN_FLOW_CNT_TBL(index) + i * 4,
			     0);
}

static int ppe_flows_show(struct seq_file *s, void *data)
{
	struct qca_ppe_priv *priv = s->private;
	u32 w[PPE_FLOW_ENTRY_WORDS_V6];
	u64 packets, bytes;
	u32 i;

	seq_puts(s, "index type proto fwd age host  pri packets bytes\n");

	guard(mutex)(&priv->flow_lock);

	for (i = 0; i < priv->data->num_flow_entries; i++) {
		if (ppe_flow_entry_read(priv, i, w, ARRAY_SIZE(w)))
			continue;
		if (!ppe_entry_get(w, PPE_FLOW_E_VALID_OFF,
				   PPE_FLOW_E_VALID_LEN))
			continue;

		ppe_flow_counter_read(priv, i, &packets, &bytes);

		seq_printf(s, "%-5u %-4s %-5llu %-3llu %-3llu %-5llu %-3llu %llu %llu\n",
			   i, (w[0] & PPE_FLOW_E_TYPE_IPV6) ? "ipv6" : "ipv4",
			   ppe_entry_get(w, PPE_FLOW_E_PROTO_OFF,
					 PPE_FLOW_E_PROTO_LEN),
			   ppe_entry_get(w, PPE_FLOW_E_FWD_TYPE_OFF,
					 PPE_FLOW_E_FWD_TYPE_LEN),
			   ppe_entry_get(w, PPE_FLOW_E_AGE_OFF,
					 PPE_FLOW_E_AGE_LEN),
			   ppe_entry_get(w, PPE_FLOW_E_HOST_IDX_OFF,
					 PPE_FLOW_E_HOST_IDX_LEN),
			   ppe_entry_get(w, PPE_FLOW_E_PRI_PROFILE_OFF,
					 PPE_FLOW_E_PRI_PROFILE_LEN),
			   packets, bytes);

		/* An IPv6 entry occupies two slots and reads back identically
		 * through either, so it would otherwise be listed twice.
		 */
		if (w[0] & PPE_FLOW_E_TYPE_IPV6)
			i++;
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ppe_flows);

static const char * const ppe_flow_reject_name[] = {
	[PPE_REJECT_INGRESS_PORT]	= "ingress_not_switch_port",
	[PPE_REJECT_INGRESS_VLAN]	= "ingress_vlan_domain",
	[PPE_REJECT_KEY]		= "unsupported_match",
	[PPE_REJECT_PROTO]		= "unsupported_protocol",
	[PPE_REJECT_ACTION]		= "unsupported_action",
	[PPE_REJECT_L2]			= "no_egress_l2_header",
	[PPE_REJECT_EGRESS_PORT]	= "egress_not_switch_port",
	[PPE_REJECT_VP_EGRESS]		= "vp_ingress_to_cpu_egress",
	[PPE_REJECT_NAT_BOTH]		= "snat_and_dnat",
	[PPE_REJECT_NAT_IPV6]		= "ipv6_nat",
	[PPE_REJECT_RESOURCE]		= "table_full",
	[PPE_REJECT_HW_OP]		= "hardware_op_failed",
	[PPE_REJECT_HOST_QDISC]		= "port_host_qdisc",
};

static int ppe_offload_show(struct seq_file *s, void *data)
{
	struct qca_ppe_priv *priv = s->private;
	int i;

	guard(mutex)(&priv->flow_lock);

	seq_printf(s, "%-24s %u\n", "offloaded", priv->flow_offloaded);
	seq_printf(s, "%-24s %u\n", "reinstalled", priv->flow_reinstalled);
	seq_printf(s, "%-24s %u\n", "destroy_miss", priv->flow_destroy_miss);
	seq_printf(s, "%-24s %u\n", "stale", priv->flow_stale);
	seq_printf(s, "%-24s %u\n", "xmit_drop",
		   atomic_read(&priv->flow_xmit_drop));
	seq_printf(s, "%-24s %u\n", "xmit_other_flow",
		   atomic_read(&priv->flow_xmit_other_flow));
	seq_printf(s, "%-24s %u\n", "xmit_unparsed",
		   atomic_read(&priv->flow_xmit_unparsed));
	seq_printf(s, "%-24s %u\n", "shaper_miss",
		   atomic_read(&priv->flow_shaper_miss));
	seq_printf(s, "%-24s %u\n", "shaper_busy",
		   atomic_read(&priv->shaper_busy));
	seq_printf(s, "%-24s %u\n", "ul_aggs",
		   atomic_read(&priv->flow_ul_aggs));
	seq_printf(s, "%-24s %u\n", "ul_agg_segs",
		   atomic_read(&priv->flow_ul_agg_segs));
	seq_printf(s, "%-24s %u\n", "shaper_pppoe_len",
		   atomic_read(&priv->shaper_pppoe_len));
	seq_printf(s, "%-24s %d\n", "ul_port", READ_ONCE(priv->ul_port));
	seq_printf(s, "%-24s %u\n", "sparse_promoted",
		   priv->flow_sparse_promoted);
	seq_printf(s, "%-24s %u\n", "sparse_demoted",
		   priv->flow_sparse_demoted);
	seq_printf(s, "%-24s %u\n", "live_entries",
		   atomic_read(&priv->flow_table.nelems));
	for (i = 0; i < PPE_REJECT_MAX; i++)
		seq_printf(s, "%-24s %u\n", ppe_flow_reject_name[i],
			   priv->flow_reject[i]);

	guard(mutex)(&priv->vlan_lock);
	for (i = 0; i < PPE_PPPOE_SESSIONS; i++) {
		const struct ppe_uplink *up = &priv->uplink[i];
		char name[24];

		if (!up->ref)
			continue;
		snprintf(name, sizeof(name), "uplink_port%u_vid%u", up->port,
			 up->vid);
		seq_printf(s, "%-24s %u\n", name, up->ref);
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ppe_offload);

static void ppe_port_l3_if_words(struct seq_file *s, const char *name, u32 reg,
				 int n)
{
	struct qca_ppe_priv *priv = s->private;
	u32 val;
	int i;

	seq_printf(s, " %s", name);
	for (i = 0; i < n; i++) {
		regmap_read(priv->regmap, reg + i * 4, &val);
		seq_printf(s, " %08x", val);
	}
}

/* What a standalone port's untagged frames route on, as the hardware holds
 * it: the port's binding and its own interface.
 */
static int ppe_port_l3_if_show(struct seq_file *s, void *data)
{
	struct qca_ppe_priv *priv = s->private;
	struct dsa_port *dp;

	guard(mutex)(&priv->vlan_lock);

	dsa_switch_for_each_user_port(dp, &priv->ds) {
		int port = dp->index;

		seq_printf(s, "port%d", port);
		ppe_port_l3_if_words(s, "l3_vp_port", PPE_L3_VP_PORT_TBL(port),
				     3);
		ppe_port_l3_if_words(s, "in_l3_if",
				     PPE_IN_L3_IF_TBL(PPE_PORT_L3_IF(port)), 2);
		if (priv->port_untag_vsi[port]) {
			seq_printf(s, " untag_vsi %u", priv->port_untag_vsi[port]);
			ppe_port_l3_if_words(s, "l3_vsi",
					     PPE_L3_VSI_TBL(priv->port_untag_vsi[port]),
					     1);
		}
		seq_putc(s, '\n');
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ppe_port_l3_if);

void ppe_flow_debugfs_init(struct qca_ppe_priv *priv)
{
	debugfs_create_file("flows", 0400, priv->debugfs, priv,
			    &ppe_flows_fops);
	debugfs_create_file("offload", 0400, priv->debugfs, priv,
			    &ppe_offload_fops);
	debugfs_create_file("port_l3_if", 0400, priv->debugfs, priv,
			    &ppe_port_l3_if_fops);
}

/* The entry's two-bit age field counts down one step per age period, so an
 * untouched entry survives two to three periods. The hardware turns its own
 * clock into that period using the rate it is told about here, so read the rate
 * from the clock the board actually runs instead of assuming one.
 */
static void ppe_flow_age_timer_set(struct qca_ppe_priv *priv, u32 *ctrl)
{
	unsigned long rate = ppe_clk_rate(priv);

	if (!rate)
		return;

	*ctrl |= FIELD_PREP(PPE_FLOW_CLK_FREQ_MHZ, rate / HZ_PER_MHZ) |
		 FIELD_PREP(PPE_FLOW_AGE_TIMER, PPE_FLOW_AGE_SECS) |
		 FIELD_PREP(PPE_FLOW_AGE_TIMER_UNIT, PPE_FLOW_AGE_UNIT_SEC);
}

/* A packet of an offloaded flow that the software fast path would leave to
 * the stack goes to the CPU, and the entry keeps forwarding the rest: IPv4
 * options, IPv6 extension headers, a TTL or hop limit about to expire, a
 * fragment, a truncated or malformed L2, IP or L4 header, and a FIN, RST or
 * SYN, which the flowtable takes as a teardown or the reuse of a closing
 * flow. Every exception is written, so none keeps what an earlier owner of
 * the table set. A pattern left at its reset value matches every TCP packet,
 * so the patterns are written before their exceptions are enabled.
 */
static void ppe_flow_excep_init(struct qca_ppe_priv *priv)
{
	static const u8 rdt[] = {
		0, 1, 2, 3,				/* L2 protocol, PPPoE */
		5, 6, 7, 8, 9, 10, 12, 14, 20,		/* IPv4 */
		22, 23, 24, 25, 26, 30, 38,		/* IPv6 */
		42, 45, 55, 61,				/* TCP, UDP, UDP-Lite */
	};
	DECLARE_BITMAP(on, PPE_L3_EXCEPTIONS) = {};
	unsigned long trap = PPE_FLOW_TCP_TRAP;
	u32 ctrl[2] = {};
	int bit, n = 0;

	for_each_set_bit(bit, &trap, BITS_PER_LONG) {
		ctrl[n / 2] |= (FIELD_PREP(PPE_L4_EXCEP_FLAGS, BIT(bit)) |
				FIELD_PREP(PPE_L4_EXCEP_MASK, BIT(bit)))
			       << (n % 2 * PPE_L4_EXCEP_SLOT_SHIFT);
		__set_bit(PPE_EXCEP_TCP_FLAGS(n), on);
		n++;
	}
	regmap_write(priv->regmap, PPE_L4_EXCEP_TCP_FLAGS(0), ctrl[0]);
	regmap_write(priv->regmap, PPE_L4_EXCEP_TCP_FLAGS(2), ctrl[1]);

	for (n = 0; n < ARRAY_SIZE(rdt); n++)
		__set_bit(rdt[n], on);

	for (n = 0; n < PPE_L3_EXCEPTIONS; n++) {
		bool en = test_bit(n, on);

		regmap_write(priv->regmap, PPE_L3_EXCEP_CMD(n),
			     en ? FIELD_PREP(PPE_L3_EXCEP_ACTION,
					     PPE_L3_EXCEP_RDT_TO_CPU) : 0);
		regmap_write(priv->regmap, PPE_L3_EXCEP_L3_FLOW_EN(n), en);
	}
}

void ppe_flow_init(struct qca_ppe_priv *priv)
{
	int type, dir;
	u32 ctrl;

	/* A miss has to forward: with the lookup enabled and no entry matching,
	 * any other action would black-hole traffic the driver never saw.
	 *
	 * Fragments bypass the lookup: only the first fragment carries the L4
	 * ports, so matching it in hardware while the rest miss to the CPU
	 * would leave conntrack's reassembly waiting forever.
	 *
	 * The neighbouring TCP_SPECIAL bypass stays off: on this generation it
	 * takes every TCP packet out of the lookup, not just the flagged ones.
	 * FIN, SYN and RST reach the CPU through the TCP flag exceptions
	 * instead.
	 */
	for (type = 0; type < PPE_FLOW_PKT_TYPES; type++) {
		u32 val = 0;

		for (dir = 0; dir < PPE_FLOW_CTRL1_DIRS; dir++)
			val |= (FIELD_PREP(PPE_FLOW_MISS_ACTION,
					   PPE_FLOW_MISS_FORWARD) |
				PPE_FLOW_FRAG_BYPASS)
			       << (dir * PPE_FLOW_CTRL1_DIR_BITS);

		/* Tunnel-terminated ingress (a de-encapsulated PPPoE frame)
		 * classifies as WAN-to-LAN regardless of the host entries,
		 * and that direction group builds its lookup key with the
		 * opposite orientation: without its KEY_SEL flipped, such
		 * frames never find the entries this driver installs. All
		 * other groups match the orientation entries are staged in.
		 */
		val |= PPE_FLOW_KEY_SEL
		       << (PPE_FLOW_DIR_WAN_TO_LAN * PPE_FLOW_CTRL1_DIR_BITS);

		regmap_write(priv->regmap, PPE_FLOW_CTRL1(type), val);
	}

	ppe_flow_excep_init(priv);

	/* A frame the host sends out of a named port has been forwarded
	 * already. Looked up again as arriving on the CPU port, an IPv6 frame
	 * the switch routed to the CPU port for a flow, unchanged by NAT,
	 * matches that flow a second time and is counted twice.
	 */
	regmap_write(priv->regmap, PPE_SERVICE_TBL(QCA_EDMA_SC_PORT_TX),
		     PPE_SC_BYP_FLOW_LOOKUP | PPE_SC_BYP_FLOW_ACTION |
		     PPE_SC_BYP_FLOW_SERVICE_CODE);
	/* The entry commits on the write to its second word. */
	regmap_write(priv->regmap, PPE_SERVICE_TBL(QCA_EDMA_SC_PORT_TX) + 4, 0);

	/* Both hash blocks are searched on every op, so both bucket functions
	 * place the entries here and both are set explicitly rather than
	 * inherited from whatever ran before.
	 */
	ctrl = PPE_FLOW_EN | FIELD_PREP(PPE_FLOW_HASH_MODE0, 1) |
	       FIELD_PREP(PPE_FLOW_HASH_MODE1, 1);
	ppe_flow_age_timer_set(priv, &ctrl);
	regmap_write(priv->regmap, PPE_FLOW_CTRL0, ctrl);
}
