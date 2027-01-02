// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * Routed flows. A test says how the packets of a connection look on both sides
 * of the router. The rules come from the kernel's flowtable, or from a flow made
 * by hand where the kernel does not ask for such a one. A packet then goes into
 * the kernel's software path and into the switch, and has to leave both as the
 * test says. What the switch holds is counted against the connections it has.
 */

#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/if_bridge.h>
#include <linux/if_pppox.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/kthread.h>
#include <linux/ppp_defs.h>
#include <linux/prandom.h>
#include <linux/seq_file.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <net/arp.h>
#include <net/bonding.h>
#include <net/gre.h>
#include <net/inet_ecn.h>
#include <net/ip.h>
#include <net/ip6_checksum.h>
#include <net/ip6_route.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/netfilter/nf_conntrack_core.h>
#include <net/netfilter/nf_conntrack_zones.h>
#include <net/netfilter/nf_flow_table.h>
#include <net/netfilter/nf_tables.h>
#include <net/pkt_sched.h>
#include <net/route.h>
#include <net/tcp.h>

#include "ppe_flow.h"
#include "ppe_test_flow.h"

/* Packets */

/* 198.18.0.0/15 is for tests, by RFC 2544, 2001:db8::/32 for examples. */
static void ppe_test_ip(union nf_inet_addr *ip, bool v6, u8 net, u16 host)
{
	memset(ip, 0, sizeof(*ip));
	if (!v6) {
		ip->ip = htonl(0xc6120000 | net << 12 | host);
		return;
	}
	ip->ip6[0] = htonl(0x20010db8);
	ip->ip6[1] = htonl(net);
	ip->ip6[3] = htonl(host);
}

const struct ppe_test_odd ppe_test_odds[PPE_TEST_ODDS] = {
	{ "usual" },
	{ "with TTL 2", .ttl = 2 },
	{ "with DSCP and ECN bits", .tos = 0xbb },
	{ "as large as the way takes", .len = U16_MAX },
	{ "without a checksum", .no_sum = true, .proto = IPPROTO_UDP },
	{ "with URG", .flags = TCPHDR_ACK | TCPHDR_URG, .proto = IPPROTO_TCP },
	{ "with ECE", .flags = TCPHDR_ACK | TCPHDR_ECE, .proto = IPPROTO_TCP },
	{ "too large", .over = 1, .host = true, .soft = 1 },
	{ "with TTL 1", .ttl = 1, .host = true, .soft = 1 },
	{ "with options", .options = 1, .host = true, .soft = 1 },
	{ "first fragment", .frag = IP_MF, .host = true, .soft = 1 },
	{ "last fragment", .frag = 100, .host = true, .soft = 1 },
	{ "with a bad checksum", .bad_sum = true, .drop = true, .soft = -1 },
	{ "for somebody else", .stranger = true, .host = true, .soft = -1 },
	{ "SYN", .flags = TCPHDR_SYN, .proto = IPPROTO_TCP, .host = true,
	  .soft = -1 },
	{ "SYN and ACK", .flags = TCPHDR_SYN | TCPHDR_ACK, .proto = IPPROTO_TCP,
	  .host = true, .soft = -1 },
	{ "FIN", .flags = TCPHDR_FIN | TCPHDR_ACK, .proto = IPPROTO_TCP,
	  .host = true, .soft = -1 },
	{ "RST", .flags = TCPHDR_RST, .proto = IPPROTO_TCP, .host = true,
	  .soft = -1 },
};

static unsigned int ppe_test_put_head(u8 *d, const struct ppe_test_head *h,
				      const struct ppe_test_way *w,
				      unsigned int ip_len)
{
	u8 *p = d;

	ether_addr_copy(p, h->to);
	ether_addr_copy(p + ETH_ALEN, h->from);
	p += 2 * ETH_ALEN;
	if (h->vid) {
		put_unaligned_be16(ETH_P_8021Q, p);
		put_unaligned_be16(h->vid, p + 2);
		p += VLAN_HLEN;
	}
	if (!h->session) {
		put_unaligned_be16(w->v6 ? ETH_P_IPV6 : ETH_P_IP, p);
		return p + 2 - d;
	}
	/* RFC 2516: version 1, type 1, code 0, and the length with the protocol */
	put_unaligned_be16(ETH_P_PPP_SES, p);
	put_unaligned_be16(0x1100, p + 2);
	put_unaligned_be16(h->session, p + 4);
	put_unaligned_be16(ip_len + 2, p + 6);
	put_unaligned_be16(w->v6 ? PPP_IPV6 : PPP_IP, p + 8);

	return p + 10 - d;
}

static __sum16 ppe_test_l4_sum(const struct ppe_test_way *w,
			       const struct ppe_test_ends *e, const void *l4,
			       unsigned int len)
{
	__wsum sum = csum_partial(l4, len, 0);

	return w->v6 ? csum_ipv6_magic(&e->src.in6, &e->dst.in6, len, w->proto,
				       sum) :
		       csum_tcpudp_magic(e->src.ip, e->dst.ip, len, w->proto,
					 sum);
}

static void ppe_test_put_l4(u8 *l4, const struct ppe_test_way *w,
			    const struct ppe_test_ends *e, unsigned int len,
			    const struct ppe_test_odd *odd, u32 id)
{
	struct tcphdr *th = (void *)l4;
	struct udphdr *uh = (void *)l4;
	struct gre_base_hdr *gh = (void *)l4;
	unsigned int i;

	for (i = 0; i < len - 8; i++)
		l4[i] = i * 7 + id;
	put_unaligned_be32(PPE_TEST_FLOW_MAGIC, l4 + len - 8);
	put_unaligned_be32(id, l4 + len - 4);

	switch (w->proto) {
	case IPPROTO_TCP:
		memset(th, 0, sizeof(*th));
		th->source = htons(e->sport);
		th->dest = htons(e->dport);
		th->seq = htonl(id);
		th->doff = sizeof(*th) / 4;
		th->window = htons(1000);
		tcp_flag_byte(th) = odd->flags ?: TCPHDR_ACK | TCPHDR_PSH;
		th->check = ppe_test_l4_sum(w, e, l4, len);
		break;
	case IPPROTO_UDP:
		uh->source = htons(e->sport);
		uh->dest = htons(e->dport);
		uh->len = htons(len);
		uh->check = 0;
		if (!odd->no_sum)
			uh->check = ppe_test_l4_sum(w, e, l4, len) ?:
				    CSUM_MANGLED_0;
		break;
	case IPPROTO_GRE:
		gh->flags = 0;
		gh->protocol = htons(ETH_P_IP);
		break;
	}
}

/**
 * ppe_test_packet() - write a packet of a connection
 * @d: where to
 * @w: the direction it goes in
 * @odd: what is special about it
 * @after: as it leaves the router, not as it arrives
 * @id: its number
 *
 * Return: its length.
 */
unsigned int ppe_test_packet(u8 *d, const struct ppe_test_way *w,
			     const struct ppe_test_odd *odd, bool after,
			     u32 id)
{
	const struct ppe_test_ends *e = after && !w->bridged ? &w->is : &w->was;
	unsigned int hl = w->v6 ? sizeof(struct ipv6hdr) : sizeof(struct iphdr);
	unsigned int len = odd->over ? w->mtu + odd->over :
			   min_t(unsigned int, odd->len ?: PPE_TEST_LEN, w->mtu);
	unsigned int extra = w->v6 ? (odd->options || odd->frag) * 8 :
				     odd->options * 4;
	u8 *ip = d + ppe_test_put_head(d, after && !w->bridged ? &w->out : &w->in, w, len);
	u8 ttl = (odd->ttl ?: 64) - (after && !w->bridged);
	u8 tos = odd->tos | (after && odd->ce ? INET_ECN_CE : 0);
	struct ipv6hdr *ip6h = (void *)ip;
	struct iphdr *iph = (void *)ip;

	if (odd->stranger)
		d[ETH_ALEN - 1] ^= 0x80;
	memset(ip, 0, hl + extra);
	if (w->v6) {
		ip6_flow_hdr(ip6h, tos, htonl(0x12345));
		ip6h->payload_len = htons(len - hl);
		ip6h->nexthdr = odd->frag ? IPPROTO_FRAGMENT :
				odd->options ? IPPROTO_HOPOPTS : w->proto;
		ip6h->hop_limit = ttl;
		ip6h->saddr = e->src.in6;
		ip6h->daddr = e->dst.in6;
		if (extra)
			ip[hl] = w->proto;
		/* RFC 8200: the offset is in the upper 13 bits here. */
		if (odd->frag) {
			put_unaligned_be16((odd->frag & IP_OFFSET) << 3 |
					   !!(odd->frag & IP_MF), ip + hl + 2);
		} else if (extra) {
			ip[hl + 2] = IPV6_TLV_PADN;
			ip[hl + 3] = 4;
		}
	} else {
		iph->version = 4;
		iph->ihl = (hl + extra) / 4;
		iph->tos = tos;
		iph->tot_len = htons(len);
		iph->id = htons(id);
		iph->frag_off = htons(odd->frag);
		iph->ttl = ttl;
		iph->protocol = w->proto;
		iph->saddr = e->src.ip;
		iph->daddr = e->dst.ip;
		memset(ip + hl, IPOPT_NOOP, extra);
		iph->check = ip_fast_csum(iph, iph->ihl);
		if (odd->bad_sum)
			iph->check = ~iph->check;
	}
	ppe_test_put_l4(ip + hl + extra, w, e, len - hl - extra, odd, id);
	if (odd->twist && !after) {
		odd->twist(ip);
		if (!w->v6) {
			iph->check = 0;
			iph->check = ip_fast_csum(iph, max_t(unsigned int, iph->ihl, 5));
		}
	}

	return ip + len - d;
}

/**
 * ppe_test_flow_ours() - is this the packet that was sent last?
 * @t: the flowtable
 * @skb: a packet
 *
 * Return: whether it is.
 */
bool ppe_test_flow_ours(struct ppe_test_flows *t, const struct sk_buff *skb)
{
	__be32 tail[2];

	return skb->len > sizeof(tail) &&
	       !skb_copy_bits(skb, skb->len - sizeof(tail), tail, sizeof(tail)) &&
	       tail[0] == htonl(PPE_TEST_FLOW_MAGIC) &&
	       tail[1] == htonl(READ_ONCE(t->id));
}

/* As nf_flow_offload_inet_hook(), which is not for others to call */
static unsigned int ppe_test_flow_soft(struct nf_flowtable *ft,
				       struct sk_buff *skb,
				       const struct nf_hook_state *state)
{
	__be16 proto = skb->protocol;

	if (proto == htons(ETH_P_PPP_SES) && !nf_flow_pppoe_proto(skb, &proto))
		return NF_ACCEPT;
	if (proto == htons(ETH_P_IP))
		return nf_flow_offload_ip_hook(ft, skb, state);
	if (proto == htons(ETH_P_IPV6))
		return nf_flow_offload_ipv6_hook(ft, skb, state);

	return NF_ACCEPT;
}

/**
 * ppe_test_flow_arrived() - the stack has got the packet that was sent
 * @t: the flowtable
 * @skb: the packet, with the data from the Ethernet type on
 *
 * Its tag is where the stack has it, and goes back to where it was on the wire.
 */
void ppe_test_flow_arrived(struct ppe_test_flows *t, const struct sk_buff *skb)
{
	unsigned int len = min(skb->len + 2, sizeof(t->host) - VLAN_ETH_HLEN);
	u8 *d = t->host;

	memcpy(d, skb_mac_header(skb), 2 * ETH_ALEN);
	d += 2 * ETH_ALEN;
	if (skb_vlan_tag_present(skb)) {
		put_unaligned_be16(ntohs(skb->vlan_proto), d);
		put_unaligned_be16(skb_vlan_tag_get(skb), d + 2);
		d += VLAN_HLEN;
	}
	if (skb_copy_bits(skb, -2, d, len))
		len = 0;
	t->host_len = d + len - t->host;
	t->host_sum = skb->ip_summed != CHECKSUM_COMPLETE ||
		      csum_fold(skb_checksum(skb, 0, skb->len, 0)) == csum_fold(skb->csum);
	/* Whoever sees the number also sees the packet. */
	smp_mb__before_atomic();
	atomic_inc(&t->hosts);
}

static unsigned int ppe_test_flow_hook(void *priv, struct sk_buff *skb,
				       const struct nf_hook_state *state)
{
	struct ppe_test_flows *t = priv;
	unsigned int verdict;

	if (!ppe_test_flow_ours(t, skb))
		return NF_ACCEPT;
	/* The sender has moved, and the driver tells the bridge. */
	if (skb->protocol == htons(ETH_P_LOOPBACK)) {
		WRITE_ONCE(t->moved_vid, skb_vlan_tag_present(skb) ? skb_vlan_tag_get_id(skb) : 0);
		/* Whoever sees the number also sees the tag. */
		smp_mb__before_atomic();
		atomic_inc(&t->moved);
		return READ_ONCE(t->learn) ? NF_ACCEPT : NF_DROP;
	}
	/* The kernel's flowtable knows the bond, not its ports. */
	if (t->real && netif_is_lag_port(state->in))
		return NF_ACCEPT;
	verdict = READ_ONCE(t->soft) ? ppe_test_flow_soft(&t->ft.data, skb, state) :
				       NF_ACCEPT;
	if (verdict != NF_ACCEPT)
		return verdict;
	ppe_test_flow_arrived(t, skb);

	return READ_ONCE(t->learn) ? NF_ACCEPT : NF_DROP;
}

/**
 * ppe_test_flow_drain() - take the frames that have left the switch
 * @t: the flowtable, which keeps the last packet of its own and counts them
 */
void ppe_test_flow_drain(struct ppe_test_flows *t)
{
	struct ppe_model *m = t->n->hw->m;
	struct sk_buff_head all;
	struct sk_buff *skb;

	/* What an interface has sent waits in the queues, for nobody else lets it go. */
	ppe_model_queues_run(m);
	__skb_queue_head_init(&all);
	scoped_guard(spinlock_irqsave, &m->lock)
		skb_queue_splice_init(&m->edma.out, &all);
	while ((skb = __skb_dequeue(&all))) {
		if (ppe_test_flow_ours(t, skb) && skb->len <= sizeof(t->got)) {
			t->wires++;
			t->got_port = PPE_MODEL_CB(skb)->port;
			t->got_len = skb->len;
			skb_copy_bits(skb, 0, t->got, skb->len);
		}
		kfree_skb(skb);
	}
}

static void ppe_test_flow_inject(struct ppe_test_flows *t, const struct ppe_test_way *w,
				 unsigned int len)
{
	struct ppe_test_net *n = t->n;
	struct sk_buff *skb;

	memset(&t->fwd, 0, sizeof(t->fwd));
	if (!t->soft && !w->port) {
		ppe_test_lane_rx(n, w->from, t->frame, len);
		return;
	}
	if (!t->soft) {
		KUNIT_ASSERT_TRUE(n->test,
				  ppe_test_wait(ppe_model_l2_rx(n->hw->m, w->port,
								t->frame, len,
								PPE_HOST_RXDESC(0),
								&t->fwd)));
		return;
	}

	skb = netdev_alloc_skb(w->port ? ppe_test_net_port(n, w->port) : w->from,
			       len + NET_IP_ALIGN);
	KUNIT_ASSERT_NOT_NULL(n->test, skb);
	skb_reserve(skb, NET_IP_ALIGN);
	skb_put_data(skb, t->frame, len);
	skb->protocol = eth_type_trans(skb, skb->dev);
	local_bh_disable();
	netif_receive_skb(skb);
	local_bh_enable();
}

/**
 * ppe_test_flow_by_host() - the router sends a packet by itself
 * @t: the flowtable
 * @w: the direction in which it is one of a connection
 * @odd: what is special about it
 * @mss: it is one of TCP over IPv4 that has to be cut into segments of so much, or 0
 *
 * It goes through the qdisc of the port that the direction leaves by.
 *
 * Return: its length, or 0 if there was no memory.
 */
unsigned int ppe_test_flow_by_host(struct ppe_test_flows *t, const struct ppe_test_way *w,
				   const struct ppe_test_odd *odd, unsigned int mss)
{
	struct net_device *dev = ppe_test_net_port(t->n, __ffs(w->ports));
	unsigned int len, hl = w->v6 ? sizeof(struct ipv6hdr) : sizeof(struct iphdr);
	struct skb_shared_info *info;
	struct sk_buff *skb;
	struct tcphdr *th;

	len = ppe_test_packet(t->want, w, odd, true, t->id + 1);
	WRITE_ONCE(t->id, t->id + 1);
	t->want_len = len;
	t->wires = 0;
	skb = alloc_skb(LL_RESERVED_SPACE(dev) + len, GFP_KERNEL);
	KUNIT_EXPECT_NOT_NULL(t->n->test, skb);
	if (!skb)
		return 0;
	skb_reserve(skb, LL_RESERVED_SPACE(dev));
	skb_put_data(skb, t->want, len);
	skb->dev = dev;
	skb_reset_mac_header(skb);
	skb_set_network_header(skb, ETH_HLEN);
	skb_set_transport_header(skb, ETH_HLEN + hl);
	skb->protocol = eth_hdr(skb)->h_proto;
	if (mss) {
		th = tcp_hdr(skb);
		info = skb_shinfo(skb);
		info->gso_type = SKB_GSO_TCPV4;
		info->gso_size = mss;
		info->gso_segs = DIV_ROUND_UP(len - skb_tcp_all_headers(skb), mss);
		skb->ip_summed = CHECKSUM_PARTIAL;
		skb->csum_start = skb_transport_header(skb) - skb->head;
		skb->csum_offset = offsetof(struct tcphdr, check);
		th->check = ~csum_tcpudp_magic(w->is.src.ip, w->is.dst.ip,
					       len - skb_transport_offset(skb), IPPROTO_TCP, 0);
	}
	dev_queue_xmit(skb);

	return len;
}

/**
 * ppe_test_flow_sent() - has the last packet of the router left as it was sent?
 * @t: the flowtable
 *
 * Return: whether it has, once.
 */
bool ppe_test_flow_sent(struct ppe_test_flows *t)
{
	ppe_test_flow_drain(t);

	return t->wires == 1 && t->got_len == max_t(unsigned int, t->want_len, ETH_ZLEN) &&
	       !memcmp(t->got, t->want, t->want_len);
}

/* The first byte in which a packet differs from what was to come */
static unsigned int ppe_test_flow_same(const struct ppe_test_flows *t, unsigned int want)
{
	unsigned int i;

	for (i = 0; i < min(want, t->got_len) && t->got[i] == t->want[i]; i++)
		;

	return i;
}

/* The stack gets a packet as it has come, whatever the switch has done to it. */
static void ppe_test_flow_whole(struct ppe_test_flows *t, unsigned int len,
				const struct ppe_test_odd *odd, const char *what)
{
	unsigned int i;

	for (i = 0; i < min(len, t->host_len) && t->host[i] == t->frame[i]; i++)
		;
	if (i < len)
		KUNIT_FAIL(t->n->test, "%s: a packet %s for the host has %u bytes, not %u, and differs from byte %u on: %*ph, not %*ph",
			   what, odd->what, t->host_len, len, i,
			   (int)min(64, t->host_len), t->host, (int)min(64, len), t->frame);
	KUNIT_EXPECT_TRUE_MSG(t->n->test, t->host_sum, "%s: a packet %s has a wrong sum",
			      what, odd->what);
}

/* Frames from a port that the switch has dropped for what is in their IP header */
static u32 ppe_test_flow_drops(struct ppe_test_flows *t, unsigned int port)
{
	struct ppe_model *m = t->n->hw->m;
	unsigned int i;
	u32 sum = 0;

	/* Those of the drop codes DROP_CODE_EXP_* in nss_ppe_strings.c of nss-drv */
	for (i = 1; i <= 68; i++)
		sum += *ppe_model_entry(m, PPE_TBL_CODE_CNT, 256 + i * 8 + port);

	return sum;
}

/**
 * ppe_test_flow_send() - send a packet and see what becomes of it
 * @t: the flowtable
 * @w: the direction it goes in
 * @odd: what is special about it
 * @soft: the kernel's software path gets it, not the switch
 * @host: the stack has to get it, otherwise it has to leave as @w says
 * @what: for messages
 *
 * Return: its length.
 */
unsigned int ppe_test_flow_send(struct ppe_test_flows *t,
				const struct ppe_test_way *w,
				const struct ppe_test_odd *odd,
				bool soft, bool host, const char *what)
{
	struct kunit *test = t->n->test;
	unsigned int len, want, i;
	const char *path = soft ? "software" : "switch";
	bool dead = host && t->dead & BIT(w->port), gone = odd->drop && !soft;
	u32 drops = ppe_test_flow_drops(t, w->port);

	WRITE_ONCE(t->id, t->id + 1);
	len = ppe_test_packet(t->frame, w, odd, false, t->id);
	want = ppe_test_packet(t->want, w, odd, true, t->id);
	t->wires = 0;
	atomic_set(&t->hosts, 0);
	atomic_set(&t->moved, 0);
	WRITE_ONCE(t->soft, soft);
	ppe_test_flow_inject(t, w, len);
	ppe_test_hw_sync(t->n->hw);
	ppe_test_flow_drain(t);
	/* A timer turns the loop, and a qdisc can have it for a moment. */
	if (!odd->loss && !dead && !(gone && ppe_test_flow_drops(t, w->port) != drops))
		KUNIT_EXPECT_TRUE_MSG(test,
				      ppe_test_wait(({
					      ppe_test_flow_drain(t);
					      t->wires || atomic_read(&t->hosts);
				      })), "%s: a packet %s is lost", what, odd->what);
	WRITE_ONCE(t->soft, false);

	if (gone) {
		/* Who is not known as a router may leave it to the host. */
		if (t->wires || atomic_read(&t->hosts) > host ||
		    ppe_test_flow_drops(t, w->port) - drops + atomic_read(&t->hosts) != 1)
			KUNIT_FAIL(test, "%s: a packet %s of port %u left %u times, %u for the host",
				   what, odd->what, w->port, t->wires, atomic_read(&t->hosts));
		return len;
	}
	if (odd->loss && !t->wires && !atomic_read(&t->hosts)) {
		t->lost++;
		return len;
	}
	if (atomic_read(&t->hosts) != (host && !dead) || t->wires != !host) {
		KUNIT_FAIL(test, "%s, %s: a packet %s of port %u, VLAN %u, session %u, IPv%u, protocol %u left %u times, %u for the host, code %u",
			   what, path, odd->what, w->port, w->in.vid, w->in.session,
			   w->v6 ? 6 : 4, w->proto, t->wires, atomic_read(&t->hosts),
			   t->fwd.code);
		return len;
	}
	if (host) {
		/* The software path may have begun to change it. */
		if (!soft && !dead)
			ppe_test_flow_whole(t, len, odd, what);
		return len;
	}
	if (!(w->ports & BIT(t->got_port)))
		KUNIT_FAIL(test, "%s, %s: a packet %s left by port %u", what, path,
			   odd->what, t->got_port);
	i = ppe_test_flow_same(t, want);
	if (i < want && odd->ce) {
		/* The mark goes for a moment when its timer is late. */
		struct ppe_test_odd less = *odd;

		less.ce = false;
		ppe_test_packet(t->want, w, &less, true, t->id);
		if (ppe_test_flow_same(t, want) == want) {
			t->unmarked++;
			return len;
		}
		ppe_test_packet(t->want, w, odd, true, t->id);
	}
	if (want != t->got_len || i < want)
		KUNIT_FAIL(test, "%s, %s: a packet %s has %u bytes, not %u, and differs from byte %u on: %*ph, not %*ph",
			   what, path, odd->what, t->got_len, want, i,
			   (int)min(64, t->got_len), t->got, (int)min(64, want),
			   t->want);

	return len;
}

/* Connections */

/**
 * ppe_test_connect() - say how a connection looks
 * @c: the connection
 * @a: network of the one that begins it
 * @b: network of the other one
 * @v6: it is IPv6
 * @proto: IPPROTO_*
 * @nat: what the router changes
 * @i: number, for the addresses and ports
 */
void ppe_test_connect(struct ppe_test_conn *c,
		      const struct ppe_test_side *a,
		      const struct ppe_test_side *b, bool v6, u8 proto,
		      enum ppe_test_nat nat, u16 i)
{
	struct ppe_test_way *w = &c->way[0], *back = &c->way[1];
	struct flow_offload *flow = c->flow;

	memset(c, 0, sizeof(*c));
	c->flow = flow;
	c->snat = (nat >= PPE_TEST_SNAT && nat <= PPE_TEST_SNAT_PORT) ||
		  nat == PPE_TEST_TWICE;
	c->dnat = nat >= PPE_TEST_DNAT;

	w->v6 = v6;
	w->proto = proto;
	ether_addr_copy(w->in.to, a->router);
	ether_addr_copy(w->in.from, a->peer);
	w->in.vid = a->vid;
	w->in.session = a->session;
	ether_addr_copy(w->out.to, b->peer);
	ether_addr_copy(w->out.from, b->router);
	w->out.vid = b->vid;
	w->out.session = b->session;
	ppe_test_ip(&w->was.src, v6, a->net, 10 + i);
	ppe_test_ip(&w->was.dst, v6, b->net, 10 + i);
	if (proto == IPPROTO_TCP || proto == IPPROTO_UDP) {
		w->was.sport = 20000 + i;
		w->was.dport = 80;
	}
	w->is = w->was;
	if (nat == PPE_TEST_SNAT || nat == PPE_TEST_SNAT_ADDR || nat == PPE_TEST_TWICE)
		ppe_test_ip(&w->is.src, v6, b->net, 1);
	if (nat == PPE_TEST_SNAT || nat == PPE_TEST_SNAT_PORT)
		w->is.sport = 60000 - i;
	if (nat == PPE_TEST_DNAT || nat == PPE_TEST_DNAT_ADDR || nat == PPE_TEST_TWICE)
		ppe_test_ip(&w->was.dst, v6, a->net, 1);
	if (nat == PPE_TEST_DNAT || nat == PPE_TEST_DNAT_PORT)
		w->was.dport = 8000 + i;
	w->from = a->dev;
	w->to = b->dev;
	w->port = a->port;
	w->ports = b->ports;
	w->mtu = b->mtu;

	*back = *w;
	back->in = (struct ppe_test_head) {
		.vid = w->out.vid,
		.session = w->out.session,
	};
	ether_addr_copy(back->in.to, w->out.from);
	ether_addr_copy(back->in.from, w->out.to);
	back->out = (struct ppe_test_head) {
		.vid = w->in.vid,
		.session = w->in.session,
	};
	ether_addr_copy(back->out.to, w->in.from);
	ether_addr_copy(back->out.from, w->in.to);
	back->was = (struct ppe_test_ends) {
		w->is.dst, w->is.src, w->is.dport, w->is.sport,
	};
	back->is = (struct ppe_test_ends) {
		w->was.dst, w->was.src, w->was.dport, w->was.sport,
	};
	back->from = b->dev;
	back->to = a->dev;
	back->port = b->port;
	back->ports = a->ports;
	back->mtu = a->mtu;
}

/**
 * ppe_test_port_side() - a network behind a port, or an interface on it with a tag
 * @t: the flowtable
 * @port: the port
 * @net: number of the network
 * @vid: tag on the wire, or 0
 * @session: PPPoE session, or 0
 *
 * Return: the side.
 */
struct ppe_test_side ppe_test_port_side(struct ppe_test_flows *t,
					unsigned int port, u8 net,
					u16 vid, u16 session)
{
	struct ppe_test_side s = {
		.dev = ppe_test_net_port(t->n, port),
		.port = port,
		.ports = BIT(port),
		.vid = vid,
		.session = session,
		.mtu = session ? ETH_DATA_LEN - PPPOE_SES_HLEN : ETH_DATA_LEN,
		.net = net,
		.peer = { 0x02, 0, 0, 0, 0x40, net },
	};

	s.l3 = s.dev;
	ether_addr_copy(s.router, s.dev->dev_addr);

	return s;
}

/**
 * ppe_test_lane_side() - a network behind an interface of another driver
 * @dev: the interface
 * @vid: VLAN of the packets there, or 0
 * @session: their PPPoE session, or 0
 *
 * Return: the end of a connection there.
 */
struct ppe_test_side ppe_test_lane_side(struct net_device *dev, u16 vid, u16 session)
{
	struct ppe_test_side s = {
		.l3 = dev,
		.dev = dev,
		.ports = BIT(0),
		.vid = vid,
		.session = session,
		.mtu = session ? ETH_DATA_LEN - PPPOE_SES_HLEN : ETH_DATA_LEN,
		.net = 1,
	};

	ppe_test_station(s.peer, 0);
	ether_addr_copy(s.router, dev->dev_addr);

	return s;
}

/*
 * Linux 6.18 has two indexes here, of the device that sends and of the one below
 * it that hardware sends to. Newer ones have the latter only.
 */
static void ppe_test_flow_out(struct flow_offload_tuple *f,
			      const struct net_device *dev)
{
	unsigned int at;

	for (at = offsetof(struct flow_offload_tuple, out.ifidx);
	     at < offsetof(struct flow_offload_tuple, out.h_source);
	     at += sizeof(u32))
		*(u32 *)((void *)f + at) = dev->ifindex;
}

/**
 * ppe_test_flow_fill() - write what the kernel would write into the flow
 * @c: the connection
 */
void ppe_test_flow_fill(struct ppe_test_conn *c)
{
	unsigned int d;

	memset(c->flow, 0, sizeof(*c->flow));
	for (d = 0; d < 2; d++) {
		struct flow_offload_tuple *f = &c->flow->tuplehash[d].tuple;
		const struct ppe_test_way *w = &c->way[d];
		unsigned int k = 0;

		f->src_v6 = w->was.src.in6;
		f->dst_v6 = w->was.dst.in6;
		f->src_port = htons(w->was.sport);
		f->dst_port = htons(w->was.dport);
		f->l3proto = w->v6 ? AF_INET6 : AF_INET;
		f->l4proto = w->proto;
		f->iifidx = w->from->ifindex;
		if (w->in.vid) {
			f->encap[k].id = w->in.vid;
			f->encap[k++].proto = htons(ETH_P_8021Q);
		}
		if (w->in.session) {
			f->encap[k].id = w->in.session;
			f->encap[k++].proto = htons(ETH_P_PPP_SES);
		}
		f->encap_num = k;
		f->dir = d;
		f->xmit_type = FLOW_OFFLOAD_XMIT_DIRECT;
		f->mtu = w->mtu;
		ppe_test_flow_out(f, w->to);
		ether_addr_copy(f->out.h_source, w->out.from);
		ether_addr_copy(f->out.h_dest, w->out.to);
	}
	if (c->snat)
		__set_bit(NF_FLOW_SNAT, &c->flow->flags);
	if (c->dnat)
		__set_bit(NF_FLOW_DNAT, &c->flow->flags);
}

#define PPE_TEST_KEY(_t, _key, _member)					\
	do {								\
		struct nf_flow_match *__m = &(_t)->rule.match;		\
									\
		__m->dissector.used_keys |= BIT_ULL(FLOW_DISSECTOR_KEY_##_key); \
		__m->dissector.offset[FLOW_DISSECTOR_KEY_##_key] =	\
			offsetof(struct nf_flow_key, _member);		\
		memset(&__m->mask._member, 0xff, sizeof(__m->mask._member)); \
	} while (0)

/* As nf_flow_rule_match(), which is not for others to call */
static void ppe_test_rule_match(struct ppe_test_flows *t,
				const struct flow_offload_tuple *f)
{
	struct nf_flow_key *key = &t->rule.match.key;
	unsigned int i;

	memset(&t->rule.match, 0, sizeof(t->rule.match));
	PPE_TEST_KEY(t, META, meta);
	PPE_TEST_KEY(t, CONTROL, control);
	PPE_TEST_KEY(t, BASIC, basic);
	key->meta.ingress_ifindex = f->iifidx;
	key->basic.ip_proto = f->l4proto;
	for (i = 0; i < f->encap_num; i++) {
		if (f->encap[i].proto != htons(ETH_P_8021Q))
			continue;
		PPE_TEST_KEY(t, VLAN, vlan);
		key->vlan.vlan_id = f->encap[i].id;
		key->vlan.vlan_tpid = f->encap[i].proto;
	}
	if (f->l3proto == AF_INET6) {
		PPE_TEST_KEY(t, IPV6_ADDRS, ipv6);
		key->basic.n_proto = htons(ETH_P_IPV6);
		key->ipv6.src = f->src_v6;
		key->ipv6.dst = f->dst_v6;
	} else {
		PPE_TEST_KEY(t, IPV4_ADDRS, ipv4);
		key->basic.n_proto = htons(ETH_P_IP);
		key->ipv4.src = f->src_v4.s_addr;
		key->ipv4.dst = f->dst_v4.s_addr;
	}
	if (f->l4proto == IPPROTO_TCP)
		PPE_TEST_KEY(t, TCP, tcp);
	if (f->l4proto == IPPROTO_TCP || f->l4proto == IPPROTO_UDP) {
		PPE_TEST_KEY(t, PORTS, tp);
		key->tp.src = f->src_port;
		key->tp.dst = f->dst_port;
	}
}

/**
 * ppe_test_flow_call() - ask the switch as the flowtable does
 * @t: the flowtable
 * @f: the direction of a flow
 * @cmd: FLOW_CLS_*
 * @stats: is filled in, or NULL
 *
 * Return: what the driver returned.
 */
int ppe_test_flow_call(struct ppe_test_flows *t,
		       const struct flow_offload_tuple *f, int cmd,
		       struct flow_stats *stats)
{
	struct flow_cls_offload cls = {
		.command = cmd,
		.cookie = (unsigned long)f,
		.rule = cmd == FLOW_CLS_REPLACE ? t->rule.rule : NULL,
	};
	struct flow_block_cb *cb;
	int ret = -ENODEV, err;

	/* As the kernel sees it one who does it is enough. */
	list_for_each_entry(cb, &t->ft.data.flow_block.cb_list, list) {
		err = cb->cb(TC_SETUP_CLSFLOWER, &cls, cb->cb_priv);
		if (ret)
			ret = err;
	}
	if (stats)
		*stats = cls.stats;

	return ret;
}

static int ppe_test_flow_ask(struct ppe_test_flows *t, struct ppe_test_conn *c,
			     unsigned int d)
{
	struct flow_offload_tuple *f = &c->flow->tuplehash[d].tuple;
	struct flow_rule *r = t->rule.rule;
	struct flow_action_entry *a;
	int i, ret;

	ppe_test_rule_match(t, f);
	r->match.dissector = &t->rule.match.dissector;
	r->match.mask = &t->rule.match.mask;
	r->match.key = &t->rule.match.key;
	memset(r->action.entries, 0, PPE_TEST_ACTIONS * sizeof(*r->action.entries));
	r->action.num_entries = 0;
	ret = c->way[d].v6 ?
	      nf_flow_rule_route_ipv6(&init_net, c->flow, d, &t->rule) :
	      nf_flow_rule_route_ipv4(&init_net, c->flow, d, &t->rule);
	KUNIT_ASSERT_EQ(t->n->test, ret, 0);
	/* The rule holds the device it sends to. */
	flow_action_for_each(i, a, &r->action)
		if (a->id == FLOW_ACTION_REDIRECT)
			dev_put(a->dev);
	if (t->twist)
		t->twist(r);

	return ppe_test_flow_call(t, f, FLOW_CLS_REPLACE, NULL);
}

/**
 * ppe_test_flow_add() - give one direction of a connection to the switch
 * @t: the flowtable
 * @c: the connection
 * @d: the direction
 *
 * Return: what the driver returned.
 */
int ppe_test_flow_add(struct ppe_test_flows *t, struct ppe_test_conn *c,
		      unsigned int d)
{
	int ret = ppe_test_flow_ask(t, c, d);

	c->in[d] = !ret;

	return ret;
}

/**
 * ppe_test_flow_del() - take one direction of a connection back
 * @t: the flowtable
 * @c: the connection
 * @d: the direction
 *
 * Return: what the driver returned.
 */
int ppe_test_flow_del(struct ppe_test_flows *t, struct ppe_test_conn *c,
		      unsigned int d)
{
	c->in[d] = false;

	return ppe_test_flow_call(t, &c->flow->tuplehash[d].tuple,
				  FLOW_CLS_DESTROY, NULL);
}

/**
 * ppe_test_flow_ended() - has the driver ended a direction by itself?
 * @t: the flowtable
 * @c: the connection
 * @d: the direction, which is not expected in the switch any more
 *
 * Return: whether it has, soon.
 */
bool ppe_test_flow_ended(struct ppe_test_flows *t, struct ppe_test_conn *c,
			 unsigned int d)
{
	struct flow_stats stats;

	c->in[d] = false;

	return ppe_test_wait(ppe_test_flow_call(t, &c->flow->tuplehash[d].tuple,
						FLOW_CLS_STATS, &stats) == -ENOENT);
}

/**
 * ppe_test_no_flow() - frames that the driver dropped as it did not know their tag
 * @t: the flowtable
 *
 * Return: how many.
 */
u32 ppe_test_no_flow(const struct ppe_test_flows *t)
{
	const struct ppe_edma *e = t->n->hw->ppe->edma;
	unsigned int i;
	u32 sum = 0;

	for (i = 0; i < PPE_RX_RINGS; i++)
		sum += READ_ONCE(e->rxq[i].no_flow);

	return sum;
}

/**
 * ppe_test_flow_stray() - a packet hits a flow that it is not of, and ends it
 * @t: the flowtable
 * @w: how it comes in
 * @odd: what is special about it
 * @c: the connection
 * @d: the direction whose flow it hits
 * @wires: how often it leaves the switch all the same
 * @what: for messages
 *
 * The host gets it with the tag of the flow's next hop. Nobody knows its own, so the stack
 * does not get it.
 */
void ppe_test_flow_stray(struct ppe_test_flows *t, const struct ppe_test_way *w,
			 const struct ppe_test_odd *odd, struct ppe_test_conn *c,
			 unsigned int d, unsigned int wires, const char *what)
{
	struct kunit *test = t->n->test;
	u32 was = ppe_test_no_flow(t);
	unsigned int len;

	WRITE_ONCE(t->id, t->id + 1);
	t->wires = 0;
	atomic_set(&t->hosts, 0);
	atomic_set(&t->moved, 0);
	len = ppe_test_packet(t->frame, w, odd, false, t->id);
	ppe_test_flow_inject(t, w, len);
	KUNIT_EXPECT_TRUE_MSG(test, t->fwd.match, "%s: a packet %s", what, odd->what);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(ppe_test_no_flow(t) != was),
			      "%s: a packet %s, code %u", what, odd->what,
			      t->fwd.copy ?: t->fwd.code);
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_flow_ended(t, c, d), "%s: a packet %s", what,
			      odd->what);
	ppe_test_hw_sync(t->n->hw);
	ppe_test_flow_drain(t);
	KUNIT_EXPECT_EQ_MSG(test, ppe_test_no_flow(t), was + 1, "%s: a packet %s", what,
			    odd->what);
	KUNIT_EXPECT_EQ_MSG(test, atomic_read(&t->hosts) + atomic_read(&t->moved), 0,
			    "%s: a packet %s", what, odd->what);
	KUNIT_EXPECT_EQ_MSG(test, t->wires, wires, "%s: a packet %s", what, odd->what);
	ppe_test_flow_held(t, what);
}

/**
 * ppe_test_flow_new() - a connection with both directions in the switch
 * @t: the flowtable
 * @a: network of the one that begins it
 * @b: network of the other one
 * @v6: it is IPv6
 * @proto: IPPROTO_*
 * @nat: what the router changes
 *
 * Return: the connection.
 */
struct ppe_test_conn *ppe_test_flow_new(struct ppe_test_flows *t,
					const struct ppe_test_side *a,
					const struct ppe_test_side *b,
					bool v6, u8 proto,
					enum ppe_test_nat nat)
{
	struct ppe_test_conn *c = &t->conn[t->num++];
	unsigned int d;

	ppe_test_connect(c, a, b, v6, proto, nat, t->num);
	ppe_test_flow_fill(c);
	for (d = 0; d < 2; d++)
		KUNIT_EXPECT_EQ(t->n->test, ppe_test_flow_add(t, c, d), 0);

	return c;
}

/* What the switch holds */

/* Different things of one size, without holes */
struct ppe_test_set {
	unsigned int num;
	unsigned int size;
	u8 *item;
};

static void ppe_test_set_add(struct ppe_test_set *s, const void *item)
{
	unsigned int i;

	for (i = 0; i < s->num; i++)
		if (!memcmp(s->item + i * s->size, item, s->size))
			return;
	memcpy(s->item + s->num++ * s->size, item, s->size);
}

struct ppe_test_eg_key {
	u8 mac[ETH_ALEN];
	u16 session;
	u16 mtu;
};

struct ppe_test_nexthop_key {
	struct ppe_test_eg_key eg;
	u8 mac[ETH_ALEN];
	u16 vid;
	u8 kind;
	int to;
	__be32 ip;
};

/* A domain that frames are sent to through the loop */
struct ppe_test_loop_key {
	int to;
	int vid;
};

struct ppe_test_session_key {
	u8 mac[ETH_ALEN];
	u16 session;
	int to;
	int vid;
};

enum {
	PPE_TEST_SET_HOST,
	PPE_TEST_SET_MY_MAC,
	PPE_TEST_SET_EG,
	PPE_TEST_SET_PUB_IP,
	PPE_TEST_SET_NEXTHOP,
	PPE_TEST_SET_SESSION,
	PPE_TEST_SET_LOOP,
	PPE_TEST_SETS
};

/**
 * ppe_test_flow_dir() - which shaper a direction of a connection goes through
 * @t: the flowtable
 * @w: the direction
 *
 * Return: PPE_SHAPE_*.
 */
enum ppe_shape_dir ppe_test_flow_dir(const struct ppe_test_flows *t,
				     const struct ppe_test_way *w)
{
	if (t->shaped[PPE_SHAPE_UP] && w->ports == BIT(t->shaped[PPE_SHAPE_UP]))
		return PPE_SHAPE_UP;
	if (t->shaped[PPE_SHAPE_DOWN] && w->port == t->shaped[PPE_SHAPE_DOWN] &&
	    w->ports != BIT(w->port))
		return PPE_SHAPE_DOWN;

	return PPE_SHAPE_NONE;
}

static bool ppe_test_snat(const struct ppe_test_way *w)
{
	return w->is.sport != w->was.sport ||
	       memcmp(&w->is.src, &w->was.src, sizeof(w->is.src));
}

static bool ppe_test_dnat(const struct ppe_test_way *w)
{
	return w->is.dport != w->was.dport ||
	       memcmp(&w->is.dst, &w->was.dst, sizeof(w->is.dst));
}

/*
 * An entry translates one end. With two to translate, a packet goes through the switch
 * twice: with a new destination to the router once more, and from there with a new
 * source. No device is between them.
 */
static unsigned int ppe_test_rounds(const struct ppe_test_way *w, struct ppe_test_way *r)
{
	r[0] = *w;
	if (!ppe_test_snat(w) || !ppe_test_dnat(w))
		return 1;

	r[0].is.src = w->was.src;
	r[0].is.sport = w->was.sport;
	r[0].out = w->in;
	ether_addr_copy(r[0].out.from, w->in.to);
	r[0].out.from[0] ^= 0x02;
	r[0].out.vid = 0;
	r[0].to = NULL;
	r[0].ports = BIT(PPE_PORT_CPU);

	r[1] = *w;
	r[1].was = r[0].is;
	r[1].in = r[0].out;
	r[1].from = NULL;
	r[1].port = PPE_PORT_CPU;

	return 2;
}

static int ppe_test_ifindex(const struct net_device *dev)
{
	return dev ? dev->ifindex : -1;
}

static void ppe_test_flow_needs(struct ppe_test_flows *t,
				struct ppe_test_set *set,
				const struct ppe_test_way *w)
{
	const u32 *first = ppe_model_entry(t->n->hw->m, PPE_TBL_PUB_IP, 0);
	struct ppe_test_session_key session = {
		.session = w->out.session,
		.to = ppe_test_ifindex(w->to),
		.vid = w->out.vid,
	}, from = {
		.session = w->in.session,
		.to = ppe_test_ifindex(w->from),
		.vid = w->in.vid,
	};
	struct ppe_test_nexthop_key nh;
	__be32 pub_ip;
	bool snat = ppe_test_snat(w), dnat = ppe_test_dnat(w);
	struct {
		union nf_inet_addr ip;
		u32 v6;
	} host = { w->was.src, w->v6 };

	/* It is compared as a whole. */
	memset(&nh, 0, sizeof(nh));
	nh.vid = w->out.vid;
	nh.to = ppe_test_ifindex(w->to);
	ether_addr_copy(nh.eg.mac, w->out.from);
	nh.eg.session = w->out.session;
	nh.eg.mtu = w->mtu;
	ether_addr_copy(nh.mac, w->out.to);
	nh.kind = snat ? 1 : dnat ? 2 : 0;
	nh.ip = snat ? w->is.src.ip : dnat ? w->is.dst.ip : 0;
	pub_ip = nh.ip;
	/* It names a public address by its number, and has 0 without one too. */
	if (snat && nh.ip == htonl(*first)) {
		nh.kind = 0;
		nh.ip = 0;
	}
	ether_addr_copy(session.mac, w->out.to);
	ether_addr_copy(from.mac, w->in.from);
	if (ppe_test_flow_dir(t, w) == PPE_SHAPE_DOWN)
		ppe_test_set_add(&set[PPE_TEST_SET_LOOP],
				 &(struct ppe_test_loop_key) { ppe_test_ifindex(w->to),
							       w->out.vid });

	ppe_test_set_add(&set[PPE_TEST_SET_HOST], &host);
	ppe_test_set_add(&set[PPE_TEST_SET_MY_MAC], w->in.to);
	ppe_test_set_add(&set[PPE_TEST_SET_EG], &nh.eg);
	if (snat)
		ppe_test_set_add(&set[PPE_TEST_SET_PUB_IP], &pub_ip);
	ppe_test_set_add(&set[PPE_TEST_SET_NEXTHOP], &nh);
	/* The switch looks for no flow in a session that it does not know. */
	if (w->out.session && !(w->ports & t->one_way))
		ppe_test_set_add(&set[PPE_TEST_SET_SESSION], &session);
	if (w->in.session)
		ppe_test_set_add(&set[PPE_TEST_SET_SESSION], &from);
}

/* An entry that somebody else has. The word is not one of an IPv4 flow. */
#define PPE_TEST_ALIEN		0xa11e4a11

/**
 * ppe_test_entries() - count the entries of a table that are not zero
 * @t: the flowtable
 * @id: PPE_TBL_*
 * @first: entry to begin with
 *
 * Return: how many.
 */
unsigned int ppe_test_entries(struct ppe_test_flows *t,
			      enum ppe_tbl_id id, unsigned int first)
{
	struct ppe_model *m = t->n->hw->m;
	unsigned int i, n = 0;

	for (i = first; i < m->ppe->tbl[id].count; i++)
		n += !!memchr_inv(ppe_model_entry(m, id, i), 0,
				  m->words[id] * sizeof(u32));

	return n;
}

#define ppe_test_count_is(_t, _is, _should, _of)			\
	KUNIT_EXPECT_EQ_MSG((_t)->n->test, _is, _should, "%s: %s", what, _of)

/**
 * ppe_test_flow_held() - everything in the switch is there for a flow
 * @t: the flowtable
 * @what: for messages
 */
void ppe_test_flow_held(struct ppe_test_flows *t, const char *what)
{
	static const unsigned int size[PPE_TEST_SETS] = {
		[PPE_TEST_SET_HOST] = sizeof(union nf_inet_addr) + sizeof(u32),
		[PPE_TEST_SET_MY_MAC] = ETH_ALEN,
		[PPE_TEST_SET_EG] = sizeof(struct ppe_test_eg_key),
		[PPE_TEST_SET_PUB_IP] = sizeof(__be32),
		[PPE_TEST_SET_NEXTHOP] = sizeof(struct ppe_test_nexthop_key),
		[PPE_TEST_SET_SESSION] = sizeof(struct ppe_test_session_key),
		[PPE_TEST_SET_LOOP] = sizeof(struct ppe_test_loop_key),
	};
	struct ppe_model *m = t->n->hw->m;
	struct ppe *ppe = t->n->hw->ppe;
	struct ppe_test_set set[PPE_TEST_SETS] = {};
	unsigned int i, d, k, n, flows = 0, want = 0, hops, lanes = 0;
	struct ppe_test_way rounds[2];
	struct kunit *test = t->n->test;
	struct ppe_flow4 e;
	unsigned long *hop;

	for (i = 0; i < PPE_TEST_SETS; i++) {
		set[i].size = size[i];
		set[i].item = kunit_kcalloc(test, 4 * t->num + 1, size[i],
					    GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, set[i].item);
	}
	hop = kunit_kcalloc(test, BITS_TO_LONGS(ppe->tbl[PPE_TBL_NEXTHOP].count),
			    sizeof(*hop), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hop);
	for (i = 0; i < t->num; i++)
		for (d = 0; d < 2; d++)
			if (t->conn[i].in[d]) {
				n = ppe_test_rounds(&t->conn[i].way[d], rounds);
				want += n;
				for (k = 0; k < n; k++)
					ppe_test_flow_needs(t, set, &rounds[k]);
			}

	for (i = 0; i < ppe->tbl[PPE_TBL_FLOW_FLAT].count; i++)
		if (m->flow[i][0] & BIT(0) && m->flow[i][4] != PPE_TEST_ALIEN) {
			flows++;
			/* It is in the same place for IPv6. */
			ppe_unpack_flow4(m->flow[i], &e);
			__set_bit(e.nexthop, hop);
			i += !!(m->flow[i][0] & BIT(1));
		}
	ppe_test_count_is(t, flows, want, "flows");
	for (i = 0, flows = 0; i < ppe->tbl[PPE_TBL_HOST_FLAT].count; i++)
		flows += m->host[i][0] & BIT(0);
	ppe_test_count_is(t, flows, set[PPE_TEST_SET_HOST].num, "source addresses");

	ppe_test_count_is(t, ppe_test_entries(t, PPE_TBL_MY_MAC, 0),
			  set[PPE_TEST_SET_MY_MAC].num, "addresses of the router");
	ppe_test_count_is(t, ppe_res_used(ppe, PPE_RES_MY_MAC),
			  set[PPE_TEST_SET_MY_MAC].num + t->n->taken[PPE_RES_MY_MAC],
			  "addresses of the router in use");
	ppe_test_count_is(t, ppe_test_entries(t, PPE_TBL_EG_L3_IF, 0),
			  set[PPE_TEST_SET_EG].num, "egress interfaces");
	/* The entries in front of these are the domains'. */
	ppe_test_count_is(t, ppe_test_entries(t, PPE_TBL_IN_L3_IF, PPE_VSI_NOWHERE),
			  set[PPE_TEST_SET_EG].num, "sizes of egress interfaces");
	ppe_test_count_is(t, ppe_res_used(ppe, PPE_RES_EG_L3_IF),
			  set[PPE_TEST_SET_EG].num + t->n->taken[PPE_RES_EG_L3_IF],
			  "egress interfaces in use");
	ppe_test_count_is(t, ppe_test_entries(t, PPE_TBL_PUB_IP, 0),
			  set[PPE_TEST_SET_PUB_IP].num, "public addresses");
	ppe_test_count_is(t, ppe_res_used(ppe, PPE_RES_PUB_IP),
			  set[PPE_TEST_SET_PUB_IP].num + t->n->taken[PPE_RES_PUB_IP],
			  "public addresses in use");
	/*
	 * A next hop also names a queue of the shaper. Which one a flow has there
	 * is not for this test, but there are only those that a flow uses.
	 */
	hops = bitmap_weight(hop, ppe->tbl[PPE_TBL_NEXTHOP].count);
	if (!t->shaped[PPE_SHAPE_UP] && !t->shaped[PPE_SHAPE_DOWN])
		ppe_test_count_is(t, hops, set[PPE_TEST_SET_NEXTHOP].num, "next hops of flows");
	KUNIT_EXPECT_GE_MSG(test, hops, set[PPE_TEST_SET_NEXTHOP].num, "%s", what);
	ppe_test_count_is(t, ppe_test_entries(t, PPE_TBL_NEXTHOP, 0), hops, "next hops");
	ppe_test_count_is(t, ppe_res_used(ppe, PPE_RES_NEXTHOP),
			  hops + t->n->taken[PPE_RES_NEXTHOP], "next hops in use");
	ppe_test_count_is(t, ppe_test_entries(t, PPE_TBL_PPPOE_SESSION, 0),
			  set[PPE_TEST_SET_SESSION].num, "PPPoE sessions");
	ppe_test_count_is(t, ppe_test_entries(t, PPE_TBL_PPPOE_EXT, 0),
			  set[PPE_TEST_SET_SESSION].num, "second words of sessions");
	ppe_test_count_is(t, ppe_test_entries(t, PPE_TBL_PPPOE_EXT1, 0),
			  set[PPE_TEST_SET_SESSION].num, "third words of sessions");
	/* 8 sets of 8 queues, and interfaces of other devices */
	for (i = 0; i < PPE_TEST_DEVS; i++)
		lanes += t->n->dev[i] && ppe_test_lane_number(t->n, t->n->dev[i]);
	ppe_test_count_is(t, ppe_res_used(ppe, PPE_RES_VPORT),
			  PPE_TEST_KEPT + lanes + t->n->taken[PPE_RES_VPORT] +
			  64 * (!!t->shaped[PPE_SHAPE_UP] + !!t->shaped[PPE_SHAPE_DOWN]),
			  "port numbers in use");
	ppe_test_count_is(t, ppe_res_used(ppe, PPE_RES_XLT_LOOP),
			  set[PPE_TEST_SET_LOOP].num + t->n->taken[PPE_RES_XLT_LOOP],
			  "tags of the loop in use");

	kunit_kfree(test, hop);
	for (i = 0; i < PPE_TEST_SETS; i++)
		kunit_kfree(test, set[i].item);
}

/**
 * ppe_test_flow_check() - the switch forwards what it has, the host gets the rest
 * @t: the flowtable
 * @what: for messages
 */
void ppe_test_flow_check(struct ppe_test_flows *t, const char *what)
{
	static const struct ppe_test_odd last = { "with TTL 1", .ttl = 1, .host = true };
	unsigned int i, d;

	ppe_test_flow_held(t, what);
	for (i = 0; i < t->num; i++)
		for (d = 0; d < 2; d++) {
			ppe_test_flow_send(t, &t->conn[i].way[d], &ppe_test_odds[0],
					   false, !t->conn[i].in[d], what);
			ppe_test_flow_send(t, &t->conn[i].way[d], &last, false, true, what);
			KUNIT_EXPECT_EQ_MSG(t->n->test, t->fwd.hit, t->conn[i].in[d], "%s", what);
		}
	KUNIT_EXPECT_EQ_MSG(t->n->test, t->n->hw->m->edma.bad, 0, "%s: %s", what,
			    t->n->hw->m->edma.why);
}

/* A number that the list of flows has behind a word */
static u32 ppe_test_flow_shown(struct ppe_test_flows *t, const char *word)
{
	struct kunit *test = t->n->test;
	struct seq_file s = { .size = 8 * PAGE_SIZE };
	const char *at;
	u32 val = U32_MAX;

	s.buf = kunit_kzalloc(test, s.size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s.buf);
	ppe_flow_show(t->n->hw->ppe, &s);
	KUNIT_EXPECT_FALSE(test, seq_has_overflowed(&s));
	at = strnstr(s.buf, word, s.count);
	KUNIT_ASSERT_NOT_NULL_MSG(test, at, "no %s", word);
	KUNIT_EXPECT_EQ_MSG(test, sscanf(at + strlen(word), " %u", &val), 1,
			    "%s", word);
	kunit_kfree(test, s.buf);

	return val;
}

/* The flowtable */

/* The driver goes away before the flowtable. */
static void ppe_test_block_gone(struct flow_block_cb *cb)
{
	list_del(&cb->list);
	list_del(&cb->driver_list);
	flow_block_cb_free(cb);
}

static int ppe_test_block_cmd(struct ppe_test_flows *t, struct net_device *dev,
			      enum flow_block_command cmd,
			      enum flow_block_binder_type binder)
{
	struct flow_block_offload bo = {
		.command = cmd,
		.binder_type = binder,
		.net = &init_net,
		.block = &t->ft.data.flow_block,
		.cb_list_head = &t->ft.data.flow_block.cb_list,
	};
	struct flow_block_cb *cb, *next;
	int ret;

	INIT_LIST_HEAD(&bo.cb_list);
	if (dev->netdev_ops->ndo_setup_tc)
		ret = dev->netdev_ops->ndo_setup_tc(dev, TC_SETUP_FT, &bo);
	else
		ret = min(flow_indr_dev_setup_offload(dev, NULL, TC_SETUP_FT, &t->ft.data, &bo,
						      ppe_test_block_gone), 0);
	if (cmd == FLOW_BLOCK_BIND) {
		list_splice(&bo.cb_list, &t->ft.data.flow_block.cb_list);
		return ret;
	}
	list_for_each_entry_safe(cb, next, &bo.cb_list, list) {
		list_del(&cb->list);
		flow_block_cb_free(cb);
	}

	return ret;
}

static int ppe_test_bind(struct ppe_test_flows *t, struct net_device *dev,
			 bool on)
{
	enum flow_block_command cmd = on ? FLOW_BLOCK_BIND : FLOW_BLOCK_UNBIND;

	if (t->real)
		return nf_flow_table_offload_setup(&t->ft.data, dev, cmd);

	return ppe_test_block_cmd(t, dev, cmd,
				  FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS);
}

static int ppe_test_flow_action(struct net *net, struct flow_offload *flow,
				enum flow_offload_tuple_dir dir,
				struct nf_flow_rule *rule)
{
	return flow->tuplehash[dir].tuple.l3proto == AF_INET6 ?
	       nf_flow_rule_route_ipv6(net, flow, dir, rule) :
	       nf_flow_rule_route_ipv4(net, flow, dir, rule);
}

static const struct nf_flowtable_type ppe_test_flow_type = {
	.family = NFPROTO_INET,
	.action = ppe_test_flow_action,
};

/* A device of the flowtable, and whether the switch has been asked for its flows */
struct ppe_test_hook {
	struct nf_hook_ops ops;
	bool bound;
};

/**
 * ppe_test_flow_device() - a device joins the flowtable
 * @t: the flowtable
 * @dev: the device
 * @port: it can offload
 */
void ppe_test_flow_device(struct ppe_test_flows *t, struct net_device *dev,
			  bool port)
{
	struct ppe_test_hook *hook = kzalloc_obj(*hook);
	int ret;

	KUNIT_ASSERT_NOT_NULL(t->n->test, hook);
	hook->ops = (struct nf_hook_ops) {
		.hook = ppe_test_flow_hook,
		.dev = dev,
		.priv = t,
		.pf = NFPROTO_NETDEV,
		.hooknum = NF_NETDEV_INGRESS,
		.hook_ops_type = NF_HOOK_OP_NFT_FT,
	};
	ret = nf_register_net_hook(&init_net, &hook->ops);
	if (ret)
		kfree(hook);
	KUNIT_ASSERT_EQ(t->n->test, ret, 0);
	list_add_tail(&hook->ops.list, &t->hook.ops_list);
	if (!port)
		return;
	KUNIT_ASSERT_EQ(t->n->test, ppe_test_bind(t, dev, true), 0);
	hook->bound = true;
}

static void ppe_test_flow_hook_del(struct ppe_test_flows *t,
				   struct nf_hook_ops *ops)
{
	struct ppe_test_hook *hook = container_of(ops, struct ppe_test_hook, ops);

	if (hook->bound)
		KUNIT_EXPECT_EQ(t->n->test, ppe_test_bind(t, ops->dev, false), 0);
	list_del(&ops->list);
	nf_unregister_net_hook(&init_net, ops);
	kfree_rcu(hook, ops.rcu);
}

/**
 * ppe_test_flow_nodevice() - the device that came last leaves the flowtable
 * @t: the flowtable
 */
void ppe_test_flow_nodevice(struct ppe_test_flows *t)
{
	ppe_test_flow_hook_del(t, list_last_entry(&t->hook.ops_list,
						  struct nf_hook_ops, list));
}

static void ppe_test_flows_free(void *data)
{
	struct ppe_test_flows *t = data;

	while (!list_empty(&t->hook.ops_list))
		ppe_test_flow_nodevice(t);
	if (t->real)
		nf_flow_table_free(&t->ft.data);
	synchronize_rcu();
}

/*
 * A flowtable without devices. With @real the kernel runs it, otherwise the test
 * asks the switch itself.
 */
static struct ppe_test_flows *ppe_test_flows_start(struct ppe_test_net *n,
						   bool real, unsigned int max)
{
	struct kunit *test = n->test;
	struct ppe_test_flows *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, t);
	t->n = n;
	t->conn = kunit_kcalloc(test, max, sizeof(*t->conn), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->conn);
	INIT_LIST_HEAD(&t->hook.ops_list);
	INIT_LIST_HEAD(&t->ft.hook_list);
	list_add(&t->hook.list, &t->ft.hook_list);
	if (real) {
		t->ft.data.flags = NF_FLOWTABLE_HW_OFFLOAD;
		t->ft.data.type = &ppe_test_flow_type;
		write_pnet(&t->ft.data.net, &init_net);
		KUNIT_ASSERT_EQ(test, nf_flow_table_init(&t->ft.data), 0);
		t->real = true;
	} else {
		flow_block_init(&t->ft.data.flow_block);
		t->rule.rule = kunit_kzalloc(test, struct_size(t->rule.rule,
							       action.entries,
							       PPE_TEST_ACTIONS),
					     GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, t->rule.rule);
		for (i = 0; i < max; i++) {
			t->conn[i].flow = kunit_kzalloc(test,
							sizeof(*t->conn[i].flow),
							GFP_KERNEL);
			KUNIT_ASSERT_NOT_NULL(test, t->conn[i].flow);
		}
	}
	ppe_test_at_end(n->hw, ppe_test_flows_free, t);

	return t;
}

/**
 * ppe_test_flows_ports() - a flowtable of open ports
 * @test: the test
 * @ports: the ports
 * @max: connections there can be
 *
 * Return: the flowtable.
 */
struct ppe_test_flows *ppe_test_flows_ports(struct kunit *test,
					    u8 ports, unsigned int max)
{
	struct ppe_test_net *n = ppe_test_net_start(test, ports);
	struct ppe_test_flows *t = ppe_test_flows_start(n, false, max);
	unsigned int i;

	for (i = 1; i < PPE_PORTS; i++)
		if (ports & BIT(i))
			ppe_test_flow_device(t, ppe_test_net_port(n, i), true);

	return t;
}

/**
 * ppe_test_flows_empty() - take all connections back
 * @t: the flowtable
 */
void ppe_test_flows_empty(struct ppe_test_flows *t)
{
	unsigned int i, d;

	for (i = 0; i < t->num; i++)
		for (d = 0; d < 2; d++)
			if (t->conn[i].in[d])
				KUNIT_EXPECT_EQ(t->n->test,
						ppe_test_flow_del(t, &t->conn[i], d), 0);
	ppe_test_flow_held(t, "at the end");
	t->num = 0;
}

/**
 * ppe_test_flows_stop() - end what ppe_test_flows_ports() has begun
 * @t: the flowtable
 */
void ppe_test_flows_stop(struct ppe_test_flows *t)
{
	struct ppe_test_net *n = t->n;

	if (!t->real)
		ppe_test_flows_empty(t);
	ppe_test_end_now(n->hw, ppe_test_flows_free, t);
	ppe_test_net_stop(n);
}

/* Flows made by hand */

/* Every kind of NAT, and every kind of packet */
static void ppe_test_flow_nat(struct kunit *test)
{
	static const u8 protos[] = {
		IPPROTO_TCP, IPPROTO_UDP, IPPROTO_GRE, IPPROTO_ESP,
	};
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 64);
	struct ppe_test_side a = ppe_test_port_side(t, 2, 1, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(t, 5, 2, 0, 0);
	unsigned int v6, p, nat, i, d, k, entries = 0;

	for (v6 = 0; v6 < 2; v6++)
		for (p = 0; p < ARRAY_SIZE(protos); p++)
			for (nat = PPE_TEST_ROUTE; nat < PPE_TEST_NATS; nat++) {
				/* The kernel has no action for these. */
				if (nat && (v6 || p > 1))
					break;
				ppe_test_flow_new(t, &a, &b, v6, protos[p], nat);
				entries += nat == PPE_TEST_TWICE ? 4 : 2;
			}
	ppe_test_flow_check(t, "NAT");
	KUNIT_EXPECT_EQ(test, ppe_test_flow_shown(t, "flows"), entries);

	for (i = 0; i < t->num; i++)
		for (d = 0; d < 2; d++)
			for (k = 1; k < ARRAY_SIZE(ppe_test_odds); k++) {
				const struct ppe_test_odd *odd = &ppe_test_odds[k];
				const struct ppe_test_way *w = &t->conn[i].way[d];

				if ((odd->proto && odd->proto != w->proto) ||
				    (w->v6 && (odd->no_sum || odd->bad_sum)))
					continue;
				ppe_test_flow_send(t, w, odd, false, odd->host,
						   "NAT");
			}
	ppe_test_flows_stop(t);
}

static struct flow_action_entry *ppe_test_action(struct flow_rule *r, int id,
						 unsigned int nth)
{
	struct flow_action_entry *a;
	int i;

	flow_action_for_each(i, a, &r->action)
		if (a->id == id && !nth--)
			return a;

	/* A new one, at the end */
	i = r->action.num_entries++;
	a = &r->action.entries[i];
	a->id = id;

	return a;
}

#define PPE_TEST_TWIST(_name, _code)					\
	static void ppe_test_twist_##_name(struct flow_rule *r)		\
	{								\
		struct flow_dissector *d = r->match.dissector;		\
		struct nf_flow_key *key = r->match.key;			\
		struct flow_action_entry *a = r->action.entries;	\
									\
		(void)d;						\
		(void)key;						\
		(void)a;						\
		_code;							\
	}

#define PPE_TEST_NO_KEY(_key)	(d->used_keys &= ~BIT_ULL(FLOW_DISSECTOR_KEY_##_key))
#define PPE_TEST_MANGLE(_n)	ppe_test_action(r, FLOW_ACTION_MANGLE, _n)->mangle

PPE_TEST_TWIST(cvlan, d->used_keys |= BIT_ULL(FLOW_DISSECTOR_KEY_CVLAN))
PPE_TEST_TWIST(no_meta, PPE_TEST_NO_KEY(META))
PPE_TEST_TWIST(no_basic, PPE_TEST_NO_KEY(BASIC))
PPE_TEST_TWIST(no_addr, PPE_TEST_NO_KEY(IPV4_ADDRS))
PPE_TEST_TWIST(no_ports, PPE_TEST_NO_KEY(PORTS))
PPE_TEST_TWIST(stag, key->vlan.vlan_tpid = htons(ETH_P_8021AD))
PPE_TEST_TWIST(eth_odd, PPE_TEST_MANGLE(0).offset = 2)
PPE_TEST_TWIST(eth_far, PPE_TEST_MANGLE(0).offset = 12)
PPE_TEST_TWIST(ip_mask, PPE_TEST_MANGLE(4).mask = htonl(0xff))
PPE_TEST_TWIST(ip_at, PPE_TEST_MANGLE(4).offset = offsetof(struct iphdr, ttl))
PPE_TEST_TWIST(ip_near, PPE_TEST_MANGLE(4).offset = offsetof(struct iphdr, daddr) + 4)
PPE_TEST_TWIST(l4_at, PPE_TEST_MANGLE(5).offset = 4)
PPE_TEST_TWIST(l4_kind, PPE_TEST_MANGLE(5).htype = FLOW_ACT_MANGLE_UNSPEC)
PPE_TEST_TWIST(ip6, PPE_TEST_MANGLE(4).htype = FLOW_ACT_MANGLE_HDR_TYPE_IP6)
PPE_TEST_TWIST(push_twice,
	       ppe_test_action(r, FLOW_ACTION_VLAN_PUSH, 1)->vlan.proto =
	       htons(ETH_P_8021Q))
PPE_TEST_TWIST(push_stag,
	       ppe_test_action(r, FLOW_ACTION_VLAN_PUSH, 0)->vlan.proto =
	       htons(ETH_P_8021AD))
PPE_TEST_TWIST(drop, ppe_test_action(r, FLOW_ACTION_DROP, 0))
PPE_TEST_TWIST(no_in, key->meta.ingress_ifindex = 0x7fffffff)
/* The device that the rule names, and not the flow */
static int ppe_test_in;
PPE_TEST_TWIST(in, key->meta.ingress_ifindex = ppe_test_in)
PPE_TEST_TWIST(foreign_in, key->meta.ingress_ifindex = init_net.loopback_dev->ifindex)
PPE_TEST_TWIST(other_vid, key->vlan.vlan_id = 11)
PPE_TEST_TWIST(no_out, ppe_test_action(r, FLOW_ACTION_REDIRECT, 0)->id =
	       FLOW_ACTION_CSUM)
PPE_TEST_TWIST(foreign_out, ppe_test_action(r, FLOW_ACTION_REDIRECT, 0)->dev =
	       init_net.loopback_dev)
PPE_TEST_TWIST(no_dest, (a[2].mangle.val = 0, a[3].mangle.val = 0))
PPE_TEST_TWIST(group, a[2].mangle.val |= htonl(BIT(24)))

/* The addresses of an IPv6 packet stay, and one word that IPv4 has changes, or the ports. */
static void ppe_test_twist_v6(struct flow_rule *r, unsigned int offset, bool word)
{
	struct flow_action_entry *a;
	int i;

	flow_action_for_each(i, a, &r->action) {
		if (a->id != FLOW_ACTION_MANGLE ||
		    (a->mangle.htype != FLOW_ACT_MANGLE_HDR_TYPE_IP6 &&
		     a->mangle.htype != FLOW_ACT_MANGLE_HDR_TYPE_TCP))
			continue;
		if (word && a->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_IP6) {
			a->mangle.htype = FLOW_ACT_MANGLE_HDR_TYPE_IP4;
			a->mangle.offset = offset;
			a->mangle.mask = 0;
			word = false;
		} else if (offset || a->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_IP6) {
			a->id = FLOW_ACTION_CSUM;
		}
	}
}

static void ppe_test_twist_v6_src(struct flow_rule *r)
{
	ppe_test_twist_v6(r, offsetof(struct iphdr, saddr), true);
}

static void ppe_test_twist_v6_dst(struct flow_rule *r)
{
	ppe_test_twist_v6(r, offsetof(struct iphdr, daddr), true);
}

static void ppe_test_twist_v6_ports(struct flow_rule *r)
{
	ppe_test_twist_v6(r, 0, false);
}

/* What the switch cannot do, and what it says about it */
/* A route that finds a neighbour of its device if there is one */
static struct neighbour *ppe_test_dst_neigh(const struct dst_entry *dst,
					    struct sk_buff *skb,
					    const void *daddr)
{
	return neigh_lookup(&arp_tbl, daddr, dst->dev);
}

static struct dst_ops ppe_test_dst_ops = {
	.family = AF_INET,
	.neigh_lookup = ppe_test_dst_neigh,
};

static void ppe_test_flow_refused(struct kunit *test)
{
	static const struct {
		const char *what;
		const char *why;
		void (*twist)(struct flow_rule *r);
		bool vlan;
		bool v6;
		enum ppe_test_nat nat;
	} rows[] = {
		{ "two tags", "match", ppe_test_twist_cvlan },
		{ "no device", "match", ppe_test_twist_no_meta },
		{ "no protocol", "match", ppe_test_twist_no_basic },
		{ "no address", "match", ppe_test_twist_no_addr },
		{ "no ports", "match", ppe_test_twist_no_ports },
		{ "an S-tag", "match", ppe_test_twist_stag, .vlan = true },
		{ "a change at an odd place", "action", ppe_test_twist_eth_odd },
		{ "a change behind the addresses", "action", ppe_test_twist_eth_far },
		{ "a part of an address", "action", ppe_test_twist_ip_mask,
		  .nat = PPE_TEST_SNAT },
		{ "a new TTL", "action", ppe_test_twist_ip_at, .nat = PPE_TEST_SNAT },
		{ "a new option", "action", ppe_test_twist_ip_near,
		  .nat = PPE_TEST_SNAT },
		{ "a new sequence number", "action", ppe_test_twist_l4_at,
		  .nat = PPE_TEST_SNAT },
		{ "a change of an unknown header", "action", ppe_test_twist_l4_kind,
		  .nat = PPE_TEST_SNAT },
		{ "two new tags", "action", ppe_test_twist_push_twice, .vlan = true },
		{ "a new S-tag", "action", ppe_test_twist_push_stag, .vlan = true },
		{ "no way on", "action", ppe_test_twist_drop },
		{ "a device that is gone", "ingress_interface", ppe_test_twist_no_in },
		{ "somebody else's device", "ingress_interface",
		  ppe_test_twist_foreign_in },
		{ "a VLAN without an interface", "ingress_interface",
		  ppe_test_twist_other_vid, .vlan = true },
		{ "no device to send to", "egress_device", ppe_test_twist_no_out },
		{ "somebody else's device to send to", "egress_device",
		  ppe_test_twist_foreign_out },
		{ "no address to send to", "egress_device", ppe_test_twist_no_dest },
		{ "a group to send to", "egress_device", ppe_test_twist_group },
		{ "a new IPv6 address", "ipv6_nat", ppe_test_twist_ip6,
		  .nat = PPE_TEST_SNAT },
		{ "new ports with IPv6", "ipv6_nat", NULL, .v6 = true,
		  .nat = PPE_TEST_SNAT_PORT },
		{ "only new ports with IPv6", "ipv6_nat", ppe_test_twist_v6_ports,
		  .v6 = true, .nat = PPE_TEST_SNAT_PORT },
		{ "a source of IPv4 with IPv6", "ipv6_nat", ppe_test_twist_v6_src,
		  .v6 = true, .nat = PPE_TEST_SNAT_PORT },
		{ "a destination of IPv4 with IPv6", "ipv6_nat", ppe_test_twist_v6_dst,
		  .v6 = true, .nat = PPE_TEST_SNAT_PORT },
	};
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 2);
	struct ppe_test_net *n = t->n;
	struct ppe_test_side a, v, b;
	struct ppe_test_conn *c = &t->conn[0];
	struct dst_entry *route;
	unsigned int i, again;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan",
						&vid10, 1, ppe_test_net_port(n, 2)),
			0);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 2, "vlan",
						&vid10, 1, ppe_test_net_port(n, 5)),
			0);
	ppe_test_settled(n);
	a = ppe_test_port_side(t, 2, 1, 0, 0);

	t->num = 1;
	for (i = 0; i < ARRAY_SIZE(rows); i++) {
		v = ppe_test_port_side(t, 2, 1, 10, 0);
		b = ppe_test_port_side(t, 5, 2, rows[i].vlan ? 10 : 0, 0);
		ppe_test_connect(c, rows[i].vlan ? &v : &a, &b, rows[i].v6,
				 IPPROTO_TCP, rows[i].nat, i);
		ppe_test_flow_fill(c);
		/* An unwelcome change takes away what was there. */
		for (again = 0; again < 2; again++) {
			u32 was = ppe_test_flow_shown(t, rows[i].why);

			t->twist = rows[i].twist;
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, c, 0),
					    -EOPNOTSUPP, "%s", rows[i].what);
			t->twist = NULL;
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_shown(t, rows[i].why),
					    was + 1, "%s", rows[i].what);
			ppe_test_flow_check(t, rows[i].what);
			/* The kernel's own rule may be one that is refused. */
			if (!rows[i].twist || rows[i].v6)
				break;
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, c, 0), 0,
					    "%s", rows[i].what);
		}
		if (c->in[0])
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, c, 0), 0);
	}

	/* The rule may have a protocol that has no ports to show. */
	ppe_test_connect(c, &a, &b, false, IPPROTO_GRE, PPE_TEST_ROUTE, 0);
	ppe_test_flow_fill(c);
	c->flow->tuplehash[1].tuple.xmit_type = FLOW_OFFLOAD_XMIT_NEIGH;
	memset(c->flow->tuplehash[1].tuple.out.h_source, 0xaa, ETH_ALEN);
	route = kunit_kzalloc(test, sizeof(*route), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, route);
	route->ops = &ppe_test_dst_ops;
	route->dev = a.dev;
	c->flow->tuplehash[1].tuple.dst_cache = route;
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), 0);
		ppe_test_flow_check(t, i ? "with a neighbour" :
				    "with the address of the device");
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, c, 0), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_neigh(n, a.dev, false,
						     &c->way[0].was.src, a.peer), 0);
	}
	KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, c, 0), -ENOENT);

	/* Answers that are encrypted go to the address of the device as well. */
	c->flow->tuplehash[1].tuple.xmit_type = FLOW_OFFLOAD_XMIT_XFRM;
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), 0);
	ppe_test_flow_check(t, "without a neighbour");
	KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, c, 0), 0);

	/* Nobody knows who sends the packets of a session, or at which device they arrive. */
	for (i = 0; i < 2; i++) {
		struct flow_offload_tuple *f = &c->flow->tuplehash[0].tuple;
		u32 was = ppe_test_flow_shown(t, "ingress_interface");

		if (i) {
			f->encap_num = 0;
			f->iifidx = INT_MAX;
			t->twist = ppe_test_twist_in;
		} else {
			f->encap[0].id = 5;
			f->encap[0].proto = htons(ETH_P_PPP_SES);
			f->encap_num = 1;
		}
		ppe_test_in = a.dev->ifindex;
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), -EOPNOTSUPP);
		t->twist = NULL;
		KUNIT_EXPECT_EQ(test, ppe_test_flow_shown(t, "ingress_interface"), was + 1);
		ppe_test_flow_check(t, i ? "no device" : "no server");
	}

	ppe_test_flows_empty(t);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 2);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/*
 * Where an IPQ8074 has put random flows, and the hash that this half of the table had: 0 is CRC
 * and 1 XOR.
 */
static const struct {
	u16 row;
	u8 hash;
	struct ppe_flow6 flow;
} ppe_test_rows[] = {
	{ 1956, 1, { .proto = 2, .host = 4497, .sport = 15288, .dport = 3218,
		.daddr = { 0x0cafbefc } } },
	{ 881, 1, { .proto = 2, .host = 2065, .sport = 53986, .dport = 7042,
		.daddr = { 0xa2052560 } } },
	{ 2417, 1, { .proto = 2, .host = 4276, .sport = 46537, .dport = 40689,
		.daddr = { 0xac291a07 } } },
	{ 3936, 1, { .proto = 2, .host = 3580, .sport = 21401, .dport = 11556,
		.daddr = { 0x84a8ab8d } } },
	{ 282, 1, { .proto = 2, .host = 100, .sport = 17398, .dport = 44090,
		.daddr = { 0xb48cb5e9 } } },
	{ 408, 1, { .proto = 1, .host = 3352, .sport = 24662, .dport = 28217,
		.daddr = { 0x73fd8ccb } } },
	{ 3273, 1, { .proto = 2, .host = 28, .sport = 54582, .dport = 5723,
		.daddr = { 0x83d8ad23 } } },
	{ 544, 1, { .proto = 1, .host = 313, .sport = 15144, .dport = 46889,
		.daddr = { 0xaafee200 } } },
	{ 2429, 1, { .proto = 2, .host = 5256, .sport = 63233, .dport = 59639,
		.daddr = { 0x9c318607 } } },
	{ 3853, 1, { .proto = 2, .host = 3232, .sport = 3142, .dport = 48859,
		.daddr = { 0xdbcf2222 } } },
	{ 404, 1, { .proto = 2, .host = 2332, .sport = 43803, .dport = 23917,
		.daddr = { 0x05b7a573 } } },
	{ 3349, 1, { .proto = 2, .host = 2513, .sport = 10071, .dport = 14958,
		.daddr = { 0xa2e09c21 } } },
	{ 1460, 1, { .proto = 1, .host = 4628, .sport = 35909, .dport = 7110,
		.daddr = { 0xa53ed654 } } },
	{ 269, 1, { .proto = 2, .host = 3416, .sport = 6587, .dport = 51060,
		.daddr = { 0x64578e20 } } },
	{ 596, 1, { .proto = 2, .host = 1549, .sport = 23917, .dport = 43803,
		.daddr = { 0xc64d7e1b } } },
	{ 2892, 1, { .proto = 2, .host = 2464, .sport = 19239, .dport = 49678,
		.daddr = { 0x9e0dc2f9 } } },
	{ 2805, 1, { .proto = 2, .host = 4312, .sport = 55025, .dport = 1607,
		.daddr = { 0x8b2a308e } } },
	{ 493, 1, { .proto = 2, .host = 920, .sport = 65244, .dport = 31352,
		.daddr = { 0xaf7974d3 } } },
	{ 1637, 1, { .proto = 2, .host = 172, .sport = 31824, .dport = 43085,
		.daddr = { 0x1d832873 } } },
	{ 630, 1, { .proto = 2, .host = 412, .sport = 45500, .dport = 51627,
		.daddr = { 0xcac7b204 } } },
	{ 3142, 1, { .proto = 2, .host = 1024, .sport = 43041, .dport = 42070, .v6 = 1,
		.daddr = { 0x0b74f130, 0x2d7f3939, 0xcdef0123, 0xfd7789ab } } },
	{ 2402, 1, { .proto = 2, .host = 4118, .sport = 43199, .dport = 41537, .v6 = 1,
		.daddr = { 0xa418067b, 0x641f6abd, 0xcdef0123, 0xfd7789ab } } },
	{ 332, 1, { .proto = 2, .host = 5872, .sport = 8572, .dport = 63955, .v6 = 1,
		.daddr = { 0xa2856720, 0x9ca8e184, 0x12345678, 0x20010db8 } } },
	{ 3226, 1, { .proto = 2, .host = 2468, .sport = 57176, .dport = 59663, .v6 = 1,
		.daddr = { 0x0f69b5d7, 0x964e8053, 0xfedcba98, 0x20010db8 } } },
	{ 708, 1, { .proto = 2, .host = 3242, .sport = 30, .dport = 45777, .v6 = 1,
		.daddr = { 0x16f3bf22, 0xe9b32ecf, 0x12345678, 0x20010db8 } } },
	{ 1214, 1, { .proto = 2, .host = 2392, .sport = 61526, .dport = 63510, .v6 = 1,
		.daddr = { 0xa9bf69a1, 0xe31c0b11, 0xfedcba98, 0x20010db8 } } },
	{ 3598, 1, { .proto = 1, .host = 930, .sport = 4924, .dport = 20008, .v6 = 1,
		.daddr = { 0xa88b0c44, 0x352ce9fa, 0xfedcba98, 0x20010db8 } } },
	{ 3584, 1, { .proto = 2, .host = 4856, .sport = 56716, .dport = 59144, .v6 = 1,
		.daddr = { 0xb370814d, 0xd1ebc497, 0x3210e5a7, 0xfd9a7654 } } },
	{ 3158, 1, { .proto = 2, .host = 5722, .sport = 3235, .dport = 45585, .v6 = 1,
		.daddr = { 0x3ac8ff8b, 0x43dbba07, 0xcdef0123, 0xfd7789ab } } },
	{ 348, 1, { .proto = 2, .host = 5688, .sport = 59428, .dport = 41753, .v6 = 1,
		.daddr = { 0x77df6672, 0x9e194718, 0x12345678, 0x20010db8 } } },
	{ 3126, 1, { .proto = 2, .host = 1152, .sport = 45235, .dport = 8199, .v6 = 1,
		.daddr = { 0x41333290, 0x51db61bf, 0x3210e5a7, 0xfd9a7654 } } },
	{ 3180, 1, { .proto = 2, .host = 3930, .sport = 34032, .dport = 47186, .v6 = 1,
		.daddr = { 0xc7c77546, 0xa66601b4, 0x3210e5a7, 0xfd9a7654 } } },
	{ 2198, 1, { .proto = 2, .host = 2464, .sport = 38918, .dport = 48713, .v6 = 1,
		.daddr = { 0x432baf5f, 0xb4bb2d12, 0x3210e5a7, 0xfd9a7654 } } },
	{ 270, 1, { .proto = 2, .host = 2238, .sport = 47837, .dport = 45018, .v6 = 1,
		.daddr = { 0x4e61d646, 0xa57e2f8c, 0xcdef0123, 0xfd7789ab } } },
	{ 1196, 1, { .proto = 2, .host = 74, .sport = 321, .dport = 23297, .v6 = 1,
		.daddr = { 0x99204ed3, 0x90b4e297, 0xcdef0123, 0xfd7789ab } } },
	{ 260, 1, { .proto = 2, .host = 2676, .sport = 32340, .dport = 50645, .v6 = 1,
		.daddr = { 0x48897275, 0x3fc6042c, 0x12345678, 0x20010db8 } } },
	{ 3012, 1, { .proto = 2, .host = 4852, .sport = 22714, .dport = 1197, .v6 = 1,
		.daddr = { 0xe3574165, 0x23f45128, 0x12345678, 0x20010db8 } } },
	{ 732, 1, { .proto = 2, .host = 128, .sport = 38282, .dport = 3973, .v6 = 1,
		.daddr = { 0x0db9ac28, 0x58343e3c, 0x12345678, 0x20010db8 } } },
	{ 1564, 1, { .proto = 2, .host = 1172, .sport = 41000, .dport = 13621, .v6 = 1,
		.daddr = { 0x776db610, 0x3701b0e2, 0x12345678, 0x20010db8 } } },
	{ 2302, 1, { .proto = 2, .host = 2526, .sport = 4089, .dport = 50269, .v6 = 1,
		.daddr = { 0x3c0ae91c, 0x605e657c, 0xfedcba98, 0x20010db8 } } },
	{ 721, 0, { .proto = 2, .host = 2040, .sport = 60463, .dport = 30584,
		.daddr = { 0x25e1d4ba } } },
	{ 2744, 0, { .proto = 2, .host = 1178, .sport = 56569, .dport = 8353,
		.daddr = { 0xdcb6a9d2 } } },
	{ 585, 0, { .proto = 1, .host = 1113, .sport = 1699, .dport = 30964,
		.daddr = { 0xc4895a78 } } },
	{ 2898, 0, { .proto = 2, .host = 5036, .sport = 31831, .dport = 29223,
		.daddr = { 0xdaf0e628 } } },
	{ 1545, 0, { .proto = 2, .host = 5554, .sport = 15067, .dport = 15106,
		.daddr = { 0x1f48ebb6 } } },
	{ 2842, 0, { .proto = 2, .host = 6051, .sport = 17869, .dport = 2852,
		.daddr = { 0xd27695e6 } } },
	{ 3489, 0, { .proto = 2, .host = 2197, .sport = 22574, .dport = 4165,
		.daddr = { 0x420ccaec } } },
	{ 906, 0, { .proto = 2, .host = 5797, .sport = 52979, .dport = 51941,
		.daddr = { 0x2a0e08f8 } } },
	{ 520, 0, { .proto = 2, .host = 6032, .sport = 64599, .dport = 16879,
		.daddr = { 0x186ca05e } } },
	{ 2952, 0, { .proto = 2, .host = 3881, .sport = 17068, .dport = 42514,
		.daddr = { 0xde4372c0 } } },
	{ 2816, 0, { .proto = 2, .host = 3900, .sport = 31332, .dport = 1712, .v6 = 1,
		.daddr = { 0x9f94a808, 0x46335508, 0x12345678, 0x20010db8 } } },
	{ 3128, 0, { .proto = 1, .host = 4594, .sport = 25064, .dport = 26087, .v6 = 1,
		.daddr = { 0x3fbeb016, 0x5932ab78, 0x3210e5a7, 0xfd9a7654 } } },
	{ 930, 0, { .proto = 2, .host = 1118, .sport = 20591, .dport = 47965, .v6 = 1,
		.daddr = { 0xe5999635, 0x9852fdce, 0xfedcba98, 0x20010db8 } } },
	{ 1818, 0, { .proto = 2, .host = 3952, .sport = 24574, .dport = 40751, .v6 = 1,
		.daddr = { 0xc5ee4e3c, 0x19202e1d, 0x12345678, 0x20010db8 } } },
	{ 466, 0, { .proto = 2, .host = 1860, .sport = 46510, .dport = 8363, .v6 = 1,
		.daddr = { 0xce39d2b2, 0x759f7dfd, 0x12345678, 0x20010db8 } } },
	{ 2712, 0, { .proto = 1, .host = 3760, .sport = 46419, .dport = 57792, .v6 = 1,
		.daddr = { 0x8e4ce3e1, 0xd1cf9bef, 0x12345678, 0x20010db8 } } },
	{ 3482, 0, { .proto = 2, .host = 2650, .sport = 37377, .dport = 53768, .v6 = 1,
		.daddr = { 0xc474abe0, 0x567053bd, 0x3210e5a7, 0xfd9a7654 } } },
	{ 296, 0, { .proto = 2, .host = 1780, .sport = 44319, .dport = 9023, .v6 = 1,
		.daddr = { 0xb8ddc2d2, 0x7b520014, 0xfedcba98, 0x20010db8 } } },
	{ 2786, 0, { .proto = 2, .host = 5054, .sport = 36547, .dport = 61322, .v6 = 1,
		.daddr = { 0x2aac8fa1, 0xf1191790, 0x12345678, 0x20010db8 } } },
	{ 282, 0, { .proto = 2, .host = 3540, .sport = 31479, .dport = 48810, .v6 = 1,
		.daddr = { 0x1e23c672, 0x2e1af8cf, 0xcdef0123, 0xfd7789ab } } },
};

/*
 * The driver knows where a flow can be by the second hash, and the model by both. That the
 * highest bits of the place are missing in the smaller table of an IPQ6018 is assumed.
 */
static void ppe_test_flow_rows(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2), 1);
	const struct ppe *ppe = t->n->hw->ppe;
	const unsigned int count = ppe->tbl[PPE_TBL_FLOW_FLAT].count;
	struct ppe_model *m = t->n->hw->m;
	u32 w[PPE_WORDS_flow6], ctrl;
	unsigned int i, row;

	for (i = 0; i < ARRAY_SIZE(ppe_test_rows); i++) {
		const struct ppe_flow6 *e = &ppe_test_rows[i].flow;
		const struct ppe_flow4 e4 = {
			.valid = 1, .proto = e->proto, .host = e->host, .sport = e->sport,
			.dport = e->dport, .daddr = e->daddr[0],
		};

		row = ppe_test_rows[i].row % count;
		KUNIT_EXPECT_EQ_MSG(test, ppe_model_flow_group(m, e, ppe_test_rows[i].hash),
				    row / 8, "the model, row %u", row);
		if (!ppe_test_rows[i].hash)
			continue;
		if (e->v6)
			ppe_pack_flow6(w, e);
		else
			ppe_pack_flow4(w, &e4);
		KUNIT_EXPECT_EQ_MSG(test, ppe_flow_ways(ppe, e->v6, w, e->host),
				    row / 8 * 8 + 4, "row %u", row);
	}

	/* The halves of a table have different hashes: fields of qca-ssdk's hppe_*_reg.h. */
	ctrl = *ppe_model_entry(m, PPE_TBL_FLOW_CTRL0, 0);
	KUNIT_EXPECT_EQ(test, ctrl >> 1 & 3, 0);
	KUNIT_EXPECT_EQ(test, ctrl >> 3 & 3, 1);
	ctrl = *ppe_model_entry(m, PPE_TBL_L2_GLOBAL, 0);
	KUNIT_EXPECT_EQ(test, ctrl & 3, 0);
	KUNIT_EXPECT_EQ(test, ctrl >> 2 & 3, 1);
	ppe_test_flows_stop(t);
}

/**
 * ppe_test_flow_fill_up() - leave no room for a flow, or give it back
 * @t: the flowtable
 * @on: leave none
 */
void ppe_test_flow_fill_up(struct ppe_test_flows *t, bool on)
{
	struct ppe_model *m = t->n->hw->m;
	unsigned int i;

	guard(spinlock_irqsave)(&m->lock);
	for (i = 0; i < m->ppe->tbl[PPE_TBL_FLOW_FLAT].count; i++) {
		if (on && !(m->flow[i][0] & BIT(0))) {
			memset(m->flow[i], 0, sizeof(m->flow[i]));
			m->flow[i][0] = BIT(0);
			m->flow[i][4] = PPE_TEST_ALIEN;
		} else if (!on && m->flow[i][4] == PPE_TEST_ALIEN) {
			memset(m->flow[i], 0, sizeof(m->flow[i]));
		}
	}
}

/**
 * ppe_test_take() - take a resource away from the driver, or give it back
 * @t: the flowtable
 * @id: PPE_RES_*
 * @num: how many, from the first one on, or 0 to give them back
 */
void ppe_test_take(struct ppe_test_flows *t, enum ppe_res_id id, int num)
{
	struct ppe *ppe = t->n->hw->ppe;
	int first;

	guard(mutex)(&ppe->conf);
	if (num) {
		first = ppe_res_get(ppe, id, num, 1, "test");
		KUNIT_EXPECT_EQ(t->n->test, first, ppe->res[id].base);
		t->n->taken[id] = num;
	} else {
		ppe_res_put(ppe, id, ppe->res[id].base, t->n->taken[id]);
		t->n->taken[id] = 0;
	}
}

enum {
	PPE_TEST_FULL_MY_MAC,
	PPE_TEST_FULL_PUB_IP,
	PPE_TEST_FULL_SESSION,
	PPE_TEST_FULL_EG,
	PPE_TEST_FULL_NEXTHOP,
	PPE_TEST_FULL_FLOW,
	PPE_TEST_FULLS
};

/* Nothing is left of a flow that finds one of the tables full. */
static void ppe_test_flow_full(struct kunit *test)
{
	static const char * const names[] = {
		"router addresses", "public addresses", "sessions",
		"egress interfaces", "next hops", "flows",
	};
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 32);
	struct ppe *ppe = t->n->hw->ppe;
	unsigned int k, i, room[] = { 8, 16, 16, 2, 2, 2 };
	int ret;

	t->n->hw->m->flow_any = true;
	for (k = 0; k < PPE_TEST_FULLS; k++) {
		struct ppe_test_side a = ppe_test_port_side(t, 2, 1, 0, 0);
		struct ppe_test_side b = ppe_test_port_side(t, 5, 2, 0, 0);
		u32 was = ppe_test_flow_shown(t, "no_room");

		if (k == PPE_TEST_FULL_EG)
			ppe_test_take(t, PPE_RES_EG_L3_IF,
				      ppe->res[PPE_RES_EG_L3_IF].count - room[k]);
		if (k == PPE_TEST_FULL_NEXTHOP)
			ppe_test_take(t, PPE_RES_NEXTHOP,
				      ppe->res[PPE_RES_NEXTHOP].count - room[k]);
		for (i = 0; i <= room[k]; i++) {
			struct ppe_test_conn *c = &t->conn[t->num++];

			if (k == PPE_TEST_FULL_MY_MAC)
				a.router[4] = i + 1;
			if (k == PPE_TEST_FULL_SESSION)
				b.session = i + 1;
			if (k == PPE_TEST_FULL_EG)
				b.router[4] = i + 1;
			if (k == PPE_TEST_FULL_NEXTHOP)
				b.peer[4] = i + 1;
			ppe_test_connect(c, &a, &b, false, IPPROTO_UDP,
					 k == PPE_TEST_FULL_PUB_IP ? PPE_TEST_SNAT_ADDR :
								     PPE_TEST_ROUTE, i);
			if (k == PPE_TEST_FULL_PUB_IP) {
				c->way[0].is.src.ip = htonl(0x0a000001 + i);
				c->way[1].was.dst.ip = c->way[0].is.src.ip;
			}
			ppe_test_flow_fill(c);
			if (k == PPE_TEST_FULL_FLOW && i == room[k])
				ppe_test_flow_fill_up(t, true);
			ret = ppe_test_flow_add(t, c, 0);
			KUNIT_EXPECT_EQ_MSG(test, ret, i < room[k] ? 0 : -ENOSPC,
					    "%s: number %u", names[k], i);
		}
		ppe_test_flow_check(t, names[k]);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_shown(t, "no_room"), was + 1,
				    "%s", names[k]);

		/* One goes, and there is room for the last one. */
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[1], 0), 0);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, &t->conn[i - 1], 0), 0,
				    "%s", names[k]);
		ppe_test_flow_check(t, names[k]);
		ppe_test_flow_fill_up(t, false);
		ppe_test_flows_empty(t);
		if (k == PPE_TEST_FULL_EG)
			ppe_test_take(t, PPE_RES_EG_L3_IF, 0);
		if (k == PPE_TEST_FULL_NEXTHOP)
			ppe_test_take(t, PPE_RES_NEXTHOP, 0);
	}
	ppe_test_flows_stop(t);
}

/**
 * ppe_test_flow_bytes() - what conntrack counts for the last packet that was sent
 * @t: the flowtable
 *
 * It counts from the network header on, by whatever way the packet came. The switch counts
 * the headers in front of it as well.
 *
 * Return: the length that its IP header says.
 */
unsigned int ppe_test_flow_bytes(const struct ppe_test_flows *t)
{
	const u8 *d = t->frame + 2 * ETH_ALEN;

	while (get_unaligned_be16(d) == ETH_P_8021Q || get_unaligned_be16(d) == ETH_P_8021AD)
		d += VLAN_HLEN;
	if (get_unaligned_be16(d) == ETH_P_PPP_SES)
		d += PPPOE_SES_HLEN;
	d += 2;

	return *d >> 4 == 6 ? sizeof(struct ipv6hdr) + get_unaligned_be16(d + 4) :
			      get_unaligned_be16(d + 2);
}

/* The entry of a flow in the switch */
static int ppe_test_flow_entry(struct ppe_test_flows *t,
			       const struct ppe_test_way *w)
{
	struct ppe_model *m = t->n->hw->m;
	struct ppe_model_fwd f = {};
	unsigned int len = ppe_test_packet(t->frame, w, &ppe_test_odds[0], false, 0);

	guard(spinlock_irqsave)(&m->lock);
	ppe_model_l2_look(m, w->port, w->port, t->frame, len, &f);
	if (!f.routed)
		return -1;

	return f.flow;
}

static void ppe_test_flow_stats_are(struct ppe_test_flows *t, struct ppe_test_conn *c,
				    unsigned int d, u64 packets, u64 bytes, const char *what)
{
	struct flow_stats stats = {};

	KUNIT_EXPECT_EQ(t->n->test,
			ppe_test_flow_call(t, &c->flow->tuplehash[d].tuple,
					   FLOW_CLS_STATS, &stats), 0);
	KUNIT_EXPECT_EQ_MSG(t->n->test, stats.pkts, packets, "%s", what);
	KUNIT_EXPECT_EQ_MSG(t->n->test, stats.bytes, bytes, "%s", what);
	if (packets)
		KUNIT_EXPECT_TRUE_MSG(t->n->test,
				      time_after(jiffies + 1, (unsigned long)stats.lastused) &&
				      time_before(jiffies - HZ, (unsigned long)stats.lastused),
				      "%s", what);
}

/**
 * ppe_test_flow_adds() - add to the switch's counter of a flow
 * @t: the flowtable
 * @entry: of the flow
 * @packets: how many more
 * @bytes: and how long all of them are, of a number with 40 bits
 */
void ppe_test_flow_adds(struct ppe_test_flows *t, int entry, unsigned int packets,
			unsigned int bytes)
{
	u32 *w = ppe_model_entry(t->n->hw->m, PPE_TBL_FLOW_CNT, entry);
	u64 sum;

	guard(spinlock_irqsave)(&t->n->hw->m->lock);
	sum = ((w[1] | (u64)w[2] << 32) + bytes) & PPE_FLOW_CNT_BYTES;
	w[0] += packets;
	w[1] = sum;
	w[2] = upper_32_bits(sum);
}

/* Entries that a flow can have */
static void ppe_test_flow_room(struct ppe_test_flows *t, unsigned int row, unsigned int num)
{
	struct ppe_model *m = t->n->hw->m;

	guard(spinlock_irqsave)(&m->lock);
	while (num--)
		memset(m->flow[row + num], 0, sizeof(m->flow[row + num]));
}

/*
 * Choose the destination port of a UDP connection that is only routed so that its first
 * direction can have the entry @row, which has to be in a half with the XOR hash. That
 * depends on the slot of its source.
 */
static void ppe_test_flow_aim(struct ppe_test_flows *t, struct ppe_test_conn *c, unsigned int row)
{
	struct ppe_test_way *w = &c->way[0], *back = &c->way[1];
	struct ppe_model *m = t->n->hw->m;
	struct ppe_flow6 e = { .v6 = w->v6, .proto = 2, .sport = w->was.sport };
	struct ppe_host4 h4 = { .valid = 1, .addr = ntohl(w->was.src.ip) };
	struct ppe_host6 h6 = { .valid = 1, .type = 2 };
	u32 host[PPE_WORDS_host6] = {};
	unsigned int i;
	int slot;

	e.daddr[0] = ntohl(w->was.dst.ip);
	for (i = 0; w->v6 && i < 4; i++) {
		e.daddr[i] = ntohl(w->was.dst.ip6[3 - i]);
		h6.addr[i] = ntohl(w->was.src.ip6[3 - i]);
	}
	if (w->v6)
		ppe_pack_host6(host, &h6);
	else
		ppe_pack_host4(host, &h4);
	scoped_guard(spinlock_irqsave, &m->lock)
		slot = ppe_model_host_slot(m, w->v6, host);
	e.host = slot < 0 ? -1 - slot : slot;
	for (e.dport = 1000; ppe_model_flow_group(m, &e, 1) != row / 8; e.dport++)
		KUNIT_ASSERT_LT(t->n->test, e.dport, 60000);

	w->was.dport = e.dport;
	w->is.dport = e.dport;
	back->was.sport = e.dport;
	back->is.sport = e.dport;
	ppe_test_flow_fill(c);
}

/* Who has an entry when a new flow comes */
enum ppe_test_seat {
	PPE_TEST_SEAT_OTHER,		/* somebody that the driver knows nothing of */
	PPE_TEST_SEAT_EMPTY,
	PPE_TEST_SEAT_NEW,		/* nobody knows yet how fast it is */
	PPE_TEST_SEAT_FAST,
	PPE_TEST_SEAT_SLOW,		/* five packets per second */
	PPE_TEST_SEAT_SLOWER,		/* two */
	PPE_TEST_SEAT_V6 = 8,		/* an IPv6 flow, which has the next one too */
};

/* So many packets have to have come after @since. */
static unsigned int ppe_test_seat_packets(u8 seat, unsigned long since)
{
	static const unsigned int rate[] = {
		[PPE_TEST_SEAT_FAST] = 2000, [PPE_TEST_SEAT_SLOW] = 5, [PPE_TEST_SEAT_SLOWER] = 2,
	};

	seat %= PPE_TEST_SEAT_V6;

	return seat < ARRAY_SIZE(rate) ? rate[seat] * (jiffies - since) / HZ : 0;
}

/* A flow gets the only entry that is free. */
static void ppe_test_flow_sit(struct ppe_test_flows *t, struct ppe_test_conn *c, unsigned int row)
{
	struct kunit *test = t->n->test;

	ppe_test_flow_aim(t, c, row);
	ppe_test_flow_room(t, row, 1 + c->way[0].v6);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_entry(t, &c->way[0]), row);
}

/*
 * A new flow finds the eight entries taken that it can have. The slowest one goes of those
 * in the half with the XOR hash, or of the twos there for IPv6, if it is slow enough and the
 * driver knows. One that is slower still, but elsewhere, stays.
 */
static void ppe_test_flow_evict(struct kunit *test)
{
	static const struct {
		const char *what;
		bool v6;			/* the new flow is IPv6 */
		u8 seat[4];
		u8 goes;			/* by bit, 0 for nobody */
	} row[] = {
#define S(x) PPE_TEST_SEAT_##x
#define V6(x) (PPE_TEST_SEAT_V6 | PPE_TEST_SEAT_##x)
		{ "the slowest", false, { S(FAST), S(SLOW), S(SLOWER), S(NEW) }, BIT(2) },
		{ "the first", false, { S(SLOWER), S(FAST), S(SLOW), S(SLOW) }, BIT(0) },
		{ "the last", false, { S(OTHER), S(FAST), S(OTHER), S(SLOW) }, BIT(3) },
		{ "fast and new", false, { S(FAST), S(NEW), S(NEW), S(FAST) }, 0 },
		{ "nobody known", false, { S(OTHER), S(OTHER), S(OTHER), S(OTHER) }, 0 },
		{ "an IPv6 flow for IPv4", false, { V6(SLOW), 0, S(FAST), S(FAST) }, BIT(0) },
		{ "two", true, { S(SLOW), S(FAST), S(SLOW), S(SLOWER) }, BIT(2) | BIT(3) },
		{ "one and an empty entry", true, { S(SLOW), S(EMPTY), S(FAST), S(FAST) }, BIT(0) },
		{ "an empty entry and one", true, { S(NEW), S(SLOW), S(EMPTY), S(SLOW) }, BIT(3) },
		{ "an IPv6 flow", true, { V6(SLOWER), 0, S(SLOW), S(FAST) }, BIT(0) },
		{ "the other IPv6 flow", true, { V6(SLOW), 0, V6(SLOWER), 0 }, BIT(2) },
		{ "a fast one in each two", true, { S(SLOW), S(FAST), S(NEW), S(SLOW) }, 0 },
		{ "fast and new IPv6", true, { V6(FAST), 0, V6(NEW), 0 }, 0 },
#undef S
#undef V6
	};
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 8);
	struct ppe_test_side a = ppe_test_port_side(t, 2, 1, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(t, 5, 2, 0, 0);
	struct ppe_test_conn *next = &t->conn[0], *far = &t->conn[1], *gone = &t->conn[2];
	struct ppe_test_conn *seat = &t->conn[3], *like;
	unsigned int r, k, num, sent[4], evicted, refused, tries = 0;
	struct ppe_test_way *w = &next->way[0], *back = &next->way[1];
	unsigned long since, newest;
	int ret, want;

	for (r = 0; r < ARRAY_SIZE(row); r++) {
		const unsigned int first = 8 * (10 + 18 * r) + 4;
		const char *what = row[r].what;
		const u8 goes = row[r].goes;

		t->num = 7;
		for (k = 0; k < t->num; k++) {
			bool v6 = k > 2 ? row[r].seat[k - 3] & PPE_TEST_SEAT_V6 : row[r].v6;

			ppe_test_connect(&t->conn[k], &a, &b, v6, IPPROTO_UDP, PPE_TEST_ROUTE,
					 10 * r + k);
			ppe_test_flow_fill(&t->conn[k]);
		}
		ppe_test_flow_fill_up(t, true);
		/* Its source leaves a slot in front of the others' when it goes. */
		ppe_test_flow_aim(t, gone, 4);
		ppe_test_flow_room(t, 4, 2);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, gone, 0), 0);
		/* This one sends nothing. */
		ppe_test_flow_aim(t, far, first + 8);
		ppe_test_flow_room(t, first + 8, 1 + row[r].v6);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, far, 0), 0);

		for (k = 0; k < 4; k++)
			if (row[r].seat[k] % PPE_TEST_SEAT_V6 >= PPE_TEST_SEAT_FAST)
				ppe_test_flow_sit(t, &seat[k], first + k);
		memset(sent, 0, sizeof(sent));
		since = jiffies;
		while (time_before(jiffies, since + HZ + HZ / 4)) {
			for (k = 0; k < 4; k++) {
				num = ppe_test_seat_packets(row[r].seat[k], since) - sent[k];
				if (num)
					ppe_test_flow_adds(t, first + k, num, 100 * num);
				sent[k] += num;
			}
			usleep_range(1000, 2000);
		}
		newest = jiffies;
		for (k = 0; k < 4; k++)
			if (row[r].seat[k] % PPE_TEST_SEAT_V6 == PPE_TEST_SEAT_NEW)
				ppe_test_flow_sit(t, &seat[k], first + k);
		for (k = 0; k < 4; k++)
			if (row[r].seat[k] % PPE_TEST_SEAT_V6 == PPE_TEST_SEAT_FAST)
				ppe_test_flow_adds(t, first + k, 5000, 500000);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, gone, 0), 0);
		ppe_test_flow_fill_up(t, true);
		for (k = 0; k < 4; k++)
			if (row[r].seat[k] == PPE_TEST_SEAT_EMPTY)
				ppe_test_flow_room(t, first + k, 1);

		/*
		 * It has the source of the one that goes, or of one that stays, or one of its
		 * own if nobody goes.
		 */
		like = goes ? &seat[__ffs(goes)] : r % 2 ? far : NULL;
		if (like && like->way[0].v6 == row[r].v6) {
			w->was.src = like->way[0].was.src;
			w->is.src = w->was.src;
			back->was.dst = w->was.src;
			back->is.dst = w->was.src;
		}
		ppe_test_flow_aim(t, next, first);
		evicted = ppe_test_flow_shown(t, "evicted");
		refused = ppe_test_flow_shown(t, "no_room");
		ret = ppe_test_flow_add(t, next, 0);
		/* In a slow guest the new ones are known by now. */
		if (time_before(jiffies, newest + HZ) || ++tries > 20) {
			KUNIT_EXPECT_EQ_MSG(test, ret, goes ? 0 : -ENOSPC, "%s", what);
			/* It has the other one's entry, but not its packets. */
			if (goes)
				ppe_test_flow_stats_are(t, next, 0, 0, 0, what);
			want = goes ? first + round_down(__ffs(goes), 1 + row[r].v6) : -1;
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_entry(t, &w[0]), want, "%s", what);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_shown(t, "evicted") - evicted,
					    hweight8(goes), "%s", what);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_shown(t, "no_room") - refused,
					    !goes, "%s", what);
			for (k = 0; k < 4; k++) {
				if (!seat[k].in[0])
					continue;
				want = goes & BIT(k) ? -1 : first + k;
				KUNIT_EXPECT_EQ_MSG(test,
						    ppe_test_flow_entry(t, &seat[k].way[0]), want,
						    "%s: number %u", what, k);
				if (goes & BIT(k))
					KUNIT_EXPECT_EQ_MSG(test,
							    ppe_test_flow_del(t, &seat[k], 0),
							    -ENOENT, "%s: number %u", what, k);
			}
			ppe_test_flow_check(t, what);
		} else {
			r--;
			for (k = 0; k < 4; k++)
				if (ppe_test_flow_entry(t, &seat[k].way[0]) < 0)
					seat[k].in[0] = false;
		}
		ppe_test_flow_fill_up(t, false);
		ppe_test_flows_empty(t);
	}
	ppe_test_flows_stop(t);
}

/* No answer to the command after the one whose result is read now */
static bool ppe_test_flow_lose(void *arg, u32 reg, u32 *val)
{
	struct ppe_model *m = arg;

	if (reg == PPE_FLOW_RSLT && READ_ONCE(m->peek)) {
		WRITE_ONCE(m->peek, NULL);
		WRITE_ONCE(m->lose_ops, 1);
	}

	return false;
}

/*
 * The table of sources has not become full of those of flows that found no room. When it is
 * full, only flows with a source that is there have room.
 */
static void ppe_test_flow_sources(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 3);
	struct ppe_test_side a = ppe_test_port_side(t, 2, 1, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(t, 5, 2, 0, 0);
	struct ppe_model *m = t->n->hw->m;
	const unsigned int hosts = m->ppe->tbl[PPE_TBL_HOST_FLAT].count;
	struct ppe_test_conn *c = &t->conn[0];
	unsigned int i, v6, num = hosts + 1000;
	u32 was;

	ppe_test_flow_fill_up(t, true);
	t->num = 1;
	was = ppe_test_flow_shown(t, "no_room");
	for (i = 0; i < num; i++) {
		/* There are not as many IPv4 addresses in the network of a test. */
		ppe_test_connect(c, &a, &b, i & 1 || i > 4000, IPPROTO_UDP, PPE_TEST_ROUTE, i);
		ppe_test_flow_fill(c);
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_flow_add(t, c, 0), -ENOSPC, "flow %u", i);
	}
	KUNIT_EXPECT_EQ(test, ppe_test_flow_shown(t, "no_room") - was, num);
	ppe_test_flow_held(t, "refused");
	/* The switch does not say where the source is. The next one that is refused takes it along. */
	m->peek_arg = m;
	/* Who finds the hook finds its argument as well. */
	smp_store_release(&m->peek, ppe_test_flow_lose);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, !READ_ONCE(m->peek));
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), -ENOSPC);
	ppe_test_flow_held(t, "no answer");
	ppe_test_flow_fill_up(t, false);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), 0);
	ppe_test_flow_check(t, "after the refusals");
	ppe_test_flows_empty(t);

	for (v6 = 0; v6 < 2; v6++) {
		ppe_test_flow_new(t, &a, &b, v6, IPPROTO_UDP, PPE_TEST_ROUTE);
		t->num = 3;
		for (i = 1; i < 3; i++) {
			ppe_test_connect(&t->conn[i], &a, &b, v6, IPPROTO_UDP, PPE_TEST_ROUTE, i);
			ppe_test_flow_fill(&t->conn[i]);
		}
		scoped_guard(spinlock_irqsave, &m->lock)
			for (i = 0; i < hosts; i++)
				if (!(m->host[i][0] & BIT(0))) {
					m->host[i][0] = BIT(0);
					m->host[i][4] = PPE_TEST_ALIEN;
				}
		/* The first connection has the number 1 as well. */
		ppe_test_flow_aim(t, &t->conn[1], 804);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[1], 0), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[2], 0), -ENOSPC);
		scoped_guard(spinlock_irqsave, &m->lock)
			for (i = 0; i < hosts; i++)
				if (m->host[i][4] == PPE_TEST_ALIEN)
					memset(m->host[i], 0, sizeof(m->host[i]));
		ppe_test_flow_check(t, "no room for a source");
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[2], 0), 0);
		ppe_test_flow_check(t, "there is room again");
		ppe_test_flows_empty(t);
	}
	ppe_test_flows_stop(t);
}

/*
 * Let frames of 256 bytes pass until the counter of a flow is at @bytes, and the driver see it.
 * Return the counter.
 */
static u32 *ppe_test_flow_reach(struct ppe_test_flows *t, struct ppe_test_conn *c, u64 bytes)
{
	int entry = ppe_test_flow_entry(t, &c->way[0]);
	u64 more;
	u32 *w;

	KUNIT_ASSERT_GE(t->n->test, entry, 0);
	w = ppe_model_entry(t->n->hw->m, PPE_TBL_FLOW_CNT, entry);
	scoped_guard(spinlock_irqsave, &t->n->hw->m->lock) {
		more = (bytes - (w[1] | (u64)w[2] << 32)) & PPE_FLOW_CNT_BYTES;
		w[0] += div_u64(more, 256);
		w[1] = bytes;
		w[2] = upper_32_bits(bytes);
	}
	KUNIT_EXPECT_EQ(t->n->test, ppe_test_flow_call(t, &c->flow->tuplehash[0].tuple,
						       FLOW_CLS_STATS, NULL), 0);

	return w;
}

/* Frames that pass while a flow is removed, one for each time that its counter is read */
struct ppe_test_last {
	struct ppe_model *m;
	int entry;
	unsigned int frames;
};

static bool ppe_test_last_peek(void *arg, u32 reg, u32 *val)
{
	struct ppe_test_last *l = arg;
	const struct ppe_tbl *t = &l->m->ppe->tbl[PPE_TBL_FLOW_CNT];

	/* The last word of three: what comes now is seen by the next read only. */
	if (reg != t->base + l->entry * t->stride + 8)
		return false;
	guard(spinlock_irqsave)(&l->m->lock);
	if (l->m->flow[l->entry][0] & BIT(0)) {
		ppe_model_flow_count(l->m, l->entry, 700);
		l->frames++;
	}

	return false;
}

/*
 * What a flow has forwarded since it was asked last comes when it goes, and only once. As
 * long as it has its entry frames go on passing.
 */
static void ppe_test_flow_last(struct ppe_test_flows *t, struct ppe_test_conn *c,
			       unsigned int d, unsigned int num, const char *what)
{
	struct ppe_test_last last = {
		.m = t->n->hw->m, .entry = ppe_test_flow_entry(t, &c->way[d]),
	};
	const struct flow_offload_tuple *f = &c->flow->tuplehash[d].tuple;
	struct kunit *test = t->n->test;
	unsigned int i, len, header = 0;
	struct flow_stats stats = {};
	u64 bytes = 0;

	KUNIT_ASSERT_GE_MSG(test, last.entry, 0, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_call(t, f, FLOW_CLS_STATS, NULL), 0, "%s", what);
	for (i = 0; i < num; i++) {
		len = ppe_test_flow_send(t, &c->way[d], &ppe_test_odds[i], false, false, what);
		header = len - ppe_test_flow_bytes(t);
		bytes += len - header;
	}

	last.m->peek_arg = &last;
	/* What it needs is there before it is. */
	smp_store_release(&last.m->peek, ppe_test_last_peek);
	KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_call(t, f, FLOW_CLS_DESTROY, &stats), 0, "%s",
			    what);
	WRITE_ONCE(last.m->peek, NULL);
	c->in[d] = false;
	KUNIT_EXPECT_EQ_MSG(test, stats.pkts, num + last.frames, "%s, %u at the end", what,
			    last.frames);
	KUNIT_EXPECT_EQ_MSG(test, stats.bytes, bytes + last.frames * (700 - header),
			    "%s, %u at the end", what, last.frames);
	if (num)
		KUNIT_EXPECT_TRUE_MSG(test,
				      time_before(jiffies - HZ, (unsigned long)stats.lastused),
				      "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_call(t, f, FLOW_CLS_DESTROY, &stats), -ENOENT,
			    "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, stats.pkts, 0, "%s", what);
	KUNIT_EXPECT_EQ_MSG(test, stats.bytes, 0, "%s", what);
}

static void ppe_test_flow_stats(struct kunit *test)
{
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(3) | BIT(5), 4);
	struct ppe_test_net *n = t->n;
	struct ppe_model *m = n->hw->m;
	struct rtnl_link_stats64 was, is;
	struct ppe_test_side a, b, c;
	struct net_device *vlan, *br;
	struct ppe_test_conn *x, *y;
	struct flow_stats stats;
	u64 packets, bytes;
	unsigned int i, k;
	int entry;
	u32 *w;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan",
						&vid10, 1, ppe_test_net_port(n, 2)),
			0);
	vlan = n->dev[PPE_TEST_FOREIGN + 1];
	br = ppe_test_bridge(n, PPE_TEST_FOREIGN + 2, false, false);
	ppe_test_join(n, ppe_test_net_port(n, 3), br);
	ppe_test_settled(n);
	a = ppe_test_port_side(t, 2, 1, 10, 0);
	b = ppe_test_port_side(t, 5, 2, 0, 0);
	c = ppe_test_port_side(t, 3, 3, 0, 0);

	x = ppe_test_flow_new(t, &a, &b, false, IPPROTO_UDP, PPE_TEST_SNAT);
	y = ppe_test_flow_new(t, &c, &b, false, IPPROTO_UDP, PPE_TEST_SNAT);
	ppe_test_flow_stats_are(t, x, 0, 0, 0, "a new flow");
	/* Both numbers wrap with the next frame, and go on from there. */
	w = ppe_test_flow_reach(t, x, PPE_FLOW_CNT_BYTES - 200);
	KUNIT_EXPECT_EQ(test, w[0], U32_MAX);
	ppe_test_flow_reach(t, y, PPE_FLOW_CNT_BYTES - 200);

	dev_get_stats(vlan, &was);
	for (i = 0, bytes = 0; i < 3; i++) {
		ppe_test_flow_send(t, &x->way[0], &ppe_test_odds[i], false, false, "counted");
		bytes += ppe_test_flow_bytes(t);
	}
	ppe_test_flow_stats_are(t, x, 0, 3, bytes, "three frames");
	ppe_test_flow_stats_are(t, x, 0, 0, 0, "asked again");
	ppe_test_flow_send(t, &y->way[0], &ppe_test_odds[0], false, false, "counted");
	ppe_test_flow_stats_are(t, y, 0, 1, ppe_test_flow_bytes(t), "from the bridge");
	KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, x, 1), 0);

	/* The flowtable counts them at the devices above. */
	dev_get_stats(vlan, &is);
	KUNIT_EXPECT_EQ(test, is.rx_packets, was.rx_packets);
	KUNIT_EXPECT_EQ(test, is.tx_packets, was.tx_packets);

	/* Frames pass while the counter is read, and the bytes carry. */
	entry = ppe_test_flow_entry(t, &x->way[0]);
	for (k = 0; k < 3; k++) {
		u64 first = (u64)k << 32 | (U32_MAX - 50), last;
		u32 count;

		ppe_test_flow_reach(t, x, first);
		count = w[0];
		packets = 0;
		bytes = 0;
		m->between[k] = 1500;
		for (i = 0; i < 4; i++) {
			ppe_test_flow_call(t, &x->flow->tuplehash[0].tuple,
					   FLOW_CLS_STATS, &stats);
			packets += stats.pkts;
			bytes += stats.bytes;
			KUNIT_EXPECT_LE(test, stats.bytes, 10 * PPE_MAX_FRAME);
		}
		m->between[k] = 0;
		/* A frame whose bytes came first is made up for with the next one. */
		ppe_test_flow_adds(t, entry, 1, 700);
		ppe_test_flow_call(t, &x->flow->tuplehash[0].tuple, FLOW_CLS_STATS,
				   &stats);
		packets += stats.pkts;
		bytes += stats.bytes;
		last = w[1] | (u64)w[2] << 32;
		KUNIT_EXPECT_GT(test, last - first, 1500);
		KUNIT_EXPECT_EQ_MSG(test, packets, (u32)(w[0] - count),
				    "frames after word %u", k);
		/* They come with a tag. */
		KUNIT_EXPECT_EQ_MSG(test, bytes, last - first - packets * (ETH_HLEN + VLAN_HLEN),
				    "frames after word %u", k);
	}

	/* The last count of one direction, and of a flow that goes round twice */
	ppe_test_flow_last(t, y, 0, 2, "the last ones");
	ppe_test_flow_last(t, y, 1, 0, "nothing");
	y = ppe_test_flow_new(t, &a, &b, false, IPPROTO_UDP, PPE_TEST_TWICE);
	for (k = 0; k < 2; k++) {
		ppe_test_flow_last(t, y, k, 3, "twice, the last ones");
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, y, k), 0);
		ppe_test_flow_stats_are(t, y, k, 0, 0, "twice, once more");
	}

	ppe_test_flows_empty(t);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 2);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/*
 * The bytes that a flow is said to have are those of its IP packets, whatever is in front of
 * them where they arrive. The switch can have a frame in its count of frames and not yet in
 * that of bytes, which is made up for by the next answers.
 */
static void ppe_test_flow_lengths(struct kunit *test)
{
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 16);
	struct ppe_test_side lan[2], wan[4], other;
	struct ppe_test_net *n = t->n;
	unsigned int i, d, k, len, all, header;
	struct ppe_test_conn *c;
	struct flow_stats stats;
	char what[48];
	int entry;
	u64 bytes;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan", &vid10, 1,
						ppe_test_net_port(n, 2)), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 2, "vlan", &vid7, 1,
						ppe_test_net_port(n, 5)), 0);
	ppe_test_settled(n);
	lan[0] = ppe_test_port_side(t, 2, 1, 0, 0);
	lan[1] = ppe_test_port_side(t, 2, 1, 10, 0);
	other = ppe_test_port_side(t, 2, 3, 0, 0);
	wan[0] = ppe_test_port_side(t, 5, 2, 0, 0);
	wan[1] = ppe_test_port_side(t, 5, 2, 0, 77);
	wan[2] = ppe_test_port_side(t, 5, 2, 7, 0);
	wan[3] = ppe_test_port_side(t, 5, 2, 7, 78);
	for (i = 0; i < 8; i++)
		ppe_test_flow_new(t, &lan[i / 4], &wan[i % 4], i & 1, IPPROTO_UDP,
				  i & 1 ? PPE_TEST_ROUTE : PPE_TEST_SNAT);
	/* The first round of these says how much it was. */
	ppe_test_flow_new(t, &lan[0], &other, false, IPPROTO_UDP, PPE_TEST_TWICE);
	ppe_test_flow_new(t, &lan[1], &other, false, IPPROTO_UDP, PPE_TEST_TWICE);
	ppe_test_flow_new(t, &lan[1], &wan[2], false, IPPROTO_UDP, PPE_TEST_TWICE);

	for (i = 0; i < t->num; i++)
		for (d = 0; d < 2; d++) {
			c = &t->conn[i];
			snprintf(what, sizeof(what), "connection %u, direction %u", i, d);
			entry = ppe_test_flow_entry(t, &c->way[d]);
			KUNIT_ASSERT_GE_MSG(test, entry, 0, "%s", what);
			ppe_test_flow_call(t, &c->flow->tuplehash[d].tuple, FLOW_CLS_STATS, NULL);
			for (k = 0, bytes = 0, header = 0; k < 3; k++) {
				const struct ppe_test_odd odd = {
					"to be counted", .len = 100 + 600 * k,
				};

				len = ppe_test_flow_send(t, &c->way[d], &odd, false, false, what);
				bytes += ppe_test_flow_bytes(t);
				header = len - ppe_test_flow_bytes(t);
			}
			ppe_test_flow_stats_are(t, c, d, 3, bytes, what);
			ppe_test_flow_stats_are(t, c, d, 0, 0, what);

			len = 1000 + header;
			/* The bytes later than the frame */
			ppe_test_flow_adds(t, entry, 1, 0);
			ppe_test_flow_stats_are(t, c, d, 1, 0, what);
			ppe_test_flow_adds(t, entry, 0, len);
			ppe_test_flow_stats_are(t, c, d, 0, 1000, what);
			/* The bytes first: whose they are is seen with the next ones. */
			ppe_test_flow_adds(t, entry, 0, len);
			ppe_test_flow_stats_are(t, c, d, 0, len, what);
			ppe_test_flow_adds(t, entry, 1, 0);
			ppe_test_flow_stats_are(t, c, d, 1, 0, what);
			ppe_test_flow_adds(t, entry, 1, len);
			ppe_test_flow_stats_are(t, c, d, 1, 1000 - header, what);
			/* Always some later */
			for (k = 0, bytes = 0, all = 0; k < 6; k++) {
				memset(&stats, 0, sizeof(stats));
				ppe_test_flow_adds(t, entry, k < 5 ? 2 : 0,
						   !k ? len : k < 5 ? 2 * len : len);
				ppe_test_flow_call(t, &c->flow->tuplehash[d].tuple, FLOW_CLS_STATS,
						   &stats);
				KUNIT_EXPECT_LE_MSG(test, stats.bytes, 2 * len, "%s", what);
				all += stats.pkts;
				bytes += stats.bytes;
			}
			KUNIT_EXPECT_EQ_MSG(test, all, 10, "%s", what);
			KUNIT_EXPECT_EQ_MSG(test, bytes, 10 * 1000, "%s", what);
		}

	ppe_test_flows_empty(t);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 2);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/* Frames of a flow that the switch has already, while the driver is still at it */
struct ppe_test_early {
	struct ppe_model *m;
	struct task_struct *task;
	struct timer_list next;
	unsigned int port;
	unsigned int len;
	bool seen;
	atomic_t sent;
	u8 frame[256];
};

static void ppe_test_early_send(struct ppe_test_early *e)
{
	struct ppe_model_fwd f = {};

	if (ppe_model_l2_rx(e->m, e->port, e->frame, e->len, PPE_HOST_RXDESC(0), &f) && f.routed)
		atomic_inc(&e->sent);
}

static void ppe_test_early_next(struct timer_list *timer)
{
	struct ppe_test_early *e = timer_container_of(e, timer, next);

	ppe_test_early_send(e);
}

/*
 * The driver reads the entry that the switch has just made, and then looks by a worker whether
 * the host has all frames of the last flow.
 */
static bool ppe_test_early_peek(void *arg, u32 reg, u32 *val)
{
	struct ppe_test_early *e = arg;
	const struct ppe_tbl *t = &e->m->ppe->tbl[PPE_TBL_FLOW_FLAT];

	if (reg == EDMA_RXDESC(PPE_HOST_RXDESC(0)) + EDMA_RXDESC_PROD && in_task() &&
	    READ_ONCE(e->seen) && timer_delete(&e->next))
		ppe_test_early_send(e);
	if (current != e->task || !in_task() || e->seen || reg < t->base ||
	    reg >= t->base + t->count * t->stride)
		return false;
	WRITE_ONCE(e->seen, true);
	ppe_test_early_send(e);
	mod_timer(&e->next, jiffies + 1);

	return false;
}

/*
 * A flow counts from its first frame on, and that can come before the driver is done with it.
 * After a flow with another tag in the same entry it waits for the frames of that one.
 */
static void ppe_test_flow_early(struct kunit *test)
{
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 4);
	struct ppe_test_early *e = kunit_kzalloc(test, sizeof(*e), GFP_KERNEL);
	struct ppe_test_conn *c = &t->conn[0];
	struct ppe_model *m = t->n->hw->m;
	struct ppe_test_side a[2], b;
	int entry, was = -1, ret;
	unsigned int v6, i;
	char what[48];
	u64 bytes;

	KUNIT_ASSERT_NOT_NULL(test, e);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(t->n, PPE_TEST_FOREIGN + 1, "vlan", &vid10, 1,
						ppe_test_net_port(t->n, 2)), 0);
	ppe_test_settled(t->n);
	a[0] = ppe_test_port_side(t, 2, 1, 0, 0);
	a[1] = ppe_test_port_side(t, 2, 1, 10, 0);
	b = ppe_test_port_side(t, 5, 2, 0, 0);
	t->num = 1;
	e->m = m;
	e->task = current;
	timer_setup(&e->next, ppe_test_early_next, 0);
	for (v6 = 0; v6 < 2; v6++)
		for (i = 0; i < 16; i++) {
			/* Every second flow has another tag than the one before. */
			ppe_test_connect(c, &a[i / 2 % 2], &b, v6, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
			ppe_test_flow_fill(c);
			snprintf(what, sizeof(what), "IPv%u, number %u", v6 ? 6 : 4, i);
			WRITE_ONCE(t->id, t->id + 1);
			e->len = ppe_test_packet(t->frame, &c->way[0], &ppe_test_odds[0], false,
						 t->id);
			KUNIT_ASSERT_LE(test, e->len, sizeof(e->frame));
			memcpy(e->frame, t->frame, e->len);
			bytes = ppe_test_flow_bytes(t);
			e->port = c->way[0].port;
			e->seen = false;
			atomic_set(&e->sent, 0);
			t->wires = 0;

			m->peek_arg = e;
			/* What it needs is there before it is. */
			smp_store_release(&m->peek, ppe_test_early_peek);
			ret = ppe_test_flow_add(t, c, 0);
			WRITE_ONCE(m->peek, NULL);
			KUNIT_EXPECT_EQ_MSG(test, ret, 0, "%s", what);
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(atomic_read(&e->sent) == 2),
					      "%s", what);
			ppe_test_hw_sync(t->n->hw);
			ppe_test_flow_drain(t);
			KUNIT_EXPECT_EQ_MSG(test, t->wires, 2, "%s", what);
			ppe_test_flow_stats_are(t, c, 0, 2, 2 * bytes, what);

			/* This is a frame of it too, the last one. */
			entry = ppe_test_flow_entry(t, &c->way[0]);
			KUNIT_EXPECT_TRUE_MSG(test, !i || entry == was, "%s", what);
			was = entry;
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_del(t, c, 0), 0, "%s", what);
		}
	timer_delete_sync(&e->next);

	ppe_test_flows_empty(t);
	ppe_test_link_del(t->n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/* The flowtable asks twice, and for flows of clients that have moved. */
static void ppe_test_flow_again(struct kunit *test)
{
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(3) | BIT(5), 4);
	struct ppe_test_net *n = t->n;
	struct ppe_test_side a, v, b, p2, p3;
	struct ppe_test_conn *x, *y;
	struct net_device *br;
	unsigned int v6, len, d;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan",
						&vid10, 1, ppe_test_net_port(n, 2)),
			0);
	ppe_test_settled(n);
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	v = ppe_test_port_side(t, 2, 1, 10, 0);
	b = ppe_test_port_side(t, 5, 2, 0, 0);
	x = ppe_test_flow_new(t, &a, &b, false, IPPROTO_TCP, PPE_TEST_SNAT);
	ppe_test_flow_send(t, &x->way[0], &ppe_test_odds[0], false, false, "once");
	len = ppe_test_flow_bytes(t);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, 0), 0);
	ppe_test_flow_held(t, "asked twice");
	ppe_test_flow_stats_are(t, x, 0, 1, len, "asked twice");

	/* The same flow comes from another domain now. */
	ppe_test_connect(x, &v, &b, false, IPPROTO_TCP, PPE_TEST_SNAT, 1);
	ppe_test_flow_fill(x);
	x->in[1] = true;
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, x, 1), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, 1), 0);
	ppe_test_flow_check(t, "in another domain");
	ppe_test_flow_stats_are(t, x, 0, 1, len, "in another domain");
	ppe_test_flows_empty(t);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);

	/* A client goes from one port of a bridge to the other. */
	br = ppe_test_bridge(n, PPE_TEST_FOREIGN + 2, false, false);
	ppe_test_join(n, ppe_test_net_port(n, 2), br);
	ppe_test_join(n, ppe_test_net_port(n, 3), br);
	ppe_test_settled(n);
	for (v6 = 0; v6 < 2; v6++) {
		p2 = ppe_test_port_side(t, 2, 1, 0, 0);
		p3 = p2;
		p3.l3 = ppe_test_net_port(n, 3);
		p3.dev = p3.l3;
		p3.port = 3;
		p3.ports = BIT(3);
		x = ppe_test_flow_new(t, &p2, &b, v6, IPPROTO_UDP, PPE_TEST_ROUTE);
		ppe_test_flow_check(t, "before the move");
		for (d = 0; d < 2; d++)
			ppe_test_flow_send(t, &x->way[d], &ppe_test_odds[0], false, false,
					   "before the move");
		t->num--;
		y = &t->conn[1];
		ppe_test_connect(y, &p3, &b, v6, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
		ppe_test_flow_fill(y);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, y, 0), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, y, 1), 0);
		x->in[0] = false;
		x->in[1] = false;
		t->num = 2;
		for (d = 0; d < 2; d++)
			ppe_test_flow_stats_are(t, y, d, 0, 0, "after the move");
		ppe_test_flow_held(t, "after the move");
		ppe_test_flow_send(t, &y->way[0], &ppe_test_odds[0], false, false, "moved");
		KUNIT_EXPECT_EQ(test, atomic_read(&t->moved), 1);
		ppe_test_flow_send(t, &y->way[0], &ppe_test_odds[0], false, false, "moved");
		KUNIT_EXPECT_EQ(test, atomic_read(&t->moved), 0);
		ppe_test_flow_send(t, &y->way[1], &ppe_test_odds[0], false, false, "moved");
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, x, 0), -ENOENT);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, x, 1), -ENOENT);
		ppe_test_flow_held(t, "the old flow is taken back");
		ppe_test_flows_empty(t);
	}
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 2);
	ppe_test_flows_stop(t);
}

/* Flows out of a PPPoE session are found by its number and the server. */
static void ppe_test_flow_pppoe(struct kunit *test)
{
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	const struct ppe_test_attr vid8 = PPE_TEST_U16(IFLA_VLAN_ID, 8);
	struct ppe_test_flows *t =
		ppe_test_flows_ports(test, BIT(1) | BIT(2) | BIT(4) | BIT(5), 32);
	struct ppe_test_net *n = t->n;
	struct ppe_test_side a, a1, w, w4, w7, other;
	struct ppe_test_conn *x;
	unsigned int i, k, d;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan",
						&vid7, 1, ppe_test_net_port(n, 5)),
			0);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 2, "vlan",
						&vid8, 1, ppe_test_net_port(n, 5)),
			0);
	ppe_test_settled(n);
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	w = ppe_test_port_side(t, 5, 2, 0, 77);
	w7 = ppe_test_port_side(t, 5, 2, 7, 77);

	/* Connections share the session they are in. */
	ppe_test_flow_new(t, &a, &w, false, IPPROTO_TCP, PPE_TEST_SNAT);
	ppe_test_flow_new(t, &a, &w, false, IPPROTO_UDP, PPE_TEST_DNAT);
	ppe_test_flow_new(t, &a, &w, true, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_flow_new(t, &a, &w, false, IPPROTO_GRE, PPE_TEST_ROUTE);
	ppe_test_flow_check(t, "one session");
	for (i = 0; i < t->num; i++)
		for (d = 0; d < 2; d++)
			for (k = 1; k < ARRAY_SIZE(ppe_test_odds); k++) {
				const struct ppe_test_odd *odd = &ppe_test_odds[k];
				const struct ppe_test_way *way = &t->conn[i].way[d];

				if ((!odd->proto || odd->proto == way->proto) &&
				    !(way->v6 && (odd->no_sum || odd->bad_sum)))
					ppe_test_flow_send(t, way, odd, false,
							   odd->host, "a session");
			}

	/* Another number, another server, and both in another VLAN */
	other = w;
	other.session = 78;
	ppe_test_flow_new(t, &a, &other, false, IPPROTO_UDP, PPE_TEST_SNAT);
	other = w;
	other.peer[3] = 1;
	ppe_test_flow_new(t, &a, &other, false, IPPROTO_UDP, PPE_TEST_SNAT);
	other = ppe_test_port_side(t, 5, 2, 8, 79);
	ppe_test_flow_new(t, &a, &other, false, IPPROTO_UDP, PPE_TEST_SNAT);
	ppe_test_flow_new(t, &a, &other, true, IPPROTO_TCP, PPE_TEST_ROUTE);
	ppe_test_flow_check(t, "four sessions");

	/* The same session in two VLANs of a port: the second one has no room. */
	x = &t->conn[t->num++];
	ppe_test_connect(x, &a, &w7, false, IPPROTO_UDP, PPE_TEST_SNAT, t->num);
	ppe_test_flow_fill(x);
	k = ppe_test_flow_shown(t, "no_room");
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, 0), -ENOSPC);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_shown(t, "no_room"), k + 1);
	ppe_test_flow_check(t, "a session twice");
	/* The switch would take it for the way back of the other one. */
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, 1), -ENOSPC);
	ppe_test_flow_check(t, "the way back of a session twice");

	/* One direction is enough for the session. */
	for (d = 0; d < 2; d++) {
		for (i = 0; i < t->num; i++)
			if (t->conn[i].in[!d])
				KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[i], !d), 0);
		ppe_test_flow_check(t, "one direction of a session");
		for (i = 0; i < t->num - 1; i++)
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[i], !d), 0);
		ppe_test_flow_check(t, "both directions again");
	}
	for (i = 0; i < 4; i++)
		for (d = 0; d < 2; d++)
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[i], d), 0);
	for (d = 0; d < 2; d++)
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, d), 0);
	ppe_test_flow_check(t, "the session is free for the other VLAN");
	ppe_test_flows_empty(t);

	/* Two ports with the same session. The switch tells their flows by the addresses. */
	a1 = ppe_test_port_side(t, 1, 1, 0, 0);
	w4 = ppe_test_port_side(t, 4, 2, 0, 77);
	for (i = 0; i < 4; i++) {
		x = &t->conn[t->num++];
		ppe_test_connect(x, i & 1 ? &a1 : &a, i & 1 ? &w4 : &w, i & 2,
				 IPPROTO_UDP, PPE_TEST_ROUTE, i);
		ppe_test_flow_fill(x);
		for (d = 0; d < 2; d++)
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, d), 0);
	}
	ppe_test_flow_check(t, "a session on two ports");

	ppe_test_flows_empty(t);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 2);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/*
 * A bond has got or lost a port. The flows over it are gone, and the flowtable asks for
 * them again.
 */
static void ppe_test_flows_again(struct ppe_test_flows *t, const char *what)
{
	struct ppe_test_conn *c;
	unsigned int d;

	for (c = t->conn; c < t->conn + t->num; c++)
		for (d = 0; d < 2; d++) {
			if (!c->in[d])
				continue;
			KUNIT_EXPECT_NE_MSG(t->n->test,
					    ppe_test_flow_call(t, &c->flow->tuplehash[d].tuple,
							       FLOW_CLS_STATS, NULL), 0,
					    "%s: way %u is still there", what, d);
			KUNIT_EXPECT_EQ_MSG(t->n->test, ppe_test_flow_add(t, c, d), 0,
					    "%s: way %u", what, d);
		}
}

/* Both directions through a bond, and a port of it that goes and comes back */
static void ppe_test_flow_bond(struct kunit *test)
{
	static const u8 modes[] = { BOND_MODE_ACTIVEBACKUP, BOND_MODE_XOR };
	struct ppe_test_flows *t =
		ppe_test_flows_ports(test, BIT(2) | BIT(4) | BIT(5), 8);
	struct ppe_test_net *n = t->n;
	struct net_device *bond, *port4, *port5;
	struct ppe_test_side a, w;
	unsigned int m, i, k;

	port4 = ppe_test_net_port(n, 4);
	port5 = ppe_test_net_port(n, 5);
	for (m = 0; m < 2 * ARRAY_SIZE(modes); m++) {
		bond = ppe_test_bond(n, PPE_TEST_FOREIGN + 1, modes[m / 2],
				     BOND_XMIT_POLICY_LAYER23);
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, port4, bond), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, port5, bond), 0);
		ppe_test_settled(n);
		a = ppe_test_port_side(t, 2, 1, 0, 0);
		w = ppe_test_port_side(t, 4, 2, 0, m & 1 ? 77 : 0);
		w.l3 = bond;
		w.dev = bond;
		w.ports = BIT(4) | BIT(5);
		if (modes[m / 2] == BOND_MODE_ACTIVEBACKUP)
			w.ports = BIT(4);
		ether_addr_copy(w.router, bond->dev_addr);

		ppe_test_flow_new(t, &a, &w, false, IPPROTO_UDP, PPE_TEST_SNAT);
		ppe_test_flow_new(t, &a, &w, true, IPPROTO_UDP, PPE_TEST_ROUTE);
		for (i = 0; i < 2; i++) {
			for (k = 0; k < t->num; k++)
				t->conn[k].way[1].port = 4 + i;
			ppe_test_flow_check(t, "through a bond");
		}

		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, port4, NULL), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_updown(n, port4, true), 0);
		ppe_test_links(n);
		ppe_test_settled(n);
		w.ports = BIT(5);
		w.port = 5;
		for (k = 0; k < t->num; k++)
			t->conn[k].way[0].ports = BIT(5);
		ppe_test_flows_again(t, "a port has left the bond");
		ppe_test_flow_new(t, &a, &w, false, IPPROTO_TCP, PPE_TEST_SNAT);
		ppe_test_flow_check(t, "a port has left the bond");

		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, port4, bond), 0);
		ppe_test_settled(n);
		if (modes[m / 2] != BOND_MODE_ACTIVEBACKUP)
			w.ports = BIT(4) | BIT(5);
		for (k = 0; k < t->num; k++)
			t->conn[k].way[0].ports = w.ports;
		ppe_test_flows_again(t, "a port is in the bond again");
		ppe_test_flow_new(t, &a, &w, true, IPPROTO_TCP, PPE_TEST_ROUTE);
		for (i = 0; i < 2; i++) {
			for (k = 0; k < t->num; k++)
				t->conn[k].way[1].port = 4 + i;
			ppe_test_flow_check(t, "a port is in the bond again");
		}
		ppe_test_flows_empty(t);
		ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
		KUNIT_ASSERT_EQ(test, ppe_test_updown(n, port4, true), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_updown(n, port5, true), 0);
		ppe_test_links(n);
	}
	ppe_test_flows_stop(t);
}

/* The way out through a bond of ports 4 and 5 */
static struct ppe_test_side ppe_test_bond_side(struct ppe_test_flows *t, struct net_device *bond,
					       u16 session)
{
	struct ppe_test_side w = ppe_test_port_side(t, 4, 2, 0, session);

	w.l3 = bond;
	w.dev = bond;
	w.ports = BIT(4) | BIT(5);
	ether_addr_copy(w.router, bond->dev_addr);

	return w;
}

static void ppe_test_flows_forget(struct ppe_test_flows *t, unsigned int from)
{
	unsigned int i;

	for (i = from; i < t->num; i++)
		memset(t->conn[i].in, 0, sizeof(t->conn[i].in));
}

/*
 * A flowtable with a bond instead of its ports, as the kernel has it if packets arrive at
 * the bond. That has no driver to ask, and the switch hears of it by another way.
 */
static void ppe_test_flow_bond_table(struct kunit *test)
{
	enum flow_block_binder_type in = FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS;
	struct ppe_test_net *n = ppe_test_net_start(test, BIT(2) | BIT(3) | BIT(4) | BIT(5));
	struct ppe_test_flows *t = ppe_test_flows_start(n, false, 8);
	struct list_head *cbs = &t->ft.data.flow_block.cb_list;
	struct net_device *bond, *other;
	struct ppe_test_side a, b, w;
	struct ppe_test_fail fail;
	struct ppe_test_conn *c;
	unsigned int i, turn;
	int ret;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN, "dummy", NULL, 0, NULL), 0);
	other = n->dev[PPE_TEST_FOREIGN];
	bond = ppe_test_bond(n, PPE_TEST_FOREIGN + 1, BOND_MODE_XOR, BOND_XMIT_POLICY_LAYER23);
	/* Neither is one of the switch's. */
	KUNIT_EXPECT_EQ(test, ppe_test_block_cmd(t, other, FLOW_BLOCK_BIND, in), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_test_block_cmd(t, bond, FLOW_BLOCK_BIND, in), -EOPNOTSUPP);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 4), bond), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 5), bond), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_block_cmd(t, bond, FLOW_BLOCK_UNBIND, in), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_test_block_cmd(t, bond, FLOW_BLOCK_UNBIND + 1, in),
			-EOPNOTSUPP);

	/* Whatever goes wrong, the kernel only says that nobody has taken the flowtable. */
	for (i = 0; i < 9; i++) {
		ppe_test_fail_under(test, &fail, PPE_TEST_SLAB, "ppe_flow_bond_setup");
		atomic_set(&fail.left, i);
		ret = ppe_test_block_cmd(t, bond, FLOW_BLOCK_BIND, in);
		if (!ppe_test_fail_stop(&fail))
			break;
		KUNIT_EXPECT_EQ_MSG(test, ret, -EOPNOTSUPP, "allocation %u", i);
		KUNIT_EXPECT_TRUE(test, list_empty(cbs));
	}
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, i, 2);
	KUNIT_EXPECT_EQ(test, ppe_test_block_cmd(t, bond, FLOW_BLOCK_UNBIND, in), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(cbs));

	/* The flows stay until the last device has left, whichever that is. */
	for (turn = 0; turn < 2; turn++) {
		if (turn)
			ppe_test_flow_device(t, bond, true);
		ppe_test_flow_device(t, ppe_test_net_port(n, 2), true);
		if (!turn)
			ppe_test_flow_device(t, bond, true);
		a = ppe_test_port_side(t, 2, 1, 0, 0);
		w = ppe_test_bond_side(t, bond, turn ? 77 : 0);
		c = ppe_test_flow_new(t, &a, &w, false, IPPROTO_UDP, PPE_TEST_SNAT);
		ppe_test_flow_new(t, &a, &w, true, IPPROTO_TCP, PPE_TEST_ROUTE);
		ppe_test_flow_check(t, "a bond in the flowtable");
		ppe_test_flow_nodevice(t);
		ppe_test_flow_held(t, "one device is left");
		ppe_test_flow_send(t, &c->way[0], &ppe_test_odds[0], false, false,
				   "one device is left");
		ppe_test_flow_nodevice(t);
		KUNIT_EXPECT_TRUE(test, list_empty(cbs));
		ppe_test_flows_forget(t, 0);
		ppe_test_flow_held(t, "no device is left");
		t->num = 0;
	}

	/* The flows of other ports stay when the bond has one less. */
	ppe_test_flow_device(t, bond, true);
	ppe_test_flow_device(t, ppe_test_net_port(n, 2), true);
	ppe_test_flow_device(t, ppe_test_net_port(n, 3), true);
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	b = ppe_test_port_side(t, 3, 3, 0, 0);
	w = ppe_test_bond_side(t, bond, 0);
	ppe_test_flow_new(t, &a, &b, false, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_flow_new(t, &a, &w, false, IPPROTO_UDP, PPE_TEST_SNAT);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 4), NULL), 0);
	ppe_test_settled(n);
	ppe_test_flows_forget(t, 1);
	t->conn[1].way[0].ports = BIT(5);
	t->conn[1].way[1].port = 5;
	ppe_test_flow_held(t, "one port less");
	ppe_test_flow_check(t, "one port less");
	t->num = 1;
	ppe_test_flows_empty(t);

	/* The driver goes and comes back with the bond in the flowtable. */
	ppe_test_flow_nodevice(t);
	ppe_test_flow_nodevice(t);
	ppe_test_net_rebind(n);
	KUNIT_EXPECT_TRUE(test, list_empty(cbs));
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 4), bond), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 5), bond), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_block_cmd(t, bond, FLOW_BLOCK_BIND, in), 0);
	ppe_test_flow_device(t, ppe_test_net_port(n, 2), true);
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	w = ppe_test_bond_side(t, bond, 0);
	ppe_test_flow_new(t, &a, &w, true, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_flow_check(t, "the driver is back");
	ppe_test_flows_stop(t);
}

struct ppe_test_race {
	struct ppe_test_flows *t;
	struct work_struct flow;
	struct work_struct port;
	int ret;
};

static void ppe_test_race_flow(struct work_struct *work)
{
	struct ppe_test_race *r = container_of(work, struct ppe_test_race, flow);

	r->ret = ppe_test_flow_add(r->t, &r->t->conn[1], 0);
}

static void ppe_test_race_port(struct work_struct *work)
{
	struct ppe_test_net *n = container_of(work, struct ppe_test_race, port)->t->n;

	ppe_test_master(n, ppe_test_net_port(n, 4), NULL);
}

/*
 * A flow comes between the moment that a port leaves the bond and the one that the flows
 * through the bond go. Its session has an entry that still has the port.
 */
static void ppe_test_flow_bond_race(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(4) | BIT(5), 4);
	struct ppe_test_race r = { .t = t };
	struct ppe_test_net *n = t->n;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_test_side a, w;
	struct net_device *bond;

	bond = ppe_test_bond(n, PPE_TEST_FOREIGN + 1, BOND_MODE_XOR, BOND_XMIT_POLICY_LAYER23);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 4), bond), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 5), bond), 0);
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	w = ppe_test_bond_side(t, bond, 77);
	ppe_test_flow_new(t, &a, &w, false, IPPROTO_UDP, PPE_TEST_SNAT);
	ppe_test_connect(&t->conn[1], &a, &w, false, IPPROTO_TCP, PPE_TEST_SNAT, 2);
	ppe_test_flow_fill(&t->conn[1]);
	t->num = 2;

	INIT_WORK_ONSTACK(&r.flow, ppe_test_race_flow);
	INIT_WORK_ONSTACK(&r.port, ppe_test_race_port);
	/* Both wait for this, and get it in the order in which they came. */
	mutex_lock(&ppe->conf);
	queue_work(system_dfl_wq, &r.flow);
	msleep(50);
	queue_work(system_dfl_wq, &r.port);
	msleep(100);
	mutex_unlock(&ppe->conf);
	flush_work(&r.flow);
	flush_work(&r.port);
	destroy_work_on_stack(&r.flow);
	destroy_work_on_stack(&r.port);
	KUNIT_EXPECT_EQ(test, r.ret, 0);
	ppe_test_settled(n);
	ppe_test_flows_forget(t, 0);
	ppe_test_flow_held(t, "a port has left");
	t->num = 0;

	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, 4), true), 0);
	ppe_test_links(n);
	w.ports = BIT(5);
	w.port = 5;
	ppe_test_flow_new(t, &a, &w, false, IPPROTO_UDP, PPE_TEST_SNAT);
	ppe_test_flow_check(t, "with the other port");
	ppe_test_flows_stop(t);
}

/* The domain of an interface has changed: what came from there or went there is gone. */
static void ppe_test_flow_left(struct ppe_test_flows *t, unsigned int port, u16 vid)
{
	unsigned int i, d;

	for (i = 0; i < t->num; i++)
		for (d = 0; d < 2; d++)
			if (t->conn[i].way[d].port == port && t->conn[i].way[d].in.vid == vid) {
				t->conn[i].in[0] = false;
				t->conn[i].in[1] = false;
			}
}

static void ppe_test_flow_leave(struct kunit *test)
{
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	struct ppe_test_flows *t =
		ppe_test_flows_ports(test, BIT(2) | BIT(3) | BIT(5), 8);
	struct ppe_test_net *n = t->n;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_test_side a, b, w;
	struct ppe_test_conn *x, *y, *z;
	struct net_device *br;
	unsigned int v6, i, d;

	a = ppe_test_port_side(t, 2, 1, 0, 0);
	b = ppe_test_port_side(t, 3, 3, 0, 0);
	for (v6 = 0; v6 < 2; v6++) {
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1,
							"vlan", &vid7, 1,
							ppe_test_net_port(n, 5)), 0);
		br = ppe_test_bridge(n, PPE_TEST_FOREIGN + 2, false, false);
		ppe_test_settled(n);
		w = ppe_test_port_side(t, 5, 2, 7, 77);
		x = ppe_test_flow_new(t, &a, &w, v6, IPPROTO_UDP, PPE_TEST_ROUTE);
		y = ppe_test_flow_new(t, &b, &w, v6, IPPROTO_UDP, PPE_TEST_ROUTE);
		z = ppe_test_flow_new(t, &a, &b, v6, IPPROTO_UDP, PPE_TEST_ROUTE);
		ppe_test_flow_check(t, "all are there");

		/* A port goes into a bridge, and out of it. */
		for (i = 0; i < 2; i++) {
			ppe_test_join(n, ppe_test_net_port(n, 2), i ? NULL : br);
			ppe_test_settled(n);
			ppe_test_flow_left(t, 2, 0);
			ppe_test_flow_check(t, i ? "the port has left the bridge" :
						   "a port has joined a bridge");
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, x, 0), -ENOENT);
			for (d = 0; d < 2; d++) {
				KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, d), 0);
				KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, z, d), 0);
			}
			ppe_test_flow_check(t, "asked for again");
		}

		/* The interface of a session goes. */
		ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
		ppe_test_settled(n);
		for (d = 0; d < 2; d++) {
			x->in[d] = false;
			y->in[d] = false;
		}
		ppe_test_flow_held(t, "the VLAN interface is gone");
		ppe_test_flow_send(t, &z->way[0], &ppe_test_odds[0], false, false,
				   "without the VLAN");
		ppe_test_flow_send(t, &x->way[1], &ppe_test_odds[0], false, true,
				   "without the VLAN");
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, 1), -EOPNOTSUPP);
		ppe_test_flow_held(t, "no domain, no flow");

		/* Bridges need every domain. */
		rtnl_lock();
		ppe_l2_make_room(ppe, ppe->res[PPE_RES_VSI].count);
		rtnl_unlock();
		KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_VSI), 0);
		for (d = 0; d < 2; d++)
			z->in[d] = false;
		ppe_test_flow_check(t, "bridges have every domain");
		for (i = 0; i < t->num; i++)
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[i], 0),
					-EOPNOTSUPP);
		ppe_test_flow_check(t, "no interface has a domain");

		/* As it was at the start */
		scoped_guard(spinlock_bh, &ppe->l2->lock)
			ppe->l2->spare = n->spare;
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1,
							"vlan", &vid7, 1,
							ppe_test_net_port(n, 5)), 0);
		ppe_test_settled(n);
		for (i = 0; i < t->num; i++)
			for (d = 0; d < 2; d++)
				KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[i],
									d), 0);
		ppe_test_flow_check(t, "every interface has one again");
		ppe_test_flows_empty(t);
		ppe_test_link_del(n, PPE_TEST_FOREIGN + 2);
		ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	}
	ppe_test_flows_stop(t);
}

/* Without memory nothing changes, and nothing is counted as refused. */
static void ppe_test_flow_memory(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, BIT(2) | BIT(5));
	struct ppe_test_flows *t = ppe_test_flows_start(n, false, 2);
	struct net_device *port2 = ppe_test_net_port(n, 2);
	enum flow_block_binder_type in = FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS;
	struct ppe_test_side a, w;
	struct ppe_test_fail fail;
	unsigned int k, d, hits, total = 0;
	struct ppe_test_conn *c;
	int ret;

	for (k = 0;; k++) {
		ppe_test_fail_start(test, &fail, PPE_TEST_SLAB, false, k, 1);
		ret = ppe_test_block_cmd(t, port2, FLOW_BLOCK_BIND, in);
		hits = ppe_test_fail_stop(&fail);
		if (!hits)
			break;
		KUNIT_EXPECT_EQ_MSG(test, ret, -ENOMEM, "allocation %u", k);
		KUNIT_EXPECT_TRUE(test, list_empty(&t->ft.data.flow_block.cb_list));
		KUNIT_EXPECT_EQ(test, ppe_test_block_cmd(t, port2, FLOW_BLOCK_UNBIND,
							 in), -ENOENT);
	}
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, k, 2);
	KUNIT_EXPECT_EQ(test, ppe_test_block_cmd(t, port2, FLOW_BLOCK_UNBIND, in), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&t->ft.data.flow_block.cb_list));

	ppe_test_flow_device(t, port2, true);
	ppe_test_flow_device(t, ppe_test_net_port(n, 5), true);
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	w = ppe_test_port_side(t, 5, 2, 0, 77);
	c = &t->conn[0];
	t->num = 1;
	ppe_test_connect(c, &a, &w, false, IPPROTO_UDP, PPE_TEST_SNAT, 1);
	ppe_test_flow_fill(c);
	for (d = 0; d < 2; d++)
		for (k = 0;; k++) {
			ppe_test_fail_start(test, &fail, PPE_TEST_SLAB, false, k, 1);
			ret = ppe_test_flow_add(t, c, d);
			hits = ppe_test_fail_stop(&fail);
			if (!hits)
				break;
			total++;
			KUNIT_EXPECT_EQ_MSG(test, ret, -ENOMEM, "allocation %u", k);
			ppe_test_flow_check(t, "no memory");
			KUNIT_EXPECT_EQ(test, ppe_test_flow_shown(t, "no_room"), 0);
		}
	KUNIT_EXPECT_GE(test, total, 2);
	ppe_test_flow_check(t, "there is memory");
	ppe_test_flows_stop(t);
}

/* What a flowtable and a port ask of the driver, right and wrong */
static void ppe_test_flow_block(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3e);
	struct ppe_test_flows *t = ppe_test_flows_start(n, false, 2);
	struct ppe_test_flows *u = ppe_test_flows_start(n, false, 2);
	enum flow_block_binder_type in = FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS;
	struct net_device *port2 = ppe_test_net_port(n, 2);
	struct ppe_test_side a, b, c, d;
	struct ppe_test_conn *x, *y;
	struct flow_cls_offload cls = { .command = FLOW_CLS_TMPLT_CREATE };
	struct flow_offload_tuple nobody = {};
	struct flow_stats stats;
	struct flow_block_cb *cb;
	unsigned int i;

	KUNIT_EXPECT_EQ(test, port2->netdev_ops->ndo_setup_tc(port2, TC_SETUP_BLOCK,
							      &cls), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_test_block_cmd(t, port2, FLOW_BLOCK_BIND,
						 FLOW_BLOCK_BINDER_TYPE_CLSACT_EGRESS),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_test_block_cmd(t, port2, FLOW_BLOCK_UNBIND, in),
			-ENOENT);
	KUNIT_EXPECT_EQ(test, ppe_test_block_cmd(t, port2, FLOW_BLOCK_UNBIND + 1, in),
			-EOPNOTSUPP);
	KUNIT_EXPECT_TRUE(test, list_empty(&t->ft.data.flow_block.cb_list));

	/* Two flowtables, each with two ports */
	ppe_test_flow_device(t, port2, true);
	ppe_test_flow_device(t, ppe_test_net_port(n, 5), true);
	ppe_test_flow_device(u, ppe_test_net_port(n, 3), true);
	ppe_test_flow_device(u, ppe_test_net_port(n, 4), true);
	KUNIT_EXPECT_TRUE(test, list_is_singular(&t->ft.data.flow_block.cb_list));
	KUNIT_EXPECT_TRUE(test, list_is_singular(&u->ft.data.flow_block.cb_list));

	cb = list_first_entry(&t->ft.data.flow_block.cb_list, struct flow_block_cb,
			      list);
	KUNIT_EXPECT_EQ(test, cb->cb(TC_SETUP_BLOCK, &cls, cb->cb_priv), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, cb->cb(TC_SETUP_CLSFLOWER, &cls, cb->cb_priv),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_call(t, &nobody, FLOW_CLS_DESTROY, NULL),
			-ENOENT);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_call(t, &nobody, FLOW_CLS_STATS, &stats),
			-ENOENT);

	a = ppe_test_port_side(t, 2, 1, 0, 0);
	b = ppe_test_port_side(t, 5, 2, 0, 0);
	c = ppe_test_port_side(t, 3, 3, 0, 0);
	d = ppe_test_port_side(t, 4, 4, 0, 0);
	for (i = 0; i < 2; i++) {
		x = ppe_test_flow_new(t, &a, &b, i, IPPROTO_UDP, PPE_TEST_ROUTE);
		y = ppe_test_flow_new(u, &c, &d, i, IPPROTO_UDP, PPE_TEST_ROUTE);
		ppe_test_flow_send(t, &x->way[0], &ppe_test_odds[0], false, false,
				   "the first flowtable");
		ppe_test_flow_send(u, &y->way[0], &ppe_test_odds[0], false, false,
				   "the second flowtable");
	}

	/* The flows go with the last port of their flowtable. */
	ppe_test_flow_nodevice(t);
	ppe_test_flow_send(t, &x->way[0], &ppe_test_odds[0], false, false,
			   "one port is left");
	KUNIT_EXPECT_FALSE(test, list_empty(&t->ft.data.flow_block.cb_list));
	ppe_test_flow_nodevice(t);
	KUNIT_EXPECT_TRUE(test, list_empty(&t->ft.data.flow_block.cb_list));
	ppe_test_flow_held(u, "one flowtable is left");
	ppe_test_flow_check(u, "one flowtable is left");
	t->num = 0;
	while (!list_empty(&u->hook.ops_list))
		ppe_test_flow_nodevice(u);
	u->num = 0;
	ppe_test_flow_held(u, "no flowtable is left");
	ppe_test_end_now(n->hw, ppe_test_flows_free, u);
	ppe_test_flows_stop(t);
}

static u32 ppe_test_prio;

static void ppe_test_twist_prio(struct flow_rule *r)
{
	struct flow_action_entry *last = &r->action.entries[r->action.num_entries];

	r->action.num_entries++;
	last->id = FLOW_ACTION_PRIORITY;
	last->priority = ppe_test_prio;
}

/*
 * What the kernel sends first goes to the queue for sparse flows, as it goes to
 * the first band of pfifo_fast. That is what priomap has in tc-prio(8).
 */
static void ppe_test_flow_prio(struct kunit *test)
{
	static const u32 prios[] = {
		0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 0x10006,
	};
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 2);
	struct ppe_test_side a = ppe_test_port_side(t, 2, 1, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(t, 5, 2, 0, 0);
	struct ppe_model *m = t->n->hw->m;
	struct ppe_test_conn *c = &t->conn[0];
	unsigned int i, v6;
	int entry;

	t->num = 1;
	for (v6 = 0; v6 < 2; v6++) {
		ppe_test_connect(c, &a, &b, v6, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
		ppe_test_flow_fill(c);
		for (i = 0; i < ARRAY_SIZE(prios); i++) {
			ppe_test_prio = prios[i];
			t->twist = ppe_test_twist_prio;
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), 0);
			t->twist = NULL;
			ppe_test_flow_check(t, "with a priority");
			entry = ppe_test_flow_entry(t, &c->way[0]);
			KUNIT_ASSERT_GE(test, entry, 0);
			KUNIT_EXPECT_EQ_MSG(test, ppe_model_prio_by(m, PPE_MODEL_BY_FLOW, 0, entry),
					    prios[i] >= 6 && prios[i] <= 15 ?
					    PPE_PRIO_SPARSE : -1, "priority %#x",
					    prios[i]);
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, c, 0), 0);
			if (ppe_model_is_cppe(m))
				KUNIT_EXPECT_EQ_MSG(test, ppe_model_prio_by(m, PPE_MODEL_BY_FLOW, 0,
									    entry), -1,
						    "priority %#x, the flow is gone", prios[i]);
		}
	}
	ppe_test_flows_stop(t);
}

/* A row of the list for each flow, with what the switch does */
static void ppe_test_flow_show(struct kunit *test)
{
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 4);
	struct seq_file s = { .size = 8 * PAGE_SIZE };
	struct ppe_test_net *n = t->n;
	struct ppe_test_conn *c;
	struct ppe_test_side a, w;
	unsigned int d, i, was = 0;
	char want[80], *line, *at;
	int entry;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan",
						&vid7, 1, ppe_test_net_port(n, 5)),
			0);
	ppe_test_settled(n);
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	w = ppe_test_port_side(t, 5, 2, 7, 77);
	c = ppe_test_flow_new(t, &a, &w, false, IPPROTO_UDP, PPE_TEST_SNAT);
	for (i = 0; i < 3; i++)
		ppe_test_flow_send(t, &c->way[0], &ppe_test_odds[0], false, false,
				   "shown");
	ppe_test_flow_stats_are(t, c, 0, 3, 3 * PPE_TEST_LEN, "shown");

	s.buf = kunit_kzalloc(test, s.size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s.buf);
	ppe_flow_show(n->hw->ppe, &s);
	KUNIT_ASSERT_FALSE(test, seq_has_overflowed(&s));
	KUNIT_EXPECT_TRUE_MSG(test, strstarts(s.buf,
					      "flows 2, peak 2, evicted 0\nrefused: match 0 "),
			      "%s", s.buf);
	at = strstr(s.buf, "\nentry domain port vlan to vlan nexthop session from frames rate shaped sparse\n");
	KUNIT_ASSERT_NOT_NULL(test, at);
	at = strchr(at + 1, '\n') + 1;
	for (i = 0; i < 2; i++) {
		unsigned int idx, vsi, port, in_vid, to, vid, nexthop, frames, rate;
		int session, from;

		line = strsep(&at, "\n");
		KUNIT_ASSERT_NOT_NULL(test, line);
		KUNIT_ASSERT_EQ_MSG(test, sscanf(line, "%u %u %u %u %u %u %u %d %d %u %u",
						 &idx, &vsi, &port, &in_vid, &to, &vid,
						 &nexthop, &session, &from, &frames, &rate),
				    11, "%s", line);
		d = port == 5;
		entry = ppe_test_flow_entry(t, &c->way[d]);
		snprintf(want, sizeof(want), "%d %u %u %u %u %u %u %d %d %u %u - 0", entry,
			 vsi, d ? 5 : 2, d ? 7 : 0, d ? 2 : 5, d ? 0 : 7, nexthop,
			 d ? -1 : 0, d ? 0 : -1, frames, rate);
		KUNIT_EXPECT_STREQ(test, line, want);
		KUNIT_EXPECT_NE(test, vsi, was);
		was = vsi;
	}
	KUNIT_EXPECT_STREQ(test, at, "");
	ppe_test_flows_empty(t);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/* Whatever is asked in whatever order, the switch has what it should have. */

#define PPE_TEST_FLOWS		40

static void ppe_test_flow_seed(struct ppe_test_flows *t, u64 seed)
{
	static const enum ppe_test_nat nats[] = {
		PPE_TEST_ROUTE, PPE_TEST_SNAT, PPE_TEST_SNAT_ADDR, PPE_TEST_DNAT,
		PPE_TEST_DNAT_ADDR,
	};
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	struct ppe_test_net *n = t->n;
	struct kunit *test = n->test;
	struct ppe_test_side lan[5], wan[3];
	struct net_device *br;
	/* Flows that go to the VLAN, from when it had no interface */
	DECLARE_BITMAP(nowhere, PPE_TEST_FLOWS) = {};
	DECLARE_BITMAP(kept, PPE_TEST_FLOWS);
	bool vlan = true, bridged = false;
	struct ppe_test_conn *c;
	struct rnd_state rnd;
	unsigned int step, i, d;
	struct ppe_shape_conf conf = {
		.rate = 100000000, .overhead = 18, .target = 5000,
		.interval = 100000, .port = 5, .classes = 1,
	};
	char what[48];

	ppe_test_random(&rnd, seed);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan",
						&vid7, 1, ppe_test_net_port(n, 5)),
			0);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 2, "vlan",
						&vid10, 1, ppe_test_net_port(n, 2)),
			0);
	br = ppe_test_bridge(n, PPE_TEST_FOREIGN + 3, false, false);
	ppe_test_settled(n);
	for (i = 0; i < 4; i++)
		lan[i] = ppe_test_port_side(t, i + 1, i + 3, 0, 0);
	lan[4] = ppe_test_port_side(t, 2, 7, 10, 0);
	wan[0] = ppe_test_port_side(t, 5, 0, 0, 0);
	wan[1] = ppe_test_port_side(t, 5, 1, 0, 77);
	wan[2] = ppe_test_port_side(t, 5, 2, 7, 78);
	for (t->num = 0; t->num < PPE_TEST_FLOWS; t->num++) {
		bool v6 = prandom_u32_state(&rnd) & 1;

		c = &t->conn[t->num];
		ppe_test_connect(c, &lan[prandom_u32_state(&rnd) % ARRAY_SIZE(lan)],
				 &wan[prandom_u32_state(&rnd) % ARRAY_SIZE(wan)], v6,
				 prandom_u32_state(&rnd) & 1 ? IPPROTO_TCP : IPPROTO_UDP,
				 v6 ? PPE_TEST_ROUTE :
				      nats[prandom_u32_state(&rnd) % ARRAY_SIZE(nats)],
				 t->num);
		ppe_test_flow_fill(c);
	}

	for (step = 0; step < 600 && !test->status; step++) {
		u32 op = prandom_u32_state(&rnd) % 42;
		bool gone, none;

		c = &t->conn[prandom_u32_state(&rnd) % PPE_TEST_FLOWS];
		d = prandom_u32_state(&rnd) & 1;
		gone = c->way[d].in.vid == 10 && !vlan;
		none = c->way[!d].in.vid == 10 && !vlan && t->shaped[PPE_SHAPE_DOWN];
		snprintf(what, sizeof(what), "seed %llu step %u: %u", seed, step, op);
		switch (op) {
		case 0 ... 17:
			if (d && !c->in[1])
				__assign_bit(c - t->conn, nowhere, c->way[0].in.vid == 10 && !vlan);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, c, d),
					    gone ? -EOPNOTSUPP : none ? -ENOSPC : 0, "%s", what);
			break;
		case 18 ... 29: {
			bool was = c->in[d];

			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_del(t, c, d),
					    was ? 0 : -ENOENT, "%s", what);
			break;
		}
		case 30 ... 36:
			ppe_test_flow_send(t, &c->way[d], &ppe_test_odds[0], false,
					   !c->in[d], what);
			break;
		case 37:
			ppe_test_flow_check(t, what);
			break;
		case 38:
			bridged = !bridged;
			ppe_test_join(n, ppe_test_net_port(n, 1), bridged ? br : NULL);
			ppe_test_settled(n);
			ppe_test_flow_left(t, 1, 0);
			break;
		case 39:
			vlan = !vlan;
			if (vlan)
				KUNIT_EXPECT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 2,
									"vlan", &vid10, 1,
									ppe_test_net_port(n, 2)),
						0);
			else
				ppe_test_link_del(n, PPE_TEST_FOREIGN + 2);
			ppe_test_settled(n);
			if (vlan)
				break;
			/* A flow from the time without an interface knows no domain. */
			bitmap_zero(kept, PPE_TEST_FLOWS);
			for_each_set_bit(i, nowhere, PPE_TEST_FLOWS)
				__assign_bit(i, kept, t->conn[i].in[1]);
			ppe_test_flow_left(t, 2, 10);
			for_each_set_bit(i, kept, PPE_TEST_FLOWS)
				t->conn[i].in[1] = true;
			break;
		default:
			op -= 40;
			if (t->shaped[op]) {
				ppe_shape_clear(n->hw->ppe, op);
				t->shaped[op] = 0;
				break;
			}
			conf.classes = 4 - conf.classes;
			KUNIT_EXPECT_EQ_MSG(test, ppe_shape_set(n->hw->ppe, op, &conf,
								NULL), 0, "%s", what);
			t->shaped[op] = 5;
			/* What is shaped on its way there has to have a domain there. */
			for_each_set_bit(i, nowhere, PPE_TEST_FLOWS)
				if (op == PPE_SHAPE_DOWN)
					t->conn[i].in[1] = false;
			break;
		}
		if (!(step % 8))
			ppe_test_flow_held(t, what);
	}
	if (!test->status)
		ppe_test_flow_check(t, "at the end of the steps");
	for (i = 0; i < PPE_SHAPE_DIRS; i++) {
		ppe_shape_clear(n->hw->ppe, i);
		t->shaped[i] = 0;
	}
	ppe_test_flows_empty(t);
	for (i = PPE_TEST_DEVS; i--;)
		if (n->dev[i])
			ppe_test_link_del(n, i);
	ppe_test_settled(n);
}

static void ppe_test_flow_random(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_flows_ports(test, 0x3e, PPE_TEST_FLOWS);
	unsigned int i;

	for (i = 1; i <= 4; i++)
		ppe_test_flow_seed(t, i);
	ppe_test_flows_stop(t);
}

/* The driver goes away while there is a flowtable, and comes back. */
struct ppe_test_watch {
	struct notifier_block nb;
	struct ppe_test_flows *t;
};

/* As nft_flowtable_event(), when a port is unregistered */
static int ppe_test_flow_event(struct notifier_block *nb, unsigned long event,
			       void *ptr)
{
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	struct ppe_test_flows *t = container_of(nb, struct ppe_test_watch, nb)->t;

	struct nf_hook_ops *ops, *next;

	if (event == NETDEV_UNREGISTER)
		list_for_each_entry_safe(ops, next, &t->hook.ops_list, list)
			if (ops->dev == dev)
				ppe_test_flow_hook_del(t, ops);

	return NOTIFY_DONE;
}

static void ppe_test_flow_gone(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, BIT(2) | BIT(5));
	struct ppe_test_flows *t = ppe_test_flows_start(n, false, 8);
	struct ppe_test_watch watch = {
		.nb.notifier_call = ppe_test_flow_event,
		.t = t,
	};
	struct ppe_test_side a, w;
	unsigned int i, k;

	for (i = 0; i < 2; i++) {
		ppe_test_flow_device(t, ppe_test_net_port(n, 2), true);
		ppe_test_flow_device(t, ppe_test_net_port(n, 5), true);
		a = ppe_test_port_side(t, 2, 1, 0, 0);
		w = ppe_test_port_side(t, 5, 2, 0, 77);
		ppe_test_flow_new(t, &a, &w, false, IPPROTO_UDP, PPE_TEST_SNAT);
		ppe_test_flow_new(t, &a, &w, true, IPPROTO_TCP, PPE_TEST_ROUTE);
		ppe_test_flow_check(t, "before the driver goes");
		KUNIT_ASSERT_EQ(test, register_netdevice_notifier(&watch.nb), 0);
		/* It has still to end some of them. */
		scoped_guard(mutex, &n->hw->ppe->conf)
			for (k = 0; k < n->hw->ppe->tbl[PPE_TBL_FLOW_FLAT].count; k++)
				ppe_flow_stray(n->hw->ppe, k);
		ppe_test_net_rebind(n);
		KUNIT_EXPECT_EQ(test, unregister_netdevice_notifier(&watch.nb), 0);
		KUNIT_EXPECT_TRUE(test, list_empty(&t->hook.ops_list));
		KUNIT_EXPECT_TRUE(test, list_empty(&t->ft.data.flow_block.cb_list));
		t->num = 0;
		ppe_test_flow_held(t, "the driver is back");
	}
	ppe_test_flows_stop(t);
}

/*
 * VLANs that are not the one of the flow: an S-VLAN of the same number, one of a
 * bridge that does not look at tags, and an interface that got no domain.
 */
static void ppe_test_flow_vlans(struct kunit *test)
{
	const struct ppe_test_attr stag[] = {
		PPE_TEST_U16(IFLA_VLAN_ID, 10),
		PPE_TEST_U16(IFLA_VLAN_PROTOCOL, htons(ETH_P_8021AD)),
	};
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(3) | BIT(5), 1);
	unsigned long *got = kunit_kcalloc(test, BITS_TO_LONGS(256), sizeof(long), GFP_KERNEL);
	struct ppe_test_net *n = t->n;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_test_conn *c = &t->conn[0];
	struct ppe_test_side v, w;
	struct net_device *br;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, got);
	t->num = 1;
	v = ppe_test_port_side(t, 2, 1, 10, 0);
	w = ppe_test_port_side(t, 5, 2, 0, 0);
	ppe_test_connect(c, &v, &w, false, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
	ppe_test_flow_fill(c);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan", stag, 2, v.dev),
			0);
	ppe_test_settled(n);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), -EOPNOTSUPP);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 2, "vlan", stag, 1, v.dev),
			0);
	ppe_test_settled(n);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 1), 0);
	ppe_test_flow_check(t, "a C-VLAN beside an S-VLAN");
	ppe_test_flows_empty(t);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 2);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);

	br = ppe_test_bridge(n, PPE_TEST_FOREIGN + 1, true, false);
	ppe_test_join(n, v.dev, br);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, v.dev, 10, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, br, 10, 0), 0);
	ether_addr_copy(v.router, br->dev_addr);
	ppe_test_connect(c, &v, &w, false, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
	ppe_test_flow_fill(c);
	t->num = 1;
	for (i = 0; i < 2; i++) {
		ppe_test_filter(n, br, i);
		ppe_test_settled(n);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, c, 0), i ? 0 : -EOPNOTSUPP,
				    "filtering is %u", i);
	}
	ppe_test_flow_check(t, "a VLAN of a bridge");
	ppe_test_flows_empty(t);
	t->num = 1;
	/* Only another port has it. */
	ppe_test_join(n, ppe_test_net_port(n, 3), br);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, 3), 10, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, v.dev, 10, -1), 0);
	ppe_test_settled(n);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), -EOPNOTSUPP);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, v.dev, 10, 0), 0);
	ppe_test_settled(n);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), 0);
	ppe_test_flow_check(t, "the port has the VLAN again");
	ppe_test_flows_empty(t);

	/* What is sent into a session finds its way without a domain. */
	scoped_guard(mutex, &ppe->conf)
		while ((i = ppe_res_get(ppe, PPE_RES_VSI, 1, 1, "test")) >= 0)
			__set_bit(i, got);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 4, "vlan", &vid7, 1, w.dev),
			0);
	ppe_test_settled(n);
	v = ppe_test_port_side(t, 5, 2, 7, 77);
	w = ppe_test_port_side(t, 2, 1, 10, 0);
	ether_addr_copy(w.router, br->dev_addr);
	ppe_test_connect(c, &w, &v, false, IPPROTO_UDP, PPE_TEST_SNAT, 1);
	ppe_test_flow_fill(c);
	t->num = 1;
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 1), -EOPNOTSUPP);
	t->one_way = BIT(5);
	ppe_test_flow_check(t, "a session without a domain");
	ppe_test_flows_empty(t);
	scoped_guard(mutex, &ppe->conf)
		for_each_set_bit(i, got, 256)
			ppe_res_put(ppe, PPE_RES_VSI, i, 1);
	ppe_test_flows_stop(t);
}

/* Send packets of a flow from elsewhere, and see that only the first one is lost. */
static void ppe_test_flow_stranger(struct ppe_test_flows *t, struct ppe_test_conn *c,
				   unsigned int d, unsigned int port, u16 vid, const char *what)
{
	static const struct {
		struct ppe_test_odd odd;
		bool other;			/* another sender */
	} kind[] = {
		{ { "from elsewhere" } },
		{ { "from elsewhere with TTL 1", .ttl = 1 } },
		{ { "from elsewhere, too large", .over = 1 } },
		{ { "from somebody else" }, true },
		{ { "from somebody else with options", .options = 1 }, true },
		{ { "from elsewhere with options", .options = 1 } },
	};
	struct kunit *test = t->n->test;
	struct ppe_test_way w = c->way[d];
	unsigned int i, len;
	u32 was;

	w.port = port;
	w.in.vid = vid;
	w.in.session = 0;
	for (i = 0; i < ARRAY_SIZE(kind); i++) {
		const struct ppe_test_odd *odd = &kind[i].odd;

		w.in.from[5] = c->way[d].in.from[5] ^ (kind[i].other ? 0x40 : 0);
		/* The switch does not look behind such a header of IPv6. */
		if (odd->options && w.v6) {
			ppe_test_flow_send(t, &w, odd, false, true, what);
			KUNIT_EXPECT_FALSE_MSG(test, t->fwd.match, "%s", what);
			continue;
		}
		if (!odd->options || kind[i].other || port != c->way[d].port) {
			ppe_test_flow_stray(t, &w, odd, c, d, 0, what);
			ppe_test_flow_send(t, &w, odd, false, true, what);
			KUNIT_EXPECT_FALSE_MSG(test, t->fwd.match, "%s", what);
			KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, c, d), 0, "%s", what);
			continue;
		}
		/* This one looks as if it were of the flow, and gets its tag. */
		was = ppe_test_no_flow(t);
		WRITE_ONCE(t->id, t->id + 1);
		atomic_set(&t->hosts, 0);
		ppe_test_flow_inject(t, &w, ppe_test_packet(t->frame, &w, odd, false, t->id));
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(atomic_read(&t->hosts)), "%s", what);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_no_flow(t), was, "%s", what);
		w.in.vid = c->way[d].in.vid;
		len = ppe_test_packet(t->frame, &w, odd, false, t->id);
		ppe_test_flow_whole(t, len, odd, what);
		w.in.vid = vid;
	}
}

/*
 * Who sends with the addresses and ports of a flow, but from elsewhere, is not of it: a client
 * that has moved to a VLAN of its port, or somebody who wants to be taken for it. The flow ends,
 * and the stack gets what follows as it came.
 */
static void ppe_test_flow_strangers(struct kunit *test)
{
	static const struct {
		const char *what;
		u8 port;
		u16 vid;
	} at[] = {
		{ "without a tag", 2, 0 },
		{ "in a VLAN", 2, 10 },
		{ "at another port", 3, 0 },
	};
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(3) | BIT(5), 4);
	struct ppe_test_net *n = t->n;
	struct net_device *br, *port = ppe_test_net_port(n, 2);
	struct ppe_test_side a, b;
	unsigned int i, k, here, there;
	char what[64];

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan", &vid10, 1, port),
			0);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 3, "vlan", &vid10, 1,
						ppe_test_net_port(n, 5)), 0);
	br = ppe_test_bridge(n, PPE_TEST_FOREIGN + 2, false, false);
	ppe_test_join(n, port, br);
	ppe_test_join(n, n->dev[PPE_TEST_FOREIGN + 1], br);
	ppe_test_settled(n);

	for (k = 0; k < 2 * ARRAY_SIZE(at); k++) {
		here = k % ARRAY_SIZE(at);
		a = ppe_test_port_side(t, at[here].port, 1, at[here].vid, 0);
		if (at[here].port == 2)
			ether_addr_copy(a.router, br->dev_addr);
		b = ppe_test_port_side(t, 5, 2, 0, k & 1 ? PPE_TEST_PPP_SESSION : 0);
		for (i = 0; i < 4; i++) {
			ppe_test_connect(&t->conn[i], &a, &b, i & 1,
					 i & 2 ? IPPROTO_TCP : IPPROTO_UDP,
					 i & 1 ? PPE_TEST_ROUTE : PPE_TEST_SNAT, i);
			ppe_test_flow_fill(&t->conn[i]);
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[i], 0), 0);
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, &t->conn[i], 1), 0);
		}
		t->num = 4;
		ppe_test_flow_check(t, at[here].what);
		for (there = 0; there < ARRAY_SIZE(at); there++) {
			snprintf(what, sizeof(what), "a flow %s, a stranger %s", at[here].what,
				 at[there].what);
			for (i = 0; there != here && i < t->num; i++)
				ppe_test_flow_stranger(t, &t->conn[i], 0, at[there].port,
						       at[there].vid, what);
		}
		snprintf(what, sizeof(what), "a flow to a client %s, a stranger in a VLAN",
			 at[here].what);
		for (i = 0; i < t->num; i++)
			ppe_test_flow_stranger(t, &t->conn[i], 1, 5, 10, what);
		ppe_test_flow_check(t, "after the strangers");
		ppe_test_flows_empty(t);
	}
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 3);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 2);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/* Where a client was in the bridge, and where it is then. The VLAN is an interface of port 2. */
static const struct {
	const char *what;
	u8 port[2];
	u16 vid[2];
} ppe_test_moves[] = {
	{ "to another port", { 2, 3 } },
	{ "into a VLAN", { 2, 2 }, { 0, 10 } },
	{ "out of a VLAN", { 2, 2 }, { 10, 0 } },
	{ "from a port into a VLAN of another", { 3, 2 }, { 0, 10 } },
	{ "out of a VLAN to another port", { 2, 3 }, { 10, 0 } },
};

static bool ppe_test_flow_behind(const struct net_device *br, const u8 *mac, u16 vid,
				 const struct net_device *dev)
{
	bool there;

	rtnl_lock();
	there = br_fdb_find_port(br, mac, vid) == dev;
	rtnl_unlock();

	return there;
}

/* The bridge gets to know where the client of a connection is, which has no flow yet. */
static void ppe_test_flow_seen(struct ppe_test_flows *t, const struct ppe_test_way *w,
			       const struct net_device *br, const struct net_device *dev,
			       const char *what)
{
	ppe_test_flow_send(t, w, &ppe_test_odds[0], false, true, what);
	KUNIT_EXPECT_TRUE_MSG(t->n->test,
			      ppe_test_wait(ppe_test_flow_behind(br, w->in.from,
								 br_vlan_enabled(br) ? w->in.vid : 0,
								 dev)), "%s", what);
	ppe_test_settled(t->n);
}

/*
 * The client of a flow sends from elsewhere now. Its first packet goes the way of the flow if
 * that is still right, which @wires says, but tells nobody where it came from. The bridge knows
 * it from the next one on, which comes to the host itself and may have a copy.
 */
static void ppe_test_flow_roam(struct ppe_test_flows *t, struct ppe_test_conn *c,
			       const struct ppe_test_way *w, const struct net_device *br,
			       const struct net_device *dev, unsigned int wires, const char *what)
{
	struct kunit *test = t->n->test;
	unsigned int i;

	ppe_test_flow_stray(t, w, &ppe_test_odds[0], c, 0, wires, what);
	for (i = 2; i < 4; i++) {
		ppe_test_flow_send(t, w, &ppe_test_odds[0], false, true, what);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(ppe_test_flow_behind(br, w->in.from, 0,
									       dev)),
				      "%s: packet %u", what, i);
		if (atomic_read(&t->moved))
			KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(t->moved_vid), w->in.vid, "%s", what);
		ppe_test_settled(t->n);
	}
	KUNIT_EXPECT_EQ_MSG(test, atomic_read(&t->moved), 0, "%s: still a copy", what);
}

/*
 * It sends frames to somebody in its own network, with the addresses and ports of a flow. They
 * have their own tag, and the bridge learns from the one copy that there is. The flow stays.
 */
static void ppe_test_flow_beside(struct ppe_test_flows *t, const struct ppe_test_way *w,
				 const struct net_device *br, u16 vid,
				 const struct net_device *dev, const char *what)
{
	struct kunit *test = t->n->test;
	u32 was = ppe_test_no_flow(t);
	unsigned int i;

	for (i = 0; i < 2; i++) {
		ppe_test_flow_send(t, w, &ppe_test_odds[0], false, false, what);
		KUNIT_EXPECT_TRUE_MSG(test, t->fwd.match, "%s", what);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(ppe_test_flow_behind(br, w->in.from, vid,
									       dev)),
				      "%s: frame %u", what, i);
		KUNIT_EXPECT_EQ_MSG(test, atomic_read(&t->moved), !i, "%s: frame %u", what, i);
		if (!i)
			KUNIT_EXPECT_EQ_MSG(test, READ_ONCE(t->moved_vid), w->in.vid, "%s", what);
		ppe_test_settled(t->n);
	}
	KUNIT_EXPECT_EQ_MSG(test, ppe_test_no_flow(t), was, "%s", what);
	ppe_test_flow_held(t, what);
}

/*
 * A client moves while nothing comes from it but the packets of a flow, or frames for somebody
 * in the same network with the addresses and ports of one.
 */
static void ppe_test_flow_moves(struct kunit *test)
{
	static const u8 other[ETH_ALEN] = { 0x02, 0, 0, 0, 0x41, 1 };
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	struct ppe_test_flows *t =
		ppe_test_flows_ports(test, BIT(2) | BIT(3) | BIT(4) | BIT(5), 1);
	struct ppe_test_net *n = t->n;
	struct net_device *br, *dev[2];
	struct ppe_test_side a, b;
	struct ppe_test_conn *c = &t->conn[0];
	struct ppe_test_way w;
	unsigned int k, i, r;
	char what[64];
	bool bridged;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan", &vid10, 1,
						ppe_test_net_port(n, 2)), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 3, "vlan", &vid7, 1,
						ppe_test_net_port(n, 5)), 0);
	br = ppe_test_bridge(n, PPE_TEST_FOREIGN + 2, false, false);
	for (i = 2; i < 5; i++)
		ppe_test_join(n, ppe_test_net_port(n, i), br);
	ppe_test_join(n, n->dev[PPE_TEST_FOREIGN + 1], br);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, ppe_test_net_port(n, 4), other, 0, NUD_NOARP), 0);
	/* The tag of the next hop is none of the client's. */
	b = ppe_test_port_side(t, 5, 2, 7, 0);
	t->learn = true;

	for (k = 0; k < 4 * ARRAY_SIZE(ppe_test_moves); k++) {
		r = k / 4;
		bridged = k & 2;
		snprintf(what, sizeof(what), "%s, IPv%u%s", ppe_test_moves[r].what, k & 1 ? 6 : 4,
			 bridged ? ", bridged" : "");
		for (i = 0; i < 2; i++)
			dev[i] = ppe_test_moves[r].vid[i] ? n->dev[PPE_TEST_FOREIGN + 1] :
				 ppe_test_net_port(n, ppe_test_moves[r].port[i]);
		a = ppe_test_port_side(t, ppe_test_moves[r].port[0], 1, ppe_test_moves[r].vid[0],
				       0);
		ether_addr_copy(a.router, br->dev_addr);
		ppe_test_connect(c, &a, &b, k & 1, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
		ppe_test_flow_seen(t, &c->way[0], br, dev[0], what);
		ppe_test_flow_new(t, &a, &b, k & 1, IPPROTO_UDP, PPE_TEST_ROUTE);
		ppe_test_flow_check(t, what);

		w = c->way[0];
		w.port = ppe_test_moves[r].port[1];
		w.in.vid = ppe_test_moves[r].vid[1];
		if (bridged) {
			ether_addr_copy(w.in.to, other);
			w.ports = BIT(4);
			w.bridged = true;
		}
		if (!bridged) {
			/* The switch tells the VLAN from the ports. */
			ppe_test_flow_roam(t, c, &w, br, dev[1],
					   !ppe_test_moves[r].vid[0] && !w.in.vid, what);
		} else if (!w.in.vid) {
			ppe_test_flow_beside(t, &w, br, 0, dev[1], what);
		} else {
			/* The bridge has to take the tag off, and would learn by that. */
			t->learn = false;
			ppe_test_flow_send(t, &w, &ppe_test_odds[0], false, true, what);
			ppe_test_flow_held(t, what);
			t->learn = true;
		}

		ppe_test_flows_empty(t);
		a = ppe_test_port_side(t, w.port, 1, w.in.vid, 0);
		ether_addr_copy(a.router, br->dev_addr);
		ppe_test_flow_new(t, &a, &b, k & 1, IPPROTO_UDP, PPE_TEST_ROUTE);
		ppe_test_flow_check(t, what);
		ppe_test_flows_empty(t);
	}

	/* A bridge that filters has the VLAN at two of its ports. */
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_filter(n, br, true);
	KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, br, 10, 0), 0);
	for (i = 2; i < 5; i++)
		KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, ppe_test_net_port(n, i), 10, 0), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, ppe_test_net_port(n, 4), other, 10, NUD_NOARP), 0);
	for (k = 0; k < 4; k++) {
		snprintf(what, sizeof(what), "in VLAN 10 to port %u, IPv%u", k & 1 ? 2 : 3,
			 k & 2 ? 6 : 4);
		for (i = 0; i < 2; i++)
			dev[i] = ppe_test_net_port(n, 2 + (i ^ (k & 1)));
		a = ppe_test_port_side(t, 2 + (k & 1), 1, 10, 0);
		ether_addr_copy(a.router, br->dev_addr);
		ppe_test_connect(c, &a, &b, k & 2, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
		ppe_test_flow_seen(t, &c->way[0], br, dev[0], what);
		ppe_test_flow_new(t, &a, &b, k & 2, IPPROTO_UDP, PPE_TEST_ROUTE);
		ppe_test_flow_check(t, what);
		w = c->way[0];
		w.port = 3 - (k & 1);
		ether_addr_copy(w.in.to, other);
		w.ports = BIT(4);
		w.bridged = true;
		ppe_test_flow_beside(t, &w, br, 10, dev[1], what);
		ppe_test_flows_empty(t);
	}
	t->learn = false;
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 2);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 3);
	ppe_test_flows_stop(t);
}

/* A frame of somebody else that hits two entries while the driver writes into the first one */
struct ppe_test_hits {
	struct ppe *ppe;
	unsigned int idx[2];
	bool done;
};

static void ppe_test_hits_wrote(void *arg, u32 reg)
{
	struct ppe_test_hits *h = arg;
	unsigned int i;

	if (h->done)
		return;
	h->done = true;
	for (i = 0; i < ARRAY_SIZE(h->idx); i++)
		ppe_flow_stray(h->ppe, h->idx[i]);
}

/* Frames of others hit flows before the driver gets to end them, or entries that are free. */
static void ppe_test_flow_strays(struct kunit *test)
{
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 4);
	struct ppe_test_net *n = t->n;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_model_rx info = {
		.port = 2, .cpu_code = 4, .hash_type = EDMA_RXPH_HASH_FLOW,
	};
	struct ppe_test_hits hits = { .ppe = ppe };
	unsigned int i, k, v6, count, idx[2], first;
	struct ppe_test_side a, b;
	struct ppe_test_conn *x;
	struct ppe_test_way w;
	u32 was;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan", &vid10, 1,
						ppe_test_net_port(n, 2)), 0);
	ppe_test_settled(n);
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	b = ppe_test_port_side(t, 5, 2, 0, 0);
	count = ppe->tbl[PPE_TBL_FLOW_FLAT].count;
	for (v6 = 0; v6 < 2; v6++) {
		for (i = 0; i < 2; i++)
			ppe_test_flow_new(t, &a, &b, v6, IPPROTO_UDP, PPE_TEST_ROUTE);
		ppe_test_flow_check(t, "before the strays");

		/* Each of two flows is hit twice. */
		was = ppe_test_no_flow(t);
		scoped_guard(mutex, &ppe->conf)
			for (i = 0; i < 4; i++) {
				w = t->conn[i / 2].way[0];
				w.in.vid = 10;
				k = ppe_test_packet(t->frame, &w, &ppe_test_odds[0], false, 0);
				ppe_test_flow_inject(t, &w, k);
				idx[i / 2] = t->fwd.flow;
				KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_no_flow(t) ==
								      was + i + 1));
			}
		for (i = 0; i < 2; i++)
			KUNIT_EXPECT_TRUE(test, ppe_test_flow_ended(t, &t->conn[i], 0));
		ppe_test_flow_check(t, "two flows, hit twice");

		/* Entries that are free, and one that there is not */
		first = ppe_test_flow_shown(t, "flows");
		ppe_flow_stray(ppe, idx[0]);
		ppe_flow_stray(ppe, idx[1]);
		ppe_flow_stray(ppe, count);
		ppe_flow_stray(ppe, U32_MAX);
		/*
		 * A flow that gets one of them at that time is not meant. The driver ends those that
		 * are as soon as it has written the new one.
		 */
		hits.idx[0] = idx[0];
		hits.idx[1] = idx[1];
		hits.done = false;
		n->hw->m->wrote_arg = &hits;
		/* Who finds the hook finds its argument as well. */
		smp_store_release(&n->hw->m->wrote, ppe_test_hits_wrote);
		x = &t->conn[0];
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, 0), 0);
		WRITE_ONCE(n->hw->m->wrote, NULL);
		KUNIT_EXPECT_TRUE(test, hits.done);
		msleep(50);
		ppe_test_flow_send(t, &x->way[0], &ppe_test_odds[0], false, false, "again");
		KUNIT_EXPECT_TRUE(test, t->fwd.flow == idx[0] || t->fwd.flow == idx[1]);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_shown(t, "flows"), first + 1);
		ppe_flow_stray(ppe, t->fwd.flow);
		KUNIT_EXPECT_TRUE(test, ppe_test_flow_ended(t, x, 0));
		KUNIT_EXPECT_EQ(test, ppe_test_flow_shown(t, "flows"), first);
		ppe_test_flow_check(t, "free entries");

		/* Exceptions of a flow that is gone by then, and of an entry that cannot be */
		ppe_test_flows_empty(t);
		was = ppe_test_no_flow(t);
		for (i = 0; i < 2; i++) {
			info.hash = i ? 0x1fffff : count - 1;
			k = ppe_test_packet(t->frame, &x->way[0], &ppe_test_odds[0], false, 0);
			KUNIT_EXPECT_TRUE(test,
					  ppe_test_wait(ppe_model_edma_rx(n->hw->m,
									  PPE_HOST_RXDESC(0),
									  t->frame, k, &info)));
			KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_no_flow(t) == was + i + 1));
		}
	}
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/**
 * struct ppe_test_twice - the entries of a flow with two rounds while it is removed
 * @m: the model
 * @half: when one of them was gone, as seen last
 * @whole: when both were
 * @alone: domain that the one left is for, or -1
 */
struct ppe_test_twice {
	struct ppe_model *m;
	ktime_t half;
	ktime_t whole;
	int alone;
};

static void ppe_test_twice_wrote(void *arg, u32 reg)
{
	struct ppe_test_twice *w = arg;
	unsigned int i, num = 0;
	struct ppe_flow4 e;

	for (i = 0; i < w->m->ppe->tbl[PPE_TBL_FLOW_FLAT].count; i++)
		if (w->m->flow[i][0] & BIT(0)) {
			ppe_unpack_flow4(w->m->flow[i], &e);
			num++;
		}
	if (num == 1 && w->alone < 0) {
		w->alone = e.src_if;
		w->half = ktime_get();
	} else if (!num && !w->whole) {
		w->whole = ktime_get();
	}
}

/* The lane that is no interface */
static struct ppe_lane *ppe_test_again(struct ppe_test_net *n)
{
	struct ppe_lane *l, *found = NULL;

	for_each_ppe_lane(n->hw->ppe, l) {
		if (!l->again)
			continue;
		KUNIT_EXPECT_NULL(n->test, found);
		found = l;
	}
	KUNIT_ASSERT_NOT_NULL(n->test, found);

	return found;
}

/* Headers that are broken, or that nobody sends in good faith */

static void ppe_test_twist_version(u8 *ip)
{
	ip[0] ^= 0x20;
}

static void ppe_test_twist_ihl(u8 *ip)
{
	ip[0] = 0x44;
}

static void ppe_test_twist_no_len(u8 *ip)
{
	((struct iphdr *)ip)->tot_len = htons(19);
}

/* Four bytes more than there are */
static void ppe_test_twist_len(u8 *ip)
{
	struct iphdr *iph = (void *)ip;
	struct ipv6hdr *ip6h = (void *)ip;
	__be16 *len = iph->version == 4 ? &iph->tot_len : &ip6h->payload_len;

	*len = htons(ntohs(*len) + 4);
}

/* RFC 791: no packet has more than 65535 bytes. The last fragment ends one behind that. */
static void ppe_test_twist_end(u8 *ip)
{
	struct iphdr *iph = (void *)ip;
	struct ipv6hdr *ip6h = (void *)ip;

	if (iph->version == 4)
		iph->frag_off = htons(DIV_ROUND_UP(U16_MAX + 1 - ntohs(iph->tot_len), 8));
	else
		put_unaligned_be16(round_up(U16_MAX + 1 - (ntohs(ip6h->payload_len) - 8), 8),
				   ip + sizeof(*ip6h) + 2);
}

static void ppe_test_twist_land(u8 *ip)
{
	struct iphdr *iph = (void *)ip;
	struct ipv6hdr *ip6h = (void *)ip;

	if (iph->version == 4)
		iph->daddr = iph->saddr;
	else
		ip6h->daddr = ip6h->saddr;
}

/*
 * The switch drops them where it routes, with the reason that nss_ppe_strings.c of
 * nss-drv has a name for, and leaves them alone where it does not.
 */
static void ppe_test_flow_broken(struct kunit *test)
{
	static const struct {
		struct ppe_test_odd odd;
		u8 reason[2];		/* DROP_CODE_EXP_IPV4_* and IPV6_*, 0 for none */
		bool forged;
	} row[] = {
		{ { "of no version", .twist = ppe_test_twist_version }, { 5, 22 } },
		{ { "with a short header", .twist = ppe_test_twist_ihl }, { 6 } },
		{ { "with less than a header", .twist = ppe_test_twist_no_len }, { 9 } },
		{ { "with an end missing", .twist = ppe_test_twist_len }, { 10, 25 } },
		{ { "with a bad checksum", .bad_sum = true }, { 15 } },
		{ { "too long in the end", .frag = 100, .twist = ppe_test_twist_end },
		  { 12, 32 }, true },
		{ { "to its sender", .twist = ppe_test_twist_land }, { 18, 30 }, true },
	};
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 4);
	struct ppe_test_side a = ppe_test_port_side(t, 2, 1, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(t, 5, 2, 7, 0);
	struct ppe_test_side w = ppe_test_port_side(t, 5, 3, 0, 77);
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	/* include/net/devlink.h has the name of the first one. */
	static const char * const names[] = {
		"drop_ip_header_corrupted", "drop_forged_ip_hdr",
	};
	u64 was[PPE_PORT_TRAPS], is[PPE_PORT_TRAPS];
	struct ppe_test_net *n = t->n;
	struct ppe_model *m = n->hw->m;
	unsigned int i, k, d, j, sent = 0;
	char (*name)[ETH_GSTRING_LEN];
	u8 *next;
	struct ppe_test_odd odd;
	struct ppe_port *port;
	u32 *cnt, before;

	name = kunit_kcalloc(test, PPE_PORT_TRAPS, sizeof(*name), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, name);
	next = name[0];
	ppe_trap_names(&next);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan", &vid7, 1,
						ppe_test_net_port(n, 5)), 0);
	ppe_test_settled(n);
	ppe_test_flow_new(t, &a, &b, false, IPPROTO_TCP, PPE_TEST_SNAT);
	ppe_test_flow_new(t, &a, &b, true, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_flow_new(t, &a, &w, false, IPPROTO_UDP, PPE_TEST_DNAT);
	/* One that the switch has nothing for, but whose router it knows */
	ppe_test_connect(&t->conn[3], &a, &b, false, IPPROTO_UDP, PPE_TEST_ROUTE, 99);
	t->num = 4;
	ppe_test_flow_check(t, "before");

	for (i = 0; i < t->num * 2; i++)
		for (k = 0; k < ARRAY_SIZE(row); k++) {
			const struct ppe_test_way *way;

			d = i % 2;
			way = &t->conn[i / 2].way[d];
			if (!row[k].reason[way->v6])
				continue;
			port = netdev_priv(ppe_test_net_port(n, way->port));
			cnt = ppe_model_entry(m, PPE_TBL_CODE_CNT,
					      256 + row[k].reason[way->v6] * 8 + way->port);
			odd = row[k].odd;
			odd.drop = true;
			before = *cnt;
			ppe_trap_counts(port, was);
			ppe_test_flow_send(t, way, &odd, false, false, "routed");
			ppe_trap_counts(port, is);
			KUNIT_EXPECT_EQ_MSG(test, *cnt, before + 1, "%s", odd.what);
			for (j = 0; j < PPE_PORT_TRAPS; j++)
				KUNIT_EXPECT_EQ_MSG(test, is[j] - was[j],
						    !strcmp(name[j], names[row[k].forged]),
						    "%s, %s", odd.what, name[j]);
			sent++;

			/* It is for somebody else, and only the host's to judge. */
			odd.drop = false;
			odd.stranger = true;
			ppe_test_flow_send(t, way, &odd, false, true, "not routed");
			KUNIT_EXPECT_EQ_MSG(test, *cnt, before + 1, "%s", odd.what);
		}
	KUNIT_EXPECT_GE(test, sent, 8 * 4);
	/* None of them counts for a flow. */
	ppe_test_flow_check(t, "after");
	ppe_test_flows_empty(t);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/* Two hosts of the LAN that know each other by the router's public address */
static void ppe_test_flow_twice(struct kunit *test)
{
	static const struct {
		const char *what;
		u8 port;
		u16 vid[2];
	} at[] = {
		{ "two ports", 3 },
		{ "one port", 2 },
		{ "out of a VLAN", 3, { 10, 0 } },
		{ "into a VLAN", 3, { 0, 10 } },
		{ "two VLANs of a port", 2, { 10, 11 } },
	};
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	const struct ppe_test_attr vid11 = PPE_TEST_U16(IFLA_VLAN_ID, 11);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(3) | BIT(5), 4);
	struct ppe_test_net *n = t->n;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_test_twice w = { .m = n->hw->m };
	struct ppe_lane *again = ppe_test_again(n);
	struct ppe_test_side a, b, big;
	struct ppe_test_way rounds[2];
	unsigned int i, k, d;
	struct ppe_test_fail fail;
	struct ppe_test_conn *c;
	struct net_device *br;
	unsigned int hits;
	int ret;
	u32 was;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan", &vid10, 1,
						ppe_test_net_port(n, 2)), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 2, "vlan", &vid11, 1,
						ppe_test_net_port(n, 2)), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 3, "vlan", &vid10, 1,
						ppe_test_net_port(n, 3)), 0);
	ppe_test_settled(n);

	for (i = 0; i < ARRAY_SIZE(at); i++) {
		a = ppe_test_port_side(t, 2, 1, at[i].vid[0], 0);
		b = ppe_test_port_side(t, at[i].port, 3, at[i].vid[1], 0);
		ppe_test_flow_new(t, &a, &b, false, IPPROTO_TCP, PPE_TEST_TWICE);
		ppe_test_flow_new(t, &a, &b, false, IPPROTO_UDP, PPE_TEST_TWICE);
		ppe_test_flow_check(t, at[i].what);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_shown(t, "flows"), 8);
		for (k = 1; k < 4; k++)
			for (d = 0; d < 4; d++)
				ppe_test_flow_send(t, &t->conn[d / 2].way[d % 2],
						   &ppe_test_odds[k], false, false, at[i].what);

		/* Frames of somebody else that are like those of either round end both. */
		for (d = 0; d < 8; d++) {
			c = &t->conn[d / 4];
			ppe_test_rounds(&c->way[d / 2 % 2], rounds);
			rounds[1].in = rounds[0].in;
			rounds[d % 2].port = 5;
			rounds[d % 2].in.vid = 0;
			ppe_test_flow_stray(t, &rounds[d % 2], &ppe_test_odds[0], c, d / 2 % 2, 0,
					    at[i].what);
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, d / 2 % 2), 0);
		}

		/* The first round goes first, and what is between them gets through. */
		for (d = 0; d < 4; d++) {
			if (d == 3) {
				w.alone = -1;
				w.whole = 0;
				w.m->wrote_arg = &w;
				WRITE_ONCE(w.m->wrote, ppe_test_twice_wrote);
			}
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, &t->conn[d / 2], d % 2), 0);
			ppe_test_flow_check(t, at[i].what);
		}
		WRITE_ONCE(w.m->wrote, NULL);
		KUNIT_EXPECT_EQ(test, w.alone, again->own);
		/* As long as a ring may wait, twice */
		KUNIT_EXPECT_GE(test, ktime_us_delta(w.whole, w.half), 1000);
		ppe_test_flows_empty(t);
	}

	/* The end of a session, and packets that are too long for one buffer */
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	b = ppe_test_port_side(t, 3, 3, 0, 0);
	c = &t->conn[0];
	t->num = 1;
	for (i = 0; i < 3; i++) {
		big = b;
		if (i < 2)
			big = ppe_test_port_side(t, 5, 2, 0, 77);
		else
			big.mtu = ETH_DATA_LEN + 1;
		was = ppe_test_flow_shown(t, "source_and_destination_nat");
		if (i == 1)
			ppe_test_connect(c, &big, &a, false, IPPROTO_UDP, PPE_TEST_TWICE, 1);
		else
			ppe_test_connect(c, &a, &big, false, IPPROTO_UDP, PPE_TEST_TWICE, 1);
		ppe_test_flow_fill(c);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), -EOPNOTSUPP);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_shown(t, "source_and_destination_nat"),
				was + 1);
		ppe_test_flow_held(t, "refused");
	}

	/* Nothing of it stays if there is room for half of it. */
	ppe_test_connect(c, &a, &b, false, IPPROTO_UDP, PPE_TEST_TWICE, 1);
	ppe_test_flow_fill(c);
	for (i = 0; i < 3; i++) {
		was = ppe_test_flow_shown(t, "no_room");
		ppe_test_take(t, PPE_RES_NEXTHOP, ppe->res[PPE_RES_NEXTHOP].count - i);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), i < 2 ? -ENOSPC : 0);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_shown(t, "no_room"), was + (i < 2));
		ppe_test_flow_check(t, "room for some");
		if (i == 2)
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, c, 0), 0);
		ppe_test_take(t, PPE_RES_NEXTHOP, 0);
	}
	for (k = 0;; k++) {
		ppe_test_fail_start(test, &fail, PPE_TEST_SLAB, false, k, 1);
		ret = ppe_test_flow_add(t, c, 0);
		hits = ppe_test_fail_stop(&fail);
		if (!hits)
			break;
		KUNIT_EXPECT_EQ_MSG(test, ret, -ENOMEM, "allocation %u", k);
		ppe_test_flow_check(t, "no memory");
	}
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_GE(test, k, 2);
	/* The flowtable asks again for what is there. */
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 1), 0);
	ppe_test_flow_check(t, "all of it");

	/* What takes one round takes the other one: a domain that is the bridge's now. */
	br = ppe_test_bridge(n, PPE_TEST_FOREIGN + 4, false, false);
	ppe_test_join(n, ppe_test_net_port(n, 2), br);
	ppe_test_settled(n);
	c->in[0] = false;
	c->in[1] = false;
	ppe_test_flow_held(t, "the port is in a bridge");
	t->num = 0;
	ppe_test_join(n, ppe_test_net_port(n, 3), br);
	ppe_test_settled(n);

	/* A bridge can need the domain of the second round. */
	a.l3 = br;
	b.l3 = br;
	ether_addr_copy(a.router, br->dev_addr);
	ether_addr_copy(b.router, br->dev_addr);
	c = ppe_test_flow_new(t, &a, &b, false, IPPROTO_TCP, PPE_TEST_TWICE);
	ppe_test_flow_check(t, "in a bridge");
	rtnl_lock();
	ppe_l2_make_room(ppe, ppe->res[PPE_RES_VSI].count - 1);
	rtnl_unlock();
	KUNIT_EXPECT_EQ(test, again->own, PPE_VSI_ALONE);
	c->in[0] = false;
	c->in[1] = false;
	ppe_test_flow_check(t, "without a domain");
	was = ppe_test_flow_shown(t, "source_and_destination_nat");
	KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, 0), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ppe_test_flow_shown(t, "source_and_destination_nat"), was + 1);
	ppe_test_flow_new(t, &a, &b, false, IPPROTO_TCP, PPE_TEST_DNAT);
	ppe_test_flow_check(t, "one kind of NAT without a domain");
	ppe_test_flows_empty(t);
	scoped_guard(spinlock_bh, &ppe->l2->lock)
		ppe->l2->spare = n->spare;
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 4);
	ppe_test_settled(n);
	KUNIT_EXPECT_NE(test, again->own, PPE_VSI_ALONE);
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	b = ppe_test_port_side(t, 3, 3, 0, 0);
	ppe_test_flow_new(t, &a, &b, false, IPPROTO_UDP, PPE_TEST_TWICE);
	ppe_test_flow_check(t, "with a domain again");
	ppe_test_flows_empty(t);

	for (i = 3; i; i--)
		ppe_test_link_del(n, PPE_TEST_FOREIGN + i);
	ppe_test_flows_stop(t);
}

/* The table that finds a flow by its cookie begins with 64 places and has to grow. */
static void ppe_test_flow_table(struct kunit *test)
{
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 64);
	struct ppe_test_side a = ppe_test_port_side(t, 2, 1, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(t, 5, 2, 0, 0);
	struct ppe_test_conn *c = NULL;
	struct ppe_test_fail fail;
	unsigned int d, i, hits;
	int ret = 0;

	ppe_test_fail_under(test, &fail, PPE_TEST_SLAB, "bucket_table_alloc");
	for (i = 0; i < 64 && !ret; i++) {
		c = &t->conn[t->num++];
		ppe_test_connect(c, &a, &b, i & 1, IPPROTO_UDP, PPE_TEST_ROUTE, t->num);
		ppe_test_flow_fill(c);
		for (d = 0; d < 2 && !ret; d++)
			ret = ppe_test_flow_add(t, c, d);
	}
	hits = ppe_test_fail_stop(&fail);
	KUNIT_EXPECT_GT(test, hits, 0);
	KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
	KUNIT_EXPECT_GE(test, t->num, 32);
	ppe_test_flow_check(t, "a table that cannot grow");
	for (d = 0; d < 2; d++)
		if (!c->in[d])
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, d), 0);
	ppe_test_flow_check(t, "a table that has grown");
	ppe_test_flows_stop(t);
}

/* A flowtable of the kernel's, with the devices that people have */

/* The part of ppp_generic.c and pppoe.c that a flowtable sees */
struct ppe_test_ppp {
	struct net_device *lower;
	u8 server[ETH_ALEN];
	u16 session;
};

static int ppe_test_ppp_path(struct net_device_path_ctx *ctx,
			     struct net_device_path *path)
{
	const struct ppe_test_ppp *ppp = netdev_priv(ctx->dev);

	if (!ppp->session)
		return -1;
	path->type = DEV_PATH_PPPOE;
	path->encap.proto = htons(ETH_P_PPP_SES);
	path->encap.id = ppp->session;
	ether_addr_copy(path->encap.h_dest, ppp->server);
	ether_addr_copy(ctx->daddr, ppp->server);
	path->dev = ctx->dev;
	ctx->dev = ppp->lower;

	return 0;
}

/* Linux 6.18 leaves the PPPoE header to this device, newer flowtables write it. */
static netdev_tx_t ppe_test_ppp_xmit(struct sk_buff *skb, struct net_device *dev)
{
	const struct ppe_test_ppp *ppp = netdev_priv(dev);
	struct {
		struct pppoe_hdr hdr;
		__be16 proto;
	} __packed *head;

	if (skb_cow_head(skb, sizeof(*head) + LL_RESERVED_SPACE(ppp->lower))) {
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	head = skb_push(skb, sizeof(*head));
	head->hdr.ver = 1;
	head->hdr.type = 1;
	head->hdr.code = 0;
	head->hdr.sid = htons(ppp->session);
	head->hdr.length = htons(skb->len - sizeof(head->hdr));
	head->proto = htons(skb->protocol == htons(ETH_P_IPV6) ? PPP_IPV6 : PPP_IP);
	skb_reset_network_header(skb);
	skb->protocol = htons(ETH_P_PPP_SES);
	skb->dev = ppp->lower;
	dev_hard_header(skb, ppp->lower, ETH_P_PPP_SES, ppp->server, NULL,
			skb->len);
	dev_queue_xmit(skb);

	return NETDEV_TX_OK;
}

static const struct net_device_ops ppe_test_ppp_ops = {
	.ndo_start_xmit = ppe_test_ppp_xmit,
	.ndo_fill_forward_path = ppe_test_ppp_path,
};

static void ppe_test_ppp_setup(struct net_device *dev)
{
	dev->netdev_ops = &ppe_test_ppp_ops;
	dev->type = ARPHRD_PPP;
	dev->flags = IFF_POINTOPOINT | IFF_NOARP | IFF_MULTICAST;
	dev->mtu = ETH_DATA_LEN - PPPOE_SES_HLEN;
	dev->needs_free_netdev = true;
}

/**
 * ppe_test_ppp_add() - open a PPPoE session
 * @n: the network
 * @lower: interface that it is on
 * @server: address of the other side
 *
 * Return: its interface, which is up. The caller unregisters it.
 */
struct net_device *ppe_test_ppp_add(struct ppe_test_net *n, struct net_device *lower,
				    const u8 *server)
{
	struct ppe_test_ppp *priv;
	struct net_device *ppp;

	ppp = alloc_netdev(sizeof(*priv), "ppe-ppp%d", NET_NAME_UNKNOWN, ppe_test_ppp_setup);
	KUNIT_ASSERT_NOT_NULL(n->test, ppp);
	priv = netdev_priv(ppp);
	priv->lower = lower;
	ether_addr_copy(priv->server, server);
	priv->session = PPE_TEST_PPP_SESSION;
	KUNIT_ASSERT_EQ(n->test, register_netdev(ppp), 0);
	KUNIT_ASSERT_EQ(n->test, ppe_test_updown(n, ppp, true), 0);

	return ppp;
}

/**
 * ppe_test_ppp_session() - let a session end
 * @ppp: its interface
 * @session: number of the one that follows, or 0 for none
 */
void ppe_test_ppp_session(struct net_device *ppp, u16 session)
{
	struct ppe_test_ppp *priv = netdev_priv(ppp);

	WRITE_ONCE(priv->session, session);
}

enum ppe_test_place {
	PPE_TEST_AT_PORT,
	PPE_TEST_AT_VLAN,
	PPE_TEST_AT_PPPOE,
	PPE_TEST_AT_PPPOE_VLAN,
	PPE_TEST_AT_WANS,		/* those so far, for the Internet's side */
	PPE_TEST_AT_BRIDGE = PPE_TEST_AT_WANS,
	PPE_TEST_AT_BRIDGE_VLANS,	/* a bridge that filters, VLAN 1 */
	PPE_TEST_AT_BRIDGE_TAG,		/* an interface for VLAN 10 on it */
	PPE_TEST_AT_BRIDGE_PVID,	/* the same, untagged on the wire */
	PPE_TEST_AT_BRIDGE_UPPER,	/* the same on one that does not filter */
	PPE_TEST_AT_BOND,
	PPE_TEST_AT_BRIDGE_BOND,
	PPE_TEST_AT_PLACES
};

static const char * const ppe_test_place_names[] = {
	"a port", "a VLAN interface", "PPPoE", "PPPoE in a VLAN", "a bridge",
	"a bridge that filters", "a tagged VLAN of a bridge",
	"an untagged VLAN of a bridge", "a VLAN interface on a bridge", "a bond",
	"a bond in a bridge",
};

/* The client's side has ports 2 to 4 and VLAN 10, the other port 5 and VLAN 7. */
static struct ppe_test_side ppe_test_place(struct ppe_test_flows *t,
					   enum ppe_test_place place, bool wan,
					   struct net_device **ppp)
{
	struct ppe_test_net *n = t->n;
	const struct ppe_test_attr vid = PPE_TEST_U16(IFLA_VLAN_ID, wan ? 7 : 10);
	struct ppe_test_side s = ppe_test_port_side(t, wan ? 5 : 2, wan ? 2 : 1, 0, 0);
	unsigned int slot = PPE_TEST_FOREIGN + (wan ? 4 : 1), i, v6;
	struct net_device *br, *bond;
	struct kunit *test = n->test;
	union nf_inet_addr ip;

	switch (place) {
	case PPE_TEST_AT_VLAN:
	case PPE_TEST_AT_PPPOE_VLAN:
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, slot, "vlan", &vid, 1,
							s.dev), 0);
		s.l3 = n->dev[slot];
		s.vid = vid.val;
		break;
	case PPE_TEST_AT_BRIDGE ... PPE_TEST_AT_BRIDGE_UPPER:
		br = ppe_test_bridge(n, slot, place != PPE_TEST_AT_BRIDGE &&
				     place != PPE_TEST_AT_BRIDGE_UPPER, false);
		ppe_test_join(n, s.dev, br);
		ppe_test_join(n, ppe_test_net_port(n, 3), br);
		s.l3 = br;
		if (place < PPE_TEST_AT_BRIDGE_TAG) {
			KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, s.dev, s.peer,
							   place != PPE_TEST_AT_BRIDGE,
							   NUD_NOARP), 0);
			break;
		}
		if (place != PPE_TEST_AT_BRIDGE_UPPER) {
			i = place == PPE_TEST_AT_BRIDGE_PVID ?
			    BRIDGE_VLAN_INFO_PVID | BRIDGE_VLAN_INFO_UNTAGGED : 0;
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, s.dev, 10, i), 0);
			KUNIT_ASSERT_EQ(test, ppe_test_vlan(n, br, 10, 0), 0);
		}
		KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, s.dev, s.peer,
						   place == PPE_TEST_AT_BRIDGE_UPPER ?
						   0 : 10, NUD_NOARP), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, slot + 1, "vlan", &vid, 1,
							br), 0);
		s.l3 = n->dev[slot + 1];
		if (place != PPE_TEST_AT_BRIDGE_PVID)
			s.vid = 10;
		break;
	case PPE_TEST_AT_BOND:
	case PPE_TEST_AT_BRIDGE_BOND:
		bond = ppe_test_bond(n, slot, BOND_MODE_XOR, BOND_XMIT_POLICY_LAYER23);
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 3),
						       bond), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_enslave(n, ppe_test_net_port(n, 4),
						       bond), 0);
		s.dev = bond;
		s.l3 = bond;
		s.port = 3;
		s.ports = BIT(3) | BIT(4);
		if (place == PPE_TEST_AT_BOND)
			break;
		br = ppe_test_bridge(n, slot + 1, false, false);
		ppe_test_join(n, ppe_test_net_port(n, 2), br);
		ppe_test_join(n, bond, br);
		KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, bond, s.peer, 0, NUD_NOARP), 0);
		s.l3 = br;
		break;
	default:
		break;
	}
	ether_addr_copy(s.router, s.l3->dev_addr);

	if (place == PPE_TEST_AT_PPPOE || place == PPE_TEST_AT_PPPOE_VLAN) {
		*ppp = ppe_test_ppp_add(n, s.l3, s.peer);
		s.l3 = *ppp;
		s.session = PPE_TEST_PPP_SESSION;
		s.mtu = (*ppp)->mtu;
	}

	for (v6 = 0; v6 < 2; v6++) {
		ppe_test_ip(&ip, v6, s.net, 1);
		KUNIT_ASSERT_EQ_MSG(test, ppe_test_addr(n, s.l3, v6, &ip, true), 0,
				    "%s", n->why);
		for (i = 0; i < 16 && !s.session; i++) {
			ppe_test_ip(&ip, v6, s.net, 10 + i);
			KUNIT_ASSERT_EQ(test, ppe_test_neigh(n, s.l3, v6, &ip, s.peer),
					0);
		}
	}

	return s;
}

static void ppe_test_ct_ends(struct nf_conntrack_tuple *tuple,
			     const struct ppe_test_way *w,
			     const struct ppe_test_ends *e, bool back)
{
	*tuple = (struct nf_conntrack_tuple) {
		.src.u3 = back ? e->dst : e->src,
		.src.u.all = htons(back ? e->dport : e->sport),
		.src.l3num = w->v6 ? AF_INET6 : AF_INET,
		.dst.u3 = back ? e->src : e->dst,
		.dst.u.all = htons(back ? e->sport : e->dport),
		.dst.protonum = w->proto,
		.dst.dir = back ? IP_CT_DIR_REPLY : IP_CT_DIR_ORIGINAL,
	};
}

/* As nft_flow_offload_eval(), for the first packet of the way there */
static int ppe_test_offload(struct ppe_test_flows *t, struct ppe_test_conn *c,
			    const struct ppe_test_side *a,
			    const struct ppe_test_side *b)
{
	const struct ppe_test_way *w = &c->way[0];
	struct nf_hook_state state = {
		.pf = w->v6 ? NFPROTO_IPV6 : NFPROTO_IPV4,
		.in = a->l3,
		.out = b->l3,
		.net = &init_net,
	};
	struct nft_pktinfo pkt = {
		.state = &state,
		.ethertype = htons(w->v6 ? ETH_P_IPV6 : ETH_P_IP),
	};
	struct nf_conntrack_tuple orig, reply;
	struct nf_flow_route route = {};
	struct dst_entry *dst = NULL;
	struct flowi fl = {};
	struct nf_conn *ct;
	unsigned int len;
	int ret;

	ppe_test_ct_ends(&orig, w, &w->was, false);
	ppe_test_ct_ends(&reply, w, &w->is, true);
	ct = nf_conntrack_alloc(&init_net, &nf_ct_zone_dflt, &orig, &reply,
				GFP_KERNEL);
	if (IS_ERR(ct))
		return PTR_ERR(ct);
	refcount_set(&ct->ct_general.use, 1);
	ct->status |= IPS_CONFIRMED | IPS_SEEN_REPLY | IPS_ASSURED;
	if (c->snat)
		ct->status |= IPS_SRC_NAT;
	if (c->dnat)
		ct->status |= IPS_DST_NAT;
	if (w->proto == IPPROTO_TCP)
		ct->proto.tcp.state = TCP_CONNTRACK_ESTABLISHED;

	len = ppe_test_packet(t->frame, w, &ppe_test_odds[0], true, 0);
	pkt.skb = alloc_skb(len, GFP_KERNEL);
	if (!pkt.skb) {
		ret = -ENOMEM;
		goto put_ct;
	}
	skb_put_data(pkt.skb, t->frame, len);
	skb_set_network_header(pkt.skb, ppe_test_put_head(t->frame, &w->out, w, 0));

	if (w->v6)
		fl.u.ip6.daddr = w->is.dst.in6;
	else
		fl.u.ip4.daddr = w->is.dst.ip;
	rcu_read_lock();
	nf_route(&init_net, &dst, &fl, false, state.pf);
	rcu_read_unlock();
	if (!dst) {
		ret = -EHOSTUNREACH;
		goto put_skb;
	}
	skb_dst_set(pkt.skb, dst);

	rcu_read_lock();
	ret = nft_flow_route(&pkt, ct, &route, IP_CT_DIR_ORIGINAL, &t->ft);
	rcu_read_unlock();
	if (ret)
		goto put_skb;
	c->flow = flow_offload_alloc(ct);
	if (!c->flow) {
		dst_release(route.tuple[0].dst);
		dst_release(route.tuple[1].dst);
		ret = -ENOMEM;
		goto put_skb;
	}
	flow_offload_route_init(c->flow, &route);
	__set_bit(NF_FLOW_HW_BIDIRECTIONAL, &c->flow->flags);
	ret = flow_offload_add(&t->ft.data, c->flow);
	if (ret)
		flow_offload_free(c->flow);
put_skb:
	kfree_skb(pkt.skb);
put_ct:
	/* The flow has its own reference. */
	nf_ct_put(ct);

	return ret;
}

/*
 * The first FIN or RST of a connection comes to the host. The flowtable takes the
 * connection out of the switch for it and goes on by itself, so that conntrack sees
 * the rest.
 */
static void ppe_test_flow_ends(struct ppe_test_flows *t, const char *what)
{
	static const struct ppe_test_odd ends[] = {
		{ "with FIN", .flags = 0x11, .proto = IPPROTO_TCP },
		{ "with RST", .flags = 0x04, .proto = IPPROTO_TCP },
	};
	struct kunit *test = t->n->test;
	unsigned int i, d, left = 0;

	for (i = 0; i < t->num; i++) {
		struct ppe_test_conn *c = &t->conn[i];
		const struct ppe_test_odd *end = &ends[i & 1];

		if (c->way[0].proto != IPPROTO_TCP) {
			left += c->in[0] + c->in[1];
			continue;
		}
		d = c->way[0].v6;
		ppe_test_flow_send(t, &c->way[d], end, false, true, what);
		ppe_test_flow_send(t, &c->way[d], end, true, false, what);
		c->in[0] = false;
		c->in[1] = false;
	}
	/* The flowtable looks once a second. */
	KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(ppe_test_flow_shown(t, "flows") == left),
			      "%s: %u flows, not %u", what, ppe_test_flow_shown(t, "flows"), left);
	ppe_test_flow_held(t, what);
	for (i = 0; i < t->num; i++)
		for (d = 0; d < 2; d++) {
			ppe_test_flow_send(t, &t->conn[i].way[d], &ppe_test_odds[0], false,
					   !t->conn[i].in[d], what);
			ppe_test_flow_send(t, &t->conn[i].way[d], &ppe_test_odds[0], true, false,
					   what);
		}
}

/*
 * The flowtable finds a packet by the tags that the flow has. Some kernels keep a
 * VLAN there that the port sends untagged, and their stack gets what comes from it.
 */
static bool ppe_test_flow_known(const struct ppe_test_conn *c, unsigned int d)
{
	const struct ppe_test_way *w = &c->way[d];

	return c->flow->tuplehash[d].tuple.encap_num == !!w->in.vid + !!w->in.session;
}

/* Each connection with each odd packet, by the kernel's own code and by the switch */
static void ppe_test_flow_odds(struct ppe_test_flows *t, bool bridged, const char *what)
{
	unsigned int i, d, k;

	for (i = 0; i < t->num * 2; i++)
		for (k = 0; k < ARRAY_SIZE(ppe_test_odds); k++) {
			const struct ppe_test_conn *c = &t->conn[i / 2];
			const struct ppe_test_odd *odd = &ppe_test_odds[k];
			const struct ppe_test_way *w;

			d = i % 2;
			w = &c->way[d];
			if ((odd->proto && odd->proto != w->proto) ||
			    (w->v6 && (odd->no_sum || odd->bad_sum)))
				continue;
			/* A bridge has more to do with it. */
			if (odd->stranger && !d && bridged)
				continue;
			if (odd->soft >= 0)
				ppe_test_flow_send(t, w, odd, true,
						   odd->soft || !ppe_test_flow_known(c, d),
						   what);
			ppe_test_flow_send(t, w, odd, false, odd->host || !c->in[d], what);
		}
}

/*
 * What the kernel makes of real devices, by its own code and by the switch, which
 * shapes the uplink with @shaped
 */
static void ppe_test_flow_places(struct kunit *test, bool shaped)
{
	struct ppe_shape_conf conf = {
		.rate = 100000000, .overhead = 18, .target = 5000,
		.interval = 100000, .port = 5,
	};
	static const struct {
		bool v6;
		u8 proto;
		enum ppe_test_nat nat;
	} rows[] = {
		{ false, IPPROTO_TCP, PPE_TEST_SNAT },
		{ false, IPPROTO_UDP, PPE_TEST_DNAT },
		{ false, IPPROTO_UDP, PPE_TEST_ROUTE },
		{ true, IPPROTO_TCP, PPE_TEST_ROUTE },
		{ true, IPPROTO_UDP, PPE_TEST_ROUTE },
	};
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3c);
	unsigned int lan, wan, i, d, k;
	char what[80];

	for (lan = 0; lan < PPE_TEST_AT_PLACES; lan++) {
		if (lan == PPE_TEST_AT_PPPOE || lan == PPE_TEST_AT_PPPOE_VLAN)
			continue;
		for (wan = 0; wan < PPE_TEST_AT_WANS; wan++) {
			struct ppe_test_flows *t =
				ppe_test_flows_start(n, true, ARRAY_SIZE(rows));
			struct net_device *ppp = NULL;
			struct ppe_test_side a = ppe_test_place(t, lan, false, &ppp);
			struct ppe_test_side b = ppe_test_place(t, wan, true, &ppp);
			union nf_inet_addr ip;

			snprintf(what, sizeof(what), "from %s to %s",
				 ppe_test_place_names[lan], ppe_test_place_names[wan]);
			ppe_test_links(n);
			k = ppe_port_check(a.dev) || netif_is_lag_master(a.dev);
			ppe_test_flow_device(t, a.dev, k);
			/* The ports of a bridge have the switch's part of the flowtable. */
			if (!k)
				ppe_test_flow_device(t, ppe_test_net_port(n, 3), true);
			ppe_test_flow_device(t, b.dev, true);
			conf.classes = (lan + wan) & 1 ? 1 : 3;
			for (d = 0; d < PPE_SHAPE_DIRS && shaped; d++) {
				KUNIT_ASSERT_EQ(test, ppe_shape_set(n->hw->ppe, d, &conf, NULL),
						0);
				t->shaped[d] = conf.port;
			}

			for (i = 0; i < ARRAY_SIZE(rows); i++) {
				struct ppe_test_conn *c = &t->conn[i];

				ppe_test_connect(c, &a, &b, rows[i].v6, rows[i].proto,
						 rows[i].nat, i + 1);
				KUNIT_ASSERT_EQ_MSG(test, ppe_test_offload(t, c, &a, &b),
						    0, "%s: %u", what, i);
				KUNIT_EXPECT_TRUE(test, ppe_test_wait(!test_bit(NF_FLOW_PENDING,
										&c->flow->flags)));
				/*
				 * The switch cannot tell its VLANs apart, and the
				 * loop needs a domain to send a packet to.
				 */
				c->in[0] = lan != PPE_TEST_AT_BRIDGE_UPPER;
				c->in[1] = c->in[0] || !shaped;
				t->num++;
			}
			ppe_test_flow_held(t, what);
			ppe_test_flow_odds(t, lan >= PPE_TEST_AT_BRIDGE && lan != PPE_TEST_AT_BOND,
					   what);

			if (lan == PPE_TEST_AT_PORT || lan == PPE_TEST_AT_VLAN ||
			    lan == PPE_TEST_AT_BRIDGE_TAG)
				ppe_test_flow_ends(t, what);

			/* An interface goes down, or the flowtable is taken away. */
			if (wan & 1) {
				nf_flow_table_cleanup(a.dev);
				k = ppe_test_wait(!ppe_test_flow_shown(t, "flows"));
				KUNIT_EXPECT_TRUE(test, k);
			}
			t->num = 0;
			ppe_test_end_now(n->hw, ppe_test_flows_free, t);
			KUNIT_EXPECT_EQ(test, ppe_test_flow_shown(t, "flows"), 0);
			for (d = 0; d < PPE_SHAPE_DIRS; d++) {
				ppe_shape_clear(n->hw->ppe, d);
				t->shaped[d] = 0;
			}
			ppe_test_flow_held(t, what);

			for (i = 0; i < 2; i++) {
				ppe_test_ip(&ip, i, a.net, 1);
				KUNIT_EXPECT_EQ(test, ppe_test_addr(n, a.l3, i, &ip, false), 0);
				ppe_test_ip(&ip, i, b.net, 1);
				KUNIT_EXPECT_EQ(test, ppe_test_addr(n, b.l3, i, &ip, false), 0);
			}
			if (ppp)
				unregister_netdev(ppp);
			for (i = PPE_TEST_DEVS; i--;)
				if (n->dev[i])
					ppe_test_link_del(n, i);
			for (i = 2; i < PPE_PORTS; i++)
				if (n->on & BIT(i)) {
					struct net_device *dev = ppe_test_net_port(n, i);

					KUNIT_ASSERT_EQ(test, ppe_test_updown(n, dev, true), 0);
				}
			ppe_test_links(n);
			ppe_test_settled(n);
		}
	}
	ppe_test_net_stop(n);
}

/*
 * Give a connection to the kernel's flowtable, and wait until the switch has it. @dev: port of
 * the bridge that the client is behind
 */
static void ppe_test_flow_offer(struct ppe_test_flows *t, const struct ppe_test_side *a,
				const struct ppe_test_side *b, bool v6,
				const struct net_device *dev, const char *what)
{
	struct ppe_test_conn *c = &t->conn[0];
	struct kunit *test = t->n->test;

	ppe_test_connect(c, a, b, v6, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
	ppe_test_flow_seen(t, &c->way[0], a->l3, dev, what);
	KUNIT_ASSERT_EQ_MSG(test, ppe_test_offload(t, c, a, b), 0, "%s", what);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(!test_bit(NF_FLOW_PENDING, &c->flow->flags)));
	c->in[0] = true;
	c->in[1] = true;
	t->num = 1;
	ppe_test_flow_check(t, what);
}

/* The flowtable looks once a second, and takes a second look to forget a flow. */
static void ppe_test_flow_over(struct ppe_test_flows *t, const char *what)
{
	struct ppe_test_conn *c = &t->conn[0];
	struct kunit *test = t->n->test;
	unsigned int i;

	for (i = 0; i < 3; i++)
		if (ppe_test_wait(!ppe_test_flow_shown(t, "flows") &&
				  !atomic_read(&t->ft.data.rhashtable.nelems)))
			break;
	KUNIT_EXPECT_LT_MSG(test, i, 3, "%s", what);
	c->in[0] = false;
	c->in[1] = false;
	ppe_test_flow_held(t, what);
}

/*
 * A client moves in the bridge while it has a connection. The driver ends the direction that
 * its packets hit, and the kernel's flowtable the other one, as soon as the bridge has learnt
 * where the client is. Then the switch takes both from there.
 */
static void ppe_test_flow_roams(struct kunit *test)
{
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	struct ppe_test_net *n = ppe_test_net_start(test, 0x3c);
	struct ppe_test_flows *t = ppe_test_flows_start(n, true, 1);
	struct net_device *ppp = NULL, *br, *dev[2];
	struct ppe_test_side a, b, s[2];
	struct ppe_test_way w;
	unsigned int i, r, v6;
	union nf_inet_addr ip;
	char what[64];

	a = ppe_test_place(t, PPE_TEST_AT_BRIDGE, false, &ppp);
	b = ppe_test_place(t, PPE_TEST_AT_PORT, true, &ppp);
	br = a.l3;
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 3, "vlan", &vid10, 1,
						ppe_test_net_port(n, 2)), 0);
	ppe_test_join(n, n->dev[PPE_TEST_FOREIGN + 3], br);
	ppe_test_links(n);
	for (i = 2; i < 6; i++)
		ppe_test_flow_device(t, ppe_test_net_port(n, i), true);
	KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, a.dev, a.peer, 0, -1), 0);
	t->learn = true;

	for (r = 0; r < ARRAY_SIZE(ppe_test_moves); r++) {
		for (i = 0; i < 2; i++) {
			s[i] = a;
			s[i].port = ppe_test_moves[r].port[i];
			s[i].ports = BIT(s[i].port);
			s[i].vid = ppe_test_moves[r].vid[i];
			s[i].dev = ppe_test_net_port(n, s[i].port);
			dev[i] = s[i].vid ? n->dev[PPE_TEST_FOREIGN + 3] : s[i].dev;
		}
		for (v6 = 0; v6 < 2; v6++) {
			snprintf(what, sizeof(what), "%s, IPv%u", ppe_test_moves[r].what,
				 v6 ? 6 : 4);
			ppe_test_flow_offer(t, &s[0], &b, v6, dev[0], what);

			w = t->conn[0].way[0];
			w.port = s[1].port;
			w.in.vid = s[1].vid;
			ppe_test_flow_roam(t, &t->conn[0], &w, br, dev[1],
					   !s[0].vid && !s[1].vid, what);
			ppe_test_flow_over(t, what);
			ppe_test_flow_send(t, &t->conn[0].way[1], &ppe_test_odds[0], false, true,
					   what);

			ppe_test_flow_offer(t, &s[1], &b, v6, dev[1], what);
			nf_flow_table_cleanup(s[1].dev);
			ppe_test_flow_over(t, what);
			t->num = 0;
		}
	}
	t->learn = false;
	ppe_test_end_now(n->hw, ppe_test_flows_free, t);
	for (i = 0; i < 2; i++) {
		ppe_test_ip(&ip, i, a.net, 1);
		KUNIT_EXPECT_EQ(test, ppe_test_addr(n, a.l3, i, &ip, false), 0);
		ppe_test_ip(&ip, i, b.net, 1);
		KUNIT_EXPECT_EQ(test, ppe_test_addr(n, b.l3, i, &ip, false), 0);
	}
	for (i = PPE_TEST_DEVS; i--;)
		if (n->dev[i])
			ppe_test_link_del(n, i);
	ppe_test_net_stop(n);
}

static void ppe_test_flow_kernel(struct kunit *test)
{
	ppe_test_flow_places(test, false);
}

static void ppe_test_flow_shaped(struct kunit *test)
{
	ppe_test_flow_places(test, true);
}

/*
 * A TCP packet that begins or ends a connection is the kernel's, all others are the
 * switch's. None of those hits its flow, which would change the tag.
 */
static void ppe_test_flow_flags(struct kunit *test)
{
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), 2);
	struct ppe_test_odd odd = { .proto = IPPROTO_TCP };
	struct ppe_test_net *n = t->n;
	struct ppe_test_side a, w;
	unsigned int i, d;
	char what[24];

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan", &vid7, 1,
						ppe_test_net_port(n, 5)), 0);
	ppe_test_links(n);
	a = ppe_test_port_side(t, 2, 1, 0, 0);
	w = ppe_test_port_side(t, 5, 2, 7, 0);
	w.l3 = n->dev[PPE_TEST_FOREIGN + 1];
	ppe_test_flow_new(t, &a, &w, false, IPPROTO_TCP, PPE_TEST_SNAT);
	ppe_test_flow_new(t, &a, &w, true, IPPROTO_TCP, PPE_TEST_ROUTE);
	odd.what = what;
	for (odd.flags = 1; odd.flags; odd.flags++) {
		snprintf(what, sizeof(what), "with flags %#x", odd.flags);
		odd.host = odd.flags & (TCPHDR_FIN | TCPHDR_SYN | TCPHDR_RST);
		for (i = 0; i < t->num; i++)
			for (d = 0; d < 2; d++) {
				ppe_test_flow_send(t, &t->conn[i].way[d], &odd, false,
						   odd.host, "TCP");
				KUNIT_EXPECT_FALSE_MSG(test, t->fwd.hit, "%s", what);
			}
	}
	ppe_test_flows_stop(t);
}

/* What becomes of a flow while its packet waits for the driver */
enum ppe_test_late {
	PPE_TEST_STAYS,
	PPE_TEST_STAYS_PLAIN,		/* the stack wants its tags in the packet */
	PPE_TEST_ENDS,
	PPE_TEST_ALIKE,			/* another flow gets its entry, from the same sender */
	PPE_TEST_ELSEWHERE,		/* one of another port gets another entry */
	PPE_TEST_OTHER_PORT,		/* or the same one */
	PPE_TEST_OTHER_TAG,
	PPE_TEST_LATES
};

/*
 * The rounds in which the driver waits for what the host has still to take. Each begins with
 * the depth of the host's first queue, and ends with the rings.
 */
struct ppe_test_rounds {
	struct ppe_model *m;
	struct task_struct *task;
	unsigned int begun;
	unsigned int looks;		/* at queues and rings */
	bool rings;			/* this round is at the rings */
	ktime_t from;			/* when it began */
	bool late;			/* one took so long that the driver may have given up */
	u32 reg;			/* the packet goes on when this is looked at the third time */
	unsigned int at;
	bool stuck;			/* the first ring is never empty, and nothing leaves it */
	bool next;			/* until the driver is at the next flow */
	unsigned int more;		/* looks at it from there on */
	u8 full;			/* queues that are never empty */
	bool busy;			/* and neither are the rings */
	unsigned int step;		/* so many frames go by with each look */
	u32 gone;
};

static bool ppe_test_rounds_peek(void *arg, u32 reg, u32 *val)
{
	struct ppe_test_rounds *r = arg;
	struct ppe *ppe = r->m->ppe;
	const struct ppe_tbl *depth = &ppe->tbl[PPE_TBL_AC_UNI_CNT];
	const struct ppe_tbl *sent = &ppe->tbl[PPE_TBL_QUEUE_TX_CNT];
	const struct ppe_tbl *flow = &ppe->tbl[PPE_TBL_FLOW_FLAT];
	struct ppe_rxq *q = ppe->edma->rxq;
	unsigned int i, queue, ring;

	if (!in_task() || (current != r->task && !(current->flags & PF_WQ_WORKER)))
		return false;
	if (current == r->task && r->next && reg >= flow->base &&
	    reg < flow->base + flow->count * flow->stride) {
		r->next = false;
		WRITE_ONCE(r->more, 3);
	}

	for (queue = 0; queue < PPE_SET_QUEUES; queue++) {
		i = ppe->host.set.first + queue;
		if (reg == depth->base + i * depth->stride ||
		    reg == sent->base + i * sent->stride)
			break;
	}
	for (ring = 0; ring < PPE_RX_RINGS; ring++)
		if (reg == EDMA_RXDESC(PPE_HOST_RXDESC(ring)) + EDMA_RXDESC_PROD)
			break;
	if (queue == PPE_SET_QUEUES && ring == PPE_RX_RINGS)
		return false;

	if (reg == depth->base + ppe->host.set.first * depth->stride && (r->rings || !r->begun)) {
		r->from = ktime_get();
		WRITE_ONCE(r->rings, false);
		WRITE_ONCE(r->begun, r->begun + 1);
	}
	WRITE_ONCE(r->looks, r->looks + 1);
	if (ktime_ms_delta(ktime_get(), r->from) >= 90)
		WRITE_ONCE(r->late, true);
	/* Pairs with ppe_test_rounds_at() */
	if (reg == smp_load_acquire(&r->reg) && ++r->at == 3) {
		ppe_model_edma_let(r->m);
		ppe_model_edma_run(r->m);
	}
	r->gone += r->step;
	/* They come behind the packets that are really there. */
	for (i = 0; r->step && !READ_ONCE(r->stuck) && i < PPE_RX_RINGS; i++)
		if (READ_ONCE(*ppe_model_reg(r->m, EDMA_RXDESC(PPE_HOST_RXDESC(i)) +
					     EDMA_RXDESC_PROD)) == READ_ONCE(q[i].cons))
			WRITE_ONCE(q[i].packets, q[i].packets + r->step);
	if (queue < PPE_SET_QUEUES) {
		if (!(READ_ONCE(r->full) & BIT(queue)))
			return false;
		i = ppe->host.set.first + queue;
		if (reg == depth->base + i * depth->stride) {
			*val = 50;
			return true;
		}
		/* The words of an entry are read together. */
		scoped_guard(spinlock_irqsave, &r->m->lock)
			*ppe_model_entry(r->m, PPE_TBL_QUEUE_TX_CNT, i) = r->gone;
		return false;
	}

	WRITE_ONCE(r->rings, true);
	if (r->busy) {
		*val = READ_ONCE(q[ring].cons) + 40;
		return true;
	}
	if (ring || !READ_ONCE(r->stuck))
		return false;
	if (READ_ONCE(r->more) && !--r->more)
		WRITE_ONCE(r->stuck, false);
	*val = READ_ONCE(q[0].cons) + 1;

	return true;
}

/* A worker can be in the hook for as long as the switch is there, and so is what it uses. */
static struct ppe_test_rounds *ppe_test_rounds_begin(struct ppe_test_flows *t)
{
	struct kunit *test = t->n->test;
	struct ppe_test_rounds *r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, r);
	r->m = t->n->hw->m;
	r->task = current;
	r->m->peek_arg = r;
	/* Who finds the hook finds its argument as well. */
	smp_store_release(&r->m->peek, ppe_test_rounds_peek);

	return r;
}

/* The third look from now on lets the packet go on. */
static void ppe_test_rounds_at(struct ppe_test_rounds *r, u32 reg)
{
	WRITE_ONCE(r->reg, 0);
	r->late = false;
	r->at = 0;
	/* The count is for this one. */
	smp_store_release(&r->reg, reg);
}

/*
 * A packet that hits a flow, but is for the host, has the tag of the flow's next hop
 * when it waits in the receive ring, or in a queue of the switch. By the time that the
 * driver takes it the flow can have ended, or its entry can be another one's. The stack gets
 * it with the tag that it came with. The driver waits for it before the next flow's packets
 * have theirs, unless they come in alike.
 */
static void ppe_test_flow_late(struct kunit *test)
{
	static const struct ppe_test_odd last = { "with TTL 1", .ttl = 1, .host = true };
	static const char * const names[] = {
		"flow stays", "flow stays, no tags in hardware", "flow ends",
		"entry of a flow of the same sender", "flow of another port elsewhere",
		"entry of a flow of another port", "entry of a flow with another tag",
	};
	static const u16 vids[][2] = { { 0, 0 }, { 0, 7 }, { 10, 0 }, { 10, 7 } };
	struct ppe_shape_conf conf = {
		.rate = 100000000, .overhead = 18, .target = 5000,
		.interval = 100000, .port = 5, .classes = 1,
	};
	struct ppe_test_flows *t =
		ppe_test_flows_ports(test, BIT(2) | BIT(3) | BIT(5), 4);
	struct ppe_test_net *n = t->n;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_rxq *q = &ppe->edma->rxq[0];
	struct ppe_model *m = n->hw->m;
	unsigned int i, k, d, late, len, idx, queue, took, no_flow;
	const struct ppe_tbl *depth = &ppe->tbl[PPE_TBL_AC_UNI_CNT];
	static const struct {
		u8 port;
		u16 vid;
	} dev[] = { { 2, 10 }, { 2, 11 }, { 5, 7 }, { 5, 8 }, { 3, 10 } };
	struct ppe_test_side s[2], o[2];
	struct ppe_test_conn *c, *x;
	struct ppe_test_rounds *r;
	char what[96];
	int ret;

	for (i = 0; i < ARRAY_SIZE(dev); i++) {
		const struct ppe_test_attr vid = PPE_TEST_U16(IFLA_VLAN_ID, dev[i].vid);

		KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1 + i, "vlan",
							&vid, 1,
							ppe_test_net_port(n, dev[i].port)), 0);
	}
	ppe_test_links(n);
	r = ppe_test_rounds_begin(t);
	m->flow_any = true;
	for (i = 0; i < 2 * 2 * 2 * ARRAY_SIZE(vids) * PPE_TEST_LATES; i++) {
		bool v6 = i & 1, shaped = i & 4, slow = false, kept;
		struct net_device *in;

		d = !!(i & 2);
		k = i / 8 % ARRAY_SIZE(vids);
		late = i / 8 / ARRAY_SIZE(vids);
		/* Each of the three has both. */
		kept = (d ^ k ^ shaped ^ v6) & 1;
		if (shaped != !!t->shaped[0])
			for (len = 0; len < PPE_SHAPE_DIRS; len++) {
				if (shaped)
					KUNIT_ASSERT_EQ(test, ppe_shape_set(ppe, len, &conf, NULL),
							0);
				else
					ppe_shape_clear(ppe, len);
				t->shaped[len] = shaped ? 5 : 0;
			}
		snprintf(what, sizeof(what), "IPv%u from port %u, VLAN %u to %u%s, %s", v6 ? 6 : 4,
			 d ? 5 : 2, vids[k][d], vids[k][!d], shaped ? ", shaped" : "", names[late]);
		s[0] = ppe_test_port_side(t, 2, 1, vids[k][0], 0);
		s[1] = ppe_test_port_side(t, 5, 2, vids[k][1], 0);
		x = late == PPE_TEST_ELSEWHERE ?
		    ppe_test_flow_new(t, &s[0], &s[1], v6, IPPROTO_UDP, PPE_TEST_ROUTE) : NULL;
		c = ppe_test_flow_new(t, &s[0], &s[1], v6, IPPROTO_UDP, PPE_TEST_ROUTE);
		if (x) {
			/* It leaves a place in front of those of the other. */
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, x, 0), 0);
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, x, 1), 0);
		}

		in = ppe_test_net_port(n, s[d].port);
		if (late == PPE_TEST_STAYS_PLAIN)
			in->features &= ~NETIF_F_HW_VLAN_CTAG_RX;
		no_flow = READ_ONCE(q->no_flow);
		WRITE_ONCE(m->edma.mute, !kept);
		/* In both classes of the host */
		WRITE_ONCE(m->edma.keep, kept ? 1 + d : 0);
		WRITE_ONCE(t->id, t->id + 1);
		t->wires = 0;
		atomic_set(&t->hosts, 0);
		len = ppe_test_packet(t->frame, &c->way[d], &last, false, t->id);
		ppe_test_flow_inject(t, &c->way[d], len);
		KUNIT_EXPECT_TRUE_MSG(test, t->fwd.hit, "%s", what);
		idx = t->fwd.flow;
		if (late >= PPE_TEST_ENDS)
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, c, d), 0);
		if (late > PPE_TEST_ENDS) {
			/* The one that asks first gets the entry. */
			o[0] = s[0];
			o[1] = s[1];
			if (late == PPE_TEST_OTHER_PORT || late == PPE_TEST_ELSEWHERE)
				o[d] = ppe_test_port_side(t, 3, 3, 10, 0);
			else if (late == PPE_TEST_OTHER_TAG)
				o[d] = ppe_test_port_side(t, s[d].port, 3,
							  vids[k][d] ? 0 : dev[2 * d].vid, 0);
			x = &t->conn[t->num++];
			ppe_test_connect(x, &o[0], &o[1], v6, IPPROTO_UDP, PPE_TEST_ROUTE, t->num);
			ppe_test_flow_fill(x);
			queue = ppe->host.set.first + d * PPE_RX_RINGS;
			ppe_test_rounds_at(r, late == PPE_TEST_ALIKE ? 0 :
					      kept ? depth->base + queue * depth->stride :
					      EDMA_RXDESC(PPE_HOST_RXDESC(0)) + EDMA_RXDESC_PROD);
			ret = ppe_test_flow_add(t, x, d);
			took = READ_ONCE(r->at);
			/* In a slow guest the driver may have given up. */
			slow = READ_ONCE(r->late);
			if (!slow) {
				KUNIT_EXPECT_EQ_MSG(test, ret, 0, "%s", what);
				if (late == PPE_TEST_ALIKE)
					KUNIT_EXPECT_EQ_MSG(test, atomic_read(&t->hosts), 0, "%s",
							    what);
				else if (late != PPE_TEST_ELSEWHERE)
					KUNIT_EXPECT_GE_MSG(test, took, 3, "%s", what);
				KUNIT_EXPECT_EQ_MSG(test, !(m->flow[idx][0] & BIT(0)),
						    late == PPE_TEST_ELSEWHERE,
						    "%s: the old entry", what);
			}
		}
		ppe_test_rounds_at(r, 0);
		ppe_model_edma_let(m);
		ppe_model_edma_run(m);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(atomic_read(&t->hosts) ||
							  READ_ONCE(q->no_flow) != no_flow),
				      "%s", what);
		ppe_test_hw_sync(n->hw);
		ppe_test_flow_drain(t);
		KUNIT_EXPECT_EQ_MSG(test, t->wires, 0, "%s", what);
		KUNIT_EXPECT_EQ_MSG(test, atomic_read(&t->hosts) +
				    (int)(READ_ONCE(q->no_flow) - no_flow), 1, "%s", what);
		if (late <= PPE_TEST_ELSEWHERE)
			KUNIT_EXPECT_EQ_MSG(test, atomic_read(&t->hosts), 1, "%s", what);
		if (atomic_read(&t->hosts))
			ppe_test_flow_whole(t, len, &last, what);
		if (late > PPE_TEST_ENDS && !slow)
			ppe_test_flow_send(t, &x->way[d], &last, false, true, what);
		if (late == PPE_TEST_STAYS_PLAIN)
			in->features |= NETIF_F_HW_VLAN_CTAG_RX;
		ppe_test_flows_empty(t);
	}
	WRITE_ONCE(m->peek, NULL);
	for (i = 0; i < PPE_SHAPE_DIRS; i++) {
		ppe_shape_clear(ppe, i);
		t->shaped[i] = 0;
	}
	ppe_test_flows_stop(t);
}

/*
 * The driver waits in rounds for the last packets of flows that have ended, one for all that
 * end until it begins. A flow waits only if its entry has had another one, and no round has
 * begun since that one's end and is over.
 */
static void ppe_test_flow_rounds(struct kunit *test)
{
	static const struct ppe_test_odd last = { "with TTL 1", .ttl = 1, .host = true };
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	const struct ppe_test_attr vid7 = PPE_TEST_U16(IFLA_VLAN_ID, 7);
	const unsigned int conns = 125, looks = 100;
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(5), conns);
	int *entry = kunit_kcalloc(test, 2 * conns, sizeof(*entry), GFP_KERNEL);
	struct ppe_test_net *n = t->n;
	struct ppe *ppe = n->hw->ppe;
	const struct ppe_tbl *depth = &ppe->tbl[PPE_TBL_AC_UNI_CNT];
	struct ppe_test_conn *c = t->conn, *x, *y;
	struct ppe_model *m = n->hw->m;
	struct ppe_test_side a[2], b[2];
	struct ppe_test_rounds *r;
	unsigned int i, d, idx, was, seen, len;
	unsigned long since;
	char what[64];
	u32 no_flow;

	KUNIT_ASSERT_NOT_NULL(test, entry);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan", &vid10, 1,
						ppe_test_net_port(n, 2)), 0);
	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 2, "vlan", &vid7, 1,
						ppe_test_net_port(n, 5)), 0);
	ppe_test_settled(n);
	for (i = 0; i < 2; i++) {
		a[i] = ppe_test_port_side(t, 2, 1, i ? 10 : 0, 0);
		b[i] = ppe_test_port_side(t, 5, 2, i ? 7 : 0, 0);
	}

	/* The next flow shall get the entry that the last one had. */
	m->flow_any = true;
	/* No entry has had a flow yet, and the switch no address of a router. */
	r = ppe_test_rounds_begin(t);
	r->busy = true;
	r->full = GENMASK(PPE_SET_QUEUES - 1, 0);
	r->step = 2;
	t->num = conns;
	for (i = 0; i < 2 * conns; i++) {
		c = &t->conn[i / 2];
		d = i % 2;
		if (!d) {
			ppe_test_connect(c, &a[i / 2 % 2], &b[i / 2 % 2], i & 4, IPPROTO_UDP,
					 PPE_TEST_ROUTE, i / 2 + 1);
			ppe_test_flow_fill(c);
		}
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, c, d), 0, "flow %u", i);
		entry[i] = ppe_test_flow_entry(t, &c->way[d]);
		KUNIT_EXPECT_GE_MSG(test, entry[i], 0, "flow %u", i);
	}
	seen = READ_ONCE(r->looks);
	KUNIT_EXPECT_EQ(test, seen, 0);

	/* All end. The next round begins in the next jiffy at the earliest. */
	since = jiffies;
	for (i = 0; i < 2 * conns; i++)
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_del(t, &t->conn[i / 2], i % 2), 0,
				    "flow %u", i);
	was = READ_ONCE(r->begun);
	KUNIT_EXPECT_LE(test, was, jiffies - since);

	/* Packets come all the time, and every flow has another tag than the last one there. */
	seen = READ_ONCE(r->looks);
	r->late = false;
	for (i = 0; i < 2 * conns; i++) {
		c = &t->conn[i / 2];
		d = i % 2;
		if (!d) {
			ppe_test_connect(c, &a[!(i / 2 % 2)], &b[!(i / 2 % 2)], i & 4, IPPROTO_UDP,
					 PPE_TEST_ROUTE, i / 2 + 1);
			ppe_test_flow_fill(c);
		}
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, c, d), 0, "flow %u", i);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_entry(t, &c->way[d]), entry[i], "flow %u",
				    i);
	}
	was = READ_ONCE(r->begun) - was;
	seen = READ_ONCE(r->looks) - seen;
	if (!r->late) {
		KUNIT_EXPECT_LE(test, was, 1);
		KUNIT_EXPECT_LE(test, seen, 2 * looks);
	}
	was = READ_ONCE(r->begun);
	KUNIT_EXPECT_GT(test, was, 0);
	WRITE_ONCE(r->busy, false);
	WRITE_ONCE(r->full, 0);
	WRITE_ONCE(r->step, 0);
	for (i = 0; i < 8 && !r->late; i++)
		ppe_test_flow_send(t, &t->conn[i / 2].way[i % 2], &last, false, true,
				   "after its entry's last one");

	/* A round is over when the next flow comes. */
	c = t->conn;
	for (i = 0; i < 20; i++) {
		was = READ_ONCE(r->begun);
		for (d = 0; d < 2; d++)
			KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, c, d), 0);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(r->begun) != was &&
						      READ_ONCE(r->rings)));
		msleep(20 * (i + 1));
		ppe_test_connect(c, &a[i % 2], &b[i % 2], false, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
		ppe_test_flow_fill(c);
		seen = READ_ONCE(r->looks);
		for (d = 0; d < 2; d++)
			KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, c, d), 0);
		if (READ_ONCE(r->looks) == seen)
			break;
	}
	KUNIT_EXPECT_LT(test, i, 20);
	for (d = 0; d < 2; d++)
		ppe_test_flow_send(t, &c->way[d], &last, false, true, "after a round");
	ppe_test_flows_empty(t);

	/*
	 * A round runs, and a packet comes that it does not wait for. Then its flow ends, and
	 * the next one gets its entry while the round goes on, or when that is over. Those that
	 * go first leave the host no moment without packets.
	 */
	for (i = 0; i < 8; i++) {
		bool v6 = i & 1, first = i & 2, over = i & 4;

		snprintf(what, sizeof(what), "IPv%u, the %s packets, the round %s", v6 ? 6 : 4,
			 first ? "first" : "other", over ? "is over" : "goes on");
		/* The next flow gets the first entry that is free. */
		x = ppe_test_flow_new(t, &a[0], &b[0], v6, IPPROTO_UDP, PPE_TEST_ROUTE);
		y = ppe_test_flow_new(t, &a[0], &b[0], v6, IPPROTO_UDP, PPE_TEST_ROUTE);
		WRITE_ONCE(r->full, first ? 0 : BIT(PPE_RX_RINGS));
		WRITE_ONCE(r->step, first ? 0 : 100);
		WRITE_ONCE(r->stuck, true);
		was = READ_ONCE(r->begun);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, y, 0), 0);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(READ_ONCE(r->begun) != was &&
							  READ_ONCE(r->rings)), "%s", what);
		was = READ_ONCE(r->begun);

		no_flow = ppe_test_no_flow(t);
		WRITE_ONCE(m->edma.keep, 1 + first);
		WRITE_ONCE(t->id, t->id + 1);
		t->wires = 0;
		atomic_set(&t->hosts, 0);
		len = ppe_test_packet(t->frame, &x->way[0], &last, false, t->id);
		ppe_test_flow_inject(t, &x->way[0], len);
		KUNIT_EXPECT_TRUE_MSG(test, t->fwd.hit, "%s", what);
		idx = t->fwd.flow;
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, x, 0), 0);
		if (over) {
			WRITE_ONCE(r->stuck, false);
			KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(READ_ONCE(r->begun) != was),
					      "%s", what);
		}

		y = &t->conn[t->num++];
		ppe_test_connect(y, &a[1], &b[0], v6, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
		ppe_test_flow_fill(y);
		d = ppe->host.set.first + first * PPE_RX_RINGS;
		ppe_test_rounds_at(r, depth->base + d * depth->stride);
		WRITE_ONCE(r->next, !over);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, y, 0), 0, "%s", what);
		seen = READ_ONCE(r->at);
		if (!r->late)
			KUNIT_EXPECT_GE_MSG(test, seen, 3, "%s", what);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_entry(t, &y->way[0]), idx, "%s", what);
		ppe_test_rounds_at(r, 0);
		r->next = false;
		WRITE_ONCE(r->stuck, false);
		WRITE_ONCE(r->full, 0);
		WRITE_ONCE(r->step, 0);
		ppe_model_edma_let(m);
		KUNIT_EXPECT_TRUE_MSG(test, ppe_test_wait(atomic_read(&t->hosts) +
							  ppe_test_no_flow(t) - no_flow == 1),
				      "%s", what);
		if (atomic_read(&t->hosts))
			ppe_test_flow_whole(t, len, &last, what);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, y, 0), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, y, 0), 0);
		ppe_test_flow_send(t, &y->way[0], &last, false, true, what);
		ppe_test_flows_empty(t);
	}
	WRITE_ONCE(m->peek, NULL);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 2);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

/* The engine starts again and again. */
static int ppe_test_restarts(void *data)
{
	struct ppe *ppe = data;
	unsigned int i;

	for (i = 0; !kthread_should_stop(); i++) {
		if (i % 2)
			ppe_edma_restart(ppe, 256 << (i / 2 % 2), 256);
		else
			ppe_edma_recover(ppe);
		usleep_range(500, 1000);
	}

	return 0;
}

/*
 * The host never takes what waits for it, so nobody knows what the packets are that name the
 * entry of a new flow. Its own get lost if the stack has to have them. A router's address that
 * is not known is refused, and nothing is left of the flow. Then flows come and go while the
 * engine starts again.
 */
static void ppe_test_flow_stuck(struct kunit *test)
{
	static const struct ppe_test_odd last = { "with TTL 1", .ttl = 1, .host = true };
	const struct ppe_test_attr vid10 = PPE_TEST_U16(IFLA_VLAN_ID, 10);
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(2) | BIT(3) | BIT(5), 4);
	struct ppe_test_net *n = t->n;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_test_rounds *r;
	u16 rx_size = ppe->edma->rx_size, tx_size = ppe->edma->tx_size;
	struct ppe_test_conn *x = &t->conn[0];
	struct ppe_test_side a[2], b, other;
	struct task_struct *task;
	unsigned int i, v6;
	ktime_t from;
	u32 was;

	KUNIT_ASSERT_EQ(test, ppe_test_link_add(n, PPE_TEST_FOREIGN + 1, "vlan", &vid10, 1,
						ppe_test_net_port(n, 2)), 0);
	ppe_test_settled(n);
	a[0] = ppe_test_port_side(t, 2, 1, 0, 0);
	a[1] = ppe_test_port_side(t, 2, 1, 10, 0);
	b = ppe_test_port_side(t, 5, 2, 0, 0);
	other = ppe_test_port_side(t, 3, 3, 0, 0);
	r = ppe_test_rounds_begin(t);
	t->num = 1;
	for (v6 = 0; v6 < 2; v6++) {
		ppe_test_connect(x, &a[0], &b, v6, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
		ppe_test_flow_fill(x);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, 0), 0);
		WRITE_ONCE(r->stuck, true);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, x, 0), 0);

		/* The entry is for another tag now. */
		ppe_test_connect(x, &a[1], &b, v6, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
		ppe_test_flow_fill(x);
		from = ktime_get();
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, 0), 0);
		KUNIT_EXPECT_GE(test, ktime_ms_delta(ktime_get(), from), 90);
		KUNIT_EXPECT_TRUE(test, r->late);
		WRITE_ONCE(r->stuck, false);
		ppe_test_flow_send(t, &x->way[0], &ppe_test_odds[0], false, false, "unknown tag");
		was = ppe_test_no_flow(t);
		WRITE_ONCE(t->id, t->id + 1);
		atomic_set(&t->hosts, 0);
		i = ppe_test_packet(t->frame, &x->way[0], &last, false, t->id);
		ppe_test_flow_inject(t, &x->way[0], i);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_no_flow(t) == was + 1));
		KUNIT_EXPECT_EQ(test, atomic_read(&t->hosts), 0);
		ppe_test_flow_held(t, "the tag is unknown");
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, x, 0), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, 0), 0);
		ppe_test_flow_send(t, &x->way[0], &last, false, true, "the tag is known again");
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, x, 0), 0);

		/* Port 3 has an address of its own, which the switch has not routed for. */
		ppe_test_connect(x, &other, &b, v6, IPPROTO_UDP, PPE_TEST_ROUTE, 1);
		ppe_test_flow_fill(x);
		WRITE_ONCE(r->stuck, true);
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, 0), -EBUSY);
		WRITE_ONCE(r->stuck, false);
		ppe_test_flow_held(t, "refused");
		KUNIT_EXPECT_EQ(test, ppe_test_flow_add(t, x, 0), 0);
		ppe_test_flow_check(t, "after the refusal");
		ppe_test_flow_send(t, &x->way[0], &last, false, true, "after the refusal");
		KUNIT_EXPECT_EQ(test, ppe_test_flow_del(t, x, 0), 0);
	}

	WRITE_ONCE(r->m->peek, NULL);
	task = kthread_run(ppe_test_restarts, ppe, "ppe-restarts");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	for (i = 0; i < 60; i++) {
		ppe_test_connect(x, i % 3 == 2 ? &other : &a[i % 3], &b, i & 1, IPPROTO_UDP,
				 PPE_TEST_ROUTE, 1);
		ppe_test_flow_fill(x);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_add(t, x, 0), 0, "%u", i);
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_flow_del(t, x, 0), 0, "%u", i);
	}
	kthread_stop(task);
	KUNIT_EXPECT_EQ(test, ppe_edma_restart(ppe, rx_size, tx_size), 0);
	ppe_test_settled(n);
	t->num = 0;
	ppe_test_flow_new(t, &a[0], &b, false, IPPROTO_UDP, PPE_TEST_ROUTE);
	ppe_test_flow_check(t, "after the restarts");
	ppe_test_flow_send(t, &x->way[0], &last, false, true, "after the restarts");
	ppe_test_flows_empty(t);
	ppe_test_link_del(n, PPE_TEST_FOREIGN + 1);
	ppe_test_flows_stop(t);
}

static struct kunit_case ppe_test_flow_cases[] = {
	PPE_TEST_CASE(ppe_test_flow_nat),
	PPE_TEST_CASE(ppe_test_flow_twice),
	PPE_TEST_CASE(ppe_test_flow_broken),
	PPE_TEST_CASE(ppe_test_flow_refused),
	PPE_TEST_CASE(ppe_test_flow_full),
	PPE_TEST_CASE(ppe_test_flow_rows),
	PPE_TEST_CASE(ppe_test_flow_evict),
	PPE_TEST_CASE(ppe_test_flow_sources),
	PPE_TEST_CASE(ppe_test_flow_stats),
	PPE_TEST_CASE(ppe_test_flow_early),
	PPE_TEST_CASE(ppe_test_flow_lengths),
	PPE_TEST_CASE(ppe_test_flow_again),
	PPE_TEST_CASE(ppe_test_flow_pppoe),
	PPE_TEST_CASE(ppe_test_flow_bond),
	PPE_TEST_CASE(ppe_test_flow_bond_table),
	PPE_TEST_CASE(ppe_test_flow_bond_race),
	PPE_TEST_CASE(ppe_test_flow_leave),
	PPE_TEST_CASE(ppe_test_flow_memory),
	PPE_TEST_CASE(ppe_test_flow_block),
	PPE_TEST_CASE(ppe_test_flow_prio),
	PPE_TEST_CASE(ppe_test_flow_show),
	PPE_TEST_CASE(ppe_test_flow_random),
	PPE_TEST_CASE(ppe_test_flow_gone),
	PPE_TEST_CASE(ppe_test_flow_vlans),
	PPE_TEST_CASE(ppe_test_flow_strangers),
	PPE_TEST_CASE(ppe_test_flow_moves),
	PPE_TEST_CASE(ppe_test_flow_strays),
	PPE_TEST_CASE(ppe_test_flow_table),
	PPE_TEST_CASE(ppe_test_flow_kernel),
	PPE_TEST_CASE(ppe_test_flow_shaped),
	PPE_TEST_CASE(ppe_test_flow_roams),
	PPE_TEST_CASE(ppe_test_flow_flags),
	PPE_TEST_CASE(ppe_test_flow_late),
	PPE_TEST_CASE(ppe_test_flow_rounds),
	PPE_TEST_CASE(ppe_test_flow_stuck),
	{}
};

static struct kunit_suite ppe_test_flow_suite = {
	.name = "qcom-ppe-v1-flow",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_flow_cases,
};

kunit_test_suite(ppe_test_flow_suite);
