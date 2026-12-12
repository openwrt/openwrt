/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_STORM_H
#define _OTTO_STORM_H

#include <linux/types.h>

struct otto_dsa_priv;

void otto_storm_930x_init(struct otto_dsa_priv *priv);
int otto_storm_930x_bcast_set(struct otto_dsa_priv *priv, int port, u32 rate, u32 burst);

#endif /* _OTTO_STORM_H */
