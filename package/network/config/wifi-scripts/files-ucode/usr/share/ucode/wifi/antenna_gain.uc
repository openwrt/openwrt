'use strict';

import * as fs from 'fs';
import { log } from 'wifi.common';

function state_read(path) {
	try {
		return json(fs.readfile(path) ?? '{}');
	} catch (e) {
		return {};
	}
}

function state_lock() {
	let lock = fs.open('/var/run/wifi-antenna-gain.lock', 'w');
	lock?.lock('x');

	return lock;
}

function gain_update(phy, radio, override) {
	let sysfs_path = `/sys/class/ieee80211/${phy}/antenna_gain`;

	if (!fs.access(sysfs_path, 'w')) {
		if (override != null)
			log(`Failed to set the antenna gain of '${phy}': sysfs attribute is not writable`);
		return;
	}

	let lock = state_lock();
	let state_path = `/var/run/wifi-antenna-gain-${phy}.json`;
	let node = fs.stat(`/sys/class/ieee80211/${phy}`)?.inode;
	let state = state_read(state_path);

	if (state.node != node)
		state = { node, override: {} };

	state.override ??= {};

	let key = '' + (radio ?? -1);
	if (override != null)
		state.override[key] = +override;
	else
		delete state.override[key];

	fs.writefile(state_path, sprintf('%J', state));

	let overrides = values(state.override);
	let gain = length(overrides) ? max(...overrides) : 'default';
	let result = fs.writefile(sysfs_path, `${gain}`);
	let error = result == null ? fs.error() : null;

	lock?.close();

	if (result == null && length(overrides))
		log(`Failed to set the antenna gain of '${phy}' to ${gain} dBi: ${error ?? 'unknown error'}`);
}

export function setup(phy, config) {
	gain_update(phy, config.radio, config.antenna_gain);
};

export function teardown(phy, radio) {
	gain_update(phy, radio, null);
};
