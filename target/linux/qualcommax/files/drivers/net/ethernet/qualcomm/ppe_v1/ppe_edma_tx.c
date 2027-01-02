// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Transmit. A frame that is not segmented gets its preheader in the headroom.
 * For a segmented one the headers are copied to a buffer of the ring, so an
 * aggregate can be sent as several frames without a write to the skb, which a
 * packet tap or a retransmit queue may share.
 */

#include <linux/dma-mapping.h>
#include <linux/if_pppox.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/ppp_defs.h>
#include <linux/prefetch.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <net/inet_ecn.h>
#include <net/ip6_checksum.h>
#include <net/netdev_queues.h>
#include <net/xdp.h>

#include "ppe_mroute.h"
#include "ppe_port.h"
#include "ppe_shape.h"

/* The longest headers that ppe_tx_l4_ok() lets through, and the first piece */
static_assert(EDMA_PREHEADER + ETH_HLEN + 2 * VLAN_HLEN + PPPOE_SES_HLEN +
	      sizeof(struct ipv6hdr) + 60 + EDMA_TX_MIN_PIECE <=
	      PPE_TX_HDR_SIZE);

/* What goes with the preheader of a frame from another device: a line of the cache */
#define PPE_XDP_FIRST	64u

/* RFC 8289, sections 4.2 and 4.3 */
#define PPE_XDP_TARGET		(5 * NSEC_PER_MSEC)
#define PPE_XDP_INTERVAL	(100 * NSEC_PER_MSEC)

struct ppe_tx_cb {
	u32 bytes;
};

#define PPE_TX_CB(skb)	((struct ppe_tx_cb *)(skb)->cb)

struct ppe_tx_piece {
	struct page *page;
	unsigned int off;
	unsigned int len;
};

/* Walks the data of an skb and of the skbs on its frag_list. */
struct ppe_tx_walk {
	const struct sk_buff *skb;
	const struct sk_buff *next;
	unsigned int skip;
	int frag;
};

static void ppe_tx_walk_init(struct ppe_tx_walk *w, const struct sk_buff *skb,
			     unsigned int skip)
{
	w->skb = skb;
	w->next = skb_shinfo(skb)->frag_list;
	w->skip = skip;
	w->frag = -1;
}

static bool ppe_tx_walk_next(struct ppe_tx_walk *w, struct ppe_tx_piece *p)
{
	for (;;) {
		const struct skb_shared_info *si = skb_shinfo(w->skb);

		if (w->frag < 0) {
			const void *data = w->skb->data + w->skip;

			p->len = skb_headlen(w->skb) - w->skip;
			w->skip = 0;
			w->frag = 0;
			if (p->len) {
				p->page = virt_to_page(data);
				p->off = offset_in_page(data);
				return true;
			}
		}

		if (w->frag < si->nr_frags) {
			const skb_frag_t *frag = &si->frags[w->frag++];

			p->page = skb_frag_page(frag);
			p->off = skb_frag_off(frag);
			p->len = skb_frag_size(frag);
			return true;
		}

		if (!w->next)
			return false;
		w->skb = w->next;
		w->next = w->skb->next;
		w->frag = -1;
	}
}

/*
 * Bytes of payload that go out with the headers, because the engine does not
 * take so few in a buffer of their own.
 */
static unsigned int ppe_tx_extra(const struct sk_buff *skb, unsigned int hlen)
{
	unsigned int rest = skb_headlen(skb) - hlen;

	return rest < EDMA_TX_MIN_PIECE ? rest : 0;
}

/*
 * How many pieces the next frame of an aggregate takes when @len bytes of
 * payload go with its headers: all, or those up to the end of the last whole
 * segment. The receiver of a forwarded aggregate gets the segments it was made
 * from.
 */
static unsigned int ppe_tx_frame_pieces(struct ppe_tx_walk w, unsigned int len,
					unsigned int gso_size, bool *last)
{
	unsigned int n = 0, whole = 0;
	struct ppe_tx_piece p;

	while (!(*last = !ppe_tx_walk_next(&w, &p))) {
		if (++n == EDMA_TX_MAX_PIECES)
			return whole;
		len += p.len;
		if (!(len % gso_size))
			whole = n;
	}

	return n;
}

static bool ppe_tx_frames_ok(const struct sk_buff *skb, unsigned int hlen)
{
	unsigned int extra = ppe_tx_extra(skb, hlen);
	struct ppe_tx_piece p;
	struct ppe_tx_walk w;
	unsigned int i, n;
	bool last;

	ppe_tx_walk_init(&w, skb, hlen + extra);
	for (i = 0; i < PPE_TX_FRAMES; i++) {
		n = ppe_tx_frame_pieces(w, extra, skb_shinfo(skb)->gso_size,
					&last);
		if (last || !n)
			return last;
		while (n--)
			ppe_tx_walk_next(&w, &p);
		extra = 0;
	}

	return false;
}

static bool ppe_tx_pieces_ok(const struct sk_buff *skb, unsigned int skip,
			     unsigned int max)
{
	struct ppe_tx_walk w;
	struct ppe_tx_piece p;
	bool small = false;
	unsigned int n = 0;

	ppe_tx_walk_init(&w, skb, skip);
	while (ppe_tx_walk_next(&w, &p)) {
		if (small || ++n > max)
			return false;
		small = p.len < EDMA_TX_MIN_PIECE;
	}

	return true;
}

/* An aggregate of one segment is an ordinary frame. */
static bool ppe_tx_is_tso(const struct sk_buff *skb)
{
	return skb_is_gso(skb) &&
	       skb->len > skb_tcp_all_headers(skb) + skb_shinfo(skb)->gso_size;
}

/*
 * The engine has room for one S-tag and one C-tag, in this order. A tag it is
 * to add to a frame that brings one of the same kind does not get out.
 */
static bool ppe_tx_tag_ok(const struct sk_buff *skb)
{
	__be16 proto = ((const struct ethhdr *)skb->data)->h_proto;

	return !eth_type_vlan(proto) ||
	       (proto == htons(ETH_P_8021Q) &&
		skb->vlan_proto == htons(ETH_P_8021AD));
}

/*
 * Whether the engine sums and segments the TCP or UDP at @l4. It finds the IP
 * header behind an S-tag, a C-tag and a PPPoE header, each of which can be
 * missing, but not behind two C-tags. It sums the addresses in the IP header;
 * an option or an extension header can name another destination, which is the
 * one that counts.
 */
static bool ppe_tx_l4_ok(const struct sk_buff *skb, unsigned int l4, u8 l4proto,
			 bool *pppoe)
{
	__be16 proto = ((const struct ethhdr *)skb->data)->h_proto;
	bool stag = false, ctag = false;
	unsigned int off = ETH_HLEN;

	if (skb_vlan_tag_present(skb)) {
		stag = skb->vlan_proto == htons(ETH_P_8021AD);
		ctag = !stag;
	}
	for (; eth_type_vlan(proto); off += VLAN_HLEN) {
		if (off + VLAN_HLEN > l4 || ctag ||
		    (stag && proto == htons(ETH_P_8021AD)))
			return false;
		stag = proto == htons(ETH_P_8021AD);
		ctag = !stag;
		proto = ((const struct vlan_hdr *)(skb->data + off))->h_vlan_encapsulated_proto;
	}

	*pppoe = proto == htons(ETH_P_PPP_SES);
	if (*pppoe) {
		off += PPPOE_SES_HLEN;
		if (off > l4)
			return false;
		switch (*(const __be16 *)(skb->data + off - 2)) {
		case htons(PPP_IP):
			proto = htons(ETH_P_IP);
			break;
		case htons(PPP_IPV6):
			proto = htons(ETH_P_IPV6);
			break;
		}
	}

	if (proto == htons(ETH_P_IP)) {
		const struct iphdr *iph = (const void *)(skb->data + off);

		return off + sizeof(*iph) == l4 && iph->protocol == l4proto;
	}
	if (proto == htons(ETH_P_IPV6)) {
		const struct ipv6hdr *ip6h = (const void *)(skb->data + off);

		return off + sizeof(*ip6h) == l4 && ip6h->nexthdr == l4proto;
	}

	return false;
}

static bool ppe_tx_csum_ok(const struct sk_buff *skb)
{
	unsigned int l4 = skb_checksum_start_offset(skb);
	bool pppoe;

	switch (skb->csum_offset) {
	case offsetof(struct tcphdr, check):
		return ppe_tx_l4_ok(skb, l4, IPPROTO_TCP, &pppoe);
	case offsetof(struct udphdr, check):
		return ppe_tx_l4_ok(skb, l4, IPPROTO_UDP, &pppoe);
	default:
		return false;
	}
}

static bool ppe_tx_gso_ok(const struct sk_buff *skb)
{
	unsigned int hlen;
	bool pppoe;

	if (!(skb_shinfo(skb)->gso_type & (SKB_GSO_TCPV4 | SKB_GSO_TCPV6)) ||
	    !skb_transport_header_was_set(skb) ||
	    skb_headlen(skb) < skb_transport_offset(skb) + sizeof(struct tcphdr) ||
	    !ppe_tx_l4_ok(skb, skb_transport_offset(skb), IPPROTO_TCP, &pppoe))
		return false;

	if (!ppe_tx_is_tso(skb))
		return true;

	hlen = skb_tcp_all_headers(skb);

	return skb_shinfo(skb)->gso_size >= EDMA_TX_MIN_MSS &&
	       skb_headlen(skb) >= hlen &&
	       ppe_tx_pieces_ok(skb, hlen + ppe_tx_extra(skb, hlen),
				UINT_MAX) &&
	       ppe_tx_frames_ok(skb, hlen);
}

netdev_features_t ppe_tx_features(struct sk_buff *skb, struct net_device *dev,
				  netdev_features_t features)
{
	if (skb_is_gso(skb) && !ppe_tx_gso_ok(skb))
		features &= ~NETIF_F_GSO_MASK;
	if (skb->ip_summed == CHECKSUM_PARTIAL && !ppe_tx_csum_ok(skb))
		features &= ~(NETIF_F_GSO_MASK | NETIF_F_CSUM_MASK);
	if (skb_vlan_tag_present(skb) && !ppe_tx_tag_ok(skb))
		features &= ~(NETIF_F_HW_VLAN_CTAG_TX |
			      NETIF_F_HW_VLAN_STAG_TX);

	return features;
}

static void ppe_tx_preheader(const struct ppe_txq *q, void *to,
			     const struct sk_buff *skb, u16 first, bool csum,
			     u32 mss)
{
	u32 w[EDMA_PREHEADER_WORDS] = {
		[0] = first & (q->ring.size - 1),
		[1] = READ_ONCE(q->dst),
		[4] = FIELD_PREP(EDMA_TXPH_SERVICE, PPE_SERVICE_PORT_TX),
		[6] = mss,
	};

	if (csum) {
		w[4] |= EDMA_TXPH_OFFLOAD;
		w[6] |= EDMA_TXPH_L4_CSUM;
	}

	if (skb_vlan_tag_present(skb)) {
		u16 tci = skb_vlan_tag_get(skb);

		w[4] |= EDMA_TXPH_OFFLOAD;
		if (skb->vlan_proto == htons(ETH_P_8021AD)) {
			w[2] = EDMA_PH_STAG;
			w[3] = FIELD_PREP(EDMA_PH_STAG_TCI, tci);
			w[4] |= EDMA_TXPH_STAG_ADD;
		} else {
			w[2] = EDMA_PH_CTAG;
			w[3] = tci;
			w[4] |= EDMA_TXPH_CTAG_ADD;
		}
	}

	memcpy(to, w, sizeof(w));
}

static void ppe_tx_desc(struct ppe_txq *q, u16 i, dma_addr_t dma,
			unsigned int len, u64 flags)
{
	q->ring.desc[i & (q->ring.size - 1)] =
		cpu_to_le64(lower_32_bits(dma) | flags |
			    FIELD_PREP(EDMA_DESC_LEN, len));
}

static bool ppe_tx_map(struct ppe_txq *q, u16 i, const struct ppe_tx_piece *p,
		       u64 flags)
{
	struct ppe_tx_buf *b = &q->ring.buf[i & (q->ring.size - 1)];
	struct device *dev = q->ppe->dev;
	dma_addr_t dma;

	dma = dma_map_page(dev, p->page, p->off, p->len, DMA_TO_DEVICE);
	if (unlikely(dma_mapping_error(dev, dma)))
		return false;

	b->dma = dma;
	b->len = p->len;
	ppe_tx_desc(q, i, dma, p->len, flags);

	return true;
}

static void ppe_tx_unmap(struct ppe_txq *q, u16 i, unsigned int n)
{
	for (; n; n--, i++) {
		struct ppe_tx_buf *b = &q->ring.buf[i & (q->ring.size - 1)];

		b->n = 0;
		if (!b->len)
			continue;
		dma_unmap_page(q->ppe->dev, b->dma, b->len, DMA_TO_DEVICE);
		b->len = 0;
	}
}

/* Close a frame of @n descriptors: the engine ends it where MORE is clear. */
static void ppe_tx_end(struct ppe_txq *q, u16 first, unsigned int n,
		       struct sk_buff *skb)
{
	u16 mask = q->ring.size - 1;

	q->ring.desc[(first + n - 1) & mask] &= cpu_to_le64(~EDMA_DESC_MORE);
	q->ring.buf[first & mask].n = n;
	q->ring.buf[first & mask].skb = skb;
	q->ring.buf[first & mask].xdp = false;
}

/* Send @skb as it is. Returns the descriptors used, 0 without memory. */
static unsigned int ppe_tx_single(struct ppe_txq *q, struct sk_buff *skb,
				  u16 first)
{
	unsigned int len = skb_headlen(skb);
	struct ppe_tx_piece p;
	struct ppe_tx_walk w;
	unsigned int n = 1;

	/* Everything after the linear part, which goes out with the preheader. */
	ppe_tx_walk_init(&w, skb, 0);
	w.frag = 0;

	ppe_tx_preheader(q, __skb_push(skb, EDMA_PREHEADER), skb, first,
			 skb->ip_summed == CHECKSUM_PARTIAL, 0);

	p.page = virt_to_page(skb->data);
	p.off = offset_in_page(skb->data);
	p.len = len + EDMA_PREHEADER;
	if (!ppe_tx_map(q, first, &p, 0))
		return 0;
	ppe_tx_desc(q, first, q->ring.buf[first & (q->ring.size - 1)].dma, len,
		    EDMA_DESC_PREHEADER | EDMA_DESC_MORE |
		    FIELD_PREP(EDMA_DESC_OFFSET, EDMA_PREHEADER));

	for (; ppe_tx_walk_next(&w, &p); n++) {
		if (!ppe_tx_map(q, first + n, &p, EDMA_DESC_MORE)) {
			ppe_tx_unmap(q, first, n);
			return 0;
		}
	}
	ppe_tx_end(q, first, n, skb);

	return n;
}

struct ppe_tx_tso {
	unsigned int hlen;
	unsigned int extra;		/* payload beside the headers */
	unsigned int sent;		/* payload of the frames before */
	unsigned int segs;		/* segments of the frames before */
	bool pppoe;
};

/*
 * The headers of one frame of an aggregate. The engine derives those of each
 * segment from them.
 */
static void ppe_tx_tso_headers(struct ppe_txq *q, const struct sk_buff *skb,
			       u16 first, const struct ppe_tx_tso *t,
			       unsigned int payload, bool last)
{
	const struct skb_shared_info *si = skb_shinfo(skb);
	const struct tcphdr *th = tcp_hdr(skb);
	unsigned int l4len = tcp_hdrlen(skb) + payload;
	void *hdr = q->ring.hdr +
		    (first & (q->ring.size - 1)) / 2 * PPE_TX_HDR_SIZE;
	struct tcphdr *new_th = hdr + EDMA_PREHEADER + skb_transport_offset(skb);
	void *new_nh;

	ppe_tx_preheader(q, hdr, skb, first, true,
			 payload > si->gso_size ? si->gso_size : 0);
	memcpy(hdr + EDMA_PREHEADER, skb->data, t->hlen + t->extra);

	/*
	 * One frame carries the headers the stack made for it, but those of a
	 * list of packets are the first packet's.
	 */
	if (!t->sent && last && skb->ip_summed == CHECKSUM_PARTIAL &&
	    !(si->gso_type & SKB_GSO_FRAGLIST))
		return;

	if (si->gso_type & SKB_GSO_TCPV4) {
		struct iphdr *iph = (void *)new_th - sizeof(*iph);

		new_nh = iph;
		iph->tot_len = htons(sizeof(*iph) + l4len);
		iph->id = htons(ntohs(iph->id) + t->segs);
		ip_send_check(iph);
		new_th->check = ~csum_tcpudp_magic(iph->saddr, iph->daddr, l4len,
						   IPPROTO_TCP, 0);
	} else {
		struct ipv6hdr *ip6h = (void *)new_th - sizeof(*ip6h);

		new_nh = ip6h;
		ip6h->payload_len = htons(l4len);
		new_th->check = ~csum_ipv6_magic(&ip6h->saddr, &ip6h->daddr,
						 l4len, IPPROTO_TCP, 0);
	}
	if (t->pppoe) {
		struct pppoe_hdr *ph = new_nh - PPPOE_SES_HLEN;

		ph->length = htons((void *)new_th - new_nh + l4len +
				   PPPOE_SES_HLEN - sizeof(*ph));
	}

	if (!last)
		tcp_flag_word(new_th) &= ~(TCP_FLAG_FIN | TCP_FLAG_PSH);
	new_th->seq = htonl(ntohl(th->seq) + t->sent);
}

/* Send an aggregate. Returns the descriptors used, 0 without memory. */
static unsigned int ppe_tx_tso(struct ppe_txq *q, struct sk_buff *skb, u16 head)
{
	unsigned int gso_size = skb_shinfo(skb)->gso_size;
	u16 mask = q->ring.size - 1;
	struct ppe_tx_tso t = {
		.hlen = skb_tcp_all_headers(skb),
	};
	struct ppe_tx_piece p;
	struct ppe_tx_walk w;
	u16 first = head;
	bool last;

	ppe_tx_l4_ok(skb, skb_transport_offset(skb), IPPROTO_TCP, &t.pppoe);
	t.extra = ppe_tx_extra(skb, t.hlen);
	ppe_tx_walk_init(&w, skb, t.hlen + t.extra);

	do {
		unsigned int payload = t.extra;
		unsigned int i, n;
		dma_addr_t dma;
		u64 tso;

		n = 1 + ppe_tx_frame_pieces(w, t.extra, gso_size, &last);
		for (i = 1; i < n; i++) {
			ppe_tx_walk_next(&w, &p);
			if (!ppe_tx_map(q, first + i, &p, EDMA_DESC_MORE)) {
				ppe_tx_unmap(q, head, (u16)(first - head) + i);
				return 0;
			}
			payload += p.len;
		}

		ppe_tx_tso_headers(q, skb, first, &t, payload, last);

		tso = payload > gso_size ? EDMA_DESC_TSO : 0;
		dma = q->ring.hdr_dma + (first & mask) / 2 * PPE_TX_HDR_SIZE;
		ppe_tx_desc(q, first, dma, t.hlen + t.extra,
			    EDMA_DESC_PREHEADER | EDMA_DESC_MORE | tso |
			    FIELD_PREP(EDMA_DESC_OFFSET, EDMA_PREHEADER));
		for (i = 1; tso && i < n; i++)
			q->ring.desc[(first + i) & mask] |= cpu_to_le64(tso);
		ppe_tx_end(q, first, n, last ? skb : NULL);

		t.sent += payload;
		t.segs += DIV_ROUND_UP(payload, gso_size);
		t.extra = 0;
		first += n;
	} while (!last);

	return (u16)(first - head);
}

static void ppe_tx_kick(struct ppe_txq *q)
{
	/* The descriptors come before the index that hands them over. */
	dma_wmb();
	ppe_wr(q->ppe, EDMA_TXDESC(q->id) + EDMA_TXDESC_PROD,
	       q->head & (q->ring.size - 1));
	q->kick = false;
}

static bool ppe_tx_lock(struct ppe_txq *q)
{
	/*
	 * netpoll can come in an interrupt that hit another queue's transmit
	 * on this CPU. It tries again later.
	 */
	if (unlikely(irqs_disabled()))
		return spin_trylock(&q->lock);

	spin_lock(&q->lock);

	return true;
}

netdev_tx_t ppe_tx_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct ppe_port *port = netdev_priv(dev);
	u16 queue = skb_get_queue_mapping(skb);
	struct netdev_queue *txq = netdev_get_tx_queue(dev, queue);
	struct ppe_txq *q = port->txq[queue % port->num_txq];
	unsigned int n, bytes = skb->len;
	bool tso = ppe_tx_is_tso(skb);
	bool stop;

	if (unlikely(is_multicast_ether_addr(skb->data)) &&
	    ppe_mroute_tx(q->ppe, skb)) {
		dev_consume_skb_any(skb);
		return NETDEV_TX_OK;
	}

	if (!tso) {
		/*
		 * Here and not in ndo_features_check(), which does not see the
		 * frames that the stack cuts an aggregate into.
		 */
		if (skb_is_nonlinear(skb) &&
		    !ppe_tx_pieces_ok(skb, 0, EDMA_TX_MAX_PIECES) &&
		    skb_linearize(skb))
			goto drop;
		if (skb_put_padto(skb, q->ppe->soc->edma.min_len)) {
			skb = NULL;
			goto drop;
		}
		if (skb_cow_head(skb, EDMA_PREHEADER))
			goto drop;
	}

	if (!ppe_tx_lock(q))
		return NETDEV_TX_BUSY;

	if (unlikely(ppe_tx_room(q) < PPE_TX_DESCS)) {
		/* Another queue of the port took the room. */
		netif_txq_try_stop(txq, ppe_tx_room(q), PPE_TX_DESCS);
		spin_unlock(&q->lock);
		return NETDEV_TX_BUSY;
	}

	/* Before the preheader is in front of what a timestamp returns */
	skb_tx_timestamp(skb);
	PPE_TX_CB(skb)->bytes = bytes;
	n = tso ? ppe_tx_tso(q, skb, q->head) : ppe_tx_single(q, skb, q->head);
	if (unlikely(!n)) {
		spin_unlock(&q->lock);
		goto drop;
	}

	WRITE_ONCE(q->head, q->head + n);

	/* A queue that stops hands over what it has: nothing after it would. */
	stop = ppe_tx_room(q) < PPE_TX_DESCS;
	if (__netdev_tx_sent_queue(txq, bytes, netdev_xmit_more() && !stop))
		ppe_tx_kick(q);
	else
		q->kick = true;
	if (unlikely(stop))
		netif_txq_try_stop(txq, ppe_tx_room(q), PPE_TX_DESCS);
	spin_unlock(&q->lock);

	return NETDEV_TX_OK;

drop:
	dev_kfree_skb_any(skb);
	DEV_STATS_INC(dev, tx_dropped);
	if (READ_ONCE(q->kick) && ppe_tx_lock(q)) {
		if (q->kick)
			ppe_tx_kick(q);
		spin_unlock(&q->lock);
	}

	return NETDEV_TX_OK;
}

/*
 * Take back the oldest frame. Returns the skb if the frame was its last. One that
 * another device has received goes to @frames.
 */
static struct sk_buff *ppe_tx_release(struct ppe_txq *q,
				      struct xdp_frame_bulk *frames)
{
	u16 mask = q->ring.size - 1;
	struct ppe_tx_buf *b = &q->ring.buf[q->clean & mask];
	struct sk_buff *skb = b->xdp ? NULL : b->skb;
	struct xdp_frame *xdpf = b->xdp ? b->xdpf : NULL;
	unsigned int n = b->n;

	if (xdpf)
		q->sent = q->ring.buf[(q->clean + 1) & mask].sent;
	b->skb = NULL;
	b->xdp = false;
	ppe_tx_unmap(q, q->clean, n);
	q->clean += n;
	if (xdpf)
		xdp_return_frame_bulk(xdpf, frames);

	return skb;
}

struct ppe_tx_done {
	unsigned int packets[PPE_QUEUES];
	unsigned int bytes[PPE_QUEUES];
	struct xdp_frame_bulk frames;
};

static void ppe_tx_complete(struct ppe_txq *q, struct ppe_tx_done *done,
			    int budget)
{
	struct ppe_port *port = netdev_priv(q->dev);
	struct sk_buff *skb = ppe_tx_release(q, &done->frames);
	struct ppe_tx_stats *stats;
	unsigned int queue;

	if (!skb)
		return;

	queue = skb_get_queue_mapping(skb);
	done->packets[queue]++;
	done->bytes[queue] += PPE_TX_CB(skb)->bytes;

	if (skb_is_gso(skb)) {
		stats = &port->tx_stats[queue];
		stats->tso_packets++;
		stats->tso_bytes += PPE_TX_CB(skb)->bytes;
	}
	napi_consume_skb(skb, budget);
}

/*
 * The frame a completion names should be the oldest. If completions were lost,
 * the frames before it are done too.
 */
static void ppe_tx_resync(struct ppe_txq *q, u32 first,
			  struct ppe_tx_done *done, int budget)
{
	u16 mask = q->ring.size - 1;
	u16 flying = READ_ONCE(q->head) - q->clean;

	if (first > mask || ((first - q->clean) & mask) >= flying ||
	    !q->ring.buf[first].n)
		return;

	while ((q->clean & mask) != first) {
		q->resync++;
		ppe_tx_complete(q, done, budget);
	}
}

/* How many descriptors ahead that is, four frames of other devices */
#define PPE_TX_AHEAD	8

/*
 * A frame of another device was last touched when it was queued. What gives it back reads
 * its head and the state of its page.
 */
static void ppe_tx_prefetch(const struct ppe_txq *q)
{
	u16 at = q->clean + PPE_TX_AHEAD, mask = q->ring.size - 1;
	const struct ppe_tx_buf *b = &q->ring.buf[at & mask];

	prefetch(b + PPE_TX_AHEAD);
	if (b->xdp) {
		prefetch(b->xdpf);
		prefetchw(virt_to_page(b->xdpf));
	}
}

int ppe_tx_poll(struct napi_struct *napi, int budget)
{
	struct ppe_txq *q = container_of(napi, struct ppe_txq, napi);
	const struct ppe_edma_soc *soc = &q->ppe->soc->edma;
	u32 reg = soc->txcmpl + q->id * 0x1000;
	struct ppe_port *port = netdev_priv(q->dev);
	u16 mask = q->ring.size - 1;
	struct ppe_tx_done done = {};
	u16 prod, cons = q->cons;
	unsigned int i, n;

	prod = ppe_rd(q->ppe, reg + EDMA_TXCMPL_PROD) & mask;
	n = (prod - cons) & mask;
	ppe_ring_sync(q->ppe->dev, q->ring.cmpl_dma, q->ring.size, cons, n);
	q->sent = 0;

	for (i = 0; i < n; i++) {
		u64 cmpl = le64_to_cpu(READ_ONCE(q->ring.cmpl[cons]));

		/* netpoll can be in an interrupt, where a page pool takes nothing. */
		if (unlikely(!budget && q->ring.buf[q->clean & mask].xdp))
			break;

		cons = (cons + 1) & mask;
		if (unlikely(cmpl & EDMA_CMPL_ERROR))
			q->errors++;

		if (!q->run) {
			q->run = true;
			if (unlikely(lower_32_bits(cmpl) != (q->clean & mask)))
				ppe_tx_resync(q, lower_32_bits(cmpl), &done,
					      budget);
		}
		if (cmpl & EDMA_CMPL_MORE)
			continue;
		q->run = false;
		if (likely(q->clean != READ_ONCE(q->head))) {
			ppe_tx_prefetch(q);
			ppe_tx_complete(q, &done, budget);
		}
	}

	if (i) {
		q->cons = cons;
		ppe_wr(q->ppe, reg + EDMA_TXCMPL_CONS, cons);
		/*
		 * Both rings have the same size. A sender that got the room
		 * before the engine did could have the completions overrun.
		 */
		smp_store_release(&q->tail, q->clean);
	}
	xdp_flush_frame_bulk(&done.frames);
	if (q->sent)
		WRITE_ONCE(q->wait, ktime_get_ns() - q->sent);

	for (i = q->first; i < PPE_QUEUES; i += q->step) {
		struct ppe_tx_stats *stats = &port->tx_stats[i];

		if (!done.packets[i])
			continue;
		stats->packets += done.packets[i];
		stats->bytes += done.bytes[i];
		netdev_tx_completed_queue(netdev_get_tx_queue(q->dev, i),
					  done.packets[i], done.bytes[i]);
	}

	/*
	 * The new tail is visible before a queue is looked at. Pairs with the
	 * barrier in netif_txq_try_stop(), which stops the queue first and then
	 * looks at the tail. Any of the queues can wait for this room.
	 */
	smp_mb();
	if (!READ_ONCE(q->halt) &&
	    ppe_tx_room(q) >= PPE_TX_DESCS + q->ring.size / 8)
		for (i = q->first; i < PPE_QUEUES; i += q->step)
			if (netif_tx_queue_stopped(netdev_get_tx_queue(q->dev, i)))
				netif_tx_wake_queue(netdev_get_tx_queue(q->dev, i));

	/*
	 * The poll has no limit of its own: a ring's worth is all there can be.
	 * What came meanwhile raises the interrupt again.
	 */
	if (budget && napi_complete_done(napi, 0))
		ppe_wr(q->ppe, soc->txint + q->id * 0x1000 + EDMA_INT_MASK,
		       EDMA_INT_TX);

	return 0;
}

/* Free what is in flight. The engine is stopped and so is the poll. */
void ppe_tx_drop_all(struct ppe_txq *q)
{
	struct xdp_frame_bulk frames = {};

	guard(rcu)();

	while (q->clean != q->head)
		dev_kfree_skb_any(ppe_tx_release(q, &frames));
	xdp_flush_frame_bulk(&frames);
	q->tail = q->clean;
}

/* Frames that other devices have received */

/*
 * The first bytes go with the preheader into a buffer of the ring, and the rest is
 * sent from where it is. Nobody has written to that part of a frame from a page pool
 * since the other device did, so there is nothing to write back from the caches. Any
 * other may have been put together or decrypted by the CPU.
 */
static bool ppe_xdp_put(struct ppe_txq *q, u32 *preheader,
			struct xdp_frame *xdpf, u64 now)
{
	unsigned int first = min(xdpf->len - EDMA_TX_MIN_PIECE, PPE_XDP_FIRST);
	u16 at = q->head & (q->ring.size - 1);
	struct ppe_tx_buf *b = &q->ring.buf[at];
	unsigned int hdr = at / 2 * PPE_TX_HDR_SIZE;
	struct device *dev = q->ppe->dev;
	void *rest = xdpf->data + first;
	dma_addr_t dma;

	dma = dma_map_page_attrs(dev, virt_to_page(rest), offset_in_page(rest),
				 xdpf->len - first, DMA_TO_DEVICE,
				 xdpf->mem_type == MEM_TYPE_PAGE_POOL ?
				 DMA_ATTR_SKIP_CPU_SYNC : 0);
	if (unlikely(dma_mapping_error(dev, dma)))
		return false;

	preheader[0] = at;
	memcpy(q->ring.hdr + hdr, preheader, EDMA_PREHEADER);
	memcpy(q->ring.hdr + hdr + EDMA_PREHEADER, xdpf->data, first);

	ppe_tx_desc(q, at, q->ring.hdr_dma + hdr, first,
		    EDMA_DESC_PREHEADER | EDMA_DESC_MORE |
		    FIELD_PREP(EDMA_DESC_OFFSET, EDMA_PREHEADER));
	ppe_tx_desc(q, at + 1, dma, xdpf->len - first, 0);
	b->xdpf = xdpf;
	b->xdp = true;
	b->n = 2;
	b = &q->ring.buf[(at + 1) & (q->ring.size - 1)];
	b->sent = now;
	b->dma = dma;
	b->len = xdpf->len - first;
	WRITE_ONCE(q->head, q->head + 2);

	return true;
}

/* Tell the sender of a frame that it waited too long, if it understands that. */
static bool ppe_xdp_mark(struct xdp_frame *xdpf)
{
	struct ethhdr *eth = xdpf->data;
	struct ipv6hdr *ip6 = (struct ipv6hdr *)(eth + 1);

	/* The field and its checksum have to be in the piece that is copied. */
	if (xdpf->len < ETH_HLEN + sizeof(struct iphdr) + sizeof(struct udphdr))
		return false;
	if (eth->h_proto == htons(ETH_P_IP))
		return IP_ECN_set_ce((struct iphdr *)ip6);
	if (eth->h_proto != htons(ETH_P_IPV6) ||
	    INET_ECN_is_not_ect(ipv6_get_dsfield(ip6)))
		return false;
	*(__be32 *)ip6 |= htonl(INET_ECN_CE << 20);

	return true;
}

static struct ppe_txq *ppe_xdp_ring(const struct ppe *ppe, int way)
{
	const struct ppe_port *port;

	if (way != PPE_WAY_ANY) {
		port = netdev_priv(ppe->ports[way - PPE_WAY_ANY]);
		/* A port that is being closed waits until its rings are empty. */
		if (netif_running(port->dev))
			return port->txq[0];
	}

	return ppe->edma->txq[PPE_LANE_RING];
}

/**
 * ppe_xdp_send() - give the switch frames that an interface has received
 * @ppe: the packet engine
 * @number: port number of the interface
 * @vid: VLAN to put them in, or 0
 * @way: how they leave, from ppe_way()
 * @frames: the frames, each in one buffer
 * @n: their number
 *
 * Wi-Fi can be faster than the port they go to. They wait in the ring then, which is
 * kept short by the control law of CoDel. All of them are gone for the caller.
 *
 * Return: how many the switch has got.
 */
int ppe_xdp_send(struct ppe *ppe, u8 number, u16 vid, int way,
		 struct xdp_frame **frames, int n)
{
	struct ppe_txq *q = ppe_xdp_ring(ppe, way);
	/* The port's own frames find room, and its queues are woken. */
	u16 keep = q->first < PPE_QUEUES ? PPE_TX_DESCS + q->ring.size / 8 : 0;
	u32 w[EDMA_PREHEADER_WORDS] = {
		[1] = FIELD_PREP(EDMA_PH_SRC, EDMA_PH_IS_PORT | number),
	};
	u8 to = READ_ONCE(ppe->lanes[number].to);
	u64 now = ktime_get_ns(), wait;
	int i, sent = 0;

	if (to) {
		w[1] = FIELD_PREP(EDMA_PH_DST, EDMA_PH_IS_PORT | to);
		w[4] = FIELD_PREP(EDMA_TXPH_SERVICE, PPE_SERVICE_PORT_TX);
	}
	if (vid) {
		w[2] = EDMA_PH_CTAG;
		w[3] = vid;
		w[4] |= EDMA_TXPH_OFFLOAD | EDMA_TXPH_CTAG_ADD;
	}

	spin_lock(&q->lock);
	wait = q->head == READ_ONCE(q->tail) ? 0 : READ_ONCE(q->wait);
	for (i = 0; i < n && ppe_tx_room(q) >= keep + 2; i++) {
		enum ppe_verdict verdict;

		if (ppe_codel(&q->law, now, wait, PPE_XDP_TARGET,
			      PPE_XDP_INTERVAL))
			verdict = PPE_VERDICT_MARK;
		else if (ppe->lanes[number].again || ppe->lanes[number].group)
			verdict = PPE_VERDICT_PASS;	/* not for the uplink */
		else
			verdict = ppe_shape_air(ppe, frames[i]->data,
						frames[i]->len);
		if (verdict == PPE_VERDICT_DROP ||
		    (verdict == PPE_VERDICT_MARK && !ppe_xdp_mark(frames[i]))) {
			xdp_return_frame(frames[i]);
			q->dropped++;
			continue;
		}
		q->marked += verdict == PPE_VERDICT_MARK;
		if (!ppe_xdp_put(q, w, frames[i], now))
			break;
		sent++;
	}
	if (sent)
		ppe_tx_kick(q);
	spin_unlock(&q->lock);

	for (; i < n; i++)
		xdp_return_frame(frames[i]);

	return sent;
}
