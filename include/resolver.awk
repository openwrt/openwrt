#!/usr/bin/awk -f
# Resolve underspecified image builder package specs into concrete apk package
# names.
#
# Usage (from the image builder Makefile):
#   $(APK) query \
#       --fields name,provider-priority,provides,tags \
#       --match tags 'openwrt:abiversion=*' | \
#   awk \
#       -f $(PATH_TO_SCRIPT)/resolver.awk \
#       -v packages="$(BUILD_PACKAGES)" \
#       -v RS=
#
# Input:
#   packages - space separated package specs, "name" or "name=version".
#   stdin    - apk query output in paragraph mode (RS=), one package per
#              paragraph, fields in query order:
#
#              Name: <name><abi>
#              Provider-Priority: <n>               optional
#              Provides: <alias>[abi][=<ver>] ...   optional
#              Tags: openwrt:abiversion=<abi>       always present via --match
#
#   A token ending in ":" is a field label; apk package names never contain ":"
#   so provides entries cannot be mistaken for labels. Labels are matched case-
#   insensitively.
#
# Output:
#   One line of space separated specs. Resolution rules:
#
#   - Unpinned requests (<name>) pass through unchanged. apk's solver matches
#     bare provides and applies provider-priority itself.
#   - A pinned request (<name>=<version>) matching a real package name is
#     emitted as <name>[<abi>]=<version> (the ABI suffix comes from the
#     package's own tag). Multiple matches with different ABIs result in an
#     error.
#   - A pinned request matching only a provides alias is emitted as
#     <alias>[<abi>]=<version>, using the ABI suffix of the provider with the
#     highest provider-priority (mirroring apk's solver choice). Multiple
#     matches with different ABIs result in an error.
#   - A pinned request that cannot be resolved passes through as
#     <name>=<version> so apk can decide what to do with it.
#
# NB: unused arguments prefixed with an underscore are function-scoped variables
#     there so they don't overwrite globals with the same names.
#
# Copyright (C) 2026 OpenWrt.org
#
# SPDX-License-Identifier: GPL-2.0-only

# Remove a trailing ABI suffix from a name if present.
function strip_abi(name, abi) {
	if ( \
		abi != "" && length(name) > length(abi) && \
		substr(name, length(name) - length(abi) + 1) == abi \
	) {
		name = substr(name, 1, length(name) - length(abi))
		# Provider might have a different naming format from the base name, so
		# check for an extra dash.
		if (name ~ /-$/ ) {
			name = substr(name, 1, length(name) - 1)
		}
		return name
	}

	return name
}

# Remove ABI prefix if any
function normalize_abi(abi) {
	if (length(abi) > 1 && abi ~ /^-/) {
		return substr(abi, 2, length(abi) - 1)
	}

	return abi
}

# Add provider to state if it's a new one or update state if it's a higher
# priority one.
function map_provider(state, base_full, name, name_full, abi, priority, _idx) {
	if (name in state["idx"] && abi in state["idx"][name]) {
		if (priority > state["priorities"][name][abi]) {
			state["priorities"][name][abi] = priority
			# Update the actual provider to the one with the higher priority
			_idx = state["idx"][name][abi]
			state["providers"][name][_idx]["base"] = base_full
		}
		return
	}

	state["nprovider"][name] = name in state["nprovider"] ? state["nprovider"][name] + 1 : 0
	state["idx"][name][abi] = state["nprovider"][name]
	state["priorities"][name][abi] = priority
	_idx = state["nprovider"][name]
	state["providers"][name][_idx]["base"] = base_full
	state["providers"][name][_idx]["name"] = name_full
}

# Print provider if it's in state and the only one, otherwise print an error.
#
# Results:
#   0: provider not found
#   1: provider printed
#   2: ambiguous providers
function print_provider(state, name, versions, _idx, _base, _name_full) {
	if (!(name in state["providers"])) {
		return 0
	}

	if (state["nprovider"][name] == 0) {
		printf "%s=%s ", state["providers"][name][0]["name"], versions[name]
		return 1
	}

	print "ERROR: unable to select packages:" > "/dev/stderr"
	printf "  %s (ambiguous packages):\n", name > "/dev/stderr"
	for (_idx = 0; _idx <= state["nprovider"][name]; _idx++) {
		_base = state["providers"][name][_idx]["base"]
		_name_full = state["providers"][name][_idx]["name"]
		printf "    candidate: %s=%s provides %s\n", \
			_base, versions[name], _name_full > "/dev/stderr"
	}

	return 2
}

# Parse the requested specs. versions[name] = requested version, "" when
# unpinned. npinned counts packages with an explicit version and doubles as the
# main rule pattern so record parsing is skipped entirely when none are pinned.
BEGIN {
	nitems = split(packages, items, " ")

	for (idx = 1; idx <= nitems; idx++) {
		split(items[idx], pair, "=")
		if (pair[1] == "") {
			continue
		}
		versions[pair[1]] = pair[2]
		if (pair[2] != "") {
			npinned++
		}
	}
}

# Parse one paragraph per ABI-tagged package. Only run when at least one package
# is pinned.
npinned {
	name_full = $2
	priority = 0
	abi = ""

	# ABI tag: scan the tags section backwards from end of record. The section
	# is last, but the tag's position among other tags is not guaranteed, so do
	# not assume $NF.
	for (idx = NF; idx >= 3; idx--) {
		if (tolower($idx) == "tags:") {
			break
		}

		if ($idx ~ /^openwrt:abiversion=/) {
			split($idx, parts, "=")
			abi = parts[2]
			nabi = normalize_abi(abi)
		}
	}

	# Provides: everything after "Name:" up to the "Tags:" label. The
	# "provides:" line may be absent, in which case exit immediately. Build the
	# alias -> concrete name map:
	#   base alias       -> base alias + abi (suffixed form)
	#   already suffixed -> itself           (no double suffix)
	#
	# Keep the highest provider-priority per alias so the emitted name matches
	# the provider apk's solver would select.
	for (idx = 3; idx <= NF; idx++) {
		if (tolower($idx) == "tags:") {
			break
		}

		if ($idx ~ /:$/) {
			if (tolower($idx) == "provider-priority:") {
				priority = $(idx + 1) + 0
				# Skip the value so it is not parsed as a provides entry
				idx++
			}
			continue
		}

		prov_full = $idx
		# Filter out virtual providers
		if (prov_full !~ /=/) {
			continue
		}

		sub(/=.*/, "", prov_full)
		prov = strip_abi(prov_full, abi)
		map_provider(providers, name_full, prov, prov_full, nabi, priority)
		if (prov != prov_full) {
			map_provider(providers, name_full, prov_full, prov_full, nabi, priority)
		}
	}

	# A pinned request that names a real package directly. Use the same state
	# for both base names and providers so duplicate providers end up in the
	# same map.
	name = strip_abi(name_full, abi)
	map_provider(providers, name_full, name, name_full, nabi, priority)
}

# Print results:
#   unpinned                     -> pass through, apk resolves bare provides
#   pinned, found one package    -> <name><abi>=<version>
#   pinned, found multiple package ABIs -> show error
#   pinned, found one provider   -> highest-priority <provider><abi>=<version>
#   pinned, found multiple provider ABIs -> show error
#   pinned, unknown              -> pass through, apk decides what to do
END {
	ret = 0
	for (name in versions) {
		if (versions[name] == "") {
			printf "%s ", name
			continue
		}

		res = print_provider(providers, name, versions)
		if (res == 1) {
			continue
		}

		# Set exit code but continue to allow multiple errors to be printed.
		if (res > 1) {
			ret = res
			continue
		}

		printf "%s=%s ", name, versions[name]
	}

	printf "\n"
	exit ret
}
