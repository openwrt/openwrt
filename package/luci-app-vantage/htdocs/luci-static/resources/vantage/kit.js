'use strict';
'require baseclass';
'require vantage.fmt as fmt';
'require vantage.wifi as wifi';
'require vantage.series as series';
'require vantage.layout as layout';
'require vantage.backdrop as backdrop';

/* Shared UI primitives, SVG kit, DOM helpers and browser preference storage
   for the Vantage dashboard view and its feature modules. */

var POLL_S = 5;
var FAST_S = 2;
var LOW_IDLE_POLL_MS = 30 * 1000;
var WINDOW_MS = 5 * 60 * 1000;
var HIST_MAX = 90;
var HIST_FAST = 160;
var PORT_HOSTS = 12;
var NETS_SHOWN = 16;
var COPIED_MS = 2000;
var STEP_DOTS = false;
var SVGNS = 'http://www.w3.org/2000/svg';

/* Pixels per unit of length: the numbers here (a wire's corner, a width
   that picks the layout) are in the stylesheet's units (layout.unit) */
function unitPx() { return layout.unit(); }


function reducedMotion() {
	return !!(window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches);
}

/* is the page rendered by the Vantage theme (L.env.media '/luci-static/vantage')? */
/* the media path of the Vantage theme ('/luci-static/vantage'). Not a
   literal after `return`, and no slash-star in it: LuCI's jsmin takes
   both for a division and a comment, and the minified view stops parsing */
var VANTAGE_MEDIA = /(^|[/])vantage[/]*$/;
function vantageTheme() {
	var media = L.env.media || '';
	return VANTAGE_MEDIA.test(media);
}

/* ------------------------------------------------------------- SVG kit */

var ICONS = {
	filter: [ 'M4 5.5h16l-6.2 7.3v5.2l-3.6 1.8v-7Z' ],
	globe: [ 'M12 3a9 9 0 1 0 0 18a9 9 0 1 0 0-18Z', 'M3.4 9.2h17.2M3.4 14.8h17.2', 'M12 3c2.4 2.5 3.6 5.5 3.6 9s-1.2 6.5-3.6 9c-2.4-2.5-3.6-5.5-3.6-9s1.2-6.5 3.6-9Z' ],
	ap: [ 'M4.5 15h15a1.5 1.5 0 0 1 1.5 1.5v1.5a1.5 1.5 0 0 1-1.5 1.5h-15A1.5 1.5 0 0 1 3 18v-1.5A1.5 1.5 0 0 1 4.5 15Z', 'M7 17.25h.01', 'M8.6 10.6a4.8 4.8 0 0 1 6.8 0', 'M6.1 8.1a8.4 8.4 0 0 1 11.8 0', 'M11.3 12.9a1 1 0 0 1 1.4 0' ],
	radio: [ 'M12 12.5v8', 'M8.5 20.5h7', 'M9.2 8.7a4 4 0 0 0 0 5.6', 'M14.8 8.7a4 4 0 0 1 0 5.6', 'M6.4 5.9a8 8 0 0 0 0 11.2', 'M17.6 5.9a8 8 0 0 1 0 11.2', 'M12 10.3a1.2 1.2 0 1 1 0 2.4a1.2 1.2 0 1 1 0-2.4Z' ],
	wifi: [ 'M3.3 9.4a12.3 12.3 0 0 1 17.4 0', 'M6.3 12.4a8 8 0 0 1 11.4 0', 'M9.3 15.4a3.8 3.8 0 0 1 5.4 0', 'M12 18.6h.01' ],
	cpu: [ 'M7.5 6h9A1.5 1.5 0 0 1 18 7.5v9a1.5 1.5 0 0 1-1.5 1.5h-9A1.5 1.5 0 0 1 6 16.5v-9A1.5 1.5 0 0 1 7.5 6Z', 'M10 10h4v4h-4z', 'M9.5 3v3M14.5 3v3M9.5 18v3M14.5 18v3M3 9.5h3M3 14.5h3M18 9.5h3M18 14.5h3' ],
	memory: [ 'M4 7.5h16a1 1 0 0 1 1 1v7a1 1 0 0 1-1 1H4a1 1 0 0 1-1-1v-7a1 1 0 0 1 1-1Z', 'M7 16.5v2.5M11 16.5v2.5M15 16.5v2.5M19 16.5v2.5', 'M6.5 10.5h3v3h-3zM10.5 10.5h3v3h-3zM14.5 10.5h3v3h-3z' ],
	disk: [ 'M4.5 6.5c0-1.4 3.4-2.5 7.5-2.5s7.5 1.1 7.5 2.5v11c0 1.4-3.4 2.5-7.5 2.5s-7.5-1.1-7.5-2.5z', 'M4.5 6.5c0 1.4 3.4 2.5 7.5 2.5s7.5-1.1 7.5-2.5', 'M4.5 12c0 1.4 3.4 2.5 7.5 2.5s7.5-1.1 7.5-2.5' ],
	/* an Ethernet jack, front on */
	port: [ 'M5 5.5h14a1.5 1.5 0 0 1 1.5 1.5v8a1.5 1.5 0 0 1-1.5 1.5h-3v2.5h-8V16.5H5A1.5 1.5 0 0 1 3.5 15V7A1.5 1.5 0 0 1 5 5.5Z', 'M8 9v2.5M10.67 9v2.5M13.33 9v2.5M16 9v2.5' ],
	signal: [ 'M5 19.5v-3', 'M9.5 19.5v-6.5', 'M14 19.5v-10', 'M18.5 19.5v-14' ],
	down: [ 'M12 5v14', 'M6.5 13.5 12 19l5.5-5.5' ],
	up: [ 'M12 19V5', 'M6.5 10.5 12 5l5.5 5.5' ],
	close: [ 'M6.5 6.5l11 11M17.5 6.5l-11 11' ],
	search: [ 'M10.5 4.5a6 6 0 1 0 0 12a6 6 0 1 0 0-12Z', 'M15 15l4.5 4.5' ],
	chevron: [ 'M9.5 6l6 6-6 6' ],
	check: [ 'M5 12.5l4.5 4.5L19 7.5' ],
	warn: [ 'M10.3 4.6 3 17.5A2 2 0 0 0 4.7 20.5h14.6A2 2 0 0 0 21 17.5L13.7 4.6a2 2 0 0 0-3.4 0Z', 'M12 9.5v4.5', 'M12 17h.01' ],
	err: [ 'M12 3.5a8.5 8.5 0 1 0 0 17a8.5 8.5 0 1 0 0-17Z', 'M9 9l6 6M15 9l-6 6' ],
	info: [ 'M12 3.5a8.5 8.5 0 1 0 0 17a8.5 8.5 0 1 0 0-17Z', 'M12 11v5.5', 'M12 7.8h.01' ],
	pencil: [ 'M4.5 19.5h4l10-10-4-4-10 10z', 'M13 7l4 4' ],
	lock: [ 'M6.5 11h11a1 1 0 0 1 1 1v7a1 1 0 0 1-1 1h-11a1 1 0 0 1-1-1v-7a1 1 0 0 1 1-1Z', 'M8.5 11V8a3.5 3.5 0 0 1 7 0v3' ],
	unlock: [ 'M6.5 11h11a1 1 0 0 1 1 1v7a1 1 0 0 1-1 1h-11a1 1 0 0 1-1-1v-7a1 1 0 0 1 1-1Z', 'M8.5 11V8a3.5 3.5 0 0 1 6.8-1.2' ],
	users: [ 'M9 11a3.5 3.5 0 1 0 0-7a3.5 3.5 0 1 0 0 7Z', 'M2.5 20c.8-3.4 3.3-5.5 6.5-5.5s5.7 2.1 6.5 5.5', 'M16 4.3a3.5 3.5 0 0 1 0 6.4', 'M18 14.8c1.8.8 3 2.6 3.5 5.2' ],
	pulse: [ 'M3 12h4l2.5-6 5 12 2.5-6H21' ],
	phone: [ 'M8 3h8a1.5 1.5 0 0 1 1.5 1.5v15A1.5 1.5 0 0 1 16 21H8a1.5 1.5 0 0 1-1.5-1.5v-15A1.5 1.5 0 0 1 8 3Z', 'M11 18h2' ],
	laptop: [ 'M5.5 5.5h13a1 1 0 0 1 1 1v8.5h-15V6.5a1 1 0 0 1 1-1Z', 'M2.5 18.5h19l-1.5-3.5h-16z' ],
	tablet: [ 'M6.5 3h11A1.5 1.5 0 0 1 19 4.5v15a1.5 1.5 0 0 1-1.5 1.5h-11A1.5 1.5 0 0 1 5 19.5v-15A1.5 1.5 0 0 1 6.5 3Z', 'M11 18h2' ],
	desktop: [ 'M4.5 4.5h15a1 1 0 0 1 1 1v9a1 1 0 0 1-1 1h-15a1 1 0 0 1-1-1v-9a1 1 0 0 1 1-1Z', 'M9 20h6', 'M12 15.5V20' ],
	tv: [ 'M4 6h16a1 1 0 0 1 1 1v9a1 1 0 0 1-1 1H4a1 1 0 0 1-1-1V7a1 1 0 0 1 1-1Z', 'M8 20.5h8' ],
	speaker: [ 'M7.5 3h9A1.5 1.5 0 0 1 18 4.5v15a1.5 1.5 0 0 1-1.5 1.5h-9A1.5 1.5 0 0 1 6 19.5v-15A1.5 1.5 0 0 1 7.5 3Z', 'M12 7h.01', 'M12 11a3 3 0 1 0 0 6a3 3 0 1 0 0-6Z' ],
	printer: [ 'M7 8V3.5h10V8', 'M7 16.5H4.5A1.5 1.5 0 0 1 3 15V9.5A1.5 1.5 0 0 1 4.5 8h15A1.5 1.5 0 0 1 21 9.5V15a1.5 1.5 0 0 1-1.5 1.5H17', 'M7 13h10v7.5H7z' ],
	camera: [ 'M4.5 7.5h3l1.5-2h6l1.5 2h3a1 1 0 0 1 1 1v10a1 1 0 0 1-1 1h-15a1 1 0 0 1-1-1v-10a1 1 0 0 1 1-1Z', 'M12 10a3.2 3.2 0 1 0 0 6.4a3.2 3.2 0 1 0 0-6.4Z' ],
	console: [ 'M7.5 8h9a4.5 4.5 0 0 1 4.5 4.5v.5a3.5 3.5 0 0 1-6.3 2.1L14 14h-4l-.7 1.1A3.5 3.5 0 0 1 3 13v-.5A4.5 4.5 0 0 1 7.5 8Z', 'M7.5 10.5v3M6 12h3', 'M15.5 11.5h.01M17.5 13h.01' ],
	watch: [ 'M8.5 6h7A1.5 1.5 0 0 1 17 7.5v9a1.5 1.5 0 0 1-1.5 1.5h-7A1.5 1.5 0 0 1 7 16.5v-9A1.5 1.5 0 0 1 8.5 6Z', 'M9 6l.5-3h5l.5 3M9 18l.5 3h5l.5-3' ],
	iot: [ 'M9 18h6', 'M10 21h4', 'M12 3a6 6 0 0 0-3.5 10.9V16h7v-2.1A6 6 0 0 0 12 3Z' ],
	router: [ 'M4.5 13h15a1 1 0 0 1 1 1v4a1 1 0 0 1-1 1h-15a1 1 0 0 1-1-1v-4a1 1 0 0 1 1-1Z', 'M7 16h.01M10 16h.01', 'M8 13 6 6.5M16 13l2-6.5' ],
	nas: [ 'M5 3.5h14a1.5 1.5 0 0 1 1.5 1.5v14a1.5 1.5 0 0 1-1.5 1.5H5A1.5 1.5 0 0 1 3.5 19V5A1.5 1.5 0 0 1 5 3.5Z', 'M12 4v16M7.75 7v5M16.25 7v5M7.75 17h.01M16.25 17h.01' ],
	vacuum: [ 'M12 3a9 9 0 1 0 0 18 9 9 0 1 0 0-18Z', 'M9.5 9.5a2.5 2.5 0 1 0 5 0 2.5 2.5 0 1 0-5 0ZM8 16h8' ],
	humidifier: [ 'M8 11h8l3 5v3a1.5 1.5 0 0 1-1.5 1.5h-11A1.5 1.5 0 0 1 5 19v-3Z', 'M8 8c2-2-2-2 0-4M12 8c2-3-2-3 0-6M16 8c2-2-2-2 0-4M11 17h2' ],
	printer3d: [ 'M4 20V4h16v16M2 20h20M4 8h5M15 8h5M9 6h6v4l-3 2-3-2ZM8 17l2-3h4l2 3Z' ],
	mediaserver: [ 'M4 4.5h16a1.5 1.5 0 0 1 1.5 1.5v12a1.5 1.5 0 0 1-1.5 1.5H4A1.5 1.5 0 0 1 2.5 18V6A1.5 1.5 0 0 1 4 4.5Z', 'M10 8.5v7l6-3.5Z' ],
	homeassistant: [ 'M2 11 12 3l10 8M5 9v11h14V9M12 20v-9M9 14l3 3 3-3M12 10h.01' ],
	fridge: [ 'M6 3h12v18H6ZM6 10h12M9 6v1M9 13v3' ],
	oven: [ 'M3.5 4h17v16h-17ZM4 10h16M7 7h.01M11 7h.01M17 7h.01M8 13.5h8' ],
	netswitch: [ 'M3 8h18v10H3zM3 8l3-4h12l3 4M6 12v2m4-2v2m4-2v2m4-2v2' ],
	server: [ 'M4 3h16v7H4zM4 14h16v7H4zM7 6.5h.1m3 0h.1M7 17.5h.1m3 0h.1M15 6.5h2m-2 11h2' ],
	sbc: [ 'M5 5h14v14H5zM9 9h6v6H9zM8 2v3m4-3v3m4-3v3M8 19v3m4-3v3m4-3v3M2 8h3m-3 4h3m-3 4h3m14-8h3m-3 4h3m-3 4h3' ],
	dish: [ 'M4 7a10 10 0 0 0 13 13L4 7Zm6 7 4-4M13 4a7 7 0 0 1 7 7M14 7a3 3 0 0 1 3 3M6 17l-3 4h6' ],
	cctv: [ 'M3 6l14-3 3 8L6 14 3 6Zm17 1 2-1v6l-2-2M11 13l1 5H5m0-3v6' ],
	doorbell: [ 'M9 2h6a2 2 0 0 1 2 2v16a2 2 0 0 1-2 2H9a2 2 0 0 1-2-2V4a2 2 0 0 1 2-2Zm3 3a2 2 0 1 0 0 4 2 2 0 1 0 0-4Zm0 8a3 3 0 1 0 0 6 3 3 0 1 0 0-6Z' ],
	plug: [ 'M8 3v5m8-5v5M5 8h14v3a7 7 0 0 1-14 0V8Zm7 10v4M9 12h6' ],
	thermostat: [ 'M12 2.5a9.5 9.5 0 1 0 0 19 9.5 9.5 0 1 0 0-19ZM6 12a6 6 0 0 1 9-5M12 12l5-3M11 12a1 1 0 1 0 2 0 1 1 0 1 0-2 0Zm-1 5h4' ],
	aircon: [ 'M3 4h18v9H3zM5 10h14m-3-3h2M8 16q0 4-4 4m8-4v5m4-5q0 4 4 4' ],
	washer: [ 'M5 3h14v18H5zM5 8h14M8 5.5h.1m3 0h.1M12 10a4.5 4.5 0 1 0 0 9 4.5 4.5 0 1 0 0-9ZM8 15q2-2 4 0t4 0' ],
	solar: [ 'M3 12h18l1 8H2l1-8ZM9 12l-1 8m7-8 1 8M3 16h18M8 9a4 4 0 0 1 8 0M12 2v1M5 4l1 1m12 0 1-1' ],
	car: [ 'M4 11l2-6h12l2 6M4 11h16l1 2v5H3v-5l1-2Zm1 7v2m14-2v2M6 14h2m8 0h2' ],
	headphones: [ 'M3 16v-4a9 9 0 0 1 18 0v4M3 13h5v7H5a2 2 0 0 1-2-2v-5Zm18 0h-5v7h3a2 2 0 0 0 2-2v-5Z' ],
	ereader: [ 'M5 3h14v18H5zM8 7h8m-8 3h8m-8 3h5m-2 5h2' ],
	device: [ 'M7 3.5h10A1.5 1.5 0 0 1 18.5 5v14a1.5 1.5 0 0 1-1.5 1.5H7A1.5 1.5 0 0 1 5.5 19V5A1.5 1.5 0 0 1 7 3.5Z', 'M10 17.5h4', 'M9 7.5h6' ],
	layout: [ 'M4.5 4.5h6v7h-6zM13.5 4.5h6v4h-6zM13.5 11.5h6v8h-6zM4.5 14.5h6v5h-6z' ],
	grip: [ 'M9 6h.01M15 6h.01M9 12h.01M15 12h.01M9 18h.01M15 18h.01' ],
	left: [ 'M14.5 6l-6 6 6 6' ],
	plus: [ 'M12 5.5v13M5.5 12h13' ],
	minus: [ 'M5.5 12h13' ],
	hide: [ 'M3.5 12s3-6 8.5-6 8.5 6 8.5 6-3 6-8.5 6-8.5-6-8.5-6Z', 'M12 9.5a2.5 2.5 0 1 0 0 5a2.5 2.5 0 1 0 0-5Z', 'M4.5 19.5l15-15' ],
	/* a way in from outside: an arrow into a box (UPnP's port maps) */
	enter: [ 'M3.5 12h10', 'M10 8.5l3.5 3.5-3.5 3.5', 'M9.5 7V5a1.5 1.5 0 0 1 1.5-1.5h7.5A1.5 1.5 0 0 1 20 5v14a1.5 1.5 0 0 1-1.5 1.5H11A1.5 1.5 0 0 1 9.5 19v-2' ]
};

function svgRoot(cls, viewBox) {
	var s = document.createElementNS(SVGNS, 'svg');
	s.setAttribute('class', cls);
	s.setAttribute('viewBox', viewBox);
	s.setAttribute('aria-hidden', 'true');
	s.setAttribute('focusable', 'false');
	return s;
}

function svgPath(d, cls) {
	var p = document.createElementNS(SVGNS, 'path');
	p.setAttribute('d', d);
	if (cls) p.setAttribute('class', cls);
	return p;
}

function svgRect(x, y, w, h, rx, cls) {
	var r = document.createElementNS(SVGNS, 'rect');
	r.setAttribute('x', String(x));
	r.setAttribute('y', String(y));
	r.setAttribute('width', String(w));
	r.setAttribute('height', String(h));
	r.setAttribute('rx', String(rx));
	if (cls) r.setAttribute('class', cls);
	return r;
}

function icon(name, cls) {
	var s = svgRoot('vt-ico' + (cls ? ' ' + cls : ''), '0 0 24 24');
	var list = Object.prototype.hasOwnProperty.call(ICONS, name) ? ICONS[name] : ICONS.device;
	list.forEach(function(d) { s.appendChild(svgPath(d)); });
	return s;
}

/* four rising bars, `bars` of them lit, coloured by level */
function signalGlyph(sig) {
	var s = svgRoot('vt-sig vt-lvl-' + sig.level, '0 0 20 16');
	for (var i = 0; i < 4; i++)
		s.appendChild(svgRect(1 + i * 5, 12 - i * 3.5, 3.4, 3 + i * 3.5, 1, i < sig.bars ? 'vt-sig-on' : 'vt-sig-off'));
	return s;
}

/* vertical fade for area fills: the series colour (--vt-sc) at the
   chart fill opacity at the top, transparent at the baseline (flip: an
   area hanging down from its baseline). cls goes on the gradient, which
   takes --vt-sc from where it sits, not from the area using it. Returns
   the paint reference for the fill attribute. */
var gradSeq = 0;
function fadeFill(svg, flip, cls) {
	var id = 'vt-fade-' + (++gradSeq);
	var defs = document.createElementNS(SVGNS, 'defs');
	var lg = document.createElementNS(SVGNS, 'linearGradient');
	lg.setAttribute('id', id);
	if (cls) lg.setAttribute('class', cls);
	lg.setAttribute('x1', '0'); lg.setAttribute('y1', flip ? '1' : '0');
	lg.setAttribute('x2', '0'); lg.setAttribute('y2', flip ? '0' : '1');
	[ [ '0', 'vt-fade-top' ], [ '1', 'vt-fade-end' ] ].forEach(function(st) {
		var stop = document.createElementNS(SVGNS, 'stop');
		stop.setAttribute('offset', st[0]);
		stop.setAttribute('class', st[1]);
		lg.appendChild(stop);
	});
	defs.appendChild(lg);
	svg.appendChild(defs);
	return 'url(#' + id + ')';
}

/* throughput direction: the same colour in every row, the legend, the
   readouts and the tooltip ('dn' download, 'up' upload) */
function dirKey(dir) { return E('span', { 'class': 'vt-lg-key vt-k-' + dir }); }
function dirArrow(dir) { return E('span', { 'class': 'vt-arr vt-arr-' + dir }, [ dir === 'up' ? '↑' : '↓' ]); }

function pos(el, xPct, yPct) {
	el.style.left = Math.max(0, Math.min(100, xPct)).toFixed(2) + '%';
	el.style.top = Math.max(0, Math.min(100, yPct)).toFixed(2) + '%';
	return el;
}

/* Compact chart in the dashboard's chart language: the first column as a
   line over a fading area, a second column as a faint dashed line, a
   marker on the newest value, a faint top grid line and (opts.scale) the
   axis maximum with its unit. Before a minute of history the data is
   drawn from the right edge. opts: { min: axis floor, scale: fn(max),
   ceil: fn(v) rounding the maximum up (series.niceCeil unless given),
   thresh: value for a dashed reference line, threshLabel, quiet: no
   'collecting…' note before there is a line, bare: the line and its
   area only (no grid, baseline or end marker) } */
function sparkline(data, cols, vmax, cls, opts) {
	opts = opts || {};
	var W = 100, H = 26;
	var wrap = E('div', { 'class': 'vt-sk' + (cls ? ' ' + cls : '') });
	var s = svgRoot('vt-spark', '0 0 ' + W + ' ' + H);
	s.setAttribute('preserveAspectRatio', 'none');
	wrap.appendChild(s);
	if (!opts.bare) {
		s.appendChild(svgPath('M0 0H' + W, 'vt-spark-grid'));
		s.appendChild(svgPath('M0 ' + H + 'H' + W, 'vt-spark-base'));
	}
	if (!data || data.length < 2) {
		wrap.classList.add('vt-sk-empty');
		if (!opts.quiet) wrap.appendChild(E('span', { 'class': 'vt-sk-note' }, [ _('collecting…') ]));
		return wrap;
	}
	/* bare (a card's edge): whatever history there is, across the width,
	   with headroom so a steady rate doesn't run along the top */
	var t1 = data[data.length - 1][0], t0 = opts.bare ? data[0][0] : Math.min(data[0][0], t1 - 60000);
	var max = vmax > 0 ? vmax : opts.bare ? Math.max(series.max(data, cols) * 1.35, opts.min || 0)
		: (opts.ceil || series.niceCeil)(Math.max(series.max(data, cols) * 1.05, opts.min || 0));
	if (opts.thresh != null) {
		var ty = H - Math.max(0, Math.min(1, opts.thresh / max)) * H;
		s.appendChild(svgPath('M0 ' + ty.toFixed(1) + 'H' + W, 'vt-spark-thresh'));
		if (opts.threshLabel) wrap.appendChild(pos(E('span', { 'class': 'vt-sk-thresh' }, [ opts.threshLabel ]), 100, ty / H * 100));
	}
	cols.slice().reverse().forEach(function(ci) {
		var k = cols.indexOf(ci);
		var segs = series.segments(data, ci, t0, t1, max, W, H, gapMs());
		var g = document.createElementNS(SVGNS, 'g');
		g.setAttribute('class', 'vt-spark-s' + k);
		if (k === 0) {
			var area = svgPath(series.areaPath(segs, H), 'vt-spark-area');
			area.setAttribute('fill', fadeFill(s));
			g.appendChild(area);
		}
		g.appendChild(svgPath(series.linePath(segs), 'vt-spark-line'));
		s.appendChild(g);
		if (k === 0) {
			var last = segs.length ? segs[segs.length - 1] : null, pt = last && last[last.length - 1];
			if (pt && !opts.bare) wrap.appendChild(pos(E('span', { 'class': 'vt-sk-dot' }), pt[0] / W * 100, pt[1] / H * 100));
		}
	});
	if (opts.scale) wrap.appendChild(E('span', { 'class': 'vt-sk-max vt-tn' }, [ opts.scale(max) ]));
	return wrap;
}

/* a thin bar filled to pct, in the warning colours at warn and err */
function fillBar(pct, level) {
	var f = E('span', { 'class': 'vt-bar-fill' + (level === 'err' ? ' vt-bg-err' : level === 'warn' ? ' vt-bg-warn' : '') });
	setW(f, Math.max(+pct || 0, 0.8));
	return E('span', { 'class': 'vt-bar vt-chip-bar' }, [ f ]);
}

/* each health check's own icon (insight.health ids) */
var CHECK_ICONS = { uplink: 'port', cpu: 'cpu', memory: 'memory', radios: 'wifi', signal: 'signal', storage: 'disk', restart: 'warn' };

/* -------------------------------------------------------------- helpers */

/* text writes only when the text changes: an unchanged poll leaves the
   node, and its layout, alone */
function txt(el, s) { s = (s == null ? '' : String(s)); if (el.textContent !== s) el.textContent = s; return el; }
function setClass(el, c) { if (el.getAttribute('class') !== c) el.setAttribute('class', c); }
/* a line of the compact path (paintLine) puts its full name, which its
   cell may cut, above what the node's tooltip says, unless that names it */
function setTitle(el, v) {
	if (el.vtTip != null) { el.vtTitle = v; if (el.vtTip && String(v || '').indexOf(el.vtTip) < 0) v = el.vtTip + (v ? '\n' + v : ''); }
	if (el.getAttribute('title') !== v) el.setAttribute('title', v);
}
/* omit the attribute when v is null; remove it if a prior state set one */
function setOptTitle(el, v) {
	if (v == null) {
		if (el.getAttribute('title') != null) el.removeAttribute('title');
	} else setTitle(el, v);
}
/* a line's own IPv4 address, without its prefix length */
function lineAddr(x) { return x && x.ipv4 && x.ipv4[0] ? String(x.ipv4[0]).split('/')[0] : null; }
/* the address this device has on its own network: lan's; without a
   network of that name, that of the one its SSIDs and wired hosts are on
   (a LAN by another name, beside a container bridge); else that of the
   first network that is up */
function lanAddr(nets, m) {
	var with4 = (nets || []).filter(function(n) { return n && n.ipv4; }), on = Object.create(null);
	function add(name, k) { if (typeof name === 'string') on[name] = (on[name] || 0) + k; }
	((m && m.wiredHosts) || []).forEach(function(h) { if (h) add(h.network, 1); });
	((m && m.ssids) || []).forEach(function(s) { ((s && s.networks) || []).forEach(function(n) { add(n, 1 + (s.clients > 0 ? s.clients : 0)); }); });
	var up = with4.filter(function(n) { return n.up; }), most = null;
	up.forEach(function(n) { if (on[n.name] > 0 && (!most || on[n.name] > on[most.name])) most = n; });
	var n = with4.filter(function(n) { return n.name === 'lan'; })[0] || most || up[0];
	return n ? String(n.ipv4).split('/')[0] : null;
}
/* the addresses this device has on its networks beside those the path
   shows already (shown: its own node's, and each line's on that line's
   node): a router with a guest network, a VPN and a lab has one on
   each (#213), an access point may have a second on its LAN. nets:
   model.addrNets, the lines among them. -> [ { name, addr } ], each of
   a network that is up, by that network's own name and state */
function otherAddrs(nets, shown) {
	var out = [];
	(nets || []).forEach(function(n) {
		((n && n.addrs) || []).forEach(function(a) {
			var ip = String(a.addr).split('/')[0];
			if (a.up && shown.indexOf(ip) < 0) out.push({ name: a.name, addr: ip });
		});
	});
	return out;
}
/* the throughput history of a line to the internet, the main one too,
   by its interface: a failover starts the new main line's own history
   instead of continuing the old one's. ':' keeps it apart from a radio's
   (a uci section name). */
function lineKey(x) { return 'up:' + x.iface; }
function histMax(key) { return key.indexOf('up:') === 0 ? HIST_FAST : HIST_MAX; }

/* an element's own tag and attributes, or a text node's text */
function nodeSig(n) {
	if (n.nodeType !== 1) return n.nodeType + '"' + n.data;
	return '<' + n.tagName + n.getAttributeNames().map(function(a) { return ' ' + a + '=' + n.getAttribute(a); }).join('');
}

/* put freshly built nodes (Nodes only) into parent, keeping every old
   subtree that would come out the same and descending into elements whose
   own tag and attributes did not change: a poll that moves one sparkline
   replaces that sparkline, not the card around it. Old elements keep their
   listeners, so whatever a handler acts on must show in an attribute. */
function patch(parent, nodes) {
	nodes = nodes.filter(function(n) { return n != null && n !== ''; }).map(function(n) { return typeof n === 'object' ? n : document.createTextNode(String(n)); });
	var old = parent.childNodes;
	if (old.length !== nodes.length) {
		while (parent.firstChild) parent.removeChild(parent.firstChild);
		nodes.forEach(function(n) { parent.appendChild(n); });
		return;
	}
	nodes.slice().forEach(function(n, i) {
		var o = old[i];
		if (nodeSig(o) !== nodeSig(n)) parent.replaceChild(n, o);
		else if (o.nodeType === 1) patch(o, Array.prototype.slice.call(n.childNodes));
	});
}
function setW(el, pct) { var w = Math.max(0, Math.min(100, +pct || 0)).toFixed(2) + '%'; if (el.style.width !== w) el.style.width = w; }
function hueOf(mac) {
	var h = 0, s = String(mac || '');
	for (var i = 0; i < s.length; i++) h = (h * 31 + s.charCodeAt(i)) % 360;
	return h;
}

function avatar(c, small) {
	var el = E('span', { 'class': 'vt-av' + (small ? ' vt-av-sm' : '') + (c.gone || c.offline ? ' vt-av-gone' : '') }, [ icon(c.icon || 'device') ]);
	el.style.setProperty('--vt-h', hueOf(c.mac).toFixed(0));
	return el;
}

/* a client named after its address (vendor, private or MAC fallback,
   names.resolve): plainName is the name without the MAC's octets */
function madeName(c) { return !!c.plainName && c.plainName !== c.name; }

function bandBadge(band, label) {
	return E('span', { 'class': 'vt-band vt-band-' + (band || 'x') }, [ label || wifi.bandLabel(band) ]);
}

function pill(text, tone, title) {
	var el = E('span', { 'class': 'vt-pill vt-pill-' + (tone || 'muted') }, [ text ]);
	if (title) el.setAttribute('title', title);
	return el;
}

/* a pill naming a paired access point: a name up to 63 characters is cut (app.css) */
function apPill(text, title) {
	var el = pill(text, 'muted', title);
	el.classList.add('vt-pill-ap');
	/* it names the access point (Hide details for screenshots) */
	el.classList.add('vt-sens');
	return el;
}

function rateLine(down, up, cls) {
	return E('span', { 'class': 'vt-rates' + (cls ? ' ' + cls : '') }, [
		E('span', { 'class': 'vt-rate vt-rate-down', 'title': _('Download (to clients)') }, [ icon('down'), fmt.bits(down) ]),
		E('span', { 'class': 'vt-rate vt-rate-up', 'title': _('Upload (from clients)') }, [ icon('up'), fmt.bits(up) ])
	]);
}

/* a rate in few characters, so columns fit every card alike: 176, 62.2k,
   3.42M (bit/s, or B/s where the traffic reads in bytes) */
function shortBits(bps) {
	var u = [ '', 'k', 'M', 'G' ], i = 0;
	bps /= rateUnit();
	while (bps >= 1000 && i < u.length - 1) { bps /= 1000; i++; }
	return (i ? (bps >= 100 ? bps.toFixed(0) : bps >= 10 ? bps.toFixed(1) : bps.toFixed(2)) : bps.toFixed(0)) + u[i];
}

/* several rates ({ rx, tx } or null) added up; null when none is known */
function sumRates(list) {
	return list.reduce(function(out, r) { return r ? { rx: (out ? out.rx : 0) + r.rx, tx: (out ? out.tx : 0) + r.tx } : out; }, null);
}

/* a switch VLAN's ports, a line each: "LAN 2 · 2.5 Gbit/s" (model.switchOf) */
function switchLines(sw) {
	return sw.ports.map(function(p) {
		return p.label + ' · ' + (p.link === null ? fmt.DASH : !p.link ? _('down') : p.speed ? fmt.phyRate(p.speed.mbps * 1000) : _('link up'));
	});
}

function switchNote(sw) {
	return _('Switch ports of VLAN %d on %s: %s').format(sw.vlan, sw.name, switchLines(sw).join(', '));
}

function observedLink(c) {
	return _('%s link observed on a %s radio').format(c.gen, c.ap.radioGen);
}

function kv(label, value, mono) {
	return E('div', { 'class': 'vt-kv' }, [
		E('dt', {}, [].concat(label)),
		E('dd', { 'class': mono ? 'vt-mono' : '' }, [].concat(value == null || value === '' ? fmt.DASH : value))
	]);
}

/* the other paired access points that list an entry too (the model's
   ap.also and behind.also), for its details only: their names, as text */
function alsoLine(x) {
	var l = x && Array.isArray(x.also) ? x.also : [];
	return l.length ? E('small', {}, sensFmt(_('Also reported by %s'), [ sens(l.map(function(a) { return a.name; }).join(', ')) ])) : '';
}

function tileHead(ic, title, extra) {
	return E('header', { 'class': 'vt-tile-head' }, [
		E('h3', { 'class': 'vt-tile-title' }, [ icon(ic), E('span', {}, [ title ]) ]),
		E('div', { 'class': 'vt-tile-extra' }, [].concat(extra || []))
	]);
}

/* a rate axis is round in the unit its labels show: 8 bits to a step
   where the traffic reads in bytes */
function rateUnit() { return fmt.speedUnits() === 'bytes' ? 8 : 1; }
function rateCeil(v) { var k = rateUnit(); return series.niceCeil(v / k) * k; }

/* axis labels: round numbers without a trailing '.0' ('15 Mbit/s') */
function bitsLabel(v) {
	var p = fmt.bitsParts(v);
	return p.u ? String(+p.v || p.v) + ' ' + p.u : p.v;
}

/* '5 min ago' / '45 s ago' for the left end of a time axis */
function spanAgo(ms) {
	var s = Math.round(ms / 1000);
	return s >= 90 ? _('%d min ago', 'vantage').format(Math.round(s / 60)) : _('%d s ago', 'vantage').format(s);
}

/* '1 min' / '40 s' of collected history */
function spanShort(ms) {
	var s = Math.max(0, Math.round(ms / 1000));
	return s >= 60 ? _('%d min', 'vantage').format(Math.floor(s / 60)) : _('%d s', 'vantage').format(s);
}

/* Sections that fold on narrow screens; the choice is remembered per
   browser. The radios start condensed; the network path starts open
   (since 1.0.15: v1 kept it folded, so its other
   choices carry over without that one). */
var FOLD_KEY = 'vantage.fold.v2';
var FOLD_KEY_V1 = 'vantage.fold.v1';
var FOLD_DEFAULT = { radios: true, hero: false, ssids: false, chart: false, sys: false };

function readFolds() {
	var out = Object.assign({}, FOLD_DEFAULT), v = null, old = false;
	try { v = JSON.parse(window.localStorage.getItem(FOLD_KEY) || 'null'); } catch (e) { v = null; }
	if (!v || typeof v !== 'object') {
		try { v = JSON.parse(window.localStorage.getItem(FOLD_KEY_V1) || 'null'); } catch (e) { v = null; }
		old = true;
	}
	if (v && typeof v === 'object')
		Object.keys(FOLD_DEFAULT).forEach(function(k) { if (typeof v[k] === 'boolean' && !(old && k === 'hero')) out[k] = v[k]; });
	return out;
}

function writeFolds(v) {
	try { window.localStorage.setItem(FOLD_KEY, JSON.stringify(v)); } catch (e) {}
}

/* The client table's order, Wi-Fi and wired: by name until a header is
   clicked, and that pick is remembered per browser (#132: by live
   traffic the rows changed places at every poll). */
var SORT_KEY = 'vantage.sort.v1';
var SORT_COLS = { wifi: [ 'name', 'signal', 'ssid', 'rate', 'live', 'exp', 'time' ], wired: [ 'name', 'link', 'net', 'live', 'seen' ], all: [ 'name', 'link', 'net', 'live', 'seen' ] };

function readSorts() {
	var out = { wifi: { key: 'name', dir: 1 }, wired: { key: 'name', dir: 1 }, all: { key: 'name', dir: 1 } }, v = null;
	try { v = JSON.parse(window.localStorage.getItem(SORT_KEY) || 'null'); } catch (e) { v = null; }
	Object.keys(out).forEach(function(k) {
		var s = v && typeof v === 'object' ? v[k] : null;
		if (s && SORT_COLS[k].indexOf(s.key) >= 0 && (s.dir === 1 || s.dir === -1)) out[k] = { key: s.key, dir: s.dir };
	});
	return out;
}

function writeSorts(v) {
	try { window.localStorage.setItem(SORT_KEY, JSON.stringify(v)); } catch (e) {}
}

/* Hide details for screenshots: per browser, off unless turned on. With
   it on, the root has vt-private and app.css covers each vt-sens element
   (a name, an address, a MAC, an SSID) with a solid block as wide as its
   text: a blur of a short name can be read back. The firewall overview
   honours the same key (view/vantage/firewall.js). */
var PRIVATE_KEY = 'vantage.private.v1';

function readPrivate() {
	try { return window.localStorage.getItem(PRIVATE_KEY) === '1'; } catch (e) { return false; }
}

function writePrivate(on) {
	try {
		if (on) window.localStorage.setItem(PRIVATE_KEY, '1');
		else window.localStorage.removeItem(PRIVATE_KEY);
	} catch (e) {}
}

/* a value the setting covers, in a span of its own */
function sens(v) { return E('span', { 'class': 'vt-sens' }, [ v ]); }

/* a translated text with its %s and %d filled in, those given as a node
   (sens()) kept as that node: [ text, node, text ] for E()'s children */
function sensFmt(s, args) {
	var out = [], i = 0;
	String(s).split(/(%[sd%])/).forEach(function(p) {
		if (p === '%%') out.push('%');
		else if (p === '%s' || p === '%d') { var a = args[i++]; out.push(a != null && typeof a === 'object' ? a : p.format(a)); }
		else if (p) out.push(p);
	});
	return out;
}

/* While the setting is on, the tooltips that name something (on a
   vt-sens element, or one marked data-vt-tip="sens") are held in
   data-vt-title and come back when it goes off. A poll writes them
   again: an observer holds each one before the browser can show it. */
function holdTips(root, on) {
	Array.prototype.forEach.call(root.querySelectorAll(on ? '[title]' : '[data-vt-title]'), function(el) {
		if (on) {
			if (!el.classList.contains('vt-sens') && el.getAttribute('data-vt-tip') !== 'sens') return;
			el.setAttribute('data-vt-title', el.getAttribute('title'));
			el.removeAttribute('title');
			return;
		}
		/* a tooltip a poll wrote meanwhile is the newer */
		if (el.getAttribute('title') == null) el.setAttribute('title', el.getAttribute('data-vt-title'));
		el.removeAttribute('data-vt-title');
	});
}

function applyPrivate(root, on) {
	if (!root) return;
	root.classList.toggle('vt-private', on);
	if (root.vtTipWatch) { root.vtTipWatch.disconnect(); root.vtTipWatch = null; }
	holdTips(root, on);
	if (on && window.MutationObserver) {
		root.vtTipWatch = new window.MutationObserver(function() { holdTips(root, true); });
		root.vtTipWatch.observe(root, { subtree: true, childList: true, attributes: true, attributeFilter: [ 'title' ] });
	}
}

/* the switch for it, in a page's head: root() is the page's .vt-app */
function privateButton(root) {
	var btn = E('button', { 'type': 'button', 'class': 'vt-btn vt-btn-ghost vt-private-btn', 'aria-pressed': String(readPrivate()),
		'aria-label': _('Hide details for screenshots'),
		'title': _('Hide details for screenshots: cover names, addresses and SSIDs on the dashboard, not in the page header or the search'),
		'click': function() {
			var on = btn.getAttribute('aria-pressed') !== 'true';
			writePrivate(on);
			btn.setAttribute('aria-pressed', String(on));
			applyPrivate(root(), on);
		} }, [ icon('hide') ]);
	return btn;
}

/* What the Vantage theme's template hands over (data-vt-look-*): under it
   the router keeps the layouts and the chart style with the Appearance */
function lookAttr(name) {
	var root = typeof document !== 'undefined' ? document.documentElement : null;
	return (root && root.getAttribute ? root.getAttribute(name) : null) || '';
}

function lookSaves() { return lookAttr('data-vt-look-save') === 'yes'; }

/* What Customize changed and the router doesn't have yet, as the options
   it's saved in. Kept across a failed save or a reload, so Done sends
   this and nothing else: a browser's earlier picks stay its own until
   someone changes them. */
var UNSAVED_KEY = 'vantage.view.unsaved';

function readUnsaved() {
	var v = null;
	try { v = JSON.parse(window.localStorage.getItem(UNSAVED_KEY) || 'null'); } catch (e) { v = null; }
	return Array.isArray(v) ? v.filter(function(k) { return /^(chart|path|providers|layout_(wide|mid|narrow)(_wired)?)$/.test(k); }) : [];
}

function writeUnsaved(list) {
	try {
		if (list.length) window.localStorage.setItem(UNSAVED_KEY, JSON.stringify(list));
		else window.localStorage.removeItem(UNSAVED_KEY);
	} catch (e) {}
}

/* Done hands the theme what changed; true if it took it (a login that may
   save). Without it, or for any other login, it stays in this browser. */
function offerView(values, done) {
	var ev = null;
	try { ev = new CustomEvent('vantage:view-save', { detail: { values: values, done: done }, cancelable: true }); } catch (e) { ev = null; }
	return !!ev && typeof window.dispatchEvent === 'function' && !window.dispatchEvent(ev);
}

/* Tile layouts the viewer arranged, per screen class, this browser's copy
   of them and the router's; vantage.layout validates whatever comes back */
var LAYOUT_KEY = 'vantage.layout.v1';

function readLayouts() {
	var v = null;
	try { v = JSON.parse(window.localStorage.getItem(LAYOUT_KEY) || 'null'); } catch (e) { v = null; }
	var out = Object.create(null);
	if (v && typeof v === 'object' && !Array.isArray(v))
		Object.keys(v).forEach(function(k) { if (/^(wide|mid|narrow)(-wired)?$/.test(k) && Array.isArray(v[k])) out[k] = v[k]; });
	/* changed here and not saved yet: this browser's stands, until Done sends it */
	var saved = layout.decode(lookAttr('data-vt-look-layout')), unsaved = readUnsaved();
	Object.keys(saved).forEach(function(k) { if (unsaved.indexOf(layout.option(k)) >= 0) delete saved[k]; });
	return layout.merge(out, saved, lookSaves());
}

/* a login that can't save follows the router: what is the router's isn't
   this browser's to keep */
function writeLayouts(v) {
	var saved = lookSaves() ? null : layout.decode(lookAttr('data-vt-look-layout')), out = {};
	Object.keys(v).forEach(function(k) {
		if (!saved || !saved[k] || layout.encode(saved[k]) !== layout.encode(v[k])) out[k] = v[k];
	});
	try {
		if (Object.keys(out).length) window.localStorage.setItem(LAYOUT_KEY, JSON.stringify(out));
		else window.localStorage.removeItem(LAYOUT_KEY);
	} catch (e) {}
}

/* The throughput chart style the viewer picked (series.CHART_STYLES),
   this browser's copy of it and the router's */
var CHART_KEY = 'vantage.chart.v1';

function readChartStyle() {
	var v = null;
	try { v = window.localStorage.getItem(CHART_KEY); } catch (e) { v = null; }
	return series.chartPick(lookAttr('data-vt-look-chart'), v, lookSaves() && readUnsaved().indexOf('chart') < 0);
}

function writeChartStyle(v) {
	try {
		/* the default needs no entry, unless the router has another */
		if (v === series.CHART_STYLES[0] && !lookAttr('data-vt-look-chart')) window.localStorage.removeItem(CHART_KEY);
		else window.localStorage.setItem(CHART_KEY, v);
	} catch (e) {}
}

/* The network path's form, picked under Customize beside the chart
   style (#157): full, its cards as always (the default), or compact,
   every node of its branches one line. Kept as the chart style is:
   this browser's copy of it and the router's */
var PATH_KEY = 'vantage.path.v1';
var PATH_FORMS = [ 'full', 'compact' ];

/* the pick in force, as series.chartPick decides the chart style's: the
   router's first for a login that may save there, for any other only
   where this browser has none */
function lookPick(ok, saved, mine, first) {
	if (ok.indexOf(saved) >= 0 && (first || ok.indexOf(mine) < 0)) return saved;
	return ok.indexOf(mine) >= 0 ? mine : ok[0];
}

function readPathForm() {
	var v = null;
	try { v = window.localStorage.getItem(PATH_KEY); } catch (e) { v = null; }
	return lookPick(PATH_FORMS, lookAttr('data-vt-look-path'), v, lookSaves() && readUnsaved().indexOf('path') < 0);
}

function writePathForm(v) {
	try {
		/* the default needs no entry, unless the router has another */
		if (v === PATH_FORMS[0] && !lookAttr('data-vt-look-path')) window.localStorage.removeItem(PATH_KEY);
		else window.localStorage.setItem(PATH_KEY, v);
	} catch (e) {}
}

/* Which providers' tiles the page shows, picked under Customize (#308):
   up to layout.EXTRA_MAX ids, 'dns modem', or '-' for none of them. null
   before a pick: the first by id, as ever. Kept as the chart style is.
   An id this login cannot ask stays in it (grid.js, pickProvider) */
var PROVIDERS_KEY = 'vantage.providers.v1';
var PROVIDERS_FORM = /^(-|[a-z]{1,7}( [a-z]{1,7}){0,2})$/;

function readProviders() {
	var saved = lookAttr('data-vt-look-providers'), v = null;
	try { v = window.localStorage.getItem(PROVIDERS_KEY); } catch (e) { v = null; }
	if (typeof v !== 'string' || !PROVIDERS_FORM.test(v)) v = null;
	if (PROVIDERS_FORM.test(saved) && (v == null || (lookSaves() && readUnsaved().indexOf('providers') < 0))) v = saved;
	if (v == null) return null;
	return v === '-' ? [] : v.split(' ').filter(function(id, i, all) { return all.indexOf(id) === i; });
}

function encodeProviders(list) { return list.length ? list.join(' ') : '-'; }

function writeProviders(list) {
	try { window.localStorage.setItem(PROVIDERS_KEY, encodeProviders(list)); } catch (e) {}
}

/* The network path's backdrop the viewer picked (backdrop.STYLES). Under
   the Vantage theme its Appearance decides (saved for every browser on
   the router where the viewer may) and keeps the one in force in
   data-vt-backdrop; elsewhere this browser keeps it. */
var BACKDROP_KEY = 'vantage.backdrop.v1';

function readBackdrop() {
	var root = typeof document !== 'undefined' ? document.documentElement : null;
	var v = root && root.getAttribute ? root.getAttribute('data-vt-backdrop') : null;
	if (backdrop.STYLES.indexOf(v) >= 0) return v;
	try { v = window.localStorage.getItem(BACKDROP_KEY); } catch (e) { v = null; }
	return backdrop.STYLES.indexOf(v) >= 0 ? v : backdrop.STYLES[0];
}

/* a gap in a series: no sample for longer than this. A Low-power router
   left idle asks every LOW_IDLE_POLL_MS: its samples are no gaps */
function gapMs() { return lowPower() ? LOW_IDLE_POLL_MS * 1.75 : POLL_S * 3500; }

function lowPower() {
	var root = typeof document !== 'undefined' ? document.documentElement : null;
	return !!(root && root.getAttribute && root.getAttribute('data-vt-power') === 'low');
}

/* Motion when not in focus (#131; the Vantage theme's Appearance,
   data-vt-unfocused): things go on moving while another window has the
   focus */
function movesUnfocused() {
	var root = typeof document !== 'undefined' ? document.documentElement : null;
	return !!(root && root.getAttribute && root.getAttribute('data-vt-unfocused') === 'moving');
}

/* Speed units (the Vantage theme's Appearance, data-vt-units): what the
   dashboard reads its traffic in (fmt); bits unless picked otherwise */
function speedUnits() {
	var root = typeof document !== 'undefined' ? document.documentElement : null;
	return root && root.getAttribute && root.getAttribute('data-vt-units') === 'bytes' ? 'bytes' : 'bits';
}

/* Client rates (the Vantage theme's Appearance, data-vt-rates): every
   2 s where picked; else, and under another theme, every POLL_S */
function fastRates() {
	var root = typeof document !== 'undefined' ? document.documentElement : null;
	return !!(root && root.getAttribute && root.getAttribute('data-vt-rates') === '2');
}

function writeBackdrop(v) {
	/* the theme takes it (and cancels the event) */
	var ev = null;
	try { ev = new CustomEvent('vantage:backdrop-set', { detail: v, cancelable: true }); } catch (e) { ev = null; }
	if (ev && typeof window.dispatchEvent === 'function' && !window.dispatchEvent(ev)) return;
	try {
		if (v === backdrop.STYLES[0]) window.localStorage.removeItem(BACKDROP_KEY);
		else window.localStorage.setItem(BACKDROP_KEY, v);
	} catch (e) {}
}

return baseclass.extend({
	POLL_S: POLL_S,
	FAST_S: FAST_S,
	LOW_IDLE_POLL_MS: LOW_IDLE_POLL_MS,
	WINDOW_MS: WINDOW_MS,
	HIST_MAX: HIST_MAX,
	HIST_FAST: HIST_FAST,
	PORT_HOSTS: PORT_HOSTS,
	NETS_SHOWN: NETS_SHOWN,
	COPIED_MS: COPIED_MS,
	STEP_DOTS: STEP_DOTS,
	SVGNS: SVGNS,
	ICONS: ICONS,
	CHECK_ICONS: CHECK_ICONS,
	PATH_FORMS: PATH_FORMS,
	unitPx: unitPx,
	reducedMotion: reducedMotion,
	vantageTheme: vantageTheme,
	svgRoot: svgRoot,
	svgPath: svgPath,
	svgRect: svgRect,
	icon: icon,
	signalGlyph: signalGlyph,
	fadeFill: fadeFill,
	dirKey: dirKey,
	dirArrow: dirArrow,
	pos: pos,
	sparkline: sparkline,
	fillBar: fillBar,
	txt: txt,
	setClass: setClass,
	setTitle: setTitle,
	setOptTitle: setOptTitle,
	lineAddr: lineAddr,
	lanAddr: lanAddr,
	otherAddrs: otherAddrs,
	lineKey: lineKey,
	histMax: histMax,
	nodeSig: nodeSig,
	patch: patch,
	setW: setW,
	hueOf: hueOf,
	avatar: avatar,
	madeName: madeName,
	bandBadge: bandBadge,
	pill: pill,
	apPill: apPill,
	rateLine: rateLine,
	shortBits: shortBits,
	sumRates: sumRates,
	switchLines: switchLines,
	switchNote: switchNote,
	observedLink: observedLink,
	kv: kv,
	alsoLine: alsoLine,
	tileHead: tileHead,
	rateUnit: rateUnit,
	rateCeil: rateCeil,
	bitsLabel: bitsLabel,
	spanAgo: spanAgo,
	spanShort: spanShort,
	readFolds: readFolds,
	writeFolds: writeFolds,
	readSorts: readSorts,
	writeSorts: writeSorts,
	PRIVATE_KEY: PRIVATE_KEY,
	readPrivate: readPrivate,
	sens: sens,
	sensFmt: sensFmt,
	applyPrivate: applyPrivate,
	privateButton: privateButton,
	lookAttr: lookAttr,
	lookSaves: lookSaves,
	lookPick: lookPick,
	readUnsaved: readUnsaved,
	writeUnsaved: writeUnsaved,
	offerView: offerView,
	readLayouts: readLayouts,
	writeLayouts: writeLayouts,
	readChartStyle: readChartStyle,
	writeChartStyle: writeChartStyle,
	readPathForm: readPathForm,
	writePathForm: writePathForm,
	readProviders: readProviders,
	encodeProviders: encodeProviders,
	writeProviders: writeProviders,
	BACKDROP_KEY: BACKDROP_KEY,
	readBackdrop: readBackdrop,
	writeBackdrop: writeBackdrop,
	gapMs: gapMs,
	lowPower: lowPower,
	movesUnfocused: movesUnfocused,
	speedUnits: speedUnits,
	fastRates: fastRates
});
