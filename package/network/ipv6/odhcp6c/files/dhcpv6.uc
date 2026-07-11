import { access, popen } from 'fs';
import { md5 } from 'digest';
import * as libubus from 'ubus';
import * as uci from 'uci';

function bool(v) {
	if (v == null) return null;
	let s = '' + v;
	if (s == '1' || s == 'true')
		return '1';
	if (s == '0' || s == 'false')
		return '0';
	return null;
}

function has(v) {
	return v != null && v !== '';
}

function word(v) {
	return (v == null) ? null : trim('' + v);
}

function shell_str(v) {
	if (type(v) == 'bool')
		return v ? '1' : '0';
	if (type(v) == 'double')
		return sprintf('%f', v);
	return (type(v) == 'int') ? '' + v : v;
}

function validate_hex(s) {
	return hexenc(hexdec(s, ' \t\r\n:-'));
}

function resolve_sigusr1() {
	let p = popen('kill -l SIGUSR1', 'r');
	return p ? +p.read('all') : null;
}

function default_duid(dev) {
	let duid = uci.cursor()?.get('network', '@globals[0]', 'dhcp_default_duid');
	if (duid) {
		duid = validate_hex(duid);
		if (!duid)
			warn(`dhcpv6: ${dev}: ignoring invalid dhcp_default_duid value\n`);
	}
	return duid;
}

const config_opts = {
	reqaddress: 'string',
	reqprefix: 'string',
	clientid: 'string',
	sendclientid: 'string',
	reqopts: 'string',
	defaultreqopts: 'string',
	noslaaconly: 'string',
	forceprefix: 'string',
	extendprefix: 'string',
	norelease: 'string',
	strict_rfc7550: 'bool',
	noserverunicast: 'string',
	noclientfqdn: 'string',
	noacceptreconfig: 'string',
	ip6prefix: 'array',
	iface_dslite: 'string',
	zone_dslite: 'string',
	encaplimit_dslite: 'string',
	mtu_dslite: 'int',
	iface_map: 'string',
	zone_map: 'string',
	encaplimit_map: 'string',
	iface_464xlat: 'string',
	zone_464xlat: 'string',
	zone: 'string',
	metric: 'int',
	ip6ifaceid: 'string',
	userclass: 'string',
	vendorclass: 'string',
	sendopts: 'array',
	delegate: 'bool',
	skpriority: 'int',
	soltimeout: 'int',
	fakeroutes: 'bool',
	sourcefilter: 'bool',
	keep_ra_dnslifetime: 'bool',
	ra_holdoff: 'int',
	verbose: 'int',
	dynamic: 'bool',
};

function config_val(kind, val) {
	if (kind == 'array') {
		if (type(val) == 'string')
			return filter(split(val, /[ \t]/), v => v != '');
		return (type(val) == 'array') ? val : null;
	}
	if (type(val) == 'array')
		return null;
	if (kind == 'bool')
		return bool(val);
	if (kind == 'int') {
		if (type(val) != 'string' ||
		    !match(val, /^[[:space:]]*[+-]?(0[xX][0-9a-fA-F]+|0[0-7]*|[1-9][0-9]*)$/s))
			return null;
		let n = int(val, 0);
		return (n >= -2147483648 && n <= 2147483647) ? '' + n : null;
	}
	return val;
}

if (access('/usr/sbin/odhcp6c', 'x'))
netifd.add_proto({
	name: "dhcpv6",
	"renew-handler": true,

	config: function(ctx) {
		let cfg = {};
		for (let opt, kind in config_opts)
			cfg[opt] = config_val(kind, ctx.data[opt]);
		return cfg;
	},

	setup: function(proto) {
		let cfg = {};
		for (let opt, val in proto.config)
			cfg[opt] = shell_str(val);
		let iface = proto.iface;
		let dev = proto.device;

		let argv = [
			'/usr/sbin/odhcp6c',
			'-s', '/lib/netifd/dhcpv6.script',
		];

		let reqaddress = word(cfg.reqaddress);
		if (reqaddress)
			push(argv, `-N${reqaddress}`);

		let reqprefix = word(cfg.reqprefix);
		if (!reqprefix || reqprefix == 'auto')
			reqprefix = '0';
		if (reqprefix != 'no') {
			let m = match(reqprefix, /:([0-9a-fA-F]{1,8})$/s);
			let iaid, hint;
			if (m) {
				iaid = m[1];
				hint = substr(reqprefix, 0, length(reqprefix) - length(iaid) - 1);
			} else {
				iaid = substr(md5(dev), 0, 8);
				hint = reqprefix;
				reqprefix = `${reqprefix}:${iaid}`;
			}

			let hnum = (substr(hint, 0, 1) == '/') ? substr(hint, 1) : hint;
			if (match(hnum, /^[0-9]+$/s) && int(hnum) <= 128) {
				if (substr(reqprefix, 0, 1) == '/')
					reqprefix = substr(reqprefix, 1);
			} else {
				let parts = split(hint, '/');
				let ok = (length(parts) <= 2 && length(iptoarr(parts[0])) == 16);
				if (ok && length(parts) > 1)
					ok = match(parts[1], /^[0-9]+$/s) && int(parts[1]) <= 128;
				if (!ok) {
					reqprefix = `0:${iaid}`;
					warn(`dhcpv6: ${dev}: ignoring invalid prefix hint\n`);
				}
			}

			push(argv, `-P${reqprefix}`);
		}

		let clientid;
		if (cfg.sendclientid == 'global') {
			clientid = default_duid(dev);
		} else if (cfg.sendclientid == 'hardware') {
			clientid = null;
		} else {
			clientid = cfg.clientid;
			if (clientid) {
				clientid = validate_hex(clientid);
				if (!clientid)
					warn(`dhcpv6: ${dev}: ignoring invalid clientid value\n`);
			}
			if (!clientid)
				clientid = default_duid(dev);
		}
		if (clientid)
			push(argv, `-c${clientid}`);

		if (cfg.defaultreqopts == '0')
			push(argv, '-R');

		if (cfg.noslaaconly == '1')              push(argv, '-S');
		if (cfg.forceprefix == '1')              push(argv, '-F');
		if (cfg.norelease == '1')                push(argv, '-k');
		if (cfg.strict_rfc7550 == '1')           push(argv, '--strict-rfc7550');
		if (cfg.noserverunicast == '1')          push(argv, '-U');
		if (cfg.noclientfqdn == '1')             push(argv, '-f');
		if (cfg.noacceptreconfig == '1')         push(argv, '-a');

		let ip6ifaceid = word(cfg.ip6ifaceid) || word(cfg.ifaceid);
		if (ip6ifaceid)
			push(argv, `-i${ip6ifaceid}`);

		let vendorclass = word(cfg.vendorclass);
		if (vendorclass)
			push(argv, `-V${vendorclass}`);
		let userclass = word(cfg.userclass);
		if (userclass)
			push(argv, `-u${userclass}`);

		if (cfg.keep_ra_dnslifetime == '1')
			push(argv, '-L');

		if (has(cfg.skpriority))
			push(argv, `-K${cfg.skpriority}`);

		if (has(cfg.ra_holdoff))
			push(argv, `-m${cfg.ra_holdoff}`);

		if (has(cfg.verbose))
			push(argv, `-l${cfg.verbose}`);

		let sendopts = cfg.sendopts;
		if (type(sendopts) == 'string')
			sendopts = split(sendopts, /[ \t]+/);
		for (let opt in sendopts ?? [])
			if (opt) push(argv, `-x${opt}`);

		let reqopts = [];

		let user_reqopts = cfg.reqopts;
		if (type(user_reqopts) == 'string')
			user_reqopts = split(user_reqopts, /\s+/);
		for (let opt in user_reqopts ?? [])
			if (opt) push(reqopts, opt);

		let ubus = libubus.connect();
		if (ubus) {
			let handlers = ubus.call('network', 'get_proto_handlers');
			if (handlers?.dslite)
				push(reqopts, '64');
			if (handlers?.map)
				push(reqopts, '94', '95', '96');
			ubus.disconnect();
		}

		for (let opt in reqopts)
			push(argv, `-r${opt}`);

		push(argv, `-t${has(cfg.soltimeout) ? cfg.soltimeout : '120'}`);

		push(argv, dev);

		let env = [`INTERFACE=${iface}`];

		let ip6prefix = cfg.ip6prefix;
		if (type(ip6prefix) == 'string')
			ip6prefix = split(ip6prefix, /[ \t]+/);
		let ip6prefixes = [];
		for (let prefix in ip6prefix ?? [])
			if (prefix)
				push(ip6prefixes, prefix);
		if (length(ip6prefixes))
			push(env, `USERPREFIX=${join(' ', ip6prefixes)}`);

		if (cfg.iface_dslite)
			push(env, `IFACE_DSLITE=${cfg.iface_dslite}`);
		if (has(cfg.mtu_dslite))
			push(env, `MTU_DSLITE=${cfg.mtu_dslite}`);
		if (cfg.zone_dslite)
			push(env, `ZONE_DSLITE=${cfg.zone_dslite}`);
		if (cfg.encaplimit_dslite)
			push(env, `ENCAPLIMIT_DSLITE=${cfg.encaplimit_dslite}`);

		if (cfg.iface_map)
			push(env, `IFACE_MAP=${cfg.iface_map}`);
		if (cfg.zone_map)
			push(env, `ZONE_MAP=${cfg.zone_map}`);
		if (cfg.encaplimit_map)
			push(env, `ENCAPLIMIT_MAP=${cfg.encaplimit_map}`);

		if (cfg.iface_464xlat)
			push(env, `IFACE_464XLAT=${cfg.iface_464xlat}`);
		if (cfg.zone_464xlat)
			push(env, `ZONE_464XLAT=${cfg.zone_464xlat}`);

		if (cfg.delegate == '0') {
			push(env, 'IFACE_DSLITE_DELEGATE=0');
			push(env, 'IFACE_MAP_DELEGATE=0');
			push(env, 'IFACE_464XLAT_DELEGATE=0');
		}

		if (cfg.zone)
			push(env, `ZONE=${cfg.zone}`);
		if (match(cfg.metric, /^[[:space:]]*[+-]?[0-9]+[[:space:]]*$/s) && int(cfg.metric) > 0)
			push(env, `METRIC=${cfg.metric}`);

		if (cfg.fakeroutes != '0')
			push(env, 'FAKE_ROUTES=1');
		if (cfg.sourcefilter == '0')
			push(env, 'NOSOURCEFILTER=1');
		if (cfg.extendprefix == '1')
			push(env, 'EXTENDPREFIX=1');

		if (cfg.dynamic == '0')
			push(env, 'DYNAMIC=0');
		else
			push(env, 'DYNAMIC=1');

		proto.run_command(map(argv, v => '' + (v ?? '')), env);
	},

	renew: function(proto) {
		let sig = resolve_sigusr1();
		if (sig > 0)
			proto.kill_command(sig);
	},

	teardown: function(proto) {
		proto.kill_command();
	},
});
