// SPDX-License-Identifier: GPL-2.0-only
/*
 * HP MSM720 (J9694A) board CPLD at I2C 0x70.
 *
 * Registers (layout as used by the stock firmware):
 *   0x00  [7:6] hw id, [5:4] board rev, [0] Clear button (0 = pressed)
 *   0x03  [3:0] CPLD revision
 *   0x05  bit 7: SFP EEPROM select (0 = slot 0, 1 = slot 1)
 *   0x07  front-panel LEDs: bit 0 Spd, 1 FDx, 2 Act, 6 Fault, 7 Power
 *         (active low); bit 3 Test green, 4 Test orange, 5 Locator
 *         (active high)
 *   0x0b  SFP control: bit 0/1 TX_DISABLE slot 0/1 (1 = off),
 *         bit 4/5 interrupt mask slot 0/1 (1 = masked)
 *   0x0c  SFP status: bit 0/1 slot 0/1 empty
 *   0x0d  bit 7: SFP presence interrupt latch, cleared by writing 0
 *   0x20  port LED mode << 4 (0 Act, 1 FDx, 2 Spd)
 *   0x22  ports 1-4 Mode LEDs; 0x23 SFP side and 0x24 RJ45 side of 5/6
 *   0x28  write 0: ack the LED Mode button interrupt
 *
 * The CPLD answers one data byte per I2C transaction, so only SMBus
 * byte-data accesses are used.
 *
 * GPIO lines 0-7 are the register 0x07 LEDs, line 8 the Clear button.
 * Child nodes (the gpio-keys-polled Clear button) are populated here.
 * Interrupt 0 is the LED Mode button: it steps the port LED mode and is
 * reported as KEY_LIGHTS_TOGGLE. Interrupt 1 reports SFP insertion and
 * removal (combo ports 5/6 = slot 0/1) as a KOBJ_CHANGE uevent with
 * SFP_SLOT= and SFP_PRESENT=; userspace then sets up the PHY and clears
 * TX_DISABLE through sysfs.
 *
 * Both module EEPROMs answer at 0x50/0x51 on the other I2C controller,
 * so the driver registers a two-channel i2c mux on that bus (selected
 * through 0x05) and exposes the modules as sfp0_eeprom / sfp1_eeprom.
 */
#include <linux/gpio/driver.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/i2c-mux.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#define CPLD_REG_ID		0x00
#define CPLD_REG_VER		0x03
#define CPLD_REG_SFP_SEL	0x05
#define CPLD_SFP_SEL_SLOT1	BIT(7)
#define CPLD_REG_LED		0x07
#define CPLD_REG_SFP_CTRL	0x0b
#define CPLD_REG_SFP_STAT	0x0c
#define CPLD_REG_IRQ2		0x0d
#define CPLD_SFP_IRQ_MASK	0x30
#define CPLD_SFP_SLOTS		0x03
#define CPLD_REG_PORTLED_MODE	0x20
#define CPLD_REG_PORTLED_P14	0x22	/* ports 1-4 Mode LEDs: low nibble = Spd-mode enable */
#define CPLD_REG_SFP_LED	0x23
#define CPLD_REG_PORTLED_RJ56	0x24	/* RJ45 side of ports 5/6 */
/* reg 0x07 bits 0-2: Spd, FDx, Act indicators (active low) */
#define CPLD_LED_MODE_IND	0x07
#define CPLD_SFP_LED(slot)	(0x44 << (slot))	/* Link + Mode LED of the slot's port */
#define CPLD_REG_MODE_ACK	0x28
#define CPLD_NREGS		0x30

#define CPLD_GPIO_CLEAR		8
#define CPLD_NGPIO		9

#define SFP_ADDR_A0		0x50
#define SFP_ADDR_A2		0x51
#define SFP_CHUNK		16	/* bytes per i2c read, as the kernel sfp code */
#define SFP_ID_DELAY		msecs_to_jiffies(2000)

struct msm720_cpld;

struct cpld_sfp_slot {
	struct delayed_work id_work;	/* log the module identity after insertion */
	struct msm720_cpld *c;
	int slot;
	bool led_on;		/* insertion LED flash active */
};

struct msm720_cpld {
	struct i2c_client *client;
	struct gpio_chip gc;
	struct mutex lock;	/* serialises read-modify-write of the LED register */
	u8 led;
	struct input_dev *input;
	int led_mode;		/* port LED mode: 0 Act, 1 FDx, 2 Spd; -1 = not set yet */
	struct mutex sfp_lock;	/* serialises presence tracking (IRQ thread vs probe re-check) */
	u8 sfp_empty;		/* last seen 0x0c bits 0/1 */
	struct i2c_mux_core *muxc;	/* SFP module EEPROM mux on i2c-0, NULL if unavailable */
	int sfp_sel;		/* selected slot, -1 = unknown */
	struct cpld_sfp_slot sfp[2];
};

static int cpld_read(struct msm720_cpld *c, u8 reg)
{
	return i2c_smbus_read_byte_data(c->client, reg);
}

static int cpld_write(struct msm720_cpld *c, u8 reg, u8 val)
{
	return i2c_smbus_write_byte_data(c->client, reg, val);
}

static int cpld_gpio_get_direction(struct gpio_chip *gc, unsigned int off)
{
	return off == CPLD_GPIO_CLEAR ? GPIO_LINE_DIRECTION_IN : GPIO_LINE_DIRECTION_OUT;
}

static int cpld_gpio_get(struct gpio_chip *gc, unsigned int off)
{
	struct msm720_cpld *c = gpiochip_get_data(gc);
	int v;

	if (off == CPLD_GPIO_CLEAR) {
		v = cpld_read(c, CPLD_REG_ID);
		return v < 0 ? v : (v & 1);
	}
	v = cpld_read(c, CPLD_REG_LED);
	return v < 0 ? v : !!(v & BIT(off));
}

static int cpld_gpio_set(struct gpio_chip *gc, unsigned int off, int val)
{
	struct msm720_cpld *c = gpiochip_get_data(gc);
	int ret;

	if (off >= 8)
		return -EINVAL;
	mutex_lock(&c->lock);
	if (val)
		c->led |= BIT(off);
	else
		c->led &= ~BIT(off);
	ret = cpld_write(c, CPLD_REG_LED, c->led);
	mutex_unlock(&c->lock);
	return ret;
}

static int cpld_gpio_direction_input(struct gpio_chip *gc, unsigned int off)
{
	return off == CPLD_GPIO_CLEAR ? 0 : -EINVAL;
}

static int cpld_gpio_direction_output(struct gpio_chip *gc, unsigned int off, int val)
{
	if (off == CPLD_GPIO_CLEAR)
		return -EINVAL;
	return cpld_gpio_set(gc, off, val);
}

static const char * const cpld_led_mode_names[] = { "act", "fdx", "spd" };
/* Act, FDx, Spd indicator */
static const u8 cpld_led_mode_ind[] = { BIT(2), BIT(1), BIT(0) };

/*
 * Port LED mode: Act/FDx clear the low bits of 0x22-0x24, Spd sets them
 * (0x0f, 0x03, 0x03); 0x20 = mode << 4; the matching front indicator is
 * lit. Only the mode bits are changed: 0x23 bits 2-7 belong to the SFP
 * insertion flash.
 */
static int cpld_set_led_mode(struct msm720_cpld *c, int mode)
{
	static const struct { u8 reg, mask; } r[] = {
		{ CPLD_REG_PORTLED_P14, 0x0f },
		{ CPLD_REG_SFP_LED, 0x03 },
		{ CPLD_REG_PORTLED_RJ56, 0x03 },
	};
	int i, v, ret = 0;

	if (mode < 0 || mode >= ARRAY_SIZE(cpld_led_mode_names))
		return -EINVAL;
	mutex_lock(&c->lock);
	for (i = 0; i < ARRAY_SIZE(r) && !ret; i++) {
		v = cpld_read(c, r[i].reg);
		if (v < 0) {
			ret = v;
			break;
		}
		v &= ~r[i].mask;
		if (mode == 2)
			v |= r[i].mask;
		ret = cpld_write(c, r[i].reg, v);
	}
	if (!ret) {
		v = cpld_read(c, CPLD_REG_PORTLED_MODE);
		ret = v < 0 ? v : cpld_write(c, CPLD_REG_PORTLED_MODE, (v & 0x0f) | (mode << 4));
	}
	if (!ret) {
		c->led = (c->led | CPLD_LED_MODE_IND) & ~cpld_led_mode_ind[mode];
		ret = cpld_write(c, CPLD_REG_LED, c->led);
	}
	if (!ret)
		c->led_mode = mode;
	mutex_unlock(&c->lock);
	return ret;
}

/* LED Mode button: ack (write 0 to 0x28), then step the port LED mode. */
static irqreturn_t cpld_mode_irq(int irq, void *data)
{
	struct msm720_cpld *c = data;

	cpld_write(c, CPLD_REG_MODE_ACK, 0);
	cpld_set_led_mode(c, c->led_mode < 0 ? 0 :
			  (c->led_mode + 1) % ARRAY_SIZE(cpld_led_mode_names));
	if (c->input) {
		input_report_key(c->input, KEY_LIGHTS_TOGGLE, 1);
		input_sync(c->input);
		input_report_key(c->input, KEY_LIGHTS_TOGGLE, 0);
		input_sync(c->input);
	}
	dev_dbg(&c->client->dev, "LED-mode button: mode %d\n", c->led_mode);
	return IRQ_HANDLED;
}

/* i2c mux select: 0x05 bit 7 = slot */
static int cpld_sfp_select(struct i2c_mux_core *muxc, u32 chan)
{
	struct msm720_cpld *c = i2c_mux_priv(muxc);
	int v, ret = 0;

	mutex_lock(&c->lock);
	if (c->sfp_sel != chan) {
		v = cpld_read(c, CPLD_REG_SFP_SEL);
		ret = v;
		if (v >= 0) {
			v = chan ? (v | CPLD_SFP_SEL_SLOT1) : (v & ~CPLD_SFP_SEL_SLOT1);
			ret = cpld_write(c, CPLD_REG_SFP_SEL, v);
		}
		c->sfp_sel = ret < 0 ? -1 : chan;
	}
	mutex_unlock(&c->lock);
	return ret < 0 ? ret : 0;
}

/* Read len bytes at off from a module (addr 0x50/0x51) through the slot's mux channel. */
static int cpld_sfp_read(struct msm720_cpld *c, int slot, u8 addr, u8 off, u8 *buf, size_t len)
{
	struct i2c_adapter *adap;
	size_t done = 0;

	if (!c->muxc || slot >= c->muxc->num_adapters)
		return -ENODEV;
	adap = c->muxc->adapter[slot];
	while (done < len) {
		u8 o = off + done;
		size_t n = min_t(size_t, len - done, SFP_CHUNK);
		struct i2c_msg msgs[2] = {
			{ .addr = addr, .flags = 0, .len = 1, .buf = &o },
			{ .addr = addr, .flags = I2C_M_RD, .len = n, .buf = buf + done },
		};
		int ret = i2c_transfer(adap, msgs, 2);

		if (ret != 2)
			return ret < 0 ? ret : -EIO;
		done += n;
	}
	return 0;
}

static bool cpld_sfp_present(struct msm720_cpld *c, int slot)
{
	int v = cpld_read(c, CPLD_REG_SFP_STAT);

	return v >= 0 && !(v & BIT(slot));
}

static void cpld_sfp_trim(char *dst, const u8 *src, size_t n)
{
	memcpy(dst, src, n);
	dst[n] = 0;
	strim(dst);
}

/* Set or clear the slot's LED override bits in 0x23 (read-modify-write under c->lock). */
static void cpld_sfp_led(struct msm720_cpld *c, int slot, bool on)
{
	int v;

	mutex_lock(&c->lock);
	v = cpld_read(c, CPLD_REG_SFP_LED);
	if (v >= 0)
		cpld_write(c, CPLD_REG_SFP_LED, on ? (v | CPLD_SFP_LED(slot)) :
						     (v & ~CPLD_SFP_LED(slot)));
	mutex_unlock(&c->lock);
}

/* Log a module's identity from the A0h page (SFF-8472 base ID fields). */
static void cpld_sfp_identify(struct msm720_cpld *c, int slot)
{
	struct device *dev = &c->client->dev;
	char vendor[17], pn[17], rev[5], sn[17], comp[48] = "";
	u8 id[96], cc = 0;
	int i, ret;

	if (!cpld_sfp_present(c, slot))
		return;
	ret = cpld_sfp_read(c, slot, SFP_ADDR_A0, 0, id, sizeof(id));
	if (ret) {
		dev_warn(dev, "SFP slot %d: EEPROM read failed: %d\n", slot, ret);
		return;
	}
	for (i = 0; i < 63; i++)
		cc += id[i];
	cpld_sfp_trim(vendor, id + 20, 16);
	cpld_sfp_trim(pn, id + 40, 16);
	cpld_sfp_trim(rev, id + 56, 4);
	cpld_sfp_trim(sn, id + 68, 16);
	if (id[6] & BIT(0))
		strlcat(comp, " 1000BASE-SX", sizeof(comp));
	if (id[6] & BIT(1))
		strlcat(comp, " 1000BASE-LX", sizeof(comp));
	if (id[6] & BIT(2))
		strlcat(comp, " 1000BASE-CX", sizeof(comp));
	if (id[6] & BIT(3))
		strlcat(comp, " 1000BASE-T", sizeof(comp));
	if (id[3] & BIT(4))
		strlcat(comp, " 10GBASE-SR", sizeof(comp));
	if (id[3] & BIT(5))
		strlcat(comp, " 10GBASE-LR", sizeof(comp));
	dev_info(dev, "SFP slot %d (front port %d): %s %s rev %s SN %s,%s %u MBd, %u nm%s\n",
		 slot, slot + 5, vendor, pn, rev, sn, comp[0] ? comp : " (no 1G/10G code)",
		 id[12] * 100, (id[60] << 8) | id[61], cc == id[63] ? "" : " (bad CC_BASE)");
}

static void cpld_sfp_id_work(struct work_struct *work)
{
	struct cpld_sfp_slot *s = container_of(to_delayed_work(work),
					       struct cpld_sfp_slot, id_work);

	if (s->led_on) {	/* end of the 2 s insertion flash */
		cpld_sfp_led(s->c, s->slot, false);
		s->led_on = false;
	}
	if (s->c->muxc)
		cpld_sfp_identify(s->c, s->slot);
}

static void cpld_sfp_report(struct msm720_cpld *c, int slot, bool present)
{
	char ev_slot[16], ev_present[20];
	char *envp[] = { ev_slot, ev_present, NULL };

	snprintf(ev_slot, sizeof(ev_slot), "SFP_SLOT=%d", slot);
	snprintf(ev_present, sizeof(ev_present), "SFP_PRESENT=%d", present);
	dev_info(&c->client->dev, "SFP slot %d (front port %d): module %s\n", slot, slot + 5,
		 present ? "inserted" : "removed");
	kobject_uevent_env(&c->client->dev.kobj, KOBJ_CHANGE, envp);
	if (present) {
		/* light the port's LEDs for 2 s, then identify the module */
		cpld_sfp_led(c, slot, true);
		c->sfp[slot].led_on = true;
		mod_delayed_work(system_wq, &c->sfp[slot].id_work, SFP_ID_DELAY);
	}
}

/* SFP presence change: ack the latch, then report what changed */
static irqreturn_t cpld_irq2(int irq, void *data)
{
	struct msm720_cpld *c = data;
	int v = cpld_read(c, CPLD_REG_IRQ2);
	int st, slot;
	u8 now, diff;

	if (v >= 0 && (v & 0x80))
		cpld_write(c, CPLD_REG_IRQ2, v & 0x7f);
	mutex_lock(&c->sfp_lock);
	st = cpld_read(c, CPLD_REG_SFP_STAT);
	if (st >= 0) {
		now = st & CPLD_SFP_SLOTS;
		diff = now ^ c->sfp_empty;
		c->sfp_empty = now;
		for (slot = 0; slot < 2; slot++)
			if (diff & BIT(slot))
				cpld_sfp_report(c, slot, !(now & BIT(slot)));
		if (!diff && irq)
			dev_info_ratelimited(&c->client->dev,
					     "IRQ2, 0x0c = 0x%02x 0x0d = 0x%02x\n",
					     st, v);
	}
	mutex_unlock(&c->sfp_lock);
	return IRQ_HANDLED;
}

static ssize_t registers_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct msm720_cpld *c = i2c_get_clientdata(to_i2c_client(dev));
	int i, len = 0, v;

	for (i = 0; i < CPLD_NREGS; i++) {
		v = cpld_read(c, i);
		len += sysfs_emit_at(buf, len, "%s%02x", (i % 16) ? " " : (i ? "\n" : ""),
				     v < 0 ? 0xee : v);
	}
	len += sysfs_emit_at(buf, len, "\n");
	return len;
}
static DEVICE_ATTR_RO(registers);

/* Port LED mode: "act", "fdx" or "spd" (also accepts 0/1/2); "unset" until first set. */
static ssize_t port_led_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct msm720_cpld *c = i2c_get_clientdata(to_i2c_client(dev));
	int m = c->led_mode;

	return sysfs_emit(buf, "%s\n", m < 0 ? "unset" : cpld_led_mode_names[m]);
}

static ssize_t port_led_mode_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct msm720_cpld *c = i2c_get_clientdata(to_i2c_client(dev));
	int m = sysfs_match_string(cpld_led_mode_names, buf);
	int ret;

	if (m < 0 && kstrtoint(buf, 0, &m))
		return -EINVAL;
	ret = cpld_set_led_mode(c, m);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(port_led_mode);

/* "slot0 slot1", 1 = module present */
static ssize_t sfp_present_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct msm720_cpld *c = i2c_get_clientdata(to_i2c_client(dev));
	int v = cpld_read(c, CPLD_REG_SFP_STAT);

	if (v < 0)
		return v;
	return sysfs_emit(buf, "%d %d\n", !(v & 1), !(v & 2));
}
static DEVICE_ATTR_RO(sfp_present);

/* read: "slot0 slot1" TX_DISABLE (1 = laser off); write: "SLOT 0|1" */
static ssize_t sfp_tx_disable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct msm720_cpld *c = i2c_get_clientdata(to_i2c_client(dev));
	int v = cpld_read(c, CPLD_REG_SFP_CTRL);

	if (v < 0)
		return v;
	return sysfs_emit(buf, "%d %d\n", v & 1, !!(v & 2));
}

static ssize_t sfp_tx_disable_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct msm720_cpld *c = i2c_get_clientdata(to_i2c_client(dev));
	unsigned int slot, off;
	int v, ret;

	if (sscanf(buf, "%u %u", &slot, &off) != 2 || slot > 1 || off > 1)
		return -EINVAL;
	mutex_lock(&c->lock);
	v = cpld_read(c, CPLD_REG_SFP_CTRL);
	ret = v;
	if (v >= 0) {
		v = off ? (v | BIT(slot)) : (v & ~BIT(slot));
		ret = cpld_write(c, CPLD_REG_SFP_CTRL, v);
	}
	mutex_unlock(&c->lock);
	return ret < 0 ? ret : count;
}
static DEVICE_ATTR_RW(sfp_tx_disable);

/* sfpN_eeprom: 512 bytes, A0h page (0x50) at 0..255, A2h page (0x51) at 256..511 */
static ssize_t cpld_sfp_eeprom_read(struct kobject *kobj, int slot, char *buf,
				    loff_t pos, size_t count)
{
	struct msm720_cpld *c = i2c_get_clientdata(to_i2c_client(kobj_to_dev(kobj)));
	size_t done = 0;
	int ret;

	if (!c->muxc)
		return -ENODEV;
	if (!cpld_sfp_present(c, slot))
		return -ENODEV;
	while (done < count && pos + done < 512) {
		loff_t p = pos + done;
		size_t n = min_t(size_t, count - done, 256 - (p & 255));

		ret = cpld_sfp_read(c, slot, p < 256 ? SFP_ADDR_A0 : SFP_ADDR_A2,
				    p & 255, buf + done, n);
		if (ret)
			return done ? done : ret;
		done += n;
	}
	return done;
}

static ssize_t sfp0_eeprom_read(struct file *f, struct kobject *kobj, const struct bin_attribute *a,
				char *buf, loff_t pos, size_t count)
{
	return cpld_sfp_eeprom_read(kobj, 0, buf, pos, count);
}

static ssize_t sfp1_eeprom_read(struct file *f, struct kobject *kobj, const struct bin_attribute *a,
				char *buf, loff_t pos, size_t count)
{
	return cpld_sfp_eeprom_read(kobj, 1, buf, pos, count);
}

static BIN_ATTR_RO(sfp0_eeprom, 512);
static BIN_ATTR_RO(sfp1_eeprom, 512);

static struct attribute *cpld_attrs[] = {
	&dev_attr_registers.attr,
	&dev_attr_port_led_mode.attr,
	&dev_attr_sfp_present.attr,
	&dev_attr_sfp_tx_disable.attr,
	NULL
};

static const struct bin_attribute *const cpld_bin_attrs[] = {
	&bin_attr_sfp0_eeprom,
	&bin_attr_sfp1_eeprom,
	NULL
};

static const struct attribute_group cpld_group = {
	.attrs = cpld_attrs,
	.bin_attrs = cpld_bin_attrs,
};
__ATTRIBUTE_GROUPS(cpld);

/*
 * Parent bus of the module EEPROMs: DT "sfp-i2c-bus", else the other fsl-i2c
 * controller (i2c@3000).
 */
static struct i2c_adapter *cpld_sfp_parent(struct device *dev)
{
	struct device_node *own = dev->of_node->parent, *np, *soc;
	struct i2c_adapter *adap = NULL;

	np = of_parse_phandle(dev->of_node, "sfp-i2c-bus", 0);
	soc = (!np && own) ? of_get_parent(own) : NULL;
	if (soc) {
		for_each_child_of_node(soc, np)
			if (np != own && of_device_is_compatible(np, "fsl-i2c") &&
			    of_device_is_available(np))
				break;
		of_node_put(soc);
	}
	if (np) {
		adap = of_get_i2c_adapter_by_node(np);
		of_node_put(np);
	}
	return adap;
}

static void cpld_sfp_cleanup(void *data)
{
	struct msm720_cpld *c = data;
	int i;

	for (i = 0; i < 2; i++) {
		cancel_delayed_work_sync(&c->sfp[i].id_work);
		if (c->sfp[i].led_on)
			cpld_sfp_led(c, i, false);
	}
	if (c->muxc) {
		struct i2c_adapter *parent = c->muxc->parent;

		i2c_mux_del_adapters(c->muxc);
		i2c_put_adapter(parent);
	}
}

static void cpld_sfp_mux_init(struct msm720_cpld *c)
{
	struct device *dev = &c->client->dev;
	struct i2c_adapter *parent = cpld_sfp_parent(dev);
	struct i2c_mux_core *muxc;
	int i, ret;

	if (!parent) {
		dev_warn(dev, "SFP EEPROM bus not found (probe deferred or missing): no module mux\n");
		return;
	}
	muxc = i2c_mux_alloc(parent, dev, 2, 0, I2C_MUX_LOCKED, cpld_sfp_select, NULL);
	if (!muxc) {
		i2c_put_adapter(parent);
		return;
	}
	muxc->priv = c;
	for (i = 0; i < 2; i++) {
		ret = i2c_mux_add_adapter(muxc, 0, i);
		if (ret) {
			dev_warn(dev, "SFP mux channel %d: %d\n", i, ret);
			break;
		}
	}
	if (!muxc->num_adapters) {
		i2c_put_adapter(parent);
		return;
	}
	c->muxc = muxc;
	dev_info(dev, "SFP EEPROM mux on %s: slot 0 = %s, slot 1 = %s\n", dev_name(&parent->dev),
		 dev_name(&muxc->adapter[0]->dev),
		 muxc->num_adapters > 1 ? dev_name(&muxc->adapter[1]->dev) : "-");
}

static int msm720_cpld_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct msm720_cpld *c;
	int id, ver, led, irq, ret, i;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return -ENODEV;

	c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->client = client;
	mutex_init(&c->lock);
	mutex_init(&c->sfp_lock);
	c->sfp_sel = -1;
	c->led_mode = -1;
	i2c_set_clientdata(client, c);

	id = cpld_read(c, CPLD_REG_ID);
	ver = cpld_read(c, CPLD_REG_VER);
	led = cpld_read(c, CPLD_REG_LED);
	if (id < 0 || ver < 0 || led < 0)
		return dev_err_probe(dev, -ENODEV, "CPLD not responding\n");
	c->led = led;	/* keep whatever the boot loader left on */
	dev_info(dev, "MSM720 CPLD: hw id %d, board rev %d, cpld rev %d, leds 0x%02x\n",
		 id >> 6, (id >> 4) & 3, ver & 0xf, led);

	c->gc.label = "msm720-cpld";
	c->gc.parent = dev;
	c->gc.owner = THIS_MODULE;
	c->gc.base = -1;
	c->gc.ngpio = CPLD_NGPIO;
	c->gc.can_sleep = true;
	c->gc.get_direction = cpld_gpio_get_direction;
	c->gc.direction_input = cpld_gpio_direction_input;
	c->gc.direction_output = cpld_gpio_direction_output;
	c->gc.get = cpld_gpio_get;
	c->gc.set = cpld_gpio_set;
	ret = devm_gpiochip_add_data(dev, &c->gc, c);
	if (ret)
		return dev_err_probe(dev, ret, "gpiochip\n");

	/*
	 * Child nodes (the gpio-keys-polled Clear button) are not published
	 * by the mpc85xx board code, whose match list lacks gpio-keys-polled:
	 * create them here, once our GPIOs exist.
	 */
	ret = devm_of_platform_populate(dev);
	if (ret)
		dev_warn(dev, "child devices: %d\n", ret);

	c->input = devm_input_allocate_device(dev);
	if (c->input) {
		c->input->name = "msm720-cpld LED-mode button";
		c->input->phys = "msm720-cpld/input0";
		c->input->id.bustype = BUS_I2C;
		input_set_capability(c->input, EV_KEY, KEY_LIGHTS_TOGGLE);
		if (input_register_device(c->input))
			c->input = NULL;
	}

	irq = of_irq_get(dev->of_node, 0);
	if (irq > 0) {
		ret = devm_request_threaded_irq(dev, irq, NULL, cpld_mode_irq,
						IRQF_ONESHOT | IRQF_TRIGGER_RISING,
						"msm720-cpld-mode", c);
		if (ret)
			dev_warn(dev, "LED-mode irq %d: %d\n", irq, ret);
	}
	/* cleanup is registered before IRQ2, so it runs after the IRQ is freed */
	for (i = 0; i < 2; i++) {
		c->sfp[i].c = c;
		c->sfp[i].slot = i;
		INIT_DELAYED_WORK(&c->sfp[i].id_work, cpld_sfp_id_work);
	}
	cpld_sfp_mux_init(c);
	ret = devm_add_action_or_reset(dev, cpld_sfp_cleanup, c);
	if (ret)
		return ret;

	/* SFP slots: ack a stale latch, then record the current presence */
	ret = cpld_read(c, CPLD_REG_IRQ2);
	if (ret >= 0 && (ret & 0x80))
		cpld_write(c, CPLD_REG_IRQ2, ret & 0x7f);
	ret = cpld_read(c, CPLD_REG_SFP_STAT);
	c->sfp_empty = ret < 0 ? CPLD_SFP_SLOTS : (ret & CPLD_SFP_SLOTS);
	dev_info(dev, "SFP slots: %s / %s\n", (c->sfp_empty & 1) ? "empty" : "module",
		 (c->sfp_empty & 2) ? "empty" : "module");

	irq = of_irq_get(dev->of_node, 1);
	if (irq > 0) {
		ret = devm_request_threaded_irq(dev, irq, NULL, cpld_irq2,
						IRQF_ONESHOT | IRQF_TRIGGER_RISING,
						"msm720-cpld-irq2", c);
		if (ret) {
			dev_warn(dev, "irq2 %d: %d\n", irq, ret);
		} else {
			ret = cpld_read(c, CPLD_REG_SFP_CTRL);
			if (ret >= 0 && (ret & CPLD_SFP_IRQ_MASK))
				cpld_write(c, CPLD_REG_SFP_CTRL, ret & ~CPLD_SFP_IRQ_MASK);
			/* catch a change between the presence read and the unmask */
			cpld_irq2(0, c);
		}
	}
	/* identify modules already present at probe */
	for (i = 0; i < 2; i++)
		if (c->muxc && !(c->sfp_empty & BIT(i)))
			mod_delayed_work(system_wq, &c->sfp[i].id_work, 0);
	return 0;
}

static const struct of_device_id msm720_cpld_of_match[] = {
	{ .compatible = "hpe,msm720-cpld" },
	{ }
};
MODULE_DEVICE_TABLE(of, msm720_cpld_of_match);

static const struct i2c_device_id msm720_cpld_id[] = {
	{ "msm720-cpld" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, msm720_cpld_id);

static struct i2c_driver msm720_cpld_driver = {
	.driver = {
		.name = "msm720-cpld",
		.of_match_table = msm720_cpld_of_match,
		.dev_groups = cpld_groups,
	},
	.probe = msm720_cpld_probe,
	.id_table = msm720_cpld_id,
};
module_i2c_driver(msm720_cpld_driver);

MODULE_DESCRIPTION("HP MSM720 board CPLD (LEDs, buttons, SFP slot presence and EEPROM mux)");
MODULE_LICENSE("GPL");
