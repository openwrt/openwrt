/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_MROUTE_H__
#define __PPE_MROUTE_H__

#include <linux/types.h>

struct ppe;
struct sk_buff;

int ppe_mroute_init(struct ppe *ppe);
void ppe_mroute_exit(struct ppe *ppe);
void ppe_mroute_forget(struct ppe *ppe);
u8 ppe_mroute_turn(struct ppe *ppe, void **data, unsigned int *len,
		   const __le32 *ph, u64 status);
bool ppe_mroute_rx(struct ppe *ppe, struct sk_buff *skb, u8 number, u8 code);
bool ppe_mroute_tx(struct ppe *ppe, struct sk_buff *skb);

#endif
