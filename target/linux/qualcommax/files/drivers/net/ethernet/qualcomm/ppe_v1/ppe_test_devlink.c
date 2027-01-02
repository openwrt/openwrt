// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

/*
 * What devlink says over netlink is what the chip's registers and tables have, and its
 * reporter starts an engine again that has stopped.
 */

#include <kunit/device.h>
#include <linux/genetlink.h>
#include <linux/kthread.h>
#include <linux/rtnetlink.h>
#include <net/devlink.h>
#include <net/genetlink.h>
#include <net/netlink.h>

#include "ppe_edma.h"
#include "ppe_fields.h"
#include "ppe_flow.h"
#include "ppe_port.h"
#include "ppe_queue.h"
#include "ppe_test_flow.h"
#include "ppe_test_net.h"

/**
 * struct ppe_test_dl - a talk with devlink
 * @n: the network
 * @sock: socket of generic netlink
 * @family: number of devlink there
 * @reply: last message that was no error
 */
struct ppe_test_dl {
	struct ppe_test_net *n;
	struct socket *sock;
	u16 family;
	struct nlmsghdr *reply;
};

static void ppe_test_dl_seen(void *to, const struct nlmsghdr *nlh)
{
	memcpy(to, nlh, min(nlh->nlmsg_len, NLMSG_GOODSIZE));
}

static int ppe_test_dl_ask_for(struct ppe_test_dl *d, struct sk_buff *skb,
			       void (*seen)(void *to, const struct nlmsghdr *nlh), void *to)
{
	int ret;

	swap(d->sock, d->n->sock);
	ret = ppe_test_ask_for(d->n, skb, seen, to);
	swap(d->sock, d->n->sock);

	return ret;
}

/* Send a request over the socket. Returns the kernel's answer. */
static int ppe_test_dl_ask(struct ppe_test_dl *d, struct sk_buff *skb)
{
	memset(d->reply, 0, sizeof(*d->reply));

	return ppe_test_dl_ask_for(d, skb, ppe_test_dl_seen, d->reply);
}

static const struct nlattr *ppe_test_dl_attr(struct ppe_test_dl *d, int type)
{
	const struct nlattr *a = NULL;

	if (d->reply->nlmsg_len)
		a = nlmsg_find_attr(d->reply, GENL_HDRLEN, type);
	KUNIT_ASSERT_NOT_NULL_MSG(d->n->test, a, "no attribute %d", type);

	return a;
}

static u32 ppe_test_dl_num(struct ppe_test_dl *d, int type)
{
	const struct nlattr *a = ppe_test_dl_attr(d, type);

	return nla_len(a) == sizeof(u8) ? nla_get_u8(a) : nla_get_u32(a);
}

static struct sk_buff *ppe_test_dl_req(struct ppe_test_dl *d, u8 cmd)
{
	const struct genlmsghdr h = { .cmd = cmd, .version = DEVLINK_GENL_VERSION };
	struct sk_buff *skb = ppe_test_req(d->n, d->family, 0, &h, sizeof(h));
	const struct device *dev = d->n->hw->ppe->dev;

	KUNIT_ASSERT_NOT_NULL(d->n->test, skb);
	KUNIT_ASSERT_EQ(d->n->test, nla_put_string(skb, DEVLINK_ATTR_BUS_NAME, dev->bus->name), 0);
	KUNIT_ASSERT_EQ(d->n->test, nla_put_string(skb, DEVLINK_ATTR_DEV_NAME, dev_name(dev)), 0);

	return skb;
}

static void ppe_test_dl_free(void *data)
{
	struct ppe_test_dl *d = data;

	sock_release(d->sock);
}

static struct ppe_test_dl *ppe_test_dl_start(struct ppe_test_net *n)
{
	const struct genlmsghdr h = { .cmd = CTRL_CMD_GETFAMILY, .version = 1 };
	struct ppe_test_dl *d = kunit_kzalloc(n->test, sizeof(*d), GFP_KERNEL);
	struct sk_buff *skb;
	int on = 1;

	KUNIT_ASSERT_NOT_NULL(n->test, d);
	d->n = n;
	d->reply = kunit_kzalloc(n->test, NLMSG_GOODSIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(n->test, d->reply);
	KUNIT_ASSERT_EQ(n->test, sock_create_kern(&init_net, AF_NETLINK, SOCK_RAW, NETLINK_GENERIC,
						  &d->sock), 0);
	KUNIT_ASSERT_EQ(n->test, kunit_add_action_or_reset(n->test, ppe_test_dl_free, d), 0);
	KUNIT_ASSERT_EQ(n->test, d->sock->ops->setsockopt(d->sock, SOL_NETLINK, NETLINK_EXT_ACK,
							  KERNEL_SOCKPTR(&on), sizeof(on)), 0);
	KUNIT_ASSERT_EQ(n->test, d->sock->ops->setsockopt(d->sock, SOL_NETLINK, NETLINK_CAP_ACK,
							  KERNEL_SOCKPTR(&on), sizeof(on)), 0);

	skb = ppe_test_req(n, GENL_ID_CTRL, 0, &h, sizeof(h));
	KUNIT_ASSERT_NOT_NULL(n->test, skb);
	KUNIT_ASSERT_EQ(n->test, nla_put_string(skb, CTRL_ATTR_FAMILY_NAME, DEVLINK_GENL_NAME), 0);
	KUNIT_ASSERT_EQ(n->test, ppe_test_dl_ask(d, skb), 0);
	d->family = nla_get_u16(ppe_test_dl_attr(d, CTRL_ATTR_FAMILY_ID));

	return d;
}

/* The chip names itself. */
static void ppe_test_dl_info(struct kunit *test)
{
	static const struct {
		u32 id;
		const char *chip;
		const char *rev;
	} ids[] = {
		{ 0x00001301, "0x13", "0x01" }, { 0xffff00ff, "0x00", "0xff" },
		{ 0x0001ab10, "0xab", "0x10" },
	};
	struct ppe_test_net *n = ppe_test_net_start(test, 0);
	struct ppe_test_dl *d = ppe_test_dl_start(n);
	const struct nlattr *a, *name, *value;
	unsigned int i, found;
	int left;

	for (i = 0; i < ARRAY_SIZE(ids); i++) {
		n->hw->m->id = ids[i].id;
		KUNIT_ASSERT_EQ(test, ppe_test_dl_ask(d, ppe_test_dl_req(d, DEVLINK_CMD_INFO_GET)),
				0);
		found = 0;
		nlmsg_for_each_attr_type(a, DEVLINK_ATTR_INFO_VERSION_FIXED, d->reply, GENL_HDRLEN,
					 left) {
			name = nla_find_nested(a, DEVLINK_ATTR_INFO_VERSION_NAME);
			value = nla_find_nested(a, DEVLINK_ATTR_INFO_VERSION_VALUE);
			KUNIT_ASSERT_NOT_NULL(test, name);
			KUNIT_ASSERT_NOT_NULL(test, value);
			KUNIT_EXPECT_STREQ(test, nla_data(name), found ? "asic.rev" : "asic.id");
			KUNIT_EXPECT_STREQ(test, nla_data(value), found ? ids[i].rev : ids[i].chip);
			found++;
		}
		KUNIT_EXPECT_EQ(test, found, 2);
	}
	ppe_test_net_stop(n);
}

/* An instance that fills a message up, for another one to have too little room in it */
struct ppe_test_filler {
	char text[NLMSG_GOODSIZE];
};

static int ppe_test_filler_info(struct devlink *devlink, struct devlink_info_req *req,
				struct netlink_ext_ack *extack)
{
	struct ppe_test_filler *f = devlink_priv(devlink);

	return devlink_info_version_fixed_put(req, "text", f->text);
}

static const struct devlink_ops ppe_test_filler_ops = {
	.info_get = ppe_test_filler_info,
};

static void ppe_test_filler_free(void *data)
{
	devlink_unregister(data);
	devlink_free(data);
}

/**
 * struct ppe_test_found - what a dump has of an instance
 * @name: the instance
 * @num: messages about it
 * @versions: versions in all of these
 * @others: messages about others
 */
struct ppe_test_found {
	const char *name;
	unsigned int num;
	unsigned int versions;
	unsigned int others;
};

static void ppe_test_dl_found(void *to, const struct nlmsghdr *nlh)
{
	const struct nlattr *a = nlmsg_find_attr(nlh, GENL_HDRLEN, DEVLINK_ATTR_DEV_NAME);
	struct ppe_test_found *f = to;
	int left;

	if (!a || nla_strcmp(a, f->name)) {
		f->others++;
		return;
	}
	f->num++;
	nlmsg_for_each_attr_type(a, DEVLINK_ATTR_INFO_VERSION_FIXED, nlh, GENL_HDRLEN, left)
		f->versions++;
}

/* A dump of all instances has ours whole, in the next message if one has no room for it. */
static void ppe_test_dl_infos(struct kunit *test)
{
	const struct genlmsghdr h = {
		.cmd = DEVLINK_CMD_INFO_GET, .version = DEVLINK_GENL_VERSION,
	};
	struct ppe_test_filler *f;
	struct ppe_test_found is;
	struct ppe_test_net *n;
	struct ppe_test_dl *d;
	struct devlink *other;
	struct device *dev;
	unsigned int room;
	struct sk_buff *skb;

	/* The one that is there first comes first. */
	dev = kunit_device_register(test, "ppe-test-filler");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	other = devlink_alloc(&ppe_test_filler_ops, sizeof(*f), dev);
	KUNIT_ASSERT_NOT_NULL(test, other);
	devlink_register(other);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ppe_test_filler_free, other), 0);
	f = devlink_priv(other);

	n = ppe_test_net_start(test, 0);
	d = ppe_test_dl_start(n);
	for (room = 100; room < 400; room += NLA_ALIGNTO) {
		memset(f->text, 'x', NLMSG_GOODSIZE - room);
		f->text[NLMSG_GOODSIZE - room] = '\0';
		is = (struct ppe_test_found) { .name = dev_name(n->hw->ppe->dev) };
		skb = ppe_test_req(n, d->family, NLM_F_DUMP, &h, sizeof(h));
		/* A dump ends without an answer. */
		KUNIT_ASSERT_EQ(test, ppe_test_dl_ask_for(d, skb, ppe_test_dl_found, &is),
				-EAGAIN);
		if (!is.others)
			continue;
		KUNIT_EXPECT_EQ_MSG(test, is.num, 1, "room for %u bytes", room);
		KUNIT_EXPECT_EQ_MSG(test, is.versions, 2, "room for %u bytes", room);
	}
	KUNIT_EXPECT_GE(test, is.others, 1);
	ppe_test_net_stop(n);
}

/* What devlink says of a resource */
struct ppe_test_dl_res {
	u64 size;
	u64 used;
};

static struct ppe_test_dl_res ppe_test_dl_res(struct ppe_test_dl *d, const char *name)
{
	const struct nlattr *a, *b, *list;
	struct ppe_test_dl_res r = {};
	int left;

	KUNIT_ASSERT_EQ(d->n->test, ppe_test_dl_ask(d, ppe_test_dl_req(d,
								       DEVLINK_CMD_RESOURCE_DUMP)),
			0);
	list = ppe_test_dl_attr(d, DEVLINK_ATTR_RESOURCE_LIST);
	nla_for_each_nested(a, list, left) {
		b = nla_find_nested(a, DEVLINK_ATTR_RESOURCE_NAME);
		KUNIT_ASSERT_NOT_NULL(d->n->test, b);
		if (nla_strcmp(b, name))
			continue;
		b = nla_find_nested(a, DEVLINK_ATTR_RESOURCE_SIZE);
		KUNIT_ASSERT_NOT_NULL(d->n->test, b);
		r.size = nla_get_u64(b);
		b = nla_find_nested(a, DEVLINK_ATTR_RESOURCE_OCC);
		KUNIT_ASSERT_NOT_NULL(d->n->test, b);
		r.used = nla_get_u64(b);
		return r;
	}
	KUNIT_FAIL(d->n->test, "no resource %s", name);

	return r;
}

static void ppe_test_dl_is(struct ppe_test_dl *d, const char *name, u64 size, u64 used,
			   const char *what)
{
	const struct ppe_test_dl_res r = ppe_test_dl_res(d, name);

	KUNIT_EXPECT_EQ_MSG(d->n->test, r.size, size, "%s: size of %s", what, name);
	KUNIT_EXPECT_EQ_MSG(d->n->test, r.used, used, "%s: %s in use", what, name);
}

/* Addresses that the model has */
static unsigned int ppe_test_dl_fdb(struct ppe_test_net *n)
{
	unsigned int i, num = 0;
	struct ppe_fdb e;

	for (i = 0; i < PPE_FDB_ENTRIES; i++) {
		ppe_unpack_fdb(n->hw->m->fdb[i], &e);
		num += e.valid;
	}

	return num;
}

/* All pools of the driver by their names, and how much of each is taken */
static void ppe_test_dl_resources(struct kunit *test)
{
	static const struct {
		enum ppe_res_id id;
		const char *name;
	} res[] = {
		{ PPE_RES_VSI, "vsi" }, { PPE_RES_XLT_LOOP, "vlan_rule_loop" },
		{ PPE_RES_XLT_TC, "vlan_rule_tc" }, { PPE_RES_XLT_PORT, "vlan_rule_port" },
		{ PPE_RES_ACL_LIST, "classifier_list" }, { PPE_RES_METER, "meter" },
		{ PPE_RES_QUEUE, "queue" }, { PPE_RES_NODE, "scheduler_node" },
		{ PPE_RES_DRR, "drr_list" }, { PPE_RES_VPORT, "virtual_port" },
		{ PPE_RES_NEXTHOP, "nexthop" }, { PPE_RES_EG_L3_IF, "egress_interface" },
		{ PPE_RES_PUB_IP, "public_address" }, { PPE_RES_MY_MAC, "router_mac" },
	};
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(2) | BIT(5), 8);
	struct ppe_test_net *n = t->n;
	struct ppe_test_dl *d = ppe_test_dl_start(n);
	/* A flow of IPv4 takes one entry, one of IPv6 two. The IPQ6018 has half as many. */
	const u32 flows = n->hw->soc == &ppe_soc_ipq8074 ? 4096 : 2048;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_test_side a, w;
	unsigned int i, before;
	int first;

	BUILD_BUG_ON(ARRAY_SIZE(res) != PPE_RES_COUNT);
	for (i = 0; i < ARRAY_SIZE(res); i++) {
		before = ppe_res_used(ppe, res[i].id);
		ppe_test_dl_is(d, res[i].name, ppe->res[res[i].id].count, before, "nothing taken");
		first = ppe_res_get(ppe, res[i].id, 3, 1, "test");
		KUNIT_ASSERT_GE(test, first, 0);
		ppe_test_dl_is(d, res[i].name, ppe->res[res[i].id].count, before + 3, "3 taken");
		ppe_res_put(ppe, res[i].id, first, 3);
	}

	ppe_test_dl_is(d, "fdb", 2048, ppe_test_dl_fdb(n), "no flows");
	ppe_test_dl_is(d, "flow", flows, 0, "no flows");
	ppe_test_dl_is(d, "pppoe_session", 16, 0, "no flows");
	a = ppe_test_port_side(t, 1, 1, 0, 0);
	for (i = 1; i <= 3; i++) {
		w = ppe_test_port_side(t, 5, 1 + i, 0, 0x100 + i);
		ppe_test_flow_new(t, &a, &w, i & 1, IPPROTO_UDP, PPE_TEST_ROUTE);
		ppe_test_flow_check(t, "in a session");
		ppe_test_dl_is(d, "flow", flows, 2 * i, "flows in sessions");
		ppe_test_dl_is(d, "pppoe_session", 16, i, "flows in sessions");
	}
	ppe_test_flows_empty(t);
	ppe_test_dl_is(d, "flow", flows, 0, "the flows are gone");
	ppe_test_dl_is(d, "pppoe_session", 16, 0, "the flows are gone");
	ppe_test_flows_stop(t);
}

/* Addresses that come and go */
static void ppe_test_dl_addresses(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, BIT(1) | BIT(2));
	struct ppe_test_dl *d = ppe_test_dl_start(n);
	struct net_device *br = ppe_test_bridge(n, 1, false, false);
	u8 mac[ETH_ALEN] = { 0x02, 0, 0, 0, 0x55, 0 };
	unsigned int i, before;

	ppe_test_join(n, ppe_test_net_port(n, 1), br);
	ppe_test_settled(n);
	before = ppe_test_dl_fdb(n);
	ppe_test_dl_is(d, "fdb", 2048, before, "a bridge");
	for (i = 1; i <= 20; i++) {
		mac[5] = i;
		KUNIT_ASSERT_EQ(test, ppe_test_fdb(n, ppe_test_net_port(n, 1), mac, 0,
						   NUD_NOARP), 0);
	}
	ppe_test_settled(n);
	KUNIT_EXPECT_EQ(test, ppe_test_dl_fdb(n), before + 20);
	ppe_test_dl_is(d, "fdb", 2048, before + 20, "20 addresses");
	ppe_test_net_stop(n);
}

static struct sk_buff *ppe_test_sb_req(struct ppe_test_dl *d, u8 cmd)
{
	struct sk_buff *skb = ppe_test_dl_req(d, cmd);

	KUNIT_ASSERT_EQ(d->n->test, nla_put_u32(skb, DEVLINK_ATTR_SB_INDEX, 0), 0);

	return skb;
}

static int ppe_test_sb_do(struct ppe_test_dl *d, u8 cmd)
{
	return ppe_test_dl_ask(d, ppe_test_sb_req(d, cmd));
}

/* How full a pool or a queue of a port is, in bytes */
struct ppe_test_occ {
	u16 pool;
	u32 threshold;
	u32 now;
	u32 max;
};

static struct ppe_test_occ ppe_test_occ(struct ppe_test_dl *d)
{
	return (struct ppe_test_occ) {
		.pool = nla_get_u16(ppe_test_dl_attr(d, DEVLINK_ATTR_SB_POOL_INDEX)),
		.threshold = nla_get_u32(ppe_test_dl_attr(d, DEVLINK_ATTR_SB_THRESHOLD)),
		.now = nla_get_u32(ppe_test_dl_attr(d, DEVLINK_ATTR_SB_OCC_CUR)),
		.max = nla_get_u32(ppe_test_dl_attr(d, DEVLINK_ATTR_SB_OCC_MAX)),
	};
}

static struct ppe_test_occ ppe_test_port_pool(struct ppe_test_dl *d, unsigned int port, u16 pool)
{
	struct sk_buff *skb = ppe_test_sb_req(d, DEVLINK_CMD_SB_PORT_POOL_GET);

	KUNIT_ASSERT_EQ(d->n->test, nla_put_u32(skb, DEVLINK_ATTR_PORT_INDEX, port), 0);
	KUNIT_ASSERT_EQ(d->n->test, nla_put_u16(skb, DEVLINK_ATTR_SB_POOL_INDEX, pool), 0);
	KUNIT_ASSERT_EQ(d->n->test, ppe_test_dl_ask(d, skb), 0);

	return ppe_test_occ(d);
}

static struct ppe_test_occ ppe_test_port_tc(struct ppe_test_dl *d, unsigned int port, bool in,
					    u16 tc)
{
	struct sk_buff *skb = ppe_test_sb_req(d, DEVLINK_CMD_SB_TC_POOL_BIND_GET);

	KUNIT_ASSERT_EQ(d->n->test, nla_put_u32(skb, DEVLINK_ATTR_PORT_INDEX, port), 0);
	KUNIT_ASSERT_EQ(d->n->test, nla_put_u8(skb, DEVLINK_ATTR_SB_POOL_TYPE,
					       in ? DEVLINK_SB_POOL_TYPE_INGRESS :
						    DEVLINK_SB_POOL_TYPE_EGRESS), 0);
	KUNIT_ASSERT_EQ(d->n->test, nla_put_u16(skb, DEVLINK_ATTR_SB_TC_INDEX, tc), 0);
	KUNIT_ASSERT_EQ(d->n->test, ppe_test_dl_ask(d, skb), 0);

	return ppe_test_occ(d);
}

/* Buffers in use, as a test has set them: of what arrived at a port, and of its queues */
struct ppe_test_fill {
	u32 in;
	u32 out[8];
};

static void ppe_test_fill_ports(struct ppe_test_dl *d, struct ppe_test_fill *f, unsigned int turn)
{
	struct ppe_test_net *n = d->n;
	struct ppe *ppe = n->hw->ppe;
	struct ppe_port *port;
	unsigned int tc, first;

	for_each_ppe_port(ppe, port) {
		first = port->queues.set.first;
		f[port->id].in = 1 + port->id * 10 + turn * 5;
		/* The counters of ports come behind 7 others, see bm_port in qca-ssdk. */
		*ppe_model_entry(n->hw->m, PPE_TBL_BM_CNT, 7 + port->id) = f[port->id].in;
		for (tc = 0; tc < 8; tc++) {
			f[port->id].out[tc] = port->id * 8 + tc + turn * 100;
			*ppe_model_entry(n->hw->m, PPE_TBL_AC_UNI_CNT, first + tc) =
				f[port->id].out[tc];
		}
	}
}

/* The packet memory: pools, what a port may take of them and what it has */
static void ppe_test_dl_memory(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, BIT(1));
	struct ppe_test_dl *d = ppe_test_dl_start(n);
	struct ppe *ppe = n->hw->ppe;
	struct ppe_test_fill fill[2][PPE_PORTS] = {};
	struct ppe_test_occ o;
	struct ppe_ac_grp grp;
	struct ppe_ac_uni uni;
	struct ppe_bm_port_fc fc;
	struct ppe_port *port;
	unsigned int i, tc, turn, now, sum[5];
	struct sk_buff *skb;

	KUNIT_ASSERT_EQ(test, ppe_test_dl_ask(d, ppe_test_sb_req(d, DEVLINK_CMD_SB_GET)), 0);
	KUNIT_EXPECT_EQ(test, nla_get_u32(ppe_test_dl_attr(d, DEVLINK_ATTR_SB_SIZE)),
			ppe->soc->buffers * 256);
	KUNIT_EXPECT_EQ(test, nla_get_u16(ppe_test_dl_attr(d, DEVLINK_ATTR_SB_INGRESS_POOL_COUNT)),
			1);
	KUNIT_EXPECT_EQ(test, nla_get_u16(ppe_test_dl_attr(d, DEVLINK_ATTR_SB_EGRESS_POOL_COUNT)),
			4);
	KUNIT_EXPECT_EQ(test, nla_get_u16(ppe_test_dl_attr(d, DEVLINK_ATTR_SB_INGRESS_TC_COUNT)),
			1);
	KUNIT_EXPECT_EQ(test, nla_get_u16(ppe_test_dl_attr(d, DEVLINK_ATTR_SB_EGRESS_TC_COUNT)), 8);

	for (i = 0; i < 5; i++) {
		skb = ppe_test_sb_req(d, DEVLINK_CMD_SB_POOL_GET);
		KUNIT_ASSERT_EQ(test, nla_put_u16(skb, DEVLINK_ATTR_SB_POOL_INDEX, i), 0);
		KUNIT_ASSERT_EQ(test, ppe_test_dl_ask(d, skb), 0);
		KUNIT_EXPECT_EQ(test, nla_get_u8(ppe_test_dl_attr(d, DEVLINK_ATTR_SB_POOL_TYPE)),
				i ? DEVLINK_SB_POOL_TYPE_EGRESS : DEVLINK_SB_POOL_TYPE_INGRESS);
		KUNIT_EXPECT_EQ(test, ppe_test_dl_num(d, DEVLINK_ATTR_SB_POOL_THRESHOLD_TYPE),
				DEVLINK_SB_THRESHOLD_TYPE_DYNAMIC);
		KUNIT_EXPECT_EQ(test, ppe_test_dl_num(d, DEVLINK_ATTR_SB_POOL_CELL_SIZE), 256);
		if (i) {
			ppe_unpack_ac_grp(ppe_model_entry(n->hw->m, PPE_TBL_AC_GRP, i - 1), &grp);
			now = grp.limit;
		} else {
			now = *ppe_model_entry(n->hw->m, PPE_TBL_BM_SHARED, 0);
		}
		KUNIT_EXPECT_EQ_MSG(test, ppe_test_dl_num(d, DEVLINK_ATTR_SB_POOL_SIZE), now * 256,
				    "pool %u", i);
	}

	/* Nobody has looked yet, then twice, and the most is what was seen before. */
	for (turn = 0; turn < 4; turn++) {
		if (turn == 1 || turn == 2) {
			ppe_test_fill_ports(d, fill[0], turn == 1 ? 1 : 0);
			if (turn == 1)
				memcpy(fill[1], fill[0], sizeof(fill[0]));
			KUNIT_ASSERT_EQ(test, ppe_test_sb_do(d, DEVLINK_CMD_SB_OCC_SNAPSHOT), 0);
		} else if (turn == 3) {
			KUNIT_ASSERT_EQ(test, ppe_test_sb_do(d, DEVLINK_CMD_SB_OCC_MAX_CLEAR), 0);
			memset(fill, 0, sizeof(fill));
		}
		for_each_ppe_port(ppe, port) {
			const struct ppe_test_fill *f = &fill[0][port->id];
			const struct ppe_test_fill *most = &fill[1][port->id];

			ppe_unpack_bm_port_fc(ppe_model_entry(n->hw->m, PPE_TBL_BM_PORT_FC,
							      7 + port->id), &fc);
			for (i = 0; i < 2; i++) {
				o = i ? ppe_test_port_tc(d, port->id, true, 0) :
					ppe_test_port_pool(d, port->id, 0);
				KUNIT_EXPECT_EQ(test, o.pool, 0);
				KUNIT_EXPECT_EQ(test, o.threshold, fc.weight);
				KUNIT_EXPECT_EQ_MSG(test, o.now, f->in * 256, "turn %u, port %u",
						    turn, port->id);
				KUNIT_EXPECT_EQ_MSG(test, o.max, most->in * 256,
						    "turn %u, port %u", turn, port->id);
			}
			memset(sum, 0, sizeof(sum));
			for (tc = 0; tc < 8; tc++) {
				ppe_unpack_ac_uni(ppe_model_entry(n->hw->m, PPE_TBL_AC_UNI,
								  port->queues.set.first + tc),
						  &uni);
				o = ppe_test_port_tc(d, port->id, false, tc);
				KUNIT_EXPECT_EQ(test, o.pool, 1 + uni.group);
				KUNIT_EXPECT_EQ(test, o.threshold, uni.weight);
				KUNIT_EXPECT_EQ_MSG(test, o.now, f->out[tc] * 256,
						    "turn %u, port %u, queue %u", turn, port->id,
						    tc);
				KUNIT_EXPECT_EQ_MSG(test, o.max, most->out[tc] * 256,
						    "turn %u, port %u, queue %u", turn, port->id,
						    tc);
				if (o.pool < ARRAY_SIZE(sum))
					sum[o.pool] += o.now;
			}
			for (i = 1; i < ARRAY_SIZE(sum); i++) {
				o = ppe_test_port_pool(d, port->id, i);
				KUNIT_EXPECT_EQ(test, o.threshold, 0);
				KUNIT_EXPECT_EQ_MSG(test, o.now, sum[i],
						    "turn %u, port %u, pool %u", turn, port->id, i);
			}
		}
	}
	/* Nothing waits any more. */
	for_each_ppe_port(ppe, port) {
		*ppe_model_entry(n->hw->m, PPE_TBL_BM_CNT, 7 + port->id) = 0;
		for (tc = 0; tc < 8; tc++)
			*ppe_model_entry(n->hw->m, PPE_TBL_AC_UNI_CNT,
					 port->queues.set.first + tc) = 0;
	}
	ppe_test_net_stop(n);
}

/* A port for each device, and all of them are of one switch. */
static void ppe_test_dl_ports(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, 0);
	struct ppe_test_dl *d = ppe_test_dl_start(n);
	const char *name = dev_name(n->hw->ppe->dev);
	struct netdev_phys_item_id id;
	unsigned int i, num = 0;
	struct net_device *dev;
	struct sk_buff *skb;
	int ret;

	for (i = 0; i < PPE_PORTS; i++) {
		skb = ppe_test_dl_req(d, DEVLINK_CMD_PORT_GET);
		KUNIT_ASSERT_EQ(test, nla_put_u32(skb, DEVLINK_ATTR_PORT_INDEX, i), 0);
		ret = ppe_test_dl_ask(d, skb);
		dev = n->hw->ppe->ports[i];
		if (!dev) {
			KUNIT_EXPECT_EQ(test, ret, -ENODEV);
			continue;
		}
		num++;
		KUNIT_ASSERT_EQ_MSG(test, ret, 0, "port %u", i);
		KUNIT_EXPECT_EQ(test, nla_get_u32(ppe_test_dl_attr(d, DEVLINK_ATTR_PORT_NUMBER)),
				i);
		KUNIT_EXPECT_EQ(test, nla_get_u16(ppe_test_dl_attr(d, DEVLINK_ATTR_PORT_FLAVOUR)),
				DEVLINK_PORT_FLAVOUR_PHYSICAL);
		KUNIT_EXPECT_EQ(test, ppe_test_dl_num(d, DEVLINK_ATTR_PORT_NETDEV_IFINDEX),
				dev->ifindex);
		KUNIT_ASSERT_EQ(test, netif_get_port_parent_id(dev, &id, false), 0);
		KUNIT_EXPECT_EQ(test, id.id_len, min(strlen(name), sizeof(id.id)));
		KUNIT_EXPECT_MEMEQ(test, id.id, name, id.id_len);
	}
	KUNIT_EXPECT_GT(test, num, 3);
	ppe_test_net_stop(n);
}

/* The health of the engine as devlink tells it */
struct ppe_test_health {
	u8 state;
	u64 errors;
	u64 recovers;
};

static struct sk_buff *ppe_test_health_req(struct ppe_test_dl *d, const char *name, u8 cmd)
{
	struct sk_buff *skb = ppe_test_dl_req(d, cmd);

	KUNIT_ASSERT_EQ(d->n->test, nla_put_string(skb, DEVLINK_ATTR_HEALTH_REPORTER_NAME, name),
			0);

	return skb;
}

static int ppe_test_health_do(struct ppe_test_dl *d, const char *name, u8 cmd)
{
	return ppe_test_dl_ask(d, ppe_test_health_req(d, name, cmd));
}

static struct ppe_test_health ppe_test_health(struct ppe_test_dl *d, const char *name)
{
	const struct nlattr *a, *state, *errors, *recovers;

	KUNIT_ASSERT_EQ(d->n->test,
			ppe_test_health_do(d, name, DEVLINK_CMD_HEALTH_REPORTER_GET), 0);
	a = ppe_test_dl_attr(d, DEVLINK_ATTR_HEALTH_REPORTER);
	state = nla_find_nested(a, DEVLINK_ATTR_HEALTH_REPORTER_STATE);
	errors = nla_find_nested(a, DEVLINK_ATTR_HEALTH_REPORTER_ERR_COUNT);
	recovers = nla_find_nested(a, DEVLINK_ATTR_HEALTH_REPORTER_RECOVER_COUNT);
	KUNIT_ASSERT_TRUE(d->n->test, state && errors && recovers);

	return (struct ppe_test_health) {
		.state = nla_get_u8(state),
		.errors = nla_get_u64(errors),
		.recovers = nla_get_u64(recovers),
	};
}

/* What nss-dp calls the causes, in edma_regs.h, by their bits */
static const char * const ppe_test_causes[2][9] = {
	{
		"bus_read_error",		/* AXI_RD_ERR */
		"bus_write_error",		/* AXI_WR_ERR */
		"receive_fifo_full",		/* RX_DESC_FIFO_FULL */
		"receive_buffer_size",		/* RX_ERR_BUF_SIZE */
		"transmit_memory_full",		/* TX_SRAM_FULL */
		"completion_memory_full",	/* TX_CMPL_BUF_FULL */
		"frame_too_long",		/* PKT_LEN_LA_64K */
		"frame_too_short",		/* PKT_LEN_LE_40 */
		"frame_and_buffer_length_differ",	/* DATA_LEN_ERR */
	}, {
		"bus_read_error", "bus_write_error", "receive_fifo_full", "receive_buffer_size",
		"transmit_memory_full", "completion_memory_full",
		"frame_and_buffer_length_differ",	/* DATA_LEN_ERR */
		"transmit_timeout",			/* TX_TIMEOUT */
	},
};

/* What a list of rings has: one line for each that has moved something */
struct ppe_test_ring_list {
	bool sent;
	unsigned int num;
	unsigned int ring;
};

static u32 ppe_test_ring_moved(struct ppe_test_dl *d, bool sent, unsigned int ring)
{
	return *ppe_model_reg(d->n->hw->m, sent ? EDMA_TX_CNT(ring) : EDMA_RX_CNT(ring));
}

static void ppe_test_rings_end(struct ppe_test_dl *d, const struct ppe_test_ring_list *l)
{
	const struct ppe_soc *soc = d->n->hw->soc;
	unsigned int i, want = 0;

	for (i = 0; i < (l->sent ? soc->edma.txdesc_rings : soc->edma.rxdesc_rings); i++)
		want += !!ppe_test_ring_moved(d, l->sent, i);
	KUNIT_EXPECT_EQ_MSG(d->n->test, l->num, want, "rings that %s",
			    l->sent ? "sent" : "received");
}

/* The times that each cause was reported are those of @times. */
static void ppe_test_diagnosed(struct ppe_test_dl *d, const u32 *times)
{
	struct ppe_test_ring_list list[2] = { {}, { .sent = true } }, *l = NULL;
	const char *name = "";
	bool first = d->n->hw->soc == &ppe_soc_ipq8074;
	const char * const *names = ppe_test_causes[!first];
	const struct nlattr *a, *all;
	unsigned int named = 0, num = 0;
	int left;

	KUNIT_ASSERT_EQ(d->n->test,
			ppe_test_health_do(d, "dma", DEVLINK_CMD_HEALTH_REPORTER_DIAGNOSE), 0);
	all = ppe_test_dl_attr(d, DEVLINK_ATTR_FMSG);
	nla_for_each_nested(a, all, left) {
		if (nla_type(a) == DEVLINK_ATTR_FMSG_OBJ_NAME) {
			name = nla_data(a);
			if (!strcmp(name, "received") || !strcmp(name, "sent")) {
				l = &list[*name == 's'];
				continue;
			}
			if (l)
				continue;
			KUNIT_ASSERT_LT(d->n->test, named, first ? 9 : 8);
			KUNIT_EXPECT_STREQ(d->n->test, name, names[named]);
			named++;
		} else if (nla_type(a) == DEVLINK_ATTR_FMSG_OBJ_VALUE_DATA && l) {
			if (!strcmp(name, "ring")) {
				l->ring = nla_get_u32(a);
				l->num++;
				continue;
			}
			KUNIT_EXPECT_STREQ(d->n->test, name, "frames");
			KUNIT_EXPECT_EQ_MSG(d->n->test, nla_get_u32(a),
					    ppe_test_ring_moved(d, l->sent, l->ring),
					    "ring %u", l->ring);
		} else if (nla_type(a) == DEVLINK_ATTR_FMSG_OBJ_VALUE_DATA) {
			KUNIT_EXPECT_EQ_MSG(d->n->test, nla_get_u32(a), times[num], "%s",
					    names[num]);
			num++;
		}
	}
	KUNIT_EXPECT_EQ(d->n->test, named, first ? 9 : 8);
	KUNIT_EXPECT_EQ(d->n->test, num, named);
	ppe_test_rings_end(d, &list[0]);
	ppe_test_rings_end(d, &list[1]);
}

/* The engine has stopped, was reported and runs again. */
static bool ppe_test_well_again(struct ppe_test_net *n, unsigned int resets)
{
	return ppe_test_wait(READ_ONCE(n->hw->m->edma.resets) > resets &&
			     !READ_ONCE(n->hw->ppe->edma->dead));
}

/* An error, a recovery on demand and the test that breaks the engine */
static void ppe_test_dl_health(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, BIT(1));
	struct ppe_test_dl *d = ppe_test_dl_start(n);
	struct ppe_model *m = n->hw->m;
	struct ppe_test_health h;
	unsigned int resets, i;
	u8 *buf = kunit_kzalloc(test, 100, GFP_KERNEL);
	const struct ppe_model_rx info = { .port = 1 };
	u32 times[9] = {};
	struct sk_buff *skb;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	h = ppe_test_health(d, "dma");
	KUNIT_EXPECT_EQ(test, h.state, 0);
	KUNIT_EXPECT_EQ(test, h.errors, 0);
	ppe_test_diagnosed(d, times);
	/* The first ring and the last one, and a count that is about to wrap */
	*ppe_model_reg(m, EDMA_RX_CNT(0)) = 1;
	*ppe_model_reg(m, EDMA_RX_CNT(n->hw->soc->edma.rxdesc_rings - 1)) = 1000;
	*ppe_model_reg(m, EDMA_TX_CNT(n->hw->soc->edma.txdesc_rings - 1)) = U32_MAX;
	ppe_test_diagnosed(d, times);

	/* On demand, with nothing wrong */
	resets = m->edma.resets;
	KUNIT_EXPECT_EQ(test,
			ppe_test_health_do(d, "dma", DEVLINK_CMD_HEALTH_REPORTER_RECOVER), 0);
	KUNIT_EXPECT_EQ(test, m->edma.resets, resets);

	for (i = 1; i <= 3; i++) {
		resets = m->edma.resets;
		m->edma.no_rx = true;
		ppe_model_edma_error(m, BIT(0));
		KUNIT_EXPECT_TRUE(test, ppe_test_well_again(n, resets));
		times[0]++;
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_health(d, "dma").recovers == i));
		h = ppe_test_health(d, "dma");
		KUNIT_EXPECT_EQ(test, h.state, 0);
		KUNIT_EXPECT_EQ(test, h.errors, i);
		ppe_test_diagnosed(d, times);
	}
	/* One that it goes on after is counted, and no failure. */
	ppe_model_edma_error(m, BIT(2));
	times[2]++;
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(READ_ONCE(n->hw->ppe->edma->misc[2])));
	ppe_test_hw_sync(n->hw);
	ppe_test_diagnosed(d, times);
	KUNIT_EXPECT_EQ(test, ppe_test_health(d, "dma").errors, 3);

	/* Without the way back it stays as it is, until it is told to. */
	skb = ppe_test_health_req(d, "dma", DEVLINK_CMD_HEALTH_REPORTER_SET);
	KUNIT_ASSERT_EQ(test, nla_put_u8(skb, DEVLINK_ATTR_HEALTH_REPORTER_AUTO_RECOVER, 0), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_dl_ask(d, skb), 0);
	resets = m->edma.resets;
	m->edma.no_rx = true;
	ppe_model_edma_error(m, BIT(1));
	times[1]++;
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_health(d, "dma").errors == 4));
	h = ppe_test_health(d, "dma");
	KUNIT_EXPECT_EQ(test, h.state, 1);
	KUNIT_EXPECT_EQ(test, h.recovers, 3);
	KUNIT_EXPECT_EQ(test, m->edma.resets, resets);
	KUNIT_EXPECT_EQ(test,
			ppe_test_health_do(d, "dma", DEVLINK_CMD_HEALTH_REPORTER_RECOVER), 0);
	KUNIT_EXPECT_EQ(test, m->edma.resets, resets + PPE_TEST_RESTART);
	KUNIT_EXPECT_EQ(test, ppe_test_health(d, "dma").state, 0);

	/* Or until the last port goes and the first one comes. */
	m->edma.no_rx = true;
	ppe_model_edma_error(m, BIT(1));
	times[1]++;
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_health(d, "dma").errors == 5));
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, 1), false), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_health(d, "dma").state, 1);
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, 1), true), 0);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(!ppe_test_health(d, "dma").state));
	KUNIT_EXPECT_EQ(test, ppe_test_health(d, "dma").recovers, 4);
	ppe_test_links(n);
	ppe_test_diagnosed(d, times);
	skb = ppe_test_health_req(d, "dma", DEVLINK_CMD_HEALTH_REPORTER_SET);
	KUNIT_ASSERT_EQ(test, nla_put_u8(skb, DEVLINK_ATTR_HEALTH_REPORTER_AUTO_RECOVER, 1), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_dl_ask(d, skb), 0);

	/* The test op breaks it for real, when it gets to the last buffer of the ring. */
	m->edma.may_break = true;
	resets = m->edma.resets;
	KUNIT_EXPECT_EQ(test,
			ppe_test_health_do(d, "dma", DEVLINK_CMD_HEALTH_REPORTER_TEST), 0);
	for (i = 0; i < 10000 && READ_ONCE(m->edma.resets) == resets; i++)
		if (!ppe_model_edma_rx(m, PPE_HOST_RXDESC(0), buf, 100, &info))
			usleep_range(50, 100);
	KUNIT_EXPECT_GT(test, i, n->hw->ppe->edma->rx_size / 2);
	KUNIT_EXPECT_TRUE(test, ppe_test_well_again(n, resets));
	times[3]++;
	ppe_test_diagnosed(d, times);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_health(d, "dma").recovers == 5));
	m->edma.may_break = false;

	/* Nothing runs without a port. */
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, 1), false), 0);
	resets = m->edma.resets;
	KUNIT_EXPECT_EQ(test,
			ppe_test_health_do(d, "dma", DEVLINK_CMD_HEALTH_REPORTER_TEST), -ENETDOWN);
	KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(n->why, "all ports are down"), "%s", n->why);
	KUNIT_EXPECT_EQ(test,
			ppe_test_health_do(d, "dma", DEVLINK_CMD_HEALTH_REPORTER_RECOVER), 0);
	KUNIT_EXPECT_EQ(test, m->edma.resets, resets);
	KUNIT_ASSERT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, 1), true), 0);
	ppe_test_net_stop(n);
}

/**
 * struct ppe_test_trap - what devlink says of a trap
 * @group: its group
 * @generic: the kernel has the name
 * @type: DEVLINK_TRAP_TYPE_*
 * @action: DEVLINK_TRAP_ACTION_*
 * @packets: that the host has seen
 * @bytes: of these
 * @dropped: that the switch has dropped
 */
struct ppe_test_trap {
	char group[16];
	bool generic;
	u8 type;
	u8 action;
	u64 packets;
	u64 bytes;
	u64 dropped;
};

static struct ppe_test_trap ppe_test_trap(struct ppe_test_dl *d, const char *name)
{
	const struct nlattr *stats, *packets, *bytes, *dropped;
	struct sk_buff *skb = ppe_test_dl_req(d, DEVLINK_CMD_TRAP_GET);
	struct ppe_test_trap t = {};

	KUNIT_ASSERT_EQ(d->n->test, nla_put_string(skb, DEVLINK_ATTR_TRAP_NAME, name), 0);
	KUNIT_ASSERT_EQ_MSG(d->n->test, ppe_test_dl_ask(d, skb), 0, "%s", name);
	nla_strscpy(t.group, ppe_test_dl_attr(d, DEVLINK_ATTR_TRAP_GROUP_NAME), sizeof(t.group));
	t.generic = nlmsg_find_attr(d->reply, GENL_HDRLEN, DEVLINK_ATTR_TRAP_GENERIC);
	t.type = ppe_test_dl_num(d, DEVLINK_ATTR_TRAP_TYPE);
	t.action = ppe_test_dl_num(d, DEVLINK_ATTR_TRAP_ACTION);
	stats = ppe_test_dl_attr(d, DEVLINK_ATTR_STATS);
	packets = nla_find_nested(stats, DEVLINK_ATTR_STATS_RX_PACKETS);
	bytes = nla_find_nested(stats, DEVLINK_ATTR_STATS_RX_BYTES);
	dropped = nla_find_nested(stats, DEVLINK_ATTR_STATS_RX_DROPPED);
	KUNIT_ASSERT_TRUE(d->n->test, packets && bytes && dropped);
	t.packets = nla_get_u64(packets);
	t.bytes = nla_get_u64(bytes);
	t.dropped = nla_get_u64(dropped);

	return t;
}

static int ppe_test_trap_set(struct ppe_test_dl *d, const char *name, u8 action)
{
	struct sk_buff *skb = ppe_test_dl_req(d, DEVLINK_CMD_TRAP_SET);

	KUNIT_ASSERT_EQ(d->n->test, nla_put_string(skb, DEVLINK_ATTR_TRAP_NAME, name), 0);
	KUNIT_ASSERT_EQ(d->n->test, nla_put_u8(skb, DEVLINK_ATTR_TRAP_ACTION, action), 0);

	return ppe_test_dl_ask(d, skb);
}

/*
 * The counters of the switch by the name of the trap that has them. A reason is the
 * place of its DROP_CODE_* in nss_ppe_strings.c of nss-drv.
 */
static const struct {
	const char *name;
	const char *group;
	bool generic;
	u8 reasons[10];
} ppe_test_traps[] = {
	/*
	 * IPV4_WRONG_VER, SMALL_IHL, HDR_INCOMPLETE, BAD_TOTAL_LEN, DATA_INCOMPLETE,
	 * CHECKSUM_ERR, IPV6_WRONG_VER, HDR_INCOMPLETE, DATA_INCOMPLETE
	 */
	{ "ip_header_corrupted", "l3_drops", true, { 5, 6, 8, 9, 10, 15, 22, 23, 25 } },
	/* IPV4_PING_OF_DEATH, LAND_ATTACK, IPV6_LAND_ATTACK, PING_OF_DEATH */
	{ "forged_ip_hdr", "l3_drops", false, { 12, 18, 30, 32 } },
	/* IN_VLAN_FILTER_ACTION, IN_VLAN_XLT_MISS */
	{ "ingress_vlan_filter", "l2_drops", true, { 108, 109 } },
	/* STG_IN_FILTER */
	{ "ingress_spanning_tree_filter", "l2_drops", true, { 115 } },
	/* MC_BC_SA */
	{ "source_mac_is_multicast", "l2_drops", true, { 113 } },
	/* EG_VLAN_FILTER_DROP, NO_DESTINATION, STG_EG_FILTER */
	{ "port_list_is_empty", "l2_drops", true, { 110, 114, 116 } },
	/* L2_EXP_MRU_FAIL, L2_EXP_MTU_FAIL, L3_EXP_MTU_FAIL, L3_EXP_MRU_FAIL, L3_EXP_MTU_DF_FAIL */
	{ "too_long", "l2_drops", false, { 79, 80, 82, 83, 91 } },
	/* SOURCE_FILTER_FAIL, ISOLATION */
	{ "port_isolation", "l2_drops", false, { 117, 124 } },
	/* TX_EN_FAIL */
	{ "port_down", "l2_drops", false, { 119 } },
	/* POLICER */
	{ "storm_limit", "l2_drops", false, { 127 } },
	/* ACL_PRE_ACTION, ACL_POST_ACTION */
	{ "ingress_flow_action_drop", "acl_drops", true, { 111, 112 } },
	/* All others but NONE and PAUSE_FRAME, which are no loss */
	{ "other", "l2_drops", false },
};

static unsigned int ppe_test_trap_of(unsigned int reason)
{
	unsigned int i, k;

	for (i = 0; i < ARRAY_SIZE(ppe_test_traps) - 1; i++)
		for (k = 0; k < 10; k++)
			if (ppe_test_traps[i].reasons[k] == reason)
				return i;

	return i;
}

/* Each counter of a dropped frame is that of one trap and of one port, also after a wrap. */
static void ppe_test_dl_trap_counts(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, BIT(1) | BIT(2));
	struct ppe_test_dl *d = ppe_test_dl_start(n);
	struct ppe_model *m = n->hw->m;
	unsigned int i, k, p, round, num = ARRAY_SIZE(ppe_test_traps);
	u64 (*want)[PPE_PORTS], sum;
	struct ppe_test_trap t;
	u32 *cnt, add, early;

	want = kunit_kcalloc(test, num, sizeof(*want), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, want);
	for (round = 0; round < 3; round++) {
		for (i = 0; i < 128; i++)
			for (p = 0; p < PPE_PORTS; p++) {
				cnt = ppe_model_entry(m, PPE_TBL_CODE_CNT, 256 + i * 8 + p);
				/*
				 * The second time all of them wrap, one after the other: a
				 * port does not drop 2^32 frames between two looks.
				 */
				add = round == 1 ? 0xffffff00 : 1 + i * 8 + p;
				WRITE_ONCE(*cnt, *cnt + add);
				if (i && i != 122)
					want[ppe_test_trap_of(i)][p] += add;
				if (round == 1 && p == PPE_PORTS - 1)
					ppe_trap_fold(n->hw->ppe);
			}
		for (i = 0; i < num; i++) {
			t = ppe_test_trap(d, ppe_test_traps[i].name);
			KUNIT_EXPECT_STREQ(test, t.group, ppe_test_traps[i].group);
			KUNIT_EXPECT_EQ(test, t.generic, ppe_test_traps[i].generic);
			KUNIT_EXPECT_EQ(test, t.type, DEVLINK_TRAP_TYPE_DROP);
			KUNIT_EXPECT_EQ(test, t.action, DEVLINK_TRAP_ACTION_DROP);
			KUNIT_EXPECT_EQ(test, t.packets, 0);
			for (p = 0, sum = 0; p < PPE_PORTS; p++)
				sum += want[i][p];
			KUNIT_EXPECT_EQ_MSG(test, t.dropped, sum, "%s, round %u",
					    ppe_test_traps[i].name, round);
			for (p = 1; p <= 2; p++)
				KUNIT_EXPECT_EQ_MSG(test,
						    ppe_test_port_stat(n, p, "drop_",
								       ppe_test_traps[i].name),
						    want[i][p], "%s, port %u",
						    ppe_test_traps[i].name, p);
		}
	}

	/*
	 * What the queues drop. A queue has six counters. The three of a queue for copies,
	 * which has no early detection, are like the last ones of these, as qca-ssdk has
	 * them in adpt_hppe_queue_counter_get(). The host has 16 of those queues, and a
	 * port 4.
	 */
	for (round = 0; round < 2; round++) {
		early = ppe_test_trap(d, "early_drop").dropped;
		sum = ppe_test_trap(d, "tail_drop").dropped;
		for (k = 0; k < 2; k++)
			for (i = 0; i < 6; i++)
				*ppe_model_entry(m, PPE_TBL_UNI_DROP_CNT,
						 (k ? 255 : 0) * 6 + i) += 1 << (k * 6 + i);
		*ppe_model_entry(m, PPE_TBL_MUL_DROP_CNT, 0) += 1 << 12;
		*ppe_model_entry(m, PPE_TBL_MUL_DROP_CNT, 47) += 1 << 13;
		*ppe_model_entry(m, PPE_TBL_MUL_DROP_CNT, 7 * 256 + 11) += 1 << 14;
		KUNIT_EXPECT_EQ(test, ppe_test_trap(d, "early_drop").dropped - early,
				0x7 << 6 | 0x7);
		KUNIT_EXPECT_EQ(test, ppe_test_trap(d, "tail_drop").dropped - sum,
				0x7000 | 0x7 << 9 | 0x7 << 3);
	}
	t = ppe_test_trap(d, "early_drop");
	KUNIT_EXPECT_STREQ(test, t.group, "buffer_drops");
	KUNIT_EXPECT_TRUE(test, t.generic);
	ppe_test_net_stop(n);
}

/* The host can have what is broken or forged, to look at it. The stack never sees it. */
static void ppe_test_dl_trap_action(struct kunit *test)
{
	static const struct ppe_test_odd sum = {
		"with a bad checksum", .bad_sum = true, .drop = true,
	};
	struct ppe_test_flows *t = ppe_test_flows_ports(test, BIT(1) | BIT(5), 1);
	struct ppe_test_side a = ppe_test_port_side(t, 1, 1, 0, 0);
	struct ppe_test_side b = ppe_test_port_side(t, 5, 2, 0, 0);
	struct ppe_test_dl *d = ppe_test_dl_start(t->n);
	struct ppe_model *m = t->n->hw->m;
	struct ppe_test_conn *c;
	struct ppe_test_trap is;
	struct ppe_model_fwd f;
	unsigned int i, k, len;
	u64 bytes = 0;
	int ret;
	u32 cmd;

	c = ppe_test_flow_new(t, &a, &b, false, IPPROTO_UDP, PPE_TEST_SNAT);
	ppe_test_flow_check(t, "before");
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, ppe_test_trap_set(d, "ip_header_corrupted",
							DEVLINK_TRAP_ACTION_TRAP), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_trap(d, "ip_header_corrupted").action,
				DEVLINK_TRAP_ACTION_TRAP);
		for (k = 1; k <= 68; k++) {
			cmd = *ppe_model_entry(m, PPE_TBL_L3_EXCEP_CMD, k - 1);
			if (ppe_test_trap_of(k) == 0)
				KUNIT_EXPECT_EQ_MSG(test, cmd, PPE_CMD_TO_CPU, "%u", k);
			else if (ppe_test_trap_of(k) == 1)
				KUNIT_EXPECT_EQ_MSG(test, cmd, PPE_CMD_DROP, "%u", k);
		}

		is = ppe_test_trap(d, "ip_header_corrupted");
		WRITE_ONCE(t->id, t->id + 1);
		len = ppe_test_packet(t->frame, &c->way[0], &sum, false, t->id);
		atomic_set(&t->hosts, 0);
		f = (struct ppe_model_fwd) {};
		KUNIT_EXPECT_TRUE(test, ppe_model_l2_rx(m, c->way[0].port, t->frame, len,
							PPE_HOST_RXDESC(0), &f));
		KUNIT_EXPECT_EQ(test, f.ports, BIT(PPE_PORT_CPU));
		KUNIT_EXPECT_TRUE(test,
				  ppe_test_wait(ppe_test_trap(d, "ip_header_corrupted").packets ==
						is.packets + 1));
		bytes += len;
		KUNIT_EXPECT_EQ(test, ppe_test_trap(d, "ip_header_corrupted").bytes, bytes);
		KUNIT_EXPECT_EQ(test, ppe_test_trap(d, "ip_header_corrupted").dropped, is.dropped);
		KUNIT_EXPECT_EQ(test, ppe_test_trap(d, "forged_ip_hdr").packets, 0);
		KUNIT_EXPECT_EQ(test, atomic_read(&t->hosts), 0);
		ppe_test_flow_check(t, "the others go on");

		KUNIT_EXPECT_EQ(test, ppe_test_trap_set(d, "ip_header_corrupted",
							DEVLINK_TRAP_ACTION_DROP), 0);
		ppe_test_flow_send(t, &c->way[0], &sum, false, false, "dropped again");
		KUNIT_EXPECT_EQ(test, ppe_test_trap(d, "ip_header_corrupted").dropped,
				is.dropped + 1);
		KUNIT_EXPECT_EQ(test, ppe_test_trap(d, "ip_header_corrupted").packets,
				is.packets + 1);
	}

	/* Nothing else can be handed over, and nothing can be handed over twice. */
	for (i = 0; i < ARRAY_SIZE(ppe_test_traps) + 2; i++) {
		const char *name = i < ARRAY_SIZE(ppe_test_traps) ? ppe_test_traps[i].name :
				   i == ARRAY_SIZE(ppe_test_traps) ? "tail_drop" : "early_drop";

		KUNIT_EXPECT_EQ_MSG(test, ppe_test_trap_set(d, name, DEVLINK_TRAP_ACTION_DROP), 0,
				    "%s", name);
		for (k = 0; k < 2; k++) {
			if (!k && i < 2)
				continue;
			ret = ppe_test_trap_set(d, name, k ? DEVLINK_TRAP_ACTION_MIRROR :
							     DEVLINK_TRAP_ACTION_TRAP);
			KUNIT_EXPECT_EQ_MSG(test, ret, -EOPNOTSUPP, "%s", name);
			KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(t->n->why, "only counts"), "%s",
						  t->n->why);
			KUNIT_EXPECT_NOT_NULL_MSG(test, strstr(t->n->why, name), "%s", t->n->why);
			KUNIT_EXPECT_EQ(test, ppe_test_trap(d, name).action,
					DEVLINK_TRAP_ACTION_DROP);
		}
	}
	ppe_test_flow_check(t, "after");
	ppe_test_flows_stop(t);
}

/* A queue that keeps what is in it, by the reporter */
struct ppe_test_silent {
	u32 queue;
	u32 port;
	u32 buffers;
	char why[32];
	struct ppe_frame first;
	char to[18];
};

/* What the reporter says about the queues, at most @max of them. Returns their number. */
static unsigned int ppe_test_silent(struct ppe_test_dl *d, bool dump, struct ppe_test_silent *is,
				    unsigned int max)
{
	struct sk_buff *skb = ppe_test_dl_req(d, dump ? DEVLINK_CMD_HEALTH_REPORTER_DUMP_GET :
							DEVLINK_CMD_HEALTH_REPORTER_DIAGNOSE);
	const char *name = "";
	const struct nlattr *a;
	/* All of the answer is an object too. */
	int left, num = -1;

	KUNIT_ASSERT_EQ(d->n->test, nla_put_string(skb, DEVLINK_ATTR_HEALTH_REPORTER_NAME, "queue"),
			0);
	if (dump)
		nlmsg_hdr(skb)->nlmsg_flags |= NLM_F_DUMP;
	/* A dump ends without an answer. */
	KUNIT_ASSERT_EQ(d->n->test, ppe_test_dl_ask(d, skb), dump ? -EAGAIN : 0);
	nla_for_each_nested(a, ppe_test_dl_attr(d, DEVLINK_ATTR_FMSG), left) {
		struct ppe_test_silent *s = &is[max(num, 1) - 1];

		if (nla_type(a) == DEVLINK_ATTR_FMSG_OBJ_NEST_START && !strcmp(name, "first")) {
			name = "";
		} else if (nla_type(a) == DEVLINK_ATTR_FMSG_OBJ_NEST_START) {
			num++;
			KUNIT_ASSERT_LE(d->n->test, num, (int)max);
		} else if (nla_type(a) == DEVLINK_ATTR_FMSG_OBJ_NAME) {
			name = nla_data(a);
		} else if (nla_type(a) == DEVLINK_ATTR_FMSG_OBJ_VALUE_DATA && num > 0) {
			if (!strcmp(name, "queue"))
				s->queue = nla_get_u32(a);
			else if (!strcmp(name, "port"))
				s->port = nla_get_u32(a);
			else if (!strcmp(name, "buffers"))
				s->buffers = nla_get_u32(a);
			else if (!strcmp(name, "why"))
				nla_strscpy(s->why, a, sizeof(s->why));
			else if (!strcmp(name, "from port"))
				s->first.in = nla_get_u32(a);
			else if (!strcmp(name, "to"))
				nla_strscpy(s->to, a, sizeof(s->to));
			else if (!strcmp(name, "length"))
				s->first.len = nla_get_u32(a);
			else if (!strcmp(name, "priority"))
				s->first.prio = nla_get_u32(a);
			else if (!strcmp(name, "CPU code"))
				s->first.code = nla_get_u32(a);
			else if (!strcmp(name, "service"))
				s->first.service = nla_get_u32(a);
			else
				KUNIT_FAIL(d->n->test, "a value %s", name);
		}
	}

	return max(num, 0);
}

/* A queue that sends all the time, or one that is emptied when it is looked at again */
struct ppe_test_sends {
	struct ppe_model *m;
	unsigned int queue;
	unsigned int looks;
	bool empty;
};

static bool ppe_test_sends(void *arg, u32 reg, u32 *val)
{
	struct ppe_test_sends *s = arg;
	const struct ppe_tbl *t = &s->m->ppe->tbl[PPE_TBL_QUEUE_TX_CNT];

	/* A read of the first word takes them all. */
	if (reg != t->base + s->queue * t->stride)
		return false;
	/* The first look has all of its counters before the pause. */
	if (s->looks++ && s->empty)
		*ppe_model_entry(s->m, PPE_TBL_AC_UNI_CNT, s->queue) = 0;
	if (!s->empty)
		ppe_model_entry(s->m, PPE_TBL_QUEUE_TX_CNT, s->queue)[1] += 100;

	return false;
}

/* Every reason why a queue is silent, each of them before the ones that are there already */
static void ppe_test_dl_queues(struct kunit *test)
{
	struct ppe_test_net *n = ppe_test_net_start(test, BIT(1) | BIT(2));
	struct ppe_test_dl *d = ppe_test_dl_start(n);
	struct ppe *ppe = n->hw->ppe;
	struct ppe_model *m = n->hw->m;
	struct net_device *dev = ppe_test_net_port(n, 1);
	struct ppe_port *port = netdev_priv(dev);
	const unsigned int queue = port->queues.set.first, host = ppe->host.set.first;
	struct ppe_test_sends s = { .m = m, .queue = queue + 1 };
	const struct ppe_frame head = {
		.in = 0x123, .len = 1514, .prio = 9, .code = 0x9a, .service = 0x5b,
		.to = 0x02005e1020feULL,
	};
	struct ppe_test_silent *is;
	struct ppe_test_fail fail;
	struct sk_buff *skb;
	unsigned int i, k;

	is = kunit_kcalloc(test, 8, sizeof(*is), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, is);
	KUNIT_EXPECT_EQ(test, ppe_test_silent(d, false, is, 8), 0);

	/* The model numbers a frame as its queue. */
	ppe_pack_frame(ppe_model_entry(m, PPE_TBL_FRAME, queue), &head);
	ppe_model_waits(m, queue, 7);
	for (i = 0; i < 6; i++) {
		static const char * const why[] = {
			"MAC takes nothing", "port is over its rate", "others go first",
			"lost by the scheduler", "no link", "closed by the driver",
		};

		switch (i) {
		case 1:
			*ppe_model_entry(m, PPE_TBL_PORT_SHAPER_SIGN, 1) = 1;
			break;
		case 2:
			/* One that sends is not silent, also if something waits in it. */
			ppe_model_waits(m, s.queue, 3);
			m->peek_arg = &s;
			/* What it needs is there before it is. */
			smp_store_release(&m->peek, ppe_test_sends);
			break;
		case 3:
			m->lost = queue;
			break;
		case 4:
			netif_carrier_off(dev);
			break;
		case 5:
			*ppe_model_entry(m, PPE_TBL_DEQ_DIS, queue) = 1;
			break;
		}
		k = ppe_test_silent(d, false, is, 8);
		KUNIT_EXPECT_EQ_MSG(test, k, 1, "%s", why[i]);
		KUNIT_EXPECT_STREQ(test, is[0].why, why[i]);
		KUNIT_EXPECT_EQ(test, is[0].queue, queue);
		KUNIT_EXPECT_EQ(test, is[0].port, 1);
		KUNIT_EXPECT_EQ(test, is[0].buffers, 7);
		KUNIT_EXPECT_EQ(test, is[0].first.in, 0x123);
		KUNIT_EXPECT_EQ(test, is[0].first.len, 1514);
		KUNIT_EXPECT_EQ(test, is[0].first.prio, 9);
		KUNIT_EXPECT_EQ(test, is[0].first.code, 0x9a);
		KUNIT_EXPECT_EQ(test, is[0].first.service, 0x5b);
		KUNIT_EXPECT_STREQ(test, is[0].to, "02:00:5e:10:20:fe");
	}
	/* Its last frame leaves right behind the look at its depth. */
	*ppe_model_entry(m, PPE_TBL_QUEUE_HEAD, queue) = PPE_QUEUE_EMPTY;
	memset(is, 0, sizeof(*is));
	KUNIT_EXPECT_EQ(test, ppe_test_silent(d, false, is, 8), 1);
	KUNIT_EXPECT_EQ(test, is[0].buffers, 7);
	KUNIT_EXPECT_STREQ(test, is[0].to, "");
	*ppe_model_entry(m, PPE_TBL_DEQ_DIS, queue) = 0;
	*ppe_model_entry(m, PPE_TBL_PORT_SHAPER_SIGN, 1) = 0;
	m->lost = -1;
	netif_carrier_on(dev);
	ppe_model_waits(m, queue, -7);

	/* What it has is gone when it is looked at again. */
	s.empty = true;
	s.looks = 0;
	KUNIT_EXPECT_EQ(test, ppe_test_silent(d, false, is, 8), 0);
	WRITE_ONCE(m->peek, NULL);
	KUNIT_EXPECT_EQ(test, *ppe_model_entry(m, PPE_TBL_AC_UNI_CNT, s.queue), 0);

	/* The host's queues, along with those of a port */
	ppe_model_waits(m, host, 1);
	ppe_model_waits(m, queue + 7, 2);
	for (i = 0; i < 2; i++) {
		WRITE_ONCE(ppe->edma->dead, i);
		KUNIT_EXPECT_EQ(test, ppe_test_silent(d, false, is, 8), 2);
		k = is[0].queue != host;
		KUNIT_EXPECT_EQ(test, is[k].queue, host);
		KUNIT_EXPECT_EQ(test, is[k].port, 0);
		KUNIT_EXPECT_EQ(test, is[k].buffers, 1);
		KUNIT_EXPECT_STREQ(test, is[k].why, i ? "DMA engine has stopped" :
							"host takes nothing");
		KUNIT_EXPECT_EQ(test, is[!k].queue, queue + 7);
		KUNIT_EXPECT_STREQ(test, is[!k].why, "MAC takes nothing");
	}
	WRITE_ONCE(ppe->edma->dead, false);
	ppe_model_waits(m, host, -1);

	/* The watchdog of the device has it written down, and it is well if nothing waits. */
	KUNIT_EXPECT_EQ(test, ppe_test_health(d, "queue").state, 0);
	for (i = 1; i <= 2; i++) {
		dev->netdev_ops->ndo_tx_timeout(dev, 0);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_health(d, "queue").errors == i));
		KUNIT_EXPECT_EQ(test, ppe_test_health(d, "queue").state, 1);
		if (i == 1)
			ppe_model_waits(m, queue + 6, 1);
		/* The dump is that of the first time. */
		KUNIT_EXPECT_EQ(test, ppe_test_silent(d, true, is, 8), 1);
		KUNIT_EXPECT_EQ(test, is[0].queue, queue + 7);
		KUNIT_EXPECT_EQ(test, is[0].buffers, 2);
	}
	KUNIT_EXPECT_EQ(test, ppe_test_silent(d, false, is, 8), 2);
	KUNIT_EXPECT_EQ(test, ppe_test_health(d, "queue").state, 1);
	ppe_model_waits(m, queue + 7, -2);
	ppe_model_waits(m, queue + 6, -1);
	KUNIT_EXPECT_EQ(test, ppe_test_silent(d, false, is, 8), 0);
	KUNIT_EXPECT_EQ(test, ppe_test_health(d, "queue").state, 0);

	ppe_test_fail_under(test, &fail, PPE_TEST_SLAB, "ppe_queues_diagnose");
	atomic_set(&fail.left, 0);
	skb = ppe_test_dl_req(d, DEVLINK_CMD_HEALTH_REPORTER_DIAGNOSE);
	i = nla_put_string(skb, DEVLINK_ATTR_HEALTH_REPORTER_NAME, "queue") ?:
	    ppe_test_dl_ask(d, skb);
	k = ppe_test_fail_stop(&fail);
	KUNIT_EXPECT_EQ(test, (int)i, -ENOMEM);
	KUNIT_EXPECT_EQ(test, k, 1);
	ppe_test_net_stop(n);
}

/* A core that lets the engine fail again and again */
struct ppe_test_breaker {
	struct ppe_test_net *n;
	unsigned int num;
};

static int ppe_test_breaker(void *data)
{
	struct ppe_test_breaker *b = data;

	while (!kthread_should_stop()) {
		ppe_model_edma_error(b->n->hw->m, BIT(b->num++ % 2));
		usleep_range(200, 2000);
	}

	return 0;
}

/* Errors while ports open and close, the rings change and the driver goes */
static void ppe_test_dl_races(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_breaker *b;
	struct ppe_test_net *n;
	struct net_device *dev;
	struct task_struct *task;
	unsigned int round, i;

	for (round = 0; round < 4; round++) {
		n = ppe_test_net_start(test, BIT(1) | BIT(2));
		b = kunit_kzalloc(test, sizeof(*b), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, b);
		b->n = n;
		task = kthread_run(ppe_test_breaker, b, "ppe-breaker");
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
		for (i = 0; i < 15; i++) {
			KUNIT_EXPECT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, 1), i & 1),
					0);
			KUNIT_EXPECT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, 2),
							      i % 3 > 0), 0);
			rtnl_lock();
			ppe_edma_restart(hw->ppe, 256 << i % 3, 512);
			rtnl_unlock();
		}
		kthread_stop(task);
		KUNIT_EXPECT_GT(test, b->num, 10);
		KUNIT_EXPECT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, 1), true), 0);
		KUNIT_EXPECT_EQ(test, ppe_test_updown(n, ppe_test_net_port(n, 2), true), 0);
		KUNIT_EXPECT_TRUE(test, ppe_test_wait(!READ_ONCE(hw->ppe->edma->dead)));
		dev = ppe_test_net_port(n, 1);
		ppe_test_net_stop(n);

		/* The last one is told of when the driver is on its way out. */
		rtnl_lock();
		i = dev_open(dev, NULL);
		rtnl_unlock();
		KUNIT_EXPECT_EQ(test, i, 0);
		ppe_model_edma_error(hw->m, BIT(0));
		dev->netdev_ops->ndo_tx_timeout(dev, 0);
		if (round & 1)
			usleep_range(50, 500);
		ppe_test_hw_remove(hw);
	}
}

/* What goes on while the ports are there and devlink is not */
struct ppe_test_early {
	struct notifier_block nb;
	struct ppe_test_hw *hw;
	unsigned int times[2];
	bool failed;
};

static int ppe_test_early(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct ppe_test_early *e = container_of(nb, struct ppe_test_early, nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	struct ppe *ppe;

	if (!ppe_port_check(dev) || (event != NETDEV_REGISTER && event != NETDEV_UNREGISTER))
		return NOTIFY_DONE;
	ppe = ((struct ppe_port *)netdev_priv(dev))->ppe;
	/* The first port is there when the second one comes. */
	if (event == NETDEV_REGISTER && dev == ppe->ports[2] && !dev_open(ppe->ports[1], NULL)) {
		ppe_model_edma_error(e->hw->m, BIT(0));
		e->failed = ppe_test_wait(READ_ONCE(ppe->edma->dead));
	}
	dev->netdev_ops->ndo_tx_timeout(dev, 0);
	e->times[event == NETDEV_UNREGISTER]++;

	return NOTIFY_DONE;
}

/* The engine fails before devlink can be told, and ports are silent before and after. */
static void ppe_test_dl_early(struct kunit *test)
{
	struct ppe_test_hw *hw = test->priv;
	struct ppe_test_early *e = kunit_kzalloc(test, sizeof(*e), GFP_KERNEL);
	struct ppe_test_dl *d;
	struct ppe_test_net *n;

	KUNIT_ASSERT_NOT_NULL(test, e);
	e->hw = hw;
	e->nb.notifier_call = ppe_test_early;
	KUNIT_ASSERT_EQ(test, register_netdevice_notifier(&e->nb), 0);
	n = ppe_test_net_start(test, BIT(1));
	KUNIT_EXPECT_TRUE(test, e->failed);
	KUNIT_EXPECT_EQ(test, e->times[0], hw->soc->gmacs);
	d = ppe_test_dl_start(n);
	KUNIT_EXPECT_TRUE(test, ppe_test_wait(ppe_test_health(d, "dma").recovers == 1));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(hw->ppe->edma->dead));
	KUNIT_EXPECT_EQ(test, ppe_test_health(d, "dma").errors, 1);
	KUNIT_EXPECT_EQ(test, ppe_test_health(d, "queue").errors, 0);
	ppe_test_net_stop(n);
	ppe_test_hw_remove(hw);
	KUNIT_EXPECT_EQ(test, e->times[1], hw->soc->gmacs);
	unregister_netdevice_notifier(&e->nb);
}

static struct kunit_case ppe_test_dl_cases[] = {
	PPE_TEST_CASE(ppe_test_dl_info),
	PPE_TEST_CASE(ppe_test_dl_infos),
	PPE_TEST_CASE(ppe_test_dl_resources),
	PPE_TEST_CASE(ppe_test_dl_addresses),
	PPE_TEST_CASE(ppe_test_dl_memory),
	PPE_TEST_CASE(ppe_test_dl_ports),
	PPE_TEST_CASE(ppe_test_dl_health),
	PPE_TEST_CASE(ppe_test_dl_trap_counts),
	PPE_TEST_CASE(ppe_test_dl_trap_action),
	PPE_TEST_CASE(ppe_test_dl_queues),
	PPE_TEST_CASE(ppe_test_dl_races),
	PPE_TEST_CASE(ppe_test_dl_early),
	{}
};

static struct kunit_suite ppe_test_dl_suite = {
	.name = "qcom-ppe-v1-devlink",
	.init = ppe_test_hw_init,
	.exit = ppe_test_hw_exit,
	.test_cases = ppe_test_dl_cases,
};

kunit_test_suite(ppe_test_dl_suite);
