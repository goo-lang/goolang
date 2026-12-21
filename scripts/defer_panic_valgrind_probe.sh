#!/usr/bin/env bash
# defer-panic-valgrind-probe: every program of the #528 matrix (a panic runs
# the deferred calls) under valgrind, with no memory error.
#
#   valgrind --leak-check=no --error-exitcode=99 ./program
#
# Input: DEFER_PANIC_PROBE_ROWS, "NAME:EXIT" words. NAME is a golden fixture
# in examples/ (its -O0 build comes from get_fixture_bin, scripts/
# prebuilt_fixture.sh) and EXIT is the exit code the program has by design. A
# panic program exits 2, so the exit code is no verdict on memory: valgrind's
# own --error-exitcode=99 is. The EXIT must still match, so a program that
# stops early for another reason (a crash, a hang cut by the timeout) is not
# read as clean.
#
# Leaks are not counted (--leak-check=no): this gate looks for a deferred call
# that frees an env it must not (an inline env is stack memory), reads a frame
# that has gone, or runs twice. Those are access errors. Where the process
# exits through a panic, every allocation is "leaked" by design.
#
# No `set -u` and no `pipefail`, like the other valgrind gates.

ROOT="$PWD"
cd "$ROOT" || exit 2
WORK="${TEST_TMPDIR:-build}"
mkdir -p "$WORK"
# shellcheck source=scripts/prebuilt_fixture.sh
. "$ROOT/scripts/prebuilt_fixture.sh" || exit 2

# --self-test runs this script on C programs with a known result. A probe that
# has only ever passed has not shown it can fail. Four children: a clean
# program that exits as wanted, a use-after-free, a clean program with the
# wrong exit code, and a failed compile. The last three must each fail.
self_test() {
    local w="$WORK/selftest.$$" me="defer-panic-valgrind-probe self-test"
    rm -rf "$w"; mkdir -p "$w"
    make_fakes "$w" || return 1
    fake_build "$w/good" "$w/good"; fake_build "$w/bad" "$w/bad"
    fake_build "$w/failed" "$w/good"; printf '1\n' > "$w/failed.compile_exit"
    run_child() {  # run_child NAME WANT: the script on the prebuilt fixture NAME
        env "DEFER_PANIC_PROBE_ROWS=$1:$2" "PREBUILT_$1=$w/$1.bin" \
            TEST_TMPDIR="$w" bash "$0" > "$w/$1.$2.out" 2>&1
    }
    run_child good 0 || { echo "$me: FAIL (a clean program reported as failure)"; cat "$w/good.0.out"; return 1; }
    run_child bad 0 && { echo "$me: FAIL (a use-after-free program reported as pass)"; return 1; }
    run_child good 2 && { echo "$me: FAIL (an unexpected exit code reported as pass)"; return 1; }
    run_child failed 0 && { echo "$me: FAIL (a failed compile reported as pass)"; return 1; }
    echo "$me: PASS"
}

if [ -z "${DEFER_PANIC_PROBE_ROWS:-}" ] && [ "${1:-}" != "--self-test" ]; then
    echo "defer-panic-valgrind-probe: FAIL (DEFER_PANIC_PROBE_ROWS is empty: no program to run)"
    exit 1
fi

if ! command -v valgrind > /dev/null 2>&1; then
    if [ "${GOO_PROBE_NO_SKIP:-0}" = 1 ]; then
        echo "defer-panic-valgrind-probe: FAIL (valgrind not found, and GOO_PROBE_NO_SKIP forbids a skip)"
        exit 1
    fi
    echo "valgrind not found — SKIPPED"
    exit 0
fi

if [ "${1:-}" = "--self-test" ]; then
    self_test || exit 1
    exit 0
fi

echo "=== defer-panic-valgrind-probe: #528 matrix (valgrind) ==="
fail=0; total=0
for row in $DEFER_PANIC_PROBE_ROWS; do
    name="${row%%:*}"
    want="${row##*:}"
    total=$((total+1))
    if ! get_fixture_bin "$name" "$WORK/$name" "examples/$name.goo" on; then
        echo "$name: FAIL (compile/link)"; fail=1; continue
    fi
    # The timeout turns a hang (a lock held across a panic) into a failure.
    timeout 120 valgrind --leak-check=no --error-exitcode=99 "$FIXTURE_BIN" \
        > "$WORK/$name.vg.out" 2> "$WORK/$name.vg.err"
    rc=$?
    # Without this line valgrind did not run, and an empty report reads as clean.
    if ! grep -q "ERROR SUMMARY" "$WORK/$name.vg.err"; then
        echo "$name: FAIL (valgrind wrote no ERROR SUMMARY, rc=$rc)"
        tail -20 "$WORK/$name.vg.err"
        fail=1
    elif grep -qE "Invalid read|Invalid write|Invalid free|Mismatched free|Conditional jump|uninitialised" "$WORK/$name.vg.err"; then
        echo "$name: FAIL (memory error — see $WORK/$name.vg.err)"
        grep -E -A6 "Invalid read|Invalid write|Invalid free|Mismatched free|Conditional jump|uninitialised" "$WORK/$name.vg.err" | head -40
        fail=1
    elif [ "$rc" -ne "$want" ]; then
        echo "$name: FAIL (exit $rc, want $want)"
        tail -20 "$WORK/$name.vg.err"
        fail=1
    else
        echo "$name: PASS (valgrind clean, exit $rc)"
    fi
done
if [ $fail -ne 0 ]; then echo "defer-panic-valgrind-probe: FAIL"; exit 1; fi
echo "defer-panic-valgrind-probe: PASS ($total/$total clean)"
