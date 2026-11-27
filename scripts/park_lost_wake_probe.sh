#!/usr/bin/env bash
# park-lost-wake-probe — no wake may be lost, and no wake may reach a waiter
# too early (design 6.4, Review Focus items 1 and 2 of the parking plan).
#
# WHAT IS ASSERTED, on tests/concurrency/park_lost_wake_stress.c: 9 shapes
# (pingpong-unbuf, pingpong-cap1, fanin-unbuf, fanin-cap1, close-race,
# select-s1, mutex-chain, mutex-cross, mutex-park) at GOMAXPROCS 1, 2 and 4, each with
# GOO_TEST_PARK_DELAY_NS unset and set to 50000. Each run must exit 0 and print
# "park_lost_wake_stress OK <shape>" within PARK_LOST_WAKE_TIMEOUT seconds
# (default 60). A timeout (exit 124) is FAIL, never PASS. The hook arrives in
# Task B2. The runtime before parking ignores the variable, so the "on" rows
# repeat the "off" rows until then.
#
# The gate stops at the FIRST failing row, because a runtime that starves
# waits the whole timeout on each row (42 rows of 60 s). PARK_LOST_WAKE_ALL=1
# runs every row and counts the failures.
#
# STATE: RED on the runtime before goroutine parking: at GOMAXPROCS=1 the first
# goroutine that blocks holds the only worker. Phase A of
# docs/superpowers/plans/2026-11-27-goroutine-parking.md adds it unwired. The
# Phase B task that parks goroutines (B2) turns it GREEN.
#
# TEETH. --self-test:
#   (a) control: pingpong-unbuf at GOMAXPROCS=4 is GREEN (two goroutines fit in
#       four workers). Without it a broken harness turns every part red and
#       reads as success.
#   (b) the -DPARK_LOST_WAKE_FAULT_SUM build is RED by value.
#   (c) a program that sleeps 30 s, with a 2 s timeout, is RED with "timed out".
#   (d) runtime mutant EARLY_UNLOCK (scripts/park_mutant.sh): goo_sched_park
#       releases the wait-list lock BEFORE the swap saves the context, in place
#       of the worker after it. pingpong-unbuf and fanin-unbuf at GOMAXPROCS=2
#       with the park delay on must each be RED (an assertion, a crash, a wrong
#       total or a timeout; never a build failure). The expected failure is
#       an on_cpu assertion: a waker or a second worker reaches a goroutine
#       whose context is not saved yet.
#   (e) runtime mutant LOST_WAKE: a gap between the predicate check and the
#       link of the node. The same rows must each be RED by a lost wake: a
#       timeout, or the detector's abort (exit 2, "all goroutines are asleep"),
#       because main sits in goo_scheduler_wait and sees every goroutine parked.
#   A control archive, built through the same pipeline with a sed that only
#   appends a comment to the goo_sched_park signature line, must be GREEN on
#   the same rows. Without it a broken pipeline turns the mutants red.
set -u

PROBE="park-lost-wake-probe"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1

CC_="${CC_PROBE:-gcc}"
CSTD="${CSTD_PROBE:--std=c23}"
RUNTIME_LIB="${RUNTIME_LIB_PROBE:-lib/libgoo_runtime.a}"
TEST_SRC="tests/concurrency/park_lost_wake_stress.c"
PARK_TIMEOUT="${PARK_LOST_WAKE_TIMEOUT:-60}"
DELAY_ON_NS=50000
SHAPES="pingpong-unbuf pingpong-cap1 fanin-unbuf fanin-cap1 close-race select-s1 mutex-chain mutex-cross mutex-park"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

build() {  # $1 = out, $2... = extra compiler flags
    local out="$1"; shift
    build_with "$RUNTIME_LIB" "$out" "$@"
}

build_with() {  # $1 = runtime archive, $2 = out, $3... = extra compiler flags
    local lib="$1" out="$2"; shift 2
    # shellcheck disable=SC2086
    $CC_ $CSTD -D_GNU_SOURCE -Iinclude -I. "$@" "$TEST_SRC" "$lib" \
        -lpthread -lm -o "$out" 2>"$WORK/cc.err"
}

# judge <binary> <shape> <gomaxprocs> <delay-ns or ""> <timeout>: 0 GREEN, 1 RED.
# On RED prints the reason.
judge() {
    local bin="$1" shape="$2" n="$3" delay="$4" t="$5" rc
    if [ -n "$delay" ]; then
        GOMAXPROCS="$n" GOO_TEST_PARK_DELAY_NS="$delay" timeout "$t" "$bin" "$shape" \
            >"$WORK/run.out" 2>"$WORK/run.err"
    else
        GOMAXPROCS="$n" env -u GOO_TEST_PARK_DELAY_NS timeout "$t" "$bin" "$shape" \
            >"$WORK/run.out" 2>"$WORK/run.err"
    fi
    rc=$?
    if [ "$rc" -eq 124 ]; then
        echo "$shape GOMAXPROCS=$n delay=${delay:-off} timed out after $t s"
        return 1
    fi
    if [ "$rc" -ne 0 ]; then
        echo "$shape GOMAXPROCS=$n delay=${delay:-off} exit $rc: $(head -n 1 "$WORK/run.err")"
        return 1
    fi
    if ! grep -q "^park_lost_wake_stress OK $shape\$" "$WORK/run.out"; then
        echo "$shape GOMAXPROCS=$n delay=${delay:-off} exit 0 without the OK line"
        return 1
    fi
    return 0
}

if [ ! -r "$RUNTIME_LIB" ]; then
    echo "$PROBE: TOOL FAILURE cannot read $RUNTIME_LIB (run make runtime-lib)"
    exit 2
fi

if [ "${1:-}" = "--self-test" ]; then
    SELF="$PROBE --self-test"
    rc=0

    echo "--- (a) control: pingpong-unbuf at GOMAXPROCS=4 is GREEN ---"
    if build "$WORK/ctl" && msg="$(judge "$WORK/ctl" pingpong-unbuf 4 "" 30)"; then
        echo "    ok: $(cat "$WORK/run.out")"
    else
        echo "  CONTROL FAILED — the harness is broken, not the tree. ${msg:-}"
        sed 's/^/    /' "$WORK/cc.err"
        rc=1
    fi

    echo "--- (b) value fault: a total off by one -> MUST be RED by value ---"
    if build "$WORK/fs" -DPARK_LOST_WAKE_FAULT_SUM; then
        msg="$(judge "$WORK/fs" pingpong-unbuf 4 "" 30)" && stayed=1 || stayed=0
        if [ "$stayed" -eq 1 ]; then echo "  VALUE FAULT STAYED GREEN"; rc=1
        elif printf '%s' "$msg" | grep -q 'exit 1' && grep -q 'sum=' "$WORK/run.err"; then
            echo "    ok: $msg"
        else echo "  VALUE FAULT RED FOR THE WRONG REASON: $msg"; rc=1; fi
    else
        echo "  VALUE FAULT FAILED TO BUILD"; sed 's/^/    /' "$WORK/cc.err"; rc=1
    fi

    echo "--- (c) hang fault: sleep 30 with a 2 s timeout -> MUST say timed out ---"
    printf '#!/bin/sh\nsleep 30\n' >"$WORK/hang.sh"; chmod +x "$WORK/hang.sh"
    msg="$(judge "$WORK/hang.sh" pingpong-unbuf 4 "" 2)" && stayed=1 || stayed=0
    if [ "$stayed" -eq 1 ]; then echo "  HANG FAULT STAYED GREEN"; rc=1
    elif printf '%s' "$msg" | grep -q 'timed out'; then echo "    ok: $msg"
    else echo "  HANG FAULT RED FOR THE WRONG REASON: $msg"; rc=1; fi

    MUT_ROWS="pingpong-unbuf fanin-unbuf"
    MUT_TIMEOUT=30
    PARK_LINE='^static void goo_sched_park(goo_mutex_t\* lk) {'
    CTL_SED="s|${PARK_LINE}|& /* lost-wake control */|"
    EARLY_SED='s|tls->park_unlock = lk;|goo_mutex_unlock(lk); tls->park_unlock = NULL;|'
    LOST_SED='s|waitq_link(q, &node);|goo_mutex_unlock(lk); goo_platform_sleep_ns(1000); goo_mutex_lock(lk); waitq_link(q, \&node);|'

    # mutant_bin <label> <sed> <out-binary>: 0 built, 1 not built (reason printed).
    mutant_bin() {
        local label="$1" expr="$2" out="$3" st
        bash scripts/park_mutant.sh src/runtime/concurrency.c "$expr" 1 "$WORK/$label.a" \
            >"$WORK/$label.log" 2>&1; st=$?
        if [ "$st" -ne 0 ]; then
            echo "  $label NOT BUILT — park_mutant.sh exited $st"; sed 's/^/    /' "$WORK/$label.log"
            return 1
        fi
        if ! build_with "$WORK/$label.a" "$out"; then
            echo "  $label FAILED TO LINK"; sed 's/^/    /' "$WORK/cc.err"
            return 1
        fi
        return 0
    }

    echo "--- control: a comment-only mutant archive, $MUT_ROWS at GOMAXPROCS=2, delay on -> MUST be GREEN ---"
    ctl_ok=1
    if mutant_bin control "$CTL_SED" "$WORK/mctl"; then
        for shape in $MUT_ROWS; do
            if msg="$(judge "$WORK/mctl" "$shape" 2 "$DELAY_ON_NS" "$MUT_TIMEOUT")"; then
                echo "    ok: $(cat "$WORK/run.out")"
            else
                echo "  CONTROL FAILED — the pipeline is broken, not the tree. $msg"; rc=1; ctl_ok=0
            fi
        done
    else
        rc=1; ctl_ok=0
    fi

    if [ "$ctl_ok" -eq 1 ]; then
        echo "--- (d) EARLY_UNLOCK: the lock goes before the swap -> each row MUST be RED ---"
        if mutant_bin early "$EARLY_SED" "$WORK/mearly"; then
            for shape in $MUT_ROWS; do
                msg="$(judge "$WORK/mearly" "$shape" 2 "$DELAY_ON_NS" "$MUT_TIMEOUT")" && stayed=1 || stayed=0
                if [ "$stayed" -eq 1 ]; then
                    echo "  EARLY_UNLOCK STAYED GREEN on $shape"; rc=1
                else
                    echo "    ok: $msg"
                fi
            done
        else
            rc=1
        fi

        echo "--- (e) LOST_WAKE: a gap between the check and the link -> each row MUST be RED by a lost wake ---"
        if mutant_bin lost "$LOST_SED" "$WORK/mlost"; then
            for shape in $MUT_ROWS; do
                msg="$(judge "$WORK/mlost" "$shape" 2 "$DELAY_ON_NS" "$MUT_TIMEOUT")" && stayed=1 || stayed=0
                if [ "$stayed" -eq 1 ]; then
                    echo "  LOST_WAKE STAYED GREEN on $shape"; rc=1
                elif printf '%s' "$msg" | grep -q 'timed out'; then
                    echo "    ok: $msg"
                elif printf '%s' "$msg" | grep -q 'exit 2' && grep -q 'all goroutines are asleep - deadlock!' "$WORK/run.err"; then
                    echo "    ok: $msg"
                else
                    echo "  LOST_WAKE RED FOR THE WRONG REASON on $shape: $msg"; rc=1
                fi
            done
        else
            rc=1
        fi
    fi

    echo
    if [ "$rc" -eq 0 ]; then
        echo "$SELF: PASS (control green; the value fault and the hang each turn it red; the EARLY_UNLOCK and LOST_WAKE runtime mutants each turn $MUT_ROWS red, and their comment-only control stays green)"
    else
        echo "$SELF: FAIL (see above)"
    fi
    exit "$rc"
fi

mkdir -p build
BIN="build/park_lost_wake_stress"
if ! build "$BIN"; then
    echo "$PROBE: FAIL ($TEST_SRC did not build against $RUNTIME_LIB)"
    sed 's/^/    /' "$WORK/cc.err"
    exit 1
fi

fails=0
rows=0
for shape in $SHAPES; do
    for n in 1 2 4; do
        for delay in "" "$DELAY_ON_NS"; do
            rows=$((rows + 1))
            if ! msg="$(judge "$BIN" "$shape" "$n" "$delay" "$PARK_TIMEOUT")"; then
                echo "  RED: $msg"
                fails=$((fails + 1))
                if [ "${PARK_LOST_WAKE_ALL:-0}" != "1" ]; then
                    echo "$PROBE: FAIL ($msg)"
                    exit 1
                fi
            fi
        done
    done
done

if [ "$fails" -eq 0 ]; then
    echo "$PROBE: PASS (9 shapes x GOMAXPROCS 1,2,4 x park delay off/on, $rows rows)"
    exit 0
fi
echo "$PROBE: FAIL ($fails of $rows rows red, see above)"
exit 1
