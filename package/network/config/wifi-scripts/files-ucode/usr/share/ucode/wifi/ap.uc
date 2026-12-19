'use strict';

import * as libuci from 'uci';
import { md5 } from 'digest';
import * as fs from 'fs';

import {
	append, append_raw, append_value, append_vars, append_list, append_string_vars, comment, config_mark,
	config_rewind, push_config, set_default, touch_file
} from 'wifi.common';
import * as netifd from 'wifi.netifd';
import * as iface from 'wifi.iface';

const PSK_HEX = /^[0-9a-fA-F]{64}$/;

function key_kind(key) {
	const n = length(key);

	if (n == 64)
		return match(key, PSK_HEX) ? 'psk' : 'invalid';
	if (n >= 8 && n <= 63)
		return 'passphrase';

	return n ? 'invalid' : null;
}

const WPS_AUTH_TYPES = [ 'none', 'owe', 'psk', 'psk2', 'sae', 'psk-sae', 'psk-sae-compat' ];

function wps_enabled(config, band) {
	return band != '6g' && config.multi_ap != 1 && (config.auth_type in WPS_AUTH_TYPES) &&
		!!(length(config.config_methods) || config.wps_pushbutton || config.wps_label);
}

/* local generation covers FT-PSK only */
function ft_psk_local_default(config) {
	return config.auth_type == 'psk' && !config.rsno2_sae;
}

function sae_password_option(config) {
	if (config.sae_password_file)
		return true;

	for (let option in config.hostapd_bss_options)
		if (wildcard(option, 'sae_password=*') || wildcard(option, 'sae_password_file=*'))
			return true;

	return false;
}

/* SAE needs a passphrase or sae_password entries: a 64 hex digit key is a
 * raw PSK */
function sae_password_available(config) {
	return !!config.ppsk || key_kind(config.key) == 'passphrase' || !!config.sae_station_passwords ||
		sae_password_option(config);
}

/* options hostapd parses only when built with a feature that wpad-basic and
 * wpad-mini leave out; hostapd refuses its whole configuration, every BSS of
 * the radio, at a line it cannot parse */
const FEATURE_OPTIONS = [
	{ feature: 'wnm-ap', refusal: 'WNM_NOT_SUPPORTED',
	  options: [ 'bss_transition', 'wnm_sleep_mode', 'wnm_sleep_mode_no_keys' ] },
	{ feature: 'mbo', refusal: 'MBO_NOT_SUPPORTED', options: [ 'mbo' ] },
	{ feature: 'proxyarp', refusal: 'PROXYARP_NOT_SUPPORTED', options: [ 'proxy_arp' ] },
];

let hostapd_features = {};

function hostapd_has_feature(feature) {
	hostapd_features[feature] ??= system(`/usr/sbin/hostapd -v${feature} >/dev/null 2>&1`) == 0;

	return hostapd_features[feature];
}

/* without the feature, leave such an option out when it is off, and refuse
 * only this BSS when it is on */
function feature_refusal(config) {
	for (let entry in FEATURE_OPTIONS) {
		let set = filter(entry.options, (option) => config[option] != null);

		if (!length(set) || hostapd_has_feature(entry.feature))
			continue;

		for (let option in set) {
			if (config[option])
				return entry.refusal;

			delete config[option];
		}
	}

	return null;
}

function bss_refusal(config, band) {
	const personal = config.auth_type in [ 'psk', 'psk2', 'sae', 'psk-sae', 'psk-sae-compat' ];
	const kind = key_kind(config.key);

	if (personal && !config.ppsk && kind == 'invalid')
		return 'INVALID_WPA_PSK';

	/* outside 6 GHz, psk-sae-compat offers SAE in the RSNE Override element */
	const sae_needed = config.auth_type in [ 'sae', 'psk-sae', 'psk-sae-compat' ];
	const mld_sae = config.auth_type == 'psk' && config.rsno2_sae;
	const sae_password = sae_password_available(config);

	if (personal && sae_needed && !sae_password)
		return 'SAE_NO_PASSWORD';
	if (personal && mld_sae && !sae_password)
		return 'MLD_SAE_NO_PASSWORD';

	if (wps_enabled(config, band) && config.multi_ap && config.multi_ap_backhaul_ssid &&
	    index([ 'psk', 'passphrase' ], key_kind(config.multi_ap_backhaul_key)) < 0)
		return 'INVALID_WPA_PSK';

	if (config.ieee80211r && config.wpa >= 2 &&
	    !(config.ft_psk_generate_local ?? ft_psk_local_default(config)) &&
	    (!config.r0kh || !config.r1kh) && !config.auth_server_shared_secret && !config.key)
		return 'FT_KEY_CANT_BE_DERIVED';

	return null;
}

/* the entries iface_sae_stations() writes */
function station_password_count(stas) {
	let n = 0;

	for (let k, sta in stas)
		if (sta.config.mac && sta.config.key)
			n += length(sta.config.mac);

	return n;
}

function mld_links(link_config, dev_config, phy_features, rsno2) {
	let links = [];

	for (let band in link_config.mlo_bands) {
		let config = { ...link_config };
		config.encryption = iface.encryption_band(config.encryption, band, config.mlo_bands);
		iface.parse_encryption(config, { ...dev_config, band }, phy_features, rsno2);
		push(links, { band, config });
	}

	return links;
}

/* WPA3 Specification v3.5 14.2: an AP MLD includes an identical RSNE
 * Override 2 element on all links, so a link that needs it adds it to all.
 * With sae_ext_key 0 and no SAE password, the AP MLD sends none, so that a
 * raw PSK keeps working. */
function mld_rsno2(link_config, dev_config, phy_features) {
	if (link_config.sae_ext_key === false && !sae_password_available(link_config))
		return false;

	for (let link in mld_links(link_config, dev_config, phy_features))
		if (link.config.rsno2_sae)
			return true;

	return false;
}

/* a refusal on any band refuses every link of the AP MLD */
function mld_refusal(link_config, dev_config, phy_features, rsno2) {
	for (let link in mld_links(link_config, dev_config, phy_features, rsno2)) {
		const reason = bss_refusal(link.config, link.band);
		if (reason)
			return reason;
	}

	return null;
}

function iface_setup(config) {
	switch(config.fixup) {
	case 'owe':
		config.ignore_broadcast_ssid = true;
		config.ssid = config.ssid + 'OWE';
		break;

	case 'owe-transition':
		let ifname = config.ifname;
		config.ifname = config.owe_transition_ifname;
		config.owe_transition_ifname = ifname;
		config.owe_transition_ssid = config.ssid + 'OWE';
		config.encryption = 'none';
		config.ignore_broadcast_ssid = false;
		/* the transition BSS needs its own address, not the main BSS's */
		config.macaddr = null;
		delete config.default_macaddr;
		delete config.random_macaddr;
		iface.prepare(config);
		break;
	}

	comment('Setup interface: ' + config.ifname);

	config.bridge = config.network_bridge;
	config.snoop_iface = config.proxy_arp ? config.network_ifname : null;
	if (!config.wds)
		config.wds_bridge = null;
	else
		config.wds_sta = true;

	/* hostapd copies bridge= into an empty wds_bridge, so wds_bridge= must
	 * follow bridge= in append_vars() */
	if (config.bridge)
		set_default(config, 'wds_bridge', '');

	if (!config.idx)
		append('interface', config.ifname);
	else
		append('bss', config.ifname);

	if (config.multicast_to_unicast || config.proxy_arp)
		config.ap_isolate = 1;

	if (config.proxy_arp)
		set_default(config, 'na_mcast_to_ucast', true);

	append('bssid', config.macaddr);
	config.ssid2 = config.ssid;
	config.wmm_enabled = 1;
	append_string_vars(config, [ 'ssid2' ]);

	/* vendor_elements is a single concatenated hex blob, not one per line */
	if (type(config.vendor_elements) == 'array')
		config.vendor_elements = join('', config.vendor_elements);

	append_vars(config, [
		'ctrl_interface', 'ap_isolate', 'max_num_sta', 'ap_max_inactivity', 'airtime_bss_weight',
		'airtime_bss_limit', 'airtime_sta_weight', 'bss_load_update_period', 'chan_util_avg_period',
		'disassoc_low_ack', 'skip_inactivity_poll', 'ignore_broadcast_ssid', 'uapsd_advertisement_enabled',
		'utf8_ssid', 'multi_ap', 'multi_ap_vlanid', 'multi_ap_profile', 'tdls_prohibit', 'bridge',
		'wds_sta', 'wds_bridge', 'snoop_iface', 'vendor_elements', 'nas_identifier', 'radius_acct_interim_interval',
		'spp_amsdu', 'multicast_to_unicast', 'preamble', 'proxy_arp', 'per_sta_vif', 'mbo',
		'bss_transition', 'wnm_sleep_mode', 'wnm_sleep_mode_no_keys', 'qos_map_set', 'max_listen_int',
		'dtim_period', 'wmm_enabled', 'start_disabled', 'na_mcast_to_ucast', 'no_probe_resp_if_max_sta',
	]);
}

function iface_authentication_server(config) {
	for (let server in config.auth_server_addr) {
		append('auth_server_addr', server);
		append_vars(config, [ 'auth_server_port', 'auth_server_shared_secret' ]);
	}

	append_list(config, [ 'radius_auth_req_attr' ]);
}

function iface_accounting_server(config) {
	for (let server in config.acct_server_addr) {
		append('acct_server_addr', server);
		append_vars(config, [ 'acct_server_port', 'acct_server_shared_secret' ]);
	}

	append_list(config, [ 'radius_acct_req_attr' ]);
}

function iface_auth_type(config, band, eht) {
	if (config.auth_type in [ 'sae', 'owe', 'eap2', 'eap192', 'dpp' ])
		config.ieee80211w = 2;

	if (config.auth_type in [ 'psk-sae', 'eap-eap2' ])
		set_default(config, 'ieee80211w', 1);

	/* IEEE 802.11-2024 12.12.2: MFPR on 6 GHz */
	if (band == '6g' && config.wpa)
		config.ieee80211w = 2;

	/* IEEE 802.11be-2024 12.12.9: beacon protection on EHT, which needs PMF */
	if (eht && (config.wpa & 2) && config.auth_type != 'psk-sae-compat')
		set_default(config, 'ieee80211w', 1);

	if (config.auth_type == 'psk-sae-compat') {
		if (band != '6g') {
			set_default(config, 'ieee80211w', 0);
			config.rsn_override_mfp = 2;
			config.rsn_override_omit_rsnxe = 1;
			if (config.mlo)
				config.rsn_override_mlo_compat = 1;
		}
	}

	if (config.rsn_override_pairwise_2)
		config.rsn_override_mfp_2 = 2;

	/* Easy Connect 3.0 8.4.2: PMF for every association with the DPP AKM.
	 * Optional keeps the other AKM open to stations without PMF. */
	if (config.dpp && !config.ieee80211w)
		config.ieee80211w = 1;

	/* hostapd_config_check_bss() refuses MBO with WPA2 and OCV without PMF */
	if ((config.mbo || config.ocv) && (config.wpa & 2) && !config.ieee80211w)
		config.ieee80211w = 1;

	if (config.auth_type == 'owe') {
		set_default(config, 'owe_groups', '19 20 21');
		set_default(config, 'owe_ptk_workaround', 1);
	}

	if (config.auth_type in [ 'sae', 'psk-sae', 'psk-sae-compat' ] || config.rsno2_sae) {
		config.sae_require_mfp = 1;
		set_default(config, 'sae_groups', '19 20 21');
		/* IEEE 802.11be-2024 12.6.2: same RSNXE on all links, and hostapd
		 * enables H2E for sae_pwe 0 on 6 GHz only */
		if (config.sae_pwe === 0 && config.mlo && index(config.mlo_bands ?? [], '6g') >= 0 &&
		    config.auth_type in [ 'sae', 'psk-sae' ])
			delete config.sae_pwe;
		if (band == '6g')
			set_default(config, 'sae_pwe', 1);
		else
			set_default(config, 'sae_pwe', 2);
	}

	if (config.own_ip_addr)
		config.dynamic_own_ip_addr = null;

	if (!config.wpa)
		config.wpa_disable_eapol_key_retries = null;

	switch(config.auth_type) {
	case 'none':
	case 'owe':
		config.wps_state = 1;

		append_string_vars(config, [ 'owe_transition_ssid' ]);
		append_vars(config, [
			'owe_transition_bssid', 'owe_transition_ifname',
		]);
		break;

	case 'dpp':
		append_vars(config, [
			'dpp_connector', 'dpp_csign', 'dpp_netaccesskey',
		]);
		break;

	case 'psk':
	case 'psk2':
	case 'sae':
	case 'psk-sae':
	case 'psk-sae-compat':
		config.vlan_possible = 1;

		if (config.ppsk) {
			iface_authentication_server(config);
			config.macaddr_acl = 2;
			config.wpa_psk_radius = 2;
		} else if (key_kind(config.key) == 'psk') {
			config.wpa_psk = config.key;
		} else if (key_kind(config.key) == 'passphrase') {
			config.wpa_passphrase = config.key;
		}

		if (config.auth_type in [ 'psk', 'psk-sae', 'psk-sae-compat' ] && band != '6g') {
			set_default(config, 'wpa_psk_file', `/var/run/hostapd-${config.ifname}.psk`);
			touch_file(config.wpa_psk_file);
		}

		if (config.auth_type in [ 'sae', 'psk-sae', 'psk-sae-compat' ] || config.rsno2_sae) {
			set_default(config, 'sae_password_file', `/var/run/hostapd-${config.ifname}.sae`);
			touch_file(config.sae_password_file);
		}
		break;

	case 'eap':
	case 'eap2':
	case 'eap-eap2':
	case 'eap192':
		config.vlan_possible = 1;

		if (config.fils) {
			set_default(config, 'erp_domain', config.mobility_domain);
			set_default(config, 'erp_domain', substr(md5(config.ssid + '\n'), 0, 8));
			set_default(config, 'fils_realm', config.erp_domain);
			set_default(config, 'erp_send_reauth_start', 1);
			set_default(config, 'fils_cache_id', substr(md5(config.fils_realm + '\n'), 0, 4));
		}

		if (!config.eap_server) {
			iface_authentication_server(config);
			iface_accounting_server(config);
		}

		if (config.radius_das_client && config.radius_das_secret) {
			set_default(config, 'radius_das_port', 3799);
			config.radius_das_client = config.radius_das_client + ' ' + config.radius_das_secret;
		}

		set_default(config, 'eapol_version', config.wpa & 1);
		if (!config.eapol_version)
			config.eapol_version = null;
		append('eapol_key_index_workaround', '1');
		append('ieee8021x', '1');

		break;
	}

	append_vars(config, [
		'sae_require_mfp', 'sae_password_file', 'sae_pwe', 'sae_groups', 'sae_track_password', 'time_advertisement', 'time_zone',
		'wpa_group_rekey', 'wpa_ptk_rekey', 'wpa_gmk_rekey', 'wpa_strict_rekey',
		'macaddr_acl', 'wpa_psk_radius', 'wpa_psk', 'wpa_passphrase', 'wpa_psk_file',
		'eapol_version', 'dynamic_vlan', 'radius_request_cui', 'eap_reauth_period',
		'radius_das_client', 'radius_das_port', 'owe_groups', 'owe_ptk_workaround', 'own_ip_addr', 'dynamic_own_ip_addr',
		'wpa_disable_eapol_key_retries', 'auth_algs', 'wpa', 'wpa_pairwise',
		'erp_domain', 'fils_realm', 'erp_send_reauth_start', 'fils_cache_id'
	]);

	if (config.dpp && config.auth_type != 'dpp')
		append_vars(config, [
			'dpp_connector', 'dpp_csign', 'dpp_netaccesskey',
		]);
}

function iface_ppsk(config) {
	if (!(config.auth_type in [ 'none', 'owe', 'psk', 'sae', 'psk-sae', 'psk-sae-compat', 'wep' ]) || !config.auth_server_addr)
		return;

	iface_authentication_server(config);
	append('macaddr_acl', '2');
}

function iface_wps(config, band) {
	push_config(config, 'config_methods', 'wps_pushbutton', 'push_button');
	push_config(config, 'config_methods', 'wps_label', 'label');

	if (wps_enabled(config, band)) {
		config.eap_server = 1;
		set_default(config, 'wps_state', 2);

		if (config.ext_registrar && config.network_bridge)
			set_default(config, 'upnp_iface', config.network_bridge);

		if (config.multi_ap && config.multi_ap_backhaul_ssid) {
			append_string_vars(config, [ 'multi_ap_backhaul_ssid' ]);
			if (key_kind(config.multi_ap_backhaul_key) == 'psk')
				append('multi_ap_backhaul_wpa_psk', config.multi_ap_backhaul_key);
			else
				append('multi_ap_backhaul_wpa_passphrase', config.multi_ap_backhaul_key);
		}

		append_vars(config, [
			'wps_state', 'device_type', 'device_name', 'config_methods', 'wps_independent', 'eap_server',
			'ap_pin', 'ap_setup_locked', 'upnp_iface', 'uuid'
		]);
	}
}

function iface_rrm(config) {
	set_default(config, 'rrm_neighbor_report', config.ieee80211k);
	set_default(config, 'rrm_beacon_report', config.ieee80211k);

	append_vars(config, [
		'rrm_neighbor_report', 'rrm_beacon_report', 'rnr',
	]);
}

function iface_ftm(config, phy_features) {
	if (!phy_features.ftm_responder || !config.ftm_responder)
		return;

	append_vars(config, [
		'ftm_responder', 'lci', 'civic'
	]);
}

const MACLIST_ADDR = /^-?[0-9a-fA-F]{2}(:[0-9a-fA-F]{2}){5}/;
const MACLIST_READ_LEN = 127;

function maclist_read_valid(text) {
	return substr(text, 0, 1) == '#' || match(text, MACLIST_ADDR);
}

/* hostapd_config_read_maclist() reads a line in parts of 127 bytes and checks
 * each part as a line */
function maclist_entry_valid(entry) {
	for (let line in split(entry, '\n'))
		for (let i = 0; i < length(line); i += MACLIST_READ_LEN)
			if (!maclist_read_valid(substr(line, i, MACLIST_READ_LEN)))
				return false;

	return true;
}

/* hostapd_config_read_maclist() refuses the whole file for one invalid line */
function maclist_filter(option, list) {
	return filter(list ?? [], (entry) => {
		if (maclist_entry_valid(entry))
			return true;

		warn(`Invalid ${option} entry '${entry}'\n`);
		return false;
	});
}

function iface_macfilter(config) {
	let path = `/var/run/hostapd-${config.ifname}.maclist`;

	switch(config.macfilter) {
	case 'allow':
		append('accept_mac_file', path);
		append('macaddr_acl', 1);
		config.vlan_possible = 1;
		break;

	case 'deny':
		append('deny_mac_file', path);
		append('macaddr_acl', 0);
		break;

	default:
		return;
	}

	let file = fs.open(path, 'w');
	if (!file) {
		warn(`Failed to open ${path}\n`);
		return;
	}

	let maclist = maclist_filter('maclist', config.maclist);
	if (length(maclist))
		file.write(join('\n', maclist) + '\n');

	let macfile = fs.readfile(config.macfile);
	if (macfile)
		file.write(macfile);
	file.close();
}

const EPCS_EDCA = /^([0-9]+) ([0-9]+) ([0-9]+) ([0-9]+)$/;

/* IEEE Std 802.11-2024 9.4.2.27: AIFSN 2 to 15, ECWmin and ECWmax 0 to 15,
 * ECWmin not above ECWmax */
function epcs_edca_parse(val) {
	let m = match(val, EPCS_EDCA);

	if (!m || +m[1] < 2 || +m[1] > 15 || +m[2] > 15 || +m[3] > 15 ||
	    +m[2] > +m[3] || +m[4] > 65535)
		return null;

	return m;
}

const EPCS_STA_ADDR = /^[0-9a-fA-F]{2}(:[0-9a-fA-F]{2}){5}$/;
const EPCS_STA_SEP = /[ \t\r\n]+/;
const EPCS_ACS = [ 'be', 'bk', 'vi', 'vo' ];

/* '<MLD address> [<ac> <AIFSN> <ECWmin> <ECWmax> <TXOP limit>]...' as one line
 * of epcs_sta_file, or null: hostapd refuses the whole file for one invalid
 * line */
function epcs_sta_line(entry) {
	let words = split(trim(entry), EPCS_STA_SEP);
	let acs = {};

	if (!match(words[0], EPCS_STA_ADDR))
		return null;

	for (let i = 1; i < length(words); i += 5) {
		let ac = words[i];

		if (index(EPCS_ACS, ac) < 0 || acs[ac] ||
		    !epcs_edca_parse(join(' ', slice(words, i + 1, i + 5))))
			return null;
		acs[ac] = true;
	}

	return join(' ', words);
}

function iface_epcs(config) {
	if (!config.mlo || !config.epcs)
		return;

	let path = `/var/run/hostapd-${config.ifname}.epcs`;
	let file = fs.open(path, 'w');
	if (!file) {
		warn(`Failed to open ${path}\n`);
		return;
	}

	let lines = [];
	for (let entry in config.epcs_sta ?? []) {
		let line = epcs_sta_line(entry);

		if (line)
			push(lines, line);
		else
			warn(`Invalid epcs_sta entry '${entry}'\n`);
	}

	file.write(join('\n', lines) + '\n');
	file.close();

	append('epcs', 1);
	append('epcs_sta_file', path);

	for (let ac in [ 'be', 'bk', 'vi', 'vo' ]) {
		let val = config[`epcs_edca_${ac}`];
		if (val == null)
			continue;

		let m = epcs_edca_parse(val);
		if (!m) {
			warn(`Invalid epcs_edca_${ac} '${val}'\n`);
			continue;
		}

		append(`epcs_ac_${ac}_aifs`, m[1]);
		append(`epcs_ac_${ac}_cwmin`, m[2]);
		append(`epcs_ac_${ac}_cwmax`, m[3]);
		append(`epcs_ac_${ac}_txop_limit`, m[4]);
	}
}

function iface_vlan(interface, config, vlans) {
	let path = `/var/run/hostapd-${config.ifname}.vlan`;

	let file = fs.open(path, 'w');
	for (let k, vlan in vlans)
		if (vlan.config.name && vlan.config.vid) {
			let ifname = `${config.ifname}-${vlan.config.name}`;
			file.write(`${vlan.config.vid} ${ifname}\n`);
			netifd.set_vlan(interface, ifname, k);
		}
	file.close();

	set_default(config, 'vlan_file', path);
	append_vars(config, [ 'vlan_file' ]);

	if (!config.vlan_possible || !config.dynamic_vlan)
		return;

	set_default(config, 'vlan_no_bridge', !config.vlan_bridge);

	append_vars(config, [
		'dynamic_vlan', 'vlan_naming', 'vlan_bridge', 'vlan_no_bridge',
		'vlan_tagged_interface'
	]);
}

/* hostapd uses only the last wpa_psk_file line, and the hostapd service
 * hashes one file per option, so the user's file is copied */
function station_file_write(config, option, path, lines) {
	const user_entries = config[option] ? fs.readfile(config[option]) : null;

	if (config[option] && user_entries == null)
		return;

	let file = fs.open(path, 'w');
	if (length(user_entries))
		file.write(rtrim(user_entries, '\n') + '\n');
	for (let line in lines)
		file.write(line + '\n');
	file.close();

	config[option] = path;
}

function iface_wpa_stations(config, stas) {
	let lines = [];

	for (let k, sta in stas) {
		if (!sta.config.mac || !sta.config.key)
			continue;

		for (let mac in sta.config.mac)
			push(lines, (sta.config.vid ? `vlanid=${sta.config.vid} ` : '') + `${mac} ${sta.config.key}`);
	}

	station_file_write(config, 'wpa_psk_file', `/var/run/hostapd-${config.ifname}.psk`, lines);
}

function iface_sae_stations(config, stas) {
	let lines = [];

	for (let k, sta in stas) {
		if (!sta.config.mac || !sta.config.key)
			continue;

		for (let mac in sta.config.mac) {
			if (mac == '00:00:00:00:00:00')
				mac = 'ff:ff:ff:ff:ff:ff';

			push(lines, `${sta.config.key}|mac=${mac}` + (sta.config.vid ? `|vlanid=${sta.config.vid}` : ''));
		}
	}

	station_file_write(config, 'sae_password_file', `/var/run/hostapd-${config.ifname}.sae`, lines);
}

function iface_eap_server(config) {
	if (!config.eap_server)
		return;

	set_default(config, 'eap_server', true);
	set_default(config, 'eap_server_erp', true);

	append_vars(config, [
		'eap_server', 'eap_server_erp', 'eap_user_file', 'ca_cert', 'server_cert',
		'private_key', 'private_key_passwd', 'server_id',
	]);
}

function iface_roaming(config) {
	if (!config.ieee80211r || config.wpa < 2)
		return;

	set_default(config, 'mobility_domain', substr(md5(config.ssid + '\n'), 0, 4));
	set_default(config, 'ft_psk_generate_local', ft_psk_local_default(config));
	set_default(config, 'ft_iface', config.network_ifname);

	if (!config.ft_psk_generate_local) {
		if (!config.r0kh || !config.r1kh) {
			let ft_key = md5(`${config.mobility_domain}/${config.auth_server_shared_secret ?? config.key}`);

			set_default(config, 'r0kh', [ 'ff:ff:ff:ff:ff:ff,*,' + ft_key ]);
			set_default(config, 'r1kh', [ '00:00:00:00:00:00,00:00:00:00:00:00,' + ft_key ]);
		}

		for (let name in [ 'r0kh', 'r1kh' ])
			for (let val in config[name])
				append(name, join(' ', split(val, ',', 3)));

		append_vars(config, [
			'r1_key_holder', 'r0_key_lifetime', 'pmk_r1_push'
		]);
	}

	append_vars(config, [
		'mobility_domain', 'ft_psk_generate_local', 'ft_over_ds', 'reassociation_deadline',
		'ft_iface'
	]);
}

function default_group_mgmt_cipher(config) {
	let p = ' ' + (config.wpa_pairwise ?? '') + ' ';

	if (wildcard(p, '* CCMP *') || wildcard(p, '* TKIP *'))
		return 'AES-128-CMAC';
	if (wildcard(p, '* CCMP-256 *'))
		return 'BIP-CMAC-256';
	if (wildcard(p, '* GCMP *'))
		return 'BIP-GMAC-128';
	if (wildcard(p, '* GCMP-256 *'))
		return 'BIP-GMAC-256';
	return 'AES-128-CMAC';
}

function iface_mfp(config) {
	let override_mfp = config.rsn_override_mfp || config.rsn_override_mfp_2;

	if ((!config.ieee80211w && !override_mfp) || config.wpa < 2) {
		append('ieee80211w', 0);
		return;
	}

	config.group_mgmt_cipher = config.ieee80211w_mgmt_cipher ?? default_group_mgmt_cipher(config);

	set_default(config, 'beacon_prot', 1);

	append_vars(config, [
		'ieee80211w', 'group_mgmt_cipher', 'beacon_prot', 'ocv',
		'assoc_sa_query_max_timeout', 'assoc_sa_query_retry_timeout'
	]);
}

function iface_transition_disable(config) {
	if (config.wpa < 2)
		return;

	let list = config.transition_disable;
	if (!list || !length(list))
		return;

	for (let s in list)
		if (s == 'off' || s == '0')
			return;

	let bits = 0;
	for (let s in list) {
		if (s == 'on' || s == '1') {
			bits = 0;
			switch (config.auth_type) {
			case 'sae':    bits = 0x01; break;
			case 'eap2':
			case 'eap192': bits = 0x04; break;
			case 'owe':    if (!config.owe_transition) bits = 0x08; break;
			}
			break;
		}
		switch (s) {
		case 'sae':    bits |= 0x01; break;
		case 'sae-pk': bits |= 0x02; break;
		case 'wpa3':   bits |= 0x04; break;
		case 'owe':    bits |= 0x08; break;
		}
	}

	if (bits)
		append('transition_disable', sprintf('0x%02x', bits));
}

function iface_key_caching(config) {
	if (config.wpa < 2)
		return;

	if (config.network_bridge && config.rsn_preauth) {
		set_default(config, 'okc', true);
		config.rsn_preauth_interfaces = config.network_bridge;

		append_vars(config, [
			'rsn_preauth', 'rsn_preauth_interfaces'
		]);
	} else {
		set_default(config, 'okc', (config.auth_type in  [ 'sae', 'psk-sae', 'psk-sae-compat', 'owe' ]) ||
			!!config.rsno2_sae);
	}

	if (!config.okc && !config.fils)
		config.disable_pmksa_caching = 1;

	append_vars(config, [
		'okc', 'disable_pmksa_caching'
	]);
}

function iface_hs20(config) {
	if (!config.hs20)
		return;

	append_vars(config, [
		'hs20', 'disable_dgaf', 'anqp_domain_id', 'hs20_deauth_req_timeout',
		'hs20_wan_metrics', 'hs20_operating_class', 'hs20_t_c_filename', 'hs20_t_c_timestamp',
		'hs20_t_c_server_url'
	]);
	append_list(config, [ 'hs20_conn_capab' ]);
}

function iface_interworking(config) {
	if (!config.iw_enabled)
		return;

	config.interworking = true;

	if (config.domain_name)
		config.domain_name = join(',', config.domain_name);

	if (config.anqp_3gpp_cell_net)
		config.anqp_3gpp_cell_net = join(';', config.anqp_3gpp_cell_net);

	append_vars(config, [
		'interworking', 'internet', 'asra', 'uesa', 'access_network_type', 'hessid', 'venue_group',
		'venue_type', 'network_auth_type', 'gas_address3', 'roaming_consortium',
		'domain_name', 'anqp_3gpp_cell_net',
	]);
	append_list(config, [ 'anqp_elem', 'nai_realm', 'venue_name', 'venue_url' ]);
}

function iface_rates(config) {
	for (let key in [ 'supported_rates', 'basic_rates' ])
		append(key, map(config[key], x => x / 100))
}

export function owe_transition(config, band) {
	return config.encryption == 'owe' && !!config.owe_transition && band != '6g';
};

const BTWT_SCHED = /^[0-9]+ [0-9]+ [0-9]+ [0-9]+( (trigger|flow_type|recommendation|dl_tid|ul_tid)=[0-9]+)*$/;
const BTWT_OPT_MAX = { trigger: 1, flow_type: 1, recommendation: 4, dl_tid: 255, ul_tid: 255 };
const BTWT_RECOMMENDATION_RTWT = 4;

/* A restricted TWT schedule takes the IDs 1 to 30 and TID bitmaps of at least
 * one TID; no other schedule takes TID bitmaps */
function btwt_tids_valid(id, opts) {
	if (opts.recommendation != BTWT_RECOMMENDATION_RTWT)
		return opts.dl_tid == null && opts.ul_tid == null;

	return id >= 1 && id <= 30 && opts.dl_tid !== 0 && opts.ul_tid !== 0;
}

/* hostapd adds a schedule within these limits alone, and a btwt line that it
 * cannot parse fails the whole configuration */
function btwt_sched_valid(sched) {
	if (!match(sched, BTWT_SCHED))
		return false;

	let f = split(sched, ' ');
	let id = +f[0], duration = +f[1], mantissa = +f[2], exponent = +f[3];
	if (id > 31 || duration < 1 || duration > 255 || mantissa < 1 ||
	    mantissa > 65535 || exponent > 31)
		return false;

	/* hostapd reads the first occurrence of an option */
	let opts = {};
	for (let opt in slice(f, 4)) {
		let kv = split(opt, '=');
		if (+kv[1] > BTWT_OPT_MAX[kv[0]])
			return false;
		opts[kv[0]] ??= +kv[1];
	}

	if (!btwt_tids_valid(id, opts))
		return false;

	/* the service periods are whole TUs apart */
	return !((mantissa << exponent) % 1024);
}

/* hostapd knows the broadcast TWT keys with HE alone; one wifi-iface serves
 * every link of an AP MLD */
function iface_btwt(config, htmode) {
	if (!wildcard(htmode ?? '', 'HE*') && !wildcard(htmode ?? '', 'EHT*'))
		return;

	if (!config.btwt) {
		append('he_btwt_disabled', 1);
		return;
	}

	for (let sched in config.btwt_sched) {
		if (!btwt_sched_valid(sched)) {
			warn(`Invalid btwt_sched '${sched}'\n`);
			continue;
		}

		append('btwt', sched);
	}

	if (config.btwt_demand)
		append('btwt_demand', 1);
	if (config.rtwt_demand)
		append('rtwt_demand', 1);
}

export function generate(interface, data, config, vlans, stas, phy_features) {
	const unsupported = feature_refusal(config);
	if (unsupported)
		return unsupported;

	config.ctrl_interface = '/var/run/hostapd';

	config.start_disabled = data.ap_start_disabled;
	iface_setup(config);

	config.sae_station_passwords = station_password_count(stas);
	const link_config = { ...config };

	const mld = config.mlo && length(config.mlo_bands);
	const rsno2 = mld ? mld_rsno2(link_config, data.config, phy_features) : null;

	config.encryption = iface.encryption_band(config.encryption, data.config.band,
		config.mlo ? (config.mlo_bands ?? []) : null);
	iface.parse_encryption(config, data.config, phy_features, rsno2);

	const refusal = mld ?
		mld_refusal(link_config, data.config, phy_features, rsno2) : bss_refusal(config, data.config.band);
	if (refusal)
		return refusal;

	if (config.auth_type in [ 'psk', 'psk-sae', 'psk-sae-compat' ] && data.config.band != '6g')
		iface_wpa_stations(config, stas);
	if (config.auth_type in [ 'sae', 'psk-sae', 'psk-sae-compat' ] || config.rsno2_sae)
		iface_sae_stations(config, stas);

	iface_rates(data.config);

	iface_auth_type(config, data.config.band, wildcard(data.config.htmode ?? '', 'EHT*'));

	iface_accounting_server(config);

	iface_ppsk(config);

	iface_wps(config, data.config.band);

	iface_rrm(config);

	iface_ftm(config, phy_features);

	iface_macfilter(config);

	iface_btwt(config, data.config.htmode);

	iface_vlan(interface, config, vlans);

	iface_eap_server(config);

	iface_roaming(config);

	iface_mfp(config);

	iface_transition_disable(config);

	iface_key_caching(config);

	iface_hs20(config);

	iface_interworking(config);

	iface.wpa_key_mgmt(config, data.config.band);
	append_vars(config, [
		'wpa_key_mgmt',
	]);

	if (config.rsn_override_key_mgmt && config.rsn_override_pairwise && config.rsn_override_mfp) {
		append_vars(config, [
			'rsn_override_key_mgmt',
			'rsn_override_pairwise',
			'rsn_override_mfp'
		]);
	}

	if (config.rsn_override_key_mgmt_2 && config.rsn_override_pairwise_2 && config.rsn_override_mfp_2) {
		append_vars(config, [
			'rsn_override_key_mgmt_2',
			'rsn_override_pairwise_2',
			'rsn_override_mfp_2'
		]);
	}

	if (config.rsn_override_omit_rsnxe) {
		append_vars(config, ['rsn_override_omit_rsnxe']);
	}

	append_vars(config, [ 'rsn_override_mlo_compat' ]);

	iface_epcs(config);

	/* raw options */
	for (let raw in config.hostapd_bss_options)
		append_raw(raw);

	if (config.mlo) {
		append_raw('mld_ap=1');
		if (data.config.radio != null)
			append_raw('mld_link_id=' + data.config.radio);
		if (config.mlo_emlsr === false)
			append_raw('mld_emlsr=0');
		if (config.mlo_emlmr === false)
			append_raw('mld_emlmr=0');
		if (config.mlo_emlsr_one_link)
			append_raw('mld_emlsr_one_link=1');
	}

	if (config.default_macaddr)
		append_raw('#default_macaddr');
	else if (config.random_macaddr)
		append_raw('#random_macaddr');
};

export function bss_add(interface, data, config, vlans, stas, phy_features) {
	const mark = config_mark();
	const refusal = generate(interface, data, config, vlans, stas, phy_features);

	if (!refusal)
		return true;

	config_rewind(mark);
	netifd.bss_failed(interface, config.ifname, refusal);
	return false;
};
