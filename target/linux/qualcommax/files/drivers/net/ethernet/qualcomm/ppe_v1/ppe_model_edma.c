// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The DMA engine in memory, for tests on a PC. It works on the rings and
 * buffers the driver hands over by their DMA addresses, so that KASAN and the
 * DMA API's checks see what the hardware would do to them.
 *
 * It answers at once, and moderates its interrupts only if a test wants it to.
 */

#include <linux/bitfield.h>
#include <linux/dma-direct.h>
#include <linux/etherdevice.h>
#include <linux/if_pppox.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/mm.h>
#include <linux/ppp_defs.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/unaligned.h>
#include <net/checksum.h>
#include <net/ip6_checksum.h>

#include "ppe_edma.h"
#include "ppe_model.h"
#include "ppe_queue.h"

#define PPE_MODEL_EDMA_SIZE	0xb0000
/* The clock that the moderation counts, as the board of the tests has it */
#define PPE_MODEL_EDMA_MHZ	300

/* A completion returns the address of the buffer, not the frame's number. */
#define PPE_MODEL_TXCMPL_ADDR	BIT(0)
/* A received buffer is returned with its address, else with 0. */
#define PPE_MODEL_RXDESC_ADDR	BIT(4)
/* Of the errors: EDMA_MISC_INT_STATUS_RX_ERR_BUF_SIZE in Qualcomm's nss-dp */
#define PPE_MODEL_MISC_NO_LEN	BIT(3)

u32 *ppe_model_reg(struct ppe_model *m, u32 reg)
{
	return &m->edma.reg[(reg - PPE_EDMA) / sizeof(u32)];
}

/* The driver did what the hardware does not cope with. */
void ppe_model_bad(struct ppe_model *m, const char *why)
{
	if (!m->edma.bad++)
		m->edma.why = why;
}

static void *ppe_model_mem(struct ppe_model *m, u32 dma)
{
	return phys_to_virt(dma_to_phys(m->ppe->dev, dma));
}

static bool ppe_model_mapped(struct ppe_model *m, u64 w, unsigned int len)
{
	dma_addr_t dma = lower_32_bits(w);

	if (len && pfn_valid(PHYS_PFN(dma_to_phys(m->ppe->dev, dma))) &&
	    pfn_valid(PHYS_PFN(dma_to_phys(m->ppe->dev, dma + len - 1))))
		return true;
	ppe_model_bad(m, "buffer that is no memory");

	return false;
}

/* Addresses the hardware has, by the groups they come in */
static bool ppe_model_edma_known(struct ppe_model *m, u32 reg)
{
	const struct ppe_edma_soc *soc = &m->ppe->soc->edma;
	static const u16 single[] = {
		0x04, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x48, 0x50, 0x58, 0x5c,
		0x60,
	};
	const struct {
		u32 base;
		u8 rings;
		u8 regs;
	} group[] = {
		{ EDMA_TXDESC(0), soc->txdesc_rings, 5 },
		{ EDMA_RXFILL(0), soc->rxfill_rings, 8 },
		{ EDMA_RXFILL_INT_MASK(0) - 4, soc->rxfill_rings, 4 },
		{ EDMA_RXDESC(0), soc->rxdesc_rings, 7 },
		{ EDMA_RXDESC_INT(0), soc->rxdesc_rings, 4 },
		{ soc->txcmpl, soc->txcmpl_rings, 6 },
		{ soc->txint, soc->txcmpl_rings, 4 },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(single); i++)
		if (reg == PPE_EDMA + single[i])
			return true;
	if (reg >= EDMA_QUEUE_RING(0) &&
	    reg < EDMA_QUEUE_RING(EDMA_QUEUE_RING_REGS * 8))
		return true;
	if ((reg >= EDMA_TX_CNT(0) && reg < EDMA_TX_CNT(soc->txdesc_rings)) ||
	    (reg >= EDMA_RX_CNT(0) && reg < EDMA_RX_CNT(soc->rxdesc_rings)))
		return reg % 0x10 < 0xc;
	for (i = 0; i < ARRAY_SIZE(group); i++)
		if (reg >= group[i].base &&
		    reg < group[i].base + group[i].rings * 0x1000 &&
		    (reg - group[i].base) % 0x1000 / 4 < group[i].regs)
			return true;

	return false;
}

static u32 ppe_model_txcmpl(struct ppe_model *m, unsigned int ring)
{
	return m->ppe->soc->edma.txcmpl + ring * 0x1000;
}

static u32 ppe_model_txint(struct ppe_model *m, unsigned int ring)
{
	return m->ppe->soc->edma.txint + ring * 0x1000;
}

/**
 * struct ppe_model_mode - a register that is not 0 after a reset
 * @rst: what it holds
 * @ro: bits that show a state
 * @keep: bits that are to stay set while the ring or the engine runs
 */
struct ppe_model_mode {
	u32 rst;
	u32 ro;
	u32 keep;
};

/* As read from an IPQ8074, on rings that nobody had used since the reset */
static struct ppe_model_mode ppe_model_edma_mode(struct ppe_model *m, u32 reg)
{
	const struct ppe_edma_soc *soc = &m->ppe->soc->edma;
	struct ppe_model_mode mode = {};

	if (reg == EDMA_AXIW_CTRL) {
		mode.rst = 0x9f;
		mode.keep = mode.rst;
	} else if (reg >= EDMA_RXDESC(0) &&
		   reg < EDMA_RXDESC(soc->rxdesc_rings) &&
		   (reg - EDMA_RXDESC(0)) % 0x1000 == EDMA_RXDESC_CTRL) {
		mode.ro = BIT(5);
		mode.rst = PPE_MODEL_RXDESC_ADDR | mode.ro;
		if (*ppe_model_reg(m, reg) & EDMA_RXDESC_EN)
			mode.keep = PPE_MODEL_RXDESC_ADDR;
	} else if (reg >= soc->txcmpl &&
		   reg < ppe_model_txcmpl(m, soc->txcmpl_rings) &&
		   (reg - soc->txcmpl) % 0x1000 == EDMA_TXCMPL_CTRL) {
		mode.ro = BIT(1);
		mode.rst = PPE_MODEL_TXCMPL_ADDR | mode.ro;
	}

	return mode;
}

static void ppe_model_edma_irq(struct ppe_model *m, enum ppe_model_irq kind,
			       unsigned int ring)
{
	if (m->edma.irq && !m->edma.mute)
		m->edma.irq(m->edma.irq_data, kind, ring);
}

static void ppe_model_tx_irq(struct ppe_model *m, unsigned int ring)
{
	u32 cmpl = ppe_model_txcmpl(m, ring);

	if (*ppe_model_reg(m, ppe_model_txint(m, ring) + EDMA_INT_MASK) &&
	    *ppe_model_reg(m, cmpl + EDMA_TXCMPL_PROD) !=
	    *ppe_model_reg(m, cmpl + EDMA_TXCMPL_CONS))
		ppe_model_edma_irq(m, PPE_MODEL_IRQ_TX, ring);
}

/* How many frames wait in a receive ring */
static unsigned int ppe_model_rx_waits(struct ppe_model *m, unsigned int ring)
{
	u32 rx = EDMA_RXDESC(ring);

	return (*ppe_model_reg(m, rx + EDMA_RXDESC_PROD) -
		*ppe_model_reg(m, rx + EDMA_RXDESC_CONS)) &
	       (FIELD_GET(EDMA_INDEX, *ppe_model_reg(m, rx + EDMA_RXDESC_SIZE)) - 1);
}

/* A ring interrupts for as long as it holds too many or one that is too old. */
static bool ppe_model_rx_due(struct ppe_model *m, unsigned int ring)
{
	const struct ppe_model_timer *t = &m->edma.timer[ring];

	if (!m->edma.moderate ||
	    !(*ppe_model_reg(m, EDMA_RXDESC_INT(ring) + EDMA_INT_CTRL) &
	      EDMA_INT_MODERATE))
		return true;

	return ppe_model_rx_waits(m, ring) >
	       *ppe_model_reg(m, EDMA_RXDESC(ring) + EDMA_RXDESC_UGT) ||
	       !ktime_before(ktime_get(), t->end);
}

static void ppe_model_rx_irq(struct ppe_model *m, unsigned int ring)
{
	if (*ppe_model_reg(m, EDMA_RXDESC_INT(ring) + EDMA_INT_MASK) &&
	    ppe_model_rx_waits(m, ring) && ppe_model_rx_due(m, ring))
		ppe_model_edma_irq(m, PPE_MODEL_IRQ_RX, ring);
}

static enum hrtimer_restart ppe_model_rx_timeout(struct hrtimer *timer)
{
	struct ppe_model_timer *t = container_of(timer, struct ppe_model_timer,
						 timer);

	guard(spinlock_irqsave)(&t->m->lock);

	ppe_model_rx_irq(t->m, t->ring);

	return HRTIMER_NORESTART;
}

/* The wait of the first frame in a ring begins now, or there is none. */
static void ppe_model_rx_wait(struct ppe_model *m, unsigned int ring)
{
	struct ppe_model_timer *t = &m->edma.timer[ring];
	u64 cycles;

	if (!m->edma.moderate)
		return;
	if (!ppe_model_rx_waits(m, ring)) {
		t->first = 0;
		return;
	}

	t->first = ktime_get();
	cycles = *ppe_model_reg(m, EDMA_RXDESC_INT(ring) + EDMA_INT_TIMER) *
		 (u64)EDMA_INT_TIMER_CYCLES;
	t->end = ktime_add_ns(t->first, div_u64(cycles * 1000,
						PPE_MODEL_EDMA_MHZ));
	hrtimer_start(&t->timer, t->end, HRTIMER_MODE_ABS);
}

/* Do the queues of a ring hold their frames back? */
static bool ppe_model_rx_off(struct ppe_model *m, unsigned int ring)
{
	struct ppe_model_timer *t = &m->edma.timer[ring];
	u32 size, room, fc;

	if (!m->edma.moderate)
		return false;
	fc = *ppe_model_reg(m, EDMA_RXDESC(ring) + EDMA_RXDESC_FC);
	size = FIELD_GET(EDMA_INDEX, *ppe_model_reg(m, EDMA_RXDESC(ring) +
						       EDMA_RXDESC_SIZE));
	room = size - 1 - ppe_model_rx_waits(m, ring);
	if (!t->off && room < FIELD_GET(EDMA_FC_OFF, fc)) {
		t->off = true;
		m->edma.offs++;
	} else if (t->off && room >= FIELD_GET(EDMA_FC_ON, fc)) {
		t->off = false;
	}

	return t->off;
}

/* The time of a ring has another value. */
static void ppe_model_rx_retime(struct ppe_model *m, unsigned int ring)
{
	struct ppe_model_timer *t = &m->edma.timer[ring];
	ktime_t first = t->first;

	if (!m->edma.moderate || !first || m->edma.timed == PPE_MODEL_TIMED_NEXT)
		return;
	ppe_model_rx_wait(m, ring);
	if (!t->first || m->edma.timed == PPE_MODEL_TIMED_AGAIN)
		return;
	t->end = ktime_sub(t->end, ktime_sub(t->first, first));
	t->first = first;
	hrtimer_start(&t->timer, t->end, HRTIMER_MODE_ABS);
}

/* Where a frame's headers are, 0 for one it does not have */
struct ppe_model_hdr {
	unsigned int pppoe;
	unsigned int l3;
	unsigned int l4;
	unsigned int end;		/* of the IP packet */
	u8 proto;
	bool v6;
};

/*
 * The engine finds IP behind an S-tag, a C-tag and a PPPoE header, in this order
 * and each at most once.
 */
static void ppe_model_parse(const u8 *d, unsigned int len,
			    struct ppe_model_hdr *h)
{
	unsigned int off = ETH_HLEN;
	__be16 type = ((const struct ethhdr *)d)->h_proto;

	memset(h, 0, sizeof(*h));
	if (type == htons(ETH_P_8021AD) && off + VLAN_HLEN <= len) {
		type = *(const __be16 *)(d + off + 2);
		off += VLAN_HLEN;
	}
	if (type == htons(ETH_P_8021Q) && off + VLAN_HLEN <= len) {
		type = *(const __be16 *)(d + off + 2);
		off += VLAN_HLEN;
	}
	if (type == htons(ETH_P_PPP_SES) && off + PPPOE_SES_HLEN <= len) {
		const struct pppoe_hdr *ph = (const void *)(d + off);

		h->pppoe = off;
		type = *(const __be16 *)(ph + 1) == htons(PPP_IP) ?
				htons(ETH_P_IP) :
		       *(const __be16 *)(ph + 1) == htons(PPP_IPV6) ?
				htons(ETH_P_IPV6) : 0;
		off += PPPOE_SES_HLEN;
	}

	if (type == htons(ETH_P_IP) && off + sizeof(struct iphdr) <= len) {
		const struct iphdr *iph = (const void *)(d + off);

		h->l3 = off;
		h->l4 = off + iph->ihl * 4;
		h->end = off + ntohs(iph->tot_len);
		h->proto = ip_is_fragment(iph) ? 0 : iph->protocol;
	} else if (type == htons(ETH_P_IPV6) &&
		   off + sizeof(struct ipv6hdr) <= len) {
		const struct ipv6hdr *ip6h = (const void *)(d + off);

		h->l3 = off;
		h->l4 = off + sizeof(*ip6h);
		h->end = h->l4 + ntohs(ip6h->payload_len);
		h->proto = ip6h->nexthdr;
		h->v6 = true;
		if (h->proto == IPPROTO_DSTOPTS && h->l4 + 8 <= len) {
			h->proto = d[h->l4];
			h->l4 += 8 * (d[h->l4 + 1] + 1);
		}
	}
	if (h->end > len)
		h->end = 0;
}

static __sum16 ppe_model_l4_sum(const u8 *d, const struct ppe_model_hdr *h)
{
	unsigned int len = h->end - h->l4;
	__wsum sum = csum_partial(d + h->l4, len, 0);

	if (h->v6) {
		const struct ipv6hdr *ip6h = (const void *)(d + h->l3);

		return csum_ipv6_magic(&ip6h->saddr, &ip6h->daddr, len,
				       h->proto, sum);
	} else {
		const struct iphdr *iph = (const void *)(d + h->l3);

		return csum_tcpudp_magic(iph->saddr, iph->daddr, len, h->proto,
					 sum);
	}
}

static void ppe_model_tx_csum(struct ppe_model *m, u8 *d, unsigned int len,
			      u32 want)
{
	struct ppe_model_hdr h;

	ppe_model_parse(d, len, &h);
	if (!(want & EDMA_TXPH_L4_CSUM))
		return;

	if (h.end && h.proto == IPPROTO_TCP) {
		struct tcphdr *th = (void *)(d + h.l4);

		th->check = 0;
		th->check = ppe_model_l4_sum(d, &h);
	} else if (h.end && h.proto == IPPROTO_UDP) {
		struct udphdr *uh = (void *)(d + h.l4);

		uh->check = 0;
		uh->check = ppe_model_l4_sum(d, &h) ?: CSUM_MANGLED_0;
	} else {
		ppe_model_bad(m, "checksum of a frame without TCP or UDP");
	}
}

/*
 * Priority of a frame that the host sends. Its service code can let it pass by the one
 * of a flow, but not by that of its DSCP: Qualcomm's fal_servcode.h has no bit for that.
 */
static unsigned int ppe_model_tx_prio(struct ppe_model *m, const struct sk_buff *skb)
{
	struct ppe_model_fwd f = { .from = PPE_PORT_CPU };
	const struct vlan_ethhdr *eth = (const void *)skb->data;
	struct ppe_model_hdr h;

	ppe_model_parse(skb->data, skb->len, &h);
	if (eth->h_vlan_proto == htons(ETH_P_8021Q)) {
		f.now.c = true;
		f.now.c_tci = ntohs(eth->h_vlan_TCI);
	}

	return ppe_model_prio(m, &f, h.l3 ? skb->data + h.l3 : NULL);
}

/*
 * Put a frame on the wire: checksums, tags and padding. The S-tag comes before
 * the C-tag, wherever they are from. A tag that the frame has already is lost.
 */
static void ppe_model_tx_out(struct ppe_model *m, unsigned int ring, u8 *d,
			     unsigned int len, const u32 *ph, unsigned int pieces)
{
	bool stag = ph[4] & EDMA_TXPH_STAG_ADD, ctag = ph[4] & EDMA_TXPH_CTAG_ADD;
	unsigned int at = 2 * ETH_ALEN, number;
	struct sk_buff *skb;
	__be16 *tag;
	int port;

	if (ph[4] & EDMA_TXPH_OFFLOAD)
		ppe_model_tx_csum(m, d, len, ph[6]);
	else if (stag || ctag || ph[6] & EDMA_TXPH_L4_CSUM)
		ppe_model_bad(m, "offload is asked for but not on");
	if (stag != !!(ph[2] & EDMA_PH_STAG) || ctag != !!(ph[2] & EDMA_PH_CTAG))
		ppe_model_bad(m, "tag is not both there and added");
	if (*(__be16 *)(d + at) == htons(ETH_P_8021AD)) {
		if (stag)
			ppe_model_bad(m, "second S-tag");
		stag = false;
		at += VLAN_HLEN;
	}
	if (*(__be16 *)(d + at) == htons(ETH_P_8021Q)) {
		if (ctag)
			ppe_model_bad(m, "second C-tag");
		ctag = false;
	}
	/*
	 * A number that is no port's is in no list of members, so the source
	 * filter drops the frame unless its service code goes past the filter.
	 */
	number = FIELD_GET(EDMA_PH_DST, ph[1]) & EDMA_PH_PORT;
	port = ppe_model_sends(m, number);
	if ((number >= PPE_PORTS &&
	     !(*ppe_model_entry(m, PPE_TBL_L2_SERVICE,
				FIELD_GET(EDMA_TXPH_SERVICE, ph[4])) &
	       PPE_MODEL_NO_SOURCE_FILTER)) || port < 0) {
		m->unsent++;
		return;
	}
	if (m->edma.discard)
		return;

	skb = alloc_skb(max(len + 2 * VLAN_HLEN, ETH_ZLEN), GFP_ATOMIC);
	if (!skb)
		return;
	skb_put_data(skb, d, 2 * ETH_ALEN);
	if (stag) {
		tag = skb_put(skb, VLAN_HLEN);
		tag[0] = htons(ETH_P_8021AD);
		tag[1] = htons(FIELD_GET(EDMA_PH_STAG_TCI, ph[3]));
	}
	skb_put_data(skb, d + 2 * ETH_ALEN, at - 2 * ETH_ALEN);
	if (ctag) {
		tag = skb_put(skb, VLAN_HLEN);
		tag[0] = htons(ETH_P_8021Q);
		tag[1] = htons(FIELD_GET(EDMA_PH_CTAG_TCI, ph[3]));
	}
	skb_put_data(skb, d + at, len - at);
	if (skb->len < ETH_ZLEN)
		skb_put_zero(skb, ETH_ZLEN - skb->len);

	*PPE_MODEL_CB(skb) = (struct ppe_model_cb) {
		.port = port,
		.ring = ring,
		.pieces = pieces,
		.tso = !!FIELD_GET(EDMA_TXPH_MSS, ph[6]),
		.number = number < PPE_PORTS ? 0 : number,
	};
	if (number >= PPE_PORTS) {
		PPE_MODEL_CB(skb)->prio = ppe_model_tx_prio(m, skb);
		ppe_model_queue_put(m, skb, number, PPE_MODEL_CB(skb)->prio, 0);
		m->given = true;
	} else if (ppe_model_port_pays(m, port)) {
		ppe_model_leave(m, skb);
	} else {
		kfree_skb(skb);
	}
}

static void ppe_model_tx_segment(struct ppe_model *m, unsigned int ring, u8 *d,
				 unsigned int len, const u32 *ph,
				 unsigned int pieces)
{
	unsigned int mss = FIELD_GET(EDMA_TXPH_MSS, ph[6]);
	unsigned int hlen, off, part, n = 0;
	struct ppe_model_hdr h;
	struct tcphdr *th;
	u8 *seg;

	ppe_model_parse(d, len, &h);
	if (h.proto != IPPROTO_TCP || mss < EDMA_TX_MIN_MSS) {
		ppe_model_bad(m, "segmentation without TCP or of a small size");
		return;
	}
	hlen = h.l4 + ((struct tcphdr *)(d + h.l4))->doff * 4;
	if (len <= hlen + mss) {
		ppe_model_bad(m, "segmentation of one segment");
		return;
	}

	seg = kmalloc(hlen + mss, GFP_ATOMIC);
	if (!seg)
		return;
	for (off = hlen; off < len; off += part, n++) {
		part = min(mss, len - off);
		memcpy(seg, d, hlen);
		memcpy(seg + hlen, d + off, part);
		th = (void *)(seg + h.l4);
		th->seq = htonl(ntohl(th->seq) + off - hlen);
		if (off + part < len) {
			th->fin = 0;
			th->psh = 0;
		}
		if (h.v6) {
			((struct ipv6hdr *)(seg + h.l3))->payload_len =
				htons(hlen - h.l4 + part);
		} else {
			struct iphdr *iph = (void *)(seg + h.l3);

			iph->tot_len = htons(hlen - h.l3 + part);
			iph->id = htons(ntohs(iph->id) + n);
			ip_send_check(iph);
		}
		/* Seen on an IPQ8074. What it does not cut keeps its length. */
		if (h.pppoe)
			((struct pppoe_hdr *)(seg + h.pppoe))->length =
				htons(hlen - h.pppoe - sizeof(struct pppoe_hdr) +
				      part);
		ppe_model_tx_out(m, ring, seg, hlen + part, ph, pieces);
	}
	kfree(seg);
}

/*
 * A frame that the host gives the switch as one that arrived at the port number of an
 * interface. It gets a C-tag if it is to have one.
 */
static void ppe_model_tx_enter(struct ppe_model *m, const u8 *d, unsigned int len,
			       const u32 *ph)
{
	unsigned int number = FIELD_GET(EDMA_PH_SRC, ph[1]) & EDMA_PH_PORT;
	bool tag = ph[4] & EDMA_TXPH_CTAG_ADD;
	struct sk_buff *skb;

	if ((ph[1] & EDMA_PH_TYPE) != EDMA_PH_IS_PORT || number < PPE_PORTS ||
	    number >= PPE_VPORTS) {
		ppe_model_bad(m, "frame from a port there is not");
		return;
	}
	if (tag != !!(ph[2] & EDMA_PH_CTAG) || ph[2] & ~EDMA_PH_CTAG ||
	    ph[4] != (tag ? EDMA_TXPH_OFFLOAD | EDMA_TXPH_CTAG_ADD : 0) || ph[6])
		ppe_model_bad(m, "preheader of a frame that is to go in");

	skb = alloc_skb(len + VLAN_HLEN, GFP_ATOMIC);
	if (!skb)
		return;
	skb_put_data(skb, d, 2 * ETH_ALEN);
	if (tag)
		put_unaligned_be32(ETH_P_8021Q << 16 |
				   FIELD_GET(EDMA_PH_CTAG_TCI, ph[3]),
				   skb_put(skb, VLAN_HLEN));
	skb_put_data(skb, d + 2 * ETH_ALEN, len - 2 * ETH_ALEN);
	*PPE_MODEL_CB(skb) = (struct ppe_model_cb) { .from = number };
	__skb_queue_tail(&m->again, skb);
}

/* Read the frame at @first, @n descriptors at most. Returns those it has. */
static unsigned int ppe_model_tx_frame(struct ppe_model *m, unsigned int ring,
				       u16 first, u16 n, u16 mask, u32 *name)
{
	const __le64 *desc = ppe_model_mem(m, *ppe_model_reg(m,
					   EDMA_TXDESC(ring) + EDMA_TXDESC_BA));
	unsigned int i, len = 0, room = 70000;
	u32 ph[EDMA_PREHEADER_WORDS] = {};
	bool tso = false, more = true, in;
	u8 *d;

	d = kvmalloc(room, GFP_ATOMIC);
	if (!d)
		return 0;

	for (i = 0; i < n && more; i++) {
		u64 w = le64_to_cpu(desc[(first + i) & mask]);
		unsigned int part = FIELD_GET(EDMA_DESC_LEN, w);
		const u8 *from = ppe_model_mem(m, lower_32_bits(w));

		more = w & EDMA_DESC_MORE;
		if (!i) {
			if (!(w & EDMA_DESC_PREHEADER) ||
			    FIELD_GET(EDMA_DESC_OFFSET, w) != EDMA_PREHEADER)
				ppe_model_bad(m, "no preheader");
			memcpy(ph, from, sizeof(ph));
			from += EDMA_PREHEADER;
			tso = w & EDMA_DESC_TSO;
		} else if (w & (EDMA_DESC_PREHEADER | EDMA_DESC_OFFSET) ||
			   tso != !!(w & EDMA_DESC_TSO)) {
			ppe_model_bad(m, "descriptor of another kind");
		}
		if (!part || (more && part < EDMA_TX_MIN_PIECE))
			ppe_model_bad(m, "short piece");
		if (!ppe_model_mapped(m, w, part + (i ? 0 : EDMA_PREHEADER))) {
			m->edma.no_tx = true;
			break;
		}
		if (len + part > room) {
			ppe_model_bad(m, "long frame");
			break;
		}
		memcpy(d + len, from, part);
		len += part;
	}
	if (m->edma.no_tx) {
		kvfree(d);
		return 0;
	}
	if (more)
		ppe_model_bad(m, "frame without an end");
	if (i > EDMA_TX_MAX_PIECES)
		ppe_model_bad(m, "too many pieces");
	if (len < m->ppe->soc->edma.min_len)
		ppe_model_bad(m, "short frame");
	in = !(ph[1] & EDMA_PH_DST);
	if (!in && ((FIELD_GET(EDMA_PH_DST, ph[1]) & EDMA_PH_TYPE) != EDMA_PH_IS_PORT ||
		    FIELD_GET(EDMA_TXPH_SERVICE, ph[4]) != PPE_SERVICE_PORT_TX))
		ppe_model_bad(m, "no destination");
	*name = ph[0];
	ppe_model_reg(m, EDMA_TX_CNT(ring))[0]++;

	if (in)
		ppe_model_tx_enter(m, d, len, ph);
	else if (tso)
		ppe_model_tx_segment(m, ring, d, len, ph, i);
	else if (FIELD_GET(EDMA_TXPH_MSS, ph[6]))
		ppe_model_bad(m, "segment size without segmentation");
	else
		ppe_model_tx_out(m, ring, d, len, ph, i);
	kvfree(d);

	return i;
}

static void ppe_model_tx_completion(struct ppe_model *m, unsigned int cmpl,
				    u64 w)
{
	u32 reg = ppe_model_txcmpl(m, cmpl);
	__le64 *to = ppe_model_mem(m, *ppe_model_reg(m, reg + EDMA_TXCMPL_BA));
	u32 *prod = ppe_model_reg(m, reg + EDMA_TXCMPL_PROD);

	to[*prod] = cpu_to_le64(w);
	*prod = (*prod + 1) & (*ppe_model_reg(m, reg + EDMA_TXCMPL_SIZE) - 1);
	if (*prod == *ppe_model_reg(m, reg + EDMA_TXCMPL_CONS))
		ppe_model_bad(m, "completion ring is full");
}

static void ppe_model_tx_complete(struct ppe_model *m, unsigned int ring,
				  unsigned int n, u32 name)
{
	const struct ppe_edma_soc *soc = &m->ppe->soc->edma;
	u32 desc = EDMA_TXDESC(ring);
	const __le64 *from = ppe_model_mem(m, *ppe_model_reg(m, desc +
							     EDMA_TXDESC_BA));
	u32 cons = *ppe_model_reg(m, desc + EDMA_TXDESC_CONS);
	u32 mask = *ppe_model_reg(m, desc + EDMA_TXDESC_SIZE) - 1;
	unsigned int i, cmpl = ring;
	bool addr;

	if (soc->txcmpl_rings != soc->txdesc_rings)
		cmpl = *ppe_model_reg(m, EDMA_TXDESC2CMPL_MAP(ring)) >>
		       EDMA_RING_MAP_SHIFT(ring) & 7;
	addr = *ppe_model_reg(m, ppe_model_txcmpl(m, cmpl) + EDMA_TXCMPL_CTRL) &
	       PPE_MODEL_TXCMPL_ADDR;
	if (m->edma.lose) {
		m->edma.lose--;
		return;
	}

	for (i = 0; i < n; i++) {
		/* Only the first one has the frame's name. */
		u32 w = i ? 0xffff : name;

		if (addr)
			w = le64_to_cpu(from[(cons - n + i) & mask]);
		ppe_model_tx_completion(m, cmpl, w | (i + 1 < n ? EDMA_CMPL_MORE :
								  0));
	}
	ppe_model_tx_irq(m, cmpl);
}

/* The engine writes the completion @w that belongs to no frame it was given. */
void ppe_model_edma_complete(struct ppe_model *m, unsigned int ring, u64 w)
{
	guard(spinlock_irqsave)(&m->lock);

	ppe_model_tx_completion(m, ring, w);
	ppe_model_tx_irq(m, ring);
}

static void ppe_model_tx_run(struct ppe_model *m, unsigned int ring)
{
	u32 *prod = ppe_model_reg(m, EDMA_TXDESC(ring) + EDMA_TXDESC_PROD);
	u32 *cons = ppe_model_reg(m, EDMA_TXDESC(ring) + EDMA_TXDESC_CONS);
	u16 mask = *ppe_model_reg(m, EDMA_TXDESC(ring) + EDMA_TXDESC_SIZE) - 1;
	unsigned int n;
	u32 name;

	if (m->edma.hold || m->edma.no_tx || *prod == *cons ||
	    !(*ppe_model_reg(m, EDMA_PORT_CTRL) & EDMA_PORT_EN) ||
	    !(*ppe_model_reg(m, EDMA_TXDESC(ring) + EDMA_TXDESC_CTRL) &
	      EDMA_TXDESC_EN))
		return;

	while (*cons != *prod && !m->edma.hold) {
		n = ppe_model_tx_frame(m, ring, *cons, (*prod - *cons) & mask,
				       mask, &name);
		if (!n)
			return;
		*cons = (*cons + n) & mask;
		ppe_model_tx_complete(m, ring, n, name);
		if (m->edma.step && !--m->edma.step)
			m->edma.hold = true;
	}
}

/* Go on after @hold or @mute. */
void ppe_model_edma_run(struct ppe_model *m)
{
	const struct ppe_edma_soc *soc = &m->ppe->soc->edma;
	unsigned int i;

	scoped_guard(spinlock_irqsave, &m->lock) {
		m->edma.hold = false;
		m->edma.mute = false;
		for (i = 0; i < soc->txdesc_rings; i++)
			ppe_model_tx_run(m, i);
		for (i = 0; i < soc->txcmpl_rings; i++)
			ppe_model_tx_irq(m, i);
		for (i = 0; i < soc->rxdesc_rings; i++)
			ppe_model_rx_irq(m, i);
	}
	if (READ_ONCE(m->given))
		ppe_model_queues_run(m);
}

static void ppe_model_misc(struct ppe_model *m, u32 cause)
{
	*ppe_model_reg(m, EDMA_MISC_INT_STAT) |= cause;
	if (*ppe_model_reg(m, EDMA_MISC_INT_MASK) & cause)
		ppe_model_edma_irq(m, PPE_MODEL_IRQ_MISC, 0);
}

void ppe_model_edma_error(struct ppe_model *m, u32 cause)
{
	guard(spinlock_irqsave)(&m->lock);

	ppe_model_misc(m, cause);
}

static unsigned int ppe_model_rx_type(const struct ppe_model_hdr *h)
{
	unsigned int type = h->proto == IPPROTO_TCP ? 1 :
			    h->proto == IPPROTO_UDP ? 2 : 0;

	if (!h->l3)
		return EDMA_RX_TYPE_NOT_IP;

	return h->v6 ? EDMA_RX_TYPE_IPV6 | type : type;
}

static void ppe_model_rx_describe(const u8 *d, unsigned int len,
				  const struct ppe_model_rx *info, u32 *ph,
				  u64 *status)
{
	struct ppe_model_hdr h;

	ppe_model_parse(d, len, &h);
	ph[1] = FIELD_PREP(EDMA_PH_SRC, (info->vport ? 0x3000 : EDMA_PH_IS_PORT) |
					info->port) |
		FIELD_PREP(EDMA_PH_DST, (info->group ? 0x3000 : EDMA_PH_IS_PORT) |
					info->number);
	ph[2] |= FIELD_PREP(EDMA_RXPH_HASH, info->hash) |
		 FIELD_PREP(EDMA_RXPH_HASH_TYPE, info->hash_type);
	ph[4] = FIELD_PREP(EDMA_RXPH_CPU_CODE, info->cpu_code) |
		FIELD_PREP(EDMA_RXPH_L3_OFFSET, info->l3 ?: h.l3) |
		FIELD_PREP(EDMA_RXPH_L4_OFFSET, info->l4 ?: h.l4);
	if (h.end > h.l4)
		ph[6] = FIELD_PREP(EDMA_RXPH_CSUM,
				   ntohs(csum_fold(csum_partial(d + h.l4,
								h.end - h.l4,
								0))));

	*status = FIELD_PREP(EDMA_RX_TYPE, ppe_model_rx_type(&h));
	if (h.l3 && !h.v6 && !info->bad_l3 &&
	    !ip_fast_csum(d + h.l3, (h.l4 - h.l3) / 4))
		*status |= EDMA_RX_L3_OK;
	if (h.end && BIT(ppe_model_rx_type(&h)) & EDMA_RX_TYPES_L4 &&
	    !info->bad_l4 && !ppe_model_l4_sum(d, &h))
		*status |= EDMA_RX_L4_OK;
}

/* The receive ring that gets the frames of a queue */
unsigned int ppe_model_ring_of(struct ppe_model *m, unsigned int queue)
{
	return *ppe_model_reg(m, EDMA_QUEUE_RING(queue)) >>
	       EDMA_QUEUE_RING_SHIFT(queue) & 0xf;
}

static bool ppe_model_queue_served(struct ppe_model *m, unsigned int queue,
				   unsigned int ring)
{
	return !*ppe_model_entry(m, PPE_TBL_DEQ_DIS, queue) &&
	       ppe_model_ring_of(m, queue) == ring;
}

/*
 * A queue that a frame for the host can be in hands over to this ring. Most
 * queues have a ring and are the host's after a reset, but nothing is sent to
 * them.
 */
bool ppe_model_served(struct ppe_model *m, unsigned int ring)
{
	unsigned int src, i, prio, hash, queue;
	u32 map, last = ~0;

	for (src = 0; src < 4; src++)
		for (i = 0; i <= 256; i++) {
			unsigned int layout;

			/* By the number of the port, or by the reason's code */
			map = *ppe_model_entry(m, PPE_TBL_UCAST_MAP,
					       i ? PPE_UCAST_BY_CODE(src, i - 1) :
						   PPE_UCAST_BY_PORT(src, 0));
			if (map == last)
				continue;
			last = map;
			layout = FIELD_GET(PPE_UCAST_PROFILE, map);
			for (prio = 0; prio < PPE_PRIOS; prio++)
				for (hash = 0; hash < 256; hash++) {
					queue = FIELD_GET(PPE_UCAST_QUEUE, map) +
						*ppe_model_entry(m, PPE_TBL_UCAST_PRI_MAP,
								 layout * PPE_PRIOS + prio) +
						*ppe_model_entry(m, PPE_TBL_UCAST_HASH_MAP,
								 layout * 256 + hash);
					if (queue < PPE_UCAST_QUEUES &&
					    ppe_model_queue_served(m, queue, ring))
						return true;
				}
		}

	for (prio = 0; prio < PPE_PRIOS; prio++) {
		queue = PPE_UCAST_QUEUES +
			*ppe_model_entry(m, PPE_TBL_MCAST_PRI_MAP, prio);
		if (queue < PPE_ALL_QUEUES &&
		    ppe_model_queue_served(m, queue, ring))
			return true;
	}

	return false;
}

/* The engine returns the buffer that came last once more. */
void ppe_model_edma_rx_again(struct ppe_model *m, unsigned int ring)
{
	u32 rx = EDMA_RXDESC(ring), mask, *prod;
	__le64 *desc;

	guard(spinlock_irqsave)(&m->lock);

	desc = ppe_model_mem(m, *ppe_model_reg(m, rx + EDMA_RXDESC_BA));
	mask = FIELD_GET(EDMA_INDEX, *ppe_model_reg(m, rx + EDMA_RXDESC_SIZE)) - 1;
	prod = ppe_model_reg(m, rx + EDMA_RXDESC_PROD);
	desc[*prod] = desc[(*prod - 1) & mask];
	*prod = (*prod + 1) & mask;
	ppe_model_rx_irq(m, ring);
}

/* What a frame for the host needs while it waits in a queue of the switch */
struct ppe_model_kept {
	struct ppe_model_rx info;
	unsigned int ring;
	unsigned int queue;
};

/* The caller holds the lock. */
static bool ppe_model_edma_keep(struct ppe_model *m, unsigned int ring, const u8 *data,
				unsigned int len, const struct ppe_model_rx *info)
{
	struct sk_buff *skb = alloc_skb(len, GFP_ATOMIC);
	struct ppe_model_kept *k;

	BUILD_BUG_ON(sizeof(*k) > sizeof(skb->cb));
	if (!skb)
		return false;

	skb_put_data(skb, data, len);
	k = (void *)skb->cb;
	k->info = *info;
	k->ring = ring;
	k->queue = ppe_qset_first(&m->ppe->host.set, m->edma.keep - 1) + PPE_HOST_RXDESC(0) - ring;
	*ppe_model_entry(m, PPE_TBL_AC_UNI_CNT, k->queue) += DIV_ROUND_UP(len, PPE_BUF_SIZE);
	__skb_queue_tail(&m->edma.kept, skb);

	return true;
}

/* What was kept in the switch goes on to the rings, as all that follows. */
void ppe_model_edma_let(struct ppe_model *m)
{
	struct ppe_model_kept *k;
	struct sk_buff *skb;

	for (;;) {
		scoped_guard(spinlock_irqsave, &m->lock) {
			m->edma.keep = 0;
			skb = __skb_dequeue(&m->edma.kept);
			if (!skb)
				return;
			k = (void *)skb->cb;
			*ppe_model_entry(m, PPE_TBL_AC_UNI_CNT, k->queue) -=
				DIV_ROUND_UP(skb->len, PPE_BUF_SIZE);
			/* Its frames, the first of the three words */
			++*ppe_model_entry(m, PPE_TBL_QUEUE_TX_CNT, k->queue);
		}
		ppe_model_edma_rx(m, k->ring, skb->data, skb->len, &k->info);
		kfree_skb(skb);
	}
}

/**
 * ppe_model_edma_rx() - a frame arrives for the host
 * @m: the model
 * @ring: receive ring
 * @data: the frame
 * @len: its length without the checksum
 * @info: what the switch says about it
 *
 * Return: false if it was dropped for want of a buffer or of room in the ring.
 */
bool ppe_model_edma_rx(struct ppe_model *m, unsigned int ring, const u8 *data,
		       unsigned int len, const struct ppe_model_rx *info)
{
	u32 rx = EDMA_RXDESC(ring), fill, ctrl;
	unsigned int from, strip = 0, left, n = 0;
	u32 *fcons, *fprod, *prod, *cons;
	u32 ph[EDMA_PREHEADER_WORDS] = {};
	u16 fmask, mask;
	__le64 *buf;
	__le64 *desc;
	u64 status;
	__be16 type;

	guard(spinlock_irqsave)(&m->lock);

	if (m->edma.keep)
		return ppe_model_edma_keep(m, ring, data, len, info);
	ctrl = *ppe_model_reg(m, rx + EDMA_RXDESC_CTRL);
	if (m->edma.no_rx || !(ctrl & EDMA_RXDESC_EN) ||
	    !(*ppe_model_reg(m, EDMA_PORT_CTRL) & EDMA_PORT_EN) ||
	    !ppe_model_served(m, ring) || ppe_model_rx_off(m, ring))
		return false;

	fill = EDMA_RXFILL(*ppe_model_reg(m, EDMA_RXDESC2FILL_MAP(ring)) >>
			   EDMA_RING_MAP_SHIFT(ring) & 7);
	fcons = ppe_model_reg(m, fill + EDMA_RXFILL_CONS);
	fprod = ppe_model_reg(m, fill + EDMA_RXFILL_PROD);
	fmask = *ppe_model_reg(m, fill + EDMA_RXFILL_SIZE) - 1;
	buf = ppe_model_mem(m, *ppe_model_reg(m, fill + EDMA_RXFILL_BA));
	cons = ppe_model_reg(m, rx + EDMA_RXDESC_CONS);
	prod = ppe_model_reg(m, rx + EDMA_RXDESC_PROD);
	mask = FIELD_GET(EDMA_INDEX, *ppe_model_reg(m, rx + EDMA_RXDESC_SIZE)) - 1;
	desc = ppe_model_mem(m, *ppe_model_reg(m, rx + EDMA_RXDESC_BA));

	u8 *d __free(kfree) = kmemdup(data, len, GFP_ATOMIC);
	if (!d)
		return false;

	/* The S-tag is reported and stays, the C-tag is taken out. */
	from = 2 * ETH_ALEN;
	type = *(__be16 *)(d + from);
	if (type == htons(ETH_P_8021AD) && !ppe_model_sees_stag(m, info->port)) {
		type = 0;
	} else if (type == htons(ETH_P_8021AD) &&
		   !ppe_model_keeps_stag(m, PPE_PORT_CPU)) {
		memmove(d + from, d + from + VLAN_HLEN, len - from - VLAN_HLEN);
		len -= VLAN_HLEN;
		type = *(__be16 *)(d + from);
	} else if (type == htons(ETH_P_8021AD)) {
		ph[2] |= EDMA_PH_STAG;
		ph[3] |= FIELD_PREP(EDMA_PH_STAG_TCI,
				    ntohs(*(__be16 *)(d + from + 2)));
		from += VLAN_HLEN;
		type = *(__be16 *)(d + from);
	}
	if (type == htons(ETH_P_8021Q) && ctrl & EDMA_RXDESC_CTAG_STRIP) {
		ph[2] |= EDMA_PH_CTAG;
		ph[3] |= FIELD_PREP(EDMA_PH_CTAG_TCI,
				    ntohs(*(__be16 *)(d + from + 2)));
		memmove(d + from, d + from + VLAN_HLEN, len - from - VLAN_HLEN);
		strip = VLAN_HLEN;
	}
	len -= strip;
	ppe_model_rx_describe(d, len, info, ph, &status);

	for (; m->edma.skip; m->edma.skip--)
		*fcons = (*fcons + 1) & fmask;
	if (m->edma.swap) {
		swap(buf[*fcons], buf[(*fcons + 1) & fmask]);
		m->edma.swap = false;
	}

	for (left = len; left;) {
		unsigned int room, part;
		u64 w;
		u8 *to;

		if (m->edma.cut && n == m->edma.cut)
			break;
		if (*fcons == *fprod || ((*prod + 1) & mask) == *cons) {
			m->edma.no_buf++;
			return false;
		}
		w = le64_to_cpu(buf[*fcons]);
		*fcons = (*fcons + 1) & fmask;
		if (!FIELD_GET(EDMA_FILL_LEN, w)) {
			/* It takes and gives nothing after that. Seen on an IPQ8074 */
			m->edma.no_rx = true;
			m->edma.no_tx = true;
			if (!m->edma.may_break)
				ppe_model_bad(m, "buffer without a length");
			ppe_model_misc(m, PPE_MODEL_MISC_NO_LEN);
			return false;
		}
		if (!ppe_model_mapped(m, w, FIELD_GET(EDMA_FILL_LEN, w)))
			return false;
#ifdef CONFIG_DMA_API_DEBUG
		/*
		 * It complains if the buffer is not mapped for the engine to write
		 * to. A buffer that is sent can be mapped several times, for clones
		 * of a frame, which the check does not cope with.
		 */
		debug_dma_sync_single_for_device(m->ppe->dev, lower_32_bits(w),
						 FIELD_GET(EDMA_FILL_LEN, w),
						 DMA_FROM_DEVICE);
#endif
		room = FIELD_GET(EDMA_FILL_LEN, w) - EDMA_PREHEADER;
		part = min(left, room);
		to = ppe_model_mem(m, lower_32_bits(w));
		memcpy(to, ph, sizeof(ph));
		memcpy(to + EDMA_PREHEADER, d + len - left, part);
		left -= part;
		if (++n == m->edma.wrong) {
			w ^= BIT(0);	/* no buffer has this address */
			m->edma.wrong = 0;
		}
		if (!(ctrl & PPE_MODEL_RXDESC_ADDR))
			w = 0;
		desc[*prod] = cpu_to_le64(lower_32_bits(w) | status |
					  FIELD_PREP(EDMA_RX_LEN, part) |
					  (left ? EDMA_RX_MORE : 0));
		*prod = (*prod + 1) & mask;
	}
	m->edma.cut = 0;
	*ppe_model_reg(m, EDMA_RX_CNT(ring)) += 1;
	if (!m->edma.timer[ring].first)
		ppe_model_rx_wait(m, ring);
	ppe_model_rx_irq(m, ring);

	return true;
}

bool ppe_model_edma_write(struct ppe_model *m, u32 reg, u32 val)
{
	const struct ppe_edma_soc *soc = &m->ppe->soc->edma;
	struct ppe_model_mode mode;
	unsigned int ring;

	if (reg < PPE_EDMA || reg >= PPE_EDMA + PPE_MODEL_EDMA_SIZE)
		return false;
	if (!ppe_model_edma_known(m, reg)) {
		m->unknown++;
		return true;
	}
	if (READ_ONCE(m->edma.off))
		ppe_model_bad(m, "a register is written while the engine is in reset");
	if (reg == EDMA_MISC_INT_STAT)
		return true;
	/* A ring that is filled up to the engine's index looks empty to it. */
	for (ring = 0; ring < soc->rxfill_rings; ring++)
		if (reg == EDMA_RXFILL(ring) + EDMA_RXFILL_PROD &&
		    val == *ppe_model_reg(m, EDMA_RXFILL(ring) + EDMA_RXFILL_CONS))
			ppe_model_bad(m, "a full ring of buffers looks empty");
	*ppe_model_reg(m, reg) = val;
	mode = ppe_model_edma_mode(m, reg);
	if (mode.keep & ~val)
		ppe_model_bad(m, "a mode of the reset is switched off");
	*ppe_model_reg(m, reg) |= mode.rst & mode.ro;

	for (ring = 0; ring < soc->txdesc_rings; ring++)
		if (reg == EDMA_TXDESC(ring) + EDMA_TXDESC_PROD ||
		    reg == EDMA_TXDESC(ring) + EDMA_TXDESC_CTRL)
			ppe_model_tx_run(m, ring);
	for (ring = 0; ring < soc->txcmpl_rings; ring++)
		if (reg == ppe_model_txint(m, ring) + EDMA_INT_MASK)
			ppe_model_tx_irq(m, ring);
	for (ring = 0; ring < soc->rxdesc_rings; ring++) {
		if (reg == EDMA_RXDESC(ring) + EDMA_RXDESC_CONS)
			ppe_model_rx_wait(m, ring);
		else if (reg == EDMA_RXDESC_INT(ring) + EDMA_INT_TIMER)
			ppe_model_rx_retime(m, ring);
		else if (reg != EDMA_RXDESC_INT(ring) + EDMA_INT_MASK &&
			 reg != EDMA_RXDESC(ring) + EDMA_RXDESC_UGT)
			continue;
		ppe_model_rx_irq(m, ring);
	}

	return true;
}

bool ppe_model_edma_read(struct ppe_model *m, u32 reg, u32 *val)
{
	if (reg < PPE_EDMA || reg >= PPE_EDMA + PPE_MODEL_EDMA_SIZE)
		return false;
	if (!ppe_model_edma_known(m, reg))
		m->unknown++;
	*val = *ppe_model_reg(m, reg);

	return true;
}

static void ppe_model_edma_clear(struct ppe_model *m)
{
	u32 reg;

	for (reg = PPE_EDMA; reg < PPE_EDMA + PPE_MODEL_EDMA_SIZE;
	     reg += sizeof(u32))
		*ppe_model_reg(m, reg) = ppe_model_edma_mode(m, reg).rst;
}

void ppe_model_edma_reset(struct ppe_model *m)
{
	unsigned int i;

	guard(spinlock_irqsave)(&m->lock);

	m->edma.resets++;
	m->edma.no_rx = false;
	m->edma.no_tx = false;
	for (i = 0; i < ARRAY_SIZE(m->edma.timer); i++) {
		m->edma.timer[i].first = 0;
		m->edma.timer[i].off = false;
	}
	ppe_model_edma_clear(m);
}

int ppe_model_edma_create(struct ppe_model *m)
{
	unsigned int i;

	__skb_queue_head_init(&m->edma.out);
	__skb_queue_head_init(&m->edma.kept);
	for (i = 0; i < ARRAY_SIZE(m->edma.timer); i++) {
		struct ppe_model_timer *t = &m->edma.timer[i];

		t->m = m;
		t->ring = i;
		hrtimer_setup(&t->timer, ppe_model_rx_timeout, CLOCK_MONOTONIC,
			      HRTIMER_MODE_ABS);
	}
	m->edma.reg = kvzalloc(PPE_MODEL_EDMA_SIZE, GFP_KERNEL);
	if (!m->edma.reg)
		return -ENOMEM;
	ppe_model_edma_clear(m);

	return 0;
}

void ppe_model_edma_destroy(struct ppe_model *m)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(m->edma.timer); i++)
		hrtimer_cancel(&m->edma.timer[i].timer);
	__skb_queue_purge(&m->edma.out);
	__skb_queue_purge(&m->edma.kept);
	kvfree(m->edma.reg);
}
