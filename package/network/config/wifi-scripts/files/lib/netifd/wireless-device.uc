'use strict';
import * as ubus from "ubus";
import * as uloop from "uloop";
import * as nl80211 from "nl80211";
import { is_equal } from "./utils.uc";
import { access, lsdir } from "fs";

const wds_sta_re = /^(.+)\.sta[0-9]+$/;

const NOTIFY_CMD_UP = 0;
const NOTIFY_CMD_SET_DATA = 1;
const NOTIFY_CMD_PROCESS_ADD = 2;
const NOTIFY_CMD_SET_RETRY = 4;

const DEFAULT_RETRY = 3;
const DEFAULT_SCRIPT_TIMEOUT = 30 * 1000;

let wdev_cur;
let wdev_handler = {};
let wdev_script_task, wdev_script_timeout;
let handler_timer;
let round_start_cb;

function supplicant_mld_start()
{
	ubus.call({
		object: "wpa_supplicant",
		method: "mld_start",
		return: "ignore",
		data: { },
	});
}

function wireless_config_done()
{
	supplicant_mld_start();

	ubus.call({
		object: "service",
		method: "event",
		return: "ignore",
		data: {
			type: "netifd.wireless.done",
			data: {},
		},
	});
}

function delete_wdev(name)
{
	delete netifd.wireless.devices[name];
	gc();
}

const IFNAME_MAX = 15;
const CLIENT_BRIDGE_PREFIX = "cb-";
const CLIENT_BRIDGE_NAMES = 10;

let client_bridge_ports = {};

// The tail of a long station name can be the tail of another one.
function client_bridge_port_name(ifname)
{
	let base = CLIENT_BRIDGE_PREFIX +
		   substr(ifname, -(IFNAME_MAX - length(CLIENT_BRIDGE_PREFIX)));

	for (let i = 0; i < CLIENT_BRIDGE_NAMES; i++) {
		let name = i ? substr(base, 0, IFNAME_MAX - 1) + i : base;
		let owner = client_bridge_ports[name];

		if (owner && owner != ifname)
			continue;

		client_bridge_ports[name] = ifname;
		return name;
	}

	netifd.log(netifd.L_WARNING, `wireless: no free client bridge port name for ${ifname}\n`);
	return null;
}

// A station without WDS cannot be a bridge member. bridger creates a proxy
// port for it, and the port takes the station's place in the bridge. A WDS
// or Multi-AP station is a bridge member itself.
function client_bridge_enabled(config)
{
	return config.mode == "sta" && config.client_bridge &&
	       !config.wds && !config.multi_ap;
}

function client_bridge_port(data)
{
	if (data.type != "vif" || !data.bridge || !client_bridge_enabled(data.config))
		return null;

	return client_bridge_port_name(data.ifname);
}

function client_bridge_set(data, port, up)
{
	let client_bridge = {};

	if (up) {
		client_bridge.port = port;
		client_bridge.dhcp_mode = data.config.client_bridge_dhcp ?? "broadcast";
	}

	ubus.call({
		object: "bridger",
		method: "set_device_config",
		data: {
			name: data.ifname,
			client_bridge,
		},
	});

	let err = ubus.error();
	if (err)
		netifd.log(netifd.L_WARNING, `wireless: bridger did not ${up ? "set" : "remove"} the client bridge of ${data.ifname}: ${err}\n`);
}

function handle_link(dev, data, up)
{
	let config = data.config;
	let bridge_isolate;
	let ap = false;
	let port;
	if (dev == data.ifname) {
		ap = data.type == "vlan" ||
		     (data.type == "vif" && config.mode == "ap");
		port = (!up && data.client_bridge_port) || client_bridge_port(data);
	}

	if (port) {
		client_bridge_set(data, port, up);
		dev = port;
	}

	let dev_data = {
		external: 2,
		check_vlan: false,
		isolate: !!config.bridge_isolate,
		wireless: !port,
		wireless_ap: ap,
	};

	if (ap && config.multicast_to_unicast != null)
		dev_data.multicast_to_unicast = config.multicast_to_unicast ? 1 : 0;

	if (data.type == "vif" && config.mode == "ap") {
		dev_data.wireless_proxyarp = !!config.proxy_arp;
		dev_data.wireless_isolate = !!config.isolate;
	}

	if (up)
		netifd.device_set(dev, dev_data);

	for (let net in config.network)
		netifd.interface_handle_link({
			name: net,
			ifname: dev,
			vlan: config.network_vlan,
			link_ext: true,
			up,
		});

	if (!port)
		return;

	if (up) {
		data.client_bridge_port = port;
		return;
	}

	delete data.client_bridge_port;
	delete client_bridge_ports[port];
}

function client_bridge_stale_release(wdev)
{
	let stale = wdev.client_bridge_stale;
	delete wdev.client_bridge_stale;

	for (let ifname, data in stale) {
		let cur = filter(values(wdev.handler_data), (entry) => entry.ifname == ifname)[0];
		if (cur && client_bridge_port(cur) == data.client_bridge_port)
			continue;

		handle_link(ifname, data, false);
	}
}

function handle_wds_sta_links(data, netdevs)
{
	if (data.type != "vif" && data.type != "vlan")
		return;

	for (let dev in netdevs) {
		let m = match(dev, wds_sta_re);
		if (m && m[1] == data.ifname)
			handle_link(dev, data, true);
	}
}

function wdev_config_init(wdev)
{
	let data = wdev.data;
	let config = data.config;
	let interfaces = {};

	let vif_idx = 0;
	for (let vif in data.vif) {
		let vlan_idx = 0, sta_idx = 0;
		let vlans = {}, stas = {};

		if (wdev.disabled_vifs[vif.name])
			continue;
		for (let vlan in vif.vlan) {
			let vlan_name = sprintf("%02d", ++vlan_idx);
			let cur_vlan = vlans[vlan_name] = {
				name: vlan.name,
				config: vlan.config,
			};

			if (wdev.disabled_vifs[vif.name])
				continue;
			for (let net in vlan.config.network)
				if (netifd.interface_get_bridge(net, cur_vlan))
					break;
		}

		for (let sta in vif.sta) {
			let sta_name = sprintf("%02d", ++sta_idx);
			stas[sta_name] = {
				name: sta.name,
				config: sta.config,
			};
		}

		let vif_name = sprintf("%02d", ++vif_idx);
		let iface = interfaces[vif_name] = {
			name: vif.name,
			config: vif.config,
			vlans, stas,
		};

		for (let net in vif.config.network)
			if (netifd.interface_get_bridge(net, iface))
				break;

		if (!iface.bridge && client_bridge_enabled(vif.config))
			netifd.log(netifd.L_WARNING, `wireless: ${vif.name}: client_bridge needs a bridged network\n`);
	}

	wdev.handler_config = {
		config,
		interfaces,
	};

	let prev = wdev.handler_data;
	wdev.handler_data = {};

	if (prev && prev[wdev.name])
		wdev.handler_data[wdev.name] = prev[wdev.name];

	// A reload of an up device runs no teardown of its old entries
	for (let section, entry in prev) {
		if (!entry.client_bridge_port)
			continue;

		wdev.client_bridge_stale ??= {};
		wdev.client_bridge_stale[entry.ifname] ??= entry;
	}
}

function wdev_setup_cb(wdev)
{
	if (wdev.state != "setup") {
		if (wdev.state == "up" && wdev.config_change) {
			wdev_config_init(wdev);
			wdev.setup();
		}
		return;
	}

	if (wdev.retry > 0)
		wdev.retry--;
	else
		wdev.retry_setup_failed = true;

	wdev.teardown();
}

function wdev_teardown_cb(wdev)
{
	client_bridge_stale_release(wdev);
	for (let section, data in wdev.handler_data) {
		if (data.ifname)
			handle_link(data.ifname, data, false);
	}

	wdev.handler_data = {};
	wdev.state = "down";

	if (wdev.delete) {
		delete_wdev(wdev.data.name);
		return;
	}

	if (wdev.config_change)
		wdev_config_init(wdev);

	wdev.setup();
}

function run_handler_cb(wdev, cb)
{
	if (wdev != wdev_cur.wdev)
		return;

	wdev.dbg("complete " + wdev_cur.op);
	if (wdev_script_timeout)
		wdev_script_timeout.cancel();
	wdev_script_timeout = null;
	wdev_script_task = null;
	wdev_cur = null;
	handler_timer.set(1);
	cb(wdev);
}

function run_handler_timeout(wdev, cb)
{
	wdev_script_task.cancel();
	run_handler_cb(wdev, cb);
}

function handler_sort_fn(a, b)
{
	return wdev_handler[a].time - wdev_handler[b].time
}

function __run_next_handler_name()
{
	return sort(keys(wdev_handler), handler_sort_fn)[0];
}

function __run_next_handler()
{
	let name = __run_next_handler_name();
	if (!name)
		return;

	wdev_cur = wdev_handler[name];
	delete wdev_handler[name];

	let wdev = wdev_cur.wdev;
	let op = wdev_cur.op;
	let cb = wdev_cur.cb;

	wdev.dbg("run " + op);
	wdev.handler_config.data = wdev.handler_data[wdev.name] ?? {};
	wdev_script_task = netifd.process({
		cb: () => run_handler_cb(wdev, cb),
		dir: netifd.wireless.path,
		argv: [ './' + wdev.script, wdev.data.config.type, op, wdev.name, "" + wdev.handler_config ],
		log_prefix: wdev.name,
	});

	if (!wdev_script_task)
		return run_handler_cb(wdev, cb);

	wdev_script_timeout = uloop.timer(DEFAULT_SCRIPT_TIMEOUT,
		() => run_handler_timeout(wdev, cb)
	);
}

function run_next_handler()
{
	while (!wdev_cur && length(wdev_handler) > 0)
		__run_next_handler();

	if (!wdev_cur && !length(wdev_handler))
		wireless_config_done();
}

function run_handler(wdev, op, cb)
{
	if (!wdev_cur && !length(wdev_handler) && round_start_cb)
		round_start_cb();

	wdev.dbg("queue " + op);
	wdev_handler[wdev.name] = {
		op, wdev, cb,
		time: time()
	};

	run_next_handler();
}

function wdev_proc_reset(wdev)
{
	if (wdev.proc_timer) {
		wdev.proc_timer.cancel();
		delete wdev.proc_timer;
	}

	wdev.procs = [];
}

function __wdev_proc_check(wdev, proc)
{
	if (netifd.process_check(proc.pid, proc.exe))
		return;

	wdev.dbg(`process ${proc.exe}(${proc.pid}) no longer active`);
	wdev.teardown();
	return true;
}

function wdev_proc_check(wdev)
{
	for (let proc in wdev.procs)
		if (__wdev_proc_check(wdev, proc))
			break;
}

function wdev_proc_add(wdev, data)
{
	if (!data.pid || !data.exe)
		return;

	push(wdev.procs, data);

	if (!wdev.proc_timer)
		wdev.proc_timer = uloop.interval(1000, () => wdev_proc_check(wdev));
}


function setup()
{
	if (this.state != "up" && this.state != "down")
		return;

	this.dbg("setup, state=" + this.state);
	if (!this.autostart || this.retry_setup_failed)
		return;

	wdev_proc_reset(this);
	delete this.config_change;
	this.state = "setup";
	run_handler(this, "setup", wdev_setup_cb);
}

function teardown()
{
	delete this.cancel_setup;

	this.dbg("teardown, state=" + this.state);
	if (this.state == "teardown" || this.state == "down")
		return;

	wdev_proc_reset(this);
	this.state = "teardown";
	run_handler(this, "teardown", wdev_teardown_cb);
}

function wdev_update_disabled_vifs(wdev)
{
	let cache = wdev.ifindex_cache;
	let prev_disabled = wdev.disabled_vifs;
	let disabled = wdev.disabled_vifs = {};
	let changed;

	let vifs = [];
	for (let vif in wdev.data.vif)
		push(vifs, vif, ...vif.vlan);

	for (let vif in vifs) {
		let enabled, ifindex;

		for (let net in vif.config.network) {
			let state = netifd.interface_get_enabled(net);
			if (!state)
				continue;

			if (state.enabled)
				enabled = true;
			else if (enabled == null)
				enabled = false;
			if (state.ifindex)
				ifindex = state.ifindex;
		}

		let name = vif.name;
		if (enabled == false)
			disabled[name] = true;
		else if (ifindex != cache[name])
			changed = true;

		if (ifindex)
			cache[name] = ifindex;
		else
			delete cache[name];
	}

	if (changed || !is_equal(prev_disabled, disabled))
		wdev.config_change = true;

	return wdev.config_change;
}

function wdev_reset(wdev)
{
	wdev.retry = DEFAULT_RETRY;
	delete wdev.retry_setup_failed;
}

function update(data)
{
	if (is_equal(this.data, data))
		return;

	if (data) {
		this.data = data;
		this.ifindex_cache = {};
		delete this.retry_setup_failed;
		delete this.delete;
	}

	wdev_reset(this);
	this.config_change = true;
}

function start()
{
	if (this.delete)
		return;

	this.dbg("start, state=" + this.state);
	this.autostart = true;

	wdev_reset(this);

	if (this.state != "down")
		return;

	if (wdev_update_disabled_vifs(this))
		wdev_config_init(this);
	this.setup();
}


function retry_setup()
{
	if (this.delete)
		return;

	if (this.state != "down" || !this.autostart)
		return;

	this.start();
}


function stop()
{
	this.dbg("stop, state=" + this.state);
	this.autostart = false;

	switch (this.state) {
	case "setup":
		this.cancel_setup = true;
		break;
	case "up":
		this.teardown();
		break;
	}
}

function check()
{
	if (!wdev_update_disabled_vifs(this))
		return;

	/*
	 * Defer applying a new config while a handler run is in progress: the
	 * running script keeps its start-time config, and the setup/teardown
	 * callback re-applies once it finishes (config_change stays set).
	 */
	if (this.state != "up" && this.state != "down")
		return;

	wdev_config_init(this);
	this.setup();
}

function wdev_mark_up(wdev)
{
	wdev.dbg("mark up, state=" + wdev.state);
	if (wdev.state != "setup")
		return;

	if (wdev.cancel_setup || !wdev.autostart || wdev.delete) {
		delete wdev.cancel_setup;
		wdev.teardown();
		return 0;
	}

	wdev_reset(wdev);
	client_bridge_stale_release(wdev);

	let netdevs = lsdir("/sys/class/net") ?? [];
	for (let section, data in wdev.handler_data) {
		if (!data.ifname)
			continue;

		handle_link(data.ifname, data, true);
		handle_wds_sta_links(data, netdevs);
	}
	wdev.state = "up";

	return 0;
}

function wdev_set_data(wdev, vif, vlan, data)
{
	let config = wdev.handler_config;
	let cur = { name: wdev.name };
	let cur_type = "device";
	if (!config)
		return ubus.STATUS_INVALID_ARGUMENT;

	if (vif) {
		cur = vif = config.interfaces[vif];
		if (!vif)
			return ubus.STATUS_NOT_FOUND;
		cur_type = "vif";
	}

	if (vlan) {
		if (!vif)
			return ubus.STATUS_INVALID_ARGUMENT;

		cur = vlan = vif.vlans[vlan];
		if (!vlan)
			return ubus.STATUS_NOT_FOUND;

		cur_type = "vlan";
	}

	let key = cur.name;
	if (cur_type == "vlan")
		key = vif.name + "/" + vlan.name;

	wdev.handler_data[key] = {
		...cur,
		...data,
		type: cur_type,
		config: cur.config,
	};

	return 0;
}

function notify(req)
{
	let vif = req.args.interface;
	let vlan = req.args.vlan;
	let data = req.args.data;

	switch (req.args.command) {
	case NOTIFY_CMD_UP:
		if (vif || vlan || this.state != "setup")
			return ubus.STATUS_INVALID_ARGUMENT;

		return wdev_mark_up(this);
	case NOTIFY_CMD_SET_DATA:
		return wdev_set_data(this, vif, vlan, data);
	case NOTIFY_CMD_PROCESS_ADD:
		if (this.state != "setup" && this.state != "up")
			return 0;

		wdev_proc_add(this, data);
		return 0;
	case NOTIFY_CMD_SET_RETRY:
		if (data.retry != null)
			this.retry = data.retry;
		else
			this.retry = DEFAULT_RETRY;
		return 0;
	default:
		return ubus.STATUS_INVALID_ARGUMENT;
	}
}

function hotplug(name, add)
{
	let dev = name;
	let m = match(name, wds_sta_re);
	if (m)
		name = m[1];

	let suspect_more_ifaces = false;
	let handled = false;
	let known_phys = {};
	for (let section, data in this.handler_data) {
		if (data.type == "vif" && data?.config?.dynamic_vlan)
			suspect_more_ifaces = true;
		// remember all phy we see and assume this handler is responsible for those (and no others)
		if (data.type == "device" && data.phy)
			// remember both phy and radio(s), to be able to match those also on multi-radio phys
			known_phys[data.phy] = { section, radio: +(data.radio ?? -1) };
		if (data.ifname != name ||
		    data.type != "vif" && data.type != "vlan")
			continue;

		handle_link(dev, data, add);
		if (!add && "dynamic_vlan_iface" in data)
			delete this.handler_data[dev];
		handled = true;
	}
	// Return if the device was found, if it is not about to be added, and also if there is no indication for more devices
	if (handled || !add || !suspect_more_ifaces)
		return;

	// We got a wireless device we don't know about yet: find it

	// Get all radios on this device
	let phys = nl80211.request(nl80211.const.NL80211_CMD_GET_WIPHY, nl80211.const.NLM_F_DUMP, { split_wiphy_dump: true });
	// Get all known interfaces on this device: this should contain the one about to be added
	let nl80211interfaces = nl80211.request(nl80211.const.NL80211_CMD_GET_INTERFACE, nl80211.const.NLM_F_DUMP);

	// Loop through all radios found
	for (let phy in phys) {
		let phys_data = known_phys[phy.wiphy_name];
		// skip if this radio is not part of this handlers'
		if (!phys_data)
			continue;
		// loop through all interfaces found
		for (let k, v in nl80211interfaces) {
			// check if this interface has the requested name, skip otherwise
			if (v.ifname != name)
				continue;
			// check if this wiphy is this handler's, skip otherwise
			if (v.wiphy != phy.wiphy)
				continue;
			// in a multi-radio setup, check radios and skip if they do not participate
			if (phys_data.radio >= 0 && !(v.vif_radio_mask & (1 << phys_data.radio)))
				continue;
			// Only handle vlans here
			if (v.iftype != nl80211.const.NL80211_IFTYPE_AP_VLAN)
				continue;
			// Add this interface to our known list
			let ifdata = {
				"config": {
					"device": [ phys_data.section ],
					"mode": "ap",
				},
				"dynamic_vlan_iface": true,
				"ifname": dev,
				"name" : dev,
				"sta" : [],
				"type" : "vif",
				"vlan" : [],
			};

			handle_link(dev, ifdata, add);
			this.handler_data[dev] = ifdata;
		}
	}
}

function get_status_data(wdev, vif, parent_vif)
{
	let key = vif.name;
	if (parent_vif)
		key = parent_vif.name + "/" + vif.name;

	let hdata = wdev.handler_data[key];
	let data = {
		section: vif.name,
		config: vif.config
	};
	if (hdata && hdata.ifname)
		data.ifname = hdata.ifname;
	if (hdata?.error)
		data.error = hdata.error;
	return data;
}

function get_status_vlans(wdev, vif)
{
	let vlans = [];
	for (let vlan in vif.vlan)
		push(vlans, get_status_data(wdev, vlan, vif));
	return vlans;
}

function get_status_stations(wdev, vif)
{
	let vlans = [];
	for (let vlan in vif.sta)
		push(vlans, get_status_data(wdev, vlan));
	return vlans;
}

function status()
{
	let interfaces = [];
	for (let vif in [...this.data.vif, ...filter(values(this.handler_data), (vif) => "dynamic_vlan_iface" in vif)]) {
		let vlans = get_status_vlans(this, vif);
		let stations = get_status_stations(this, vif);
		let data = get_status_data(this, vif);
		push(interfaces, {
			...data,
			vlans, stations
		});
	}
	return {
		up: this.state == "up" && !this.data.config.disabled,
		pending: this.state == "setup" || this.state == "teardown",
		autostart: this.autostart,
		disabled: !!this.data.config.disabled,
		retry_setup_failed: !!this.retry_setup_failed,
		config: this.data.config,
		interfaces
	};
}

function destroy()
{
	this.dbg("destroy");
	this.autostart = false;
	this.delete = true;
	if (this.state != "down") {
		this.stop();
		return;
	}

	delete_wdev(this.data.name);
}

function dbg(msg)
{
	netifd.log(netifd.L_DEBUG, `wireless: ${this.name}: ${msg}\n`);
}

const wdev_proto = {
	update,
	destroy,
	retry_setup,
	start,
	stop,
	setup,
	status,
	teardown,
	check,
	notify,
	hotplug,
	dbg,
};

export function round_start_set(cb)
{
	round_start_cb = cb;
};

// bridger loses the client bridges when it restarts.
export function client_bridge_sync()
{
	for (let name, wdev in netifd.wireless.devices) {
		if (wdev.state != "up")
			continue;

		for (let section, data in wdev.handler_data) {
			let port = data.ifname ? client_bridge_port(data) : null;
			if (port)
				client_bridge_set(data, port, true);
		}
	}
};

export function mld_start_idle()
{
	if (wdev_cur || length(wdev_handler) > 0)
		return;

	supplicant_mld_start();
};

export function new(data, script, driver)
{
	let wdev = {
		name: data.name,
		script, data,
		procs: [],
		vifs: {},
		disabled_vifs: {},
		ifindex_cache: {},

		autostart: true,
		config_change: true,
		state: "down",
	};
	wdev_update_disabled_vifs(wdev);
	wdev_config_init(wdev);
	handler_timer = uloop.timer(1, run_next_handler);
	return proto(wdev, wdev_proto);
};
