/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _QCA8K_IPQ4019_LEDS_H
#define _QCA8K_IPQ4019_LEDS_H

struct qca8k_priv;

#ifdef CONFIG_NET_DSA_QCA8K_IPQ4019_LEDS_SUPPORT
int qca8k_ipq4019_setup_leds(struct qca8k_priv *priv);
#else
static inline int qca8k_ipq4019_setup_leds(struct qca8k_priv *priv)
{
	return 0;
}
#endif

#endif
