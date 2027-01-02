#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Derive the licence of a linux-firmware package from WHENCE.
#
# usage: whence-licenses.sh [--strict] <linux-firmware source dir> <install dir>
#
# The per-file SPDX identifiers come from check_whence.py --list-licenses of
# the linux-firmware source, the upstream parser of WHENCE. Every regular
# file below the install directory is matched by content against the files
# WHENCE lists. Prints the SPDX expression covering the matched files:
#
#     License: <expression>

strict=
if [ "$#" -gt 2 ] && [ "$1" = "--strict" ]; then
	strict=1
	shift
fi
if [ "$#" -ne 2 ]; then
	echo "usage: ${0##*/} [--strict] <linux-firmware source dir> <install dir>" >&2
	exit 2
fi
src=$1
inst=$2

tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT INT TERM

# path<TAB>spdx of every File and RawFile entry of WHENCE
( cd "$src" && python3 check_whence.py --list-licenses 2>"$tmp/cw.err" ) > "$tmp/list" || {
	cat "$tmp/cw.err" >&2
	exit 1
}
cut -f1,2 "$tmp/list" > "$tmp/entries"

# digest<TAB>path of the regular files below the install directory
( cd "$inst" && find . -type f -printf '%P\n' |
	while IFS= read -r p; do
		printf '%s\t%s\n' "$(sha256sum "$p" | cut -c1-64)" "$p"
	done ) > "$tmp/inst"

# size<TAB>path of the regular files below the install directory
( cd "$inst" && find . -type f -printf '%s\t%P\n' ) > "$tmp/inst.size"

# size<TAB>path of the files below the linux-firmware source
( cd "$src" && find . -type f -printf '%s\t%P\n' ) > "$tmp/src.size"

# path of the listed source files whose size matches an installed file
awk -F'\t' -v is="$tmp/inst.size" -v es="$tmp/entries" '
	FILENAME == is { isz[$1] = 1; next }
	FILENAME == es { listed[$1] = 1; next }
	{
		path = substr($0, index($0, "\t") + 1)
		if (($1 in isz) && (path in listed))
			print path
	}' "$tmp/inst.size" "$tmp/entries" "$tmp/src.size" > "$tmp/cand.paths"

# digest<TAB>path of the candidate source files
( cd "$src" &&
	while IFS= read -r p; do
		printf '%s\t%s\n' "$(sha256sum "$p" | cut -c1-64)" "$p"
	done < "$tmp/cand.paths" ) > "$tmp/cand"

awk -F'\t' -v strict="$strict" -v prog="${0##*/}" '
	function basename(p,	a, n) {
		n = split(p, a, "/")
		return a[n]
	}
	function suffix_of(name, path,	s, t) {
		s = "/" name
		t = "/" path
		return length(t) <= length(s) && substr(s, length(s) - length(t) + 1) == t
	}
	FILENAME == ARGV[1] {
		cpath[$1, ++c[$1]] = $2
		next
	}
	FILENAME == ARGV[2] {
		spdx[$1] = $2
		next
	}
	{
		name = $2
		m = c[$1]
		if (!m) {
			printf "%s: %s: not listed in WHENCE\n", prog, name > "/dev/stderr"
			nprob++
			next
		}
		n = 0
		for (i = 1; i <= m; i++)
			if (suffix_of(name, cpath[$1, i]))
				sel[++n] = i
		if (!n)
			for (i = 1; i <= m; i++)
				if (basename(cpath[$1, i]) == basename(name))
					sel[++n] = i
		if (!n)
			for (i = 1; i <= m; i++)
				sel[++n] = i
		for (j = 1; j <= n; j++) {
			v = spdx[cpath[$1, sel[j]]]
			if (v == "") {
				printf "%s: %s: no SPDX identifier in WHENCE\n", prog, name > "/dev/stderr"
				nprob++
			} else
				vals[v] = 1
		}
	}
	END {
		n = 0
		for (v in vals)
			list[++n] = v
		for (i = 2; i <= n; i++) {
			x = list[i]
			for (j = i - 1; j >= 1 && list[j] > x; j--)
				list[j + 1] = list[j]
			list[j + 1] = x
		}
		if (nprob && strict)
			exit 1
		expr = ""
		for (i = 1; i <= n; i++) {
			v = list[i]
			if (index(v, " "))
				v = "(" v ")"
			expr = (i == 1) ? v : expr " AND " v
		}
		print "License: " expr
		exit 0
	}' "$tmp/cand" "$tmp/entries" "$tmp/inst"
