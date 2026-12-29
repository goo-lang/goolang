#!/bin/bash
# runtime-optimized probe: each object of the runtime archives is optimised.
#
# Why this exists. The build takes --compilation_mode=dbg, which adds -g and no -O. So the runtime
# library in each compiled program had no optimisation, and nothing showed it: the programs were
# correct and only slow. A program with many small allocations ran 2.8 times faster with -O2.
#
# The sign is DW_AT_call_all_calls in the debug data. clang and gcc write it for a function only
# when they optimise it. An object without debug data, for example of the vendored NNG, has no
# sign and is not counted.
#
# Usage: runtime_optimized_probe.sh ARCHIVE...
set -euo pipefail

fail() { echo "runtime-optimized-probe: FAIL — $1"; exit 1; }
[ "$#" -gt 0 ] || fail "name the archives"
command -v readelf >/dev/null || fail "readelf is necessary"

for archive in "$@"; do
    [ -f "$archive" ] || fail "no archive at $archive"
    # One line for each object with debug data: its name, and the number of optimised functions.
    objects="$(readelf --debug-dump=info "$archive" 2>/dev/null | awk '
        /^File: /              { object = $2; sub(/.*\(/, "", object); sub(/\)$/, "", object) }
        /DW_TAG_subprogram/    { functions[object]++ }
        /DW_AT_(call_all_calls|GNU_all_call_sites)/ { optimised[object]++ }
        END { for (o in functions) print o, optimised[o] + 0 }' | LC_ALL=C sort)"
    count="$(grep -c . <<<"$objects" || true)"
    [ "$count" -ge 10 ] || fail "$archive has debug data for $count objects, so the check sees too little"
    slow="$(awk '$2 == 0 { print $1 }' <<<"$objects")"
    [ -z "$slow" ] || fail "$archive has objects with no optimisation: $(tr '\n' ' ' <<<"$slow")"
    echo "  $(basename "$archive"): $count objects, all optimised"
done
echo "runtime-optimized-probe: PASS"
