/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_LED_H
#define _OTTO_LED_H

#include <linux/types.h>

struct device_node;
struct otto_dsa_priv;

/* Ports with copper LEDs, with fiber LEDs, and with LEDs shared by both media */
struct otto_led_masks {
	u64 copper;
	u64 fiber;
	u64 combo;
};

struct otto_led_cfg {
	const char *compatible;
	u32 active_low;
	u8 clk_shift;
	u32 copr_sel;
	u8 debug_regs;
	u32 fib_sel;
	u32 glb_ctrl;
	u32 port_num;
	u32 set_ctrl;
	bool per_port_sets;
	bool split_masks;	/* a port counts as copper or fiber, not as both */
	bool validate_mode;
	bool wide_mask;

	void (*init)(struct otto_dsa_priv *priv, const struct device_node *node);
	void (*write_masks)(struct otto_dsa_priv *priv, const struct otto_led_masks *masks);
};

extern const struct otto_led_cfg otto_led_838x_cfg;
extern const struct otto_led_cfg otto_led_930x_cfg;
extern const struct otto_led_cfg otto_led_931x_cfg;

struct otto_led_port {
	u32 set;
	u32 set_fiber;
	int count;
};

struct device_node *otto_led_find_node(struct otto_dsa_priv *priv);
int otto_led_port_probe(struct otto_dsa_priv *priv, const struct device_node *node,
			const struct device_node *dn, unsigned int port);
void otto_led_init(struct otto_dsa_priv *priv);

#endif /* _OTTO_LED_H */
