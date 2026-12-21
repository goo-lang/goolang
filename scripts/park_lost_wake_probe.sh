#!/usr/bin/env bash
# park-lost-wake-probe — no wake may be lost, and no wake may reach a waiter
# too early (design 6.4, Review Focus items 1 and 2 of the parking plan).
#
# WHAT IS ASSERTED, on tests/concurrency/park_lost_wake_stress.c: 10 shapes
# (pingpong-unbuf, pingpong-cap1, fanin-unbuf, fanin-cap1, close-race,
# select-s1, select-unbuf, mutex-chain, mutex-cross, mutex-park) at GOMAXPROCS
# 1, 2 and 4, each with GOO_TEST_PARK_DELAY_NS unset and set to 50000. Each run
# must exit 0 and print "park_lost_wake_stress OK <shape>" within
# PARK_LOST_WAKE_TIMEOUT seconds (default 60). A timeout (exit 124) is FAIL,
# never PASS.
#
# Task B5 adds the timer rows, on tests/concurrency/park_timer_test.c: 9
# shapes (sleepers, short-sleeps, new-earliest, sleep-zero, select-deadline,
# after, sleeper-not-counted, shutdown, exit-while-sleeping) on the same
# GOMAXPROCS and park-delay grid. Each must print "park_timer_test OK <shape>".
# exit-while-sleeping must also end within 1 s (Review Focus 4): main returns
# while a goroutine sleeps for 10 s. The shutdown row has a 5 s timeout of its
# own (SHUTDOWN_TIMEOUT).
#
# The gate stops at the FIRST failing row, because a runtime that starves
# waits the whole timeout on each row (42 rows of 60 s). PARK_LOST_WAKE_ALL=1
# runs every row and counts the failures.
#
# STATE: RED on the runtime before goroutine parking: at GOMAXPROCS=1 the first
# goroutine that blocks holds the only worker. Phase A of
# docs/superpowers/plans/2026-11-27-goroutine-parking.md adds it unwired. B2
# parks channel waits, B4 parks sync.Mutex, and B5 parks sleepers and the
# select poll, which turns the last shapes GREEN and wires the gate.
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
#       whose context is not saved yet. Since Task B5 the same mutant must
#       also turn the timer row short-sleeps red: the timer thread then
#       wakes a sleeper whose context is not saved.
#   (e) runtime mutant LOST_WAKE: a gap between the predicate check and the
#       link of the node. The same rows must each be RED by a lost wake: a
#       timeout, or the detector's abort (exit 2, "all goroutines are asleep"),
#       because main sits in goo_scheduler_wait and sees every goroutine parked.
#   (f) a stand-in that prints the exit-while-sleeping OK line after 1.5 s is
#       RED with "took": the 1 s bound of Review Focus 4 can fail.
#   (g) runtime mutant NO_EARLIEST_SIGNAL: a sleeper signals the timer thread
#       only when the heap was empty, not for each new earliest entry. The
#       timer row new-earliest at GOMAXPROCS=2 must be RED by value (the 1 ms
#       sleep waits for the 300 ms deadline).
#   (h) runtime mutant NO_SHUTDOWN_SIGNAL: timer_shutdown sets stop but does
#       not signal the timer thread, which waits for ever on an empty heap.
#       The timer row shutdown must be RED by its 5 s timeout.
#   A control archive, built through the same pipeline with a sed that only
#   appends a comment to the goo_sched_park signature line, must be GREEN on
#   the same rows. Without it a broken pipeline turns the mutants red.
set -u

PROBE="park-lost-wake-probe"
# Under Bazel this script runs as <runfiles>/_main/tests/probes/<target>, so
# the directory of $0 is not the tree: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"; else ROOT="$(cd "$(dirname "$0")/.." && pwd)"; fi
cd "$ROOT" || exit 1

CC_="${CC_PROBE:-gcc}"
CSTD="${CSTD_PROBE:--std=c23}"
RUNTIME_LIB="${RUNTIME_LIB_PROBE:-lib/libgoo_runtime.a}"
TEST_SRC="tests/concurrency/park_lost_wake_stress.c"
TIMER_SRC="tests/concurrency/park_timer_test.c"
PARK_TIMEOUT="${PARK_LOST_WAKE_TIMEOUT:-60}"
DELAY_ON_NS=50000
SHAPES="pingpong-unbuf pingpong-cap1 fanin-unbuf fanin-cap1 close-race select-s1 select-unbuf mutex-chain mutex-cross mutex-park"
TIMER_SHAPES="sleepers short-sleeps new-earliest sleep-zero select-deadline after sleeper-not-counted shutdown exit-while-sleeping"
EXIT_BOUND_MS=1000
# The shutdown row has its own timeout, so that a shutdown that hangs fails in
# seconds and not at the gate timeout. It sleeps 10 ms and joins three threads.
SHUTDOWN_TIMEOUT=5

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

build() {  # $1 = out, $2... = extra compiler flags
    local out="$1"; shift
    build_with "$RUNTIME_LIB" "$out" "$@"
}

build_with() {  # $1 = runtime archive, $2 = out, $3... = extra compiler flags
    local lib="$1" out="$2"; shift 2
    # shellcheck disable=SC2086
    $CC_ $CSTD -D_GNU_SOURCE -Iinclude -I. "$@" "${SRC_:-$TEST_SRC}" "$lib" \
        -lpthread -lm -o "$out" 2>"$WORK/cc.err"
}

now_ms() { echo $(( $(date +%s%N) / 1000000 )); }

# judge <binary> <shape> <gomaxprocs> <delay-ns or ""> <timeout> [<ok prefix>]:
# 0 GREEN, 1 RED. On RED prints the reason.
judge() {
    local bin="$1" shape="$2" n="$3" delay="$4" t="$5" prefix="${6:-park_lost_wake_stress}" rc t0 took
    if [ "$shape" = "shutdown" ] && [ "$t" -gt "$SHUTDOWN_TIMEOUT" ]; then
        t="$SHUTDOWN_TIMEOUT"
    fi
    t0="$(now_ms)"
    if [ -n "$delay" ]; then
        GOMAXPROCS="$n" GOO_TEST_PARK_DELAY_NS="$delay" timeout "$t" "$bin" "$shape" \
            >"$WORK/run.out" 2>"$WORK/run.err"
    else
        GOMAXPROCS="$n" env -u GOO_TEST_PARK_DELAY_NS timeout "$t" "$bin" "$shape" \
            >"$WORK/run.out" 2>"$WORK/run.err"
    fi
    rc=$?
    took=$(( $(now_ms) - t0 ))
    if [ "$rc" -eq 124 ]; then
        echo "$shape GOMAXPROCS=$n delay=${delay:-off} timed out after $t s"
        return 1
    fi
    if [ "$rc" -ne 0 ]; then
        echo "$shape GOMAXPROCS=$n delay=${delay:-off} exit $rc: $(head -n 1 "$WORK/run.err")"
        return 1
    fi
    if ! grep -q "^$prefix OK $shape\$" "$WORK/run.out"; then
        echo "$shape GOMAXPROCS=$n delay=${delay:-off} exit 0 without the OK line"
        return 1
    fi
    if [ "$shape" = "exit-while-sleeping" ] && [ "$took" -ge "$EXIT_BOUND_MS" ]; then
        echo "$shape GOMAXPROCS=$n delay=${delay:-off} took $took ms, the bound is $EXIT_BOUND_MS ms"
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

    echo "--- (f) exit bound: the exit-while-sleeping OK line after 1.5 s -> MUST say took ---"
    printf '#!/bin/sh\nsleep 1.5\necho "park_timer_test OK exit-while-sleeping"\n' >"$WORK/slow.sh"
    chmod +x "$WORK/slow.sh"
    msg="$(judge "$WORK/slow.sh" exit-while-sleeping 4 "" 10 park_timer_test)" && stayed=1 || stayed=0
    if [ "$stayed" -eq 1 ]; then echo "  EXIT BOUND STAYED GREEN"; rc=1
    elif printf '%s' "$msg" | grep -q 'took'; then echo "    ok: $msg"
    else echo "  EXIT BOUND RED FOR THE WRONG REASON: $msg"; rc=1; fi

    MUT_ROWS="pingpong-unbuf fanin-unbuf"
    MUT_TIMEOUT=30
    PARK_LINE='^static void goo_sched_park(goo_mutex_t\* lk) {'
    CTL_SED="s|${PARK_LINE}|& /* lost-wake control */|"
    EARLY_SED='s|tls->park_unlock = lk;|goo_mutex_unlock(lk); tls->park_unlock = NULL;|'
    NOEARLIEST_SED='s|if (timer_heap_push(deadline_ns, self) != 0) {|if ((timer_heap_push(deadline_ns, self) != 0) \&\& (g_timer.len == 1U)) {|'
    NOSHUTSIG_SED='s|^    goo_cond_signal(g_timer.cond);   // wakes the thread to see stop$|    /* NO_SHUTDOWN_SIGNAL mutant */|'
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
        if SRC_="$TIMER_SRC" build_with "$WORK/control.a" "$WORK/mctl_t"; then
            for shape in short-sleeps new-earliest shutdown; do
                if msg="$(judge "$WORK/mctl_t" "$shape" 2 "$DELAY_ON_NS" "$MUT_TIMEOUT" park_timer_test)"; then
                    echo "    ok: $(cat "$WORK/run.out")"
                else
                    echo "  CONTROL FAILED on the timer row $shape — the pipeline is broken, not the tree. $msg"
                    rc=1; ctl_ok=0
                fi
            done
        else
            echo "  CONTROL FAILED TO LINK the timer program"; sed 's/^/    /' "$WORK/cc.err"; rc=1; ctl_ok=0
        fi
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
            # The timer path (Task B5): a 1 us sleep is due before the park
            # ends, so the timer thread reaches a context that is not saved.
            if SRC_="$TIMER_SRC" build_with "$WORK/early.a" "$WORK/mearly_t"; then
                msg="$(judge "$WORK/mearly_t" short-sleeps 2 "$DELAY_ON_NS" "$MUT_TIMEOUT" park_timer_test)" && stayed=1 || stayed=0
                if [ "$stayed" -eq 1 ]; then
                    echo "  EARLY_UNLOCK STAYED GREEN on the timer row short-sleeps"; rc=1
                else
                    echo "    ok: $msg"
                fi
            else
                echo "  EARLY_UNLOCK timer row FAILED TO LINK"; sed 's/^/    /' "$WORK/cc.err"; rc=1
            fi
        else
            rc=1
        fi

        echo "--- (g) NO_EARLIEST_SIGNAL: no signal for a new earliest entry -> new-earliest MUST be RED by value ---"
        if mutant_bin noearliest "$NOEARLIEST_SED" "$WORK/mnoe" &&
            SRC_="$TIMER_SRC" build_with "$WORK/noearliest.a" "$WORK/mnoe_t"; then
            msg="$(judge "$WORK/mnoe_t" new-earliest 2 "" "$MUT_TIMEOUT" park_timer_test)" && stayed=1 || stayed=0
            if [ "$stayed" -eq 1 ]; then
                echo "  NO_EARLIEST_SIGNAL STAYED GREEN on new-earliest"; rc=1
            elif printf '%s' "$msg" | grep -q 'exit 1' && grep -q 'did not wake the timer thread' "$WORK/run.err"; then
                echo "    ok: $msg"
            else
                echo "  NO_EARLIEST_SIGNAL RED FOR THE WRONG REASON: $msg"; rc=1
            fi
        else
            echo "  NO_EARLIEST_SIGNAL NOT BUILT"; sed 's/^/    /' "$WORK/cc.err"; rc=1
        fi

        echo "--- (h) NO_SHUTDOWN_SIGNAL: the stop is not signalled -> shutdown MUST time out at $SHUTDOWN_TIMEOUT s ---"
        if mutant_bin noshutsig "$NOSHUTSIG_SED" "$WORK/mnos" &&
            SRC_="$TIMER_SRC" build_with "$WORK/noshutsig.a" "$WORK/mnos_t"; then
            msg="$(judge "$WORK/mnos_t" shutdown 2 "" "$MUT_TIMEOUT" park_timer_test)" && stayed=1 || stayed=0
            if [ "$stayed" -eq 1 ]; then
                echo "  NO_SHUTDOWN_SIGNAL STAYED GREEN on shutdown"; rc=1
            elif printf '%s' "$msg" | grep -q "timed out after $SHUTDOWN_TIMEOUT s"; then
                echo "    ok: $msg"
            else
                echo "  NO_SHUTDOWN_SIGNAL RED FOR THE WRONG REASON: $msg"; rc=1
            fi
        else
            echo "  NO_SHUTDOWN_SIGNAL NOT BUILT"; sed 's/^/    /' "$WORK/cc.err"; rc=1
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
        echo "$SELF: PASS (control green; the value fault, the hang and the slow exit each turn it red; the EARLY_UNLOCK and LOST_WAKE runtime mutants each turn $MUT_ROWS red, EARLY_UNLOCK also turns the timer row short-sleeps red, NO_EARLIEST_SIGNAL turns new-earliest red, NO_SHUTDOWN_SIGNAL turns shutdown red at its 5 s bound, and their comment-only control stays green)"
    else
        echo "$SELF: FAIL (see above)"
    fi
    exit "$rc"
fi

BIN="$WORK/park_lost_wake_stress"
if ! build "$BIN"; then
    echo "$PROBE: FAIL ($TEST_SRC did not build against $RUNTIME_LIB)"
    sed 's/^/    /' "$WORK/cc.err"
    exit 1
fi
TIMER_BIN="$WORK/park_timer_test"
if ! SRC_="$TIMER_SRC" build "$TIMER_BIN"; then
    echo "$PROBE: FAIL ($TIMER_SRC did not build against $RUNTIME_LIB)"
    sed 's/^/    /' "$WORK/cc.err"
    exit 1
fi

fails=0
rows=0
# run_rows <binary> <ok prefix> <shapes...>
run_rows() {
    local bin="$1" prefix="$2" shape n delay msg; shift 2
    for shape in "$@"; do
        for n in 1 2 4; do
            for delay in "" "$DELAY_ON_NS"; do
                rows=$((rows + 1))
                if ! msg="$(judge "$bin" "$shape" "$n" "$delay" "$PARK_TIMEOUT" "$prefix")"; then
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
}
# shellcheck disable=SC2086
run_rows "$BIN" park_lost_wake_stress $SHAPES
# shellcheck disable=SC2086
run_rows "$TIMER_BIN" park_timer_test $TIMER_SHAPES

if [ "$fails" -eq 0 ]; then
    echo "$PROBE: PASS (10 shapes and 9 timer shapes x GOMAXPROCS 1,2,4 x park delay off/on, $rows rows)"
    exit 0
fi
echo "$PROBE: FAIL ($fails of $rows rows red, see above)"
exit 1
