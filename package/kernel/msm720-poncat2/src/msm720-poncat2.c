// SPDX-License-Identifier: GPL-2.0-only
/*
 * HP MSM720: management of the on-board Marvell 98DX3133 ("PONCat2",
 * Prestera xCat2 family) switch through its SMI slave interface (MDIO
 * address 0 on the eTSEC1 MDIO bus).
 *
 * SMI slave protocol:
 *   write: MDIO regs 0/1 = address hi/lo, 2/3 = data hi/lo
 *          (the write starts on reg 3)
 *   read:  MDIO regs 4/5 = address hi/lo, poll reg 0x1f bit 1 (ready),
 *          data in regs 6 (hi) / 7 (lo)
 *
 * The boot loader clears DeviceEn (switch reg 0x58 bit 0) before starting
 * the kernel. The driver splits the ports into isolated groups from the
 * device tree, then sets DeviceEn again. It is not a DSA driver: the
 * switch forwards with its defaults inside each group.
 *
 * sysfs sfp_media sets the media of combo ports 5/6 (88E1543 PHY 0x11/0x13
 * behind the switch's SMI1 master): write "PORT MODE" with PORT 5 or 6 and
 * MODE 1000base-x, sgmii or default; read gives one line per port.
 * "default" restores the power-on mode (page 18 reg 20 = 0x0007), in which
 * the RJ45 side of the port works.
 *
 * debugfs msm720-poncat2/reg (write "ADDR" or "ADDR VALUE" in hex, read
 * back "ADDR VALUE") and msm720-poncat2/ports (link state per port) are
 * for debugging.
 */
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/mdio.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/phy.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#define PC2_REG_DEVICE_ID	0x4c
#define PC2_REG_VENDOR_ID	0x50
#define PC2_REG_GLOBAL_CTRL	0x58
#define PC2_GLOBAL_DEVICE_EN	BIT(0)

#define SMI_WR_ADDR_HI	0
#define SMI_WR_ADDR_LO	1
#define SMI_WR_DATA_HI	2
#define SMI_WR_DATA_LO	3
#define SMI_RD_ADDR_HI	4
#define SMI_RD_ADDR_LO	5
#define SMI_RD_DATA_HI	6
#define SMI_RD_DATA_LO	7
#define SMI_STATUS	0x1f
#define SMI_STATUS_RDY	BIT(1)

#define PC2_COMBO_PORTS	2	/* front ports 5/6 */

struct pc2 {
	struct mdio_device *mdiodev;
	struct mutex lock;	/* one SMI slave transaction */
	struct mutex phy_lock;	/* whole PHY page sequences on SMI1 */
	const char *media[PC2_COMBO_PORTS];
	struct dentry *dbg;
	u32 dbg_addr, dbg_val;
	int dbg_err;
};

static int smi_wait(struct pc2 *pc)
{
	struct mii_bus *bus = pc->mdiodev->bus;
	int addr = pc->mdiodev->addr, i, v;

	for (i = 0; i < 1000; i++) {
		v = __mdiobus_read(bus, addr, SMI_STATUS);
		if (v < 0)
			return v;
		if (v & SMI_STATUS_RDY)
			return 0;
		if (i > 10)
			usleep_range(10, 50);
	}
	return -ETIMEDOUT;
}

static int pc2_read(struct pc2 *pc, u32 reg, u32 *val)
{
	struct mii_bus *bus = pc->mdiodev->bus;
	int addr = pc->mdiodev->addr, hi, lo, ret;

	mutex_lock(&pc->lock);
	mutex_lock(&bus->mdio_lock);
	ret = __mdiobus_write(bus, addr, SMI_RD_ADDR_HI, reg >> 16);
	if (!ret)
		ret = __mdiobus_write(bus, addr, SMI_RD_ADDR_LO, reg & 0xffff);
	if (!ret)
		ret = smi_wait(pc);
	if (!ret) {
		hi = __mdiobus_read(bus, addr, SMI_RD_DATA_HI);
		lo = __mdiobus_read(bus, addr, SMI_RD_DATA_LO);
		if (hi < 0 || lo < 0)
			ret = hi < 0 ? hi : lo;
		else
			*val = (u32)hi << 16 | lo;
	}
	mutex_unlock(&bus->mdio_lock);
	mutex_unlock(&pc->lock);
	return ret;
}

static int pc2_write(struct pc2 *pc, u32 reg, u32 val)
{
	struct mii_bus *bus = pc->mdiodev->bus;
	int addr = pc->mdiodev->addr, ret;

	mutex_lock(&pc->lock);
	mutex_lock(&bus->mdio_lock);
	ret = __mdiobus_write(bus, addr, SMI_WR_ADDR_HI, reg >> 16);
	if (!ret)
		ret = __mdiobus_write(bus, addr, SMI_WR_ADDR_LO, reg & 0xffff);
	if (!ret)
		ret = __mdiobus_write(bus, addr, SMI_WR_DATA_HI, val >> 16);
	if (!ret)
		ret = __mdiobus_write(bus, addr, SMI_WR_DATA_LO, val & 0xffff);
	if (!ret)
		ret = smi_wait(pc);
	mutex_unlock(&bus->mdio_lock);
	mutex_unlock(&pc->lock);
	return ret;
}

static int pc2_rmw(struct pc2 *pc, u32 reg, u32 mask, u32 set)
{
	u32 v;
	int ret = pc2_read(pc, reg, &v);

	if (ret)
		return ret;
	return pc2_write(pc, reg, (v & ~mask) | set);
}

/*
 * PHY access through the switch's SMI1 master:
 *   0x05004054 = reg << 21 | phy << 16 | data; bit 26 = read,
 *   bit 27 = read valid, bit 28 = busy.
 *   0x05004034 bit 7 is set around manual accesses, as the stock boot
 *   loader does (probably to pause the switch's own PHY polling).
 *   Marvell page register 22.
 */
#define PC2_SMI1_MGMT		0x05004054
#define PC2_SMI1_CTRL		0x05004034
#define PC2_SMI_CTRL_MANUAL	BIT(7)
#define PC2_SMI_READ		BIT(26)
#define PC2_SMI_READ_VALID	BIT(27)
#define PC2_SMI_BUSY		BIT(28)
#define PHY_PAGE		22
#define PHY_MODE_DEFAULT	0x0007	/* page 18 reg 20 at power-on (RJ45 side usable) */

static const u8 pc2_combo_phy[PC2_COMBO_PORTS] = { 0x11, 0x13 };

static int pc2_smi1_idle(struct pc2 *pc)
{
	u32 v;
	int i, ret;

	for (i = 0; i < 100; i++) {
		ret = pc2_read(pc, PC2_SMI1_MGMT, &v);
		if (ret || !(v & PC2_SMI_BUSY))
			return ret;
		usleep_range(50, 100);
	}
	return -ETIMEDOUT;
}

static int pc2_phy_write(struct pc2 *pc, u8 phy, u8 reg, u16 val)
{
	int ret = pc2_smi1_idle(pc);

	if (!ret)
		ret = pc2_write(pc, PC2_SMI1_MGMT, (u32)reg << 21 | (u32)phy << 16 | val);
	if (!ret)
		ret = pc2_smi1_idle(pc);
	return ret;
}

static int pc2_phy_read(struct pc2 *pc, u8 phy, u8 reg, u16 *val)
{
	u32 v;
	int i, ret = pc2_smi1_idle(pc);

	if (!ret)
		ret = pc2_write(pc, PC2_SMI1_MGMT, PC2_SMI_READ | (u32)reg << 21 | (u32)phy << 16);
	for (i = 0; !ret && i < 100; i++) {
		ret = pc2_read(pc, PC2_SMI1_MGMT, &v);
		if (!ret && (v & PC2_SMI_READ_VALID)) {
			*val = v & 0xffff;
			return 0;
		}
		usleep_range(50, 100);
	}
	return ret ? ret : -ETIMEDOUT;
}

struct pc2_phy_op { u8 page, reg; u16 val; };

/* Program PHY page 18 reg 20 (mode) with a software reset, unless it already holds mode. */
static int pc2_phy_set_mode(struct pc2 *pc, u8 phy, u16 mode)
{
	u16 v;
	int i, ret;

	ret = pc2_phy_write(pc, phy, PHY_PAGE, 18);
	if (!ret)
		ret = pc2_phy_read(pc, phy, 20, &v);
	if (ret || v == mode)
		return ret;
	ret = pc2_phy_write(pc, phy, 20, mode | BIT(15));
	for (i = 0; !ret && i < 100; i++) {
		ret = pc2_phy_read(pc, phy, 20, &v);
		if (!ret && !(v & BIT(15)))
			return v == mode ? 0 : -EIO;
		usleep_range(1000, 2000);
	}
	return ret ? ret : -ETIMEDOUT;
}

static int pc2_sfp_media_set(struct pc2 *pc, int idx, const char *media)
{
	static const struct pc2_phy_op fx[] = {
		{ 1, 4, 0x0020 }, { 1, 0, 0x9340 }, { 0, 0, 0x9140 },
	}, sgmii[] = {
		{ 1, 4, 0x0000 }, { 1, 0, 0x9140 }, { 0, 0, 0x9140 },
	};
	const struct pc2_phy_op *ops = NULL;
	const char *name = NULL;	/* NULL = default */
	u8 phy = pc2_combo_phy[idx];
	int i, n = 0, ret, ret2;
	u32 ctrl;
	u16 mode;

	if (!strcmp(media, "1000base-x")) {
		mode = 0x0227;
		ops = fx;
		n = ARRAY_SIZE(fx);
		name = "1000base-x";
	} else if (!strcmp(media, "sgmii")) {
		mode = 0x0226;
		ops = sgmii;
		n = ARRAY_SIZE(sgmii);
		name = "sgmii";
	} else if (!strcmp(media, "default")) {
		mode = PHY_MODE_DEFAULT;
	} else {
		return -EINVAL;
	}

	mutex_lock(&pc->phy_lock);
	ret = pc2_read(pc, PC2_SMI1_CTRL, &ctrl);
	if (!ret)
		ret = pc2_write(pc, PC2_SMI1_CTRL, ctrl | PC2_SMI_CTRL_MANUAL);
	if (ret)
		goto out;
	ret = pc2_phy_set_mode(pc, phy, mode);
	for (i = 0; !ret && i < n; i++) {
		ret = pc2_phy_write(pc, phy, PHY_PAGE, ops[i].page);
		if (!ret)
			ret = pc2_phy_write(pc, phy, ops[i].reg, ops[i].val);
	}
	ret2 = pc2_phy_write(pc, phy, PHY_PAGE, 0);
	if (!ret)
		ret = ret2;
	ret2 = pc2_write(pc, PC2_SMI1_CTRL, ctrl);
	if (!ret)
		ret = ret2;
out:
	mutex_unlock(&pc->phy_lock);
	if (!ret)
		pc->media[idx] = name;
	dev_info(&pc->mdiodev->dev, "port %d (PHY 0x%02x): media %s%s (%d)\n", idx + 5, phy, media,
		 ret ? " failed" : "", ret);
	return ret;
}

static ssize_t sfp_media_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pc2 *pc = dev_get_drvdata(dev);
	int i, len = 0, ret;
	u32 ctrl;
	u16 v;

	for (i = 0; i < PC2_COMBO_PORTS; i++) {
		mutex_lock(&pc->phy_lock);
		ret = pc2_read(pc, PC2_SMI1_CTRL, &ctrl);
		if (!ret)
			ret = pc2_write(pc, PC2_SMI1_CTRL, ctrl | PC2_SMI_CTRL_MANUAL);
		if (!ret) {
			ret = pc2_phy_write(pc, pc2_combo_phy[i], PHY_PAGE, 18);
			if (!ret)
				ret = pc2_phy_read(pc, pc2_combo_phy[i], 20, &v);
			pc2_phy_write(pc, pc2_combo_phy[i], PHY_PAGE, 0);
			pc2_write(pc, PC2_SMI1_CTRL, ctrl);
		}
		mutex_unlock(&pc->phy_lock);
		if (ret)
			len += sysfs_emit_at(buf, len, "%d %s error %d\n", i + 5,
					     pc->media[i] ?: "default", ret);
		else
			len += sysfs_emit_at(buf, len, "%d %s p18r20=0x%04x\n", i + 5,
					     pc->media[i] ?: "default", v);
	}
	return len;
}

static ssize_t sfp_media_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct pc2 *pc = dev_get_drvdata(dev);
	char media[16];
	unsigned int port;
	int ret;

	if (sscanf(buf, "%u %15s", &port, media) != 2 || port < 5 || port > 6)
		return -EINVAL;
	ret = pc2_sfp_media_set(pc, port - 5, media);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(sfp_media);

static struct attribute *pc2_attrs[] = {
	&dev_attr_sfp_media.attr,
	NULL
};
ATTRIBUTE_GROUPS(pc2);

/*
 * debugfs "reg": write "ADDR" or "ADDR VALUE" (hex); read returns
 * "ADDR VALUE" of the last access
 */
static ssize_t dbg_reg_write(struct file *f, const char __user *ubuf, size_t len, loff_t *ppos)
{
	struct pc2 *pc = f->private_data;
	char buf[48];
	u32 a, v;
	int n;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = 0;
	n = sscanf(buf, "%x %x", &a, &v);
	if (n < 1)
		return -EINVAL;
	pc->dbg_addr = a;
	if (n == 2) {
		pc->dbg_err = pc2_write(pc, a, v);
		if (pc->dbg_err)
			return pc->dbg_err;
	}
	pc->dbg_err = pc2_read(pc, a, &pc->dbg_val);
	return pc->dbg_err ? pc->dbg_err : len;
}

static ssize_t dbg_reg_read(struct file *f, char __user *ubuf, size_t len, loff_t *ppos)
{
	struct pc2 *pc = f->private_data;
	char buf[48];
	int n = scnprintf(buf, sizeof(buf), "0x%08x 0x%08x\n", pc->dbg_addr, pc->dbg_val);

	return simple_read_from_buffer(ubuf, len, ppos, buf, n);
}

static const struct file_operations dbg_reg_fops = {
	.open = simple_open,
	.read = dbg_reg_read,
	.write = dbg_reg_write,
	.llseek = default_llseek,
};

/*
 * Port MAC registers at 0x0a800000 + port * 0x400; +0x10 status: bit 0
 * link, bit 1 1000M, bit 2 100M, bit 3 full duplex. Front ports 1-4 =
 * switch ports 0-3, 5/6 = ports 26/27, ports 24/25 = uplinks to
 * eTSEC2/eTSEC3. First MIB counter of ports 0-3 at 0x04010000 + p * 0x80,
 * of ports 26/27 at 0x09340000 / 0x09360000.
 */
#define PC2_PORT_BASE(p)	(0x0a800000 + (p) * 0x400)
#define PC2_PORT_STATUS		0x10

static const struct { const char *name; u8 port; u32 mib; } pc2_ports[] = {
	{ "1", 0, 0x04010000 }, { "2", 1, 0x04010080 },
	{ "3", 2, 0x04010100 }, { "4", 3, 0x04010180 },
	{ "5", 26, 0x09340000 }, { "6", 27, 0x09360000 },
	{ "cpu0", 24, 0 }, { "cpu1", 25, 0 },
};

static int dbg_ports_show(struct seq_file *s, void *unused)
{
	struct pc2 *pc = s->private;
	u32 st, mib;
	int i;

	seq_puts(s, "front  sw  status      link speed duplex  mib0\n");
	for (i = 0; i < ARRAY_SIZE(pc2_ports); i++) {
		if (pc2_read(pc, PC2_PORT_BASE(pc2_ports[i].port) + PC2_PORT_STATUS, &st))
			return -EIO;
		mib = 0;
		if (pc2_ports[i].mib && pc2_read(pc, pc2_ports[i].mib, &mib))
			return -EIO;
		seq_printf(s, "%-5s %3u  0x%08x  %-4s %5s %-6s  0x%08x\n",
			   pc2_ports[i].name, pc2_ports[i].port, st,
			   st & BIT(0) ? "up" : "down",
			   !(st & BIT(0)) ? "-" : st & BIT(1) ? "1000" : st & BIT(2) ? "100" : "10",
			   !(st & BIT(0)) ? "-" : st & BIT(3) ? "full" : "half", mib);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(dbg_ports);

/*
 * Port isolation: 0x01e40004 + src * 0x10 is the bitmap of destination
 * ports src may forward to (default 0x0fffffff). It is enforced only with
 * both 0x018001f0 bit 28 and VLAN 1 word 2 bit 21 set.
 * DT: "hpe,port-group-N" = <cpu-port member-ports...>; ports of one group
 * only reach each other.
 */
#define PC2_ISO(p)		(0x01e40004 + (p) * 0x10)
#define PC2_ISO_ENABLE_REG	0x018001f0
#define PC2_ISO_ENABLE		BIT(28)
#define PC2_VLAN_DATA(w)	(0x0a000100 + (w) * 4)
#define PC2_VLAN_CTRL		0x0a000118
#define PC2_VLAN_READ		0x8000
#define PC2_VLAN_WRITE		0x9000
#define PC2_VLAN_TRIGGER	BIT(15)
#define PC2_VLAN_ISO_EN		BIT(21)		/* word 2 */
#define PC2_NPORTS		28

static int pc2_vlan_wait(struct pc2 *pc)
{
	u32 v;
	int i, ret;

	for (i = 0; i < 100; i++) {
		ret = pc2_read(pc, PC2_VLAN_CTRL, &v);
		if (ret || !(v & PC2_VLAN_TRIGGER))
			return ret;
		usleep_range(100, 200);
	}
	return -ETIMEDOUT;
}

/*
 * Read-modify-write word 2 of a VLAN table entry; only words 2-5 are
 * written back. An entry that does not look valid (word 2 bit 1 clear or
 * no membership bits in words 3-5) is left alone, so a failed read can
 * never replace VLAN 1 with an empty entry.
 */
static int pc2_vlan_rmw_w2(struct pc2 *pc, u16 vid, u32 clr, u32 set)
{
	u32 d[6];
	int i, ret;

	ret = pc2_write(pc, PC2_VLAN_CTRL, PC2_VLAN_READ | vid);
	ret = ret ?: pc2_vlan_wait(pc);
	for (i = 2; !ret && i < 6; i++)
		ret = pc2_read(pc, PC2_VLAN_DATA(i), &d[i]);
	if (ret)
		return ret;
	if (!(d[2] & BIT(1)) || !(d[3] | d[4] | d[5])) {
		dev_err(&pc->mdiodev->dev, "VLAN %u entry looks invalid (%08x %08x %08x %08x), not touched\n",
			vid, d[2], d[3], d[4], d[5]);
		return -EIO;
	}
	if (((d[2] & ~clr) | set) == d[2])
		return 0;
	d[2] = (d[2] & ~clr) | set;
	for (i = 2; !ret && i < 6; i++)
		ret = pc2_write(pc, PC2_VLAN_DATA(i), d[i]);
	ret = ret ?: pc2_write(pc, PC2_VLAN_CTRL, PC2_VLAN_WRITE | vid);
	return ret ?: pc2_vlan_wait(pc);
}

static int pc2_setup_groups(struct pc2 *pc)
{
	struct device_node *np = pc->mdiodev->dev.of_node;
	u32 ports[PC2_NPORTS], mask;
	char prop[24];
	int g, n, i, ret, groups = 0;

	for (g = 0; g < 4; g++) {
		snprintf(prop, sizeof(prop), "hpe,port-group-%d", g);
		n = of_property_read_variable_u32_array(np, prop, ports, 1, PC2_NPORTS);
		if (n <= 0)
			continue;
		mask = 0;
		for (i = 0; i < n; i++)
			if (ports[i] < PC2_NPORTS)
				mask |= BIT(ports[i]);
		for (i = 0; i < n; i++) {
			if (ports[i] >= PC2_NPORTS)
				continue;
			ret = pc2_write(pc, PC2_ISO(ports[i]), mask);
			if (ret)
				return ret;
		}
		dev_info(&pc->mdiodev->dev,
			 "port group %d: mask 0x%07x (cpu port %u)\n",
			 g, mask, ports[0]);
		groups++;
	}
	if (!groups)
		return 0;
	ret = pc2_vlan_rmw_w2(pc, 1, 0, PC2_VLAN_ISO_EN);
	return ret ?: pc2_rmw(pc, PC2_ISO_ENABLE_REG, 0, PC2_ISO_ENABLE);
}

static int pc2_probe(struct mdio_device *mdiodev)
{
	struct device *dev = &mdiodev->dev;
	struct pc2 *pc;
	u32 id, vendor, gc;
	int ret;

	pc = devm_kzalloc(dev, sizeof(*pc), GFP_KERNEL);
	if (!pc)
		return -ENOMEM;
	pc->mdiodev = mdiodev;
	mutex_init(&pc->lock);
	mutex_init(&pc->phy_lock);
	dev_set_drvdata(dev, pc);

	ret = pc2_read(pc, PC2_REG_DEVICE_ID, &id);
	if (!ret)
		ret = pc2_read(pc, PC2_REG_VENDOR_ID, &vendor);
	if (!ret)
		ret = pc2_read(pc, PC2_REG_GLOBAL_CTRL, &gc);
	if (ret)
		return dev_err_probe(dev, ret, "SMI access failed\n");
	if (vendor != 0x11ab)
		return dev_err_probe(dev, -ENODEV,
				     "unexpected vendor 0x%08x (device 0x%08x)\n",
				     vendor, id);
	dev_info(dev, "Marvell Prestera device id 0x%08x, global control 0x%08x\n", id, gc);

	/* split the ports before forwarding is (re-)enabled, so groups are never bridged */
	ret = pc2_setup_groups(pc);
	if (ret) {
		/* never forward without the isolation the device tree asks for */
		if (gc & PC2_GLOBAL_DEVICE_EN)
			pc2_rmw(pc, PC2_REG_GLOBAL_CTRL, PC2_GLOBAL_DEVICE_EN, 0);
		return dev_err_probe(dev, ret, "port group setup failed, switch left disabled\n");
	}

	if (!(gc & PC2_GLOBAL_DEVICE_EN)) {
		ret = pc2_rmw(pc, PC2_REG_GLOBAL_CTRL, 0, PC2_GLOBAL_DEVICE_EN);
		if (ret)
			return dev_err_probe(dev, ret, "cannot set DeviceEn\n");
		dev_info(dev, "DeviceEn set (was cleared by the boot loader)\n");
	}

	pc->dbg = debugfs_create_dir("msm720-poncat2", NULL);
	debugfs_create_file("reg", 0600, pc->dbg, pc, &dbg_reg_fops);
	debugfs_create_file("ports", 0400, pc->dbg, pc, &dbg_ports_fops);
	return 0;
}

static void pc2_remove(struct mdio_device *mdiodev)
{
	struct pc2 *pc = dev_get_drvdata(&mdiodev->dev);

	/* the switch keeps its isolation and forwarding state */
	debugfs_remove_recursive(pc->dbg);
}

static const struct of_device_id pc2_of_match[] = {
	{ .compatible = "marvell,98dx3133-smi" },
	{ }
};
MODULE_DEVICE_TABLE(of, pc2_of_match);

static struct mdio_driver pc2_driver = {
	.probe = pc2_probe,
	.remove = pc2_remove,
	.mdiodrv.driver = {
		.name = "msm720-poncat2",
		.dev_groups = pc2_groups,
		.of_match_table = pc2_of_match,
	},
};

mdio_module_driver(pc2_driver);

MODULE_DESCRIPTION("HP MSM720 Marvell 98DX3133 (PONCat2) switch management over SMI");
MODULE_LICENSE("GPL");
