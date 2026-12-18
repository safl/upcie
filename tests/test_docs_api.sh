#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>
#
# Fails when a header under include/upcie/ has no entry in docs/src/api.md
root="$1"
rc=0
for path in "$root"/include/upcie/*.h; do
	header="${path##*/}"
	if ! grep -qF "{doxygenfile} upcie/$header" "$root/docs/src/api.md"; then
		echo "not ok - $header has no entry in docs/src/api.md"
		rc=1
	fi
done
[ "$rc" -eq 0 ] && echo "ok - every header has an entry in docs/src/api.md"
exit "$rc"
