#!/usr/bin/env bash
# goostd_pkg_dirs.sh — print the stdlib SHIP LIST, one source of truth.
#
# Output: space separated `<import path>:<goostd dir>` words, for example
#     strings:goostd/strings unicode/utf8:goostd/utf8 ...
# The list comes from tests/stdlib/goostd-packages.txt. A row ships when it
# has a goostd directory (column 2 is not `-`). A Goo package that is a C shim
# has `-` there and is not part of the list.
#
# Callers: check_stdlib_coverage.sh, doc_claims_probe.sh, package_toolchain.sh.
# No script reads another script's source text for this list. A caller MUST
# stop when this script fails: an empty list would ship a toolchain with no
# standard library, and a probe that gets nothing would pass on nothing.
#
# TEETH: scripts/stdlib_api_ratchet.sh
#
# Usage: goostd_pkg_dirs.sh [table]   (default: the table of the tree that
# holds this script)
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TABLE="${1:-$ROOT/tests/stdlib/goostd-packages.txt}"

if [ ! -f "$TABLE" ]; then
	echo "goostd_pkg_dirs: FAIL ($TABLE not found)" >&2
	exit 1
fi

# awk runs in the `if` condition, so its own exit status is the one tested.
if ! LIST="$(awk '$1 !~ /^#/ && NF >= 3 && $2 != "-" {printf "%s%s:%s", (n++ ? " " : ""), $1, $2}' "$TABLE")"; then
	echo "goostd_pkg_dirs: FAIL (could not read $TABLE)" >&2
	exit 1
fi
if [ -z "$LIST" ]; then
	echo "goostd_pkg_dirs: FAIL (empty ship list: $TABLE has no row with a goostd directory)" >&2
	exit 1
fi
printf '%s\n' "$LIST"
