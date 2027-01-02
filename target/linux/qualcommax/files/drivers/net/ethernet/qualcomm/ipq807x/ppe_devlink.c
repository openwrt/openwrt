// SPDX-License-Identifier: GPL-2.0-or-later OR MIT
/*
 * Qualcomm IPQ807x Ethernet driver: the devlink instance, a devlink port for
 * each network device, and the health reporters.
 */

#include <linux/array_size.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/ioport.h>
#include <linux/netdevice.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <net/devlink.h>

#include "edma.h"
#include "edma_regs.h"
#include "ppe.h"

/*
 * Nothing of what a devlink instance can be asked to do applies yet. The
 * instance is there for the ports and the health reporters to hang on.
 */
static const struct devlink_ops ppe_devlink_ops = {
};

/*
 * Create the devlink instance. It is registered last, when everything that
 * hangs on it is there.
 */
int ppe_devlink_alloc(struct ppe_device *ppe_dev)
{
	struct platform_device *pdev = to_platform_device(ppe_dev->dev);
	struct resource *res;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -EINVAL;

	ppe_dev->devlink = devlink_alloc(&ppe_devlink_ops, 0, ppe_dev->dev);
	if (!ppe_dev->devlink)
		return -ENOMEM;

	put_unaligned_be32(res->start, ppe_dev->switch_id.id);
	ppe_dev->switch_id.id_len = sizeof(u32);

	return 0;
}

/*
 * A physical port, numbered as in the PPE, on the switch all ports share.
 * The netdev has to be tied to its port before it is registered.
 */
int ppe_devlink_port_register(struct ppe_port *port)
{
	struct ppe_device *ppe_dev = port->ppe_dev;
	struct devlink_port_attrs attrs = {};
	int ret;

	attrs.flavour = DEVLINK_PORT_FLAVOUR_PHYSICAL;
	attrs.phys.port_number = port->port_id;
	attrs.switch_id = ppe_dev->switch_id;
	devlink_port_attrs_set(&port->devlink_port, &attrs);

	ret = devlink_port_register(ppe_dev->devlink, &port->devlink_port,
				    port->port_id);
	if (ret)
		return ret;

	port->devlink_registered = true;
	SET_NETDEV_DEVLINK_PORT(port->netdev, &port->devlink_port);

	return 0;
}

void ppe_devlink_port_unregister(struct ppe_port *port)
{
	if (!port->devlink_registered)
		return;

	devlink_port_unregister(&port->devlink_port);
	port->devlink_registered = false;
}

/*
 * ------------------------------------------------------------------------
 * The health reporters.
 *
 * edma_hw: the errors the hardware reports with its error interrupt. Its
 * recovery unmasks what the interrupt handler masked.
 * edma_ring: what the hardware handed back does not match what the driver
 * wrote down. Nothing recovers from that; it stays in error.
 * edma_rxfill: a fill ring without a single buffer. The driver says so
 * itself when the ring has buffers again.
 *
 * Where the rings stand is read while traffic runs, one register after the
 * other: it shows about where each ring is, not one instant.
 * ------------------------------------------------------------------------
 */

static void ppe_health_put_ring(struct devlink_fmsg *fmsg,
				struct regmap *regmap, u32 id, u32 prod_reg,
				u32 cons_reg)
{
	u32 prod, cons;

	regmap_read(regmap, EDMA_BASE_OFFSET + prod_reg, &prod);
	regmap_read(regmap, EDMA_BASE_OFFSET + cons_reg, &cons);

	devlink_fmsg_u32_pair_put(fmsg, "ring", id);
	devlink_fmsg_u32_pair_put(fmsg, "prod", prod & 0xffff);
	devlink_fmsg_u32_pair_put(fmsg, "cons", cons & 0xffff);
}

/* The host's TX rings and TX completion rings */
static void ppe_health_put_tx_rings(struct ppe_device *ppe_dev,
				    struct devlink_fmsg *fmsg)
{
	u32 base = ppe_dev->soc->edma_txcmpl_base;
	struct edma *edma = &ppe_dev->edma;
	struct edma_ring *ring;
	struct ppe_port *port;
	int i, q;

	devlink_fmsg_arr_pair_nest_start(fmsg, "tx_rings");
	for (i = 0; i < ARRAY_SIZE(ppe_dev->ports); i++) {
		port = ppe_dev->ports[i];
		if (!port)
			continue;

		for (q = 0; q < port->num_txq; q++) {
			ring = edma_tx_ring_get(ppe_dev, i, q);
			devlink_fmsg_obj_nest_start(fmsg);
			devlink_fmsg_u32_pair_put(fmsg, "port", i);
			devlink_fmsg_u32_pair_put(fmsg, "queue", q);
			ppe_health_put_ring(fmsg, ppe_dev->regmap, ring->id,
					    EDMA_REG_TXDESC_PROD_IDX(ring->id),
					    EDMA_REG_TXDESC_CONS_IDX(ring->id));
			devlink_fmsg_obj_nest_end(fmsg);
		}
	}
	devlink_fmsg_arr_pair_nest_end(fmsg);

	devlink_fmsg_arr_pair_nest_start(fmsg, "tx_completion_rings");
	for (i = 0; i < edma->num_txcmpl; i++) {
		ring = &edma->txcmpl[i];
		devlink_fmsg_obj_nest_start(fmsg);
		ppe_health_put_ring(fmsg, ppe_dev->regmap, ring->id,
				    EDMA_REG_TXCMPL_PROD_IDX(base, ring->id),
				    EDMA_REG_TXCMPL_CONS_IDX(base, ring->id));
		devlink_fmsg_obj_nest_end(fmsg);
	}
	devlink_fmsg_arr_pair_nest_end(fmsg);
}

/* The fill rings, with how often each was found empty, and the RX rings */
static void ppe_health_put_rx_rings(struct ppe_device *ppe_dev,
				    struct devlink_fmsg *fmsg)
{
	struct edma *edma = &ppe_dev->edma;
	struct edma_ring *ring;
	int i;

	devlink_fmsg_arr_pair_nest_start(fmsg, "rx_fill_rings");
	for (i = 0; i < edma->num_rx; i++) {
		ring = &edma->rxfill[i];
		devlink_fmsg_obj_nest_start(fmsg);
		ppe_health_put_ring(fmsg, ppe_dev->regmap, ring->id,
				    EDMA_REG_RXFILL_PROD_IDX(ring->id),
				    EDMA_REG_RXFILL_CONS_IDX(ring->id));
		devlink_fmsg_u64_pair_put(fmsg, "empty",
					  edma->rxdesc[i].rx_fill_empty);
		devlink_fmsg_obj_nest_end(fmsg);
	}
	devlink_fmsg_arr_pair_nest_end(fmsg);

	devlink_fmsg_arr_pair_nest_start(fmsg, "rx_rings");
	for (i = 0; i < edma->num_rx; i++) {
		ring = &edma->rxdesc[i];
		devlink_fmsg_obj_nest_start(fmsg);
		ppe_health_put_ring(fmsg, ppe_dev->regmap, ring->id,
				    EDMA_REG_RXDESC_PROD_IDX(ring->id),
				    EDMA_REG_RXDESC_CONS_IDX(ring->id));
		devlink_fmsg_obj_nest_end(fmsg);
	}
	devlink_fmsg_arr_pair_nest_end(fmsg);
}

static int edma_hw_recover(struct devlink_health_reporter *reporter,
			   void *priv_ctx, struct netlink_ext_ack *extack)
{
	return edma_misc_recover(devlink_health_reporter_priv(reporter));
}

static int edma_hw_diagnose(struct devlink_health_reporter *reporter,
			    struct devlink_fmsg *fmsg,
			    struct netlink_ext_ack *extack)
{
	struct ppe_device *ppe_dev = devlink_health_reporter_priv(reporter);
	struct edma *edma = &ppe_dev->edma;
	unsigned long flags;
	u32 status, enabled;
	int i;

	regmap_read(ppe_dev->regmap, EDMA_BASE_OFFSET + EDMA_REG_MISC_INT_STAT,
		    &status);

	/* What the driver left unmasked, as it keeps it itself */
	spin_lock_irqsave(&edma->misc_lock, flags);
	enabled = edma->misc_enabled;
	spin_unlock_irqrestore(&edma->misc_lock, flags);

	devlink_fmsg_u32_pair_put(fmsg, "status", status);
	devlink_fmsg_u32_pair_put(fmsg, "unmasked", enabled);
	devlink_fmsg_pair_nest_start(fmsg, "errors");
	devlink_fmsg_obj_nest_start(fmsg);
	for (i = 0; i < EDMA_MISC_NUM_ERRORS; i++)
		devlink_fmsg_u64_pair_put(fmsg, edma_misc_error_name(i),
					  edma->misc_count[i]);
	devlink_fmsg_obj_nest_end(fmsg);
	devlink_fmsg_pair_nest_end(fmsg);
	devlink_fmsg_u64_pair_put(fmsg, "no unmasked error",
				  edma->misc_unknown);
	ppe_health_put_tx_rings(ppe_dev, fmsg);

	return 0;
}

/*
 * @priv_ctx is what the report came with; there is none when the user asks
 * for a dump and none is stored.
 */
static int edma_hw_dump(struct devlink_health_reporter *reporter,
			struct devlink_fmsg *fmsg, void *priv_ctx,
			struct netlink_ext_ack *extack)
{
	struct ppe_device *ppe_dev = devlink_health_reporter_priv(reporter);
	const struct edma_hw_fault *fault = priv_ctx;

	if (fault) {
		devlink_fmsg_u32_pair_put(fmsg, "reported", fault->bits);
		devlink_fmsg_u32_pair_put(fmsg, "status", fault->raw);
	}
	ppe_health_put_tx_rings(ppe_dev, fmsg);

	return 0;
}

static int edma_ring_diagnose(struct devlink_health_reporter *reporter,
			      struct devlink_fmsg *fmsg,
			      struct netlink_ext_ack *extack)
{
	struct ppe_device *ppe_dev = devlink_health_reporter_priv(reporter);
	struct edma *edma = &ppe_dev->edma;
	u64 bad_page = 0, no_packet = 0;
	int i;

	for (i = 0; i < edma->num_rx; i++)
		bad_page += edma->rxdesc[i].rx_bad_page;
	for (i = 0; i < edma->num_txcmpl; i++)
		no_packet += edma->txcmpl[i].tx_no_packet;

	devlink_fmsg_u64_pair_put(fmsg, "RX page is not in the store",
				  bad_page);
	devlink_fmsg_u64_pair_put(fmsg, "TX completion names no packet",
				  no_packet);

	return 0;
}

/*
 * Which ring, which slot, and the words the hardware handed back: for a
 * page, what the page says it is and the status of its slot; for a
 * completion, what it names. Neither is part of a packet.
 */
static int edma_ring_dump(struct devlink_health_reporter *reporter,
			  struct devlink_fmsg *fmsg, void *priv_ctx,
			  struct netlink_ext_ack *extack)
{
	const struct edma_ring_fault *fault = priv_ctx;

	if (!fault)
		return 0;

	devlink_fmsg_string_pair_put(fmsg, "fault",
				     fault->kind == EDMA_RING_FAULT_BAD_PAGE ?
				     "RX page is not in the store" :
				     "TX completion names no packet");
	devlink_fmsg_u32_pair_put(fmsg, "ring", fault->ring);
	devlink_fmsg_u32_pair_put(fmsg, "slot", fault->slot);
	devlink_fmsg_u32_pair_put(fmsg, "word0", fault->word[0]);
	devlink_fmsg_u32_pair_put(fmsg, "word1", fault->word[1]);

	return 0;
}

static int edma_rxfill_diagnose(struct devlink_health_reporter *reporter,
				struct devlink_fmsg *fmsg,
				struct netlink_ext_ack *extack)
{
	ppe_health_put_rx_rings(devlink_health_reporter_priv(reporter), fmsg);

	return 0;
}

static int edma_rxfill_dump(struct devlink_health_reporter *reporter,
			    struct devlink_fmsg *fmsg, void *priv_ctx,
			    struct netlink_ext_ack *extack)
{
	const u8 *ring = priv_ctx;

	if (ring)
		devlink_fmsg_u32_pair_put(fmsg, "empty_ring", *ring);
	ppe_health_put_rx_rings(devlink_health_reporter_priv(reporter), fmsg);

	return 0;
}

/*
 * After a recovery the next error within the grace period is not recovered
 * from by itself: an error the hardware keeps reporting must not go round
 * without end. There is no burst period for the same reason.
 */
static const struct devlink_health_reporter_ops edma_hw_reporter_ops = {
	.name = "edma_hw",
	.recover = edma_hw_recover,
	.diagnose = edma_hw_diagnose,
	.dump = edma_hw_dump,
	.default_graceful_period = 5000,
};

static const struct devlink_health_reporter_ops edma_ring_reporter_ops = {
	.name = "edma_ring",
	.diagnose = edma_ring_diagnose,
	.dump = edma_ring_dump,
};

static const struct devlink_health_reporter_ops edma_rxfill_reporter_ops = {
	.name = "edma_rxfill",
	.diagnose = edma_rxfill_diagnose,
	.dump = edma_rxfill_dump,
};

int ppe_health_create(struct ppe_device *ppe_dev)
{
	struct devlink_health_reporter *reporter;

	reporter = devlink_health_reporter_create(ppe_dev->devlink,
						  &edma_hw_reporter_ops,
						  ppe_dev);
	if (IS_ERR(reporter))
		return PTR_ERR(reporter);
	ppe_dev->hw_reporter = reporter;

	reporter = devlink_health_reporter_create(ppe_dev->devlink,
						  &edma_ring_reporter_ops,
						  ppe_dev);
	if (IS_ERR(reporter))
		goto err;
	ppe_dev->ring_reporter = reporter;

	reporter = devlink_health_reporter_create(ppe_dev->devlink,
						  &edma_rxfill_reporter_ops,
						  ppe_dev);
	if (IS_ERR(reporter))
		goto err;
	ppe_dev->rxfill_reporter = reporter;

	return 0;

err:
	ppe_health_destroy(ppe_dev);
	return PTR_ERR(reporter);
}

void ppe_health_destroy(struct ppe_device *ppe_dev)
{
	if (ppe_dev->rxfill_reporter)
		devlink_health_reporter_destroy(ppe_dev->rxfill_reporter);
	if (ppe_dev->ring_reporter)
		devlink_health_reporter_destroy(ppe_dev->ring_reporter);
	if (ppe_dev->hw_reporter)
		devlink_health_reporter_destroy(ppe_dev->hw_reporter);
	ppe_dev->rxfill_reporter = NULL;
	ppe_dev->ring_reporter = NULL;
	ppe_dev->hw_reporter = NULL;
}
