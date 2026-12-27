'use strict';
'require baseclass';
'require dom';
'require vantage.fmt as fmt';
'require vantage.wifi as wifi';
'require vantage.kit as kit';

/* Clients tile: Wi-Fi, wired and offline tables, quick filters, sorting,
   network grouping and persistent keyed row handles mutated in place. */

var icon = kit.icon;
var svgRoot = kit.svgRoot;
var svgRect = kit.svgRect;
var txt = kit.txt;
var setClass = kit.setClass;
var setTitle = kit.setTitle;
var setOptTitle = kit.setOptTitle;
var setW = kit.setW;
var hueOf = kit.hueOf;
var madeName = kit.madeName;
var pill = kit.pill;
var apPill = kit.apPill;
var switchNote = kit.switchNote;
var tileHead = kit.tileHead;
var reducedMotion = kit.reducedMotion;
var readSorts = kit.readSorts;
var writeSorts = kit.writeSorts;

var METHODS = {
	/* the Clients tile on its wired list, on one port's hosts, a paired
	   access point's (its id) or all */
	showWired: function(port, ap) {
		this.ui.kind = 'wired';
		this.ui.chip = ap ? 'ap:' + ap : port ? 'port:' + port : 'all';
		this.visitClients();
	},

	/* a paired access point's branch: the Clients list on its stations,
	   else on the wired hosts behind it */
	showAp: function(id) {
		var wifiHere = ((this.m && this.m.clients) || []).some(function(c) { return c.ap && c.ap.id === id; });
		if (wifiHere) this.showClients('ap:' + id);
		else this.showWired(null, id);
	},

	/* the Clients tile on its Wi-Fi list, on one quick filter (weak signal) */
	showClients: function(chip) {
		this.ui.kind = 'wifi';
		this.ui.chip = chip;
		this.visitClients();
	},

	visitClients: function() {
		/* A path click may temporarily show the list. Never save the reveal. */
		if (this.hiddenClients && !this.editing) {
			this.revealClients = true;
			this.doLayout();
		}
		this.setFilter('');
		this.el.clients.scrollIntoView({ behavior: reducedMotion() ? 'auto' : 'smooth', block: 'start' });
	},

	/* ----------------------------------------------------------- clients */

	buildClients: function() {
		var self = this, el = this.el, ui = this.ui;
		el.filter = E('input', { 'type': 'text', 'class': 'vt-filter-input vt-sens', 'placeholder': _('Filter by name, address, SSID…'),
			'aria-label': _('Filter clients'), 'autocomplete': 'off', 'spellcheck': 'false',
			'input': function(ev) { self.ui.filter = ev.target.value; self.pickClients(); } });
		el.filterClear = E('button', { 'type': 'button', 'class': 'vt-filter-clear', 'aria-label': _('Clear filter', 'vantage'), 'hidden': 'hidden',
			'click': function() { self.setFilter(''); el.filter.focus(); } }, [ icon('close') ]);
		/* the quick filters sit in a menu at the end of the search box; the
		   one in force shows as a tag in the box, so none is ever hidden */
		el.filterTag = E('button', { 'type': 'button', 'class': 'vt-ftag', 'hidden': 'hidden',
			'click': function(ev) { ev.preventDefault(); ui.chip = 'all'; self.pickClients(); el.filter.focus(); } });
		el.filterBtn = E('button', { 'type': 'button', 'class': 'vt-filter-btn', 'aria-haspopup': 'true', 'aria-expanded': 'false',
			'aria-label': _('Quick filters'), 'title': _('Quick filters'),
			'click': function(ev) { ev.preventDefault(); self.filterMenu(); } }, [ icon('filter') ]);
		el.filterMenu = E('div', { 'class': 'vt-fmenu', 'role': 'menu', 'aria-label': _('Quick filters'), 'hidden': 'hidden',
			'keydown': function(ev) { self.filterMenuKey(ev); } });
		/* Wi-Fi or wired clients, on a device that has both */
		el.kinds = E('div', { 'class': 'vt-kinds', 'data-vt-segments': '', 'role': 'group', 'aria-label': _('Kind of client'), 'hidden': 'hidden' });
		el.count = E('span', { 'class': 'vt-count vt-tn' });
		el.thead = E('thead');
		el.tbody = E('tbody');
		el.clientsEmpty = E('div', { 'class': 'vt-empty', 'hidden': 'hidden' });
		this.rowMap = new Map();
		this.rowHandle = new Map();
		el.clients = E('section', { 'class': 'vt-tile vt-clients', 'id': 'vt-clients', 'aria-label': _('Clients') }, [
			tileHead('users', _('Clients'), [ el.kinds, el.count ]),
			E('div', { 'class': 'vt-toolbar' }, [
				E('div', { 'class': 'vt-filter-wrap' }, [
					E('label', { 'class': 'vt-filter' }, [ icon('search'), el.filterTag, el.filter, E('kbd', { 'class': 'vt-key-hint' }, [ 'F' ]), el.filterClear, el.filterBtn ]),
					el.filterMenu
				])
			]),
			E('div', { 'class': 'vt-table-wrap' }, [ E('table', { 'class': 'vt-ctable' }, [ el.thead, el.tbody ]) ]),
			el.clientsEmpty
		]);
		document.addEventListener('click', function(ev) {
			if (!el.filterMenu.hidden && !el.filterMenu.contains(ev.target) && !el.filterBtn.contains(ev.target)) self.filterMenu(false);
		});
		return el.clients;
	},

	/* open (true), close (false) or toggle the quick filter menu */
	filterMenu: function(open) {
		var el = this.el;
		if (open == null) open = el.filterMenu.hidden;
		el.filterMenu.hidden = !open;
		el.filterBtn.setAttribute('aria-expanded', String(!!open));
		if (open) {
			var on = el.filterMenu.querySelector('[aria-checked="true"]') || el.filterMenu.querySelector('button');
			if (on) on.focus();
		}
	},

	filterMenuKey: function(ev) {
		var items = Array.prototype.slice.call(this.el.filterMenu.querySelectorAll('button')), n = items.length, i = items.indexOf(document.activeElement);
		if (ev.key === 'Escape') { ev.preventDefault(); ev.stopPropagation(); this.filterMenu(false); this.el.filterBtn.focus(); }
		else if ((ev.key === 'ArrowDown' || ev.key === 'ArrowUp') && n) {
			ev.preventDefault();
			if (i < 0) i = ev.key === 'ArrowDown' ? n - 1 : 0;
			items[(i + (ev.key === 'ArrowDown' ? 1 : n - 1)) % n].focus();
		}
		else if ((ev.key === 'Home' || ev.key === 'End') && n) { ev.preventDefault(); items[ev.key === 'Home' ? 0 : n - 1].focus(); }
		else if (ev.key === 'Tab') this.filterMenu(false);
	},

	setFilter: function(v) {
		this.ui.filter = v;
		this.el.filter.value = v;
		this.pickClients();
	},

	/* the viewer changed what the Clients tile lists (filter, quick
	   filter, Wi-Fi or wired): its new height at once. The hold that
	   keeps the page still is for polls, not for a pick */
	pickClients: function() {
		if (this.held) delete this.held.clients;
		this.paintClients();
		this.scheduleLayout();
	},

	/* A branch has an interface identity. Aggregate cards use the exact
	   SSID, while the text box still searches across fields. */
	filterSsid: function(ssid, band, node, ap) {
		this.ui.scope = { ssid: ssid, band: band, node: node, ap: ap };
		this.showClients('ssid');
	},

	inScope: function(c) {
		var s = this.ui.scope;
		if (!s || c.gone || typeof c.port === 'string') return false;
		if (s.ap) return !!c.ap && c.ap.id === s.ap && c.ap.node === s.node;
		return s.node ? !c.ap && c.ssidId === s.node : c.ssid === s.ssid;
	},

	sortValue: function(c, key) {
		var r = typeof c.port === 'string' ? this.listRate(c) : this.st.staRates[c.mac];
		/* the list of both: a station's cells are read as a wired host's */
		if (this.ui.kind === 'all') {
			if (typeof c.port !== 'string') {
				if (key === 'link') return c.tx && c.tx.rate || -1;
				if (key === 'net') return (c.ssid + ' ' + c.band).toLowerCase();
				if (key === 'seen') return c.connected == null ? Infinity : c.connected;
			}
			else if (key === 'link') return c.shared || !c.speed ? -1 : c.speed.mbps * 1000;
		}
		switch (key) {
		case 'name': return String(c.name).toLowerCase();
		case 'signal': return c.signal == null ? -999 : c.signal;
		case 'ssid': return (c.ssid + ' ' + c.band).toLowerCase();
		case 'rate': return Math.max(c.tx && c.tx.rate || 0, c.rx && c.rx.rate || 0);
		case 'exp': return c.exp ? c.exp.score : -1;
		case 'time': return c.connected || 0;
		case 'link': return c.shared || !c.speed ? -1 : c.speed.mbps;
		case 'net': return ((c.network || c.bridge || '') + ' ' + (c.vlan == null ? '' : c.vlan)).toLowerCase();
		case 'seen': return c.seen == null ? Infinity : c.seen;
		default: return r ? r.rx + r.tx : -1;
		}
	},

	/* the network a client is on, for the list's groups (#178), as the
	   model gives it: a wired host's (else its bridge's) with its VLAN, as
	   its row shows them; a station's SSID's; for a paired access point's
	   clients and a station on a VLAN's interface (#164), the model's
	   guess from their address (groupNet), which only the groups use:
	   their rows show no network, as before. Without any, not known. key
	   orders the groups: the networks, then the rest */
	groupOf: function(c) {
		var wired = typeof c.port === 'string', net = (wired ? c.network || c.bridge : c.network) || c.groupNet, vlan = wired && c.vlan != null ? c.vlan : null;
		if (!net) return { key: '1', label: _('Network not known'), net: null, vlan: null };
		return { key: '0' + String(net).toLowerCase() + '\u0000' + (vlan == null ? '' : ('000' + vlan).slice(-4)), label: net, net: net, vlan: vlan };
	},

	/* a group's heading row: the network, its VLAN, the address this
	   device has on it and how many of the list are there */
	groupRow: function(key, g, n, wired, width) {
		this.rowHandle = this.rowHandle || new Map();
		var tr = this.rowMap.get(key), h = this.rowHandle.get(key);
		var net = g.net ? (this.m.networks || []).filter(function(x) { return x.name === g.net; })[0] : null;
		if (!tr || !h) {
			var name = E('span', { 'class': 'vt-group-name' });
			var count = E('span', { 'class': 'vt-group-n vt-tn' });
			var head = E('span', { 'class': 'vt-group-head' }, [ name, count ]);
			var th = E('th', { 'colspan': String(width), 'scope': 'colgroup' }, [ head ]);
			if (!tr) {
				tr = E('tr', { 'class': 'vt-group' }, [ th ]);
				this.rowMap.set(key, tr);
			} else dom.content(tr, [ th ]);
			h = { tr: tr, th: th, head: head, name: name, count: count, metaSig: null };
			this.rowHandle.set(key, h);
		}
		var col = String(width);
		if (h.th.getAttribute('colspan') !== col) h.th.setAttribute('colspan', col);
		txt(h.name, g.label);
		var addr = net && net.ipv4 ? net.ipv4 : '';
		var metaSig = (g.vlan != null ? String(g.vlan) : '') + '\u0000' + addr;
		if (h.metaSig !== metaSig) {
			h.metaSig = metaSig;
			var kids = [ h.name ];
			if (g.vlan != null) kids.push(pill(_('VLAN %d').format(g.vlan), 'muted'));
			if (addr) kids.push(E('span', { 'class': 'vt-group-addr vt-mono vt-sens' }, [ addr ]));
			kids.push(h.count);
			dom.content(h.head, kids);
		}
		txt(h.count, wired ? (n === 1 ? _('1 device') : _('%d devices').format(n)) : (n === 1 ? _('1 client') : _('%d clients').format(n)));
		return tr;
	},

	/* a client (Wi-Fi station or wired host, which has a port) in the
	   list as filtered */
	matches: function(c) {
		var chip = this.ui.chip, q = String(this.ui.filter || '').trim().toLowerCase(), hay;
		if (chip === 'ssid' && !this.inScope(c)) return false;
		if (typeof c.port === 'string') {
			if (/^port:/.test(chip) && c.port !== chip.slice(5)) return false;
			/* here: what this device lists, a host behind an access point too */
			if (chip === 'here' && c.ap) return false;
			if (/^ap:/.test(chip) && !this.behindAp(c, chip.slice(3))) return false;
			hay = [ c.name, c.macLabel, c.mac, c.vendor, c.port, (this.portName(c.port) || {}).name, c.network, c.nameSourceLabel ].concat(this.apWords(c));
		}
		else {
			if (chip === 'weak' && !this.isWeak(c)) return false;
			if (chip === 'new' && !c.isNew) return false;
			if (chip === 'active' && !(this.st.staRates[c.mac] && this.st.staRates[c.mac].rx + this.st.staRates[c.mac].tx > 8000)) return false;
			if (/^band:/.test(chip) && c.band !== chip.slice(5)) return false;
			if (chip === 'here' && c.ap) return false;
			if (/^ap:/.test(chip) && !(c.ap && c.ap.id === chip.slice(3))) return false;
			hay = [ c.name, c.macLabel, c.mac, c.ssid, c.bandLabel, c.gen, c.vendor, c.wps, c.nameSourceLabel, c.network ].concat(this.apWords(c));
		}
		if (!q) return true;
		var mixed = this.ui.kind === 'all' && chip !== 'offline';
		hay = hay.concat(c.ips || []).join(' ').toLowerCase();
		/* an address typed without its colons, or as 00-00-5e or 0000.5e53: found by the digits alone */
		var digits = String(c.mac || '').toLowerCase().replace(/[^0-9a-f]/g, '');
		/* "vlan 3", as a wired host's row says it: that VLAN's, and what is called that; not every row with a "vlan" and a 3 in it */
		var vlan = /^vlan(?:[\s_-]+)?(\d+)$/.exec(q);
		if (vlan) return c.vlan === +vlan[1] || (hay.match(/vlan(?:[\s_-]+)?\d+/g) || []).some(function(w) { return +w.replace(/\D+/g, '') === +vlan[1]; });
		return q.split(/\s+/).every(function(w) {
			/* In All a whole kind word takes precedence over names such as wifi-bridge. */
			if (mixed && w === 'wired') return typeof c.port === 'string';
			if (mixed && (w === 'wifi' || w === 'wi-fi')) return typeof c.port !== 'string';
			if (hay.indexOf(w) >= 0) return true;
			var d = w.replace(/[:.-]/g, '');
			return d.length >= 4 && /^[0-9a-f]+$/.test(d) && digits.indexOf(d) >= 0;
		});
	},

	/* a wired host a paired access point reports: added from its report,
	   or one this device hears behind it */
	behindAp: function(c, id) {
		return !!((c.ap && c.ap.id === id) || (c.behind && c.behind.id === id));
	},

	/* the access point's name and address, for the search */
	apWords: function(c) {
		var a = c.ap || c.behind;
		return a ? [ a.name, a.addr ].filter(Boolean) : [];
	},

	/* the quick filters of the list shown: [ id, label, count, warn ] */
	filterDefs: function() {
		var self = this, m = this.m, st = this.st, out;
		/* the named devices in neither list: a filter only while there are any */
		var off = (m.offline || []).length;
		if (this.ui.kind === 'all') {
			out = [ [ 'all', _('All'), m.clients.length + (m.wiredHosts || []).length ] ];
			if (off) out.push([ 'offline', _('Offline'), off ]);
			return out;
		}
		if (this.ui.kind === 'wired') {
			var hosts = m.wiredHosts, ports = [];
			out = [ [ 'all', _('All'), hosts.length ] ];
			/* a host behind a paired access point is on no port here */
			hosts.forEach(function(h) { if (!h.ap && ports.indexOf(h.port) < 0) ports.push(h.port); });
			/* a named port's chip goes by its name (config port) */
			if (ports.length > 1) ports.sort().forEach(function(p) { out.push([ 'port:' + p, (self.portName(p) || { name: p }).name, hosts.filter(function(h) { return h.port === p; }).length ]); });
			var via = this.aps().map(function(a) { return [ 'ap:' + a.id, _('Via %s').format(a.name), hosts.filter(function(h) { return self.behindAp(h, a.id); }).length, false, true ]; })
				.filter(function(d) { return d[2] > 0; });
			if (via.length) out = out.concat([ [ 'here', _('This device'), hosts.filter(function(h) { return !h.ap; }).length ] ], via);
			if (off) out.push([ 'offline', _('Offline'), off ]);
			return out;
		}
		var bands = [];
		out = [ [ 'all', _('All'), m.clients.length ] ];
		m.clients.forEach(function(c) { if (c.band && bands.indexOf(c.band) < 0) bands.push(c.band); });
		bands.sort().forEach(function(b) { out.push([ 'band:' + b, wifi.bandLabel(b), m.clients.filter(function(c) { return c.band === b; }).length ]); });
		/* where the stations are: this device or a paired access point */
		var aps = this.aps().map(function(a) { return [ 'ap:' + a.id, _('Via %s').format(a.name), m.clients.filter(function(c) { return c.ap && c.ap.id === a.id; }).length, false, true ]; })
			.filter(function(d) { return d[2] > 0; });
		if (aps.length) out = out.concat([ [ 'here', _('This device'), m.clients.filter(function(c) { return !c.ap; }).length ] ], aps);
		out.push([ 'active', _('Active'), m.clients.filter(function(c) { var r = st.staRates[c.mac]; return r && r.rx + r.tx > 8000; }).length ]);
		out.push([ 'weak', _('Weak signal'), m.clients.filter(function(c) { return self.isWeak(c); }).length, true ]);
		out.push([ 'new', _('New', 'vantage'), m.clients.filter(function(c) { return c.isNew; }).length ]);
		if (off) out.push([ 'offline', _('Offline'), off ]);
		return out;
	},

	/* the quick filter menu, its button and the tag of the one in force */
	paintFilters: function(defs) {
		var self = this, el = this.el, ui = this.ui;
		var on = defs.filter(function(d) { return d[0] === ui.chip; })[0];
		el.filterBtn.hidden = defs.length < 2;
		if (el.filterBtn.hidden && !el.filterMenu.hidden) this.filterMenu(false);
		el.filterTag.hidden = !on || on[0] === 'all';
		el.filterBtn.classList.toggle('vt-filter-btn-on', !el.filterTag.hidden);
		var tag = el.filterTag.hidden ? '' : on[1];
		if (this.tagSig !== tag) {
			this.tagSig = tag;
			dom.content(el.filterTag, tag ? [ E('span', { 'class': on[4] ? 'vt-sens' : '' }, [ tag ]), icon('close') ] : []);
			el.filterTag.setAttribute('aria-label', tag ? _('Remove filter: %s').format(tag) : '');
		}
		/* new counts, and a name given to a port or an access point
		   meanwhile, go into the open menu in place: rebuilding it would
		   take the focus away */
		var ids = defs.map(function(d) { return d[0]; }).concat(ui.chip).join('\n'), items = el.filterMenu.children;
		if (this.filterIds === ids) {
			defs.forEach(function(d, i) {
				if (!items[i]) return;
				txt(items[i].querySelector('.vt-fmenu-label'), d[1]);
				txt(items[i].querySelector('.vt-fmenu-n'), d[2]);
				items[i].classList.toggle('vt-fmenu-warn', !!(d[3] && d[2]));
			});
			return;
		}
		this.filterIds = ids;
		dom.content(el.filterMenu, defs.map(function(d) {
			var sel = ui.chip === d[0];
			return E('button', { 'type': 'button', 'role': 'menuitemradio', 'aria-checked': String(sel), 'class': 'vt-fmenu-item' + (d[3] && d[2] ? ' vt-fmenu-warn' : ''),
				'click': function() { ui.chip = d[0]; self.filterMenu(false); self.pickClients(); el.filterBtn.focus(); } }, [
				E('span', { 'class': 'vt-fmenu-check', 'aria-hidden': 'true' }, [ sel ? icon('check') : '' ]),
				E('span', { 'class': 'vt-fmenu-label' + (d[4] ? ' vt-sens' : '') }, [ d[1] ]),
				E('span', { 'class': 'vt-fmenu-n vt-tn' }, [ String(d[2]) ])
			]);
		}));
	},

	/* a header's click: its column, or the other way round on a second
	   one. Only this list's pick is written: the other one's may be newer
	   in the store, from another tab. */
	setSort: function(key) {
		var so = this.ui.sorts[this.ui.kind], all = readSorts();
		if (so.key === key) so.dir = -so.dir;
		else { so.key = key; so.dir = (key === 'name' || key === 'ssid' || key === 'net' || key === 'seen') ? 1 : -1; }
		if (this.ui.kind === 'all') all.all = { key: so.key, dir: so.dir };
		else if (this.ui.kind === 'wired') all.wired = { key: so.key, dir: so.dir };
		else all.wifi = { key: so.key, dir: so.dir };
		writeSorts(all);
		this.paintClients();
	},

	paintClients: function() {
		if (this.hiddenClients) return;
		var self = this, m = this.m, st = this.st, el = this.el, ui = this.ui;

		/* Wi-Fi or wired: the switch shows where there are both; a device
		   without radios lists its wired hosts only */
		/* a device without radios still lists a paired access point's
		   stations */
		var hosts = m.wiredHosts || [], wifiList = !m.wired || m.clients.length > 0, both = !!(hosts.length && wifiList);
		var apId = /^ap:/.test(ui.chip) ? ui.chip.slice(3) : ui.chip === 'ssid' && ui.scope && ui.scope.ap;
		var ap = apId && this.aps().filter(function(a) { return a.id === apId; })[0];
		var scoped = ui.chip === 'ssid' && ui.scope;
		if (!both && !scoped && !apId) ui.kind = wifiList ? 'wifi' : 'wired';
		var defs = this.filterDefs();
		if (scoped) {
			var label = [ scoped.ssid || _('(hidden)'), scoped.band ? wifi.bandLabel(scoped.band) : '', ap ? ap.name : '' ].filter(Boolean).join(' · ');
			defs.push([ 'ssid', label, m.clients.filter(function(c) { return self.inScope(c); }).length, false, true ]);
		}
		else if (apId && !defs.some(function(d) { return d[0] === ui.chip; }))
			defs.push([ ui.chip, ap ? _('Via %s').format(ap.name) : _('Access point'), 0, false, !!ap ]);
		if (!defs.some(function(d) { return d[0] === ui.chip; })) ui.chip = 'all';
		/* Offline: the named devices that are in neither list, a list of
		   its own (no Wi-Fi or wired count has them); a click on Wi-Fi or
		   Wired goes back to that list */
		var off = ui.chip === 'offline';
		/* All: stations and wired hosts in one list, each row in its own
		   kind's cells, under the five columns the two share */
		var mixed = !off && ui.kind === 'all';
		var wired = !off && ui.kind === 'wired', all = off ? m.offline : mixed ? m.clients.concat(hosts) : wired ? hosts : m.clients;
		el.kinds.hidden = !both;
		var kindSig = both ? [ off ? 'offline' : ui.kind, m.clients.length, hosts.length ].join(' ') : '';
		if (this.kindSig !== kindSig) {
			this.kindSig = kindSig;
			dom.content(el.kinds, !both ? [] : [ [ 'all', _('All'), m.clients.length + hosts.length ], [ 'wifi', _('Wi-Fi'), m.clients.length ], [ 'wired', _('Wired'), hosts.length ] ].map(function(k) {
				var on = !off && ui.kind === k[0];
				return E('button', { 'type': 'button', 'class': 'vt-kind' + (on ? ' vt-kind-on' : ''), 'aria-pressed': String(on),
					'click': function() { if (ui.kind !== k[0] || ui.chip === 'offline') { ui.kind = k[0]; ui.chip = 'all'; self.pickClients(); } } }, [
					E('span', {}, [ k[1] ]), E('span', { 'class': 'vt-kind-n vt-tn' }, [ String(k[2]) ])
				]);
			}));
		}
		var hint = ui.kind === 'all' ? _('Filter by name, address, SSID, port…') : ui.kind === 'wired' ? _('Filter by name, address, port…') : _('Filter by name, address, SSID…');
		if (el.filter.getAttribute('placeholder') !== hint) el.filter.setAttribute('placeholder', hint);

		this.paintFilters(defs);
		el.filterClear.hidden = !ui.filter;

		/* header with sort buttons; wired hosts have a link and when the
		   bridge last heard from them instead of radio figures */
		var cols = off ? [ [ 'name', _('Device') ], [ 'net', _('Last address') ], [ 'seen', _('Last seen') ] ]
			: mixed ? [ [ 'name', _('Device') ], [ 'link', _('Link', 'vantage') ], [ 'net', _('Network') ], [ 'live', _('Live') ],
			[ 'seen', _('Seen', 'vantage'), _('A station: how long it has been connected. A wired device: when it was last heard.') ] ]
			: wired ? [ [ 'name', _('Device') ], [ 'link', _('Link', 'vantage') ], [ 'net', _('Network') ], [ 'live', _('Live') ],
			[ 'seen', _('Last heard'), _('A device leaves this list about five minutes after it was last heard') ] ]
			: [ [ 'name', _('Device') ], [ 'signal', _('Signal') ], [ 'ssid', _('Network') ], [ 'rate', _('Link rate') ], [ 'live', _('Live') ], [ 'exp', _('Experience') ], [ 'time', _('Online', 'vantage') ] ];
		var so = ui.sorts[ui.kind];
		/* the offline list is by name, always: its headers are labels */
		if (off) so = { key: 'name', dir: 1 };
		var headSig = off ? 'offline' : ui.kind + ' ' + so.key + ' ' + so.dir;
		if (this.headSig !== headSig) dom.content(el.thead, [ E('tr', {}, cols.map(function(c) {
			if (off) return E('th', { 'class': 'vt-th-' + c[0], 'scope': 'col' }, [ E('span', { 'class': 'vt-label' }, [ c[1] ]) ]);
			var on = so.key === c[0];
			var btn = E('button', { 'type': 'button', 'class': 'vt-sort' + (on ? ' vt-sort-on' : ''), 'click': function() { self.setSort(c[0]); } }, [ E('span', {}, [ c[1] ]), E('span', { 'class': 'vt-sort-ind', 'aria-hidden': 'true' }, [ on ? (so.dir > 0 ? '↑' : '↓') : '' ]) ]);
			if (c[2]) btn.setAttribute('title', c[2]);
			return E('th', { 'class': 'vt-th-' + c[0], 'scope': 'col', 'aria-sort': on ? (so.dir > 0 ? 'ascending' : 'descending') : 'none' }, [ btn ]);
		})) ]);
		this.headSig = headSig;

		var list = all.filter(L.bind(this.matches, this));
		var gone = !wired && !mixed && (ui.chip === 'all' || ui.chip === 'new') ? st.gone.map(function(g) { return Object.assign({}, g.client, { gone: true, goneAt: g.at }); }).filter(function(c) {
			return !ui.filter || self.matches(Object.assign({}, c, { isNew: false }));
		}) : [];
		if (ui.chip === 'new') gone = [];
		/* sorted by its Network column, a list that holds clients of two
		   networks or more is grouped (#178): a heading a network, the
		   networks in the order picked, the clients of each by name (those
		   that left last among them); one network shows no heading */
		var groups = null;
		if (!off && so.key === (wired || mixed ? 'net' : 'ssid') && all.length) {
			groups = new Map();
			all.concat(gone).forEach(function(c) { groups.set(c, self.groupOf(c)); });
			var first = groups.get(all[0]).key;
			if (all.every(function(c) { return groups.get(c).key === first; })) groups = null;
		}
		function order(a, b) {
			if (groups) {
				var ga = groups.get(a).key, gb = groups.get(b).key;
				if (ga !== gb) return ga < gb ? -so.dir : so.dir;
				if (!a.gone !== !b.gone) return a.gone ? 1 : -1;
			}
			var va = self.sortValue(a, so.key), vb = self.sortValue(b, so.key);
			if (so.key === 'exp' && (va == null) !== (vb == null)) return va == null ? 1 : -1;
			if (va < vb) return -so.dir;
			if (va > vb) return so.dir;
			if (groups) {
				var na = self.sortValue(a, 'name'), nb = self.sortValue(b, 'name');
				if (na !== nb) return na < nb ? -1 : 1;
			}
			return a.mac < b.mac ? -1 : 1;
		}
		var rows = groups ? list.concat(gone).sort(order) : list.sort(order).concat(gone);
		var counts = Object.create(null);
		if (groups) list.forEach(function(c) { var k = groups.get(c).key; counts[k] = (counts[k] || 0) + 1; });

		var maxRate = 0;
		all.forEach(function(c) { var r = wired || (mixed && typeof c.port === 'string') ? self.listRate(c) : st.staRates[c.mac]; if (r && r.rx + r.tx > maxRate) maxRate = r.rx + r.tx; });

		var keep = new Set(), at = 0, under = null, added = false;
		this.rowHandle = this.rowHandle || new Map();
		rows.forEach(function(c) {
			var g = groups ? groups.get(c) : null;
			var rowWired = wired || (mixed && typeof c.port === 'string');
			if (g && g.key !== under) {
				under = g.key;
				var gk = 'group:' + (mixed ? 'all:' : wired ? 'wired:' : '') + g.key, head = self.groupRow(gk, g, counts[g.key] || 0, wired || mixed, cols.length);
				keep.add(gk);
				if (el.tbody.children[at] !== head) el.tbody.insertBefore(head, el.tbody.children[at] || null);
				at++;
			}
			var key = (off ? 'offline:' : mixed ? 'all:' + (rowWired ? 'wired:' : '') : wired ? 'wired:' : '') + (c.gone ? 'gone:' : '') + c.mac;
			keep.add(key);
			var tr = self.rowMap.get(key), h = self.rowHandle.get(key);
			if (!tr || !h) {
				if (!tr) {
					tr = E('tr', { 'class': 'vt-row vt-row-enter', 'tabindex': '0' });
					tr.addEventListener('click', function() { self.openDrawer('client', tr.getAttribute('data-mac')); });
					tr.addEventListener('keydown', function(ev) { if (ev.key === 'Enter' || ev.key === ' ') { ev.preventDefault(); self.openDrawer('client', tr.getAttribute('data-mac')); } });
					self.rowMap.set(key, tr);
					added = true;
				}
				h = off ? self.makeOfflineRow() : rowWired ? self.makeWiredRow() : self.makeClientRow(!!c.gone);
				/* a station among wired hosts: the cells of the columns they share */
				var cells = mixed && !rowWired ? [ h.tds[0], h.tds[3], h.tds[2], h.tds[4], h.tds[6] ] : h.tds;
				/* the cards (app.css) show these two, which the Wi-Fi list's cards do not */
				if (mixed && !rowWired) { h.rateTd.classList.add('vt-td-all', 'vt-td-link'); h.timeTd.classList.add('vt-td-all'); }
				dom.content(tr, []);
				cells.forEach(function(td) { tr.appendChild(td); });
				self.rowHandle.set(key, h);
			}
			if (tr.getAttribute('data-mac') !== c.mac) tr.setAttribute('data-mac', c.mac);
			tr.classList.toggle('vt-row-gone', !!c.gone);
			tr.classList.toggle('vt-row-off', off);
			tr.classList.toggle('vt-row-sel', !!(ui.drawer && ui.drawer.kind === 'client' && ui.drawer.id === c.mac));
			var aria = _('Open details of %s').format(c.name);
			if (tr.getAttribute('aria-label') !== aria) tr.setAttribute('aria-label', aria);
			/* each keyed row keeps its cells and mutates only changed values
			   in place; rows already in order stay where they are */
			if (off) self.updateOfflineRow(h, c);
			else if (rowWired) self.updateWiredRow(h, c, maxRate);
			else self.updateClientRow(h, c, maxRate);
			if (el.tbody.children[at] !== tr) el.tbody.insertBefore(tr, el.tbody.children[at] || null);
			at++;
		});
		this.rowMap.forEach(function(tr, key) {
			if (keep.has(key)) return;
			if (tr.parentNode) tr.parentNode.removeChild(tr);
			self.rowMap.delete(key);
			self.rowHandle.delete(key);
		});
		if (added) window.setTimeout(function() { self.rowMap.forEach(function(tr) { tr.classList.remove('vt-row-enter'); }); }, 600);

		var total = all.length;
		txt(el.count, list.length !== total ? _('%d of %d').format(list.length, total)
			: wired || mixed || off ? (total === 1 ? _('1 device') : _('%d devices').format(total))
			: (total === 1 ? _('1 connected') : _('%d connected').format(total)));
		el.count.hidden = both && !off && list.length === total;

		el.clientsEmpty.hidden = list.length + gone.length > 0;
		if (!el.clientsEmpty.hidden) {
			var tabPartial = mixed ? m.wiredPartial || m.wifiMissing : wired ? m.wiredPartial : m.wifiMissing;
			dom.content(el.clientsEmpty, apId && (!ap || ap.state !== 'ok') ? [
				icon('info'), E('p', { 'class': 'vt-empty-title' }, [ _('No current report from this access point') ]),
				E('button', { 'type': 'button', 'class': 'vt-btn', 'click': function() { ui.chip = 'all'; self.setFilter(''); } }, [ _('Show all clients') ])
			] : !total && tabPartial && !(wired && this.lastRaw && this.lastRaw.fdbCrowded) ? [
				icon('info'), E('p', { 'class': 'vt-empty-title' }, [ _('Client list incomplete') ])
			] : total || scoped || apId ? [
				icon('search'), E('p', { 'class': 'vt-empty-title' }, [ ui.filter ? _('No clients match “%s”').format(fmt.safeText(ui.filter, 40)) : _('No clients in this view') ]),
				E('button', { 'type': 'button', 'class': 'vt-btn', 'click': function() { ui.chip = 'all'; self.setFilter(''); } }, [ _('Show all clients') ])
			] : wired && this.lastRaw && this.lastRaw.fdbCrowded ? [
				icon('router'), E('p', { 'class': 'vt-empty-title' }, [ _('Too many devices to list') ]),
				E('p', {}, [ _('The bridges have learned so many addresses that listing them here would strain this device.') ])
			] : wired ? [
				icon('router'), E('p', { 'class': 'vt-empty-title' }, [ _('No wired devices heard') ]),
				E('p', {}, [ _('Devices on the Ethernet ports appear here once they send traffic; quiet ones leave the list after about five minutes.') ])
			] : [
				icon('wifi'), E('p', { 'class': 'vt-empty-title' }, [ _('No clients connected') ]),
				E('p', {}, [ _('Stations appear here as soon as they associate with one of the SSIDs.') ])
			]);
		}
	},

	/* the device cell of a client row: avatar, name, where the name comes
	   from, tags and the address. A name made up from the address
	   ("Private device 53:0F") says where it comes from itself, and
	   drops the octets when the second line is the MAC */
	makeWho: function() {
		var av = E('span', { 'class': 'vt-av' });
		var label = E('div', { 'class': 'vt-who-label vt-sens' });
		var id = E('span', { 'class': 'vt-mono vt-who-id vt-sens' });
		var sub = E('div', { 'class': 'vt-who-sub' }, [ id ]);
		var td = E('td', { 'class': 'vt-td-name', 'data-title': _('Device') }, [
			E('div', { 'class': 'vt-who' }, [
				av,
				E('div', { 'class': 'vt-who-text' }, [ label, sub ])
			])
		]);
		return { td: td, av: av, label: label, sub: sub, id: id, icon: null, hue: null, gone: null, subSig: null };
	},

	updateWho: function(h, c, tagSpecs) {
		var gone = !!(c.gone || c.offline), ic = c.icon || 'device', hue = hueOf(c.mac).toFixed(0);
		if (h.gone !== gone) { h.gone = gone; h.av.classList.toggle('vt-av-gone', gone); }
		if (h.hue !== hue) { h.hue = hue; h.av.style.setProperty('--vt-h', hue); }
		if (h.icon !== ic) { h.icon = ic; dom.content(h.av, [ icon(ic) ]); }
		var made = madeName(c), label = made && c.secondary === c.macLabel ? c.plainName : c.name;
		txt(h.label, label);
		setTitle(h.label, label);
		var srcTitle = made ? '' : _('Name from: %s').format(this.sourceText(c));
		var subSig = made ? '0' : '1\u0000' + c.nameSource + '\u0000' + srcTitle + '\u0000' + c.nameSourceLabel;
		var raw = false, i;
		for (i = 0; i < tagSpecs.length; i++) {
			var t = tagSpecs[i];
			if (Array.isArray(t)) subSig += '\u0001' + t[0] + '\u0000' + (t[1] || '') + '\u0000' + (t[2] || '') + '\u0000' + (t[3] ? '1' : '0');
			else raw = true;
		}
		if (raw || h.subSig !== subSig) {
			h.subSig = raw ? null : subSig;
			var kids = made ? [] : [ E('span', { 'class': 'vt-src vt-src-' + c.nameSource, 'title': srcTitle }, [ c.nameSourceLabel ]) ];
			for (i = 0; i < tagSpecs.length; i++) {
				var s = tagSpecs[i];
				kids.push(Array.isArray(s) ? (s[3] ? apPill(s[0], s[2]) : pill(s[0], s[1], s[2])) : s);
			}
			kids.push(h.id);
			dom.content(h.sub, kids);
		}
		txt(h.id, c.secondary);
	},

	whoCell: function(c, tags) {
		var h = this.makeWho();
		this.updateWho(h, c, tags || []);
		return h.td;
	},

	/* a wired host's row. Its link is its port's when it has the port to
	   itself; on a shared port (a switch or another access point behind
	   it) neither the speed nor the traffic is its own, unless a paired
	   access point it is behind has it alone on a port, or this router
	   counts it (luci-app-vantage-traffic; listRate) */
	makeWiredRow: function() {
		var who = this.makeWho();
		var linkVal = E('b');
		var linkSub = E('div', { 'class': 'vt-phy vt-phy-up vt-tn' });
		var linkTd = E('td', { 'class': 'vt-td-link', 'data-vt-tip': 'sens', 'data-title': _('Link', 'vantage') }, [
			E('div', { 'class': 'vt-phy vt-tn' }, [ linkVal ]),
			linkSub
		]);
		var netSsid = E('span', { 'class': 'vt-net-ssid' });
		var netTd = E('td', { 'class': 'vt-td-net', 'data-title': _('Network') }, [ E('div', { 'class': 'vt-net' }, [ netSsid ]) ]);
		var liveMuted = E('span', { 'class': 'vt-muted', 'title': _('Not counted per device on a shared port') }, [ fmt.DASH ]);
		/* no title (null: no attribute) on any other row */
		var liveTotal = E('span', { 'class': 'vt-tn vt-live-total', 'data-vt-tip': 'sens' });
		var liveBar = E('span', { 'class': 'vt-mini-fill' });
		var liveSplit = E('span', { 'class': 'vt-live-split vt-tn' });
		var liveCell = E('div', { 'class': 'vt-live-cell' }, [
			liveTotal,
			E('span', { 'class': 'vt-mini' }, [ liveBar ]),
			liveSplit
		]);
		var liveTd = E('td', { 'class': 'vt-td-live', 'data-title': _('Live') });
		/* a paired access point's host: not heard by this device's bridge */
		var seenTd = E('td', { 'class': 'vt-td-seen vt-tn', 'data-title': _('Last heard') });
		return {
			tds: [ who.td, linkTd, netTd, liveTd, seenTd ],
			who: who, linkTd: linkTd, linkVal: linkVal, linkSub: linkSub,
			netSsid: netSsid, liveTd: liveTd, liveMuted: liveMuted, liveCell: liveCell,
			liveTotal: liveTotal, liveBar: liveBar, liveSplit: liveSplit, liveMode: null,
			seenTd: seenTd
		};
	},

	updateWiredRow: function(h, c, maxRate) {
		var r = this.listRate(c), total = r ? r.rx + r.tx : 0;
		var theirs = this.theirs(c), ours = c.shared && !!r && !theirs;
		var tags = [];
		if (c.gateway) tags.push([ _('Gateway'), 'accent', _('The router this device sends its traffic to'), false ]);
		else if (c.ap) tags.push([ _('via %s').format(c.ap.name), 'muted', _('Wired to %s, port %s').format(c.ap.name, c.ap.port), true ]);
		else if (this.linePort(c.port)) tags.push([ _('Upstream'), 'muted', _('Reached through the uplink port %s, not connected to this device').format(c.port), false ]);
		/* heard here, and behind a paired access point: a note, nothing more */
		if (c.behind) tags.push([ _('behind %s').format(c.behind.name), 'muted', this.behindText(c.behind), true ]);
		/* a paired access point's own entry: its other addresses, left out of the list (#167) */
		if (c.own) tags.push([ fmt.N_(c.own.macs.length, '%s more address', '%s more addresses').format(fmt.count(c.own.macs.length)), 'muted', this.ownText(c.own), true ]);
		if (c.vlan != null) tags.push([ _('VLAN %d').format(c.vlan), 'muted', null, false ]);
		this.updateWho(h.who, c, tags);
		var speed = c.speed ? fmt.phyRate(c.speed.mbps * 1000) : fmt.DASH;
		if (c.ap) {
			setTitle(h.linkTd, _('Port %s of %s').format(c.ap.port, c.ap.name));
			setClass(h.linkVal, '');
			txt(h.linkVal, speed);
			setClass(h.linkSub, 'vt-phy vt-phy-up vt-phy-ap vt-tn vt-sens');
			txt(h.linkSub, c.ap.name + ' · ' + c.ap.port);
		} else {
			setTitle(h.linkTd, (c.shared ? (c.switch ? _('%s is shared by %d devices behind the switch').format(c.port, c.peers)
				: _('%s is shared by %d devices (a switch or another access point behind it); its %s link is not theirs').format(c.port, c.peers, speed)) : _('Port %s').format(c.port)) +
				(c.switch ? '\n' + switchNote(c.switch) : ''));
			setClass(h.linkVal, c.carrier === false ? 'vt-t-warn' : '');
			txt(h.linkVal, c.carrier === false ? _('down') : c.shared ? _('Shared port') : speed);
			setClass(h.linkSub, 'vt-phy vt-phy-up vt-tn');
			txt(h.linkSub, c.shared ? _('%s · %d devices').format(c.port, c.peers) : c.switchPort ? c.port + ' · ' + c.switchPort : c.port);
		}
		txt(h.netSsid, c.network || c.bridge || fmt.DASH);
		var muted = (c.shared || c.mixed) && !theirs && !ours, mode = muted ? 'muted' : 'cell';
		if (h.liveMode !== mode) {
			h.liveMode = mode;
			dom.content(h.liveTd, [ muted ? h.liveMuted : h.liveCell ]);
		}
		if (!muted) {
			setOptTitle(h.liveTotal, theirs ? _('Counted by %s on its port %s').format(theirs.name, theirs.port) : ours ? this.trafficEvery() : null);
			txt(h.liveTotal, r ? fmt.bits(total) : fmt.DASH);
			setW(h.liveBar, maxRate > 0 ? total / maxRate * 100 : 0);
			setTitle(h.liveSplit, r ? _('To device %s, from device %s').format(fmt.bits(r.tx), fmt.bits(r.rx)) : '');
			txt(h.liveSplit, r ? fmt.rates(r.tx, r.rx) : '');
		}
		txt(h.seenTd, c.ap ? fmt.DASH : c.seen == null ? _('static entry') : fmt.ago(c.seen * 1000));
	},

	wiredCells: function(c, maxRate) {
		var h = this.makeWiredRow();
		this.updateWiredRow(h, c, maxRate);
		return h.tds;
	},

	/* a named device that is not connected: its name, icon and MAC as its
	   alias has them; an address and when it was last listed only where
	   still known (a dash in the table, no line on a card: app.css) */
	makeOfflineRow: function() {
		var who = this.makeWho();
		var netVal = E('span', { 'class': 'vt-muted' });
		var netTd = E('td', { 'class': 'vt-td-net', 'data-title': _('Last address') }, [ netVal ]);
		var seenTd = E('td', { 'class': 'vt-td-seen vt-tn', 'data-title': _('Last seen') });
		return { tds: [ who.td, netTd, seenTd ], who: who, netTd: netTd, netVal: netVal, seenTd: seenTd };
	},

	updateOfflineRow: function(h, c) {
		this.updateWho(h.who, c, []);
		var hasIp = c.ips.length > 0, seen = c.lastSeen != null;
		setClass(h.netTd, 'vt-td-net' + (hasIp ? '' : ' vt-td-none'));
		setClass(h.netVal, hasIp ? 'vt-mono vt-sens' : 'vt-muted');
		txt(h.netVal, hasIp ? c.ips[0] : fmt.DASH);
		setClass(h.seenTd, 'vt-td-seen vt-tn' + (seen ? '' : ' vt-td-none'));
		txt(h.seenTd, seen ? fmt.ago(Date.now() - c.lastSeen) : fmt.DASH);
	},

	offlineCells: function(c) {
		var h = this.makeOfflineRow();
		this.updateOfflineRow(h, c);
		return h.tds;
	},

	/* where a host heard here sits behind a paired access point */
	behindText: function(b) {
		return _('Behind %s, its port %s').format(b.name, b.port);
	},

	/* nodes: as E() children, the name and the addresses covered by Hide details */
	ownText: function(o, nodes) {
		var s = _('%s reports these as addresses of its own too: %s'), v = [ o.name, o.macs.join(', ') ];
		return nodes ? kit.sensFmt(s, v.map(kit.sens)) : s.format(v[0], v[1]);
	},

	makeClientRow: function(gone) {
		var who = this.makeWho();
		var sigTd, sigWrap = null, sigSvg = null, sigBars = null, sigVal = null;
		if (gone) sigTd = E('td', { 'class': 'vt-td-signal', 'data-title': _('Signal') }, [ E('span', { 'class': 'vt-muted' }, [ fmt.DASH ]) ]);
		else {
			sigSvg = svgRoot('vt-sig vt-lvl-muted', '0 0 20 16');
			sigBars = [];
			for (var i = 0; i < 4; i++) {
				var rect = svgRect(1 + i * 5, 12 - i * 3.5, 3.4, 3 + i * 3.5, 1, 'vt-sig-off');
				sigSvg.appendChild(rect);
				sigBars.push(rect);
			}
			sigVal = E('span', { 'class': 'vt-tn' });
			sigWrap = E('span', { 'class': 'vt-signal' }, [ sigSvg, sigVal ]);
			sigTd = E('td', { 'class': 'vt-td-signal', 'data-title': _('Signal') }, [ sigWrap ]);
		}
		/* without a paired access point the cell is as it was: no node added */
		var netSsid = E('span', { 'class': 'vt-net-ssid vt-sens' });
		var netBand = E('span', { 'class': 'vt-band vt-band-x' });
		var netBadges = E('span', { 'class': 'vt-net-badges' }, [ netBand ]);
		var netGen = E('span', { 'class': 'vt-gen' });
		var netVia = E('div', { 'class': 'vt-net-via vt-muted vt-sens' });
		var netTd = E('td', { 'class': 'vt-td-net', 'data-title': _('Network') }, [
			E('div', { 'class': 'vt-net' }, [ netSsid, netBadges ])
		]);
		var phyVal = E('b');
		var phyUp = E('div', { 'class': 'vt-phy vt-phy-up vt-tn' });
		var rateTd = E('td', { 'class': 'vt-td-rate', 'data-title': _('Link rate') }, [
			E('div', { 'class': 'vt-phy vt-tn' }, [ icon('down', 'vt-ico-sm'), phyVal ]),
			phyUp
		]);
		var liveTotal = E('span', { 'class': 'vt-tn vt-live-total' });
		var liveBar = E('span', { 'class': 'vt-mini-fill' });
		var liveSplit = E('span', { 'class': 'vt-live-split vt-tn' });
		var liveTd = E('td', { 'class': 'vt-td-live', 'data-title': _('Live') }, [
			E('div', { 'class': 'vt-live-cell' }, [
				liveTotal,
				E('span', { 'class': 'vt-mini' }, [ liveBar ]),
				liveSplit
			])
		]);
		var expTd, expWrap = null, expScore = null, expGrade = null, expShort = null;
		if (gone) expTd = E('td', { 'class': 'vt-td-exp', 'data-title': _('Experience') }, [ E('span', { 'class': 'vt-muted' }, [ fmt.DASH ]) ]);
		else {
			expScore = E('span', { 'class': 'vt-score vt-score-muted vt-tn' });
			expGrade = E('b');
			expShort = E('span');
			expWrap = E('div', { 'class': 'vt-exp' }, [
				expScore,
				E('span', { 'class': 'vt-exp-text' }, [ expGrade, expShort ])
			]);
			expTd = E('td', { 'class': 'vt-td-exp', 'data-title': _('Experience') }, [ expWrap ]);
		}
		var timeTd = E('td', { 'class': 'vt-td-time vt-tn', 'data-title': _('Connected') });
		return {
			tds: [ who.td, sigTd, netTd, rateTd, liveTd, expTd, timeTd ],
			gone: !!gone, who: who,
			sigWrap: sigWrap, sigSvg: sigSvg, sigBars: sigBars, sigVal: sigVal,
			netTd: netTd, netSsid: netSsid, netBand: netBand, netBadges: netBadges,
			netGen: netGen, hasGen: false, netVia: netVia, hasVia: false,
			rateTd: rateTd, phyVal: phyVal, phyUp: phyUp,
			liveTotal: liveTotal, liveBar: liveBar, liveSplit: liveSplit,
			expWrap: expWrap, expScore: expScore, expGrade: expGrade, expShort: expShort,
			timeTd: timeTd
		};
	},

	updateClientRow: function(h, c, maxRate) {
		var r = c.gone ? null : this.st.staRates[c.mac], total = r ? r.rx + r.tx : 0;
		var tags = [];
		if (c.gone) tags.push([ _('Left %s').format(fmt.ago(Date.now() - c.goneAt)), 'muted', null, false ]);
		else if (c.isNew) tags.push([ _('New', 'vantage'), 'accent', _('Connected after you opened this page'), false ]);
		if (c.legacyOnRadio && !c.gone) tags.push([ c.gen === 'legacy' ? _('Legacy', 'vantage') : c.gen, 'warn',
			c.ap ? kit.observedLink(c) : _('Older Wi-Fi generation than the radio; uses more airtime'), false ]);
		if (c.peer) tags.push([ _('Mesh peer'), 'muted', _('Another node of this mesh, not a client'), false ]);
		this.updateWho(h.who, c, tags);
		if (!h.gone) {
			setTitle(h.sigWrap, c.level.word);
			setClass(h.sigSvg, 'vt-sig vt-lvl-' + c.level.level);
			for (var i = 0; i < 4; i++) setClass(h.sigBars[i], i < c.level.bars ? 'vt-sig-on' : 'vt-sig-off');
			txt(h.sigVal, fmt.dbm(c.signal));
		}
		txt(h.netSsid, c.ssid);
		setClass(h.netBand, 'vt-band vt-band-' + (c.band || 'x'));
		txt(h.netBand, wifi.bandLabel(c.band));
		var hasGen = !!c.gen;
		if (hasGen !== h.hasGen) {
			h.hasGen = hasGen;
			if (hasGen) h.netBadges.appendChild(h.netGen);
			else h.netBadges.removeChild(h.netGen);
		}
		if (hasGen) txt(h.netGen, c.gen);
		var hasVia = !!c.ap;
		if (hasVia !== h.hasVia) {
			h.hasVia = hasVia;
			if (hasVia) h.netTd.appendChild(h.netVia);
			else h.netTd.removeChild(h.netVia);
		}
		if (hasVia) {
			setTitle(h.netVia, c.ap.addr || '');
			txt(h.netVia, _('via %s').format(c.ap.name));
		}
		setTitle(h.rateTd, _('To device: %s').format(c.tx ? c.tx.label : fmt.DASH) + '\n' + _('From device: %s').format(c.rx ? c.rx.label : fmt.DASH));
		txt(h.phyVal, c.tx ? fmt.phyRate(c.tx.rate) : fmt.DASH);
		txt(h.phyUp, [ c.tx && c.tx.mhz ? _('%s MHz').format(c.tx.mhz) : null, c.tx && c.tx.std ? (c.tx.std === 'legacy' ? _('legacy') : c.tx.std) : null ].filter(Boolean).join(' · '));
		txt(h.liveTotal, r ? fmt.bits(total) : fmt.DASH);
		setW(h.liveBar, maxRate > 0 ? total / maxRate * 100 : 0);
		setTitle(h.liveSplit, r ? _('To device %s, from device %s').format(fmt.bits(r.tx), fmt.bits(r.rx)) : '');
		txt(h.liveSplit, r ? fmt.rates(r.tx, r.rx) : '');
		if (!h.gone) {
			var exp = c.exp || { score: 0, level: 'muted', grade: fmt.DASH, reason: '' };
			setTitle(h.expWrap, exp.reason);
			setClass(h.expScore, 'vt-score vt-score-' + exp.level + ' vt-tn');
			h.expScore.hidden = exp.score == null;
			txt(h.expScore, exp.score == null ? '' : String(exp.score));
			txt(h.expGrade, exp.grade);
			txt(h.expShort, exp.short || exp.reason);
		}
		txt(h.timeTd, c.gone ? fmt.DASH : fmt.duration(c.connected));
	},

	clientCells: function(c, maxRate) {
		var h = this.makeClientRow(!!c.gone);
		this.updateClientRow(h, c, maxRate);
		return h.tds;
	}
};

return baseclass.extend({
	methods: METHODS
});
