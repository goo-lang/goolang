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
# A of docs/superpowers/plans/2026-11-27-goroutine-parking.md added it unwired.
# Task B4 (sync.Mutex and sync.WaitGroup park) turned it GREEN and wired it.
#
# A timeout (exit 124) is FAIL, never PASS.
#
# TEETH. --self-test, on the one-goroutine program (one waiter fits in a worker):
#   (a) control: chan-each 1 at GOMAXPROCS=2 is GREEN. Without it a broken
#       harness turns every part red and reads as success.
#   (b) -DPARK_SCALE_FAULT_SUM build is RED with "sum".
#   (c) -DPARK_SCALE_FAULT_THREAD build (two extra threads) is RED with "threads".
#   (d) a program that sleeps 30 s, with a 2 s timeout, is RED with "timed out".
#   (e) (Task B4) the park-spin runtime mutant (scripts/park_mutant.sh): a
#       goroutine that is about to wait releases the wait-list lock and then
#       sleeps for ever ON ITS WORKER, before it links a node, which is the
#       behaviour before parking. The mutex shape at n = 100 and GOMAXPROCS=2
#       must then be RED ("peak not reached" after the 5 s peak wait, or a
#       timeout). A control archive, built through the same pipeline with a
#       comment-only sed on the same line, is GREEN on the same row.
set -u

PROBE="park-scale-probe"
# Under Bazel this script runs as <runfiles>/_main/tests/probes/<target>, so
# the directory of $0 is not the tree: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"; else ROOT="$(cd "$(dirname "$0")/.." && pwd)"; fi
cd "$ROOT" || exit 1

CC_="${CC_PROBE:-gcc}"
CSTD="${CSTD_PROBE:--std=c23}"
RUNTIME_LIB="${RUNTIME_LIB_PROBE:-lib/libgoo_runtime.a}"
# shellcheck source=scripts/strip_asan_notice.sh
. "$ROOT/scripts/strip_asan_notice.sh" || exit 2
TEST_SRC="tests/concurrency/park_scale_stress.c"
PARK_TIMEOUT="${PARK_SCALE_TIMEOUT:-60}"
GMP=2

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

# judge <binary> <shape> <n> <timeout>: 0 GREEN, 1 RED. On RED prints the reason.
judge() {
    local bin="$1" shape="$2" n="$3" t="$4" rc
    GOMAXPROCS="$GMP" timeout "$t" "$bin" "$shape" "$n" >"$WORK/run.out" 2>"$WORK/run.err"
    rc=$?
    strip_asan_notice "$WORK/run.err"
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

    # (e) The park-spin runtime mutant, the same sed as the park-starvation
    # self-test: the spin sits BEFORE the link, on the goroutine path only, so
    # no node and no blocked count exist and only the peak check can see it.
    PARK_LINE='^    waitq_link(q, &node);$'
    SPIN_SED="s|${PARK_LINE}|    if (self != NULL) { goo_mutex_unlock(lk); for (;;) { goo_platform_sleep_ns(1000000); } } waitq_link(q, \\&node);|"
    CTL_SED="s|${PARK_LINE}|& /* park-scale control */|"
    echo "--- (e) park-spin runtime mutant: mutex 100 at GOMAXPROCS=$GMP -> MUST be RED (peak not reached, or a timeout) ---"
    if ! bash scripts/park_mutant.sh src/runtime/concurrency.c "$CTL_SED" 1 "$WORK/ctl.a" >"$WORK/e_ctl.log" 2>&1; then
        echo "  CONTROL FAILED — park_mutant.sh did not build the control archive"; sed 's/^/    /' "$WORK/e_ctl.log"; rc=1
    elif ! build_with "$WORK/ctl.a" "$WORK/e_ctl"; then
        echo "  CONTROL FAILED — the program did not link against the control archive"; sed 's/^/    /' "$WORK/cc.err"; rc=1
    elif ! msg="$(judge "$WORK/e_ctl" mutex 100 60)"; then
        echo "  CONTROL FAILED — the harness is broken, not the tree. $msg"; rc=1
    else
        echo "    ok: the control archive is GREEN on mutex 100: $(cat "$WORK/run.out")"
        if ! bash scripts/park_mutant.sh src/runtime/concurrency.c "$SPIN_SED" 1 "$WORK/spin.a" >"$WORK/e_mut.log" 2>&1; then
            echo "  MUTANT NOT BUILT"; sed 's/^/    /' "$WORK/e_mut.log"; rc=1
        elif ! build_with "$WORK/spin.a" "$WORK/e_mut"; then
            echo "  MUTANT FAILED TO LINK"; sed 's/^/    /' "$WORK/cc.err"; rc=1
        else
            msg="$(judge "$WORK/e_mut" mutex 100 30)" && stayed=1 || stayed=0
            if [ "$stayed" -eq 1 ]; then
                echo "  SPIN MUTANT STAYED GREEN — the gate cannot see a goroutine that holds its worker"; rc=1
            elif printf '%s' "$msg" | grep -q 'peak not reached\|timed out'; then
                echo "    ok: $msg"
            else
                echo "  SPIN MUTANT RED FOR THE WRONG REASON: $msg"; rc=1
            fi
        fi
    fi

    echo
    if [ "$rc" -eq 0 ]; then
        echo "$SELF: PASS (control green; the sum fault, the thread fault, the hang and the park-spin runtime mutant each turn it red)"
    else
        echo "$SELF: FAIL (see above)"
    fi
    exit "$rc"
fi

BIN="$WORK/park_scale_stress"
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
