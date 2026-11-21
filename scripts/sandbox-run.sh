#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Copyright (C) 2026 John Crispin <john@phrozen.org>
#
# Run the make of one package and build variant in a sandbox. The sandbox
# sees the declared build dependencies only, as dev packages that apk
# installs. This script is the trusted side: it fills the sandbox, it checks
# the results, and it takes them out of the sandbox.
#
# Usage: sandbox-run.sh <make command> <target>
# Environment: SB_ID SB_SUBDIR SB_VARIANT SB_DEPS SB_DIR SB_TOPDIR SB_CROSS
#              SB_STAGING_DIR SB_BUILD_DIR SB_TMP_DIR SB_HOST_DIR SB_DL_DIR
#              SB_HOSTPKG_DIR SB_HOST_BUILD_DIR
#              SB_SIGN_KEY
#              SB_DL_TIMEOUT (seconds for the download step, default 3600)

set -e -o pipefail

host_root_dirs="usr bin sbin lib lib32 lib64 libx32 etc opt"
setup_error=125

# The sandbox sees the system directories of the host and the tree, all of
# them read-only. It does not see the home directory or other trees.
root_args_set() {
	local entry real

	args=(--tmpfs /)
	for entry in $host_root_dirs; do
		if [ -L "/$entry" ]; then
			args+=(--symlink "$(readlink "/$entry")" "/$entry")
		elif [ -d "/$entry" ]; then
			args+=(--ro-bind "/$entry" "/$entry")
		fi
	done
	args+=(
		--dev /dev
		--proc /proc
		--tmpfs /tmp
		--tmpfs /var/tmp
		--tmpfs "$HOME"
		--ro-bind "$SB_TOPDIR" "$SB_TOPDIR"
	)
	# A src-link feed is a link to a directory outside of the tree. If the
	# sandbox cannot see a feed, the scan loses its packages without an
	# error, so this is an error of the setup and not of a package.
	for entry in "$SB_TOPDIR"/feeds/*; do
		[ -L "$entry" ] || continue
		# A feed name is a word. The names with a dot are index files.
		case "${entry##*/}" in *.*) continue ;; esac
		real="$(readlink -m "$entry")"
		[ -d "$real" ] && [ -r "$real" ] && [ -x "$real" ] || {
			echo "sandbox: cannot read the feed $entry -> $(readlink "$entry")" >&2
			exit "$setup_error"
		}
		args+=(--ro-bind "$real" "$real")
	done
}

# The metadata scan and the prerequisite check run the Makefile of a
# package. They need no network, and what they write to the tmp directory
# is not kept. The scripts of the packages in a root file system need write
# access to that directory only.
case "$1" in
--scan|--rootfs)
	: "${SB_TOPDIR:?}"
	root_args_set
	mkdir -p "$SB_TOPDIR/tmp"
	args+=(--overlay-src "$SB_TOPDIR/tmp" --tmp-overlay "$SB_TOPDIR/tmp")
	if [ "$1" = --rootfs ]; then
		args+=(--bind "$2" "$2")
		shift
	fi
	shift
	exec bwrap "${args[@]}" --unshare-net --unshare-pid --unshare-ipc \
		--die-with-parent --chdir "$PWD" "$@"
	;;
esac

: "${SB_ID:?}" "${SB_SUBDIR:?}" "${SB_DIR:?}" "${SB_TOPDIR:?}"
: "${SB_STAGING_DIR:?}" "${SB_BUILD_DIR:?}" "${SB_TMP_DIR:?}"
: "${SB_HOST_DIR:?}" "${SB_DL_DIR:?}" "${SB_HOSTPKG_DIR:?}" "${SB_HOST_BUILD_DIR:?}"

# The make target is the last argument that is not a variable assignment.
# The build system adds "SILENT=" behind the target if BUILD_LOG is set.
target_index=$#
while [ "$target_index" -gt 1 ]; do
	case "${!target_index}" in
	*=*) target_index=$((target_index - 1)) ;;
	*) break ;;
	esac
done
target="${!target_index}"
make_cmd=("${@:1:$((target_index - 1))}" "${@:$((target_index + 1))}")

apk="$SB_HOST_DIR/bin/apk"
priv="$SB_DIR/$SB_ID"
repo="$SB_DIR/repo"
base="$SB_DIR/base"
bin_dir="$SB_TOPDIR/bin"
dl_dir="$(readlink -f "$SB_DL_DIR")"
dev_name="$SB_ID-dev"
layers="staging hostpkg build hostbuild tmp bin dl"
core_version_owners="package/base-files package/libs/toolchain package/kernel/linux"
dl_timeout="${SB_DL_TIMEOUT:-3600}"
violations=0
time_last="${EPOCHREALTIME/./}"

log() {
	echo "sandbox[$SB_ID]: $*" >&2
}

fail() {
	log "$*"
	exit 1
}

violation() {
	log "violation: $*"
	echo "$SB_ID: $*" >> "$SB_DIR/violations.log"
	violations=$((violations + 1))
}

time_log() {
	local now="${EPOCHREALTIME/./}"

	echo "$SB_ID $target $1 $(((now - time_last) / 1000))" >> "$SB_DIR/time.log"
	time_last="$now"
}

lock_take() {
	exec 8>"$SB_DIR/.lock"
	flock 8
}

lock_take_shared() {
	exec 8>"$SB_DIR/.lock"
	flock -s 8
}

lock_release() {
	exec 8>&-
}

# The names that the source package can use, from the package metadata.
# Line format: "apk <name>" for a binary package, "info <name>" for a name
# with files in pkginfo.
names_list() {
	local makefile

	makefile="$(readlink -f "$SB_TOPDIR/$SB_SUBDIR")/Makefile"
	awk -v top="$SB_TOPDIR/" -v subdir="$SB_SUBDIR/Makefile" -v real="${makefile#"$(readlink -f "$SB_TOPDIR")"/}" '
		function flush() {
			if (name == "")
				return
			sep = (abi != "" && name !~ /^kmod-/ && name ~ /[0-9]$/) ? "-" : ""
			print "apk " name (name ~ /^kmod-/ ? "" : sep abi)
			print "info " name
			print "pkg " name
			name = ""
			abi = ""
		}
		/^Source-Makefile: / { flush(); own = ($2 == subdir || $2 == real) }
		!own { next }
		/^Package: / { flush(); name = $2 }
		/^ABI-Version: / { abi = $2 }
		/^Provides: / {
			for (i = 2; i <= NF; i++) {
				sub(/^@/, "", $i)
				print "info " $i
			}
		}
		END { flush() }
	' "$SB_TMP_DIR/.packageinfo" > "$priv/names.tmp"

	# The Makefile hides the kernel package from the metadata scan.
	[ "$SB_SUBDIR" != package/kernel/linux ] ||
		printf '%s\n' "apk kernel" "info kernel" "pkg kernel" "info kernel-any" >> "$priv/names.tmp"

	sort -u "$priv/names.tmp" > "$priv/names"
	rm -f "$priv/names.tmp"
}

name_allowed() {
	grep -qxF "$1 $2" "$priv/names"
}

# The ABI version of a package can depend on the configuration, and the
# package metadata does not have that value. Take a name that starts with a
# package name of this source package, if no package of the metadata has
# that name and no package has a longer name that it starts with.
apk_name_allowed() {
	local name="$1" pkg own=

	name_allowed apk "$name" && return 0
	name_allowed pkg "$name" && return 0
	while read -r _ pkg; do
		[ "${name#"$pkg"}" != "$name" ] && [ "${#pkg}" -gt "${#own}" ] && own="$pkg"
	done < <(grep '^pkg ' "$priv/names")
	[ -n "$own" ] || return 1

	! awk -v name="$name" -v own_length="${#own}" '
		function check() {
			if (pkg == "")
				return
			if (pkg == name || pkg abi == name || pkg "-" abi == name)
				taken = 1
			if (index(name, pkg) == 1 && length(pkg) > own_length)
				taken = 1
			abi = ""
		}
		/^Package: / { check(); pkg = $2 }
		/^ABI-Version: / { abi = $2 }
		END { check(); exit !taken }
	' "$SB_TMP_DIR/.packageinfo"
}

# The build variants of one source package install the same paths. The
# last variant that builds owns the path, as in a build without a sandbox.
# 1: path in a dev package
variant_owns() {
	local path="$1" name

	[ -n "$variants_known" ] || variants="$(grep -lxF "$SB_SUBDIR" "$repo"/*.subdir 2>/dev/null |
		sed 's|.*/||; s|\.subdir$||' | grep -vxF "$dev_name" || true)"
	variants_known=1
	for name in $variants; do
		path="$path" awk '
			substr($0, index($0, " ") + 1) == ENVIRON["path"] { found = 1; exit }
			END { exit !found }
		' "$repo/$name.files" && return 0
	done
	return 1
}

# The base is the content of the staging directory before the first package
# build. It must not hold files of a package, because every sandbox sees it.
base_create() {
	[ -d "$base" ] && return
	lock_take
	if [ ! -d "$base" ]; then
		[ -z "$(ls "$SB_STAGING_DIR/packages" 2>/dev/null)" ] ||
			fail "$SB_STAGING_DIR holds package files, remove it and build_dir first"
		rm -rf "$base.tmp"
		cp -a "$SB_STAGING_DIR" "$base.tmp"
		mv "$base.tmp" "$base"
	fi
	lock_release
}

# The dependencies of the source packages form cycles, because they include
# the runtime dependencies. Make drops one edge of a cycle, and the package
# then builds before that dependency. In a clean build, the dev package of
# that dependency does not exist yet. In a later build it exists, and its
# closure holds this package. Both cases must give the same sandbox.
deps_available() {
	local dep

	for dep in $SB_DEPS; do
		if [ -f "$repo/$dep.apk" ] && ! grep -qxF "$dev_name" "$repo/$dep.closure"; then
			echo "$dep"
		else
			echo "$SB_ID: $dep" >> "$SB_DIR/dropped-deps.log"
		fi
	done
}

closure_list() {
	local dep

	for dep in $deps; do
		echo "$dep"
		cat "$repo/$dep.closure"
	done | sort -u
}

# The files below pkginfo and the root directory have more than one writer
# by design: the providers of one virtual name, and packages that conflict
# at run time. Every other file must come from one dev package only.
closure_conflicts_check() {
	local closure="$1" name

	# A path can hold spaces, so the path is the first field of a line
	# with tabs between the fields.
	for name in $closure; do
		awk -v name="$name" -v subdir="$(cat "$repo/$name.subdir" 2>/dev/null || echo "$name")" '{
			space = index($0, " ")
			print substr($0, space + 1) "\t" substr($0, 1, space - 1) "\t" name "\t" subdir
		}' "$repo/$name.files"
	done | { grep -v -e '^\./target/pkginfo/' -e '^\./target/root-[^/]*/' || true; } |
		LC_ALL=C sort -t "$(printf '\t')" -k1,1 -k3,3 | awk -F '\t' '
			$1 == path && $2 != hash && $4 != subdir { print path ": " owner " and " $3; bad = 1 }
			{ path = $1; hash = $2; owner = $3; subdir = $4 }
			END { exit bad }
		' > "$priv/deps.conflicts" && return

	while read -r name; do
		violation "build dependencies ship different files: $name"
	done < "$priv/deps.conflicts"
	fail "the dev packages of the build dependencies are in conflict"
}

# apk gives every file of a dev package the same time, so that the package
# does not change if its content does not change. Make can then not see that
# a file of a build dependency changed. The hash of the dev packages shows
# it: if it changes, build the package again from the start.
stamps_drop() {
	find "$priv/build" "$priv/hostbuild" -maxdepth 4 -type f \
		\( -name '.prepared*' -o -name '.configured*' -o -name '.built' \) -delete
}

deps_populate() {
	local closure key name dir

	closure="$(closure_list)"
	key="$(for name in $closure; do echo "$name $(cat "$repo/$name.ifhash")"; done | sha256sum)"
	[ "$key" = "$(cat "$priv/deps.key" 2>/dev/null)" ] && return

	[ ! -f "$priv/deps.key" ] || stamps_drop
	rm -rf "$priv/deps" "$priv/deps.key"
	mkdir -p "$priv/deps"
	if [ -n "$closure" ]; then
		closure_conflicts_check "$closure"
		lock_take_shared
		for name in $closure; do
			dir="$(store_dir "$name")"
			[ -n "$dir" ] && [ -d "$dir" ] || fail "no unpacked dev package $name"
			cp -alf "$dir/." "$priv/deps/"
		done
		lock_release
	fi
	echo "$key" > "$priv/deps.key"
}

# apk unpacks each dev package once. The sandbox of a consumer gets hard
# links to these files, because a copy of every build dependency for every
# package takes most of the disk space of a build. The files are a lower
# layer of an overlay, so no build can write to them.
# 1: dev package name
store_dir() {
	local name="$1" hash dir

	read -r hash _ < "$repo/$name.sha256"
	dir="$SB_DIR/store/$name-$hash"
	if [ ! -d "$dir" ]; then
		rm -rf "$dir.$$"
		mkdir -p "$dir.$$"
		"$apk" extract --allow-untrusted --destination "$dir.$$" "$repo/$name.apk" \
			> "$priv/deps.log" 2>&1 || {
				cat "$priv/deps.log" >&2
				fail "apk failed to unpack the dev package $name"
			}
		mv -T "$dir.$$" "$dir" 2>/dev/null || rm -rf "$dir.$$"
	fi
	echo "$dir"
}

# 1: "net" for a sandbox with network access, 2: make target
sandbox_exec() {
	local net="$1" goal="$2" layer real jobserver args

	root_args_set
	mkdir -p "$priv/deps/target" "$priv/deps/hostpkg" "$SB_HOSTPKG_DIR"
	args+=(
		--overlay-src "$base"
		--overlay-src "$priv/deps/target"
		--overlay "$priv/staging" "$priv/staging.work" "$SB_STAGING_DIR"
		--overlay-src "$SB_HOSTPKG_DIR"
		--overlay-src "$priv/deps/hostpkg"
		--overlay "$priv/hostpkg" "$priv/hostpkg.work" "$SB_HOSTPKG_DIR"
	)

	for layer in build hostbuild tmp bin dl; do
		case "$layer" in
		build) real="$SB_BUILD_DIR" ;;
		hostbuild) real="$SB_HOST_BUILD_DIR" ;;
		tmp) real="$SB_TMP_DIR" ;;
		bin) real="$bin_dir" ;;
		dl) real="$dl_dir" ;;
		esac
		mkdir -p "$real"
		if [ "$layer" = dl ] && [ -z "$net" ]; then
			args+=(--ro-bind "$real" "$real")
			continue
		fi
		args+=(
			--overlay-src "$real"
			--overlay "$priv/$layer" "$priv/$layer.work" "$real"
		)
	done

	for real in "$SB_TOPDIR/key-build" "$SB_TOPDIR/private-key.pem"; do
		[ -e "$real" ] && args+=(--ro-bind /dev/null "$real")
	done

	jobserver="$(echo "$MAKEFLAGS" | sed -n 's/.*--jobserver-auth=fifo:\([^ ]*\).*/\1/p')"
	[ -n "$jobserver" ] && args+=(--bind "$jobserver" "$jobserver")

	if [ -n "$BUILD_TIME_LOG" ]; then
		real="$BUILD_TIME_LOG"
		[ "${real#/}" = "$real" ] && real="$SB_TOPDIR/$real"
		touch "$real"
		args+=(--bind "$real" "$real")
	fi

	args+=(
		--unshare-pid
		--unshare-ipc
		--die-with-parent
		--chdir "$PWD"
	)

	if [ -z "$net" ]; then
		# Package managers wait and retry when the network is down. In
		# offline mode they fail at once.
		bwrap "${args[@]}" --unshare-net \
			--setenv npm_config_offline true \
			--setenv CARGO_NET_OFFLINE true \
			--setenv GOPROXY off \
			--setenv PIP_NO_INDEX 1 \
			"${make_cmd[@]}" "$goal"
		return
	fi

	real="$(readlink -f /etc/resolv.conf)"
	[ "${real#/etc/}" = "$real" ] && [ -f "$real" ] && args+=(--ro-bind "$real" "$real")
	timeout --kill-after=60 "$dl_timeout" bwrap "${args[@]}" "${make_cmd[@]}" "$goal" || {
		local ret=$?

		[ "$ret" != 124 ] || log "the download step did not end in $dl_timeout seconds"
		return "$ret"
	}
}

# The kernel creates the overlay work directory without any permission bit,
# and "rm -rf" of the build directory fails on it.
workdir_fix() {
	local layer

	for layer in $layers; do
		chmod -R u+rwx "$priv/$layer.work" 2>/dev/null || true
	done
}

# The clean targets of a package remove the files that its lists name. A
# build can leave other files in its layers, for example the cache of a
# tool or the files of an earlier build that failed. They are private to
# the package, so drop them all.
layers_clean() {
	local layer

	for layer in staging hostpkg tmp; do
		rm -rf "$priv/$layer" "$priv/$layer.work"
		mkdir -p "$priv/$layer" "$priv/$layer.work"
	done
}

# A new file in the download directory must have its sha256 in the files of
# the feed of the package or of the build system. A value that a build
# computes is not a pin: the hash must be in the text that a reviewer reads.
# A file with the hash of another package of the feed is the file that this
# other package expects.
# 1: file in the upper layer of the download directory
dl_pinned() {
	local hash source="$SB_TOPDIR/package" feed

	if ! core_package; then
		feed="${SB_SUBDIR#package/feeds/}"
		source="$(readlink -f "$SB_TOPDIR/feeds/${feed%%/*}")"
	fi
	read -r hash _ < <(sha256sum "$1")
	grep -rqsF --exclude-dir=.git "$hash" "$source" "$SB_TOPDIR/include"
}

# A downloaded file is final: a package cannot replace a file that another
# package or an earlier build put into the download directory.
dl_export() {
	local file

	while read -r file; do
		if [ -f "$priv/dl/$file" ] && [ ! -L "$priv/dl/$file" ] && [ ! -e "$dl_dir/$file" ]; then
			if dl_pinned "$priv/dl/$file"; then
				mkdir -p "$(dirname "$dl_dir/$file")"
				mv "$priv/dl/$file" "$dl_dir/$file"
				echo "$SB_ID: ${file#./}" >> "$SB_DIR/dl-owners.log"
				continue
			fi
			violation "downloaded a file without a hash in its Makefile: dl/${file#./}"
		elif [ -c "$priv/dl/$file" ]; then
			violation "removed the downloaded file dl/${file#./}"
		elif ! cmp -s "$priv/dl/$file" "$dl_dir/$file"; then
			violation "changed the downloaded file dl/${file#./}"
		fi
		rm -rf "$priv/dl/$file"
	done < <(cd "$priv/dl" && find . -mindepth 1 ! -type d)
	[ "$violations" = 0 ] || fail "the download of the package breaks the rules, see $SB_DIR/violations.log"
}

# List the build files in the upper layer of the staging directory. Stamps
# and file lists are private to the package. The install list changes with
# every build and only the image build reads it, so it is not a build file.
# Arguments: the find action
staging_find() {
	(
		cd "$priv/staging"
		find . \( -path ./stamp -o -path ./packages -o -path './root-*/stamp' \
			-o -path ./lib/apk -o -path ./etc/apk \
			-o -path './pkginfo/*.install' -o -path './pkginfo/*.install.flags' \
			\) -prune -o \( -type f -o -type l -o -type d \) "$@"
	)
}

staging_tree_create() {
	local tree="$1"

	rm -rf "$tree"
	mkdir -p "$tree/target" "$tree/hostpkg"
	staging_find -print0 | (cd "$priv/staging" && cpio -0 -p -d -l -m --quiet "$tree/target")
	hostpkg_find -print0 | (cd "$priv/hostpkg" && cpio -0 -p -d -l -m --quiet "$tree/hostpkg")
}

# List the host files of the package in the upper layer of the host package
# directory.
# Arguments: the find action
hostpkg_find() {
	(
		cd "$priv/hostpkg"
		find . -path ./stamp -prune -o \( -type f -o -type l -o -type d \) "$@"
	)
}

# The host package directory of the tree holds the host tools of the core
# packages. A package can add host files, but it cannot change a host file
# of the core packages or of a build dependency.
hostpkg_tree_check() {
	local tree="$1" file lower

	(cd "$tree" && find . ! -type d) > "$priv/tree.list"
	while read -r file; do
		for lower in "$priv/deps/hostpkg" "$SB_HOSTPKG_DIR"; do
			path_exists "$lower/$file" || continue
			file_same "$tree/$file" "$lower/$file" ||
				violation "changed a host file of another package: ${file#./}"
			rm -f "$tree/$file"
			break
		done
	done < "$priv/tree.list"
}

install_list_export() {
	local own file name

	own="$(basename "$SB_SUBDIR").${SB_VARIANT:-default}.install"
	for file in "$priv"/staging/pkginfo/*.install "$priv"/staging/pkginfo/*.install.flags; do
		[ -f "$file" ] || continue
		name="$(basename "$file")"
		if [ "$name" != "$own" ] && [ "$name" != "$own.flags" ]; then
			violation "install list of another package: pkginfo/$name"
			continue
		fi
		cmp -s "$file" "$SB_STAGING_DIR/pkginfo/$name" && continue
		mkdir -p "$SB_STAGING_DIR/pkginfo"
		cp -p "$file" "$SB_STAGING_DIR/pkginfo/$name"
	done
	[ -f "$priv/staging/pkginfo/$own" ] || rm -f "$SB_STAGING_DIR/pkginfo/$own"
	[ "$violations" = 0 ] || fail "the package breaks the rules, see $SB_DIR/violations.log"
}

file_same() {
	if [ -L "$1" ] || [ -L "$2" ]; then
		[ "$(readlink "$1")" = "$(readlink "$2")" ]
		return
	fi
	cmp -s "$1" "$2"
}

path_exists() {
	[ -e "$1" ] || [ -L "$1" ]
}

# 1: path below the staging directory
staging_path_check() {
	local file="${1#./}" name

	case "$file" in
	pkginfo/*.version|pkginfo/*.provides|pkginfo/*.missing)
		name="${file#pkginfo/}"
		name_allowed info "${name%.*}" ||
			violation "package information of another package: $file"
		;;
	pkginfo/*)
		violation "unknown file in pkginfo: $file"
		;;
	image/*)
		core_package ||
			violation "a feed package cannot write image files: $file"
		;;
	*/*)
		;;
	*.version)
		echo " $core_version_owners " | grep -qF " $SB_SUBDIR " ||
			violation "version file of the base system: $file"
		;;
	esac
}

# A file that a build dependency ships is not a file of this package. The
# package can touch it, but it cannot change it.
staging_tree_check() {
	local tree="$1" file

	(cd "$tree" && find . ! -type d) > "$priv/tree.list"
	while read -r file; do
		staging_path_check "$file"
		path_exists "$priv/deps/target/$file" || continue
		case "$file" in
		./pkginfo/*|./root-*/*) continue ;;
		esac
		if file_same "$tree/$file" "$priv/deps/target/$file"; then
			rm -f "$tree/$file"
			continue
		fi
		variant_owns "./target/${file#./}" ||
			violation "changed a file of a build dependency: ${file#./}"
	done < "$priv/tree.list"
}

dev_package_create() {
	local tree="$1" depends

	depends="$(echo $deps)"
	"$apk" mkpkg \
		--info "name:$dev_name" \
		--info "version:1" \
		--info "arch:noarch" \
		--info "description:build files of $SB_ID" \
		--info "origin:$SB_ID" \
		${depends:+--info "depends:$depends"} \
		--files "$tree" \
		--output "$priv/dev.apk" > "$priv/dev.log" 2>&1 || {
			cat "$priv/dev.log" >&2
			fail "apk failed to create the dev package"
		}
	(
		cd "$tree"
		find . -type f -print0 | xargs -0 -r sha256sum | sed 's/  / /'
		find . -type l -printf 'link:%l %p\n'
	) > "$priv/dev.files"
	interface_hash "$tree" > "$priv/dev.ifhash"
}

# The size of a data symbol is part of the interface, because a program can
# hold a copy of the object. The size of a function is not.
# 1: shared library, 2: prefix of the binutils for it
library_interface() {
	"${2}readelf" -d "$1" 2>/dev/null | grep -F '(SONAME)' || return 1
	"${2}nm" -D -S --defined-only --with-symbol-versions "$1" 2>/dev/null |
		awk '{
			type = $(NF - 1)
			print type, $NF, (NF == 4 && type !~ /^[TtWwiI]$/ ? $2 : "")
		}' | LC_ALL=C sort
}

# A consumer builds again when this hash of one of its build dependencies
# changes. The hash covers what a build can take from the dev package:
# every file by content, but a shared library by its name and its exported
# symbols, because a consumer links to these and not to the code. A static
# library next to its shared library is left out for the same reason. The
# copy of the runtime files in the root directory is not an input of any
# build.
interface_hash() {
	local tree="$1" hash file cross

	while read -r hash file; do
		case "$file" in
		./target/root-*/*) continue ;;
		./target/*) cross="$SB_CROSS" ;;
		*) cross= ;;
		esac
		case "$file" in
		*.so|*.so.*)
			[ "${hash#link:}" != "$hash" ] ||
				hash="lib:$(library_interface "$tree/$file" "$cross" | sha256sum)" ||
				hash="$(sha256sum < "$tree/$file")"
			;;
		*.a)
			# The linker takes the shared library if both exist.
			path_exists "$tree/${file%.a}.so" && continue
			;;
		esac
		echo "$hash $file"
	done < "$priv/dev.files" | LC_ALL=C sort | sha256sum
}

# Trusted steps outside of the sandbox read the build files of the packages
# from the real staging directory, for example the image build. A package
# cannot replace a file of another package there. The root directory is the
# exception, because packages that conflict at run time ship the same paths:
# a core package replaces the file, and the file of a feed package stays out.
staging_real_check() {
	local tree="$1" file name

	LC_ALL=C comm -13 "$priv/export.list" "$priv/export.list.new" > "$priv/export.added"
	: > "$priv/export.shared"
	while read -r file; do
		path_exists "$SB_STAGING_DIR/$file" || continue
		if file_same "$tree/$file" "$SB_STAGING_DIR/$file"; then
			echo "$file" >> "$priv/export.shared"
			continue
		fi
		variant_owns "./target/${file#./}" && continue
		case "$file" in
		./root-*/*)
			core_package && continue
			echo "$file" >> "$priv/export.shared"
			echo "$SB_ID: ${file#./}" >> "$SB_DIR/root-conflicts.log"
			;;
		./pkginfo/*)
			name="${file#./pkginfo/}"
			if ! name_allowed pkg "${name%.*}"; then
				echo "$file" >> "$priv/export.shared"
			elif ! alternative_keeps "$file"; then
				violation "another package wrote the package information: ${file#./}"
			fi
			;;
		*)
			alternative_keeps "$file" ||
				violation "file of another package in the staging directory: ${file#./}"
			;;
		esac
	done < "$priv/export.added"
}

# A file of an alternative package stays in the real staging directory, and
# the file of this package stays out of it.
# 1: path below the staging directory
alternative_keeps() {
	local file="$1" owner

	owner="$(staging_owner "$file")"
	[ -n "$owner" ] && sources_conflict "$(cat "$repo/$owner.subdir")" || return 1
	echo "$file" >> "$priv/export.shared"
	echo "$SB_ID: ${file#./} ($owner)" >> "$SB_DIR/staging-conflicts.log"
}

# The dev package that ships a path of the real staging directory.
# 1: path below the staging directory
staging_owner() {
	local file

	file="$(path="./target/${1#./}" awk '
		substr($0, index($0, " ") + 1) == ENVIRON["path"] { print FILENAME; exit }
	' "$repo"/*.files)"
	[ -z "$file" ] || basename "$file" .files
}

# The names that the packages of a source package take, and the names that
# they conflict with. Line format: "name <name>" or "conflict <name>".
# 1: subdir of the source package
source_names() {
	local makefile

	makefile="$(readlink -f "$SB_TOPDIR/$1")/Makefile"
	awk -v subdir="$1/Makefile" -v real="${makefile#"$(readlink -f "$SB_TOPDIR")"/}" '
		/^Source-Makefile: / { own = ($2 == subdir || $2 == real) }
		!own { next }
		/^Package: / { print "name " $2 }
		/^Provides: / { for (i = 2; i <= NF; i++) { sub(/^@/, "", $i); print "name " $i } }
		/^Conflicts: / { for (i = 2; i <= NF; i++) print "conflict " $i }
	' "$SB_TMP_DIR/.packageinfo" | sort -u
}

# Packages that declare a conflict with each other are alternatives, for
# example luajit and luajit2. They ship the same build files, and a consumer
# gets the files of the one that it depends on, from its dev package. In the
# real staging directory the files of the first one stay.
# 1: subdir of the other source package
sources_conflict() {
	local own other

	own="$(source_names "$SB_SUBDIR")"
	other="$(source_names "$1")"
	{
		sed -n 's/^conflict //p' <<< "$own"
		sed -n 's/^name //p' <<< "$other"
	} | sort | uniq -d | grep -q . && return 0
	{
		sed -n 's/^conflict //p' <<< "$other"
		sed -n 's/^name //p' <<< "$own"
	} | sort | uniq -d | grep -q .
}

# Another package can ship the same file with the same content. That package
# owns the file in the real staging directory: this package does not copy it
# and does not remove it later.
staging_real_update() {
	local tree="$1" file

	while read -r file; do
		rm -f "$tree/$file"
	done < "$priv/export.shared"
	LC_ALL=C comm -23 "$priv/export.list.new" "$priv/export.shared" > "$priv/export.list.own"

	LC_ALL=C comm -23 "$priv/export.list" "$priv/export.list.own" |
		while read -r file; do
			rm -f "$SB_STAGING_DIR/$file"
		done
	# A package can install a file without write permission, for example a
	# header. cp cannot write into such a file, so it must replace the file.
	cp -a --remove-destination "$tree/." "$SB_STAGING_DIR/" ||
		fail "cannot copy the build files to $SB_STAGING_DIR"
	mv "$priv/export.list.own" "$priv/export.list"
	rm -f "$priv/export.list.new"
}

# Remove the unpacked files of the older versions of the dev package. The
# sandboxes that use them keep their hard links.
store_clean() {
	local dir

	for dir in "$SB_DIR/store/$dev_name"-*; do
		[[ "${dir##*/}" =~ ^"$dev_name"-[0-9a-f]{64}$ ]] || continue
		rm -rf "$dir"
	done
}

staging_export() {
	local tree="$priv/dev.tree" key

	key="$({
		staging_find \( -type d -printf '%P/\n' -o -printf '%P %y %s %T@ %l\n' \)
		hostpkg_find \( -type d -printf 'host %P/\n' -o -printf 'host %P %y %s %T@ %l\n' \)
	} | LC_ALL=C sort | sha256sum)"
	[ -f "$repo/$dev_name.apk" ] &&
		[ "$key $deps" = "$(cat "$priv/staging.key" 2>/dev/null)" ] && return 0

	staging_tree_create "$tree"
	staging_tree_check "$tree/target"
	hostpkg_tree_check "$tree/hostpkg"
	(cd "$tree/target" && find . ! -type d | LC_ALL=C sort) > "$priv/export.list.new"
	touch "$priv/export.list"

	[ "$violations" = 0 ] || fail "the build files of the package break the rules, see $SB_DIR/violations.log"
	dev_package_create "$tree"
	sha256sum < "$priv/dev.apk" > "$priv/dev.sha256"

	lock_take
	staging_real_check "$tree/target"
	[ "$violations" = 0 ] || fail "the build files of the package break the rules, see $SB_DIR/violations.log"
	staging_real_update "$tree/target"
	closure_list > "$priv/dev.closure"
	echo "$SB_SUBDIR" > "$repo/$dev_name.subdir"
	mv "$priv/dev.files" "$repo/$dev_name.files"
	mv "$priv/dev.closure" "$repo/$dev_name.closure"
	mv "$priv/dev.ifhash" "$repo/$dev_name.ifhash"
	mv "$priv/dev.sha256" "$repo/$dev_name.sha256"
	mv "$priv/dev.apk" "$repo/$dev_name.apk"
	store_clean
	lock_release

	rm -rf "$tree"
	echo "$key $deps" > "$priv/staging.key"
}

apk_name() {
	{ "$apk" adbdump "$1" < /dev/null 2>/dev/null || true; } | sed -n 's/^  name: //p' | head -1
}

core_package() {
	[ "${SB_SUBDIR#package/feeds/}" = "$SB_SUBDIR" ]
}

# A boot loader package of the core tree writes image files to the output
# directory of the target. It owns a file that it created.
bin_image_allowed() {
	local file="$1"

	core_package || return 1
	case "$file" in
	./targets/*/packages/*) return 1 ;;
	./targets/*) ;;
	*) return 1 ;;
	esac
	path_exists "$bin_dir/$file" || return 0
	grep -qxF "$file" "$priv/bin.owned"
}

bin_check() {
	local file name

	touch "$priv/bin.owned"
	while read -r file; do
		if [ -c "$priv/bin/$file" ]; then
			[ -f "$bin_dir/$file" ] || continue
			grep -qxF "$file" "$priv/bin.owned" && continue
			name="$(apk_name "$bin_dir/$file")"
			apk_name_allowed "$name" ||
				violation "removed a file of another package: bin/${file#./}"
			continue
		fi
		case "$file" in
		*.apk)
			name="$(apk_name "$priv/bin/$file")"
			apk_name_allowed "$name" ||
				violation "binary package with the name of another package: $name (bin/${file#./})"
			case "$(basename "$file")" in
			"$name"-[0-9]*.apk) ;;
			*) violation "binary package $name has the file name bin/${file#./}" ;;
			esac
			;;
		*)
			bin_image_allowed "$file" ||
				violation "wrote a file that is not a package: bin/${file#./}"
			;;
		esac
	done < "$priv/bin.list"
}

# The binary packages of one source package depend on each other in make,
# in the order in which the build created them. Keep the time of the file,
# or the next build creates the packages again.
apk_sign() {
	[ -n "$SB_SIGN_KEY" ] || return 0
	touch -r "$1" "$priv/bin.stamp"
	"$apk" adbsign --allow-untrusted --sign-key "$SB_SIGN_KEY" "$1" ||
		fail "apk failed to sign $1"
	touch -r "$priv/bin.stamp" "$1"
}

bin_export() {
	local file real

	(cd "$priv/bin" && find . -mindepth 1 ! -type d) > "$priv/bin.list"
	bin_check
	if [ "$violations" != 0 ]; then
		while read -r file; do
			rm -rf "$priv/bin/$file"
		done < "$priv/bin.list"
		fail "the output of the package breaks the rules, see $SB_DIR/violations.log"
	fi

	while read -r file; do
		real="$bin_dir/$file"
		if [ -c "$priv/bin/$file" ]; then
			rm -f "$real" "$priv/bin/$file"
			continue
		fi
		case "$file" in
		*.apk)
			apk_sign "$priv/bin/$file"
			;;
		*)
			grep -qxF "$file" "$priv/bin.owned" || echo "$file" >> "$priv/bin.owned"
			;;
		esac
		mkdir -p "$(dirname "$real")"
		mv -f "$priv/bin/$file" "$real"
	done < "$priv/bin.list"
}

mkdir -p "$repo" "$priv/deps"
for layer in $layers; do
	mkdir -p "$priv/$layer" "$priv/$layer.work"
done

base_create
names_list
goal="${target#host-}"
# The download step needs the build dependencies too: a vendor download
# method runs the Go command of the host compiler package.
deps="$(deps_available)"
deps_populate
time_log setup

# Only the download step has network access. It runs before the build step,
# which has none.
ret=0
case "$goal" in
download|prepare|configure|compile)
	sandbox_exec net download || ret=$?
	workdir_fix
	dl_export
	time_log download
	;;
esac
[ "$ret" = 0 ] || exit "$ret"
[ "$goal" = download ] && exit 0

sandbox_exec "" "$target" || ret=$?
workdir_fix
time_log build
[ "$ret" = 0 ] || exit "$ret"
case "$goal" in
clean|clean-build) layers_clean ;;
esac

install_list_export
staging_export
time_log staging
bin_export
time_log bin
