#!/usr/bin/env bash
# deadlock-poll-probe — a real deadlock aborts THROUGH the poll loop.
#
# WHAT NO OTHER GATE REACHED. The 2026-09-02 review of task 8 (the detector
# rewrite) found that the tree had no gate on goo_scheduler_wait's poll loop:
#
#   - //tests/probes:deadlock_probe runs examples/deadlock_probe.goo, where MAIN blocks on an
#     empty channel with no goroutine alive. That aborts inside
#     the main instant check (sched_main_instant_check_locked), before any poll. It
#     spawns no goroutine, so blocked_goroutines is never compared with
#     num_goroutines and GOO_DEADLOCK_POLL_STREAK is never read.
#   - false-deadlock-probe asserts the ABSENCE of an abort. It proves the count
#     can stay below num_goroutines; it cannot prove the abort still fires.
#
# So the threshold task 8 moved from 100 to 3, and the `all_asleep`
# conjunction it guards, had no C-level positive control. This probe is it.
#
# WHAT IS ASSERTED, on tests/concurrency/deadlock_poll_test.c: two goroutines
# park for ever on an unbuffered channel with no sender, main calls
# goo_scheduler_wait, and the process must leave through goo_deadlock_abort:
# exit 2, Go's message on stderr, and nothing on stdout (a woken goroutine
# prints there, so silence is the proof that neither parker was released).
#
# ROWS (Task B4 of the parking plan, design 6.8). The program takes a shape in
# argv[1], and each row must exit 2 with the message and an empty stdout:
#   chan   two goroutines park on an unbuffered channel with no sender
#   wg     two goroutines Wait on a WaitGroup with counter 1, nobody calls Done
#   mutex  main holds a sync.Mutex for ever, two goroutines Lock
# The wg and mutex waits are counted list waits since Task B4, so a real
# WaitGroup deadlock and a real Mutex deadlock abort with Go's message.
#
# TEETH. --self-test links a MUTATED runtime translation unit ahead of the
# archive, which the linker prefers, so one function changes and nothing else
# does. Two mutants, each aimed at one assertion:
#
#   1. GOO_DEADLOCK_POLL_STREAK raised past the timeout. The same program then
#      HANGS. This is also the evidence that the abort comes from the poll loop
#      and not from another site: no other abort site depends on that constant.
#   2. goo_deadlock_abort's message text changed. The program still exits 2, so
#      only the message assertion can see it.
#
#   3. (Task B4) the WaitGroup wait is not registered: goo_waitgroup_wait
#      sleeps in a loop on its worker in place of goo_sched_wait_on. Then the
#      wg row HANGS (the waiters are not counted), and the timeout reports it.
#
# A control build, compiled from the TRACKED sources and linked the same way,
# must stay green. Without it a broken harness would turn both mutants red and
# read as success.
set -u

PROBE="deadlock-poll-probe"
# Under Bazel this script runs as <runfiles>/_main/tests/probes/<target>, so
# the directory of $0 is not the tree: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"; else ROOT="$(cd "$(dirname "$0")/.." && pwd)"; fi
cd "$ROOT" || exit 1

CC_="${CC_PROBE:-gcc}"
CSTD="${CSTD_PROBE:--std=c23}"
RUNTIME_LIB="${RUNTIME_LIB_PROBE:-lib/libgoo_runtime.a}"
TEST_SRC="tests/concurrency/deadlock_poll_test.c"
SCHED_SRC="src/runtime/concurrency.c"
ABORT_SRC="src/runtime/deadlock.c"
# 10 s is 20,000 polls of the detector's 0.5 ms loop against a threshold of 3.
# A hang here is a verdict, not an accident of a slow machine.
TIMEOUT="${DEADLOCK_POLL_TIMEOUT:-10}"
MSG="all goroutines are asleep - deadlock!"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# The flags the Makefile compiles a runtime object with. src/runtime holds
# platform.h, and the two -include headers carry GOO_ASSERT and the xalloc
# wrappers, so a translation unit compiled without them is a different program.
RT_CFLAGS="-D_GNU_SOURCE -I. -Iinclude -Isrc/runtime -include include/xalloc.h -include include/goo_assert.h"

# Compiles one runtime source into an object. The mutants go through here too.
compile_rt() {  # $1 = source, $2 = out
    # shellcheck disable=SC2086
    $CC_ $CSTD $RT_CFLAGS -c "$1" -o "$2" 2>"$WORK/cc.err"
}

# Links the test. $1 may name an object to place BEFORE the archive: the
# linker resolves every symbol it defines from it and never pulls the
# archive's copy, so one translation unit is replaced and the rest of the
# runtime is the shipped one.
build() {  # $1 = extra object or "", $2 = out
    # shellcheck disable=SC2086
    $CC_ $CSTD -D_GNU_SOURCE -Iinclude -I. "$TEST_SRC" $1 "$RUNTIME_LIB" \
        -lpthread -lm -o "$2" 2>"$WORK/cc.err"
}

# Runs one binary and applies the four assertions. Prints one indented line per
# assertion that failed. Returns 0 green, 1 red.
judge() {  # $1 = binary, $2 = label, $3 = shape (default chan)
    local bin="$1" label="$2" shape="${3:-chan}" rc
    timeout "$TIMEOUT" "$bin" "$shape" >"$WORK/run.out" 2>"$WORK/run.err"
    rc=$?
    if [ "$rc" -eq 124 ]; then
        echo "    $label: HANG — goo_scheduler_wait polled for ${TIMEOUT}s and never aborted"
        return 1
    fi
    if [ "$rc" -ne 2 ]; then
        echo "    $label: exit $rc, expected 2"
        sed 's/^/      /' "$WORK/run.err"
        return 1
    fi
    if [ -s "$WORK/run.out" ]; then
        echo "    $label: a parked goroutine woke (stdout is not empty)"
        sed 's/^/      /' "$WORK/run.out"
        return 1
    fi
    if ! grep -q "$MSG" "$WORK/run.err"; then
        echo "    $label: exit 2 without the message \"$MSG\""
        sed 's/^/      /' "$WORK/run.err"
        return 1
    fi
    return 0
}

echo "=== $PROBE: two parked goroutines abort through goo_scheduler_wait (exit 2) ==="

if [ ! -r "$RUNTIME_LIB" ]; then
    echo "$PROBE: TOOL FAILURE cannot read $RUNTIME_LIB (run make runtime-lib)"
    exit 2
fi

# ---------------------------------------------------------------------------
# Teeth.
# ---------------------------------------------------------------------------
if [ "${1:-}" = "--self-test" ]; then
    SELF="$PROBE --self-test"
    before_sched="$(sha256sum "$SCHED_SRC" | cut -d' ' -f1)"
    before_abort="$(sha256sum "$ABORT_SRC" | cut -d' ' -f1)"

    # Mutant 1: the threshold, far past the timeout. sed on the one declaration.
    sed 's/const int GOO_DEADLOCK_POLL_STREAK = [0-9]*;/const int GOO_DEADLOCK_POLL_STREAK = 100000000;/' \
        "$SCHED_SRC" > "$WORK/sched_mutant.c"
    if [ "$(grep -c 'GOO_DEADLOCK_POLL_STREAK = 100000000;' "$WORK/sched_mutant.c")" -ne 1 ]; then
        echo "  SELF-TEST BROKEN — the poll threshold declaration in $SCHED_SRC"
        echo "  no longer matches, so mutant 1 changes nothing and proves nothing."
        exit 1
    fi

    # Mutant 2: the abort message. The exit status stays 2.
    sed "s/$MSG/all goroutines are having a nap/" "$ABORT_SRC" > "$WORK/abort_mutant.c"
    if [ "$(grep -c 'all goroutines are having a nap' "$WORK/abort_mutant.c")" -ne 1 ]; then
        echo "  SELF-TEST BROKEN — the abort message in $ABORT_SRC no longer matches."
        exit 1
    fi

    [ "$before_sched" = "$(sha256sum "$SCHED_SRC" | cut -d' ' -f1)" ] || {
        echo "  SELF-TEST BROKEN — tracked $SCHED_SRC was modified"; exit 1; }
    [ "$before_abort" = "$(sha256sum "$ABORT_SRC" | cut -d' ' -f1)" ] || {
        echo "  SELF-TEST BROKEN — tracked $ABORT_SRC was modified"; exit 1; }

    rc=0

    echo "--- Control: tracked $SCHED_SRC, compiled and linked the mutant way ---"
    if compile_rt "$SCHED_SRC" "$WORK/ctl.o" && build "$WORK/ctl.o" "$WORK/ctl_bin"; then
        if judge "$WORK/ctl_bin" "control"; then
            echo "    ok: the control aborts (exit 2, message present)"
        else
            echo "  CONTROL FAILED — the harness is broken, not the tree. Both"
            echo "  mutants below would read red for the wrong reason."
            rc=1
        fi
    else
        echo "  CONTROL FAILED — the control did not build"
        sed 's/^/    /' "$WORK/cc.err"
        rc=1
    fi

    echo "--- Mutant 1: GOO_DEADLOCK_POLL_STREAK = 100000000 -> MUST hang ---"
    if compile_rt "$WORK/sched_mutant.c" "$WORK/m1.o" && build "$WORK/m1.o" "$WORK/m1_bin"; then
        if judge "$WORK/m1_bin" "mutant 1"; then
            echo "  MUTANT 1 STAYED GREEN — the probe passes with the poll"
            echo "  threshold unreachable, so its exit 2 does not come from the"
            echo "  poll loop and this gate proves nothing about it."
            rc=1
        else
            echo "    ok: raising the threshold turns the probe red"
        fi
    else
        echo "  MUTANT 1 FAILED TO BUILD"
        sed 's/^/    /' "$WORK/cc.err"
        rc=1
    fi

    echo "--- Mutant 2: goo_deadlock_abort's message changed -> MUST fail ---"
    if compile_rt "$WORK/abort_mutant.c" "$WORK/m2.o" && build "$WORK/m2.o" "$WORK/m2_bin"; then
        if judge "$WORK/m2_bin" "mutant 2"; then
            echo "  MUTANT 2 STAYED GREEN — the message assertion does not read"
            echo "  the message."
            rc=1
        else
            echo "    ok: changing the message turns the probe red"
        fi
    else
        echo "  MUTANT 2 FAILED TO BUILD"
        sed 's/^/    /' "$WORK/cc.err"
        rc=1
    fi

    echo "--- Mutant 3: goo_waitgroup_wait does not register its wait -> the wg row MUST hang ---"
    WG_SED='s|goo_sched_wait_on(&wg->waiters, wg->mutex);|{ goo_mutex_unlock(wg->mutex); goo_platform_sleep_ns(1000000); goo_mutex_lock(wg->mutex); }|'
    WG_CTL_SED='s|goo_sched_wait_on(&wg->waiters, wg->mutex);|& /* deadlock-poll control */|'
    if [ "$(grep -c 'goo_sched_wait_on(&wg->waiters, wg->mutex);' src/runtime/sync.c)" -ne 1 ]; then
        echo "  SELF-TEST BROKEN — the statement goo_sched_wait_on(&wg->waiters, wg->mutex); no longer"
        echo "  occurs exactly once in src/runtime/sync.c, so mutant 3 changes nothing."
        rc=1
    elif bash scripts/park_mutant.sh src/runtime/sync.c "$WG_CTL_SED" 1 "$WORK/wgctl.a" >"$WORK/m3c.log" 2>&1 \
         && build "$WORK/wgctl.a" "$WORK/wgctl_bin"; then
        if judge "$WORK/wgctl_bin" "wg control" wg; then
            echo "    ok: the comment-only control archive aborts on the wg row"
            if bash scripts/park_mutant.sh src/runtime/sync.c "$WG_SED" 1 "$WORK/wgmut.a" >"$WORK/m3.log" 2>&1 \
               && build "$WORK/wgmut.a" "$WORK/m3_bin"; then
                m3out="$(judge "$WORK/m3_bin" "mutant 3" wg)" && m3st=0 || m3st=1
                if [ "$m3st" -eq 0 ]; then
                    echo "  MUTANT 3 STAYED GREEN — the wg row passes with the Wait unregistered,"
                    echo "  so wg.Wait is not what reaches the abort and this row proves nothing."
                    rc=1
                elif printf '%s' "$m3out" | grep -q 'HANG'; then
                    echo "    ok: an unregistered WaitGroup wait turns the wg row red by a hang"
                else
                    echo "  MUTANT 3 RED FOR THE WRONG REASON (a hang was expected)"
                    rc=1
                fi
            else
                echo "  MUTANT 3 NOT BUILT"; sed 's/^/    /' "$WORK/m3.log" "$WORK/cc.err"
                rc=1
            fi
        else
            echo "  CONTROL FAILED — the harness is broken, not the tree (wg row)"
            rc=1
        fi
    else
        echo "  MUTANT 3 CONTROL NOT BUILT"; sed 's/^/    /' "$WORK/m3c.log" "$WORK/cc.err"
        rc=1
    fi

    echo
    if [ "$rc" -eq 0 ]; then
        echo "$SELF: PASS (control green on $TEST_SRC; threshold, message and WaitGroup-registration mutants each turn it red)"
    else
        echo "$SELF: FAIL (see above)"
    fi
    exit "$rc"
fi

# ---------------------------------------------------------------------------
# Ordinary run: the shipped runtime archive, no substituted object.
# ---------------------------------------------------------------------------
mkdir -p build
BIN="build/deadlock_poll_test"
if ! build "" "$BIN"; then
    echo "$PROBE: FAIL ($TEST_SRC did not build against $RUNTIME_LIB)"
    sed 's/^/    /' "$WORK/cc.err"
    exit 1
fi

fails=0
for shape in chan wg mutex; do
    if ! judge "$BIN" "$PROBE row $shape" "$shape"; then
        fails=$((fails + 1))
    fi
done
if [ "$fails" -eq 0 ]; then
    echo "$PROBE: PASS ($BIN against $RUNTIME_LIB, rows chan, wg and mutex: 2 goroutines parked for ever, exit 2, \"$MSG\", stdout empty)"
    exit 0
fi
echo "$PROBE: FAIL ($fails of 3 rows red, $BIN against $RUNTIME_LIB — see the lines above)"
exit 1
