// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF21 DPNS access control lists: tc flower offload.
 *
 * The NPU has an ingress ACL (IACL) before the L2 and NAT lookups and an
 * egress ACL (EACL) after them, each a TCAM block of 16 lines. Every line
 * holds one rule here: a 576-bit key (MAC and IP addresses, ports, protocol,
 * VLAN, ingress/egress port) with a "don't care" mask, and the action of the
 * rule. The first matching line wins, so the rules of a block are kept in tc
 * priority order and the lines that change are rewritten in place.
 *
 * Filters on the clsact ingress of an Ethernet port go to the IACL, filters
 * on its egress to the EACL; both match that port. Drop and accept are
 * offloaded.
 */
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/etherdevice.h>
#include <linux/iopoll.h>
#include <linux/list.h>
#include <linux/math64.h>
#include <linux/netdevice.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>

#include "dpns.h"
#include "sf_dpns_se.h"
#include "sf_dpns_table.h"

/* TCAM access window */
#define SE_TCAM_OPT			0x19003c
#define  SE_TCAM_OPT_BUSY		BIT(31)
#define  SE_TCAM_OPT_WR			BIT(24)
#define  SE_TCAM_OPT_ID			GENMASK(22, 16)
#define  SE_TCAM_OPT_ADDR		GENMASK(4, 0)
#define SE_TCAM_WDATA(i)		(0x190040 + 4 * (i))
#define SE_TCAM_RDATA(i)		(0x190080 + 4 * (i))
/* period of the ACL rate limiters, in NPU clock cycles minus one */
#define SE_TCAM_SPL_TIMER		0x190010
#define SE_TCAM_CONFIG3			0x190014
#define  SE_TCAM_SPL_ZERO_LIMIT		BIT(0)
#define DPNS_TCAM_TIMEOUT_US		1000

/* a block has 9 request ids: 8 key slices of 9 bytes and the line mode */
#define TCAM_IACL			3
#define TCAM_EACL			4
#define TCAM_SLICE_ID(blk, s)		((blk) * 9 + (s))
#define TCAM_MODE_ID(blk)		((blk) * 9 + 8)
#define TCAM_SLICES			8
#define TCAM_SLICE_BYTES		9
#define TCAM_LINES			16
/* key mode 3 of table 1: the 576-bit key of ACL mode 7 */
#define TCAM_KMD_ACL_MODE7		(3 << 2 | 1)
/*
 * Rate limiters of the ACL rules: they pass a number of packets per period
 * of SE_TCAM_SPL_TIMER, whatever their size, and drop the others.
 */
#define TCAM_SPL_ID			72
#define TCAM_SPLS			32
#define TCAM_SPL_MAX			GENMASK(23, 0)
#define TCAM_SPL_PER_SEC		10	/* periods */

#define NPU_IACL_MPP_CFG0		0x02c000
#define  IACL_IPV6_EN			BIT(26)
#define  IACL_IPV4_EN			BIT(25)
#define  IACL_V6_MODE			GENMASK(24, 22)
#define  IACL_V4_MODE			GENMASK(21, 19)
#define NPU_IACL_MPP_CFG1		0x02c004
#define  IACL_IVPORTS			GENMASK(26, 0)
#define NPU_IACL_MPP_CFG2		0x02c008
#define  IACL_SPL_DROP_EN		BIT(10)
#define NPU_EACL_MPP_CFG0		0x030000
#define  EACL_IPV6_EN			BIT(24)
#define  EACL_IPV4_EN			BIT(23)
#define  EACL_V6_MODE			GENMASK(22, 20)
#define  EACL_V4_MODE			GENMASK(19, 17)
#define NPU_EACL_MPP_CFG1		0x030004
#define  EACL_SPL_DROP_EN		BIT(31)
#define  EACL_IVPORTS			GENMASK(26, 0)
#define NPU_EACL_MPP_CFG2		0x030008
#define  EACL_OVPORTS			GENMASK(26, 0)
#define DPNS_ACL_MODE7			7

/* rule (ACL mode 7): bit offset and width of each field */
#define ACL_WORDS			18
#define ACL_POLICY_OFS			0
#define ACL_POLICY_LEN			3
#define ACL_PKT_CTRL_OFS		3
#define ACL_PKT_CTRL_LEN		10
#define ACL_SMAC_OFS			31
#define ACL_SMAC_LEN			48
#define ACL_DMAC_OFS			79
#define ACL_DMAC_LEN			48
#define ACL_IVPORT_OFS			127
#define ACL_IVPORT_LEN			5
#define ACL_OVPORT_OFS			132
#define ACL_OVPORT_LEN			5
/* IPv4: 32 bits, IPv6: low then high 64 bits */
#define ACL_SIP_OFS			137
#define ACL_DIP_OFS			265
#define ACL_SPORT_OFS			393
#define ACL_SPORT_LEN			16
#define ACL_DPORT_OFS			409
#define ACL_DPORT_LEN			16
#define ACL_PROTO_OFS			425
#define ACL_PROTO_LEN			8
#define ACL_OVID_OFS			436
#define ACL_OVID_LEN			12

/* policy */
#define ACL_ACT_PASS			0
#define ACL_ACT_DROP			1
#define ACL_ACT_SPL			7	/* pass within the rate limiter */
/* pkt_ctrl of pass: the priority (TMU queue) of the packet */
#define ACL_CTRL_PRIO			GENMASK(8, 6)
#define ACL_CTRL_PRIO_EN		BIT(9)
/* pkt_ctrl of the rate limiter policy: its index */
#define ACL_CTRL_SPL			GENMASK(4, 0)

struct dpns_acl_rule {
	struct list_head node;
	unsigned long cookie;
	u32 prio;
	/* the key and the "don't care" bits of the line */
	u32 key[ACL_WORDS];
	u32 mask[ACL_WORDS];
	/* police action: packets per second, and its rate limiter or -1 */
	u64 rate;
	int spl;
};

/* what a TCAM line holds */
struct dpns_acl_line {
	u32 key[ACL_WORDS];
	u32 mask[ACL_WORDS];
	bool valid;
	bool unknown;			/* after a failed write */
};

struct dpns_acl_table {
	unsigned int block;		/* TCAM block */
	struct list_head rules;		/* in priority order */
	unsigned int count;
	unsigned int synced;		/* rules in the TCAM */
	struct dpns_acl_line line[TCAM_LINES];
};

struct dpns_acl {
	struct dpns_priv *priv;
	/* protects the tables and the TCAM window */
	struct mutex lock;
	struct dpns_acl_table table[2];	/* ingress, egress */
	struct list_head block_cb_list;
	DECLARE_BITMAP(spl_used, TCAM_SPLS);
};

/* the tc block of a port direction */
struct dpns_acl_block {
	struct dpns_acl *acl;
	unsigned int port;
	bool egress;
};

static int dpns_tcam_op(struct dpns_priv *priv, u32 op)
{
	u32 val;

	dpns_w32(priv, SE_TCAM_OPT, op);
	return readl_poll_timeout(priv->ioaddr + SE_TCAM_OPT, val,
				  !(val & SE_TCAM_OPT_BUSY), 1,
				  DPNS_TCAM_TIMEOUT_US);
}

/* write the 9-byte slices of @data at @addr of block @blk */
static int dpns_tcam_write(struct dpns_priv *priv, unsigned int blk,
			   unsigned int addr, const u32 *data)
{
	const u8 *p = (const u8 *)data;
	unsigned int s;
	int ret;

	for (s = 0; s < TCAM_SLICES; s++, p += TCAM_SLICE_BYTES) {
		dpns_w32(priv, SE_TCAM_WDATA(0), get_unaligned_le32(p));
		dpns_w32(priv, SE_TCAM_WDATA(1), get_unaligned_le32(p + 4));
		dpns_w32(priv, SE_TCAM_WDATA(2), p[8]);
		ret = dpns_tcam_op(priv, SE_TCAM_OPT_WR |
				   FIELD_PREP(SE_TCAM_OPT_ID, TCAM_SLICE_ID(blk, s)) |
				   FIELD_PREP(SE_TCAM_OPT_ADDR, addr));
		if (ret)
			return ret;
	}

	return 0;
}

/* set rate limiter @index to @packets per period */
static int dpns_tcam_spl_write(struct dpns_priv *priv, unsigned int index,
			       u32 packets)
{
	dpns_w32(priv, SE_TCAM_WDATA(0), packets);
	return dpns_tcam_op(priv, SE_TCAM_OPT_WR |
			    FIELD_PREP(SE_TCAM_OPT_ID, TCAM_SPL_ID) |
			    FIELD_PREP(SE_TCAM_OPT_ADDR, index));
}

/* a rate limiter for @rule, with the lock held */
static int dpns_acl_spl_get(struct dpns_acl *acl, struct dpns_acl_rule *rule,
			    struct netlink_ext_ack *extack)
{
	u64 packets = DIV_ROUND_UP_ULL(rule->rate, TCAM_SPL_PER_SEC);
	int index, ret;

	if (!rule->rate)
		return 0;
	if (packets > TCAM_SPL_MAX) {
		NL_SET_ERR_MSG_MOD(extack, "Police rate too high for the NPU");
		return -EOPNOTSUPP;
	}
	index = find_first_zero_bit(acl->spl_used, TCAM_SPLS);
	if (index == TCAM_SPLS) {
		NL_SET_ERR_MSG_MOD(extack, "No rate limiter left");
		return -ENOSPC;
	}
	ret = dpns_tcam_spl_write(acl->priv, index, packets);
	if (ret)
		return ret;

	__set_bit(index, acl->spl_used);
	rule->spl = index;
	DPNS_SET(rule->key, ACL_PKT_CTRL, FIELD_PREP(ACL_CTRL_SPL, index));
	return 0;
}

static void dpns_acl_spl_put(struct dpns_acl *acl, struct dpns_acl_rule *rule)
{
	if (rule->spl < 0)
		return;
	__clear_bit(rule->spl, acl->spl_used);
	rule->spl = -1;
}

static int dpns_acl_line_mode(struct dpns_priv *priv, unsigned int block,
			      unsigned int line, u32 mode)
{
	dpns_w32(priv, SE_TCAM_WDATA(0), mode);
	return dpns_tcam_op(priv, SE_TCAM_OPT_WR |
			    FIELD_PREP(SE_TCAM_OPT_ID, TCAM_MODE_ID(block)) |
			    FIELD_PREP(SE_TCAM_OPT_ADDR, line));
}

/* make line @index of @t hold @rule, or nothing; invalid while it changes */
static int dpns_acl_line_write(struct dpns_acl *acl, struct dpns_acl_table *t,
			       unsigned int index, const struct dpns_acl_rule *rule)
{
	struct dpns_acl_line *line = &t->line[index];
	struct dpns_priv *priv = acl->priv;
	int ret;

	if (!line->unknown && line->valid == !!rule &&
	    (!rule || (!memcmp(line->key, rule->key, sizeof(line->key)) &&
		       !memcmp(line->mask, rule->mask, sizeof(line->mask)))))
		return 0;

	line->unknown = true;
	/* line mode 0: the line takes part in no lookup */
	ret = dpns_acl_line_mode(priv, t->block, index, 0);
	if (ret)
		return ret;
	line->valid = false;
	if (rule) {
		ret = dpns_tcam_write(priv, t->block, 2 * index, rule->key);
		if (!ret)
			ret = dpns_tcam_write(priv, t->block, 2 * index + 1,
					      rule->mask);
		if (!ret)
			ret = dpns_acl_line_mode(priv, t->block, index,
						 TCAM_KMD_ACL_MODE7);
		if (ret)
			return ret;
		memcpy(line->key, rule->key, sizeof(line->key));
		memcpy(line->mask, rule->mask, sizeof(line->mask));
		line->valid = true;
	}
	line->unknown = false;

	return 0;
}

/*
 * Bring the TCAM block of @t up to date with its rules. Rules are either
 * added, which moves the rules after them down, or removed, which moves them
 * up. The changed lines are rewritten in place, from the last line up when
 * rules were added and from the top otherwise: a rule reaches its new line
 * before its old line changes, so the other rules stay in force, in order,
 * while the block is updated.
 */
static int dpns_acl_sync(struct dpns_acl *acl, struct dpns_acl_table *t)
{
	const struct dpns_acl_rule *rules[TCAM_LINES] = {};
	bool added = t->count > t->synced;
	struct dpns_acl_rule *rule;
	unsigned int n = 0, i;
	int ret;

	list_for_each_entry(rule, &t->rules, node)
		rules[n++] = rule;

	for (i = 0; i < TCAM_LINES; i++) {
		unsigned int line = added ? TCAM_LINES - 1 - i : i;

		ret = dpns_acl_line_write(acl, t, line, rules[line]);
		if (ret)
			return ret;
	}
	t->synced = n;

	return 0;
}

/* match @val under @mask: clear the "don't care" bits that matter */
static void dpns_acl_match(struct dpns_acl_rule *rule, unsigned int ofs,
			   unsigned int len, u64 val, u64 mask)
{
	u64 care = len == 64 ? mask : mask & GENMASK_ULL(len - 1, 0);
	u64 dont_care = dpns_field_get(rule->mask, ofs, len) & ~care;

	dpns_field_set(rule->key, ofs, len, val & care);
	dpns_field_set(rule->mask, ofs, len, dont_care);
}

static void dpns_acl_match_ip6(struct dpns_acl_rule *rule, unsigned int ofs,
			       const struct in6_addr *val,
			       const struct in6_addr *mask)
{
	dpns_acl_match(rule, ofs, 64, get_unaligned_be64(&val->s6_addr[8]),
		       get_unaligned_be64(&mask->s6_addr[8]));
	dpns_acl_match(rule, ofs + 64, 64, get_unaligned_be64(&val->s6_addr[0]),
		       get_unaligned_be64(&mask->s6_addr[0]));
}

/* does @val under @mask require a non-zero bit in the upper 64 bits? */
static bool dpns_acl_ip6_prefix(const struct in6_addr *val,
				const struct in6_addr *mask)
{
	return get_unaligned_be64(&val->s6_addr[0]) &
	       get_unaligned_be64(&mask->s6_addr[0]);
}

static int dpns_acl_parse_match(struct flow_cls_offload *f,
				struct dpns_acl_rule *rule,
				struct netlink_ext_ack *extack)
{
	struct flow_rule *fr = flow_cls_offload_flow_rule(f);
	struct flow_dissector *d = fr->match.dissector;
	bool v6_prefix = false;
	u16 n_proto = 0, addr_type = 0;

	if (d->used_keys & ~(BIT_ULL(FLOW_DISSECTOR_KEY_CONTROL) |
			     BIT_ULL(FLOW_DISSECTOR_KEY_BASIC) |
			     BIT_ULL(FLOW_DISSECTOR_KEY_ETH_ADDRS) |
			     BIT_ULL(FLOW_DISSECTOR_KEY_VLAN) |
			     BIT_ULL(FLOW_DISSECTOR_KEY_IPV4_ADDRS) |
			     BIT_ULL(FLOW_DISSECTOR_KEY_IPV6_ADDRS) |
			     BIT_ULL(FLOW_DISSECTOR_KEY_PORTS))) {
		NL_SET_ERR_MSG_MOD(extack, "Unsupported match keys");
		return -EOPNOTSUPP;
	}

	if (flow_rule_match_key(fr, FLOW_DISSECTOR_KEY_CONTROL)) {
		struct flow_match_control m;

		flow_rule_match_control(fr, &m);
		if (m.mask->flags) {
			NL_SET_ERR_MSG_MOD(extack, "Fragment flags not supported");
			return -EOPNOTSUPP;
		}
		/*
		 * flower keeps both kinds of addresses in one place, so an
		 * IPv6 source address also sets the IPv4 key
		 */
		addr_type = m.key->addr_type;
	}

	if (flow_rule_match_key(fr, FLOW_DISSECTOR_KEY_BASIC)) {
		struct flow_match_basic m;

		flow_rule_match_basic(fr, &m);
		n_proto = ntohs(m.key->n_proto) & ntohs(m.mask->n_proto);
		/* the ACL only looks up IP packets */
		if (n_proto && n_proto != ETH_P_IP && n_proto != ETH_P_IPV6) {
			NL_SET_ERR_MSG_MOD(extack, "Only IPv4 and IPv6 rules");
			return -EOPNOTSUPP;
		}
		/*
		 * Lines match IPv4 and IPv6 packets alike. The upper 64 bits of
		 * the address fields of IPv4 packets are zero, which no IPv6
		 * address in use has: IPv4 rules require them to be zero, IPv6
		 * rules need an address prefix (checked below).
		 */
		if (n_proto == ETH_P_IP) {
			dpns_acl_match(rule, ACL_SIP_OFS + 64, 64, 0, ~0ULL);
			dpns_acl_match(rule, ACL_DIP_OFS + 64, 64, 0, ~0ULL);
		}
		if (m.mask->ip_proto)
			dpns_acl_match(rule, ACL_PROTO_OFS, ACL_PROTO_LEN,
				       m.key->ip_proto, m.mask->ip_proto);
	}

	if (flow_rule_match_key(fr, FLOW_DISSECTOR_KEY_ETH_ADDRS)) {
		struct flow_match_eth_addrs m;

		flow_rule_match_eth_addrs(fr, &m);
		dpns_acl_match(rule, ACL_SMAC_OFS, ACL_SMAC_LEN,
			       ether_addr_to_u64(m.key->src),
			       ether_addr_to_u64(m.mask->src));
		dpns_acl_match(rule, ACL_DMAC_OFS, ACL_DMAC_LEN,
			       ether_addr_to_u64(m.key->dst),
			       ether_addr_to_u64(m.mask->dst));
	}

	if (flow_rule_match_key(fr, FLOW_DISSECTOR_KEY_VLAN)) {
		struct flow_match_vlan m;

		flow_rule_match_vlan(fr, &m);
		if (m.mask->vlan_priority || m.mask->vlan_tpid) {
			NL_SET_ERR_MSG_MOD(extack, "Only the VLAN id can be matched");
			return -EOPNOTSUPP;
		}
		dpns_acl_match(rule, ACL_OVID_OFS, ACL_OVID_LEN,
			       m.key->vlan_id, m.mask->vlan_id);
	}

	if (addr_type == FLOW_DISSECTOR_KEY_IPV4_ADDRS &&
	    flow_rule_match_key(fr, FLOW_DISSECTOR_KEY_IPV4_ADDRS)) {
		struct flow_match_ipv4_addrs m;

		if (n_proto != ETH_P_IP) {
			NL_SET_ERR_MSG_MOD(extack, "IPv4 addresses need protocol ip");
			return -EOPNOTSUPP;
		}
		flow_rule_match_ipv4_addrs(fr, &m);
		dpns_acl_match(rule, ACL_SIP_OFS, 32, ntohl(m.key->src),
			       ntohl(m.mask->src));
		dpns_acl_match(rule, ACL_DIP_OFS, 32, ntohl(m.key->dst),
			       ntohl(m.mask->dst));
	}

	if (addr_type == FLOW_DISSECTOR_KEY_IPV6_ADDRS &&
	    flow_rule_match_key(fr, FLOW_DISSECTOR_KEY_IPV6_ADDRS)) {
		struct flow_match_ipv6_addrs m;

		if (n_proto != ETH_P_IPV6) {
			NL_SET_ERR_MSG_MOD(extack, "IPv6 addresses need protocol ipv6");
			return -EOPNOTSUPP;
		}
		flow_rule_match_ipv6_addrs(fr, &m);
		dpns_acl_match_ip6(rule, ACL_SIP_OFS, &m.key->src, &m.mask->src);
		dpns_acl_match_ip6(rule, ACL_DIP_OFS, &m.key->dst, &m.mask->dst);
		v6_prefix = dpns_acl_ip6_prefix(&m.key->src, &m.mask->src) ||
			    dpns_acl_ip6_prefix(&m.key->dst, &m.mask->dst);
	}
	if (n_proto == ETH_P_IPV6 && !v6_prefix) {
		NL_SET_ERR_MSG_MOD(extack, "IPv6 rules need an address prefix");
		return -EOPNOTSUPP;
	}

	if (flow_rule_match_key(fr, FLOW_DISSECTOR_KEY_PORTS)) {
		struct flow_match_ports m;

		flow_rule_match_ports(fr, &m);
		dpns_acl_match(rule, ACL_SPORT_OFS, ACL_SPORT_LEN,
			       ntohs(m.key->src), ntohs(m.mask->src));
		dpns_acl_match(rule, ACL_DPORT_OFS, ACL_DPORT_LEN,
			       ntohs(m.key->dst), ntohs(m.mask->dst));
	}

	return 0;
}

static int dpns_acl_parse_action(struct flow_cls_offload *f,
				 struct dpns_acl_rule *rule,
				 struct netlink_ext_ack *extack)
{
	struct flow_rule *fr = flow_cls_offload_flow_rule(f);
	const struct flow_action_entry *act;
	u32 policy = ACL_ACT_PASS, ctrl = 0;
	int i;

	if (!flow_action_basic_hw_stats_check(&fr->action, extack))
		return -EOPNOTSUPP;

	/*
	 * The TCAM can also send packets to the host, redirect and mirror
	 * them, but only packets the NPU forwards itself: the packets it
	 * hands to the host (the first ones of every connection) are lost.
	 * These actions stay in software.
	 */
	flow_action_for_each(i, act, &fr->action) {
		switch (act->id) {
		case FLOW_ACTION_ACCEPT:
			break;
		case FLOW_ACTION_DROP:
			policy = ACL_ACT_DROP;
			break;
		case FLOW_ACTION_PRIORITY:
			if (act->priority > FIELD_MAX(ACL_CTRL_PRIO)) {
				NL_SET_ERR_MSG_MOD(extack, "Priority 0-7 only");
				return -EOPNOTSUPP;
			}
			ctrl = FIELD_PREP(ACL_CTRL_PRIO, act->priority) |
			       ACL_CTRL_PRIO_EN;
			break;
		case FLOW_ACTION_POLICE:
			/* the NPU counts packets, not bytes */
			if (act->police.rate_bytes_ps ||
			    act->police.rate_pkt_ps < TCAM_SPL_PER_SEC ||
			    act->police.exceed.act_id != FLOW_ACTION_DROP ||
			    (act->police.notexceed.act_id != FLOW_ACTION_PIPE &&
			     act->police.notexceed.act_id != FLOW_ACTION_ACCEPT)) {
				NL_SET_ERR_MSG_MOD(extack, "Police: packet rate, drop the excess");
				return -EOPNOTSUPP;
			}
			policy = ACL_ACT_SPL;
			rule->rate = act->police.rate_pkt_ps;
			break;
		default:
			NL_SET_ERR_MSG_MOD(extack, "Action not offloaded");
			return -EOPNOTSUPP;
		}
	}
	if (ctrl && policy != ACL_ACT_PASS) {
		NL_SET_ERR_MSG_MOD(extack, "Priority only for passed packets");
		return -EOPNOTSUPP;
	}

	DPNS_SET(rule->key, ACL_POLICY, policy);
	DPNS_SET(rule->key, ACL_PKT_CTRL, ctrl);
	return 0;
}

static struct dpns_acl_rule *dpns_acl_find(struct dpns_acl_table *t,
					   unsigned long cookie)
{
	struct dpns_acl_rule *rule;

	list_for_each_entry(rule, &t->rules, node)
		if (rule->cookie == cookie)
			return rule;

	return NULL;
}

static int dpns_acl_replace(struct dpns_acl_block *ab,
			    struct flow_cls_offload *f)
{
	struct dpns_acl_table *t = &ab->acl->table[ab->egress];
	struct netlink_ext_ack *extack = f->common.extack;
	struct dpns_acl_rule *rule, *pos;
	int ret;

	if (f->common.chain_index) {
		NL_SET_ERR_MSG_MOD(extack, "Only chain 0");
		return -EOPNOTSUPP;
	}

	rule = kzalloc(sizeof(*rule), GFP_KERNEL);
	if (!rule)
		return -ENOMEM;
	rule->cookie = f->cookie;
	rule->prio = f->common.prio;
	rule->spl = -1;
	memset(rule->mask, 0xff, sizeof(rule->mask));
	/* the port of the block */
	if (ab->egress)
		dpns_acl_match(rule, ACL_OVPORT_OFS, ACL_OVPORT_LEN, ab->port, ~0ULL);
	else
		dpns_acl_match(rule, ACL_IVPORT_OFS, ACL_IVPORT_LEN, ab->port, ~0ULL);

	ret = dpns_acl_parse_match(f, rule, extack);
	if (!ret)
		ret = dpns_acl_parse_action(f, rule, extack);
	if (ret)
		goto err_free;

	mutex_lock(&ab->acl->lock);
	if (dpns_acl_find(t, f->cookie)) {
		ret = -EEXIST;
		goto err_unlock;
	}
	if (t->count == TCAM_LINES) {
		NL_SET_ERR_MSG_MOD(extack, "ACL table full");
		ret = -ENOSPC;
		goto err_unlock;
	}
	ret = dpns_acl_spl_get(ab->acl, rule, extack);
	if (ret)
		goto err_unlock;

	/* after the rules of the same or a higher priority (lower number) */
	list_for_each_entry(pos, &t->rules, node)
		if (pos->prio > rule->prio)
			break;
	list_add_tail(&rule->node, &pos->node);
	t->count++;

	ret = dpns_acl_sync(ab->acl, t);
	if (ret) {
		list_del(&rule->node);
		t->count--;
		dpns_acl_sync(ab->acl, t);
		dpns_acl_spl_put(ab->acl, rule);
		goto err_unlock;
	}
	mutex_unlock(&ab->acl->lock);
	return 0;

err_unlock:
	mutex_unlock(&ab->acl->lock);
err_free:
	kfree(rule);
	return ret;
}

static int dpns_acl_destroy(struct dpns_acl_block *ab,
			    struct flow_cls_offload *f)
{
	struct dpns_acl_table *t = &ab->acl->table[ab->egress];
	struct dpns_acl_rule *rule;

	mutex_lock(&ab->acl->lock);
	rule = dpns_acl_find(t, f->cookie);
	if (rule) {
		list_del(&rule->node);
		t->count--;
		dpns_acl_sync(ab->acl, t);
		dpns_acl_spl_put(ab->acl, rule);
		kfree(rule);
	}
	mutex_unlock(&ab->acl->lock);

	return rule ? 0 : -ENOENT;
}

static int dpns_acl_cb(enum tc_setup_type type, void *type_data, void *cb_priv)
{
	struct dpns_acl_block *ab = cb_priv;
	struct flow_cls_offload *f = type_data;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	switch (f->command) {
	case FLOW_CLS_REPLACE:
		return dpns_acl_replace(ab, f);
	case FLOW_CLS_DESTROY:
		return dpns_acl_destroy(ab, f);
	case FLOW_CLS_STATS:
		/* no counters per line */
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/* the filters of a block that goes away without destroying them */
static void dpns_acl_block_release(void *cb_priv)
{
	struct dpns_acl_block *ab = cb_priv;
	struct dpns_acl_table *t = &ab->acl->table[ab->egress];
	struct dpns_acl_rule *rule, *tmp;
	bool changed = false;
	u32 port;

	mutex_lock(&ab->acl->lock);
	list_for_each_entry_safe(rule, tmp, &t->rules, node) {
		port = dpns_field_get(rule->key, ab->egress ? ACL_OVPORT_OFS :
				      ACL_IVPORT_OFS, ACL_IVPORT_LEN);
		if (port != ab->port)
			continue;
		list_del(&rule->node);
		t->count--;
		dpns_acl_spl_put(ab->acl, rule);
		kfree(rule);
		changed = true;
	}
	if (changed)
		dpns_acl_sync(ab->acl, t);
	mutex_unlock(&ab->acl->lock);
	kfree(ab);
}

static int dpns_acl_setup_block(struct dpns_acl *acl, struct net_device *dev,
				struct Qdisc *sch, struct flow_block_offload *f,
				void *data, void (*cleanup)(struct flow_block_cb *))
{
	struct flow_block_cb *block_cb;
	struct dpns_acl_block *ab;
	int port = dpns_port_id(dev);
	bool egress;

	if (port < 0 || f->block_shared)
		return -EOPNOTSUPP;
	if (f->binder_type == FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		egress = false;
	else if (f->binder_type == FLOW_BLOCK_BINDER_TYPE_CLSACT_EGRESS)
		egress = true;
	else
		return -EOPNOTSUPP;

	f->driver_block_list = &acl->block_cb_list;
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		ab = kzalloc(sizeof(*ab), GFP_KERNEL);
		if (!ab)
			return -ENOMEM;
		ab->acl = acl;
		ab->port = port;
		ab->egress = egress;
		block_cb = flow_indr_block_cb_alloc(dpns_acl_cb, ab, ab,
						    dpns_acl_block_release, f,
						    dev, sch, data, acl, cleanup);
		if (IS_ERR(block_cb)) {
			kfree(ab);
			return PTR_ERR(block_cb);
		}
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list, &acl->block_cb_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		list_for_each_entry(block_cb, &acl->block_cb_list, driver_list) {
			ab = block_cb->cb_priv;
			if (block_cb->cb == dpns_acl_cb && ab->port == port &&
			    ab->egress == egress) {
				flow_indr_block_cb_remove(block_cb, f);
				list_del(&block_cb->driver_list);
				return 0;
			}
		}
		return -ENOENT;
	default:
		return -EOPNOTSUPP;
	}
}

static int dpns_acl_setup_indr(struct net_device *dev, struct Qdisc *sch,
			       void *cb_priv, enum tc_setup_type type,
			       void *type_data, void *data,
			       void (*cleanup)(struct flow_block_cb *))
{
	if (type != TC_SETUP_BLOCK || !dev)
		return -EOPNOTSUPP;

	return dpns_acl_setup_block(cb_priv, dev, sch, type_data, data, cleanup);
}

static void dpns_acl_hw_init(struct dpns_priv *priv)
{
	/* mode 7 keys for both IP versions, all ports */
	dpns_rmw(priv, NPU_IACL_MPP_CFG0, IACL_V6_MODE | IACL_V4_MODE,
		 IACL_IPV6_EN | IACL_IPV4_EN |
		 FIELD_PREP(IACL_V6_MODE, DPNS_ACL_MODE7) |
		 FIELD_PREP(IACL_V4_MODE, DPNS_ACL_MODE7));
	dpns_rmw(priv, NPU_IACL_MPP_CFG1, 0, IACL_IVPORTS);
	dpns_w32(priv, NPU_IACL_MPP_CFG2, IACL_SPL_DROP_EN);
	dpns_rmw(priv, NPU_EACL_MPP_CFG0, EACL_V6_MODE | EACL_V4_MODE,
		 EACL_IPV6_EN | EACL_IPV4_EN |
		 FIELD_PREP(EACL_V6_MODE, DPNS_ACL_MODE7) |
		 FIELD_PREP(EACL_V4_MODE, DPNS_ACL_MODE7));
	dpns_w32(priv, NPU_EACL_MPP_CFG1, EACL_SPL_DROP_EN | EACL_IVPORTS);
	dpns_w32(priv, NPU_EACL_MPP_CFG2, EACL_OVPORTS);
	dpns_rmw(priv, SE_TCAM_CONFIG3, 0, SE_TCAM_SPL_ZERO_LIMIT);
	dpns_w32(priv, SE_TCAM_SPL_TIMER,
		 clk_get_rate(priv->clk) / TCAM_SPL_PER_SEC - 1);
}

/* read the 9-byte slices at @addr of block @blk */
static int dpns_tcam_read(struct dpns_priv *priv, unsigned int blk,
			  unsigned int addr, u32 *data)
{
	u8 *p = (u8 *)data;
	unsigned int s;
	int ret;

	for (s = 0; s < TCAM_SLICES; s++, p += TCAM_SLICE_BYTES) {
		ret = dpns_tcam_op(priv, FIELD_PREP(SE_TCAM_OPT_ID, TCAM_SLICE_ID(blk, s)) |
				   FIELD_PREP(SE_TCAM_OPT_ADDR, addr));
		if (ret)
			return ret;
		put_unaligned_le32(dpns_r32(priv, SE_TCAM_RDATA(0)), p);
		put_unaligned_le32(dpns_r32(priv, SE_TCAM_RDATA(1)), p + 4);
		p[8] = dpns_r32(priv, SE_TCAM_RDATA(2));
	}

	return 0;
}

/* debugfs: the valid lines of both TCAM blocks, as the hardware has them */
void dpns_acl_show(struct dpns_priv *priv, struct seq_file *s)
{
	struct dpns_acl *acl = priv->acl;
	u32 key[ACL_WORDS], mask[ACL_WORDS], mode;
	unsigned int t, line, i;

	if (!acl)
		return;

	mutex_lock(&acl->lock);
	for (t = 0; t < ARRAY_SIZE(acl->table); t++) {
		for (line = 0; line < TCAM_LINES; line++) {
			if (dpns_tcam_op(priv, FIELD_PREP(SE_TCAM_OPT_ID,
							  TCAM_MODE_ID(acl->table[t].block)) |
					 FIELD_PREP(SE_TCAM_OPT_ADDR, line)))
				goto out;
			mode = dpns_r32(priv, SE_TCAM_RDATA(0));
			if (!mode)
				continue;
			if (dpns_tcam_read(priv, acl->table[t].block, 2 * line, key) ||
			    dpns_tcam_read(priv, acl->table[t].block, 2 * line + 1, mask))
				goto out;
			seq_printf(s, "%s line %u mode %#x\n key ", t ? "eacl" : "iacl",
				   line, mode);
			for (i = 0; i < ACL_WORDS; i++)
				seq_printf(s, "%08x ", key[i]);
			seq_puts(s, "\n mask ");
			for (i = 0; i < ACL_WORDS; i++)
				seq_printf(s, "%08x ", mask[i]);
			seq_puts(s, "\n");
		}
	}
out:
	mutex_unlock(&acl->lock);
}

int dpns_acl_init(struct dpns_priv *priv)
{
	struct dpns_acl *acl;
	unsigned int i;
	int ret;

	acl = devm_kzalloc(priv->dev, sizeof(*acl), GFP_KERNEL);
	if (!acl)
		return -ENOMEM;
	acl->priv = priv;
	ret = devm_mutex_init(priv->dev, &acl->lock);
	if (ret)
		return ret;
	INIT_LIST_HEAD(&acl->block_cb_list);
	for (i = 0; i < ARRAY_SIZE(acl->table); i++)
		INIT_LIST_HEAD(&acl->table[i].rules);
	acl->table[0].block = TCAM_IACL;
	acl->table[1].block = TCAM_EACL;
	priv->acl = acl;

	dpns_acl_hw_init(priv);

	ret = flow_indr_dev_register(dpns_acl_setup_indr, acl);
	if (ret)
		priv->acl = NULL;
	return ret;
}

void dpns_acl_exit(struct dpns_priv *priv)
{
	struct dpns_acl *acl = priv->acl;

	if (!acl)
		return;

	/* unbinds all blocks, which removes their rules */
	flow_indr_dev_unregister(dpns_acl_setup_indr, acl,
				 dpns_acl_block_release);
	priv->acl = NULL;
}
