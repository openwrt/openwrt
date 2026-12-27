/* Vantage theme - Text size (Appearance; #208).

   Every length of the theme and of the dashboard is in rem, and the root's
   font size is the browser's own text size times the size picked under
   Appearance (vantage.css, html): one number scales the page. What CSS
   cannot scale is the window's width in a media condition: (max-width:
   720px) asks about the window in pixels, whatever the size of the text.
   This file multiplies those conditions by the same number, so a window
   of 1440 px at twice the size is laid out as one of 720 px at the
   normal size, twice as large: the phone's layout where the desktop's no
   longer fits. Only the theme's own stylesheets and the sheets handed to
   adopt() (the dashboard's), never another app's.

   Loaded in the head after the stylesheet, so the first paint is right.
   window.vantageText:
     apply()        after the size changed (Appearance does)
     adopt(sheet)   a constructed stylesheet whose conditions scale too
     media(query)   as matchMedia: `matches`, and "change" listeners that
                    also hear a change of the size */
(function (w, d) {
	'use strict';
	var adopted = [], lists = [], first = typeof Map === 'function' ? new Map() : null, k = 1;

	/* the root's font size over the 16 px every length was drawn for */
	function scale() {
		var px = parseFloat(w.getComputedStyle(d.documentElement).fontSize);
		return px > 0 ? px / 16 : 1;
	}
	function scaled(text) {
		return k === 1 ? text : text.replace(/(\d*\.?\d+)px/g, function (m, n) { return +(n * k).toFixed(2) + 'px'; });
	}
	function walk(rules) {
		for (var i = 0; i < rules.length; i++) {
			var r = rules[i];
			if (r.media && r.cssRules) {
				if (!first.has(r)) first.set(r, r.media.mediaText);
				var text = scaled(first.get(r));
				if (r.media.mediaText !== text) r.media.mediaText = text;
			}
			if (r.cssRules) walk(r.cssRules);
		}
	}
	function apply() {
		k = scale();
		if (first) [].slice.call(d.styleSheets).filter(function (s) {
			return /\/luci-static\/vantage\/[^\/?]+\.css(\?|$)/.test(s.href || '');
		}).concat(adopted).forEach(function (s) {
			try { walk(s.cssRules); } catch (e) {}
		});
		lists.forEach(function (again) { again(); });
	}
	function media(query) {
		var heard = [], list = null, was = null;
		function tell() {
			was = list.matches;
			heard.forEach(function (f) { f({ matches: was, media: query }); });
		}
		function again() {
			var text = scaled(query);
			if (list && list.media === text) return;
			if (list && list.removeEventListener) list.removeEventListener('change', tell);
			list = w.matchMedia(text);
			if (list.addEventListener) list.addEventListener('change', tell);
			if (was !== null && was !== list.matches) tell();
			was = list.matches;
		}
		again();
		lists.push(again);
		return {
			get matches() { return list.matches; },
			addEventListener: function (type, f) { if (type === 'change') heard.push(f); }
		};
	}

	w.vantageText = {
		apply: apply,
		adopt: function (sheet) { if (sheet && adopted.indexOf(sheet) < 0) adopted.push(sheet); apply(); },
		media: media
	};
	function again() { if (scale() !== k) apply(); }
	/* a narrow window holds the size down (vantage.css): the number moves with its width */
	w.addEventListener('resize', again);
	/* and the browser's own text size can change under an open page, with
	   no resize: a box one rem wide (vantage.css, .vt-rem) is as wide as
	   the number says, in the body once there is one */
	function watch() {
		var box = d.createElement('span');
		box.className = 'vt-rem';
		new w.ResizeObserver(again).observe(d.body.appendChild(box));
	}
	if (w.ResizeObserver) { if (d.body) watch(); else d.addEventListener('DOMContentLoaded', watch); }
	apply();
})(window, document);
