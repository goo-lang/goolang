#!/usr/bin/env bash
# park-handoff-probe — a goroutine in a foreign blocking call gives its run
# token to another thread (design 4c, anti-goal A4; Task B7 of
# docs/superpowers/plans/2026-11-27-goroutine-parking.md).
#
# WHAT IS ASSERTED, on tests/concurrency/park_handoff_stress.c, each row
# under `timeout 20` (a timeout, exit 124, is FAIL, never PASS):
#   pipe   GOMAXPROCS=1: a goroutine blocked in read() between
#          goo_sched_enter_blocking and goo_sched_exit_blocking does not hold
#          the only worker; the writer goroutine runs. Exit 0 and the OK line.
#   bound  GOMAXPROCS=2: 200 goroutines in read() reach GOO_MAX_THREADS. Exit
#          2, and stderr is EXACTLY "fatal error: runtime: too many goroutines
#          in blocking calls" and one newline (A4: no silent hang).
#   bound-push GOMAXPROCS=2: 144 goroutines are in their call, then main
#          starts one more. Exit 2 and exactly the A4 message, every run.
#   bound-holder GOMAXPROCS=2: 143 goroutines are in their call, and a
#          goroutine on the token holder starts one more at the bound. It must
#          NOT stop: exit 0 and the OK line.
#   retire GOMAXPROCS=2: after the blocked reads return, the spare threads
#          retire within 300 ms (Threads: <= GOMAXPROCS + 2), and
#          goo_scheduler_shutdown returns within 1 s. Exit 0 and the OK line.
#
# TEETH. --self-test:
#   (a) control: the pipe row on the tracked runtime is GREEN.
#   (b) mutant NO_HANDOFF (scripts/park_mutant.sh): both signature lines,
#       `void goo_sched_enter_blocking(void) {` and
#       `void goo_sched_exit_blocking(void) {`, become `{ return;` (count 2).
#       The pipe row must be RED by its timeout.
#   (c) a program that sleeps 30 s, with a 2 s timeout, is RED with
#       "timed out".
#   (d) mutant NO_RETIRE: a spare never retires. The retire row must be RED
#       with "the spare threads did not retire".
#   (e) mutant OLD_STOP: the stop count of b94fda86, with no term for a token
#       holder. The bound-holder row must be RED: the check before the stop
#       (GOO_ASSERT nblocking == nthreads, exit 134) fires because a holder
#       exists, or, in a build without that check, the A4 stop (exit 2).
#   (f) mutant NO_STOP: the A4 stop is removed. The bound-push row must be
#       RED: the program reports "did not stop" after 2 s (exit 1), or the
#       row times out.
#   A comment-only control archive through the same mutant pipeline must
#   pass the pipe, retire, bound-push and bound-holder rows, or a broken pipeline would turn (b) and
#   (d) red and read as success.
set -u

PROBE="park-handoff-probe"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1

CC_="${CC_PROBE:-gcc}"
CSTD="${CSTD_PROBE:--std=c23}"
RUNTIME_LIB="${RUNTIME_LIB_PROBE:-lib/libgoo_runtime.a}"
TEST_SRC="tests/concurrency/park_handoff_stress.c"
ROW_TIMEOUT=20
BOUND_MSG="fatal error: runtime: too many goroutines in blocking calls"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

build_with() {  # $1 = runtime archive, $2 = out
    # shellcheck disable=SC2086
    $CC_ $CSTD -D_GNU_SOURCE -Iinclude -I. "$TEST_SRC" "$1" -lpthread -lm -o "$2" 2>"$WORK/cc.err"
}

# judge <binary> <shape> <timeout>: 0 GREEN, 1 RED. On RED prints the reason.
judge() {
    local bin="$1" shape="$2" t="$3" n rc
    case "$shape" in pipe) n=1 ;; *) n=2 ;; esac
    GOMAXPROCS="$n" timeout "$t" "$bin" "$shape" >"$WORK/run.out" 2>"$WORK/run.err"
    rc=$?
    if [ "$rc" -eq 124 ]; then
        echo "$shape GOMAXPROCS=$n timed out after $t s"
        return 1
    fi
    if [ "$shape" = "bound" ] || [ "$shape" = "bound-push" ]; then
        if [ "$rc" -ne 2 ]; then
            echo "$shape GOMAXPROCS=$n exit $rc, want 2: $(head -n 1 "$WORK/run.err")"
            return 1
        fi
        if ! printf '%s\n' "$BOUND_MSG" | cmp -s - "$WORK/run.err"; then
            echo "$shape GOMAXPROCS=$n exit 2, but stderr is not exactly the A4 message: $(head -c 200 "$WORK/run.err")"
            return 1
        fi
        return 0
    fi
    if [ "$rc" -ne 0 ]; then
        echo "$shape GOMAXPROCS=$n exit $rc: $(grep -m1 'FAIL\|ASSERT\|fatal' "$WORK/run.err" || head -n 1 "$WORK/run.err")"
        return 1
    fi
    if ! grep -q "^park_handoff_stress OK $shape\$" "$WORK/run.out"; then
        echo "$shape GOMAXPROCS=$n exit 0 without the OK line"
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

    echo "--- (a) control: the pipe row on the tracked runtime is GREEN ---"
    if build_with "$RUNTIME_LIB" "$WORK/ctl" && msg="$(judge "$WORK/ctl" pipe "$ROW_TIMEOUT")"; then
        echo "    ok: $(cat "$WORK/run.out")"
    else
        echo "  CONTROL FAILED — the harness is broken, not the tree. ${msg:-}"
        sed 's/^/    /' "$WORK/cc.err"
        rc=1
    fi

    echo "--- (c) hang fault: sleep 30 with a 2 s timeout -> MUST say timed out ---"
    printf '#!/bin/sh\nsleep 30\n' >"$WORK/hang.sh"; chmod +x "$WORK/hang.sh"
    msg="$(judge "$WORK/hang.sh" pipe 2)" && stayed=1 || stayed=0
    if [ "$stayed" -eq 1 ]; then echo "  HANG FAULT STAYED GREEN"; rc=1
    elif printf '%s' "$msg" | grep -q 'timed out'; then echo "    ok: $msg"
    else echo "  HANG FAULT RED FOR THE WRONG REASON: $msg"; rc=1; fi

    CTL_SED='s|^void goo_sched_enter_blocking(void) {|& /* handoff control */|'
    NOHANDOFF_SED='s|^void goo_sched_enter_blocking(void) {|& return;|; s|^void goo_sched_exit_blocking(void) {|& return;|'
    NORETIRE_SED='s|^static int spare_may_retire_locked(void) {|& return 0;|'
    OLDSTOP_SED='s|(g_scheduler->tokens_free == g_scheduler->gomaxprocs) \&\& (on_the_way == 0)|(on_the_way == 0)|'
    NOSTOP_SED='s|sched_fatal("fatal error: runtime: too many goroutines in blocking calls");|(void)0; /* NO_STOP mutant */|'

    # mutant_bin <label> <sed> <count> <out-binary>: 0 built, 1 not built.
    mutant_bin() {
        local label="$1" expr="$2" count="$3" out="$4" st
        bash scripts/park_mutant.sh src/runtime/concurrency.c "$expr" "$count" "$WORK/$label.a" \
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

    echo "--- control: a comment-only mutant archive, pipe, retire, bound-push and bound-holder -> MUST be GREEN ---"
    ctl_ok=1
    if mutant_bin control "$CTL_SED" 1 "$WORK/mctl"; then
        for shape in pipe retire bound-push bound-holder; do
            if msg="$(judge "$WORK/mctl" "$shape" "$ROW_TIMEOUT")"; then
                echo "    ok: $shape $(cat "$WORK/run.out")"
            else
                echo "  CONTROL FAILED — the pipeline is broken, not the tree. $msg"; rc=1; ctl_ok=0
            fi
        done
    else
        rc=1; ctl_ok=0
    fi

    if [ "$ctl_ok" -eq 1 ]; then
        echo "--- (b) NO_HANDOFF: enter and exit return at once -> pipe MUST time out ---"
        if mutant_bin nohandoff "$NOHANDOFF_SED" 2 "$WORK/mnoh"; then
            msg="$(judge "$WORK/mnoh" pipe 10)" && stayed=1 || stayed=0
            if [ "$stayed" -eq 1 ]; then echo "  NO_HANDOFF STAYED GREEN"; rc=1
            elif printf '%s' "$msg" | grep -q 'timed out'; then echo "    ok: $msg"
            else echo "  NO_HANDOFF RED FOR THE WRONG REASON: $msg"; rc=1; fi
        else
            rc=1
        fi

        echo "--- (d) NO_RETIRE: a spare never retires -> retire MUST be RED by its thread count ---"
        if mutant_bin noretire "$NORETIRE_SED" 1 "$WORK/mnor"; then
            msg="$(judge "$WORK/mnor" retire "$ROW_TIMEOUT")" && stayed=1 || stayed=0
            if [ "$stayed" -eq 1 ]; then echo "  NO_RETIRE STAYED GREEN"; rc=1
            elif grep -q 'the spare threads did not retire' "$WORK/run.err"; then
                echo "    ok: $msg ($(grep -m1 '^park_handoff_stress: threads' "$WORK/run.err"))"
            else echo "  NO_RETIRE RED FOR THE WRONG REASON: $msg"; rc=1; fi
        else
            rc=1
        fi

        echo "--- (e) OLD_STOP: the stop count with no holder term -> bound-holder MUST stop (the A4 message, or the stop check) ---"
        if mutant_bin oldstop "$OLDSTOP_SED" 1 "$WORK/mold"; then
            msg="$(judge "$WORK/mold" bound-holder "$ROW_TIMEOUT")" && stayed=1 || stayed=0
            if [ "$stayed" -eq 1 ]; then echo "  OLD_STOP STAYED GREEN"; rc=1
            elif printf '%s' "$msg" | grep -q 'exit 2' && grep -qxF "$BOUND_MSG" "$WORK/run.err"; then
                echo "    ok: $msg"
            elif printf '%s' "$msg" | grep -q 'exit 134' && grep -qF 'ASSERT FAILED: g_scheduler->nblocking == g_scheduler->nthreads' "$WORK/run.err"; then
                echo "    ok: $msg"
            else echo "  OLD_STOP RED FOR THE WRONG REASON: $msg"; rc=1; fi
        else
            rc=1
        fi

        echo "--- (f) NO_STOP: the A4 stop is removed -> bound-push MUST be RED (it reports 'did not stop', or times out) ---"
        if mutant_bin nostop "$NOSTOP_SED" 1 "$WORK/mnos"; then
            msg="$(judge "$WORK/mnos" bound-push 10)" && stayed=1 || stayed=0
            if [ "$stayed" -eq 1 ]; then echo "  NO_STOP STAYED GREEN"; rc=1
            elif printf '%s' "$msg" | grep -q 'timed out'; then echo "    ok: $msg"
            elif grep -q 'did not stop' "$WORK/run.err"; then echo "    ok: $msg"
            else echo "  NO_STOP RED FOR THE WRONG REASON: $msg"; rc=1; fi
        else
            rc=1
        fi
    fi

    echo
    if [ "$rc" -eq 0 ]; then
        echo "$SELF: PASS (control green; the hang fault, the NO_HANDOFF, NO_RETIRE, OLD_STOP and NO_STOP mutants each turn their row red, and their comment-only control stays green)"
    else
        echo "$SELF: FAIL (see above)"
    fi
    exit "$rc"
fi

mkdir -p build
BIN="build/park_handoff_stress"
if ! build_with "$RUNTIME_LIB" "$BIN"; then
    echo "$PROBE: FAIL ($TEST_SRC did not build against $RUNTIME_LIB)"
    sed 's/^/    /' "$WORK/cc.err"
    exit 1
fi
for shape in pipe bound bound-push bound-holder retire; do
    if ! msg="$(judge "$BIN" "$shape" "$ROW_TIMEOUT")"; then
        echo "$PROBE: FAIL ($msg)"
        exit 1
    fi
    echo "    ok: $shape$( [ "$shape" = retire ] && printf ' (%s)' "$(grep -m1 '^park_handoff_stress: threads' "$WORK/run.err")")"
done
echo "$PROBE: PASS (pipe at GOMAXPROCS=1 hands the token off; bound and bound-push stop with the A4 message and exit 2; bound-holder does not stop; retire drops to GOMAXPROCS + 2 threads and shuts down within 1 s)"
exit 0
