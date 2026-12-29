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
#        runtime_optimized_probe.sh --self-test
set -euo pipefail

PROBE="runtime-optimized-probe"
fail() { echo "$PROBE: FAIL — $1"; exit 1; }

# judge NAME: read the debug data of one archive, as readelf prints it, from the standard input.
judge() {
    local objects count slow
    # One line for each object with debug data: its name, and the number of optimised functions.
    objects="$(awk '
        /^File: /              { object = $2; sub(/.*\(/, "", object); sub(/\)$/, "", object) }
        /DW_TAG_subprogram/    { functions[object]++ }
        /DW_AT_(call_all_calls|GNU_all_call_sites)/ { optimised[object]++ }
        END { for (o in functions) print o, optimised[o] + 0 }' | LC_ALL=C sort)"
    count="$(grep -c . <<<"$objects" || true)"
    if [ "$count" -lt 10 ]; then
        echo "$1 has debug data for $count objects, so the check sees too little"
        return 1
    fi
    slow="$(awk '$2 == 0 { print $1 }' <<<"$objects")"
    if [ -n "$slow" ]; then
        echo "$1 has objects with no optimisation: $(tr '\n' ' ' <<<"$slow")"
        return 1
    fi
    echo "$1: $count objects, all optimised"
}

# dump OPTIMISED SLOW: the text of readelf for an archive with that number of objects of each kind.
dump() {
    local i
    for ((i = 0; i < $1 + $2; i++)); do
        printf 'File: lib.a(unit%d.o)\n <1><2a>: Abbrev Number: 2 (DW_TAG_subprogram)\n' "$i"
        if [ "$i" -lt "$1" ]; then printf '    <3b>   DW_AT_call_all_calls: 1\n'; fi
    done
}

# expect VERDICT TEXT OPTIMISED SLOW: the verdict (0 or 1) and a part of the message.
expect() {
    local message verdict=0
    message="$(dump "$3" "$4" | judge lib.a)" || verdict=1
    [ "$verdict" = "$1" ] || fail "self-test: $3 optimised and $4 slow objects gave verdict $verdict: $message"
    grep -qF -- "$2" <<<"$message" || fail "self-test: the message has no '$2': $message"
    echo "  self-test: $message"
}

self_test() {
    expect 0 "12 objects, all optimised" 12 0
    expect 1 "no optimisation: unit11.o" 11 1
    expect 1 "for 9 objects" 9 0
    expect 1 "for 0 objects" 0 0
    echo "$PROBE --self-test: PASS"
}

[ "$#" -gt 0 ] || fail "name the archives"
if [ "$1" = "--self-test" ]; then
    self_test
    exit 0
fi

command -v readelf >/dev/null || fail "readelf is necessary"
for archive in "$@"; do
    [ -f "$archive" ] || fail "no archive at $archive"
    # readelf warns about objects of the archive that have no debug data.
    message="$(readelf --debug-dump=info "$archive" 2>/dev/null | judge "$(basename "$archive")")" || fail "${message:-readelf failed for $archive}"
    echo "  $message"
done
echo "$PROBE: PASS"
