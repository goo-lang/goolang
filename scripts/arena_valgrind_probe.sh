#!/usr/bin/env bash
# arena-valgrind-probe: the arena golden matrix, run under valgrind for a
# use-after-free or a double free at block exit.
#
#   valgrind --leak-check=no --error-exitcode=99 ./probe
#
# Leaks are IGNORED (--leak-check=no): the prototype's goo_alloc never frees,
# so every heap allocation is a "leak" and that is expected, not a bug. Only a
# memory-access error trips this gate: exit 99, or the literal "Invalid read",
# "Invalid write", "Invalid free" or "double free" in valgrind's own report.
#
# Moved out of the Makefile recipe (Task 7 of the Bazel plan; the recipe is
# deleted). The names come from ARENA_FREE_PROBE_NAMES, which the Bazel target
# sets from its one list (tests/probes/BUILD). Each binary comes from get_fixture_bin
# (scripts/prebuilt_fixture.sh): a build action under Bazel, a compile here
# under Make. Like the recipe, no `set -u` and no `pipefail`.

# The working directory is the repository root under make (the recipe runs from
# it) and the runfiles root under Bazel. No git: a symlink must not lead out
# of the sandbox (scripts/symlink_escape_lint.sh).
ROOT="$PWD"
cd "$ROOT" || exit 2
case "${COMPILER:-}" in
    "") COMPILER="$ROOT/bin/goo" ;;
    /*) ;;
    *) COMPILER="$ROOT/$COMPILER" ;;
esac
WORK="${TEST_TMPDIR:-build}"
mkdir -p "$WORK"
# shellcheck source=scripts/prebuilt_fixture.sh
. "$ROOT/scripts/prebuilt_fixture.sh" || exit 2

# --self-test runs this script on C programs with a known result. A probe that
# has only ever passed has not shown it can fail. The three runs below are the
# teeth of this script AND of scripts/prebuilt_fixture.sh (its `# TEETH:`).
self_test() {
    local w="$WORK/selftest.$$" me="arena-valgrind-probe self-test"
    rm -rf "$w"; mkdir -p "$w"
    make_fakes "$w" || return 1
    fake_build "$w/good" "$w/good"; fake_build "$w/bad" "$w/bad"
    fake_build "$w/failed" "$w/good"; printf '1\n' > "$w/failed.compile_exit"
    run_child() {  # run_child NAME: the script on the prebuilt fixture NAME
        env ARENA_FREE_PROBE_NAMES="$1" "PREBUILT_$1=$w/$1.bin" \
            TEST_TMPDIR="$w" bash "$0" > "$w/$1.out" 2>&1
    }
    run_child good || { echo "$me: FAIL (a clean program reported as failure)"; cat "$w/good.out"; return 1; }
    run_child bad && { echo "$me: FAIL (a use-after-free program reported as pass)"; return 1; }
    run_child failed && { echo "$me: FAIL (a failed compile reported as pass)"; return 1; }
    ARENA_FREE_PROBE_NAMES=good env "PREBUILT_DIR=$w/none" TEST_TMPDIR="$w" \
        bash "$0" > "$w/dir.out" 2>&1 && { echo "$me: FAIL (a missing prebuilt binary reported as pass)"; return 1; }
    echo "$me: PASS"
}

if [ -z "${ARENA_FREE_PROBE_NAMES:-}" ] && [ "${1:-}" != "--self-test" ]; then
    echo "arena-valgrind-probe: FAIL (ARENA_FREE_PROBE_NAMES is empty: no fixture to run)"
    exit 1
fi

if ! command -v valgrind > /dev/null 2>&1; then
    if [ "${GOO_PROBE_NO_SKIP:-0}" = 1 ]; then
        echo "arena-valgrind-probe: FAIL (valgrind not found, and GOO_PROBE_NO_SKIP forbids a skip)"
        exit 1
    fi
    echo "valgrind not found — SKIPPED"
    exit 0
fi

# The self-test runs ONLY when asked (`--self-test`): its own Bazel target runs
# it, so a gate run does not pay for it. The children that it starts
# run the assertions below.
if [ "${1:-}" = "--self-test" ]; then
    self_test || exit 1
    exit 0
fi

echo "=== arena-valgrind-probe: Task 6 UAF/double-free gate (valgrind) ==="
fail=0; total=0
for name in $ARENA_FREE_PROBE_NAMES; do
    total=$((total+1))
    if ! get_fixture_bin "$name" "$WORK/$name" "examples/$name.goo" on; then
        echo "$name: FAIL (compile/link)"; fail=1; continue
    fi
    valgrind --leak-check=no --error-exitcode=99 "$FIXTURE_BIN" \
        > "$WORK/$name.vg.out" 2> "$WORK/$name.vg.err"
    rc=$?
    if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" "$WORK/$name.vg.err"; then
        echo "$name: FAIL (valgrind rc=$rc — see $WORK/$name.vg.err)"
        tail -40 "$WORK/$name.vg.err"
        fail=1
    else
        echo "$name: PASS (valgrind clean, rc=$rc)"
    fi
done
if [ $fail -ne 0 ]; then echo "arena-valgrind-probe: FAIL"; exit 1; fi
echo "arena-valgrind-probe: PASS ($total/$total clean)"
