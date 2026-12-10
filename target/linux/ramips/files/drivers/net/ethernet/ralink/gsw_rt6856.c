// SPDX-License-Identifier: GPL-2.0-only
/*
 * Ralink RT6856 integrated Ethernet switch bring-up.
 *
 * The switch block lives at FE + 0x8000 and follows the MT7530 layout
 * for the parts the bring-up needs; its five internal EPHYs hang off
 * the MDIO master at switch + 0x7004.
 *
 * The switch has no device node of its own: the frame-engine driver
 * runs this bring-up from its SoC hook when a board requests the
 * internal switch through a "ralink,gsw-syscon" phandle. The sequence
 * replicates the vendor initialization; reset and clock gates live in
 * the "pcie_reset" syscon window at 0x1fb00834.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/phy.h>
#include <linux/regmap.h>

#include "mt7530.h"
#include "mtk_eth_soc.h"
#include "gsw_rt6856.h"

/* Switch block offset within the frame-engine window. */
#define RT6856_GSW_OFFSET		0x8000
#define RT6856_GSW_REG(off)		(RT6856_GSW_OFFSET + (off))

/*
 * Miscellany and address table (MT7530-compatible): the ATC busy bit is
 * 15, unlike the VLAN table (VTCR) busy at bit 31.
 */
#define RT6856_GSW_MFC			0x10
#define RT6856_GSW_ATC			0x80
#define RT6856_GSW_ATC_BUSY		BIT(15)
#define RT6856_GSW_ATC_CMD_FLUSH_ALL	BIT(1)

/* Per-port VLAN and MAC control/status groups. */
#define RT6856_GSW_PMCR(p)		(0x3000 + (p) * 0x100)
#define RT6856_GSW_PMSR(p)		(0x3008 + (p) * 0x100)
#define RT6856_GSW_PCR(p)		(0x2004 + (p) * 0x100)
#define RT6856_GSW_PVC(p)		(0x2010 + (p) * 0x100)

/*
 * Port 0 block registers written by the bring-up beyond PMCR/PMSR; their
 * fields are not decoded, replicate the values verbatim.
 */
#define RT6856_GSW_PORT_E0		0x30e0
#define RT6856_GSW_PORT_F0		0x30f0
#define RT6856_GSW_PORT_E0_CFG		0x1e09
#define RT6856_GSW_PORT_F0_CLEAR	0x30

/*
 * MDIO master, interrupt and PHY-polling group, laid out like the
 * MT7620 GSW +0x7000 window: PIAC command encoding start bit 16,
 * write bit 18, read bit 19, busy bit 31.
 */
#define RT6856_GSW_PIAC			RT6856_GSW_REG(0x7004)
#define RT6856_GSW_PIAC_BUSY		BIT(31)
#define RT6856_GSW_PIAC_WRITE		0x00050000	/* START | WRITE */
#define RT6856_GSW_PIAC_READ		0x00090000	/* START | READ */
#define RT6856_GSW_IMR			RT6856_GSW_REG(0x7008)
#define RT6856_GSW_ISR			RT6856_GSW_REG(0x700c)
#define RT6856_GSW_PHY_POLLING		RT6856_GSW_REG(0x7010)
#define RT6856_GSW_GPC1			RT6856_GSW_REG(0x7014)

/* EPHY clock gate in the "pcie_reset" syscon window (register 0x860). */
#define RT6856_GATE_CLK_OFF		0x2c
#define RT6856_GATE_CLK_MASK		0x3e00

/* Force mode with speed, duplex and link cleared: port held down. */
#define RT6856_PMCR_LINK_DOWN		0x8000
/* CPU port forced up (1G full duplex, flow control). */
#define RT6856_PMCR_CPU			0x5e33b
/*
 * Hardware-managed MAC configuration for the five EPHY ports:
 * MAC_MODE | IPG | TX_EN | RX_EN | BACKOFF | BACKPRES | TX_FC | RX_FC
 * — no force bits, so the MAC follows the PHY link state.
 */
#define RT6856_PMCR_EPHY_PORT		0x56330

/* MDIO master clock/preamble and PHY polling configuration. */
#define RT6856_GSW_PHY_POLLING_CFG	0x883e0d01
/* GPC1: TX and RX delay bits, same encoding as the MT7620 GPCx regs. */
#define RT6856_GSW_GPC1_CFG		0xc
/* CPU port PCR: security mode 3, port matrix 0x5f (user ports + self). */
#define RT6856_GSW_PCR_CPU_CFG		0x20df0003
/* CPU port PVC: VLAN function enabled per the vendor value. */
#define RT6856_GSW_PVC_CPU_CFG		0x81000000
/*
 * Flooding mask: the CPU port is bit 6; bits 5 and 7 are kept from the
 * vendor value (an unused port and a reserved bit).
 */
#define RT6856_GSW_MFC_CPU_FLOOD	0xe0

#define RT6856_GSW_CPU_PORT		6
#define RT6856_GSW_EPHY_PORTS		5

static int rt6856_mdio_wait(void)
{
	u32 val;

	return read_poll_timeout(fe_r32, val, !(val & RT6856_GSW_PIAC_BUSY),
				 10, 100000, false, RT6856_GSW_PIAC);
}

static void rt6856_mdio_start(u32 cmd)
{
	/* Latch the request before raising the vendor busy/start bit. */
	fe_w32(cmd, RT6856_GSW_PIAC);
	fe_w32(cmd | RT6856_GSW_PIAC_BUSY, RT6856_GSW_PIAC);
}

/**
 * rt6856_gsw_mdio_read - read a PHY register through the switch MDIO
 * master
 * @phy: PHY address on the switch MDIO master
 * @reg: register number
 *
 * Returns the 16-bit register value, or a negative errno on timeout.
 */
int rt6856_gsw_mdio_read(int phy, int reg)
{
	u32 cmd;
	int ret;

	ret = rt6856_mdio_wait();
	if (ret)
		return ret;

	cmd = (phy << 20) | (reg << 25) | RT6856_GSW_PIAC_READ;
	rt6856_mdio_start(cmd);

	ret = rt6856_mdio_wait();
	if (ret)
		return ret;

	return fe_r32(RT6856_GSW_PIAC) & 0xffff;
}

/**
 * rt6856_gsw_mdio_write - write a PHY register through the switch MDIO
 * master
 * @phy: PHY address on the switch MDIO master
 * @reg: register number
 * @val: value to write
 *
 * Returns 0, or a negative errno on timeout.
 */
int rt6856_gsw_mdio_write(int phy, int reg, u16 val)
{
	u32 cmd;
	int ret;

	ret = rt6856_mdio_wait();
	if (ret)
		return ret;

	cmd = (phy << 20) | (reg << 25) | RT6856_GSW_PIAC_WRITE | val;
	rt6856_mdio_start(cmd);

	return rt6856_mdio_wait();
}

static int rt6856_gsw_clear_mac_table(void)
{
	u32 val;

	/* Address table command: flush all entries. */
	fe_w32(RT6856_GSW_ATC_BUSY | RT6856_GSW_ATC_CMD_FLUSH_ALL,
	       RT6856_GSW_REG(RT6856_GSW_ATC));
	udelay(10);

	return read_poll_timeout(fe_r32, val, !(val & RT6856_GSW_ATC_BUSY),
				 100, 500000, false,
				 RT6856_GSW_REG(RT6856_GSW_ATC));
}

#define RT6856_ALL_EPHYS	0xff

struct rt6856_ephy_reg {
	u8 phy;
	u8 reg;
	u16 val;
};

static int rt6856_ephy_write_seq(struct device *dev,
				 const struct rt6856_ephy_reg *seq, size_t count)
{
	size_t i;
	int ret;

	for (i = 0; i < count; i++) {
		int first = seq[i].phy;
		int last = first;
		int phy;

		if (first == RT6856_ALL_EPHYS) {
			first = 0;
			last = RT6856_GSW_EPHY_PORTS - 1;
		}

		for (phy = first; phy <= last; phy++) {
			ret = rt6856_gsw_mdio_write(phy, seq[i].reg, seq[i].val);
			if (ret)
				return dev_err_probe(dev, ret,
						     "EPHY %d register %#x write failed\n",
						     phy, seq[i].reg);
		}
	}

	return 0;
}

static int rt6856_ephy_init(struct device *dev)
{
	/* PHY 1 selects the shared analog and LED register pages. */
	static const struct rt6856_ephy_reg common[] = {
		{ 1, 0x1f, 0x4000 },
		{ 1, 0x10, 0xd4cc },
		{ 1, 0x11, 0x7444 },
		{ 1, 0x13, 0x0112 },
		{ 1, 0x15, 0x7160 },
		{ 1, 0x16, 0x10cf },
		{ 1, 0x1a, 0x0777 },
	};
	static const struct rt6856_ephy_reg rev0[] = {
		{ 1, 0x19, 0x0102 },
		{ 1, 0x1d, 0x8641 },
	};
	static const struct rt6856_ephy_reg later[] = {
		{ 1, 0x19, 0x0212 },
		{ 1, 0x1d, 0x4640 },
	};
	static const struct rt6856_ephy_reg tuning[] = {
		{ 1, 0x1f, 0x2000 },
		{ 1, 0x15, 0x0655 },
		{ 1, 0x16, 0x0fd3 },
		{ 1, 0x17, 0x003d },
		{ 1, 0x18, 0x096e },
		{ 1, 0x19, 0x0fed },
		{ 1, 0x1a, 0x0fc4 },
		{ 1, 0x1f, 0x1000 },
		{ 1, 0x11, 0xe7f8 },
		{ 1, 0x1f, 0xa000 },
		/* Preserve the vendor order, including both writes to PHY 1. */
		{ 1, 0x10, 0x0e0e },
		{ 0, 0x10, 0x0c0c },
		{ 1, 0x10, 0x0f0f },
		{ 2, 0x10, 0x1010 },
		{ 3, 0x10, 0x0909 },
		{ RT6856_ALL_EPHYS, 0x11, 0 },
		{ 1, 0x1f, 0x8000 },
		{ RT6856_ALL_EPHYS, MII_BMCR,
		  BMCR_SPEED100 | BMCR_ANENABLE | BMCR_FULLDPLX },
		{ 1, 0x1f, 0xb000 },
		{ RT6856_ALL_EPHYS, 0x11, 0 },
		{ 1, 0x1f, 0x8000 },
	};
	int phyrev, ret;

	phyrev = rt6856_gsw_mdio_read(0, 0x1f);
	if (phyrev < 0)
		return dev_err_probe(dev, phyrev, "failed to read EPHY revision\n");

	ret = rt6856_ephy_write_seq(dev, common, ARRAY_SIZE(common));
	if (ret)
		return ret;

	if (phyrev & 0xf)
		ret = rt6856_ephy_write_seq(dev, later, ARRAY_SIZE(later));
	else
		ret = rt6856_ephy_write_seq(dev, rev0, ARRAY_SIZE(rev0));
	if (ret)
		return ret;

	return rt6856_ephy_write_seq(dev, tuning, ARRAY_SIZE(tuning));
}

static void rt6856_gsw_disable_ports(void *data)
{
	int i;

	for (i = 0; i < RT6856_GSW_CPU_PORT; i++)
		fe_w32(RT6856_PMCR_LINK_DOWN, RT6856_GSW_REG(RT6856_GSW_PMCR(i)));
}

static int rt6856_gsw_hw_init(struct device *dev, struct regmap *gate)
{
	u32 val;
	int ret;

	ret = regmap_update_bits(gate, RT6856_GATE_CLK_OFF, RT6856_GATE_CLK_MASK,
				 RT6856_GATE_CLK_MASK);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable EPHY clocks\n");

	fe_w32(RT6856_GSW_PHY_POLLING_CFG, RT6856_GSW_PHY_POLLING);
	fe_w32(RT6856_GSW_GPC1_CFG, RT6856_GSW_GPC1);

	/* Keep the user ports down until the initial VLANs are installed. */
	rt6856_gsw_disable_ports(NULL);
	fe_w32(RT6856_PMCR_CPU, RT6856_GSW_REG(RT6856_GSW_PMCR(RT6856_GSW_CPU_PORT)));

	/* Undecoded port 0 block registers, see the defines above. */
	fe_w32(RT6856_GSW_PORT_E0_CFG, RT6856_GSW_REG(RT6856_GSW_PORT_E0));
	val = fe_r32(RT6856_GSW_REG(RT6856_GSW_PORT_F0));
	fe_w32(val & ~RT6856_GSW_PORT_F0_CLEAR, RT6856_GSW_REG(RT6856_GSW_PORT_F0));

	ret = rt6856_gsw_clear_mac_table();
	if (ret)
		return dev_err_probe(dev, ret, "failed to clear MAC table\n");

	usleep_range(10000, 12000);
	ret = rt6856_ephy_init(dev);
	if (ret)
		return ret;

	/* CPU port VLAN attributes. */
	fe_w32(RT6856_GSW_PCR_CPU_CFG,
	       RT6856_GSW_REG(RT6856_GSW_PCR(RT6856_GSW_CPU_PORT)));
	fe_w32(RT6856_GSW_PVC_CPU_CFG,
	       RT6856_GSW_REG(RT6856_GSW_PVC(RT6856_GSW_CPU_PORT)));

	/* Include the CPU port in the flooding masks. */
	val = fe_r32(RT6856_GSW_REG(RT6856_GSW_MFC));
	fe_w32(val | RT6856_GSW_MFC_CPU_FLOOD, RT6856_GSW_REG(RT6856_GSW_MFC));

	/* Undecoded vendor step: set bit 2 of GSW register 0xc. */
	val = fe_r32(RT6856_GSW_REG(0xc));
	fe_w32(val | BIT(2), RT6856_GSW_REG(0xc));

	/*
	 * Ack pending switch interrupts and keep them all masked: nothing
	 * handles the GSW interrupt on this SoC.
	 */
	fe_w32(0xffffffff, RT6856_GSW_ISR);
	fe_w32(0, RT6856_GSW_IMR);

	return 0;
}

int rt6856_gsw_init(struct fe_priv *priv)
{
	struct device *dev = priv->dev;
	struct regmap *gate;
	int ret, i;

	/* External switches, including the Giga II RTL8367RB, use MDIO. */
	if (!of_property_present(dev->of_node, "ralink,gsw-syscon"))
		return 0;

	gate = syscon_regmap_lookup_by_phandle(dev->of_node, "ralink,gsw-syscon");
	if (IS_ERR(gate))
		return PTR_ERR(gate);

	ret = rt6856_gsw_hw_init(dev, gate);
	if (ret)
		return ret;

	ret = mt7530_probe(dev, fe_get_base() + RT6856_GSW_OFFSET, NULL, 1);
	if (ret)
		return ret;

	/* Run before swconfig teardown on detach or a later probe failure. */
	ret = devm_add_action_or_reset(dev, rt6856_gsw_disable_ports, NULL);
	if (ret)
		return ret;

	for (i = 0; i < RT6856_GSW_EPHY_PORTS; i++)
		fe_w32(RT6856_PMCR_EPHY_PORT, RT6856_GSW_REG(RT6856_GSW_PMCR(i)));

	return 0;
}

int rt6856_gsw_has_carrier(struct fe_priv *priv)
{
	if (!of_property_present(priv->dev->of_node, "ralink,gsw-syscon"))
		return 0;

	return fe_r32(RT6856_GSW_REG(RT6856_GSW_PMSR(RT6856_GSW_CPU_PORT))) & 1;
}
