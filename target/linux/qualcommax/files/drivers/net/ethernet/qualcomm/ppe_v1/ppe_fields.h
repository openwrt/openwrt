/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#ifndef __PPE_FIELDS_H__
#define __PPE_FIELDS_H__

#include <linux/types.h>

/*
 * Entries of more than one word, unpacked. ppe_pack_<name>() writes all
 * PPE_WORDS_<name> words of an entry and clears the bits that no field names.
 */
#define PPE_LAYOUT(_name, _words)					\
	enum { PPE_WORDS_##_name = (_words) };				\
	void ppe_pack_##_name(u32 *w, const struct ppe_##_name *e);	\
	void ppe_unpack_##_name(const u32 *w, struct ppe_##_name *e)

/* An address of the bridge */
struct ppe_fdb {
	u64 mac;
	u8 valid;
	u8 lookup;
	u8 vsi;
	u16 dst;
	u8 dst_type;
	u8 sa_cmd;
	u8 da_cmd;
	u8 age;
};

PPE_LAYOUT(fdb, 3);

/* A bridge domain: members and what is flooded to them */
struct ppe_vsi {
	u8 members;
	u8 uuc;
	u8 umc;
	u8 bc;
	u8 learn;
	u8 new_cmd;
	u8 move_learn;
	u8 move_cmd;
};

PPE_LAYOUT(vsi, 2);

/* Frame sizes of a port; the precedences are here on IPQ60xx only */
struct ppe_mru_mtu {
	u16 mru;
	u8 mru_cmd;
	u16 mtu;
	u8 mtu_cmd;
	u8 rx_count;
	u8 tx_count;
	u8 src_profile;
	u8 pcp_group;
	u8 dscp_group;
	u8 pcp_force;
	u8 dscp_force;
	u8 prec_preheader;
	u8 prec_pcp;
	u8 prec_dscp;
	u8 prec_flow;
	u8 prec_acl;
	u8 prec_post_acl;
	u8 in_forward_back;
};

PPE_LAYOUT(mru_mtu, 2);

/* What happens to control frames */
struct ppe_app_ctrl {
	u8 valid;
	u8 rfdb_en;
	u32 rfdb;
	u8 proto_en;
	u32 proto;
	u8 etype_en;
	u8 etype;
	u8 ports_en;
	u8 ports;
	u8 bypass_vlan;
	u8 bypass_stp;
	u8 bypass_l2sec;
	u8 bypass_sg;
	u8 cmd;
};

PPE_LAYOUT(app_ctrl, 3);

/* A reserved address */
struct ppe_rfdb {
	u64 mac;
	u8 valid;
};

PPE_LAYOUT(rfdb, 2);

/* Ingress VLAN rule */
struct ppe_xlt_rule {
	u8 valid;
	u8 ports;
	u8 s_fmt;
	u8 s_vid_en;
	u16 s_vid;
	u8 s_pcp_en;
	u8 s_pcp;
	u8 s_dei_en;
	u8 s_dei;
	u8 c_fmt;
	u8 c_vid_en;
	u16 c_vid;
	u8 c_pcp_en;
	u8 c_pcp;
	u8 c_dei_en;
	u8 c_dei;
	u8 proto_en;
	u16 proto;		/* behind all tags */
};

PPE_LAYOUT(xlt_rule, 3);

/* Ingress VLAN action */
struct ppe_xlt_action {
	u8 s_vid_cmd;
	u16 s_vid;
	u8 c_vid_cmd;
	u16 c_vid;
	u8 s_pcp_en;
	u8 s_pcp;
	u8 c_pcp_en;
	u8 c_pcp;
	u8 s_dei_en;
	u8 s_dei;
	u8 c_dei_en;
	u8 c_dei;
	u8 vsi_en;
	u8 vsi;
	u8 count_en;
	u8 counter;
};

PPE_LAYOUT(xlt_action, 2);

/* Egress VLAN rule */
struct ppe_eg_xlt_rule {
	u8 valid;
	u8 ports;
	u8 vsi_en;
	u8 vsi;
	u8 vsi_valid;
	u8 s_fmt;
	u8 s_vid_en;
	u16 s_vid;
	u8 s_pcp_en;
	u8 s_pcp;
	u8 s_dei_en;
	u8 s_dei;
	u8 c_fmt;
	u8 c_vid_en;
	u16 c_vid;
	u8 c_pcp_en;
	u8 c_pcp;
	u8 c_dei_en;
	u8 c_dei;
};

PPE_LAYOUT(eg_xlt_rule, 2);

/* Egress VLAN action */
struct ppe_eg_xlt_action {
	u8 s_vid_cmd;
	u16 s_vid;
	u8 c_vid_cmd;
	u16 c_vid;
	u8 s_pcp_en;
	u8 s_pcp;
	u8 c_pcp_en;
	u8 c_pcp;
	u8 s_dei_en;
	u8 s_dei;
	u8 c_dei_en;
	u8 c_dei;
};

PPE_LAYOUT(eg_xlt_action, 2);

/* Source address and PPPoE session of routed frames */
struct ppe_eg_l3_if {
	u64 mac;
	u16 session;
	u8 pppoe;
};

PPE_LAYOUT(eg_l3_if, 3);

/* Routing state of an ingress interface */
struct ppe_in_l3_if {
	u16 mru;
	u16 mtu;
	u8 keep_ttl;
	u8 route_v4;
	u8 route_v6;
	u8 icmp_trigger;
	u8 ttl_cmd;
	u8 ttl_deaccel;
	u8 macs;
	u8 pppoe;
};

PPE_LAYOUT(in_l3_if, 2);

/* Interface and bridge domain of a physical or virtual port */
struct ppe_l3_port {
	u8 l3_if_valid;
	u8 l3_if;
	u8 vsi_valid;
	u8 vsi;
	u8 mac_valid;
	u64 mac;
};

PPE_LAYOUT(l3_port, 3);

/* An address the router answers to */
struct ppe_my_mac {
	u64 mac;
	u8 valid;
};

PPE_LAYOUT(my_mac, 2);

/* Where a routed frame goes and what is written into it */
struct ppe_nexthop {
	u8 to_port;
	u8 port;
	u8 l3_if;
	u8 ip_to_me;
	u8 s_fmt;
	u16 s_vid;
	u8 c_fmt;
	u16 c_vid;
	u8 pub_ip;
	u64 mac;
	u32 dnat_ip;
};

PPE_LAYOUT(nexthop, 4);

/* IPv4 flow */
struct ppe_flow4 {
	u8 valid;
	u8 v6;
	u16 host;
	u8 proto;
	u8 age;
	u8 src_if_valid;
	u8 src_if;
	u8 fwd;
	u16 nexthop;
	u16 new_port;
	u8 deaccel;
	u8 copy_cpu;
	u8 syn_toggle;
	u8 profile;
	u8 service;
	u32 daddr;
	u16 sport;
	u16 dport;
};

PPE_LAYOUT(flow4, 5);

/* IPv6 flow; daddr[0] is the last word of the address */
struct ppe_flow6 {
	u8 valid;
	u8 v6;
	u16 host;
	u8 proto;
	u8 age;
	u8 src_if_valid;
	u8 src_if;
	u8 fwd;
	u16 nexthop;
	u16 new_port;
	u8 deaccel;
	u8 copy_cpu;
	u8 syn_toggle;
	u8 profile;
	u8 service;
	u16 sport;
	u16 dport;
	u32 daddr[4];
};

PPE_LAYOUT(flow6, 9);

/* IPv4 source of a flow */
struct ppe_host4 {
	u8 valid;
	u8 type;
	u32 addr;
};

PPE_LAYOUT(host4, 3);

/* IPv6 source of a flow; addr[0] is the last word of the address */
struct ppe_host6 {
	u8 valid;
	u8 type;
	u32 addr[4];
};

PPE_LAYOUT(host6, 5);

/* Key of a classifier entry */
struct ppe_acl_rule {
	u64 key;
	u8 range;
	u8 invert;
	u8 type;
	u8 src_type;
	u8 src;
	u16 prio;
	u8 pool;
	u8 routed;
};

PPE_LAYOUT(acl_rule, 3);

/* Mask of a classifier entry */
struct ppe_acl_mask {
	u64 key;
};

PPE_LAYOUT(acl_mask, 2);

/* What a classifier rule does */
struct ppe_acl_action {
	u8 dest_en;
	u8 fwd_cmd;
	u16 dest;
	u8 dest_type;
	u8 mirror;
	u32 bypass;
	u8 s_vid_en;
	u8 s_fmt;
	u16 s_vid;
	u8 c_vid_en;
	u8 c_fmt;
	u16 c_vid;
	u8 tos_en;
	u8 tos;
	u8 s_pcp_en;
	u8 s_pcp;
	u8 s_dei_en;
	u8 s_dei;
	u8 c_pcp_en;
	u8 c_pcp;
	u8 c_dei_en;
	u8 c_dei;
	u8 prio_en;
	u8 prio;
	u8 colour_en;
	u8 colour;
	u8 meter_en;
	u16 meter;
	u8 queue_en;
	u8 queue;
	u8 service_en;
	u8 service;
	u8 syn_toggle;
	u8 cpu_code_en;
	u8 cpu_code;
	u8 metadata_en;
	u8 tos_mask;
	u8 prec;
};

PPE_LAYOUT(acl_action, 5);

/* Meter of a classifier rule */
struct ppe_acl_meter {
	u8 enable;
	u8 colour_aware;
	u8 coupling;
	u8 mode;
	u8 unit;
	u8 packets;
	u16 cbs;
	u32 cir;
	u16 ebs;
	u32 eir;
	u8 exceed_prio_en;
	u8 exceed_colour_en;
	u8 exceed_pcp_en;
	u8 exceed_dei_en;
	u8 exceed_prio;
	u8 exceed_colour;
	u8 exceed_pcp;
	u8 exceed_dei;
	u8 violate_forward;
	u8 violate_prio_en;
	u8 violate_colour_en;
	u8 violate_pcp_en;
	u8 violate_dei_en;
	u8 violate_prio;
	u8 violate_colour;
	u8 violate_pcp;
	u8 violate_dei;
};

PPE_LAYOUT(acl_meter, 4);

/* Meter of a port */
struct ppe_port_meter {
	u8 enable;
	u8 colour_aware;
	u8 frames;
	u8 coupling;
	u8 mode;
	u8 unit;
	u8 packets;
	u16 cbs;
	u32 cir;
	u16 ebs;
	u32 eir;
	u8 violate_forward;
};

PPE_LAYOUT(port_meter, 4);

/* Shaper of a queue or a scheduler node */
struct ppe_node_shaper {
	u32 cir;
	u16 cbs;
	u32 eir;
	u16 ebs;
	u8 unit;
	u8 packets;
	u8 c_enable;
	u8 e_enable;
	u8 coupling;
};

PPE_LAYOUT(node_shaper, 3);

/* Shaper of a port */
struct ppe_port_shaper {
	u32 cir;
	u16 cbs;
	u8 unit;
	u8 packets;
	u8 enable;
};

PPE_LAYOUT(port_shaper, 2);

/* Buffers of an ingress port */
struct ppe_bm_port_fc {
	u16 react;
	u16 resume_floor;
	u16 resume_off;
	u16 ceiling;
	u8 weight;
	u8 dynamic;
	u16 reserved;
};

PPE_LAYOUT(bm_port_fc, 2);

/* Limit of a unicast queue */
struct ppe_ac_uni {
	u8 enable;
	u8 wred;
	u8 force;
	u8 colour_aware;
	u8 group;
	u16 reserved;
	u8 dynamic;
	u8 weight;
	u16 ceiling;
	u16 gap_grn_min;
	u16 gap_yel_max;
	u16 gap_yel_min;
	u16 gap_red_max;
	u16 gap_red_min;
	u16 red_resume;
	u16 yel_resume;
	u16 grn_resume;
};

PPE_LAYOUT(ac_uni, 4);

/* A frame in the memory, as far as it is of use to know */
struct ppe_frame {
	u16 in;
	u16 len;
	u8 prio;
	u8 code;
	u8 service;
	u64 to;
};

PPE_LAYOUT(frame, 5);

/* Limit of a multicast queue */
struct ppe_ac_mul {
	u8 enable;
	u8 force;
	u8 colour_aware;
	u8 group;
	u16 reserved;
	u16 ceiling;
	u16 gap_yel;
	u16 gap_red;
	u16 red_resume;
	u16 yel_resume;
	u16 grn_resume;
};

PPE_LAYOUT(ac_mul, 3);

/* Limit of an admission group */
struct ppe_ac_grp {
	u8 enable;
	u8 force;
	u8 colour_aware;
	u16 gap_red;
	u16 gap_yel;
	u16 threshold;
	u16 limit;
	u16 red_resume;
	u16 yel_resume;
	u16 grn_resume;
	u16 reserved;
};

PPE_LAYOUT(ac_grp, 3);

#if IS_ENABLED(CONFIG_QCOM_PPE_V1_KUNIT_TEST)
/* A layout as the tests see it, @fields of packed_field_u16 when @wide */
struct ppe_layout {
	const char *name;
	const void *fields;
	unsigned int count;
	bool wide;
	unsigned int words;
	unsigned int size;
};

extern const struct ppe_layout ppe_layouts[];
#endif

#endif
