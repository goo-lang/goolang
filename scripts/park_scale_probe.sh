#!/usr/bin/env bash
# park-scale-probe — parked goroutines must not cost worker threads (design 6.3).
#
# WHAT IS ASSERTED, on tests/concurrency/park_scale_stress.c at GOMAXPROCS=2:
# n goroutines park on a channel each (chan-each), on one buffered channel of
# capacity n (chan-one), on one unbuffered channel (chan-unbuf, 1,000
# receivers), on one sync.Mutex (mutex) and on one sync.WaitGroup (wg). At the
# peak, when the blocked set holds all n, the process has at most GOMAXPROCS + 2
# threads. Then main releases every goroutine and checks an exact total.
#
# STATE: RED on the runtime before goroutine parking ("peak not reached"). Phase
# A of docs/superpowers/plans/2026-11-27-goroutine-parking.md adds it unwired;
# the Phase B task that parks goroutines turns it GREEN.
#
# A timeout (exit 124) is FAIL, never PASS.
#
# TEETH. --self-test, on the one-goroutine program (one waiter fits in a worker):
#   (a) control: chan-each 1 at GOMAXPROCS=2 is GREEN. Without it a broken
#       harness turns every part red and reads as success.
#   (b) -DPARK_SCALE_FAULT_SUM build is RED with "sum".
#   (c) -DPARK_SCALE_FAULT_THREAD build (two extra threads) is RED with "threads".
#   (d) a program that sleeps 30 s, with a 2 s timeout, is RED with "timed out".
#   (e) the park-spin runtime mutant is added by Task B4 (scripts/park_mutant.sh).
set -u

PROBE="park-scale-probe"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1

CC_="${CC_PROBE:-gcc}"
CSTD="${CSTD_PROBE:--std=c23}"
RUNTIME_LIB="${RUNTIME_LIB_PROBE:-lib/libgoo_runtime.a}"
TEST_SRC="tests/concurrency/park_scale_stress.c"
PARK_TIMEOUT="${PARK_SCALE_TIMEOUT:-60}"
GMP=2

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

build() {  # $1 = out, $2... = extra compiler flags
    local out="$1"; shift
    # shellcheck disable=SC2086
    $CC_ $CSTD -D_GNU_SOURCE -Iinclude -I. "$@" "$TEST_SRC" "$RUNTIME_LIB" \
        -lpthread -lm -o "$out" 2>"$WORK/cc.err"
}

# judge <binary> <shape> <n> <timeout>: 0 GREEN, 1 RED. On RED prints the reason.
judge() {
    local bin="$1" shape="$2" n="$3" t="$4" rc
    GOMAXPROCS="$GMP" timeout "$t" "$bin" "$shape" "$n" >"$WORK/run.out" 2>"$WORK/run.err"
    rc=$?
    if [ "$rc" -eq 124 ]; then
        echo "$shape n=$n timed out after $t s"
        return 1
    fi
    if [ "$rc" -ne 0 ]; then
        echo "$shape n=$n exit $rc: $(head -n 1 "$WORK/run.err")"
        return 1
    fi
    if ! grep -q "^park_scale_stress OK $shape n=$n " "$WORK/run.out"; then
        echo "$shape n=$n exit 0 without the OK line"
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

    echo "--- (a) control: chan-each 1 at GOMAXPROCS=$GMP is GREEN ---"
    if build "$WORK/ctl" && msg="$(judge "$WORK/ctl" chan-each 1 30)"; then
        echo "    ok: $(cat "$WORK/run.out")"
    else
        echo "  CONTROL FAILED — the harness is broken, not the tree. ${msg:-}"
        sed 's/^/    /' "$WORK/cc.err"
        rc=1
    fi

    echo "--- (b) sum fault: a total off by one -> MUST be RED with 'sum' ---"
    if build "$WORK/fs" -DPARK_SCALE_FAULT_SUM; then
        msg="$(judge "$WORK/fs" chan-each 1 30)" && stayed=1 || stayed=0
        if [ "$stayed" -eq 1 ]; then echo "  SUM FAULT STAYED GREEN"; rc=1
        elif printf '%s' "$msg" | grep -q 'sum'; then echo "    ok: $msg"
        else echo "  SUM FAULT RED FOR THE WRONG REASON: $msg"; rc=1; fi
    else
        echo "  SUM FAULT FAILED TO BUILD"; sed 's/^/    /' "$WORK/cc.err"; rc=1
    fi

    echo "--- (c) thread fault: two extra threads -> MUST be RED with 'threads' ---"
    if build "$WORK/ft" -DPARK_SCALE_FAULT_THREAD; then
        msg="$(judge "$WORK/ft" chan-each 1 30)" && stayed=1 || stayed=0
        if [ "$stayed" -eq 1 ]; then echo "  THREAD FAULT STAYED GREEN"; rc=1
        elif printf '%s' "$msg" | grep -q 'threads'; then echo "    ok: $msg"
        else echo "  THREAD FAULT RED FOR THE WRONG REASON: $msg"; rc=1; fi
    else
        echo "  THREAD FAULT FAILED TO BUILD"; sed 's/^/    /' "$WORK/cc.err"; rc=1
    fi

    echo "--- (d) hang fault: sleep 30 with a 2 s timeout -> MUST say timed out ---"
    printf '#!/bin/sh\nsleep 30\n' >"$WORK/hang.sh"; chmod +x "$WORK/hang.sh"
    msg="$(judge "$WORK/hang.sh" chan-each 1 2)" && stayed=1 || stayed=0
    if [ "$stayed" -eq 1 ]; then echo "  HANG FAULT STAYED GREEN"; rc=1
    elif printf '%s' "$msg" | grep -q 'timed out'; then echo "    ok: $msg"
    else echo "  HANG FAULT RED FOR THE WRONG REASON: $msg"; rc=1; fi

    # Task B4 adds part (e): scripts/park_mutant.sh builds a runtime in which a
    # parked goroutine spins on its worker, and the probe must go RED on it.

    echo
    if [ "$rc" -eq 0 ]; then
        echo "$SELF: PASS (control green; the sum fault, the thread fault and the hang each turn it red)"
    else
        echo "$SELF: FAIL (see above)"
    fi
    exit "$rc"
fi

mkdir -p build
BIN="build/park_scale_stress"
if ! build "$BIN"; then
    echo "$PROBE: FAIL ($TEST_SRC did not build against $RUNTIME_LIB)"
    sed 's/^/    /' "$WORK/cc.err"
    exit 1
fi

fails=0
for row in "chan-each 10000" "chan-one 10000" "chan-unbuf 1000" "mutex 10000" "wg 10000"; do
    set -- $row
    if msg="$(judge "$BIN" "$1" "$2" "$PARK_TIMEOUT")"; then
        echo "  ok: $(cat "$WORK/run.out")"
    else
        echo "  RED: $msg"
        fails=$((fails + 1))
    fi
done

if [ "$fails" -eq 0 ]; then
    echo "$PROBE: PASS (chan-each, chan-one, mutex, wg x 10000 and chan-unbuf x 1000 goroutines at GOMAXPROCS=$GMP, threads <= $((GMP + 2)))"
    exit 0
fi
echo "$PROBE: FAIL ($fails of 5 shapes red, see above)"
exit 1
