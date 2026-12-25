#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>
#
# Checks meson.build the two ways a Meson project takes uPCIe: installed, found
# through upcie.pc, and fetched by a wrap-git of this checkout's HEAD. For the
# installed build, upcie.pc must set the variables libexecdir and extensiondir
# of the uPCIe CLI, also when they are absolute paths outside the prefix, and
# 'upcie test' must run an installed test through its symbolic link in
# libexecdir. With skip-install=true, meson install installs upcie and the
# symbolic links, and installs neither the headers nor upcie.pc. The installed
# and the wrapped build each build tests/meson/consumer.c as a consumer; the
# wrapped build must not build
# uPCIe's own example and tests, must install uPCIe's headers and upcie.pc by
# default, and must install nothing with skip-install=true. Run from the
# repository's top.
set -eu

top=$PWD
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

consumer() {
	mkdir -p "$tmp/$1"
	cp tests/meson/meson.build tests/meson/consumer.c "$tmp/$1/"
}

meson setup --fatal-meson-warnings --prefix="$tmp/usr" "$tmp/b" > /dev/null
meson install -C "$tmp/b" > /dev/null
pc=$(find "$tmp/usr" -name upcie.pc)
test -n "$pc"
test -f "$tmp/usr/include/upcie/upcie.h"
test -f "$tmp/usr/include/upcie/nvme/nvme_qpair.h"
if grep -q '^Libs:.*-l' "$pc"; then echo "upcie.pc links a library" >&2; exit 1; fi
execdir=$(PKG_CONFIG_PATH=$(dirname "$pc") pkg-config --variable=libexecdir upcie)
extdir=$(PKG_CONFIG_PATH=$(dirname "$pc") pkg-config --variable=extensiondir upcie)
case "$execdir:$extdir" in
"$tmp"/usr/*/upcie:"$tmp"/usr/share/upcie/extensions) ;;
*) echo "upcie.pc names libexecdir '$execdir' and extensiondir '$extdir'" >&2; exit 1 ;;
esac
test -L "$execdir/upcie-test-upcie_mem"
if ! "$tmp/usr/bin/upcie" test upcie_mem > /dev/null; then
	echo "'upcie test upcie_mem' did not run the installed test_upcie_mem" >&2
	exit 1
fi
meson configure -Dskip-install=true "$tmp/b" > /dev/null
DESTDIR="$tmp/b-noinst" meson install -C "$tmp/b" > /dev/null
if [ -z "$(find "$tmp/b-noinst" -path '*/bin/upcie')" ] ||
	[ -z "$(find "$tmp/b-noinst" -name upcie-test-upcie_mem)" ] ||
	[ -n "$(find "$tmp/b-noinst" -name upcie.pc -o -path '*/include/upcie')" ]; then
	echo "with skip-install=true, upcie or a link is missing, or a header or upcie.pc is installed" >&2
	exit 1
fi
meson setup --fatal-meson-warnings --prefix="$tmp/usr" --libexecdir="$tmp/abs/libexec" \
	--datadir="$tmp/abs/share" "$tmp/b-abs" > /dev/null
pc_abs="$tmp/b-abs/meson-private/upcie.pc"
grep -qx "libexecdir=$tmp/abs/libexec/upcie" "$pc_abs"
grep -qx "extensiondir=$tmp/abs/share/upcie/extensions" "$pc_abs"
consumer installed
PKG_CONFIG_PATH=$(dirname "$pc") meson setup -Dwerror=true --wrap-mode=nofallback "$tmp/c1" "$tmp/installed" > /dev/null
ninja -C "$tmp/c1" > /dev/null
test -x "$tmp/c1/consumer"

consumer wrapped
mkdir -p "$tmp/wrapped/subprojects"
cat > "$tmp/wrapped/subprojects/upcie.wrap" << WRAP
[wrap-git]
url = $top
revision = $(git rev-parse HEAD)
depth = 1

[provide]
dependency_names = upcie
WRAP
PKG_CONFIG_PATH= meson setup -Dwerror=true --wrap-mode=forcefallback "$tmp/c2" "$tmp/wrapped" > /dev/null
ninja -C "$tmp/c2" > /dev/null
test -x "$tmp/c2/consumer"
if [ -n "$(find "$tmp/c2/subprojects" -name 'test_*' -o -name upcie_nvme_driver)" ]; then
	echo "a wrapped uPCIe built its own example or tests" >&2
	exit 1
fi
DESTDIR="$tmp/c2-dest" meson install -C "$tmp/c2" > /dev/null
for f in upcie/upcie.h upcie/nvme/nvme_qpair.h upcie.pc; do
	if [ -z "$(find "$tmp/c2-dest" -path "*/$f")" ]; then
		echo "a wrapped uPCIe did not install $f" >&2
		exit 1
	fi
done

meson configure -Dupcie:skip-install=true "$tmp/c2" > /dev/null
DESTDIR="$tmp/c2-noinst" meson install -C "$tmp/c2" > /dev/null
if [ -n "$(find "$tmp/c2-noinst" -path '*upcie*' 2> /dev/null)" ]; then
	echo "a wrapped uPCIe installed with skip-install=true" >&2
	exit 1
fi
echo "meson: installed and wrapped consumers built"
