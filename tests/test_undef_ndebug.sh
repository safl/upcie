#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>
#
# test_undef_ndebug.sh fails when a C file in tests/ calls assert() and does
# not undefine NDEBUG before its first #include. With NDEBUG defined, such a
# test passes without checking anything.
root="$1"
rc=0
for path in "$root"/tests/*.c; do
	if ! awk '
		/^#undef NDEBUG$/ { undef = 1 }
		/^#include/ && !included { included = 1; early = undef }
		/(^|[^_[:alnum:]])assert\(/ { asserts = 1 }
		END { exit asserts && !early }
	' "$path"; then
		echo "not ok - ${path#"$root"/} calls assert() and does not undefine NDEBUG before its first #include"
		rc=1
	fi
done
[ "$rc" -eq 0 ] && echo "ok - every C file in tests/ that calls assert() undefines NDEBUG before its first #include"
exit "$rc"
