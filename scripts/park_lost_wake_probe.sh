#!/usr/bin/env bash
# park-lost-wake-probe — no wake may be lost, and no wake may reach a waiter
# too early (design 6.4, Review Focus items 1 and 2 of the parking plan).
#
# WHAT IS ASSERTED, on tests/concurrency/park_lost_wake_stress.c: 7 shapes
# (pingpong-unbuf, pingpong-cap1, fanin-unbuf, fanin-cap1, close-race,
# select-s1, mutex-chain) at GOMAXPROCS 1, 2 and 4, each with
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
#   (d), (e) the runtime mutants EARLY_UNLOCK and LOST_WAKE are added by Task B2
#       (scripts/park_mutant.sh).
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
SHAPES="pingpong-unbuf pingpong-cap1 fanin-unbuf fanin-cap1 close-race select-s1 mutex-chain"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

build() {  # $1 = out, $2... = extra compiler flags
    local out="$1"; shift
    # shellcheck disable=SC2086
    $CC_ $CSTD -D_GNU_SOURCE -Iinclude -I. "$@" "$TEST_SRC" "$RUNTIME_LIB" \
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

    # Task B2 adds parts (d) EARLY_UNLOCK and (e) LOST_WAKE: scripts/park_mutant.sh
    # builds a runtime that wakes a waiter before its state is ready, and a
    # runtime that drops a wake, and the probe must go RED on each.

    echo
    if [ "$rc" -eq 0 ]; then
        echo "$SELF: PASS (control green; the value fault and the hang each turn it red)"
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
    echo "$PROBE: PASS (7 shapes x GOMAXPROCS 1,2,4 x park delay off/on, $rows rows)"
    exit 0
fi
echo "$PROBE: FAIL ($fails of $rows rows red, see above)"
exit 1
