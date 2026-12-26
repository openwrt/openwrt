# Copyright (C) 2006-2014 OpenWrt.org
# Copyright (C) 2006 Fokus Fraunhofer <carsten.tittel@fokus.fraunhofer.de>
# Copyright (C) 2010 Vertical Communications


debug () {
	${DEBUG:-:} "$@"
}

# newline
N="
"

_C=0
NO_EXPORT=1
LOAD_STATE=1
LIST_SEP=" "

# check for valid hexdump and strip common separators and leading/trailing blanks
# input can be single- or multi-line, separators can be none, dash, colon or one or more spaces/tabs
hexdump_2hex() {
	[ -z "$1" ] && return
	echo -n "$1" | tr '\nA-F' ' a-f' | sed -nr '/^\s*[0-9a-f]{2}((\s+|[:-]?)[0-9a-f]{2})*\s*$/s/[[:space:]:-]*//pg'
}

# xor multiple hex values of the same length
xor() {
	local val
	local ret="0x$1"
	local retlen=${#1}

	shift
	while [ -n "$1" ]; do
		val="0x$1"
		ret=$((ret ^ val))
		shift
	done

	printf "%0${retlen}x" "$ret"
}

data_2bin() {
	local data=$1
	local len=${#1}
	local bin_data

	for i in $(seq 0 2 $(($len - 1))); do
		bin_data="${bin_data}\x${data:i:2}"
	done

	echo -ne $bin_data
}

data_2xor_val() {
	local data=$1
	local len=${#1}
	local xor_data

	for i in $(seq 0 4 $(($len - 1))); do
		xor_data="${xor_data}${data:i:4} "
	done

	echo -n ${xor_data:0:-1}
}

append() {
	local var="$1"
	local value="$2"
	local sep="${3:- }"

	eval "export ${NO_EXPORT:+-n} -- \"$var=\${$var:+\${$var}\${value:+\$sep}}\$value\""
}

prepend() {
	local var="$1"
	local value="$2"
	local sep="${3:- }"

	eval "export ${NO_EXPORT:+-n} -- \"$var=\$value\${$var:+\${sep}\${$var}}\""
}

list_contains() {
	local var="$1"
	local str="$2"
	local val

	eval "val=\" \${$var} \""
	[ "${val%% $str *}" != "$val" ]
}

config_load() {
	[ -n "$IPKG_INSTROOT" ] && return 0
	uci_load "$@"
}

reset_cb() {
	config_cb() { return 0; }
	option_cb() { return 0; }
	list_cb() { return 0; }
}
reset_cb

package() {
	return 0
}

config () {
	local cfgtype="$1"
	local name="$2"

	export ${NO_EXPORT:+-n} CONFIG_NUM_SECTIONS=$((CONFIG_NUM_SECTIONS + 1))
	name="${name:-cfg$CONFIG_NUM_SECTIONS}"
	append CONFIG_SECTIONS "$name"
	export ${NO_EXPORT:+-n} CONFIG_SECTION="$name"
	config_set "$CONFIG_SECTION" "TYPE" "${cfgtype}"
	[ -n "$NO_CALLBACK" ] || config_cb "$cfgtype" "$name"
}

option () {
	local varname="$1"; shift
	local value="$*"

	config_set "$CONFIG_SECTION" "${varname}" "${value}"
	[ -n "$NO_CALLBACK" ] || option_cb "$varname" "$*"
}

list() {
	local varname="$1"; shift
	local value="$*"
	local len

	config_get len "$CONFIG_SECTION" "${varname}_LENGTH" 0
	[ $len = 0 ] && append CONFIG_LIST_STATE "${CONFIG_SECTION}_${varname}"
	len=$((len + 1))
	config_set "$CONFIG_SECTION" "${varname}_ITEM$len" "$value"
	config_set "$CONFIG_SECTION" "${varname}_LENGTH" "$len"
	append "CONFIG_${CONFIG_SECTION}_${varname}" "$value" "$LIST_SEP"
	[ -n "$NO_CALLBACK" ] || list_cb "$varname" "$*"
}

config_unset() {
	config_set "$1" "$2" ""
}

# config_get <variable> <section> <option> [<default>]
# config_get <section> <option>
config_get() {
	case "$2${3:-$1}" in
		*[!A-Za-z0-9_]*) : ;;
		*)
			case "$3" in
				"") eval echo "\"\${CONFIG_${1}_${2}:-\${4}}\"";;
				*)  eval export ${NO_EXPORT:+-n} -- "${1}=\${CONFIG_${2}_${3}:-\${4}}";;
			esac
		;;
	esac
}

# get_bool <value> [<default>]
get_bool() {
	local _tmp="$1"
	case "$_tmp" in
		1|on|true|yes|enabled) _tmp=1;;
		0|off|false|no|disabled) _tmp=0;;
		*) _tmp="$2";;
	esac
	echo -n "$_tmp"
}

# config_get_bool <variable> <section> <option> [<default>]
config_get_bool() {
	local _tmp
	config_get _tmp "$2" "$3" "$4"
	_tmp="$(get_bool "$_tmp" "$4")"
	export ${NO_EXPORT:+-n} "$1=$_tmp"
}

config_set() {
	local section="$1"
	local option="$2"
	local value="$3"

	export ${NO_EXPORT:+-n} "CONFIG_${section}_${option}=${value}"
}

config_foreach() {
	local ___function="$1"
	[ "$#" -ge 1 ] && shift
	local ___type="$1"
	[ "$#" -ge 1 ] && shift
	local section cfgtype

	[ -z "$CONFIG_SECTIONS" ] && return 0
	for section in ${CONFIG_SECTIONS}; do
		config_get cfgtype "$section" TYPE
		[ -n "$___type" ] && [ "x$cfgtype" != "x$___type" ] && continue
		eval "$___function \"\$section\" \"\$@\""
	done
}

config_list_foreach() {
	[ "$#" -ge 3 ] || return 0
	local section="$1"; shift
	local option="$1"; shift
	local function="$1"; shift
	local val
	local len
	local c=1

	config_get len "${section}" "${option}_LENGTH"
	[ -z "$len" ] && return 0
	while [ $c -le "$len" ]; do
		config_get val "${section}" "${option}_ITEM$c"
		eval "$function \"\$val\" \"\$@\""
		c="$((c + 1))"
	done
}

default_prerm() {
	local root="${IPKG_INSTROOT}"
	[ -z "$pkgname" ] && local pkgname="$(basename ${1%.*})"
	local ret=0
	local filelist="${root}/usr/lib/opkg/info/${pkgname}.list"
	[ -f "$root/lib/apk/packages/${pkgname}.list" ] && filelist="$root/lib/apk/packages/${pkgname}.list"

	if [ -e "$root/lib/apk/packages/${pkgname}.alternatives" ]; then
		update_alternatives remove "${pkgname}"
	fi

	if [ -f "$root/usr/lib/opkg/info/${pkgname}.prerm-pkg" ]; then
		( . "$root/usr/lib/opkg/info/${pkgname}.prerm-pkg" )
		ret=$?
	fi

	local shell="$(command -v bash)"
	for i in $(grep -s "^/etc/init.d/" "$filelist"); do
		if [ -n "$root" ]; then
			${shell:-/bin/sh} "$root/etc/rc.common" "$root$i" disable
		else
			if [ "$PKG_UPGRADE" != "1" ]; then
				"$i" disable
			fi
			"$i" stop
		fi
	done

	return $ret
}

add_group_and_user() {
	[ -z "$pkgname" ] && local pkgname="$(basename ${1%.*})"
	local rusers="$(sed -ne 's/^Require-User: *//p' $root/usr/lib/opkg/info/${pkgname}.control 2>/dev/null)"
	if [ -f "$root/lib/apk/packages/${pkgname}.rusers" ]; then
		local rusers="$(cat $root/lib/apk/packages/${pkgname}.rusers)"
	fi

	if [ -n "$rusers" ]; then
		local tuple oIFS="$IFS"
		for tuple in $rusers; do
			local uid gid uname gname addngroups addngroup addngname addngid

			IFS=":"
			set -- $tuple; uname="$1"; gname="$2"; addngroups="$3"
			IFS="="
			set -- $uname; uname="$1"; uid="$2"
			set -- $gname; gname="$1"; gid="$2"
			IFS="$oIFS"

			if [ -n "$gname" ] && [ -n "$gid" ]; then
				group_exists "$gname" || group_add "$gname" "$gid"
			elif [ -n "$gname" ]; then
				gid="$(group_add_next "$gname")"
			fi

			if [ -n "$uname" ]; then
				user_exists "$uname" || user_add "$uname" "$uid" "$gid"
			fi

			if [ -n "$uname" ] && [ -n "$gname" ]; then
				group_add_user "$gname" "$uname"
			fi

			if [ -n "$uname" ] &&  [ -n "$addngroups" ]; then
				oIFS="$IFS"
				IFS=","
				for addngroup in $addngroups ; do
					IFS="="
					set -- $addngroup; addngname="$1"; addngid="$2"
					if [ -n "$addngid" ]; then
						group_exists "$addngname" || group_add "$addngname" "$addngid"
					else
						group_add_next "$addngname"
					fi

					group_add_user "$addngname" "$uname"
				done
				IFS="$oIFS"
			fi

			unset uid gid uname gname addngroups addngroup addngname addngid
		done
	fi
}

update_alternatives() {
	local root="${IPKG_INSTROOT}"
	local action="$1"
	local pkgname="$2"

	if [ -f "$root/lib/apk/packages/${pkgname}.alternatives" ]; then
		for pkg_alt in $(cat $root/lib/apk/packages/${pkgname}.alternatives); do
			local best_prio=0;
			local best_src="/bin/busybox";
			pkg_prio=${pkg_alt%%:*};
			pkg_target=${pkg_alt#*:};
			pkg_target=${pkg_target%:*};
			pkg_src=${pkg_alt##*:};

			if [ -e "$root/$target" ]; then
				for alts in $root/lib/apk/packages/*.alternatives; do
					for alt in $(cat $alts); do
						prio=${alt%%:*};
						target=${alt#*:};
						target=${target%:*};
						src=${alt##*:};

						if [ "$target" = "$pkg_target" ] &&
						   [ "$src" != "$pkg_src" ] &&
						   [ "$best_prio" -lt "$prio" ]; then
							best_prio=$prio;
							best_src=$src;
						fi
					done
				done
			fi
			case "$action" in
				install)
					if [ "$best_prio" -lt "$pkg_prio" ]; then
						ln -sf "$pkg_src" "$root/$pkg_target"
						echo "add alternative: $pkg_target -> $pkg_src"
					fi
				;;
				remove)
					if [ "$best_prio" -lt "$pkg_prio" ]; then
						ln -sf "$best_src" "$root/$pkg_target"
						echo "add alternative: $pkg_target -> $best_src"
					fi
				;;
			esac
		done
	fi
}

default_postinst() {
	local root="${IPKG_INSTROOT}"
	[ -z "$pkgname" ] && local pkgname="$(basename ${1%.*})"
	local filelist="${root}/usr/lib/opkg/info/${pkgname}.list"
	[ -f "$root/lib/apk/packages/${pkgname}.list" ] && filelist="$root/lib/apk/packages/${pkgname}.list"
	local ret=0

	if [ -e "${root}/usr/lib/opkg/info/${pkgname}.list" ]; then
		filelist="${root}/usr/lib/opkg/info/${pkgname}.list"
		add_group_and_user "${pkgname}"
	fi

	if [ -e "${root}/lib/apk/packages/${pkgname}.alternatives" ]; then
		update_alternatives install "${pkgname}"
	fi

	if [ -d "$root/rootfs-overlay" ]; then
		cp -R $root/rootfs-overlay/. $root/
		rm -fR $root/rootfs-overlay/
	fi

	if [ -z "$root" ]; then
		if grep -m1 -q -s "^/etc/modules.d/" "$filelist"; then
			kmodloader
		fi

		if grep -m1 -q -s "^/etc/sysctl.d/" "$filelist"; then
			/etc/init.d/sysctl restart
		fi

		if grep -m1 -q -s "^/usr/share/acl.d/" "$filelist"; then
			killall -HUP ubusd 2>/dev/null
		fi

		if grep -m1 -q -s "^/etc/uci-defaults/" "$filelist"; then
			[ -d /tmp/.uci ] || mkdir -p /tmp/.uci
			for i in $(grep -s "^/etc/uci-defaults/" "$filelist"); do
				( [ -f "$i" ] && cd "$(dirname $i)" && . "$i" ) && rm -f "$i"
			done
			uci commit
		fi

		rm -f /tmp/luci-indexcache.*
	fi

	if [ -f "$root/usr/lib/opkg/info/${pkgname}.postinst-pkg" ]; then
		( . "$root/usr/lib/opkg/info/${pkgname}.postinst-pkg" )
		ret=$?
	fi

	local shell="$(command -v bash)"
	for i in $(grep -s "^/etc/init.d/" "$filelist"); do
		if [ -n "$root" ]; then
			${shell:-/bin/sh} "$root/etc/rc.common" "$root$i" enable
		else
			if [ "$PKG_UPGRADE" != "1" ]; then
				"$i" enable
			elif ! "$i" enabled; then
				continue
			fi
			"$i" start
		fi
	done

	return $ret
}

include() {
	local file

	for file in $(ls $1/*.sh 2>/dev/null); do
		. $file
	done
}

ipcalc() {
	set -- $(ipcalc.sh "$@")
	[ $? -eq 0 ] && export -- "$@"
}

find_mtd_index() {
	local PART="$(grep "\"$1\"" /proc/mtd | awk -F: '{print $1}')"
	local INDEX="${PART##mtd}"

	echo ${INDEX}
}

find_mtd_part() {
	local INDEX=$(find_mtd_index "$1")
	local PREFIX=/dev/mtdblock

	[ -d /dev/mtdblock ] && PREFIX=/dev/mtdblock/
	echo "${INDEX:+$PREFIX$INDEX}"
}

find_mmc_part() {
	local DEVNAME PARTNAME ROOTDEV

	if grep -q "$1" /proc/mtd; then
		echo "" && return 0
	fi

	if [ -n "$2" ]; then
		ROOTDEV="$2"
	else
		ROOTDEV="mmcblk*"
	fi

	for DEVNAME in /sys/block/$ROOTDEV/mmcblk*p*; do
		PARTNAME="$(grep PARTNAME ${DEVNAME}/uevent | cut -f2 -d'=' 2>/dev/null)"
		[ "$PARTNAME" = "$1" ] && echo "/dev/$(basename $DEVNAME)" && return 0
	done
}

group_add() {
	local name="$1"
	local gid="$2"
	local rc
	[ -f "${IPKG_INSTROOT}/etc/group" ] || return 1
	[ -n "$IPKG_INSTROOT" ] || lock /var/lock/group
	echo "${name}:x:${gid}:" >> ${IPKG_INSTROOT}/etc/group
	[ -n "$IPKG_INSTROOT" ] || lock -u /var/lock/group
}

group_exists() {
	grep -qs "^${1}:" ${IPKG_INSTROOT}/etc/group
}

group_add_next() {
	local gid gids
	gid=$(grep -s "^${1}:" ${IPKG_INSTROOT}/etc/group | cut -d: -f3)
	if [ -n "$gid" ]; then
		echo $gid
		return
	fi
	gids=$(cut -d: -f3 ${IPKG_INSTROOT}/etc/group)
	gid=32768
	while echo "$gids" | grep -q "^$gid$"; do
		gid=$((gid + 1))
	done
	group_add $1 $gid
	echo $gid
}

group_add_user() {
	local grp delim=","
	grp=$(grep -s "^${1}:" ${IPKG_INSTROOT}/etc/group)
	echo "$grp" | cut -d: -f4 | grep -q $2 && return
	echo "$grp" | grep -q ":$" && delim=""
	[ -n "$IPKG_INSTROOT" ] || lock /var/lock/passwd
	sed -i "s/$grp/$grp$delim$2/g" ${IPKG_INSTROOT}/etc/group
	if [ -z "$IPKG_INSTROOT" ] && [ -x /usr/sbin/selinuxenabled ] && selinuxenabled; then
		restorecon /etc/group
	fi
	[ -n "$IPKG_INSTROOT" ] || lock -u /var/lock/passwd
}

user_add() {
	local name="${1}"
	local uid="${2}"
	local gid="${3}"
	local desc="${4:-$1}"
	local home="${5:-/var/run/$1}"
	local shell="${6:-/bin/false}"
	local rc
	[ -z "$uid" ] && {
		uids=$(cut -d: -f3 ${IPKG_INSTROOT}/etc/passwd)
		uid=32768
		while echo "$uids" | grep -q "^$uid$"; do
			uid=$((uid + 1))
		done
	}
	[ -z "$gid" ] && gid=$uid
	[ -f "${IPKG_INSTROOT}/etc/passwd" ] || return 1
	[ -n "$IPKG_INSTROOT" ] || lock /var/lock/passwd
	echo "${name}:x:${uid}:${gid}:${desc}:${home}:${shell}" >> ${IPKG_INSTROOT}/etc/passwd
	echo "${name}:x:0:0:99999:7:::" >> ${IPKG_INSTROOT}/etc/shadow
	[ -n "$IPKG_INSTROOT" ] || lock -u /var/lock/passwd
}

users_line_get() {
	local file="$1"
	local name="$2"
	local line
	[ -r "$file" ] || return 1
	while IFS= read -r line || [ -n "$line" ]; do
		case "$line" in
		"$name:"*) echo "$line"; return 0;;
		esac
	done < "$file"
	return 1
}

user_exists() {
	users_line_get ${IPKG_INSTROOT}/etc/passwd "$1" >/dev/null
}

missing_lines() {
	local file1 file2 line
	file1="$1"
	file2="$2"
	oIFS="$IFS"
	IFS=":"
	while read line; do
		set -- $line
		users_line_get "$file2" "$1" >/dev/null || echo "$line"
	done < "$file1"
	IFS="$oIFS"
}

users_member_in() {
	case ",$1," in
	*",$2,"*) return 0;;
	*) return 1;;
	esac
}

users_names() {
	local names="" f line name
	for f in "$@"; do
		while IFS= read -r line || [ -n "$line" ]; do
			name="${line%%:*}"
			[ -n "$name" ] || continue
			users_member_in "$names" "$name" && continue
			append names "$name" ","
		done < "$f"
	done
	echo "$names"
}

users_line_field() {
	local line="$1"
	local n="$2"
	while [ "$n" -gt 1 ]; do
		case "$line" in
		*":"*) line="${line#*:}"; n=$((n - 1));;
		*) line=""; break;;
		esac
	done
	echo "${line%%:*}"
}

users_line_fields_count() {
	local line="$1"
	local count=0
	while :; do
		case "$line" in
		*":"*) count=$((count + 1)); line="${line#*:}";;
		*) break;;
		esac
	done
	echo $((count + 1))
}

users_field_merge() {
	if [ "$1" = "$2" ]; then
		echo "$3"
	else
		echo "$2"
	fi
}

users_members_merge() {
	local b="$1" l="$2" n="$3"
	local out="" union="" rest m base_in local_in new_in keep
	for rest in "$b" "$l" "$n"; do
		while [ -n "$rest" ]; do
			m="${rest%%,*}"
			[ "$m" = "$rest" ] && rest="" || rest="${rest#*,}"
			[ -n "$m" ] || continue
			users_member_in "$union" "$m" && continue
			append union "$m" ","
		done
	done
	for rest in "$union"; do
		while [ -n "$rest" ]; do
			m="${rest%%,*}"
			[ "$m" = "$rest" ] && rest="" || rest="${rest#*,}"
			[ -n "$m" ] || continue
			base_in=0; users_member_in "$b" "$m" && base_in=1
			local_in=0; users_member_in "$l" "$m" && local_in=1
			new_in=0; users_member_in "$n" "$m" && new_in=1
			if [ "$base_in" -eq "$local_in" ]; then
				keep=$new_in
			else
				keep=$local_in
			fi
			[ "$keep" -eq 1 ] && append out "$m" ","
		done
	done
	echo "$out"
}

merge_users_line() { # kind base local new
	local kind="$1" b="$2" l="$3" n="$4"
	local i nf name f out fbase flocal fnew
	case "$kind" in
	passwd|shadow|group) ;;
	*) return 1;;
	esac
	name="$b"; [ -n "$name" ] || name="$l"; [ -n "$name" ] || name="$n"
	[ -n "$name" ] || return 1
	# Absent from the new image: keep the local line verbatim (stale entry, or a
	# user account the new image's packages no longer define).
	[ -n "$n" ] || { echo "$l"; return 0; }
	name="${name%%:*}"
	# Field count = widest of the three lines, so trailing empty fields (e.g. the
	# shadow "reserved" field) round-trip exactly.
	nf="$(users_line_fields_count "$b")"
	f="$(users_line_fields_count "$l")"; [ "$f" -gt "$nf" ] && nf=$f
	f="$(users_line_fields_count "$n")"; [ "$f" -gt "$nf" ] && nf=$f
	out="$name"
	i=2
	while [ "$i" -le "$nf" ]; do
		if [ "$kind" = group ] && [ "$i" -eq 4 ]; then
			fbase="$(users_line_field "$b" 4)"
			flocal="$(users_line_field "$l" 4)"
			fnew="$(users_line_field "$n" 4)"
			f="$(users_members_merge "$fbase" "$flocal" "$fnew")"
		else
			fbase="$(users_line_field "$b" $i)"
			flocal="$(users_line_field "$l" $i)"
			fnew="$(users_line_field "$n" $i)"
			f="$(users_field_merge "$fbase" "$flocal" "$fnew")"
		fi
		out="$out:$f"
		i=$((i + 1))
	done
	echo "$out"
}

merge_users_file() {
	local base="$1" local_file="$2" new="$3" kind="$4"
	local rest name b l n out
	[ -f "$base" ] || base=/dev/null
	[ -f "$local_file" ] || local_file=/dev/null
	[ -f "$new" ] || new=/dev/null
	out=""
	rest="$(users_names "$base" "$local_file" "$new")"
	while [ -n "$rest" ]; do
		name="${rest%%,*}"
		[ "$name" = "$rest" ] && rest="" || rest="${rest#*,}"
		b="$(users_line_get "$base" "$name")"
		l="$(users_line_get "$local_file" "$name")"
		n="$(users_line_get "$new" "$name")"
		[ -n "$l" ] || { [ -n "$b" ] && continue; }
		[ -z "$b" ] && [ -n "$l" ] && {
			[ -n "$n" ] && [ "$l" != "$n" ] && \
				echo "merge_users_file: $name: conflicting local and new entry, keeping local" >&2
			out="${out}${l}
"
			continue
		}
		n="$(merge_users_line "$kind" "$b" "$l" "$n")" || continue
		out="${out}${n}
"
	done
	[ -n "$out" ] && printf '%s' "$out"
}

users_group_members_add() { # target new
	local target="$1" new="$2"
	local out="" line n
	while IFS= read -r line || [ -n "$line" ]; do
		n="$(users_line_get "$new" "${line%%:*}")"
		[ -n "${line%%:*}" ] && [ -n "$n" ] && \
			[ "$(users_line_fields_count "$line")" -eq 4 ] && \
			line="${line%:*}:$(users_members_merge "" \
				"$(users_line_field "$line" 4)" "$(users_line_field "$n" 4)")"
		out="${out}${line}
"
	done < "$target"
	printf '%s' "$out" > "$target"
}

merge_users_restore() { # target base new kind
	local target="$1" base="$2" new="$3" kind="$4"
	local tmp
	tmp="$(mktemp /tmp/.users-restore.XXXXXX)"
	if [ -f "$base" ] && \
		merge_users_file "$base" "$target" "$new" "$kind" > "$tmp" \
		&& [ -s "$tmp" ]; then
		cat "$tmp" > "$target"
	else
		echo "merge_users_restore: falling back for $target" >&2
		[ "$kind" = group ] && users_group_members_add "$target" "$new"
		missing_lines "$new" "$target" >> "$target"
	fi
	rm -f "$tmp"
}

board_name() {
	[ -e /tmp/sysinfo/board_name ] && cat /tmp/sysinfo/board_name || echo "generic"
}

cmdline_get_var() {
	local var=$1
	local cmdlinevar tmp

	for cmdlinevar in $(cat /proc/cmdline); do
		tmp=${cmdlinevar##${var}}
		[ "=" = "${tmp:0:1}" ] && echo ${tmp:1}
	done
}

profile_d_retire() {
	local file="/etc/profile.d/$1"
	local hash sum

	[ -f "$file" ] || return 0
	shift

	hash="$(sha256sum "$file")"
	hash="${hash%% *}"

	for sum in "$@"; do
		[ -n "$sum" ] || continue
		case "$hash" in
		"$sum"*)
			rm -f "$file"
			return 0
			;;
		esac
	done
}

profile_migrate() {
	local new="$1"
	local hash

	grep -qs /usr/lib/profile.d "$new" || return 0
	grep -qs /usr/lib/profile.d /etc/profile && return 0

	if [ -f /etc/profile ]; then
		hash="$(sed 's|^export PATH=.*|export PATH="%PATH%"|' /etc/profile | sha256sum)"

		# Start of the SHA-256 of every /etc/profile base-files has shipped
		# since 18.06.2. 64 bits are plenty to tell an edited file from these.
		case "${hash%% *}" in
		# 1bd6b91e0f9f ("base-files: provide more tolerant xterm detection")
		57d8cc95dad86bc0*) ;;
		# 12020f8a95d2 ("base-files: Add /etc/shinit for non-login shell init")
		e54cc63c8aad2a14*) ;;
		# 7994461a5a1c ("base-files: replace fgrep with grep -F")
		dbc7610b82221169*) ;;
		# c19c31f7aa6f ("base-files: add migration information for APK")
		be3494f6e207c57e*) ;;
		# 6f9384f4a495 ("base-files: fix manger->manager typo")
		efefdb102bde901f*) ;;
		# eb71d1000968 ("base-files: split /etc/profile")
		15b1b38c078682d8*) ;;
		# 9b7ffed9ebbc ("base-files: allow to skip unwanted scripts")
		5c0caa00f7c791af*) ;;
		*)
			mkdir -p /etc/profile.d
			mv -f /etc/profile /etc/profile.d/profile.legacy
			;;
		esac
	fi

	cp "$new" /etc/profile
}

# lexically, without looking at the file system or following links
path_normalize() {
	local IFS=/
	local part out= root= noglob=

	case "$1" in /*) root=/ ;; esac
	case "$-" in *f*) noglob=1 ;; esac
	set -f
	for part in $1; do
		case "$part" in
		""|.) ;;
		..)
			case "$out" in
			""|..|*/..) [ -n "$root" ] || out="${out:+$out/}.." ;;
			*/*) out="${out%/*}" ;;
			*) out= ;;
			esac
			;;
		*) out="${out:+$out/}$part" ;;
		esac
	done
	[ -n "$noglob" ] || set +f
	[ -n "$out" ] && echo "$root$out" || echo "${root:-.}"
}

[ -z "$IPKG_INSTROOT" ] && [ -f /lib/config/uci.sh ] && . /lib/config/uci.sh || true
