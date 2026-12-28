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
# Some packages leak today, because ARC frees no object that a field holds. For
# these, KIND=K says that exactly K blocks stay at the exit for each call. A
# larger number is a new leak. A smaller number is a repair of the compiler: make
# K smaller, so that the leak cannot come back.
#
# Usage: scripts/heap_growth_probe.sh SRC KIND[=K]..., from the root of the tree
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
left=3; [ "$kind" = keeps ] && { allocs=$((7 + 5 * n)); left=$((3 + 2 * n)); }
out=$n
case "$FAKE_CASE" in
    leak) [ "$kind" = second ] && allocs=$((7 + n)) ;;
    one) [ "$kind$n" = second10000 ] && allocs=8 ;;
    blind) allocs=7 ;;
    output) [ "$kind$n" = first10000 ] && out=9999 ;;
    nocount) allocs="" ;;
    more) [ "$kind$n" = keeps10000 ] && left=$((left + 1)) ;;
    fewer) [ "$kind$n" = keeps10000 ] && left=$((left - 1)) ;;
    noleft) left="" ;;
    crash) [ "$kind$n" = first10000 ] && exit 3 ;;
esac
echo "$out"
[ -n "$left" ] && printf "==1==     in use at exit: 9 bytes in %'d blocks\n" "$left" >&2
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
    self_case keep 0 "heap-growth-probe: PASS" x.goo first keeps=2
    self_case more 1 "keeps: 19801 more blocks stay for 9900 more calls, wanted 19800" x.goo first keeps=2
    self_case fewer 1 "keeps: 19799 more blocks stay for 9900 more calls, wanted 19800" x.goo first keeps=2
    self_case noleft 1 "valgrind gave no count" x.goo first keeps=2
    self_case nokind 2 "Usage" x.goo
    self_case badnumber 2 "Usage" x.goo first=
    if [ "$bad" -ne 0 ]; then echo "heap-growth-probe --self-test: FAIL"; return 1; fi
    echo "heap-growth-probe --self-test: PASS"
}
if [ "${1:-}" = "--self-test" ]; then
    self_test
    exit $?
fi

usage() {
    echo "Usage: $0 SRC KIND[=K]..." >&2
    exit 2
}
[ "$#" -ge 2 ] || usage
for arg in "${@:2}"; do
    [[ "$arg" =~ ^[A-Za-z0-9_]+(=[0-9]+)?$ ]] || usage
done
SRC="$1"
shift

if ! command -v valgrind > /dev/null 2>&1; then
    echo "heap-growth-probe: FAIL (valgrind not found)"
    exit 1
fi
get_fixture_bin heap "$WORK/program" "$SRC" on || exit 1

SMALL=100
LARGE=$((SMALL * 100))

# The blocks of the program for `$1 $2`: with $3 = allocated, all that it
# allocates, and with $3 = kept, those that are in use at the exit.
blocks() {
    local out count line
    if ! out="$(valgrind --leak-check=no "$FIXTURE_BIN" "$1" "$2" 2> "$WORK/vg")"; then
        echo "  FAIL: $1 $2 did not run" >&2
        cat "$WORK/vg" >&2
        return 1
    fi
    if [ "$out" != "$2" ]; then
        echo "  FAIL: $1 $2 printed '$out', wanted '$2'" >&2
        return 1
    fi
    case "$3" in
        allocated) line='total heap usage: \([0-9,]*\) allocs' ;;
        kept) line='in use at exit: [0-9,]* bytes in \([0-9,]*\) blocks' ;;
    esac
    count="$(sed -n "s/^==[0-9]*== *$line.*/\\1/p" "$WORK/vg" | tr -d ,)"
    [ -n "$count" ] || { echo "  FAIL: valgrind gave no count" >&2; cat "$WORK/vg" >&2; return 1; }
    echo "$count"
}

# Sets GROWTH: the blocks ($2, allocated or kept) of LARGE calls of kind $1 above
# those of SMALL calls.
measure() {
    local small large
    small="$(blocks "$1" "$SMALL" "$2")" && large="$(blocks "$1" "$LARGE" "$2")" || return 1
    GROWTH=$((large - small))
    echo "  $1: $small blocks $2 for $SMALL calls, $large for $LARGE"
}

CALLS=$((LARGE - SMALL))
echo "=== heap-growth-probe: $SRC ==="
fail=0
if ! measure control allocated; then
    fail=1
elif [ "$GROWTH" -lt "$CALLS" ]; then
    echo "  FAIL: the control does not allocate in each call, so this probe measures nothing"
    fail=1
fi
for arg in "$@"; do
    kind="${arg%%=*}"
    if [ "$kind" = "$arg" ]; then
        if ! measure "$kind" allocated; then
            fail=1
        elif [ "$GROWTH" -ne 0 ]; then
            echo "  FAIL: $kind: $GROWTH more blocks for $CALLS more calls"
            fail=1
        fi
    else
        wanted=$((${arg#*=} * CALLS))
        if ! measure "$kind" kept; then
            fail=1
        elif [ "$GROWTH" -ne "$wanted" ]; then
            echo "  FAIL: $kind: $GROWTH more blocks stay for $CALLS more calls, wanted $wanted"
            fail=1
        fi
    fi
done
if [ "$fail" -ne 0 ]; then echo "heap-growth-probe: FAIL"; exit 1; fi
echo "heap-growth-probe: PASS"
