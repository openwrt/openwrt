// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2010 John Crispin <blogic@openwrt.org>
 * Copyright (C) 2014-2015 Lei Chuanhua <Chuanhua.lei@lantiq.com>
 * GRX500 port based on work by Mateusz Przybylski.
 */

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/export.h>
#include <linux/grx500-memory.h>
#include <linux/irqchip.h>
#include <linux/of.h>
#include <linux/smp.h>
#include <asm/bootinfo.h>
#include <asm/irq.h>
#include <asm/irq_cpu.h>
#include <asm/time.h>
#include <asm/mips-cps.h>
#include <asm/mips-cm.h>
#include <asm/mips-gic.h>
#include <asm/traps.h>
#include <asm/mipsregs.h>
#include <asm/sections.h>

#include <lantiq_soc.h>

#include "../prom.h"

#define SOC_GRX500	"GRX500"
#define SOC_GRX350	"GRX350"

#define COMP_GRX500	"lantiq,grx500"

/* Keep DMA overlap checks exact after the datapath becomes a module. */
void grx500_kernel_phys_range(phys_addr_t *start, phys_addr_t *end)
{
	*start = __pa_symbol(_text);
	*end = __pa_symbol(_end);
}
EXPORT_SYMBOL_GPL(grx500_kernel_phys_range);

/* VMB uses four slots, each with an 8-byte reply and a 168-byte command.
 * The CPS handoff publishes the launch command only for a waiting CPU.
 */
bool grx500_vmb_ready(unsigned int cpu);
int grx500_vmb_launch(unsigned int cpu, unsigned long pc,
		      unsigned long sp, unsigned long gp);

bool grx500_vmb_ready(unsigned int cpu)
{
	return cpu < 4 && __raw_readl((void __iomem *)(0xa0000000UL + cpu * 176)) == 8;
}

int grx500_vmb_launch(unsigned int cpu, unsigned long pc,
		      unsigned long sp, unsigned long gp)
{
	void __iomem *command;
	unsigned int word, intr = cpu == 2 ? 21 : 85;

	/* Waiting core1 VPEs are firmware-owned, even after CPU2 is adopted.
	 * Reply IRQ88/110 stay masked; Linux online completion is decisive.
	 * Never force a halt/reset or rewrite another VPE's CP0 state on failure.
	 */
	if ((cpu != 2 && cpu != 3) || !mips_gic_base || !grx500_vmb_ready(cpu))
		return -ENODEV;
	/* Never deliver this firmware command to the boot CPU or another VP. */
	if (read_gic_map_vp(intr) != BIT(cpu)) {
		pr_err("GRX500 IPI%u: refusing launch; firmware route is not exclusively VP%u\n",
			intr, cpu);
		return -ENODEV;
	}
	command = (void __iomem *)(0xa0000000UL + cpu * 176 + 8);
	for (word = 0; word < 42; word++)
		__raw_writel(0, command + word * 4);
	__raw_writel(CKSEG1ADDR(__pa_symbol((void *)pc)), command + 4);
	__raw_writel(sp, command + 8);
	__raw_writel(gp, command + 12);
	/* a0/eva/mt_group/yield/private/TC fields stay zero, as vendor CMP. */
	wmb();
	__raw_writel(1, command); /* VMB_CPU_START */
	wmb();
	/* Vendor initialise_vmb_IRQhdlr explicitly enables outgoing channels.
	 * Publish the complete mailbox before unmasking an existing pending IRQ.
	 */
	write_gic_smask(intr);
	wmb();
	write_gic_wedge(GIC_WEDGE_RW | intr);
	wmb();
	return 0;
}

/* Vendor GRX500 lantiq_soc.h: CPC_BASE_ADDR. Used only if CPC is disabled. */
phys_addr_t mips_cpc_default_phys_base(void)
{
	return 0x12310000;
}

#define PART_SHIFT	12
#define PART_MASK	0x0FFFFFFF
#define REV_SHIFT	28
#define REV_MASK	0x70000000


static const char * const grx500_cm_causes[32] = {
	"None", "GC_WR_ERR", "GC_RD_ERR", "COH_WR_ERR",
	"COH_RD_ERR", "MMIO_WR_ERR", "MMIO_RD_ERR", "0x07",
	"0x08", "0x09", "0x0a", "0x0b",
	"0x0c", "0x0d", "0x0e", "0x0f",
	"0x10", "0x11", "0x12", "0x13",
	"0x14", "0x15", "0x16", "INTVN_WR_ERR",
	"INTVN_RD_ERR", "0x19", "0x1a", "0x1b",
	"0x1c", "0x1d", "0x1e", "0x1f"
};

static int grx500_be_handler(struct pt_regs *regs, int is_fixup)
{
	int retval = is_fixup ? MIPS_BE_FIXUP : MIPS_BE_FATAL;

	if (mips_cm_present()) {
		unsigned long cm_error = read_gcr_error_cause();
		unsigned long cm_addr = read_gcr_error_addr();
		unsigned long cm_other = read_gcr_error_mult();
		unsigned long cause = (cm_error >> 27) & 0x1f;
		unsigned long cca = (cm_error >> 15) & 0x7;
		unsigned long ocause = cm_other & 0x1f;

		pr_err("==================== MIPS CM2 BUS ERROR ====================\n");
		pr_err("CPU%d epc=%08lx badvaddr=%08lx is_fixup=%d\n",
		       smp_processor_id(), regs->cp0_epc, regs->cp0_badvaddr, is_fixup);
		pr_err("CM_ERROR_CAUSE: 0x%08lx [%s] (CCA=%lu)\n",
		       cm_error, grx500_cm_causes[cause], cca);
		pr_err("CM_ERROR_ADDR : 0x%08lx\n", cm_addr);
		pr_err("CM_ERROR_MULT : 0x%08lx [%s]\n",
		       cm_other, grx500_cm_causes[ocause]);
		pr_err("============================================================\n");

		write_gcr_error_cause(0);
	} else {
		pr_err("=== BUS ERROR: CM not present! CPU%d epc=%08lx badvaddr=%08lx ===\n",
		       smp_processor_id(), regs->cp0_epc, regs->cp0_badvaddr);
	}

	return retval;
}

void __init ltq_soc_detect(struct ltq_soc_info *i)
{
	u32 chipid_raw = ltq_r32(LTQ_MPS_CHIPID);

	mips_set_be_handler(grx500_be_handler);

	/* Verify the assembly EVA setup before any TLB-backed allocations. */
	pr_info("GRX500 EVA: Config0=%08x Config5=%08x\n",
		read_c0_config(), read_c0_config5());
	pr_info("GRX500 EVA: SegCtl0=%08x SegCtl1=%08x SegCtl2=%08x\n",
		read_c0_segctl0(), read_c0_segctl1(), read_c0_segctl2());
	pr_info("GRX500 EVA: PAGE_OFFSET=%08lx PHYS_OFFSET=%08lx\n",
		(unsigned long)PAGE_OFFSET, (unsigned long)PHYS_OFFSET);

	i->partnum = (chipid_raw & PART_MASK) >> PART_SHIFT;
	i->rev = (chipid_raw & REV_MASK) >> REV_SHIFT;
	sprintf(i->rev_type, "1.%d", i->rev);

	/* Always log the raw register so unknown part numbers can be identified. */
	pr_info("LTQ_MPS_CHIPID raw=0x%08x  partnum=0x%03x  rev=%u\n",
		chipid_raw, i->partnum, i->rev);

	switch (i->partnum) {
	case SOC_ID_GRX562:
	case SOC_ID_GRX582:
	case SOC_ID_GRX583:
	case SOC_ID_GRX580:
	case SOC_ID_GRX584:
	case SOC_ID_GRX585:
		i->name = SOC_GRX500;
		i->type = SOC_TYPE_GRX500;
		i->compatible = COMP_GRX500;
		break;
	case SOC_ID_GRX3506:
	case SOC_ID_GRX3508:
	case SOC_ID_IRX200:
		i->name = SOC_GRX350;
		i->type = SOC_TYPE_GRX500;
		i->compatible = COMP_GRX500;
		break;
	default:
		/* Unknown GRX500-family part. Log it and continue — do not panic.
		 * The partnum value printed above will allow us to add the correct
		 * SOC_ID_* constant in the next build. */
		pr_warn("GRX500 prom: unknown partnum 0x%03x — treating as GRX350\n",
			i->partnum);
		i->name = SOC_GRX350;
		i->type = SOC_TYPE_GRX500;
		i->compatible = COMP_GRX500;
		break;
	}
}

unsigned int get_c0_compare_int(void)
{
	if (mips_gic_present())
		return gic_get_c0_compare_int();

	return MIPS_CPU_IRQ_BASE + cp0_compare_irq;
}
EXPORT_SYMBOL_GPL(get_c0_compare_int);

int get_c0_perfcount_int(void)
{
	if (mips_gic_present())
		return gic_get_c0_perfcount_int();

	if (cp0_perfcount_irq < 0)
		return -1;

	return MIPS_CPU_IRQ_BASE + cp0_perfcount_irq;
}
EXPORT_SYMBOL_GPL(get_c0_perfcount_int);

#define GRX500_CM_GCR_REG_BASE(n)	(0x0090 + 16 * (n))
#define GRX500_CM_GCR_REG_MASK(n)	(0x0098 + 16 * (n))
#define GRX500_CM_GCR_CMTGT_IOCU2	3

static void __init grx500_cm_setup_ssx7_region(void)
{
	int n, target_idx = -1;
	bool configured = false;

	if (!mips_cm_present() || !mips_gcr_base)
		return;

	for (n = 0; n < 4; n++) {
		u32 base = __raw_readl(mips_gcr_base + GRX500_CM_GCR_REG_BASE(n));
		u32 mask = __raw_readl(mips_gcr_base + GRX500_CM_GCR_REG_MASK(n));

		pr_info("GRX500 CM2 REG%d: base=0x%08x mask=0x%08x\n",
			n, base, mask);
		if (base == 0xa0000000U &&
		    (mask & 0xffff0003U) == (0xf8000000U | GRX500_CM_GCR_CMTGT_IOCU2))
			configured = true;
		if (target_idx < 0 && (mask & 0x3U) == 0)
			target_idx = n;
	}

	if (configured)
		return;

	if (target_idx < 0)
		target_idx = 0;

	/* Vendor prom.c: route 0xa0000000..0xa7ffffff (SSX7: MPE/TOE/MCPY) to IOCU2. */
	__raw_writel(0xa0000000U, mips_gcr_base + GRX500_CM_GCR_REG_BASE(target_idx));
	wmb();
	__raw_writel(0xf8000000U | GRX500_CM_GCR_CMTGT_IOCU2,
		     mips_gcr_base + GRX500_CM_GCR_REG_MASK(target_idx));
	wmb();
	pr_info("GRX500 CM2 REG%d configured for SSX7 IOCU2: base=0x%08x mask=0x%08x\n",
		target_idx,
		__raw_readl(mips_gcr_base + GRX500_CM_GCR_REG_BASE(target_idx)),
		__raw_readl(mips_gcr_base + GRX500_CM_GCR_REG_MASK(target_idx)));
}

void __init arch_init_irq(void)
{
	struct device_node *intc_node;

	grx500_cm_setup_ssx7_region();

	intc_node = of_find_compatible_node(NULL, NULL,
					    "mti,cpu-interrupt-controller");
	if (!cpu_has_veic && !intc_node)
		mips_cpu_irq_init();
	of_node_put(intc_node);

	irqchip_init();
}
