/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OTTO_DSA_H
#define _OTTO_DSA_H

#include <asm/mach-rtl-otto/mach-rtl-otto.h>
#include <net/dsa.h>
#include <net/pkt_cls.h>

#include <linux/hashtable.h>
#include <linux/soc/realtek/otto_table.h>
#include <linux/xarray.h>

/* Highest port count of the supported families; headers below size arrays with it */
#define OTTO_DSA_MAX_PORTS 57

#include "otto_l2.h"
#include "otto_lag.h"
#include "otto_mac.h"
#include "otto_mirror.h"
#include "otto_pie.h"
#include "otto_stats.h"
#include "otto_stp.h"
#include "otto_vlan.h"

#define MAX_PRIOS 8
#define MAX_INTF_MTUS 8

/* special port action controls */
/* values:
 *      0 = FORWARD (default)
 *      1 = DROP
 *      2 = TRAP2CPU
 *      3 = FLOOD IN ALL PORT
 *
 *      Register encoding.
 *      offset = CTRL + (port >> 4) << 2
 *      value/mask = 3 << ((port & 0xF) << 1)
 */

typedef enum {
	BPDU = 0,
	PTP,
	PTP_UDP,
	PTP_ETH2,
	LLDP,
	EAPOL,
	GRATARP,
} rma_ctrl_t;

typedef enum {
	FORWARD = 0,
	DROP,
	TRAP2CPU,
	FLOODALL,
	TRAP2MASTERCPU,
	COPY2CPU,
} action_type_t;

struct rtldsa_93xx_lag_entry {
	u32 trk_port0:6;
	u32 trk_dev0:4;
	u32 trk_port1:6;
	u32 trk_dev1:4;
	u32 trk_port2:6;
	u32 trk_dev2:4;
	u32 trk_port3:6;
	u32 trk_dev3:4;
	u32 trk_port4:6;
	u32 trk_dev4:4;
	u32 trk_port5:6;
	u32 trk_dev5:4;
	u32 trk_port6:6;
	u32 trk_dev6:4;
	u32 trk_port7:6;
	u32 trk_dev7:4;
	u32 sep_kwn_mc_en:1;
	union {
		// for rtl930x
		u32 sep_dlf_bcast_en:1;
		// for rtl931x
		u32 sep_flood_en:1;
	} flood_dlf_bcast;
	u32 ip6_hash_mask_idx:1;
	u32 ip4_hash_mask_idx:1;
	u32 l2_hash_mask_idx:1;
	u32 num_tx_candi:4;
};

struct otto_dsa_qdisc_stats {
	u64 tx_bytes;
	u64 tx_packets;
	u64 drops;
};

struct otto_dsa_tbf {
	u32 handle;
	u64 rate_bytes_ps;
	u32 burst;
	bool child;
	bool offloaded;
	struct otto_dsa_qdisc_stats stats;
};

struct otto_dsa_red {
	u32 handle;
	struct tc_red_qopt_offload_params params;
	bool child;
	bool offloaded;
	struct otto_dsa_qdisc_stats stats;
};

struct otto_dsa_ets {
	u32 handle;
	u16 children;
	bool offloadable;
	bool offloaded;
	u8 weights[MAX_PRIOS];
	struct otto_dsa_qdisc_stats stats;
	struct otto_dsa_tbf queue_tbf[MAX_PRIOS];
	struct otto_dsa_red queue_red[MAX_PRIOS];
};

struct otto_dsa_red_cfg {
	u16 min;
	u16 max;
	u16 rate;
};

struct otto_dsa_queue {
	u64 drops;
	u16 drops_hw;
	u8 ets_weight;
};

struct psample_group;

struct otto_dsa_port {
	bool enable:1;
	bool phy:1;
	bool isolated:1;
	bool qinq:1;
	bool bridged:1;
	bool vlan_filtering:1;
	unsigned long rate_police_egress;
	unsigned long rate_police_ingress;
	unsigned long storm_bcast;
	u32 storm_bcast_police;
	unsigned long sample_cookie;
	struct psample_group __rcu *sample_group;
	u32 sample_rate;
	u32 sample_trunc;
	u8 sample_user_cookie[TC_COOKIE_MAX_SIZE];
	u8 sample_user_cookie_len;
	u16 pie_rules;
	u16 pie_bcast;
	u8 ingress_mirrors;
	u32 ets_handle;
	u16 ets_children;
	bool ets_offloadable;
	bool ets_offloaded;
	struct otto_dsa_qdisc_stats ets_stats;
	struct otto_dsa_tbf tbf;
	struct otto_dsa_tbf tbf_prev;
	struct otto_dsa_tbf queue_tbf[MAX_PRIOS];
	struct otto_dsa_tbf queue_tbf_prev[MAX_PRIOS];
	struct otto_dsa_red red;
	struct otto_dsa_red red_prev;
	struct otto_dsa_red queue_red[MAX_PRIOS];
	struct otto_dsa_red queue_red_prev[MAX_PRIOS];
	struct otto_dsa_ets ets_prev;
	struct otto_dsa_red_cfg red_cfg[MAX_PRIOS];
	struct otto_dsa_queue queues[MAX_PRIOS];
	unsigned long cached_flags;
	u64 pm;
	u16 pvid;
	bool eee_enabled;
	bool eee_tx_lpi;
	bool has_pcs;
	bool inband;
	int led_set;
	int leds_on_this_port;
	struct otto_stats_counter_state counters;
	const struct dsa_port *dp;
};

enum l2_entry_type {
	L2_INVALID = 0,
	L2_UNICAST = 1,
	L2_MULTICAST = 2,
	IP4_MULTICAST = 3,
	IP6_MULTICAST = 4,
};

struct otto_l2_entry {
	u8 mac[6];
	u16 vid;
	u16 rvid;
	u8 port;
	enum l2_entry_type type;
	bool valid:1;
	bool is_static:1;
	bool is_ip_mc:1;
	bool is_ipv6_mc:1;
	bool block_da:1;
	bool block_sa:1;
	bool suspended:1;
	bool next_hop:1;
	bool is_trunk:1;
	bool nh_vlan_target:1;  /* Only RTL83xx: VLAN used for next hop */
	int age;
	u8 trunk;
	u8 stack_dev;
	u16 mc_portmask_index;
	u32 mc_gip;
	u32 mc_sip;
	u16 mc_mac_index;
	u16 nh_route_id;

	/* The following is only valid on RTL931x */
	bool is_open_flow:1;
	bool is_pe_forward:1;
	bool is_local_forward:1;
	bool is_remote_forward:1;
	bool is_l2_tunnel:1;
	bool hash_msb:1;
	int l2_tunnel_id;
	int l2_tunnel_list_id;
};

enum fwd_rule_action {
	FWD_RULE_ACTION_NONE = 0,
	FWD_RULE_ACTION_FWD = 1,
};

enum pie_phase {
	PHASE_VACL = 0,
	PHASE_IACL = 1,
};

/* Intermediate representation of a  Packet Inspection Engine Rule
 * as suggested by the Kernel's tc flower offload subsystem
 * Field meaning is universal across SoC families, but data content is specific
 * to SoC family (e.g. because of different port ranges)
 */
struct pie_rule {
	int id;
	enum pie_phase phase;	/* Phase in which this template is applied */
	int packet_cntr;	/* ID of a packet counter assigned to this rule */
	int octet_cntr;		/* ID of a byte counter assigned to this rule */
	u32 last_packet_cnt;
	u64 last_octet_cnt;

	/* The following are requirements for the pie template */
	bool is_egress;
	bool is_ipv6;		/* This is a rule with IPv6 fields */

	/* Fixed fields that are always matched against on RTL8380 */
	u8 spmmask_fix;
	u8 spn;			/* Source port number */
	bool stacking_port;	/* Source port is stacking port */
	bool mgnt_vlan;		/* Packet arrived on management VLAN */
	bool dmac_hit_sw;	/* The packet's destination MAC matches one of the device's */
	bool content_too_deep;	/* The content of the packet cannot be parsed: too many layers */
	bool not_first_frag;	/* Not the first IP fragment */
	u8 frame_type_l4;	/* 0: UDP, 1: TCP, 2: ICMP/ICMPv6, 3: IGMP */
	u8 frame_type;		/* 0: ARP, 1: L2 only, 2: IPv4, 3: IPv6 */
	bool otag_fmt;		/* 0: outer tag packet, 1: outer priority tag or untagged */
	bool itag_fmt;		/* 0: inner tag packet, 1: inner priority tag or untagged */
	bool otag_exist;	/* packet with outer tag */
	bool itag_exist;	/* packet with inner tag */
	u8 frame_type_l2;	/* 0: Ethernet, 1: LLC_SNAP, 2: LLC_Other, 3: Reserved */
	bool igr_normal_port;	/* Ingress port is not cpu or stacking port */
	u8 tid;			/* The template ID defining the what the templated fields mean */

	/* Masks for the fields that are always matched against on RTL8380 */
	u8 spmmask_fix_m;
	u8 spn_m;
	bool stacking_port_m;
	bool mgnt_vlan_m;
	bool dmac_hit_sw_m;
	bool content_too_deep_m;
	bool not_first_frag_m;
	u8 frame_type_l4_m;
	u8 frame_type_m;
	bool otag_fmt_m;
	bool itag_fmt_m;
	bool otag_exist_m;
	bool itag_exist_m;
	u8 frame_type_l2_m;
	bool igr_normal_port_m;
	u8 tid_m;

	/* Logical operations between rules, special rules for rule numbers apply */
	bool valid;
	bool cond_not;		/* Matches when conditions not match */
	bool cond_and1;		/* And this rule 2n with the next rule 2n+1 in same block */
	bool cond_and2;		/* And this rule m in block 2n with rule m in block 2n+1 */
	bool ivalid;

	/* Actions to be performed */
	bool drop;		/* Drop the packet */
	bool fwd_sel;		/* Forward packet: to port, portmask, dest route, next rule, drop */
	bool ovid_sel;		/* So something to outer vlan-id: shift, re-assign */
	bool ivid_sel;		/* Do something to inner vlan-id: shift, re-assign */
	bool flt_sel;		/* Filter the packet when sending to certain ports */
	bool log_sel;		/* Log the packet in one of the LOG-table counters */
	bool rmk_sel;		/* Re-mark the packet, i.e. change the priority-tag */
	bool meter_sel;		/* Meter the packet, i.e. limit rate of this type of packet */
	bool tagst_sel;		/* Change the ergress tag */
	bool mir_sel;		/* Mirror the packet to a Link Aggregation Group */
	bool nopri_sel;		/* Change the normal priority */
	bool cpupri_sel;	/* Change the CPU priority */
	bool otpid_sel;		/* Change Outer Tag Protocol Identifier (802.1q) */
	bool itpid_sel;		/* Change Inner Tag Protocol Identifier (802.1q) */
	bool shaper_sel;	/* Apply traffic shaper */
	bool mpls_sel;		/* MPLS actions */
	bool bypass_sel;	/* Bypass actions */
	bool fwd_sa_lrn;	/* Learn the source address when forwarding */
	bool fwd_mod_to_cpu;	/* Forward the modified VLAN tag format to CPU-port */

	/* Fields used in predefined templates 0-2 on RTL8380 / 90 / 9300 */
	u64 spm;		/* Source Port Matrix */
	u16 otag;		/* Outer VLAN-ID */
	u8 smac[ETH_ALEN];	/* Source MAC address */
	u8 dmac[ETH_ALEN];	/* Destination MAC address */
	u16 ethertype;		/* Ethernet frame type field in ethernet header */
	u16 itag;		/* Inner VLAN-ID */
	u16 field_range_check;
	u32 sip;		/* Source IP */
	struct in6_addr sip6;	/* IPv6 Source IP */
	u32 dip;		/* Destination IP */
	struct in6_addr dip6;	/* IPv6 Destination IP */
	u16 tos_proto;		/* IPv4: TOS + Protocol fields, IPv6: Traffic class + next header */
	u16 sport;		/* TCP/UDP source port */
	u16 dport;		/* TCP/UDP destination port */
	u16 icmp_igmp;		/* ICMP or IGMP type in bits 15:8, code in 7:0 */
	u16 tcp_info;
	u16 dsap_ssap;		/* Destination / Source Service Access Point bytes (802.3) */

	u64 spm_m;
	u16 otag_m;
	u8 smac_m[ETH_ALEN];
	u8 dmac_m[ETH_ALEN];
	u16 ethertype_m;
	u16 itag_m;
	u16 field_range_check_m;
	u32 sip_m;
	struct in6_addr sip6_m;	/* IPv6 Source IP mask */
	u32 dip_m;
	struct in6_addr dip6_m;	/* IPv6 Destination IP mask */
	u16 tos_proto_m;
	u16 sport_m;
	u16 dport_m;
	u16 icmp_igmp_m;
	u16 tcp_info_m;
	u16 dsap_ssap_m;

	/* Data associated with actions */
	u8 fwd_act;		/* Type of forwarding action */
				/* 0: permit, 1: drop, 2: copy to port id, 4: copy to portmask */
				/* 4: redirect to portid, 5: redirect to portmask */
				/* 6: route, 7: vlan leaky (only 8380) */
	u16 fwd_data;		/* Additional data for forwarding action, e.g. destination port */
	u8 ovid_act;
	u16 ovid_data;		/* Outer VLAN ID */
	u8 ivid_act;
	u16 ivid_data;		/* Inner VLAN ID */
	u16 flt_data;		/* Filtering data */
	u16 log_data;		/* ID of packet or octet counter in LOG table, on RTL93xx */
				/* unnecessary since PIE-Rule-ID == LOG-counter-ID */
	bool log_octets;
	u8 mpls_act;		/* MPLS action type */
	u16 mpls_lib_idx;	/* MPLS action data */

	u16 rmk_data;		/* Data for remarking */
	u16 meter_data;		/* ID of meter for bandwidth control */
	u16 tagst_data;
	u16 mir_data;
	u16 nopri_data;
	u16 cpupri_data;
	u16 otpid_data;
	u16 itpid_data;
	u16 shaper_data;

	/* Bypass actions, ignored on RTL8380 */
	bool bypass_all;	/* Not clear */
	bool bypass_igr_stp;	/* Bypass Ingress STP state */
	bool bypass_ibc_sc;	/* Bypass Ingress Bandwidth Control and Storm Control */
};

struct otto_dsa_cfg {
	const struct dsa_switch_ops *switch_ops;
	const struct phylink_mac_ops *phylink_mac_ops;
	int stat_port_rst;
	int stat_rst;
	void (*stat_init)(struct otto_dsa_priv *priv);
	int stat_port_std_mib;
	int stat_port_prv_mib;
	const struct otto_stats_mib_desc *mib_desc;
	const struct otto_stats_drop_desc *drop_desc;
	u64 (*stat_port_table_read)(int port, unsigned int mib_size, unsigned int offset, bool is_pvt);
	void (*stat_counters_lock)(struct otto_dsa_priv *priv, int port);
	void (*stat_counters_unlock)(struct otto_dsa_priv *priv, int port);

	/**
	 * @stat_update_counters_atomically: When set, the SoC family allows atomically retrieving
	 * of statistic counters using this function.  This function must not require "might_sleep"
	 * code.
	 *
	 * Any SoC family which requires stat_port_table_read must use the table
	 * otto_stats_counters_(un)lock_table helpers. They are using a mutex for locking. The counters
	 * update is therefore not atomic.
	 */
	void (*stat_update_counters_atomically)(struct otto_dsa_priv *priv, int port);
	unsigned long stat_counter_poll_interval;
	int (*port_iso_ctrl)(int p);
	void (*traffic_enable)(struct otto_dsa_priv *priv, int source, int dest);
	void (*traffic_disable)(struct otto_dsa_priv *priv, int source, int dest);
	void (*traffic_set)(struct otto_dsa_priv *priv, int source, u64 dest_matrix);
	int l2_ctrl_1;
	bool high_res_l2_age;
	u32 self_mac_trap_ctrl;
	u32 l2_port_aging_out;
	int isr_glb_src;
	int isr_port_link_sts_chg;
	int imr_port_link_sts_chg;
	int imr_glb;
	int n_counters;
	int n_pie_blocks;
	/* PIE rule ID doubles as the LOG-table counter ID (RTL930x) */
	bool pie_rule_id_is_log_counter;
	/* The PIE takes ingress tc flower rules */
	bool pie_cls_flower;
	bool pie_mirror_group;
	u8 num_lag_ids;
	u8 cpu_port;
	u8 port_ignore;
	u8 l2_bucket_size;
	u16 n_mst;
	enum otto_table_id l2_uc_tbl;
	enum otto_table_id l2_cam_tbl;
	/* An L3 next hop can name a CAM entry by its L2 index */
	bool l2_cam_nexthop;
	int trk_ctrl;
	int trk_hash_ctrl;
	int pri_sel_port_pri;
	int pri_sel_remap_dscp;
	int pri_sel_port_tbl_idx;
	void (*stp_init)(struct otto_dsa_priv *priv);
	void (*vlan_tables_read)(u32 vlan, struct otto_vlan_info *info);
	void (*vlan_set_tagged)(u32 vlan, struct otto_vlan_info *info);
	void (*vlan_set_untagged)(u32 vlan, u64 portmask);
	int (*vlan_profile_get)(struct otto_dsa_priv *priv, int index,
				struct otto_vlan_profile *profile);
	void (*vlan_profile_dump)(struct otto_dsa_priv *priv, int index);
	void (*vlan_profile_setup)(struct otto_dsa_priv *priv, int profile);
	void (*vlan_port_pvidmode_set)(struct otto_dsa_priv *priv, int port, enum pbvlan_type type,
				       enum pbvlan_mode mode);
	void (*vlan_port_pvid_set)(struct otto_dsa_priv *priv, int port, enum pbvlan_type type,
				   int pvid);
	void (*vlan_port_keep_tag_set)(struct otto_dsa_priv *priv, int port, bool keep_outer,
				       bool keep_inner);
	void (*vlan_set_egr_filter)(struct otto_dsa_priv *priv, int port, enum egr_filter state);
	void (*l2_enable_bcast_flood)(struct otto_dsa_priv *priv, int port, bool enable);
	void (*l2_enable_flood)(struct otto_dsa_priv *priv, int port, bool enable);
	void (*l2_enable_learning)(struct otto_dsa_priv *priv, int port, bool enable);
	void (*l2_enable_mcast_flood)(struct otto_dsa_priv *priv, int port, bool enable);
	int (*l2_fast_age)(struct otto_dsa_priv *priv, int port, int vid);
	u64 (*l2_read_cam)(int idx, struct otto_l2_entry *e);
	u64 (*l2_read_entry_using_hash)(u32 hash, u32 position, struct otto_l2_entry *e);
	u64 (*l2_read_mcast_pmask)(int idx);
	void (*l2_set_port_new_sa_trap)(struct otto_dsa_priv *priv, int port, bool trap);
	void (*l2_set_uc_lm_act)(struct otto_dsa_priv *priv, int port, u32 action);
	void (*l2_write_cam)(int idx, struct otto_l2_entry *e);
	void (*l2_write_entry_using_hash)(struct otto_dsa_priv *priv, u32 hash, u32 pos,
					struct otto_l2_entry *e);
	void (*l2_write_mcast_pmask)(int idx, u64 portmask);
	void (*set_static_move_action)(struct otto_dsa_priv *priv, int port, bool forward);
	int (*stp_get)(struct otto_dsa_priv *priv, u16 msti, int port);
	void (*stp_set)(struct otto_dsa_priv *priv, u16 msti, int port, int state);
	int mac_link_sts;
	struct rtldsa_mac_force_mode_cfg mac_force_mode;
	u32 mac_force_mode_eee_mask;
	int  (*mac_force_mode_ctrl)(int port);
	int  (*mac_port_ctrl)(int port);
	int (*mac_link_state_source_set)(struct otto_dsa_priv *priv,
					 int port,
					 enum rtldsa_mac_link_state_source source,
					 phy_interface_t interface);

	/**
	 * @mac_capabilities: supported MAC capabilities
	 */
	unsigned long mac_capabilities;

	/**
	 * @mac_max_len_reg: Return the switch register holding the MAC maximum
	 * accepted L2 frame length of user port @p. Families whose limit is one
	 * register for the whole switch leave this unset and set
	 * @mac_max_len_ctrl instead.
	 */
	int  (*mac_max_len_reg)(int p);

	/**
	 * @mac_max_len_ctrl: Register holding that same limit for every port of
	 * the switch at once, on the families that have no per port register.
	 * Set this or @mac_max_len_reg, never both.
	 */
	int mac_max_len_ctrl;

	/**
	 * @mac_max_len_ctrl_dup: Second register mirroring @mac_max_len_ctrl,
	 * where the family has one. The vendor SDK writes both.
	 */
	int mac_max_len_ctrl_dup;

	/**
	 * @max_frame: Largest L2 frame the family switches, and what turns the
	 * MTU operations on: families leaving it unset keep the ether_setup()
	 * default MTU and refuse changes. Set together with a max-length
	 * register.
	 */
	int max_frame;
	int (*mirror_get_config)(struct otto_mirror_config *config, int group, int port);

	int  (*l2_port_new_salrn)(int port);
	int (*set_ageing_time)(struct otto_dsa_priv *priv, unsigned long msec);
	int (*port_rate_police_add)(struct dsa_switch *ds, int port,
				    const struct flow_action_entry *act, bool ingress);
	int (*port_rate_police_del)(struct dsa_switch *ds, int port, struct flow_cls_offload *cls,
				    bool ingress);
	void (*print_matrix)(struct otto_dsa_priv *priv);
	int rma_bpdu_fld_pmask;
	int spcl_trap_eapol_ctrl;
	/* EEE operations are called with reg_mutex held */
	void (*mac_init_eee)(struct otto_dsa_priv *priv, bool enable);
	void (*mac_set_eee)(struct otto_dsa_priv *priv, int port, bool enable);
	u64 (*l2_hash_seed)(u64 mac, u32 vid);
	u32 (*l2_hash_key)(struct otto_dsa_priv *priv, u64 seed);
	u32 vlan_port_aft;
	u32 vlan_port_igr_fltr;
	void (*vlan_fwd_on_inner)(struct otto_dsa_priv *priv, int port, bool is_set);
	void (*vlan_qinq_setup)(struct otto_dsa_priv *priv);
	void (*vlan_port_qinq_set)(struct otto_dsa_priv *priv, int port, bool enable);
	void (*pie_init)(struct otto_dsa_priv *priv);
	int (*pie_rule_read)(struct otto_dsa_priv *priv, int idx, struct  pie_rule *pr);
	int (*pie_rule_write)(struct otto_dsa_priv *priv, int idx, struct pie_rule *pr);
	int (*pie_rule_add)(struct otto_dsa_priv *priv, struct pie_rule *rule);
	void (*pie_rule_rm)(struct otto_dsa_priv *priv, struct pie_rule *rule);
	void (*l2_learning_setup)(struct otto_dsa_priv *priv);
	u32 (*packet_cntr_read)(struct otto_dsa_priv *priv, int counter);
	void (*packet_cntr_clear)(struct otto_dsa_priv *priv, int counter);
	void (*set_receive_management_action)(struct otto_dsa_priv *priv, int port,
					      rma_ctrl_t type, action_type_t action);
	void (*led_init)(struct otto_dsa_priv *priv);
	u32 (*get_egress_rate)(struct otto_dsa_priv *priv, int port);
	int (*set_egress_rate)(struct otto_dsa_priv *priv, int port, u32 rate);
	void (*qos_queue_sched_set)(struct otto_dsa_priv *priv, int port, int queue, u32 weight,
				    bool strict);
	int (*qos_red_set)(struct otto_dsa_priv *priv, int port,
			   const struct tc_red_qopt_offload_params **p);
	void (*qos_queue_drops_update)(struct otto_dsa_priv *priv, int port);
	int (*tc_egress_shaper_set)(struct otto_dsa_priv *priv, int port, int queue,
				    u64 rate_bytes_ps, u32 burst);
	u32 tc_max_burst;
	int sflow_ctrl;
	void (*storm_init)(struct otto_dsa_priv *priv);
	int (*storm_bcast_set)(struct otto_dsa_priv *priv, int port, u32 rate, u32 burst);
	u32 storm_milli_pkts;
	u32 storm_max_rate;
	u32 storm_max_burst;
	void (*qos_init)(struct otto_dsa_priv *priv);
	int (*trk_mbr_ctr)(int group);
	void (*lag_switch_init)(struct otto_dsa_priv *priv);
	void (*prepare_lag_fdb)(struct otto_l2_entry *e, int lag_group);
	int (*lag_set_port_members)(struct otto_dsa_priv *priv, int group, u64 members,
				    struct netdev_lag_upper_info *info);
	/**
	 * @lag_tx_uses_member_mask: Write only LAG members with lag_tx_enabled
	 * to the trunk member mask and keep the others blocking in hardware
	 * STP.
	 */
	bool lag_tx_uses_member_mask;
	/**
	 * @lag_offload_l34: Offload bonds with xmit_hash_policy layer3+4; the
	 * hash setup of this family programs the L4 port bits.
	 */
	bool lag_offload_l34;
	int (*lag_setup_algomask)(struct otto_dsa_priv *priv, int group,
				  struct netdev_lag_upper_info *info);
	int (*lag_set_distribution_algorithm)(struct otto_dsa_priv *priv,
					      int group, int algoidx,
					      u32 algomask);
	void (*lag_set_local_group_id)(struct otto_dsa_priv *priv,
				       int local_group, int global_group, bool valid);
	void (*lag_write_data)(u32 data[], struct rtldsa_93xx_lag_entry *e);
	void (*lag_fill_data)(u32 data[], struct rtldsa_93xx_lag_entry *e);
	void (*lag_set_local_port2group)(struct otto_dsa_priv *priv,
					 int group, int port, bool valid);
	void (*lag_set_port2group)(int group, int port, bool valid);
	int (*lag_table)(void);
	void (*lag_sync_tables)(struct otto_dsa_priv *priv);
};

struct otto_dsa_priv {
	/* Switch operation */
	struct dsa_switch *ds;
	struct device *dev;
	u16 family_id;
	struct otto_dsa_port ports[OTTO_DSA_MAX_PORTS];
	struct regmap *map;
	struct mutex reg_mutex;		/* Mutex for individual register manipulations */
	struct mutex pie_mutex;		/* Mutex for Packet Inspection Engine */
	u32 pie_failed_blocks;		/* RTL930x blocks disabled after failed rollback */
	int link_state_irq;
	bool link_state_irq_requested;
	int mirror_group_ports[4];
	int mirror_group_flower[4];	/* flower rules mirroring through each group */
	const struct otto_dsa_cfg *r;
	struct otto_l3_ctrl *l3_ctrl;
	u64 irq_mask;
	struct dentry *stats_dbgfs_dir;

	/** @lags_port_members: Port (bit) is part of a specific LAG */
	u64 lags_port_members[MAX_LAGS];

	/** @lag_primary: port of a LAG is primary (repesenting) and is added to
	 * the port matrix
	 */
	int lag_primary[MAX_LAGS];

	/**
	 * @lag_non_primary: Port (bit) is part of any LAG but not the
	 * first/primary port which needs to be added in the port matrix
	 */
	u64 lag_non_primary;

	/** @vlan_proto: bridge VLAN protocol (ETH_P_*) owning each VID, 0 if none */
	u16 vlan_proto[MAX_VLANS];

	/** @lagmembers: Port (bit) is part of any LAG */
	u64 lagmembers;

	/** @red_ports: Port (bit) has RED offloaded */
	u64 red_ports;

	/** @red_cfg: RED setting of each queue, shared by all ports in @red_ports */
	struct otto_dsa_red_cfg red_cfg[MAX_PRIOS];

	/** @drops_ports: Port (bit) has the drop counters of its queues polled */
	u64 drops_ports;
	struct delayed_work drops_work;
	struct workqueue_struct *wq;
	bool eee_enabled;
	unsigned long mc_group_bm[MAX_MC_GROUPS >> 5];
	/**
	 * @mc_lag_del: Per multicast group, the LAG members (bit) that already
	 * asked to delete the entry. A bridge replays the deletion for every
	 * member, but only the primary member holds the group bit.
	 */
	u64 mc_lag_del[MAX_MC_GROUPS];
	struct rhashtable tc_ht;
	bool tc_initialized;
	struct mutex tc_flow_lock;	/* Serializes tc flower add/del/stats */
	unsigned long pie_use_bm[MAX_PIE_ENTRIES >> 5];
	unsigned long octet_cntr_use_bm[MAX_COUNTERS >> 5];
	unsigned long packet_cntr_use_bm[MAX_COUNTERS >> 4];
	u16 intf_mtus[MAX_INTF_MTUS];
	int intf_mtu_count[MAX_INTF_MTUS];

	struct delayed_work counters_work;

	/**
	 * @counters_lock: Protects the hardware reads happening from MIB
	 * callbacks and the workqueue which reads the data
	 * periodically.
	 */
	struct mutex counters_lock;

	struct notifier_block vlan_mac_nb;
	struct delayed_work vlan_mac_work;
	u8 vlan_mac_retry_shift;

	/* What keeps the L2 entries, by L2 index and by key, see otto_fdb.c */
	struct xarray l2_holds;
	DECLARE_HASHTABLE(l2_hold_keys, 10);
	u64 l2_hold_gen;
	/* L2 indices below l2_hash_rows name hash table rows, the rest CAM rows */
	int l2_hash_rows;
	int l2_rows;

	/**
	 * @msts: MSTI to HW MST slot allocations. index 0 is for HW slot 1 because CIST is
	 * not stored in @msts
	 */
	struct rtldsa_mst msts[];
};

struct fdb_update_work {
	struct work_struct work;
	struct net_device *ndev;
	u64 macs[];
};

int otto_dsa_fast_age(struct otto_dsa_priv *priv, int port, int vid);
void rtldsa_port_fast_age(struct dsa_switch *ds, int port);
int rtl83xx_port_is_under(const struct net_device *dev, struct otto_dsa_priv *priv);

/* RTL930x-specific */
u32 otto_l2_930x_hash(struct otto_dsa_priv *priv, u64 seed);

/*
 * TODO: The following functions are currently not in use. So compiler will complain if
 * they are static and not made available externally. To preserve them for future use
 * collect them in this section.
 */

void rtl9300_dump_debug(struct otto_dsa_priv *priv);

extern const struct dsa_switch_ops rtldsa_83xx_switch_ops;
extern const struct dsa_switch_ops rtldsa_93xx_switch_ops;

extern const struct otto_dsa_cfg otto_dsa_838x_cfg;
extern const struct otto_dsa_cfg otto_dsa_839x_cfg;
extern const struct otto_dsa_cfg otto_dsa_930x_cfg;
extern const struct otto_dsa_cfg otto_dsa_931x_cfg;

/* TODO actually from arch/mips/rtl838x/prom.c */
extern struct rtl83xx_soc_info soc_info;

#endif /* _OTTO_DSA_H */
