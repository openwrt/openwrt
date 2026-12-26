let libubus = require("ubus");
import * as uloop from "uloop";
import { open, readfile } from "fs";
import { wdev_create, wdev_set_mesh_params, wdev_remove, is_equal, wdev_set_up, vlist_new, phy_open, macaddr_keep, macaddr_sync_defer, macaddr_sync_entry, mld_prev_match } from "common";

let ubus = libubus.connect();

function ex_handler(e)
{
	e = split(`${e}\n${e.stacktrace[0].context}`, '\n');
	for (let line in e)
		wpas.printf(line);
	return libubus.STATUS_UNKNOWN_ERROR;
}
libubus.guard(ex_handler);

wpas.data.mld = {};
wpas.data.config = {};
wpas.data.iface_phy = {};
wpas.data.iface_ubus = {};
wpas.data.dpp_hooks = {};
wpas.data.eapol = {};
wpas.data.wired = {};

function iface_stop(iface)
{
	let ifname = iface.config.iface;

	if (!iface.running)
		return;

	delete wpas.data.iface_phy[ifname];
	wpas.remove_iface(ifname);
	wdev_remove(ifname);
	iface.running = false;
}

function phy_macaddr_get(phydev, name, prev, data)
{
	let phy = wpas.data.config[phydev.name];
	let ret = phydev.macaddr_get(ubus, "wpa_supplicant", name, {
		num_global: phy?.num_global_macaddr,
		macaddr_base: phy?.macaddr_base,
		ifname: name,
		static: !!data.macaddr,
		...data,
	});

	if (ret.macaddr)
		return ret.macaddr;

	prev = ret.transport ? (data.macaddr ?? prev) : null;
	wpas.printf(`No MAC address from netifd for ${name}: ${ret.error}${prev ? ", using " + prev : ""}`);

	return prev;
}

function iface_start(phydev, iface)
{
	let phy = phydev.name;

	if (iface.running)
		return;

	let ifname = iface.config.iface;
	let macaddr = phy_macaddr_get(phydev, ifname, iface.macaddr, {
		group: phydev.name,
		macaddr: iface.config.macaddr,
	});
	if (!macaddr)
		return;

	iface.macaddr = macaddr;
	let wdev_config = { ...iface.config, macaddr };

	wdev_remove(ifname);
	let ret = phydev.wdev_add(ifname, wdev_config);
	if (ret) {
		wpas.printf(`Failed to create device ${ifname}: ${ret}`);
		return;
	}

	ret = wdev_set_up(ifname, true);
	if (ret) {
		wpas.printf(`Failed to bring up device ${ifname}: ${ret}`);
		wdev_remove(ifname);
		return;
	}

	wpas.data.iface_phy[ifname] = phy;
	wpas.add_iface(iface.config);
	iface.running = true;
}

// a change of these lines needs no new netdev
const network_update_keys = [
	"ssid", "psk", "sae_password", "key_mgmt", "ieee80211w", "sae_pwe",
	"proto", "pairwise", "group",
];
// the options of a station MLD that only produce those lines
const mld_network_keys = [
	"ssid", "key", "encryption", "ieee80211w", "sae_pwe", "sae_ext_key",
];
const config_line_re = /^(\t?)([a-z0-9_]+)=/;

function config_equal_except(config_a, config_b, keys)
{
	let rest_a = { ...config_a };
	let rest_b = { ...config_b };

	for (let key in keys) {
		delete rest_a[key];
		delete rest_b[key];
	}

	return is_equal(rest_a, rest_b);
}

// every radio of a station MLD writes its own freq_list into the shared file
function config_line_keep(line)
{
	let m = match(line, config_line_re);
	if (!m)
		return true;
	if (!m[1])
		return m[2] != "freq_list";

	return index(network_update_keys, m[2]) < 0;
}

function config_data_strip(config_data)
{
	return filter(split(config_data ?? "", "\n"), config_line_keep);
}

function iface_network_apply(ifname, old_data, new_data, freq_list)
{
	let iface = wpas.interfaces[ifname];
	if (!iface ||
	    !is_equal(config_data_strip(old_data), config_data_strip(new_data)) ||
	    !iface.network_update())
		return false;

	wpas.printf(`Update network of interface ${ifname} in place`);
	if (length(freq_list) > 0)
		iface.config('freq_list', freq_list);

	return true;
}

function iface_cb(new_if, old_if)
{
	if (old_if && new_if)
		new_if.macaddr = old_if.macaddr;

	if (old_if && new_if && is_equal(old_if.config, new_if.config)) {
		new_if.running = old_if.running;
		return;
	}

	if (old_if?.running && new_if && new_if.config.mode == "sta" &&
	    config_equal_except(old_if.config, new_if.config, [ "config_data" ]) &&
	    iface_network_apply(old_if.config.iface, old_if.config.config_data,
				new_if.config.config_data)) {
		new_if.running = true;
		return;
	}

	if (new_if && old_if)
		wpas.printf(`Update configuration for interface ${old_if.config.iface}`);
	else if (old_if)
		wpas.printf(`Remove interface ${old_if.config.iface}`);

	if (old_if)
		iface_stop(old_if);
}

function prepare_config(config, radio)
{
	config.config_data = readfile(config.config);

	return { config };
}

function phy_dev_open(phy_name)
{
	let phy = wpas.data.config[phy_name];
	if (!phy) {
		warn(`Missing phy config for ${phy_name}\n`);
		return;
	}

	return phy_open(phy.name, phy.radio);
}

function start_pending(phy_name)
{
	let phy = wpas.data.config[phy_name];
	if (!phy || !phy.data)
		return;

	let phydev = phy_dev_open(phy_name);
	if (!phydev) {
		wpas.printf(`Could not open phy ${phy_name}`);
		return;
	}

	for (let ifname in phy.data)
		iface_start(phydev, phy.data[ifname]);
}

function phy_name(phy, radio)
{
	if (!phy)
		return null;

	if (radio != null && radio >= 0)
		phy += "." + radio;

	return phy;
}

function mld_freq_list(data, radio_mask)
{
	let freq_list;

	for (let radio = 0; radio < length(data.phy_config); radio++) {
		let config = data.phy_config[radio];
		if (!config?.freq_list || !(radio_mask & (1 << radio)))
			continue;
		if (!freq_list)
			freq_list = [ ...config.freq_list ];
		else
			push(freq_list, ...config.freq_list);
	}

	return freq_list;
}

// a radio that hostapd holds gives no BSS to the scan and the link selection
function mld_freq_list_update(data)
{
	data.freq_list = mld_freq_list(data, data.radio_mask_present);
}

function mld_remove(data)
{
	if (!data.radio_mask_up)
		return;

	let name = data.name;
	wpas.printf(`Remove MLD interface ${name}`);
	wpas.remove_iface(name);
	wdev_remove(name);
	data.radio_mask_up = 0;
	data.radio_mask_kept = 0;
}

function mld_freq_list_apply(data)
{
	let iface = wpas.interfaces[data.name];

	if (iface && length(data.freq_list) > 0)
		iface.config('freq_list', data.freq_list);
}

function mld_kept_release(data, radio_mask)
{
	if (!(data.radio_mask_kept & radio_mask))
		return;

	data.radio_mask_kept &= ~radio_mask;
	mld_freq_list_apply(data);
}

// a station without a link holds no channel on the radio
const mld_keep_states = [ "DISCONNECTED", "INACTIVE", "SCANNING" ];

function mld_hold_keep(data)
{
	if (!(data.radio_mask_up & data.radio_mask_present) || !length(data.freq_list))
		return false;

	let status = wpas.interfaces[data.name]?.status();

	return index(mld_keep_states, status?.state) >= 0;
}

function mld_first_phy(data)
{
	let mask = data.radio_mask_present;

	for (let i = 0; mask; i++, mask >>= 1)
		if (mask & 1)
			return i;
}

// the first configured radio stays the same when a radio goes down
function mld_macaddr_radio(data)
{
	let mask = data.radio_mask;

	for (let i = 0; mask; i++, mask >>= 1)
		if ((mask & 1) && wpas.data.config[data.phy + '.' + i])
			return i;
}

function mld_radio_index(data, freq)
{
	let phys = data.phy_config;
	for (let i = 0; i < length(phys); i++)
		if (phys[i] && index(phys[i].freq_list, freq) >= 0)
			return i;
}

function mld_add(data, phy_list)
{
	let name = data.name;
	phy_list ??= {};

	wpas.printf(`Add MLD interface ${name}`);

	let radio = mld_first_phy(data);
	if (radio == null)
		return;

	let phy_name = data.phy + '.' + (mld_macaddr_radio(data) ?? radio);
	let phydev = phy_list[phy_name];
	if (!phydev) {
		phydev = phy_dev_open(phy_name);
		if (!phydev)
			return;

		phy_list[phy_name] = phydev;
	}

	let macaddr = phy_macaddr_get(phydev, name, data.macaddr, {
		group: "mld",
		macaddr: data.config.macaddr,
		any_radio: true,
	});
	if (!macaddr)
		return;

	data.macaddr = macaddr;
	let wdev_config = { ...data.config, radio_mask: data.radio_mask, macaddr };
	let ret = phydev.wdev_add(name, wdev_config);
	if (ret) {
		wpas.printf(`Failed to create device ${name}: ${ret}`);
		return;
	}

	let first_config = data.phy_config[radio];

	ret = wdev_set_up(name, true);
	if (ret) {
		wpas.printf(`Failed to bring up device ${name}: ${ret}`);
		wdev_remove(name);
		return;
	}

	data.config_data = readfile(first_config?.config);
	wpas.add_iface(first_config);

	let iface = wpas.interfaces[name];
	if (!iface) {
		wpas.printf(`Interface ${name} not found after adding\n`);
		wpas.remove_iface(name);
		wdev_remove(name);
		return;
	}

	if (length(data.freq_list) > 0)
		iface.config('freq_list', data.freq_list);

	data.radio_mask_up = data.radio_mask_present;
}

function mld_remove_links(data)
{
	// TODO
	mld_remove(data);
}

function mld_add_links(data)
{
	// TODO: incremental update
	mld_remove(data);
	mld_add(data);
}

function mld_reload(data, phy_list)
{
	let first_config = data.phy_config[mld_first_phy(data)];
	let config_data = readfile(first_config?.config);

	if (iface_network_apply(data.name, data.config_data, config_data,
				data.freq_list)) {
		data.config_data = config_data;
		return;
	}

	mld_remove(data);
	mld_add(data, phy_list);
}

function mld_macaddr_list(new_mld, added, prev_mld)
{
	let list = macaddr_keep(keys(new_mld));
	let news = {};
	let prevs = {};

	for (let name, config in added)
		if (!config.macaddr)
			news[name] = config;
	for (let name, data in prev_mld)
		if (data.macaddr && !data.config.macaddr)
			prevs[name] = data.config;

	for (let name, from in mld_prev_match(news, prevs)) {
		new_mld[name].macaddr = prev_mld[from].macaddr;
		if (from != name)
			list[name] = macaddr_sync_entry(new_mld[name].phy, -1, prev_mld[from].macaddr, {
				any_radio: true,
			});
	}

	return list;
}

function mld_set_iface_config(name, data, phy, config)
{
	let radio = phy.radio;

	wpas.printf(`Set MLD interface ${name} radio ${radio} config: ${keys(config)}`);

	data.phy_config[radio] = config;
	if (config && !phy.stopped && (data.radio_mask & (1 << radio)))
		data.radio_mask_present |= 1 << radio;
	else
		data.radio_mask_present &= ~(1 << radio);

	mld_freq_list_update(data);
	mld_kept_release(data, 1 << radio);
}

// a config_set can reach a new process before the mld_set that creates the entry
function mld_phy_config_fill(data)
{
	for (let config_name, phy in wpas.data.config) {
		let config = phy.mld_config?.[data.name];
		if (phy.name != data.phy || phy.radio == null || !config)
			continue;

		mld_set_iface_config(data.name, data, phy, config);
	}
}

function mld_set_config(config)
{
	let prev_mld = { ...wpas.data.mld };
	let new_mld = {};
	let added = {};

	wpas.printf(`Set MLD config: ${keys(config)}`);

	for (let name, data in config) {
		let prev = prev_mld[name];
		if (prev && is_equal(prev.config, data)) {
			new_mld[name] = prev;
			delete prev_mld[name];
			continue;
		}

		if (prev && config_equal_except(prev.config, data, mld_network_keys)) {
			wpas.printf(`Update network of MLD interface ${name}`);
			prev.config = data;
			prev.reload = true;
			new_mld[name] = prev;
			delete prev_mld[name];
			continue;
		}

		let radio_mask = 0;
		for (let r in data.radios)
			if (r != null)
				radio_mask |= 1 << r;

		new_mld[name] = {
			name,
			config: data,
			phy: data.phy,
			phy_config: [],
			macaddr: prev?.macaddr,
			radio_mask,
			radio_mask_up: 0,
			radio_mask_present: 0,
			radio_mask_kept: 0,
		};
		added[name] = data;
	}

	for (let name, data in prev_mld)
		mld_remove(data);

	wpas.data.mld = new_mld;
	for (let name in added)
		mld_phy_config_fill(new_mld[name]);
	macaddr_sync_defer(ubus, "wpa_supplicant", "mld", mld_macaddr_list(new_mld, added, prev_mld));
}

function mld_update_iface(name, data) {
	if (!data.radio_mask_up)
		return;

	if (!data.radio_mask_present) {
		mld_remove(data);
		return;
	}

	let mask = data.radio_mask_up & ~data.radio_mask_present & ~data.radio_mask_kept;
	if (!mask)
		return;

	mld_remove_links(data);
}

function mld_update_phy(phy, ifaces) {
	for (let name, data in wpas.data.mld) {
		if (data.phy != phy.name)
			continue;

		mld_set_iface_config(name, data, phy, ifaces[name]);
		mld_update_iface(name, data);
	}
}

// configured radios of the MLD that a phy_set_state stop took and no start
// gave back
function mld_radios_held(data)
{
	let held = 0;

	for (let radio = 0; radio < length(data.phy_config); radio++)
		if (data.phy_config[radio] && !(data.radio_mask_present & (1 << radio)))
			held |= 1 << radio;

	return held & data.radio_mask;
}

function mld_start() {
	if (wpas.data.mld_pending)
		return;

	wpas.printf(`Start pending MLD interfaces\n`);

	let phy_list = {};
	for (let name, data in wpas.data.mld) {
		wpas.printf(`MLD interface ${name} present=${data.radio_mask_present} up=${data.radio_mask_up}`);
		let reload = data.reload;
		delete data.reload;

		let add_mask = data.radio_mask_present & ~data.radio_mask_up;
		if (!add_mask && reload && data.radio_mask_up)
			mld_reload(data, phy_list);
		if (!add_mask)
			continue;

		let held = mld_radios_held(data);
		if (held) {
			wpas.printf(`MLD interface ${name} waits for radios held=${held}`);
			continue;
		}

		if (!data.radio_mask_up)
			mld_add(data, phy_list);
		else
			mld_add_links(data);
	}
}

function mld_bss_allowed(data, bss) {
	if (!data.freq_list)
		return true;

	return index(data.freq_list, bss.freq) >= 0;
}

function set_config(config_name, phy_name, radio, num_global_macaddr, macaddr_base, config_list)
{
	let phy = wpas.data.config[config_name];

	if (radio < 0)
		radio = null;

	if (!phy) {
		phy = vlist_new(iface_cb, false);
		phy.name = phy_name;
		wpas.data.config[config_name] = phy;
	}

	phy.radio = radio;
	phy.num_global_macaddr = num_global_macaddr;
	phy.macaddr_base = macaddr_base;
	phy.stopped = false;

	let values = [];
	let mlo_ifaces = {};
	for (let config in config_list)
		if (config.mlo)
			mlo_ifaces[config.iface] = config;
		else
			push(values, [ config.iface, prepare_config(config) ]);

	phy.mld_config = mlo_ifaces;
	mld_update_phy(phy, mlo_ifaces);
	phy.update(values);

	macaddr_sync_defer(ubus, "wpa_supplicant", config_name, macaddr_keep(keys(phy.data)));
}

function config_clear()
{
	for (let name, phy in wpas.data.config)
		set_config(name, phy.name, phy.radio, phy.num_global_macaddr, phy.macaddr_base, []);
}

function iface_status_fill_radio_link(mld, radio, msg, link)
{
	let config = mld.phy_config[radio];
	if (!config)
		return;

	let freq_list = config.freq_list;
	if (!freq_list)
		return;

	if (!link || index(freq_list, link.frequency) < 0)
		return;

	msg.frequency = link.frequency;
	msg.sec_chan_offset = link.sec_chan_offset;
	if (link.ch_width != null)
		msg.ch_width = link.ch_width;
}

function iface_status_fill_radio(mld, radio, msg, status)
{
	if (status.links)
		for (let link in status.links)
			iface_status_fill_radio_link(mld, radio, msg, link);
	else
		iface_status_fill_radio_link(mld, radio, msg, status);
}

function dpp_find_iface(ifname)
{
	return wpas.interfaces[ifname];
}

function dpp_channel_handle_request(channel, req)
{
	let data = req.args ?? {};
	let iface;

	switch (req.type) {
	case "start":
		if (!data.ifname)
			return libubus.STATUS_INVALID_ARGUMENT;
		if (!wpas.interfaces[data.ifname])
			return libubus.STATUS_NOT_FOUND;
		let old_hook = wpas.data.dpp_hooks[data.ifname];
		if (old_hook && old_hook.channel != channel)
			old_hook.channel.disconnect();
		wpas.data.dpp_hooks[data.ifname] = {
			channel: channel,
			timeout_count: 0,
		};
		return 0;

	case "stop":
		if (!data.ifname)
			return libubus.STATUS_INVALID_ARGUMENT;
		let hook = wpas.data.dpp_hooks[data.ifname];
		if (hook && hook.channel == channel)
			delete wpas.data.dpp_hooks[data.ifname];
		return 0;

	case "tx_action":
		iface = dpp_find_iface(data.ifname);
		if (!iface)
			return libubus.STATUS_NOT_FOUND;
		if (!iface.dpp_send_action(data.dst, data.freq ?? 0, data.frame))
			return libubus.STATUS_UNKNOWN_ERROR;
		return 0;

	case "tx_gas_req":
		iface = dpp_find_iface(data.ifname);
		if (!iface)
			return libubus.STATUS_NOT_FOUND;
		if (!iface.dpp_send_gas_req(data.dst, data.freq ?? 0, data.data, data.dialog_token ?? 0))
			return libubus.STATUS_UNKNOWN_ERROR;
		return 0;

	case "tx_gas_comeback_req":
		iface = dpp_find_iface(data.ifname);
		if (!iface)
			return libubus.STATUS_NOT_FOUND;
		if (!iface.dpp_send_gas_comeback_req(data.dst, data.freq ?? 0, data.dialog_token ?? 0))
			return libubus.STATUS_UNKNOWN_ERROR;
		return 0;

	case "dpp_bootstrap_gen":
		iface = dpp_find_iface(data.ifname);
		if (!iface)
			return libubus.STATUS_NOT_FOUND;
		let gen_cmd = "DPP_BOOTSTRAP_GEN type=qrcode";
		if (data.key)
			gen_cmd += " key=" + data.key;
		if (data.curve)
			gen_cmd += " curve=" + data.curve;
		let gen_result = iface.ctrl(gen_cmd);
		if (!gen_result || gen_result == "FAIL")
			return libubus.STATUS_UNKNOWN_ERROR;
		return { id: +gen_result };

	case "dpp_bootstrap_remove":
		iface = dpp_find_iface(data.ifname);
		if (!iface)
			return libubus.STATUS_NOT_FOUND;
		let remove_result = iface.ctrl("DPP_BOOTSTRAP_REMOVE " + (data.id ?? "*"));
		return (remove_result == "OK") ? 0 : libubus.STATUS_UNKNOWN_ERROR;

	case "dpp_chirp":
		iface = dpp_find_iface(data.ifname);
		if (!iface)
			return libubus.STATUS_NOT_FOUND;
		let chirp_cmd = "DPP_CHIRP own=" + data.id;
		if (data.iter)
			chirp_cmd += " iter=" + data.iter;
		if (data.listen_freq)
			chirp_cmd += " listen=" + data.listen_freq;
		let chirp_result = iface.ctrl(chirp_cmd);
		return (chirp_result == "OK") ? 0 : libubus.STATUS_UNKNOWN_ERROR;

	case "dpp_stop_chirp":
		iface = dpp_find_iface(data.ifname);
		if (!iface)
			return libubus.STATUS_NOT_FOUND;
		iface.ctrl("DPP_STOP_CHIRP");
		return 0;

	case "wps_set_m7":
		iface = dpp_find_iface(data.ifname);
		if (!iface)
			return libubus.STATUS_NOT_FOUND;
		if (!iface.wps_set_m7(data.data))
			return libubus.STATUS_UNKNOWN_ERROR;
		return 0;

	default:
		return libubus.STATUS_METHOD_NOT_FOUND;
	}
}

function dpp_channel_handle_disconnect(channel)
{
	for (let ifname, hook in wpas.data.dpp_hooks) {
		if (hook.channel == channel)
			delete wpas.data.dpp_hooks[ifname];
	}
}

function dpp_rx_via_channel(ifname, method, data, no_reply)
{
	let hook = wpas.data.dpp_hooks[ifname];
	if (!hook)
		return null;

	let req = {
		method: method,
		data: data,
	};

	if (no_reply) {
		req.return = "ignore";
		hook.channel.request(req);
		return null;
	}

	let response = hook.channel.request(req);
	if (hook.channel.error(true) == libubus.STATUS_TIMEOUT) {
		hook.timeout_count++;
		if (hook.timeout_count >= 3) {
			wpas.printf(`DPP channel timeout for ${ifname}, disconnecting`);
			hook.channel.disconnect();
			delete wpas.data.dpp_hooks[ifname];
		}
		return null;
	}

	hook.timeout_count = 0;
	return response;
}

let main_obj = {
	phy_set_state: {
		args: {
			phy: "",
			radio: 0,
			stop: true,
		},
		call: function(req) {
			let name = phy_name(req.args.phy, req.args.radio);
			if (!name || req.args.stop == null)
				return libubus.STATUS_INVALID_ARGUMENT;

			let phy = wpas.data.config[name];
			if (!phy)
				return libubus.STATUS_NOT_FOUND;

			let radio_mask = phy.radio != null ? (1 << phy.radio) : 0;
			phy.stopped = req.args.stop;
			if (req.args.stop) {
				for (let ifname in phy.data)
					iface_stop(phy.data[ifname]);
				for (let name, data in wpas.data.mld) {
					if (data.phy != phy.name)
						continue;
					data.radio_mask_present &= ~radio_mask;
					mld_freq_list_update(data);
					let link = data.radio_mask_up & radio_mask;
					if (link && !mld_hold_keep(data)) {
						mld_update_iface(name, data);
						continue;
					}

					if (link) {
						wpas.printf(`Keep MLD interface ${name} without radio ${phy.radio}`);
						data.radio_mask_kept |= radio_mask;
					}
					if (data.radio_mask_kept)
						mld_freq_list_apply(data);
				}
			} else {
				start_pending(name);

				let found;
				for (let name, data in wpas.data.mld) {
					if (data.phy != phy.name)
						continue;
					if (!(data.radio_mask & radio_mask))
						continue;
					if (!data.phy_config[phy.radio])
						continue;
					data.radio_mask_present |= radio_mask;
					mld_freq_list_update(data);
					mld_kept_release(data, radio_mask);
					found = true;
				}
				if (found)
					mld_start();
			}

			return 0;
		}
	},
	phy_status: {
		args: {
			phy: "",
			radio: 0,
		},
		call: function(req) {
			let phy = phy_name(req.args.phy, req.args.radio);
			if (!phy)
				return libubus.STATUS_INVALID_ARGUMENT;

			phy = wpas.data.config[phy];
			if (!phy)
				return libubus.STATUS_NOT_FOUND;

			let ifnames = keys(phy.data);
			let radio_mask = phy.radio != null ? (1 << phy.radio) : 0;
			for (let name, data in wpas.data.mld) {
				if (data.phy != phy.name)
					continue;
				if (data.radio_mask_up & ~data.radio_mask_kept & radio_mask)
					push(ifnames, name);
			}

			for (let ifname in ifnames) {
				try {
					let iface = wpas.interfaces[ifname];
					if (!iface)
						continue;

					let status = iface.status(true);
					if (!status)
						continue;

					if (status.state == "INTERFACE_DISABLED")
						continue;

					if (phy.data[ifname]) {
						status.ifname = ifname;
						return status;
					}

					let ret = {
						ifname,
						state: status.state,
					};

					let mld = wpas.data.mld[ifname];
					iface_status_fill_radio(mld, phy.radio, ret, status);
					return ret;
				} catch (e) {
					ex_handler(e);
					continue;
				}
			}

			return libubus.STATUS_NOT_FOUND;
		}
	},
	iface_status: {
		args: {
			name: ""
		},
		call: function(req) {
			let iface = wpas.interfaces[req.args.name];
			if (!iface)
				return libubus.STATUS_NOT_FOUND;

			return iface.status();
		},
	},
	mld_set: {
		args: {
			config: {}
		},
		call: function(req) {
			if (!req.args.config)
				return libubus.STATUS_INVALID_ARGUMENT;

			wpas.data.mld_pending = true;
			mld_set_config(req.args.config);
			return 0;
		}
	},
	mld_start: {
		args: {},
		call: function(req) {
			wpas.data.mld_pending = false;
			mld_start();
			return 0;
		}
	},
	config_reset: {
		args: {},
		call: function(req) {
			config_clear();
			mld_set_config({});
			return 0;
		}
	},
	config_set: {
		args: {
			phy: "",
			radio: 0,
			num_global_macaddr: 0,
			macaddr_base: "",
			config: [],
			defer: true,
		},
		call: function(req) {
			let phy = phy_name(req.args.phy, req.args.radio);
			if (!phy)
				return libubus.STATUS_INVALID_ARGUMENT;

			wpas.printf(`Set new config for phy ${phy}`);
			if (req.args.config)
				set_config(phy, req.args.phy, req.args.radio, req.args.num_global_macaddr, req.args.macaddr_base, req.args.config);

			if (!req.args.defer)
				uloop.timer(100, () => start_pending(phy));

			return {
				pid: wpas.getpid()
			};
		}
	},
	config_add: {
		args: {
			driver: "",
			iface: "",
			bridge: "",
			hostapd_ctrl: "",
			ctrl: "",
			config: "",
		},
		call: function(req) {
			if (!req.args.iface || !req.args.config)
				return libubus.STATUS_INVALID_ARGUMENT;

			if (wpas.add_iface(req.args) < 0)
				return libubus.STATUS_INVALID_ARGUMENT;

			if (req.args.driver == "wired")
				wpas.data.wired[req.args.iface] = true;

			return {
				pid: wpas.getpid()
			};
		}
	},
	config_remove: {
		args: {
			iface: ""
		},
		call: function(req) {
			if (!req.args.iface)
				return libubus.STATUS_INVALID_ARGUMENT;

			wpas.remove_iface(req.args.iface);
			return 0;
		}
	},
	bss_info: {
		args: {
			iface: "",
		},
		call: function(req) {
			let ifname = req.args.iface;
			if (!ifname)
				return libubus.STATUS_INVALID_ARGUMENT;

			let iface = wpas.interfaces[ifname];
			if (!iface)
				return libubus.STATUS_NOT_FOUND;

			let status = iface.ctrl("STATUS");
			if (!status)
				return libubus.STATUS_NOT_FOUND;

			let ret = {};
			status = split(status, "\n");
			for (let line in status) {
				line = split(line, "=", 2);
				ret[line[0]] = line[1];
			}

			return ret;
		}
	},
	status: {
		args: {},
		call: function(req) {
			let interfaces = {};

			for (let phy_name, phy in wpas.data.config) {
				if (!phy || !phy.data)
					continue;

				for (let ifname, iface_data in phy.data) {
					let config = iface_data.config;

					let entry = {
						wiphy: phy.name,
						macaddr: config.macaddr ?? iface_data.macaddr,
						running: !!iface_data.running,
						pending: !iface_data.running,
					};

					if (phy.radio != null && phy.radio >= 0)
						entry.radio = phy.radio;

					interfaces[config.iface] = entry;
				}
			}

			for (let name, mld in wpas.data.mld) {
				let entry = {
					wiphy: mld.phy,
					links: {},
				};

				let macaddr = mld.config?.macaddr ?? mld.macaddr;
				if (macaddr)
					entry.macaddr = macaddr;

				let mask = mld.radio_mask;
				for (let radio = 0; mask; radio++, mask >>= 1) {
					if (!(mask & 1))
						continue;

					entry.links[radio] = {
						radio,
						running: !!(mld.radio_mask_up & (1 << radio)),
						pending: !!(mld.radio_mask_present & (1 << radio)) &&
						         !(mld.radio_mask_up & (1 << radio)),
					};
				}

				interfaces[mld.name] = entry;
			}

			return { interfaces };
		}
	},
	dpp_channel: {
		args: {},
		call: function(req) {
			let channel;
			let on_request = (chan_req) => dpp_channel_handle_request(channel, chan_req);
			let on_disconnect = () => dpp_channel_handle_disconnect(channel);

			channel = req.new_channel(on_request, on_disconnect, 1);
			if (!channel)
				return libubus.STATUS_UNKNOWN_ERROR;

			return 0;
		}
	},
};

wpas.data.ubus = ubus;
wpas.data.obj = ubus.publish("wpa_supplicant", main_obj);
wpas.udebug_set("wpa_supplicant", wpas.data.ubus);

function iface_event(type, name, data) {
	let ubus = wpas.data.ubus;

	data ??= {};
	data.name = name;
	let req = wpas.data.obj?.notify(`iface.${type}`, data, null, null, null, -1);
	if (req)
		req.abort();

	ubus.call("service", "event", { type: `wpa_supplicant.${name}.${type}`, data: {} });
}

function iface_hostapd_notify(ifname, iface, state)
{
	// a wired port has no PHY whose AP side would follow its channel
	if (wpas.data.wired[ifname])
		return;

	let status = iface.status(true);
	let ubus = wpas.data.ubus;
	let msg = {};

	let mld = wpas.data.mld[ifname];
	switch (state) {
	case "DISCONNECTED":
	case "AUTHENTICATING":
	case "SCANNING":
		msg.up = false;
		break;
	case "INTERFACE_DISABLED":
	case "INACTIVE":
		msg.up = true;
		break;
	case "COMPLETED":
		msg.up = true;
		if (!mld) {
			msg.frequency = status.frequency;
			msg.sec_chan_offset = status.sec_chan_offset;
			if (status.ch_width != null)
				msg.ch_width = status.ch_width;
		}
		break;
	default:
		return;
	}

	if (!mld) {
		// The radio only needs to be freed for a station that joins on
		// another channel. Let the AP side keep its BSS running while the
		// station is not connected, and pass the channel it authenticates
		// on, so that hostapd can compare it with its own.
		if (state == "DISCONNECTED" || state == "SCANNING")
			msg.keep_ap = true;
		else if (state == "AUTHENTICATING" && status.frequency) {
			msg.keep_ap = true;
			msg.frequency = status.frequency;
		}

		msg.phy = wpas.data.iface_phy[ifname];
		if (!msg.phy) {
			wpas.printf(`no PHY for ifname ${ifname}`);
			return;
		}
		ubus.call("hostapd", "apsta_state", msg);
		return;
	}

	let radio_mask = mld.radio_mask;
	for (let i = 0; radio_mask; i++, radio_mask >>= 1) {
		if (!(radio_mask & 1)) {
			wpas.printf(`skip radio ${i}`);
			continue;
		}

		let radio_msg = {
			...msg,
			phy: mld.phy,
			radio: i,
		};

		if (state == "COMPLETED") {
			iface_status_fill_radio(mld, i, radio_msg, status);

			// A station MLD spans every radio it was configured for, but only
			// drives the channel of the radios it holds a link on. Tell the AP
			// side which radios are left without one, so they can fall back to
			// their own channel configuration.
			if (!radio_msg.frequency)
				radio_msg.no_link = true;
		}

		ubus.call("hostapd", "apsta_state", radio_msg);
	}
}

function iface_channel_switch(ifname, iface, info)
{
	let msg = {
		up: true,
		csa: true,
		csa_count: info.csa_count ? info.csa_count - 1 : 0,
		frequency: info.frequency,
		sec_chan_offset: info.sec_chan_offset,
		ch_width: info.ch_width,
	};

	let mld = wpas.data.mld[ifname];
	if (mld) {
		msg.phy = mld.phy;
		msg.radio = mld_radio_index(mld, info.frequency);
		if (msg.radio == null) {
			wpas.printf(`PHY ${mld.phy} radio for frequency ${info.frequency} not found`);
			return;
		}
	} else {
		msg.phy = wpas.data.iface_phy[ifname];
		if (!msg.phy) {
			wpas.printf(`no PHY for ifname ${ifname}`);
			return;
		}
	}

	ubus.call("hostapd", "apsta_state", msg);
	let err = ubus.error();
	if (err)
		wpas.printf(`hostapd refused to follow the channel switch of ${ifname} to ${info.frequency} MHz: ${err}`);
}

function iface_ubus_remove(ifname)
{
	let obj = wpas.data.iface_ubus[ifname];
	if (!obj)
		return;

	obj.remove();
	delete wpas.data.iface_ubus[ifname];
}

function iface_ubus_notify(ifname, event)
{
	event = { ifname, event };

	dpp_rx_via_channel(ifname, "ctrl-event", event, true);
	let obj = wpas.data.iface_ubus[ifname];
	if (!obj)
		return;

	obj.notify('ctrl-event', event, null, null, null, -1);
}

function ctrl_reply_parse(reply, prefix)
{
	let data = {};

	for (let line in split(reply ?? "", "\n")) {
		let pos = index(line, "=");
		if (pos <= 0)
			continue;

		let key = substr(line, 0, pos);
		if (prefix && index(key, prefix) != 0)
			continue;

		data[key] = substr(line, pos + 1);
	}

	return data;
}

function iface_eapol_count(ifname, ev)
{
	let counts = wpas.data.eapol[ifname];
	if (!counts)
		return;

	if (index(ev, "CTRL-EVENT-EAP-SUCCESS") == 0)
		counts.success++;
	else if (index(ev, "CTRL-EVENT-EAP-FAILURE") == 0)
		counts.failure++;
}

function ctrl_int(value)
{
	return value != null ? int(value) : null;
}

function iface_eapol_status(ifname, iface)
{
	let status = ctrl_reply_parse(iface.ctrl("STATUS-VERBOSE"));
	let counts = wpas.data.eapol[ifname] ?? {};

	return {
		wpa_state: status.wpa_state,
		pae_state: status["Supplicant PAE state"],
		port_status: status.suppPortStatus,
		eap_state: status["EAP state"],
		eap_method: status.selectedMethod,
		held_period: ctrl_int(status.heldPeriod),
		auth_period: ctrl_int(status.authPeriod),
		start_period: ctrl_int(status.startPeriod),
		max_start: ctrl_int(status.maxStart),
		mib: ctrl_reply_parse(iface.ctrl("MIB"), "dot1xSupp"),
		success_count: counts.success ?? 0,
		failure_count: counts.failure ?? 0,
	};
}

function iface_ubus_add(ifname)
{
	let ubus = wpas.data.ubus;

	iface_ubus_remove(ifname);

	let obj = ubus.publish(`wpa_supplicant.${ifname}`, {
		reload: {
			args: {},
			call: (req) => {
				let iface = wpas.interfaces[ifname];
				if (!iface)
					return libubus.STATUS_NOT_FOUND;

				if (iface.ctrl("RECONFIGURE") != "OK")
					return libubus.STATUS_UNKNOWN_ERROR;

				// the file of a station MLD holds the frequencies of one radio only
				let mld = wpas.data.mld[ifname];
				if (length(mld?.freq_list) > 0)
					iface.config('freq_list', mld.freq_list);
				return 0;
			},
		},
		wps_start: {
			args: {
				multi_ap: true
			},
			call: (req) => {
				let iface = wpas.interfaces[ifname];
				if (!iface)
					return libubus.STATUS_NOT_FOUND;

				iface.ctrl(`WPS_PBC multi_ap=${+req.args.multi_ap}`);
				return 0;
			},
		},
		wps_cancel: {
			args: {},
			call: (req) => {
				let iface = wpas.interfaces[ifname];
				if (!iface)
					return libubus.STATUS_NOT_FOUND;

				iface.ctrl("WPS_CANCEL");
				return 0;
			},
		},
		control: {
			args: {
				command: ""
			},
			call: (req) => {
				let iface = wpas.interfaces[ifname];
				if (!iface)
					return libubus.STATUS_NOT_FOUND;

				return {
					result: iface.ctrl(req.args.command)
				};
			},
		},
		eapol_status: {
			args: {},
			call: (req) => {
				let iface = wpas.interfaces[ifname];
				if (!iface)
					return libubus.STATUS_NOT_FOUND;

				return iface_eapol_status(ifname, iface);
			},
		},
		eapol_reset: {
			args: {},
			call: (req) => {
				if (!wpas.interfaces[ifname])
					return libubus.STATUS_NOT_FOUND;

				wpas.data.eapol[ifname] = { success: 0, failure: 0 };
				return 0;
			},
		},
	});
	wpas.data.iface_ubus[ifname] = obj;
}

return {
	// wpa_supplicant removes its interfaces after this hook and serves no
	// ubus request from here on, so a caller that still resolves the object
	// waits for its own timeout.
	terminate: function() {
		wpas.data.obj?.remove();
		delete wpas.data.obj;
		for (let name in keys(wpas.data.iface_ubus))
			iface_ubus_remove(name);
	},
	shutdown: function() {
		config_clear();
		wpas.udebug_set(null);
		wpas.data.ubus.disconnect();
	},
	bss_allowed: function(ifname, bss) {
		let mld = wpas.data.mld[ifname];
		if (!mld)
			return true;

		return mld_bss_allowed(mld, bss);
	},
	iface_add: function(name, obj) {
		wpas.data.eapol[name] = { success: 0, failure: 0 };
		iface_ubus_add(name);
		iface_event("add", name);
	},
	iface_remove: function(name, obj) {
		iface_event("remove", name);
		iface_ubus_remove(name);
		delete wpas.data.dpp_hooks[name];
		delete wpas.data.eapol[name];
		delete wpas.data.wired[name];
	},
	ctrl_event: function(name, iface, ev) {
		iface_eapol_count(name, ev);
		iface_ubus_notify(name, ev);

		// The set of links of an associated MLD can change without a state
		// transition, which would leave the AP side following a link that no
		// longer exists, or ignoring one that just appeared.
		if (index(ev, "CTRL-EVENT-LINK-RECONFIG") != 0)
			return;

		try {
			iface_hostapd_notify(name, iface, "COMPLETED");
		} catch (e) {
			wpas.printf(`Error handling link reconfiguration: ${e}`);
		}
	},
	state: function(ifname, iface, state) {
		let event_data = iface.status();
		event_data.name = ifname;
		iface_event("state", ifname, event_data);
		try {
			iface_hostapd_notify(ifname, iface, state);

			if (state != "COMPLETED")
				return;

			let phy = wpas.data.iface_phy[ifname];
			if (!phy)
				return;

			let phy_data = wpas.data.config[phy];
			if (!phy_data)
				return;

			let iface_data = phy_data.data[ifname];
			if (!iface_data)
				return;

			let wdev_config = iface_data.config;
			if (!wdev_config || wdev_config.mode != "mesh")
				return;

			wdev_set_mesh_params(ifname, wdev_config);
		} catch (e) {
			ex_handler(e);
		}
	},
	event: function(ifname, iface, ev, info) {
		if (ev == "CH_SWITCH_STARTED" || ev == "LINK_CH_SWITCH_STARTED")
			iface_channel_switch(ifname, iface, info);
	},
	wps_credentials: function(ifname, iface, cred) {
		cred.ifname = ifname;
		ubus.event("wps_credentials", cred);
	},
	dpp_rx_action: function(iface, src, frame_type, freq, frame) {
		let response = dpp_rx_via_channel(iface, "rx_action", {
			ifname: iface, src, frame_type, freq, frame,
		});
		if (response && response.handled)
			return true;
		return false;
	},
	dpp_rx_gas: function(iface, src, freq, gas_frame) {
		let response = dpp_rx_via_channel(iface, "rx_gas", {
			ifname: iface, src, freq, gas_frame,
		});
		if (response && response.handled)
			return true;
		return false;
	},
	wps_m8_rx: function(ifname, iface, data) {
		let response = dpp_rx_via_channel(ifname, "wps_m8_rx", {
			ifname, data,
		});
		if (response && response.handled)
			return true;
		return false;
	},
};
