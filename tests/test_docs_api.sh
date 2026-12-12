#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>
#
# test_docs_api.sh fails when a header in include/upcie/ or
# include/upcie/experimental/ has no entry in docs/src/api.md.
root="$1"
rc=0
for path in "$root"/include/upcie/*.h "$root"/include/upcie/experimental/*.h; do
	header="${path#"$root"/include/upcie/}"
	if ! grep -qF "{doxygenfile} upcie/$header" "$root/docs/src/api.md"; then
		echo "not ok - $header has no entry in docs/src/api.md"
		rc=1
	fi
done
[ "$rc" -eq 0 ] && echo "ok - every header in include/upcie/ and include/upcie/experimental/ has an entry in docs/src/api.md"
exit "$rc"
