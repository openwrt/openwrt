'use strict';
'require baseclass';

/* Geometry of the network path's wires and of the dots that flow along
   them. The view measures the nodes; this module turns two boxes into a
   path (`d` for the SVG wire) plus the same curve as points, and the
   points into evenly spaced keyframes, so the dots can move with
   transform (compositor only) instead of an animated stroke-dashoffset,
   which repainted the whole wire layer every frame. Pure functions.

   A box is { l, r, t, b, cy } relative to the path element, in the
   stylesheet's units: 1/16 rem, a pixel at the browser's default text
   size. The view measures in pixels and divides by the root's font size
   over 16, so every distance here (LANE, GAP, the corners) grows with the
   text as the stylesheet's lengths do; the wires' SVG has its viewBox in
   the same units, and the dots move in rem. */

var STEPS = 32;            /* points per curve before resampling */
var LANE = 10;             /* between the main line's drop and the other lines', stacked */
var GAP = 16;              /* between dots, as the old dash pattern */
var BUS = 16;              /* the line a row of access points hangs from, above the row */
var OVER = 8;              /* and the line of those plugged into another, under that one */
var DROP = 28;             /* into a card's top edge, over its icon */
var TRUNK = 6;             /* down the row's left edge, to the rows after the first */
var LANE2 = 16;            /* a second wire into a row from the one it is plugged into: its line above OVER's */
var STRIDE = 32;           /* a dot travels this far per period */
var PERIOD = { 1: 1600, 2: 1050, 3: 600 };   /* ms per STRIDE by speed */

function f1(v) { return v.toFixed(1); }

/* a path through the points, each stretch along or down, its corners
   rounded (8, or half a stretch where that is shorter), and the same as
   points; a point given twice or in the middle of a straight stretch is
   none */
function poly(P) {
	var Q = [], i, k;
	function same(u, v, at) { return Math.abs(u[at] - v[at]) < .05; }
	P.forEach(function(p) {
		var n = Q.length;
		if (n && same(Q[n - 1], p, 0) && same(Q[n - 1], p, 1)) return;
		if (n > 1 && ((same(Q[n - 2], Q[n - 1], 0) && same(Q[n - 1], p, 0)) || (same(Q[n - 2], Q[n - 1], 1) && same(Q[n - 1], p, 1)))) Q.pop();
		Q.push(p);
	});
	var d = 'M' + f1(Q[0][0]) + ' ' + f1(Q[0][1]), pts = [ Q[0] ];
	for (i = 1; i < Q.length - 1; i++) {
		var a = Q[i - 1], c = Q[i], e = Q[i + 1];
		var la = Math.hypot(c[0] - a[0], c[1] - a[1]), le = Math.hypot(e[0] - c[0], e[1] - c[1]), rad = Math.min(8, la / 2, le / 2);
		var x1 = c[0] + (a[0] - c[0]) * rad / la, y1 = c[1] + (a[1] - c[1]) * rad / la, x2 = c[0] + (e[0] - c[0]) * rad / le, y2 = c[1] + (e[1] - c[1]) * rad / le;
		d += 'L' + f1(x1) + ' ' + f1(y1) + 'Q' + f1(c[0]) + ' ' + f1(c[1]) + ' ' + f1(x2) + ' ' + f1(y2);
		for (k = 0; k <= 8; k++) {
			var s = k / 8, v = 1 - s;
			pts.push([ v * v * x1 + 2 * v * s * c[0] + s * s * x2, v * v * y1 + 2 * v * s * c[1] + s * s * y2 ]);
		}
	}
	if (Q.length > 1) {
		d += 'L' + f1(Q[Q.length - 1][0]) + ' ' + f1(Q[Q.length - 1][1]);
		pts.push(Q[Q.length - 1]);
	}
	return { d: d, pts: pts };
}

return baseclass.extend({
	GAP: GAP,

	/* bits per second -> 1 (idle trickle), 2, 3 (busy) */
	speed: function(bps) { return bps > 100e6 ? 3 : bps > 5e6 ? 2 : 1; },

	/* from box a to box b: side by side an S-curve between their facing
	   edges, stacked an elbow down a's left side into b */
	curve: function(a, b) {
		var x1, y1, x2, y2, pts = [], i;
		if (b.l >= a.r - 2) {
			x1 = a.r; y1 = a.cy; x2 = b.l; y2 = b.cy;
			var mx = (x1 + x2) / 2;
			for (i = 0; i <= STEPS; i++) {
				var t = i / STEPS, u = 1 - t;
				/* cubic Bézier with both control points at mx */
				pts.push([ u * u * u * x1 + 3 * u * t * mx + t * t * t * x2, (u * u * u + 3 * u * u * t) * y1 + (3 * u * t * t + t * t * t) * y2 ]);
			}
			return { d: 'M' + f1(x1) + ' ' + f1(y1) + 'C' + f1(mx) + ' ' + f1(y1) + ' ' + f1(mx) + ' ' + f1(y2) + ' ' + f1(x2) + ' ' + f1(y2), pts: pts };
		}
		x1 = a.l + 18; y1 = a.b; x2 = b.l; y2 = b.cy;
		if (x2 <= x1 + 6) return { d: 'M' + f1(x1) + ' ' + f1(y1) + 'V' + f1(b.t), pts: [ [ x1, y1 ], [ x1, b.t ] ] };
		var rad = Math.min(8, Math.max(0, y2 - y1));
		pts.push([ x1, y1 ]);
		for (i = 0; i <= 8; i++) {
			/* quadratic corner from (x1, y2 - rad) via (x1, y2) to (x1 + rad, y2) */
			var s = i / 8, v = 1 - s;
			pts.push([ v * v * x1 + 2 * v * s * x1 + s * s * (x1 + rad), v * v * (y2 - rad) + 2 * v * s * y2 + s * s * y2 ]);
		}
		pts.push([ x2, y2 ]);
		return { d: 'M' + f1(x1) + ' ' + f1(y1) + 'V' + f1(y2 - rad) + 'Q' + f1(x1) + ' ' + f1(y2) + ' ' + f1(x1 + rad) + ' ' + f1(y2) + 'H' + f1(x2), pts: pts };
	},

	/* from a's bottom edge, near its left, down to b's middle and along
	   into b's left edge, the corner rounded: the gateway to a paired
	   access point, below this device's own node */
	elbow: function(a, b) {
		var x1 = a.l + 24, y1 = a.b, x2 = b.l, y2 = b.cy, rad = Math.min(10, Math.max(0, y2 - y1), Math.max(0, x2 - x1)), pts = [ [ x1, y1 ] ], i;
		if (rad < 1) return { d: 'M' + f1(x1) + ' ' + f1(y1) + 'L' + f1(x2) + ' ' + f1(y2), pts: [ [ x1, y1 ], [ x2, y2 ] ] };
		for (i = 0; i <= 8; i++) {
			var s = i / 8, v = 1 - s;
			pts.push([ v * v * x1 + 2 * v * s * x1 + s * s * (x1 + rad), v * v * (y2 - rad) + 2 * v * s * y2 + s * s * y2 ]);
		}
		pts.push([ x2, y2 ]);
		return { d: 'M' + f1(x1) + ' ' + f1(y1) + 'V' + f1(y2 - rad) + 'Q' + f1(x1) + ' ' + f1(y2) + ' ' + f1(x1 + rad) + ' ' + f1(y2) + 'H' + f1(x2), pts: pts };
	},

	/* The paired access points in their row under the path (app.css
	   .vt-peers), a card each: `cards` their boxes in the row's order (one
	   plugged into another right after it), `under` for each the place of
	   the one it is plugged into (none: -1), `left` the row's own left
	   edge; cards whose tops agree are one row of it. The wire into card
	   i, each one its own from end to end, so that on a stretch several
	   share the busy ones' dots run together:

	   - from `root` (this device; on an access point the gateway):
	     down from the middle of its bottom edge to a line BUS above the
	     first row, along it and down into the card's top edge, over its
	     icon. Into a later row: along that line to the row's left edge,
	     down there (TRUNK in) to the line above the card's own row, and
	     along that. Where both this device and the gateway feed cards in
	     the row (`lane` set for the second root), its bus runs OVER
	     higher and its trunk 4 further in so their stretches never merge.
	   - from the access point it is plugged into (cards[p]): next to
	     it, between their facing edges (curve). With another between
	     them, up from its top edge to a line OVER above the row, along
	     and down into the card. In a later row, down from its bottom
	     edge where its own networks' wires leave it, to the line OVER
	     above the next row, and along into the card; in a row after
	     that, down the row's left edge first, beside the root's wires.
	     Where two come into one row that way, the second has a line of
	     its own, LANE2 further up, so that their stretches never lie on
	     one line (they may cross, once). */
	row: function(root, cards, i, under, left, lane) {
		var p = under[i] >= 0 ? under[i] : -1, b = cards[i], a = p >= 0 ? cards[p] : null, tops = [], xe = b.l + DROP;
		cards.forEach(function(c) { if (!tops.some(function(t) { return Math.abs(t - c.t) < 2; })) tops.push(c.t); });
		tops.sort(function(x, y) { return x - y; });
		function rowOf(c) {
			for (var k = 0; k < tops.length; k++) if (Math.abs(tops[k] - c.t) < 2) return k;
			return 0;
		}
		var rb = rowOf(b);
		if (!a) {
			var bus = BUS + (lane ? OVER : 0), trunk = left + TRUNK + (lane ? 4 : 0);
			var x0 = (root.l + root.r) / 2, y1 = tops[0] - bus;
			return poly(rb === 0 ? [ [ x0, root.b ], [ x0, y1 ], [ xe, y1 ], [ xe, b.t ] ]
				: [ [ x0, root.b ], [ x0, y1 ], [ trunk, y1 ], [ trunk, b.t - bus ], [ xe, b.t - bus ], [ xe, b.t ] ]);
		}
		var ra = rowOf(a);
		if (rb <= ra) {
			if (rb === ra && i === p + 1 && b.l >= a.r - 2) return this.curve(a, b);
			return poly([ [ a.r - DROP, a.t ], [ a.r - DROP, a.t - OVER ], [ xe, a.t - OVER ], [ xe, b.t ] ]);
		}
		var k = 0, j;
		for (j = 0; j < i; j++) if (under[j] >= 0 && rowOf(cards[j]) === rb && rowOf(cards[under[j]]) < rb) k++;
		var over = OVER + LANE2 * (k % 2), xs = a.l + 18, yn = tops[ra + 1] - over, xt = left + TRUNK + OVER;
		return poly(rb === ra + 1 ? [ [ xs, a.b ], [ xs, yn ], [ xe, yn ], [ xe, b.t ] ]
			: [ [ xs, a.b ], [ xs, yn ], [ xt, yn ], [ xt, b.t - over ], [ xe, b.t - over ], [ xe, b.t ] ]);
	},

	/* from another line to the internet (a, the k-th beside the main
	   one) into the device (b), clear of the main line's rates: side by
	   side and below the device, along a's middle and up into b's bottom
	   edge, each further line 14 px further in, so the wires nest
	   without crossing; stacked (a phone), from a's left edge down a lane
	   of their own beside the main line's drop (LANE px to its right, so
	   no line runs inside another's wire or a tunnel's pipe) into b's top
	   edge. Otherwise as curve(). */
	line: function(a, b, k) {
		var x1, y1, x2, y2, rad, i, s, v, pts = [];
		if (b.l >= a.r - 2 && a.cy > b.b) {
			x1 = a.r; y1 = a.cy; y2 = b.b;
			x2 = Math.min(b.l + 18 + 14 * (k || 0), (b.l + b.r) / 2);
			rad = Math.min(8, y1 - y2, x2 - x1);
			if (rad > 0) {
				pts.push([ x1, y1 ]);
				for (i = 0; i <= 8; i++) {
					/* quadratic corner from (x2 - rad, y1) via (x2, y1) to (x2, y1 - rad) */
					s = i / 8; v = 1 - s;
					pts.push([ v * v * (x2 - rad) + 2 * v * s * x2 + s * s * x2, v * v * y1 + 2 * v * s * y1 + s * s * (y1 - rad) ]);
				}
				pts.push([ x2, y2 ]);
				return { d: 'M' + f1(x1) + ' ' + f1(y1) + 'H' + f1(x2 - rad) + 'Q' + f1(x2) + ' ' + f1(y1) + ' ' + f1(x2) + ' ' + f1(y1 - rad) + 'V' + f1(y2), pts: pts };
			}
		}
		if (b.l < a.r - 2 && a.b <= b.t) {
			x1 = a.l; y1 = a.cy; x2 = b.l + 18 + LANE; y2 = b.t;
			rad = Math.min(8, x1 - x2, y2 - y1);
			if (rad > 0) {
				pts.push([ x1, y1 ]);
				for (i = 0; i <= 8; i++) {
					/* quadratic corner from (x2 + rad, y1) via (x2, y1) to (x2, y1 + rad) */
					s = i / 8; v = 1 - s;
					pts.push([ v * v * (x2 + rad) + 2 * v * s * x2 + s * s * x2, v * v * y1 + 2 * v * s * y1 + s * s * (y1 + rad) ]);
				}
				pts.push([ x2, y2 ]);
				return { d: 'M' + f1(x1) + ' ' + f1(y1) + 'H' + f1(x2 + rad) + 'Q' + f1(x2) + ' ' + f1(y1) + ' ' + f1(x2) + ' ' + f1(y1 + rad) + 'V' + f1(y2), pts: pts };
			}
		}
		return this.curve(a, b);
	},

	/* points at equal distances along a polyline, about `step` px apart,
	   each with the direction of travel in degrees (unwrapped, so the
	   keyframes never turn the long way round); { pts: [[x, y, deg]], len } */
	resample: function(pts, step) {
		var cum = [ 0 ], i, out = [];
		for (i = 1; i < pts.length; i++)
			cum.push(cum[i - 1] + Math.hypot(pts[i][0] - pts[i - 1][0], pts[i][1] - pts[i - 1][1]));
		var len = cum[cum.length - 1];
		if (!(len > 0)) return { pts: [], len: 0 };
		var n = Math.max(1, Math.ceil(len / step)), j = 1, prev = null;
		for (i = 0; i <= n; i++) {
			var s = len * i / n;
			while (j < pts.length - 1 && cum[j] < s) j++;
			/* the segment [j-1, j] holds s; skip zero-length segments for the angle */
			var k = j;
			while (k < pts.length - 1 && cum[k] === cum[k - 1]) k++;
			var seg = cum[j] - cum[j - 1], f = seg > 0 ? (s - cum[j - 1]) / seg : 0;
			var dx = pts[k][0] - pts[k - 1][0], dy = pts[k][1] - pts[k - 1][1];
			var deg = Math.atan2(dy, dx) * 180 / Math.PI;
			if (prev != null) { while (deg - prev > 180) deg -= 360; while (deg - prev < -180) deg += 360; }
			prev = deg;
			out.push([ pts[j - 1][0] + (pts[j][0] - pts[j - 1][0]) * f, pts[j - 1][1] + (pts[j][1] - pts[j - 1][1]) * f, deg ]);
		}
		return { pts: out, len: len };
	},

	/* the Web Animations keyframes for one trip along the samples, which
	   are in the stylesheet's units (layout.unit): in rem, so the dots
	   stay on the wire when the text's size changes */
	keyframes: function(samples) {
		var frames = [];
		samples.forEach(function(p) {
			frames.push({ transform: 'translate(' + (p[0] / 16).toFixed(4) + 'rem, ' + (p[1] / 16).toFixed(4) + 'rem) rotate(' + p[2].toFixed(1) + 'deg)' });
		});
		return frames;
	},

	/* how many dots a wire of this length carries (about GAP apart) */
	dots: function(len) { return Math.max(1, Math.round(len / GAP)); },

	/* one trip along a wire at speed 1, in ms; faster speeds play it at
	   rate(speed), so a speed change keeps every dot where it is */
	trip: function(len) { return len / STRIDE * PERIOD[1]; },
	rate: function(speed) { return PERIOD[1] / (PERIOD[speed] || PERIOD[1]); }
});
