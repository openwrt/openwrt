// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * The network a user builds on the switch's ports, for tests: bridges, bonds
 * and VLAN interfaces, configured over netlink like by hand. The same frames
 * then go into the kernel's own bridge and into the switch, and have to come out
 * at the same places with the same bytes.
 */

#include <linux/crc32.h>
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/net.h>
#include <linux/rtnetlink.h>
#include <linux/soc/qcom/ppe.h>
#include <linux/tc_act/tc_mirred.h>
#include <net/addrconf.h>
#include <net/bonding.h>
#include <net/netdev_lock.h>
#include <net/netlink.h>
#include <net/pkt_sched.h>
#include <net/rtnetlink.h>
#include <net/sock.h>

#include <net/switchdev.h>

#include "ppe_test_net.h"

/* Requests */

/* NULL without memory, which the functions below pass on */
struct sk_buff *ppe_test_req(struct ppe_test_net *n, int type, int flags,
			     const void *hdr, int len)
{
	struct sk_buff *skb = nlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	struct nlmsghdr *nlh;

	if (!skb)
		return NULL;
	nlh = nlmsg_put(skb, 0, ++n->seq, type, len, NLM_F_REQUEST | flags);
	KUNIT_ASSERT_NOT_NULL(n->test, nlh);
	memcpy(nlmsg_data(nlh), hdr, len);

	return skb;
}

static void ppe_test_req_attrs(struct ppe_test_net *n, struct sk_buff *skb,
			       const struct ppe_test_attr *attr,
			       unsigned int num)
{
	for (; skb && num--; attr++) {
		__le64 val = cpu_to_le64(attr->val);

		KUNIT_ASSERT_EQ(n->test, nla_put(skb, attr->type, attr->len, &val),
				0);
	}
}

/* The address makes the kernel ask for this task's rights and no others. */
static int ppe_test_req_send(struct ppe_test_net *n, struct sk_buff *skb)
{
	struct sockaddr_nl to = { .nl_family = AF_NETLINK };
	struct msghdr msg = { .msg_name = &to, .msg_namelen = sizeof(to) };
	struct kvec vec;
	int ret;

	if (!skb)
		return -ENOBUFS;
	vec = (struct kvec) { skb->data, skb->len };
	nlmsg_end(skb, nlmsg_hdr(skb));
	ret = kernel_sendmsg(n->sock, &msg, &vec, 1, skb->len);
	nlmsg_free(skb);

	return min(ret, 0);
}

static void ppe_test_req_why(struct ppe_test_net *n, const struct nlmsghdr *nlh)
{
	const struct nlattr *msg;

	n->why[0] = '\0';
	if (!(nlh->nlmsg_flags & NLM_F_ACK_TLVS))
		return;
	msg = nlmsg_find_attr(nlh, sizeof(struct nlmsgerr), NLMSGERR_ATTR_MSG);
	if (msg)
		nla_strscpy(n->why, msg, sizeof(n->why));
}

/*
 * Send a request, and have @seen look at what comes. Returns the kernel's answer,
 * -ENOBUFS if the request was not made or -EAGAIN if there was no memory for one.
 */
int ppe_test_ask_for(struct ppe_test_net *n, struct sk_buff *skb,
		     void (*seen)(void *to, const struct nlmsghdr *nlh), void *to)
{
	struct kvec vec = { n->answer, NLMSG_GOODSIZE };
	const struct nlmsgerr *err;
	struct msghdr msg = {};
	struct nlmsghdr *nlh;
	int ret;

	if (skb)
		nlmsg_hdr(skb)->nlmsg_flags |= NLM_F_ACK;
	ret = ppe_test_req_send(n, skb);
	if (ret)
		return ret;
	do {
		ret = kernel_recvmsg(n->sock, &msg, &vec, 1, NLMSG_GOODSIZE,
				     MSG_DONTWAIT);
		if (ret < 0)
			return -EAGAIN;
		KUNIT_ASSERT_GE(n->test, ret, (int)NLMSG_HDRLEN);
		/* A dump has several messages in one. */
		for (nlh = (void *)n->answer; nlmsg_ok(nlh, ret); nlh = nlmsg_next(nlh, &ret)) {
			if (nlh->nlmsg_type == NLMSG_ERROR && nlh->nlmsg_seq == n->seq)
				break;
			if (seen && nlh->nlmsg_type >= NLMSG_MIN_TYPE)
				seen(to, nlh);
		}
	} while (!nlmsg_ok(nlh, ret));
	err = nlmsg_data(nlh);
	ret = err->error;
	ppe_test_req_why(n, nlh);

	return ret;
}

static int ppe_test_ask(struct ppe_test_net *n, struct sk_buff *skb)
{
	return ppe_test_ask_for(n, skb, NULL, NULL);
}

/*
 * The same for what can take the last member out of a group. Until the next tick of this
 * core the bridge sends to nobody then, where the switch sends to all already.
 */
static int ppe_test_ask_leave(struct ppe_test_net *n, struct sk_buff *skb)
{
	int ret;

	migrate_disable();
	ret = ppe_test_ask(n, skb);
	schedule_timeout_uninterruptible(2);
	migrate_enable();

	return ret;
}

/**
 * ppe_test_addr() - give a device an address, or take it away
 * @n: the network
 * @dev: the device
 * @v6: it is an IPv6 address
 * @ip: the address, in a network of 24 or 64 bits
 * @add: give it
 *
 * Return: the kernel's answer.
 */
int ppe_test_addr(struct ppe_test_net *n, const struct net_device *dev, bool v6,
		  const union nf_inet_addr *ip, bool add)
{
	bool local = v6 && ipv6_addr_type(&ip->in6) & IPV6_ADDR_LINKLOCAL;
	struct ifaddrmsg ifa = {
		.ifa_family = v6 ? AF_INET6 : AF_INET,
		.ifa_prefixlen = v6 ? 64 : 24,
		.ifa_flags = (v6 ? IFA_F_NODAD : 0) | IFA_F_PERMANENT,
		.ifa_scope = local ? RT_SCOPE_LINK : RT_SCOPE_UNIVERSE,
		.ifa_index = dev->ifindex,
	};
	struct inet6_dev *idev;
	struct sk_buff *skb;

	rtnl_lock();
	idev = v6 ? __in6_dev_get(dev) : NULL;
	if (idev) {
		/* It has no others, which would come at some time later. */
		WRITE_ONCE(idev->cnf.addr_gen_mode, IN6_ADDR_GEN_MODE_NONE);
		WRITE_ONCE(idev->cnf.disable_ipv6, 0);
	}
	rtnl_unlock();
	skb = ppe_test_req(n, add ? RTM_NEWADDR : RTM_DELADDR,
			   add ? NLM_F_CREATE | NLM_F_EXCL : 0, &ifa, sizeof(ifa));
	KUNIT_ASSERT_EQ(n->test, nla_put(skb, IFA_LOCAL, v6 ? 16 : 4, ip), 0);

	return ppe_test_ask(n, skb);
}

/* An address to ask for groups of IPv6 with */
int ppe_test_addr6(struct ppe_test_net *n, const struct net_device *dev, u8 last)
{
	const union nf_inet_addr ip = {
		.in6.s6_addr = { 0xfe, 0x80, [15] = last },
	};

	return ppe_test_addr(n, dev, true, &ip, true);
}

/* Tell the kernel for good who has an address. */
int ppe_test_neigh(struct ppe_test_net *n, const struct net_device *dev, bool v6,
		   const union nf_inet_addr *ip, const u8 *mac)
{
	struct ndmsg ndm = {
		.ndm_family = v6 ? AF_INET6 : AF_INET,
		.ndm_ifindex = dev->ifindex,
		.ndm_state = NUD_PERMANENT,
	};
	struct sk_buff *skb = ppe_test_req(n, RTM_NEWNEIGH,
					   NLM_F_CREATE | NLM_F_REPLACE, &ndm,
					   sizeof(ndm));

	KUNIT_ASSERT_EQ(n->test, nla_put(skb, NDA_DST, v6 ? 16 : 4, ip), 0);
	KUNIT_ASSERT_EQ(n->test, nla_put(skb, NDA_LLADDR, ETH_ALEN, mac), 0);

	return ppe_test_ask(n, skb);
}

/* Add a device of a kind, which the test then knows by its slot. */
int ppe_test_link_add(struct ppe_test_net *n, unsigned int slot,
		      const char *kind, const struct ppe_test_attr *attr,
		      unsigned int num, const struct net_device *lower)
{
	struct ifinfomsg ifm = { .ifi_family = AF_UNSPEC };
	struct nlattr *info, *data;
	struct sk_buff *skb;
	char name[IFNAMSIZ];
	int ret;

	skb = ppe_test_req(n, RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL, &ifm,
			   sizeof(ifm));
	snprintf(name, sizeof(name), "ppe-net%u", slot);
	KUNIT_ASSERT_EQ(n->test, nla_put_string(skb, IFLA_IFNAME, name), 0);
	if (lower)
		KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, IFLA_LINK,
						     lower->ifindex), 0);
	info = nla_nest_start(skb, IFLA_LINKINFO);
	KUNIT_ASSERT_EQ(n->test, nla_put_string(skb, IFLA_INFO_KIND, kind), 0);
	data = nla_nest_start(skb, IFLA_INFO_DATA);
	ppe_test_req_attrs(n, skb, attr, num);
	nla_nest_end(skb, data);
	nla_nest_end(skb, info);
	ret = ppe_test_ask(n, skb);
	if (ret)
		return ret;

	n->dev[slot] = dev_get_by_name(&init_net, name);
	KUNIT_ASSERT_NOT_NULL(n->test, n->dev[slot]);
	rtnl_lock();
	ppe_test_quiet(n->dev[slot]);
	rtnl_unlock();
	dev_put(n->dev[slot]);

	return ppe_test_updown(n, n->dev[slot], true);
}

static int ppe_test_link_req(struct ppe_test_net *n, int type, int ifindex)
{
	struct ifinfomsg ifm = { .ifi_family = AF_UNSPEC, .ifi_index = ifindex };

	return ppe_test_ask_leave(n, ppe_test_req(n, type, 0, &ifm, sizeof(ifm)));
}

void ppe_test_link_del(struct ppe_test_net *n, unsigned int slot)
{
	int ifindex = n->dev[slot]->ifindex;

	WRITE_ONCE(n->dev[slot], NULL);
	synchronize_net();
	KUNIT_EXPECT_EQ(n->test, ppe_test_link_req(n, RTM_DELLINK, ifindex), 0);
}

/* Change options of a device's kind. */
int ppe_test_link_set(struct ppe_test_net *n, const struct net_device *dev,
		      const char *kind, const struct ppe_test_attr *attr,
		      unsigned int num)
{
	struct ifinfomsg ifm = { .ifi_index = dev->ifindex };
	struct nlattr *info, *data;
	struct sk_buff *skb;

	skb = ppe_test_req(n, RTM_NEWLINK, 0, &ifm, sizeof(ifm));
	info = nla_nest_start(skb, IFLA_LINKINFO);
	KUNIT_ASSERT_EQ(n->test, nla_put_string(skb, IFLA_INFO_KIND, kind), 0);
	data = nla_nest_start(skb, IFLA_INFO_DATA);
	ppe_test_req_attrs(n, skb, attr, num);
	nla_nest_end(skb, data);
	nla_nest_end(skb, info);

	return ppe_test_ask(n, skb);
}

/* Put a device into a bridge or bond, or with NULL take it out. */
int ppe_test_master(struct ppe_test_net *n, const struct net_device *dev,
		    const struct net_device *master)
{
	struct ifinfomsg ifm = { .ifi_index = dev->ifindex };
	struct sk_buff *skb = ppe_test_req(n, RTM_NEWLINK, 0, &ifm, sizeof(ifm));

	KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, IFLA_MASTER,
					     master ? master->ifindex : 0), 0);

	return master ? ppe_test_ask(n, skb) : ppe_test_ask_leave(n, skb);
}

int ppe_test_updown(struct ppe_test_net *n, const struct net_device *dev,
		    bool up)
{
	struct ifinfomsg ifm = {
		.ifi_index = dev->ifindex,
		.ifi_flags = up ? IFF_UP : 0,
		.ifi_change = IFF_UP,
	};
	struct sk_buff *skb = ppe_test_req(n, RTM_NEWLINK, 0, &ifm, sizeof(ifm));

	return up ? ppe_test_ask(n, skb) : ppe_test_ask_leave(n, skb);
}

/* Set an option of a bridge's port. */
int ppe_test_brport(struct ppe_test_net *n, const struct net_device *dev,
		    u16 attr, u8 val)
{
	struct ifinfomsg ifm = {
		.ifi_family = AF_BRIDGE,
		.ifi_index = dev->ifindex,
	};
	struct sk_buff *skb = ppe_test_req(n, RTM_SETLINK, 0, &ifm, sizeof(ifm));
	struct nlattr *info = nla_nest_start(skb, IFLA_PROTINFO | NLA_F_NESTED);

	KUNIT_ASSERT_EQ(n->test, nla_put_u8(skb, attr, val), 0);
	nla_nest_end(skb, info);

	return ppe_test_ask(n, skb);
}

/* Put a port or the bridge itself into a VLAN or, with @flags < 0, out of it. */
int ppe_test_vlan(struct ppe_test_net *n, const struct net_device *dev, u16 vid,
		  int flags)
{
	struct bridge_vlan_info info = {
		.vid = vid,
		.flags = flags < 0 ? 0 : flags,
	};
	bool self = netif_is_bridge_master(dev);
	struct ifinfomsg ifm = {
		.ifi_family = AF_BRIDGE,
		.ifi_index = dev->ifindex,
	};
	struct sk_buff *skb;
	struct nlattr *spec;

	if (self)
		info.flags |= BRIDGE_VLAN_INFO_BRENTRY;
	skb = ppe_test_req(n, flags < 0 ? RTM_DELLINK : RTM_SETLINK, 0, &ifm,
			   sizeof(ifm));
	spec = nla_nest_start(skb, IFLA_AF_SPEC);
	KUNIT_ASSERT_EQ(n->test, nla_put_u16(skb, IFLA_BRIDGE_FLAGS,
					     self ? BRIDGE_FLAGS_SELF :
						    BRIDGE_FLAGS_MASTER), 0);
	KUNIT_ASSERT_EQ(n->test, nla_put(skb, IFLA_BRIDGE_VLAN_INFO,
					 sizeof(info), &info), 0);
	nla_nest_end(skb, spec);

	return ppe_test_ask(n, skb);
}

/* Enter an address behind a port, in state NUD_*, or with -1 take it away. */
int ppe_test_fdb(struct ppe_test_net *n, const struct net_device *dev,
		 const u8 *mac, u16 vid, int state)
{
	bool self = netif_is_bridge_master(dev);
	struct ndmsg ndm = {
		.ndm_family = AF_BRIDGE,
		.ndm_ifindex = dev->ifindex,
		.ndm_state = state < 0 ? 0 : state,
		.ndm_flags = self ? NTF_SELF : NTF_MASTER,
	};
	struct sk_buff *skb;

	skb = ppe_test_req(n, state < 0 ? RTM_DELNEIGH : RTM_NEWNEIGH,
			   state < 0 ? 0 : NLM_F_CREATE | NLM_F_REPLACE, &ndm,
			   sizeof(ndm));
	KUNIT_ASSERT_EQ(n->test, nla_put(skb, NDA_LLADDR, ETH_ALEN, mac), 0);
	if (vid)
		KUNIT_ASSERT_EQ(n->test, nla_put_u16(skb, NDA_VLAN, vid), 0);

	return ppe_test_ask(n, skb);
}

static int ppe_test_mdb_req(struct ppe_test_net *n, const struct br_port_msg *bpm,
			    const struct br_mdb_entry *e, bool add)
{
	struct sk_buff *skb;

	skb = ppe_test_req(n, add ? RTM_NEWMDB : RTM_DELMDB,
			   add ? NLM_F_CREATE | NLM_F_REPLACE : 0, bpm,
			   sizeof(*bpm));
	KUNIT_ASSERT_EQ(n->test, nla_put(skb, MDBA_SET_ENTRY, sizeof(*e), e), 0);

	return add ? ppe_test_ask(n, skb) : ppe_test_ask_leave(n, skb);
}

/*
 * Have a port, or the bridge itself, join a group: an address of the MAC layer
 * or, without one, of IPv4. @state is MDB_* or, to leave, -1.
 */
int ppe_test_mdb(struct ppe_test_net *n, const struct net_device *br,
		 const struct net_device *dev, const u8 *mac, __be32 ip, u16 vid,
		 int state)
{
	struct br_port_msg bpm = { .family = AF_BRIDGE, .ifindex = br->ifindex };
	struct br_mdb_entry e = {
		.ifindex = dev->ifindex,
		.state = state < 0 ? MDB_PERMANENT : state,
		.vid = vid,
	};

	if (mac) {
		ether_addr_copy(e.addr.u.mac_addr, mac);
	} else {
		e.addr.proto = htons(ETH_P_IP);
		e.addr.u.ip4 = ip;
	}

	return ppe_test_mdb_req(n, &bpm, &e, state >= 0);
}

int ppe_test_mdb6(struct ppe_test_net *n, const struct net_device *br,
		  const struct net_device *dev, const struct in6_addr *ip,
		  u16 vid, int state)
{
	struct br_port_msg bpm = { .family = AF_BRIDGE, .ifindex = br->ifindex };
	struct br_mdb_entry e = {
		.ifindex = dev->ifindex,
		.state = state < 0 ? MDB_PERMANENT : state,
		.vid = vid,
		.addr.proto = htons(ETH_P_IPV6),
		.addr.u.ip6 = *ip,
	};

	return ppe_test_mdb_req(n, &bpm, &e, state >= 0);
}

/* Have the kernel list the groups of all bridges. Returns how many there are. */
int ppe_test_mdb_dump(struct ppe_test_net *n, struct br_mdb_entry *e,
		      int *bridge, unsigned int max)
{
	struct br_port_msg bpm = { .family = AF_BRIDGE };
	void *buf = kunit_kmalloc(n->test, NLMSG_GOODSIZE, GFP_KERNEL);
	const struct nlattr *mdb, *entry, *info;
	int ret, r1, r2, num = 0;
	struct msghdr msg = {};

	KUNIT_ASSERT_NOT_NULL(n->test, buf);
	KUNIT_ASSERT_EQ(n->test, ppe_test_req_send(n, ppe_test_req(n, RTM_GETMDB, NLM_F_DUMP,
								   &bpm, sizeof(bpm))), 0);
	for (;;) {
		struct kvec vec = { buf, NLMSG_GOODSIZE };
		struct nlmsghdr *nlh = buf;

		ret = kernel_recvmsg(n->sock, &msg, &vec, 1, NLMSG_GOODSIZE,
				     MSG_DONTWAIT);
		KUNIT_ASSERT_GT(n->test, ret, 0);
		for (; nlmsg_ok(nlh, ret); nlh = nlmsg_next(nlh, &ret)) {
			const struct br_port_msg *m = nlmsg_data(nlh);

			if (nlh->nlmsg_type == NLMSG_DONE) {
				kunit_kfree(n->test, buf);
				return num;
			}
			/* The answer has the type of the question. */
			KUNIT_ASSERT_EQ(n->test, nlh->nlmsg_type, RTM_GETMDB);
			mdb = nlmsg_find_attr(nlh, sizeof(*m), MDBA_MDB);
			if (!mdb)
				continue;
			nla_for_each_nested(entry, mdb, r1)
				nla_for_each_nested(info, entry, r2) {
					KUNIT_ASSERT_LT(n->test, num, max);
					bridge[num] = m->ifindex;
					e[num++] = *(const struct br_mdb_entry *)
						   nla_data(info);
				}
		}
	}
}

/* Have the kernel list the addresses of a port. */
int ppe_test_fdb_dump(struct ppe_test_net *n, const struct net_device *dev,
		      void (*seen)(void *data, const u8 *mac, u16 vid,
				   u16 state), void *data)
{
	struct ndmsg ndm = { .ndm_family = AF_BRIDGE, .ndm_ifindex = dev->ifindex };
	void *buf = kunit_kmalloc(n->test, NLMSG_GOODSIZE, GFP_KERNEL);
	struct msghdr msg = {};
	int ret, num = 0;

	KUNIT_ASSERT_NOT_NULL(n->test, buf);
	KUNIT_ASSERT_EQ(n->test, ppe_test_req_send(n, ppe_test_req(n, RTM_GETNEIGH, NLM_F_DUMP,
								   &ndm, sizeof(ndm))), 0);
	for (;;) {
		struct kvec vec = { buf, NLMSG_GOODSIZE };
		struct nlmsghdr *nlh = buf;

		ret = kernel_recvmsg(n->sock, &msg, &vec, 1, NLMSG_GOODSIZE,
				     MSG_DONTWAIT);
		KUNIT_ASSERT_GT(n->test, ret, 0);
		for (; nlmsg_ok(nlh, ret); nlh = nlmsg_next(nlh, &ret)) {
			const struct ndmsg *m = nlmsg_data(nlh);
			const struct nlattr *mac, *vid;

			if (nlh->nlmsg_type == NLMSG_DONE) {
				kunit_kfree(n->test, buf);
				return num;
			}
			KUNIT_ASSERT_EQ(n->test, nlh->nlmsg_type, RTM_NEWNEIGH);
			if (!(m->ndm_flags & NTF_SELF) ||
			    m->ndm_ifindex != dev->ifindex)
				continue;
			mac = nlmsg_find_attr(nlh, sizeof(*m), NDA_LLADDR);
			vid = nlmsg_find_attr(nlh, sizeof(*m), NDA_VLAN);
			KUNIT_ASSERT_NOT_NULL(n->test, mac);
			seen(data, nla_data(mac), vid ? nla_get_u16(vid) : 0,
			     m->ndm_state);
			num++;
		}
	}
}

/* Frames */

/**
 * ppe_test_number() - find the number in a frame
 * @d: the frame
 * @len: its length
 *
 * Return: the number of a test's frame, or -1 for one of the kernel's own.
 */
int ppe_test_number(const u8 *d, unsigned int len)
{
	unsigned int at;

	/* It is behind the headers, whatever they are. */
	for (at = ETH_HLEN; at + 4 <= len; at += 2)
		if (*(const __be16 *)(d + at) == htons(PPE_TEST_MAGIC))
			return ntohs(*(const __be16 *)(d + at + 2));

	return -1;
}

/* A sum over a frame as it is on the wire. A tag can be beside it. */
static u32 ppe_test_sum(const struct sk_buff *skb, const u8 *d, unsigned int len)
{
	u32 sum = crc32_le(0, d, 2 * ETH_ALEN);

	if (skb_vlan_tag_present(skb)) {
		__be16 tag[2] = {
			skb->vlan_proto, htons(skb_vlan_tag_get(skb)),
		};

		sum = crc32_le(sum, (const u8 *)tag, sizeof(tag));
	}

	return crc32_le(sum, d + 2 * ETH_ALEN, len - 2 * ETH_ALEN);
}

static void ppe_test_note(struct ppe_test_net *n, struct sk_buff *skb, bool up)
{
	unsigned int len = skb->len + skb->data - skb_mac_header(skb), i;
	const u8 *d = skb_mac_header(skb);
	struct ppe_test_places *p;
	int id;

	if (skb_is_nonlinear(skb))
		return;
	id = ppe_test_number(d, len);
	if (id < 0 || id >= n->num)
		return;

	p = &n->seen[READ_ONCE(n->run)][id];
	for (i = 0; i < PPE_TEST_DEVS; i++)
		if (READ_ONCE(n->dev[i]) == skb->dev) {
			p->dev[i].n++;
			p->dev[i].sum += ppe_test_sum(skb, d, len);
		}
	for (i = 1; up && i < PPE_PORTS; i++)
		if (n->hw->ppe->ports[i] == skb->dev) {
			p->up[i].n++;
			p->up[i].sum += ppe_test_sum(skb, d, len);
		}
}

static int ppe_test_up_rcv(struct sk_buff *skb, struct net_device *dev,
			   struct packet_type *pt, struct net_device *orig)
{
	ppe_test_note(pt->af_packet_priv, skb, true);
	consume_skb(skb);

	return NET_RX_SUCCESS;
}

static rx_handler_result_t ppe_test_catch_rcv(struct sk_buff **pskb)
{
	struct sk_buff *skb = *pskb;

	ppe_test_note(rcu_dereference(skb->dev->rx_handler_data), skb, true);
	consume_skb(skb);

	return RX_HANDLER_CONSUMED;
}

/**
 * ppe_test_catch() - take all that a device hands to the stack
 * @n: the network
 * @dev: the device, which has nothing on top but for VLAN interfaces
 * @on: begin with that, or end it
 *
 * Unlike others this sees the tags and frames of all protocols, and what tc has done.
 *
 * Return: 0 or an error.
 */
int ppe_test_catch(struct ppe_test_net *n, struct net_device *dev, bool on)
{
	int ret = 0;

	rtnl_lock();
	if (on)
		ret = netdev_rx_handler_register(dev, ppe_test_catch_rcv, n);
	else
		netdev_rx_handler_unregister(dev);
	rtnl_unlock();

	return ret;
}

static int ppe_test_tap_rcv(struct sk_buff *skb, struct net_device *dev,
			    struct packet_type *pt, struct net_device *orig)
{
	if (skb->pkt_type == PACKET_OUTGOING &&
	    !netif_is_bridge_master(dev) && !netif_is_lag_master(dev) &&
	    !is_vlan_dev(dev))
		ppe_test_note(container_of(pt, struct ppe_test_net, tap), skb,
			      false);
	consume_skb(skb);

	return NET_RX_SUCCESS;
}

/* The port that stands for a port: of a bond, its first one */
static unsigned int ppe_test_place(struct ppe_test_net *n, unsigned int port)
{
	struct net_device *dev = n->hw->ppe->ports[port], *bond;
	unsigned int i;

	guard(rcu)();

	if (!netif_is_lag_port(dev))
		return port;
	bond = netdev_master_upper_dev_get_rcu(dev);
	for (i = 1; i < PPE_PORTS; i++)
		if (n->hw->ppe->ports[i] &&
		    netdev_master_upper_dev_get_rcu(n->hw->ppe->ports[i]) == bond)
			return i;

	return port;
}

static void ppe_test_wire(struct ppe_test_net *n)
{
	struct sk_buff_head all;
	struct sk_buff *skb;

	ppe_model_copies_run(n->hw->m);
	__skb_queue_head_init(&all);
	scoped_guard(spinlock_irqsave, &n->hw->m->lock)
		skb_queue_splice_init(&n->hw->m->edma.out, &all);

	while ((skb = __skb_dequeue(&all))) {
		unsigned int port = PPE_MODEL_CB(skb)->port;
		int id = ppe_test_number(skb->data, skb->len);

		/* What an interface of another device got has been noted there. */
		if (port && id >= 0 && id < n->num) {
			port = ppe_test_place(n, port);
			n->seen[n->run][id].wire[port].n++;
			n->seen[n->run][id].wire[port].sum +=
				crc32_le(0, skb->data, skb->len);
		}
		kfree_skb(skb);
	}
}

/* Nothing is on its way any more: no event, no frame. */
void ppe_test_settled(struct ppe_test_net *n)
{
	rtnl_lock();
	switchdev_deferred_process();
	rtnl_unlock();
	flush_delayed_work(&n->hw->ppe->l2->poll);
	flush_work(&n->hw->ppe->l2->work);
	ppe_test_hw_sync(n->hw);
	synchronize_net();
}

static void ppe_test_inject(struct ppe_test_net *n, unsigned int run,
			    struct ppe_test_sent *s)
{
	struct ppe_model_fwd f = {};
	struct sk_buff *skb;

	if (run && s->port) {
		KUNIT_ASSERT_TRUE_MSG(n->test,
				      ppe_test_wait(ppe_model_l2_rx(n->hw->m,
								    s->port,
								    s->data,
								    s->len,
								    PPE_HOST_RXDESC(0),
								    &f)),
				      "no room for %s", s->what);
		s->host = f.host;
		return;
	}

	skb = netdev_alloc_skb(s->port ? n->hw->ppe->ports[s->port] :
				n->dev[PPE_TEST_FOREIGN], s->len + NET_IP_ALIGN);
	KUNIT_ASSERT_NOT_NULL(n->test, skb);
	skb_reserve(skb, NET_IP_ALIGN);
	skb_put_data(skb, s->data, s->len);
	skb->protocol = eth_type_trans(skb, skb->dev);
	local_bh_disable();
	netif_receive_skb(skb);
	local_bh_enable();
}

/**
 * ppe_test_flood() - send all frames and note where they come out
 * @n: the network
 * @run: 0 to have the kernel forward them, 1 for the switch
 */
void ppe_test_flood(struct ppe_test_net *n, unsigned int run)
{
	unsigned int i;

	ppe_test_settled(n);
	ppe_test_wire(n);
	/* The meters of the ports are full again, also at 10 Mbit/s. */
	ppe_model_l2_time(n->hw->m, 10ULL * NSEC_PER_SEC);
	WRITE_ONCE(n->run, run);
	memset(n->seen[run], 0, n->num * sizeof(*n->seen[run]));
	for (i = 0; i < n->num; i++)
		ppe_test_inject(n, run, &n->sent[i]);
	ppe_test_hw_sync(n->hw);
	ppe_test_wire(n);
}

static void ppe_test_places_show(struct ppe_test_net *n, unsigned int id)
{
	static const char * const by[] = { "kernel", "switch" };
	unsigned int run, i;

	for (run = 0; run < 2; run++) {
		const struct ppe_test_places *p = &n->seen[run][id];
		char line[160];
		int at = 0;

		for (i = 0; i < PPE_PORTS; i++)
			if (p->wire[i].n)
				at += scnprintf(line + at, sizeof(line) - at,
						" port%u:%u:%08x", i,
						p->wire[i].n, p->wire[i].sum);
		for (i = 0; i < PPE_PORTS; i++)
			if (p->up[i].n)
				at += scnprintf(line + at, sizeof(line) - at,
						" up%u:%u:%08x", i, p->up[i].n,
						p->up[i].sum);
		for (i = 0; i < PPE_TEST_DEVS; i++)
			if (p->dev[i].n)
				at += scnprintf(line + at, sizeof(line) - at,
						" dev%u:%u:%08x", i,
						p->dev[i].n, p->dev[i].sum);
		line[at] = '\0';
		kunit_info(n->test, "  %s:%s\n", by[run], line);
	}
}

/*
 * What the kernel does with a frame, but only at the ports that another one
 * leaves by. The host's bridge does as always with what the switch hands it.
 */
static void ppe_test_places_like(struct ppe_test_net *n, unsigned int like,
				 struct ppe_test_places *want)
{
	unsigned int i;

	for (i = 0; i < PPE_PORTS; i++)
		if (!n->seen[0][like].wire[i].n)
			memset(&want->wire[i], 0, sizeof(want->wire[i]));
	if (!n->sent[like].host) {
		memset(want->up, 0, sizeof(want->up));
		memset(want->dev, 0, sizeof(want->dev));
	}
}

/*
 * OpenWrt's bridge hands what comes to a disabled port on to the port's device. The
 * switch drops it there and then, but for the addresses that are never forwarded.
 */
static void ppe_test_disabled(struct ppe_test_net *n)
{
	struct net_device *dev;
	unsigned int i;
	u8 ports = 0;

	rtnl_lock();
	for (i = 1; i < PPE_PORTS; i++) {
		dev = n->hw->ppe->ports[i];
		if (dev && netif_is_lag_port(dev))
			dev = netdev_master_upper_dev_get(dev);
		if (dev && netif_is_bridge_port(dev) &&
		    br_port_get_stp_state(dev) == BR_STATE_DISABLED)
			ports |= BIT(i);
	}
	rtnl_unlock();

	for (i = 0; i < n->num; i++)
		if (ports & BIT(n->sent[i].port) && !is_link_local_ether_addr(n->sent[i].data))
			memset(&n->seen[0][i], 0, sizeof(n->seen[0][i]));
}

/* A port with hairpin is left to the kernel's bridge. */
static bool ppe_test_kernels(struct ppe_test_net *n, unsigned int port)
{
	const struct net_device *dev = port ? n->hw->ppe->ports[port] : NULL;

	return dev && !((const struct ppe_port *)netdev_priv(dev))->l2.br;
}

static bool ppe_test_same_places(struct ppe_test_net *n, unsigned int id)
{
	const struct ppe_test_places *want = &n->seen[0][id];
	const struct ppe_test_places *got = &n->seen[1][id];
	struct ppe_test_places less;
	unsigned int i;

	if (n->sent[id].like && !ppe_test_kernels(n, n->sent[id].port)) {
		less = *want;
		ppe_test_places_like(n, n->sent[id].like, &less);
		want = &less;
	}
	if (!n->sent[id].loose)
		return !memcmp(want, got, sizeof(*want));

	/* One copy at the most, and wherever the kernel sends one */
	for (i = 0; i < PPE_PORTS; i++)
		if (got->wire[i].n > 1 || want->wire[i].n > got->wire[i].n)
			return false;

	return !memcmp(want->dev, got->dev, sizeof(want->dev));
}

/*
 * The host forwards what the switch does not, and nobody would notice. Frames
 * between stations that the switch knows leave by its ports alone.
 */
static bool ppe_test_by_host(struct ppe_test_net *n, unsigned int id)
{
	const struct ppe_test_places *want = &n->seen[0][id];
	unsigned int i, wires = 0;

	if (!n->sent[id].direct || !n->sent[id].host)
		return false;
	for (i = 0; i < PPE_PORTS; i++) {
		if (want->up[i].n)
			return false;
		wires += want->wire[i].n;
	}
	for (i = 0; i < PPE_TEST_DEVS; i++)
		if (want->dev[i].n)
			return false;

	return wires;
}

/*
 * The bridge's queriers come and go with timers, and frames to groups with them. The
 * driver sees that within a second. Return 0 until it has.
 */
static unsigned int ppe_test_queriers(struct ppe_test_net *n)
{
	struct ppe_l2 *l2 = n->hw->ppe->l2;
	struct net_device *port;
	struct ppe_bridge *b;
	unsigned int all = 1;

	guard(spinlock_bh)(&l2->lock);
	list_for_each_entry(b, &l2->bridges, list) {
		all = all << 2 | b->queriers;
		if (!b->snooping || !b->ports)
			continue;
		port = ppe_port_next(n->hw->ppe, __ffs(b->ports))->l2.brport;
		if (!!(b->queriers & PPE_QUERIER_V4) !=
		    br_multicast_has_querier_anywhere(port, ETH_P_IP) ||
		    !!(b->queriers & PPE_QUERIER_V6) !=
		    br_multicast_has_querier_anywhere(port, ETH_P_IPV6))
			return 0;
	}

	return all;
}

/**
 * ppe_test_compare() - did the frames go the same way both times?
 * @n: the network, after ppe_test_flood() for either
 * @what: what has just been changed
 *
 * Return: false if one did not.
 */
bool ppe_test_compare(struct ppe_test_net *n, const char *what)
{
	unsigned int i, bad = 0, shown = 0, slow = 0;
	u64 tag = 0;

	n->checks++;
	ppe_test_disabled(n);
	for (i = 0; i < n->num; i++) {
		if (ppe_test_same_places(n, i))
			continue;
		if (!bad++ || n->sent[i].tag != tag)
			shown = 0;
		tag = n->sent[i].tag;
		if (shown++ > 1)
			continue;
		KUNIT_FAIL(n->test, "after %s: %s goes elsewhere, the host got %u", what,
			   n->sent[i].what, n->sent[i].host);
		ppe_test_places_show(n, i);
	}
	for (i = 0; i < n->num; i++)
		if (ppe_test_by_host(n, i) && !slow++)
			KUNIT_FAIL(n->test, "after %s: %s went by way of the host",
				   what, n->sent[i].what);
	if (bad || slow > 1)
		kunit_info(n->test, "after %s: %u of %u frames, and %u by the host\n",
			   what, bad, n->num, slow);

	return !bad && !slow;
}

/*
 * A bridge learns from link-local frames of a locked port as well, and lets the station in
 * from then on. It has to begin without that both times.
 */
static void ppe_test_lock(struct ppe_test_net *n)
{
	struct switchdev_notifier_fdb_info info = {};
	struct net_device *dev, *up;
	unsigned int i;

	rtnl_lock();
	for (i = 1; i < PPE_PORTS; i++) {
		dev = n->hw->ppe->ports[i];
		up = dev ? netdev_master_upper_dev_get(dev) : NULL;
		if (up && netif_is_lag_master(up))
			dev = up;
		if (dev && netif_is_bridge_port(dev) && br_port_flag_is_set(dev, BR_PORT_LOCKED) &&
		    !br_port_flag_is_set(dev, BR_PORT_MAB))
			call_switchdev_notifiers(SWITCHDEV_FDB_FLUSH_TO_BRIDGE, dev, &info.info,
						 NULL);
	}
	rtnl_unlock();
}

/**
 * ppe_test_agree() - the switch forwards like the kernel
 * @n: the network, with frames in @n->sent
 * @what: what has just been changed
 *
 * Return: false if a frame went another way.
 */
bool ppe_test_agree(struct ppe_test_net *n, const char *what)
{
	unsigned int tries = 5, was;

	do {
		ppe_test_settled(n);
		ppe_test_wait((was = ppe_test_queriers(n)) != 0);
		ppe_test_lock(n);
		ppe_test_flood(n, 0);
		ppe_test_lock(n);
		ppe_test_flood(n, 1);
		ppe_test_settled(n);
	} while ((!was || ppe_test_queriers(n) != was) && --tries);

	return ppe_test_compare(n, what);
}

/* Start and end */

struct net_device *ppe_test_net_port(struct ppe_test_net *n, unsigned int port)
{
	return n->hw->ppe->ports[port];
}

/* Plug a cable in or pull it. Port 4 is a fixed link. */
void ppe_test_net_link(struct ppe_test_net *n, unsigned int port, bool on)
{
	if (on)
		n->on |= BIT(port);
	else
		n->on &= ~BIT(port);

	if (port == 1)
		n->hw->phy[MII_BMSR] = on ? BMSR_LSTATUS : 0;
	else if (port != 4 && on)
		ppe_test_link(n->hw, port, port < 5 ? SPEED_1000 : SPEED_2500,
			      DUPLEX_FULL, 0);
	else if (port != 4)
		ppe_test_no_link(n->hw, port);
}

static bool ppe_test_slave_up(struct net_device *dev)
{
	const struct slave *slave;

	guard(rcu)();

	if (!netif_is_lag_port(dev))
		return true;
	slave = bond_slave_get_rcu(dev);

	return slave && slave->link == BOND_LINK_UP;
}

/* The kernel tells of a link up to a second after it came or went. */
static bool ppe_test_links_told(void)
{
	struct net_device *dev;
	bool told = true;

	rcu_read_lock();
	for_each_netdev_rcu(&init_net, dev)
		if (test_bit(__LINK_STATE_LINKWATCH_PENDING, &dev->state))
			told = false;
	rcu_read_unlock();

	return told;
}

/* Everybody has heard of the links there are. */
void ppe_test_links(struct ppe_test_net *n)
{
	struct net_device *dev, *up;
	unsigned int i;

	for (i = 1; i < PPE_PORTS; i++) {
		dev = ppe_test_net_port(n, i);
		if (!(n->on & BIT(i)))
			continue;
		KUNIT_ASSERT_TRUE_MSG(n->test, ppe_test_wait(netif_oper_up(dev)),
				      "%s is down", dev->name);
		KUNIT_ASSERT_TRUE_MSG(n->test, ppe_test_wait(ppe_test_slave_up(dev)),
				      "the bond does not see %s", dev->name);
		rtnl_lock();
		up = netdev_master_upper_dev_get(dev);
		rtnl_unlock();
		if (up)
			KUNIT_ASSERT_TRUE_MSG(n->test,
					      ppe_test_wait(netif_oper_up(up)),
					      "%s is down", up->name);
	}
	KUNIT_ASSERT_TRUE(n->test, ppe_test_wait(ppe_test_links_told()));
	ppe_test_settled(n);
}

/* What tc does */

/**
 * ppe_test_qdisc() - add a qdisc, change or replace it
 * @n: the network
 * @dev: its device
 * @parent: where
 * @handle: its number
 * @kind: which one
 * @block: block that it shares, or 0
 * @attr: options
 * @num: how many
 * @flags: NLM_F_*
 *
 * Return: the kernel's answer. What it has to say is in @n->why, also if it is 0.
 */
int ppe_test_qdisc(struct ppe_test_net *n, const struct net_device *dev,
		   u32 parent, u32 handle, const char *kind, u32 block,
		   const struct ppe_test_attr *attr, unsigned int num, int flags)
{
	const struct tcmsg tcm = {
		.tcm_ifindex = dev->ifindex,
		.tcm_parent = parent,
		.tcm_handle = handle,
	};
	struct sk_buff *skb = ppe_test_req(n, RTM_NEWQDISC, flags, &tcm, sizeof(tcm));
	struct nlattr *nest;

	KUNIT_ASSERT_EQ(n->test, nla_put_string(skb, TCA_KIND, kind), 0);
	if (block)
		KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, TCA_INGRESS_BLOCK, block), 0);
	if (num) {
		nest = nla_nest_start(skb, TCA_OPTIONS);
		KUNIT_ASSERT_NOT_NULL(n->test, nest);
		ppe_test_req_attrs(n, skb, attr, num);
		nla_nest_end(skb, nest);
	}

	return ppe_test_ask(n, skb);
}

int ppe_test_qdisc_del(struct ppe_test_net *n, const struct net_device *dev,
		       u32 parent)
{
	const struct tcmsg tcm = {
		.tcm_ifindex = dev->ifindex,
		.tcm_parent = parent,
	};

	return ppe_test_ask(n, ppe_test_req(n, RTM_DELQDISC, 0, &tcm, sizeof(tcm)));
}

static u64 ppe_test_nla(const struct nlattr *in, int type)
{
	const struct nlattr *a = nla_find_nested(in, type);

	return !a ? 0 : nla_len(a) == sizeof(u64) ? get_unaligned((u64 *)nla_data(a)) :
	       nla_get_u32(a);
}

static void ppe_test_qdisc_tins(struct ppe_test_qdisc *q, const struct nlattr *app)
{
	const struct nlattr *tins = nla_find_nested(app, TCA_CAKE_STATS_TIN_STATS);
	const struct nlattr *tin;
	int left;

	if (!tins)
		return;
	nla_for_each_nested(tin, tins, left) {
		if (q->tins == ARRAY_SIZE(q->tin))
			break;
		q->tin[q->tins++] = (struct ppe_test_tin) {
			.bytes = ppe_test_nla(tin, TCA_CAKE_TIN_STATS_SENT_BYTES64),
			.packets = ppe_test_nla(tin, TCA_CAKE_TIN_STATS_SENT_PACKETS),
			.drops = ppe_test_nla(tin, TCA_CAKE_TIN_STATS_DROPPED_PACKETS),
			.marks = ppe_test_nla(tin, TCA_CAKE_TIN_STATS_ECN_MARKED_PACKETS),
			.backlog = ppe_test_nla(tin, TCA_CAKE_TIN_STATS_BACKLOG_BYTES),
			.peak = ppe_test_nla(tin, TCA_CAKE_TIN_STATS_PEAK_DELAY_US),
			.delay = ppe_test_nla(tin, TCA_CAKE_TIN_STATS_AVG_DELAY_US),
			.bulk = ppe_test_nla(tin, TCA_CAKE_TIN_STATS_BULK_FLOWS),
		};
	}
}

static void ppe_test_qdisc_seen(void *to, const struct nlmsghdr *nlh)
{
	const struct tcmsg *tcm = nlmsg_data(nlh);
	struct gnet_stats_basic basic = {};
	struct gnet_stats_queue queue = {};
	struct ppe_test_qdisc *q = to;
	const struct nlattr *a, *s;

	if (nlh->nlmsg_type != RTM_NEWQDISC)
		return;
	memset(q, 0, sizeof(*q));
	q->handle = tcm->tcm_handle;
	a = nlmsg_find_attr(nlh, sizeof(*tcm), TCA_HW_OFFLOAD);
	q->offload = a && nla_get_u8(a);
	a = nlmsg_find_attr(nlh, sizeof(*tcm), TCA_STATS2);
	if (!a)
		return;
	s = nla_find_nested(a, TCA_STATS_BASIC);
	if (s)
		nla_memcpy(&basic, s, sizeof(basic));
	q->bytes = basic.bytes;
	q->packets = basic.packets;
	s = nla_find_nested(a, TCA_STATS_PKT64);
	if (s)
		nla_memcpy(&q->packets, s, sizeof(q->packets));
	s = nla_find_nested(a, TCA_STATS_QUEUE);
	if (s)
		nla_memcpy(&queue, s, sizeof(queue));
	q->drops = queue.drops;
	q->backlog = queue.backlog;
	s = nla_find_nested(a, TCA_STATS_APP);
	if (s)
		ppe_test_qdisc_tins(q, s);
}

/* What the kernel says about the qdisc at some place */
struct ppe_test_qdisc ppe_test_qdisc_below(struct ppe_test_net *n,
					   const struct net_device *dev, u32 parent)
{
	const struct tcmsg tcm = {
		.tcm_ifindex = dev->ifindex,
		.tcm_parent = parent,
	};
	struct ppe_test_qdisc q = {};

	KUNIT_EXPECT_EQ(n->test, ppe_test_ask_for(n, ppe_test_req(n, RTM_GETQDISC,
								  NLM_F_ECHO, &tcm,
								  sizeof(tcm)),
						  ppe_test_qdisc_seen, &q), 0);

	return q;
}

struct ppe_test_qdisc ppe_test_qdisc_get(struct ppe_test_net *n,
					 const struct net_device *dev)
{
	return ppe_test_qdisc_below(n, dev, TC_H_ROOT);
}

static void ppe_test_rule_action(struct ppe_test_net *n, struct sk_buff *skb,
				 unsigned int i, const struct net_device *to, bool mirror)
{
	const struct tc_mirred parms = {
		.action = mirror ? TC_ACT_PIPE : TC_ACT_STOLEN,
		.eaction = mirror ? TCA_EGRESS_MIRROR : TCA_EGRESS_REDIR,
		.ifindex = to->ifindex,
	};
	struct nlattr *act = nla_nest_start(skb, i), *opt;

	KUNIT_ASSERT_NOT_NULL(n->test, act);
	KUNIT_ASSERT_EQ(n->test, nla_put_string(skb, TCA_ACT_KIND, "mirred"), 0);
	opt = nla_nest_start(skb, TCA_ACT_OPTIONS);
	KUNIT_ASSERT_NOT_NULL(n->test, opt);
	KUNIT_ASSERT_EQ(n->test, nla_put(skb, TCA_MIRRED_PARMS, sizeof(parms), &parms), 0);
	nla_nest_end(skb, opt);
	nla_nest_end(skb, act);
}

/**
 * ppe_test_rule() - add a rule for all frames of a device, or take it away
 * @n: the network
 * @r: the rule
 * @add: add it
 *
 * Return: the kernel's answer.
 */
int ppe_test_rule(struct ppe_test_net *n, const struct ppe_test_rule *r, bool add)
{
	const struct tcmsg tcm = {
		.tcm_ifindex = r->dev ? r->dev->ifindex : TCM_IFINDEX_MAGIC_BLOCK,
		.tcm_parent = !r->dev ? r->block :
			      TC_H_MAKE(TC_H_CLSACT, r->out ? TC_H_MIN_EGRESS : TC_H_MIN_INGRESS),
		.tcm_info = TC_H_MAKE(1 << 16, (__force u16)htons(ETH_P_ALL)),
	};
	struct sk_buff *skb = ppe_test_req(n, add ? RTM_NEWTFILTER : RTM_DELTFILTER,
					   add ? NLM_F_CREATE | NLM_F_EXCL : 0,
					   &tcm, sizeof(tcm));
	struct nlattr *opt, *acts;
	unsigned int i = 0;

	KUNIT_ASSERT_EQ(n->test, nla_put_string(skb, TCA_KIND, "matchall"), 0);
	if (r->chain)
		KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, TCA_CHAIN, r->chain), 0);
	if (!add)
		return ppe_test_ask(n, skb);

	opt = nla_nest_start(skb, TCA_OPTIONS);
	KUNIT_ASSERT_NOT_NULL(n->test, opt);
	KUNIT_ASSERT_EQ(n->test, nla_put_u32(skb, TCA_MATCHALL_FLAGS, r->flags), 0);
	acts = nla_nest_start(skb, TCA_MATCHALL_ACT);
	KUNIT_ASSERT_NOT_NULL(n->test, acts);
	if (r->mirror)
		ppe_test_rule_action(n, skb, ++i, r->mirror, true);
	if (r->to)
		ppe_test_rule_action(n, skb, ++i, r->to, false);
	nla_nest_end(skb, acts);
	nla_nest_end(skb, opt);

	return ppe_test_ask(n, skb);
}

/* Turn a device's offload of tc on or off. Returns whether it is what was asked for. */
bool ppe_test_hw_tc(struct net_device *dev, bool on)
{
	bool is;

	rtnl_lock();
	netdev_lock_ops(dev);
	if (on)
		dev->wanted_features |= NETIF_F_HW_TC;
	else
		dev->wanted_features &= ~NETIF_F_HW_TC;
	netdev_update_features(dev);
	is = !!(dev->features & NETIF_F_HW_TC);
	dev->wanted_features = (dev->wanted_features & ~NETIF_F_HW_TC) |
			       (dev->features & NETIF_F_HW_TC);
	netdev_unlock_ops(dev);
	rtnl_unlock();

	return is == on;
}

/* Devices on top of the ports */

int ppe_test_br_set(struct ppe_test_net *n, struct net_device *br,
		    struct ppe_test_attr attr)
{
	return ppe_test_link_set(n, br, "bridge", &attr, 1);
}

struct net_device *ppe_test_bridge(struct ppe_test_net *n, unsigned int slot,
				   bool filtering, bool snooping)
{
	const struct ppe_test_attr attr[] = {
		PPE_TEST_U32(IFLA_BR_FORWARD_DELAY, 0),
		PPE_TEST_U32(IFLA_BR_STP_STATE, 0),
		PPE_TEST_U8(IFLA_BR_VLAN_FILTERING, filtering),
		PPE_TEST_U8(IFLA_BR_MCAST_SNOOPING, snooping),
	};

	KUNIT_ASSERT_EQ(n->test, ppe_test_link_add(n, slot, "bridge", attr,
						   ARRAY_SIZE(attr), NULL), 0);
	/* Without somebody who asks, groups go everywhere. */
	KUNIT_ASSERT_EQ(n->test, ppe_test_addr6(n, n->dev[slot], 0x80 + slot), 0);
	KUNIT_ASSERT_EQ(n->test, ppe_test_br_set(n, n->dev[slot], (struct ppe_test_attr)
			PPE_TEST_U64(IFLA_BR_MCAST_QUERY_RESPONSE_INTVL, 0)), 0);
	KUNIT_ASSERT_EQ(n->test, ppe_test_br_set(n, n->dev[slot],
						 (struct ppe_test_attr)
						 PPE_TEST_U8(IFLA_BR_MCAST_QUERIER, 1)),
			0);

	return n->dev[slot];
}

void ppe_test_filter(struct ppe_test_net *n, struct net_device *br, bool on)
{
	KUNIT_ASSERT_EQ(n->test, ppe_test_br_set(n, br, (struct ppe_test_attr)
						 PPE_TEST_U8(IFLA_BR_VLAN_FILTERING, on)),
			0);
}

void ppe_test_join(struct ppe_test_net *n, struct net_device *dev,
		   struct net_device *master)
{
	KUNIT_ASSERT_EQ_MSG(n->test, ppe_test_master(n, dev, master), 0, "%s: %s",
			    dev->name, n->why);
}

struct net_device *ppe_test_bond(struct ppe_test_net *n, unsigned int slot,
				 u8 mode, u8 hash)
{
	const struct ppe_test_attr attr[] = {
		PPE_TEST_U8(IFLA_BOND_MODE, mode),
		PPE_TEST_U32(IFLA_BOND_MIIMON, 20),
		PPE_TEST_U8(IFLA_BOND_XMIT_HASH_POLICY, hash),
	};

	KUNIT_ASSERT_EQ_MSG(n->test, ppe_test_link_add(n, slot, "bond", attr,
						       ARRAY_SIZE(attr) -
						       (mode != BOND_MODE_XOR),
						       NULL), 0, "%s", n->why);

	return n->dev[slot];
}

/* Only a port that is down can join a bond, which opens it. */
int ppe_test_enslave(struct ppe_test_net *n, struct net_device *dev,
		     struct net_device *bond)
{
	int ret;

	KUNIT_ASSERT_EQ(n->test, ppe_test_master(n, dev, NULL), 0);
	KUNIT_ASSERT_EQ(n->test, ppe_test_updown(n, dev, false), 0);
	ret = bond ? ppe_test_master(n, dev, bond) : 0;
	if (ret || !bond)
		KUNIT_ASSERT_EQ(n->test, ppe_test_updown(n, dev, true), 0);
	ppe_test_links(n);

	return ret;
}

/* An interface that takes redirected frames, as those for Wi-Fi do */

/* Note a frame, from its first byte on, and give it to those who look at what left. */
static void ppe_test_lane_note(struct net_device *dev, const void *data, unsigned int len,
			       bool redirected)
{
	struct ppe_test_lane *l = netdev_priv(dev);
	struct ppe_test_net *n = READ_ONCE(l->n);
	struct sk_buff *skb;

	skb = n ? alloc_skb(len, GFP_ATOMIC) : NULL;
	if (!skb)
		return;
	skb_put_data(skb, data, len);
	skb_reset_mac_header(skb);
	skb->dev = dev;
	skb->tstamp = ktime_get();
	/* The others are seen on their way to the device. */
	if (redirected)
		ppe_test_note(n, skb, false);
	*PPE_MODEL_CB(skb) = (struct ppe_model_cb) { .hw = redirected };
	guard(spinlock_irqsave)(&n->hw->m->lock);
	if (redirected)
		l->redirected++;
	else
		l->stack++;
	__skb_queue_tail(&n->hw->m->edma.out, skb);
}

static netdev_tx_t ppe_test_lane_start(struct sk_buff *skb, struct net_device *dev)
{
	const unsigned int at = ETH_HLEN + (skb->data[2 * ETH_ALEN] == 0x81 ? VLAN_HLEN : 0) +
				offsetof(struct ipv6hdr, daddr) + 1;

	/* What the kernel sends on its own goes to groups of IPv6 on the link, ff02::/16. */
	if (!skb_linearize(skb) &&
	    !(ether_addr_is_ipv6_mcast(skb->data) && skb->len > at && skb->data[at] == 0x02))
		ppe_test_lane_note(dev, skb->data, skb->len, false);
	consume_skb(skb);

	return NETDEV_TX_OK;
}

/* One frame is copied, as by an interface with buffers of its own, the next one kept. */
static int ppe_test_lane_xdp(struct net_device *dev, int num, struct xdp_frame **frames,
			     u32 flags)
{
	struct ppe_test_lane *l = netdev_priv(dev);
	int i, take = READ_ONCE(l->take);
	struct sk_buff *skb;

	if (num < 1 || flags != XDP_XMIT_FLUSH || !in_softirq())
		l->wrong++;
	l->most = max(l->most, num);
	if (take < 0)
		return take;

	for (i = 0; i < min(num, take); i++) {
		ppe_test_lane_note(dev, frames[i]->data, frames[i]->len, true);
		if (l->hold && l->helds < ARRAY_SIZE(l->held)) {
			l->held[l->helds++] = frames[i];
			continue;
		}
		skb = i & 1 ? xdp_build_skb_from_frame(frames[i], dev) : NULL;
		if (skb)
			consume_skb(skb);
		else
			xdp_return_frame(frames[i]);
	}

	return i;
}

static const struct net_device_ops ppe_test_lane_netdev_ops = {
	.ndo_start_xmit = ppe_test_lane_start,
	.ndo_xdp_xmit = ppe_test_lane_xdp,
	.ndo_set_mac_address = eth_mac_addr,
};

/* Where the interface is, as far as the kernel knows */
static struct device *ppe_test_lane_parent;

static void ppe_test_lane_setup(struct net_device *dev)
{
	struct ppe_test_lane *l = netdev_priv(dev);

	ether_setup(dev);
	dev->netdev_ops = &ppe_test_lane_netdev_ops;
	dev->needs_free_netdev = true;
	dev->priv_flags &= ~IFF_TX_SKB_SHARING;
	dev->priv_flags |= IFF_NO_QUEUE;
	dev->xdp_features = NETDEV_XDP_ACT_NDO_XMIT;
	SET_NETDEV_DEV(dev, ppe_test_lane_parent);
	eth_hw_addr_random(dev);
	l->take = INT_MAX;
}

static bool ppe_test_lane_known;

static struct rtnl_link_ops ppe_test_lane_ops = {
	.kind = PPE_TEST_LANE,
	.priv_size = sizeof(struct ppe_test_lane),
	.setup = ppe_test_lane_setup,
};

static void ppe_test_lane_unregister(void *data)
{
	rtnl_link_unregister(&ppe_test_lane_ops);
	ppe_test_lane_known = false;
}

/**
 * ppe_test_lane_add() - add an interface that takes redirected frames
 * @n: the network
 * @slot: which of its devices this one is
 *
 * Return: the interface, which is up.
 */
struct net_device *ppe_test_lane_add(struct ppe_test_net *n, unsigned int slot)
{
	struct ppe_test_lane *l;

	KUNIT_ASSERT_EQ_MSG(n->test, ppe_test_link_add(n, slot, PPE_TEST_LANE, NULL, 0, NULL), 0,
			    "%s", n->why);
	l = netdev_priv(n->dev[slot]);
	WRITE_ONCE(l->n, n);

	return n->dev[slot];
}

/**
 * ppe_test_port_stat() - what ethtool shows of a port under a name
 * @n: the network
 * @port: the port
 * @prefix: first part of the name
 * @name: the rest
 *
 * Return: the counter, which has to be there once.
 */
u64 ppe_test_port_stat(struct ppe_test_net *n, unsigned int port, const char *prefix,
		       const char *name)
{
	struct net_device *dev = ppe_test_net_port(n, port);
	int num = dev->ethtool_ops->get_sset_count(dev, ETH_SS_STATS), i;
	char want[ETH_GSTRING_LEN];
	u64 found = 0, times = 0;

	char *names __free(kfree) = kcalloc(num, ETH_GSTRING_LEN, GFP_KERNEL);
	u64 *data __free(kfree) = kcalloc(num, sizeof(*data), GFP_KERNEL);
	if (!names || !data)
		return U64_MAX;
	snprintf(want, sizeof(want), "%s%s", prefix, name);
	dev->ethtool_ops->get_strings(dev, ETH_SS_STATS, names);
	dev->ethtool_ops->get_ethtool_stats(dev, NULL, data);
	for (i = 0; i < num; i++)
		if (!strncmp(names + i * ETH_GSTRING_LEN, want, ETH_GSTRING_LEN)) {
			found = data[i];
			times++;
		}
	KUNIT_EXPECT_EQ_MSG(n->test, times, 1, "%s", want);

	return found;
}

/**
 * ppe_test_station() - address of a station behind an interface of another driver
 * @mac: the address
 * @i: which one
 */
void ppe_test_station(u8 *mac, unsigned int i)
{
	memcpy(mac, ((const u8 []){ 0x02, 0, 0, 0, 0x50, i }), ETH_ALEN);
}

/**
 * ppe_test_lane_rx_by() - an interface has received a frame that leaves in a known way
 * @n: the network
 * @dev: the interface
 * @data: the frame
 * @len: its length
 * @way: what qcom_ppe_rx_takes() has said some time ago, or -1 to ask it now
 * @kept: gets the page of the frame, with a reference for the caller, unless NULL
 *
 * Return: true if the switch has got it, false if the stack has.
 */
bool ppe_test_lane_rx_by(struct ppe_test_net *n, struct net_device *dev, const void *data,
			 unsigned int len, int way, struct page **kept)
{
	struct xdp_rxq_info rxq = { .mem.type = MEM_TYPE_PAGE_ORDER0 };
	struct page *page = dev_alloc_page();
	struct xdp_frame *frame;
	struct ppe_lane *lane;
	struct xdp_buff xdp;
	struct sk_buff *skb;

	KUNIT_ASSERT_NOT_NULL(n->test, page);
	skb = netdev_alloc_skb(dev, len + NET_IP_ALIGN);
	if (!skb)
		put_page(page);
	KUNIT_ASSERT_NOT_NULL(n->test, skb);
	skb_reserve(skb, NET_IP_ALIGN);
	skb_put_data(skb, data, len);
	skb->protocol = eth_type_trans(skb, dev);
	xdp_init_buff(&xdp, PAGE_SIZE, &rxq);
	xdp_prepare_buff(&xdp, page_address(page), XDP_PACKET_HEADROOM, len, false);
	memcpy(xdp.data, data, len);
	frame = xdp_convert_buff_to_frame(&xdp);
	if (kept) {
		get_page(page);
		*kept = page;
	}

	local_bh_disable();
	rcu_read_lock();
	lane = qcom_ppe_rx_find(dev);
	if (!lane)
		way = 0;
	else if (way < 0)
		way = qcom_ppe_rx_takes(lane, data, len);
	if (way)
		qcom_ppe_rx(lane, way, &frame, 1);
	else
		netif_receive_skb(skb);
	rcu_read_unlock();
	local_bh_enable();
	if (way)
		kfree_skb(skb);
	else
		xdp_return_frame(frame);

	return way;
}

/**
 * ppe_test_lane_rx() - an interface has received a frame
 * @n: the network
 * @dev: the interface
 * @data: the frame
 * @len: its length
 *
 * As a driver does it that lets the switch have what it takes.
 *
 * Return: true if the switch has got it, false if the stack has.
 */
bool ppe_test_lane_rx(struct ppe_test_net *n, struct net_device *dev, const void *data,
		      unsigned int len)
{
	return ppe_test_lane_rx_by(n, dev, data, len, -1, NULL);
}

/**
 * ppe_test_lane_release() - give the frames back that an interface has kept
 * @dev: the interface
 */
void ppe_test_lane_release(struct net_device *dev)
{
	struct ppe_test_lane *l = netdev_priv(dev);

	while (l->helds)
		xdp_return_frame(l->held[--l->helds]);
}

/**
 * ppe_test_lane_number() - find the port number of an interface
 * @n: the network
 * @dev: the interface
 *
 * Return: the number, or 0 if it has none. More than one is an error.
 */
unsigned int ppe_test_lane_number(struct ppe_test_net *n, const struct net_device *dev)
{
	unsigned int i, number = 0;

	for (i = 0; i < PPE_VPORTS; i++)
		if (rcu_access_pointer(n->hw->ppe->lanes[i].dev) == dev) {
			KUNIT_EXPECT_EQ_MSG(n->test, number, 0, "%s has %u as well",
					    dev->name, i);
			number = i;
		}

	return number;
}

static void ppe_test_net_open(struct ppe_test_net *n, unsigned int port)
{
	struct net_device *dev = ppe_test_net_port(n, port);

	rtnl_lock();
	ppe_test_quiet(dev);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(n->test, ppe_test_updown(n, dev, true), 0);
	ppe_test_net_link(n, port, true);
	KUNIT_ASSERT_TRUE(n->test, ppe_test_wait(netif_oper_up(dev)));
}

/* A test that ends early leaves its devices to this. */
static void ppe_test_net_free(void *data)
{
	struct ppe_test_net *n = data;
	unsigned int i;

	for (i = PPE_TEST_DEVS; i--;)
		if (n->dev[i])
			ppe_test_link_del(n, i);
	dev_remove_pack(&n->tap);
	for (i = 0; i < ARRAY_SIZE(n->up); i++)
		dev_remove_pack(&n->up[i]);
	sock_release(n->sock);
}

/**
 * ppe_test_net_start() - probe the switch and open ports
 * @test: the test
 * @ports: which ones
 *
 * Return: the network, with nothing on top of the ports.
 */
struct ppe_test_net *ppe_test_net_start(struct kunit *test, u8 ports)
{
	static const u16 types[] = {
		PPE_TEST_ETYPE, ETH_P_IP, ETH_P_IPV6, ETH_P_ARP, ETH_P_PPP_SES,
	};
	int on = 1;
	struct ppe_test_net *n = kunit_kzalloc(test, sizeof(*n), GFP_KERNEL);
	struct ppe_test_hw *hw = test->priv;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, n);
	n->test = test;
	n->hw = hw;
	n->spare = 8;
	n->sent = kunit_kcalloc(test, PPE_TEST_SENT, sizeof(*n->sent), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, n->sent);
	n->answer = kunit_kmalloc(test, NLMSG_GOODSIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, n->answer);
	for (i = 0; i < 2; i++) {
		n->seen[i] = kunit_kcalloc(test, PPE_TEST_SENT,
					   sizeof(*n->seen[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, n->seen[i]);
	}
	KUNIT_ASSERT_EQ(test, sock_create_kern(&init_net, AF_NETLINK, SOCK_RAW,
					       NETLINK_ROUTE, &n->sock), 0);
	/* Errors with their reason, and without the request */
	KUNIT_ASSERT_EQ(test, n->sock->ops->setsockopt(n->sock, SOL_NETLINK,
						       NETLINK_EXT_ACK,
						       KERNEL_SOCKPTR(&on),
						       sizeof(on)), 0);
	KUNIT_ASSERT_EQ(test, n->sock->ops->setsockopt(n->sock, SOL_NETLINK,
						       NETLINK_CAP_ACK,
						       KERNEL_SOCKPTR(&on),
						       sizeof(on)), 0);
	for (i = 0; i < ARRAY_SIZE(n->up); i++) {
		n->up[i].type = htons(types[i]);
		n->up[i].func = ppe_test_up_rcv;
		n->up[i].af_packet_priv = n;
		dev_add_pack(&n->up[i]);
	}
	ppe_test_lane_parent = hw->dev;
	/* A test may come here again. */
	if (!ppe_test_lane_known) {
		KUNIT_ASSERT_EQ(test, rtnl_link_register(&ppe_test_lane_ops), 0);
		ppe_test_lane_known = true;
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ppe_test_lane_unregister,
								NULL), 0);
	}
	n->tap.type = htons(ETH_P_ALL);
	n->tap.af_packet_net = &init_net;
	n->tap.func = ppe_test_tap_rcv;
	dev_add_pack(&n->tap);
	ppe_test_at_end(hw, ppe_test_net_free, n);
	KUNIT_ASSERT_EQ(test, ppe_test_hw_probe(hw), 0);
	for (i = 1; i < PPE_PORTS; i++)
		if (ports & BIT(i))
			ppe_test_net_open(n, i);

	for (i = 0; i < PPE_TBL_COUNT; i++) {
		const struct ppe_tbl *t = &hw->ppe->tbl[i];

		if (!t->count || t->kind != PPE_CFG)
			continue;
		n->first[i] = kunit_kmalloc_array(test, t->count * hw->m->words[i],
						  sizeof(u32), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, n->first[i]);
		memcpy(n->first[i], hw->m->mem[i],
		       t->count * hw->m->words[i] * sizeof(u32));
	}

	return n;
}

/**
 * ppe_test_net_rebind() - the driver goes away and comes back
 * @n: the ports
 *
 * What is on top of the ports stays, except for VLAN interfaces.
 */
void ppe_test_net_rebind(struct ppe_test_net *n)
{
	unsigned int i;

	/* These go with the port they are on. */
	for (i = 0; i < PPE_TEST_DEVS; i++)
		if (n->dev[i] && is_vlan_dev(n->dev[i]) &&
		    ppe_port_check(vlan_dev_real_dev(n->dev[i])))
			n->dev[i] = NULL;
	ppe_test_hw_unbind(n->hw);
	KUNIT_ASSERT_EQ(n->test, ppe_test_hw_bind(n->hw), 0);
	for (i = 1; i < PPE_PORTS; i++)
		if (n->on & BIT(i))
			ppe_test_net_open(n, i);
}

/* The port whose own domain this is, or the number for the second round of a flow, or 0 */
static unsigned int ppe_test_domain_of(struct ppe_test_net *n, u32 vsi)
{
	const struct ppe_lane *l;
	struct ppe_l3_port l3;
	unsigned int p;

	for (p = 1; p < PPE_PORTS; p++) {
		ppe_unpack_l3_port(ppe_model_entry(n->hw->m, PPE_TBL_L3_PORT, p),
				   &l3);
		if (ppe_test_net_port(n, p) && l3.vsi == vsi)
			return p;
	}
	for_each_ppe_lane(n->hw->ppe, l)
		if (l->again && vsi && l->own == vsi)
			return l - n->hw->ppe->lanes;

	return 0;
}

static bool ppe_test_is_free(struct ppe *ppe, enum ppe_res_id id, u32 i)
{
	const struct ppe_res *r = &ppe->res[id];

	return i >= r->base && i - r->base < r->count && !test_bit(i - r->base, r->used);
}

/* Is this one of the layouts that a port has for itself, and has it none now? */
static bool ppe_test_map_free(struct ppe_test_net *n, unsigned int layout)
{
	unsigned int port = layout - PPE_QPROFILE(0);

	return layout >= PPE_QPROFILE(1) && port < PPE_PORTS &&
	       FIELD_GET(PPE_UCAST_PROFILE, *ppe_model_entry(n->hw->m, PPE_TBL_UCAST_MAP,
							     PPE_UCAST_BY_PORT(0, port))) != layout;
}

/*
 * A rule that takes nothing may keep what it would have done, and a domain
 * without members the tags they had. The ports may have changed domains. Nobody
 * asks where a queue belongs that is free and closed.
 */
/* A packet that the switch routes twice enters by this domain for the second time. */
static bool ppe_test_second_round(struct ppe_test_net *n, unsigned int vsi)
{
	const struct ppe_lane *l = n->hw->ppe->lanes;
	unsigned int i;

	for (i = PPE_PORTS; i < PPE_VPORTS; i++)
		if (l[i].again && l[i].own == vsi)
			return true;

	return false;
}

static bool ppe_test_left_ok(struct ppe_test_net *n, enum ppe_tbl_id id, u32 i)
{
	struct ppe_in_l3_if in[2] = {};
	const u32 *w = ppe_model_entry(n->hw->m, id, i);
	struct ppe_l3_port was = {}, is = {};
	struct ppe *ppe = n->hw->ppe;

	switch (id) {
	case PPE_TBL_MIRROR:
		/* Where copies went that nobody asks for any more */
		return true;
	case PPE_TBL_XLT_ACTION:
		return !(*ppe_model_entry(n->hw->m, PPE_TBL_XLT_RULE, i) & BIT(0));
	case PPE_TBL_EG_XLT_ACTION:
		return !(*ppe_model_entry(n->hw->m, PPE_TBL_EG_XLT_RULE, i) & BIT(0));
	case PPE_TBL_L3_PORT:
		ppe_unpack_l3_port(n->first[id] + i * n->hw->m->words[id], &was);
		ppe_unpack_l3_port(w, &is);
		was.vsi = is.vsi;
		/* A number that an interface had is in the domain of those that are alone. */
		if (i >= PPE_PORTS && !is.vsi && ppe_test_is_free(ppe, PPE_RES_VPORT, i))
			was.vsi_valid = is.vsi_valid;
		else if (ppe_test_domain_of(n, is.vsi) != i)
			return false;
		return !memcmp(&was, &is, sizeof(was));
	case PPE_TBL_IN_L3_IF:
		/* The second round of a packet can have got another domain than at first. */
		ppe_unpack_in_l3_if(n->first[id] + i * n->hw->m->words[id], &in[0]);
		ppe_unpack_in_l3_if(w, &in[1]);
		in[0].keep_ttl = ppe_test_second_round(n, i);
		return !memcmp(&in[0], &in[1], sizeof(in[0]));
	case PPE_TBL_VSI:
		return ppe_test_domain_of(n, i) ?
		       !memcmp(w, ppe_model_entry(n->hw->m, id, 0), 2 * sizeof(u32)) :
		       !w[0] && !w[1];
	case PPE_TBL_EG_VSI_TAG:
		if (ppe_test_domain_of(n, i))
			return *w == *ppe_model_entry(n->hw->m, id, 0);
		w = ppe_model_entry(n->hw->m, PPE_TBL_VSI, i);
		return !w[0] && !w[1];
	case PPE_TBL_L0_FLOW_MAP:
	case PPE_TBL_L0_PORT_MAP:
	case PPE_TBL_AC_UNI:
	case PPE_TBL_ENQ_DIS:
	case PPE_TBL_DEQ_DIS:
		return ppe_test_is_free(ppe, PPE_RES_QUEUE, i) &&
		       *ppe_model_entry(n->hw->m, PPE_TBL_ENQ_DIS, i) &&
		       *ppe_model_entry(n->hw->m, PPE_TBL_DEQ_DIS, i) &&
		       !*ppe_model_entry(n->hw->m, PPE_TBL_AC_UNI_CNT, i);
	case PPE_TBL_L0_C_SP:
	case PPE_TBL_L0_E_SP:
		return ppe_test_is_free(ppe, PPE_RES_NODE, i / 8);
	case PPE_TBL_L1_FLOW_MAP:
	case PPE_TBL_L1_PORT_MAP:
		return ppe_test_is_free(ppe, PPE_RES_NODE, i);
	case PPE_TBL_UCAST_MAP:
		return ppe_test_is_free(ppe, PPE_RES_VPORT, i % PPE_VPORTS);
	case PPE_TBL_UCAST_PRI_MAP:
		return ppe_test_map_free(n, i / PPE_PRIOS);
	case PPE_TBL_UCAST_HASH_MAP:
		return ppe_test_map_free(n, i / 256);
	case PPE_TBL_AC_GRP:
		/* The first one is the ports', the others are the shaper's. */
		return i && !*ppe_model_entry(n->hw->m, PPE_TBL_AC_GRP_CNT, i);
	default:
		return false;
	}
}

/* Take everything down. The tables are what they were before it was built. */
void ppe_test_net_stop(struct ppe_test_net *n)
{
	struct ppe *ppe = n->hw->ppe;
	struct kunit *test = n->test;
	struct ppe_fdb e;
	unsigned int i;
	u32 j;

	for (i = PPE_TEST_DEVS; i--;)
		if (n->dev[i])
			ppe_test_link_del(n, i);
	/* A port that a bond lets go is closed. */
	for (i = 1; i < PPE_PORTS; i++)
		if (n->on & BIT(i))
			KUNIT_EXPECT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, i),
							      true), 0);
	ppe_test_links(n);

	for (i = 0; i < PPE_TBL_COUNT; i++)
		for (j = 0; n->first[i] && j < ppe->tbl[i].count; j++) {
			unsigned int words = n->hw->m->words[i];
			const u32 *was = n->first[i] + j * words;
			const u32 *is = ppe_model_entry(n->hw->m, i, j);

			if (memcmp(was, is, words * sizeof(u32)) &&
			    !ppe_test_left_ok(n, i, j))
				KUNIT_FAIL(test, "%s[%u] is %*ph, not %*ph",
					   n->hw->tbl[i], j,
					   (int)(words * sizeof(u32)), is,
					   (int)(words * sizeof(u32)), was);
		}
	for (i = 0; i < PPE_FDB_ENTRIES; i++) {
		ppe_unpack_fdb(n->hw->m->fdb[i], &e);
		if (e.valid)
			KUNIT_FAIL(test, "address %012llx in domain %u is left",
				   e.mac, e.vsi);
	}
	/* A port gets its own domain when the first one opens. */
	i = ppe_res_used(ppe, PPE_RES_VSI);
	KUNIT_EXPECT_EQ(test, i, PPE_TEST_AGAIN +
				 (n->on || i > PPE_TEST_AGAIN ? n->hw->soc->gmacs : 0));
	KUNIT_EXPECT_EQ(test, ppe_res_used(ppe, PPE_RES_XLT_PORT), 0);
	KUNIT_EXPECT_EQ(test, ppe_tbl_verify(ppe, NULL), 0);

	for (i = 1; i < PPE_PORTS; i++)
		if (n->on & BIT(i))
			KUNIT_EXPECT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, i),
							      false), 0);
	ppe_test_end_now(n->hw, ppe_test_net_free, n);
}
