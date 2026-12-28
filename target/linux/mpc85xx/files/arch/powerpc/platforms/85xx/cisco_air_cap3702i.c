// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Cisco Aironet 3702i (AIR-CAP3702I) Board Setup
 *
 * Based on:
 *   ws-ap3710i.c:
 *      Enterasys WS-AP3710i Board Setup
 *      Copyright (C) 2019 David Bauer <mail@david-bauer.net>
 *   mpc85xx_rdb.c:
 *      MPC85xx RDB Board Setup
 *      Copyright 2013 Freescale Semiconductor Inc.
 */

#include <linux/stddef.h>
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>

#include <asm/time.h>
#include <asm/machdep.h>
#include <asm/pci-bridge.h>
#include <mm/mmu_decl.h>
#include <asm/prom.h>
#include <asm/udbg.h>
#include <asm/mpic.h>

#include <sysdev/fsl_soc.h>
#include <sysdev/fsl_pci.h>
#include "smp.h"

#include "mpc85xx.h"

/* P1023 GPIO0 registers and AP3G2 radio power/reset pins (big-endian bit 0 = MSB) */
#define AP3G2_GPDIR		0x00
#define AP3G2_GPDAT		0x08
#define AP3G2_GPIO_RESET_24G	BIT(30)	/* GPIO 1: 2.4 GHz radio reset (active-low) */
#define AP3G2_GPIO_RESET_5G	BIT(28)	/* GPIO 3: 5 GHz radio reset (active-low) */
#define AP3G2_GPIO_PWR_EN0	BIT(22)	/* GPIO 9: radio power rail 0 */
#define AP3G2_GPIO_PWR_EN1	BIT(21)	/* GPIO 10: radio power rail 1 */

static void __init cisco_air_cap3702i_reset_radios(void)
{
	struct device_node *np;
	void __iomem *gpio;
	u32 dir, val;

	np = of_find_compatible_node(NULL, NULL, "fsl,pq3-gpio");
	if (!np)
		return;

	gpio = of_iomap(np, 0);
	of_node_put(np);
	if (!gpio)
		return;

	/*
	 * ROMMON leaves the radio power rails low. Configure the power and
	 * reset pins as outputs, enable both rails, and assert a 50 ms
	 * active-low reset pulse on both PCIe radios before PCIe enumeration.
	 */
	dir = in_be32(gpio + AP3G2_GPDIR);
	dir |= AP3G2_GPIO_PWR_EN0 | AP3G2_GPIO_PWR_EN1 |
	       AP3G2_GPIO_RESET_24G | AP3G2_GPIO_RESET_5G;
	out_be32(gpio + AP3G2_GPDIR, dir);

	val = in_be32(gpio + AP3G2_GPDAT);
	val |= AP3G2_GPIO_PWR_EN0 | AP3G2_GPIO_PWR_EN1;
	out_be32(gpio + AP3G2_GPDAT,
		 val & ~(AP3G2_GPIO_RESET_24G | AP3G2_GPIO_RESET_5G));
	mdelay(50);
	out_be32(gpio + AP3G2_GPDAT,
		 val | AP3G2_GPIO_RESET_24G | AP3G2_GPIO_RESET_5G);
	mdelay(256);

	iounmap(gpio);
}

static void __init cisco_air_cap3702i_pic_init(void)
{
	struct mpic *mpic;

	mpic = mpic_alloc(NULL, 0,
			  MPIC_BIG_ENDIAN |
			  MPIC_SINGLE_DEST_CPU,
			  0, 256, " OpenPIC  ");

	BUG_ON(!mpic);
	mpic_init(mpic);
}

static void __init cisco_air_cap3702i_setup_arch(void)
{
	if (ppc_md.progress)
		ppc_md.progress("cisco-3702i: setup_arch()", 0);

	mpc85xx_smp_init();
	fsl_pci_assign_primary();

	pr_info("Cisco Aironet 3702i (AIR-CAP3702I) board\n");
}

static int __init cisco_air_cap3702i_publish_devices(void)
{
	cisco_air_cap3702i_reset_radios();
	return mpc85xx_common_publish_devices();
}
machine_arch_initcall(cisco_air_cap3702i, cisco_air_cap3702i_publish_devices);

define_machine(cisco_air_cap3702i) {
	.name			= "Cisco Aironet 3702i",
	.compatible		= "cisco,air-cap3702i",
	.setup_arch		= cisco_air_cap3702i_setup_arch,
	.init_IRQ		= cisco_air_cap3702i_pic_init,
#ifdef CONFIG_PCI
	.pcibios_fixup_bus	= fsl_pcibios_fixup_bus,
	.pcibios_fixup_phb	= fsl_pcibios_fixup_phb,
#endif
	.get_irq		= mpic_get_irq,
	.progress		= udbg_progress,
};
