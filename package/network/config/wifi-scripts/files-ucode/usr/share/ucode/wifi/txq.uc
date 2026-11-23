'use strict';

import * as nl80211 from 'nl80211';
import * as fs from 'fs';
import { wiphy_info, wiphy_ext_feature, log } from 'wifi.common';

const NL80211_EXT_FEATURE_TXQS = 28;

const MIB = 1048576;
const LIMIT_LEGACY = 4 * MIB;
const LIMIT_VHT = 16 * MIB;
const LIMIT_HE = 32 * MIB;
const LIMIT_EHT = 64 * MIB;

const meminfo_total = /MemTotal:[ \t]*([0-9]+) kB/;

function band_limit(band) {
	let limit = band.vht_capa ? LIMIT_VHT : LIMIT_LEGACY;

	for (let iftype in band.iftype_data) {
		if (iftype?.eht_cap_phy)
			return LIMIT_EHT;
		if (iftype?.he_cap_phy)
			limit = LIMIT_HE;
	}

	return limit;
}

function band_in_radio(band, radio) {
	for (let chan in band.freqs) {
		if (!chan)
			continue;

		for (let range in radio.freq_ranges)
			if (chan.freq * 1000 >= range.start && chan.freq * 1000 <= range.end)
				return true;
	}

	return false;
}

/* each radio of a multi-radio wiphy queues for its own band */
function wiphy_limit(info) {
	let radios = length(info.radios) ? info.radios : [ null ];
	let sum = 0;

	for (let radio in radios) {
		let limit = 0;

		for (let band in info.wiphy_bands) {
			if (!band || (radio && !band_in_radio(band, radio)))
				continue;
			limit = max(limit, band_limit(band));
		}

		sum += limit;
	}

	return sum;
}

function mem_total() {
	let m = match(fs.readfile('/proc/meminfo') ?? '', meminfo_total);

	return m ? +m[1] * 1024 : 0;
}

function txq_wiphys_limit_sum() {
	let sum = 0;

	for (let phy in fs.lsdir('/sys/class/ieee80211') ?? []) {
		let info = wiphy_info(phy);
		if (info && wiphy_ext_feature(info, NL80211_EXT_FEATURE_TXQS))
			sum += wiphy_limit(info);
	}

	return sum;
}

function auto_limit(info, floor) {
	let limit = wiphy_limit(info);
	let sum = txq_wiphys_limit_sum();
	let cap = sum ? mem_total() / 16 * limit / sum : 0;

	limit = int(min(limit, cap) / MIB) * MIB;

	return max(floor, limit);
}

function state_read(path) {
	try {
		return json(fs.readfile(path) ?? '{}');
	} catch (e) {
		return {};
	}
}

/* a cfg80211 reload starts the wiphy index at 0 again; the sysfs inode of a
 * wiphy differs for each registration */
function state_update(phy, info, radio, override) {
	let path = `/var/run/wifi-txq-${info.wiphy}.json`;
	let node = fs.stat(`/sys/class/ieee80211/${phy}`)?.inode;
	let state = state_read(path);

	if (state.node != node)
		state = { node };

	state.floor ??= info.txq_memory_limit;
	state.override ??= {};

	let key = '' + (radio ?? -1);
	if (override > 0)
		state.override[key] = override;
	else
		delete state.override[key];

	fs.writefile(path, sprintf('%J', state));

	return state;
}

function state_lock() {
	let lock = fs.open('/var/run/wifi-txq.lock', 'w');
	lock?.lock('x');

	return lock;
}

function txq_wiphy_info(phy) {
	let info = wiphy_info(phy);
	if (!info || info.txq_memory_limit == null || !wiphy_ext_feature(info, NL80211_EXT_FEATURE_TXQS))
		return null;

	return info;
}

function limit_update(phy, radio, override) {
	let info = txq_wiphy_info(phy);
	if (!info)
		return;

	let lock = state_lock();
	let state = state_update(phy, info, radio, override);
	let overrides = values(state.override);
	let limit = length(overrides) ? max(...overrides) : auto_limit(info, state.floor);

	lock?.close();

	if (limit == info.txq_memory_limit)
		return;

	log(`Setting the TXQ memory limit of '${phy}' to ${limit}`);
	if (!nl80211.request(nl80211.const.NL80211_CMD_SET_WIPHY, 0, { wiphy: info.wiphy, txq_memory_limit: limit }))
		log(`Failed to set the TXQ memory limit of '${phy}': ${nl80211.error()}`);
}

export function setup(phy, config) {
	limit_update(phy, config.radio, +config.txq_memory_limit);
};

export function teardown(phy, radio) {
	limit_update(phy, radio, 0);
};
