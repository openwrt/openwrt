/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_FLOW_H__
#define __PPE_FLOW_H__

#include <linux/types.h>

#include "ppe_queue.h"

/* PPPoE sessions that the switch can tell apart */
#define PPE_SESSIONS		16

struct ethhdr;
struct flow_block_offload;
struct ppe;
struct seq_file;

int ppe_flow_init(struct ppe *ppe);
void ppe_flow_exit(struct ppe *ppe);
int ppe_flow_setup(struct ppe *ppe, struct flow_block_offload *f);
bool ppe_flow_wanted(struct ppe *ppe, u8 in, u8 out);
void ppe_flow_leave(struct ppe *ppe, u32 vsis);
void ppe_flow_drop(struct ppe *ppe, u8 ports);
void ppe_flow_lane_leave(struct ppe *ppe, u8 number);
void ppe_flow_keep(struct ppe *ppe, u8 in, u8 out);
void ppe_flow_reroute(struct ppe *ppe);
void ppe_flow_urge(struct ppe *ppe);
int ppe_flow_may(const struct ppe *ppe, const void *data, unsigned int len);
bool ppe_flow_routes(const struct ppe *ppe, const u8 *dest);
int ppe_flow_entered(struct ppe *ppe, unsigned int idx, unsigned int port,
		     const struct ethhdr *eth);
void ppe_flow_stray(struct ppe *ppe, unsigned int idx);
void ppe_flow_show(struct ppe *ppe, struct seq_file *s);
unsigned int ppe_flow_used(const struct ppe *ppe);
unsigned int ppe_flow_sessions(const struct ppe *ppe);

#endif
