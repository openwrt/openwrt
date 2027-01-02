// SPDX-License-Identifier: GPL-2.0-only
/* IPQ4019 ESS native activity sources for the shared LED controller. */

#include <linux/bitfield.h>
#include <linux/leds.h>
#include <linux/leds-ipq.h>
#include <linux/netdevice.h>
#include <linux/regmap.h>
#include <linux/spinlock.h>
#include <net/dsa.h>

#include "qca8k.h"
#include "qca8k-ipq4019-leds.h"

#define IPQ4019_LED_FIRST_SELECTOR	4

struct ipq4019_led_bank {
	u32 pattern;
	unsigned int users;
};

struct ipq4019_led_sources {
	struct qca8k_priv *priv;
	spinlock_t lock;
	struct ipq4019_led_bank banks[2][QCA8K_LED_PORT_COUNT];
};

static int ipq4019_led_parse_rules(unsigned long rules, u32 *pattern)
{
	unsigned long supported = BIT(TRIGGER_NETDEV_LINK) |
		BIT(TRIGGER_NETDEV_LINK_10) | BIT(TRIGGER_NETDEV_LINK_100) |
		BIT(TRIGGER_NETDEV_LINK_1000) | BIT(TRIGGER_NETDEV_TX) |
		BIT(TRIGGER_NETDEV_RX);
	u32 val = QCA8K_LED_BLINK_4HZ;

	if (rules & ~supported)
		return -EOPNOTSUPP;
	if (rules & BIT(TRIGGER_NETDEV_LINK))
		val |= QCA8K_LED_LINK_10M_EN_MASK | QCA8K_LED_LINK_100M_EN_MASK |
		       QCA8K_LED_LINK_1000M_EN_MASK;
	if (rules & BIT(TRIGGER_NETDEV_LINK_10))
		val |= QCA8K_LED_LINK_10M_EN_MASK;
	if (rules & BIT(TRIGGER_NETDEV_LINK_100))
		val |= QCA8K_LED_LINK_100M_EN_MASK;
	if (rules & BIT(TRIGGER_NETDEV_LINK_1000))
		val |= QCA8K_LED_LINK_1000M_EN_MASK;
	if (rules & BIT(TRIGGER_NETDEV_TX))
		val |= QCA8K_LED_TX_BLINK_MASK;
	if (rules & BIT(TRIGGER_NETDEV_RX))
		val |= QCA8K_LED_RX_BLINK_MASK;
	*pattern = val;
	return 0;
}

static void ipq4019_led_mode_reg(unsigned int port, unsigned int index,
			       u32 *reg, unsigned int *shift)
{
	unsigned int phy = port - 1;

	if (phy == 0 || phy == 4) {
		*reg = QCA8K_LED_CTRL_REG(index);
		*shift = (phy == 4 ? 16 : 0) + QCA8K_LED_PATTERN_EN_SHIFT;
	} else {
		*reg = QCA8K_LED_CTRL3_REG;
		*shift = QCA8K_LED_PHY123_PATTERN_EN_SHIFT(phy, index);
	}
}

static int ipq4019_led_set_mode(struct ipq4019_led_sources *controller,
				unsigned int port, unsigned int index, u32 mode)
{
	unsigned int shift;
	u32 reg;

	ipq4019_led_mode_reg(port, index, &reg, &shift);
	return regmap_update_bits(controller->priv->regmap, reg, 3U << shift,
				 mode << shift);
}

static struct device *ipq4019_led_get_device(void *data, u32 port)
{
	struct ipq4019_led_sources *controller = data;
	struct dsa_port *dp;

	if (port < 1 || port > 5)
		return NULL;
	dp = dsa_to_port(controller->priv->ds, port);
	if (!dp || !dsa_port_is_user(dp) || !dp->user)
		return NULL;
	return &dp->user->dev;
}

static void ipq4019_led_release(void *data, u32 selector)
{
	struct ipq4019_led_sources *controller = data;
	unsigned int offset = selector - IPQ4019_LED_FIRST_SELECTOR;
	unsigned int port = 1 + offset / QCA8K_LED_PORT_COUNT;
	unsigned int index = offset % QCA8K_LED_PORT_COUNT;
	struct ipq4019_led_bank *bank = &controller->banks[port == 5][index];

	guard(spinlock_irqsave)(&controller->lock);
	if (WARN_ON_ONCE(!bank->users))
		return;
	bank->users--;
}

static int ipq4019_led_bank_index(struct ipq4019_led_bank *banks, u32 pattern,
				  int current_index)
{
	int free = -1, i;

	for (i = 0; i < QCA8K_LED_PORT_COUNT; i++) {
		if (banks[i].users && banks[i].pattern == pattern)
			return i;
		if (free < 0 && (!banks[i].users || (i == current_index && banks[i].users == 1)))
			free = i;
	}
	return free;
}

static int ipq4019_led_select(void *data, u32 port, unsigned long rules,
			      int current_selector, bool claim)
{
	struct ipq4019_led_sources *controller = data;
	struct ipq4019_led_bank *banks, *bank;
	unsigned int rule_shift = port == 5 ? 16 : 0;
	u32 pattern;
	int current_index = -1, index, selector, ret;

	ret = ipq4019_led_parse_rules(rules, &pattern);
	if (ret)
		return ret;
	if (current_selector >= 0)
		current_index = (current_selector - IPQ4019_LED_FIRST_SELECTOR) %
				QCA8K_LED_PORT_COUNT;

	/* The switch LED registers use the fast-I/O MMIO regmap. */
	guard(spinlock_irqsave)(&controller->lock);
	/* Ports 1..4 share three rule fields. Port 5 has three of its own. */
	banks = controller->banks[port == 5];
	index = ipq4019_led_bank_index(banks, pattern, current_index);
	if (index < 0)
		return -EOPNOTSUPP;
	selector = IPQ4019_LED_FIRST_SELECTOR + (port - 1) * QCA8K_LED_PORT_COUNT + index;
	if (!claim)
		return selector;

	bank = &banks[index];
	if (!bank->users) {
		ret = ipq4019_led_set_mode(controller, port, index, QCA8K_LED_ALWAYS_OFF);
		if (ret)
			return ret;
		ret = regmap_update_bits(controller->priv->regmap, QCA8K_LED_CTRL_REG(index),
					 QCA8K_LED_RULE_MASK << rule_shift, pattern << rule_shift);
		if (ret)
			return ret;
	}
	/* Existing users must keep their rule and never see a forced-off pulse. */
	ret = ipq4019_led_set_mode(controller, port, index, QCA8K_LED_RULE_CONTROLLED);
	if (ret)
		return ret;

	bank->pattern = pattern;
	bank->users++;
	return selector;
}

static const struct ipq_ledc_provider_ops ipq4019_led_ops = {
	.trigger = "netdev",
	.get_device = ipq4019_led_get_device,
	.select = ipq4019_led_select,
	.release = ipq4019_led_release,
};

int qca8k_ipq4019_setup_leds(struct qca8k_priv *priv)
{
	struct ipq4019_led_sources *controller;

	controller = devm_kzalloc(priv->dev, sizeof(*controller), GFP_KERNEL);
	if (!controller)
		return -ENOMEM;
	controller->priv = priv;
	spin_lock_init(&controller->lock);
	return devm_ipq_ledc_register_provider(priv->dev, &ipq4019_led_ops, controller);
}
