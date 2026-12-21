# Allwinner BSP secure storage, where the vendor U-Boot keeps factory MACs

SUNXI_SST_OFFSET=$((12288 * 512))
SUNXI_SST_BLOCK=4096
SUNXI_SST_MAGIC=$((0x17253948))
SUNXI_SST_REENCRYPT=$((0x86734716))

sunxi_sst_device() {
	local dir name

	for dir in /sys/class/block/mmcblk*; do
		name="${dir##*/}"
		case "$name" in
		*p*|*boot*)
			continue
			;;
		esac
		[ "$(cat "$dir/device/type" 2>/dev/null)" = "MMC" ] || continue
		echo "/dev/$name"
		return 0
	done

	return 1
}

sunxi_sst_block_read() {
	local dev="$1"
	local block="$2"

	dd if="$dev" bs=$SUNXI_SST_BLOCK count=1 \
		skip=$((SUNXI_SST_OFFSET / SUNXI_SST_BLOCK + block)) 2>/dev/null | \
		hexdump -v -e '/1 "%u\n"'
}

SUNXI_SST_AWK_LIB='
function crc32(start, end, c, i, j) {
	c = 4294967295
	for (i = start; i <= end; i++) {
		c = xor(c, b[i])
		for (j = 0; j < 8; j++)
			c = and(c, 1) ? xor(rshift(c, 1), 3988292384) : rshift(c, 1)
	}
	return xor(c, 4294967295)
}
function u32(o) {
	return b[o] + b[o + 1] * 256 + b[o + 2] * 65536 + b[o + 3] * 16777216
}
{ b[n++] = $1 }
'

sunxi_sst_map_lookup() {
	awk -v key="$1" -v magic=$SUNXI_SST_MAGIC "$SUNXI_SST_AWK_LIB"'
	END {
		if (n != 4096 || u32(4088) != magic || u32(4092) != crc32(0, 4091))
			exit 1
		for (i = 0; i < 4088; i++) {
			if (b[i] != 0) {
				s = s sprintf("%c", b[i])
				continue
			}
			if (s == "")
				exit 1
			idx++
			if (split(s, kv, ":") == 2 && kv[1] == key) {
				print idx, kv[2]
				exit 0
			}
			s = ""
		}
		exit 1
	}'
}

sunxi_sst_object_value() {
	awk -v key="$1" -v size="$2" -v magic=$SUNXI_SST_MAGIC \
		-v reencrypt=$SUNXI_SST_REENCRYPT "$SUNXI_SST_AWK_LIB"'
	END {
		if (n != 4096 || size < 104 || size > 4096)
			exit 1
		if (u32(0) != magic || u32(72) == reencrypt)
			exit 1
		for (i = 8; i < 72 && b[i] != 0; i++)
			name = name sprintf("%c", b[i])
		if (name != key)
			exit 1
		if (u32(size - 4) != crc32(0, size - 5))
			exit 1
		len = u32(96)
		if (len > size - 104)
			exit 1
		for (i = 100; i < 100 + len; i++)
			value = value sprintf("%c", b[i])
		print value
	}'
}

sunxi_secure_storage_get() {
	local key="$1"
	local dev entry copy value

	dev=$(sunxi_sst_device) || return 1

	for copy in 0 1; do
		entry=$(sunxi_sst_block_read "$dev" $copy | sunxi_sst_map_lookup "$key") && break
	done
	[ -n "$entry" ] || return 1

	for copy in 0 1; do
		value=$(sunxi_sst_block_read "$dev" $((2 * ${entry% *} + copy)) | \
			sunxi_sst_object_value "$key" "${entry#* }") && break
	done
	[ -n "$value" ] || return 1

	echo "$value"
}

sunxi_secure_storage_get_mac() {
	local mac

	mac=$(sunxi_secure_storage_get "$1") || return 1

	case "$mac" in
	[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f])
		;;
	*)
		return 1
		;;
	esac

	mac=$(macaddr_canonicalize "$mac")
	case "$mac" in
	""|00:00:00:00:00:00|ff:ff:ff:ff:ff:ff)
		return 1
		;;
	esac
	[ $((0x${mac%%:*} & 2)) -eq 0 ] || return 1

	echo "$mac"
}
