// SPDX-License-Identifier: GPL-2.0-only

#include <linux/of.h>
#include <linux/regmap.h>

#include "otto_dsa.h"
#include "otto_led.h"

#define OTTO_LED_SETS		4
#define OTTO_LEDS_PER_SET	4

#define RTL838X_LED_DISABLED			31
#define RTL838X_LED_MODE_SEL			0x1004
#define RTL838X_LED_GLB_CTRL			0xa000
#define RTL838X_LED_MODE_CTRL			0xa004
#define RTL838X_LED_P_EN_CTRL			0xa008
#define RTL838X_LED_SW_P_EN_CTRL(i)		(0xa010 + 4 * (i))
#define RTL838X_LED_PORT_MASK			GENMASK(27, 0)
#define RTL838X_LED_COMBO_MASK			GENMASK(8, 7)

#define RTL930X_LED_GLB_CTRL			0xcc00
#define RTL930X_LED_PORT_COMBO_MASK_CTRL	0xcc44
#define RTL930X_LED_PORT_COPR_MASK_CTRL		0xcc3c
#define RTL930X_LED_PORT_COPR_SET_SEL_CTRL	0xcc2c
#define RTL930X_LED_PORT_FIB_MASK_CTRL		0xcc40
#define RTL930X_LED_PORT_FIB_SET_SEL_CTRL	0xcc34
#define RTL930X_LED_PORT_NUM_CTRL		0xcc04
#define RTL930X_LED_SET0_0_CTRL			0xcc28

#define RTL931X_LED_PORT_COMBO_MASK_CTRL	0x0664
#define RTL931X_LED_PORT_COPR_MASK_CTRL		0x0654
#define RTL931X_LED_PORT_COPR_SET_SEL_CTRL	0x0634
#define RTL931X_LED_PORT_FIB_MASK_CTRL		0x065c
#define RTL931X_LED_PORT_FIB_SET_SEL_CTRL	0x0644
#define RTL931X_LED_PORT_NUM_CTRL		0x0604
#define RTL931X_LED_SET0_0_CTRL			0x0630

static void otto_led_930x_write_masks(struct otto_dsa_priv *priv,
				      const struct otto_led_masks *masks)
{
	regmap_write(priv->map, RTL930X_LED_PORT_COPR_MASK_CTRL, masks->copper);
	regmap_write(priv->map, RTL930X_LED_PORT_FIB_MASK_CTRL, masks->fiber);
	regmap_write(priv->map, RTL930X_LED_PORT_COMBO_MASK_CTRL, masks->combo);
}

static void otto_led_931x_write_mask(struct otto_dsa_priv *priv, u32 reg, u64 mask)
{
	regmap_write(priv->map, reg, lower_32_bits(mask));
	regmap_write(priv->map, reg + 4, upper_32_bits(mask));
}

static void otto_led_931x_write_masks(struct otto_dsa_priv *priv,
				      const struct otto_led_masks *masks)
{
	otto_led_931x_write_mask(priv, RTL931X_LED_PORT_COPR_MASK_CTRL, masks->copper);
	otto_led_931x_write_mask(priv, RTL931X_LED_PORT_FIB_MASK_CTRL, masks->fiber);
	otto_led_931x_write_mask(priv, RTL931X_LED_PORT_COMBO_MASK_CTRL, masks->combo);
}

struct device_node *otto_led_find_node(struct otto_dsa_priv *priv)
{
	if (!priv->led)
		return NULL;

	return of_find_compatible_node(NULL, NULL, priv->led->compatible);
}

/* Number of LEDs in LED set @set, or -EINVAL if a port cannot use the set */
static int otto_led_set_size(const struct device_node *node, u32 set)
{
	char name[sizeof("led_set4294967295")];
	int count;

	if (set >= OTTO_LED_SETS)
		return -EINVAL;

	snprintf(name, sizeof(name), "led_set%u", set);
	count = of_property_count_u32_elems(node, name);
	if (count < 1 || count > OTTO_LEDS_PER_SET)
		return -EINVAL;

	return count;
}

int otto_led_port_probe(struct otto_dsa_priv *priv, const struct device_node *node,
			const struct device_node *dn, unsigned int port)
{
	struct otto_led_port *led = &priv->ports[port].led;

	/* The CPU port has no LEDs */
	if (!node || !priv->led->per_port_sets || port == priv->r->cpu_port)
		return 0;

	if (of_property_read_u32(dn, "led-set", &led->set))
		led->set = 0;

	led->count = otto_led_set_size(node, led->set);
	if (led->count < 0) {
		dev_err(priv->dev, "invalid led-set %u for port %u\n", led->set, port);
		return led->count;
	}

	/* Both media of a port have the same number of LEDs */
	if (of_property_read_u32(dn, "realtek,led-set-fiber", &led->set_fiber))
		led->set_fiber = led->set;
	if (otto_led_set_size(node, led->set_fiber) != led->count) {
		dev_err(priv->dev, "invalid realtek,led-set-fiber %u for port %u\n",
			led->set_fiber, port);
		return -EINVAL;
	}

	return 0;
}

static void otto_led_clock_set(struct otto_dsa_priv *priv, const struct device_node *node)
{
	const struct otto_led_cfg *cfg = priv->led;
	u32 freq, sel;

	if (of_property_read_u32(node, "clock-frequency", &freq))
		return;

	switch (freq) {
	case 10000000:
		sel = 3;
		break;
	case 5000000:
		sel = 2;
		break;
	case 1250000:
		sel = 0;
		break;
	default:
		dev_warn(priv->dev, "invalid LED clock frequency, falling back to default\n");
		fallthrough;
	case 2500000:
		sel = 1;
		break;
	}

	regmap_write_bits(priv->map, cfg->glb_ctrl, GENMASK(1, 0) << cfg->clk_shift,
			  sel << cfg->clk_shift);
}

static void otto_led_sets_init(struct otto_dsa_priv *priv, const struct device_node *node,
			       u8 *counts)
{
	for (int set = 0; set < OTTO_LED_SETS; set++) {
		u32 reg = priv->led->set_ctrl - set * 8;
		u32 values[OTTO_LEDS_PER_SET];
		char name[16];
		int count;

		regmap_write(priv->map, reg, 0);
		regmap_write(priv->map, reg - 4, 0);

		snprintf(name, sizeof(name), "led_set%d", set);
		count = of_property_count_u32_elems(node, name);
		if (count <= 0 || count > OTTO_LEDS_PER_SET) {
			if (count != -EINVAL)
				dev_err(priv->dev, "%s invalid, skipping set with %d LEDs\n",
					name, count);
			continue;
		}

		dev_info(priv->dev, "%s has %d LEDs configured\n", name, count);
		counts[set] = count;
		if (of_property_read_u32_array(node, name, values, count))
			break;

		/* Two LEDs per register, in reverse device tree order. */
		for (int i = 0; i < count; i++) {
			int led = count - 1 - i;
			int shift = (led % 2) * 16;

			regmap_write_bits(priv->map, reg - 4 * (led / 2),
					  GENMASK(15, 0) << shift,
					  (values[i] & 0xffff) << shift);
		}
	}
}

/* Read an optional port mask without the bits beyond the last port, or leave @mask as it is */
static int otto_led_mask_read(struct otto_dsa_priv *priv, const struct device_node *node,
			      const char *name, u64 *mask)
{
	u32 low = 0;
	u64 val;
	int err;

	if (priv->led->wide_mask) {
		err = of_property_read_u64(node, name, &val);
	} else {
		err = of_property_read_u32(node, name, &low);
		val = low;
	}
	if (err)
		return err;

	*mask = val & GENMASK_ULL(priv->r->cpu_port - 1, 0);

	return 0;
}

static void otto_led_get_forced(struct otto_dsa_priv *priv, const struct device_node *node,
				const u8 *counts, u8 *forced)
{
	for (int set = 0; set < OTTO_LED_SETS; set++) {
		char name[36];
		u64 mask;

		snprintf(name, sizeof(name), "realtek,led-set%d-force-port-mask", set);
		if (otto_led_mask_read(priv, node, name, &mask))
			continue;

		for (int port = 0; port < priv->r->cpu_port; port++)
			if (mask & BIT_ULL(port))
				forced[port] = counts[set];
	}
}

static u32 otto_led_debug_read(struct otto_dsa_priv *priv, u32 reg)
{
	u32 val;

	if (regmap_read(priv->map, reg, &val))
		return 0;
	return val;
}

static int otto_led_838x_read(const struct device_node *node, const char *name, u32 *val)
{
	if (of_property_count_u32_elems(node, name) != 1)
		return -EINVAL;

	return of_property_read_u32(node, name, val);
}

static void otto_led_838x_init(struct otto_dsa_priv *priv, const struct device_node *node)
{
	static const char * const sets[] = { "led_set0", "led_set1" };
	u32 glb_mask = GENMASK(5, 0), glb, ctrl = 0;
	u32 ports = 0, mode = 0;
	bool set_mode;
	int count, err;

	if (!of_device_is_available(node))
		return;

	/* Disabled slots still occupy positions in the serial LED chain. */
	count = of_property_count_u32_elems(node, sets[0]);
	if (count < 1 || count > 3 || of_property_count_u32_elems(node, sets[1]) != count)
		goto invalid;

	glb = BIT(count) - 1;
	glb |= glb << 3;

	/* Ports 0-23 and 24-27 each have three five-bit selectors. */
	for (int set = 0; set < ARRAY_SIZE(sets); set++) {
		u32 modes[3];

		if (of_property_read_u32_array(node, sets[set], modes, count))
			goto invalid;

		for (int i = 0; i < ARRAY_SIZE(modes); i++) {
			u32 selector = i < count ? modes[i] : RTL838X_LED_DISABLED;

			if (selector > RTL838X_LED_DISABLED)
				goto invalid;
			ctrl |= selector << (5 * (set * ARRAY_SIZE(modes) + i));
		}
	}

	/* A serial LED chain may also need slots for unused ports. */
	if (of_property_present(node, "realtek,led-port-mask")) {
		if (otto_led_838x_read(node, "realtek,led-port-mask", &ports) ||
		    (ports & ~RTL838X_LED_PORT_MASK))
			goto invalid;
	} else {
		for (int i = 0; i < priv->r->cpu_port; i++)
			if (priv->ports[i].phy || priv->ports[i].has_pcs)
				ports |= BIT(i);
	}

	if (!ports)
		goto invalid;

	/* Keep bootloader wiring choices unless the board specifies them. */
	set_mode = of_property_present(node, "realtek,led-mode");
	if (set_mode) {
		if (otto_led_838x_read(node, "realtek,led-mode", &mode) ||
		    mode < 1 || mode > 3)
			goto invalid;

		/* The DT modes are one-based, but LED_MODE_SEL starts at zero. */
		mode--;
	}

	if (of_property_present(node, "realtek,led-combo-mode")) {
		u32 combo;

		if (otto_led_838x_read(node, "realtek,led-combo-mode", &combo) || combo > 2)
			goto invalid;
		glb_mask |= RTL838X_LED_COMBO_MASK;
		glb |= combo << 7;
	}

	err = regmap_update_bits(priv->map, RTL838X_LED_MODE_CTRL, GENMASK(29, 0), ctrl);
	if (!err)
		err = regmap_update_bits(priv->map, RTL838X_LED_GLB_CTRL, glb_mask, glb);

	/*
	 * Extra enabled ports shift the serial LED chain. Program the entire
	 * port map and release software control over the same 28 ports.
	 */
	if (!err)
		err = regmap_update_bits(priv->map, RTL838X_LED_P_EN_CTRL,
					 RTL838X_LED_PORT_MASK, ports);

	for (int i = 0; i < 3 && !err; i++)
		err = regmap_update_bits(priv->map, RTL838X_LED_SW_P_EN_CTRL(i),
					 RTL838X_LED_PORT_MASK, 0);

	if (!err && set_mode)
		err = regmap_update_bits(priv->map, RTL838X_LED_MODE_SEL, GENMASK(1, 0), mode);
	if (err)
		dev_warn(priv->dev, "failed to set port LEDs: %d\n", err);
	return;

invalid:
	dev_warn(priv->dev, "invalid port LED configuration\n");
}

static void otto_led_93xx_init(struct otto_dsa_priv *priv, const struct device_node *node)
{
	const struct otto_led_cfg *cfg = priv->led;
	u8 forced[OTTO_DSA_MAX_PORTS] = {};
	struct otto_led_masks masks = {};
	u8 counts[OTTO_LED_SETS] = {};
	u32 mode = 1;

	otto_led_clock_set(priv, node);
	otto_led_sets_init(priv, node, counts);
	otto_led_get_forced(priv, node, counts, forced);

	for (int i = 0; i < priv->r->cpu_port; i++) {
		struct otto_dsa_port *p = &priv->ports[i];
		int shift = (i % 16) * 2;
		u32 mask = GENMASK(1, 0) << shift;
		u32 offset = (i / 16) * 4;

		regmap_write_bits(priv->map, cfg->fib_sel + offset, mask, 0);
		regmap_write_bits(priv->map, cfg->copr_sel + offset, mask, 0);

		if (!p->phy && !p->has_pcs && !forced[i])
			continue;

		if (forced[i])
			p->led.count = forced[i];

		/* The hardware encodes one to four LEDs as zero to three. */
		regmap_write_bits(priv->map, cfg->port_num + offset, mask,
				  (((u32)p->led.count - 1) & 3) << shift);

		if (p->phy || !cfg->split_masks)
			masks.copper |= BIT_ULL(i);
		if (!p->phy || !cfg->split_masks)
			masks.fiber |= BIT_ULL(i);
		masks.combo |= BIT_ULL(i);

		regmap_write_bits(priv->map, cfg->copr_sel + offset, mask, p->led.set << shift);
		regmap_write_bits(priv->map, cfg->fib_sel + offset, mask,
				  p->led.set_fiber << shift);
	}

	of_property_read_u32(node, "realtek,led-mode", &mode);
	if (cfg->validate_mode && (mode < 1 || mode > 3)) {
		dev_warn(priv->dev, "invalid realtek,led-mode %u, using serial\n", mode);
		mode = 1;
	}
	regmap_write_bits(priv->map, cfg->glb_ctrl, GENMASK(1, 0), mode & 3);
	regmap_write_bits(priv->map, cfg->glb_ctrl, cfg->active_low,
			  of_property_read_bool(node, "active-low") ? 0 : cfg->active_low);

	/* The masks lay out the serial LED chain. A board can describe them itself. */
	otto_led_mask_read(priv, node, "realtek,led-copper-port-mask", &masks.copper);
	otto_led_mask_read(priv, node, "realtek,led-fiber-port-mask", &masks.fiber);
	otto_led_mask_read(priv, node, "realtek,led-combo-port-mask", &masks.combo);
	cfg->write_masks(priv, &masks);

	for (int i = 0; i < cfg->debug_regs; i++) {
		u32 reg = cfg->glb_ctrl + 4 * i;

		dev_dbg(priv->dev, "%08x: %08x\n", 0xbb000000 + reg,
			otto_led_debug_read(priv, reg));
	}
}

void otto_led_init(struct otto_dsa_priv *priv)
{
	struct device_node *node __free(device_node) = otto_led_find_node(priv);

	if (!node) {
		dev_dbg(priv->dev, "No compatible LED node found\n");
		return;
	}

	priv->led->init(priv, node);
}

const struct otto_led_cfg otto_led_838x_cfg = {
	.compatible = "realtek,rtl8380-leds",
	.init = otto_led_838x_init,
};

const struct otto_led_cfg otto_led_930x_cfg = {
	.compatible = "realtek,rtl9300-leds",
	.active_low = BIT(22),
	.clk_shift = 16,
	.copr_sel = RTL930X_LED_PORT_COPR_SET_SEL_CTRL,
	.debug_regs = 24,
	.fib_sel = RTL930X_LED_PORT_FIB_SET_SEL_CTRL,
	.glb_ctrl = RTL930X_LED_GLB_CTRL,
	.port_num = RTL930X_LED_PORT_NUM_CTRL,
	.set_ctrl = RTL930X_LED_SET0_0_CTRL,
	.per_port_sets = true,
	.split_masks = false,
	.validate_mode = false,
	.wide_mask = false,

	.init = otto_led_93xx_init,
	.write_masks = otto_led_930x_write_masks,
};

const struct otto_led_cfg otto_led_931x_cfg = {
	.compatible = "realtek,rtl9300-leds",
	.active_low = BIT(21),
	.clk_shift = 15,
	.copr_sel = RTL931X_LED_PORT_COPR_SET_SEL_CTRL,
	.debug_regs = 32,
	.fib_sel = RTL931X_LED_PORT_FIB_SET_SEL_CTRL,
	.glb_ctrl = RTL931X_LED_GLB_CTRL,
	.port_num = RTL931X_LED_PORT_NUM_CTRL,
	.set_ctrl = RTL931X_LED_SET0_0_CTRL,
	.per_port_sets = true,
	.split_masks = true,
	.validate_mode = true,
	.wide_mask = true,

	.init = otto_led_93xx_init,
	.write_masks = otto_led_931x_write_masks,
};
