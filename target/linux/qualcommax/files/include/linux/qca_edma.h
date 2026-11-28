/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/* The Qualcomm EDMA conduit and the PPE switch behind it. */

#ifndef __LINUX_QCA_EDMA_H
#define __LINUX_QCA_EDMA_H

#include <linux/netdevice.h>

struct dsa_switch;

/**
 * struct qca_edma_gso - what the egress of a flow takes whole
 * @features: the features of every device the frame passes before it leaves
 * @max_segs: the most segments of one GSO frame the devices take unsplit
 * @max_size: the largest GSO frame, in bytes
 * @flist: the frame passes a qdisc that may cut a merged frame into its
 *	segments in software, in front of a device that takes a frame list
 *	whole: the aggregate is then built as a frame list, so that a cut
 *	gives back the frames as they were received, each in its own buffer
 */
struct qca_edma_gso {
	netdev_features_t features;
	unsigned int max_segs;
	unsigned int max_size;
	bool flist;
};

/**
 * struct qca_edma_switch_ops - what the switch behind the conduit provides
 * @flow_gso: fill @gso with what the egress of flow @flow, as the frame @skb
 *	would take it, takes as a GSO frame; returns false when @flow has no
 *	such egress, or when the frame must not leave as a merged one
 * @flow_xmit: send on a frame the switch routed to the CPU port on flow
 *	@flow, finished; returns false to leave it to the receive path
 * @port_dev: the netdev the stack receives a frame on that the switch
 *	forwarded to the CPU port from port @port, or NULL for a port that has
 *	none
 * @vp_rx: take a frame the switch returned that was sent with the virtual
 *	source port @port, with skb->data at its Ethernet header; returns false
 *	when no such port exists, and the frame is dropped
 * @tx_wake: the conduit's transmit queue @queue takes frames again: a qdisc
 *	of the switch that stopped because the queue refused a frame
 *	(qca_edma_port_xmit_ready()) may go on. Called from the queue's
 *	completion poll and when the conduit opens, with bottom halves off
 */
struct qca_edma_switch_ops {
	bool (*flow_gso)(struct dsa_switch *ds, const struct sk_buff *skb,
			 u32 flow, struct qca_edma_gso *gso);
	bool (*flow_xmit)(struct dsa_switch *ds, struct sk_buff *skb, u32 flow);
	struct net_device *(*port_dev)(struct dsa_switch *ds, u32 port);
	bool (*vp_rx)(struct dsa_switch *ds, struct sk_buff *skb, u32 port);
	void (*tx_wake)(struct dsa_switch *ds, unsigned int queue);
};

int qca_edma_switch_register(struct net_device *conduit, struct dsa_switch *ds,
			     const struct qca_edma_switch_ops *ops);
void qca_edma_switch_unregister(struct net_device *conduit);
netdev_tx_t qca_edma_port_xmit(struct sk_buff *skb, struct net_device *conduit,
			       unsigned int port);
bool qca_edma_port_xmit_ready(struct net_device *conduit, unsigned int queue);
/* The service code of a frame the host sends out of a named switch port. The
 * host has already forwarded it, so the switch programs the code to keep it
 * out of the flow lookup.
 */
#define QCA_EDMA_SC_PORT_TX	18
void qca_edma_port_flush(struct net_device *conduit, unsigned int queue);
/* What qca_edma_src_xmit() did with a frame it took. */
#define QCA_EDMA_SRC_SENT	0
#define QCA_EDMA_SRC_PARKED	1
#define QCA_EDMA_SRC_DROPPED	2

int qca_edma_src_xmit(struct sk_buff *skb, struct net_device *conduit,
		      unsigned int port);
netdev_tx_t qca_edma_src_port_xmit(struct sk_buff *skb,
				   struct net_device *conduit,
				   unsigned int port);

/**
 * struct qca_edma_src_stats - what the transmits that name a source port did
 * @parked: frames that waited for room
 * @drained: parked frames sent
 * @dropped: frames freed for want of room, or on the way down
 * @park_drv: parks with the queue stopped for its ring
 * @park_stack: parks with the queue stopped for its byte limit
 * @park_ring: parks with the queue running, the ring refusing the frame
 * @park_order: parks behind frames already waiting, with the queue running
 * @split: GSO frames the engine cannot take whole, cut into segments here
 * @split_segs: the segments they were cut into
 * @queued: frames qca_edma_src_port_xmit() put on the ring
 * @busy: frames it refused, which stayed with the qdisc
 *
 * A park counts under every stop it found, so one with both stops set is in
 * @park_drv and @park_stack.
 */
struct qca_edma_src_stats {
	u64 parked;
	u64 drained;
	u64 dropped;
	u64 park_drv;
	u64 park_stack;
	u64 park_ring;
	u64 park_order;
	u64 split;
	u64 split_segs;
	u64 queued;
	u64 busy;
};

void qca_edma_src_stats(struct net_device *conduit,
			struct qca_edma_src_stats *st);

bool qca_ppe_vp_flow_tso(const struct net_device *dev, const u8 *dest, bool v6,
			 const void *saddr, const void *daddr, __be16 sport,
			 __be16 dport);

#endif
