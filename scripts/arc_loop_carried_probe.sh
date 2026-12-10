#!/usr/bin/env bash
# arc-loop-carried-probe: moved out of the Makefile recipe (Task 7 of the Bazel plan) so that
# Make and Bazel run ONE copy of the assertions. The text of the recipe is
# kept: it ran under `sh -c` with no `set -u` and no `pipefail`, and this
# script keeps both off on purpose, because the recipe reads variables that a
# branch never set.
#
# The compile of each fixture goes through get_fixture_bin
# (scripts/prebuilt_fixture.sh): under Bazel a build action made the binary,
# under Make this script compiles it.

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

if ! command -v valgrind > /dev/null 2>&1; then
  if [ "${GOO_PROBE_NO_SKIP:-0}" = 1 ]; then
    echo "arc-loop-carried-probe: FAIL (valgrind not found, and GOO_PROBE_NO_SKIP forbids a skip)"
    exit 1
  fi
  echo "valgrind not found — SKIPPED"
  exit 0
fi
self_test() {
    local w="$WORK/selftest.$$" me="arc-loop-carried-probe self-test"
    rm -rf "$w"; mkdir -p "$w"
    make_fakes "$w" || return 1
    # run_child OFF_PROGRAM ON_PROGRAM: this script on a prebuilt pair.
    run_child() {
        fake_build "$w/off" "$w/$1"; fake_build "$w/on" "$w/$2"
        env "PREBUILT_arc_lc_off=$w/off.bin" "PREBUILT_arc_lc_on=$w/on.bin" \
            TEST_TMPDIR="$w" bash "$0" > "$w/out" 2>&1
    }
    run_child leaky good || { echo "$me: FAIL (a leaking control and a clean build reported as failure)"; cat "$w/out"; return 1; }
    run_child leaky leaky && { echo "$me: FAIL (a release that reclaims nothing reported as pass)"; return 1; }
    run_child leaky bad && { echo "$me: FAIL (an invalid read in the release build reported as pass)"; return 1; }
    run_child good good && { echo "$me: FAIL (a control that leaks nothing reported as pass)"; return 1; }
    echo "$me: PASS"
}

# The self-test runs ONLY when asked (`--self-test`): its own Bazel target runs
# it, so a gate run does not pay for it. The children that it starts
# run the assertions below.
if [ "${1:-}" = "--self-test" ]; then
    self_test || exit 1
    exit 0
fi
echo "=== arc-loop-carried-probe: iteration-end release + the carried store ==="
fail=0; \
get_fixture_bin arc_lc_off "$WORK/arc_lc_off" examples/arc_loop_carried_probe.goo off || exit 1; \
BIN_arc_lc_off="$FIXTURE_BIN"; \
get_fixture_bin arc_lc_on "$WORK/arc_lc_on" examples/arc_loop_carried_probe.goo on || exit 1; \
BIN_arc_lc_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_lc_off" > $WORK/arc_lc_off.out 2> $WORK/arc_lc_off.vg; \
lost_off=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_lc_off.vg | tr -d ,); \
if [ -z "$lost_off" ] || [ "$lost_off" -eq 0 ]; then \
  echo "  FAIL: with GOO_ARC_RELEASE=0 nothing leaked — the probe measures nothing"; \
  fail=1; \
else \
  echo "  release OFF: $lost_off bytes leaked (expected — there is something to reclaim)"; \
fi; \
valgrind --leak-check=full --errors-for-leak-kinds=none --error-exitcode=99 \
  "$BIN_arc_lc_on" > $WORK/arc_lc_on.out 2> $WORK/arc_lc_on.vg; \
rc=$?; \
lost_on=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_lc_on.vg | tr -d ,); \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_lc_on.vg; then \
  echo "  FAIL: THE LOOP-CARRIED STORE WAS RELEASED — a local outliving its iteration was freed (rc=$rc)"; \
  grep -B2 -A8 "Invalid read" $WORK/arc_lc_on.vg | head -30; \
  fail=1; \
else \
  echo "  release ON:  valgrind clean — the carried store was refused"; \
fi; \
if [ -n "$lost_on" ] && [ -n "$lost_off" ] && [ "$lost_on" -ge "$lost_off" ]; then \
  echo "  FAIL: release ON reclaimed nothing ($lost_on vs $lost_off) — iteration-end placement is not firing"; \
  fail=1; \
else \
  echo "  reclaimed:   $lost_off -> $lost_on bytes across the six loop exit paths"; \
fi; \
if ! diff -q $WORK/arc_lc_off.out $WORK/arc_lc_on.out > /dev/null 2>&1; then \
  echo "  FAIL: output differs between release OFF and ON"; \
  diff $WORK/arc_lc_off.out $WORK/arc_lc_on.out | head -10; fail=1; \
else \
  echo "  output:      identical with release off and on"; \
fi; \
if [ $fail -ne 0 ]; then echo "arc-loop-carried-probe: FAIL"; exit 1; fi; \
echo "arc-loop-carried-probe: PASS"
