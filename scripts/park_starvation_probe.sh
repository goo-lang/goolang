#!/usr/bin/env bash
# park-starvation-probe — a blocked goroutine must not hold a worker thread.
#
# WHAT IS ASSERTED, on examples/park_starvation.goo (design 1.3, goal G4): 8
# goroutines each wait on their own unbuffered channel, main sends to each and
# prints "done". At GOMAXPROCS=1, 2 and 8 the program must print exactly
# "done", print nothing on stderr, and exit 0 within PARK_TIMEOUT seconds.
# Exit 124 (timeout) is FAIL, never PASS.
#
# STATE: RED on the runtime before goroutine parking. Phase A of
# docs/superpowers/plans/2026-11-27-goroutine-parking.md adds it unwired; the
# Phase B task that parks goroutines turns it GREEN.
#
# TEETH. --self-test:
#   (a) control: the real fixture at GOMAXPROCS=8 is GREEN (the unchanged
#       runtime prints done at 8). Without it a broken harness turns every
#       part red and reads as success.
#   (b) value fault: a fixture that prints "don" is RED by value.
#   (c) hang fault: a program that sleeps 30 s, with PARK_TIMEOUT=2, is RED
#       with "timed out".
#   (d) exit fault: a fixture whose main ends with panic is RED by exit status.
#   (e) the runtime mutant is added by Task B2 (scripts/park_mutant.sh).
set -u

PROBE="park-starvation-probe"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1

COMPILER="${COMPILER_PROBE:-bin/goo}"
FIXTURE="examples/park_starvation.goo"
PARK_TIMEOUT="${PARK_TIMEOUT:-10}"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
# The exact stdout: one line, with its newline. cmp compares every byte.
printf 'done\n' >"$WORK/expected"

# judge <binary> <gomaxprocs>: 0 GREEN, 1 RED. Prints the reason on RED.
judge() {
    local bin="$1" n="$2" rc
    GOMAXPROCS="$n" timeout "$PARK_TIMEOUT" "$bin" >"$WORK/run.out" 2>"$WORK/run.err"
    rc=$?
    if [ "$rc" -eq 124 ]; then
        echo "FAIL (GOMAXPROCS=$n timed out after $PARK_TIMEOUT s)"
        return 1
    fi
    if [ "$rc" -ne 0 ]; then
        echo "FAIL (GOMAXPROCS=$n exit $rc, expected 0)"
        return 1
    fi
    if ! cmp -s "$WORK/expected" "$WORK/run.out"; then
        echo "FAIL (GOMAXPROCS=$n stdout is not exactly 'done')"
        return 1
    fi
    if [ -s "$WORK/run.err" ]; then
        echo "FAIL (GOMAXPROCS=$n wrote to stderr)"
        return 1
    fi
    return 0
}

compile() {  # $1 = source, $2 = out
    "$COMPILER" -o "$2" "$1" >"$WORK/cc.out" 2>&1
}

if [ ! -x "$COMPILER" ]; then
    echo "$PROBE: TOOL FAILURE cannot execute $COMPILER (run make lexer)"
    exit 2
fi

if [ "${1:-}" = "--self-test" ]; then
    SELF="$PROBE --self-test"
    rc=0

    echo "--- (a) control: the real fixture at GOMAXPROCS=8 is GREEN ---"
    if compile "$FIXTURE" "$WORK/ctl" && msg="$(judge "$WORK/ctl" 8)"; then
        echo "    ok: the control prints done"
    else
        echo "  CONTROL FAILED — the harness is broken, not the tree. ${msg:-}"
        sed 's/^/    /' "$WORK/cc.out"
        rc=1
    fi

    echo "--- (b) value fault: prints 'don' -> MUST be RED ---"
    sed 's/Println("done")/Println("don")/' "$FIXTURE" >"$WORK/b.goo"
    if compile "$WORK/b.goo" "$WORK/b" && msg="$(judge "$WORK/b" 8)"; then
        echo "  VALUE FAULT STAYED GREEN"; rc=1
    elif [ -z "${msg:-}" ]; then
        echo "  VALUE FAULT FAILED TO BUILD"; sed 's/^/    /' "$WORK/cc.out"; rc=1
    else
        echo "    ok: $msg"
    fi

    echo "--- (c) hang fault: sleep 30 with PARK_TIMEOUT=2 -> MUST say timed out ---"
    printf '#!/bin/sh\nsleep 30\n' >"$WORK/c.sh"; chmod +x "$WORK/c.sh"
    msg="$(PARK_TIMEOUT=2 judge "$WORK/c.sh" 8)" && stayed=1 || stayed=0
    if [ "$stayed" -eq 1 ]; then
        echo "  HANG FAULT STAYED GREEN"; rc=1
    elif printf '%s' "$msg" | grep -q 'timed out'; then
        echo "    ok: $msg"
    else
        echo "  HANG FAULT WAS RED FOR THE WRONG REASON: $msg"; rc=1
    fi

    echo "--- (d) exit fault: main ends with panic -> MUST be RED by exit ---"
    sed 's/Println("done")/Println("done"); panic("x")/' "$FIXTURE" >"$WORK/d.goo"
    if compile "$WORK/d.goo" "$WORK/d"; then
        msg="$(judge "$WORK/d" 8)" && stayed=1 || stayed=0
        if [ "$stayed" -eq 1 ]; then
            echo "  EXIT FAULT STAYED GREEN"; rc=1
        elif printf '%s' "$msg" | grep -q 'exit'; then
            echo "    ok: $msg"
        else
            echo "  EXIT FAULT WAS RED FOR THE WRONG REASON: $msg"; rc=1
        fi
    else
        echo "  EXIT FAULT FAILED TO BUILD"; sed 's/^/    /' "$WORK/cc.out"; rc=1
    fi

    echo "--- (f) stdout 'done' with no newline -> MUST be RED by stdout ---"
    sed 's/Println("done")/Print("done")/' "$FIXTURE" >"$WORK/f.goo"
    if compile "$WORK/f.goo" "$WORK/f" && msg="$(judge "$WORK/f" 8)"; then
        echo "  NO-NEWLINE FAULT STAYED GREEN"; rc=1
    elif printf '%s' "${msg:-}" | grep -q 'not exactly'; then
        echo "    ok: $msg"
    else
        echo "  NO-NEWLINE FAULT RED FOR THE WRONG REASON: ${msg:-build failed}"; sed 's/^/    /' "$WORK/cc.out"; rc=1
    fi

    echo "--- (g) stdout 'done' plus an extra empty line -> MUST be RED by stdout ---"
    sed 's/Println("done")/Println("done"); Println("")/' "$FIXTURE" >"$WORK/g.goo"
    if compile "$WORK/g.goo" "$WORK/g" && msg="$(judge "$WORK/g" 8)"; then
        echo "  EXTRA-LINE FAULT STAYED GREEN"; rc=1
    elif printf '%s' "${msg:-}" | grep -q 'not exactly'; then
        echo "    ok: $msg"
    else
        echo "  EXTRA-LINE FAULT RED FOR THE WRONG REASON: ${msg:-build failed}"; sed 's/^/    /' "$WORK/cc.out"; rc=1
    fi

    # Task B2 adds part (e): scripts/park_mutant.sh builds a runtime that spins
    # instead of parking, and the probe must go RED on it.

    echo
    if [ "$rc" -eq 0 ]; then
        echo "$SELF: PASS (control green; value, hang and exit faults each turn it red)"
    else
        echo "$SELF: FAIL (see above)"
    fi
    exit "$rc"
fi

mkdir -p build
BIN="build/park_starvation"
if ! compile "$FIXTURE" "$BIN"; then
    echo "$PROBE: FAIL ($FIXTURE did not build)"
    sed 's/^/    /' "$WORK/cc.out"
    exit 1
fi

for n in 1 2 8; do
    if ! msg="$(judge "$BIN" "$n")"; then
        echo "$PROBE: $msg"
        exit 1
    fi
done
echo "$PROBE: PASS (GOMAXPROCS=1,2,8 print done)"
exit 0
