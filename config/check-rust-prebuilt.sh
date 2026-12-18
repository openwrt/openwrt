#!/bin/sh
# Prints y if include/rust-values.mk pins prebuilt Rust components for this
# build host, so that the prebuilt toolchain is offered and used by default.

case "$(uname -s)" in
Darwin)
	case "$(uname -m)" in
	arm64|x86_64) echo y; exit 0 ;;
	esac
	;;
Linux)
	arch="$(uname -m)"
	if ldd --version 2>&1 | grep -qi musl; then
		libc=musl
	elif [ "${arch#arm}" != "$arch" ] && [ -e /lib/ld-linux-armhf.so.3 ]; then
		# The arm and armv7 components are built for hard-float only
		libc=gnueabihf
	else
		libc=gnu
	fi
	case "$arch-$libc" in
	x86_64-gnu|x86_64-musl|\
	aarch64-gnu|aarch64-musl|\
	i686-gnu|\
	armv7*-gnueabihf|armv8l-gnueabihf|armv6*-gnueabihf|\
	ppc-gnu|ppc64-gnu|ppc64le-gnu|ppc64le-musl|\
	riscv64-gnu|riscv64-musl|\
	s390x-gnu|\
	loongarch64-gnu|loongarch64-musl)
		echo y; exit 0 ;;
	esac
	;;
esac
echo n
