#!/usr/bin/env ucode
'use strict';

import * as fs from 'fs';

const WG = '/usr/bin/wg';
const WG_WATCHDOG = '/usr/bin/wireguard_watchdog';

function watchdog_service(iface) {
	return sprintf('wireguard_watchdog_%s', iface);
}

function watchdog_start(iface) {
	let msg = {
		name: watchdog_service(iface),
		instances: {
			main: {
				command: [ WG_WATCHDOG, iface ],
				respawn: [ '3600', '1', '10' ],
				stdout: true,
				stderr: true
			}
		}
	};

	system([ 'ubus', 'call', 'service', 'set', sprintf('%J', msg) ]);
}

function watchdog_stop(iface) {
	system([ 'ubus', '-S', 'call', 'service', 'delete', sprintf('%J', { name: watchdog_service(iface) }) ]);
}

// A peer using an IP address directly has nothing to re-resolve.
function has_named_endpoint(peers) {
	for (let peer in peers) {
		let host = peer.endpoint_host;
		if (host && !match(host, /^[0-9]{1,3}(\.[0-9]{1,3}){3}$/) && index(host, ':') < 0)
			return true;
	}

	return false;
}

function wg_exists() {
	return fs.access(WG, fs.F_OK);
}

// The commands below run without a shell, so their errors reach the log.
// Checking for the link keeps a renew and the teardown of a link that is
// already gone from logging one.
function link_exists(iface) {
	return fs.access(`/sys/class/net/${iface}`);
}

function ensure_key_is_generated(cursor, section_name) {
	let private_key = cursor.get('network', section_name, 'private_key');

	if (!private_key || private_key == 'generate') {
		let proc = fs.popen([ WG, 'genkey' ]);
		if (!proc)
			return null;

		let generated_key = rtrim(proc.read('all'));
		proc.close();

		if (generated_key) {
			cursor.set('network', section_name, 'private_key', generated_key);
			cursor.commit('network');
			return generated_key;
		}
	}

	return private_key;
}

function to_array(val) {
	return type(val) == 'array' ? val : split(trim(val), /\s+/);
}

function parse_address(addr) {
	if (index(addr, ':') >= 0) {
		if (index(addr, '/') >= 0) {
			let parts = split(addr, '/');
			return { family: 6, address: parts[0], mask: int(parts[1]) };
		}
		return { family: 6, address: addr, mask: 128 };
	}

	if (index(addr, '/') >= 0) {
		let parts = split(addr, '/');
		return { family: 4, address: parts[0], mask: int(parts[1]) };
	}

	return { family: 4, address: addr, mask: 32 };
}

// wg reads the config that proto_setup() builds line by line, so a value that
// holds a newline would add lines of its own, a [Peer] among them.
function has_newline(values) {
	for (let v in values)
		for (let e in (type(v) == 'array' ? v : [ v ]))
			if (type(e) == 'string' && index(e, '\n') >= 0)
				return true;
	return false;
}

function load_peers(cursor, iface) {
	let peers = [];
	let peer_type = sprintf('wireguard_%s', iface);

	cursor.foreach('network', peer_type, (peer_section) => {
		let disabled = peer_section.disabled;
		if (disabled == '1')
			return;

		let route_allowed_ips = peer_section.route_allowed_ips;
		let peer_key = peer_section.public_key;
		let peer_eph = peer_section.endpoint_host;
		let peer_port = peer_section.endpoint_port ?? '51820';
		let peer_a_ips = peer_section.allowed_ips;
		let peer_p_ka = peer_section.persistent_keepalive;
		let peer_psk = peer_section.preshared_key;

		if (!peer_key) {
			warn('wireguard: ', iface, ', peer section ', peer_section['.name'], ': no public_key, skipping the peer\n');
			return;
		}

		if (has_newline([ peer_key, peer_eph, peer_port, peer_a_ips, peer_p_ka, peer_psk ])) {
			warn('wireguard: ', iface, ', peer section ', peer_section['.name'], ': a value holds a newline, skipping the peer\n');
			return;
		}

		let peer_data = {
			section: peer_section['.name'],
			public_key: peer_key,
			preshared_key: peer_psk,
			endpoint_host: peer_eph,
			endpoint_port: peer_port,
			allowed_ips: peer_a_ips,
			persistent_keepalive: peer_p_ka,
			route_allowed_ips: route_allowed_ips == '1'
		};

		push(peers, peer_data);
	});

	return peers;
}

const WG_KEY_RE = /^[A-Za-z0-9+/]{43}=$/;

// wg's config parser refuses the whole configuration for one bad value, so a
// peer section that uci holds broken takes the interface down with it. Each
// value is checked against wg's own grammar here, and a refused one costs its
// line instead of the tunnel. Every refusal is logged with the interface and
// the peer's uci section, so the operator can find the offending section.
function warn_peer(iface, peer, what) {
	warn('wireguard: ', iface, ', peer ', peer.section, ' (', peer.public_key, '): omitting ', what, '\n');
}

function valid_wg_key(v) {
	return type(v) == 'string' && match(v, WG_KEY_RE);
}

function valid_keepalive(v) {
	if (type(v) != 'string' || v == '')
		return false;
	if (lc(v) == 'off')
		return true;
	return match(v, /^[0-9]{1,5}$/) && int(v) <= 65535;
}

// wg resolves a port name through /etc/services; the digits go to the config
// as they are, because wg takes them either way and the config grammar wants a
// number. Returns null for a port that wg would refuse.
function port_number(v) {
	if (type(v) != 'string' || v == '')
		return null;
	if (match(v, /^[0-9]+$/))
		return (int(v) >= 1 && int(v) <= 65535) ? v : null;

	let services = fs.readfile('/etc/services');
	if (!services)
		return null;

	for (let line in split(services, '\n')) {
		let fields = split(trim(line), /\s+/);
		if (length(fields) >= 2 && fields[0] == v && match(fields[1], /\/udp$/))
			return substr(fields[1], 0, index(fields[1], '/'));
	}

	return null;
}

// An address literal goes to wg as it is. A name resolves through nslookup,
// the resolver busybox ships: ucode has no getaddrinfo, and the exit code
// alone is not reliable across busybox versions, so the answer decides.
function resolves(host) {
	if (match(host, /^[0-9.]+$/) || index(host, ':') >= 0)
		return true;

	let proc = fs.popen([ 'nslookup', host ], 'r');
	if (!proc)
		return false;

	let out = proc.read('all');
	proc.close();

	return index(out, 'Name:') >= 0;
}

function proto_setup(proto) {
	if (!wg_exists()) {
		warn('WireGuard tools not found at ', WG, '\n');
		proto.setup_failed();
		return;
	}

	let iface = proto.iface;
	let config = proto.config;

	if (has_newline([ config.private_key, config.fwmark ])) {
		warn('wireguard: ', iface, ': private_key or fwmark holds a newline\n');
		proto.setup_failed();
		return;
	}

	if (!link_exists(iface))
		system([ 'ip', 'link', 'add', 'dev', iface, 'type', 'wireguard' ]);

	if (config.mtu)
		system([ 'ip', 'link', 'set', 'mtu', int(config.mtu), 'dev', iface ]);

	let wg_config = '[Interface]\n';
	wg_config += sprintf('PrivateKey=%s\n', config.private_key);

	if (config.listen_port)
		wg_config += sprintf('ListenPort=%d\n', int(config.listen_port));

	if (config.fwmark)
		wg_config += sprintf('FwMark=%s\n', config.fwmark);

	let metric = int(config.metric);

	let ipv4_routes = [];
	let ipv6_routes = [];

	for (let peer in config.peers) {
		if (!valid_wg_key(peer.public_key)) {
			warn_peer(iface, peer, 'the peer: the public key is not a WireGuard key');
			continue;
		}

		wg_config += '\n[Peer]\n';
		wg_config += sprintf('PublicKey=%s\n', peer.public_key);

		if (peer.preshared_key) {
			if (valid_wg_key(peer.preshared_key))
				wg_config += sprintf('PresharedKey=%s\n', peer.preshared_key);
			else
				warn_peer(iface, peer, 'PresharedKey: the value is not a WireGuard key');
		}

		if (peer.endpoint_host) {
			let port = port_number(peer.endpoint_port);
			if (port == null)
				warn_peer(iface, peer, sprintf('Endpoint: the port %s of host %s is neither a number nor a service name', peer.endpoint_port, peer.endpoint_host));
			else if (!resolves(peer.endpoint_host))
				warn_peer(iface, peer, sprintf('Endpoint: the host %s (port %s) does not resolve', peer.endpoint_host, port));
			else {
				let eph = peer.endpoint_host;
				if (index(eph, ':') >= 0 && substr(eph, 0, 1) != '[')
					eph = sprintf('[%s]', eph);
				wg_config += sprintf('Endpoint=%s:%s\n', eph, port);
			}
		}

		if (peer.allowed_ips) {
			let allowed_list = to_array(peer.allowed_ips);
			wg_config += sprintf('AllowedIPs=%s\n', join(', ', allowed_list));

			if (peer.route_allowed_ips) {
				for (let allowed_ip in allowed_list) {
					let addr_info = parse_address(allowed_ip);
					let route = { target: addr_info.address, netmask: '' + addr_info.mask };
					if (metric)
						route.metric = metric;
					if (addr_info.family == 6)
						push(ipv6_routes, route);
					else
						push(ipv4_routes, route);
				}
			}
		}

		if (peer.persistent_keepalive) {
			if (valid_keepalive(peer.persistent_keepalive))
				wg_config += sprintf('PersistentKeepalive=%s\n', peer.persistent_keepalive);
			else
				warn_peer(iface, peer, sprintf('PersistentKeepalive: the value %s is neither 0-65535 nor off', peer.persistent_keepalive));
		}
	}

	let wg_proc = fs.popen([ WG, 'syncconf', iface, '/dev/stdin' ], 'w');
	if (!wg_proc) {
		warn('Failed to run wg syncconf for ', iface, '\n');
		proto.setup_failed();
		return;
	}

	wg_proc.write(wg_config);
	let wg_result = wg_proc.close();

	if (wg_result != 0) {
		warn('wg syncconf failed for ', iface, '\n');
		proto.setup_failed();
		return;
	}

	system([ 'ip', 'link', 'set', 'up', 'dev', iface ]);

	let ipv4_addrs = [];
	let ipv6_addrs = [];

	if (config.addresses) {
		let addr_list = to_array(config.addresses);
		for (let address in addr_list) {
			let addr_info = parse_address(address);
			let addr = { ipaddr: addr_info.address, mask: '' + addr_info.mask };
			if (addr_info.family == 6)
				push(ipv6_addrs, addr);
			else
				push(ipv4_addrs, addr);
		}
	}

	let link_data = {
		ifname: iface
	};

	if (length(ipv4_addrs) > 0)
		link_data.ipaddr = ipv4_addrs;

	if (length(ipv6_addrs) > 0)
		link_data.ip6addr = ipv6_addrs;

	if (length(ipv4_routes) > 0)
		link_data.routes = ipv4_routes;

	if (length(ipv6_routes) > 0)
		link_data.routes6 = ipv6_routes;

	if (config.ip6prefix) {
		let prefix_list = to_array(config.ip6prefix);
		if (length(prefix_list) > 0)
			link_data.ip6prefix = prefix_list;
	}

	if (config.nohostroute != '1') {
		let endpoints_proc = fs.popen([ WG, 'show', iface, 'endpoints' ]);
		if (endpoints_proc) {
			let endpoints_data = endpoints_proc.read('all');
			endpoints_proc.close();

			let endpoint_lines = split(endpoints_data, '\n');
			for (let line in endpoint_lines) {
				if (!line)
					continue;

				let parts = split(rtrim(line), '\t');
				if (length(parts) < 2)
					continue;

				let endpoint = parts[1];
				let addr_match = match(endpoint, /\[?([0-9.:a-f]+)\]?:([0-9]+)/);
				if (addr_match && length(addr_match) > 1) {
					for (let peer in config.peers) {
						if (peer.public_key == parts[0]) {
							proto.add_host_dependency(addr_match[1], config.tunlink, peer.section);
							break;
						}
					}
				}
			}
		}
	}

	proto.update_link(true, link_data);

	watchdog_stop(iface);
	if (config.watchdog == '1' && has_named_endpoint(config.peers))
		watchdog_start(iface);
}

function proto_teardown(proto) {
	let iface = proto.iface;
	watchdog_stop(iface);
	if (link_exists(iface))
		system([ 'ip', 'link', 'del', 'dev', iface ]);
	proto.update_link(false);
}

function proto_renew(proto) {
	proto_setup(proto);
}

netifd.add_proto({
	available: true,
	no_proto_task: true,
	'renew-handler': true,
	name: 'wireguard',

	config: function(ctx) {
		return {
			...ctx.data,
			private_key: ensure_key_is_generated(ctx.uci, ctx.section),
			peers: load_peers(ctx.uci, ctx.section)
		};
	},

	setup: proto_setup,
	teardown: proto_teardown,
	renew: proto_renew
});
