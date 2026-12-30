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
#include <linux/unaligned.h>
#include <net/ipv6.h>

#include "otto_pie.h"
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

#define RTL930X_PIE_BLK_GROUP_CTRL(block)	(0xA5E4 + ((block) << 2))

#define RTL930X_PARSER_FIELD_SELECTOR(i)	(0xd6f4 + ((i) << 2))
#define RTL930X_PARSER_FIELD_SELECTOR_MASK	GENMASK(9, 0)

/* User templates of the blocks that flow offload reserves */
#define RTL930X_PIE_FLOW_TEMPLATE		6
#define RTL930X_PIE_FLOW6_HEAD_TEMPLATE		7
#define RTL930X_PIE_FLOW6_TAIL_TEMPLATE		8
#define RTL930X_PIE_FLOW_BLOCKS			GENMASK(15, 3)

#define N_FIXED_FIELDS 12
#define N_FIXED_FIELDS_RTL931X 14
#define PIE_ENTRY_WORDS 22		/* of the widest row, on RTL931x */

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

int otto_pie_rule_rows(const struct pie_rule *pr)
{
	return pr->n_rows == 2 ? 2 : 1;
}

/* Delete a range of Packet Inspection Engine rules */
static int otto_pie_rule_del(struct otto_dsa_priv *priv, int index_from, int index_to)
{
	const struct otto_pie_cfg *cfg = priv->pie;
	u32 blocks = 0, v;
	int err;

	pr_debug("%s: from %d to %d\n", __func__, index_from, index_to);
	lockdep_assert_held(&priv->pie_mutex);

	if (cfg->clr_lookup_off) {
		/* Remember currently active blocks */
		err = regmap_read(priv->map, cfg->blk_lookup_ctrl, &blocks);
		if (err)
			goto out;

		/* Leave other blocks under the control of the atomic notifier. */
		blocks &= GENMASK(index_to / PIE_BLOCK_SIZE, index_from / PIE_BLOCK_SIZE);
		err = regmap_clear_bits(priv->map, cfg->blk_lookup_ctrl, blocks);
		if (err)
			goto out;
	}

	/* Write from-to and execute bit into control register */
	v = (index_from << 1) | (index_to << cfg->clr_to_shift) | BIT(0);
	err = regmap_write(priv->map, cfg->clr_ctrl, v);
	if (err)
		goto out;

	err = regmap_read_poll_timeout(priv->map, cfg->clr_ctrl, v, !(v & BIT(0)), 10, 100000);
	if (err)
		goto out;

	/* Re-enable the blocks that were on */
	if (cfg->clr_lookup_off)
		err = regmap_set_bits(priv->map, cfg->blk_lookup_ctrl, blocks);

out:
	if (err) {
		/* The command may still be pending: do not reuse any affected ID. */
		bitmap_set(priv->pie_use_bm, index_from, index_to - index_from + 1);
		dev_err(priv->dev, "PIE rule deletion failed: %d\n", err);
	}

	return err;
}

bool otto_pie_rule_needs_pair(const struct pie_rule *pr)
{
	return pr->is_ipv6 && !ipv6_addr_any(&pr->sip6_m) && !ipv6_addr_any(&pr->dip6_m);
}

/* No template holds both IPv6 addresses. Split a rule that matches them over the
 * two rows of a pair, which every family can join with AND1: an even head row and
 * the following odd row of the same block. The head keeps the source address, all
 * other matches, the actions and the counter. The companion takes the destination
 * address, the protocol, ports and ICMP type, and has no action. @pr stays as it is, for
 * the statistics and debugfs.
 * A pair without two IPv6 addresses is a rule whose templates have no room for SPM. Its
 * companion matches only that.
 */
static void otto_pie_rule_split(const struct pie_rule *pr, struct pie_rule *head,
				struct pie_rule *tail)
{
	*head = *pr;
	head->cond_and1 = true;
	head->cond_and2 = false;

	if (!otto_pie_rule_needs_pair(pr)) {
		head->spm = 0;
		head->spm_m = 0;
		*tail = (struct pie_rule){ .phase = pr->phase, .spm = pr->spm, .spm_m = pr->spm_m };
		return;
	}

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
	head->icmp_igmp = 0;
	head->icmp_igmp_m = 0;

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
		.icmp_igmp = pr->icmp_igmp,
		.icmp_igmp_m = pr->icmp_igmp_m,
	};
}

/* The fields of a template, 16 bits each. The chips number them differently, which only
 * matters for the registers of a user template.
 */
enum otto_pie_field {
	PIE_FIELD_SPM0,		/* Source port mask, ports 0-15 */
	PIE_FIELD_SPM1,
	PIE_FIELD_SPM2,
	PIE_FIELD_SPM3,
	PIE_FIELD_DMAC0,	/* Bits 0-15 */
	PIE_FIELD_DMAC1,
	PIE_FIELD_DMAC2,
	PIE_FIELD_SMAC0,
	PIE_FIELD_SMAC1,
	PIE_FIELD_SMAC2,
	PIE_FIELD_ETHERTYPE,
	PIE_FIELD_OTAG,
	PIE_FIELD_ITAG,
	PIE_FIELD_SIP0,		/* IPv4, IPv6 or ARP sender, bits 0-15 */
	PIE_FIELD_SIP1,
	PIE_FIELD_SIP2,		/* IPv6 only from here */
	PIE_FIELD_SIP3,
	PIE_FIELD_SIP4,
	PIE_FIELD_SIP5,
	PIE_FIELD_SIP6,
	PIE_FIELD_SIP7,
	PIE_FIELD_DIP0,		/* The same, for ARP the target */
	PIE_FIELD_DIP1,
	PIE_FIELD_DIP2,
	PIE_FIELD_DIP3,
	PIE_FIELD_DIP4,
	PIE_FIELD_DIP5,
	PIE_FIELD_DIP6,
	PIE_FIELD_DIP7,
	PIE_FIELD_IP_TOS_PROTO,
	PIE_FIELD_L4_SPORT,
	PIE_FIELD_L4_DPORT,
	PIE_FIELD_ICMP_IGMP,
	PIE_FIELD_TCP_INFO,
	PIE_FIELD_DSAP_SSAP,
	PIE_FIELD_RANGE_CHK,
	PIE_FIELD_META_DATA,
	PIE_FIELD_SLP,		/* Source logical port */
	PIE_FIELD_FWD_VID,	/* VLAN the frame is forwarded in */
	PIE_FIELD_L34_HEADER,	/* TTL, fragments and IPv6 extension headers */
	PIE_FIELD_SELECTOR0,	/* 16 bits from where a parser field selector points */
	PIE_FIELD_SELECTOR1,
	PIE_FIELD_SELECTOR_VALID,	/* The selectors that found theirs */
};

/* Whether template t has every field that the rule matches */
static bool otto_pie_verify_template(const struct otto_pie_cfg *cfg, const struct pie_rule *pr,
				     unsigned int t)
{
	u64 need = 0;

	if (pr->is_ipv6) {
		if (!ipv6_addr_any(&pr->sip6_m))
			need |= BIT_ULL(PIE_FIELD_SIP2);
		if (!ipv6_addr_any(&pr->dip6_m))
			need |= BIT_ULL(PIE_FIELD_DIP2);
	} else {
		if (pr->sip_m)
			need |= BIT_ULL(PIE_FIELD_SIP0);
		if (pr->dip_m)
			need |= BIT_ULL(PIE_FIELD_DIP0);
	}
	if (!is_zero_ether_addr(pr->smac_m))
		need |= BIT_ULL(PIE_FIELD_SMAC0);
	if (!is_zero_ether_addr(pr->dmac_m))
		need |= BIT_ULL(PIE_FIELD_DMAC0);
	if (pr->ethertype_m)
		need |= BIT_ULL(PIE_FIELD_ETHERTYPE);
	if (pr->otag_m)
		need |= BIT_ULL(PIE_FIELD_OTAG);
	if (pr->itag_m)
		need |= BIT_ULL(PIE_FIELD_ITAG);
	if (pr->tos_proto_m)
		need |= BIT_ULL(PIE_FIELD_IP_TOS_PROTO);
	if (pr->tcp_info_m)
		need |= BIT_ULL(PIE_FIELD_TCP_INFO);
	if (pr->sport_m)
		need |= BIT_ULL(PIE_FIELD_L4_SPORT);
	if (pr->dport_m)
		need |= BIT_ULL(PIE_FIELD_L4_DPORT);
	if (pr->icmp_igmp_m)
		need |= BIT_ULL(cfg->icmp_in_sport ? PIE_FIELD_L4_SPORT : PIE_FIELD_ICMP_IGMP);
	if (pr->dsap_ssap_m)
		need |= BIT_ULL(PIE_FIELD_DSAP_SSAP);
	if (pr->field_range_check_m)
		need |= BIT_ULL(PIE_FIELD_RANGE_CHK);
	for (int i = 0; i < 4; i++)
		if ((pr->spm_m >> (16 * i)) & 0xffff)
			need |= BIT_ULL(PIE_FIELD_SPM0 + i);

	for (int i = 0; i < cfg->n_fields; i++)
		need &= ~BIT_ULL(cfg->templates[t * cfg->n_fields + i]);

	return !need;
}

/* The number of the first of the templates of a block that covers a row */
static int otto_pie_rule_template(struct otto_dsa_priv *priv, const struct pie_rule *pr, int block)
{
	if (priv->pie_failed_blocks & BIT(block))
		return -EBUSY;

	for (int i = 0; i < priv->pie->block_n_templates; i++)
		if (otto_pie_verify_template(priv->pie, pr, priv->pie_templates[block][i]))
			return i;

	return -EOPNOTSUPP;
}

/* The fields of the template that a row uses */
static const u8 *otto_pie_row_fields(struct otto_dsa_priv *priv, int idx, int tid)
{
	return priv->pie->templates +
	       priv->pie_templates[idx / PIE_BLOCK_SIZE][tid] * priv->pie->n_fields;
}

/* The 16 bits that a rule has for a field of a template, and their mask */
static void otto_pie_field_get(const struct otto_pie_cfg *cfg, const struct pie_rule *pr,
			       enum otto_pie_field field, u16 *data, u16 *mask)
{
	int i;

	*data = 0;
	*mask = 0;

	switch (field) {
	case PIE_FIELD_SPM0 ... PIE_FIELD_SPM3:
		i = field - PIE_FIELD_SPM0;
		*data = pr->spm >> (16 * i);
		*mask = pr->spm_m >> (16 * i);
		break;
	case PIE_FIELD_DMAC0 ... PIE_FIELD_DMAC2:
		i = 2 * (PIE_FIELD_DMAC2 - field);
		*data = get_unaligned_be16(pr->dmac + i);
		*mask = get_unaligned_be16(pr->dmac_m + i);
		break;
	case PIE_FIELD_SMAC0 ... PIE_FIELD_SMAC2:
		i = 2 * (PIE_FIELD_SMAC2 - field);
		*data = get_unaligned_be16(pr->smac + i);
		*mask = get_unaligned_be16(pr->smac_m + i);
		break;
	case PIE_FIELD_ETHERTYPE:
		*data = pr->ethertype;
		*mask = pr->ethertype_m;
		break;
	case PIE_FIELD_OTAG:
		*data = pr->otag;
		*mask = pr->otag_m;
		break;
	case PIE_FIELD_ITAG:
	case PIE_FIELD_FWD_VID:
		*data = pr->itag;
		*mask = pr->itag_m;
		break;
	case PIE_FIELD_SIP0 ... PIE_FIELD_SIP7:
		i = field - PIE_FIELD_SIP0;
		if (pr->is_ipv6 || i > 1) {
			*data = ntohs(pr->sip6.s6_addr16[7 - i]);
			*mask = ntohs(pr->sip6_m.s6_addr16[7 - i]);
		} else {
			*data = pr->sip >> (16 * i);
			*mask = pr->sip_m >> (16 * i);
		}
		break;
	case PIE_FIELD_DIP0 ... PIE_FIELD_DIP7:
		i = field - PIE_FIELD_DIP0;
		if (pr->is_ipv6 || i > 1) {
			*data = ntohs(pr->dip6.s6_addr16[7 - i]);
			*mask = ntohs(pr->dip6_m.s6_addr16[7 - i]);
		} else {
			*data = pr->dip >> (16 * i);
			*mask = pr->dip_m >> (16 * i);
		}
		break;
	case PIE_FIELD_IP_TOS_PROTO:
		*data = pr->tos_proto;
		*mask = pr->tos_proto_m;
		break;
	case PIE_FIELD_L4_SPORT:
		if (cfg->icmp_in_sport && pr->icmp_igmp_m) {
			*data = pr->icmp_igmp;
			*mask = pr->icmp_igmp_m;
		} else {
			*data = pr->sport;
			*mask = pr->sport_m;
		}
		break;
	case PIE_FIELD_L4_DPORT:
		*data = pr->dport;
		*mask = pr->dport_m;
		break;
	case PIE_FIELD_ICMP_IGMP:
		*data = cfg->icmp_swab ? swab16(pr->icmp_igmp) : pr->icmp_igmp;
		*mask = cfg->icmp_swab ? swab16(pr->icmp_igmp_m) : pr->icmp_igmp_m;
		break;
	case PIE_FIELD_TCP_INFO:
		*data = pr->tcp_info;
		*mask = pr->tcp_info_m;
		break;
	case PIE_FIELD_DSAP_SSAP:
		*data = pr->dsap_ssap;
		*mask = pr->dsap_ssap_m;
		break;
	case PIE_FIELD_RANGE_CHK:
		*data = pr->field_range_check;
		*mask = pr->field_range_check_m;
		break;
	case PIE_FIELD_L34_HEADER:
		*data = pr->l34_header;
		*mask = pr->l34_header_m;
		break;
	case PIE_FIELD_SELECTOR0:
		*data = pr->field_selector0;
		*mask = pr->field_selector0_m;
		break;
	case PIE_FIELD_SELECTOR1:
		*data = pr->field_selector1;
		*mask = pr->field_selector1_m;
		break;
	case PIE_FIELD_SELECTOR_VALID:
		*data = pr->field_selector_valid;
		*mask = pr->field_selector_valid_m;
		break;
	case PIE_FIELD_META_DATA:
	case PIE_FIELD_SLP:
		break;	/* no rule matches these */
	}
}

/* A row is one long number, and r[] starts with its highest word */
static void otto_pie_row_put(const struct otto_pie_cfg *cfg, u32 r[], int bit, u16 val)
{
	int w = cfg->entry_words - 1 - bit / 32;

	r[w] |= (u32)val << (bit % 32);
	if (bit % 32 > 16)
		r[w - 1] |= val >> (32 - bit % 32);
}

static void otto_pie_write_templated(const struct otto_pie_cfg *cfg, u32 r[],
				     const struct pie_rule *pr, const u8 *fields)
{
	for (int i = 0; i < cfg->n_fields; i++) {
		u16 data, mask;

		otto_pie_field_get(cfg, pr, fields[i], &data, &mask);
		otto_pie_row_put(cfg, r, cfg->data_bit + 16 * i, data);
		otto_pie_row_put(cfg, r, cfg->mask_bit + 16 * i, mask);
	}
}

/* The reverse of otto_pie_field_get(), for the fields that the templates of RTL83xx have. A row
 * does not tell IPv4 from IPv6 here, so the lowest 32 bits of an address go into both.
 */
static void otto_pie_field_set(const struct otto_pie_cfg *cfg, struct pie_rule *pr,
			       enum otto_pie_field field, u16 data, u16 mask)
{
	int i;

	switch (field) {
	case PIE_FIELD_SPM0 ... PIE_FIELD_SPM3:
		i = field - PIE_FIELD_SPM0;
		pr->spm |= (u64)data << (16 * i);
		pr->spm_m |= (u64)mask << (16 * i);
		break;
	case PIE_FIELD_DMAC0 ... PIE_FIELD_DMAC2:
		i = 2 * (PIE_FIELD_DMAC2 - field);
		put_unaligned_be16(data, pr->dmac + i);
		put_unaligned_be16(mask, pr->dmac_m + i);
		break;
	case PIE_FIELD_SMAC0 ... PIE_FIELD_SMAC2:
		i = 2 * (PIE_FIELD_SMAC2 - field);
		put_unaligned_be16(data, pr->smac + i);
		put_unaligned_be16(mask, pr->smac_m + i);
		break;
	case PIE_FIELD_ETHERTYPE:
		pr->ethertype = data;
		pr->ethertype_m = mask;
		break;
	case PIE_FIELD_OTAG:
		pr->otag = data;
		pr->otag_m = mask;
		break;
	case PIE_FIELD_ITAG:
		pr->itag = data;
		pr->itag_m = mask;
		break;
	case PIE_FIELD_SIP0 ... PIE_FIELD_SIP7:
		i = field - PIE_FIELD_SIP0;
		if (i < 2) {
			pr->sip = (pr->sip & ~(0xffffU << (16 * i))) | (u32)data << (16 * i);
			pr->sip_m = (pr->sip_m & ~(0xffffU << (16 * i))) | (u32)mask << (16 * i);
		}
		pr->sip6.s6_addr16[7 - i] = htons(data);
		pr->sip6_m.s6_addr16[7 - i] = htons(mask);
		break;
	case PIE_FIELD_DIP0 ... PIE_FIELD_DIP7:
		i = field - PIE_FIELD_DIP0;
		if (i < 2) {
			pr->dip = (pr->dip & ~(0xffffU << (16 * i))) | (u32)data << (16 * i);
			pr->dip_m = (pr->dip_m & ~(0xffffU << (16 * i))) | (u32)mask << (16 * i);
		}
		pr->dip6.s6_addr16[7 - i] = htons(data);
		pr->dip6_m.s6_addr16[7 - i] = htons(mask);
		break;
	case PIE_FIELD_IP_TOS_PROTO:
		pr->tos_proto = data;
		pr->tos_proto_m = mask;
		break;
	case PIE_FIELD_L4_SPORT:
		pr->sport = data;
		pr->sport_m = mask;
		break;
	case PIE_FIELD_L4_DPORT:
		pr->dport = data;
		pr->dport_m = mask;
		break;
	case PIE_FIELD_ICMP_IGMP:
		pr->icmp_igmp = cfg->icmp_swab ? swab16(data) : data;
		pr->icmp_igmp_m = cfg->icmp_swab ? swab16(mask) : mask;
		break;
	case PIE_FIELD_RANGE_CHK:
		pr->field_range_check = data;
		pr->field_range_check_m = mask;
		break;
	default:
		break;	/* only RTL83xx reads rows, and its templates have no other fields */
	}
}

static u16 otto_pie_row_get(const struct otto_pie_cfg *cfg, const u32 r[], int bit)
{
	int w = cfg->entry_words - 1 - bit / 32;
	u32 val = r[w] >> (bit % 32);

	if (bit % 32 > 16)
		val |= r[w - 1] << (32 - bit % 32);

	return val;
}

static void otto_pie_read_templated(const struct otto_pie_cfg *cfg, const u32 r[],
				    struct pie_rule *pr, const u8 *fields)
{
	for (int i = 0; i < cfg->n_fields; i++)
		otto_pie_field_set(cfg, pr, fields[i],
				   otto_pie_row_get(cfg, r, cfg->data_bit + 16 * i),
				   otto_pie_row_get(cfg, r, cfg->mask_bit + 16 * i));
}

/* Write a rule to a row, or empty it for one that is not valid. After an error either can be
 * in the table.
 */
static int otto_pie_row_write(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr)
{
	const struct otto_pie_cfg *cfg = priv->pie;
	u32 r[PIE_ENTRY_WORDS] = {};
	int tbl, err;

	lockdep_assert_held(&priv->pie_mutex);

	if (pr && pr->valid) {
		cfg->write_fixed_fields(r, pr);
		otto_pie_write_templated(cfg, r, pr, otto_pie_row_fields(priv, idx, pr->tid));
		err = cfg->write_action(r, pr);
		if (err)
			return err;
	}

	tbl = otto_table_acquire(cfg->table);
	if (tbl < 0)
		return tbl;

	err = __otto_table_write_bytes(tbl, idx, r, cfg->entry_words * sizeof(*r));
	otto_table_release(tbl);

	return err;
}

static int otto_pie_row_read(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr)
{
	const struct otto_pie_cfg *cfg = priv->pie;
	u32 r[PIE_ENTRY_WORDS];
	int tbl, err;

	memset(pr, 0, sizeof(*pr));

	tbl = otto_table_acquire(cfg->table);
	if (tbl < 0)
		return tbl;

	err = __otto_table_read_bytes(tbl, idx, r, 0, cfg->entry_words * sizeof(*r));
	otto_table_release(tbl);
	if (err)
		return err;

	cfg->read_fixed_fields(r, pr);
	if (!pr->valid)
		return 0;
	if (pr->tid >= cfg->block_n_templates)
		return -EIO;

	otto_pie_read_templated(cfg, r, pr, otto_pie_row_fields(priv, idx, pr->tid));
	/* Some templates hold IPv4 and IPv6 rules alike */
	pr->is_ipv6 = pr->frame_type == 3 && pr->frame_type_m == 0x3;

	return cfg->read_action(r, pr);
}

/* TC forgets a rule that could not be cleared, so nobody withdraws it later.
 * Keep the whole block disabled until reprobe: a delayed write must not become
 * active when another rule enables lookup.
 */
static void otto_pie_block_disable(struct otto_dsa_priv *priv, int block)
{
	u32 reg = priv->pie->blk_lookup_ctrl;
	u32 lookup;
	int err;

	lockdep_assert_held(&priv->pie_mutex);

	priv->pie_failed_blocks |= BIT(block);
	bitmap_set(priv->pie_use_bm, block * PIE_BLOCK_SIZE, PIE_BLOCK_SIZE);
	err = regmap_write_bits(priv->map, reg, BIT(block), 0);
	if (!err)
		err = regmap_read(priv->map, reg, &lookup);
	if (err || (lookup & BIT(block)))
		dev_crit(priv->dev, "PIE block %d could not be disabled after failed rollback; reset required\n",
			 block);
	else
		dev_err(priv->dev, "PIE block %d disabled after failed rollback; its TC rules are inactive until reprobe\n",
			block);
}

/* Free the rows of a rule by writing empty ones. Unlike the clear command, for which
 * RTL838x turns off the lookup of the block, this leaves the other rules in use. The head
 * of a pair goes last: joined with an empty row it matches nothing. A failed write may or
 * may not have reached the table and is repeated once. A row that still cannot be cleared
 * stays marked as used, and its block goes out of service.
 */
int otto_pie_rule_clear(struct otto_dsa_priv *priv, int idx, int rows)
{
	int ret = 0;

	guard(mutex)(&priv->pie_mutex);

	for (int i = idx + rows - 1; i >= idx; i--) {
		int err = otto_pie_row_write(priv, i, NULL);

		if (err)
			err = otto_pie_row_write(priv, i, NULL);
		if (!err) {
			clear_bit(i, priv->pie_use_bm);
			continue;
		}

		dev_err(priv->dev, "PIE rule %d not cleared: %d\n", i, err);
		otto_pie_block_disable(priv, i / PIE_BLOCK_SIZE);
		ret = err;
	}

	return ret;
}

/* Whether the block of row idx has the templates for a rule, a pair starts at an even row */
bool otto_pie_rule_fits(struct otto_dsa_priv *priv, const struct pie_rule *pr, int idx)
{
	int block = idx / PIE_BLOCK_SIZE;
	struct pie_rule head, tail;

	if (otto_pie_rule_rows(pr) == 1)
		return priv->pie->rule_template(priv, pr, block) >= 0;

	if (idx % 2)
		return false;

	otto_pie_rule_split(pr, &head, &tail);

	return priv->pie->rule_template(priv, &head, block) >= 0 &&
	       priv->pie->rule_template(priv, &tail, block) >= 0;
}

/* After an error the caller empties the row */
static int otto_pie_row_install(struct otto_dsa_priv *priv, struct pie_rule *pr, int idx)
{
	const struct otto_pie_cfg *cfg = priv->pie;
	int block = idx / PIE_BLOCK_SIZE;
	int err;

	guard(mutex)(&priv->pie_mutex);

	err = cfg->rule_template(priv, pr, block);
	if (err < 0)
		return err;

	pr->valid = true;
	pr->tid = err;
	pr->tid_m = 0x3;
	pr->id = idx;

	err = otto_pie_row_write(priv, idx, pr);

	/* The FIB notifier turns the lookup of the blocks for L3 on and off */
	if (err || (cfg->regions[OTTO_PIE_HOLD].n && idx >= cfg->regions[OTTO_PIE_HOLD].first))
		return err;

	return regmap_set_bits(priv->map, cfg->blk_lookup_ctrl, BIT(block));
}

/* Write a rule to row idx, and to the next one if it is a pair. The caller holds the rows in
 * pie_use_bm and clears them after an error, which leaves @pr as it was. The head goes first:
 * joined with an empty row it matches nothing, the companion alone would hide the rules behind it.
 */
int otto_pie_rule_install(struct otto_dsa_priv *priv, struct pie_rule *pr, int idx)
{
	bool pair = otto_pie_rule_rows(pr) == 2;
	struct pie_rule head = *pr, tail;
	int err;

	if (pair)
		otto_pie_rule_split(pr, &head, &tail);

	err = otto_pie_row_install(priv, &head, idx);
	if (!err && pair)
		err = otto_pie_row_install(priv, &tail, idx + 1);
	if (err)
		return err;

	pr->valid = true;
	pr->id = idx;
	pr->tid = head.tid;
	pr->tid_m = head.tid_m;

	return 0;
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

/* Select the templates of a block, and note them for its rules */
static int otto_pie_block_templates_write(struct otto_dsa_priv *priv, int block, const u8 *t)
{
	const struct otto_pie_cfg *cfg = priv->pie;
	u32 v = 0;
	int err;

	for (int i = 0; i < cfg->block_n_templates; i++)
		v |= t[i] << (i * cfg->tmplte_bits);

	err = regmap_write(priv->map, cfg->blk_tmplte_ctrl + 4 * block, v);
	if (!err)
		memcpy(priv->pie_templates[block], t, cfg->block_n_templates);

	return err;
}

static int otto_pie_block_templates_init(struct otto_dsa_priv *priv)
{
	const struct otto_pie_cfg *cfg = priv->pie;
	int err = 0;

	for (int i = 0; i < cfg->n_blocks && !err; i++)
		err = otto_pie_block_templates_write(priv, i, cfg->block_templates +
						     i * cfg->block_n_templates);

	return err;
}

/* Keep the rows of the regions from tc */
static void otto_pie_regions_reserve(struct otto_dsa_priv *priv)
{
	const struct otto_pie_cfg *cfg = priv->pie;

	for (int i = 0; i < OTTO_PIE_REGIONS; i++)
		bitmap_set(priv->pie_use_bm, cfg->regions[i].first, cfg->regions[i].n);
}

int otto_pie_region_read(struct otto_dsa_priv *priv, enum otto_pie_region region, int i,
			 struct pie_rule *pr)
{
	if (i < 0 || i >= priv->pie->regions[region].n)
		return -EINVAL;

	return otto_pie_row_read(priv, priv->pie->regions[region].first + i, pr);
}

/* Write row @i of a region. A rule that is not valid empties it, and so does an error. */
int otto_pie_region_write(struct otto_dsa_priv *priv, enum otto_pie_region region, int i,
			  struct pie_rule *pr)
{
	int idx = priv->pie->regions[region].first + i;
	int err = 0;

	if (i < 0 || i >= priv->pie->regions[region].n)
		return -EINVAL;

	if (pr->valid) {
		err = otto_pie_row_install(priv, pr, idx);
		if (!err)
			return 0;
	}

	guard(mutex)(&priv->pie_mutex);

	return otto_pie_row_write(priv, idx, NULL) ?: err;
}

int otto_pie_set_init(struct otto_dsa_priv *priv, struct otto_pie_set *set,
		      enum otto_pie_region region,
		      void (*fill)(struct otto_dsa_priv *priv, const struct otto_pie_set_rule *r,
				   struct pie_rule *pr))
{
	int max = priv->pie->regions[region].n;

	set->have = devm_kcalloc(priv->dev, 2 * max, sizeof(*set->have), GFP_KERNEL);
	if (!set->have)
		return -ENOMEM;

	set->want = set->have + max;
	set->region = region;
	set->fill = fill;
	set->max = max;

	return 0;
}

static struct otto_pie_set_rule *otto_pie_set_find(struct otto_pie_set *set, u32 key)
{
	for (int i = 0; i < set->n; i++)
		if (set->want[i].key == key)
			return &set->want[i];

	return NULL;
}

/* Have the rule for @key in the set, for @ports and those it is wanted for already */
int otto_pie_set_want(struct otto_pie_set *set, u32 key, u16 val, u64 ports)
{
	struct otto_pie_set_rule *w = otto_pie_set_find(set, key);

	/* No ports, no rule: it must not take a row */
	if (!ports)
		return 0;

	if (!w) {
		if (set->n == set->max)
			return -ENOSPC;
		w = &set->want[set->n++];
		*w = (struct otto_pie_set_rule){ .key = key };
	}
	w->val = val;
	w->ports |= ports;

	return 0;
}

/* Have row @have do what @r says, for @ports */
static int otto_pie_set_put(struct otto_dsa_priv *priv, struct otto_pie_set *set,
			    struct otto_pie_set_rule *have, const struct otto_pie_set_rule *r,
			    u64 ports)
{
	struct pie_rule pr = {};
	int err;

	if (have->ports == ports && (!ports || (have->key == r->key && have->val == r->val)))
		return 0;

	/* A row that cannot be cleared keeps its key, so there are never two for the same one */
	if (ports) {
		have->key = r->key;
		have->val = r->val;
		pr.valid = true;
		/* An SPM of 0 under the mask: the ingress port is none of the others */
		pr.spm_m = GENMASK_ULL(priv->r->cpu_port, 0) & ~ports;
		set->fill(priv, have, &pr);
	}
	err = otto_pie_region_write(priv, set->region, have - set->have, &pr);
	have->ports = err ? U64_MAX : ports;

	return err;
}

/* Give the rules that are wanted and have no row yet a free one, or with @old that of an old rule */
static int otto_pie_set_place(struct otto_dsa_priv *priv, struct otto_pie_set *set, bool old)
{
	struct otto_pie_set_rule *end = set->have + set->max, *w, *row;
	int err, ret = 0;

	for (w = set->want; w < set->want + set->n; w++) {
		if (w->match)
			continue;

		for (row = set->have; row < end; row++)
			if (!row->match && (old || !row->ports))
				break;
		if (row == end)
			return ret ?: -ENOSPC;

		w->match = row;
		row->match = w;
		err = otto_pie_set_put(priv, set, row, w, w->ports);
		ret = ret ?: err;
	}

	return ret;
}

/* First half of otto_pie_set_sync(), for a caller with something to do before the other one: all
 * rules that are wanted are there, for the ports they had as well, and so are the old ones. A
 * rule stays in its row, so that no other one coming or going lets a frame of it pass. Without
 * enough rows for the old and the new ones it returns -ENOSPC, the other half writes the rest.
 */
int otto_pie_set_grow(struct otto_dsa_priv *priv, struct otto_pie_set *set)
{
	struct otto_pie_set_rule *end = set->have + set->max, *have, *w;
	int err, ret = 0;

	for (w = set->want; w < set->want + set->n; w++)
		w->match = NULL;

	for (have = set->have; have < end; have++) {
		w = have->ports ? otto_pie_set_find(set, have->key) : NULL;
		have->match = w;
		if (!w)
			continue;

		w->match = have;
		err = otto_pie_set_put(priv, set, have, w, have->ports == U64_MAX ? w->ports :
				       w->ports | have->ports);
		ret = ret ?: err;
	}

	err = otto_pie_set_place(priv, set, false);

	return ret ?: err;
}

/* The other half: take away the old rules, and from the others the ports they had */
int otto_pie_set_shrink(struct otto_dsa_priv *priv, struct otto_pie_set *set)
{
	int err, ret = otto_pie_set_place(priv, set, true);
	static const struct otto_pie_set_rule none;
	const struct otto_pie_set_rule *w;

	for (int i = 0; i < set->max; i++) {
		w = set->have[i].match ?: &none;
		err = otto_pie_set_put(priv, set, &set->have[i], w, w->ports);
		ret = ret ?: err;
	}

	return ret;
}

/* Write what has changed. Each write leaves a frame treated as before or after, unless it fails.
 * That is written again with the next call, or by the second half already.
 */
int otto_pie_set_sync(struct otto_dsa_priv *priv, struct otto_pie_set *set)
{
	otto_pie_set_grow(priv, set);

	return otto_pie_set_shrink(priv, set);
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
int otto_pie_83xx_l3_lookup(struct otto_dsa_priv *priv, u8 families)
{
	int first = priv->pie->regions[OTTO_PIE_HOLD].first / PIE_BLOCK_SIZE;
	u32 routes = GENMASK(PIE_L3_RULES / PIE_BLOCK_SIZE - 1, 0) << (first + 2);
	u32 mask = routes | (3U << first);
	u32 want = routes | ((families & 3U) << first);
	u32 reg = priv->pie->blk_lookup_ctrl;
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

/* Ingress tc uses 0..3, the rest is for the regions */
#define RTL838X_GATE_FIRST	4
#define RTL838X_HOLD_FIRST	(RTL838X_GATE_FIRST + 2)
#define RTL838X_PREFIX_FIRST	(RTL838X_HOLD_FIRST + 2)

/* The RTL838X SoCs use 5 fixed templates with definitions for which data fields are to
 * be copied from the Ethernet Frame header into the 12 User-definable fields of the Packet
 * Inspection Engine's buffer. The following defines the field contents for each of the fixed
 * templates. Additionally, 3 user-definable templates can be set up via the definitions
 * in RTL838X_ACL_TMPLTE_CTRL control registers; otto_pie_838x_init() sets up template 5.
 * TODO: See all src/app/diag_v2/src/diag_pie.c
 */
static const u8 rtl838x_templates[][N_FIXED_FIELDS] = {
	{
		PIE_FIELD_SPM0, PIE_FIELD_SPM1, PIE_FIELD_OTAG, PIE_FIELD_SMAC0,
		PIE_FIELD_SMAC1, PIE_FIELD_SMAC2, PIE_FIELD_DMAC0, PIE_FIELD_DMAC1,
		PIE_FIELD_DMAC2, PIE_FIELD_ETHERTYPE, PIE_FIELD_ITAG, PIE_FIELD_RANGE_CHK,
	}, {
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_DIP0, PIE_FIELD_DIP1,
		PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_L4_SPORT, PIE_FIELD_L4_DPORT, PIE_FIELD_ICMP_IGMP,
		PIE_FIELD_ITAG, PIE_FIELD_RANGE_CHK, PIE_FIELD_SPM0, PIE_FIELD_SPM1,
	}, {
		PIE_FIELD_DMAC0, PIE_FIELD_DMAC1, PIE_FIELD_DMAC2, PIE_FIELD_ITAG,
		PIE_FIELD_ETHERTYPE, PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_L4_DPORT, PIE_FIELD_L4_SPORT,
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_DIP0, PIE_FIELD_DIP1,
	}, {
		PIE_FIELD_DIP0, PIE_FIELD_DIP1, PIE_FIELD_DIP2, PIE_FIELD_DIP3,
		PIE_FIELD_DIP4, PIE_FIELD_DIP5, PIE_FIELD_DIP6, PIE_FIELD_DIP7,
		PIE_FIELD_L4_DPORT, PIE_FIELD_L4_SPORT, PIE_FIELD_ICMP_IGMP, PIE_FIELD_IP_TOS_PROTO,
	}, {
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_SIP2, PIE_FIELD_SIP3,
		PIE_FIELD_SIP4, PIE_FIELD_SIP5, PIE_FIELD_SIP6, PIE_FIELD_SIP7,
		PIE_FIELD_ITAG, PIE_FIELD_RANGE_CHK, PIE_FIELD_SPM0, PIE_FIELD_SPM1,
	}, {
		/* User template 5: template 3 with the source port mask in place of the L4 ports.
		 * Every field sits where the hardware allows it (SDK dal_maple_acl.c).
		 */
		PIE_FIELD_DIP0, PIE_FIELD_DIP1, PIE_FIELD_DIP2, PIE_FIELD_DIP3,
		PIE_FIELD_DIP4, PIE_FIELD_DIP5, PIE_FIELD_DIP6, PIE_FIELD_DIP7,
		PIE_FIELD_SPM0, PIE_FIELD_SPM1, PIE_FIELD_ICMP_IGMP, PIE_FIELD_IP_TOS_PROTO,
	},
};

/* What the SoC calls the fields of user template 5 (SDK _dal_maple_acl_log2PhyTmplteField) */
static const u8 rtl838x_user_template[N_FIXED_FIELDS] = {
	15, 16, 34, 35, 36, 37, 38, 39, 1, 2, 21, 17,
};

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

	/* There is room for the data of four actions */
	if (hweight32(r[17] & GENMASK(13, 0)) > 4)
		return -EOPNOTSUPP;

	aif--;

	pr_debug("%s, at %08x\n", __func__, (u32)aif);
	/* Multiple actions can be linked to a match of a PIE rule,
	 * they have different precedence depending on their type and this precedence
	 * defines which Action Information Field (0-4) in the IACL table stores
	 * the additional data of the action (like e.g. the port number a packet is
	 * forwarded to)
	 */
	if (pr->fwd_sel) { /* Forwarding action */
		data = pr->fwd_act << 13;
		data |= pr->fwd_data;
		data |= pr->bypass_all ? BIT(12) : 0;
		data |= pr->bypass_ibc_sc ? BIT(11) : 0;
		data |= pr->bypass_igr_stp ? BIT(10) : 0;
		*aif-- = data;
	}

	if (pr->ovid_sel) { /* Outer VID action */
		data = (pr->ovid_act & 0x3) << 12;
		data |= pr->ovid_data;
		*aif-- = data;
	}

	if (pr->ivid_sel) { /* Inner VID action */
		data = (pr->ivid_act & 0x3) << 12;
		data |= pr->ivid_data;
		*aif-- = data;
	}

	if (pr->flt_sel) { /* Filter action */
		*aif-- = pr->flt_data;
	}

	if (pr->log_sel) { /* Log action */
		*aif-- = pr->log_data;
	}

	if (pr->rmk_sel) { /* Remark action */
		*aif-- = pr->rmk_data;
	}

	if (pr->meter_sel) { /* Meter action */
		*aif-- = pr->meter_data;
	}

	if (pr->tagst_sel) { /* Egress Tag Status action */
		*aif-- = pr->tagst_data;
	}

	if (pr->mir_sel) { /* Mirror action */
		*aif-- = pr->mir_data;
	}

	if (pr->nopri_sel) { /* Normal Priority action */
		*aif-- = pr->nopri_data;
	}

	if (pr->cpupri_sel) { /* CPU Priority action */
		*aif-- = pr->cpupri_data;
	}

	if (pr->otpid_sel) { /* OTPID action */
		*aif-- = pr->otpid_data;
	}

	if (pr->itpid_sel) { /* ITPID action */
		*aif-- = pr->itpid_data;
	}

	if (pr->shaper_sel) { /* Traffic shaper action */
		*aif-- = pr->shaper_data;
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

/* Initializes the Packet Inspection Engine:
 * powers it up, enables default matching templates for all blocks
 * and clears all rules possibly installed by u-boot
 */
static int otto_pie_838x_init(struct otto_dsa_priv *priv)
{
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
	err = otto_pie_rule_del(priv, 0, priv->pie->n_blocks * PIE_BLOCK_SIZE - 1);
	if (err)
		return err;

	/* Routing bypasses source port filter */
	regmap_write_bits(priv->map, RTL838X_DMY_REG27, 1, 1);

	err = otto_pie_user_template_write(priv, RTL838X_ACL_TMPLTE_CTRL(PIE_USER_TEMPLATE),
					   rtl838x_user_template);
	if (err) {
		dev_err(priv->dev, "PIE user template %d not set up\n", PIE_USER_TEMPLATE);
		return err;
	}

	otto_pie_regions_reserve(priv);

	err = otto_pie_block_templates_init(priv);
	if (err)
		return err;

	/* A set bit joins a block with the next one: the four of tc, and the others in pairs */
	return regmap_write(priv->map, RTL838X_ACL_BLK_GROUP_CTRL, 0b10101010111);
}

static const u8 rtl838x_block_templates[][3] = {
	/* tc, all four have template 0 */
	{ 0, 1, 2 },
	{ 0, 3, 4 },
	{ 0, 1, 2 },
	{ 0, 3, 4 },
	[RTL838X_GATE_FIRST ... RTL838X_HOLD_FIRST - 1] = { 0, 0, 0 },
	[RTL838X_HOLD_FIRST ... 11] = { PIE_USER_TEMPLATE, PIE_USER_TEMPLATE, PIE_USER_TEMPLATE },
};

const struct otto_pie_cfg otto_pie_838x_cfg = {
	.cls_flower = true,
	.spm_tells_lag_members = true,
	.regions = {
		[OTTO_PIE_GATE_SHUT] = { PIE_ROW(RTL838X_GATE_FIRST, 0), 1 },
		[OTTO_PIE_GATE] = { PIE_ROW(RTL838X_GATE_FIRST, 1), 253 },
		[OTTO_PIE_GATE_TRAP] = { PIE_ROW(RTL838X_GATE_FIRST, 254), 2 },
		[OTTO_PIE_HOLD] = { PIE_ROW(RTL838X_HOLD_FIRST, 0), 2 * PIE_BLOCK_SIZE },
		[OTTO_PIE_ROUTE] = { PIE_ROW(RTL838X_PREFIX_FIRST, 0), PIE_L3_RULES },
	},
	.group_blocks = RTL838X_GATE_FIRST,
	.n_blocks = ARRAY_SIZE(rtl838x_block_templates),
	.tc_blocks = RTL838X_GATE_FIRST,
	.templates = rtl838x_templates[0],
	.n_fields = ARRAY_SIZE(rtl838x_templates[0]),
	.blk_tmplte_ctrl = RTL838X_ACL_BLK_TMPLTE_CTRL(0),
	.block_templates = rtl838x_block_templates[0],
	.block_n_templates = ARRAY_SIZE(rtl838x_block_templates[0]),
	.tmplte_bits = 3,
	.table = RTL8380_TBL_IACL,
	.entry_words = 18,
	.data_bit = 384,
	.mask_bit = 160,
	.blk_lookup_ctrl = RTL838X_ACL_BLK_LOOKUP_CTRL,
	.clr_ctrl = RTL838X_ACL_CLR_CTRL,
	.clr_to_shift = 12,
	.clr_lookup_off = true,

	.init = otto_pie_838x_init,
	.rule_template = otto_pie_rule_template,
	.read_action = otto_pie_838x_read_action,
	.read_fixed_fields = otto_pie_838x_read_fixed_fields,
	.write_action = otto_pie_838x_write_action,
	.write_fixed_fields = otto_pie_838x_write_fixed_fields,
};

/* RTL839X */

/* Blocks 0..3 are for ingress tc, 4 for the tag gate. The two temporary
 * traps must precede all route rules and have independent lookup bits.
 * Keep all four prefix blocks and move the ingress/egress boundary by two.
 * The CPU tag decoder treats the traps as L3, just like the prefix rules.
 */
#define RTL839X_HOLD_FIRST	(RTL839X_PIE_L3_FIRST / PIE_BLOCK_SIZE)
#define RTL839X_GATE_FIRST	(RTL839X_HOLD_FIRST - 1)
#define RTL839X_PREFIX_FIRST	(RTL839X_HOLD_FIRST + 2)
#define RTL839X_PIE_CUTLINE	(RTL839X_PREFIX_FIRST + PIE_L3_RULES / PIE_BLOCK_SIZE)

/* Templates 0-4 are predefined in the SoC; otto_pie_839x_init() sets up user template 5 */
static const u8 rtl839x_templates[][N_FIXED_FIELDS] = {
	{
		PIE_FIELD_SPM0, PIE_FIELD_SPM1, PIE_FIELD_ITAG, PIE_FIELD_SMAC0,
		PIE_FIELD_SMAC1, PIE_FIELD_SMAC2, PIE_FIELD_DMAC0, PIE_FIELD_DMAC1,
		PIE_FIELD_DMAC2, PIE_FIELD_ETHERTYPE, PIE_FIELD_SPM2, PIE_FIELD_SPM3,
	}, {
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_DIP0, PIE_FIELD_DIP1,
		PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_L4_SPORT, PIE_FIELD_L4_DPORT, PIE_FIELD_ICMP_IGMP,
		PIE_FIELD_SPM0, PIE_FIELD_SPM1, PIE_FIELD_SPM2, PIE_FIELD_SPM3,
	}, {
		PIE_FIELD_DMAC0, PIE_FIELD_DMAC1, PIE_FIELD_DMAC2, PIE_FIELD_ITAG,
		PIE_FIELD_ETHERTYPE, PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_L4_DPORT, PIE_FIELD_L4_SPORT,
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_DIP0, PIE_FIELD_DIP1,
	}, {
		PIE_FIELD_DIP0, PIE_FIELD_DIP1, PIE_FIELD_DIP2, PIE_FIELD_DIP3,
		PIE_FIELD_DIP4, PIE_FIELD_DIP5, PIE_FIELD_DIP6, PIE_FIELD_DIP7,
		PIE_FIELD_L4_DPORT, PIE_FIELD_L4_SPORT, PIE_FIELD_ICMP_IGMP, PIE_FIELD_IP_TOS_PROTO,
	}, {
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_SIP2, PIE_FIELD_SIP3,
		PIE_FIELD_SIP4, PIE_FIELD_SIP5, PIE_FIELD_SIP6, PIE_FIELD_SIP7,
		PIE_FIELD_SPM0, PIE_FIELD_SPM1, PIE_FIELD_SPM2, PIE_FIELD_SPM3,
	}, {
		/* User template 5: an IPv4 or IPv6 destination and the source port mask. Every field
		 * sits where the hardware allows it (SDK dal_cypress_acl.c).
		 */
		PIE_FIELD_DIP0, PIE_FIELD_DIP1, PIE_FIELD_DIP2, PIE_FIELD_DIP3,
		PIE_FIELD_DIP4, PIE_FIELD_DIP5, PIE_FIELD_DIP6, PIE_FIELD_DIP7,
		PIE_FIELD_SPM0, PIE_FIELD_SPM1, PIE_FIELD_SPM2, PIE_FIELD_SPM3,
	},
};

/* What the SoC calls the fields of user template 5 */
static const u8 rtl839x_user_template[N_FIXED_FIELDS] = {
	17, 18, 56, 57, 58, 59, 60, 61, 1, 2, 3, 4,
};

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

static int otto_pie_839x_write_action(u32 r[],  struct pie_rule *pr)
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
	r[14] |= (pr->meter_data >> 6) & 0x7;
	r[15] |= (u32)(pr->meter_data & 0x3f) << 26;
	r[15] |= (u32)(pr->ivid_act & 0x3) << 23;
	r[15] |= (u32)(pr->ivid_data & 0xfff) << 9;
	r[15] |= (u32)(pr->ovid_act & 0x3) << 6;
	r[15] |= (pr->ovid_data >> 8) & 0xf;
	r[16] |= (u32)(pr->ovid_data & 0xff) << 24;
	r[16] |= (u32)(pr->nopri_data & 0x7) << 20;
	r[16] |= (u32)(pr->mpls_act & 0x1) << 19;
	r[16] |= (u32)(pr->mpls_lib_idx & 0x1ff) << 10;
	r[16] |= pr->bypass_all ? BIT(9) : 0;
	r[16] |= pr->bypass_igr_stp ? BIT(8) : 0;
	r[16] |= pr->bypass_ibc_sc ? BIT(7) : 0;

	return 0;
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

static int otto_pie_839x_init(struct otto_dsa_priv *priv)
{
	u32 cutline;
	int err;

	mutex_init(&priv->pie_mutex);

	guard(mutex)(&priv->pie_mutex);

	/* Power on all PIE blocks */
	for (int i = 0; i < priv->pie->n_blocks; i++)
		regmap_write_bits(priv->map, RTL839X_PS_ACL_PWR_CTRL, BIT(i), BIT(i));

	/* Confirm the boundary before assigning any blocks. */
	err = regmap_write_bits(priv->map, RTL839X_ACL_CTRL, 0x1f, RTL839X_PIE_CUTLINE);
	if (!err)
		err = regmap_read(priv->map, RTL839X_ACL_CTRL, &cutline);
	if (err || (cutline & 0x1f) != RTL839X_PIE_CUTLINE)
		return err ?: -EIO;
	/* Field 2 of template 0 is the inner tag, not the outer one (SDK dal_cypress_acl.c) */
	regmap_clear_bits(priv->map, RTL839X_ACL_CTRL, RTL839X_ACL_CTRL_TMPLTE_IOTAG_SEL);

	/* Include IPG in metering */
	regmap_write(priv->map, RTL839X_METER_GLB_CTRL, 1);

	/* Delete all present rules */
	err = otto_pie_rule_del(priv, 0, priv->pie->n_blocks * PIE_BLOCK_SIZE - 1);
	if (err)
		return err;

	err = otto_pie_user_template_write(priv, RTL839X_ACL_TMPLTE_CTRL(PIE_USER_TEMPLATE),
					   rtl839x_user_template);
	if (err) {
		dev_err(priv->dev, "PIE user template %d not set up\n", PIE_USER_TEMPLATE);
		return err;
	}

	BUILD_BUG_ON(RTL839X_PIE_L3_FIRST % PIE_BLOCK_SIZE || PIE_L3_RULES % PIE_BLOCK_SIZE);
	otto_pie_regions_reserve(priv);

	return otto_pie_block_templates_init(priv);
}

static const u8 rtl839x_block_templates[][2] = {
	/* tc, then the tag gate */
	[0 ... RTL839X_GATE_FIRST - 1] = { 2, 3 },
	[RTL839X_GATE_FIRST] = { 0, 0 },
	/* The holds and the route rules use identical match fields. */
	[RTL839X_HOLD_FIRST ... RTL839X_PIE_CUTLINE - 1] = { PIE_USER_TEMPLATE, PIE_USER_TEMPLATE },
	/* Egress */
	[RTL839X_PIE_CUTLINE ... 11] = { 0, 1 },
	[12 ... 17] = { 2, 3 },
};

const struct otto_pie_cfg otto_pie_839x_cfg = {
	.cls_flower = true,
	.l4_type_from_l4 = true,
	.regions = {
		[OTTO_PIE_GATE_SHUT] = { PIE_ROW(RTL839X_GATE_FIRST, 0), 1 },
		[OTTO_PIE_GATE] = { PIE_ROW(RTL839X_GATE_FIRST, 1), 125 },
		[OTTO_PIE_GATE_TRAP] = { PIE_ROW(RTL839X_GATE_FIRST, 126), 2 },
		[OTTO_PIE_HOLD] = { PIE_ROW(RTL839X_HOLD_FIRST, 0), 2 * PIE_BLOCK_SIZE },
		[OTTO_PIE_ROUTE] = { PIE_ROW(RTL839X_PREFIX_FIRST, 0), PIE_L3_RULES },
	},
	.group_blocks = 1,
	.n_blocks = ARRAY_SIZE(rtl839x_block_templates),
	.tc_blocks = RTL839X_GATE_FIRST,
	.templates = rtl839x_templates[0],
	.n_fields = ARRAY_SIZE(rtl839x_templates[0]),
	.blk_tmplte_ctrl = RTL839X_ACL_BLK_TMPLTE_CTRL(0),
	.block_templates = rtl839x_block_templates[0],
	.block_n_templates = ARRAY_SIZE(rtl839x_block_templates[0]),
	.tmplte_bits = 3,
	.table = RTL8390_TBL_IACL,
	.entry_words = 17,
	.data_bit = 352,
	.mask_bit = 136,
	.icmp_swab = true,
	.blk_lookup_ctrl = RTL839X_ACL_BLK_LOOKUP_CTRL,
	.clr_ctrl = RTL839X_ACL_CLR_CTRL,
	.clr_to_shift = 13,

	.init = otto_pie_839x_init,
	.rule_template = otto_pie_rule_template,
	.read_action = otto_pie_839x_read_action,
	.read_fixed_fields = otto_pie_839x_read_fixed_fields,
	.write_action = otto_pie_839x_write_action,
	.write_fixed_fields = otto_pie_839x_write_fixed_fields,
};

/* RTL930X */

/* Templates 0-4 are predefined in the SoC; otto_pie_930x_init() sets up user template 5
 * and otto_pie_930x_flow_init() the user templates 6-8.
 * Their VLAN field can be another tag, depending on RTL930X_PIE_CTRL: we use the inner one.
 */
static const u8 rtl930x_templates[][N_FIXED_FIELDS] = {
	{
		PIE_FIELD_DMAC0, PIE_FIELD_DMAC1, PIE_FIELD_DMAC2, PIE_FIELD_SMAC0,
		PIE_FIELD_SMAC1, PIE_FIELD_SMAC2, PIE_FIELD_ITAG, PIE_FIELD_IP_TOS_PROTO,
		PIE_FIELD_DSAP_SSAP, PIE_FIELD_ETHERTYPE, PIE_FIELD_SPM0, PIE_FIELD_SPM1,
	}, {
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_DIP0, PIE_FIELD_DIP1,
		PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_TCP_INFO, PIE_FIELD_L4_SPORT, PIE_FIELD_L4_DPORT,
		PIE_FIELD_ITAG, PIE_FIELD_RANGE_CHK, PIE_FIELD_SPM0, PIE_FIELD_SPM1,
	}, {
		PIE_FIELD_DMAC0, PIE_FIELD_DMAC1, PIE_FIELD_DMAC2, PIE_FIELD_ITAG,
		PIE_FIELD_ETHERTYPE, PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_SIP0, PIE_FIELD_SIP1,
		PIE_FIELD_DIP0, PIE_FIELD_DIP1, PIE_FIELD_L4_SPORT, PIE_FIELD_L4_DPORT,
	}, {
		PIE_FIELD_DIP0, PIE_FIELD_DIP1, PIE_FIELD_DIP2, PIE_FIELD_DIP3,
		PIE_FIELD_DIP4, PIE_FIELD_DIP5, PIE_FIELD_DIP6, PIE_FIELD_DIP7,
		PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_TCP_INFO, PIE_FIELD_L4_SPORT, PIE_FIELD_L4_DPORT,
	}, {
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_SIP2, PIE_FIELD_SIP3,
		PIE_FIELD_SIP4, PIE_FIELD_SIP5, PIE_FIELD_SIP6, PIE_FIELD_SIP7,
		PIE_FIELD_ITAG, PIE_FIELD_RANGE_CHK, PIE_FIELD_SPM0, PIE_FIELD_SPM1,
	}, {
		/* User template 5: an IPv6 source, the protocol and the ports */
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_SIP2, PIE_FIELD_SIP3,
		PIE_FIELD_SIP4, PIE_FIELD_SIP5, PIE_FIELD_SIP6, PIE_FIELD_SIP7,
		PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_TCP_INFO, PIE_FIELD_L4_SPORT, PIE_FIELD_L4_DPORT,
	}, {
		/* 6: an IPv4 flow */
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_DIP0, PIE_FIELD_DIP1,
		PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_TCP_INFO, PIE_FIELD_L4_SPORT, PIE_FIELD_L4_DPORT,
		PIE_FIELD_FWD_VID, PIE_FIELD_L34_HEADER, PIE_FIELD_SELECTOR0,
		PIE_FIELD_SELECTOR_VALID,
	}, {
		/* 7: the head row of an IPv6 flow */
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_SIP2, PIE_FIELD_SIP3,
		PIE_FIELD_SIP4, PIE_FIELD_SIP5, PIE_FIELD_SIP6, PIE_FIELD_SIP7,
		PIE_FIELD_SELECTOR1, PIE_FIELD_L34_HEADER, PIE_FIELD_FWD_VID,
		PIE_FIELD_SELECTOR_VALID,
	}, {
		/* 8: and its companion, with the fields of template 3 */
		PIE_FIELD_DIP0, PIE_FIELD_DIP1, PIE_FIELD_DIP2, PIE_FIELD_DIP3,
		PIE_FIELD_DIP4, PIE_FIELD_DIP5, PIE_FIELD_DIP6, PIE_FIELD_DIP7,
		PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_TCP_INFO, PIE_FIELD_L4_SPORT, PIE_FIELD_L4_DPORT,
	},
};

/* What the SoC calls the fields of the user templates, from template 5 on */
static const u8 rtl930x_user_templates[][N_FIXED_FIELDS] = {
	{ 11, 12, 27, 28, 29, 30, 31, 32, 15, 19, 16, 17 },
	{ 11, 12, 13, 14, 15, 19, 16, 17, 43, 18, 21, 20 },
	{ 11, 12, 27, 28, 29, 30, 31, 32, 22, 18, 43, 20 },
	{ 13, 14, 33, 34, 35, 36, 37, 38, 15, 19, 16, 17 },
};

/* Template fields SIP2 to SIP7 share their IDs with the parser's field selectors
 * 6 to 11, so these extract the words of the IPv6 source address.
 */
static u32 otto_pie_930x_sip_selector(int i)
{
	return 4 | ((15 - i) << 3);
}

static int otto_pie_930x_check_sip_selectors(struct otto_dsa_priv *priv)
{
	for (int i = 6; i < 12; i++) {
		u32 v;
		int err;

		err = regmap_read(priv->map, RTL930X_PARSER_FIELD_SELECTOR(i), &v);
		if (err)
			return err;
		if ((v & RTL930X_PARSER_FIELD_SELECTOR_MASK) != otto_pie_930x_sip_selector(i))
			return -EIO;
	}

	return 0;
}

static int otto_pie_930x_setup_sip_selectors(struct otto_dsa_priv *priv)
{
	for (int i = 6; i < 12; i++) {
		int err = regmap_write_bits(priv->map, RTL930X_PARSER_FIELD_SELECTOR(i),
					    RTL930X_PARSER_FIELD_SELECTOR_MASK,
					    otto_pie_930x_sip_selector(i));

		if (err)
			return err;
	}

	return otto_pie_930x_check_sip_selectors(priv);
}

static int otto_pie_930x_template_check(struct otto_dsa_priv *priv, int t)
{
	return otto_pie_user_template_check(priv, RTL930X_PIE_TMPLTE_CTRL(t),
					    rtl930x_user_templates[t - PIE_USER_TEMPLATE]);
}

static int otto_pie_930x_template_setup(struct otto_dsa_priv *priv, int t)
{
	int err = otto_pie_user_template_write(priv, RTL930X_PIE_TMPLTE_CTRL(t),
					       rtl930x_user_templates[t - PIE_USER_TEMPLATE]);

	return err ? err : otto_pie_930x_template_check(priv, t);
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

static int otto_pie_930x_write_action(u32 r[],  struct pie_rule *pr)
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
		 * It lets the forward action overwrite any drop. TC rules that
		 * forward bypass all other checks and have it. A flow rule does
		 * not, or it would undo the drop of a TC rule that matches the
		 * same packet.
		 */
		r[14] |= pr->bypass_sel ? BIT(14) : 0;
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

	r[14] |= ((u32)(pr->fwd_data & 0x7ff)) << 3;
	r[15] |= pr->log_octets ? BIT(31) : 0;
	r[15] |= (u32)(pr->meter_data & 0xff) << 23;

	r[15] |= ((u32)(pr->ivid_act) & 0x3) << 21;
	r[15] |= ((u32)(pr->ivid_data) & 0xfff) << 9;
	r[16] |= ((u32)(pr->ovid_act) & 0x3) << 30;
	r[16] |= ((u32)(pr->ovid_data) & 0xfff) << 18;
	r[16] |= (pr->mir_data & 0x3) << 6;
	r[17] |= ((u32)(pr->tagst_data) & 0xf) << 28;
	r[17] |= ((u32)(pr->nopri_data) & 0x7) << 25;
	r[17] |= pr->bypass_ibc_sc ? BIT(16) : 0;
	if (pr->phase == PHASE_VACL) {
		r[17] |= pr->bypass_igr_stp ? BIT(17) : 0;
		r[17] |= pr->bypass_all ? BIT(18) : 0;	/* the ingress filter of the VLAN */
	}

	return 0;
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

static int otto_pie_930x_rule_template(struct otto_dsa_priv *priv, const struct pie_rule *pr,
				       int block)
{
	if (otto_pie_930x_block_reserved(priv, block))
		return -EBUSY;

	return otto_pie_rule_template(priv, pr, block);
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

/* -EIO if a register field does not hold the value */
static int otto_pie_930x_verify(struct otto_dsa_priv *priv, u32 reg, u32 mask, u32 value)
{
	u32 v = 0;
	int err;

	err = regmap_read(priv->map, reg, &v);
	if (err)
		return err;

	return (v & mask) == value ? 0 : -EIO;
}

/* Write a register field and read it back: -EIO if the hardware did not keep it */
static int otto_pie_930x_write_verify(struct otto_dsa_priv *priv, u32 reg, u32 mask, u32 value)
{
	int err = regmap_write_bits(priv->map, reg, mask, value);

	return err ? err : otto_pie_930x_verify(priv, reg, mask, value);
}

/* The rows of a block are written for the templates it is noted to select */
static int otto_pie_930x_flow_block_templates(struct otto_dsa_priv *priv, int block, const u8 *t)
{
	int err = otto_pie_block_templates_write(priv, block, t);

	return err ? err : otto_pie_930x_verify(priv, RTL930X_PIE_BLK_TMPLTE_CTRL(block),
						GENMASK(7, 0), t[0] | t[1] << 4);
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
	/* 19 shared registers plus the group of each of 13 flow blocks. */
	struct {
		u32 reg, mask, value;
	} regs[32];
	u8 templates[RTL930X_PIE_FLOW_END / PIE_BLOCK_SIZE][PIE_BLOCK_TEMPLATES];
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
			     otto_pie_930x_check_sip_selectors(priv)) ||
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
	     block < RTL930X_PIE_FLOW_END / PIE_BLOCK_SIZE; block++)
		otto_pie_930x_flow_save(priv, state, RTL930X_PIE_BLK_GROUP_CTRL(block),
					GENMASK(7, 0));
	memcpy(state->templates, priv->pie_templates, sizeof(state->templates));
	/* A snapshot that misses a register cannot be restored */
	err = state->err;
	if (err)
		goto out_fail;

	err = otto_pie_930x_write_verify(priv, RTL930X_PIE_BLK_LOOKUP_CTRL,
					 RTL930X_PIE_FLOW_BLOCKS, 0);
	if (err)
		goto out_fail;
	for (idx = RTL930X_PIE_FLOW_FIRST; idx < RTL930X_PIE_FLOW_END; idx++) {
		err = otto_pie_row_write(priv, idx, NULL);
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
	err = otto_pie_930x_setup_sip_selectors(priv);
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
		static const u8 v4[] = { RTL930X_PIE_FLOW_TEMPLATE, 0 };
		static const u8 v6[] = { RTL930X_PIE_FLOW6_HEAD_TEMPLATE,
					 RTL930X_PIE_FLOW6_TAIL_TEMPLATE };
		bool ipv6 = block >= RTL930X_PIE_FLOW6_FIRST / PIE_BLOCK_SIZE;

		/* Lower group, logic, then physical block IDs win. Give flows
		 * the lowest group/logic priority; any earlier tc block wins,
		 * including when it also uses the maximum group/logic IDs.
		 */
		err = otto_pie_930x_write_verify(priv, RTL930X_PIE_BLK_GROUP_CTRL(block),
						 GENMASK(7, 0), GENMASK(7, 0));
		if (err)
			goto out_fail;
		err = otto_pie_930x_flow_block_templates(priv, block, ipv6 ? v6 : v4);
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
		err = otto_pie_row_write(priv, idx, NULL);
		if (err)
			goto out_fail;
	}
	for (unsigned int i = 1; i < state->n_regs; i++) {
		err = otto_pie_930x_flow_restore(priv, state, i);
		if (err)
			goto out_fail;
	}
	for (int block = RTL930X_PIE_FLOW_FIRST / PIE_BLOCK_SIZE;
	     block < RTL930X_PIE_FLOW_END / PIE_BLOCK_SIZE; block++) {
		err = otto_pie_930x_flow_block_templates(priv, block, state->templates[block]);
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
	int rows = pr ? otto_pie_rule_rows(pr) : 1;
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
	pr->id = idx;
	pr->n_rows = pr->is_ipv6 ? 2 : 1;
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
	err = otto_pie_930x_flow_counters_clear(priv, idx, pr->n_rows);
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
		err = otto_pie_row_write(priv, idx + 1, &companion);
		if (err)
			goto out_fail;
	}

	err = otto_pie_row_write(priv, idx, pr);
	if (err)
		goto out_fail;
	for (int i = 0; i < pr->n_rows; i++)
		set_bit(idx + i, priv->pie_use_bm);
	err = regmap_set_bits(priv->map, RTL930X_PIE_BLK_LOOKUP_CTRL, BIT(idx / PIE_BLOCK_SIZE));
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
	int rows = otto_pie_rule_rows(pr);
	int err = 0;

	if (pr->id < RTL930X_PIE_FLOW_FIRST || pr->id + rows > RTL930X_PIE_FLOW_END)
		return;

	mutex_lock(&priv->pie_mutex);
	pr->valid = false;
	if (!READ_ONCE(priv->flow_pie_failed)) {
		/* Withdraw the forwarding head before touching its companion. */
		for (int i = 0; i < rows; i++) {
			err = otto_pie_row_write(priv, pr->id + i, NULL);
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

static int otto_pie_930x_init(struct otto_dsa_priv *priv)
{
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
	err = otto_pie_rule_del(priv, 0, priv->pie->n_blocks * PIE_BLOCK_SIZE - 1);
	if (err)
		return err;

	/* Assign blocks 0-7 to VACL phase (bit = 0), blocks 8-15 to IACL (bit = 1) */
	regmap_write(priv->map, RTL930X_PIE_BLK_PHASE_CTRL, 0xff00);

	/* Blocks with the same group ID form a logical block: the eight of tc */
	for (int i = 0; i < otto_pie_930x_cfg.tc_blocks; i++) {
		err = regmap_write(priv->map, RTL930X_PIE_BLK_GROUP_CTRL(i), 0);
		if (err)
			return err;
	}

	err = otto_pie_block_templates_init(priv);
	if (err)
		return err;

	err = otto_pie_930x_template_setup(priv, PIE_USER_TEMPLATE);
	if (!err)
		err = otto_pie_930x_setup_sip_selectors(priv);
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
	err = otto_pie_block_templates_write(priv, 1, (const u8[]){ 2, 4 });
	if (!err)
		err = otto_pie_block_templates_write(priv, 2, (const u8[]){ 3, PIE_USER_TEMPLATE });
	if (err)
		dev_err(priv->dev, "PIE templates for blocks 1 and 2 not selected (%d)\n", err);

	return 0;
}

static const u8 rtl930x_block_templates[][2] = {
	[0 ... 3] = { 0, 1 },
	[4 ... 7] = { 2, 3 },
	[8 ... 11] = { 0, 1 },
	[12 ... 15] = { 2, 3 },
};

const struct otto_pie_cfg otto_pie_930x_cfg = {
	.cls_flower = true,
	.flow_first = RTL930X_PIE_FLOW_FIRST,
	.flow6_first = RTL930X_PIE_FLOW6_FIRST,
	.flow_end = RTL930X_PIE_FLOW_END,
	.group_blocks = 8,
	.n_blocks = ARRAY_SIZE(rtl930x_block_templates),
	.rule_id_is_log_counter = true,
	.tc_blocks = 8,
	.templates = rtl930x_templates[0],
	.n_fields = ARRAY_SIZE(rtl930x_templates[0]),
	.icmp_in_sport = true,
	.blk_tmplte_ctrl = RTL930X_PIE_BLK_TMPLTE_CTRL(0),
	.block_templates = rtl930x_block_templates[0],
	.block_n_templates = ARRAY_SIZE(rtl930x_block_templates[0]),
	.tmplte_bits = 4,
	.table = RTL9300_TBL_IACL,
	.entry_words = 19,
	.data_bit = 416,
	.mask_bit = 200,
	.blk_lookup_ctrl = RTL930X_PIE_BLK_LOOKUP_CTRL,
	.clr_ctrl = RTL930X_PIE_CLR_CTRL,
	.clr_to_shift = 12,

	.init = otto_pie_930x_init,
	.rule_template = otto_pie_930x_rule_template,
	.write_action = otto_pie_930x_write_action,
	.write_fixed_fields = otto_pie_930x_write_fixed_fields,
	.tc_block_status = otto_pie_930x_tc_block_status,
};

/* RTL931X */

/* The templates predefined in the SoC. Their VLAN field can be another tag, depending on
 * RTL931X_PIE_CTRL: we use the inner one.
 */
static const u8 rtl931x_fixed_templates[][N_FIXED_FIELDS_RTL931X] = {
	{
		PIE_FIELD_DMAC0, PIE_FIELD_DMAC1, PIE_FIELD_DMAC2, PIE_FIELD_SMAC0,
		PIE_FIELD_SMAC1, PIE_FIELD_SMAC2, PIE_FIELD_ITAG, PIE_FIELD_IP_TOS_PROTO,
		PIE_FIELD_DSAP_SSAP, PIE_FIELD_ETHERTYPE, PIE_FIELD_SPM0, PIE_FIELD_SPM1,
		PIE_FIELD_SPM2, PIE_FIELD_SPM3,
	}, {
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_DIP0, PIE_FIELD_DIP1,
		PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_TCP_INFO, PIE_FIELD_L4_SPORT, PIE_FIELD_L4_DPORT,
		PIE_FIELD_ITAG, PIE_FIELD_RANGE_CHK, PIE_FIELD_SPM0, PIE_FIELD_SPM1,
		PIE_FIELD_SPM2, PIE_FIELD_SPM3,
	}, {
		PIE_FIELD_DMAC0, PIE_FIELD_DMAC1, PIE_FIELD_DMAC2, PIE_FIELD_ITAG,
		PIE_FIELD_ETHERTYPE, PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_SIP0, PIE_FIELD_SIP1,
		PIE_FIELD_DIP0, PIE_FIELD_DIP1, PIE_FIELD_L4_SPORT, PIE_FIELD_L4_DPORT,
		PIE_FIELD_META_DATA, PIE_FIELD_SLP,
	}, {
		PIE_FIELD_DIP0, PIE_FIELD_DIP1, PIE_FIELD_DIP2, PIE_FIELD_DIP3,
		PIE_FIELD_DIP4, PIE_FIELD_DIP5, PIE_FIELD_DIP6, PIE_FIELD_DIP7,
		PIE_FIELD_IP_TOS_PROTO, PIE_FIELD_TCP_INFO, PIE_FIELD_L4_SPORT, PIE_FIELD_L4_DPORT,
		PIE_FIELD_RANGE_CHK, PIE_FIELD_SLP,
	}, {
		PIE_FIELD_SIP0, PIE_FIELD_SIP1, PIE_FIELD_SIP2, PIE_FIELD_SIP3,
		PIE_FIELD_SIP4, PIE_FIELD_SIP5, PIE_FIELD_SIP6, PIE_FIELD_SIP7,
		PIE_FIELD_META_DATA, PIE_FIELD_ITAG, PIE_FIELD_SPM0, PIE_FIELD_SPM1,
		PIE_FIELD_SPM2, PIE_FIELD_SPM3,
	},
};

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

static int otto_pie_931x_write_action(u32 r[],  struct pie_rule *pr)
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

	r[15] |= (pr->meter_data >> 2) & 0x7f;
	r[16] |= (u32)(pr->meter_data & 0x3) << 30;
	r[16] |= (pr->mir_data & 0x3) << 3;
	r[16] |= (pr->ivid_act & 0x3) << 1;
	r[16] |= (pr->ivid_data >> 11) & 0x1;
	r[17] |= (u32)(pr->ivid_data & 0x7ff) << 21;
	r[17] |= (u32)(pr->ovid_act & 0x3) << 14;
	r[17] |= (u32)(pr->ovid_data & 0xfff) << 2;
	r[19] |= (u32)(pr->tagst_data & 0xf) << 27;
	r[19] |= (u32)(pr->nopri_data & 0x7) << 24;

	if (pr->phase == PHASE_VACL) {
		r[16] |= (u32)(pr->fwd_data & 0x7fff) << 6;
		r[20] |= pr->bypass_ibc_sc ? BIT(29) : 0;
		r[20] |= pr->bypass_igr_stp ? BIT(30) : 0;
		r[20] |= pr->bypass_all ? BIT(31) : 0;	/* the ingress filter of the VLAN */
	} else {
		r[16] |= (u32)(pr->fwd_data & 0xfff) << 9;
		r[20] |= pr->bypass_ibc_sc ? BIT(31) : 0;
	}

	return 0;
}

static int otto_pie_931x_rule_template(struct otto_dsa_priv *priv, const struct pie_rule *pr,
				       int block)
{
	/* RTL931x does not yet encode the ingress port in PIE rules. */
	if (pr->icmp_igmp_m && pr->spn_m)
		return -EOPNOTSUPP;

	return otto_pie_rule_template(priv, pr, block);
}

static int otto_pie_931x_init(struct otto_dsa_priv *priv)
{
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
	err = otto_pie_rule_del(priv, 0, priv->pie->n_blocks * PIE_BLOCK_SIZE - 1);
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

	return otto_pie_block_templates_init(priv);
}

static const u8 rtl931x_block_templates[][2] = {
	[0 ... 3] = { 0, 1 },
	[4 ... 7] = { 2, 3 },
	[8 ... 11] = { 0, 1 },
	[12 ... 15] = { 2, 3 },
};

const struct otto_pie_cfg otto_pie_931x_cfg = {
	.group_blocks = 1,
	.n_blocks = ARRAY_SIZE(rtl931x_block_templates),
	.tc_blocks = 8,
	.templates = rtl931x_fixed_templates[0],
	.n_fields = ARRAY_SIZE(rtl931x_fixed_templates[0]),
	.icmp_in_sport = true,
	.blk_tmplte_ctrl = RTL931X_PIE_BLK_TMPLTE_CTRL(0),
	.block_templates = rtl931x_block_templates[0],
	.block_n_templates = ARRAY_SIZE(rtl931x_block_templates[0]),
	.tmplte_bits = 4,
	.table = RTL9310_TBL_IACL,
	.entry_words = PIE_ENTRY_WORDS,
	.data_bit = 480,
	.mask_bit = 240,
	.blk_lookup_ctrl = RTL931X_PIE_BLK_LOOKUP_CTRL,
	.clr_ctrl = RTL931X_PIE_CLR_CTRL,
	.clr_to_shift = 13,

	.init = otto_pie_931x_init,
	.rule_template = otto_pie_931x_rule_template,
	.write_action = otto_pie_931x_write_action,
	.write_fixed_fields = otto_pie_931x_write_fixed_fields,
};
