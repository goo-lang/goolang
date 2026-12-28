#!/usr/bin/env bash
# Does a function allocate memory in each call?
#
# Goo has no garbage collector. A function that gives the correct result and
# leaves one block in each call passes every test of its output, and a program
# that calls it in a loop uses more and more memory. So this probe runs a program
# with N and with 100N calls and counts the blocks that it ALLOCATES (valgrind).
# The two counts must be equal. The count is exact, and a loaded computer changes
# nothing.
#
# SRC is a program `prog KIND N` that makes N calls and prints N. Its kind
# `control` allocates in each call: its count must grow, or the probe measures
# nothing. Each KIND in the arguments must not grow.
#
# Usage: scripts/heap_growth_probe.sh SRC KIND..., from the root of the tree
#        scripts/heap_growth_probe.sh --self-test
# Exit: 0 pass, 1 fail (also without a compiler), 2 wrong arguments or no tree.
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
allocs=7; [ "$kind" = control ] && allocs=$((7 + n))
out=$n
case "$FAKE_CASE" in
    leak) [ "$kind" = second ] && allocs=$((7 + n)) ;;
    one) [ "$kind$n" = second10000 ] && allocs=8 ;;
    blind) allocs=7 ;;
    output) [ "$kind$n" = first10000 ] && out=9999 ;;
    nocount) allocs="" ;;
    crash) [ "$kind$n" = first10000 ] && exit 3 ;;
esac
echo "$out"
[ -n "$allocs" ] && printf "==1==   total heap usage: %'d allocs, 1 frees, 9 bytes allocated\n" "$allocs" >&2
exit 0
FAKE
    chmod +x "$WORK/bin/valgrind"
    fake_build "$WORK/fake" /bin/sh || return 2
    self_case() {
        local rc want="$2" text="$3" name="$1"
        shift 3
        PATH="$WORK/bin:$PATH" FAKE_CASE="$name" PREBUILT_heap="$WORK/fake.bin" "$SELF" "$@" > "$WORK/case" 2>&1
        rc=$?
        if [ "$rc" -eq "$want" ] && grep -q -- "$text" "$WORK/case"; then
            echo "  $name: exit $rc, as wanted"
        else
            echo "  FAIL: $name gave exit $rc, wanted $want and the text '$text'"
            sed 's/^/    /' "$WORK/case"
            bad=1
        fi
    }
    self_case good 0 "heap-growth-probe: PASS" x.goo first second
    self_case leak 1 "second: 9900 more blocks for 9900 more calls" x.goo first second
    self_case one 1 "second: 1 more blocks for 9900 more calls" x.goo first second
    self_case blind 1 "this probe measures nothing" x.goo first second
    self_case output 1 "printed '9999', wanted '10000'" x.goo first second
    self_case nocount 1 "valgrind gave no count" x.goo first second
    self_case crash 1 "first 10000 did not run" x.goo first second
    self_case nokind 2 "Usage" x.goo
    if [ "$bad" -ne 0 ]; then echo "heap-growth-probe --self-test: FAIL"; return 1; fi
    echo "heap-growth-probe --self-test: PASS"
}
if [ "${1:-}" = "--self-test" ]; then
    self_test
    exit $?
fi

if [ "$#" -lt 2 ]; then
    echo "Usage: $0 SRC KIND..." >&2
    exit 2
fi
SRC="$1"
shift

if ! command -v valgrind > /dev/null 2>&1; then
    echo "heap-growth-probe: FAIL (valgrind not found)"
    exit 1
fi
get_fixture_bin heap "$WORK/program" "$SRC" on || exit 1

SMALL=100
LARGE=$((SMALL * 100))

# The blocks that the program allocates for `$1 $2`.
blocks() {
    local out count
    if ! out="$(valgrind --leak-check=no "$FIXTURE_BIN" "$1" "$2" 2> "$WORK/vg")"; then
        echo "  FAIL: $1 $2 did not run" >&2
        cat "$WORK/vg" >&2
        return 1
    fi
    if [ "$out" != "$2" ]; then
        echo "  FAIL: $1 $2 printed '$out', wanted '$2'" >&2
        return 1
    fi
    count="$(sed -n 's/^==[0-9]*== *total heap usage: \([0-9,]*\) allocs.*/\1/p' "$WORK/vg" | tr -d ,)"
    [ -n "$count" ] || { echo "  FAIL: valgrind gave no count" >&2; cat "$WORK/vg" >&2; return 1; }
    echo "$count"
}

# Sets GROWTH: the blocks that LARGE calls of kind $1 allocate above SMALL calls.
measure() {
    local small large
    small="$(blocks "$1" "$SMALL")" && large="$(blocks "$1" "$LARGE")" || return 1
    GROWTH=$((large - small))
    echo "  $1: $small blocks for $SMALL calls, $large for $LARGE"
}

echo "=== heap-growth-probe: $SRC does not allocate in each call ==="
fail=0
if ! measure control; then
    fail=1
elif [ "$GROWTH" -lt $((LARGE - SMALL)) ]; then
    echo "  FAIL: the control does not allocate in each call, so this probe measures nothing"
    fail=1
fi
for kind in "$@"; do
    if ! measure "$kind"; then
        fail=1
    elif [ "$GROWTH" -ne 0 ]; then
        echo "  FAIL: $kind: $GROWTH more blocks for $((LARGE - SMALL)) more calls"
        fail=1
    fi
done
if [ "$fail" -ne 0 ]; then echo "heap-growth-probe: FAIL"; exit 1; fi
echo "heap-growth-probe: PASS"
