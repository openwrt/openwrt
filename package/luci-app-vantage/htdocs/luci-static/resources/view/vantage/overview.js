'use strict';
'require view';
'require rpc';
'require poll';
'require ui';
'require dom';
'require vantage.fmt as fmt';
'require vantage.wifi as wifi';
'require vantage.names as names';
'require vantage.model as model';
'require vantage.insight as insight';
'require vantage.series as series';
'require vantage.layout as layout';
'require vantage.wires as wires';
'require vantage.backdrop as backdrop';
'require vantage.kit as kit';
'require vantage.grid as grid';
'require vantage.hero as hero';
'require vantage.chart as chart';
'require vantage.clients as clients';
'require vantage.drawer as drawer';

/* Vantage dashboard (luci-app-vantage): a live, read-only overview of the
   device, its uplink, radios, SSIDs and stations. The only write is the
   station alias (uci vantage, own ACL). All DOM is built with E() and
   text nodes; no string is ever parsed as markup. */

var POLL_S = 5;
/* uplink traffic and CPU are sampled every FAST_S on their own: two
   small reads (/proc/stat, the uplink device's counters), where the full
   poll makes eight */
var FAST_S = 2;
/* Client rates every 2 s (#178; the Vantage theme's Appearance,
   data-vt-rates; 5 s unless picked): a lane of its own rates this
   router's Wi-Fi clients and the hosts alone on a port the kernel counts
   every FAST_S (refreshRates), by their counters alone: iwinfo assoclist
   (in rpcd, about 1.2 ms an interface on a four-core access point) and a
   port's status (netifd), RATES_MAX calls at most; and the traffic
   add-on where it reads faster than the poll asks: its plugin follows
   this pick, saved for every browser (takeTraffic, trafficCame). Not the
   other rates, whose sources read no faster: a switch chip's counters
   start programs (askSwitch), the collector reads an access point every
   10 s at most. After an answer that
   took over RATES_SLOW_MS the next waits ten times as long (slowWait),
   and the full poll rates them meanwhile */
var RATES_MAX = 16;
var RATES_SLOW_MS = 500;
/* Low-power router (#101; the Vantage theme's Appearance, data-vt-power):
   the live numbers as always, the slow parts (Wi-Fi state, the radios'
   iwinfo, client capabilities, temperatures, wired hosts) once every
   LOW_SLOW_MS, their last replies in between; nothing moves, and nothing
   stands still mid-move: no backdrop, no flow dots (applyPower) */
var LOW_SLOW_MS = 30 * 1000;
/* ... and after LOW_IDLE_MS without input (a page left open), the full
   poll every LOW_IDLE_POLL_MS and no fast lane, until the next input */
var LOW_IDLE_MS = 5 * 60 * 1000;
var LOW_IDLE_POLL_MS = 30 * 1000;
/* iwinfo info costs the router 15-22 ms an interface: asked again after
   IWINFO_MS, or at once when the interface's state moved (its radio up,
   down, pending or reconfigured in luci.vantage wireless; its channel,
   frequency, BSSID or SSID in hostapd's get_status, asked every poll).
   The noise floor, which moves, comes every poll from luci.vantage
   survey (1.5-2.5 ms a radio), its entry for the radio's channel */
var IWINFO_MS = 30 * 1000;
/* hostapd's get_clients gives what each station said when it joined (its
   capabilities, WPS name, MFP, WMM), up to a kilobyte a station: asked
   again when an interface's stations change, by the last poll's lists,
   else after HAPD_MS; in between, its last answer */
var HAPD_MS = 30 * 1000;
/* luci-rpc getHostHints reads the DHCP leases and the ARP table: asked
   again after HINTS_MS, and on each of the HINTS_HOT polls after a
   station or wired host first appears, since its lease follows its
   association by a moment; in between, its last reply */
var HINTS_MS = 30 * 1000;
var HINTS_HOT = 3;
/* a reverse DNS answer, a name or none, is asked again after this long
   (resolveMore): an address gets another name, or its first */
var RDNS_MS = 10 * 60 * 1000;
/* what Tab stops at (holdTab) */
var TAB_STOPS = 'a[href], button, input, select, textarea, summary, [tabindex]';
/* What moves: the status circle's ring and the Live beat (app.css) and the
   flow dots (hero.js) are native animations quantised to 20 steps a second
   (steps() timing): smooth, a compositor animation makes the browser draw a
   frame on every display refresh, sixty a second, however slow the motion,
   and stepping it from a script costs the page's thread a style
   recalculation at every step. The clock here moves the backdrop's canvas
   at its own rate (up to 30 frames a second), MOTION_MS apart otherwise,
   and the flow dots when STEP_DOTS is on. Under the Vantage theme its
   ticks go out as vantage:tick, so the theme's refresh dot moves on the
   same frames (menu-vantage.js) */
var MOTION_MS = 50;
/* the flow dots on the clock too, paused and stepped by script (false: native, quantised) */
var STEP_DOTS = false;
var MOTION_EVENT = 'vantage:tick';
var WINDOW_MS = 5 * 60 * 1000;        /* throughput history shown */
var HIST_MAX = 90;
var HIST_FAST = 160;                  /* five minutes at FAST_S, and some */
var GONE_KEEP_MS = 5 * 60 * 1000;     /* disconnected stations stay listed */
var COPIED_MS = 2000;                 /* a Copy button reads "Copied" this long */
var PORT_HOSTS = 12;                  /* wired hosts a port's drawer lists; the Clients list has them all */
var NETS_SHOWN = 16;                  /* networks the device's details list, and addresses its node opens to */
var TALKERS = 3;                      /* top talkers the tile keeps room for */
var TALKERS_MAX = 10;                 /* and shows at most, where the layout makes it taller (fitTalkers) */
var SWITCH_MS = 30 * 1000;            /* LuCI runs swconfig for each switch's link state: at most this often */
/* how long a poll waits for the paired access points' report (the add-on's
   collector) before it goes on without this call's answer: under POLL_S,
   so a collector that does not answer costs no poll, and far above what
   an answer from its memory takes */
var COLLECTOR_WAIT_MS = 4 * 1000;
/* where no collector answers at all (the add-on installed and nothing
   paired: no such object), it is asked again only this often */
var COLLECTOR_RETRY_MS = 60 * 1000;
/* how long a poll waits for a switch chip's own counters (askSwitch):
   the plugin reads no port after its first second */
var SWITCH_WAIT_MS = 2 * 1000;
/* answers of a swconfig switch in a row, on a page that has had no
   counter, that bring none of any port: the page asks no more after
   them (a switch whose driver gives none, whatever the plugin makes of
   its reason). A DSA switch's answers are not counted: the first one
   decides there, as before (#156) */
var SWITCH_DRY = 6;
/* how long the line counted by its switch port's chip keeps the last
   rate measured there while polls bring no new one (another call was
   reading the chip, a counter went back), and its port while they bring
   no switch map: three polls and a little, by the browser's clock */
var CHIP_HOLD_MS = 20 * 1000;
/* After a slow answer (slowWait) the next call waits ten times as long as
   that one took, SLOW_WAIT_MAX_MS at most. A call measured over
   REQUEST_MAX_MS (LuCI gives a request up after 20 s) was out while the
   computer slept or the tab was frozen: it says nothing of the router
   and makes no wait */
var REQUEST_MAX_MS = 30 * 1000;
var SLOW_WAIT_MAX_MS = 4 * 60 * 1000;
/* LuCI's WireGuard status (luci.wireguard getWgInstances) has the router
   run `wg show all dump` and, for each peer whose endpoint is configured
   by name, look that name up: inside rpcd, which answers nothing else
   meanwhile. So after an answer that took longer than WG_SLOW_MS (or no
   answer after as long) it is asked again only after ten times that,
   SLOW_WAIT_MAX_MS at most: a resolver that does not answer cannot keep
   the router busy for this tile. WG_RETRY_MS when the object went away
   under an open page */
var WG_WAIT_MS = 2000;
var WG_SLOW_MS = 1000;
var WG_RETRY_MS = 60 * 1000;
/* the answers that say the call is not there for this login: no such
   object (the package is not installed) or method, or access denied */
var WG_ABSENT = /ubus code [346]\b|error -3200[02]\b/;
var WG_PEERS = 5;                     /* peers a tunnel lists before "+n more" */
/* LuCI's UPnP status (luci.upnp get_status) has the router read the
   maps' lease file, run `nft` and, through a shell, `iptables` to list
   them, and then read the host hints: the first two inside rpcd, which
   answers nothing else meanwhile. A map changes when a client asks for
   one, not by the second, and its time left runs on in the browser:
   asked with the slow poll every UPNP_MS after a good read, and after
   an answer that took over UPNP_SLOW_MS ten times as late (slowWait) */
var UPNP_MS = 30 * 1000;
var UPNP_SLOW_MS = 1000;
var UPNP_ROWS = 6;                    /* maps the tile lists before "+n more" */
/* how long a poll waits for it (askUpnp), as for a switch chip's
   counters: a slow answer holds up no poll, and is shown as it comes in */
var UPNP_WAIT_MS = 2 * 1000;
/* Provider tiles (#129): tiles another package fills with data, never
   with markup or script. A provider is the ubus object vantage.tile.<id>
   (id: a-z, 1-7 letters) of that package, with one method, status, which
   takes nothing and answers what model.tile reads. No group of the
   dashboard grants it: the provider's package ships an rpcd ACL group of
   its own, and a login has the tile only where that group gives it the
   call by name. Which ones it has, the page reads once from rpcd: the
   session's own ACL (askTiles). A provider is asked with the slow part
   of the poll, in a request of its own, and the poll waits for it
   TILE_WAIT_MS at most; an answer that took over TILE_SLOW_MS makes the
   next wait ten times as long (slowWait), as LuCI's WireGuard status
   does: a provider answers inside rpcd, which answers nothing else
   meanwhile */
var TILE_OBJ = /^vantage\.tile\.[a-z]{1,7}$/;
var TILE_WAIT_MS = 2 * 1000;
var TILE_SLOW_MS = 500;
/* a provider gone under an open page is asked once a minute; its last
   answer stands that long after a call that failed */
var TILE_RETRY_MS = 60 * 1000;
var STORE_KEY = 'vantage.hist.v1';
var VERSION = '1.4.1';                /* this package's, as its Makefile has it (tests/version.test.js) */
var SVGNS = 'http://www.w3.org/2000/svg';
var HOSTAPD_OBJ = /^[A-Za-z0-9_.-]{1,64}$/;

/* An expect default would turn a missing list into an answered empty one. */
function listField(key) {
	return function(v) { return record(v) && Array.isArray(v[key]) ? v[key] : null; };
}

var callBoard = rpc.declare({ object: 'system', method: 'board' });
var callInfo = rpc.declare({ object: 'system', method: 'info' });
var callRead = rpc.declare({ object: 'file', method: 'read', params: [ 'path' ], expect: { data: '' } });
var callIfDump = rpc.declare({ object: 'network.interface', method: 'dump', reject: true, filter: listField('interface') });
var callDevs = rpc.declare({ object: 'network.device', method: 'status', reject: true });
var callDev = rpc.declare({ object: 'network.device', method: 'status', params: [ 'name' ], expect: { '': {} } });
/* luci.vantage is the app's own rpcd ucode plugin: network.wireless status
   without keys or RADIUS secrets, and the validated alias write */
var callWifi = rpc.declare({ object: 'luci.vantage', method: 'wireless', reject: true });
var callThermal = rpc.declare({ object: 'luci.vantage', method: 'thermal', reject: true, filter: listField('zones') });
/* the crashes the kernel kept in pstore (kind, reason, function, never
   the log): asked once a page, as they cannot change during one uptime */
var callCrash = rpc.declare({ object: 'luci.vantage', method: 'crash', reject: true });
/* { hosts, crowded, switches, neighbours }: crowded when a bridge holds
   too many entries to list; switches, the swconfig switch ports behind a
   port; neighbours, the hosts on a network without a bridge (#178) */
var callWired = rpc.declare({ object: 'luci.vantage', method: 'wired', reject: true });
/* the route the kernel takes to the internet: which one it kept of two
   with one metric; { routes: null } when it could not be asked */
var callRoutes = rpc.declare({ object: 'luci.vantage', method: 'routes', expect: { '': {} } });
/* the paired access points as the collector service last read them;
   fails when none is paired (no object) or the ACL lacks it. In a request
   of its own (nobatch): LuCI sends the calls of one moment as one request
   and answers them together, so a collector that does not answer would
   hold back every other reply of the poll */
var callCollector = rpc.declare({ object: 'vantage.collector', method: 'report', expect: { '': {} }, nobatch: true });
/* luci-app-vantage-traffic's plugin (experimental, #110): the bytes from
   and to each host as this router's connection tracking counts them, by
   MAC, one read shared by every caller. No group of the dashboard grants
   it: the package's own does, so only a login that holds that one asks
   (canTraffic, looked up once a page). It takes no argument. In a request
   of its own (nobatch), never waited for (takeTraffic): rpcd runs the
   plugin as a process, and a read of a large table takes it a second or
   two. A failed call rejects (reject), so that one that says the plugin
   is not there (WG_ABSENT) is told from its empty answer ({}: no read
   yet); then it is asked again only TRAFFIC_RETRY_MS later */
var callTraffic = rpc.declare({ object: 'luci.vantage.traffic', method: 'hosts', expect: { '': {} }, reject: true, nobatch: true });
var TRAFFIC_RETRY_MS = 60 * 1000;
/* the byte counters a DSA switch chip keeps for its ports, which count
   what it forwards from port to port too (#156): the app's executable
   rpcd plugin, which runs ethtool once a port in a process of its own.
   It takes no argument. In a request of its own (nobatch), so that its
   runs hold back no other reply of the poll; a failed call is rejected,
   so that no object is told from an answer */
var callSwitchCounters = rpc.declare({ object: 'luci.vantage.ports', method: 'counters', expect: { '': {} }, reject: true, nobatch: true });
/* LuCI's own (luci-proto-wireguard's rpcd plugin, its status page's
   call): every WireGuard interface with its peers, without private or
   preshared keys; it takes no argument and writes nothing. No group of
   the dashboard grants it: LuCI's group for it does, so only a login
   that holds that one is answered (askWireguard). A failed call is
   rejected: {} would read as no tunnels */
var callWireguard = rpc.declare({ object: 'luci.wireguard', method: 'getWgInstances', expect: { '': {} }, reject: true, nobatch: true });
/* LuCI's own (luci-app-upnp's rpcd plugin, its status page's call): the
   port maps clients made through UPnP IGD and PCP/NAT-PMP; it takes no
   argument and writes nothing (delete_rule, which removes one, is not
   declared). No group of the dashboard grants it: the package's own
   group does, so only a login that holds that one asks (askUpnp). In a
   request of its own (nobatch): the plugin runs nft inside rpcd, and a
   slow answer would hold back every other reply of the poll. A failed
   call is rejected: {} would read as no maps */
var callUpnp = rpc.declare({ object: 'luci.upnp', method: 'get_status', expect: { '': {} }, reject: true, nobatch: true });
/* LuCI's own (its switch page's): link and speed of a switch's ports, in
   result. The whole reply, and a failed call rejected: a default [] would
   read as every port down */
var callSwitchPorts = rpc.declare({ object: 'luci', method: 'getSwconfigPortState', params: [ 'switch' ], expect: { '': {} }, reject: true });
var callHints = rpc.declare({ object: 'luci-rpc', method: 'getHostHints', reject: true });
var callIwInfo = rpc.declare({ object: 'iwinfo', method: 'info', params: [ 'device' ], expect: { '': {} } });
var callAssoc = rpc.declare({ object: 'iwinfo', method: 'assoclist', params: [ 'device' ], reject: true, filter: listField('results') });
/* the channels' survey: the noise floor of the radio's own (model.js
   surveyNoise); null when the call fails. The plugin's, read through
   nl80211, not iwinfo's: rpcd's iwinfo survey crashes rpcd on every
   iwinfo backend but nl80211's (MediaTek's mtwifi in the mt798x builds,
   #124) */
var callSurvey = rpc.declare({ object: 'luci.vantage', method: 'survey', params: [ 'device' ], expect: { results: [] } });
/* the byte and packet counters of the stations named, by MAC, where
   iwinfo has none: the plugin's, one GET_STATION a station, for the
   interfaces of Qualcomm's qcawificfg80211 radios only (stationCounters) */
var callStations = rpc.declare({ object: 'luci.vantage', method: 'stations', params: [ 'device', 'macs' ], expect: { stations: {} } });
/* reject: a ubus status in the reply (not found, permission denied) is
   an error to read (resolveMore), not an answer without names */
var callRrdns = rpc.declare({ object: 'network.rrdns', method: 'lookup', params: [ 'addrs', 'timeout', 'limit' ], expect: { '': {} }, reject: true });
var callMdns = rpc.declare({ object: 'umdns', method: 'hosts' });
var callUciGet = rpc.declare({ object: 'uci', method: 'get', params: [ 'config' ], expect: { values: {} } });
var callSetAlias = rpc.declare({ object: 'luci.vantage', method: 'set_alias', params: [ 'mac', 'name', 'icon' ] });
/* a port's name (#196), stored as a station's is: checked and written by the plugin */
var callSetPort = rpc.declare({ object: 'luci.vantage', method: 'set_port', params: [ 'device', 'name', 'icon' ] });
var callSetQuiet = rpc.declare({ object: 'luci.vantage', method: 'set_quiet', params: [ 'mac', 'quiet' ] });
var callAccess = rpc.declare({ object: 'session', method: 'access', params: [ 'scope', 'object', 'function' ], expect: { access: false } });
/* the session's own ACL as rpcd keeps it: session access without an
   object and a function answers all of it, { scope: { object: [ method ]
   } } (the call LuCI's dispatcher makes for every request). Read once a
   page (again only after a read that failed), for the providers this
   login may ask (tileIds), and for nothing else */
var callAcls = rpc.declare({ object: 'session', method: 'access', expect: { '': {} } });

/* ubus / libubox serializes an empty table ({}) as [] inside a reply (#265),
   and omits the payload altogether for an empty top-level reply (result: [0]),
   which LuCI resolves to 0 (reject: true turns every non-zero ubus status
   into a rejection, so only an OK empty reply reaches here, #271). */
function record(v) { return v && typeof v === 'object' && !Array.isArray(v); }
function table(v) { return record(v) ? v : (Array.isArray(v) && !v.length ? {} : null); }
function rpcTable(v) { return v === 0 || v === undefined ? {} : table(v); }

var hostapdCalls = {};
function hostapd(ifname, method) {
	var obj = 'hostapd.' + ifname, key = obj + ' ' + method;
	if (!HOSTAPD_OBJ.test(obj)) return Promise.resolve(null);
	if (!hostapdCalls[key]) hostapdCalls[key] = rpc.declare({ object: obj, method: method, reject: true });
	return hostapdCalls[key]().then(function(v) {
		if (!record(v)) return null;
		if (method !== 'get_clients') return v;
		var cl = table(v.clients);
		return cl ? Object.assign({}, v, { clients: cl }) : null;
	}, function(e) {
		/* A driver without this method need not be asked every five seconds. */
		return method === 'get_clients' && WG_ABSENT.test(String(e && e.message)) ? { clients: {} } : null;
	});
}

/* Qualcomm's qcawificfg80211 (QSDK firmware such as QWRT) answers no
   station dump, so iwinfo's assoclist gives each of its stations 0
   bytes. Where every station of an interface reads so, the plugin asks
   the driver for each one (luci.vantage stations, which answers for that
   driver's interfaces only) and its counters stand in for iwinfo's. Its
   byte counters are 32 bits wide: one that goes back, wrapped or after
   the station joined again, starts that station's rate over
   (model.rates). Any other list, or no answer, stays as iwinfo gave it.
   Each station given the driver's counters says so (counters: 'driver',
   the client's bytesFrom): a station whose counters come from iwinfo one
   poll and from the driver the next (the call failed, or left it out)
   starts its rate over too, rather than rating the driver's bytes
   against iwinfo's 0. Its bytes only as a pair: a station the driver
   answers for without both (its packets alone, bytes one way) has no
   byte sample that poll (counters: 'none'), so no rate and no totals:
   iwinfo's 0 are not its traffic, nor a base for the bytes it has next */
function stationCounters(ifname, list) {
	var none = function(s) { return !!s && typeof s === 'object' && !(+(s.rx && s.rx.bytes) > 0) && !(+(s.tx && s.tx.bytes) > 0); };
	if (!Array.isArray(list) || !list.length || !list.every(none)) return Promise.resolve(list);
	var macs = list.map(function(s) { return names.normMac(s.mac); }).filter(function(m) { return !!m; });
	if (!macs.length) return Promise.resolve(list);
	return L.resolveDefault(callStations(ifname, macs), null).then(function(got) {
		if (!got || typeof got !== 'object' || Array.isArray(got)) return list;
		var count = function(v) { return typeof v === 'number' && isFinite(v) && v >= 0; };
		var dir = function(own, bytes, packets) {
			var o = Object.assign({}, own && typeof own === 'object' ? own : {});
			if (count(bytes)) o.bytes = bytes;
			if (count(packets)) o.packets = packets;
			return o;
		};
		return list.map(function(s) {
			var mac = names.normMac(s.mac), c = mac && Object.prototype.hasOwnProperty.call(got, mac) ? got[mac] : null;
			if (!c || typeof c !== 'object') return s;
			var bytes = count(c.rx_bytes) && count(c.tx_bytes);
			return Object.assign({}, s, { rx: dir(s.rx, bytes ? c.rx_bytes : null, c.rx_packets), tx: dir(s.tx, bytes ? c.tx_bytes : null, c.tx_packets), counters: bytes ? 'driver' : 'none' });
		});
	});
}

/* A provider's status call: its object made from an id of the session's
   ACL (tileIds) and checked again (TILE_OBJ.test(obj)), its one method, no
   parameters. A request of its own (nobatch): LuCI answers the calls of
   one request together, and a slow provider would hold back every other
   reply of the poll. A failed call is rejected: {} would be an answer */
var tileCalls = {};
function tileCall(id) {
	var obj = 'vantage.tile.' + id;
	if (!TILE_OBJ.test(obj)) return Promise.reject(new Error('not a provider'));
	if (!tileCalls[obj]) tileCalls[obj] = rpc.declare({ object: obj, method: 'status', expect: { '': {} }, reject: true, nobatch: true });
	return tileCalls[obj]();
}

/* The providers a session's ACL (session access without an object)
   lets it ask: the objects of its ubus part named vantage.tile.<id>
   exactly, granted status by name (an object glob names no provider), in
   id order. Nothing else of the answer is read */
function tileIds(acl) {
	var ubus = acl && typeof acl === 'object' && !Array.isArray(acl) ? acl.ubus : null, out = [];
	if (!ubus || typeof ubus !== 'object' || Array.isArray(ubus)) return out;
	Object.keys(ubus).forEach(function(obj) {
		if (TILE_OBJ.test(obj) && Array.isArray(ubus[obj]) && ubus[obj].indexOf('status') >= 0) out.push(obj.slice(13));
	});
	return out.sort();
}

/* Those of them this page asks, layout.EXTRA_MAX at most: the ones picked
   under Customize (#308), or before a pick the first by id. A pick only
   narrows what the ACL names */
function tilesPicked(ids, pick) {
	return (pick ? ids.filter(function(id) { return pick.indexOf(id) >= 0; }) : ids).slice(0, layout.EXTRA_MAX);
}

/* the wait after a call that took `took` ms, where over `slow` ms is
   slow: ten times as long, SLOW_WAIT_MAX_MS at most; none for one
   measured longer than a request can take (REQUEST_MAX_MS) */
function slowWait(took, slow) {
	return took > slow && took <= REQUEST_MAX_MS ? Math.min(10 * took, SLOW_WAIT_MAX_MS) : 0;
}

/* versioned as LuCI versions its scripts (LuCI's version and the time
   packages last changed, from its script tag): kept by the browser until
   a package changes, so the new view never meets a cached app.css */

var cssPromise = null;
function loadCss() {
	if (cssPromise) return cssPromise;
	cssPromise = fetch(L.resource('vantage/app.css') + '?v=' + L.env.resource_version).then(function(r) { return r.ok ? r.text() : ''; }).then(function(text) {
		if (!text || !('adoptedStyleSheets' in document) || typeof CSSStyleSheet !== 'function') return;
		var sheet = new CSSStyleSheet();
		sheet.replaceSync(text);
		document.adoptedStyleSheets = document.adoptedStyleSheets.concat([ sheet ]);
		/* the Vantage theme's Text size scales the sheet's window widths (its text.js) */
		if (window.vantageText) window.vantageText.adopt(sheet);
	}).catch(function() {});
	return cssPromise;
}

/* a paused animation dt ms on. The time is kept here (x.at), never read
   back: reading a CSS animation's currentTime makes the browser bring
   the style up to date first, once per animation. An endless one is kept
   within one iteration (the same phase, so the numbers never grow) */
function stepAnim(x, dt) {
	var t = (x.at || 0) + dt;
	if (x.dur > 0 && t >= x.dur) t -= Math.floor(t / x.dur) * x.dur;
	x.at = t;
	x.a.currentTime = t;
}

/* Shared helpers from vantage.kit */
var CHECK_ICONS = kit.CHECK_ICONS;
var unitPx = kit.unitPx;
var reducedMotion = kit.reducedMotion;
var vantageTheme = kit.vantageTheme;
var icon = kit.icon;
var sparkline = kit.sparkline;
var fillBar = kit.fillBar;
var txt = kit.txt;
var setClass = kit.setClass;
var setTitle = kit.setTitle;
var lineAddr = kit.lineAddr;
var lineKey = kit.lineKey;
var histMax = kit.histMax;
var patch = kit.patch;
var setW = kit.setW;
var avatar = kit.avatar;
var bandBadge = kit.bandBadge;
var pill = kit.pill;
var rateLine = kit.rateLine;
var kv = kit.kv;
var tileHead = kit.tileHead;
var rateCeil = kit.rateCeil;
var bitsLabel = kit.bitsLabel;
var readFolds = kit.readFolds;
var readSorts = kit.readSorts;
var readLayouts = kit.readLayouts;
var readChartStyle = kit.readChartStyle;
var readPathForm = kit.readPathForm;
var readProviders = kit.readProviders;
var BACKDROP_KEY = kit.BACKDROP_KEY;
var readBackdrop = kit.readBackdrop;
var lowPower = kit.lowPower;
var movesUnfocused = kit.movesUnfocused;
var speedUnits = kit.speedUnits;
var fastRates = kit.fastRates;

/* LuCI's menu tree (loaded with the view): a link to a page this device
   lacks (Mount Points without block-mount) would only reach a 404. LuCI
   keeps such pages in the tree with satisfied false and hides them, as
   ui.menu.getChildren does; so every step of the path must be satisfied */
var menuTree = null;
function hasPage(page) {
	if (!menuTree) return true;
	var n = menuTree;
	for (var i = 0; n && i < page.length; i++) {
		n = n.children ? n.children[page[i]] : null;
		if (n && !n.satisfied) return false;
	}
	return !!n;
}

function pageLink(page, label) {
	if (!hasPage(page)) return '';
	return E('a', { 'class': 'vt-link', 'href': L.url.apply(L, page) }, [ E('span', {}, [ label ]), icon('chevron') ]);
}

/* A provider tile's page (model.tile: its menu path, checked steps) where
   this login's menu has it: LuCI's title of it, translated as LuCI's
   menu translates it, to name the link with; null where the menu lacks
   it, does not let this login in or was not loaded */
function menuPage(page) {
	var n = menuTree;
	for (var i = 0; n && i < page.length; i++) {
		n = n.children && Object.prototype.hasOwnProperty.call(n.children, page[i]) ? n.children[page[i]] : null;
		if (n && !n.satisfied) return null;
	}
	return n && n !== menuTree && typeof n.title === 'string' && n.title ? _(n.title) : null;
}

/* A provider tile's value as the dashboard writes it (model.tile's
   units): a number in the dashboard's own formats, a counter as its rate
   (perSec: of the counter's unit, or null before two answers), a text as
   it came */
function tileNum(v) { return Math.abs(v) >= 100 || v % 1 === 0 ? fmt.count(v) : (v < 0 ? '−' : '') + String(+Math.abs(v).toPrecision(3)); }
function tileValue(x, perSec) {
	if (x.text != null) return x.text;
	if (x.rate) return perSec == null ? fmt.DASH : x.unit === 'B' ? fmt.bits(perSec * 8) : _('%s/s').format(tileNum(perSec));
	var v = x.value;
	switch (x.unit) {
	case '%': return fmt.pct(v, Math.abs(v) < 10 && v % 1 ? 1 : 0);
	case 'ms': return _('%s ms').format(tileNum(v));
	case 's': return fmt.duration(v);
	/* the forms of fmt.dbm and fmt.mhz, with 0 a value and a fraction cut
	   to three digits: these are another package's numbers */
	case 'dBm': return tileNum(v) + ' ' + _('dBm');
	case 'dB': return _('%s dB').format(tileNum(v));
	case 'MHz': return _('%s MHz').format(tileNum(v));
	case 'B': return fmt.bytes(v);
	case 'bit/s': return fmt.bits(v);
	}
	return tileNum(v);
}
/* the page's values of an item (trend) as a bare line between their
   lowest and their highest: a provider's numbers may all be below zero
   (a level in dBm), where a sparkline's scale starts at 0. One that
   holds still: a line across the middle */
function tileTrend(hist) {
	var lo = Infinity, hi = -Infinity;
	hist.forEach(function(p) { lo = Math.min(lo, p[1]); hi = Math.max(hi, p[1]); });
	var span = hi - lo;
	return sparkline(hist.map(function(p) { return [ p[0], span > 0 ? p[1] - lo : 1 ]; }), [ 1 ], span > 0 ? span : 2, 'vt-spark-ext', { quiet: true, bare: true });
}
/* value of max as a thin bar, in the level's colours */
function tileMeter(x) {
	var f = E('span', { 'class': 'vt-bar-fill' + (x.level === 'err' ? ' vt-bg-err' : x.level === 'warn' ? ' vt-bg-warn' : '') });
	setW(f, x.value / x.max * 100);
	return E('span', { 'class': 'vt-bar vt-ext-bar' }, [ f ]);
}
/* a list item (model.tile's rows, #188): its label over its rows, each
   row's first text over the others, all as they came; "+n more" for the
   rows it does not show */
function tileList(x) {
	return E('div', { 'class': 'vt-ext-item vt-ext-list' }, [
		E('span', { 'class': 'vt-label' }, [ _(x.label) ]),
		E('ul', { 'class': 'vt-ext-rows' }, x.rows.map(function(r) {
			return E('li', { 'class': 'vt-ext-row' }, r.map(function(s, i) { return E('span', { 'class': (i ? 'vt-ext-row-sub' : 'vt-ext-row-main') + ' vt-sens' }, [ s ]); }));
		})),
		x.more ? E('span', { 'class': 'vt-hint' }, [ _('+%d more').format(x.more) ]) : ''
	]);
}

/* LuCI's own landing pages: luci-mod-dashboard's, where the app's menu.d
   file moves it, and Status -> Overview */
var LUCI_DASHBOARD = [ 'admin', 'status', 'dashboard' ];
var LUCI_OVERVIEW = [ 'admin', 'status', 'overview' ];
/* luci-proto-wireguard's status page */
var LUCI_WIREGUARD = [ 'admin', 'status', 'wireguard' ];
/* luci-app-upnp's page: the maps, and the service's settings */
var LUCI_UPNP = [ 'admin', 'services', 'upnp' ];
/* Is that page in this login's menu (tree: ui.menu.load()'s), each step
   satisfied? The firewall overview looks for the same entry to say that
   UPnP is installed. Satisfied, LuCI lets this login open it: its menu.d
   entry asks for the package's ACL group, the one that grants luci.upnp
   get_status, and for its config */
function upnpPage(tree) {
	var n = tree;
	for (var i = 0; n && i < LUCI_UPNP.length; i++) {
		n = n.children && Object.prototype.hasOwnProperty.call(n.children, LUCI_UPNP[i]) ? n.children[LUCI_UPNP[i]] : null;
		if (n && !n.satisfied) return false;
	}
	return !!n;
}

/* Is luci-theme-vantage installed? A HEAD for its menu script, a static
   file from the server this view came from: no ACL, nothing new on the
   device. The menu.d depends can't tell: LuCI caches the menu tree and a
   theme switch doesn't renew it. Anything but a script (a 404, an error
   page, no answer) reads as not installed, which keeps the dashboard */
function themeInstalled() {
	return fetch(L.resource('menu-vantage.js'), { method: 'HEAD', cache: 'no-store' }).then(function(r) {
		return r.ok && /javascript/i.test(r.headers.get('Content-Type') || '');
	}).catch(function() { return false; });
}

/* the history belongs to one login: the next one in this tab starts empty,
   under any theme. Vantage's login page also deletes it (login.js). */
function storeOwner() {
	return String(L.env.sessionid || '').slice(-8);
}

function readStore() {
	try {
		var v = JSON.parse(window.sessionStorage.getItem(STORE_KEY) || 'null');
		return v && (v.sid || '') === storeOwner() ? v : null;
	} catch (e) { return null; }
}

/* the last CPU reading, { pct, cores, t } (t: when, by this browser's
   clock), kept in this browser for every tab of this router (the
   storage is the router's origin's), at most every CPU_SAVE_MS: shown
   for CPU_HOLD_MS while the dashboard's first measurement runs (#101),
   instead of a dash. heldCpu: null when it is malformed or older */
var CPU_KEY = 'vantage.cpu.v1';
var CPU_HOLD_MS = 10 * 60 * 1000;
var CPU_SAVE_MS = 10 * 1000;
/* the first reading takes two samples a second apart (model.cpuUsage):
   the second is asked this long after the first, not at the lane's
   next tick */
var CPU_FIRST_MS = 1100;
function readCpu() {
	try { return JSON.parse(window.localStorage.getItem(CPU_KEY) || 'null'); } catch (e) { return null; }
}
function writeCpu(v) {
	try { window.localStorage.setItem(CPU_KEY, JSON.stringify(v)); } catch (e) {}
}
function heldCpu(v, now) {
	var pct = function(x) { return typeof x === 'number' && isFinite(x) && x >= 0 && x <= 100; };
	if (!v || typeof v !== 'object' || !pct(v.pct) || !Array.isArray(v.cores) || v.cores.length > 256 ||
	    !v.cores.every(function(c) { return c === null || pct(c); }) || typeof v.t !== 'number' || !(now - v.t >= 0 && now - v.t < CPU_HOLD_MS)) return null;
	return { pct: v.pct, cores: v.cores.slice(), t: v.t };
}

function writeStore(v) {
	try { window.sessionStorage.setItem(STORE_KEY, JSON.stringify(v)); } catch (e) {}
}
/* the history is read only by the next page load (readStore), and is
   tens of KB of JSON: written at the first answered poll, then at most
   this often, and when the page is hidden or left (saveStore) */
var STORE_SAVE_MS = 30 * 1000;

/* "What's new", once after an upgrade: this browser keeps the dashboard's
   version as it last saw it (localStorage; a version number is nothing
   private). A first visit keeps it and shows nothing. A later one that
   finds another version kept shows one line above the head, "Vantage
   1.1.0: what's new", at every load until it is closed or its link is
   followed; either keeps this version. Nothing is asked of anyone for
   it: the link is a constant, to the changelog as tagged for this
   version, where its section is the first (the heading's own anchor has
   the release date in it). It is written out, as no URL is put together
   from parts here (check_dom_sinks.js), and so is bumped with VERSION:
   tests/view.test.js holds the two together. A version is two to four
   dotted numbers, this one and the kept one alike: anything else kept
   counts as nothing kept, and with a VERSION of another form there is
   no line. */
var NEWS_URL = 'https://github.com/anothaDev/luci-theme-vantage/blob/v1.4.1/CHANGELOG.md';
var SEEN_KEY = 'vantage.seen.v1';
var VERSION_FORM = /^\d{1,4}(\.\d{1,4}){1,3}$/;

function readSeen() {
	var v = null;
	try { v = window.localStorage.getItem(SEEN_KEY); } catch (e) { v = null; }
	return typeof v === 'string' && VERSION_FORM.test(v) ? v : null;
}

function writeSeen(v) {
	try { window.localStorage.setItem(SEEN_KEY, v); } catch (e) {}
}

/* is the line due? A first visit, or a browser that keeps nothing (no
   storage: it would be a first visit every time), only notes the version */
function newsDue() {
	if (!VERSION_FORM.test(VERSION)) return false;
	var seen = readSeen();
	if (seen === null) writeSeen(VERSION);
	return seen !== null && seen !== VERSION;
}

/* whose a station's byte counters are, and where they were read: the
   client lane's samples and rates go by it (refreshRates, overRates), so
   a rate is never of two associations (a station that went to another
   interface) nor of iwinfo's bytes against the driver's (stationCounters) */
function counterId(from, ifname) {
	return (from || 'iwinfo') + ' ' + ifname;
}

/* Search: under the Vantage theme its command palette (Ctrl+K or "/")
   also finds what the dashboard knows, while this page is open. The
   palette sends SEARCH_EVENT on window when it opens and each time its
   query changes, detail { query, add }; the dashboard hands add(), there
   and then, what fits the query (searchEntries), at most SEARCH_MAX a
   kind:
     kind    'client', 'radio', 'ssid' or 'interface': the header it goes under
     title   its name, matched as a page's title is
     detail  the row's second text (an address, a channel)
     words   what else finds it and is never shown (a MAC)
     run     a function: what a click on it does here
   The palette ranks and draws them, as text, and drops what is not of
   this form (menu-vantage.js, PALETTE_EVENT). Under another theme no one
   asks. */
var SEARCH_EVENT = 'vantage:palette';
var SEARCH_MAX = 8;

/* May the palette find it? Its own two rules, loosely, so that it has
   the last word: the query's letters in this order in the title, or each
   of its words somewhere in the rest. 2 where the title holds the query
   as typed (those first, when a kind has more than SEARCH_MAX), else 1,
   and 0 for no. q: the query's words, lower case */
function searchHit(q, title, rest) {
	var t = title.toLowerCase(), letters = q.join(''), at = 0, i;
	if (!q.length) return 1;
	if (t.indexOf(q.join(' ')) >= 0) return 2;
	for (i = 0; i < letters.length; i++) {
		at = t.indexOf(letters[i], at) + 1;
		if (!at) break;
	}
	if (i === letters.length) return 1;
	rest = rest.toLowerCase();
	return q.every(function(w) { return rest.indexOf(w) >= 0; }) ? 1 : 0;
}

/* ================================================================= view */

return view.extend(Object.assign({
	handleSave: null,
	handleSaveApply: null,
	handleReset: null,
	pageLink: function(page, label) { return pageLink(page, label); },

	/* ---------------------------------------------------------- loading */

	load: function() {
		var self = this;
		return this.stepAside().then(function() {
			return Promise.all([
				loadCss(),
				L.resolveDefault(callBoard(), {}),
				L.resolveDefault(callAccess('access-group', 'luci-app-vantage-names', 'write'), false),
				self.loadAliases(),
				L.resolveDefault(callMdns(), null),
				self.fetch(),
				/* reverse DNS is an optional grant: without it, skip it quietly */
				L.resolveDefault(callAccess('access-group', 'luci-app-vantage-rdns', 'read'), false),
				L.resolveDefault(callCrash(), null),
				L.resolveDefault(ui.menu.load(), null),
				/* per-device traffic is a package and a group of its own: without either, no call (takeTraffic) */
				L.resolveDefault(callAccess('access-group', 'luci-app-vantage-traffic', 'read'), false)
			]);
		}).then(function(r) {
			menuTree = r[8] || null;
			return { board: r[1] || {}, canWrite: r[2] === true, mdns: r[4], raw: r[5], canRdns: r[6] === true, crash: r[7], canTraffic: r[9] === true };
		});
	},

	/* #83: the page to open instead of the dashboard, or null to stay.
	   media is L.env.media, the theme LuCI renders with
	   ('/luci-static/argon'). Only when luci-theme-vantage is installed
	   but another theme is in use: the app installed alone works under
	   any theme. Then LuCI's own landing page, luci-mod-dashboard's or
	   Status -> Overview; a user who may see neither keeps the dashboard
	   rather than reach an access error */
	asidePage: function(media, themeHere, hasLuciDashboard, hasOverview) {
		var theme = (typeof media === 'string') ? media.replace(/\/+$/, '').replace(/^.*\//, '') : '';
		if (!theme || theme === 'vantage' || themeHere !== true) return null;
		if (hasLuciDashboard === true) return LUCI_DASHBOARD.slice();
		return hasOverview === false ? null : LUCI_OVERVIEW.slice();
	},

	/* before load() asks for anything. Under Vantage (or an unnamed theme)
	   at once; under another, once the theme's file and the menu
	   answered. Stepping aside replaces the location and never resolves,
	   so nothing of the dashboard renders or loads */
	stepAside: function() {
		var self = this, media = L.env.media;
		if (!this.asidePage(media, true, false, true)) return Promise.resolve();
		return Promise.all([ themeInstalled(), L.resolveDefault(ui.menu.load(), null) ]).then(function(r) {
			/* without a menu hasPage says yes: Status -> Overview, which every LuCI has */
			menuTree = r[1] || null;
			var to = self.asidePage(media, r[0], !!menuTree && hasPage(LUCI_DASHBOARD), hasPage(LUCI_OVERVIEW));
			if (!to) return;
			window.location.replace(L.url.apply(L, to));
			return new Promise(function() {});
		});
	},

	loadAliases: function() {
		var self = this;
		return L.resolveDefault(callUciGet('vantage'), {}).then(function(values) {
			var list = (values && typeof values === 'object') ? Object.keys(values).map(function(k) { return values[k]; }) : [];
			var of = function(t) { return list.filter(function(s) { return s && s['.type'] === t; }); };
			self.aliases = names.aliasMap(of('client').slice(0, names.ALIAS_MAX + 1));
			self.quiet = names.quietSet(of('quiet').slice(0, names.QUIET_MAX + 1));
			self.portNames = names.portMap(of('port').slice(0, names.PORT_MAX + 1));
			return self.aliases;
		});
	},

	/* the user's name for what the port on this device leads to (config
	   port: { name, icon }), or null */
	portName: function(dev) {
		return (this.portNames && typeof dev === 'string' && this.portNames[dev]) || null;
	},

	/* whether id is a port to show: one of the Ports tile's, or the device
	   a wired host of this device was learned on */
	portKnown: function(id) {
		var m = this.m || {};
		return (m.ports || []).some(function(p) { return p.id === id; }) || (m.wiredHosts || []).some(function(c) { return !c.ap && c.port === id; });
	},

	/* whether this poll reports the device dev: a port of the tile, a
	   device whose hosts are a port's (devs: a swconfig port's VLAN
	   devices), a VLAN device the switch map names whatever its ports, a
	   line's device, the device a wired host was learned on (all the
	   page shows a port's name for), or any other device netifd lists as
	   there (one the config names that is unplugged it lists as absent) */
	portHere: function(dev) {
		var m = this.m || {}, raw = this.lastRaw || {}, has = function(o, k) { return !!o && typeof o === 'object' && Object.prototype.hasOwnProperty.call(o, k); };
		var d = has(raw.devs, dev) ? raw.devs[dev] : null;
		return (m.ports || []).some(function(p) { return p.id === dev || (p.devs || []).indexOf(dev) >= 0; }) ||
			(m.uplinks || []).some(function(u) { return u.dev === dev || u.statsDev === dev || u.port === dev || u.l3dev === dev; }) ||
			(m.wiredHosts || []).some(function(c) { return !c.ap && c.port === dev; }) ||
			has(raw.switches, dev) || (!!d && typeof d === 'object' && d.present !== false);
	},

	/* whether dev is known to be away: the poll listed ports (one that
	   lists none tells nothing) and dev is none it reports (portHere).
	   The one check for a name to remove: of the tile's line
	   (portsGone), of such a port's details, and again of the removal
	   itself (dropPortName) */
	portAway: function(dev) {
		return ((this.m || {}).ports || []).length > 0 && !this.portHere(dev);
	},

	/* The saved port names (config port) whose device is away
	   (portAway), an Ethernet adapter that was unplugged say. Nothing
	   leads to such a port's details, and its name keeps one of the
	   names.PORT_MAX slots. From the names the page has and what the
	   poll reports. -> [ device ] in name order */
	portsGone: function() {
		var self = this;
		return Object.keys(this.portNames || {}).filter(function(d) { return self.portAway(d); }).sort();
	},

	/* The name kept for a port that is not here, removed: an empty name
	   to savePort, as the form's "Remove name" sends it, one attempt at
	   a time. What it said stays with the view (portDrop): the details
	   are built anew. Once the name is gone so is its control: the
	   keyboard goes to the details' Close. The control was built from an
	   earlier poll: the port is checked again now, and one that is
	   back keeps its name (the page is drawn anew, with its form) */
	dropPortName: function(dev) {
		var self = this;
		if (this.portDrop && this.portDrop.busy) return;
		if (!this.canWrite || !this.portAway(dev)) { this.rerender(); return; }
		this.portDrop = { dev: dev, busy: true, said: null };
		this.savePort(dev, '', null).then(function(ok) {
			self.portDrop = ok === true ? null : { dev: dev, busy: false,
				said: typeof ok === 'string' ? ok : _('Could not save the name (no permission or the device refused it).') };
			self.rerender();
			if (ok === true && self.ui.drawer && self.ui.drawer.kind === 'port' && self.ui.drawer.id === dev) self.el.drawerClose.focus();
		});
	},

	/* a port by its device, as the control that opens its details
	   (drawerPort): with its name before it where it has one */
	portRef: function(dev) {
		var self = this, named = this.portName(dev);
		return E('button', { 'type': 'button', 'class': 'vt-port-ref', 'click': function() { self.openDrawer('port', dev); } }, [ named ? named.name + ' · ' + dev : dev ]);
	},

	/* the named ports' icons, for heroKey: a port box gets its icon when
	   the path is built */
	portIconKey: function() {
		var p = this.portNames || {};
		var list = Object.keys(p).filter(function(d) { return p[d].icon; }).map(function(d) { return d + ':' + p[d].icon; });
		return list.length ? '\nporticons=' + list.join(',') : '';
	},

	/* The paired access points' report for a slow poll, kept in
	   this.collector with the time it came in: this call's answer only,
	   and a failed call (no such object: nothing paired; access denied; a
	   timeout) is none and shows nothing. Asked only by a login that may
	   see the access points: the add-on's own read group, looked up once
	   (collectorMay); without the add-on there is no such group, and the
	   dashboard makes no request for it at all. Where no collector
	   answers, the next call waits COLLECTOR_RETRY_MS. The call must not
	   hold up the dashboard: the promise settles when the call does or
	   after COLLECTOR_WAIT_MS, whichever is first, and the poll goes on
	   with the answer it had. The call stays out (LuCI gives it up after
	   its own timeout), no second one is made beside it and no later poll
	   waits for it; its answer, late, is the next poll's. */
	askCollector: function() {
		var self = this, now = Date.now();
		if (this.collectorCall) return Promise.resolve();
		if (this.collectorNone != null && now >= this.collectorNone && now - this.collectorNone < COLLECTOR_RETRY_MS) return Promise.resolve();
		if (!this.collectorMay) this.collectorMay = L.resolveDefault(callAccess('access-group', 'luci-app-vantage-aps-view', 'read'), false);
		var call = this.collectorCall = this.collectorMay.then(function(may) {
			if (may !== true) return { none: true };
			return callCollector().then(function(v) { return { v: v }; }, function(e) { return { none: /Object not found/.test(String(e && e.message)) }; });
		}).then(function(a) {
			self.collector = a.v && typeof a.v === 'object' && !Array.isArray(a.v) ? a.v : null;
			self.collectorAt = Date.now();
			self.collectorNone = a.none ? self.collectorAt : null;
			self.collectorCall = null;
		});
		return new Promise(function(resolve) {
			var timer = setTimeout(resolve, COLLECTOR_WAIT_MS);
			call.then(function() { clearTimeout(timer); resolve(); });
		});
	},

	/* the answer a poll shows: the last one while it is no older than two
	   slow polls. An older one (a call that stays out, a tab that was
	   hidden) says nothing of now: no access points rather than old ones
	   shown as current */
	collectorAnswer: function() {
		var limit = 2 * (lowPower() ? LOW_SLOW_MS : POLL_S * 1000) + COLLECTOR_WAIT_MS;
		return this.collector && !(Date.now() - this.collectorAt > limit) ? this.collector : null;
	},

	/* A switch chip's own byte counters for its ports (#156), checked
	   (model.switchCounters), or null. Asked every poll, in a request of
	   its own; the poll waits SWITCH_WAIT_MS for it at most, and while a
	   call is out no other is made (that poll has none). Where the first
	   answer says there is nothing to get (no DSA port, no ethtool, a
	   driver whose counters the plugin does not know), or the object is
	   not there (the answers WG_ABSENT names), the page asks no more: a
	   device without a switch starts no process for it every poll. Only
	   the first: once it has answered, any later answer is that poll's
	   and no more (rpcd's objects are gone for a moment while it reloads,
	   at every package install) */
	askSwitch: function() {
		var self = this;
		if (this.hwOff || this.hwCall) return Promise.resolve(null);
		var call = this.hwCall = callSwitchCounters().then(function(v) {
			var c = model.switchCounters(v);
			if (c && (Object.keys(c.counters).length || Object.keys(c.swports).length)) self.hwGot = true;
			/* v.switches: the plugin read a swconfig switch (SWITCH_DRY) */
			else if (c && !self.hwGot && v.switches && (self.hwDry = (self.hwDry || 0) + 1) >= SWITCH_DRY) self.hwOff = true;
			return c;
		}, function(e) {
			if (!self.hwAnswered && WG_ABSENT.test(String(e && e.message))) self.hwOff = true;
			return null;
		}).then(function(c) {
			self.hwCall = null;
			if (c && !self.hwAnswered) {
				self.hwAnswered = true;
				if (c.none) self.hwOff = true;
			}
			return c;
		});
		return new Promise(function(resolve) {
			var timer = setTimeout(function() { resolve(null); }, SWITCH_WAIT_MS);
			call.then(function(c) { clearTimeout(timer); resolve(c); });
		});
	},

	/* LuCI's WireGuard status for a slow poll: { reply, at } (at: when it
	   came in) or null, kept in this.wgLast. Asked only by a login that
	   holds LuCI's own group for it, looked up once (wgMay): without
	   luci-proto-wireguard there is no such group, and the dashboard
	   makes no request for it at all. Where the first answer says the
	   call is not there (WG_ABSENT) it is not asked again on this page
	   (wgOff); once it has answered, an object that went away is asked
	   for again after WG_RETRY_MS. Any other failed call is none, and
	   the next slow poll asks again, unless it took long (WG_SLOW_MS):
	   until the wait is over a poll gets the last answer */
	askWireguard: function() {
		var self = this, now = Date.now(), w = this.wgWait;
		if (this.wgAnswered && this.layoutHides('wg')) {
			this.wgLast = null;
			this.wgWait = null;
			return Promise.resolve(null);
		}
		if (this.wgCall) return Promise.resolve(this.wgLast || null);
		if (this.wgOff) return Promise.resolve(null);
		if (w && now >= w.from && now < w.until) return Promise.resolve(this.wgLast || null);
		/* Keep at most one call in flight. Its late answer belongs to
		   the next poll, even when rpcd is still resolving peer names. */
		var call = this.wgCall = this.readWireguard();
		return new Promise(function(resolve) {
			var timer = setTimeout(function() { resolve(self.wgLast || null); }, WG_WAIT_MS);
			call.then(function(v) {
				clearTimeout(timer);
				self.wgCall = null;
				resolve(v);
			}, function() {
				clearTimeout(timer);
				self.wgCall = null;
				resolve(null);
			});
		});
	},

	readWireguard: function() {
		var self = this;
		if (!this.wgMay) this.wgMay = L.resolveDefault(callAccess('access-group', 'luci-proto-wireguard', 'read'), false);
		return this.wgMay.then(function(may) {
			if (may !== true) { self.wgOff = true; return null; }
			var asked = Date.now();
			return callWireguard().then(function(v) {
				return { reply: v && typeof v === 'object' && !Array.isArray(v) ? v : null };
			}, function(e) {
				return { absent: WG_ABSENT.test(String(e && e.message)) };
			}).then(function(a) {
				var at = Date.now(), took = at - asked;
				if (a.absent && !self.wgAnswered) { self.wgOff = true; return null; }
				if (a.reply) self.wgAnswered = true;
				/* one call that failed (a timeout, a busy rpcd) is not "no
				   tunnel": the last answer stands while it is under
				   WG_RETRY_MS old */
				var last = self.wgLast;
				self.wgLast = a.reply ? { reply: a.reply, at: at } : !a.absent && last && at - last.at < WG_RETRY_MS ? last : null;
				var wait = a.absent ? WG_RETRY_MS : slowWait(took, WG_SLOW_MS);
				self.wgWait = wait ? { from: at, until: at + wait } : null;
				return self.wgLast;
			});
		});
	},

	/* LuCI's UPnP status for a slow poll, as askWireguard asks for its
	   WireGuard status: { reply, at } (reply null: the call failed, and
	   the tile cannot tell; at 0 too: asked and not yet answered, upnpHas)
	   or null, kept in this.upnpLast. Asked only
	   where LuCI's menu, as it was loaded for this page, has the UPnP
	   page for this login (upnpPage, looked up once: upnpMay): without
	   the package, or for a login without its group, the dashboard
	   makes no request for it at all, and none where the menu did not
	   load. Where the first answer says the call is not there
	   (WG_ABSENT) it is not asked again on this page (upnpOff); once it
	   has answered, an object that went away is asked for again after
	   WG_RETRY_MS. After a readable answer the next question waits
	   UPNP_MS, longer after a slow one. An unreadable reply gets one
	   early retry at the next slow poll, except on low power or after
	   a slow call.
	   A call that failed otherwise is asked again with the next slow
	   poll: the last answer stands while it is under WG_RETRY_MS old,
	   and after that the reply is none, which the tile says it cannot
	   read, never "no maps". The poll waits for the call UPNP_WAIT_MS at
	   most, with the last answer meanwhile; a call that stays out is not
	   made again beside itself, and its answer, late, is shown as it
	   comes in (#205) */
	askUpnp: function() {
		var self = this, now = Date.now(), w = this.upnpWait;
		if (this.upnpOff) return Promise.resolve(null);
		if (this.upnpAnswered && this.layoutHides('upnp')) {
			this.upnpLast = null;
			this.upnpWait = null;
			return Promise.resolve(null);
		}
		if (this.upnpCall || (w && now >= w.from && now < w.until)) return Promise.resolve(this.upnpHas());
		if (!this.upnpMay) this.upnpMay = L.resolveDefault(ui.menu.load(), null).then(upnpPage);
		return this.upnpMay.then(function(may) {
			if (may !== true) { self.upnpOff = true; return null; }
			var asked = Date.now();
			var call = self.upnpCall = callUpnp().then(function(v) {
				return { reply: v && typeof v === 'object' && !Array.isArray(v) ? v : null };
			}, function(e) {
				return { absent: WG_ABSENT.test(String(e && e.message)) };
			}).then(function(a) {
				var at = Date.now(), took = at - asked, last = self.upnpLast;
				self.upnpCall = null;
				if (a.absent && !self.upnpAnswered) { self.upnpOff = true; return null; }
				var wait = a.absent ? WG_RETRY_MS : slowWait(took, UPNP_SLOW_MS);
				if (a.reply) {
					self.upnpAnswered = true;
					self.upnpLast = { reply: a.reply, at: at };
					/* A persistent plugin error must not run nft every poll. */
					var unreadable = !self.readUpnp(self.upnpLast);
					var retry = unreadable && !self.upnpUnreadable && !wait && !lowPower();
					if (!retry) wait = Math.max(wait, UPNP_MS);
					self.upnpUnreadable = unreadable;
				}
				else if (a.absent || !last || !last.reply || at - last.at >= WG_RETRY_MS) {
					self.upnpLast = { reply: null, at: at };
				}
				self.upnpWait = wait ? { from: at, until: at + wait } : null;
				return self.upnpLast;
			});
			/* this page asks: until the first answer a poll has that none is in yet (upnpHas) */
			self.upnpAsks = true;
			return new Promise(function(resolve) {
				var late = false, timer = setTimeout(function() { late = true; resolve(self.upnpHas()); }, UPNP_WAIT_MS);
				call.then(function(v) {
					clearTimeout(timer);
					resolve(v);
					/* before the first poll is in there is no page to show it on: render() takes upnpHas() along */
					if (late && v && self.m && self.el && self.el.root) { self.noteUpnp(self.m, v); self.paintUpnp(); }
				});
			});
		});
	},

	/* what a poll has of it without asking: the last answer; before the
	   first one, on a page that asks, that none has come in yet (at 0:
	   the tile is there and says it is reading, #205); null where the
	   page does not ask, or no longer does */
	upnpHas: function() {
		if (this.upnpOff) return null;
		return this.upnpLast || (this.upnpAsks === true ? { reply: null, at: 0 } : null);
	},

	/* The provider tiles' answers for a slow poll: { id: { data, at,
	   failed } }, each model.tile's reading of the last answer (null for
	   one it cannot read; at: when it came in, 0 before one). The answer
	   itself is not kept: only what the reading holds, capped.
	   Which providers this login may ask comes from rpcd once a page
	   (session access without an object, read by tileIds): without a
	   provider package no group grants one, and none is asked. A read
	   that failed is made again at the next slow poll (a provider found
	   then gets its tile: addProvided); an answer, with providers or
	   without, is not read again. A
	   provider whose first answer says it is not there (WG_ABSENT's
	   answers: no such object, access denied) is not asked again on this
	   page and has no tile (tileState[id].off); one that went away
	   later, once a minute; one whose call failed otherwise, ever less
	   often (askTile). One whose tile the layout hides is not asked once
	   it has answered. The poll waits for them TILE_WAIT_MS at most; a
	   call that stays out is not made again beside itself and no later
	   poll waits for it: its answer, late, is the next poll's */
	askTiles: function() {
		var self = this;
		/* here, not in initState: the first poll comes before it */
		if (this.tilePick === undefined) this.tilePick = readProviders();
		if (!this.tilesMay) this.tilesMay = callAcls().then(tileIds, function() { self.tilesMay = null; return []; });
		return this.tilesMay.then(function(ids) {
			self.tileAll = self.tilesMay ? ids : null;
			self.tileIds = tilesPicked(ids, self.tilePick);
			var now = Date.now(), asks = self.tileIds.map(function(id) { return self.askTile(id, now); }).filter(Boolean);
			if (!asks.length) return null;
			return new Promise(function(resolve) {
				var timer = setTimeout(resolve, TILE_WAIT_MS);
				Promise.all(asks).then(function() { clearTimeout(timer); resolve(); });
			});
		}).then(function() { return self.tileAnswers(); });
	},

	/* one provider's call, unless it is off, out, waited for or hidden
	   (then null: nothing for the poll to wait for) */
	askTile: function(id, now) {
		var self = this, ts = this.tileState || (this.tileState = Object.create(null));
		var s = ts[id] || (ts[id] = { off: false, answered: false, last: null, failed: false, fails: 0, wait: null, call: null });
		if (s.off || s.call) return null;
		if (s.wait && now >= s.wait.from && now < s.wait.until) return null;
		if (s.answered && this.tileHidden(id)) return null;
		var asked = Date.now();
		s.call = tileCall(id).then(function(v) {
			return { reply: v && typeof v === 'object' && !Array.isArray(v) ? v : null };
		}, function(e) {
			return { absent: WG_ABSENT.test(String(e && e.message)) };
		}).then(function(a) {
			/* first: whatever follows, this provider can be asked again */
			s.call = null;
			var at = Date.now(), took = at - asked, d = a.reply ? model.tile(a.reply) : null;
			if (a.absent && !s.answered) { s.off = true; return; }
			if (a.reply) { s.answered = true; s.last = { data: d, at: at }; }
			s.failed = !a.reply;
			s.fails = a.reply || a.absent ? 0 : s.fails + 1;
			/* asked again: a minute on when it went away; ten times as late
			   as a slow answer took (slowWait); after a call that failed
			   otherwise, two polls on and twice as late after each further
			   one, SLOW_WAIT_MAX_MS at most; and never sooner than its data
			   changes (every) after this question */
			var back = s.fails ? Math.min(POLL_S * 1000 * Math.pow(2, s.fails), SLOW_WAIT_MAX_MS) : 0;
			var until = Math.max(at + (a.absent ? TILE_RETRY_MS : Math.max(slowWait(took, TILE_SLOW_MS), back)), d && d.every ? asked + d.every * 1000 : 0);
			s.wait = until > at ? { from: asked, until: until } : null;
		});
		return s.call;
	},

	/* a provider's tile hidden in the layout in use: nothing to show */
	tileHidden: function(id) {
		return this.layoutHides('x' + id);
	},

	layoutHides: function(id) {
		var l = this.lay, i = l && l.list ? layout.indexOf(l.list, id) : -1;
		return i >= 0 && l.list[i].hide === true;
	},

	tileAnswers: function() {
		var self = this, out = Object.create(null);
		(this.tileIds || []).forEach(function(id) {
			var s = self.tileState && self.tileState[id];
			if (s && !s.off) out[id] = { data: s.last ? s.last.data : null, at: s.last ? s.last.at : 0, failed: s.failed };
		});
		return out;
	},

	/* luci-app-vantage-traffic's answer for a poll: the one that came in
	   since the last poll (undefined: none; null: a failed call). With the
	   slow part, a login that may ask (canTraffic) asks again, one call at
	   a time, and no poll waits for it: its answer is the next poll's.
	   After a call that says the plugin is not there (trafficNext), not
	   before TRAFFIC_RETRY_MS: the package removed under the page, or
	   rpcd's objects gone for a moment while it reloads at a package
	   install. That never ends the asking, first answer or later: the
	   page found the package's group, so it was there when the page
	   loaded */
	takeTraffic: function(slow) {
		var self = this, got = this.trafficGot, now = Date.now();
		this.trafficGot = undefined;
		if (this.m && !(this.m.wiredHosts || []).some(this.trafficApplies, this)) {
			/* Don't average an idle interval into the first rate on return. */
			if (this.st) this.st.traffic = this.st.trafficRates = this.st.trafficPrev = this.st.trafficAt = null;
			return undefined;
		}
		if (slow && this.canTraffic && !this.trafficCall && !(now < this.trafficNext))
			this.trafficCall = callTraffic().then(null, function(e) { return self.trafficFailed(e); }).then(function(v) { self.trafficGot = v; self.trafficCall = null; self.trafficCame(); });
		return got;
	},

	/* an answer, where Client rates is every 2 s (and Low-power router
	   off): taken in and shown when it comes, not at the next poll, which
	   then has none to take (one call at a time keeps them in order) */
	trafficCame: function() {
		var v = this.trafficGot;
		if (v === undefined || !fastRates() || lowPower() || !this.m || !this.el || !this.el.root) return;
		this.trafficGot = undefined;
		this.noteTraffic(v);
		this.paintRates();
	},

	/* a failed call (takeTraffic): none, and the next a minute later
	   where it says the plugin is not there */
	trafficFailed: function(e) {
		if (WG_ABSENT.test(String(e && e.message))) this.trafficNext = Date.now() + TRAFFIC_RETRY_MS;
		return null;
	},

	/* one poll's worth of raw replies; missing pieces degrade to {}.
	   lost: the device's own status call was not answered, and the rest
	   is nothing to show (refresh) */
	fetch: function() {
		var started = Date.now(), self = this;
		/* Low-power router: the slow parts once every LOW_SLOW_MS */
		var age = started - this.slowAt;
		var slow = !lowPower() || !this.slowCache || !(age >= 0 && age < LOW_SLOW_MS);
		var kept = this.slowCache || {};
		/* the host hints: their last reply until they are due */
		var hintsAge = started - (this.hintsAt || 0);
		var hintsDue = !this.hintsCache || this.hintsHot > 0 || !(hintsAge >= 0 && hintsAge < HINTS_MS);
		/* the paired access points ride the slow part, beside the device's
		   own calls: these are made and stamped as always, and the poll's
		   end waits for that answer or its deadline (askCollector) */
		var collected = slow ? this.askCollector() : Promise.resolve();
		/* and so does LuCI's WireGuard status, for a login that may ask
		   (askWireguard): its last answer between slow polls */
		var tunnels = slow ? this.askWireguard() : Promise.resolve(this.wgLast || null);
		/* and LuCI's UPnP status (askUpnp), likewise */
		var mapped = slow ? this.askUpnp() : Promise.resolve(this.upnpHas());
		/* and so do the provider tiles (askTiles): their last answers between slow polls */
		var provided = slow ? this.askTiles() : Promise.resolve(this.tileAnswers());
		var traffic = this.takeTraffic(slow);
		/* and a switch chip's own counters, every poll (askSwitch) */
		var counted = this.askSwitch();
		return Promise.all([
			/* the device's own status: the poll counts as answered only
			   when this call was (lost, below) */
			L.resolveDefault(callInfo(), null),
			L.resolveDefault(callRead('/proc/stat'), ''),
			L.resolveDefault(callIfDump(), null),
			L.resolveDefault(callDevs(), null),
			/* null when the call fails: no answer is not "no radios" (nor
			   no sensors or no wired hosts, which then read as none) */
			slow ? L.resolveDefault(callWifi(), null) : Promise.resolve(kept.wifi),
			hintsDue ? L.resolveDefault(callHints(), null) : Promise.resolve(this.hintsCache),
			slow ? L.resolveDefault(callThermal(), null) : Promise.resolve(kept.thermal),
			slow ? L.resolveDefault(callWired(), null) : Promise.resolve(kept.wired),
			/* null when the call fails (an older plugin): netifd's metrics decide */
			L.resolveDefault(callRoutes(), null)
		]).then(function(r) {
			/* no answer, ubus' error code in its place (a number), or a
			   reply without the uptime every answer carries */
			var info = (r[0] && typeof r[0] === 'object' && !Array.isArray(r[0])) ? r[0] : {};
			var lost = !(typeof info.uptime === 'number' && isFinite(info.uptime));
			var wifiRaw = slow ? rpcTable(r[4]) : table(r[4]);
			var wifiDevs = wifiRaw && Object.keys(wifiRaw).every(function(k) { return record(wifiRaw[k]); }) ? wifiRaw : null;
			var wiredReply = record(r[7]) ? r[7] : {};
			var wiredRead = Array.isArray(wiredReply.hosts) && !wiredReply.unavailable;
			var devsRec = record(r[3]) ? r[3] : null;
			var ifnames = [], radioFirst = Object.create(null), surveyFor = Object.create(null), fromConfig = Object.create(null), assocWant = Object.create(null);
			Object.keys(wifiDevs || {}).forEach(function(rn) {
				var rd = wifiDevs[rn] || {}, rc = record(rd.config) ? rd.config : {};
				var ifs = Array.isArray(rd.interfaces) ? rd.interfaces : [], first = true;
				/* a radio read from the config has no run state: each of
				   its interfaces' iwinfo says whether it is up (model.js) */
				var cfg = rd.source === 'config';
				var rOff = rd.disabled === true || rc.disabled === true || rc.disabled === '1';
				ifs.forEach(function(i) {
					if (i && typeof i.ifname === 'string' && HOSTAPD_OBJ.test(i.ifname) && ifnames.indexOf(i.ifname) < 0) {
						var ic = record(i.config) ? i.config : {};
						var iOff = ic.disabled === true || ic.disabled === '1' || ic.mode === 'monitor';
						var d = devsRec && record(devsRec[i.ifname]) ? devsRec[i.ifname] : null;
						ifnames.push(i.ifname);
						if (first || cfg) radioFirst[i.ifname] = true;
						if (first) surveyFor[i.ifname] = true;
						if (cfg) fromConfig[i.ifname] = true;
						if (!rOff && !iOff && (cfg || rd.up === true) && (!d || d.up !== false)) assocWant[i.ifname] = true;
						first = false;
					}
				});
			});
			/* iwinfo info (luci.vantage wireless carries configuration only):
			   a radio's first interface gives its channel, power and noise;
			   another network's BSSID and SSID come from hostapd's get_status,
			   asked anyway, once it answered with them. An interface hostapd
			   did not answer for (a client or mesh, a vendor driver) keeps
			   its own iwinfo info. Each costs the router ~15 ms. */
			var hapdKnown = self.hapdBss || {}, hapdLast = self.hapdLast || {};
			var per = [];
			/* a failed call keeps the last reply, is asked again next poll
			   and spends none of the extra tries after a new device */
			var hintsReply = hintsDue ? rpcTable(r[5]) : null;
			if (hintsReply) {
				self.hintsCache = hintsReply;
				self.hintsAt = started;
				if (self.hintsHot > 0) self.hintsHot--;
			}
			/* the state an interface's iwinfo reading belongs to: asked
			   again when this moves, else after IWINFO_MS */
			var iwc = self.iwCache || (self.iwCache = Object.create(null)), radioOf = Object.create(null);
			Object.keys(wifiDevs || {}).forEach(function(rn) {
				((wifiDevs[rn] && wifiDevs[rn].interfaces) || []).forEach(function(i) { if (i && typeof i.ifname === 'string') radioOf[i.ifname] = rn; });
			});
			function iwKey(ifn) {
				var rd = (wifiDevs && wifiDevs[radioOf[ifn]]) || {}, c = rd.config || {}, h = hapdLast[ifn];
				var st = h && typeof h === 'object' ? [ h.channel, h.freq, h.bssid, h.ssid ].map(String).join('|') : '';
				return [ rd.up, rd.pending, rd.disabled, c.channel, c.htmode, c.txpower, c.country ].map(String).join('|') + '\n' + st;
			}
			function iwDue(ifn) {
				var e = iwc[ifn], iwAge = e ? started - e.at : -1, key = iwKey(ifn);
				/* hostapd's first status for the interface, asked after
				   the reading was taken: the reading's state, not a move */
				if (e && e.key !== key && e.key.indexOf('\n') === e.key.length - 1 && e.key === key.slice(0, e.key.length)) e.key = key;
				return !e || e.key !== key || !(iwAge >= 0 && iwAge < IWINFO_MS);
			}
			/* the link state of a switch with hosts or an uplink, every
			   SWITCH_MS: each answer runs swconfig on the device. Asked
			   on the side, so a slow switch holds up no poll; the answer
			   shows from the next one */
			var switches = record(wiredReply.switches) ? wiredReply.switches : {}, switchDevs = Object.keys(switches);
			var swState = self.swState || (self.swState = Object.create(null));
			/* Keep the route for ranking through a failed lookup, but only
			   a current kernel answer can supply multipath weights. */
			var routes = r[8] && Array.isArray(r[8].routes) ? r[8].routes : null;
			if (routes) {
				self.kernelRoutes = routes.map(function(x) {
					return x && x.multipath ? { family: x.family, dev: x.dev, metric: x.metric } : x;
				});
			} else routes = self.kernelRoutes || null;
			/* Only our hosts and uplinks need a switch reading. Before the
			   first model, use this poll's uplinks so the read can start now. */
			var neigh = Array.isArray(wiredReply.neighbours) ? wiredReply.neighbours : [], own = (self.m && self.m.routedDevs) || [];
			var mine = neigh.filter(function(h) { return h && own.indexOf(h.dev) >= 0; });
			var portDevs = (Array.isArray(wiredReply.hosts) ? wiredReply.hosts : []).map(function(h) { return h && h.port; }).concat(mine.map(function(h) { return h.dev; }));
			var uplinks = (self.m && self.m.uplinks) || [];
			if (!self.m && switchDevs.length) {
				var main = model.resolveUplink(r[2], devsRec, ifnames, null, routes);
				if (main)
					uplinks = [ main ].concat(model.extraUplinks(r[2], devsRec, ifnames, main, null, routes).slice(0, model.MAX_LINES));
			}
			uplinks.forEach(function(line) {
				portDevs.push(line.dev, line.statsDev);
			});
			var due = [], asked = Date.now();
			switchDevs.forEach(function(dev) {
				var n = switches[dev] && switches[dev].name;
				if (typeof n === 'string' && /^[A-Za-z0-9_.-]{1,32}$/.test(n) && portDevs.indexOf(dev) >= 0 && due.indexOf(n) < 0 &&
				    !(swState[n] && asked - swState[n].at < SWITCH_MS)) due.push(n);
			});
			due.slice(0, 4).forEach(function(n) {
				swState[n] = { at: asked, ports: swState[n] ? swState[n].ports : null };
				L.resolveDefault(callSwitchPorts(n), null).then(function(v) {
					/* no ports (an error, an unknown switch): not known, not down */
					swState[n] = { at: asked, ports: v && Array.isArray(v.result) && v.result.length ? v.result : null };
				});
			});
			/* the interfaces hostapd made for a network's VLANs (#164): iwinfo
			   lists the stations on one under it alone. Its station list
			   every poll, as the network's own, and nothing else of it
			   (1.2 ms each on a four-core access point) */
			var vlans = model.wifiVlans(wifiDevs);
			/* an interface's stations and its VLANs' (whose capabilities
			   come from its answer), as the last poll listed them */
			var hc = self.hapdAsk || (self.hapdAsk = Object.create(null)), staLast = self.staKeys || {};
			function hapdDue(ifn) {
				var e = hc[ifn], age = e ? started - e.at : -1;
				return !e || e.key !== staLast[ifn] || !(age >= 0 && age < HAPD_MS);
			}
			var vlanOf = Object.create(null);
			Object.keys(vlans).forEach(function(of) {
				vlans[of].forEach(function(ifn) {
					vlanOf[ifn] = of;
					per.push(L.resolveDefault(callAssoc(ifn), null).then(function(v) { return [ 'assoc', ifn, v ]; }));
				});
			});
			ifnames.forEach(function(ifn) {
				/* a radio read from the config may be Qualcomm's, whose
				   stations iwinfo gives no traffic (stationCounters) */
				per.push(L.resolveDefault(callAssoc(ifn), null).then(function(v) { return fromConfig[ifn] ? stationCounters(ifn, v) : v; })
					.then(function(v) { return [ 'assoc', ifn, v ]; }));
				if (slow && hapdDue(ifn)) per.push(hostapd(ifn, 'get_clients').then(function(v) { return [ 'hapd', ifn, v ]; }));
				per.push(hostapd(ifn, 'get_status').then(function(v) { return [ 'hapdStatus', ifn, v ]; }));
				if (slow && (radioFirst[ifn] || !hapdKnown[ifn]) && iwDue(ifn))
					per.push(L.resolveDefault(callIwInfo(ifn), {}).then(function(v) { return [ 'iwinfo', ifn, v ]; }));
				if (slow && surveyFor[ifn])
					per.push(L.resolveDefault(callSurvey(ifn), null).then(function(v) { return [ 'survey', ifn, v ]; }));
			});
			return Promise.all(per).then(function(parts) {
				var assoc = Object.create(null), assocFailed = [], hapdStatus = Object.create(null), wifiMissing = !wifiDevs;
				var hapd = slow ? Object.create(null) : kept.hapd, iwinfo = slow ? Object.create(null) : kept.iwinfo;
				var survey = slow ? Object.create(null) : (kept.survey || Object.create(null));
				parts.forEach(function(p) {
					if (p[0] === 'assoc') {
						if (!Array.isArray(p[2])) assocFailed.push(p[1]);
						assoc[p[1]] = Array.isArray(p[2]) ? p[2] : [];
					}
					else if (p[0] === 'hapd') hapd[p[1]] = p[2];
					else if (p[0] === 'hapdStatus') hapdStatus[p[1]] = p[2];
					else if (p[0] === 'survey') { if (Array.isArray(p[2])) survey[p[1]] = p[2]; }
					else {
						iwinfo[p[1]] = p[2];
						/* a failed call ({}) is asked again at the next poll */
						if (p[2] && typeof p[2] === 'object' && Object.keys(p[2]).length) iwc[p[1]] = { at: started, key: iwKey(p[1]), reply: p[2] };
						else delete iwc[p[1]];
					}
				});
				/* the readings kept for the interfaces not asked this poll;
				   one no longer asked at all (another network hostapd now
				   answers for: its BSSID and SSID are hostapd's) is dropped,
				   not shown from its first poll on */
				var wantIw = function(ifn) {
					var h = hapdStatus[ifn];
					return ifnames.indexOf(ifn) >= 0 && (radioFirst[ifn] || !(h && typeof h.bssid === 'string' && h.bssid));
				};
				Object.keys(iwc).forEach(function(ifn) { if (!wantIw(ifn)) delete iwc[ifn]; });
				/* get_clients: an answer kept with the stations it was asked
				   beside (a failed one, null, is asked again at the next
				   poll), the last answer for one not asked; an interface
				   gone is forgotten */
				var staKeys = Object.create(null);
				ifnames.forEach(function(ifn) {
					var macs = [];
					[ ifn ].concat(vlans[ifn] || []).forEach(function(n) {
						(Array.isArray(assoc[n]) ? assoc[n] : []).forEach(function(s) { if (s && typeof s.mac === 'string') macs.push(s.mac.toLowerCase()); });
					});
					staKeys[ifn] = macs.sort().join(' ');
					if (!slow) return;
					if (ifn in hapd) {
						if (hapd[ifn] != null) hc[ifn] = { at: started, key: staKeys[ifn], reply: hapd[ifn] };
						else delete hc[ifn];
					}
					else if (hc[ifn]) hapd[ifn] = hc[ifn].reply;
				});
				Object.keys(hc).forEach(function(ifn) { if (ifnames.indexOf(ifn) < 0) delete hc[ifn]; });
				self.staKeys = staKeys;
				if (slow) Object.keys(iwc).forEach(function(ifn) { if (!(ifn in iwinfo)) iwinfo[ifn] = iwc[ifn].reply; });
				assocFailed.forEach(function(ifn) {
					var parent = vlanOf[ifn];
					if (parent) {
						/* a dynamic VLAN interface removed by hostapd when its
						   last station left is no longer in network.device status */
						if (assocWant[parent] && (!devsRec || (record(devsRec[ifn]) && devsRec[ifn].up !== false))) wifiMissing = true;
						return;
					}
					if (!assocWant[ifn]) return;
					/* a config-only radio has no netifd up flag: an interface
					   missing from network.device status (or down there) with no
					   active iwinfo channel is not running, not a failed read */
					if (fromConfig[ifn] && devsRec && !(record(devsRec[ifn]) && devsRec[ifn].up !== false) && !(iwinfo[ifn] && +iwinfo[ifn].channel > 0)) return;
					wifiMissing = true;
				});
				self.hapdLast = hapdStatus;
				/* kept only when all three answered: a failure is asked again
				   at the next poll, not shown for LOW_SLOW_MS */
				if (slow && wifiDevs && Array.isArray(r[6]) && wiredRead) {
					self.slowAt = started;
					self.slowCache = { wifi: wifiDevs, thermal: r[6], wired: r[7], hapd: hapd, iwinfo: iwinfo, survey: survey };
				}
				/* a station or wired host seen for the first time: its name
				   may be in the next host hints */
				var known = self.knownMacs || (self.knownMacs = new Set()), fresh = false, first = !self.macsSeen;
				var note = function(s) { if (s && typeof s.mac === 'string' && !known.has(s.mac)) { known.add(s.mac); fresh = true; } };
				Object.keys(assoc).forEach(function(ifn) { (Array.isArray(assoc[ifn]) ? assoc[ifn] : []).forEach(note); });
				(Array.isArray(wiredReply.hosts) ? wiredReply.hosts : []).concat(mine).forEach(note);
				/* bounded: a flood of made-up addresses starts the set over */
				if (known.size > 4096) self.knownMacs = null;
				self.macsSeen = true;
				if (fresh && !first) self.hintsHot = HINTS_HOT;
				self.hapdBss = Object.create(null);
				Object.keys(hapdStatus).forEach(function(ifn) {
					var h = hapdStatus[ifn];
					if (h && typeof h.bssid === 'string' && h.bssid) self.hapdBss[ifn] = true;
				});
				var switchState = Object.create(null);
				Object.keys(swState).forEach(function(n) { switchState[n] = swState[n].ports; });
				var wiredPartial = !wiredRead || wiredReply.truncated === true || !Array.isArray(r[2]) || !record(r[3]);
				var raw = { info: info, lost: lost, stat: r[1] || '', ifaces: r[2] || [], devs: r[3] || {}, wifi: wifiDevs, hints: self.hintsCache || {},
					wifiMissing: wifiMissing, wiredPartial: wiredPartial, clientsPartial: wifiMissing || wiredPartial, thermal: r[6] || [],
					fdb: Array.isArray(wiredReply.hosts) ? wiredReply.hosts : [], neigh: neigh, fdbCrowded: wiredReply.crowded === true, wiredOk: switches === wiredReply.switches, switches: switches, switchState: switchState,
					routes: routes,
					collector: null, wg: null, upnp: null, provided: null, traffic: traffic,
					assoc: assoc, hapd: hapd, hapdStatus: hapdStatus, iwinfo: iwinfo, survey: survey, at: Date.now(), started: started };
				return Promise.all([ collected, tunnels, provided, counted, mapped ]).then(function(x) { raw.collector = self.collectorAnswer(); raw.wg = x[1]; raw.provided = x[2]; raw.hw = x[3]; raw.upnp = self.upnpHas(); return raw; });
			});
		});
	},

	/* ------------------------------------------------------------ state */

	initState: function(data) {
		var stored = readStore() || {}, now = Date.now();
		/* keys come from sessionStorage: no prototype to overwrite */
		var net = Object.create(null);
		if (stored.net && typeof stored.net === 'object')
			Object.keys(stored.net).forEach(function(k) {
				/* 'uplink' (before #88) belongs to an interface nobody noted */
				if (/^[A-Za-z0-9_.:-]{1,40}$/.test(k) && k !== 'uplink') net[k] = series.valid(stored.net[k], 3, histMax(k), now, model.MAX_BPS);
			});
		var clientHist = Object.create(null);
		if (stored.clients && typeof stored.clients === 'object')
			Object.keys(stored.clients).slice(0, 64).forEach(function(k) {
				var mac = names.normMac(k);
				if (mac) clientHist[mac] = series.valid(stored.clients[k], 4, 150, now, model.MAX_BPS);
			});
		this.board = data.board || {};
		this.canWrite = data.canWrite;
		this.canTraffic = data.canTraffic === true;
		var held = heldCpu(readCpu(), now);
		this.st = {
			clock: null, stat: null, cpu: held, cores: held ? held.cores.length : null, cpuMeasured: false,
			devPrev: null, staPrev: null, devRates: Object.create(null), staRates: Object.create(null), radioRates: Object.create(null), ssidRates: Object.create(null),
			/* the interfaces whose stations' bytes the driver gave a poll on this page (ratesWant) */
			driverIfs: Object.create(null),
			hist: { net: net, cpu: series.valid(stored.cpu, 2, HIST_FAST, now), mem: series.valid(stored.mem, 2, HIST_MAX, now) },
			clientHist: clientHist, bestStd: Object.create(null),
			presence: null, isNew: Object.create(null), gone: [], named: Object.create(null),
			rdns: Object.create(null), rdnsBusy: false, rdnsOff: !data.canRdns,
			mdns: Object.create(null), mdnsOff: true, mdnsAt: 0,
			oui: null, ouiLoading: false,
			wireless: null,
			wg: [], wgSeen: false, wgPrev: null, wgRates: Object.create(null),
			upnp: null, upnpSeen: false,
			portsSeen: false,
			traffic: null, trafficRates: null, trafficPrev: null, trafficSeen: 0, trafficNew: 0, trafficAt: null,
			ext: Object.create(null),
			/* read once, with the system info of the same moment (model.crash) */
			crash: model.crash(data.crash, data.raw && data.raw.info),
			/* the main line counted by its switch port's chip (ingest): { key, sw, num, dev, rate, since, map } */
			chip: null,
			lastOk: 0, lastErr: null, paused: false
		};
		this.ui = { sorts: readSorts(), kind: 'wifi', filter: '', chip: 'all', drawer: null, editing: null, hover: null, wgOpen: Object.create(null), upnpOpen: false };
		this.folds = readFolds();
		this.foldEls = {};
		this.foldBtns = {};
		this.layouts = readLayouts();
		this.chartStyle = readChartStyle();
		this.pathForm = readPathForm();
		this.backdropStyle = readBackdrop();
		/* picked under the theme's Appearance (menu-vantage.js), here or
		   in another tab */
		var self = this, follow = function() { self.showBackdrop(readBackdrop()); };
		if (window.addEventListener) {
			window.addEventListener('vantage:backdrop', follow);
			window.addEventListener('storage', function(ev) { if (ev.key === BACKDROP_KEY) follow(); });
		}
		this.editing = false;
		this.drag = null;
		this.applyMdns(data.mdns);
		this.aliases = this.aliases || {};
	},

	applyMdns: function(reply) {
		/* umdns missing (NOT_FOUND / no permission) answers a number */
		if (reply && typeof reply === 'object') { this.st.mdns = names.mdnsMap(reply); this.st.mdnsOff = false; }
		else this.st.mdnsOff = true;
		this.st.mdnsAt = Date.now();
	},

	/* what model.build takes of a poll's replies, with the names kept
	   beside them: one list for the poll (ingest) and for a rebuild
	   (rerender), so neither leaves a reply behind */
	modelInput: function(raw) {
		var st = this.st;
		return {
			board: this.board, info: raw.info, ifaces: raw.ifaces, devs: raw.devs, wifi: raw.wifi, iwinfo: raw.iwinfo,
			assoc: raw.assoc, hapd: raw.hapd, hapdStatus: raw.hapdStatus, survey: raw.survey, hints: raw.hints, fdb: raw.fdb, neigh: raw.neigh,
			switches: raw.switches, switchState: raw.switchState, routes: raw.routes, collector: raw.collector,
			aliases: this.aliases, rdns: st.rdns, mdns: st.mdns,
			vendor: st.oui ? function(k) { return k ? st.oui.lookup(k) : null; } : null
		};
	},

	/* raw replies -> model + rates + histories */
	ingest: function(raw) {
		var st = this.st, self = this;
		var now = raw.at || Date.now();
		st.clock = model.sampleClock(st.clock, now, raw.info && raw.info.localtime);
		var at = st.clock.at;
		/* how far the device's timeline runs from the browser's: the fast
		   lane stamps its samples on the same timeline (a clock step on
		   the device moves every row of the chart together) */
		st.skew = at - Date.now();

		/* CPU, unless the fast lane samples it (refreshFast); the times
		   are kept either way, so a reading after the lane stops covers
		   the last poll, not the time since the page opened */
		var fast = this.fastLive();
		var stat = model.parseStat(raw.stat);
		if (stat) {
			var cpu = fast ? null : model.cpuUsage(st.stat, stat);
			if (cpu) { this.keepCpu(cpu, Date.now()); series.push(st.hist.cpu, [ at, cpu.pct ], WINDOW_MS, HIST_FAST); }
			st.cores = stat.cores.length || st.cores;
			if (!st.stat || stat.all.total !== st.stat.all.total) st.stat = stat;
		}
		st.temps = model.temps(raw.thermal);

		var m = model.build(this.modelInput(raw));
		this.markWired(m, raw);
		this.noteTunnels(m, raw.wg, now);
		this.notePorts(m);
		this.noteUpnp(m, raw.upnp);
		this.noteTiles(m, raw.provided, now);
		if (m.device.memory) series.push(st.hist.mem, [ at, m.device.memory.usedPct ], WINDOW_MS, HIST_MAX);

		/* interface counters; a DSA port's from its switch chip where this
		   poll has them (askSwitch, #156): the kernel's count only what
		   passes the CPU. Not a line's own device, whose rate the line, the
		   chart and the fast lane take from the kernel's. A port whose
		   chip's counters stayed out has no rate for that step (model.rates):
		   none rather than one of the kernel's against the chip's. The
		   chip's are rated by when the device read them (at), not by this
		   poll's clock: they come in a request of their own, up to
		   SWITCH_WAIT_MS later, and when says nothing of when ethtool ran */
		var hw = raw.hw && raw.hw.counters, lineDevs = m.uplinks.map(function(x) { return x.statsDev; });
		var devCounters = Object.create(null);
		Object.keys(raw.devs || {}).forEach(function(n) {
			var s = raw.devs[n] && raw.devs[n].statistics, c = hw && hw[n] && lineDevs.indexOf(n) < 0 ? hw[n] : null;
			if (c) devCounters[n] = { rx: c.rx, tx: c.tx, src: 'switch', at: c.at };
			else if (s) devCounters[n] = { rx: s.rx_bytes, tx: s.tx_bytes };
		});
		/* the main line to the internet, where it is one port of a
		   swconfig switch that the port has to itself (model.lineChip,
		   #166), is counted by that port's chip, under the port's own
		   name among the devices'. It keeps its port while the switch
		   map is out (no answer says nothing of the port), for
		   CHIP_HOLD_MS since the map last named it */
		var sp = raw.hw && raw.hw.swports, up = m.uplink, own = st.chip;
		var kept = own && up && !up.chip && !raw.wiredOk && own.dev === up.statsDev && now - own.map < CHIP_HOLD_MS ? own : null;
		var chip = up ? up.chip || kept : null;
		var read = chip && sp && sp[chip.sw] ? sp[chip.sw][chip.num] || null : null;
		if (read) devCounters[chip.key] = { rx: read.rx, tx: read.tx, src: 'switch', at: read.at };
		var dr = model.rates(st.devPrev, devCounters, at);
		/* a poll without its reading keeps the last one, so that the
		   next rate is across both polls and not a start over */
		if (chip && !read && st.devPrev && st.devPrev[chip.key]) dr.next[chip.key] = st.devPrev[chip.key];
		st.devPrev = dr.next;
		if (Object.keys(dr.rates).length || !Object.keys(devCounters).length) st.devRates = dr.rates;

		/* station counters */
		var staCounters = Object.create(null), local = m.clients.filter(function(c) { return !c.ap; });
		/* a paired access point's stations have no counters here */
		/* src: whose counters (stationCounters), of which interface: never
		   iwinfo's bytes against the driver's, nor two associations' */
		/* 'none': the driver answered for it without its bytes: no sample
		   this poll, so no rate, and the next one it has starts over */
		local.forEach(function(c) {
			if (c.bytesFrom !== 'none') staCounters[c.mac] = { rx: c.rxBytes, tx: c.txBytes, src: counterId(c.bytesFrom, c.vlanIf || c.ifname) };
			if (c.bytesFrom) st.driverIfs[c.vlanIf || c.ifname] = true;
		});
		var was = st.staPrev, sr = model.rates(was, staCounters, at);
		st.staPrev = sr.next;
		if (Object.keys(sr.rates).length || !local.length) st.staRates = sr.rates;
		/* a poll that rates no one keeps the last rates, but never a
		   station's from another association (a lone client that moved
		   here, from another interface or from a paired access point),
		   nor one's without a sample */
		else local.forEach(function(c) { if (was && (!was[c.mac] || !sr.next[c.mac] || was[c.mac].src !== sr.next[c.mac].src)) delete st.staRates[c.mac]; });
		/* theirs: this poll's rates as the access point counts them */
		m.clients.forEach(function(c) { if (c.ap) { if (c.ap.rate) st.staRates[c.mac] = c.ap.rate; else delete st.staRates[c.mac]; } });

		/* A radio's and a network's traffic: their interfaces' counters,
		   and for the stations on the interface of a VLAN (#164) each
		   station's own: netifd lists such an interface, and so its
		   counters, only where netifd made it */
		var viaVlan = Object.create(null);
		local.forEach(function(c) {
			var r = c.vlanIf ? st.staRates[c.mac] : null, v = r ? viaVlan[c.ssidId] || (viaVlan[c.ssidId] = { rx: 0, tx: 0 }) : null;
			if (v) { v.rx += r.rx; v.tx += r.tx; }
		});
		function sum(list, ssids) {
			var rx = 0, tx = 0, ok = false;
			list.map(function(n) { return st.devRates[n]; }).concat(ssids.map(function(id) { return viaVlan[id]; })).forEach(function(r) {
				if (r) { rx += r.rx; tx += r.tx; ok = true; }
			});
			return ok ? { rx: rx, tx: tx } : null;
		}
		st.radioRates = Object.create(null);
		m.radios.forEach(function(r) { var v = sum(r.ifnames, r.ssids); if (v) st.radioRates[r.id] = v; });
		st.ssidRates = Object.create(null);
		m.ssids.forEach(function(s) { var v = s.ifname ? sum([ s.ifname ], [ s.id ]) : null; if (v) st.ssidRates[s.id] = v; });
		/* the uplink: the fast lane's own while it samples this uplink's
		   device; else (no uplink, a new device, the lane stopped) this poll's */
		/* by its switch port's chip (st.chip) from the port's first
		   reading: the kernel's rate of the line's device is not the
		   line's then (model.lineChip), so neither the fast lane's nor
		   this poll's is taken. A poll that brings no rate of the chip's
		   (no reading, the first one, a counter that went back) shows the
		   last one measured for this port, none before the first, never
		   another line's, for CHIP_HOLD_MS; then the line is the
		   kernel's again */
		var fresh = chip ? dr.rates[chip.key] || null : null, same = !!(own && chip && own.key === chip.key && own.dev === up.statsDev);
		/* since: when its rate was measured (the port taken, before the first); map: when the switch map last named the port */
		var held = !fresh && same && now - own.since < CHIP_HOLD_MS, named = kept ? own.map : now;
		if (fresh) st.chip = { key: chip.key, sw: chip.sw, num: chip.num, dev: up.statsDev, rate: fresh, since: now, map: named };
		else if (held) st.chip = { key: own.key, sw: own.sw, num: own.num, dev: own.dev, rate: own.rate, since: own.since, map: named };
		else if (read && !same) st.chip = { key: chip.key, sw: chip.sw, num: chip.num, dev: up.statsDev, rate: null, since: now, map: named };
		else st.chip = null;
		var upFast = !st.chip && fast && !!up && st.fastDev === up.statsDev;
		var upRate = st.chip ? st.chip.rate : upFast ? st.uplinkRate : model.lineRate(up, st.devRates);
		st.uplinkRate = upRate || null;

		/* throughput history (only for ticks that produced a rate: one
		   held over from an earlier poll is no new point) */
		if (upRate && !upFast && !held) this.pushNet(lineKey(up), at, upRate);
		/* the other lines to the internet: this poll's (the fast lane
		   samples the main one only) */
		this.extraLines(m).forEach(function(x) { var r = model.lineRate(x, st.devRates); if (r) self.pushNet(lineKey(x), at, r); });
		m.radios.forEach(function(r) { if (st.radioRates[r.id]) self.pushNet(r.id, at, st.radioRates[r.id]); });

		/* per-station history */
		m.clients.forEach(function(c) {
			var h = st.clientHist[c.mac] || (st.clientHist[c.mac] = []);
			var r = st.staRates[c.mac];
			series.push(h, [ at, c.signal != null ? -c.signal : NaN, r ? r.tx : NaN, r ? r.rx : NaN ], 10 * 60 * 1000, 150);
		});
		/* shown from here on: the client lane's rates where it rates (the
		   sums and histories above keep this poll's) */
		this.overRates(m);

		this.noteTraffic(raw.traffic);

		/* presence: new since the page opened, recently gone */
		var p = insight.presence(st.presence, m.clients, now, GONE_KEEP_MS,
			m.accessPoints.filter(function(a) { return a.state === 'ok'; }).map(function(a) { return a.id; }));
		/* A missing station list cannot establish departures or the initial baseline. */
		if (raw.wifiMissing) p.gone = st.gone.filter(function(g) {
			return now - g.at < GONE_KEEP_MS && !p.state.present[g.client.mac];
		});
		st.isNew = p.isNew;
		st.gone = p.gone;
		this.markOffline(m, raw, now);
		/* What is kept beyond this poll: who was there, so that later
		   ones are new, and the history, less what is gone, saved for
		   the next page load. Nothing of it from a first poll the device
		   did not answer (render; refresh takes in no such poll): that
		   one lists nobody, which would drop every saved history, write
		   that back, and make every client new at the first answer */
		if (!raw.lost) this.keepSeen(m, p.state, at, raw.wifiMissing);

		this.stickyGen(m);
		m.clients.forEach(function(c) { c.exp = insight.experience(c); c.firstSeen = p.state.firstSeen[c.mac]; c.isNew = !!p.isNew[c.mac]; });
		st.health = insight.health(m, { cpu: this.cpuShown(), uplinkRate: st.uplinkRate, temps: st.temps, crash: st.crash, quiet: this.quiet });
		st.summary = insight.summary(st.health);
		st.radioInsights = insight.radioInsights(m.radios, st.radioRates);
		st.talkers = this.talkers(m);
		this.m = m;
		this.lastRaw = raw;
		this.resolveMore(m);
		return m;
	},

	/* the part of a poll that lasts (ingest): who is there, and the
	   history as the next page load reads it, without a line gone for
	   longer than the chart shows or a station neither here nor lately
	   gone; per station 60 points, for 32 of them */
	keepSeen: function(m, seen, at, partial) {
		var st = this.st, lineKeys = m.uplinks.map(lineKey);
		/* Keep the last complete baseline, but prune transient clients even
		   when one interface stays unavailable for many polls. */
		if (!partial) st.presence = seen;
		var keep = function(mac) { return seen.firstSeen[mac] || (partial && st.presence && st.presence.firstSeen[mac]); };
		Object.keys(st.hist.net).forEach(function(k) {
			var h = st.hist.net[k];
			if (/^up:/.test(k) && lineKeys.indexOf(k) < 0 && !(h.length && h[h.length - 1][0] > at - WINDOW_MS)) delete st.hist.net[k];
		});
		Object.keys(st.clientHist).forEach(function(mac) {
			if (!keep(mac)) delete st.clientHist[mac];
		});
		Object.keys(st.bestStd).forEach(function(mac) {
			if (!keep(mac)) delete st.bestStd[mac];
		});
		if (partial && !st.presence) return;
		this.storeDirty = true;
		this.saveStore(false);
	},

	/* the history kept for the next page load, with what came since its
	   last write: when the page is hidden or left */
	watchStore: function() {
		var self = this;
		window.addEventListener('pagehide', function() { self.saveStore(true); });
		document.addEventListener('visibilitychange', function() { if (document.hidden) self.saveStore(true); });
	},

	saveStore: function(force) {
		var st = this.st, now = Date.now(), d = now - (this.storeAt || 0);
		if (!this.storeDirty || (!force && this.storeAt != null && d >= 0 && d < STORE_SAVE_MS)) return;
		var keepClients = {};
		Object.keys(st.clientHist).slice(0, 32).forEach(function(mac) {
			keepClients[mac] = st.clientHist[mac].slice(-60).filter(function(p) { return p.every(function(v) { return isFinite(v); }); });
		});
		writeStore({ sid: storeOwner(), net: st.hist.net, cpu: st.hist.cpu, mem: st.hist.mem, clients: keepClients });
		this.storeDirty = false;
		this.storeAt = now;
	},

	/* Wired-only: the wireless status answered and lists no radios. A
	   failed call proves nothing, and radios seen once keep the Wi-Fi
	   layout for the session, so one bad poll cannot reshuffle the page. */
	markWired: function(m, raw) {
		var st = this.st;
		if (raw && raw.wifi) {
			if (m.radios.length) st.wireless = true;
			else if (st.wireless !== true) st.wireless = false;
		}
		m.wired = st.wireless === false;
	},

	/* WireGuard: the tunnels of the poll's answer (wg: { reply, at } or
	   null), each handshake's age as of now by this browser's clock (as
	   LuCI's own page counts it), and each peer's rates between two
	   answers: the same answer again, between slow polls, is no sample.
	   A tunnel seen once keeps the tile for the session (m.wg), as radios
	   keep the Wi-Fi layout: an interface restarted is gone for a poll,
	   and the page is not rearranged for that */
	noteTunnels: function(m, wg, now) {
		var st = this.st, counters = Object.create(null);
		st.wg = model.wireguard(wg ? wg.reply : null, now / 1000);
		if (st.wg.length) st.wgSeen = true;
		m.wg = st.wgSeen === true;
		st.wg.forEach(function(t) {
			t.peers.forEach(function(p) { if (p.rx != null && p.tx != null) counters[t.name + ' ' + p.id] = { rx: p.rx, tx: p.tx }; });
		});
		var r = model.rates(st.wgPrev, counters, wg ? wg.at : now);
		st.wgPrev = r.next;
		if (Object.keys(r.rates).length || !Object.keys(counters).length) st.wgRates = r.rates;
	},

	/* The retry decision and the tile use the same reading, including
	   between polls where the reply (up to 256 rules to check) is kept. */
	readUpnp: function(u) {
		if (u !== this.upnpSource) {
			var r = u && u.reply ? model.upnp(u.reply) : null;
			this.upnpSource = u;
			this.upnpData = r && !r.failed ? { maps: r.maps, more: r.more, at: u.at } : null;
		}
		return this.upnpData || null;
	},

	/* UPnP: the maps of the poll's answer (upnp: { reply, at } or null),
	   whether the reply had more than were looked at, and when it came
	   in; or null where there is none to read (a failed call, a reply
	   not in the plugin's form, rules of which none can be read, the
	   plugin's own error in their place): not "no maps". The tile is
	   there from the page's first question (#205: a slow first answer
	   left the page without it, on every reload), reading until an
	   answer has come in (upnpReading), and then stays for the session
	   (m.upnp), as a tunnel keeps the WireGuard tile; it goes again only
	   where the first answer says the call is not there (upnpOff) */
	noteUpnp: function(m, u) {
		var st = this.st;
		st.upnp = this.readUpnp(u);
		st.upnpReading = !!u && !u.reply && !u.at;
		if (u) st.upnpSeen = true;
		else if (this.upnpOff === true) st.upnpSeen = false;
		m.upnp = st.upnpSeen === true;
	},

	/* The named devices in neither list (the model's offline), with what
	   this page still knows of each: when it was last listed since the
	   page opened (a wired host: when its bridge last heard it), and the
	   address it had then where the host hints give none now. A poll
	   (now) notes the named devices it lists; kept for the names there
	   are, so never more than those. While a bridge holds too many
	   entries to list, who is on its ports is not known, and nobody is
	   said to be offline. */
	markOffline: function(m, raw, now) {
		var aliases = this.aliases || {}, seen = this.st.named;
		if (now != null) {
			m.clients.concat(m.wiredHosts).forEach(function(c) {
				if (aliases[c.mac]) seen[c.mac] = { at: now - (typeof c.port === 'string' && c.seen > 0 ? c.seen * 1000 : 0), ip: (c.ips && c.ips[0]) || null };
			});
			Object.keys(seen).forEach(function(mac) { if (!aliases[mac]) delete seen[mac]; });
		}
		m.wifiMissing = !!(raw && raw.wifiMissing);
		m.wiredPartial = !!((raw && (raw.wiredPartial || raw.fdbCrowded)) || m.neighFull);
		m.clientsPartial = !!(m.wifiMissing || m.wiredPartial || (raw && raw.clientsPartial));
		if (m.clientsPartial) m.offline = [];
		m.offline.forEach(function(c) {
			var s = seen[c.mac];
			c.lastSeen = s ? s.at : null;
			if (s && s.ip && !c.ips.length) c.ips = [ s.ip ];
		});
	},

	/* The Ports tile exists on a device with two Ethernet ports or more
	   (model.ports; one port is on the path already, as the uplink's).
	   Two seen once keep the tile for the session (m.portsTile), as
	   radios keep the Wi-Fi layout: a poll whose device status failed
	   lists none, and the page is not rearranged for that */
	notePorts: function(m) {
		if (m.ports.length > 1) this.st.portsSeen = true;
		m.portsTile = this.st.portsSeen === true;
	},

	/* Provider tiles: the poll's answers (tiles: tileAnswers') -> the
	   tiles this page has (m.extra: their layout ids, 'x' and the
	   provider's id; not one whose first answer said it is not there)
	   and what each shows (st.ext[id]: { data, readable, state, at,
	   rates, hist }). data is model.tile's reading of the last answer,
	   readable that of the last one it could read (the tile's name, icon
	   and page stay while a later answer cannot be read); state 'wait'
	   before an answer, 'bad' for one it cannot read, 'gone' when the
	   last call failed and the last answer is TILE_RETRY_MS old (or there
	   is none), else 'ok'. A counter's rate between two answers, and a
	   trend item's values for the page: the same answer again (between
	   slow polls, or a model built again: rerender) is no sample */
	noteTiles: function(m, tiles, now) {
		var self = this, byTile = this.st.ext, ts = this.tileState;
		m.extra = [];
		Object.keys(tiles || {}).forEach(function(id) {
			/* cleared under Customize while the poll was out */
			if (self.tileIds && self.tileIds.indexOf(id) < 0) return;
			/* its first answer came after the poll's (which waits 2 s at
			   most) and said it is not there: no tile (buildProvided) */
			if (ts && ts[id] && ts[id].off) return;
			var a = tiles[id], t = byTile[id] || (byTile[id] = { data: null, readable: null, state: 'wait', at: 0, prev: null, rates: Object.create(null), hist: Object.create(null) });
			m.extra.push('x' + id);
			if (a.at && a.at !== t.at) {
				t.at = a.at;
				t.data = a.data || null;
				if (t.data) t.readable = t.data;
				var counters = Object.create(null), labels = Object.create(null);
				(t.data ? t.data.items : []).forEach(function(x) {
					labels[x.label] = true;
					if (x.rate) counters[x.label] = { rx: x.value, tx: 0 };
				});
				var r = model.rates(t.prev, counters, a.at);
				t.prev = r.next;
				t.rates = r.rates;
				(t.data ? t.data.items : []).forEach(function(x) {
					var v = x.rate ? (r.rates[x.label] ? r.rates[x.label].rx / 8 : null) : x.value;
					if (x.trend && v != null) series.push(t.hist[x.label] || (t.hist[x.label] = []), [ a.at, v ], WINDOW_MS, HIST_MAX);
				});
				Object.keys(t.hist).forEach(function(k) { if (!labels[k]) delete t.hist[k]; });
			}
			t.state = !a.at ? (a.failed ? 'gone' : 'wait') : !t.data ? 'bad' : a.failed && !(now - a.at < TILE_RETRY_MS) ? 'gone' : 'ok';
		});
	},

	/* The generation shown is the best standard a station used this
	   session: single frames (management, retries) go out at legacy
	   rates and would make the badge flicker. */
	stickyGen: function(m) {
		var best = this.st.bestStd, order = [ 'legacy', 'HT', 'VHT', 'HE', 'EHT' ];
		m.clients.forEach(function(c) {
			var cur = order.indexOf(c.std), prev = order.indexOf(best[c.mac]);
			if (prev > cur) { c.std = best[c.mac]; c.gen = wifi.genName(c.std, c.band); }
			else if (cur >= 0) best[c.mac] = c.std;
		});
	},

	pushNet: function(key, at, r) {
		var h = this.st.hist.net[key] || (this.st.hist.net[key] = []);
		series.push(h, [ at, r.rx, r.tx ], WINDOW_MS, histMax(key));
	},

	/* ------------------------------------------------------- fast lane */

	/* the fast lane answered within the last three of its periods: until
	   then (or if it stops) the full poll samples CPU and the uplink */
	fastLive: function() {
		return !!(this.st.fastAt && Date.now() - this.st.fastAt < FAST_S * 3000);
	},

	/* every FAST_S: CPU from /proc/stat and the uplink device's counters,
	   with their own previous samples, so the two lanes never mix */
	/* one fast sample at a time: the lane's tick and the first reading's
	   early second sample (cpuSoon) share a call in flight, so no older
	   reply lands after a newer one */
	refreshFast: function() {
		var self = this;
		if (this.fastBusy) return this.fastBusy;
		var p = this.fastSample(), done = function() { if (self.fastBusy === p) self.fastBusy = null; };
		this.fastBusy = p;
		p.then(done, done);
		return p;
	},

	fastSample: function() {
		var self = this, st = this.st, up = this.m && this.m.uplink;
		/* the line counted by its switch port's chip is the full poll's
		   (ingest, st.chip): this lane reads the kernel's counters */
		var dev = (up && !st.chip && up.statsDev) || null;
		/* the line's device, then the VLANs that come off it (model.lineVlans) */
		var devs = dev ? [ dev ].concat(up.minus || []) : [];
		if (document.hidden || !this.el || this.idle()) return Promise.resolve();
		return Promise.all([ L.resolveDefault(callRead('/proc/stat'), '') ].concat(devs.map(function(n) {
			return L.resolveDefault(callDev(n), null);
		}))).then(function(r) {
			/* rates from the browser's clock, samples on the device's timeline */
			var now = Date.now(), at = now + (st.skew || 0), changed = false;
			/* as it is now: a full poll may have given the line to the
			   chip, or made another device the line, while this lane's
			   answer was out: its rate is not the line's then */
			var cur = self.m && self.m.uplink, byChip = !!st.chip, mine = !byChip && !!dev && !!cur && cur.statsDev === dev;
			/* back after a pause (a hidden tab) or on another device: start
			   over, so the first reading isn't an average over the gap */
			if (!self.fastLive() || st.fastDev !== dev) { st.fastStat = null; st.fastPrev = null; }
			/* no uplink, or another device: no rate until this one has two samples */
			if (!byChip && st.fastDev !== (dev || null) && st.uplinkRate) { st.uplinkRate = null; changed = true; }
			st.fastDev = dev || null;
			var stat = model.parseStat(r[0]);
			if (stat) {
				var cpu = model.cpuUsage(st.fastStat, stat);
				if (cpu) { self.keepCpu(cpu, now); series.push(st.hist.cpu, [ at, cpu.pct ], WINDOW_MS, HIST_FAST); changed = true; }
				/* no reading yet on this page: the second sample a second
				   after this one, not at the lane's next tick */
				else if (!st.cpuMeasured && !self.cpuSoon)
					self.cpuSoon = window.setTimeout(function() { self.cpuSoon = 0; self.refreshFast(); }, CPU_FIRST_MS);
				if (!st.fastStat || stat.all.total !== st.fastStat.all.total) st.fastStat = stat;
				st.cores = stat.cores.length || st.cores;
			}
			var s = r[1] && r[1].statistics, counters = Object.create(null);
			devs.forEach(function(n, i) { var c = r[1 + i] && r[1 + i].statistics; if (c) counters[n] = { rx: c.rx_bytes, tx: c.tx_bytes }; });
			var dr = model.rates(st.fastPrev, counters, now), rate = model.lineRate(up, dr.rates);
			st.fastPrev = dr.next;
			if (rate && mine) { st.uplinkRate = rate; self.pushNet(lineKey(up), at, st.uplinkRate); changed = true; }
			/* both answered: the full poll leaves CPU and the uplink to this lane */
			if (stat && (!dev || s)) st.fastAt = now;
			if (changed) self.paintFast();
		});
	},

	/* the CPU reading to show: the last one; before the first, once the
	   first sample is in (the second follows within CPU_FIRST_MS), 0 % on
	   every core rather than a dash; null while the router has given no
	   sample at all */
	cpuShown: function() {
		var st = this.st, zero = [];
		if (st.cpu) return st.cpu;
		if (!(st.cores > 0)) return null;
		for (var i = 0; i < st.cores; i++) zero.push(0);
		return { pct: 0, cores: zero };
	},

	/* a CPU reading: shown, and kept for the next page (heldCpu) */
	keepCpu: function(cpu, now) {
		var d = now - (this.cpuSavedAt || 0);
		this.st.cpu = cpu;
		this.st.cpuMeasured = true;
		if (!(d >= 0 && d < CPU_SAVE_MS)) { this.cpuSavedAt = now; writeCpu({ pct: cpu.pct, cores: cpu.cores, t: now }); }
	},

	/* what a fast sample moves: the cards, the verdict, the path's uplink
	   wire and backdrop, the System tile's CPU, the throughput chart */
	paintFast: function() {
		var st = this.st;
		if (!this.m || !this.el || !this.el.root) return;
		st.health = insight.health(this.m, { cpu: this.cpuShown(), uplinkRate: st.uplinkRate, temps: st.temps, crash: st.crash, quiet: this.quiet });
		st.summary = insight.summary(st.health);
		this.paintHead();
		this.paintHealth();
		if (this.hero) this.updateHero();
		this.paintSystem();
		this.paintChart();
	},

	/* ----------------------------------------------------- client lane */

	/* Client rates every 2 s (fastRates), Low-power router off, and the
	   lane answered within the last three of its periods: until then (or
	   when it stops) the full poll's rates are shown */
	ratesLive: function() {
		return fastRates() && !lowPower() && !!(this.st.ratesAt && Date.now() - this.st.ratesAt < FAST_S * 3000);
	},

	/* every FAST_S where picked: the counters of what ratesWant names,
	   rated by the browser's clock over the lane's own previous samples
	   (st.ratesPrev), never mixed with the poll's. One call at a time;
	   nothing in a hidden tab, under Low-power router or during the wait
	   after a slow answer */
	refreshRates: function() {
		var self = this, st = this.st, m = this.m, asked = Date.now(), w = this.ratesWait;
		if (this.ratesCall) return this.ratesCall;
		if (!fastRates() || lowPower() || document.hidden || !this.el || !m || (w && asked >= w.from && asked < w.until)) return Promise.resolve();
		/* the traffic add-on too, where its last answer (one left from
		   before taken in first) says it reads faster than the poll asks
		   (every: the window it really reads by, 2 s with this pick saved
		   for every browser, longer where a read is slow); never waited
		   for, its answer shown when it comes (trafficCame) */
		this.trafficCame();
		this.takeTraffic(!!st.traffic && st.traffic.every < POLL_S * 1000);
		var want = this.ratesWant(m);
		if (!want.ifs.length && !want.ports.length) return Promise.resolve();
		var p = this.ratesCall = Promise.all(want.ifs.map(function(n) { return L.resolveDefault(callAssoc(n), null); }).concat(want.ports.map(function(n) {
			return L.resolveDefault(callDev(n), null);
		}))).then(function(r) {
			var at = Date.now(), wait = slowWait(at - asked, RATES_SLOW_MS), counters = Object.create(null);
			self.ratesWait = wait ? { from: at, until: at + wait } : null;
			/* a station's counters from the interface the poll listed it on,
			   iwinfo's, by that (src): another starts it over (model.rates) */
			want.ifs.forEach(function(n, i) {
				(Array.isArray(r[i]) ? r[i] : []).forEach(function(s) {
					var mac = s && names.normMac(s.mac), rx = s && s.rx ? s.rx.bytes : null, tx = s && s.tx ? s.tx.bytes : null;
					if (mac && want.on[mac] === n && typeof rx === 'number' && typeof tx === 'number') counters[mac] = { rx: rx, tx: tx, src: counterId(null, n) };
				});
			});
			want.ports.forEach(function(n, i) {
				var s = r[want.ifs.length + i] && r[want.ifs.length + i].statistics;
				if (s) counters['dev ' + n] = { rx: s.rx_bytes, tx: s.tx_bytes };
			});
			/* back after a pause or a wait: start over, so the first rate is
			   no average over the gap */
			if (!self.ratesLive()) st.ratesPrev = null;
			var rr = model.rates(st.ratesPrev, counters, at);
			st.ratesPrev = rr.next;
			if (Object.keys(counters).length) st.ratesAt = at;
			st.laneRates = rr.rates;
			if (!Object.keys(rr.rates).length) return;
			self.overRates(self.m);
			self.paintRates();
		});
		var done = function() { if (self.ratesCall === p) self.ratesCall = null; };
		p.then(done, done);
		return p;
	},

	/* What the lane reads: the interface each of this router's Wi-Fi
	   clients is listed on (on: MAC -> that interface), and the ports of
	   the wired hosts alone on one (portRate's), which the kernel counts:
	   none on a page that has had a switch chip's counters (askSwitch, the
	   poll's alone), nor a line's port. No station of an interface where a
	   poll on this page had one the driver answered for (st.driverIfs,
	   noted before any lane step reads that poll's list; stationCounters:
	   iwinfo has 0 for them): those are the poll's, also after a poll
	   whose call for them failed and handed over iwinfo's 0, which are not
	   their traffic. RATES_MAX calls at most */
	ratesWant: function(m) {
		var self = this, st = this.st, on = Object.create(null), ifs = [], ports = [];
		m.clients.forEach(function(c) {
			var n = c.ap ? null : c.vlanIf || c.ifname;
			if (!n || st.driverIfs[n]) return;
			on[c.mac] = n;
			if (ifs.indexOf(n) < 0) ifs.push(n);
		});
		if (!this.hwGot) (m.wiredHosts || []).forEach(function(c) {
			var p = c.port, prev = typeof p === 'string' && st.devPrev ? st.devPrev[p] : null;
			if (prev && !prev.src && !c.ap && !c.shared && !c.mixed && !self.linePort(p, m) && ports.indexOf(p) < 0) ports.push(p);
		});
		ifs = ifs.slice(0, RATES_MAX);
		return { on: on, ifs: ifs, ports: ports.slice(0, RATES_MAX - ifs.length) };
	},

	/* the client lane's last rates in place of the poll's while it rates
	   (ratesLive): the same counters over a shorter step. A station's only
	   where the poll lists it as the lane read it (counterId: the same
	   interface, iwinfo's counters); a port's only while no switch chip
	   has counted on this page */
	overRates: function(m) {
		var st = this.st, r = st.laneRates, prev = st.ratesPrev, chip = this.hwGot;
		if (!r || !m || !this.ratesLive()) return;
		m.clients.forEach(function(c) {
			if (!c.ap && r[c.mac] && prev && prev[c.mac] && prev[c.mac].src === counterId(c.bytesFrom, c.vlanIf || c.ifname)) st.staRates[c.mac] = r[c.mac];
		});
		if (!chip) Object.keys(r).forEach(function(k) { if (k.indexOf('dev ') === 0) st.devRates[k.slice(4)] = r[k]; });
	},

	/* what a lane sample moves: the Clients list, Top talkers and a
	   client's details */
	paintRates: function() {
		var d = this.ui && this.ui.drawer;
		if (!this.m || !this.el || !this.el.root) return;
		this.st.talkers = this.talkers(this.m);
		this.paintClients();
		this.paintTalkers();
		if (d && d.kind === 'client') this.paintDrawer();
	},

	/* names beyond what one poll carries: reverse DNS once per new
	   address, mDNS every minute when present, the vendor table once;
	   for Wi-Fi clients and wired hosts alike */
	resolveMore: function(m) {
		var st = this.st, self = this, now = Date.now();
		var ips = [], all = m.clients.concat(m.wiredHosts || []);
		/* who holds each address now (the first to list it) */
		var held = st.rdnsHeld = Object.create(null);
		all.forEach(function(c) { c.ips.forEach(function(ip) { if (!(ip in held)) held[ip] = c.mac; }); });
		/* answers are kept, but only for addresses still in use once
		   there are many */
		if (Object.keys(st.rdns).length > 1024) {
			var keep = Object.create(null);
			Object.keys(held).forEach(function(ip) { if (ip in st.rdns) keep[ip] = st.rdns[ip]; });
			st.rdns = keep;
		}
		/* an answer { name, mac, at } (a name or '') is the client's that
		   held the address when it was asked (names.resolve gives it to
		   no other), for RDNS_MS: an address is asked again after that,
		   and at once when another client has it */
		Object.keys(held).forEach(function(ip) {
			var e = st.rdns[ip], age = e ? now - e.at : -1;
			if (!(e && e.mac === held[ip] && age >= 0 && age < RDNS_MS) && ips.length < 64) ips.push(ip);
		});
		if (ips.length && !st.rdnsBusy && !st.rdnsOff) {
			st.rdnsBusy = true;
			/* its holder's last name stays while an address is asked
			   again, and no longer: the answer, or none, replaces it */
			ips.forEach(function(ip) {
				var e = st.rdns[ip];
				st.rdns[ip] = { name: e && e.mac === held[ip] ? e.name : '', mac: held[ip], at: now };
			});
			/* rpcd-mod-rrdns is optional: when the object or the grant is
			   missing the first call says so and reverse DNS stays off:
			   ubus' "not found" (4) or "permission denied" (6) in the
			   reply, or uhttpd's own -32000 (no object) or -32002 (access
			   denied). Anything else, a timeout (-32003) or a network
			   error among them, only skips this batch */
			callRrdns(ips, 1500, 1000).catch(function(e) {
				if (/ubus code [46]\b|error -3200[02]\b/.test(String(e && e.message))) st.rdnsOff = true;
				return null;
			}).then(function(res) {
				var hit = false;
				/* lookups are off from here on (no object, no grant):
				   nothing is asked again, so no answer is kept, of this
				   batch or of the ones before it */
				if (st.rdnsOff) {
					hit = Object.keys(st.rdns).some(function(ip) { return !!st.rdns[ip].name; });
					st.rdns = Object.create(null);
				}
				ips.forEach(function(ip) {
					var e = st.rdns[ip];
					if (!e || e.mac !== held[ip]) return;
					/* the address changed hands while this was asked: the
					   answer is the last holder's, and the next poll asks */
					if (st.rdnsHeld[ip] !== e.mac) { delete st.rdns[ip]; return; }
					/* a call that failed is no name either: the last one
					   was shown while this was asked, not beyond it */
					var name = (res && typeof res === 'object' && Object.prototype.hasOwnProperty.call(res, ip) && typeof res[ip] === 'string') ? res[ip] : '';
					if (name !== e.name) hit = true;
					e.name = name;
					e.at = Date.now();
				});
				if (hit) self.rerender();
			}).finally(function() { st.rdnsBusy = false; });
		}
		if (!st.mdnsOff && Date.now() - st.mdnsAt > 60000) {
			st.mdnsAt = Date.now();
			L.resolveDefault(callMdns(), null).then(function(r) { self.applyMdns(r); });
		}
		var wantVendor = all.some(function(c) { return c.nameSource === 'mac'; });
		if (wantVendor) this.loadOui();
	},

	/* the vendor table, once */
	loadOui: function() {
		var st = this.st, self = this;
		if (st.oui || st.ouiLoading) return;
		st.ouiLoading = true;
		L.require('vantage.oui').then(function(mod) { st.oui = mod; self.rerender(); }).catch(function() {});
	},

	/* rebuild the model from the last replies (names changed) */
	rerender: function() {
		if (!this.lastRaw) return;
		var st = this.st, raw = this.lastRaw;
		var m = model.build(this.modelInput(raw));
		this.markWired(m, null);
		m.wg = st.wgSeen === true;
		this.markOffline(m, raw, null);
		this.notePorts(m);
		m.upnp = st.upnpSeen === true;
		/* the provider tiles from the poll's answers again: no new sample */
		this.noteTiles(m, raw.provided, Date.now());
		this.stickyGen(m);
		m.clients.forEach(function(c) { c.exp = insight.experience(c); c.firstSeen = st.presence && st.presence.firstSeen[c.mac]; c.isNew = !!st.isNew[c.mac]; });
		st.talkers = this.talkers(m);
		st.health = insight.health(m, { cpu: this.cpuShown(), uplinkRate: st.uplinkRate, temps: st.temps, crash: st.crash, quiet: this.quiet });
		st.summary = insight.summary(st.health);
		this.m = m;
		this.paint();
	},

	refresh: function() {
		var self = this;
		if (document.hidden) { this.st.paused = true; this.paintLive(); return Promise.resolve(); }
		/* back from a hidden tab: CPU starts over, rather than read as the
		   average over the time nobody was looking */
		if (this.st.paused) { this.st.stat = null; this.st.paused = false; this.paintLive(); }
		/* one at a time; and none within 2 s of the last one's start (load()
		   has just asked for all of it, and a poll loop that starts runs what
		   it holds at once), or, idle (Low-power router), within
		   LOW_IDLE_POLL_MS; a clock stepped back counts as time gone */
		var since = Date.now() - (this.fullAt || 0);
		if (this.fetching || (since >= 0 && since < (this.idle() ? LOW_IDLE_POLL_MS : 2000))) return Promise.resolve();
		this.fullAt = Date.now();
		this.fetching = true;
		return this.fetch().then(function(raw) {
			/* the device did not answer: what is shown stays, as old as
			   it is (paintLive), instead of the defaults of a poll that
			   read nothing */
			if (raw.lost) throw new Error('no answer');
			self.ingest(raw);
			self.st.lastOk = Date.now();
			self.st.lastErr = null;
			self.paint();
		}).catch(function(err) {
			self.st.lastErr = err;
			self.paintLive();
		}).then(function() { self.fetching = false; });
	},

	/* Low-power router, and nobody has touched the page for LOW_IDLE_MS */
	idle: function() {
		return lowPower() && Date.now() - (this.inputAt || 0) > LOW_IDLE_MS;
	},

	/* input: the page is watched; back from idle, live at once (unless
	   LuCI's refresh is paused: its resume asks) */
	noteInput: function() {
		var was = this.idle();
		this.inputAt = Date.now();
		if (was && (typeof poll.active !== 'function' || poll.active())) this.refresh();
	},

	/* Low-power router switched (the theme's Appearance): the still
	   picture reduced motion has (app.css .vt-low: busy wires as a still
	   dotted line, no flow dots) and no backdrop; the pick stays for when
	   it is off */
	applyPower: function() {
		var low = lowPower();
		if (this.el && this.el.root) this.el.root.classList.toggle('vt-low', low);
		if (this.backdrop) { this.backdrop.style(low ? 'none' : this.backdropStyle); this.kickMotion(); }
		this.paintWireState();
		this.paintLive();
	},

	/* Speed units (the theme's Appearance): fmt reads them, and a page
	   that is built paints again in the unit picked (UNITS_EVENT), the
	   health cards with it: their texts are made when the data comes in */
	applyUnits: function() {
		fmt.setSpeedUnits(speedUnits());
		if (this.el && this.el.root) this.rehealth();
	},

	/* ----------------------------------------------------------- render */

	render: function(data) {
		var self = this;
		this.initState(data);
		/* a late UPnP answer that came in while load() waited on its other calls */
		if (data.raw && data.raw.upnp && !data.raw.upnp.reply && !data.raw.upnp.at && this.upnpAsks === true) data.raw.upnp = this.upnpHas();
		/* before the first texts are made and the first build: the rates
		   read in the picked unit */
		this.applyUnits();
		this.ingest(data.raw);
		/* a first poll the device did not answer is no live page */
		if (data.raw && data.raw.lost) this.st.lastErr = new Error('no answer');
		else this.st.lastOk = Date.now();

		this.el = {};
		/* .vt-body is the size container for the layout; the drawer stays
		   outside it (a size container would trap position: fixed) */
		var root = E('div', { 'class': 'vt-app', 'id': 'vt-app' }, [
			E('div', { 'class': 'vt-body' }, [
				this.buildNews(),
				this.buildHead(),
				this.el.health = E('div', { 'class': 'vt-health', 'role': 'group', 'aria-label': _('Health checks', 'vantage') }),
				this.buildEditBar(),
				this.el.grid = E('div', { 'class': 'vt-grid vt-grid-wait' }, [].concat(this.buildTiles()))
			]),
			this.buildDrawer()
		]);
		this.el.root = root;
		root.classList.toggle('vt-low', lowPower());
		this.clock = { raf: 0, timer: 0, last: 0 };
		/* wires follow the nodes' geometry: redrawn when the path or a
		   node changes size (observer callbacks run after layout, so the
		   reads there force nothing), never on a poll that moves nothing */
		if (window.ResizeObserver) this.wireRo = new ResizeObserver(function() { self.drawWires(); });
		this.watchPath();

		this.paint();
		kit.applyPrivate(root, kit.readPrivate());

		/* the fast lane first: a poll loop that starts here runs what it
		   holds at once, and load() has just asked for everything the full
		   poll would; the fast lane's first run only takes CPU's baseline,
		   after the page's own requests, so its first reading (at FAST_S)
		   is not the router building this page (#101) */
		this.inputAt = this.fullAt = Date.now();
		poll.add(L.bind(this.refreshFast, this), FAST_S);
		/* the client rates' lane, which asks nothing unless picked (its
		   calls go out with the fast lane's) */
		poll.add(L.bind(this.refreshRates, this), FAST_S);
		poll.add(L.bind(this.refresh, this), POLL_S);
		window.addEventListener('vantage:power', function() { self.applyPower(); });
		/* the theme's palette asks what fits its query */
		window.addEventListener(SEARCH_EVENT, function(ev) {
			var d = ev.detail;
			if (d && typeof d.add === 'function') d.add(self.searchEntries(d.query));
		});
		window.addEventListener('vantage:units', function() { self.applyUnits(); });
		window.addEventListener('vantage:unfocused', function() { self.paintLive(); });
		[ 'pointerdown', 'pointermove', 'keydown', 'wheel', 'touchstart', 'focus' ].forEach(function(t) {
			window.addEventListener(t, function() { self.noteInput(); }, { passive: true });
		});
		this.focused = typeof document.hasFocus !== 'function' || document.hasFocus();
		window.addEventListener('blur', function() { self.focused = false; self.paintLive(); });
		window.addEventListener('focus', function() { self.focused = true; self.paintLive(); });
		this.watchStore();
		document.addEventListener('visibilitychange', function() {
			/* the tab shown again: someone is looking */
			if (!document.hidden) self.inputAt = Date.now();
			if (!document.hidden && self.st.paused && poll.active()) self.refresh();
			else self.paintLive();
		});
		/* LuCI's refresh paused or resumed from its indicator; on resume
		   CPU starts over, rather than read as the average over the pause */
		document.addEventListener('poll-stop', function() { window.setTimeout(function() { self.paintLive(); }, 0); });
		document.addEventListener('poll-start', function() { self.st.stat = null; self.paintLive(); });
		document.addEventListener('keydown', L.bind(this.handleKey, this));
		window.setInterval(function() { self.paintLive(); }, 1000);
		if (window.ResizeObserver) {
			var ro = new ResizeObserver(function() { self.scheduleLayout(); });
			ro.observe(this.el.grid);
			/* and a provider's tile made later (addProvided) */
			this.tileRo = ro;
			this.tileList.forEach(function(id) {
				ro.observe(self.tiles[id]);
				/* a held min-height keeps the tile's box still while its
				   content changes: watch the content as well */
				Array.prototype.forEach.call(self.tiles[id].children, function(c) { if (!c.classList.contains('vt-ov')) ro.observe(c); });
			});
		}
		if (window.matchMedia) {
			var motion = window.matchMedia('(prefers-reduced-motion: reduce)');
			if (motion.addEventListener) motion.addEventListener('change', function() { self.paintWireState(); });
		}
		window.addEventListener('resize', function() { self.scheduleLayout(); });
		/* a font that arrives after the first layout can widen axis labels
		   without changing tile heights */
		if (document.fonts && document.fonts.ready && typeof document.fonts.ready.then === 'function')
			document.fonts.ready.then(function() { self.fitAxis(); });
		window.addEventListener('hashchange', function() { self.openFromHash(); });
		window.requestAnimationFrame(function() { if (!self.wireRo) self.drawWires(); self.openFromHash(); });
		return root;
	},

	paint: function() {
		this.addProvided();
		this.el.root.classList.toggle('vt-wired', !!this.m.wired);
		this.paintHead();
		this.paintHealth();
		this.paintHero();
		this.paintSystem();
		this.paintChart();
		this.paintRadios();
		this.paintClients();
		this.paintTalkers();
		this.paintSsids();
		this.paintWireguard();
		this.paintPorts();
		this.paintUpnp();
		this.paintTiles();
		this.paintDrawer();
		this.paintLive();
		if (!this.wireRo) this.scheduleWires();
		/* the tiles' ResizeObserver lays out again when a tile changes
		   size, so a poll lays out only when the tile set may change (the
		   first one, wired or not, a WireGuard tunnel or none, ports or
		   none, the provider tiles, UPnP's status or none); one that
		   changes nothing measures nothing */
		var extra = (this.m.extra || []).join(' ');
		if (this.laidWired !== !!this.m.wired || this.laidWg !== !!this.m.wg || this.laidPorts !== !!this.m.portsTile || this.laidExtra !== extra || this.laidUpnp !== !!this.m.upnp) {
			this.laidWired = !!this.m.wired; this.laidWg = !!this.m.wg; this.laidPorts = !!this.m.portsTile; this.laidExtra = extra; this.laidUpnp = !!this.m.upnp;
			this.scheduleLayout();
		}
	},

	/* ------------------------------------------------------------- head */

	/* "Vantage 1.1.0: what's new" (newsDue), in the look of the details'
	   notes. Above the head, so outside the grid: the layout measures the
	   grid's width and its tiles, and closing the line moves the page up
	   as a whole. Followed counts a middle click too (a new tab). */
	buildNews: function() {
		var el = this.el;
		if (!newsDue()) return '';
		function seen() { writeSeen(VERSION); el.news.hidden = true; }
		function followed(ev) { if (ev.type === 'click' || ev.button === 1) seen(); }
		el.news = E('div', { 'class': 'vt-banner vt-banner-muted vt-news' }, [
			icon('info'),
			E('a', { 'class': 'vt-link', 'href': NEWS_URL, 'target': '_blank', 'rel': 'noopener noreferrer', 'click': followed, 'auxclick': followed }, [
				_('Vantage %s: what\'s new').format(VERSION) ]),
			E('button', { 'type': 'button', 'class': 'vt-icon-action', 'aria-label': _('Close'), 'title': _('Close'),
				'click': function() { seen(); el.layoutBtn.focus(); } }, [ icon('close') ])
		]);
		return el.news;
	},

	buildHead: function() {
		var el = this.el;
		return E('header', { 'class': 'vt-head' }, [
			el.orb = E('span', { 'class': 'vt-orb' }, [ E('span', { 'class': 'vt-orb-core' }) ]),
			E('div', { 'class': 'vt-head-text' }, [
				el.headline = E('h2', { 'class': 'vt-headline' }),
				el.subline = E('p', { 'class': 'vt-subline' })
			]),
			el.live = E('div', { 'class': 'vt-livepill', 'role': 'status', 'aria-live': 'off' }, [
				E('span', { 'class': 'vt-live-beat' }),
				el.liveText = E('span', { 'class': 'vt-live-text' })
			]),
			el.privateBtn = kit.privateButton(function() { return el.root; }),
			el.layoutBtn = E('button', { 'type': 'button', 'class': 'vt-btn vt-btn-ghost vt-layout-btn', 'aria-pressed': 'false',
				'title': _('Customize the dashboard'), 'click': L.bind(function() { this.setEditing(!this.editing, this.viewFailed); }, this) }, [
				icon('layout'), E('span', {}, [ _('Customize') ])
			])
		]);
	},

	/* the device and its clients; the firmware is in the System tile */
	paintHead: function() {
		/* this device's own: a paired access point's stations are on its branch */
		var s = this.st.summary, clients = this.m.clients.filter(function(c) { return !c.ap && !c.peer; }).length;
		this.el.orb.className = 'vt-orb vt-orb-' + s.level;
		/* the Vantage theme's refresh dot pulses fast in the same colour
		   while something needs attention (vantage.css), and its tab
		   title says how many things do (menu-vantage.js alertMark) */
		var needs = s.level === 'warn' || s.level === 'err';
		document.documentElement.setAttribute('data-vt-alert', needs ? s.level : '');
		document.documentElement.setAttribute('data-vt-alert-count', needs && s.count > 0 ? String(s.count) : '');
		var headline = s.headline;
		if (!needs && this.m.clientsPartial) headline = _('Client list incomplete');
		else if (!needs && this.m.accessPoints && this.m.accessPoints.length) headline = _('This device looks healthy');
		txt(this.el.headline, headline);
		/* the hostname is covered by Hide details for screenshots */
		var d = this.m.device, parts = this.identity(d).concat(
			this.m.clientsPartial ? [ _('Some devices may be missing') ] :
			this.m.wired ? [] : [ clients === 1 ? _('1 local Wi-Fi client') : _('%d local Wi-Fi clients').format(clients) ]);
		var host = d.hostname && d.hostname !== d.model ? parts.indexOf(d.hostname) : -1;
		if (host < 0) txt(this.el.subline, parts.join('  ·  '));
		else patch(this.el.subline, parts.reduce(function(out, p, i) { return out.concat(i ? [ '  ·  ' ] : [], [ i === host ? kit.sens(p) : p ]); }, []));
	},

	/* model and hostname, or the one of them that holds the other
	   ("Example AX3000", "example-ax3000"), compared in lower case on
	   letters and digits only */
	identity: function(d) {
		/* letters and digits of any script, as the theme's host chip compares them */
		var key = function(v) { return String(v || '').toLowerCase().replace(/[^\p{L}\p{N}]+/gu, ''); };
		var a = key(d.model), b = key(d.hostname);
		if (a && b && a.indexOf(b) >= 0) return [ d.model ];
		if (a && b && b.indexOf(a) >= 0) return [ d.hostname ];
		return [ d.model, d.hostname ].filter(Boolean);
	},

	paintLive: function() {
		if (!this.el || !this.el.live) return;
		var st = this.st, state, label;
		/* LuCI's own refresh can be paused (its indicator in the header) */
		var stopped = typeof poll.active === 'function' && !poll.active();
		if (st.paused || document.hidden || stopped) { state = 'paused'; label = stopped && !document.hidden ? _('Paused') : _('Paused while hidden'); }
		/* with the age of what is shown: the last poll the device answered */
		else if (st.lastErr) { state = 'err'; label = _('Reconnecting…', 'vantage') + (st.lastOk ? ' · ' + fmt.ago(Date.now() - st.lastOk) : ''); }
		else { state = 'ok'; label = _('Live') + ' · ' + fmt.ago(Date.now() - st.lastOk); }
		this.el.live.className = 'vt-livepill vt-live-' + state;
		/* the Vantage theme's refresh dot pulses fast and amber while this
		   reconnects (vantage.css) */
		document.documentElement.setAttribute('data-vt-live', state);
		/* the Vantage theme's poll indicator already says the page is
		   live, or that its refresh is paused: then this pill shows only
		   when neither */
		this.el.live.hidden = (state === 'ok' || stopped) && vantageTheme();
		this.el.live.setAttribute('title', label);
		txt(this.el.liveText, label);
		this.setMotion(state !== 'paused' && (this.focused !== false || movesUnfocused()) && !lowPower());
	},

	/* Nothing moves while the page is paused or another window has the
	   focus (the numbers still update; with Motion when not in focus on,
	   the focus stops nothing): the status circle's ring and the
	   live beat (app.css, .vt-still), the flow dots stay where they are
	   and the backdrop keeps its last frame. A moving part keeps the
	   browser drawing every frame. */
	setMotion: function(on) {
		if (this.motionOn === on) return;
		this.motionOn = on;
		if (this.el && this.el.root) this.el.root.classList.toggle('vt-still', !on);
		if (this.backdrop) this.backdrop.pause(!on);
		this.syncDots();
		/* the clock stops (or starts) with what it moves: the backdrop, stepped dots */
		this.kickMotion();
	},

	/* ----------------------------------------------------- motion clock */

	/* is there anything for the clock to move? */
	motionBusy: function() {
		var c = this.clock, map = this.wireMap || {};
		if (!c || !this.motionOn) return false;
		if (this.backdrop && this.backdrop.wants()) return true;
		return STEP_DOTS && Object.keys(map).some(function(k) { return map[k].steps.length > 0; });
	},

	/* start the clock when it has work and is not running; it stops by
	   itself when the work is gone */
	kickMotion: function() {
		var self = this, c = this.clock;
		if (!c || c.raf || c.timer || !this.motionBusy()) return;
		c.last = 0;
		c.raf = window.requestAnimationFrame(function(t) { self.tickMotion(t); });
	},

	tickMotion: function(t) {
		var self = this, c = this.clock;
		c.raf = 0;
		if (!this.motionBusy()) { c.last = 0; return; }
		/* the first tick after a rest, or a frame the browser held back
		   (a hidden tab), moves nothing far */
		var dt = c.last ? Math.min(t - c.last, 4 * MOTION_MS) : 0;
		c.last = t;
		this.stepMotion(dt, t);
		var period = this.backdrop && this.backdrop.wants() ? this.backdrop.period() : MOTION_MS;
		/* the wait ends a little early, the browser's next frame is the one */
		c.timer = window.setTimeout(function() {
			c.timer = 0;
			if (!c.raf) c.raf = window.requestAnimationFrame(function(t) { self.tickMotion(t); });
		}, Math.max(0, period - 12));
	},

	/* dt ms on: the dots at their wires' speeds (STEP_DOTS), the
	   backdrop's frame; then the theme's clock (vantage:tick) */
	stepMotion: function(dt, t) {
		var map = this.wireMap || {};
		if (STEP_DOTS) Object.keys(map).forEach(function(k) {
			var g = map[k], rate = wires.rate(g.speed);
			g.steps.forEach(function(x) { stepAnim(x, dt * rate); });
		});
		if (this.backdrop) this.backdrop.frame(t);
		var ev = null;
		try { ev = new CustomEvent(MOTION_EVENT, { detail: { dt: dt, t: t } }); } catch (e) { ev = null; }
		if (ev && typeof window.dispatchEvent === 'function') window.dispatchEvent(ev);
	},

	/* ----------------------------------------------------------- health */

	/* The health cards: each check with its own icon, tinted only when it
	   needs attention, its value and reason, and a small picture of the
	   last minutes or of how full it is. A change of shape (which checks,
	   a level, where one leads) rebuilds them; otherwise the text and the
	   pictures update in place, so a focused card keeps its focus. */
	paintHealth: function() {
		var self = this, checks = this.st.health;
		var shape = JSON.stringify(checks.map(function(c) { return [ c.id, c.level, !!(c.client || c.list), c.page ]; }));
		if (shape !== this.healthShape) {
			this.healthShape = shape;
			this.healthCells = checks.map(function(c) {
				var cell = {
					title: E('span', { 'class': 'vt-chip-title' }),
					value: E('span', { 'class': 'vt-chip-value vt-tn' }),
					reason: E('span', { 'class': 'vt-chip-reason' }),
					viz: E('span', { 'class': 'vt-chip-viz', 'aria-hidden': 'true' })
				};
				var body = [
					E('span', { 'class': 'vt-chip-ico' }, [ icon(CHECK_ICONS[c.id] || 'info') ]),
					/* the level in words too, for screen readers (the card says it in colour) */
					E('span', { 'class': 'vt-chip-main' }, [ E('span', { 'class': 'vt-chip-top' }, [
						c.level === 'err' || c.level === 'warn' ? E('span', { 'class': 'vt-sr' }, [ c.level === 'err' ? _('Error') : _('Warning') ]) : '',
						cell.title, cell.value ]), cell.reason, cell.viz ])
				];
				if (c.client || c.list)
					cell.el = E('button', { 'type': 'button', 'class': 'vt-chip vt-chip-' + c.level + ' vt-chip-k-' + c.id,
						'click': function() { self.openCheck(cell.check); } }, body);
				else {
					/* without its page (no block-mount), a check links to the status overview */
					var to = hasPage(c.page) ? c.page : [ 'admin', 'status', 'overview' ];
					cell.el = E('a', { 'class': 'vt-chip vt-chip-' + c.level + ' vt-chip-k-' + c.id, 'href': L.url.apply(L, to) }, body);
				}
				return cell;
			});
			dom.content(this.el.health, this.healthCells.map(function(cell) { return cell.el; }));
		}
		this.healthCells.forEach(function(cell, i) {
			var c = checks[i];
			cell.check = c;
			txt(cell.title, c.title);
			txt(cell.value, c.value);
			/* the reason in its " · " parts: a part that does not fit goes
			   whole to the next line, without its dot (app.css), so "1 Gbit/s
			   link" never breaks after its "/" or inside a word (#122) */
			var reason = c.reason == null ? '' : String(c.reason);
			if (cell.reasonText !== reason + '\u0000' + c.sens) {
				cell.reasonText = reason + '\u0000' + c.sens;
				dom.content(cell.reason, reason === '' ? [] : E('span', { 'class': 'vt-parts' },
					reason.split(' · ').map(function(p) { return E('span', { 'class': 'vt-part' + (c.sens != null && p === c.sens ? ' vt-sens' : '') }, [ p ]); })));
			}
			if (c.sensTip) cell.el.setAttribute('data-vt-tip', 'sens'); else cell.el.removeAttribute('data-vt-tip');
			setTitle(cell.el, c.detail || c.reason);
			patch(cell.viz, self.checkPicture(c));
		});
	},

	/* the small picture under a health card: the last five minutes for
	   what moves (uplink traffic, CPU), how full for what fills (memory,
	   storage), each radio's airtime, and how the clients' signals spread */
	checkPicture: function(c) {
		var st = this.st, d = (this.m && this.m.device) || {};
		switch (c.id) {
		/* the download (the card says the upload) and CPU as an area along
		   the card's bottom edge; CPU scaled to at least 20 % so a quiet
		   device still shows its shape */
		case 'uplink':
			return [ sparkline((this.m && this.m.uplink && st.hist.net[lineKey(this.m.uplink)]) || [], [ 1 ], 0, 'vt-spark-up', { min: 1000, quiet: true, bare: true }) ];
		case 'cpu':
			return [ sparkline(st.hist.cpu || [], [ 1 ], 0, 'vt-spark-cpu', { min: 20, quiet: true, bare: true }) ];
		case 'memory':
			/* in use, then the reclaimable cache (part of what is available), as in the System tile */
			if (!d.memory || !d.memory.segments) return [];
			return [ E('span', { 'class': 'vt-chip-bar vt-chip-mem' + (c.level === 'ok' ? '' : ' vt-chip-mem-' + c.level) }, d.memory.segments.filter(function(g) { return g.key !== 'free'; }).map(function(g) {
				var x = E('span', { 'class': 'vt-chip-mem-' + g.key });
				setW(x, g.pct);
				return x;
			})) ];
		case 'storage':
			return (d.storage || [])[0] ? [ fillBar(d.storage[0].usedPct, c.level) ] : [];
		case 'radios':
			return this.radioPicture();
		case 'signal':
			return this.signalPicture();
		}
		return [];
	},

	/* each radio's airtime (how busy its channel is) as a short bar under
	   its band; nothing where the driver doesn't report airtime */
	radioPicture: function() {
		var radios = ((this.m && this.m.radios) || []).filter(function(r) { return !r.disabled && r.airtime != null; });
		if (!radios.length) return this.bandPicture();
		/* two radios on one band: each by its channel too */
		var perBand = {};
		radios.forEach(function(r) { perBand[r.band] = (perBand[r.band] || 0) + 1; });
		return [ E('span', { 'class': 'vt-chip-radios' }, radios.map(function(r) {
			var name = (r.bandLabel || r.id) + (perBand[r.band] > 1 && r.channel ? ' · ' + r.channel : '');
			return E('span', { 'class': 'vt-chip-radio vt-band-' + (r.band || 'x') }, [
				E('span', { 'class': 'vt-chip-radio-top' }, [ E('span', {}, [ name ]), E('b', { 'class': 'vt-tn' }, [ fmt.pct(r.airtime) ]) ]),
				/* in its band's colour; the figure says how busy */
				fillBar(r.airtime, 'ok')
			]);
		})) ];
	},

	/* without airtime: the Wi-Fi clients by band along the card's bottom
	   edge, in the bands' colours (as the other cards' lines) */
	bandPicture: function() {
		/* this device's clients: a paired access point's are on its branch,
		   and a mesh peer is no client */
		var clients = ((this.m && this.m.clients) || []).filter(function(c) { return !c.ap && !c.peer; }), by = {};
		clients.forEach(function(c) { if (c.band) by[c.band] = (by[c.band] || 0) + 1; });
		var bands = Object.keys(by).sort();
		if (!bands.length) return [];
		return [ E('span', { 'class': 'vt-chip-dist vt-chip-bands' }, bands.map(function(b) {
			var x = E('span', { 'class': 'vt-chip-band vt-band-' + b });
			setW(x, by[b] / clients.length * 100);
			return x;
		})) ];
	},

	/* the clients by signal class (wifi.signal), weakest on the right */
	signalPicture: function() {
		/* this device's clients only, as bandPicture's */
		var clients = ((this.m && this.m.clients) || []).filter(function(c) { return c.signal != null && !c.ap; });
		if (!clients.length) return [];
		var by = { 4: 0, 3: 0, 2: 0, 1: 0 };
		clients.forEach(function(c) { var b = wifi.signal(c.signal).bars; if (by[b] != null) by[b]++; });
		return [ E('span', { 'class': 'vt-chip-dist' }, [ 4, 3, 2, 1 ].filter(function(b) { return by[b]; }).map(function(b) {
			var s = E('span', { 'class': 'vt-dist-' + b });
			setW(s, by[b] / clients.length * 100);
			return s;
		})) ];
	},

	/* a wired host Top talkers may rank: downstream of this device, as
	   on the path (wiredPorts; the gateway and whoever else is on a
	   line's port carry the line's traffic, not their own), or a paired
	   access point's, heard here or not (theirs: the port that counts
	   it is that access point's, no line's of this device). Not a
	   paired access point itself: its clients are ranked as their own,
	   and the traffic on its port is theirs */
	talkHost: function(c, m) {
		return !this.pairedAp(c, m) && !c.gateway && (!!c.ap || !!this.theirs(c) || !this.linePort(c.port, m));
	},

	/* Top talkers: the clients of this device and of its paired access
	   points alike (#204), each by the rate the Clients list shows for
	   it: a station's, and a wired host's where it has a port to itself
	   (ownRate). Not a paired access point that is a station here: what
	   it moves is its clients' */
	talkers: function(m) {
		var self = this, rates = Object.create(null);
		var hosts = (m.wiredHosts || []).filter(function(c) {
			var r = self.talkHost(c, m) ? self.ownRate(c) : null;
			if (r) rates[c.mac] = r;
			return !!r;
		});
		var stations = (m.clients || []).filter(function(c) { return !self.pairedAp(c, m); });
		return insight.topTalkers(stations, this.st.staRates, TALKERS_MAX, hosts, rates);
	},

	/* a health check about clients: several open their list, unless the
	   layout hides the Clients tile; one (or a hidden list) its details */
	openCheck: function(c) {
		var tile = this.el.clients;
		if (c.list && tile && tile.getClientRects().length) this.showClients(c.list);
		else if (c.client) this.openDrawer('client', c.client);
	},

	/* ----------------------------------------------------------- system */

	buildSystem: function() {
		var el = this.el;
		el.sysUptime = E('span', { 'class': 'vt-hint vt-tn' });
		el.cpuVal = E('span', { 'class': 'vt-big vt-tn' });
		el.cpuCores = E('div', { 'class': 'vt-cores' });
		el.cpuSpark = E('div', { 'class': 'vt-spark-slot' });
		el.cpuLoad = E('span', { 'class': 'vt-hint vt-tn', 'title': _('Load average over 1, 5 and 15 minutes') });
		el.cpuTemp = E('span', { 'class': 'vt-hint vt-tn' });
		el.memHead = E('div', { 'class': 'vt-mem-head' });
		el.memBar = E('div', { 'class': 'vt-seg', 'role': 'img' });
		el.memLegend = E('div', { 'class': 'vt-legend' });
		el.swap = E('div', { 'class': 'vt-swap' });
		el.storage = E('div', { 'class': 'vt-storage' });
		el.fw = E('div', { 'class': 'vt-fw' });
		el.sysCrash = E('div', { 'class': 'vt-hint vt-sys-crash' });
		return this.foldable('sys', E('section', { 'class': 'vt-tile vt-sys', 'aria-label': _('System') }, [
			tileHead('cpu', _('System'), [ el.sysUptime, this.foldButton('sys', _('Show or hide system details')) ]),
			el.sysCrash,
			E('div', { 'class': 'vt-sys-cpu' }, [
				E('div', { 'class': 'vt-sys-cpu-l' }, [
					E('span', { 'class': 'vt-label' }, [ _('CPU', 'vantage') ]),
					el.cpuVal,
					el.cpuLoad,
					el.cpuTemp
				]),
				E('div', { 'class': 'vt-sys-cpu-r' }, [
					E('div', { 'class': 'vt-spark-box' }, [ el.cpuSpark, E('span', { 'class': 'vt-cap' }, [ _('last 5 min') ]) ]),
					E('div', { 'class': 'vt-cores-box', 'title': _('Busy share of each CPU core') }, [ el.cpuCores, E('span', { 'class': 'vt-cap' }, [ _('per core') ]) ])
				])
			]),
			E('div', { 'class': 'vt-sys-mem' }, [
				E('span', { 'class': 'vt-label' }, [ _('Memory') ]),
				el.memHead, el.memBar, el.memLegend, el.swap
			]),
			E('div', { 'class': 'vt-sys-store' }, [ E('span', { 'class': 'vt-label' }, [ _('Storage') ]), el.storage ]),
			el.fw
		]));
	},

	/* the System tile's line about the last crash kept (luci.vantage
	   crash), its panic's reason as the tooltip; null without one */
	crashHint: function() {
		var last = this.st.crash && this.st.crash.last;
		if (!last) return null;
		return { text: _('Last crash: %s').format(insight.crashWhen(last)) + ' · ' + insight.crashText(last), title: last.reason || '' };
	},

	paintSystem: function() {
		var el = this.el, d = this.m.device, cpu = this.cpuShown();
		txt(el.sysUptime, d.uptime != null ? _('Up %s').format(fmt.duration(d.uptime)) : '');
		var hint = this.crashHint();
		el.sysCrash.hidden = !hint;
		txt(el.sysCrash, hint ? hint.text : '');
		setTitle(el.sysCrash, hint ? hint.title : '');
		txt(el.cpuVal, cpu ? Math.round(cpu.pct) + '%' : fmt.DASH);
		el.cpuVal.className = 'vt-big vt-tn' + (cpu && cpu.pct >= 90 ? ' vt-t-err' : cpu && cpu.pct >= 70 ? ' vt-t-warn' : '');
		txt(el.cpuLoad, _('Load avg %s').format(d.load.map(fmt.load).join(' · ')));
		/* the hottest sensor; each one in the tooltip */
		var temps = this.st.temps || [];
		el.cpuTemp.hidden = !temps.length;
		txt(el.cpuTemp, temps.length ? _('Temperature %s').format(fmt.celsius(temps[0].celsius)) : '');
		setTitle(el.cpuTemp, temps.map(function(t) { return t.name + ' ' + fmt.celsius(t.celsius); }).join('\n'));
		patch(el.cpuSpark, [ sparkline(this.st.hist.cpu, [ 1 ], 100, 'vt-spark-cpu', { scale: function() { return '100%'; } }) ]);
		patch(el.cpuCores, (cpu ? cpu.cores : []).map(function(p, i) {
			var fill = E('span', { 'class': 'vt-core-fill' });
			fill.style.height = Math.max(4, Math.min(100, p || 0)).toFixed(1) + '%';
			return E('span', { 'class': 'vt-core', 'title': _('Core %d: %s').format(i, fmt.pct(p)) }, [ fill ]);
		}));

		/* memory: one bar, three named segments */
		var mem = d.memory;
		el.memBar.hidden = !mem;
		if (mem) {
			patch(el.memHead, [
				E('span', { 'class': 'vt-mem-avail vt-tn' }, [ _('%s available', 'vantage').format(fmt.pct(mem.availPct)) ]),
				E('span', { 'class': 'vt-mem-of vt-tn' }, [ _('%s of %s').format(fmt.bytes(mem.available), fmt.bytes(mem.total)) ])
			]);
			if (!el.memSegs) {
				el.memSegs = mem.segments.map(function(s) { var x = E('span', { 'class': 'vt-seg-part vt-seg-' + s.key }); el.memBar.appendChild(x); return x; });
			}
			/* animate a visible change only (app.css): a width transition
			   lays out every frame for most of a second */
			var was = el.memPct || [];
			el.memBar.classList.toggle('vt-seg-move', mem.segments.some(function(s, i) { return was[i] != null && Math.abs(s.pct - was[i]) >= 2; }));
			el.memPct = mem.segments.map(function(s) { return s.pct; });
			mem.segments.forEach(function(s, i) { setW(el.memSegs[i], s.pct); setTitle(el.memSegs[i], s.label + ': ' + fmt.bytes(s.bytes)); });
			el.memBar.setAttribute('aria-label', mem.segments.map(function(s) { return s.label + ' ' + fmt.bytes(s.bytes); }).join(', '));
			patch(el.memLegend, mem.segments.map(function(s) {
				return E('span', { 'class': 'vt-legend-item' }, [ E('span', { 'class': 'vt-key vt-seg-' + s.key }), E('span', {}, [ s.label ]), E('b', { 'class': 'vt-tn' }, [ fmt.bytes(s.bytes) ]) ]);
			}));
		}
		else {
			/* nothing left of the last reading, so the next one starts afresh */
			patch(el.memHead, [ E('span', { 'class': 'vt-muted' }, [ _('Not reported') ]) ]);
			dom.content(el.memBar, []);
			el.memBar.removeAttribute('aria-label');
			el.memSegs = null;
			el.memPct = null;
			patch(el.memLegend, []);
		}
		if (d.swap) {
			var sb = E('span', { 'class': 'vt-thin-fill' });
			setW(sb, d.swap.usedPct);
			patch(el.swap, [ E('span', { 'class': 'vt-swap-label' }, [ _('Swap', 'vantage') ]), E('span', { 'class': 'vt-thin' }, [ sb ]),
				E('span', { 'class': 'vt-tn vt-hint' }, [ _('%s of %s').format(fmt.bytes(d.swap.used), fmt.bytes(d.swap.total)) ]) ]);
		}
		else patch(el.swap, []);

		patch(el.storage, d.storage.map(function(s) {
			var f = E('span', { 'class': 'vt-bar-fill' + (s.usedPct >= 95 ? ' vt-bg-err' : s.usedPct >= 85 ? ' vt-bg-warn' : '') });
			setW(f, Math.max(s.usedPct, 0.8));
			return E('div', { 'class': 'vt-mount' }, [
				E('div', { 'class': 'vt-mount-top' }, [ E('span', {}, [ s.label ]), E('span', { 'class': 'vt-tn vt-hint' }, [ _('%s used of %s').format(fmt.bytes(s.used), fmt.bytes(s.total)) ]) ]),
				E('div', { 'class': 'vt-bar' }, [ f ])
			]);
		}));
		patch(el.fw, [
			E('span', {}, [ d.firmware || '' ]),
			d.kernel ? E('span', { 'class': 'vt-hint' }, [ _('Kernel %s').format(d.kernel) ]) : '',
			E('span', { 'class': 'vt-hint' }, [ 'Vantage ' + VERSION ])
		]);
	},

	/* ----------------------------------------------------------- radios */

	buildRadios: function() {
		var el = this.el;
		el.radioCount = E('span', { 'class': 'vt-hint vt-tn' });
		el.radioSum = E('div', { 'class': 'vt-radio-sum vt-fold-keep' });
		el.radioList = E('div', { 'class': 'vt-radio-list' });
		el.radios = E('section', { 'class': 'vt-radios', 'aria-label': _('Radios') }, [
			E('header', { 'class': 'vt-tile-head vt-sec-head' }, [
				E('h3', { 'class': 'vt-tile-title' }, [ icon('radio'), E('span', {}, [ _('Radios') ]) ]),
				E('div', { 'class': 'vt-tile-extra' }, [ el.radioCount, this.foldButton('radios', _('Show or hide the radio details')) ])
			]),
			el.radioSum,
			el.radioList
		]);
		return this.foldable('radios', el.radios);
	},

	paintRadios: function() {
		var self = this, m = this.m, st = this.st;
		txt(this.el.radioCount, m.radios.length === 1 ? _('1 radio') : _('%d radios').format(m.radios.length));
		/* condensed rows, shown when the section is folded on a phone */
		dom.content(this.el.radioSum, m.radios.map(function(r) {
			var rr = st.radioRates[r.id];
			return E('button', { 'type': 'button', 'class': 'vt-rsum', 'click': function() { self.openDrawer('radio', r.id); } }, [
				E('span', { 'class': 'vt-status vt-status-' + (r.disabled ? 'off' : r.up ? 'ok' : 'err'), 'aria-hidden': 'true' }),
				bandBadge(r.band),
				E('span', { 'class': 'vt-rsum-main vt-tn' }, [ r.channel ? (r.width ? _('Ch %d · %d MHz').format(r.channel, r.width) : _('Ch %d').format(r.channel)) : fmt.DASH ]),
				E('span', { 'class': 'vt-rsum-sub vt-tn' }, [ r.clients === 1 ? _('1 client') : _('%d clients').format(r.clients) ]),
				E('span', { 'class': 'vt-rsum-rate vt-tn' }, [ r.disabled ? _('Disabled') : !r.up ? _('Down', 'vantage') : rr ? '↓ ' + fmt.bits(rr.tx) : fmt.DASH ]),
				icon('chevron', 'vt-ico-sm')
			]);
		}));
		if (!m.radios.length) {
			dom.content(this.el.radioList, [ E('div', { 'class': 'vt-tile vt-empty' }, [ icon('radio'), E('p', {}, [ _('No wireless radios are reported by this device.') ]) ]) ]);
			return;
		}
		patch(this.el.radioList, m.radios.map(function(r) {
			var rr = st.radioRates[r.id], ins = st.radioInsights[r.id] || { notes: [] };
			var sp = r.spectrum, spec = '';
			if (sp) {
				spec = E('div', { 'class': 'vt-spectrum', 'title': _('%d–%d MHz of the %d–%d MHz band').format(sp.lo, sp.hi, sp.bandLo, sp.bandHi) });
				var blk = E('span', { 'class': 'vt-spectrum-blk' });
				blk.style.left = (sp.from * 100).toFixed(2) + '%';
				blk.style.width = Math.max(1.2, (sp.to - sp.from) * 100).toFixed(2) + '%';
				spec.appendChild(blk);
				spec.appendChild(E('span', { 'class': 'vt-spectrum-lo vt-tn' }, [ String(sp.bandLo) ]));
				spec.appendChild(E('span', { 'class': 'vt-spectrum-hi vt-tn' }, [ _('%s MHz').format(sp.bandHi) ]));
			}
			var hist = st.hist.net[r.id] || [];
			var clients = m.clients.filter(function(c) { return c.radio === r.id && !c.peer; });
			return E('article', { 'class': 'vt-tile vt-radio vt-radio-' + (r.band || 'x') + (r.up ? '' : ' vt-radio-off'), 'data-radio': r.id }, [
				E('header', { 'class': 'vt-radio-head' }, [
					bandBadge(r.band),
					E('span', { 'class': 'vt-radio-name' }, [ r.gen || r.id ]),
					E('span', { 'class': 'vt-status vt-status-' + (r.disabled ? 'off' : r.up ? 'ok' : 'err') }, [ r.disabled ? _('Disabled') : r.up ? _('Up', 'vantage') : _('Down', 'vantage') ]),
					E('button', { 'type': 'button', 'class': 'vt-icon-action', 'title': _('Radio details'), 'aria-label': _('Radio details'),
						'click': function() { self.openDrawer('radio', r.id); } }, [ icon('chevron') ])
				]),
				E('div', { 'class': 'vt-radio-chan' }, [
					E('span', { 'class': 'vt-big vt-tn' }, [ r.channel ? _('Ch %d').format(r.channel) : fmt.DASH ]),
					E('span', { 'class': 'vt-radio-width vt-tn' }, [ r.width ? _('%s MHz').format(r.width) : '', r.auto ? ' · ' + _('auto') : '' ])
				]),
				spec,
				/* noise and airtime only where the driver reports them */
				E('dl', { 'class': 'vt-stats' }, [
					kv(_('Clients'), E('span', { 'class': 'vt-tn' }, [ String(r.clients) ])),
					kv(_('Tx power'), E('span', { 'class': 'vt-tn' }, [ r.txpower != null ? _('%s dBm').format(r.txpower) : fmt.DASH ])),
					r.noise != null ? kv(_('Noise'), E('span', { 'class': 'vt-tn' }, [ fmt.dbm(r.noise) ])) : '',
					r.airtime != null ? kv(_('Airtime'), E('span', { 'class': 'vt-tn' }, [ fmt.pct(r.airtime) ])) : ''
				]),
				E('div', { 'class': 'vt-radio-live' }, [
					rateLine(rr ? rr.tx : null, rr ? rr.rx : null),
					sparkline(hist, [ 2, 1 ], 0, 'vt-spark-' + (r.band || 'x'), { min: 1000, scale: bitsLabel, ceil: rateCeil })
				]),
				E('ul', { 'class': 'vt-notes' }, ins.notes.map(function(n) {
					return E('li', { 'class': 'vt-note vt-note-' + n.level }, [ icon(n.level === 'warn' ? 'warn' : n.level === 'err' ? 'err' : 'info', 'vt-ico-sm'), E('span', {}, [ n.text ]) ]);
				})),
				E('footer', { 'class': 'vt-radio-foot' }, [
					E('span', { 'class': 'vt-avs' }, clients.slice(0, 6).map(function(c) { return avatar(c, true); })),
					pageLink(insight.PAGES.wireless, _('Radio settings'))
				])
			]);
		}));
	},

	/* a wired host's traffic: its port's, when it has the port to itself
	   (not where the port's counters hold other networks' traffic: mixed) */
	portRate: function(c) {
		/* behind a paired access point: its port's, as it reports it */
		if (c.ap) return c.ap.rate || null;
		return c.shared || c.mixed ? null : this.st.devRates[c.port] || null;
	},

	/* the paired access point that counts a wired host: it has the host
	   alone on a port of its own, while the host's port here holds
	   others' traffic too (shared, or mixed). Else null */
	theirs: function(c) {
		return (c.shared || c.mixed) && c.behind && c.behind.rate ? c.behind : null;
	},

	/* a wired host's traffic as a port to itself counts it: portRate's,
	   or the rate a paired access point reports for it (theirs). What
	   Top talkers ranks a wired host by */
	ownRate: function(c) {
		var b = this.theirs(c);
		return b ? b.rate : this.portRate(c);
	},

	/* what the Clients list shows for a wired host: ownRate's, else, for
	   one sharing its port, the rate through this router (trafficRate;
	   null without luci-app-vantage-traffic), which Top talkers does not
	   rank by */
	listRate: function(c) {
		return c.shared && !this.theirs(c) ? this.trafficRate(c) : this.ownRate(c);
	},

	/* luci-app-vantage-traffic's answer for a poll (takeTraffic; undefined:
	   none came; null: a failed call): the rates between its last two reads,
	   by MAC, in st.trafficRates, and the answer in st.traffic. They stand
	   while answers come (st.trafficSeen) at least every two slow polls
	   and a new read (st.trafficNew, its at in st.trafficAt) at least
	   every twice its every or twice the slow poll, whichever is longer:
	   the plugin answers its last read while one runs or within its
	   every, but no longer than that. Else none, whatever the poll (no
	   call made: the plugin not there is asked a minute later), until two
	   new reads: no rate rather than an old one shown as current, nor
	   one taken over the gap */
	noteTraffic: function(reply) {
		var st = this.st, now = Date.now(), slowMs = lowPower() ? LOW_SLOW_MS : POLL_S * 1000;
		var t = reply === undefined ? null : model.trafficHosts(reply);
		/* first by the times before this answer: one after a gap (a hidden
		   tab, a poll that ran late) finds the last out of date and is a base,
		   not a rate over the gap */
		if (st.traffic && !(now - st.trafficSeen <= 2 * slowMs && now - st.trafficNew <= 2 * Math.max(st.traffic.every, slowMs)))
			st.traffic = st.trafficRates = st.trafficPrev = null;
		if (t) {
			st.trafficSeen = now;
			/* a read the plugin already gave: its rates stand, a while */
			if (t.at !== st.trafficAt) {
				var r = model.rates(st.trafficPrev, t.counters, t.at);
				st.trafficPrev = r.next;
				st.trafficRates = r.rates;
				st.trafficAt = t.at;
				st.trafficNew = now;
			}
			st.traffic = t;
		}
	},

	/* a wired host's rate as this router's connection tracking counts it:
	   only for one that shares its port (a port to itself counts all of
	   its traffic, also with the devices beside it) and whose traffic this
	   device routes: not the gateway, nor a host on a line's port or on a
	   line's own network (a dumb access point's hosts reach the gateway
	   past it, bridged, uncounted). null otherwise and without the package */
	trafficRate: function(c) {
		var t = this.st && this.st.trafficRates;
		return t && this.trafficApplies(c) ? t[c.mac] || null : null;
	},

	trafficApplies: function(c) {
		var m = this.m;
		if (!c.shared || this.theirs(c) || c.ap || c.gateway || this.linePort(c.port, m)) return false;
		var onLine = ((m && m.uplinks) || []).some(function(x) {
			var l3 = x && x.l3dev;
			return !!l3 && !!c.bridge && (c.bridge === l3 || (c.vlan != null && c.bridge + '.' + c.vlan === l3));
		});
		return !onLine;
	},

	/* what may make the rate through this router too low: lines for a
	   host's details */
	trafficNotes: function() {
		var t = this.st.traffic, out = [];
		if (!t) return out;
		if (t.partial) out.push(_('From part of the connection table: reading all of it took too long'));
		if (t.hw) out.push(fmt.N_(t.hw, '%d connection offloaded to hardware may be missing', '%d connections offloaded to hardware may be missing').format(t.hw));
		if (t.zeroed) out.push(_('Another program resets the connection counters (nlbwmon?): too low'));
		return out;
	},

	/* where the rate through this router comes from, and how often the
	   plugin reads its table */
	trafficEvery: function() {
		var t = this.st.traffic;
		return _('Through this router, from its connection tracking (read every %d s)').format(Math.max(1, Math.round((t ? t.every : 5000) / 1000)));
	},

	/* how many are on a network's interface: a mesh interface's are the
	   mesh's other nodes, no clients */
	ssidCount: function(s) {
		return s.mode === 'mesh' ? fmt.N_(s.clients, '%s peer', '%s peers').format(fmt.count(s.clients))
			: s.clients === 1 ? _('1 client') : _('%d clients').format(s.clients);
	},

	/* ----------------------------------------------------- top talkers */

	buildTalkers: function() {
		this.el.talkers = E('div', { 'class': 'vt-talkers' });
		return E('section', { 'class': 'vt-tile vt-talk', 'aria-label': _('Top talkers', 'vantage') }, [
			tileHead('pulse', _('Top talkers', 'vantage')),
			this.el.talkers
		]);
	},

	/* always TALKERS rows tall: unused rows stay as hidden slots, so the
	   tile keeps its height as talkers come and go; the rows after them
	   take none (app.css) */
	paintTalkers: function() {
		var self = this, m = this.m, t = this.st.talkers || [];
		this.moreTalkers = [];
		var byMac = {}, hostBy = {}, slots = [];
		m.clients.forEach(function(c) { byMac[c.mac] = c; });
		(m.wiredHosts || []).forEach(function(c) { hostBy[c.mac] = c; });
		for (var k = t.length; k < TALKERS; k++)
			slots.push(E('div', { 'class': 'vt-talk-row vt-talk-slot', 'aria-hidden': 'true' }, [
				E('span', { 'class': 'vt-talk-rank vt-tn' }, [ ' ' ]),
				avatar({}, true),
				E('span', { 'class': 'vt-talk-main' }, [
					E('span', { 'class': 'vt-talk-top' }, [ E('span', { 'class': 'vt-talk-name' }, [ ' ' ]) ]),
					E('span', { 'class': 'vt-talk-bar' }),
					E('span', { 'class': 'vt-talk-sub vt-tn' }, [ E('b', {}, [ ' ' ]), E('span', { 'class': 'vt-talk-share' }, [ ' ' ]) ])
				])
			]));
		if (!t.length) {
			/* who may be ranked (talkers): a station but a paired access
			   point itself, whose busy link is its clients' traffic.
			   "Nobody is moving data" is said of rates that were measured
			   (all of them zero, or there would be a row): a station's
			   (staRates: none before its second sample, nor where its
			   counters cannot be read, here or on its access point), a
			   wired host's own (ownRate) */
			var stations = m.clients.filter(function(c) { return !self.pairedAp(c); });
			var hosts = (m.wiredHosts || []).filter(function(c) { return self.talkHost(c); });
			var measured = stations.some(function(c) { return !!self.st.staRates[c.mac]; }) || hosts.some(function(c) { return !!self.ownRate(c); });
			/* wired hosts that all share their ports here are connected,
			   and none of them can be measured. Not one a paired access
			   point lists: its report has no rate for a host that shares
			   its port there, and none before its second counter sample;
			   which it is, the report does not say */
			var shared = !stations.length && hosts.every(function(c) { return !c.ap && (c.shared || c.mixed) && !c.behind; });
			dom.content(this.el.talkers, [ E('p', { 'class': 'vt-empty-inline' }, [ measured ? _('Nobody is moving data right now.')
				: !stations.length && !hosts.length ? _('No clients connected.')
				: shared ? _('No device has a port to itself; traffic on a shared port is not counted per device.')
				: _('No traffic rates for the connected devices right now.') ]) ].concat(slots));
			return;
		}
		var rows = t.map(function(x, i) {
			var c = (x.wired ? hostBy : byMac)[x.mac] || { mac: x.mac, name: x.name, icon: 'device' };
			/* a paired access point's client says whose */
			var at = c.ap || (x.wired && self.theirs(c)) || null;
			var fill = E('span', { 'class': 'vt-talk-fill' });
			setW(fill, x.share * 100);
			/* built anew by every poll: data-mac says whose row it is (closeDrawer, and the focus below) */
			return E('button', { 'type': 'button', 'class': 'vt-talk-row', 'data-mac': x.mac, 'click': function() { self.openDrawer('client', x.mac); } }, [
				E('span', { 'class': 'vt-talk-rank vt-tn' }, [ String(i + 1) ]),
				avatar(c, true),
				E('span', { 'class': 'vt-talk-main' }, [
					E('span', { 'class': 'vt-talk-top' }, [ E('span', { 'class': 'vt-talk-name vt-sens', 'title': c.name }, [ c.name ]),
						at ? E('span', { 'class': 'vt-talk-via' }, kit.sensFmt(_('via %s'), [ kit.sens(at.name) ])) : '' ]),
					E('span', { 'class': 'vt-talk-bar' }, [ fill ]),
					E('span', { 'class': 'vt-talk-sub vt-tn', 'title': _('To device %s, from device %s').format(fmt.bits(x.down), fmt.bits(x.up)) }, [
						E('b', {}, [ fmt.bits(x.total) ]), E('span', { 'class': 'vt-talk-share' }, [ fmt.pct(x.pct) ]), fmt.rates(x.down, x.up) ])
				])
			]);
		});
		this.moreTalkers = rows.slice(TALKERS);
		/* keep the last fitted count until the frame re-measures, so nothing
		   flashes past the tile's bottom between paint and layout */
		var shown = this.talkShown || 0;
		this.moreTalkers.forEach(function(r, i) { r.hidden = i >= shown; });
		/* a device's row that has the focus keeps it, as in the details (paintDrawer) */
		var at = document.activeElement, mac = at && this.el.talkers.contains(at) ? at.getAttribute('data-mac') : null;
		dom.content(this.el.talkers, rows.slice(0, TALKERS).concat(slots, this.moreTalkers.length ? E('div', { 'class': 'vt-talk-more' }, this.moreTalkers) : []));
		this.talkFocus = mac;
		if (mac) rows.forEach(function(r) {
			if (!r.hidden && r.getAttribute('data-mac') === mac) { r.focus({ preventScroll: true }); self.talkFocus = null; }
		});
		if (this.moreTalkers.length) this.scheduleTalkers();
		else { this.talkShown = 0; this.talkFocus = null; }
	},

	/* fit overflow talker rows once after paint's DOM writes so paint() and
	   paintRates() force no mid-paint reflow; detached or without rAF: fit now */
	scheduleTalkers: function() {
		var tile = this.tiles && this.tiles.talk;
		if (!tile || !tile.isConnected || typeof window.requestAnimationFrame !== 'function') {
			this.fitTalkers();
			return;
		}
		if (this.talkRaf || this.layoutRaf) return;
		var self = this;
		this.talkRaf = window.requestAnimationFrame(function() { self.talkRaf = null; self.fitTalkers(); });
	},

	/* of the rows after the first TALKERS, those that end inside the
	   tile: it has room for them where the layout stretched it down to
	   the tile under it (layout.pack) */
	fitTalkers: function() {
		var rows = this.moreTalkers || [], tile = this.tiles && this.tiles.talk;
		if (!rows.length || !tile) { this.talkFocus = null; return; }
		var self = this;
		function hideAll() {
			rows.forEach(function(r) { r.hidden = true; });
			self.talkShown = 0;
			self.talkFocus = null;
		}
		/* detached, hidden or folded: no room to show overflow rows */
		if (tile.isConnected === false || (this.el && this.el.talkers && this.el.talkers.offsetHeight === 0)) { hideAll(); return; }
		rows.forEach(function(r) { r.hidden = false; });
		var cs = window.getComputedStyle(tile);
		var pad = parseFloat(cs.paddingBottom), bdr = parseFloat(cs.borderBottomWidth) || 0;
		if (!(pad >= 0)) { hideAll(); return; }
		var end = tile.getBoundingClientRect().bottom - pad - bdr;
		var over = rows.map(function(r) {
			var b = r.getBoundingClientRect();
			return b.height === 0 || b.bottom > end;
		});
		var shown = 0;
		rows.forEach(function(r, i) { r.hidden = over[i]; if (!over[i]) shown++; });
		this.talkShown = shown;
		if (this.talkFocus) {
			var mac = this.talkFocus, cur = document.activeElement;
			this.talkFocus = null;
			if (!cur || cur === document.body || (this.el && this.el.talkers && this.el.talkers.contains(cur)))
				rows.forEach(function(r) { if (!r.hidden && r.getAttribute('data-mac') === mac) r.focus({ preventScroll: true }); });
		}
	},

	/* ------------------------------------------------------------ SSIDs */

	buildSsids: function() {
		this.el.ssids = E('div', { 'class': 'vt-ssids' });
		return this.foldable('ssids', E('section', { 'class': 'vt-tile vt-ssid-tile', 'aria-label': _('Wireless networks', 'vantage') }, [
			tileHead('wifi', _('Wireless networks', 'vantage'), [ pageLink(insight.PAGES.wireless, _('Edit')), this.foldButton('ssids', _('Show or hide the wireless networks')) ]),
			this.el.ssids
		]));
	},

	paintSsids: function() {
		var self = this, m = this.m, st = this.st;
		var groups = model.groupSsids(m.ssids);
		if (!groups.length) {
			dom.content(this.el.ssids, [ E('p', { 'class': 'vt-empty-inline' }, [ _('No wireless networks configured.', 'vantage') ]) ]);
			return;
		}
		patch(this.el.ssids, groups.map(function(g) {
			var rx = 0, tx = 0, has = false;
			g.ids.forEach(function(id) { var r = st.ssidRates[id]; if (r) { rx += r.rx; tx += r.tx; has = true; } });
			var bands = g.bands.map(function(b) { return bandBadge(b); });
			/* a lock, in amber, only where the security is open or weak */
			var tone = g.security.tone === 'open' ? 'unlock' : g.security.tone === 'weak' ? 'lock' : null;
			return E('button', { 'type': 'button', 'class': 'vt-ssid' + (g.clients ? '' : ' vt-ssid-idle'), 'data-vt-tip': 'sens', 'title': _('Show the clients of %s').format(g.ssid),
				'click': function() { self.filterSsid(g.ssid); } }, [
				E('span', { 'class': 'vt-ssid-main' }, [
					E('span', { 'class': 'vt-ssid-top' }, [ E('span', { 'class': 'vt-ssid-name vt-sens' }, [ g.ssid || _('(hidden)') ]), g.hidden ? pill(_('Hidden', 'vantage'), 'muted') : '' ]),
					E('span', { 'class': 'vt-ssid-meta' }, bands.concat([ E('span', { 'class': 'vt-sec' + (tone ? ' vt-t-warn' : ''), 'title': g.security.long }, [ tone ? icon(tone, 'vt-ico-sm') : '', g.security.short ]) ]))
				]),
				E('span', { 'class': 'vt-ssid-side' }, [
					E('span', { 'class': 'vt-ssid-n vt-tn' }, [ String(g.clients) ]),
					E('span', { 'class': 'vt-hint vt-tn' }, [ g.clients ? (has ? '↓ ' + fmt.bits(tx) : fmt.DASH) : _('idle') ])
				])
			]);
		}));
	},

	/* -------------------------------------------------------- WireGuard */

	/* a tile only with a tunnel (vantage.layout); its link is LuCI's own
	   status page, for a login that has it in its menu */
	buildWireguard: function() {
		this.el.wg = E('div', { 'class': 'vt-wg' });
		return E('section', { 'class': 'vt-tile vt-wg-tile', 'aria-label': _('WireGuard') }, [
			tileHead('lock', _('WireGuard'), [ pageLink(LUCI_WIREGUARD, _('Status')) ]),
			this.el.wg
		]);
	},

	/* each tunnel with its peers, those with a session first (the
	   model's order), WG_PEERS of them until its "+n more" is opened. The
	   dot is a session now, by the handshake's age, and never a warning:
	   a peer that is away is no fault. ↓ is what this device received
	   from the peer and ↑ what it sent to it, as the tunnel's own
	   counters run and the path shows a tunnel. The peer's key only as
	   the model shortened it */
	paintWireguard: function() {
		var self = this, st = this.st, rates = st.wgRates || {};
		if (!this.m.wg) return;
		if (!st.wg.length) {
			patch(this.el.wg, [ E('p', { 'class': 'vt-empty-inline' }, [ _('No WireGuard tunnel is reported right now.') ]) ]);
			return;
		}
		function when(p) {
			if (p.state === 'never' || p.age == null) return _('No handshake yet');
			return _('Handshake %s').format(p.age < 86400 ? fmt.ago(p.age * 1000) : _('%s ago').format(fmt.duration(p.age)));
		}
		patch(this.el.wg, st.wg.map(function(t) {
			var all = self.ui.wgOpen[t.name] === true, shown = all ? t.peers : t.peers.slice(0, WG_PEERS);
			return E('div', { 'class': 'vt-wg-tun' }, [
				E('div', { 'class': 'vt-wg-head' }, [
					E('span', { 'class': 'vt-wg-name' }, [ t.name ]),
					E('span', { 'class': 'vt-hint vt-tn' }, [ (t.port ? [ _('UDP port %d').format(t.port) ] : []).concat(
						[ t.peers.length === 1 ? _('1 peer') : _('%d peers').format(t.peers.length) ]).join(' · ') ])
				]),
				E('div', { 'class': 'vt-wg-peers' }, shown.map(function(p) {
					var r = rates[t.name + ' ' + p.id], here = p.state === 'recent';
					return E('div', { 'class': 'vt-wg-peer' + (here ? '' : ' vt-wg-away'), 'data-vt-tip': 'sens',
						'title': [ p.label, p.name ? _('Public key %s').format(p.key) : null, p.endpoint,
							p.allowed.length ? _('Allowed IPs: %s').format(p.allowed.join(', ')) : null ].filter(Boolean).join('\n') }, [
						E('span', { 'class': 'vt-status vt-status-' + (here ? 'ok' : 'off'), 'aria-hidden': 'true' }),
						E('span', { 'class': 'vt-wg-main' }, [
							E('span', { 'class': 'vt-wg-peer-name vt-sens' }, [ p.label ]),
							E('span', { 'class': 'vt-wg-ep vt-mono' + (p.endpoint ? ' vt-sens' : '') }, [ p.endpoint || fmt.DASH ])
						]),
						E('span', { 'class': 'vt-wg-side' }, [
							E('span', { 'class': 'vt-wg-rate vt-tn', 'title': r ? _('Received %s, sent %s').format(fmt.bits(r.rx), fmt.bits(r.tx)) : '' }, [ r ? fmt.rates(r.rx, r.tx) : fmt.DASH ]),
							E('span', { 'class': 'vt-hint vt-tn' }, [ when(p) ])
						])
					]);
				}).concat(t.peers.length ? [] : [ E('p', { 'class': 'vt-empty-inline' }, [ _('No peers configured.') ]) ])),
				/* which tunnel: read from the button, which a poll keeps (patch) */
				t.peers.length > WG_PEERS ? E('button', { 'type': 'button', 'class': 'vt-wg-more', 'data-tunnel': t.name, 'aria-expanded': String(all),
					'click': function(ev) { self.toggleTunnel(ev.currentTarget.getAttribute('data-tunnel')); } },
					[ all ? _('Show fewer') : _('+%d more').format(t.peers.length - shown.length) ]) : ''
			]);
		}));
	},

	/* all of a tunnel's peers, or the first WG_PEERS again; the new
	   height at once, as a fold's. The button says which it is in an
	   attribute, so it was built anew: the keyboard stays on it */
	toggleTunnel: function(name) {
		this.ui.wgOpen[name] = this.ui.wgOpen[name] !== true;
		if (this.held) delete this.held.wg;
		this.paintWireguard();
		var btn = Array.prototype.filter.call(this.el.wg.querySelectorAll('.vt-wg-more'), function(b) { return b.getAttribute('data-tunnel') === name; })[0];
		if (btn) btn.focus();
	},

	/* ------------------------------------------------------------- UPnP */

	/* a tile only where LuCI's UPnP status answered this login
	   (vantage.layout); its link is luci-app-upnp's page, for a login
	   that has it in its menu */
	buildUpnp: function() {
		var el = this.el;
		el.upnpSum = E('span', { 'class': 'vt-hint vt-tn' });
		el.upnp = E('div', { 'class': 'vt-upnp' });
		return E('section', { 'class': 'vt-tile vt-upnp-tile', 'aria-label': _('UPnP') }, [
			tileHead('enter', _('UPnP'), [ el.upnpSum, pageLink(LUCI_UPNP, _('Status')) ]),
			el.upnp
		]);
	},

	/* the port maps clients on the network asked this router for, as
	   LuCI's status lists them, by external port: the device the map
	   leads to, by the name the dashboard gives its address (the
	   clients, the wired hosts, the named devices), else by the name
	   LuCI's plugin found in the host hints, else by the address; the
	   client's description of it, or the address and port; the
	   protocol and the port opened outside, with the device's port
	   where it is another; the time left by this browser's clock, where
	   the map has an end. UPNP_ROWS of them until "+n more" is opened.
	   Only read, and neutral: each map passed the router's own rules
	   for them, and a port says nothing certain of what listens there.
	   A reply that cannot be read, or none, says so in words, never
	   that there are no maps; before the first answer, that the maps
	   are being read. LuCI's plugin lists the IPv4 maps only:
	   the count and the empty tile say IPv4, and a footnote that
	   openings for IPv6 addresses are not listed. A reply cut at the
	   model's cap counts "or more" */
	paintUpnp: function() {
		if (!this.m.upnp) return;
		var self = this, u = this.st.upnp, el = this.el, n = u ? u.maps.length : 0;
		txt(el.upnpSum, !n ? '' : (u.more ? fmt.N_(n, '%d or more IPv4 port map', '%d or more IPv4 port maps') : fmt.N_(n, '%d IPv4 port map', '%d IPv4 port maps')).format(n));
		var foot = E('p', { 'class': 'vt-hint vt-upnp-foot' }, [ _('Ports opened for IPv6 addresses are not listed here.') ]);
		if (!n) {
			patch(el.upnp, [ E('p', { 'class': 'vt-empty-inline' }, [ u ? _('No IPv4 port maps right now.') : this.st.upnpReading ? _('Reading the port maps…') : _('Can\'t tell right now: the port maps could not be read.') ]), u ? foot : '' ]);
			return;
		}
		var who = Object.create(null), age = (Date.now() - u.at) / 1000, all = this.ui.upnpOpen === true;
		[ this.m.clients, this.m.wiredHosts, this.m.offline ].forEach(function(l) {
			(l || []).forEach(function(c) { (c.ips || []).forEach(function(ip) { if (!who[ip]) who[ip] = c; }); });
		});
		patch(el.upnp, [
			E('div', { 'class': 'vt-upnp-maps' }, (all ? u.maps : u.maps.slice(0, UPNP_ROWS)).map(function(x) {
				var c = who[x.addr] || null, name = c ? c.name : x.hint || x.addr, at = x.addr + ':' + x.intport;
				var left = x.expires != null ? Math.max(0, x.expires - age) : null;
				return E('div', { 'class': 'vt-upnp-map', 'data-vt-tip': 'sens', 'title': [ name, at, x.descr, _('External port %s').format(x.proto + ' ' + x.extport) ].filter(Boolean).join('\n') }, [
					avatar(c || { icon: 'device', mac: x.addr }, true),
					E('span', { 'class': 'vt-upnp-main' }, [
						E('span', { 'class': 'vt-upnp-host vt-sens' }, [ name ]),
						E('span', { 'class': 'vt-upnp-desc vt-sens' + (x.descr ? '' : ' vt-mono') }, [ x.descr || at ])
					]),
					E('span', { 'class': 'vt-upnp-side' }, [
						E('span', { 'class': 'vt-upnp-port vt-tn' }, [ x.proto + ' ' + x.extport + (x.intport !== x.extport ? ' → ' + x.intport : '') ]),
						E('span', { 'class': 'vt-hint vt-tn' }, [ left != null ? _('Expires in %s').format(fmt.duration(left)) : '' ])
					])
				]);
			})),
			u.maps.length > UPNP_ROWS ? E('button', { 'type': 'button', 'class': 'vt-upnp-more', 'aria-expanded': String(all), 'click': function() { self.toggleUpnp(); } },
				[ all ? _('Show fewer') : _('+%d more').format(u.maps.length - UPNP_ROWS) ]) : '',
			foot
		]);
	},

	/* all the maps, or the first UPNP_ROWS again; the new height at once,
	   as a fold's. The button is built anew: the keyboard stays on it */
	toggleUpnp: function() {
		this.ui.upnpOpen = this.ui.upnpOpen !== true;
		if (this.held) delete this.held.upnp;
		this.paintUpnp();
		var btn = this.el.upnp.querySelectorAll('.vt-upnp-more')[0];
		if (btn) btn.focus();
	},

	/* ------------------------------------------------------------ ports */

	/* a tile only on a device with two Ethernet ports or more
	   (vantage.layout); which devices are ports: model.ports */
	buildPorts: function() {
		var el = this.el;
		el.portsSum = E('span', { 'class': 'vt-hint vt-tn' });
		el.ports = E('div', { 'class': 'vt-ports' });
		return E('section', { 'class': 'vt-tile vt-ports-tile', 'aria-label': _('Ports') }, [
			tileHead('port', _('Ports'), [ el.portsSum, pageLink(insight.PAGES.network, _('Interfaces')) ]),
			el.ports
		]);
	},

	/* a cell per port: its name, its link (a dot, and the negotiated
	   speed; half duplex said), its traffic, the wired hosts learned on
	   it, and a mark where a line to the internet leaves through it (the
	   line's name where there are several). ↓ is what goes to the
	   devices on the port and ↑ what comes from them, as the path's port
	   nodes and the wired list count; on a line's port ↓ is what comes
	   from the internet, as the line itself shows it. A port without a
	   link is quieter, never a warning: an empty socket is no fault. A
	   swconfig switch's port has a link and no counters here. Errors,
	   drops and collisions since boot only where there are any: a line
	   each in the cell, and the same words in its tooltip, so they are
	   there without a pointer too. A port opens its details (drawerPort:
	   its hosts, and its name to set).
	   The cells are built when the ports change and written to in place
	   by every poll, tooltip and all: a cell under the keyboard or the
	   pointer stays the same element */
	paintPorts: function() {
		var self = this, m = this.m, st = this.st, ports = m.ports || [];
		if (!m.portsTile) return;
		var known = ports.length > 0 && ports.every(function(p) { return p.link !== null; });
		txt(this.el.portsSum, known ? _('%d of %d connected').format(ports.filter(function(p) { return p.link; }).length, ports.length) : '');
		/* the names kept for ports that are not here (portsGone): a quiet
		   last line, each leading to that port's details, where a login
		   that may name things removes the name */
		var gone = this.canWrite ? this.portsGone() : [];
		var shape = JSON.stringify([ ports.map(function(p) { return p.id; }), gone.map(function(d) { return [ d, self.portName(d).name ]; }) ]);
		if (shape !== this.portsShape) {
			this.portsShape = shape;
			this.portCells = ports.map(function(p) {
				return E('button', { 'type': 'button', 'click': function() { self.openDrawer('port', p.id); } });
			});
			dom.content(this.el.ports, ports.length ? this.portCells.concat(gone.length ? [ E('p', { 'class': 'vt-hint vt-ports-foot' },
				[ E('span', {}, [ _('Named ports not reported right now:') ]) ].concat(gone.map(function(d) { return self.portRef(d); }))) ] : [])
				: [ E('p', { 'class': 'vt-empty-inline' }, [ _('No Ethernet ports are reported right now.') ]) ]);
		}
		var several = (m.uplinks || []).length > 1;
		/* a note as its label and its counts, so a narrow cell breaks
		   between the two and not before the last word (#168) */
		function note(t) {
			var x = fmt.labelled(t);
			return E('span', { 'class': 'vt-port-note vt-tn' }, x.length > 1 ? x.map(function(p) { return E('span', {}, [ p ]); }) : x);
		}
		ports.forEach(function(p, i) {
			var r = p.link && !p.sw ? st.devRates[p.id] || null : null, line = p.lines.length > 0, c = p.counters, counted = [];
			var rate = r && !(r.rx === 0 && r.tx === 0) ? (line ? fmt.rateParts(r.rx, r.tx) : fmt.rateParts(r.tx, r.rx)) : null;
			if (c && (c.rxErrors || c.txErrors)) counted.push(_('Errors: %s in · %s out').format(fmt.count(c.rxErrors), fmt.count(c.txErrors)));
			if (c && (c.rxDropped || c.txDropped)) counted.push(_('Dropped: %s in · %s out').format(fmt.count(c.rxDropped), fmt.count(c.txDropped)));
			if (c && c.collisions) counted.push(_('Collisions: %s').format(fmt.count(c.collisions)));
			/* a named port (config port, by its device; not a switch chip's) shows that name */
			var named = p.sw ? null : self.portName(p.id), label = named ? named.name : p.name;
			var el = self.portCells[i];
			setClass(el, 'vt-port' + (p.link ? '' : ' vt-port-off'));
			setTitle(el, [
				p.sw ? p.name + ' · ' + _('Port %s of %s').format(p.sw.num, p.sw.name) : named ? label + ' · ' + p.name : p.name,
				p.link === null ? null : !p.link ? _('No link') : p.speed ? model.speedLabel(p.speed) : _('link up'),
				line ? _('Uplink · %s').format(p.lines.join(', ')) : null,
				r ? _('Received %s, sent %s').format(fmt.bits(r.rx), fmt.bits(r.tx)) : null
			].concat(counted).filter(Boolean).join('\n'));
			patch(el, [
				E('span', { 'class': 'vt-port-top' }, [
					E('span', { 'class': 'vt-status vt-status-' + (p.link ? 'ok' : 'off'), 'aria-hidden': 'true' }),
					E('span', { 'class': 'vt-port-name' }, [ label ]),
					line ? pill(several ? p.lines.join(', ') : _('Uplink', 'vantage'), 'accent') : ''
				]),
				E('span', { 'class': 'vt-port-link vt-tn' }, [ p.link === null ? fmt.DASH : !p.link ? _('No link')
					: p.speed ? fmt.phyRate(p.speed.mbps * 1000) + (p.speed.duplex === 'half' ? ' · ' + _('half duplex') : '') : _('link up') ]),
				/* its rates as two items, so a narrow cell wraps them rather than cut them */
				p.link && !p.sw ? E('span', { 'class': 'vt-port-rates vt-tn' }, rate ? [ E('span', {}, [ '↓ ' + rate.dn ]), E('span', {}, [ '↑ ' + rate.up + (rate.unit ? ' ' + rate.unit : '') ]) ]
					: [ E('span', {}, [ r ? _('idle') : fmt.DASH ]) ]) : '',
				p.hosts ? E('span', { 'class': 'vt-port-hosts vt-tn' }, [ p.hosts === 1 ? _('1 device') : _('%d devices').format(p.hosts) ]) : ''
			].concat(counted.map(note)));
		});
	},

	/* --------------------------------------------------- provider tiles */

	/* A tile for each provider this login may ask (tileIds; not one whose
	   first answer said it is not there) that has none yet: its layout
	   id ('x' and the provider's id) in a list. Its name, icon and dot
	   come with its answers (paintTile); before one it goes by the
	   provider's id */
	buildProvided: function() {
		var self = this, ts = this.tileState || {}, out = [], els = this.extEls || (this.extEls = Object.create(null));
		(this.tileIds || []).forEach(function(id) {
			if (els[id] || (ts[id] && ts[id].off)) return;
			var e = els[id] = { head: E('h3', { 'class': 'vt-tile-title' }), extra: E('div', { 'class': 'vt-tile-extra' }), body: E('div', { 'class': 'vt-ext' }) };
			e.tile = self.tiles['x' + id] = E('section', { 'class': 'vt-tile vt-ext-tile' }, [
				E('header', { 'class': 'vt-tile-head' }, [ e.head, e.extra ]),
				e.body
			]);
			self.nameTile(id);
			out.push('x' + id);
		});
		return out;
	},

	/* the tiles of providers the page learnt of after it was built (its
	   first read of the ACL failed: askTiles), made as buildTiles makes
	   tiles and watched as render watches them */
	addProvided: function() {
		var self = this, ro = this.tileRo;
		this.buildProvided().forEach(function(lid) {
			var t = self.tiles[lid];
			t.classList.add('vt-cell');
			t.appendChild(self.buildOverlay(lid));
			self.tileList.push(lid);
			self.el.grid.appendChild(t);
			if (ro) [ t ].concat(Array.prototype.slice.call(t.children)).forEach(function(c) { if (!c.classList.contains('vt-ov')) ro.observe(c); });
		});
	},

	/* Provenance: whose tile it is, so that no provider passes for a tile
	   of the dashboard's own. The head carries the provider's id in a
	   source tag after its name (the look of a client's name source),
	   which its tooltip explains; only provider tiles have one.
	   Customize, the hidden tiles' list and the screen reader name it
	   "name (id)". The id is the object's, from the session's ACL, never
	   from what the provider answered. Its name is that of the last
	   answer that could be read, the id before one */
	tileName: function(id) {
		var t = this.st.ext[id], d = t && t.readable;
		return d ? _('%s (%s)').format(_(d.title), id) : id;
	},

	nameTile: function(id) {
		var e = this.extEls[id], t = this.st.ext[id], d = t && t.readable, lid = 'x' + id, name = this.tileName(id);
		patch(e.head, [
			icon(d ? d.icon : model.TILE_ICONS[0]),
			d ? E('span', { 'class': 'vt-ext-name' }, [ _(d.title) ]) : '',
			E('span', { 'class': 'vt-src vt-ext-src', 'title': _('From another package: %s').format(id) }, [ id ])
		]);
		/* Customize names it too: its controls made again under the name,
		   but not while it is open, which would take a control from under
		   the pointer or the keyboard */
		var ov = this.ov && this.ov[lid];
		if (this.tileNames[lid] === name || (ov && this.editing)) return;
		this.tileNames[lid] = name;
		e.tile.setAttribute('aria-label', name);
		if (ov && ov.root.parentNode === e.tile) e.tile.replaceChild(this.buildOverlay(lid), ov.root);
	},

	paintTiles: function() {
		var self = this;
		Object.keys(this.extEls || {}).forEach(function(id) { self.paintTile(id); });
	},

	/* What a provider handed over, drawn by the dashboard as text: its
	   name and icon (the dashboard's own), its dot (never a health check
	   and never the page title's mark), the link to its LuCI page where
	   this login's menu has it, under LuCI's name for that page, a note
	   and its items. Its words (name, note, labels) are looked up in
	   LuCI's catalogues, as the dashboard's own are; a text value is a
	   value (an operator's name) and is shown as it came, as are a list's
	   rows (tileList), across the tile. A value is
	   written out by its unit, a counter as its rate between two
	   answers, with a meter or the page's values of it where it asks
	   for one. Before an answer, after one that cannot be read and when
	   it does not answer, it says so in words */
	paintTile: function(id) {
		var e = this.extEls[id], t = this.st.ext[id], lid = 'x' + id;
		if (!e || !t || (this.m.extra || []).indexOf(lid) < 0) return;
		var last = t.readable, d = t.state === 'ok' ? t.data : null;
		this.nameTile(id);
		var page = last && last.page ? menuPage(last.page) : null;
		patch(e.extra, [
			d && d.state ? E('span', { 'class': 'vt-status vt-status-' + d.state }, d.state === 'err' || d.state === 'warn' ? [ E('span', { 'class': 'vt-sr' }, [ d.state === 'err' ? _('Error') : _('Warning') ]) ] : []) : '',
			page ? pageLink(last.page, page) : ''
		]);
		if (!d) {
			patch(e.body, [ E('p', { 'class': 'vt-empty-inline' }, [ t.state === 'wait' ? _('Waiting for its first report') : t.state === 'bad' ? _('Sent a report that could not be read') : _('Did not answer in time') ]) ]);
			return;
		}
		patch(e.body, [
			d.note ? E('p', { 'class': 'vt-hint vt-ext-note' }, [ _(d.note) ]) : '',
			d.items.length ? E('div', { 'class': 'vt-ext-items' }, d.items.map(function(x) {
				if (x.rows) return tileList(x);
				var r = x.rate ? t.rates[x.label] : null, level = x.level === 'err' ? ' vt-t-err' : x.level === 'warn' ? ' vt-t-warn' : x.level === 'off' ? ' vt-muted' : '';
				return E('div', { 'class': 'vt-ext-item' }, [
					E('span', { 'class': 'vt-label' }, [ _(x.label) ]),
					E('span', { 'class': 'vt-ext-val vt-tn' + level }, [ tileValue(x, r ? r.rx / 8 : null) ].concat(x.level === 'err' || x.level === 'warn' ? [ E('span', { 'class': 'vt-sr' }, [ ' ' + (x.level === 'err' ? _('Error') : _('Warning')) ]) ] : [])),
					x.max != null ? tileMeter(x) : '',
					x.trend ? tileTrend(t.hist[x.label] || []) : ''
				]);
			})) : ''
		]);
	},

	/* Checked here for a quick answer, then sent to luci.vantage
	   set_alias, which checks again, keeps one section per MAC and commits
	   /etc/config/vantage at once, outside LuCI's Save & Apply (so LuCI's
	   apply/rollback lock does not block it; changes to that config
	   still pending in LuCI stay pending, the plugin loads the file by
	   its path). The names are reloaded after
	   every attempt, failed or not, so the next one starts from what the
	   device holds.
	   -> Promise<true | false | string (error text)> */
	saveAlias: function(mac, name, iconName) {
		var self = this, key = names.normMac(mac);
		var op = names.aliasOp(key ? this.aliases[key] || null : null, mac, name, iconName);
		if (!op.ok) return Promise.resolve(op.error);
		var value = op.op === 'add' || op.op === 'set' ? op.values.name : '';
		var icon = value ? (names.validIcon(iconName) || '') : '';
		return Promise.resolve(callSetAlias(key, value, icon)).then(function(r) {
			return (r && typeof r === 'object' && r.ok === true) ? true : self.aliasError(r);
		}, function() { return false; }).then(function(res) {
			return self.loadAliases().then(function() { return res; }, function() { return res; });
		});
	},

	/* A port's name to luci.vantage set_port, checked here first as the
	   plugin checks it again; a port section a device, committed at once
	   as a station's name is. The names are read again after every
	   attempt. -> Promise<true | false | string (error text)> */
	savePort: function(dev, name, iconName) {
		var self = this, v = names.validateAlias(name);
		if (!names.validPortDev(dev)) return Promise.resolve(false);
		if (!v.ok) return Promise.resolve(v.error);
		var ic = v.value ? (names.validPortIcon(iconName) || '') : '';
		return Promise.resolve(callSetPort(dev, v.value, ic)).then(function(r) {
			return (r && typeof r === 'object' && r.ok === true) ? true : self.aliasError(r, names.PORT_MAX);
		}, function() { return false; }).then(function(res) {
			return self.loadAliases().then(function() { return res; }, function() { return res; });
		});
	},

	/* a weak signal the warnings count: not a station set quiet (#110) */
	isWeak: function(c) {
		/* a paired access point's station: this device cannot help it */
		return !c.ap && c.signal != null && c.signal < insight.WEAK_DBM && !(this.quiet && this.quiet[c.mac]);
	},

	/* sent to luci.vantage set_quiet, which keeps one quiet section per
	   MAC in /etc/config/vantage and commits it at once (as set_alias);
	   reloaded after every attempt, and the health checks with it.
	   -> Promise<true | false | string (error text)> */
	saveQuiet: function(mac, on) {
		var self = this, key = names.normMac(mac);
		this.quietBusy = this.quietBusy || {};
		this.quietSaid = this.quietSaid || {};
		if (!key || this.quietBusy[key]) return Promise.resolve(false);
		this.quietBusy[key] = true;
		delete this.quietSaid[key];
		return Promise.resolve(callSetQuiet(key, on === true)).then(function(r) {
			if (r && typeof r === 'object' && r.ok === true) return true;
			switch (r && typeof r === 'object' ? r.error : null) {
			case 'too-many': return _('This device already keeps %d of these; turn some off first.').format(names.QUIET_MAX);
			case 'failed': return _('The device could not write /etc/config/vantage.');
			}
			return false;
		}, function() { return false; }).then(function(res) {
			delete self.quietBusy[key];
			if (res !== true) self.quietSaid[key] = typeof res === 'string' ? res : _('Could not save this.');
			var done = function() { self.rehealth(); return res; };
			return self.loadAliases().then(done, done);
		});
	},

	/* the health checks again, after a station was set quiet or not */
	rehealth: function() {
		var st = this.st;
		if (!this.m || !st) return;
		st.health = insight.health(this.m, { cpu: this.cpuShown(), uplinkRate: st.uplinkRate, temps: st.temps, crash: st.crash, quiet: this.quiet });
		st.summary = insight.summary(st.health);
		this.paint();
	},

	/* set_alias refusal -> message; false for anything else (no grant, no
	   plugin, transport error) */
	aliasError: function(r, max) {
		switch (r && typeof r === 'object' ? r.error : null) {
		case 'invalid-mac': return _('Not a station MAC address');
		case 'invalid-name': return _('Name contains invisible or control characters');
		case 'name-too-long': return _('Name is longer than %d characters').format(names.NAME_MAX);
		case 'invalid-icon': return _('Unknown device type');
		case 'too-many': return _('This device already stores %d names; remove some first.').format(max || names.ALIAS_MAX);
		case 'failed': return _('The device could not write /etc/config/vantage.');
		}
		return false;
	},

	/* ------------------------------------------------------------ search */

	/* What the theme's palette may list for a query (see SEARCH_EVENT):
	   the clients (stations and wired hosts, a paired access point's with
	   its name), the radios, the Wi-Fi networks by name and the
	   interfaces. Each does what a click on it does on this page: a
	   client's or a radio's details, the Clients list on a network, the
	   Interfaces page. A kind's entries are those the query may find, in
	   name order, cut to SEARCH_MAX: a network of hundreds of clients hands
	   over eight. */
	searchEntries: function(query) {
		var self = this, m = this.m, out = [];
		var q = String(query == null ? '' : query).slice(0, 128).toLowerCase().split(/\s+/).filter(Boolean);
		if (!m) return out;
		function give(kind, list) {
			list.forEach(function(e) { e.hit = searchHit(q, e.title, e.detail + ' ' + e.words); e.key = e.title.toLowerCase(); });
			list.filter(function(e) { return e.hit; }).sort(function(a, b) {
				return (b.hit - a.hit) || (a.key < b.key ? -1 : a.key > b.key ? 1 : 0);
			}).slice(0, SEARCH_MAX).forEach(function(e) {
				out.push({ kind: kind, title: e.title, detail: e.detail, words: e.words, run: e.run });
			});
		}
		function cut(parts, sep, max) { return fmt.safeText(parts.filter(Boolean).join(sep), max); }

		give('client', m.clients.concat(m.wiredHosts || [], m.offline || []).map(function(c) {
			return {
				title: cut([ c.name ], '', 64),
				detail: cut([ c.secondary, c.offline ? _('Offline') : typeof c.port === 'string' ? c.network || c.bridge : c.ssid, c.ap ? _('via %s').format(c.ap.name) : null ], ' · ', 64),
				words: cut([ c.mac ].concat(c.ips || [], !c.ap && self.portName(c.port) ? [ self.portName(c.port).name ] : []), ' ', 256),
				run: function() { self.openDrawer('client', c.mac); }
			};
		}));

		give('radio', m.radios.map(function(r) {
			return {
				title: cut([ r.bandLabel, r.gen || r.id ], ' · ', 64),
				detail: r.channel ? (r.width ? _('Ch %d · %d MHz').format(r.channel, r.width) : _('Ch %d').format(r.channel)) : '',
				words: cut([ r.id, r.htmode, r.channel ? _('Channel') + ' ' + r.channel : null ], ' ', 256),
				run: function() { self.openDrawer('radio', r.id); }
			};
		}));

		/* a network by its name, once: this device's and the paired access
		   points', as the Clients list filters by the name. Not where the
		   layout hides that list, and not one without a name */
		var nets = [], named = Object.create(null);
		function net(ssid, band, clients, mode) {
			if (!ssid) return;
			var n = named[ssid];
			if (!n) nets.push(n = named[ssid] = { ssid: ssid, bands: [], clients: 0, mode: mode });
			else if (n.mode !== mode) n.mode = null;
			if (band && n.bands.indexOf(band) < 0) n.bands.push(band);
			n.clients += clients;
		}
		if (this.el.clients.getClientRects().length) {
			m.ssids.forEach(function(s) { net(s.ssid, s.band, s.clients, s.mode); });
			this.aps().forEach(function(a) { a.nodes.forEach(function(n) { net(n.ssid, n.band, n.clients); }); });
		}
		give('ssid', nets.map(function(n) {
			return {
				title: cut([ n.ssid ], '', 64),
				detail: cut(n.bands.sort().map(wifi.bandLabel).concat(self.ssidCount(n)), ' · ', 64),
				words: '',
				/* open details would cover the list */
				run: function() { self.closeDrawer(); self.filterSsid(n.ssid); }
			};
		}));

		/* the lines to the internet and the other networks, where LuCI
		   has the page the dashboard's own links to them go to */
		var page = insight.PAGES.network;
		function go() { window.location.href = L.url.apply(L, page); }
		give('interface', !hasPage(page) ? [] : (m.uplinks || []).map(function(x) {
			return {
				title: cut([ x.iface ], '', 64),
				detail: cut([ lineAddr(x), x.proto ], ' · ', 64),
				words: cut((x.ifaces || []).concat(x.l3dev, x.dev), ' ', 256),
				run: go
			};
		}).concat((m.networks || []).map(function(n) {
			return {
				title: cut([ n.name ], '', 64),
				detail: cut([ n.ipv4 ? String(n.ipv4).split('/')[0] : null, n.proto ], ' · ', 64),
				words: cut([ n.dev ], '', 256),
				run: go
			};
		})));
		return out;
	},

	/* The firmware's build date (model.buildDate: seconds, or null where
	   system board gives no date) as a row: the day, in UTC as the build
	   stamped it, and how long ago that is; no age for a date ahead of
	   this browser's clock. Nothing without a date. */
	builtRow: function(built) {
		if (built == null) return '';
		var days = Math.floor((Date.now() - built * 1000) / 864e5);
		return kv(_('Firmware built'), [ new Date(built * 1000).toISOString().slice(0, 10), days >= 0 ? E('small', {}, [ fmt.daysAgo(days) ]) : '' ]);
	},

	/* ---------------------------------------------------------- keyboard */

	/* The details drawer is modal (aria-modal): Tab and Shift+Tab go
	   round its controls, as they are now (a poll repaints its body), and
	   from the page behind they come back to it (the control that had
	   the focus is gone). Another dialog over it keeps its own keys. */
	holdTab: function(ev) {
		var box = this.el.drawer, at = document.activeElement, inside = !!at && box.contains(at);
		if (!inside && at && typeof at.closest === 'function' && at.closest('[role="dialog"]')) return;
		var stops = Array.prototype.filter.call(box.querySelectorAll(TAB_STOPS), function(n) {
			return !n.disabled && n.getAttribute('tabindex') !== '-1' && (typeof n.getClientRects !== 'function' || n.getClientRects().length > 0);
		});
		var first = stops[0], last = stops[stops.length - 1];
		if (inside && at !== (ev.shiftKey ? first : last)) return;
		ev.preventDefault();
		if (first) (ev.shiftKey ? last : first).focus();
	},

	handleKey: function(ev) {
		var t = ev.target, typing = t && (t.isContentEditable || /^(INPUT|TEXTAREA|SELECT)$/.test(t.tagName));
		/* Escape in an open chart style list (a select whose list the page
		   draws, focus on an option) closes the list, not Customize */
		if (ev.key === 'Escape' && t && t.tagName === 'OPTION') return;
		if (ev.key === 'Escape' && this.ui.drawer && !document.body.classList.contains('modal-overlay-active')) {
			this.closeDrawer();
			return;
		}
		if (ev.key === 'Escape' && this.editing && !this.drag) {
			this.setEditing(false, this.viewFailed);
			return;
		}
		if (ev.key === 'Tab' && this.ui.drawer && !ev.ctrlKey && !ev.metaKey && !ev.altKey && !document.body.classList.contains('modal-overlay-active')) {
			this.holdTab(ev);
			return;
		}
		/* 'f' focuses the client filter; '/' and Ctrl+K belong to the theme */
		if ((ev.key === 'f' || ev.key === 'F') && !typing && !ev.ctrlKey && !ev.metaKey && !ev.altKey && !this.ui.drawer) {
			ev.preventDefault();
			this.el.filter.focus();
			this.el.filter.select();
		}
		if (ev.key === 'Escape' && t === this.el.filter && this.ui.filter) this.setFilter('');
	}
}, grid.methods, hero.methods, chart.methods, clients.methods, drawer.methods));
