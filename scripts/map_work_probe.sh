#!/usr/bin/env bash
# Is the work of a map operation independent of the size of the map?
#
# A map once was a linked list and nothing more, so a program that counted
# 60,000 numbers took 3.6 seconds and the same program in Go 0.004. This probe
# counts INSTRUCTIONS (cachegrind) and not time, so a loaded computer changes
# nothing. It runs tests/probes/map_work.goo with N and with 4N keys. An index
# makes that 4 times the work, and a list 16 times.
#
# The kind `scan` is the control: a search in a slice. It must show quadratic
# work, or the probe measures nothing.
#
# Usage: scripts/map_work_probe.sh [--self-test], from the root of the tree
# Exit: 0 pass, 1 fail, 2 the tree or the compiler is missing.
set -uo pipefail

SELF="$(cd "$(dirname "$0")" && pwd)/$(basename "$0")"

case "${COMPILER:-}" in
    ""|/*) ;;
    *) COMPILER="$PWD/$COMPILER" ;;
esac
ROOT="$PWD"
COMPILER="${COMPILER:-$ROOT/bin/goo}"
WORK="$(mktemp -d)" || exit 2
trap 'rm -rf "$WORK"' EXIT

# shellcheck source=scripts/prebuilt_fixture.sh
. "$ROOT/scripts/prebuilt_fixture.sh" || exit 2

# --self-test: this script against a `valgrind` that prints counts with a known
# growth. Each case differs from the first one in one property.
self_test() {
    local bad=0
    mkdir "$WORK/bin" || return 2
    cat > "$WORK/bin/valgrind" <<'FAKE'
#!/usr/bin/env bash
kind="${*: -2:1}"; n="${*: -1}"
linear=$((1000000 + n * 1000)); square=$((1000000 + n * n * 10))
count=$linear; [ "$kind" = scan ] && count=$square
out=$n; [ "$kind" = int ] && out=$((n * (n + 1) / 2 + n / 2))
case "$FAKE_CASE" in
    list) [ "$kind" = struct ] && count=$square ;;
    blind) count=$linear ;;
    output) [ "$kind$n" = string1600 ] && out=1599 ;;
    nocount) count="" ;;
    crash) [ "$kind$n" = int1600 ] && exit 3 ;;
esac
echo "$out"
echo "==1== I   refs:      $count" >&2
FAKE
    chmod +x "$WORK/bin/valgrind"
    fake_build "$WORK/fake" /bin/sh || return 2
    self_case() {
        local rc
        PATH="$WORK/bin:$PATH" FAKE_CASE="$1" PREBUILT_mw="$WORK/fake.bin" "$SELF" > "$WORK/case" 2>&1
        rc=$?
        if [ "$rc" -eq "$2" ] && grep -q -- "$3" "$WORK/case"; then
            echo "  $1: exit $rc, as wanted"
        else
            echo "  FAIL: $1 gave exit $rc, wanted $2 and the text '$3'"
            sed 's/^/    /' "$WORK/case"
            bad=1
        fi
    }
    self_case good 0 "map-work-probe: PASS"
    self_case list 1 "struct: 4 times the keys cost more"
    self_case blind 1 "this probe measures nothing"
    self_case output 1 "printed '1599', wanted '1600'"
    self_case nocount 1 "cachegrind gave no count"
    self_case crash 1 "int 1600 did not run"
    if [ "$bad" -ne 0 ]; then echo "map-work-probe --self-test: FAIL"; return 1; fi
    echo "map-work-probe --self-test: PASS"
}
if [ "${1:-}" = "--self-test" ]; then
    self_test
    exit $?
fi

if ! command -v valgrind > /dev/null 2>&1; then
    echo "map-work-probe: FAIL (valgrind not found)"
    exit 1
fi
get_fixture_bin mw "$WORK/map_work" tests/probes/map_work.goo on || exit 1

SMALL=400
LARGE=$((SMALL * 4))
fail=0

# The instructions of `map_work $1 $2`. $3 is the output that the run must give.
instructions() {
    local out count
    if ! out="$(valgrind --tool=cachegrind --cache-sim=no --cachegrind-out-file=/dev/null \
        "$FIXTURE_BIN" "$1" "$2" 2> "$WORK/vg")"; then
        echo "  FAIL: $1 $2 did not run" >&2
        cat "$WORK/vg" >&2
        return 1
    fi
    if [ "$out" != "$3" ]; then
        echo "  FAIL: $1 $2 printed '$out', wanted '$3'" >&2
        return 1
    fi
    count="$(sed -n 's/^==[0-9]*== I *refs: *\([0-9,]*\).*/\1/p' "$WORK/vg" | tr -d ,)"
    [ -n "$count" ] || { echo "  FAIL: cachegrind gave no count" >&2; cat "$WORK/vg" >&2; return 1; }
    echo "$count"
}

# $1 kind, $2 and $3 the outputs for SMALL and LARGE. Sets RATIO, times 10.
measure() {
    local none small large
    none="$(instructions "$1" 0 0)" && small="$(instructions "$1" "$SMALL" "$2")" &&
        large="$(instructions "$1" "$LARGE" "$3")" || return 1
    RATIO=$(((large - none) * 10 / (small - none)))
    echo "  $1: $((small - none)) instructions for $SMALL keys, $((large - none)) for $LARGE, ratio $((RATIO / 10)).$((RATIO % 10))"
}

# len() over the fill gives N(N+1)/2, and pop() takes out the second half.
sum() { echo $(($1 * ($1 + 1) / 2 + $1 / 2)); }

echo "=== map-work-probe: the work of a map operation does not grow with the map ==="
if ! measure scan "$SMALL" "$LARGE"; then
    fail=1
elif [ "$RATIO" -lt 100 ]; then
    echo "  FAIL: the control has a ratio below 10, so this probe measures nothing"
    fail=1
fi
for kind in int string struct churn; do
    if [ "$kind" = int ]; then want=("$(sum $SMALL)" "$(sum $LARGE)"); else want=("$SMALL" "$LARGE"); fi
    if ! measure "$kind" "${want[@]}"; then
        fail=1
    elif [ "$RATIO" -gt 50 ]; then
        echo "  FAIL: $kind: 4 times the keys cost more than 5 times the work"
        fail=1
    fi
done
if [ "$fail" -ne 0 ]; then echo "map-work-probe: FAIL"; exit 1; fi
echo "map-work-probe: PASS"
