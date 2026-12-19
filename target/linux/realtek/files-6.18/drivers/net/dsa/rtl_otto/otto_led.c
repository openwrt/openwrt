// SPDX-License-Identifier: GPL-2.0-only

#include <linux/of.h>
#include <linux/regmap.h>

#include "otto_dsa.h"
#include "otto_led.h"

#define OTTO_LED_SETS		4
#define OTTO_LEDS_PER_SET	4

#define RTL838X_LED_MODE_SEL			0x1004
#define RTL838X_LED_MODE_SEL_MASK		GENMASK(1, 0)
#define RTL838X_LED_GLB_CTRL			0xa000
#define RTL838X_LED_GLB_CTRL_MASK		0x1bf
#define RTL838X_LED_MODE_CTRL			0xa004
#define RTL838X_LED_MODE_CTRL_MASK		GENMASK(27, 0)
#define RTL838X_LED_P_EN_CTRL			0xa008
#define RTL838X_LED_SW_P_EN_CTRL(n)		(0xa010 + 4 * (n))
#define RTL838X_LED_PORT_MASK			GENMASK(27, 0)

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

static void otto_led_930x_write_masks(struct otto_dsa_priv *priv, u64 copper, u64 fiber)
{
	u32 mask = copper | fiber;

	regmap_write(priv->map, RTL930X_LED_PORT_COPR_MASK_CTRL, mask);
	regmap_write(priv->map, RTL930X_LED_PORT_FIB_MASK_CTRL, mask);
	regmap_write(priv->map, RTL930X_LED_PORT_COMBO_MASK_CTRL, mask);
}

static void otto_led_931x_write_mask(struct otto_dsa_priv *priv, u32 reg, u64 mask)
{
	regmap_write(priv->map, reg, lower_32_bits(mask));
	regmap_write(priv->map, reg + 4, upper_32_bits(mask));
}

static void otto_led_931x_write_masks(struct otto_dsa_priv *priv, u64 copper, u64 fiber)
{
	otto_led_931x_write_mask(priv, RTL931X_LED_PORT_COPR_MASK_CTRL, copper);
	otto_led_931x_write_mask(priv, RTL931X_LED_PORT_FIB_MASK_CTRL, fiber);
	otto_led_931x_write_mask(priv, RTL931X_LED_PORT_COMBO_MASK_CTRL, copper | fiber);
}

struct device_node *otto_led_find_node(struct otto_dsa_priv *priv)
{
	if (!priv->led)
		return NULL;

	return of_find_compatible_node(NULL, NULL, "realtek,rtl9300-leds");
}

int otto_led_port_probe(struct otto_dsa_priv *priv, const struct device_node *node,
			const struct device_node *dn, unsigned int port)
{
	struct otto_led_port *led = &priv->ports[port].led;
	char name[sizeof("led_set4294967295")];

	if (!node)
		return 0;

	if (of_property_read_u32(dn, "led-set", &led->set))
		led->set = 0;

	snprintf(name, sizeof(name), "led_set%u", led->set);
	led->count = of_property_count_u32_elems(node, name);
	if (led->count > OTTO_LEDS_PER_SET) {
		dev_err(priv->dev, "%s for port %u configuration is invalid\n", name, port);
		return -ENODEV;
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

static void otto_led_get_forced(struct otto_dsa_priv *priv, const struct device_node *node,
				const u8 *counts, u8 *forced)
{
	for (int set = 0; set < OTTO_LED_SETS; set++) {
		char name[36];
		u64 mask;
		u32 val;

		snprintf(name, sizeof(name), "realtek,led-set%d-force-port-mask", set);
		if (priv->led->wide_mask) {
			if (of_property_read_u64(node, name, &mask))
				continue;
		} else {
			if (of_property_read_u32(node, name, &val))
				continue;
			mask = val;
		}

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

static void otto_led_93xx_init(struct otto_dsa_priv *priv)
{
	struct device_node *node __free(device_node) = otto_led_find_node(priv);
	const struct otto_led_cfg *cfg = priv->led;
	u8 forced[OTTO_DSA_MAX_PORTS] = {};
	u8 counts[OTTO_LED_SETS] = {};
	u64 copper = 0, fiber = 0;
	u32 mode = 1;

	if (!node) {
		dev_dbg(priv->dev, "No compatible LED node found\n");
		return;
	}

	otto_led_clock_set(priv, node);
	otto_led_sets_init(priv, node, counts);
	otto_led_get_forced(priv, node, counts, forced);

	for (int i = 0; i < priv->r->cpu_port; i++) {
		struct otto_dsa_port *p = &priv->ports[i];
		int shift = (i % 16) * 2;
		u32 mask = GENMASK(1, 0) << shift;
		u32 offset = (i / 16) * 4;
		u32 set = (p->led.set & 3) << shift;

		regmap_write_bits(priv->map, cfg->fib_sel + offset, mask, 0);
		regmap_write_bits(priv->map, cfg->copr_sel + offset, mask, 0);

		if (!p->phy && !p->has_pcs && !forced[i])
			continue;

		if (forced[i])
			p->led.count = forced[i];

		/* The hardware encodes one to four LEDs as zero to three. */
		regmap_write_bits(priv->map, cfg->port_num + offset, mask,
				  (((u32)p->led.count - 1) & 3) << shift);

		if (p->phy)
			copper |= BIT_ULL(i);
		else
			fiber |= BIT_ULL(i);

		regmap_write_bits(priv->map, cfg->copr_sel + offset, mask, set);
		regmap_write_bits(priv->map, cfg->fib_sel + offset, mask, set);
	}

	of_property_read_u32(node, "realtek,led-mode", &mode);
	if (cfg->validate_mode && (mode < 1 || mode > 3)) {
		dev_warn(priv->dev, "invalid realtek,led-mode %u, using serial\n", mode);
		mode = 1;
	}
	regmap_write_bits(priv->map, cfg->glb_ctrl, GENMASK(1, 0), mode & 3);
	regmap_write_bits(priv->map, cfg->glb_ctrl, cfg->active_low,
			  of_property_read_bool(node, "active-low") ? 0 : cfg->active_low);

	cfg->write_masks(priv, copper, fiber);

	for (int i = 0; i < cfg->debug_regs; i++) {
		u32 reg = cfg->glb_ctrl + 4 * i;

		dev_dbg(priv->dev, "%08x: %08x\n", 0xbb000000 + reg,
			otto_led_debug_read(priv, reg));
	}
}

/*
 * RTL838x has no LED sets. The bootloader may leave the port LEDs under
 * software control (LEDx_SW_P_EN_CTRL), e.g. on the Teltonika TSW202 every
 * LED stays lit. Program the controller from the board's
 * "realtek,rtl8380-leds" node and hand all LEDs to the switch core, so it
 * drives link and activity itself.
 */
static void otto_led_838x_init(struct otto_dsa_priv *priv)
{
	struct device_node *node __free(device_node) =
		of_find_compatible_node(NULL, NULL, "realtek,rtl8380-leds");
	u32 glb, mode, ports;

	if (!node) {
		dev_dbg(priv->dev, "No compatible LED node found\n");
		return;
	}

	if (of_property_read_u32(node, "realtek,led-glb-ctrl", &glb) ||
	    of_property_read_u32(node, "realtek,led-mode-ctrl", &mode) ||
	    of_property_read_u32(node, "realtek,led-port-mask", &ports)) {
		dev_err(priv->dev, "incomplete realtek,rtl8380-leds node, LEDs not configured\n");
		return;
	}

	/* 0 is the value the vendor (Teltonika) firmware writes; not documented. */
	regmap_write_bits(priv->map, RTL838X_LED_MODE_SEL, RTL838X_LED_MODE_SEL_MASK, 0);
	regmap_write_bits(priv->map, RTL838X_LED_GLB_CTRL, RTL838X_LED_GLB_CTRL_MASK,
			  glb & RTL838X_LED_GLB_CTRL_MASK);
	regmap_write_bits(priv->map, RTL838X_LED_MODE_CTRL, RTL838X_LED_MODE_CTRL_MASK, mode);
	regmap_write_bits(priv->map, RTL838X_LED_P_EN_CTRL, RTL838X_LED_PORT_MASK, ports);

	/* Hardware mode: no LED of any port under software control */
	for (int i = 0; i < 3; i++)
		regmap_write_bits(priv->map, RTL838X_LED_SW_P_EN_CTRL(i),
				  RTL838X_LED_PORT_MASK, 0);

	dev_info(priv->dev, "port LEDs in hardware mode, ports 0x%07x\n", ports);
}

void otto_led_init(struct otto_dsa_priv *priv)
{
	if (!priv->led)
		return;

	if (priv->led->init)
		priv->led->init(priv);
	else
		otto_led_93xx_init(priv);
}

const struct otto_led_cfg otto_led_838x_cfg = {
	.init = otto_led_838x_init,
};

const struct otto_led_cfg otto_led_930x_cfg = {
	.active_low = BIT(22),
	.clk_shift = 16,
	.copr_sel = RTL930X_LED_PORT_COPR_SET_SEL_CTRL,
	.debug_regs = 24,
	.fib_sel = RTL930X_LED_PORT_FIB_SET_SEL_CTRL,
	.glb_ctrl = RTL930X_LED_GLB_CTRL,
	.port_num = RTL930X_LED_PORT_NUM_CTRL,
	.set_ctrl = RTL930X_LED_SET0_0_CTRL,
	.validate_mode = false,
	.wide_mask = false,

	.write_masks = otto_led_930x_write_masks,
};

const struct otto_led_cfg otto_led_931x_cfg = {
	.active_low = BIT(21),
	.clk_shift = 15,
	.copr_sel = RTL931X_LED_PORT_COPR_SET_SEL_CTRL,
	.debug_regs = 32,
	.fib_sel = RTL931X_LED_PORT_FIB_SET_SEL_CTRL,
	.glb_ctrl = RTL931X_LED_GLB_CTRL,
	.port_num = RTL931X_LED_PORT_NUM_CTRL,
	.set_ctrl = RTL931X_LED_SET0_0_CTRL,
	.validate_mode = true,
	.wide_mask = true,

	.write_masks = otto_led_931x_write_masks,
};
