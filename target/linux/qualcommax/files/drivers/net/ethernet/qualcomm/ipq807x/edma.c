// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2023-2024, Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * EDMA hardware for IPQ807x: reset, the rings the host uses, interrupts.
 * The register sequences are carried over from qca_edma.c.
 *
 * The NSS firmware has rings and PPE queues of its own in the same EDMA. The
 * host keeps away from every register that also holds a setting of those:
 * its RX rings, TX rings and PPE queues are chosen so that their fields in
 * the shared tables fall into words of their own, and after the EDMA has
 * been brought up only the host's rings are switched on or off.
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/compiler.h>
#include <linux/container_of.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/interrupt.h>
#include <linux/mm.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/workqueue.h>
#include <net/devlink.h>
#include <net/page_pool/helpers.h>

#include "edma.h"
#include "edma_regs.h"
#include "ppe.h"

/*
 * Bring the whole EDMA to a known state: reset it, mask every ring
 * interrupt, switch every ring and the block itself off, and write the two
 * settings that are not a ring's. This is the one place that touches rings
 * the host does not use. Nothing else runs in the EDMA when the driver
 * loads; once a firmware does, this must not be done under it.
 */
static void edma_hw_init_global(struct ppe_device *ppe_dev)
{
	const struct ppe_soc_data *soc = ppe_dev->soc;
	struct regmap *regmap = ppe_dev->regmap;
	u32 val;
	int i;

	reset_control_assert(ppe_dev->edma.rst);
	udelay(100);
	reset_control_deassert(ppe_dev->edma.rst);
	udelay(100);

	for (i = 0; i < soc->edma_num_txcmpl_rings; i++)
		regmap_write(regmap, EDMA_BASE_OFFSET +
			     EDMA_REG_TX_INT_MASK(soc->edma_tx_int_base, i), 0);

	for (i = 0; i < soc->edma_num_rxfill_rings; i++)
		regmap_write(regmap,
			     EDMA_BASE_OFFSET + EDMA_REG_RXFILL_INT_MASK(i), 0);

	for (i = 0; i < soc->edma_num_rxdesc_rings; i++) {
		regmap_write(regmap,
			     EDMA_BASE_OFFSET + EDMA_REG_RXDESC_INT_MASK(i), 0);
		regmap_write(regmap,
			     EDMA_BASE_OFFSET + EDMA_REG_RX_INT_CTRL(i), 0);
	}

	regmap_write(regmap, EDMA_BASE_OFFSET + EDMA_REG_MISC_INT_MASK, 0);

	for (i = 0; i < soc->edma_num_rxdesc_rings; i++)
		regmap_clear_bits(regmap,
				  EDMA_BASE_OFFSET + EDMA_REG_RXDESC_CTRL(i),
				  EDMA_RXDESC_RX_EN);

	for (i = 0; i < soc->edma_num_rxfill_rings; i++)
		regmap_clear_bits(regmap,
				  EDMA_BASE_OFFSET + EDMA_REG_RXFILL_RING_EN(i),
				  EDMA_RXFILL_RING_EN);

	for (i = 0; i < soc->edma_num_txdesc_rings; i++)
		regmap_clear_bits(regmap,
				  EDMA_BASE_OFFSET + EDMA_REG_TXDESC_CTRL(i),
				  EDMA_TXDESC_TX_EN);

	regmap_write(regmap, EDMA_BASE_OFFSET + EDMA_REG_PORT_CTRL, 0);

	val = EDMA_DMAR_BURST_LEN_SET(soc->edma_burst_enable) |
	      EDMA_DMAR_REQ_PRI_SET(0) | EDMA_DMAR_TXDATA_NUM_SET(31) |
	      EDMA_DMAR_TXDESC_NUM_SET(7) | EDMA_DMAR_RXFILL_NUM_SET(7);
	regmap_write(regmap, EDMA_BASE_OFFSET + EDMA_REG_DMAR_CTRL, val);

	if (soc->edma_axiw_enable)
		regmap_set_bits(regmap, EDMA_BASE_OFFSET + EDMA_REG_AXIW_CTRL,
				EDMA_AXIW_MAX_WR_SIZE_EN);
}

/*
 * Mask the interrupts of the host's rings and switch the host's rings off.
 * No other ring is touched and the EDMA itself stays on.
 */
static void edma_host_rings_stop(struct ppe_device *ppe_dev)
{
	struct regmap *regmap = ppe_dev->regmap;
	struct edma *edma = &ppe_dev->edma;
	struct edma_ring *ring;
	int i, q;

	regmap_write(regmap, EDMA_BASE_OFFSET + EDMA_REG_MISC_INT_MASK, 0);

	for (i = 0; i < edma->num_rx; i++) {
		edma_rx_irq_set(&edma->rxdesc[i], false);
		regmap_clear_bits(regmap, EDMA_BASE_OFFSET +
				  EDMA_REG_RXDESC_CTRL(edma->rxdesc[i].id),
				  EDMA_RXDESC_RX_EN);
		regmap_clear_bits(regmap, EDMA_BASE_OFFSET +
				  EDMA_REG_RXFILL_RING_EN(edma->rxfill[i].id),
				  EDMA_RXFILL_RING_EN);
	}

	for (q = 0; q < edma->num_txcmpl; q++)
		edma_tx_irq_set(&edma->txcmpl[q], false);

	for (i = 0; i < ARRAY_SIZE(edma->txdesc); i++) {
		ring = &edma->txdesc[i];
		if (ring->desc)
			regmap_clear_bits(regmap, EDMA_BASE_OFFSET +
					  EDMA_REG_TXDESC_CTRL(ring->id),
					  EDMA_TXDESC_TX_EN);
	}
}

static void edma_host_rings_start(struct ppe_device *ppe_dev)
{
	struct regmap *regmap = ppe_dev->regmap;
	struct edma *edma = &ppe_dev->edma;
	struct edma_ring *ring;
	int i;

	for (i = 0; i < edma->num_rx; i++) {
		regmap_set_bits(regmap, EDMA_BASE_OFFSET +
				EDMA_REG_RXDESC_CTRL(edma->rxdesc[i].id),
				EDMA_RXDESC_RX_EN);
		regmap_set_bits(regmap, EDMA_BASE_OFFSET +
				EDMA_REG_RXFILL_RING_EN(edma->rxfill[i].id),
				EDMA_RXFILL_RING_EN);
	}

	/*
	 * A TX ring is put into the flow control group that has the number
	 * of its port. The buffer manager counts what the host sends through
	 * a ring on its CPU side port of the same number, and when that port
	 * is full the hardware stops taking packets from the rings of that
	 * group only.
	 */
	for (i = 0; i < ARRAY_SIZE(edma->txdesc); i++) {
		ring = &edma->txdesc[i];
		if (!ring->desc)
			continue;

		regmap_update_bits(regmap, EDMA_BASE_OFFSET +
				   EDMA_REG_TXDESC_CTRL(ring->id),
				   EDMA_TXDESC_FC_GRP_MASK,
				   ring->port << EDMA_TXDESC_FC_GRP_SHIFT);
		regmap_set_bits(regmap, EDMA_BASE_OFFSET +
				EDMA_REG_TXDESC_CTRL(ring->id),
				EDMA_TXDESC_TX_EN);
	}
}

/*
 * Tell the hardware which fill ring each of the host's RX rings takes its
 * buffers from and which completion ring each of the host's TX rings reports
 * to. Only the fields of the host's rings are changed: the registers also
 * hold the fields of rings that are not the host's.
 */
static void edma_ring_maps_write(struct ppe_device *ppe_dev)
{
	struct regmap *regmap = ppe_dev->regmap;
	struct edma *edma = &ppe_dev->edma;
	struct edma_ring *ring;
	int i, shift;

	for (i = 0; i < edma->num_rx; i++) {
		ring = &edma->rxdesc[i];
		shift = (ring->id % EDMA_RING_MAP_PER_REG) *
			EDMA_RING_MAP_BITS;
		regmap_update_bits(regmap, EDMA_BASE_OFFSET +
				   EDMA_REG_RXDESC2FILL_MAP(ring->id /
						EDMA_RING_MAP_PER_REG),
				   EDMA_RING_MAP_MASK << shift,
				   ring->fill->id << shift);
	}

	for (i = 0; i < ARRAY_SIZE(edma->txdesc); i++) {
		ring = &edma->txdesc[i];
		if (!ring->desc)
			continue;

		shift = (ring->id % EDMA_RING_MAP_PER_REG) *
			EDMA_RING_MAP_BITS;
		regmap_update_bits(regmap, EDMA_BASE_OFFSET +
				   EDMA_REG_TXDESC2CMPL_MAP(ring->id /
						EDMA_RING_MAP_PER_REG),
				   EDMA_RING_MAP_MASK << shift,
			edma->txcmpl[ppe_dev->ports[ring->port]->tx_cmpl_base +
				     ring->queue].id << shift);
	}
}

/*
 * The entry of the queue to ring table that holds the host's PPE queues:
 * queue n of them goes to the host's RX ring n, the ones left over to the
 * last RX ring. The entry is the host's alone and is written as a whole, so
 * this can be called again at any time, which a firmware that rewrites the
 * table when it starts will make necessary.
 */
void edma_qid2rid_write_host(struct ppe_device *ppe_dev)
{
	const struct ppe_soc_data *soc = ppe_dev->soc;
	struct edma *edma = &ppe_dev->edma;
	u32 val = 0;
	int i, ring;

	for (i = 0; i < EDMA_QID2RID_QUEUES_PER_ENTRY; i++) {
		ring = i < edma->num_rx ? edma->rxdesc[i].id :
					  soc->edma_num_rxdesc_rings - 1;
		val |= ring << (i * 4);
	}

	regmap_write(ppe_dev->regmap, EDMA_BASE_OFFSET +
		     EDMA_QID2RID_TABLE_MEM(soc->edma_host_queue_base /
					    EDMA_QID2RID_QUEUES_PER_ENTRY),
		     val);
}

/*
 * Every other entry of the queue to ring table. Nothing has written them
 * when the driver loads, they hold whatever the memory held, and a frame
 * that is due for a ring whose fill ring holds no buffer stops every RX
 * ring. They all point at the host's last RX ring. Not to be done once a
 * firmware owns queues.
 */
static void edma_qid2rid_write_rest(struct ppe_device *ppe_dev)
{
	const struct ppe_soc_data *soc = ppe_dev->soc;
	int host_entry = soc->edma_host_queue_base /
			 EDMA_QID2RID_QUEUES_PER_ENTRY;
	u32 val = 0;
	int i;

	for (i = 0; i < EDMA_QID2RID_QUEUES_PER_ENTRY; i++)
		val |= (soc->edma_num_rxdesc_rings - 1) << (i * 4);

	for (i = 0; i < EDMA_QID2RID_DEPTH; i++)
		if (i != host_entry)
			regmap_write(ppe_dev->regmap, EDMA_BASE_OFFSET +
				     EDMA_QID2RID_TABLE_MEM(i), val);
}

int edma_ring_alloc(struct ppe_device *ppe_dev, struct edma_ring *ring,
		    int count)
{
	/* Every kind of slot is eight bytes */
	ring->desc = dma_alloc_coherent(ppe_dev->dev,
					count * sizeof(struct edma_txdesc),
					&ring->dma, GFP_KERNEL);
	if (!ring->desc)
		return -ENOMEM;

	ring->count = count;
	ring->ppe_dev = ppe_dev;

	return 0;
}

void edma_ring_free(struct ppe_device *ppe_dev, struct edma_ring *ring)
{
	if (!ring->desc)
		return;

	dma_free_coherent(ppe_dev->dev,
			  ring->count * sizeof(struct edma_txdesc),
			  ring->desc, ring->dma);
	ring->desc = NULL;
}

static const struct {
	u32 bit;
	const char *what;
} edma_misc_errors[] = {
	{ EDMA_MISC_AXI_RD_ERR, "AXI read error" },
	{ EDMA_MISC_AXI_WR_ERR, "AXI write error" },
	{ EDMA_MISC_RX_DESC_FIFO_FULL, "RX descriptor FIFO full" },
	{ EDMA_MISC_RX_ERR_BUF_SIZE, "RX buffer too short" },
	{ EDMA_MISC_TX_SRAM_FULL, "TX SRAM full" },
	{ EDMA_MISC_TX_CMPL_BUF_FULL, "TX completion buffer full" },
	{ EDMA_MISC_PKT_LEN_LA_64K, "packet longer than 64K" },
	{ EDMA_MISC_PKT_LEN_LE_40, "packet too short" },
	{ EDMA_MISC_DATA_LEN_ERR, "data length error" },
};

const char *edma_misc_error_name(int i)
{
	return i < ARRAY_SIZE(edma_misc_errors) ? edma_misc_errors[i].what :
						  NULL;
}

/*
 * The hardware reports an error. The status stays as it is after being read
 * and the line stays asserted for as long as an error that is set there is
 * unmasked. So the handler masks the errors it found, and only those: the
 * others are still reported. What it found is left to the work, which may
 * sleep: that logs it and hands it to the health reporter, whose recovery
 * unmasks again (edma_misc_recover()).
 *
 * The interrupt has also been seen with none of the unmasked errors set.
 * There is nothing to mask then. It is counted, and the kernel is told that
 * the interrupt was not handled, so that its own protection against a line
 * that does not let go still works.
 */
static irqreturn_t edma_misc_irq(int irq, void *ctx)
{
	struct ppe_device *ppe_dev = ctx;
	struct edma *edma;
	u32 raw, stat;
	int i;

	edma = &ppe_dev->edma;

	regmap_read(ppe_dev->regmap, EDMA_BASE_OFFSET + EDMA_REG_MISC_INT_STAT,
		    &raw);

	spin_lock(&edma->misc_lock);
	stat = raw & edma->misc_enabled;
	if (!stat) {
		edma->misc_unknown++;
		spin_unlock(&edma->misc_lock);
		dev_err_ratelimited(ppe_dev->dev,
				    "EDMA: error interrupt, status %#x holds no unmasked error\n",
				    raw);
		return IRQ_NONE;
	}

	edma->misc_enabled &= ~stat;
	regmap_write(ppe_dev->regmap, EDMA_BASE_OFFSET + EDMA_REG_MISC_INT_MASK,
		     edma->misc_enabled);
	edma->misc_pending |= stat;
	edma->misc_raw = raw;
	for (i = 0; i < ARRAY_SIZE(edma_misc_errors); i++)
		if (stat & edma_misc_errors[i].bit)
			edma->misc_count[i]++;
	spin_unlock(&edma->misc_lock);

	schedule_work(&edma->fault_work);

	return IRQ_HANDLED;
}

/* Unmask all error interrupts, or mask them all */
void edma_misc_irq_enable(struct ppe_device *ppe_dev, bool enable)
{
	struct edma *edma = &ppe_dev->edma;
	unsigned long flags;

	spin_lock_irqsave(&edma->misc_lock, flags);
	edma->misc_enabled = enable ? ppe_dev->soc->edma_misc_int_mask : 0;
	regmap_write(ppe_dev->regmap, EDMA_BASE_OFFSET + EDMA_REG_MISC_INT_MASK,
		     edma->misc_enabled);
	spin_unlock_irqrestore(&edma->misc_lock, flags);
}

/*
 * The recovery of the health reporter for the hardware's errors: unmask what
 * the handler masked. An error the hardware still reports would come straight
 * back, so that one stays masked and the recovery has failed.
 */
int edma_misc_recover(struct ppe_device *ppe_dev)
{
	struct edma *edma = &ppe_dev->edma;
	u32 raw, masked, still;
	unsigned long flags;

	regmap_read(ppe_dev->regmap, EDMA_BASE_OFFSET + EDMA_REG_MISC_INT_STAT,
		    &raw);

	spin_lock_irqsave(&edma->misc_lock, flags);
	masked = ppe_dev->soc->edma_misc_int_mask & ~edma->misc_enabled;
	still = masked & raw;
	edma->misc_enabled |= masked & ~still;
	regmap_write(ppe_dev->regmap, EDMA_BASE_OFFSET + EDMA_REG_MISC_INT_MASK,
		     edma->misc_enabled);
	spin_unlock_irqrestore(&edma->misc_lock, flags);

	return still ? -EBUSY : 0;
}

/*
 * A poll found that what the hardware handed back does not match what the
 * driver wrote down. The first one that has not been reported yet is kept
 * for the work to report; how many there were is counted by the caller.
 */
void edma_ring_fault_note(struct ppe_device *ppe_dev, u8 kind, u8 ring,
			  u32 slot, u32 word0, u32 word1)
{
	struct edma *edma = &ppe_dev->edma;
	unsigned long flags;
	bool noted = false;

	spin_lock_irqsave(&edma->misc_lock, flags);
	if (!edma->ring_fault_pending) {
		edma->ring_fault.kind = kind;
		edma->ring_fault.ring = ring;
		edma->ring_fault.slot = slot;
		edma->ring_fault.word[0] = word0;
		edma->ring_fault.word[1] = word1;
		edma->ring_fault_pending = true;
		noted = true;
	}
	spin_unlock_irqrestore(&edma->misc_lock, flags);

	if (noted)
		schedule_work(&edma->fault_work);
}

/*
 * The RX poll found a fill ring without a single buffer, or found that a
 * ring it had found empty has buffers again. This is kept for each ring: the
 * reporter may only be told that all is well when no ring is empty.
 */
void edma_fill_empty_note(struct ppe_device *ppe_dev, struct edma_ring *fill,
			  bool empty)
{
	struct edma *edma = &ppe_dev->edma;
	u8 bit = BIT(fill - edma->rxfill);
	unsigned long flags;

	spin_lock_irqsave(&edma->misc_lock, flags);
	if (empty) {
		edma->fill_empty |= bit;
		edma->fill_unreported |= bit;
	} else {
		edma->fill_empty &= ~bit;
	}
	spin_unlock_irqrestore(&edma->misc_lock, flags);

	schedule_work(&edma->fault_work);
}

/* Long enough for the names of all the errors there are */
#define EDMA_HW_FAULT_MSG_LEN	256

/*
 * Reports to the health reporters, which may sleep. Nothing is reported
 * before the devlink instance is registered; what was found until then is
 * reported when it is.
 */
static void edma_fault_work(struct work_struct *work)
{
	struct edma *edma = container_of(work, struct edma, fault_work);
	struct edma_ring_fault ring_fault;
	char msg[EDMA_HW_FAULT_MSG_LEN];
	struct edma_hw_fault hw_fault;
	struct ppe_device *ppe_dev;
	bool fill_healthy = false;
	bool ring_fault_pending;
	u8 fill_unreported, ring;
	const char *sep = ":";
	unsigned long flags;
	int i, len;

	ppe_dev = container_of(edma, struct ppe_device, edma);

	if (!READ_ONCE(ppe_dev->health_ready))
		return;

	spin_lock_irqsave(&edma->misc_lock, flags);
	hw_fault.bits = edma->misc_pending;
	hw_fault.raw = edma->misc_raw;
	edma->misc_pending = 0;
	ring_fault_pending = edma->ring_fault_pending;
	ring_fault = edma->ring_fault;
	edma->ring_fault_pending = false;
	fill_unreported = edma->fill_unreported;
	edma->fill_unreported = 0;
	spin_unlock_irqrestore(&edma->misc_lock, flags);

	if (hw_fault.bits) {
		/* The report names the errors it is about */
		len = scnprintf(msg, sizeof(msg), "EDMA hardware error");
		for (i = 0; i < ARRAY_SIZE(edma_misc_errors); i++) {
			if (!(hw_fault.bits & edma_misc_errors[i].bit))
				continue;

			dev_err(ppe_dev->dev, "EDMA: %s\n",
				edma_misc_errors[i].what);
			len += scnprintf(msg + len, sizeof(msg) - len, "%s %s",
					 sep, edma_misc_errors[i].what);
			sep = ",";
		}
		devlink_health_report(ppe_dev->hw_reporter, msg, &hw_fault);
	}

	if (ring_fault_pending)
		devlink_health_report(ppe_dev->ring_reporter,
				      ring_fault.kind ==
				      EDMA_RING_FAULT_BAD_PAGE ?
				      "RX page is not in the store" :
				      "TX completion names no packet",
				      &ring_fault);

	/*
	 * Every fill ring that ran empty is reported. The reporter goes back
	 * to healthy only when none is empty: that one ring has its buffers
	 * again says nothing about the others.
	 */
	for (i = 0; i < edma->num_rx; i++) {
		if (!(fill_unreported & BIT(i)))
			continue;

		ring = edma->rxfill[i].id;
		devlink_health_report(ppe_dev->rxfill_reporter,
				      "RX fill ring is empty", &ring);
		edma->fill_in_error = true;
	}

	/*
	 * The reports above may sleep, and a ring may have run empty in the
	 * meantime. So whether any is empty is read now, not before them.
	 * Telling devlink may sleep as well, so it is not done under the lock.
	 */
	if (edma->fill_in_error) {
		spin_lock_irqsave(&edma->misc_lock, flags);
		fill_healthy = !edma->fill_empty && !edma->fill_unreported;
		spin_unlock_irqrestore(&edma->misc_lock, flags);
	}

	if (fill_healthy) {
		devlink_health_reporter_state_update(ppe_dev->rxfill_reporter,
					DEVLINK_HEALTH_REPORTER_STATE_HEALTHY);
		edma->fill_in_error = false;
	}
}

/*
 * One interrupt of one ring: found in the ethernet-dma node under the name
 * "<kind>_<ring number>", shown in /proc/interrupts as "edma_<what><index>",
 * the index counting the host's rings of that kind from 0.
 */
static int edma_ring_irq_request(struct ppe_device *ppe_dev,
				 struct device_node *np,
				 struct edma_ring *ring, const char *dt_kind,
				 const char *what, int index,
				 irq_handler_t handler, void *ctx)
{
	char dt_name[16];
	int ret;

	snprintf(dt_name, sizeof(dt_name), "%s_%u", dt_kind, ring->id);
	ring->irq = of_irq_get_byname(np, dt_name);
	if (ring->irq <= 0)
		return dev_err_probe(ppe_dev->dev, ring->irq ?: -ENXIO,
				     "no %s interrupt\n", dt_name);

	snprintf(ring->irq_name, sizeof(ring->irq_name), "edma_%s%d", what,
		 index);
	ret = request_irq(ring->irq, handler, 0, ring->irq_name, ctx);
	if (ret)
		return ret;

	ring->irq_requested = true;

	return 0;
}

static void edma_irq_free(struct ppe_device *ppe_dev)
{
	struct edma *edma = &ppe_dev->edma;
	int i;

	if (edma->misc_irq > 0)
		free_irq(edma->misc_irq, ppe_dev);
	edma->misc_irq = 0;

	for (i = 0; i < edma->num_rx; i++) {
		if (edma->rxdesc[i].irq_requested)
			free_irq(edma->rxdesc[i].irq, &edma->rxdesc[i]);
		if (edma->rxfill[i].irq_requested)
			free_irq(edma->rxfill[i].irq, &edma->rxdesc[i]);
		edma->rxdesc[i].irq_requested = false;
		edma->rxfill[i].irq_requested = false;
	}

	for (i = 0; i < edma->num_txcmpl; i++) {
		if (edma->txcmpl[i].irq_requested)
			free_irq(edma->txcmpl[i].irq, &edma->txcmpl[i]);
		edma->txcmpl[i].irq_requested = false;
	}
}

/*
 * The interrupts of the host's rings and the error interrupt. All of them
 * are still masked in the hardware. An RX ring's and its fill ring's lines
 * both wake the RX ring's poll.
 */
static int edma_irq_request(struct ppe_device *ppe_dev, struct device_node *np)
{
	struct edma *edma = &ppe_dev->edma;
	int i, ret;

	for (i = 0; i < edma->num_rx; i++) {
		ret = edma_ring_irq_request(ppe_dev, np, &edma->rxdesc[i],
					    "rxdesc", "rxdesc", i, edma_rx_irq,
					    &edma->rxdesc[i]);
		if (ret)
			goto err;

		ret = edma_ring_irq_request(ppe_dev, np, &edma->rxfill[i],
					    "rxfill", "rxfill", i, edma_rx_irq,
					    &edma->rxdesc[i]);
		if (ret)
			goto err;
	}

	for (i = 0; i < edma->num_txcmpl; i++) {
		ret = edma_ring_irq_request(ppe_dev, np, &edma->txcmpl[i],
					    "txcmpl", "txcmpl", i, edma_tx_irq,
					    &edma->txcmpl[i]);
		if (ret)
			goto err;
	}

	ret = of_irq_get_byname(np, "misc");
	if (ret <= 0) {
		ret = dev_err_probe(ppe_dev->dev, ret ?: -ENXIO,
				    "no misc interrupt\n");
		goto err;
	}

	edma->misc_irq = ret;
	ret = request_irq(edma->misc_irq, edma_misc_irq, 0, "edma_misc",
			  ppe_dev);
	if (ret) {
		edma->misc_irq = 0;
		goto err;
	}

	return 0;

err:
	edma_irq_free(ppe_dev);
	return ret;
}

/*
 * A page holds, front to back: the room Linux wants in front of a packet,
 * the pre-header, a frame of the default size with two VLAN tags, and the
 * skb's trailer. The hardware is told it may write everything from the
 * pre-header up to the trailer. A longer frame is spread over several pages
 * by the hardware and put together again by the RX poll. Every fill ring has
 * a pool of its own, used by its RX ring's poll only.
 *
 * The pages are mapped in both directions: the driver writes into a page
 * under which number it is noted (edma_rx_fill_slot()) before the hardware
 * gets it, and the hardware writes the frame.
 */
static int edma_page_pool_create(struct ppe_device *ppe_dev,
				 struct edma_ring *fill)
{
	struct edma *edma = &ppe_dev->edma;
	struct page_pool_params pp = {
		.pool_size	= EDMA_RX_RING_SIZE,
		.nid		= NUMA_NO_NODE,
		.dev		= ppe_dev->dev,
		.dma_dir	= DMA_BIDIRECTIONAL,
		.offset		= NET_SKB_PAD,
		.flags		= PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
	};
	size_t size;

	size = NET_SKB_PAD + EDMA_PREHDR_SIZE + ETH_DATA_LEN + ETH_HLEN +
	       2 * VLAN_HLEN + SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
	pp.order = get_order(size);

	edma->rx_buffer_size = (PAGE_SIZE << pp.order) - NET_SKB_PAD -
			       SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
	pp.max_len = edma->rx_buffer_size;

	fill->page_pool = page_pool_create(&pp);
	if (IS_ERR(fill->page_pool)) {
		int ret = PTR_ERR(fill->page_pool);

		fill->page_pool = NULL;
		return ret;
	}

	return 0;
}

/*
 * Two netdevs that are never registered, only there to hang the polls on:
 * one carries the NAPI instances of the RX rings, the other those of the TX
 * completion rings. Every poll runs in softirq context, on the CPU its
 * ring's interrupt goes to.
 */
static int edma_napi_setup(struct ppe_device *ppe_dev)
{
	struct edma *edma = &ppe_dev->edma;
	int i;

	edma->rx_napi_dev = alloc_netdev_dummy(0);
	if (!edma->rx_napi_dev)
		return -ENOMEM;
	strscpy(edma->rx_napi_dev->name, "edma_rx",
		sizeof(edma->rx_napi_dev->name));

	edma->tx_napi_dev = alloc_netdev_dummy(0);
	if (!edma->tx_napi_dev) {
		free_netdev(edma->rx_napi_dev);
		return -ENOMEM;
	}
	strscpy(edma->tx_napi_dev->name, "edma_tx",
		sizeof(edma->tx_napi_dev->name));

	for (i = 0; i < edma->num_rx; i++)
		netif_napi_add(edma->rx_napi_dev, &edma->rxdesc[i].napi,
			       edma_rx_poll);

	for (i = 0; i < edma->num_txcmpl; i++)
		netif_napi_add(edma->tx_napi_dev, &edma->txcmpl[i].napi,
			       edma_tx_poll);

	return 0;
}

static void edma_napi_free(struct ppe_device *ppe_dev)
{
	struct edma *edma = &ppe_dev->edma;
	int i;

	for (i = 0; i < edma->num_txcmpl; i++)
		netif_napi_del(&edma->txcmpl[i].napi);
	for (i = 0; i < edma->num_rx; i++)
		netif_napi_del(&edma->rxdesc[i].napi);
	free_netdev(edma->tx_napi_dev);
	free_netdev(edma->rx_napi_dev);
}

static void edma_page_pools_destroy(struct ppe_device *ppe_dev)
{
	struct edma *edma = &ppe_dev->edma;
	int i;

	for (i = 0; i < edma->num_rx; i++) {
		if (edma->rxfill[i].page_pool)
			page_pool_destroy(edma->rxfill[i].page_pool);
		edma->rxfill[i].page_pool = NULL;
	}
}

/*
 * Bring the EDMA up to the point where it passes packets. No packet can come
 * in yet: every port's MAC is off until the port is opened and has a link.
 *
 * The order matters in four places. The fill rings get their pages before
 * the rings are switched on: a frame that finds no buffer stops every RX
 * ring. The interrupt handlers are there before an interrupt is unmasked. So
 * is NAPI: a handler masks its interrupt and leaves it to NAPI to unmask it
 * again. The error interrupts are unmasked later still, by
 * edma_misc_irq_enable(), once there is somebody to report them to.
 */
int edma_setup(struct ppe_device *ppe_dev)
{
	struct regmap *regmap = ppe_dev->regmap;
	struct edma *edma = &ppe_dev->edma;
	struct device *dev = ppe_dev->dev;
	struct device_node *np;
	int i, ret;

	np = of_get_child_by_name(dev->of_node, "ethernet-dma");
	if (!np)
		return dev_err_probe(dev, -ENODEV, "no ethernet-dma node\n");

	edma->sys_clk = devm_get_clk_from_child(dev, np, "sys");
	if (IS_ERR(edma->sys_clk)) {
		ret = dev_err_probe(dev, PTR_ERR(edma->sys_clk),
				    "no EDMA system clock\n");
		goto out_put_node;
	}

	edma->apb_clk = devm_get_clk_from_child(dev, np, "apb");
	if (IS_ERR(edma->apb_clk)) {
		ret = dev_err_probe(dev, PTR_ERR(edma->apb_clk),
				    "no EDMA register clock\n");
		goto out_put_node;
	}

	edma->rst = of_reset_control_get_exclusive(np, "edma");
	if (IS_ERR(edma->rst)) {
		ret = dev_err_probe(dev, PTR_ERR(edma->rst),
				    "no EDMA reset line\n");
		goto out_put_node;
	}

	ret = clk_prepare_enable(edma->sys_clk);
	if (ret)
		goto err_put_rst;

	ret = clk_prepare_enable(edma->apb_clk);
	if (ret)
		goto err_sys_clk;

	edma->num_rx = ppe_dev->num_rx_groups;
	spin_lock_init(&edma->misc_lock);
	INIT_WORK(&edma->fault_work, edma_fault_work);

	edma_hw_init_global(ppe_dev);

	/* The ring registers hold 32 bits of address */
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_apb_clk;

	for (i = 0; i < edma->num_rx; i++) {
		ret = edma_page_pool_create(ppe_dev, &edma->rxfill[i]);
		if (ret)
			goto err_page_pool;
	}

	ret = edma_tx_rings_alloc(ppe_dev);
	if (ret)
		goto err_page_pool;

	ret = edma_rx_rings_alloc(ppe_dev);
	if (ret)
		goto err_tx_rings;

	edma_ring_maps_write(ppe_dev);
	edma_qid2rid_write_rest(ppe_dev);
	edma_qid2rid_write_host(ppe_dev);

	edma_tx_rings_configure(ppe_dev);
	edma_rx_rings_configure(ppe_dev);

	ret = edma_napi_setup(ppe_dev);
	if (ret)
		goto err_rings_stop;

	ret = edma_irq_request(ppe_dev, np);
	if (ret)
		goto err_napi;

	regmap_write(regmap, EDMA_BASE_OFFSET + EDMA_REG_PORT_CTRL,
		     EDMA_PORT_PAD_EN | EDMA_PORT_EDMA_EN);

	edma_host_rings_start(ppe_dev);

	for (i = 0; i < edma->num_rx; i++)
		napi_enable(&edma->rxdesc[i].napi);
	for (i = 0; i < edma->num_txcmpl; i++)
		napi_enable(&edma->txcmpl[i].napi);

	for (i = 0; i < edma->num_txcmpl; i++)
		edma_tx_irq_set(&edma->txcmpl[i], true);
	for (i = 0; i < edma->num_rx; i++)
		edma_rx_irq_set(&edma->rxdesc[i], true);

	of_node_put(np);

	return 0;

err_napi:
	edma_napi_free(ppe_dev);
err_rings_stop:
	edma_host_rings_stop(ppe_dev);
	edma_rx_rings_free(ppe_dev);
err_tx_rings:
	edma_tx_rings_free(ppe_dev);
err_page_pool:
	edma_page_pools_destroy(ppe_dev);
err_apb_clk:
	clk_disable_unprepare(edma->apb_clk);
err_sys_clk:
	clk_disable_unprepare(edma->sys_clk);
err_put_rst:
	reset_control_put(edma->rst);
out_put_node:
	of_node_put(np);
	return ret;
}

/*
 * The ports' netdevs are no longer registered, so every MAC is off. NAPI
 * stops before the rings it looks at go away, the host's rings are switched
 * off in the hardware before their buffers are taken back, and the pools go
 * last. The EDMA itself is left on.
 */
void edma_teardown(struct ppe_device *ppe_dev)
{
	struct edma *edma = &ppe_dev->edma;
	int i;

	for (i = 0; i < edma->num_txcmpl; i++)
		edma_tx_irq_set(&edma->txcmpl[i], false);
	for (i = 0; i < edma->num_rx; i++)
		edma_rx_irq_set(&edma->rxdesc[i], false);

	for (i = 0; i < edma->num_txcmpl; i++)
		napi_disable(&edma->txcmpl[i].napi);
	for (i = 0; i < edma->num_rx; i++)
		napi_disable(&edma->rxdesc[i].napi);

	edma_irq_free(ppe_dev);
	cancel_work_sync(&edma->fault_work);

	edma_host_rings_stop(ppe_dev);

	edma_tx_rings_free(ppe_dev);
	edma_rx_rings_free(ppe_dev);
	edma_napi_free(ppe_dev);
	edma_page_pools_destroy(ppe_dev);

	clk_disable_unprepare(edma->apb_clk);
	clk_disable_unprepare(edma->sys_clk);
	reset_control_put(edma->rst);
}
