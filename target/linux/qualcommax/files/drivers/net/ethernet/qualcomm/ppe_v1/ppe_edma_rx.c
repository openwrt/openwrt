// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Receive. The switch spreads frames over a ring per core by a hash of the
 * flow, and the engine puts a preheader in front of each that names the port
 * it came from. Aggregates are made by the core's GRO only.
 */

#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/hash.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/prefetch.h>
#include <net/gro.h>
#include <net/page_pool/helpers.h>
#include <net/xdp.h>

#include "ppe_flow.h"
#include "ppe_mroute.h"
#include "ppe_port.h"
#include "ppe_tc.h"

#define PPE_RX_BATCH	4

struct ppe_rx_frame {
	void *data;			/* start of the buffer */
	u64 status;
};

void ppe_rx_fill(struct ppe_rxq *q)
{
	struct ppe_rx_ring *r = &q->ring;
	u16 mask = r->size - 1, prod = q->prod;
	u16 end = (q->slot - 1) & mask;

	/*
	 * The slot before the oldest buffer stays empty, or the engine would
	 * take a full ring for an empty one.
	 */
	while (prod != end) {
		struct ppe_rx_buf *b = &r->buf[prod];

		/* A buffer that the engine passed over is still there. */
		if (likely(!b->page)) {
			b->page = page_pool_dev_alloc_frag(r->pool, &b->off,
							   PPE_RX_BUF_SIZE);
			if (unlikely(!b->page))
				break;
			b->dma = page_pool_get_dma_addr(b->page) + b->off +
				 NET_SKB_PAD;
		}
		r->fill[prod] = cpu_to_le64(b->dma |
					    FIELD_PREP(EDMA_FILL_LEN,
						       PPE_RX_BUF_LEN));
		prod = (prod + 1) & mask;
	}

	if (prod != q->prod) {
		q->prod = prod;
		/* The buffers come before the index that hands them over. */
		dma_wmb();
		ppe_wr(q->ppe, EDMA_RXFILL(q->fill_id) + EDMA_RXFILL_PROD, prod);
	}

	/*
	 * Without memory the next frame may find no buffer and raise no
	 * interrupt, so ask again soon, but do not keep the core busy.
	 */
	if (unlikely(prod != end)) {
		q->no_buf++;
		mod_timer(&q->refill, jiffies + msecs_to_jiffies(10));
	}
}

void ppe_rx_refill_timer(struct timer_list *t)
{
	struct ppe_rxq *q = timer_container_of(q, t, refill);

	napi_schedule(&q->napi);
}

/* The engine hands the buffers back in the order it got them, as a rule. */
static struct ppe_rx_buf *ppe_rx_find(struct ppe_rxq *q, u32 dma)
{
	const struct ppe_rx_ring *r = &q->ring;
	u16 slot;

	for (slot = q->slot; slot != q->prod; slot = (slot + 1) & (r->size - 1))
		if (likely(r->buf[slot].dma == dma && r->buf[slot].page))
			return &r->buf[slot];
	q->bad_buf++;

	return NULL;
}

/*
 * Go on to the oldest buffer that is still out after the one at @slot came
 * back. If half a ring of later ones came back before it, the engine passed it
 * over and it can be used again.
 */
static void ppe_rx_advance(struct ppe_rxq *q, u16 slot)
{
	u16 mask = q->ring.size - 1;
	int behind = (slot - q->slot) & mask;

	for (; q->slot != q->prod; q->slot = (q->slot + 1) & mask, behind--) {
		if (!q->ring.buf[q->slot].page)
			continue;
		if (likely(behind <= q->ring.size / 2))
			break;
		q->lost_buf++;
	}
}

/* Take a received buffer off the ring and have its headers fetched. */
static void ppe_rx_take(struct ppe_rxq *q, u64 desc, struct ppe_rx_frame *f)
{
	struct ppe_rx_buf *b = ppe_rx_find(q, lower_32_bits(desc));

	f->status = desc;
	f->data = NULL;
	if (unlikely(!b))
		return;

	page_pool_dma_sync_for_cpu(q->ring.pool, b->page, b->off + NET_SKB_PAD,
				   EDMA_PREHEADER +
				   FIELD_GET(EDMA_RX_LEN, desc));
	f->data = page_address(b->page) + b->off;
	b->page = NULL;
	ppe_rx_advance(q, b - q->ring.buf);
	prefetch(f->data + NET_SKB_PAD);
	prefetch(f->data + NET_SKB_PAD + L1_CACHE_BYTES);
}

static void ppe_rx_csum(struct ppe_rx_stats *stats, struct sk_buff *skb,
			const __le32 *ph, u64 status)
{
	unsigned int type = FIELD_GET(EDMA_RX_TYPE, status);
	unsigned int l3, l4, end;
	const void *nh;
	__sum16 sum;
	u32 w;

	/* TCP and UDP are checked by the engine. IPv6 has no header checksum. */
	if (BIT(type) & EDMA_RX_TYPES_L4) {
		if (!(status & EDMA_RX_L4_OK) ||
		    !(status & EDMA_RX_L3_OK || type & EDMA_RX_TYPE_IPV6))
			return;
		skb->ip_summed = CHECKSUM_UNNECESSARY;
		stats->csum_ok++;
		return;
	}

	if (type == EDMA_RX_TYPE_NOT_IP)
		return;

	/*
	 * Everything else over IP is summed from the L4 header to the end of
	 * the packet. A padded frame is left to software: the stack takes the
	 * padding it trims off out of the sum, but the engine never put it in.
	 */
	w = le32_to_cpu(ph[4]);
	l3 = FIELD_GET(EDMA_RXPH_L3_OFFSET, w);
	l4 = FIELD_GET(EDMA_RXPH_L4_OFFSET, w);
	if (l3 < ETH_HLEN || l4 <= l3 || l4 > ETH_HLEN + skb_headlen(skb))
		return;

	nh = skb->data + l3 - ETH_HLEN;
	if (type & EDMA_RX_TYPE_IPV6)
		end = l3 + sizeof(struct ipv6hdr) +
		      ntohs(((const struct ipv6hdr *)nh)->payload_len);
	else
		end = l3 + ntohs(((const struct iphdr *)nh)->tot_len);
	if (ETH_HLEN + skb->len > end)
		return;

	sum = (__force __sum16)htons(FIELD_GET(EDMA_RXPH_CSUM,
					       le32_to_cpu(ph[6])));
	skb->csum = csum_partial(skb->data, l4 - ETH_HLEN, csum_unfold(~sum));
	skb->ip_summed = CHECKSUM_COMPLETE;
	stats->csum_sum++;
}

static void ppe_rx_hash(struct sk_buff *skb, u32 w)
{
	unsigned int type = FIELD_GET(EDMA_RXPH_HASH_TYPE, w);

	/* 21 bits, of which the stack wants 32 that all vary */
	if (type == EDMA_RXPH_HASH_L4 || type == EDMA_RXPH_HASH_L3)
		skb_set_hash(skb, hash_32(FIELD_GET(EDMA_RXPH_HASH, w), 32),
			     type == EDMA_RXPH_HASH_L4 ? PKT_HASH_TYPE_L4 :
							 PKT_HASH_TYPE_L3);
}

/*
 * Give the skb the C-tag that the engine took out of the frame. An S-tag stays
 * in the frame, and the C-tag belongs behind it.
 */
static struct sk_buff *ppe_rx_vlan(struct sk_buff *skb, netdev_features_t features,
				   u16 tci, u32 w)
{
	if (likely(!(w & EDMA_PH_STAG) && features & NETIF_F_HW_VLAN_CTAG_RX)) {
		__vlan_hwaccel_put_tag(skb, htons(ETH_P_8021Q), tci);
		return skb;
	}

	if (__vlan_insert_inner_tag(skb, htons(ETH_P_8021Q), tci,
				    w & EDMA_PH_STAG ? VLAN_ETH_HLEN :
						       ETH_HLEN)) {
		dev_kfree_skb_any(skb);
		return NULL;
	}

	return skb;
}

/* Has the frame got the tags of a flow's next hop? */
static bool ppe_rx_routed(const struct ppe *ppe, const struct sk_buff *skb, u32 w)
{
	return FIELD_GET(EDMA_RXPH_HASH_TYPE, w) == EDMA_RXPH_HASH_FLOW &&
	       ppe_flow_routes(ppe, skb->data);
}

/*
 * Has the frame come from another domain than those of the flow with its addresses and
 * ports? The flow would take all that follow as well, so it ends.
 */
static bool ppe_rx_stray(struct ppe *ppe, u8 code, u32 w)
{
	if (likely(code != EDMA_CODE_FLOW_IF))
		return false;
	ppe_flow_stray(ppe, FIELD_GET(EDMA_RXPH_HASH, w));

	return true;
}

/*
 * A frame that has hit a flow, but has to be seen by the host, has got the tags
 * of the flow's next hop. Take them off. Returns the VLAN it came in with, 0 for
 * none, or -ENOENT if nobody knows.
 */
static int ppe_rx_unroute(struct ppe *ppe, unsigned int port,
			  struct sk_buff *skb, u32 *w, u64 *status)
{
	if (*w & EDMA_PH_STAG) {
		memmove(skb->data + VLAN_HLEN, skb->data, 2 * ETH_ALEN);
		__skb_pull(skb, VLAN_HLEN);
		*w &= ~EDMA_PH_STAG;
		/* The engine's offsets and sum count with the tag. */
		*status = FIELD_PREP(EDMA_RX_TYPE, EDMA_RX_TYPE_NOT_IP);
	}

	return ppe_flow_entered(ppe, FIELD_GET(EDMA_RXPH_HASH, *w), port,
				port == PPE_PORT_CPU ? NULL :
				(const struct ethhdr *)skb->data);
}

/*
 * The switch forwarded or flooded a frame itself if it names no reason for
 * handing it over, or gives the host its share of what goes to a group.
 */
static bool ppe_rx_forwarded(u8 bridged, u8 code, u32 w2,
			     const struct sk_buff *skb)
{
	if (!bridged || (bridged & PPE_BRIDGED_NO_STAG && w2 & EDMA_PH_STAG))
		return false;
	if (!code)
		return !(bridged & PPE_BRIDGED_NO_GROUP) ||
		       skb->pkt_type != PACKET_MULTICAST;

	return code == EDMA_CODE_MOVED || code == EDMA_CODE_GROUP;
}

/*
 * Has the switch made a frame ready for an interface of another device? It names the
 * flow that it has routed the frame by, and port 0 as the source if that comes from
 * a shaper. All others are bridged. Return the port number of the interface, or 0.
 */
static u8 ppe_rx_number(const __le32 *ph, bool *bridged)
{
	u32 w1 = le32_to_cpu(ph[1]);
	unsigned int dst = FIELD_GET(EDMA_PH_DST, w1);
	unsigned int number = FIELD_GET(EDMA_PH_PORT, dst);

	if (likely((dst & EDMA_PH_TYPE) != EDMA_PH_IS_PORT ||
		   number < PPE_PORTS || number >= PPE_VPORTS) ||
	    FIELD_GET(EDMA_RXPH_CPU_CODE, le32_to_cpu(ph[4])))
		return 0;

	*bridged = FIELD_GET(EDMA_PH_PORT, w1) &&
		   FIELD_GET(EDMA_RXPH_HASH_TYPE, le32_to_cpu(ph[2])) !=
		   EDMA_RXPH_HASH_FLOW;

	return number;
}

/*
 * The switch does not know the way of a frame that it got from an interface of
 * another device, or the one that it is for (@to) does not take it. The stack takes it
 * as received there. That device has counted it, and a tag on it was only for the
 * switch.
 */
static void ppe_rx_back(struct ppe_rxq *q, struct sk_buff *skb, u8 number,
			u8 to, u64 status)
{
	const __le32 *ph = (const __le32 *)(skb->data - EDMA_PREHEADER);
	const struct ppe_lane *l = &q->ppe->lanes[number];
	struct net_device *dev = rcu_dereference(l->dev);
	u8 code = FIELD_GET(EDMA_RXPH_CPU_CODE, le32_to_cpu(ph[4]));
	u32 w2 = le32_to_cpu(ph[2]);

	if (unlikely(!dev)) {
		q->no_port++;
		dev_kfree_skb_any(skb);
		return;
	}
	if (ppe_rx_routed(q->ppe, skb, w2)) {
		ppe_rx_stray(q->ppe, code, w2);
		ppe_rx_unroute(q->ppe, PPE_PORT_CPU, skb, &w2, &status);
	}
	/* The address had just gone, and the frame went to all ports. */
	if (!to && !code &&
	    ether_addr_to_u64(skb->data) != READ_ONCE(l->router)) {
		q->flooded++;
		dev_kfree_skb_any(skb);
		return;
	}

	q->back.packets++;
	q->back.bytes += skb->len;
	skb->protocol = eth_type_trans(skb, dev);
	ppe_rx_csum(&q->back, skb, ph, status);
	ppe_rx_hash(skb, w2);
	skb_record_rx_queue(skb, q->idx);
	napi_gro_receive(&q->napi, skb);
}

/*
 * Hand over the frames for lanes, as many at a time as go to the same one. The stack
 * gets what GRO holds before that: it may be the frame before the first one of the
 * same flow.
 */
static void ppe_rx_lanes_flush(struct ppe_rxq *q)
{
	struct gro_node *gro = &q->napi.gro;
	unsigned int i, n;

	if (!q->lane_count)
		return;

	/* gro_flush_normal(), which modules cannot call */
	gro_flush(gro, false);
	if (gro->rx_count) {
		netif_receive_skb_list(&gro->rx_list);
		INIT_LIST_HEAD(&gro->rx_list);
		gro->rx_count = 0;
	}

	for (i = 0; i < q->lane_count; i += n) {
		for (n = 1; i + n < q->lane_count; n++)
			if (q->lane_no[i + n] != q->lane_no[i])
				break;
		ppe_lane_xmit(q->ppe, q->lane_no[i], &q->lane[i], n);
	}
	q->lane_count = 0;
}

static void ppe_rx_deliver(struct ppe_rxq *q, struct sk_buff *skb, u64 status)
{
	const __le32 *ph = (const __le32 *)(skb->data - EDMA_PREHEADER);
	u32 src = FIELD_GET(EDMA_PH_SRC, le32_to_cpu(ph[1]));
	u32 w2 = le32_to_cpu(ph[2]), w4 = le32_to_cpu(ph[4]);
	u8 code = FIELD_GET(EDMA_RXPH_CPU_CODE, w4);
	u16 tci = FIELD_GET(EDMA_PH_CTAG_TCI, le32_to_cpu(ph[3]));
	bool tagged = w2 & EDMA_PH_CTAG;
	struct net_device *dev = NULL;
	struct ppe_rx_stats *stats;
	netdev_features_t features;
	struct ppe_port *port;
	unsigned int number, to;
	bool bridged;

	/*
	 * What a lane does not take, and what the switch has a reason for, may be of the
	 * same flow as frames that wait for the lane: the FIN of a connection is.
	 */
	to = ppe_rx_number(ph, &bridged);
	if (unlikely(to || (code && code < EDMA_CODE_COPY_OUT)))
		ppe_rx_lanes_flush(q);

	if (to && !bridged) {
		ppe_lane_send(q->ppe, to, skb, tagged, tci);
		return;
	}

	/* Copies have the tags with which the frame arrived, or leaves. */
	if (unlikely(code >= EDMA_CODE_COPY_OUT)) {
		if (!tagged || !__vlan_insert_inner_tag(skb, htons(ETH_P_8021Q), tci,
							w2 & EDMA_PH_STAG ?
							VLAN_ETH_HLEN : ETH_HLEN))
			ppe_sample_rx(q->ppe, FIELD_GET(EDMA_PH_PORT, src),
				      code == EDMA_CODE_COPY_OUT, skb);
		else
			dev_kfree_skb_any(skb);
		return;
	}

	if (likely((src & EDMA_PH_TYPE) == EDMA_PH_IS_PORT)) {
		number = FIELD_GET(EDMA_PH_PORT, src);
		if (number >= PPE_PORTS && number < PPE_VPORTS) {
			if (!ppe_mroute_rx(q->ppe, skb, number, code))
				ppe_rx_back(q, skb, number, to, status);
			return;
		}
		if (number < PPE_PORTS)
			dev = rcu_dereference(q->ppe->rx_dev[number]);
	}
	if (unlikely(!dev)) {
		q->no_port++;
		dev_kfree_skb_any(skb);
		return;
	}

	if (unlikely(code) && ppe_trap_rx(q->ppe, dev, code, skb))
		return;

	port = netdev_priv(dev);

	if (unlikely(code && ppe_rx_routed(q->ppe, skb, w2))) {
		int vid = -ENOENT;

		if (!ppe_rx_stray(q->ppe, code, w2))
			vid = ppe_rx_unroute(q->ppe, port->id, skb, &w2, &status);
		if (vid < 0) {
			q->no_flow++;
			dev_kfree_skb_any(skb);
			return;
		}
		tagged = vid;
		tci = vid;
	}

	/*
	 * The sender has moved. The frame itself goes where it should, this is
	 * a copy for the bridge to learn from. Addressed to its own sender, it
	 * ends in the bridge, or in the stack if the sender has an address of
	 * the bridge. No protocol takes it there.
	 */
	if (unlikely(code == EDMA_CODE_MOVED)) {
		struct ethhdr *eth = (struct ethhdr *)skb->data;

		ether_addr_copy(eth->h_dest, eth->h_source);
		eth->h_proto = htons(ETH_P_LOOPBACK);
	}

	stats = &port->rx_stats[q->idx];
	stats->packets++;
	stats->bytes += skb->len;

	/* The tag goes back in before anything is counted from the start. */
	features = READ_ONCE(dev->features);
	if (unlikely(tagged && (w2 & EDMA_PH_STAG ||
				!(features & NETIF_F_HW_VLAN_CTAG_RX)))) {
		skb = ppe_rx_vlan(skb, features, tci, w2);
		if (!skb)
			return;
		skb->protocol = eth_type_trans(skb, dev);
	} else {
		skb->protocol = eth_type_trans(skb, dev);
		if (features & NETIF_F_RXCSUM)
			ppe_rx_csum(stats, skb, ph, status);
		if (tagged)
			skb = ppe_rx_vlan(skb, features, tci, w2);
	}
	if (skb->ip_summed == CHECKSUM_NONE)
		stats->csum_none++;

	if (features & NETIF_F_RXHASH)
		ppe_rx_hash(skb, w2);
	skb_record_rx_queue(skb, q->idx);

	skb->offload_fwd_mark = ppe_rx_forwarded(READ_ONCE(port->bridged), code,
						 w2, skb);

	dev = rcu_dereference(port->in);
	if (unlikely(dev))
		ppe_in_take(dev, skb);
	else
		napi_gro_receive(&q->napi, skb);
}

static void ppe_rx_free_buf(struct ppe_rxq *q, void *data)
{
	page_pool_put_full_page(q->ring.pool, virt_to_head_page(data), true);
}

/*
 * The next buffer of a frame that did not fit in one. Without a place for it,
 * or without the start of the frame, the frame is dropped when its last buffer
 * has come.
 */
static void ppe_rx_more(struct ppe_rxq *q, const struct ppe_rx_frame *f)
{
	struct sk_buff *skb = q->skb;

	if (likely(f->data && !q->broken &&
		   skb_shinfo(skb)->nr_frags < MAX_SKB_FRAGS)) {
		struct page *page = virt_to_head_page(f->data);

		skb_add_rx_frag(skb, skb_shinfo(skb)->nr_frags, page,
				f->data + PPE_RX_HEADROOM - page_address(page),
				FIELD_GET(EDMA_RX_LEN, f->status),
				PPE_RX_BUF_SIZE);
	} else {
		q->broken = true;
		if (f->data)
			ppe_rx_free_buf(q, f->data);
	}

	if (f->status & EDMA_RX_MORE)
		return;

	q->skb = NULL;
	if (unlikely(q->broken)) {
		q->broken = false;
		q->no_frame++;
		dev_kfree_skb_any(skb);
		return;
	}
	ppe_rx_deliver(q, skb, q->status);
}

static void ppe_rx_frame(struct ppe_rxq *q, const struct ppe_rx_frame *f)
{
	struct sk_buff *skb;

	if (unlikely(q->skb || q->broken)) {
		ppe_rx_more(q, f);
		return;
	}

	if (unlikely(!f->data)) {
		q->broken = f->status & EDMA_RX_MORE;
		return;
	}

	skb = napi_build_skb(f->data, PPE_RX_BUF_SIZE);
	if (unlikely(!skb)) {
		q->no_skb++;
		q->broken = f->status & EDMA_RX_MORE;
		ppe_rx_free_buf(q, f->data);
		return;
	}
	skb_mark_for_recycle(skb);
	skb_reserve(skb, PPE_RX_HEADROOM);
	__skb_put(skb, FIELD_GET(EDMA_RX_LEN, f->status));

	if (unlikely(f->status & EDMA_RX_MORE)) {
		q->skb = skb;
		q->status = f->status;
		return;
	}

	ppe_rx_deliver(q, skb, f->status);
}

/* Take a frame for an interface with a lane out of the way of the stack. */
static bool ppe_rx_lane(struct ppe_rxq *q, const struct ppe_rx_frame *f)
{
	const __le32 *ph = f->data + NET_SKB_PAD;
	void *data = f->data + PPE_RX_HEADROOM;
	struct xdp_frame *xdpf = f->data;
	unsigned int len;
	bool bridged;
	u8 number;

	if (unlikely(!f->data || q->skb || q->broken ||
		     f->status & EDMA_RX_MORE))
		return false;

	len = FIELD_GET(EDMA_RX_LEN, f->status);
	number = ppe_rx_number(ph, &bridged);
	if (!number)
		number = ppe_mroute_turn(q->ppe, &data, &len, ph, f->status);
	else if (!ppe_lane_takes(q->ppe, number, ph, len, bridged))
		return false;
	if (!number)
		return false;

	/* The preheader lies behind it, and was read above. */
	*xdpf = (struct xdp_frame) {
		.data = data,
		.len = len,
		.headroom = data - f->data - sizeof(*xdpf),
		.mem_type = MEM_TYPE_PAGE_POOL,
		.frame_sz = PPE_RX_BUF_SIZE,
	};
	q->lane[q->lane_count] = xdpf;
	q->lane_no[q->lane_count++] = number;

	return true;
}

static void ppe_rx_dim(struct ppe_rxq *q)
{
	struct dim_sample s = {};

	if (!READ_ONCE(q->ppe->edma->rx_dim))
		return;

	dim_update_sample(++q->events, q->packets, q->bytes, &s);
	net_dim(&q->dim, &s);
}

int ppe_rx_poll(struct napi_struct *napi, int budget)
{
	struct ppe_rxq *q = container_of(napi, struct ppe_rxq, napi);
	u32 reg = EDMA_RXDESC(q->desc_id);
	u16 mask = q->ring.size - 1;
	u16 prod, cons = q->cons;
	int done, n;

	/* netpoll has nothing to receive for. */
	if (unlikely(!budget))
		return 0;

	guard(rcu)();

	prod = ppe_rd(q->ppe, reg + EDMA_RXDESC_PROD) & mask;
	n = min_t(int, (prod - cons) & mask, budget);
	ppe_ring_sync(q->ppe->dev, q->ring.desc_dma, q->ring.size, cons, n);

	for (done = 0; done < n;) {
		int i, batch = min(n - done, PPE_RX_BATCH);
		struct ppe_rx_frame f[PPE_RX_BATCH];

		for (i = 0; i < batch; i++) {
			u64 desc = le64_to_cpu(READ_ONCE(q->ring.desc[cons]));

			q->bytes += FIELD_GET(EDMA_RX_LEN, desc);
			ppe_rx_take(q, desc, &f[i]);
			cons = (cons + 1) & mask;
		}
		for (i = 0; i < batch; i++) {
			if (!ppe_rx_lane(q, &f[i]))
				ppe_rx_frame(q, &f[i]);
		}
		done += batch;
		if (q->lane_count > ARRAY_SIZE(q->lane) - PPE_RX_BATCH)
			ppe_rx_lanes_flush(q);
	}

	if (done) {
		/*
		 * ppe_edma_rx_wait(): what these frames were looked up in may
		 * change after that.
		 */
		smp_mb();
		WRITE_ONCE(q->packets, q->packets + done);
		/* Pairs with ppe_edma_rx_end() */
		smp_store_release(&q->cons, cons);
		ppe_wr(q->ppe, reg + EDMA_RXDESC_CONS, cons);
	}
	ppe_rx_fill(q);
	ppe_rx_lanes_flush(q);

	if (done < budget && napi_complete_done(napi, done)) {
		ppe_rx_dim(q);
		ppe_wr(q->ppe, EDMA_RXDESC_INT(q->desc_id) + EDMA_INT_MASK,
		       EDMA_INT_RX);
	}

	return done;
}

/* Give all buffers back. The engine is stopped and so is the poll. */
void ppe_rx_drop_all(struct ppe_rxq *q)
{
	struct ppe_rx_ring *r = &q->ring;
	unsigned int i;

	dev_kfree_skb_any(q->skb);
	q->skb = NULL;
	q->broken = false;
	for (i = 0; i < r->size; i++) {
		if (!r->buf[i].page)
			continue;
		page_pool_put_full_page(r->pool, r->buf[i].page, false);
		r->buf[i].page = NULL;
	}
}
