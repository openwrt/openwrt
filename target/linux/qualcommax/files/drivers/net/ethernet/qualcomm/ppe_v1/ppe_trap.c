// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * What the switch drops, and why. It counts each such frame by a reason and by
 * the port it came from. devlink shows the reasons as traps, under the names that
 * the kernel has for most of them, and ethtool shows those of one port.
 *
 * A frame for the router with a broken or forged IP header is dropped here, as the
 * host would. A bridge does not look at the header, so one that is only bridged
 * goes on. The host can have these frames for its drop monitor instead.
 */

#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/slab.h>
#include <net/devlink.h>

#include "ppe.h"
#include "ppe_port.h"
#include "ppe_queue.h"
#include "ppe_regs.h"

/* Those that the kernel has no name for. Its own numbers are below. */
enum {
	PPE_TRAP_ID_OTHER = DEVLINK_TRAP_GENERIC_ID_MAX + 1,
	PPE_TRAP_ID_FORGED_IP,
	PPE_TRAP_ID_TOO_LONG,
	PPE_TRAP_ID_ISOLATION,
	PPE_TRAP_ID_PORT_DOWN,
	PPE_TRAP_ID_STORM,
};

/* The first one has every reason that is not named below. */
enum {
	PPE_TRAP_OTHER,
	PPE_TRAP_BROKEN_IP,
	PPE_TRAP_FORGED_IP,
	PPE_TRAP_VLAN,
	PPE_TRAP_STP,
	PPE_TRAP_SENDER,
	PPE_TRAP_NOWHERE,
	PPE_TRAP_TOO_LONG,
	PPE_TRAP_ISOLATION,
	PPE_TRAP_PORT_DOWN,
	PPE_TRAP_STORM,
	PPE_TRAP_RULE,
	/* from here on counted by the queues */
	PPE_TRAP_TAIL,
	PPE_TRAP_EARLY,
	PPE_TRAPS,
	PPE_TRAP_NONE = PPE_TRAPS,
};
static_assert(PPE_TRAP_TAIL == PPE_PORT_TRAPS);

#define PPE_TRAP(_id, _group)						\
	DEVLINK_TRAP_GENERIC(DROP, DROP, _id,				\
			     DEVLINK_TRAP_GROUP_GENERIC_ID_##_group,	\
			     DEVLINK_TRAP_METADATA_TYPE_F_IN_PORT)
#define PPE_TRAP_OWN(_id, _name, _group)				\
	DEVLINK_TRAP_DRIVER(DROP, DROP, PPE_TRAP_ID_##_id, _name,	\
			    DEVLINK_TRAP_GROUP_GENERIC_ID_##_group,	\
			    DEVLINK_TRAP_METADATA_TYPE_F_IN_PORT)

static const struct devlink_trap ppe_traps[PPE_TRAPS] = {
	[PPE_TRAP_OTHER] = PPE_TRAP_OWN(OTHER, "other", L2_DROPS),
	[PPE_TRAP_BROKEN_IP] = PPE_TRAP(CORRUPTED_IP_HDR, L3_DROPS),
	[PPE_TRAP_FORGED_IP] = PPE_TRAP_OWN(FORGED_IP, "forged_ip_hdr", L3_DROPS),
	[PPE_TRAP_VLAN] = PPE_TRAP(INGRESS_VLAN_FILTER, L2_DROPS),
	[PPE_TRAP_STP] = PPE_TRAP(INGRESS_STP_FILTER, L2_DROPS),
	[PPE_TRAP_SENDER] = PPE_TRAP(SMAC_MC, L2_DROPS),
	[PPE_TRAP_NOWHERE] = PPE_TRAP(EMPTY_TX_LIST, L2_DROPS),
	[PPE_TRAP_TOO_LONG] = PPE_TRAP_OWN(TOO_LONG, "too_long", L2_DROPS),
	[PPE_TRAP_ISOLATION] = PPE_TRAP_OWN(ISOLATION, "port_isolation", L2_DROPS),
	[PPE_TRAP_PORT_DOWN] = PPE_TRAP_OWN(PORT_DOWN, "port_down", L2_DROPS),
	[PPE_TRAP_STORM] = PPE_TRAP_OWN(STORM, "storm_limit", L2_DROPS),
	[PPE_TRAP_RULE] = PPE_TRAP(INGRESS_FLOW_ACTION_DROP, ACL_DROPS),
	[PPE_TRAP_TAIL] = PPE_TRAP(TAIL_DROP, BUFFER_DROPS),
	[PPE_TRAP_EARLY] = PPE_TRAP(EARLY_DROP, BUFFER_DROPS),
};

static const struct devlink_trap_group ppe_trap_groups[] = {
	DEVLINK_TRAP_GROUP_GENERIC(L2_DROPS, 0),
	DEVLINK_TRAP_GROUP_GENERIC(L3_DROPS, 0),
	DEVLINK_TRAP_GROUP_GENERIC(ACL_DROPS, 0),
	DEVLINK_TRAP_GROUP_GENERIC(BUFFER_DROPS, 0),
};

/*
 * The first 68 reasons are what the switch finds in a header. It has a command for
 * each, one entry before the reason, and gives the host the reason with the frame.
 */
#define PPE_REASONS		128
#define PPE_REASON_HEADERS	68

static const u8 ppe_reason_trap[PPE_REASONS] = {
	[0] = PPE_TRAP_NONE,		/* runs along with what is forwarded */
	[5] = PPE_TRAP_BROKEN_IP,	/* version */
	[6] = PPE_TRAP_BROKEN_IP,	/* length of the header */
	[8] = PPE_TRAP_BROKEN_IP,	/* header not complete */
	[9] = PPE_TRAP_BROKEN_IP,	/* total length below the header's */
	[10] = PPE_TRAP_BROKEN_IP,	/* total length above the frame's */
	[12] = PPE_TRAP_FORGED_IP,	/* fragment ends after 64 KiB */
	[15] = PPE_TRAP_BROKEN_IP,	/* checksum */
	[18] = PPE_TRAP_FORGED_IP,	/* source is the destination */
	[22] = PPE_TRAP_BROKEN_IP,	/* the same for IPv6 */
	[23] = PPE_TRAP_BROKEN_IP,
	[25] = PPE_TRAP_BROKEN_IP,
	[30] = PPE_TRAP_FORGED_IP,
	[32] = PPE_TRAP_FORGED_IP,
	[79] = PPE_TRAP_TOO_LONG,
	[80] = PPE_TRAP_TOO_LONG,
	[82] = PPE_TRAP_TOO_LONG,
	[83] = PPE_TRAP_TOO_LONG,
	[91] = PPE_TRAP_TOO_LONG,
	[108] = PPE_TRAP_VLAN,
	[109] = PPE_TRAP_VLAN,
	[110] = PPE_TRAP_NOWHERE,	/* the port is not in the VLAN */
	[111] = PPE_TRAP_RULE,
	[112] = PPE_TRAP_RULE,
	[113] = PPE_TRAP_SENDER,
	[114] = PPE_TRAP_NOWHERE,
	[115] = PPE_TRAP_STP,
	[116] = PPE_TRAP_NOWHERE,	/* the port is blocked */
	[117] = PPE_TRAP_ISOLATION,
	[119] = PPE_TRAP_PORT_DOWN,
	[122] = PPE_TRAP_NONE,		/* pause frame */
	[124] = PPE_TRAP_ISOLATION,
	[127] = PPE_TRAP_STORM,
};

/**
 * struct ppe_trapping - counters of dropped frames, continued where they wrap
 * @lock: covers the counters
 * @ctx: what devlink wants back with a frame
 * @total: sums since the driver was loaded, for the queues in the first column
 * @last: what the hardware showed when it was read last
 */
struct ppe_trapping {
	spinlock_t lock;
	void *ctx[PPE_TRAPS];
	u64 total[PPE_TRAPS][PPE_PORTS];
	u32 last[PPE_TRAPS][PPE_PORTS];
};

static bool ppe_trap_has_frames(unsigned int i)
{
	return i == PPE_TRAP_BROKEN_IP || i == PPE_TRAP_FORGED_IP;
}

static void ppe_trap_add(struct ppe_trapping *t, unsigned int i,
			 unsigned int port, u32 now)
{
	t->total[i][port] += (u32)(now - t->last[i][port]);
	t->last[i][port] = now;
}

static void ppe_trap_fold_port(struct ppe *ppe, unsigned int port)
{
	struct ppe_trapping *t = ppe->traps;
	u32 w[PPE_TBL_MAX_WORDS], sum[PPE_TRAPS + 1] = {};
	unsigned int i;

	lockdep_assert_held(&t->lock);

	for (i = 0; i < PPE_REASONS; i++) {
		ppe_tbl_read(ppe, PPE_TBL_CODE_CNT,
			     PPE_CODE_DROPS + i * PPE_PORTS + port, w);
		sum[ppe_reason_trap[i]] += w[0];
	}
	for (i = 0; i < PPE_PORT_TRAPS; i++)
		ppe_trap_add(t, i, port, sum[i]);
}

/* Called often enough that no counter wraps twice */
void ppe_trap_fold(struct ppe *ppe)
{
	unsigned int i;

	for (i = 0; i < PPE_PORTS; i++) {
		guard(spinlock_bh)(&ppe->traps->lock);
		ppe_trap_fold_port(ppe, i);
	}
}

/**
 * ppe_trap_names() - names of what ppe_trap_counts() gives
 * @data: moves on by a name each
 */
void ppe_trap_names(u8 **data)
{
	unsigned int i;

	for (i = 0; i < PPE_PORT_TRAPS; i++)
		ethtool_sprintf(data, "drop_%s", ppe_traps[i].name);
}

/**
 * ppe_trap_counts() - frames from a port that the switch dropped, by reason
 * @port: the port
 * @data: PPE_PORT_TRAPS counters
 */
void ppe_trap_counts(const struct ppe_port *port, u64 *data)
{
	struct ppe_trapping *t = port->ppe->traps;
	unsigned int i;

	guard(spinlock_bh)(&t->lock);
	ppe_trap_fold_port(port->ppe, port->id);
	for (i = 0; i < PPE_PORT_TRAPS; i++)
		data[i] = t->total[i][port->id];
}

/* What becomes of a frame for one of these reasons */
static void ppe_trap_command(struct ppe *ppe, unsigned int trap, u32 cmd)
{
	unsigned int i;

	for (i = 1; i <= PPE_REASON_HEADERS; i++)
		if (ppe_reason_trap[i] == trap)
			ppe_reg_set(ppe, PPE_TBL_L3_EXCEP_CMD, i - 1, cmd);
}

/**
 * ppe_trap_rx() - take a frame that the host has only to look at
 * @ppe: the packet engine
 * @dev: the port it came from
 * @code: what the switch says about it
 * @skb: the frame
 *
 * Return: false if the frame is for the network stack.
 */
bool ppe_trap_rx(struct ppe *ppe, struct net_device *dev, u8 code,
		 struct sk_buff *skb)
{
	struct ppe_port *port = netdev_priv(dev);
	unsigned int i;
	void *ctx;

	if (code > PPE_REASON_HEADERS)
		return false;
	i = ppe_reason_trap[code];
	if (!ppe_trap_has_frames(i))
		return false;

	ctx = READ_ONCE(ppe->traps->ctx[i]);
	if (ctx) {
		skb->protocol = eth_type_trans(skb, dev);
		skb_push(skb, ETH_HLEN);
		devlink_trap_report(ppe_to_devlink(ppe), skb, ctx, &port->dl,
				    NULL);
	}
	consume_skb(skb);

	return true;
}

/* Have devlink's word for a trap at hand. */
int ppe_trap_enter(struct devlink *devlink, const struct devlink_trap *trap,
		   void *ctx)
{
	struct ppe *ppe = ppe_from_devlink(devlink);

	WRITE_ONCE(ppe->traps->ctx[trap - ppe_traps], ctx);

	return 0;
}

void ppe_trap_leave(struct devlink *devlink, const struct devlink_trap *trap,
		    void *ctx)
{
	struct ppe *ppe = ppe_from_devlink(devlink);

	WRITE_ONCE(ppe->traps->ctx[trap - ppe_traps], NULL);
}

/* The switch has frames to give only where it checks a header. */
int ppe_trap_set_action(struct devlink *devlink, const struct devlink_trap *trap,
			enum devlink_trap_action action,
			struct netlink_ext_ack *extack)
{
	bool frames = ppe_trap_has_frames(trap - ppe_traps);
	struct ppe *ppe = ppe_from_devlink(devlink);

	if (action == DEVLINK_TRAP_ACTION_DROP) {
		if (frames)
			ppe_trap_command(ppe, trap - ppe_traps, PPE_CMD_DROP);
		return 0;
	}
	if (action != DEVLINK_TRAP_ACTION_TRAP || !frames) {
		NL_SET_ERR_MSG_FMT_MOD(extack, "the switch only counts \"%s\"",
				       trap->name);
		return -EOPNOTSUPP;
	}
	ppe_trap_command(ppe, trap - ppe_traps, PPE_CMD_TO_CPU);

	return 0;
}

/* How many frames were dropped for a reason? */
int ppe_trap_drops(struct devlink *devlink, const struct devlink_trap *trap,
		   u64 *drops)
{
	struct ppe *ppe = ppe_from_devlink(devlink);
	struct ppe_trapping *t = ppe->traps;
	unsigned int i = trap - ppe_traps, j;
	bool early = i == PPE_TRAP_EARLY;

	guard(spinlock_bh)(&t->lock);
	*drops = 0;
	if (i >= PPE_PORT_TRAPS) {
		ppe_trap_add(t, i, 0, ppe_queues_drops(ppe, early));
		*drops = t->total[i][0];
		return 0;
	}
	for (j = 0; j < PPE_PORTS; j++) {
		ppe_trap_fold_port(ppe, j);
		*drops += t->total[i][j];
	}

	return 0;
}

int ppe_traps_register(struct ppe *ppe, struct devlink *devlink)
{
	int ret;

	ret = devl_trap_groups_register(devlink, ppe_trap_groups,
					ARRAY_SIZE(ppe_trap_groups));
	if (ret)
		return ret;
	ret = devl_traps_register(devlink, ppe_traps, PPE_TRAPS, ppe);
	if (ret)
		devl_trap_groups_unregister(devlink, ppe_trap_groups,
					    ARRAY_SIZE(ppe_trap_groups));

	return ret;
}

void ppe_traps_unregister(struct devlink *devlink)
{
	devl_traps_unregister(devlink, ppe_traps, PPE_TRAPS);
	devl_trap_groups_unregister(devlink, ppe_trap_groups,
				    ARRAY_SIZE(ppe_trap_groups));
}

/**
 * ppe_trap_init() - drop broken and forged headers of frames that are routed
 * @ppe: the packet engine, with the exceptions of its flows set
 *
 * Return: 0 or -ENOMEM.
 */
int ppe_trap_init(struct ppe *ppe)
{
	unsigned int i;

	ppe->traps = devm_kzalloc(ppe->dev, sizeof(*ppe->traps), GFP_KERNEL);
	if (!ppe->traps)
		return -ENOMEM;
	spin_lock_init(&ppe->traps->lock);

	for (i = 1; i <= PPE_REASON_HEADERS; i++) {
		if (!ppe_trap_has_frames(ppe_reason_trap[i]))
			continue;
		ppe_reg_set(ppe, PPE_TBL_L3_EXCEP_CMD, i - 1, PPE_CMD_DROP);
		ppe_reg_set(ppe, PPE_TBL_L3_EXCEP_ROUTE, i - 1, 1);
		/* What is for the router itself has no route in the switch. */
		ppe_reg_set(ppe, PPE_TBL_L3_EXCEP_L2, i - 1, 1);
		ppe_reg_set(ppe, PPE_TBL_L3_EXCEP_FLOW, i - 1, 1);
	}

	return 0;
}
