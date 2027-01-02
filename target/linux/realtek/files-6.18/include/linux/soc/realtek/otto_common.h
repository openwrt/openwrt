/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_COMMON_H
#define _OTTO_COMMON_H

#define RTL839X_PIE_L3_FIRST	640

struct net_device;
struct sk_buff;

void otto_tc_sample_rx(struct net_device *conduit, int port, struct sk_buff *skb);

#endif /* _OTTO_COMMON_H */
