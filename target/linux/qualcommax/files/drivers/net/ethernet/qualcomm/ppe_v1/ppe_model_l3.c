// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * What the switch does with a frame that is sent to the router: the interface
 * it arrives at, the exceptions for the host, the look-up of the flow, and the
 * next hop with its addresses, tag and PPPoE session. The fields are those of
 * Qualcomm's switch driver (qca-ssdk, hppe_ip_reg.h and hppe_flow_reg.h), the
 * exceptions have the numbers of its fal_sec.h.
 */

#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/if_pppox.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/jhash.h>
#include <linux/ppp_defs.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/unaligned.h>
#include <net/checksum.h>
#include <net/dsfield.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/tcp.h>

#include "ppe_edma.h"
#include "ppe_model.h"

/* Of a flow: what it does, and the kinds of protocols */
#define PPE_MODEL_SNAT		1
#define PPE_MODEL_DNAT		2
#define PPE_MODEL_ROUTE		3
#define PPE_MODEL_OTHER		0
#define PPE_MODEL_TCP		1
#define PPE_MODEL_UDP		2

/* fal_flow_direction_t: of a frame out of a PPPoE session, and of all others */
#define PPE_MODEL_DIR_SESSION	2
#define PPE_MODEL_DIR_PLAIN	0

/* The parts of a frame that the look-up is about */
struct ppe_model_pkt {
	const u8 *ip;
	unsigned int len;		/* behind the headers in front of @ip */
	unsigned int l4;		/* offset of the ports in @ip */
	bool v6;
	bool session;			/* it came in a PPPoE session */
	bool fragment;
	u8 proto;
};

/*
 * The PPPoE session a frame is in, -1 for none. Seen on an IPQ8074: behind a tag
 * the switch finds none.
 */
static int ppe_model_session(struct ppe_model *m, unsigned int port, const u8 *d,
			     const struct pppoe_hdr *ph, bool tagged)
{
	u64 mac = ether_addr_to_u64(d + ETH_ALEN);
	unsigned int i;

	if (tagged)
		return -1;
	for (i = 0; i < m->ppe->tbl[PPE_TBL_PPPOE_SESSION].count; i++) {
		u32 session = *ppe_model_entry(m, PPE_TBL_PPPOE_SESSION, i);
		u32 ext = *ppe_model_entry(m, PPE_TBL_PPPOE_EXT, i);
		u32 high = *ppe_model_entry(m, PPE_TBL_PPPOE_EXT1, i);

		if (!(ext & PPE_PPPOE_UNICAST) || !(ext & PPE_PPPOE_L3_IF_VALID) ||
		    FIELD_GET(PPE_PPPOE_ID, session) != ntohs(ph->sid) ||
		    !(FIELD_GET(PPE_PPPOE_PORTS, session) & BIT(port)))
			continue;
		if (ext & PPE_PPPOE_BY_MAC &&
		    mac != ((u64)high << 16 | FIELD_GET(PPE_PPPOE_MAC_LOW, ext)))
			continue;
		return i;
	}

	return -1;
}

static bool ppe_model_for_router(struct ppe_model *m, const u8 *d, u8 macs)
{
	struct ppe_my_mac e;
	unsigned int i;

	for (i = 0; i < m->ppe->tbl[PPE_TBL_MY_MAC].count; i++) {
		ppe_unpack_my_mac(ppe_model_entry(m, PPE_TBL_MY_MAC, i), &e);
		if (e.valid && macs & BIT(i) && e.mac == ether_addr_to_u64(d))
			return true;
	}

	return false;
}

/*
 * The pattern that a TCP packet has the flags of, or -1. Seen on an IPQ8074: a
 * pattern with a mask of 0 is that of every packet.
 */
static int ppe_model_pattern(struct ppe_model *m, const struct ppe_model_pkt *p)
{
	const struct tcphdr *th = (const void *)(p->ip + p->l4);
	unsigned int i;

	if (p->proto != IPPROTO_TCP || p->len < p->l4 + sizeof(*th))
		return -1;
	for (i = 0; i < 2 * m->ppe->tbl[PPE_TBL_L4_EXCEP_FLAGS].count; i++) {
		u32 w = *ppe_model_entry(m, PPE_TBL_L4_EXCEP_FLAGS, i / 2) >>
			(i % 2 * PPE_TCP_PATTERN_SHIFT);

		if ((tcp_flag_byte(th) & FIELD_GET(PPE_TCP_PATTERN_MASK, w)) ==
		    FIELD_GET(PPE_TCP_PATTERN, w))
			return i;
	}

	return -1;
}

static int ppe_model_l4_exception(struct ppe_model *m, struct ppe_model_pkt *p)
{
	const struct tcphdr *th = (const void *)(p->ip + p->l4);
	unsigned int left = p->len - p->l4;
	int i;

	switch (p->proto) {
	case IPPROTO_TCP:
		if (left < sizeof(*th))
			return 42;
		if (th->doff < 5)
			return 45;
		/* TCP_FLAGS_0_EXP is one behind it, ppe_drv_cc.h. */
		i = ppe_model_pattern(m, p);
		if (i >= 0)
			return 46 + i;
		break;
	case IPPROTO_UDP:
		if (left < sizeof(struct udphdr))
			return 55;
		break;
	}

	return -1;
}

/* A fragment that would end where no packet can reach */
static bool ppe_model_past_64k(const struct ppe_model_pkt *p, unsigned int l4)
{
	unsigned int at, len;

	if (p->v6) {
		const struct frag_hdr *fh = (const void *)(p->ip + l4);

		if (p->len < l4 + sizeof(*fh))
			return false;
		at = ntohs(fh->frag_off) & ~7;
		len = ntohs(((const struct ipv6hdr *)p->ip)->payload_len) - sizeof(*fh);
	} else {
		const struct iphdr *iph = (const void *)p->ip;

		at = (ntohs(iph->frag_off) & IP_OFFSET) << 3;
		len = ntohs(iph->tot_len) - l4;
	}

	return at + len + (p->v6 ? 0 : l4) > U16_MAX;
}

/*
 * Why the host may have to see a packet, -1 if there is no reason. The numbers are
 * those of the codes PPE_DRV_CC_L3_EXP_* in Qualcomm's ppe_drv_cc.h, less one. The
 * place of the ports is known if the header is one at all. Seen on an IPQ8074: a packet
 * with a TTL of 1 passes an interface that takes nothing off it.
 */
static int ppe_model_exception(struct ppe_model *m, struct ppe_model_pkt *p, bool keep_ttl)
{
	if (p->v6) {
		const struct ipv6hdr *ip6h = (const void *)p->ip;

		if (p->len < sizeof(*ip6h))
			return 22;
		if (ip6h->version != 6)
			return 21;
		p->proto = ip6h->nexthdr;
		p->l4 = sizeof(*ip6h);
		p->fragment = p->proto == IPPROTO_FRAGMENT;
		if (ntohs(ip6h->payload_len) + sizeof(*ip6h) > p->len)
			return 24;
		if (p->fragment && ppe_model_past_64k(p, sizeof(*ip6h)))
			return 31;
		if (ip6h->hop_limit <= 1 && !keep_ttl)
			return 26;
		if (ipv6_addr_equal(&ip6h->saddr, &ip6h->daddr))
			return 29;
		if (p->fragment)
			return 30;
		if (p->proto == IPPROTO_HOPOPTS || p->proto == IPPROTO_ROUTING ||
		    p->proto == IPPROTO_DSTOPTS)
			return 25;
	} else {
		const struct iphdr *iph = (const void *)p->ip;

		if (p->len < sizeof(*iph))
			return 7;
		if (iph->version != 4)
			return 4;
		if (iph->ihl < 5)
			return 5;
		p->proto = iph->protocol;
		p->l4 = iph->ihl * 4;
		p->fragment = ip_is_fragment(iph);
		if (ntohs(iph->tot_len) < iph->ihl * 4)
			return 8;
		if (ntohs(iph->tot_len) > p->len)
			return 9;
		if (ip_fast_csum(iph, iph->ihl))
			return 14;
		if (p->fragment && ppe_model_past_64k(p, p->l4))
			return 11;
		if (iph->saddr == iph->daddr)
			return 17;
		if (iph->ihl > 5)
			return 6;
		if (iph->ttl <= 1 && !keep_ttl)
			return 12;
		if (p->fragment)
			return 10;
	}

	return ppe_model_l4_exception(m, p);
}

static int ppe_model_host_of(struct ppe_model *m, const struct ppe_model_pkt *p,
			     const void *addr)
{
	const __be32 *a = addr;
	unsigned int i, k;

	for (i = 0; i < m->ppe->tbl[PPE_TBL_HOST_FLAT].count; i++) {
		struct ppe_host6 h;
		struct ppe_host4 h4;

		if (!(m->host[i][0] & BIT(0)))
			continue;
		ppe_unpack_host4(m->host[i], &h4);
		if (h4.type != (p->v6 ? 2 : 0))
			continue;
		if (!p->v6) {
			if (h4.addr == ntohl(*a))
				return i;
			continue;
		}
		ppe_unpack_host6(m->host[i], &h);
		for (k = 0; k < 4 && h.addr[k] == ntohl(a[3 - k]); k++)
			;
		if (k == 4)
			return i;
	}

	return -1;
}

/* The entry of the flow that has the addresses and ports of a packet, -1 for none */
static int ppe_model_flow_of(struct ppe_model *m, const struct ppe_model_pkt *p, bool swap)
{
	const struct ipv6hdr *ip6h = (const void *)p->ip;
	const struct iphdr *iph = (const void *)p->ip;
	const void *src = p->v6 ? (void *)&ip6h->saddr : (void *)&iph->saddr;
	const void *dst = p->v6 ? (void *)&ip6h->daddr : (void *)&iph->daddr;
	const __be16 *ports = (const void *)(p->ip + p->l4);
	u8 kind = p->proto == IPPROTO_TCP ? PPE_MODEL_TCP :
		  p->proto == IPPROTO_UDP ? PPE_MODEL_UDP : PPE_MODEL_OTHER;
	u16 sport, dport;
	const __be32 *a;
	int i, host;

	sport = kind ? ntohs(ports[0]) : p->proto;
	dport = kind ? ntohs(ports[1]) : 0;
	if (swap) {
		swap(src, dst);
		if (kind)
			swap(sport, dport);
	}
	host = ppe_model_host_of(m, p, src);
	if (host < 0)
		return -1;

	a = dst;
	for (i = 0; i < m->ppe->tbl[PPE_TBL_FLOW_FLAT].count; i += 1 + p->v6) {
		struct ppe_flow6 e;
		struct ppe_flow4 e4;

		if (!(m->flow[i][0] & BIT(0)))
			continue;
		ppe_unpack_flow6(m->flow[i], &e);
		if (e.v6 != p->v6 || e.host != host || e.proto != kind)
			continue;
		if (p->v6) {
			if (e.sport == sport && e.dport == dport &&
			    e.daddr[0] == ntohl(a[3]) && e.daddr[1] == ntohl(a[2]) &&
			    e.daddr[2] == ntohl(a[1]) && e.daddr[3] == ntohl(a[0]))
				return i;
			continue;
		}
		ppe_unpack_flow4(m->flow[i], &e4);
		if (e4.sport == sport && e4.dport == dport && e4.daddr == ntohl(*a))
			return i;
	}

	return -1;
}

/* Count a frame. The caller holds the lock of the model. */
void ppe_model_flow_count(struct ppe_model *m, unsigned int flow,
			  unsigned int len)
{
	u32 *w = ppe_model_entry(m, PPE_TBL_FLOW_CNT, flow);
	u64 bytes = ((w[1] | (u64)w[2] << 32) + len) & PPE_FLOW_CNT_BYTES;

	w[0]++;
	w[1] = bytes;
	w[2] = bytes >> 32;
}

/*
 * Look for the flow of a packet whose headers are known. Returns its entry, -1 if there
 * is none, or -2 if the packet is not looked up.
 */
static int ppe_model_flow_look(struct ppe_model *m, const struct ppe_model_pkt *p, u32 ctrl)
{
	if (!p->l4 || p->len < p->l4 + 2 * sizeof(__be16) ||
	    !(*ppe_model_entry(m, PPE_TBL_FLOW_CTRL0, 0) & PPE_FLOW_ENABLE) ||
	    (p->fragment && ctrl & PPE_FLOW_SKIP_FRAGMENTS) ||
	    (ppe_model_pattern(m, p) >= 0 && ctrl & PPE_FLOW_SKIP_SPECIAL))
		return -2;

	/*
	 * Seen on an IPQ8074: a frame out of a session is looked up with source
	 * and destination exchanged, and the bit takes that back.
	 */
	return ppe_model_flow_of(m, p, p->session != !!(ctrl & PPE_FLOW_SWAP_KEY));
}

/**
 * ppe_model_l3_look() - what becomes of a frame that the router may route
 * @m: the model
 * @port: port it comes in at
 * @d: the frame
 * @len: its length
 * @hdr: length of the Ethernet header with its tags
 * @tagged: a tag is on it behind the rules of the entry
 * @f: has the domain, and is told of a flow
 *
 * The caller holds the model's lock.
 *
 * Return: PPE_CMD_FORWARD if a flow takes it, another PPE_CMD_* if that happens
 * to it, or a negative value if it goes on to the look-up of its address.
 */
int ppe_model_l3_look(struct ppe_model *m, unsigned int port, const u8 *d,
		      unsigned int len, unsigned int hdr, bool tagged,
		      struct ppe_model_fwd *f)
{
	__be16 type = *(const __be16 *)(d + hdr - 2);
	struct ppe_model_pkt p = { .ip = d + hdr, .len = len - hdr };
	u32 l3 = *ppe_model_entry(m, PPE_TBL_L3_VSI, f->vsi);
	unsigned int dir = PPE_MODEL_DIR_PLAIN, size;
	struct ppe_in_l3_if in, out;
	struct ppe_nexthop nh;
	struct ppe_flow4 e;
	int i, why, flow, miss;
	bool ours, ttl;
	u32 ctrl;

	if (!(l3 & PPE_L3_VSI_VALID))
		return -1;
	f->l3_if = FIELD_GET(PPE_L3_VSI_IF, l3);
	ppe_unpack_in_l3_if(ppe_model_entry(m, PPE_TBL_IN_L3_IF, f->l3_if), &in);

	if (type == htons(ETH_P_PPP_SES) && p.len > PPPOE_SES_HLEN) {
		const struct pppoe_hdr *ph = (const void *)p.ip;
		__be16 proto = *(const __be16 *)(ph + 1);

		i = ppe_model_session(m, port, d, ph, tagged);
		if (i < 0 || !in.pppoe)
			return -1;
		f->l3_if = FIELD_GET(PPE_PPPOE_L3_IF,
				     *ppe_model_entry(m, PPE_TBL_PPPOE_SESSION, i));
		ppe_unpack_in_l3_if(ppe_model_entry(m, PPE_TBL_IN_L3_IF, f->l3_if),
				    &in);
		type = proto == htons(PPP_IP) ? htons(ETH_P_IP) :
		       proto == htons(PPP_IPV6) ? htons(ETH_P_IPV6) : 0;
		p.session = true;
		p.ip += PPPOE_SES_HLEN;
		p.len = min_t(unsigned int, p.len - PPPOE_SES_HLEN,
			      max(ntohs(ph->length), 2) - 2);
		dir = PPE_MODEL_DIR_SESSION;
	}
	p.v6 = type == htons(ETH_P_IPV6);
	if ((!p.v6 && type != htons(ETH_P_IP)) || !(p.v6 ? in.route_v6 : in.route_v4))
		return -1;

	ours = ppe_model_for_router(m, d, in.macs);
	why = ppe_model_exception(m, &p, in.keep_ttl);
	ctrl = *ppe_model_entry(m, PPE_TBL_FLOW_CTRL1,
				p.proto == IPPROTO_TCP ? 0 :
				p.proto == IPPROTO_UDP ? 1 : 2) >>
	       (dir * PPE_FLOW_DIR_BITS);
	/*
	 * Seen on an IPQ8074: one that is only bridged has the number of the flow with its
	 * addresses and ports too, from whatever domain it is. It keeps its tags.
	 */
	if (!ours) {
		flow = ppe_model_flow_look(m, &p, ctrl);
		f->match = flow >= 0;
		f->flow = max(flow, 0);
		return -1;
	}

	/* Without a route a frame goes on, or to the host as it came. */
	i = FIELD_GET(PPE_ROUTE_MISS_CMD, *ppe_model_entry(m, PPE_TBL_L3_ROUTE_CTRL, 0));
	miss = i == PPE_CMD_FORWARD ? -1 : i;
	if (why >= 0 && *ppe_model_entry(m, PPE_TBL_L3_EXCEP_ROUTE, why) & BIT(0)) {
		i = *ppe_model_entry(m, PPE_TBL_L3_EXCEP_CMD, why);
		/*
		 * Seen on an IPQ8074: a packet for the router itself, which has no
		 * route in the switch, is dropped only with the bit for frames that
		 * are bridged as well. Where which one counts is not known.
		 */
		if (i == PPE_CMD_DROP &&
		    *ppe_model_entry(m, PPE_TBL_L3_EXCEP_L2, why) & BIT(0)) {
			ppe_model_entry(m, PPE_TBL_CODE_CNT, PPE_CODE_DROPS +
					(why + 1) * PPE_PORTS + port)[0]++;
			return i;
		}
		if (i == PPE_CMD_TO_CPU) {
			f->code = why + 1;
			return i;
		}
	}
	flow = ppe_model_flow_look(m, &p, ctrl);
	if (flow == -2)
		return miss;
	if (flow < 0)
		return FIELD_GET(PPE_FLOW_MISS_CMD, ctrl) == PPE_CMD_FORWARD ? miss :
		       FIELD_GET(PPE_FLOW_MISS_CMD, ctrl);
	f->match = true;
	f->flow = flow;

	ppe_unpack_flow4(m->flow[flow], &e);
	ppe_unpack_nexthop(ppe_model_entry(m, PPE_TBL_NEXTHOP, e.nexthop), &nh);
	ppe_unpack_in_l3_if(ppe_model_entry(m, PPE_TBL_IN_L3_IF, nh.l3_if), &out);
	size = p.v6 ? ntohs(((const struct ipv6hdr *)p.ip)->payload_len) +
		      sizeof(struct ipv6hdr) :
		      ntohs(((const struct iphdr *)p.ip)->tot_len);
	/* These exceptions are only for packets that have a flow. */
	if (why >= 0 && !(*ppe_model_entry(m, PPE_TBL_L3_EXCEP_CMD, why) == PPE_CMD_TO_CPU &&
			  *ppe_model_entry(m, PPE_TBL_L3_EXCEP_FLOW, why) & BIT(0)))
		why = -1;
	/*
	 * Seen on an IPQ8074: what is wrong with its headers comes first. Then it goes to the
	 * host if it is from another interface than the flow, which
	 * L3_ROUTE_CTRL.FLOW_SRC_IF_CHECK_CMD says. That is the default of the register in
	 * qca-ssdk's hppe_ip_reg.h, and the driver leaves it. The TTL and the size are last.
	 */
	ttl = why == 12 || why == 26;
	if (ttl)
		why = PPE_MODEL_CODE_TTL - 1;
	if ((why < 0 || ttl) && e.src_if_valid && e.src_if != f->l3_if)
		why = PPE_MODEL_CODE_FLOW_IF - 1;
	if (why < 0 && size > in.mru)
		why = PPE_MODEL_CODE_MRU - 1;
	if (why < 0 && size > out.mtu)
		why = (!p.v6 && ((const struct iphdr *)p.ip)->frag_off & htons(IP_DF) ?
		       PPE_MODEL_CODE_MTU_DF : PPE_MODEL_CODE_MTU) - 1;
	if (why >= 0) {
		f->code = why + 1;
		f->hit = true;
		return PPE_CMD_TO_CPU;
	}
	if (e.deaccel || e.copy_cpu || e.service)
		ppe_model_bad(m, "a flow with a field that the model does not know");

	ppe_model_flow_count(m, flow, len);
	f->routed = true;
	f->ip = p.ip - d;
	f->ip_len = p.len;

	return PPE_CMD_FORWARD;
}

/**
 * ppe_model_hop_tags() - the tags that a packet for the host has from its flow
 * @m: the model
 * @flow: the entry
 * @t: the tags it had, and gets
 *
 * Seen on an IPQ8074: a packet that hits a flow, but goes to the host for an
 * exception, has the tags of the flow's next hop by then. Its addresses and ports
 * are the old ones. Assumed: so is the priority of the C-tag, and a PPPoE header.
 */
void ppe_model_hop_tags(struct ppe_model *m, unsigned int flow,
			struct ppe_model_tags *t)
{
	struct ppe_nexthop nh;
	struct ppe_flow4 e;

	ppe_unpack_flow4(m->flow[flow], &e);
	ppe_unpack_nexthop(ppe_model_entry(m, PPE_TBL_NEXTHOP, e.nexthop), &nh);
	t->s = nh.s_fmt;
	t->s_tci = nh.s_vid;
	t->c_tci = nh.c_vid | (t->c ? t->c_tci & ~VLAN_VID_MASK : 0);
	t->c = nh.c_fmt;
}

static void ppe_model_nat_l4(u8 proto, void *l4, __be32 from, __be32 to,
			     __be16 *port, __be16 new_port)
{
	__sum16 *sum;

	switch (proto) {
	case IPPROTO_TCP:
		sum = &((struct tcphdr *)l4)->check;
		break;
	case IPPROTO_UDP:
		sum = &((struct udphdr *)l4)->check;
		/* It has none, and needs none. */
		if (!*sum)
			sum = NULL;
		break;
	default:
		return;
	}
	if (sum) {
		csum_replace4(sum, from, to);
		csum_replace2(sum, *port, new_port);
		if (!*sum && proto == IPPROTO_UDP)
			*sum = CSUM_MANGLED_0;
	}
	*port = new_port;
}

static void ppe_model_nat(struct ppe_model *m, const struct ppe_flow4 *e,
			  const struct ppe_nexthop *nh, struct iphdr *iph)
{
	__be16 *ports = (void *)iph + iph->ihl * 4;
	bool snat = e->fwd == PPE_MODEL_SNAT;
	__be32 *addr = snat ? &iph->saddr : &iph->daddr;
	__be32 to = htonl(snat ? *ppe_model_entry(m, PPE_TBL_PUB_IP, nh->pub_ip) :
				 nh->dnat_ip);

	ppe_model_nat_l4(iph->protocol, ports, *addr, to, &ports[!snat],
			 htons(e->new_port));
	csum_replace4(&iph->check, *addr, to);
	*addr = to;
}

/**
 * ppe_model_l3_send() - the frame that a flow makes of another one
 * @m: the model
 * @d: the frame as it came in
 * @f: what ppe_model_l3_look() found
 * @port: is set to the port it leaves by, or to a number that stands for one
 * @prio: is set to its priority
 * @hash: is set to a number that is the same for all packets of its flow
 *
 * The caller holds the model's lock.
 *
 * Return: the frame, or NULL.
 */
struct sk_buff *ppe_model_l3_send(struct ppe_model *m, const u8 *d,
				  const struct ppe_model_fwd *f,
				  unsigned int *port, unsigned int *prio,
				  unsigned int *hash)
{
	const u8 *ip = d + f->ip;
	struct ppe_eg_l3_if eg;
	struct ppe_in_l3_if in;
	struct ppe_nexthop nh;
	struct ppe_flow4 e;
	struct sk_buff *skb;
	bool v6, tag, stag;
	u32 row;
	u8 *h;

	ppe_unpack_flow4(m->flow[f->flow], &e);
	ppe_unpack_nexthop(ppe_model_entry(m, PPE_TBL_NEXTHOP, e.nexthop), &nh);
	ppe_unpack_eg_l3_if(ppe_model_entry(m, PPE_TBL_EG_L3_IF, nh.l3_if), &eg);
	/* TTL_DEC_BYPASS of the interface that it came in by. Assumed */
	ppe_unpack_in_l3_if(ppe_model_entry(m, PPE_TBL_IN_L3_IF, f->l3_if), &in);
	v6 = e.v6;
	if (!nh.to_port || nh.ip_to_me ||
	    (nh.port >= 34 && nh.port < 64) ||
	    (nh.port >= PPE_PORTS && nh.port < 32) || !e.fwd ||
	    e.fwd > PPE_MODEL_ROUTE || (v6 && e.fwd != PPE_MODEL_ROUTE)) {
		ppe_model_bad(m, "a next hop that the model does not know");
		return NULL;
	}

	skb = alloc_skb(ETH_HLEN + 2 * VLAN_HLEN + PPPOE_SES_HLEN +
			max(f->ip_len, ETH_ZLEN), GFP_ATOMIC);
	if (!skb)
		return NULL;
	h = skb_put(skb, 2 * ETH_ALEN);
	u64_to_ether_addr(nh.mac, h);
	u64_to_ether_addr(eg.mac, h + ETH_ALEN);

	*port = nh.port < PPE_PORTS || nh.port >= 64 ? nh.port :
		ppe_model_member(m, nh.port - 32, d, f->ip + f->ip_len);
	/*
	 * Seen on an IPQ8074 for the ports from 64 on, which have the row of the
	 * host's: the tag of the next hop is lost on the way out if the row says
	 * untouched, and leaves with unmodified. Assumed for the others, and for
	 * an S-tag, which only a port of the core sends.
	 */
	row = *ppe_model_entry(m, PPE_TBL_PORT_EG_VLAN,
			       *port < PPE_PORTS ? *port : 0);
	stag = nh.s_fmt && row & BIT(0) &&
	       FIELD_GET(PPE_EG_VLAN_STAG, row) == PPE_EG_TAG_UNMODIFIED;
	if (stag)
		put_unaligned_be32(ETH_P_8021AD << 16 | nh.s_vid,
				   skb_put(skb, VLAN_HLEN));
	switch (FIELD_GET(PPE_EG_VLAN_CTAG, row)) {
	case PPE_EG_TAG_UNMODIFIED:
		tag = nh.c_fmt;
		break;
	case PPE_EG_TAG_TAGGED:
		tag = true;
		break;
	default:
		tag = false;
		break;
	}
	if (tag)
		put_unaligned_be32(ETH_P_8021Q << 16 | nh.c_vid,
				   skb_put(skb, VLAN_HLEN));
	if (eg.pppoe) {
		struct pppoe_hdr *ph;

		put_unaligned_be16(ETH_P_PPP_SES, skb_put(skb, 2));
		ph = skb_put_zero(skb, sizeof(*ph));
		ph->ver = 1;
		ph->type = 1;
		ph->sid = htons(eg.session);
		ph->length = htons(f->ip_len + 2);
		put_unaligned_be16(v6 ? PPP_IPV6 : PPP_IP, skb_put(skb, 2));
	} else {
		put_unaligned_be16(v6 ? ETH_P_IPV6 : ETH_P_IP, skb_put(skb, 2));
	}

	h = skb_put_data(skb, ip, f->ip_len);
	ppe_model_acl_mark(f, h, v6 ? htons(ETH_P_IPV6) : htons(ETH_P_IP));
	*prio = ppe_model_prio(m, f, h);
	*hash = jhash_1word(f->flow, 0) % 256;
	if (v6) {
		((struct ipv6hdr *)h)->hop_limit -= !in.keep_ttl;
	} else {
		if (!in.keep_ttl)
			ip_decrease_ttl((struct iphdr *)h);
		if (e.fwd != PPE_MODEL_ROUTE)
			ppe_model_nat(m, &e, &nh, (struct iphdr *)h);
	}

	return skb;
}
