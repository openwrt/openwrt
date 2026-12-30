// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * What devlink shows: the chip, how full its tables and its packet memory are, whether
 * the DMA engine is well, why a queue does not send, and what the switch has dropped.
 */

#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <net/devlink.h>

#include "ppe.h"
#include "ppe_edma.h"
#include "ppe_fields.h"
#include "ppe_flow.h"
#include "ppe_l2.h"
#include "ppe_port.h"
#include "ppe_queue.h"
#include "ppe_regs.h"

/* The pool for what arrives, and behind it the admission groups of the queues */
#define PPE_SB			0
#define PPE_SB_IN_POOLS		1
#define PPE_SB_OUT_POOLS	4
/* A port's own queues */
#define PPE_SB_TCS		8

/* A queue is silent if it has sent nothing for so long, in ms. */
#define PPE_SILENT		100

/* The hardware tells how much there is now. The most is that of all looks. */
struct ppe_occ {
	u32 now;
	u32 max;
};

/**
 * struct ppe_devlink - what is behind the devlink instance
 * @ppe: the packet engine
 * @dma: tells of the DMA engine, and starts it again
 * @queues: tells of the queues that do not send
 * @failed: has the engine started again, for the interrupt
 * @silent: tells of a port that does not send, for the watchdog of its device
 * @up: the instance is registered
 * @in: buffers with what a port has received
 * @out: buffers that wait in a port's queues
 */
struct ppe_devlink {
	struct ppe *ppe;
	struct devlink_health_reporter *dma;
	struct devlink_health_reporter *queues;
	struct work_struct failed;
	struct work_struct silent;
	bool up;
	struct ppe_occ in[PPE_PORTS];
	struct ppe_occ out[PPE_PORTS][PPE_SB_TCS];
};

/* The chip */

static int ppe_devlink_info(struct devlink *devlink,
			    struct devlink_info_req *req,
			    struct netlink_ext_ack *extack)
{
	const struct ppe_devlink *d = devlink_priv(devlink);
	u32 id = ppe_rd(d->ppe, PPE_SWITCH_ID);
	char text[8];
	int ret;

	snprintf(text, sizeof(text), "0x%02lx", FIELD_GET(PPE_SWITCH_ID_CHIP, id));
	ret = devlink_info_version_fixed_put(req,
					     DEVLINK_INFO_VERSION_GENERIC_ASIC_ID,
					     text);
	if (ret)
		return ret;
	snprintf(text, sizeof(text), "0x%02lx", FIELD_GET(PPE_SWITCH_ID_REV, id));

	return devlink_info_version_fixed_put(req,
					      DEVLINK_INFO_VERSION_GENERIC_ASIC_REV,
					      text);
}

/* Tables */

static u64 ppe_devlink_res_used(void *priv)
{
	const struct ppe_res *r = priv;

	return bitmap_weight(r->used, r->count);
}

static u64 ppe_devlink_fdb_used(void *priv)
{
	return ppe_l2_fdb_used(priv);
}

static u64 ppe_devlink_flows_used(void *priv)
{
	return ppe_flow_used(priv);
}

static u64 ppe_devlink_sessions_used(void *priv)
{
	return ppe_flow_sessions(priv);
}

static int ppe_devlink_table(struct devlink *devlink, unsigned int id,
			     const char *name, u64 size,
			     devlink_resource_occ_get_t *used, void *priv)
{
	struct devlink_resource_size_params params;
	int ret;

	devlink_resource_size_params_init(&params, size, size, 1,
					  DEVLINK_RESOURCE_UNIT_ENTRY);
	ret = devl_resource_register(devlink, name, size, id,
				     DEVLINK_RESOURCE_ID_PARENT_TOP, &params);
	if (!ret)
		devl_resource_occ_get_register(devlink, id, used, priv);

	return ret;
}

static int ppe_devlink_tables(struct ppe *ppe, struct devlink *devlink)
{
	unsigned int i;
	int ret;

	/* 0 stands for the top of the tree. */
	ret = ppe_devlink_table(devlink, 1, "fdb", PPE_FDB_ENTRIES,
				ppe_devlink_fdb_used, ppe) ?:
	      ppe_devlink_table(devlink, 2, "flow",
				ppe->tbl[PPE_TBL_FLOW_CNT].count,
				ppe_devlink_flows_used, ppe) ?:
	      ppe_devlink_table(devlink, 3, "pppoe_session", PPE_SESSIONS,
				ppe_devlink_sessions_used, ppe);
	for (i = 0; !ret && i < PPE_RES_COUNT; i++)
		ret = ppe_devlink_table(devlink, 4 + i, ppe_res_name(i),
					ppe->res[i].count, ppe_devlink_res_used,
					&ppe->res[i]);

	return ret;
}

/* Packet memory. The driver sizes all of it, so there is nothing to set. */

static int ppe_sb_pool(struct devlink *devlink, unsigned int sb, u16 pool,
		       struct devlink_sb_pool_info *info)
{
	const struct ppe_devlink *d = devlink_priv(devlink);
	struct ppe_ac_grp e;

	info->cell_size = PPE_BUF_SIZE;
	info->threshold_type = DEVLINK_SB_THRESHOLD_TYPE_DYNAMIC;
	if (pool < PPE_SB_IN_POOLS) {
		info->pool_type = DEVLINK_SB_POOL_TYPE_INGRESS;
		info->size = d->ppe->soc->bm_shared * PPE_BUF_SIZE;
		return 0;
	}
	ppe_entry_get(d->ppe, AC_GRP, pool - PPE_SB_IN_POOLS, ac_grp, &e);
	info->pool_type = DEVLINK_SB_POOL_TYPE_EGRESS;
	info->size = e.limit * PPE_BUF_SIZE;

	return 0;
}

/* A threshold is the exponent of the share that one may have of what is left. */
static int ppe_sb_port_pool(struct devlink_port *dl, unsigned int sb, u16 pool,
			    u32 *threshold)
{
	const struct ppe_port *port = container_of(dl, struct ppe_port, dl);
	struct ppe_bm_port_fc e;

	*threshold = 0;
	if (pool < PPE_SB_IN_POOLS) {
		ppe_entry_get(port->ppe, BM_PORT_FC, PPE_BM_PORT(port->id),
			      bm_port_fc, &e);
		*threshold = e.weight;
	}

	return 0;
}

static int ppe_sb_tc_pool(struct devlink_port *dl, unsigned int sb, u16 tc,
			  enum devlink_sb_pool_type type, u16 *pool,
			  u32 *threshold)
{
	const struct ppe_port *port = container_of(dl, struct ppe_port, dl);
	struct ppe_ac_uni e;

	if (type == DEVLINK_SB_POOL_TYPE_INGRESS) {
		*pool = 0;
		return ppe_sb_port_pool(dl, sb, 0, threshold);
	}
	ppe_entry_get(port->ppe, AC_UNI, port->queues.set.first + tc, ac_uni, &e);
	*pool = PPE_SB_IN_POOLS + e.group;
	*threshold = e.weight;

	return 0;
}

static void ppe_occ_look(struct ppe_occ *o, u32 buffers)
{
	o->now = buffers;
	o->max = max(o->max, buffers);
}

static int ppe_sb_look(struct devlink *devlink, unsigned int sb)
{
	struct ppe_devlink *d = devlink_priv(devlink);
	struct ppe *ppe = d->ppe;
	struct ppe_port *port;
	unsigned int i;
	u32 n;

	for_each_ppe_port(ppe, port) {
		ppe_tbl_read(ppe, PPE_TBL_BM_CNT, PPE_BM_PORT(port->id), &n);
		ppe_occ_look(&d->in[port->id], n);
		for (i = 0; i < PPE_SB_TCS; i++)
			ppe_occ_look(&d->out[port->id][i],
				     ppe_queue_depth(ppe, port->queues.set.first + i));
	}

	return 0;
}

static int ppe_sb_max_clear(struct devlink *devlink, unsigned int sb)
{
	struct ppe_devlink *d = devlink_priv(devlink);

	memset(d->in, 0, sizeof(d->in));
	memset(d->out, 0, sizeof(d->out));

	return 0;
}

static int ppe_sb_tc_used(struct devlink_port *dl, unsigned int sb, u16 tc,
			  enum devlink_sb_pool_type type, u32 *now, u32 *max)
{
	const struct ppe_port *port = container_of(dl, struct ppe_port, dl);
	const struct ppe_devlink *d = port->ppe->devlink;
	const struct ppe_occ *o = type == DEVLINK_SB_POOL_TYPE_INGRESS ?
				  &d->in[port->id] : &d->out[port->id][tc];

	*now = o->now * PPE_BUF_SIZE;
	*max = o->max * PPE_BUF_SIZE;

	return 0;
}

static int ppe_sb_port_used(struct devlink_port *dl, unsigned int sb, u16 pool,
			    u32 *now, u32 *max)
{
	u32 tc_now, tc_max, threshold;
	unsigned int tc;
	u16 in;

	if (pool < PPE_SB_IN_POOLS)
		return ppe_sb_tc_used(dl, sb, 0, DEVLINK_SB_POOL_TYPE_INGRESS,
				      now, max);
	*now = 0;
	*max = 0;
	for (tc = 0; tc < PPE_SB_TCS; tc++) {
		ppe_sb_tc_pool(dl, sb, tc, DEVLINK_SB_POOL_TYPE_EGRESS, &in,
			       &threshold);
		if (in != pool)
			continue;
		ppe_sb_tc_used(dl, sb, tc, DEVLINK_SB_POOL_TYPE_EGRESS, &tc_now,
			       &tc_max);
		*now += tc_now;
		*max += tc_max;
	}

	return 0;
}

static const struct devlink_ops ppe_devlink_ops = {
	.info_get = ppe_devlink_info,
	.sb_pool_get = ppe_sb_pool,
	.sb_port_pool_get = ppe_sb_port_pool,
	.sb_tc_pool_bind_get = ppe_sb_tc_pool,
	.sb_occ_snapshot = ppe_sb_look,
	.sb_occ_max_clear = ppe_sb_max_clear,
	.sb_occ_port_pool_get = ppe_sb_port_used,
	.sb_occ_tc_port_bind_get = ppe_sb_tc_used,
	.trap_init = ppe_trap_enter,
	.trap_fini = ppe_trap_leave,
	.trap_action_set = ppe_trap_set_action,
	.trap_drop_counter_get = ppe_trap_drops,
};

struct devlink *ppe_to_devlink(struct ppe *ppe)
{
	return priv_to_devlink(ppe->devlink);
}

struct ppe *ppe_from_devlink(struct devlink *devlink)
{
	const struct ppe_devlink *d = devlink_priv(devlink);

	return d->ppe;
}

/* The DMA engine */

static int ppe_dma_recover(struct devlink_health_reporter *reporter,
			   void *ctx, struct netlink_ext_ack *extack)
{
	struct ppe_devlink *d = devlink_health_reporter_priv(reporter);

	rtnl_lock();
	ppe_edma_recover(d->ppe);
	rtnl_unlock();

	return 0;
}

/* Frames that the engine has carried by each ring, as a count that wraps */
static void ppe_rings_show(struct ppe *ppe, struct devlink_fmsg *fmsg, bool tx)
{
	unsigned int n = tx ? ppe->soc->edma.txdesc_rings :
			      ppe->soc->edma.rxdesc_rings, i;
	u32 frames;

	devlink_fmsg_arr_pair_nest_start(fmsg, tx ? "sent" : "received");
	for (i = 0; i < n; i++) {
		frames = ppe_rd(ppe, tx ? EDMA_TX_CNT(i) : EDMA_RX_CNT(i));
		if (!frames)
			continue;
		devlink_fmsg_obj_nest_start(fmsg);
		devlink_fmsg_u32_pair_put(fmsg, "ring", i);
		devlink_fmsg_u32_pair_put(fmsg, "frames", frames);
		devlink_fmsg_obj_nest_end(fmsg);
	}
	devlink_fmsg_arr_pair_nest_end(fmsg);
}

static int ppe_dma_diagnose(struct devlink_health_reporter *reporter,
			    struct devlink_fmsg *fmsg,
			    struct netlink_ext_ack *extack)
{
	struct ppe_devlink *d = devlink_health_reporter_priv(reporter);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(d->ppe->edma->misc); i++) {
		if (d->ppe->soc->edma.misc_mask & BIT(i))
			devlink_fmsg_u32_pair_put(fmsg, d->ppe->soc->edma.misc[i],
						  READ_ONCE(d->ppe->edma->misc[i]));
	}
	ppe_rings_show(d->ppe, fmsg, false);
	ppe_rings_show(d->ppe, fmsg, true);

	return 0;
}

/* An empty buffer of no length is what stops the engine for real. */
static int ppe_dma_test(struct devlink_health_reporter *reporter,
			struct netlink_ext_ack *extack)
{
	struct ppe_devlink *d = devlink_health_reporter_priv(reporter);
	int ret = ppe_edma_break(d->ppe);

	if (ret)
		NL_SET_ERR_MSG(extack, "all ports are down");

	return ret;
}

static const struct devlink_health_reporter_ops ppe_dma_reporter = {
	.name = "dma",
	.recover = ppe_dma_recover,
	.diagnose = ppe_dma_diagnose,
	.test = ppe_dma_test,
};

/* Queues */

/**
 * struct ppe_queue_look - a queue, some time after the last look
 * @sent: counter of its bytes then
 * @waits: it had something to send
 * @port: the port it leads to
 */
struct ppe_queue_look {
	u32 sent;
	bool waits;
	u8 port;
};

/* Why does a queue keep what is in it? @others: the port has sent from other queues. */
static const char *ppe_queue_why(struct ppe *ppe, u16 queue, u8 port, bool others)
{
	const struct net_device *dev = port < PPE_PORTS ? ppe->ports[port] : NULL;
	u32 closed, debt;

	ppe_tbl_read(ppe, PPE_TBL_DEQ_DIS, queue, &closed);
	ppe_tbl_read(ppe, PPE_TBL_PORT_SHAPER_SIGN, port, &debt);
	if (closed)
		return "closed by the driver";
	if (port == PPE_PORT_CPU && READ_ONCE(ppe->edma->dead))
		return "DMA engine has stopped";
	if (dev && !netif_carrier_ok(dev))
		return "no link";
	if (!(ppe_rd(ppe, PPE_L0_LISTS(queue)) & PPE_L0_LISTS_ANY))
		return "lost by the scheduler";
	if (others)
		return "others go first";
	if (debt)
		return "port is over its rate";

	return port == PPE_PORT_CPU ? "host takes nothing" : "MAC takes nothing";
}

/* The frame that would leave a queue next, without anything from inside it */
static void ppe_queue_head_show(struct ppe *ppe, struct devlink_fmsg *fmsg,
				u16 queue)
{
	struct ppe_frame f;
	char to[18];
	u32 w[PPE_WORDS_frame];
	u8 mac[ETH_ALEN];
	u32 head;

	ppe_tbl_read(ppe, PPE_TBL_QUEUE_HEAD, queue, &head);
	if (head & PPE_QUEUE_EMPTY)
		return;
	ppe_tbl_read(ppe, PPE_TBL_FRAME, FIELD_GET(PPE_QUEUE_FIRST, head), w);
	ppe_unpack_frame(w, &f);
	u64_to_ether_addr(f.to, mac);
	snprintf(to, sizeof(to), "%pM", mac);

	devlink_fmsg_pair_nest_start(fmsg, "first");
	devlink_fmsg_obj_nest_start(fmsg);
	devlink_fmsg_u32_pair_put(fmsg, "from port", f.in);
	devlink_fmsg_string_pair_put(fmsg, "to", to);
	devlink_fmsg_u32_pair_put(fmsg, "length", f.len);
	devlink_fmsg_u32_pair_put(fmsg, "priority", f.prio);
	devlink_fmsg_u32_pair_put(fmsg, "CPU code", f.code);
	devlink_fmsg_u32_pair_put(fmsg, "service", f.service);
	devlink_fmsg_obj_nest_end(fmsg);
	devlink_fmsg_pair_nest_end(fmsg);
}

static int ppe_queues_show(struct ppe *ppe, struct devlink_fmsg *fmsg)
{
	unsigned int i, n = ppe->res[PPE_RES_QUEUE].count, found = 0;
	unsigned long sends = 0;
	const char *why;
	u32 port;

	struct ppe_queue_look *look __free(kfree) = kcalloc(n, sizeof(*look),
							    GFP_KERNEL);
	if (!look)
		return -ENOMEM;

	for (i = 0; i < n; i++) {
		ppe_tbl_read(ppe, PPE_TBL_L0_PORT_MAP, i, &port);
		look[i].port = port % PPE_PORTS;
		look[i].waits = ppe_queue_depth(ppe, i);
		look[i].sent = ppe_queue_sent(ppe, i);
	}
	msleep(PPE_SILENT);
	for (i = 0; i < n; i++)
		if (ppe_queue_sent(ppe, i) != look[i].sent) {
			look[i].waits = false;
			sends |= BIT(look[i].port);
		}

	devlink_fmsg_arr_pair_nest_start(fmsg, "silent");
	for (i = 0; i < n; i++) {
		if (!look[i].waits || !ppe_queue_depth(ppe, i))
			continue;
		why = ppe_queue_why(ppe, i, look[i].port,
				    sends & BIT(look[i].port));
		devlink_fmsg_obj_nest_start(fmsg);
		devlink_fmsg_u32_pair_put(fmsg, "queue", i);
		devlink_fmsg_u32_pair_put(fmsg, "port", look[i].port);
		devlink_fmsg_u32_pair_put(fmsg, "buffers",
					  ppe_queue_depth(ppe, i));
		devlink_fmsg_string_pair_put(fmsg, "why", why);
		ppe_queue_head_show(ppe, fmsg, i);
		devlink_fmsg_obj_nest_end(fmsg);
		found++;
	}
	devlink_fmsg_arr_pair_nest_end(fmsg);

	return found;
}

static int ppe_queues_diagnose(struct devlink_health_reporter *reporter,
			       struct devlink_fmsg *fmsg,
			       struct netlink_ext_ack *extack)
{
	struct ppe_devlink *d = devlink_health_reporter_priv(reporter);
	int ret = ppe_queues_show(d->ppe, fmsg);

	if (!ret)
		devlink_health_reporter_state_update(reporter,
						     DEVLINK_HEALTH_REPORTER_STATE_HEALTHY);

	return min(ret, 0);
}

static int ppe_queues_dump(struct devlink_health_reporter *reporter,
			   struct devlink_fmsg *fmsg, void *ctx,
			   struct netlink_ext_ack *extack)
{
	struct ppe_devlink *d = devlink_health_reporter_priv(reporter);

	return min(ppe_queues_show(d->ppe, fmsg), 0);
}

/* There is nothing to recover: the cause is to be found, and the dump keeps it. */
static const struct devlink_health_reporter_ops ppe_queues_reporter = {
	.name = "queue",
	.diagnose = ppe_queues_diagnose,
	.dump = ppe_queues_dump,
};

static void ppe_queues_silent(struct work_struct *work)
{
	struct ppe_devlink *d = container_of(work, struct ppe_devlink, silent);

	devlink_health_report(d->queues, "a port does not send", NULL);
}

/* A port has not sent what the host gave it. Called by the watchdog of its device. */
void ppe_devlink_silent(struct ppe *ppe)
{
	struct ppe_devlink *d = ppe->devlink;

	if (READ_ONCE(d->up))
		schedule_work(&d->silent);
}

static void ppe_dma_failed(struct work_struct *work)
{
	struct ppe_devlink *d = container_of(work, struct ppe_devlink, failed);

	if (READ_ONCE(d->ppe->edma->dead))
		devlink_health_report(d->dma, "the DMA engine has stopped", NULL);
	else
		devlink_health_reporter_state_update(d->dma,
						     DEVLINK_HEALTH_REPORTER_STATE_HEALTHY);
}

/* The DMA engine has stopped for good, or runs again. Its interrupt calls this too. */
void ppe_devlink_dma(struct ppe *ppe)
{
	struct ppe_devlink *d = ppe->devlink;

	if (READ_ONCE(d->up))
		schedule_work(&d->failed);
}

/* Ports */

int ppe_devlink_port_add(struct ppe_port *port)
{
	struct devlink *devlink = priv_to_devlink(port->ppe->devlink);
	const char *name = dev_name(port->ppe->dev);
	struct devlink_port_attrs attrs = {
		.flavour = DEVLINK_PORT_FLAVOUR_PHYSICAL,
		.phys.port_number = port->id,
	};
	int ret;

	attrs.switch_id.id_len = min(strlen(name), sizeof(attrs.switch_id.id));
	memcpy(attrs.switch_id.id, name, attrs.switch_id.id_len);
	devlink_port_attrs_set(&port->dl, &attrs);

	ret = devlink_port_register(devlink, &port->dl, port->id);
	if (!ret)
		SET_NETDEV_DEVLINK_PORT(port->dev, &port->dl);

	return ret;
}

/* The port's device is gone, or never was. */
void ppe_devlink_port_del(struct ppe_port *port)
{
	if (port->dev->devlink_port)
		devlink_port_unregister(&port->dl);
}

/* The instance */

int ppe_devlink_init(struct ppe *ppe)
{
	struct ppe_devlink *d;
	struct devlink *devlink;
	int ret;

	devlink = devlink_alloc(&ppe_devlink_ops, sizeof(*d), ppe->dev);
	if (!devlink)
		return -ENOMEM;
	d = devlink_priv(devlink);
	d->ppe = ppe;
	INIT_WORK(&d->failed, ppe_dma_failed);
	INIT_WORK(&d->silent, ppe_queues_silent);
	ppe->devlink = d;

	devl_lock(devlink);
	d->dma = devl_health_reporter_create(devlink, &ppe_dma_reporter, d);
	ret = PTR_ERR_OR_ZERO(d->dma);
	if (ret)
		goto unlock;
	d->queues = devl_health_reporter_create(devlink, &ppe_queues_reporter, d);
	ret = PTR_ERR_OR_ZERO(d->queues);
	if (ret)
		goto destroy_dma;
	ret = ppe_traps_register(ppe, devlink);
	if (ret)
		goto destroy_queues;
	ret = ppe_devlink_tables(ppe, devlink);
	if (!ret)
		ret = devl_sb_register(devlink, PPE_SB,
				       ppe->soc->buffers * PPE_BUF_SIZE,
				       PPE_SB_IN_POOLS, PPE_SB_OUT_POOLS, 1,
				       PPE_SB_TCS);
	if (!ret)
		goto unlock;

	devl_resources_unregister(devlink);
	ppe_traps_unregister(devlink);
destroy_queues:
	devl_health_reporter_destroy(d->queues);
destroy_dma:
	devl_health_reporter_destroy(d->dma);
unlock:
	devl_unlock(devlink);
	if (ret)
		devlink_free(devlink);

	return ret;
}

void ppe_devlink_exit(struct ppe *ppe)
{
	struct devlink *devlink = priv_to_devlink(ppe->devlink);

	devl_lock(devlink);
	devl_sb_unregister(devlink, PPE_SB);
	devl_resources_unregister(devlink);
	ppe_traps_unregister(devlink);
	devl_health_reporter_destroy(ppe->devlink->queues);
	devl_health_reporter_destroy(ppe->devlink->dma);
	devl_unlock(devlink);
	devlink_free(devlink);
}

/* Everything that it shows is there. */
int ppe_devlink_start(struct ppe *ppe)
{
	devlink_register(priv_to_devlink(ppe->devlink));
	WRITE_ONCE(ppe->devlink->up, true);
	if (READ_ONCE(ppe->edma->dead))
		schedule_work(&ppe->devlink->failed);

	return 0;
}

void ppe_devlink_stop(struct ppe *ppe)
{
	WRITE_ONCE(ppe->devlink->up, false);
	disable_work_sync(&ppe->devlink->failed);
	disable_work_sync(&ppe->devlink->silent);
	devlink_unregister(priv_to_devlink(ppe->devlink));
}
