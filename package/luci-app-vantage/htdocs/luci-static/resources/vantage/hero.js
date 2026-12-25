'use strict';
'require baseclass';
'require dom';
'require vantage.fmt as fmt';
'require vantage.wifi as wifi';
'require vantage.model as model';
'require vantage.insight as insight';
'require vantage.wires as wires';
'require vantage.backdrop as backdrop';
'require vantage.kit as kit';

/* Network path topology tile: gateway, uplinks, this device, radios, wired
   ports, paired access points, SVG connectors and compositor flow dots. */

var NETS_SHOWN = kit.NETS_SHOWN;
var STEP_DOTS = kit.STEP_DOTS;
/* a dot moves in steps this long (ms of wall time, at its wire's speed):
   smooth, the browser would draw a frame for every display refresh, sixty
   a second, however slow the dot; the pulses in app.css do the same */
var DOT_STEP_MS = 50;

/* a dot's easing: steps of DOT_STEP_MS of wall time, at its wire's rate */
function dotEasing(dur, rate) {
	return 'steps(' + Math.max(2, Math.round(dur / rate / DOT_STEP_MS)) + ', jump-end)';
}

/* The dots of one wire (the whole trip is dur ms at speed 1) step together
   with every other wire's: each step lasts exactly DOT_STEP_MS and starts on
   a multiple of it on the page's clock, so the browser draws one frame for
   all of them, twenty a second. Left at their own phases, a hundred dots
   asked for a frame at nearly every refresh and the GPU did the work of the
   smooth animation anyway. A wire with fewer steps than dots (the dots
   would land on one another; not so with today's spacing) keeps its
   phases, and a dot that is paused stays so (it is aligned when it plays). */
function alignDots(anims, dur, rate) {
	if (!(dur > 0) || !(rate > 0)) return;
	var steps = Math.max(2, Math.round(dur / rate / DOT_STEP_MS)), stepMs = dur / steps;
	var fit = steps >= anims.length, tl = typeof document !== 'undefined' ? document.timeline : null;
	/* the grid instant just gone, not the nearest: a start in the future
	   would leave a dot with a negative time, undrawn, until it came */
	var now = tl && tl.currentTime != null ? Math.floor(tl.currentTime / DOT_STEP_MS) * DOT_STEP_MS : null;
	anims.forEach(function(a) {
		a.playbackRate = dur / (steps * DOT_STEP_MS);
		if (a.effect && typeof a.effect.updateTiming === 'function') a.effect.updateTiming({ easing: 'steps(' + steps + ', jump-end)' });
		if (!fit || now == null || a.playState === 'paused' || a.currentTime == null) return;
		var at = Math.round(a.currentTime / stepMs) * stepMs;
		a.currentTime = at;
		a.startTime = now - at / a.playbackRate;
	});
}
var icon = kit.icon;
var svgRoot = kit.svgRoot;
var svgPath = kit.svgPath;
var txt = kit.txt;
var setClass = kit.setClass;
var setTitle = kit.setTitle;
var tileHead = kit.tileHead;
var lineAddr = kit.lineAddr;
var lanAddr = kit.lanAddr;
var otherAddrs = kit.otherAddrs;
var shortBits = kit.shortBits;
var sumRates = kit.sumRates;
var switchNote = kit.switchNote;
var unitPx = kit.unitPx;
var reducedMotion = kit.reducedMotion;
var lowPower = kit.lowPower;
var movesUnfocused = kit.movesUnfocused;

/* what a Wi-Fi or wired card is, without a label: a muted icon in its corner */
function kindIcon(name) {
	return E('span', { 'class': 'vt-node-kind' }, [ icon(name, 'vt-ico-sm') ]);
}

/* The same label straddles every uplink wire; only the main one can have a tunnel. */
function linkLabel(line, tunnel) {
	line.dnVal = E('b'); line.dnUnit = E('small');
	line.upVal = E('b'); line.upUnit = E('small');
	line.linkMeta = E('span', { 'class': 'vt-link-meta' });
	var below = [
		E('span', { 'class': 'vt-link-rate vt-link-up' }, [ icon('up'), line.upVal, line.upUnit ]),
		line.linkMeta
	];
	if (tunnel) below.push(tunnel);
	return E('div', { 'class': 'vt-link-label' }, [
		E('span', { 'class': 'vt-link-rate vt-link-down' }, [ icon('down'), line.dnVal, line.dnUnit ]),
		E('span', { 'class': 'vt-link-below' }, below)
	]);
}

function paintLinkLabel(label, line, rate) {
	var down = rate ? fmt.bitsParts(rate.rx) : null, up = rate ? fmt.bitsParts(rate.tx) : null;
	txt(label.dnVal, down ? down.v : fmt.DASH);
	txt(label.dnUnit, down ? down.u : '');
	txt(label.upVal, up ? up.v : fmt.DASH);
	txt(label.upUnit, up ? up.u : '');
	var link = line && (line.portLink || line), speed = link && link.speed, tag = '';
	if (speed) {
		tag = speed.mbps >= 1000 ? (speed.mbps / 1000) + 'G' : speed.mbps + 'M';
		if (speed.duplex === 'full') tag += ' FD';
		if (speed.duplex === 'half') tag += ' HD';
	}
	txt(label.linkMeta, link ? [ link.dev, tag ].filter(Boolean).join(' · ') : _('no uplink'));
}

var METHODS = {
	/* ------------------------------------------------------------- hero */

	buildHero: function() {
		var el = this.el;
		el.path = E('div', { 'class': 'vt-path' });
		el.wires = svgRoot('vt-wires', '0 0 10 10');
		/* the flowing dots: small elements moved with transform */
		el.flows = E('div', { 'class': 'vt-flows', 'aria-hidden': 'true' });
		el.path.appendChild(el.wires);
		el.path.appendChild(el.flows);
		this.wireMap = Object.create(null);
		this.hero = null;
		var tile = this.foldable('hero', E('section', { 'class': 'vt-tile vt-hero', 'aria-label': _('Network path') }, [
			tileHead('pulse', _('Network path'), [ this.foldButton('hero', _('Show or hide the network path')) ]),
			el.path
		]));
		/* packets or stars behind the path, moved by the uplink's rate */
		this.backdrop = backdrop.mount(tile, el.path, lowPower() ? 'none' : this.backdropStyle, { external: true, unfocused: movesUnfocused, unit: unitPx });
		return tile;
	},

	/* the nodes the path shows: rebuilt only when this changes (a radio,
	   SSID, network or wired port comes or goes); a poll updates text in
	   place */
	heroKey: function() {
		/* an SSID node by its interface, 's:' before it: never the wired node's 'w'.
		   On an access point (sib), a paired one on a local port is wired from here
		   and the others from the gateway, so both mode and port presence key the path */
		var m = this.m, sib = !(m.uplink && m.uplink.isWan);
		var aps = this.aps().map(function(a) { return a.id + (a.parent ? '<' + a.parent.id : '') + (sib && a.port ? '!' : '') + '=' + a.nodes.map(function(n) { return 's:' + n.id; }).concat(a.wired ? [ 'w' ] : []).join(','); }).join(';');
		var tail = (this.pathForm === 'compact' ? '\ncompact' : '') + '\nwired=' + this.wiredPorts().join(',') + '\nlines=' + this.extraLines().map(function(x) { return x.iface; }).join(',') + (aps ? '\naps=' + aps + (sib ? '\nsib' : '') : '') + this.portIconKey();
		/* a network that leads to its own port (ownPorts) is another tree */
		var own = m.wired ? this.ownPorts() : null;
		if (m.wired) return 'w\n' + this.pathNets().map(function(n) { return n.name + (own[n.name] ? '>' + own[n.name] : ''); }).join('\n') + tail;
		return 'r\n' + m.radios.map(function(r) {
			return r.id + '=' + m.ssids.filter(function(s) { return s.radio === r.id; }).map(function(s) { return s.id; }).join(',');
		}).join('\n') + tail;
	},

	/* the paired access points, a branch each (also one at the gateway's
	   address: what it reports never makes it the gateway) */
	aps: function() {
		return (this.m && this.m.accessPoints) || [];
	},

	/* an access point's stations and wired hosts, in a few words */
	apCounts: function(a) {
		var out = [ a.clients === 1 ? _('1 client') : _('%d clients').format(a.clients) ];
		if (a.wired) out.push(a.wired === 1 ? _('1 wired') : _('%d wired').format(a.wired));
		return out.join(' · ');
	},

	/* an access point that is not reporting, in a few words for its
	   branch: why, where the collector says so */
	apState: function(a) {
		if (a.state === 'waiting') return _('Waiting for its first report');
		switch (a.error) {
		case 'unreachable': return _('Not reachable over SSH');
		case 'timeout': return _('Did not answer in time');
		case 'hostkey': return _('Host key changed: pair again');
		case 'denied': return _('Refused this device\'s key');
		case 'missing': return _('Vantage add-on not installed on it');
		}
		return a.state === 'offline' ? this.apOffline(a) : _('Sent a report that could not be read');
	},

	apOffline: function(a) {
		return a.age != null ? _('Offline · last report %s').format(fmt.ago(a.age * 1000)) : _('Offline');
	},

	/* the rest of it, for the branch's tooltip */
	apStateMore: function(a) {
		if (a.error === 'missing') return _('Vantage\'s access point add-on is not installed on it');
		return a.state === 'offline' && a.error ? this.apOffline(a) : null;
	},

	/* what the model gave the paired access points (never their raw
	   reports), sorted once a model: the stations by access point and
	   SSID node ('<id> <node>'), the wired hosts behind each by its id */
	apEntries: function() {
		var m = this.m;
		if (!this.apGiven || this.apGiven.m !== m) {
			var sta = Object.create(null), wired = Object.create(null);
			m.clients.forEach(function(c) {
				var k = c.ap ? c.ap.id + ' ' + c.ap.node : null;
				if (k) (sta[k] = sta[k] || []).push(c);
			});
			(m.wiredHosts || []).forEach(function(h) {
				var x = h.ap || h.behind;
				if (x) (wired[x.id] = wired[x.id] || []).push(h);
			});
			this.apGiven = { m: m, sta: sta, wired: wired };
		}
		return this.apGiven;
	},

	/* the lines to the internet beside the main one (failover, mwan3;
	   at most model.MAX_LINES) */
	extraLines: function(m) {
		m = m || this.m;
		return ((m && m.uplinks) || []).slice(1);
	},

	/* the ports with wired hosts downstream of this device, at most 8:
	   hosts on a line's port are the way to its gateway, not clients
	   (on a bridge with several ports whose gateway port is unknown, only
	   the gateway is left out) */
	wiredPorts: function() {
		var m = this.m, out = [], self = this;
		(m.wiredHosts || []).forEach(function(c) {
			/* a host behind a paired access point is on no port here */
			if (c.gateway || c.ap || self.linePort(c.port)) return;
			if (out.indexOf(c.port) < 0) out.push(c.port);
		});
		return out.sort().slice(0, 8);
	},

	/* the networks a device without Wi-Fi shows on the path, eight at most */
	pathNets: function() {
		return this.m.networks.filter(function(n) { return n.up; }).slice(0, 8);
	},

	/* a network on an adapter of its own (#178: lan on eth0, no bridge)
	   has its hosts on that adapter: on a device without Wi-Fi the path
	   leads from the network's node to that port, not from the Wired
	   node. { network: port }, for a network on the path whose port has
	   hosts; a bridge's ports stay under Wired (with VLANs, one port can
	   carry several networks) */
	ownPorts: function() {
		var m = this.m, ports = this.wiredPorts(), routed = m.routedDevs || [], out = Object.create(null);
		if (m.wired) this.pathNets().forEach(function(n) {
			if (n.dev && routed.indexOf(n.dev) >= 0 && ports.indexOf(n.dev) >= 0) out[n.name] = n.dev;
		});
		return out;
	},

	/* the port is one a line to the internet leaves through */
	linePort: function(port, m) {
		m = m || this.m;
		return ((m && m.uplinks) || []).some(function(x) { return x.port && x.port === port; });
	},

	/* the client is a paired access point itself: by its MAC, which it
	   has while it reports, or another address it calls its own (the
	   radio it is a station here with, on a wireless link) */
	pairedAp: function(c, m) {
		return ((m || this.m || {}).accessPoints || []).some(function(a) { return (!!a.mac && a.mac === c.mac) || (a.macs || []).indexOf(c.mac) >= 0; });
	},

	paintHero: function() {
		var key = this.heroKey();
		if (!this.hero || this.hero.key !== key) this.buildHeroNodes(key);
		this.updateHero();
		this.paintWireState();
	},

	buildHeroNodes: function(key) {
		var self = this, m = this.m, path = this.el.path;
		function span(cls) { return E('span', { 'class': cls }); }
		var h = { key: key, radios: [] };

		/* everything but the wires and the dots goes */
		Array.prototype.slice.call(path.childNodes).forEach(function(c) {
			if (c !== self.el.wires && c !== self.el.flows) path.removeChild(c);
		});

		/* more than one line to the internet: each by its interface, the
		   main one (the default route the kernel takes) marked */
		var extra = this.extraLines();
		h.gwKicker = span(extra.length ? 'vt-node-name' : 'vt-node-kicker'); h.gwTitle = span('vt-node-title vt-sens'); h.gwSub = span('vt-node-sub');
		h.gwTag = extra.length ? E('span', { 'class': 'vt-node-tag' }, [ _('default route') ]) : null;
		/* data-vt-tip: its tooltip names the gateway (kit.applyPrivate) */
		h.gw = E('button', { 'type': 'button', 'class': 'vt-node vt-node-gw', 'data-vt-tip': 'sens', 'click': function() { self.openDrawer('uplink', ''); } }, [
			E('span', { 'class': 'vt-node-ico' }, [ icon('globe') ]),
			E('span', { 'class': 'vt-node-body' }, [
				h.gwTag ? E('span', { 'class': 'vt-node-kicker vt-node-kicker-tag' }, [ h.gwKicker, h.gwTag ]) : h.gwKicker,
				h.gwTitle, h.gwSub
			])
		]);
		h.lines = extra.map(function(x) {
			var ln = { id: x.iface, kicker: span('vt-node-name'), title: span('vt-node-title vt-sens') };
			ln.weight = E('span', { 'class': 'vt-node-tag', 'hidden': '' });
			ln.el = E('button', { 'type': 'button', 'class': 'vt-node vt-node-gw vt-node-line', 'data-vt-tip': 'sens', 'click': function() { self.openDrawer('uplink', ln.id); } }, [
				E('span', { 'class': 'vt-node-ico' }, [ icon('globe') ]),
				E('span', { 'class': 'vt-node-body' }, [ E('span', { 'class': 'vt-node-kicker vt-node-kicker-tag' }, [ ln.kicker, ln.weight ]), ln.title ])
			]);
			ln.link = linkLabel(ln);
			return ln;
		});
		var cells = [];
		h.lines.forEach(function(ln) { cells.push(ln.el, ln.link); });
		h.linesEl = cells.length ? E('div', { 'class': 'vt-lines' }, cells) : null;
		/* paired access points: their branches and the rows at the ends
		   need the room (app.css, all under vt-path-mesh: without one the
		   path is as it was). On an access point the others are its
		   siblings, wired from the gateway, this device's node at the top */
		var mesh = this.aps().length > 0, sib = mesh && !(m.uplink && m.uplink.isWan);
		h.compact = this.pathForm === 'compact';
		setClass(path, 'vt-path' + (extra.length ? ' vt-path-lines' : '') + (mesh ? ' vt-path-mesh' : '') + (sib ? ' vt-path-sib' : '') + (h.compact ? ' vt-path-compact' : ''));

		/* a full-tunnel VPN over the line: named on the link it runs through */
		h.tunName = span('vt-link-tunnel-name'); h.tunProto = span('vt-link-tunnel-proto');
		h.tunnel = E('span', { 'class': 'vt-link-tunnel', 'hidden': '' }, [ icon('lock'), h.tunName, h.tunProto ]);
		h.link = linkLabel(h, h.tunnel);

		h.apKicker = span('vt-node-kicker'); h.apTitle = span('vt-node-title'); h.apAddr = span('vt-node-addr vt-mono vt-sens'); h.apUp = span('vt-node-sub');
		/* its other addresses: a label that counts them and opens to list
		   them (#213). The click is the label's own, not the node's; no
		   second control inside the node's button for the keyboard: the
		   node's details list the same under Networks */
		h.apMore = E('span', { 'class': 'vt-node-more', 'click': function(ev) {
			ev.preventDefault(); ev.stopPropagation();
			h.apNets.vtAll = !h.apNets.vtAll;
			self.paintOwnAddrs(h, h.apNets.vtAlso || []);
		} });
		h.apNets = span('vt-node-nets');
		h.ap = E('button', { 'type': 'button', 'class': 'vt-node vt-node-ap', 'click': function() { self.openDrawer('device', 'device'); } }, [
			E('span', { 'class': 'vt-node-ico' }, [ icon('ap') ]),
			E('span', { 'class': 'vt-node-body' }, [ h.apKicker, h.apTitle, E('span', { 'class': 'vt-node-sub vt-node-own' }, [ h.apAddr, h.apMore ]), h.apNets, h.apUp ])
		]);

		h.branches = E('div', { 'class': 'vt-branches' });
		h.watch = [ path, h.gw, h.link, h.ap, h.branches ];
		h.lines.forEach(function(ln) { h.watch.push(ln.el, ln.link); });
		/* a port with wired hosts: the Wired node's, or a network's own,
		   whose traffic is the network's, on the node it hangs from */
		function portNode(p, own) {
			var named = self.portName(p);
			var sn = { id: 'port:' + p, port: p, name: E('span'), count: span('vt-tn'), rate: own ? null : span('vt-node-sub vt-tn'),
				/* one named as an access point's looks like a paired one */
				cls: named && named.icon === 'ap' ? ' vt-node-port-ap' : '' };
			sn.el = E('button', { 'type': 'button', 'class': 'vt-node vt-node-ssid' + sn.cls, 'data-vt-tip': 'sens', 'click': function() { self.showWired(p); } },
				(named && named.icon ? [ E('span', { 'class': 'vt-node-ico' }, [ icon(named.icon) ]) ] : []).concat([
					E('span', { 'class': 'vt-node-body' }, [ E('span', { 'class': 'vt-node-title vt-ssid-name' }, [ sn.name ]), E('span', { 'class': 'vt-node-sub' }, [ sn.count ]) ].concat(sn.rate ? [ sn.rate ] : []))
				]));
			return sn;
		}
		var own = this.ownPorts(), owned = Object.keys(own).map(function(k) { return own[k]; });
		if (m.wired) {
			this.pathNets().forEach(function(n) {
				var b = { id: n.name, ssids: [], kicker: span('vt-node-kicker'), title: span('vt-node-title'), addr: span('vt-node-sub vt-mono vt-sens'), sub: span('vt-node-sub vt-tn') };
				b.el = E('a', { 'class': 'vt-node vt-node-radio vt-node-net', 'data-vt-tip': 'sens', 'href': L.url.apply(L, insight.PAGES.network) }, [
					E('span', { 'class': 'vt-node-body' }, [ b.kicker, b.title, b.addr, b.sub ])
				]);
				/* on an adapter of its own: that port and its hosts under it (#178) */
				if (own[n.name]) b.ssids.push(portNode(own[n.name], true));
				b.wrap = E('div', { 'class': 'vt-branch' }, [ b.el ].concat(b.ssids.length ? [ E('div', { 'class': 'vt-branch-ssids' }, [ b.ssids[0].el ]) ] : []));
				h.radios.push(b);
			});
			if (!h.radios.length) h.branches.appendChild(E('div', { 'class': 'vt-empty-inline' }, [ _('No other interfaces are up') ]));
		}
		else {
			m.radios.forEach(function(r) {
				var b = { id: r.id, ssids: [], badge: span('vt-band'), gen: span('vt-node-gen'), title: span('vt-node-title vt-tn'), sub: span('vt-node-sub vt-tn') };
				b.el = E('button', { 'type': 'button', 'class': 'vt-node vt-node-radio', 'click': function() { self.openDrawer('radio', b.id); } }, [
					E('span', { 'class': 'vt-node-body' }, [ E('span', { 'class': 'vt-node-kicker' }, [ b.badge, b.gen ]), b.title, b.sub ])
				]);
				var col = E('div', { 'class': 'vt-branch-ssids' });
				m.ssids.filter(function(s) { return s.radio === r.id; }).forEach(function(s) {
					var sn = { id: s.id, data: s, tone: null, ico: null, name: E('span', { 'class': 'vt-sens' }), dots: span('vt-dots'), count: span('vt-tn'), sig: null, rows: mesh ? span('vt-leaf-rows') : null };
					sn.title = E('span', { 'class': 'vt-node-title vt-ssid-name' }, [ sn.name ]);
					sn.el = E('button', { 'type': 'button', 'class': 'vt-node vt-node-ssid', 'data-vt-tip': 'sens',
						'click': function() { self.filterSsid(sn.data.ssid, sn.data.band, sn.id); } }, [
						E('span', { 'class': 'vt-node-body' }, [ sn.title, E('span', { 'class': 'vt-node-sub' }, [ sn.dots, sn.count ]) ].concat(sn.rows ? [ sn.rows ] : [])),
						kindIcon('wifi')
					]);
					b.ssids.push(sn);
					col.appendChild(sn.el);
				});
				if (!b.ssids.length) col.appendChild(E('span', { 'class': 'vt-empty-inline' }, [ _('No SSIDs') ]));
				b.wrap = E('div', { 'class': 'vt-branch' }, [ b.el, col ]);
				h.radios.push(b);
			});
			if (!h.radios.length) h.branches.appendChild(E('div', { 'class': 'vt-empty-inline' }, [ _('No radios reported') ]));
		}
		/* wired hosts downstream: one branch beside the radios or the
		   networks, a node per port but those a network leads to; its id
		   is no interface's name */
		var ports = this.wiredPorts().filter(function(p) { return owned.indexOf(p) < 0; });
		if (ports.length) {
			var wb = { id: ':wired', wired: true, ssids: [], title: span('vt-node-sub vt-tn'), sub: span('vt-node-sub vt-tn') };
			wb.el = E('button', { 'type': 'button', 'class': 'vt-node vt-node-radio', 'click': function() { self.showWired(null); } }, [
				E('span', { 'class': 'vt-node-body' }, [ E('span', { 'class': 'vt-node-title' }, [ _('Wired') ]), wb.title, wb.sub ]),
				kindIcon('port')
			]);
			var wcol = E('div', { 'class': 'vt-branch-ssids' });
			ports.forEach(function(p) {
				var sn = portNode(p);
				wb.ssids.push(sn);
				wcol.appendChild(sn.el);
			});
			wb.wrap = E('div', { 'class': 'vt-branch' }, [ wb.el, wcol ]);
			h.radios.push(wb);
		}
		/* the paired access points: a branch each, a node per SSID and one
		   for the wired hosts behind it, each opening the Clients list on
		   that access point; one not reporting has none of them */
		this.aps().forEach(function(a) {
			var ab = { id: ':ap:' + a.id, ap: true, apId: a.id, under: a.parent ? a.parent.id : null, ssids: [], title: span('vt-node-title vt-sens'),
				subAddr: span('vt-sens'), subRest: E('span'), via: span('vt-node-sub'), rateEl: span('vt-node-sub vt-tn') };
			/* its address apart: Hide details covers it */
			ab.sub = E('span', { 'class': 'vt-node-sub vt-tn' }, [ ab.subAddr, ab.subRest ]);
			/* its name, its data in one line, the port it is reached through, its rate: no label, the icon says what it is */
			ab.el = E('button', { 'type': 'button', 'class': 'vt-node vt-node-peer', 'data-vt-tip': 'sens', 'click': function() { self.showAp(a.id); } }, [
				E('span', { 'class': 'vt-node-ico' }, [ icon('ap') ]),
				E('span', { 'class': 'vt-node-body' }, [ ab.title, ab.sub, ab.via, ab.rateEl ])
			]);
			var acol = E('div', { 'class': 'vt-branch-ssids' });
			a.nodes.forEach(function(n) {
				var sn = { id: 's:' + n.id, node: n.id, apNode: n, badge: span('vt-band'), name: E('span', { 'class': 'vt-sens' }), dots: span('vt-dots'), count: span('vt-tn'), sig: null, rows: span('vt-leaf-rows') };
				sn.el = E('button', { 'type': 'button', 'class': 'vt-node vt-node-ssid', 'data-vt-tip': 'sens', 'click': function() { self.filterSsid(sn.apNode.ssid, sn.apNode.band, sn.node, a.id); } }, [
					E('span', { 'class': 'vt-node-body' }, [ E('span', { 'class': 'vt-node-title vt-ssid-name' }, [ sn.badge, ' ', sn.name ]), E('span', { 'class': 'vt-node-sub' }, [ sn.dots, sn.count ]), sn.rows ]),
					kindIcon('wifi')
				]);
				ab.ssids.push(sn);
				acol.appendChild(sn.el);
			});
			/* the wired hosts behind it */
			if (a.wired) {
				var wn = { id: 'w', wiredNode: true, name: E('span'), count: span('vt-tn'), rows: span('vt-leaf-rows') };
				wn.el = E('button', { 'type': 'button', 'class': 'vt-node vt-node-ssid', 'data-vt-tip': 'sens', 'click': function() { self.showWired(null, a.id); } }, [
					E('span', { 'class': 'vt-node-body' }, [ E('span', { 'class': 'vt-node-title vt-ssid-name' }, [ wn.name ]), E('span', { 'class': 'vt-node-sub' }, [ wn.count ]), wn.rows ]),
					kindIcon('port')
				]);
				ab.ssids.push(wn);
				acol.appendChild(wn.el);
			}
			if (!ab.ssids.length && a.state === 'ok') acol.appendChild(E('span', { 'class': 'vt-empty-inline' }, [ _('No SSIDs') ]));
			/* plugged into another: under it and further in, three steps at most */
			ab.wrap = E('div', { 'class': 'vt-branch vt-branch-peer' + (a.parent ? ' vt-branch-d' + Math.min(a.depth, 3) : '') }, [ ab.el, acol ]);
			h.radios.push(ab);
		});
		if (h.compact) this.lineNodes(h);
		/* the paired access points after this device's own branches,
		   under a label of their own: in a row of their own under the
		   path, side by side, each with what it leads to under it (app.css
		   .vt-peers); in the compact path lines among the branches */
		h.peers = mesh && !h.compact ? E('div', { 'class': 'vt-peers' }) : null;
		var firstPeer = true;
		h.radios.forEach(function(b) {
			var box = b.ap && h.peers ? h.peers : h.branches;
			if (b.ap && firstPeer) {
				firstPeer = false;
				box.appendChild(E('div', { 'class': 'vt-branches-label' }, [ m.uplink && m.uplink.isWan ? _('Access points') : _('Other access points') ]));
			}
			box.appendChild(b.wrap);
			h.watch.push(b.wrap, b.el);
			b.ssids.forEach(function(sn) { h.watch.push(sn.el); });
		});

		path.insertBefore(h.gw, this.el.wires);
		path.insertBefore(h.link, this.el.wires);
		/* after the main line's rates: on a phone they stay with it */
		if (h.linesEl) path.insertBefore(h.linesEl, this.el.wires);
		path.insertBefore(h.ap, this.el.wires);
		path.insertBefore(h.branches, this.el.wires);
		/* watched too: its cards change rows without changing size */
		if (h.peers) { path.insertBefore(h.peers, this.el.wires); h.watch.push(h.peers); }
		this.hero = h;
		if (this.wireRo) {
			var ro = this.wireRo;
			ro.disconnect();
			h.watch.forEach(function(el) { ro.observe(el); });
		}
	},

	/* this poll's text, classes and flow state on the nodes in place */
	updateHero: function() {
		var self = this, m = this.m, st = this.st, h = this.hero, up = m.uplink, upR = st.uplinkRate, d = m.device;
		/* a gateway the bridge hears (an access point's router) shows its
		   name once one is known beyond its vendor */
		var gwHost = (m.wiredHosts || []).filter(function(c) { return c.gateway; })[0];
		var gwName = gwHost && /^(alias|dhcp|mdns|dns)$/.test(gwHost.nameSource) ? gwHost.name : null;
		/* A line to the internet shows its own address, the one its
		   provider gave it: two lines of one provider end at the same
		   gateway and would read alike (#88). The gateway is in the
		   tooltip and the details. A device on its gateway's own network
		   (an access point: one line, not a WAN) shows the gateway as
		   before, and its own address stays on its node. */
		/* If a second line becomes the only one, its name need not
		   contain "wan". Keep its role only while the same default
		   route remains. Addresses always come from this poll. */
		var previous = this.pathLines || [];
		var known = up && up.up && up.defaultRoute && previous.some(function(line) {
			return line.iface === up.iface && line.dev === up.l3dev && line.gateway === up.gateway;
		});
		this.pathLines = [];
		if (h.lines.length || known) {
			(m.uplinks || []).forEach(function(line) {
				if (line.defaultRoute && line.up && line.l3dev && line.iface !== 'lan' && line.l3dev !== 'br-lan')
					self.pathLines.push({ iface: line.iface, dev: line.l3dev, gateway: line.gateway });
			});
		}
		var internet = up && (up.isWan || known);
		var own = up && (h.lines.length || internet) ? lineAddr(up) : null;
		var probe = up && up.dns.length ? _('DNS %s').format(up.dns[0]) : null;
		txt(h.gwKicker, h.lines.length && up ? up.iface : internet ? _('Internet') : _('Gateway'));
		txt(h.gwTitle, own || gwName || (up && up.gateway ? up.gateway : up && up.defaultRoute ? up.l3dev : _('No default route', 'vantage')));
		var gwSub = own ? gwName || probe : gwName ? up.gateway : probe;
		/* a name or an address: Hide details covers it */
		setClass(h.gwSub, 'vt-node-sub' + (gwSub ? ' vt-sens' : ''));
		txt(h.gwSub, gwSub || _('Reachability not probed'));
		if (own && up.gateway) setTitle(h.gw, _('Gateway %s').format(up.gateway));
		else if (h.gw.getAttribute('title') != null) h.gw.removeAttribute('title');

		paintLinkLabel(h, up, upR);
		var tun = up && up.tunnel, tunR = tun ? st.devRates[tun.dev] : null;
		if (h.tunnel.hidden !== !tun) h.tunnel.hidden = !tun;
		txt(h.tunName, tun ? tun.iface : '');
		txt(h.tunProto, tun && tun.proto ? tun.proto : '');
		setTitle(h.tunnel, tun ? _('Traffic to the internet goes through %s, a tunnel over this line').format(tun.iface) +
			(tunR ? ' · ↓ ' + fmt.bits(tunR.rx) + ' · ↑ ' + fmt.bits(tunR.tx) : '') : '');
		if (h.gwTag) txt(h.gwTag, tun ? _('default route via %s').format(tun.iface) :
			up && up.routeWeight ? _('IPv4 weight %d').format(up.routeWeight) : _('default route'));

		txt(h.apKicker, m.wired ? _('This device') : _('This access point'));
		txt(h.apTitle, d.model);
		/* beside a line that shows its own address, this device shows the
		   one its own network reaches it at; else the uplink's, as before */
		var here = (own ? lanAddr(m.networks, m) : up ? lineAddr(up) : null) || null;
		txt(h.apAddr, here || fmt.DASH);
		this.paintOwnAddrs(h, otherAddrs(m.addrNets, [ here, own ].concat(this.extraLines().map(lineAddr))));
		txt(h.apUp, d.uptime != null ? _('up %s').format(fmt.duration(d.uptime)) : '');
		h.upActive = !!(upR && upR.rx + upR.tx > 50e3);
		h.upRate = upR ? upR.rx + upR.tx : 0;
		if (this.backdrop) { this.backdrop.update({ down: upR ? upR.rx : null, up: upR ? upR.tx : null, origin: h.ap }); this.kickMotion(); }

		var lines = Object.create(null);
		this.extraLines().forEach(function(x) { lines[x.iface] = x; });
		h.lines.forEach(function(ln) {
			var x = lines[ln.id], r = x ? model.lineRate(x, st.devRates) : null;
			if (!x) return;
			var addr = lineAddr(x), link = x.portLink || x;
			setTitle(ln.el, [ x.iface, link.dev, link.speed ? model.speedLabel(link.speed) : null, addr && x.gateway ? _('Gateway %s').format(x.gateway) : null ].filter(Boolean).join(' · '));
			setClass(ln.el, 'vt-node vt-node-gw vt-node-line' + (x.carrier === false ? ' vt-node-off' : ''));
			txt(ln.kicker, x.iface);
			if (ln.weight.hidden !== !x.routeWeight) ln.weight.hidden = !x.routeWeight;
			txt(ln.weight, x.routeWeight ? _('IPv4 weight %d').format(x.routeWeight) : '');
			txt(ln.title, addr || x.gateway || x.l3dev);
			paintLinkLabel(ln, x, r);
			ln.active = !!(r && r.rx + r.tx > 50e3);
			ln.rate = r ? r.rx + r.tx : 0;
		});

		if (m.wired) {
			var nets = Object.create(null);
			m.networks.forEach(function(n) { if (n.up && !nets[n.name]) nets[n.name] = n; });
			h.radios.forEach(function(b) {
				if (b.wired) { self.updateWiredBranch(b); return; }
				if (b.ap) { self.updateApBranch(b); return; }
				var n = nets[b.id];
				if (!n) return;
				var r = n.dev ? st.devRates[n.dev] : null;
				setTitle(b.el, [ n.name, n.dev, n.ipv4 ].filter(Boolean).join(' · '));
				txt(b.kicker, n.proto || _('Interface'));
				txt(b.title, n.name);
				txt(b.addr, n.ipv4 ? n.ipv4.split('/')[0] : (n.dev || fmt.DASH));
				txt(b.sub, r ? fmt.rates(r.tx, r.rx) : fmt.DASH);
				b.active = !!(r && r.rx + r.tx > 50e3);
				b.rate = r ? r.rx + r.tx : 0;
				if (h.compact) self.paintLine(b, r || null);
				/* its own port (ownPorts) */
				self.paintPortNodes(b.ssids);
			});
			return;
		}

		var radios = Object.create(null), ssids = Object.create(null);
		m.radios.forEach(function(r) { radios[r.id] = r; });
		m.ssids.forEach(function(s) { ssids[s.id] = s; });
		h.radios.forEach(function(b) {
			if (b.wired) { self.updateWiredBranch(b); return; }
			if (b.ap) { self.updateApBranch(b); return; }
			var r = radios[b.id], rr = st.radioRates[b.id];
			if (!r) return;
			setClass(b.el, 'vt-node vt-node-radio' + (r.up ? '' : ' vt-node-off'));
			setClass(b.badge, 'vt-band vt-band-' + (r.band || 'x'));
			txt(b.badge, wifi.bandLabel(r.band));
			txt(b.gen, r.gen || '');
			txt(b.title, r.channel ? (r.width ? _('Ch %d · %d MHz').format(r.channel, r.width) : _('Ch %d').format(r.channel)) : _('Channel —'));
			txt(b.sub, r.disabled ? _('Disabled') : !r.up ? _('Down', 'vantage') : rr ? fmt.rates(rr.tx, rr.rx) : fmt.DASH);
			b.active = !!(rr && rr.rx + rr.tx > 50e3);
			b.rate = rr ? rr.rx + rr.tx : 0;
			if (h.compact) self.paintLine(b, rr || null, r.disabled ? _('Disabled') : !r.up ? _('Down', 'vantage') : null);
			b.ssids.forEach(function(sn) {
				var s = ssids[sn.id];
				if (!s) return;
				sn.data = s;
				/* a lock only where the security is open or weak */
				var tone = s.security.tone === 'open' ? 'unlock' : s.security.tone === 'weak' ? 'lock' : null;
				if (sn.tone !== tone) {
					var ico = tone ? icon(tone, 'vt-ico-sm') : null;
					if (sn.ico) sn.title.removeChild(sn.ico);
					if (ico) sn.title.insertBefore(ico, sn.name);
					sn.ico = ico;
					sn.tone = tone;
				}
				setClass(sn.el, 'vt-node vt-node-ssid' + (s.clients ? '' : ' vt-node-idle'));
				setTitle(sn.el, (s.mode === 'mesh' ? _('Show the peers of %s') : _('Show the clients of %s')).format(s.ssid) + (tone ? '\n' + s.security.long : ''));
				txt(sn.name, s.ssid || _('(hidden)'));
				/* a weak client in words beside the dots, so colour is not all there is
				   (the compact line has its own dot and its label says it) */
				var weakN = h.compact ? 0 : self.weakOf(m.clients.filter(function(c) { return c.ssidId === s.id; })).length;
				txt(sn.count, self.ssidCount(s) + (weakN ? ' · ' + _('%d weak').format(weakN) : ''));
				var dots = m.clients.filter(function(c) { return c.ssidId === s.id; }).slice(0, 8);
				var sig = dots.map(function(c) { return c.level.level + ' ' + c.name + ' · ' + fmt.dbm(c.signal); }).join('\n');
				if (sn.sig !== sig) {
					sn.sig = sig;
					dom.content(sn.dots, dots.map(function(c) { return E('span', { 'class': 'vt-dot vt-lvl-' + c.level.level, 'data-vt-tip': 'sens', 'title': c.name + ' · ' + fmt.dbm(c.signal) }); }));
				}
				if (sn.rows) self.paintLeaf(sn.rows, m.clients.filter(function(c) { return c.ssidId === s.id; }).map(function(c) {
					return { mac: c.mac, name: c.name, ips: c.ips, signal: c.signal, level: c.level.level, rate: st.staRates[c.mac] || null };
				}), false);
				var sr = st.ssidRates[s.id];
				sn.active = !!(sr && sr.rx + sr.tx > 50e3);
				if (h.compact) self.paintLine(sn, sr || null, null, self.weakOf(m.clients.filter(function(c) { return c.ssidId === s.id; })));
			});
		});
	},

	/* the Wired branch of the path: its hosts, and per port (paintPortNodes) */
	updateWiredBranch: function(b) {
		var t = this.paintPortNodes(b.ssids);
		txt(b.title, t.n === 1 ? _('1 device') : _('%d devices').format(t.n));
		txt(b.sub, t.seen ? fmt.rates(t.tx, t.rx) : fmt.DASH);
		b.active = !!(t.seen && t.rx + t.tx > 50e3);
		b.rate = t.seen ? t.rx + t.tx : 0;
		if (b.dn) this.paintLine(b, t.seen ? { rx: t.rx, tx: t.tx } : null);
	},

	/* port nodes (the Wired branch's, or a network's own, #178): per port
	   the one host with its link speed or how many share the port, and the
	   port's traffic: all of its hosts' together, never split between
	   them. A host behind a paired access point is counted in that one's
	   branch, not here; the access point itself goes by its pairing name.
	   -> their hosts and traffic together, { n, rx, tx, seen } */
	paintPortNodes: function(list) {
		var st = this.st, hosts = (this.m.wiredHosts || []).filter(function(c) { return !c.behind; }), n = 0, rx = 0, tx = 0, seen = false;
		var apHosts = this.m.apHosts || {};
		list.forEach(function(sn) {
			var on = hosts.filter(function(c) { return c.port === sn.port; }), r = st.devRates[sn.port], one = on.length === 1 ? on[0] : null;
			var peer = one && apHosts[one.mac], oneName = one ? (peer && peer.port === one.port ? peer.name : one.name) : null;
			var sw = on.length ? on[0].switch : null;
			n += on.length;
			if (r) { rx += r.rx; tx += r.tx; seen = true; }
			/* a port the user named shows that name; its device stays in the tooltip */
			var named = this.portName(sn.port), label = named ? named.name : sn.port;
			/* one that looks like an access point's, with a paired one heard on it: the accent is that one's own card's */
			var paired = on.some(function(c) { return apHosts[c.mac]; });
			setClass(sn.el, 'vt-node vt-node-ssid' + (paired ? '' : sn.cls || '') + (on.length ? '' : ' vt-node-idle'));
			setTitle(sn.el, _('Show the devices on %s').format(sn.port) + (r ? '\n' + _('Port total: %s').format('↓ ' + fmt.bits(r.tx) + ' · ↑ ' + fmt.bits(r.rx)) : '') +
				(sw ? '\n' + switchNote(sw) : ''));
			/* with its host's name: Hide details covers the line */
			setClass(sn.name, one ? 'vt-sens' : '');
			txt(sn.name, one ? label + ' · ' + oneName : label);
			/* under the user's name for it, the port itself leads its card's data line (the compact line keeps its count alone) */
			txt(sn.count, one ? (one.speed ? fmt.phyRate(one.speed.mbps * 1000) : fmt.DASH) : (named && !sn.dn ? sn.port + ' · ' : '') + _('%d devices').format(on.length));
			if (sn.rate) txt(sn.rate, r ? fmt.rates(r.tx, r.rx) : fmt.DASH);
			sn.active = !!(r && r.rx + r.tx > 50e3);
			if (sn.dn) this.paintLine(sn, r || null);
		}, this);
		return { n: n, rx: rx, tx: tx, seen: seen };
	},

	/* where an access point is reached: this device's port, by the user's
	   name for it where there is one, or '' */
	apVia: function(a) {
		if (!a.port) return '';
		var named = this.portName(a.port);
		return _('via %s').format(named ? named.name + ' · ' + a.port : a.port);
	},

	/* a paired access point's branch: its pairing name, address and
	   counts, port and traffic, its stations per SSID and the wired
	   hosts behind it, all as the model gave them to it (apEntries): a
	   MAC it reports that stayed this device's, or another's, is not
	   here. Dimmed, with its state, while it is not reporting */
	updateApBranch: function(b) {
		var a = this.aps().filter(function(x) { return x.id === b.apId; })[0];
		if (!a) return;
		var self = this, r = a.rate, ok = a.state === 'ok', info = a.info || {}, given = this.apEntries();
		var nodes = Object.create(null);
		a.nodes.forEach(function(n) { nodes[n.id] = n; });
		/* what it calls itself only as a detail: the name is the pairing's */
		/* the compact line counts all in one: the split in its tooltip */
		setTitle(b.el, [ ok ? _('Show the clients of %s').format(a.name) : this.apState(a), ok ? (b.dn ? this.apCounts(a) : null) : this.apStateMore(a),
			info.name && info.name !== a.name ? _('Calls itself %s').format(info.name) : null, info.model, a.addr,
			b.dn ? this.apVia(a) : null, ok && info.uptime != null ? _('up %s').format(fmt.duration(info.uptime)) : null,
			a.parent ? _('Wired to %s on %s').format(a.parent.name, a.parent.port) : null,
			ok && a.age != null ? _('Last report %s').format(fmt.ago(a.age * 1000)) : null ].filter(Boolean).join('\n'));
		txt(b.title, a.name);
		/* the card's data in one line: its address, and its counts or why it is not reporting */
		var addr = b.dn ? null : a.addr, state = ok ? this.apCounts(a) : this.apState(a);
		txt(b.subAddr, addr || '');
		txt(b.subRest, (addr && state ? ' · ' : '') + (state || ''));
		txt(b.via, this.apVia(a));
		txt(b.rateEl, ok && r ? fmt.rates(r.tx, r.rx) : '');
		setClass(b.el, 'vt-node vt-node-peer' + (!ok ? ' vt-node-off' : a.clients || a.wired ? '' : ' vt-node-idle'));
		b.ssids.forEach(function(sn) {
			if (sn.wiredNode) {
				txt(sn.name, _('Wired'));
				txt(sn.count, a.wired === 1 ? _('1 device') : _('%d devices').format(a.wired));
				setTitle(sn.el, _('Show the wired devices of %s').format(a.name));
				self.paintLeaf(sn.rows, (given.wired[a.id] || []).map(function(h) {
					var x = h.ap || h.behind;
					return { mac: h.mac, name: h.name, ips: h.ips, speed: x.speed, rate: x.rate };
				}), true);
				sn.active = false;
				return;
			}
			var n = nodes[sn.node];
			if (!n) return;
			sn.apNode = n;
			var heard = given.sta[a.id + ' ' + n.id] || [];
			self.paintLeaf(sn.rows, heard.map(function(c) {
				return { mac: c.mac, name: c.name, ips: c.ips, signal: c.signal, level: c.level.level, rate: c.ap.rate };
			}), false);
			setClass(sn.badge, 'vt-band vt-band-' + (n.band || 'x'));
			txt(sn.badge, wifi.bandLabel(n.band));
			txt(sn.name, n.ssid || _('(hidden)'));
			/* its signal dots, as the router's own networks have, up to eight */
			var sig = heard.slice(0, 8).map(function(c) { return c.level.level + ' ' + c.name + ' · ' + fmt.dbm(c.signal); }).join('\n');
			if (sn.sig !== sig) {
				sn.sig = sig;
				dom.content(sn.dots, heard.slice(0, 8).map(function(c) { return E('span', { 'class': 'vt-dot vt-lvl-' + c.level.level, 'data-vt-tip': 'sens', 'title': c.name + ' · ' + fmt.dbm(c.signal) }); }));
			}
			var weakN = b.dn ? 0 : self.weakOf(heard).length;
			txt(sn.count, (n.clients === 1 ? _('1 client') : _('%d clients').format(n.clients)) + (weakN ? ' · ' + _('%d weak').format(weakN) : ''));
			setClass(sn.el, 'vt-node vt-node-ssid' + (n.clients ? '' : ' vt-node-idle'));
			setTitle(sn.el, [ n.ifname, n.bssid ? fmt.mac(n.bssid) : null, n.channel ? _('channel %d').format(n.channel) : null, n.freq ? fmt.mhz(n.freq) : null ].filter(Boolean).join(' · '));
			sn.active = false;
		});
		b.active = !!(ok && r && r.rx + r.tx > 50e3);
		b.rate = ok && r ? r.rx + r.tx : 0;
		if (!b.dn) return;
		/* compact: all it has in one count, its state beside its name;
		   a node's rate is what its rows would have added up to */
		var all = a.clients + a.wired;
		txt(b.cstate, ok ? '' : this.apState(a));
		txt(b.cnum, ok ? (all === 1 ? _('1 device') : _('%d devices').format(all)) : '');
		this.paintLine(b, ok ? r : null, ok ? null : '');
		b.ssids.forEach(function(sn) {
			var list = (sn.wiredNode ? given.wired[a.id] : given.sta[a.id + ' ' + sn.node]) || [];
			/* none there: nothing moves */
			var rate = list.length ? sumRates(list.map(function(c) { return (c.ap || c.behind).rate; })) : { rx: 0, tx: 0 };
			self.paintLine(sn, rate, null, sn.wiredNode ? null : self.weakOf(list));
		});
	},

	/* The compact path (Customize, #157): every node of the branches one
	   line. A node keeps its element, its click, its classes and the
	   spans a poll writes; instead of a card's body it holds cells: its
	   name, how many (after a dot where a client there has a weak
	   signal), and its rate down and up, in columns every line shares
	   (app.css). Left out: the client rows, the signal dot of every
	   client, a radio's generation, a network's protocol, an access
	   point's address, port and uptime (in its tooltip) */
	lineNodes: function(h) {
		function span(cls) { return E('span', { 'class': cls }); }
		function oneLine(x, name, num, weak) {
			x.cname = E('span', { 'class': 'vt-cl-name' }, name);
			/* its tooltip carries the name from now on (setTitle) */
			x.el.vtTip = '';
			x.weak = weak ? span('vt-dots') : null;
			x.cnum = E('span', { 'class': 'vt-cl-num vt-tn' }, (x.weak ? [ x.weak ] : []).concat(num));
			/* the rate down in full, and short for a narrow tree (app.css) */
			x.dnl = span('vt-cl-long');
			x.dns = span('vt-cl-short');
			x.dn = E('span', { 'class': 'vt-cl-dn vt-tn' }, [ x.dnl, x.dns ]);
			x.up = span('vt-cl-up vt-tn');
			x.rows = null;
			dom.content(x.el, [ x.cname, x.cnum, x.dn, x.up ]);
		}
		h.radios.forEach(function(b) {
			if (b.ap) {
				b.cstate = span('vt-cl-state');
				oneLine(b, [ icon('ap', 'vt-ico-sm'), b.title, ' ', b.cstate ], []);
				/* its name in the tooltip, not why it is not reporting: that follows there */
				b.tip = b.title;
			}
			else if (b.wired) {
				/* its count in the count's cell, as the other lines' */
				setClass(b.title, 'vt-tn');
				oneLine(b, [ E('span', { 'class': 'vt-node-title' }, [ _('Wired') ]) ], [ b.title ]);
			}
			else if (b.badge) oneLine(b, [ b.badge, ' ', b.title ], []);
			else oneLine(b, [ b.title, ' ', b.addr ], []);
			b.ssids.forEach(function(sn) {
				if (sn.data) oneLine(sn, [ sn.title ], [ sn.count ], true);
				else oneLine(sn, [ E('span', { 'class': 'vt-node-title vt-ssid-name' }, sn.badge ? [ sn.badge, ' ', sn.name ] : [ sn.name ]) ], [ sn.count ], !!sn.badge);
			});
		});
	},

	/* a compact line's rate, its weak-signal dot and its label: one
	   control, named with every cell's text and both directions of the
	   rate (the narrow layouts show only the first). r: { rx, tx } as the
	   node counts them, ↓ what went towards its devices as the cards
	   read; null before the first counters. state: words in the rate's
	   place ('' for none). weak: the clients there whose signal is weak */
	paintLine: function(x, r, state, weak) {
		var idle = !!r && r.rx === 0 && r.tx === 0, word = state != null ? state : !r ? fmt.DASH : idle ? _('idle') : null;
		txt(x.dnl, word != null ? word : '↓ ' + fmt.bits(r.tx));
		txt(x.dns, word != null ? word : '↓' + shortBits(r.tx));
		txt(x.up, state != null || !r || idle ? '' : '↑ ' + fmt.bits(r.rx));
		if (x.weak) {
			var tip = (weak || []).slice(0, 8).map(function(c) { return c.name + ' · ' + fmt.dbm(c.signal); }).join('\n');
			if (x.weakSig !== tip) {
				x.weakSig = tip;
				dom.content(x.weak, tip ? [ E('span', { 'class': 'vt-dot vt-lvl-crit', 'data-vt-tip': 'sens', 'title': tip }) ] : []);
			}
		}
		/* without a count (a radio, a network, an access point not
		   reporting) the name takes the count's cell too (app.css) */
		setClass(x.cname, 'vt-cl-name' + (x.cnum.textContent ? '' : ' vt-cl-wide'));
		var tip = (x.tip || x.cname).textContent.replace(/\s+/g, ' ').trim();
		if (x.el.vtTip !== tip) { x.el.vtTip = tip; setTitle(x.el, x.el.vtTitle || ''); }
		var label = [ x.cname.textContent.trim(), x.cnum.textContent, state != null ? state : r ? fmt.rates(r.tx, r.rx) : '',
			weak && weak.length ? _('%d weak').format(weak.length) : '' ].filter(Boolean).join(', ');
		if (x.el.getAttribute('aria-label') !== label) x.el.setAttribute('aria-label', label);
	},

	/* the clients whose signal the Signal check would call weak, those
	   set quiet left out (#110); a paired access point's too, on its own
	   lines, where its rows would have shown them red */
	weakOf: function(list) {
		var quiet = this.quiet || {};
		return list.filter(function(c) { return c.signal != null && c.signal < insight.WEAK_DBM && !quiet[c.mac]; });
	},

	/* the devices at the end of a branch (only with paired access points),
	   a line each: name, address, signal (or link speed when wired) and
	   traffic; the busiest first, at most five.
	   list: [ { mac, name, ips, signal, level, speed, rate: { rx, tx } } ] */
	paintLeaf: function(el, list, wired) {
		if (!el) return;
		var self = this, MAX = 5;
		var rows = list.slice().sort(function(a, b) {
			var va = a.rate ? a.rate.rx + a.rate.tx : -1, vb = b.rate ? b.rate.rx + b.rate.tx : -1;
			return vb - va || (a.name < b.name ? -1 : a.name > b.name ? 1 : 0);
		});
		/* the "+n more" line opens the rest, as the WireGuard tile's does
		   (a click like the rows' own); "Show fewer" closes it again */
		el.vtAll = el.vtAll === true && rows.length > MAX;
		var shown = el.vtAll ? rows : rows.slice(0, MAX), more = rows.length - shown.length;
		var cells = shown.map(function(c) {
			var r = c.rate, live = !!(r && r.rx + r.tx > 0);
			var mid = wired ? (c.speed ? fmt.phyRate(c.speed.mbps * 1000) : '') : (c.signal != null ? String(c.signal) : '');
			return [ c.mac, c.name, mid, c.level || '', live ? '↓' + shortBits(r.tx) : '', (c.ips || []).filter(function(ip) { return model.parseIPv4(ip); })[0] || '',
				live ? '↑' + shortBits(r.rx) : '', live ? '↓ ' + fmt.bits(r.tx) + ' · ↑ ' + fmt.bits(r.rx) : '' ];
		});
		var sig = JSON.stringify([ cells, more, el.vtAll ]);
		if (el.vtSig === sig) return;
		el.vtSig = sig;
		/* a row opens the device's details, the click its own, not the
		   node's; no second control inside the node's button for the
		   keyboard: the node opens the same list */
		function open(ev, mac) { ev.preventDefault(); ev.stopPropagation(); self.openDrawer('client', mac); }
		dom.content(el, cells.map(function(x) {
			return E('span', { 'class': 'vt-leaf-row', 'data-vt-tip': 'sens',
				'title': [ _('Show details'), x[1], x[5], wired ? x[2] : x[2] ? fmt.dbm(+x[2]) : '', x[7] ].filter(Boolean).join(' · '),
				'click': function(ev) { open(ev, x[0]); } }, [
				E('span', { 'class': 'vt-leaf-name vt-sens' }, [ x[1] ]),
				E('span', { 'class': 'vt-leaf-ip vt-tn vt-sens' }, [ x[5] ]),
				E('span', { 'class': 'vt-leaf-sig vt-tn' + (x[3] ? ' vt-lvl-' + x[3] : '') }, [ x[2] ]),
				E('span', { 'class': 'vt-leaf-rate vt-tn' }, [ x[4] ]),
				E('span', { 'class': 'vt-leaf-rate vt-tn' }, [ x[6] ])
			]);
		}).concat(more > 0 || el.vtAll ? [ E('span', { 'class': 'vt-leaf-more', 'title': el.vtAll ? _('Show fewer') : _('Show all'),
			'click': function(ev) { ev.preventDefault(); ev.stopPropagation(); el.vtAll = !el.vtAll; el.vtSig = null; self.paintLeaf(el, list, wired); } },
			[ el.vtAll ? _('Show fewer') : _('+%d more').format(more) ]) ] : []));
	},

	/* the addresses this device has on its other networks, on its node
	   (#213): their number, and each with its network once the label is
	   opened */
	paintOwnAddrs: function(h, also) {
		var el = h.apNets, open = !!el.vtAll && also.length > 0, sig = JSON.stringify([ also, open ]);
		el.vtAlso = also;
		if (el.vtSig === sig) return;
		el.vtSig = sig;
		txt(h.apMore, !also.length ? '' : open ? _('Show fewer') : _('+%d more').format(also.length));
		setTitle(h.apMore, !also.length ? '' : open ? _('Show fewer') : _('Show all'));
		if (h.apMore.hidden !== !also.length) h.apMore.hidden = !also.length;
		if (el.hidden !== !open) el.hidden = !open;
		/* closed and nothing listed: nothing to take away */
		if (open || el.vtListed) dom.content(el, open ? also.slice(0, NETS_SHOWN).map(function(x) {
			return E('span', { 'class': 'vt-node-net' }, [ E('span', { 'class': 'vt-node-net-name' }, [ x.name ]), E('span', { 'class': 'vt-node-net-addr vt-mono vt-sens' }, [ x.addr ]) ]);
		}).concat(also.length > NETS_SHOWN ? [ E('span', { 'class': 'vt-node-net vt-hint' }, [ _('+%d more').format(also.length - NETS_SHOWN) ]) ] : []) : []);
		el.vtListed = open;
	},

	scheduleWires: function() {
		var self = this;
		if (!window.requestAnimationFrame) { this.drawWires(); return; }
		if (this.wirePending) return;
		this.wirePending = true;
		window.requestAnimationFrame(function() { self.wirePending = false; self.drawWires(); });
	},

	/* the wires the nodes call for: key, ends, and how busy */
	wireList: function() {
		var self = this, h = this.hero, out = [], peer = Object.create(null), at = Object.create(null), n = 0;
		if (!h) return out;
		h.radios.forEach(function(b) { if (b.ap) { peer[b.apId] = b.el; at[b.apId] = n++; } });
		out.push({ key: 'gw', from: h.gw, to: h.ap, active: h.upActive, speed: wires.speed(h.upRate), main: true, tunnel: !!(this.m && this.m.uplink && this.m.uplink.tunnel) });
		h.lines.forEach(function(ln, k) { out.push({ key: 'l:' + ln.id, from: ln.el, to: h.ap, active: ln.active, speed: wires.speed(ln.rate), line: k }); });
		h.radios.forEach(function(b) {
			/* one plugged into another paired one: from that one, down its
			   left side as its own SSIDs' wires go when stacked. On an
			   access point the other paired ones are its siblings: wired
			   from the gateway (drawWires falls back to this device), but
			   for one on a port of this device, as its card says (apVia).
			   `card` and `under`: its card's place among the access
			   points' and that of the one it is plugged into (none: -1),
			   for their row (drawWires, wires.row) */
			var w = { key: 'r:' + b.id, from: h.ap, to: b.el, active: b.active, speed: wires.speed(b.rate) };
			if (b.ap) {
				w.card = at[b.apId];
				w.under = peer[b.under] ? at[b.under] : -1;
				if (peer[b.under]) w.from = peer[b.under];
				else if (!(self.m && self.m.uplink && self.m.uplink.isWan) && !self.aps().some(function(a) { return a.id === b.apId && a.port; })) { w.from = h.gw; w.elbow = true; w.alt = h.ap; }
			}
			out.push(w);
			b.ssids.forEach(function(sn) { out.push({ key: 's:' + b.id + ':' + sn.id, from: b.el, to: sn.el, active: sn.active, speed: 1 }); });
		});
		return out;
	},

	/* connectors between the hero nodes, measured after layout (called
	   from the ResizeObserver); wires are kept by key so the flow does not
	   restart when nothing moved */
	drawWires: function() {
		var self = this, path = this.el && this.el.path, svg = this.el && this.el.wires;
		if (!path || !svg || !this.hero || !path.isConnected) return;
		var box = path.getBoundingClientRect();
		/* folded or hidden: no dots running where nobody sees them, and
		   none rebuilt by a poll until the path has a size again */
		if (!box.width) { this.stopFlows(); return; }
		this.flowsHidden = false;
		/* the wires are drawn in the stylesheet's units (wires.js): the
		   boxes divided by the pixels a unit takes, and the SVG's viewBox
		   in units over its size in pixels */
		var u = unitPx(), bw = Math.round(box.width), bh = Math.round(box.height);
		var vb = '0 0 ' + +(bw / u).toFixed(2) + ' ' + +(bh / u).toFixed(2);
		if (svg.getAttribute('viewBox') !== vb || svg.getAttribute('width') !== String(bw)) {
			svg.setAttribute('viewBox', vb);
			svg.setAttribute('width', String(bw));
			svg.setAttribute('height', String(bh));
		}
		var rects = new Map();
		function rect(el) {
			var r = rects.get(el);
			if (!r) {
				var b = el.getBoundingClientRect();
				r = { l: (b.left - box.left) / u, r: (b.right - box.left) / u, t: (b.top - box.top) / u, b: (b.bottom - box.top) / u, cy: ((b.top + b.bottom) / 2 - box.top) / u };
				rects.set(el, r);
			}
			return r;
		}

		var list = this.wireList(), seen = Object.create(null), map = this.wireMap;
		list.forEach(function(w) { rect(w.from); rect(w.to); if (w.alt) rect(w.alt); });
		/* the paired access points' row is one (wires.row) where its
		   first card lies below this device's node and starts left of it;
		   on a phone the cards are stacked under the device and set in,
		   as the branches are, and wired as those */
		var h = this.hero, cards = h.peers ? h.radios.filter(function(b) { return b.ap; }).map(function(b) { return rect(b.el); }) : [];
		var row = cards.length && cards[0].t >= rect(h.ap).b && cards[0].l < rect(h.ap).l ? { cards: cards, left: rect(h.peers).l,
			/* wireList lists their wires in the cards' order */
			under: list.filter(function(w) { return w.card != null; }).map(function(w) { return w.under; }),
			/* mixed roots (both this device and the gateway feed cards in the row): separate their buses */
			mixed: list.some(function(w) { return w.card != null && w.under < 0 && w.from === h.ap; }) &&
				list.some(function(w) { return w.card != null && w.under < 0 && w.from === h.gw; }) } : null;
		list.forEach(function(w) {
			seen[w.key] = true;
			var g = map[w.key];
			if (!g) {
				g = map[w.key] = { base: svgPath('', 'vt-wire'), flow: svgPath('', 'vt-flow'), fw: E('div', { 'class': 'vt-fwire' }), dots: [], anims: [], steps: [], d: null };
				svg.appendChild(g.base);
				svg.appendChild(g.flow);
				self.el.flows.appendChild(g.fw);
			}
			/* the elbow only where it passes clear of this device's node:
			   the branch to the right of the gateway and below the device
			   (not when the narrow layouts stack them) */
			var elbow = !!w.elbow && rect(w.to).l > rect(w.from).r && rect(w.to).cy > rect(w.alt).b;
			var c = row && w.card != null ? wires.row(rect(w.from), row.cards, w.card, row.under, row.left, row.mixed && w.from === h.gw ? 1 : 0)
				: w.line != null ? wires.line(rect(w.from), rect(w.to), w.line) : elbow ? wires.elbow(rect(w.from), rect(w.to))
				: wires.curve(rect(w.elbow ? w.alt : w.from), rect(w.to));
			g.from = w.from;
			g.elbow = !!w.elbow;
			g.under = w.under;
			if (g.d !== c.d) {
				g.base.setAttribute('d', c.d);
				g.flow.setAttribute('d', c.d);
				g.d = c.d;
				var rs = wires.resample(c.pts, 8);
				g.samples = rs.pts;
				g.len = rs.len;
			}
		});
		Object.keys(map).forEach(function(k) {
			if (seen[k]) return;
			var g = map[k];
			self.clearDots(g);
			svg.removeChild(g.base);
			svg.removeChild(g.flow);
			self.el.flows.removeChild(g.fw);
			delete map[k];
		});
		this.paintWireState(true);
	},

	/* which wires carry traffic and how fast: classes only, no geometry */
	paintWireState: function(drawn) {
		var self = this, map = this.wireMap, still = reducedMotion() || !!this.flowsHidden || lowPower();
		if (!map) return;
		var list = this.wireList();
		if (!drawn && list.some(function(w) { var g = map[w.key]; return g && g.from !== undefined && (g.from !== w.from || g.elbow !== !!w.elbow || g.under !== w.under); })) {
			this.scheduleWires();
			return;
		}
		list.forEach(function(w) {
			var g = map[w.key];
			if (!g) return;
			setClass(g.base, 'vt-wire' + (w.main ? ' vt-wire-main' : '') + (w.tunnel ? ' vt-wire-tunnel' : '') + (w.active ? ' vt-wire-on' : ''));
			setClass(g.flow, 'vt-flow vt-flow-' + w.speed + (w.active ? ' vt-flow-on' : ''));
			self.syncFlow(g, !!(w.active && !still && g.d), w.speed);
		});
	},

	/* The flow: about one dot every 16 px moving along the wire, each
	   animated with transform only (the compositor runs it; the old
	   stroke-dashoffset animation repainted the wire layer every frame).
	   Dots exist only while a wire is busy; reduced motion shows the static
	   dotted path (app.css) instead. */
	syncFlow: function(g, on, speed) {
		if (on) {
			if (g.offTimer) { window.clearTimeout(g.offTimer); g.offTimer = null; }
			if (g.dotsFor !== g.d) this.buildDots(g, speed);
			else if (g.speed !== speed) {
				/* the steps follow the speed: one every DOT_STEP_MS of wall time */
				alignDots(g.anims, wires.trip(g.len), wires.rate(speed));
			}
			g.speed = speed;
		}
		else if (g.dots.length && !g.offTimer) {
			/* fade out (app.css), then stop */
			var self = this;
			g.offTimer = window.setTimeout(function() { g.offTimer = null; self.clearDots(g); }, 450);
		}
		setClass(g.fw, 'vt-fwire' + (g.speed === 3 ? ' vt-fwire-3' : '') + (on ? ' vt-fwire-on' : ''));
	},

	buildDots: function(g, speed) {
		this.clearDots(g);
		g.dotsFor = g.d;
		if (!g.samples || g.samples.length < 2 || !(g.len >= 8) || typeof g.fw.animate !== 'function') return;
		var n = wires.dots(g.len), dur = wires.trip(g.len), rate = wires.rate(speed);
		g.steps = [];
		for (var i = 0; i < n; i++) {
			var dot = E('span', { 'class': 'vt-fdot' });
			g.fw.appendChild(dot);
			/* every dot takes the whole trip, started i/n of the way along;
			   paused: the clock moves it (stepMotion), at the wire's rate */
			var a = dot.animate(wires.keyframes(g.samples), { duration: dur, iterations: Infinity, easing: dotEasing(dur, rate) });
			a.playbackRate = rate;
			a.currentTime = dur * i / n;
			if (STEP_DOTS) { a.pause(); g.steps.push({ a: a, dur: dur, at: dur * i / n }); }
			else if (this.motionOn === false || this.pathSeen === false) a.pause();
			g.dots.push(dot);
			g.anims.push(a);
		}
		alignDots(g.anims, dur, rate);
		this.kickMotion();
	},

	/* the dots move while the page's motion is on and the path is in view:
	   out of sight the browser stops drawing a dot but not ticking it */
	syncDots: function() {
		/* stepped dots are paused for good: the clock moves them */
		if (STEP_DOTS) return;
		var go = this.motionOn !== false && this.pathSeen !== false, map = this.wireMap || {};
		Object.keys(map).forEach(function(k) {
			var g = map[k];
			g.anims.forEach(function(a) { if (go) a.play(); else a.pause(); });
			/* playing starts from now: back onto the shared steps */
			if (go && g.anims.length && g.len > 0) alignDots(g.anims, wires.trip(g.len), wires.rate(g.speed));
		});
	},

	/* is the path in view (as the backdrop asks of its own box)? */
	watchPath: function() {
		var self = this;
		if (typeof IntersectionObserver !== 'function' || !this.el || !this.el.path) return;
		this.pathIo = new IntersectionObserver(function(es) {
			self.pathSeen = !!es[es.length - 1].isIntersecting;
			self.syncDots();
		});
		this.pathIo.observe(this.el.path);
	},

	clearDots: function(g) {
		if (g.offTimer) { window.clearTimeout(g.offTimer); g.offTimer = null; }
		g.anims.forEach(function(a) { a.cancel(); });
		g.dots.forEach(function(d) { if (d.parentNode) d.parentNode.removeChild(d); });
		g.anims = [];
		g.steps = [];
		g.dots = [];
		g.dotsFor = null;
	},

	stopFlows: function() {
		var self = this, map = this.wireMap || {};
		this.flowsHidden = true;
		Object.keys(map).forEach(function(k) { self.clearDots(map[k]); setClass(map[k].fw, 'vt-fwire'); });
	}
};

return baseclass.extend({
	methods: METHODS
});
