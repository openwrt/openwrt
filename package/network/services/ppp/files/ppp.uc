import { access, chown, glob as fsglob, mkdir, open, popen, readfile, rename, stat, unlink } from 'fs';
import * as libubus from 'ubus';

const have_pppd = access('/usr/sbin/pppd', 'x');

const ppp_errors = [
	"OK",                 //  0
	"FATAL_ERROR",        //  1
	"OPTION_ERROR",       //  2
	"NOT_ROOT",           //  3
	"NO_KERNEL_SUPPORT",  //  4
	"USER_REQUEST",       //  5
	"LOCK_FAILED",        //  6
	"OPEN_FAILED",        //  7
	"CONNECT_FAILED",     //  8
	"PTYCMD_FAILED",      //  9
	"NEGOTIATION_FAILED", // 10
	"PEER_AUTH_FAILED",   // 11
	"IDLE_TIMEOUT",       // 12
	"CONNECT_TIME",       // 13
	"CALLBACK",           // 14
	"PEER_DEAD",          // 15
	"HANGUP",             // 16
	"LOOPBACK",           // 17
	"INIT_FAILED",        // 18
	"AUTH_TOPEER_FAILED", // 19
	"TRAFFIC_LIMIT",      // 20
	"CNID_AUTH_FAILED",   // 21
];

function ppp_exitcode_tostring(code) {
	return ((code >= 0) ? ppp_errors[code] : null) ?? "UNKNOWN_ERROR";
}

function bool(v) {
	if (v == null) return null;
	let s = '' + v;
	if (s == '1' || s == 'true')
		return '1';
	if (s == '0' || s == 'false')
		return '0';
	return null;
}

function ppp_install_file(file, data, owner) {
	let tmp = '/var/run/.pppd.' + replace(file, /^.*\//, '');

	if (stat(file)?.type == 'directory')
		return false;
	unlink(tmp);
	let f = open(tmp, 'wx', 0o600);
	if (!f)
		return false;
	f.write(data);
	f.close();
	if (owner)
		chown(tmp, owner);
	if (!rename(tmp, file)) {
		unlink(tmp);
		return false;
	}
	return true;
}

function ppp_user_exists(name) {
	for (let line in split(readfile('/etc/passwd') ?? '', '\n'))
		if (index(line, `${name}:`) == 0)
			return true;
	return false;
}

function ppp_select_ipaddr(subnets) {
	let res = null;
	let res_mask = null;

	for (let subnet in subnets) {
		let parts = split(subnet, '/');
		let addr = parts[0];
		let mask = int(parts[1]);

		if (res_mask != null && mask != 32) {
			if (mask > res_mask || res_mask == 32) {
				res = addr;
				res_mask = mask;
			}
		} else if (res_mask == null) {
			res = addr;
			res_mask = mask;
		}
	}

	return res;
}

function int_val(v) {
	if (type(v) != 'string' ||
	    !match(v, /^[[:space:]]*[+-]?(0[xX][0-9a-fA-F]+|0[0-7]*|[1-9][0-9]*)$/s))
		return null;
	let n = int(v, 0);
	return (n >= -2147483648 && n <= 2147483647) ? '' + n : null;
}

function shell_int(v) {
	return match('' + v, /^[[:space:]]*[+-]?[0-9]+[[:space:]]*$/s) ? int(v) : NaN;
}

function config_scalars(d) {
	let cfg = {};
	for (let key in d)
		if (type(d[key]) != 'array')
			cfg[key] = d[key];
	return cfg;
}

function shell_str(v) {
	if (type(v) == 'bool')
		return v ? '1' : '0';
	if (type(v) == 'double')
		return sprintf('%f', v);
	return (type(v) == 'int') ? '' + v : v;
}

function config_strings(d) {
	let cfg = {};
	for (let key, val in d)
		cfg[key] = shell_str(val);
	return cfg;
}

function ppp_generic_config(d) {
	return {
		username: d.username,
		password: d.password,
		keepalive: d.keepalive,
		keepalive_adaptive: bool(d.keepalive_adaptive),
		demand: int_val(d.demand),
		pppd_options: d.pppd_options,
		connect: d.connect,
		disconnect: d.disconnect,
		ipv6: d.ipv6,
		authfail: bool(d.authfail),
		mtu: int_val(d.mtu),
		pppname: d.pppname,
		unnumbered: d.unnumbered,
		reqprefix: d.reqprefix,
		persist: bool(d.persist),
		maxfail: int_val(d.maxfail),
		holdoff: int_val(d.holdoff),
		sourcefilter: bool(d.sourcefilter),
		delegate: bool(d.delegate),
		norelease: bool(d.norelease),
		peerdns: bool(d.peerdns),
		ip6table: d.ip6table,
	};
}

function ppp_generic_setup(proto, cfg, extra_args) {
	let iface = proto.iface;

	let ipv6 = null;
	let autoipv6 = null;

	if (access('/proc/sys/net/ipv6') && cfg.ipv6 != '0') {
		if (!cfg.ipv6 || cfg.ipv6 == 'auto') {
			ipv6 = '1';
			autoipv6 = '1';
		} else {
			ipv6 = cfg.ipv6;
		}
	}

	let reqprefix = cfg.reqprefix;
	let norelease = cfg.norelease;
	if (autoipv6 != '1') {
		reqprefix = null;
		norelease = null;
	}

	if (reqprefix && length(filter(split('' + reqprefix, /\s+/), w => w != '')) > 1)
		warn(`ppp: ${iface}: ignoring extra reqprefix values\n`);

	let demand_args = [];
	if (shell_int(cfg.demand || '0') > 0)
		demand_args = ['precompiled-active-filter', '/etc/ppp/filter', 'demand', 'idle', trim('' + cfg.demand)];

	let persist = null;
	if (cfg.persist != null && cfg.persist !== '')
		persist = (shell_int(cfg.persist) < 1) ? 'nopersist' : 'persist';

	let maxfail = cfg.maxfail;
	if (!maxfail)
		maxfail = (persist == 'persist') ? '0' : '1';

	let mtu = cfg.mtu;

	let pppname = cfg.pppname;
	if (!pppname)
		pppname = `${proto.proto}-${iface}`;

	let localip = null;
	if (cfg.unnumbered) {
		proto.add_host_dependency('', cfg.unnumbered);
		let ubus = libubus.connect();
		if (ubus) {
			let status = ubus.call(`network.interface.${cfg.unnumbered}`, 'status');
			ubus.disconnect();
			if (!status?.up)
				return;
			let subnets = [];
			for (let addr in status['ipv4-address'] ?? [])
				push(subnets, `${addr.address}/${addr.mask}`);
			localip = ppp_select_ipaddr(subnets);
		}
		if (!localip) {
			proto.block_restart();
			return;
		}
	}

	let keepalive = cfg.keepalive || '5 1';
	let ka_parts = split('' + keepalive, /[, ]+/);
	let lcp_failure = ka_parts[0];
	let lcp_interval = (length(ka_parts) > 1) ? ka_parts[-1] : '5';
	let lcp_adaptive = !(shell_int(cfg.keepalive_adaptive || '1') < 1);

	if (shell_int(lcp_failure || '0') < 1)
		lcp_failure = null;

	let connect = cfg.connect;
	let disconnect = cfg.disconnect;

	let sourcefilter = (cfg.sourcefilter == '0');
	let delegate = (cfg.delegate != '0') ? null : '0';
	norelease = (norelease == '1') ? '1' : null;
	let peerdns = (cfg.peerdns != null && cfg.peerdns !== '') ? cfg.peerdns : null;

	let caps = '/etc/capabilities/pppd.json';
	let jail = null;
	let secrets = [];
	if (access('/sbin/ujail', 'x') && stat(caps)?.type == 'file' && ppp_user_exists('ppp')) {
		jail = [ '/sbin/ujail', '-t', '5', '-n', 'pppd', '-U', 'ppp', '-G', 'ppp', '-C', caps, '-c', '--' ];
		chown('/dev/ppp', 'ppp');
		for (let dir in [ '/var/run/pppd', '/var/run/pptp' ]) {
			mkdir(dir);
			chown(dir, 'ppp');
		}
		unlink('/tmp/resolv.conf.ppp');
		for (let arg in extra_args ?? [])
			if (stat(arg)?.type == 'char')
				chown(arg, 'ppp');
		for (let name in [ 'chap-secrets', 'pap-secrets' ]) {
			let data = (stat(`/etc/ppp/${name}`)?.type == 'file') ? readfile(`/etc/ppp/${name}`) : null;
			let copy = `/var/run/pppd/${iface}.${name}`;
			let used = length(filter(split(data ?? '', '\n'), l => match(l, /^[[:space:]]*[^#[:space:]]/)));
			if (used && ppp_install_file(copy, data, 'ppp'))
				push(secrets, name, copy);
		}
	}

	let uafile = null;
	if (cfg.username) {
		uafile = `/var/run/pppd/${iface}.creds`;
		mkdir('/var/run/pppd');
		ppp_install_file(uafile, `${cfg.username}\n${cfg.password ?? ''}\n`, jail ? 'ppp' : null);
	}

	let argv = [
		'/usr/sbin/pppd',
		'nodetach', 'ipparam', iface,
		'ifname', pppname,
	];

	if (localip)
		push(argv, `${localip}:`);

	if (lcp_failure) {
		push(argv, 'lcp-echo-interval', lcp_interval,
		     'lcp-echo-failure', lcp_failure);
		if (lcp_adaptive)
			push(argv, 'lcp-echo-adaptive');
	}

	if (ipv6)
		push(argv, '+ipv6');
	if (autoipv6)
		push(argv, 'set', `AUTOIPV6=${autoipv6}`);
	if (reqprefix)
		push(argv, 'set', `REQPREFIX=${reqprefix}`);
	if (norelease)
		push(argv, 'set', 'NORELEASE=1');
	if (cfg.ip6table)
		push(argv, 'set', `IP6TABLE=${cfg.ip6table}`);
	if (peerdns != null)
		push(argv, 'set', `PEERDNS=${peerdns}`);
	if (sourcefilter)
		push(argv, 'set', 'NOSOURCEFILTER=1');
	if (delegate)
		push(argv, 'set', `DELEGATE=${delegate}`);

	push(argv, 'nodefaultroute', 'usepeerdns');

	for (let arg in demand_args)
		push(argv, arg);
	if (persist)
		push(argv, persist);
	push(argv, 'maxfail', maxfail);

	if (cfg.holdoff)
		push(argv, 'holdoff', cfg.holdoff);
	if (uafile)
		push(argv, '+ua', uafile, 'net-init-script', '/lib/netifd/ppp-net-init');
	for (let arg in secrets)
		push(argv, arg);
	if (connect)
		push(argv, 'connect', connect);
	if (disconnect)
		push(argv, 'disconnect', disconnect);

	push(argv, 'ip-up-script', '/lib/netifd/ppp-up');
	if (ipv6)
		push(argv, 'ipv6-up-script', '/lib/netifd/ppp6-up');
	push(argv, 'ip-down-script', '/lib/netifd/ppp-down');
	if (ipv6)
		push(argv, 'ipv6-down-script', '/lib/netifd/ppp-down');

	if (mtu)
		push(argv, 'mtu', mtu, 'mru', mtu);

	for (let arg in extra_args ?? [])
		push(argv, arg);

	if (cfg.pppd_options) {
		let opts = split(cfg.pppd_options, /\s+/);
		for (let opt in opts)
			if (opt) push(argv, opt);
	}

	if (jail)
		argv = [ ...jail, ...argv ];

	proto.run_command(map(argv, v => '' + (v ?? '')));
}

function dhcpv6_clients_stopping(dev) {
	let stopping = {};
	let ubus = libubus.connect(null, 1);
	if (ubus) {
		for (let iface in ubus.call('network.interface', 'dump')?.interface ?? [])
			if (iface.proto == 'dhcpv6' && !iface.up && !iface.pending)
				stopping[iface.interface] = true;
		ubus.disconnect();
	}

	let clients = [];
	if (!length(stopping))
		return clients;

	for (let f in fsglob('/proc/[0-9]*/cmdline')) {
		let cmdline = readfile(f) ?? '';
		let argv = filter(split(cmdline, '\0'), a => length(a) > 0);
		if (length(argv) < 2 || !match(argv[0], /(^|\/)odhcp6c$/) || argv[-1] != dev)
			continue;

		for (let env in split(readfile(replace(f, /cmdline$/, 'environ')) ?? '', '\0')) {
			let m = match(env, /^INTERFACE=(.+)$/);
			if (m && stopping[m[1]])
				push(clients, [ f, cmdline ]);
		}
	}
	return clients;
}

function now_ms() {
	let t = clock(true);
	return t[0] * 1000 + t[1] / 1000000;
}

function ppp_generic_teardown(proto) {
	for (let name in [ 'creds', 'chap-secrets', 'pap-secrets' ])
		unlink(`/var/run/pppd/${proto.iface}.${name}`);

	let error = int(getenv('ERROR') ?? '5');
	let errorstring = ppp_exitcode_tostring(error);

	if (error == 2) {
		proto.error([errorstring]);
		proto.block_restart();
	} else if (error == 11 || error == 19) {
		proto.error([errorstring]);
		if (shell_int(shell_str(proto.config.authfail) || '0') > 0)
			proto.block_restart();
	} else if (error != 0) {
		proto.error([errorstring]);
	}

	let dev = proto.config.pppname || `${proto.proto}-${proto.iface}`;
	let clients = dhcpv6_clients_stopping(dev);
	let deadline = now_ms() + 2000;
	while (length(clients) && now_ms() < deadline) {
		sleep(50);
		clients = filter(clients, c => readfile(c[0]) == c[1]);
	}

	proto.kill_command();
}

if (have_pppd)
netifd.add_proto({
	name: "ppp",
	"no-device": true,
	available: true,
	lasterror: true,

	config: function(ctx) {
		let d = config_scalars(ctx.data);
		return {
			...ppp_generic_config(d),
			device: d.device,
		};
	},

	setup: function(proto) {
		let cfg = config_strings(proto.config);
		ppp_generic_setup(proto, cfg, cfg.device ? [cfg.device] : []);
	},

	teardown: function(proto) {
		ppp_generic_teardown(proto);
	},
});

if (have_pppd && length(fsglob('/usr/lib/pppd/*/pppoe.so'))) {
	netifd.add_proto({
		name: "pppoe",
		lasterror: true,

		config: function(ctx) {
			let d = config_scalars(ctx.data);
			return {
				...ppp_generic_config(d),
				ac: d.ac,
				service: d.service,
				ac_mac: d.ac_mac,
				host_uniq: d.host_uniq,
				padi_attempts: int_val(d.padi_attempts),
				padi_timeout: int_val(d.padi_timeout),
			};
		},

		setup: function(proto) {
			let cfg = config_strings(proto.config);

			system(['/sbin/modprobe', '-qa', 'slhc', 'ppp_generic', 'pppox', 'pppoe']);

			if (!cfg.mtu)
				cfg.mtu = '1492';

			let extra = ['plugin', 'pppoe.so'];

			if (cfg.ac)
				push(extra, 'rp_pppoe_ac', cfg.ac);
			if (cfg.service)
				push(extra, 'rp_pppoe_service', cfg.service);
			if (cfg.ac_mac)
				push(extra, 'pppoe-mac', cfg.ac_mac);
			if (cfg.host_uniq)
				push(extra, 'host-uniq', cfg.host_uniq);
			if (cfg.padi_attempts)
				push(extra, 'pppoe-padi-attempts', cfg.padi_attempts);
			if (cfg.padi_timeout)
				push(extra, 'pppoe-padi-timeout', cfg.padi_timeout);

			push(extra, `nic-${proto.device}`);

			ppp_generic_setup(proto, cfg, extra);
		},

		teardown: function(proto) {
			ppp_generic_teardown(proto);
		},
	});
}

if (have_pppd && length(fsglob('/usr/lib/pppd/*/pppoatm.so'))) {
	netifd.add_proto({
		name: "pppoa",
		"no-device": true,
		available: true,
		lasterror: true,

		config: function(ctx) {
			let d = config_scalars(ctx.data);
			return {
				...ppp_generic_config(d),
				atmdev: int_val(d.atmdev),
				vci: int_val(d.vci),
				vpi: int_val(d.vpi),
				encaps: d.encaps,
			};
		},

		setup: function(proto) {
			let cfg = config_strings(proto.config);

			system(['/sbin/modprobe', '-qa', 'slhc', 'ppp_generic', 'pppox', 'pppoatm']);

			let encaps;
			if (cfg.encaps == '1' || cfg.encaps == 'vc')
				encaps = 'vc-encaps';
			else
				encaps = 'llc-encaps';

			let atmdev = cfg.atmdev;
			let vpi = cfg.vpi || '8';
			let vci = cfg.vci || '35';

			let atm_path;
			if (atmdev)
				atm_path = `${atmdev}.${vpi}.${vci}`;
			else
				atm_path = `${vpi}.${vci}`;

			ppp_generic_setup(proto, cfg, [
				'plugin', 'pppoatm.so',
				atm_path,
				encaps,
			]);
		},

		teardown: function(proto) {
			ppp_generic_teardown(proto);
		},
	});
}

if (have_pppd && length(fsglob('/usr/lib/pppd/*/pptp.so'))) {
	netifd.add_proto({
		name: "pptp",
		"no-device": true,
		available: true,
		lasterror: true,

		config: function(ctx) {
			let d = config_scalars(ctx.data);
			return {
				...ppp_generic_config(d),
				server: d.server,
				interface: d.interface,
				nohostroute: bool(d.nohostroute),
			};
		},

		setup: function(proto) {
			let cfg = config_strings(proto.config);
			let iface = proto.iface;

			let server = cfg.server;
			let addrs = [];

			if (server) {
				let p = popen(`resolveip -4 -t 5 '${replace(server, "'", "'\\''")}'`, 'r');
				for (let ip in split(p?.read('all') ?? '', '\n'))
					if (ip)
						push(addrs, ip);
			}

			if (!length(addrs)) {
				warn(`pptp: ${iface}: could not resolve server address\n`);
				sleep(5000);
				proto.setup_failed();
				return;
			}

			if (cfg.nohostroute != '1')
				for (let ip in addrs)
					proto.add_host_dependency(ip, cfg.interface);

			system(['/sbin/modprobe', '-qa', 'slhc', 'ppp_generic', 'ppp_async', 'ppp_mppe', 'ip_gre', 'gre', 'pptp']);
			sleep(1000);

			ppp_generic_setup(proto, cfg, [
				'plugin', 'pptp.so',
				'pptp_server', server,
				'file', '/etc/ppp/options.pptp',
			]);
		},

		teardown: function(proto) {
			ppp_generic_teardown(proto);
		},
	});
}
