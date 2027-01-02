// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Tests of transmit and receive on a board in memory. What leaves the switch is
 * compared with what the kernel's own segmentation, checksum and tag code makes
 * of the same frame, and what is received with what was put in.
 */

#include <kunit/test-bug.h>
#include <linux/etherdevice.h>
#include <linux/hash.h>
#include <linux/icmp.h>
#include <linux/if_pppox.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kthread.h>
#include <linux/mii.h>
#include <linux/ppp_defs.h>
#include <linux/rtnetlink.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <net/gso.h>
#include <net/ip6_checksum.h>
#include <net/netdev_lock.h>
#include <net/netdev_queues.h>
#include <net/ipv6.h>
#include <net/sock.h>
#include <net/tcp.h>

#include "ppe_tc.h"
#include "ppe_test_hw.h"
#include "ppe_test_net.h"

#define PPE_TEST_BUF		(SZ_64K + 256)
#define PPE_TEST_ROOM		(NET_SKB_PAD + EDMA_PREHEADER)

/**
 * struct ppe_test_frame - a frame to send or to receive
 * @v6: IPv6
 * @proto: over IP, 0 for a frame that is not IP
 * @opts: bytes of TCP options
 * @flags: of TCP, beside ACK
 * @fixed: the packets of an aggregate have the same IPv4 ID
 * @accecn: the ECN bits of TCP are a counter
 * @tag: type of a tag that is not in the data, in host order
 * @outer: type of a tag in the data
 * @inner: type of one after that
 * @pppoe: it is in a PPPoE session, where the network header is that of PPPoE
 * @ext: a source route or a routing header names another destination
 * @csum: the sender leaves the checksum to the device
 * @len: bytes after the headers
 * @gso: segment size of an aggregate
 * @flist: the aggregate is a list of packets, each with its headers
 * @head: how many of @len are in the linear part
 * @piece: bytes in each fragment
 * @mix: if not 0, bytes in every other fragment
 * @per: fragments per skb. The rest is on the frag_list.
 * @list: the skbs of the frag_list have @piece bytes each, in their linear part
 */
struct ppe_test_frame {
	bool v6;
	u8 proto;
	u8 opts;
	u8 flags;
	bool fixed;
	bool accecn;
	u16 tag;
	u16 outer;
	u16 inner;
	bool pppoe;
	bool ext;
	bool csum;
	unsigned int len;
	unsigned int gso;
	bool flist;
	unsigned int head;
	unsigned int piece;
	unsigned int mix;
	unsigned int per;
	bool list;
};

#define PPE_TEST_FMT							\
	"v6 %d proto %u opts %u tag %x outer %x inner %x pppoe %d ext %d csum %d len %u gso %u flist %d head %u piece %u mix %u per %u list %d"
#define PPE_TEST_ARGS(_f)						\
	(_f)->v6, (_f)->proto, (_f)->opts, (_f)->tag, (_f)->outer,	\
	(_f)->inner, (_f)->pppoe, (_f)->ext, (_f)->csum, (_f)->len,	\
	(_f)->gso, (_f)->flist, (_f)->head, (_f)->piece, (_f)->mix,	\
	(_f)->per, (_f)->list

/**
 * struct ppe_test_io - a port to send and receive with
 * @test: the test
 * @hw: the board
 * @dev: the port's device
 * @port: the same
 * @buf: the frame, all headers complete
 * @nh: where the header after the MAC header is
 * @l3: where its IP header is
 * @l4: where the header after that is
 * @hlen: length of all headers
 * @len: length of the frame
 * @room: headroom of the skbs made
 * @tight: they have no tailroom
 * @sent: skbs given to the driver or the stack
 */
struct ppe_test_io {
	struct kunit *test;
	struct ppe_test_hw *hw;
	struct net_device *dev;
	struct ppe_port *port;
	u8 *buf;
	unsigned int nh;
	unsigned int l3;
	unsigned int l4;
	unsigned int hlen;
	unsigned int len;
	unsigned int room;
	bool tight;
	unsigned int sent;
};

/* skbs of the test that were freed. Tests run one after the other. */
static atomic_t ppe_test_freed;

static void ppe_test_free(struct sk_buff *skb)
{
	atomic_inc(&ppe_test_freed);
}

static struct ppe_txq *ppe_test_txq(struct ppe_test_io *io, unsigned int queue)
{
	return io->port->txq[queue % io->port->num_txq];
}

/* The queue limits' own idea of how much may be in flight is out of the way. */
static void ppe_test_no_limit(struct ppe_test_io *io)
{
#ifdef CONFIG_BQL
	unsigned int i;

	for (i = 0; i < PPE_QUEUES; i++) {
		struct dql *dql = &netdev_get_tx_queue(io->dev, i)->dql;

		dql->min_limit = DQL_MAX_LIMIT;
		dql->limit = DQL_MAX_LIMIT;
		dql->adj_limit = dql->num_completed + DQL_MAX_LIMIT;
	}
#endif
}

/* Switch to another port, which is opened and gets a link. */
static void ppe_test_use(struct ppe_test_io *io, unsigned int port)
{
	io->hw->phy[MII_BMSR] = BMSR_LSTATUS;
	io->dev = ppe_test_open(io->hw, port);
	io->port = netdev_priv(io->dev);
	/* Ports 1 and 4 have a PHY, which takes its time, and a fixed link. */
	if (port == 1 || port == 4)
		KUNIT_ASSERT_TRUE(io->test,
				  ppe_test_wait(netif_carrier_ok(io->dev)) ||
				  ppe_test_wait(netif_carrier_ok(io->dev)));
	else
		ppe_test_link(io->hw, port, port < 5 ? SPEED_1000 : SPEED_2500,
			      DUPLEX_FULL, 0);
	ppe_test_no_limit(io);
}

static struct ppe_test_io *ppe_test_start_probed(struct kunit *test, unsigned int port)
{
	struct ppe_test_io *io = kunit_kzalloc(test, sizeof(*io), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, io);
	io->test = test;
	io->hw = test->priv;
	io->room = PPE_TEST_ROOM;
	io->buf = kunit_kmalloc(test, PPE_TEST_BUF, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, io->buf);
	atomic_set(&ppe_test_freed, 0);
	ppe_test_use(io, port);

	return io;
}

static struct ppe_test_io *ppe_test_start(struct kunit *test, unsigned int port)
{
	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(test->priv), 0);

	return ppe_test_start_probed(test, port);
}

static bool ppe_test_idle(struct ppe_test_io *io)
{
	unsigned int i;

	for (i = 0; i < io->port->num_txq; i++)
		if (READ_ONCE(io->port->txq[i]->head) !=
		    READ_ONCE(io->port->txq[i]->tail))
			return false;

	return atomic_read(&ppe_test_freed) == io->sent;
}

/* Everything that was sent is given back, once, and counted. */
static void ppe_test_settle(struct ppe_test_io *io)
{
	unsigned int i;

	KUNIT_EXPECT_TRUE_MSG(io->test, ppe_test_wait(ppe_test_idle(io)),
			      "%u of %u freed", atomic_read(&ppe_test_freed),
			      io->sent);
	ppe_test_hw_sync(io->hw);
	KUNIT_EXPECT_EQ_MSG(io->test, io->hw->m->edma.bad, 0, "%s",
			    io->hw->m->edma.why);
	for (i = 0; i < PPE_QUEUES; i++) {
		struct netdev_queue *txq = netdev_get_tx_queue(io->dev, i);

		KUNIT_EXPECT_TRUE(io->test,
				  ppe_test_wait(!netif_xmit_stopped(txq)));
#ifdef CONFIG_BQL
		KUNIT_EXPECT_EQ(io->test, txq->dql.num_queued,
				txq->dql.num_completed);
#endif
	}
}

static void ppe_test_finish(struct ppe_test_io *io)
{
	ppe_test_settle(io);
	ppe_test_close(io->dev);
}

/* Frames */

static u8 ppe_test_byte(unsigned int i)
{
	return i * 7 + (i >> 8) * 13;
}

static unsigned int ppe_test_ext_len(const struct ppe_test_frame *f)
{
	return !f->ext ? 0 : f->v6 ? sizeof(struct rt2_hdr) : 8;
}

/* What the receiver sums, whose address is the last one of the route. */
static __sum16 ppe_test_pseudo(const struct ppe_test_io *io,
			       const struct ppe_test_frame *f, unsigned int len,
			       __wsum sum)
{
	if (f->v6) {
		const struct ipv6hdr *ip6h = (void *)(io->buf + io->l3);
		const struct rt2_hdr *rt = (void *)(ip6h + 1);

		return csum_ipv6_magic(&ip6h->saddr,
				       f->ext ? &rt->addr : &ip6h->daddr, len,
				       f->proto, sum);
	} else {
		const struct iphdr *iph = (void *)(io->buf + io->l3);
		__be32 to = iph->daddr;

		if (f->ext)
			to = get_unaligned((__be32 *)((u8 *)(iph + 1) + 3));

		return csum_tcpudp_magic(iph->saddr, to, len, f->proto, sum);
	}
}

static __sum16 *ppe_test_check(const struct ppe_test_frame *f, void *l4)
{
	return f->proto == IPPROTO_TCP ? &((struct tcphdr *)l4)->check :
	       f->proto == IPPROTO_UDP ? &((struct udphdr *)l4)->check : NULL;
}

static __be16 *ppe_test_type(u8 *at, u16 type)
{
	__be16 *p = (void *)at;

	*p = htons(type);

	return p + 1;
}

/* PPPoE counts what comes after its own header. */
static void ppe_test_pppoe_len(const struct ppe_test_io *io, u8 *data,
			       unsigned int len)
{
	struct pppoe_hdr *ph = (void *)(data + io->nh);

	ph->length = htons(len - io->nh - sizeof(*ph));
}

/* Write the frame to @io->buf, with its checksums. */
static void ppe_test_fill(struct ppe_test_io *io, const struct ppe_test_frame *f)
{
	static const u8 mac[] = { 2, 0, 0, 0, 0, 9, 2, 0, 0, 0, 0, 8 };
	u16 type = !f->proto ? ETH_P_802_EX1 : f->v6 ? ETH_P_IPV6 : ETH_P_IP;
	u8 *p = io->buf + sizeof(mac);
	unsigned int l4len, i;
	__sum16 *check;

	memcpy(io->buf, mac, sizeof(mac));
	if (f->outer) {
		*ppe_test_type(p, f->outer) = htons(0x3045);
		p += VLAN_HLEN;
	}
	if (f->inner) {
		*ppe_test_type(p, f->inner) = htons(0x6123);
		p += VLAN_HLEN;
	}
	ppe_test_type(p, f->pppoe ? ETH_P_PPP_SES : type);
	io->nh = p + 2 - io->buf;
	io->l3 = io->nh + (f->pppoe ? PPPOE_SES_HLEN : 0);
	io->l4 = io->l3 + (!f->proto ? 0 : f->v6 ? sizeof(struct ipv6hdr) :
						   sizeof(struct iphdr)) +
		 ppe_test_ext_len(f);
	io->hlen = io->l4 + (f->proto == IPPROTO_TCP ?
			     sizeof(struct tcphdr) + f->opts :
			     f->proto == IPPROTO_UDP ? sizeof(struct udphdr) : 0);
	io->len = io->hlen + f->len;
	l4len = io->len - io->l4;
	KUNIT_ASSERT_LE(io->test, io->len, PPE_TEST_BUF);
	memset(io->buf + io->l3, 0, io->hlen - io->l3);
	for (i = 0; i < f->len; i++)
		io->buf[io->hlen + i] = ppe_test_byte(i);
	if (f->pppoe) {
		struct pppoe_hdr *ph = (void *)(io->buf + io->nh);

		ph->ver = 1;
		ph->type = 1;
		ph->sid = htons(0x1234);
		ppe_test_pppoe_len(io, io->buf, io->len);
		*(__be16 *)(ph + 1) = htons(!f->proto ? PPP_LCP :
					    f->v6 ? PPP_IPV6 : PPP_IP);
	}
	if (!f->proto)
		return;

	if (f->v6) {
		struct ipv6hdr *ip6h = (void *)(io->buf + io->l3);

		ip6h->version = 6;
		ip6h->payload_len = htons(ppe_test_ext_len(f) + l4len);
		ip6h->nexthdr = f->proto;
		ip6h->hop_limit = 64;
		ip6h->saddr.s6_addr32[0] = htonl(0x20010db8);
		ip6h->saddr.s6_addr32[3] = htonl(1);
		ip6h->daddr.s6_addr32[0] = htonl(0x20010db8);
		ip6h->daddr.s6_addr32[3] = htonl(2);
		if (f->ext) {
			struct rt2_hdr *rt = (void *)(ip6h + 1);

			ip6h->nexthdr = IPPROTO_ROUTING;
			rt->rt_hdr.nexthdr = f->proto;
			rt->rt_hdr.hdrlen = 2;
			rt->rt_hdr.type = IPV6_SRCRT_TYPE_2;
			rt->rt_hdr.segments_left = 1;
			rt->addr = ip6h->daddr;
			rt->addr.s6_addr32[3] = htonl(0x33445566);
		}
	} else {
		struct iphdr *iph = (void *)(io->buf + io->l3);

		iph->version = 4;
		iph->ihl = (sizeof(*iph) + ppe_test_ext_len(f)) / 4;
		iph->tot_len = htons(iph->ihl * 4 + l4len);
		iph->id = htons(0xfffe);
		iph->ttl = 64;
		iph->protocol = f->proto;
		iph->saddr = htonl(0xc0000201);
		iph->daddr = htonl(0xc6336402);
		if (f->ext) {
			static const u8 route[] = {
				IPOPT_LSRR, 7, IPOPT_MINOFF, 203, 0, 113, 77,
			};

			memcpy(iph + 1, route, sizeof(route));
		}
		ip_send_check(iph);
	}

	if (f->proto == IPPROTO_TCP) {
		struct tcphdr *th = (void *)(io->buf + io->l4);

		th->source = htons(40000);
		th->dest = htons(443);
		th->seq = htonl(0xfffffa00);
		th->ack_seq = htonl(77);
		th->window = htons(501);
		tcp_flag_byte(th) = f->flags | TCPHDR_ACK;
		th->ae = f->accecn;
		th->doff = (sizeof(*th) + f->opts) / 4;
		memset(th + 1, TCPOPT_NOP, f->opts);
	} else if (f->proto == IPPROTO_UDP) {
		struct udphdr *uh = (void *)(io->buf + io->l4);

		uh->source = htons(40000);
		uh->dest = htons(4500);
		uh->len = htons(l4len);
	}
	check = ppe_test_check(f, io->buf + io->l4);
	if (!check)
		return;
	*check = ppe_test_pseudo(io, f, l4len,
				 csum_partial(io->buf + io->l4, l4len, 0));
	if (f->proto == IPPROTO_UDP && !*check)
		*check = CSUM_MANGLED_0;
}

/* An skb for the payload from @at on, @n bytes in its linear part */
static struct sk_buff *ppe_test_part(struct ppe_test_io *io, unsigned int hlen,
				     unsigned int at, unsigned int n)
{
	struct sk_buff *skb = alloc_skb(io->room + hlen + n, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(io->test, skb);
	skb_reserve(skb, io->tight ? skb_tailroom(skb) - hlen - n : io->room);
	skb_put_data(skb, io->buf, hlen);
	skb_put_data(skb, io->buf + io->hlen + at, n);

	return skb;
}

/* The headers of packet @n of a list */
static void ppe_test_packet(struct ppe_test_io *io,
			    const struct ppe_test_frame *f, struct sk_buff *skb,
			    unsigned int n, unsigned int len)
{
	struct tcphdr *th = (void *)(skb->data + io->l4);
	unsigned int l4len = io->hlen - io->l4 + len;

	if (f->pppoe)
		ppe_test_pppoe_len(io, skb->data, io->hlen + len);
	th->seq = htonl(ntohl(th->seq) + n * f->gso);
	if (f->v6) {
		((struct ipv6hdr *)(skb->data + io->l3))->payload_len =
			htons(l4len);
	} else {
		struct iphdr *iph = (void *)(skb->data + io->l3);

		iph->tot_len = htons(io->l4 - io->l3 + l4len);
		iph->id = htons(ntohs(iph->id) + n);
		ip_send_check(iph);
	}
	th->check = 0;
	th->check = ppe_test_pseudo(io, f, l4len,
				    csum_partial(th, l4len, 0));
}

/* Append what @skb has no room for: fragments of one page, or more skbs. */
static void ppe_test_rest(struct ppe_test_io *io, const struct ppe_test_frame *f,
			  struct sk_buff *skb, unsigned int at)
{
	struct sk_buff **list = &skb_shinfo(skb)->frag_list, *to = skb;
	unsigned int piece = f->piece ?: f->gso, n, i;
	struct page *page = NULL;

	if (!f->list && !f->flist) {
		page = alloc_pages(GFP_KERNEL | __GFP_COMP,
				   get_order(PPE_TEST_BUF));
		KUNIT_ASSERT_NOT_NULL(io->test, page);
		memcpy(page_address(page), io->buf + io->hlen, f->len);
	}

	for (i = 0; at < f->len; at += n, i++) {
		n = min(f->mix && i % 2 ? f->mix : piece, f->len - at);
		if (page && skb_shinfo(to)->nr_frags < f->per) {
			skb_add_rx_frag(to, skb_shinfo(to)->nr_frags, page, at,
					n, n);
			get_page(page);
		} else {
			to = ppe_test_part(io, f->flist ? io->hlen : 0, at,
					   page ? 0 : n);
			if (f->flist) {
				ppe_test_packet(io, f, to, at / f->gso, n);
				skb_reset_mac_header(to);
				/* GRO leaves it here, behind PPPoE too. */
				skb_set_network_header(to, io->l3);
				skb_set_transport_header(to, io->l4);
				to->ip_summed = CHECKSUM_UNNECESSARY;
				__skb_pull(to, io->hlen);
			}
			*list = to;
			list = &to->next;
			if (page) {
				skb_add_rx_frag(to, 0, page, at, n, n);
				get_page(page);
			}
		}
		if (to != skb) {
			skb->len += n;
			skb->data_len += n;
			skb->truesize += n;
		}
	}
	if (page)
		put_page(page);
}

/* The frame in @io->buf as an skb, laid out as @f says or all linear */
static struct sk_buff *ppe_test_skb(struct ppe_test_io *io,
				    const struct ppe_test_frame *f, bool linear)
{
	unsigned int head = linear ? f->len : min(f->head, f->len);
	struct skb_shared_info *si;
	struct sk_buff *skb;

	if (f->flist)
		head = f->gso;
	skb = ppe_test_part(io, io->hlen, 0, head);
	if (f->flist)
		ppe_test_packet(io, f, skb, 0, head);
	if (head < f->len)
		ppe_test_rest(io, f, skb, head);

	skb_reset_mac_header(skb);
	skb_set_network_header(skb, io->nh);
	skb_set_transport_header(skb, io->l4);
	skb_reset_mac_len(skb);
	skb->protocol = eth_hdr(skb)->h_proto;
	if (f->tag)
		__vlan_hwaccel_put_tag(skb, htons(f->tag), 0xa456);

	if (f->flist && !f->csum) {
		skb->ip_summed = CHECKSUM_UNNECESSARY;
	} else if (f->csum) {
		__sum16 *check = ppe_test_check(f, skb->data + io->l4);

		/* The first packet of a list has its own sum. */
		*check = ~ppe_test_pseudo(io, f, f->flist ? io->hlen - io->l4 + head :
							    io->len - io->l4, 0);
		skb->ip_summed = CHECKSUM_PARTIAL;
		skb->csum_start = skb_transport_header(skb) - skb->head;
		skb->csum_offset = (u8 *)check - (skb->data + io->l4);
	}
	if (f->gso) {
		si = skb_shinfo(skb);
		si->gso_size = f->gso;
		si->gso_segs = DIV_ROUND_UP(f->len, f->gso);
		si->gso_type = f->proto == IPPROTO_UDP ? SKB_GSO_UDP_L4 :
			       f->v6 ? SKB_GSO_TCPV6 : SKB_GSO_TCPV4;
		if (f->flist)
			si->gso_type |= SKB_GSO_FRAGLIST;
		if (f->fixed)
			si->gso_type |= SKB_GSO_TCP_FIXEDID;
		if (f->accecn)
			si->gso_type |= SKB_GSO_TCP_ACCECN;
		else if (f->flags & TCPHDR_CWR)
			si->gso_type |= SKB_GSO_TCP_ECN;
		if (f->pppoe)
			si->gso_type |= SKB_GSO_PPPOE;
	}

	return skb;
}

/* What the kernel sends for @skb on a device that can do nothing itself */
static void ppe_test_soft(struct ppe_test_io *io, struct sk_buff *skb,
			  struct sk_buff_head *to)
{
	struct sk_buff *segs = skb, *next;

	__skb_queue_head_init(to);
	if (skb_is_gso(skb) && skb->len <= io->hlen + skb_shinfo(skb)->gso_size)
		skb_gso_reset(skb);
	if (skb_is_gso(skb)) {
		segs = __skb_gso_segment(skb, 0, true);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(io->test, segs);
		consume_skb(skb);
	}

	skb_list_walk_safe(segs, skb, next) {
		skb_mark_not_on_list(skb);
		if (skb->ip_summed == CHECKSUM_PARTIAL)
			KUNIT_ASSERT_EQ(io->test, skb_checksum_help(skb), 0);
		if (skb_vlan_tag_present(skb))
			skb = __vlan_hwaccel_push_inside(skb);
		KUNIT_ASSERT_NOT_NULL(io->test, skb);
		KUNIT_ASSERT_EQ(io->test, skb_put_padto(skb, ETH_ZLEN), 0);
		KUNIT_ASSERT_EQ(io->test, skb_linearize(skb), 0);
		__skb_queue_tail(to, skb);
	}
}

/* Transmit */

/*
 * Send as a qdisc does, so that a test can choose the queue. Returns what the
 * queue did not take.
 */
static struct sk_buff *ppe_test_push(struct ppe_test_io *io, struct sk_buff *skb,
				     unsigned int queue, bool more)
{
	struct netdev_queue *txq = netdev_get_tx_queue(io->dev, queue);
	struct sk_buff *next;

	local_bh_disable();
	__netif_tx_lock(txq, smp_processor_id());
	for (; skb && !netif_xmit_frozen_or_stopped(txq); skb = next) {
		next = skb->next;
		skb_mark_not_on_list(skb);
		if (!dev_xmit_complete(netdev_start_xmit(skb, io->dev, txq,
							 more || next))) {
			skb->next = next;
			break;
		}
	}
	__netif_tx_unlock(txq);
	local_bh_enable();

	return skb;
}

/* Hand @skb over to the driver or, in what it cannot do, first to the stack. */
static struct sk_buff *ppe_test_ready(struct ppe_test_io *io,
				      struct sk_buff *skb, unsigned int queue)
{
	bool again = false;

	skb->dev = io->dev;
	skb_set_queue_mapping(skb, queue);
	if (!skb->destructor)
		skb->destructor = ppe_test_free;
	io->sent++;
	local_bh_disable();
	skb = validate_xmit_skb_list(skb, io->dev, &again);
	local_bh_enable();

	return skb;
}

static void ppe_test_send(struct ppe_test_io *io, struct sk_buff *skb,
			  unsigned int queue)
{
	struct netdev_queue *txq = netdev_get_tx_queue(io->dev, queue);
	unsigned int was = skb->len, size = skb_shinfo(skb)->gso_size;

	skb = ppe_test_ready(io, skb, queue);
	KUNIT_ASSERT_NOT_NULL_MSG(io->test, skb,
				  "the stack drops %u bytes, segments of %u",
				  was, size);
	while ((skb = ppe_test_push(io, skb, queue, false)))
		KUNIT_ASSERT_TRUE(io->test,
				  ppe_test_wait(!netif_xmit_stopped(txq)));
}

/* The next frame on the wire */
static struct sk_buff *ppe_test_sent(struct ppe_test_io *io)
{
	guard(spinlock_irqsave)(&io->hw->m->lock);

	return __skb_dequeue(&io->hw->m->edma.out);
}

static unsigned int ppe_test_differs(const u8 *a, const u8 *b, unsigned int len)
{
	unsigned int i = 0;

	while (i < len && a[i] == b[i])
		i++;

	return i;
}

struct ppe_test_out {
	unsigned int frames;
	unsigned int tso;		/* frames the engine cut */
	unsigned int pieces;		/* descriptors of the last frame */
};

/* Next on the wire is what the kernel would have sent for the frame @f. */
static struct ppe_test_out ppe_test_next(struct ppe_test_io *io,
					 const struct ppe_test_frame *f,
					 unsigned int queue)
{
	unsigned int ring = io->port->id - 1;
	struct ppe_test_out out = {};
	struct kunit *test = io->test;
	struct sk_buff *want, *got;
	struct sk_buff_head all;

	if (queue % io->port->num_txq)
		ring = io->hw->ppe->soc->gmacs + io->port->id - 5;

	ppe_test_soft(io, ppe_test_skb(io, f, true), &all);
	while ((want = __skb_dequeue(&all))) {
		unsigned int i;

		got = ppe_test_sent(io);
		KUNIT_ASSERT_NOT_NULL_MSG(test, got, "frame %u of " PPE_TEST_FMT,
					  out.frames, PPE_TEST_ARGS(f));
		KUNIT_ASSERT_EQ_MSG(test, got->len, want->len,
				    "frame %u of " PPE_TEST_FMT, out.frames,
				    PPE_TEST_ARGS(f));
		i = ppe_test_differs(got->data, want->data, want->len);
		KUNIT_ASSERT_EQ_MSG(test, i, want->len,
				    "byte %u is %#x, not %#x, frame %u of "
				    PPE_TEST_FMT, i, got->data[i], want->data[i],
				    out.frames, PPE_TEST_ARGS(f));
		KUNIT_EXPECT_EQ(test, PPE_MODEL_CB(got)->port, io->port->id);
		KUNIT_EXPECT_EQ(test, PPE_MODEL_CB(got)->ring, ring);
		out.frames++;
		out.tso += PPE_MODEL_CB(got)->tso;
		out.pieces = PPE_MODEL_CB(got)->pieces;
		kfree_skb(got);
		kfree_skb(want);
	}

	return out;
}

/* And nothing else is there. */
static struct ppe_test_out ppe_test_wire(struct ppe_test_io *io,
					 const struct ppe_test_frame *f,
					 unsigned int queue)
{
	struct ppe_test_out out = ppe_test_next(io, f, queue);

	KUNIT_ASSERT_EQ_MSG(io->test, skb_queue_len(&io->hw->m->edma.out), 0,
			    "more frames than of " PPE_TEST_FMT,
			    PPE_TEST_ARGS(f));

	return out;
}

/* Send @f and look at the wire. A clone, as a tap has, stays as it was. */
static struct ppe_test_out ppe_test_frame(struct ppe_test_io *io,
					  const struct ppe_test_frame *f,
					  unsigned int queue, bool clone)
{
	struct sk_buff *skb, *tap = NULL;
	u8 *was = NULL;

	ppe_test_fill(io, f);
	skb = ppe_test_skb(io, f, false);
	if (clone) {
		tap = skb_clone(skb, GFP_KERNEL);
		was = kvmalloc(2 * skb->len, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(io->test, tap);
		KUNIT_ASSERT_NOT_NULL(io->test, was);
		skb_copy_bits(tap, 0, was, tap->len);
	}
	ppe_test_send(io, skb, queue);
	if (clone) {
		skb_copy_bits(tap, 0, was + tap->len, tap->len);
		KUNIT_EXPECT_MEMEQ(io->test, was, was + tap->len, tap->len);
		kvfree(was);
		consume_skb(tap);
	}

	return ppe_test_wire(io, f, queue);
}

/* Every kind of frame, length and layout, one at a time */
static void ppe_test_tx_frames(struct kunit *test)
{
	static const u8 protos[] = {
		IPPROTO_TCP, IPPROTO_UDP, IPPROTO_ICMP, 0,
	};
	static const u16 tags[] = { 0, ETH_P_8021Q, ETH_P_8021AD };
	static const unsigned int lens[] = {
		0, 1, 2, 5, 17, 18, 19, 25, 26, 27, 45, 46, 47, 100, 1472, 12000,
	};
	static const struct {
		unsigned int head;
		unsigned int piece;
		unsigned int per;
		bool list;
	} layouts[] = {
		{ UINT_MAX },
		{ 0, 4000, 17 },
		{ 1, 4000, 17 },
		{ 0, 16, 17 },
		{ 0, 15, 17 },
		{ 0, 1, 17 },
		{ 10, 700, 1 },
		{ 0, 1400, 17, true },
	};
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct ppe_test_out out;
	unsigned int i, n = 0;

	for (i = 0; i < 2 * 4 * 3 * 2 * 2 * 16 * 8 * 2; i++) {
		unsigned int k = i / 2 / 4 / 3 / 2 / 2 % (16 * 8);
		struct ppe_test_frame f = {
			.v6 = i & 1,
			.proto = protos[i / 2 % 4],
			.tag = tags[i / 8 % 3],
			.inner = i / 24 % 2 ? ETH_P_8021Q : 0,
			.csum = i / 48 % 2,
			.pppoe = i >= 2 * 4 * 3 * 2 * 2 * 16 * 8,
			.len = lens[k % 16],
			.head = layouts[k / 16].head,
			.piece = layouts[k / 16].piece,
			.per = layouts[k / 16].per,
			.list = layouts[k / 16].list,
		};

		if (f.v6 && f.proto == IPPROTO_ICMP)
			f.proto = IPPROTO_ICMPV6;
		if (f.csum && f.proto != IPPROTO_TCP && f.proto != IPPROTO_UDP)
			continue;
		if (!f.proto && f.v6)
			continue;
		out = ppe_test_frame(io, &f, n % PPE_QUEUES, n % 3 == 0);
		KUNIT_ASSERT_EQ(test, out.frames, 1);
		KUNIT_ASSERT_EQ(test, out.tso, 0);
		n++;
		if (n % 64 == 0)
			ppe_test_settle(io);
	}
	ppe_test_finish(io);
	for (i = 0; i < PPE_QUEUES; i++)
		KUNIT_EXPECT_EQ(test, io->port->tx_stats[i].packets,
				n / PPE_QUEUES + (i < n % PPE_QUEUES));
}

/* Aggregates of every segment size, length and layout */
static void ppe_test_tx_tso(struct kunit *test)
{
	static const unsigned int sizes[] = {
		1460, 1448, 1428, 536, 257, 256, 255, 100, 8948,
	};
	static const struct {
		unsigned int head;
		unsigned int piece;
		unsigned int per;
		unsigned int mix;
	} layouts[] = {
		{ UINT_MAX },
		{ 0, 4096, 17 },
		{ 1, 4096, 17 },
		{ 15, 4096, 17 },
		{ 16, 4096, 17 },
		{ 17, 4096, 17 },
		{ 1460, 1460, 17 },
		{ 0, 1460, 1 },
		{ 0, 1000, 3 },
		{ 5, 517, 17 },
		{ 0, 1000, 17, 15 },
		{ 0, 1000, 17, 16 },
	};
	struct ppe_test_io *io = ppe_test_start(test, 2);
	unsigned int i, j, k, n = 0, packets = 0;
	u64 bytes = 0;

	for (i = 0; i < ARRAY_SIZE(sizes); i++) {
		const unsigned int mss = sizes[i];
		const unsigned int lens[] = {
			1, mss - 1, mss, mss + 1, 2 * mss, 2 * mss + 1,
			5 * mss - 3, 62000,
		};

		for (j = 0; j < ARRAY_SIZE(lens) * ARRAY_SIZE(layouts); j++) {
			unsigned int l = j / ARRAY_SIZE(lens);

			/* The stack cannot cut segments of so many pieces. */
			if (layouts[l].piece &&
			    (mss / layouts[l].piece + 1) *
			    (layouts[l].mix ? 2 : 1) > MAX_SKB_FRAGS)
				continue;
			for (k = 0; k < 2; k++, n++) {
				struct ppe_test_frame f = {
					.v6 = k,
					.proto = IPPROTO_TCP,
					.opts = n % 3 * 12,
					.flags = n % 5 ? TCPHDR_PSH :
						 TCPHDR_PSH | TCPHDR_FIN,
					.tag = n % 7 == 1 ? ETH_P_8021Q :
					       n % 7 == 2 ? ETH_P_8021AD : 0,
					.outer = n % 11 == 5 ? ETH_P_8021AD : 0,
					.inner = n % 11 == 3 ? ETH_P_8021Q : 0,
					.pppoe = n % 13 < 5,
					.csum = true,
					.len = lens[j % ARRAY_SIZE(lens)],
					.gso = mss,
					.head = layouts[l].head,
					.piece = layouts[l].piece,
					.per = layouts[l].per,
					.mix = layouts[l].mix,
				};
				unsigned int segs = DIV_ROUND_UP(f.len, mss);
				struct ppe_test_out out;

				/*
				 * Only an S-tag before a C-tag is for the
				 * engine, and the stack drops what is one
				 * segment.
				 */
				if (segs == 1 && f.tag &&
				    (f.outer || (f.inner &&
						 f.tag != ETH_P_8021AD)))
					f.gso = 0;
				out = ppe_test_frame(io, &f, n % PPE_QUEUES,
						     n % 4 == 0);
				KUNIT_ASSERT_EQ(test, out.frames, segs);
				if (n % 16 == 0)
					ppe_test_settle(io);
			}
		}
	}
	ppe_test_finish(io);

	for (i = 0; i < PPE_QUEUES; i++) {
		packets += io->port->tx_stats[i].tso_packets;
		bytes += io->port->tx_stats[i].tso_bytes;
	}
	/* Most of them went out without the CPU. */
	KUNIT_EXPECT_GT(test, packets, n / 2);
	KUNIT_EXPECT_GT(test, bytes, (u64)packets * 1000);
}

/* What the engine cuts itself and what it is spared, at the limits */
static void ppe_test_tx_limits(struct kunit *test)
{
	static const struct {
		struct ppe_test_frame f;
		bool tso;		/* cut by the engine */
		unsigned int pieces;	/* descriptors of the last frame, or 0 */
	} at[] = {
		/* the segment size */
		{ { .gso = 256, .len = 2560, .head = UINT_MAX }, true, 2 },
		{ { .gso = 255, .len = 2550, .head = UINT_MAX }, false },
		/* one segment, two, and one byte more than one */
		{ { .gso = 1000, .len = 1000, .head = UINT_MAX }, false, 1 },
		{ { .gso = 1000, .len = 1001, .head = UINT_MAX }, true, 2 },
		/* a short piece in front, in between and at the end */
		{ { .gso = 1000, .len = 9000, .head = 15, .piece = 4096,
		    .per = 17 }, true, 4 },
		{ { .gso = 1000, .len = 9000, .head = 16, .piece = 4096,
		    .per = 17 }, true, 5 },
		{ { .gso = 1000, .len = 2015, .head = 0, .piece = 1000,
		    .per = 17 }, true, 4 },
		{ { .gso = 1000, .len = 4000, .head = 0, .piece = 1000,
		    .mix = 15, .per = 17 }, false },
		{ { .gso = 1000, .len = 4000, .head = 0, .piece = 1000,
		    .mix = 16, .per = 17 }, true, 8 },
		{ { .gso = 256, .len = 31 * 16, .head = 0, .piece = 16,
		    .per = 17 }, true, 32 },
		/*
		 * Pieces: 31 go with one copy of the headers and 124 with four,
		 * or fewer if a segment would not end there.
		 */
		{ { .gso = 1000, .len = 31 * 500, .head = 0, .piece = 500,
		    .per = 17 }, true, 32 },
		{ { .gso = 1000, .len = 32 * 500, .head = 0, .piece = 500,
		    .per = 17 }, true, 3 },
		{ { .gso = 1000, .len = 121 * 500, .head = 0, .piece = 500,
		    .per = 17 }, true, 32 },
		{ { .gso = 1000, .len = 121 * 500 + 1, .head = 0, .piece = 500,
		    .per = 17 }, false },
		{ { .gso = 500, .len = 124 * 500, .head = 0, .piece = 500,
		    .per = 17 }, true, 32 },
		{ { .gso = 500, .len = 124 * 500 + 1, .head = 0, .piece = 500,
		    .per = 17 }, false },
		{ { .gso = 1448, .len = 58 * 700, .head = 0, .piece = 700,
		    .per = 17 }, false },
		/* a frame that is no aggregate */
		{ { .len = 31 * 100, .head = 0, .piece = 100, .per = 17 },
		  false, 32 },
		{ { .len = 31 * 100 + 1, .head = 0, .piece = 100, .per = 17 },
		  false, 1 },
		{ { .len = 33, .head = 0, .piece = 16, .per = 17 }, false, 4 },
		{ { .len = 33, .head = 0, .piece = 15, .per = 17 }, false, 1 },
		{ { .len = 2000, .head = 0, .piece = 600, .mix = 15,
		    .per = 17 }, false, 1 },
		{ { .len = 1215, .head = 0, .piece = 600, .mix = 615,
		    .per = 17 }, false, 3 },
	};
	struct ppe_test_io *io = ppe_test_start(test, 2);
	struct ppe_test_out out;
	unsigned int i, k;

	/*
	 * Behind PPPoE too. The last frame of an aggregate may be one segment,
	 * which the engine does not cut and whose lengths it leaves alone.
	 */
	for (i = 0; i < ARRAY_SIZE(at); i++) {
		for (k = 0; k < 8; k++) {
			struct ppe_test_frame f = at[i].f;

			f.v6 = k & 1;
			f.pppoe = k & 2;
			f.tag = k & 4 ? ETH_P_8021Q : 0;
			f.proto = IPPROTO_TCP;
			f.csum = true;
			out = ppe_test_frame(io, &f, 0, false);
			KUNIT_EXPECT_EQ_MSG(test, !!out.tso, at[i].tso,
					    PPE_TEST_FMT, PPE_TEST_ARGS(&f));
			if (at[i].pieces)
				KUNIT_EXPECT_EQ_MSG(test, out.pieces,
						    at[i].pieces, PPE_TEST_FMT,
						    PPE_TEST_ARGS(&f));
			ppe_test_settle(io);
		}
	}
	ppe_test_finish(io);
}

/* Aggregates that differ from what TCP builds */
static void ppe_test_tx_gso_kinds(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 3);
	struct ppe_test_out out;
	unsigned int k, len;

	for (k = 0; k < 4; k++) {
		bool v6 = k & 1, pppoe = k & 2;
		struct ppe_test_frame f = {
			.v6 = v6, .proto = IPPROTO_TCP, .csum = true,
			.len = 10000, .gso = 1448, .head = UINT_MAX,
			.opts = 12, .pppoe = pppoe,
		};

		/* The engine counts the ID up, so a fixed one is not for it. */
		f.fixed = !v6;
		out = ppe_test_frame(io, &f, 0, false);
		KUNIT_EXPECT_EQ(test, out.tso, v6 ? 7 : 0);
		f.fixed = false;

		/*
		 * A congestion mark is in the first segment only, which is not
		 * what the engine does. With accurate ECN it is in all of them,
		 * in several frames of the engine too.
		 */
		f.flags = TCPHDR_CWR;
		out = ppe_test_frame(io, &f, 0, false);
		KUNIT_EXPECT_EQ(test, out.tso, 0);
		f.accecn = true;
		for (len = 0; len < 8; len++) {
			f.flags = (len & 1 ? TCPHDR_CWR : 0) |
				  (len & 2 ? TCPHDR_ECE : 0) |
				  (len & 4 ? TCPHDR_FIN | TCPHDR_PSH : 0);
			f.len = 100 * 500;
			f.head = 0;
			f.piece = 500;
			f.per = 17;
			f.gso = 1000;
			out = ppe_test_frame(io, &f, 0, false);
			KUNIT_EXPECT_EQ(test, out.tso, 50);
		}
		f.accecn = false;
		f.len = 10000;
		f.gso = 1448;
		f.head = UINT_MAX;

		/* The longest headers: options to the limit */
		f.flags = 0;
		f.opts = 40;
		f.inner = ETH_P_8021Q;
		f.tag = ETH_P_8021AD;
		ppe_test_frame(io, &f, 0, false);

		/* UDP segments are cut by the stack. */
		f = (struct ppe_test_frame) {
			.v6 = v6, .proto = IPPROTO_UDP, .csum = true,
			.pppoe = pppoe, .len = 9000, .gso = 1200, .head = UINT_MAX,
		};
		out = ppe_test_frame(io, &f, 0, false);
		KUNIT_EXPECT_EQ(test, out.tso, 0);
		KUNIT_EXPECT_EQ(test, out.frames, 8);

		/* Its fourth segment starts with 8 bytes in a fragment. */
		f.head = 0;
		f.piece = 3608;
		f.per = 17;
		out = ppe_test_frame(io, &f, 0, false);
		KUNIT_EXPECT_EQ(test, out.frames, 8);
		ppe_test_settle(io);

		/*
		 * A list of packets, as forwarding makes it, up to the limit. Those
		 * of a virtual machine have no sum yet.
		 */
		for (len = 1449; len <= 44 * 1448; len += 1448 * 3) {
			f = (struct ppe_test_frame) {
				.v6 = v6, .proto = IPPROTO_TCP, .len = len,
				.gso = 1448, .flist = true, .pppoe = pppoe,
				.csum = len / 1448 & 1,
			};
			out = ppe_test_frame(io, &f, 0, false);
			KUNIT_EXPECT_GT(test, out.tso, 0);
			ppe_test_settle(io);
		}

		/* One segment in more pieces than fit is made one piece. */
		f = (struct ppe_test_frame) {
			.v6 = v6, .proto = IPPROTO_TCP, .csum = true,
			.len = 34 * 40, .gso = 1448, .piece = 40, .per = 17,
			.pppoe = pppoe,
		};
		out = ppe_test_frame(io, &f, 0, false);
		KUNIT_EXPECT_EQ(test, out.pieces, 1);
	}
	ppe_test_finish(io);
}

/* ndo_features_check alone, for headers that no frame of these tests has */
static void ppe_test_tx_features(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 2);
	const struct net_device_ops *ops = io->dev->netdev_ops;
	struct ppe_test_frame f = {
		.proto = IPPROTO_TCP, .csum = true, .len = 4000, .gso = 1000,
		.head = UINT_MAX,
	};
	netdev_features_t all = io->dev->features;
	struct sk_buff *skb;
	unsigned int i;

	/* The TCP header has to be in the linear part, all of it. */
	f.head = 0;
	f.piece = 1000;
	f.per = 17;
	f.opts = 12;
	ppe_test_fill(io, &f);
	skb = ppe_test_skb(io, &f, false);
	KUNIT_EXPECT_TRUE(test, ops->ndo_features_check(skb, io->dev, all) &
				NETIF_F_TSO);
	skb->tail -= 1;
	skb->len -= 1;
	KUNIT_EXPECT_FALSE(test, ops->ndo_features_check(skb, io->dev, all) &
				 NETIF_F_TSO);
	skb->tail -= 12;
	skb->len -= 12;
	KUNIT_EXPECT_FALSE(test, ops->ndo_features_check(skb, io->dev, all) &
				 NETIF_F_TSO);
	kfree_skb(skb);

	/* No transport header at all */
	skb = ppe_test_skb(io, &f, false);
	skb->transport_header = (typeof(skb->transport_header))~0U;
	KUNIT_EXPECT_FALSE(test, ops->ndo_features_check(skb, io->dev, all) &
				 NETIF_F_TSO);
	kfree_skb(skb);

	/*
	 * A checksum that is not where TCP or UDP has it, not of the header after
	 * IP, or in a frame whose headers end before it.
	 */
	for (i = 0; i < 9; i++) {
		struct ppe_test_frame one = {
			.proto = i & 1 ? IPPROTO_UDP : IPPROTO_TCP,
			.v6 = i & 2, .csum = true, .len = 100, .head = UINT_MAX,
			.inner = i == 5 ? ETH_P_8021Q : 0,
			.pppoe = i == 6 || i == 7,
		};
		__be16 *type;

		ppe_test_fill(io, &one);
		skb = ppe_test_skb(io, &one, false);
		KUNIT_EXPECT_EQ(test, ops->ndo_features_check(skb, io->dev, all),
				all);
		type = &((struct ethhdr *)skb->data)->h_proto;
		switch (i) {
		case 0:		/* that of SCTP */
			skb->csum_offset = 8;
			break;
		case 1:		/* that of TCP in a UDP packet, and back */
			skb->csum_offset = offsetof(struct tcphdr, check);
			break;
		case 2:
			skb->csum_offset = offsetof(struct udphdr, check);
			break;
		case 3:		/* of a header further in */
			skb->csum_start += 8;
			break;
		case 4:
			*type = htons(ETH_P_MPLS_UC);
			break;
		case 5:
			skb->csum_start = skb_headroom(skb) + ETH_HLEN + 2;
			break;
		case 6:
			skb->csum_start = skb_headroom(skb) + ETH_HLEN + 4;
			break;
		case 7:
			*(__be16 *)(skb->data + io->l3 - 2) = htons(PPP_MPLS_UC);
			break;
		case 8:
			skb->csum_start += 4;
			break;
		}
		KUNIT_EXPECT_EQ_MSG(test,
				    ops->ndo_features_check(skb, io->dev, all) &
				    (NETIF_F_CSUM_MASK | NETIF_F_GSO_MASK), 0,
				    "case %u", i);
		kfree_skb(skb);
	}
	ppe_test_finish(io);
}

/*
 * The engine cuts what is in a PPPoE session, on a VLAN too, unless the administrator
 * has taken that away. The stack does it then, and nothing else changes.
 */
static void ppe_test_tx_pppoe(struct kunit *test)
{
	static const struct ppe_test_attr vid = PPE_TEST_U16(IFLA_VLAN_ID, 20);
	struct ppe_test_net *n = ppe_test_net_start(test, BIT(2));
	struct ppe_test_io *io = ppe_test_start_probed(test, 2);
	struct net_device *dev, *vlan;
	netdev_features_t features;
	struct ppe_test_out out;
	struct sk_buff *skb;
	unsigned int i;
	bool on;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, 0, "vlan", &vid, 1, io->dev), 0);
	vlan = n->dev[0];
	for (i = 0; i < 24; i++) {
		struct ppe_test_frame f = {
			.v6 = i & 1, .proto = IPPROTO_TCP, .opts = 12, .csum = true,
			.pppoe = true, .len = 6000, .gso = 1400, .head = UINT_MAX,
		};

		on = i / 8 != 1;
		if (!(i % 8)) {
			rtnl_lock();
			if (on)
				io->dev->wanted_features |= NETIF_F_GSO_PPPOE;
			else
				io->dev->wanted_features &= ~NETIF_F_GSO_PPPOE;
			netdev_update_features(io->dev);
			rtnl_unlock();
			/* The VLAN follows from a work. */
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(!!(READ_ONCE(vlan->features) &
								 NETIF_F_GSO_PPPOE) == on));
		}
		f.pppoe = i & 4;
		dev = i & 2 ? vlan : io->dev;
		ppe_test_fill(io, &f);
		skb = ppe_test_skb(io, &f, false);
		skb->dev = dev;
		features = netif_skb_features(skb);
		KUNIT_EXPECT_EQ_MSG(test, !!(features & NETIF_F_GSO_PPPOE), on, "%s, frame %u",
				    dev->name, i);
		KUNIT_EXPECT_EQ_MSG(test, netif_needs_gso(skb, features), f.pppoe && !on,
				    "%s, frame %u", dev->name, i);
		kfree_skb(skb);

		if (i & 2)
			f.tag = ETH_P_8021Q;
		out = ppe_test_frame(io, &f, 0, false);
		KUNIT_EXPECT_EQ(test, out.frames, 5);
		KUNIT_EXPECT_EQ_MSG(test, !!out.tso, on || !f.pppoe, "%s, frame %u", dev->name, i);
	}
	ppe_test_finish(io);
	ppe_test_net_stop(n);
}

/*
 * Tags in every order: one that the driver is given beside the frame and two in
 * its data. The engine takes an S-tag, a C-tag and PPPoE, each once and in this
 * order, and an IP header that names the destination.
 */
static void ppe_test_tx_tags(struct kunit *test)
{
	static const u16 types[] = { 0, ETH_P_8021Q, ETH_P_8021AD };
	struct ppe_test_io *io = ppe_test_start(test, 5);
	unsigned int i, j;

	for (i = 0; i < 3 * 3 * 3 * 2 * 2 * 2 * 2 * 2; i++) {
		unsigned int k = i / 27;
		struct ppe_test_frame f = {
			.tag = types[i % 3], .outer = types[i / 3 % 3],
			.inner = types[i / 9 % 3], .v6 = k & 1, .pppoe = k & 2,
			.proto = k & 4 ? IPPROTO_UDP : IPPROTO_TCP,
			.ext = k & 8, .csum = true, .len = k & 16 ? 5000 : 500,
			.gso = k & 16 ? 1400 : 0, .head = UINT_MAX,
		};
		const u16 wire[] = { f.tag, f.outer, f.inner };
		bool stag = false, ctag = false, can = !f.ext;
		struct ppe_test_out out;

		if (f.outer && !f.inner)
			continue;
		for (j = 0; j < ARRAY_SIZE(wire); j++) {
			if (!wire[j])
				continue;
			if (ctag || (stag && wire[j] == ETH_P_8021AD))
				can = false;
			stag |= wire[j] == ETH_P_8021AD;
			ctag |= wire[j] == ETH_P_8021Q;
		}
		out = ppe_test_frame(io, &f, i % PPE_QUEUES, false);
		KUNIT_EXPECT_EQ_MSG(test, out.tso,
				    can && f.gso && f.proto == IPPROTO_TCP ? 4 : 0,
				    PPE_TEST_FMT, PPE_TEST_ARGS(&f));
		if (i % 32 == 0)
			ppe_test_settle(io);
	}
	ppe_test_finish(io);
}

/* Every port and queue sends by its own ring. */
static void ppe_test_tx_ports(struct kunit *test)
{
	const struct ppe_test_frame f = {
		.proto = IPPROTO_UDP, .csum = true, .len = 300, .head = UINT_MAX,
	};
	struct ppe_test_io *io = ppe_test_start(test, 1);
	unsigned int port, queue;

	for (port = 1; port <= io->hw->ppe->soc->gmacs; port++) {
		if (port > 1)
			ppe_test_use(io, port);
		for (queue = 0; queue < PPE_QUEUES; queue++)
			ppe_test_frame(io, &f, queue, false);
		ppe_test_finish(io);
		for (queue = 0; queue < PPE_QUEUES; queue++) {
			KUNIT_EXPECT_EQ(test, io->port->tx_stats[queue].packets, 1);
			KUNIT_EXPECT_EQ(test, io->port->tx_stats[queue].bytes,
					ETH_HLEN + 28 + 300);
		}
	}
}

static struct sk_buff *ppe_test_small(struct ppe_test_io *io, unsigned int n)
{
	struct ppe_test_frame f = {
		.proto = IPPROTO_UDP, .csum = true, .len = 64 + n % 1000,
		.head = UINT_MAX,
	};

	ppe_test_fill(io, &f);

	return ppe_test_skb(io, &f, false);
}

static void ppe_test_small_sent(struct ppe_test_io *io, unsigned int n,
				unsigned int queue)
{
	struct ppe_test_frame f = {
		.proto = IPPROTO_UDP, .csum = true, .len = 64 + n % 1000,
		.head = UINT_MAX,
	};

	ppe_test_fill(io, &f);
	ppe_test_next(io, &f, queue);
}

/*
 * A ring that is full stops its queue before a frame could not fit, and goes on
 * when there is room for the largest aggregate and an eighth of the ring.
 */
static void ppe_test_tx_full(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct netdev_queue *txq = netdev_get_tx_queue(io->dev, 0);
	struct netdev_queue *other = netdev_get_tx_queue(io->dev, 2);
	struct ppe_txq *q = ppe_test_txq(io, 0);
	const unsigned int size = q->ring.size;
	struct sk_buff *skb, *left;
	unsigned int n = 0, done;

	KUNIT_ASSERT_PTR_EQ(test, ppe_test_txq(io, 2), q);
	io->hw->m->edma.hold = true;
	while (!netif_xmit_stopped(txq)) {
		KUNIT_ASSERT_LT(test, n, size);
		skb = ppe_test_ready(io, ppe_test_small(io, n), 0);
		KUNIT_ASSERT_NULL(test, ppe_test_push(io, skb, 0, false));
		n++;
	}
	/* One descriptor stays free and the largest aggregate takes 128. */
	KUNIT_EXPECT_EQ(test, n, size - 1 - 127);

	/* The other queue of this ring does not know yet. */
	KUNIT_EXPECT_FALSE(test, netif_xmit_stopped(other));
	skb = ppe_test_ready(io, ppe_test_small(io, n), 2);
	left = ppe_test_push(io, skb, 2, false);
	KUNIT_EXPECT_PTR_EQ(test, left, skb);
	KUNIT_EXPECT_TRUE(test, netif_xmit_stopped(other));
	/* The other ring of the port goes on. */
	KUNIT_EXPECT_FALSE(test, netif_xmit_stopped(netdev_get_tx_queue(io->dev,
									1)));

	for (done = 1; netif_xmit_stopped(txq); done++) {
		KUNIT_ASSERT_LE(test, done, n);
		io->hw->m->edma.step = 1;
		ppe_model_edma_run(io->hw->m);
		KUNIT_ASSERT_TRUE(test,
				  ppe_test_wait(atomic_read(&ppe_test_freed) ==
						done));
		ppe_test_hw_sync(io->hw);
		KUNIT_ASSERT_EQ(test, netif_xmit_stopped(txq),
				size - 1 - (n - done) < 128 + size / 8);
		KUNIT_ASSERT_EQ(test, netif_xmit_stopped(other),
				netif_xmit_stopped(txq));
	}
	ppe_model_edma_run(io->hw->m);
	for (done = 0; done < n; done++)
		ppe_test_small_sent(io, done, 0);
	KUNIT_EXPECT_NULL(test, ppe_test_push(io, left, 2, false));
	ppe_test_small_sent(io, n, 2);
	ppe_test_finish(io);
}

/*
 * Room in the ring is there again when the engine knows that the completions
 * are read, not before: it has no place for more of them than the ring has. So
 * frames follow from where the first ones are freed.
 */
static struct ppe_test_io *ppe_test_reuse_io;
static struct sk_buff_head ppe_test_reuse_skbs;

static void ppe_test_reuse_free(struct sk_buff *skb)
{
	struct ppe_test_io *io = READ_ONCE(ppe_test_reuse_io);
	struct netdev_queue *txq;

	atomic_inc(&ppe_test_freed);
	if (!in_serving_softirq() || !io)
		return;

	txq = netdev_get_tx_queue(io->dev, 0);
	__netif_tx_lock(txq, smp_processor_id());
	skb = __skb_dequeue(&ppe_test_reuse_skbs);
	if (skb && __netdev_start_xmit(io->dev->netdev_ops, skb, io->dev, false) ==
		   NETDEV_TX_BUSY)
		__skb_queue_head(&ppe_test_reuse_skbs, skb);
	__netif_tx_unlock(txq);
}

static void ppe_test_tx_reuse(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct netdev_queue *txq = netdev_get_tx_queue(io->dev, 0);
	unsigned int size = ppe_test_txq(io, 0)->ring.size, n = 0, i;
	struct sk_buff *skb;

	ppe_test_reuse_io = io;
	__skb_queue_head_init(&ppe_test_reuse_skbs);
	for (i = 0; i < size / 2; i++) {
		skb = ppe_test_small(io, i);
		skb->destructor = ppe_test_reuse_free;
		__skb_queue_tail(&ppe_test_reuse_skbs,
				 ppe_test_ready(io, skb, 0));
	}
	io->hw->m->edma.discard = true;
	io->hw->m->edma.mute = true;
	for (; !netif_xmit_stopped(txq); n++) {
		KUNIT_ASSERT_LT(test, n, size);
		skb = ppe_test_small(io, n);
		skb->destructor = ppe_test_reuse_free;
		KUNIT_ASSERT_NULL(test,
				  ppe_test_push(io, ppe_test_ready(io, skb, 0),
						0, false));
	}
	ppe_model_edma_run(io->hw->m);
	KUNIT_EXPECT_TRUE(test,
			  ppe_test_wait(atomic_read(&ppe_test_freed) >= n));
	WRITE_ONCE(ppe_test_reuse_io, NULL);
	ppe_test_hw_sync(io->hw);
	while ((skb = __skb_dequeue(&ppe_test_reuse_skbs)))
		KUNIT_ASSERT_NULL(test, ppe_test_push(io, skb, 0, false));
	ppe_test_finish(io);
}

/* Frames with more to come are handed over together with the last. */
static void ppe_test_tx_more(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct netdev_queue *txq = netdev_get_tx_queue(io->dev, 0);
	struct ppe_txq *q = ppe_test_txq(io, 0);
	struct ppe_test_fail fail;
	struct sk_buff *skb;
	unsigned int i, n;

	for (i = 0; i < 8; i++) {
		skb = ppe_test_ready(io, ppe_test_small(io, i), 0);
		ppe_test_push(io, skb, 0, i < 7);
		KUNIT_EXPECT_EQ(test, skb_queue_len(&io->hw->m->edma.out),
				i < 7 ? 0 : 8);
	}
	for (i = 0; i < 8; i++)
		ppe_test_small_sent(io, i, 0);

	/*
	 * The queue limits stop the queue: nothing would come after. A completion
	 * that is still on its way would wake it again.
	 */
	ppe_test_settle(io);
	skb = ppe_test_ready(io, ppe_test_small(io, 0), 0);
	set_bit(__QUEUE_STATE_DRV_XOFF, &txq->state);
	local_bh_disable();
	__netif_tx_lock(txq, smp_processor_id());
	KUNIT_EXPECT_EQ(test, netdev_start_xmit(skb, io->dev, txq, true),
			NETDEV_TX_OK);
	__netif_tx_unlock(txq);
	local_bh_enable();
	KUNIT_EXPECT_EQ(test, skb_queue_len(&io->hw->m->edma.out), 1);
	ppe_test_small_sent(io, 0, 0);
	ppe_test_settle(io);

	/* A ring that fills up in between hands over what it has. */
	io->hw->m->edma.mute = true;
	for (n = 0; !netif_xmit_stopped(txq); n++) {
		KUNIT_ASSERT_LT(test, n, q->ring.size);
		skb = ppe_test_ready(io, ppe_test_small(io, n), 0);
		KUNIT_ASSERT_NULL(test, ppe_test_push(io, skb, 0, true));
	}
	KUNIT_EXPECT_EQ(test, skb_queue_len(&io->hw->m->edma.out), n);
	ppe_model_edma_run(io->hw->m);
	for (i = 0; i < n; i++)
		ppe_test_small_sent(io, i, 0);
	ppe_test_settle(io);

	/* A frame that is dropped hands over those before it. */
	for (i = 0; i < 2; i++) {
		skb = ppe_test_ready(io, ppe_test_small(io, 1), 0);
		ppe_test_push(io, skb, 0, true);
		skb = ppe_test_ready(io, ppe_test_small(io, 2), 0);
		ppe_test_fail_start(test, &fail, PPE_TEST_MAP, false, 0, 1);
		ppe_test_push(io, skb, 0, false);
		KUNIT_EXPECT_EQ(test, ppe_test_fail_stop(&fail), 1);
		ppe_test_small_sent(io, 1, 0);
	}
	ppe_test_finish(io);
}

/* Completions that are lost, late, wrong or of no frame */
static void ppe_test_tx_completions(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 2);
	struct ppe_txq *q = ppe_test_txq(io, 0);
	struct ppe_model *m = io->hw->m;
	const u16 mask = q->ring.size - 1;
	const struct ppe_test_frame big = {
		.proto = IPPROTO_TCP, .csum = true, .len = 9000, .gso = 1448,
		.piece = 3000, .per = 17,
	};
	unsigned int i, j, first;

	/* The next completion takes along what was missed. */
	for (i = 1; i <= 5; i++) {
		m->edma.lose = i;
		for (j = 0; j < i; j++) {
			ppe_test_send(io, ppe_test_small(io, j), 0);
			ppe_test_small_sent(io, j, 0);
		}
		ppe_test_hw_sync(io->hw);
		KUNIT_EXPECT_EQ(test, atomic_read(&ppe_test_freed), io->sent - i);
		ppe_test_frame(io, &big, 0, false);
		ppe_test_settle(io);
		KUNIT_EXPECT_EQ(test, q->resync, i * (i + 1) / 2);
	}
	KUNIT_EXPECT_EQ(test, q->errors, 0);

	/*
	 * A name that cannot be is not followed: beyond the ring, of a slot
	 * that is free, and of one that is no frame's first.
	 */
	for (i = 0; i < 3; i++) {
		first = q->head & mask;
		m->edma.lose = 2;
		ppe_test_frame(io, &big, 0, false);
		ppe_test_send(io, ppe_test_small(io, 3), 0);
		ppe_test_small_sent(io, 3, 0);
		ppe_model_edma_complete(m, q->id,
					BIT_ULL(39 + 11 * i) |
					(i == 0 ? mask + 1 + first :
					 i == 1 ? (first + 200) & mask :
						  (first + 1) & mask));
		KUNIT_EXPECT_TRUE(test,
				  ppe_test_wait(atomic_read(&ppe_test_freed) ==
						io->sent - 1));
		KUNIT_EXPECT_EQ(test, q->errors, i + 1);
		KUNIT_EXPECT_EQ(test, q->resync, 15);
		ppe_model_edma_complete(m, q->id, (first + 4) & mask);
		ppe_test_settle(io);
	}

	/* One for no frame at all */
	ppe_model_edma_complete(m, q->id, 0);
	ppe_test_send(io, ppe_test_small(io, 1), 0);
	ppe_test_small_sent(io, 1, 0);
	ppe_test_settle(io);

	/* A frame's completions that come in two polls */
	m->edma.lose = 2;
	first = q->head & mask;
	ppe_test_frame(io, &big, 0, false);
	ppe_test_send(io, ppe_test_small(io, 1), 0);
	ppe_test_small_sent(io, 1, 0);
	ppe_model_edma_complete(m, q->id, EDMA_CMPL_MORE | first);
	ppe_test_hw_sync(io->hw);
	KUNIT_EXPECT_TRUE(test,
			  ppe_test_wait(ppe_rd(m->ppe, m->ppe->soc->edma.txcmpl +
						       q->id * 0x1000 +
						       EDMA_TXCMPL_CONS) ==
					ppe_rd(m->ppe, m->ppe->soc->edma.txcmpl +
						       q->id * 0x1000 +
						       EDMA_TXCMPL_PROD)));
	KUNIT_EXPECT_EQ(test, atomic_read(&ppe_test_freed), io->sent - 2);
	for (i = 0; i < 2; i++)
		ppe_model_edma_complete(m, q->id, EDMA_CMPL_MORE | 0xffff);
	ppe_model_edma_complete(m, q->id, 0xffff);
	KUNIT_EXPECT_TRUE(test,
			  ppe_test_wait(atomic_read(&ppe_test_freed) ==
					io->sent - 1));
	ppe_model_edma_complete(m, q->id, (first + 4) & mask);
	ppe_test_settle(io);
	KUNIT_EXPECT_EQ(test, q->resync, 15);
	KUNIT_EXPECT_EQ(test, q->errors, 3);
	ppe_test_finish(io);
}

static void ppe_test_dropped(struct ppe_test_io *io, u64 want)
{
	struct rtnl_link_stats64 s;

	dev_get_stats(io->dev, &s);
	KUNIT_EXPECT_EQ(io->test, s.tx_dropped, want);
}

/* A mapping or an allocation fails, at every place there is. */
static void ppe_test_tx_faults(struct kunit *test)
{
	static const struct ppe_test_frame frames[] = {
		{ .len = 700, .head = 0, .piece = 100, .per = 5, .csum = true,
		  .proto = IPPROTO_TCP },
		{ .len = 40000, .head = 0, .piece = 724, .per = 17, .gso = 1448,
		  .csum = true, .proto = IPPROTO_TCP },
	};
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct ppe_test_fail fail;
	unsigned int i, n, hits;
	struct sk_buff *skb;
	u64 dropped = 0;

	for (i = 0; i < ARRAY_SIZE(frames); i++) {
		for (n = 0;; n++) {
			ppe_test_fill(io, &frames[i]);
			skb = ppe_test_ready(io, ppe_test_skb(io, &frames[i],
							      false), 0);
			ppe_test_fail_start(test, &fail, PPE_TEST_MAP, false, n,
					    1);
			ppe_test_push(io, skb, 0, false);
			hits = ppe_test_fail_stop(&fail);
			if (!hits)
				break;
			dropped++;
			KUNIT_EXPECT_NULL(test, ppe_test_sent(io));
			ppe_test_dropped(io, dropped);
			ppe_test_settle(io);
			ppe_test_send(io, ppe_test_small(io, n), 0);
			ppe_test_small_sent(io, n, 0);
		}
		ppe_test_wire(io, &frames[i], 0);
		KUNIT_EXPECT_EQ(test, n, i ? 56 : 8);
	}

	/* No headroom, no tailroom, too many pieces and one that is too short */
	for (i = 0; i < 4; i++) {
		struct ppe_test_frame f = {
			.proto = i == 1 ? 0 : IPPROTO_TCP, .csum = i != 1,
			.len = i == 1 ? 1 : 1360, .head = i >= 2 ? 0 : UINT_MAX,
			.piece = i == 2 ? 40 : 600, .per = 17,
			.mix = i == 3 ? 15 : 0, .gso = i == 2 ? 1448 : 0,
		};

		/* One of the chips sends frames of any length. */
		if (i == 1 && !io->hw->ppe->soc->edma.min_len)
			continue;
		io->room = i ? PPE_TEST_ROOM : 0;
		io->tight = i == 1;
		ppe_test_fill(io, &f);
		skb = ppe_test_ready(io, ppe_test_skb(io, &f, false), 0);
		ppe_test_fail_start(test, &fail, PPE_TEST_SLAB, false, 0, 1);
		ppe_test_push(io, skb, 0, false);
		KUNIT_EXPECT_EQ(test, ppe_test_fail_stop(&fail), 1);
		KUNIT_EXPECT_NULL(test, ppe_test_sent(io));
		dropped++;
		ppe_test_dropped(io, dropped);
		ppe_test_settle(io);
		ppe_test_frame(io, &f, 0, false);
		io->tight = false;
	}
	ppe_test_finish(io);
}

/* The ways of netpoll: interrupts off, and a poll without a budget */
static void ppe_test_tx_netpoll(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 2);
	const struct net_device_ops *ops = io->dev->netdev_ops;
	struct ppe_txq *q = ppe_test_txq(io, 0);
	struct ppe_test_fail fail;
	struct sk_buff *skb;
	unsigned long flags;
	netdev_tx_t ret;

	skb = ppe_test_ready(io, ppe_test_small(io, 1), 0);
	spin_lock_bh(&q->lock);
	local_irq_save(flags);
	ret = __netdev_start_xmit(ops, skb, io->dev, false);
	local_irq_restore(flags);
	spin_unlock_bh(&q->lock);
	KUNIT_EXPECT_EQ(test, ret, NETDEV_TX_BUSY);
	KUNIT_EXPECT_NULL(test, ppe_test_sent(io));

	io->hw->m->edma.mute = true;
	local_irq_save(flags);
	ret = __netdev_start_xmit(ops, skb, io->dev, false);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, ret, NETDEV_TX_OK);
	ppe_test_small_sent(io, 1, 0);

	/* It frees what is done and leaves the interrupt as it is. */
	ppe_wr(io->hw->ppe, io->hw->ppe->soc->edma.txint + q->id * 0x1000 +
			    EDMA_INT_MASK, 0);
	local_bh_disable();
	KUNIT_EXPECT_EQ(test, q->napi.poll(&q->napi, 0), 0);
	KUNIT_EXPECT_EQ(test, io->hw->ppe->edma->rxq[0].napi.poll(&io->hw->ppe->edma->rxq[0].napi,
								  0), 0);
	local_bh_enable();
	KUNIT_EXPECT_EQ(test, atomic_read(&ppe_test_freed), io->sent);
	KUNIT_EXPECT_EQ(test, ppe_rd(io->hw->ppe, io->hw->ppe->soc->edma.txint +
						  q->id * 0x1000 + EDMA_INT_MASK),
			0);
	ppe_wr(io->hw->ppe, io->hw->ppe->soc->edma.txint + q->id * 0x1000 +
			    EDMA_INT_MASK, EDMA_INT_TX);

	/* A drop leaves the frames before it to who holds the ring. */
	skb = ppe_test_ready(io, ppe_test_small(io, 2), 0);
	ppe_test_push(io, skb, 0, true);
	io->room = 0;
	skb = ppe_test_ready(io, ppe_test_small(io, 3), 0);
	io->room = PPE_TEST_ROOM;
	ppe_test_fail_start(test, &fail, PPE_TEST_SLAB, false, 0, 1);
	spin_lock_bh(&q->lock);
	local_irq_save(flags);
	ret = __netdev_start_xmit(ops, skb, io->dev, false);
	local_irq_restore(flags);
	spin_unlock_bh(&q->lock);
	KUNIT_EXPECT_EQ(test, ppe_test_fail_stop(&fail), 1);
	KUNIT_EXPECT_EQ(test, ret, NETDEV_TX_OK);
	KUNIT_EXPECT_NULL(test, ppe_test_sent(io));
	ppe_test_send(io, ppe_test_small(io, 4), 0);
	ppe_test_small_sent(io, 2, 0);
	ppe_test_small_sent(io, 4, 0);
	ppe_model_edma_run(io->hw->m);
	ppe_test_finish(io);
}

/* A timestamp returns the frame as it was sent, without the engine's words. */
static void ppe_test_tx_tstamp(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 2);
	struct socket *sock;
	struct sk_buff *skb, *back;

	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_INET, SOCK_DGRAM, 0,
					       &sock), 0);
	skb = ppe_test_small(io, 9);
	skb_shinfo(skb)->tx_flags |= SKBTX_SW_TSTAMP;
	skb_set_owner_w(skb, sock->sk);
	ppe_test_send(io, skb, 0);
	back = skb_dequeue(&sock->sk->sk_error_queue);
	KUNIT_EXPECT_NOT_NULL(test, back);
	if (back) {
		KUNIT_EXPECT_EQ(test, back->len, io->len);
		KUNIT_EXPECT_MEMEQ(test, back->data, io->buf, 2 * ETH_ALEN);
		KUNIT_EXPECT_NE(test, back->tstamp, 0);
		kfree_skb(back);
	}
	ppe_test_small_sent(io, 9, 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(!sk_wmem_alloc_get(sock->sk)));
	io->sent--;
	ppe_test_finish(io);
	sock_release(sock);
}

/*
 * Frames that a test under load leaves for later. Whoever sends waits above that, for a
 * slow guest takes fewer than come.
 */
#define PPE_TEST_LOAD_KEPT	2048

/* Several senders at once */
struct ppe_test_sender {
	struct ppe_test_io *io;
	struct task_struct *task;
	unsigned int queue;
	unsigned int sent;
	unsigned int seen;
};

struct ppe_test_mark {
	__be32 queue;
	__be32 n;
};

static struct sk_buff *ppe_test_marked(struct ppe_test_sender *s)
{
	struct sk_buff *skb = alloc_skb(PPE_TEST_ROOM + 200, GFP_KERNEL);
	struct ppe_test_mark *mark;
	struct ethhdr *eth;

	if (!skb)
		return NULL;
	skb_reserve(skb, PPE_TEST_ROOM);
	eth = skb_put_zero(skb, ETH_HLEN);
	eth->h_dest[0] = 2;
	eth->h_proto = htons(ETH_P_802_EX1);
	mark = skb_put_zero(skb, 100 + s->sent % 80);
	mark->queue = htonl(s->queue);
	mark->n = htonl(s->sent++);
	skb->protocol = eth->h_proto;
	skb->dev = s->io->dev;
	skb->destructor = ppe_test_free;
	skb_reset_mac_header(skb);
	skb_set_queue_mapping(skb, s->queue);

	return skb;
}

static int ppe_test_sender(void *data)
{
	struct ppe_test_sender *s = data;
	struct sk_buff *skb, **to;
	unsigned int n;

	while (!kthread_should_stop()) {
		if (skb_queue_len_lockless(&s->io->hw->m->edma.out) > PPE_TEST_LOAD_KEPT) {
			usleep_range(1000, 2000);
			continue;
		}
		/* As many at once as a qdisc hands over */
		skb = NULL;
		to = &skb;
		for (n = s->sent % 7 + 1; n; n--) {
			*to = ppe_test_marked(s);
			if (!*to)
				break;
			to = &(*to)->next;
		}
		while ((skb = ppe_test_push(s->io, skb, s->queue, false)))
			usleep_range(20, 50);
		cond_resched();
	}

	return 0;
}

static void ppe_test_senders_stop(void *data)
{
	struct ppe_test_sender *s = data;
	unsigned int i;

	for (i = 0; i < PPE_QUEUES; i++) {
		if (IS_ERR_OR_NULL(s[i].task))
			continue;
		kthread_stop(s[i].task);
		s[i].task = NULL;
		s[i].io->sent += s[i].sent;
	}
}

/* A sender per queue, until ppe_test_senders_stop() or the test ends */
static struct ppe_test_sender *ppe_test_senders(struct ppe_test_io *io)
{
	struct ppe_test_sender *s;
	unsigned int i;

	s = kunit_kcalloc(io->test, PPE_QUEUES, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(io->test, s);
	ppe_test_at_end(io->hw, ppe_test_senders_stop, s);
	for (i = 0; i < PPE_QUEUES; i++) {
		s[i].io = io;
		s[i].queue = i;
		s[i].task = kthread_run_on_cpu(ppe_test_sender, &s[i],
					       i % num_online_cpus(),
					       "ppe-test/%u");
		KUNIT_ASSERT_NOT_ERR_OR_NULL(io->test, s[i].task);
	}

	return s;
}

/* The frames that have left so far are in order. Their memory is free then. */
/* The order does not matter where the engine may lose some. */
static void ppe_test_order_none(struct ppe_test_io *io)
{
	unsigned int left = skb_queue_len_lockless(&io->hw->m->edma.out);

	for (; left; left--)
		kfree_skb(ppe_test_sent(io));
}

/* Look at the frames that are there now. The senders may be faster than this. */
static void ppe_test_order_so_far(struct ppe_test_io *io, struct ppe_test_sender *s)
{
	unsigned int i, n, left = skb_queue_len_lockless(&io->hw->m->edma.out);
	const struct ppe_test_mark *mark;
	struct sk_buff *skb;

	for (; left && (skb = ppe_test_sent(io)); left--) {
		mark = (void *)(skb->data + ETH_HLEN);
		i = ntohl(mark->queue);
		n = ntohl(mark->n);
		KUNIT_ASSERT_LT(io->test, i, PPE_QUEUES);
		KUNIT_ASSERT_EQ(io->test, n, s[i].seen);
		s[i].seen++;
		kfree_skb(skb);
	}
}

/* The frames of each queue are all there, once and in order. */
static void ppe_test_order(struct ppe_test_io *io, struct ppe_test_sender *s)
{
	unsigned int i;

	ppe_test_order_so_far(io, s);
	for (i = 0; i < PPE_QUEUES; i++) {
		KUNIT_EXPECT_GT(io->test, s[i].seen, 0);
		KUNIT_EXPECT_EQ(io->test, s[i].seen, s[i].sent);
	}
}

/* Four senders on two rings */
static void ppe_test_tx_parallel(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct ppe_test_sender *s;
	unsigned int i;

	s = ppe_test_senders(io);
	for (i = 0; i < 100; i++) {
		msleep(5);
		ppe_test_order_so_far(io, s);
	}
	ppe_test_senders_stop(s);
	ppe_test_settle(io);
	ppe_test_order(io, s);
	ppe_test_finish(io);
}

/* Receive */

/* The next frame the port gave to the stack */
static struct sk_buff *ppe_test_got(struct ppe_test_io *io)
{
	struct sk_buff *skb;

	ppe_test_wait((skb = skb_dequeue(&io->hw->in)));

	return skb;
}

/* Nothing more came. All polls are over. */
static void ppe_test_no_more(struct ppe_test_io *io)
{
	struct sk_buff *skb;

	ppe_test_hw_sync(io->hw);
	skb = skb_dequeue(&io->hw->in);
	KUNIT_EXPECT_NULL(io->test, skb);
	kfree_skb(skb);
}

/* The whole frame of a received skb, with its tag back in. Returns its length. */
static unsigned int ppe_test_whole(struct sk_buff *skb, u8 *to)
{
	unsigned int n = 2 * ETH_ALEN;

	memcpy(to, skb_mac_header(skb), n);
	if (skb_vlan_tag_present(skb)) {
		*ppe_test_type(to + n, ntohs(skb->vlan_proto)) =
			htons(skb_vlan_tag_get(skb));
		n += VLAN_HLEN;
	}
	memcpy(to + n, skb_mac_header(skb) + 2 * ETH_ALEN,
	       skb->data - skb_mac_header(skb) - 2 * ETH_ALEN);
	n += skb->data - skb_mac_header(skb) - 2 * ETH_ALEN;
	KUNIT_ASSERT_EQ(kunit_get_current_test(),
			skb_copy_bits(skb, 0, to + n, skb->len), 0);

	return n + skb->len;
}

/* @skb is the frame in @io->buf. */
static void ppe_test_same(struct ppe_test_io *io, const struct ppe_test_frame *f,
			  struct sk_buff *skb)
{
	u8 *is = kvmalloc(PPE_TEST_BUF, GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(io->test, is);
	KUNIT_ASSERT_EQ_MSG(io->test, ppe_test_whole(skb, is), io->len,
			    PPE_TEST_FMT, PPE_TEST_ARGS(f));
	i = ppe_test_differs(is, io->buf, io->len);
	KUNIT_ASSERT_EQ_MSG(io->test, i, io->len,
			    "byte %u is %#x, not %#x, of " PPE_TEST_FMT, i, is[i],
			    io->buf[i], PPE_TEST_ARGS(f));
	kvfree(is);
}

/*
 * Write a frame to receive to @io->buf. Short ones are padded, and with @outer
 * an S-tag is in front of everything.
 */
static void ppe_test_fill_rx(struct ppe_test_io *io,
			     const struct ppe_test_frame *f, bool outer)
{
	ppe_test_fill(io, f);
	if (outer) {
		memmove(io->buf + 16, io->buf + 12, io->len - 12);
		*ppe_test_type(io->buf + 12, ETH_P_8021AD) = htons(0x3abc);
		io->len += VLAN_HLEN;
	}
	if (io->len < ETH_ZLEN) {
		memset(io->buf + io->len, 0, ETH_ZLEN - io->len);
		io->len = ETH_ZLEN;
	}
}

/* Turn offloads of the port off, and all others on. */
static void ppe_test_without(struct ppe_test_io *io, netdev_features_t off)
{
	rtnl_lock();
	netdev_lock_ops(io->dev);
	io->dev->wanted_features = io->dev->hw_features & ~off;
	__netdev_update_features(io->dev);
	netdev_unlock_ops(io->dev);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(io->test, io->dev->features & off, 0);
}

/* The device that stands for what a port receives */
static struct net_device *ppe_test_in_dev(struct ppe_test_io *io)
{
	struct net_device *dev;

	rtnl_lock();
	dev = __dev_get_by_name(&init_net, "ppe-in0");
	rtnl_unlock();
	KUNIT_ASSERT_NOT_NULL(io->test, dev);

	return dev;
}

/*
 * Have what the port receives pass ppe-in0, or no longer. Every frame that the port
 * has counted has passed it by then, once.
 */
static void ppe_test_rx_in(struct ppe_test_io *io, bool on)
{
	struct net_device *dev = ppe_test_in_dev(io);
	struct rtnl_link_stats64 st;
	unsigned int i;
	u64 n = 0;

	if (!on) {
		dev_get_stats(dev, &st);
		for (i = 0; i < PPE_RX_RINGS; i++)
			n += io->port->rx_stats[i].packets;
		KUNIT_EXPECT_GT(io->test, n, 0);
		KUNIT_EXPECT_EQ(io->test, st.tx_packets, n);
		KUNIT_EXPECT_EQ(io->test, st.rx_packets, n);
		KUNIT_EXPECT_EQ(io->test, st.tx_bytes, st.rx_bytes);
		KUNIT_EXPECT_EQ(io->test, st.rx_dropped + st.tx_dropped, 0);
	}
	rtnl_lock();
	if (on) {
		ppe_test_quiet(dev);
		dev_open(dev, NULL);
	}
	ppe_in_attach(dev, on ? io->port : NULL);
	if (!on)
		dev_close(dev);
	rtnl_unlock();
}

/*
 * Every kind of frame with every tag, right and wrong checksums, and with each
 * offload on and off
 */
static void ppe_test_rx_frames_by(struct kunit *test, bool in)
{
	static const u8 protos[] = {
		IPPROTO_TCP, IPPROTO_UDP, IPPROTO_ICMP, 0,
	};
	static const unsigned int lens[] = { 0, 1, 17, 18, 33, 46, 101, 1452 };
	struct ppe_test_io *io = ppe_test_start(test, 5);
	unsigned int i, off, n = 0, sums[3] = {};

	if (in)
		ppe_test_rx_in(io, true);
	for (off = 0; off < 4; off++) {
		/* GRO would check what the engine did not. */
		ppe_test_without(io, NETIF_F_GRO |
				     (off & 1 ? NETIF_F_HW_VLAN_CTAG_RX : 0) |
				     (off & 2 ? NETIF_F_RXCSUM : 0));
		for (i = 0; i < 2 * 4 * 2 * 2 * 4 * 8; i++, n++) {
			struct ppe_test_frame f = {
				.v6 = i & 1,
				.proto = protos[i / 2 % 4],
				.inner = i / 8 % 2 ? ETH_P_8021Q : 0,
				.len = lens[i / 128],
			};
			const unsigned int ring = n % PPE_RX_RINGS;
			bool outer = i / 16 % 2, padded, l4;
			struct ppe_model_rx info = {
				.port = 5,
				.bad_l3 = i / 32 % 4 == 1 && !f.v6,
				.bad_l4 = i / 32 % 4 == 2,
			};
			struct sk_buff *skb;
			unsigned int len;
			int summed;

			if (f.v6 && f.proto == IPPROTO_ICMP)
				f.proto = IPPROTO_ICMPV6;
			ppe_test_fill_rx(io, &f, outer);
			len = io->hlen + f.len + (outer ? VLAN_HLEN : 0);
			padded = io->len > len;
			KUNIT_ASSERT_TRUE(test,
					  ppe_model_edma_rx(io->hw->m,
							    PPE_HOST_RXDESC(ring),
							    io->buf, io->len,
							    &info));
			skb = ppe_test_got(io);
			KUNIT_ASSERT_NOT_NULL_MSG(test, skb, PPE_TEST_FMT,
						  PPE_TEST_ARGS(&f));
			ppe_test_same(io, &f, skb);
			/* What passes a qdisc has a queue of that device then. */
			if (in)
				KUNIT_EXPECT_FALSE(test, skb_rx_queue_recorded(skb));
			else
				KUNIT_EXPECT_EQ(test, skb_get_rx_queue(skb), ring);
			KUNIT_EXPECT_EQ(test, (int)skb->pkt_type, PACKET_OTHERHOST);

			/*
			 * TCP and UDP were checked if the engine says so. The
			 * sum of the rest is there, except where a tag is put
			 * back in or bytes follow the packet.
			 */
			l4 = f.proto == IPPROTO_TCP || f.proto == IPPROTO_UDP;
			summed = CHECKSUM_NONE;
			if (off & 2 || (f.inner && (outer || off & 1)))
				;
			else if (l4 && !info.bad_l4 && !info.bad_l3)
				summed = CHECKSUM_UNNECESSARY;
			else if (!l4 && f.proto && !padded)
				summed = CHECKSUM_COMPLETE;
			KUNIT_ASSERT_EQ_MSG(test, (int)skb->ip_summed, summed,
					    "outer %d off %u bad %d %d "
					    PPE_TEST_FMT, outer, off,
					    info.bad_l3, info.bad_l4,
					    PPE_TEST_ARGS(&f));
			if (summed == CHECKSUM_COMPLETE)
				KUNIT_EXPECT_EQ(test, csum_fold(skb->csum),
						csum_fold(skb_checksum(skb, 0,
								       skb->len,
								       0)));
			sums[summed]++;
			kfree_skb(skb);
		}
	}
	ppe_test_no_more(io);
	if (in)
		ppe_test_rx_in(io, false);
	ppe_test_finish(io);

	/* A frame that the device did not check counts as such, for any reason. */
	for (i = 0; i < PPE_RX_RINGS; i++) {
		const struct ppe_rx_stats *s = &io->port->rx_stats[i];

		KUNIT_EXPECT_EQ(test, s->packets, n / PPE_RX_RINGS);
		KUNIT_EXPECT_GT(test, s->bytes, s->packets * ETH_ZLEN);
		sums[CHECKSUM_NONE] -= s->csum_none;
		sums[CHECKSUM_UNNECESSARY] -= s->csum_ok;
		sums[CHECKSUM_COMPLETE] -= s->csum_sum;
	}
	KUNIT_EXPECT_EQ(test, sums[CHECKSUM_NONE], 0);
	KUNIT_EXPECT_EQ(test, sums[CHECKSUM_UNNECESSARY], 0);
	KUNIT_EXPECT_EQ(test, sums[CHECKSUM_COMPLETE], 0);
}

static void ppe_test_rx_frames(struct kunit *test)
{
	ppe_test_rx_frames_by(test, false);
}

static void ppe_test_in_frames(struct kunit *test)
{
	ppe_test_rx_frames_by(test, true);
}

/* Frames of any length up to the longest, in as many buffers as they need */
static void ppe_test_rx_long(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const unsigned int part = PPE_RX_BUF_LEN - EDMA_PREHEADER;
	const unsigned int lens[] = {
		60, part - 1, part, part + 1, 2 * part - 1, 2 * part,
		2 * part + 1, 4000, 9018, PPE_MAX_FRAME - ETH_FCS_LEN,
	};
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe_rxq *q = &io->hw->ppe->edma->rxq[1];
	struct sk_buff *skb;
	unsigned int i;
	u64 bytes = 0;

	ppe_test_without(io, NETIF_F_GRO);
	for (i = 0; i < 4 * ARRAY_SIZE(lens); i++) {
		struct ppe_test_frame f = {
			.v6 = i & 1, .proto = i & 2 ? IPPROTO_TCP : 253,
			.inner = i % 3 == 1 ? ETH_P_8021Q : 0,
		};

		ppe_test_fill(io, &f);
		f.len = max(lens[i / 4], io->hlen + 6) - io->hlen;
		ppe_test_fill_rx(io, &f, i % 5 == 1);
		KUNIT_ASSERT_TRUE(test, ppe_model_edma_rx(io->hw->m,
							  PPE_HOST_RXDESC(1),
							  io->buf, io->len,
							  &info));
		skb = ppe_test_got(io);
		KUNIT_ASSERT_NOT_NULL(test, skb);
		ppe_test_same(io, &f, skb);
		bytes += io->len - (f.inner ? VLAN_HLEN : 0);
		if (!(f.inner && i % 5 == 1))
			KUNIT_EXPECT_NE_MSG(test, (int)skb->ip_summed, CHECKSUM_NONE,
					    PPE_TEST_FMT, PPE_TEST_ARGS(&f));
		if (skb->ip_summed == CHECKSUM_COMPLETE)
			KUNIT_EXPECT_EQ(test, csum_fold(skb->csum),
					csum_fold(skb_checksum(skb, 0, skb->len,
							       0)));
		kfree_skb(skb);
	}
	KUNIT_EXPECT_EQ(test, io->port->rx_stats[1].packets, i);
	KUNIT_EXPECT_EQ(test, io->port->rx_stats[1].bytes, bytes);
	KUNIT_EXPECT_EQ(test, q->no_frame, 0);

	/* One in more buffers than an skb has fragments for is dropped. */
	for (i = 0; i < 2; i++) {
		struct ppe_test_frame f = {
			.len = part * (MAX_SKB_FRAGS + 1 + i) - ETH_HLEN,
		};

		ppe_test_fill_rx(io, &f, false);
		KUNIT_ASSERT_TRUE(test, ppe_model_edma_rx(io->hw->m,
							  PPE_HOST_RXDESC(1),
							  io->buf, io->len,
							  &info));
		if (i)
			break;
		skb = ppe_test_got(io);
		KUNIT_ASSERT_NOT_NULL(test, skb);
		ppe_test_same(io, &f, skb);
		kfree_skb(skb);
	}
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(q->no_frame) == 1));
	ppe_test_no_more(io);
	ppe_test_finish(io);
}

static void ppe_test_give(struct ppe_test_io *io, unsigned int ring,
			  const struct ppe_model_rx *info, unsigned int len)
{
	struct ppe_test_frame f = { .proto = 253, .len = len };

	ppe_test_fill_rx(io, &f, false);
	KUNIT_ASSERT_TRUE_MSG(io->test,
			      ppe_model_edma_rx(io->hw->m, PPE_HOST_RXDESC(ring),
						io->buf, io->len, info),
			      "%u bytes, buffers %u to %u of ring %u", len,
			      *ppe_model_reg(io->hw->m,
					     EDMA_RXFILL(PPE_HOST_RXFILL(ring)) +
					     EDMA_RXFILL_CONS),
			      *ppe_model_reg(io->hw->m,
					     EDMA_RXFILL(PPE_HOST_RXFILL(ring)) +
					     EDMA_RXFILL_PROD), ring);
}

/* The frame of ppe_test_give() arrived. */
static struct sk_buff *ppe_test_took(struct ppe_test_io *io, unsigned int len)
{
	struct ppe_test_frame f = { .proto = 253, .len = len };
	struct sk_buff *skb = ppe_test_got(io);

	ppe_test_fill_rx(io, &f, false);
	KUNIT_ASSERT_NOT_NULL_MSG(io->test, skb, "%u bytes", len);
	ppe_test_same(io, &f, skb);

	return skb;
}

/* What the switch says about a frame: port, hash and who forwards it */
static void ppe_test_rx_info_by(struct kunit *test, bool in)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct ppe_rxq *q = &io->hw->ppe->edma->rxq[0];
	struct net_device *dev5 = io->dev, *dev1;
	struct ppe_model_rx info = { .port = 5 };
	struct sk_buff *skb;
	unsigned int i;

	dev1 = ppe_test_open(io->hw, 1);
	if (in)
		ppe_test_rx_in(io, true);
	for (i = 0; i < 2; i++) {
		info.port = i ? 1 : 5;
		ppe_test_give(io, 0, &info, 100);
		skb = ppe_test_took(io, 100);
		KUNIT_EXPECT_PTR_EQ(test, skb->dev, i ? dev1 : dev5);
		kfree_skb(skb);
	}

	/* The CPU port, a port without a device, and what is no port */
	info.port = 0;
	ppe_test_give(io, 0, &info, 100);
	info.port = io->hw->ppe->soc->gmacs + 1;
	ppe_test_give(io, 0, &info, 100);
	info.port = 1;
	info.vport = true;
	ppe_test_give(io, 0, &info, 100);
	info.vport = false;
	info.port = PPE_VPORTS + 5;
	ppe_test_give(io, 0, &info, 100);
	/* A number for an interface of another device, which has none */
	info.port = PPE_VPORTS - 1;
	ppe_test_give(io, 0, &info, 100);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(q->no_port) == 5));
	ppe_test_no_more(io);
	info.port = 5;

	/* No sum is taken from a place where no header can be. */
	for (i = 0; i < 5; i++) {
		static const u8 at[][2] = {
			{ 14, 34 }, { 13, 34 }, { 14, 14 }, { 34, 14 }, { 14, 135 },
		};

		info.l3 = at[i][0];
		info.l4 = at[i][1];
		ppe_test_give(io, 0, &info, 100);
		skb = ppe_test_took(io, 100);
		KUNIT_EXPECT_EQ_MSG(test, (int)skb->ip_summed,
				    i ? CHECKSUM_NONE : CHECKSUM_COMPLETE, "%u", i);
		kfree_skb(skb);
	}
	info.l3 = 0;
	info.l4 = 0;

	/* 21 bits of hash, spread over 32. Only two types say what of. */
	for (i = 0; i < 8; i++) {
		info.hash = 0x15a5a5 >> i;
		info.hash_type = i;
		ppe_test_give(io, 0, &info, 100);
		skb = ppe_test_took(io, 100);
		KUNIT_EXPECT_EQ(test, skb->hash,
				i == 1 || i == 2 ? info.hash * GOLDEN_RATIO_32 :
						   0);
		KUNIT_EXPECT_EQ(test, (int)skb->l4_hash, i == 1);
		kfree_skb(skb);
	}
	/* One that names a flow, but is not for the router, is as it came. */
	info.cpu_code = 4;
	info.hash_type = 7;
	for (i = 0; i < 3; i++) {
		static const u32 entries[] = { 0, 4095, 0x1fffff };

		info.hash = entries[i];
		ppe_test_give(io, 0, &info, 100);
		kfree_skb(ppe_test_took(io, 100));
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(q->no_flow), 0);
	ppe_test_no_more(io);
	info.cpu_code = 0;

	ppe_test_without(io, NETIF_F_RXHASH);
	info.hash_type = 1;
	ppe_test_give(io, 0, &info, 100);
	skb = ppe_test_took(io, 100);
	KUNIT_EXPECT_EQ(test, skb->hash, 0);
	kfree_skb(skb);

	ppe_test_no_more(io);
	ppe_test_close(dev1);
	if (in)
		ppe_test_rx_in(io, false);
	ppe_test_finish(io);
}

static void ppe_test_rx_info(struct kunit *test)
{
	ppe_test_rx_info_by(test, false);
}

static void ppe_test_in_info(struct kunit *test)
{
	ppe_test_rx_info_by(test, true);
}

/*
 * What the bridge need not forward again. Codes of the public fal_sec.h: 170 is
 * a station that moved, 173 the host's copy of a group, 97 a frame that was
 * handed over by the rule for its type.
 */
static void ppe_test_rx_marked_by(struct kunit *test, bool in)
{
	static const u8 codes[] = { 0, 97, 169, 170, 171, 172, 173, 174, 253 };
	static const u8 first[] = { 0x02, 0x01, 0xff };
	/* Without a bridge there is nothing else to say. */
	static const u8 bridged[] = {
		0, PPE_BRIDGED, PPE_BRIDGED | PPE_BRIDGED_NO_STAG,
		PPE_BRIDGED | PPE_BRIDGED_NO_GROUP,
		PPE_BRIDGED | PPE_BRIDGED_NO_STAG | PPE_BRIDGED_NO_GROUP,
	};
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct ppe_model_rx info = { .port = 5 };
	const struct ppe_test_frame f = { .proto = 253, .len = 100 };
	unsigned int bits, c, i, k, stag;
	struct sk_buff *skb;
	bool want;

	if (in)
		ppe_test_rx_in(io, true);
	for (i = 0; i < ARRAY_SIZE(bridged) * 2 * ARRAY_SIZE(first) *
			ARRAY_SIZE(codes); i++) {
		bits = bridged[i % ARRAY_SIZE(bridged)];
		k = i / ARRAY_SIZE(bridged);
		stag = k % 2;
		k /= 2;
		c = k / ARRAY_SIZE(first);
		k %= ARRAY_SIZE(first);
		io->port->bridged = bits;
		info.cpu_code = codes[c];
		ppe_test_fill_rx(io, &f, stag);
		if (first[k] == 0xff)
			eth_broadcast_addr(io->buf);
		else
			io->buf[0] = first[k];
		KUNIT_ASSERT_TRUE(test, ppe_model_edma_rx(io->hw->m, PPE_HOST_RXDESC(0),
							  io->buf, io->len, &info));
		skb = ppe_test_got(io);
		KUNIT_ASSERT_NOT_NULL(test, skb);

		switch (codes[c]) {
		case 0:
			/* Groups that nobody joined are left to the bridge. */
			want = !(bits & PPE_BRIDGED_NO_GROUP && first[k] == 0x01);
			break;
		case 170:
		case 173:
			want = true;
			break;
		default:
			want = false;
		}
		want &= bits & PPE_BRIDGED && !(bits & PPE_BRIDGED_NO_STAG && stag);
		KUNIT_EXPECT_EQ_MSG(test, (int)skb->offload_fwd_mark, want,
				    "bits %#x code %u S-tag %u to %02x", bits,
				    codes[c], stag, first[k]);
		kfree_skb(skb);
	}
	io->port->bridged = 0;
	ppe_test_no_more(io);
	if (in)
		ppe_test_rx_in(io, false);
	ppe_test_finish(io);
}

static void ppe_test_rx_marked(struct kunit *test)
{
	ppe_test_rx_marked_by(test, false);
}

static void ppe_test_in_marked(struct kunit *test)
{
	ppe_test_rx_marked_by(test, true);
}

/* The segments of a TCP stream become one packet again. */
static void ppe_test_rx_gro_by(struct kunit *test, bool in)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = {
		.port = 5, .hash = 0x12345, .hash_type = 1,
	};
	struct sk_buff_head segs, again;
	struct sk_buff *skb, *want;
	unsigned int i;

	if (in)
		ppe_test_rx_in(io, true);
	for (i = 0; i < 8; i++) {
		struct ppe_test_frame f = {
			.v6 = i & 1, .proto = IPPROTO_TCP, .csum = true,
			.inner = i & 2 ? ETH_P_8021Q : 0, .len = 10 * 1448 - 9, .gso = 1448,
			.head = UINT_MAX, .opts = 12,
		};
		unsigned int hlen;

		ppe_test_without(io, i & 4 ? NETIF_F_HW_VLAN_CTAG_RX : 0);
		ppe_test_fill(io, &f);
		ppe_test_soft(io, ppe_test_skb(io, &f, true), &segs);
		KUNIT_ASSERT_EQ(test, skb_queue_len(&segs), 10);
		io->hw->m->edma.mute = true;
		skb_queue_walk(&segs, skb)
			KUNIT_ASSERT_TRUE(test,
					  ppe_model_edma_rx(io->hw->m,
							    PPE_HOST_RXDESC(2),
							    skb->data, skb->len,
							    &info));
		ppe_model_edma_run(io->hw->m);

		skb = ppe_test_got(io);
		KUNIT_ASSERT_NOT_NULL(test, skb);
		KUNIT_EXPECT_EQ_MSG(test, skb_shinfo(skb)->gso_segs, 10,
				    PPE_TEST_FMT, PPE_TEST_ARGS(&f));
		KUNIT_EXPECT_EQ(test, skb_shinfo(skb)->gso_size, 1448);

		/* Cut again it is what came. */
		hlen = skb->data - skb_mac_header(skb);
		skb_push(skb, hlen);
		ppe_test_soft(io, skb, &again);
		while ((want = __skb_dequeue(&segs))) {
			skb = __skb_dequeue(&again);
			KUNIT_ASSERT_NOT_NULL(test, skb);
			KUNIT_ASSERT_EQ(test, skb->len, want->len);
			KUNIT_ASSERT_EQ(test,
					ppe_test_differs(skb->data, want->data,
							 want->len), want->len);
			kfree_skb(skb);
			kfree_skb(want);
		}
		ppe_test_no_more(io);
	}
	if (in)
		ppe_test_rx_in(io, false);
	ppe_test_finish(io);
}

static void ppe_test_rx_gro(struct kunit *test)
{
	ppe_test_rx_gro_by(test, false);
}

static void ppe_test_in_gro(struct kunit *test)
{
	ppe_test_rx_gro_by(test, true);
}

/* More frames than the ring has buffers. Those that fit arrive, in order. */
static void ppe_test_rx_overflow(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe_rxq *q = &io->hw->ppe->edma->rxq[3];
	struct ppe_test_frame f = { .proto = 253 };
	unsigned int i, n, round;

	for (round = 0; round < 3; round++) {
		io->hw->m->edma.mute = true;
		for (n = 0; n <= q->ring.size; n++) {
			f.len = 50 + n;
			ppe_test_fill_rx(io, &f, false);
			if (!ppe_model_edma_rx(io->hw->m, PPE_HOST_RXDESC(3),
					       io->buf, io->len, &info))
				break;
		}
		KUNIT_EXPECT_EQ(test, n, q->ring.size - 1);
		ppe_model_edma_run(io->hw->m);
		for (i = 0; i < n; i++)
			kfree_skb(ppe_test_took(io, 50 + i));
		ppe_test_no_more(io);
	}
	ppe_test_finish(io);
}

/* No memory for buffers, or for an skb. It goes on when there is some. */
static void ppe_test_rx_memory(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe_rxq *q = &io->hw->ppe->edma->rxq[0];
	struct ppe_test_frame f = { .proto = 253, .len = 100 };
	struct ppe_test_fail fail;
	unsigned int i, n;
	u64 lost;

	/* The stack keeps what it got, so no page comes back. */
	ppe_test_fail_start(test, &fail, PPE_TEST_PAGE, true, 0, UINT_MAX);
	ppe_test_fill_rx(io, &f, false);
	for (n = 0; n < 4 * q->ring.size; n++)
		if (!ppe_model_edma_rx(io->hw->m, PPE_HOST_RXDESC(0), io->buf,
				       io->len, &info))
			break;
	KUNIT_EXPECT_GE(test, n, q->ring.size - 1);
	KUNIT_EXPECT_LT(test, n, 4 * q->ring.size);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(q->no_buf)));
	KUNIT_EXPECT_GT(test, ppe_test_fail_stop(&fail), 0);
	/* An skb may have needed a page too. */
	KUNIT_EXPECT_TRUE(test,
			  ppe_test_wait(READ_ONCE(q->no_skb) +
					skb_queue_len(&io->hw->in) == n));

	/* No frame arrives and no interrupt comes, only the timer. */
	KUNIT_EXPECT_TRUE(test,
			  ppe_test_wait(ppe_rd(io->hw->ppe,
					       EDMA_RXFILL(q->fill_id) +
					       EDMA_RXFILL_PROD) ==
					((ppe_rd(io->hw->ppe,
						 EDMA_RXFILL(q->fill_id) +
						 EDMA_RXFILL_CONS) - 1) &
					 (q->ring.size - 1))));
	skb_queue_purge(&io->hw->in);
	ppe_test_give(io, 0, &info, 200);
	kfree_skb(ppe_test_took(io, 200));

	/* A few skbs are in stock. The frames without one are counted. */
	lost = q->no_skb;
	ppe_test_fail_start(test, &fail, PPE_TEST_SLAB, true, 0, UINT_MAX);
	io->hw->m->edma.mute = true;
	for (i = 0; i < 200; i++)
		KUNIT_ASSERT_TRUE(test, ppe_model_edma_rx(io->hw->m,
							  PPE_HOST_RXDESC(0),
							  io->buf, io->len,
							  &info));
	ppe_model_edma_run(io->hw->m);
	KUNIT_EXPECT_TRUE(test,
			  ppe_test_wait(READ_ONCE(q->no_skb) - lost +
					skb_queue_len(&io->hw->in) == 200));
	KUNIT_EXPECT_GT(test, ppe_test_fail_stop(&fail), 0);
	KUNIT_EXPECT_GT(test, q->no_skb, lost);
	skb_queue_purge(&io->hw->in);
	ppe_test_give(io, 0, &info, 300);
	kfree_skb(ppe_test_took(io, 300));
	ppe_test_no_more(io);
	ppe_test_finish(io);
}

/*
 * The engine returns buffers in another order than it got them. Nothing is lost,
 * and the ring is never filled up to where the engine is.
 */
static void ppe_test_rx_order(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe_rxq *q = &io->hw->ppe->edma->rxq[0];
	struct ppe_model *m = io->hw->m;
	unsigned int i, half, n = 0;

	KUNIT_ASSERT_EQ(test, ppe_edma_restart(io->hw->ppe, 256, 512), 0);
	ppe_test_no_limit(io);
	half = q->ring.size / 2;

	/*
	 * Every other pair the wrong way round, then the pairs in between, one of
	 * which is the last slot and the first.
	 */
	for (i = 0; i <= 2 * q->ring.size; i++, n++) {
		m->edma.swap = i != q->ring.size && (i > q->ring.size) == i % 2;
		ppe_test_give(io, 0, &info, 60 + n % 1000);
		kfree_skb(ppe_test_took(io, 60 + n % 1000));
	}

	/* Two swaps in a row: the first of three comes last. */
	for (i = 0; i < 2 * q->ring.size; i++, n++) {
		m->edma.swap = i % 3 < 2;
		ppe_test_give(io, 0, &info, 60 + n % 1000);
		kfree_skb(ppe_test_took(io, 60 + n % 1000));
	}
	m->edma.swap = false;
	ppe_test_give(io, 0, &info, 100);
	kfree_skb(ppe_test_took(io, 100));

	/* One comes back after half a ring of later ones. */
	for (i = 0; i <= half; i++, n++) {
		m->edma.swap = i < half;
		ppe_test_give(io, 0, &info, 60 + n % 1000);
		kfree_skb(ppe_test_took(io, 60 + n % 1000));
	}
	ppe_test_hw_sync(io->hw);
	KUNIT_EXPECT_EQ(test, q->lost_buf, 0);
	KUNIT_EXPECT_EQ(test, q->bad_buf, 0);
	KUNIT_EXPECT_EQ(test, q->slot, (q->prod + 1) % q->ring.size);

	/* One never does. It is given up with the next frame after that. */
	m->edma.skip = 1;
	for (i = 1; i <= half; i++, n++) {
		ppe_test_give(io, 0, &info, 60 + n % 1000);
		kfree_skb(ppe_test_took(io, 60 + n % 1000));
		ppe_test_hw_sync(io->hw);
		KUNIT_ASSERT_EQ_MSG(test, q->lost_buf, 0, "after %u", i);
	}
	ppe_test_give(io, 0, &info, 100);
	kfree_skb(ppe_test_took(io, 100));
	ppe_test_hw_sync(io->hw);
	KUNIT_EXPECT_EQ(test, q->lost_buf, 1);
	KUNIT_EXPECT_EQ(test, q->slot, (q->prod + 1) % q->ring.size);

	/* An address that comes twice is no buffer the second time. */
	ppe_test_give(io, 0, &info, 100);
	kfree_skb(ppe_test_took(io, 100));
	ppe_model_edma_rx_again(m, PPE_HOST_RXDESC(0));
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(q->bad_buf) == 1));

	for (i = 0; i < 2 * q->ring.size; i++, n++) {
		ppe_test_give(io, 0, &info, 60 + n % 1000);
		kfree_skb(ppe_test_took(io, 60 + n % 1000));
	}
	KUNIT_EXPECT_EQ(test, q->lost_buf, 1);
	KUNIT_EXPECT_EQ(test, q->bad_buf, 1);
	ppe_test_no_more(io);
	ppe_test_finish(io);
}

/*
 * Buffers that come back with an address that is none, or never. Frames after
 * them arrive, for longer than the ring takes once around.
 */
static void ppe_test_rx_buffers(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe_rxq *q = &io->hw->ppe->edma->rxq[0];
	struct ppe_model *m = io->hw->m;
	unsigned int i, n;

	/* Of a frame in three buffers each one once is not to be found. */
	for (i = 1; i <= 3; i++) {
		m->edma.wrong = i;
		ppe_test_give(io, 0, &info, 4500);
		KUNIT_EXPECT_TRUE(test,
				  ppe_test_wait(READ_ONCE(q->bad_buf) == i));
		ppe_test_no_more(io);
		KUNIT_EXPECT_EQ(test, q->no_frame, i);
		ppe_test_give(io, 0, &info, 100);
		kfree_skb(ppe_test_took(io, 100));
	}
	m->edma.wrong = 1;
	ppe_test_give(io, 0, &info, 100);
	KUNIT_EXPECT_TRUE(test,
			  ppe_test_wait(READ_ONCE(q->bad_buf) == 4));
	ppe_test_no_more(io);

	m->edma.skip = 3;
	for (n = 0; n < 2 * q->ring.size; n++) {
		ppe_test_give(io, 0, &info, 60 + n);
		kfree_skb(ppe_test_took(io, 60 + n));
	}
	ppe_test_no_more(io);
	/* Those that came back with a wrong address did not come back. */
	KUNIT_EXPECT_EQ(test, q->lost_buf, 4 + 3);
	KUNIT_EXPECT_EQ(test, q->bad_buf, 4);
	ppe_test_finish(io);
}

/* The engine */

/* A reset in the middle of a frame leaves nothing of it. */
static void ppe_test_restart_frame(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe *ppe = io->hw->ppe;
	struct ppe_rxq *q = &ppe->edma->rxq[0];
	unsigned int i;

	for (i = 1; i <= 3; i++) {
		io->hw->m->edma.wrong = i == 3 ? 2 : 0;
		io->hw->m->edma.cut = min(i, 2);
		ppe_test_give(io, 0, &info, 5000);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(q->skb)));
		KUNIT_EXPECT_EQ(test, ppe_edma_restart(ppe, 256, 512), 0);
		ppe_test_no_limit(io);
		KUNIT_EXPECT_NULL(test, q->skb);
		ppe_test_give(io, 0, &info, 5000);
		kfree_skb(ppe_test_took(io, 5000));
		ppe_test_no_more(io);
	}
	ppe_test_finish(io);
}

/* The engine was started once more after @resets times. */
static bool ppe_test_recovered(struct ppe_test_io *io, unsigned int resets)
{
	return ppe_test_wait(READ_ONCE(io->hw->m->edma.resets) > resets &&
			     !READ_ONCE(io->hw->ppe->edma->dead));
}

/*
 * An engine that takes or gives nothing any more is reset, by itself if it has said so.
 * Frames that it held then are given back.
 */
static void ppe_test_restart_stuck(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe_test_frame f = { .proto = 253, .len = 500 };
	struct ppe *ppe = io->hw->ppe;
	struct ppe_model *m = io->hw->m;
	unsigned int i, j, resets;

	for (i = 1; i <= 3; i++) {
		bool no_tx = i & 1, no_rx = i & 2;

		resets = m->edma.resets;
		m->edma.no_tx = no_tx;
		m->edma.no_rx = no_rx;
		/* It is not started again before the lock is free. */
		rtnl_lock();
		if (no_rx) {
			ppe_model_edma_error(m, BIT(3));
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(ppe->edma->dead)));
		}
		for (j = 0; j < 3; j++) {
			ppe_test_send(io, ppe_test_small(io, j), 0);
			if (!no_tx)
				ppe_test_small_sent(io, j, 0);
		}
		KUNIT_EXPECT_NULL(test, ppe_test_sent(io));
		ppe_test_fill_rx(io, &f, false);
		KUNIT_EXPECT_EQ(test, ppe_model_edma_rx(m, PPE_HOST_RXDESC(0),
							io->buf, io->len, &info),
				!no_rx);
		if (!no_rx)
			kfree_skb(ppe_test_took(io, f.len));
		KUNIT_EXPECT_EQ(test, m->edma.resets, resets);
		rtnl_unlock();

		if (no_rx)
			KUNIT_EXPECT_TRUE(test, ppe_test_recovered(io, resets));
		else
			KUNIT_ASSERT_EQ(test, ppe_edma_restart(ppe, 256, 512), 0);
		KUNIT_EXPECT_EQ(test, m->edma.resets, resets + PPE_TEST_RESTART);
		ppe_test_no_limit(io);
		ppe_test_settle(io);
		ppe_test_send(io, ppe_test_small(io, i), 0);
		ppe_test_small_sent(io, i, 0);
		ppe_test_give(io, 0, &info, f.len);
		kfree_skb(ppe_test_took(io, f.len));
		ppe_test_settle(io);
		KUNIT_EXPECT_EQ(test, ppe->edma->misc[3], i - 1);
	}
	ppe_test_no_more(io);
	ppe_test_finish(io);
}

/*
 * The causes of nss-dp, edma_regs.h. After an error of the bus or of a length the engine
 * does not go on, seen on an IPQ8074. A memory that is full has room again later.
 */
static void ppe_test_engine_errors(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	bool first = io->hw->soc == &ppe_soc_ipq8074;
	const u16 known = first ? 0x1ff : 0xff;
	const u16 stops = BIT(0) | BIT(1) | BIT(3) | BIT(6) | (first ? BIT(7) | BIT(8) : 0);
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe_model *m = io->hw->m;
	struct ppe_edma *e = io->hw->ppe->edma;
	unsigned int i, resets;

	for (i = 0; i < 16; i++) {
		resets = m->edma.resets;
		if (stops & BIT(i))
			m->edma.no_rx = true;
		ppe_model_edma_error(m, BIT(i));
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_wait(READ_ONCE(e->misc[i])),
				    !!(known & BIT(i)), "cause %u", i);
		if (stops & BIT(i)) {
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_recovered(io, resets), "cause %u", i);
			ppe_test_no_limit(io);
		} else {
			/* It stays, and is told of once. */
			ppe_model_edma_error(m, BIT(i));
			ppe_test_hw_sync(io->hw);
			KUNIT_EXPECT_FALSE(test, READ_ONCE(e->dead));
			KUNIT_EXPECT_EQ_MSG(test, m->edma.resets, resets, "cause %u", i);
		}
		KUNIT_EXPECT_EQ_MSG(test, e->misc[i], !!(known & BIT(i)), "cause %u", i);
		ppe_test_send(io, ppe_test_small(io, i), 0);
		ppe_test_small_sent(io, i, 0);
		ppe_test_give(io, 0, &info, 100 + i);
		kfree_skb(ppe_test_took(io, 100 + i));
	}
	ppe_test_no_more(io);
	ppe_test_finish(io);
}

/* The engine fails and comes back while frames go both ways. */
static void ppe_test_engine_breaks(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe_test_frame f = { .proto = 253 };
	struct ppe *ppe = io->hw->ppe;
	struct ppe_model *m = io->hw->m;
	unsigned int i, j, resets;
	struct ppe_test_sender *s;

	KUNIT_ASSERT_EQ(test, ppe_edma_restart(ppe, 256, 512), 0);
	m->edma.may_break = true;
	s = ppe_test_senders(io);
	for (i = 0; i < 12; i++) {
		resets = m->edma.resets;
		KUNIT_ASSERT_EQ(test, ppe_edma_break(ppe), 0);
		/* It gets there when it has used all buffers before. */
		for (j = 0; j < 4 * 256 && READ_ONCE(m->edma.resets) == resets; j++) {
			f.len = 60 + j;
			ppe_test_fill_rx(io, &f, false);
			if (!ppe_model_edma_rx(m, PPE_HOST_RXDESC(0), io->buf, io->len, &info))
				usleep_range(50, 100);
		}
		KUNIT_EXPECT_GT(test, j, 200);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_recovered(io, resets), "turn %u", i);
		KUNIT_EXPECT_EQ(test, m->edma.resets, resets + PPE_TEST_RESTART);
		ppe_test_order_none(io);
	}
	ppe_test_senders_stop(s);
	KUNIT_EXPECT_EQ(test, ppe->edma->misc[3], i);
	ppe_test_no_limit(io);
	ppe_test_settle(io);
	while (skb_queue_len(&io->hw->in))
		kfree_skb(skb_dequeue(&io->hw->in));
	ppe_test_order_none(io);

	for (i = 0; i < 300; i++) {
		ppe_test_give(io, 0, &info, 60 + i);
		kfree_skb(ppe_test_took(io, 60 + i));
	}
	ppe_test_no_more(io);
	ppe_test_finish(io);

	/* Without a port the engine is off: nothing breaks and nothing comes back. */
	resets = m->edma.resets;
	KUNIT_EXPECT_EQ(test, ppe_edma_break(ppe), -ENETDOWN);
	rtnl_lock();
	ppe_edma_recover(ppe);
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, m->edma.resets, resets);
}

/* Resets and other sizes while frames go both ways on every queue and ring */
static void ppe_test_restart_traffic(struct kunit *test)
{
	static const u16 sizes[] = { 256, 512, 1024, 4096 };
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe_test_sender *s;
	struct ppe *ppe = io->hw->ppe;
	struct ppe_test_frame f = { .proto = 253 };
	unsigned int i, j, n = 0;
	struct sk_buff *skb;

	s = ppe_test_senders(io);
	for (i = 0; i < 32; i++) {
		u16 rx = sizes[i % 4], tx = sizes[i / 4 % 4];

		for (j = 0; j < 40; j++, n++) {
			f.len = 60 + n % 1000;
			ppe_test_fill_rx(io, &f, false);
			KUNIT_ASSERT_TRUE(test, ppe_model_edma_rx(io->hw->m,
								  PPE_HOST_RXDESC(j % 4),
								  io->buf, io->len,
								  &info));
		}
		KUNIT_ASSERT_EQ(test, ppe_edma_restart(ppe, rx, tx), 0);
		KUNIT_EXPECT_EQ(test, ppe->edma->rx_size, rx);
		KUNIT_EXPECT_EQ(test, ppe->edma->tx_size, tx);
		for (j = 0; j < PPE_RX_RINGS; j++)
			KUNIT_EXPECT_EQ(test, ppe->edma->rxq[j].ring.size, rx);
		KUNIT_EXPECT_EQ(test, ppe_test_txq(io, 0)->ring.size, tx);
		ppe_test_order_so_far(io, s);
		usleep_range(500, 1000);
	}
	ppe_test_senders_stop(s);
	ppe_test_no_limit(io);
	ppe_test_settle(io);
	ppe_test_order(io, s);

	/* The engine was stopped only when the host had taken all. */
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(skb_queue_len(&io->hw->in) == n));
	while ((skb = skb_dequeue(&io->hw->in)))
		kfree_skb(skb);
	ppe_test_finish(io);
}

/* Frames that wait for the test at most: each keeps a page. */
/* The switch has frames for a ring all the time. */
struct ppe_test_source {
	struct ppe_test_io *io;
	struct task_struct *task;
	unsigned int ring;
	unsigned int n;
	u8 *data;
};

static int ppe_test_source(void *data)
{
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe_test_source *s = data;
	__be32 mark[2] = { htonl(s->ring) };

	while (!kthread_should_stop()) {
		if (skb_queue_len_lockless(&s->io->hw->in) > PPE_TEST_LOAD_KEPT) {
			usleep_range(1000, 2000);
			continue;
		}
		mark[1] = htonl(s->n);
		memcpy(s->data + s->io->len - sizeof(mark), mark, sizeof(mark));
		if (ppe_model_edma_rx(s->io->hw->m, PPE_HOST_RXDESC(s->ring),
				      s->data, s->io->len, &info))
			s->n++;
		usleep_range(20, 50);
	}

	return 0;
}

/* Take what has arrived: of each ring in the order it was sent. */
static unsigned int ppe_test_sources_got(struct ppe_test_io *io, unsigned int *next)
{
	struct kunit *test = io->test;
	struct sk_buff *skb;
	unsigned int n = 0;
	__be32 mark[2];
	u32 ring;

	while ((skb = skb_dequeue(&io->hw->in))) {
		KUNIT_ASSERT_EQ(test, skb_copy_bits(skb, skb->len - sizeof(mark),
						    mark, sizeof(mark)), 0);
		ring = ntohl(mark[0]);
		KUNIT_ASSERT_LT(test, ring, PPE_RX_RINGS);
		KUNIT_ASSERT_EQ_MSG(test, ntohl(mark[1]), next[ring], "ring %u", ring);
		next[ring]++;
		kfree_skb(skb);
		n++;
	}

	return n;
}

static void ppe_test_sources_stop(void *data)
{
	struct ppe_test_source *s = data;
	unsigned int i;

	for (i = 0; i < PPE_RX_RINGS; i++)
		if (!IS_ERR_OR_NULL(s[i].task)) {
			kthread_stop(s[i].task);
			s[i].task = NULL;
		}
}

/*
 * The engine is set up anew while the switch and the stack go on. What the
 * switch handed over arrives, once and in order, and so does what was sent.
 */
static void ppe_test_restart_load(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	unsigned int next[PPE_RX_RINGS] = {}, i, n = 0, got = 0;
	struct ppe_test_frame f = { .proto = 253, .len = 200 };
	struct ppe_test_source *in;
	struct ppe_test_sender *out;

	in = kunit_kcalloc(test, PPE_RX_RINGS, sizeof(*in), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, in);
	ppe_test_at_end(io->hw, ppe_test_sources_stop, in);
	ppe_test_fill_rx(io, &f, false);

	/* No queue that leads to a ring of the host stays open. */
	ppe_host_serve(io->hw->ppe, false);
	for (i = 0; i < PPE_RX_RINGS; i++)
		KUNIT_EXPECT_FALSE_MSG(test,
				       ppe_model_served(io->hw->m,
							PPE_HOST_RXDESC(i)),
				       "ring %u", i);
	ppe_host_serve(io->hw->ppe, true);

	out = ppe_test_senders(io);
	for (i = 0; i < PPE_RX_RINGS; i++) {
		in[i].io = io;
		in[i].ring = i;
		in[i].data = kunit_kmalloc(test, io->len, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, in[i].data);
		memcpy(in[i].data, io->buf, io->len);
		in[i].task = kthread_run(ppe_test_source, &in[i], "ppe-test-in/%u",
					 i);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, in[i].task);
	}

	for (i = 0; i < 64; i++) {
		usleep_range(1000 * (i % 4), 1000 * (i % 4) + 200);
		KUNIT_ASSERT_EQ(test, ppe_edma_restart(io->hw->ppe, 256 << i % 3,
						       512 << i % 2), 0);
		got += ppe_test_sources_got(io, next);
		ppe_test_order_so_far(io, out);
	}
	ppe_test_sources_stop(in);
	ppe_test_senders_stop(out);
	ppe_test_no_limit(io);
	ppe_test_settle(io);
	ppe_test_order(io, out);

	for (i = 0; i < PPE_RX_RINGS; i++) {
		KUNIT_EXPECT_GT(test, in[i].n, 64);
		n += in[i].n;
	}
	KUNIT_EXPECT_TRUE_MSG(test,
			      ppe_test_wait(got + skb_queue_len(&io->hw->in) >= n),
			      "%u of %u arrived", got + skb_queue_len(&io->hw->in), n);
	for (i = 0; i < PPE_RX_RINGS; i++) {
		const struct ppe_rxq *q = &io->hw->ppe->edma->rxq[i];

		KUNIT_EXPECT_EQ_MSG(test, q->no_skb + q->no_port + q->no_frame +
					  q->lost_buf + q->bad_buf, 0,
				    "ring %u: skb %llu port %llu frame %llu lost %llu bad %llu",
				    i, q->no_skb, q->no_port, q->no_frame,
				    q->lost_buf, q->bad_buf);
	}
	ppe_test_sources_got(io, next);
	for (i = 0; i < PPE_RX_RINGS; i++)
		KUNIT_EXPECT_EQ(test, next[i], in[i].n);
	ppe_test_finish(io);
}

/* What the rings get while their moderation and the table of the hash change */
struct ppe_test_tuned {
	struct ppe_test_io *io;
	struct task_struct *task[PPE_RX_RINGS];
	u8 *data;
	/* Frames of each hash, and those that come when a poll of a ring has looked */
	atomic_t given[2 * PPE_RX_RINGS];
	unsigned int got[2 * PPE_RX_RINGS];
	u64 marks[2 * PPE_RX_RINGS];
	atomic_t late;
	unsigned int hold;
	unsigned int burst;
};

/* Only one context gives frames of source @src. The switch may have to keep one. */
static bool ppe_test_tuned_give(struct ppe_test_tuned *c, unsigned int ring,
				unsigned int src, u8 *data)
{
	const struct ppe_model_rx info = { .port = 5 };
	__be32 mark[2] = { htonl(src), htonl(atomic_read(&c->given[src])) };

	memcpy(data + c->io->len - sizeof(mark), mark, sizeof(mark));
	if (!ppe_model_edma_rx(c->io->hw->m, ring, data, c->io->len, &info))
		return false;
	atomic_inc(&c->given[src]);

	return true;
}

/* A frame comes right after a poll has looked, and the poll takes its time. */
static bool ppe_test_tuned_peek(void *arg, u32 reg, u32 *val)
{
	struct ppe_test_tuned *c = arg;
	unsigned int i;

	if (!in_serving_softirq())
		return false;
	for (i = 0; i < PPE_RX_RINGS; i++) {
		if (reg != EDMA_RXDESC(PPE_HOST_RXDESC(i)) + EDMA_RXDESC_PROD ||
		    atomic_dec_if_positive(&c->late) < 0)
			continue;
		*val = READ_ONCE(*ppe_model_reg(c->io->hw->m, reg));
		ppe_test_tuned_give(c, PPE_HOST_RXDESC(i), PPE_RX_RINGS + i,
				    c->data + (PPE_RX_RINGS + i) * SZ_2K);
		udelay(READ_ONCE(c->hold));
		return true;
	}

	return false;
}

static int ppe_test_tuned_source(void *data)
{
	struct ppe_test_tuned *c = data;
	struct ppe_model *m = c->io->hw->m;
	unsigned int src = 0, n;

	while (c->task[src] != current && !kthread_should_stop())
		if (++src == PPE_RX_RINGS)
			src = 0;

	while (!kthread_should_stop()) {
		/* The hash is the number of the source. Some bursts fill a ring. */
		unsigned int burst = READ_ONCE(c->burst);

		if (skb_queue_len_lockless(&c->io->hw->in) > PPE_TEST_LOAD_KEPT) {
			usleep_range(1000, 2000);
			continue;
		}

		for (n = burst; n; n--) {
			unsigned int queue = ppe_model_queue_of(m, PPE_PORT_CPU, 0, src);

			if (!ppe_test_tuned_give(c, ppe_model_ring_of(m, queue), src,
						 c->data + src * SZ_2K))
				break;
		}
		usleep_range(20 * min(burst, 50), 60 * min(burst, 50));
	}

	return 0;
}

static void ppe_test_tuned_stop(void *data)
{
	struct ppe_test_tuned *c = data;
	unsigned int i;

	for (i = 0; i < PPE_RX_RINGS; i++)
		if (!IS_ERR_OR_NULL(c->task[i])) {
			kthread_stop(c->task[i]);
			c->task[i] = NULL;
		}
	WRITE_ONCE(c->io->hw->m->peek, NULL);
	synchronize_net();
}

static void ppe_test_tuned_take(struct ppe_test_tuned *c)
{
	unsigned int n = skb_queue_len(&c->io->hw->in);
	struct sk_buff *skb;
	__be32 mark[2];

	/* No more than those, for there may always be new ones. */
	while (n-- && (skb = skb_dequeue(&c->io->hw->in))) {
		KUNIT_ASSERT_EQ(c->io->test, skb_copy_bits(skb, skb->len - sizeof(mark),
							   mark, sizeof(mark)), 0);
		KUNIT_ASSERT_LT(c->io->test, ntohl(mark[0]), ARRAY_SIZE(c->got));
		c->got[ntohl(mark[0])]++;
		c->marks[ntohl(mark[0])] += ntohl(mark[1]);
		kfree_skb(skb);
	}
}

static bool ppe_test_tuned_all(struct ppe_test_tuned *c, const unsigned int *want)
{
	unsigned int i;

	ppe_test_tuned_take(c);
	for (i = 0; i < ARRAY_SIZE(c->got); i++)
		if (c->got[i] < want[i])
			return false;

	return true;
}

/* All that the rings have been given by now arrives. */
static void ppe_test_tuned_served(struct ppe_test_tuned *c, const char *what)
{
	unsigned int want[ARRAY_SIZE(c->got)], i;
	struct ppe *ppe = c->io->hw->ppe;

	for (i = 0; i < ARRAY_SIZE(want); i++)
		want[i] = atomic_read(&c->given[i]);
	if (ppe_test_wait(ppe_test_tuned_all(c, want)))
		return;

	for (i = 0; i < PPE_RX_RINGS; i++) {
		const struct ppe_rxq *q = &ppe->edma->rxq[i];

		kunit_err(c->io->test,
			  "ring %u: %u of %u and %u of %u, prod %u cons %u, mask %u time %u more than %u, napi %lx",
			  i, c->got[i], want[i], c->got[PPE_RX_RINGS + i],
			  want[PPE_RX_RINGS + i],
			  ppe_rd(ppe, EDMA_RXDESC(q->desc_id) + EDMA_RXDESC_PROD),
			  ppe_rd(ppe, EDMA_RXDESC(q->desc_id) + EDMA_RXDESC_CONS),
			  ppe_rd(ppe, EDMA_RXDESC_INT(q->desc_id) + EDMA_INT_MASK),
			  ppe_rd(ppe, EDMA_RXDESC_INT(q->desc_id) + EDMA_INT_TIMER),
			  ppe_rd(ppe, EDMA_RXDESC(q->desc_id) + EDMA_RXDESC_UGT),
			  READ_ONCE(q->napi.state));
	}
	KUNIT_FAIL_AND_ABORT(c->io->test, "a ring is not served after %s", what);
}

/* As ethtool -X does it, for all rings or for the first @rings of them */
static void ppe_test_tuned_table(struct ppe_test_tuned *c, unsigned int rings)
{
	struct ethtool_rxfh_param p = {};
	u32 *indir = kunit_kmalloc_array(c->io->test, PPE_RX_TABLE, sizeof(u32), GFP_KERNEL);
	struct netlink_ext_ack ack = {};
	unsigned int i;
	int ret;

	KUNIT_ASSERT_NOT_NULL(c->io->test, indir);
	for (i = 0; i < PPE_RX_TABLE; i++)
		indir[i] = i % rings;
	p.indir = indir;
	rtnl_lock();
	ret = c->io->dev->ethtool_ops->set_rxfh(c->io->dev, &p, &ack);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(c->io->test, ret, 0);
	kunit_kfree(c->io->test, indir);
}

/* As ethtool -C does it: what is not named stays as it is. */
static void ppe_test_tuned_coalesce(struct ppe_test_tuned *c, bool adaptive,
				    unsigned int usecs, unsigned int frames)
{
	const struct ethtool_ops *ops = c->io->dev->ethtool_ops;
	struct netlink_ext_ack ack = {};
	struct ethtool_coalesce ec = {};
	int ret;

	rtnl_lock();
	ops->get_coalesce(c->io->dev, &ec, NULL, &ack);
	ec.use_adaptive_rx_coalesce = adaptive;
	if (usecs) {
		ec.rx_coalesce_usecs = usecs;
		ec.rx_max_coalesced_frames = frames;
	}
	ret = ops->set_coalesce(c->io->dev, &ec, NULL, &ack);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(c->io->test, ret, 0);
}

/*
 * What an administrator tunes under load: the table of the hash, the moderation and
 * whether the driver chooses that. The work that does so is still to run at times, and
 * frames arrive at every ring, also between a poll's last look and its interrupt. All
 * rings go on being served, whatever a timer that runs makes of a new value, and also
 * if one was so full that the switch had to keep its frames.
 */
static void ppe_test_tuned(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct ppe_test_tuned *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	struct ppe_test_frame f = { .proto = 253, .len = 200 };
	struct ppe_edma *e = io->hw->ppe->edma;
	unsigned int i, j;

	KUNIT_ASSERT_NOT_NULL(test, c);
	c->io = io;
	c->data = kunit_kmalloc(test, ARRAY_SIZE(c->got) * SZ_2K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c->data);
	ppe_test_fill_rx(io, &f, false);
	for (i = 0; i < ARRAY_SIZE(c->got); i++)
		memcpy(c->data + i * SZ_2K, io->buf, io->len);
	ppe_test_at_end(io->hw, ppe_test_tuned_stop, c);

	c->burst = 1;
	io->hw->m->edma.moderate = true;
	io->hw->m->peek_arg = c;
	/* The peek finds its argument. */
	smp_store_release(&io->hw->m->peek, ppe_test_tuned_peek);
	for (i = 0; i < PPE_RX_RINGS; i++) {
		c->task[i] = kthread_create(ppe_test_tuned_source, c, "ppe-test-in/%u", i);
		if (IS_ERR(c->task[i]))
			break;
	}
	for (j = 0; j < i; j++)
		wake_up_process(c->task[j]);
	KUNIT_ASSERT_EQ(test, i, PPE_RX_RINGS);

	for (i = 0; i < 40 * PPE_MODEL_TIMED_KINDS; i++) {
		static const struct {
			unsigned int usecs, frames;
		} to[] = { { 500, 64 }, { 30, 32 }, { 0, 1 }, { 1000, 16 }, { 20000, 2 } };

		WRITE_ONCE(io->hw->m->edma.timed, i / 40);
		WRITE_ONCE(c->hold, i % 8 == 7 ? 2000 : i % 3 * 50);
		WRITE_ONCE(c->burst, i % 8 < 6 ? 1 : 300);
		atomic_set(&c->late, 16);
		ppe_test_tuned_table(c, i % 2 ? PPE_RX_RINGS : 1);
		ppe_test_tuned_served(c, "the table");

		ppe_test_tuned_coalesce(c, true, 0, 0);
		usleep_range(1000 * (i % 4), 1000 * (i % 4) + 200);
		/* As if the measurement of each ring had just ended */
		for (j = 0; i % 2 && j < PPE_RX_RINGS; j++)
			schedule_work(&e->rxq[j].dim.work);
		atomic_set(&c->late, 16);
		ppe_test_tuned_coalesce(c, false, to[i % 5].usecs, to[i % 5].frames);
		ppe_test_tuned_served(c, "adaptive off");
		usleep_range(500 * (i % 3), 500 * (i % 3) + 100);
	}
	ppe_test_end_now(io->hw, ppe_test_tuned_stop, c);
	ppe_test_tuned_served(c, "the last frame");
	KUNIT_EXPECT_GT(test, io->hw->m->edma.offs, 0);

	for (i = 0; i < ARRAY_SIZE(c->got); i++) {
		u64 n = atomic_read(&c->given[i]);

		KUNIT_EXPECT_GT(test, n, 0);
		KUNIT_EXPECT_EQ(test, c->got[i], n);
		KUNIT_EXPECT_EQ(test, c->marks[i], n * (n - 1) / 2);
	}
	ppe_test_finish(io);
}

/* Without memory the ring runs empty. An old address is none of its buffers. */
static void ppe_test_rx_stale(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct ppe_rxq *q = &io->hw->ppe->edma->rxq[0];
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe_test_frame f = { .proto = 253, .len = 100 };
	struct ppe_test_fail fail;
	unsigned int n;

	/* One that has been taken comes again, before an older one is back. */
	io->hw->m->edma.swap = true;
	ppe_test_give(io, 0, &info, 100);
	kfree_skb(ppe_test_took(io, 100));
	ppe_model_edma_rx_again(io->hw->m, PPE_HOST_RXDESC(0));
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(q->bad_buf) == 1));
	for (n = 0; n < 3; n++) {
		ppe_test_give(io, 0, &info, 100 + n);
		kfree_skb(ppe_test_took(io, 100 + n));
	}
	KUNIT_EXPECT_EQ(test, q->lost_buf, 0);
	q->bad_buf = 0;

	ppe_test_fail_start(test, &fail, PPE_TEST_PAGE, true, 0, UINT_MAX);
	ppe_test_fill_rx(io, &f, false);
	for (n = 0; n < 4 * q->ring.size; n++)
		if (!ppe_model_edma_rx(io->hw->m, PPE_HOST_RXDESC(0), io->buf,
				       io->len, &info))
			break;
	KUNIT_EXPECT_LT(test, n, 4 * q->ring.size);
	KUNIT_EXPECT_TRUE(test,
			  ppe_test_wait(READ_ONCE(q->no_skb) +
					skb_queue_len(&io->hw->in) == n));
	ppe_model_edma_rx_again(io->hw->m, PPE_HOST_RXDESC(0));
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(q->bad_buf) == 1));
	KUNIT_EXPECT_GT(test, ppe_test_fail_stop(&fail), 0);
	skb_queue_purge(&io->hw->in);

	/* The timer has the ring filled again. */
	KUNIT_EXPECT_TRUE(test,
			  ppe_test_wait(ppe_model_edma_rx(io->hw->m,
							  PPE_HOST_RXDESC(0),
							  io->buf, io->len,
							  &info)));
	kfree_skb(ppe_test_got(io));
	ppe_test_no_more(io);
	ppe_test_finish(io);
}

/* A port is opened without the memory for the rings: nothing runs then. */
static void ppe_test_open_memory(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_fail fail;
	struct net_device *dev;
	unsigned int what, all, n;
	struct ppe_test_io *io;
	int ret;

	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	dev = hw->ppe->ports[3];
	for (what = PPE_TEST_SLAB; what <= PPE_TEST_PAGE; what++)
		for (all = 0; all < 2; all++)
			for (n = 0;; n++) {
				rtnl_lock();
				ppe_test_quiet(dev);
				ppe_test_fail_start(test, &fail, what, false, n,
						    all ? UINT_MAX : 1);
				ret = dev_open(dev, NULL);
				rtnl_unlock();
				if (!ppe_test_fail_stop(&fail))
					break;
				if (!ret) {
					ppe_test_close(dev);
					continue;
				}
				KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
				KUNIT_EXPECT_FALSE(test, netif_running(dev));
				KUNIT_EXPECT_EQ(test, hw->ppe->edma->users, 0);
				KUNIT_EXPECT_EQ(test,
						*ppe_model_reg(hw->m, EDMA_PORT_CTRL), 0);
			}
	ppe_test_close(dev);

	io = ppe_test_start_probed(test, 3);
	ppe_test_send(io, ppe_test_small(io, 1), 0);
	ppe_test_small_sent(io, 1, 0);
	ppe_test_finish(io);
}

/*
 * The engine is stopped while it still has something. It is not waited for without an
 * end, and what it does afterwards is as before.
 */
static void ppe_test_stop_full(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = { .port = 5 };
	struct net_device *dev5 = io->dev, *dev1;
	struct ppe *ppe = io->hw->ppe;
	struct ppe_edma *e = ppe->edma;
	struct ppe_model *m = io->hw->m;
	struct ppe_test_lie lie = {};
	unsigned int i;
	ktime_t began;

	/* A receive ring with three frames that nobody sees */
	for (i = 0; i < PPE_RX_RINGS; i++) {
		lie = (struct ppe_test_lie) {
			.reg = EDMA_RXDESC(PPE_HOST_RXDESC(i)) + EDMA_RXDESC_PROD,
			.val = (e->rxq[i].cons + 3) & (e->rxq[i].ring.size - 1),
		};
		ppe_test_lie(m, &lie);
		began = ktime_get();
		KUNIT_EXPECT_EQ(test, ppe_edma_restart(ppe, 256, 512), 0);
		KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), began), 100);
		KUNIT_EXPECT_GE(test, lie.num, 1);
		ppe_test_lie(m, NULL);
		ppe_test_no_limit(io);
		ppe_test_give(io, i, &info, 100 + i);
		kfree_skb(ppe_test_took(io, 100 + i));
	}

	/* A port is closed whose frames have not left. Its device is closed for good. */
	dev1 = ppe_test_open(io->hw, 1);
	m->edma.hold = true;
	for (i = 0; i < PPE_QUEUES; i++)
		ppe_test_send(io, ppe_test_small(io, i), i);
	ppe_test_close(dev5);
	KUNIT_EXPECT_EQ(test, atomic_read(&ppe_test_freed), io->sent - PPE_QUEUES);
	ppe_model_edma_run(m);
	/* The switch drops them, and their memory is free. */
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_idle(io)));
	ppe_test_hw_sync(io->hw);
	KUNIT_EXPECT_NULL(test, ppe_test_sent(io));
	ppe_test_use(io, 5);
	ppe_test_send(io, ppe_test_small(io, 9), 0);
	ppe_test_small_sent(io, 9, 0);
	ppe_test_finish(io);
	ppe_test_close(dev1);
}

/* Without an open port there is nothing to stop, and nothing starts. */
static void ppe_test_stop_unused(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe *ppe = io->hw->ppe;
	struct ppe_loop *none = NULL;
	unsigned int resets;

	ppe_test_finish(io);
	resets = io->hw->m->edma.resets;
	ppe_edma_loop_swap(ppe, &none);
	KUNIT_EXPECT_NULL(test, none);
	KUNIT_EXPECT_EQ(test, ppe_edma_restart(ppe, 1024, 2048), 0);
	KUNIT_EXPECT_EQ(test, io->hw->m->edma.resets, resets);
	KUNIT_EXPECT_EQ(test, *ppe_model_reg(io->hw->m, EDMA_PORT_CTRL), 0);

	ppe_test_use(io, 5);
	KUNIT_EXPECT_EQ(test, ppe->edma->rxq[0].ring.size, 1024);
	KUNIT_EXPECT_EQ(test, ppe_test_txq(io, 0)->ring.size, 2048);
	ppe_test_give(io, 0, &info, 100);
	kfree_skb(ppe_test_took(io, 100));
	ppe_test_finish(io);
}

/*
 * A restart for which there is no memory, at every place there is. Nothing
 * changes: rings, sizes and traffic stay as they were.
 */
static void ppe_test_restart_memory(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe_edma *e = io->hw->ppe->edma;
	struct ppe_rx_ring rx = e->rxq[0].ring;
	struct ppe_tx_ring tx = ppe_test_txq(io, 0)->ring;
	struct ppe_test_sender *s;
	struct ppe_test_fail fail;
	unsigned int what, n, hits, failed, resets;
	int ret;

	s = ppe_test_senders(io);
	/* One call fails, or all from there on */
	for (what = 0; what < 2 * (PPE_TEST_PAGE + 1); what++) {
		resets = io->hw->m->edma.resets;
		failed = 0;
		for (n = 0;; n++) {
			ppe_test_fail_start(test, &fail, what / 2, false, n,
					    what & 1 ? UINT_MAX : 1);
			ret = ppe_edma_restart(io->hw->ppe, 1024, 2048);
			hits = ppe_test_fail_stop(&fail);
			if (!ret) {
				/* All is there, or it did without. */
				KUNIT_EXPECT_EQ(test, e->rx_size, 1024);
				KUNIT_ASSERT_EQ(test,
						ppe_edma_restart(io->hw->ppe,
								 256, 512), 0);
				rx = e->rxq[0].ring;
				tx = ppe_test_txq(io, 0)->ring;
				resets = io->hw->m->edma.resets;
				failed += !!hits;
				ppe_test_order_so_far(io, s);
				if (hits)
					continue;
				break;
			}
			failed++;
			KUNIT_ASSERT_GE(test, hits, 1);
			KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
			KUNIT_EXPECT_EQ(test, io->hw->m->edma.resets, resets);
			KUNIT_EXPECT_EQ(test, e->rx_size, 256);
			KUNIT_EXPECT_EQ(test, e->tx_size, 512);
			KUNIT_EXPECT_MEMEQ(test, &e->rxq[0].ring, &rx, sizeof(rx));
			KUNIT_EXPECT_MEMEQ(test, &ppe_test_txq(io, 0)->ring, &tx,
					   sizeof(tx));
			ppe_test_give(io, 0, &info, 100 + n);
			kfree_skb(ppe_test_took(io, 100 + n));
			ppe_test_order_so_far(io, s);
		}
		KUNIT_EXPECT_EQ(test, failed, n);
		KUNIT_EXPECT_GT(test, n, 4);
	}
	ppe_test_senders_stop(s);
	ppe_test_no_limit(io);
	ppe_test_settle(io);
	ppe_test_order(io, s);
	ppe_test_finish(io);
}

#if IS_BUILTIN(CONFIG_QCOM_PPE_V1) && IS_ENABLED(CONFIG_KPROBES)
/**
 * struct ppe_test_clean - rings that were synced before the engine knew them
 * @watch: sees the syncs
 * @hw: the board
 * @num: how many there are
 * @at: address and length of each
 */
struct ppe_test_clean {
	struct ppe_test_fail watch;
	struct ppe_test_hw *hw;
	atomic_t num;
	struct {
		u32 dma;
		u32 len;
	} at[4096];
};

static void ppe_test_clean_seen(struct ppe_test_fail *f, struct pt_regs *regs)
{
	struct ppe_test_clean *c = container_of(f, struct ppe_test_clean, watch);
	const struct ppe_edma_soc *soc = &c->hw->ppe->soc->edma;
	const u32 *reg = c->hw->m->edma.reg;
	u32 dma = regs_get_kernel_argument(regs, 1);
	unsigned int i;

	/* From the write of its address on the engine may write to a ring. */
	for (i = 0; i < soc->rxdesc_rings; i++)
		if (READ_ONCE(reg[(EDMA_RXDESC(i) + EDMA_RXDESC_BA - PPE_EDMA) /
				  4]) == dma)
			return;
	for (i = 0; i < soc->txcmpl_rings; i++)
		if (READ_ONCE(reg[(soc->txcmpl + i * 0x1000 + EDMA_TXCMPL_BA -
				   PPE_EDMA) / 4]) == dma)
			return;

	i = atomic_inc_return(&c->num) - 1;
	if (i >= ARRAY_SIZE(c->at))
		return;
	c->at[i].dma = dma;
	c->at[i].len = regs_get_kernel_argument(regs, 2);
}

static bool ppe_test_clean_has(struct ppe_test_clean *c, dma_addr_t dma,
			       unsigned int size)
{
	unsigned int i, n = min_t(unsigned int, atomic_read(&c->num),
				ARRAY_SIZE(c->at));

	for (i = 0; i < n; i++)
		if (c->at[i].dma == lower_32_bits(dma) &&
		    c->at[i].len == size * sizeof(__le64))
			return true;

	return false;
}

/*
 * The rings that the engine writes go through the cache. Zeroes of the
 * allocation that are still in it would later be written over the entries.
 */
static void ppe_test_rings_clean(struct kunit *test)
{
	struct ppe_test_clean *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	struct ppe_test_hw *hw = test->priv;
	struct net_device *dev;
	struct ppe_edma *e;
	unsigned int i, j;

	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	c->hw = hw;
	e = hw->ppe->edma;

	for (i = 0; i < 3; i++) {
		atomic_set(&c->num, 0);
		ppe_test_watch(test, &c->watch, PPE_TEST_SYNC,
			       ppe_test_clean_seen);
		if (i)
			KUNIT_EXPECT_EQ(test, ppe_edma_restart(hw->ppe, 256 << i,
							       512 << i), 0);
		else
			dev = ppe_test_open(hw, 5);
		ppe_test_fail_stop(&c->watch);
		for (j = 0; j < PPE_RX_RINGS; j++)
			KUNIT_EXPECT_TRUE_MSG(test,
					      ppe_test_clean_has(c, e->rxq[j].ring.desc_dma,
								 e->rxq[j].ring.size),
					      "receive ring %u", j);
		for (j = 0; j < PPE_TX_RINGS; j++) {
			struct ppe_txq *q = e->txq[j];

			if (q)
				KUNIT_EXPECT_TRUE_MSG(test,
						      ppe_test_clean_has(c, q->ring.cmpl_dma,
									 q->ring.size),
						      "transmit ring %u", j);
		}
	}
	ppe_test_close(dev);
}

static void ppe_test_loop_seen(struct ppe_test_fail *f, struct pt_regs *regs)
{
	struct ppe_test_clean *c = container_of(f, struct ppe_test_clean, watch);

	/* Before the engine stops to take the loop over */
	if (regs_get_kernel_argument(regs, 2) == PAGE_SIZE &&
	    !READ_ONCE(c->hw->ppe->edma->closed))
		atomic_inc(&c->num);
}

/*
 * The processor does not look at the pages of the loop, but somebody has written to them
 * before. All of a page goes to memory before a frame gets there.
 */
static void ppe_test_loop_clean(struct kunit *test)
{
	struct ppe_test_clean *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	struct ppe_test_io *io = ppe_test_start(test, 5);
	DECLARE_BITMAP(queues, PPE_UCAST_QUEUES) = {};
	struct ppe *ppe = io->hw->ppe;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, c);
	c->hw = io->hw;
	__set_bit(ppe->host.set.first, queues);
	for (i = 0; i < 2; i++) {
		atomic_set(&c->num, 0);
		ppe_test_watch(test, &c->watch, PPE_TEST_SYNC, ppe_test_loop_seen);
		KUNIT_EXPECT_EQ(test, ppe_loop_start(ppe, queues), 0);
		ppe_test_fail_stop(&c->watch);
		KUNIT_EXPECT_EQ(test, atomic_read(&c->num), PPE_LOOP_PAGES);
		ppe_loop_stop(ppe);
	}
	ppe_test_finish(io);
}
#else
static void ppe_test_rings_clean(struct kunit *test)
{
	kunit_skip(test, "needs CONFIG_KPROBES");
}

static void ppe_test_loop_clean(struct kunit *test)
{
	kunit_skip(test, "needs CONFIG_KPROBES");
}
#endif

/* ppe-in0 */

/* A frame that the port has received, as the driver has it before the stack */
static struct sk_buff *ppe_test_in_skb(struct ppe_test_io *io, u32 num)
{
	struct sk_buff *skb = netdev_alloc_skb_ip_align(io->dev, ETH_ZLEN);
	struct ethhdr *eth;

	if (!skb)
		return NULL;
	eth = skb_put_zero(skb, ETH_ZLEN);
	ether_addr_copy(eth->h_dest, io->dev->dev_addr);
	eth->h_source[0] = 2;
	eth->h_proto = htons(PPE_TEST_ETYPE);
	*(u32 *)(eth + 1) = num;
	skb->protocol = eth_type_trans(skb, io->dev);
	skb->destructor = ppe_test_free;
	io->sent++;

	return skb;
}

/* Hand @num frames over at once. The device can do nothing before the last one. */
static void ppe_test_in_burst(struct ppe_test_io *io, struct net_device *dev, unsigned int num)
{
	struct sk_buff *skb;
	unsigned int i;
	bool ok = true;

	local_bh_disable();
	for (i = 0; i < num && ok; i++) {
		skb = ppe_test_in_skb(io, i);
		ok = skb;
		if (ok)
			ppe_in_take(dev, skb);
	}
	local_bh_enable();
	KUNIT_ASSERT_TRUE(io->test, ok);
}

static atomic_t ppe_test_tapped;

static int ppe_test_tap(struct sk_buff *skb, struct net_device *dev,
			struct packet_type *pt, struct net_device *orig)
{
	atomic_inc(&ppe_test_tapped);
	consume_skb(skb);

	return NET_RX_SUCCESS;
}

static bool ppe_test_in_idle(struct net_device *dev)
{
	struct rtnl_link_stats64 st;

	dev_get_stats(dev, &st);

	return st.rx_packets == st.tx_packets;
}

/*
 * At most 256 frames wait here, and the qdisc has the rest. It goes on when half of them
 * are gone, and none is lost or comes before another one.
 */
static void ppe_test_in_full(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct net_device *dev = ppe_test_in_dev(io);
	struct rtnl_link_stats64 was, is;
	unsigned int i, num = 600;
	struct napi_struct *napi;
	struct sk_buff *skb;

	ppe_test_rx_in(io, true);
	napi = list_first_entry(&dev->napi_list, struct napi_struct, dev_list);
	dev_get_stats(dev, &was);
	napi_disable(napi);
	ppe_test_in_burst(io, dev, 255);
	KUNIT_EXPECT_FALSE(test, netif_queue_stopped(dev));
	ppe_test_in_burst(io, dev, num - 255);
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(dev));
	dev_get_stats(dev, &is);
	KUNIT_EXPECT_EQ(test, is.tx_packets - was.tx_packets, 256);
	/* A poll takes 64 of them. */
	for (i = 1; i <= 2; i++) {
		local_bh_disable();
		KUNIT_EXPECT_EQ(test, napi->poll(napi, 64), 64);
		KUNIT_EXPECT_EQ_MSG(test, netif_queue_stopped(dev), i < 2, "poll %u", i);
		local_bh_enable();
	}
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(({
		dev_get_stats(dev, &is);
		is.tx_packets - was.tx_packets == 256 + 128;
	})));
	KUNIT_EXPECT_TRUE(test, netif_queue_stopped(dev));
	napi_enable(napi);
	local_bh_disable();
	napi_schedule(napi);
	local_bh_enable();
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(skb_queue_len(&io->hw->in) == num));
	for (i = 0; (skb = skb_dequeue(&io->hw->in)); i++) {
		KUNIT_EXPECT_EQ(test, *(u32 *)skb->data, i < 255 ? i : i - 255);
		kfree_skb(skb);
	}
	KUNIT_EXPECT_FALSE(test, netif_queue_stopped(dev));
	rtnl_lock();
	dev_close(dev);
	rtnl_unlock();
	ppe_test_finish(io);
}

/*
 * More frames than one poll takes, frames that wait when the device is closed, and
 * more than a slow stack can take: like the ones of ifb they wait in the qdisc, which
 * has a limit.
 */
static void ppe_test_in_many(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct net_device *dev = ppe_test_in_dev(io);
	struct packet_type tap = {
		.type = htons(ETH_P_ALL), .func = ppe_test_tap, .dev = io->dev,
	};
	struct rtnl_link_stats64 st;
	struct sk_buff *skb;
	unsigned int i, n;

	ppe_test_rx_in(io, true);
	ppe_test_in_burst(io, dev, 1000);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(skb_queue_len(&io->hw->in) == 1000));
	for (i = 0; (skb = skb_dequeue(&io->hw->in)); i++) {
		KUNIT_EXPECT_EQ(test, *(u32 *)skb->data, i);
		KUNIT_EXPECT_PTR_EQ(test, skb->dev, io->dev);
		KUNIT_EXPECT_FALSE(test, skb_is_redirected(skb));
		kfree_skb(skb);
	}

	/*
	 * No rule in software sends a frame here again, for it has been past the port's
	 * hooks. One that came straight from the driver has not.
	 */
	dev_add_pack(&tap);
	for (n = 0; n < 2; n++) {
		rtnl_lock();
		ppe_in_attach(dev, n ? NULL : io->port);
		rtnl_unlock();
		atomic_set(&ppe_test_tapped, 0);
		ppe_test_in_burst(io, dev, 1);
		KUNIT_ASSERT_TRUE(test, ppe_test_wait((skb = skb_dequeue(&io->hw->in))));
		KUNIT_EXPECT_EQ(test, atomic_read(&ppe_test_tapped), !n);
		kfree_skb(skb);
	}
	dev_remove_pack(&tap);

	for (n = 0; n < 5; n++) {
		ppe_test_in_burst(io, dev, 900);
		rtnl_lock();
		dev_close(dev);
		rtnl_unlock();
		skb_queue_purge(&io->hw->in);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(atomic_read(&ppe_test_freed) == io->sent));
		rtnl_lock();
		dev_open(dev, NULL);
		rtnl_unlock();
	}
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_in_idle(dev)));

	dev_get_stats(dev, &st);
	n = st.tx_packets;
	ppe_test_in_burst(io, dev, 50000);
	skb_queue_purge(&io->hw->in);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_in_idle(dev)));
	skb_queue_purge(&io->hw->in);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(atomic_read(&ppe_test_freed) == io->sent));
	dev_get_stats(dev, &st);
	KUNIT_EXPECT_LE_MSG(test, st.tx_packets - n, 2 * dev->tx_queue_len,
			    "nothing limits the frames that wait");

	rtnl_lock();
	dev_close(dev);
	rtnl_unlock();
	ppe_test_finish(io);
}

/* Frames that are nobody's: the host's own, and those of a device that is gone */
static void ppe_test_in_lost(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	struct net_device *dev = ppe_test_in_dev(io);
	struct rtnl_link_stats64 st;
	struct sk_buff *skb;
	unsigned int i;

	ppe_test_rx_in(io, true);
	for (i = 0; i < 4; i++) {
		skb = ppe_test_in_skb(io, i);
		KUNIT_ASSERT_NOT_NULL(test, skb);
		skb_push(skb, ETH_HLEN);
		skb->dev = dev;
		skb->skb_iif = i == 1 ? 0 : i == 3 ? INT_MAX : io->dev->ifindex;
		if (i)
			skb_set_redirected(skb, i != 2);
		dev_queue_xmit(skb);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(atomic_read(&ppe_test_freed) == io->sent));
		dev_get_stats(dev, &st);
		KUNIT_EXPECT_EQ(test, st.tx_dropped, i < 3 ? i + 1 : 3);
		KUNIT_EXPECT_EQ(test, st.rx_dropped, i == 3);
		KUNIT_EXPECT_EQ(test, st.tx_packets, i == 3);
	}
	KUNIT_EXPECT_EQ(test, skb_queue_len(&io->hw->in), 0);

	/*
	 * A rule in software sends frames of any device here. They go back to that
	 * one, and the rule does not get them again.
	 */
	for (i = 0; i < 2; i++) {
		struct packet_type tap = {
			.type = htons(i ? PPE_TEST_ETYPE : ETH_P_ALL),
			.func = ppe_test_tap,
			.dev = dev_net(io->dev)->loopback_dev,
		};

		atomic_set(&ppe_test_tapped, 0);
		dev_add_pack(&tap);
		skb = ppe_test_in_skb(io, i);
		KUNIT_EXPECT_NOT_NULL(test, skb);
		if (skb) {
			skb_push(skb, ETH_HLEN);
			skb->dev = dev;
			skb->skb_iif = tap.dev->ifindex;
			skb_set_redirected(skb, true);
			dev_queue_xmit(skb);
		}
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(atomic_read(&ppe_test_freed) == io->sent));
		dev_remove_pack(&tap);
		KUNIT_EXPECT_EQ(test, atomic_read(&ppe_test_tapped), i);
	}

	/* The port goes while its frames pass, and comes back. */
	rtnl_lock();
	ppe_in_attach(dev, io->port);
	ppe_in_attach(dev, io->port);
	KUNIT_EXPECT_PTR_EQ(test, rtnl_dereference(io->port->in), dev);
	dev_close(dev);
	KUNIT_EXPECT_NULL(test, rtnl_dereference(io->port->in));
	dev_open(dev, NULL);
	KUNIT_EXPECT_PTR_EQ(test, rtnl_dereference(io->port->in), dev);
	ppe_in_attach(dev, NULL);
	KUNIT_EXPECT_NULL(test, rtnl_dereference(io->port->in));
	dev_close(dev);
	ppe_in_attach(dev, io->port);
	KUNIT_EXPECT_NULL(test, rtnl_dereference(io->port->in));
	ppe_in_attach(dev, NULL);
	dev_open(dev, NULL);
	KUNIT_EXPECT_NULL(test, rtnl_dereference(io->port->in));
	dev_close(dev);
	rtnl_unlock();
	ppe_test_finish(io);
}

/*
 * What the driver sees when it waits for the host. With each look at anything @step frames
 * leave each queue and each ring.
 */
struct ppe_test_rx_looks {
	struct ppe_test_io *io;
	struct task_struct *task;
	unsigned int depth[PPE_SET_QUEUES];	/* buffers, never fewer */
	unsigned int held[PPE_RX_RINGS];		/* frames, never fewer */
	unsigned int step;
	unsigned int ring_step;				/* so many more leave each ring */
	u32 sent;					/* where the queues' counts begin */
	unsigned int empty;				/* look at which a queue is empty */
	unsigned int let;				/* look at a queue that lets its frame go */
	unsigned int run;				/* and the one at its ring */
	unsigned int ring;				/* that the two are about */
	unsigned int queue;
	unsigned int looks[PPE_RX_RINGS];
	unsigned int depths[PPE_SET_QUEUES];
	unsigned int all;
	u32 gone;
};

static bool ppe_test_rx_looks_peek(void *arg, u32 reg, u32 *val)
{
	struct ppe_test_rx_looks *l = arg;
	struct ppe *ppe = l->io->hw->ppe;
	const struct ppe_tbl *depth = &ppe->tbl[PPE_TBL_AC_UNI_CNT];
	const struct ppe_tbl *sent = &ppe->tbl[PPE_TBL_QUEUE_TX_CNT];
	struct ppe_rxq *q = ppe->edma->rxq;
	unsigned int i, k, ring, queue;
	bool count = false;

	if (current != l->task || !in_task())
		return false;
	for (queue = 0; queue < PPE_SET_QUEUES; queue++) {
		i = ppe->host.set.first + queue;
		count = reg == sent->base + i * sent->stride;
		if (count || reg == depth->base + i * depth->stride)
			break;
	}
	for (ring = 0; ring < PPE_RX_RINGS; ring++)
		if (reg == EDMA_RXDESC(PPE_HOST_RXDESC(ring)) + EDMA_RXDESC_PROD)
			break;
	if (queue == PPE_SET_QUEUES && ring == PPE_RX_RINGS)
		return false;

	l->all++;
	l->gone += l->step;
	for (k = 0; k < PPE_RX_RINGS && (l->step || l->ring_step); k++)
		WRITE_ONCE(q[k].packets, q[k].packets + l->step + l->ring_step);
	if (ring < PPE_RX_RINGS) {
		if (++l->looks[ring] == l->run && ring == l->ring)
			ppe_model_edma_run(l->io->hw->m);
		if (!l->held[ring])
			return false;
		*val = READ_ONCE(q[ring].cons) + l->held[ring];
		return true;
	}
	if (count) {
		/* The words of an entry are read together. */
		scoped_guard(spinlock_irqsave, &l->io->hw->m->lock)
			*ppe_model_entry(l->io->hw->m, PPE_TBL_QUEUE_TX_CNT, i) =
				l->sent + l->gone;
		return false;
	}
	if (++l->depths[queue] == l->let && queue == l->queue)
		ppe_model_edma_let(l->io->hw->m);
	if (!l->depth[queue])
		return false;
	*val = l->empty && l->depths[queue] >= l->empty ? 0 : l->depth[queue];

	return true;
}

static bool ppe_test_rx_looks_wait(struct ppe_test_rx_looks *l)
{
	struct ppe_model *m = l->io->hw->m;
	bool past;

	memset(l->looks, 0, sizeof(l->looks));
	memset(l->depths, 0, sizeof(l->depths));
	l->all = 0;
	l->gone = 0;
	m->peek_arg = l;
	/* Who finds the hook finds its argument as well. */
	smp_store_release(&m->peek, ppe_test_rx_looks_peek);
	past = ppe_edma_rx_wait(l->io->hw->ppe);
	WRITE_ONCE(m->peek, NULL);

	return past;
}

/*
 * The driver waits until the host has what the switch had for it, and not for what comes
 * later. It looks at a thing that is empty once, and once more to see that nothing was on its
 * way from a queue to a ring.
 */
static void ppe_test_rx_wait(struct kunit *test)
{
	struct ppe_test_io *io = ppe_test_start(test, 5);
	const struct ppe_model_rx info = { .port = 5 };
	struct ppe *ppe = io->hw->ppe;
	struct ppe_model *m = io->hw->m;
	struct ppe_edma *e = ppe->edma;
	struct ppe_test_rx_looks l = { .io = io, .task = current };
	unsigned int i, k;
	ktime_t from;
	u64 was;

	/* There is nothing. */
	KUNIT_EXPECT_TRUE(test, ppe_test_rx_looks_wait(&l));
	for (i = 0; i < PPE_SET_QUEUES; i++)
		KUNIT_EXPECT_EQ_MSG(test, l.depths[i], 1, "queue %u", i);
	for (i = 0; i < PPE_RX_RINGS; i++) {
		KUNIT_EXPECT_GE_MSG(test, l.looks[i], 1, "ring %u", i);
		KUNIT_EXPECT_LE_MSG(test, l.looks[i], 2, "ring %u", i);
	}

	/* A frame waits in a ring, or in a queue of one class or the other and then in the ring. */
	for (i = 0; i < 3 * PPE_RX_RINGS; i++) {
		struct ppe_rxq *q = &e->rxq[i % PPE_RX_RINGS];

		l.ring = i % PPE_RX_RINGS;
		l.queue = i - PPE_RX_RINGS;
		l.let = i < PPE_RX_RINGS ? 0 : 3;
		l.run = 3;
		was = READ_ONCE(q->packets);
		WRITE_ONCE(m->edma.mute, true);
		WRITE_ONCE(m->edma.keep, i / PPE_RX_RINGS);
		ppe_test_give(io, l.ring, &info, 100);
		from = ktime_get();
		if (ppe_test_rx_looks_wait(&l))
			KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(q->packets), was + 1, "%u", i);
		else
			KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), from), 100);
		KUNIT_EXPECT_GE_MSG(test, l.looks[l.ring], 3, "%u", i);
		if (l.let)
			KUNIT_EXPECT_GE_MSG(test, l.depths[l.queue], 3, "%u", i);
		ppe_model_edma_let(m);
		ppe_model_edma_run(m);
		kfree_skb(ppe_test_took(io, 100));
	}
	l.let = 0;
	l.run = 0;

	/* Something waits in each queue, and then it does not. */
	l.empty = 4;
	for (i = 0; i < PPE_SET_QUEUES; i++) {
		l.depth[i] = 7;
		KUNIT_EXPECT_TRUE(test, ppe_test_rx_looks_wait(&l));
		for (k = 0; k < PPE_SET_QUEUES; k++)
			KUNIT_EXPECT_EQ_MSG(test, l.depths[k], k == i ? 4 : 1, "queue %u of %u", k,
					    i);
		l.depth[i] = 0;
	}
	l.empty = 0;

	/*
	 * It is never empty, but has sent as many frames as it had buffers. Its count starts
	 * from 0 again meanwhile, and that of the ring, which another queue fills, says nothing.
	 */
	l.step = 2;
	l.ring_step = 1000;
	l.sent = U32_MAX - 30;
	for (i = 0; i < PPE_SET_QUEUES; i++) {
		l.depth[i] = 100;
		KUNIT_EXPECT_TRUE(test, ppe_test_rx_looks_wait(&l));
		KUNIT_EXPECT_GE_MSG(test, l.gone, 100, "queue %u", i);
		KUNIT_EXPECT_LE_MSG(test, l.gone, 100 + 40 * l.step, "queue %u", i);
		l.depth[i] = 0;
	}
	l.ring_step = 0;

	/* So is a ring. */
	for (i = 0; i < PPE_RX_RINGS; i++) {
		l.held[i] = 100;
		KUNIT_EXPECT_TRUE(test, ppe_test_rx_looks_wait(&l));
		KUNIT_EXPECT_GE_MSG(test, l.gone, 100, "ring %u", i);
		KUNIT_EXPECT_LE_MSG(test, l.gone, 100 + 40 * l.step, "ring %u", i);
		l.held[i] = 0;
	}

	/* And all at the same time, which takes no longer than one queue and one ring do. */
	for (i = 0; i < PPE_SET_QUEUES; i++)
		l.depth[i] = 100;
	for (i = 0; i < PPE_RX_RINGS; i++)
		l.held[i] = 60;
	KUNIT_EXPECT_TRUE(test, ppe_test_rx_looks_wait(&l));
	KUNIT_EXPECT_GE(test, l.gone, 160);
	KUNIT_EXPECT_LE(test, l.gone, 160 + 80 * l.step);

	/* Nothing leaves a queue, or a ring. */
	l.step = 0;
	for (k = 0; k < 2; k++) {
		memset(l.depth, 0, sizeof(l.depth));
		memset(l.held, 0, sizeof(l.held));
		for (i = 0; i < 2; i++) {
			if (k)
				l.held[i * (PPE_RX_RINGS - 1)] = 1;
			else
				l.depth[i * (PPE_SET_QUEUES - 1)] = 1;
			from = ktime_get();
			KUNIT_EXPECT_FALSE(test, ppe_test_rx_looks_wait(&l));
			KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), from), 100);
			memset(l.depth, 0, sizeof(l.depth));
			memset(l.held, 0, sizeof(l.held));
		}
	}

	/* An engine that has failed gives nothing any more, and neither does one that is off. */
	l.held[0] = 1;
	for (i = 0; i < 2; i++) {
		if (i)
			ppe_test_finish(io);
		else
			scoped_guard(mutex, &e->lock)
				WRITE_ONCE(e->dead, true);
		KUNIT_EXPECT_TRUE(test, ppe_test_rx_looks_wait(&l));
		KUNIT_EXPECT_EQ_MSG(test, l.all, 0, "%u", i);
		scoped_guard(mutex, &e->lock)
			WRITE_ONCE(e->dead, false);
	}
}

static struct kunit_case ppe_test_edma_cases[] = {
	PPE_TEST_CASE(ppe_test_rings_clean),
	PPE_TEST_CASE(ppe_test_loop_clean),
	PPE_TEST_CASE(ppe_test_tx_frames),
	PPE_TEST_CASE(ppe_test_tx_tso),
	PPE_TEST_CASE(ppe_test_tx_limits),
	PPE_TEST_CASE(ppe_test_tx_gso_kinds),
	PPE_TEST_CASE(ppe_test_tx_features),
	PPE_TEST_CASE(ppe_test_tx_pppoe),
	PPE_TEST_CASE(ppe_test_tx_tags),
	PPE_TEST_CASE(ppe_test_tx_ports),
	PPE_TEST_CASE(ppe_test_tx_full),
	PPE_TEST_CASE(ppe_test_tx_reuse),
	PPE_TEST_CASE(ppe_test_tx_more),
	PPE_TEST_CASE(ppe_test_tx_completions),
	PPE_TEST_CASE(ppe_test_tx_faults),
	PPE_TEST_CASE(ppe_test_tx_netpoll),
	PPE_TEST_CASE(ppe_test_tx_tstamp),
	PPE_TEST_CASE(ppe_test_tx_parallel),
	PPE_TEST_CASE(ppe_test_rx_frames),
	PPE_TEST_CASE(ppe_test_in_frames),
	PPE_TEST_CASE(ppe_test_rx_long),
	PPE_TEST_CASE(ppe_test_rx_info),
	PPE_TEST_CASE(ppe_test_in_info),
	PPE_TEST_CASE(ppe_test_rx_marked),
	PPE_TEST_CASE(ppe_test_in_marked),
	PPE_TEST_CASE(ppe_test_rx_gro),
	PPE_TEST_CASE(ppe_test_in_gro),
	PPE_TEST_CASE(ppe_test_in_full),
	PPE_TEST_CASE(ppe_test_in_many),
	PPE_TEST_CASE(ppe_test_in_lost),
	PPE_TEST_CASE(ppe_test_rx_overflow),
	PPE_TEST_CASE(ppe_test_rx_memory),
	PPE_TEST_CASE(ppe_test_rx_order),
	PPE_TEST_CASE(ppe_test_rx_buffers),
	PPE_TEST_CASE(ppe_test_restart_frame),
	PPE_TEST_CASE(ppe_test_restart_stuck),
	PPE_TEST_CASE(ppe_test_engine_errors),
	PPE_TEST_CASE(ppe_test_engine_breaks),
	PPE_TEST_CASE(ppe_test_restart_traffic),
	PPE_TEST_CASE(ppe_test_restart_load),
	PPE_TEST_CASE(ppe_test_tuned),
	PPE_TEST_CASE(ppe_test_restart_memory),
	PPE_TEST_CASE(ppe_test_open_memory),
	PPE_TEST_CASE(ppe_test_stop_full),
	PPE_TEST_CASE(ppe_test_stop_unused),
	PPE_TEST_CASE(ppe_test_rx_stale),
	PPE_TEST_CASE(ppe_test_rx_wait),
	{}
};

static struct kunit_suite ppe_test_edma_suite = {
	.name = "qcom-ppe-v1-edma",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_edma_cases,
};

kunit_test_suite(ppe_test_edma_suite);
