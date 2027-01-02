/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_TC_H__
#define __PPE_TC_H__

#include <linux/netdevice.h>
#include <net/inet_ecn.h>

#include "ppe_shape.h"

struct ethtool_rxnfc;
struct flow_action_entry;
struct flow_cls_offload;
struct netlink_ext_ack;
struct ppe;
struct ppe_port;
struct ppe_sampler;
struct tc_cls_matchall_offload;

int ppe_tc_init(struct ppe *ppe);
void ppe_tc_exit(struct ppe *ppe);
int ppe_tc_setup(struct ppe *ppe, enum ppe_shape_dir dir, struct ppe_port *port,
		 enum tc_setup_type type, void *data);
void ppe_tc_flows(struct ppe *ppe);
bool ppe_tc_mtu(const struct ppe_port *port, int mtu);
netdev_features_t ppe_tc_fix_features(const struct ppe_port *port,
				      netdev_features_t features);
void ppe_tc_features(struct ppe *ppe, enum ppe_shape_dir dir,
		     struct ppe_port *port, netdev_features_t changed,
		     netdev_features_t features);

/* ppe_qdisc.c */

int ppe_qdisc_init(struct ppe_port *port);
int ppe_qdisc_setup(struct ppe_port *port, enum tc_setup_type type, void *data);
bool ppe_qdisc_apply(struct ppe_port *port, u32 root);
void ppe_qdisc_stop(struct ppe_port *port);
void ppe_qdisc_forget(struct ppe_port *port, bool root);

/* ppe_rule.c */

/* A rule that writes the DSCP is in the classifier once for each value of the ECN bits. */
#define PPE_RULE_COPIES		(INET_ECN_MASK + 1)

int ppe_rule_init(struct ppe *ppe);
void ppe_rule_exit(struct ppe *ppe);
int ppe_rule_flower(struct ppe_port *port, struct flow_cls_offload *f);
int ppe_rule_matchall(struct ppe_port *port, struct tc_cls_matchall_offload *f,
		      bool out);
bool ppe_rule_any(const struct ppe_port *port);
u8 ppe_rule_classes(const struct ppe *ppe);
void ppe_rule_dscp_prio(struct ppe *ppe, u8 dscp);
void ppe_rule_fold(struct ppe *ppe);
int ppe_rule_set_rxnfc(struct ppe_port *port, const struct ethtool_rxnfc *nfc);
int ppe_rule_get_rxnfc(struct ppe_port *port, struct ethtool_rxnfc *nfc,
		       u32 *locs);

/* ppe_sample.c */

#if IS_ENABLED(CONFIG_PSAMPLE)
struct ppe_sampler *ppe_sample_new(const struct ppe_port *port, bool out,
				   const struct flow_action_entry *e,
				   struct netlink_ext_ack *extack);
void ppe_sample_start(struct ppe_sampler *s, const u16 *at, unsigned int n);
void ppe_sample_end(struct ppe_sampler *s);
void ppe_sample_rx(struct ppe *ppe, unsigned int port, bool out,
		   struct sk_buff *skb);
#else
static inline struct ppe_sampler *
ppe_sample_new(const struct ppe_port *port, bool out,
	       const struct flow_action_entry *e, struct netlink_ext_ack *extack)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static inline void ppe_sample_start(struct ppe_sampler *s, const u16 *at,
				    unsigned int n)
{
}

static inline void ppe_sample_end(struct ppe_sampler *s)
{
}

static inline void ppe_sample_rx(struct ppe *ppe, unsigned int port, bool out,
				 struct sk_buff *skb)
{
	dev_kfree_skb_any(skb);
}
#endif

/* ppe_in.c */

struct net_device *ppe_in_create(struct ppe *ppe);
void ppe_in_attach(struct net_device *dev, struct ppe_port *port);
void ppe_in_take(struct net_device *dev, struct sk_buff *skb);

#endif
