'use strict';
'require baseclass';
'require dom';
'require vantage.series as series';
'require vantage.layout as layout';
'require vantage.backdrop as backdrop';
'require vantage.kit as kit';

/* Collapsible sections, responsive tile grid packing and Customize mode
   (drag-and-drop reordering, resizing, visibility and view preferences). */

var PATH_FORMS = kit.PATH_FORMS;
var icon = kit.icon;
var txt = kit.txt;
var unitPx = kit.unitPx;
var lowPower = kit.lowPower;
var vantageTheme = kit.vantageTheme;
var lookAttr = kit.lookAttr;
var lookSaves = kit.lookSaves;
var readUnsaved = kit.readUnsaved;
var writeUnsaved = kit.writeUnsaved;
var offerView = kit.offerView;
var writeFolds = kit.writeFolds;
var writeLayouts = kit.writeLayouts;
var writeChartStyle = kit.writeChartStyle;
var writePathForm = kit.writePathForm;
var encodeProviders = kit.encodeProviders;
var writeProviders = kit.writeProviders;
var writeBackdrop = kit.writeBackdrop;

var METHODS = {
	/* ------------------------------------------------------------ folds */

	foldButton: function(key, label) {
		var self = this;
		var btn = E('button', { 'type': 'button', 'class': 'vt-fold-btn', 'aria-expanded': 'true', 'aria-label': label, 'title': label,
			'click': function() { self.toggleFold(key); } }, [ icon('chevron') ]);
		this.foldBtns[key] = btn;
		return btn;
	},

	foldable: function(key, el) {
		this.foldEls[key] = el;
		el.classList.add('vt-fold');
		this.applyFold(key);
		return el;
	},

	applyFold: function(key) {
		var folded = !!this.folds[key], el = this.foldEls[key], btn = this.foldBtns[key];
		if (el) el.classList.toggle('vt-folded', folded);
		if (btn) btn.setAttribute('aria-expanded', String(!folded));
	},

	toggleFold: function(key) {
		this.folds[key] = !this.folds[key];
		writeFolds(this.folds);
		this.applyFold(key);
		if (this.held) delete this.held[key];
		if (key === 'hero' && !this.wireRo) this.scheduleWires();
		if (key === 'chart' && !this.folds.chart) { if (!this.chartAxis) this.paintChart(); this.fitAxis(); }
		if (key === 'talk') this.fitTalkers();
	},

	/* ----------------------------------------------------------- layout */

	/* the tiles in a fixed set; vantage.layout decides order and size */
	buildTiles: function() {
		var self = this;
		this.tiles = {
			hero: this.buildHero(), chart: this.buildChart(), radios: this.buildRadios(), clients: this.buildClients(),
			ports: this.buildPorts(),
			upnp: this.buildUpnp(),
			sys: this.buildSystem(), talk: this.buildTalkers(), ssids: this.buildSsids(), wg: this.buildWireguard()
		};
		this.tileNames = {
			hero: _('Network path'), chart: _('Throughput', 'vantage'), radios: _('Radios'), clients: _('Clients'),
			ports: _('Ports'),
			upnp: _('UPnP'),
			sys: _('System'), talk: _('Top talkers', 'vantage'), ssids: _('Wireless networks', 'vantage'), wg: _('WireGuard')
		};
		/* and one for each provider this login may ask (buildProvided) */
		this.tileList = layout.TILES.concat(this.buildProvided());
		this.ov = {};
		this.el.ghost = E('div', { 'class': 'vt-drop-ghost', 'aria-hidden': 'true' });
		return [ this.el.ghost ].concat(this.tileList.map(function(id) {
			var t = self.tiles[id];
			t.classList.add('vt-cell');
			t.appendChild(self.buildOverlay(id));
			return t;
		}));
	},

	/* the stored layout for this screen class, or the default; wg: with
	   the WireGuard tile (a tunnel was seen); ports: with the Ports tile
	   (two ports were); extra: with these provider tiles; upnp: with the
	   UPnP tile (LuCI's UPnP status answered) */
	layoutFor: function(tier, wired, wg, ports, extra, upnp) {
		var k = layout.key(tier, wired);
		return layout.normalize(this.layouts[k] || null, tier, wired, wg, ports, extra, upnp);
	},

	scheduleLayout: function() {
		if (this.layoutRaf || !this.el || !this.el.grid) return;
		var self = this;
		this.layoutRaf = window.requestAnimationFrame(function() { self.layoutRaf = null; self.doLayout(); });
	},

	/* measure the shown tiles at their widths, pack them, place them;
	   widths and columns come from CSS (--c, --w, --cols), only the
	   vertical positions from here */
	doLayout: function() {
		var self = this, grid = this.el.grid, tiles = this.tiles;
		var width = grid.clientWidth;
		if (!width || !this.m) return;
		var tier = layout.tier(width / unitPx()), cols = layout.cols(tier), wired = !!this.m.wired, wg = !!this.m.wg, ports = !!this.m.portsTile, extra = this.m.extra, upnp = !!this.m.upnp;
		var list = this.drag ? this.drag.list : this.layoutFor(tier, wired, wg, ports, extra, upnp);
		/* --vt-gap in pixels: the grid's own row-gap is it, computed (app.css) */
		var gap = parseFloat(window.getComputedStyle(grid).rowGap);
		if (!(gap >= 0)) gap = 16 * unitPx();
		var shown = list.filter(function(e) { return !e.hide || (e.id === 'clients' && self.revealClients); });
		var on = Object.create(null);
		shown.forEach(function(e) { on[e.id] = true; });

		/* keep what the viewer is reading in place when tiles above change */
		var sc = document.scrollingElement || document.documentElement, anchor = null, before = 0;
		if (sc.scrollTop > 0 && !this.drag) {
			for (var i = 0; i < shown.length && !anchor; i++) {
				var r0 = tiles[shown[i].id].getBoundingClientRect();
				if (r0.height && r0.bottom > 0) { anchor = tiles[shown[i].id]; before = r0.top; }
			}
		}

		grid.style.setProperty('--cols', cols.toFixed(0));
		Object.keys(tiles).forEach(function(id) { tiles[id].classList.toggle('vt-cell-off', !on[id]); });
		shown.forEach(function(e) {
			var t = tiles[e.id];
			t.style.setProperty('--c', Math.min(e.c, cols - 1).toFixed(0));
			t.style.setProperty('--w', Math.min(e.w, cols).toFixed(0));
			t.style.minHeight = '';
		});
		/* Paint the latest sample before measuring a revealed tile. */
		var clientsBack = this.hiddenClients && on.clients, chartBack = this.hiddenChart && on.chart;
		this.hiddenClients = !on.clients;
		this.hiddenChart = !on.chart;
		if (clientsBack) this.paintClients();
		if (chartBack) this.paintChart();
		/* arranging: each tile's content starts below its handle bar */
		if (this.editing) {
			var bars = shown.map(function(e) { return self.ov[e.id].bar.offsetHeight; });
			shown.forEach(function(e, k) { tiles[e.id].style.setProperty('--vt-ovh', bars[k].toFixed(0) + 'px'); });
		}
		/* live content changes hold a tile's height for a while; a new
		   width or an edit shows true sizes at once */
		if (this.heldWidth !== width || this.drag) { this.held = Object.create(null); this.heldWidth = width; }
		var held = this.held, now = Date.now();
		var items = shown.map(function(e) {
			var nat = tiles[e.id].getBoundingClientRect().height;
			held[e.id] = layout.settle(held[e.id], nat, now);
			return { id: e.id, c: e.c, w: e.w, h: held[e.id].h, nat: nat };
		});
		var p = layout.pack(items, cols, gap);
		items.forEach(function(it) {
			var r = p.rects[it.id], t = tiles[it.id];
			if (r.h > it.nat + 0.5) t.style.minHeight = r.h.toFixed(1) + 'px';
			t.classList.toggle('vt-held', it.h > it.nat + 0.5);
			t.style.setProperty('--y', r.top.toFixed(1) + 'px');
		});
		grid.style.height = p.height.toFixed(1) + 'px';
		/* polls no longer lay out, so the end of a hold needs its own wake-up */
		var wait = layout.nextRelease(held, now);
		if (this.holdTimer) { window.clearTimeout(this.holdTimer); this.holdTimer = null; }
		if (wait != null) this.holdTimer = window.setTimeout(function() { self.holdTimer = null; self.scheduleLayout(); }, wait + 50);
		var g = this.drag && p.rects[this.drag.id], ghost = this.el.ghost;
		ghost.classList.toggle('vt-on', !!g);
		if (g) {
			ghost.style.setProperty('--c', g.c.toFixed(0));
			ghost.style.setProperty('--w', g.w.toFixed(0));
			ghost.style.setProperty('--y', g.top.toFixed(1) + 'px');
			ghost.style.height = g.h.toFixed(1) + 'px';
		}
		this.lay = { tier: tier, cols: cols, wired: wired, wg: wg, ports: ports, extra: extra, upnp: upnp, list: list, rects: p.rects, gap: gap, width: width };

		/* reading and tab order follow the layout; not while dragging,
		   moving the dragged tile would end the drag */
		if (!this.drag) {
			var want = shown.map(function(e) { return tiles[e.id]; });
			var have = Array.prototype.filter.call(grid.children, function(c) { return c.classList.contains('vt-cell') && !c.classList.contains('vt-cell-off'); });
			if (want.some(function(t, k) { return have[k] !== t; })) {
				var focus = document.activeElement;
				want.forEach(function(t) { grid.appendChild(t); });
				if (focus && focus !== document.activeElement && grid.contains(focus)) focus.focus();
			}
		}
		if (anchor) {
			var d = anchor.getBoundingClientRect().top - before;
			if (Math.abs(d) > 0.5) sc.scrollTop += d;
		}
		grid.classList.remove('vt-grid-wait');
		/* measured before fitTalkers writes */
		if (this.axisRaf) { window.cancelAnimationFrame(this.axisRaf); this.axisRaf = null; }
		this.fitAxis();
		if (this.talkRaf) { window.cancelAnimationFrame(this.talkRaf); this.talkRaf = null; }
		this.fitTalkers();
		if (this.editing) this.paintEdit();
	},

	setLayout: function(list) {
		var l = this.lay;
		if (!l) return;
		var k = layout.key(l.tier, l.wired);
		if (layout.same(list, layout.defaults(l.tier, l.wired, l.wg, l.ports, l.extra, l.upnp))) this.clearLayout(k);
		else this.layouts[k] = layout.compact(this.keepAbsent(list, this.layouts[k]));
		writeLayouts(this.layouts);
		this.viewChanged(layout.option(k));
		this.held = Object.create(null);
		this.doLayout();
	},

	/* A tile that does not exist right now (no tunnel is reported, a
	   provider not answering or not installed) is in no list being
	   arranged. Where the stored layout has it, it keeps its entry,
	   hidden or not, after the tile it followed there, so that it is
	   where it was put once it is back. Provider tiles only while the
	   list has room: layout.EXTRA_MAX in all, those shown now first, so
	   a stored layout stays within the twelve tiles the theme keeps */
	keepAbsent: function(list, stored) {
		var out = list.slice(), prev = null;
		var room = layout.EXTRA_MAX - list.filter(function(e) { return layout.isExtra(e.id); }).length;
		(Array.isArray(stored) ? stored : []).forEach(function(e) {
			var at = -1, i;
			if (!e || !(layout.TILES.indexOf(e.id) >= 0 || layout.isExtra(e.id))) return;
			if (layout.isExtra(e.id) && layout.indexOf(out, e.id) < 0 && room-- <= 0) return;
			for (i = 0; i < out.length; i++) {
				if (out[i].id === e.id) { prev = e.id; return; }
				if (out[i].id === prev) at = i;
			}
			out.splice(at + 1, 0, e);
			prev = e.id;
		});
		return out;
	},

	/* back to the default. The router's layout would come back on reload
	   (for a login that can't save, or before Done), so this browser keeps
	   an empty one of its own, which normalize reads as the default. */
	clearLayout: function(k) {
		if (k in layout.decode(lookAttr('data-vt-look-layout'))) this.layouts[k] = [];
		else delete this.layouts[k];
	},

	editTile: function(id, fn, say) {
		var l = this.lay;
		if (!l) return;
		var next = fn(l.list);
		if (layout.same(next, l.list)) return;
		this.setLayout(next);
		if (say) this.announce(say);
	},

	announce: function(text) {
		var s = this.el.editSay;
		dom.content(s, []);
		window.setTimeout(function() { txt(s, text); }, 30);
	},

	/* leave: close without saving (Esc or the Customize button after a
	   failed save; Done tries again) */
	setEditing: function(on, leave) {
		if (!on && this.editing && !leave && this.saveView()) return;
		this.revealClients = false;
		this.editing = !!on;
		this.el.root.classList.toggle('vt-editing', this.editing);
		this.el.layoutBtn.setAttribute('aria-pressed', String(this.editing));
		this.el.editBar.hidden = !this.editing;
		/* the handle bars change the tiles' heights both ways: true sizes
		   at once, nothing held from the other mode */
		this.held = Object.create(null);
		this.doLayout();
		if (this.editing) {
			this.viewFailed = false;
			this.editNote(lookAttr('data-vt-look-save') === 'relogin' ? _('Log in again to save this for every browser.') : '');
			this.el.editDone.focus();
		}
		else this.el.layoutBtn.focus();
	},

	editNote: function(text) {
		this.el.editNote.hidden = !text;
		txt(this.el.editNote, text);
	},

	/* The options shown here, or the browser's latest copy across tabs. */
	viewValues: function(stored) {
		var layouts = stored ? kit.readLayouts() : this.layouts;
		var pick = stored ? kit.readProviders() : this.tilePick;
		var out = { chart: stored ? kit.readChartStyle() : this.chartStyle, path: stored ? kit.readPathForm() : this.pathForm };
		if (pick) out.providers = encodeProviders(pick);
		[ 'wide', 'mid', 'narrow' ].forEach(function(tier) {
			[ false, true ].forEach(function(wired) {
				var k = layout.key(tier, wired);
				out[layout.option(k)] = layouts[k] && layouts[k].length ? layout.encode(layouts[k]) : 'default';
			});
		});
		return out;
	},

	/* this option changed under Customize, for a login that may save it */
	viewChanged: function(opt) {
		if (!lookSaves()) return;
		var list = readUnsaved();
		if (list.indexOf(opt) < 0) writeUnsaved(list.concat(opt));
	},

	/* The pending list is shared. Only send or clear an option while this
	   tab still shows the pending value, including after a reload. */
	pendingView: function() {
		var keys = readUnsaved(), out = {};
		if (!keys.length || !lookSaves()) return out;
		var now = this.viewValues(), stored = this.viewValues(true);
		keys.forEach(function(k) {
			if (now[k] != null && now[k] === stored[k]) out[k] = now[k];
		});
		return out;
	},

	/* Done: what changed goes to the theme in one write. True while that
	   runs: Customize closes when it is saved, and stays open with a note
	   if it was not, so the pick can be saved again. */
	saveView: function() {
		if (this.viewSaving) return true;
		var self = this, out = this.pendingView();
		if (!Object.keys(out).length) return false;
		this.viewSaving = offerView(out, function(ok) {
			self.viewSaving = false;
			self.viewFailed = !ok;
			if (!ok) { self.editNote(_('Could not save this for every browser. Try again.')); return; }
			/* anything changed since it was sent goes out on this close */
			var then = self.pendingView();
			writeUnsaved(readUnsaved().filter(function(k) { return out[k] == null || then[k] !== out[k]; }));
			self.setEditing(false);
		});
		return this.viewSaving;
	},

	/* the throughput chart style, picked under Customize */
	buildChartPick: function() {
		var self = this, names = {
			'overlay': _('Overlaid'),
			'log': _('Overlaid, log scale'),
			'mirror': _('Mirrored'),
			'mirror-split': _('Mirrored, scale per direction'),
			'lanes': _('Separate lanes')
		};
		var pick = E('select', { 'class': 'vt-select', 'id': 'vt-chart-style', 'change': function(ev) { self.setChartStyle(ev.target.value); } },
			series.CHART_STYLES.map(function(k) { return E('option', { 'value': k }, [ names[k] ]); }));
		pick.value = this.chartStyle;
		return E('div', { 'class': 'vt-edit-field' }, [ E('label', { 'for': 'vt-chart-style' }, [ _('Throughput chart') ]), pick ]);
	},

	/* the network path's form, picked beside the chart style */
	buildPathPick: function() {
		var self = this, names = {
			'full': _('Full', 'vantage'),
			'compact': _('Compact, one line each')
		};
		var pick = E('select', { 'class': 'vt-select', 'id': 'vt-path-form', 'change': function(ev) { self.setPathForm(ev.target.value); } },
			PATH_FORMS.map(function(k) { return E('option', { 'value': k }, [ names[k] ]); }));
		pick.value = this.pathForm;
		return E('div', { 'class': 'vt-edit-field' }, [ E('label', { 'for': 'vt-path-form' }, [ _('Network path') ]), pick ]);
	},

	/* The providers' rows under Customize (#308): every one this login may
	   ask, and those picked that it cannot (not installed, or not granted
	   to it), which keep their place until someone clears them here. */
	providerRows: function() {
		var self = this, all = this.tileAll, pick = this.tilePick || this.tileIds || [];
		if (!all) return [];
		return all.concat(pick.filter(function(id) { return all.indexOf(id) < 0; })).sort().map(function(id) {
			var state = self.tileState && self.tileState[id];
			var there = all.indexOf(id) >= 0 && !(state && state.off);
			return { id: id, on: pick.indexOf(id) >= 0, text: there ? self.tileName(id) : _('%s (not available)').format(id) };
		});
	},

	/* made again only when a row comes, goes or is renamed: the box in
	   use keeps the focus */
	paintProviders: function() {
		var self = this, box = this.el.editProviders, rows = this.providerRows();
		if (!box) return;
		var key = JSON.stringify(rows.map(function(r) { return [ r.id, r.text ]; }));
		if (box.vtKey !== key) {
			var had = document.activeElement, focus = null;
			Object.keys(this.providerBoxes || {}).forEach(function(id) { if (self.providerBoxes[id] === had) focus = id; });
			this.providerBoxes = Object.create(null);
			dom.content(box, !rows.length ? [] : [
				E('legend', {}, [ _('Tiles from other packages') ]),
				E('span', { 'class': 'vt-hint' }, [ _('Up to %d at once').format(layout.EXTRA_MAX) ])
			].concat(rows.map(function(r) {
				var c = self.providerBoxes[r.id] = E('input', { 'type': 'checkbox', 'change': function(ev) { self.pickProvider(r.id, ev.target.checked); } });
				return E('label', { 'class': 'vt-edit-provider' }, [ c, E('span', {}, [ r.text ]) ]);
			})));
			box.vtKey = key;
			if (focus != null) (this.providerBoxes[focus] || this.el.editDone).focus();
		}
		box.hidden = !rows.length;
		var full = rows.filter(function(r) { return r.on; }).length >= layout.EXTRA_MAX;
		rows.forEach(function(r) {
			var c = self.providerBoxes[r.id];
			c.checked = r.on;
			c.disabled = full && !r.on;
		});
	},

	/* One provider in or out. The rest of the pick stands, with the ids
	   this login cannot ask. A new one is asked at once, and its tile
	   comes with its answer. */
	pickProvider: function(id, on) {
		var self = this, pick = (this.tilePick || this.tileIds || []).filter(function(x) { return x !== id; });
		if (on && pick.length >= layout.EXTRA_MAX) { this.paintProviders(); return; }
		var name = this.tileName(id);
		this.tilePick = on ? pick.concat(id).sort() : pick;
		writeProviders(this.tilePick);
		this.viewChanged('providers');
		if (!on) {
			this.tileIds = (this.tileIds || []).filter(function(x) { return x !== id; });
			this.showProviders(this.tileAnswers());
			this.announce(_('%s hidden').format(name));
			return;
		}
		this.paintProviders();
		this.askTiles().then(function(answers) {
			self.showProviders(answers);
			if (self.tilePick.indexOf(id) < 0) return;
			var state = self.tileState && self.tileState[id];
			if (!answers[id] || (state && state.off)) self.announce(_('%s (not available)').format(id));
			else if (self.tileHidden(id)) self.announce(_('%s hidden').format(self.tileName(id)));
			else if (state && state.answered) self.announce(_('%s shown').format(self.tileName(id)));
		});
	},

	showProviders: function(answers) {
		if (this.lastRaw) this.lastRaw.provided = answers;
		this.rerender();
		this.doLayout();
	},

	/* the network path's backdrop, picked under Customize; under the
	   Vantage theme it is in Appearance instead (menu-vantage.js) */
	buildBackdropPick: function() {
		if (vantageTheme()) return '';
		var self = this, names = { 'grid': _('Grid'), 'stars': _('Starfield'), 'none': _('None') };
		var pick = E('select', { 'class': 'vt-select', 'id': 'vt-backdrop-style', 'change': function(ev) { self.setBackdrop(ev.target.value); } },
			backdrop.STYLES.map(function(k) { return E('option', { 'value': k }, [ names[k] ]); }));
		pick.value = this.backdropStyle;
		this.backdropPick = pick;
		return E('div', { 'class': 'vt-edit-field' }, [ E('label', { 'for': 'vt-backdrop-style' }, [ _('Network path background') ]), pick ]);
	},

	/* picked here (Customize): saved, and shown */
	setBackdrop: function(v) {
		if (backdrop.STYLES.indexOf(v) < 0 || v === this.backdropStyle) return;
		writeBackdrop(v);
		this.showBackdrop(v);
	},

	/* picked elsewhere (the theme's Appearance, another tab): shown only,
	   never saved back */
	showBackdrop: function(v) {
		if (backdrop.STYLES.indexOf(v) < 0 || v === this.backdropStyle) return;
		this.backdropStyle = v;
		if (this.backdrop) { this.backdrop.style(lowPower() ? 'none' : v); this.kickMotion(); }
		if (this.backdropPick && this.backdropPick.value !== v) this.backdropPick.value = v;
	},

	setChartStyle: function(v) {
		if (series.CHART_STYLES.indexOf(v) < 0 || v === this.chartStyle) return;
		this.chartStyle = v;
		writeChartStyle(v);
		this.viewChanged('chart');
		this.chartHide();
		this.paintChart();
	},

	/* the path built again in the other form; its tile takes its new
	   height at once, not after the 30 s a shrinking tile is held */
	setPathForm: function(v) {
		if (PATH_FORMS.indexOf(v) < 0 || v === this.pathForm) return;
		this.pathForm = v;
		writePathForm(v);
		this.viewChanged('path');
		if (this.held) delete this.held.hero;
		if (this.m && this.hero) this.paintHero();
		if (!this.wireRo) this.scheduleWires();
	},

	buildEditBar: function() {
		var self = this, el = this.el;
		el.editHint = E('span', { 'class': 'vt-hint' });
		el.editNote = E('span', { 'class': 'vt-edit-note', 'role': 'status', 'hidden': 'hidden' });
		el.editHidden = E('div', { 'class': 'vt-edit-hidden' });
		el.editSay = E('span', { 'class': 'vt-sr', 'role': 'status', 'aria-live': 'polite' });
		el.editBar = E('div', { 'class': 'vt-editbar', 'role': 'region', 'aria-label': _('Customize the dashboard'), 'hidden': 'hidden' }, [
			E('div', { 'class': 'vt-editbar-text' }, [ E('strong', {}, [ _('Customize the dashboard') ]), el.editHint, el.editNote ]),
			el.editHidden,
			el.editProviders = E('fieldset', { 'class': 'vt-edit-providers', 'hidden': 'hidden' }),
			E('div', { 'class': 'vt-edit-picks' }, [ this.buildChartPick(), this.buildPathPick(), this.buildBackdropPick() ]),
			E('div', { 'class': 'vt-editbar-actions' }, [
				E('button', { 'type': 'button', 'class': 'vt-btn', 'click': function() {
					var l = self.lay;
					if (!l) return;
					self.clearLayout(layout.key(l.tier, l.wired));
					writeLayouts(self.layouts);
					self.viewChanged(layout.option(layout.key(l.tier, l.wired)));
					self.held = Object.create(null);
					self.doLayout();
					self.announce(_('Layout reset'));
				} }, [ _('Reset') ]),
				el.editDone = E('button', { 'type': 'button', 'class': 'vt-btn vt-btn-primary', 'click': function() { self.setEditing(false); } }, [ _('Done', 'vantage') ])
			]),
			el.editSay
		]);
		return el.editBar;
	},

	/* the controls laid over a tile while arranging */
	buildOverlay: function(id) {
		var self = this, name = this.tileNames[id], o = {};
		function btn(cls, ic, label, fn) {
			return E('button', { 'type': 'button', 'class': 'vt-ov-btn ' + cls, 'aria-label': label, 'title': label, 'click': fn }, [ icon(ic) ]);
		}
		o.grip = E('button', { 'type': 'button', 'class': 'vt-ov-grip', 'aria-label': _('Move %s: drag, or use the arrow keys').format(name), 'title': _('Drag to move') }, [ icon('grip') ]);
		o.grip.addEventListener('pointerdown', function(ev) { self.dragStart(id, ev); });
		o.grip.addEventListener('keydown', function(ev) {
			var k = ev.key, act = k === 'ArrowLeft' ? o.left : k === 'ArrowRight' ? o.right : k === 'ArrowUp' ? o.up : k === 'ArrowDown' ? o.down : null;
			if (!act) return;
			ev.preventDefault();
			if (!act.disabled) act.click();
		});
		o.left = btn('vt-ov-col vt-ov-lr', 'left', _('Move %s left').format(name), function() {
			self.editTile(id, function(l) { return layout.shift(l, id, -1, self.lay.tier); }, _('%s moved left').format(name));
		});
		o.right = btn('vt-ov-col vt-ov-lr vt-ov-flip', 'left', _('Move %s right').format(name), function() {
			self.editTile(id, function(l) { return layout.shift(l, id, 1, self.lay.tier); }, _('%s moved right').format(name));
		});
		o.up = btn('', 'up', _('Move %s up').format(name), function() {
			self.editTile(id, function(l) { return layout.move(l, id, -1); }, _('%s moved up').format(name));
		});
		o.down = btn('', 'down', _('Move %s down').format(name), function() {
			self.editTile(id, function(l) { return layout.move(l, id, 1); }, _('%s moved down').format(name));
		});
		o.narrow = btn('vt-ov-col', 'minus', _('Make %s narrower').format(name), function() {
			self.editTile(id, function(l) { return layout.resize(l, id, -1, self.lay.tier); }, _('%s is narrower').format(name));
		});
		o.wide = btn('vt-ov-col', 'plus', _('Make %s wider').format(name), function() {
			self.editTile(id, function(l) { return layout.resize(l, id, 1, self.lay.tier); }, _('%s is wider').format(name));
		});
		o.size = E('span', { 'class': 'vt-ov-size vt-ov-col vt-tn' });
		o.hide = btn('vt-ov-hide', 'hide', _('Hide %s').format(name), function() {
			self.editTile(id, function(l) { return layout.setHidden(l, id, true); }, _('%s hidden').format(name));
			self.el.editDone.focus();
		});
		o.root = E('div', { 'class': 'vt-ov vt-fold-keep', 'role': 'group', 'aria-label': name }, [
			o.bar = E('div', { 'class': 'vt-ov-bar' }, [
				o.grip,
				E('span', { 'class': 'vt-ov-name' }, [ name ]),
				E('span', { 'class': 'vt-ov-btns' }, [ o.up, o.down, o.left, o.right, o.narrow, o.size, o.wide, o.hide ])
			])
		]);
		this.ov[id] = o;
		return o.root;
	},

	/* button states, sizes and the hidden-tile list for the current layout */
	paintEdit: function() {
		var self = this, l = this.lay;
		if (!l) return;
		var shown = l.list.filter(function(e) { return !e.hide; });
		var every = lookSaves();
		txt(this.el.editHint, l.tier === 'wide' ? (every ? _('Drag a tile by its handle or use its buttons. Done saves it for wide screens in every browser.') : _('Drag a tile by its handle or use its buttons. Saved in this browser for wide screens.'))
			: l.tier === 'mid' ? (every ? _('Drag a tile by its handle or use its buttons. Done saves it for medium screens in every browser.') : _('Drag a tile by its handle or use its buttons. Saved in this browser for medium screens.'))
			: every ? _('Drag a tile by its handle or use its buttons. Done saves it for narrow screens in every browser.') : _('Drag a tile by its handle or use its buttons. Saved in this browser for narrow screens.'));
		this.el.root.classList.toggle('vt-edit-1col', l.cols === 1);
		this.paintProviders();
		shown.forEach(function(e, i) {
			var o = self.ov[e.id];
			o.up.disabled = i === 0;
			o.down.disabled = i === shown.length - 1;
			o.left.disabled = e.c <= 0;
			o.right.disabled = e.c + e.w >= l.cols;
			o.narrow.disabled = e.w <= layout.minW(e.id, l.tier);
			o.wide.disabled = e.w >= l.cols;
			o.hide.disabled = shown.length <= 1;
			txt(o.size, e.w + '/' + l.cols);
			o.size.setAttribute('title', _('%d of %d columns').format(e.w, l.cols));
		});
		var hidden = l.list.filter(function(e) { return e.hide; });
		dom.content(this.el.editHidden, hidden.length ? [ E('span', { 'class': 'vt-label' }, [ _('Hidden', 'vantage') ]) ].concat(hidden.map(function(e) {
			var name = self.tileNames[e.id];
			return E('button', { 'type': 'button', 'class': 'vt-fchip', 'title': _('Show %s').format(name), 'click': function() {
				self.editTile(e.id, function(list) { return layout.setHidden(list, e.id, false); }, _('%s shown').format(name));
			} }, [ icon('plus'), E('span', {}, [ name ]) ]);
		})) : []);
	},

	/* dragging by the handle: the tile follows the pointer, the others
	   make room where it would land */
	dragStart: function(id, ev) {
		if (ev.button !== 0 || !this.lay || this.drag) return;
		ev.preventDefault();
		var self = this, t = this.tiles[id], grip = this.ov[id].grip, tr = t.getBoundingClientRect();
		try { grip.setPointerCapture(ev.pointerId); } catch (e) {}
		this.drag = { id: id, list: layout.copy(this.lay.list), start: layout.copy(this.lay.list), gx: ev.clientX - tr.left, gy: ev.clientY - tr.top, x: ev.clientX, y: ev.clientY, raf: null };
		t.classList.add('vt-dragging');
		this.el.root.classList.add('vt-drag-on');
		function move(e) { self.drag.x = e.clientX; self.drag.y = e.clientY; self.dragMove(); }
		function end(e) {
			grip.removeEventListener('pointermove', move);
			grip.removeEventListener('pointerup', end);
			grip.removeEventListener('pointercancel', end);
			self.dragEnd(e.type === 'pointercancel');
		}
		grip.addEventListener('pointermove', move);
		grip.addEventListener('pointerup', end);
		grip.addEventListener('pointercancel', end);
		this.dragMove();
		this.dragScroll();
	},

	dragMove: function() {
		var d = this.drag, l = this.lay;
		if (!d || !l) return;
		var t = this.tiles[d.id], gr = this.el.grid.getBoundingClientRect();
		var x = d.x - gr.left - d.gx, y = d.y - gr.top - d.gy;
		t.style.left = x.toFixed(1) + 'px';
		t.style.top = y.toFixed(1) + 'px';

		var step = (l.width + l.gap) / l.cols, me = d.list[layout.indexOf(d.list, d.id)];
		var c = Math.max(0, Math.min(l.cols - me.w, Math.round(x / step)));
		var px = d.x - gr.left, py = d.y - gr.top, target = null, after = false;
		d.list.forEach(function(e) {
			var r = l.rects[e.id];
			if (e.hide || e.id === d.id || !r) return;
			var rx = r.c * step, rw = r.w * step - l.gap;
			if (px >= rx && px <= rx + rw && py >= r.top && py <= r.top + r.h) {
				target = e.id;
				after = py > r.top + r.h / 2;
			}
		});
		var next = layout.drop(d.list, d.id, c, target, after, l.tier);
		if (!layout.same(next, d.list)) { d.list = next; this.doLayout(); }
	},

	/* scroll while the pointer rests near the top or bottom edge */
	dragScroll: function() {
		var self = this, d = this.drag;
		if (!d) return;
		var edge = 64, v = d.y < edge ? -(edge - d.y) / 4 : d.y > window.innerHeight - edge ? (d.y - window.innerHeight + edge) / 4 : 0;
		if (v) { window.scrollBy(0, Math.round(v)); this.dragMove(); }
		d.raf = window.requestAnimationFrame(function() { self.dragScroll(); });
	},

	dragEnd: function(cancel) {
		var d = this.drag;
		if (!d) return;
		if (d.raf) window.cancelAnimationFrame(d.raf);
		var t = this.tiles[d.id];
		t.classList.remove('vt-dragging');
		this.el.root.classList.remove('vt-drag-on');
		t.style.left = '';
		t.style.top = '';
		var list = cancel ? d.start : d.list;
		this.drag = null;
		if (!layout.same(list, d.start)) {
			this.setLayout(list);
			this.announce(_('%s moved').format(this.tileNames[d.id]));
		}
		else this.doLayout();
	}
};

return baseclass.extend({
	methods: METHODS
});
