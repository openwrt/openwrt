/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_L3SYNTH_H
#define _OTTO_L3SYNTH_H

#include <linux/types.h>

#define OTTO_L3SYNTH_FAMILIES	2	/* IPv4 and IPv6 */

struct fib_notifier_info;
struct otto_l3_ctrl;
struct otto_l3_route;

void otto_l3synth_init(struct otto_l3_ctrl *ctrl);
void otto_l3synth_stop(struct otto_l3_ctrl *ctrl);
int otto_l3synth_set(struct otto_l3_ctrl *ctrl, bool enabled);
void otto_l3synth_request(struct otto_l3_ctrl *ctrl);

/* All of these need resource_lock */
int otto_l3synth_purge(struct otto_l3_ctrl *ctrl);
bool otto_l3synth_make_room(struct otto_l3_ctrl *ctrl);
void otto_l3synth_parent_gone(struct otto_l3_ctrl *ctrl, struct otto_l3_route *parent);
int otto_l3synth_prefix_changed(struct otto_l3_ctrl *ctrl, struct fib_notifier_info *info);

#endif /* _OTTO_L3SYNTH_H */
