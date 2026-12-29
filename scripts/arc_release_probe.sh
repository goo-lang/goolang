#!/usr/bin/env bash
# arc-release-probe: moved out of the Makefile recipe (Task 7 of the Bazel plan) so that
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
    echo "arc-release-probe: FAIL (valgrind not found, and GOO_PROBE_NO_SKIP forbids a skip)"
    exit 1
  fi
  echo "valgrind not found — SKIPPED"
  exit 0
fi
# check_global_address_ir FILE: the two functions that store the address of a
# global (init path and store path) contain no call. Each holds one such store,
# and that count is the control that the two bodies were found.
check_global_address_ir() {
    local body stores calls
    body="$(sed -n '/^define .*@goo\.global_init(/,/^}/p; /^define .*@goo_main\.setp(/,/^}/p' "$1")"
    stores="$(grep -cE 'store ptr @goo_main\.base, ptr @goo_main\.[pq],' <<< "$body")"
    calls="$(grep -cE '\bcall\b' <<< "$body")"
    if [ "$stores" -ne 2 ]; then
        echo "  FAIL: found $stores store(s) of the address of a global, not 2 — the check reads the wrong code"
        return 1
    fi
    if [ "$calls" -ne 0 ]; then
        echo "  FAIL: $calls call(s) next to a store of the address of a global — it has no header"
        grep -nE '\bcall\b' <<< "$body" | head -3
        return 1
    fi
}

# Each row is a function of examples/arc_loop_var_slot_probe.goo, its allocations,
# and those of them that a loop repeats. A function with 0 rows out of a loop
# proves nothing alone, so the rows that must allocate are the controls.
# __goo_lit_0 is the KNOWN LIMIT of a function literal: its row states the present
# result, not the goal.
LOOP_VAR_SLOTS="onStack 0 0
shadowed 0 0
twoNames 0 0
structHeader 0 0
inGeneric__string 0 0
onHeap 2 1
selfHeld 2 1
inGo 8 0
goKeeps 3 2
goRange 2 2
goMethod 3 2
sharedName 0 0
sharedKeeps 1 0
__goo_lit_0 2 1"

# count_allocs FILE: "function total in-loop" for each function of an IR text. A
# block that a loop repeats is known by its label.
count_allocs() {
    awk '
        /^define / { fn = $0; sub(/\(.*/, "", fn); sub(/.*@(goo_main\.)?/, "", fn); loop = 0; total[fn] = 0; inloop[fn] = 0; next }
        /^[A-Za-z_][A-Za-z_.0-9]*:/ { loop = /^(for|range|intrange|maprange|chanrange)\.(cond|body|post)[0-9]*:/; next }
        /call .*@goo_alloc\(/ { total[fn]++; if (loop) inloop[fn]++ }
        END { for (f in total) print f, total[f], inloop[f] }
    ' "$1"
}

check_loop_var_slot_ir() {
    local counts fn total inloop got bad=0
    counts="$(count_allocs "$1")"
    while read -r fn total inloop; do
        got="$(awk -v f="$fn" '$1 == f { print $2, $3 }' <<< "$counts")"
        if [ "$got" != "$total $inloop" ]; then
            echo "  FAIL: $fn allocates '${got:-nothing, it is absent}' (total, in a loop), not '$total $inloop'"
            bad=1
        fi
    done <<< "$LOOP_VAR_SLOTS"
    return "$bad"
}

# fake_slot_ir FUNCTION TOTAL INLOOP: an IR text that agrees with the table, but
# for one function, which gets these numbers. For the self-test.
fake_slot_ir() {
    local fn total inloop i
    while read -r fn total inloop; do
        [ "$fn" = "$1" ] && { total="$2"; inloop="$3"; }
        printf 'define i64 @goo_main.%s(i64 %%0) {\nentry:\n' "$fn"
        for ((i = inloop; i < total; i++)); do printf '  %%p = call ptr @goo_alloc(i64 8)\n'; done
        printf 'for.body:\n'
        for ((i = 0; i < inloop; i++)); do printf '  %%q = call ptr @goo_alloc(i64 8)\n'; done
        printf '  ret i64 0\n}\n'
    done <<< "$LOOP_VAR_SLOTS"
}

self_test() {
    local w="$WORK/selftest.$$" me="arc-release-probe self-test"
    rm -rf "$w"; mkdir -p "$w"
    make_fakes "$w" || return 1
    # The gaddr build is IR text and not a program. ir_mark is the clean text
    # plus one runtime call on the stored address, the defect that leg looks for.
    local body='  store ptr @goo_main.base, ptr @goo_main.%s, align 8\n  ret void\n}\n'
    # shellcheck disable=SC2059
    { printf 'define void @goo_main.setp() {\n'"$body" p
      printf 'define void @goo.global_init() {\n'"$body" q; } > "$w/ir_good"
    sed 's/^  ret void/  call void @goo_release(ptr @goo_main.base)\n&/' "$w/ir_good" > "$w/ir_mark"
    check_global_address_ir "$w/ir_good" || { echo "$me: FAIL (a clean IR text reported as failure)"; return 1; }
    check_global_address_ir "$w/ir_mark" > /dev/null && { echo "$me: FAIL (a runtime call on the address of a global reported as pass)"; return 1; }
    check_global_address_ir "$w/good.c" > /dev/null && { echo "$me: FAIL (a text without the two stores reported as pass)"; return 1; }
    fake_slot_ir none 0 0 > "$w/slot_good"
    fake_slot_ir onStack 1 1 > "$w/slot_leak"
    fake_slot_ir onHeap 0 0 > "$w/slot_blind"
    fake_slot_ir inGo 8 1 > "$w/slot_moved"
    fake_slot_ir __goo_lit_0 0 0 > "$w/slot_stale"
    check_loop_var_slot_ir "$w/slot_good" || { echo "$me: FAIL (the counts of the table reported as failure)"; return 1; }
    check_loop_var_slot_ir "$w/slot_leak" > /dev/null && { echo "$me: FAIL (a heap slot for each iteration reported as pass)"; return 1; }
    check_loop_var_slot_ir "$w/slot_blind" > /dev/null && { echo "$me: FAIL (a text with no allocation in onHeap reported as pass)"; return 1; }
    check_loop_var_slot_ir "$w/slot_moved" > /dev/null && { echo "$me: FAIL (an allocation that moved into a loop reported as pass)"; return 1; }
    check_loop_var_slot_ir "$w/slot_stale" > /dev/null && { echo "$me: FAIL (a changed limit of a function literal reported as pass)"; return 1; }
    local keys k
    keys="$(grep -oE '^get_fixture_bin [a-z_]+' "$0" | cut -d' ' -f2)"
    [ -n "$keys" ] || { echo "$me: FAIL (found no build key in $0)"; return 1; }
    # run_child KEY PROGRAM: every build is a clean program (a leaking one for
    # each *_off control), except build KEY, which is PROGRAM.
    run_child() {
        local args=()
        for k in $keys; do
            local prog=good
            case "$k" in *_off) prog=leaky ;; arc_gaddr) prog=ir_good ;; arc_lvslot) prog=slot_good ;; esac
            [ "$k" = "$1" ] && prog="$2"
            fake_build "$w/$k" "$w/$prog"
            args+=("PREBUILT_$k=$w/$k.bin")
        done
        env "${args[@]}" TEST_TMPDIR="$w" bash "$0" > "$w/out" 2>&1
    }
    run_child none good || { echo "$me: FAIL (a clean set of builds reported as failure)"; cat "$w/out"; return 1; }
    run_child arc_on bad && { echo "$me: FAIL (an invalid read in a release build reported as pass)"; return 1; }
    run_child arc_sl_on leaky && { echo "$me: FAIL (a release build that leaks reported as pass)"; return 1; }
    run_child arc_off good && { echo "$me: FAIL (a control that leaks nothing reported as pass)"; return 1; }
    run_child arc_lvslot slot_leak && { echo "$me: FAIL (a build with a heap slot for each iteration reported as pass)"; return 1; }
    run_child arc_sub bad && { echo "$me: FAIL (an invalid read in the sub-slice build reported as pass)"; return 1; }
    echo "$me: PASS"
}

# The self-test runs ONLY when asked (`--self-test`): its own Bazel target runs
# it, so a gate run does not pay for it. The children that it starts
# run the assertions below.
if [ "${1:-}" = "--self-test" ]; then
    self_test || exit 1
    exit 0
fi
echo "=== arc-release-probe: T4 release emission (valgrind, differential) ==="
fail=0; \
get_fixture_bin arc_off "$WORK/arc_off" examples/arc_release_probe.goo off || exit 1; \
BIN_arc_off="$FIXTURE_BIN"; \
get_fixture_bin arc_on "$WORK/arc_on" examples/arc_release_probe.goo on || exit 1; \
BIN_arc_on="$FIXTURE_BIN"; \
get_fixture_bin arc_esc "$WORK/arc_esc" examples/arc_release_escape_probe.goo on || exit 1; \
BIN_arc_esc="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_off" > /dev/null 2> $WORK/arc_off.vg; \
lost_off=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_off.vg | tr -d ,); \
if [ -z "$lost_off" ] || [ "$lost_off" -eq 0 ]; then \
  echo "  FAIL: with GOO_ARC_RELEASE=0 nothing leaked — the probe measures nothing"; \
  fail=1; \
else \
  echo "  release OFF: $lost_off bytes leaked (expected — the probe has something to measure)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_on" > /dev/null 2> $WORK/arc_on.vg; \
rc=$?; \
lost_on=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_on.vg | tr -d ,); \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_on.vg; then \
  echo "  FAIL: release ON is not valgrind-clean (rc=$rc)"; tail -30 $WORK/arc_on.vg; fail=1; \
elif [ -n "$lost_on" ] && [ "$lost_on" -ne 0 ]; then \
  echo "  FAIL: release ON still leaked $lost_on bytes"; fail=1; \
else \
  echo "  release ON:  valgrind clean, 0 bytes leaked (was $lost_off)"; \
fi; \
valgrind --error-exitcode=99 "$BIN_arc_esc" > /dev/null 2> $WORK/arc_esc.vg; \
rc=$?; \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_esc.vg; then \
  echo "  FAIL: an ESCAPING local was released (rc=$rc)"; tail -30 $WORK/arc_esc.vg; fail=1; \
else \
  echo "  escape probe: clean — the plan refused the returned local"; \
fi; \
get_fixture_bin arc_sl_off "$WORK/arc_sl_off" examples/arc_release_slice_probe.goo off || exit 1; \
BIN_arc_sl_off="$FIXTURE_BIN"; \
get_fixture_bin arc_sl_on "$WORK/arc_sl_on" examples/arc_release_slice_probe.goo on || exit 1; \
BIN_arc_sl_on="$FIXTURE_BIN"; \
get_fixture_bin arc_sub "$WORK/arc_sub" examples/arc_release_subslice_probe.goo on || exit 1; \
BIN_arc_sub="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_sl_off" > /dev/null 2> $WORK/arc_sl_off.vg; \
sl_off=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_sl_off.vg | tr -d ,); \
if [ -z "$sl_off" ] || [ "$sl_off" -eq 0 ]; then \
  echo "  FAIL: slice probe with GOO_ARC_RELEASE=0 did not leak — it measures nothing"; fail=1; \
else \
  echo "  slice OFF: $sl_off bytes leaked (expected)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_sl_on" > /dev/null 2> $WORK/arc_sl_on.vg; \
rc=$?; \
sl_on=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_sl_on.vg | tr -d ,); \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_sl_on.vg; then \
  echo "  FAIL: slice release is not valgrind-clean (rc=$rc)"; tail -30 $WORK/arc_sl_on.vg; fail=1; \
elif [ -n "$sl_on" ] && [ "$sl_on" -ne 0 ]; then \
  echo "  FAIL: slice release ON still leaked $sl_on bytes"; fail=1; \
else \
  echo "  slice ON:    valgrind clean, 0 bytes leaked (was $sl_off)"; \
fi; \
get_fixture_bin arc_ap_off "$WORK/arc_ap_off" examples/arc_release_append_probe.goo off || exit 1; \
BIN_arc_ap_off="$FIXTURE_BIN"; \
get_fixture_bin arc_ap_on "$WORK/arc_ap_on" examples/arc_release_append_probe.goo on || exit 1; \
BIN_arc_ap_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_ap_off" > /dev/null 2> $WORK/arc_ap_off.vg; \
ap_off=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_ap_off.vg | tr -d ,); \
if [ -z "$ap_off" ] || [ "$ap_off" -eq 0 ]; then \
  echo "  FAIL: append probe with GOO_ARC_RELEASE=0 did not leak — it measures nothing"; fail=1; \
else \
  echo "  append OFF: $ap_off bytes leaked (expected)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_ap_on" > /dev/null 2> $WORK/arc_ap_on.vg; \
rc=$?; \
ap_on=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_ap_on.vg | tr -d ,); \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_ap_on.vg; then \
  echo "  FAIL: self-append release is not valgrind-clean (rc=$rc)"; tail -30 $WORK/arc_ap_on.vg; fail=1; \
elif [ -n "$ap_on" ] && [ "$ap_on" -ne 0 ]; then \
  echo "  FAIL: self-append release ON still leaked $ap_on bytes"; fail=1; \
else \
  echo "  append ON:   valgrind clean, 0 bytes leaked (was $ap_off)"; \
fi; \
valgrind --leak-check=no --error-exitcode=99 "$BIN_arc_sub" > /dev/null 2> $WORK/arc_sub.vg; \
rc=$?; \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_sub.vg; then \
  echo "  FAIL: a SUB-SLICE was released — an interior pointer reached free() (rc=$rc)"; \
  tail -30 $WORK/arc_sub.vg; fail=1; \
else \
  echo "  sub-slice:   clean — the interior pointer was never released"; \
fi; \
get_fixture_bin arc_str_off "$WORK/arc_str_off" examples/arc_release_string_probe.goo off || exit 1; \
BIN_arc_str_off="$FIXTURE_BIN"; \
get_fixture_bin arc_str_on "$WORK/arc_str_on" examples/arc_release_string_probe.goo on || exit 1; \
BIN_arc_str_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_str_off" > /dev/null 2> $WORK/arc_str_off.vg; \
str_off=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_str_off.vg | tr -d ,); \
if [ -z "$str_off" ] || [ "$str_off" -eq 0 ]; then \
  echo "  FAIL: string probe with GOO_ARC_RELEASE=0 did not leak — it measures nothing"; fail=1; \
else \
  echo "  string OFF: $str_off bytes leaked (expected)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_str_on" > /dev/null 2> $WORK/arc_str_on.vg; \
rc=$?; \
str_on=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_str_on.vg | tr -d ,); \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_str_on.vg; then \
  echo "  FAIL: string release is not valgrind-clean (rc=$rc)"; tail -30 $WORK/arc_str_on.vg; fail=1; \
elif [ -n "$str_on" ] && [ "$str_on" -ne 0 ]; then \
  echo "  FAIL: string release ON still leaked $str_on bytes"; fail=1; \
else \
  echo "  string ON:   valgrind clean, 0 bytes leaked (was $str_off)"; \
fi; \
get_fixture_bin arc_mv_off "$WORK/arc_mv_off" examples/arc_release_method_value_probe.goo off || exit 1; \
BIN_arc_mv_off="$FIXTURE_BIN"; \
get_fixture_bin arc_mv_on "$WORK/arc_mv_on" examples/arc_release_method_value_probe.goo on || exit 1; \
BIN_arc_mv_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_mv_off" > /dev/null 2> $WORK/arc_mv_off.vg; \
mv_off=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_mv_off.vg | tr -d ,); \
if [ -z "$mv_off" ] || [ "$mv_off" -eq 0 ]; then \
  echo "  FAIL: method-value probe with GOO_ARC_RELEASE=0 did not leak — it measures nothing"; fail=1; \
else \
  echo "  method value OFF: $mv_off bytes leaked (expected)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_mv_on" > /dev/null 2> $WORK/arc_mv_on.vg; \
rc=$?; \
mv_on=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_mv_on.vg | tr -d ,); \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_mv_on.vg; then \
  echo "  FAIL: method-value release is not valgrind-clean (rc=$rc)"; tail -30 $WORK/arc_mv_on.vg; fail=1; \
elif [ -n "$mv_on" ] && [ "$mv_on" -ne 0 ]; then \
  echo "  FAIL: method-value release ON still leaked $mv_on bytes"; fail=1; \
else \
  echo "  method value ON: valgrind clean, 0 bytes leaked (was $mv_off)"; \
fi; \
get_fixture_bin arc_mr_off "$WORK/arc_mr_off" examples/arc_release_multi_result_probe.goo off || exit 1; \
BIN_arc_mr_off="$FIXTURE_BIN"; \
get_fixture_bin arc_mr_on "$WORK/arc_mr_on" examples/arc_release_multi_result_probe.goo on || exit 1; \
BIN_arc_mr_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_mr_off" > /dev/null 2> $WORK/arc_mr_off.vg; \
mr_off=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_mr_off.vg | tr -d ,); \
if [ -z "$mr_off" ] || [ "$mr_off" -eq 0 ]; then \
  echo "  FAIL: multi-result probe with GOO_ARC_RELEASE=0 did not leak — it measures nothing"; fail=1; \
else \
  echo "  multi-result OFF: $mr_off bytes leaked (expected)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_mr_on" > /dev/null 2> $WORK/arc_mr_on.vg; \
rc=$?; \
mr_on=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_mr_on.vg | tr -d ,); \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_mr_on.vg; then \
  echo "  FAIL: multi-result release is not valgrind-clean (rc=$rc)"; tail -30 $WORK/arc_mr_on.vg; fail=1; \
elif [ -n "$mr_on" ] && [ "$mr_on" -ne 0 ]; then \
  echo "  FAIL: multi-result release ON still leaked $mr_on bytes"; fail=1; \
else \
  echo "  multi-result ON: valgrind clean, 0 bytes leaked (was $mr_off)"; \
fi; \
get_fixture_bin arc_substr_off "$WORK/arc_substr_off" examples/arc_release_substring_probe.goo off || exit 1; \
BIN_arc_substr_off="$FIXTURE_BIN"; \
get_fixture_bin arc_substr_on "$WORK/arc_substr_on" examples/arc_release_substring_probe.goo on || exit 1; \
BIN_arc_substr_on="$FIXTURE_BIN"; \
"$BIN_arc_substr_off" > $WORK/arc_substr_off.out 2>&1; \
valgrind --error-exitcode=99 "$BIN_arc_substr_on" > $WORK/arc_substr_on.out 2> $WORK/arc_substr.vg; \
rc=$?; \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_substr.vg; then \
  echo "  FAIL: a SUBSTRING was released — an interior pointer reached goo_release (rc=$rc)"; \
  tail -30 $WORK/arc_substr.vg; fail=1; \
elif ! cmp -s $WORK/arc_substr_off.out $WORK/arc_substr_on.out; then \
  echo "  FAIL: substring output DIFFERS from the GOO_ARC_RELEASE=0 control"; \
  echo "        A released substring decremented eight PAYLOAD bytes in place."; \
  diff $WORK/arc_substr_off.out $WORK/arc_substr_on.out | head -5; fail=1; \
else \
  echo "  substring:   clean, and output matches the control"; \
fi; \
get_fixture_bin arc_cond_off "$WORK/arc_cond_off" examples/arc_release_cond_probe.goo off || exit 1; \
BIN_arc_cond_off="$FIXTURE_BIN"; \
get_fixture_bin arc_cond_on "$WORK/arc_cond_on" examples/arc_release_cond_probe.goo on || exit 1; \
BIN_arc_cond_on="$FIXTURE_BIN"; \
valgrind --leak-check=no --error-exitcode=99 "$BIN_arc_cond_on" > /dev/null 2> $WORK/arc_cond_err.vg; \
rc=$?; \
if [ $rc -ne 0 ] || grep -qE "Use of uninitialised|Invalid read|Invalid write|Invalid free|double free" $WORK/arc_cond_err.vg; then \
  echo "  FAIL: a CONDITIONALLY-declared local was released (rc=$rc)"; \
  echo "        goo_release read a slot the taken path never wrote."; \
  tail -30 $WORK/arc_cond_err.vg; fail=1; \
else \
  echo "  conditional: clean — the unwritten slot was never released"; \
fi; \
valgrind --leak-check=full "$BIN_arc_cond_off" > /dev/null 2> $WORK/arc_cond_offl.vg; \
valgrind --leak-check=full "$BIN_arc_cond_on"  > /dev/null 2> $WORK/arc_cond_onl.vg; \
c_off=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_cond_offl.vg | tr -d ,); \
c_on=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_cond_onl.vg | tr -d ,); \
if [ -z "$c_on" ]; then c_on=0; fi; \
if [ -z "$c_off" ] || [ "$c_off" -eq 0 ]; then \
  echo "  FAIL: cond probe with GOO_ARC_RELEASE=0 did not leak — it measures nothing"; fail=1; \
elif [ "$c_on" -ne 0 ]; then \
  echo "  FAIL: a conditionally-declared local was NOT reclaimed ($c_off -> $c_on)"; \
  echo "        the entry-block zero store is what makes it releasable."; fail=1; \
else \
  echo "  conditional: $c_off -> $c_on bytes (the branch-local reclaims too)"; \
fi; \
get_fixture_bin arc_sw_off "$WORK/arc_sw_off" examples/arc_release_switch_probe.goo off || exit 1; \
BIN_arc_sw_off="$FIXTURE_BIN"; \
get_fixture_bin arc_sw_on "$WORK/arc_sw_on" examples/arc_release_switch_probe.goo on || exit 1; \
BIN_arc_sw_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_sw_off" > /dev/null 2> $WORK/arc_sw_off.vg; \
sw_off=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_sw_off.vg | tr -d ,); \
if [ -z "$sw_off" ] || [ "$sw_off" -eq 0 ]; then \
  echo "  FAIL: switch probe with GOO_ARC_RELEASE=0 did not leak — it measures nothing"; fail=1; \
else \
  echo "  switch OFF: $sw_off bytes leaked (expected)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_sw_on" > /dev/null 2> $WORK/arc_sw_on.vg; \
rc=$?; \
sw_on=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_sw_on.vg | tr -d ,); \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_sw_on.vg; then \
  echo "  FAIL: switch release is not valgrind-clean (rc=$rc)"; tail -30 $WORK/arc_sw_on.vg; fail=1; \
elif [ -n "$sw_on" ] && [ "$sw_on" -ne 0 ]; then \
  echo "  FAIL: a function containing a switch still leaked $sw_on bytes"; \
  echo "        the walk stopped reading switch again — row 17 is the unit-level canary."; fail=1; \
else \
  echo "  switch ON:   valgrind clean, 0 bytes leaked (was $sw_off)"; \
fi; \
get_fixture_bin arc_map_off "$WORK/arc_map_off" examples/arc_release_map_probe.goo off || exit 1; \
BIN_arc_map_off="$FIXTURE_BIN"; \
get_fixture_bin arc_map_on "$WORK/arc_map_on" examples/arc_release_map_probe.goo on || exit 1; \
BIN_arc_map_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_map_off" > /dev/null 2> $WORK/arc_map_off.vg; \
m_offd=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_map_off.vg | tr -d ,); \
m_offi=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_map_off.vg | tr -d ,); \
if [ -z "$m_offd" ] || [ "$m_offd" -eq 0 ]; then \
  echo "  FAIL: map probe with GOO_ARC_RELEASE=0 did not leak — it measures nothing"; fail=1; \
else \
  echo "  map OFF:  $m_offd direct + $m_offi indirect bytes leaked (expected)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_map_on" > /dev/null 2> $WORK/arc_map_on.vg; \
rc=$?; \
m_ond=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_map_on.vg | tr -d ,); \
m_oni=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_map_on.vg | tr -d ,); \
if [ -z "$m_ond" ]; then m_ond=0; fi; if [ -z "$m_oni" ]; then m_oni=0; fi; \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_map_on.vg; then \
  echo "  FAIL: map release is not valgrind-clean (rc=$rc)"; tail -30 $WORK/arc_map_on.vg; fail=1; \
elif [ "$m_ond" -ne 0 ] || [ "$m_oni" -ne 0 ]; then \
  echo "  FAIL: map release left $m_ond direct + $m_oni indirect bytes"; \
  echo "        the INDIRECT figure is the entry chain — goo_map_dtor is what reaches it."; fail=1; \
else \
  echo "  map ON:   valgrind clean, 0 bytes (was $m_offd + $m_offi)"; \
fi; \
get_fixture_bin arc_mapkey "$WORK/arc_mapkey" examples/arc_release_mapkey_probe.goo on || exit 1; \
BIN_arc_mapkey="$FIXTURE_BIN"; \
valgrind --leak-check=no --error-exitcode=99 "$BIN_arc_mapkey" > /dev/null 2> $WORK/arc_mapkey.vg; \
rc=$?; \
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_mapkey.vg; then \
  echo "  FAIL: the map destructor freed a KEY (rc=$rc)"; \
  echo "        the map owns only its copy of a string key, never the string of the program."; \
  tail -30 $WORK/arc_mapkey.vg; fail=1; \
else \
  echo "  map key:  clean — a shared key survived 1000 map destructions"; \
fi; \
get_fixture_bin arc_mko_off "$WORK/arc_mko_off" examples/arc_release_map_key_probe.goo off || exit 1; \
BIN_arc_mko_off="$FIXTURE_BIN"; \
get_fixture_bin arc_mko_on "$WORK/arc_mko_on" examples/arc_release_map_key_probe.goo on || exit 1; \
BIN_arc_mko_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_mko_off" > $WORK/arc_mko_off.out 2> $WORK/arc_mko_off.vg; \
mko_d=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_mko_off.vg | tr -d , ); \
mko_i=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_mko_off.vg | tr -d , ); \
mko_off=$(( ${mko_d:-0} + ${mko_i:-0} )); \
if [ "$mko_off" -eq 0 ]; then \
  echo "  FAIL: owned-key probe leaked nothing with the release OFF — it measures nothing"; fail=1; \
else \
  echo "  owned key OFF: $mko_off bytes leaked (${mko_d:-0} direct + ${mko_i:-0} indirect)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_mko_on" > $WORK/arc_mko_on.out 2> $WORK/arc_mko_on.vg; \
rc=$?; \
mko_d2=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_mko_on.vg | tr -d , ); \
mko_i2=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_mko_on.vg | tr -d , ); \
mko_on=$(( ${mko_d2:-0} + ${mko_i2:-0} )); \
: "ORDER MATTERS. --error-exitcode=99 fires on a LEAK as well as on an" ; \
: "invalid access, so testing rc first reported a plain leak as a double" ; \
: "free. Measured: the borrow-instead-of-own mutation printed 'the map" ; \
: "freed a key it did not own' when the keys had merely leaked. Grep for" ; \
: "the access first, then the leak, and leave rc as the catch-all." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_mko_on.vg; then \
  echo "  FAIL: the map freed a key it did not own"; tail -30 $WORK/arc_mko_on.vg; fail=1; \
elif [ "$mko_on" -ne 0 ]; then \
  echo "  FAIL: owned-key probe still leaked $mko_on bytes — the keys were not reclaimed"; fail=1; \
elif [ $rc -ne 0 ]; then \
  echo "  FAIL: valgrind exited $rc with no leak and no invalid access — read the log"; \
  tail -30 $WORK/arc_mko_on.vg; fail=1; \
elif ! diff -q $WORK/arc_mko_off.out $WORK/arc_mko_on.out > /dev/null; then \
  echo "  FAIL: owned-key probe output differs from the GOO_ARC_RELEASE=0 control"; fail=1; \
else \
  echo "  owned key ON:  clean, 0 bytes, output matches the control (was $mko_off)"; \
fi; \
get_fixture_bin arc_se_off "$WORK/arc_se_off" examples/arc_release_slice_elem_probe.goo off || exit 1; \
BIN_arc_se_off="$FIXTURE_BIN"; \
get_fixture_bin arc_se_on "$WORK/arc_se_on" examples/arc_release_slice_elem_probe.goo on || exit 1; \
BIN_arc_se_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_se_off" > $WORK/arc_se_off.out 2> $WORK/arc_se_off.vg; \
se_d=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_se_off.vg | tr -d , ); \
se_i=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_se_off.vg | tr -d , ); \
se_off=$(( ${se_d:-0} + ${se_i:-0} )); \
if [ "$se_off" -eq 0 ]; then \
  echo "  FAIL: slice-elem probe leaked nothing with the release OFF — it measures nothing"; fail=1; \
else \
  echo "  slice elem OFF: $se_off bytes leaked (${se_d:-0} direct + ${se_i:-0} indirect)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_se_on" > $WORK/arc_se_on.out 2> $WORK/arc_se_on.vg; \
rc=$?; \
se_d2=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_se_on.vg | tr -d , ); \
se_i2=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_se_on.vg | tr -d , ); \
se_on=$(( ${se_d2:-0} + ${se_i2:-0} )); \
: "Access first, then leak, then rc -- see the owned-key block above for why." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_se_on.vg; then \
  echo "  FAIL: the slice released an element it did not own"; tail -30 $WORK/arc_se_on.vg; fail=1; \
elif [ "$se_on" -ne 0 ]; then \
  echo "  FAIL: slice-elem probe still leaked $se_on bytes — the elements were not reclaimed"; fail=1; \
elif [ $rc -ne 0 ]; then \
  echo "  FAIL: valgrind exited $rc with no leak and no invalid access — read the log"; \
  tail -30 $WORK/arc_se_on.vg; fail=1; \
elif ! diff -q $WORK/arc_se_off.out $WORK/arc_se_on.out > /dev/null; then \
  echo "  FAIL: slice-elem probe output differs from the GOO_ARC_RELEASE=0 control"; fail=1; \
else \
  echo "  slice elem ON:  clean, 0 bytes, output matches the control (was $se_off)"; \
fi; \
get_fixture_bin arc_be "$WORK/arc_be" examples/arc_release_borrowed_elem_probe.goo on || exit 1; \
BIN_arc_be="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_be" > /dev/null 2> $WORK/arc_be.vg; \
: "LEAKS ARE EXPECTED HERE and must NOT be asserted on. The borrowed string" ; \
: "is loop-scoped in main, so condition 4 refuses it and nothing releases" ; \
: "it. What this probe asserts is that nothing releases it WRONGLY, which" ; \
: "shows up as an invalid access rather than as a leak count." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_be.vg; then \
  echo "  FAIL: a slice released an element it BORROWED — the caller's string was freed"; \
  grep -E "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_be.vg | head -3; \
  fail=1; \
else \
  echo "  borrowed elem: clean — a caller-owned string survived 1000 releases"; \
fi; \
get_fixture_bin arc_spl_off "$WORK/arc_spl_off" examples/arc_release_split_elems_probe.goo off || exit 1; \
BIN_arc_spl_off="$FIXTURE_BIN"; \
get_fixture_bin arc_spl_on "$WORK/arc_spl_on" examples/arc_release_split_elems_probe.goo on || exit 1; \
BIN_arc_spl_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_spl_off" > $WORK/arc_spl_off.out 2> $WORK/arc_spl_off.vg; \
spl_d=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_spl_off.vg | tr -d , ); \
spl_i=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_spl_off.vg | tr -d , ); \
spl_off=$(( ${spl_d:-0} + ${spl_i:-0} )); \
if [ "$spl_off" -eq 0 ]; then \
  echo "  FAIL: split-elem probe leaked nothing with the release OFF — it measures nothing"; fail=1; \
else \
  echo "  split elem OFF: $spl_off bytes leaked (${spl_d:-0} direct + ${spl_i:-0} indirect)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_spl_on" > $WORK/arc_spl_on.out 2> $WORK/arc_spl_on.vg; \
rc=$?; \
spl_d2=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_spl_on.vg | tr -d , ); \
spl_i2=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_spl_on.vg | tr -d , ); \
spl_on=$(( ${spl_d2:-0} + ${spl_i2:-0} )); \
: "Access first, then leak, then rc -- see the owned-key block above for why." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_spl_on.vg; then \
  echo "  FAIL: the Split result released an element it did not own"; tail -30 $WORK/arc_spl_on.vg; fail=1; \
elif [ "$spl_on" -ne 0 ]; then \
  echo "  FAIL: split-elem probe still leaked $spl_on bytes — the elements were not reclaimed"; fail=1; \
elif [ $rc -ne 0 ]; then \
  echo "  FAIL: valgrind exited $rc with no leak and no invalid access — read the log"; \
  tail -30 $WORK/arc_spl_on.vg; fail=1; \
elif ! diff -q $WORK/arc_spl_off.out $WORK/arc_spl_on.out > /dev/null; then \
  echo "  FAIL: split-elem probe output differs from the GOO_ARC_RELEASE=0 control"; fail=1; \
else \
  echo "  split elem ON:  clean, 0 bytes, output matches the control (was $spl_off)"; \
fi; \
get_fixture_bin arc_splb "$WORK/arc_splb" examples/arc_release_split_borrowed_probe.goo on || exit 1; \
BIN_arc_splb="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_splb" > /dev/null 2> $WORK/arc_splb.vg; \
: "LEAKS ARE EXPECTED HERE and must NOT be asserted on. The local correctly" ; \
: "REFUSES element ownership because one element is borrowed, so Split's own" ; \
: "parts leak. A wrong claim shows up as an invalid access, not a leak count." ; \
: "NO BACKTICKS in these comment strings -- the shell runs them." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_splb.vg; then \
  echo "  FAIL: a Split result released a BORROWED element — the caller's string was freed"; \
  grep -E "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_splb.vg | head -3; \
  fail=1; \
else \
  echo "  split borrowed: clean — mixed provenance refused the whole local"; \
fi; \
get_fixture_bin arc_sple "$WORK/arc_sple" examples/arc_release_split_escape_probe.goo on || exit 1; \
BIN_arc_sple="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_sple" > /dev/null 2> $WORK/arc_sple.vg; \
: "Same rule: the returned elements leak because nothing here is eligible." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_sple.vg; then \
  echo "  FAIL: a Split result released elements that ESCAPED into the return value"; \
  grep -E "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_sple.vg | head -3; \
  fail=1; \
else \
  echo "  split escape:  clean — condition 1 refused a local whose elements leave"; \
fi; \
get_fixture_bin arc_err_off "$WORK/arc_err_off" examples/arc_release_error_probe.goo off || exit 1; \
BIN_arc_err_off="$FIXTURE_BIN"; \
get_fixture_bin arc_err_on "$WORK/arc_err_on" examples/arc_release_error_probe.goo on || exit 1; \
BIN_arc_err_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_err_off" > $WORK/arc_err_off.out 2> $WORK/arc_err_off.vg; \
ed=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_err_off.vg | tr -d , ); \
ei=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_err_off.vg | tr -d , ); \
e_off=$(( ${ed:-0} + ${ei:-0} )); \
if [ "$e_off" -eq 0 ]; then \
  echo "  FAIL: error probe leaked nothing with the release OFF — it measures nothing"; fail=1; \
else \
  echo "  error OFF: $e_off bytes leaked (${ed:-0} direct + ${ei:-0} indirect)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_err_on" > $WORK/arc_err_on.out 2> $WORK/arc_err_on.vg; \
rc=$?; \
ed2=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_err_on.vg | tr -d , ); \
ei2=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_err_on.vg | tr -d , ); \
e_on=$(( ${ed2:-0} + ${ei2:-0} )); \
: "Access first, then leak, then rc -- see the owned-key block above for why." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_err_on.vg; then \
  echo "  FAIL: an error local was released while still live"; tail -30 $WORK/arc_err_on.vg; fail=1; \
elif [ "$e_on" -ne 0 ]; then \
  echo "  FAIL: error probe still leaked $e_on bytes"; fail=1; \
elif [ $rc -ne 0 ]; then \
  echo "  FAIL: valgrind exited $rc with no leak and no invalid access — read the log"; \
  tail -30 $WORK/arc_err_on.vg; fail=1; \
elif ! diff -q $WORK/arc_err_off.out $WORK/arc_err_on.out > /dev/null; then \
  echo "  FAIL: error probe output differs from the GOO_ARC_RELEASE=0 control"; fail=1; \
else \
  echo "  error ON:   clean, 0 bytes, output matches the control (was $e_off)"; \
fi; \
get_fixture_bin arc_unw "$WORK/arc_unw" examples/arc_release_unwrap_probe.goo on || exit 1; \
BIN_arc_unw="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_unw" > /dev/null 2> $WORK/arc_unw.vg; \
: "LEAKS ARE EXPECTED HERE and must NOT be asserted on -- base is passed to" ; \
: "fmt.Errorf, which is non_retaining = 0, so base escapes and condition 2" ; \
: "refuses it. NO BACKTICKS in these strings." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_unw.vg; then \
  echo "  FAIL: an UNWRAPPED error was released — it points into its parent"; \
  grep -E "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_unw.vg | head -3; \
  fail=1; \
else \
  echo "  unwrap:     clean — a borrowed inner error survived 1000 releases"; \
fi; \
get_fixture_bin arc_glob "$WORK/arc_glob" examples/arc_release_global_probe.goo on || exit 1; \
BIN_arc_glob="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_glob" > /dev/null 2> $WORK/arc_glob.vg; \
grc=$?; \
: "LEAKS ARE EXPECTED HERE and must NOT be asserted on. A package-level" ; \
: "global keeps its object for the whole program, and no store releases" ; \
: "the replaced one. What this asserts is that nothing releases it" ; \
: "WRONGLY. NO BACKTICKS in these." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_glob.vg; then \
  echo "  FAIL: a value reached through a package-level global was released"; \
  grep -E "Invalid read|Invalid write|Invalid free" $WORK/arc_glob.vg | head -3; \
  fail=1; \
elif grep -q "reference count 0" $WORK/arc_glob.vg; then \
  echo "  FAIL: a global's object was over-released (refcount hit 0)"; fail=1; \
elif [ $grc -ne 0 ]; then \
  echo "  FAIL: global probe exited $grc"; tail -20 $WORK/arc_glob.vg; fail=1; \
else \
  echo "  global:     clean — a sentinel error and a global pointer survived 100 calls"; \
fi; \
get_fixture_bin arc_np_off "$WORK/arc_np_off" examples/arc_release_nullable_ptr_probe.goo off || exit 1; \
BIN_arc_np_off="$FIXTURE_BIN"; \
get_fixture_bin arc_np_on "$WORK/arc_np_on" examples/arc_release_nullable_ptr_probe.goo on || exit 1; \
BIN_arc_np_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_np_off" > $WORK/arc_np_off.out 2> $WORK/arc_np_off.vg; \
npd=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_np_off.vg | tr -d , ); \
npi=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_np_off.vg | tr -d , ); \
np_off=$(( ${npd:-0} + ${npi:-0} )); \
if [ "$np_off" -eq 0 ]; then \
  echo "  FAIL: nullable-ptr probe leaked nothing with release OFF — it measures nothing"; fail=1; \
else \
  echo "  nptr OFF:   $np_off bytes leaked (${npd:-0} direct + ${npi:-0} indirect)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_np_on" > $WORK/arc_np_on.out 2> $WORK/arc_np_on.vg; \
rc=$?; \
npd2=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_np_on.vg | tr -d , ); \
npi2=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_np_on.vg | tr -d , ); \
np_on=$(( ${npd2:-0} + ${npi2:-0} )); \
: "I5 belt-and-braces gate. A non-error ?*int must NOT get goo_error_dtor" ; \
: "-- it has no message field, so that dtor reads garbage bytes as a" ; \
: "pointer. Widening the dtor test past type_is_error shows up here as" ; \
: "an invalid access or a refcount-0 panic, not as a leak-count change." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_np_on.vg; then \
  echo "  FAIL: a non-error ?*T local was released unsafely (wrong dtor?)"; tail -30 $WORK/arc_np_on.vg; fail=1; \
elif grep -q "reference count 0" $WORK/arc_np_on.vg; then \
  echo "  FAIL: a non-error ?*T local was over-released (refcount hit 0)"; fail=1; \
elif [ "$np_on" -ne 0 ]; then \
  echo "  FAIL: nullable-ptr probe still leaked $np_on bytes"; fail=1; \
elif [ $rc -ne 0 ]; then \
  echo "  FAIL: valgrind exited $rc with no leak and no invalid access — read the log"; \
  tail -30 $WORK/arc_np_on.vg; fail=1; \
elif ! diff -q $WORK/arc_np_off.out $WORK/arc_np_on.out > /dev/null; then \
  echo "  FAIL: nullable-ptr probe output differs from the GOO_ARC_RELEASE=0 control"; fail=1; \
else \
  echo "  nptr ON:    clean, 0 bytes, no dtor misfire, output matches the control (was $np_off)"; \
fi; \
: "ADDRESS-OF-A-GLOBAL IS NOT AN ARC OBJECT. A runtime call on it reads" ; \
: "or writes a count at ptr-16, which for a plain module address is" ; \
: "somebody else's memory. .data is writable so a write is SILENT --" ; \
: "measured with gdb, a live libc pointer overwritten, program exit 0." ; \
: "AN IR CHECK, NOT A RUN: whether the corruption damages anything" ; \
: "depends on what the linker placed before base, so a runtime assert" ; \
: "would pass or fail by layout luck. NO BACKTICKS in these strings." ; \
get_fixture_bin arc_gaddr "$WORK/arc_gaddr.ll" examples/arc_global_addressof_probe.goo on --emit-llvm || exit 1; \
BIN_arc_gaddr="$FIXTURE_BIN"; \
if check_global_address_ir "$BIN_arc_gaddr"; then \
  echo "  gaddr:      clean — no call on a headerless global address (init and store)"; \
else \
  fail=1; \
fi; \
: "LOOP VARIABLE SLOTS. A slot on the heap is never freed, so a loop" ; \
: "variable gets one only when its address outlives the iteration. An IR" ; \
: "check, because a wrong slot changes no output. NO BACKTICKS here." ; \
get_fixture_bin arc_lvslot "$WORK/arc_lvslot.ll" examples/arc_loop_var_slot_probe.goo on --emit-llvm || exit 1; \
BIN_arc_lvslot="$FIXTURE_BIN"; \
if check_loop_var_slot_ir "$BIN_arc_lvslot"; then \
  echo "  lvslot:     clean — each function allocates the loop variable slots that the table states"; \
else \
  fail=1; \
fi; \
: "METHOD RESULT ALIASES RECEIVER. goo_error_message returns e->message" ; \
: "verbatim, so the string from e.Error is the error's own buffer. A" ; \
: "receiver is not a member of call->args, so call_taint's result union" ; \
: "was blind to it and a Goo helper returning e.Error looked owned." ; \
: "LEAKS ARE EXPECTED -- every refused local here is one the fix must" ; \
: "refuse. The signal is an invalid access. NO BACKTICKS in these strings." ; \
get_fixture_bin arc_mres "$WORK/arc_mres" examples/arc_release_method_result_probe.goo on || exit 1; \
BIN_arc_mres="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_mres" > $WORK/arc_mres.out 2> $WORK/arc_mres.vg; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_mres.vg; then \
  echo "  FAIL: a method RESULT was released — it may alias the receiver"; \
  grep -E "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_mres.vg | head -3; \
  fail=1; \
elif grep -q "reference count 0" $WORK/arc_mres.vg; then \
  echo "  FAIL: a method result was over-released (refcount hit 0)"; fail=1; \
else \
  echo "  mresult:    clean — a method result survived 1000 releases"; \
fi; \
: "TUPLE DESTRUCTURE. n, err := strconv.Atoi(s) is TWO targets and ONE" ; \
: "value. seed_names and the AST_MULTI_ASSIGN arm both recorded NULL when" ; \
: "the counts differed, so condition 2 refused EVERY target. Row 37 pins" ; \
: "the decision; this leg pins the bytes. The probe also carries a" ; \
: "borrow leg whose error ESCAPES through the return -- freeing that" ; \
: "one shows up as an Invalid read in main, not as a leak-count change." ; \
: "NO BACKTICKS OR PARENS IN THESE : LINES. sh expands a backtick inside" ; \
: "a double-quoted word, so a code snippet here runs as a command and" ; \
: "prints a syntax error into a gate log people then learn to ignore." ; \
get_fixture_bin arc_tup_off "$WORK/arc_tup_off" examples/arc_release_tuple_probe.goo off || exit 1; \
BIN_arc_tup_off="$FIXTURE_BIN"; \
get_fixture_bin arc_tup_on "$WORK/arc_tup_on" examples/arc_release_tuple_probe.goo on || exit 1; \
BIN_arc_tup_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_tup_off" > $WORK/arc_tup_off.out 2> $WORK/arc_tup_off.vg; \
tud=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_tup_off.vg | tr -d , ); \
tui=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_tup_off.vg | tr -d , ); \
tu_off=$(( ${tud:-0} + ${tui:-0} )); \
if [ "$tu_off" -eq 0 ]; then \
  echo "  FAIL: tuple probe leaked nothing with the release OFF — it measures nothing"; fail=1; \
else \
  echo "  tuple OFF:  $tu_off bytes leaked (${tud:-0} direct + ${tui:-0} indirect)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_tup_on" > $WORK/arc_tup_on.out 2> $WORK/arc_tup_on.vg; \
rc=$?; \
tud2=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_tup_on.vg | tr -d , ); \
tui2=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_tup_on.vg | tr -d , ); \
tu_on=$(( ${tud2:-0} + ${tui2:-0} )); \
: "Access first, then leak, then rc -- see the owned-key block above." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_tup_on.vg; then \
  echo "  FAIL: a tuple-destructured local was released while still live"; tail -30 $WORK/arc_tup_on.vg; fail=1; \
elif grep -q "reference count 0" $WORK/arc_tup_on.vg; then \
  echo "  FAIL: a tuple-destructured local was over-released (refcount hit 0)"; fail=1; \
elif [ "$tu_on" -ne 0 ]; then \
  echo "  FAIL: tuple probe still leaked $tu_on bytes"; fail=1; \
elif [ $rc -ne 0 ]; then \
  echo "  FAIL: valgrind exited $rc with no leak and no invalid access — read the log"; \
  tail -30 $WORK/arc_tup_on.vg; fail=1; \
elif ! diff -q $WORK/arc_tup_off.out $WORK/arc_tup_on.out > /dev/null; then \
  echo "  FAIL: tuple probe output differs from the GOO_ARC_RELEASE=0 control"; fail=1; \
else \
  echo "  tuple ON:   clean, 0 bytes, escaping target untouched, output matches the control (was $tu_off)"; \
fi; \
get_fixture_bin arc_rf_off "$WORK/arc_rf_off" examples/arc_release_readfile_probe.goo off || exit 1; \
BIN_arc_rf_off="$FIXTURE_BIN"; \
get_fixture_bin arc_rf_on "$WORK/arc_rf_on" examples/arc_release_readfile_probe.goo on || exit 1; \
BIN_arc_rf_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_rf_off" > $WORK/arc_rf_off.out 2> $WORK/arc_rf_off.vg; \
rfd=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_rf_off.vg | tr -d , ); \
rfi=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_rf_off.vg | tr -d , ); \
rf_off=$(( ${rfd:-0} + ${rfi:-0} )); \
if [ "$rf_off" -eq 0 ]; then \
  echo "  FAIL: ReadFile probe leaked nothing with the release OFF — it measures nothing"; fail=1; \
else \
  echo "  ReadFile OFF: $rf_off bytes leaked (${rfd:-0} direct + ${rfi:-0} indirect)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_rf_on" > $WORK/arc_rf_on.out 2> $WORK/arc_rf_on.vg; \
rc=$?; \
rfd2=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_rf_on.vg | tr -d , ); \
rfi2=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_rf_on.vg | tr -d , ); \
rf_on=$(( ${rfd2:-0} + ${rfi2:-0} )); \
: "Access first, then leak, then rc -- see the owned-key block above." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_rf_on.vg; then \
  echo "  FAIL: a ReadFile result was released while still live"; tail -30 $WORK/arc_rf_on.vg; fail=1; \
elif [ "$rf_on" -ne 0 ]; then \
  echo "  FAIL: ReadFile probe still leaked $rf_on bytes"; \
  grep -A4 "definitely lost in loss record" $WORK/arc_rf_on.vg | head -24; fail=1; \
elif [ $rc -ne 0 ]; then \
  echo "  FAIL: valgrind exited $rc with no leak and no invalid access — read the log"; \
  tail -30 $WORK/arc_rf_on.vg; fail=1; \
elif ! diff -q $WORK/arc_rf_off.out $WORK/arc_rf_on.out > /dev/null; then \
  echo "  FAIL: ReadFile probe output differs from the GOO_ARC_RELEASE=0 control"; fail=1; \
else \
  echo "  ReadFile ON: clean, 0 bytes, escaping buffer untouched, output matches the control (was $rf_off)"; \
fi; \
get_fixture_bin arc_bc_off "$WORK/arc_bc_off" examples/arc_release_bytesconv_probe.goo off || exit 1; \
BIN_arc_bc_off="$FIXTURE_BIN"; \
get_fixture_bin arc_bc_on "$WORK/arc_bc_on" examples/arc_release_bytesconv_probe.goo on || exit 1; \
BIN_arc_bc_on="$FIXTURE_BIN"; \
valgrind --leak-check=full "$BIN_arc_bc_off" > $WORK/arc_bc_off.out 2> $WORK/arc_bc_off.vg; \
bcd=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_bc_off.vg | tr -d , ); \
bci=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_bc_off.vg | tr -d , ); \
bc_off=$(( ${bcd:-0} + ${bci:-0} )); \
if [ "$bc_off" -eq 0 ]; then \
  echo "  FAIL: []byte(s) probe leaked nothing with the release OFF — it measures nothing"; fail=1; \
else \
  echo "  bytesconv OFF: $bc_off bytes leaked (${bcd:-0} direct + ${bci:-0} indirect)"; \
fi; \
valgrind --leak-check=full --error-exitcode=99 "$BIN_arc_bc_on" > $WORK/arc_bc_on.out 2> $WORK/arc_bc_on.vg; \
rc=$?; \
bcd2=$(grep -oP "definitely lost: \K[0-9,]+" $WORK/arc_bc_on.vg | tr -d , ); \
bci2=$(grep -oP "indirectly lost: \K[0-9,]+" $WORK/arc_bc_on.vg | tr -d , ); \
bc_on=$(( ${bcd2:-0} + ${bci2:-0} )); \
: "Access first, then leak, then rc -- see the owned-key block above." ; \
if grep -qE "Invalid read|Invalid write|Invalid free|double free" $WORK/arc_bc_on.vg; then \
  echo "  FAIL: a []byte(s) array was released while still live"; tail -30 $WORK/arc_bc_on.vg; fail=1; \
elif [ "$bc_on" -ne 0 ]; then \
  echo "  FAIL: []byte(s) probe still leaked $bc_on bytes"; \
  grep -A4 "definitely lost in loss record" $WORK/arc_bc_on.vg | head -24; fail=1; \
elif [ $rc -ne 0 ]; then \
  echo "  FAIL: valgrind exited $rc with no leak and no invalid access — read the log"; \
  tail -30 $WORK/arc_bc_on.vg; fail=1; \
elif ! diff -q $WORK/arc_bc_off.out $WORK/arc_bc_on.out > /dev/null; then \
  echo "  FAIL: []byte(s) probe output differs from the GOO_ARC_RELEASE=0 control"; fail=1; \
else \
  echo "  bytesconv ON: clean, 0 bytes, output matches the control (was $bc_off)"; \
fi; \
if [ $fail -ne 0 ]; then echo "arc-release-probe: FAIL"; exit 1; fi; \
echo "arc-release-probe: PASS"
