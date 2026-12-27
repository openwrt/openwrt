'use strict';
'require baseclass';
'require dom';
'require vantage.fmt as fmt';
'require vantage.series as series';
'require vantage.kit as kit';

/* Throughput small-multiples chart: shared time axis (built once per span and
   fitted on layout/unfold/font load), SVG curves and interactive crosshair. */

var POLL_S = kit.POLL_S;
var WINDOW_MS = kit.WINDOW_MS;
var icon = kit.icon;
var svgRoot = kit.svgRoot;
var svgPath = kit.svgPath;
var fadeFill = kit.fadeFill;
var dirKey = kit.dirKey;
var dirArrow = kit.dirArrow;
var pos = kit.pos;
var txt = kit.txt;
var lineKey = kit.lineKey;
var gapMs = kit.gapMs;
var rateUnit = kit.rateUnit;
var bitsLabel = kit.bitsLabel;
var spanAgo = kit.spanAgo;
var spanShort = kit.spanShort;

var METHODS = {
	/* ------------------------------------------------------------ chart */

	buildChart: function() {
		var self = this, el = this.el;
		el.chartSub = E('span', { 'class': 'vt-chart-sub vt-tn' });
		el.chartRows = E('div', { 'class': 'vt-mults' });
		el.chartCursor = E('div', { 'class': 'vt-cursor', 'hidden': 'hidden' });
		el.chartTip = E('div', { 'class': 'vt-tip', 'hidden': 'hidden' });
		el.chartOver = E('div', { 'class': 'vt-mult-over', 'aria-hidden': 'true' }, [ el.chartCursor, el.chartTip ]);
		el.chartX = E('div', { 'class': 'vt-mult-x', 'aria-hidden': 'true' });
		var plot = E('div', { 'class': 'vt-mult-wrap', 'tabindex': '0', 'role': 'group',
			'aria-label': _('Throughput per link; arrow keys read the values over time') }, [ el.chartRows, el.chartOver, el.chartX ]);
		plot.addEventListener('pointermove', function(ev) { self.chartPointer(ev); });
		plot.addEventListener('pointerleave', function() { if (!self.ui.hover || self.ui.hover.x != null) self.chartHide(); });
		plot.addEventListener('keydown', function(ev) { self.chartKey(ev); });
		plot.addEventListener('blur', function() { self.chartHide(); });
		el.plot = plot;
		el.chartLive = E('p', { 'class': 'vt-sr', 'aria-live': 'polite' });
		return this.foldable('chart', E('section', { 'class': 'vt-tile vt-chart', 'aria-label': _('Throughput', 'vantage') }, [
			E('header', { 'class': 'vt-tile-head' }, [
				E('h3', { 'class': 'vt-tile-title' }, [ icon('pulse'), E('span', {}, [ _('Throughput', 'vantage') ]), el.chartSub ]),
				E('div', { 'class': 'vt-tile-extra' }, [
					E('span', { 'class': 'vt-legend vt-dir-legend' }, [
						E('span', { 'class': 'vt-legend-item' }, [ dirKey('dn'), E('span', {}, [ _('Download') ]) ]),
						E('span', { 'class': 'vt-legend-item' }, [ dirKey('up'), E('span', {}, [ _('Upload') ]) ])
					]),
					this.foldButton('chart', _('Show or hide the throughput chart'))
				])
			]),
			plot,
			el.chartLive
		]));
	},

	/* one small multiple per link: the uplink, the other lines to the
	   internet, then each radio, each with
	   its own y scale (a busy uplink would flatten an idle radio), on a
	   shared time axis and crosshair. Download (towards the clients) and
	   upload each keep their direction's colour; how they share the plot
	   is the viewer's chart style (series.chartGeom). Columns of a
	   history point [ t, rx, tx ]: the uplink receives what clients
	   download, a radio sends it. */
	chartSeries: function() {
		var m = this.m;
		var list = [ { key: m.uplink ? lineKey(m.uplink) : 'uplink', label: m.uplink ? _('Uplink %s').format(m.uplink.dev) : _('Uplink', 'vantage'), dn: 1, up: 2 } ];
		this.extraLines().forEach(function(x) { list.push({ key: lineKey(x), label: _('Uplink %s').format(x.dev), dn: 1, up: 2 }); });
		m.radios.forEach(function(r) { list.push({ key: r.id, label: _('%s radio').format(r.bandLabel), dn: 2, up: 1 }); });
		return list;
	},

	paintChart: function() {
		if (this.hiddenChart) return;
		var el = this.el, net = this.st.hist.net, W = 600, H = 100, now = Date.now(), style = this.chartStyle;
		var list = this.chartSeries();
		/* sample times follow the device's clock (model.sampleClock) and
		   can run ahead of the browser's: the axis ends at the newest one */
		list.forEach(function(s) { var h = net[s.key]; if (h && h.length) now = Math.max(now, h[h.length - 1][0]); });

		/* always the full five minutes: while history collects, the lines
		   start part way across and the minute labels stay where they are
		   (a span that grew with the history moved them every poll, #71) */
		var dm = series.domain(list.map(function(s) { return net[s.key]; }), now, WINDOW_MS, WINDOW_MS);
		/* history keeps only samples newer than the window, so its oldest is
		   up to one poll short of five minutes: allow two polls, or the
		   subtitle flips to "collecting" with a full history */
		dm.full = dm.age >= WINDOW_MS - POLL_S * 2000;
		var ticks = [];
		for (var k = 1; k * 60000 < dm.span - 20000; k++) ticks.push(k);
		var rows = [], samples = 0;
		this.chartMeta = { t0: dm.t0, t1: dm.t1, rows: rows };

		dom.content(el.chartRows, list.map(function(s) {
			var d = (net[s.key] || []).filter(function(p) { return p[0] >= dm.t0 - POLL_S * 1000; });
			var sd = series.stats(d, s.dn, dm.t0), su = series.stats(d, s.up, dm.t0);
			var last = d.length ? d[d.length - 1] : null, fresh = !!(last && now - last[0] < POLL_S * 3000);
			var g = series.chartGeom(style, sd.peak, su.peak, rateUnit()), pk = fmt.rateParts(sd.peak, su.peak);
			samples = Math.max(samples, sd.n);

			var svg = svgRoot('vt-mult-svg', '0 0 ' + W + ' ' + H);
			svg.setAttribute('preserveAspectRatio', 'none');
			/* lines keep half a unit inside the box, or the edge ones get cut */
			var yAt = function(f) { return Math.max(0.5, Math.min(H - 0.5, f * H)).toFixed(1); };
			svg.appendChild(svgPath(g.grid.map(function(f) { return 'M0 ' + yAt(f) + 'H' + W; }).join(''), 'vt-chart-grid'));
			ticks.forEach(function(k) {
				var x = (1 - k * 60000 / dm.span) * W;
				svg.appendChild(svgPath('M' + x.toFixed(1) + ' 0V' + H, 'vt-chart-vgrid'));
			});
			var segD = series.trace(d, s.dn, dm.t0, dm.t1, W, H, gapMs(), g.dn.frac);
			var segU = series.trace(d, s.up, dm.t0, dm.t1, W, H, gapMs(), g.up.frac);
			[ [ segD, g.dn, '' ], [ segU, g.up, ' vt-dir-up' ] ].forEach(function(h) {
				var area = svgPath(series.curveArea(h[0], h[1].base * H), 'vt-series-area' + h[2]);
				area.setAttribute('fill', fadeFill(svg, h[1].flip, h[2].trim()));
				svg.appendChild(area);
				svg.appendChild(svgPath(series.curvePath(h[0]), 'vt-series-line' + h[2]));
			});
			svg.appendChild(svgPath(g.axis.map(function(f) { return 'M0 ' + yAt(f) + 'H' + W; }).join(''), 'vt-chart-mid'));

			function tailDot(segs, cls) {
				var tail = segs.length ? segs[segs.length - 1] : null, pt = tail && tail[tail.length - 1];
				return pt && fresh ? pos(E('span', { 'class': 'vt-sk-dot' + cls }), pt[0] / W * 100, pt[1] / H * 100) : '';
			}
			function scaleLabel(l) {
				var lab = E('span', { 'class': 'vt-mult-max vt-tn' + (l.below ? ' vt-mult-max-below' : '') },
					(l.dir ? [ dirArrow(l.dir), ' ' ] : []).concat([ bitsLabel(l.v) ]));
				lab.style.top = (l.at * 100).toFixed(1) + '%';
				return lab;
			}
			/* stretches without samples, so a gap reads as missing data */
			function gapBand(gp) {
				var b = E('span', { 'class': 'vt-mult-gap' }, gp[1] - gp[0] > .12 ? [ E('span', {}, [ _('no data', 'vantage') ]) ] : []);
				b.style.left = (gp[0] * 100).toFixed(2) + '%';
				b.style.width = ((gp[1] - gp[0]) * 100).toFixed(2) + '%';
				return b;
			}
			var dotD = E('span', { 'class': 'vt-mult-dot', 'hidden': 'hidden' }), dotU = E('span', { 'class': 'vt-mult-dot vt-dir-up', 'hidden': 'hidden' });
			rows.push({ s: s, d: d, g: g, dotD: dotD, dotU: dotU });
			return E('div', { 'class': 'vt-mult' }, [
				E('div', { 'class': 'vt-mult-head' }, [
					E('span', { 'class': 'vt-mult-name' }, [ s.label ]),
					E('span', { 'class': 'vt-mult-now', 'title': _('Download') }, [ dirKey('dn'),
						E('b', { 'class': 'vt-tn' }, [ dirArrow('dn'), ' ', fresh && sd.now != null ? fmt.bits(last[s.dn]) : fmt.DASH ]) ]),
					E('span', { 'class': 'vt-mult-now vt-mult-now-up', 'title': _('Upload') }, [ dirKey('up'),
						E('b', { 'class': 'vt-tn' }, [ dirArrow('up'), ' ', fresh && su.now != null ? fmt.bits(last[s.up]) : fmt.DASH ]) ]),
					E('span', { 'class': 'vt-mult-stats vt-tn' }, sd.n > 1 ? [
						/* each direction its own item, so they wrap in the narrow readout column */
						/* the shared unit on both, so a wrapped line keeps its own */
						E('span', {}, [ _('peak', 'vantage'), ' ', E('b', {}, [ dirArrow('dn'), ' ' + pk.dn ]), pk.unit ? ' ' + pk.unit : '' ]),
						E('span', {}, [ E('b', {}, [ dirArrow('up'), ' ' + pk.up ]), pk.unit ? ' ' + pk.unit : '' ])
					] : [ E('span', {}, [ _('measuring…') ]) ])
				]),
				E('div', { 'class': 'vt-mult-plot vt-chart-' + style }, [
					svg
				].concat(sd.n ? g.labels.map(scaleLabel) : [], series.gaps(d, dm.t0, dm.t1, gapMs()).map(gapBand), [
					sd.n < 2 ? E('span', { 'class': 'vt-sk-note' }, [ _('collecting…') ]) : '',
					tailDot(segD, ''),
					tailDot(segU, ' vt-dir-up'),
					dotD, dotU
				]))
			]);
		}));

		this.paintAxis(dm.span);

		var age = dm.age;
		txt(el.chartSub, dm.full ? _('last 5 min')
			: samples < 2 ? _('collecting · first samples') : _('collecting · %s of data').format(spanShort(age)));
		if (this.ui.hover) this.scheduleHover();
	},

	/* build the shared time axis once per span; fitAxis() measures it on
	   layout, unfold and font load so polls never read layout */
	paintAxis: function(span) {
		if (this.chartAxis && this.chartAxis.span === span) return;
		var ticks = [];
		for (var k = 1; k * 60000 < span - 20000; k++) ticks.push(k);
		/* minute ticks get a label unless it would collide with the ends */
		var x0 = E('span', { 'class': 'vt-mx vt-mx-0' }, [ spanAgo(span) ]), x1 = E('span', { 'class': 'vt-mx vt-mx-1' }, [ _('now', 'vantage') ]);
		var xs = ticks.filter(function(k) {
			var f = 1 - k * 60000 / span;
			return f > 0.2 && f < 0.85;
		}).map(function(k) {
			var l = E('span', { 'class': 'vt-mx vt-mx-t' + (k % 2 ? ' vt-mx-odd' : '') }, [ _('−%d min').format(k) ]);
			l.style.left = ((1 - k * 60000 / span) * 100).toFixed(2) + '%';
			return l;
		});
		dom.content(this.el.chartX, [ x0 ].concat(xs, [ x1 ]));
		this.chartAxis = { span: span, x0: x0, xs: xs, x1: x1 };
		if (this.lay) this.scheduleAxis();
	},

	scheduleAxis: function() {
		if (this.axisRaf || !this.chartAxis || !window.requestAnimationFrame) return;
		var self = this;
		this.axisRaf = window.requestAnimationFrame(function() { self.axisRaf = null; self.fitAxis(); });
	},

	fitAxis: function() {
		var a = this.chartAxis;
		if (!a || (this.folds && this.folds.chart)) return;
		this.fitTicks(a.x0, a.xs, a.x1);
	},

	scheduleHover: function() {
		if (this.hoverRaf || !this.ui.hover) return;
		if (!window.requestAnimationFrame) { this.chartShow(this.ui.hover); return; }
		var self = this;
		this.hoverRaf = window.requestAnimationFrame(function() {
			self.hoverRaf = null;
			if (self.ui.hover) self.chartShow(self.ui.hover);
		});
	},

	chartPointer: function(ev) {
		var r = this.el.chartOver.getBoundingClientRect();
		if (!this.chartMeta || !r.width || ev.clientX < r.left - 6) { this.chartHide(); return; }
		this.chartShow({ x: Math.max(0, Math.min(1, (ev.clientX - r.left) / r.width)) });
	},

	/* the longest series gives the sample times the crosshair snaps to */
	chartRef: function() {
		var ref = [];
		(this.chartMeta ? this.chartMeta.rows : []).forEach(function(r) { if (r.d.length > ref.length) ref = r.d; });
		return ref;
	},

	/* at: { x: 0..1 of the plot width } (pointer) or { t: sample time } (keys) */
	chartShow: function(at) {
		var meta = this.chartMeta, el = this.el;
		if (this.hoverRaf) { window.cancelAnimationFrame(this.hoverRaf); this.hoverRaf = null; }
		if (!meta) return;
		var ref = this.chartRef(), span = meta.t1 - meta.t0;
		var t = at.t != null ? at.t : meta.t0 + at.x * span;
		var i = series.nearest(ref, t);
		if (i < 0 || ref[i][0] < meta.t0 - 1000 || (at.x != null && Math.abs(ref[i][0] - t) > POLL_S * 2000)) { this.chartHide(); return; }
		var tp = ref[i][0], x = (tp - meta.t0) / span * 100;
		this.ui.hover = at.t != null ? { t: tp } : at;
		el.chartCursor.hidden = false;
		el.chartCursor.style.left = x.toFixed(2) + '%';
		var said = [];
		var tipRows = meta.rows.map(function(r) {
			var j = series.nearest(r.d, tp), p = (j >= 0 && Math.abs(r.d[j][0] - tp) < POLL_S * 1000) ? r.d[j] : null;
			var vd = p ? p[r.s.dn] : null, vu = p ? p[r.s.up] : null;
			r.dotD.hidden = vd == null;
			r.dotU.hidden = vu == null;
			if (vd != null) pos(r.dotD, x, r.g.dn.frac(vd) * 100);
			if (vu != null) pos(r.dotU, x, r.g.up.frac(vu) * 100);
			var bd = vd == null ? fmt.DASH : fmt.bits(vd), bu = vu == null ? fmt.DASH : fmt.bits(vu);
			said.push(r.s.label + ': ↓ ' + bd + ' ↑ ' + bu);
			return E('div', { 'class': 'vt-tip-link' }, [
				E('div', { 'class': 'vt-tip-label' }, [ r.s.label ]),
				E('div', { 'class': 'vt-tip-row' }, [ dirKey('dn'), E('span', {}, [ _('Download') ]), E('b', { 'class': 'vt-tn' }, [ bd ]) ]),
				E('div', { 'class': 'vt-tip-row' }, [ dirKey('up'), E('span', {}, [ _('Upload') ]), E('b', { 'class': 'vt-tn' }, [ bu ]) ])
			]);
		});
		dom.content(el.chartTip, [ E('div', { 'class': 'vt-tip-time vt-tn' }, [ new Date(tp).toLocaleTimeString(), E('span', {}, [ fmt.ago(Date.now() - tp) ]) ]) ].concat(tipRows));
		el.chartTip.hidden = false;
		/* beside the crosshair, on the side it fits; on a narrow chart it
		   may cover the readouts on the left but never leaves the tile */
		var ow = el.chartOver.clientWidth, tw = el.chartTip.offsetWidth, px = x / 100 * ow, gap = 12;
		var lx = px + gap + tw <= ow ? px + gap : px - gap - tw;
		lx = Math.max(-el.chartOver.offsetLeft, Math.min(ow - tw, lx));
		el.chartTip.style.left = lx.toFixed(0) + 'px';
		if (at.t != null) txt(el.chartLive, [ new Date(tp).toLocaleTimeString() ].concat(said).join('; '));
	},

	chartHide: function() {
		var el = this.el;
		if (this.hoverRaf) { window.cancelAnimationFrame(this.hoverRaf); this.hoverRaf = null; }
		this.ui.hover = null;
		el.chartCursor.hidden = true;
		el.chartTip.hidden = true;
		(this.chartMeta ? this.chartMeta.rows : []).forEach(function(r) { r.dotD.hidden = true; r.dotU.hidden = true; });
	},

	chartKey: function(ev) {
		var ref = this.chartRef(), meta = this.chartMeta;
		if (!ref.length || !meta) return;
		var cur = this.ui.hover && this.ui.hover.t != null ? series.nearest(ref, this.ui.hover.t) : -1, i = cur;
		if (ev.key === 'ArrowLeft') i = cur < 0 ? ref.length - 1 : Math.max(0, cur - 1);
		else if (ev.key === 'ArrowRight') i = cur < 0 ? ref.length - 1 : Math.min(ref.length - 1, cur + 1);
		else if (ev.key === 'Home') i = 0;
		else if (ev.key === 'End') i = ref.length - 1;
		else if (ev.key === 'Escape' && this.ui.hover) { ev.stopPropagation(); this.chartHide(); return; }
		else return;
		ev.preventDefault();
		while (i < ref.length - 1 && ref[i][0] < meta.t0) i++;
		this.chartShow({ t: ref[i][0] });
	},

	/* The time axis as laid out: a minute's label that runs into an end
	   label, or into the minute kept before it, is hidden; the ends stay.
	   The fractions it was picked by are for a chart of ordinary width in
	   English: a narrow chart, a longer word or larger text need the
	   measure. Labels the layout hides already have no width */
	fitTicks: function(first, ticks, last) {
		var box = function(n) { return n.getBoundingClientRect ? n.getBoundingClientRect() : null; };
		var a = box(first), z = box(last);
		if (!a || !z || (!a.width && !z.width)) return;
		var free = a.right + 4;
		var measured = ticks.map(function(n) { return { n: n, b: box(n) }; });
		measured.forEach(function(t) {
			if ((!t.b || !(t.b.width > 0)) && t.n.style.visibility) t.n.style.visibility = '';
		});
		measured
			.filter(function(t) { return t.b && t.b.width > 0; })
			.sort(function(p, q) { return p.b.left - q.b.left; })
			.forEach(function(t) {
				if (t.b.left < free || t.b.right > z.left - 4) t.n.style.visibility = 'hidden';
				else {
					if (t.n.style.visibility) t.n.style.visibility = '';
					free = t.b.right + 4;
				}
			});
	}
};

return baseclass.extend({
	methods: METHODS
});
