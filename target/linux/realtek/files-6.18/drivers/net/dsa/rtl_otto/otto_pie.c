// SPDX-License-Identifier: GPL-2.0-only

#include <asm/mach-rtl-otto/mach-rtl-otto.h>
#include <linux/bitmap.h>
#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/etherdevice.h>
#include <linux/iopoll.h>
#include <linux/lockdep.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <net/ipv6.h>

#include "otto_pie.h"
#include "otto_l3.h"
#include "otto_dsa.h"

/* Packet Inspection Engine
 * pie_mutex serializes rule allocation, deletion and block configuration.
 * Keep it held until both the hardware operation and bitmap update finish.
 */
#define RTL838X_METER_GLB_CTRL			(0x4B08)
#define RTL839X_METER_GLB_CTRL			(0x1300)
#define RTL930X_METER_GLB_CTRL			(0xa0a0)
#define RTL931X_METER_GLB_CTRL			(0x411C)

#define RTL839X_ACL_CTRL			(0x1288)
#define RTL839X_ACL_CTRL_TMPLTE_IOTAG_SEL	BIT(6)

#define RTL838X_ACL_BLK_LOOKUP_CTRL		(0x6100)
#define RTL839X_ACL_BLK_LOOKUP_CTRL		(0x1280)
#define RTL930X_PIE_BLK_LOOKUP_CTRL		(0xa5a0)
#define RTL931X_PIE_BLK_LOOKUP_CTRL		(0x4180)

#define RTL838X_ACL_BLK_PWR_CTRL		(0x6104)
#define RTL839X_PS_ACL_PWR_CTRL			(0x049c)

#define RTL838X_ACL_BLK_TMPLTE_CTRL(block)	(0x6108 + ((block) << 2))
#define RTL839X_ACL_BLK_TMPLTE_CTRL(block)	(0x128c + ((block) << 2))
#define RTL930X_PIE_BLK_TMPLTE_CTRL(block)	(0xa624 + ((block) << 2))
#define RTL930X_PIE_BLK_GROUP_CTRL(block)	(0xa5e4 + ((block) << 2))
#define RTL931X_PIE_BLK_TMPLTE_CTRL(block)	(0x4214 + ((block) << 2))

/* User templates 5-7: 12 fields of 6 bits, five to a register */
#define RTL838X_ACL_TMPLTE_CTRL(t)		(0x6138 + ((t) - 5) * 12)
#define RTL839X_ACL_TMPLTE_CTRL(t)		(0x4200 + ((t) - 5) * 12)
#define RTL930X_PIE_TMPLTE_CTRL(t)		(0xa5a8 + ((t) - 5) * 12)
#define PIE_USER_TEMPLATE			5

#define RTL838X_ACL_BLK_GROUP_CTRL		(0x615C)

#define RTL838X_ACL_CLR_CTRL			(0x6168)
#define RTL839X_ACL_CLR_CTRL			(0x12fc)
#define RTL930X_PIE_CLR_CTRL			(0xa66c)
#define RTL930X_PIE_RULE_HIT_INDICATION(word)	(0xa670 + (word) * 4)
#define RTL931X_PIE_CLR_CTRL			(0x42D8)

#define RTL838X_DMY_REG27			(0x3378)

#define RTL838X_ACL_PORT_LOOKUP_CTRL(p)		(0x616C + (((p) << 2)))
#define RTL930X_ACL_PORT_LOOKUP_CTRL(p)		(0xA784 + (((p) << 2)))
#define RTL931X_ACL_PORT_LOOKUP_CTRL(p)		(0x44F8 + (((p) << 2)))

#define RTL930X_PIE_BLK_PHASE_CTRL		(0xA5A4)
#define RTL931X_PIE_BLK_PHASE_CTRL		(0x4184)

#define RTL930X_PARSER_FIELD_SELECTOR(i)	(0xd6f4 + ((i) << 2))
#define RTL930X_PARSER_FIELD_SELECTOR_MASK	GENMASK(9, 0)

/* User templates of the blocks that flow offload reserves */
#define RTL930X_PIE_FLOW_TEMPLATE		6
#define RTL930X_PIE_FLOW6_HEAD_TEMPLATE		7
#define RTL930X_PIE_FLOW6_TAIL_TEMPLATE		8
#define RTL930X_PIE_FLOW_BLOCKS			GENMASK(15, 3)

#define N_FIXED_FIELDS 12
#define N_FIXED_FIELDS_RTL931X 14
#define RTL931X_PIE_ENTRY_WORDS 22

static int otto_pie_find_free_slot(struct otto_dsa_priv *priv, int block)
{
	unsigned long first, end, idx;

	lockdep_assert_held(&priv->pie_mutex);

	if (block < 0 || block >= priv->pie->n_blocks)
		return -EINVAL;

	first = block * PIE_BLOCK_SIZE;
	end = first + PIE_BLOCK_SIZE;
	idx = find_next_zero_bit(priv->pie_use_bm, end, first);
	if (idx >= end)
		return -ENOSPC;

	return idx;
}

/* An even row whose following odd row is free as well, for a joined pair */
static int otto_pie_find_free_pair(struct otto_dsa_priv *priv, int block)
{
	int first = block * PIE_BLOCK_SIZE;

	lockdep_assert_held(&priv->pie_mutex);

	if (block < 0 || block >= priv->pie->n_blocks)
		return -EINVAL;

	for (int idx = first; idx < first + PIE_BLOCK_SIZE; idx += 2)
		if (!test_bit(idx, priv->pie_use_bm) && !test_bit(idx + 1, priv->pie_use_bm))
			return idx;

	return -ENOSPC;
}

/* How each PIE block is set up and used, for debugfs */
void otto_pie_tc_status(struct otto_dsa_priv *priv, struct otto_pie_tc_status *status)
{
	guard(mutex)(&priv->pie_mutex);
	status->flow_reserved = priv->flow_pie_reserved;
	status->flow_failed = priv->flow_pie_failed;
	status->n_blocks = priv->pie->n_blocks;
	for (int block = 0; block < status->n_blocks; block++) {
		struct otto_pie_tc_block *b = &status->blocks[block];

		b->used = bitmap_weight(priv->pie_use_bm + BIT_WORD(block * PIE_BLOCK_SIZE),
					PIE_BLOCK_SIZE);
		b->failed = !!(priv->pie_failed_blocks & BIT(block));
		priv->pie->tc_block_status(priv, block, b);
	}
}

static int otto_pie_rule_rows(const struct pie_rule *pr)
{
	return pr->n_rules == 2 ? 2 : 1;
}

static bool otto_pie_rule_needs_pair(const struct pie_rule *pr)
{
	return pr->is_ipv6 && !ipv6_addr_any(&pr->sip6_m) && !ipv6_addr_any(&pr->dip6_m);
}

/* No template holds both IPv6 addresses. Split a rule that matches them over the
 * two rows of a pair, which every family can join with AND1: an even head row and
 * the following odd row of the same block. The head keeps the source address, all
 * other matches, the actions and the counter. The companion takes the destination
 * address, the protocol and the ports, and has no action. @pr stays as it is, for
 * the statistics and debugfs.
 */
static void otto_pie_rule_split(const struct pie_rule *pr, struct pie_rule *head,
				struct pie_rule *tail)
{
	*head = *pr;
	memset(&head->dip6, 0, sizeof(head->dip6));
	memset(&head->dip6_m, 0, sizeof(head->dip6_m));
	head->sport = 0;
	head->sport_m = 0;
	head->dport = 0;
	head->dport_m = 0;
	head->tos_proto = 0;
	head->tos_proto_m = 0;
	head->tcp_info = 0;
	head->tcp_info_m = 0;
	head->cond_and1 = true;
	head->cond_and2 = false;

	*tail = (struct pie_rule){
		.is_ipv6 = true,
		.phase = pr->phase,
		.spn = pr->spn,
		.spn_m = pr->spn_m,
		.frame_type = pr->frame_type,
		.frame_type_m = pr->frame_type_m,
		.frame_type_l4 = pr->frame_type_l4,
		.frame_type_l4_m = pr->frame_type_l4_m,
		.dip6 = pr->dip6,
		.dip6_m = pr->dip6_m,
		.sport = pr->sport,
		.sport_m = pr->sport_m,
		.dport = pr->dport,
		.dport_m = pr->dport_m,
		.tos_proto = pr->tos_proto,
		.tos_proto_m = pr->tos_proto_m,
		.tcp_info = pr->tcp_info,
		.tcp_info_m = pr->tcp_info_m,
	};
}

/* The registers of a user template hold the IDs of its 12 fields */
#define PIE_USER_TEMPLATE_WORDS		DIV_ROUND_UP(N_FIXED_FIELDS, 5)

static void otto_pie_user_template_pack(const u8 *fields, u32 *w)
{
	memset(w, 0, PIE_USER_TEMPLATE_WORDS * sizeof(*w));
	for (int i = 0; i < N_FIXED_FIELDS; i++)
		w[i / 5] |= (u32)(fields[i] & 0x3f) << (i % 5 * 6);
}

/* Set up a user template on RTL838x, RTL839x or RTL930x from the IDs of its fields */
static int otto_pie_user_template_write(struct otto_dsa_priv *priv, u32 reg, const u8 *fields)
{
	u32 w[PIE_USER_TEMPLATE_WORDS];
	int err = 0;

	otto_pie_user_template_pack(fields, w);

	for (int i = 0; i < ARRAY_SIZE(w) && !err; i++)
		err = regmap_write(priv->map, reg + i * 4, w[i]);

	return err;
}

/* The bits a register of a user template uses */
static u32 otto_pie_user_template_mask(int word)
{
	return GENMASK(min(N_FIXED_FIELDS - word * 5, 5) * 6 - 1, 0);
}

/* Verify that a user template holds these fields */
static int otto_pie_user_template_check(struct otto_dsa_priv *priv, u32 reg, const u8 *fields)
{
	u32 w[PIE_USER_TEMPLATE_WORDS];
	int err;

	otto_pie_user_template_pack(fields, w);

	for (int i = 0; i < ARRAY_SIZE(w); i++) {
		u32 v;

		err = regmap_read(priv->map, reg + i * 4, &v);
		if (err)
			return err;
		if ((v & otto_pie_user_template_mask(i)) != w[i])
			return -EIO;
	}

	return 0;
}

int otto_pie_83xx_l3_rule_read(struct otto_dsa_priv *priv, int row, struct pie_rule *pr)
{
	if (row < 0 || row >= PIE_L3_RULES)
		return -EINVAL;

	return priv->pie->rule_read(priv, priv->pie->l3_first + row, pr);
}

/* L3 keeps its rules in an order of its own, the longest prefix first, so it writes each
 * one in place, in the entries from l3_first on that the family's init keeps for it.
 * A rule matches the IPv4 or IPv6 destination; one that is not valid empties its entry.
 */
int otto_pie_83xx_l3_rule_write(struct otto_dsa_priv *priv, int row, struct pie_rule *pr)
{
	int idx = priv->pie->l3_first + row;

	if (row < 0 || row >= PIE_L3_RULES)
		return -EINVAL;

	if (!pr->valid) {
		guard(mutex)(&priv->pie_mutex);
		return priv->pie->rule_write(priv, idx, pr);
	}

	return priv->pie->rule_install(priv, pr, idx);
}

/* The tag gate precedes any temporary traps and L3 routes, so that it comes
 * before any route rule. Its rules match the source port and the VID of the
 * tag (template 0), and one that is not valid empties its entry.
 */
int otto_pie_83xx_gate_rule_write(struct otto_dsa_priv *priv, int i, struct pie_rule *pr)
{
	int idx = priv->pie->l3_first - priv->pie->hold_rules - priv->pie->gate_rules + i;

	if (i < 0 || i >= priv->pie->gate_rules)
		return -EINVAL;

	if (!pr->valid) {
		guard(mutex)(&priv->pie_mutex);
		return priv->pie->rule_write(priv, idx, pr);
	}

	return priv->pie->rule_install(priv, pr, idx);
}

static int otto_pie_83xx_lookup_update(struct otto_dsa_priv *priv, u32 reg, u32 mask, u32 want)
{
	u32 val;
	int err;

	err = regmap_update_bits(priv->map, reg, mask, want);
	if (err)
		return err;

	err = regmap_read(priv->map, reg, &val);
	if (err)
		return err;

	return (val & mask) == want ? 0 : -EIO;
}

/* Called under lookup_lock from the atomic FIB notifier. A single MMIO
 * update selects the preinstalled IPv4 and IPv6 traps. Reassert the
 * prefix enables too, in case an earlier error forced a CPU fallback.
 */
static int otto_pie_83xx_l3_lookup(struct otto_dsa_priv *priv, u8 families, u32 reg,
				   unsigned int first)
{
	u32 routes = GENMASK(PIE_L3_RULES / PIE_BLOCK_SIZE - 1, 0) << (first + 2);
	u32 mask = routes | (3U << first);
	u32 want = routes | ((families & 3U) << first);
	int err, fallback;

	err = otto_pie_83xx_lookup_update(priv, reg, mask, want);
	if (!err)
		return 0;

	/* Do not let a shorter prefix win if a hold could not be confirmed. */
	fallback = otto_pie_83xx_lookup_update(priv, reg, routes, 0);
	if (fallback)
		dev_err_ratelimited(priv->dev, "PIE routing block shutdown unconfirmed: %d\n",
				    fallback);

	/* Even a verified fallback needs a retry of the requested mask. */
	return err;
}

/* RTL838X */

/* Ingress tc uses 0..3, the tag gate 4..5 and the temporary traps 6..7. */
#define RTL838X_GATE_FIRST	4
#define RTL838X_HOLD_FIRST	(RTL838X_GATE_FIRST + 2)
#define RTL838X_PREFIX_FIRST	(RTL838X_HOLD_FIRST + 2)

/* see_dal_maple_acl_log2PhyTmplteField and src/app/diag_v2/src/diag_acl.c */
/* Definition of the RTL838X-specific template field IDs as used in the PIE */
enum rtl838x_template_field_id {
	RTL838X_TEMPLATE_FIELD_SPMMASK = 0,
	RTL838X_TEMPLATE_FIELD_SPM0 = 1,	/* Source portmask ports 0-15 */
	RTL838X_TEMPLATE_FIELD_SPM1 = 2,	/* Source portmask ports 16-28 */
	RTL838X_TEMPLATE_FIELD_RANGE_CHK = 3,
	RTL838X_TEMPLATE_FIELD_DMAC0 = 4,	/* Destination MAC [15:0] */
	RTL838X_TEMPLATE_FIELD_DMAC1 = 5,	/* Destination MAC [31:16] */
	RTL838X_TEMPLATE_FIELD_DMAC2 = 6,	/* Destination MAC [47:32] */
	RTL838X_TEMPLATE_FIELD_SMAC0 = 7,	/* Source MAC [15:0] */
	RTL838X_TEMPLATE_FIELD_SMAC1 = 8,	/* Source MAC [31:16] */
	RTL838X_TEMPLATE_FIELD_SMAC2 = 9,	/* Source MAC [47:32] */
	RTL838X_TEMPLATE_FIELD_ETHERTYPE = 10,	/* Ethernet typ */
	RTL838X_TEMPLATE_FIELD_OTAG = 11,	/* Outer VLAN tag */
	RTL838X_TEMPLATE_FIELD_ITAG = 12,	/* Inner VLAN tag */
	RTL838X_TEMPLATE_FIELD_SIP0 = 13,	/* IPv4 or IPv6 source IP[15:0] or ARP/RARP */
					/* source protocol address in header */
	RTL838X_TEMPLATE_FIELD_SIP1 = 14,	/* IPv4 or IPv6 source IP[31:16] or ARP/RARP */
	RTL838X_TEMPLATE_FIELD_DIP0 = 15,	/* IPv4 or IPv6 destination IP[15:0] */
	RTL838X_TEMPLATE_FIELD_DIP1 = 16,	/* IPv4 or IPv6 destination IP[31:16] */
	RTL838X_TEMPLATE_FIELD_IP_TOS_PROTO = 17, /* IPv4 TOS/IPv6 traffic class and */
					  /* IPv4 proto/IPv6 next header fields */
	RTL838X_TEMPLATE_FIELD_L34_HEADER = 18,	/* packet with extra tag and IPv6 with auth, dest, */
					/* frag, route, hop-by-hop option header, */
					/* IGMP type, TCP flag */
	RTL838X_TEMPLATE_FIELD_L4_SPORT = 19,	/* TCP/UDP source port */
	RTL838X_TEMPLATE_FIELD_L4_DPORT = 20,	/* TCP/UDP destination port */
	RTL838X_TEMPLATE_FIELD_ICMP_IGMP = 21,
	RTL838X_TEMPLATE_FIELD_IP_RANGE = 22,
	RTL838X_TEMPLATE_FIELD_FIELD_SELECTOR_VALID = 23, /* Field selector mask */
	RTL838X_TEMPLATE_FIELD_FIELD_SELECTOR_0 = 24,
	RTL838X_TEMPLATE_FIELD_FIELD_SELECTOR_1 = 25,
	RTL838X_TEMPLATE_FIELD_FIELD_SELECTOR_2 = 26,
	RTL838X_TEMPLATE_FIELD_FIELD_SELECTOR_3 = 27,
	RTL838X_TEMPLATE_FIELD_SIP2 = 28,	/* IPv6 source IP[47:32] */
	RTL838X_TEMPLATE_FIELD_SIP3 = 29,	/* IPv6 source IP[63:48] */
	RTL838X_TEMPLATE_FIELD_SIP4 = 30,	/* IPv6 source IP[79:64] */
	RTL838X_TEMPLATE_FIELD_SIP5 = 31,	/* IPv6 source IP[95:80] */
	RTL838X_TEMPLATE_FIELD_SIP6 = 32,	/* IPv6 source IP[111:96] */
	RTL838X_TEMPLATE_FIELD_SIP7 = 33,	/* IPv6 source IP[127:112] */
	RTL838X_TEMPLATE_FIELD_DIP2 = 34,	/* IPv6 destination IP[47:32] */
	RTL838X_TEMPLATE_FIELD_DIP3 = 35,	/* IPv6 destination IP[63:48] */
	RTL838X_TEMPLATE_FIELD_DIP4 = 36,	/* IPv6 destination IP[79:64] */
	RTL838X_TEMPLATE_FIELD_DIP5 = 37,	/* IPv6 destination IP[95:80] */
	RTL838X_TEMPLATE_FIELD_DIP6 = 38,	/* IPv6 destination IP[111:96] */
	RTL838X_TEMPLATE_FIELD_DIP7 = 39,	/* IPv6 destination IP[127:112] */
	RTL838X_TEMPLATE_FIELD_FWD_VID = 40,	/* Forwarding VLAN-ID */
	RTL838X_TEMPLATE_FIELD_FLOW_LABEL = 41,
};

/* The RTL838X SoCs use 5 fixed templates with definitions for which data fields are to
 * be copied from the Ethernet Frame header into the 12 User-definable fields of the Packet
 * Inspection Engine's buffer. The following defines the field contents for each of the fixed
 * templates. Additionally, 3 user-definable templates can be set up via the definitions
 * in RTL838X_ACL_TMPLTE_CTRL control registers; otto_pie_838x_init() sets up template 5.
 * TODO: See all src/app/diag_v2/src/diag_pie.c
 */
#define RTL838X_N_TEMPLATES 6
static enum rtl838x_template_field_id rtl838x_templates[RTL838X_N_TEMPLATES][N_FIXED_FIELDS] = {
	{
	  RTL838X_TEMPLATE_FIELD_SPM0, RTL838X_TEMPLATE_FIELD_SPM1, RTL838X_TEMPLATE_FIELD_OTAG,
	  RTL838X_TEMPLATE_FIELD_SMAC0, RTL838X_TEMPLATE_FIELD_SMAC1, RTL838X_TEMPLATE_FIELD_SMAC2,
	  RTL838X_TEMPLATE_FIELD_DMAC0, RTL838X_TEMPLATE_FIELD_DMAC1, RTL838X_TEMPLATE_FIELD_DMAC2,
	  RTL838X_TEMPLATE_FIELD_ETHERTYPE, RTL838X_TEMPLATE_FIELD_ITAG, RTL838X_TEMPLATE_FIELD_RANGE_CHK
	}, {
	  RTL838X_TEMPLATE_FIELD_SIP0, RTL838X_TEMPLATE_FIELD_SIP1, RTL838X_TEMPLATE_FIELD_DIP0,
	  RTL838X_TEMPLATE_FIELD_DIP1, RTL838X_TEMPLATE_FIELD_IP_TOS_PROTO, RTL838X_TEMPLATE_FIELD_L4_SPORT,
	  RTL838X_TEMPLATE_FIELD_L4_DPORT, RTL838X_TEMPLATE_FIELD_ICMP_IGMP, RTL838X_TEMPLATE_FIELD_ITAG,
	  RTL838X_TEMPLATE_FIELD_RANGE_CHK, RTL838X_TEMPLATE_FIELD_SPM0, RTL838X_TEMPLATE_FIELD_SPM1
	}, {
	  RTL838X_TEMPLATE_FIELD_DMAC0, RTL838X_TEMPLATE_FIELD_DMAC1, RTL838X_TEMPLATE_FIELD_DMAC2,
	  RTL838X_TEMPLATE_FIELD_ITAG, RTL838X_TEMPLATE_FIELD_ETHERTYPE, RTL838X_TEMPLATE_FIELD_IP_TOS_PROTO,
	  RTL838X_TEMPLATE_FIELD_L4_DPORT, RTL838X_TEMPLATE_FIELD_L4_SPORT, RTL838X_TEMPLATE_FIELD_SIP0,
	  RTL838X_TEMPLATE_FIELD_SIP1, RTL838X_TEMPLATE_FIELD_DIP0, RTL838X_TEMPLATE_FIELD_DIP1
	}, {
	  RTL838X_TEMPLATE_FIELD_DIP0, RTL838X_TEMPLATE_FIELD_DIP1, RTL838X_TEMPLATE_FIELD_DIP2,
	  RTL838X_TEMPLATE_FIELD_DIP3, RTL838X_TEMPLATE_FIELD_DIP4, RTL838X_TEMPLATE_FIELD_DIP5,
	  RTL838X_TEMPLATE_FIELD_DIP6, RTL838X_TEMPLATE_FIELD_DIP7, RTL838X_TEMPLATE_FIELD_L4_DPORT,
	  RTL838X_TEMPLATE_FIELD_L4_SPORT, RTL838X_TEMPLATE_FIELD_ICMP_IGMP, RTL838X_TEMPLATE_FIELD_IP_TOS_PROTO
	}, {
	  RTL838X_TEMPLATE_FIELD_SIP0, RTL838X_TEMPLATE_FIELD_SIP1, RTL838X_TEMPLATE_FIELD_SIP2,
	  RTL838X_TEMPLATE_FIELD_SIP3, RTL838X_TEMPLATE_FIELD_SIP4, RTL838X_TEMPLATE_FIELD_SIP5,
	  RTL838X_TEMPLATE_FIELD_SIP6, RTL838X_TEMPLATE_FIELD_SIP7, RTL838X_TEMPLATE_FIELD_ITAG,
	  RTL838X_TEMPLATE_FIELD_RANGE_CHK, RTL838X_TEMPLATE_FIELD_SPM0, RTL838X_TEMPLATE_FIELD_SPM1
	}, {
	  /* User template 5: template 3 with the source port mask in place of the L4 ports.
	   * Every field sits where the hardware allows it (SDK dal_maple_acl.c).
	   */
	  RTL838X_TEMPLATE_FIELD_DIP0, RTL838X_TEMPLATE_FIELD_DIP1, RTL838X_TEMPLATE_FIELD_DIP2,
	  RTL838X_TEMPLATE_FIELD_DIP3, RTL838X_TEMPLATE_FIELD_DIP4, RTL838X_TEMPLATE_FIELD_DIP5,
	  RTL838X_TEMPLATE_FIELD_DIP6, RTL838X_TEMPLATE_FIELD_DIP7, RTL838X_TEMPLATE_FIELD_SPM0,
	  RTL838X_TEMPLATE_FIELD_SPM1, RTL838X_TEMPLATE_FIELD_ICMP_IGMP,
	  RTL838X_TEMPLATE_FIELD_IP_TOS_PROTO
	},
};

int otto_pie_838x_l3_lookup(struct otto_dsa_priv *priv, u8 families)
{
	return otto_pie_83xx_l3_lookup(priv, families, RTL838X_ACL_BLK_LOOKUP_CTRL,
				       RTL838X_HOLD_FIRST);
}

static void otto_pie_838x_lookup_enable(struct otto_dsa_priv *priv, int index)
{
	regmap_set_bits(priv->map, RTL838X_ACL_BLK_LOOKUP_CTRL, BIT(index / PIE_BLOCK_SIZE));
}

static int otto_pie_838x_rule_del(struct otto_dsa_priv *priv, int index_from, int index_to)
{
	int block_from = index_from / PIE_BLOCK_SIZE;
	int block_to = index_to / PIE_BLOCK_SIZE;
	u32 v = (index_from << 1) | (index_to << 12) | BIT(0);
	u32 block_state;
	int err;

	pr_debug("%s: from %d to %d\n", __func__, index_from, index_to);
	lockdep_assert_held(&priv->pie_mutex);

	/* Remember currently active blocks */
	err = regmap_read(priv->map, RTL838X_ACL_BLK_LOOKUP_CTRL, &block_state);
	if (err)
		goto out;

	/* Leave other blocks under the control of the atomic notifier. */
	block_state &= GENMASK(block_to, block_from);
	err = regmap_clear_bits(priv->map, RTL838X_ACL_BLK_LOOKUP_CTRL, block_state);
	if (err)
		goto out;

	/* Write from-to and execute bit into control register */
	err = regmap_write(priv->map, RTL838X_ACL_CLR_CTRL, v);
	if (err)
		goto out;

	err = regmap_read_poll_timeout(priv->map, RTL838X_ACL_CLR_CTRL, v,
				       !(v & BIT(0)), 10, 100000);
	if (err)
		goto out;

	err = regmap_set_bits(priv->map, RTL838X_ACL_BLK_LOOKUP_CTRL, block_state);
out:
	if (err) {
		/* The command may still be pending: do not reuse any affected ID. */
		bitmap_set(priv->pie_use_bm, index_from, index_to - index_from + 1);
		dev_err(priv->dev, "PIE rule deletion failed: %d\n", err);
	}
	return err;
}

/* Reads the intermediate representation of the templated match-fields of the
 * PIE rule in the pie_rule structure and fills in the raw data fields in the
 * raw register space r[].
 * The register space configuration size is identical for the RTL8380/90 and RTL9300,
 * however the RTL9310 has 2 more registers / fields and the physical field-ids
 * are specific to every platform.
 */
static void otto_pie_838x_write_templated(u32 r[], struct pie_rule *pr, enum rtl838x_template_field_id t[])
{
	for (int i = 0; i < N_FIXED_FIELDS; i++) {
		enum rtl838x_template_field_id field_type = t[i];
		u16 data = 0, data_m = 0;
		int word;

		switch (field_type) {
		case RTL838X_TEMPLATE_FIELD_SPM0:
			data = pr->spm;
			data_m = pr->spm_m;
			break;
		case RTL838X_TEMPLATE_FIELD_SPM1:
			data = pr->spm >> 16;
			data_m = pr->spm_m >> 16;
			break;
		case RTL838X_TEMPLATE_FIELD_OTAG:
			data = pr->otag;
			data_m = pr->otag_m;
			break;
		case RTL838X_TEMPLATE_FIELD_SMAC0:
			data = pr->smac[4];
			data = (data << 8) | pr->smac[5];
			data_m = pr->smac_m[4];
			data_m = (data_m << 8) | pr->smac_m[5];
			break;
		case RTL838X_TEMPLATE_FIELD_SMAC1:
			data = pr->smac[2];
			data = (data << 8) | pr->smac[3];
			data_m = pr->smac_m[2];
			data_m = (data_m << 8) | pr->smac_m[3];
			break;
		case RTL838X_TEMPLATE_FIELD_SMAC2:
			data = pr->smac[0];
			data = (data << 8) | pr->smac[1];
			data_m = pr->smac_m[0];
			data_m = (data_m << 8) | pr->smac_m[1];
			break;
		case RTL838X_TEMPLATE_FIELD_DMAC0:
			data = pr->dmac[4];
			data = (data << 8) | pr->dmac[5];
			data_m = pr->dmac_m[4];
			data_m = (data_m << 8) | pr->dmac_m[5];
			break;
		case RTL838X_TEMPLATE_FIELD_DMAC1:
			data = pr->dmac[2];
			data = (data << 8) | pr->dmac[3];
			data_m = pr->dmac_m[2];
			data_m = (data_m << 8) | pr->dmac_m[3];
			break;
		case RTL838X_TEMPLATE_FIELD_DMAC2:
			data = pr->dmac[0];
			data = (data << 8) | pr->dmac[1];
			data_m = pr->dmac_m[0];
			data_m = (data_m << 8) | pr->dmac_m[1];
			break;
		case RTL838X_TEMPLATE_FIELD_ETHERTYPE:
			data = pr->ethertype;
			data_m = pr->ethertype_m;
			break;
		case RTL838X_TEMPLATE_FIELD_ITAG:
			data = pr->itag;
			data_m = pr->itag_m;
			break;
		case RTL838X_TEMPLATE_FIELD_RANGE_CHK:
			data = pr->field_range_check;
			data_m = pr->field_range_check_m;
			break;
		case RTL838X_TEMPLATE_FIELD_SIP0:
			if (pr->is_ipv6) {
				data = ntohs(pr->sip6.s6_addr16[7]);
				data_m = ntohs(pr->sip6_m.s6_addr16[7]);
			} else {
				data = pr->sip;
				data_m = pr->sip_m;
			}
			break;
		case RTL838X_TEMPLATE_FIELD_SIP1:
			if (pr->is_ipv6) {
				data = ntohs(pr->sip6.s6_addr16[6]);
				data_m = ntohs(pr->sip6_m.s6_addr16[6]);
			} else {
				data = pr->sip >> 16;
				data_m = pr->sip_m >> 16;
			}
			break;
		case RTL838X_TEMPLATE_FIELD_SIP2:
		case RTL838X_TEMPLATE_FIELD_SIP3:
		case RTL838X_TEMPLATE_FIELD_SIP4:
		case RTL838X_TEMPLATE_FIELD_SIP5:
		case RTL838X_TEMPLATE_FIELD_SIP6:
		case RTL838X_TEMPLATE_FIELD_SIP7:
			word = 5 - (field_type - RTL838X_TEMPLATE_FIELD_SIP2);
			data = ntohs(pr->sip6.s6_addr16[word]);
			data_m = ntohs(pr->sip6_m.s6_addr16[word]);
			break;
		case RTL838X_TEMPLATE_FIELD_DIP0:
			if (pr->is_ipv6) {
				data = ntohs(pr->dip6.s6_addr16[7]);
				data_m = ntohs(pr->dip6_m.s6_addr16[7]);
			} else {
				data = pr->dip;
				data_m = pr->dip_m;
			}
			break;
		case RTL838X_TEMPLATE_FIELD_DIP1:
			if (pr->is_ipv6) {
				data = ntohs(pr->dip6.s6_addr16[6]);
				data_m = ntohs(pr->dip6_m.s6_addr16[6]);
			} else {
				data = pr->dip >> 16;
				data_m = pr->dip_m >> 16;
			}
			break;
		case RTL838X_TEMPLATE_FIELD_DIP2:
		case RTL838X_TEMPLATE_FIELD_DIP3:
		case RTL838X_TEMPLATE_FIELD_DIP4:
		case RTL838X_TEMPLATE_FIELD_DIP5:
		case RTL838X_TEMPLATE_FIELD_DIP6:
		case RTL838X_TEMPLATE_FIELD_DIP7:
			word = 5 - (field_type - RTL838X_TEMPLATE_FIELD_DIP2);
			data = ntohs(pr->dip6.s6_addr16[word]);
			data_m = ntohs(pr->dip6_m.s6_addr16[word]);
			break;
		case RTL838X_TEMPLATE_FIELD_IP_TOS_PROTO:
			data = pr->tos_proto;
			data_m = pr->tos_proto_m;
			break;
		case RTL838X_TEMPLATE_FIELD_L4_SPORT:
			data = pr->sport;
			data_m = pr->sport_m;
			break;
		case RTL838X_TEMPLATE_FIELD_L4_DPORT:
			data = pr->dport;
			data_m = pr->dport_m;
			break;
		case RTL838X_TEMPLATE_FIELD_ICMP_IGMP:
			data = pr->icmp_igmp;
			data_m = pr->icmp_igmp_m;
			break;
		default:
			pr_debug("%s: unknown field %d\n", __func__, field_type);
			continue;
		}
		if (!(i % 2)) {
			r[5 - i / 2] = data;
			r[12 - i / 2] = data_m;
		} else {
			r[5 - i / 2] |= ((u32)data) << 16;
			r[12 - i / 2] |= ((u32)data_m) << 16;
		}
	}
}

/* Creates the intermediate representation of the templated match-fields of the
 * PIE rule in the pie_rule structure by reading the raw data fields in the
 * raw register space r[].
 * The register space configuration size is identical for the RTL8380/90 and RTL9300,
 * however the RTL9310 has 2 more registers / fields and the physical field-ids
 */
static void otto_pie_838x_read_templated(u32 r[], struct pie_rule *pr, enum rtl838x_template_field_id t[])
{
	for (int i = 0; i < N_FIXED_FIELDS; i++) {
		enum rtl838x_template_field_id field_type = t[i];
		u16 data, data_m;

		field_type = t[i];
		if (!(i % 2)) {
			data = r[5 - i / 2];
			data_m = r[12 - i / 2];
		} else {
			data = r[5 - i / 2] >> 16;
			data_m = r[12 - i / 2] >> 16;
		}

		switch (field_type) {
		case RTL838X_TEMPLATE_FIELD_SPM0:
		case RTL838X_TEMPLATE_FIELD_SPM1: {
			int shift = 16 * (field_type - RTL838X_TEMPLATE_FIELD_SPM0);

			pr->spm |= (u64)data << shift;
			pr->spm_m |= (u64)data_m << shift;
			break;
		}
		case RTL838X_TEMPLATE_FIELD_OTAG:
			pr->otag = data;
			pr->otag_m = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_SMAC0:
			pr->smac[4] = data >> 8;
			pr->smac[5] = data;
			pr->smac_m[4] = data_m >> 8;
			pr->smac_m[5] = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_SMAC1:
			pr->smac[2] = data >> 8;
			pr->smac[3] = data;
			pr->smac_m[2] = data_m >> 8;
			pr->smac_m[3] = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_SMAC2:
			pr->smac[0] = data >> 8;
			pr->smac[1] = data;
			pr->smac_m[0] = data_m >> 8;
			pr->smac_m[1] = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_DMAC0:
			pr->dmac[4] = data >> 8;
			pr->dmac[5] = data;
			pr->dmac_m[4] = data_m >> 8;
			pr->dmac_m[5] = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_DMAC1:
			pr->dmac[2] = data >> 8;
			pr->dmac[3] = data;
			pr->dmac_m[2] = data_m >> 8;
			pr->dmac_m[3] = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_DMAC2:
			pr->dmac[0] = data >> 8;
			pr->dmac[1] = data;
			pr->dmac_m[0] = data_m >> 8;
			pr->dmac_m[1] = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_ETHERTYPE:
			pr->ethertype = data;
			pr->ethertype_m = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_ITAG:
			pr->itag = data;
			pr->itag_m = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_RANGE_CHK:
			pr->field_range_check = data;
			pr->field_range_check_m = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_SIP0:
			pr->sip = (pr->sip & 0xffff0000) | data;
			pr->sip_m = (pr->sip_m & 0xffff0000) | data_m;
			pr->sip6.s6_addr16[7] = htons(data);
			pr->sip6_m.s6_addr16[7] = htons(data_m);
			break;

		case RTL838X_TEMPLATE_FIELD_SIP1:
			pr->sip = (pr->sip & 0xffff) | ((u32)data << 16);
			pr->sip_m = (pr->sip_m & 0xffff) | ((u32)data_m << 16);
			pr->sip6.s6_addr16[6] = htons(data);
			pr->sip6_m.s6_addr16[6] = htons(data_m);
			break;

		case RTL838X_TEMPLATE_FIELD_SIP2:
		case RTL838X_TEMPLATE_FIELD_SIP3:
		case RTL838X_TEMPLATE_FIELD_SIP4:
		case RTL838X_TEMPLATE_FIELD_SIP5:
		case RTL838X_TEMPLATE_FIELD_SIP6:
		case RTL838X_TEMPLATE_FIELD_SIP7: {
			int w = 5 - (field_type - RTL838X_TEMPLATE_FIELD_SIP2);

			pr->sip6.s6_addr16[w] = htons(data);
			pr->sip6_m.s6_addr16[w] = htons(data_m);
			break;
		}
		case RTL838X_TEMPLATE_FIELD_DIP0:
			pr->dip = (pr->dip & 0xffff0000) | data;
			pr->dip_m = (pr->dip_m & 0xffff0000) | data_m;
			pr->dip6.s6_addr16[7] = htons(data);
			pr->dip6_m.s6_addr16[7] = htons(data_m);
			break;

		case RTL838X_TEMPLATE_FIELD_DIP1:
			pr->dip = (pr->dip & 0xffff) | ((u32)data << 16);
			pr->dip_m = (pr->dip_m & 0xffff) | ((u32)data_m << 16);
			pr->dip6.s6_addr16[6] = htons(data);
			pr->dip6_m.s6_addr16[6] = htons(data_m);
			break;

		case RTL838X_TEMPLATE_FIELD_DIP2:
		case RTL838X_TEMPLATE_FIELD_DIP3:
		case RTL838X_TEMPLATE_FIELD_DIP4:
		case RTL838X_TEMPLATE_FIELD_DIP5:
		case RTL838X_TEMPLATE_FIELD_DIP6:
		case RTL838X_TEMPLATE_FIELD_DIP7: {
			int w = 5 - (field_type - RTL838X_TEMPLATE_FIELD_DIP2);

			pr->dip6.s6_addr16[w] = htons(data);
			pr->dip6_m.s6_addr16[w] = htons(data_m);
			break;
		}
		case RTL838X_TEMPLATE_FIELD_IP_TOS_PROTO:
			pr->tos_proto = data;
			pr->tos_proto_m = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_L4_SPORT:
			pr->sport = data;
			pr->sport_m = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_L4_DPORT:
			pr->dport = data;
			pr->dport_m = data_m;
			break;
		case RTL838X_TEMPLATE_FIELD_ICMP_IGMP:
			pr->icmp_igmp = data;
			pr->icmp_igmp_m = data_m;
			break;
		default:
			pr_debug("%s: unknown field %d\n", __func__, field_type);
		}
	}
}

static void otto_pie_838x_read_fixed_fields(u32 r[], struct pie_rule *pr)
{
	pr->spmmask_fix = (r[6] >> 22) & 0x3;
	pr->spn = (r[6] >> 16) & 0x3f;
	pr->mgnt_vlan = (r[6] >> 15) & 1;
	pr->dmac_hit_sw = (r[6] >> 14) & 1;
	pr->not_first_frag = (r[6] >> 13) & 1;
	pr->frame_type_l4 = (r[6] >> 10) & 7;
	pr->frame_type = (r[6] >> 8) & 3;
	pr->otag_fmt = (r[6] >> 7) & 1;
	pr->itag_fmt = (r[6] >> 6) & 1;
	pr->otag_exist = (r[6] >> 5) & 1;
	pr->itag_exist = (r[6] >> 4) & 1;
	pr->frame_type_l2 = (r[6] >> 2) & 3;
	pr->tid = r[6] & 3;

	pr->spmmask_fix_m = (r[13] >> 22) & 0x3;
	pr->spn_m = (r[13] >> 16) & 0x3f;
	pr->mgnt_vlan_m = (r[13] >> 15) & 1;
	pr->dmac_hit_sw_m = (r[13] >> 14) & 1;
	pr->not_first_frag_m = (r[13] >> 13) & 1;
	pr->frame_type_l4_m = (r[13] >> 10) & 7;
	pr->frame_type_m = (r[13] >> 8) & 3;
	pr->otag_fmt_m = (r[13] >> 7) & 1;
	pr->itag_fmt_m = (r[13] >> 6) & 1;
	pr->otag_exist_m = (r[13] >> 5) & 1;
	pr->itag_exist_m = (r[13] >> 4) & 1;
	pr->frame_type_l2_m = (r[13] >> 2) & 3;
	pr->tid_m = r[13] & 3;

	pr->valid = r[14] & BIT(31);
	pr->cond_not = r[14] & BIT(30);
	pr->cond_and1 = r[14] & BIT(29);
	pr->cond_and2 = r[14] & BIT(28);
	pr->ivalid = r[14] & BIT(27);

	pr->drop = (r[17] >> 14) & 3;
	pr->fwd_sel = r[17] & BIT(13);
	pr->ovid_sel = r[17] & BIT(12);
	pr->ivid_sel = r[17] & BIT(11);
	pr->flt_sel = r[17] & BIT(10);
	pr->log_sel = r[17] & BIT(9);
	pr->rmk_sel = r[17] & BIT(8);
	pr->meter_sel = r[17] & BIT(7);
	pr->tagst_sel = r[17] & BIT(6);
	pr->mir_sel = r[17] & BIT(5);
	pr->nopri_sel = r[17] & BIT(4);
	pr->cpupri_sel = r[17] & BIT(3);
	pr->otpid_sel = r[17] & BIT(2);
	pr->itpid_sel = r[17] & BIT(1);
	pr->shaper_sel = r[17] & BIT(0);
}

static void otto_pie_838x_write_fixed_fields(u32 r[],  struct pie_rule *pr)
{
	r[6] = ((u32)(pr->spmmask_fix & 0x3)) << 22;
	r[6] |= ((u32)(pr->spn & 0x3f)) << 16;
	r[6] |= pr->mgnt_vlan ? BIT(15) : 0;
	r[6] |= pr->dmac_hit_sw ? BIT(14) : 0;
	r[6] |= pr->not_first_frag ? BIT(13) : 0;
	r[6] |= ((u32)(pr->frame_type_l4 & 0x7)) << 10;
	r[6] |= ((u32)(pr->frame_type & 0x3)) << 8;
	r[6] |= pr->otag_fmt ? BIT(7) : 0;
	r[6] |= pr->itag_fmt ? BIT(6) : 0;
	r[6] |= pr->otag_exist ? BIT(5) : 0;
	r[6] |= pr->itag_exist ? BIT(4) : 0;
	r[6] |= ((u32)(pr->frame_type_l2 & 0x3)) << 2;
	r[6] |= ((u32)(pr->tid & 0x3));

	r[13] = ((u32)(pr->spmmask_fix_m & 0x3)) << 22;
	r[13] |= ((u32)(pr->spn_m & 0x3f)) << 16;
	r[13] |= pr->mgnt_vlan_m ? BIT(15) : 0;
	r[13] |= pr->dmac_hit_sw_m ? BIT(14) : 0;
	r[13] |= pr->not_first_frag_m ? BIT(13) : 0;
	r[13] |= ((u32)(pr->frame_type_l4_m & 0x7)) << 10;
	r[13] |= ((u32)(pr->frame_type_m & 0x3)) << 8;
	r[13] |= pr->otag_fmt_m ? BIT(7) : 0;
	r[13] |= pr->itag_fmt_m ? BIT(6) : 0;
	r[13] |= pr->otag_exist_m ? BIT(5) : 0;
	r[13] |= pr->itag_exist_m ? BIT(4) : 0;
	r[13] |= ((u32)(pr->frame_type_l2_m & 0x3)) << 2;
	r[13] |= ((u32)(pr->tid_m & 0x3));

	r[14] = pr->valid ? BIT(31) : 0;
	r[14] |= pr->cond_not ? BIT(30) : 0;
	r[14] |= pr->cond_and1 ? BIT(29) : 0;
	r[14] |= pr->cond_and2 ? BIT(28) : 0;
	r[14] |= pr->ivalid ? BIT(27) : 0;

	if (pr->drop)
		r[17] = 0x1 << 14;	/* Standard drop action */
	else
		r[17] = 0;
	r[17] |= pr->fwd_sel ? BIT(13) : 0;
	r[17] |= pr->ovid_sel ? BIT(12) : 0;
	r[17] |= pr->ivid_sel ? BIT(11) : 0;
	r[17] |= pr->flt_sel ? BIT(10) : 0;
	r[17] |= pr->log_sel ? BIT(9) : 0;
	r[17] |= pr->rmk_sel ? BIT(8) : 0;
	r[17] |= pr->meter_sel ? BIT(7) : 0;
	r[17] |= pr->tagst_sel ? BIT(6) : 0;
	r[17] |= pr->mir_sel ? BIT(5) : 0;
	r[17] |= pr->nopri_sel ? BIT(4) : 0;
	r[17] |= pr->cpupri_sel ? BIT(3) : 0;
	r[17] |= pr->otpid_sel ? BIT(2) : 0;
	r[17] |= pr->itpid_sel ? BIT(1) : 0;
	r[17] |= pr->shaper_sel ? BIT(0) : 0;
}

static int otto_pie_838x_write_action(u32 r[],  struct pie_rule *pr)
{
	u16 *aif = (u16 *)&r[17];
	u16 data;
	int fields_used = 0;

	aif--;

	pr_debug("%s, at %08x\n", __func__, (u32)aif);
	/* Multiple actions can be linked to a match of a PIE rule,
	 * they have different precedence depending on their type and this precedence
	 * defines which Action Information Field (0-4) in the IACL table stores
	 * the additional data of the action (like e.g. the port number a packet is
	 * forwarded to)
	 */
	/* TODO: count bits in selectors to limit to a maximum number of actions */
	if (pr->fwd_sel) { /* Forwarding action */
		data = pr->fwd_act << 13;
		data |= pr->fwd_data;
		data |= pr->bypass_all ? BIT(12) : 0;
		data |= pr->bypass_ibc_sc ? BIT(11) : 0;
		data |= pr->bypass_igr_stp ? BIT(10) : 0;
		*aif-- = data;
		fields_used++;
	}

	if (pr->ovid_sel) { /* Outer VID action */
		data = (pr->ovid_act & 0x3) << 12;
		data |= pr->ovid_data;
		*aif-- = data;
		fields_used++;
	}

	if (pr->ivid_sel) { /* Inner VID action */
		data = (pr->ivid_act & 0x3) << 12;
		data |= pr->ivid_data;
		*aif-- = data;
		fields_used++;
	}

	if (pr->flt_sel) { /* Filter action */
		*aif-- = pr->flt_data;
		fields_used++;
	}

	if (pr->log_sel) { /* Log action */
		if (fields_used >= 4)
			return -1;
		*aif-- = pr->log_data;
		fields_used++;
	}

	if (pr->rmk_sel) { /* Remark action */
		if (fields_used >= 4)
			return -1;
		*aif-- = pr->rmk_data;
		fields_used++;
	}

	if (pr->meter_sel) { /* Meter action */
		if (fields_used >= 4)
			return -1;
		*aif-- = pr->meter_data;
		fields_used++;
	}

	if (pr->tagst_sel) { /* Egress Tag Status action */
		if (fields_used >= 4)
			return -1;
		*aif-- = pr->tagst_data;
		fields_used++;
	}

	if (pr->mir_sel) { /* Mirror action */
		if (fields_used >= 4)
			return -1;
		*aif-- = pr->mir_data;
		fields_used++;
	}

	if (pr->nopri_sel) { /* Normal Priority action */
		if (fields_used >= 4)
			return -1;
		*aif-- = pr->nopri_data;
		fields_used++;
	}

	if (pr->cpupri_sel) { /* CPU Priority action */
		if (fields_used >= 4)
			return -1;
		*aif-- = pr->cpupri_data;
		fields_used++;
	}

	if (pr->otpid_sel) { /* OTPID action */
		if (fields_used >= 4)
			return -1;
		*aif-- = pr->otpid_data;
		fields_used++;
	}

	if (pr->itpid_sel) { /* ITPID action */
		if (fields_used >= 4)
			return -1;
		*aif-- = pr->itpid_data;
		fields_used++;
	}

	if (pr->shaper_sel) { /* Traffic shaper action */
		if (fields_used >= 4)
			return -1;
		*aif-- = pr->shaper_data;
		fields_used++;
	}

	return 0;
}

static int otto_pie_838x_read_action(u32 r[], struct pie_rule *pr)
{
	u16 *aif = (u16 *)&r[17];

	/* Each selector consumes one of the four fields supported by
	 * otto_pie_838x_write_action(). The drop bits consume none.
	 */
	if (hweight32(r[17] & GENMASK(13, 0)) > 4)
		return -EIO;

	aif--;

	pr_debug("%s, at %08x\n", __func__, (u32)aif);
	if (pr->drop)
		pr_debug("%s: Action Drop: %d", __func__, pr->drop);

	if (pr->fwd_sel) { /* Forwarding action */
		pr->fwd_act = *aif >> 13;
		/* A route names an L2 entry with all 13 bits, the other actions
		 * leave bits 12:10 to the bypass flags.
		 */
		if (pr->fwd_act == PIE_ACT_ROUTE_UC) {
			pr->fwd_data = *aif-- & 0x1fff;
		} else {
			pr->fwd_data = *aif & 0x3ff;
			pr->bypass_all = *aif & BIT(12);
			pr->bypass_ibc_sc = *aif & BIT(11);
			pr->bypass_igr_stp = *aif-- & BIT(10);
			if (pr->bypass_all || pr->bypass_ibc_sc || pr->bypass_igr_stp)
				pr->bypass_sel = true;
		}
	}
	if (pr->ovid_sel) /* Outer VID action */
		pr->ovid_data = *aif--;
	if (pr->ivid_sel) /* Inner VID action */
		pr->ivid_data = *aif--;
	if (pr->flt_sel) /* Filter action */
		pr->flt_data = *aif--;
	if (pr->log_sel) /* Log action */
		pr->log_data = *aif--;
	if (pr->rmk_sel) /* Remark action */
		pr->rmk_data = *aif--;
	if (pr->meter_sel) /* Meter action */
		pr->meter_data = *aif--;
	if (pr->tagst_sel) /* Egress Tag Status action */
		pr->tagst_data = *aif--;
	if (pr->mir_sel) /* Mirror action */
		pr->mir_data = *aif--;
	if (pr->nopri_sel) /* Normal Priority action */
		pr->nopri_data = *aif--;
	if (pr->cpupri_sel) /* CPU Priority action */
		pr->cpupri_data = *aif--;
	if (pr->otpid_sel) /* OTPID action */
		pr->otpid_data = *aif--;
	if (pr->itpid_sel) /* ITPID action */
		pr->itpid_data = *aif--;
	if (pr->shaper_sel) /* Traffic shaper action */
		pr->shaper_data = *aif--;

	return 0;
}

static void otto_pie_838x_rule_dump_raw(u32 r[])
{
	pr_debug("Raw IACL table entry:\n");
	pr_debug("Match  : %08x %08x %08x %08x %08x %08x\n", r[0], r[1], r[2], r[3], r[4], r[5]);
	pr_debug("Fixed  : %08x\n", r[6]);
	pr_debug("Match M: %08x %08x %08x %08x %08x %08x\n", r[7], r[8], r[9], r[10], r[11], r[12]);
	pr_debug("Fixed M: %08x\n", r[13]);
	pr_debug("AIF    : %08x %08x %08x\n", r[14], r[15], r[16]);
	pr_debug("Sel    : %08x\n", r[17]);
}

static int otto_pie_838x_rule_read(struct otto_dsa_priv *priv, int idx, struct  pie_rule *pr)
{
	int tbl, err, block = idx / PIE_BLOCK_SIZE;
	u32 r[18], t_select;

	memset(pr, 0, sizeof(*pr));

	tbl = otto_table_acquire(RTL8380_TBL_IACL);
	if (tbl < 0)
		return tbl;

	err = regmap_read(priv->map, RTL838X_ACL_BLK_TMPLTE_CTRL(block), &t_select);
	if (!err)
		err = __otto_table_read(tbl, idx, &r);
	otto_table_release(tbl);
	if (err)
		return err;

	otto_pie_838x_read_fixed_fields(r, pr);
	if (!pr->valid)
		return 0;

	pr_debug("%s: template_selectors %08x, tid: %d\n", __func__, t_select, pr->tid);
	otto_pie_838x_rule_dump_raw(r);

	otto_pie_838x_read_templated(r, pr, rtl838x_templates[(t_select >> (pr->tid * 3)) & 0x7]);
	/* Templates 3 and 5 hold IPv4 and IPv6 rules alike */
	pr->is_ipv6 = pr->frame_type == 3 && pr->frame_type_m == 0x3;

	return otto_pie_838x_read_action(r, pr);
}

static int otto_pie_838x_rule_write(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr)
{
	int tbl = otto_table_acquire(RTL8380_TBL_IACL);
	u32 r[18];
	int err;
	int block = idx / PIE_BLOCK_SIZE;
	u32 t_select;

	regmap_read(priv->map, RTL838X_ACL_BLK_TMPLTE_CTRL(block), &t_select);

	pr_debug("%s: %d, t_select: %08x\n", __func__, idx, t_select);

	for (int i = 0; i < 18; i++)
		r[i] = 0;

	if (!pr->valid) {
		err = __otto_table_write(tbl, idx, &r);
		otto_table_release(tbl);
		return err;
	}

	otto_pie_838x_write_fixed_fields(r, pr);

	pr_debug("%s: template %d\n", __func__, (t_select >> (pr->tid * 3)) & 0x7);
	otto_pie_838x_write_templated(r, pr, rtl838x_templates[(t_select >> (pr->tid * 3)) & 0x7]);

	err = otto_pie_838x_write_action(r, pr);
	if (err) {
		pr_err("Rule actions too complex\n");
		goto errout;
	}

	err = __otto_table_write(tbl, idx, &r);
	otto_table_release(tbl);

	return err;

errout:
	/* Leave no half-built rule behind: commit an empty entry. The write
	 * used to go out with the data registers untouched, which committed
	 * whatever the previous table access had left in them.
	 */
	memset(r, 0, sizeof(r));
	__otto_table_write(tbl, idx, &r);
	otto_table_release(tbl);

	return err;
}

static bool otto_pie_838x_templ_has(int t, enum rtl838x_template_field_id field_type)
{
	enum rtl838x_template_field_id ft;

	for (int i = 0; i < N_FIXED_FIELDS; i++) {
		ft = rtl838x_templates[t][i];
		if (field_type == ft)
			return true;
	}

	return false;
}

static int otto_pie_838x_verify_template(struct pie_rule *pr, int t)
{
	if (!pr->is_ipv6 && pr->sip_m && !otto_pie_838x_templ_has(t, RTL838X_TEMPLATE_FIELD_SIP0))
		return -1;

	if (!pr->is_ipv6 && pr->dip_m && !otto_pie_838x_templ_has(t, RTL838X_TEMPLATE_FIELD_DIP0))
		return -1;

	if (pr->is_ipv6) {
		if ((pr->sip6_m.s6_addr32[0] ||
		     pr->sip6_m.s6_addr32[1] ||
		     pr->sip6_m.s6_addr32[2] ||
		     pr->sip6_m.s6_addr32[3]) &&
		    !otto_pie_838x_templ_has(t, RTL838X_TEMPLATE_FIELD_SIP2))
			return -1;
		if ((pr->dip6_m.s6_addr32[0] ||
		     pr->dip6_m.s6_addr32[1] ||
		     pr->dip6_m.s6_addr32[2] ||
		     pr->dip6_m.s6_addr32[3]) &&
		    !otto_pie_838x_templ_has(t, RTL838X_TEMPLATE_FIELD_DIP2))
			return -1;
	}

	if (ether_addr_to_u64(pr->smac_m) && !otto_pie_838x_templ_has(t, RTL838X_TEMPLATE_FIELD_SMAC0))
		return -1;

	if (ether_addr_to_u64(pr->dmac_m) && !otto_pie_838x_templ_has(t, RTL838X_TEMPLATE_FIELD_DMAC0))
		return -1;

	if (pr->itag_m && !otto_pie_838x_templ_has(t, RTL838X_TEMPLATE_FIELD_ITAG))
		return -1;

	if (pr->sport_m && !otto_pie_838x_templ_has(t, RTL838X_TEMPLATE_FIELD_L4_SPORT))
		return -1;

	if (pr->dport_m && !otto_pie_838x_templ_has(t, RTL838X_TEMPLATE_FIELD_L4_DPORT))
		return -1;

	if (pr->icmp_igmp_m && !otto_pie_838x_templ_has(t, RTL838X_TEMPLATE_FIELD_ICMP_IGMP))
		return -1;

	for (int w = 0; w < 2; w++)
		if (((pr->spm_m >> (16 * w)) & 0xffff) &&
		    !otto_pie_838x_templ_has(t, RTL838X_TEMPLATE_FIELD_SPM0 + w))
			return -1;

	/* TODO: Check more */

	return 0;
}

/* Writes a rule to entry @idx, which the caller holds in pie_use_bm and keeps
 * whatever comes of it, so that no other rule takes the entry. A failed write
 * empties the entry again.
 */
static int otto_pie_838x_rule_install(struct otto_dsa_priv *priv, struct pie_rule *pr, int idx)
{
	int block = idx / PIE_BLOCK_SIZE;
	u32 t_select;
	int j, t, err;

	regmap_read(priv->map, RTL838X_ACL_BLK_TMPLTE_CTRL(block), &t_select);
	for (j = 0; j < 3; j++) {
		t = (t_select >> (j * 3)) & 0x7;
		if (!otto_pie_838x_verify_template(pr, t))
			break;
	}
	if (j == 3)
		return -EOPNOTSUPP;

	guard(mutex)(&priv->pie_mutex);

	pr->valid = true;
	pr->tid = j;
	pr->tid_m = 0x3;
	pr->id = idx;

	if (block < RTL838X_HOLD_FIRST)
		otto_pie_838x_lookup_enable(priv, idx);
	err = otto_pie_838x_rule_write(priv, idx, pr);
	if (err) {
		struct pie_rule none = {};

		otto_pie_838x_rule_write(priv, idx, &none);
	}

	return err;
}

static int otto_pie_838x_rule_add(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	u32 t_select;
	int idx, block, j;

	pr_debug("In %s\n", __func__);

	mutex_lock(&priv->pie_mutex);

	for (block = 0; block < priv->pie->n_blocks; block++) {
		for (j = 0; j < 3; j++) {
			int t;

			regmap_read(priv->map, RTL838X_ACL_BLK_TMPLTE_CTRL(block), &t_select);
			t = (t_select >> (j * 3)) & 0x7;

			pr_debug("Testing block %d, template %d, template id %d\n", block, j, t);
			if (!otto_pie_838x_verify_template(pr, t)) {
				idx = otto_pie_find_free_slot(priv, block);
				if (idx >= 0)
					break;
			}
		}
		if (j < 3)
			break;
	}

	if (block >= priv->pie->n_blocks) {
		mutex_unlock(&priv->pie_mutex);
		return -EOPNOTSUPP;
	}

	pr_debug("Using block: %d, index %d, template-id %d\n", block, idx, j);
	set_bit(idx, priv->pie_use_bm);

	pr->valid = true;
	pr->tid = j;  /* Mapped to template number */
	pr->tid_m = 0x3;
	pr->id = idx;

	otto_pie_838x_lookup_enable(priv, idx);
	otto_pie_838x_rule_write(priv, idx, pr);

	mutex_unlock(&priv->pie_mutex);

	return 0;
}

static void otto_pie_838x_rule_rm(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	int idx = pr->id;

	guard(mutex)(&priv->pie_mutex);

	if (!otto_pie_838x_rule_del(priv, idx, idx))
		clear_bit(idx, priv->pie_use_bm);
}

/* Initializes the Packet Inspection Engine:
 * powers it up, enables default matching templates for all blocks
 * and clears all rules possibly installed by u-boot
 */
static int otto_pie_838x_init(struct otto_dsa_priv *priv)
{
	u8 fields[N_FIXED_FIELDS];
	u32 template_selectors;
	int err;

	mutex_init(&priv->pie_mutex);

	guard(mutex)(&priv->pie_mutex);

	/* Enable ACL lookup on all ports, including CPU_PORT */
	for (int i = 0; i <= priv->r->cpu_port; i++)
		regmap_write(priv->map, RTL838X_ACL_PORT_LOOKUP_CTRL(i), 1);

	/* Power on all PIE blocks */
	for (int i = 0; i < priv->pie->n_blocks; i++)
		regmap_write_bits(priv->map, RTL838X_ACL_BLK_PWR_CTRL, BIT(i), BIT(i));

	/* Include IPG in metering */
	regmap_write(priv->map, RTL838X_METER_GLB_CTRL, 1);

	/* Delete all present rules */
	err = otto_pie_838x_rule_del(priv, 0, priv->pie->n_blocks * PIE_BLOCK_SIZE - 1);
	if (err)
		return err;

	/* Routing bypasses source port filter */
	regmap_write_bits(priv->map, RTL838X_DMY_REG27, 1, 1);

	for (int i = 0; i < N_FIXED_FIELDS; i++)
		fields[i] = rtl838x_templates[PIE_USER_TEMPLATE][i];
	err = otto_pie_user_template_write(priv, RTL838X_ACL_TMPLTE_CTRL(PIE_USER_TEMPLATE),
					   fields);
	if (err) {
		dev_err(priv->dev, "PIE user template %d not set up\n", PIE_USER_TEMPLATE);
		return err;
	}

	/* Keep the gate, temporary traps and routes out of the tc allocator. */
	bitmap_set(priv->pie_use_bm, RTL838X_GATE_FIRST * PIE_BLOCK_SIZE,
		   (priv->pie->n_blocks - RTL838X_GATE_FIRST) * PIE_BLOCK_SIZE);

	for (int i = 0; i < priv->pie->n_blocks; i++) {
		if (i >= RTL838X_HOLD_FIRST)
			template_selectors = PIE_USER_TEMPLATE | (PIE_USER_TEMPLATE << 3) |
					     (PIE_USER_TEMPLATE << 6);
		else if (i >= RTL838X_GATE_FIRST)
			template_selectors = 0;
		else if (i & 1)
			template_selectors = (3 << 3) | (4 << 6);
		else
			template_selectors = (1 << 3) | (2 << 6);

		err = regmap_write(priv->map, RTL838X_ACL_BLK_TMPLTE_CTRL(i), template_selectors);
		if (err)
			return err;
	}

	/* Group each pair of physical blocks together to a logical block */
	return regmap_write(priv->map, RTL838X_ACL_BLK_GROUP_CTRL, 0b10101010101);
}

const struct otto_pie_cfg otto_pie_838x_cfg = {
	.cls_flower = true,
	.gate_rules = 2 * PIE_BLOCK_SIZE,	/* a logical block */
	.hold_rules = 2 * PIE_BLOCK_SIZE,
	.l3_first = RTL838X_PREFIX_FIRST * PIE_BLOCK_SIZE,
	.n_blocks = 12,

	.init = otto_pie_838x_init,
	.rule_add = otto_pie_838x_rule_add,
	.rule_install = otto_pie_838x_rule_install,
	.rule_read = otto_pie_838x_rule_read,
	.rule_rm = otto_pie_838x_rule_rm,
	.rule_write = otto_pie_838x_rule_write,
};

/* RTL839X */

/* Blocks 0..3 are for ingress tc, 4 for the tag gate. The two temporary
 * traps must precede all route rules and have independent lookup bits.
 * Keep all four prefix blocks and move the ingress/egress boundary by two.
 * The CPU tag decoder treats the traps as L3, just like the prefix rules.
 */
#define RTL839X_HOLD_FIRST	(RTL839X_PIE_L3_FIRST / PIE_BLOCK_SIZE)
#define RTL839X_PREFIX_FIRST	(RTL839X_HOLD_FIRST + 2)
#define RTL839X_PIE_CUTLINE	(RTL839X_PREFIX_FIRST + PIE_L3_RULES / PIE_BLOCK_SIZE)

/* Definition of the RTL839X-specific template field IDs as used in the PIE */
enum rtl839x_template_field_id {
	RTL839X_TEMPLATE_FIELD_SPMMASK = 0,
	RTL839X_TEMPLATE_FIELD_SPM0 = 1,		/* Source portmask ports 0-15 */
	RTL839X_TEMPLATE_FIELD_SPM1 = 2,		/* Source portmask ports 16-31 */
	RTL839X_TEMPLATE_FIELD_SPM2 = 3,		/* Source portmask ports 32-47 */
	RTL839X_TEMPLATE_FIELD_SPM3 = 4,		/* Source portmask ports 48-56 */
	RTL839X_TEMPLATE_FIELD_DMAC0 = 5,		/* Destination MAC [15:0] */
	RTL839X_TEMPLATE_FIELD_DMAC1 = 6,		/* Destination MAC [31:16] */
	RTL839X_TEMPLATE_FIELD_DMAC2 = 7,		/* Destination MAC [47:32] */
	RTL839X_TEMPLATE_FIELD_SMAC0 = 8,		/* Source MAC [15:0] */
	RTL839X_TEMPLATE_FIELD_SMAC1 = 9,		/* Source MAC [31:16] */
	RTL839X_TEMPLATE_FIELD_SMAC2 = 10,		/* Source MAC [47:32] */
	RTL839X_TEMPLATE_FIELD_ETHERTYPE = 11,		/* Ethernet frame type field */
	/* Field-ID 12 is not used */
	RTL839X_TEMPLATE_FIELD_OTAG = 13,
	RTL839X_TEMPLATE_FIELD_ITAG = 14,
	RTL839X_TEMPLATE_FIELD_SIP0 = 15,
	RTL839X_TEMPLATE_FIELD_SIP1 = 16,
	RTL839X_TEMPLATE_FIELD_DIP0 = 17,
	RTL839X_TEMPLATE_FIELD_DIP1 = 18,
	RTL839X_TEMPLATE_FIELD_IP_TOS_PROTO = 19,
	RTL839X_TEMPLATE_FIELD_IP_FLAG = 20,
	RTL839X_TEMPLATE_FIELD_L4_SPORT = 21,
	RTL839X_TEMPLATE_FIELD_L4_DPORT = 22,
	RTL839X_TEMPLATE_FIELD_L34_HEADER = 23,
	RTL839X_TEMPLATE_FIELD_ICMP_IGMP = 24,
	RTL839X_TEMPLATE_FIELD_VID_RANG0 = 25,
	RTL839X_TEMPLATE_FIELD_VID_RANG1 = 26,
	RTL839X_TEMPLATE_FIELD_L4_PORT_RANG = 27,
	RTL839X_TEMPLATE_FIELD_FIELD_SELECTOR_VALID = 28,
	RTL839X_TEMPLATE_FIELD_FIELD_SELECTOR_0 = 29,
	RTL839X_TEMPLATE_FIELD_FIELD_SELECTOR_1 = 30,
	RTL839X_TEMPLATE_FIELD_FIELD_SELECTOR_2 = 31,
	RTL839X_TEMPLATE_FIELD_FIELD_SELECTOR_3 = 32,
	RTL839X_TEMPLATE_FIELD_FIELD_SELECTOR_4 = 33,
	RTL839X_TEMPLATE_FIELD_FIELD_SELECTOR_5 = 34,
	RTL839X_TEMPLATE_FIELD_SIP2 = 35,
	RTL839X_TEMPLATE_FIELD_SIP3 = 36,
	RTL839X_TEMPLATE_FIELD_SIP4 = 37,
	RTL839X_TEMPLATE_FIELD_SIP5 = 38,
	RTL839X_TEMPLATE_FIELD_SIP6 = 39,
	RTL839X_TEMPLATE_FIELD_SIP7 = 40,
	RTL839X_TEMPLATE_FIELD_OLABEL = 41,
	RTL839X_TEMPLATE_FIELD_ILABEL = 42,
	RTL839X_TEMPLATE_FIELD_OILABEL = 43,
	RTL839X_TEMPLATE_FIELD_DPMMASK = 44,
	RTL839X_TEMPLATE_FIELD_DPM0 = 45,
	RTL839X_TEMPLATE_FIELD_DPM1 = 46,
	RTL839X_TEMPLATE_FIELD_DPM2 = 47,
	RTL839X_TEMPLATE_FIELD_DPM3 = 48,
	RTL839X_TEMPLATE_FIELD_L2DPM0 = 49,
	RTL839X_TEMPLATE_FIELD_L2DPM1 = 50,
	RTL839X_TEMPLATE_FIELD_L2DPM2 = 51,
	RTL839X_TEMPLATE_FIELD_L2DPM3 = 52,
	RTL839X_TEMPLATE_FIELD_IVLAN = 53,
	RTL839X_TEMPLATE_FIELD_OVLAN = 54,
	RTL839X_TEMPLATE_FIELD_FWD_VID = 55,
	RTL839X_TEMPLATE_FIELD_DIP2 = 56,
	RTL839X_TEMPLATE_FIELD_DIP3 = 57,
	RTL839X_TEMPLATE_FIELD_DIP4 = 58,
	RTL839X_TEMPLATE_FIELD_DIP5 = 59,
	RTL839X_TEMPLATE_FIELD_DIP6 = 60,
	RTL839X_TEMPLATE_FIELD_DIP7 = 61,
};

/* Templates 0-4 are predefined in the SoC; otto_pie_839x_init() sets up user template 5 */
#define RTL839X_N_TEMPLATES 6
static enum rtl839x_template_field_id rtl839x_templates[RTL839X_N_TEMPLATES][N_FIXED_FIELDS] = {
	{
	  RTL839X_TEMPLATE_FIELD_SPM0, RTL839X_TEMPLATE_FIELD_SPM1, RTL839X_TEMPLATE_FIELD_ITAG,
	  RTL839X_TEMPLATE_FIELD_SMAC0, RTL839X_TEMPLATE_FIELD_SMAC1, RTL839X_TEMPLATE_FIELD_SMAC2,
	  RTL839X_TEMPLATE_FIELD_DMAC0, RTL839X_TEMPLATE_FIELD_DMAC1, RTL839X_TEMPLATE_FIELD_DMAC2,
	  RTL839X_TEMPLATE_FIELD_ETHERTYPE, RTL839X_TEMPLATE_FIELD_SPM2, RTL839X_TEMPLATE_FIELD_SPM3
	}, {
	  RTL839X_TEMPLATE_FIELD_SIP0, RTL839X_TEMPLATE_FIELD_SIP1, RTL839X_TEMPLATE_FIELD_DIP0,
	  RTL839X_TEMPLATE_FIELD_DIP1, RTL839X_TEMPLATE_FIELD_IP_TOS_PROTO, RTL839X_TEMPLATE_FIELD_L4_SPORT,
	  RTL839X_TEMPLATE_FIELD_L4_DPORT, RTL839X_TEMPLATE_FIELD_ICMP_IGMP, RTL839X_TEMPLATE_FIELD_SPM0,
	  RTL839X_TEMPLATE_FIELD_SPM1, RTL839X_TEMPLATE_FIELD_SPM2, RTL839X_TEMPLATE_FIELD_SPM3
	}, {
	  RTL839X_TEMPLATE_FIELD_DMAC0, RTL839X_TEMPLATE_FIELD_DMAC1, RTL839X_TEMPLATE_FIELD_DMAC2,
	  RTL839X_TEMPLATE_FIELD_ITAG, RTL839X_TEMPLATE_FIELD_ETHERTYPE, RTL839X_TEMPLATE_FIELD_IP_TOS_PROTO,
	  RTL839X_TEMPLATE_FIELD_L4_DPORT, RTL839X_TEMPLATE_FIELD_L4_SPORT, RTL839X_TEMPLATE_FIELD_SIP0,
	  RTL839X_TEMPLATE_FIELD_SIP1, RTL839X_TEMPLATE_FIELD_DIP0, RTL839X_TEMPLATE_FIELD_DIP1
	}, {
	  RTL839X_TEMPLATE_FIELD_DIP0, RTL839X_TEMPLATE_FIELD_DIP1, RTL839X_TEMPLATE_FIELD_DIP2,
	  RTL839X_TEMPLATE_FIELD_DIP3, RTL839X_TEMPLATE_FIELD_DIP4, RTL839X_TEMPLATE_FIELD_DIP5,
	  RTL839X_TEMPLATE_FIELD_DIP6, RTL839X_TEMPLATE_FIELD_DIP7, RTL839X_TEMPLATE_FIELD_L4_DPORT,
	  RTL839X_TEMPLATE_FIELD_L4_SPORT, RTL839X_TEMPLATE_FIELD_ICMP_IGMP, RTL839X_TEMPLATE_FIELD_IP_TOS_PROTO
	}, {
	  RTL839X_TEMPLATE_FIELD_SIP0, RTL839X_TEMPLATE_FIELD_SIP1, RTL839X_TEMPLATE_FIELD_SIP2,
	  RTL839X_TEMPLATE_FIELD_SIP3, RTL839X_TEMPLATE_FIELD_SIP4, RTL839X_TEMPLATE_FIELD_SIP5,
	  RTL839X_TEMPLATE_FIELD_SIP6, RTL839X_TEMPLATE_FIELD_SIP7, RTL839X_TEMPLATE_FIELD_SPM0,
	  RTL839X_TEMPLATE_FIELD_SPM1, RTL839X_TEMPLATE_FIELD_SPM2, RTL839X_TEMPLATE_FIELD_SPM3
	}, {
	  /* User template 5: an IPv4 or IPv6 destination and the source port mask. Every field
	   * sits where the hardware allows it (SDK dal_cypress_acl.c).
	   */
	  RTL839X_TEMPLATE_FIELD_DIP0, RTL839X_TEMPLATE_FIELD_DIP1, RTL839X_TEMPLATE_FIELD_DIP2,
	  RTL839X_TEMPLATE_FIELD_DIP3, RTL839X_TEMPLATE_FIELD_DIP4, RTL839X_TEMPLATE_FIELD_DIP5,
	  RTL839X_TEMPLATE_FIELD_DIP6, RTL839X_TEMPLATE_FIELD_DIP7, RTL839X_TEMPLATE_FIELD_SPM0,
	  RTL839X_TEMPLATE_FIELD_SPM1, RTL839X_TEMPLATE_FIELD_SPM2, RTL839X_TEMPLATE_FIELD_SPM3
	},
};

int otto_pie_839x_l3_lookup(struct otto_dsa_priv *priv, u8 families)
{
	return otto_pie_83xx_l3_lookup(priv, families, RTL839X_ACL_BLK_LOOKUP_CTRL,
				       RTL839X_HOLD_FIRST);
}

static void otto_pie_839x_lookup_enable(struct otto_dsa_priv *priv, int index)
{
	int block = index / PIE_BLOCK_SIZE;

	regmap_write_bits(priv->map, RTL839X_ACL_BLK_LOOKUP_CTRL, BIT(block), BIT(block));
}

/* Delete a range of Packet Inspection Engine rules */
static int otto_pie_839x_rule_del(struct otto_dsa_priv *priv, int index_from, int index_to)
{
	u32 v = (index_from << 1) | (index_to << 13) | BIT(0);
	int err;

	pr_debug("%s: from %d to %d\n", __func__, index_from, index_to);
	lockdep_assert_held(&priv->pie_mutex);

	/* Write from-to and execute bit into control register */
	err = regmap_write(priv->map, RTL839X_ACL_CLR_CTRL, v);
	if (err)
		goto out;

	err = regmap_read_poll_timeout(priv->map, RTL839X_ACL_CLR_CTRL, v,
				       !(v & BIT(0)), 10, 100000);

out:
	if (err) {
		/* The command may still be pending: do not reuse any affected ID. */
		bitmap_set(priv->pie_use_bm, index_from, index_to - index_from + 1);
		dev_err(priv->dev, "PIE rule deletion failed: %d\n", err);
	}

	return err;
}

/* Reads the intermediate representation of the templated match-fields of the
 * PIE rule in the pie_rule structure and fills in the raw data fields in the
 * raw register space r[].
 * The register space configuration size is identical for the RTL8380/90 and RTL9300,
 * however the RTL9310 has 2 more registers / fields and the physical field-ids are different
 * on all SoCs
 * On the RTL8390 the template mask registers are not word-aligned!
 */
static void otto_pie_839x_write_templated(u32 r[], struct pie_rule *pr, enum rtl839x_template_field_id t[])
{
	for (int i = 0; i < N_FIXED_FIELDS; i++) {
		enum rtl839x_template_field_id field_type = t[i];
		u16 data = 0, data_m = 0;
		int word;

		switch (field_type) {
		case RTL839X_TEMPLATE_FIELD_SPM0:
			data = pr->spm;
			data_m = pr->spm_m;
			break;
		case RTL839X_TEMPLATE_FIELD_SPM1:
			data = pr->spm >> 16;
			data_m = pr->spm_m >> 16;
			break;
		case RTL839X_TEMPLATE_FIELD_SPM2:
			data = pr->spm >> 32;
			data_m = pr->spm_m >> 32;
			break;
		case RTL839X_TEMPLATE_FIELD_SPM3:
			data = pr->spm >> 48;
			data_m = pr->spm_m >> 48;
			break;
		case RTL839X_TEMPLATE_FIELD_OTAG:
			data = pr->otag;
			data_m = pr->otag_m;
			break;
		case RTL839X_TEMPLATE_FIELD_SMAC0:
			data = pr->smac[4];
			data = (data << 8) | pr->smac[5];
			data_m = pr->smac_m[4];
			data_m = (data_m << 8) | pr->smac_m[5];
			break;
		case RTL839X_TEMPLATE_FIELD_SMAC1:
			data = pr->smac[2];
			data = (data << 8) | pr->smac[3];
			data_m = pr->smac_m[2];
			data_m = (data_m << 8) | pr->smac_m[3];
			break;
		case RTL839X_TEMPLATE_FIELD_SMAC2:
			data = pr->smac[0];
			data = (data << 8) | pr->smac[1];
			data_m = pr->smac_m[0];
			data_m = (data_m << 8) | pr->smac_m[1];
			break;
		case RTL839X_TEMPLATE_FIELD_DMAC0:
			data = pr->dmac[4];
			data = (data << 8) | pr->dmac[5];
			data_m = pr->dmac_m[4];
			data_m = (data_m << 8) | pr->dmac_m[5];
			break;
		case RTL839X_TEMPLATE_FIELD_DMAC1:
			data = pr->dmac[2];
			data = (data << 8) | pr->dmac[3];
			data_m = pr->dmac_m[2];
			data_m = (data_m << 8) | pr->dmac_m[3];
			break;
		case RTL839X_TEMPLATE_FIELD_DMAC2:
			data = pr->dmac[0];
			data = (data << 8) | pr->dmac[1];
			data_m = pr->dmac_m[0];
			data_m = (data_m << 8) | pr->dmac_m[1];
			break;
		case RTL839X_TEMPLATE_FIELD_ETHERTYPE:
			data = pr->ethertype;
			data_m = pr->ethertype_m;
			break;
		case RTL839X_TEMPLATE_FIELD_ITAG:
			data = pr->itag;
			data_m = pr->itag_m;
			break;
		case RTL839X_TEMPLATE_FIELD_SIP0:
			if (pr->is_ipv6) {
				data = ntohs(pr->sip6.s6_addr16[7]);
				data_m = ntohs(pr->sip6_m.s6_addr16[7]);
			} else {
				data = pr->sip;
				data_m = pr->sip_m;
			}
			break;
		case RTL839X_TEMPLATE_FIELD_SIP1:
			if (pr->is_ipv6) {
				data = ntohs(pr->sip6.s6_addr16[6]);
				data_m = ntohs(pr->sip6_m.s6_addr16[6]);
			} else {
				data = pr->sip >> 16;
				data_m = pr->sip_m >> 16;
			}
			break;
		case RTL839X_TEMPLATE_FIELD_SIP2:
		case RTL839X_TEMPLATE_FIELD_SIP3:
		case RTL839X_TEMPLATE_FIELD_SIP4:
		case RTL839X_TEMPLATE_FIELD_SIP5:
		case RTL839X_TEMPLATE_FIELD_SIP6:
		case RTL839X_TEMPLATE_FIELD_SIP7:
			word = 5 - (field_type - RTL839X_TEMPLATE_FIELD_SIP2);
			data = ntohs(pr->sip6.s6_addr16[word]);
			data_m = ntohs(pr->sip6_m.s6_addr16[word]);
			break;
		case RTL839X_TEMPLATE_FIELD_DIP0:
			if (pr->is_ipv6) {
				data = ntohs(pr->dip6.s6_addr16[7]);
				data_m = ntohs(pr->dip6_m.s6_addr16[7]);
			} else {
				data = pr->dip;
				data_m = pr->dip_m;
			}
			break;
		case RTL839X_TEMPLATE_FIELD_DIP1:
			if (pr->is_ipv6) {
				data = ntohs(pr->dip6.s6_addr16[6]);
				data_m = ntohs(pr->dip6_m.s6_addr16[6]);
			} else {
				data = pr->dip >> 16;
				data_m = pr->dip_m >> 16;
			}
			break;
		case RTL839X_TEMPLATE_FIELD_DIP2:
		case RTL839X_TEMPLATE_FIELD_DIP3:
		case RTL839X_TEMPLATE_FIELD_DIP4:
		case RTL839X_TEMPLATE_FIELD_DIP5:
		case RTL839X_TEMPLATE_FIELD_DIP6:
		case RTL839X_TEMPLATE_FIELD_DIP7:
			word = 5 - (field_type - RTL839X_TEMPLATE_FIELD_DIP2);
			data = ntohs(pr->dip6.s6_addr16[word]);
			data_m = ntohs(pr->dip6_m.s6_addr16[word]);
			break;
		case RTL839X_TEMPLATE_FIELD_IP_TOS_PROTO:
			data = pr->tos_proto;
			data_m = pr->tos_proto_m;
			break;
		case RTL839X_TEMPLATE_FIELD_L4_SPORT:
			data = pr->sport;
			data_m = pr->sport_m;
			break;
		case RTL839X_TEMPLATE_FIELD_L4_DPORT:
			data = pr->dport;
			data_m = pr->dport_m;
			break;
		case RTL839X_TEMPLATE_FIELD_ICMP_IGMP:
			/* The RTL839x holds the type in the low byte */
			data = swab16(pr->icmp_igmp);
			data_m = swab16(pr->icmp_igmp_m);
			break;
		default:
			pr_debug("%s: unknown field %d\n", __func__, field_type);
		}

		/* On the RTL8390, the mask fields are not word aligned! */
		if (!(i % 2)) {
			r[5 - i / 2] = data;
			r[12 - i / 2] |= ((u32)data_m << 8);
		} else {
			r[5 - i / 2] |= ((u32)data) << 16;
			r[12 - i / 2] |= ((u32)data_m) << 24;
			r[11 - i / 2] |= ((u32)data_m) >> 8;
		}
	}
}

/* Creates the intermediate representation of the templated match-fields of the
 * PIE rule in the pie_rule structure by reading the raw data fields in the
 * raw register space r[].
 * The register space configuration size is identical for the RTL8380/90 and RTL9300,
 * however the RTL9310 has 2 more registers / fields and the physical field-ids
 * On the RTL8390 the template mask registers are not word-aligned!
 */
static void otto_pie_839x_read_templated(u32 r[], struct pie_rule *pr, enum rtl839x_template_field_id t[])
{
	for (int i = 0; i < N_FIXED_FIELDS; i++) {
		enum rtl839x_template_field_id field_type = t[i];
		u16 data, data_m;

		if (!(i % 2)) {
			data = r[5 - i / 2];
			data_m = r[12 - i / 2] >> 8;
		} else {
			data = r[5 - i / 2] >> 16;
			data_m = (r[12 - i / 2] >> 24) | (r[11 - i / 2] << 8);
		}

		switch (field_type) {
		case RTL839X_TEMPLATE_FIELD_SPM0:
		case RTL839X_TEMPLATE_FIELD_SPM1:
		case RTL839X_TEMPLATE_FIELD_SPM2:
		case RTL839X_TEMPLATE_FIELD_SPM3: {
			int shift = 16 * (field_type - RTL839X_TEMPLATE_FIELD_SPM0);

			pr->spm |= (u64)data << shift;
			pr->spm_m |= (u64)data_m << shift;
			break;
		}
		case RTL839X_TEMPLATE_FIELD_OTAG:
			pr->otag = data;
			pr->otag_m = data_m;
			break;
		case RTL839X_TEMPLATE_FIELD_SMAC0:
			pr->smac[4] = data >> 8;
			pr->smac[5] = data;
			pr->smac_m[4] = data_m >> 8;
			pr->smac_m[5] = data_m;
			break;
		case RTL839X_TEMPLATE_FIELD_SMAC1:
			pr->smac[2] = data >> 8;
			pr->smac[3] = data;
			pr->smac_m[2] = data_m >> 8;
			pr->smac_m[3] = data_m;
			break;
		case RTL839X_TEMPLATE_FIELD_SMAC2:
			pr->smac[0] = data >> 8;
			pr->smac[1] = data;
			pr->smac_m[0] = data_m >> 8;
			pr->smac_m[1] = data_m;
			break;
		case RTL839X_TEMPLATE_FIELD_DMAC0:
			pr->dmac[4] = data >> 8;
			pr->dmac[5] = data;
			pr->dmac_m[4] = data_m >> 8;
			pr->dmac_m[5] = data_m;
			break;
		case RTL839X_TEMPLATE_FIELD_DMAC1:
			pr->dmac[2] = data >> 8;
			pr->dmac[3] = data;
			pr->dmac_m[2] = data_m >> 8;
			pr->dmac_m[3] = data_m;
			break;
		case RTL839X_TEMPLATE_FIELD_DMAC2:
			pr->dmac[0] = data >> 8;
			pr->dmac[1] = data;
			pr->dmac_m[0] = data_m >> 8;
			pr->dmac_m[1] = data_m;
			break;
		case RTL839X_TEMPLATE_FIELD_ETHERTYPE:
			pr->ethertype = data;
			pr->ethertype_m = data_m;
			break;
		case RTL839X_TEMPLATE_FIELD_ITAG:
			pr->itag = data;
			pr->itag_m = data_m;
			break;
		case RTL839X_TEMPLATE_FIELD_SIP0:
			pr->sip = (pr->sip & 0xffff0000) | data;
			pr->sip_m = (pr->sip_m & 0xffff0000) | data_m;
			pr->sip6.s6_addr16[7] = htons(data);
			pr->sip6_m.s6_addr16[7] = htons(data_m);
			break;

		case RTL839X_TEMPLATE_FIELD_SIP1:
			pr->sip = (pr->sip & 0xffff) | ((u32)data << 16);
			pr->sip_m = (pr->sip_m & 0xffff) | ((u32)data_m << 16);
			pr->sip6.s6_addr16[6] = htons(data);
			pr->sip6_m.s6_addr16[6] = htons(data_m);
			break;

		case RTL839X_TEMPLATE_FIELD_SIP2:
		case RTL839X_TEMPLATE_FIELD_SIP3:
		case RTL839X_TEMPLATE_FIELD_SIP4:
		case RTL839X_TEMPLATE_FIELD_SIP5:
		case RTL839X_TEMPLATE_FIELD_SIP6:
		case RTL839X_TEMPLATE_FIELD_SIP7: {
			int w = 5 - (field_type - RTL839X_TEMPLATE_FIELD_SIP2);

			pr->sip6.s6_addr16[w] = htons(data);
			pr->sip6_m.s6_addr16[w] = htons(data_m);
			break;
		}

		case RTL839X_TEMPLATE_FIELD_DIP0:
			pr->dip = (pr->dip & 0xffff0000) | data;
			pr->dip_m = (pr->dip_m & 0xffff0000) | data_m;
			pr->dip6.s6_addr16[7] = htons(data);
			pr->dip6_m.s6_addr16[7] = htons(data_m);
			break;

		case RTL839X_TEMPLATE_FIELD_DIP1:
			pr->dip = (pr->dip & 0xffff) | ((u32)data << 16);
			pr->dip_m = (pr->dip_m & 0xffff) | ((u32)data_m << 16);
			pr->dip6.s6_addr16[6] = htons(data);
			pr->dip6_m.s6_addr16[6] = htons(data_m);
			break;

		case RTL839X_TEMPLATE_FIELD_DIP2:
		case RTL839X_TEMPLATE_FIELD_DIP3:
		case RTL839X_TEMPLATE_FIELD_DIP4:
		case RTL839X_TEMPLATE_FIELD_DIP5:
		case RTL839X_TEMPLATE_FIELD_DIP6:
		case RTL839X_TEMPLATE_FIELD_DIP7: {
			int w = 5 - (field_type - RTL839X_TEMPLATE_FIELD_DIP2);

			pr->dip6.s6_addr16[w] = htons(data);
			pr->dip6_m.s6_addr16[w] = htons(data_m);
			break;
		}
		case RTL839X_TEMPLATE_FIELD_IP_TOS_PROTO:
			pr->tos_proto = data;
			pr->tos_proto_m = data_m;
			break;
		case RTL839X_TEMPLATE_FIELD_L4_SPORT:
			pr->sport = data;
			pr->sport_m = data_m;
			break;
		case RTL839X_TEMPLATE_FIELD_L4_DPORT:
			pr->dport = data;
			pr->dport_m = data_m;
			break;
		case RTL839X_TEMPLATE_FIELD_ICMP_IGMP:
			pr->icmp_igmp = swab16(data);
			pr->icmp_igmp_m = swab16(data_m);
			break;
		default:
			pr_debug("%s: unknown field %d\n", __func__, field_type);
		}
	}
}

static void otto_pie_839x_read_fixed_fields(u32 r[], struct pie_rule *pr)
{
	pr->spmmask_fix = (r[6] >> 30) & 0x3;
	pr->spn = (r[6] >> 24) & 0x3f;
	pr->mgnt_vlan = (r[6] >> 23) & 1;
	pr->dmac_hit_sw = (r[6] >> 22) & 1;
	pr->not_first_frag = (r[6] >> 21) & 1;
	pr->frame_type_l4 = (r[6] >> 18) & 7;
	pr->frame_type = (r[6] >> 16) & 3;
	pr->otag_fmt = (r[6] >> 15) & 1;
	pr->itag_fmt = (r[6] >> 14) & 1;
	pr->otag_exist = (r[6] >> 13) & 1;
	pr->itag_exist = (r[6] >> 12) & 1;
	pr->frame_type_l2 = (r[6] >> 10) & 3;
	pr->tid = (r[6] >> 8) & 3;

	pr->spmmask_fix_m = (r[12] >> 6) & 0x3;
	pr->spn_m = r[12]  & 0x3f;
	pr->mgnt_vlan_m = (r[13] >> 31) & 1;
	pr->dmac_hit_sw_m = (r[13] >> 30) & 1;
	pr->not_first_frag_m = (r[13] >> 29) & 1;
	pr->frame_type_l4_m = (r[13] >> 26) & 7;
	pr->frame_type_m = (r[13] >> 24) & 3;
	pr->otag_fmt_m = (r[13] >> 23) & 1;
	pr->itag_fmt_m = (r[13] >> 22) & 1;
	pr->otag_exist_m = (r[13] >> 21) & 1;
	pr->itag_exist_m = (r[13] >> 20) & 1;
	pr->frame_type_l2_m = (r[13] >> 18) & 3;
	pr->tid_m = (r[13] >> 16) & 3;

	pr->valid = r[13] & BIT(15);
	pr->cond_not = r[13] & BIT(14);
	pr->cond_and1 = r[13] & BIT(13);
	pr->cond_and2 = r[13] & BIT(12);
}

static void otto_pie_839x_write_fixed_fields(u32 r[],  struct pie_rule *pr)
{
	r[6] = ((u32)(pr->spmmask_fix & 0x3)) << 30;
	r[6] |= ((u32)(pr->spn & 0x3f)) << 24;
	r[6] |= pr->mgnt_vlan ? BIT(23) : 0;
	r[6] |= pr->dmac_hit_sw ? BIT(22) : 0;
	r[6] |= pr->not_first_frag ? BIT(21) : 0;
	r[6] |= ((u32)(pr->frame_type_l4 & 0x7)) << 18;
	r[6] |= ((u32)(pr->frame_type & 0x3)) << 16;
	r[6] |= pr->otag_fmt ? BIT(15) : 0;
	r[6] |= pr->itag_fmt ? BIT(14) : 0;
	r[6] |= pr->otag_exist ? BIT(13) : 0;
	r[6] |= pr->itag_exist ? BIT(12) : 0;
	r[6] |= ((u32)(pr->frame_type_l2 & 0x3)) << 10;
	r[6] |= ((u32)(pr->tid & 0x3)) << 8;

	r[12] |= ((u32)(pr->spmmask_fix_m & 0x3)) << 6;
	r[12] |= (u32)(pr->spn_m & 0x3f);
	r[13] |= pr->mgnt_vlan_m ? BIT(31) : 0;
	r[13] |= pr->dmac_hit_sw_m ? BIT(30) : 0;
	r[13] |= pr->not_first_frag_m ? BIT(29) : 0;
	r[13] |= ((u32)(pr->frame_type_l4_m & 0x7)) << 26;
	r[13] |= ((u32)(pr->frame_type_m & 0x3)) << 24;
	r[13] |= pr->otag_fmt_m ? BIT(23) : 0;
	r[13] |= pr->itag_fmt_m ? BIT(22) : 0;
	r[13] |= pr->otag_exist_m ? BIT(21) : 0;
	r[13] |= pr->itag_exist_m ? BIT(20) : 0;
	r[13] |= ((u32)(pr->frame_type_l2_m & 0x3)) << 18;
	r[13] |= ((u32)(pr->tid_m & 0x3)) << 16;

	r[13] |= pr->valid ? BIT(15) : 0;
	r[13] |= pr->cond_not ? BIT(14) : 0;
	r[13] |= pr->cond_and1 ? BIT(13) : 0;
	r[13] |= pr->cond_and2 ? BIT(12) : 0;
}

static void otto_pie_839x_write_action(u32 r[],  struct pie_rule *pr)
{
	if (pr->drop) {
		r[13] |= 0x9;	/* Set ACT_MASK_FWD & FWD_ACT = DROP */
		r[13] |= BIT(3);
	} else {
		r[13] |= pr->fwd_sel ? BIT(3) : 0;
		r[13] |= pr->fwd_act;
	}
	r[13] |= pr->bypass_sel ? BIT(11) : 0;
	r[13] |= pr->mpls_sel ? BIT(10) : 0;
	r[13] |= pr->nopri_sel ? BIT(9) : 0;
	r[13] |= pr->ovid_sel ? BIT(8) : 0;
	r[13] |= pr->ivid_sel ? BIT(7) : 0;
	r[13] |= pr->meter_sel ? BIT(6) : 0;
	r[13] |= pr->mir_sel ? BIT(5) : 0;
	r[13] |= pr->log_sel ? BIT(4) : 0;

	r[14] |= ((u32)(pr->fwd_data & 0x3fff)) << 18;
	r[14] |= pr->log_octets ? BIT(17) : 0;
	r[14] |= ((u32)(pr->log_data & 0x7ff)) << 6;
	r[14] |= (pr->mir_data & 0x3) << 3;
	r[14] |= ((u32)(pr->meter_data >> 7)) & 0x7;
	r[15] |= (u32)(pr->meter_data) << 26;
	r[15] |= ((u32)(pr->ivid_act) << 23) & 0x3;
	r[15] |= ((u32)(pr->ivid_data) << 9) & 0xfff;
	r[15] |= ((u32)(pr->ovid_act) << 6) & 0x3;
	r[15] |= ((u32)(pr->ovid_data) >> 4) & 0xff;
	r[16] |= ((u32)(pr->ovid_data) & 0xf) << 28;
	r[16] |= ((u32)(pr->nopri_data) & 0x7) << 20;
	r[16] |= ((u32)(pr->mpls_act) & 0x7) << 20;
	r[16] |= ((u32)(pr->mpls_lib_idx) & 0x7) << 20;
	r[16] |= pr->bypass_all ? BIT(9) : 0;
	r[16] |= pr->bypass_igr_stp ? BIT(8) : 0;
	r[16] |= pr->bypass_ibc_sc ? BIT(7) : 0;
}

static int otto_pie_839x_read_action(u32 r[], struct pie_rule *pr)
{
	if (r[13] & BIT(3)) { /* ACT_MASK_FWD set, is it a drop? */
		if ((r[13] & 0x7) == 1) {
			pr->drop = true;
		} else {
			pr->fwd_sel = true;
			pr->fwd_act = r[13] & 0x7;
		}
	}

	pr->bypass_sel = r[13] & BIT(11);
	pr->mpls_sel = r[13] & BIT(10);
	pr->nopri_sel = r[13] & BIT(9);
	pr->ovid_sel = r[13] & BIT(8);
	pr->ivid_sel = r[13] & BIT(7);
	pr->meter_sel = r[13] & BIT(6);
	pr->mir_sel = r[13] & BIT(5);
	pr->log_sel = r[13] & BIT(4);

	pr->fwd_data = r[14] >> 18;
	pr->log_data = (r[14] >> 6) & 0x7ff;
	pr->mir_data = (r[14] >> 3) & 0x3;

	/* TODO: Read in the other data fields */

	pr->bypass_all = r[16] & BIT(9);
	pr->bypass_igr_stp = r[16] & BIT(8);
	pr->bypass_ibc_sc = r[16] & BIT(7);

	return 0;
}

static void otto_pie_839x_rule_dump_raw(u32 r[])
{
	pr_debug("Raw IACL table entry:\n");
	pr_debug("Match  : %08x %08x %08x %08x %08x %08x\n", r[0], r[1], r[2], r[3], r[4], r[5]);
	pr_debug("Fixed  : %06x\n", r[6] >> 8);
	pr_debug("Match M: %08x %08x %08x %08x %08x %08x\n",
		 (r[6] << 24) | (r[7] >> 8), (r[7] << 24) | (r[8] >> 8), (r[8] << 24) | (r[9] >> 8),
		 (r[9] << 24) | (r[10] >> 8), (r[10] << 24) | (r[11] >> 8),
		 (r[11] << 24) | (r[12] >> 8));
	pr_debug("R[13]:   %08x\n", r[13]);
	pr_debug("Fixed M: %06x\n", ((r[12] << 16) | (r[13] >> 16)) & 0xffffff);
	pr_debug("Valid / not / and1 / and2 : %1x\n", (r[13] >> 12) & 0xf);
	pr_debug("r 13-16: %08x %08x %08x %08x\n", r[13], r[14], r[15], r[16]);
}

void otto_pie_839x_rule_dump(struct  pie_rule *pr)
{
	pr_debug("Drop: %d, fwd: %d, ovid: %d, ivid: %d, flt: %d, log: %d, rmk: %d, meter: %d tagst: %d, mir: %d, nopri: %d, cpupri: %d, otpid: %d, itpid: %d, shape: %d\n",
		 pr->drop, pr->fwd_sel, pr->ovid_sel, pr->ivid_sel, pr->flt_sel, pr->log_sel, pr->rmk_sel, pr->log_sel, pr->tagst_sel, pr->mir_sel, pr->nopri_sel,
		 pr->cpupri_sel, pr->otpid_sel, pr->itpid_sel, pr->shaper_sel);
	if (pr->fwd_sel)
		pr_debug("FWD: %08x\n", pr->fwd_data);
	pr_debug("TID: %x, %x\n", pr->tid, pr->tid_m);
}

static int otto_pie_839x_rule_read(struct otto_dsa_priv *priv, int idx, struct  pie_rule *pr)
{
	int tbl, err, block = idx / PIE_BLOCK_SIZE;
	u32 r[17], t_select, tmpl;

	memset(pr, 0, sizeof(*pr));

	tbl = otto_table_acquire(RTL8390_TBL_IACL);
	if (tbl < 0)
		return tbl;

	err = regmap_read(priv->map, RTL839X_ACL_BLK_TMPLTE_CTRL(block), &t_select);
	if (!err)
		err = __otto_table_read(tbl, idx, &r);
	otto_table_release(tbl);
	if (err)
		return err;

	otto_pie_839x_read_fixed_fields(r, pr);
	if (!pr->valid)
		return 0;

	pr_debug("%s: template_selectors %08x, tid: %d\n", __func__, t_select, pr->tid);
	otto_pie_839x_rule_dump_raw(r);

	tmpl = (t_select >> (pr->tid * 3)) & 0x7;
	if (tmpl >= ARRAY_SIZE(rtl839x_templates))
		return -EIO;

	otto_pie_839x_read_templated(r, pr, rtl839x_templates[tmpl]);
	/* User template 5 holds IPv4 and IPv6 destinations alike */
	pr->is_ipv6 = pr->frame_type == 3 && pr->frame_type_m == 0x3;

	return otto_pie_839x_read_action(r, pr);
}

static int otto_pie_839x_rule_write(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr)
{
	int tbl = otto_table_acquire(RTL8390_TBL_IACL);
	u32 r[17];
	int block = idx / PIE_BLOCK_SIZE;
	u32 t_select;
	int err;

	regmap_read(priv->map, RTL839X_ACL_BLK_TMPLTE_CTRL(block), &t_select);

	if (tbl < 0)
		return tbl;

	pr_debug("%s: %d, t_select: %08x\n", __func__, idx, t_select);

	for (int i = 0; i < 17; i++)
		r[i] = 0;

	if (!pr->valid) {
		err = __otto_table_write(tbl, idx, &r);
		otto_table_release(tbl);
		return err;
	}
	otto_pie_839x_write_fixed_fields(r, pr);

	pr_debug("%s: template %d\n", __func__, (t_select >> (pr->tid * 3)) & 0x7);
	otto_pie_839x_write_templated(r, pr, rtl839x_templates[(t_select >> (pr->tid * 3)) & 0x7]);

	otto_pie_839x_write_action(r, pr);

	err = __otto_table_write(tbl, idx, &r);
	otto_table_release(tbl);

	return err;
}

static bool otto_pie_839x_templ_has(int t, enum rtl839x_template_field_id field_type)
{
	for (int i = 0; i < N_FIXED_FIELDS; i++) {
		enum rtl839x_template_field_id ft = rtl839x_templates[t][i];

		if (field_type == ft)
			return true;
	}

	return false;
}

static int otto_pie_839x_verify_template(struct pie_rule *pr, int t)
{
	if (!pr->is_ipv6 && pr->sip_m && !otto_pie_839x_templ_has(t, RTL839X_TEMPLATE_FIELD_SIP0))
		return -1;

	if (!pr->is_ipv6 && pr->dip_m && !otto_pie_839x_templ_has(t, RTL839X_TEMPLATE_FIELD_DIP0))
		return -1;

	if (pr->is_ipv6) {
		if ((pr->sip6_m.s6_addr32[0] ||
		     pr->sip6_m.s6_addr32[1] ||
		     pr->sip6_m.s6_addr32[2] ||
		     pr->sip6_m.s6_addr32[3]) &&
		    !otto_pie_839x_templ_has(t, RTL839X_TEMPLATE_FIELD_SIP2))
			return -1;
		if ((pr->dip6_m.s6_addr32[0] ||
		     pr->dip6_m.s6_addr32[1] ||
		     pr->dip6_m.s6_addr32[2] ||
		     pr->dip6_m.s6_addr32[3]) &&
		    !otto_pie_839x_templ_has(t, RTL839X_TEMPLATE_FIELD_DIP2))
			return -1;
	}

	if (ether_addr_to_u64(pr->smac_m) && !otto_pie_839x_templ_has(t, RTL839X_TEMPLATE_FIELD_SMAC0))
		return -1;

	if (ether_addr_to_u64(pr->dmac_m) && !otto_pie_839x_templ_has(t, RTL839X_TEMPLATE_FIELD_DMAC0))
		return -1;

	if (pr->itag_m && !otto_pie_839x_templ_has(t, RTL839X_TEMPLATE_FIELD_ITAG))
		return -1;

	if (pr->sport_m && !otto_pie_839x_templ_has(t, RTL839X_TEMPLATE_FIELD_L4_SPORT))
		return -1;

	if (pr->dport_m && !otto_pie_839x_templ_has(t, RTL839X_TEMPLATE_FIELD_L4_DPORT))
		return -1;

	if (pr->icmp_igmp_m && !otto_pie_839x_templ_has(t, RTL839X_TEMPLATE_FIELD_ICMP_IGMP))
		return -1;

	for (int w = 0; w < 4; w++)
		if (((pr->spm_m >> (16 * w)) & 0xffff) &&
		    !otto_pie_839x_templ_has(t, RTL839X_TEMPLATE_FIELD_SPM0 + w))
			return -1;

	/* TODO: Check more */

	return 0;
}

/* Writes a rule to entry @idx, which the caller holds in pie_use_bm and keeps
 * whatever comes of it, so that no other rule takes the entry. A failed write
 * empties the entry again.
 */
static int otto_pie_839x_rule_install(struct otto_dsa_priv *priv, struct pie_rule *pr, int idx)
{
	int block = idx / PIE_BLOCK_SIZE;
	u32 t_select;
	int j, t, err;

	regmap_read(priv->map, RTL839X_ACL_BLK_TMPLTE_CTRL(block), &t_select);
	for (j = 0; j < 2; j++) {
		t = (t_select >> (j * 3)) & 0x7;
		if (!otto_pie_839x_verify_template(pr, t))
			break;
	}
	if (j == 2)
		return -EOPNOTSUPP;

	guard(mutex)(&priv->pie_mutex);

	pr->valid = true;
	pr->tid = j;
	pr->tid_m = 0x3;
	pr->id = idx;

	/* The FIB notifier owns the enable bits of all routing blocks. */
	if (idx < RTL839X_PIE_L3_FIRST || idx >= RTL839X_PIE_CUTLINE * PIE_BLOCK_SIZE)
		otto_pie_839x_lookup_enable(priv, idx);
	err = otto_pie_839x_rule_write(priv, idx, pr);
	if (err) {
		struct pie_rule none = {};

		otto_pie_839x_rule_write(priv, idx, &none);
	}

	return err;
}

static int otto_pie_839x_rule_add(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	u32 t_select;
	int idx, block, j, t;
	int min_block = 0;
	int max_block = RTL839X_PIE_CUTLINE;

	if (pr->is_egress) {
		min_block = max_block;
		max_block = priv->pie->n_blocks;
	}

	mutex_lock(&priv->pie_mutex);

	for (block = min_block; block < max_block; block++) {
		for (j = 0; j < 2; j++) {
			regmap_read(priv->map, RTL839X_ACL_BLK_TMPLTE_CTRL(block), &t_select);
			t = (t_select >> (j * 3)) & 0x7;
			if (!otto_pie_839x_verify_template(pr, t)) {
				idx = otto_pie_find_free_slot(priv, block);
				if (idx >= 0)
					break;
			}
		}
		if (j < 2)
			break;
	}

	if (block >= max_block) {
		mutex_unlock(&priv->pie_mutex);
		return -EOPNOTSUPP;
	}

	set_bit(idx, priv->pie_use_bm);

	pr->valid = true;
	pr->tid = j;  /* Mapped to template number */
	pr->tid_m = 0x3;
	pr->id = idx;

	otto_pie_839x_lookup_enable(priv, idx);
	otto_pie_839x_rule_write(priv, idx, pr);

	mutex_unlock(&priv->pie_mutex);

	return 0;
}

static void otto_pie_839x_rule_rm(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	int idx = pr->id;

	guard(mutex)(&priv->pie_mutex);

	if (!otto_pie_839x_rule_del(priv, idx, idx))
		clear_bit(idx, priv->pie_use_bm);
}

static int otto_pie_839x_init(struct otto_dsa_priv *priv)
{
	u8 fields[N_FIXED_FIELDS];
	u32 template_selectors;
	int err;

	mutex_init(&priv->pie_mutex);

	guard(mutex)(&priv->pie_mutex);

	/* Power on all PIE blocks */
	for (int i = 0; i < priv->pie->n_blocks; i++)
		regmap_write_bits(priv->map, RTL839X_PS_ACL_PWR_CTRL, BIT(i), BIT(i));

	/* Confirm the boundary before assigning any blocks. */
	err = regmap_write_bits(priv->map, RTL839X_ACL_CTRL, 0x1f, RTL839X_PIE_CUTLINE);
	if (!err)
		err = regmap_read(priv->map, RTL839X_ACL_CTRL, &template_selectors);
	if (err || (template_selectors & 0x1f) != RTL839X_PIE_CUTLINE)
		return err ?: -EIO;
	/* Field 2 of template 0 is the inner tag, not the outer one (SDK dal_cypress_acl.c) */
	regmap_clear_bits(priv->map, RTL839X_ACL_CTRL, RTL839X_ACL_CTRL_TMPLTE_IOTAG_SEL);

	/* Include IPG in metering */
	regmap_write(priv->map, RTL839X_METER_GLB_CTRL, 1);

	/* Delete all present rules */
	err = otto_pie_839x_rule_del(priv, 0, priv->pie->n_blocks * PIE_BLOCK_SIZE - 1);
	if (err)
		return err;

	for (int i = 0; i < N_FIXED_FIELDS; i++)
		fields[i] = rtl839x_templates[PIE_USER_TEMPLATE][i];
	err = otto_pie_user_template_write(priv, RTL839X_ACL_TMPLTE_CTRL(PIE_USER_TEMPLATE),
					   fields);
	if (err) {
		dev_err(priv->dev, "PIE user template %d not set up\n", PIE_USER_TEMPLATE);
		return err;
	}

	/* Never allocate the tag gate, temporary guards or prefix rows to tc. */
	BUILD_BUG_ON(RTL839X_PIE_L3_FIRST % PIE_BLOCK_SIZE || PIE_L3_RULES % PIE_BLOCK_SIZE);
	bitmap_set(priv->pie_use_bm, RTL839X_PIE_L3_FIRST - PIE_BLOCK_SIZE,
		   PIE_L3_RULES + 3 * PIE_BLOCK_SIZE);

	/* Keep the ingress tc templates and tag gate in their original positions. */
	template_selectors = 2 | (3 << 3);
	for (int i = 0; i < RTL839X_HOLD_FIRST - 1; i++)
		regmap_write(priv->map, RTL839X_ACL_BLK_TMPLTE_CTRL(i), template_selectors);
	regmap_write(priv->map, RTL839X_ACL_BLK_TMPLTE_CTRL(RTL839X_HOLD_FIRST - 1), 0);

	/* The holds and the route rules use identical match fields. */
	template_selectors = PIE_USER_TEMPLATE | (PIE_USER_TEMPLATE << 3);
	for (int i = RTL839X_HOLD_FIRST; i < RTL839X_PIE_CUTLINE; i++) {
		err = regmap_write(priv->map, RTL839X_ACL_BLK_TMPLTE_CTRL(i), template_selectors);
		if (err)
			return err;
	}

	/* Remaining egress blocks using templates 0 and 1. */
	template_selectors = 0 | (1 << 3);
	for (int i = RTL839X_PIE_CUTLINE; i < 12; i++)
		regmap_write(priv->map, RTL839X_ACL_BLK_TMPLTE_CTRL(i), template_selectors);

	/* Enable predefined templates 2, 3 for blocks 12-14 */
	template_selectors = 2 | (3 << 3);
	for (int i = 12; i < 15; i++)
		regmap_write(priv->map, RTL839X_ACL_BLK_TMPLTE_CTRL(i), template_selectors);

	/* Enable predefined templates 1, 4 for blocks 15-17 */
	template_selectors = 2 | (3 << 3);
	for (int i = 15; i < 18; i++)
		regmap_write(priv->map, RTL839X_ACL_BLK_TMPLTE_CTRL(i), template_selectors);

	return 0;
}

const struct otto_pie_cfg otto_pie_839x_cfg = {
	.cls_flower = true,
	.gate_rules = PIE_BLOCK_SIZE,
	.hold_rules = 2 * PIE_BLOCK_SIZE,
	.l3_first = RTL839X_PREFIX_FIRST * PIE_BLOCK_SIZE,
	.n_blocks = 18,

	.init = otto_pie_839x_init,
	.rule_add = otto_pie_839x_rule_add,
	.rule_install = otto_pie_839x_rule_install,
	.rule_read = otto_pie_839x_rule_read,
	.rule_rm = otto_pie_839x_rule_rm,
	.rule_write = otto_pie_839x_rule_write,
};

/* RTL930X */

/* Definition of the RTL930X-specific template field IDs as used in the PIE */
enum rtl930x_template_field_id {
	RTL930X_TEMPLATE_FIELD_SPM0 = 0,		/* Source portmask ports 0-15 */
	RTL930X_TEMPLATE_FIELD_SPM1 = 1,		/* Source portmask ports 16-31 */
	RTL930X_TEMPLATE_FIELD_DMAC0 = 2,		/* Destination MAC [15:0] */
	RTL930X_TEMPLATE_FIELD_DMAC1 = 3,		/* Destination MAC [31:16] */
	RTL930X_TEMPLATE_FIELD_DMAC2 = 4,		/* Destination MAC [47:32] */
	RTL930X_TEMPLATE_FIELD_SMAC0 = 5,		/* Source MAC [15:0] */
	RTL930X_TEMPLATE_FIELD_SMAC1 = 6,		/* Source MAC [31:16] */
	RTL930X_TEMPLATE_FIELD_SMAC2 = 7,		/* Source MAC [47:32] */
	RTL930X_TEMPLATE_FIELD_ETHERTYPE = 8,		/* Ethernet frame type field */
	RTL930X_TEMPLATE_FIELD_OTAG = 9,
	RTL930X_TEMPLATE_FIELD_ITAG = 10,
	RTL930X_TEMPLATE_FIELD_SIP0 = 11,
	RTL930X_TEMPLATE_FIELD_SIP1 = 12,
	RTL930X_TEMPLATE_FIELD_DIP0 = 13,
	RTL930X_TEMPLATE_FIELD_DIP1 = 14,
	RTL930X_TEMPLATE_FIELD_IP_TOS_PROTO = 15,
	RTL930X_TEMPLATE_FIELD_L4_SPORT = 16,
	RTL930X_TEMPLATE_FIELD_L4_DPORT = 17,
	RTL930X_TEMPLATE_FIELD_L34_HEADER = 18,
	RTL930X_TEMPLATE_FIELD_TCP_INFO = 19,
	RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_VALID = 20,
	RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_0 = 21,
	RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_1 = 22,
	RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_2 = 23,
	RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_3 = 24,
	RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_4 = 25,
	RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_5 = 26,
	RTL930X_TEMPLATE_FIELD_SIP2 = 27,
	RTL930X_TEMPLATE_FIELD_SIP3 = 28,
	RTL930X_TEMPLATE_FIELD_SIP4 = 29,
	RTL930X_TEMPLATE_FIELD_SIP5 = 30,
	RTL930X_TEMPLATE_FIELD_SIP6 = 31,
	RTL930X_TEMPLATE_FIELD_SIP7 = 32,
	RTL930X_TEMPLATE_FIELD_DIP2 = 33,
	RTL930X_TEMPLATE_FIELD_DIP3 = 34,
	RTL930X_TEMPLATE_FIELD_DIP4 = 35,
	RTL930X_TEMPLATE_FIELD_DIP5 = 36,
	RTL930X_TEMPLATE_FIELD_DIP6 = 37,
	RTL930X_TEMPLATE_FIELD_DIP7 = 38,
	RTL930X_TEMPLATE_FIELD_PKT_INFO = 39,
	RTL930X_TEMPLATE_FIELD_FLOW_LABEL = 40,
	RTL930X_TEMPLATE_FIELD_DSAP_SSAP = 41,
	RTL930X_TEMPLATE_FIELD_SNAP_OUI = 42,
	RTL930X_TEMPLATE_FIELD_FWD_VID = 43,
	RTL930X_TEMPLATE_FIELD_RANGE_CHK = 44,
	RTL930X_TEMPLATE_FIELD_VLAN_GMSK = 45,		/* VLAN Group Mask/IP range check */
	RTL930X_TEMPLATE_FIELD_DLP = 46,
	RTL930X_TEMPLATE_FIELD_META_DATA = 47,
	RTL930X_TEMPLATE_FIELD_SRC_FWD_VID = 48,
	RTL930X_TEMPLATE_FIELD_SLP = 49,
};

/* The meaning of RTL930X_TEMPLATE_FIELD_VLAN depends on phase and the configuration in
 * RTL930X_PIE_CTRL. We use always the same definition and map to the inner VLAN tag:
 */
#define RTL930X_TEMPLATE_FIELD_VLAN RTL930X_TEMPLATE_FIELD_ITAG

/* Templates 0-4 are predefined in the SoC; otto_pie_930x_init() sets up user template 5
 * and otto_pie_930x_flow_init() the user templates 6-8
 */
#define RTL930X_N_TEMPLATES 9
static enum rtl930x_template_field_id rtl930x_templates[RTL930X_N_TEMPLATES][N_FIXED_FIELDS] = {
	{
	  RTL930X_TEMPLATE_FIELD_DMAC0, RTL930X_TEMPLATE_FIELD_DMAC1, RTL930X_TEMPLATE_FIELD_DMAC2,
	  RTL930X_TEMPLATE_FIELD_SMAC0, RTL930X_TEMPLATE_FIELD_SMAC1, RTL930X_TEMPLATE_FIELD_SMAC2,
	  RTL930X_TEMPLATE_FIELD_VLAN, RTL930X_TEMPLATE_FIELD_IP_TOS_PROTO, RTL930X_TEMPLATE_FIELD_DSAP_SSAP,
	  RTL930X_TEMPLATE_FIELD_ETHERTYPE, RTL930X_TEMPLATE_FIELD_SPM0, RTL930X_TEMPLATE_FIELD_SPM1
	}, {
	  RTL930X_TEMPLATE_FIELD_SIP0, RTL930X_TEMPLATE_FIELD_SIP1, RTL930X_TEMPLATE_FIELD_DIP0,
	  RTL930X_TEMPLATE_FIELD_DIP1, RTL930X_TEMPLATE_FIELD_IP_TOS_PROTO, RTL930X_TEMPLATE_FIELD_TCP_INFO,
	  RTL930X_TEMPLATE_FIELD_L4_SPORT, RTL930X_TEMPLATE_FIELD_L4_DPORT, RTL930X_TEMPLATE_FIELD_VLAN,
	  RTL930X_TEMPLATE_FIELD_RANGE_CHK, RTL930X_TEMPLATE_FIELD_SPM0, RTL930X_TEMPLATE_FIELD_SPM1
	}, {
	  RTL930X_TEMPLATE_FIELD_DMAC0, RTL930X_TEMPLATE_FIELD_DMAC1, RTL930X_TEMPLATE_FIELD_DMAC2,
	  RTL930X_TEMPLATE_FIELD_VLAN, RTL930X_TEMPLATE_FIELD_ETHERTYPE, RTL930X_TEMPLATE_FIELD_IP_TOS_PROTO,
	  RTL930X_TEMPLATE_FIELD_SIP0, RTL930X_TEMPLATE_FIELD_SIP1, RTL930X_TEMPLATE_FIELD_DIP0,
	  RTL930X_TEMPLATE_FIELD_DIP1, RTL930X_TEMPLATE_FIELD_L4_SPORT, RTL930X_TEMPLATE_FIELD_L4_DPORT
	}, {
	  RTL930X_TEMPLATE_FIELD_DIP0, RTL930X_TEMPLATE_FIELD_DIP1, RTL930X_TEMPLATE_FIELD_DIP2,
	  RTL930X_TEMPLATE_FIELD_DIP3, RTL930X_TEMPLATE_FIELD_DIP4, RTL930X_TEMPLATE_FIELD_DIP5,
	  RTL930X_TEMPLATE_FIELD_DIP6, RTL930X_TEMPLATE_FIELD_DIP7, RTL930X_TEMPLATE_FIELD_IP_TOS_PROTO,
	  RTL930X_TEMPLATE_FIELD_TCP_INFO, RTL930X_TEMPLATE_FIELD_L4_SPORT, RTL930X_TEMPLATE_FIELD_L4_DPORT
	}, {
	  RTL930X_TEMPLATE_FIELD_SIP0, RTL930X_TEMPLATE_FIELD_SIP1, RTL930X_TEMPLATE_FIELD_SIP2,
	  RTL930X_TEMPLATE_FIELD_SIP3, RTL930X_TEMPLATE_FIELD_SIP4, RTL930X_TEMPLATE_FIELD_SIP5,
	  RTL930X_TEMPLATE_FIELD_SIP6, RTL930X_TEMPLATE_FIELD_SIP7, RTL930X_TEMPLATE_FIELD_VLAN,
	  RTL930X_TEMPLATE_FIELD_RANGE_CHK, RTL930X_TEMPLATE_FIELD_SPM0, RTL930X_TEMPLATE_FIELD_SPM1
	},
	{
	  /* User template 5: an IPv6 source, the protocol and the ports */
	  RTL930X_TEMPLATE_FIELD_SIP0, RTL930X_TEMPLATE_FIELD_SIP1, RTL930X_TEMPLATE_FIELD_SIP2,
	  RTL930X_TEMPLATE_FIELD_SIP3, RTL930X_TEMPLATE_FIELD_SIP4, RTL930X_TEMPLATE_FIELD_SIP5,
	  RTL930X_TEMPLATE_FIELD_SIP6, RTL930X_TEMPLATE_FIELD_SIP7,
	  RTL930X_TEMPLATE_FIELD_IP_TOS_PROTO, RTL930X_TEMPLATE_FIELD_TCP_INFO,
	  RTL930X_TEMPLATE_FIELD_L4_SPORT, RTL930X_TEMPLATE_FIELD_L4_DPORT
	},
	{
	  RTL930X_TEMPLATE_FIELD_SIP0, RTL930X_TEMPLATE_FIELD_SIP1,
	  RTL930X_TEMPLATE_FIELD_DIP0, RTL930X_TEMPLATE_FIELD_DIP1,
	  RTL930X_TEMPLATE_FIELD_IP_TOS_PROTO, RTL930X_TEMPLATE_FIELD_TCP_INFO,
	  RTL930X_TEMPLATE_FIELD_L4_SPORT, RTL930X_TEMPLATE_FIELD_L4_DPORT,
	  RTL930X_TEMPLATE_FIELD_FWD_VID, RTL930X_TEMPLATE_FIELD_L34_HEADER,
	  RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_0, RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_VALID
	},
	{
	  RTL930X_TEMPLATE_FIELD_SIP0, RTL930X_TEMPLATE_FIELD_SIP1,
	  RTL930X_TEMPLATE_FIELD_SIP2, RTL930X_TEMPLATE_FIELD_SIP3,
	  RTL930X_TEMPLATE_FIELD_SIP4, RTL930X_TEMPLATE_FIELD_SIP5,
	  RTL930X_TEMPLATE_FIELD_SIP6, RTL930X_TEMPLATE_FIELD_SIP7,
	  RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_1, RTL930X_TEMPLATE_FIELD_L34_HEADER,
	  RTL930X_TEMPLATE_FIELD_FWD_VID, RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_VALID
	},
	{
	  RTL930X_TEMPLATE_FIELD_DIP0, RTL930X_TEMPLATE_FIELD_DIP1,
	  RTL930X_TEMPLATE_FIELD_DIP2, RTL930X_TEMPLATE_FIELD_DIP3,
	  RTL930X_TEMPLATE_FIELD_DIP4, RTL930X_TEMPLATE_FIELD_DIP5,
	  RTL930X_TEMPLATE_FIELD_DIP6, RTL930X_TEMPLATE_FIELD_DIP7,
	  RTL930X_TEMPLATE_FIELD_IP_TOS_PROTO, RTL930X_TEMPLATE_FIELD_TCP_INFO,
	  RTL930X_TEMPLATE_FIELD_L4_SPORT, RTL930X_TEMPLATE_FIELD_L4_DPORT
	},
};

/* Template fields SIP2 to SIP7 share their IDs with the parser's field selectors
 * 6 to 11, so these have to extract the words of the IPv6 source address.
 */
static int otto_pie_930x_sip_selectors(struct otto_dsa_priv *priv, bool program)
{
	for (int i = 6; i < 12; i++) {
		u32 reg = RTL930X_PARSER_FIELD_SELECTOR(i);
		u32 value = 4 | ((15 - i) << 3);
		u32 v;
		int err;

		if (program) {
			err = regmap_write_bits(priv->map, reg,
						RTL930X_PARSER_FIELD_SELECTOR_MASK, value);
			if (err)
				return err;
		}
		err = regmap_read(priv->map, reg, &v);
		if (err)
			return err;
		if ((v & RTL930X_PARSER_FIELD_SELECTOR_MASK) != value)
			return -EIO;
	}

	return 0;
}

static void otto_pie_930x_template_fields(int t, u8 *fields)
{
	for (int i = 0; i < N_FIXED_FIELDS; i++)
		fields[i] = rtl930x_templates[t][i];
}

static int otto_pie_930x_template_check(struct otto_dsa_priv *priv, int t)
{
	u8 fields[N_FIXED_FIELDS];

	otto_pie_930x_template_fields(t, fields);

	return otto_pie_user_template_check(priv, RTL930X_PIE_TMPLTE_CTRL(t), fields);
}

static int otto_pie_930x_template_setup(struct otto_dsa_priv *priv, int t)
{
	u8 fields[N_FIXED_FIELDS];
	int err;

	otto_pie_930x_template_fields(t, fields);
	err = otto_pie_user_template_write(priv, RTL930X_PIE_TMPLTE_CTRL(t), fields);

	return err ? err : otto_pie_930x_template_check(priv, t);
}

static int otto_pie_930x_lookup_enable(struct otto_dsa_priv *priv, int index)
{
	int block = index / PIE_BLOCK_SIZE;

	if (priv->pie_failed_blocks & BIT(block))
		return -EIO;

	return regmap_write_bits(priv->map, RTL930X_PIE_BLK_LOOKUP_CTRL, BIT(block), BIT(block));
}

/* Reads the intermediate representation of the templated match-fields of the
 * PIE rule in the pie_rule structure and fills in the raw data fields in the
 * raw register space r[].
 * The register space configuration size is identical for the RTL8380/90 and RTL9300,
 * however the RTL9310 has 2 more registers / fields and the physical field-ids are different
 * on all SoCs
 * On the RTL9300 the mask fields are not word-aligend!
 */
static void otto_pie_930x_write_templated(u32 r[], struct pie_rule *pr, enum rtl930x_template_field_id t[])
{
	for (int i = 0; i < N_FIXED_FIELDS; i++) {
		enum rtl930x_template_field_id field_type = t[i];
		u16 data = 0, data_m = 0;
		int word;

		switch (field_type) {
		case RTL930X_TEMPLATE_FIELD_SPM0:
			data = pr->spm;
			data_m = pr->spm_m;
			break;
		case RTL930X_TEMPLATE_FIELD_SPM1:
			data = pr->spm >> 16;
			data_m = pr->spm_m >> 16;
			break;
		case RTL930X_TEMPLATE_FIELD_OTAG:
			data = pr->otag;
			data_m = pr->otag_m;
			break;
		case RTL930X_TEMPLATE_FIELD_SMAC0:
			data = pr->smac[4];
			data = (data << 8) | pr->smac[5];
			data_m = pr->smac_m[4];
			data_m = (data_m << 8) | pr->smac_m[5];
			break;
		case RTL930X_TEMPLATE_FIELD_SMAC1:
			data = pr->smac[2];
			data = (data << 8) | pr->smac[3];
			data_m = pr->smac_m[2];
			data_m = (data_m << 8) | pr->smac_m[3];
			break;
		case RTL930X_TEMPLATE_FIELD_SMAC2:
			data = pr->smac[0];
			data = (data << 8) | pr->smac[1];
			data_m = pr->smac_m[0];
			data_m = (data_m << 8) | pr->smac_m[1];
			break;
		case RTL930X_TEMPLATE_FIELD_DMAC0:
			data = pr->dmac[4];
			data = (data << 8) | pr->dmac[5];
			data_m = pr->dmac_m[4];
			data_m = (data_m << 8) | pr->dmac_m[5];
			break;
		case RTL930X_TEMPLATE_FIELD_DMAC1:
			data = pr->dmac[2];
			data = (data << 8) | pr->dmac[3];
			data_m = pr->dmac_m[2];
			data_m = (data_m << 8) | pr->dmac_m[3];
			break;
		case RTL930X_TEMPLATE_FIELD_DMAC2:
			data = pr->dmac[0];
			data = (data << 8) | pr->dmac[1];
			data_m = pr->dmac_m[0];
			data_m = (data_m << 8) | pr->dmac_m[1];
			break;
		case RTL930X_TEMPLATE_FIELD_ETHERTYPE:
			data = pr->ethertype;
			data_m = pr->ethertype_m;
			break;
		case RTL930X_TEMPLATE_FIELD_ITAG:
		case RTL930X_TEMPLATE_FIELD_FWD_VID:
			data = pr->itag;
			data_m = pr->itag_m;
			break;
		case RTL930X_TEMPLATE_FIELD_SIP0:
			if (pr->is_ipv6) {
				data = ntohs(pr->sip6.s6_addr16[7]);
				data_m = ntohs(pr->sip6_m.s6_addr16[7]);
			} else {
				data = pr->sip;
				data_m = pr->sip_m;
			}
			break;
		case RTL930X_TEMPLATE_FIELD_SIP1:
			if (pr->is_ipv6) {
				data = ntohs(pr->sip6.s6_addr16[6]);
				data_m = ntohs(pr->sip6_m.s6_addr16[6]);
			} else {
				data = pr->sip >> 16;
				data_m = pr->sip_m >> 16;
			}
			break;
		case RTL930X_TEMPLATE_FIELD_SIP2:
		case RTL930X_TEMPLATE_FIELD_SIP3:
		case RTL930X_TEMPLATE_FIELD_SIP4:
		case RTL930X_TEMPLATE_FIELD_SIP5:
		case RTL930X_TEMPLATE_FIELD_SIP6:
		case RTL930X_TEMPLATE_FIELD_SIP7:
			word = 5 - (field_type - RTL930X_TEMPLATE_FIELD_SIP2);
			data = ntohs(pr->sip6.s6_addr16[word]);
			data_m = ntohs(pr->sip6_m.s6_addr16[word]);
			break;
		case RTL930X_TEMPLATE_FIELD_DIP0:
			if (pr->is_ipv6) {
				data = ntohs(pr->dip6.s6_addr16[7]);
				data_m = ntohs(pr->dip6_m.s6_addr16[7]);
			} else {
				data = pr->dip;
				data_m = pr->dip_m;
			}
			break;
		case RTL930X_TEMPLATE_FIELD_DIP1:
			if (pr->is_ipv6) {
				data = ntohs(pr->dip6.s6_addr16[6]);
				data_m = ntohs(pr->dip6_m.s6_addr16[6]);
			} else {
				data = pr->dip >> 16;
				data_m = pr->dip_m >> 16;
			}
			break;
		case RTL930X_TEMPLATE_FIELD_DIP2:
		case RTL930X_TEMPLATE_FIELD_DIP3:
		case RTL930X_TEMPLATE_FIELD_DIP4:
		case RTL930X_TEMPLATE_FIELD_DIP5:
		case RTL930X_TEMPLATE_FIELD_DIP6:
		case RTL930X_TEMPLATE_FIELD_DIP7:
			word = 5 - (field_type - RTL930X_TEMPLATE_FIELD_DIP2);
			data = ntohs(pr->dip6.s6_addr16[word]);
			data_m = ntohs(pr->dip6_m.s6_addr16[word]);
			break;
		case RTL930X_TEMPLATE_FIELD_IP_TOS_PROTO:
			data = pr->tos_proto;
			data_m = pr->tos_proto_m;
			break;
		case RTL930X_TEMPLATE_FIELD_L4_SPORT:
			/* Also the ICMP field of the RTL930x; an ICMP rule has no ports */
			data = pr->icmp_igmp_m ? pr->icmp_igmp : pr->sport;
			data_m = pr->icmp_igmp_m ? pr->icmp_igmp_m : pr->sport_m;
			break;
		case RTL930X_TEMPLATE_FIELD_L4_DPORT:
			data = pr->dport;
			data_m = pr->dport_m;
			break;
		case RTL930X_TEMPLATE_FIELD_DSAP_SSAP:
			data = pr->dsap_ssap;
			data_m = pr->dsap_ssap_m;
			break;
		case RTL930X_TEMPLATE_FIELD_TCP_INFO:
			data = pr->tcp_info;
			data_m = pr->tcp_info_m;
			break;
		case RTL930X_TEMPLATE_FIELD_L34_HEADER:
			data = pr->l34_header;
			data_m = pr->l34_header_m;
			break;
		case RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_0:
			data = pr->field_selector0;
			data_m = pr->field_selector0_m;
			break;
		case RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_1:
			data = pr->field_selector1;
			data_m = pr->field_selector1_m;
			break;
		case RTL930X_TEMPLATE_FIELD_FIELD_SELECTOR_VALID:
			data = pr->field_selector_valid;
			data_m = pr->field_selector_valid_m;
			break;
		case RTL930X_TEMPLATE_FIELD_RANGE_CHK:
			pr_debug("RTL930X_TEMPLATE_FIELD_RANGE_CHK: not configured\n");
			break;
		default:
			pr_debug("%s: unknown field %d\n", __func__, field_type);
		}

		/* On the RTL9300, the mask fields are not word aligned! */
		if (!(i % 2)) {
			r[5 - i / 2] = data;
			r[12 - i / 2] |= ((u32)data_m << 8);
		} else {
			r[5 - i / 2] |= ((u32)data) << 16;
			r[12 - i / 2] |= ((u32)data_m) << 24;
			r[11 - i / 2] |= ((u32)data_m) >> 8;
		}
	}
}

static void otto_pie_930x_write_fixed_fields(u32 r[],  struct pie_rule *pr)
{
	r[6] = pr->stacking_port ? BIT(31) : 0;
	r[6] |= ((u32)(pr->spn & 0x7f)) << 24;
	r[6] |= pr->mgnt_vlan ? BIT(23) : 0;
	if (pr->phase == PHASE_IACL)
		r[6] |= pr->dmac_hit_sw ? BIT(22) : 0;
	else
		r[6] |= pr->content_too_deep ? BIT(22) : 0;
	r[6] |= pr->not_first_frag ? BIT(21) : 0;
	r[6] |= ((u32)(pr->frame_type_l4 & 0x7)) << 18;
	r[6] |= ((u32)(pr->frame_type & 0x3)) << 16;
	r[6] |= pr->otag_fmt ? BIT(15) : 0;
	r[6] |= pr->itag_fmt ? BIT(14) : 0;
	r[6] |= pr->otag_exist ? BIT(13) : 0;
	r[6] |= pr->itag_exist ? BIT(12) : 0;
	r[6] |= ((u32)(pr->frame_type_l2 & 0x3)) << 10;
	r[6] |= pr->igr_normal_port ? BIT(9) : 0;
	r[6] |= ((u32)(pr->tid & 0x1)) << 8;

	r[12] |= pr->stacking_port_m ? BIT(7) : 0;
	r[12] |= (u32)(pr->spn_m & 0x7f);
	r[13] |= pr->mgnt_vlan_m ? BIT(31) : 0;
	if (pr->phase == PHASE_IACL)
		r[13] |= pr->dmac_hit_sw_m ? BIT(30) : 0;
	else
		r[13] |= pr->content_too_deep_m ? BIT(30) : 0;
	r[13] |= pr->not_first_frag_m ? BIT(29) : 0;
	r[13] |= ((u32)(pr->frame_type_l4_m & 0x7)) << 26;
	r[13] |= ((u32)(pr->frame_type_m & 0x3)) << 24;
	r[13] |= pr->otag_fmt_m ? BIT(23) : 0;
	r[13] |= pr->itag_fmt_m ? BIT(22) : 0;
	r[13] |= pr->otag_exist_m ? BIT(21) : 0;
	r[13] |= pr->itag_exist_m ? BIT(20) : 0;
	r[13] |= ((u32)(pr->frame_type_l2_m & 0x3)) << 18;
	r[13] |= pr->igr_normal_port_m ? BIT(17) : 0;
	r[13] |= ((u32)(pr->tid_m & 0x1)) << 16;

	r[13] |= pr->valid ? BIT(15) : 0;
	r[13] |= pr->cond_not ? BIT(14) : 0;
	r[13] |= pr->cond_and1 ? BIT(13) : 0;
	r[13] |= pr->cond_and2 ? BIT(12) : 0;
}

static void otto_pie_930x_write_action(u32 r[],  struct pie_rule *pr)
{
	/* Either drop or forward */
	if (pr->drop) {
		r[14] |= BIT(24) | BIT(25) | BIT(26); /* Do Green, Yellow and Red drops */
		/* Actually DROP, not PERMIT in Green / Yellow / Red */
		r[14] |= BIT(23) | BIT(22) | BIT(21);
	} else {
		r[14] |= pr->fwd_sel ? BIT(27) : 0;
		r[14] |= pr->fwd_act << 18;
		/* The SDK calls this bit FWD_SEL, and our fwd_sel ACT_MSK_FWD.
		 * It lets the forward action overwrite any drop. Without
		 * ACT_MSK_FWD there is no forward action and it does nothing,
		 * so the companion row of a pair can have it set.
		 */
		r[14] |= BIT(14);
	}
	if (pr->phase == PHASE_VACL)
		r[14] |= pr->fwd_sa_lrn ? BIT(15) : 0;
	r[13] |= pr->bypass_sel ? BIT(5) : 0;
	r[13] |= pr->nopri_sel ? BIT(4) : 0;
	r[13] |= pr->tagst_sel ? BIT(3) : 0;
	r[13] |= pr->ovid_sel ? BIT(1) : 0;
	r[14] |= pr->ivid_sel ? BIT(31) : 0;
	r[14] |= pr->meter_sel ? BIT(30) : 0;
	r[14] |= pr->mir_sel ? BIT(29) : 0;
	r[14] |= pr->log_sel ? BIT(28) : 0;

	r[14] |= ((u32)(pr->fwd_data & 0x3fff)) << 3;
	r[15] |= pr->log_octets ? BIT(31) : 0;
	r[15] |= (u32)(pr->meter_data) << 23;

	r[15] |= ((u32)(pr->ivid_act) & 0x3) << 21;
	r[15] |= ((u32)(pr->ivid_data) & 0xfff) << 9;
	r[16] |= ((u32)(pr->ovid_act) & 0x3) << 30;
	r[16] |= ((u32)(pr->ovid_data) & 0xfff) << 16;
	r[16] |= (pr->mir_data & 0x3) << 6;
	r[17] |= ((u32)(pr->tagst_data) & 0xf) << 28;
	r[17] |= ((u32)(pr->nopri_data) & 0x7) << 25;
	r[17] |= pr->bypass_ibc_sc ? BIT(16) : 0;
}

void otto_pie_930x_rule_dump_raw(u32 r[])
{
	pr_debug("Raw IACL table entry:\n");
	pr_debug("r 0 - 7: %08x %08x %08x %08x %08x %08x %08x %08x\n",
		 r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
	pr_debug("r 8 - 15: %08x %08x %08x %08x %08x %08x %08x %08x\n",
		 r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
	pr_debug("r 16 - 18: %08x %08x %08x\n", r[16], r[17], r[18]);
	pr_debug("Match  : %08x %08x %08x %08x %08x %08x\n", r[0], r[1], r[2], r[3], r[4], r[5]);
	pr_debug("Fixed  : %06x\n", r[6] >> 8);
	pr_debug("Match M: %08x %08x %08x %08x %08x %08x\n",
		 (r[6] << 24) | (r[7] >> 8), (r[7] << 24) | (r[8] >> 8), (r[8] << 24) | (r[9] >> 8),
		 (r[9] << 24) | (r[10] >> 8), (r[10] << 24) | (r[11] >> 8),
		 (r[11] << 24) | (r[12] >> 8));
	pr_debug("R[13]:   %08x\n", r[13]);
	pr_debug("Fixed M: %06x\n", ((r[12] << 16) | (r[13] >> 16)) & 0xffffff);
	pr_debug("Valid / not / and1 / and2 : %1x\n", (r[13] >> 12) & 0xf);
	pr_debug("r 13-16: %08x %08x %08x %08x\n", r[13], r[14], r[15], r[16]);
}

static int otto_pie_930x_rule_write(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr)
{
	u32 r[19] = {};
	int block = idx / PIE_BLOCK_SIZE;
	int tbl, template, err;
	u32 t_select;

	if (idx < 0 || idx >= priv->pie->n_blocks * PIE_BLOCK_SIZE || pr->tid > 1)
		return -EINVAL;

	/* Invalidating a row must not depend on reading its template selector. */
	if (pr->valid) {
		err = regmap_read(priv->map, RTL930X_PIE_BLK_TMPLTE_CTRL(block), &t_select);
		if (err)
			return err;
		template = (t_select >> (pr->tid * 4)) & 0xf;
		if (template >= ARRAY_SIZE(rtl930x_templates))
			return -EOPNOTSUPP;

		pr_debug("%s: %d, t_select: %08x\n", __func__, idx, t_select);
		otto_pie_930x_write_fixed_fields(r, pr);
		otto_pie_930x_write_templated(r, pr, rtl930x_templates[template]);
		otto_pie_930x_write_action(r, pr);
	}

	tbl = otto_table_acquire(RTL9300_TBL_IACL);
	if (tbl < 0)
		return tbl;

	err = __otto_table_write(tbl, idx, &r);
	otto_table_release(tbl);

	return err;
}

/* TC discards a failed flow, so no later remove callback can withdraw it.
 * The table API waits for the preceding command before writing the empty row.
 * If that cannot complete, keep the whole block disabled until reprobe: a
 * delayed write must not become active when another rule enables lookup.
 */
static void otto_pie_930x_rule_rollback(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	int block = pr->id / PIE_BLOCK_SIZE;
	int rows = otto_pie_rule_rows(pr);
	int err = 0;
	u32 lookup;

	lockdep_assert_held(&priv->pie_mutex);
	pr->valid = false;
	for (int i = 0; i < rows && !err; i++)
		err = otto_pie_930x_rule_write(priv, pr->id + i, pr);
	if (!err) {
		bitmap_clear(priv->pie_use_bm, pr->id, rows);
		return;
	}

	priv->pie_failed_blocks |= BIT(block);
	bitmap_set(priv->pie_use_bm, block * PIE_BLOCK_SIZE, PIE_BLOCK_SIZE);
	err = regmap_write_bits(priv->map, RTL930X_PIE_BLK_LOOKUP_CTRL, BIT(block), 0);
	if (!err)
		err = regmap_read(priv->map, RTL930X_PIE_BLK_LOOKUP_CTRL, &lookup);
	if (err || (lookup & BIT(block)))
		dev_crit(priv->dev, "PIE block %d could not be disabled after failed rollback; reset required\n",
			 block);
	else
		dev_err(priv->dev, "PIE block %d disabled after failed rollback; its TC rules are inactive until reprobe\n",
			block);
}

static bool otto_pie_930x_templ_has(int t, enum rtl930x_template_field_id field_type)
{
	if (t < 0 || t >= ARRAY_SIZE(rtl930x_templates))
		return false;

	for (int i = 0; i < N_FIXED_FIELDS; i++) {
		enum rtl930x_template_field_id ft = rtl930x_templates[t][i];

		if (field_type == ft)
			return true;
	}

	return false;
}

/* Verify that a template t holds every field that the rule pr matches
 * Note that this function is SoC specific since the values of e.g. RTL930X_TEMPLATE_FIELD_SIP0
 * depend on the SoC
 */
static bool otto_pie_930x_verify_template(const struct pie_rule *pr, int t)
{
	if (t < 0 || t >= ARRAY_SIZE(rtl930x_templates))
		return false;

	if (!pr->is_ipv6 && pr->sip_m && !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_SIP0))
		return false;

	if (!pr->is_ipv6 && pr->dip_m && !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_DIP0))
		return false;

	if (pr->is_ipv6) {
		if ((pr->sip6_m.s6_addr32[0] ||
		     pr->sip6_m.s6_addr32[1] ||
		     pr->sip6_m.s6_addr32[2] ||
		     pr->sip6_m.s6_addr32[3]) &&
		    !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_SIP2))
			return false;
		if ((pr->dip6_m.s6_addr32[0] ||
		     pr->dip6_m.s6_addr32[1] ||
		     pr->dip6_m.s6_addr32[2] ||
		     pr->dip6_m.s6_addr32[3]) &&
		    !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_DIP2))
			return false;
	}

	if (ether_addr_to_u64(pr->smac_m) && !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_SMAC0))
		return false;

	if (ether_addr_to_u64(pr->dmac_m) && !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_DMAC0))
		return false;

	if (pr->ethertype_m && !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_ETHERTYPE))
		return false;

	if (pr->itag_m && !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_VLAN))
		return false;

	if (pr->sport_m && !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_L4_SPORT))
		return false;

	if (pr->dport_m && !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_L4_DPORT))
		return false;

	if (pr->tos_proto_m && !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_IP_TOS_PROTO))
		return false;

	if (pr->tcp_info_m && !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_TCP_INFO))
		return false;

	if (pr->icmp_igmp_m && !otto_pie_930x_templ_has(t, RTL930X_TEMPLATE_FIELD_L4_SPORT))
		return -1;

	/* TODO: Check more */

	return true;
}

static bool otto_pie_930x_block_reserved(struct otto_dsa_priv *priv, int block)
{
	return READ_ONCE(priv->flow_pie_reserved) &&
	       block >= RTL930X_PIE_FLOW_FIRST / PIE_BLOCK_SIZE &&
	       block < RTL930X_PIE_FLOW_END / PIE_BLOCK_SIZE;
}

/* A register that cannot be read shows as zero */
static void otto_pie_930x_tc_block_status(struct otto_dsa_priv *priv, int block,
					  struct otto_pie_tc_block *b)
{
	u32 phase = 0, lookup = 0, templates = 0;

	regmap_read(priv->map, RTL930X_PIE_BLK_PHASE_CTRL, &phase);
	regmap_read(priv->map, RTL930X_PIE_BLK_LOOKUP_CTRL, &lookup);
	regmap_read(priv->map, RTL930X_PIE_BLK_TMPLTE_CTRL(block), &templates);

	b->ingress = block < priv->pie->n_blocks / 2;
	b->flow = block >= RTL930X_PIE_FLOW_FIRST / PIE_BLOCK_SIZE &&
		  block < RTL930X_PIE_FLOW_END / PIE_BLOCK_SIZE;
	b->iacl = !!(phase & BIT(block));
	b->lookup = !!(lookup & BIT(block));
	b->templates[0] = templates & 0xf;
	b->templates[1] = (templates >> 4) & 0xf;
}

/* Install a rule as a pair, in a block whose two templates hold one row each */
static int otto_pie_930x_rule_add_pair(struct otto_dsa_priv *priv, struct pie_rule *pr,
				       int min_block, int max_block)
{
	struct pie_rule head, tail;
	int block, idx, tid, err;
	bool fits = false;
	u32 t_select;

	otto_pie_rule_split(pr, &head, &tail);

	for (block = min_block; block < max_block; block++) {
		if (otto_pie_930x_block_reserved(priv, block))
			continue;
		err = regmap_read(priv->map, RTL930X_PIE_BLK_TMPLTE_CTRL(block), &t_select);
		if (err)
			return err;
		for (tid = 0; tid < 2; tid++)
			if (otto_pie_930x_verify_template(&head, (t_select >> (tid * 4)) & 0xf) &&
			    otto_pie_930x_verify_template(&tail,
							  (t_select >> ((tid ^ 1) * 4)) & 0xf))
				break;
		if (tid == 2)
			continue;
		/* The rule can be offloaded, unless no such block has a pair left */
		fits = true;
		if (priv->pie_failed_blocks & BIT(block))
			continue;
		idx = otto_pie_find_free_pair(priv, block);
		if (idx >= 0)
			goto found;
	}

	return fits ? -ENOSPC : -EOPNOTSUPP;

found:
	bitmap_set(priv->pie_use_bm, idx, 2);
	pr->id = idx;
	pr->n_rules = 2;
	pr->tid = tid;
	head.id = idx;
	head.tid = tid;
	tail.id = idx + 1;
	tail.tid = tid ^ 1;
	pr->tid_m = 1;
	head.tid_m = 1;
	tail.tid_m = 1;
	pr->valid = true;
	head.valid = true;
	tail.valid = true;

	/* The companion has no action, so write it first: no partial match can
	 * act alone.
	 */
	err = otto_pie_930x_rule_write(priv, idx + 1, &tail);
	if (!err)
		err = otto_pie_930x_rule_write(priv, idx, &head);
	if (!err)
		err = otto_pie_930x_lookup_enable(priv, idx);
	if (err) {
		otto_pie_930x_rule_rollback(priv, pr);
		dev_err(priv->dev, "TC rule programming failed: %d\n", err);
	}

	return err;
}

static int otto_pie_930x_rule_add(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	u32 t_select;
	int idx, block, j, t, err;
	int min_block = 0;
	int max_block = priv->pie->n_blocks / 2;
	bool fits = false;

	if (pr->is_egress) {
		min_block = max_block;
		max_block = priv->pie->n_blocks;
	}
	pr_debug("In %s\n", __func__);

	mutex_lock(&priv->pie_mutex);

	if (otto_pie_rule_needs_pair(pr)) {
		err = otto_pie_930x_rule_add_pair(priv, pr, min_block, max_block);
		goto out_unlock;
	}

	for (block = min_block; block < max_block; block++) {
		if (otto_pie_930x_block_reserved(priv, block))
			continue;
		err = regmap_read(priv->map, RTL930X_PIE_BLK_TMPLTE_CTRL(block), &t_select);
		if (err)
			goto out_unlock;
		for (j = 0; j < 2; j++) {
			t = (t_select >> (j * 4)) & 0xf;
			pr_debug("Testing block %d, template %d, template id %d\n", block, j, t);
			pr_debug("%s: %08x\n",
				 __func__, t_select);
			if (otto_pie_930x_verify_template(pr, t))
				break;
		}
		if (j == 2)
			continue;
		/* The rule can be offloaded, unless no such block has a row left */
		fits = true;
		if (priv->pie_failed_blocks & BIT(block))
			continue;
		idx = otto_pie_find_free_slot(priv, block);
		if (idx >= 0)
			break;
	}

	if (block >= max_block) {
		err = fits ? -ENOSPC : -EOPNOTSUPP;
		goto out_unlock;
	}

	pr_debug("Using block: %d, index %d, template-id %d\n", block, idx, j);
	set_bit(idx, priv->pie_use_bm);

	pr->n_rules = 1;
	pr->valid = true;
	pr->tid = j;  /* Mapped to template number */
	pr->tid_m = 0x1;
	pr->id = idx;

	err = otto_pie_930x_rule_write(priv, idx, pr);
	if (!err)
		err = otto_pie_930x_lookup_enable(priv, idx);
	if (err) {
		/* A failed operation may have reached hardware. Withdraw it before reuse. */
		otto_pie_930x_rule_rollback(priv, pr);
		dev_err(priv->dev, "TC rule programming failed: %d\n", err);
	}
out_unlock:
	mutex_unlock(&priv->pie_mutex);
	return err;
}

/* Reserve PIE rows RTL930X_PIE_FLOW_FIRST to RTL930X_PIE_FLOW_END, and the
 * LOG entries their rule IDs count into, for a classifier that programs them
 * itself. TC rules and standalone packet counters must not use any of them
 * yet. The row check holds pie_mutex and the LOG check the counter
 * allocator's lock, so neither allocator can hand out what was checked. The
 * caller holds pie_mutex. A reservation has a single owner: until it is
 * released, reserving again fails.
 */
int otto_pie_930x_flow_reserve(struct otto_dsa_priv *priv)
{
	int idx;

	lockdep_assert_held(&priv->pie_mutex);
	if (priv->flow_pie_reserved)
		return -EBUSY;
	idx = find_next_bit(priv->pie_use_bm, RTL930X_PIE_FLOW_END, RTL930X_PIE_FLOW_FIRST);
	if (idx < RTL930X_PIE_FLOW_END)
		return -EBUSY;

	guard(mutex)(&priv->reg_mutex);
	idx = find_next_bit(priv->octet_cntr_use_bm, RTL930X_PIE_FLOW_END,
			    RTL930X_PIE_FLOW_FIRST);
	if (idx < RTL930X_PIE_FLOW_END)
		return -EBUSY;
	WRITE_ONCE(priv->flow_pie_reserved, true);

	return 0;
}

/* Return the reserved rows to TC and their LOG entries to the counter
 * allocator. The caller holds pie_mutex and has emptied every reserved row.
 */
void otto_pie_930x_flow_release(struct otto_dsa_priv *priv)
{
	lockdep_assert_held(&priv->pie_mutex);
	guard(mutex)(&priv->reg_mutex);
	WRITE_ONCE(priv->flow_pie_reserved, false);
}

/* Delete a range of Packet Inspection Engine rules */
static int otto_pie_930x_rule_del(struct otto_dsa_priv *priv, int index_from, int index_to)
{
	u32 v = (index_from << 1) | (index_to << 12) | BIT(0);
	int err;

	pr_debug("%s: from %d to %d\n", __func__, index_from, index_to);
	lockdep_assert_held(&priv->pie_mutex);

	/* Write from-to and execute bit into control register */
	err = regmap_write(priv->map, RTL930X_PIE_CLR_CTRL, v);
	if (err)
		goto out;

	err = regmap_read_poll_timeout(priv->map, RTL930X_PIE_CLR_CTRL, v,
				       !(v & BIT(0)), 10, 100000);

out:
	if (err) {
		/* The command may still be pending: do not reuse any affected ID. */
		bitmap_set(priv->pie_use_bm, index_from, index_to - index_from + 1);
		dev_err(priv->dev, "PIE rule deletion failed: %d\n", err);
	}
	return err;
}

/* Write a register field and read it back: -EIO if the hardware did not keep it */
static int otto_pie_930x_write_verify(struct otto_dsa_priv *priv, u32 reg, u32 mask, u32 value)
{
	u32 v = 0;
	int err;

	err = regmap_write_bits(priv->map, reg, mask, value);
	if (err)
		return err;
	err = regmap_read(priv->map, reg, &v);
	if (err)
		return err;

	return (v & mask) == value ? 0 : -EIO;
}

/* A timed-out table operation may have left a rule active. Disable every
 * flow block before the caller releases or reuses its next-hop resources.
 * No later operation may re-enable these blocks until the switch restarts.
 */
static void otto_pie_930x_flow_fail(struct otto_dsa_priv *priv)
{
	u32 v;

	if (!READ_ONCE(priv->flow_pie_failed))
		dev_err(priv->dev, "flow table programming failed, disabling flow offload\n");
	WRITE_ONCE(priv->flow_pie_failed, true);
	if (regmap_write_bits(priv->map, RTL930X_PIE_BLK_LOOKUP_CTRL, RTL930X_PIE_FLOW_BLOCKS, 0))
		dev_err(priv->dev, "flow blocks not disabled\n");
	/* Flush the register write before returning resources to the caller. */
	regmap_read(priv->map, RTL930X_PIE_BLK_LOOKUP_CTRL, &v);
}

/* Only registers changed by flow preparation belong to this snapshot. Restore
 * their defined fields, preserving concurrent changes to retained TC blocks.
 */
struct otto_pie_flow_state {
	/* 19 shared registers plus two controls for each of 13 flow blocks. */
	struct {
		u32 reg, mask, value;
	} regs[45];
	unsigned int n_regs;
	int err;	/* first register that could not be saved */
};

static void otto_pie_930x_flow_save(struct otto_dsa_priv *priv, struct otto_pie_flow_state *state,
				    u32 reg, u32 mask)
{
	unsigned int i = state->n_regs++;
	u32 v = 0;

	state->regs[i].reg = reg;
	state->regs[i].mask = mask;
	if (!state->err)
		state->err = regmap_read(priv->map, reg, &v);
	state->regs[i].value = v & mask;
}

static int otto_pie_930x_flow_restore(struct otto_dsa_priv *priv,
				      struct otto_pie_flow_state *state, unsigned int i)
{
	return otto_pie_930x_write_verify(priv, state->regs[i].reg, state->regs[i].mask,
					  state->regs[i].value);
}

int otto_pie_930x_flow_init(struct otto_dsa_priv *priv)
{
	struct otto_pie_flow_state *state = NULL;
	struct pie_rule empty = {};
	int idx, err = 0;

	if (priv->pie->n_blocks != 16)
		return -EOPNOTSUPP;
	mutex_lock(&priv->pie_mutex);
	if (READ_ONCE(priv->flow_pie_failed) ||
	    (priv->pie_failed_blocks & RTL930X_PIE_FLOW_BLOCKS)) {
		err = -EIO;
		goto out_free;
	}
	if (READ_ONCE(priv->flow_pie_reserved))
		goto out_free;
	state = devm_kzalloc(priv->dev, sizeof(*state), GFP_KERNEL);
	if (!state) {
		err = -ENOMEM;
		goto out_unlock;
	}
	/* TC template 5 and fixed template 4 use the same source selectors as
	 * flow offload. Verify their baseline before touching shared selectors.
	 * Other configurable templates may use selectors with another meaning.
	 */
	for (int block = 0; block < RTL930X_PIE_FLOW_FIRST / PIE_BLOCK_SIZE; block++) {
		u32 templates;

		err = regmap_read(priv->map, RTL930X_PIE_BLK_TMPLTE_CTRL(block), &templates);
		if (err)
			goto out_free;
		for (int i = 0; i < 2; i++) {
			u32 t = (templates >> (i * 4)) & 0xf;

			if ((t >= RTL930X_PIE_FLOW_TEMPLATE && t <= 9) ||
			    ((t == 4 || t == PIE_USER_TEMPLATE) &&
			     otto_pie_930x_sip_selectors(priv, false)) ||
			    (t == PIE_USER_TEMPLATE &&
			     otto_pie_930x_template_check(priv, t))) {
				err = -EBUSY;
				goto out_free;
			}
		}
	}

	/* Keep the reservation throughout preparation, even while L3 mode is
	 * still off.
	 */
	err = otto_pie_930x_flow_reserve(priv);
	if (err)
		goto out_free;
	priv->flow_pie = state;

	/* Lookup is saved first and restored last, after every row is empty. */
	otto_pie_930x_flow_save(priv, state, RTL930X_PIE_BLK_LOOKUP_CTRL, RTL930X_PIE_FLOW_BLOCKS);
	otto_pie_930x_flow_save(priv, state, RTL930X_PIE_BLK_PHASE_CTRL, RTL930X_PIE_FLOW_BLOCKS);
	for (int t = RTL930X_PIE_FLOW_TEMPLATE; t <= RTL930X_PIE_FLOW6_TAIL_TEMPLATE; t++)
		for (int i = 0; i < PIE_USER_TEMPLATE_WORDS; i++)
			otto_pie_930x_flow_save(priv, state, RTL930X_PIE_TMPLTE_CTRL(t) + i * 4,
						otto_pie_user_template_mask(i));
	for (int i = 0; i < 12; i++)
		if (i < 2 || i >= 6)
			otto_pie_930x_flow_save(priv, state, RTL930X_PARSER_FIELD_SELECTOR(i),
						RTL930X_PARSER_FIELD_SELECTOR_MASK);
	for (int block = RTL930X_PIE_FLOW_FIRST / PIE_BLOCK_SIZE;
	     block < RTL930X_PIE_FLOW_END / PIE_BLOCK_SIZE; block++) {
		otto_pie_930x_flow_save(priv, state, RTL930X_PIE_BLK_GROUP_CTRL(block),
					GENMASK(7, 0));
		otto_pie_930x_flow_save(priv, state, RTL930X_PIE_BLK_TMPLTE_CTRL(block),
					GENMASK(7, 0));
	}
	/* A snapshot that misses a register cannot be restored */
	err = state->err;
	if (err)
		goto out_fail;

	err = otto_pie_930x_write_verify(priv, RTL930X_PIE_BLK_LOOKUP_CTRL,
					 RTL930X_PIE_FLOW_BLOCKS, 0);
	if (err)
		goto out_fail;
	for (idx = RTL930X_PIE_FLOW_FIRST; idx < RTL930X_PIE_FLOW_END; idx++) {
		err = otto_pie_930x_rule_write(priv, idx, &empty);
		if (err)
			goto out_fail;
	}

	/* SDK dal_longan_pie_template_set(): five six-bit field selectors per
	 * register, three registers for each configurable template (IDs 5..9).
	 */
	for (int t = RTL930X_PIE_FLOW_TEMPLATE; t <= RTL930X_PIE_FLOW6_TAIL_TEMPLATE; t++) {
		err = otto_pie_930x_template_setup(priv, t);
		if (err)
			goto out_fail;
	}

	/* Format 4 starts at the IP header; offset zero yields version/IHL and
	 * TOS. Requiring 0x45 in its first byte leaves IPv4 options in software.
	 */
	err = otto_pie_930x_write_verify(priv, RTL930X_PARSER_FIELD_SELECTOR(0),
					 RTL930X_PARSER_FIELD_SELECTOR_MASK, 4);
	if (err)
		goto out_fail;
	/* L3 format 2 starts after EtherType and bypasses VLAN tags. RTL9303
	 * hardware captures confirm that the offset counts 16-bit words:
	 * offset 3 selects IPv6 bytes 6..7 (Next Header and Hop Limit).
	 * Match the base Next Header to exclude extension chains even when
	 * the parser exposes their final transport fields.
	 */
	err = otto_pie_930x_write_verify(priv, RTL930X_PARSER_FIELD_SELECTOR(1),
					 RTL930X_PARSER_FIELD_SELECTOR_MASK, 2 | (3 << 3));
	if (err)
		goto out_fail;
	/* Longan assigns the same physical template IDs to SIP2..7 and user
	 * selectors 6..11. Define both interpretations identically instead of
	 * depending on parser reset/bootloader state. IPv6 SIP2 is header bytes
	 * 18..19, through SIP7 at bytes 8..9: word offsets 9 down to 4.
	 */
	err = otto_pie_930x_sip_selectors(priv, true);
	if (err)
		goto out_fail;
	/* Longan permits any block to select VACL, including blocks 8..15
	 * that the default driver setup assigns to IACL. Force-routing action
	 * 6 is a VACL action. Leave the earlier tc blocks and their templates
	 * untouched so they retain priority over connection forwarding.
	 */
	err = otto_pie_930x_write_verify(priv, RTL930X_PIE_BLK_PHASE_CTRL,
					 RTL930X_PIE_FLOW_BLOCKS, 0);
	if (err)
		goto out_fail;
	for (int block = RTL930X_PIE_FLOW_FIRST / PIE_BLOCK_SIZE;
	     block < RTL930X_PIE_FLOW_END / PIE_BLOCK_SIZE; block++) {
		u32 templates = block < RTL930X_PIE_FLOW6_FIRST / PIE_BLOCK_SIZE ?
				RTL930X_PIE_FLOW_TEMPLATE :
				RTL930X_PIE_FLOW6_HEAD_TEMPLATE |
				(RTL930X_PIE_FLOW6_TAIL_TEMPLATE << 4);

		/* Lower group, logic, then physical block IDs win. Give flows
		 * the lowest group/logic priority; any earlier tc block wins,
		 * including when it also uses the maximum group/logic IDs.
		 */
		err = otto_pie_930x_write_verify(priv, RTL930X_PIE_BLK_GROUP_CTRL(block),
						 GENMASK(7, 0), GENMASK(7, 0));
		if (err)
			goto out_fail;
		err = otto_pie_930x_write_verify(priv, RTL930X_PIE_BLK_TMPLTE_CTRL(block),
						 GENMASK(7, 0), templates);
		if (err)
			goto out_fail;
	}

	goto out_unlock;
out_fail:
	otto_pie_930x_flow_fail(priv);
	goto out_unlock;
out_free:
	if (state)
		devm_kfree(priv->dev, state);
out_unlock:
	mutex_unlock(&priv->pie_mutex);
	return err;
}

/* The flow controller gates callbacks and removes all rules before release.
 * Failed hardware operations retain ownership until reboot: restoring a saved
 * lookup bit could otherwise expose a stale rule with a reused next-hop.
 */
int otto_pie_930x_flow_cleanup(struct otto_dsa_priv *priv)
{
	struct otto_pie_flow_state *state;
	struct pie_rule empty = {};
	int idx, err = 0;

	mutex_lock(&priv->pie_mutex);
	if (!READ_ONCE(priv->flow_pie_reserved))
		goto out_unlock;
	if (READ_ONCE(priv->flow_pie_failed)) {
		err = -EIO;
		goto out_unlock;
	}
	idx = find_next_bit(priv->pie_use_bm, RTL930X_PIE_FLOW_END,
			    RTL930X_PIE_FLOW_FIRST);
	if (idx < RTL930X_PIE_FLOW_END) {
		err = -EBUSY;
		goto out_unlock;
	}
	state = priv->flow_pie;
	err = otto_pie_930x_write_verify(priv, RTL930X_PIE_BLK_LOOKUP_CTRL,
					 RTL930X_PIE_FLOW_BLOCKS, 0);
	if (err)
		goto out_fail;
	for (idx = RTL930X_PIE_FLOW_FIRST; idx < RTL930X_PIE_FLOW_END; idx++) {
		err = otto_pie_930x_rule_write(priv, idx, &empty);
		if (err)
			goto out_fail;
	}
	for (unsigned int i = 1; i < state->n_regs; i++) {
		err = otto_pie_930x_flow_restore(priv, state, i);
		if (err)
			goto out_fail;
	}
	err = otto_pie_930x_flow_restore(priv, state, 0);
	if (err)
		goto out_fail;
	otto_pie_930x_flow_release(priv);
	priv->flow_pie = NULL;
	devm_kfree(priv->dev, state);
	goto out_unlock;
out_fail:
	otto_pie_930x_flow_fail(priv);
out_unlock:
	mutex_unlock(&priv->pie_mutex);
	return err;
}

/* A register in a debug dump, zero if it cannot be read */
static u32 otto_pie_930x_dump_reg(struct otto_dsa_priv *priv, u32 reg)
{
	u32 v = 0;

	regmap_read(priv->map, reg, &v);

	return v;
}

/* Read the hardware image, rather than re-encoding the software rule. The flow
 * controller holds its lock so row ownership cannot change during this dump.
 */
int otto_pie_930x_flow_dump(struct otto_dsa_priv *priv, struct seq_file *s,
			  const struct pie_rule *pr)
{
	u32 entry[19], counter[2];
	int rows = pr && pr->n_rules == 2 ? 2 : 1;
	int err = 0;

	if (priv->pie->n_blocks != 16)
		return -EOPNOTSUPP;
	if (pr && (pr->id < RTL930X_PIE_FLOW_FIRST ||
		   pr->id + rows > RTL930X_PIE_FLOW_END))
		return -EINVAL;
	mutex_lock(&priv->pie_mutex);
	mutex_lock(&priv->reg_mutex);
	if (!pr) {
		seq_printf(s, "phase %08x\nlookup %08x\n",
			   otto_pie_930x_dump_reg(priv, RTL930X_PIE_BLK_PHASE_CTRL),
			   otto_pie_930x_dump_reg(priv, RTL930X_PIE_BLK_LOOKUP_CTRL));
		for (int i = 0; i < 12; i++) {
			u32 reg = RTL930X_PARSER_FIELD_SELECTOR(i);

			if (i > 1 && i < 6)
				continue;
			seq_printf(s, "selector %d %08x\n", i, otto_pie_930x_dump_reg(priv, reg));
		}
		for (int t = RTL930X_PIE_FLOW_TEMPLATE;
		     t <= RTL930X_PIE_FLOW6_TAIL_TEMPLATE; t++) {
			u32 reg = RTL930X_PIE_TMPLTE_CTRL(t);

			seq_printf(s, "template %d %08x %08x %08x\n", t,
				   otto_pie_930x_dump_reg(priv, reg),
				   otto_pie_930x_dump_reg(priv, reg + 4),
				   otto_pie_930x_dump_reg(priv, reg + 8));
		}
		for (int block = RTL930X_PIE_FLOW_FIRST / PIE_BLOCK_SIZE;
		     block < RTL930X_PIE_FLOW_END / PIE_BLOCK_SIZE; block++)
			seq_printf(s, "block %d templates %08x group %08x\n", block,
				   otto_pie_930x_dump_reg(priv, RTL930X_PIE_BLK_TMPLTE_CTRL(block)),
				   otto_pie_930x_dump_reg(priv, RTL930X_PIE_BLK_GROUP_CTRL(block)));
		goto out_unlock;
	}
	for (int i = 0; i < rows; i++) {
		int row = pr->id + i;
		u32 hits = otto_pie_930x_dump_reg(priv, RTL930X_PIE_RULE_HIT_INDICATION(row / 32));

		seq_printf(s, "row %d hit %u\n", row, !!(hits & BIT(row % 32)));
		err = otto_table_read(RTL9300_TBL_IACL, row, &entry);
		if (err) {
			seq_printf(s, "row %d acl_error %d\n", row, err);
			break;
		}
		seq_printf(s, "row %d acl", row);
		for (int word = 0; word < ARRAY_SIZE(entry); word++)
			seq_printf(s, " %08x", entry[word]);
		seq_putc(s, '\n');
		err = otto_table_read(RTL9300_TBL_LOG, row, &counter);
		if (err) {
			seq_printf(s, "row %d log_error %d\n", row, err);
			break;
		}
		seq_printf(s, "row %d log %08x %08x\n", row, counter[0], counter[1]);
	}
out_unlock:
	mutex_unlock(&priv->reg_mutex);
	mutex_unlock(&priv->pie_mutex);
	return err;
}

static int otto_pie_930x_flow_counters_clear(struct otto_dsa_priv *priv, int idx, int rows)
{
	u32 empty[2] = {};
	int err = 0;

	mutex_lock(&priv->reg_mutex);
	for (int i = 0; i < rows; i++) {
		err = otto_table_write(RTL9300_TBL_LOG, idx + i, &empty);
		if (err)
			break;
		/* Longan hit indications are sticky W1C bits, independent of LOG.
		 * Reset only this owned row after its counter is initialized. This
		 * refreshes diagnostics; forwarding and aging use the LOG counter.
		 */
		err = regmap_write(priv->map, RTL930X_PIE_RULE_HIT_INDICATION((idx + i) / 32),
				   BIT((idx + i) % 32));
		if (err)
			break;
	}
	mutex_unlock(&priv->reg_mutex);
	return err;
}

int otto_pie_930x_flow_rule_add(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	struct pie_rule companion = {};
	int idx, err;

	if (!otto_l3_fasttrack(priv))
		return -EOPNOTSUPP;

	mutex_lock(&priv->pie_mutex);
	if (!READ_ONCE(priv->flow_pie_reserved)) {
		err = -EOPNOTSUPP;
		goto out_unlock;
	}
	if (READ_ONCE(priv->flow_pie_failed)) {
		err = -EIO;
		goto out_unlock;
	}
	if (pr->is_ipv6) {
		for (idx = RTL930X_PIE_FLOW6_FIRST; idx < RTL930X_PIE_FLOW_END; idx += 2)
			if (!test_bit(idx, priv->pie_use_bm) &&
			    !test_bit(idx + 1, priv->pie_use_bm))
				break;
	} else {
		idx = find_next_zero_bit(priv->pie_use_bm, RTL930X_PIE_FLOW6_FIRST,
					 RTL930X_PIE_FLOW_FIRST);
	}
	if (idx >= (pr->is_ipv6 ? RTL930X_PIE_FLOW_END : RTL930X_PIE_FLOW6_FIRST)) {
		err = -ENOSPC;
		goto out_unlock;
	}

	pr->phase = PHASE_VACL;
	pr->is_egress = false;
	pr->id = idx;
	pr->n_rules = pr->is_ipv6 ? 2 : 1;
	pr->tid = 0;
	pr->tid_m = 1;
	pr->frame_type = pr->is_ipv6 ? 3 : 2;
	pr->frame_type_m = 3;
	pr->cond_and1 = pr->is_ipv6;
	pr->cond_and2 = false;
	pr->igr_normal_port = true;
	pr->igr_normal_port_m = true;
	pr->not_first_frag = false;
	pr->not_first_frag_m = true;
	pr->content_too_deep = false;
	pr->content_too_deep_m = true;
	/* L34_HEADER bit 2 catches every fragment, including the first one.
	 * TTL buckets 2 (2..254) and 3 (255) both have bit 1 set.
	 */
	pr->l34_header = BIT(1);
	pr->l34_header_m = BIT(1) | BIT(2);
	if (pr->is_ipv6) {
		pr->l34_header_m |= GENMASK(12, 6);
		pr->field_selector1 = (pr->tos_proto & 0xff) << 8;
		pr->field_selector1_m = 0xff00;
		pr->field_selector_valid = BIT(1);
		pr->field_selector_valid_m = BIT(1);
	} else {
		pr->field_selector0 = 0x4500;
		pr->field_selector0_m = 0xff00;
		pr->field_selector_valid = BIT(0);
		pr->field_selector_valid_m = BIT(0);
	}
	pr->packet_cntr = idx;
	pr->last_packet_cnt = 0;
	pr->log_sel = true;
	pr->log_octets = false;
	pr->valid = true;

	/* RTL930x logs one complete LOG entry per rule ID. Clear it before
	 * publishing the classifier so recycled IDs never inherit traffic.
	 */
	err = otto_pie_930x_flow_counters_clear(priv, idx, pr->n_rules);
	if (err)
		goto out_fail;

	if (pr->is_ipv6) {
		/* Longan aggr_1 joins even row 2n with 2n+1 in one block. The
		 * combined hit belongs to the lower row, which alone has actions.
		 * Publish the inert companion first and the AND1 head last: no
		 * intermediate state can route a partial IPv6 address match.
		 */
		companion.phase = PHASE_VACL;
		companion.is_ipv6 = true;
		companion.valid = true;
		companion.tid = 1;
		companion.tid_m = 1;
		companion.frame_type = 3;
		companion.frame_type_m = 3;
		companion.frame_type_l4 = pr->frame_type_l4;
		companion.frame_type_l4_m = pr->frame_type_l4_m;
		companion.dip6 = pr->dip6;
		companion.dip6_m = pr->dip6_m;
		companion.tos_proto = pr->tos_proto;
		companion.tos_proto_m = pr->tos_proto_m;
		companion.tcp_info = pr->tcp_info;
		companion.tcp_info_m = pr->tcp_info_m;
		companion.sport = pr->sport;
		companion.sport_m = pr->sport_m;
		companion.dport = pr->dport;
		companion.dport_m = pr->dport_m;
		err = otto_pie_930x_rule_write(priv, idx + 1, &companion);
		if (err)
			goto out_fail;
	}

	err = otto_pie_930x_rule_write(priv, idx, pr);
	if (err)
		goto out_fail;
	for (int i = 0; i < pr->n_rules; i++)
		set_bit(idx + i, priv->pie_use_bm);
	err = otto_pie_930x_lookup_enable(priv, idx);
	if (err)
		goto out_fail;
	goto out_unlock;
out_fail:
	pr->valid = false;
	otto_pie_930x_flow_fail(priv);
out_unlock:
	mutex_unlock(&priv->pie_mutex);
	return err;
}

void otto_pie_930x_flow_rule_rm(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	struct pie_rule empty = {};
	int rows = pr->n_rules == 2 ? 2 : 1;
	int err = 0;

	if (pr->id < RTL930X_PIE_FLOW_FIRST || pr->id + rows > RTL930X_PIE_FLOW_END)
		return;

	mutex_lock(&priv->pie_mutex);
	pr->valid = false;
	if (!READ_ONCE(priv->flow_pie_failed)) {
		/* Withdraw the forwarding head before touching its companion. */
		for (int i = 0; i < rows; i++) {
			err = otto_pie_930x_rule_write(priv, pr->id + i, &empty);
			if (err)
				break;
		}
		if (!err)
			err = otto_pie_930x_flow_counters_clear(priv, pr->id, rows);
		if (err)
			otto_pie_930x_flow_fail(priv);
	}
	for (int i = 0; i < rows; i++)
		clear_bit(pr->id + i, priv->pie_use_bm);
	mutex_unlock(&priv->pie_mutex);
}

static void otto_pie_930x_rule_rm(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	int rows = otto_pie_rule_rows(pr);
	int idx = pr->id;
	int err = 0;

	if (idx < 0 || idx + rows > priv->pie->n_blocks * PIE_BLOCK_SIZE)
		return;

	guard(mutex)(&priv->pie_mutex);

	/* The row with the action goes first */
	for (int i = 0; i < rows && !err; i++)
		err = otto_pie_930x_rule_del(priv, idx + i, idx + i);
	if (!err) {
		bitmap_clear(priv->pie_use_bm, idx, rows);
		return;
	}

	/* The caller forgets the rule either way, so it must not stay active:
	 * invalidate its rows in the table, or disable the block if that fails
	 * too. The clear command may still be pending, so keep the rows taken.
	 */
	otto_pie_930x_rule_rollback(priv, pr);
	bitmap_set(priv->pie_use_bm, idx, rows);
}

static int otto_pie_930x_init(struct otto_dsa_priv *priv)
{
	u32 template_selectors;
	int err;

	mutex_init(&priv->pie_mutex);

	guard(mutex)(&priv->pie_mutex);

	pr_debug("%s\n", __func__);
	/* Enable ACL lookup on all ports, including CPU_PORT */
	for (int i = 0; i <= priv->r->cpu_port; i++)
		regmap_write(priv->map, RTL930X_ACL_PORT_LOOKUP_CTRL(i), 1);

	/* Include IPG in metering */
	regmap_write_bits(priv->map, RTL930X_METER_GLB_CTRL, 1, 1);

	/* Delete all present rules, block size is 128 on all SoC families */
	err = otto_pie_930x_rule_del(priv, 0, priv->pie->n_blocks * PIE_BLOCK_SIZE - 1);
	if (err)
		return err;

	/* Assign blocks 0-7 to VACL phase (bit = 0), blocks 8-15 to IACL (bit = 1) */
	regmap_write(priv->map, RTL930X_PIE_BLK_PHASE_CTRL, 0xff00);

	/* Enable predefined templates 0, 1 for first quarter of all blocks */
	template_selectors = 0 | (1 << 4);
	for (int i = 0; i < priv->pie->n_blocks / 4; i++)
		regmap_write(priv->map, RTL930X_PIE_BLK_TMPLTE_CTRL(i), template_selectors);

	/* Enable predefined templates 2, 3 for second quarter of all blocks */
	template_selectors = 2 | (3 << 4);
	for (int i = priv->pie->n_blocks / 4; i < priv->pie->n_blocks / 2; i++)
		regmap_write(priv->map, RTL930X_PIE_BLK_TMPLTE_CTRL(i), template_selectors);

	/* Enable predefined templates 0, 1 for third half of all blocks */
	template_selectors = 0 | (1 << 4);
	for (int i = priv->pie->n_blocks / 2; i < priv->pie->n_blocks * 3 / 4; i++)
		regmap_write(priv->map, RTL930X_PIE_BLK_TMPLTE_CTRL(i), template_selectors);

	/* Enable predefined templates 2, 3 for fourth quater of all blocks */
	template_selectors = 2 | (3 << 4);
	for (int i = priv->pie->n_blocks * 3 / 4; i < priv->pie->n_blocks; i++)
		regmap_write(priv->map, RTL930X_PIE_BLK_TMPLTE_CTRL(i), template_selectors);

	err = otto_pie_930x_template_setup(priv, PIE_USER_TEMPLATE);
	if (!err)
		err = otto_pie_930x_sip_selectors(priv, true);
	if (err) {
		/* Blocks 1 and 2 keep the predefined templates chosen above */
		dev_err(priv->dev, "PIE user template %d not set up (%d)\n",
			PIE_USER_TEMPLATE, err);
		return 0;
	}

	/* TC keeps blocks 0 to 2 when flow offload reserves the others: they
	 * hold templates 0/1, 2/4 and 3/5. Templates 3 and 5 share a block, so
	 * that rows for an IPv6 destination and an IPv6 source can be joined.
	 */
	err = regmap_write(priv->map, RTL930X_PIE_BLK_TMPLTE_CTRL(1), 2 | (4 << 4));
	if (!err)
		err = regmap_write(priv->map, RTL930X_PIE_BLK_TMPLTE_CTRL(2),
				   3 | (PIE_USER_TEMPLATE << 4));
	if (err)
		dev_err(priv->dev, "PIE templates for blocks 1 and 2 not selected (%d)\n", err);

	return 0;
}

const struct otto_pie_cfg otto_pie_930x_cfg = {
	.cls_flower = true,
	.n_blocks = 16,
	.rule_id_is_log_counter = true,

	.init = otto_pie_930x_init,
	.rule_add = otto_pie_930x_rule_add,
	.rule_rm = otto_pie_930x_rule_rm,
	.tc_block_status = otto_pie_930x_tc_block_status,
};

/* RTL931X */

/* Definition of the RTL931X-specific template field IDs as used in the PIE */
enum rtl931x_template_field_id {
	RTL931X_TEMPLATE_FIELD_SPM0 = 1,
	RTL931X_TEMPLATE_FIELD_SPM1 = 2,
	RTL931X_TEMPLATE_FIELD_SPM2 = 3,
	RTL931X_TEMPLATE_FIELD_SPM3 = 4,
	RTL931X_TEMPLATE_FIELD_DMAC0 = 9,
	RTL931X_TEMPLATE_FIELD_DMAC1 = 10,
	RTL931X_TEMPLATE_FIELD_DMAC2 = 11,
	RTL931X_TEMPLATE_FIELD_SMAC0 = 12,
	RTL931X_TEMPLATE_FIELD_SMAC1 = 13,
	RTL931X_TEMPLATE_FIELD_SMAC2 = 14,
	RTL931X_TEMPLATE_FIELD_ETHERTYPE = 15,
	RTL931X_TEMPLATE_FIELD_OTAG = 16,
	RTL931X_TEMPLATE_FIELD_ITAG = 17,
	RTL931X_TEMPLATE_FIELD_SIP0 = 18,
	RTL931X_TEMPLATE_FIELD_SIP1 = 19,
	RTL931X_TEMPLATE_FIELD_DIP0 = 20,
	RTL931X_TEMPLATE_FIELD_DIP1 = 21,
	RTL931X_TEMPLATE_FIELD_IP_TOS_PROTO = 22,
	RTL931X_TEMPLATE_FIELD_L4_SPORT = 23,
	RTL931X_TEMPLATE_FIELD_L4_DPORT = 24,
	RTL931X_TEMPLATE_FIELD_L34_HEADER = 25,
	RTL931X_TEMPLATE_FIELD_TCP_INFO = 26,
	RTL931X_TEMPLATE_FIELD_SIP2 = 34,
	RTL931X_TEMPLATE_FIELD_SIP3 = 35,
	RTL931X_TEMPLATE_FIELD_SIP4 = 36,
	RTL931X_TEMPLATE_FIELD_SIP5 = 37,
	RTL931X_TEMPLATE_FIELD_SIP6 = 38,
	RTL931X_TEMPLATE_FIELD_SIP7 = 39,
	RTL931X_TEMPLATE_FIELD_DIP2 = 42,
	RTL931X_TEMPLATE_FIELD_DIP3 = 43,
	RTL931X_TEMPLATE_FIELD_DIP4 = 44,
	RTL931X_TEMPLATE_FIELD_DIP5 = 45,
	RTL931X_TEMPLATE_FIELD_DIP6 = 46,
	RTL931X_TEMPLATE_FIELD_DIP7 = 47,
	RTL931X_TEMPLATE_FIELD_FLOW_LABEL = 49,
	RTL931X_TEMPLATE_FIELD_DSAP_SSAP = 50,
	RTL931X_TEMPLATE_FIELD_FWD_VID = 52,
	RTL931X_TEMPLATE_FIELD_RANGE_CHK = 53,
	RTL931X_TEMPLATE_FIELD_SLP = 55,
	RTL931X_TEMPLATE_FIELD_DLP = 56,
	RTL931X_TEMPLATE_FIELD_META_DATA = 57,
	RTL931X_TEMPLATE_FIELD_FIRST_MPLS1 = 60,
	RTL931X_TEMPLATE_FIELD_FIRST_MPLS2 = 61,
	RTL931X_TEMPLATE_FIELD_DPM3 = 8,
};

/* The meaning of RTL931X_TEMPLATE_FIELD_VLAN depends on phase and the configuration in
 * RTL931X_PIE_CTRL. We use always the same definition and map to the inner VLAN tag:
 */
#define RTL931X_TEMPLATE_FIELD_VLAN RTL931X_TEMPLATE_FIELD_ITAG

/* Number of fixed templates predefined in the RTL9300 SoC */
#define RTL931X_N_FIXED_TEMPLATES 5
/* RTL931x specific predefined templates */
static enum rtl931x_template_field_id rtl931x_fixed_templates[RTL931X_N_FIXED_TEMPLATES][N_FIXED_FIELDS_RTL931X] = {
	{
		RTL931X_TEMPLATE_FIELD_DMAC0, RTL931X_TEMPLATE_FIELD_DMAC1, RTL931X_TEMPLATE_FIELD_DMAC2,
		RTL931X_TEMPLATE_FIELD_SMAC0, RTL931X_TEMPLATE_FIELD_SMAC1, RTL931X_TEMPLATE_FIELD_SMAC2,
		RTL931X_TEMPLATE_FIELD_VLAN, RTL931X_TEMPLATE_FIELD_IP_TOS_PROTO, RTL931X_TEMPLATE_FIELD_DSAP_SSAP,
		RTL931X_TEMPLATE_FIELD_ETHERTYPE, RTL931X_TEMPLATE_FIELD_SPM0, RTL931X_TEMPLATE_FIELD_SPM1,
		RTL931X_TEMPLATE_FIELD_SPM2, RTL931X_TEMPLATE_FIELD_SPM3
	}, {
		RTL931X_TEMPLATE_FIELD_SIP0, RTL931X_TEMPLATE_FIELD_SIP1, RTL931X_TEMPLATE_FIELD_DIP0,
		RTL931X_TEMPLATE_FIELD_DIP1, RTL931X_TEMPLATE_FIELD_IP_TOS_PROTO, RTL931X_TEMPLATE_FIELD_TCP_INFO,
		RTL931X_TEMPLATE_FIELD_L4_SPORT, RTL931X_TEMPLATE_FIELD_L4_DPORT, RTL931X_TEMPLATE_FIELD_VLAN,
		RTL931X_TEMPLATE_FIELD_RANGE_CHK, RTL931X_TEMPLATE_FIELD_SPM0, RTL931X_TEMPLATE_FIELD_SPM1,
		RTL931X_TEMPLATE_FIELD_SPM2, RTL931X_TEMPLATE_FIELD_SPM3
	}, {
		RTL931X_TEMPLATE_FIELD_DMAC0, RTL931X_TEMPLATE_FIELD_DMAC1, RTL931X_TEMPLATE_FIELD_DMAC2,
		RTL931X_TEMPLATE_FIELD_VLAN, RTL931X_TEMPLATE_FIELD_ETHERTYPE, RTL931X_TEMPLATE_FIELD_IP_TOS_PROTO,
		RTL931X_TEMPLATE_FIELD_SIP0, RTL931X_TEMPLATE_FIELD_SIP1, RTL931X_TEMPLATE_FIELD_DIP0,
		RTL931X_TEMPLATE_FIELD_DIP1, RTL931X_TEMPLATE_FIELD_L4_SPORT, RTL931X_TEMPLATE_FIELD_L4_DPORT,
		RTL931X_TEMPLATE_FIELD_META_DATA, RTL931X_TEMPLATE_FIELD_SLP
	}, {
		RTL931X_TEMPLATE_FIELD_DIP0, RTL931X_TEMPLATE_FIELD_DIP1, RTL931X_TEMPLATE_FIELD_DIP2,
		RTL931X_TEMPLATE_FIELD_DIP3, RTL931X_TEMPLATE_FIELD_DIP4, RTL931X_TEMPLATE_FIELD_DIP5,
		RTL931X_TEMPLATE_FIELD_DIP6, RTL931X_TEMPLATE_FIELD_DIP7, RTL931X_TEMPLATE_FIELD_IP_TOS_PROTO,
		RTL931X_TEMPLATE_FIELD_TCP_INFO, RTL931X_TEMPLATE_FIELD_L4_SPORT, RTL931X_TEMPLATE_FIELD_L4_DPORT,
		RTL931X_TEMPLATE_FIELD_RANGE_CHK, RTL931X_TEMPLATE_FIELD_SLP
	}, {
		RTL931X_TEMPLATE_FIELD_SIP0, RTL931X_TEMPLATE_FIELD_SIP1, RTL931X_TEMPLATE_FIELD_SIP2,
		RTL931X_TEMPLATE_FIELD_SIP3, RTL931X_TEMPLATE_FIELD_SIP4, RTL931X_TEMPLATE_FIELD_SIP5,
		RTL931X_TEMPLATE_FIELD_SIP6, RTL931X_TEMPLATE_FIELD_SIP7, RTL931X_TEMPLATE_FIELD_META_DATA,
		RTL931X_TEMPLATE_FIELD_VLAN, RTL931X_TEMPLATE_FIELD_SPM0, RTL931X_TEMPLATE_FIELD_SPM1,
		RTL931X_TEMPLATE_FIELD_SPM2, RTL931X_TEMPLATE_FIELD_SPM3
	},
};

static void otto_pie_931x_lookup_enable(struct otto_dsa_priv *priv, int index)
{
	int block = index / PIE_BLOCK_SIZE;

	regmap_write_bits(priv->map, RTL931X_PIE_BLK_LOOKUP_CTRL, BIT(block), BIT(block));
}

/* Fills the data in the intermediate representation in the pie_rule structure
 * into a data field for a given template field field_type
 * TODO: This function looks very similar to the function of the rtl9300, but
 * since it uses the physical template_field_id, which are different for each
 * SoC and there are other field types, it is actually not. If we would also use
 * an intermediate representation for a field type, we would could have one
 * pie_data_fill function for all SoCs, provided we have also for each SoC a
 * function to map between physical and intermediate field type
 */
static int otto_pie_931x_data_fill(enum rtl931x_template_field_id field_type, struct pie_rule *pr, u16 *data, u16 *data_m)
{
	int word;

	*data = *data_m = 0;

	switch (field_type) {
	case RTL931X_TEMPLATE_FIELD_SPM0:
		*data = pr->spm;
		*data_m = pr->spm_m;
		break;
	case RTL931X_TEMPLATE_FIELD_SPM1:
		*data = pr->spm >> 16;
		*data_m = pr->spm_m >> 16;
		break;
	case RTL931X_TEMPLATE_FIELD_OTAG:
		*data = pr->otag;
		*data_m = pr->otag_m;
		break;
	case RTL931X_TEMPLATE_FIELD_SMAC0:
		*data = pr->smac[4];
		*data = (*data << 8) | pr->smac[5];
		*data_m = pr->smac_m[4];
		*data_m = (*data_m << 8) | pr->smac_m[5];
		break;
	case RTL931X_TEMPLATE_FIELD_SMAC1:
		*data = pr->smac[2];
		*data = (*data << 8) | pr->smac[3];
		*data_m = pr->smac_m[2];
		*data_m = (*data_m << 8) | pr->smac_m[3];
		break;
	case RTL931X_TEMPLATE_FIELD_SMAC2:
		*data = pr->smac[0];
		*data = (*data << 8) | pr->smac[1];
		*data_m = pr->smac_m[0];
		*data_m = (*data_m << 8) | pr->smac_m[1];
		break;
	case RTL931X_TEMPLATE_FIELD_DMAC0:
		*data = pr->dmac[4];
		*data = (*data << 8) | pr->dmac[5];
		*data_m = pr->dmac_m[4];
		*data_m = (*data_m << 8) | pr->dmac_m[5];
		break;
	case RTL931X_TEMPLATE_FIELD_DMAC1:
		*data = pr->dmac[2];
		*data = (*data << 8) | pr->dmac[3];
		*data_m = pr->dmac_m[2];
		*data_m = (*data_m << 8) | pr->dmac_m[3];
		break;
	case RTL931X_TEMPLATE_FIELD_DMAC2:
		*data = pr->dmac[0];
		*data = (*data << 8) | pr->dmac[1];
		*data_m = pr->dmac_m[0];
		*data_m = (*data_m << 8) | pr->dmac_m[1];
		break;
	case RTL931X_TEMPLATE_FIELD_ETHERTYPE:
		*data = pr->ethertype;
		*data_m = pr->ethertype_m;
		break;
	case RTL931X_TEMPLATE_FIELD_ITAG:
		*data = pr->itag;
		*data_m = pr->itag_m;
		break;
	case RTL931X_TEMPLATE_FIELD_SIP0:
		if (pr->is_ipv6) {
			*data = ntohs(pr->sip6.s6_addr16[7]);
			*data_m = ntohs(pr->sip6_m.s6_addr16[7]);
		} else {
			*data = pr->sip;
			*data_m = pr->sip_m;
		}
		break;
	case RTL931X_TEMPLATE_FIELD_SIP1:
		if (pr->is_ipv6) {
			*data = ntohs(pr->sip6.s6_addr16[6]);
			*data_m = ntohs(pr->sip6_m.s6_addr16[6]);
		} else {
			*data = pr->sip >> 16;
			*data_m = pr->sip_m >> 16;
		}
		break;
	case RTL931X_TEMPLATE_FIELD_SIP2:
	case RTL931X_TEMPLATE_FIELD_SIP3:
	case RTL931X_TEMPLATE_FIELD_SIP4:
	case RTL931X_TEMPLATE_FIELD_SIP5:
	case RTL931X_TEMPLATE_FIELD_SIP6:
	case RTL931X_TEMPLATE_FIELD_SIP7:
		word = 5 - (field_type - RTL931X_TEMPLATE_FIELD_SIP2);
		*data = ntohs(pr->sip6.s6_addr16[word]);
		*data_m = ntohs(pr->sip6_m.s6_addr16[word]);
		break;
	case RTL931X_TEMPLATE_FIELD_DIP0:
		if (pr->is_ipv6) {
			*data = ntohs(pr->dip6.s6_addr16[7]);
			*data_m = ntohs(pr->dip6_m.s6_addr16[7]);
		} else {
			*data = pr->dip;
			*data_m = pr->dip_m;
		}
		break;
	case RTL931X_TEMPLATE_FIELD_DIP1:
		if (pr->is_ipv6) {
			*data = ntohs(pr->dip6.s6_addr16[6]);
			*data_m = ntohs(pr->dip6_m.s6_addr16[6]);
		} else {
			*data = pr->dip >> 16;
			*data_m = pr->dip_m >> 16;
		}
		break;
	case RTL931X_TEMPLATE_FIELD_DIP2:
	case RTL931X_TEMPLATE_FIELD_DIP3:
	case RTL931X_TEMPLATE_FIELD_DIP4:
	case RTL931X_TEMPLATE_FIELD_DIP5:
	case RTL931X_TEMPLATE_FIELD_DIP6:
	case RTL931X_TEMPLATE_FIELD_DIP7:
		word = 5 - (field_type - RTL931X_TEMPLATE_FIELD_DIP2);
		*data = ntohs(pr->dip6.s6_addr16[word]);
		*data_m = ntohs(pr->dip6_m.s6_addr16[word]);
		break;
	case RTL931X_TEMPLATE_FIELD_IP_TOS_PROTO:
		*data = pr->tos_proto;
		*data_m = pr->tos_proto_m;
		break;
	case RTL931X_TEMPLATE_FIELD_L4_SPORT:
		/* Also the ICMP field of the RTL931x; an ICMP rule has no ports */
		*data = pr->icmp_igmp_m ? pr->icmp_igmp : pr->sport;
		*data_m = pr->icmp_igmp_m ? pr->icmp_igmp_m : pr->sport_m;
		break;
	case RTL931X_TEMPLATE_FIELD_L4_DPORT:
		*data = pr->dport;
		*data_m = pr->dport_m;
		break;
	case RTL931X_TEMPLATE_FIELD_DSAP_SSAP:
		*data = pr->dsap_ssap;
		*data_m = pr->dsap_ssap_m;
		break;
	case RTL931X_TEMPLATE_FIELD_TCP_INFO:
		*data = pr->tcp_info;
		*data_m = pr->tcp_info_m;
		break;
	case RTL931X_TEMPLATE_FIELD_RANGE_CHK:
		pr_debug("RTL931X_TEMPLATE_FIELD_RANGE_CHK: not configured\n");
		break;
	default:
		pr_debug("%s: unknown field %d\n", __func__, field_type);
		return -1;
	}

	return 0;
}

/* The entry is a 704-bit vector, held in r[] from its most significant word down */
static void otto_pie_931x_set_u16(u32 r[], unsigned int bit, u16 val)
{
	r[RTL931X_PIE_ENTRY_WORDS - 1 - bit / 32] |= (u32)val << (bit % 32);
}

/* Fills in the templated match fields of the entry from the pie_rule. The RTL931X has 14 of
 * them, two more than the other SoCs: field i takes bits 480 + 16 * i of the entry, and its
 * mask bits 240 + 16 * i.
 */
static void otto_pie_931x_write_templated(u32 r[], struct pie_rule *pr, enum rtl931x_template_field_id t[])
{
	for (int i = 0; i < N_FIXED_FIELDS_RTL931X; i++) {
		u16 data, data_m;

		otto_pie_931x_data_fill(t[i], pr, &data, &data_m);
		otto_pie_931x_set_u16(r, 480 + 16 * i, data);
		otto_pie_931x_set_u16(r, 240 + 16 * i, data_m);
	}
}

static void otto_pie_931x_write_fixed_fields(u32 r[],  struct pie_rule *pr)
{
	r[7] |= pr->mgnt_vlan ? BIT(31) : 0;
	if (pr->phase == PHASE_IACL)
		r[7] |= pr->dmac_hit_sw ? BIT(30) : 0;
	else
		r[7] |= pr->content_too_deep ? BIT(30) : 0;
	r[7] |= pr->not_first_frag ? BIT(29) : 0;
	r[7] |= ((u32)(pr->frame_type_l4 & 0x7)) << 26;
	r[7] |= ((u32)(pr->frame_type & 0x3)) << 24;
	r[7] |= pr->otag_fmt ? BIT(23) : 0;
	r[7] |= pr->itag_fmt ? BIT(22) : 0;
	r[7] |= pr->otag_exist ? BIT(21) : 0;
	r[7] |= pr->itag_exist ? BIT(20) : 0;
	r[7] |= ((u32)(pr->frame_type_l2 & 0x3)) << 18;
	r[7] |= pr->igr_normal_port ? BIT(17) : 0;
	r[7] |= ((u32)(pr->tid & 0x1)) << 16;

	r[14] |= pr->mgnt_vlan_m ? BIT(15) : 0;
	if (pr->phase == PHASE_IACL)
		r[14] |= pr->dmac_hit_sw_m ? BIT(14) : 0;
	else
		r[14] |= pr->content_too_deep_m ? BIT(14) : 0;
	r[14] |= pr->not_first_frag_m ? BIT(13) : 0;
	r[14] |= ((u32)(pr->frame_type_l4_m & 0x7)) << 10;
	r[14] |= ((u32)(pr->frame_type_m & 0x3)) << 8;
	r[14] |= pr->otag_fmt_m ? BIT(7) : 0;
	r[14] |= pr->itag_fmt_m ? BIT(6) : 0;
	r[14] |= pr->otag_exist_m ? BIT(5) : 0;
	r[14] |= pr->itag_exist_m ? BIT(4) : 0;
	r[14] |= ((u32)(pr->frame_type_l2_m & 0x3)) << 2;
	r[14] |= pr->igr_normal_port_m ? BIT(1) : 0;
	r[14] |= (u32)(pr->tid_m & 0x1);

	r[15] |= pr->valid ? BIT(31) : 0;
	r[15] |= pr->cond_not ? BIT(30) : 0;
	r[15] |= pr->cond_and1 ? BIT(29) : 0;
	r[15] |= pr->cond_and2 ? BIT(28) : 0;
}

static void otto_pie_931x_write_action(u32 r[],  struct pie_rule *pr)
{
	/* Either drop or forward */
	if (pr->drop) {
		r[15] |= BIT(11) | BIT(12) | BIT(13); /* Do Green, Yellow and Red drops */
		/* Actually DROP, not PERMIT in Green / Yellow / Red */
		r[16] |= BIT(27) | BIT(28) | BIT(29);
	} else {
		r[15] |= pr->fwd_sel ? BIT(14) : 0;
		r[16] |= pr->fwd_act << 24;
		r[16] |= BIT(21); /* We overwrite any drop */
	}
	if (pr->phase == PHASE_VACL)
		r[16] |= pr->fwd_sa_lrn ? BIT(22) : 0;
	r[15] |= pr->bypass_sel ? BIT(10) : 0;
	r[15] |= pr->nopri_sel ? BIT(21) : 0;
	r[15] |= pr->tagst_sel ? BIT(20) : 0;
	r[15] |= pr->ovid_sel ? BIT(18) : 0;
	r[15] |= pr->ivid_sel ? BIT(16) : 0;
	r[15] |= pr->meter_sel ? BIT(27) : 0;
	r[15] |= pr->mir_sel ? BIT(15) : 0;
	r[15] |= pr->log_sel ? BIT(26) : 0;

	r[16] |= ((u32)(pr->fwd_data & 0xfff)) << 9;
	r[15] |= (u32)(pr->meter_data) >> 2;
	r[16] |= (((u32)(pr->meter_data) >> 7) & 0x3) << 29;

	r[16] |= ((u32)(pr->ivid_act & 0x3)) << 21;
	r[15] |= ((u32)(pr->ivid_data & 0xfff)) << 9;
	r[16] |= ((u32)(pr->ovid_act & 0x3)) << 30;
	r[16] |= ((u32)(pr->ovid_data & 0xfff)) << 16;
	r[16] |= ((u32)(pr->mir_data & 0x3)) << 6;
	r[17] |= ((u32)(pr->tagst_data & 0xf)) << 28;
	r[17] |= ((u32)(pr->nopri_data & 0x7)) << 25;
	r[17] |= pr->bypass_ibc_sc ? BIT(16) : 0;
}

static void otto_pie_931x_rule_dump_raw(u32 r[])
{
	pr_debug("Raw IACL table entry:\n");
	pr_debug("r 0 - 7: %08x %08x %08x %08x %08x %08x %08x %08x\n",
		 r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
	pr_debug("r 8 - 15: %08x %08x %08x %08x %08x %08x %08x %08x\n",
		 r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
	pr_debug("r 16 - 21: %08x %08x %08x %08x %08x %08x\n",
		 r[16], r[17], r[18], r[19], r[20], r[21]);
	pr_debug("Fixed  : %04x\n", r[7] >> 16);
	pr_debug("Fixed M: %04x\n", r[14] & 0xffff);
	pr_debug("Valid / not / and1 / and2 : %1x\n", r[15] >> 28);
}

static int otto_pie_931x_rule_write(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr)
{
	int tbl = otto_table_acquire(RTL9310_TBL_IACL);
	u32 r[RTL931X_PIE_ENTRY_WORDS];
	int block = idx / PIE_BLOCK_SIZE;
	u32 t_select;

	regmap_read(priv->map, RTL931X_PIE_BLK_TMPLTE_CTRL(block), &t_select);

	pr_debug("%s: %d, t_select: %08x\n", __func__, idx, t_select);

	for (int i = 0; i < RTL931X_PIE_ENTRY_WORDS; i++)
		r[i] = 0;

	if (!pr->valid) {
		__otto_table_write(tbl, idx, &r);
		otto_table_release(tbl);
		return 0;
	}
	otto_pie_931x_write_fixed_fields(r, pr);

	pr_debug("%s: template %d\n", __func__, (t_select >> (pr->tid * 4)) & 0xf);
	otto_pie_931x_write_templated(r, pr, rtl931x_fixed_templates[(t_select >> (pr->tid * 4)) & 0xf]);

	otto_pie_931x_write_action(r, pr);

	otto_pie_931x_rule_dump_raw(r);

	__otto_table_write(tbl, idx, &r);
	otto_table_release(tbl);

	return 0;
}

static bool otto_pie_931x_templ_has(int t, enum rtl931x_template_field_id field_type)
{
	for (int i = 0; i < N_FIXED_FIELDS_RTL931X; i++) {
		enum rtl931x_template_field_id ft = rtl931x_fixed_templates[t][i];

		if (field_type == ft)
			return true;
	}

	return false;
}

/* Verify that the rule pr is compatible with a given template t in block
 * Note that this function is SoC specific since the values of e.g. RTL931X_TEMPLATE_FIELD_SIP0
 * depend on the SoC
 */
static int otto_pie_931x_verify_template(struct otto_dsa_priv *priv,
					 struct pie_rule *pr, int t, int block)
{
	if (!pr->is_ipv6 && pr->sip_m && !otto_pie_931x_templ_has(t, RTL931X_TEMPLATE_FIELD_SIP0))
		return -1;

	if (!pr->is_ipv6 && pr->dip_m && !otto_pie_931x_templ_has(t, RTL931X_TEMPLATE_FIELD_DIP0))
		return -1;

	if (pr->is_ipv6) {
		if ((pr->sip6_m.s6_addr32[0] ||
		     pr->sip6_m.s6_addr32[1] ||
		     pr->sip6_m.s6_addr32[2] ||
		     pr->sip6_m.s6_addr32[3]) &&
		    !otto_pie_931x_templ_has(t, RTL931X_TEMPLATE_FIELD_SIP2))
			return -1;
		if ((pr->dip6_m.s6_addr32[0] ||
		     pr->dip6_m.s6_addr32[1] ||
		     pr->dip6_m.s6_addr32[2] ||
		     pr->dip6_m.s6_addr32[3]) &&
		    !otto_pie_931x_templ_has(t, RTL931X_TEMPLATE_FIELD_DIP2))
			return -1;
	}

	if (ether_addr_to_u64(pr->smac_m) && !otto_pie_931x_templ_has(t, RTL931X_TEMPLATE_FIELD_SMAC0))
		return -1;

	if (ether_addr_to_u64(pr->dmac_m) && !otto_pie_931x_templ_has(t, RTL931X_TEMPLATE_FIELD_DMAC0))
		return -1;

	if (pr->itag_m && !otto_pie_931x_templ_has(t, RTL931X_TEMPLATE_FIELD_VLAN))
		return -1;

	if (pr->sport_m && !otto_pie_931x_templ_has(t, RTL931X_TEMPLATE_FIELD_L4_SPORT))
		return -1;

	if (pr->dport_m && !otto_pie_931x_templ_has(t, RTL931X_TEMPLATE_FIELD_L4_DPORT))
		return -1;

	if (pr->icmp_igmp_m && !otto_pie_931x_templ_has(t, RTL931X_TEMPLATE_FIELD_L4_SPORT))
		return -1;

	/* TODO: Check more */

	return otto_pie_find_free_slot(priv, block);
}

static int otto_pie_931x_rule_add(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	u32 t_select;
	int idx, block, j;
	int min_block = 0;
	int max_block = priv->pie->n_blocks / 2;

	/* RTL931x does not yet encode the ingress port in PIE rules. */
	if (pr->icmp_igmp_m && pr->spn_m)
		return -EOPNOTSUPP;

	if (pr->is_egress) {
		min_block = max_block;
		max_block = priv->pie->n_blocks;
	}
	pr_debug("In %s\n", __func__);

	mutex_lock(&priv->pie_mutex);

	for (block = min_block; block < max_block; block++) {
		for (j = 0; j < 2; j++) {
			int t;

			regmap_read(priv->map, RTL931X_PIE_BLK_TMPLTE_CTRL(block), &t_select);
			t = (t_select >> (j * 4)) & 0xf;

			pr_debug("Testing block %d, template %d, template id %d\n", block, j, t);
			pr_debug("%s: %08x\n",
				 __func__, t_select);
			idx = otto_pie_931x_verify_template(priv, pr, t, block);
			if (idx >= 0)
				break;
		}
		if (j < 2)
			break;
	}

	if (block >= max_block) {
		mutex_unlock(&priv->pie_mutex);
		return -EOPNOTSUPP;
	}

	pr_debug("Using block: %d, index %d, template-id %d\n", block, idx, j);
	set_bit(idx, priv->pie_use_bm);

	pr->valid = true;
	pr->tid = j;  /* Mapped to template number */
	pr->tid_m = 0x1;
	pr->id = idx;

	otto_pie_931x_lookup_enable(priv, idx);
	otto_pie_931x_rule_write(priv, idx, pr);

	mutex_unlock(&priv->pie_mutex);

	return 0;
}

/* Delete a range of Packet Inspection Engine rules */
static int otto_pie_931x_rule_del(struct otto_dsa_priv *priv, int index_from, int index_to)
{
	u32 v = (index_from << 1) | (index_to << 13) | BIT(0);
	int err;

	pr_debug("%s: from %d to %d\n", __func__, index_from, index_to);
	lockdep_assert_held(&priv->pie_mutex);

	/* Write from-to and execute bit into control register */
	err = regmap_write(priv->map, RTL931X_PIE_CLR_CTRL, v);
	if (err)
		goto out;

	err = regmap_read_poll_timeout(priv->map, RTL931X_PIE_CLR_CTRL, v,
				       !(v & BIT(0)), 10, 100000);

out:
	if (err) {
		/* The command may still be pending: do not reuse any affected ID. */
		bitmap_set(priv->pie_use_bm, index_from, index_to - index_from + 1);
		dev_err(priv->dev, "PIE rule deletion failed: %d\n", err);
	}

	return err;
}

static void otto_pie_931x_rule_rm(struct otto_dsa_priv *priv, struct pie_rule *pr)
{
	int idx = pr->id;

	guard(mutex)(&priv->pie_mutex);

	if (!otto_pie_931x_rule_del(priv, idx, idx))
		clear_bit(idx, priv->pie_use_bm);
}

static int otto_pie_931x_init(struct otto_dsa_priv *priv)
{
	u32 template_selectors;
	int err;

	mutex_init(&priv->pie_mutex);

	guard(mutex)(&priv->pie_mutex);

	pr_debug("%s\n", __func__);
	/* Enable ACL lookup on all ports, including CPU_PORT */
	for (int i = 0; i <= priv->r->cpu_port; i++)
		regmap_write(priv->map, RTL931X_ACL_PORT_LOOKUP_CTRL(i), 1);

	/* Include IPG in metering */
	regmap_write_bits(priv->map, RTL931X_METER_GLB_CTRL, 1, 1);

	/* Delete all present rules, block size is 128 on all SoC families */
	err = otto_pie_931x_rule_del(priv, 0, priv->pie->n_blocks * PIE_BLOCK_SIZE - 1);
	if (err)
		return err;

	/* Assign first half blocks 0-7 to VACL phase, second half to IACL */
	/* 3 bits are used for each block, values for PIE blocks are */
	/* 6: Disabled, 0: VACL, 1: IACL, 2: EACL */
	/* And for OpenFlow Flow blocks: 3: Ingress Flow table 0, */
	/* 4: Ingress Flow Table 3, 5: Egress flow table 0 */
	for (int i = 0; i < priv->pie->n_blocks; i++) {
		int pos = (i % 10) * 3;
		u32 r = RTL931X_PIE_BLK_PHASE_CTRL + 4 * (i / 10);

		if (i < priv->pie->n_blocks / 2)
			regmap_write_bits(priv->map, r, 0x7 << pos, 0);
		else
			regmap_write_bits(priv->map, r, 0x7 << pos, 1 << pos);
	}

	/* Enable predefined templates 0, 1 for first quarter of all blocks */
	template_selectors = 0 | (1 << 4);
	for (int i = 0; i < priv->pie->n_blocks / 4; i++)
		regmap_write(priv->map, RTL931X_PIE_BLK_TMPLTE_CTRL(i), template_selectors);

	/* Enable predefined templates 2, 3 for second quarter of all blocks */
	template_selectors = 2 | (3 << 4);
	for (int i = priv->pie->n_blocks / 4; i < priv->pie->n_blocks / 2; i++)
		regmap_write(priv->map, RTL931X_PIE_BLK_TMPLTE_CTRL(i), template_selectors);

	/* Enable predefined templates 0, 1 for third quater of all blocks */
	template_selectors = 0 | (1 << 4);
	for (int i = priv->pie->n_blocks / 2; i < priv->pie->n_blocks * 3 / 4; i++)
		regmap_write(priv->map, RTL931X_PIE_BLK_TMPLTE_CTRL(i), template_selectors);

	/* Enable predefined templates 2, 3 for fourth quater of all blocks */
	template_selectors = 2 | (3 << 4);
	for (int i = priv->pie->n_blocks * 3 / 4; i < priv->pie->n_blocks; i++)
		regmap_write(priv->map, RTL931X_PIE_BLK_TMPLTE_CTRL(i), template_selectors);

	return 0;
}

const struct otto_pie_cfg otto_pie_931x_cfg = {
	.n_blocks = 16,

	.init = otto_pie_931x_init,
	.rule_add = otto_pie_931x_rule_add,
	.rule_rm = otto_pie_931x_rule_rm,
};
