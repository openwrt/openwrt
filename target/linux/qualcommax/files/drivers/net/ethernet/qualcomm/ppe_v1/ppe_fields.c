// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Julius Bairaktaris <julius@bairaktaris.de> */

#include <kunit/visibility.h>
#include <linux/array_size.h>
#include <linux/export.h>
#include <linux/packing.h>
#include <linux/string.h>

#include "ppe_fields.h"

#define PPE_QUIRKS	(QUIRK_LITTLE_ENDIAN | QUIRK_LSW32_IS_FIRST)

static const struct packed_field_u8 ppe_fdb_fields[] = {
	PACKED_FIELD(47, 0, struct ppe_fdb, mac),
	PACKED_FIELD(48, 48, struct ppe_fdb, valid),
	PACKED_FIELD(49, 49, struct ppe_fdb, lookup),
	PACKED_FIELD(54, 50, struct ppe_fdb, vsi),
	PACKED_FIELD(66, 55, struct ppe_fdb, dst),
	PACKED_FIELD(68, 67, struct ppe_fdb, dst_type),
	PACKED_FIELD(70, 69, struct ppe_fdb, sa_cmd),
	PACKED_FIELD(72, 71, struct ppe_fdb, da_cmd),
	PACKED_FIELD(74, 73, struct ppe_fdb, age),
};

static const struct packed_field_u8 ppe_vsi_fields[] = {
	PACKED_FIELD(7, 0, struct ppe_vsi, members),
	PACKED_FIELD(15, 8, struct ppe_vsi, uuc),
	PACKED_FIELD(23, 16, struct ppe_vsi, umc),
	PACKED_FIELD(31, 24, struct ppe_vsi, bc),
	PACKED_FIELD(32, 32, struct ppe_vsi, learn),
	PACKED_FIELD(34, 33, struct ppe_vsi, new_cmd),
	PACKED_FIELD(35, 35, struct ppe_vsi, move_learn),
	PACKED_FIELD(37, 36, struct ppe_vsi, move_cmd),
};

static const struct packed_field_u8 ppe_mru_mtu_fields[] = {
	PACKED_FIELD(13, 0, struct ppe_mru_mtu, mru),
	PACKED_FIELD(15, 14, struct ppe_mru_mtu, mru_cmd),
	PACKED_FIELD(29, 16, struct ppe_mru_mtu, mtu),
	PACKED_FIELD(31, 30, struct ppe_mru_mtu, mtu_cmd),
	PACKED_FIELD(32, 32, struct ppe_mru_mtu, rx_count),
	PACKED_FIELD(33, 33, struct ppe_mru_mtu, tx_count),
	PACKED_FIELD(35, 34, struct ppe_mru_mtu, src_profile),
	PACKED_FIELD(36, 36, struct ppe_mru_mtu, pcp_group),
	PACKED_FIELD(37, 37, struct ppe_mru_mtu, dscp_group),
	PACKED_FIELD(38, 38, struct ppe_mru_mtu, pcp_force),
	PACKED_FIELD(39, 39, struct ppe_mru_mtu, dscp_force),
	PACKED_FIELD(42, 40, struct ppe_mru_mtu, prec_preheader),
	PACKED_FIELD(45, 43, struct ppe_mru_mtu, prec_pcp),
	PACKED_FIELD(48, 46, struct ppe_mru_mtu, prec_dscp),
	PACKED_FIELD(51, 49, struct ppe_mru_mtu, prec_flow),
	PACKED_FIELD(54, 52, struct ppe_mru_mtu, prec_acl),
	PACKED_FIELD(57, 55, struct ppe_mru_mtu, prec_post_acl),
	PACKED_FIELD(58, 58, struct ppe_mru_mtu, in_forward_back),
};

static const struct packed_field_u8 ppe_app_ctrl_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_app_ctrl, valid),
	PACKED_FIELD(1, 1, struct ppe_app_ctrl, rfdb_en),
	PACKED_FIELD(33, 2, struct ppe_app_ctrl, rfdb),
	PACKED_FIELD(34, 34, struct ppe_app_ctrl, proto_en),
	PACKED_FIELD(60, 35, struct ppe_app_ctrl, proto),
	PACKED_FIELD(61, 61, struct ppe_app_ctrl, etype_en),
	PACKED_FIELD(65, 62, struct ppe_app_ctrl, etype),
	PACKED_FIELD(66, 66, struct ppe_app_ctrl, ports_en),
	PACKED_FIELD(74, 67, struct ppe_app_ctrl, ports),
	PACKED_FIELD(75, 75, struct ppe_app_ctrl, bypass_vlan),
	PACKED_FIELD(76, 76, struct ppe_app_ctrl, bypass_stp),
	PACKED_FIELD(77, 77, struct ppe_app_ctrl, bypass_l2sec),
	PACKED_FIELD(78, 78, struct ppe_app_ctrl, bypass_sg),
	PACKED_FIELD(80, 79, struct ppe_app_ctrl, cmd),
};

static const struct packed_field_u8 ppe_rfdb_fields[] = {
	PACKED_FIELD(47, 0, struct ppe_rfdb, mac),
	PACKED_FIELD(48, 48, struct ppe_rfdb, valid),
};

static const struct packed_field_u8 ppe_xlt_rule_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_xlt_rule, valid),
	PACKED_FIELD(8, 1, struct ppe_xlt_rule, ports),
	PACKED_FIELD(11, 9, struct ppe_xlt_rule, s_fmt),
	PACKED_FIELD(12, 12, struct ppe_xlt_rule, s_vid_en),
	PACKED_FIELD(24, 13, struct ppe_xlt_rule, s_vid),
	PACKED_FIELD(25, 25, struct ppe_xlt_rule, s_pcp_en),
	PACKED_FIELD(28, 26, struct ppe_xlt_rule, s_pcp),
	PACKED_FIELD(29, 29, struct ppe_xlt_rule, s_dei_en),
	PACKED_FIELD(30, 30, struct ppe_xlt_rule, s_dei),
	PACKED_FIELD(33, 31, struct ppe_xlt_rule, c_fmt),
	PACKED_FIELD(34, 34, struct ppe_xlt_rule, c_vid_en),
	PACKED_FIELD(46, 35, struct ppe_xlt_rule, c_vid),
	PACKED_FIELD(47, 47, struct ppe_xlt_rule, c_pcp_en),
	PACKED_FIELD(50, 48, struct ppe_xlt_rule, c_pcp),
	PACKED_FIELD(51, 51, struct ppe_xlt_rule, c_dei_en),
	PACKED_FIELD(52, 52, struct ppe_xlt_rule, c_dei),
	PACKED_FIELD(56, 56, struct ppe_xlt_rule, proto_en),
	PACKED_FIELD(72, 57, struct ppe_xlt_rule, proto),
};

static const struct packed_field_u8 ppe_xlt_action_fields[] = {
	PACKED_FIELD(2, 1, struct ppe_xlt_action, s_vid_cmd),
	PACKED_FIELD(14, 3, struct ppe_xlt_action, s_vid),
	PACKED_FIELD(16, 15, struct ppe_xlt_action, c_vid_cmd),
	PACKED_FIELD(28, 17, struct ppe_xlt_action, c_vid),
	PACKED_FIELD(30, 30, struct ppe_xlt_action, s_pcp_en),
	PACKED_FIELD(33, 31, struct ppe_xlt_action, s_pcp),
	PACKED_FIELD(34, 34, struct ppe_xlt_action, c_pcp_en),
	PACKED_FIELD(37, 35, struct ppe_xlt_action, c_pcp),
	PACKED_FIELD(39, 39, struct ppe_xlt_action, s_dei_en),
	PACKED_FIELD(40, 40, struct ppe_xlt_action, s_dei),
	PACKED_FIELD(41, 41, struct ppe_xlt_action, c_dei_en),
	PACKED_FIELD(42, 42, struct ppe_xlt_action, c_dei),
	PACKED_FIELD(43, 43, struct ppe_xlt_action, vsi_en),
	PACKED_FIELD(48, 44, struct ppe_xlt_action, vsi),
	PACKED_FIELD(49, 49, struct ppe_xlt_action, count_en),
	PACKED_FIELD(55, 50, struct ppe_xlt_action, counter),
};

static const struct packed_field_u8 ppe_eg_xlt_rule_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_eg_xlt_rule, valid),
	PACKED_FIELD(8, 1, struct ppe_eg_xlt_rule, ports),
	PACKED_FIELD(9, 9, struct ppe_eg_xlt_rule, vsi_en),
	PACKED_FIELD(14, 10, struct ppe_eg_xlt_rule, vsi),
	PACKED_FIELD(15, 15, struct ppe_eg_xlt_rule, vsi_valid),
	PACKED_FIELD(18, 16, struct ppe_eg_xlt_rule, s_fmt),
	PACKED_FIELD(19, 19, struct ppe_eg_xlt_rule, s_vid_en),
	PACKED_FIELD(31, 20, struct ppe_eg_xlt_rule, s_vid),
	PACKED_FIELD(32, 32, struct ppe_eg_xlt_rule, s_pcp_en),
	PACKED_FIELD(35, 33, struct ppe_eg_xlt_rule, s_pcp),
	PACKED_FIELD(36, 36, struct ppe_eg_xlt_rule, s_dei_en),
	PACKED_FIELD(37, 37, struct ppe_eg_xlt_rule, s_dei),
	PACKED_FIELD(40, 38, struct ppe_eg_xlt_rule, c_fmt),
	PACKED_FIELD(41, 41, struct ppe_eg_xlt_rule, c_vid_en),
	PACKED_FIELD(53, 42, struct ppe_eg_xlt_rule, c_vid),
	PACKED_FIELD(54, 54, struct ppe_eg_xlt_rule, c_pcp_en),
	PACKED_FIELD(57, 55, struct ppe_eg_xlt_rule, c_pcp),
	PACKED_FIELD(58, 58, struct ppe_eg_xlt_rule, c_dei_en),
	PACKED_FIELD(59, 59, struct ppe_eg_xlt_rule, c_dei),
};

static const struct packed_field_u8 ppe_eg_xlt_action_fields[] = {
	PACKED_FIELD(2, 1, struct ppe_eg_xlt_action, s_vid_cmd),
	PACKED_FIELD(14, 3, struct ppe_eg_xlt_action, s_vid),
	PACKED_FIELD(16, 15, struct ppe_eg_xlt_action, c_vid_cmd),
	PACKED_FIELD(28, 17, struct ppe_eg_xlt_action, c_vid),
	PACKED_FIELD(30, 30, struct ppe_eg_xlt_action, s_pcp_en),
	PACKED_FIELD(33, 31, struct ppe_eg_xlt_action, s_pcp),
	PACKED_FIELD(34, 34, struct ppe_eg_xlt_action, c_pcp_en),
	PACKED_FIELD(37, 35, struct ppe_eg_xlt_action, c_pcp),
	PACKED_FIELD(39, 39, struct ppe_eg_xlt_action, s_dei_en),
	PACKED_FIELD(40, 40, struct ppe_eg_xlt_action, s_dei),
	PACKED_FIELD(41, 41, struct ppe_eg_xlt_action, c_dei_en),
	PACKED_FIELD(42, 42, struct ppe_eg_xlt_action, c_dei),
};

static const struct packed_field_u8 ppe_eg_l3_if_fields[] = {
	PACKED_FIELD(47, 0, struct ppe_eg_l3_if, mac),
	PACKED_FIELD(63, 48, struct ppe_eg_l3_if, session),
	PACKED_FIELD(64, 64, struct ppe_eg_l3_if, pppoe),
};

static const struct packed_field_u8 ppe_in_l3_if_fields[] = {
	PACKED_FIELD(13, 0, struct ppe_in_l3_if, mru),
	PACKED_FIELD(27, 14, struct ppe_in_l3_if, mtu),
	PACKED_FIELD(28, 28, struct ppe_in_l3_if, keep_ttl),
	PACKED_FIELD(29, 29, struct ppe_in_l3_if, route_v4),
	PACKED_FIELD(30, 30, struct ppe_in_l3_if, route_v6),
	PACKED_FIELD(31, 31, struct ppe_in_l3_if, icmp_trigger),
	PACKED_FIELD(33, 32, struct ppe_in_l3_if, ttl_cmd),
	PACKED_FIELD(34, 34, struct ppe_in_l3_if, ttl_deaccel),
	PACKED_FIELD(42, 35, struct ppe_in_l3_if, macs),
	PACKED_FIELD(43, 43, struct ppe_in_l3_if, pppoe),
};

static const struct packed_field_u8 ppe_l3_port_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_l3_port, l3_if_valid),
	PACKED_FIELD(8, 1, struct ppe_l3_port, l3_if),
	PACKED_FIELD(41, 41, struct ppe_l3_port, vsi_valid),
	PACKED_FIELD(46, 42, struct ppe_l3_port, vsi),
	PACKED_FIELD(47, 47, struct ppe_l3_port, mac_valid),
	PACKED_FIELD(95, 48, struct ppe_l3_port, mac),
};

static const struct packed_field_u8 ppe_my_mac_fields[] = {
	PACKED_FIELD(47, 0, struct ppe_my_mac, mac),
	PACKED_FIELD(48, 48, struct ppe_my_mac, valid),
};

static const struct packed_field_u8 ppe_nexthop_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_nexthop, to_port),
	PACKED_FIELD(8, 1, struct ppe_nexthop, port),
	PACKED_FIELD(16, 9, struct ppe_nexthop, l3_if),
	PACKED_FIELD(17, 17, struct ppe_nexthop, ip_to_me),
	PACKED_FIELD(18, 18, struct ppe_nexthop, s_fmt),
	PACKED_FIELD(30, 19, struct ppe_nexthop, s_vid),
	PACKED_FIELD(31, 31, struct ppe_nexthop, c_fmt),
	PACKED_FIELD(43, 32, struct ppe_nexthop, c_vid),
	PACKED_FIELD(47, 44, struct ppe_nexthop, pub_ip),
	PACKED_FIELD(95, 48, struct ppe_nexthop, mac),
	PACKED_FIELD(127, 96, struct ppe_nexthop, dnat_ip),
};

static const struct packed_field_u8 ppe_flow4_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_flow4, valid),
	PACKED_FIELD(1, 1, struct ppe_flow4, v6),
	PACKED_FIELD(15, 3, struct ppe_flow4, host),
	PACKED_FIELD(17, 16, struct ppe_flow4, proto),
	PACKED_FIELD(19, 18, struct ppe_flow4, age),
	PACKED_FIELD(20, 20, struct ppe_flow4, src_if_valid),
	PACKED_FIELD(28, 21, struct ppe_flow4, src_if),
	PACKED_FIELD(31, 29, struct ppe_flow4, fwd),
	PACKED_FIELD(43, 32, struct ppe_flow4, nexthop),
	PACKED_FIELD(59, 44, struct ppe_flow4, new_port),
	PACKED_FIELD(60, 60, struct ppe_flow4, deaccel),
	PACKED_FIELD(61, 61, struct ppe_flow4, copy_cpu),
	PACKED_FIELD(62, 62, struct ppe_flow4, syn_toggle),
	PACKED_FIELD(67, 63, struct ppe_flow4, profile),
	PACKED_FIELD(75, 68, struct ppe_flow4, service),
	PACKED_FIELD(107, 76, struct ppe_flow4, daddr),
	PACKED_FIELD(123, 108, struct ppe_flow4, sport),
	PACKED_FIELD(139, 124, struct ppe_flow4, dport),
};

static const struct packed_field_u16 ppe_flow6_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_flow6, valid),
	PACKED_FIELD(1, 1, struct ppe_flow6, v6),
	PACKED_FIELD(15, 3, struct ppe_flow6, host),
	PACKED_FIELD(17, 16, struct ppe_flow6, proto),
	PACKED_FIELD(19, 18, struct ppe_flow6, age),
	PACKED_FIELD(20, 20, struct ppe_flow6, src_if_valid),
	PACKED_FIELD(28, 21, struct ppe_flow6, src_if),
	PACKED_FIELD(31, 29, struct ppe_flow6, fwd),
	PACKED_FIELD(43, 32, struct ppe_flow6, nexthop),
	PACKED_FIELD(59, 44, struct ppe_flow6, new_port),
	PACKED_FIELD(60, 60, struct ppe_flow6, deaccel),
	PACKED_FIELD(61, 61, struct ppe_flow6, copy_cpu),
	PACKED_FIELD(62, 62, struct ppe_flow6, syn_toggle),
	PACKED_FIELD(67, 63, struct ppe_flow6, profile),
	PACKED_FIELD(75, 68, struct ppe_flow6, service),
	PACKED_FIELD(123, 108, struct ppe_flow6, sport),
	PACKED_FIELD(139, 124, struct ppe_flow6, dport),
	PACKED_FIELD(171, 140, struct ppe_flow6, daddr[0]),
	PACKED_FIELD(203, 172, struct ppe_flow6, daddr[1]),
	PACKED_FIELD(235, 204, struct ppe_flow6, daddr[2]),
	PACKED_FIELD(267, 236, struct ppe_flow6, daddr[3]),
};

static const struct packed_field_u8 ppe_host4_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_host4, valid),
	PACKED_FIELD(2, 1, struct ppe_host4, type),
	PACKED_FIELD(63, 32, struct ppe_host4, addr),
};

static const struct packed_field_u8 ppe_host6_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_host6, valid),
	PACKED_FIELD(2, 1, struct ppe_host6, type),
	PACKED_FIELD(53, 22, struct ppe_host6, addr[0]),
	PACKED_FIELD(85, 54, struct ppe_host6, addr[1]),
	PACKED_FIELD(117, 86, struct ppe_host6, addr[2]),
	PACKED_FIELD(149, 118, struct ppe_host6, addr[3]),
};

static const struct packed_field_u8 ppe_acl_rule_fields[] = {
	PACKED_FIELD(52, 0, struct ppe_acl_rule, key),
	PACKED_FIELD(53, 53, struct ppe_acl_rule, range),
	PACKED_FIELD(54, 54, struct ppe_acl_rule, invert),
	PACKED_FIELD(58, 55, struct ppe_acl_rule, type),
	PACKED_FIELD(60, 59, struct ppe_acl_rule, src_type),
	PACKED_FIELD(68, 61, struct ppe_acl_rule, src),
	PACKED_FIELD(77, 69, struct ppe_acl_rule, prio),
	PACKED_FIELD(78, 78, struct ppe_acl_rule, pool),
	PACKED_FIELD(79, 79, struct ppe_acl_rule, routed),
};

static const struct packed_field_u8 ppe_acl_mask_fields[] = {
	PACKED_FIELD(52, 0, struct ppe_acl_mask, key),
};

static const struct packed_field_u8 ppe_acl_action_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_acl_action, dest_en),
	PACKED_FIELD(2, 1, struct ppe_acl_action, fwd_cmd),
	PACKED_FIELD(14, 3, struct ppe_acl_action, dest),
	PACKED_FIELD(16, 15, struct ppe_acl_action, dest_type),
	PACKED_FIELD(17, 17, struct ppe_acl_action, mirror),
	PACKED_FIELD(49, 18, struct ppe_acl_action, bypass),
	PACKED_FIELD(50, 50, struct ppe_acl_action, s_vid_en),
	PACKED_FIELD(51, 51, struct ppe_acl_action, s_fmt),
	PACKED_FIELD(63, 52, struct ppe_acl_action, s_vid),
	PACKED_FIELD(64, 64, struct ppe_acl_action, c_vid_en),
	PACKED_FIELD(65, 65, struct ppe_acl_action, c_fmt),
	PACKED_FIELD(77, 66, struct ppe_acl_action, c_vid),
	PACKED_FIELD(78, 78, struct ppe_acl_action, tos_en),
	PACKED_FIELD(86, 79, struct ppe_acl_action, tos),
	PACKED_FIELD(87, 87, struct ppe_acl_action, s_pcp_en),
	PACKED_FIELD(90, 88, struct ppe_acl_action, s_pcp),
	PACKED_FIELD(91, 91, struct ppe_acl_action, s_dei_en),
	PACKED_FIELD(92, 92, struct ppe_acl_action, s_dei),
	PACKED_FIELD(93, 93, struct ppe_acl_action, c_pcp_en),
	PACKED_FIELD(96, 94, struct ppe_acl_action, c_pcp),
	PACKED_FIELD(97, 97, struct ppe_acl_action, c_dei_en),
	PACKED_FIELD(98, 98, struct ppe_acl_action, c_dei),
	PACKED_FIELD(99, 99, struct ppe_acl_action, prio_en),
	PACKED_FIELD(103, 100, struct ppe_acl_action, prio),
	PACKED_FIELD(104, 104, struct ppe_acl_action, colour_en),
	PACKED_FIELD(106, 105, struct ppe_acl_action, colour),
	PACKED_FIELD(107, 107, struct ppe_acl_action, meter_en),
	PACKED_FIELD(116, 108, struct ppe_acl_action, meter),
	PACKED_FIELD(117, 117, struct ppe_acl_action, queue_en),
	PACKED_FIELD(125, 118, struct ppe_acl_action, queue),
	PACKED_FIELD(126, 126, struct ppe_acl_action, service_en),
	PACKED_FIELD(134, 127, struct ppe_acl_action, service),
	PACKED_FIELD(135, 135, struct ppe_acl_action, syn_toggle),
	PACKED_FIELD(136, 136, struct ppe_acl_action, cpu_code_en),
	PACKED_FIELD(144, 137, struct ppe_acl_action, cpu_code),
	PACKED_FIELD(145, 145, struct ppe_acl_action, metadata_en),
	PACKED_FIELD(153, 146, struct ppe_acl_action, tos_mask),
	PACKED_FIELD(156, 154, struct ppe_acl_action, prec),
};

static const struct packed_field_u8 ppe_acl_meter_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_acl_meter, enable),
	PACKED_FIELD(1, 1, struct ppe_acl_meter, colour_aware),
	PACKED_FIELD(2, 2, struct ppe_acl_meter, coupling),
	PACKED_FIELD(3, 3, struct ppe_acl_meter, mode),
	PACKED_FIELD(6, 4, struct ppe_acl_meter, unit),
	PACKED_FIELD(7, 7, struct ppe_acl_meter, packets),
	PACKED_FIELD(23, 8, struct ppe_acl_meter, cbs),
	PACKED_FIELD(41, 24, struct ppe_acl_meter, cir),
	PACKED_FIELD(57, 42, struct ppe_acl_meter, ebs),
	PACKED_FIELD(75, 58, struct ppe_acl_meter, eir),
	PACKED_FIELD(76, 76, struct ppe_acl_meter, exceed_prio_en),
	PACKED_FIELD(77, 77, struct ppe_acl_meter, exceed_colour_en),
	PACKED_FIELD(78, 78, struct ppe_acl_meter, exceed_pcp_en),
	PACKED_FIELD(79, 79, struct ppe_acl_meter, exceed_dei_en),
	PACKED_FIELD(83, 80, struct ppe_acl_meter, exceed_prio),
	PACKED_FIELD(85, 84, struct ppe_acl_meter, exceed_colour),
	PACKED_FIELD(88, 86, struct ppe_acl_meter, exceed_pcp),
	PACKED_FIELD(89, 89, struct ppe_acl_meter, exceed_dei),
	PACKED_FIELD(90, 90, struct ppe_acl_meter, violate_forward),
	PACKED_FIELD(91, 91, struct ppe_acl_meter, violate_prio_en),
	PACKED_FIELD(92, 92, struct ppe_acl_meter, violate_colour_en),
	PACKED_FIELD(93, 93, struct ppe_acl_meter, violate_pcp_en),
	PACKED_FIELD(94, 94, struct ppe_acl_meter, violate_dei_en),
	PACKED_FIELD(98, 95, struct ppe_acl_meter, violate_prio),
	PACKED_FIELD(100, 99, struct ppe_acl_meter, violate_colour),
	PACKED_FIELD(103, 101, struct ppe_acl_meter, violate_pcp),
	PACKED_FIELD(104, 104, struct ppe_acl_meter, violate_dei),
};

static const struct packed_field_u8 ppe_port_meter_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_port_meter, enable),
	PACKED_FIELD(1, 1, struct ppe_port_meter, colour_aware),
	PACKED_FIELD(6, 2, struct ppe_port_meter, frames),
	PACKED_FIELD(7, 7, struct ppe_port_meter, coupling),
	PACKED_FIELD(8, 8, struct ppe_port_meter, mode),
	PACKED_FIELD(11, 9, struct ppe_port_meter, unit),
	PACKED_FIELD(12, 12, struct ppe_port_meter, packets),
	PACKED_FIELD(28, 13, struct ppe_port_meter, cbs),
	PACKED_FIELD(46, 29, struct ppe_port_meter, cir),
	PACKED_FIELD(62, 47, struct ppe_port_meter, ebs),
	PACKED_FIELD(80, 63, struct ppe_port_meter, eir),
	PACKED_FIELD(95, 95, struct ppe_port_meter, violate_forward),
};

static const struct packed_field_u8 ppe_node_shaper_fields[] = {
	PACKED_FIELD(17, 0, struct ppe_node_shaper, cir),
	PACKED_FIELD(31, 18, struct ppe_node_shaper, cbs),
	PACKED_FIELD(49, 32, struct ppe_node_shaper, eir),
	PACKED_FIELD(63, 50, struct ppe_node_shaper, ebs),
	PACKED_FIELD(66, 64, struct ppe_node_shaper, unit),
	PACKED_FIELD(67, 67, struct ppe_node_shaper, packets),
	PACKED_FIELD(68, 68, struct ppe_node_shaper, c_enable),
	PACKED_FIELD(69, 69, struct ppe_node_shaper, e_enable),
	PACKED_FIELD(70, 70, struct ppe_node_shaper, coupling),
};

static const struct packed_field_u8 ppe_port_shaper_fields[] = {
	PACKED_FIELD(17, 0, struct ppe_port_shaper, cir),
	PACKED_FIELD(31, 18, struct ppe_port_shaper, cbs),
	PACKED_FIELD(34, 32, struct ppe_port_shaper, unit),
	PACKED_FIELD(35, 35, struct ppe_port_shaper, packets),
	PACKED_FIELD(36, 36, struct ppe_port_shaper, enable),
};

static const struct packed_field_u8 ppe_bm_port_fc_fields[] = {
	PACKED_FIELD(8, 0, struct ppe_bm_port_fc, react),
	PACKED_FIELD(17, 9, struct ppe_bm_port_fc, resume_floor),
	PACKED_FIELD(28, 18, struct ppe_bm_port_fc, resume_off),
	PACKED_FIELD(39, 29, struct ppe_bm_port_fc, ceiling),
	PACKED_FIELD(42, 40, struct ppe_bm_port_fc, weight),
	PACKED_FIELD(43, 43, struct ppe_bm_port_fc, dynamic),
	PACKED_FIELD(54, 44, struct ppe_bm_port_fc, reserved),
};

static const struct packed_field_u8 ppe_ac_uni_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_ac_uni, enable),
	PACKED_FIELD(1, 1, struct ppe_ac_uni, wred),
	PACKED_FIELD(2, 2, struct ppe_ac_uni, force),
	PACKED_FIELD(3, 3, struct ppe_ac_uni, colour_aware),
	PACKED_FIELD(5, 4, struct ppe_ac_uni, group),
	PACKED_FIELD(16, 6, struct ppe_ac_uni, reserved),
	PACKED_FIELD(17, 17, struct ppe_ac_uni, dynamic),
	PACKED_FIELD(20, 18, struct ppe_ac_uni, weight),
	PACKED_FIELD(31, 21, struct ppe_ac_uni, ceiling),
	PACKED_FIELD(42, 32, struct ppe_ac_uni, gap_grn_min),
	PACKED_FIELD(53, 43, struct ppe_ac_uni, gap_yel_max),
	PACKED_FIELD(64, 54, struct ppe_ac_uni, gap_yel_min),
	PACKED_FIELD(75, 65, struct ppe_ac_uni, gap_red_max),
	PACKED_FIELD(86, 76, struct ppe_ac_uni, gap_red_min),
	PACKED_FIELD(97, 87, struct ppe_ac_uni, red_resume),
	PACKED_FIELD(108, 98, struct ppe_ac_uni, yel_resume),
	PACKED_FIELD(119, 109, struct ppe_ac_uni, grn_resume),
};

static const struct packed_field_u8 ppe_frame_fields[] = {
	PACKED_FIELD(11, 0, struct ppe_frame, in),
	PACKED_FIELD(37, 24, struct ppe_frame, len),
	PACKED_FIELD(83, 80, struct ppe_frame, prio),
	PACKED_FIELD(93, 86, struct ppe_frame, code),
	PACKED_FIELD(101, 94, struct ppe_frame, service),
	PACKED_FIELD(157, 110, struct ppe_frame, to),
};

static const struct packed_field_u8 ppe_ac_mul_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_ac_mul, enable),
	PACKED_FIELD(1, 1, struct ppe_ac_mul, force),
	PACKED_FIELD(2, 2, struct ppe_ac_mul, colour_aware),
	PACKED_FIELD(4, 3, struct ppe_ac_mul, group),
	PACKED_FIELD(15, 5, struct ppe_ac_mul, reserved),
	PACKED_FIELD(26, 16, struct ppe_ac_mul, ceiling),
	PACKED_FIELD(37, 27, struct ppe_ac_mul, gap_yel),
	PACKED_FIELD(48, 38, struct ppe_ac_mul, gap_red),
	PACKED_FIELD(59, 49, struct ppe_ac_mul, red_resume),
	PACKED_FIELD(70, 60, struct ppe_ac_mul, yel_resume),
	PACKED_FIELD(81, 71, struct ppe_ac_mul, grn_resume),
};

static const struct packed_field_u8 ppe_ac_grp_fields[] = {
	PACKED_FIELD(0, 0, struct ppe_ac_grp, enable),
	PACKED_FIELD(1, 1, struct ppe_ac_grp, force),
	PACKED_FIELD(2, 2, struct ppe_ac_grp, colour_aware),
	PACKED_FIELD(13, 3, struct ppe_ac_grp, gap_red),
	PACKED_FIELD(24, 14, struct ppe_ac_grp, gap_yel),
	PACKED_FIELD(35, 25, struct ppe_ac_grp, threshold),
	PACKED_FIELD(46, 36, struct ppe_ac_grp, limit),
	PACKED_FIELD(57, 47, struct ppe_ac_grp, red_resume),
	PACKED_FIELD(68, 58, struct ppe_ac_grp, yel_resume),
	PACKED_FIELD(79, 69, struct ppe_ac_grp, grn_resume),
	PACKED_FIELD(90, 80, struct ppe_ac_grp, reserved),
};

/*
 * pack_fields() checks a list while it is compiled, for every length a list may
 * have. With this many lists the compiler would take more than 11 GB, and the
 * KUnit tests check them instead.
 */
#define PPE_LIST_CALL(_fields, _op)					\
	_Generic((_fields),						\
		 const struct packed_field_u8 * : _op##_fields_u8,	\
		 const struct packed_field_u16 * : _op##_fields_u16)

#define PPE_LAYOUT_FUNCS(_name)						\
void ppe_pack_##_name(u32 *w, const struct ppe_##_name *e)		\
{									\
	memset(w, 0, PPE_WORDS_##_name * sizeof(u32));			\
	PPE_LIST_CALL(ppe_##_name##_fields, pack)			\
		(w, PPE_WORDS_##_name * sizeof(u32), e,			\
		 ppe_##_name##_fields,					\
		 ARRAY_SIZE(ppe_##_name##_fields), PPE_QUIRKS);		\
}									\
									\
void ppe_unpack_##_name(const u32 *w, struct ppe_##_name *e)		\
{									\
	PPE_LIST_CALL(ppe_##_name##_fields, unpack)			\
		(w, PPE_WORDS_##_name * sizeof(u32), e,			\
		 ppe_##_name##_fields,					\
		 ARRAY_SIZE(ppe_##_name##_fields), PPE_QUIRKS);		\
}

#define PPE_LAYOUTS(X)							\
	X(fdb) X(vsi) X(mru_mtu) X(app_ctrl) X(rfdb) X(xlt_rule)	\
	X(xlt_action) X(eg_xlt_rule) X(eg_xlt_action) X(eg_l3_if)	\
	X(in_l3_if) X(l3_port) X(my_mac) X(nexthop) X(flow4) X(flow6)	\
	X(host4) X(host6) X(acl_rule) X(acl_mask) X(acl_action)		\
	X(acl_meter) X(port_meter) X(node_shaper) X(port_shaper)	\
	X(bm_port_fc) X(ac_uni) X(frame) X(ac_mul) X(ac_grp)

PPE_LAYOUTS(PPE_LAYOUT_FUNCS)

#if IS_ENABLED(CONFIG_QCOM_PPE_V1_KUNIT_TEST)
#define PPE_LAYOUT_ENTRY(_name) {					\
	.name = #_name,							\
	.fields = ppe_##_name##_fields,					\
	.count = ARRAY_SIZE(ppe_##_name##_fields),			\
	.wide = sizeof(ppe_##_name##_fields[0]) ==			\
		sizeof(struct packed_field_u16),			\
	.words = PPE_WORDS_##_name,					\
	.size = sizeof(struct ppe_##_name),				\
},

const struct ppe_layout ppe_layouts[] = {
	PPE_LAYOUTS(PPE_LAYOUT_ENTRY)
	{}
};
EXPORT_SYMBOL_IF_KUNIT(ppe_layouts);
#endif
